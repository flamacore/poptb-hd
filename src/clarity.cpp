// Sharp models: the game's 32x32 building and object textures redrawn at 4x as they are uploaded, from the player's own
// game files (nothing is shipped, no AI). The game shows them with 4 bits a channel and palette dithering, stretched
// over the screen. Here:
//   colours  the palette's own, behind each 4-bit one
//   dither   what flips from texel to texel is averaged (in light), lines and lone dots (berries, sparks) are kept
//   4x       a kernel stretched along the local edge (structure tensor)
//   edges    twice: smoothed along the paint's flow, then sharpened across it (coherence-enhancing shock filter)
//   grain    local contrast, the brightness of what de-dithering took out, strokes along the flow, stipple where there is none
//   leaves   on trees, bushes and ivy: a painted leaf is only 2 or 3 texels, so there is nothing in it to sharpen
// Once per texture, on the GPU (compute).
#include "pophd.h"
#include "hd.h"
#include <algorithm>
#include <cstring>
#include <unordered_map>

static const char* HEAD = R"(#version 460 core
layout(local_size_x = 8, local_size_y = 8) in;
layout(rgba16f, binding = 0) uniform writeonly image2D dst;
layout(binding = 24) uniform sampler2D a;
layout(binding = 25) uniform sampler2D b;
layout(location = 0) uniform vec4 par;
ivec2 P = ivec2(gl_GlobalInvocationID.xy), dim = imageSize(dst);
vec4 A(ivec2 o) { return texelFetch(a, clamp(P + o, ivec2(0), dim - 1), 0); }
vec4 S(vec2 p) { return texture(a, p / vec2(dim)); }
float L(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }
float flow(vec3 T) { return 0.5 * atan(2.0 * T.y, T.x - T.z); } // the angle across the edge
float coherence(vec3 T) { return sqrt((T.x - T.z) * (T.x - T.z) + 4.0 * T.y * T.y) / (T.x + T.z + 1e-4); }
)";

enum { FILL, DEDITHER, TENSOR, BLUR, UP, FLOW, SHOCK, NOISE, GRAIN, FINAL, PASSES };
static const char* PASS[PASSES] = {
// see-through texels take their neighbours' colour
R"(void main()
{
	vec4 s = A(ivec2(0)), q = vec4(0.0);
	if (s.a < 0.5) {
		for (int y = -2; y <= 2; y++)
			for (int x = -2; x <= 2; x++) {
				vec4 t = A(ivec2(x, y));
				q += vec4(t.rgb, 1.0) * t.a * exp(-0.8 * (x * x + y * y));
			}
		if (q.a > 1e-4) s.rgb = q.rgb / q.a;
	}
	imageStore(dst, P, s);
})",
R"(void main()
{
	vec4 s = A(ivec2(0));
	float flip = 0.0, tot = 1e-3; // dither turns back on itself both ways; a line only across, a slope not at all
	for (int y = -1; y <= 1; y++)
		for (int x = -1; x <= 1; x++) {
			float c = L(A(ivec2(x, y)).rgb), l = L(A(ivec2(x - 1, y)).rgb), r = L(A(ivec2(x + 1, y)).rgb);
			float u = L(A(ivec2(x, y - 1)).rgb), d = L(A(ivec2(x, y + 1)).rgb), m = min(abs(2.0 * c - l - r), abs(2.0 * c - u - d));
			flip += m, tot += abs(r - l) + abs(d - u) + m;
		}
	vec3 m = vec3(0.0);
	for (int y = -1; y <= 1; y++)
		for (int x = -1; x <= 1; x++) m += A(ivec2(x, y)).rgb * float((2 - abs(x)) * (2 - abs(y))) / 16.0;
	vec4 q = vec4(0.0);
	float like = 0.0;
	for (int y = -3; y <= 3; y++)
		for (int x = -3; x <= 3; x++) {
			vec3 t = A(ivec2(x, y)).rgb, d = t - m;
			like += 1.0 - smoothstep(0.08, 0.16, distance(t, s.rgb));
			if (max(abs(x), abs(y)) < 3) q += vec4(t * t, 1.0) * exp(-0.35 * (x * x + y * y) - dot(d, d) / 0.02); // squares: average light
		}
	float k = smoothstep(0.12, 0.45, flip / tot);
	k *= 1.0 - smoothstep(0.14, 0.24, distance(s.rgb, m)) * (1.0 - smoothstep(4.0, 8.0, like)); // a lone dot is painted, dither repeats
	imageStore(dst, P, vec4(mix(s.rgb, sqrt(q.rgb / q.a), k), s.a));
})",
R"(void main()
{
	float c[9];
	for (int i = 0; i < 9; i++) c[i] = L(A(ivec2(i % 3 - 1, i / 3 - 1)).rgb);
	float gx = (c[2] + 2.0 * c[5] + c[8] - c[0] - 2.0 * c[3] - c[6]) / 8.0, gy = (c[6] + 2.0 * c[7] + c[8] - c[0] - 2.0 * c[1] - c[2]) / 8.0;
	imageStore(dst, P, vec4(gx * gx, gx * gy, gy * gy, 0.0));
})",
// par: sigma, direction
R"(void main()
{
	vec4 q = vec4(0.0);
	float W = 0.0;
	int r = int(ceil(par.x * 2.5));
	for (int i = -r; i <= r; i++) {
		float w = exp(-i * i / (2.0 * par.x * par.x));
		q += A(ivec2(par.yz) * i) * w, W += w;
	}
	imageStore(dst, P, q / W);
})",
// b: a's tensor; par: scale, stretch along the edge
R"(void main()
{
	ivec2 sz = textureSize(a, 0);
	vec2 p = (vec2(P) + 0.5) / par.x - 0.5;
	vec3 T = texture(b, (p + 0.5) / vec2(sz)).xyz;
	float g = flow(T), h = coherence(T), st = mix(1.0, par.y, h * h);
	vec2 n = vec2(cos(g), sin(g)), t = vec2(-n.y, n.x);
	ivec2 f = ivec2(floor(p));
	vec4 q = vec4(0.0);
	float W = 0.0;
	vec3 lo = vec3(9.0), hi = vec3(-9.0);
	for (int y = -2; y <= 3; y++)
		for (int x = -2; x <= 3; x++) {
			ivec2 o = f + ivec2(x, y);
			vec2 d = vec2(o) - p, e = vec2(dot(d, n) * 1.1, dot(d, t) / st);
			float r2 = dot(e, e), w = exp(-1.25 * r2) * (1.25 - 0.35 * min(r2, 2.0));
			vec4 c = texelFetch(a, clamp(o, ivec2(0), sz - 1), 0);
			q += c * w, W += w;
			if (x >= 0 && x <= 1 && y >= 0 && y <= 1) lo = min(lo, c.rgb), hi = max(hi, c.rgb);
		}
	q /= W;
	imageStore(dst, P, vec4(clamp(q.rgb, lo, hi), q.a));
})",
// along b's flow; par: steps, sigma, reach of the look for a direction (0: always along)
R"(vec2 along(vec2 p) { float g = flow(texture(b, p / vec2(dim)).xyz); return vec2(-sin(g), cos(g)); }
void main()
{
	vec2 p = vec2(P) + 0.5, d0 = along(p);
	vec4 q = S(p);
	float W = 1.0, k = 1.0;
	for (int s = -1; s <= 1; s += 2) {
		vec2 x = p, d = d0 * s;
		for (int i = 1; i <= int(par.x); i++) {
			x += d;
			float w = exp(-i * i / (2.0 * par.y * par.y));
			q += S(x) * w, W += w;
			vec2 e = along(x);
			d = dot(e, d) < 0.0 ? -e : e;
		}
	}
	if (par.z > 0.0) { // leaves run every way: no strokes there
		vec3 T = vec3(0.0);
		for (int y = -1; y <= 1; y++)
			for (int x = -1; x <= 1; x++) T += texture(b, (p + vec2(x, y) * par.z) / vec2(dim)).xyz;
		k = smoothstep(0.08, 0.45, coherence(T));
	}
	imageStore(dst, P, mix(S(p), q / W, k));
})",
// across b's flow: toward the darker or the lighter side; par: strength, reach
R"(void main()
{
	vec2 p = vec2(P) + 0.5;
	float g = flow(texture(b, p / vec2(dim)).xyz), r = par.y;
	vec2 n = vec2(cos(g), sin(g));
	vec4 c = S(p), mn = c, mx = c;
	float l = L(c.rgb), lap = L(S(p + n * r).rgb) + L(S(p - n * r).rgb) - 2.0 * l, ln = l, lx = l;
	for (int i = -2; i <= 2; i++) {
		vec4 s = S(p + n * (i * 0.5 * r));
		float v = L(s.rgb);
		if (v < ln) ln = v, mn = s;
		if (v > lx) lx = v, mx = s;
	}
	imageStore(dst, P, vec4(mix(c.rgb, (lap > 0.0 ? mn : mx).rgb, par.x * smoothstep(0.0, 0.01, abs(lap))), c.a));
})",
R"(void main()
{
	uvec3 v = uvec3(P, 7) * 1664525u + 1013904223u;
	v.x += v.y * v.z, v.y += v.z * v.x, v.z += v.x * v.y;
	v ^= v >> 16u;
	v.x += v.y * v.z;
	imageStore(dst, P, vec4(float(v.x & 0xffffu) / 65535.0 - 0.5));
})",
// what de-dithering took out (a: before, b: after); alpha: how busy it is around here
R"(void main()
{
	float e = 0.0;
	for (int y = -2; y <= 2; y++)
		for (int x = -2; x <= 2; x++) {
			ivec2 q = clamp(P + ivec2(x, y), ivec2(0), dim - 1);
			e += abs(L(texelFetch(a, q, 0).rgb - texelFetch(b, q, 0).rgb)) / 25.0;
		}
	imageStore(dst, P, vec4(A(ivec2(0)).rgb - texelFetch(b, P, 0).rgb, e));
})",
// a: the picture, b: strokes; par: leaves on the olive parts, strokes, stipple, contrast
R"(layout(binding = 26) uniform sampler2D u_mask;
layout(binding = 27) uniform sampler2D u_grain;
layout(binding = 28) uniform sampler2D u_soft;
layout(binding = 29) uniform sampler2D u_tensor;
layout(binding = 30) uniform sampler2D u_stipple;
const float LEAVES = 16.0; // across the tile, repeating with it
float hash(vec2 c, uint k)
{
	uvec3 v = uvec3(uvec2(mod(c, LEAVES)), k) * 1664525u + 1013904223u;
	v.x += v.y * v.z, v.y += v.z * v.x, v.z += v.x * v.y;
	v ^= v >> 16u;
	v.x += v.y * v.z;
	return float(v.x & 0xffffu) / 65535.0;
}
float leaves(vec2 p) // brightness of the topmost leaf over p, around 1; the gaps are dark
{
	vec2 i = floor(p);
	float top = -1.0, l = 0.62;
	for (int y = -1; y <= 1; y++)
		for (int x = -1; x <= 1; x++) {
			vec2 c = i + vec2(x, y), q = p - c - vec2(hash(c, 3u), hash(c, 4u));
			float g = hash(c, 1u) * 6.2832, z = hash(c, 2u);
			float u = dot(q, vec2(cos(g), sin(g))) / 0.85, v = abs(dot(q, vec2(-sin(g), cos(g)))) / 0.42, r = v + u * u;
			if (r < 1.0 && z > top) top = z, l = mix(0.8, 1.35, z) * (1.0 - 0.35 * r * r) * (1.0 - 0.2 * smoothstep(0.16, 0.0, v));
		}
	return l;
}
void main()
{
	vec2 uv = (vec2(P) + 0.5) / vec2(dim);
	vec3 s = A(ivec2(0)).rgb;
	float h = coherence(texelFetch(u_tensor, P, 0).xyz);
	float n = par.y * texelFetch(b, P, 0).x * (0.4 + 0.6 * h) + par.z * texelFetch(u_stipple, P, 0).x * (1.0 - 0.8 * h);
	vec4 g = texture(u_grain, uv);
	vec3 c = s + par.w * (s - texelFetch(u_soft, P, 0).rgb);
	c = c * (1.0 + n * (0.25 + 0.75 * smoothstep(0.0, 0.06, g.a)) * smoothstep(0.02, 0.12, L(s))) + 0.35 * L(g.rgb);
	float olive = smoothstep(0.88, 1.0, s.g / max(s.r, 1e-3)) * smoothstep(1.4, 2.0, s.g / max(s.b, 1e-3)) * smoothstep(0.08, 0.2, L(s));
	c *= mix(1.0, leaves(uv * LEAVES), olive * par.x);
	imageStore(dst, P, vec4(clamp(c, 0.0, 1.0), smoothstep(0.4, 0.6, texture(u_mask, uv).a)));
})",
};

static const int N = 32, S = CLARITY_SCALE;
static GLuint g_prog[PASSES];
enum { T_SRC, T_FILL, T_FLAT, T_GRAIN, T_TS, T_TMPS, SMALL, T_A = SMALL, T_B, T_TB, T_TMPB, T_MASK, T_SOFT, T_NOISE, T_STIPPLE, T_STROKES, TEXS };
struct Work { int n; GLuint t[TEXS]; }; // scratch textures of n texels, from SMALL on n * S
static Work g_tile = { N }, g_batch = { 128 };
static Work* g_w = &g_tile;
static int g_wide, g_high; // the texels of it in use

static void dispatch(int k)
{
	glDispatchCompute((g_wide * k + 7) / 8, (g_high * k + 7) / 8, 1);
	glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT);
}
static void run(int pass, int out, int a, int b = -1, float x = 0, float y = 0, float z = 0)
{
	glUseProgram(g_prog[pass]);
	if (a >= 0) glBindTextureUnit(24, g_w->t[a]);
	if (b >= 0) glBindTextureUnit(25, g_w->t[b]);
	glUniform4f(0, x, y, z, 0);
	glBindImageTexture(0, g_w->t[out], 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA16F);
	dispatch(out < SMALL ? 1 : S);
}
static void blur(int out, int in, float sigma)
{
	int tmp = out < SMALL ? T_TMPS : T_TMPB;
	run(BLUR, tmp, in, -1, sigma, 1, 0);
	run(BLUR, out, tmp, -1, sigma, 0, 1);
}
static void tensor(int out, int in, float sigma)
{
	int raw = out < SMALL ? T_TS : T_TB;
	run(TENSOR, raw, in);
	blur(out, raw, sigma);
}

static bool init()
{
	static int ok = -1;
	if (ok >= 0) return ok != 0;
	ok = 1;
	for (int i = 0; i < PASSES; i++) {
		std::string src = std::string(HEAD) + PASS[i];
		if (i == FINAL) src.replace(src.find("rgba16f"), 7, "rgba8");
		if (!(g_prog[i] = gl_program("sharp models", { { GL_COMPUTE_SHADER, src } }))) ok = 0;
	}
	if (!ok) return false;
	GLint prog;
	glGetIntegerv(GL_CURRENT_PROGRAM, &prog);
	for (Work* w : { &g_batch, &g_tile }) {
		glCreateTextures(GL_TEXTURE_2D, TEXS, w->t);
		for (int i = 0; i < TEXS; i++) {
			int n = i < SMALL ? w->n : w->n * S;
			glTextureStorage2D(w->t[i], 1, i == T_SRC ? GL_RGBA8 : GL_RGBA16F, n, n);
			glTextureParameteri(w->t[i], GL_TEXTURE_MIN_FILTER, GL_LINEAR);
			glTextureParameteri(w->t[i], GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
			glTextureParameteri(w->t[i], GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		}
		g_w = w, g_wide = g_high = w->n;
		run(NOISE, T_NOISE, -1);
		blur(T_STIPPLE, T_NOISE, 0.7f);
	}
	glUseProgram(prog);
	return true;
}

// the palette's colours behind the 4-bit ones: the mean of those that share the value (keeps it where there are none)
static Palette* game_palette()
{
	uintptr_t app = game_known() ? *(uintptr_t*)0xafc2f4 : 0;
	return app ? *(Palette**)(app + 0x6c0) : nullptr;
}
static uint32_t palette_serial() { Palette* pal = game_palette(); return pal ? pal->serial : 0; }
static void full_colours(uint32_t* px, int n)
{
	Palette* pal = game_palette();
	if (!pal) return;
	static uint32_t sum[4096][4], lut[4096], serial;
	static Palette* seen;
	if (seen != pal || serial != pal->serial) {
		seen = pal, serial = pal->serial;
		memset(sum, 0, sizeof sum);
		for (int i = 1; i < 256; i++) { // 0 is see-through
			const PALETTEENTRY& e = pal->e[i];
			uint32_t* s = sum[(e.peRed >> 4) | (e.peGreen >> 4) << 4 | (e.peBlue >> 4) << 8];
			s[0] += e.peRed, s[1] += e.peGreen, s[2] += e.peBlue, s[3]++;
		}
		for (int i = 0; i < 4096; i++) {
			const uint32_t* s = sum[i];
			lut[i] = s[3] ? s[0] / s[3] | (s[1] / s[3]) << 8 | (s[2] / s[3]) << 16 : 0xffffffff;
		}
	}
	for (int i = 0; i < n; i++) {
		uint32_t c = px[i], v = lut[((c >> 4) & 15) | ((c >> 12) & 15) << 4 | ((c >> 20) & 15) << 8];
		if (v != 0xffffffff) px[i] = (c & 0xff000000) | v;
	}
}

// trees, bushes, ivy, moss: painted from one ramp of olives, the same on every level; the tribes' emblems lack its dark end
static bool foliage(const std::vector<uint32_t>& px)
{
	int all = 0, olive = 0, dark = 0;
	for (uint32_t c : px) {
		if (!(c >> 24)) continue;
		uint32_t bgr = ((c >> 4) & 15) | ((c >> 12) & 15) << 4 | ((c >> 20) & 15) << 8;
		bool d = bgr == 0x021 || bgr == 0x032;
		all++, dark += d, olive += d || bgr == 0x044 || bgr == 0x156 || bgr == 0x166 || bgr == 0x177;
	}
	return olive * 4 >= all && dark * 25 > all;
}

bool clarity_wanted(const Surface* s)
{
	return cfg.hd.on && cfg.hd.sharp_models && s->fmt == PF_4444 && s->w == N && s->h == N;
}

bool clarity_fits(const std::vector<uint32_t>& px)
{
	for (uint32_t c : px)
		if ((c >> 24) && (c >> 24) != 255) return false; // half see-through: an effect
	return init();
}

// px: w x h RGBA8 texels; out: RGBA8, S times as large. People are drawn with a few texels each, hardly dithered: no
// de-dithering or stipple there, firmer edges instead
static void redraw(Work& work, int w, int h, uint32_t* px, GLuint out, bool people, float leaf)
{
	GLint prog;
	glGetIntegerv(GL_CURRENT_PROGRAM, &prog); // textures are uploaded in the middle of drawing
	g_w = &work, g_wide = w, g_high = h;
	full_colours(px, w * h);
	glTextureSubImage2D(work.t[T_SRC], 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
	int flat = people ? T_FILL : T_FLAT;
	run(FILL, T_FILL, T_SRC);
	if (!people) run(DEDITHER, T_FLAT, T_FILL);
	run(GRAIN, T_GRAIN, T_FILL, flat);
	tensor(T_TS, flat, 0.8f);
	run(UP, T_A, flat, T_TS, S, people ? 1.6f : 2.2f);
	for (int i = 0; i < 2; i++) {
		float reach = (people ? 0.35f : 0.75f) * S;
		tensor(T_TB, T_A, 0.4f * S);
		run(FLOW, T_B, T_A, T_TB, reach, 0.55f * reach, 1.5f * S);
		run(SHOCK, T_A, T_B, T_TB, people ? 0.8f : 0.5f, std::max(1.f, 0.3f * S));
	}
	tensor(T_TB, T_A, 0.5f * S);
	run(FLOW, T_STROKES, T_NOISE, T_TB, 1.5f * S, 0.9f * S);
	blur(T_SOFT, T_A, 1.2f * S);
	tensor(T_TS, T_SRC, 0.8f);
	run(UP, T_MASK, T_SRC, T_TS, S, 1);
	glUseProgram(g_prog[FINAL]);
	if (people) glUniform4f(0, 0, 0.1f, 0, 0.5f);
	else glUniform4f(0, leaf, 0.44f, 0.6f, 0.45f);
	int in[] = { T_A, T_STROKES, T_MASK, T_GRAIN, T_SOFT, T_TB, T_STIPPLE };
	for (int i = 0; i < 7; i++) glBindTextureUnit(24 + i, work.t[in[i]]);
	glBindImageTexture(0, out, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
	dispatch(S);
	glMemoryBarrier(GL_ALL_BARRIER_BITS);
	glUseProgram(prog);
}

// px: the texture's RGBA8 texels; out: a texture of CLARITY_SCALE times its size (level 0 is written)
void clarity_draw(std::vector<uint32_t> px, GLuint out)
{
	redraw(g_tile, N, N, px.data(), out, false, foliage(px) ? 0.8f : 0.f);
}

// ---------------------------------------------------------------- people
// The game draws a person as a few quads cut from shared texture pages: the body, dressed as the blue tribe, the other
// tribes' clothes over it, what they carry. Sharpened piece by piece these wouldn't meet (blue rims), so the quads of one
// person become one picture first. The pictures are kept in an atlas by what is on them: each step of a walk is
// sharpened once, whoever takes it.
struct Quad { float x0, y0, x1, y1; int u, v, w, h; bool flip; const TLV* p; uint32_t cmd, first; }; // screen box, texels
struct PeopleDraw { uint32_t cmd, first, count; bool ours; };
struct Shelf { // rows of pictures, in texels
	int n, x = 0, y = 0, high = 0;
	bool place(int w, int h, int& px, int& py)
	{
		if (x + w > n) x = 0, y += high, high = 0;
		if (w > n || y + h > n) return false;
		px = x, py = y, x += w, high = std::max(high, h);
		return true;
	}
};
static const int ATLAS = 1024, PAD = 2; // texels
static GLuint g_atlas, g_sheet;
static Shelf g_shelf = { ATLAS };
static std::unordered_map<uint64_t, std::pair<int, int>> g_pictures; // where in the atlas
static std::vector<PeopleDraw> g_people; // this frame's, in order
static std::vector<char> g_mine;         // commands drawn from g_people

static bool read_quad(const TLV* p, const Surface* t, Quad& q)
{
	float u0 = 1e9f, u1 = -1e9f, v0 = 1e9f, v1 = -1e9f, ul = 0, vt = 0;
	q.x0 = q.y0 = 1e9f, q.x1 = q.y1 = -1e9f, q.p = p;
	for (int k = 0; k < 6; k++) {
		if (p[k].rhw != p[0].rhw || p[k].c != p[0].c) return false;
		q.x0 = std::min(q.x0, p[k].x), q.x1 = std::max(q.x1, p[k].x), q.y0 = std::min(q.y0, p[k].y), q.y1 = std::max(q.y1, p[k].y);
		u0 = std::min(u0, p[k].u), u1 = std::max(u1, p[k].u), v0 = std::min(v0, p[k].v), v1 = std::max(v1, p[k].v);
	}
	for (int k = 0; k < 6; k++) {
		if ((p[k].x != q.x0 && p[k].x != q.x1) || (p[k].y != q.y0 && p[k].y != q.y1)) return false;
		if (p[k].x == q.x0) ul = p[k].u;
		if (p[k].y == q.y0) vt = p[k].v;
	}
	if (vt != v0 || u1 <= u0 || v1 <= v0) return false;
	q.flip = ul != u0;
	// whole texels: a scaled sprite (the shaman) is cut from the middle of its first texel to the middle of its last
	u0 *= t->w, u1 *= t->w, v0 *= t->h, v1 *= t->h;
	float sx = (q.x1 - q.x0) / (u1 - u0), sy = (q.y1 - q.y0) / (v1 - v0);
	int r = (int)ceilf(u1 - 0.01f), b = (int)ceilf(v1 - 0.01f);
	q.u = (int)floorf(u0 + 0.01f), q.v = (int)floorf(v0 + 0.01f), q.w = r - q.u, q.h = b - q.v;
	q.x0 -= (q.flip ? r - u1 : u0 - q.u) * sx, q.x1 += (q.flip ? u0 - q.u : r - u1) * sx;
	q.y0 -= (v0 - q.v) * sy, q.y1 += (b - v1) * sy;
	return q.w > 0 && q.h > 0 && q.u >= 0 && q.v >= 0 && r <= t->w && b <= t->h;
}

// before the frame's vertices are uploaded: the people's pictures, and quads for them after the game's vertices
void people_prepare(const std::vector<DrawCmd>& cmds, std::vector<TLV>& vs, const std::vector<uint8_t>& tags)
{
	g_people.clear();
	g_mine.assign(cmds.size(), 0);
	if (!cfg.hd.on || !cfg.hd.sharp_people || !init()) return;
	if (!g_atlas) {
		for (GLuint* t : { &g_atlas, &g_sheet }) {
			glCreateTextures(GL_TEXTURE_2D, 1, t);
			int n = (t == &g_atlas ? ATLAS : g_batch.n) * S;
			glTextureStorage2D(*t, t == &g_atlas ? 3 : 1, GL_RGBA8, n, n); // down to the game's own size
		}
	}
	static bool full;
	if (full) g_pictures.clear(), g_shelf = { ATLAS }, full = false; // only between frames: this one's are in use
	static std::vector<uint32_t> batch;
	batch.assign((size_t)g_batch.n * g_batch.n, 0);
	Shelf shelf = { g_batch.n };
	struct Copy { int x, y, ax, ay, w, h; };
	std::vector<Copy> copies;
	std::vector<Quad> group;
	std::vector<uint16_t> pic;
	std::vector<TLV> added;

	auto draw = [&](uint32_t cmd, uint32_t first, bool ours) {
		if (g_people.size() && g_people.back().cmd == cmd && g_people.back().ours == ours && g_people.back().first + g_people.back().count == first) g_people.back().count += 6;
		else g_people.push_back({ cmd, first, 6, ours });
	};
	auto finish = [&]() { // the group's picture, from the atlas or sharpened now
		if (group.empty()) return;
		const Quad& a = group[0];
		float sx = (a.x1 - a.x0) / a.w, sy = (a.y1 - a.y0) / a.h;
		int l = 0, t = 0, r = 0, b = 0;
		for (const Quad& q : group) {
			int x = (int)lroundf((q.x0 - a.x0) / sx), y = (int)lroundf((q.y0 - a.y0) / sy);
			l = std::min(l, x), t = std::min(t, y), r = std::max(r, x + q.w), b = std::max(b, y + q.h);
		}
		int w = r - l + 2 * PAD, h = b - t + 2 * PAD, x = 0, y = 0;
		bool ok = w <= g_batch.n && h <= g_batch.n;
		if (ok) {
			pic.assign(((size_t)w * h + 3) & ~3, 0);
			for (const Quad& q : group) {
				int ox = (int)lroundf((q.x0 - a.x0) / sx) - l + PAD, oy = (int)lroundf((q.y0 - a.y0) / sy) - t + PAD;
				for (int j = 0; j < q.h; j++) {
					const uint16_t* src = (const uint16_t*)cmds[q.cmd].st.tex->row(q.v + j) + q.u;
					for (int i = 0; i < q.w; i++) {
						uint16_t c = src[q.flip ? q.w - 1 - i : i];
						if (c >> 12) pic[(size_t)(oy + j) * w + ox + i] = c, ok &= c >> 12 == 15; // half see-through: an effect
					}
				}
			}
		}
		if (ok) {
			uint64_t key = ((uint64_t)palette_serial() << 32) ^ ((uint64_t)w << 16) ^ h;
			for (size_t i = 0; i < pic.size(); i += 4) { // four texels at a time
				uint64_t c;
				memcpy(&c, &pic[i], 8);
				key = (key ^ c) * 0x9E3779B97F4A7C15ull, key ^= key >> 29;
			}
			auto it = g_pictures.find(key);
			if (it != g_pictures.end()) x = it->second.first, y = it->second.second;
			else {
				int bx, by;
				Shelf was = shelf;
				ok = shelf.place(w, h, bx, by); // else its turn comes in the next frames
				if (ok && !g_shelf.place(w, h, x, y)) full = true, ok = false, shelf = was;
				if (ok) {
					for (int j = 0; j < h; j++)
						for (int i = 0; i < w; i++) {
							uint32_t c = pic[(size_t)j * w + i];
							batch[(size_t)(by + j) * g_batch.n + bx + i] = (c >> 12) * 0x11000000 | (c & 15) * 0x110000 | (c >> 4 & 15) * 0x1100 | (c >> 8 & 15) * 0x11;
						}
					copies.push_back({ bx, by, x, y, w, h });
					g_pictures[key] = { x, y };
				}
			}
		}
		if (ok) {
			draw(a.cmd, (uint32_t)(vs.size() + added.size()), true);
			for (int k = 0; k < 6; k++) { // the box, a texel wider all round: the smooth outline swells a little
				TLV v = a.p[k];
				bool right = v.x > (a.x0 + a.x1) / 2, low = v.y > (a.y0 + a.y1) / 2;
				v.x = a.x0 + (right ? r + 1 : l - 1) * sx, v.y = a.y0 + (low ? b + 1 : t - 1) * sy;
				v.u = float(right ? x + w - PAD + 1 : x + PAD - 1) / ATLAS, v.v = float(low ? y + h - PAD + 1 : y + PAD - 1) / ATLAS;
				added.push_back(v);
			}
		} else
			for (const Quad& q : group) draw(q.cmd, q.first, false);
		group.clear();
	};

	for (uint32_t i = 0; i < cmds.size(); i++) {
		const DrawCmd& c = cmds[i];
		const Surface* t = c.st.tex;
		if (tags[i] != DC_SPRITE || !t || t->fmt != PF_4444 || c.count % 6) {
			finish();
			continue;
		}
		g_mine[i] = 1;
		for (uint32_t k = c.first; k < c.first + c.count; k += 6) {
			Quad q;
			bool ok = read_quad(&vs[k], t, q);
			q.cmd = i, q.first = k;
			if (ok && group.size()) { // the same person: one anchor, one scale, one state
				const Quad& a = group[0];
				RState st = cmds[a.cmd].st;
				st.tex = c.st.tex;
				if (q.p->rhw != a.p->rhw || q.p->c != a.p->c || memcmp(&st, &c.st, sizeof st) || fabsf((q.x1 - q.x0) / q.w * a.w / (a.x1 - a.x0) - 1) > 0.02f) finish();
			}
			if (!ok) finish(), draw(i, k, false);
			else group.push_back(q);
		}
	}
	finish();
	vs.insert(vs.end(), added.begin(), added.end());

	if (copies.empty()) return;
	redraw(g_batch, g_batch.n, std::min(shelf.y + shelf.high + 4, g_batch.n), batch.data(), g_sheet, true, 0);
	for (const Copy& c : copies) glCopyImageSubData(g_sheet, GL_TEXTURE_2D, 0, c.x * S, c.y * S, 0, g_atlas, GL_TEXTURE_2D, 0, c.ax * S, c.ay * S, 0, c.w * S, c.h * S, 1);
	glGenerateTextureMipmap(g_atlas);
}

bool people_draw_hook(size_t i, const DrawCmd& c, int tag)
{
	if (i >= g_mine.size() || !g_mine[i]) return false;
	auto it = std::lower_bound(g_people.begin(), g_people.end(), i, [](const PeopleDraw& d, size_t cmd) { return d.cmd < cmd; });
	if (it == g_people.end() || it->cmd != i) return true; // all of it went into the picture of an earlier one
	apply_state(c.st, tag);
	GLuint own = r_texture(c.st.tex);
	for (; it != g_people.end() && it->cmd == i; ++it) {
		glBindTextureUnit(0, it->ours ? g_atlas : own);
		glDrawArrays(GL_TRIANGLES, it->first, it->count);
	}
	return true;
}
