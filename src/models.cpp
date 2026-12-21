// The game's 3D models (buildings, trees, stone heads, rocks, totems), smoothed.
//
// The models are a few dozen flat faces each. Every frame, each object triangle the game draws is put back into view
// space (from its screen position and 1/w), and the vertices it shares with its neighbours (bit-identical: the game
// projects each model point once) are welded across all the frame's object draws. Each corner gets a normal averaged
// over its smoothing group: the faces around it joined across gentle edges; sharper edges (walls, roofs on walls, fence
// posts) stay creases. The triangle is then drawn as a tessellated patch: Phong tessellation (Boubekeur & Alexa 2008)
// bends it toward the tangent planes of its corners, so rounded shapes get round silhouettes, and the normal is
// interpolated for smooth shading. Creases stay straight; a smooth edge bends by its two ends' normals alone, the same
// from either side, so the surface has no cracks. Shadows and the ray tracer get the same surface.
#include "hd.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>

namespace {
struct V { float x, y, z; };
inline V operator-(V a, V b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
inline V operator+(V a, V b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
inline V operator*(V a, float s) { return { a.x * s, a.y * s, a.z * s }; }
inline float dot(V a, V b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline V cross(V a, V b) { return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
inline V unit(V a)
{
	float l = sqrtf(dot(a, a));
	return l > 1e-20f ? a * (1 / l) : V{ 0, 0, 0 };
}
}

static const float CREASE = 0.62f; // cos of the largest angle between faces smoothed over (~52 degrees)

static std::vector<float> g_nrm;     // per vertex of the frame: its group's normal xyz, w = 1 if the edge to the triangle's next vertex is smooth
static std::vector<uint8_t> g_curved; // per command: has a triangle that bends
static bool g_on;
static float g_cam[4];
static int g_vw = 1, g_vh = 1; // game resolution (the projection's pixels)
static GLuint g_nrm_vbo, p_model, p_model_shadow;
static size_t g_nrm_size;

static V view_of(const TLV& v)
{
	float z = 1.f / v.rhw;
	return { (v.x - g_cam[0]) * z / g_cam[2], (g_cam[1] - v.y) * z / g_cam[3], z };
}

// does the edge a-b bend (same test on both triangles that share it: it depends on the edge alone)
static bool edge_bends(V a, V b, V na, V nb)
{
	V d = b - a;
	return fabsf(dot(d, na)) + fabsf(dot(d, nb)) > 2e-3f * sqrtf(dot(d, d));
}

void models_prepare(const std::vector<DrawCmd>& cmds, const std::vector<TLV>& vs, const std::vector<uint8_t>& tags, int vw, int vh)
{
	const ProjCamera& pc = proj_camera();
	g_vw = std::max(vw, 1), g_vh = std::max(vh, 1);
	g_on = cfg.hd.on && cfg.hd.smooth_models && pc.valid && pc.fx > 0 && pc.fy > 0;
	g_curved.assign(cmds.size(), 0);
	if (!g_on) return;
	g_cam[0] = pc.cx + pc.ox, g_cam[1] = pc.cy + pc.oy, g_cam[2] = pc.fx, g_cam[3] = pc.fy;
	g_nrm.assign(vs.size() * 4, 0.f);

	// the object triangles (first vertex of each), welded points
	std::vector<uint32_t> tris, tri_cmd;
	for (size_t i = 0; i < cmds.size() && i < tags.size(); i++)
		if (tags[i] == DC_OBJECT && cmds[i].kind == CMD_TRIS)
			for (uint32_t k = cmds[i].first; k + 3 <= cmds[i].first + cmds[i].count; k += 3) tris.push_back(k), tri_cmd.push_back((uint32_t)i);
	if (tris.empty()) return;
	struct Key {
		uint32_t x, y, w;
		bool operator==(const Key& o) const { return x == o.x && y == o.y && w == o.w; }
	};
	struct KeyHash {
		size_t operator()(const Key& k) const { return (k.x * 73856093u) ^ (k.y * 19349663u) ^ (k.w * 83492791u); }
	};
	std::unordered_map<Key, uint32_t, KeyHash> ids;
	ids.reserve(tris.size() * 2);
	std::vector<uint32_t> vid(tris.size() * 3);
	std::vector<V> face(tris.size()), pos(tris.size() * 3);
	for (size_t t = 0; t < tris.size(); t++) {
		for (int j = 0; j < 3; j++) {
			const TLV& v = vs[tris[t] + j];
			Key k;
			memcpy(&k.x, &v.x, 4), memcpy(&k.y, &v.y, 4), memcpy(&k.w, &v.rhw, 4);
			vid[t * 3 + j] = ids.emplace(k, (uint32_t)ids.size()).first->second;
			pos[t * 3 + j] = view_of(v);
		}
		face[t] = cross(pos[t * 3 + 1] - pos[t * 3], pos[t * 3 + 2] - pos[t * 3]); // area-weighted
	}
	// corners around each point
	std::vector<uint32_t> start(ids.size() + 1, 0), around(tris.size() * 3);
	for (uint32_t id : vid) start[id + 1]++;
	for (size_t i = 1; i < start.size(); i++) start[i] += start[i - 1];
	{
		std::vector<uint32_t> fill(start.begin(), start.end() - 1);
		for (uint32_t c = 0; c < vid.size(); c++) around[fill[vid[c]]++] = c;
	}
	auto corner_of = [&](uint32_t t, uint32_t id) -> int {
		for (int j = 0; j < 3; j++)
			if (vid[t * 3 + j] == id) return (int)(t * 3 + j);
		return -1;
	};
	// Smoothing groups. An edge is smooth when exactly two triangles share it and meet gently; the corners on either
	// side of a smooth edge are joined, at both its ends. A group's corners share one normal, so both triangles on a
	// smooth edge see the same normals at its ends: the bent edge is the same curve from either side.
	std::vector<uint32_t> up(vid.size());
	for (uint32_t c = 0; c < up.size(); c++) up[c] = c;
	auto root = [&](uint32_t c) {
		while (up[c] != c) c = up[c] = up[up[c]];
		return c;
	};
	std::vector<uint8_t> smooth(vid.size(), 0); // per corner: the edge to the triangle's next corner
	uint32_t smooth_edges = 0;
	for (uint32_t t = 0; t < tris.size(); t++)
		for (int j = 0; j < 3; j++) {
			uint32_t c0 = t * 3 + j, c1 = t * 3 + (j + 1) % 3, a = vid[c0], b = vid[c1];
			int other = -1, count = 0;
			for (uint32_t q = start[a]; q < start[a + 1]; q++) {
				uint32_t t2 = around[q] / 3;
				if (t2 == t || corner_of(t2, b) < 0) continue;
				other = (int)t2, count++;
			}
			if (count != 1 || dot(unit(face[t]), unit(face[other])) <= CREASE) continue;
			smooth[c0] = 1, smooth_edges++;
			up[root(c0)] = root((uint32_t)corner_of(other, a));
			up[root(c1)] = root((uint32_t)corner_of(other, b));
		}
	std::vector<V> sum(vid.size(), V{ 0, 0, 0 });
	for (uint32_t c = 0; c < vid.size(); c++) sum[root(c)] = sum[root(c)] + face[c / 3]; // area-weighted
	uint32_t curved = 0;
	for (uint32_t t = 0; t < tris.size(); t++) {
		bool bends = false;
		V f = unit(face[t]);
		for (int j = 0; j < 3; j++) {
			uint32_t c0 = t * 3 + j, c1 = t * 3 + (j + 1) % 3;
			V n0 = unit(sum[root(c0)]), n1 = unit(sum[root(c1)]);
			if (dot(n0, n0) < 0.5f) n0 = f;
			float* o = &g_nrm[(size_t)(tris[t] + j) * 4];
			o[0] = n0.x, o[1] = n0.y, o[2] = n0.z, o[3] = smooth[c0];
			bends |= smooth[c0] && edge_bends(pos[c0], pos[c1], n0, n1);
			bends |= dot(n0, f) < 0.9995f; // shaded smooth at least
		}
		if (bends && !g_curved[tri_cmd[t]]) g_curved[tri_cmd[t]] = 1, curved++;
	}
	LOGONCE("models: %u triangles, %u points, %u smooth edges, %u of the draws smoothed", (unsigned)tris.size(), (unsigned)ids.size(), smooth_edges / 2, curved);
}

// ---------------------------------------------------------------- GPU
static const char* MODEL_VS = R"(#version 460 core
layout(location = 0) in vec4 a_pos;
layout(location = 1) in vec4 a_col;
layout(location = 2) in vec4 a_spec;
layout(location = 3) in vec2 a_uv;
layout(location = 4) in vec4 a_n; // corner normal (view space), w: the edge to the next vertex is smooth
layout(location = 1) uniform vec4 u_cam;
out V { vec3 e; vec4 n; vec2 scr; vec4 col; vec4 spec; vec2 uv; float key; } o;
void main()
{
	float w = 1.0 / a_pos.w;
	o.e = vec3((a_pos.x - u_cam.x) * w / u_cam.z, (u_cam.y - a_pos.y) * w / u_cam.w, w);
	o.n = a_n;
	o.scr = a_pos.xy;
	o.col = a_col, o.spec = a_spec, o.uv = a_uv, o.key = a_pos.z;
}
)";
static const char* MODEL_TCS = R"(#version 460 core
layout(vertices = 3) out;
in V { vec3 e; vec4 n; vec2 scr; vec4 col; vec4 spec; vec2 uv; float key; } i[];
out V { vec3 e; vec4 n; vec2 scr; vec4 col; vec4 spec; vec2 uv; float key; } o[];
uniform vec4 u_tess; // x: game px per segment, y: most segments
bool bends(int a, int b) // the same test as models.cpp edge_bends
{
	vec3 d = i[b].e - i[a].e;
	return i[a].n.w > 0.5 && abs(dot(d, i[a].n.xyz)) + abs(dot(d, i[b].n.xyz)) > 2e-3 * length(d);
}
float lvl(int a, int b) { return bends(a, b) ? clamp(distance(i[a].scr, i[b].scr) / u_tess.x, 1.0, u_tess.y) : 1.0; }
void main()
{
#define I gl_InvocationID
	o[I].e = i[I].e, o[I].n = i[I].n, o[I].scr = i[I].scr, o[I].col = i[I].col, o[I].spec = i[I].spec, o[I].uv = i[I].uv, o[I].key = i[I].key;
	if (I == 0) {
		float a = lvl(1, 2), b = lvl(2, 0), c = lvl(0, 1);
		gl_TessLevelOuter[0] = a, gl_TessLevelOuter[1] = b, gl_TessLevelOuter[2] = c;
		gl_TessLevelInner[0] = max(a, max(b, c));
	}
}
)";
static const char* MODEL_TES = R"(
layout(triangles, fractional_odd_spacing, ccw) in;
in V { vec3 e; vec4 n; vec2 scr; vec4 col; vec4 spec; vec2 uv; float key; } i[];
uniform float u_shape; // 0 flat .. 1 full Phong
#ifdef SHADOW
uniform mat4 u_lmat;
out vec2 v_uv;
#else
layout(location = 0) uniform vec4 u_screen;
layout(location = 1) uniform vec4 u_cam;
layout(location = 2) uniform vec2 u_jitter;
out vec4 v_col;
flat out vec4 v_colf;
out vec4 v_spec;
flat out vec4 v_specf;
out vec2 v_uv;
out vec4 v_view;
out vec3 v_nrm;
#endif
vec3 toPlane(vec3 p, int k) { return p - dot(p - i[k].e, i[k].n.xyz) * i[k].n.xyz; }
void main()
{
	vec3 b = gl_TessCoord;
	vec3 p = i[0].e * b.x + i[1].e * b.y + i[2].e * b.z;
	vec3 q = toPlane(p, 0) * b.x + toPlane(p, 1) * b.y + toPlane(p, 2) * b.z;
	// how much it bends: on each edge its own flag alone (creases straight, smooth edges bent the same from both
	// sides), blended inside. Edge 0-1 is where b.z = 0, 1-2 b.x, 2-0 b.y.
	float w01 = b.x * b.y, w12 = b.y * b.z, w20 = b.z * b.x, d = w01 + w12 + w20;
	float f = d > 1e-12 ? u_shape * (i[0].n.w * w01 + i[1].n.w * w12 + i[2].n.w * w20) / d : 0.0;
	vec3 e = mix(p, q, f);
#ifdef SHADOW
	gl_Position = u_lmat * vec4(e, 1.0);
	v_uv = i[0].uv * b.x + i[1].uv * b.y + i[2].uv * b.z;
#else
	vec2 s = vec2(u_cam.x + u_cam.z * e.x / e.z, u_cam.y - u_cam.w * e.y / e.z) + 0.5;
	vec2 ndc = vec2(s.x * u_screen.z * 2.0 - 1.0, 1.0 - s.y * u_screen.w * 2.0);
	gl_Position = vec4((ndc + u_jitter) * e.z, i[0].key * e.z, e.z);
	v_col = i[0].col * b.x + i[1].col * b.y + i[2].col * b.z;
	v_spec = i[0].spec * b.x + i[1].spec * b.y + i[2].spec * b.z;
	v_colf = i[2].col, v_specf = i[2].spec; // the plain draws' flat colour: GL's last vertex
	v_uv = i[0].uv * b.x + i[1].uv * b.y + i[2].uv * b.z;
	v_view = vec4(e, 1.0);
	v_nrm = i[0].n.xyz * b.x + i[1].n.xyz * b.y + i[2].n.xyz * b.z;
#endif
}
)";
static const char* MODEL_SHADOW_FS = R"(#version 460 core
in vec2 v_uv;
uniform sampler2D u_tex;
uniform int u_alpha;
void main()
{
	if (u_alpha != 0 && texture(u_tex, v_uv).a < 0.5) discard;
}
)";

static bool init_gpu()
{
	static int state; // 0 not tried, 1 ok, 2 failed
	if (state) return state == 1;
	std::string head = "#version 460 core\n";
	p_model = gl_program("models", { { GL_VERTEX_SHADER, MODEL_VS },
	                                 { GL_TESS_CONTROL_SHADER, MODEL_TCS },
	                                 { GL_TESS_EVALUATION_SHADER, head + MODEL_TES },
	                                 { GL_FRAGMENT_SHADER, r_game_fs("#define SMOOTHN\n") } });
	p_model_shadow = gl_program("model shadows", { { GL_VERTEX_SHADER, MODEL_VS },
	                                               { GL_TESS_CONTROL_SHADER, MODEL_TCS },
	                                               { GL_TESS_EVALUATION_SHADER, head + "#define SHADOW\n" + MODEL_TES },
	                                               { GL_FRAGMENT_SHADER, MODEL_SHADOW_FS } });
	glCreateBuffers(1, &g_nrm_vbo);
	state = p_model && p_model_shadow ? 1 : 2;
	logf("models: programs %s", state == 1 ? "ok" : "FAILED");
	return state == 1;
}

// the normals next to the frame's vertices (attribute 4 of the game's vertex array, only while these programs draw)
static void bind_normals(bool on)
{
	GLuint vao = r_vao();
	if (on) {
		glVertexArrayVertexBuffer(vao, 1, g_nrm_vbo, 0, 16);
		glVertexArrayAttribFormat(vao, 4, 4, GL_FLOAT, GL_FALSE, 0);
		glVertexArrayAttribBinding(vao, 4, 1);
		glEnableVertexArrayAttrib(vao, 4);
	} else
		glDisableVertexArrayAttrib(vao, 4);
}

static void set_common(GLuint p)
{
	int vw = g_vw, vh = g_vh;
	glUseProgram(p);
	glUniform4fv(1, 1, g_hd_cam);
	if (p == p_model) glUniform4f(0, (float)vw, (float)vh, 1.f / vw, 1.f / vh), glUniform2fv(2, 1, g_hd_jitter);
	glUniform1f(glGetUniformLocation(p, "u_shape"), std::clamp(cfg.hd.model_smoothness, 0.f, 1.f));
	float px = std::max(cfg.hd.tess_detail, 2.f) * vw / std::max(g_scene.w, 1);
	glUniform4f(glGetUniformLocation(p, "u_tess"), px, 16, 0, 0);
}

static uint32_t g_upload_frame = ~0u;

static bool ready(const DrawCmd& c)
{
	if (!g_on || g_curved.empty()) return false;
	size_t i = &c - r_cmds().data();
	if (i >= g_curved.size() || !g_curved[i] || !init_gpu()) return false;
	if (g_upload_frame != r_frameno()) { // once per frame, at the first bending draw
		g_upload_frame = r_frameno();
		size_t bytes = g_nrm.size() * sizeof(float);
		if (bytes > g_nrm_size) {
			g_nrm_size = bytes * 2;
			glNamedBufferData(g_nrm_vbo, g_nrm_size, nullptr, GL_STREAM_DRAW);
		}
		glNamedBufferSubData(g_nrm_vbo, 0, bytes, g_nrm.data());
	}
	return true;
}

bool models_draw_hook(const DrawCmd& c, int tag, bool& rebind)
{
	if (tag != DC_OBJECT || c.kind != CMD_TRIS || !ready(c)) return false;
	set_common(p_model);
	apply_state(c.st, tag);
	bind_normals(true);
	glBindVertexArray(r_vao());
	glPatchParameteri(GL_PATCH_VERTICES, 3);
	glDrawArrays(GL_PATCHES, c.first, c.count);
	bind_normals(false);
	rebind = true;
	return true;
}

bool models_draw_shadow(const DrawCmd& c, const float* lmat, bool alpha)
{
	if (c.kind != CMD_TRIS || !ready(c)) return false;
	set_common(p_model_shadow);
	glUniformMatrix4fv(glGetUniformLocation(p_model_shadow, "u_lmat"), 1, GL_FALSE, lmat);
	glUniform1i(glGetUniformLocation(p_model_shadow, "u_tex"), 0);
	glUniform1i(glGetUniformLocation(p_model_shadow, "u_alpha"), alpha);
	bind_normals(true);
	glBindVertexArray(r_vao());
	glPatchParameteri(GL_PATCH_VERTICES, 3);
	glDrawArrays(GL_PATCHES, c.first, c.count);
	bind_normals(false);
	return true;
}

// the ray tracer: a model triangle as n x n triangles on the same surface (or itself, if it doesn't bend)
int models_rt_triangle(uint32_t first, int n, float* out, int max_tris)
{
	if (!g_on || (size_t)(first + 3) * 4 > g_nrm.size() || max_tris < 1) return 0;
	const auto& vs = r_verts();
	V e[3], nn[3];
	bool sm[3], bend = false;
	for (int j = 0; j < 3; j++) {
		e[j] = view_of(vs[first + j]);
		const float* o = &g_nrm[(size_t)(first + j) * 4];
		nn[j] = { o[0], o[1], o[2] }, sm[j] = o[3] > 0.5f;
	}
	V f = unit(cross(e[1] - e[0], e[2] - e[0]));
	for (int j = 0; j < 3; j++) bend |= dot(nn[j], nn[j]) > 0.5f && fabsf(dot(f, nn[j])) < 0.9995f;
	if (!bend) n = 1;
	float shape = std::clamp(cfg.hd.model_smoothness, 0.f, 1.f);
	auto at = [&](int a, int b, float* o) {
		float w0 = a / float(n), w1 = b / float(n), w2 = 1 - w0 - w1;
		V p = e[0] * w0 + e[1] * w1 + e[2] * w2, q = { 0, 0, 0 };
		float w[3] = { w0, w1, w2 };
		for (int k = 0; k < 3; k++) q = q + (p - nn[k] * dot(p - e[k], nn[k])) * w[k];
		float d = w0 * w1 + w1 * w2 + w2 * w0; // as the TES
		float s = d > 1e-12f ? shape * (sm[0] * w0 * w1 + sm[1] * w1 * w2 + sm[2] * w2 * w0) / d : 0.f;
		V r = p + (q - p) * s;
		o[0] = r.x, o[1] = r.y, o[2] = r.z;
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
