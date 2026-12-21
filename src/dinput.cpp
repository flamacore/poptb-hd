// DirectInput proxy (the game's mouse and keyboard).
// - Lost devices are re-acquired (alt-tab used to leave the mouse dead).
// - While the settings menu is open the game gets no input (the menu uses window messages).
// - Absolute mouse: the game moves its own cursor by raw mouse deltas, clamped to its resolution, so its speed
//   changed with every resolution and the Windows cursor did not matter. The mouse now runs non-exclusive and the
//   game's cursor is put exactly under the Windows cursor (mapped into game pixels) whenever the mouse reports;
//   the raw X/Y motion is dropped. Buttons and the wheel pass through.
// - Test mode never touches the real devices: input comes from a script (POPHD_MOUSE).
#define DIRECTINPUT_VERSION 0x0700
#include "pophd.h"
#include <dinput.h>
#include <cstring>

bool g_input_blocked; // settings menu open

// middle-button drag: turns and tilts the camera (proj_drag) by the mouse's own counts, the cursor held still (no
// edge scrolling). With Shift held at the press the game gets it: its own middle-button pan.
static bool g_drag;
static POINT g_drag_at;
static void drag_filter(BYTE* d, DWORD objsize, DWORD* n)
{
	DWORD k = 0;
	int dx = 0, dy = 0;
	for (DWORD i = 0; i < *n; i++) {
		DIDEVICEOBJECTDATA* o = (DIDEVICEOBJECTDATA*)(d + i * objsize);
		bool drop = false;
		if (o->dwOfs == DIMOFS_BUTTON2) {
			bool down = (o->dwData & 0x80) != 0;
			if (down && (cfg.test_frames || GetKeyState(VK_SHIFT) >= 0)) g_drag = drop = true, GetCursorPos(&g_drag_at);
			else if (!down && g_drag) g_drag = false, drop = true;
		} else if (g_drag && (o->dwOfs == DIMOFS_X || o->dwOfs == DIMOFS_Y)) {
			(o->dwOfs == DIMOFS_X ? dx : dy) += (LONG)o->dwData;
			drop = true;
		}
		if (drop) continue;
		if (k != i) memcpy(d + k * objsize, o, objsize);
		k++;
	}
	*n = k;
	if (dx || dy) proj_drag((float)dx, (float)dy);
}

struct MouseScript { int frame, x, y, button; };
static std::vector<MouseScript> g_mouse_script;
static int g_mx, g_my;           // test: where we want the game's cursor (game px)
static int g_pending_dx, g_pending_dy, g_buttons;
static int g_home_frames;        // frames left of "slam to the corner"
struct KeyHold { int from, to, dik; };
static std::vector<KeyHold> g_holds; // test: keys held over frame ranges (POPHD_HOLD=from:to:dik,...)
static int g_test_frame;
static bool held(int dik)
{
	for (auto& h : g_holds)
		if (h.dik == dik && g_test_frame >= h.from && g_test_frame < h.to) return true;
	return false;
}

// the game's "put the cursor here" (0x526de0, under its mouse lock). The game warps its cursor itself now and then;
// the Windows cursor follows, or the next mouse report would undo the warp.
static void(__cdecl* o_set_cursor)(int*) = (void(__cdecl*)(int*))0x526de0;
static void __cdecl h_set_cursor(int* pos)
{
	o_set_cursor(pos);
	POINT p;
	if (cfg.test_frames || !cfg.mouse_absolute || !g_dd || !g_dd->hwnd || GetForegroundWindow() != g_dd->hwnd) return;
	if (!r_game_to_client(*(int*)0xd0597c, *(int*)0xd05980, (int&)p.x, (int&)p.y)) return;
	ClientToScreen(g_dd->hwnd, &p);
	SetCursorPos(p.x, p.y);
}

struct DIDev : IDirectInputDevice2A {
	LONG ref = 1;
	IDirectInputDevice2A* real = nullptr;
	bool mouse = false, keyboard = false;
	DWORD state_size = 0;
	HANDLE event = nullptr;
	DWORD seq = 0;

	STDMETHOD(QueryInterface)(REFIID iid, void** out)
	{
		if (iid == IID_IUnknown || iid == IID_IDirectInputDeviceA || iid == IID_IDirectInputDevice2A) {
			ref++;
			*out = this;
			return S_OK;
		}
		return real->QueryInterface(iid, out);
	}
	STDMETHOD_(ULONG, AddRef)() { return ++ref; }
	STDMETHOD_(ULONG, Release)()
	{
		ULONG r = --ref;
		if (!r) {
			real->Release();
			delete this;
		}
		return r;
	}
	STDMETHOD(GetCapabilities)(LPDIDEVCAPS c) { return real->GetCapabilities(c); }
	STDMETHOD(EnumObjects)(LPDIENUMDEVICEOBJECTSCALLBACKA cb, LPVOID ctx, DWORD f) { return real->EnumObjects(cb, ctx, f); }
	STDMETHOD(GetProperty)(REFGUID g, LPDIPROPHEADER p) { return real->GetProperty(g, p); }
	STDMETHOD(SetProperty)(REFGUID g, LPCDIPROPHEADER p) { return real->SetProperty(g, p); }
	STDMETHOD(Acquire)()
	{
		if (cfg.test_frames) return DI_OK;
		return real->Acquire();
	}
	STDMETHOD(Unacquire)() { return cfg.test_frames ? DI_OK : real->Unacquire(); }
	bool reacquire(HRESULT hr)
	{
		return (hr == DIERR_INPUTLOST || hr == DIERR_NOTACQUIRED) && g_dd && GetForegroundWindow() == g_dd->hwnd && SUCCEEDED(real->Acquire());
	}
	STDMETHOD(GetDeviceState)(DWORD size, LPVOID data)
	{
		static int logged;
		if (logged++ < 2) logf("DirectInput %s GetDeviceState size %lu", mouse ? "mouse" : "kbd", size);
		if (cfg.test_frames || g_input_blocked) {
			memset(data, 0, size);
			if (cfg.test_frames && !mouse && size >= 256)
				for (auto& h : g_holds) ((BYTE*)data)[h.dik] = held(h.dik) ? 0x80 : 0;
			if (cfg.test_frames && mouse && size >= sizeof(DIMOUSESTATE)) {
				DIMOUSESTATE* m = (DIMOUSESTATE*)data;
				m->lX = g_pending_dx, m->lY = g_pending_dy;
				g_pending_dx = g_pending_dy = 0;
				m->rgbButtons[0] = (g_buttons & 1) ? 0x80 : 0;
				m->rgbButtons[1] = (g_buttons & 2) ? 0x80 : 0;
				m->rgbButtons[2] = (g_buttons & 4) ? 0x80 : 0;
			}
			return DI_OK;
		}
		HRESULT hr = real->GetDeviceState(size, data);
		if (FAILED(hr) && reacquire(hr)) hr = real->GetDeviceState(size, data);
		return hr;
	}
	STDMETHOD(GetDeviceData)(DWORD objsize, LPDIDEVICEOBJECTDATA d, LPDWORD n, DWORD flags)
	{
		static int logged;
		if (logged++ < 2) logf("DirectInput %s GetDeviceData objsize %lu n %lu flags %lx", mouse ? "mouse" : "kbd", objsize, n ? *n : 0, flags);
		if (cfg.test_frames || g_input_blocked) {
			if (g_input_blocked) g_drag = false;
			DWORD max = n ? *n : 0, k = 0;
			if (cfg.test_frames && mouse && d && max) {
				auto put = [&](DWORD ofs, DWORD v) {
					if (k >= max) return;
					DIDEVICEOBJECTDATA* o = (DIDEVICEOBJECTDATA*)((BYTE*)d + k * objsize);
					memset(o, 0, objsize);
					o->dwOfs = ofs, o->dwData = v, o->dwTimeStamp = GetTickCount(), o->dwSequence = ++seq;
					k++;
				};
				static int last_buttons;
				if (g_pending_dx) put(DIMOFS_X, (DWORD)g_pending_dx), g_pending_dx = 0;
				if (g_pending_dy) put(DIMOFS_Y, (DWORD)g_pending_dy), g_pending_dy = 0;
				if ((g_buttons ^ last_buttons) & 1) put(DIMOFS_BUTTON0, (g_buttons & 1) ? 0x80 : 0);
				if ((g_buttons ^ last_buttons) & 2) put(DIMOFS_BUTTON1, (g_buttons & 2) ? 0x80 : 0);
				if ((g_buttons ^ last_buttons) & 4) put(DIMOFS_BUTTON2, (g_buttons & 4) ? 0x80 : 0);
				last_buttons = g_buttons;
				for (DWORD i = 0; i < k; i++) {
					DIDEVICEOBJECTDATA* o = (DIDEVICEOBJECTDATA*)((BYTE*)d + i * objsize);
					logf("test: mouse data ofs %lu data %ld", o->dwOfs, (LONG)o->dwData);
				}
			}
			if (cfg.test_frames && !mouse && d && max) { // held keys: down when the range starts, up when it ends
				static std::vector<char> was;
				was.resize(g_holds.size());
				for (size_t i = 0; i < g_holds.size() && k < max; i++) {
					bool now = held(g_holds[i].dik);
					if (now == (was[i] != 0)) continue;
					was[i] = now;
					DIDEVICEOBJECTDATA* o = (DIDEVICEOBJECTDATA*)((BYTE*)d + k * objsize);
					memset(o, 0, objsize);
					o->dwOfs = g_holds[i].dik, o->dwData = now ? 0x80 : 0, o->dwTimeStamp = GetTickCount(), o->dwSequence = ++seq;
					k++;
					logf("test: key %02x %s", g_holds[i].dik, now ? "down" : "up");
				}
			}
			if (cfg.test_frames && mouse && d) drag_filter((BYTE*)d, objsize, &k);
			if (n) *n = k;
			return DI_OK;
		}
		HRESULT hr = real->GetDeviceData(objsize, d, n, flags);
		if (FAILED(hr) && reacquire(hr)) hr = real->GetDeviceData(objsize, d, n, flags);
		if (SUCCEEDED(hr) && mouse && d && n && !(flags & DIGDD_PEEK)) {
			drag_filter((BYTE*)d, objsize, n);
			if (g_drag) SetCursorPos(g_drag_at.x, g_drag_at.y);
		}
		if (SUCCEEDED(hr) && mouse && absolute()) {
			sync_cursor();
			if (d && n && !(flags & DIGDD_PEEK)) { // drop the relative motion: the cursor is already where it belongs
				DWORD k = 0;
				for (DWORD i = 0; i < *n; i++) {
					DIDEVICEOBJECTDATA* o = (DIDEVICEOBJECTDATA*)((BYTE*)d + i * objsize);
					if (o->dwOfs == DIMOFS_X || o->dwOfs == DIMOFS_Y) continue;
					if (k != i) memcpy((BYTE*)d + k * objsize, o, objsize);
					k++;
				}
				*n = k;
			}
		}
		return hr;
	}
	static bool absolute() { return game_known() && cfg.mouse_absolute && g_dd && g_dd->hwnd && GetForegroundWindow() == g_dd->hwnd; }
	// the game's cursor (object 0xd0595c, x/y at +0x20/+0x24) through its own locked setter, which clamps it
	static void sync_cursor()
	{
		POINT p;
		int gx, gy;
		if (!GetCursorPos(&p) || !ScreenToClient(g_dd->hwnd, &p) || !r_client_to_game(p.x, p.y, gx, gy)) return;
		int cur[2] = { *(int*)0xd0597c, *(int*)0xd05980 };
		if (cur[0] == gx && cur[1] == gy) return;
		int pos[2] = { gx, gy };
		o_set_cursor(pos);
	}
	STDMETHOD(SetDataFormat)(LPCDIDATAFORMAT f)
	{
		if (f) state_size = f->dwDataSize;
		return real->SetDataFormat(f);
	}
	STDMETHOD(SetEventNotification)(HANDLE e)
	{
		logf("DirectInput %s SetEventNotification %p", mouse ? "mouse" : "kbd", e);
		event = e;
		if (cfg.test_frames) return DI_OK;
		return real->SetEventNotification(e);
	}
	STDMETHOD(SetCooperativeLevel)(HWND h, DWORD f)
	{
		logf("DirectInput %s SetCooperativeLevel %08lx", mouse ? "mouse" : keyboard ? "keyboard" : "device", f);
		if (cfg.test_frames) return DI_OK;
		if (mouse && cfg.mouse_absolute && game_known()) f = (f & ~DISCL_EXCLUSIVE) | DISCL_NONEXCLUSIVE; // the Windows cursor keeps moving
		return real->SetCooperativeLevel(h, f);
	}
	STDMETHOD(GetObjectInfo)(LPDIDEVICEOBJECTINSTANCEA i, DWORD o, DWORD h) { return real->GetObjectInfo(i, o, h); }
	STDMETHOD(GetDeviceInfo)(LPDIDEVICEINSTANCEA i) { return real->GetDeviceInfo(i); }
	STDMETHOD(RunControlPanel)(HWND h, DWORD f) { return real->RunControlPanel(h, f); }
	STDMETHOD(Initialize)(HINSTANCE i, DWORD v, REFGUID g) { return real->Initialize(i, v, g); }
	STDMETHOD(CreateEffect)(REFGUID g, LPCDIEFFECT e, LPDIRECTINPUTEFFECT* o, LPUNKNOWN u) { return real->CreateEffect(g, e, o, u); }
	STDMETHOD(EnumEffects)(LPDIENUMEFFECTSCALLBACKA cb, LPVOID c, DWORD t) { return real->EnumEffects(cb, c, t); }
	STDMETHOD(GetEffectInfo)(LPDIEFFECTINFOA i, REFGUID g) { return real->GetEffectInfo(i, g); }
	STDMETHOD(GetForceFeedbackState)(LPDWORD s) { return real->GetForceFeedbackState(s); }
	STDMETHOD(SendForceFeedbackCommand)(DWORD c) { return real->SendForceFeedbackCommand(c); }
	STDMETHOD(EnumCreatedEffectObjects)(LPDIENUMCREATEDEFFECTOBJECTSCALLBACK cb, LPVOID c, DWORD f) { return real->EnumCreatedEffectObjects(cb, c, f); }
	STDMETHOD(Escape)(LPDIEFFESCAPE e) { return real->Escape(e); }
	STDMETHOD(Poll)() { return cfg.test_frames ? DI_OK : real->Poll(); }
	STDMETHOD(SendDeviceData)(DWORD a, LPCDIDEVICEOBJECTDATA b, LPDWORD c, DWORD d) { return real->SendDeviceData(a, b, c, d); }
};
static std::vector<DIDev*> g_devs;

struct DI : IDirectInputA {
	LONG ref = 1;
	IDirectInputA* real;
	STDMETHOD(QueryInterface)(REFIID iid, void** out)
	{
		if (iid == IID_IUnknown || iid == IID_IDirectInputA) {
			ref++;
			*out = this;
			return S_OK;
		}
		logf("DirectInput QueryInterface %08lx passed through", iid.Data1);
		return real->QueryInterface(iid, out);
	}
	STDMETHOD_(ULONG, AddRef)() { return ++ref; }
	STDMETHOD_(ULONG, Release)()
	{
		ULONG r = --ref;
		if (!r) {
			real->Release();
			delete this;
		}
		return r;
	}
	STDMETHOD(CreateDevice)(REFGUID g, LPDIRECTINPUTDEVICEA* out, LPUNKNOWN u)
	{
		IDirectInputDeviceA* d = nullptr;
		HRESULT hr = real->CreateDevice(g, &d, u);
		if (FAILED(hr)) return hr;
		DIDev* p = new DIDev();
		if (FAILED(d->QueryInterface(IID_IDirectInputDevice2A, (void**)&p->real))) {
			logf("DirectInput: device without IDirectInputDevice2A");
			delete p;
			*out = d;
			return hr;
		}
		d->Release();
		p->mouse = g == GUID_SysMouse;
		p->keyboard = g == GUID_SysKeyboard;
		logf("DirectInput CreateDevice %s", p->mouse ? "mouse" : p->keyboard ? "keyboard" : "other");
		g_devs.push_back(p);
		*out = (LPDIRECTINPUTDEVICEA)p;
		return hr;
	}
	STDMETHOD(EnumDevices)(DWORD t, LPDIENUMDEVICESCALLBACKA cb, LPVOID c, DWORD f) { return real->EnumDevices(t, cb, c, f); }
	STDMETHOD(GetDeviceStatus)(REFGUID g) { return real->GetDeviceStatus(g); }
	STDMETHOD(RunControlPanel)(HWND h, DWORD f) { return real->RunControlPanel(h, f); }
	STDMETHOD(Initialize)(HINSTANCE i, DWORD v) { return real->Initialize(i, v); }
};

typedef HRESULT(WINAPI* DICreate)(HINSTANCE, DWORD, LPDIRECTINPUTA*, LPUNKNOWN);
static DICreate o_DirectInputCreateA;
static HRESULT WINAPI h_DirectInputCreateA(HINSTANCE inst, DWORD ver, LPDIRECTINPUTA* out, LPUNKNOWN u)
{
	IDirectInputA* real = nullptr;
	HRESULT hr = o_DirectInputCreateA(inst, ver, &real, u);
	logf("DirectInputCreateA version %04lx -> %08lx", ver, hr);
	if (FAILED(hr)) return hr;
	DI* p = new DI();
	p->real = real;
	*out = p;
	return hr;
}

void input_init(void** iat_slot_DirectInputCreateA)
{
	if (const char* s = getenv("POPHD_MOUSE")) // frame:x:y:buttons,...
		for (const char* p = s; *p;) {
			MouseScript m = {};
			sscanf_s(p, "%d:%d:%d:%d", &m.frame, &m.x, &m.y, &m.button);
			g_mouse_script.push_back(m);
			while (*p && *p != ',') p++;
			if (*p) p++;
		}
	if (const char* s = getenv("POPHD_HOLD")) // frame from:to:DIK code,...
		for (const char* p = s; *p;) {
			KeyHold h = {};
			sscanf_s(p, "%d:%d:%i", &h.from, &h.to, &h.dik);
			if (h.dik > 0 && h.dik < 256) g_holds.push_back(h);
			while (*p && *p != ',') p++;
			if (*p) p++;
		}
	if (game_known() && !memcmp((void*)0x526de0, "\x64\xa1\x00\x00\x00\x00\x55", 7))
		o_set_cursor = (void(__cdecl*)(int*))detour(0x526de0, (void*)h_set_cursor, 6);
	if (!iat_slot_DirectInputCreateA) return;
	DWORD old;
	VirtualProtect(iat_slot_DirectInputCreateA, 4, PAGE_READWRITE, &old);
	o_DirectInputCreateA = (DICreate)*iat_slot_DirectInputCreateA;
	*iat_slot_DirectInputCreateA = (void*)h_DirectInputCreateA;
	VirtualProtect(iat_slot_DirectInputCreateA, 4, old, &old);
}

// once per presented frame (test mode): advance the mouse script
// fullscreen, absolute mouse: keep the Windows cursor on the game's picture (no dead zone in pillarbox bars, no
// wandering onto another monitor)
static void clip_cursor()
{
	static RECT clipped;
	static bool on;
	HWND w = g_dd ? g_dd->hwnd : nullptr;
	bool want = w && cfg.fullscreen && cfg.mouse_absolute && game_known() && !g_input_blocked && GetForegroundWindow() == w;
	RECT r = {};
	if (want) {
		r = r_display_rect();
		MapWindowPoints(w, nullptr, (POINT*)&r, 2);
		want = r.right > r.left && r.bottom > r.top;
	}
	if (want && (!on || memcmp(&r, &clipped, sizeof r))) ClipCursor(&r), clipped = r, on = true;
	else if (!want && on) ClipCursor(nullptr), on = false;
}

void input_frame(int frame)
{
	if (!cfg.test_frames) {
		clip_cursor();
		return;
	}
	g_test_frame = frame;
	for (auto& m : g_mouse_script)
		if (m.frame == frame) {
			g_pending_dx = -20000, g_pending_dy = -20000; // into the top-left corner first
			g_mx = m.x, g_my = m.y;
			g_home_frames = 2;
			g_buttons = 0;
			logf("test: mouse to %d,%d buttons %d", m.x, m.y, m.button);
		} else if (m.frame + 3 == frame) {
			g_pending_dx = g_mx, g_pending_dy = g_my;
		} else if (m.frame + 6 == frame) g_buttons = m.button;
		else if (m.frame + 20 == frame) g_buttons = 0; // ~half a second: the menu polls slowly
	// middle-button drag (POPHD_DRAG=from:to:dx:dy): held over the frames, the mouse moving by dx,dy a frame
	static int drag[4] = { -1, 0, 0, 0 };
	static bool drag_read = (getenv("POPHD_DRAG") && sscanf(getenv("POPHD_DRAG"), "%d:%d:%d:%d", &drag[0], &drag[1], &drag[2], &drag[3]) == 4, true);
	if (drag_read && frame >= drag[0] && frame < drag[1]) g_buttons |= 4, g_pending_dx += drag[2], g_pending_dy += drag[3];
	if (drag_read && frame == drag[1]) g_buttons &= ~4;
	for (DIDev* d : g_devs)
		if ((d->mouse || !g_holds.empty()) && d->event) SetEvent(d->event);
}

// the settings menu takes the mouse: release the game's devices so the system cursor works, take them back after
void input_block(bool on)
{
	if (g_input_blocked == on) return;
	g_input_blocked = on;
	if (cfg.test_frames) return;
	clip_cursor();
	for (DIDev* d : g_devs) {
		if (on) d->real->Unacquire();
		else d->real->Acquire();
	}
}
