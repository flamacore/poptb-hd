// Settings menu (Ctrl+O): Dear ImGui over the finished frame. While it is open the game gets no input
// (input_block) and the menu takes the window's mouse and keyboard messages. Save writes poptb-hd.ini.
#include "hd.h"
#include "imgui.h"
#include <algorithm>
#include "imgui_impl_opengl3.h"
#include "imgui_impl_win32.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);
void save_config();

static bool g_open, g_ready;
static int g_test_tab = -1; // test harness: the tab to show
static HWND g_menu_hwnd;
static float g_ui = 1; // menu scale (the window's height over 1080)

bool menu_open() { return g_open; }

static void set_open(bool on)
{
	if (g_open == on) return;
	g_open = on;
	input_block(on);
}

// from the game's window procedure: true = the message was the menu's
bool menu_wndproc(HWND h, UINT m, WPARAM w, LPARAM l, LRESULT& ret)
{
	g_menu_hwnd = h;
	if (m == WM_KEYDOWN && w == 'O' && (GetKeyState(VK_CONTROL) & 0x8000) && (GetKeyState(VK_SHIFT) & 0x8000)) {
		cfg.hd.on = !cfg.hd.on; // HD on and off at a keystroke, to compare (the ini keeps its own value until Save)
		logf("hd: %s (ctrl+shift+o)", cfg.hd.on ? "on" : "off");
		ret = 0;
		return true;
	}
	if (m == WM_KEYDOWN && w == 'O' && (GetKeyState(VK_CONTROL) & 0x8000)) {
		set_open(!g_open);
		ret = 0;
		return true;
	}
	if (m == WM_KEYDOWN && w == VK_ESCAPE && g_open) {
		set_open(false);
		ret = 0;
		return true;
	}
	if ((m == WM_ACTIVATEAPP && !w) || (m == WM_ACTIVATE && LOWORD(w) == WA_INACTIVE)) set_open(false); // alt-tab closes it
	if (m == WM_MOUSEWHEEL && !g_open) {
		proj_zoom((short)HIWORD(w) / (float)WHEEL_DELTA);
		ret = 0;
		return true;
	}
	if (!g_open || !g_ready) return false;
	ret = ImGui_ImplWin32_WndProcHandler(h, m, w, l);
	bool input = (m >= WM_MOUSEFIRST && m <= WM_MOUSELAST) || (m >= WM_KEYFIRST && m <= WM_KEYLAST) || m == WM_SETCURSOR || m == WM_INPUT;
	if (m == WM_SETCURSOR && !ret) return false;
	if (input && m != WM_SETCURSOR) ret = 0;
	return input;
}

static void init(int wh)
{
	ImGui::CreateContext();
	ImGuiIO& io = ImGui::GetIO();
	io.IniFilename = nullptr; // no imgui.ini in the game folder
	io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
	g_ui = std::clamp(wh / 1080.f, 1.f, 4.f);
	char font[MAX_PATH];
	GetWindowsDirectoryA(font, MAX_PATH);
	strcat_s(font, "\\Fonts\\segoeui.ttf");
	if (GetFileAttributesA(font) == INVALID_FILE_ATTRIBUTES || !io.Fonts->AddFontFromFileTTF(font, 18 * g_ui)) {
		ImFontConfig fc;
		fc.SizePixels = 13 * g_ui;
		io.Fonts->AddFontDefault(&fc);
	}
	ImGui::StyleColorsDark();
	ImGuiStyle& st = ImGui::GetStyle();
	st.WindowRounding = st.FrameRounding = st.GrabRounding = st.TabRounding = 4;
	st.Colors[ImGuiCol_WindowBg].w = 0.94f;
	st.ScaleAllSizes(g_ui);
	ImGui_ImplWin32_Init(g_menu_hwnd);
	ImGui_ImplOpenGL3_Init("#version 410 core");
	g_ready = true;
	logf("menu: ImGui %s ready, scale %.2f", IMGUI_VERSION, g_ui);
}

// ---------------------------------------------------------------- widgets
static void tip(const char* t)
{
	if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) ImGui::SetTooltip("%s", t);
}
static void check(const char* label, int& v, const char* t = nullptr)
{
	bool b = v != 0;
	if (ImGui::Checkbox(label, &b)) v = b;
	if (t) tip(t);
}
static void slider(const char* label, float& v, float lo, float hi, const char* fmt = "%.2f", const char* t = nullptr)
{
	ImGui::SliderFloat(label, &v, lo, hi, fmt);
	if (t) tip(t);
}
static void islider(const char* label, int& v, int lo, int hi, const char* t = nullptr)
{
	ImGui::SliderInt(label, &v, lo, hi);
	if (t) tip(t);
}
static void combo(const char* label, int& v, const char* items, const char* t = nullptr)
{
	ImGui::Combo(label, &v, items);
	if (t) tip(t);
}
static void restart_note() { ImGui::SameLine(), ImGui::TextDisabled("(restart)"); }

static void tab_display()
{
	int fs = cfg.fullscreen;
	check("Fullscreen", cfg.fullscreen, "Borderless at the monitor's own resolution; off: a window of the size below");
	if (fs != cfg.fullscreen && g_menu_hwnd) game_window(g_menu_hwnd);
	if (!cfg.fullscreen) {
		ImGui::InputInt("Window width", &cfg.window_w, 0), cfg.window_w = std::clamp(cfg.window_w, 640, 16384);
		ImGui::InputInt("Window height", &cfg.window_h, 0), cfg.window_h = std::clamp(cfg.window_h, 480, 16384);
		if (ImGui::Button("Apply window size")) game_window(g_menu_hwnd);
	}
	check("Vsync", cfg.vsync);
	ImGui::SliderInt("Frame limit", &cfg.frame_limit, 0, 360, cfg.frame_limit ? "%d fps" : "monitor refresh rate");
	tip("Draw rate cap (the game's own was 40)");
	slider("Interface scale", cfg.ui_scale, 0, 4, cfg.ui_scale <= 0 ? "auto" : "%.2fx",
	       "How big the game's interface is drawn. Auto: 720 game lines whatever the monitor, as the interface was designed.\n"
	       "The gameplay resolution is the monitor's divided by this.");
	restart_note();
	combo("Interface filter", cfg.ui_filter, "Nearest\0Sharp bilinear\0", "How the game's 2D interface is scaled up");
	check("Keep 4:3 aspect for 4:3 modes", cfg.keep_aspect, "Menus and briefings are pillarboxed instead of stretched");
	slider("3D resolution", cfg.render_scale, 0.5f, 2, "%.2fx", "Relative to the window (above 1 = supersampling)");
	islider("Anisotropic filtering", cfg.aniso, 1, 16);
	restart_note();
	check("Windows cursor drives the game's cursor", cfg.mouse_absolute,
	      "The game moved its cursor by raw mouse motion, so speed changed with resolution.\nOn: it sits exactly under the Windows cursor.");
	restart_note();
	slider("Mouse wheel zoom out", cfg.zoom_out, 1, 4, cfg.zoom_out <= 1 ? "off" : "%.1fx",
	       "How far the mouse wheel pulls the camera back, times the game's own distance (it zooms in to half).\n"
	       "The game then draws as much of the world as the view shows; it stops by itself where its renderer\n"
	       "is full (about 3x). 1: no wheel zoom");
}

static void tab_lighting()
{
	auto& h = cfg.hd;
	slider("Sunlight", h.sun, 0, 3, "%.2f", "Up to 1: how much the sun shapes the picture (shadows, relief).\nPast 1: stronger sunlight on what it reaches.");
	slider("Sun elevation", h.sun_elevation, 5, 85, "%.0f deg");
	slider("Sun direction", h.sun_azimuth, 0, 360, "%.0f deg", "On the map: shadows stay put as the camera turns");
	ImGui::Separator();
	combo("Shadow map", h.shadows, "Off\0" "2048\0" "4096\0");
	slider("Shadow strength", h.shadow_strength, 0, 1);
	slider("Shadow softness", h.shadow_softness, 0, 4);
	slider("Shadow distance", h.shadow_distance, 1, 20, "%.1f", "How far the shadow map reaches (times the nearest depth)");
	ImGui::Separator();
	slider("Ambient occlusion", h.ao, 0, 2);
	slider("AO radius", h.ao_radius, 50, 1000, "%.0f");
	slider("Point lights", h.lights, 0, 3, "%.2f", "Light from fire, spells and glowing things");
	slider("Bloom", h.bloom, 0, 2);
	slider("Light shafts", h.shafts, 0, 2, "%.2f", "Sunlight through the air, shadowed by the shadow map");
	slider("Distance haze", h.haze, 0, 1);
	ImGui::Separator();
	slider("Exposure", h.exposure, 0.25f, 3);
	slider("Contrast", h.contrast, 0.5f, 1.5f);
	slider("Saturation", h.saturation, 0, 2);
	slider("Depth of field", h.dof, 0, 3, "%.2f", "A lens' blur away from what the middle of the screen shows (it focuses there by\nitself, like a camera). 0: off");
	check("Smooth sprites", h.smooth_sprites, "Bilinear people and effects (the game drew them point-sampled)");
}

static void tab_world()
{
	auto& h = cfg.hd;
	check("Smooth landscape", h.terrain_tess, "The landscape on a smooth tessellated surface instead of flat cells.\nPeople, buildings and trees stand on it.");
	ImGui::BeginDisabled(!h.terrain_tess);
	slider("Tessellation detail", h.tess_detail, 2, 24, "%.0f px", "Screen pixels per segment: smaller is finer");
	check("Sharp landscape", h.land_paint, "The ground's colours worked out for every screen pixel the way the game paints its cells,\ninstead of its 32 x 32 cell textures stretched over the screen");
	ImGui::BeginDisabled(!h.land_paint);
	slider("Ground fine detail", h.land_detail, 0, 1.5f, "%.2f", "A finer copy of the game's own ground detail on top.\n0: just the game's");
	slider("Ground materials", h.land_materials, 0, 2, "%.2f", "Coded ground under the game's colours: sand grain and ripples, wet shore, pebbles,\nblades of growth, rock plates and cracks, paths, snow drifts. Their bumps follow Landscape relief.\n0: off");
	ImGui::EndDisabled();
	ImGui::EndDisabled();
	ImGui::Separator();
	ImGui::BeginDisabled(!h.terrain_tess);
	check("New sea", h.ocean, h.terrain_tess ? "Waves, the sea bed through the water, foam, sky and traced reflections"
	                                         : "Needs Smooth landscape: its shore and sea bed are made of it");
	ImGui::EndDisabled();
	ImGui::BeginDisabled(!h.ocean || !h.terrain_tess);
	slider("Wave height", h.wave_height, 0, 3);
	slider("Water clarity", h.water_clarity, 0.2f, 3);
	slider("Foam", h.foam, 0, 2);
	ImGui::EndDisabled();
	ImGui::Separator();
	check("Smooth models", h.smooth_models, "Buildings, trees, stone heads and rocks rounded by tessellation.\nSharp edges (walls, roof edges, posts) stay sharp.");
	ImGui::BeginDisabled(!h.smooth_models);
	slider("Roundness", h.model_smoothness, 0, 1, "%.2f", "How far the faces bend toward the rounded shape");
	ImGui::EndDisabled();
	check("Sharp models", h.sharp_models, "Building and object textures redrawn at 4x from the game's own:\nfull colours, no dithering, crisp edges, fine grain");
	check("Sharp people", h.sharp_people, "The same for people and other sprites, in every tribe's colours");
	ImGui::Separator();
	slider("Landscape relief", h.relief, 0, 3, "%.2f", "Bumps in the light (normal mapping): on sharp ground from its own shapes,\notherwise from the textures' brightness.\n0: off");
	slider("Model relief", h.relief_models, 0, 3, "%.2f", "The same for buildings, trees, stone heads and rocks");
}

static void tab_rt()
{
	auto& h = cfg.hd;
	ImGui::TextWrapped("poprt: %s", rt_status());
	check("Ray tracing", h.rt, "DXR ray tracing of the frame's own triangles (NVIDIA RTX / any DXR 1.1 GPU), through poprt.exe");
	ImGui::BeginDisabled(!h.rt);
	check("Traced sun shadows", h.rt_shadows, "Over the whole view; the shadow map still sharpens the near ones");
	check("Traced ambient occlusion", h.rt_ao);
	slider("AO reach", h.rt_ao_radius, 100, 2000, "%.0f");
	slider("Bounce light", h.rt_gi, 0, 3, "%.2f", "Sunlight bounced off the ground and walls around");
	slider("Water reflections", h.rt_reflections, 0, 1);
	islider("Rays per pixel", h.rt_rays, 1, 8, "For AO and bounce, per frame (accumulated over frames)");
	slider("Tracing resolution", h.rt_scale, 0.25f, 1, "%.2fx", "Relative to the 3D resolution");
	ImGui::EndDisabled();
}

static void tab_aa()
{
	auto& h = cfg.hd;
	ImGui::TextWrapped("poprt: %s", rt_status());
	check("DLSS (DLAA)", h.dlss, "NVIDIA DLAA instead of TAA when available.\nNeeds nvngx_dlss.dll in the game folder (not included).");
	check("TAA", h.taa, "Temporal anti-aliasing when DLSS is off or unavailable");
	slider("Sharpen", h.sharpen, 0, 1);
	ImGui::Separator();
	check("DLSS 5 neural rendering", h.dlss5, "Runs NVIDIA's DLSS 5 model on the result (unofficial).\nNeeds nvngx_dlssnr.dll in the game folder (not included).");
	ImGui::BeginDisabled(!h.dlss5);
	slider("Strength", h.nr_strength, 0, 2);
	slider("Colour", h.nr_colour, 0, 2, "%.2f", "How much of the model's colour (0: only its detail)");
	slider("Brightening cap", h.nr_guard, 1, 8);
	combo("Style", h.nr_style, "Default\0Natural\0Cinematic\0");
	islider("Model preset", h.nr_preset, 0, 3);
	slider("Intensity", h.nr_intensity, 0, 3);
	slider("Structure", h.nr_structure, 0, 3);
	slider("Tone", h.nr_tone, 0, 3);
	islider("Model resolution %", h.nr_scale, 33, 100);
	ImGui::EndDisabled();
}

static void tab_debug()
{
	combo("View", cfg.hd.debug,
	      "Final picture\0Normals\0Depth\0Ambient occlusion\0Sun shadow\0Point lights\0Traced sun\0Traced AO\0Bounce light\0Reflections\0");
	ImGui::Text("Frame %u", r_frameno());
}

void menu_test_open(int tab) { g_open = true, g_test_tab = tab; }

void menu_frame(int ww, int wh)
{
	if (!g_menu_hwnd) g_menu_hwnd = g_dd ? g_dd->hwnd : nullptr;
	if (!g_open || !g_menu_hwnd) return;
	if (!g_ready) init(wh);
	ImGui_ImplOpenGL3_NewFrame();
	ImGui_ImplWin32_NewFrame();
	ImGui::GetIO().DisplaySize = ImVec2((float)ww, (float)wh); // what we draw into (the client rect, or the test size)
	ImGui::NewFrame();
	ImGui::SetNextWindowPos(ImVec2(ww * 0.5f, wh * 0.5f), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
	bool open = true;
	if (ImGui::Begin("Populous: The Beginning HD", &open, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize)) {
		ImGui::PushItemWidth(300 * g_ui);
		check("HD rendering", cfg.hd.on, "Master switch: off shows the game's own picture (at full resolution).\nCtrl+Shift+O switches it without the menu");
		ImGui::SameLine(0, 30 * g_ui);
		ImGui::TextDisabled("Ctrl+O / Esc closes");
		auto sel = [](int i) { return g_test_tab == i ? ImGuiTabItemFlags_SetSelected : 0; };
		if (ImGui::BeginTabBar("tabs")) {
			if (ImGui::BeginTabItem("Display", nullptr, sel(0))) tab_display(), ImGui::EndTabItem();
			ImGui::BeginDisabled(!cfg.hd.on);
			if (ImGui::BeginTabItem("Lighting", nullptr, sel(1))) tab_lighting(), ImGui::EndTabItem();
			if (ImGui::BeginTabItem("World", nullptr, sel(2))) tab_world(), ImGui::EndTabItem();
			if (ImGui::BeginTabItem("Ray tracing", nullptr, sel(3))) tab_rt(), ImGui::EndTabItem();
			if (ImGui::BeginTabItem("Anti-aliasing", nullptr, sel(4))) tab_aa(), ImGui::EndTabItem();
			if (ImGui::BeginTabItem("Debug", nullptr, sel(5))) tab_debug(), ImGui::EndTabItem();
			ImGui::EndDisabled();
			ImGui::EndTabBar();
		}
		ImGui::PopItemWidth();
		ImGui::Separator();
		if (ImGui::Button("Save")) save_config();
		tip("Writes poptb-hd.ini");
		ImGui::SameLine();
		if (ImGui::Button("Defaults")) {
			Config d;
			cfg.hd = d.hd;
			cfg.vsync = d.vsync, cfg.frame_limit = d.frame_limit, cfg.ui_filter = d.ui_filter, cfg.render_scale = d.render_scale, cfg.keep_aspect = d.keep_aspect;
		}
		tip("Back to the default look (not saved until Save)");
		ImGui::SameLine();
		if (ImGui::Button("Close")) open = false;
	}
	ImGui::End();
	if (!open) set_open(false);
	ImGui::Render();
	ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
}
