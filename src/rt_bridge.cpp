// The game side of poprt.exe (DLSS and ray tracing, 64-bit, see poprt/poprt_shared.h): starts it, imports the images
// it shares into OpenGL and runs the request lockstep. Derived from D2GL HD-2D's d2rt bridge.
#include "hd.h"
#include <algorithm>

static PoprtShared* s_sh;
static HANDLE s_map, s_go, s_ack, s_proc;
static bool s_dead;
static std::string s_status = "Off";
static uint32_t s_frame;

enum { OUTPUTS = POPRT_IMAGES - POPRT_INPUTS };
static struct { // the imported images of one generation
	uint32_t gen = 0;
	int w = 0, h = 0, fw = 0, fh = 0; // render size, effects size
	GLuint mem[POPRT_IMAGES] = {}, buf[POPRT_INPUTS] = {}, tex[OUTPUTS] = {}, sem = 0; // inputs: shared buffers, outputs: shared textures
	GLuint flip = 0, flip_fbo = 0, out_fbo = 0; // DLSS: the colour turned upright, the result
} s_img;

const char* rt_status()
{
	if (s_sh && !s_dead && s_sh->message[0]) s_status = s_sh->message;
	return s_status.c_str();
}
bool rt_traces() { return s_sh && !s_dead && (s_sh->status & POPRT_OK_RT); }

static void drop_images()
{
	if (s_img.gen) {
		glDeleteFramebuffers(1, &s_img.flip_fbo);
		glDeleteFramebuffers(1, &s_img.out_fbo);
		glDeleteTextures(1, &s_img.flip);
		glDeleteTextures(OUTPUTS, s_img.tex);
		glDeleteBuffers(POPRT_INPUTS, s_img.buf);
		glDeleteMemoryObjectsEXT(POPRT_IMAGES, s_img.mem);
		glDeleteSemaphoresEXT(1, &s_img.sem);
	}
	s_img = {};
}

static void die(const char* why)
{
	s_dead = true;
	s_status = why;
	logf("poprt: %s", why);
	if (s_sh) s_sh->quit = 1;
	drop_images();
}

static bool start()
{
	if (s_sh) return true;
	if (!GLEW_EXT_memory_object_win32 || !GLEW_EXT_semaphore_win32) {
		die("Unavailable: the OpenGL driver can't share images with D3D12");
		return false;
	}
	const DWORD pid = GetCurrentProcessId();
	char name[64];
	sprintf_s(name, "Local\\POPRT_%lu", pid);
	s_map = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(PoprtShared), name);
	s_sh = s_map ? (PoprtShared*)MapViewOfFile(s_map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(PoprtShared)) : nullptr;
	if (!s_sh) {
		die("Unavailable: no shared memory");
		return false;
	}
	memset(s_sh, 0, offsetof(PoprtShared, geo)); // the mapping starts zeroed; the geometry is written per frame
	s_sh->magic = POPRT_MAGIC, s_sh->version = POPRT_VERSION, s_sh->game_pid = pid;
	GLubyte luid[8] = {};
	glGetUnsignedBytevEXT(GL_DEVICE_LUID_EXT, luid);
	memcpy(&s_sh->luid_low, luid, 4), memcpy(&s_sh->luid_high, luid + 4, 4);
	sprintf_s(name, "Local\\POPRT_%lu_go", pid);
	s_go = CreateEventA(nullptr, FALSE, FALSE, name);
	sprintf_s(name, "Local\\POPRT_%lu_ack", pid);
	s_ack = CreateEventA(nullptr, FALSE, FALSE, name);

	// the helper inherits a handle to us (and only that), to watch us and duplicate its handles into us
	HANDLE self = nullptr;
	DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &self, SYNCHRONIZE | PROCESS_DUP_HANDLE, TRUE, 0);
	SIZE_T attr_size = 0;
	InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
	std::vector<char> attr_buf(attr_size);
	STARTUPINFOEXA si = { { sizeof(si) } };
	si.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)attr_buf.data();
	InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &attr_size);
	UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &self, sizeof(self), nullptr, nullptr);
	std::string exe = cfg.dir + "poprt.exe";
	char cmd[96];
	sprintf_s(cmd, "poprt.exe %lu %llu", pid, (unsigned long long)(uintptr_t)self);
	PROCESS_INFORMATION pi = {};
	const BOOL ok = CreateProcessA(exe.c_str(), cmd, nullptr, nullptr, TRUE, CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr,
		cfg.dir.c_str(), &si.StartupInfo, &pi);
	DeleteProcThreadAttributeList(si.lpAttributeList);
	CloseHandle(self);
	if (!ok) {
		die("Not installed: poprt.exe is missing from the game folder");
		return false;
	}
	CloseHandle(pi.hThread);
	s_proc = pi.hProcess;
	s_status = "Starting...";
	logf("poprt: started (pid %lu)", pi.dwProcessId);
	return true;
}

static void size_of(int i, int& w, int& h)
{
	w = POPRT_IS_FX[i] ? s_img.fw : s_img.w;
	h = POPRT_IS_FX[i] ? s_img.fh : s_img.h;
}

static bool import_images()
{
	drop_images();
	const uint32_t gen = s_sh->ready_gen;
	s_img.w = s_sh->req_w, s_img.h = s_sh->req_h;
	s_img.fw = std::max<int>(s_sh->req_fx_w, 8), s_img.fh = std::max<int>(s_sh->req_fx_h, 8);
	glCreateMemoryObjectsEXT(POPRT_IMAGES, s_img.mem);
	const GLenum out_fmt[OUTPUTS] = { GL_RGBA8, GL_RGBA8, GL_RGBA16F, GL_RGBA16F };
	for (int i = 0; i < POPRT_IMAGES; i++) {
		const HANDLE nt = (HANDLE)(uintptr_t)s_sh->handle[i];
		GLint dedicated = GL_TRUE;
		glMemoryObjectParameterivEXT(s_img.mem[i], GL_DEDICATED_MEMORY_OBJECT_EXT, &dedicated);
		glImportMemoryWin32HandleEXT(s_img.mem[i], s_sh->image_bytes[i], GL_HANDLE_TYPE_D3D12_RESOURCE_EXT, nt);
		int w, h;
		size_of(i, w, h);
		if (i < POPRT_INPUTS) { // (bind-then-allocate, as D2GL's bridge does it)
			glGenBuffers(1, &s_img.buf[i]);
			glBindBuffer(GL_PIXEL_PACK_BUFFER, s_img.buf[i]);
			glBufferStorageMemEXT(GL_PIXEL_PACK_BUFFER, (GLsizeiptr)POPRT_PITCH(w, POPRT_BPP[i]) * h, s_img.mem[i], 0);
			glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
		} else {
			GLuint& t = s_img.tex[i - POPRT_INPUTS];
			glGenTextures(1, &t);
			glBindTexture(GL_TEXTURE_2D, t);
			glTexStorageMem2DEXT(GL_TEXTURE_2D, 1, out_fmt[i - POPRT_INPUTS], w, h, s_img.mem[i], 0);
			glBindTexture(GL_TEXTURE_2D, 0);
			glTextureParameteri(t, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
			glTextureParameteri(t, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
			glTextureParameteri(t, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
			glTextureParameteri(t, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		}
		if (GLenum e = glGetError()) logf("poprt: import of image %d failed (gl error %x)", i, e);
	}
	glCreateTextures(GL_TEXTURE_2D, 1, &s_img.flip);
	glTextureStorage2D(s_img.flip, 1, GL_RGBA8, s_img.w, s_img.h);
	glGenSemaphoresEXT(1, &s_img.sem);
	glImportSemaphoreWin32HandleEXT(s_img.sem, GL_HANDLE_TYPE_D3D12_FENCE_EXT, (HANDLE)(uintptr_t)s_sh->handle[POPRT_IMAGES]);
	// Importing doesn't take the handles over, but NVIDIA's threaded optimisation may run the imports later on its own
	// thread: closing them right away made it import whatever the handle values meant by then, and the first write
	// into an input faulted the GPU (context lost). Done importing, then close.
	glFinish();
	for (int i = 0; i <= POPRT_IMAGES; i++) CloseHandle((HANDLE)(uintptr_t)s_sh->handle[i]);
	auto fbo = [](GLuint& id, GLuint tex) {
		glCreateFramebuffers(1, &id);
		glNamedFramebufferTexture(id, GL_COLOR_ATTACHMENT0, tex, 0);
		return glCheckNamedFramebufferStatus(id, GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
	};
	bool ok = fbo(s_img.flip_fbo, s_img.flip) & fbo(s_img.out_fbo, s_img.tex[0]);
	const GLenum err = glGetError();
	s_img.gen = gen;
	if (!ok || err != GL_NO_ERROR) {
		logf("poprt: import failed (fbo %d, gl error %x)", ok, err);
		static int retries = 0;
		if (++retries > 3) {
			die("Unavailable: OpenGL could not import the helper's images");
			return false;
		}
		drop_images();
		s_sh->req_gen++; // ask for a fresh set
		SetEvent(s_go);
		return false;
	}
	logf("poprt: images %dx%d, effects %dx%d imported (generation %u)", s_img.w, s_img.h, s_img.fw, s_img.fh, gen);
	return true;
}

bool rt_ready(int w, int h, int fw, int fh)
{
	if (s_dead || !start()) return false;
	if (s_proc && WaitForSingleObject(s_proc, 0) == WAIT_OBJECT_0) {
		die("Stopped: the helper exited (see poprt.log)");
		return false;
	}
	if ((int)s_sh->req_w != w || (int)s_sh->req_h != h || (int)s_sh->req_fx_w != fw || (int)s_sh->req_fx_h != fh) { // new size: ask
		s_sh->req_w = w, s_sh->req_h = h, s_sh->req_fx_w = fw, s_sh->req_fx_h = fh;
		s_sh->req_gen++;
		SetEvent(s_go);
		return false;
	}
	if (s_sh->ready_gen != s_sh->req_gen) return false;
	return s_img.gen == s_sh->ready_gen || import_images();
}

PoprtGeometry& rt_geometry() { return s_sh->geo; }

// a picture (attachment att of fbo, upright already) into input buffer i
static void read_into(int i, GLuint fbo, GLenum att, GLenum fmt, GLenum type)
{
	int w, h;
	size_of(i, w, h);
	glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
	glReadBuffer(att);
	glPixelStorei(GL_PACK_ROW_LENGTH, POPRT_PITCH(w, POPRT_BPP[i]) / POPRT_BPP[i]);
	glPixelStorei(GL_PACK_ALIGNMENT, 4);
	glBindBuffer(GL_PIXEL_PACK_BUFFER, s_img.buf[i]);
	glReadPixels(0, 0, w, h, fmt, type, nullptr);
	glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
	glPixelStorei(GL_PACK_ROW_LENGTH, 0);
}

// inputs [from, to) are written: the helper may read them once the GPU gets here. Returns the request's slot.
static PoprtFrame& begin(int from, int to)
{
	const uint32_t n = ++s_frame;
	GLuint64 v = 2ull * n - 1;
	glSemaphoreParameterui64vEXT(s_img.sem, GL_D3D12_FENCE_VALUE_EXT, &v);
	glSignalSemaphoreEXT(s_img.sem, to - from, s_img.buf + from, 0, nullptr, nullptr);
	glFlush();
	PoprtFrame& f = s_sh->slot[n % POPRT_SLOTS];
	memset(&f, 0, sizeof f);
	f.frame = n;
	return f;
}

// sends the request and waits for the helper to queue it; then OpenGL waits (on the GPU) for outputs [from, to)
static bool finish(uint32_t n, int from, int to)
{
	s_sh->submitted = n;
	SetEvent(s_go);
	// 250 ms per request, up to a minute while the helper says it's busy (creating DLSS, loading DLSS 5)
	for (DWORD waited = 0; s_sh->acked != n;)
		if (WaitForSingleObject(s_ack, 250) == WAIT_TIMEOUT && (!s_sh->busy || (waited += 250) >= 60000 || WaitForSingleObject(s_proc, 0) == WAIT_OBJECT_0))
			break;
	if (s_sh->acked != n) {
		die("Stopped: the helper stopped answering (see poprt.log)");
		return false;
	}
	GLuint64 v = 2ull * n;
	glSemaphoreParameterui64vEXT(s_img.sem, GL_D3D12_FENCE_VALUE_EXT, &v);
	GLenum lay[OUTPUTS];
	std::fill(lay, lay + OUTPUTS, (GLenum)GL_LAYOUT_GENERAL_EXT);
	glWaitSemaphoreEXT(s_img.sem, 0, nullptr, to - from, s_img.tex + (from - POPRT_INPUTS), lay);
	return true;
}

bool rt_trace(GLuint guide_fbo, GLuint fx_fbo, const PoprtTrace& t, bool reset, GLuint out[3])
{
	if (!rt_traces() || !s_img.gen) return false;
	read_into(POPRT_MOTION, guide_fbo, GL_COLOR_ATTACHMENT1, GL_RG, GL_HALF_FLOAT);
	read_into(POPRT_GEOM, fx_fbo, GL_COLOR_ATTACHMENT0, GL_RGBA, GL_FLOAT);
	read_into(POPRT_ALBEDO, fx_fbo, GL_COLOR_ATTACHMENT1, GL_RGBA, GL_UNSIGNED_BYTE);
	PoprtFrame& f = begin(POPRT_MOTION, POPRT_INPUTS);
	f.kind = POPRT_TRACE, f.width = s_img.fw, f.height = s_img.fh, f.reset = reset;
	f.rt = t;
	if (!finish(f.frame, POPRT_SUN, POPRT_IMAGES)) return false;
	for (int i = 0; i < 3; i++) out[i] = s_img.tex[POPRT_SUN - POPRT_INPUTS + i];
	return true;
}

bool rt_present(GLuint color_fbo, GLuint guide_fbo, GLuint target_fbo, float jx, float jy, bool reset, bool dlss5, const float nr[9])
{
	if (!s_sh || s_dead || !s_img.gen || !(s_sh->status & POPRT_OK_DLSS)) return false;
	const int w = s_img.w, h = s_img.h;
	glBindFramebuffer(GL_READ_FRAMEBUFFER, color_fbo);
	glReadBuffer(GL_COLOR_ATTACHMENT0);
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, s_img.flip_fbo);
	glBlitFramebuffer(0, 0, w, h, 0, h, w, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST); // upright
	read_into(POPRT_COLOR, s_img.flip_fbo, GL_COLOR_ATTACHMENT0, GL_RGBA, GL_UNSIGNED_BYTE);
	read_into(POPRT_DEPTH, guide_fbo, GL_COLOR_ATTACHMENT0, GL_RED, GL_FLOAT);
	read_into(POPRT_MOTION, guide_fbo, GL_COLOR_ATTACHMENT1, GL_RG, GL_HALF_FLOAT);
	PoprtFrame& f = begin(POPRT_COLOR, POPRT_GEOM);
	f.kind = POPRT_PRESENT, f.width = w, f.height = h;
	f.jitter[0] = jx, f.jitter[1] = jy;
	f.reset = reset;
	f.dlss = 1;
	f.dlss5 = dlss5;
	memcpy(f.nr, nr, sizeof f.nr);
	if (!finish(f.frame, POPRT_OUT, POPRT_OUT + 1)) return false;
	glBindFramebuffer(GL_READ_FRAMEBUFFER, s_img.out_fbo);
	glReadBuffer(GL_COLOR_ATTACHMENT0);
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, target_fbo);
	glBlitFramebuffer(0, h, w, 0, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST); // back to OpenGL rows
	return true;
}
