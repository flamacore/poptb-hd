// OpenGL renderer: the game's frame is recorded (triangles, states, clears) and drawn when it flips.
// 3D goes to the scene target at the window's resolution; the game's CPU-drawn 2D layer (its back buffer memory) is
// composited on top, scaled from the game's resolution. In 16-bit modes, back buffer pixels holding SENTINEL16 are
// "not drawn by the 2D code" and show the 3D scene.
#include "pophd.h"
#include "hd.h"
#include <algorithm>
#include <cstring>
#include <string>
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb/stb_image_write.h>

extern Surface* g_rt;
const uint16_t SENTINEL16 = 0x0821; // r1 g1 b1: never written by the game's 2D code (hopefully)

static HWND g_hwnd;
static HDC g_hdc;
static HGLRC g_ctx;
static bool g_gl_failed;

struct Frame {
	std::vector<TLV> v;
	std::vector<DrawCmd> cmds;
	bool has3d = false, viewport_cleared = false;
};
static Frame g_frame;
static bool g_last_scene_valid;
static uint32_t g_frameno;

// ---------------------------------------------------------------- GL helpers
GLuint gl_shader(const char* name, const char* vs, const char* fs)
{
	auto compile = [&](GLenum type, const char* src) {
		GLuint s = glCreateShader(type);
		glShaderSource(s, 1, &src, nullptr);
		glCompileShader(s);
		GLint ok;
		glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
		if (!ok) {
			char log[4096];
			glGetShaderInfoLog(s, sizeof log, nullptr, log);
			logf("shader %s (%s) failed:\n%s", name, type == GL_VERTEX_SHADER ? "vs" : "fs", log);
		}
		return s;
	};
	GLuint p = glCreateProgram();
	GLuint a = compile(GL_VERTEX_SHADER, vs), b = compile(GL_FRAGMENT_SHADER, fs);
	glAttachShader(p, a);
	glAttachShader(p, b);
	glLinkProgram(p);
	GLint ok;
	glGetProgramiv(p, GL_LINK_STATUS, &ok);
	if (!ok) {
		char log[4096];
		glGetProgramInfoLog(p, sizeof log, nullptr, log);
		logf("program %s link failed:\n%s", name, log);
	}
	glDeleteShader(a);
	glDeleteShader(b);
	return p;
}

void Target::resize(int nw, int nh)
{
	if (nw == w && nh == h && fbo) return;
	w = nw, h = nh;
	if (!fbo) glCreateFramebuffers(1, &fbo);
	for (int i = 0; i < n; i++) {
		if (tex[i]) glDeleteTextures(1, &tex[i]);
		glCreateTextures(GL_TEXTURE_2D, 1, &tex[i]);
		glTextureStorage2D(tex[i], 1, fmt[i], w, h);
		glTextureParameteri(tex[i], GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTextureParameteri(tex[i], GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTextureParameteri(tex[i], GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTextureParameteri(tex[i], GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		glNamedFramebufferTexture(fbo, GL_COLOR_ATTACHMENT0 + i, tex[i], 0);
	}
	if (depth_fmt) {
		if (depth) glDeleteTextures(1, &depth);
		glCreateTextures(GL_TEXTURE_2D, 1, &depth);
		glTextureStorage2D(depth, 1, depth_fmt, w, h);
		glTextureParameteri(depth, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTextureParameteri(depth, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glNamedFramebufferTexture(fbo, GL_DEPTH_ATTACHMENT, depth, 0);
	}
	GLenum bufs[8];
	for (int i = 0; i < n; i++) bufs[i] = GL_COLOR_ATTACHMENT0 + i;
	glNamedFramebufferDrawBuffers(fbo, n, bufs);
	GLenum st = glCheckNamedFramebufferStatus(fbo, GL_FRAMEBUFFER);
	if (st != GL_FRAMEBUFFER_COMPLETE) logf("framebuffer incomplete %04x (%dx%d)", st, w, h);
}

// ---------------------------------------------------------------- shaders
static const char* GAME_VS = R"(#version 460 core
layout(location = 0) in vec4 a_pos; // x, y (game px), z (0..1), rhw
layout(location = 1) in vec4 a_col;
layout(location = 2) in vec4 a_spec;
layout(location = 3) in vec2 a_uv;
layout(location = 0) uniform vec4 u_screen; // game w, h, 1/w, 1/h
layout(location = 1) uniform vec4 u_cam;    // projection: screen = (cx + fx x / z, cy - fy y / z) (game px, record offset included)
layout(location = 2) uniform vec2 u_jitter; // TAA: NDC offset of this frame
out vec4 v_col;
flat out vec4 v_colf;
out vec4 v_spec;
flat out vec4 v_specf;
out vec2 v_uv;
out vec4 v_view; // view space (x right, y up, z forward, game units); w: 1 has depth
void main()
{
	bool depth = a_pos.w < 0.9999;
	float w = depth ? 1.0 / a_pos.w : 1.0;
	vec2 p = a_pos.xy + 0.5; // D3D pixel centres are on integers
	vec2 ndc = vec2(p.x * u_screen.z * 2.0 - 1.0, 1.0 - p.y * u_screen.w * 2.0);
	gl_Position = vec4((ndc + (depth ? u_jitter : vec2(0.0))) * w, a_pos.z * w, w); // the interface stays put
	v_col = a_col;
	v_colf = a_col;
	v_spec = a_spec;
	v_specf = a_spec;
	v_uv = a_uv;
	v_view = depth ? vec4((a_pos.x - u_cam.x) * w / u_cam.z, (u_cam.y - a_pos.y) * w / u_cam.w, w, 1.0) : vec4(0.0);
}
)";

// explicit uniform locations: the landscape's program (terrain.cpp) shares them, apply_state sets either
static const char* GAME_FS = R"(
in vec4 v_col;
flat in vec4 v_colf;
in vec4 v_spec;
flat in vec4 v_specf;
in vec2 v_uv;
in vec4 v_view;
#ifdef TESS
in vec2 v_map; // on the smooth landscape: its normal per pixel
#endif
#ifdef SMOOTHN
in vec3 v_nrm; // smoothed model: the corners' normals interpolated
#endif
layout(location = 0) out vec4 o_color;
layout(location = 1) out vec4 o_albedo;  // surface colour without the game's vertex lighting, a = gate
layout(location = 2) out vec4 o_normal;  // view-space normal, a = gate
layout(location = 3) out vec4 o_emit;    // rgb glow (added), a interface cover (added)
layout(location = 4) out vec4 o_depth;   // r view depth (0: none), g surface tag, b relief toward the sun + 4 x gloss (0..63), a = gate
uniform sampler2D u_tex;
layout(location = 3) uniform int u_flags;   // 1 textured, 2 flat, 4 specular, 8 fog, 16 alpha test, 32 colour key, 64 texture has alpha
layout(location = 4) uniform int u_mapblend;
layout(location = 5) uniform int u_afunc;
layout(location = 6) uniform float u_aref;
layout(location = 7) uniform vec4 u_fogcolor;
layout(location = 8) uniform vec4 u_fog;    // table mode, start, end, density
layout(location = 9) uniform int u_tag;     // draw class (hd.h DrawClass)
layout(location = 10) uniform int u_gmode;  // 0: G-buffer written, 1: written where solid (alpha >= 0.5), 2: glow (emission only), 3: colour only,
                       // 4: interface (depth target: "no surface here", where solid)
layout(location = 11) uniform vec2 u_relief; // bumps from the textures' brightness: x landscape, y models
layout(location = 12) uniform vec3 u_sunv;   // toward the sun (view space)
bool cmp(int f, float a, float b)
{
	switch (f) {
	case 1: return false;
	case 2: return a < b;
	case 3: return abs(a - b) < 0.002;
	case 4: return a <= b;
	case 5: return a > b;
	case 6: return abs(a - b) >= 0.002;
	case 7: return a >= b;
	default: return true;
	}
}
// Relief, as d2-hd's: the brightness of the game's textures as height (they were painted with their bumps lit), its
// slope over 1 and 2 texels (the wider one calms dithering) tilts the normal. The texels' directions on the surface come
// from the screen derivatives (a cotangent frame: no tangents needed); the slope is taken on the mip level shown.
// Only the fine grain: the slope of a blurrier mip is taken off, so shading painted over a whole surface (the game's
// landscape cells carry a ramp of their own) doesn't tilt it. A landscape cell has a texture of its own that doesn't
// continue into the next cell's (the game's seams): its samples stay inside it, and the bumps fade out at its edges.
float lum(vec2 uv, float lod) { return dot(textureLod(u_tex, uv, lod).rgb, vec3(0.3, 0.59, 0.11)); }
float slope(vec2 d, float lod, vec2 lo, vec2 hi)
{
	vec2 a = clamp(v_uv - d, lo, hi), b = clamp(v_uv + d, lo, hi);
	return lum(b, lod) - lum(a, lod) - lum(b, lod + 1.5) + lum(a, lod + 1.5);
}
vec3 relief(vec3 n, float k, bool cell, vec3 dx, vec3 dy, vec2 ux, vec2 uy)
{
	vec2 ts = vec2(textureSize(u_tex, 0));
	float lod = max(0.5 * log2(max(dot(ux * ts, ux * ts), dot(uy * ts, uy * ts))), 0.0);
	vec2 tx = exp2(lod) / ts, lo = cell ? 0.5 * tx : vec2(-1e9), hi = cell ? 1.0 - 0.5 * tx : vec2(1e9);
	if (cell) {
		vec2 e = min(v_uv, 1.0 - v_uv) / tx; // to the cell's edge, in texels
		k *= smoothstep(0.5, 1.5, min(e.x, e.y));
	}
	vec2 du = vec2(tx.x, 0.0), dv = vec2(0.0, tx.y);
	float gx = slope(du, lod, lo, hi) + 0.5 * slope(2.0 * du, lod, lo, hi);
	float gy = slope(dv, lod, lo, hi) + 0.5 * slope(2.0 * dv, lod, lo, hi);
	vec3 a = cross(dy, n), b = cross(n, dx);
	vec3 T = a * ux.x + b * uy.x, B = a * ux.y + b * uy.y; // where u and v grow
	float s = inversesqrt(max(max(dot(T, T), dot(B, B)), 1e-30));
	return normalize(n - k / (1.0 + 0.5 * lod) * s * (gx * T + gy * B));
}
#ifdef TESS
// The ground, per pixel. First the game's landscape cell painter (terrain.cpp): corners filtered, its detail texture
// filtered with a finer octave of itself, colours from tables baked per level (light x height row, layer cliff / 4 * 5 +
// footprints / 3). Then coded ground on top of it, at scales finer than the game's detail: what kind of ground a spot is
// comes from where it is and what the game paints there (every level's colours differ, so no colour means "grass"):
// slope and the cliff byte make rock, the shore and anything coloured like the level's beach is sand (ripples, wet near
// the water), footprints make paths, bright grey is snow, the rest is growth (blades). Each kind has its own small
// shapes (heights, in world units), which make the normals with the game's detail, and its own light and dark.
uniform sampler2D u_land;         // per map point: light, height row, cliff
uniform sampler2D u_disp;         // the level's detail texture (signed), 32 texels a cell
uniform sampler2DArray u_landcol;
uniform sampler2D u_foot;         // footprints per painter texel (0..12, / 255)
uniform sampler2D u_shift;        // along the shores the land is drawn from this far to the side (terrain.cpp shore_shift)
uniform vec4 u_paint;             // x: on, y: finer detail, z: coded ground, w: the colour table's first land row (0: keep its water)
vec3 landLayer(vec2 uv, float k, float f) { return texture(u_landcol, vec3(uv, k * 5.0 + f)).rgb; }
// noise on lattices that repeat with the map (128 cells), so nothing jumps where the world wraps
float hashp(vec2 i, vec2 P)
{
	vec3 q = fract(vec3(mod(i, P).xyx) * 0.1031);
	q += dot(q, q.yzx + 33.33);
	return fract((q.x + q.y) * q.z);
}
vec2 hashp2(vec2 i, vec2 P)
{
	vec3 q = fract(vec3(mod(i, P).xyx) * vec3(0.1031, 0.1030, 0.0973));
	q += dot(q, q.yzx + 33.33);
	return fract((q.xx + q.yz) * q.zy);
}
float vnoise(vec2 m, vec2 fq) // value noise, fq per cell (whole numbers)
{
	vec2 p = m * fq, i = floor(p), f = fract(p), u = f * f * (3.0 - 2.0 * f), P = 128.0 * fq;
	return mix(mix(hashp(i, P), hashp(i + vec2(1.0, 0.0), P), u.x), mix(hashp(i + vec2(0.0, 1.0), P), hashp(i + vec2(1.0), P), u.x), u.y);
}
vec3 cells(vec2 m, float fq) // x: distance to the nearest point, y: to the second, z: the nearest one's random
{
	vec2 p = m * fq, i = floor(p), f = fract(p), P = vec2(128.0 * fq);
	float d1 = 8.0, d2 = 8.0, id = 0.0;
	for (int y = -1; y <= 1; y++)
		for (int x = -1; x <= 1; x++) {
			vec2 g = vec2(x, y);
			float d = length(g + hashp2(i + g, P) - f);
			if (d < d1) d2 = d1, d1 = d, id = hashp(i + g + vec2(0.5, 0.25), P);
			else if (d < d2) d2 = d;
		}
	return vec3(d1, d2, id);
}
float blades(vec2 m, float fq) // a blade from each lattice point, turned at random: tapered ridges, higher toward the tip
{
	vec2 p = m * fq, i = floor(p), f = fract(p), P = vec2(128.0 * fq);
	float h = 0.0;
	for (int y = -1; y <= 1; y++)
		for (int x = -1; x <= 1; x++) {
			vec2 g = vec2(x, y), r = hashp2(i + g, P);
			float a = r.x * 6.2832, len = 0.55 + 0.45 * r.y;
			vec2 q = f - g - r, dir = vec2(cos(a), sin(a));
			float u = dot(q, dir) / len, v = abs(dot(q, vec2(-dir.y, dir.x)));
			float w = 0.13 * (1.0 - u);
			if (u > 0.0 && u < 1.0 && v < w) h = max(h, (1.0 - v / w) * (0.4 + 0.6 * u));
		}
	return h;
}
float fadeAt(float F, float fq) { return 1.0 - smoothstep(0.2, 0.55, F * fq); } // F: cells per pixel; gone before it shimmers
struct Ground { float sand, grass, rock, snow, path, wet, shore, F, k, detail; };
vec2 groundAt(vec2 m, Ground g) // x: height (world units), y: brightness
{
	float F = g.F, h = 0.0, b = 1.0, a;
	// the game's own detail as height (calmer on paths and wet sand)
	a = fadeAt(F, 24.0) * (1.0 - 0.5 * g.path - 0.5 * g.wet);
	if (a > 0.01) {
		const mat2 R = mat2(0.8, 0.6, -0.6, 0.8);
		h += 0.03 * a * (texture(u_disp, m / 8.0).r + 0.5 * g.detail * texture(u_disp, R * m * 0.43).r * fadeAt(F, 80.0));
	}
	if (g.k <= 0.0) return vec2(h, 1.0);
	// grain: sand, paths, a little under growth
	a = fadeAt(F, 96.0) * (g.sand + g.path + 0.4 * g.grass) * g.k;
	if (a > 0.01) {
		float n = vnoise(m, vec2(96.0)) + 0.5 * vnoise(m, vec2(53.0)) - 0.75;
		h += 0.6 * a * n, b += 0.12 * a * n;
	}
	// ripples on the shore's sand (faint inland), along a wind that wanders
	a = fadeAt(F, 18.0) * g.sand * mix(0.25, 1.0, g.shore) * g.k;
	if (a > 0.01) {
		float r = 0.5 + 0.5 * sin(6.2832 * (dot(m, vec2(7.0, 4.0)) + 1.8 * vnoise(m, vec2(3.0)) + 0.6 * vnoise(m, vec2(7.0))));
		h += 1.4 * a * r * r, b += 0.06 * a * (r - 0.5);
	}
	// pebbles (not where the water smooths the sand)
	a = fadeAt(F, 24.0) * (0.5 * g.sand + g.path + 0.6 * g.grass) * (1.0 - g.wet) * g.k;
	if (a > 0.01) {
		vec3 c = cells(m, 24.0);
		float pb = step(c.z, 0.28) * smoothstep(0.45, 0.12, c.x);
		h += 2.2 * a * pb * (0.5 + 1.8 * c.z), b += a * pb * (1.4 * c.z - 0.15);
	}
	// growth: blades at two sizes
	a = fadeAt(F, 40.0) * g.grass * g.k;
	if (a > 0.01) {
		float s = max(blades(m, 40.0), 0.7 * blades(m + vec2(0.31, 0.17), 27.0));
		h += 1.6 * a * s, b += 0.3 * a * (s - 0.35);
	}
	// rock: plates split by cracks, finer cracks within
	a = fadeAt(F, 6.0) * g.rock * g.k;
	if (a > 0.01) {
		vec3 c = cells(m, 6.0), e = cells(m + vec2(0.37, 0.11), 19.0);
		float cr = 1.0 - smoothstep(0.0, 0.05, c.y - c.x), cr2 = (1.0 - smoothstep(0.0, 0.06, e.y - e.x)) * fadeAt(F, 19.0);
		h += a * (2.5 * c.z + 1.2 * (1.0 - c.x) - 3.0 * cr - 1.0 * cr2);
		b *= 1.0 + a * (0.25 * (c.z - 0.5) - 0.3 * cr - 0.15 * cr2);
	}
	// snow: drifts
	a = fadeAt(F, 9.0) * g.snow * g.k;
	if (a > 0.01) h += 2.0 * a * vnoise(m, vec2(3.0, 9.0));
	return vec2(h, b);
}
vec3 chroma(vec3 c) { return c / max(c.r + c.g + c.b, 1e-3); }
// the ground's colour; nview: its normal (view space; relief = strength of the bumps), shine: wetness / gloss
vec3 paintGround(vec2 m, float F, float relief, out vec3 nview, out float shine)
{
	vec3 p = texture(u_land, (m + texture(u_shift, m / 128.0).rg + 0.5 - 1.0 / 64.0) / 128.0).rgb;
	vec2 u = m / 8.0;
	float d = texture(u_disp, u).r, e = texture(u_disp, u + 1.0 / 256.0).r - d; // e: its slope toward +x +z, as the game's
	const mat2 R = mat2(0.8, 0.6, -0.6, 0.8); // the finer octave: turned, ~3.4 times finer, so its grain doesn't line up
	vec2 uf = R * m * 0.43;
	float df = texture(u_disp, uf).r;
	d += 0.5 * u_paint.y * df, e += 0.5 * u_paint.y * (texture(u_disp, uf + R * vec2(1.0 / 256.0)).r - df);
	float row = p.y + clamp(320.0 + 3.0 * (p.y - 128.0), 320.0, 1024.0) * d / 1024.0;
	// the game paints its lowest land in the water's colours (its shallows). With the new sea that ground is above the
	// water (blue blotches on the beach) or seen through it (a blue rim): folded back into the first land colours (wet
	// sand, below)
	if (row < u_paint.w) row = u_paint.w + 0.5 * (u_paint.w - row);
	float hs = heightAt(m); // the drawn surface (the sea at 2)
	vec2 uv = vec2((clamp(p.x + e / 4.0, 0.0, 255.0) + 0.5) / 256.0, (row + 0.5) / 1152.0);
	float k = clamp(p.z / 4.0, 0.0, 63.0), f = clamp(texture(u_foot, m / 128.0).r * 85.0, 0.0, 4.0);
	float k0 = min(floor(k), 62.0), f0 = min(floor(f), 3.0);
	vec3 a = landLayer(uv, k0, f0);
	if (k > k0) a = mix(a, landLayer(uv, k0 + 1.0, f0), k - k0);
	if (f > f0) {
		vec3 b = landLayer(uv, k0, f0 + 1.0);
		if (k > k0) b = mix(b, landLayer(uv, k0 + 1.0, f0 + 1.0), k - k0);
		a = mix(a, b, f - f0);
	}
	// what kind of ground
	vec3 ns = surfaceNormal(m);
	float lum = dot(a, vec3(0.3, 0.59, 0.11)), sat = max(a.r, max(a.g, a.b)) - min(a.r, min(a.g, a.b));
	vec3 beach = landLayer(vec2(0.5, (max(u_paint.w, 130.0) + 20.5) / 1152.0), 0.0, 0.0);
	Ground g;
	g.rock = smoothstep(0.16, 0.36, 1.0 - ns.y); // steep (the cliff byte is set on plain land too)
	g.snow = smoothstep(0.62, 0.8, lum) * (1.0 - smoothstep(0.08, 0.2, sat)) * (1.0 - g.rock);
	float rest = 1.0 - g.rock - g.snow;
	g.path = rest * smoothstep(0.08, 0.4, textureLod(u_foot, m / 128.0, 4.0).r * 85.0);
	float sandy = max(1.0 - smoothstep(0.025, 0.08, distance(chroma(a), chroma(beach))), 1.0 - smoothstep(25.0, 70.0, hs)); // like the beach, or on it
	g.sand = (rest - g.path) * sandy;
	g.grass = rest - g.path - g.sand;
	g.wet = (1.0 - smoothstep(3.0, 11.0, hs)) * (1.0 - g.rock);
	g.shore = 1.0 - smoothstep(25.0, 90.0, hs);
	g.F = F, g.k = u_paint.z, g.detail = u_paint.y;
	// its shapes: normals from the height's slope (a step of about half a pixel), on the smooth surface's own slope
	vec2 h0 = groundAt(m, g);
	float st = max(0.5 * F, 1.0 / 4096.0);
	vec2 gr = (vec2(groundAt(m + vec2(st, 0.0), g).x, groundAt(m + vec2(0.0, st), g).x) - h0.x) / st / 256.0 * relief;
	nview = viewNormal(normalize(vec3(ns.x / ns.y - gr.x, 1.0, ns.z / ns.y - gr.y)), v_view.xyz);
	// its light and dark: the kinds' own, higher parts a little lighter, wet ground darker and glossy
	a *= h0.y * (1.0 + 0.035 * u_paint.z * clamp(h0.x, -4.0, 4.0));
	a = mix(a, a * a * 1.25, 0.45 * g.wet * u_paint.z); // wet: darker, deeper colour
	shine = clamp((0.85 * g.wet + 0.25 * g.snow + 0.06 * g.rock) * u_paint.z, 0.0, 1.0);
	return a;
}
#endif
void main()
{
	vec3 dx = dFdx(v_view.xyz), dy = dFdy(v_view.xyz); // derivatives before any discard
	vec2 ux = dFdx(v_uv), uy = dFdy(v_uv);
	float shine = 0.0;
#ifdef TESS
	float cpp = max(length(dFdx(v_map)), length(dFdy(v_map))); // map cells per pixel
	vec3 ng = vec3(0.0);
	vec3 n = viewNormal(surfaceNormal(v_map), v_view.xyz);
#else
	// flat normal of the triangle (window y is up, as view y)
	vec3 cr = cross(dy, dx);
	vec3 n = v_view.w > 0.5 && dot(cr, cr) > 1e-30 ? normalize(cr) : vec3(0.0, 0.0, -1.0);
#ifdef SMOOTHN
	vec3 sn = normalize(v_nrm);
	n = dot(sn, n) < 0.0 ? -sn : sn; // on the side that faces the camera, as the flat one
#endif
#endif
	float bump = 0.0;
	vec4 col = (u_flags & 2) != 0 ? v_colf : v_col;
	vec4 spec = (u_flags & 2) != 0 ? v_specf : v_spec;
	vec4 c = col;
	vec3 albedo = col.rgb;
	if ((u_flags & 1) != 0) {
		vec4 t = texture(u_tex, v_uv);
#ifdef TESS
		if (u_paint.x > 0.0) t = vec4(paintGround(v_map, cpp, u_relief.x, ng, shine), 1.0);
#endif
		bool ta = (u_flags & 64) != 0;
		if ((u_flags & 32) != 0 && t.a < 0.5) discard;
		switch (u_mapblend) {
		case 1: case 7: c = t; break;                                   // DECAL, COPY
		case 2: c = vec4(t.rgb * col.rgb, ta ? t.a : col.a); break;      // MODULATE
		case 3: c = vec4(mix(col.rgb, t.rgb, t.a), col.a); break;       // DECALALPHA
		case 4: c = t * col; break;                                     // MODULATEALPHA
		case 8: c = vec4(t.rgb + col.rgb, col.a); break;                // ADD
		default: c = t * col; break;
		}
		albedo = t.rgb;
		float k = u_tag == 1 ? u_relief.x : u_tag == 2 ? u_relief.y : 0.0; // landscape, models
		if (k > 0.0 && v_view.w > 0.5) {
#ifdef TESS
			vec3 nb = u_paint.x > 0.0 ? ng : relief(n, k, u_tag == 1, dx, dy, ux, uy);
#else
			vec3 nb = relief(n, k, u_tag == 1, dx, dy, ux, uy);
#endif
			bump = (dot(nb, u_sunv) - dot(n, u_sunv)) * smoothstep(-0.1, 0.25, dot(n, u_sunv)); // none where the sun can't reach
			n = nb;
		}
	}
	if ((u_flags & 16) != 0 && !cmp(u_afunc, c.a, u_aref)) discard;
	if ((u_flags & 4) != 0) c.rgb += spec.rgb;
	if ((u_flags & 8) != 0) {
		float f = spec.a; // vertex fog: 1 clear, 0 fog
		int mode = int(u_fog.x);
		float z = gl_FragCoord.z;
		if (mode == 3) f = clamp((u_fog.z - z) / max(u_fog.z - u_fog.y, 1e-5), 0.0, 1.0);
		else if (mode == 1) f = exp(-u_fog.w * z);
		else if (mode == 2) f = exp(-(u_fog.w * z) * (u_fog.w * z));
		c.rgb = mix(u_fogcolor.rgb, c.rgb, f);
	}
	o_color = c;
	float gate = u_gmode == 1 || u_gmode == 4 ? step(0.5, c.a) : 1.0;
	o_albedo = vec4(albedo, gate);
	o_normal = vec4(n, gate);
	o_emit = u_gmode == 2 ? vec4(c.rgb * c.a, 0.0) : u_gmode == 4 ? vec4(0.0, 0.0, 0.0, c.a) : vec4(0.0); // a: the interface's cover
	// b: relief toward the sun (-2..2) + 4 x gloss in 63 steps
	o_depth = vec4(v_view.w > 0.5 ? v_view.z : 0.0, float(u_tag), clamp(bump, -1.95, 1.95) + 4.0 * floor(shine * 63.0 + 0.5), gate);
}
)";

static const char* QUAD_VS = R"(#version 460 core
uniform vec4 u_rect; // x, y, w, h in target NDC (0..1 space)
uniform int u_flipv;  // 1: the source is a framebuffer texture (rows bottom-up)
out vec2 v_uv;
void main()
{
	vec2 p = vec2(gl_VertexID & 1, gl_VertexID >> 1);
	v_uv = vec2(p.x, u_flipv != 0 ? p.y : 1.0 - p.y);
	gl_Position = vec4((u_rect.xy + p * u_rect.zw) * 2.0 - 1.0, 0.0, 1.0);
}
)";

// the game's 2D layer: 8-bit (palette) or 16-bit (565, sentinel = transparent), sharp-bilinear upscaling
static const char* OVERLAY_FS = R"(#version 460 core
in vec2 v_uv;
out vec4 o;
uniform usampler2D u_src;
uniform sampler2D u_pal;
uniform int u_mode;     // 0: 8-bit, 1: 16-bit 565
uniform int u_sentinel; // 1: SENTINEL16 pixels are transparent
uniform vec2 u_size;    // game px
uniform vec2 u_scale;   // output px per game px
uniform int u_filter;
vec4 fetch(ivec2 p)
{
	p = clamp(p, ivec2(0), ivec2(u_size) - 1);
	uint v = texelFetch(u_src, p, 0).r;
	if (u_mode == 0) return vec4(texelFetch(u_pal, ivec2(int(v), 0), 0).rgb, 1.0);
	if (u_sentinel != 0 && v == 0x0821u) return vec4(0.0);
	return vec4(float((v >> 11) & 31u) / 31.0, float((v >> 5) & 63u) / 63.0, float(v & 31u) / 31.0, 1.0);
}
void main()
{
	vec2 px = v_uv * u_size;
	if (u_filter == 0) { o = fetch(ivec2(px)); return; }
	// sharp bilinear: nearest inside a game pixel, a one-output-pixel blend at its edges
	vec2 f = fract(px - 0.5);
	vec2 base = floor(px - 0.5);
	vec2 sharp = clamp((f - 0.5) * u_scale + 0.5, 0.0, 1.0);
	ivec2 b = ivec2(base);
	vec4 a = fetch(b), bb = fetch(b + ivec2(1, 0)), c = fetch(b + ivec2(0, 1)), d = fetch(b + ivec2(1, 1));
	// premultiplied so transparent pixels do not bleed colour
	a.rgb *= a.a; bb.rgb *= bb.a; c.rgb *= c.a; d.rgb *= d.a;
	vec4 r = mix(mix(a, bb, sharp.x), mix(c, d, sharp.x), sharp.y);
	o = r.a > 0.0 ? vec4(r.rgb / r.a, r.a) : vec4(0.0);
}
)";

static const char* BLIT_FS = R"(#version 460 core
in vec2 v_uv;
out vec4 o;
uniform sampler2D u_src;
uniform sampler2D u_gamma; // 256x1 ramp
uniform int u_use_gamma;
void main()
{
	vec4 c = texture(u_src, v_uv);
	c.rgb = clamp(c.rgb, 0.0, 1.0);
	if (u_use_gamma != 0)
		c.rgb = vec3(texture(u_gamma, vec2(c.r * 255.0 / 256.0 + 0.5 / 256.0, 0.5)).r,
		             texture(u_gamma, vec2(c.g * 255.0 / 256.0 + 0.5 / 256.0, 0.5)).g,
		             texture(u_gamma, vec2(c.b * 255.0 / 256.0 + 0.5 / 256.0, 0.5)).b);
	o = vec4(c.rgb, 1.0);
}
)";

static GLuint g_game_prog, g_overlay_prog, g_blit_prog;
static GLint u_screen, u_flags, u_mapblend, u_afunc, u_aref, u_fogcolor, u_fog, u_tag, u_gmode, u_cam, u_jitter;
float g_hd_cam[4] = { 320, 240, 1, 1 }, g_hd_jitter[2];
static GLuint g_vao, g_vbo, g_quad_vao;
GLuint r_vao() { return g_vao; }
static size_t g_vbo_size;
static GLuint g_samplers[2][2]; // [clamp][linear]
static GLuint g_overlay_tex, g_pal_tex, g_gamma_tex, g_white_tex;
static int g_overlay_w, g_overlay_h;
static GLenum g_overlay_fmt;
static bool g_use_gamma;
Target g_scene, g_final;

static void APIENTRY gl_debug(GLenum, GLenum type, GLuint, GLenum sev, GLsizei, const GLchar* msg, const void*)
{
	if (sev == GL_DEBUG_SEVERITY_NOTIFICATION) return;
	static int n;
	if (n++ < 50) logf("GL: %s", msg);
}

static bool create_context()
{
	PIXELFORMATDESCRIPTOR pfd = { sizeof pfd, 1, PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER, PFD_TYPE_RGBA, 32 };
	pfd.cDepthBits = 0;
	g_hdc = GetDC(g_hwnd);
	int pf = ChoosePixelFormat(g_hdc, &pfd);
	if (!SetPixelFormat(g_hdc, pf, &pfd)) logf("SetPixelFormat failed (%lu): window already has one?", GetLastError());
	HGLRC tmp = wglCreateContext(g_hdc);
	wglMakeCurrent(g_hdc, tmp);
	glewExperimental = GL_TRUE;
	if (glewInit() != GLEW_OK) {
		logf("glewInit failed");
		return false;
	}
	int attr[] = { WGL_CONTEXT_MAJOR_VERSION_ARB, 4, WGL_CONTEXT_MINOR_VERSION_ARB, 6, WGL_CONTEXT_PROFILE_MASK_ARB,
		           WGL_CONTEXT_CORE_PROFILE_BIT_ARB, WGL_CONTEXT_FLAGS_ARB, getenv("POPHD_GLDEBUG") ? WGL_CONTEXT_DEBUG_BIT_ARB : 0, 0 };
	g_ctx = wglCreateContextAttribsARB ? wglCreateContextAttribsARB(g_hdc, nullptr, attr) : nullptr;
	wglMakeCurrent(nullptr, nullptr);
	wglDeleteContext(tmp);
	if (!g_ctx) {
		logf("OpenGL 4.6 core context not available");
		return false;
	}
	wglMakeCurrent(g_hdc, g_ctx);
	glewExperimental = GL_TRUE;
	glewInit();
	glGetError();
	logf("OpenGL %s on %s", glGetString(GL_VERSION), glGetString(GL_RENDERER));
	if (getenv("POPHD_GLDEBUG")) {
		glEnable(GL_DEBUG_OUTPUT_SYNCHRONOUS);
		glDebugMessageCallback(gl_debug, nullptr);
	}
	if (wglSwapIntervalEXT) wglSwapIntervalEXT(cfg.test_frames ? 0 : cfg.vsync);

	g_game_prog = gl_shader("game", GAME_VS, r_game_fs("").c_str());
	u_screen = glGetUniformLocation(g_game_prog, "u_screen");
	u_flags = glGetUniformLocation(g_game_prog, "u_flags");
	u_mapblend = glGetUniformLocation(g_game_prog, "u_mapblend");
	u_afunc = glGetUniformLocation(g_game_prog, "u_afunc");
	u_aref = glGetUniformLocation(g_game_prog, "u_aref");
	u_fogcolor = glGetUniformLocation(g_game_prog, "u_fogcolor");
	u_fog = glGetUniformLocation(g_game_prog, "u_fog");
	u_tag = glGetUniformLocation(g_game_prog, "u_tag");
	u_gmode = glGetUniformLocation(g_game_prog, "u_gmode");
	u_cam = glGetUniformLocation(g_game_prog, "u_cam");
	u_jitter = glGetUniformLocation(g_game_prog, "u_jitter");
	g_overlay_prog = gl_shader("overlay", QUAD_VS, OVERLAY_FS);
	g_blit_prog = gl_shader("blit", QUAD_VS, BLIT_FS);

	glCreateVertexArrays(1, &g_quad_vao);
	glCreateVertexArrays(1, &g_vao);
	glCreateBuffers(1, &g_vbo);
	glVertexArrayVertexBuffer(g_vao, 0, g_vbo, 0, sizeof(TLV));
	glEnableVertexArrayAttrib(g_vao, 0);
	glVertexArrayAttribFormat(g_vao, 0, 4, GL_FLOAT, GL_FALSE, 0);
	glEnableVertexArrayAttrib(g_vao, 1);
	glVertexArrayAttribFormat(g_vao, 1, GL_BGRA, GL_UNSIGNED_BYTE, GL_TRUE, 16);
	glEnableVertexArrayAttrib(g_vao, 2);
	glVertexArrayAttribFormat(g_vao, 2, GL_BGRA, GL_UNSIGNED_BYTE, GL_TRUE, 20);
	glEnableVertexArrayAttrib(g_vao, 3);
	glVertexArrayAttribFormat(g_vao, 3, 2, GL_FLOAT, GL_FALSE, 24);
	for (int i = 0; i < 4; i++) glVertexArrayAttribBinding(g_vao, i, 0);

	for (int c = 0; c < 2; c++)
		for (int l = 0; l < 2; l++) {
			GLuint& s = g_samplers[c][l];
			glCreateSamplers(1, &s);
			GLenum wrap = c ? GL_CLAMP_TO_EDGE : GL_REPEAT;
			glSamplerParameteri(s, GL_TEXTURE_WRAP_S, wrap);
			glSamplerParameteri(s, GL_TEXTURE_WRAP_T, wrap);
			glSamplerParameteri(s, GL_TEXTURE_MAG_FILTER, l ? GL_LINEAR : GL_NEAREST);
			glSamplerParameteri(s, GL_TEXTURE_MIN_FILTER, l ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_NEAREST);
			if (l && cfg.aniso > 1) glSamplerParameterf(s, GL_TEXTURE_MAX_ANISOTROPY, (float)cfg.aniso);
		}
	glCreateTextures(GL_TEXTURE_2D, 1, &g_pal_tex);
	glTextureStorage2D(g_pal_tex, 1, GL_RGBA8, 256, 1);
	glCreateTextures(GL_TEXTURE_2D, 1, &g_gamma_tex);
	glTextureStorage2D(g_gamma_tex, 1, GL_RGBA16, 256, 1);
	glTextureParameteri(g_gamma_tex, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTextureParameteri(g_gamma_tex, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTextureParameteri(g_gamma_tex, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glCreateTextures(GL_TEXTURE_2D, 1, &g_white_tex);
	glTextureStorage2D(g_white_tex, 1, GL_RGBA8, 1, 1);
	uint32_t white = 0xffffffff;
	glTextureSubImage2D(g_white_tex, 0, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &white);

	g_scene.n = 5;
	g_scene.fmt[0] = GL_RGBA16F; // the game's image
	g_scene.fmt[1] = GL_RGBA8;   // albedo
	g_scene.fmt[2] = GL_RGBA16F; // view-space normal
	g_scene.fmt[3] = GL_RGBA16F; // emission
	g_scene.fmt[4] = GL_RGBA32F; // view depth, surface tag, relief toward the sun
	g_scene.depth_fmt = GL_DEPTH_COMPONENT32F;
	g_final.n = 1;
	g_final.fmt[0] = GL_RGBA8;
	glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
	hd_init();
	return true;
}

static bool ensure_gl()
{
	if (g_gl_failed || !g_hwnd) return false;
	if (!g_ctx) {
		if (!create_context()) {
			g_gl_failed = true;
			MessageBoxA(nullptr, "poptb-hd needs OpenGL 4.6.", "poptb-hd", MB_OK | MB_ICONERROR);
			return false;
		}
	}
	if (wglGetCurrentContext() != g_ctx) wglMakeCurrent(g_hdc, g_ctx);
	return true;
}

void r_set_window(HWND hwnd)
{
	if (g_hwnd == hwnd) return;
	if (g_ctx && g_hwnd) {
		logf("game window changed: moving the GL context");
		wglMakeCurrent(nullptr, nullptr);
		ReleaseDC(g_hwnd, g_hdc);
		g_hdc = GetDC(hwnd);
		PIXELFORMATDESCRIPTOR pfd = { sizeof pfd, 1, PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER, PFD_TYPE_RGBA, 32 };
		SetPixelFormat(g_hdc, ChoosePixelFormat(g_hdc, &pfd), &pfd);
		wglMakeCurrent(g_hdc, g_ctx);
	}
	g_hwnd = hwnd;
}

// ---------------------------------------------------------------- textures
static inline uint8_t x5(uint32_t v) { return uint8_t((v << 3) | (v >> 2)); }
static inline uint8_t x6(uint32_t v) { return uint8_t((v << 2) | (v >> 4)); }
static inline uint8_t x4(uint32_t v) { return uint8_t(v * 17); }

static int g_prof_uploads;
static double g_prof_upload_ms;
static double qpc_ms()
{
	static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
	LARGE_INTEGER t;
	QueryPerformanceCounter(&t);
	return t.QuadPart * 1000.0 / f.QuadPart;
}

static void upload_texture(Surface* s)
{
	double t0 = qpc_ms();
	g_prof_uploads++;
	int w = s->w, h = s->h;
	std::vector<uint32_t> px((size_t)w * h);
	bool ck = s->has_ck;
	uint32_t lo = s->ck.dwColorSpaceLowValue, hi = std::max<uint32_t>(s->ck.dwColorSpaceHighValue, lo);
	bool alpha = ck;
	Palette* pal = s->pal ? s->pal : (g_dd && g_dd->primary ? g_dd->primary->pal : nullptr);
	for (int y = 0; y < h; y++) {
		const uint8_t* r = s->row(y);
		uint32_t* o = &px[(size_t)y * w];
		for (int x = 0; x < w; x++) {
			uint32_t v, c;
			switch (s->fmt) {
			case PF_P8: {
				v = r[x];
				PALETTEENTRY e = pal ? pal->e[v] : PALETTEENTRY{ (BYTE)v, (BYTE)v, (BYTE)v, 0 };
				c = 0xff000000u | (e.peBlue << 16) | (e.peGreen << 8) | e.peRed;
				break;
			}
			case PF_565: v = ((const uint16_t*)r)[x]; c = 0xff000000u | (x5(v & 31) << 16) | (x6((v >> 5) & 63) << 8) | x5(v >> 11); break;
			case PF_555: v = ((const uint16_t*)r)[x]; c = 0xff000000u | (x5(v & 31) << 16) | (x5((v >> 5) & 31) << 8) | x5((v >> 10) & 31); break;
			case PF_1555:
				v = ((const uint16_t*)r)[x];
				c = ((v & 0x8000) ? 0xff000000u : 0) | (x5(v & 31) << 16) | (x5((v >> 5) & 31) << 8) | x5((v >> 10) & 31);
				alpha = true;
				break;
			case PF_4444:
				v = ((const uint16_t*)r)[x];
				c = (uint32_t(x4(v >> 12)) << 24) | (x4(v & 15) << 16) | (x4((v >> 4) & 15) << 8) | x4((v >> 8) & 15);
				alpha = true;
				break;
			case PF_8888: v = ((const uint32_t*)r)[x]; c = (v & 0xff00ff00u) | ((v >> 16) & 0xff) | ((v & 0xff) << 16); alpha = true; break;
			default: v = ((const uint32_t*)r)[x]; c = 0xff000000u | ((v >> 16) & 0xff) | (v & 0xff00) | ((v & 0xff) << 16); break;
			}
			if (ck && v >= lo && v <= hi) c = 0;
			o[x] = c;
		}
	}
	if (ck) { // keyed texels take a neighbour's colour (alpha stays 0) so filtering does not pull in black
		std::vector<uint32_t> src = px;
		for (int y = 0; y < h; y++)
			for (int x = 0; x < w; x++) {
				if (src[(size_t)y * w + x] >> 24) continue;
				static const int d[8][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 }, { 1, 1 }, { -1, -1 }, { 1, -1 }, { -1, 1 } };
				for (auto& k : d) {
					int nx = x + k[0], ny = y + k[1];
					if (nx < 0 || ny < 0 || nx >= w || ny >= h) continue;
					uint32_t n = src[(size_t)ny * w + nx];
					if (n >> 24) {
						px[(size_t)y * w + x] = n & 0x00ffffff;
						break;
					}
				}
			}
	}
	s->sharp = clarity_wanted(s);
	int scale = s->sharp && clarity_fits(px) ? CLARITY_SCALE : 1;
	if (s->gltex && s->gl_scale != scale) glDeleteTextures(1, &s->gltex), s->gltex = 0;
	if (!s->gltex) {
		glCreateTextures(GL_TEXTURE_2D, 1, &s->gltex);
		int levels = 1;
		while ((std::max(w, h) * scale >> levels) > 0) levels++;
		glTextureStorage2D(s->gltex, levels, GL_RGBA8, w * scale, h * scale);
		s->gl_scale = scale;
	}
	hd_texture_pixels(s, px.data(), w, h);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
	if (scale > 1) clarity_draw(px, s->gltex);
	else glTextureSubImage2D(s->gltex, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
	glGenerateTextureMipmap(s->gltex);
	s->tex_alpha = alpha;
	s->dirty = false;
	s->pal_serial = pal ? pal->serial : 0;
	g_prof_upload_ms += qpc_ms() - t0;
}

void r_release_texture(Surface* s)
{
	if (s->gltex && g_ctx) {
		if (wglGetCurrentContext() != g_ctx) wglMakeCurrent(g_hdc, g_ctx);
		glDeleteTextures(1, &s->gltex);
	}
	s->gltex = 0;
	hd_forget_texture(s);
}

GLuint r_texture(Surface* s)
{
	if (!s) return g_white_tex;
	Palette* pal = s->pal ? s->pal : (g_dd && g_dd->primary ? g_dd->primary->pal : nullptr);
	if (s->dirty || !s->gltex || s->sharp != clarity_wanted(s) || (s->fmt == PF_P8 && pal && pal->serial != s->pal_serial)) upload_texture(s);
	return s->gltex;
}

// ---------------------------------------------------------------- recording
void r_first_draw_hook()
{
	g_frame.has3d = true;
	if (!g_frame.viewport_cleared && g_rt && pf_bpp(g_rt->fmt) == 2) {
		RECT r = g_viewport;
		r.right = std::min<LONG>(r.right, g_rt->w), r.bottom = std::min<LONG>(r.bottom, g_rt->h);
		for (int y = std::max<LONG>(r.top, 0); y < r.bottom; y++) {
			uint16_t* p = (uint16_t*)g_rt->row(y);
			for (int x = std::max<LONG>(r.left, 0); x < r.right; x++) p[x] = SENTINEL16;
		}
	}
}

bool r_frame_has_3d() { return g_frame.has3d; }

void r_draw(CmdKind kind, const RState& st, const TLV* v, uint32_t n, const WORD* idx, uint32_t ni, D3DPRIMITIVETYPE pt)
{
	if (!n) return;
	if (!g_frame.has3d) r_first_draw_hook();
	std::vector<TLV>& out = g_frame.v;
	uint32_t first = (uint32_t)out.size();
	uint32_t cnt = idx ? ni : n;
	auto at = [&](uint32_t i) -> const TLV& { return idx ? v[std::min<uint32_t>(idx[i], n - 1)] : v[i]; };
	switch (pt) {
	case D3DPT_TRIANGLELIST: case D3DPT_LINELIST: case D3DPT_POINTLIST:
		for (uint32_t i = 0; i < cnt; i++) out.push_back(at(i));
		break;
	case D3DPT_TRIANGLESTRIP:
		for (uint32_t i = 0; i + 2 < cnt; i++) {
			if (i & 1) out.push_back(at(i + 1)), out.push_back(at(i)), out.push_back(at(i + 2));
			else out.push_back(at(i)), out.push_back(at(i + 1)), out.push_back(at(i + 2));
		}
		break;
	case D3DPT_TRIANGLEFAN:
		for (uint32_t i = 1; i + 1 < cnt; i++) out.push_back(at(0)), out.push_back(at(i)), out.push_back(at(i + 1));
		break;
	case D3DPT_LINESTRIP:
		for (uint32_t i = 0; i + 1 < cnt; i++) out.push_back(at(i)), out.push_back(at(i + 1));
		break;
	default: return;
	}
	uint32_t added = (uint32_t)out.size() - first;
	if (!added) return;
	if (!g_frame.cmds.empty()) {
		DrawCmd& last = g_frame.cmds.back();
		if (last.kind == kind && last.first + last.count == first && !memcmp(&last.st, &st, sizeof st)) {
			last.count += added;
			return;
		}
	}
	DrawCmd c = {};
	c.kind = kind, c.first = first, c.count = added, c.st = st;
	g_frame.cmds.push_back(c);
}

void r_clear(DWORD flags, uint32_t color, float z, const RECT* rects, int n, bool sentinel)
{
	for (int i = 0; i < n; i++) {
		DrawCmd c = {};
		c.kind = CMD_CLEAR, c.clear_flags = flags, c.clear_color = color, c.clear_z = z, c.rect = rects[i];
		g_frame.cmds.push_back(c);
		if (sentinel && (flags & D3DCLEAR_TARGET) && g_rt && pf_bpp(g_rt->fmt) == 2) {
			RECT r = rects[i];
			r.right = std::min<LONG>(r.right, g_rt->w), r.bottom = std::min<LONG>(r.bottom, g_rt->h);
			for (int y = std::max<LONG>(r.top, 0); y < r.bottom; y++) {
				uint16_t* p = (uint16_t*)g_rt->row(y);
				for (int x = std::max<LONG>(r.left, 0); x < r.right; x++) p[x] = SENTINEL16;
			}
		}
	}
	if (sentinel && (flags & D3DCLEAR_TARGET)) g_frame.viewport_cleared = true;
}

void r_set_gamma(const DDGAMMARAMP* r)
{
	bool identity = true;
	for (int i = 0; i < 256 && identity; i++) identity = r->red[i] == i * 257 && r->green[i] == i * 257 && r->blue[i] == i * 257;
	g_use_gamma = !identity;
	if (!ensure_gl()) return;
	std::vector<uint16_t> px(256 * 4);
	for (int i = 0; i < 256; i++) px[i * 4] = r->red[i], px[i * 4 + 1] = r->green[i], px[i * 4 + 2] = r->blue[i], px[i * 4 + 3] = 65535;
	glTextureSubImage2D(g_gamma_tex, 0, 0, 0, 256, 1, GL_RGBA, GL_UNSIGNED_SHORT, px.data());
}

// ---------------------------------------------------------------- drawing the recorded frame
static const GLenum GL_BLENDS[] = { GL_ONE, GL_ZERO, GL_ONE, GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR, GL_SRC_ALPHA,
	                                GL_ONE_MINUS_SRC_ALPHA, GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA, GL_DST_COLOR,
	                                GL_ONE_MINUS_DST_COLOR, GL_SRC_ALPHA_SATURATE };

void apply_state(const RState& st, int tag)
{
	// depth
	if (st.zenable) {
		glEnable(GL_DEPTH_TEST);
		glDepthFunc(GL_NEVER + std::clamp<int>((int)st.zfunc, 1, 8) - 1);
		glDepthMask(st.zwrite ? GL_TRUE : GL_FALSE);
	} else {
		glDisable(GL_DEPTH_TEST);
		glDepthMask(GL_FALSE);
	}
	// blend
	if (st.blend_on) {
		glEnablei(GL_BLEND, 0);
		GLenum s = GL_ONE, d = GL_ZERO;
		if (st.src == D3DBLEND_BOTHSRCALPHA) s = GL_SRC_ALPHA, d = GL_ONE_MINUS_SRC_ALPHA;
		else if (st.src == D3DBLEND_BOTHINVSRCALPHA) s = GL_ONE_MINUS_SRC_ALPHA, d = GL_SRC_ALPHA;
		else s = st.src < 12 ? GL_BLENDS[st.src] : GL_ONE, d = st.dst < 12 ? GL_BLENDS[st.dst] : GL_ZERO;
		glBlendFuncSeparatei(0, s, d, GL_ZERO, GL_ONE); // destination alpha stays 1, as on a 16-bit target
	} else glDisablei(GL_BLEND, 0);
	// G-buffer (attachments 1..4): surfaces write it (blended ones only where solid: the gate in alpha is 0 or 1),
	// glow adds to the emission, the interface clears the depth (unlit, kept out of TAA / DLSS where it covers the
	// world), everything else (sky, smoke, the game's blob shadows) leaves it alone
	int gmode = 3;
	if (tag == DC_TERRAIN || tag == DC_WATER || tag == DC_OBJECT || tag == DC_SPRITE) gmode = st.blend_on ? 1 : 0;
	else if (tag == DC_GLOW) gmode = 2;
	else if (tag == DC_NONE || tag == DC_UI3D) gmode = 4;
	bool surf = gmode <= 1;
	for (int i : { 1, 2, 4 }) {
		bool on = surf || (i == 4 && gmode == 4);
		glColorMaski(i, on, on, on, on);
		glEnablei(GL_BLEND, i);
		glBlendFunci(i, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	}
	glColorMaski(3, gmode == 2, gmode == 2, gmode == 2, gmode == 4); // emission; its alpha adds up the interface (kept sharp by the depth of field)
	glEnablei(GL_BLEND, 3);
	glBlendFunci(3, GL_ONE, GL_ONE);
	glUniform1i(u_gmode, gmode);
	// cull (screen y is flipped, so D3D's winding is mirrored)
	if (st.cull == D3DCULL_NONE) glDisable(GL_CULL_FACE);
	else {
		glEnable(GL_CULL_FACE);
		glCullFace(st.cull == D3DCULL_CW ? GL_FRONT : GL_BACK);
	}
	int flags = 0;
	if (st.tex) flags |= 1;
	if (st.shade == D3DSHADE_FLAT) flags |= 2;
	if (st.spec) flags |= 4;
	if (st.fog) flags |= 8;
	if (st.atest) flags |= 16;
	if (st.ckey && st.tex && st.tex->has_ck) flags |= 32;
	GLuint tex = r_texture(st.tex);
	if (st.tex && st.tex->tex_alpha) flags |= 64;
	glBindTextureUnit(0, tex);
	bool linear = st.mag != D3DFILTER_NEAREST || hd_force_linear();
	glBindSampler(0, g_samplers[st.address == D3DTADDRESS_CLAMP ? 1 : 0][linear ? 1 : 0]);
	glUniform1i(u_flags, flags);
	glUniform1i(u_mapblend, (int)st.mapblend);
	glUniform1i(u_afunc, (int)st.afunc);
	glUniform1f(u_aref, st.aref / 255.f);
	uint32_t fc = st.fogcolor;
	glUniform4f(u_fogcolor, ((fc >> 16) & 255) / 255.f, ((fc >> 8) & 255) / 255.f, (fc & 255) / 255.f, 1);
	glUniform4f(u_fog, (float)st.fogtable, st.fogstart, st.fogend, st.fogdensity);
	glUniform1i(u_tag, tag);
	glUniform2f(11, std::max(cfg.hd.relief, 0.f), std::max(cfg.hd.relief_models, 0.f));
	float sun[3];
	hd_sun_view(sun);
	glUniform3fv(12, 1, sun);
}

std::string r_game_fs(const std::string& defines) { return "#version 460 core\n" + defines + GAME_FS; }

void r_bind_game()
{
	glUseProgram(g_game_prog);
	glBindVertexArray(g_vao);
}

// draw the recorded 3D into the scene target (all four attachments), cmds [from, to)
void r_draw_cmds(int vw, int vh, size_t from, size_t to)
{
	glUseProgram(g_game_prog);
	glUniform4f(u_screen, (float)vw, (float)vh, 1.f / vw, 1.f / vh);
	glUniform4fv(u_cam, 1, g_hd_cam);
	glUniform2fv(u_jitter, 1, g_hd_jitter);
	glBindVertexArray(g_vao);
	float sx = float(g_scene.w) / vw, sy = float(g_scene.h) / vh;
	for (size_t i = from; i < to; i++) {
		const DrawCmd& c = g_frame.cmds[i];
		if (c.kind == CMD_CLEAR) {
			RECT r = c.rect;
			int x0 = int(r.left * sx), x1 = int(r.right * sx), y0 = int(r.top * sy), y1 = int(r.bottom * sy);
			glEnable(GL_SCISSOR_TEST);
			glScissor(x0, g_scene.h - y1, x1 - x0, y1 - y0);
			if (c.clear_flags & D3DCLEAR_TARGET) {
				float col[4] = { ((c.clear_color >> 16) & 255) / 255.f, ((c.clear_color >> 8) & 255) / 255.f, (c.clear_color & 255) / 255.f, 1 };
				float zero[4] = { 0, 0, 0, 0 };
				for (int k = 0; k < 5; k++) glColorMaski(k, 1, 1, 1, 1);
				glClearBufferfv(GL_COLOR, 0, col);
				for (int k = 1; k < 5; k++) glClearBufferfv(GL_COLOR, k, zero);
			}
			if (c.clear_flags & D3DCLEAR_ZBUFFER) {
				glDepthMask(GL_TRUE);
				glClearBufferfv(GL_DEPTH, 0, &c.clear_z);
			}
			glDisable(GL_SCISSOR_TEST);
			continue;
		}
		int tag = hd_classify(c, g_frame.v.data());
		bool rebind = false;
		bool done = terrain_draw_hook(i, c, tag, rebind) || models_draw_hook(c, tag, rebind) || people_draw_hook(i, c, tag); // the smooth landscape, the new sea, smooth models, sharp people
		if (rebind) r_bind_game();
		if (done) continue;
		apply_state(c.st, tag);
		glDrawArrays(c.kind == CMD_LINES ? GL_LINES : c.kind == CMD_POINTS ? GL_POINTS : GL_TRIANGLES, c.first, c.count);
	}
	terrain_draw_end();
	for (int k = 0; k < 8; k++) glColorMaski(k, 1, 1, 1, 1), glDisablei(GL_BLEND, k);
	glDisable(GL_CULL_FACE);
	glDisable(GL_DEPTH_TEST);
	glDepthMask(GL_TRUE);
}

const std::vector<DrawCmd>& r_cmds() { return g_frame.cmds; }
const std::vector<TLV>& r_verts() { return g_frame.v; }

static void upload_overlay(Surface* s)
{
	int bpp = pf_bpp(s->fmt);
	GLenum fmt = bpp == 1 ? GL_R8UI : GL_R16UI;
	if (!g_overlay_tex || g_overlay_w != s->w || g_overlay_h != s->h || g_overlay_fmt != fmt) {
		if (g_overlay_tex) glDeleteTextures(1, &g_overlay_tex);
		glCreateTextures(GL_TEXTURE_2D, 1, &g_overlay_tex);
		glTextureStorage2D(g_overlay_tex, 1, fmt, s->w, s->h);
		glTextureParameteri(g_overlay_tex, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTextureParameteri(g_overlay_tex, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		g_overlay_w = s->w, g_overlay_h = s->h, g_overlay_fmt = fmt;
	}
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	glPixelStorei(GL_UNPACK_ROW_LENGTH, s->pitch / bpp);
	glTextureSubImage2D(g_overlay_tex, 0, 0, 0, s->w, s->h, GL_RED_INTEGER,
	                    bpp == 1 ? GL_UNSIGNED_BYTE : GL_UNSIGNED_SHORT, s->mem.data());
	glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
	if (bpp == 1) {
		Palette* p = s->pal ? s->pal : (g_dd && g_dd->primary ? g_dd->primary->pal : nullptr);
		uint32_t px[256];
		for (int i = 0; i < 256; i++) px[i] = p ? (0xff000000u | (p->e[i].peBlue << 16) | (p->e[i].peGreen << 8) | p->e[i].peRed) : 0xff000000u | (i * 0x010101u);
		glTextureSubImage2D(g_pal_tex, 0, 0, 0, 256, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
	}
}

void quad(GLuint prog, float x, float y, float w, float h, bool fbo_source)
{
	glUniform4f(glGetUniformLocation(prog, "u_rect"), x, y, w, h);
	glUniform1i(glGetUniformLocation(prog, "u_flipv"), fbo_source ? 1 : 0);
	glBindVertexArray(g_quad_vao);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

// of the 2 GB a 32-bit game has
std::string r_memory_left()
{
	size_t left = 0, most = 0;
	MEMORY_BASIC_INFORMATION mi;
	for (uint8_t* a = nullptr; VirtualQuery(a, &mi, sizeof mi); a = (uint8_t*)mi.BaseAddress + mi.RegionSize)
		if (mi.State == MEM_FREE) left += mi.RegionSize, most = std::max<size_t>(most, mi.RegionSize);
	return "memory left " + std::to_string(left >> 20) + " MB, in one piece " + std::to_string(most >> 20) + " MB";
}

static void dump_png(const char* path, Target& t)
{
	std::vector<uint8_t> px((size_t)t.w * t.h * 4);
	glGetTextureImage(t.tex[0], 0, GL_RGBA, GL_UNSIGNED_BYTE, (GLsizei)px.size(), px.data());
	// GL rows are bottom-up
	std::vector<uint8_t> flip(px.size());
	for (int y = 0; y < t.h; y++) memcpy(&flip[(size_t)y * t.w * 4], &px[(size_t)(t.h - 1 - y) * t.w * 4], (size_t)t.w * 4);
	stbi_write_png(path, t.w, t.h, 4, flip.data(), t.w * 4);
	logf("dumped %s", path);
}

// test mode frame capture (POPHD_CAPTURE=frame): every command with its state and screen bounds, every texture as png
static void capture_frame()
{
	std::string dir = cfg.dir + "pophd_capture\\";
	CreateDirectoryA(dir.c_str(), nullptr);
	FILE* f = nullptr;
	fopen_s(&f, (dir + "cmds.txt").c_str(), "w");
	if (!f) return;
	std::vector<Surface*> seen;
	for (size_t i = 0; i < g_frame.cmds.size(); i++) {
		const DrawCmd& c = g_frame.cmds[i];
		if (c.kind == CMD_CLEAR) {
			fprintf(f, "%4zu CLEAR flags %lx color %08x z %.3f rect %ld,%ld-%ld,%ld\n", i, c.clear_flags, c.clear_color, c.clear_z, c.rect.left, c.rect.top, c.rect.right, c.rect.bottom);
			continue;
		}
		float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f, z0 = 1e9f, z1 = -1e9f, w0 = 1e9f, w1 = -1e9f;
		for (uint32_t k = c.first; k < c.first + c.count; k++) {
			const TLV& v = g_frame.v[k];
			x0 = std::min(x0, v.x), x1 = std::max(x1, v.x), y0 = std::min(y0, v.y), y1 = std::max(y1, v.y);
			z0 = std::min(z0, v.z), z1 = std::max(z1, v.z), w0 = std::min(w0, v.rhw), w1 = std::max(w1, v.rhw);
		}
		const RState& st = c.st;
		const TLV& v0 = g_frame.v[c.first];
		fprintf(f, "%4zu %s n %u  box %.0f,%.0f-%.0f,%.0f z %.4f..%.4f rhw %.4f..%.4f  tex %p", i, c.kind == CMD_TRIS ? "TRI" : c.kind == CMD_LINES ? "LIN" : "PNT", c.count,
		        x0, y0, x1, y1, z0, z1, w0, w1, (void*)st.tex);
		if (st.tex) fprintf(f, " %dx%d f%d ck%d(%lx)", st.tex->w, st.tex->h, (int)st.tex->fmt, (int)st.tex->has_ck, st.tex->ck.dwColorSpaceLowValue);
		fprintf(f, "  blend %u:%u/%u z %u/%u/%u at %u/%u/%u ck %u mb %u shade %u cull %u spec %u fog %u filt %u/%u addr %u  c0 %08x s0 %08x uv %.3f,%.3f\n",
		        st.blend_on, st.src, st.dst, st.zenable, st.zwrite, st.zfunc, st.atest, st.afunc, st.aref, st.ckey, st.mapblend, st.shade, st.cull, st.spec, st.fog,
		        st.mag, st.min, st.address, v0.c, v0.s, v0.u, v0.v);
		if (hd_classify(c, g_frame.v.data()) == DC_SPRITE)
			for (uint32_t q = c.first; q + 6 <= c.first + c.count; q += 6)
				for (int k = 0; k < 6; k++) {
					const TLV& v = g_frame.v[q + k];
					fprintf(f, "%s%.3f,%.3f,%.6f,%.9f,%08x,%.6f,%.6f%s", k ? " " : "     q ", v.x, v.y, v.z, v.rhw, v.c, v.u, v.v, k == 5 ? "\n" : "");
				}
		if (st.tex && std::find(seen.begin(), seen.end(), st.tex) == seen.end()) {
			seen.push_back(st.tex);
			Surface* t = st.tex;
			r_texture(t);
			int tw = t->w * t->gl_scale, th = t->h * t->gl_scale;
			std::vector<uint8_t> px((size_t)tw * th * 4);
			glGetTextureImage(t->gltex, 0, GL_RGBA, GL_UNSIGNED_BYTE, (GLsizei)px.size(), px.data());
			char name[MAX_PATH];
			snprintf(name, sizeof name, "%stex_%p.png", dir.c_str(), (void*)t);
			stbi_write_png(name, tw, th, 4, px.data(), tw * 4);
		}
	}
	fclose(f);
	logf("captured %zu commands, %zu textures to %s (projected points this frame %zu, offset %.2f,%.2f)", g_frame.cmds.size(), seen.size(), dir.c_str(),
	     proj_count(), *(float*)0xa68f64, *(float*)0xa68f60);
}

// where the game's picture was last shown in the window (client pixels), and its size in game pixels
static struct { float x, y, w, h; int vw, vh; } g_disp;

bool r_client_to_game(int cx, int cy, int& gx, int& gy)
{
	if (g_disp.w <= 0 || g_disp.h <= 0) return false;
	gx = (int)floorf((cx + 0.5f - g_disp.x) * g_disp.vw / g_disp.w);
	gy = (int)floorf((cy + 0.5f - g_disp.y) * g_disp.vh / g_disp.h);
	return true;
}

bool r_game_to_client(int gx, int gy, int& cx, int& cy)
{
	if (g_disp.vw <= 0 || g_disp.vh <= 0) return false;
	cx = (int)floorf(g_disp.x + (gx + 0.5f) * g_disp.w / g_disp.vw);
	cy = (int)floorf(g_disp.y + (gy + 0.5f) * g_disp.h / g_disp.vh);
	return true;
}

RECT r_display_rect()
{
	return { (LONG)g_disp.x, (LONG)g_disp.y, (LONG)(g_disp.x + g_disp.w), (LONG)(g_disp.y + g_disp.h) };
}

void r_present(Surface* src)
{
	// OpenGL belongs to the thread that draws. The CD copies' mouse pointer has a thread of its own, which writes it into the
	// primary surface whenever the mouse moves: that shows with the next frame
	static const DWORD thread = GetCurrentThreadId();
	if (GetCurrentThreadId() != thread) return;
	static double prof_end, prof_game, prof_present;
	double prof_t0 = qpc_ms();
	if (prof_end) prof_game += prof_t0 - prof_end;
	g_frameno++;
	game_frame();
	if (!src || !ensure_gl()) {
		g_frame = Frame();
		return;
	}
	RECT cr;
	GetClientRect(g_hwnd, &cr);
	int ww = std::max<int>(cr.right, 1), wh = std::max<int>(cr.bottom, 1);
	if (cfg.test_frames) { // hidden test window: fixed size (POPHD_OUT=WxH, default 1920x1080)
		static int out[2] = { 1920, 1080 };
		static bool out_read = (getenv("POPHD_OUT") && sscanf(getenv("POPHD_OUT"), "%dx%d", &out[0], &out[1]), true);
		ww = out[0], wh = out[1];
	}
	int vw = src->w, vh = src->h;
	// display rectangle: the game's picture, aspect kept
	float dw = (float)ww, dh = (float)wh;
	if (cfg.keep_aspect) {
		float a = float(vw) / vh;
		if (dw / dh > a) dw = dh * a;
		else dh = dw / a;
	}
	float dx = (ww - dw) * 0.5f, dy = (wh - dh) * 0.5f;
	g_disp = { dx, dy, dw, dh, vw, vh };
	bool is16 = pf_bpp(src->fmt) == 2;

	g_final.resize(ww, wh);
	if (g_frame.has3d) {
		g_scene.resize(std::max(1, int(dw * cfg.render_scale)), std::max(1, int(dh * cfg.render_scale)));
		glBindFramebuffer(GL_FRAMEBUFFER, g_scene.fbo);
		glViewport(0, 0, g_scene.w, g_scene.h);
		float black[4] = { 0, 0, 0, 1 }, zero[4] = { 0, 0, 0, 0 }, one = 1;
		glClearBufferfv(GL_COLOR, 0, black);
		for (int i = 1; i < g_scene.n; i++) glClearBufferfv(GL_COLOR, i, zero);
		glDepthMask(GL_TRUE);
		glClearBufferfv(GL_DEPTH, 0, &one);
		hd_prepare(g_frame.cmds, g_frame.v, vw, vh);
		size_t bytes = g_frame.v.size() * sizeof(TLV);
		if (bytes > g_vbo_size) {
			g_vbo_size = bytes * 2;
			glNamedBufferData(g_vbo, g_vbo_size, nullptr, GL_STREAM_DRAW);
		}
		glNamedBufferSubData(g_vbo, 0, bytes, g_frame.v.data());
		hd_render_scene(vw, vh); // draws the commands and lights the result in g_scene.tex[0]
		g_last_scene_valid = true;
	}

	glBindFramebuffer(GL_FRAMEBUFFER, g_final.fbo);
	glViewport(0, 0, ww, wh);
	float black[4] = { 0, 0, 0, 1 };
	glClearBufferfv(GL_COLOR, 0, black);
	glDisable(GL_DEPTH_TEST);
	float rx = dx / ww, ry = dy / wh, rw = dw / ww, rh = dh / wh;
	GLuint scene = hd_output();
	if (is16 && g_last_scene_valid && scene) {
		glUseProgram(g_blit_prog);
		glBindTextureUnit(0, scene);
		glUniform1i(glGetUniformLocation(g_blit_prog, "u_src"), 0);
		glUniform1i(glGetUniformLocation(g_blit_prog, "u_use_gamma"), 0);
		quad(g_blit_prog, rx, ry, rw, rh, true);
	}
	// the game's 2D layer
	upload_overlay(src);
	glUseProgram(g_overlay_prog);
	glBindTextureUnit(0, g_overlay_tex);
	glBindTextureUnit(1, g_pal_tex);
	glUniform1i(glGetUniformLocation(g_overlay_prog, "u_src"), 0);
	glUniform1i(glGetUniformLocation(g_overlay_prog, "u_pal"), 1);
	glUniform1i(glGetUniformLocation(g_overlay_prog, "u_mode"), is16 ? 1 : 0);
	glUniform1i(glGetUniformLocation(g_overlay_prog, "u_sentinel"), is16 && g_last_scene_valid ? 1 : 0);
	glUniform2f(glGetUniformLocation(g_overlay_prog, "u_size"), (float)vw, (float)vh);
	glUniform2f(glGetUniformLocation(g_overlay_prog, "u_scale"), dw / vw, dh / vh);
	glUniform1i(glGetUniformLocation(g_overlay_prog, "u_filter"), cfg.ui_filter);
	glEnablei(GL_BLEND, 0);
	glBlendFuncSeparatei(0, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
	quad(g_overlay_prog, rx, ry, rw, rh, false);
	glDisablei(GL_BLEND, 0);
	menu_frame(ww, wh);

	// to the window (gamma ramp from the game's brightness setting)
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	glViewport(0, 0, ww, wh);
	glUseProgram(g_blit_prog);
	glBindTextureUnit(0, g_final.tex[0]);
	glBindTextureUnit(1, g_gamma_tex);
	glUniform1i(glGetUniformLocation(g_blit_prog, "u_src"), 0);
	glUniform1i(glGetUniformLocation(g_blit_prog, "u_gamma"), 1);
	glUniform1i(glGetUniformLocation(g_blit_prog, "u_use_gamma"), g_use_gamma ? 1 : 0);
	quad(g_blit_prog, 0, 0, 1, 1, true);

	static int vsync = cfg.vsync;
	if (vsync != cfg.vsync && wglSwapIntervalEXT && !cfg.test_frames) wglSwapIntervalEXT(vsync = cfg.vsync);
	if (cfg.test_frames) {
		static auto quiet = SetUnhandledExceptionFilter([](EXCEPTION_POINTERS*) -> LONG { TerminateProcess(GetCurrentProcess(), 3); return 0; }); // no error box in the user's face
		(void)quiet;
		input_frame((int)g_frameno);
		static int menu_at = getenv("POPHD_MENU") ? atoi(getenv("POPHD_MENU")) : -1;
		if (menu_at >= 0 && (int)g_frameno >= menu_at && ((int)g_frameno - menu_at) % 10 == 0) menu_test_open(((int)g_frameno - menu_at) / 10 % 6); // a tab every 10 frames
		// alt-tab away and back (the messages Windows sends), to check the game and the wrapper survive it
		static int alttab_at = getenv("POPHD_ALTTAB") ? atoi(getenv("POPHD_ALTTAB")) : -1;
		if ((int)g_frameno == alttab_at) {
			PostMessageA(g_hwnd, WM_ACTIVATE, WA_INACTIVE, 0);
			PostMessageA(g_hwnd, WM_ACTIVATEAPP, FALSE, 0);
			PostMessageA(g_hwnd, WM_KILLFOCUS, 0, 0);
			PostMessageA(g_hwnd, WM_ACTIVATEAPP, TRUE, 0);
			PostMessageA(g_hwnd, WM_ACTIVATE, WA_ACTIVE, 0);
			PostMessageA(g_hwnd, WM_SETFOCUS, 0, 0);
			logf("test: alt-tab away and back");
		}
		// test: turn / pan the camera from a frame on (POPHD_SPIN=from:yaw step:pivot step), for checking motion vectors
		static int spin[3] = { -1, 0, 0 };
		static bool spin_read = (getenv("POPHD_SPIN") && sscanf(getenv("POPHD_SPIN"), "%d:%d:%d", &spin[0], &spin[1], &spin[2]) >= 2, true);
		uintptr_t cam = game_known() ? *(uintptr_t*)0x74a350 : 0;
		if (spin_read && spin[0] >= 0 && (int)g_frameno >= spin[0] && cam) {
			*(int16_t*)(cam + 0x32) = (int16_t)((*(int16_t*)(cam + 0x32) + spin[1]) & 0x7ff); // yaw, 2048 per turn
			*(uint16_t*)(cam + 0x24) += (uint16_t)spin[2];                                    // pivot x
		}
		// test: set bits in a game byte at a frame (POPHD_POKE=frame:address:bits), e.g. 1000:0x749cf0:1 the options' mode
		// 800x600, 1000:0x895da7:0x80 the 32x32 landscape textures
		static unsigned poke[3] = { ~0u, 0, 0 };
		static bool poke_read = (getenv("POPHD_POKE") && sscanf(getenv("POPHD_POKE"), "%u:%i:%i", &poke[0], &poke[1], &poke[2]) == 3, true);
		if (poke_read && g_frameno == poke[0] && game_known()) *(uint8_t*)(uintptr_t)poke[1] |= (uint8_t)poke[2];
		static int prof_from = getenv("POPHD_PROFILE") ? atoi(getenv("POPHD_PROFILE")) : 0;
		if ((int)g_frameno == prof_from) {
			void prof_reset();
			prof_reset();
		}
		for (auto& k : cfg.keys)
			if ((int)g_frameno == k.first && (k.second & 0xf00) == 0x400) { // 0x400 + signed notches: the mouse wheel
				int notches = (int8_t)(k.second & 0xff);
				SendMessageA(g_hwnd, WM_MOUSEWHEEL, MAKEWPARAM(0, notches * WHEEL_DELTA), 0);
				logf("test: wheel %d", notches);
			} else if ((int)g_frameno == k.first && k.second > 0xff) { // 0x100 + key: with Ctrl held (0x300: and Shift), through the window's procedure now
				BYTE ks[256], held[256];
				GetKeyboardState(ks);
				memcpy(held, ks, sizeof ks);
				held[VK_CONTROL] = held[VK_LCONTROL] = 0x80;
				if (k.second & 0x200) held[VK_SHIFT] = held[VK_LSHIFT] = 0x80;
				SetKeyboardState(held);
				UINT vk = k.second & 0xff, sc = MapVirtualKeyA(vk, MAPVK_VK_TO_VSC);
				SendMessageA(g_hwnd, WM_KEYDOWN, vk, 1 | (sc << 16));
				SendMessageA(g_hwnd, WM_KEYUP, vk, 1 | (sc << 16) | 0xC0000000);
				SetKeyboardState(ks);
				logf("test: key ctrl+%s%02x", k.second & 0x200 ? "shift+" : "", vk);
			} else if ((int)g_frameno == k.first) {
				UINT sc = MapVirtualKeyA(k.second, MAPVK_VK_TO_VSC);
				PostMessageA(g_hwnd, WM_KEYDOWN, k.second, 1 | (sc << 16));
				PostMessageA(g_hwnd, WM_KEYUP, k.second, 1 | (sc << 16) | 0xC0000000);
				logf("test: key %02x", k.second);
			}
		if (g_frameno % 50 == 0)
		{
			logf("frame %u: %zu cmds, %zu verts, 3d %d, %dx%d %s | per frame: game %.1f ms, present %.1f ms, %.1f uploads %.1f ms | %s", g_frameno, g_frame.cmds.size(), g_frame.v.size(), (int)g_frame.has3d, vw, vh, is16 ? "16" : "8",
			     prof_game / 50, prof_present / 50, g_prof_uploads / 50.0, g_prof_upload_ms / 50, r_memory_left().c_str());
			prof_game = prof_present = g_prof_upload_ms = 0, g_prof_uploads = 0;
		}
		static int capture_at = getenv("POPHD_CAPTURE") ? atoi(getenv("POPHD_CAPTURE")) : 0;
		if ((int)g_frameno == capture_at) capture_frame();
		for (int f : cfg.dump_frames)
			if ((int)g_frameno == f) {
				char p[MAX_PATH];
				snprintf(p, sizeof p, "%spophd_frame%05u.png", cfg.dir.c_str(), g_frameno);
				dump_png(p, g_final);
				if (g_frame.has3d && !getenv("POPHD_NOLAYERS")) {
					snprintf(p, sizeof p, "%spophd_scene%05u.png", cfg.dir.c_str(), g_frameno);
					hd_dump(p);
				}
			}
		if ((int)g_frameno >= cfg.test_frames) {
			void prof_dump();
			prof_dump();
			logf("test finished after %u frames", g_frameno);
			ExitProcess(0);
		}
	}
	SwapBuffers(g_hdc);
	proj_frame();
	prof_end = qpc_ms();
	prof_present += prof_end - prof_t0;
	hd_end_frame();
	g_frame.v.clear();
	g_frame.cmds.clear();
	g_frame.has3d = false;
	g_frame.viewport_cleared = false;
}

void r_dump_target(const char* path, Target& t) { dump_png(path, t); }
uint32_t r_frameno() { return g_frameno; }
