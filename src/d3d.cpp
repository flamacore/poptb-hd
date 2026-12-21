// Direct3D 2 (DX5 immediate mode): device, viewports, materials, texture handles.
#include "pophd.h"
#include <algorithm>
#include <cstring>

extern Surface* g_rt;
RECT g_viewport = { 0, 0, 640, 480 };
static std::vector<Surface*> g_texh(1, nullptr); // texture handles (0 = none)

struct Material : IDirect3DMaterial2 {
	LONG ref = 1;
	D3DMATERIAL m = {};
	D3DMATERIALHANDLE h = 0;
	STDMETHOD(QueryInterface)(REFIID, void**) { return E_NOINTERFACE; }
	STDMETHOD_(ULONG, AddRef)() { return ++ref; }
	STDMETHOD_(ULONG, Release)() { return --ref; } // handles stay valid: the game may release before it stops using one
	STDMETHOD(SetMaterial)(LPD3DMATERIAL p)
	{
		if (p) m = *p;
		return D3D_OK;
	}
	STDMETHOD(GetMaterial)(LPD3DMATERIAL p)
	{
		if (p) *p = m;
		return D3D_OK;
	}
	STDMETHOD(GetHandle)(LPDIRECT3DDEVICE2, LPD3DMATERIALHANDLE out);
};
static std::vector<Material*> g_math(1, nullptr);
HRESULT Material::GetHandle(LPDIRECT3DDEVICE2, LPD3DMATERIALHANDLE out)
{
	if (!h) h = (D3DMATERIALHANDLE)g_math.size(), g_math.push_back(this);
	*out = h;
	return D3D_OK;
}

struct Light : IDirect3DLight {
	LONG ref = 1;
	STDMETHOD(QueryInterface)(REFIID, void**) { return E_NOINTERFACE; }
	STDMETHOD_(ULONG, AddRef)() { return ++ref; }
	STDMETHOD_(ULONG, Release)()
	{
		ULONG r = --ref;
		if (!r) delete this;
		return r;
	}
	STDMETHOD(Initialize)(LPDIRECT3D) { return D3D_OK; }
	STDMETHOD(SetLight)(LPD3DLIGHT) { return D3D_OK; }
	STDMETHOD(GetLight)(LPD3DLIGHT) { return D3D_OK; }
};

static uint32_t to_rgba(const D3DCOLORVALUE& c)
{
	auto b = [](float v) { return (uint32_t)std::clamp(int(v * 255.f + 0.5f), 0, 255); };
	return (b(c.a) << 24) | (b(c.r) << 16) | (b(c.g) << 8) | b(c.b);
}

struct Viewport : IDirect3DViewport2 {
	LONG ref = 1;
	D3DVIEWPORT2 vp = {};
	D3DMATERIALHANDLE bg = 0;
	STDMETHOD(QueryInterface)(REFIID iid, void** out)
	{
		if (iid == IID_IUnknown || iid == IID_IDirect3DViewport || iid == IID_IDirect3DViewport2) {
			ref++;
			*out = this;
			return S_OK;
		}
		return E_NOINTERFACE;
	}
	STDMETHOD_(ULONG, AddRef)() { return ++ref; }
	STDMETHOD_(ULONG, Release)() { return ref > 1 ? --ref : 1; }
	STDMETHOD(Initialize)(LPDIRECT3D) { return D3D_OK; }
	STDMETHOD(GetViewport)(LPD3DVIEWPORT p)
	{
		memset(p, 0, sizeof *p);
		p->dwSize = sizeof *p;
		p->dwX = vp.dwX, p->dwY = vp.dwY, p->dwWidth = vp.dwWidth, p->dwHeight = vp.dwHeight;
		p->dvScaleX = vp.dwWidth / 2.f, p->dvScaleY = vp.dwHeight / 2.f, p->dvMaxX = 1, p->dvMaxY = 1, p->dvMaxZ = 1;
		return D3D_OK;
	}
	void set(DWORD x, DWORD y, DWORD w, DWORD h)
	{
		vp.dwX = x, vp.dwY = y, vp.dwWidth = w, vp.dwHeight = h;
		g_viewport = { (LONG)x, (LONG)y, LONG(x + w), LONG(y + h) };
		LOGONCE("viewport %lu,%lu %lux%lu", x, y, w, h);
	}
	STDMETHOD(SetViewport)(LPD3DVIEWPORT p)
	{
		if (p) set(p->dwX, p->dwY, p->dwWidth, p->dwHeight);
		return D3D_OK;
	}
	STDMETHOD(TransformVertices)(DWORD, LPD3DTRANSFORMDATA, DWORD, LPDWORD)
	{
		LOGONCE("Viewport::TransformVertices (unsupported)");
		return DDERR_UNSUPPORTED;
	}
	STDMETHOD(LightElements)(DWORD, LPD3DLIGHTDATA) { return DDERR_UNSUPPORTED; }
	STDMETHOD(SetBackground)(D3DMATERIALHANDLE h)
	{
		bg = h;
		return D3D_OK;
	}
	STDMETHOD(GetBackground)(LPD3DMATERIALHANDLE h, LPBOOL valid)
	{
		*h = bg;
		if (valid) *valid = bg != 0;
		return D3D_OK;
	}
	STDMETHOD(SetBackgroundDepth)(LPDIRECTDRAWSURFACE) { return D3D_OK; }
	STDMETHOD(GetBackgroundDepth)(LPDIRECTDRAWSURFACE*, LPBOOL) { return DDERR_UNSUPPORTED; }
	STDMETHOD(Clear)(DWORD n, LPD3DRECT rects, DWORD flags)
	{
		uint32_t color = 0xff000000;
		if (bg && bg < g_math.size()) color = to_rgba(g_math[bg]->m.diffuse) | 0xff000000;
		if (n && rects) r_clear(flags, color, 1.f, (const RECT*)rects, (int)n);
		else r_clear(flags, color, 1.f, &g_viewport, 1);
		return D3D_OK;
	}
	STDMETHOD(AddLight)(LPDIRECT3DLIGHT) { return D3D_OK; }
	STDMETHOD(DeleteLight)(LPDIRECT3DLIGHT) { return D3D_OK; }
	STDMETHOD(NextLight)(LPDIRECT3DLIGHT, LPDIRECT3DLIGHT*, DWORD) { return DDERR_UNSUPPORTED; }
	STDMETHOD(GetViewport2)(LPD3DVIEWPORT2 p)
	{
		*p = vp;
		return D3D_OK;
	}
	STDMETHOD(SetViewport2)(LPD3DVIEWPORT2 p)
	{
		if (p) set(p->dwX, p->dwY, p->dwWidth, p->dwHeight);
		return D3D_OK;
	}
};

static void fill_devdesc(D3DDEVICEDESC* d, bool hw)
{
	DWORD size = d->dwSize ? d->dwSize : sizeof(D3DDEVICEDESC);
	D3DDEVICEDESC k = {};
	k.dwSize = size;
	k.dwFlags = D3DDD_COLORMODEL | D3DDD_DEVCAPS | D3DDD_TRICAPS | D3DDD_LINECAPS | D3DDD_DEVICERENDERBITDEPTH |
	            D3DDD_DEVICEZBUFFERBITDEPTH | D3DDD_MAXBUFFERSIZE | D3DDD_MAXVERTEXCOUNT;
	k.dcmColorModel = hw ? D3DCOLOR_RGB : 0;
	k.dwDevCaps = D3DDEVCAPS_FLOATTLVERTEX | D3DDEVCAPS_DRAWPRIMTLVERTEX | D3DDEVCAPS_EXECUTESYSTEMMEMORY |
	              D3DDEVCAPS_TLVERTEXSYSTEMMEMORY | D3DDEVCAPS_TEXTUREVIDEOMEMORY | D3DDEVCAPS_TEXTURESYSTEMMEMORY |
	              D3DDEVCAPS_DRAWPRIMITIVES2 | D3DDEVCAPS_HWRASTERIZATION | D3DDEVCAPS_CANRENDERAFTERFLIP;
	k.dtcTransformCaps.dwSize = sizeof k.dtcTransformCaps;
	k.dtcTransformCaps.dwCaps = D3DTRANSFORMCAPS_CLIP;
	k.bClipping = TRUE;
	k.dlcLightingCaps.dwSize = sizeof k.dlcLightingCaps;
	k.dlcLightingCaps.dwCaps = D3DLIGHTCAPS_DIRECTIONAL | D3DLIGHTCAPS_POINT;
	k.dlcLightingCaps.dwLightingModel = D3DLIGHTINGMODEL_RGB;
	k.dlcLightingCaps.dwNumLights = 8;
	D3DPRIMCAPS p = {};
	p.dwSize = sizeof p;
	p.dwMiscCaps = D3DPMISCCAPS_CULLNONE | D3DPMISCCAPS_CULLCW | D3DPMISCCAPS_CULLCCW | D3DPMISCCAPS_MASKZ;
	p.dwRasterCaps = D3DPRASTERCAPS_DITHER | D3DPRASTERCAPS_ZTEST | D3DPRASTERCAPS_SUBPIXEL | D3DPRASTERCAPS_FOGVERTEX |
	                 D3DPRASTERCAPS_FOGTABLE | D3DPRASTERCAPS_STIPPLE | D3DPRASTERCAPS_ZBIAS | D3DPRASTERCAPS_MIPMAPLODBIAS |
	                 D3DPRASTERCAPS_ANISOTROPY | D3DPRASTERCAPS_WFOG | D3DPRASTERCAPS_ZFOG;
	p.dwZCmpCaps = p.dwAlphaCmpCaps = 0xff; // all D3DPCMPCAPS
	p.dwSrcBlendCaps = p.dwDestBlendCaps = 0x1fff; // all D3DPBLENDCAPS
	p.dwShadeCaps = D3DPSHADECAPS_COLORFLATRGB | D3DPSHADECAPS_COLORGOURAUDRGB | D3DPSHADECAPS_SPECULARFLATRGB |
	                D3DPSHADECAPS_SPECULARGOURAUDRGB | D3DPSHADECAPS_ALPHAFLATBLEND | D3DPSHADECAPS_ALPHAGOURAUDBLEND |
	                D3DPSHADECAPS_FOGFLAT | D3DPSHADECAPS_FOGGOURAUD;
	p.dwTextureCaps = D3DPTEXTURECAPS_PERSPECTIVE | D3DPTEXTURECAPS_ALPHA | D3DPTEXTURECAPS_TRANSPARENCY |
	                  D3DPTEXTURECAPS_BORDER;
	p.dwTextureFilterCaps = D3DPTFILTERCAPS_NEAREST | D3DPTFILTERCAPS_LINEAR | D3DPTFILTERCAPS_MIPNEAREST |
	                        D3DPTFILTERCAPS_MIPLINEAR | D3DPTFILTERCAPS_LINEARMIPNEAREST | D3DPTFILTERCAPS_LINEARMIPLINEAR;
	p.dwTextureBlendCaps = D3DPTBLENDCAPS_DECAL | D3DPTBLENDCAPS_MODULATE | D3DPTBLENDCAPS_DECALALPHA |
	                       D3DPTBLENDCAPS_MODULATEALPHA | D3DPTBLENDCAPS_DECALMASK | D3DPTBLENDCAPS_MODULATEMASK |
	                       D3DPTBLENDCAPS_COPY | D3DPTBLENDCAPS_ADD;
	p.dwTextureAddressCaps = D3DPTADDRESSCAPS_WRAP | D3DPTADDRESSCAPS_MIRROR | D3DPTADDRESSCAPS_CLAMP |
	                         D3DPTADDRESSCAPS_BORDER | D3DPTADDRESSCAPS_INDEPENDENTUV;
	p.dwStippleWidth = p.dwStippleHeight = 32;
	k.dpcLineCaps = k.dpcTriCaps = p;
	k.dwDeviceRenderBitDepth = DDBD_16 | DDBD_32;
	k.dwDeviceZBufferBitDepth = DDBD_16 | DDBD_24 | DDBD_32;
	k.dwMaxBufferSize = 0;
	k.dwMaxVertexCount = 65535;
	k.dwMinTextureWidth = k.dwMinTextureHeight = 1;
	k.dwMaxTextureWidth = k.dwMaxTextureHeight = 2048;
	k.dwMaxTextureRepeat = 2048;
	k.dwMaxTextureAspectRatio = 2048;
	k.dwMaxAnisotropy = 16;
	k.dvGuardBandLeft = k.dvGuardBandTop = -16384.f;
	k.dvGuardBandRight = k.dvGuardBandBottom = 16384.f;
	k.wMaxTextureBlendStages = k.wMaxSimultaneousTextures = 1;
	memcpy(d, &k, std::min<DWORD>(size, sizeof k));
}

static const char* rs_name(DWORD s)
{
	static char buf[16];
	snprintf(buf, sizeof buf, "%lu", s);
	return buf;
}

struct Device : IDirect3DDevice2 {
	LONG ref = 1;
	IDirect3D2* d3d;
	Viewport* vp = nullptr;
	DWORD rs[256] = {};
	D3DMATRIX mats[4] = {};
	// Begin/Vertex/End
	D3DPRIMITIVETYPE imm_pt;
	bool imm_indexed = false;
	std::vector<TLV> imm_v;
	std::vector<WORD> imm_i;
	uint32_t stat_draws = 0;

	Device()
	{
		rs[D3DRENDERSTATE_TEXTUREPERSPECTIVE] = TRUE;
		rs[D3DRENDERSTATE_ZENABLE] = TRUE;
		rs[D3DRENDERSTATE_FILLMODE] = D3DFILL_SOLID;
		rs[D3DRENDERSTATE_SHADEMODE] = D3DSHADE_GOURAUD;
		rs[D3DRENDERSTATE_ZWRITEENABLE] = TRUE;
		rs[D3DRENDERSTATE_TEXTUREMAG] = D3DFILTER_NEAREST;
		rs[D3DRENDERSTATE_TEXTUREMIN] = D3DFILTER_NEAREST;
		rs[D3DRENDERSTATE_SRCBLEND] = D3DBLEND_ONE;
		rs[D3DRENDERSTATE_DESTBLEND] = D3DBLEND_ZERO;
		rs[D3DRENDERSTATE_TEXTUREMAPBLEND] = D3DTBLEND_MODULATE;
		rs[D3DRENDERSTATE_CULLMODE] = D3DCULL_CCW;
		rs[D3DRENDERSTATE_ZFUNC] = D3DCMP_LESSEQUAL;
		rs[D3DRENDERSTATE_ALPHAFUNC] = D3DCMP_ALWAYS;
		rs[D3DRENDERSTATE_SPECULARENABLE] = TRUE;
		rs[D3DRENDERSTATE_TEXTUREADDRESS] = D3DTADDRESS_WRAP;
		rs[D3DRENDERSTATE_TEXTUREADDRESSU] = rs[D3DRENDERSTATE_TEXTUREADDRESSV] = D3DTADDRESS_WRAP;
		rs[D3DRENDERSTATE_FOGTABLEEND] = 0x3f800000; // 1.0f
		rs[D3DRENDERSTATE_FOGTABLEDENSITY] = 0x3f800000;
	}

	RState state()
	{
		RState s;
		DWORD th = rs[D3DRENDERSTATE_TEXTUREHANDLE];
		s.tex = th && th < g_texh.size() ? g_texh[th] : nullptr;
		s.blend_on = rs[D3DRENDERSTATE_ALPHABLENDENABLE];
		s.src = rs[D3DRENDERSTATE_SRCBLEND], s.dst = rs[D3DRENDERSTATE_DESTBLEND];
		s.zenable = rs[D3DRENDERSTATE_ZENABLE], s.zwrite = rs[D3DRENDERSTATE_ZWRITEENABLE], s.zfunc = rs[D3DRENDERSTATE_ZFUNC];
		s.atest = rs[D3DRENDERSTATE_ALPHATESTENABLE], s.afunc = rs[D3DRENDERSTATE_ALPHAFUNC], s.aref = rs[D3DRENDERSTATE_ALPHAREF];
		s.ckey = rs[D3DRENDERSTATE_COLORKEYENABLE], s.mapblend = rs[D3DRENDERSTATE_TEXTUREMAPBLEND];
		s.shade = rs[D3DRENDERSTATE_SHADEMODE], s.cull = rs[D3DRENDERSTATE_CULLMODE];
		s.spec = rs[D3DRENDERSTATE_SPECULARENABLE], s.fog = rs[D3DRENDERSTATE_FOGENABLE];
		s.fogcolor = rs[D3DRENDERSTATE_FOGCOLOR], s.fogtable = rs[D3DRENDERSTATE_FOGTABLEMODE];
		memcpy(&s.fogstart, &rs[D3DRENDERSTATE_FOGTABLESTART], 4);
		memcpy(&s.fogend, &rs[D3DRENDERSTATE_FOGTABLEEND], 4);
		memcpy(&s.fogdensity, &rs[D3DRENDERSTATE_FOGTABLEDENSITY], 4);
		s.address = rs[D3DRENDERSTATE_TEXTUREADDRESS];
		s.mag = rs[D3DRENDERSTATE_TEXTUREMAG], s.min = rs[D3DRENDERSTATE_TEXTUREMIN];
		s.zbias = rs[D3DRENDERSTATE_ZBIAS];
		return s;
	}

	STDMETHOD(QueryInterface)(REFIID iid, void** out)
	{
		if (iid == IID_IUnknown || iid == IID_IDirect3DDevice2) {
			ref++;
			*out = this;
			return S_OK;
		}
		logf("Device::QueryInterface unknown %08lx", iid.Data1);
		return E_NOINTERFACE;
	}
	STDMETHOD_(ULONG, AddRef)() { return ++ref; }
	STDMETHOD_(ULONG, Release)() { return ref > 1 ? --ref : 1; }
	STDMETHOD(GetCaps)(LPD3DDEVICEDESC hal, LPD3DDEVICEDESC hel)
	{
		if (hal) fill_devdesc(hal, true);
		if (hel) fill_devdesc(hel, false);
		return D3D_OK;
	}
	STDMETHOD(SwapTextureHandles)(LPDIRECT3DTEXTURE2 a, LPDIRECT3DTEXTURE2 b)
	{
		Surface* sa = ((Tex2Face*)a)->s;
		Surface* sb = ((Tex2Face*)b)->s;
		std::swap(sa->handle, sb->handle);
		if (sa->handle) g_texh[sa->handle] = sa;
		if (sb->handle) g_texh[sb->handle] = sb;
		return D3D_OK;
	}
	STDMETHOD(GetStats)(LPD3DSTATS s)
	{
		if (s) memset((char*)s + 4, 0, s->dwSize > 4 ? s->dwSize - 4 : 0);
		return D3D_OK;
	}
	STDMETHOD(AddViewport)(LPDIRECT3DVIEWPORT2 v)
	{
		if (!vp) vp = (Viewport*)v;
		return D3D_OK;
	}
	STDMETHOD(DeleteViewport)(LPDIRECT3DVIEWPORT2 v)
	{
		if (vp == (Viewport*)v) vp = nullptr;
		return D3D_OK;
	}
	STDMETHOD(NextViewport)(LPDIRECT3DVIEWPORT2, LPDIRECT3DVIEWPORT2* out, DWORD)
	{
		*out = vp;
		return vp ? D3D_OK : DDERR_INVALIDPARAMS;
	}
	STDMETHOD(EnumTextureFormats)(LPD3DENUMTEXTUREFORMATSCALLBACK cb, LPVOID ctx)
	{
		for (PixFmt f : { PF_565, PF_1555, PF_4444, PF_8888 }) {
			DDSURFACEDESC d = {};
			d.dwSize = sizeof d;
			d.dwFlags = DDSD_CAPS | DDSD_PIXELFORMAT;
			d.ddsCaps.dwCaps = DDSCAPS_TEXTURE;
			pf_to_ddpf(f, d.ddpfPixelFormat);
			if (cb(&d, ctx) == DDENUMRET_CANCEL) break;
		}
		return D3D_OK;
	}
	STDMETHOD(BeginScene)() { return D3D_OK; }
	STDMETHOD(EndScene)() { return D3D_OK; }
	STDMETHOD(GetDirect3D)(LPDIRECT3D2* out)
	{
		d3d->AddRef();
		*out = d3d;
		return D3D_OK;
	}
	STDMETHOD(SetCurrentViewport)(LPDIRECT3DVIEWPORT2 v)
	{
		vp = (Viewport*)v;
		if (vp) g_viewport = { (LONG)vp->vp.dwX, (LONG)vp->vp.dwY, LONG(vp->vp.dwX + vp->vp.dwWidth), LONG(vp->vp.dwY + vp->vp.dwHeight) };
		return D3D_OK;
	}
	STDMETHOD(GetCurrentViewport)(LPDIRECT3DVIEWPORT2* out)
	{
		if (vp) vp->AddRef();
		*out = vp;
		return D3D_OK;
	}
	STDMETHOD(SetRenderTarget)(LPDIRECTDRAWSURFACE s, DWORD)
	{
		Surface* t = surf_of(s);
		if (t) g_rt = t;
		logf("SetRenderTarget %p", t);
		return D3D_OK;
	}
	STDMETHOD(GetRenderTarget)(LPDIRECTDRAWSURFACE* out)
	{
		if (!g_rt) return DDERR_INVALIDOBJECT;
		g_rt->ref++;
		*out = (LPDIRECTDRAWSURFACE)g_rt->face(1);
		return D3D_OK;
	}
	STDMETHOD(Begin)(D3DPRIMITIVETYPE pt, D3DVERTEXTYPE vt, DWORD)
	{
		if (vt != D3DVT_TLVERTEX) LOGONCE("Begin: vertex type %d unsupported", (int)vt);
		imm_pt = pt, imm_indexed = false;
		imm_v.clear(), imm_i.clear();
		return D3D_OK;
	}
	STDMETHOD(BeginIndexed)(D3DPRIMITIVETYPE pt, D3DVERTEXTYPE vt, LPVOID v, DWORD n, DWORD)
	{
		imm_pt = pt, imm_indexed = true;
		imm_v.assign((TLV*)v, (TLV*)v + n);
		imm_i.clear();
		return D3D_OK;
	}
	STDMETHOD(Vertex)(LPVOID v)
	{
		imm_v.push_back(*(TLV*)v);
		return D3D_OK;
	}
	STDMETHOD(Index)(WORD i)
	{
		imm_i.push_back(i);
		return D3D_OK;
	}
	STDMETHOD(End)(DWORD)
	{
		if (imm_indexed) return DrawIndexedPrimitive(imm_pt, D3DVT_TLVERTEX, imm_v.data(), (DWORD)imm_v.size(), imm_i.data(), (DWORD)imm_i.size(), 0);
		return DrawPrimitive(imm_pt, D3DVT_TLVERTEX, imm_v.data(), (DWORD)imm_v.size(), 0);
	}
	STDMETHOD(GetRenderState)(D3DRENDERSTATETYPE s, LPDWORD v)
	{
		if ((DWORD)s >= 256) return DDERR_INVALIDPARAMS;
		*v = rs[s];
		return D3D_OK;
	}
	STDMETHOD(SetRenderState)(D3DRENDERSTATETYPE s, DWORD v)
	{
		if ((DWORD)s >= 256) return DDERR_INVALIDPARAMS;
		static uint8_t seen[256];
		if (!seen[s]) seen[s] = 1, logf("first SetRenderState %s = %lu", rs_name(s), v);
		rs[s] = v;
		if (s == D3DRENDERSTATE_TEXTUREADDRESS) rs[D3DRENDERSTATE_TEXTUREADDRESSU] = rs[D3DRENDERSTATE_TEXTUREADDRESSV] = v;
		return D3D_OK;
	}
	STDMETHOD(GetLightState)(D3DLIGHTSTATETYPE, LPDWORD v)
	{
		*v = 0;
		return D3D_OK;
	}
	STDMETHOD(SetLightState)(D3DLIGHTSTATETYPE s, DWORD v)
	{
		LOGONCE("SetLightState %d = %lu", (int)s, v);
		return D3D_OK;
	}
	STDMETHOD(SetTransform)(D3DTRANSFORMSTATETYPE t, LPD3DMATRIX m)
	{
		if ((int)t >= 1 && (int)t <= 3 && m) mats[t] = *m;
		return D3D_OK;
	}
	STDMETHOD(GetTransform)(D3DTRANSFORMSTATETYPE t, LPD3DMATRIX m)
	{
		if ((int)t >= 1 && (int)t <= 3 && m) *m = mats[t];
		return D3D_OK;
	}
	STDMETHOD(MultiplyTransform)(D3DTRANSFORMSTATETYPE, LPD3DMATRIX) { return D3D_OK; }
	STDMETHOD(DrawPrimitive)(D3DPRIMITIVETYPE pt, D3DVERTEXTYPE vt, LPVOID v, DWORD n, DWORD)
	{
		if (vt != D3DVT_TLVERTEX) {
			LOGONCE("DrawPrimitive: vertex type %d unsupported", (int)vt);
			return D3D_OK;
		}
		CmdKind k = pt == D3DPT_LINELIST || pt == D3DPT_LINESTRIP ? CMD_LINES : pt == D3DPT_POINTLIST ? CMD_POINTS : CMD_TRIS;
		r_draw(k, state(), (const TLV*)v, n, nullptr, 0, pt);
		stat_draws++;
		return D3D_OK;
	}
	STDMETHOD(DrawIndexedPrimitive)(D3DPRIMITIVETYPE pt, D3DVERTEXTYPE vt, LPVOID v, DWORD n, LPWORD idx, DWORD ni, DWORD)
	{
		if (vt != D3DVT_TLVERTEX) {
			LOGONCE("DrawIndexedPrimitive: vertex type %d unsupported", (int)vt);
			return D3D_OK;
		}
		CmdKind k = pt == D3DPT_LINELIST || pt == D3DPT_LINESTRIP ? CMD_LINES : pt == D3DPT_POINTLIST ? CMD_POINTS : CMD_TRIS;
		r_draw(k, state(), (const TLV*)v, n, idx, ni, pt);
		stat_draws++;
		return D3D_OK;
	}
	STDMETHOD(SetClipStatus)(LPD3DCLIPSTATUS) { return D3D_OK; }
	STDMETHOD(GetClipStatus)(LPD3DCLIPSTATUS s)
	{
		if (s) memset(s, 0, sizeof *s);
		return D3D_OK;
	}
};

struct D3D2 : IDirect3D2 {
	DDraw* dd;
	Device* dev = nullptr;
	STDMETHOD(QueryInterface)(REFIID iid, void** out)
	{
		if (iid == IID_IDirect3D2 || iid == IID_IUnknown) {
			*out = this;
			return S_OK;
		}
		return dd->face(1)->QueryInterface(iid, out);
	}
	STDMETHOD_(ULONG, AddRef)() { return 2; }
	STDMETHOD_(ULONG, Release)() { return 1; }
	STDMETHOD(EnumDevices)(LPD3DENUMDEVICESCALLBACK cb, LPVOID ctx)
	{
		D3DDEVICEDESC hal = {}, hel = {};
		hal.dwSize = hel.dwSize = sizeof hal;
		fill_devdesc(&hal, true);
		fill_devdesc(&hel, false);
		GUID g = IID_IDirect3DHALDevice;
		cb(&g, (LPSTR) "poptb-hd OpenGL", (LPSTR) "Direct3D HAL", &hal, &hel, ctx);
		return D3D_OK;
	}
	STDMETHOD(CreateLight)(LPDIRECT3DLIGHT* out, IUnknown*)
	{
		*out = new Light();
		return D3D_OK;
	}
	STDMETHOD(CreateMaterial)(LPDIRECT3DMATERIAL2* out, IUnknown*)
	{
		*out = new Material();
		return D3D_OK;
	}
	STDMETHOD(CreateViewport)(LPDIRECT3DVIEWPORT2* out, IUnknown*)
	{
		*out = new Viewport();
		return D3D_OK;
	}
	STDMETHOD(FindDevice)(LPD3DFINDDEVICESEARCH, LPD3DFINDDEVICERESULT r)
	{
		if (!r) return DDERR_INVALIDPARAMS;
		// D3DFINDDEVICERESULT: dwSize, guid, then the hardware and software descriptions; the game's size decides theirs
		DWORD descsize = (r->dwSize - sizeof(DWORD) - sizeof(GUID)) / 2;
		r->guid = IID_IDirect3DHALDevice;
		BYTE* p = (BYTE*)r + sizeof(DWORD) + sizeof(GUID);
		D3DDEVICEDESC hal = {}, hel = {};
		hal.dwSize = hel.dwSize = descsize;
		fill_devdesc(&hal, true);
		fill_devdesc(&hel, false);
		memcpy(p, &hal, std::min<DWORD>(descsize, sizeof hal));
		memcpy(p + descsize, &hel, std::min<DWORD>(descsize, sizeof hel));
		logf("FindDevice (result size %lu)", r->dwSize);
		return D3D_OK;
	}
	STDMETHOD(CreateDevice)(REFCLSID, LPDIRECTDRAWSURFACE target, LPDIRECT3DDEVICE2* out)
	{
		Surface* t = surf_of(target);
		logf("CreateDevice on %dx%d surface", t ? t->w : 0, t ? t->h : 0);
		if (!dev) {
			dev = new Device();
			dev->d3d = this;
		} else dev->ref++;
		if (t) g_rt = t;
		*out = dev;
		return D3D_OK;
	}
};

IUnknown* d3d2_get(DDraw* dd)
{
	if (!dd->d3d) {
		dd->d3d = new D3D2();
		dd->d3d->dd = dd;
	}
	return dd->d3d;
}

// ---------------------------------------------------------------- texture faces
static HRESULT tex_handle(Surface* s, LPD3DTEXTUREHANDLE out)
{
	if (!s->handle) {
		s->handle = (DWORD)g_texh.size();
		g_texh.push_back(s);
	}
	*out = s->handle;
	return D3D_OK;
}
static void tex_load(Surface* d, Surface* s)
{
	if (!s || s == d) return;
	if (s->w != d->w || s->h != d->h || s->fmt != d->fmt) {
		LOGONCE("Texture::Load size/format mismatch %dx%d/%d -> %dx%d/%d", s->w, s->h, s->fmt, d->w, d->h, d->fmt);
		return;
	}
	d->mem = s->mem;
	d->has_ck = s->has_ck, d->ck = s->ck;
	if (s->pal && s->pal != d->pal) {
		if (d->pal) d->pal->Release();
		d->pal = s->pal;
		d->pal->AddRef();
	}
	d->dirty = true;
}
DWORD tex_handle_for(Surface* s)
{
	D3DTEXTUREHANDLE h = 0;
	tex_handle(s, &h);
	return h;
}
void tex_forget(Surface* s)
{
	if (s->handle && s->handle < g_texh.size() && g_texh[s->handle] == s) g_texh[s->handle] = nullptr;
}

HRESULT Tex1Face::QueryInterface(REFIID iid, void** out) { return s->f[0].QueryInterface(iid, out); }
ULONG Tex1Face::AddRef() { return ++s->ref; }
ULONG Tex1Face::Release() { return s->f[0].Release(); }
HRESULT Tex1Face::Initialize(LPDIRECT3DDEVICE, LPDIRECTDRAWSURFACE) { return DDERR_ALREADYINITIALIZED; }
HRESULT Tex1Face::GetHandle(LPDIRECT3DDEVICE, LPD3DTEXTUREHANDLE out) { return tex_handle(s, out); }
HRESULT Tex1Face::PaletteChanged(DWORD, DWORD)
{
	s->dirty = true;
	return D3D_OK;
}
HRESULT Tex1Face::Load(LPDIRECT3DTEXTURE src)
{
	tex_load(s, src ? ((Tex1Face*)src)->s : nullptr);
	return D3D_OK;
}
HRESULT Tex1Face::Unload() { return D3D_OK; }

HRESULT Tex2Face::QueryInterface(REFIID iid, void** out) { return s->f[0].QueryInterface(iid, out); }
ULONG Tex2Face::AddRef() { return ++s->ref; }
ULONG Tex2Face::Release() { return s->f[0].Release(); }
HRESULT Tex2Face::GetHandle(LPDIRECT3DDEVICE2, LPD3DTEXTUREHANDLE out) { return tex_handle(s, out); }
HRESULT Tex2Face::PaletteChanged(DWORD, DWORD)
{
	s->dirty = true;
	return D3D_OK;
}
HRESULT Tex2Face::Load(LPDIRECT3DTEXTURE2 src)
{
	tex_load(s, src ? ((Tex2Face*)src)->s : nullptr);
	return D3D_OK;
}
