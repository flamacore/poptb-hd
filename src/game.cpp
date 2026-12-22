// Game glue: DPI awareness, the window (borderless fullscreen or a window), crash notes, and the hidden test mode.
#include "pophd.h"
#include <algorithm>
#include <cstring>
#include <intrin.h>
#include <mmsystem.h>
#include <unordered_map>
#include <string>

static HWND g_game_hwnd;

void monitor_size(int& w, int& h)
{
	HMONITOR m = g_game_hwnd ? MonitorFromWindow(g_game_hwnd, MONITOR_DEFAULTTONEAREST) : MonitorFromPoint({ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
	MONITORINFO mi = { sizeof mi };
	GetMonitorInfoA(m, &mi);
	w = mi.rcMonitor.right - mi.rcMonitor.left;
	h = mi.rcMonitor.bottom - mi.rcMonitor.top;
	if (cfg.test_frames) w = 1920, h = 1080;
}

// ---------------------------------------------------------------- import table patching (the game's own imports)
static void** iat_slot(const char* dll, const char* func)
{
	BYTE* base = (BYTE*)GetModuleHandleA(nullptr);
	auto* dos = (IMAGE_DOS_HEADER*)base;
	auto* nt = (IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
	auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
	for (auto* d = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress); d->Name; d++) {
		if (_stricmp((char*)base + d->Name, dll)) continue;
		auto* names = (IMAGE_THUNK_DATA*)(base + (d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk));
		auto* slots = (IMAGE_THUNK_DATA*)(base + d->FirstThunk);
		for (; names->u1.AddressOfData; names++, slots++) {
			if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
			auto* ibn = (IMAGE_IMPORT_BY_NAME*)(base + names->u1.AddressOfData);
			if (!strcmp((char*)ibn->Name, func)) return (void**)&slots->u1.Function;
		}
	}
	return nullptr;
}

template <class F> static F hook_import(const char* dll, const char* func, F repl)
{
	void** slot = iat_slot(dll, func);
	if (!slot) {
		logf("import %s!%s not found", dll, func);
		return nullptr;
	}
	DWORD old;
	VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old);
	F orig = (F)*slot;
	*slot = (void*)repl;
	VirtualProtect(slot, sizeof(void*), old, &old);
	return orig;
}

// ---------------------------------------------------------------- the game's clock and frame limiter
// GetTickCount ticks in 15.6 ms steps, so the game's limiter (a busy-wait on it) paced frames unevenly and burned a core.
// The clock now has millisecond precision (same epoch), and the limiter loops sleep instead of spinning.
static bool g_known;
bool game_known() { return g_known; }

// 5-byte jmp at `at`; returns a trampoline running the first `len` original bytes (whole, position-independent
// instructions) then the rest
void* detour(uintptr_t at, void* to, int len)
{
	uint8_t* tramp = (uint8_t*)VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
	memcpy(tramp, (void*)at, len);
	tramp[len] = 0xe9;
	*(int32_t*)(tramp + len + 1) = (int32_t)(at + len - (uintptr_t)(tramp + len + 5));
	uint8_t jmp[5] = { 0xe9 };
	*(int32_t*)(jmp + 1) = (int32_t)((uintptr_t)to - (at + 5));
	DWORD old;
	VirtualProtect((void*)at, 5, PAGE_EXECUTE_READWRITE, &old);
	memcpy((void*)at, jmp, 5);
	VirtualProtect((void*)at, 5, old, &old);
	FlushInstructionCache(GetCurrentProcess(), (void*)at, 5);
	return tramp;
}

// ---------------------------------------------------------------- gameplay resolution
// The front end runs at 640x480x8. Gameplay sets 16-bit modes through host_change_res (0x500580): first 640x480,
// then the mode picked in the options. Every 16-bit request becomes the configured gameplay resolution, which our
// DirectDraw offers. The game lays its interface out from the nearest of its built-in layouts (0x88f0c0).
void gameplay_res(int& w, int& h)
{
	if (cfg.game_w >= 640 && cfg.game_h >= 480) {
		w = cfg.game_w, h = cfg.game_h;
		return;
	}
	int mw, mh;
	monitor_size(mw, mh);
	// auto: 720 game lines whatever the monitor, so the interface keeps the proportions it was drawn for
	float s = cfg.ui_scale > 0 ? cfg.ui_scale : std::max(1.f, mh / 720.f);
	w = std::max(640, int(mw / s) & ~7), h = std::max(480, int(mh / s) & ~1);
}

static int(__cdecl* o_change_res)(int, int, int);
static int __cdecl h_change_res(int w, int h, int bpp)
{
	short sw = (short)w, sh = (short)h;
	if ((uint8_t)bpp == 16) {
		int gw, gh;
		gameplay_res(gw, gh);
		static bool once;
		if (!once) {
			once = true;
			std::string l;
			for (int i = 0; i < 10; i++)
				l += std::to_string(*(int16_t*)(0x88f0c0 + i * 0x1d6 + 0x30)) + "x" + std::to_string(*(int16_t*)(0x88f0c0 + i * 0x1d6 + 0x32)) + " ";
			logf("game layouts: %s", l.c_str());
		}
		logf("gameplay mode %dx%d asked, %dx%d set", sw, sh, gw, gh);
		sw = (short)gw, sh = (short)gh;
	}
	return o_change_res(sw, sh, bpp);
}
static DWORD WINAPI h_GetTickCount()
{
	static LARGE_INTEGER freq, t0;
	static DWORD base;
	if (!freq.QuadPart) {
		QueryPerformanceFrequency(&freq);
		QueryPerformanceCounter(&t0);
		base = GetTickCount();
	}
	auto now = [] {
		LARGE_INTEGER t;
		QueryPerformanceCounter(&t);
		return base + (DWORD)((t.QuadPart - t0.QuadPart) * 1000 / freq.QuadPart);
	};
	DWORD n = now();
	uintptr_t ra = (uintptr_t)_ReturnAddress();
	if (g_known && (ra == 0x4a47a4 || ra == 0x4a47c1)) { // main loop: while (deadline > GetTickCount());
		DWORD deadline = *(DWORD*)(ra == 0x4a47a4 ? 0x98e7cc : 0x98e7e0);
		if ((int)(deadline - n) > 1) Sleep(1), n = now();
	}
	return n;
}

void patch(uintptr_t at, std::initializer_list<uint8_t> bytes)
{
	DWORD old;
	VirtualProtect((void*)at, bytes.size(), PAGE_EXECUTE_READWRITE, &old);
	memcpy((void*)at, bytes.begin(), bytes.size());
	VirtualProtect((void*)at, bytes.size(), old, &old);
	FlushInstructionCache(GetCurrentProcess(), (void*)at, bytes.size());
}

void game_frame()
{
	if (!g_known) return;
	// the game reads DrawFrameRateLimit from the registry (12..60, default 40); the monitor decides now
	int limit = cfg.frame_limit;
	if (limit <= 0) {
		HDC dc = GetDC(nullptr);
		limit = GetDeviceCaps(dc, VREFRESH);
		ReleaseDC(nullptr, dc);
		if (limit < 30) limit = 60;
	}
	*(uint8_t*)0x89ce62 = (uint8_t)std::clamp(limit, 12, 250);
}

// ---------------------------------------------------------------- test mode: never visible, never active, silent
static decltype(&CreateWindowExA) o_CreateWindowExA;
static HWND WINAPI t_CreateWindowExA(DWORD ex, LPCSTR cls, LPCSTR name, DWORD style, int x, int y, int w, int h, HWND parent, HMENU menu, HINSTANCE inst, LPVOID param)
{
	HWND hwnd = o_CreateWindowExA(ex | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, cls, name, style & ~WS_VISIBLE, -20000, -20000, w, h, parent, menu, inst, param);
	logf("test: CreateWindowExA '%s' -> %p (hidden)", name ? name : "", hwnd);
	if (!parent) g_game_hwnd = hwnd;
	return hwnd;
}
static BOOL WINAPI t_ShowWindow(HWND h, int) { return ShowWindow(h, SW_SHOWNOACTIVATE); }
static BOOL WINAPI t_SetCursorPos(int, int) { return TRUE; }
static HWND WINAPI t_GetForegroundWindow() { return g_game_hwnd; }
static BOOL WINAPI t_SetWindowPos(HWND h, HWND, int, int, int, int, UINT) { return TRUE; }
static int WINAPI t_MessageBoxA(HWND, LPCSTR text, LPCSTR cap, UINT)
{
	logf("test: MessageBoxA '%s': %s", cap ? cap : "", text ? text : "");
	return IDOK;
}
static int WINAPI t_MessageBoxW(HWND, LPCWSTR text, LPCWSTR cap, UINT)
{
	logf("test: MessageBoxW '%ls': %ls", cap ? cap : L"", text ? text : L"");
	return IDOK;
}
static HWND WINAPI t_CreateDialogParamA(HINSTANCE, LPCSTR tmpl, HWND, DLGPROC, LPARAM)
{
	logf("test: CreateDialogParamA %p refused", tmpl);
	return nullptr;
}
static decltype(&TerminateProcess) o_TerminateProcess;
static BOOL WINAPI h_TerminateProcess(HANDLE p, UINT code)
{
	logf("game calls TerminateProcess(%u) from %p", code, _ReturnAddress());
	return o_TerminateProcess(p, code);
}
static int __stdcall t_QSWaveMixPlayEx(void*, int, DWORD, void*, int, void*) { return 0; }

// ---------------------------------------------------------------- crash notes
static LONG CALLBACK on_exception(EXCEPTION_POINTERS* e)
{
	DWORD code = e->ExceptionRecord->ExceptionCode;
	if (code == 0x406D1388 || code == DBG_PRINTEXCEPTION_C || code == 0x4001000A) return EXCEPTION_CONTINUE_SEARCH; // thread names, debug strings
	static int n;
	if (n++ > 20) return EXCEPTION_CONTINUE_SEARCH;
	void* addr = e->ExceptionRecord->ExceptionAddress;
	HMODULE mod = nullptr;
	char name[MAX_PATH] = "?";
	GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)addr, &mod);
	if (mod) GetModuleFileNameA(mod, name, MAX_PATH);
	const char* base = strrchr(name, '\\');
	CONTEXT* c = e->ContextRecord;
	logf("exception %08lx at %p (%s+%lx) eax=%08lx ebx=%08lx ecx=%08lx edx=%08lx esi=%08lx edi=%08lx esp=%08lx ebp=%08lx", code, addr,
	     base ? base + 1 : name, (DWORD)((BYTE*)addr - (BYTE*)mod), c->Eax, c->Ebx, c->Ecx, c->Edx, c->Esi, c->Edi, c->Esp, c->Ebp);
	DWORD* sp = (DWORD*)c->Esp;
	char line[512];
	int len = 0;
	for (int i = 0; i < 24 && !IsBadReadPtr(sp + i, 4); i++) len += snprintf(line + len, sizeof line - len, "%08lx ", sp[i]);
	logf("  stack: %s", line);
	return EXCEPTION_CONTINUE_SEARCH;
}

static decltype(&ExitProcess) o_ExitProcess;
static void WINAPI h_ExitProcess(UINT code)
{
	logf("game calls ExitProcess(%u) from %p", code, _ReturnAddress());
	o_ExitProcess(code);
}

// ---------------------------------------------------------------- test mode sampling profiler (POPHD_PROFILE=1)
// Every millisecond: where is the game's main thread? Samples outside the exe are charged to the nearest exe caller.
static HANDLE g_main_thread;
static std::unordered_map<DWORD, int> g_prof_eip, g_prof_caller;
static volatile bool g_prof_on, g_prof_clear;
static DWORD exe_caller(DWORD eip, DWORD ebp)
{
	if (eip >= 0x400000 && eip < 0xe00000) return eip;
	for (int i = 0; i < 16 && ebp; i++) {
		DWORD next, ret;
		__try {
			next = ((DWORD*)ebp)[0], ret = ((DWORD*)ebp)[1];
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			return 0;
		}
		if (ret >= 0x400000 && ret < 0xe00000) return ret;
		if (next <= ebp) return 0;
		ebp = next;
	}
	return 0;
}
static DWORD WINAPI sampler(LPVOID)
{
	timeBeginPeriod(1);
	while (g_prof_on) {
		Sleep(1);
		if (g_prof_clear) g_prof_eip.clear(), g_prof_caller.clear(), g_prof_clear = false;
		if (SuspendThread(g_main_thread) == (DWORD)-1) break;
		CONTEXT c = {};
		c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
		if (GetThreadContext(g_main_thread, &c)) {
			g_prof_eip[c.Eip]++;
			g_prof_caller[exe_caller(c.Eip, c.Ebp)]++;
		}
		ResumeThread(g_main_thread);
	}
	return 0;
}
static void prof_top(const char* what, std::unordered_map<DWORD, int>& m)
{
	std::vector<std::pair<int, DWORD>> v;
	int total = 0;
	for (auto& [a, n] : m) v.push_back({ n, a }), total += n;
	std::sort(v.rbegin(), v.rend());
	logf("profile (%s), %d samples:", what, total);
	for (size_t i = 0; i < v.size() && i < 25; i++) {
		HMODULE mod = nullptr;
		char name[MAX_PATH] = "?";
		GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)(uintptr_t)v[i].second, &mod);
		if (mod) GetModuleFileNameA(mod, name, MAX_PATH);
		const char* b = strrchr(name, '\\');
		logf("  %5.1f%%  %08lx  %s+%lx", 100.0 * v[i].first / total, v[i].second, b ? b + 1 : name, (DWORD)(v[i].second - (uintptr_t)mod));
	}
}
void prof_dump()
{
	if (!g_prof_on) return;
	g_prof_on = false;
	Sleep(5);
	prof_top("pc", g_prof_eip);
	prof_top("exe caller", g_prof_caller);
}
void prof_reset()
{
	if (!g_prof_on) return;
	g_prof_clear = true; // the sampler thread owns the maps
}

static DWORD WINAPI watchdog(LPVOID)
{
	// a test run must end on its own even if the game waits for input forever
	Sleep(cfg.test_frames > 2000 ? 300000 : 150000);
	logf("test: watchdog timeout, exiting");
	ExitProcess(2);
}

void game_init()
{
	// real pixels, not Windows' DPI-scaled ones: the monitor's resolution is the fullscreen resolution
	auto setctx = (BOOL(WINAPI*)(HANDLE))GetProcAddress(GetModuleHandleA("user32.dll"), "SetProcessDpiAwarenessContext");
	if (!setctx || !setctx((HANDLE)-4 /* PER_MONITOR_AWARE_V2 */)) SetProcessDPIAware();
	AddVectoredExceptionHandler(1, on_exception);
	{
		BYTE* base = (BYTE*)GetModuleHandleA(nullptr);
		auto* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
		g_known = nt->FileHeader.TimeDateStamp == 0x365c12fc && nt->OptionalHeader.SizeOfImage == 0x94c000;
		logf("game exe %s (timestamp %08lx)", g_known ? "is 1.01 (known)" : "unknown: no address patches", nt->FileHeader.TimeDateStamp);
	}
	// the game's own FRAMERATEMOUSE switch, as in GOG's exe: draw the mouse pointer with the frame, not from a thread of its own
	if (g_known) *(int*)0x5d54d8 = 1;
	hook_import("KERNEL32.dll", "GetTickCount", h_GetTickCount);
	proj_init();
	// the game's EnumDisplayModes callback drops modes wider or taller than 1600: lift that to 8192
	if (g_known && !memcmp((void*)0x4b0e86, "\x81\x7e\x0c\x40\x06\x00\x00", 7) && !memcmp((void*)0x4b0e93, "\x81\x7e\x08\x40\x06\x00\x00", 7)) {
		patch(0x4b0e89, { 0x00, 0x20 });
		patch(0x4b0e96, { 0x00, 0x20 });
	}
	if (g_known && !memcmp((void*)0x500580, "\x83\xec\x14\x53\x56", 5)) o_change_res = (int(__cdecl*)(int, int, int))detour(0x500580, (void*)h_change_res, 5);
	timeBeginPeriod(1);
	o_ExitProcess = hook_import("KERNEL32.dll", "ExitProcess", h_ExitProcess);
	o_TerminateProcess = hook_import("KERNEL32.dll", "TerminateProcess", h_TerminateProcess);
	input_init(iat_slot("DINPUT.dll", "DirectInputCreateA"));
	if (cfg.test_frames) {
		o_CreateWindowExA = hook_import("USER32.dll", "CreateWindowExA", t_CreateWindowExA);
		hook_import("USER32.dll", "ShowWindow", t_ShowWindow);
		hook_import("USER32.dll", "SetCursorPos", t_SetCursorPos);
		hook_import("USER32.dll", "GetForegroundWindow", t_GetForegroundWindow);
		hook_import("USER32.dll", "SetWindowPos", t_SetWindowPos);
		hook_import("QMIXER.dll", "QSWaveMixPlayEx", t_QSWaveMixPlayEx);
		hook_import("USER32.dll", "MessageBoxA", t_MessageBoxA);
		hook_import("USER32.dll", "MessageBoxW", t_MessageBoxW);
		hook_import("USER32.dll", "CreateDialogParamA", t_CreateDialogParamA);
		CreateThread(nullptr, 0, watchdog, nullptr, 0, nullptr);
		if (getenv("POPHD_PROFILE")) {
			DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_main_thread, 0, FALSE, DUPLICATE_SAME_ACCESS);
			g_prof_on = true;
			CreateThread(nullptr, 0, sampler, nullptr, 0, nullptr);
		}
	}
}

// the game's window procedure, wrapped: the system cursor stays hidden over the picture (the game draws its own).
// The game makes more than one window (a first one, then the one it plays in): each is wrapped, its own procedure kept.
static const char* const WP_PROP = "pophd_wndproc";
static LRESULT CALLBACK h_wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
	WNDPROC o = (WNDPROC)GetPropA(h, WP_PROP);
	LRESULT ret;
	if (menu_wndproc(h, m, w, l, ret)) return ret;
	if (m == WM_SETCURSOR && LOWORD(l) == HTCLIENT && cfg.mouse_absolute && game_known() && !g_input_blocked) {
		SetCursor(nullptr);
		return TRUE;
	}
	if (m == WM_NCDESTROY) RemovePropA(h, WP_PROP);
	return o ? CallWindowProcA(o, h, m, w, l) : DefWindowProcA(h, m, w, l);
}

void game_window(HWND hwnd)
{
	g_game_hwnd = hwnd;
	if (!GetPropA(hwnd, WP_PROP)) // once per window: others (the GL driver) wrap it after us
		SetPropA(hwnd, WP_PROP, (HANDLE)SetWindowLongPtrA(hwnd, GWLP_WNDPROC, (LONG_PTR)h_wndproc));
	r_set_window(hwnd);
	if (cfg.test_frames) return;
	int mw, mh;
	monitor_size(mw, mh);
	HMONITOR m = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
	MONITORINFO mi = { sizeof mi };
	GetMonitorInfoA(m, &mi);
	if (cfg.fullscreen) {
		SetWindowLongA(hwnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
		SetWindowLongA(hwnd, GWL_EXSTYLE, GetWindowLongA(hwnd, GWL_EXSTYLE) & ~(WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_DLGMODALFRAME));
		SetWindowPos(hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mw, mh, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
	} else {
		DWORD style = WS_OVERLAPPEDWINDOW | WS_VISIBLE;
		RECT r = { 0, 0, cfg.window_w, cfg.window_h };
		AdjustWindowRect(&r, style, FALSE);
		SetWindowLongA(hwnd, GWL_STYLE, style);
		int w = r.right - r.left, h = r.bottom - r.top;
		SetWindowPos(hwnd, HWND_TOP, mi.rcWork.left + (mi.rcWork.right - mi.rcWork.left - w) / 2,
		             mi.rcWork.top + (mi.rcWork.bottom - mi.rcWork.top - h) / 2, w, h, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
	}
}
