// HD pipeline: the recorded frame goes into a G-buffer (the game's image, albedo, view-space normal, emission, view
// depth + surface class), then it is lit in 3D at the window's resolution:
//  - sunlight with a shadow map of the real geometry (landscape, models) and of the people as cards turned to the sun;
//  - ambient occlusion from depth (SAO), point lights from fire and spells (the glow draws), volumetric sunlight in
//    the air, distance haze, bloom, tone mapping and grading;
//  - TAA: the 3D draws are jittered, history is reprojected through the game's camera (rotation, pivot movement and
//    the planet's curvature);
//  - with poprt.exe (rt_bridge.cpp): ray tracing of the frame's own triangles (sun shadows over the whole view, AO,
//    bounced sunlight, reflections on the water) and DLSS (DLAA, optionally the DLSS 5 model) instead of TAA.
// The game's image stays the base (its lighting is its art direction): the sun shapes it, it doesn't replace it.
#include "hd.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <unordered_map>
#include <stb/stb_image_write.h>

// ---------------------------------------------------------------- small math
struct V3 { float x, y, z; };
static V3 operator+(V3 a, V3 b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
static V3 operator-(V3 a, V3 b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
static V3 operator*(V3 a, float s) { return { a.x * s, a.y * s, a.z * s }; }
static float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static V3 cross(V3 a, V3 b) { return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
static V3 norm(V3 a) { float l = sqrtf(dot(a, a)); return l > 0 ? a * (1 / l) : V3{ 0, 1, 0 }; }

// the game's world -> view rotation as it applies it (no world y in view x)
struct M3 { float m[9]; };
static M3 game_rot(const ProjCamera& c) { return { { c.rot[0], 0, c.rot[2], c.rot[3], c.rot[4], c.rot[5], c.rot[6], c.rot[7], c.rot[8] } }; }
static V3 mul(const M3& r, V3 v) { return { r.m[0] * v.x + r.m[1] * v.y + r.m[2] * v.z, r.m[3] * v.x + r.m[4] * v.y + r.m[5] * v.z, r.m[6] * v.x + r.m[7] * v.y + r.m[8] * v.z }; }
static M3 inverse(const M3& a)
{
	const float* m = a.m;
	float c0 = m[4] * m[8] - m[5] * m[7], c1 = m[5] * m[6] - m[3] * m[8], c2 = m[3] * m[7] - m[4] * m[6];
	float det = m[0] * c0 + m[1] * c1 + m[2] * c2;
	float id = fabsf(det) > 1e-12f ? 1 / det : 0;
	return { { c0 * id, (m[2] * m[7] - m[1] * m[8]) * id, (m[1] * m[5] - m[2] * m[4]) * id,
	           c1 * id, (m[0] * m[8] - m[2] * m[6]) * id, (m[2] * m[3] - m[0] * m[5]) * id,
	           c2 * id, (m[1] * m[6] - m[0] * m[7]) * id, (m[0] * m[4] - m[1] * m[3]) * id } };
}

// ---------------------------------------------------------------- shaders
static const char* FS_VS = R"(#version 460 core
out vec2 v_uv;
void main()
{
	vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
	v_uv = p;
	gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";

// shared by the full-screen passes: view space from a screen point and its depth, and back
static const char* COMMON = R"(#version 460 core
in vec2 v_uv;
uniform vec4 u_proj; // cx, cy, fx, fy (game px)
uniform vec4 u_game; // game w, h, target w, h
vec3 viewPos(vec2 uv, float z)
{
	vec2 g = vec2(uv.x * u_game.x, (1.0 - uv.y) * u_game.y) - 0.5;
	return vec3((g.x - u_proj.x) * z / u_proj.z, (u_proj.y - g.y) * z / u_proj.w, z);
}
vec2 toUV(vec3 p)
{
	vec2 g = vec2(u_proj.x + u_proj.z * p.x / p.z, u_proj.y - u_proj.w * p.y / p.z);
	return vec2((g.x + 0.5) / u_game.x, 1.0 - (g.y + 0.5) / u_game.y);
}
float ign(vec2 px) { return fract(52.9829189 * fract(dot(px, vec2(0.06711056, 0.00583715)))); }
float luma(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }
)";

// sun shadow map: landscape and models straight from the frame's vertices, people as cards built in view space
static const char* SHADOW_VS = R"(#version 460 core
layout(location = 0) in vec4 a_pos;
layout(location = 3) in vec2 a_uv;
uniform vec4 u_cam;
uniform mat4 u_lmat;
out vec2 v_uv;
void main()
{
	vec3 e;
	if (a_pos.w < 0.0) e = a_pos.xyz; // card vertex, already in view space
	else {
		float w = 1.0 / a_pos.w;
		e = vec3((a_pos.x - u_cam.x) * w / u_cam.z, (u_cam.y - a_pos.y) * w / u_cam.w, w);
	}
	gl_Position = u_lmat * vec4(e, 1.0);
	v_uv = a_uv;
}
)";
static const char* SHADOW_FS = R"(#version 460 core
in vec2 v_uv;
uniform sampler2D u_tex;
uniform int u_alpha;
void main()
{
	if (u_alpha != 0 && texture(u_tex, v_uv).a < 0.5) discard;
}
)";

// scalable ambient obscurance (McGuire et al.) on the view depth, half resolution
static const char* AO_FS = R"(
uniform sampler2D u_depth;
uniform sampler2D u_normal;
uniform vec4 u_ao; // radius (game units), strength, frame noise
out vec4 o;
void main()
{
	float z = texture(u_depth, v_uv).r;
	if (z <= 0.0) { o = vec4(1.0); return; }
	vec3 p = viewPos(v_uv, z);
	vec3 n = texture(u_normal, v_uv).xyz;
	float r = u_ao.x;
	float r_uv = r * u_proj.z / z / u_game.x; // the radius on screen
	if (r_uv < 0.0015) { o = vec4(1.0); return; }
	float aspect = u_game.x / u_game.y * u_proj.w / u_proj.z;
	float a0 = ign(gl_FragCoord.xy + u_ao.z * 5.588238) * 6.2831853;
	float sum = 0.0;
	const int N = 12;
	for (int i = 0; i < N; i++) {
		float t = (float(i) + 0.5) / float(N);
		float a = a0 + float(i) * 2.3999632; // golden angle spiral
		vec2 uv = v_uv + vec2(cos(a), sin(a) * aspect) * r_uv * t;
		float zs = texture(u_depth, uv).r;
		if (zs <= 0.0) continue;
		vec3 v = (viewPos(uv, zs) - p) / r; // in units of the radius
		float vv = dot(v, v);
		float vn = dot(v, n);
		float f = max(1.0 - vv, 0.0);
		sum += f * f * f * max((vn - 0.03) / (vv + 0.05), 0.0);
	}
	float ao = max(0.0, 1.0 - sum * 2.5 / float(N) * u_ao.y);
	o = vec4(ao);
}
)";

// depth-aware blur, one direction per pass
static const char* BLUR_FS = R"(
uniform sampler2D u_src;
uniform sampler2D u_depth;
uniform vec2 u_dir; // texel step
out vec4 o;
void main()
{
	float z = texture(u_depth, v_uv).r;
	vec4 sum = vec4(0.0);
	float wsum = 0.0;
	for (int i = -4; i <= 4; i++) {
		vec2 uv = v_uv + u_dir * float(i);
		float zs = texture(u_depth, uv).r;
		float w = exp(-float(i * i) / 8.0) * exp(-abs(zs - z) / max(z * 0.02, 1.0));
		sum += texture(u_src, uv) * w;
		wsum += w;
	}
	o = sum / max(wsum, 1e-5);
}
)";

// lighting: the game's image shaped by the sun (shadows, relief), ambient occlusion, point lights, haze
static const char* LIGHT_FS = R"(
uniform sampler2D u_color;
uniform sampler2D u_albedo;
uniform sampler2D u_normal;
uniform sampler2D u_depth;
uniform sampler2D u_aotex;
uniform sampler2DShadow u_shadow;
uniform mat4 u_lmat;
uniform vec4 u_sun;     // xyz view direction toward the sun, w strength
uniform vec4 u_shadowp; // x strength, y softness (shadow texels), z fade start (view depth), w fade end
uniform vec4 u_light;   // x ao strength, y point light strength, z frame noise, w debug view
uniform vec4 u_haze;    // x strength, y start depth, z depth scale
uniform vec3 u_hazecol;
uniform int u_nlights;
uniform vec4 u_lpos[32]; // view xyz, radius
uniform vec4 u_lcol[32]; // rgb
uniform float u_smap;    // 1: the shadow map is there
uniform sampler2D u_rtsun, u_rtgi, u_rtrefl; // traced (upright rows): sun visibility; bounce + AO; reflection + hit
uniform vec4 u_rt;       // x traced sun shadows, y traced AO, z bounce strength, w reflection strength
uniform vec4 u_water;    // x the new sea (terrain.cpp) is drawn, y sun glints, z light through the crests
uniform vec3 u_up;       // world up, view space
uniform vec3 u_skyh, u_skyz; // the level's sky: horizon, zenith
uniform vec3 u_tint;     // the level's sea colour
out vec4 o;
const vec2 POISSON[12] = vec2[](vec2(-0.326, -0.406), vec2(-0.840, -0.074), vec2(-0.696, 0.457), vec2(-0.203, 0.621),
	vec2(0.962, -0.195), vec2(0.473, -0.480), vec2(0.519, 0.767), vec2(0.185, -0.893), vec2(0.507, 0.064),
	vec2(0.896, 0.412), vec2(-0.322, -0.933), vec2(-0.792, -0.598));
float sunShadow(vec3 p, vec3 n, float tag, float z)
{
	if (u_smap < 0.5) return 1.0;
	// normal offset against acne; people (cards facing the camera) step toward the sun past their own card
	float texel = 1.0 / float(textureSize(u_shadow, 0).x);
	vec3 q = p + n * (z * 0.004) + (tag > 2.5 && tag < 3.5 ? u_sun.xyz * 40.0 : vec3(0.0));
	vec4 lc = u_lmat * vec4(q, 1.0);
	vec3 s = vec3(lc.xy * 0.5 + 0.5, lc.z);
	if (any(lessThan(s.xy, vec2(0.0))) || any(greaterThan(s.xy, vec2(1.0))) || s.z > 1.0) return 1.0;
	float a = ign(gl_FragCoord.xy + u_light.z * 7.0) * 6.2831853;
	mat2 rot = mat2(cos(a), sin(a), -sin(a), cos(a));
	float lit = 0.0;
	for (int i = 0; i < 12; i++)
		lit += texture(u_shadow, vec3(s.xy + rot * POISSON[i] * u_shadowp.y * texel, s.z - texel * 0.5));
	lit /= 12.0;
	return mix(lit, 1.0, smoothstep(u_shadowp.z, u_shadowp.w, z));
}
void main()
{
	vec4 base = texture(u_color, v_uv);
	vec2 dz = texture(u_depth, v_uv).rg;
	float z = dz.r;
	if (z <= 0.0) { o = u_light.w > 0.5 ? vec4(0.0, 0.0, 0.0, 1.0) : base; return; } // sky, interface
	vec3 p = viewPos(v_uv, z);
	vec3 n = normalize(texture(u_normal, v_uv).xyz);
	vec3 alb = texture(u_albedo, v_uv).rgb;
	vec2 ruv = vec2(v_uv.x, 1.0 - v_uv.y);
	vec4 gi = u_rt.y > 0.5 || u_rt.z > 0.0 ? texture(u_rtgi, ruv) : vec4(0.0, 0.0, 0.0, 1.0);
	float ao = mix(1.0, min(texture(u_aotex, v_uv).r, u_rt.y > 0.5 ? gi.a : 1.0), u_light.x);
	vec3 c;
	float lit, ndl;
	vec3 add = vec3(0.0);
	vec4 rf = vec4(0.0);
	if (u_water.x > 0.5 && abs(dz.g - 4.0) < 0.5) {
		// the sea (its colour is the light that came up through it: the bed, absorbed, and the water's own)
		lit = sunShadow(p, n, dz.g, z);
		if (u_rt.x > 0.5) lit = min(lit, texture(u_rtsun, ruv).r);
		lit = mix(1.0, lit, u_shadowp.x);
		vec3 V = -normalize(p), N = n, L = u_sun.xyz;
		float ndv = dot(N, V);
		if (ndv < 0.03) N = normalize(N + V * (0.03 - ndv)), ndv = 0.03;
		ndl = dot(N, L);
		// reflection: the sky by the reflected direction, or what the rays hit
		vec3 R = reflect(-V, N);
		float el = dot(R, u_up);
		vec3 refl = el > 0.0 ? mix(u_skyh, u_skyz, sqrt(clamp(el, 0.0, 1.0))) : u_skyh * 0.75;
		if (u_rt.w > 0.0) {
			rf = texture(u_rtrefl, ruv);
			refl = mix(refl, rf.rgb, clamp(rf.a * 1.2, 0.0, 1.0) * clamp(u_rt.w * 1.5, 0.0, 1.0));
		}
		float F = 0.02 + 0.98 * pow(1.0 - ndv, 5.0);
		// the sun's glints (GGX, glassy)
		vec3 H = normalize(V + L);
		float ndh = max(dot(N, H), 0.0), a2 = 0.0049 + 0.5 * alb.b * alb.b; // + 2 x the unresolved slope variance
		float dd = ndh * ndh * (a2 - 1.0) + 1.0;
		float Fh = 0.02 + 0.98 * pow(1.0 - max(dot(H, V), 0.0), 5.0);
		float spec = a2 / (3.14159 * dd * dd) * Fh / (4.0 * max(ndv, 0.1)) * step(0.0, ndl);
		vec3 sunc = vec3(1.0, 0.93, 0.80) * u_sun.w;
		float high = max(dot(u_up, L), 0.0);
		vec3 body = base.rgb * mix(0.55, 1.0, lit) * (0.8 + 0.3 * u_sun.w * high);
		// light through the crests, most when looking toward the sun
		float sss = alb.g * (0.3 + 2.0 * pow(max(dot(-V, L), 0.0), 4.0)) * lit * u_sun.w * u_water.z;
		vec3 hue = u_tint / max(max(u_tint.r, max(u_tint.g, u_tint.b)), 1e-3); // the level's sea colour
		body += hue * sss * 0.25;
		c = mix(body, refl, F) + sunc * spec * lit * u_water.y;
		// foam: white, lit like a rough surface
		vec3 fc = vec3(0.92, 0.95, 0.97) * (0.5 + 0.5 * lit * clamp(ndl * 0.6 + 0.4, 0.0, 1.0)) * (0.75 + 0.3 * u_sun.w);
		c = mix(c, fc, clamp(alb.r, 0.0, 1.0));
	} else {

	// sun: shadows only where it would shine; relief: a little brighter facing it, darker turned away
	ndl = dot(n, u_sun.xyz);
	lit = sunShadow(p, n, dz.g, z);
	if (u_rt.x > 0.5) lit = min(lit, texture(u_rtsun, ruv).r); // the map: crisp near; the rays: all the way out
	float shade = 1.0 - u_shadowp.x * (1.0 - lit) * smoothstep(-0.05, 0.25, ndl);
	shade *= 1.0 + 0.18 * (clamp(ndl, -1.0, 1.0) - 0.45);
	// relief (as d2-hd's): bumps turned toward the sun brighter, away darker, flat ground unchanged; a third of it in
	// the shade, where the sky still lights them
	float rb = texture(u_depth, v_uv).b, gloss = floor((rb + 2.0) / 4.0); // relief + 4 x gloss (render.cpp)
	rb -= 4.0 * gloss, gloss /= 63.0;
	shade *= clamp(1.0 + 3.0 * rb * mix(0.35, 1.0, lit), 0.25, 2.5);
	// up to 1 the sun shapes the game's own lighting; past it, it shines harder on what it reaches, by how squarely
	float s1 = min(u_sun.w, 1.0), s2 = max(u_sun.w - 1.0, 0.0) * 0.5; // at 3: twice as bright in full sun
	float direct = lit * smoothstep(0.0, 0.3, ndl) * (0.35 + 0.65 * clamp(ndl, 0.0, 1.0));
	c = base.rgb * mix(1.0, shade, s1) * (1.0 + s2 * direct * vec3(1.0, 0.95, 0.86)) * ao;
	// glossy ground (wet sand, snow): the sun's highlight (GGX, rougher as it dries)
	if (gloss > 0.0) {
		vec3 V = -normalize(p), H = normalize(V + u_sun.xyz);
		float ndh = max(dot(n, H), 0.0), a2 = mix(0.09, 0.0025, gloss), dd = ndh * ndh * (a2 - 1.0) + 1.0;
		float F = 0.02 + 0.98 * pow(1.0 - max(dot(H, V), 0.0), 5.0);
		float spec = min(a2 / (3.14159 * dd * dd) * F / (4.0 * max(dot(n, V), 0.1)), 40.0) * step(0.0, ndl);
		c += vec3(1.0, 0.93, 0.80) * u_sun.w * spec * lit * gloss;
	}

	// point lights (wrapped so people, cards facing the camera, catch them too)
	for (int i = 0; i < u_nlights; i++) {
		vec3 l = u_lpos[i].xyz - p;
		float d = length(l);
		float r = u_lpos[i].w;
		if (d >= r) continue;
		float x = d / r;
		float att = (1.0 - x * x) * (1.0 - x * x) / (1.0 + 16.0 * x * x);
		float wrap = clamp(dot(n, l / max(d, 1e-3)) * 0.7 + 0.3, 0.0, 1.0);
		add += u_lcol[i].rgb * att * wrap;
	}
	c += alb * add * u_light.y * ao;
	c += alb * gi.rgb * u_rt.z; // sunlight bounced off what's around

	// reflections on the game's own sea: the sky by Fresnel (strong toward the horizon), what's on the shore a little more
	if (u_rt.w > 0.0 && abs(dz.g - 4.0) < 0.5) {
		rf = texture(u_rtrefl, ruv);
		float fres = 0.04 + 0.96 * pow(1.0 - clamp(dot(n, -normalize(p)), 0.0, 1.0), 5.0);
		c = mix(c, rf.rgb, clamp(u_rt.w * mix(fres, 0.25 + 0.75 * fres, rf.a), 0.0, 1.0));
	}
	}

	// distance haze toward the air colour
	float h = 1.0 - exp(-max(z - u_haze.y, 0.0) * u_haze.z);
	c = mix(c, u_hazecol, clamp(h * u_haze.x, 0.0, 0.85));

	int dbg = int(u_light.w + 0.5);
	if (dbg == 1) c = n * 0.5 + 0.5;
	else if (dbg == 2) c = vec3(fract(z / 1000.0), z / 20000.0, dz.g / 9.0);
	else if (dbg == 3) c = vec3(ao);
	else if (dbg == 4) c = vec3(lit) * (ndl > 0.0 ? 1.0 : 0.5);
	else if (dbg == 5) c = add * u_light.y + vec3(0.05);
	else if (dbg == 6) c = vec3(texture(u_rtsun, ruv).r);
	else if (dbg == 7) c = vec3(gi.a);
	else if (dbg == 8) c = gi.rgb * 3.0;
	else if (dbg == 9) c = rf.rgb;
	o = vec4(c, 1.0);
}
)";

// volumetric sunlight: march the view ray through the shadow map (half resolution, noise averaged by TAA)
static const char* SHAFT_FS = R"(
uniform sampler2D u_depth;
uniform sampler2DShadow u_shadow;
uniform mat4 u_lmat;
uniform vec4 u_sun;   // view direction toward the sun, w strength
uniform vec4 u_march; // x max distance, y frame noise, z near start
out vec4 o;
void main()
{
	float z = texture(u_depth, v_uv).r;
	vec3 dir = normalize(viewPos(v_uv, 1.0));
	float tmax = z > 0.0 ? length(viewPos(v_uv, z)) : u_march.x;
	tmax = min(tmax, u_march.x);
	float t0 = u_march.z;
	const int N = 16;
	float j = ign(gl_FragCoord.xy + u_march.y * 3.1);
	float lit = 0.0;
	for (int i = 0; i < N; i++) {
		float t = mix(t0, tmax, (float(i) + j) / float(N));
		vec4 lc = u_lmat * vec4(dir * t, 1.0);
		vec3 s = vec3(lc.xy * 0.5 + 0.5, lc.z);
		float v = (any(lessThan(s.xy, vec2(0.0))) || any(greaterThan(s.xy, vec2(1.0))) || s.z > 1.0) ? 1.0 : texture(u_shadow, s);
		lit += v;
	}
	lit /= float(N);
	// forward scattering: brighter looking toward the sun
	float mu = dot(dir, u_sun.xyz);
	float phase = 0.35 + 0.65 * pow(max(mu, 0.0), 6.0);
	float amount = clamp((tmax - t0) / u_march.x, 0.0, 1.0);
	o = vec4(vec3(lit * phase * amount), amount);
}
)";

// bloom: bright pass + 13-tap downsample, tent upsample (Jimenez, CoD AW)
static const char* DOWN_FS = R"(
uniform sampler2D u_src;
uniform vec2 u_texel; // source texel
uniform int u_first;  // 1: bright pass from the lit image + glow
uniform sampler2D u_emit;
uniform float u_threshold;
out vec4 o;
vec3 tap(vec2 uv)
{
	vec3 c = texture(u_src, uv).rgb;
	if (u_first != 0) c = max(c - u_threshold, 0.0) + texture(u_emit, uv).rgb * 0.6;
	return c;
}
void main()
{
	vec2 t = u_texel;
	vec3 a = tap(v_uv + t * vec2(-2, 2)), b = tap(v_uv + t * vec2(0, 2)), c = tap(v_uv + t * vec2(2, 2));
	vec3 d = tap(v_uv + t * vec2(-2, 0)), e = tap(v_uv), f = tap(v_uv + t * vec2(2, 0));
	vec3 g = tap(v_uv + t * vec2(-2, -2)), h = tap(v_uv + t * vec2(0, -2)), i = tap(v_uv + t * vec2(2, -2));
	vec3 j = tap(v_uv + t * vec2(-1, 1)), k = tap(v_uv + t * vec2(1, 1)), l = tap(v_uv + t * vec2(-1, -1)), m = tap(v_uv + t * vec2(1, -1));
	vec3 r = e * 0.125 + (a + c + g + i) * 0.03125 + (b + d + f + h) * 0.0625 + (j + k + l + m) * 0.125;
	o = vec4(r, 1.0);
}
)";
static const char* UP_FS = R"(
uniform sampler2D u_src;  // the smaller level
uniform vec2 u_texel;
out vec4 o;
void main()
{
	vec2 t = u_texel;
	vec3 r = texture(u_src, v_uv).rgb * 4.0;
	r += (texture(u_src, v_uv + vec2(t.x, 0)).rgb + texture(u_src, v_uv - vec2(t.x, 0)).rgb + texture(u_src, v_uv + vec2(0, t.y)).rgb + texture(u_src, v_uv - vec2(0, t.y)).rgb) * 2.0;
	r += texture(u_src, v_uv + t).rgb + texture(u_src, v_uv - t).rgb + texture(u_src, v_uv + vec2(t.x, -t.y)).rgb + texture(u_src, v_uv + vec2(-t.x, t.y)).rgb;
	o = vec4(r / 16.0, 1.0);
}
)";

// tone mapping and grading -> display image (before the anti-aliasing)
static const char* TONE_FS = R"(
uniform sampler2D u_src;
uniform sampler2D u_bloom;
uniform sampler2D u_shafts;
uniform vec4 u_tone;    // exposure, contrast, saturation, bloom
uniform vec4 u_shaftp;  // rgb sun colour * strength
uniform float u_raw;    // 1: debug view, no grading
out vec4 o;
vec3 shoulder(vec3 c)
{
	// identity below the knee, smooth roll-off above (the game's image is display-referred: keep it)
	const float k = 0.75;
	vec3 x = max(c - k, 0.0);
	return min(c, vec3(k)) + (1.0 - k) * (1.0 - exp(-x / (1.0 - k)));
}
void main()
{
	vec3 c = texture(u_src, v_uv).rgb;
	if (u_raw > 0.5) { o = vec4(c, 1.0); return; }
	c += texture(u_bloom, v_uv).rgb * u_tone.w;
	vec4 sh = texture(u_shafts, v_uv);
	c += u_shaftp.rgb * sh.rgb;
	c *= u_tone.x;
	c = shoulder(c);
	float l = luma(c);
	c = mix(vec3(l), c, u_tone.z);
	c = clamp((c - 0.5) * u_tone.y + 0.5, 0.0, 1.0);
	o = vec4(c, 1.0);
}
)";

// where a point was last frame, through the game's camera (TAA, motion vectors for DLSS and the ray tracer)
static const char* REPROJ = R"(
uniform vec2 u_jit;      // this frame's jitter (uv)
uniform vec4 u_cur;      // near, curve, history valid, blend
uniform vec4 u_prev;     // previous frame: near, curve
uniform vec4 u_pproj;    // previous frame: cx, cy, fx, fy
uniform mat3 u_toRel;    // view -> camera-relative world (this frame)
uniform mat3 u_prevRot;  // camera-relative world -> view (previous frame)
uniform vec3 u_shift;    // camera-relative world: how far the pivot moved since last frame
float curveDrop(vec3 r, float k) { return (4.0 * r.z * r.z + 4.0 * r.x * r.x) * k / 4294967296.0; }
vec2 prevUV(vec2 uv, float z)
{
	vec3 e;
	if (z > 0.0) {
		vec3 p = viewPos(uv, z);
		vec3 r = vec3(p.x, p.y, p.z - u_cur.x);
		r.y += curveDrop(r, u_cur.y);
		vec3 w = u_toRel * r + u_shift; // relative to the pivot: (point - pivot) / 2, so last frame's is this one's + the move
		vec3 q = u_prevRot * w;
		q.y -= curveDrop(q, u_prev.y);
		e = vec3(q.x, q.y, q.z + u_prev.x);
	} else {
		// no depth (sky): directions only
		vec3 d = u_toRel * normalize(viewPos(uv, 1.0));
		e = u_prevRot * d;
	}
	if (e.z <= 1e-3) return vec2(-1.0);
	vec2 g = vec2(u_pproj.x + u_pproj.z * e.x / e.z, u_pproj.y - u_pproj.w * e.y / e.z);
	return vec2((g.x + 0.5) / u_game.x, 1.0 - (g.y + 0.5) / u_game.y);
}
)";

// temporal anti-aliasing: reproject through the game's camera, clip history to the neighbourhood (YCoCg)
static const char* TAA_FS = R"(
uniform sampler2D u_src;
uniform sampler2D u_hist;
uniform sampler2D u_depth;
out vec4 o;
vec3 ycocg(vec3 c) { return vec3(0.25 * c.r + 0.5 * c.g + 0.25 * c.b, 0.5 * c.r - 0.5 * c.b, -0.25 * c.r + 0.5 * c.g - 0.25 * c.b); }
vec3 rgb(vec3 y) { return vec3(y.x + y.y - y.z, y.x + y.z, y.x - y.y - y.z); }
void main()
{
	vec2 texel = 1.0 / u_game.zw;
	vec3 c = texture(u_src, v_uv).rgb;
	vec2 dz0 = texture(u_depth, v_uv).rg;
	if (u_cur.z < 0.5 || (dz0.r <= 0.0 && abs(dz0.g - 6.0) > 0.5)) { o = vec4(c, 1.0); return; } // interface: as is
	// nearest depth of the 3x3 (edges keep the foreground's motion)
	float z = texture(u_depth, v_uv).r;
	vec3 m1 = vec3(0.0), m2 = vec3(0.0);
	for (int y = -1; y <= 1; y++)
		for (int x = -1; x <= 1; x++) {
			vec2 uv = v_uv + vec2(x, y) * texel;
			vec3 s = ycocg(texture(u_src, uv).rgb);
			m1 += s, m2 += s * s;
			float zs = texture(u_depth, uv).r;
			if (zs > 0.0 && (z <= 0.0 || zs < z)) z = zs;
		}
	vec2 puv = prevUV(v_uv - u_jit, z);
	if (any(lessThan(puv, vec2(0.0))) || any(greaterThan(puv, vec2(1.0)))) { o = vec4(c, 1.0); return; }
	vec3 h = ycocg(texture(u_hist, puv).rgb);
	vec3 mu = m1 / 9.0, sigma = sqrt(max(m2 / 9.0 - mu * mu, 0.0));
	vec3 hi = mu + sigma * 1.25;
	// clip toward the centre of the box (less flicker than clamping)
	vec3 d = h - mu;
	vec3 ext = max(hi - mu, vec3(1e-4));
	float k = max(max(abs(d.x) / ext.x, abs(d.y) / ext.y), abs(d.z) / ext.z);
	if (k > 1.0) h = mu + d / k;
	vec3 r = rgb(mix(h, ycocg(c), u_cur.w));
	o = vec4(max(r, 0.0), 1.0);
}
)";

// for poprt (upright rows, as D3D has them): depth 0..1 and motion vectors (render px to last frame, y down)
static const char* GUIDE_FS = R"(
uniform sampler2D u_depth;
layout(location = 0) out vec4 o_depth;
layout(location = 1) out vec4 o_motion;
void main()
{
	vec2 uv = vec2(v_uv.x, 1.0 - v_uv.y);
	ivec2 sz = textureSize(u_depth, 0);
	vec2 dz = texelFetch(u_depth, min(ivec2(uv * vec2(sz)), sz - 1), 0).rg;
	float z = dz.r;
	o_depth = vec4(z > 0.0 ? 1.0 - 32.0 / max(z, 32.0) : 1.0);
	vec2 mv = vec2(0.0);
	if (u_cur.z > 0.5 && (z > 0.0 || abs(dz.g - 6.0) < 0.5)) { // the world and the sky; the interface stays put
		vec2 c = uv - u_jit;
		vec2 p = prevUV(c, z);
		if (p.x >= 0.0) mv = (p - c) * u_game.zw * vec2(1.0, -1.0);
	}
	o_motion = vec4(mv, 0.0, 0.0);
}
)";
// for the ray tracer, at its resolution (upright, nearest: depths never mixed across edges): view normal + depth, albedo + class
static const char* FXG_FS = R"(
uniform sampler2D u_normal;
uniform sampler2D u_albedo;
uniform sampler2D u_depth;
layout(location = 0) out vec4 o_geom;
layout(location = 1) out vec4 o_alb;
void main()
{
	ivec2 sz = textureSize(u_depth, 0);
	ivec2 p = min(ivec2(vec2(v_uv.x, 1.0 - v_uv.y) * vec2(sz)), sz - 1);
	vec2 dz = texelFetch(u_depth, p, 0).rg;
	vec3 n = texelFetch(u_normal, p, 0).xyz;
	o_geom = vec4(dot(n, n) > 1e-8 ? normalize(n) : vec3(0.0, 0.0, -1.0), dz.r);
	o_alb = vec4(texelFetch(u_albedo, p, 0).rgb, dz.g / 9.0);
}
)";

// contrast-adaptive sharpening (after TAA / DLSS); after DLSS it also puts the interface back as it was
static const char* SHARP_FS = R"(
uniform sampler2D u_src;
uniform sampler2D u_orig;
uniform sampler2D u_depth;
uniform float u_amount;
uniform float u_restore;
out vec4 o;
void main()
{
	vec2 t = 1.0 / u_game.zw;
	if (u_restore > 0.5) {
		vec2 dz = texture(u_depth, v_uv).rg;
		if (dz.r <= 0.0 && abs(dz.g - 6.0) > 0.5) { o = vec4(texture(u_orig, v_uv).rgb, 1.0); return; }
	}
	vec3 c = texture(u_src, v_uv).rgb;
	vec3 n = texture(u_src, v_uv + vec2(0, t.y)).rgb, s = texture(u_src, v_uv - vec2(0, t.y)).rgb;
	vec3 e = texture(u_src, v_uv + vec2(t.x, 0)).rgb, w = texture(u_src, v_uv - vec2(t.x, 0)).rgb;
	vec3 mn = min(c, min(min(n, s), min(e, w))), mx = max(c, max(max(n, s), max(e, w)));
	vec3 amp = sqrt(clamp(min(mn, 1.0 - mx) / max(mx, 1e-4), 0.0, 1.0));
	vec3 wgt = -amp * mix(0.125, 0.2, u_amount);
	vec3 r = (c + (n + s + e + w) * wgt) / (1.0 + 4.0 * wgt);
	o = vec4(mix(c, clamp(r, 0.0, 1.0), clamp(u_amount * 2.0, 0.0, 1.0)), 1.0);
}
)";

// Depth of field: a thin lens, its blur circle B |1 - focus / z| (B: the blur far away). It focuses by itself on the
// middle of the screen, as a camera does: the median depth of a 5 x 5 grid there (the sky and the interface don't
// count), eased over time.
static const char* FOCUS_FS = R"(
uniform sampler2D u_depth;
uniform sampler2D u_emit; // a: the interface's cover
uniform sampler2D u_prev; // last frame's focus (1 x 1)
uniform vec2 u_ease;      // how far toward the new focus this frame, 1: the last one is there
out vec4 o;
void main()
{
	ivec2 sz = textureSize(u_depth, 0);
	float d[25];
	int n = 0;
	for (int y = 0; y < 5; y++)
		for (int x = 0; x < 5; x++) {
			ivec2 p = ivec2((vec2(0.38) + vec2(x, y) * 0.06) * vec2(sz));
			float z = texelFetch(u_depth, p, 0).r;
			if (z > 0.0 && texelFetch(u_emit, p, 0).a < 0.5) d[n++] = z;
		}
	for (int i = 1; i < n; i++) {
		float v = d[i];
		int j = i - 1;
		for (; j >= 0 && d[j] > v; j--) d[j + 1] = d[j];
		d[j + 1] = v;
	}
	float prev = texelFetch(u_prev, ivec2(0), 0).r, f = prev;
	if (n > 0) f = u_ease.y > 0.5 ? exp(mix(log(prev), log(d[n / 2]), u_ease.x)) : d[n / 2];
	else if (u_ease.y < 0.5) f = 1e6;
	o = vec4(f);
}
)";
// The blur at half resolution, in one pass (D. Gustafsson's "bokeh depth of field in a single pass"): a golden-angle
// spiral out to the largest blur; a point adds in where its own blur circle reaches the centre, one behind the centre
// no wider than twice the centre's (a sharp front keeps its edge, a blurred front spreads over what's behind it).
// Alpha: how much of the blurred picture to take (the point's own blur, or a nearer one's over it).
static const char* DOF_FS = R"(
uniform sampler2D u_src;
uniform sampler2D u_depth;
uniform sampler2D u_emit;
uniform sampler2D u_focus;
uniform vec4 u_dof; // blur far away (this target's px), the largest, the spiral's step
out vec4 o;
ivec2 full(vec2 uv) { ivec2 s = textureSize(u_depth, 0); return clamp(ivec2(uv * vec2(s)), ivec2(0), s - 1); }
float zAt(vec2 uv) { float z = texelFetch(u_depth, full(uv), 0).r; return z > 0.0 ? z : 1e7; } // the sky: far away
float coc(float z, float zf) { return min(u_dof.x * abs(1.0 - zf / z), u_dof.y); }
void main()
{
	float zf = texelFetch(u_focus, ivec2(0), 0).r;
	vec2 px = 1.0 / u_game.zw;
	float zc = zAt(v_uv), rc = coc(zc, zf);
	vec3 sum = texture(u_src, v_uv).rgb;
	float tot = 1.0, near = 0.0, r = u_dof.z;
	for (float a = 0.0; r < u_dof.y; a += 2.39996323) {
		vec2 uv = v_uv + vec2(cos(a), sin(a)) * px * r;
		float z = zAt(uv), rs = coc(z, zf);
		if (z > zc) rs = min(rs, rc * 2.0);
		float m = smoothstep(r - 0.5, r + 0.5, rs) * (1.0 - min(texelFetch(u_emit, full(uv), 0).a, 1.0)); // not the interface
		sum += mix(sum / tot, texture(u_src, uv).rgb, m);
		tot += 1.0;
		if (z < zc) near = max(near, rs * m);
		r += u_dof.z / r;
	}
	o = vec4(sum / tot, smoothstep(0.25, 1.0, max(rc, near)));
}
)";
// over the sharp picture at full resolution; the interface stays sharp
static const char* DOFMIX_FS = R"(
uniform sampler2D u_src;
uniform sampler2D u_blur;
uniform sampler2D u_emit;
out vec4 o;
void main()
{
	vec3 c = texture(u_src, v_uv).rgb;
	vec4 b = texture(u_blur, v_uv);
	o = vec4(mix(c, b.rgb, b.a * (1.0 - min(texture(u_emit, v_uv).a, 1.0))), 1.0);
}
)";

// ---------------------------------------------------------------- state
static GLuint p_shadow, p_ao, p_blur, p_light, p_shaft, p_down, p_up, p_tone, p_taa, p_sharp, p_guide, p_fxg, p_focus, p_dof, p_dofmix;
static GLuint g_empty_vao, g_card_vao, g_card_vbo, g_shadow_sampler;
static size_t g_card_vbo_size;
static Target t_shadow, t_ao, t_ao2, t_hdr, t_shaft, t_ldr, t_hist[2], t_out, t_guide, t_fx, t_dlss, t_focus[2], t_dofh, t_dof;
static int g_focus;
static bool g_focus_valid;
static GLuint g_rt_out[3]; // traced this frame (else 0)
static float g_sky[2][3] = { { 0.85f, 0.80f, 0.55f }, { 0.35f, 0.55f, 0.80f } }; // the level's sky: horizon, zenith (from its gradient)
static const char* g_aa = "off";
static Target t_bloom[6];
static int g_hist = 0;
static bool g_hist_valid;
static std::vector<uint8_t> g_tags; // class of every command this frame
static GLuint g_output;

struct TexInfo {
	std::array<float, 8 * 8 * 4> cell; // 8x8 grid of premultiplied RGBA averages
	int w = 0, h = 0;
	std::vector<uint8_t> solid;        // alpha >= 0.5 per texel, if any texel is see-through (people's outlines)
};
static std::unordered_map<Surface*, TexInfo> g_texinfo;

struct Light { V3 p; float r; V3 c; };
static std::vector<Light> g_lights;

// previous frame's camera (TAA)
static ProjCamera g_prev_cam;
static bool g_prev_valid;

static GLuint program(const char* name, const char* fs)
{
	std::string src = std::string(COMMON) + fs;
	return gl_shader(name, FS_VS, src.c_str());
}

static void fs_pass() // full-screen triangle into the bound framebuffer
{
	glBindVertexArray(g_empty_vao);
	glDrawArrays(GL_TRIANGLES, 0, 3);
}

static GLint L(GLuint p, const char* n) { return glGetUniformLocation(p, n); }

static void target(Target& t, int w, int h, std::initializer_list<GLenum> fmts, GLenum depth = 0)
{
	if (!t.n && !t.depth_fmt) {
		int i = 0;
		for (GLenum f : fmts) t.fmt[i++] = f;
		t.n = i;
		t.depth_fmt = depth;
	}
	t.resize(std::max(w, 1), std::max(h, 1));
}

static void bind_target(Target& t)
{
	glBindFramebuffer(GL_FRAMEBUFFER, t.fbo);
	glViewport(0, 0, t.w, t.h);
}

void hd_init()
{
	glCreateVertexArrays(1, &g_empty_vao);
	p_shadow = gl_shader("shadow", SHADOW_VS, SHADOW_FS);
	p_ao = program("ao", AO_FS);
	p_blur = program("blur", BLUR_FS);
	p_light = program("light", LIGHT_FS);
	p_shaft = program("shafts", SHAFT_FS);
	p_down = program("bloom down", DOWN_FS);
	p_up = program("bloom up", UP_FS);
	p_tone = program("tone", TONE_FS);
	p_sharp = program("sharpen", SHARP_FS);
	p_taa = program("taa", (std::string(REPROJ) + TAA_FS).c_str());
	p_guide = program("guides", (std::string(REPROJ) + GUIDE_FS).c_str());
	p_fxg = program("trace inputs", FXG_FS);
	p_focus = program("focus", FOCUS_FS);
	p_dof = program("depth of field", DOF_FS);
	p_dofmix = program("depth of field mix", DOFMIX_FS);
	// cards for the shadow map: TLV layout, view-space position with rhw -1
	glCreateVertexArrays(1, &g_card_vao);
	glCreateBuffers(1, &g_card_vbo);
	glVertexArrayVertexBuffer(g_card_vao, 0, g_card_vbo, 0, sizeof(TLV));
	glEnableVertexArrayAttrib(g_card_vao, 0);
	glVertexArrayAttribFormat(g_card_vao, 0, 4, GL_FLOAT, GL_FALSE, 0);
	glEnableVertexArrayAttrib(g_card_vao, 3);
	glVertexArrayAttribFormat(g_card_vao, 3, 2, GL_FLOAT, GL_FALSE, 24);
	glVertexArrayAttribBinding(g_card_vao, 0, 0);
	glVertexArrayAttribBinding(g_card_vao, 3, 0);
	glCreateSamplers(1, &g_shadow_sampler);
	glSamplerParameteri(g_shadow_sampler, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glSamplerParameteri(g_shadow_sampler, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glSamplerParameteri(g_shadow_sampler, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glSamplerParameteri(g_shadow_sampler, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glSamplerParameteri(g_shadow_sampler, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
	glSamplerParameteri(g_shadow_sampler, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
	logf("hd: pipeline ready");
}

// ---------------------------------------------------------------- textures
void hd_texture_pixels(Surface* s, const uint32_t* px, int w, int h)
{
	TexInfo& ti = g_texinfo[s];
	ti.cell.fill(0);
	std::array<int, 64> cnt = {};
	for (int y = 0; y < h; y++)
		for (int x = 0; x < w; x++) {
			uint32_t c = px[(size_t)y * w + x];
			int k = (y * 8 / h) * 8 + x * 8 / w;
			float a = (c >> 24) / 255.f;
			ti.cell[k * 4 + 0] += (c & 255) / 255.f * a;
			ti.cell[k * 4 + 1] += ((c >> 8) & 255) / 255.f * a;
			ti.cell[k * 4 + 2] += ((c >> 16) & 255) / 255.f * a;
			ti.cell[k * 4 + 3] += a;
			cnt[k]++;
		}
	for (int k = 0; k < 64; k++)
		if (cnt[k])
			for (int j = 0; j < 4; j++) ti.cell[k * 4 + j] /= cnt[k];
	ti.w = w, ti.h = h;
	ti.solid.clear();
	for (int i = 0; i < w * h; i++)
		if ((px[i] >> 24) < 128) {
			ti.solid.resize((size_t)w * h);
			for (int j = 0; j < w * h; j++) ti.solid[j] = (px[j] >> 24) >= 128;
			break;
		}
}

static bool tex_solid(Surface* s, float u, float v)
{
	auto it = g_texinfo.find(s);
	if (!s || it == g_texinfo.end() || it->second.solid.empty()) return true;
	const TexInfo& t = it->second;
	int x = std::clamp((int)floorf(u * t.w), 0, t.w - 1), y = std::clamp((int)floorf(v * t.h), 0, t.h - 1);
	return t.solid[(size_t)y * t.w + x] != 0;
}

void hd_forget_texture(Surface* s) { g_texinfo.erase(s); }

// average premultiplied colour of a texture over a uv rectangle
static std::array<float, 4> tex_average(Surface* s, float u0, float v0, float u1, float v1)
{
	std::array<float, 4> r = { 1, 1, 1, 1 };
	auto it = g_texinfo.find(s);
	if (!s || it == g_texinfo.end()) return r;
	auto cell = [](float u) { return std::clamp((int)floorf(u * 8), 0, 7); };
	int x0 = cell(std::min(u0, u1)), x1 = cell(std::max(u0, u1) - 1e-4f), y0 = cell(std::min(v0, v1)), y1 = cell(std::max(v0, v1) - 1e-4f);
	r = { 0, 0, 0, 0 };
	int n = 0;
	for (int y = y0; y <= y1; y++)
		for (int x = x0; x <= x1; x++, n++)
			for (int j = 0; j < 4; j++) r[j] += it->second.cell[(y * 8 + x) * 4 + j];
	for (float& v : r) v /= std::max(n, 1);
	return r;
}

// ---------------------------------------------------------------- classification
// a sprite quad: an upright screen rectangle at one depth (people, sprite trees), unlike the world's surfaces
static bool billboard(const DrawCmd& c, const TLV* v)
{
	if (c.count < 6) return false;
	const TLV* p = &v[c.first];
	float x0 = p[0].x, y0 = p[0].y, x1 = x0, y1 = y0;
	for (int k = 1; k < 6; k++) {
		if (fabsf(p[k].rhw - p[0].rhw) > p[0].rhw * 1e-4f) return false;
		x0 = std::min(x0, p[k].x), x1 = std::max(x1, p[k].x), y0 = std::min(y0, p[k].y), y1 = std::max(y1, p[k].y);
	}
	for (int k = 0; k < 6; k++)
		if (std::min(fabsf(p[k].x - x0), fabsf(p[k].x - x1)) > 0.01f || std::min(fabsf(p[k].y - y0), fabsf(p[k].y - y1)) > 0.01f) return false;
	return true;
}

static int classify(const DrawCmd& c, const TLV* v)
{
	if (c.kind == CMD_CLEAR || !c.count) return DC_NONE;
	const RState& st = c.st;
	float minz = 1, maxw = 0;
	for (uint32_t i = c.first; i < c.first + std::min<uint32_t>(c.count, 6); i++) minz = std::min(minz, v[i].z), maxw = std::max(maxw, v[i].rhw);
	bool depth = maxw < 0.9999f;
	bool additive = st.blend_on && st.dst == D3DBLEND_ONE;
	if (!depth) return minz > 0.99f ? DC_SKY : DC_NONE; // sky layers lie behind everything; the rest is interface
	if (additive) return DC_GLOW;
	Surface* t = st.tex;
	if (!t) return st.blend_on ? DC_TRANSLUCENT : DC_OBJECT;
	// one texture per landscape cell: 16x16, or 32x32 with the game's detailed landscape option
	bool cell = (t->w == 16 && t->h == 16) || (t->w == 32 && t->h == 32 && !st.atest && !st.ckey);
	if (cell && !st.blend_on && !billboard(c, v)) return DC_TERRAIN;
	if (proj_far_texture(t) && !st.blend_on) return DC_TERRAIN;       // cells past the game's detailed ones: the whole map in one texture
	if (t->w >= 256 && !st.blend_on) return DC_WATER;                 // the sea
	if (t->fmt == PF_4444 && t->w <= 64) return DC_OBJECT;            // model textures
	if (st.atest || st.ckey) return DC_SPRITE;                        // people, sprite trees
	if (st.blend_on) return DC_TRANSLUCENT;                           // smoke, sparkles, blob shadows, ground decals
	return billboard(c, v) ? DC_SPRITE : DC_OBJECT;                   // only screen rectangles stand up as cards
}

// before the frame's vertices are uploaded: classify the draws; stretch the sky's gradient to the bottom of the screen.
// It ends where a 4:3 view meets the planet, so wider views saw black under it; past its end it samples its last row
// (clamped), the horizon colour.
// The game blends everything with alpha, fire and spells too: an effect whose picture is bright and saturated glows
// (fire, spells); grey smoke, blob shadows and the brownish ground marks don't.
static bool emissive(const DrawCmd& c, const TLV* v)
{
	float u0 = 1e9f, u1 = -1e9f, v0 = 1e9f, v1 = -1e9f;
	for (uint32_t k = c.first; k < c.first + c.count; k++) u0 = std::min(u0, v[k].u), u1 = std::max(u1, v[k].u), v0 = std::min(v0, v[k].v), v1 = std::max(v1, v[k].v);
	auto t = tex_average(c.st.tex, u0, v0, u1, v1);
	if (t[3] < 0.05f) return false;
	uint32_t vc = v[c.first].c;
	float r = t[0] / t[3] * ((vc >> 16) & 255) / 255.f, g = t[1] / t[3] * ((vc >> 8) & 255) / 255.f, b = t[2] / t[3] * (vc & 255) / 255.f;
	float mx = std::max(r, std::max(g, b)), mn = std::min(r, std::min(g, b));
	return mx > 0.72f && (mx - mn) / mx > 0.3f;
}

void hd_prepare(const std::vector<DrawCmd>& cmds, std::vector<TLV>& vs, int vw, int vh)
{
	g_tags.resize(cmds.size());
	for (size_t i = 0; i < cmds.size(); i++) {
		g_tags[i] = (uint8_t)classify(cmds[i], vs.data());
		if (g_tags[i] == DC_TRANSLUCENT && cmds[i].st.tex && emissive(cmds[i], vs.data())) g_tags[i] = DC_GLOW;
	}
	for (size_t i = 0; i < cmds.size(); i++) {
		const DrawCmd& c = cmds[i];
		if (g_tags[i] != DC_SKY || c.st.blend_on || c.count != 6) continue;
		TLV* v = &vs[c.first];
		float y0 = 1e9f, y1 = -1e9f, x0 = 1e9f, x1 = -1e9f, vtop = 0;
		for (int k = 0; k < 6; k++) y0 = std::min(y0, v[k].y), y1 = std::max(y1, v[k].y), x0 = std::min(x0, v[k].x), x1 = std::max(x1, v[k].x);
		if (x1 - x0 < vw * 0.9f || y1 - y0 < 1 || y1 >= vh) continue; // only the full-width background
		float u0 = 1e9f, u1 = -1e9f, vbot = 0;
		for (int k = 0; k < 6; k++) {
			if (v[k].y == y0) vtop = v[k].v;
			if (v[k].y == y1) vbot = v[k].v;
			u0 = std::min(u0, v[k].u), u1 = std::max(u1, v[k].u);
		}
		// its colours, for reflections: the top row (zenith) and the last row (horizon), times the vertex colour
		for (int e = 0; e < 2; e++) {
			float vv = e ? vtop : vbot, dv = (vbot - vtop) * 0.06f;
			auto a = tex_average(c.st.tex, u0, std::min(vv, vv + (e ? dv : -dv)), u1, std::max(vv, vv + (e ? dv : -dv)));
			if (a[3] > 0.01f) {
				uint32_t vc = v[0].c;
				float w[3] = { ((vc >> 16) & 255) / 255.f, ((vc >> 8) & 255) / 255.f, (vc & 255) / 255.f };
				for (int j = 0; j < 3; j++) g_sky[e][j] = a[j] / a[3] * w[j];
			}
		}
		float t = (vh - y0) / (y1 - y0);
		for (int k = 0; k < 6; k++)
			if (v[k].y == y1) v[k].v = vtop + (v[k].v - vtop) * t, v[k].y = (float)vh;
	}
	terrain_prepare(cmds, vs, g_tags, tex_average);
	models_prepare(cmds, vs, g_tags, vw, vh);
	people_prepare(cmds, vs, g_tags);
}

int hd_classify(const DrawCmd& c, const TLV* v)
{
	size_t i = &c - r_cmds().data();
	if (i < g_tags.size()) return g_tags[i];
	return classify(c, v);
}

bool hd_force_linear() { return cfg.hd.on && cfg.hd.smooth_sprites; }

// ---------------------------------------------------------------- sun
struct Cam { float cx, cy, fx, fy; };
static V3 view_of(const TLV& v, const Cam& c)
{
	float z = 1.f / v.rhw;
	return { (v.x - c.cx) * z / c.fx, (c.cy - v.y) * z / c.fy, z };
}
// sun direction in view space (toward the sun). The game's landscape colours aren't lit from any direction (their
// brightness doesn't follow the slopes), so the sun is free: fixed on the map, so shadows stay put as the camera turns.
static V3 sun_view(const ProjCamera& cam)
{
	const auto& h = cfg.hd;
	float az = h.sun_azimuth / 57.29578f;
	float el = std::clamp(h.sun_elevation, 5.f, 89.f) / 57.29578f;
	V3 w = { cosf(az) * cosf(el), sinf(el), sinf(az) * cosf(el) };
	return norm(mul(game_rot(cam), w));
}
void hd_sun_view(float out[3])
{
	const ProjCamera& pc = proj_camera();
	V3 s = pc.valid ? sun_view(pc) : V3{ 0, 1, 0 };
	out[0] = s.x, out[1] = s.y, out[2] = s.z;
}

// ---------------------------------------------------------------- per frame helpers

// lights from the glow draws: one per quad, merged with near neighbours
static void gather_lights(const Cam& cam)
{
	g_lights.clear();
	const auto& cmds = r_cmds();
	const auto& vs = r_verts();
	for (size_t i = 0; i < cmds.size() && i < g_tags.size(); i++) {
		if (g_tags[i] != DC_GLOW) continue;
		const DrawCmd& c = cmds[i];
		uint32_t step = c.count % 6 == 0 ? 6 : 3;
		for (uint32_t q = c.first; q + step <= c.first + c.count; q += step) {
			float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f, u0 = 1e9f, u1 = -1e9f, v0 = 1e9f, v1 = -1e9f;
			V3 p = { 0, 0, 0 };
			float r = 0, g = 0, b = 0, a = 0;
			for (uint32_t k = q; k < q + step; k++) {
				const TLV& t = vs[k];
				x0 = std::min(x0, t.x), x1 = std::max(x1, t.x), y0 = std::min(y0, t.y), y1 = std::max(y1, t.y);
				u0 = std::min(u0, t.u), u1 = std::max(u1, t.u), v0 = std::min(v0, t.v), v1 = std::max(v1, t.v);
				p = p + view_of(t, cam);
				r += ((t.c >> 16) & 255) / 255.f, g += ((t.c >> 8) & 255) / 255.f, b += (t.c & 255) / 255.f, a += (t.c >> 24) / 255.f;
			}
			p = p * (1.f / step);
			auto tc = c.st.tex ? tex_average(c.st.tex, u0, v0, u1, v1) : std::array<float, 4>{ 1, 1, 1, 1 };
			float k = 1.f / step;
			// the effect's own colour (not its coverage), brighter the more of the quad it fills
			float cover = std::min(tc[3] * 3.f, 1.f), ia = 1.f / std::max(tc[3], 0.05f);
			V3 col = V3{ r * k * tc[0] * ia, g * k * tc[1] * ia, b * k * tc[2] * ia } * (1.5f * cover);
			if (c.st.src == D3DBLEND_SRCALPHA) col = col * (a * k);
			float size = std::max(x1 - x0, y1 - y0) * p.z / cam.fx; // game units
			float bright = std::max(col.x, std::max(col.y, col.z));
			if (bright < 0.04f || size <= 0) continue;
			Light l = { p, std::clamp(size * 5.f, 300.f, 2500.f), col * (0.6f + 0.4f * std::min(size / 150.f, 2.f)) };
			bool merged = false; // into a near light
			for (Light& o : g_lights) {
				V3 d = o.p - l.p;
				if (dot(d, d) < 0.09f * (o.r + l.r) * (o.r + l.r)) {
					float wo = o.c.x + o.c.y + o.c.z, wl = l.c.x + l.c.y + l.c.z;
					o.p = (o.p * wo + l.p * wl) * (1.f / std::max(wo + wl, 1e-4f));
					o.r = std::max(o.r, l.r) * 1.05f;
					o.c = o.c + l.c * 0.7f;
					merged = true;
					break;
				}
			}
			if (!merged) g_lights.push_back(l);
		}
	}
	std::sort(g_lights.begin(), g_lights.end(), [](const Light& a, const Light& b) { return a.c.x + a.c.y + a.c.z > b.c.x + b.c.y + b.c.z; });
	if (g_lights.size() > 32) g_lights.resize(32);
	for (Light& l : g_lights) { // keep big clusters from blowing out
		float m = std::max(l.c.x, std::max(l.c.y, l.c.z));
		if (m > 2.5f) l.c = l.c * (2.5f / m);
	}
}

// ---------------------------------------------------------------- people as cards
// The people are sprites facing the camera; to cast shadows (and be hit by rays) they become upright cards (world up)
// at their feet, turned to face the sun, carrying the sprite's picture.
struct Card { V3 c[4]; float uv[4][2]; Surface* tex; uint32_t col; }; // corners bl, br, tr, tl
static std::vector<Card> g_cards;

static void build_cards(const Cam& cam, const ProjCamera& pc, V3 sun)
{
	g_cards.clear();
	const auto& cmds = r_cmds();
	const auto& vs = r_verts();
	V3 wup = norm(mul(game_rot(pc), V3{ 0, 1, 0 }));
	V3 side = cross(wup, sun);
	if (dot(side, side) > 1e-6f) side = norm(side);
	else side = norm(cross(fabsf(sun.y) > 0.95f ? V3{ 0, 0, 1 } : V3{ 0, 1, 0 }, sun * -1.f));
	for (size_t i = 0; i < cmds.size() && i < g_tags.size(); i++) {
		const DrawCmd& c = cmds[i];
		if (g_tags[i] != DC_SPRITE || c.count % 6) continue;
		for (uint32_t q = c.first; q < c.first + c.count; q += 6) {
			const TLV* p = &vs[q];
			float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
			for (int k = 0; k < 6; k++) x0 = std::min(x0, p[k].x), x1 = std::max(x1, p[k].x), y0 = std::min(y0, p[k].y), y1 = std::max(y1, p[k].y);
			Card cd;
			auto uv_at = [&](int corner, float x, float y) { // uv of the vertex nearest a corner
				int best = 0;
				float bd = 1e30f;
				for (int k = 0; k < 6; k++) {
					float d = (p[k].x - x) * (p[k].x - x) + (p[k].y - y) * (p[k].y - y);
					if (d < bd) bd = d, best = k;
				}
				cd.uv[corner][0] = p[best].u, cd.uv[corner][1] = p[best].v;
			};
			float z = 1.f / p[0].rhw;
			TLV footv = { (x0 + x1) * 0.5f, y1, 0, p[0].rhw };
			V3 foot = view_of(footv, cam);
			float hgt = (y1 - y0) * z / cam.fy, wid = (x1 - x0) * z / cam.fx;
			cd.c[0] = foot - side * (wid * 0.5f), cd.c[1] = foot + side * (wid * 0.5f);
			cd.c[2] = cd.c[1] + wup * hgt, cd.c[3] = cd.c[0] + wup * hgt;
			uv_at(0, x0, y1), uv_at(1, x1, y1), uv_at(2, x1, y0), uv_at(3, x0, y0);
			cd.tex = c.st.tex, cd.col = p[0].c;
			g_cards.push_back(cd);
		}
	}
}

// ---------------------------------------------------------------- sun shadow map
struct Mat4 { float m[16]; }; // column-major
static Mat4 g_lmat;
static bool g_shadow_ok;
static float g_shadow_far;

static bool is_caster_class(int t) { return t == DC_TERRAIN || t == DC_OBJECT || t == DC_SPRITE || t == DC_WATER; }

static void render_shadows(const Cam& cam, const ProjCamera& pc, V3 sun)
{
	g_shadow_ok = false;
	const auto& h = cfg.hd;
	if (h.shadows <= 0 || h.sun <= 0 || h.shadow_strength <= 0) return;
	const auto& cmds = r_cmds();
	const auto& vs = r_verts();
	// light basis: looking along -sun
	V3 f = sun * -1.f;
	V3 up = fabsf(f.y) > 0.95f ? V3{ 0, 0, 1 } : V3{ 0, 1, 0 };
	V3 r = norm(cross(up, f));
	V3 u = cross(f, r);
	// receivers: near enough (perspective: the resolution goes to the near ground); casters: everything (depth range)
	float zmin = 1e30f;
	for (size_t i = 0; i < cmds.size(); i++)
		if (is_caster_class(g_tags[i]))
			for (uint32_t k = cmds[i].first; k < cmds[i].first + cmds[i].count; k++) zmin = std::min(zmin, 1.f / vs[k].rhw);
	if (zmin >= 1e29f) return;
	g_shadow_far = zmin * std::max(h.shadow_distance, 1.5f);
	float a0 = 1e30f, a1 = -1e30f, b0 = 1e30f, b1 = -1e30f, c0 = 1e30f, c1 = -1e30f;
	for (size_t i = 0; i < cmds.size(); i++) {
		int t = g_tags[i];
		if (!is_caster_class(t)) continue;
		const DrawCmd& c = cmds[i];
		for (uint32_t k = c.first; k < c.first + c.count; k++) {
			V3 e = view_of(vs[k], cam);
			float a = dot(e, r), b = dot(e, u), d = dot(e, f);
			c0 = std::min(c0, d), c1 = std::max(c1, d);
			if (e.z <= g_shadow_far) a0 = std::min(a0, a), a1 = std::max(a1, a), b0 = std::min(b0, b), b1 = std::max(b1, b);
		}
	}
	// the people's cards: TLV layout, view space, rhw -1
	std::vector<TLV> cards;
	std::vector<std::pair<Surface*, uint32_t>> card_tex; // texture, first vertex
	for (const Card& cd : g_cards) {
		auto put = [&](int k) { cards.push_back({ cd.c[k].x, cd.c[k].y, cd.c[k].z, -1, 0, 0, cd.uv[k][0], cd.uv[k][1] }); };
		if (card_tex.empty() || card_tex.back().first != cd.tex) card_tex.push_back({ cd.tex, (uint32_t)cards.size() });
		put(0), put(1), put(2), put(0), put(2), put(3);
		for (int k = 2; k < 4; k++) c0 = std::min(c0, dot(cd.c[k], f)), c1 = std::max(c1, dot(cd.c[k], f));
	}
	if (a0 >= a1 || b0 >= b1) return;
	// a little margin; the depth range covers every caster
	float ma = (a1 - a0) * 0.02f, mb = (b1 - b0) * 0.02f, mc = (c1 - c0) * 0.02f + 10;
	a0 -= ma, a1 += ma, b0 -= mb, b1 += mb, c0 -= mc, c1 += mc;
	// ortho: rows r, u, f -> ([-1,1], [-1,1], [0,1])
	float sa = 2 / (a1 - a0), sb = 2 / (b1 - b0), sc = 1 / (c1 - c0);
	g_lmat = { { r.x * sa, u.x * sb, f.x * sc, 0, r.y * sa, u.y * sb, f.y * sc, 0, r.z * sa, u.z * sb, f.z * sc, 0,
	             -(a0 + a1) / (a1 - a0), -(b0 + b1) / (b1 - b0), -c0 * sc, 1 } };

	int size = h.shadows >= 2 ? 4096 : 2048;
	target(t_shadow, size, size, {}, GL_DEPTH_COMPONENT32F);
	bind_target(t_shadow);
	glDepthMask(GL_TRUE);
	float one = 1;
	glClearBufferfv(GL_DEPTH, 0, &one);
	glEnable(GL_DEPTH_TEST);
	glDepthFunc(GL_LESS);
	glDisable(GL_CULL_FACE);
	glDisable(GL_BLEND);
	glEnable(GL_POLYGON_OFFSET_FILL);
	glPolygonOffset(1.5f, 3.f);
	glUseProgram(p_shadow);
	glUniform4f(L(p_shadow, "u_cam"), cam.cx, cam.cy, cam.fx, cam.fy);
	glUniformMatrix4fv(L(p_shadow, "u_lmat"), 1, GL_FALSE, g_lmat.m);
	glUniform1i(L(p_shadow, "u_tex"), 0);
	GLint ua = L(p_shadow, "u_alpha");
	glBindVertexArray(r_vao());
	bool tess = terrain_tess_active();
	for (size_t i = 0; i < cmds.size(); i++) {
		int t = g_tags[i];
		if (t != DC_TERRAIN && t != DC_OBJECT) continue;
		const DrawCmd& c = cmds[i];
		if (c.kind != CMD_TRIS) continue;
		if (tess && t == DC_TERRAIN) { // on the smooth surface, as drawn
			terrain_draw_shadow(c, g_lmat.m);
			glUseProgram(p_shadow);
			glBindVertexArray(r_vao());
			continue;
		}
		bool alpha = c.st.tex && c.st.tex->tex_alpha;
		if (alpha) glBindTextureUnit(0, r_texture(c.st.tex));
		if (t == DC_OBJECT && models_draw_shadow(c, g_lmat.m, alpha)) { // smoothed, as drawn
			glUseProgram(p_shadow);
			glBindVertexArray(r_vao());
			continue;
		}
		glUniform1i(ua, alpha);
		glDrawArrays(GL_TRIANGLES, c.first, c.count);
	}
	if (!cards.empty()) {
		size_t bytes = cards.size() * sizeof(TLV);
		if (bytes > g_card_vbo_size) {
			g_card_vbo_size = bytes * 2;
			glNamedBufferData(g_card_vbo, g_card_vbo_size, nullptr, GL_STREAM_DRAW);
		}
		glNamedBufferSubData(g_card_vbo, 0, bytes, cards.data());
		glBindVertexArray(g_card_vao);
		glUniform1i(ua, 1);
		for (size_t i = 0; i < card_tex.size(); i++) {
			uint32_t first = card_tex[i].second, end = i + 1 < card_tex.size() ? card_tex[i + 1].second : (uint32_t)cards.size();
			glBindTextureUnit(0, r_texture(card_tex[i].first));
			glDrawArrays(GL_TRIANGLES, first, end - first);
		}
	}
	glDisable(GL_POLYGON_OFFSET_FILL);
	glDisable(GL_DEPTH_TEST);
	g_shadow_ok = true;
}

// ---------------------------------------------------------------- ray tracing scene
static uint32_t pack_rgb(float r, float g, float b)
{
	auto q = [](float v) { return (uint32_t)std::clamp(v * 255.f + 0.5f, 0.f, 255.f); };
	return q(r) | q(g) << 8 | q(b) << 16 | 0xff000000u;
}

// This frame's triangles for poprt, in view space: the opaque world (landscape, models, sea), then the people's cards
// with their outlines as 16x32 masks (row 0 at the feet). Colour: the texture's average under the triangle times the
// vertex colour (what light bouncing off it picks up).
static void build_rt_scene(const Cam& cam, PoprtTrace& t)
{
	PoprtGeometry& g = rt_geometry();
	const auto& cmds = r_cmds();
	const auto& vs = r_verts();
	uint32_t n = 0;
	bool tess = terrain_tess_active(), ocean = terrain_ocean_active();
	for (size_t i = 0; i < cmds.size() && i < g_tags.size(); i++) {
		int tag = g_tags[i];
		const DrawCmd& c = cmds[i];
		if ((tag != DC_TERRAIN && tag != DC_OBJECT && tag != DC_WATER) || c.kind != CMD_TRIS) continue;
		if (tag == DC_WATER && ocean) continue; // the new sea lets light and rays through to its bed
		bool alpha = c.st.tex && c.st.tex->tex_alpha;
		for (uint32_t k = c.first; k + 3 <= c.first + c.count && n < POPRT_MAX_TRIS; k += 3) {
			const TLV* v = &vs[k];
			float u0 = std::min({ v[0].u, v[1].u, v[2].u }), u1 = std::max({ v[0].u, v[1].u, v[2].u });
			float v0 = std::min({ v[0].v, v[1].v, v[2].v }), v1 = std::max({ v[0].v, v[1].v, v[2].v });
			auto ta = tex_average(c.st.tex, u0, v0, u1, v1);
			if (alpha && ta[3] < 0.5f) continue; // mostly see-through (gaps between leaves): let light by
			float ia = 1.f / std::max(ta[3], 0.05f), rgb[3] = {};
			for (int j = 0; j < 3; j++)
				rgb[0] += ((v[j].c >> 16) & 255) / 765.f, rgb[1] += ((v[j].c >> 8) & 255) / 765.f, rgb[2] += (v[j].c & 255) / 765.f;
			uint32_t col = pack_rgb(ta[0] * ia * rgb[0], ta[1] * ia * rgb[1], ta[2] * ia * rgb[2]);
			if (tess && tag == DC_TERRAIN) { // the smooth surface: 4 x 4 triangles per landscape triangle
				int m = terrain_rt_triangle(v, 4, &g.pos[(size_t)n * 9], POPRT_MAX_TRIS - n);
				for (int j = 0; j < m; j++) g.color[n + j] = col, g.info[n + j] = 0;
				n += m;
				continue;
			}
			if (tag == DC_OBJECT) { // a smoothed model: 3 x 3 triangles on its surface
				int m = models_rt_triangle(k, 3, &g.pos[(size_t)n * 9], POPRT_MAX_TRIS - n);
				if (m > 0) {
					for (int j = 0; j < m; j++) g.color[n + j] = col, g.info[n + j] = 0;
					n += m;
					continue;
				}
			}
			for (int j = 0; j < 3; j++) {
				V3 e = view_of(v[j], cam);
				float* p = &g.pos[(size_t)n * 9 + j * 3];
				p[0] = e.x, p[1] = e.y, p[2] = e.z;
			}
			g.color[n] = col;
			g.info[n] = 0;
			n++;
		}
	}
	t.world_tris = n;
	uint32_t cards = 0;
	static const int TRI[2][3] = { { 0, 1, 2 }, { 0, 2, 3 } };
	for (const Card& cd : g_cards) {
		if (n + 2 > POPRT_MAX_TRIS || cards >= POPRT_MAX_CARDS) break;
		float u0 = std::min(cd.uv[0][0], cd.uv[2][0]), u1 = std::max(cd.uv[0][0], cd.uv[2][0]);
		float v0 = std::min(cd.uv[0][1], cd.uv[2][1]), v1 = std::max(cd.uv[0][1], cd.uv[2][1]);
		auto ta = tex_average(cd.tex, u0, v0, u1, v1);
		float ia = 1.f / std::max(ta[3], 0.05f);
		uint32_t col = pack_rgb(ta[0] * ia * ((cd.col >> 16) & 255) / 255.f, ta[1] * ia * ((cd.col >> 8) & 255) / 255.f, ta[2] * ia * (cd.col & 255) / 255.f);
		for (int h = 0; h < 2; h++, n++) {
			for (int j = 0; j < 3; j++) {
				V3 e = cd.c[TRI[h][j]];
				float* p = &g.pos[(size_t)n * 9 + j * 3];
				p[0] = e.x, p[1] = e.y, p[2] = e.z;
			}
			g.color[n] = col;
			g.info[n] = POPRT_CARD | (h ? POPRT_HALF : 0) | cards;
		}
		uint32_t* m = g.mask[cards];
		memset(m, 0, sizeof g.mask[0]);
		for (int y = 0; y < POPRT_MASK_H; y++)
			for (int x = 0; x < POPRT_MASK_W; x++) {
				float s = (x + 0.5f) / POPRT_MASK_W, r = (y + 0.5f) / POPRT_MASK_H; // across, up
				float u = cd.uv[0][0] + (cd.uv[1][0] - cd.uv[0][0]) * s + (cd.uv[3][0] - cd.uv[0][0]) * r;
				float v = cd.uv[0][1] + (cd.uv[1][1] - cd.uv[0][1]) * s + (cd.uv[3][1] - cd.uv[0][1]) * r;
				if (tex_solid(cd.tex, u, v)) m[y / 2] |= 1u << ((y & 1) * 16 + x);
			}
		cards++;
	}
	t.card_tris = cards * 2;
}

// ---------------------------------------------------------------- the frame
static void set_common(GLuint p, const Cam& cam, int vw, int vh, int tw, int th)
{
	glUseProgram(p);
	glUniform4f(L(p, "u_proj"), cam.cx, cam.cy, cam.fx, cam.fy);
	glUniform4f(L(p, "u_game"), (float)vw, (float)vh, (float)tw, (float)th);
}

// the camera's move since last frame, for prevUV (REPROJ); false: no usable last frame
static bool g_reproj_ok;
static void reprojection(GLuint p, const ProjCamera& pc)
{
	glUniform2f(L(p, "u_jit"), g_hd_jitter[0] * 0.5f, g_hd_jitter[1] * 0.5f);
	M3 to_rel = inverse(game_rot(pc)), prev_rot = game_rot(g_prev_cam);
	float tr[9], pr[9]; // GL mat3 is column-major
	for (int i = 0; i < 3; i++)
		for (int j = 0; j < 3; j++) tr[j * 3 + i] = to_rel.m[i * 3 + j], pr[j * 3 + i] = prev_rot.m[i * 3 + j];
	glUniformMatrix3fv(L(p, "u_toRel"), 1, GL_FALSE, tr);
	glUniformMatrix3fv(L(p, "u_prevRot"), 1, GL_FALSE, pr);
	int dx = (int16_t)(pc.pivot_x - g_prev_cam.pivot_x), dz = (int16_t)(pc.pivot_z - g_prev_cam.pivot_z);
	glUniform3f(L(p, "u_shift"), dx * 0.5f, 0, dz * 0.5f);
	glUniform4f(L(p, "u_prev"), g_prev_cam.near_, g_prev_cam.curve, 0, 0);
	glUniform4f(L(p, "u_pproj"), g_prev_cam.cx + g_prev_cam.ox, g_prev_cam.cy + g_prev_cam.oy, g_prev_cam.fx, g_prev_cam.fy);
}

static float halton(int i, int b)
{
	float f = 1, r = 0;
	for (; i > 0; i /= b) f /= b, r += f * (i % b);
	return r;
}

void hd_render_scene(int vw, int vh)
{
	const auto& h = cfg.hd;
	const ProjCamera& pc = proj_camera();
	Cam cam = { pc.cx + pc.ox, pc.cy + pc.oy, pc.fx, pc.fy };
	bool lit = h.on && pc.valid && pc.fx > 0 && pc.fy > 0;
	g_hd_cam[0] = cam.cx, g_hd_cam[1] = cam.cy, g_hd_cam[2] = std::max(cam.fx, 1e-3f), g_hd_cam[3] = std::max(cam.fy, 1e-3f);

	const auto& cmds = r_cmds();

	int sw = g_scene.w, sh = g_scene.h;
	uint32_t fno = r_frameno();
	bool taa = lit && h.taa, dlss = lit && h.dlss;
	if (taa || dlss) {
		int k = fno % 8 + 1;
		float jx = halton(k, 2) - 0.5f, jy = halton(k, 3) - 0.5f;
		g_hd_jitter[0] = jx * 2.f / sw, g_hd_jitter[1] = jy * 2.f / sh;
	} else g_hd_jitter[0] = g_hd_jitter[1] = 0;

	terrain_gpu_frame(vw, vh, sw, lit);
	r_draw_cmds(vw, vh, 0, cmds.size());
	g_output = g_scene.tex[0];
	if (!lit) {
		g_hist_valid = g_prev_valid = g_focus_valid = false;
		return;
	}

	V3 sun = sun_view(pc);
	build_cards(cam, pc, sun);
	render_shadows(cam, pc, sun);
	gather_lights(cam);

	glDisable(GL_DEPTH_TEST);
	glDisable(GL_CULL_FACE);
	glDisable(GL_BLEND);
	glDepthMask(GL_FALSE);
	GLuint depth = g_scene.tex[4], normal = g_scene.tex[2];

	// the camera since last frame
	g_reproj_ok = g_prev_valid;
	if (g_reproj_ok) {
		int dx = (int16_t)(pc.pivot_x - g_prev_cam.pivot_x), dz = (int16_t)(pc.pivot_z - g_prev_cam.pivot_z);
		if (abs(dx) > 4000 || abs(dz) > 4000) g_reproj_ok = false; // jumped
	}

	// poprt: guides (depth, motion) at the render size; ray tracing at its own
	int fw = std::max(8, (int)(sw * std::clamp(h.rt_scale, 0.25f, 1.f))), fh = std::max(8, (int)(sh * std::clamp(h.rt_scale, 0.25f, 1.f)));
	bool helper = (h.rt || dlss) && rt_ready(sw, sh, fw, fh);
	if (helper) {
		target(t_guide, sw, sh, { GL_R32F, GL_RG16F });
		bind_target(t_guide);
		set_common(p_guide, cam, vw, vh, sw, sh);
		glBindTextureUnit(0, depth);
		glUniform1i(L(p_guide, "u_depth"), 0);
		reprojection(p_guide, pc);
		glUniform4f(L(p_guide, "u_cur"), pc.near_, pc.curve, g_reproj_ok ? 1.f : 0.f, 0);
		fs_pass();
	}
	g_rt_out[0] = g_rt_out[1] = g_rt_out[2] = 0;
	bool traced = false;
	if (helper && h.rt && rt_traces()) {
		target(t_fx, fw, fh, { GL_RGBA32F, GL_RGBA8 });
		bind_target(t_fx);
		set_common(p_fxg, cam, vw, vh, fw, fh);
		glBindTextureUnit(0, normal);
		glBindTextureUnit(1, g_scene.tex[1]);
		glBindTextureUnit(2, depth);
		glUniform1i(L(p_fxg, "u_normal"), 0);
		glUniform1i(L(p_fxg, "u_albedo"), 1);
		glUniform1i(L(p_fxg, "u_depth"), 2);
		fs_pass();
		PoprtTrace t = {};
		float proj[4] = { cam.cx, cam.cy, cam.fx, cam.fy }, sunv[4] = { sun.x, sun.y, sun.z, h.sun };
		float sunc[4] = { 1.0f, 0.95f, 0.85f, 0.012f * std::max(h.shadow_softness, 0.f) }; // w: the sun's radius (radians): soft far shadows
		memcpy(t.proj, proj, sizeof proj), memcpy(t.sun, sunv, sizeof sunv), memcpy(t.sun_color, sunc, sizeof sunc);
		t.game[0] = (float)vw, t.game[1] = (float)vh, t.render[0] = (float)sw, t.render[1] = (float)sh;
		t.effects = (h.rt_shadows && h.sun > 0 ? 1 : 0) | (h.rt_ao && h.ao > 0 ? 2 : 0) | (h.rt_gi > 0 ? 4 : 0) | (h.rt_reflections > 0 ? 8 : 0);
		t.ao_radius = h.rt_ao_radius, t.gi_reach = 3000, t.refl_length = 15000;
		int rays = std::clamp(h.rt_rays, 1, 8);
		t.shadow_rays = 1, t.ao_rays = rays, t.gi_rays = rays;
		t.temporal = 0.12f;
		V3 up = norm(mul(game_rot(pc), V3{ 0, 1, 0 }));
		t.up[0] = up.x, t.up[1] = up.y, t.up[2] = up.z;
		memcpy(t.sky_horizon, g_sky[0], sizeof g_sky[0]), memcpy(t.sky_zenith, g_sky[1], sizeof g_sky[1]);
		build_rt_scene(cam, t);
		traced = t.world_tris && rt_trace(t_guide.fbo, t_fx.fbo, t, !g_reproj_ok, g_rt_out);
	}

	// ambient occlusion (half resolution), blurred
	int aw = std::max(1, sw / 2), ah = std::max(1, sh / 2);
	target(t_ao, aw, ah, { GL_R8 });
	target(t_ao2, aw, ah, { GL_R8 });
	if (h.ao > 0) {
		bind_target(t_ao);
		set_common(p_ao, cam, vw, vh, aw, ah);
		glBindTextureUnit(0, depth);
		glBindTextureUnit(1, normal);
		glUniform1i(L(p_ao, "u_depth"), 0);
		glUniform1i(L(p_ao, "u_normal"), 1);
		glUniform4f(L(p_ao, "u_ao"), h.ao_radius, 1.0f, (float)(fno % 64), 0);
		fs_pass();
		for (int pass = 0; pass < 2; pass++) {
			bind_target(pass ? t_ao : t_ao2);
			set_common(p_blur, cam, vw, vh, aw, ah);
			glBindTextureUnit(0, pass ? t_ao2.tex[0] : t_ao.tex[0]);
			glBindTextureUnit(1, depth);
			glUniform1i(L(p_blur, "u_src"), 0);
			glUniform1i(L(p_blur, "u_depth"), 1);
			glUniform2f(L(p_blur, "u_dir"), pass ? 0.f : 1.f / aw, pass ? 1.f / ah : 0.f);
			fs_pass();
		}
	} else {
		bind_target(t_ao);
		float one[4] = { 1, 1, 1, 1 };
		glClearBufferfv(GL_COLOR, 0, one);
	}

	// lighting
	target(t_hdr, sw, sh, { GL_RGBA16F });
	bind_target(t_hdr);
	set_common(p_light, cam, vw, vh, sw, sh);
	GLuint texs[] = { g_scene.tex[0], g_scene.tex[1], normal, depth, t_ao.tex[0] };
	const char* names[] = { "u_color", "u_albedo", "u_normal", "u_depth", "u_aotex" };
	for (int i = 0; i < 5; i++) glBindTextureUnit(i, texs[i]), glUniform1i(L(p_light, names[i]), i);
	glBindTextureUnit(5, g_shadow_ok ? t_shadow.depth : 0);
	glBindSampler(5, g_shadow_sampler);
	glUniform1i(L(p_light, "u_shadow"), 5);
	glUniformMatrix4fv(L(p_light, "u_lmat"), 1, GL_FALSE, g_lmat.m);
	glUniform4f(L(p_light, "u_sun"), sun.x, sun.y, sun.z, h.sun);
	bool rt_sun = traced && (h.rt_shadows && h.sun > 0);
	glUniform4f(L(p_light, "u_shadowp"), g_shadow_ok || rt_sun ? h.shadow_strength : 0.f, 1.5f * h.shadow_softness, g_shadow_far * 0.8f, g_shadow_far);
	glUniform1f(L(p_light, "u_smap"), g_shadow_ok ? 1.f : 0.f);
	const char* rt_names[3] = { "u_rtsun", "u_rtgi", "u_rtrefl" };
	for (int i = 0; i < 3; i++) glBindTextureUnit(6 + i, g_rt_out[i]), glUniform1i(L(p_light, rt_names[i]), 6 + i);
	glUniform4f(L(p_light, "u_rt"), rt_sun ? 1.f : 0.f, traced && h.rt_ao && h.ao > 0 ? 1.f : 0.f, traced ? h.rt_gi : 0.f, traced ? h.rt_reflections : 0.f);
	glUniform4f(L(p_light, "u_light"), h.ao, h.lights, (float)(fno % 64), (float)h.debug);
	// haze from the game's own camera distance: zoomed out, the extra distance to the eye isn't air over the world
	glUniform4f(L(p_light, "u_haze"), h.haze, std::max(4000.f + pc.near_ * (1 - 1 / std::max(pc.zoom, 0.1f)), 0.f), 1.f / 14000.f, 0);
	{
		V3 up = norm(mul(game_rot(pc), V3{ 0, 1, 0 }));
		glUniform4f(L(p_light, "u_water"), terrain_ocean_active() ? 1.f : 0.f, 1.0f, 1.0f, 0);
		glUniform3f(L(p_light, "u_up"), up.x, up.y, up.z);
		glUniform3fv(L(p_light, "u_skyh"), 1, g_sky[0]);
		glUniform3fv(L(p_light, "u_skyz"), 1, g_sky[1]);
		glUniform3fv(L(p_light, "u_tint"), 1, terrain_sea_tint());
	}
	glUniform3f(L(p_light, "u_hazecol"), 0.62f, 0.70f, 0.78f);
	int nl = std::min<int>((int)g_lights.size(), 32);
	glUniform1i(L(p_light, "u_nlights"), h.lights > 0 ? nl : 0);
	if (nl) {
		float lp[32 * 4], lc[32 * 4];
		for (int i = 0; i < nl; i++) {
			const Light& l = g_lights[i];
			lp[i * 4] = l.p.x, lp[i * 4 + 1] = l.p.y, lp[i * 4 + 2] = l.p.z, lp[i * 4 + 3] = l.r;
			lc[i * 4] = l.c.x, lc[i * 4 + 1] = l.c.y, lc[i * 4 + 2] = l.c.z, lc[i * 4 + 3] = 0;
		}
		glUniform4fv(L(p_light, "u_lpos"), nl, lp);
		glUniform4fv(L(p_light, "u_lcol"), nl, lc);
	}
	fs_pass();
	glBindSampler(5, 0);

	// depth of field: focus (1 x 1, eased), the blur at half resolution, mixed back over the sharp picture
	GLuint lit_tex = t_hdr.tex[0];
	if (h.dof > 0 && !h.debug) {
		static std::chrono::steady_clock::time_point last;
		auto now = std::chrono::steady_clock::now();
		float dt = std::clamp(std::chrono::duration<float>(now - last).count(), 0.f, 0.5f);
		last = now;
		int fc = g_focus ^ 1;
		target(t_focus[0], 1, 1, { GL_R32F });
		target(t_focus[1], 1, 1, { GL_R32F });
		bind_target(t_focus[fc]);
		set_common(p_focus, cam, vw, vh, 1, 1);
		GLuint ft[] = { depth, g_scene.tex[3], t_focus[g_focus].tex[0] };
		const char* fn[] = { "u_depth", "u_emit", "u_prev" };
		for (int i = 0; i < 3; i++) glBindTextureUnit(i, ft[i]), glUniform1i(L(p_focus, fn[i]), i);
		glUniform2f(L(p_focus, "u_ease"), 1 - expf(-dt / 0.3f), g_focus_valid ? 1.f : 0.f);
		fs_pass();
		g_focus = fc, g_focus_valid = true;

		target(t_dofh, aw, ah, { GL_RGBA16F });
		bind_target(t_dofh);
		set_common(p_dof, cam, vw, vh, aw, ah);
		GLuint dt_[] = { t_hdr.tex[0], depth, g_scene.tex[3], t_focus[fc].tex[0] };
		const char* dn[] = { "u_src", "u_depth", "u_emit", "u_focus" };
		for (int i = 0; i < 4; i++) glBindTextureUnit(i, dt_[i]), glUniform1i(L(p_dof, dn[i]), i);
		float far_ = 6.f * h.dof * ah / 1080.f; // 6 px at 1080p far away, per 1 of the setting (half resolution: 3 px of it)
		glUniform4f(L(p_dof, "u_dof"), far_, std::min(3.f * far_, 32.f), 0.5f * std::max(1.f, ah / 540.f), 0);
		fs_pass();

		target(t_dof, sw, sh, { GL_RGBA16F });
		bind_target(t_dof);
		set_common(p_dofmix, cam, vw, vh, sw, sh);
		GLuint mt[] = { t_hdr.tex[0], t_dofh.tex[0], g_scene.tex[3] };
		const char* mn[] = { "u_src", "u_blur", "u_emit" };
		for (int i = 0; i < 3; i++) glBindTextureUnit(i, mt[i]), glUniform1i(L(p_dofmix, mn[i]), i);
		fs_pass();
		lit_tex = t_dof.tex[0];
	} else g_focus_valid = false;

	// volumetric sunlight (half resolution)
	target(t_shaft, aw, ah, { GL_RGBA16F });
	bind_target(t_shaft);
	bool shafts = h.shafts > 0 && g_shadow_ok && !h.debug;
	if (shafts) {
		set_common(p_shaft, cam, vw, vh, aw, ah);
		glBindTextureUnit(0, depth);
		glBindTextureUnit(1, t_shadow.depth);
		glBindSampler(1, g_shadow_sampler);
		glUniform1i(L(p_shaft, "u_depth"), 0);
		glUniform1i(L(p_shaft, "u_shadow"), 1);
		glUniformMatrix4fv(L(p_shaft, "u_lmat"), 1, GL_FALSE, g_lmat.m);
		glUniform4f(L(p_shaft, "u_sun"), sun.x, sun.y, sun.z, h.shafts);
		glUniform4f(L(p_shaft, "u_march"), g_shadow_far, (float)(fno % 64), pc.near_ * 0.5f, 0);
		fs_pass();
		glBindSampler(1, 0);
	} else {
		float zero[4] = { 0, 0, 0, 0 };
		glClearBufferfv(GL_COLOR, 0, zero);
	}

	// bloom
	int bw = sw, bh = sh;
	for (int i = 0; i < 6; i++) {
		bw = std::max(1, bw / 2), bh = std::max(1, bh / 2);
		target(t_bloom[i], bw, bh, { GL_RGBA16F });
	}
	bool bloom = h.bloom > 0 && !h.debug;
	if (bloom) {
		for (int i = 0; i < 6; i++) {
			bind_target(t_bloom[i]);
			set_common(p_down, cam, vw, vh, t_bloom[i].w, t_bloom[i].h);
			GLuint src = i ? t_bloom[i - 1].tex[0] : lit_tex;
			int srcw = i ? t_bloom[i - 1].w : sw, srch = i ? t_bloom[i - 1].h : sh;
			glBindTextureUnit(0, src);
			glBindTextureUnit(1, g_scene.tex[3]);
			glUniform1i(L(p_down, "u_src"), 0);
			glUniform1i(L(p_down, "u_emit"), 1);
			glUniform1i(L(p_down, "u_first"), i == 0);
			glUniform1f(L(p_down, "u_threshold"), 0.85f);
			glUniform2f(L(p_down, "u_texel"), 1.f / srcw, 1.f / srch);
			fs_pass();
		}
		glEnable(GL_BLEND);
		glBlendFunc(GL_ONE, GL_ONE);
		for (int i = 5; i > 0; i--) {
			bind_target(t_bloom[i - 1]);
			set_common(p_up, cam, vw, vh, t_bloom[i - 1].w, t_bloom[i - 1].h);
			glBindTextureUnit(0, t_bloom[i].tex[0]);
			glUniform1i(L(p_up, "u_src"), 0);
			glUniform2f(L(p_up, "u_texel"), 1.f / t_bloom[i].w, 1.f / t_bloom[i].h);
			fs_pass();
		}
		glDisable(GL_BLEND);
	} else {
		bind_target(t_bloom[0]);
		float zero[4] = { 0, 0, 0, 0 };
		glClearBufferfv(GL_COLOR, 0, zero);
	}

	// tone mapping and grading
	target(t_ldr, sw, sh, { GL_RGBA16F });
	bind_target(t_ldr);
	set_common(p_tone, cam, vw, vh, sw, sh);
	glBindTextureUnit(0, lit_tex);
	glBindTextureUnit(1, t_bloom[0].tex[0]);
	glBindTextureUnit(2, t_shaft.tex[0]);
	glUniform1i(L(p_tone, "u_src"), 0);
	glUniform1i(L(p_tone, "u_bloom"), 1);
	glUniform1i(L(p_tone, "u_shafts"), 2);
	glUniform4f(L(p_tone, "u_tone"), h.exposure, h.contrast, h.saturation, bloom ? h.bloom : 0.f);
	float sk = shafts ? h.shafts * 0.22f : 0.f;
	glUniform4f(L(p_tone, "u_shaftp"), 1.0f * sk, 0.93f * sk, 0.80f * sk, 0);
	glUniform1f(L(p_tone, "u_raw"), h.debug ? 1.f : 0.f);
	fs_pass();
	g_output = t_ldr.tex[0];

	// DLSS (DLAA) through poprt; the interface is put back as it was
	bool aa = false;
	if (dlss && helper) {
		target(t_dlss, sw, sh, { GL_RGBA8 });
		int k = fno % 8 + 1;
		float nr[9] = { h.nr_strength, h.nr_colour, h.nr_guard, (float)h.nr_style, (float)h.nr_preset, h.nr_intensity, h.nr_structure, h.nr_tone, (float)h.nr_scale };
		if (rt_present(t_ldr.fbo, t_guide.fbo, t_dlss.fbo, halton(k, 2) - 0.5f, -(halton(k, 3) - 0.5f), !g_reproj_ok, h.dlss5 != 0, nr)) {
			target(t_out, sw, sh, { GL_RGBA8 });
			bind_target(t_out);
			set_common(p_sharp, cam, vw, vh, sw, sh);
			glBindTextureUnit(0, t_dlss.tex[0]);
			glBindTextureUnit(1, t_ldr.tex[0]);
			glBindTextureUnit(2, depth);
			glUniform1i(L(p_sharp, "u_src"), 0);
			glUniform1i(L(p_sharp, "u_orig"), 1);
			glUniform1i(L(p_sharp, "u_depth"), 2);
			glUniform1f(L(p_sharp, "u_amount"), h.sharpen);
			glUniform1f(L(p_sharp, "u_restore"), 1);
			fs_pass();
			g_output = t_out.tex[0];
			g_hist_valid = false;
			aa = true;
			g_aa = "DLSS";
		}
	}
	// TAA
	if (aa) {
	} else if (taa) {
		g_aa = "TAA";
		target(t_hist[0], sw, sh, { GL_RGBA16F });
		target(t_hist[1], sw, sh, { GL_RGBA16F });
		int cur = g_hist ^ 1;
		bind_target(t_hist[cur]);
		set_common(p_taa, cam, vw, vh, sw, sh);
		glBindTextureUnit(0, t_ldr.tex[0]);
		glBindTextureUnit(1, t_hist[g_hist].tex[0]);
		glBindTextureUnit(2, depth);
		glUniform1i(L(p_taa, "u_src"), 0);
		glUniform1i(L(p_taa, "u_hist"), 1);
		glUniform1i(L(p_taa, "u_depth"), 2);
		reprojection(p_taa, pc);
		glUniform4f(L(p_taa, "u_cur"), pc.near_, pc.curve, g_hist_valid && g_reproj_ok ? 1.f : 0.f, 0.1f);
		fs_pass();
		g_hist = cur;
		g_hist_valid = true;
		g_output = t_hist[cur].tex[0];
		if (h.sharpen > 0) {
			target(t_out, sw, sh, { GL_RGBA8 });
			bind_target(t_out);
			set_common(p_sharp, cam, vw, vh, sw, sh);
			glBindTextureUnit(0, t_hist[cur].tex[0]);
			glUniform1i(L(p_sharp, "u_src"), 0);
			glUniform1f(L(p_sharp, "u_amount"), h.sharpen);
			glUniform1f(L(p_sharp, "u_restore"), 0);
			fs_pass();
			g_output = t_out.tex[0];
		}
	} else g_hist_valid = false;
	g_prev_cam = pc;
	g_prev_valid = true;
	glDepthMask(GL_TRUE);
}

GLuint hd_output() { return g_output; }
void hd_end_frame() {}

// test dumps: the result, and the G-buffer as pictures
void hd_dump(const char* path)
{
	auto save = [&](GLuint tex, int w, int h, const char* suffix, int mode) { // mode: 1 normal, 2 depth, 3 upright rows
		std::vector<float> px((size_t)w * 4); // a row at a time: a whole one is up to 280 MB
		std::vector<uint8_t> out((size_t)w * h * 4);
		for (int y = 0; y < h; y++) {
			glGetTextureSubImage(tex, 0, 0, mode == 3 ? y : h - 1 - y, 0, w, 1, 1, GL_RGBA, GL_FLOAT, (GLsizei)(px.size() * 4), px.data());
			for (int x = 0; x < w; x++) {
				const float* s = &px[(size_t)x * 4];
				uint8_t* d = &out[((size_t)y * w + x) * 4];
				float v[3] = { s[0], s[1], s[2] };
				if (mode == 1) for (float& c : v) c = c * 0.5f + 0.5f; // normal
				if (mode == 2) { v[0] = v[1] = s[0] > 0 ? fmodf(s[0] / 2000.f, 1.f) : 0; v[2] = s[1] / 9.f; } // depth, class
				for (int k = 0; k < 3; k++) d[k] = (uint8_t)std::clamp(v[k] * 255.f + 0.5f, 0.f, 255.f);
				d[3] = 255;
			}
		}
		std::string p = path;
		if (suffix) p.insert(p.size() - 4, suffix);
		stbi_write_png(p.c_str(), w, h, 4, out.data(), w * 4);
		logf("hd: saved %s %dx%d, %s", suffix ? suffix : "", w, h, r_memory_left().c_str());
	};
	save(g_output, g_scene.w, g_scene.h, nullptr, 0);
	if (g_scene.w * g_scene.h > 10000000) return logf("hd: too large for the other layers"); // the driver keeps a copy of each one read back: ten at 4K fill the 2 GB
	save(g_scene.tex[0], g_scene.w, g_scene.h, "_game", 0);
	save(g_scene.tex[2], g_scene.w, g_scene.h, "_normal", 1);
	save(g_scene.tex[4], g_scene.w, g_scene.h, "_depth", 2);
	if (t_ao.tex[0]) save(t_ao.tex[0], t_ao.w, t_ao.h, "_ao", 0);
	if (t_shaft.tex[0]) save(t_shaft.tex[0], t_shaft.w, t_shaft.h, "_shafts", 0);
	if (t_guide.tex[1]) { // motion vectors, raw (upright, render px, y down)
		std::vector<float> mv((size_t)t_guide.w * t_guide.h * 2);
		glGetTextureImage(t_guide.tex[1], 0, GL_RG, GL_FLOAT, (GLsizei)(mv.size() * 4), mv.data());
		std::string p = path;
		p.replace(p.size() - 4, 4, "_motion.raw");
		if (FILE* f = fopen(p.c_str(), "wb")) fwrite(mv.data(), 4, mv.size(), f), fclose(f);
	}
	if (g_rt_out[0]) {
		save(g_rt_out[0], t_fx.w, t_fx.h, "_rtsun", 3);
		save(g_rt_out[1], t_fx.w, t_fx.h, "_rtgi", 3);
		save(g_rt_out[2], t_fx.w, t_fx.h, "_rtrefl", 3);
	}
	int per_class[10] = {};
	for (uint8_t t : g_tags) per_class[t < 10 ? t : 0]++;
	logf("hd: dumped %s (+ G-buffer); %zu lights, %zu cards, shadow map %s, ray tracing %s, anti-aliasing %s, poprt: %s; draws by class "
	     "%d none %d terrain %d object %d sprite %d water %d glow %d sky %d shadow %d translucent %d ui3d", path, g_lights.size(), g_cards.size(),
		g_shadow_ok ? "on" : "off", g_rt_out[0] ? "on" : "off", g_aa, rt_status(), per_class[0], per_class[1], per_class[2], per_class[3],
		per_class[4], per_class[5], per_class[6], per_class[7], per_class[8], per_class[9]);
}
