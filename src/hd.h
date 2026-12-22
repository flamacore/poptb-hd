// HD pipeline interface (hd.cpp) and the renderer pieces it uses (render.cpp).
#pragma once
#include "pophd.h"
#include <array>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

struct Target {
	GLuint fbo = 0, tex[8] = {}, depth = 0;
	GLenum fmt[8] = {}, depth_fmt = 0;
	int n = 0, w = 0, h = 0;
	void resize(int w, int h);
};
extern Target g_scene, g_final;

// render.cpp
GLuint gl_shader(const char* name, const char* vs, const char* fs);
std::string r_game_fs(const std::string& defines); // the G-buffer fragment shader, with defines (TESS: on the smooth landscape)
void r_bind_game();                                // the game's program and vertices again (after another program drew)
void quad(GLuint prog, float x, float y, float w, float h, bool fbo_source);
void r_draw_cmds(int vw, int vh, size_t from, size_t to);
const std::vector<DrawCmd>& r_cmds();
const std::vector<TLV>& r_verts();
GLuint r_texture(Surface* s);
void apply_state(const RState& st, int tag);
void r_dump_target(const char* path, Target& t);
uint32_t r_frameno();
std::string r_memory_left();
GLuint r_vao(); // the frame's vertices (TLV layout), valid after r_draw_cmds

// what a draw is, for lighting (written to the normal target's w)
enum DrawClass {
	DC_NONE = 0,
	DC_TERRAIN = 1, // the landscape
	DC_OBJECT = 2,  // opaque 3D models (buildings, trees, rocks)
	DC_SPRITE = 3,  // cut-out billboards (people, trees drawn as sprites)
	DC_WATER = 4,
	DC_GLOW = 5,    // additive effects: spells, fire, sparks
	DC_SKY = 6,     // sky, sun, horizon
	DC_SHADOW = 7,  // the game's own blob/projected shadows
	DC_TRANSLUCENT = 8,
	DC_UI3D = 9,    // 3D drawn after the world (UI)
};

// hd.cpp
void hd_init();
void hd_prepare(const std::vector<DrawCmd>& cmds, std::vector<TLV>& v, int vw, int vh); // before the upload: classify, adjust geometry
int hd_classify(const DrawCmd& c, const TLV* v);
void hd_sun_view(float out[3]); // toward the sun, view space (the geometry pass shades relief against it)
bool hd_force_linear();
void hd_render_scene(int vw, int vh);
GLuint hd_output();
void hd_dump(const char* path);
void hd_end_frame();
void hd_forget_texture(Surface* s);
void hd_texture_pixels(Surface* s, const uint32_t* rgba, int w, int h); // a texture was (re)converted: RGBA8 pixels

// rt_bridge.cpp: poprt.exe (64-bit helper: DLSS, DXR ray tracing)
#include "../poprt/poprt_shared.h"
const char* rt_status();
bool rt_ready(int w, int h, int fw, int fh); // the helper runs with images of these sizes (render, effects): asks for them
bool rt_traces();                            // it can ray trace (DXR 1.1)
PoprtGeometry& rt_geometry();                // where this frame's triangles go (before rt_trace)
bool rt_trace(GLuint guide_fbo, GLuint fx_fbo, const PoprtTrace& t, bool reset, GLuint out[3]);
bool rt_present(GLuint color_fbo, GLuint guide_fbo, GLuint target_fbo, float jx, float jy, bool reset, bool dlss5, const float nr[9]);

// render.cpp: game shader uniforms hd sets before r_draw_cmds
extern float g_hd_cam[4];    // cx, cy, fx, fy (game px, record offset included)
extern float g_hd_jitter[2]; // NDC

// terrain.cpp: the landscape on a smooth tessellated surface, the new sea
void terrain_prepare(const std::vector<DrawCmd>& cmds, std::vector<TLV>& vs, std::vector<uint8_t>& tags,
                     std::array<float, 4> (*tex_avg)(Surface*, float, float, float, float));
void terrain_gpu_frame(int vw, int vh, int sw, bool lit);
bool terrain_tess_active();
bool terrain_ocean_active();
const float* terrain_sea_tint(); // rgb
bool terrain_draw_hook(size_t i, const DrawCmd& c, int tag, bool& rebind); // true: drawn (or dropped) here
void terrain_draw_end();
void terrain_draw_shadow(const DrawCmd& c, const float* lmat);
int terrain_rt_triangle(const TLV* v, int n, float* out, int max_tris);
GLuint gl_program(const char* name, std::initializer_list<std::pair<GLenum, std::string>> stages); // any stages

// waves.cpp: the sea's small waves, an FFT ocean on the GPU
bool fft_waves_update(double time, float amp);
void fft_waves_bind(GLuint prog, int unit); // the program in use: textures on unit, unit + 1
extern const char* FFT_WAVES_GLSL;

// clarity.cpp: model textures redrawn sharp at 4x
const int CLARITY_SCALE = 4;
bool clarity_wanted(const Surface* s);
bool clarity_fits(const std::vector<uint32_t>& px); // a model's texture by its pixels too (and the shaders work)
void clarity_draw(std::vector<uint32_t> px, GLuint out);
void people_prepare(const std::vector<DrawCmd>& cmds, std::vector<TLV>& vs, const std::vector<uint8_t>& tags); // people too; adds vertices
bool people_draw_hook(size_t i, const DrawCmd& c, int tag); // true: drawn here

// models.cpp: the game's 3D models smoothed (Phong tessellation on welded vertex normals, creases kept)
void models_prepare(const std::vector<DrawCmd>& cmds, const std::vector<TLV>& vs, const std::vector<uint8_t>& tags, int vw, int vh);
bool models_draw_hook(const DrawCmd& c, int tag, bool& rebind); // true: drawn here
bool models_draw_shadow(const DrawCmd& c, const float* lmat, bool alpha);
int models_rt_triangle(uint32_t first, int n, float* out, int max_tris); // view space, 9 floats each; 0: not smoothed
