// The sea's small waves: an FFT ocean (Tessendorf 2001), as Crest and HDRP's water do it.
//
// Three cascades of 256 x 256 waves each, tiles of 449, 112 and 28 game units (30 units to the metre). Each tile fits a
// whole number of times around the map (a torus of 32768 units), so the sea has no seam, and the three sizes share no
// period short of the whole map, so nothing visibly repeats. Each cascade carries one band of a JONSWAP wind-sea
// spectrum (a 6 m/s wind, cos^2s spreading) below the 12 long Gerstner waves that move the surface (terrain.cpp): 449
// to 56 units, 56 to 14, and 14 down. Each frame the spectrum is turned in time (deep-water dispersion, frequencies
// rounded so the sea loops seamlessly every hour), and inverse FFTs give the surface slopes, the horizontal-displacement
// derivatives (where Gerstner-like chop would fold: whitecaps). The sea samples them stochastically tiled.
// The slopes are stored with their squares and mip-mapped: far away, the averaged slope flattens and its variance
// becomes roughness (LEAN mapping), so the sea turns into a sun glade instead of shimmering stripes.
#include "hd.h"
#include <cmath>
#include <vector>

namespace {
const int FN = 256, FC = 3;
const float FLEN[FC] = { 32768.f / 73, 32768.f / 293, 32768.f / 1171 }; // 448.9, 111.8, 27.98
const float BAND[FC + 1] = { 1e9f, 56.f, 14.f, 0.f };                    // wavelengths per cascade (game units)
const float FCELLS[FC] = { 109, 437, 1725 };                              // stochastic cells per map: 2/3 of a tile
const float LOOP = 3600.f;                                                // seconds: the sea repeats exactly after this
}

static GLuint t_h0, t_work, t_slope, t_aux, p_spec, p_fft, p_finish;
static bool g_ok;

static const char* SPECTRUM_CS = R"(#version 460 core
layout(local_size_x = 16, local_size_y = 16) in;
layout(rgba32f, binding = 0) uniform readonly image2DArray u_h0; // h0(k), conj h0(-k)
layout(rgba32f, binding = 1) uniform writeonly image2DArray u_out; // per cascade: (slope x + i slope z, Dxx + i Dzz), (Dxz + i h, 0)
uniform vec4 u_len;   // cascade tile sizes
uniform float u_loop; // time / loop period, 0..1
vec2 cm(vec2 a, vec2 b) { return vec2(a.x * b.x - a.y * b.y, a.x * b.y + a.y * b.x); }
void main()
{
	ivec3 id = ivec3(gl_GlobalInvocationID);
	int c = id.z;
	vec4 h0 = imageLoad(u_h0, id);
	ivec2 n = mix(id.xy, id.xy - 256, greaterThanEqual(id.xy, ivec2(128)));
	vec2 k = 6.2831853 * vec2(n) / u_len[c];
	float kl = length(k);
	// deep water, 30 units to the metre; whole cycles per loop
	float m = floor(sqrt(9.81 * 30.0 * kl) * 3600.0 / 6.2831853);
	float ph = 6.2831853 * fract(m * u_loop);
	vec2 e = vec2(cos(ph), sin(ph));
	vec2 H = cm(h0.xy, e) + cm(h0.zw, vec2(e.x, -e.y));
	vec2 iH = vec2(-H.y, H.x);
	float ik = kl > 0.0 ? 1.0 / kl : 0.0;
	vec2 c1 = k.x * iH - k.y * H;                      // slope x + i slope z
	vec2 c2 = k.x * k.x * ik * H + k.y * k.y * ik * iH; // dDx/dx + i dDz/dz
	vec2 c3 = k.x * k.y * ik * H + iH;                  // dDx/dz + i height
	imageStore(u_out, ivec3(id.xy, c * 2), vec4(c1, c2));
	imageStore(u_out, ivec3(id.xy, c * 2 + 1), vec4(c3, 0.0, 0.0));
}
)";

// inverse FFT of 256 along rows or columns, two complex numbers per texel; Stockham radix 2 in shared memory
static const char* FFT_CS = R"(#version 460 core
layout(local_size_x = 128) in;
layout(rgba32f, binding = 1) uniform image2DArray u_img;
uniform int u_vertical;
shared vec4 s[2][256];
vec4 cm(vec4 a, vec2 w) { return vec4(a.x * w.x - a.y * w.y, a.x * w.y + a.y * w.x, a.z * w.x - a.w * w.y, a.z * w.y + a.w * w.x); }
ivec3 at(int i) { return u_vertical != 0 ? ivec3(gl_WorkGroupID.y, i, gl_WorkGroupID.z) : ivec3(i, gl_WorkGroupID.y, gl_WorkGroupID.z); }
void main()
{
	int j = int(gl_LocalInvocationID.x);
	s[0][j] = imageLoad(u_img, at(j));
	s[0][j + 128] = imageLoad(u_img, at(j + 128));
	memoryBarrierShared();
	barrier();
	int src = 0;
	for (int ns = 1; ns < 256; ns <<= 1) {
		int k = j & (ns - 1);
		float a = 3.14159265 * float(k) / float(ns);
		vec4 v0 = s[src][j], v1 = cm(s[src][j + 128], vec2(cos(a), sin(a)));
		int d = (j - k) * 2 + k;
		s[src ^ 1][d] = v0 + v1;
		s[src ^ 1][d + ns] = v0 - v1;
		src ^= 1;
		memoryBarrierShared();
		barrier();
	}
	imageStore(u_img, at(j), s[src][j]);
	imageStore(u_img, at(j + 128), s[src][j + 128]);
}
)";

// the transformed fields -> what the sea samples: slopes and their squares; the chop's derivatives
static const char* FINISH_CS = R"(#version 460 core
layout(local_size_x = 16, local_size_y = 16) in;
layout(rgba32f, binding = 1) uniform readonly image2DArray u_in;
layout(rgba16f, binding = 2) uniform writeonly image2DArray u_slope; // sx, sz, sx^2, sz^2
layout(rgba16f, binding = 3) uniform writeonly image2DArray u_aux;   // Dxx, Dzz, Dxz
uniform vec4 u_amp; // per cascade
void main()
{
	ivec3 id = ivec3(gl_GlobalInvocationID);
	int c = id.z;
	vec4 a = imageLoad(u_in, ivec3(id.xy, c * 2)) * u_amp[c];
	vec4 b = imageLoad(u_in, ivec3(id.xy, c * 2 + 1)) * u_amp[c];
	imageStore(u_slope, id, vec4(a.xy, a.xy * a.xy));
	imageStore(u_aux, id, vec4(a.zw, b.x, 0.0));
}
)";

// the sea's fragment shader samples these
const char* FFT_WAVES_GLSL = R"(
uniform sampler2DArray u_fslope;
uniform sampler2DArray u_faux;
uniform vec4 u_finv;  // 1 / tile size per cascade; w: 1 if the waves are there
uniform vec4 u_fcell; // stochastic cells per map, per cascade
vec3 pcg3(uvec3 x)
{
	x = x * 1664525u + 1013904223u;
	x.x += x.y * x.z, x.y += x.z * x.x, x.z += x.x * x.y;
	x ^= x >> 16u;
	x.x += x.y * x.z, x.y += x.z * x.x, x.z += x.x * x.y;
	return vec3(x) * (1.0 / 4294967295.0);
}
// One cascade, tiled stochastically (Heitz & Neyret 2018). The map is cut into triangles whose corners each show the
// tile shifted and turned at random; the three are blended over w / |w|, which keeps a Gaussian field's statistics (the
// waves are one), so the blends are as rough as the rest and the tile's period never shows. The cells fit the map a
// whole number of times: no seam where the world wraps. Gradients come from the map position, so the mip level doesn't
// jump where a pixel's neighbours fall in another triangle.
void cascade(int c, vec2 p, vec2 dx, vec2 dy, inout vec2 slope, inout float var, inout vec3 chop)
{
	float n = u_fcell[c];
	vec2 st = p * (n / 32768.0), id = floor(st), f = fract(st);
	vec2 v[3];
	vec3 w;
	if (f.x + f.y < 1.0) v[0] = id, v[1] = id + vec2(1, 0), v[2] = id + vec2(0, 1), w = vec3(1.0 - f.x - f.y, f.x, f.y);
	else v[0] = id + vec2(1, 1), v[1] = id + vec2(0, 1), v[2] = id + vec2(1, 0), w = vec3(f.x + f.y - 1.0, 1.0 - f.x, 1.0 - f.y);
	w = w * w * w;
	w /= w.x + w.y + w.z;
	float norm = inversesqrt(dot(w, w));
	vec2 s = vec2(0.0);
	vec3 d = vec3(0.0);
	for (int k = 0; k < 3; k++) {
		vec3 h = pcg3(uvec3(ivec3(mod(v[k], n), c)));
		float a = (h.z - 0.5) * 0.8, ca = cos(a), sa = sin(a);
		mat2 R = mat2(ca, sa, -sa, ca);
		vec3 uvw = vec3(R * (p * u_finv[c]) + h.xy, float(c));
		vec2 gx = R * (dx * u_finv[c]), gy = R * (dy * u_finv[c]);
		vec4 A = textureGrad(u_fslope, uvw, gx, gy), B = textureGrad(u_faux, uvw, gx, gy);
		// back into the map's frame: the slope turns with the tile (R^T), the chop tensor as R^T D R
		s += w[k] * (transpose(R) * A.xy);
		var += w[k] * (max(A.z - A.x * A.x, 0.0) + max(A.w - A.y * A.y, 0.0));
		float cc = ca * ca, ss = sa * sa, cs = ca * sa;
		d += w[k] * vec3(cc * B.x + 2.0 * cs * B.z + ss * B.y, ss * B.x - 2.0 * cs * B.z + cc * B.y, -cs * B.x + (cc - ss) * B.z + cs * B.y);
	}
	slope += s * norm;
	chop += d * norm;
}
// at world position p (game units; dx, dy: its screen derivatives): summed slope, its unresolved variance, the chop's
// derivatives (Dxx, Dzz, Dxz)
void fftWaves(vec2 p, vec2 dx, vec2 dy, out vec2 slope, out float var, out vec3 chop)
{
	slope = vec2(0.0), var = 0.0, chop = vec3(0.0);
	for (int c = 0; c < 3; c++) cascade(c, p, dx, dy, slope, var, chop);
}
)";

static bool init()
{
	static int state;
	if (state) return state == 1;
	state = 2;
	p_spec = gl_program("ocean spectrum", { { GL_COMPUTE_SHADER, SPECTRUM_CS } });
	p_fft = gl_program("ocean fft", { { GL_COMPUTE_SHADER, FFT_CS } });
	p_finish = gl_program("ocean finish", { { GL_COMPUTE_SHADER, FINISH_CS } });
	if (!p_spec || !p_fft || !p_finish) return false;

	// the initial spectrum h0(k), the same every run
	std::vector<float> h0((size_t)FC * FN * FN * 4), amp2((size_t)FC * FN * FN * 2);
	uint32_t seed = 0x2545f491u;
	auto rnd = [&] { seed ^= seed << 13, seed ^= seed >> 17, seed ^= seed << 5; return ((seed & 0xffffff) + 0.5f) / 16777216.f; };
	const float PI = 3.14159265f, G = 9.81f, U = 6.f, FETCH = 50000.f, GAMMA = 3.3f, WIND = 0.6f, SPREAD = 5.f;
	const float alpha = 0.076f * powf(U * U / (FETCH * G), 0.22f), wp = 22.f * powf(G * G / (U * FETCH), 1.f / 3);
	float norm = 0; // cos^2s spreading, normalized over the circle
	for (int i = 0; i < 720; i++) norm += powf(fabsf(cosf((i + 0.5f) / 720 * PI - PI / 2)), 2 * SPREAD) * (2 * PI / 720);
	float mss[FC] = {};
	for (int c = 0; c < FC; c++) {
		float dk = 2 * PI / FLEN[c];
		for (int v = 0; v < FN; v++)
			for (int u = 0; u < FN; u++) {
				float g1 = sqrtf(-2 * logf(rnd())) * cosf(2 * PI * rnd()), g2 = sqrtf(-2 * logf(rnd())) * cosf(2 * PI * rnd());
				int nx = u < FN / 2 ? u : u - FN, nz = v < FN / 2 ? v : v - FN;
				float kx = nx * dk, kz = nz * dk, k = sqrtf(kx * kx + kz * kz), lambda = k > 0 ? 2 * PI / k : 1e9f;
				float a = 0;
				if (k > 0 && nx != -FN / 2 && nz != -FN / 2 && lambda < BAND[c] && lambda >= BAND[c + 1]) {
					float km = k * 30, w = sqrtf(G * km); // per metre
					float sigma = w <= wp ? 0.07f : 0.09f;
					float r = expf(-(w - wp) * (w - wp) / (2 * sigma * sigma * wp * wp));
					float sw = alpha * G * G / powf(w, 5) * expf(-1.25f * powf(wp / w, 4)) * powf(GAMMA, r);
					float sk = sw * G / (2 * w);                               // per unit wavenumber
					float th = atan2f(kz, kx) - WIND;
					float d = 0.85f * powf(fabsf(cosf(th / 2)), 2 * SPREAD) / norm + 0.15f / (2 * PI);
					float s = sk * d / km;                                      // per unit area of wavenumber
					a = sqrtf(2 * s * (dk * 30) * (dk * 30)) * 30;              // metres -> game units
					mss[c] += a * a * k * k * 0.5f;
				}
				size_t i = (((size_t)c * FN + v) * FN + u);
				amp2[i * 2] = g1 * a / sqrtf(2.f), amp2[i * 2 + 1] = g2 * a / sqrtf(2.f);
			}
		for (int v = 0; v < FN; v++)
			for (int u = 0; u < FN; u++) {
				size_t i = (((size_t)c * FN + v) * FN + u), j = (((size_t)c * FN + (FN - v) % FN) * FN + (FN - u) % FN);
				h0[i * 4] = amp2[i * 2], h0[i * 4 + 1] = amp2[i * 2 + 1];
				h0[i * 4 + 2] = amp2[j * 2], h0[i * 4 + 3] = -amp2[j * 2 + 1];
			}
	}
	logf("waves: rms slope per cascade %.3f %.3f %.3f", sqrtf(mss[0]), sqrtf(mss[1]), sqrtf(mss[2]));
	glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &t_h0);
	glTextureStorage3D(t_h0, 1, GL_RGBA32F, FN, FN, FC);
	glTextureSubImage3D(t_h0, 0, 0, 0, 0, FN, FN, FC, GL_RGBA, GL_FLOAT, h0.data());
	glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &t_work);
	glTextureStorage3D(t_work, 1, GL_RGBA32F, FN, FN, FC * 2);
	int levels = 9; // 256 .. 1
	for (GLuint* t : { &t_slope, &t_aux }) {
		glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, t);
		glTextureStorage3D(*t, levels, GL_RGBA16F, FN, FN, FC);
		glTextureParameteri(*t, GL_TEXTURE_WRAP_S, GL_REPEAT);
		glTextureParameteri(*t, GL_TEXTURE_WRAP_T, GL_REPEAT);
		glTextureParameteri(*t, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
		glTextureParameteri(*t, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTextureParameterf(*t, GL_TEXTURE_MAX_ANISOTROPY, 16.f);
	}
	state = 1;
	return true;
}

// the frame's waves: false if they can't be made (the sea then has only its long waves)
bool fft_waves_update(double time, float amp)
{
	if (!init()) return false;
	glUseProgram(p_spec);
	glUniform4f(glGetUniformLocation(p_spec, "u_len"), FLEN[0], FLEN[1], FLEN[2], 0);
	glUniform1f(glGetUniformLocation(p_spec, "u_loop"), (float)(fmod(time, LOOP) / LOOP));
	glBindImageTexture(0, t_h0, 0, GL_TRUE, 0, GL_READ_ONLY, GL_RGBA32F);
	glBindImageTexture(1, t_work, 0, GL_TRUE, 0, GL_READ_WRITE, GL_RGBA32F);
	glDispatchCompute(FN / 16, FN / 16, FC);
	glUseProgram(p_fft);
	for (int vertical = 0; vertical < 2; vertical++) {
		glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
		glUniform1i(glGetUniformLocation(p_fft, "u_vertical"), vertical);
		glDispatchCompute(1, FN, FC * 2);
	}
	glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
	glUseProgram(p_finish);
	glUniform4f(glGetUniformLocation(p_finish, "u_len"), FLEN[0], FLEN[1], FLEN[2], 0);
	glUniform4f(glGetUniformLocation(p_finish, "u_amp"), amp * 0.75f, amp * 0.7f, amp * 0.45f, 0); // the finest least: they only crinkle
	glBindImageTexture(2, t_slope, 0, GL_TRUE, 0, GL_WRITE_ONLY, GL_RGBA16F);
	glBindImageTexture(3, t_aux, 0, GL_TRUE, 0, GL_WRITE_ONLY, GL_RGBA16F);
	glDispatchCompute(FN / 16, FN / 16, FC);
	glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT);
	glGenerateTextureMipmap(t_slope);
	glGenerateTextureMipmap(t_aux);
	g_ok = true;
	return true;
}

// for the sea's program (current): the textures on units unit and unit + 1
void fft_waves_bind(GLuint prog, int unit)
{
	glBindTextureUnit(unit, t_slope);
	glBindTextureUnit(unit + 1, t_aux);
	glUniform1i(glGetUniformLocation(prog, "u_fslope"), unit);
	glUniform1i(glGetUniformLocation(prog, "u_faux"), unit + 1);
	glUniform4f(glGetUniformLocation(prog, "u_finv"), 1 / FLEN[0], 1 / FLEN[1], 1 / FLEN[2], g_ok ? 1.f : 0.f);
	glUniform4f(glGetUniformLocation(prog, "u_fcell"), FCELLS[0], FCELLS[1], FCELLS[2], 0);
}
