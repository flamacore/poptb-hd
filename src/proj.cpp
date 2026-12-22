// The game's 3D projection, reimplemented, and real depth for Direct3D.
//
// Populous projects every 3D point on the CPU through two functions (0x46de00, 0x46dbe0) and hands Direct3D only
// screen x/y: rhw is 1.0 and z is the painter's-order index, so a renderer never sees depth. Here:
//  - both projections are replaced by exact copies of the game's integer math that write sub-pixel precise screen
//    coordinates (the game truncated them to its integer grid: geometry wobbles at HD) and remember each point's
//    eye-space position under its exact float screen position;
//  - the primitive record constructors look their vertices up there and store 1/z in the record's rhw, and the
//    emitters no longer overwrite it with 1.0. A primitive whose vertices are not all projected points keeps 1.0.
// So Direct3D (our renderer) gets true perspective rhw per vertex; eye space follows from screen x/y and 1/rhw with
// proj_camera(). The constructors must do the lookup: during the 3D pass the game shifts all records by an offset
// ([0xa68f64], 100 px in x in game), which is 0 again by present time.
// POPHD_PROJCHECK=1 runs the original projection next to the copy and logs any difference in what the game sees.
#include "pophd.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <intrin.h>
#include <unordered_map>

struct GamePoint { int32_t x, y, z; float sx, sy; int32_t light, flags, pad; };
static_assert(sizeof(GamePoint) == 32, "terrain/model point");

// game state the projection reads
#define G(type, addr) (*(type*)(addr))
static inline int32_t m(int i) { return G(int32_t, 0x74a354 + 4 * i); } // 3x3 rotation, 2.14 fixed point
static inline uint8_t* app() { return G(uint8_t*, 0xafc2f4); }
static inline float rec_ox() { return G(float, 0xa68f64); }
static inline float rec_oy() { return G(float, 0xa68f60); }

static std::unordered_map<uint64_t, ProjVert> g_verts; // this frame's projected points by screen position
struct Anchor { float z, fx, fy; };                   // depth, fraction of the screen position the game cut off
static std::unordered_map<uint32_t, Anchor> g_anchors; // object anchors (0x46dbe0) by truncated screen position
static std::unordered_map<uintptr_t, float> g_sprite_rhw; // sprite records with a depth
static ProjCamera g_cam;
static float g_zoom = 1, g_zoom_to = 1; // mouse wheel zoom: now, and where it eases to
static bool g_cam_stale = true;
static bool g_check;
static void* g_orig_de00; // trampolines (validation)
static void* g_orig_dbe0;
static int g_check_calls, g_check_bad;
static int g_tagged, g_untagged; // primitives with / without depth (stats)
static int g_sprites_tagged, g_sprites_untagged;

static inline uint64_t key(float x, float y)
{
	if (x == 0) x = 0; // -0 and +0 are the same place
	if (y == 0) y = 0;
	uint32_t a, b;
	memcpy(&a, &x, 4), memcpy(&b, &y, 4);
	return (uint64_t)a << 32 | b;
}

// the camera of the frame being built: read at its first projected point (the game sets it up just before)
static void update_camera()
{
	g_cam_stale = false;
	uint8_t* a = app();
	g_cam.valid = a && G(uintptr_t, 0x74a350);
	if (!g_cam.valid) return;
	int32_t focal = G(int32_t, G(uintptr_t, 0x74a350) + 0x2a);
	float k = ldexpf(1.f, G(int32_t, 0x87ca68));
	g_cam.fx = G(float, (uintptr_t)a + 0xd00) * focal * ldexpf(1.f, a[0xcf8] - 16) * k;
	g_cam.fy = G(float, (uintptr_t)a + 0xd04) * focal * ldexpf(1.f, a[0xcfc] - 16) * k;
	g_cam.cx = G(int16_t, 0x87caa4), g_cam.cy = G(int16_t, 0x87caa6);
	for (int i = 0; i < 9; i++) g_cam.rot[i] = m(i) / 16384.f;
	g_cam.near_ = (float)G(int32_t, 0x87ca64);
	g_cam.zoom = g_zoom;
	g_cam.curve = (float)G(int32_t, 0x87ca5c);
	uintptr_t cam = G(uintptr_t, 0x74a350); // camera pivot on the map: 2 units per game unit, wraps at 16 bits
	g_cam.pivot_x = G(uint16_t, cam + 0x24), g_cam.pivot_z = G(uint16_t, cam + 0x26);
	g_cam.frame++;
	terrain_frame_begin(g_cam.pivot_x, g_cam.pivot_z);
}

// lift: anything but the landscape's own grid points goes onto the smooth landscape (terrain.cpp)
static void project(GamePoint* p, bool lift)
{
	if (g_cam_stale) update_camera();
	int32_t ix = p->x, ih = p->y, iz = p->z;
	if (lift && terrain_lifting()) ih = terrain_lift(ix, ih, iz);

	// rotation (the game multiplies in 32 bits; keep its wrap-around)
	int32_t X = (int32_t)((uint32_t)iz * (uint32_t)m(2) + (uint32_t)ix * (uint32_t)m(0)) >> 14;
	int32_t Y = (int32_t)((uint32_t)iz * (uint32_t)m(5) + (uint32_t)ih * (uint32_t)m(4) + (uint32_t)ix * (uint32_t)m(3)) >> 14;
	int32_t Z = (int32_t)((uint32_t)iz * (uint32_t)m(8) + (uint32_t)ih * (uint32_t)m(7) + (uint32_t)ix * (uint32_t)m(6)) >> 14;
	// planet curvature: points sink with the square of their distance (the game squares in 32 bits, which wraps past
	// 90 cells; only the wheel zoom reaches that far, so it is kept whole: the same below)
	int64_t d2 = (int64_t)(2 * Z) * (2 * Z) + (int64_t)(2 * X) * (2 * X);
	Y -= (int32_t)((d2 * G(int32_t, 0x87ca5c)) >> 32);
	p->x = X, p->y = Y, p->z = Z;

	uint8_t* a = app();
	int sh_x = a[0xcf8], sh_y = a[0xcfc];
	float scale_x = G(float, (uintptr_t)a + 0xd00), scale_y = G(float, (uintptr_t)a + 0xd04);
	int16_t cx = G(int16_t, 0x87caa4), cy = G(int16_t, 0x87caa6);
	int32_t zn = Z + G(int32_t, 0x87ca64);
	int32_t focal = G(int32_t, G(uintptr_t, 0x74a350) + 0x2a);
	float fx, fy;
	if (zn < 1) { // behind the camera: the game parks the point far off screen
		fx = (float)(int32_t)(0u - ((uint32_t)(int32_t)cx << ((sh_x + 100) & 31)));
		fy = (float)(int32_t)(0u - ((uint32_t)(int32_t)cy << ((sh_y + 100) & 31)));
	} else {
		// the game: ((focal * X) >> (16 - shift)) * ((1 << (k + 16)) / zn) >> 16, all integer
		float k = ldexpf(1.f, G(int32_t, 0x87ca68));
		fx = (float)focal * (float)X * ldexpf(1.f, sh_x - 16) * k / (float)zn;
		fy = (float)focal * (float)Y * ldexpf(1.f, sh_y - 16) * k / (float)zn;
	}
	p->sx = scale_x * fx + (float)cx;
	p->sy = (float)cy - scale_y * fy;
	if (zn >= 1) {
		ProjVert v;
		v.eye[0] = (float)X, v.eye[1] = (float)Y, v.eye[2] = (float)zn;
		v.rel[0] = ix, v.rel[1] = ih, v.rel[2] = iz;
		g_verts[key(p->sx, p->sy)] = v;
	}
}

static void clip_flags(GamePoint* p)
{
	// as 0x46dbe0: the first screen edge the point is beyond (float compared through its bits for "negative")
	uint32_t bx, by;
	memcpy(&bx, &p->sx, 4), memcpy(&by, &p->sy, 4);
	if (bx > 0x80000000u) p->flags |= 2;
	else if ((float)G(int16_t, 0x87ca90) <= p->sx) p->flags |= 4;
	else if (by > 0x80000000u) p->flags |= 8;
	else if ((float)G(int16_t, 0x87ca92) <= p->sy) p->flags |= 0x10;
}

static void check(void* orig, GamePoint* p, bool clip, bool lift)
{
	GamePoint ref = *p;
	((void(__cdecl*)(GamePoint*))orig)(&ref);
	GamePoint mine = *p;
	project(&mine, lift);
	if (clip) clip_flags(&mine);
	g_check_calls++;
	// the game truncates twice (before and after its scale): up to two of its pixels apart
	float tol = std::max(G(float, (uintptr_t)app() + 0xd00), G(float, (uintptr_t)app() + 0xd04)) * 2.01f;
	bool bad = mine.x != ref.x || mine.y != ref.y || mine.z != ref.z || fabsf(mine.sx - ref.sx) > tol || fabsf(mine.sy - ref.sy) > tol;
	if (bad && g_check_bad++ < 20)
		logf("projcheck: in %d,%d,%d -> game %d,%d,%d %.2f,%.2f flags %x, mine %d,%d,%d %.2f,%.2f flags %x", p->x, p->y, p->z, ref.x, ref.y, ref.z,
		     ref.sx, ref.sy, ref.flags, mine.x, mine.y, mine.z, mine.sx, mine.sy, mine.flags);
	*p = mine;
}

// the landscape's grid points are projected from two calls in its builder (0x46cb90); the sea's points too
static void __cdecl h_project(GamePoint* p)
{
	uintptr_t ret = (uintptr_t)_ReturnAddress();
	bool lift = ret != 0x46ce18 && ret != 0x46cf8c;
	if (g_check) return check(g_orig_de00, p, false, lift);
	project(p, lift);
}
static inline uint32_t anchor_key(int x, int y) { return (uint16_t)x | (uint32_t)(uint16_t)y << 16; }

static void __cdecl h_project_clip(GamePoint* p)
{
	if (g_check) check(g_orig_dbe0, p, true, true);
	else project(p, true), clip_flags(p);
	// objects keep their position as the truncated screen point (__ftol): sprites are found again by it
	int32_t zn = p->z + G(int32_t, 0x87ca64);
	if (zn >= 1 && fabsf(p->sx) < 30000 && fabsf(p->sy) < 30000)
		g_anchors[anchor_key((int)p->sx, (int)p->sy)] = { (float)zn, p->sx - (int)p->sx, p->sy - (int)p->sy };
}

// ---------------------------------------------------------------- depth into the primitive records
// The record constructors (thiscall on the record list) copy whole TLVERTEXes (x y z rhw colour specular u v) into
// a new record at [list + 0x20002a], vertex i at record + 0x20 + 0x20 i, then add the record offset to x/y.
struct Tag { uint8_t* rec; int n; float rhw[4]; };

static Tag tag_begin(void* list, const float* const* v, int n, bool depth)
{
	Tag t = { *(uint8_t**)((uint8_t*)list + 0x20002a), n };
	bool all = depth;
	for (int i = 0; i < n && all; i++) {
		auto it = g_verts.find(key(v[i][0], v[i][1]));
		if (it == g_verts.end()) all = false;
		else t.rhw[i] = 1.f / it->second.eye[2];
	}
	if (!all)
		for (int i = 0; i < n; i++) t.rhw[i] = 1.f;
	else
		g_cam.ox = rec_ox(), g_cam.oy = rec_oy();
	(all ? g_tagged : g_untagged)++;
	return t;
}

static void tag_end(const Tag& t, void* list)
{
	if (*(uint8_t**)((uint8_t*)list + 0x20002a) == t.rec) return; // list full or clipped away: nothing written
	for (int i = 0; i < t.n; i++) *(float*)(t.rec + 0x20 + 0x20 * i + 0xc) = t.rhw[i];
}

typedef void(__fastcall* Tri)(void*, void*, const float*, const float*, const float*, uint32_t, uint32_t, uint32_t);
typedef void(__fastcall* Quad)(void*, void*, const float*, const float*, const float*, const float*, uint32_t, uint32_t);
typedef void(__fastcall* ClipQuad)(void*, void*, float*, float*, float*, float*, uint32_t, uint32_t, uint32_t);
typedef void(__fastcall* Tri2)(void*, void*, const float*, const float*, const float*, uint32_t, uint32_t);
static Tri o_tri;
static Quad o_quad;
static ClipQuad o_clipquad;
static Tri2 o_tri2;

// the renderer's records are kept in one 2 MB store (from +0x2a, cursor at +0x20002a, full past +0x1ff82a: then
// records are left out); the frame's use of it limits the wheel zoom
static int g_records_used, g_records_last;
static void __fastcall h_tri(void* list, void*, const float* a, const float* b, const float* c, uint32_t p5, uint32_t p6, uint32_t p7)
{
	const float* v[] = { a, b, c };
	Tag t = tag_begin(list, v, 3, true);
	o_tri(list, nullptr, a, b, c, p5, p6, p7);
	tag_end(t, list);
	g_records_used = std::max(g_records_used, (int)(G(uintptr_t, (uintptr_t)list + 0x20002a) - ((uintptr_t)list + 0x2a)));
}
static void __fastcall h_quad(void* list, void*, const float* a, const float* b, const float* c, const float* d, uint32_t p6, uint32_t p7)
{
	const float* v[] = { a, b, c, d };
	Tag t = tag_begin(list, v, 4, true);
	o_quad(list, nullptr, a, b, c, d, p6, p7);
	tag_end(t, list);
}
// screen-aligned quad the constructor clips to the view (moving vertices): no depth yet
static void __fastcall h_clipquad(void* list, void*, float* a, float* b, float* c, float* d, uint32_t p6, uint32_t p7, uint32_t p8)
{
	const float* v[] = { a, b, c, d };
	Tag t = tag_begin(list, v, 4, false);
	o_clipquad(list, nullptr, a, b, c, d, p6, p7, p8);
	tag_end(t, list);
}
static void __fastcall h_tri2(void* list, void*, const float* a, const float* b, const float* c, uint32_t p5, uint32_t p6)
{
	const float* v[] = { a, b, c };
	Tag t = tag_begin(list, v, 3, true);
	o_tri2(list, nullptr, a, b, c, p5, p6);
	tag_end(t, list);
}

// Sprites (people, effects) are drawn while the draw list dispatcher (0x4673b0) walks its items: an object item
// holds the truncated screen position of the object's anchor at +0xa/+0xc. The sprite gets the anchor's depth for
// all four corners (a billboard) and its sub-pixel position. Sprite records go through one fill function and one emitter (vtable 0x58f52c).
static bool g_in_dispatch;
static uint8_t* volatile g_cur_item;
static void(__cdecl* o_dispatch)();
static void __cdecl h_dispatch()
{
	g_in_dispatch = true;
	o_dispatch();
	g_in_dispatch = false;
	g_cur_item = nullptr;
}

typedef uint32_t(__fastcall* SpriteFill)(void*, void*, float, float, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
static SpriteFill o_sprite_fill;
static uint32_t __fastcall h_sprite_fill(void* rec, void*, float x, float y, uint32_t w, uint32_t h, uint32_t sheet, uint32_t frame, uint32_t flags,
                                     uint32_t p9, uint32_t p10)
{
	uint32_t size = o_sprite_fill(rec, nullptr, x, y, w, h, sheet, frame, flags, p9, p10); // record size
	uint8_t* item = g_cur_item;
	if (!g_in_dispatch || !item) return size;
	uint8_t type = item[0];
	if (type == 1 || type == 0xd || type == 0x1a) {
		auto it = g_anchors.find(anchor_key(*(int16_t*)(item + 0xa), *(int16_t*)(item + 0xc)));
		if (it != g_anchors.end()) {
			g_sprite_rhw[(uintptr_t)rec] = 1.f / it->second.z;
			// the game placed the sprite from the truncated anchor: put back the fraction (smooth motion at HD)
			*(float*)((uint8_t*)rec + 0x24) += it->second.fx;
			*(float*)((uint8_t*)rec + 0x28) += it->second.fy;
			g_sprites_tagged++;
			return size;
		}
	}
	g_sprites_untagged++;
	return size;
}

typedef uint32_t(__fastcall* Emit)(void*);
static Emit o_sprite_emit;
static uint32_t __fastcall h_sprite_emit(void* rec)
{
	float* vb = *(float**)0xa68f58;
	uint32_t r = o_sprite_emit(rec);
	if (*(float**)0xa68f58 != vb) {
		auto it = g_sprite_rhw.find((uintptr_t)rec);
		if (it != g_sprite_rhw.end())
			for (int i = 0; i < 4; i++) vb[8 * i + 3] = it->second;
	}
	return r;
}

// ---------------------------------------------------------------- turned-away landscape
// The landscape builder (0x46d070) keeps a cell's triangle only when its screen area (0x46d970) is > 0: faces turned
// away are left out. The smooth surface turns parts of them back toward the camera, behind hills and along far
// shores, and the sea's waves tip its own far cells: the sky showed through. With the smooth landscape the ones this
// side of the planet's horizon are kept too (the game's item pool can't hold the planet's far side as well).
typedef float(__cdecl* Facing)(GamePoint*, GamePoint*, GamePoint*);
static const Facing o_facing = (Facing)0x46d970;
static float __cdecl h_facing(GamePoint* a, GamePoint* b, GamePoint* c)
{
	float area = o_facing(a, b, c);
	if (area >= 0 || !terrain_lifting()) return area; // facing the camera, off the screen (0), or the game's own look
	// the points are in view space now, sunk with the planet: y -= k (x^2 + z^2); the ground's normal there is the
	// gradient of up . (p + (0, k (x^2 + z^2), 0)), up = the world's up in view space; the eye at (0, 0, -offset)
	float x = (a->x + b->x + c->x) / 3.f, y = (a->y + b->y + c->y) / 3.f, z = (a->z + b->z + c->z) / 3.f;
	float k = 4.f * (float)G(int32_t, 0x87ca5c) / 4294967296.f, uy = m(4) / 16384.f, uz = m(7) / 16384.f;
	float nx = 2 * k * uy * x, ny = uy, nz = uz + 2 * k * uy * z;
	float eye = -(float)G(int32_t, 0x87ca64);
	if (a->z <= eye + 1 || b->z <= eye + 1 || c->z <= eye + 1) return area; // a corner behind the camera: as the game
	bool near_side = nx * -x + ny * -y + nz * (eye - z) > 0;
	return near_side ? -area : area;
}

// ---------------------------------------------------------------- mouse wheel zoom
// The camera setup (0x46e700, each frame before the scene, from its parameters at 0x88f004) sets the eye's distance
// from the pivot along the view (0x87ca64); only the two projections read it, and both are replaced here, so the
// wheel scales it after the setup. Zoomed out the view reaches past the cells the game builds: a circle around the
// pivot (0x46e450, radius in cells = argument / 2: 25, up to 110 for its 220-row table) or a quad (0x46e510, mode
// 0x88f058 = 1). Then a circle as far as the view reaches is built after the setup instead; the landscape builder's
// own facing and screen tests leave out what of it isn't seen.
static void(__cdecl* const o_camera_setup)(void*) = (void(__cdecl*)(void*))0x46e700;
static void(__cdecl* const o_cells_circle)(int) = (void(__cdecl*)(int))0x46e450;
static void(__cdecl* const o_cells_quad)(void*) = (void(__cdecl*)(void*))0x46e510;
static bool g_cells_ours;
static int32_t g_fog_start, g_fog_ours = -1; // the game's distance darkening start (0x89ce45) and ours over it
static uint8_t g_fog_density;               // (0x89ce41)

static const int RECORDS = 0x1ff800;

// ---------------------------------------------------------------- middle-button drag: turn and tilt
// Sideways turns the camera by the game's own yaw (camera +0x32, 2048 a turn, as its arrow keys do). Up and down tilt
// it, which the game can't: its view matrix, copied from the camera each frame by 0x46e030 to 0x74a354 and read only by
// the projections (and the far renderer at 0x472e6f), gets a turn about its x axis, around the pivot. Everything that
// goes on screen goes through those projections, so culling, picking and our own passes (proj_camera) all follow; the
// planet's curvature is applied in the tilted view as the game applies it in its own. Tilting toward the horizon shows
// more of the world: the cells built reach as far as the view (view_radius), within the renderer's record store.
static float g_pitch, g_pitch_to; // radians added to the game's downward view angle (+ steeper)
static float g_yaw_rest;          // yaw steps not applied yet
void proj_drag(float dx, float dy)
{
	uintptr_t cam = game_known() ? G(uintptr_t, 0x74a350) : 0;
	if (!cam) return;
	g_yaw_rest += dx * 1.2f; // ponytail: fixed sensitivity (about a half turn across a 1000-count drag); a setting if asked
	int step = (int)g_yaw_rest;
	g_yaw_rest -= step;
	if (step) G(int16_t, cam + 0x32) = (int16_t)((G(int16_t, cam + 0x32) + step) & 0x7ff), G(uint32_t, 0x87ca1c) |= 0x80;
	float want = std::clamp(g_pitch_to + dy * 0.0015f, -0.2f, 1.05f); // the game looks ~20 degrees down: 9 to 80
	if (want < g_pitch_to && g_records_last > RECORDS * 0.8f) return;    // no further toward the horizon
	g_pitch_to = want;
}

static void(__cdecl* const o_frame_begin)() = (void(__cdecl*)())0x46e030;
static void __cdecl h_frame_begin()
{
	o_frame_begin();
	static auto last = std::chrono::steady_clock::now();
	auto now = std::chrono::steady_clock::now();
	float dt = std::min(std::chrono::duration<float>(now - last).count(), 0.25f);
	last = now;
	if (g_records_last > RECORDS * 0.9f && g_pitch_to < 0) g_pitch_to = std::min(g_pitch_to + 0.01f, 0.f); // back a bit
	g_pitch += (g_pitch_to - g_pitch) * (1 - expf(-dt / 0.08f));
	if (fabsf(g_pitch - g_pitch_to) < 1e-4f) g_pitch = g_pitch_to;
	if (!g_pitch) return;
	float c = cosf(g_pitch), s = sinf(g_pitch);
	int32_t* r = (int32_t*)0x74a354; // rows x, y, z (2.14); the downward angle a = atan2(-r[7], r[4]) grows by g_pitch
	for (int j = 0; j < 3; j++) {
		float y = (float)r[3 + j], z = (float)r[6 + j];
		r[3 + j] = (int32_t)lroundf(c * y + s * z);
		r[6 + j] = (int32_t)lroundf(c * z - s * y);
	}
}

void proj_zoom(float notches)
{
	if (cfg.zoom_out <= 1) return;
	if (notches < 0 && g_records_last > RECORDS * 0.8f) return; // as far as the renderer can hold
	g_zoom_to = std::clamp(g_zoom_to * powf(1.15f, -notches), 0.5f, cfg.zoom_out);
}

// how far from the pivot (cells) ground can be seen: along 64 directions, the farthest point at sea level that is in
// front of the eye, on the screen and this side of the planet's horizon (as h_facing), with room for hills
static int view_radius()
{
	uint8_t* a = app();
	float eye = (float)G(int32_t, 0x87ca64), k = 4.f * (float)G(int32_t, 0x87ca5c) / 4294967296.f;
	float f = (float)G(int32_t, G(uintptr_t, 0x74a350) + 0x2a) * ldexpf(1.f, G(int32_t, 0x87ca68));
	float fx = G(float, (uintptr_t)a + 0xd00) * f * ldexpf(1.f, a[0xcf8] - 16), fy = G(float, (uintptr_t)a + 0xd04) * f * ldexpf(1.f, a[0xcfc] - 16);
	float cx = G(int16_t, 0x87caa4), cy = G(int16_t, 0x87caa6), w = G(int16_t, 0x87ca90), h = G(int16_t, 0x87ca92);
	float r[9];
	for (int i = 0; i < 9; i++) r[i] = m(i) / 16384.f;
	int far_ = 0;
	for (int i = 0; i < 64; i++) {
		float c = cosf(i * 6.2831853f / 64) * 256, s = sinf(i * 6.2831853f / 64) * 256; // a cell is 256 units
		for (int d = far_ + 1; d <= 110; d++) {
			float ix = c * d, iz = s * d;
			float X = iz * r[2] + ix * r[0], Y = iz * r[5] + ix * r[3], Z = iz * r[8] + ix * r[6];
			Y -= k * (X * X + Z * Z);
			float zn = Z + eye;
			if (zn < 1) continue;
			float nx = 2 * k * r[4] * X, nz = r[7] + 2 * k * r[4] * Z;
			if (nx * -X + r[4] * -Y + nz * (-eye - Z) <= 0) continue; // past the horizon
			float sx = cx + fx * X / zn, sy = cy - fy * Y / zn;
			if (sx >= -0.25f * w && sx <= 1.25f * w && sy >= -0.25f * h && sy <= 1.25f * h) far_ = d;
		}
	}
	return std::min(110, (int)(far_ * 1.2f) + 4);
}

static void __cdecl h_camera_setup(void* params)
{
	o_camera_setup(params);
	if (params != (void*)0x88f004) return;
	static auto last = std::chrono::steady_clock::now();
	auto now = std::chrono::steady_clock::now();
	float dt = std::min(std::chrono::duration<float>(now - last).count(), 0.25f);
	last = now;
	if (cfg.zoom_out <= 1) g_zoom_to = 1;
	g_zoom_to = std::clamp(g_zoom_to, 0.5f, std::max(cfg.zoom_out, 1.f));
	if (g_records_last > RECORDS * 0.8f && g_zoom_to > g_zoom) g_zoom_to = g_zoom; // the renderer's record store is nearly full:
	if (g_records_last > RECORDS * 0.9f && g_zoom > 1) g_zoom_to = std::max(g_zoom * 0.98f, 1.f); // no further, or back a bit
	static bool told;
	if (g_records_last > RECORDS * 0.8f && !told) told = true, logf("zoom: the renderer's records are %d%% used at zoom %.2f, no further", g_records_last * 100 / RECORDS, g_zoom);
	g_zoom *= powf(g_zoom_to / g_zoom, 1 - expf(-dt / 0.12f)); // eases in log space
	if (fabsf(g_zoom / g_zoom_to - 1) < 1e-3f) g_zoom = g_zoom_to;
	// the planet's curvature (0x87ca5c, also read by the projections only) bends the ground down around the pivot in
	// view space: with the eye further back alone, the ground between it and the pivot bends out of the view below.
	// Divided by the zoom, the picture is the game's own of a world shrunk by the zoom: the same round planet, more of it.
	if (g_zoom != 1) {
		G(int32_t, 0x87ca64) = (int32_t)(G(int32_t, 0x88f014) * g_zoom);
		G(int32_t, 0x87ca5c) = (int32_t)(G(int32_t, 0x88f004) / g_zoom);
		// and the distance darkening ((z - start)^2 * density, by the item emitter only) scaled as well, for the
		// scene only: the game's own values are back after the frame (proj_frame)
		if (G(int32_t, 0x89ce45) != g_fog_ours) g_fog_start = G(int32_t, 0x89ce45), g_fog_density = G(uint8_t, 0x89ce41);
		g_fog_ours = (int32_t)(g_fog_start * g_zoom);
		G(int32_t, 0x89ce45) = g_fog_ours;
		G(uint8_t, 0x89ce41) = g_fog_density ? (uint8_t)std::clamp((int)lroundf(g_fog_density / (g_zoom * g_zoom)), 1, 255) : 0;
	}
	int radius = g_zoom > 1 || g_pitch < 0 ? view_radius() : 0;
	if (radius > G(int32_t, 0x88f008) / 2) {
		o_cells_circle(2 * radius);
		g_cells_ours = true;
	} else if (g_cells_ours) { // the game's own again
		g_cells_ours = false;
		if (G(int8_t, 0x88f058) == 1) o_cells_quad((void*)0x88f004);
		else o_cells_circle(G(int32_t, 0x88f008));
	}
	static int logged_r;
	if (radius && abs(radius - logged_r) >= 8) logged_r = radius, logf("zoom %.2f: cells to %d around the camera", g_zoom, radius);
}

// The game builds each frame's draw items (0x46 bytes each) in a pool set up once (0x472c10(buffer, 0xc8000):
// 11.7k items); when it is full, items are left out. The landscape's items also take an entry each in a table at
// 0x76108c (8 bytes, 16-bit index read unsigned, about 1.1 MB of free room behind it). Zoomed out there is many times
// more to draw: the pool gets room for 65000 items.
static void(__cdecl* const o_pool)(void*, int) = (void(__cdecl*)(void*, int))0x472c10;
static const int POOL = 65000 * 0x46;
static void __cdecl h_pool(void* buf, int size)
{
	static void* big = VirtualAlloc(nullptr, POOL + 0x100, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE); // slack: items past the end check
	o_pool(big ? big : buf, big ? POOL : size);
}

// The game gathers each texture's triangles in one batch (8192 vertices and indices, at renderer +0x20002e and
// +0x24002e; cursors 0xa68f58 and 0xa68f6c, starts 0xa68f68 and 0xa68f5c, vertex count 0xa68f54) and draws it when
// the texture changes (0x47cff7); an emitter finding the batch full leaves its triangles out. Zoomed out, the sea alone
// is more than that: before each record is emitted (0x47d061), a batch near full is drawn and started again as there.
// The game binds a batch's texture (0x59df90) only as it draws it (0x47cf19); unbound, the split-off part would wear the
// batch before's: the far sea in coast cells or interface art.
typedef int(__fastcall* DrawBatch)(void* renderer, void*, void* vb, int nverts, void* ib, int nidx);
static void __cdecl flush_if_full(uint8_t* r)
{
	int nv = (G(int32_t, 0xa68f58) - G(int32_t, 0xa68f68)) / 32, ni = (G(int32_t, 0xa68f6c) - G(int32_t, 0xa68f5c)) / 2;
	if (std::max(nv, ni) + 1024 <= 0x2000) return;
	if (void* tex = G(void*, 0x59df90)) ((int(__fastcall*)(void*))0x509820)(tex);
	else (*(IDirect3DDevice2**)(r + 0x26))->SetRenderState(D3DRENDERSTATE_TEXTUREHANDLE, 0);
	if (((DrawBatch)0x47d660)(r, nullptr, r + 0x20002e, nv, r + 0x24002e, ni)) {
		static int failed;
		if (!failed++) logf("batch: drawing a full one failed");
	}
	G(uintptr_t, 0xa68f68) = G(uintptr_t, 0xa68f58) = (uintptr_t)(r + 0x20002e);
	G(uintptr_t, 0xa68f5c) = G(uintptr_t, 0xa68f6c) = (uintptr_t)(r + 0x24002e);
	G(uint16_t, 0xa68f54) = 0;
}

// The far landscape. The game keeps 512 detailed cell textures; a cell past those is drawn with its 8x8 picture from a
// whole-map one (0x5d45b0: 128x128 cells as 4x4 pages of 256x256, palette indices, colours at 0x9bc868 in the texture
// format), packed each frame into 6 small shared pages (manager 0xa50320, keys z*128+x+1 for 1..16384) that hold about a
// hundred cells: zoomed out, the rest came out black. Instead the whole map is one 1024x1024 texture here, and the
// draw-time lookup of a cell's key (0x461500 from 0x4fa0bf: the entry's page, its texture object at +0xc, then u0, v0,
// du, dv) answers from it for every cell. Texture objects (0x60 bytes; the far pages' at 0xa64c48) are bound by their
// D3D texture handle at +0x40 (and +0x48) and sorted by +0x4c (0x47c948, 0x509820): ours is a copy of the first page's
// with our handle, its +0x48 and +0x4c kept as that page's.
struct FarEntry { void* page; float u0, v0, du, dv; };
static bool g_far_on;   // the lookup is ours
static Surface* g_far;
static uint8_t g_far_tex[0x60];       // the texture object
static uint8_t g_far_page[0x24];      // a stand-in page: its +0xc is the texture object
static const uintptr_t FAR_PAGE0 = 0xa64c48;
static FarEntry g_far_entry[0x4001];
static std::vector<uint8_t> g_far_seen; // the map and palette as last converted
static void far_update()
{
	if (!game_known() || G(uint8_t, 0x5d45a8) != 3 || !(G(uint32_t, 0x5d45ac) & 8) || !G(uint8_t*, 0x5d45b0)) return;
	if (!g_far) {
		Surface* page = surf_of(G(void*, FAR_PAGE0 + 0x38)); // the game's first far page: its texture format
		if (!page || pf_bpp(page->fmt) != 2 || G(DWORD, FAR_PAGE0 + 0x40) != page->handle) {
			static bool told;
			if (!told) told = true, logf("far landscape: the game's far page is not as expected, left as it is");
			return;
		}
		g_far = new Surface();
		g_far->w = g_far->h = 1024, g_far->fmt = page->fmt, g_far->texture = true;
		g_far->desc.ddsCaps.dwCaps = DDSCAPS_TEXTURE;
		g_far->alloc();
		memcpy(g_far_tex, (void*)FAR_PAGE0, sizeof g_far_tex);
		G(DWORD, (uintptr_t)g_far_tex + 0x40) = tex_handle_for(g_far);
		G(void*, (uintptr_t)g_far_page + 0xc) = g_far_tex;
		for (int k = 1; k <= 0x4000; k++)
			g_far_entry[k] = { g_far_page, ((k - 1) & 127) / 128.f, ((k - 1) >> 7) / 128.f, 1 / 128.f, 1 / 128.f }; // the cell's u, v run 0..1
		g_far_seen.assign(0x100000 + 0x400, 0);
		logf("far landscape: one 1024x1024 texture of the whole map");
	}
	G(uint32_t, (uintptr_t)g_far_tex + 0x48) = G(uint32_t, FAR_PAGE0 + 0x48);
	G(uint32_t, (uintptr_t)g_far_tex + 0x4c) = G(uint32_t, FAR_PAGE0 + 0x4c);
	const uint8_t* map = G(uint8_t*, 0x5d45b0);
	const uint32_t* pal = (const uint32_t*)0x9bc868;
	bool all = memcmp(&g_far_seen[0x100000], pal, 0x400) != 0, any = all;
	if (all) memcpy(&g_far_seen[0x100000], pal, 0x400);
	for (int i = 0; i < 4096; i++) { // source rows of 256: page row i>>10, page column (i>>8)&3, row i&255
		const uint8_t* src = map + (size_t)i * 256;
		if (!all && !memcmp(&g_far_seen[(size_t)i * 256], src, 256)) continue;
		memcpy(&g_far_seen[(size_t)i * 256], src, 256);
		uint16_t* dst = (uint16_t*)g_far->row((i >> 10) * 256 + (i & 255)) + ((i >> 8) & 3) * 256;
		for (int c = 0; c < 256; c++) dst[c] = (uint16_t)pal[src[c]];
		any = true;
	}
	if (any) g_far->dirty = true;
}
bool proj_far_texture(const Surface* s) { return s && s == g_far; }
static void* __fastcall h_far_entry(uint8_t* mgr, void*, int key)
{
	if (g_far && key >= 1 && key <= 0x4000) return &g_far_entry[key];
	return G(void*, (uintptr_t)mgr + 0x2014 + key * 4);
}

// ---------------------------------------------------------------- install
static bool code_is(uintptr_t at, std::initializer_list<uint8_t> bytes)
{
	return !memcmp((void*)at, bytes.begin(), bytes.size());
}

void proj_init()
{
	if (!game_known()) return;
	static const uint8_t lea_list[] = { 0x8d, 0x81, 0x2a, 0xf8, 0x1f, 0x00 }; // lea eax, [ecx + 0x1ff82a]
	static const uint8_t ld_rhw[] = { 0x8b, 0x0d, 0x58, 0x8f, 0xa6, 0x00 };   // mov ecx, [0xa68f58] (then rhw = 1.0)
	bool ok = code_is(0x4673b0, { 0x81, 0xec, 0xe8, 0x07, 0x00, 0x00 }) && code_is(0x467411, { 0x8b, 0x44, 0x24, 0x14, 0x8a, 0x08, 0x33, 0xc0 }) &&
	          code_is(0x4f95a0, { 0xd9, 0x05, 0x64, 0x8f, 0xa6, 0x00 }) && *(uint32_t*)0x58f52c == 0x4f9bc0 && code_is(0x46de00, { 0x83, 0xec, 0x2c, 0x53, 0x56 }) && code_is(0x46dbe0, { 0x83, 0xec, 0x34, 0x53, 0x56 }) &&
	          !memcmp((void*)0x47d8a0, lea_list, 6) && !memcmp((void*)0x47d980, lea_list, 6) &&
	          code_is(0x47da90, { 0x83, 0xec, 0x08, 0x53, 0x56 }) && code_is(0x47e210, { 0x56 }) && !memcmp((void*)0x47e211, lea_list, 6);
	for (uintptr_t a : { 0x4f9410, 0x4f9544, 0x4fa1c0, 0x4fa4d4 }) ok = ok && !memcmp((void*)a, ld_rhw, 6);
	if (!ok) {
		logf("projection: unexpected code, not replaced");
		return;
	}
	g_check = getenv("POPHD_PROJCHECK") != nullptr;
	g_orig_de00 = detour(0x46de00, (void*)h_project, 5);
	g_orig_dbe0 = detour(0x46dbe0, (void*)h_project_clip, 5);
	o_tri = (Tri)detour(0x47d8a0, (void*)h_tri, 6);
	o_quad = (Quad)detour(0x47d980, (void*)h_quad, 6);
	o_clipquad = (ClipQuad)detour(0x47da90, (void*)h_clipquad, 5);
	o_tri2 = (Tri2)detour(0x47e210, (void*)h_tri2, 7);
	// emitters: keep the record's rhw (skip "rhw = 1.0" for the vertices; jump to the size return)
	patch(0x4f9410, { 0x5f, 0x5e, 0xeb, 0x23 }); // tri       -> 0x4f9437
	patch(0x4f9544, { 0x5f, 0x5e, 0xeb, 0x2f }); // quad      -> 0x4f9577
	patch(0x4fa1c0, { 0x5f, 0x5e, 0xeb, 0x23 }); // tri2      -> 0x4fa1e7
	patch(0x4fa4d4, { 0x5f, 0x5e, 0xeb, 0x2f }); // clip quad -> 0x4fa507
	// sprites
	o_dispatch = (void(__cdecl*)())detour(0x4673b0, (void*)h_dispatch, 6);
	o_sprite_fill = (SpriteFill)detour(0x4f95a0, (void*)h_sprite_fill, 6);
	{
		// at the dispatcher's item switch (0x467411: mov eax,[esp+14h] / mov cl,[eax] / xor eax,eax): note the item
		uint8_t* st = (uint8_t*)VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
		uint8_t code[] = { 0x8b, 0x44, 0x24, 0x14, 0xa3, 0, 0, 0, 0, 0x8a, 0x08, 0x33, 0xc0, 0xe9, 0, 0, 0, 0 };
		*(uint32_t*)(code + 5) = (uint32_t)(uintptr_t)&g_cur_item;
		*(int32_t*)(code + 14) = (int32_t)(0x467419 - ((uintptr_t)st + sizeof code));
		memcpy(st, code, sizeof code);
		uint8_t jmp[] = { 0xe9, 0, 0, 0, 0 };
		*(int32_t*)(jmp + 1) = (int32_t)((uintptr_t)st - (0x467411 + 5));
		patch(0x467411, { jmp[0], jmp[1], jmp[2], jmp[3], jmp[4] });
		// the sprite emitter, through its vtable slot
		o_sprite_emit = (Emit)0x4f9bc0;
		void* fn = (void*)h_sprite_emit;
		uint8_t* b = (uint8_t*)&fn;
		patch(0x58f52c, { b[0], b[1], b[2], b[3] });
	}
	// the landscape builder's four facing tests (call 0x46d970)
	static const uintptr_t facing_at[] = { 0x46d160, 0x46d197, 0x46d27a, 0x46d2b1 };
	bool facing_ok = true;
	for (uintptr_t a : facing_at) facing_ok = facing_ok && *(uint8_t*)a == 0xe8 && a + 5 + *(int32_t*)(a + 1) == 0x46d970;
	if (facing_ok)
		for (uintptr_t a : facing_at) {
			int32_t rel = (int32_t)((uintptr_t)h_facing - (a + 5));
			uint8_t* r = (uint8_t*)&rel;
			patch(a, { 0xe8, r[0], r[1], r[2], r[3] });
		}
	// the camera setup before the scene (and before the game's start-up view)
	static const uintptr_t setup_at[] = { 0x5226c6, 0x47a9a5 };
	bool zoom_ok;
	zoom_ok = code_is(0x46e700, { 0x8b, 0x4c, 0x24, 0x04, 0x53 }) && code_is(0x46e450, { 0x66, 0x8b, 0x44, 0x24, 0x04 }) &&
	               code_is(0x46e510, { 0x83, 0xec, 0x18 }) && code_is(0x46e74b, { 0x8b, 0x51, 0x10, 0x89, 0x15, 0x64, 0xca, 0x87, 0x00 });
	for (uintptr_t a : setup_at) zoom_ok = zoom_ok && *(uint8_t*)a == 0xe8 && a + 5 + *(int32_t*)(a + 1) == 0x46e700;
	if (zoom_ok)
		for (uintptr_t a : setup_at) {
			int32_t rel = (int32_t)((uintptr_t)h_camera_setup - (a + 5));
			uint8_t* r = (uint8_t*)&rel;
			patch(a, { 0xe8, r[0], r[1], r[2], r[3] });
		}
	static const uintptr_t pool_at[] = { 0x429c15, 0x42a8ec };
	bool pool_ok = code_is(0x472c10, { 0x8b, 0x44, 0x24, 0x04, 0xa3, 0x00, 0xd5, 0x75, 0x00 });
	for (uintptr_t a : pool_at) pool_ok = pool_ok && *(uint8_t*)a == 0xe8 && a + 5 + *(int32_t*)(a + 1) == 0x472c10;
	if (zoom_ok && pool_ok)
		for (uintptr_t a : pool_at) {
			int32_t rel = (int32_t)((uintptr_t)h_pool - (a + 5));
			uint8_t* r = (uint8_t*)&rel;
			patch(a, { 0xe8, r[0], r[1], r[2], r[3] });
		}
	// before each record's emitter in the batch loop (0x47d061: mov eax,[0x59df84] / mov ecx,[0x59df84] / mov eax,[eax] /
	// call [eax+4]): push esi (the renderer) / call flush_if_full / add esp,4 / the same, as a stub
	bool batch_ok = code_is(0x47d061, { 0xa1, 0x84, 0xdf, 0x59, 0x00, 0x8b, 0x0d, 0x84, 0xdf, 0x59, 0x00, 0x8b, 0x00, 0xff, 0x50, 0x04 }) &&
	                code_is(0x47d660, { 0x83, 0xb9, 0x42, 0x80, 0x24, 0x00 }) && code_is(0x47d02c, { 0x8d, 0x86, 0x2e, 0x00, 0x20, 0x00 });
	if (batch_ok) {
		uint8_t* st = (uint8_t*)VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
		uint8_t code[] = { 0x56, 0xe8, 0, 0, 0, 0, 0x83, 0xc4, 0x04, 0x8b, 0x0d, 0x84, 0xdf, 0x59, 0x00, 0x8b, 0x01, 0xff, 0x50, 0x04, 0xc3 };
		*(int32_t*)(code + 2) = (int32_t)((uintptr_t)flush_if_full - ((uintptr_t)st + 6));
		memcpy(st, code, sizeof code);
		int32_t rel = (int32_t)((uintptr_t)st - (0x47d061 + 5));
		uint8_t* r = (uint8_t*)&rel;
		patch(0x47d061, { 0xe8, r[0], r[1], r[2], r[3], 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 });
	}
	// the far landscape's key lookup at draw time (0x4fa0b9: push eax / mov ecx,0xa50320 / call 0x461500)
	bool far_ok = code_is(0x4fa0b9, { 0x50, 0xb9, 0x20, 0x03, 0xa5, 0x00, 0xe8 }) && 0x4fa0bf + 5 + *(int32_t*)0x4fa0c0 == 0x461500 &&
	              code_is(0x461500, { 0x8b, 0x44, 0x24, 0x04, 0x8b, 0x84, 0x81, 0x14, 0x20, 0x00, 0x00, 0xc2, 0x04, 0x00 });
	if (zoom_ok && far_ok) {
		int32_t rel = (int32_t)((uintptr_t)h_far_entry - (0x4fa0bf + 5));
		uint8_t* r = (uint8_t*)&rel;
		patch(0x4fa0bf, { 0xe8, r[0], r[1], r[2], r[3] });
		g_far_on = true;
	}
	// the frame's view set-up before the scene (0x467179: call 0x46e030), for the tilt
	bool tilt_ok = zoom_ok && *(uint8_t*)0x467179 == 0xe8 && 0x467179 + 5 + *(int32_t*)0x46717a == 0x46e030 &&
	               code_is(0x46e168, { 0xbf, 0x54, 0xa3, 0x74, 0x00, 0x8b, 0x35, 0x50, 0xa3, 0x74, 0x00, 0xb9, 0x24, 0x00, 0x00, 0x00 });
	if (tilt_ok) {
		int32_t rel = (int32_t)((uintptr_t)h_frame_begin - (0x467179 + 5));
		uint8_t* r = (uint8_t*)&rel;
		patch(0x467179, { 0xe8, r[0], r[1], r[2], r[3] });
	}
	g_verts.reserve(1 << 15);
	logf("projection replaced, depth into primitives%s%s%s%s%s%s", g_check ? " (checking against the game's)" : "", facing_ok ? "" : "; landscape facing test unexpected, kept",
	     zoom_ok && pool_ok ? "" : "; camera setup or item pool unexpected, no wheel zoom", batch_ok ? "" : "; batch loop unexpected, full batches drop",
	     far_ok ? "" : "; far landscape pages unexpected, far cells may go dark", tilt_ok ? "" : "; view set-up unexpected, no camera tilt");
}

// once per frame, after the frame is shown and before the game builds the next one
void proj_frame()
{
	if (g_fog_ours != -1 && game_known() && G(int32_t, 0x89ce45) == g_fog_ours) // the game's distance darkening back
		G(int32_t, 0x89ce45) = g_fog_start, G(uint8_t, 0x89ce41) = g_fog_density;
	g_fog_ours = -1;
	g_records_last = g_records_used, g_records_used = 0;
	static int n, pool_peak;
	if (g_far_on) far_update();
	if (game_known()) pool_peak = std::max(pool_peak, G(int32_t, 0x75d508) - G(int32_t, 0x75d500));
	if (n++ % 300 == 0) {
		if (g_check && g_check_calls) logf("projcheck: %d calls, %d differ", g_check_calls, g_check_bad);
		if (pool_peak > 0) logf("draw items: up to %d of %d, records %d%% (zoom %.2f)", pool_peak / 0x46, (G(int32_t, 0x75d504) - G(int32_t, 0x75d500)) / 0x46 + 1, g_records_last * 100 / RECORDS, g_zoom);
		pool_peak = 0;
		if (g_tagged + g_untagged)
			logf("depth: %d primitives with, %d without; %d sprites with, %d without (last frame)", g_tagged, g_untagged, g_sprites_tagged, g_sprites_untagged);
	}
	g_tagged = g_untagged = g_sprites_tagged = g_sprites_untagged = 0;
	g_verts.clear();
	g_anchors.clear();
	g_sprite_rhw.clear();
	g_cam_stale = true;
}

const ProjCamera& proj_camera() { return g_cam; }
size_t proj_count() { return g_verts.size(); }
