// poptb-hd: DirectDraw + Direct3D 2 (DX5) for Populous: The Beginning, rendered with OpenGL 4.6.
// The game hands us screen-space (pre-transformed) triangles; we record the whole frame and render it at present time,
// so the world can be lit, shadowed and anti-aliased at the monitor's resolution while the game's own 2D layer
// (its UI, drawn on the CPU) is scaled on top.
#pragma once
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define DIRECTDRAW_VERSION 0x0700
#define DIRECT3D_VERSION 0x0700
#define GLEW_STATIC
#include <windows.h>
#include <ddraw.h>
#include <d3d.h>
#include <GL/glew.h>
#include <GL/wglew.h>
#include <cstdint>
#include <cstdio>
#include <vector>
#include <string>

void logf(const char* fmt, ...);
#define LOGONCE(...) do { static int n_ = 0; if (n_++ < 3) logf(__VA_ARGS__); } while (0)

struct Config {
	// display
	int fullscreen = 1;     // 1 borderless at the monitor's resolution, 0 window
	int window_w = 1600, window_h = 900;
	int vsync = 1;
	float ui_scale = 0;     // 0 auto: the gameplay resolution is monitor / ui_scale (the interface grows with it)
	int game_w = 0, game_h = 0; // gameplay resolution, overriding ui_scale
	int ui_filter = 1;      // 0 nearest, 1 sharp bilinear
	float render_scale = 1; // 3D resolution relative to the window
	int aniso = 16;
	int frame_limit = 0;    // draw rate cap; 0: the monitor's refresh rate (the game's own default is 40, max 60)
	int keep_aspect = 1;    // 4:3 game modes are pillarboxed
	int mouse_absolute = 1; // the game's cursor follows the Windows cursor (else: raw mouse deltas, as the game did)
	float zoom_out = 3;     // mouse wheel zoom: how far out it goes (times the game's camera distance; 1: no wheel zoom)
	struct HD {
		int on = 1;                 // master switch: off draws the game's own image only
		float sun = 1.0f;           // sunlight shaping (shadows, relief) strength
		float sun_elevation = 40;   // degrees above the horizon
		float sun_azimuth = 330;    // degrees, on the map (shadows stay put as the camera turns)
		int shadows = 2;            // sun shadow map: 0 off, 1 2048, 2 4096
		float shadow_strength = 0.6f;
		float shadow_softness = 1.0f;
		float shadow_distance = 5;  // shadows reach this many times the nearest depth
		float ao = 0.8f;            // ambient occlusion strength
		float ao_radius = 220;      // game units
		float lights = 1.0f;        // point lights from fire and spells
		float bloom = 0.35f;
		float shafts = 0.5f;        // volumetric sunlight in the air (shadowed by the shadow map)
		float haze = 0.3f;          // distance haze
		float exposure = 1.0f, contrast = 1.06f, saturation = 1.1f;
		float dof = 1.0f;           // depth of field: the lens' opening (0 off); focus follows the middle of the screen
		int taa = 1;
		float sharpen = 0.3f;
		int smooth_sprites = 1;     // bilinear people and effects (the game drew them point-sampled)
		// the world (terrain.cpp)
		int terrain_tess = 1;       // the landscape on a smooth tessellated surface (people and buildings follow it)
		float tess_detail = 6;      // window pixels per tessellated segment (smaller: finer)
		int land_paint = 1;         // the landscape's colours worked out per pixel, as the game paints its cells (needs terrain_tess)
		float land_detail = 0.5f;   // a finer octave of the game's own ground detail on top
		float land_materials = 1.0f; // coded ground: sand, growth, rock, paths, snow, wet shore (shapes, light and dark, gloss)
		int ocean = 1;              // the new sea: waves, refraction, foam, reflections
		float wave_height = 1.0f;
		float water_clarity = 1.0f; // how far you see into the water
		float foam = 1.0f;
		int smooth_models = 1;      // rounded models: Phong tessellation on smoothed normals, sharp edges kept
		float model_smoothness = 0.75f;
		int sharp_models = 1;       // building and object textures redrawn sharp at 4x (clarity.cpp)
		int sharp_people = 1;       // people and other sprites too
		float relief = 1.0f;        // bumps from the textures' brightness (normals): the landscape
		float relief_models = 0.8f; // and models
		// poprt.exe (DXR GPU): ray tracing of the frame's triangles
		int rt = 1;
		int rt_shadows = 1;         // sun shadows over the whole view (with the shadow map near)
		int rt_ao = 1;              // traced ambient occlusion (with the screen-space one)
		float rt_gi = 1.0f;         // sunlight bounced off what's around
		float rt_reflections = 0.6f; // on the water
		float rt_ao_radius = 500;   // game units
		int rt_rays = 2;            // per pixel and frame, for AO and bounce
		float rt_scale = 0.5f;      // tracing resolution relative to the 3D
		// DLSS through poprt.exe (NVIDIA RTX; the player puts nvngx_dlss.dll / nvngx_dlssnr.dll in the game folder)
		int dlss = 1;               // DLAA instead of TAA when available
		int dlss5 = 0;              // DLSS 5 neural rendering model on the result (unofficial)
		float nr_strength = 1.17f, nr_colour = 1.0f, nr_guard = 4.872f; // how much of its picture, its colour too, brightening cap
		int nr_style = 1, nr_preset = 2;                                 // 0 default, 1 natural, 2 cinematic; model preset 0..3
		float nr_intensity = 1.532f, nr_structure = 1.84f, nr_tone = 1.989f;
		int nr_scale = 77;          // the model's working resolution (%)
		int debug = 0;              // 1 normals, 2 depth, 3 AO, 4 sun shadow, 5 lights, 6 traced sun, 7 traced AO, 8 bounce, 9 reflections
	} hd;
	// test harness (env POPHD_TEST): hidden window, dumps frames, exits
	int test_frames = 0;
	std::vector<int> dump_frames;
	std::vector<std::pair<int, int>> keys; // POPHD_KEYS=frame:vk,... posted to the hidden window
	std::string dir; // game folder, with trailing backslash
};
extern Config cfg;
void load_config();
void save_config(); // poptb-hd.ini, every key
// menu.cpp: settings menu (Ctrl+O)
bool menu_wndproc(HWND h, UINT m, WPARAM w, LPARAM l, LRESULT& ret); // true: the menu took the message
void menu_frame(int ww, int wh);                                     // draws it (when open) into the bound framebuffer
void menu_test_open(int tab);                                        // test harness: open it on a tab

// ---------------------------------------------------------------- DirectDraw objects
struct Surface;
struct DDraw;

struct Palette : IDirectDrawPalette {
	LONG ref = 1;
	PALETTEENTRY e[256] = {};
	DWORD caps = 0;
	uint32_t serial = 1; // bumps on every change (textures re-convert)
	STDMETHOD(QueryInterface)(REFIID, void**);
	STDMETHOD_(ULONG, AddRef)();
	STDMETHOD_(ULONG, Release)();
	STDMETHOD(GetCaps)(LPDWORD);
	STDMETHOD(GetEntries)(DWORD, DWORD, DWORD, LPPALETTEENTRY);
	STDMETHOD(Initialize)(LPDIRECTDRAW, DWORD, LPPALETTEENTRY);
	STDMETHOD(SetEntries)(DWORD, DWORD, DWORD, LPPALETTEENTRY);
};

struct Clipper : IDirectDrawClipper {
	LONG ref = 1;
	HWND hwnd = 0;
	STDMETHOD(QueryInterface)(REFIID, void**);
	STDMETHOD_(ULONG, AddRef)();
	STDMETHOD_(ULONG, Release)();
	STDMETHOD(GetClipList)(LPRECT, LPRGNDATA, LPDWORD);
	STDMETHOD(GetHWnd)(HWND*);
	STDMETHOD(Initialize)(LPDIRECTDRAW, DWORD);
	STDMETHOD(IsClipListChanged)(BOOL*);
	STDMETHOD(SetClipList)(LPRGNDATA, DWORD);
	STDMETHOD(SetHWnd)(DWORD, HWND);
};

// One face per interface version; all share the IDirectDrawSurface4 vtable layout (v1..v3 are prefixes of it).
struct SurfFace : IDirectDrawSurface4 {
	Surface* s;
	int ver;
	STDMETHOD(QueryInterface)(REFIID, void**);
	STDMETHOD_(ULONG, AddRef)();
	STDMETHOD_(ULONG, Release)();
	STDMETHOD(AddAttachedSurface)(LPDIRECTDRAWSURFACE4);
	STDMETHOD(AddOverlayDirtyRect)(LPRECT);
	STDMETHOD(Blt)(LPRECT, LPDIRECTDRAWSURFACE4, LPRECT, DWORD, LPDDBLTFX);
	STDMETHOD(BltBatch)(LPDDBLTBATCH, DWORD, DWORD);
	STDMETHOD(BltFast)(DWORD, DWORD, LPDIRECTDRAWSURFACE4, LPRECT, DWORD);
	STDMETHOD(DeleteAttachedSurface)(DWORD, LPDIRECTDRAWSURFACE4);
	STDMETHOD(EnumAttachedSurfaces)(LPVOID, LPDDENUMSURFACESCALLBACK2);
	STDMETHOD(EnumOverlayZOrders)(DWORD, LPVOID, LPDDENUMSURFACESCALLBACK2);
	STDMETHOD(Flip)(LPDIRECTDRAWSURFACE4, DWORD);
	STDMETHOD(GetAttachedSurface)(LPDDSCAPS2, LPDIRECTDRAWSURFACE4*);
	STDMETHOD(GetBltStatus)(DWORD);
	STDMETHOD(GetCaps)(LPDDSCAPS2);
	STDMETHOD(GetClipper)(LPDIRECTDRAWCLIPPER*);
	STDMETHOD(GetColorKey)(DWORD, LPDDCOLORKEY);
	STDMETHOD(GetDC)(HDC*);
	STDMETHOD(GetFlipStatus)(DWORD);
	STDMETHOD(GetOverlayPosition)(LPLONG, LPLONG);
	STDMETHOD(GetPalette)(LPDIRECTDRAWPALETTE*);
	STDMETHOD(GetPixelFormat)(LPDDPIXELFORMAT);
	STDMETHOD(GetSurfaceDesc)(LPDDSURFACEDESC2);
	STDMETHOD(Initialize)(LPDIRECTDRAW, LPDDSURFACEDESC2);
	STDMETHOD(IsLost)();
	STDMETHOD(Lock)(LPRECT, LPDDSURFACEDESC2, DWORD, HANDLE);
	STDMETHOD(ReleaseDC)(HDC);
	STDMETHOD(Restore)();
	STDMETHOD(SetClipper)(LPDIRECTDRAWCLIPPER);
	STDMETHOD(SetColorKey)(DWORD, LPDDCOLORKEY);
	STDMETHOD(SetOverlayPosition)(LONG, LONG);
	STDMETHOD(SetPalette)(LPDIRECTDRAWPALETTE);
	STDMETHOD(Unlock)(LPRECT);
	STDMETHOD(UpdateOverlay)(LPRECT, LPDIRECTDRAWSURFACE4, LPRECT, DWORD, LPDDOVERLAYFX);
	STDMETHOD(UpdateOverlayDisplay)(DWORD);
	STDMETHOD(UpdateOverlayZOrder)(DWORD, LPDIRECTDRAWSURFACE4);
	STDMETHOD(GetDDInterface)(LPVOID*);
	STDMETHOD(PageLock)(DWORD);
	STDMETHOD(PageUnlock)(DWORD);
	STDMETHOD(SetSurfaceDesc)(LPDDSURFACEDESC2, DWORD);
	STDMETHOD(SetPrivateData)(REFGUID, LPVOID, DWORD, DWORD);
	STDMETHOD(GetPrivateData)(REFGUID, LPVOID, LPDWORD);
	STDMETHOD(FreePrivateData)(REFGUID);
	STDMETHOD(GetUniquenessValue)(LPDWORD);
	STDMETHOD(ChangeUniquenessValue)();
};

struct Tex1Face : IDirect3DTexture {
	Surface* s;
	STDMETHOD(QueryInterface)(REFIID, void**);
	STDMETHOD_(ULONG, AddRef)();
	STDMETHOD_(ULONG, Release)();
	STDMETHOD(Initialize)(LPDIRECT3DDEVICE, LPDIRECTDRAWSURFACE);
	STDMETHOD(GetHandle)(LPDIRECT3DDEVICE, LPD3DTEXTUREHANDLE);
	STDMETHOD(PaletteChanged)(DWORD, DWORD);
	STDMETHOD(Load)(LPDIRECT3DTEXTURE);
	STDMETHOD(Unload)();
};
struct Tex2Face : IDirect3DTexture2 {
	Surface* s;
	STDMETHOD(QueryInterface)(REFIID, void**);
	STDMETHOD_(ULONG, AddRef)();
	STDMETHOD_(ULONG, Release)();
	STDMETHOD(GetHandle)(LPDIRECT3DDEVICE2, LPD3DTEXTUREHANDLE);
	STDMETHOD(PaletteChanged)(DWORD, DWORD);
	STDMETHOD(Load)(LPDIRECT3DTEXTURE2);
};
struct GammaFace : IDirectDrawGammaControl {
	Surface* s;
	STDMETHOD(QueryInterface)(REFIID, void**);
	STDMETHOD_(ULONG, AddRef)();
	STDMETHOD_(ULONG, Release)();
	STDMETHOD(GetGammaRamp)(DWORD, LPDDGAMMARAMP);
	STDMETHOD(SetGammaRamp)(DWORD, LPDDGAMMARAMP);
};

enum PixFmt { PF_P8, PF_565, PF_555, PF_1555, PF_4444, PF_8888, PF_X888, PF_Z16, PF_Z32 };
int pf_bpp(PixFmt f);
PixFmt pf_from_ddpf(const DDPIXELFORMAT& p);
void pf_to_ddpf(PixFmt f, DDPIXELFORMAT& p);

struct Surface {
	LONG ref = 1;
	DDraw* dd = nullptr;
	DDSURFACEDESC2 desc = {}; // dwWidth, dwHeight, lPitch, ddpfPixelFormat, ddsCaps
	int w = 0, h = 0, pitch = 0;
	PixFmt fmt = PF_565;
	std::vector<uint8_t> mem;
	Palette* pal = nullptr;
	bool has_ck = false;
	DDCOLORKEY ck = {};
	Clipper* clipper = nullptr;
	Surface* back = nullptr;    // next in the flip chain
	Surface* zbuf = nullptr;    // attached z-buffer
	Surface* chain_owner = nullptr; // implicit back buffers belong to their primary
	bool primary = false, backbuffer = false, texture = false, zbuffer = false;
	int locks = 0;
	// texture
	GLuint gltex = 0;
	bool dirty = true;
	uint32_t pal_serial = 0;
	int gl_scale = 1;       // gltex's size over the texture's
	bool sharp = false;     // clarity_wanted() when it was converted
	bool tex_alpha = false; // the texture has an alpha channel (or a colour key)
	DWORD handle = 0;       // D3D texture handle
	// GDI
	HDC dc = 0;
	HBITMAP dib = 0, olddib = 0;
	void* dibbits = nullptr;
	uint32_t uniq = 1;
	SurfFace f[4];
	Tex1Face t1;
	Tex2Face t2;
	GammaFace g;

	Surface();
	~Surface();
	void alloc();
	IUnknown* face(int ver) { return (IUnknown*)&f[ver - 1]; }
	uint8_t* row(int y) { return mem.data() + (size_t)y * pitch; }
};
Surface* surf_of(void* face); // any face pointer -> surface (nullptr if not ours)

struct D3D2;
struct DDraw {
	LONG ref = 1;
	HWND hwnd = 0;
	DWORD coop = 0;
	int mode_w = 640, mode_h = 480, mode_bpp = 16; // the display mode the game thinks it has
	Surface* primary = nullptr;
	D3D2* d3d = nullptr;
	void* face1; // IDirectDraw (custom vtable)
	struct Face : IDirectDraw4 {
		DDraw* d;
		int ver;
		STDMETHOD(QueryInterface)(REFIID, void**);
		STDMETHOD_(ULONG, AddRef)();
		STDMETHOD_(ULONG, Release)();
		STDMETHOD(Compact)();
		STDMETHOD(CreateClipper)(DWORD, LPDIRECTDRAWCLIPPER*, IUnknown*);
		STDMETHOD(CreatePalette)(DWORD, LPPALETTEENTRY, LPDIRECTDRAWPALETTE*, IUnknown*);
		STDMETHOD(CreateSurface)(LPDDSURFACEDESC2, LPDIRECTDRAWSURFACE4*, IUnknown*);
		STDMETHOD(DuplicateSurface)(LPDIRECTDRAWSURFACE4, LPDIRECTDRAWSURFACE4*);
		STDMETHOD(EnumDisplayModes)(DWORD, LPDDSURFACEDESC2, LPVOID, LPDDENUMMODESCALLBACK2);
		STDMETHOD(EnumSurfaces)(DWORD, LPDDSURFACEDESC2, LPVOID, LPDDENUMSURFACESCALLBACK2);
		STDMETHOD(FlipToGDISurface)();
		STDMETHOD(GetCaps)(LPDDCAPS, LPDDCAPS);
		STDMETHOD(GetDisplayMode)(LPDDSURFACEDESC2);
		STDMETHOD(GetFourCCCodes)(LPDWORD, LPDWORD);
		STDMETHOD(GetGDISurface)(LPDIRECTDRAWSURFACE4*);
		STDMETHOD(GetMonitorFrequency)(LPDWORD);
		STDMETHOD(GetScanLine)(LPDWORD);
		STDMETHOD(GetVerticalBlankStatus)(LPBOOL);
		STDMETHOD(Initialize)(GUID*);
		STDMETHOD(RestoreDisplayMode)();
		STDMETHOD(SetCooperativeLevel)(HWND, DWORD);
		STDMETHOD(SetDisplayMode)(DWORD, DWORD, DWORD, DWORD, DWORD);
		STDMETHOD(WaitForVerticalBlank)(DWORD, HANDLE);
		STDMETHOD(GetAvailableVidMem)(LPDDSCAPS2, LPDWORD, LPDWORD);
		STDMETHOD(GetSurfaceFromDC)(HDC, LPDIRECTDRAWSURFACE4*);
		STDMETHOD(RestoreAllSurfaces)();
		STDMETHOD(TestCooperativeLevel)();
		STDMETHOD(GetDeviceIdentifier)(LPDDDEVICEIDENTIFIER, DWORD);
	} f[3]; // ver 1 (custom vtable), 2, 4
	IUnknown* face(int ver) { return (IUnknown*)&f[ver == 4 ? 2 : ver - 1]; }
	DDraw();
};
extern DDraw* g_dd;

// ---------------------------------------------------------------- frame recording (render.cpp)
struct TLV { float x, y, z, rhw; uint32_t c, s; float u, v; };
static_assert(sizeof(TLV) == 32, "D3DTLVERTEX");

struct RState {
	Surface* tex = nullptr;
	uint32_t blend_on = 0, src = D3DBLEND_ONE, dst = D3DBLEND_ZERO;
	uint32_t zenable = 1, zwrite = 1, zfunc = D3DCMP_LESSEQUAL;
	uint32_t atest = 0, afunc = D3DCMP_ALWAYS, aref = 0;
	uint32_t ckey = 0, mapblend = D3DTBLEND_MODULATE, shade = D3DSHADE_GOURAUD, cull = D3DCULL_CCW;
	uint32_t spec = 0, fog = 0, fogcolor = 0, fogtable = D3DFOG_NONE;
	float fogstart = 0, fogend = 1, fogdensity = 1;
	uint32_t address = D3DTADDRESS_WRAP, mag = D3DFILTER_NEAREST, min = D3DFILTER_NEAREST;
	uint32_t zbias = 0;
};

enum CmdKind { CMD_TRIS, CMD_LINES, CMD_POINTS, CMD_CLEAR };
struct DrawCmd {
	CmdKind kind;
	uint32_t first, count;
	RState st;
	// clear
	DWORD clear_flags;
	uint32_t clear_color;
	float clear_z;
	RECT rect;
};

// renderer interface
void r_set_window(HWND hwnd);
void r_draw(CmdKind kind, const RState& st, const TLV* v, uint32_t n, const WORD* idx, uint32_t ni, D3DPRIMITIVETYPE pt);
void r_clear(DWORD flags, uint32_t color, float z, const RECT* r, int nrects, bool sentinel = true);
void r_present(Surface* back);   // the game flipped / blitted to the primary
void r_set_gamma(const DDGAMMARAMP* ramp);
void r_release_texture(Surface* s);
void tex_forget(Surface* s);
DWORD tex_handle_for(Surface* s); // a D3D texture handle for a surface of ours
bool r_frame_has_3d();
void r_first_draw_hook();      // a 3D draw starts this frame (clears the 2D layer under the viewport)
extern RECT g_viewport;        // D3D viewport in game pixels
extern const uint16_t SENTINEL16;

// proj.cpp: the game's 3D projection, replaced (sub-pixel screen positions, eye-space positions for the renderer)
struct ProjVert {
	float eye[3];    // eye space, game units: x right, y up (curved planet included), z forward
	int32_t rel[3];  // the point before the camera rotation (camera-relative world: x, height, z)
};
struct ProjCamera {
	bool valid;
	float fx, fy, cx, cy; // screen = (cx + fx * x / z, cy - fy * y / z), game pixels
	float rot[9];         // world -> eye rotation
	float near_, curve;
	float ox, oy;         // record offset the game added to the screen positions of the 3D pass
	float zoom;           // the wheel's camera distance over the game's
	uint16_t pivot_x, pivot_z; // the point the camera turns about, on the map (2 units per game unit, wraps)
	uint32_t frame;       // bumps once per built frame
};
void proj_init();
// terrain.cpp, from the projection: the map at the frame's start; things on the ground onto the smooth landscape
void terrain_frame_begin(uint16_t pivot_x, uint16_t pivot_z);
bool terrain_lifting();
int32_t terrain_lift(int32_t ix, int32_t ih, int32_t iz);
void patch(uintptr_t at, std::initializer_list<uint8_t> bytes); // game.cpp: write code bytes
void* detour(uintptr_t at, void* to, int len);                // game.cpp: jmp hook, returns the trampoline
void gameplay_res(int& w, int& h);
void proj_frame();
void proj_zoom(float notches); // mouse wheel: + in, - out
void proj_drag(float dx, float dy); // middle-button drag (mouse counts): turn and tilt the camera
const ProjCamera& proj_camera();
bool proj_far_texture(const Surface* s); // the far landscape's texture (the whole map in one)
size_t proj_count();

// dinput.cpp
bool r_client_to_game(int cx, int cy, int& gx, int& gy); // window client pixel -> game pixel (last shown frame)
bool r_game_to_client(int gx, int gy, int& cx, int& cy);
RECT r_display_rect();                                   // the game's picture in the window, client pixels
void input_init(void** iat_slot_DirectInputCreateA);
void input_frame(int frame);
void input_block(bool on);
extern bool g_input_blocked;

// game.cpp
void game_init();
bool game_known();      // the D3DPopTB.exe this was built against (1.01, Nov 1998): address patches are safe
void game_frame();      // once per presented frame
void game_window(HWND hwnd);  // the game's window: style it, place it
void monitor_size(int& w, int& h);
