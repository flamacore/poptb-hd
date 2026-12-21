/* poprt: what ddraw.dll (32-bit OpenGL, in Populous: The Beginning) and poprt.exe (64-bit D3D12: NVIDIA NGX, DXR)
 * share. Same design as d2rt (D2GL HD-2D), with real 3D geometry instead of a height grid.
 *
 * DLSS (NGX) is 64-bit only and the game is 32-bit, so DLSS and ray tracing run in a helper process on the same GPU.
 * The helper creates the images as shared D3D12 resources plus one shared fence and duplicates their NT handles into
 * the game, which imports them into OpenGL (EXT_memory_object_win32 / EXT_semaphore_win32): pictures stay on the GPU.
 *
 * Request N (lockstep, one at a time): the game fills the inputs, signals the fence to 2N-1, writes slot N%4, bumps
 * `submitted` and sets the "go" event. The helper queues a GPU wait for 2N-1, its work and a signal of 2N, then writes
 * `acked` and sets the "ack" event. Only then does the game queue its GPU wait for 2N and read the outputs.
 * Two kinds of request per frame: POPRT_TRACE (ray tracing, before the lighting pass; the frame's triangles are in this
 * shared memory) and POPRT_PRESENT (DLSS, on the tone-mapped world).
 *
 * Images: inputs are shared buffers the game reads its pictures into (OpenGL writes to shared textures don't reach
 * D3D12), outputs shared textures the helper writes. Rows upright (top row first). Shared memory: Local\POPRT_<pid>.
 *
 * MIT licence. */
#pragma once
#include <stdint.h>

#define POPRT_MAGIC 0x54525050u // "PPRT"
#define POPRT_VERSION 2
#define POPRT_SLOTS 4
#define POPRT_MAX_TRIS 262144
#define POPRT_MAX_CARDS 16384
#define POPRT_MASK_W 16 // card alpha masks: 16 x 32 bits, row 0 at the card's foot
#define POPRT_MASK_H 32

enum {
	// inputs (buffers)
	POPRT_COLOR,  // RGBA8   render size: the tone-mapped world, before anti-aliasing
	POPRT_DEPTH,  // R32F    render size: 0 near .. 1 far
	POPRT_MOTION, // RG16F   render size: render px from this pixel to where it was last frame (y down), jitter removed
	POPRT_GEOM,   // RGBA32F fx size: view-space normal xyz, view depth w (0: nothing there)
	POPRT_ALBEDO, // RGBA8   fx size: surface colour, a: surface class / 9 (hd.h DrawClass)
	POPRT_INPUTS,
	// outputs (textures)
	POPRT_OUT = POPRT_INPUTS, // RGBA8 render size: DLSS result
	POPRT_SUN,                // RGBA8 fx size: r sun visibility
	POPRT_GI,                 // RGBA16F fx size: rgb bounced sunlight, a ambient occlusion
	POPRT_REFL,               // RGBA16F fx size: rgb reflected light (geometry or sky), a how much of it is geometry
	POPRT_IMAGES
};
static const uint8_t POPRT_BPP[POPRT_IMAGES] = { 4, 4, 4, 16, 4, 4, 4, 8, 8 };
static const uint8_t POPRT_IS_FX[POPRT_IMAGES] = { 0, 0, 0, 1, 1, 0, 1, 1, 1 };
#define POPRT_PITCH(w, bpp) ((((uint32_t)(w)) * (uint32_t)(bpp) + 255u) & ~255u) // input buffer row bytes

enum { // status bits from the helper
	POPRT_OK_DEVICE = 1, // D3D12 device on the game's GPU
	POPRT_OK_DLSS = 2,   // DLSS Super Resolution available (nvngx_dlss.dll)
	POPRT_OK_DLSS5 = 4,  // DLSS 5 model loaded (nvngx_dlssnr.dll, unofficial)
	POPRT_OK_RT = 8,     // DXR inline ray queries available
	POPRT_DEAD = 0x80000000u,
};

enum { POPRT_PRESENT, POPRT_TRACE };

// triangle info bits (geometry.info)
#define POPRT_CARD 0x80000000u  // a person: alpha-tested against its card mask
#define POPRT_HALF 0x40000000u  // second triangle of the card (bl, tr, tl); first is (bl, br, tr)
#define POPRT_INDEX 0x3fffffffu // card index

typedef struct {
	float proj[4];      // cx, cy, fx, fy: screen = (cx + fx x / z, cy - fy y / z), game px
	float game[2];      // game size (px)
	float render[2];    // render size (px), for the motion vectors
	float sun[4];       // view-space direction toward the sun, w strength
	float sun_color[4]; // rgb, w angular radius (radians)
	uint32_t effects;   // bits: 1 sun shadows, 2 AO, 4 GI, 8 reflections
	float ao_radius;    // game units
	float gi_reach;     // game units
	float refl_length;  // game units
	int32_t ao_rays, gi_rays, shadow_rays;
	float temporal;     // weight of each new frame (1: no history)
	uint32_t world_tris, card_tris; // triangles in geometry: [0, world) opaque world, [world, world + card) cards
	uint32_t pad;
	float up[4];          // view-space world up
	float sky_horizon[4]; // the level's sky (rgb): what reflections that hit nothing see
	float sky_zenith[4];
} PoprtTrace;

typedef struct {
	uint32_t frame;
	uint32_t kind;          // POPRT_PRESENT or POPRT_TRACE
	uint32_t width, height; // images of this request (render or effects size)
	uint32_t reset;         // history invalid (camera jumped)
	// POPRT_PRESENT
	float jitter[2];        // render px the projection moved this frame (x right, y down)
	uint32_t dlss;          // 0 off (copy), 1 DLAA
	uint32_t dlss5;         // 1: run the DLSS 5 model on the result
	float nr[9];            // DLSS 5: strength, colour, guard, style, preset, intensity, structure, tone, resolution %
	// POPRT_TRACE
	PoprtTrace rt;
} PoprtFrame;

typedef struct { // this frame's triangles in view space (x right, y up, z forward, game units), written with the trace
	float pos[POPRT_MAX_TRIS * 9];          // 3 vertices per triangle
	uint32_t color[POPRT_MAX_TRIS];         // RGBA8 surface colour (r in the low byte)
	uint32_t info[POPRT_MAX_TRIS];          // POPRT_CARD | POPRT_HALF | card index
	uint32_t mask[POPRT_MAX_CARDS][POPRT_MASK_W * POPRT_MASK_H / 32];
} PoprtGeometry;

typedef struct {
	uint32_t magic, version;
	uint32_t game_pid;
	uint32_t luid_low, luid_high; // the game's GPU (OpenGL DEVICE_LUID)
	volatile uint32_t quit;      // game -> helper: exit now

	volatile uint32_t req_gen, req_w, req_h, req_fx_w, req_fx_h; // game asks for images of these sizes
	volatile uint32_t ready_gen;            // helper made them
	uint64_t image_bytes[POPRT_IMAGES];     // allocation sizes, for the OpenGL import
	uint64_t handle[POPRT_IMAGES + 1];      // the images, then the fence: NT handles in the game process (it closes them)

	volatile uint32_t status; // POPRT_OK_* bits
	char message[256];        // one line for the menu

	volatile uint32_t submitted, acked;
	volatile uint32_t busy;   // helper is in a slow one-off step (creating DLSS, loading the DLSS 5 model): the game waits longer
	PoprtFrame slot[POPRT_SLOTS];
	PoprtGeometry geo;
} PoprtShared;
