// DLL entry, log, settings, DirectDraw exports.
#include "pophd.h"
#include <cstdarg>
#include <cstdlib>

Config cfg;
static FILE* g_log;
static CRITICAL_SECTION g_logcs;

void logf(const char* fmt, ...)
{
	if (!g_log) return;
	EnterCriticalSection(&g_logcs);
	va_list a;
	va_start(a, fmt);
	fprintf(g_log, "%7lu ", GetTickCount() % 10000000);
	vfprintf(g_log, fmt, a);
	va_end(a);
	fputc('\n', g_log);
	fflush(g_log);
	LeaveCriticalSection(&g_logcs);
}

// every ini key: [section] key, int or float, where it lives (load and save both walk this)
struct Opt { const char* sec; const char* key; bool is_float; void* p; };
static const Opt OPTS[] = {
	{ "Display", "fullscreen", 0, &cfg.fullscreen },
	{ "Display", "window_width", 0, &cfg.window_w },
	{ "Display", "window_height", 0, &cfg.window_h },
	{ "Display", "vsync", 0, &cfg.vsync },
	{ "Display", "ui_scale", 1, &cfg.ui_scale },
	{ "Display", "game_width", 0, &cfg.game_w },
	{ "Display", "game_height", 0, &cfg.game_h },
	{ "Display", "ui_filter", 0, &cfg.ui_filter },
	{ "Display", "render_scale", 1, &cfg.render_scale },
	{ "Display", "anisotropy", 0, &cfg.aniso },
	{ "Display", "keep_aspect", 0, &cfg.keep_aspect },
	{ "Display", "frame_limit", 0, &cfg.frame_limit },
	{ "Input", "mouse_absolute", 0, &cfg.mouse_absolute },
	{ "Input", "zoom_out", 1, &cfg.zoom_out },
	{ "HD", "enabled", 0, &cfg.hd.on },
	{ "HD", "sun", 1, &cfg.hd.sun },
	{ "HD", "sun_elevation", 1, &cfg.hd.sun_elevation },
	{ "HD", "sun_azimuth", 1, &cfg.hd.sun_azimuth },
	{ "HD", "shadows", 0, &cfg.hd.shadows },
	{ "HD", "shadow_strength", 1, &cfg.hd.shadow_strength },
	{ "HD", "shadow_softness", 1, &cfg.hd.shadow_softness },
	{ "HD", "shadow_distance", 1, &cfg.hd.shadow_distance },
	{ "HD", "ao", 1, &cfg.hd.ao },
	{ "HD", "ao_radius", 1, &cfg.hd.ao_radius },
	{ "HD", "lights", 1, &cfg.hd.lights },
	{ "HD", "bloom", 1, &cfg.hd.bloom },
	{ "HD", "shafts", 1, &cfg.hd.shafts },
	{ "HD", "haze", 1, &cfg.hd.haze },
	{ "HD", "exposure", 1, &cfg.hd.exposure },
	{ "HD", "contrast", 1, &cfg.hd.contrast },
	{ "HD", "saturation", 1, &cfg.hd.saturation },
	{ "HD", "dof", 1, &cfg.hd.dof },
	{ "HD", "taa", 0, &cfg.hd.taa },
	{ "HD", "sharpen", 1, &cfg.hd.sharpen },
	{ "HD", "smooth_sprites", 0, &cfg.hd.smooth_sprites },
	{ "HD", "terrain_tessellation", 0, &cfg.hd.terrain_tess },
	{ "HD", "tessellation_detail", 1, &cfg.hd.tess_detail },
	{ "HD", "landscape_painting", 0, &cfg.hd.land_paint },
	{ "HD", "landscape_detail", 1, &cfg.hd.land_detail },
	{ "HD", "ground_materials", 1, &cfg.hd.land_materials },
	{ "HD", "ocean", 0, &cfg.hd.ocean },
	{ "HD", "wave_height", 1, &cfg.hd.wave_height },
	{ "HD", "water_clarity", 1, &cfg.hd.water_clarity },
	{ "HD", "foam", 1, &cfg.hd.foam },
	{ "HD", "smooth_models", 0, &cfg.hd.smooth_models },
	{ "HD", "model_smoothness", 1, &cfg.hd.model_smoothness },
	{ "HD", "sharp_models", 0, &cfg.hd.sharp_models },
	{ "HD", "sharp_people", 0, &cfg.hd.sharp_people },
	{ "HD", "relief", 1, &cfg.hd.relief },
	{ "HD", "relief_models", 1, &cfg.hd.relief_models },
	{ "HD", "ray_tracing", 0, &cfg.hd.rt },
	{ "HD", "rt_shadows", 0, &cfg.hd.rt_shadows },
	{ "HD", "rt_ao", 0, &cfg.hd.rt_ao },
	{ "HD", "rt_bounce", 1, &cfg.hd.rt_gi },
	{ "HD", "rt_reflections", 1, &cfg.hd.rt_reflections },
	{ "HD", "rt_ao_radius", 1, &cfg.hd.rt_ao_radius },
	{ "HD", "rt_rays", 0, &cfg.hd.rt_rays },
	{ "HD", "rt_scale", 1, &cfg.hd.rt_scale },
	{ "HD", "dlss", 0, &cfg.hd.dlss },
	{ "HD", "dlss5", 0, &cfg.hd.dlss5 },
	{ "HD", "dlss5_strength", 1, &cfg.hd.nr_strength },
	{ "HD", "dlss5_colour", 1, &cfg.hd.nr_colour },
	{ "HD", "dlss5_guard", 1, &cfg.hd.nr_guard },
	{ "HD", "dlss5_style", 0, &cfg.hd.nr_style },
	{ "HD", "dlss5_preset", 0, &cfg.hd.nr_preset },
	{ "HD", "dlss5_intensity", 1, &cfg.hd.nr_intensity },
	{ "HD", "dlss5_structure", 1, &cfg.hd.nr_structure },
	{ "HD", "dlss5_tone", 1, &cfg.hd.nr_tone },
	{ "HD", "dlss5_resolution", 0, &cfg.hd.nr_scale },
};

void load_config()
{
	std::string ini = cfg.dir + "poptb-hd.ini";
	for (const Opt& o : OPTS) {
		char buf[64] = "";
		GetPrivateProfileStringA(o.sec, o.key, "", buf, sizeof buf, ini.c_str());
		if (!*buf) continue;
		if (o.is_float) *(float*)o.p = (float)atof(buf);
		else *(int*)o.p = atoi(buf);
	}
	// tests: ini keys overridden for this run only, "key=value,..." (written back only by the menu's Save)
	if (const char* e = getenv("POPHD_SET"))
		for (const char* p = e; *p;) {
			const char* eq = strchr(p, '=');
			if (!eq) break;
			for (const Opt& o : OPTS)
				if (strlen(o.key) == size_t(eq - p) && !strncmp(o.key, p, eq - p)) {
					if (o.is_float) *(float*)o.p = (float)atof(eq + 1);
					else *(int*)o.p = atoi(eq + 1);
				}
			p = eq;
			while (*p && *p != ',') p++;
			if (*p) p++;
		}
	if (const char* r = getenv("POPHD_GAMERES")) sscanf(r, "%dx%d", &cfg.game_w, &cfg.game_h);
	if (cfg.render_scale < 0.25f || cfg.render_scale > 4) cfg.render_scale = 1;
	auto& h = cfg.hd;
	if (const char* d = getenv("POPHD_NORT")) h.rt = 0;
	if (const char* d = getenv("POPHD_NODLSS")) h.dlss = 0;
	if (const char* d = getenv("POPHD_DLSS5")) h.dlss5 = atoi(d);
	if (const char* d = getenv("POPHD_HDDEBUG")) h.debug = atoi(d);
	if (const char* d = getenv("POPHD_HDOFF")) h.on = 0;

	if (const char* t = getenv("POPHD_TEST")) cfg.test_frames = atoi(t);
	if (const char* k = getenv("POPHD_KEYS"))
		for (const char* p = k; *p;) {
			int f = atoi(p), vk = 0;
			while (*p && *p != ':' && *p != ',') p++;
			if (*p == ':') vk = (int)strtol(++p, nullptr, 0);
			while (*p && *p != ',') p++;
			if (*p) p++;
			cfg.keys.push_back({ f, vk });
		}
	if (const char* d = getenv("POPHD_DUMP"))
		for (const char* p = d; *p;) {
			cfg.dump_frames.push_back(atoi(p));
			while (*p && *p != ',') p++;
			if (*p) p++;
		}
}

// the settings menu's Save: every key, as it is now
void save_config()
{
	std::string ini = cfg.dir + "poptb-hd.ini";
	for (const Opt& o : OPTS) {
		char buf[64];
		if (o.is_float) snprintf(buf, sizeof buf, "%g", *(float*)o.p);
		else snprintf(buf, sizeof buf, "%d", *(int*)o.p);
		WritePrivateProfileStringA(o.sec, o.key, buf, ini.c_str());
	}
	logf("settings saved to %s", ini.c_str());
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID)
{
	if (reason == DLL_PROCESS_ATTACH) {
		DisableThreadLibraryCalls(inst);
		char path[MAX_PATH];
		GetModuleFileNameA(nullptr, path, MAX_PATH);
		cfg.dir = path;
		cfg.dir.resize(cfg.dir.find_last_of("\\/") + 1);
		InitializeCriticalSection(&g_logcs);
		// the CD version's launcher (HW_SW_Select.exe) asks DirectDraw for a 3D card and waits for the game: it only gets
		// the answer, the log and the hooks are the game's
		if (!_strnicmp(path + cfg.dir.size(), "HW_SW", 5)) return TRUE;
		g_log = fopen((cfg.dir + "poptb-hd.log").c_str(), "w");
		load_config();
		logf("poptb-hd starting in %s (test %d)", cfg.dir.c_str(), cfg.test_frames);
		game_init();
	}
	return TRUE;
}

// ---------------------------------------------------------------- exports
extern "C" HRESULT WINAPI DirectDrawCreate(GUID* guid, LPDIRECTDRAW* out, IUnknown*)
{
	logf("DirectDrawCreate guid=%p", guid);
	if (!out) return DDERR_INVALIDPARAMS;
	if (!g_dd) g_dd = new DDraw();
	else g_dd->ref++;
	*out = (LPDIRECTDRAW)g_dd->face(1);
	return DD_OK;
}

extern "C" HRESULT WINAPI DirectDrawCreateEx(GUID* guid, LPVOID* out, REFIID iid, IUnknown* outer)
{
	logf("DirectDrawCreateEx (unsupported interface version)");
	return DDERR_UNSUPPORTED;
}

extern "C" HRESULT WINAPI DirectDrawEnumerateA(LPDDENUMCALLBACKA cb, LPVOID ctx)
{
	logf("DirectDrawEnumerateA");
	if (cb) cb(nullptr, (LPSTR) "Primary Display Driver", (LPSTR) "display", ctx);
	return DD_OK;
}

extern "C" HRESULT WINAPI DirectDrawEnumerateW(LPDDENUMCALLBACKW cb, LPVOID ctx)
{
	if (cb) cb(nullptr, (LPWSTR)L"Primary Display Driver", (LPWSTR)L"display", ctx);
	return DD_OK;
}

extern "C" HRESULT WINAPI DirectDrawEnumerateExA(LPDDENUMCALLBACKEXA cb, LPVOID ctx, DWORD)
{
	if (cb) cb(nullptr, (LPSTR) "Primary Display Driver", (LPSTR) "display", ctx, nullptr);
	return DD_OK;
}

extern "C" HRESULT WINAPI DirectDrawEnumerateExW(LPDDENUMCALLBACKEXW cb, LPVOID ctx, DWORD)
{
	if (cb) cb(nullptr, (LPWSTR)L"Primary Display Driver", (LPWSTR)L"display", ctx, nullptr);
	return DD_OK;
}

extern "C" HRESULT WINAPI DirectDrawCreateClipper(DWORD, LPDIRECTDRAWCLIPPER* out, IUnknown*)
{
	if (!out) return DDERR_INVALIDPARAMS;
	*out = new Clipper();
	return DD_OK;
}
