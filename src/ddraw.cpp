// DirectDraw: the DirectDraw object, surfaces (CPU memory), palettes, clippers, gamma, software blits.
#include "pophd.h"
#include <algorithm>
#include <cstring>

DDraw* g_dd;
Surface* g_rt; // the Direct3D render target (back buffer), set by d3d.cpp
static void* g_surf_vtbl;
static std::vector<Surface*> g_surfaces;

// ---------------------------------------------------------------- pixel formats
int pf_bpp(PixFmt f)
{
	switch (f) {
	case PF_P8: return 1;
	case PF_8888: case PF_X888: case PF_Z32: return 4;
	default: return 2;
	}
}

void pf_to_ddpf(PixFmt f, DDPIXELFORMAT& p)
{
	memset(&p, 0, sizeof p);
	p.dwSize = sizeof p;
	p.dwFlags = DDPF_RGB;
	switch (f) {
	case PF_P8: p.dwFlags |= DDPF_PALETTEINDEXED8; p.dwRGBBitCount = 8; break;
	case PF_565: p.dwRGBBitCount = 16; p.dwRBitMask = 0xF800; p.dwGBitMask = 0x07E0; p.dwBBitMask = 0x001F; break;
	case PF_555: p.dwRGBBitCount = 16; p.dwRBitMask = 0x7C00; p.dwGBitMask = 0x03E0; p.dwBBitMask = 0x001F; break;
	case PF_1555:
		p.dwFlags |= DDPF_ALPHAPIXELS; p.dwRGBBitCount = 16;
		p.dwRBitMask = 0x7C00; p.dwGBitMask = 0x03E0; p.dwBBitMask = 0x001F; p.dwRGBAlphaBitMask = 0x8000; break;
	case PF_4444:
		p.dwFlags |= DDPF_ALPHAPIXELS; p.dwRGBBitCount = 16;
		p.dwRBitMask = 0x0F00; p.dwGBitMask = 0x00F0; p.dwBBitMask = 0x000F; p.dwRGBAlphaBitMask = 0xF000; break;
	case PF_8888:
		p.dwFlags |= DDPF_ALPHAPIXELS; p.dwRGBBitCount = 32;
		p.dwRBitMask = 0xFF0000; p.dwGBitMask = 0xFF00; p.dwBBitMask = 0xFF; p.dwRGBAlphaBitMask = 0xFF000000; break;
	case PF_X888: p.dwRGBBitCount = 32; p.dwRBitMask = 0xFF0000; p.dwGBitMask = 0xFF00; p.dwBBitMask = 0xFF; break;
	case PF_Z16: p.dwFlags = DDPF_ZBUFFER; p.dwRGBBitCount = 16; p.dwRBitMask = 0xFFFF; break; // dwZBufferBitDepth, dwZBitMask
	case PF_Z32: p.dwFlags = DDPF_ZBUFFER; p.dwRGBBitCount = 32; p.dwRBitMask = 0xFFFFFF00; break;
	}
}

PixFmt pf_from_ddpf(const DDPIXELFORMAT& p)
{
	if (p.dwFlags & DDPF_ZBUFFER) return p.dwRGBBitCount > 16 ? PF_Z32 : PF_Z16;
	if (p.dwFlags & DDPF_PALETTEINDEXED8) return PF_P8;
	if (p.dwRGBBitCount == 32) return (p.dwFlags & DDPF_ALPHAPIXELS) ? PF_8888 : PF_X888;
	if (p.dwRGBBitCount == 16) {
		if (p.dwFlags & DDPF_ALPHAPIXELS) return p.dwRGBAlphaBitMask == 0xF000 ? PF_4444 : PF_1555;
		return p.dwGBitMask == 0x07E0 ? PF_565 : PF_555;
	}
	return PF_565;
}

static PixFmt mode_fmt(int bpp) { return bpp == 8 ? PF_P8 : bpp == 32 ? PF_X888 : PF_565; }

// DDSURFACEDESC is DDSURFACEDESC2 up to ddsCaps (offset 104), which is 4 bytes instead of 16.
static void desc_in(const void* in, DDSURFACEDESC2& out)
{
	memset(&out, 0, sizeof out);
	DWORD size = *(const DWORD*)in;
	if (size >= sizeof(DDSURFACEDESC2)) memcpy(&out, in, sizeof out);
	else {
		memcpy(&out, in, 104);
		out.ddsCaps.dwCaps = ((const DDSURFACEDESC*)in)->ddsCaps.dwCaps;
	}
	out.dwSize = sizeof out;
}

static void desc_out(const DDSURFACEDESC2& in, void* out, bool v2)
{
	if (v2) {
		memcpy(out, &in, sizeof in);
		return;
	}
	DDSURFACEDESC* d = (DDSURFACEDESC*)out;
	memcpy(d, &in, 104);
	d->dwSize = sizeof(DDSURFACEDESC);
	d->ddsCaps.dwCaps = in.ddsCaps.dwCaps;
}

// ---------------------------------------------------------------- surfaces
Surface::Surface()
{
	for (int i = 0; i < 4; i++) f[i].s = this, f[i].ver = i + 1;
	t1.s = t2.s = g.s = this;
	if (!g_surf_vtbl) g_surf_vtbl = *(void**)&f[0];
	g_surfaces.push_back(this);
}

Surface::~Surface()
{
	r_release_texture(this);
	tex_forget(this);
	if (dc) {
		SelectObject(dc, olddib);
		DeleteDC(dc);
	}
	if (dib) DeleteObject(dib);
	if (pal) pal->Release();
	if (zbuf) zbuf->ref--, zbuf = nullptr;
	if (g_rt == this) g_rt = nullptr;
	g_surfaces.erase(std::find(g_surfaces.begin(), g_surfaces.end(), this));
}

void Surface::alloc()
{
	pitch = (w * pf_bpp(fmt) + 7) & ~7;
	mem.assign((size_t)pitch * h, 0);
	desc.dwFlags |= DDSD_WIDTH | DDSD_HEIGHT | DDSD_PITCH | DDSD_PIXELFORMAT | DDSD_CAPS;
	desc.dwWidth = w;
	desc.dwHeight = h;
	desc.lPitch = pitch;
	pf_to_ddpf(fmt, desc.ddpfPixelFormat);
	if (fmt == PF_Z16 || fmt == PF_Z32) desc.dwMipMapCount = fmt == PF_Z16 ? 16 : 32;
}

Surface* surf_of(void* face)
{
	if (!face || *(void**)face != g_surf_vtbl) return nullptr;
	return ((SurfFace*)face)->s;
}

static void release_surface(Surface* s)
{
	if (--s->ref > 0) return;
	if (s->back && s->back->chain_owner == s) {
		Surface* b = s->back;
		s->back = nullptr;
		b->chain_owner = nullptr;
		b->back = nullptr;
		if (--b->ref <= 0) delete b;
	}
	if (g_dd && g_dd->primary == s) g_dd->primary = nullptr;
	delete s;
}

HRESULT SurfFace::QueryInterface(REFIID iid, void** out)
{
	if (!out) return E_POINTER;
	*out = nullptr;
	if (iid == IID_IUnknown || iid == IID_IDirectDrawSurface) *out = s->face(1);
	else if (iid == IID_IDirectDrawSurface2) *out = s->face(2);
	else if (iid == IID_IDirectDrawSurface3) *out = s->face(3);
	else if (iid == IID_IDirectDrawSurface4) *out = s->face(4);
	else if (iid == IID_IDirect3DTexture) *out = &s->t1;
	else if (iid == IID_IDirect3DTexture2) *out = &s->t2;
	else if (iid == IID_IDirectDrawGammaControl) *out = &s->g;
	else {
		logf("Surface::QueryInterface unknown %08lx-%04x", iid.Data1, iid.Data2);
		return E_NOINTERFACE;
	}
	s->ref++;
	return S_OK;
}
ULONG SurfFace::AddRef() { return ++s->ref; }
ULONG SurfFace::Release()
{
	ULONG r = s->ref - 1;
	release_surface(s);
	return r;
}

HRESULT SurfFace::AddAttachedSurface(LPDIRECTDRAWSURFACE4 a)
{
	Surface* z = surf_of(a);
	if (!z) return DDERR_INVALIDPARAMS;
	if (z->zbuffer) {
		if (s->zbuf) s->zbuf->ref--;
		s->zbuf = z;
		z->ref++;
		return DD_OK;
	}
	logf("AddAttachedSurface: non-z attach (%dx%d)", z->w, z->h);
	return DDERR_CANNOTATTACHSURFACE;
}
HRESULT SurfFace::AddOverlayDirtyRect(LPRECT) { return DD_OK; }

// ---------------------------------------------------------------- blits
static bool clip_rects(RECT& dr, RECT& sr, int dw, int dh, bool stretch)
{
	// clip the destination to the surface, moving the source edge by the same scaled amount
	float sx = stretch ? float(sr.right - sr.left) / float(dr.right - dr.left) : 1.f;
	float sy = stretch ? float(sr.bottom - sr.top) / float(dr.bottom - dr.top) : 1.f;
	if (dr.left < 0) sr.left += LONG(-dr.left * sx), dr.left = 0;
	if (dr.top < 0) sr.top += LONG(-dr.top * sy), dr.top = 0;
	if (dr.right > dw) sr.right -= LONG((dr.right - dw) * sx), dr.right = dw;
	if (dr.bottom > dh) sr.bottom -= LONG((dr.bottom - dh) * sy), dr.bottom = dh;
	return dr.right > dr.left && dr.bottom > dr.top && sr.right > sr.left && sr.bottom > sr.top;
}

static inline uint32_t px_get(const uint8_t* p, int bpp)
{
	return bpp == 1 ? *p : bpp == 2 ? *(const uint16_t*)p : *(const uint32_t*)p;
}
static inline void px_set(uint8_t* p, int bpp, uint32_t v)
{
	if (bpp == 1) *p = (uint8_t)v;
	else if (bpp == 2) *(uint16_t*)p = (uint16_t)v;
	else *(uint32_t*)p = v;
}

static void fill_rect(Surface* d, RECT r, uint32_t color)
{
	r.left = std::max<LONG>(r.left, 0), r.top = std::max<LONG>(r.top, 0);
	r.right = std::min<LONG>(r.right, d->w), r.bottom = std::min<LONG>(r.bottom, d->h);
	int bpp = pf_bpp(d->fmt);
	for (int y = r.top; y < r.bottom; y++) {
		uint8_t* p = d->row(y) + r.left * bpp;
		if (bpp == 1) memset(p, (int)color, r.right - r.left);
		else for (int x = r.left; x < r.right; x++, p += bpp) px_set(p, bpp, color);
	}
}

static void blit(Surface* d, RECT dr, Surface* s, RECT sr, bool key, uint32_t klo, uint32_t khi, bool mx, bool my)
{
	int bpp = pf_bpp(d->fmt);
	if (pf_bpp(s->fmt) != bpp) {
		LOGONCE("blit: format mismatch %d -> %d bytes", pf_bpp(s->fmt), bpp);
		return;
	}
	RECT odr = dr, osr = sr;
	bool stretch = (dr.right - dr.left) != (sr.right - sr.left) || (dr.bottom - dr.top) != (sr.bottom - sr.top);
	if (!clip_rects(dr, sr, d->w, d->h, stretch)) return;
	sr.right = std::min<LONG>(sr.right, s->w), sr.bottom = std::min<LONG>(sr.bottom, s->h);
	if (sr.left < 0 || sr.top < 0 || sr.right <= sr.left || sr.bottom <= sr.top) return;
	int w = dr.right - dr.left, h = dr.bottom - dr.top;
	if (!stretch && !key && !mx && !my) {
		w = std::min<int>(w, sr.right - sr.left), h = std::min<int>(h, sr.bottom - sr.top);
		if (d == s && dr.top > sr.top) // overlapping, copy bottom-up
			for (int y = h - 1; y >= 0; y--) memmove(d->row(dr.top + y) + dr.left * bpp, s->row(sr.top + y) + sr.left * bpp, (size_t)w * bpp);
		else
			for (int y = 0; y < h; y++) memmove(d->row(dr.top + y) + dr.left * bpp, s->row(sr.top + y) + sr.left * bpp, (size_t)w * bpp);
		return;
	}
	std::vector<uint8_t> tmp;
	if (d == s) { // overlapping stretch: read from a copy
		tmp = s->mem;
	}
	const uint8_t* src = d == s ? tmp.data() : s->mem.data();
	// source position per destination pixel, from the unclipped rectangles
	float fx = float(osr.right - osr.left) / float(odr.right - odr.left);
	float fy = float(osr.bottom - osr.top) / float(odr.bottom - odr.top);
	for (int y = 0; y < h; y++) {
		int dy = dr.top + y;
		int syo = int((dy - odr.top + 0.5f) * fy);
		int sy = my ? osr.bottom - 1 - syo : osr.top + syo;
		if (sy < 0 || sy >= s->h) continue;
		const uint8_t* srow = src + (size_t)sy * s->pitch;
		uint8_t* drow = d->row(dy);
		for (int x = 0; x < w; x++) {
			int dx = dr.left + x;
			int sxo = int((dx - odr.left + 0.5f) * fx);
			int sx = mx ? osr.right - 1 - sxo : osr.left + sxo;
			if (sx < 0 || sx >= s->w) continue;
			uint32_t v = px_get(srow + sx * bpp, bpp);
			if (key && v >= klo && v <= khi) continue;
			px_set(drow + dx * bpp, bpp, v);
		}
	}
}

static void touched(Surface* d)
{
	d->uniq++;
	if (d->texture) d->dirty = true;
}

static void present_from(Surface* d, Surface* src)
{
	// a blit or lock on the primary surface shows `src` (the back buffer, or the primary itself)
	r_present(src);
}

HRESULT SurfFace::Blt(LPRECT dst, LPDIRECTDRAWSURFACE4 srcface, LPRECT srcrect, DWORD flags, LPDDBLTFX fx)
{
	Surface* d = s;
	Surface* src = surf_of(srcface);
	RECT dr = dst ? *dst : RECT{ 0, 0, d->w, d->h };
	if (d->primary) {
		// windowed mode: the game blits its back buffer to the primary (screen coordinates); just show it
		if (src) present_from(d, src);
		return DD_OK;
	}
	if (flags & DDBLT_COLORFILL) {
		if (!fx) return DDERR_INVALIDPARAMS;
		fill_rect(d, dr, fx->dwFillColor);
		if (d == g_rt) r_clear(D3DCLEAR_TARGET, 0xff000000, 1.f, &dr, 1, false); // the 3D layer gets cleared too
		touched(d);
		return DD_OK;
	}
	if (flags & DDBLT_DEPTHFILL) {
		if (d->zbuffer) r_clear(D3DCLEAR_ZBUFFER, 0, fx ? fx->dwFillDepth / 65535.f : 1.f, &dr, 1, false);
		return DD_OK;
	}
	if (!src) {
		LOGONCE("Blt: no source, flags %08lx", flags);
		return DD_OK;
	}
	RECT sr = srcrect ? *srcrect : RECT{ 0, 0, src->w, src->h };
	bool key = false;
	uint32_t klo = 0, khi = 0;
	if ((flags & DDBLT_KEYSRCOVERRIDE) && fx) key = true, klo = fx->ddckSrcColorkey.dwColorSpaceLowValue, khi = fx->ddckSrcColorkey.dwColorSpaceHighValue;
	else if ((flags & DDBLT_KEYSRC) && src->has_ck) key = true, klo = src->ck.dwColorSpaceLowValue, khi = src->ck.dwColorSpaceHighValue;
	if (key && khi < klo) khi = klo;
	bool mx = false, my = false;
	if ((flags & DDBLT_DDFX) && fx) mx = (fx->dwDDFX & DDBLTFX_MIRRORLEFTRIGHT) != 0, my = (fx->dwDDFX & DDBLTFX_MIRRORUPDOWN) != 0;
	blit(d, dr, src, sr, key, klo, khi, mx, my);
	touched(d);
	return DD_OK;
}
HRESULT SurfFace::BltBatch(LPDDBLTBATCH, DWORD, DWORD) { return DDERR_UNSUPPORTED; }
HRESULT SurfFace::BltFast(DWORD x, DWORD y, LPDIRECTDRAWSURFACE4 srcface, LPRECT srcrect, DWORD flags)
{
	Surface* src = surf_of(srcface);
	if (!src) return DDERR_INVALIDPARAMS;
	RECT sr = srcrect ? *srcrect : RECT{ 0, 0, src->w, src->h };
	RECT dr = { (LONG)x, (LONG)y, LONG(x + sr.right - sr.left), LONG(y + sr.bottom - sr.top) };
	if (s->primary) {
		present_from(s, src);
		return DD_OK;
	}
	bool key = (flags & DDBLTFAST_SRCCOLORKEY) && src->has_ck;
	uint32_t klo = src->ck.dwColorSpaceLowValue, khi = std::max<uint32_t>(src->ck.dwColorSpaceHighValue, klo);
	blit(s, dr, src, sr, key, klo, khi, false, false);
	touched(s);
	return DD_OK;
}

HRESULT SurfFace::DeleteAttachedSurface(DWORD, LPDIRECTDRAWSURFACE4 a)
{
	Surface* z = surf_of(a);
	if (z && z == s->zbuf) {
		s->zbuf = nullptr;
		z->ref--;
	}
	return DD_OK;
}

HRESULT SurfFace::EnumAttachedSurfaces(LPVOID ctx, LPDDENUMSURFACESCALLBACK2 cb)
{
	Surface* list[2] = { s->back && s->back != s ? s->back : nullptr, s->zbuf };
	for (Surface* a : list) {
		if (!a) continue;
		a->ref++;
		DDSURFACEDESC2 d2 = a->desc;
		DDSURFACEDESC d1;
		desc_out(d2, &d1, false);
		if (cb((LPDIRECTDRAWSURFACE4)a->face(ver), ver == 4 ? &d2 : (LPDDSURFACEDESC2)&d1, ctx) == DDENUMRET_CANCEL) break;
	}
	return DD_OK;
}
HRESULT SurfFace::EnumOverlayZOrders(DWORD, LPVOID, LPDDENUMSURFACESCALLBACK2) { return DD_OK; }

HRESULT SurfFace::Flip(LPDIRECTDRAWSURFACE4, DWORD)
{
	Surface* b = s->back;
	if (!b) return DDERR_NOTFLIPPABLE;
	r_present(b);
	std::swap(s->mem, b->mem); // flip semantics: the game now draws over the frame before
	return DD_OK;
}

HRESULT SurfFace::GetAttachedSurface(LPDDSCAPS2 caps, LPDIRECTDRAWSURFACE4* out)
{
	if (!caps || !out) return DDERR_INVALIDPARAMS;
	Surface* a = nullptr;
	if ((caps->dwCaps & DDSCAPS_ZBUFFER) && s->zbuf) a = s->zbuf;
	else if ((caps->dwCaps & (DDSCAPS_BACKBUFFER | DDSCAPS_FLIP)) && s->back) a = s->back;
	if (!a) return DDERR_NOTFOUND;
	a->ref++;
	*out = (LPDIRECTDRAWSURFACE4)a->face(ver);
	return DD_OK;
}
HRESULT SurfFace::GetBltStatus(DWORD) { return DD_OK; }
HRESULT SurfFace::GetCaps(LPDDSCAPS2 caps)
{
	if (!caps) return DDERR_INVALIDPARAMS;
	if (ver == 4) *caps = s->desc.ddsCaps;
	else caps->dwCaps = s->desc.ddsCaps.dwCaps;
	return DD_OK;
}
HRESULT SurfFace::GetClipper(LPDIRECTDRAWCLIPPER* out)
{
	if (!s->clipper) return DDERR_NOCLIPPERATTACHED;
	s->clipper->AddRef();
	*out = s->clipper;
	return DD_OK;
}
HRESULT SurfFace::GetColorKey(DWORD, LPDDCOLORKEY k)
{
	if (!s->has_ck) return DDERR_NOCOLORKEY;
	*k = s->ck;
	return DD_OK;
}

HRESULT SurfFace::GetDC(HDC* out)
{
	int bpp = pf_bpp(s->fmt);
	if (!s->dib) {
		struct { BITMAPINFOHEADER h; DWORD extra[256]; } bi = {};
		bi.h.biSize = sizeof bi.h;
		bi.h.biWidth = s->pitch / bpp;
		bi.h.biHeight = -s->h;
		bi.h.biPlanes = 1;
		bi.h.biBitCount = WORD(bpp * 8);
		if (bpp == 2) {
			bi.h.biCompression = BI_BITFIELDS;
			bool is565 = s->fmt == PF_565;
			bi.extra[0] = is565 ? 0xF800 : 0x7C00, bi.extra[1] = is565 ? 0x07E0 : 0x03E0, bi.extra[2] = 0x1F;
		}
		HDC screen = ::GetDC(nullptr);
		s->dib = CreateDIBSection(screen, (BITMAPINFO*)&bi, DIB_RGB_COLORS, &s->dibbits, nullptr, 0);
		::ReleaseDC(nullptr, screen);
		s->dc = CreateCompatibleDC(nullptr);
		s->olddib = (HBITMAP)SelectObject(s->dc, s->dib);
	}
	if (bpp == 1) {
		Palette* p = s->pal ? s->pal : (g_dd && g_dd->primary ? g_dd->primary->pal : nullptr);
		if (p) {
			RGBQUAD q[256];
			for (int i = 0; i < 256; i++) q[i] = { p->e[i].peBlue, p->e[i].peGreen, p->e[i].peRed, 0 };
			SetDIBColorTable(s->dc, 0, 256, q);
		}
	}
	GdiFlush();
	memcpy(s->dibbits, s->mem.data(), s->mem.size());
	*out = s->dc;
	return DD_OK;
}
HRESULT SurfFace::ReleaseDC(HDC)
{
	GdiFlush();
	if (s->dibbits) memcpy(s->mem.data(), s->dibbits, s->mem.size());
	touched(s);
	if (s->primary) r_present(s);
	return DD_OK;
}
HRESULT SurfFace::GetFlipStatus(DWORD) { return DD_OK; }
HRESULT SurfFace::GetOverlayPosition(LPLONG, LPLONG) { return DDERR_NOTAOVERLAYSURFACE; }
HRESULT SurfFace::GetPalette(LPDIRECTDRAWPALETTE* out)
{
	if (!s->pal) return DDERR_NOPALETTEATTACHED;
	s->pal->AddRef();
	*out = s->pal;
	return DD_OK;
}
HRESULT SurfFace::GetPixelFormat(LPDDPIXELFORMAT p)
{
	*p = s->desc.ddpfPixelFormat;
	return DD_OK;
}
HRESULT SurfFace::GetSurfaceDesc(LPDDSURFACEDESC2 d)
{
	if (!d) return DDERR_INVALIDPARAMS;
	desc_out(s->desc, d, d->dwSize >= sizeof(DDSURFACEDESC2));
	return DD_OK;
}
HRESULT SurfFace::Initialize(LPDIRECTDRAW, LPDDSURFACEDESC2) { return DDERR_ALREADYINITIALIZED; }
HRESULT SurfFace::IsLost() { return DD_OK; }

HRESULT SurfFace::Lock(LPRECT r, LPDDSURFACEDESC2 d, DWORD flags, HANDLE)
{
	if (!d) return DDERR_INVALIDPARAMS;
	DDSURFACEDESC2 o = s->desc;
	uint8_t* p = s->mem.data();
	if (r) p += r->top * s->pitch + r->left * pf_bpp(s->fmt);
	o.lpSurface = p;
	o.dwFlags |= DDSD_LPSURFACE;
	desc_out(o, d, d->dwSize >= sizeof(DDSURFACEDESC2));
	s->locks++;
	return DD_OK;
}
HRESULT SurfFace::Restore() { return DD_OK; }
HRESULT SurfFace::SetClipper(LPDIRECTDRAWCLIPPER c)
{
	if (s->clipper) s->clipper->Release();
	s->clipper = (Clipper*)c;
	if (c) c->AddRef();
	return DD_OK;
}
HRESULT SurfFace::SetColorKey(DWORD flags, LPDDCOLORKEY k)
{
	if (!(flags & DDCKEY_SRCBLT)) return DD_OK; // only source keys matter here
	s->has_ck = k != nullptr;
	if (k) s->ck = *k;
	touched(s);
	return DD_OK;
}
HRESULT SurfFace::SetOverlayPosition(LONG, LONG) { return DDERR_NOTAOVERLAYSURFACE; }
HRESULT SurfFace::SetPalette(LPDIRECTDRAWPALETTE p)
{
	if (s->pal) s->pal->Release();
	s->pal = (Palette*)p;
	if (p) p->AddRef();
	touched(s);
	return DD_OK;
}
HRESULT SurfFace::Unlock(LPRECT)
{
	if (s->locks > 0) s->locks--;
	touched(s);
	if (s->primary && !s->back) r_present(s); // a single primary surface the game draws to directly
	return DD_OK;
}
HRESULT SurfFace::UpdateOverlay(LPRECT, LPDIRECTDRAWSURFACE4, LPRECT, DWORD, LPDDOVERLAYFX) { return DDERR_NOTAOVERLAYSURFACE; }
HRESULT SurfFace::UpdateOverlayDisplay(DWORD) { return DDERR_NOTAOVERLAYSURFACE; }
HRESULT SurfFace::UpdateOverlayZOrder(DWORD, LPDIRECTDRAWSURFACE4) { return DDERR_NOTAOVERLAYSURFACE; }
HRESULT SurfFace::GetDDInterface(LPVOID* out)
{
	g_dd->ref++;
	*out = g_dd->face(ver == 4 ? 4 : 1);
	return DD_OK;
}
HRESULT SurfFace::PageLock(DWORD) { return DD_OK; }
HRESULT SurfFace::PageUnlock(DWORD) { return DD_OK; }
HRESULT SurfFace::SetSurfaceDesc(LPDDSURFACEDESC2, DWORD) { return DDERR_UNSUPPORTED; }
HRESULT SurfFace::SetPrivateData(REFGUID, LPVOID, DWORD, DWORD) { return DDERR_UNSUPPORTED; }
HRESULT SurfFace::GetPrivateData(REFGUID, LPVOID, LPDWORD) { return DDERR_NOTFOUND; }
HRESULT SurfFace::FreePrivateData(REFGUID) { return DDERR_NOTFOUND; }
HRESULT SurfFace::GetUniquenessValue(LPDWORD v)
{
	*v = s->uniq;
	return DD_OK;
}
HRESULT SurfFace::ChangeUniquenessValue()
{
	s->uniq++;
	return DD_OK;
}

// ---------------------------------------------------------------- gamma
HRESULT GammaFace::QueryInterface(REFIID iid, void** out) { return s->f[0].QueryInterface(iid, out); }
ULONG GammaFace::AddRef() { return ++s->ref; }
ULONG GammaFace::Release() { return s->f[0].Release(); }
static DDGAMMARAMP g_ramp;
static bool g_ramp_set;
HRESULT GammaFace::GetGammaRamp(DWORD, LPDDGAMMARAMP r)
{
	if (!g_ramp_set)
		for (int i = 0; i < 256; i++) g_ramp.red[i] = g_ramp.green[i] = g_ramp.blue[i] = WORD(i * 257);
	*r = g_ramp;
	return DD_OK;
}
HRESULT GammaFace::SetGammaRamp(DWORD, LPDDGAMMARAMP r)
{
	if (!r) return DDERR_INVALIDPARAMS;
	g_ramp = *r;
	g_ramp_set = true;
	r_set_gamma(r);
	return DD_OK;
}

// ---------------------------------------------------------------- palette & clipper
HRESULT Palette::QueryInterface(REFIID iid, void** out)
{
	if (iid == IID_IUnknown || iid == IID_IDirectDrawPalette) {
		ref++;
		*out = this;
		return S_OK;
	}
	return E_NOINTERFACE;
}
ULONG Palette::AddRef() { return ++ref; }
ULONG Palette::Release()
{
	ULONG r = --ref;
	if (!r) delete this;
	return r;
}
HRESULT Palette::GetCaps(LPDWORD c)
{
	*c = caps;
	return DD_OK;
}
HRESULT Palette::GetEntries(DWORD, DWORD start, DWORD n, LPPALETTEENTRY out)
{
	if (start + n > 256) return DDERR_INVALIDPARAMS;
	memcpy(out, e + start, n * sizeof(PALETTEENTRY));
	return DD_OK;
}
HRESULT Palette::Initialize(LPDIRECTDRAW, DWORD, LPPALETTEENTRY) { return DDERR_ALREADYINITIALIZED; }
HRESULT Palette::SetEntries(DWORD, DWORD start, DWORD n, LPPALETTEENTRY in)
{
	if (start + n > 256 || !in) return DDERR_INVALIDPARAMS;
	memcpy(e + start, in, n * sizeof(PALETTEENTRY));
	serial++;
	return DD_OK;
}

HRESULT Clipper::QueryInterface(REFIID iid, void** out)
{
	if (iid == IID_IUnknown || iid == IID_IDirectDrawClipper) {
		ref++;
		*out = this;
		return S_OK;
	}
	return E_NOINTERFACE;
}
ULONG Clipper::AddRef() { return ++ref; }
ULONG Clipper::Release()
{
	ULONG r = --ref;
	if (!r) delete this;
	return r;
}
HRESULT Clipper::GetClipList(LPRECT, LPRGNDATA, LPDWORD) { return DDERR_NOCLIPLIST; }
HRESULT Clipper::GetHWnd(HWND* h)
{
	*h = hwnd;
	return DD_OK;
}
HRESULT Clipper::Initialize(LPDIRECTDRAW, DWORD) { return DDERR_ALREADYINITIALIZED; }
HRESULT Clipper::IsClipListChanged(BOOL* b)
{
	*b = FALSE;
	return DD_OK;
}
HRESULT Clipper::SetClipList(LPRGNDATA, DWORD) { return DD_OK; }
HRESULT Clipper::SetHWnd(DWORD, HWND h)
{
	hwnd = h;
	return DD_OK;
}

// ---------------------------------------------------------------- DirectDraw
static void* g_dd1_vtbl[23];
static HRESULT __stdcall dd1_SetDisplayMode(DDraw::Face* self, DWORD w, DWORD h, DWORD bpp)
{
	return self->DDraw::Face::SetDisplayMode(w, h, bpp, 0, 0); // qualified: not through the patched vtable
}

DDraw::DDraw()
{
	for (int i = 0; i < 3; i++) f[i].d = this;
	f[0].ver = 1, f[1].ver = 2, f[2].ver = 4;
	if (!g_dd1_vtbl[0]) {
		memcpy(g_dd1_vtbl, *(void***)&f[1], sizeof g_dd1_vtbl);
		g_dd1_vtbl[21] = (void*)&dd1_SetDisplayMode; // IDirectDraw::SetDisplayMode has 3 arguments, not 5
	}
	*(void***)&f[0] = g_dd1_vtbl;
	int mw, mh;
	monitor_size(mw, mh);
	mode_w = mw, mode_h = mh, mode_bpp = 16;
}

HRESULT DDraw::Face::QueryInterface(REFIID iid, void** out)
{
	if (!out) return E_POINTER;
	*out = nullptr;
	if (iid == IID_IUnknown || iid == IID_IDirectDraw) *out = d->face(1);
	else if (iid == IID_IDirectDraw2) *out = d->face(2);
	else if (iid == IID_IDirectDraw4) *out = d->face(4);
	else if (iid == IID_IDirect3D2) {
		extern IUnknown* d3d2_get(DDraw*);
		*out = d3d2_get(d);
		return *out ? S_OK : E_NOINTERFACE;
	} else {
		logf("DirectDraw::QueryInterface unknown %08lx-%04x", iid.Data1, iid.Data2);
		return E_NOINTERFACE;
	}
	d->ref++;
	return S_OK;
}
ULONG DDraw::Face::AddRef() { return ++d->ref; }
ULONG DDraw::Face::Release()
{
	// the DirectDraw object lives as long as the process: surfaces and the device keep pointers to it
	return d->ref > 1 ? --d->ref : 1;
}
HRESULT DDraw::Face::Compact() { return DD_OK; }
HRESULT DDraw::Face::CreateClipper(DWORD, LPDIRECTDRAWCLIPPER* out, IUnknown*)
{
	*out = new Clipper();
	return DD_OK;
}
HRESULT DDraw::Face::CreatePalette(DWORD flags, LPPALETTEENTRY e, LPDIRECTDRAWPALETTE* out, IUnknown*)
{
	Palette* p = new Palette();
	p->caps = flags;
	if (e) memcpy(p->e, e, sizeof p->e);
	*out = p;
	return DD_OK;
}

HRESULT DDraw::Face::CreateSurface(LPDDSURFACEDESC2 in, LPDIRECTDRAWSURFACE4* out, IUnknown*)
{
	if (!in || !out) return DDERR_INVALIDPARAMS;
	DDSURFACEDESC2 sd;
	desc_in(in, sd);
	DWORD caps = sd.ddsCaps.dwCaps;
	Surface* s = new Surface();
	s->dd = d;
	s->desc = sd;
	s->desc.dwFlags = DDSD_CAPS;
	if (caps & DDSCAPS_PRIMARYSURFACE) {
		s->primary = true;
		s->w = d->mode_w, s->h = d->mode_h;
		s->fmt = mode_fmt(d->mode_bpp);
		s->desc.ddsCaps.dwCaps |= DDSCAPS_VISIBLE | DDSCAPS_FRONTBUFFER | DDSCAPS_VIDEOMEMORY | DDSCAPS_LOCALVIDMEM;
		d->primary = s;
	} else {
		s->w = sd.dwWidth, s->h = sd.dwHeight;
		if (caps & DDSCAPS_ZBUFFER) {
			s->zbuffer = true;
			s->fmt = (sd.dwFlags & DDSD_PIXELFORMAT) ? pf_from_ddpf(sd.ddpfPixelFormat) : (sd.dwMipMapCount > 16 ? PF_Z32 : PF_Z16);
		} else if (sd.dwFlags & DDSD_PIXELFORMAT) s->fmt = pf_from_ddpf(sd.ddpfPixelFormat);
		else s->fmt = mode_fmt(d->mode_bpp);
		s->texture = (caps & DDSCAPS_TEXTURE) != 0;
		if (!(caps & DDSCAPS_SYSTEMMEMORY)) s->desc.ddsCaps.dwCaps |= DDSCAPS_VIDEOMEMORY | DDSCAPS_LOCALVIDMEM;
	}
	if (s->w <= 0 || s->h <= 0) {
		logf("CreateSurface: bad size %dx%d caps %08lx", s->w, s->h, caps);
		delete s;
		return DDERR_INVALIDPARAMS;
	}
	if (sd.dwFlags & DDSD_CKSRCBLT) s->has_ck = true, s->ck = sd.ddckCKSrcBlt;
	s->alloc();
	if ((caps & DDSCAPS_PRIMARYSURFACE) && (sd.dwFlags & DDSD_BACKBUFFERCOUNT) && sd.dwBackBufferCount > 0) {
		Surface* b = new Surface();
		b->dd = d;
		b->backbuffer = true;
		b->w = s->w, b->h = s->h, b->fmt = s->fmt;
		b->desc.ddsCaps.dwCaps = (caps & ~(DDSCAPS_PRIMARYSURFACE | DDSCAPS_FRONTBUFFER)) | DDSCAPS_BACKBUFFER | DDSCAPS_VIDEOMEMORY | DDSCAPS_LOCALVIDMEM;
		b->alloc();
		b->chain_owner = s;
		s->back = b;
		b->back = s;
		s->desc.dwFlags |= DDSD_BACKBUFFERCOUNT;
		s->desc.dwBackBufferCount = 1;
		if (sd.dwBackBufferCount > 1) logf("CreateSurface: %lu back buffers asked, one made", sd.dwBackBufferCount);
	}
	logf("CreateSurface %dx%d fmt %d caps %08lx%s%s", s->w, s->h, (int)s->fmt, caps, s->back ? " +back" : "", s->has_ck ? " ck" : "");
	*out = (LPDIRECTDRAWSURFACE4)s->face(ver);
	return DD_OK;
}
HRESULT DDraw::Face::DuplicateSurface(LPDIRECTDRAWSURFACE4, LPDIRECTDRAWSURFACE4*) { return DDERR_UNSUPPORTED; }

static void mode_list(std::vector<POINT>& out)
{
	int mw, mh;
	monitor_size(mw, mh);
	static const float scales[] = { 1, 1.25f, 1.5f, 2, 2.5f, 3, 4 };
	for (float s : scales) {
		int w = int(mw / s) & ~7, h = int(mh / s) & ~1;
		if (w >= 640 && h >= 480) out.push_back({ w, h });
	}
	int gw, gh;
	gameplay_res(gw, gh);
	if (std::find_if(out.begin(), out.end(), [&](POINT q) { return q.x == gw && q.y == gh; }) == out.end()) out.push_back({ gw, gh });
	static const POINT classic[] = { { 640, 480 }, { 800, 600 }, { 1024, 768 }, { 1152, 864 }, { 1280, 960 }, { 1280, 1024 }, { 1600, 1200 } };
	for (POINT p : classic)
		if (p.x <= mw && p.y <= mh && std::find_if(out.begin(), out.end(), [&](POINT q) { return q.x == p.x && q.y == p.y; }) == out.end()) out.push_back(p);
	std::sort(out.begin(), out.end(), [](POINT a, POINT b) { return a.x != b.x ? a.x < b.x : a.y < b.y; });
}

HRESULT DDraw::Face::EnumDisplayModes(DWORD, LPDDSURFACEDESC2 filter, LPVOID ctx, LPDDENUMMODESCALLBACK2 cb)
{
	DDSURFACEDESC2 f2 = {};
	if (filter) desc_in(filter, f2);
	std::vector<POINT> modes;
	mode_list(modes);
	for (int bpp : { 8, 16 })
		for (POINT m : modes) {
			if ((f2.dwFlags & DDSD_WIDTH) && f2.dwWidth != (DWORD)m.x) continue;
			if ((f2.dwFlags & DDSD_HEIGHT) && f2.dwHeight != (DWORD)m.y) continue;
			if ((f2.dwFlags & DDSD_PIXELFORMAT) && f2.ddpfPixelFormat.dwRGBBitCount != (DWORD)bpp) continue;
			DDSURFACEDESC2 sd = {};
			sd.dwSize = sizeof sd;
			sd.dwFlags = DDSD_WIDTH | DDSD_HEIGHT | DDSD_PITCH | DDSD_PIXELFORMAT | DDSD_REFRESHRATE;
			sd.dwWidth = m.x, sd.dwHeight = m.y;
			sd.lPitch = m.x * bpp / 8;
			sd.dwRefreshRate = 60;
			pf_to_ddpf(mode_fmt(bpp), sd.ddpfPixelFormat);
			DDSURFACEDESC s1;
			desc_out(sd, &s1, false);
			if (cb(ver == 4 ? &sd : (LPDDSURFACEDESC2)&s1, ctx) == DDENUMRET_CANCEL) return DD_OK;
		}
	return DD_OK;
}
HRESULT DDraw::Face::EnumSurfaces(DWORD, LPDDSURFACEDESC2, LPVOID, LPDDENUMSURFACESCALLBACK2) { return DDERR_UNSUPPORTED; }
HRESULT DDraw::Face::FlipToGDISurface() { return DD_OK; }

HRESULT DDraw::Face::GetCaps(LPDDCAPS hal, LPDDCAPS hel)
{
	for (LPDDCAPS c : { hal, hel }) {
		if (!c) continue;
		DWORD size = c->dwSize ? c->dwSize : sizeof(DDCAPS);
		DDCAPS k = {};
		k.dwSize = size;
		k.dwCaps = DDCAPS_3D | DDCAPS_BLT | DDCAPS_BLTCOLORFILL | DDCAPS_BLTDEPTHFILL | DDCAPS_BLTSTRETCH | DDCAPS_COLORKEY |
		           DDCAPS_CANBLTSYSMEM | DDCAPS_PALETTE | DDCAPS_ZBLTS;
		k.dwCaps2 = DDCAPS2_WIDESURFACES | DDCAPS2_CANRENDERWINDOWED | DDCAPS2_PRIMARYGAMMA;
		k.dwCKeyCaps = DDCKEYCAPS_SRCBLT;
		k.dwFXCaps = DDFXCAPS_BLTSTRETCHX | DDFXCAPS_BLTSTRETCHY | DDFXCAPS_BLTMIRRORLEFTRIGHT | DDFXCAPS_BLTMIRRORUPDOWN;
		k.dwPalCaps = DDPCAPS_8BIT | DDPCAPS_PRIMARYSURFACE;
		k.dwZBufferBitDepths = DDBD_16 | DDBD_24 | DDBD_32;
		k.dwVidMemTotal = k.dwVidMemFree = 256u << 20;
		k.ddsCaps.dwCaps = DDSCAPS_3DDEVICE | DDSCAPS_BACKBUFFER | DDSCAPS_FLIP | DDSCAPS_FRONTBUFFER | DDSCAPS_OFFSCREENPLAIN |
		                   DDSCAPS_PALETTE | DDSCAPS_PRIMARYSURFACE | DDSCAPS_TEXTURE | DDSCAPS_VIDEOMEMORY | DDSCAPS_ZBUFFER |
		                   DDSCAPS_LOCALVIDMEM | DDSCAPS_MIPMAP;
		memcpy(c, &k, std::min<DWORD>(size, sizeof k));
	}
	return DD_OK;
}
HRESULT DDraw::Face::GetDisplayMode(LPDDSURFACEDESC2 out)
{
	DDSURFACEDESC2 sd = {};
	sd.dwSize = sizeof sd;
	sd.dwFlags = DDSD_WIDTH | DDSD_HEIGHT | DDSD_PITCH | DDSD_PIXELFORMAT | DDSD_REFRESHRATE;
	sd.dwWidth = d->mode_w, sd.dwHeight = d->mode_h;
	sd.lPitch = d->mode_w * d->mode_bpp / 8;
	sd.dwRefreshRate = 60;
	pf_to_ddpf(mode_fmt(d->mode_bpp), sd.ddpfPixelFormat);
	desc_out(sd, out, out->dwSize >= sizeof(DDSURFACEDESC2));
	return DD_OK;
}
HRESULT DDraw::Face::GetFourCCCodes(LPDWORD n, LPDWORD)
{
	if (n) *n = 0;
	return DD_OK;
}
HRESULT DDraw::Face::GetGDISurface(LPDIRECTDRAWSURFACE4* out)
{
	if (!d->primary) return DDERR_NOTFOUND;
	d->primary->ref++;
	*out = (LPDIRECTDRAWSURFACE4)d->primary->face(ver);
	return DD_OK;
}
HRESULT DDraw::Face::GetMonitorFrequency(LPDWORD f)
{
	*f = 60;
	return DD_OK;
}
HRESULT DDraw::Face::GetScanLine(LPDWORD l)
{
	*l = 0;
	return DD_OK;
}
HRESULT DDraw::Face::GetVerticalBlankStatus(LPBOOL b)
{
	*b = TRUE;
	return DD_OK;
}
HRESULT DDraw::Face::Initialize(GUID*) { return DDERR_ALREADYINITIALIZED; }
HRESULT DDraw::Face::RestoreDisplayMode() { return DD_OK; }
HRESULT DDraw::Face::SetCooperativeLevel(HWND hwnd, DWORD flags)
{
	logf("SetCooperativeLevel hwnd %p flags %08lx", hwnd, flags);
	d->coop = flags;
	if (hwnd) {
		d->hwnd = hwnd;
		game_window(hwnd);
	}
	return DD_OK;
}
HRESULT DDraw::Face::SetDisplayMode(DWORD w, DWORD h, DWORD bpp, DWORD, DWORD)
{
	logf("SetDisplayMode %lux%lux%lu", w, h, bpp);
	d->mode_w = w, d->mode_h = h, d->mode_bpp = bpp;
	if (d->hwnd) game_window(d->hwnd);
	return DD_OK;
}
HRESULT DDraw::Face::WaitForVerticalBlank(DWORD, HANDLE) { return DD_OK; }
HRESULT DDraw::Face::GetAvailableVidMem(LPDDSCAPS2, LPDWORD total, LPDWORD free)
{
	if (total) *total = 256u << 20;
	if (free) *free = 256u << 20;
	return DD_OK;
}
HRESULT DDraw::Face::GetSurfaceFromDC(HDC, LPDIRECTDRAWSURFACE4*) { return DDERR_NOTFOUND; }
HRESULT DDraw::Face::RestoreAllSurfaces() { return DD_OK; }
HRESULT DDraw::Face::TestCooperativeLevel() { return DD_OK; }
HRESULT DDraw::Face::GetDeviceIdentifier(LPDDDEVICEIDENTIFIER id, DWORD)
{
	memset(id, 0, sizeof *id);
	strcpy_s(id->szDriver, "poptb-hd");
	strcpy_s(id->szDescription, "poptb-hd OpenGL renderer");
	id->liDriverVersion.QuadPart = 0x0004000600000000ull;
	return DD_OK;
}
