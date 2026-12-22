// The landscape and the sea, rebuilt on the GPU from the game's own height map.
//
// Populous keeps its world as a 128 x 128 map of elements (0x8a03e4, 16 bytes each: +0 flags, bit 0 = which way the
// cell is split in two; +4 height; +0xc type, the low nibble indexing a table at 0x5aa328 that says "water"). It draws
// one flat textured quad per cell, so every hill is a set of facets, and the sea is a second grid whose points it
// bobs up and down. Here:
//  - the map is read once per frame (when the game starts projecting it) into a height field where the sea's points
//    become a sea bed that deepens away from the coast, and a smooth surface is fitted through it (monotone cubic,
//    PCHIP, along x then z: it passes through every point of the map, never overshoots, and keeps flat ground flat);
//  - every landscape triangle the game draws becomes a tessellated patch (GL tessellation, finer where it is bigger
//    on screen) that lies on that surface, with the game's own cell texture, colours and per-triangle depth key, and
//    per-pixel normals from the surface; the shadow map and the ray tracer get the same surface;
//  - the ground's colours are painted per pixel the way the game paints its cell textures (sharp at any size; below);
//  - everything the game stands on the ground (people, buildings, trees, effects) is lifted by the difference
//    between the smooth surface and the game's flat triangles where it stands, in the projection (proj.cpp);
//  - the sea is replaced: one patch per sea or coast cell, tessellated and displaced by Gerstner waves that calm
//    down over shallow water, drawn into the G-buffer where the game's sea was drawn. It shows the sea bed through
//    the water (refraction, absorption, caustics), with foam on wave crests and along the shore; hd.cpp lights it
//    (sky and traced reflections by Fresnel, sun glints, light through the crests, foam).
#include "hd.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

// ---------------------------------------------------------------- the map, per frame
static const int N = 128;
static const float SEA_LEVEL = 2.f;   // game units: the coast's land points are at 0
static const float GAME_SEA = 32.f;   // where the game's own sea surface sits on average (its waves: 0..63)

struct Snapshot {
	bool valid = false, active = false;   // read; terrain features on for this frame
	float H[N * N];                       // drawn heights: land as the game has it, the sea as a sea bed
	float G[N * N];                       // the game's heights (the sea at 0)
	float shore[N * N];                   // 1 along the water's edge, 0 from about 2.5 cells away (shore_shift)
	uint8_t water[N * N], split[N * N];
	float land[N * N * 4];                // the cell painter's corners: light, height row, cliff, 0
	uint16_t pivot_x = 0, pivot_z = 0;    // camera pivot (map units, 512 per cell)
	double time = 0;                      // wave clock (s)
};
static Snapshot g_snap;
static uint64_t g_map_hash;

static double now_s()
{
	static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
	static LARGE_INTEGER t0 = [] { LARGE_INTEGER x; QueryPerformanceCounter(&x); return x; }();
	LARGE_INTEGER t;
	QueryPerformanceCounter(&t);
	return double(t.QuadPart - t0.QuadPart) / f.QuadPart;
}

static inline int wrap(int i) { return i & (N - 1); }

// sea bed depth by distance (cells) from the nearest land point
static float seabed(float d) { return std::min(10.f * powf(d, 1.5f) + 6.f * d, 520.f); }

static void build_seabed(Snapshot& s)
{
	// each point's distance to the nearest one on the other side of the coast, on the torus: chamfer passes (1, sqrt 2),
	// twice round for the wrap
	static float dist[N * N], other[N * N];
	const float INF = 1e9f;
	auto chamfer = [&](float* o, uint8_t from) { // to the nearest point whose water flag isn't from
		for (int i = 0; i < N * N; i++) o[i] = s.water[i] == from ? INF : 0;
		for (int round = 0; round < 2; round++) {
			for (int z = 0; z < N; z++)
				for (int x = 0; x < N; x++) {
					float& d = o[z * N + x];
					d = std::min({ d, o[z * N + wrap(x - 1)] + 1, o[wrap(z - 1) * N + x] + 1, o[wrap(z - 1) * N + wrap(x - 1)] + 1.4142f,
					               o[wrap(z - 1) * N + wrap(x + 1)] + 1.4142f });
				}
			for (int z = N - 1; z >= 0; z--)
				for (int x = N - 1; x >= 0; x--) {
					float& d = o[z * N + x];
					d = std::min({ d, o[z * N + wrap(x + 1)] + 1, o[wrap(z + 1) * N + x] + 1, o[wrap(z + 1) * N + wrap(x + 1)] + 1.4142f,
					               o[wrap(z + 1) * N + wrap(x - 1)] + 1.4142f });
				}
		}
	};
	chamfer(dist, 1), chamfer(other, 0);
	// with the game's own sea drawn instead of the new one, its points stay where the game puts them (its waves' middle)
	bool ocean = cfg.hd.ocean && cfg.hd.terrain_tess;
	for (int i = 0; i < N * N; i++) {
		s.H[i] = !s.water[i] ? s.G[i] : ocean ? -seabed(dist[i] >= INF ? 40.f : dist[i]) : GAME_SEA;
		s.shore[i] = ocean ? std::clamp(2.6f - std::max(dist[i], other[i]), 0.f, 1.f) : 0;
	}
}

// ---------------------------------------------------------------- the landscape's colours (the game's cell painter, 0x4bf860)
// The game paints every landscape cell into a 32 x 32 texture. From the cell's corners it takes light (+0xd), height
// (+4, plus 75, plus 75 more where +0xa, "cliff", is set) and cliff, each interpolated across the cell; a detail texture
// (disp0: 256 x 256 signed, 32 texels a cell) moves the height by scale(h) d / 1024 and the light by its slope,
// (d(x+1, z+1) - d) / 4. The colour is bigf0[height][light] (1152 x 256 palette indices), made rockier through cliff0
// (+ cliff / 4 * 128) and darker where people walked (footprints: 3 a print, at most 12, through the table at 0x970ae0;
// the lists of prints per cell are at 0x9bcfd4). render.cpp's paintLand does the same per pixel: corners and detail
// filtered (and a finer octave of the detail), the colour from tables baked to RGB per level, averaged 4 x 4 to take
// out the palette's dithering. (Checked against 1094 cells the game painted: all equal, prints included.)
static const int BIGF_ROWS = 1152, CLIFF_ROWS = 32, FOOT_ROWS = 13, IDX_ROWS = BIGF_ROWS + CLIFF_ROWS + FOOT_ROWS;
static const int LC_W = 64, LC_H = 288, LC_LAYERS = 64 * 5; // baked colours: light x height row / 4; cliff / 4 x prints / 3
static struct {
	bool valid = false, idx_new = false, disp_new = false;
	std::vector<uint8_t> idx;  // bigf0 rows, cliff0, footprint rows (256 a row)
	std::vector<int8_t> disp;
	std::vector<std::pair<int, std::array<uint8_t, 1024>>> prints; // cells whose footprints changed (counts per texel)
} g_lt;

template <class T> static inline T at_addr(uintptr_t a) { return *(const T*)a; }

static void read_land_tables()
{
	auto bigf = at_addr<const uint8_t*>(0x5d45c8), cliff = at_addr<const uint8_t*>(0x5d45cc);
	auto disp = at_addr<const int8_t*>(0x5d45d0);
	auto cells = at_addr<const uint8_t*>(0x9bcfd4), prints = at_addr<const uint8_t*>(0x9bcd90);
	g_lt.valid = bigf && cliff && disp && cells && prints;
	if (!g_lt.valid) return;
	static std::vector<uint8_t> cur(IDX_ROWS * 256);
	memcpy(cur.data(), bigf, BIGF_ROWS * 256);
	memcpy(cur.data() + BIGF_ROWS * 256, cliff, CLIFF_ROWS * 256);
	memcpy(cur.data() + (BIGF_ROWS + CLIFF_ROWS) * 256, (const void*)0x970ae0, FOOT_ROWS * 256);
	if (cur != g_lt.idx) g_lt.idx = cur, g_lt.idx_new = true;
	if (g_lt.disp.size() != 65536 || memcmp(g_lt.disp.data(), disp, 65536)) g_lt.disp.assign(disp, disp + 65536), g_lt.disp_new = true;
	// footprints: per cell (10 bytes, +4) a list of prints (8 bytes: +0 x, +2 z, bits 4..8 the texel in the cell; +4 next)
	static uint32_t seen[N * N]; // a hash of each cell's list as last sent (0: none)
	auto next = [&](int32_t k) { return at_addr<int32_t>((uintptr_t)prints + k * 8 + 4); };
	for (int i = 0; i < N * N; i++) {
		int32_t first = at_addr<int32_t>((uintptr_t)cells + i * 10 + 4);
		uint32_t h = 0;
		for (int32_t k = first, n = 0; k >= 0 && n < 4096; k = next(k), n++) h = (h ^ at_addr<uint32_t>((uintptr_t)prints + k * 8)) * 16777619u + 1;
		if (h == seen[i]) continue;
		seen[i] = h;
		std::array<uint8_t, 1024> b{};
		for (int32_t k = first, n = 0; k >= 0 && n < 4096; k = next(k), n++) {
			const uint16_t* r = (const uint16_t*)(prints + k * 8);
			uint8_t& c = b[((r[1] & 0x1f0) >> 4) * 32 + ((r[0] & 0x1f0) >> 4)];
			c = (uint8_t)std::min(c + 3, 12);
		}
		g_lt.prints.push_back({ i, b });
	}
}

// at the frame's first projected point (the game has set up its camera and map for this frame)
void terrain_frame_begin(uint16_t pivot_x, uint16_t pivot_z)
{
	Snapshot& s = g_snap;
	s.active = game_known() && cfg.hd.on && (cfg.hd.terrain_tess || cfg.hd.ocean);
	s.pivot_x = pivot_x, s.pivot_z = pivot_z;
	s.time = now_s();
	if (!game_known()) return;
	const uint8_t* map = (const uint8_t*)0x8a03e4;
	const uint8_t* types = (const uint8_t*)0x5aa328; // 14 bytes per element type
	uint64_t hash = 1469598103934665603ull;
	for (int i = 0; i < N * N; i++) {
		const uint8_t* e = map + i * 16;
		int16_t h = *(const int16_t*)(e + 4);
		const uint8_t* t = types + (e[0xc] & 15) * 14;
		bool land = (t[0] & 1) || ((t[0] & 0x3c) && (t[13] & 0x80));
		s.G[i] = h;
		s.water[i] = !land;
		s.split[i] = e[0] & 1;
		int row = h + 75 + (e[0xa] ? 75 : 0);
		float* l = s.land + i * 4;
		l[0] = e[0xd], l[1] = (float)(e[0xa] ? std::min(row, 0x3fe) : row), l[2] = e[0xa], l[3] = 0;
		hash = (hash ^ (uint64_t)(uint16_t)h ^ (uint64_t)s.water[i] << 16) * 1099511628211ull;
	}
	hash ^= (uint64_t)(cfg.hd.ocean && cfg.hd.terrain_tess);
	static float prev[N * N]; // the land is shaped by spells: how much, for the log
	if (s.valid && hash != g_map_hash) {
		static int logged;
		int changed = 0;
		for (int i = 0; i < N * N; i++) changed += prev[i] != s.G[i];
		if (changed && logged++ < 40) logf("terrain: the land changed at %d points", changed);
	}
	if (hash != g_map_hash) memcpy(prev, s.G, sizeof prev);
	if (s.active && cfg.hd.terrain_tess && cfg.hd.land_paint) read_land_tables();
	if (!s.valid || hash != g_map_hash) build_seabed(s); // the map changes when the land is shaped
	g_map_hash = hash;
	s.valid = true;
}

// ---------------------------------------------------------------- the smooth surface (CPU; the GPU has the same)
static inline float tangent(float a, float b) { return a * b <= 0 ? 0 : 2 * a * b / (a + b); }
static inline float hermite(float p0, float p1, float m0, float m1, float t)
{
	float t2 = t * t, t3 = t2 * t;
	return (2 * t3 - 3 * t2 + 1) * p0 + (t3 - 2 * t2 + t) * m0 + (-2 * t3 + 3 * t2) * p1 + (t3 - t2) * m1;
}
static inline float pchip(float a, float b, float c, float d, float t) { return hermite(b, c, tangent(b - a, c - b), tangent(c - b, d - c), t); }

static inline float bspline(float a, float b, float c, float d, float t)
{
	float t2 = t * t, t3 = t2 * t, s = 1 - t;
	return (s * s * s * a + (3 * t3 - 6 * t2 + 4) * b + (-3 * t3 + 3 * t2 + 3 * t + 1) * c + t3 * d) / 6;
}

// a cubic B-spline over a wrapping n x n grid of st floats a point, its c-th
static float spline_at(const float* f, int n, int st, int c, float x, float z)
{
	int cx = (int)floorf(x), cz = (int)floorf(z);
	float q[4];
	for (int j = 0; j < 4; j++) {
		const float* row = f + ((cz + j - 1) & (n - 1)) * n * st + c;
		q[j] = bspline(row[((cx - 1) & (n - 1)) * st], row[(cx & (n - 1)) * st], row[((cx + 1) & (n - 1)) * st], row[((cx + 2) & (n - 1)) * st], x - cx);
	}
	return bspline(q[0], q[1], q[2], q[3], z - cz);
}

// The coast's points lie on the grid, so the waterline would run along it too, straight with square corners. Along the
// water's edge the surface (and its colours) is taken from a little to the side instead, up to a cell: bends 4, 1 and
// half a cell apart, the same on every frame and where the map wraps. (Tried on the 42 maps of the game's levels: with
// more, or finer bends, slopes get dents and the coast breaks into specks.)
static const int WN = 2 * N;
static const float* shift_field() // x, z per half cell
{
	static const std::vector<float> f = [] {
		std::vector<float> o(WN * WN * 2, 0.f), a;
		uint32_t seed = 0x2545f491u;
		for (auto [n, amp] : { std::pair(N / 4, 2.f), std::pair(N, 1.4f), std::pair(WN, 0.35f) }) {
			a.resize(n * n * 2);
			for (float& v : a) seed ^= seed << 13, seed ^= seed >> 17, seed ^= seed << 5, v = amp * ((seed & 0xffffff) / float(0x7fffff) - 1);
			for (int i = 0; i < WN * WN * 2; i++)
				o[i] += n == WN ? a[i] : spline_at(a.data(), n, 2, i & 1, float(i / 2 % WN) * n / WN, float(i / 2 / WN) * n / WN);
		}
		for (float& v : o) v = std::clamp(v, -0.95f, 0.95f); // less than a cell: the game draws no land further out
		return o;
	}();
	return f.data();
}
static void shore_shift(const Snapshot& s, float& mx, float& mz)
{
	float w = spline_at(s.shore, N, 1, 0, mx, mz);
	if (w <= 0) return;
	float x = 2 * mx, z = 2 * mz;
	mx += w * spline_at(shift_field(), WN, 2, 0, x, z), mz += w * spline_at(shift_field(), WN, 2, 1, x, z);
}

// Height at map coordinates (cells, any range: the map wraps). Two surfaces through the map's 4 x 4 points around:
// a monotone cubic that passes through every point (hills keep their heights, flat stays flat), and near the water's
// edge a cubic B-spline, which doesn't pass through them but smooths: the coast is a ring of height 0 points on the
// grid, a staircase on every diagonal, and the B-spline's waterline runs along it as a natural curve. (SMOOTH_CS is
// the same on the GPU.)
static float smooth_h(const Snapshot& s, float mx, float mz)
{
	shore_shift(s, mx, mz);
	const float* H = s.H;
	int cx = (int)floorf(mx), cz = (int)floorf(mz);
	float u = mx - cx, v = mz - cz;
	float r[4], q[4];
	for (int j = 0; j < 4; j++) {
		const float* row = H + wrap(cz + j - 1) * N;
		float a = row[wrap(cx - 1)], b = row[wrap(cx)], c = row[wrap(cx + 1)], d = row[wrap(cx + 2)];
		r[j] = pchip(a, b, c, d, u);
		q[j] = bspline(a, b, c, d, u);
	}
	float hp = pchip(r[0], r[1], r[2], r[3], v), hb = bspline(q[0], q[1], q[2], q[3], v);
	float w = std::clamp((fabsf(hp - 2.f) - 12.f) / 36.f, 0.f, 1.f);
	w = w * w * (3 - 2 * w);
	return hb + (hp - hb) * w;
}

// the game's own ground: the cell's two flat triangles, split as the cell's flag says (as 0x4ebd10 does)
static float ground_h(const Snapshot& s, float mx, float mz)
{
	int cx = (int)floorf(mx), cz = (int)floorf(mz);
	float u = mx - cx, v = mz - cz;
	int x0 = wrap(cx), z0 = wrap(cz), x1 = wrap(cx + 1), z1 = wrap(cz + 1);
	float h00 = s.G[z0 * N + x0], h10 = s.G[z0 * N + x1], h01 = s.G[z1 * N + x0], h11 = s.G[z1 * N + x1];
	if (!s.split[z0 * N + x0])
		return u <= v ? h00 + v * (h01 - h00) + u * (h11 - h01) : h00 + u * (h10 - h00) + v * (h11 - h10);
	return u + v < 1 ? h00 + u * (h10 - h00) + v * (h01 - h00) : h11 + (1 - u) * (h01 - h11) + (1 - v) * (h10 - h11);
}

static inline void map_of(const Snapshot& s, float rx, float rz, float& mx, float& mz)
{
	mx = (2 * rx + s.pivot_x) / 512.f, mz = (2 * rz + s.pivot_z) / 512.f;
}

// A sea cell beside the coast: a bend of the shore (up to a cell) can lift its ground out of the water, so its ground is
// drawn under the new sea as the land's is
static bool shore_sea(const Snapshot& s, int cx, int cz)
{
	int x0 = wrap(cx), z0 = wrap(cz) * N, x1 = wrap(cx + 1), z1 = wrap(cz + 1) * N;
	return s.water[z0 + x0] && s.water[z0 + x1] && s.water[z1 + x0] && s.water[z1 + x1] &&
	       (s.shore[z0 + x0] >= 1 || s.shore[z0 + x1] >= 1 || s.shore[z1 + x0] >= 1 || s.shore[z1 + x1] >= 1);
}

static bool open_sea(const Snapshot& s, float mx, float mz)
{
	int cx = (int)floorf(mx), cz = (int)floorf(mz);
	return s.water[wrap(cz) * N + wrap(cx)] && s.water[wrap(cz) * N + wrap(cx + 1)] && s.water[wrap(cz + 1) * N + wrap(cx)] &&
	       s.water[wrap(cz + 1) * N + wrap(cx + 1)];
}

// ---------------------------------------------------------------- waves (shared by the GPU and the lift)
// Gerstner waves whose wave vectors repeat across the map (it is a torus of 32768 x 32768 game units): integer
// numbers of waves per map. Deep water dispersion with 30 game units to the metre.
static const int NW = 32, NW_DISP = 12; // all of them shade, the first (longest) NW_DISP move the surface
struct Wave { float kx, kz, w, phase, amp, q, reach; };
static Wave g_waves[NW];
static float g_wave_scale = -1;

static void make_waves()
{
	if (g_wave_scale == cfg.hd.wave_height) return;
	g_wave_scale = cfg.hd.wave_height;
	uint32_t seed = 0x9e3779b9u;
	auto rnd = [&] { seed ^= seed << 13, seed ^= seed >> 17, seed ^= seed << 5; return (seed & 0xffffff) / float(0xffffff); };
	const float PI = 3.14159265f, wind = 0.6f, g = 9.81f * 30.f, L0 = 2600.f, L1 = 22.f;
	for (int i = 0; i < NW; i++) {
		float t = i / float(NW - 1);
		float L = L0 * powf(L1 / L0, t);
		float a = wind + (rnd() * 2 - 1) * (0.6f + 0.9f * t); // spread wide: crossing swells, not parallel bands
		float n = 32768.f / L;
		float nx = roundf(cosf(a) * n), nz = roundf(sinf(a) * n);
		if (nx == 0 && nz == 0) nx = 1;
		Wave& w = g_waves[i];
		w.kx = 2 * PI * nx / 32768.f, w.kz = 2 * PI * nz / 32768.f;
		float k = sqrtf(w.kx * w.kx + w.kz * w.kz);
		w.w = sqrtf(g * k);
		w.phase = rnd() * 2 * PI;
		w.amp = 0.006f * (2 * PI / k) * (0.7f + 0.6f * rnd()) * std::max(cfg.hd.wave_height, 0.f);
		w.q = i < NW_DISP ? 0.75f / std::max(k * w.amp * NW_DISP, 1e-4f) : 0;
		w.q = std::min(w.q, 1.f);
		w.reach = std::max(8.f, 0.05f * 2 * PI / k); // the depth over which it dies out toward the shore
	}
}

static inline float smoothstep_(float a, float b, float x)
{
	float t = std::clamp((x - a) / (b - a), 0.f, 1.f);
	return t * t * (3 - 2 * t);
}

// the sea's height at map coordinates (game units above the sea level)
static float wave_y(const Snapshot& s, float mx, float mz)
{
	float depth = SEA_LEVEL - smooth_h(s, mx, mz);
	float px = mx * 256, pz = mz * 256, y = 0;
	for (int i = 0; i < NW_DISP; i++) {
		const Wave& w = g_waves[i];
		y += w.amp * smoothstep_(0, w.reach, depth) * sinf(w.kx * px + w.kz * pz - w.w * (float)fmod(s.time, 3600.0) + w.phase);
	}
	return std::max(y, -0.5f * std::max(depth, 0.f));
}

// ---------------------------------------------------------------- the lift (proj.cpp, while the game projects)
bool terrain_lifting() { return g_snap.valid && g_snap.active && cfg.hd.terrain_tess; }

int32_t terrain_lift(int32_t ix, int32_t ih, int32_t iz)
{
	const Snapshot& s = g_snap;
	float mx, mz;
	map_of(s, (float)ix, (float)iz, mx, mz);
	if (open_sea(s, mx, mz)) { // boats and what floats: onto the new sea (the game had them on its own waves)
		if (!cfg.hd.ocean || ih > 200) return ih;
		return ih + (int32_t)lroundf(SEA_LEVEL - GAME_SEA + wave_y(s, mx, mz));
	}
	float nh = ih + smooth_h(s, mx, mz) - ground_h(s, mx, mz);
	if (ih >= SEA_LEVEL && nh < SEA_LEVEL) nh = SEA_LEVEL; // what stood on dry land stays out of the water
	return (int32_t)lroundf(nh);
}

// ---------------------------------------------------------------- frame geometry: camera, cells, patches
struct M3f { float m[9]; };
static M3f g_rot, g_irot;
static float g_cam4[4], g_near, g_curve_k;
static bool g_frame_ok;      // the camera is usable this frame
static bool g_tess_on, g_ocean_on;
static size_t g_ocean_at = SIZE_MAX;
static bool g_ocean_drawn;
static std::vector<float> g_patches; // ocean: 4 corners x (rel x, rel z, depth key, 0)
static std::vector<GLint> g_bed;     // the game's sea triangles in the cells of shore_sea: their ground
static std::vector<GLsizei> g_bed_n;
static RState g_bed_st;              // and the state they were drawn with
static float g_sea_tint[3] = { 0.10f, 0.32f, 0.42f };

static M3f inverse3(const M3f& a)
{
	const float* m = a.m;
	float c0 = m[4] * m[8] - m[5] * m[7], c1 = m[5] * m[6] - m[3] * m[8], c2 = m[3] * m[7] - m[4] * m[6];
	float det = m[0] * c0 + m[1] * c1 + m[2] * c2;
	float id = fabsf(det) > 1e-12f ? 1 / det : 0;
	return { { c0 * id, (m[2] * m[7] - m[1] * m[8]) * id, (m[1] * m[5] - m[2] * m[4]) * id, c1 * id, (m[0] * m[8] - m[2] * m[6]) * id,
	           (m[2] * m[3] - m[0] * m[5]) * id, c2 * id, (m[1] * m[6] - m[0] * m[7]) * id, (m[0] * m[4] - m[1] * m[3]) * id } };
}

static void setup_camera()
{
	const ProjCamera& pc = proj_camera();
	g_frame_ok = pc.valid && pc.fx > 0 && pc.fy > 0;
	g_rot = { { pc.rot[0], 0, pc.rot[2], pc.rot[3], pc.rot[4], pc.rot[5], pc.rot[6], pc.rot[7], pc.rot[8] } }; // as the game applies it
	g_irot = inverse3(g_rot);
	g_cam4[0] = pc.cx + pc.ox, g_cam4[1] = pc.cy + pc.oy, g_cam4[2] = pc.fx, g_cam4[3] = pc.fy;
	g_near = pc.near_;
	g_curve_k = 4.f * pc.curve / 4294967296.f;
}

// screen vertex -> camera-relative world (the inverse of the game's projection)
static void rel_of(const TLV& v, float r[3])
{
	float z = 1.f / v.rhw;
	float X = (v.x - g_cam4[0]) * z / g_cam4[2], Y = (g_cam4[1] - v.y) * z / g_cam4[3], Z = z - g_near;
	Y += g_curve_k * (X * X + Z * Z);
	const float* m = g_irot.m;
	r[0] = m[0] * X + m[1] * Y + m[2] * Z, r[1] = m[3] * X + m[4] * Y + m[5] * Z, r[2] = m[6] * X + m[7] * Y + m[8] * Z;
}

// camera-relative world -> view space (game units, z forward)
static void view_of_rel(const float r[3], float e[3])
{
	const float* m = g_rot.m;
	float X = m[0] * r[0] + m[1] * r[1] + m[2] * r[2], Y = m[3] * r[0] + m[4] * r[1] + m[5] * r[2], Z = m[6] * r[0] + m[7] * r[1] + m[8] * r[2];
	e[0] = X, e[1] = Y - g_curve_k * (X * X + Z * Z), e[2] = Z + g_near;
}

// Is this "landscape" draw really the landscape? Its textures are told apart by size only (16x16 cells, or 32x32 with
// the detailed landscape option), and some models are textured with 32x32 tiles too (the stone heads, the standing
// stones). The landscape's vertices are the map's points: on the grid, at the map's height (land) or on the game's sea.
static bool on_the_map(const Snapshot& s, const TLV& v)
{
	float r[3], mx, mz;
	rel_of(v, r);
	map_of(s, r[0], r[2], mx, mz);
	float fx = roundf(mx), fz = roundf(mz);
	int e = wrap((int)fz) * N + wrap((int)fx);
	return fabsf(mx - fx) <= 0.04f && fabsf(mz - fz) <= 0.04f && (s.water[e] ? r[1] >= -4 && r[1] <= 80 : fabsf(r[1] - s.G[e]) <= 4);
}
static bool on_the_map(const Snapshot& s, const DrawCmd& c, const std::vector<TLV>& vs)
{
	for (uint32_t k = c.first; k < c.first + c.count; k++)
		if (!on_the_map(s, vs[k])) return false;
	return true;
}

void terrain_prepare(const std::vector<DrawCmd>& cmds, std::vector<TLV>& vs, std::vector<uint8_t>& tags,
                     std::array<float, 4> (*tex_avg)(Surface*, float, float, float, float))
{
	const Snapshot& s = g_snap;
	setup_camera();
	g_tess_on = g_ocean_on = false;
	g_ocean_at = SIZE_MAX;
	g_ocean_drawn = false;
	g_patches.clear(), g_bed.clear(), g_bed_n.clear();
	if (!s.valid || !g_frame_ok) return;
	// (the far landscape is all the far cells in one draw, below: not a model's)
	for (size_t i = 0; i < cmds.size() && i < tags.size(); i++)
		if (tags[i] == DC_TERRAIN && cmds[i].kind == CMD_TRIS && !proj_far_texture(cmds[i].st.tex) && !on_the_map(s, cmds[i], vs)) tags[i] = DC_OBJECT;
	if (!s.active) return;
	g_tess_on = cfg.hd.terrain_tess != 0;
	g_ocean_on = cfg.hd.ocean && g_tess_on; // its shore and sea bed are the smooth landscape's
	// The far landscape (the cells past the game's detailed ones, all in one texture: proj.cpp). Its triangles cut at the
	// screen's edge aren't on the map (a cell's own draw would go flat for that, this one is all of them), and it has the
	// far sea's cells in it too, which the new sea replaces as it does the game's sea draws: those triangles shrink to a
	// point inside them (which still tells the sea the cell is on screen)
	for (size_t i = 0; g_tess_on && i < cmds.size() && i < tags.size(); i++) {
		const DrawCmd& c = cmds[i];
		if (tags[i] != DC_TERRAIN || c.kind != CMD_TRIS || !proj_far_texture(c.st.tex)) continue;
		for (uint32_t k = c.first; k + 3 <= c.first + c.count; k += 3) {
			TLV* t = &vs[k];
			float r[3], cx = 0, cz = 0, mx, mz;
			for (int j = 0; j < 3; j++) rel_of(t[j], r), cx += r[0] / 3, cz += r[2] / 3;
			map_of(s, cx, cz, mx, mz);
			int x0 = wrap((int)floorf(mx)), z0 = wrap((int)floorf(mz)), x1 = wrap(x0 + 1), z1 = wrap(z0 + 1);
			bool sea = s.water[z0 * N + x0] && s.water[z0 * N + x1] && s.water[z1 * N + x0] && s.water[z1 * N + x1] && !shore_sea(s, x0, z0);
			if (!(g_ocean_on && sea) && on_the_map(s, t[0]) && on_the_map(s, t[1]) && on_the_map(s, t[2])) continue;
			TLV m = t[0];
			m.x = (t[0].x + t[1].x + t[2].x) / 3, m.y = (t[0].y + t[1].y + t[2].y) / 3, m.rhw = (t[0].rhw + t[1].rhw + t[2].rhw) / 3;
			t[0] = t[1] = t[2] = m;
		}
	}
	if (!g_ocean_on) return;
	make_waves();

	// the cells on screen (from the landscape and sea triangles), each with the smallest depth key it was drawn with
	struct Cell { int cx, cz; float key, back; };
	static Cell cells[N * N];
	static uint32_t in[N * N], now; // in this frame's list
	now++;
	size_t last_terrain = SIZE_MAX, first_water = SIZE_MAX, first_other = SIZE_MAX;
	for (size_t i = 0; i < cmds.size() && i < tags.size(); i++) {
		int t = tags[i];
		const DrawCmd& c = cmds[i];
		if (t == DC_TERRAIN) last_terrain = i;
		if (t == DC_WATER && first_water == SIZE_MAX) {
			first_water = i;
			// the level's sea colour: its texture's average (blue, green, purple, red...; its vertex colours are only
			// the game's shading by distance)
			r_texture(c.st.tex); // its colours are measured when it loads, and its draw is replaced, so load it here
			auto a = tex_avg(c.st.tex, 0, 0, 1, 1);
			if (c.st.tex && a[3] > 0.05f) {
				for (int j = 0; j < 3; j++) g_sea_tint[j] = a[j] / a[3];
				static float logged[3];
				if (fabsf(logged[0] - g_sea_tint[0]) + fabsf(logged[1] - g_sea_tint[1]) + fabsf(logged[2] - g_sea_tint[2]) > 0.02f) {
					memcpy(logged, g_sea_tint, sizeof logged);
					logf("terrain: the sea's colour %.3f %.3f %.3f", g_sea_tint[0], g_sea_tint[1], g_sea_tint[2]);
				}
			}
		}
		if (t == DC_OBJECT || t == DC_SPRITE || t == DC_TRANSLUCENT || t == DC_GLOW || t == DC_SHADOW)
			if (first_other == SIZE_MAX) first_other = i;
		if ((t != DC_TERRAIN && t != DC_WATER) || c.kind != CMD_TRIS) continue;
		for (uint32_t k = c.first; k + 3 <= c.first + c.count; k += 3) {
			float r[3], cx = 0, cz = 0;
			for (int j = 0; j < 3; j++) rel_of(vs[k + j], r), cx += r[0] / 3, cz += r[2] / 3;
			float mx, mz;
			map_of(s, cx, cz, mx, mz);
			Cell cl = { (int)floorf(mx), (int)floorf(mz), vs[k].z, vs[k].z };
			if (t == DC_WATER && shore_sea(s, cl.cx, cl.cz)) {
				g_bed_st = c.st;
				g_bed.push_back(k), g_bed_n.push_back(3);
			}
			int e = wrap(cl.cz) * N + wrap(cl.cx);
			if (in[e] != now) in[e] = now, cells[e] = cl;
			else cells[e].key = std::min(cells[e].key, cl.key), cells[e].back = std::max(cells[e].back, cl.back);
		}
	}
	// after the landscape (the coast cells are drawn under the water first), before anything stands on it
	g_ocean_at = last_terrain == SIZE_MAX ? first_water : last_terrain + 1;
	if (first_other < g_ocean_at) g_ocean_at = first_water != SIZE_MAX ? first_water : first_other;
	if (g_ocean_at == SIZE_MAX) return;
	std::vector<Cell> order;
	for (int e = 0; e < N * N; e++) {
		if (in[e] == now) { order.push_back(cells[e]); continue; }
		// beside one of them: the game leaves out what its own flat sea has off the screen, but a wave can lift it into view
		for (int k = 0; k < 9; k++) {
			int dx = k % 3 - 1, dz = k / 3 - 1, j = wrap(e / N + dz) * N + wrap(e % N + dx);
			if (in[j] != now) continue;
			order.push_back({ cells[j].cx - dx, cells[j].cz - dz, cells[j].key, cells[j].back });
			break;
		}
	}
	std::sort(order.begin(), order.end(), [](const Cell& a, const Cell& b) { return a.key > b.key; }); // far to near: waves cover waves behind
	for (const Cell& c : order) {
		int x0 = wrap(c.cx), z0 = wrap(c.cz), x1 = wrap(c.cx + 1), z1 = wrap(c.cz + 1);
		const int at[4] = { z0 * N + x0, z0 * N + x1, z1 * N + x0, z1 * N + x1 };
		if (std::none_of(at, at + 4, [&](int e) { return s.water[e] || s.shore[e] > 0; })) continue; // the water reaches a bit into the land's cells
		// corners back in camera-relative world (unwrapped like the triangles they came from)
		float rx0 = (c.cx * 512.f - s.pivot_x) * 0.5f, rz0 = (c.cz * 512.f - s.pivot_z) * 0.5f;
		const float cs[4][2] = { { 0, 0 }, { 256, 0 }, { 256, 256 }, { 0, 256 } };
		for (auto& o : cs) g_patches.insert(g_patches.end(), { rx0 + o[0], rz0 + o[1], c.back, 0 });
	}
}

// ---------------------------------------------------------------- GPU
static const char* PROJ_GLSL = R"(
layout(location = 0) uniform vec4 u_screen; // game w, h, 1/w, 1/h
layout(location = 1) uniform vec4 u_cam;    // cx, cy, fx, fy (game px, record offset included)
layout(location = 2) uniform vec2 u_jitter;
uniform mat3 u_rot;       // camera-relative world -> view (as the game applies it)
uniform mat3 u_irot;
uniform vec4 u_world;     // near, curvature (view y sinks by it times x^2 + z^2), pivot x, pivot z (map units)
uniform sampler2D u_smooth; // the smooth surface over the map: 8 texels per cell, wraps
vec3 toView(vec3 rel)
{
	vec3 e = u_rot * rel;
	e.y -= u_world.y * (e.x * e.x + e.z * e.z);
	e.z += u_world.x;
	return e;
}
vec4 toClip(vec3 e, float key)
{
	vec2 s = vec2(u_cam.x + u_cam.z * e.x / e.z, u_cam.y - u_cam.w * e.y / e.z) + 0.5;
	vec2 ndc = vec2(s.x * u_screen.z * 2.0 - 1.0, 1.0 - s.y * u_screen.w * 2.0);
	return vec4((ndc + u_jitter) * e.z, key * e.z, e.z);
}
vec2 toScreen(vec3 e) { return vec2(u_cam.x + u_cam.z * e.x / e.z, u_cam.y - u_cam.w * e.y / e.z); }
vec3 fromTLV(vec4 a)
{
	float z = 1.0 / a.w;
	vec3 e = vec3((a.x - u_cam.x) * z / u_cam.z, (u_cam.y - a.y) * z / u_cam.w, z - u_world.x);
	e.y += u_world.y * (e.x * e.x + e.z * e.z);
	return u_irot * e;
}
vec2 mapOf(vec2 relxz) { return (2.0 * relxz + u_world.zw) / 512.0; } // cells
float heightAt(vec2 m) { return textureLod(u_smooth, m / 128.0, 0.0).r; }
// a world normal into view space, tilted with the planet's curvature at view point e
vec3 viewNormal(vec3 nw, vec3 e)
{
	vec3 n = u_rot * nw;
	float zb = e.z - u_world.x;
	n.x += 2.0 * u_world.y * e.x * n.y;
	n.z += 2.0 * u_world.y * zb * n.y;
	return normalize(n);
}
vec3 surfaceNormal(vec2 m) // of the smooth surface, world
{
	const float d = 0.125;
	float hx = heightAt(m + vec2(d, 0.0)) - heightAt(m - vec2(d, 0.0));
	float hz = heightAt(m + vec2(0.0, d)) - heightAt(m - vec2(0.0, d));
	return normalize(vec3(-hx, 2.0 * d * 256.0, -hz));
}
)";

// the smooth surface (smooth_h on the CPU): monotone cubic through the map's points, B-spline at the water's edge, shifted there; 8 texels per cell
static const char* SMOOTH_CS = R"(#version 460 core
layout(local_size_x = 16, local_size_y = 16) in;
layout(r32f, binding = 0) uniform writeonly image2D o_s;
layout(rg16f, binding = 1) uniform writeonly image2D o_shift; // for the ground's colours
layout(binding = 0) uniform sampler2D u_h;
layout(binding = 1) uniform sampler2D u_shore;
layout(binding = 2) uniform sampler2D u_field; // 2 per cell
float H(ivec2 p) { return texelFetch(u_h, p & 127, 0).r; }
float tng(float a, float b) { return a * b <= 0.0 ? 0.0 : 2.0 * a * b / (a + b); }
float herm(float p0, float p1, float m0, float m1, float t)
{
	float t2 = t * t, t3 = t2 * t;
	return (2.0 * t3 - 3.0 * t2 + 1.0) * p0 + (t3 - 2.0 * t2 + t) * m0 + (-2.0 * t3 + 3.0 * t2) * p1 + (t3 - t2) * m1;
}
float pchip(float a, float b, float c, float d, float t) { return herm(b, c, tng(b - a, c - b), tng(c - b, d - c), t); }
float bspl(float a, float b, float c, float d, float t)
{
	float t2 = t * t, t3 = t2 * t, s = 1.0 - t;
	return (s * s * s * a + (3.0 * t3 - 6.0 * t2 + 4.0) * b + (-3.0 * t3 + 3.0 * t2 + 3.0 * t + 1.0) * c + t3 * d) / 6.0;
}
vec4 weights(float t)
{
	float t2 = t * t, t3 = t2 * t, s = 1.0 - t;
	return vec4(s * s * s, 3.0 * t3 - 6.0 * t2 + 4.0, -3.0 * t3 + 3.0 * t2 + 3.0 * t + 1.0, t3) / 6.0;
}
vec2 splineAt(sampler2D f, vec2 p)
{
	ivec2 c = ivec2(floor(p)), n = textureSize(f, 0) - 1;
	vec4 wx = weights(p.x - c.x), wz = weights(p.y - c.y);
	vec2 r = vec2(0.0);
	for (int j = 0; j < 4; j++)
		for (int i = 0; i < 4; i++) r += wx[i] * wz[j] * texelFetch(f, (c + ivec2(i, j) - 1) & n, 0).rg;
	return r;
}
void main()
{
	ivec2 id = ivec2(gl_GlobalInvocationID.xy);
	vec2 m = (vec2(id) + 0.5) / 8.0;
	vec2 shift = splineAt(u_shore, m).r * splineAt(u_field, m * 2.0);
	imageStore(o_shift, id, vec4(shift, 0.0, 0.0));
	m += shift;
	ivec2 c = ivec2(floor(m));
	vec2 f = m - vec2(c);
	float r[4], s[4];
	for (int j = 0; j < 4; j++) {
		ivec2 q = c + ivec2(-1, j - 1);
		float a = H(q), b = H(q + ivec2(1, 0)), cc = H(q + ivec2(2, 0)), d = H(q + ivec2(3, 0));
		r[j] = pchip(a, b, cc, d, f.x);
		s[j] = bspl(a, b, cc, d, f.x);
	}
	float hp = pchip(r[0], r[1], r[2], r[3], f.y), hb = bspl(s[0], s[1], s[2], s[3], f.y);
	imageStore(o_s, id, vec4(mix(hb, hp, smoothstep(0.0, 1.0, clamp((abs(hp - 2.0) - 12.0) / 36.0, 0.0, 1.0)))));
}
)";

// the painted landscape's colours: per light x height row (4 x 4 table entries averaged, in linear light: the palette's
// dithering out), per layer cliff / 4 (0..63) * 5 + footprints / 3 (0..4)
static const char* BAKE_CS = R"(#version 460 core
layout(local_size_x = 8, local_size_y = 8) in;
layout(rgba8, binding = 0) uniform writeonly image2DArray o_c;
uniform usampler2D u_idx; // rows: 1152 bigf0, 32 cliff0, 13 footprints
uniform vec3 u_pal[256];
int at(int i) { return int(texelFetch(u_idx, ivec2(i & 255, i >> 8), 0).r); }
void main()
{
	ivec3 id = ivec3(gl_GlobalInvocationID);
	int k = id.z / 5, f = id.z % 5;
	vec3 s = vec3(0.0);
	for (int y = 0; y < 4; y++)
		for (int x = 0; x < 4; x++) {
			int v = at((id.y * 4 + y) * 256 + id.x * 4 + x);
			v = at(1152 * 256 + min(v + k * 128, 32 * 256 - 1));
			v = at((1152 + 32 + f * 3) * 256 + v);
			s += pow(u_pal[v], vec3(2.2));
		}
	imageStore(o_c, id, vec4(pow(s / 16.0, vec3(1.0 / 2.2)), 1.0));
}
)";

// landscape: the game's triangles (TLV) as patches on the smooth surface
static const char* TERRAIN_VS = R"(
layout(location = 0) in vec4 a_pos;
layout(location = 1) in vec4 a_col;
layout(location = 2) in vec4 a_spec;
layout(location = 3) in vec2 a_uv;
out V { vec3 rel; vec2 scr; vec4 col; vec4 spec; vec2 uv; float key; } o;
void main()
{
	o.rel = fromTLV(a_pos);
	o.scr = a_pos.xy;
	o.col = a_col, o.spec = a_spec, o.uv = a_uv, o.key = a_pos.z;
}
)";
static const char* TERRAIN_TCS = R"(
layout(vertices = 3) out;
in V { vec3 rel; vec2 scr; vec4 col; vec4 spec; vec2 uv; float key; } i[];
out V { vec3 rel; vec2 scr; vec4 col; vec4 spec; vec2 uv; float key; } o[];
uniform vec4 u_tess; // x: game px per segment, y: most segments per edge
float lvl(vec2 a, vec2 b) { return clamp(distance(a, b) / u_tess.x, 1.0, u_tess.y); }
void main()
{
#define I gl_InvocationID
	o[I].rel = i[I].rel, o[I].scr = i[I].scr, o[I].col = i[I].col, o[I].spec = i[I].spec, o[I].uv = i[I].uv, o[I].key = i[I].key;
	if (I == 0) {
		float a = lvl(i[1].scr, i[2].scr), b = lvl(i[2].scr, i[0].scr), c = lvl(i[0].scr, i[1].scr);
		gl_TessLevelOuter[0] = a, gl_TessLevelOuter[1] = b, gl_TessLevelOuter[2] = c;
		gl_TessLevelInner[0] = max(a, max(b, c));
	}
}
)";
static const char* TERRAIN_TES = R"(
layout(triangles, fractional_odd_spacing, ccw) in;
in V { vec3 rel; vec2 scr; vec4 col; vec4 spec; vec2 uv; float key; } i[];
#ifdef SHADOW
uniform mat4 u_lmat;
#else
out vec4 v_col;
flat out vec4 v_colf;
out vec4 v_spec;
flat out vec4 v_specf;
out vec2 v_uv;
out vec4 v_view;
out vec2 v_map;
#endif
void main()
{
	vec3 b = gl_TessCoord;
	precise vec2 xz = i[0].rel.xz * b.x + i[1].rel.xz * b.y + i[2].rel.xz * b.z;
	vec2 m = mapOf(xz);
	vec3 e = toView(vec3(xz.x, heightAt(m), xz.y));
#ifdef SHADOW
	gl_Position = u_lmat * vec4(e, 1.0);
#else
	gl_Position = toClip(e, i[0].key);
	v_col = i[0].col * b.x + i[1].col * b.y + i[2].col * b.z;
	v_spec = i[0].spec * b.x + i[1].spec * b.y + i[2].spec * b.z;
	v_colf = i[0].col, v_specf = i[0].spec;
	v_uv = i[0].uv * b.x + i[1].uv * b.y + i[2].uv * b.z;
	v_view = vec4(e, 1.0);
	v_map = m;
#endif
}
)";
static const char* EMPTY_FS = R"(#version 460 core
void main() {}
)";

// the sea: one patch per cell, (rel x, rel z, depth key)
static const char* OCEAN_VS = R"(
layout(location = 0) in vec4 a_p;
out V { vec2 rel; vec2 scr; float key; float vis; } o;
uniform float u_level;
void main()
{
	o.rel = a_p.xy;
	o.key = a_p.z;
	vec3 e = toView(vec3(a_p.x, u_level, a_p.y));
	o.scr = e.z > 1.0 ? toScreen(e) : vec2(-1e5);
	o.vis = e.z > 1.0 ? 1.0 : 0.0;
}
)";
static const char* OCEAN_TCS = R"(
layout(vertices = 4) out;
in V { vec2 rel; vec2 scr; float key; float vis; } i[];
out V { vec2 rel; vec2 scr; float key; float vis; } o[];
uniform vec4 u_tess;
float lvl(int a, int b) { return clamp(distance(i[a].scr, i[b].scr) / u_tess.x, 1.0, u_tess.y); }
void main()
{
#define I gl_InvocationID
	o[I].rel = i[I].rel, o[I].scr = i[I].scr, o[I].key = i[I].key, o[I].vis = i[I].vis;
	if (I == 0) {
		// off the screen (with room for the waves) or behind: nothing
		vec2 lo = min(min(i[0].scr, i[1].scr), min(i[2].scr, i[3].scr)), hi = max(max(i[0].scr, i[1].scr), max(i[2].scr, i[3].scr));
		vec2 pad = vec2(0.15) / u_screen.zw;
		// past the horizon the planet turns the sea away (its corners wind the other way on the screen, y down)
		float turn = 0.0;
		for (int k = 0; k < 4; k++) { vec2 a = i[k].scr, b = i[(k + 1) & 3].scr; turn += a.x * b.y - b.x * a.y; }
		bool out_ = i[0].vis + i[1].vis + i[2].vis + i[3].vis < 4.0 || any(greaterThan(lo, 1.0 / u_screen.zw + pad)) || any(lessThan(hi, -pad)) || turn > 0.0;
		float e0 = lvl(0, 3), e1 = lvl(0, 1), e2 = lvl(1, 2), e3 = lvl(3, 2);
		gl_TessLevelOuter[0] = out_ ? 0.0 : e0, gl_TessLevelOuter[1] = e1, gl_TessLevelOuter[2] = e2, gl_TessLevelOuter[3] = e3;
		gl_TessLevelInner[0] = max(e1, e3), gl_TessLevelInner[1] = max(e0, e2);
	}
}
)";
static const char* WAVES_GLSL = R"(
const int NW = 32, NW_DISP = 12;
uniform vec4 u_wa[NW]; // kx, kz, omega, phase
uniform vec4 u_wb[NW]; // amplitude, steepness, shore reach
uniform float u_time, u_level;
float depthAt(vec2 m) { return u_level - heightAt(m); }
// Gerstner displacement (game units, world) and the crest compression (1: none, < 0.4: breaking)
vec3 waves(vec2 m, float depth, out float jac)
{
	vec2 p = m * 256.0;
	vec3 d = vec3(0.0);
	float jxx = 1.0, jzz = 1.0, jxz = 0.0;
	for (int k = 0; k < NW_DISP; k++) {
		vec4 a = u_wa[k], b = u_wb[k];
		float amp = b.x * smoothstep(0.0, b.z, depth);
		float th = dot(a.xy, p) - a.z * u_time + a.w;
		float s = sin(th), c = cos(th), kl = length(a.xy);
		vec2 dir = a.xy / kl;
		d += vec3(b.y * amp * dir.x * c, amp * s, b.y * amp * dir.y * c);
		float w = b.y * kl * amp * s;
		jxx -= w * dir.x * dir.x, jzz -= w * dir.y * dir.y, jxz -= w * dir.x * dir.y;
	}
	d.y = max(d.y, -0.5 * max(depth, 0.0)); // troughs that add up don't bare the bed
	jac = jxx * jzz - jxz * jxz;
	return d;
}
// the long waves' surface normal (world), at the patch point m (where the surface is a function of m); the small ones
// come from the FFT ocean (waves.cpp)
vec3 waveNormal(vec2 m, float depth)
{
	vec2 p = m * 256.0;
	vec3 n = vec3(0.0, 1.0, 0.0);
	for (int k = 0; k < NW_DISP; k++) {
		vec4 a = u_wa[k], b = u_wb[k];
		float amp = b.x * smoothstep(0.0, b.z, depth);
		float th = dot(a.xy, p) - a.z * u_time + a.w;
		float kl = length(a.xy);
		float ka = kl * amp;
		vec2 dir = a.xy / kl;
		n.xz -= dir * ka * cos(th);
		n.y -= b.y * ka * sin(th);
	}
	return normalize(n);
}
)";
static const char* OCEAN_TES = R"(
layout(quads, fractional_odd_spacing, ccw) in;
in V { vec2 rel; vec2 scr; float key; float vis; } i[];
out vec4 v_view;
out vec2 v_map;
out float v_jac;
flat out float v_key;
void main()
{
	vec2 t = gl_TessCoord.xy;
	precise vec2 xz = mix(mix(i[0].rel, i[1].rel, t.x), mix(i[3].rel, i[2].rel, t.x), t.y);
	vec2 m = mapOf(xz);
	float jac;
	vec3 d = waves(m, depthAt(m), jac);
	vec3 e = toView(vec3(xz.x + d.x, u_level + d.y, xz.y + d.z));
	gl_Position = toClip(e, i[0].key);
	v_view = vec4(e, 1.0);
	v_map = m;
	v_jac = jac;
	v_key = i[0].key;
}
)";
static const char* OCEAN_FS = R"(
in vec4 v_view;
in vec2 v_map;
in float v_jac;
layout(location = 0) out vec4 o_color;
layout(location = 1) out vec4 o_albedo; // foam, light through the crest, 0, gate
layout(location = 2) out vec4 o_normal;
layout(location = 3) out vec4 o_emit;
layout(location = 4) out vec4 o_depth;
uniform sampler2D u_under;    // what was drawn before the sea: colour
uniform sampler2D u_underz;   // and view depth, class
uniform vec2 u_target;        // target size (px)
uniform vec3 u_tint;          // the level's sea colour (its texture)
uniform vec4 u_water;         // x clarity, y foam, z detail, w sun (for caustics)
float hash(vec2 p) { return fract(sin(dot(p, vec2(127.1, 311.7))) * 43758.5453); }
float vnoise(vec2 p)
{
	vec2 i = floor(p), f = fract(p);
	vec2 u = f * f * (3.0 - 2.0 * f);
	return mix(mix(hash(i), hash(i + vec2(1, 0)), u.x), mix(hash(i + vec2(0, 1)), hash(i + vec2(1, 1)), u.x), u.y);
}
float fbm(vec2 p)
{
	float s = 0.0, a = 0.5;
	for (int k = 0; k < 4; k++) s += a * vnoise(p), p = p * 2.03 + vec2(17.1, 5.3), a *= 0.5;
	return s;
}
// value noise repeating every per lattice cells: the same pattern after each turn around the world
float pnoise(vec2 p, float per)
{
	vec2 i = floor(p), f = fract(p), u = f * f * (3.0 - 2.0 * f);
	vec2 a = mod(i, per), b = mod(i + 1.0, per);
	return mix(mix(hash(a), hash(vec2(b.x, a.y)), u.x), mix(hash(vec2(a.x, b.y)), hash(b), u.x), u.y);
}
// light focused by the waves on the bed: two drifting ridged layers
float caustic(vec2 p, float t)
{
	float c = 0.0;
	for (int k = 0; k < 2; k++) {
		vec2 q = p * (k == 0 ? 1.0 : 1.7) + vec2(t * 0.13, -t * 0.09) * (k == 0 ? 1.0 : -1.3);
		float n = fbm(q + fbm(q * 0.7 + t * 0.05) * 1.3);
		c += pow(1.0 - abs(n * 2.0 - 1.0), 6.0);
	}
	return c * 0.5;
}
void main()
{
	vec2 pdx = dFdx(v_map) * 256.0, pdy = dFdy(v_map) * 256.0; // before any discard
	vec2 suv = gl_FragCoord.xy / u_target;
	float zw = v_view.z;
	vec2 under = texture(u_underz, suv).rg;
	if (under.r > 0.0 && under.r < zw * 0.99998) discard; // land in front of the water
	float depth = depthAt(v_map);
	// the long waves, plus the wind sea's ripples (FFT cascades), which die out at the water's edge
	vec3 ng = waveNormal(v_map, depth);
	vec2 fslope;
	float fvar;
	vec3 chop;
	fftWaves(v_map * 256.0, pdx, pdy, fslope, fvar, chop);
	// gusts: patches of rougher and calmer water drifting with the wind (they come round exactly each hour, and repeat
	// once around the world)
	float gust = 0.6 * pnoise(v_map / 16.0 + u_time * vec2(16.0, 8.0) / 3600.0, 8.0) +
	             0.4 * pnoise(v_map / 6.4 + vec2(3.7, 1.3) + u_time * vec2(40.0, 20.0) / 3600.0, 20.0);
	float ripple = smoothstep(0.0, 3.0, depth) * u_water.z * u_finv.w * mix(0.4, 1.35, smoothstep(0.2, 0.8, gust));
	vec2 slope = -ng.xz / ng.y + fslope * ripple;
	vec3 nw = normalize(vec3(-slope.x, 1.0, -slope.y));
	vec3 n = viewNormal(nw, v_view.xyz);
	vec3 dir = normalize(v_view.xyz);
	vec3 up = viewNormal(vec3(0.0, 1.0, 0.0), v_view.xyz);
	float cosv = max(abs(dot(dir, up)), 0.12);

	// the bed through the water. Its depth comes from the height field everywhere (the game draws the coast's cells,
	// with water painted into their textures, but not the open sea's), so nothing changes at a cell's edge; the drawn
	// coast shows through only where it is barely under, then gives way to the sea bed's sand.
	float d = max(depth, 0.0);
	float path = d / cosv;
	vec3 sand = vec3(0.50, 0.44, 0.31) * (0.75 + 0.5 * fbm(v_map * 2.3));
	vec3 bed = sand;
	if (under.r > zw) {
		vec2 ruv = suv + n.xy * vec2(1.0, 1.0) * 0.03 * clamp(d / 40.0, 0.0, 1.0) * vec2(u_target.y / u_target.x, 1.0);
		vec2 r2 = texture(u_underz, ruv).rg;
		vec3 drawn = texture(u_under, r2.r > zw ? ruv : suv).rgb;
		bed = mix(drawn, sand, smoothstep(1.0, 6.0, d));
	}
	// light focused on the bed (sunny, shallow)
	bed *= 1.0 + u_water.w * exp(-d / 90.0) * (caustic(v_map * 3.2, u_time) * 1.1 - 0.2);

	// absorption and scattering along the way
	// absorption follows the level's own sea colour (blue, green, purple, red...): what the colour lacks goes first
	vec3 hue = u_tint / max(max(u_tint.r, max(u_tint.g, u_tint.b)), 1e-3);
	vec3 sigma = (0.013 * -log(clamp(hue, 0.04, 1.0)) + 0.004) / max(u_water.x, 0.05);
	vec3 T = exp(-sigma * path);
	vec3 deep = u_tint * 0.4;
	vec3 body = bed * T + deep * (1.0 - T);

	// foam: crests where the waves fold, the swash at the water's edge (running up and back), bands rolling in over the
	// shallows; laced and torn by two drifting noises
	// where the ripples' chop would fold: whitecaps, on the long waves' crests (where they gather)
	vec3 cj = chop * ripple * 1.2;
	float fold = (1.0 - cj.x) * (1.0 - cj.y) - cj.z * cj.z;
	float crest = max(smoothstep(0.62, 0.15, v_jac), smoothstep(0.45, 0.05, fold) * smoothstep(1.0, 0.85, v_jac));
	float pattern = fbm(v_map * 7.0 + vec2(u_time * 0.07, u_time * 0.05));
	float lace = fbm(v_map * 19.0 - vec2(u_time * 0.11, u_time * 0.08));
	float swash = 2.5 + 2.2 * sin(u_time * 0.8 + pattern * 7.0);
	float shore = 1.0 - smoothstep(0.0, swash, d);
	float bands = (1.0 - smoothstep(4.0, 40.0, d)) * smoothstep(0.6, 0.95, sin(d * 0.25 - u_time * 1.1 + pattern * 2.0) * 0.5 + 0.5);
	float cover = clamp(crest * 1.2 + shore * 0.85 + bands * 0.6, 0.0, 1.5);
	float foam = smoothstep(0.45, 0.95, cover * (0.25 + 1.5 * mix(pattern, lace, 0.6))) * u_water.y;
	float lift = clamp(dot(ng.xz, ng.xz) * 4.0 + crest, 0.0, 1.0); // crests the sun can shine through

	o_color = vec4(body, 1.0);
	// b: the ripples too small to see here (averaged in the mip maps) roughen the glints, as slope variance
	o_albedo = vec4(foam, lift, sqrt(clamp(fvar * ripple * ripple / 0.25, 0.0, 1.0)), 1.0);
	o_normal = vec4(n, 1.0);
	o_emit = vec4(0.0);
	o_depth = vec4(zw, 4.0, 0.0, 1.0);
}
)";

static GLuint p_smooth, p_terrain, p_terrain_shadow, p_ocean;
static GLuint t_h, t_shore, t_field, t_smooth, t_shift, t_under_col, t_under_dep;
static GLuint p_bake, t_land, t_disp, t_idx, t_landcol, t_prints; // the painted landscape
static bool g_paint_on;
static int g_under_w, g_under_h;
static GLuint g_ocean_vao, g_ocean_vbo;
static size_t g_ocean_vbo_size;
static float g_tess_px = 4, g_vw = 1, g_vh = 1;

GLuint gl_program(const char* name, std::initializer_list<std::pair<GLenum, std::string>> stages)
{
	GLuint p = glCreateProgram();
	std::vector<GLuint> sh;
	for (auto& st : stages) {
		GLuint s = glCreateShader(st.first);
		const char* src = st.second.c_str();
		glShaderSource(s, 1, &src, nullptr);
		glCompileShader(s);
		GLint ok;
		glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
		if (!ok) {
			char log[4096];
			glGetShaderInfoLog(s, sizeof log, nullptr, log);
			logf("shader %s (stage %x) failed:\n%s", name, st.first, log);
		}
		glAttachShader(p, s);
		sh.push_back(s);
	}
	glLinkProgram(p);
	GLint ok;
	glGetProgramiv(p, GL_LINK_STATUS, &ok);
	if (!ok) {
		char log[4096];
		glGetProgramInfoLog(p, sizeof log, nullptr, log);
		logf("program %s link failed:\n%s", name, log);
		glDeleteProgram(p);
		p = 0;
	}
	for (GLuint s : sh) glDeleteShader(s);
	return p;
}

static void init_gpu()
{
	static bool done;
	if (done) return;
	done = true;
	std::string head = "#version 460 core\n", proj = PROJ_GLSL;
	p_smooth = gl_program("smooth landscape", { { GL_COMPUTE_SHADER, SMOOTH_CS } });
	p_terrain = gl_program("landscape", { { GL_VERTEX_SHADER, head + proj + TERRAIN_VS },
	                                { GL_TESS_CONTROL_SHADER, head + TERRAIN_TCS },
	                                { GL_TESS_EVALUATION_SHADER, head + proj + TERRAIN_TES },
	                                { GL_FRAGMENT_SHADER, r_game_fs("#define TESS\n" + proj) } });
	p_terrain_shadow = gl_program("landscape shadow", { { GL_VERTEX_SHADER, head + proj + TERRAIN_VS },
	                                              { GL_TESS_CONTROL_SHADER, head + TERRAIN_TCS },
	                                              { GL_TESS_EVALUATION_SHADER, head + "#define SHADOW\n" + proj + TERRAIN_TES },
	                                              { GL_FRAGMENT_SHADER, EMPTY_FS } });
	p_ocean = gl_program("sea", { { GL_VERTEX_SHADER, head + proj + OCEAN_VS },
	                        { GL_TESS_CONTROL_SHADER, head + "layout(location = 0) uniform vec4 u_screen;\n" + OCEAN_TCS },
	                        { GL_TESS_EVALUATION_SHADER, head + proj + WAVES_GLSL + OCEAN_TES },
	                        { GL_FRAGMENT_SHADER, head + proj + WAVES_GLSL + FFT_WAVES_GLSL + OCEAN_FS } });
	p_bake = gl_program("landscape colours", { { GL_COMPUTE_SHADER, BAKE_CS } });
	auto params = [](GLuint t, GLenum min, GLenum wrap) {
		glTextureParameteri(t, GL_TEXTURE_MIN_FILTER, min);
		glTextureParameteri(t, GL_TEXTURE_MAG_FILTER, min == GL_NEAREST ? GL_NEAREST : GL_LINEAR);
		glTextureParameteri(t, GL_TEXTURE_WRAP_S, wrap);
		glTextureParameteri(t, GL_TEXTURE_WRAP_T, wrap);
	};
	auto make = [&](GLuint& t, GLenum fmt, int n, GLenum min) {
		glCreateTextures(GL_TEXTURE_2D, 1, &t);
		glTextureStorage2D(t, 1, fmt, n, n);
		params(t, min, GL_REPEAT);
	};
	make(t_h, GL_R32F, N, GL_NEAREST), make(t_shore, GL_R32F, N, GL_NEAREST), make(t_field, GL_RG32F, WN, GL_NEAREST);
	make(t_smooth, GL_R32F, N * 8, GL_LINEAR), make(t_shift, GL_RG16F, N * 8, GL_LINEAR);
	glTextureSubImage2D(t_field, 0, 0, 0, WN, WN, GL_RG, GL_FLOAT, shift_field());
	glCreateTextures(GL_TEXTURE_2D, 1, &t_land);
	glTextureStorage2D(t_land, 1, GL_RGBA16F, N, N);
	params(t_land, GL_LINEAR, GL_REPEAT);
	glCreateTextures(GL_TEXTURE_2D, 1, &t_disp);
	glTextureStorage2D(t_disp, 9, GL_R16F, 256, 256);
	params(t_disp, GL_LINEAR_MIPMAP_LINEAR, GL_REPEAT);
	glCreateTextures(GL_TEXTURE_2D, 1, &t_idx);
	glTextureStorage2D(t_idx, 1, GL_R8UI, 256, IDX_ROWS);
	params(t_idx, GL_NEAREST, GL_CLAMP_TO_EDGE);
	glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &t_landcol);
	glTextureStorage3D(t_landcol, 1, GL_RGBA8, LC_W, LC_H, LC_LAYERS);
	params(t_landcol, GL_LINEAR, GL_CLAMP_TO_EDGE);
	glCreateTextures(GL_TEXTURE_2D, 1, &t_prints);
	glTextureStorage2D(t_prints, 13, GL_R8, N * 32, N * 32);
	params(t_prints, GL_LINEAR_MIPMAP_LINEAR, GL_REPEAT);
	for (int l = 0; l < 13; l++) glClearTexImage(t_prints, l, GL_RED, GL_UNSIGNED_BYTE, nullptr);
	if (p_terrain) {
		const char* names[5] = { "u_land", "u_disp", "u_landcol", "u_foot", "u_shift" };
		for (int k = 0; k < 5; k++) glProgramUniform1i(p_terrain, glGetUniformLocation(p_terrain, names[k]), 9 + k);
	}
	glCreateVertexArrays(1, &g_ocean_vao);
	glCreateBuffers(1, &g_ocean_vbo);
	glVertexArrayVertexBuffer(g_ocean_vao, 0, g_ocean_vbo, 0, 16);
	glEnableVertexArrayAttrib(g_ocean_vao, 0);
	glVertexArrayAttribFormat(g_ocean_vao, 0, 4, GL_FLOAT, GL_FALSE, 0);
	glVertexArrayAttribBinding(g_ocean_vao, 0, 0);
	logf("terrain: programs %s %s %s %s %s", p_smooth ? "ok" : "FAILED", p_terrain ? "ok" : "FAILED", p_terrain_shadow ? "ok" : "FAILED", p_ocean ? "ok" : "FAILED", p_bake ? "ok" : "FAILED");
}

static void set_proj(GLuint p)
{
	glUseProgram(p);
	glUniform4f(0, g_vw, g_vh, 1.f / g_vw, 1.f / g_vh);
	glUniform4fv(1, 1, g_hd_cam);
	glUniform2fv(2, 1, g_hd_jitter);
	glUniformMatrix3fv(glGetUniformLocation(p, "u_rot"), 1, GL_TRUE, g_rot.m);
	glUniformMatrix3fv(glGetUniformLocation(p, "u_irot"), 1, GL_TRUE, g_irot.m);
	glUniform4f(glGetUniformLocation(p, "u_world"), g_near, g_curve_k, (float)g_snap.pivot_x, (float)g_snap.pivot_z);
	glUniform1i(glGetUniformLocation(p, "u_smooth"), 7);
	glUniform4f(glGetUniformLocation(p, "u_tess"), g_tess_px, 64, 0, 0);
}

// the painted landscape's data to the GPU: corners every frame; tables, detail and colours when they change; footprints by cell
static void land_gpu_frame()
{
	uintptr_t app = at_addr<uintptr_t>(0xafc2f4);
	Palette* pal = app ? at_addr<Palette*>(app + 0x6c0) : nullptr; // the game's palette (the 3D's primary has none)
	g_paint_on = cfg.hd.land_paint && g_lt.valid && p_bake && pal;
	static int land_row; // the colour table's first land row (below it the game paints its shallows)
	glProgramUniform4f(p_terrain, glGetUniformLocation(p_terrain, "u_paint"), g_paint_on ? 1.f : 0.f, std::max(cfg.hd.land_detail, 0.f),
	                   std::max(cfg.hd.land_materials, 0.f), g_ocean_on ? (float)land_row : 0.f);
	static int logged = -1;
	if (logged != (int)g_paint_on)
		logged = g_paint_on, logf("terrain: ground painted per pixel %s", g_paint_on ? "on" : !cfg.hd.land_paint ? "off" : g_lt.valid ? "off (no palette)" : "off (the game's tables not found)");
	if (!g_paint_on) return;
	glTextureSubImage2D(t_land, 0, 0, 0, N, N, GL_RGBA, GL_FLOAT, g_snap.land);
	if (g_lt.disp_new) {
		static float f[65536];
		for (int i = 0; i < 65536; i++) f[i] = g_lt.disp[i];
		glTextureSubImage2D(t_disp, 0, 0, 0, 256, 256, GL_RED, GL_FLOAT, f);
		glGenerateTextureMipmap(t_disp);
		g_lt.disp_new = false;
	}
	static PALETTEENTRY baked[256]; // the palette the colours were baked with (it changes in fades)
	if (g_lt.idx_new || memcmp(baked, pal->e, sizeof baked)) {
		if (g_lt.idx_new) glTextureSubImage2D(t_idx, 0, 0, 0, 256, IDX_ROWS, GL_RED_INTEGER, GL_UNSIGNED_BYTE, g_lt.idx.data());
		g_lt.idx_new = false;
		memcpy(baked, pal->e, sizeof baked);
		// the first row whose colour (middle light) leaves the water's (rows 0..39)
		auto row_rgb = [&](int r, float* o) {
			o[0] = o[1] = o[2] = 0;
			for (int c = 96; c < 160; c++) {
				const PALETTEENTRY& e = baked[g_lt.idx[r * 256 + c]];
				o[0] += e.peRed / 64.f, o[1] += e.peGreen / 64.f, o[2] += e.peBlue / 64.f;
			}
		};
		float w[3] = {}, t[3];
		for (int r = 0; r < 40; r++) {
			row_rgb(r, t);
			for (int j = 0; j < 3; j++) w[j] += t[j] / 40;
		}
		land_row = 0;
		for (int r = 40; r < BIGF_ROWS && !land_row; r++)
			if (row_rgb(r, t), fabsf(t[0] - w[0]) + fabsf(t[1] - w[1]) + fabsf(t[2] - w[2]) > 60) land_row = r;
		static int logged_row = -1;
		if (land_row != logged_row) logged_row = land_row, logf("terrain: ground colours baked, first land row %d", land_row);
		float p[256 * 3];
		for (int i = 0; i < 256; i++) p[i * 3] = baked[i].peRed / 255.f, p[i * 3 + 1] = baked[i].peGreen / 255.f, p[i * 3 + 2] = baked[i].peBlue / 255.f;
		glUseProgram(p_bake);
		glUniform3fv(glGetUniformLocation(p_bake, "u_pal"), 256, p);
		glBindTextureUnit(0, t_idx);
		glBindSampler(0, 0);
		glBindImageTexture(0, t_landcol, 0, GL_TRUE, 0, GL_WRITE_ONLY, GL_RGBA8);
		glDispatchCompute(LC_W / 8, LC_H / 8, LC_LAYERS);
		glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT);
	}
	for (auto& c : g_lt.prints)
		glTextureSubImage2D(t_prints, 0, (c.first & (N - 1)) * 32, (c.first / N) * 32, 32, 32, GL_RED, GL_UNSIGNED_BYTE, c.second.data());
	if (!g_lt.prints.empty()) glGenerateTextureMipmap(t_prints), g_lt.prints.clear();
}

// before the frame's 3D is drawn: the height field to the GPU, programs set up
void terrain_gpu_frame(int vw, int vh, int sw, bool lit)
{
	if (!lit || !g_frame_ok || (!g_tess_on && !g_ocean_on)) {
		g_tess_on = g_ocean_on = false;
		return;
	}
	init_gpu();
	if (!p_smooth || !p_terrain || !p_terrain_shadow) g_tess_on = false;
	if (!p_smooth || !p_ocean) g_ocean_on = false;
	if (!g_tess_on && !g_ocean_on) return;
	g_vw = (float)vw, g_vh = (float)vh;
	// tessellation density: about tess_detail window pixels per segment
	g_tess_px = std::max(cfg.hd.tess_detail, 2.f) * vw / std::max(sw, 1);
	static uint64_t smoothed;
	if (smoothed != g_map_hash) { // the land changed
		smoothed = g_map_hash;
		glTextureSubImage2D(t_h, 0, 0, 0, N, N, GL_RED, GL_FLOAT, g_snap.H);
		glTextureSubImage2D(t_shore, 0, 0, 0, N, N, GL_RED, GL_FLOAT, g_snap.shore);
		glUseProgram(p_smooth);
		const GLuint in[3] = { t_h, t_shore, t_field }, out[2] = { t_smooth, t_shift };
		glBindTextures(0, 3, in);
		glBindSamplers(0, 3, nullptr);
		glBindImageTextures(0, 2, out);
		glDispatchCompute(N * 8 / 16, N * 8 / 16, 1);
		glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT | GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
	}
	if (g_tess_on) set_proj(p_terrain), set_proj(p_terrain_shadow), land_gpu_frame();
	if (g_ocean_on) {
		set_proj(p_ocean);
		make_waves();
		float wa[NW * 4], wb[NW * 4];
		for (int i = 0; i < NW; i++) {
			const Wave& w = g_waves[i];
			wa[i * 4] = w.kx, wa[i * 4 + 1] = w.kz, wa[i * 4 + 2] = w.w, wa[i * 4 + 3] = w.phase;
			wb[i * 4] = w.amp, wb[i * 4 + 1] = w.q, wb[i * 4 + 2] = w.reach, wb[i * 4 + 3] = 0;
		}
		glUniform4fv(glGetUniformLocation(p_ocean, "u_wa"), NW, wa);
		glUniform4fv(glGetUniformLocation(p_ocean, "u_wb"), NW, wb);
		glUniform1f(glGetUniformLocation(p_ocean, "u_time"), (float)fmod(g_snap.time, 3600.0));
		glUniform1f(glGetUniformLocation(p_ocean, "u_level"), SEA_LEVEL);
		glUniform3fv(glGetUniformLocation(p_ocean, "u_tint"), 1, g_sea_tint);
		glUniform4f(glGetUniformLocation(p_ocean, "u_water"), cfg.hd.water_clarity, cfg.hd.foam, 1.0f, std::min(cfg.hd.sun, 1.5f));
		fft_waves_update(g_snap.time, std::max(cfg.hd.wave_height, 0.f));
		glUseProgram(p_ocean);
		glUniform1i(glGetUniformLocation(p_ocean, "u_under"), 5);
		glUniform1i(glGetUniformLocation(p_ocean, "u_underz"), 6);
		size_t bytes = g_patches.size() * sizeof(float);
		if (bytes > g_ocean_vbo_size) {
			g_ocean_vbo_size = bytes * 2;
			glNamedBufferData(g_ocean_vbo, g_ocean_vbo_size, nullptr, GL_STREAM_DRAW);
		}
		if (bytes) glNamedBufferSubData(g_ocean_vbo, 0, bytes, g_patches.data());
	}
}

bool terrain_tess_active() { return g_tess_on; }
bool terrain_ocean_active() { return g_ocean_on; }
const float* terrain_sea_tint() { return g_sea_tint; }

// the landscape's program, for a draw with this state
static void use_terrain(const RState& st)
{
	glUseProgram(p_terrain);
	apply_state(st, DC_TERRAIN);
	glBindTextureUnit(7, t_smooth);
	glBindSampler(7, 0);
	if (g_paint_on) {
		GLuint t[5] = { t_land, t_disp, t_landcol, t_prints, t_shift };
		glBindTextures(9, 5, t);
		glBindSamplers(9, 5, nullptr);
	}
	glBindVertexArray(r_vao());
	glPatchParameteri(GL_PATCH_VERTICES, 3);
}

static void draw_ocean()
{
	g_ocean_drawn = true;
	if (g_tess_on && !g_bed.empty()) {
		use_terrain(g_bed_st);
		glMultiDrawArrays(GL_PATCHES, g_bed.data(), g_bed_n.data(), (GLsizei)g_bed.size());
	}
	if (g_patches.empty()) return;
	Target& sc = g_scene;
	if (!t_under_col || g_under_w != sc.w || g_under_h != sc.h) {
		if (t_under_col) glDeleteTextures(1, &t_under_col), glDeleteTextures(1, &t_under_dep);
		glCreateTextures(GL_TEXTURE_2D, 1, &t_under_col);
		glTextureStorage2D(t_under_col, 1, sc.fmt[0], sc.w, sc.h);
		glCreateTextures(GL_TEXTURE_2D, 1, &t_under_dep);
		glTextureStorage2D(t_under_dep, 1, sc.fmt[4], sc.w, sc.h);
		for (GLuint t : { t_under_col, t_under_dep }) {
			glTextureParameteri(t, GL_TEXTURE_MIN_FILTER, t == t_under_col ? GL_LINEAR : GL_NEAREST);
			glTextureParameteri(t, GL_TEXTURE_MAG_FILTER, t == t_under_col ? GL_LINEAR : GL_NEAREST);
			glTextureParameteri(t, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
			glTextureParameteri(t, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		}
		g_under_w = sc.w, g_under_h = sc.h;
	}
	glCopyImageSubData(sc.tex[0], GL_TEXTURE_2D, 0, 0, 0, 0, t_under_col, GL_TEXTURE_2D, 0, 0, 0, 0, sc.w, sc.h, 1);
	glCopyImageSubData(sc.tex[4], GL_TEXTURE_2D, 0, 0, 0, 0, t_under_dep, GL_TEXTURE_2D, 0, 0, 0, 0, sc.w, sc.h, 1);
	glUseProgram(p_ocean);
	glUniform2f(glGetUniformLocation(p_ocean, "u_target"), (float)sc.w, (float)sc.h);
	glBindTextureUnit(5, t_under_col);
	glBindTextureUnit(6, t_under_dep);
	glBindTextureUnit(7, t_smooth);
	fft_waves_bind(p_ocean, 8);
	for (int k = 0; k < 10; k++) glBindSampler(k, 0);
	glEnable(GL_DEPTH_TEST);
	// The game's depth values are per-triangle sort keys, not distances. What hides the sea is found by distance (the
	// fragment shader against what was drawn before); it writes its cell's farthest key, as the game's own sea and
	// shore did, so the sky drawn after it stays behind and everything nearer still shows in front.
	glDepthFunc(GL_ALWAYS);
	glDepthMask(GL_TRUE);
	glDisable(GL_CULL_FACE);
	for (int k = 0; k < 5; k++) {
		glDisablei(GL_BLEND, k);
		glColorMaski(k, k != 3, k != 3, k != 3, k != 3);
	}
	glBindVertexArray(g_ocean_vao);
	glPatchParameteri(GL_PATCH_VERTICES, 4);
	glDrawArrays(GL_PATCHES, 0, (GLsizei)(g_patches.size() / 4));
}

// render.cpp's draw loop asks before each recorded command: true = done here (or dropped)
bool terrain_draw_hook(size_t i, const DrawCmd& c, int tag, bool& rebind)
{
	if (!g_tess_on && !g_ocean_on) return false;
	if (g_ocean_on && !g_ocean_drawn && i >= g_ocean_at) draw_ocean(), rebind = true;
	if (g_ocean_on && tag == DC_WATER) return true; // the game's sea: replaced
	if (g_tess_on && tag == DC_TERRAIN && c.kind == CMD_TRIS) {
		use_terrain(c.st);
		glDrawArrays(GL_PATCHES, c.first, c.count);
		rebind = true;
		return true;
	}
	return false;
}

void terrain_draw_end()
{
	if (g_ocean_on && !g_ocean_drawn) draw_ocean();
}

// the shadow map: the landscape on the same surface (u_lmat bound by the caller's matrix)
void terrain_draw_shadow(const DrawCmd& c, const float* lmat)
{
	glUseProgram(p_terrain_shadow);
	glUniformMatrix4fv(glGetUniformLocation(p_terrain_shadow, "u_lmat"), 1, GL_FALSE, lmat);
	glBindTextureUnit(7, t_smooth);
	glBindSampler(7, 0);
	glBindVertexArray(r_vao());
	glPatchParameteri(GL_PATCH_VERTICES, 3);
	glDrawArrays(GL_PATCHES, c.first, c.count);
}

// the ray tracer: a landscape triangle as n x n triangles on the surface (view space, 9 floats each)
int terrain_rt_triangle(const TLV* v, int n, float* out, int max_tris)
{
	float r[3][3];
	for (int j = 0; j < 3; j++) rel_of(v[j], r[j]);
	auto at = [&](int a, int b, float e[3]) { // barycentric (a/n, b/n, rest)
		float wa = a / float(n), wb = b / float(n), wc = 1 - wa - wb;
		float p[3] = { r[0][0] * wa + r[1][0] * wb + r[2][0] * wc, 0, r[0][2] * wa + r[1][2] * wb + r[2][2] * wc };
		float mx, mz;
		map_of(g_snap, p[0], p[2], mx, mz);
		p[1] = smooth_h(g_snap, mx, mz);
		view_of_rel(p, e);
	};
	int k = 0;
	for (int a = 0; a < n; a++)
		for (int b = 0; a + b < n; b++) {
			if (k + 2 > max_tris) return k;
			float* t = out + k * 9;
			at(a, b, t), at(a + 1, b, t + 3), at(a, b + 1, t + 6), k++;
			if (a + b + 1 < n) {
				t = out + k * 9;
				at(a + 1, b, t), at(a + 1, b + 1, t + 3), at(a, b + 1, t + 6), k++;
			}
		}
	return k;
}
