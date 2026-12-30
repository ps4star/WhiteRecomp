/* vk_d3d9.c - the D3D9 HLE's rendering backend on Vulkan (the linux_x64 target: -DXRC_VULKAN).
 *
 * The HLE (hle_d3d9.c) keeps every state the game sets (dev) and every resource's contents in guest memory; this draws
 * with them. At a draw it reads the device state, uploads what the guest changed since (the HLE reports locks:
 * D3Backend.locked), finds or makes the pipeline for the state, and records the draw. Shaders: vk_sm3.c translates the
 * game's vs_3_0 / ps_3_0 bytecode to SPIR-V (its interface: vk_sm3.h).
 *
 * Vulkan use, kept simple on purpose:
 *   - Vulkan 1.3 (dynamic rendering; 1.1 / 1.2 with VK_KHR_dynamic_rendering) and VK_KHR_push_descriptor (a set per
 *     draw, no pools; without it, emulated: pd_emu_push). Each image is in the
 *     layout of its last use (Res.lay; img_use moves it): attachment-optimal while drawn into, shader-read-only while
 *     sampled, the transfer layouts for copies, uploads and clears -- GENERAL only for an image sampled by the rendering
 *     that draws into it. (Kept compressed: AMD's GPUs leave DCC / HTILE off in GENERAL.) Barriers only where a use
 *     depends on an earlier one: each image knows whether it was written / read since the last sync (img_access), and
 *     the layout changes and the sync a use needs are one vkCmdPipelineBarrier (bq_go), its stages those of the uses.
 *     XRC_VK_FULL_BARRIERS=1: a full barrier before every use (as before; to compare).
 *   - Two frames in flight, each with its command buffer, fence and streaming ring (host-visible: vertex / index data of
 *     dynamic buffers and UP draws, constants, staging of uploads). When a ring fills, the frame is submitted and waited
 *     for (and the ring starts over).
 *   - Static vertex / index buffers and textures are device memory, uploaded (in the command stream, in order with the
 *     draws) when the guest locked them; dynamic buffers (D3DUSAGE_DYNAMIC, system memory) are streamed per draw.
 *   - Memory: blocks of 64 MB per memory type, suballocated first-fit.
 *   - D3D9 conventions: the viewport is flipped (negative height) so clip space is D3D's; gl_Position.xy is moved by
 *     half a pixel (D3D9's pixel centres; push constants); triangle fans become lists; D3D's clockwise front faces.
 *
 * The window and the swap chain: SDL2 (loaded at run time: libSDL2-2.0.so.0; no headers needed), unless XRC_VK_HEADLESS
 * is set or there is no display -- then the back buffer is only read back for XRC_SHOT.
 *
 * Environment: XRC_VK_HEADLESS=1 no window; XRC_SHOT=secs[,secs] the back buffer as shot_<secs>.png (in the run
 * directory, since the first Present); XRC_VK_DEVICE=n the physical device; XRC_VK_VALIDATION=1 the Khronos validation
 * layer (when installed); XRC_VK_LOG=1 more messages (every 600 frames: pipelines, GPU wait / draw ms, uploads,
 * renderings, the GPU's time from timestamps); XRC_VK_PASSES=1 every 600 frames one frame's renderings with their GPU
 * times, sizes and draws (tools builds); XRC_VK_SCALE window size multiplier; XRC_VK_NODRAW=1 draws nothing (debugging); XRC_VK_PCACHE=file the
 * pipeline cache on disk (default vk_pipelines.bin in the run directory; "-": none); XRC_VK_PLIST=file the list of pipelines made ahead (default vk_pipelist.bin; "-": none), XRC_VK_PLIST_SEED=file another one, read only (default the built-in vk_pipeseed.h; "-": none; see pl_init); XRC_VK_SYNC_PIPELINES=1 pipelines made
 * in the draw that needs them (stalling it) instead of by the builder thread (whose draws are skipped meanwhile);
 * XRC_FRAME_TIME=0 hides the frame rate counter (top right, in FPS; only in builds with the debug tools: not with
 * -DXRC_NO_TOOLS).
 * The pipeline cache is loaded at start (when it is this driver's and GPU's) and saved again a few seconds after the
 * last new pipeline (copied out on the main thread, written by a thread: a process killed from WSL runs no exit
 * handlers), so a pipeline is compiled once, not once a session. GPU memory is suballocated from 64 MB blocks, and a
 * spare block of each kind in use is allocated ahead by a thread: a block filling up does not stall a frame on
 * vkAllocateMemory (which zeroes it). (One spare per memory kind: up to ~64 MB more each.)
 * Note: the game loads in the time its main thread has left in a frame; a GPU slower than the frame (lavapipe in 3D
 * scenes) slows loading down with it. */
#ifdef XRC_VULKAN
#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* (pthread_setname_np) */
#endif
#ifdef _WIN32
#include <direct.h> /* (_mkdir: XRC_SHOT_FRAMES) */
#else
#include <sys/stat.h>
#endif
#include <stdio.h>
#include "xrc_env.h" /* (the environment: xrc_getenv / xrc_setenv) */
#include "xrc_menu.h" /* (the in-game options menu: F1) */
#include "xrc_theme.h" /* (its drawing: the game's own Settings screen's look) */
#include "xrc_ach.h" /* (the achievements' pop-up where there is no Steam) */
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <math.h>
static void up_out_size(int *w, int *h); /* (XRC_INTERNAL_RES: the window at the output size -- below) */
#include <stddef.h>
#include <time.h>
#include <pthread.h>
#ifdef _WIN32
#include <windows.h>
#define dlopen(name, flags) ((void *)LoadLibraryA(name))
#define dlsym(lib, name) ((void *)GetProcAddress((HMODULE)(lib), name))
#else
#include <dlfcn.h>
#include <unistd.h>
#include <sched.h> /* (sched_yield: pj_await) */
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif
#endif
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>
#include "host_audio.h" /* (host_audio_device_event) */
#include "hle_d3d9.h"
#include "xrc_qsave.h"
#include "vk_sm3.h"
#include "xrc_mem.h"
void xrc_gil_audio_poll(void); /* (xrc_thread.c: in the long stretches below -- a pipeline made, a texture converted, a shader made -- the GIL to the sound thread when it has waited 4 ms; nothing elsewhere than Android) */
#ifndef XRC_NO_TOOLS
static int dbg_key(int scancode, int down, int repeat); /* (the debug keys: XRC_VK_DEBUG_KEYS=1 -- see dbg_present) */
#endif
/* The in-game menu's key (F1, xrc_menu.c), and the Boosters' hotkeys (XRC_BOOST=1, ovr_game.c): the launcher's Input Map's
 * (xrc_menu.c xrc_boost_hotkey, XRC_BOOST_HOTKEYS -- F2-F4, F8-F10 by default; 12-08 to 12-18 none, the menu's rows only).
 * A change sets xrc_boost_press bits, taken by the game thread once a frame */
void xrc_input_release_all(void);
void xrc_user32_mouse_release_all(void);
static int boost_key(int scancode, int down, int repeat) {
	{ /* the in-game menu (xrc_menu.c, 2026-11-30): F1 opens it; while it is open every key is its (F1-F4, F8-F10 the
	   * Boosters' there) but F5-F7, F11, F12 */
		int was = xrc_menu_is_open();
		if (xrc_menu_key(scancode, down, repeat)) {
			if (!was && xrc_menu_is_open()) { xrc_input_release_all(); xrc_user32_mouse_release_all(); } /* (opened: nothing held for the game) */
			return 1;
		}
	}
	return xrc_boost_hotkey(scancode, down, repeat); /* (the Input Map's Booster hotkeys -- 12-08 to 12-18 none) */
}
/* Field of View (hle_d3d9.c fov_frame, ultrawide.s c_fovv): F5 / F6 step XRC_FOV by 5 %, F7 back to 100 -- at any aspect,
 * live, as the in-game menu's FIELD OF VIEW does (xrc_menu.c); the value the launcher's Display > Field of View writes.
 * (Until 12-06 the 13UW mod's keys: a degree more or less on the field camera, ultrawide only -- UW_FOVADD, now unused.)
 * Not the game's keys */
static int fov_key(int scancode, int down, int repeat) {
#ifdef XRC_TEST_ESCAPE
	/* Escape quits -- test builds only (tools/xrc_build.sh passes -DXRC_TEST_ESCAPE; the launcher never does: a player's
	 * Escape is the game's) */
	if (scancode == 41) { if (down) { xrc_log("xrc: Escape: quitting (XRC_TEST_ESCAPE)\n"); xrc_exit_now(0); } return 1; }
#endif
#ifndef XRC_NO_TOOLS
	if (scancode == 69 && down && !repeat) { extern volatile int xrc_trace_dump; xrc_trace_dump = 1; } /* (F12: the D3D trace ring written -- hle_d3d9.c XRC_TRACE_RING) */
#endif
	if (scancode < 62 || scancode > 64) return 0;
	if (!down || repeat) return 1;
	{
		const char *e = xrc_getenv("XRC_FOV");
		int v = e && *e ? atoi(e) : 100;
		char b[8];
		if (v < 80 || v > 150) v = 100;
		v = scancode == 64 ? 100 : v + (scancode == 62 ? 5 : -5);
		if (v < 80) v = 80;
		if (v > 150) v = 150;
		snprintf(b, sizeof b, "%d", v);
		xrc_setenv("XRC_FOV", b, 1);
		xrc_log("xrc: field of view %d%%\n", v);
	}
	return 1;
}
#pragma GCC diagnostic ignored "-Wmissing-field-initializers" /* ({sType} initialisers) */

/* ============================================================================================ loading */
static void *vk_lib;
static PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr_;
#define VK_FNS(X) \
	X(vkCreateInstance) X(vkEnumerateInstanceExtensionProperties) X(vkEnumerateInstanceLayerProperties)
#define VKI_FNS(X) \
	X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceFeatures2) \
	X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkGetPhysicalDeviceMemoryProperties) \
	X(vkGetPhysicalDeviceFormatProperties) X(vkGetPhysicalDeviceFeatures) X(vkCreateDevice) X(vkGetDeviceProcAddr) \
	X(vkGetPhysicalDeviceImageFormatProperties) \
	X(vkEnumerateDeviceExtensionProperties) X(vkGetPhysicalDeviceSurfaceSupportKHR) \
	X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) X(vkGetPhysicalDeviceSurfaceFormatsKHR) \
	X(vkGetPhysicalDeviceSurfacePresentModesKHR) X(vkDestroySurfaceKHR)
#define VKD_FNS(X) \
	X(vkGetDeviceQueue) X(vkCreateCommandPool) X(vkAllocateCommandBuffers) \
	X(vkCreateFence) X(vkWaitForFences) \
	X(vkResetFences) X(vkCreateSemaphore) X(vkAllocateMemory) X(vkFreeMemory) X(vkMapMemory) X(vkCreateBuffer) \
	X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) X(vkCreateImage) X(vkDestroyImage) \
	X(vkGetImageMemoryRequirements) X(vkBindImageMemory) X(vkCreateImageView) X(vkDestroyImageView) \
	X(vkCreateSampler) X(vkCreateShaderModule) X(vkDestroyShaderModule) X(vkCreateDescriptorSetLayout) \
	X(vkCreatePipelineLayout) X(vkCreateDescriptorPool) X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) X(vkCreateGraphicsPipelines) X(vkCreatePipelineCache) X(vkGetPipelineCacheData) \
	\
	\
	\
	\
	\
	\
	X(vkCreateQueryPool) X(vkGetQueryPoolResults) \
	X(vkCreateSwapchainKHR) X(vkDestroySwapchainKHR) X(vkGetSwapchainImagesKHR) \
	X(vkAcquireNextImageKHR) X(vkQueuePresentKHR)
#define DECL(f) static PFN_##f f;
VK_FNS(DECL) VKI_FNS(DECL) VKD_FNS(DECL)
/* present wait (VK_KHR_present_id + VK_KHR_present_wait): after presenting frame N the main thread waits until frame
 * N-1 is on the screen, so at most one finished frame waits for the display. Without it, when the frame limiter runs
 * a hair faster than the display's refresh, the swap chain's queue fills (vsync then paces the game, from
 * vkAcquireNextImageKHR) and every frame reaches the screen up to two refreshes late: input lag at a steady 60 fps.
 * XRC_VK_PRESENT_WAIT=0: off. */
static PFN_vkWaitForPresentKHR vkWaitForPresentKHR_;
static uint64_t pw_last, pw_first; /* the last present's id; the first id on the current swap chain */
#undef DECL

static int vlog;
static double wait_ms, draw_ms, up_bytes, n_renders, n_px;
/* tools builds: the GPU's time per frame (timestamps at the start and end of each command buffer; XRC_VK_LOG) and the
 * main thread's time blocked in vkAcquireNextImageKHR / vkQueuePresentKHR */
#ifndef XRC_NO_TOOLS
static VkQueryPool tspool;
#endif
static double gpu_ms, present_ms;
static double blk_ms; /* (the counter, tools builds: the main thread's time blocked in acquire / present so far) */
/* the frame limiter's vsync pacing (ovr_game.c, XRC_FRAME_LIMIT builds): the main thread's time blocked presenting so far
 * (acquire, present, present wait, the submit thread's last present: all builds), the display's refresh rate (its
 * current mode, whole Hz, read once a second; 0: not known), and whether the display alone paces the frames now: FIFO
 * into a window shown, one frame queued at most (present wait, or a swap chain of 3 images at most) */
unsigned long long xrc_present_block_us;
int xrc_display_hz;
int xrc_vk_vsync;
unsigned xrc_vk_vsync_frames; /* (the frames presented so: a release with none since the last one is not paced by vsync) */
int xrc_vk_present_wait; /* (the log: present wait used) */
static int swap_fifo; /* (the swap chain presents with FIFO) */
static int swap_fg;   /* (made for generated frames too, vk_lsfg.h: an image more, readable; the present wait off -- two presents a frame) */
#define PW_ON (vkWaitForPresentKHR_ && swap_fifo && !swap_fg) /* (VSync off: a present waits for no display) */
#if defined(__ANDROID__) || (defined(__linux__) && !defined(XRC_NO_TOOLS) && !defined(__EMSCRIPTEN__))
#define XRC_LSFG_HERE 1 /* (frame generation with Lossless Scaling's shaders: vk_lsfg.h) */
#endif
/* XRC_VSYNC=0 (the VSync option, vblank.c) */
extern int xrc_vsync_free, xrc_vsync_forced;
static int vsync_env_off(void) { const char *e = xrc_getenv("XRC_VSYNC"); return e && e[0] == '0' && !e[1]; }
static int vsync_off; /* (as the swap chain was made; vk_env_poll) */
#ifndef XRC_NO_TOOLS
static double gpu_last = -1, gpu_acc; /* (the counter: the last frame the GPU finished, its time in ms -- all its command
                                       * buffers; -1: not measured; gpu_acc: the frame's so far) */
static int submit_presents; /* (the next submit_frame is a Present's) */
#endif
#ifndef XRC_NO_TOOLS
/* XRC_VK_PASSES=1 (tools builds): every 600 frames, one frame's renderings with their GPU time (timestamps around
 * each), size, attachments, draws and clears -- which passes the GPU's time goes to */
#define PP_MAX 160
typedef struct { u32 w, h, ncol, depth, fmt, draws, clears, rt0, blits, fills, ups, upb, reads, n_at, n_zout, n_blend, n_zt, n_zw; } PPass;
static u32 pp_ops[5]; /* (blits, color fills, image uploads, buffer uploads, read-backs since the last rendering began) */
#define PP_OP(k) (pp_ops[k]++)
static void pp_mark(u32 tag, u32 w, u32 h, u32 nc, u32 z);
#define PP_MARK(t, w, h, nc, z) pp_mark(t, w, h, nc, z)
#define PP_MARK_END() pp_mark(0, 0, 0, 0, 0)
static VkQueryPool ppool;
static int pp_open;
static int pp_rec[3];
static u32 pp_n[3];
static PPass pp[3][PP_MAX];
static int rp_list; /* (vk_replay.h: a line a draw) */
static int rpp_on, rpp_period, maybe_shot_now, rp_narrow; /* (vk_replay.h: the renderings' times of a replayed frame; its last picture; an image's format) */
static VkQueryPool rpp_stat;
static void rpp_take(const uint64_t *ts, u32 n, int slot);
int xrc_replay_main(const char *path);
#define PP_QUIET (hitch_ms || rpp_on)
/* XRC_VK_DRAWTIME=N (tools builds; not with the render thread): every N frames, one frame's draws each with a timestamp
 * and the pixel shader invocations they caused (a pipeline statistics query) -- summed per pixel shader and reported
 * every 600 frames: which shaders the GPU's time goes to, and whether for their pixels or their cost per pixel */
#define DT_MAX 4096
typedef struct { u32 ps, vs, pass, blend, at, nv, w, h, nsmp, words; } DtDraw; /* (ps 0: a rendering's start) */
typedef struct { double ms, frags, verts, vsi, cin, cout; unsigned long long draws; u32 blend, at, w, h, nsmp, words, vs; } DtSum;
#define DT_NST 5 /* (the statistics a draw: input vertices, vertex shader runs, primitives into clipping, out of it, pixel shader runs) */
static VkQueryPool dtpool, dspool; static u32 dt_qf; /* (XRC_VK_DRAWOCC=1: the samples that passed instead, in the vertices' column) */
static u32 dt_every;
static int dt_rec[3];
static u32 dt_n[3], dt_pass;
static DtDraw dt[3][DT_MAX];
static DtSum dt_sum[8192];
static u32 dt_frames;
static double dt_off_draws, dt_off_vsi, dt_off_cin, dt_all_draws; /* (draws wholly off the screen: none of their primitives out of clipping) */
#else
#define PP_OP(k) ((void)0)
#define PP_MARK(t, w, h, nc, z) ((void)0)
#define PP_MARK_END() ((void)0)
#endif
static double now_ms(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec * 1e3 + ts.tv_nsec * 1e-6; }
#ifndef XRC_NO_TOOLS
/* XRC_HITCH_MS=N (tools builds): every frame's CPU-side times and counts and its GPU time (whole frame, and per
 * rendering: the timestamps of XRC_VK_PASSES, then taken every frame); a frame of over N ms -- present to present on
 * the CPU, or on the GPU -- is reported with them (once its GPU times are back, NFRAMES-1 frames later) */
typedef struct {
	unsigned long long frame;
	double interval, draw, present, fwait, flush, alloc, limit, gil, upkb, submit, cpu, mw, mw_long;
	unsigned mw_n, mw_h, mw_tmo; const char *mw_what;
	double img, up; /* (of the draws' time: images made, uploads) */
	unsigned long long t_end; /* (xrc_now_us at its present: XRC_PROFILE's clock -- its "#frame" lines) */
	u32 nflush, nalloc, nimg, npipe, nskip, ndraw;
	int valid;
} Hitch;
static double hitch_ms;
static unsigned long long prof_slot_frame[3]; /* (per frame slot: its frame number -- the capture profiler's GPU times) */
static Hitch hitch[3], hcur; /* (per frame slot: NFRAMES, checked below) */
static double h_last_present, h_avg_gpu, h_avg_int;
static unsigned long long h_reported;
/* the reports: kept in memory and written at the exit (written as they come, to a pipe, they made later frames slow --
 * and those were then reported in turn) */
static char *hbuf;
static size_t hlen, hcap = 64u << 20;
static void hprint(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void hprint(const char *fmt, ...) {
	va_list ap;
	int n;
	if (!hitch_ms) {
		va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
		return;
	}
	if (!hbuf && !(hbuf = (char *)malloc(hcap))) return;
	if (hlen + 4096 > hcap) return; /* (full: the rest dropped) */
	va_start(ap, fmt);
	n = vsnprintf(hbuf + hlen, hcap - hlen, fmt, ap);
	va_end(ap);
	if (n > 0) hlen += (size_t)n < hcap - hlen ? (size_t)n : hcap - hlen - 1;
}
static int hitch_full;
/* the buffered reports out (written to stderr at most once a second, after a report: a killed run keeps them) */
static void hitch_out(void) {
	if (hbuf && hlen) { if (hlen + 4096 > hcap) hitch_full = 1; fwrite(hbuf, 1, hlen, stderr); fflush(stderr); }
	hlen = 0;
}
static void hitch_flush(void) {
	hitch_out();
	if (h_reported) { fprintf(stderr, "xrc: %llu hitches reported%s\n", h_reported, hitch_full ? " (the report buffer filled up: later ones dropped)" : ""); fflush(stderr); }
	hlen = 0;
}
/* the calling thread's CPU time, ms (Windows: its cycles, at a rate measured once -- GetThreadTimes counts in clock ticks
 * of ~15.6 ms) */
static double h_thread_cpu_ms(void) {
#ifdef _WIN32
	static double cyc_per_ms;
	ULONG64 c;
	if (!cyc_per_ms) {
		ULONG64 c0, c1;
		double t0 = now_ms(), t1;
		QueryThreadCycleTime(GetCurrentThread(), &c0);
		do t1 = now_ms(); while (t1 - t0 < 20); /* (running all along: cycles per ms of real time) */
		QueryThreadCycleTime(GetCurrentThread(), &c1);
		cyc_per_ms = (double)(c1 - c0) / (t1 - t0);
	}
	QueryThreadCycleTime(GetCurrentThread(), &c);
	return (double)c / cyc_per_ms;
#else
	struct timespec ts;
	clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
	return ts.tv_sec * 1e3 + ts.tv_nsec * 1e-6;
#endif
}
#define HC(field, v) (hcur.field += (v))
#else
#define HC(field, v) ((void)0)
#endif
#define LOG(...) do { if (vlog) fprintf(stderr, __VA_ARGS__); } while (0)
/* VK_KHR_portability_subset (macOS: MoltenVK): what the device lacks of full Vulkan (the extension is a provisional
 * one, its struct written out here; VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PORTABILITY_SUBSET_FEATURES_KHR) */
typedef struct {
	VkStructureType sType;
	void *pNext;
	VkBool32 constantAlphaColorBlendFactors, events, imageViewFormatReinterpretation, imageViewFormatSwizzle,
	    imageView2DOn3DImage, multisampleArrayImage, mutableComparisonSamplers, pointPolygons, samplerMipLodBias,
	    separateStencilMaskRef, shaderSampleRateInterpolationFunctions, tessellationIsolines, tessellationPointMode,
	    triangleFans, vertexAttributeAccessBeyondStride;
} PortabilityFeatures;
static PortabilityFeatures port_f;
static int have_port, no_lod_bias; /* (a portability device; one without sampler LOD bias: biases dropped) */
static void plat_unusable(const char *why); /* (the game cannot draw: a message, below) */
static void die(const char *what, VkResult r) {
	static int dying;
	if (__atomic_exchange_n(&dying, 1, __ATOMIC_ACQ_REL)) { /* (a second thread's error of the same failure: the first ends the game, its message still up) */
#ifndef __APPLE__ /* (there the message may need this very thread) */
		for (;;) { struct timespec ts = {1, 0}; nanosleep(&ts, 0); }
#endif
	}
	/* (VK_ERROR_DEVICE_LOST -- a driver crash or reset, the GPU gone: nothing can be drawn any more -- said in the
	 * player's log too: its builds print nothing else) */
	if (r == VK_ERROR_DEVICE_LOST) xrc_log("xrc: vulkan: the GPU device was lost (%s): the graphics driver crashed or reset it -- the game ends\n", what);
	else xrc_log("xrc: vulkan: %s failed (%d): the game ends\n", what, (int)r); /* (in the player's log too: 2026-12-16, WhiteRecomp #71) */
	xrc_log_flush();
#ifdef _WIN32
	if (!xrc_getenv("XRC_VK_HEADLESS")) {
		char t[768];
		snprintf(t, sizeof t, "The graphics driver (Vulkan) failed: %s (error %d).\n\nUpdating the graphics driver may help. The game's .log beside it has the details.", what, (int)r);
		MessageBoxA(0, t, "The game cannot go on", 0x10 | 0x40000 /* MB_ICONERROR | MB_TOPMOST */);
	}
#else
	{ /* (Linux, macOS, iOS: a message too -- the game just closed there. 2026-12-24) */
		char t[768];
		snprintf(t, sizeof t, "The graphics driver (Vulkan) failed: %s (error %d).\n\nUpdating the graphics driver may help. The game's .log has the details.", what, (int)r);
		xrc_error_box("FINAL FANTASY XIII cannot go on", t);
	}
#endif
	xrc_exit_now(3); /* (not exit: an exit handler waiting for the lost device -- the pipeline cache's save -- must not keep the game) */
}
static void dev_lost(const char *where) { die(where, VK_ERROR_DEVICE_LOST); }
#define VKC(call) do { VkResult r_ = (call); if (r_ < 0) die(#call, r_); } while (0)

/* ============================================================================================ the window
 * Linux / Windows: an SDL2 window of our own (Linux: SDL2 loaded at run time; Windows: linked in -- sdl_static.c), its
 * events the game's keyboard, mouse and cursor (hle_dinput.c, hle_user32.c; Windows too since 2026-11-22: the game's
 * window has no real one, no Win32 messages reach it). macOS: Cocoa (xrc_cocoa.c); Android: the activity's window. */
static void *window;
/* a frame has reached the window (a present succeeded). Before that a window may read as hidden without being so:
 * Wayland maps a window at its first presented frame, so "hidden until shown" would never show it */
static int win_shown;
static void win_presented(VkResult r) {
	if ((r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) && !__atomic_exchange_n(&win_shown, 1, __ATOMIC_ACQ_REL))
		fprintf(stderr, "xrc: vulkan: the first frame is presented to the window\n");
}
/* Auto resolution (2026-12-21; the launcher's Aspect Ratio "Auto", XRC_RESOLUTION=auto): before the game starts (xrc_rt.c
 * main), the window is made -- maximized, or full screen for Start Fullscreen; a phone's / tablet's screen -- and its
 * inside's size in pixels becomes XRC_RESOLUTION, which everything after reads as if the player had picked it (the game's
 * -Width= / -Height=, hle_kernel32.c; the aspect ratio's fixes). No wider than 48:9, no taller than square (then drawn
 * at that shape, the window's rest bars), even. Measured once: a window resized later scales the picture, as with any
 * resolution (the game draws at one size for the whole run). Not measured (no window): XRC_RESOLUTION unset, so the
 * game's own -Width= / -Height= in XRC_GAME_ARGS -- the launcher's fallback -- are used. */
static int auto_live; /* (Auto measured: the game's size may follow the window -- xrc_live_res_poll) */
static void auto_apply(int w, int h, const char *what) {
	int w0 = w, h0 = h;
	char b[32];
	if (h > w) h = w;
	if ((long long)w * 9 > (long long)h * 48) w = (int)((long long)h * 48 / 9);
	w &= ~1; h &= ~1;
	if (w < 320 || h < 200 || w > 16384 || h > 16384) {
		xrc_unsetenv("XRC_RESOLUTION");
		xrc_log("xrc: resolution Auto: %s measured %dx%d -- not usable; the game's own -Width= / -Height= instead\n", what, w0, h0);
		return;
	}
	snprintf(b, sizeof b, "%dx%d", w, h);
	xrc_setenv("XRC_RESOLUTION", b, 1);
	auto_live = 1;
	xrc_log("xrc: resolution Auto: %dx%d (%s %dx%d)\n", w, h, what, w0, h0);
}
static int auto_wanted(void) { const char *r = xrc_getenv("XRC_RESOLUTION"); return r && !strcmp(r, "auto"); }
#if defined(__ANDROID__)
/* Android: the activity's window (xrc_android.c), its input from xrc_android.c's queue */
#include <android/native_window.h>
#include "xrc_android.h"
typedef struct { VkStructureType sType; const void *pNext; VkFlags flags; ANativeWindow *window; } AndroidSurfaceInfo;
typedef VkResult (VKAPI_PTR *PFN_CreateAndroidSurface)(VkInstance, const AndroidSurfaceInfo *, const VkAllocationCallbacks *, VkSurfaceKHR *);
/* The display's rate (2026-11-28: on the S24 FE the frame limiter never handed the pacing to vsync -- the refresh rate
 * was "not known" here -- so its own clock ran beside a 60 / 120 Hz display's FIFO: uneven frames, the game's steps
 * uneven with them). android_frame_rate asks the system for the game's rate (ANativeWindow_setFrameRate, API 30;
 * WithChangeStrategy ALWAYS, API 31: a fixed-rate source, the display switched to a mode it divides -- the S24 FE's
 * 60 Hz) at each new window; plat_refresh_hz reads the mode the window is really shown at (VK_GOOGLE_display_timing's
 * refresh cycle: the platform's swap chain asks the window, any GPU). Only with XRC_ANDROID_FPS=N (that rate asked; 0: none)
 * since 2026-11-30: unset, neither -- v20's way, the limiter's own clock (players' phones ran faster). */
static PFN_vkGetRefreshCycleDurationGOOGLE gdt_refresh;
#include <dlfcn.h>
int xrc_android_target_hz = 60; /* (the rate asked for: XRC_FRAME_LIMIT, or the high frame rate's) */
/* the rate the display is asked for: XRC_ANDROID_FPS=N (0: none); else Options > FPS over 60 (XRC_FPS=N: that rate) or
 * (XRC_FPS=vsync / max: none since 12-14, below); else none
 * (2026-12-10: over 60 fps on phones too -- a 60 Hz mode's FIFO would hold the game at 60) */
static int lsfg_asked(void); /* (XRC_LSFG=1, and what it needs is there) */
static int android_ask_hz(void) {
	const char *e = xrc_getenv("XRC_ANDROID_FPS"), *f = xrc_getenv("XRC_FPS");
	int n = f ? atoi(f) : 0;
	if (e) return atoi(e);
#ifdef XRC_LSFG_HERE
	if (lsfg_asked()) return 2 * (n >= 24 && n <= 120 ? n : 60); /* (frame generation: twice the game's rate -- vk_lsfg.h) */
#endif
	/* (VSync / max: nothing asked, the limiter's own clock -- as v0.0.36. 12-10 to 12-14 they asked 120 and paced the frames
	 * by the screen's vertical blanks: on a 120 Hz handheld -- WhiteRecomp #73, an AYN Odin 2 Portal Pro -- smooth for a
	 * second, then a stutter, the game never holding 120. A rate over 60 still asks for it: XRC_FPS=N, chosen) */
	if (f && (!strcmp(f, "vsync") || !strcmp(f, "max"))) return 0;
	if (n > 61) return n > 360 ? 360 : n;
	return 0;
}
/* (live: the FPS option changed in the game -- 0 then takes back an earlier request: the system's own rate) */
static void android_frame_rate(void *w, int live) {
	typedef int32_t (*SetFR)(ANativeWindow *, float, int8_t);
	typedef int32_t (*SetFRS)(ANativeWindow *, float, int8_t, int8_t);
	static void *lib;
	static SetFR fr;
	static SetFRS frs;
	static int looked;
	int hz = android_ask_hz(), rc = -1;
	if (!w || hz < 0 || (hz == 0 && !live)) return; /* (2026-11-30: only when asked -- v20 asked nothing, and its phones ran faster) */
	if (!looked) {
		looked = 1;
		if ((lib = dlopen("libandroid.so", RTLD_NOW)) != 0) {
			frs = (SetFRS)dlsym(lib, "ANativeWindow_setFrameRateWithChangeStrategy");
			fr = (SetFR)dlsym(lib, "ANativeWindow_setFrameRate");
		}
	}
	if (frs) rc = frs((ANativeWindow *)w, (float)hz, 1 /* FIXED_SOURCE */, 1 /* CHANGE_FRAME_RATE_ALWAYS */);
	else if (fr) rc = fr((ANativeWindow *)w, (float)hz, 1);
	xrc_log("xrc: android: the display asked for %d fps%s (%s)\n", hz, hz ? "" : " (none: the system's choice)", rc == 0 ? "accepted" : !frs && !fr ? "not on this Android" : "refused");
}
static int android_refresh_hz(void); /* (below: the swap chain's) */
/* the window going (xrc_vk_window_lost, the activity's thread): set until the game's thread has taken the swap chain
 * and surface off it (wl_check) -- an acquire under way gives up (swap_acquire). wl_m: wl_have (a surface on the
 * window), wl_new (a new window, xrc_vk_window_new) */
static int wl_lost;
static pthread_mutex_t wl_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wl_c = PTHREAD_COND_INITIALIZER;
static int wl_have, wl_new;
static int have_swapchain_ext; /* (VK_KHR_swapchain on the device: d3_be_init) */
static int plat_window(const char **iext, u32 *niext) {
	window = xrc_android_window();
	/* (the surface extensions whether or not there is a window yet: one may come later -- xrc_vk_window_new) */
	iext[(*niext)++] = "VK_KHR_surface";
	iext[(*niext)++] = "VK_KHR_android_surface";
	if (!window) { fprintf(stderr, "xrc: vulkan: no window yet: drawing without one\n"); return 0; }
	return 1;
}
void xrc_auto_resolution(void) {
	void *wn;
	int k;
	if (!auto_wanted()) return;
	for (k = 0; k < 500 && !xrc_android_window(); k++) usleep(10000); /* (the activity's surface: up to 5 s) */
	wn = xrc_android_window();
	auto_apply(wn ? ANativeWindow_getWidth((ANativeWindow *)wn) : 0, wn ? ANativeWindow_getHeight((ANativeWindow *)wn) : 0, "the screen");
}
/* (the window taken again under wl_m: one going meanwhile -- xrc_vk_window_lost -- then waits for this surface to be
 * taken off it) */
static int plat_surface(VkInstance in, VkSurfaceKHR *out) {
	AndroidSurfaceInfo si;
	PFN_CreateAndroidSurface f = (PFN_CreateAndroidSurface)vkGetInstanceProcAddr_(in, "vkCreateAndroidSurfaceKHR");
	int ok;
	pthread_mutex_lock(&wl_m);
	wl_new = 0;
	window = xrc_android_window();
	memset(&si, 0, sizeof si);
	si.sType = (VkStructureType)1000008000; /* VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR */
	si.window = (ANativeWindow *)window;
	ok = window && f && f(in, &si, 0, out) >= 0;
	if (ok) wl_have = 1;
	if (ok) android_frame_rate(window, 0);
	pthread_mutex_unlock(&wl_m);
	return ok;
}
static void plat_size(int *w, int *h) { if (!window) { *w = *h = 0; return; } *w = ANativeWindow_getWidth((ANativeWindow *)window); *h = ANativeWindow_getHeight((ANativeWindow *)window); }
static int plat_hidden(void) { return xrc_android_hidden(); }
/* (2026-11-30: 0 -- not known -- as v20 unless XRC_ANDROID_FPS: the frame limiter keeps its own clock. Paced by vsync instead
 * (FIFO, the queue kept to a frame), a phone's 17-30 ms frames waited for the next vertical blank: 30 fps) */
static int plat_refresh_hz(void) {
	static unsigned g;
	static int asked = -1;
	if (asked < 0 || XRC_ENV_CHANGED(g)) { /* (at first, and when the in-game menu's FPS changes: the display asked again) */
		int hz = android_ask_hz();
		if (asked >= 0 && hz != asked) { pthread_mutex_lock(&wl_m); if (window && wl_have) android_frame_rate(window, 1); pthread_mutex_unlock(&wl_m); }
		asked = hz;
	}
	return asked > 0 && !lsfg_asked() ? android_refresh_hz() : 0; /* (generated frames: the limiter's own clock paces the real ones) */ /* (the rate known when one was asked: XRC_ANDROID_FPS, FPS over 60) */
}
static void *plat_device_window(void) { return window; }
static void plat_resize(int w, int h) { (void)w; (void)h; } /* (the screen's size: the picture is scaled to it) */
static int menu_mx, menu_my; /* (the mouse, in the window's points: the page's clicks) */
static void pump_events(void) {
	XrcAEvent e;
	int ww = 0, wh = 0, gw = (int)dev.pp[0], gh = (int)dev.pp[1], vx0 = 0, vy0 = 0;
	/* (no window -- not yet, or gone: xrc_vk_window_lost -- the queue still emptied: keys, focus; not kept for the next) */
	if (window) { ww = ANativeWindow_getWidth((ANativeWindow *)window); wh = ANativeWindow_getHeight((ANativeWindow *)window); }
	if (ww <= 0 || wh <= 0 || gw <= 0 || gh <= 0) { ww = gw = 1; wh = gh = 1; }
	{ /* (the pointer mapped from the picture's part of the screen, as on the other systems) */
		int vw, vh;
		if (xrc_view_w == gw && xrc_view_h == gh && xrc_view_map(ww, wh, &vx0, &vy0, &vw, &vh)) { ww = vw; wh = vh; }
	}
	while (xrc_android_poll(&e)) {
		switch (e.type) {
		case XRC_AE_KEY: if (!boost_key(e.a, e.b, 0)) xrc_input_key(e.a, e.b); break;
		case XRC_AE_MOTION:
			menu_mx = e.a; menu_my = e.b;
			if (xrc_menu_is_open()) { xrc_menu_mouse(0, (float)(menu_mx - vx0), (float)(menu_my - vy0), ww, wh); break; }
			xrc_input_mouse(e.c, e.d, 0);
			xrc_user32_mouse_move(e.c * gw / ww, e.d * gh / wh, (e.a - vx0) * gw / ww, (e.b - vy0) * gh / wh);
			break;
		case XRC_AE_BUTTON:
			if (xrc_menu_is_open()) { xrc_menu_mouse(e.b ? (e.a == 3 ? 2 : 1) : 4, (float)(menu_mx - vx0), (float)(menu_my - vy0), ww, wh); break; }
			xrc_input_button(e.a, e.b); xrc_user32_mouse_button(e.a, e.b); break;
		case XRC_AE_WHEEL: xrc_input_mouse(0, 0, e.a * 120); xrc_user32_mouse_wheel(e.a * 120); break;
		case XRC_AE_FOCUS: if (!e.a) { xrc_input_release_all(); xrc_user32_mouse_release_all(); } break;
		}
	}
}
#elif defined(XRC_IOS)
/* iOS / iPadOS: the app's view (xrc_ios.c: a CAMetalLayer, VK_EXT_metal_surface through the app's MoltenVK), its
 * hardware keyboard's keys from xrc_ios.c's queue; the touch controls and game controllers reach the game as its
 * controller (hle_dinput.c XRC_PLATFORM_PAD). In the background the game's thread waits in pump_events (xrc_ios_park):
 * iOS ends an app that uses the GPU there. */
#include "xrc_ios.h"
#include "xrc_touch.h"
static void plat_unusable(const char *why);
static int plat_window(const char **iext, u32 *niext) {
	int k;
	for (k = 0; k < 500 && !xrc_ios_layer(); k++) usleep(10000); /* (the view is made on the main thread: up to 5 s) */
	window = xrc_ios_layer();
	iext[(*niext)++] = "VK_KHR_surface";
	iext[(*niext)++] = "VK_EXT_metal_surface";
	if (!window) { fprintf(stderr, "xrc: vulkan: no window: drawing without one\n"); return 0; }
	return 1;
}
void xrc_auto_resolution(void) {
	int k, w = 0, h = 0;
	if (!auto_wanted()) return;
	for (k = 0; k < 500 && !xrc_ios_layer(); k++) usleep(10000); /* (the view: up to 5 s) */
	if (xrc_ios_layer()) xrc_ios_pixel_size(&w, &h);
	auto_apply(w, h, "the screen");
}
static int plat_surface(VkInstance in, VkSurfaceKHR *out) {
	typedef struct { VkStructureType sType; const void *pNext; VkFlags flags; const void *pLayer; } MetalSurfaceInfo;
	typedef VkResult (VKAPI_PTR *PFN_CreateMetal)(VkInstance, const MetalSurfaceInfo *, const VkAllocationCallbacks *, VkSurfaceKHR *);
	MetalSurfaceInfo si;
	PFN_CreateMetal f = (PFN_CreateMetal)vkGetInstanceProcAddr_(in, "vkCreateMetalSurfaceEXT");
	VkResult r;
	memset(&si, 0, sizeof si);
	si.sType = (VkStructureType)1000217000; /* VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT */
	si.pLayer = window;
	if (!si.pLayer || !f) { fprintf(stderr, "xrc: vulkan: no Metal layer / no vkCreateMetalSurfaceEXT\n"); return 0; }
	r = f(in, &si, 0, out);
	if (r < 0) fprintf(stderr, "xrc: vulkan: vkCreateMetalSurfaceEXT: %d\n", (int)r);
	return r >= 0;
}
static void plat_size(int *w, int *h) { xrc_ios_pixel_size(w, h); }
static int plat_hidden(void) { return xrc_ios_hidden(); }
/* (the screen's rate only when over-60 was asked -- FPS over 60, VSync: ProMotion's 120 Hz; else the limiter's clock, as Android) */
static int plat_refresh_hz(void) {
	const char *f = xrc_getenv("XRC_FPS");
	return f && (!strcmp(f, "vsync") || !strcmp(f, "max") || atoi(f) > 61) ? xrc_ios_refresh_hz() : 0;
}
static void *plat_device_window(void) { return window; }
static void plat_resize(int w, int h) { (void)w; (void)h; } /* (the screen's size: the picture is scaled to it) */
static void pump_events(void) {
	XrcIEvent e;
	xrc_ios_park(); /* (in the background: waits here until the app is in front again) */
	while (xrc_ios_poll(&e)) {
		switch (e.type) {
		case XRC_IE_KEY: if (!boost_key(e.a, e.b, 0) && !fov_key(e.a, e.b, 0)) xrc_input_key(e.a, e.b); break; /* (a hardware keyboard: F1-F4, F8 Boosters; F5-F7 the fov) */
		case XRC_IE_FOCUS: if (!e.a) { xrc_input_release_all(); xrc_user32_mouse_release_all(); } break;
		}
	}
}
#elif defined(__APPLE__) || defined(XRC_COCOA_EMU)
static int mac_fs; /* (fullscreen: Start Fullscreen, F11, the in-game menu) */
/* macOS: an AppKit window of our own (xrc_cocoa.c: NSWindow with a CAMetalLayer, VK_EXT_metal_surface through MoltenVK),
 * its keyboard and mouse to the DirectInput / user32 HLE as the Linux window's are. (SDL2 still plays the sound and reads
 * the game controllers.) XRC_COCOA_EMU: the test of that code on Linux against GNUstep, drawn through an Xlib surface. */
#include "xrc_cocoa.h"
static void plat_unusable(const char *why);
static int plat_window(const char **iext, u32 *niext) {
	int w = (int)dev.pp[0], h = (int)dev.pp[1];
	up_out_size(&w, &h);
	/* (the game's first device is 1x1: never smaller than 1280x720 to begin with -- plat_resize takes it to the real one) */
	if (w < 640 || h < 360) { w = 1280; h = 720; }
	if (!xrc_mac_open(w, h, "FINAL FANTASY XIII")) {
		fprintf(stderr, "xrc: vulkan: no window: drawing without one\n");
		plat_unusable("The game's window could not be made (AppKit).");
		return 0;
	}
	window = (void *)1; /* (the window is xrc_cocoa.c's own; Auto resolution: of the size xrc_mac_auto_size measured) */
	if (xrc_getenv("XRC_FULLSCREEN") && atoi(xrc_getenv("XRC_FULLSCREEN")) > 0) { xrc_mac_toggle_fullscreen(); mac_fs = 1; } /* (Start Fullscreen) */
	iext[(*niext)++] = "VK_KHR_surface";
#ifdef XRC_COCOA_EMU
	iext[(*niext)++] = "VK_KHR_xlib_surface";
#else
	iext[(*niext)++] = "VK_EXT_metal_surface";
#endif
	return 1;
}
static int plat_surface(VkInstance in, VkSurfaceKHR *out) {
#ifdef XRC_COCOA_EMU
	typedef struct { VkStructureType sType; const void *pNext; VkFlags flags; void *dpy; unsigned long window; } XlibSurfaceInfo;
	typedef VkResult (VKAPI_PTR *PFN_CreateXlib)(VkInstance, const XlibSurfaceInfo *, const VkAllocationCallbacks *, VkSurfaceKHR *);
	XlibSurfaceInfo si;
	PFN_CreateXlib f = (PFN_CreateXlib)vkGetInstanceProcAddr_(in, "vkCreateXlibSurfaceKHR");
	memset(&si, 0, sizeof si);
	si.sType = (VkStructureType)1000004000; /* VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR */
	if (!xrc_mac_x11(&si.dpy, &si.window)) { fprintf(stderr, "xrc: vulkan: the GNUstep window has no X11 window\n"); return 0; }
	return f && f(in, &si, 0, out) >= 0;
#else
	typedef struct { VkStructureType sType; const void *pNext; VkFlags flags; const void *pLayer; } MetalSurfaceInfo;
	typedef VkResult (VKAPI_PTR *PFN_CreateMetal)(VkInstance, const MetalSurfaceInfo *, const VkAllocationCallbacks *, VkSurfaceKHR *);
	MetalSurfaceInfo si;
	PFN_CreateMetal f = (PFN_CreateMetal)vkGetInstanceProcAddr_(in, "vkCreateMetalSurfaceEXT");
	VkResult r;
	memset(&si, 0, sizeof si);
	si.sType = (VkStructureType)1000217000; /* VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT */
	si.pLayer = xrc_mac_layer();
	if (!si.pLayer) { fprintf(stderr, "xrc: vulkan: the window has no Metal layer\n"); return 0; }
	if (!f) { fprintf(stderr, "xrc: vulkan: the Vulkan library has no vkCreateMetalSurfaceEXT (not MoltenVK?)\n"); return 0; }
	r = f(in, &si, 0, out);
	if (r < 0) fprintf(stderr, "xrc: vulkan: vkCreateMetalSurfaceEXT: %d\n", (int)r);
	return r >= 0;
#endif
}
static void plat_size(int *w, int *h) { xrc_mac_pixel_size(w, h); }
void xrc_auto_resolution(void) {
	int w = 0, h = 0, fs;
	if (!auto_wanted()) return;
	fs = xrc_getenv("XRC_FULLSCREEN") && atoi(xrc_getenv("XRC_FULLSCREEN")) > 0;
	xrc_mac_auto_size(fs, &w, &h); /* (the screen's free part with a title bar, or all of it; the window then made that size) */
	auto_apply(w, h, fs ? "the screen" : "the screen's free part");
}
static int plat_hidden(void) { return __atomic_load_n(&win_shown, __ATOMIC_ACQUIRE) && xrc_mac_hidden(); }
static int plat_refresh_hz(void) { return 0; } /* (not known: the frame limiter keeps its clock) */
static void *plat_device_window(void) { return window; }
static void plat_resize(int w, int h) { up_out_size(&w, &h); xrc_mac_set_size(w, h); }
static void pump_events(void) {
	XrcMacEvent e;
	static int rel = -1, focused = 1;
	static double fx, fy, fz; /* (the motion's and the wheel's fractions, kept for the next event) */
	int ww = 0, wh = 0, gw = (int)dev.pp[0], gh = (int)dev.pp[1], vx0 = 0, vy0 = 0;
	if (!window) return;
	{ /* Fullscreen changed in the in-game menu (xrc_menu.c) */
		static unsigned g;
		if (XRC_ENV_CHANGED(g)) { const char *fe = xrc_getenv("XRC_FULLSCREEN"); int want = fe && atoi(fe) > 0; if (want != mac_fs) { xrc_mac_toggle_fullscreen(); mac_fs = want; } }
	}
	{ /* the pointer held while the game's camera reads it (as on the other systems); XRC_NO_MOUSE_GRAB=1: never */
		int want = xrc_user32_mouse_look() && focused && !xrc_getenv("XRC_NO_MOUSE_GRAB");
		if (want != rel) { rel = want; xrc_mac_set_relative(want); }
	}
	xrc_mac_point_size(&ww, &wh);
	if (ww <= 0 || wh <= 0 || gw <= 0 || gh <= 0) { ww = gw = 1; wh = gh = 1; }
	{
		int vw, vh;
		if (xrc_view_w == gw && xrc_view_h == gh && xrc_view_map(ww, wh, &vx0, &vy0, &vw, &vh)) { ww = vw; wh = vh; }
	}
	while (xrc_mac_poll(&e)) {
		switch (e.type) {
		case XRC_ME_CLOSE:
			fprintf(stderr, "xrc: vulkan: the window was closed\n");
			xrc_exit_now(0);
		case XRC_ME_FOCUS:
			focused = e.a;
			if (!e.a) { xrc_input_release_all(); xrc_user32_mouse_release_all(); }
			break;
		case XRC_ME_KEY:
			if (e.a == 68) { if (e.b && !e.c) { xrc_mac_toggle_fullscreen(); mac_fs = !mac_fs; xrc_setenv("XRC_FULLSCREEN", mac_fs ? "1" : "0", 1); } break; } /* F11: full screen (also Cmd-Ctrl-F) */
			if (boost_key(e.a, e.b, e.c)) break; /* (F1-F4, F8-F10 with Boosters) */
			if (fov_key(e.a, e.b, e.c)) break; /* (F5-F7: the fov) */
			xrc_input_key(e.a, e.b);
			break;
		case XRC_ME_MOTION: {
			int dx, dy;
			fx += e.dx; fy += e.dy;
			dx = (int)fx; dy = (int)fy;
			fx -= dx; fy -= dy;
			xrc_input_mouse(dx, dy, 0);
			xrc_user32_mouse_move(dx * gw / ww, dy * gh / wh, rel == 1 ? -1 : ((int)e.x - vx0) * gw / ww, rel == 1 ? -1 : ((int)e.y - vy0) * gh / wh);
			break;
		}
		case XRC_ME_BUTTON: xrc_input_button(e.a, e.b); xrc_user32_mouse_button(e.a, e.b); break;
		case XRC_ME_WHEEL: {
			int dz;
			fz += e.dy * 120;
			dz = (int)fz;
			fz -= dz;
			if (dz) { xrc_input_mouse(0, 0, dz); xrc_user32_mouse_wheel(dz); }
			break;
		}
		}
	}
}
#else
static void *sdl_lib;
#ifdef _WIN32
/* (Windows: SDL2 linked in -- xrc_dlopen_sdl2 / xrc_dlsym answer from sdl_static.c's table; no setenv in the C library) */
#define RTLD_NOW 2
#define RTLD_LOCAL 0
#endif
/* Linux: SDL takes windows and events only on the process's main thread (SDL fails or aborts otherwise). The game's
 * D3D calls come from its first thread, which is that one (xrc_rt.c main -> xrc_dispatch); said once if not (Linux too) */
#ifdef __APPLE__
int pthread_main_np(void); /* (<pthread.h> on macOS; declared again for checks against other headers) */
static int sdl_main_thread(void) { return pthread_main_np() != 0; }
#elif defined(__linux__)
#include <sys/syscall.h>
static int sdl_main_thread(void) { return syscall(SYS_gettid) == getpid(); }
#else
static int sdl_main_thread(void) { return 1; }
#endif
static void sdl_thread_check(const char *what) {
	static int said;
	if (!said && !sdl_main_thread()) {
		said = 1;
		fprintf(stderr, "xrc: vulkan: %s runs off the main thread (macOS's Cocoa does not allow that)\n", what);
	}
}
static int bg_window; /* (XRC_BG_WINDOW: test builds) */
static int sdl_fs; /* (fullscreen: F11, or XRC_FULLSCREEN=1 -- the launcher's Start Fullscreen -- from the start) */
static int (*SDL_Init_)(unsigned);
static void *(*SDL_CreateWindow_)(const char *, int, int, int, int, unsigned);
static int (*SDL_Vulkan_GetInstanceExtensions_)(void *, unsigned *, const char **);
static int (*SDL_Vulkan_CreateSurface_)(void *, VkInstance, VkSurfaceKHR *);
static void (*SDL_Vulkan_GetDrawableSize_)(void *, int *, int *);
static void (*SDL_SetWindowSize_)(void *, int, int);
static int (*SDL_PollEvent_)(void *);
static const char *(*SDL_GetError_)(void);
static void (*SDL_GetWindowSize_)(void *, int *, int *);
static int (*SDL_SetRelativeMouseMode_)(int);
static int (*SDL_ShowCursor_)(int);
static int (*SDL_SetWindowFullscreen_)(void *, unsigned);
static unsigned (*SDL_GetWindowFlags_)(void *);
static const char *(*SDL_GetCurrentVideoDriver_)(void);
static void (*SDL_GetVersion_)(unsigned char *);
static void *(*SDL_CreateRGBSurfaceFrom_)(void *, int, int, int, int, unsigned, unsigned, unsigned, unsigned);
static void (*SDL_SetWindowIcon_)(void *, void *);
static void (*SDL_FreeSurface_)(void *);
static int (*SDL_GetWindowDisplayIndex_)(void *);
static int (*SDL_GetCurrentDisplayMode_)(int, void *);
static int (*SDL_GetDisplayUsableBounds_)(int, void *);
static void (*SDL_SetWindowPosition_)(void *, int, int);
static void win_fit(int w, int h);
/* the in-game menu's Window Size (xrc_menu.c, XRC_WINDOW_SIZE=WxH): with Stretch To Fill on and a window, the window is
 * made that size -- any shape; the game still draws at its own resolution, scaled to fill it (xrc_view_rect). 0 / unset /
 * Stretch off / fullscreen: none (1 and *w, *h: that size) */
static int win_size_want(int *w, int *h) {
	const char *v = xrc_getenv("XRC_WINDOW_SIZE"), *st = xrc_getenv("XRC_STRETCH"), *fs = xrc_getenv("XRC_FULLSCREEN");
	int a = 0, b = 0;
	if (!v || !(st && atoi(st) != 0) || (fs && atoi(fs) > 0)) return 0;
	if (sscanf(v, "%dx%d", &a, &b) != 2 || a < 320 || b < 200 || a > 16384 || b > 16384) return 0;
	*w = a; *h = b;
	return 1;
}
/* ---- several displays (2026-12-11) -----------------------------------------------------------------------------
 * XRC_DISPLAY: the display the window opens on (and its fullscreen: SDL's fullscreen is the window's display's) --
 * unset / 0: the system's primary, as always; 1..8: that display, in SDL's order (1 the primary); "last": the display
 * the window was on when last moved, the window where it was (kept in <the .cfg>.window: disp_save). The in-game menu's
 * DISPLAY changes it live: the window (or the fullscreen picture) moved there, fitted to that display (win_fit). Every
 * display is logged at start (name, size, place: the players' logs). A fullscreen window is never minimized when another
 * display is clicked (SDL_VIDEO_MINIMIZE_ON_FOCUS_LOSS=0, set before SDL starts: a guide on the second screen, the game
 * staying up on the first). XRC_MOUSE_CONFINE=1: the pointer kept inside the window while it has the focus (menus and
 * the title too: no click lands on the other display by accident; Alt+Tab still leaves). */
#define DISP_NONE (-0x7fffffff) /* (no place kept) */
static int (*SDL_GetNumVideoDisplays_)(void);
static int (*SDL_GetDisplayBounds_)(int, void *);
static const char *(*SDL_GetDisplayName_)(int);
static void (*SDL_GetWindowPosition_)(void *, int *, int *);
static void (*SDL_SetWindowGrab_)(void *, int);
extern int xrc_display_count; /* (the displays SDL knows: the in-game menu shows DISPLAY with 2 or more -- defined in xrc_menu.c, which every build has) */
typedef struct { int x, y, w, h; } DispRect;
static int disp_moved; /* (frames until a move is kept: pump_events) */
static int disp_n(void) { int n = SDL_GetNumVideoDisplays_ ? SDL_GetNumVideoDisplays_() : 0; return n < 0 ? 0 : n > 16 ? 16 : n; }
static void disp_log(void) {
	int i, n = disp_n();
	xrc_display_count = n;
	for (i = 0; i < n; i++) {
		DispRect r = {0, 0, 0, 0};
		const char *nm = SDL_GetDisplayName_ ? SDL_GetDisplayName_(i) : 0;
		if (SDL_GetDisplayBounds_) SDL_GetDisplayBounds_(i, &r);
		xrc_log("xrc: display %d of %d: %s, %dx%d at %d,%d%s\n", i + 1, n, nm && *nm ? nm : "(no name)", r.w, r.h, r.x, r.y, i ? "" : " (the primary)");
	}
}
/* the display XRC_DISPLAY names (-1: none -- the system's choice; *last: it said "last") */
static int disp_wanted(int *last) {
	const char *e = xrc_getenv("XRC_DISPLAY");
	int n = disp_n(), i;
	*last = 0;
	if (!e || !*e || !strcmp(e, "0")) return -1;
	if (!strcmp(e, "last")) { *last = 1; return -1; }
	i = atoi(e) - 1;
	if (i < 0 || i >= n) {
		static int said;
		if (!said++) xrc_log("xrc: XRC_DISPLAY=%s: there %s %d display%s -- the primary instead\n", e, n == 1 ? "is" : "are", n, n == 1 ? "" : "s");
		return -1;
	}
	return i;
}
static void disp_file(char *p, size_t np) { extern char xrc_cfg_path[4096]; snprintf(p, np, "%s.window", xrc_cfg_path[0] ? xrc_cfg_path : "xrc"); }
/* the place kept for "last" (1: *d the display, *x *y the window's top-left -- inside that display still) */
static int disp_load(int *d, int *x, int *y) {
	char p[4200], line[128];
	FILE *f;
	int ok = 0;
	disp_file(p, sizeof p);
	if (!(f = fopen(p, "r"))) return 0;
	if (fgets(line, sizeof line, f) && sscanf(line, "display=%d x=%d y=%d", d, x, y) == 3 && *d >= 0 && *d < disp_n()) {
		DispRect r = {0, 0, 0, 0};
		ok = 1;
		if (SDL_GetDisplayBounds_ && SDL_GetDisplayBounds_(*d, &r) == 0 && !(*x + 40 >= r.x && *x + 40 < r.x + r.w && *y + 40 >= r.y && *y + 40 < r.y + r.h))
			*x = *y = DISP_NONE; /* (that display moved or shrank: centred on it instead) */
	}
	fclose(f);
	return ok;
}
static void disp_save(void) {
	char p[4200];
	FILE *f;
	int d, x = DISP_NONE, y = DISP_NONE;
	static int lx = DISP_NONE, ly = DISP_NONE, ld = -2;
	if (!window || bg_window || !SDL_GetWindowDisplayIndex_ || (d = SDL_GetWindowDisplayIndex_(window)) < 0) return;
	if (!sdl_fs && SDL_GetWindowPosition_) SDL_GetWindowPosition_(window, &x, &y);
	if (sdl_fs) { x = lx; y = ly; if (d != ld) x = y = DISP_NONE; } /* (fullscreen: the windowed place kept, if on that display) */
	if (d == ld && x == lx && y == ly) return;
	disp_file(p, sizeof p);
	if (!(f = fopen(p, "w"))) return;
	if (x == DISP_NONE) { DispRect r = {0, 0, 0, 0}; if (SDL_GetDisplayBounds_) SDL_GetDisplayBounds_(d, &r); x = r.x + r.w / 4; y = r.y + r.h / 4; }
	fprintf(f, "display=%d x=%d y=%d\n", d, x, y);
	fclose(f);
	ld = d; lx = x; ly = y;
}
/* where the window is made: SDL's x and y for it (centred on the primary when nothing is asked) */
static char disp_was[16]; /* (XRC_DISPLAY as the window was placed for it: disp_follow moves it on a change) */
static void disp_place(int *x, int *y) {
	int last, d = disp_wanted(&last), px, py;
	snprintf(disp_was, sizeof disp_was, "%s", xrc_getenv("XRC_DISPLAY") ? xrc_getenv("XRC_DISPLAY") : "");
	*x = *y = 0x2FFF0000; /* (SDL_WINDOWPOS_CENTERED) */
	if (last && disp_load(&d, &px, &py)) {
		if (px != DISP_NONE) { *x = px; *y = py; } else *x = *y = (int)(0x2FFF0000u | (unsigned)d);
		xrc_log("xrc: the window on display %d, as last time\n", d + 1);
	} else if (d >= 0) { *x = *y = (int)(0x2FFF0000u | (unsigned)d); xrc_log("xrc: the window on display %d (XRC_DISPLAY)\n", d + 1); }
}
static void plat_resize(int w, int h);
/* (pump_events, an environment change: the in-game menu's DISPLAY) the window or its fullscreen moved to the display asked */
static void disp_follow(void) {
	const char *e = xrc_getenv("XRC_DISPLAY"); /* (only a change of XRC_DISPLAY itself: other settings leave a dragged window where it is) */
	int last, d, cur;
	if (!e) e = "";
	if (!strncmp(disp_was, e, sizeof disp_was - 1)) return;
	snprintf(disp_was, sizeof disp_was, "%s", e);
	d = disp_wanted(&last);
	if (!window || bg_window || !SDL_SetWindowPosition_ || !SDL_GetWindowDisplayIndex_) return;
	if (last) { disp_save(); return; }
	if (d < 0) d = 0; /* (PRIMARY: SDL lists the primary display first) */
	if ((cur = SDL_GetWindowDisplayIndex_(window)) == d || cur < 0) return;
	if (sdl_fs && SDL_SetWindowFullscreen_) {
		SDL_SetWindowFullscreen_(window, 0);
		SDL_SetWindowPosition_(window, (int)(0x2FFF0000u | (unsigned)d), (int)(0x2FFF0000u | (unsigned)d));
		SDL_SetWindowFullscreen_(window, 0x1001u);
	} else {
		SDL_SetWindowPosition_(window, (int)(0x2FFF0000u | (unsigned)d), (int)(0x2FFF0000u | (unsigned)d));
		if (dev.pp[0] >= 320 && dev.pp[1] >= 200) plat_resize((int)dev.pp[0], (int)dev.pp[1]); /* (fitted to that display) */
	}
	xrc_log("xrc: the window moved to display %d (the in-game menu)\n", d + 1);
}
#include "xrc_icon.h" /* (the window's icon: tools/icon_gen.sh) */

static int sdl_load(void) {
	if (!sdl_lib) sdl_lib = xrc_dlopen_sdl2(RTLD_NOW | RTLD_LOCAL);
	if (!sdl_lib) return 0;
#define SYM(n) if (!(*(void **)&n##_ = xrc_dlsym(sdl_lib, #n))) return 0;
	SYM(SDL_Init) SYM(SDL_CreateWindow) SYM(SDL_Vulkan_GetInstanceExtensions) SYM(SDL_Vulkan_CreateSurface)
	SYM(SDL_Vulkan_GetDrawableSize) SYM(SDL_PollEvent) SYM(SDL_GetError) SYM(SDL_SetWindowSize)
	*(void **)&SDL_GetWindowFlags_ = xrc_dlsym(sdl_lib, "SDL_GetWindowFlags"); /* (optional: minimized) */
	*(void **)&SDL_GetWindowSize_ = xrc_dlsym(sdl_lib, "SDL_GetWindowSize"); /* (optional: the mouse scaled, captured) */
	*(void **)&SDL_SetRelativeMouseMode_ = xrc_dlsym(sdl_lib, "SDL_SetRelativeMouseMode");
	*(void **)&SDL_ShowCursor_ = xrc_dlsym(sdl_lib, "SDL_ShowCursor"); /* (optional: the pointer hidden while the game hides its cursor) */
	*(void **)&SDL_SetWindowFullscreen_ = xrc_dlsym(sdl_lib, "SDL_SetWindowFullscreen"); /* (optional: F11) */
	*(void **)&SDL_CreateRGBSurfaceFrom_ = xrc_dlsym(sdl_lib, "SDL_CreateRGBSurfaceFrom"); /* (optional: the window's icon) */
	*(void **)&SDL_SetWindowIcon_ = xrc_dlsym(sdl_lib, "SDL_SetWindowIcon");
	*(void **)&SDL_FreeSurface_ = xrc_dlsym(sdl_lib, "SDL_FreeSurface");
	*(void **)&SDL_GetCurrentVideoDriver_ = xrc_dlsym(sdl_lib, "SDL_GetCurrentVideoDriver"); /* (optional: the log) */
	*(void **)&SDL_GetVersion_ = xrc_dlsym(sdl_lib, "SDL_GetVersion");
	*(void **)&SDL_GetWindowDisplayIndex_ = xrc_dlsym(sdl_lib, "SDL_GetWindowDisplayIndex"); /* (optional: the refresh rate, the frame limiter) */
	*(void **)&SDL_GetCurrentDisplayMode_ = xrc_dlsym(sdl_lib, "SDL_GetCurrentDisplayMode");
	*(void **)&SDL_GetDisplayUsableBounds_ = xrc_dlsym(sdl_lib, "SDL_GetDisplayUsableBounds"); /* (optional: win_fit) */
	*(void **)&SDL_SetWindowPosition_ = xrc_dlsym(sdl_lib, "SDL_SetWindowPosition");
	*(void **)&SDL_GetNumVideoDisplays_ = xrc_dlsym(sdl_lib, "SDL_GetNumVideoDisplays"); /* (optional: several displays -- disp_*) */
	*(void **)&SDL_GetDisplayBounds_ = xrc_dlsym(sdl_lib, "SDL_GetDisplayBounds");
	*(void **)&SDL_GetDisplayName_ = xrc_dlsym(sdl_lib, "SDL_GetDisplayName");
	*(void **)&SDL_GetWindowPosition_ = xrc_dlsym(sdl_lib, "SDL_GetWindowPosition");
	*(void **)&SDL_SetWindowGrab_ = xrc_dlsym(sdl_lib, "SDL_SetWindowGrab");
#undef SYM
	return 1;
}
/* the window's events: closing it ends the game; keyboard and mouse go to the DirectInput HLE (SDL2 event layouts) */
static int menu_mx, menu_my; /* (the mouse, in the window's points: the page's clicks) */
#ifdef _WIN32
/* F1 that does not come (12-25: "LB + RB opens the menu, F1 does not"). A controller is read whatever window is in front;
 * a key goes only to the window with the keyboard, and only if no other program takes it first. So, on Windows:
 * - the game's first frame shown and another window still in front -- Windows lets a program bring itself to the front
 *   only when the one in front started it, not the one that one started (RecompLauncher -> the launcher -> the game):
 *   brought there, once;
 * - F1 down by the system's own account, but no key message within a tenth of a second (another program's hotkey), with
 *   the game's window in front -- or nothing in front that can be seen --: the menu opened all the same.
 * XRC_KEY_FOCUS=0: neither. */
static int f1_msg; /* (F1's key message came: this press needs nothing more) */
static long long kf_ms(void) { return (long long)GetTickCount64(); }
static void kf_raise(void) {
	void (*raise)(void *);
	xrc_setenv("SDL_FORCE_RAISEWINDOW", "1", 1);
	if ((*(void **)&raise = xrc_dlsym(sdl_lib, "SDL_RaiseWindow")) != 0) raise(window);
	xrc_setenv("SDL_FORCE_RAISEWINDOW", "0", 1);
}
static void key_focus(void) {
	static int on = -1, raised, was, test_done;
	static long long down_ms; /* (F1 down, its message not here yet: since when) */
	HWND w = (HWND)xrc_view_window, fg;
	int d;
	if (on < 0) on = !(xrc_getenv("XRC_KEY_FOCUS") && *xrc_getenv("XRC_KEY_FOCUS") == '0');
	if (!on || !w) return;
	if (!raised && __atomic_load_n(&win_shown, __ATOMIC_ACQUIRE)) {
		raised = 1;
		fg = GetForegroundWindow();
		if (fg != w && !bg_window && !IsIconic(w)) {
			kf_raise();
			xrc_log("xrc: the window did not have the keyboard as the game started: brought to the front (%s)\n", GetForegroundWindow() == w ? "done" : "Windows did not let it");
		}
	}
	d = (GetAsyncKeyState(VK_F1) & 0x8000) != 0 && !(GetAsyncKeyState(VK_MENU) & 0x8000) && !(GetAsyncKeyState(VK_CONTROL) & 0x8000);
	{ /* XRC_TEST_F1=secs (tools): F1 held down by the system's account alone, a fifth of a second, secs after the first look */
		static long long t0;
		const char *e = xrc_tool_env("XRC_TEST_F1");
		if (!t0) t0 = kf_ms();
		if (e && !test_done && kf_ms() - t0 >= atoi(e) * 1000ll) { d = 1; if (kf_ms() - t0 >= atoi(e) * 1000ll + 200) test_done = 1; }
	}
	if (f1_msg) down_ms = 0; /* (it came, whether before or after the press was seen here) */
	else if (d && !was) down_ms = kf_ms();
	if (!d) f1_msg = 0;
	was = d;
	if (down_ms && kf_ms() - down_ms >= 100) {
		int front;
		down_ms = 0;
		fg = GetForegroundWindow();
		front = fg == w || !fg || !IsWindowVisible(fg) || IsIconic(fg) || fg == GetShellWindow() || (bg_window && xrc_tool_env("XRC_TEST_F1"));
		if (front) {
			if (fg != w && !bg_window) kf_raise();
			xrc_log("xrc: F1 was pressed but did not reach the window (another program's hotkey?): taken from the system\n");
			boost_key(58, 1, 0);
			boost_key(58, 0, 0);
		}
	}
}
#endif
static void pump_events(void) {
	union { unsigned type; unsigned char b[64]; int i[16]; } ev;
	static int rel = -1, focused = 1;
	int ww = 0, wh = 0, gw = (int)dev.pp[0], gh = (int)dev.pp[1], vx0 = 0, vy0 = 0;
	if (!window) return;
	sdl_thread_check("the window's event loop");
	{ /* Fullscreen changed in the in-game menu (xrc_menu.c) */
		static unsigned g;
		if (XRC_ENV_CHANGED(g) && !bg_window && SDL_SetWindowFullscreen_) {
			const char *e = xrc_getenv("XRC_FULLSCREEN");
			int want = e && atoi(e) > 0;
			if (want != sdl_fs && SDL_SetWindowFullscreen_(window, want ? 0x1001u : 0) == 0) sdl_fs = want;
		}
	}
	{ /* the in-game menu's DISPLAY (or the place kept for "last" -- disp_save, once a move has settled) */
		static unsigned g;
		if (XRC_ENV_CHANGED(g)) disp_follow();
		if (disp_moved && !--disp_moved) { int last; (void)disp_wanted(&last); if (last) disp_save(); }
	}
	if (SDL_SetWindowGrab_ && !bg_window) { /* XRC_MOUSE_CONFINE=1: the pointer kept in the window while it has the focus */
		static unsigned g;
		static int on, grab = -1;
		if (XRC_ENV_CHANGED(g)) { const char *e = xrc_getenv("XRC_MOUSE_CONFINE"); on = e && atoi(e) > 0; }
		if ((on && focused) != grab) { grab = on && focused; SDL_SetWindowGrab_(window, grab); }
	}
	{ /* Window Size changed in the in-game menu (or Stretch To Fill / Fullscreen with one set): the window resized now */
		static unsigned g;
		static int lw, lh; /* (the size last asked for: 0 none) */
		if (XRC_ENV_CHANGED(g) && !bg_window && !sdl_fs) {
			int w = 0, h = 0, sc = xrc_getenv("XRC_VK_SCALE") ? atoi(xrc_getenv("XRC_VK_SCALE")) : 1;
			const char *v = xrc_getenv("XRC_WINDOW_SIZE");
			if (sc < 1) sc = 1;
			if (!win_size_want(&w, &h)) {
				if (lw && v && !strcmp(v, "0") && gw > 0 && gh > 0) { w = gw * sc; h = gh * sc; } /* (GAME: back to the game's size) */
				else w = h = 0;
			}
			if (w && (w != lw || h != lh)) { win_fit(w, h); xrc_log("xrc: window size %dx%d (the in-game menu)\n", w, h); }
			if (w) { lw = w; lh = h; } else if (!v || !strcmp(v, "0")) lw = lh = 0;
		}
	}
	/* while the game's camera reads the cursor (mouse look: it recentres it every frame) the pointer is captured, as on
	 * Windows; in menus, the title and cutscenes it is free (the window can be moved). XRC_NO_MOUSE_GRAB=1: never. */
	if (SDL_SetRelativeMouseMode_) {
		int want = xrc_user32_mouse_look() && focused && !xrc_getenv("XRC_NO_MOUSE_GRAB");
		if (want != rel) { rel = want; SDL_SetRelativeMouseMode_(want); }
	}
	if (SDL_ShowCursor_) { /* (the game hides the cursor with ShowCursor: over the window the system pointer is hidden too) */
		static int shown = -1;
		int want = !xrc_user32_cursor_hidden();
		if (want != shown) { shown = want; SDL_ShowCursor_(want); }
	}
	if (SDL_GetWindowSize_) SDL_GetWindowSize_(window, &ww, &wh);
	if (ww <= 0 || wh <= 0 || gw <= 0 || gh <= 0) { ww = gw = 1; wh = gh = 1; }
	{ /* the picture is scaled to fit the window, aspect kept or stretched (be_present): the pointer is mapped from its part of the
	   * window (window points: the drawable may be larger, the proportions are the same) */
		int vw, vh;
		if (xrc_view_w == gw && xrc_view_h == gh && xrc_view_map(ww, wh, &vx0, &vy0, &vw, &vh)) { ww = vw; wh = vh; }
	}
#ifdef _WIN32
	key_focus();
#endif
	while (SDL_PollEvent_(&ev)) {
		switch (ev.type) {
		case 0x100: /* SDL_QUIT */
			fprintf(stderr, "xrc: vulkan: the window was closed\n");
			xrc_exit_now(0); /* (sound stopped first) */
		case 0x200: /* SDL_WINDOWEVENT: focus lost (13) -> nothing held */
			if (ev.b[12] == 13) { xrc_input_release_all(); xrc_user32_mouse_release_all(); focused = 0; }
			if (ev.b[12] == 12) focused = 1; /* (focus gained) */
			if (ev.b[12] == 4 || ev.b[12] == 18) disp_moved = 60; /* (moved, or onto another display: kept a second later -- disp_save) */
			break;
		case 0x300: case 0x301: /* SDL_KEYDOWN / UP: keysym.scancode at 16 (repeats change nothing) */
			if (ev.i[4] == 68) { /* F11 (SDL_SCANCODE_F11): fullscreen (the desktop's mode) on / off -- not the game's */
				if (ev.type == 0x300 && !ev.b[13] && SDL_SetWindowFullscreen_ && SDL_SetWindowFullscreen_(window, sdl_fs ? 0 : 0x1001u) == 0) { sdl_fs = !sdl_fs; xrc_setenv("XRC_FULLSCREEN", sdl_fs ? "1" : "0", 1); } /* (the menu shows it) */
				break;
			}
#ifndef XRC_NO_TOOLS
			if (xrc_prof_key(ev.i[4], ev.type == 0x300, ev.b[13])) break; /* (F10 / F12 with XRC_PROF: a profile capture on / off) */
			if (dbg_key(ev.i[4], ev.type == 0x300, ev.b[13])) break; /* (F1-F10 with XRC_VK_DEBUG_KEYS=1: not the game's) */
#endif
			if (xrc_qsave_key(ev.i[4], (unsigned)ev.i[6] & 0xffffu, ev.type == 0x300, ev.b[13])) break; /* (Alt + 0..9: Quick Save, with Shift Quick Load; the modifiers at 24) */
#ifdef _WIN32
			if (ev.i[4] == 58 && ev.type == 0x300) f1_msg = 1;
#endif
			if (boost_key(ev.i[4], ev.type == 0x300, ev.b[13])) break; /* (F1-F4, F8-F10 with Boosters) */
			if (fov_key(ev.i[4], ev.type == 0x300, ev.b[13])) break; /* (F5-F7: the fov) */
			xrc_input_key(ev.i[4], ev.type == 0x300);
			break;
		case 0x400: /* SDL_MOUSEMOTION: x y at 20, xrel yrel at 28 (window points: scaled to the game's pixels) */
			menu_mx = ev.i[5]; menu_my = ev.i[6];
			if (xrc_menu_is_open()) { xrc_menu_mouse(0, (float)(menu_mx - vx0), (float)(menu_my - vy0), ww, wh); break; }
			xrc_input_mouse(ev.i[7], ev.i[8], 0);
			xrc_user32_mouse_move(ev.i[7] * gw / ww, ev.i[8] * gh / wh, rel == 1 ? -1 : (ev.i[5] - vx0) * gw / ww, rel == 1 ? -1 : (ev.i[6] - vy0) * gh / wh);
			break;
		case 0x401: case 0x402: /* SDL_MOUSEBUTTONDOWN / UP: the button at 16 */
			if (xrc_menu_is_open()) { xrc_menu_mouse(ev.type == 0x401 ? (ev.b[16] == 3 ? 2 : 1) : 4, (float)(menu_mx - vx0), (float)(menu_my - vy0), ww, wh); break; }
			xrc_input_button(ev.b[16], ev.type == 0x401);
			xrc_user32_mouse_button(ev.b[16], ev.type == 0x401);
			break;
		case 0x403: /* SDL_MOUSEWHEEL: y at 20 (WHEEL_DELTA a notch) */
			xrc_input_mouse(0, 0, ev.i[5] * 120);
			xrc_user32_mouse_wheel(ev.i[5] * 120);
			break;
		case 0x1100: case 0x1101: /* SDL_AUDIODEVICEADDED / REMOVED: which at 8 (REMOVED: the opened device's id), iscapture at 12 */
			if (!ev.b[12]) host_audio_device_event(ev.type == 0x1100, (unsigned)ev.i[2]);
			break;
		}
	}
}
/* SDL's video, once (plat_window; xrc_auto_resolution before the game starts): 1 up */
static int sdl_video_up(void) {
	static int up = -1;
	if (up >= 0) return up;
	up = 0;
	xrc_setenv("SDL_NO_SIGNAL_HANDLERS", "1", 0); /* (SIGINT / SIGTERM stay ours: SDL would make them an event) */
	/* (each way of ending up without a window says so: the game runs on, sound and all, with nothing on the screen) */
	/* (SDL alone decides whether there is a display: macOS has no DISPLAY / WAYLAND_DISPLAY at all -- a check for them
	 * here left every Mac without a window, the game running on unseen) */
	if (!sdl_load()) { xrc_log("xrc: vulkan: no window: SDL2 not found or incomplete (install libsdl2-2.0-0)\n"); return 0; }
	xrc_setenv("SDL_VIDEO_MINIMIZE_ON_FOCUS_LOSS", "0", 0); /* (a fullscreen window stays up when another display is clicked: disp_*) */
	xrc_setenv("SDL_WINDOWS_DPI_AWARENESS", "permonitorv2", 0); /* (Windows: the window in the display's pixels, not 96-dpi points the system stretches -- win_fit) */
	if (SDL_Init_(0x20) != 0) {
		/* SDL's choice of video driver failed: each of the others there is a display for (SDL_VIDEODRIVER set: only that) */
		static const char *const drv[2][2] = {{"WAYLAND_DISPLAY", "wayland"}, {"DISPLAY", "x11"}};
		int ok = 0, k2;
		xrc_log("xrc: vulkan: SDL video: %s\n", SDL_GetError_());
		for (k2 = 0; k2 < 2 && !ok && !xrc_getenv("SDL_VIDEODRIVER"); k2++) {
			if (!xrc_getenv(drv[k2][0])) continue;
			xrc_setenv("SDL_VIDEODRIVER", drv[k2][1], 1);
			ok = SDL_Init_(0x20) == 0;
			fprintf(stderr, "xrc: vulkan: SDL video with %s: %s\n", drv[k2][1], ok ? "ok" : SDL_GetError_());
			if (!ok) xrc_unsetenv("SDL_VIDEODRIVER");
		}
		if (!ok) {
			xrc_log("xrc: vulkan: no window: SDL has no video%s\n",
#if defined(__linux__)
			        !xrc_getenv("DISPLAY") && !xrc_getenv("WAYLAND_DISPLAY") ? " (neither DISPLAY nor WAYLAND_DISPLAY is set: not started from the desktop?)" :
#endif
			        "");
			return 0;
		}
	}
	return up = 1;
}
#define XRC_RES_SDL 1 /* (an SDL window here: res_window_poll) */
static int auto_res; /* (XRC_RESOLUTION=auto: the window made before the game starts -- its inside's size the game's resolution, xrc_auto_resolution) */
/* the window, w x h points to begin with (more: SDL window flags), shown -- full screen for Start Fullscreen */
static int win_make(int w, int h, unsigned more) {
	/* (the game makes a 1x1 device first (then its real one, plat_resize): a window that small is no window to see, and a
	 * Wayland compositor need not take the resize that follows (SDL 2.26 drops one made before the window's first
	 * configure) -- so never smaller than 1280x720 to begin with (plat_window) */
#ifdef XRC_TEST_ESCAPE
	/* XRC_BG_WINDOW=1 (test builds only): the window behind the others, never activated and not on the taskbar -- automated
	 * runs (XRC_INPUT) that do not take the keyboard or the screen from whoever is using the PC */
	bg_window = xrc_getenv("XRC_BG_WINDOW") && *xrc_getenv("XRC_BG_WINDOW") != '0';
	if (bg_window) xrc_setenv("SDL_WINDOW_NO_ACTIVATION_WHEN_SHOWN", "1", 1);
#endif
	int wx, wy;
	disp_log(); /* (the displays, in the log; the one asked for: disp_place) */
	disp_place(&wx, &wy);
	window = SDL_CreateWindow_("FINAL FANTASY XIII", wx, wy, w, h, 0x10000000u | 0x20u | 0x2000u | more | (bg_window ? 0x10000u : 0u)); /* (0x10000: SDL_WINDOW_SKIP_TASKBAR) */
	if (!window) {
		xrc_log("xrc: vulkan: no window (%s): drawing without one\n", SDL_GetError_());
#ifdef _WIN32
		{ char t[512]; snprintf(t, sizeof t, "The game's window could not be made: %s", SDL_GetError_()); plat_unusable(t); }
#endif
		return 0;
	}
	{ /* text input off (SDL2 turns it on at start): with it on, an input method (fcitx5 / IBus through Wayland's
	   * text-input protocol, a Windows IME) takes the keys that type something -- on CachyOS / Wayland only Enter,
	   * Escape and Backspace reached the game (2026-12-01). The game reads keys, never text */
		void (*stop_text)(void);
		if ((*(void **)&stop_text = xrc_dlsym(sdl_lib, "SDL_StopTextInput")) != 0) stop_text();
	}
	if (!bg_window && xrc_getenv("XRC_FULLSCREEN") && atoi(xrc_getenv("XRC_FULLSCREEN")) > 0 && SDL_SetWindowFullscreen_ && SDL_SetWindowFullscreen_(window, 0x1001u) == 0) sdl_fs = 1; /* (the desktop's mode: borderless, no mode change) */
	if (SDL_CreateRGBSurfaceFrom_ && SDL_SetWindowIcon_) { /* the icon (the taskbar's, the dock's; Windows: the exe's too) */
		void *s = SDL_CreateRGBSurfaceFrom_((void *)xrc_icon_rgba, XRC_ICON_W, XRC_ICON_H, 32, XRC_ICON_W * 4, 0x000000ffu, 0x0000ff00u, 0x00ff0000u, 0xff000000u);
		if (s) { SDL_SetWindowIcon_(window, s); if (SDL_FreeSurface_) SDL_FreeSurface_(s); }
	}
	{
		unsigned char v[3] = {0, 0, 0};
		if (SDL_GetVersion_) SDL_GetVersion_(v);
		fprintf(stderr, "xrc: vulkan: window %dx%d%s (SDL %d.%d.%d, %s)\n", w, h, (more & 0x80u) ? " maximized" : "", v[0], v[1], v[2],
		        SDL_GetCurrentVideoDriver_ ? SDL_GetCurrentVideoDriver_() : "?");
	}
#ifdef _WIN32
	{ /* the window's HWND (vblank.c: the monitor it is on). SDL_SysWMinfo: version (3 bytes), subsystem (int at 4), then a
	   * union at 8 whose Windows member starts with the HWND */
		int (*wminfo)(void *, void *);
		unsigned char info[128];
		memset(info, 0, sizeof info);
		info[0] = 2; info[1] = 32; info[2] = 8; /* (the SDL it is linked with: 2.32.8) */
		if ((*(void **)&wminfo = xrc_dlsym(sdl_lib, "SDL_GetWindowWMInfo")) != 0 && wminfo(window, info))
			xrc_view_window = *(void **)(info + 8);
		if (bg_window && xrc_view_window) SetWindowPos((HWND)xrc_view_window, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
	}
#endif
	return 1;
}
static int plat_window(const char **iext, u32 *niext) {
	int sc = xrc_getenv("XRC_VK_SCALE") ? atoi(xrc_getenv("XRC_VK_SCALE")) : 1;
	unsigned ne = 0, k;
	const char *names[8];
	sdl_thread_check("creating the window");
	int w = (int)dev.pp[0], h = (int)dev.pp[1];
	up_out_size(&w, &h);
	if (!window) { /* (Auto resolution's was made before the game started: xrc_auto_resolution) */
		if (!sdl_video_up()) return 0;
		if (sc < 1) sc = 1;
		if (w < 640 || h < 360) { w = 1280; h = 720; } /* (the 1x1 first device: win_make) */
		if (!win_make(w * sc, h * sc, 0)) return 0;
		win_fit(w * sc, h * sc); /* (the size in points for these pixels, within the display) */
	}
	if (SDL_Vulkan_GetInstanceExtensions_(window, &ne, 0) && ne <= 8 && SDL_Vulkan_GetInstanceExtensions_(window, &ne, names))
		for (k = 0; k < ne; k++) iext[(*niext)++] = names[k];
	return 1;
}
static int plat_surface(VkInstance in, VkSurfaceKHR *out) { return SDL_Vulkan_CreateSurface_(window, in, out) != 0; }
void xrc_auto_resolution(void) {
	int w = 0, h = 0, lw = -1, lh = -1, k, same = 0;
	if (!auto_wanted()) return;
	sdl_thread_check("creating the window");
	if (sdl_video_up() && win_make(1280, 720, 0x80u /* SDL_WINDOW_MAXIMIZED */)) {
		union { unsigned type; unsigned char b[64]; } ev;
		auto_res = 1;
		/* (until its size holds still -- the maximizing, or the full screen, done: Windows's, a Wayland compositor's
		 * configure; up to 2 s, before the game starts. Events meanwhile dropped: nothing in the game to take them) */
		for (k = 0; k < 200 && same < 5; k++) {
			while (SDL_PollEvent_(&ev)) {}
			SDL_Vulkan_GetDrawableSize_(window, &w, &h);
			if (w == lw && h == lh && w > 0) same++;
			else { same = 0; lw = w; lh = h; }
#ifdef _WIN32
			Sleep(10); /* (not xrc_sleep: the GIL is not taken yet) */
#else
			usleep(10000);
#endif
		}
	}
	auto_apply(w, h, sdl_fs ? "the full-screen window" : "the maximized window");
}
static void plat_size(int *w, int *h) { SDL_Vulkan_GetDrawableSize_(window, w, h); }
/* (minimized or hidden: nothing presented -- on Wayland a FIFO present into a hidden window can wait indefinitely) */
static int plat_hidden(void) {
	return __atomic_load_n(&win_shown, __ATOMIC_ACQUIRE) && window && SDL_GetWindowFlags_ && (SDL_GetWindowFlags_(window) & (0x40u | 0x8u));
}
/* the refresh rate of the display the window is on (its current mode, whole Hz; 0: not known) */
static int plat_refresh_hz(void) {
	struct { unsigned format; int w, h, refresh_rate; void *driverdata; } m; /* (SDL_DisplayMode) */
	int i;
	if (!window || !SDL_GetWindowDisplayIndex_ || !SDL_GetCurrentDisplayMode_ || (i = SDL_GetWindowDisplayIndex_(window)) < 0) return 0;
	return SDL_GetCurrentDisplayMode_(i, &m) == 0 ? m.refresh_rate : 0;
}
/* the window for a picture of w x h pixels (2026-11-27: a TV at 4K reported "720p"). Window sizes are SDL's points: on a
 * scaled display (Windows 150-300 %, a TV's usual; Wayland / macOS scaling) a point is several pixels, so the size asked is
 * the pixels over the window's own pixels-per-point (its drawable / its size) -- the drawable, and so the swap chain,
 * then has the game's pixels, not a scaled-down window's that the system stretches (Windows without DPI awareness gave a
 * 3840 x 2160 game a 1280 x 720 window at 300 %). Never larger than the usable area of its display (then smaller, the
 * shape kept, and centred there): a picture larger than the screen fits in it -- F11 / Start Fullscreen show all of it */
static void win_fit(int w, int h) {
	int ww = 0, wh = 0, dw = 0, dh = 0, i = -1;
	double ppp = 1.0;
	struct { int x, y, w, h; } ub;
	if (!window) return;
	if (SDL_GetWindowSize_) SDL_GetWindowSize_(window, &ww, &wh);
	SDL_Vulkan_GetDrawableSize_(window, &dw, &dh);
	if (ww > 0 && dw > 0) ppp = (double)dw / ww;
	if (ppp < 0.25 || ppp > 8.0) ppp = 1.0;
	w = (int)(w / ppp + 0.5); h = (int)(h / ppp + 0.5);
	if (SDL_GetWindowDisplayIndex_ && SDL_GetDisplayUsableBounds_ && (i = SDL_GetWindowDisplayIndex_(window)) >= 0 &&
	    SDL_GetDisplayUsableBounds_(i, &ub) == 0 && ub.w > 320 && ub.h > 240) {
		int mw = ub.w, mh = ub.h - 48; /* (the title bar, above the usable area's top otherwise) */
		if (w > mw || h > mh) {
			double s = (double)mw / w < (double)mh / h ? (double)mw / w : (double)mh / h;
			w = (int)(w * s); h = (int)(h * s);
		} else i = -1; /* (fits: left where it is) */
	} else i = -1;
	SDL_SetWindowSize_(window, w, h);
	if (i >= 0 && !sdl_fs && SDL_SetWindowPosition_) SDL_SetWindowPosition_(window, (int)(0x2FFF0000u | (unsigned)i), (int)(0x2FFF0000u | (unsigned)i));
	{
		static int said;
		if (said++ < 4) { SDL_Vulkan_GetDrawableSize_(window, &dw, &dh); xrc_log("xrc: vulkan: window %dx%d points (%.2f pixels a point) for %dx%d pixels: drawable %dx%d%s\n", w, h, ppp, (int)dev.pp[0], (int)dev.pp[1], dw, dh, i >= 0 ? " (fitted to the display)" : ""); }
	}
}
static void *plat_device_window(void) { return window; } /* (our own window, for every device) */
static void plat_resize(int w, int h) {
	int sc = xrc_getenv("XRC_VK_SCALE") ? atoi(xrc_getenv("XRC_VK_SCALE")) : 1;
	if (auto_res) return; /* (Auto resolution: the game's size is the window's, as it was made -- maximized or full screen, left so) */
	if (sc < 1) sc = 1;
	up_out_size(&w, &h);
	{ int ww, wh; if (win_size_want(&ww, &wh)) { win_fit(ww, wh); return; } } /* (the in-game menu's Window Size, kept in the .cfg) */
	win_fit(w * sc, h * sc);
}
#endif
/* the game cannot draw at all: on macOS, where it was started from the Finder and has no terminal, a message saying why
 * and the end (it would run on unseen, sound and all); elsewhere it runs on (headless tests rely on that) */
static void plat_unusable(const char *why) {
#if defined(XRC_IOS)
	char t[1024];
	snprintf(t, sizeof t, "%s\n\nThe app's .log (in its folder: Files app > On My iPhone / iPad) has the details.", why);
	xrc_ios_alert("The game cannot draw", t);
	xrc_exit_now(1);
#elif defined(__APPLE__) || defined(XRC_COCOA_EMU)
	char t[1024];
	snprintf(t, sizeof t, "%s\n\nWhiteRecomp.log beside the game (in the launcher's game folder) has the details.", why);
	xrc_mac_alert("FINAL FANTASY XIII cannot draw", t);
	xrc_exit_now(1);
#elif defined(_WIN32)
	/* (Windows: the reason in the log and a message, then the end -- before, a player build ran on with no window and
	 * said nothing: 2026-12-16, WhiteRecomp #71, Windows on ARM. A headless test, XRC_VK_HEADLESS, runs on) */
	char t[1024];
	xrc_log("xrc: the game cannot draw: %s\n", why);
	if (xrc_getenv("XRC_VK_HEADLESS")) return;
	xrc_log_flush();
	snprintf(t, sizeof t, "%s\n\nThe game needs a GPU with Vulkan and its driver: updating the graphics driver may help "
	         "(Windows on ARM: the latest Snapdragon / Adreno driver from the PC's maker or Qualcomm). The game's .log beside it has the details.", why);
	MessageBoxA(0, t, "The game cannot draw", 0x10 | 0x40000 /* MB_ICONERROR | MB_TOPMOST */);
	xrc_exit_now(3);
#else
	(void)why;
#endif
}

/* ============================================================================================ the device */
static VkInstance inst;
static VkDevice vd;
/* Push descriptors emulated (no VK_KHR_push_descriptor: Android emulators, older mobile GPUs): each push allocates a
 * set from pools of the command buffer's own, writes it and binds it. A command buffer's pools are reset when it is
 * begun again -- which Vulkan allows only once the GPU is done with it, and with its sets. (Every recording goes
 * through vkr_vkBeginCommandBuffer / vkr_vkCmdPushDescriptorSetKHR: those pointers are these instead.)
 * The resets are not made there but by a thread of their own (pd_thread), the pools then free for any command buffer:
 * an emulator's driver (BlueStacks' gfxstream) makes vkResetDescriptorPool a round trip to the host, about a
 * millisecond the game's thread would wait at every command buffer. XRC_VK_PD_SYNC=1: reset at the begin, as before. */
#define PD_SETS 512u /* (a pool's sets) */
typedef struct { VkCommandBuffer cb; VkDescriptorPool *pool; u32 npool, cur; } PdCb;
static PdCb pd_cb[64];
static u32 pd_ncb;
static pthread_mutex_t pd_m = PTHREAD_MUTEX_INITIALIZER;
static VkDescriptorSetLayout dsl;
static PFN_vkBeginCommandBuffer pd_real_begin;
static PFN_vkCreateDescriptorPool pd_CreatePool;
static PFN_vkResetDescriptorPool pd_ResetPool;
static PFN_vkAllocateDescriptorSets pd_Alloc;
static PFN_vkUpdateDescriptorSets pd_Update;
static PFN_vkCmdBindDescriptorSets pd_Bind;
/* the pools to reset (pd_thread) and the reset ones (free for any command buffer), under pd_m */
static VkDescriptorPool *pd_dirty, *pd_free;
static u32 pd_ndirty, pd_nfree, pd_cap_dirty, pd_cap_free;
static pthread_cond_t pd_cv = PTHREAD_COND_INITIALIZER;
static int pd_async;
static void pd_put(VkDescriptorPool **a, u32 *n, u32 *cap, VkDescriptorPool p) {
	if (*n == *cap) { *cap = *cap ? *cap * 2 : 16; *a = (VkDescriptorPool *)realloc(*a, *cap * sizeof **a); }
	(*a)[(*n)++] = p;
}
static void *pd_thread(void *arg) {
	(void)arg;
#ifdef __ANDROID__
	xrc_android_bg_thread("descriptor-pool resets");
#endif
	pthread_mutex_lock(&pd_m);
	for (;;) {
		while (!pd_ndirty) pthread_cond_wait(&pd_cv, &pd_m);
		{
			VkDescriptorPool p = pd_dirty[--pd_ndirty];
			pthread_mutex_unlock(&pd_m);
			pd_ResetPool(vd, p, 0);
			pthread_mutex_lock(&pd_m);
			pd_put(&pd_free, &pd_nfree, &pd_cap_free, p);
		}
	}
	return 0;
}
static PdCb *pd_of(VkCommandBuffer c) {
	u32 k;
	for (k = 0; k < pd_ncb; k++) if (pd_cb[k].cb == c) return &pd_cb[k];
	if (pd_ncb == sizeof pd_cb / sizeof *pd_cb) { fprintf(stderr, "xrc: vulkan: too many command buffers for the descriptor pools\n"); exit(3); }
	pd_cb[pd_ncb].cb = c;
	return &pd_cb[pd_ncb++];
}
static VKAPI_ATTR VkResult VKAPI_CALL pd_emu_begin(VkCommandBuffer c, const VkCommandBufferBeginInfo *bi) {
	PdCb *d;
	u32 k;
	pthread_mutex_lock(&pd_m);
	d = pd_of(c);
	if (pd_async) { /* (the used ones to pd_thread; the unused stay) */
		u32 used = d->cur < d->npool ? d->cur + 1 : d->npool, j = 0;
		for (k = 0; k < used; k++) pd_put(&pd_dirty, &pd_ndirty, &pd_cap_dirty, d->pool[k]);
		for (k = used; k < d->npool; k++) d->pool[j++] = d->pool[k];
		d->npool = j;
		if (used) pthread_cond_signal(&pd_cv);
	} else
		for (k = 0; k < d->npool && k <= d->cur; k++) pd_ResetPool(vd, d->pool[k], 0);
	d->cur = 0;
	pthread_mutex_unlock(&pd_m);
	return pd_real_begin(c, bi);
}
static VKAPI_ATTR void VKAPI_CALL pd_emu_push(VkCommandBuffer c, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t set, uint32_t n, const VkWriteDescriptorSet *w) {
	VkWriteDescriptorSet ww[32];
	VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
	VkDescriptorSet ds = VK_NULL_HANDLE;
	PdCb *d;
	u32 k;
	pthread_mutex_lock(&pd_m);
	d = pd_of(c);
	ai.descriptorSetCount = 1; ai.pSetLayouts = &dsl;
	for (;;) {
		if (d->cur == d->npool && pd_nfree) { /* (a reset one, pd_thread's) */
			d->pool = (VkDescriptorPool *)realloc(d->pool, (d->npool + 1) * sizeof *d->pool);
			d->pool[d->npool++] = pd_free[--pd_nfree];
		}
		if (d->cur == d->npool) { /* (another pool: this command buffer's grow as its draws need) */
			VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2 * PD_SETS}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 20 * PD_SETS}};
			VkDescriptorPoolCreateInfo pi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
			pi.maxSets = PD_SETS; pi.poolSizeCount = 2; pi.pPoolSizes = ps;
			d->pool = (VkDescriptorPool *)realloc(d->pool, (d->npool + 1) * sizeof *d->pool);
			VKC(pd_CreatePool(vd, &pi, 0, &d->pool[d->npool]));
			d->npool++;
		}
		ai.descriptorPool = d->pool[d->cur];
		if (pd_Alloc(vd, &ai, &ds) == VK_SUCCESS) break;
		d->cur++; /* (full: the next one) */
	}
	pthread_mutex_unlock(&pd_m);
	if (n > 32) n = 32;
	for (k = 0; k < n; k++) { ww[k] = w[k]; ww[k].dstSet = ds; }
	pd_Update(vd, n, ww, 0, 0);
	pd_Bind(c, bp, l, set, 1, &ds, 0, 0);
}
static VkPhysicalDevice phys;
static VkQueue queue;
static pthread_mutex_t q_mu = PTHREAD_MUTEX_INITIALIZER; /* (the queue is used by one thread at a time: the frame generation's start submits from a thread of its own -- vk_lsfg.h) */
static u32 qfam;
static VkPhysicalDeviceProperties props;
static VkPhysicalDeviceMemoryProperties memprops;
static VkSurfaceKHR surface;
static VkSwapchainKHR swapchain;
#if defined(__ANDROID__)
static int android_refresh_hz(void) {
	VkRefreshCycleDurationGOOGLE rc;
	if (!gdt_refresh || !swapchain || gdt_refresh(vd, swapchain, &rc) != VK_SUCCESS || rc.refreshDuration < 1000000ull) return 0;
	return (int)(1e9 / (double)rc.refreshDuration + 0.5);
}
#endif
static int swap_ok;
static int swap_plat_w, swap_plat_h; /* the window size the swap chain was made for (make_swapchain) */
/* a present's result that asks for the swap chain to be made again: out of date, or suboptimal -- not on Android, where
 * a landscape window on a portrait panel (every phone) is suboptimal at every present unless the swap chain is made
 * pre-rotated (preTransform = the surface's currentTransform); made with IDENTITY, the compositor rotates it. Taken as
 * "make it again" there, the swap chain was remade (vkDeviceWaitIdle, vkCreateSwapchainKHR: half the main thread's time,
 * holding the GIL -- the XAudio2 engine thread starved, the sound cut out) after every frame (2026-11-28, S24 FE). A real
 * change of the window's size is seen at each Present anyway (swap_plat_w / swap_plat_h). */
#ifdef __ANDROID__
#define SWAP_REMAKE(r) ((r) == VK_ERROR_OUT_OF_DATE_KHR)
#else
#define SWAP_REMAKE(r) ((r) == VK_ERROR_OUT_OF_DATE_KHR || (r) == VK_SUBOPTIMAL_KHR)
#endif
static VkFormat swap_fmt;
static VkColorSpaceKHR swap_cs = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR; /* (XRC_HDR: HDR10 / scRGB -- vk_hdr.h) */
static VkExtent2D swap_ext;
#define NSWAP 16 /* (images at most: 3 asked for; a driver may make more) */
static VkImage swap_img[NSWAP];
static VkSemaphore swap_done[NSWAP];
static int surf_lost; /* (VK_ERROR_SURFACE_LOST_KHR from an acquire / present, on any thread: be_present makes the surface anew) */
/* a swap chain image (index *img) to draw the frame into: vkAcquireNextImageKHR's result. Android: waited for in slices,
 * given up when the window is going (VK_TIMEOUT: no image) -- a hidden window's compositor may not give one back */
static VkResult swap_acquire(VkSwapchainKHR sc, VkSemaphore sem, u32 *img) {
#ifdef __ANDROID__
	VkResult r;
	do r = vkAcquireNextImageKHR(vd, sc, 250000000ull, sem, VK_NULL_HANDLE, img);
	while (r == VK_TIMEOUT && !__atomic_load_n(&wl_lost, __ATOMIC_ACQUIRE));
	return r;
#else
	return vkAcquireNextImageKHR(vd, sc, ~0ull, sem, VK_NULL_HANDLE, img);
#endif
}
/* a present's error (any thread): the device lost -- the end; the surface lost -- made anew at the next Present; anything
 * else -- the swap chain made anew there */
static void present_error(VkResult r) {
	static int said;
	if (r >= 0) return;
	if (r == VK_ERROR_DEVICE_LOST) dev_lost("vkQueuePresentKHR");
	if (r == VK_ERROR_SURFACE_LOST_KHR) { __atomic_store_n(&surf_lost, 1, __ATOMIC_RELEASE); return; }
	if (__atomic_fetch_add(&said, 1, __ATOMIC_RELAXED) < 8) xrc_log("xrc: vulkan: vkQueuePresentKHR: %d: the swap chain made anew\n", (int)r);
	__atomic_store_n(&swap_ok, 0, __ATOMIC_RELEASE);
}
#define VK_COMMA_ ,
static void sp_wait(void);
#include "vk_cs.h"
#include "vk_rpemu.h" /* (no dynamic rendering, or XRC_VK_RENDERPASS=1: render passes in its place) */
static u32 nswap;
static int old_api; /* (a Vulkan 1.1 / 1.2 device: VK_KHR_dynamic_rendering) */
static int inst_11, inst_p2; /* (the instance: Vulkan 1.1 or later; 1.0 with VK_KHR_get_physical_device_properties2) */
/* vkGetPhysicalDeviceFeatures2, or (a 1.0 instance without the extension) the core features alone, its chain left zero */
static u32 ai_version; /* (the instance's apiVersion) */
static int feat2_chain_ok(void) { return vkGetPhysicalDeviceFeatures2 != 0; } /* (feature structs can be chained: queried and enabled) */
static void feat2(VkPhysicalDevice p, VkPhysicalDeviceFeatures2 *f) {
	if (vkGetPhysicalDeviceFeatures2) vkGetPhysicalDeviceFeatures2(p, f);
	else vkGetPhysicalDeviceFeatures(p, &f->features);
}
static int no_push; /* (no VK_KHR_push_descriptor: pd_emu_*) */
/* XRC_VK_ANISO=N (2..16; the launcher's Anisotropic Filtering: On writes 16): anisotropic filtering on every filtered
 * mipmapped texture, not only where the game asks for it (sampler_for); 0 / unset: the game's own sampler states */
static int force_aniso;
static int aniso_env(void) { const char *e = xrc_getenv("XRC_VK_ANISO"); int a = e ? atoi(e) : 0; return a < 2 ? 0 : a > 16 ? 16 : a; } /* (XRC_VK_ANISO: 0, 2..16) */
static int have_aniso, have_bc, have_astc, have_independent_blend, have_fill_nonsolid, have_occ_precise;
static int have_pstats __attribute__((unused)); /* (XRC_VK_DRAWTIME) */
static VkFormat fmt_d24s8, fmt_d24x8;
static VkPipelineLayout playout;
static VkDescriptorSetLayout dsl_u; /* (set 1: the constants) */
static VkPipelineCache pcache;
static double pc_new_ms;     /* when the last new pipeline was made (0: none since the last save) */
static volatile int pc_saving;
static VkCommandPool cpool;

/* ---------------------------------------------------------------------------------------- memory */
#define BLOCK (64u << 20)
typedef struct { VkDeviceSize off, size; } Seg;
typedef struct { VkDeviceMemory mem; VkDeviceSize size; u32 type; int linear; void *map; Seg *free; u32 nfree, capfree; } Block;
typedef struct { int block; VkDeviceSize off, size; } Alloc;
static Block *blocks;
static int nblocks;

static u32 mem_type(u32 bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags avoid) {
	u32 k;
	for (k = 0; k < memprops.memoryTypeCount; k++)
		if ((bits & (1u << k)) && (memprops.memoryTypes[k].propertyFlags & want) == want && !(memprops.memoryTypes[k].propertyFlags & avoid)) return k;
	for (k = 0; k < memprops.memoryTypeCount; k++)
		if ((bits & (1u << k)) && (memprops.memoryTypes[k].propertyFlags & want) == want) return k;
	return 0xffffffffu;
}
static void seg_insert(Block *b, VkDeviceSize off, VkDeviceSize size) {
	u32 k, i;
	for (i = 0; i < b->nfree && b->free[i].off < off; i++) {}
	if (b->nfree == b->capfree) { b->capfree = b->capfree ? b->capfree * 2 : 16; b->free = (Seg *)realloc(b->free, b->capfree * sizeof(Seg)); }
	for (k = b->nfree; k > i; k--) b->free[k] = b->free[k - 1];
	b->free[i].off = off; b->free[i].size = size;
	b->nfree++;
	/* merge with the neighbours */
	if (i + 1 < b->nfree && b->free[i].off + b->free[i].size == b->free[i + 1].off) {
		b->free[i].size += b->free[i + 1].size;
		for (k = i + 1; k + 1 < b->nfree; k++) b->free[k] = b->free[k + 1];
		b->nfree--;
	}
	if (i > 0 && b->free[i - 1].off + b->free[i - 1].size == b->free[i].off) {
		b->free[i - 1].size += b->free[i].size;
		for (k = i; k + 1 < b->nfree; k++) b->free[k] = b->free[k + 1];
		b->nfree--;
	}
}
/* the spare blocks: per memory type and linear-ness, one BLOCK allocated (and mapped) ahead by a thread.
 * state 0 none, 1 being allocated, 2 ready (mem / map valid) */
typedef struct { VkDeviceMemory mem; void *map; volatile int state; u32 type; } Spare;
static Spare spares[VK_MAX_MEMORY_TYPES][2];
static unsigned n_spare_used, n_block_sync;
static void *spare_alloc(void *arg) {
#if !defined(_WIN32) && !defined(XRC_NO_TOOLS)
	xrc_thread_name("vk-spare");
#endif
#ifdef __ANDROID__
	xrc_android_bg_thread("memory ahead");
#endif
	Spare *sp = (Spare *)arg;
	VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
	ai.allocationSize = BLOCK;
	ai.memoryTypeIndex = sp->type;
	sp->map = 0;
	if (vkAllocateMemory(vd, &ai, 0, &sp->mem) != VK_SUCCESS) { sp->mem = VK_NULL_HANDLE; __atomic_store_n(&sp->state, 0, __ATOMIC_RELEASE); return 0; }
	if ((memprops.memoryTypes[sp->type].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
	    && vkMapMemory(vd, sp->mem, 0, BLOCK, 0, &sp->map) != VK_SUCCESS) {
		vkFreeMemory(vd, sp->mem, 0); sp->mem = VK_NULL_HANDLE;
		__atomic_store_n(&sp->state, 0, __ATOMIC_RELEASE); return 0;
	}
	__atomic_store_n(&sp->state, 2, __ATOMIC_RELEASE);
	return 0;
}
static void spare_start(u32 type, int linear) {
	Spare *sp = &spares[type][linear != 0];
	pthread_t t;
	if (__atomic_load_n(&sp->state, __ATOMIC_ACQUIRE) != 0) return;
	sp->type = type;
	sp->state = 1;
	if (xrc_thread_big(&t, spare_alloc, sp) != 0) { sp->state = 0; return; }
	pthread_detach(t);
}
static Alloc mem_alloc(VkMemoryRequirements rq, VkMemoryPropertyFlags want, int linear) {
	Alloc a = {-1, 0, 0};
	u32 type = mem_type(rq.memoryTypeBits, want, want & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT ? 0 : VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
	int k;
	u32 i;
	if (type == 0xffffffffu) die("finding a memory type", VK_ERROR_OUT_OF_DEVICE_MEMORY);
	for (k = 0; k <= nblocks; k++) {
		Block *b;
		if (k == nblocks) { /* a new block */
			VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
			blocks = (Block *)realloc(blocks, (size_t)(nblocks + 1) * sizeof(Block));
			b = &blocks[nblocks];
			memset(b, 0, sizeof *b);
			b->size = rq.size > BLOCK ? (rq.size + 0xffff) & ~(VkDeviceSize)0xffff : BLOCK;
			b->type = type;
			b->linear = linear;
			ai.allocationSize = b->size;
			ai.memoryTypeIndex = type;
			if (b->size == BLOCK && __atomic_load_n(&spares[type][linear != 0].state, __ATOMIC_ACQUIRE) == 2) { /* the spare, made ahead */
				Spare *sp = &spares[type][linear != 0];
				b->mem = sp->mem; b->map = sp->map;
				sp->mem = VK_NULL_HANDLE; sp->map = 0;
				__atomic_store_n(&sp->state, 0, __ATOMIC_RELEASE);
				n_spare_used++;
			} else {
				double ta = now_ms();
				VkResult ar = vkAllocateMemory(vd, &ai, 0, &b->mem);
				if (ar == VK_ERROR_OUT_OF_DEVICE_MEMORY && !(want & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) { /* (the GPU's own memory full -- a large resolution: the system's, slower, before giving up) */
					u32 t;
					for (t = 0; t < memprops.memoryTypeCount && ar < 0; t++) {
						if (!(rq.memoryTypeBits >> t & 1) || (memprops.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) continue;
						ai.memoryTypeIndex = t;
						ar = vkAllocateMemory(vd, &ai, 0, &b->mem);
						if (ar >= 0) { static int said; if (!said++) xrc_log("xrc: vulkan: the GPU's own memory is full: %llu MB from the system's (slower; a lower resolution helps)\n", (unsigned long long)(b->size >> 20)); }
					}
				}
				VKC(ar);
				if (memprops.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) VKC(vkMapMemory(vd, b->mem, 0, b->size, 0, &b->map));
				n_block_sync++;
				HC(alloc, now_ms() - ta); HC(nalloc, 1); (void)ta;
			}
			seg_insert(b, 0, b->size);
			nblocks++;
			LOG("xrc: vulkan: memory block %d (type %u%s, %llu MB; %u from spares, %u allocated in the frame)\n", nblocks - 1, type,
			    linear ? " linear" : "", (unsigned long long)(b->size >> 20), n_spare_used, n_block_sync);
			spare_start(type, linear); /* the next one, ahead */
		}
		b = &blocks[k];
		if (b->type != type || b->linear != linear) continue;
		for (i = 0; i < b->nfree; i++) {
			VkDeviceSize al = rq.alignment ? rq.alignment : 1, off = (b->free[i].off + al - 1) / al * al;
			if (off + rq.size <= b->free[i].off + b->free[i].size) {
				Seg s = b->free[i];
				u32 j;
				for (j = i; j + 1 < b->nfree; j++) b->free[j] = b->free[j + 1];
				b->nfree--;
				if (off > s.off) seg_insert(b, s.off, off - s.off);
				if (off + rq.size < s.off + s.size) seg_insert(b, off + rq.size, s.off + s.size - off - rq.size);
				a.block = k; a.off = off; a.size = rq.size;
				return a;
			}
		}
	}
	return a;
}
static void mem_free(Alloc a) { if (a.block >= 0) seg_insert(&blocks[a.block], a.off, a.size); }
/* the blocks nothing is in any more given back (their places in blocks[] stay, never matched again): after a live
 * resolution change, whose old render targets were blocks of their own. (Freed segments are the GPU's no longer: mem_free
 * is called once their frame is done) */
static void mem_trim(void) {
	int k;
	unsigned long long got = 0;
	for (k = 0; k < nblocks; k++) {
		Block *b = &blocks[k];
		if (b->mem == VK_NULL_HANDLE || b->size <= BLOCK || b->nfree != 1 || b->free[0].off != 0 || b->free[0].size != b->size) continue;
		vkFreeMemory(vd, b->mem, 0); /* (unmaps it) */
		got += b->size;
		b->mem = VK_NULL_HANDLE; b->map = 0; b->type = 0xffffffffu; b->nfree = 0; b->size = 0;
	}
	if (got) LOG("xrc: vulkan: %llu MB of empty memory blocks given back\n", got >> 20);
}

/* ---------------------------------------------------------------------------------------- frames */
#define NFRAMES 3 /* frames in flight: the GPU may be up to 2 frames behind before the CPU waits (begin_frame) */
#ifndef XRC_NO_TOOLS
typedef char hitch_slots_ok[sizeof hitch / sizeof hitch[0] == NFRAMES ? 1 : -1];
#endif
#define RING (64u << 20)
typedef struct Res Res;
typedef struct {
	VkCommandBuffer cb;
	VkFence fence;
	VkSemaphore acquired;
	VkBuffer ring;
	Alloc ring_mem;
	unsigned char *ring_map;
	VkDescriptorSet uset;      /* (the shaders' constants, set 1: this ring, at the draw's dynamic offsets -- bind_consts) */
	VkDeviceSize ring_used;
	Res **dead; u32 ndead, capdead;      /* released while this frame may use them */
	VkBuffer *dead_buf; Alloc *dead_buf_mem; u32 ndeadb, capdeadb;
	int submitted;
	unsigned long long serial; /* (the render thread: the stream serial of its last submit) */
	int ts_written; /* (tools builds: the GPU timestamps of this frame's command buffer) */
	int ends_frame; /* (tools builds: its submit was a Present's -- the last command buffer of a shown frame; a frame
	                 * flushed midway (flush_wait) is several, its GPU time their sum) */
} Frame;
static Frame frames[NFRAMES];
static int fi;            /* the frame being recorded */
#define F (&frames[fi])
static VkCommandBuffer cb;
static unsigned long long frame_no;
static unsigned long long z3d_frame; /* (the frame, +1, of the last depth-tested draw: a frame with a 3D image -- vk_hdr.h) */
static unsigned z3d_draws;          /* (this frame's depth-tested draws) */

/* ---------------------------------------------------------------------------------------- resources */
struct Res {
	int is_buf;
	/* buffers */
	VkBuffer buf;
	u32 size, dlo, dhi;        /* the dirty range (dhi > dlo: to upload) */
	unsigned long long lock_frame; u32 lock_frames; int hot; /* locked in many frames: streamed like a dynamic buffer */
	/* images */
	VkImage img;
	VkImageView view;          /* the sampled view (D3D's channel mapping) */
	VkImageView *att;          /* per face * level: attachment views (identity), made when first needed */
	VkFormat fmt;
	VkComponentMapping sw;
	u32 d3dfmt, w, h, d, levels, layers, bpp_block;
	int depth, stencil, cube, vol, blend_ok, kind;
	u32 dirty[6];              /* per face: levels to upload */
	Alloc mem;
	u32 samples;               /* 1, or a multisampled render target / depth surface (D3D's MultiSample: -MSAA=N) */
	struct Res *resolved;      /* (multisampled) its one-sample twin, resolved into for copies and read-backs */
	VkImageLayout lay;         /* the layout it is in (all its subresources) */
	u8 pw, pr, tch;            /* written / read since the last sync; in tch[] */
	u8 can_att;                /* made with the color attachment usage */
	u8 narrow;                 /* R32F made R16F (see dist16) */
	u32 cp_ts;                 /* (a buffer: tsync at the last copy into it) */
	u8 unpack;                 /* a DXT / ATI2 texture on a GPU without BC: 1 RGBA8, decoded at upload (dxt_decode); 2 ASTC 4x4, repacked at upload (tex_astc.h);
	                            * 3 B8G8R8A8, converted at upload and read-back (cv_get / cv_put: see cv_wanted) */
	u8 lin_ok;                 /* its format can be sampled with linear filtering (else the samplers are made nearest) */
	VkImageView *semv;         /* per face * level: one-level views through sw (sem_view), made when first needed */
	unsigned long long zread;  /* (depth) the frame its contents were last read (+1; 0: never): sampled, copied, locked, or a
	                            * rendering loading them -- see zout_drop, and zstore_skip */
	u8 ztest;                  /* (tools: XRC_VK_TILER_TEST) */
	u16 znr;                   /* (depth) renderings of it, all stored, before the first may go unstored (ZNEW) */
	u8 zlost;                  /* (depth) its last rendering did not store it (zstore_skip): its contents are undefined */
	u8 sused;                  /* (depth) its stencil part was cleared or used once: until then it holds nothing (begin_render) */
	u8 cp_dead, cp_never;      /* (cp_dead: a copy's destination not read before its next one: how often in a row; read after all) */
	u8 fz_watch, fz_stale;     /* (passes merged) a merge's: its next use watched / its contents not the game's (shape + 1) */
	unsigned long long wframe; /* the frame (+1) it was last drawn, cleared or copied into (0: never) -- tex_check */
	/* (vk_il.h, XRC_INTERLACE) a scene target's interlaced fields (by the frame's parity) and the frame (+1) each was drawn;
	 * il_st 0: this image is current, 1: field il_cur is newer (this image stale), 2: both; il_seen: the frame (+1) of its
	 * last depth-tested draw (a 3D target) */
	struct Res *il_fd[2];
	unsigned long long il_tf[2], il_seen, il_post; /* (il_post: vk_il.h the field chain) */
	u8 il_st, il_cur;
	struct Res *up;            /* (XRC_INTERNAL_RES: the back buffer, the HUD's surface) its output-size stand-in -- see up_on */
	struct Res *upof;          /* (a stand-in) the game's surface it stands in for */
	struct Res *zup;           /* (depth) its output-size twin, for a rendering into a stand-in (up_depth) */
	unsigned long long zup_frame; /* (depth) the frame (+1) its twin was last filled */
};
static float up_kx = 1, up_ky = 1; /* (the rendering in progress: its color target's scale -- a stand-in's; 1 without) */
static Res *up_depth(Res *dr, const Res *c);
/* the debug keys and the frame capture (tools builds, XRC_VK_DEBUG_KEYS=1: see dbg_present). DBG_OFF(b): shortcut b
 * switched off with its key; CAP(...): done in a captured frame */
enum { DBG_SHADOWS, DBG_LOADSKIP, DBG_CLEARS, DBG_COPIES, DBG_MERGE, DBG_ZOUT, DBG_ZSTORE, DBG_HALFFX, DBG_N };
#ifndef XRC_NO_TOOLS
static unsigned dbg_off;
static int cap_on;
static u32 cap_lskip;
static void cap_pass_begin(void);
static void cap_pass_end(void);
static void cap_deferred(void);
static void cap_note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void tex_check(void);
#define DBG_OFF(b) ((dbg_off >> (b)) & 1u)
#define CAP(...) do { if (cap_on) { __VA_ARGS__; } } while (0)
#else
#define DBG_OFF(b) 0u
#define CAP(...) ((void)0)
#endif
static double n_zskip, n_zlost, n_lskip, n_cdrop, n_fused, n_fmiss; /* (XRC_VK_LOG: depth stores skipped, reads of a depth not stored; color loads skipped) */
#ifndef XRC_NO_TOOLS
/* XRC_VK_TILER_TEST=1 (tools): what a tiled GPU may show, on any GPU -- a color load skipped clears to magenta instead, a
 * depth buffer loaded that was not stored to 0 (near) */
static int tiler_test(void) { static int on = -1; if (on < 0) { const char *e = xrc_tool_env("XRC_VK_TILER_TEST"); on = e && atoi(e); } return on; }
#endif
static void zread_mark(struct Res *r) {
	if (r->zlost) { /* (contents not kept, and wanted after all: this frame shows garbage depth once; stored from now on) */
		r->zlost = 0;
		n_zlost++;
#ifndef XRC_NO_TOOLS
		if (vlog) fprintf(stderr, "xrc: vulkan: frame %llu: a depth buffer not stored is read: %p %ux%u x%u, fmt %d, made in frame %llu, first drawn %llu, last read %lld\n", (unsigned long long)frame_no, (void *)r, r->w, r->h, r->samples, (int)r->fmt, 0ull, r->wframe, (long long)r->zread - 1);
		r->ztest = tiler_test();
#endif
	}
	r->zread = frame_no + 1;
}
#define ZREAD(r) zread_mark(r)
/* interlaced rendering (vk_il.h): r_il the rendering under way is one (its attachments the fields; r_cfull / r_dfull
 * the images they stand for), il_par its frame's parity; il_force (be_draw2) the draw's decision + 1 */
static int r_il, il_par, il_force;
static u32 il_fsmask; static float il_fsofs; static struct Res *il_fsres[16]; /* (vk_il.h field sampling: the draw's) */
static void il_fs_begin(int ok);
static int il_fs_try(struct Res *r, u32 k);
static const char *il_why; /* (tools, XRC_IL_TRACE: what made a whole image) */
static struct Res *r_cfull[4], *r_dfull;
static void il_read(struct Res *r);
static void il_written(struct Res *r, int whole);
static void il_plain(void);
static int il_pick(void);
static int il_begin(void);
static void il_go(void);
static int il_now(void);
static int il_enabled(void);
static void il_mark(void);
static int il_on = -1;

static void image_barrier(VkImage img, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to) {
	VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
	b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
	b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
	b.oldLayout = from; b.newLayout = to;
	b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.image = img;
	b.subresourceRange.aspectMask = aspect;
	b.subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS;
	b.subresourceRange.layerCount = VK_REMAINING_ARRAY_LAYERS;
	vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, 0, 0, 0, 1, &b);
}
/* The swap chain image's writes are all transfers (the black clear, present_copy's copy / blit, ft_box's text), so the
 * acquire's semaphore is waited for at the transfer stage -- the frame's draws in the same submit need not wait for the
 * display -- and its layout changes are on that stage. XRC_VK_SWAP_WAIT_XFER=0: all commands, as before. */
static int swap_xfer(void) { static int on = -1; if (on < 0) on = !(xrc_getenv("XRC_VK_SWAP_WAIT_XFER") && !atoi(xrc_getenv("XRC_VK_SWAP_WAIT_XFER"))); return on; }
static VkPipelineStageFlags swap_wait_stage(void) { return swap_xfer() ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT; }
/* the black bars just cleared into the swap image, the picture written into it next (a blit, or present_copy's draw):
 * two writes of one image -- the second waits for the first (2026-12-14, Khronos sync validation: WRITE_AFTER_WRITE;
 * a GPU running them together may let the clear's black land over the picture's edge) */
static void bars_cleared(void) {
	VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
	mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	mb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 1, &mb, 0, 0, 0, 0);
}
static void swap_barrier(VkImage img, VkImageLayout from, VkImageLayout to) {
	VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
	int present = to == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
	if (!swap_xfer()) { image_barrier(img, VK_IMAGE_ASPECT_COLOR_BIT, from, to); return; }
	b.srcAccessMask = present ? VK_ACCESS_TRANSFER_WRITE_BIT : 0; /* (acquired: the semaphore wait at TRANSFER chains to this) */
	b.dstAccessMask = present ? 0 : VK_ACCESS_TRANSFER_WRITE_BIT;
	b.oldLayout = from; b.newLayout = to;
	b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.image = img;
	b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	b.subresourceRange.levelCount = 1;
	b.subresourceRange.layerCount = 1;
	vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, present ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, 0, 0, 0, 1, &b);
}
static VkImageAspectFlags img_aspect(const Res *r) {
	return r->depth ? VK_IMAGE_ASPECT_DEPTH_BIT | (r->stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0) : VK_IMAGE_ASPECT_COLOR_BIT;
}
static double n_relayout, n_split, n_bar; /* (XRC_VK_LOG: layout changes, renderings split for one, barriers) */

/* ---- hazards. An image's uses since the last sync: pw / pr (and in tch[]); the stages and writes of every use since
 * (acc_*). A use that depends on an earlier one (a read or write after a write, a write after a read) asks for a sync
 * (sync_need): a memory barrier from those stages to the use's. Layout changes (bq_add) are image barriers, which sync
 * their image. Both wait in the batch until bq_go records them -- as one barrier -- and then the batch's uses are
 * marked (pending: pm[]). Every use: img_use / img_access, then bq_go, then its command (outside a rendering). */
#define TCH_MAX 512
static Res *tch[TCH_MAX];
static u32 ntch;
static VkPipelineStageFlags acc_st;   /* the stages of the uses since the last sync */
static VkAccessFlags acc_wr;          /* their writes */
static int bufs_written, draws_since; /* a buffer copied into / a draw (its vertex reads) since the last sync */
static u32 tsync = 1, draw_ts, copy_ts; /* (2026-12-25, sync validation: a sync before a draw or a rendering does not make later COPIES wait. Counted: the syncs that do; draw_ts, Res.cp_ts: that count at the last draw / copy into the buffer) */
static VkImageMemoryBarrier bq[64];
static u32 nbq;
static VkPipelineStageFlags bq_src, bq_dst, bq_gdst;
static VkAccessFlags bq_gdacc;
static int bq_global, bq_full, full_barriers = -1;
typedef struct { Res *r; int w; VkPipelineStageFlags st; VkAccessFlags acc; } PMark;
static PMark pm[64];
static u32 npm;
static void sync_need(VkPipelineStageFlags dst, VkAccessFlags dacc) { bq_global = 1; bq_gdst |= dst; bq_gdacc |= dacc; }
static void lay_scope(VkImageLayout l, int dst, VkPipelineStageFlags *st, VkAccessFlags *ac) {
	switch (l) {
	case VK_IMAGE_LAYOUT_UNDEFINED: *st = dst ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT; *ac = 0; break;
	case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
		*st = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		*ac = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | (dst ? VK_ACCESS_COLOR_ATTACHMENT_READ_BIT : 0);
		break;
	case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
		*st = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
		*ac = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | (dst ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT : 0);
		break;
	case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
		*st = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
		*ac = dst ? VK_ACCESS_SHADER_READ_BIT : 0;
		break;
	case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL: *st = VK_PIPELINE_STAGE_TRANSFER_BIT; *ac = dst ? VK_ACCESS_TRANSFER_READ_BIT : 0; break;
	case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL: *st = VK_PIPELINE_STAGE_TRANSFER_BIT; *ac = VK_ACCESS_TRANSFER_WRITE_BIT; break;
	default: *st = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT; *ac = VK_ACCESS_MEMORY_WRITE_BIT | (dst ? VK_ACCESS_MEMORY_READ_BIT : 0); break;
	}
}
static void bq_go(void);
/* image r into layout `to` (batched: recorded by bq_go; from UNDEFINED -- a new image -- its contents go) */
static void bq_add(Res *r, VkImageLayout to) {
	VkImageMemoryBarrier *b;
	VkPipelineStageFlags ss, ds;
	VkAccessFlags sa, da;
	if (r->lay == to) return;
	{ /* already changing layout in this batch: one transition, from the first's old layout to this one -- two barriers of
	   * one image in one vkCmdPipelineBarrier are not ordered, and the second's source scope (from its "old" layout: a
	   * shader read's, no writes) did not cover what the first waited for. (2026-12-14, Khronos sync validation in LR: a
	   * 1280x720 target rendered, queued for sampling, then a held-back copy from it before the rendering began: 2->5 and
	   * 5->6 together, WRITE_AFTER_WRITE, then the draw read it -- on AMD GPUs the flickering shadows of issue #9?) */
		u32 q;
		for (q = 0; q < nbq; q++)
			if (bq[q].image == r->img) {
				lay_scope(to, 1, &ds, &da);
				bq[q].newLayout = to;
				bq[q].dstAccessMask |= da;
				bq_dst |= ds;
				r->lay = to;
				r->pw = r->pr = 0;
				return;
			}
	}
	if (nbq == sizeof bq / sizeof bq[0]) bq_go();
	lay_scope(r->lay, 0, &ss, &sa);
	lay_scope(to, 1, &ds, &da);
	if (r->lay == VK_IMAGE_LAYOUT_GENERAL) ss |= VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
	b = &bq[nbq++];
	memset(b, 0, sizeof *b);
	b->sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	b->srcAccessMask = sa; b->dstAccessMask = da;
	b->oldLayout = r->lay; b->newLayout = to;
	b->srcQueueFamilyIndex = b->dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b->image = r->img;
	b->subresourceRange.aspectMask = img_aspect(r);
	b->subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS;
	b->subresourceRange.layerCount = VK_REMAINING_ARRAY_LAYERS;
	bq_src |= ss; bq_dst |= ds;
	r->lay = to;
	r->pw = r->pr = 0; /* (this barrier syncs it) */
	n_relayout++;
}
/* a use of image r (read or write) in stages st, its accesses acc: a sync first when it depends on an earlier one */
static void img_access(Res *r, int w, VkPipelineStageFlags st, VkAccessFlags acc) {
	if (full_barriers < 0) full_barriers = xrc_getenv("XRC_VK_FULL_BARRIERS") && atoi(xrc_getenv("XRC_VK_FULL_BARRIERS"));
	if (r->pw || (w && r->pr) || full_barriers) sync_need(st, acc);
	if (npm == sizeof pm / sizeof pm[0]) bq_go();
	pm[npm].r = r; pm[npm].w = w; pm[npm].st = st; pm[npm].acc = acc;
	npm++;
}
static int cb_rec; /* (cb is recording: begin_frame .. submit_frame) */
static u32 dev_tid; /* (the guest thread that made the first device) */
/* Recording from the game's other threads. The game locks and releases textures on its loader threads too, and a lock
 * runs the copies held back (pend_flush) and a draw held for merging (fz_replay): commands into cb. That is safe while
 * the main thread holds the GIL in the middle of a frame -- but it lets the GIL go while cb is ended: waiting for the GPU
 * in begin_frame (before cb is begun again), for the swap chain and around the present. A loader thread's lock then
 * recorded into an ended or still-executing command buffer (2026-11-23, found with XRC_VK_VALIDATION: 'vkCmdCopyImage:
 * vkBeginCommandBuffer was not called') -- lost when it is reset, or worse, as the driver likes; the more GPU-bound the
 * computer (a Steam Deck), the longer that window. rec_open: cb takes commands from any thread (set once begin_frame has
 * begun it, cleared when a present or a submit starts); rec_gate: another thread waits for it without the GIL. */
static int rec_open;
static unsigned long long rec_waits;
static pthread_mutex_t rec_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t rec_c = PTHREAD_COND_INITIALIZER;
static void rec_set(int open) {
	if (!open) { __atomic_store_n(&rec_open, 0, __ATOMIC_RELEASE); return; }
	pthread_mutex_lock(&rec_m);
	__atomic_store_n(&rec_open, 1, __ATOMIC_RELEASE);
	pthread_cond_broadcast(&rec_c);
	pthread_mutex_unlock(&rec_m);
}
static void rec_gate(void) {
	if (__atomic_load_n(&rec_open, __ATOMIC_ACQUIRE) || xrc_thread_id() == dev_tid) return;
	while (!__atomic_load_n(&rec_open, __ATOMIC_ACQUIRE)) {
		rec_waits++;
#ifndef XRC_NO_TOOLS
		if (rec_waits == 1) fprintf(stderr, "xrc: vulkan: guest thread %x waited for the next frame to record (a texture lock or D3D call off the main thread while the GPU is awaited); said once\n", xrc_thread_id());
#endif
		xrc_gil_release();
		pthread_mutex_lock(&rec_m);
		while (!__atomic_load_n(&rec_open, __ATOMIC_ACQUIRE)) pthread_cond_wait(&rec_c, &rec_m);
		pthread_mutex_unlock(&rec_m);
		xrc_gil_acquire(); /* (the main thread may have closed it again meanwhile: looked at once more) */
	}
}
static void rec_outside(const char *what);
static void bq_go(void) {
	u32 k;
	if (!cb_rec) rec_outside("a barrier");
	if (bq_global || nbq) {
		VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
		VkPipelineStageFlags src = bq_src, dst = bq_dst;
		if (bq_global) {
			if (!bq_full && (bq_gdst & VK_PIPELINE_STAGE_TRANSFER_BIT)) { /* (what an earlier sync before other uses has taken out of acc_*) */
				if (draw_ts == tsync) acc_st |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT;
				if (copy_ts == tsync) { acc_st |= VK_PIPELINE_STAGE_TRANSFER_BIT; acc_wr |= VK_ACCESS_TRANSFER_WRITE_BIT; }
			}
			if (bufs_written && !bq_full) { /* (a buffer was copied into: its reads wait here too, as it counts as synced below -- 2026-12-26, sync validation) */
				bq_gdst |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT;
				bq_gdacc |= VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT;
			}
			mb.srcAccessMask = bq_full ? VK_ACCESS_MEMORY_WRITE_BIT : acc_wr;
			mb.dstAccessMask = bq_full ? VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT : bq_gdacc;
			src |= bq_full ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : acc_st;
			dst |= bq_full ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : bq_gdst;
		}
		if (!src) src = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
		if (!dst) dst = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
		vkCmdPipelineBarrier(cb, src, dst, 0, bq_global ? 1 : 0, &mb, 0, 0, nbq, bq);
		n_bar++;
#ifndef XRC_NO_TOOLS
		if (ppool && pp_rec[fi] && !PP_QUIET) { /* (XRC_VK_PASSES: the frame's barriers, with their layout changes) */
			fprintf(stderr, "xrc: vulkan: (the frame of the renderings below) barrier before rendering %u: src %x dst %x%s", pp_n[fi], (u32)src, (u32)dst, bq_global ? (bq_full ? " full" : " global") : "");
			for (k = 0; k < nbq; k++) fprintf(stderr, " | img %p %d->%d", (void *)bq[k].image, (int)bq[k].oldLayout, (int)bq[k].newLayout);
			fprintf(stderr, "\n");
		}
#endif
		if (bq_global) { /* (everything before is synced) */
			for (k = 0; k < ntch; k++) { tch[k]->pw = tch[k]->pr = 0; tch[k]->tch = 0; }
			ntch = 0;
			acc_st = 0; acc_wr = 0;
			bufs_written = draws_since = 0;
			if (bq_full || (bq_gdst & VK_PIPELINE_STAGE_TRANSFER_BIT)) tsync++;
		}
		nbq = 0; bq_src = bq_dst = bq_gdst = 0; bq_gdacc = 0; bq_global = bq_full = 0;
	}
	for (k = 0; k < npm; k++) { /* the batch's uses, after its barrier */
		Res *r = pm[k].r;
		if (pm[k].w) r->pw = 1; else r->pr = 1;
		if (!r->tch) {
			if (ntch == TCH_MAX) { /* (too many: all synced, by the next barrier -- a full one) */
				bq_global = bq_full = 1;
			} else { tch[ntch++] = r; r->tch = 1; }
		}
		acc_st |= pm[k].st;
		if (pm[k].w) acc_wr |= pm[k].acc;
	}
	npm = 0;
}
/* a full barrier: everything before, everything after */
static void barrier(void) { bq_global = bq_full = 1; bq_go(); }
/* image r into layout `to` now (outside a rendering) */
static void img_use(Res *r, VkImageLayout to) { bq_add(r, to); bq_go(); }
/* r is destroyed: out of the tracking */
static void img_untrack(Res *r) {
	u32 k;
	if (r->tch) for (k = 0; k < ntch; k++) if (tch[k] == r) { tch[k] = tch[--ntch]; break; }
	for (k = 0; k < npm; k++) if (pm[k].r == r) { pm[k] = pm[--npm]; k--; }
}
#define IMG_R_XFER(r) img_access((r), 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT)
/* (into an image already TRANSFER_DST: the copy that left it so may be synced already, but with a later draw's stages, not
 * with this copy's -- said by the Khronos sync validation, 2026-12-24: WRITE_AFTER_WRITE, the finished frame's copies) */
static void img_w_xfer(Res *r) {
	int k, now = 0;
	for (k = 0; k < (int)nbq && !now; k++) now = bq[k].image == r->img; /* (its layout changes in this very batch: that barrier does it) */
	if (r->lay == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL && !r->pw && !now) { acc_st |= VK_PIPELINE_STAGE_TRANSFER_BIT; acc_wr |= VK_ACCESS_TRANSFER_WRITE_BIT; sync_need(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT); }
	img_access(r, 1, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
}
#define IMG_W_XFER(r) img_w_xfer(r)

/* ---------------------------------------------------------------------------------------- rendering state */
static int in_render;
static u32 cur_rt[4], cur_ds;     /* the attachments of the rendering in progress (guest surfaces) */
static VkExtent2D cur_extent;
/* A rendering is begun on the GPU (vkCmdBeginRendering: render_go) only at its first draw or partial clear: a clear of
 * the whole target before that becomes the attachments' load op (CLEAR instead of LOAD: the old contents are not read,
 * and no separate clearing pass), and a rendering with nothing in it is not made at all. */
static VkRenderingAttachmentInfo r_ca[4], r_da, r_sa;
static VkRenderingInfo r_ri;
/* Depth stores skipped (XRC_VK_ZSTORE=0: off): a depth buffer whose contents nothing has read yet -- no rendering loaded
 * it, no draw sampled it, no copy or lock (Res.zread 0) -- is not stored at the end of its renderings (STORE_OP_DONT_CARE).
 * The game clears each of its depth buffers before it draws into them, so nothing is lost; on a tiled GPU (phones) the
 * depth then never leaves the tile. Should something read one after all (Res.zlost: counted in XRC_VK_LOG), that read
 * gets garbage once, and from then on the buffer is stored. So a new buffer is stored for its first ZNEW renderings
 * (2026-12-24): those that are read at all are read from their first frames on -- the field's four, each time it started
 * or the device was reset, showed that garbage frame on tiled GPUs.
 *
 * Color loads skipped (XRC_VK_SKIP_LOAD=0: off): a rendering whose first draw overwrites its targets wholly needs not
 * load them (LOAD_OP_DONT_CARE): the full-screen passes of the post effects (bloom, composites), each a single quad.
 * Whether a draw covers every pixel is measured, not guessed: a candidate (no blending, every channel written, no alpha
 * test or texkill, no depth or stencil test, solid fill, the viewport over the whole target, at most 64 vertices) gets an
 * occlusion query (precise: the samples drawn) the first time its shape is seen; its shape is a hash of everything the
 * pixels it covers follow from (shaders, vertices, indices, declaration, vertex shader constants, viewport, scissor,
 * culling, clip planes, target size). Only a shape measured to cover all of the target's samples skips the load -- and whose
 * vertices, where they can be followed, do not say otherwise (cov_misses, 2026-12-26: a driver that counts the samples of a
 * half-screen triangle twice would have the other half never loaded: White #85's grey triangle, perhaps). */
static int cov_misses(int method, const u32 *a, u32 w, u32 h);
#define ZNEW 240
#define CV_N 4096
#define CV_Q 64
typedef struct { uint64_t sig; u8 st; } CovSig; /* st: 0 to measure, 1 measuring, 2 covers the target, 3 does not */
static CovSig cov[CV_N];
static u32 cov_used;
static VkQueryPool cvpool;
static u32 cv_n[NFRAMES], cv_px[NFRAMES][CV_Q];
static uint64_t cv_sg[NFRAMES][CV_Q];
static int cv_qi = -1;   /* the query of the draw being made (-1: none) */
static int zskip_on = -1;
/* held-back copies sampled from their source (see pend_use): this draw's substitutions */
static struct Res *alias_d[4], *alias_s[4];
static int nalias;
static struct Res *sampled_as(struct Res *r) { int k; for (k = 0; k < nalias; k++) if (alias_d[k] == r) return alias_s[k]; return r; }
/* (a held-back copy settled: a draw that meant to sample its source samples its destination -- now current) */
static void alias_forget(struct Res *d) { int k; for (k = 0; k < nalias; k++) if (alias_d[k] == d) { alias_d[k] = alias_d[--nalias]; alias_s[k] = alias_s[nalias]; k--; } }
static void pend_at_render(void);
static void fz_read(struct Res *r);
static void fz_write(struct Res *r);
static CovSig *cov_find(uint64_t sig, int add) {
	u32 i = (u32)(sig ^ (sig >> 29)) % CV_N, n;
	for (n = 0; n < CV_N; n++, i = (i + 1) % CV_N) {
		if (cov[i].sig == sig) return &cov[i];
		if (!cov[i].sig) {
			if (!add) return 0;
			if (cov_used >= CV_N / 4 * 3) { memset(cov, 0, sizeof cov); cov_used = 0; return cov_find(sig, add); } /* (full: forgotten) */
			cov[i].sig = sig; cov[i].st = 0; cov_used++;
			return &cov[i];
		}
	}
	return 0;
}
static uint64_t fnv(uint64_t h, const void *p, size_t n) {
	const unsigned char *b = (const unsigned char *)p;
	while (n--) h = (h ^ *b++) * 0x100000001b3ull;
	return h;
}
static int r_pending, r_cleared, r_folded;
static void render_go(void);
/* Deferred clears: a rendering that only cleared (its load ops) is not made; its clears wait on their images (pcl) and
 * become the load ops of the next rendering of the whole image -- or are made by themselves (clear_emit) before anything
 * else uses the image: sampling, a copy, a fill, an upload, a read-back, the present. (The game clears targets well
 * before it draws to them: each was a pass of its own, ~0.4 ms at 720p.) XRC_VK_DEFER_CLEARS=0 (tools builds): off. */
typedef struct { Res *r; u32 face, level, w, h; VkImageAspectFlags asp; VkClearValue cv, dv; } PClear;
static PClear pcl[16];
static int npcl, defer_clears = -1;
static Res *r_res[4], *r_dres;   /* the attachments of the rendering being set up (begin_render), as images */
/* (vk_taa.h: TAA's jitter in a scene draw, the scene depth kept) */
static void taa_draw(const Obj *vso, float *fix, float vw, float vh);
static int taa_enabled(void);
static int taa_scene_draw; /* (taa_draw: the draw is a jittered scene draw before the resolve -- vk_velo.h records it) */
static int taa_ov_draw;    /* (taa_draw: a 2D draw into the scene targets after its 3D, before the resolve -- vk_velo.h's overlays) */
static int taa_keeps_depth(const Res *r);
static void ph_frame(void); /* (vk_photo.h: Photo Mode's free camera) */
static unsigned long long ph_hud_frame = ~0ull; /* (the frame whose finished 3D image went into the HUD's surface: the draws after it are the HUD) */
static int ph_active;
static int ph_draw(const Obj *vso, u32 max_const, u32 uses_ib, VkDeviceSize *vs_off);
static u32 r_fl[4][2], r_dfl[2]; /* (their face, level) */
static int pcl_find(Res *r, u32 face, u32 level) {
	int i;
	for (i = 0; i < npcl; i++) if (pcl[i].r == r && pcl[i].face == face && pcl[i].level == level) return i;
	return -1;
}
static void pcl_drop(int i) { pcl[i] = pcl[--npcl]; }
static void clear_emit(int i) { /* (outside a rendering) */
	PClear *c = &pcl[i];
	VkImageSubresourceRange sr;
	if (c->r->il_st) il_why = "cleared", il_written(c->r, !c->face && !c->level && (c->r->depth ? (c->asp & VK_IMAGE_ASPECT_DEPTH_BIT) && (!c->r->stencil || (c->asp & VK_IMAGE_ASPECT_STENCIL_BIT)) : 1)); /* (vk_il.h) */
	c = &pcl[i];
	c->r->wframe = frame_no + 1;
	CAP(cap_note("a deferred clear made: img %p (color %g %g %g %g)", (void *)c->r->img, c->cv.color.float32[0], c->cv.color.float32[1], c->cv.color.float32[2], c->cv.color.float32[3]));
	sr.baseMipLevel = c->level; sr.levelCount = 1; sr.baseArrayLayer = c->face; sr.layerCount = 1;
	if (c->asp & VK_IMAGE_ASPECT_COLOR_BIT) {
		sr.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		bq_add(c->r, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL); IMG_W_XFER(c->r); bq_go();
		vkCmdClearColorImage(cb, c->r->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &c->cv.color, 1, &sr);
	}
	if (c->asp & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) {
		sr.aspectMask = c->asp & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
		bq_add(c->r, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL); IMG_W_XFER(c->r); bq_go();
		vkCmdClearDepthStencilImage(cb, c->r->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &c->dv.depthStencil, 1, &sr);
		c->r->zlost = 0;
	}
	pcl_drop(i);
}
static void end_render(void);
static void barrier(void);
/* half-resolution effects (see fx_begin) */
static int in_fx, fx_zpend, fx_use;
static struct Res *fx_scene, *fx_sdepth;
static void fx_composite(void);
static void fx_zdown(void);
/* the deferred clears of image r (0: all) made now */
static void clears_flush(Res *r) {
	int i, any = 0;
	if (r && in_render && r_pending && r_cleared) {
		/* a rendering under way that has only cleared so far, r among what it clears: ended first -- its clears become
		 * deferred ones, made below. (Before, a Clear and then a copy into the same surface -- the 16:10 letterbox: the
		 * back buffer cleared, the picture copied into its middle -- got the clear deferred by the copy's end_render and
		 * made at the present, over the copy: a black screen.) */
		u32 k;
		int att = r_ri.pDepthAttachment && r_dres == r && (r_da.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR || r_sa.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR);
		for (k = 0; k < r_ri.colorAttachmentCount; k++) if (r_res[k] == r && r_ca[k].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) att = 1;
		if (att) end_render();
	}
	for (i = 0; i < npcl && r && pcl[i].r != r; i++) {}
	if (i == npcl) return; /* (none of r's) */
	if (in_render) end_render();
	for (i = npcl - 1; i >= 0; i--) if (!r || pcl[i].r == r) { clear_emit(i); any = 1; }
	(void)any;
}
static void clears_forget(Res *r) { int i; for (i = npcl - 1; i >= 0; i--) if (pcl[i].r == r) pcl_drop(i); }
static void pcl_add(Res *r, u32 face, u32 level, VkImageAspectFlags asp, const VkClearValue *v) {
	int i = pcl_find(r, face, level);
	if (i < 0) {
		if (npcl == (int)(sizeof pcl / sizeof pcl[0])) { if (in_render) return; clear_emit(0); } /* (full: the oldest made) */
		i = npcl++;
		memset(&pcl[i], 0, sizeof pcl[i]);
		pcl[i].r = r; pcl[i].face = face; pcl[i].level = level;
	}
	pcl[i].asp |= asp;
	pcl[i].w = r_il ? cur_extent.width : r_ri.renderArea.extent.width; pcl[i].h = r_il ? cur_extent.height : r_ri.renderArea.extent.height; /* (vk_il.h: the whole image's) */
	if (asp & VK_IMAGE_ASPECT_COLOR_BIT) pcl[i].cv = *v;
	if (asp & VK_IMAGE_ASPECT_DEPTH_BIT) pcl[i].dv.depthStencil.depth = v->depthStencil.depth;
	if (asp & VK_IMAGE_ASPECT_STENCIL_BIT) pcl[i].dv.depthStencil.stencil = v->depthStencil.stencil;
}
/* every attachment the pending rendering clears is wholly in it */
static int pcl_whole(void) {
	u32 k, w = r_ri.renderArea.extent.width, h = r_ri.renderArea.extent.height;
	for (k = 0; k < r_ri.colorAttachmentCount; k++)
		if (r_ca[k].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR && (dim(r_res[k]->w, r_fl[k][1]) != w || dim(r_res[k]->h, r_fl[k][1]) != h)) return 0;
	if (r_ri.pDepthAttachment && (r_da.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR || r_sa.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) &&
	    (dim(r_dres->w, r_dfl[1]) != w || dim(r_dres->h, r_dfl[1]) != h)) return 0;
	return 1;
}
static void end_render(void) {
	if (!in_render) return;
	if (in_fx && r_pending) { r_pending = 0; in_render = 0; in_fx = 0; return; } /* (an effects rendering nothing was drawn in) */
	if (r_pending && !r_cleared) { r_pending = 0; in_render = 0; r_il = 0; return; } /* (nothing drawn or cleared: no rendering) */
	if (defer_clears < 0) defer_clears = !xrc_tool_env("XRC_VK_DEFER_CLEARS") || atoi(xrc_tool_env("XRC_VK_DEFER_CLEARS"));
	if (r_pending && defer_clears && !DBG_OFF(DBG_CLEARS) && npcl + 5 <= (int)(sizeof pcl / sizeof pcl[0]) && pcl_whole()) { /* only clears: deferred */
		u32 k;
		CAP(cap_deferred());
		/* (an interlaced rendering's: those of the whole images -- vk_il.h il_begin folds them) */
		for (k = 0; k < r_ri.colorAttachmentCount; k++)
			if (r_ca[k].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) pcl_add(r_il ? r_cfull[k] : r_res[k], r_fl[k][0], r_fl[k][1], VK_IMAGE_ASPECT_COLOR_BIT, &r_ca[k].clearValue);
		if (r_ri.pDepthAttachment && r_da.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) pcl_add(r_il ? r_dfull : r_dres, r_dfl[0], r_dfl[1], VK_IMAGE_ASPECT_DEPTH_BIT, &r_da.clearValue);
		if (r_ri.pStencilAttachment && r_sa.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) pcl_add(r_il ? r_dfull : r_dres, r_dfl[0], r_dfl[1], VK_IMAGE_ASPECT_STENCIL_BIT, &r_sa.clearValue);
		r_pending = 0; in_render = 0; r_il = 0;
		return;
	}
	render_go();
	vkCmdEndRendering(cb);
#ifndef XRC_NO_TOOLS
	if (pp_open) {
		if (rpp_stat) vkCmdEndQuery(cb, rpp_stat, (u32)fi * PP_MAX + pp_n[fi]);
		vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, ppool, (u32)fi * 2u * PP_MAX + 2u * pp_n[fi] + 1u);
		pp_n[fi]++;
		pp_open = 0;
	}
#endif
	in_render = 0;
	r_il = 0;
	CAP(cap_pass_end());
	if (in_fx) { in_fx = 0; fx_composite(); }
}

static void submit_frame(int wait_acquired, VkSemaphore signal);
static void flush_wait(void);

/* ring allocation (the current frame's): size bytes aligned; when full, everything so far is submitted and waited for */
static unsigned long long n_ureuse; /* (constant blocks reused, the stats) */
static unsigned ring_epoch = 1; /* begin_frame: the ring starts over (0: ucache empty) */
static VkDeviceSize ring_alloc(VkDeviceSize size, VkDeviceSize align, void **p) {
	VkDeviceSize off = (F->ring_used + align - 1) / align * align;
	if (size > RING) die("a ring allocation larger than the ring", VK_ERROR_OUT_OF_DEVICE_MEMORY);
	if (off + size > RING) {
		LOG("xrc: vulkan: the ring is full: waiting for the GPU\n");
		flush_wait();
		off = 0;
	}
	F->ring_used = off + size;
	*p = F->ring_map + off;
	return off;
}
/* 1: ring_alloc(size, align) would not submit what is recorded first */
static int ring_fits(VkDeviceSize size, VkDeviceSize align) { return (F->ring_used + align - 1) / align * align + size <= RING; }
/* an upload's staging memory: the ring's (*buf the ring) -- or, larger than the whole ring, a buffer of its own
 * (stage_own: offset 0, host-visible, destroyed when this frame is next begun) */
static VkDeviceSize stage_own(VkDeviceSize size, void **p, VkBuffer *buf) {
	VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	VkMemoryRequirements rq;
	Alloc m;
	VkBuffer b;
	bi.size = size;
	bi.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT; /* (the ring's uses but constants) */
	VKC(vkCreateBuffer(vd, &bi, 0, &b));
	vkGetBufferMemoryRequirements(vd, b, &rq);
	m = mem_alloc(rq, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 1);
	if (m.block < 0) die("allocating a large upload's buffer", VK_ERROR_OUT_OF_DEVICE_MEMORY);
	VKC(vkBindBufferMemory(vd, b, blocks[m.block].mem, m.off));
	LOG("xrc: vulkan: an upload of %llu MB: a buffer of its own\n", (unsigned long long)(size >> 20));
	if (F->ndeadb == F->capdeadb) {
		F->capdeadb = F->capdeadb ? F->capdeadb * 2 : 8;
		F->dead_buf = (VkBuffer *)realloc(F->dead_buf, F->capdeadb * sizeof(VkBuffer));
		F->dead_buf_mem = (Alloc *)realloc(F->dead_buf_mem, F->capdeadb * sizeof(Alloc));
	}
	F->dead_buf[F->ndeadb] = b; F->dead_buf_mem[F->ndeadb] = m; F->ndeadb++;
	*p = (unsigned char *)blocks[m.block].map + m.off;
	*buf = b;
	return 0;
}
static VkDeviceSize stage_alloc(VkDeviceSize size, VkDeviceSize align, void **p, VkBuffer *buf) {
	if (size > RING) return stage_own(size, p, buf);
	*buf = F->ring;
	return ring_alloc(size, align, p);
}
/* an overlay's pixels (the F1 page, the pop-ups, the touch controls, the plain box): the ring's while there is room, else a
 * buffer of their own -- never the wait for the GPU a full ring is, at any size */
static VkDeviceSize ui_alloc(VkDeviceSize size, void **p, VkBuffer *buf) {
	if (!ring_fits(size, 16)) return stage_own(size, p, buf);
	*buf = F->ring;
	return ring_alloc(size, 16, p);
}
/* a draw's vertex / index data: more than a quarter of the ring in a buffer of its own (be_draw2 leaves a quarter free
 * before a draw: its allocations never wrap the ring, which would overwrite the ones made before) */
static VkDeviceSize draw_alloc(VkDeviceSize size, void **p, VkBuffer *buf) {
	if (size > RING / 4) return stage_own(size, p, buf);
	*buf = F->ring;
	return ring_alloc(size, 16, p);
}

/* ============================================================================================ formats */
static VkComponentMapping SW(VkComponentSwizzle r, VkComponentSwizzle g, VkComponentSwizzle b, VkComponentSwizzle a) {
	VkComponentMapping m = {r, g, b, a};
	return m;
}
#define I_ VK_COMPONENT_SWIZZLE_IDENTITY
#define ONE_ VK_COMPONENT_SWIZZLE_ONE
#define ZERO_ VK_COMPONENT_SWIZZLE_ZERO
#define R_ VK_COMPONENT_SWIZZLE_R
#define G_ VK_COMPONENT_SWIZZLE_G
#define B_ VK_COMPONENT_SWIZZLE_B
#define A__ VK_COMPONENT_SWIZZLE_A
#define FOURCC(a, b, c_, d) ((u32)(a) | (u32)(b) << 8 | (u32)(c_) << 16 | (u32)(d) << 24)
static VkFormat vk_format(u32 f, VkComponentMapping *sw, int *depth, int *stencil) {
	*sw = SW(I_, I_, I_, I_);
	*depth = *stencil = 0;
	switch (f) {
	case 21: return VK_FORMAT_B8G8R8A8_UNORM;
	case 22: *sw = SW(I_, I_, I_, ONE_); return VK_FORMAT_B8G8R8A8_UNORM;
	case 23: return VK_FORMAT_R5G6B5_UNORM_PACK16;
	case 24: *sw = SW(I_, I_, I_, ONE_); return VK_FORMAT_A1R5G5B5_UNORM_PACK16;
	case 25: return VK_FORMAT_A1R5G5B5_UNORM_PACK16;
	case 26: *sw = SW(G_, B_, A__, R_); return VK_FORMAT_R4G4B4A4_UNORM_PACK16;
	case 28: *sw = SW(ZERO_, ZERO_, ZERO_, R_); return VK_FORMAT_R8_UNORM;
	case 31: return VK_FORMAT_A2B10G10R10_UNORM_PACK32; /* (D3D names its channels high bit first, Vulkan's PACK32 too: A2B10G10R10 is R in bits 0-9 in both) */
	case 32: return VK_FORMAT_R8G8B8A8_UNORM;
	case 33: *sw = SW(I_, I_, I_, ONE_); return VK_FORMAT_R8G8B8A8_UNORM;
	case 34: *sw = SW(I_, I_, ONE_, ONE_); return VK_FORMAT_R16G16_UNORM;
	case 35: return VK_FORMAT_A2R10G10B10_UNORM_PACK32;
	case 36: return VK_FORMAT_R16G16B16A16_UNORM;
	case 50: *sw = SW(R_, R_, R_, ONE_); return VK_FORMAT_R8_UNORM;
	case 51: *sw = SW(R_, R_, R_, G_); return VK_FORMAT_R8G8_UNORM;
	case 111: *sw = SW(I_, ONE_, ONE_, ONE_); return VK_FORMAT_R16_SFLOAT;
	case 112: *sw = SW(I_, I_, ONE_, ONE_); return VK_FORMAT_R16G16_SFLOAT;
	case 113: return VK_FORMAT_R16G16B16A16_SFLOAT;
	case 114: *sw = SW(I_, ONE_, ONE_, ONE_); return VK_FORMAT_R32_SFLOAT;
	case 115: *sw = SW(I_, I_, ONE_, ONE_); return VK_FORMAT_R32G32_SFLOAT;
	case 116: return VK_FORMAT_R32G32B32A32_SFLOAT;
	case FOURCC('D', 'X', 'T', '1'): return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
	case FOURCC('D', 'X', 'T', '2'): case FOURCC('D', 'X', 'T', '3'): return VK_FORMAT_BC2_UNORM_BLOCK;
	case FOURCC('D', 'X', 'T', '4'): case FOURCC('D', 'X', 'T', '5'): return VK_FORMAT_BC3_UNORM_BLOCK;
	case FOURCC('A', 'T', 'I', '2'): return VK_FORMAT_BC5_UNORM_BLOCK;
	case 75: case 73: *depth = *stencil = 1; return fmt_d24s8;          /* D24S8 D24X4S4 */
	case 77: *depth = 1; return fmt_d24x8;                              /* D24X8 */
	case 71: case 79: *depth = 1; *stencil = 1; return fmt_d24s8;       /* D32 / D15S1: approximations */
	case 80: *depth = 1; return VK_FORMAT_D16_UNORM;
	case 82: *depth = 1; return VK_FORMAT_D32_SFLOAT;                   /* D32F_LOCKABLE */
	case 83: *depth = *stencil = 1; return VK_FORMAT_D32_SFLOAT_S8_UINT; /* D24FS8 */
	default: return VK_FORMAT_UNDEFINED;
	}
}
static int fmt_supports(VkFormat f, VkFormatFeatureFlags want) {
	/* (the features asked once per format: a draw's checks are many. Callers hold the GIL) */
	static struct { VkFormat f; VkFormatFeatureFlags opt; int set; } fc[64];
	u32 h = ((u32)f * 2654435761u) >> 26;
	if (!fc[h].set || fc[h].f != f) {
		VkFormatProperties fp;
		vkGetPhysicalDeviceFormatProperties(phys, f, &fp);
		fc[h].f = f; fc[h].opt = fp.optimalTilingFeatures; fc[h].set = 1;
	}
	return (fc[h].opt & want) == want;
}
/* Formats stored as B8G8R8A8 (Res.unpack 3), their texels converted at upload and read-back through A8R8G8B8 (as
 * hle_d3d9.c px_get / px_put): a format the GPU cannot sample or copy (or render into, as a render target) -- the
 * 16-bit and 10-bit ones are optional in Vulkan -- and the swizzled formats as color attachments (A8, A4R4G4B4,
 * A8L8: an attachment's view has no swizzle, so the R8 / R4G4B4A4 / R8G8 images their sampling swizzles read from
 * would be written in the wrong channels; B8G8R8A8 holds D3D's channels as they are). XRC_VK_SWIZZLED_RT=0: the
 * swizzled formats' render targets left as they were. */
static int cv_ok(u32 f) {
	switch (f) {
	case 21: case 22: case 23: case 24: case 25: case 26: case 28: case 31: case 32: case 33: case 34: case 35: case 36: case 50: case 51: return 1;
	default: return 0;
	}
}
static u32 cv_get(u32 f, const u8 *p) { /* -> A8R8G8B8 */
	u32 v, r, g, b;
	switch (f) {
	case 21: memcpy(&v, p, 4); return v;
	case 22: memcpy(&v, p, 4); return v | 0xff000000u;
	case 32: case 33: memcpy(&v, p, 4); return (f == 33 ? 0xff000000u : v & 0xff000000u) | (v & 0xff00u) | (v & 0xff) << 16 | (v >> 16 & 0xff);
	case 23: v = p[0] | (u32)p[1] << 8; r = v >> 11; g = v >> 5 & 63; b = v & 31; return 0xff000000u | (r * 255 / 31) << 16 | (g * 255 / 63) << 8 | b * 255 / 31;
	case 24: case 25: v = p[0] | (u32)p[1] << 8; r = v >> 10 & 31; g = v >> 5 & 31; b = v & 31;
		return (f == 25 && !(v >> 15) ? 0 : 0xff000000u) | (r * 255 / 31) << 16 | (g * 255 / 31) << 8 | b * 255 / 31;
	case 26: v = p[0] | (u32)p[1] << 8; return (v >> 12) * 17u << 24 | (v >> 8 & 15) * 17u << 16 | (v >> 4 & 15) * 17u << 8 | (v & 15) * 17u;
	case 28: return (u32)p[0] << 24;
	case 50: return 0xff000000u | (u32)p[0] * 0x010101u;
	case 51: return (u32)p[1] << 24 | (u32)p[0] * 0x010101u;
	case 31: case 35: memcpy(&v, p, 4); r = (v >> (f == 31 ? 2 : 22)) & 255; g = v >> 12 & 255; b = (v >> (f == 31 ? 22 : 2)) & 255;
		return (v >> 30) * 85u << 24 | r << 16 | g << 8 | b;
	case 34: return 0xff0000ffu | (u32)p[1] << 16 | (u32)p[3] << 8;
	case 36: return (u32)p[7] << 24 | (u32)p[1] << 16 | (u32)p[3] << 8 | p[5];
	}
	return 0;
}
static void cv_put(u32 f, u8 *p, u32 c) { /* A8R8G8B8 -> */
	u32 a = c >> 24, r = c >> 16 & 255, g = c >> 8 & 255, b = c & 255, v;
	switch (f) {
	case 21: case 22: memcpy(p, &c, 4); break;
	case 32: case 33: v = a << 24 | b << 16 | g << 8 | r; memcpy(p, &v, 4); break;
	case 23: v = (r >> 3) << 11 | (g >> 2) << 5 | b >> 3; p[0] = (u8)v; p[1] = (u8)(v >> 8); break;
	case 24: case 25: v = (a >> 7) << 15 | (r >> 3) << 10 | (g >> 3) << 5 | b >> 3; p[0] = (u8)v; p[1] = (u8)(v >> 8); break;
	case 26: v = (a >> 4) << 12 | (r >> 4) << 8 | (g >> 4) << 4 | b >> 4; p[0] = (u8)v; p[1] = (u8)(v >> 8); break;
	case 28: p[0] = (u8)a; break;
	case 50: p[0] = (u8)r; break; /* (the channel the view reads as luminance) */
	case 51: p[0] = (u8)r; p[1] = (u8)a; break;
	case 31: case 35: v = (a / 85u) << 30 | (f == 31 ? b : r) * 1023u / 255u << 20 | g * 1023u / 255u << 10 | (f == 31 ? r : b) * 1023u / 255u; memcpy(p, &v, 4); break;
	case 34: p[0] = p[1] = (u8)r; p[2] = p[3] = (u8)g; break;
	case 36: p[0] = p[1] = (u8)r; p[2] = p[3] = (u8)g; p[4] = p[5] = (u8)b; p[6] = p[7] = (u8)a; break;
	}
}
/* the B8G8R8A8 image's sampling swizzle: what the D3D format reads as (channels it has not: 0, or 1 for alpha) */
static VkComponentMapping cv_swizzle(u32 f) {
	switch (f) {
	case 22: case 23: case 24: case 33: return SW(I_, I_, I_, ONE_);
	case 28: return SW(ZERO_, ZERO_, ZERO_, A__);
	case 50: return SW(R_, R_, R_, ONE_);
	case 51: return SW(R_, R_, R_, A__);
	case 34: return SW(I_, I_, ONE_, ONE_);
	default: return SW(I_, I_, I_, I_);
	}
}
/* 1: the image (D3D format f, Vulkan format vf; att: it may be a color attachment, rt: a render target, samp: sampled)
 * is made B8G8R8A8, converted */
static int cv_wanted(u32 f, VkFormat vf, int att, int rt, int samp) {
	static int swz = -1;
	VkFormatFeatureFlags need = VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT | (samp ? VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT : 0) |
	                            (rt ? VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT : 0);
	if (!cv_ok(f) || vf == VK_FORMAT_B8G8R8A8_UNORM) return 0;
	if (swz < 0) swz = !(xrc_getenv("XRC_VK_SWIZZLED_RT") && !atoi(xrc_getenv("XRC_VK_SWIZZLED_RT")));
	if (att && swz && (f == 26 || f == 28 || f == 51)) return 1;
	if (!fmt_supports(vf, need)) {
		static u32 said[16];
		u32 k;
		for (k = 0; k < 16 && said[k] && said[k] != f; k++) {}
		if (k < 16 && !said[k]) { said[k] = f; fprintf(stderr, "xrc: vulkan: texture format %u: the GPU cannot use format %d for it: B8G8R8A8, converted\n", f, (int)vf); }
		return 1;
	}
	return 0;
}

/* ============================================================================================ resources */
static Res *res_of(Obj *o) { return (Res *)o->host; }

static VkImageView make_view(Res *r, VkImageViewType type, VkComponentMapping sw, u32 level, u32 nlevels, u32 layer, u32 nlayers, int attach) {
	VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
	VkImageView v;
	vi.image = r->img;
	vi.viewType = type;
	vi.format = r->fmt;
	vi.components = sw;
	vi.subresourceRange.aspectMask = r->depth ? VK_IMAGE_ASPECT_DEPTH_BIT | (attach && r->stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0) : VK_IMAGE_ASPECT_COLOR_BIT;
	vi.subresourceRange.baseMipLevel = level;
	vi.subresourceRange.levelCount = nlevels;
	vi.subresourceRange.baseArrayLayer = layer;
	vi.subresourceRange.layerCount = nlayers;
	VKC(vkCreateImageView(vd, &vi, 0, &v));
	return v;
}

/* the image of a texture or a standalone surface (made when first needed) */
/* the most samples, up to n, every kind of attachment has (a power of two; 1: none) */
static u32 ms_supported(u32 n) {
	VkSampleCountFlags have = props.limits.framebufferColorSampleCounts & props.limits.framebufferDepthSampleCounts & props.limits.framebufferStencilSampleCounts;
	u32 c = 1;
	while (c * 2 <= n && c * 2 <= 64 && (have & (c * 2))) c *= 2;
	return c;
}
/* The game's scene distance (1280x720 R32F: a full-screen pass turns the depth pre-pass into distance from the camera,
 * for its soft particles and the bloom's distance weighting) is made R16F: half the bytes written by that pass and read
 * by the others, ~3 significant digits kept -- for fades and weights, enough. It is known by its first use: an R32F
 * render target drawn into with no depth buffer (the pre-pass and the shadow maps, R32F too, have one). Not read back
 * (GetRenderTargetData fails on it). XRC_VK_DIST16=0: not done. */
static int dist16(const Obj *o) {
	static int on = -1;
	Obj *r0 = dev_rt(0);
	if (on < 0) on = !(xrc_getenv("XRC_VK_DIST16") && !atoi(xrc_getenv("XRC_VK_DIST16")));
#ifndef XRC_NO_TOOLS
	if (rp_narrow) return rp_narrow > 1; /* (vk_replay.h: as it was in the game) */
#endif
	return on && r0 && (r0 == o || r0->parent == o->guest) && !dev_ds() && !(o->usage & 2);
}
/* (2026-12-25) The shadow maps and their atlas (R32F render targets, powers of two, from 512 up) are made R16 UNORM: what is
 * drawn there is saturated (a depth from 0 to 1), a step is 1/65536 -- the games' shadow bias is 30 of them -- and the
 * many scattered reads of the shadow filters move half the bytes. Only with
 * XRC_VK_SHADOW16=1: LIGHTNING RETURNS gains 4 % by it, this game nothing (its shadow edges change by a few pixels). */
static int fmt_supports(VkFormat f, VkFormatFeatureFlags need);
static int shadow16(const Obj *o) {
	static int on = -1;
	if (on < 0) on = xrc_getenv("XRC_VK_SHADOW16") && atoi(xrc_getenv("XRC_VK_SHADOW16")) &&
	                 fmt_supports(VK_FORMAT_R16_UNORM, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT | VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT);
	return on && o->w >= 512 && o->h >= 512 && !(o->w & (o->w - 1)) && !(o->h & (o->h - 1)) && (o->w == o->h || o->h == 2 * o->w || o->w == 2 * o->h) && !(o->usage & 2) && o->levels <= 1 && (o->kind == K_TEX || o->kind == K_SURF);
}
static int no_bc_forced(void);
static Res *image_of_(Obj *o);
static Res *image_of(Obj *o) {
	Res *r = res_of(o);
#ifndef XRC_NO_TOOLS
	double t;
	if (r || !hitch_ms) return r ? r : image_of_(o);
	t = now_ms();
	r = image_of_(o);
	HC(img, now_ms() - t);
	return r;
#else
	return r ? r : image_of_(o);
#endif
}
static Res *image_of_(Obj *o) {
	Res *r = res_of(o);
	VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	VkMemoryRequirements rq;
	int rt = (o->usage & 1) != 0, ds = (o->usage & 2) != 0;
	if (r) return r;
	HC(nimg, 1);
	r = (Res *)calloc(1, sizeof *r);
	r->kind = o->kind;
	r->d3dfmt = o->fmt;
	r->fmt = vk_format(o->fmt, &r->sw, &r->depth, &r->stencil);
	if (o->fmt == 114 && rt && dist16(o)) { r->fmt = VK_FORMAT_R16_SFLOAT; r->narrow = 1; LOG("xrc: vulkan: R32F render target %08x %ux%u: made R16F (XRC_VK_DIST16)\n", o->guest, o->w, o->h); }
	else if (o->fmt == 114 && rt && shadow16(o)) { r->fmt = VK_FORMAT_R16_UNORM; r->narrow = 2; LOG("xrc: vulkan: R32F render target %08x %ux%u: a shadow map, made R16 (XRC_VK_SHADOW16)\n", o->guest, o->w, o->h); }
	if (is_dxt(o->fmt) && r->fmt != VK_FORMAT_UNDEFINED && (!have_bc || no_bc_forced())) { /* (decoded at upload) */
		static int said;
		static int said_astc;
		if (have_astc && !have_bc && o->fmt != FOURCC('A', 'T', 'I', '2') && o->kind != K_VTEX) {
			/* (repacked at upload as ASTC 4x4, which the GPU samples: tex_astc.h. Not ATI2 -- two channels of 8 steps
			 * each fit ASTC's 4x4 block badly -- nor volumes: 3D ASTC images are optional) */
			if (!said_astc++) fprintf(stderr, "xrc: vulkan: DXT textures repacked as ASTC 4x4 (the GPU has no BC formats; XRC_VK_ASTC=0: RGBA8 instead)\n");
			r->fmt = VK_FORMAT_ASTC_4x4_UNORM_BLOCK;
			r->unpack = 2;
		} else {
			if (!said++) fprintf(stderr, "xrc: vulkan: DXT textures decoded to RGBA8 (%s)\n", have_bc ? "XRC_VK_NO_BC" : "the GPU has no BC formats");
			r->fmt = VK_FORMAT_R8G8B8A8_UNORM;
			r->unpack = 1;
		}
	}
	if (r->fmt == VK_FORMAT_UNDEFINED) {
		static u32 warned[32];
		int k;
		for (k = 0; k < 32 && warned[k] && warned[k] != o->fmt; k++) {}
		if (k < 32 && !warned[k]) { warned[k] = o->fmt; fprintf(stderr, "xrc: vulkan: texture format %u (%08x) not handled: drawn as black\n", o->fmt, o->fmt); }
		free(r);
		return 0;
	}
	if (r->depth) ds = 1;
	r->w = o->w; r->h = o->h; r->d = o->kind == K_VTEX ? o->d : 1;
	r->levels = o->kind == K_SURF ? 1 : o->levels;
	r->cube = o->kind == K_CUBE;
	r->vol = o->kind == K_VTEX;
	r->layers = r->cube ? 6 : 1;
	r->bpp_block = fmt_bytes(o->fmt);
	r->blend_ok = fmt_supports(r->fmt, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT);
	ci.flags = r->cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
	ci.imageType = r->vol ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
	ci.format = r->fmt;
	ci.extent.width = r->w; ci.extent.height = r->h; ci.extent.depth = r->d;
	ci.mipLevels = r->levels;
	ci.arrayLayers = r->layers;
	r->samples = o->kind == K_SURF && (rt || ds) && o->ms >= 2 && o->guest != dev.backbuf ? ms_supported(o->ms) : 1;
	ci.samples = (VkSampleCountFlagBits)r->samples;
	if (r->samples > 1 || (o->ms >= 2 && (rt || ds))) LOG("xrc: vulkan: surface %08x: %u samples (asked %u)\n", o->guest, r->samples, o->ms);
	if (!r->depth && !r->unpack && !r->narrow && cv_wanted(o->fmt, r->fmt, !ds && (rt || (o->kind == K_SURF && o->pool == 0)), rt, r->samples == 1)) {
		r->fmt = VK_FORMAT_B8G8R8A8_UNORM; r->sw = cv_swizzle(o->fmt); r->unpack = 3; /* (converted: see cv_wanted) */
		ci.format = r->fmt;
		r->blend_ok = fmt_supports(r->fmt, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT);
	}
	r->lin_ok = fmt_supports(r->fmt, VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT);
	ci.tiling = VK_IMAGE_TILING_OPTIMAL;
	ci.usage = (r->samples > 1 ? 0 : VK_IMAGE_USAGE_SAMPLED_BIT) | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	if (ds) ci.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
	else if (rt || (o->kind == K_SURF && o->pool == 0 && !is_dxt(o->fmt))) ci.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
	if ((ci.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && !fmt_supports(r->fmt, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) ci.usage &= ~VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
	r->can_att = (ci.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != 0;
	ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	VKC(vkCreateImage(vd, &ci, 0, &r->img));
	vkGetImageMemoryRequirements(vd, r->img, &rq);
	r->mem = mem_alloc(rq, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
	if (r->mem.block < 0) die("allocating image memory", VK_ERROR_OUT_OF_DEVICE_MEMORY);
	VKC(vkBindImageMemory(vd, r->img, blocks[r->mem.block].mem, r->mem.off));
#ifndef XRC_NO_TOOLS
	{ /* (XRC_VK_TEST_REDUCE=512: a DXT texture's levels over 512 texels not seen -- what the launcher's Asset Reducer leaves of a model) */
		static int rd = -1; u32 d = 0;
		if (rd < 0) { const char *e = xrc_tool_env("XRC_VK_TEST_REDUCE"); rd = e ? atoi(e) : 0; }
		if (rd && is_dxt(o->fmt) && !r->cube && !r->vol && o->kind != K_SURF && (o->w > o->h ? o->w : o->h) > (u32)rd) {
			/* (XRC_VK_TEST_REDUCE_CUT=1024: a cut-out one -- over 1 block in 50 see-through -- to that size: the reducer's new rule, gtex_cutout) */
			static int cut = -1; if (cut < 0) { const char *e = xrc_tool_env("XRC_VK_TEST_REDUCE_CUT"); cut = e ? atoi(e) : 0; }
			if (cut && !o->lvl[0][0]) xrc_log("xrc: vulkan: test: %ux%u: its first level not there yet\n", o->w, o->h);
			static int few = -1; if (few < 0) { const char *e = xrc_tool_env("XRC_VK_TEST_REDUCE_FEW"); few = e ? atoi(e) : 0; } /* (or at least that many see-through blocks) */
			if (cut && o->lvl[0][0]) {
				const u8 *b = xrc_mem + o->lvl[0][0]; int one = o->fmt == 0x31545844u, five = o->fmt == 0x35545844u || o->fmt == 0x34545844u; u32 n = ((o->w + 3) / 4) * ((o->h + 3) / 4), c = 0, k, j;
				for (k = 0; k < n; k++, b += one ? 8 : 16) {
					if (one) { u32 ix; memcpy(&ix, b + 4, 4); c += (b[0] | b[1] << 8) <= (b[2] | b[3] << 8) && (ix & (ix >> 1) & 0x55555555u); }
					else if (five) c += (b[0] < b[1] ? b[0] : b[1]) < 128;
					else for (j = 0; j < 8; j++) if ((b[j] & 15) < 8 || b[j] >> 4 < 8) { c++; break; }
				}
				xrc_log("xrc: vulkan: test: %ux%u format %08x, %u levels: %u of %u blocks see-through%s\n", o->w, o->h, o->fmt, r->levels, c, n, c * 50 > n || (few && c >= (u32)few) ? ", kept as a cut-out" : "");
				if (c * 50 > n || (few && c >= (u32)few)) { while ((o->w > o->h ? o->w : o->h) >> d > (u32)cut && d + 1 < r->levels) d++; goto cut_done; }
			}
		}
		if (rd && is_dxt(o->fmt) && !r->cube && !r->vol) while ((o->w > o->h ? o->w : o->h) >> d > (u32)rd && d + 1 < r->levels) d++;
	cut_done:
		if (d) { r->view = make_view(r, VK_IMAGE_VIEW_TYPE_2D, r->sw, d, r->levels - d, 0, r->layers, 0); LOG("xrc: vulkan: test: texture %ux%u from level %u\n", o->w, o->h, d); }
	}
	if (!r->view)
#endif
	r->view = make_view(r, r->cube ? VK_IMAGE_VIEW_TYPE_CUBE : r->vol ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D, r->sw, 0, r->levels, 0, r->layers, 0);
	r->att = (VkImageView *)calloc((size_t)r->layers * r->levels, sizeof(VkImageView));
	/* what the guest wrote before (D3DX loads lock before the first draw; render targets' guest memory is not theirs) */
	u32 all = 1; /* (every subresource to be uploaded) */
	{
		u32 f;
		for (f = 0; f < r->layers; f++) {
			u32 l;
			for (l = 0; l < r->levels; l++)
				if (o->kind == K_SURF ? o->mem != 0 : o->lvl[f][l] != 0) r->dirty[f] |= 1u << l;
				else all = 0;
		}
		if (ds || rt) { memset(r->dirty, 0, sizeof r->dirty); all = 0; }
	}
	/* cleared (D3D's new resources: zero), then the guest's contents where it has them -- not cleared when they
	 * overwrite all of it: a texture's first use uploads them (texture_ready / surface_ready) before anything reads it */
	end_render();
	r->lay = VK_IMAGE_LAYOUT_UNDEFINED;
	if (!all || o->kind == K_SURF || r->depth) {
		bq_add(r, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL); IMG_W_XFER(r); bq_go();
		VkImageSubresourceRange sr = {r->depth ? VK_IMAGE_ASPECT_DEPTH_BIT | (r->stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0) : VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
		if (r->depth) { VkClearDepthStencilValue z = {1.0f, 0}; vkCmdClearDepthStencilImage(cb, r->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &z, 1, &sr); }
		else if (!is_dxt(o->fmt) || r->unpack == 1) { VkClearColorValue z; /* (not a compressed image: BC, ASTC) */ memset(&z, 0, sizeof z); vkCmdClearColorImage(cb, r->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &z, 1, &sr); }
	}
	o->host = r;
	return r;
}
/* a surface's image: its container's (face, level) or its own */
static Res *surface_game(Obj *s, u32 *face, u32 *level) { /* (the game's own image, never a stand-in) */
	if (s->parent) {
		Obj *t = obj_of(s->parent);
		*face = s->face; *level = s->level;
		return t ? image_of(t) : 0;
	}
	*face = 0; *level = 0;
	return image_of(s);
}
static Res *surface_image(Obj *s, u32 *face, u32 *level) {
	Res *r = surface_game(s, face, level);
	return r && r->up && !*face && !*level ? r->up : r; /* (XRC_INTERNAL_RES: its output-size stand-in -- up_on) */
}
/* a multisampled color image resolved into its one-sample twin (made the first time): what copies and read-backs use
 * (0 for depth: not resolved) */
static void end_render(void);
static Res *resolved_of(Res *r) {
	Res *t = r->resolved;
	VkImageResolve rv;
	if (r->depth) return 0;
	end_render();
	if (!t) {
		VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
		VkMemoryRequirements rq;
		t = (Res *)calloc(1, sizeof *t);
		t->kind = r->kind; t->d3dfmt = r->d3dfmt; t->fmt = r->fmt; t->sw = r->sw; t->w = r->w; t->h = r->h; t->d = 1;
		t->levels = 1; t->layers = 1; t->bpp_block = r->bpp_block; t->blend_ok = r->blend_ok; t->samples = 1;
		t->unpack = r->unpack; t->lin_ok = r->lin_ok; /* (stored as r is: a converted one's read-back converts back) */
		ci.imageType = VK_IMAGE_TYPE_2D; ci.format = t->fmt;
		ci.extent.width = t->w; ci.extent.height = t->h; ci.extent.depth = 1;
		ci.mipLevels = 1; ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT; ci.tiling = VK_IMAGE_TILING_OPTIMAL;
		ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
		ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		VKC(vkCreateImage(vd, &ci, 0, &t->img));
		vkGetImageMemoryRequirements(vd, t->img, &rq);
		t->mem = mem_alloc(rq, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
		if (t->mem.block < 0) die("allocating image memory", VK_ERROR_OUT_OF_DEVICE_MEMORY);
		VKC(vkBindImageMemory(vd, t->img, blocks[t->mem.block].mem, t->mem.off));
		t->view = make_view(t, VK_IMAGE_VIEW_TYPE_2D, t->sw, 0, 1, 0, 1, 0);
		t->att = (VkImageView *)calloc(1, sizeof(VkImageView));
		t->lay = VK_IMAGE_LAYOUT_UNDEFINED;
		r->resolved = t;
	}
	memset(&rv, 0, sizeof rv);
	rv.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; rv.srcSubresource.layerCount = 1;
	rv.dstSubresource = rv.srcSubresource;
	rv.extent.width = r->w; rv.extent.height = r->h; rv.extent.depth = 1;
	bq_add(r, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL); bq_add(t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
	IMG_R_XFER(r); IMG_W_XFER(t); bq_go();
	vkCmdResolveImage(cb, r->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rv);
	return t;
}
/* the samples of the device's render targets (the first color one, else the depth surface) */
static u32 rt_samples(void) {
	u32 k, f, l;
	Res *r;
	for (k = 0; k < 4; k++) {
		Obj *o = dev_rt(k);
		if (o && (r = surface_image(o, &f, &l)) && !r->depth) return r->samples;
	}
	{
		Obj *o = dev_ds();
		if (o && (r = surface_image(o, &f, &l)) && r->depth) return r->samples;
	}
	return 1;
}
static VkImageView attach_view(Res *r, u32 face, u32 level) {
	VkImageView *v = &r->att[face * r->levels + level];
	if (!*v) *v = make_view(r, VK_IMAGE_VIEW_TYPE_2D, SW(I_, I_, I_, I_), level, 1, face, 1, 1);
	return *v;
}
/* (face, level) read as its D3D format (through sw): a copy between a converted image (unpack 3) and another */
static VkImageView sem_view(Res *r, u32 face, u32 level) {
	VkImageView *v;
	if (r->sw.r == I_ && r->sw.g == I_ && r->sw.b == I_ && r->sw.a == I_) return attach_view(r, face, level);
	if (!r->semv) r->semv = (VkImageView *)calloc((size_t)r->layers * r->levels, sizeof(VkImageView));
	v = &r->semv[face * r->levels + level];
	if (!*v) *v = make_view(r, VK_IMAGE_VIEW_TYPE_2D, r->sw, level, 1, face, 1, 0);
	return *v;
}
/* 1: s's texels copied as they are into d mean the same (else the copy converts: blit_draw through sem_view) */
static int raw_copy_ok(const Res *s, const Res *d) {
	return s->fmt == d->fmt && ((s->unpack == 3) == (d->unpack == 3)) && (s->unpack != 3 || s->d3dfmt == d->d3dfmt);
}

/* ---- DXT without the GPU's BC formats (most phone GPUs: Mali, PowerVR, many Adreno drivers). The texture is an RGBA8
 * image and each upload decodes the guest's 4x4 blocks into it -- 4 bytes a texel (4x DXT5's, 8x DXT1's memory) --
 * as the BC1 / BC2 / BC3 / BC5 formats define them, what the GPU's own decoder would give (BC1's three-colour mode's
 * fourth entry transparent black; BC5: red and green, blue 0, alpha 1). XRC_VK_NO_BC=1: this on any GPU (testing). */
static void bc_colors(const u8 *b, u8 c[4][4], int bc1) {
	u32 c0 = b[0] | (u32)b[1] << 8, c1 = b[2] | (u32)b[3] << 8, k;
	for (k = 0; k < 2; k++) {
		u32 v = k ? c1 : c0, r5 = v >> 11, g6 = (v >> 5) & 63, b5 = v & 31;
		c[k][0] = (u8)((r5 << 3) | (r5 >> 2)); c[k][1] = (u8)((g6 << 2) | (g6 >> 4)); c[k][2] = (u8)((b5 << 3) | (b5 >> 2)); c[k][3] = 255;
	}
	for (k = 0; k < 3; k++) {
		if (c0 > c1 || !bc1) { c[2][k] = (u8)((2u * c[0][k] + c[1][k] + 1) / 3); c[3][k] = (u8)((c[0][k] + 2u * c[1][k] + 1) / 3); }
		else { c[2][k] = (u8)((c[0][k] + c[1][k] + 1) / 2); c[3][k] = 0; }
	}
	c[2][3] = 255; c[3][3] = c0 > c1 || !bc1 ? 255 : 0;
}
static void bc_alpha8(const u8 *b, u8 a[8]) { /* (BC3's alpha, BC4/5's channels) */
	u32 a0 = b[0], a1 = b[1], k;
	a[0] = (u8)a0; a[1] = (u8)a1;
	if (a0 > a1) for (k = 1; k < 7; k++) a[k + 1] = (u8)(((7 - k) * a0 + k * a1 + 3) / 7);
	else { for (k = 1; k < 5; k++) a[k + 1] = (u8)(((5 - k) * a0 + k * a1 + 2) / 5); a[6] = 0; a[7] = 255; }
}
static u32 bc_bits48(const u8 *b, u32 i) { /* the 3-bit index of texel i (0..15) after the two endpoints */
	unsigned long long v = 0;
	u32 k;
	for (k = 0; k < 6; k++) v |= (unsigned long long)b[2 + k] << (8 * k);
	return (u32)(v >> (3 * i)) & 7;
}
/* one w x h level (of blocks src, block rows spitch bytes apart) into RGBA8 rows of w * 4 bytes */
#include "tex_astc.h"
static double dxt_ms, dxt_px; /* (the loading log: load_log) */
#ifndef XRC_NO_TOOLS
/* every 2 s that the game read files or decoded DXT textures on the CPU: how long each took (where loading goes) */
static void load_log(void) {
	extern unsigned long long xrc_read_ns, xrc_read_bytes, xrc_read_calls, xrc_read_gil_ns;
	static double last, dms;
	static unsigned long long rns, rb, rc, rg;
	double t = now_ms();
	if (t - last < 2000) return;
	{
		unsigned long long ns = xrc_read_ns, b = xrc_read_bytes, cl = xrc_read_calls, g = xrc_read_gil_ns;
		double rd = (double)(ns - rns) / 1e6, dx = dxt_ms - dms, gw = (double)(g - rg) / 1e6;
		if (rd > 50 || dx > 50)
			fprintf(stderr, "xrc: loading (last %.1f s): files %.0f ms for %.1f MB in %llu reads (%.0f MB/s; then %.0f ms waiting for the GIL); DXT converted on the CPU %.0f ms (%.1f Mpixels)\n",
			        (t - last) / 1000, rd, (double)(b - rb) / 1048576.0, cl - rc, rd > 0 ? (double)(b - rb) / 1048576.0 / (rd / 1000) : 0, gw, dx, dxt_px / 1e6);
		rns = ns; rb = b; rc = cl; rg = g; dms = dxt_ms; dxt_px = 0; last = t;
	}
}
#endif
#ifndef XRC_NO_TOOLS
#include "tex_astc_test.h"
static u32 astc_ser; /* (the texture being uploaded: its object's serial) */
static int astc_test_this(void) { /* (XRC_VK_ASTC_TEST_BITS=mask:value -- only the textures whose serial has these bits, to find one by halves) */
	static int rd; static u32 m, v; if (!rd) { const char *e = xrc_tool_env("XRC_VK_ASTC_TEST_BITS"); rd = 1; if (e) sscanf(e, "%u:%u", &m, &v); }
	return (astc_ser & m) == v;
}
static int astc_test(void) { static int f = -1; if (f < 0) { f = xrc_tool_env("XRC_VK_ASTC_TEST") ? atoi(xrc_tool_env("XRC_VK_ASTC_TEST")) : 0; if (f) ta_init(); } return f; } /* (1 every DXT format, 2 DXT1 alone, 3 the others alone) */
#endif
static void dxt_decode(u32 fmt, const u8 *src, u32 spitch, u32 w, u32 h, u8 *dst) {
	u32 bx, by, bw = (w + 3) / 4, bh = (h + 3) / 4, bs = fmt == FOURCC('D', 'X', 'T', '1') ? 8 : 16;
#ifndef XRC_NO_TOOLS
	{ /* (XRC_VK_ASTC_DUMP=file: the DXT levels decoded, "DXTL" fourcc w h, the blocks -- for tests of tex_astc.h away from the game) */
		static FILE *df; static int on = -1;
		if (on < 0) { const char *e = xrc_tool_env("XRC_VK_ASTC_DUMP"); df = e ? fopen(e, "wb") : 0; on = df != 0; }
		if (on && w >= 64 && h >= 64) { u32 hd[4] = {0x4c545844u, fmt, w, h}; fwrite(hd, 4, 4, df); for (by = 0; by < bh; by++) fwrite(src + by * spitch, bs, bw, df); fflush(df); }
	}
#endif
	for (by = 0; by < bh; by++)
		for (bx = 0; bx < bw; bx++) {
			const u8 *b = src + by * spitch + bx * bs;
			u8 px[16][4], c[4][4], a[8];
			u32 i;
			if (fmt == FOURCC('A', 'T', 'I', '2')) { /* BC5: red block, green block */
				u8 g8[8];
				bc_alpha8(b, a); bc_alpha8(b + 8, g8);
				for (i = 0; i < 16; i++) { px[i][0] = a[bc_bits48(b, i)]; px[i][1] = g8[bc_bits48(b + 8, i)]; px[i][2] = 0; px[i][3] = 255; }
			} else {
				const u8 *cb_ = b + (bs == 16 ? 8 : 0);
				u32 idx = cb_[4] | (u32)cb_[5] << 8 | (u32)cb_[6] << 16 | (u32)cb_[7] << 24;
				bc_colors(cb_, c, bs == 8);
				for (i = 0; i < 16; i++) memcpy(px[i], c[(idx >> (2 * i)) & 3], 4);
				if (fmt == FOURCC('D', 'X', 'T', '2') || fmt == FOURCC('D', 'X', 'T', '3')) /* BC2: 4-bit alphas */
					for (i = 0; i < 16; i++) px[i][3] = (u8)(((b[i / 2] >> (4 * (i & 1))) & 15) * 17);
				else if (bs == 16) { /* BC3 */
					bc_alpha8(b, a);
					for (i = 0; i < 16; i++) px[i][3] = a[bc_bits48(b, i)];
				}
			}
#ifndef XRC_NO_TOOLS
			if (astc_test() && fmt != FOURCC('A', 'T', 'I', '2') && (astc_test() == 1 || (astc_test() == 2) == (bs == 8)) && astc_test_this()) { /* (as a phone's GPU reads it: DXT -> ASTC -> RGBA8) */
				u8 blk[16];
				static int bad;
				ta_from_dxt(b, bs == 8 ? 0 : fmt == FOURCC('D', 'X', 'T', '2') || fmt == FOURCC('D', 'X', 'T', '3') ? 3 : 5, blk);
				if (!astc_test_block(blk, px) && bad++ < 4) fprintf(stderr, "xrc: astc test: a block not understood\n");
			}
#endif
			for (i = 0; i < 16; i++) {
				u32 x = bx * 4 + (i & 3), y = by * 4 + i / 4;
				if (x < w && y < h) memcpy(dst + ((size_t)y * w + x) * 4, px[i], 4);
			}
		}
}
static int no_bc_forced(void) { static int f = -1; if (f < 0) f = (xrc_tool_env("XRC_VK_NO_BC") && atoi(xrc_tool_env("XRC_VK_NO_BC"))) || xrc_tool_env("XRC_VK_ASTC_TEST"); return f; }

/* guest memory -> the image: the levels the guest changed */
static void upload_image_(Obj *o, Res *r);
static void upload_image(Obj *o, Res *r) {
#ifndef XRC_NO_TOOLS
	astc_ser = o->serial;
	if (astc_test() && is_dxt(o->fmt)) { static u32 last; if (last != o->serial) { last = o->serial; xrc_log("xrc: astc test: texture %u: %.4s %ux%u, %u levels, guest %08x\n", o->serial, (const char *)&o->fmt, o->w, o->h, o->levels, o->guest); } }
	double t = hitch_ms ? now_ms() : 0;
	upload_image_(o, r);
	if (hitch_ms) HC(up, now_ms() - t);
#else
	upload_image_(o, r);
#endif
}
static void upload_image_(Obj *o, Res *r) {
	/* (all the changed (face, level)s in one copy behind one barrier; what is gathered is recorded first when the next
	 * one's ring space would submit it, and one larger than the ring goes alone from a buffer of its own) */
	VkBufferImageCopy bc[6 * 32];
	VkBuffer buf;
	u32 f, l, n = 0;
	clears_flush(r);
	if (r->depth) { memset(r->dirty, 0, sizeof r->dirty); return; } /* (depth uploads: not done; D3D games rarely lock depth) */
	end_render();
#define UP_EMIT(b) do { if (n) { bq_add(r, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL); IMG_W_XFER(r); bq_go(); \
                                 vkCmdCopyBufferToImage(cb, (b), r->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, n, bc); n = 0; } } while (0)
	for (f = 0; f < r->layers; f++) {
		if (!r->dirty[f]) continue;
		for (l = 0; l < r->levels && l < 32; l++) {
			u32 src, size, w = dim(r->w, l), h = dim(r->h, l), d = r->vol ? dim(r->d, l) : 1;
			VkDeviceSize bytes;
			void *p;
			VkDeviceSize off;
			if (!(r->dirty[f] & (1u << l))) continue;
			u32 spitch = 0;
			if (o->kind == K_SURF) { u32 pitch; src = surf_bits(o, &pitch); size = pitch * rows_of(o->fmt, o->h); spitch = pitch; }
			else { src = level_mem(o, f, l); size = level_size(o, l); }
			bytes = r->unpack == 2 ? (VkDeviceSize)((w + 3) / 4) * ((h + 3) / 4) * 16 * d : r->unpack ? (VkDeviceSize)w * h * 4 * d : size;
			if (bytes > RING || !ring_fits(bytes, 16)) UP_EMIT(F->ring); /* (before the ring is submitted, or the region goes alone) */
			off = stage_alloc(bytes, 16, &p, &buf);
			if (r->unpack == 2) { /* (repacked: ASTC 4x4 blocks, 16 bytes each, rows packed) */
				u32 bw = (w + 3) / 4, bh = (h + 3) / 4, bs = o->fmt == FOURCC('D', 'X', 'T', '1') ? 8 : 16, z;
				int kind = o->fmt == FOURCC('D', 'X', 'T', '1') ? 0 : o->fmt == FOURCC('D', 'X', 'T', '2') || o->fmt == FOURCC('D', 'X', 'T', '3') ? 3 : 5;
				if (!spitch) spitch = bw * bs;
				{
					double t0 = now_ms();
					for (z = 0; z < d; z++) tex_astc_from_dxt(kind, xrc_mem + src + (size_t)z * spitch * bh, spitch, w, h, (u8 *)p + (size_t)z * bw * bh * 16);
					dxt_ms += now_ms() - t0; dxt_px += (double)w * h * d;
				}
			} else if (r->unpack == 3) { /* (converted: B8G8R8A8 rows -- see cv_wanted) */
				u32 bpp = fmt_bytes(o->fmt), i, npx = w * h * d;
				const u8 *sp = xrc_mem + src;
				u32 *dp = (u32 *)p;
				if (spitch && spitch != w * bpp) { /* (a surface's rows at its pitch) */
					u32 y;
					for (y = 0; y < h; y++) for (i = 0; i < w; i++) dp[y * w + i] = cv_get(o->fmt, sp + (size_t)y * spitch + i * bpp);
				} else for (i = 0; i < npx; i++) dp[i] = cv_get(o->fmt, sp + (size_t)i * bpp);
			} else if (r->unpack) { /* (decoded: RGBA8 rows; a volume's slices one after another) */
				u32 bw = (w + 3) / 4, bh = (h + 3) / 4, bs = o->fmt == FOURCC('D', 'X', 'T', '1') ? 8 : 16, z;
				if (!spitch) spitch = bw * bs;
				{
					double t0 = now_ms();
					for (z = 0; z < d; z++) dxt_decode(o->fmt, xrc_mem + src + (size_t)z * spitch * bh, spitch, w, h, (u8 *)p + (size_t)z * w * h * 4);
					dxt_ms += now_ms() - t0; dxt_px += (double)w * h * d;
				}
			} else memcpy(p, xrc_mem + src, size);
			up_bytes += bytes;
			HC(upkb, bytes / 1024.0);
			PP_OP(2);
			memset(&bc[n], 0, sizeof bc[n]);
			bc[n].bufferOffset = off;
			bc[n].imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			bc[n].imageSubresource.mipLevel = l;
			bc[n].imageSubresource.baseArrayLayer = f;
			bc[n].imageSubresource.layerCount = 1;
			bc[n].imageExtent.width = w; bc[n].imageExtent.height = h; bc[n].imageExtent.depth = d;
			n++;
			if (buf != F->ring) UP_EMIT(buf);
			xrc_gil_audio_poll();
		}
		r->dirty[f] = 0;
	}
	UP_EMIT(F->ring);
#undef UP_EMIT
}
static Res *texture_ready(Obj *o) {
	Res *r = image_of(o);
	u32 f, any = 0;
	if (!r) return 0;
	for (f = 0; f < r->layers; f++) any |= r->dirty[f];
	if (any) upload_image(o, r);
	return r;
}

/* static vertex / index buffers */
static Res *buffer_of(Obj *o) {
	Res *r = res_of(o);
	VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	VkMemoryRequirements rq;
	if (r) return r;
	r = (Res *)calloc(1, sizeof *r);
	r->is_buf = 1;
	r->size = o->size ? o->size : 4;
	bi.size = (r->size + 3) & ~3u;
	bi.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	VKC(vkCreateBuffer(vd, &bi, 0, &r->buf));
	vkGetBufferMemoryRequirements(vd, r->buf, &rq);
	r->mem = mem_alloc(rq, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 1);
	if (r->mem.block < 0) die("allocating buffer memory", VK_ERROR_OUT_OF_DEVICE_MEMORY);
	VKC(vkBindBufferMemory(vd, r->buf, blocks[r->mem.block].mem, r->mem.off));
	r->dlo = 0; r->dhi = o->mem ? r->size : 0;
	o->host = r;
	return r;
}
static Res *buffer_ready(Obj *o) {
	Res *r = buffer_of(o);
	if (r->dhi > r->dlo && o->mem) {
		u32 lo = r->dlo & ~3u, hi = (r->dhi + 3) & ~3u, n;
		void *p;
		VkDeviceSize off;
		VkBufferCopy bc;
		VkBuffer sb;
		if (hi > ((r->size + 3) & ~3u)) hi = (r->size + 3) & ~3u;
		if (lo >= hi || lo >= o->size) { r->dlo = r->dhi = 0; return r; } /* (nothing inside the buffer) */
		n = hi - lo;
		end_render();
		off = draw_alloc(n, &p, &sb); /* (in a draw: more than a quarter of the ring in a buffer of its own) */
		memcpy(p, xrc_mem + o->mem + lo, lo + n <= o->size ? n : o->size - lo);
		up_bytes += n;
		HC(upkb, n / 1024.0);
		bc.srcOffset = off; bc.dstOffset = lo; bc.size = n;
		PP_OP(3);
		if (draws_since || draw_ts == tsync || r->cp_ts == tsync || full_barriers > 0) { /* (after the draws reading it, and the last copy into it) */
			sync_need(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT); bq_go();
		}
		r->cp_ts = copy_ts = tsync;
		vkCmdCopyBuffer(cb, sb, r->buf, 1, &bc);
		bufs_written = 1; acc_st |= VK_PIPELINE_STAGE_TRANSFER_BIT; acc_wr |= VK_ACCESS_TRANSFER_WRITE_BIT;
		r->dlo = r->dhi = 0;
	}
	return r;
}
/* D3DUSAGE_DYNAMIC, D3DPOOL_SYSTEMMEM, or a static buffer the game rewrites all the time (a managed sprite batch locked
 * before every draw: uploading it whole would end the rendering each time) */
static int streamed(Obj *o) { Res *r = res_of(o); return (o->usage & 0x200) || o->pool == 2 || (r && r->hot); }

static void res_destroy(Res *r) {
	u32 k;
	if (r->is_buf) { vkDestroyBuffer(vd, r->buf, 0); mem_free(r->mem); free(r); return; }
	if (r->resolved) { res_destroy(r->resolved); r->resolved = 0; }
	if (r->up) { res_destroy(r->up); r->up = 0; } /* (its stand-in, and a depth surface's twin: theirs go with it) */
	if (r->zup) { res_destroy(r->zup); r->zup = 0; }
	for (k = 0; k < 2; k++) if (r->il_fd[k]) { res_destroy(r->il_fd[k]); r->il_fd[k] = 0; } /* (vk_il.h) */
	img_untrack(r);
	for (k = 0; k < r->layers * r->levels; k++) if (r->att[k]) vkDestroyImageView(vd, r->att[k], 0);
	free(r->att);
	if (r->semv) { for (k = 0; k < r->layers * r->levels; k++) if (r->semv[k]) vkDestroyImageView(vd, r->semv[k], 0); free(r->semv); }
	vkDestroyImageView(vd, r->view, 0);
	vkDestroyImage(vd, r->img, 0);
	mem_free(r->mem);
	free(r);
}

/* ============================================================================================ shaders */
/* mod_noat: a pixel shader's variant without the alpha test (vk_sm3.h SM3_NO_ALPHA_TEST), for the draws with the test
 * off -- a shader that may discard keeps the GPU from testing depth before it runs (most of the scene's draws) */
/* mod_nz, mod_noat_nz: the same without the oDepth write (SM3_NO_DEPTH_OUT; made for the shaders writing it) -- see zout_drop */
typedef struct {
	Sm3Info info;
	VkShaderModule mod, mod_noat, mod_nz, mod_noat_nz;
	u32 serial;                /* the pipelines': the same for the same bytecode (serial_of_hash) */
	u32 inst;                  /* this copy's own: what is learned of a draw by its shaders (the passes merged, the color
	                            * loads skipped) holds for those copies only -- keyed by the shared serial, a coverage learned
	                            * in one place skipped a battle transition's color load: bright garbage for seconds */
	unsigned long long h;      /* its bytecode's hash: the same shader in every run (the pipeline list, pl_*) */
	int bad;
	u8 fz_no;                  /* (passes merged) its draws not held back: one never merged */
	u32 fz_held, fz_fused;
	struct ShMods *sm;         /* its translation (info, the modules): shared by the copies of the same bytecode */
	VkShaderModule mod_velo;   /* (vk_velo.h) its SM3_VELOCITY variant, made when first wanted; velo_bad: it cannot be */
	u8 velo_bad;
	u8 lz;                     /* (vk_linz.h lz_kind, lz_vs) */
	u8 gl;                     /* (vk_glare.h gl_kind) */
	u8 zl;                     /* (vk_lazy.h zl_kind: its part in the depth pre-pass; 0: not looked at yet) */
} Shader;
/* The translations by bytecode: the game makes the same shader many times over -- translated once, the modules shared
 * by the copies and destroyed with the last of them. XRC_VK_SHADER_CACHE=0: each copy translated by itself. */
typedef struct ShMods {
	struct ShMods *next;       /* (the bucket's) */
	unsigned long long h;
	u32 *code, nw;             /* (its bytecode: told apart from another of the same hash) */
	Sm3Info info;
	VkShaderModule mod, mod_noat, mod_nz, mod_noat_nz;
	VkShaderModule mod_il[4];  /* (vk_il.h) the SM3_INTERLACE variants (+1 without the alpha test, +2 without oDepth), made when first wanted */
	u8 il_tried;
	struct { int flags; VkShaderModule m; } *fsv; u32 nfsv, capfsv; /* (vk_il.h field sampling: the SM3_FIELD_SAMPLERS variants, by their flags) */
	int ok;                    /* translated (else err: why not) */
	char err[256];
	Shader **users; u32 nusers, capusers;
} ShMods;
static ShMods *smt[4096];
#ifndef XRC_NO_TOOLS
/* XRC_T=MASK (tools): experiments */
static int xt(int b) { static int v = -1; if (v < 0) v = xrc_tool_env("XRC_T") ? (int)strtol(xrc_tool_env("XRC_T"), 0, 0) : 0; return v & b; }
#else
#define xt(b) 0
#endif
static int fu_dry; /* (vk_fuse.h) */
static u32 fix_w, fix_h; /* (vk_lazy.h zs_make: the half-pixel fix of a target of this size) */
static Res *tx_over[16]; static Obj *tx_overo[16]; static int tx_overs; /* (vk_lazy.h, vk_fuse.h: the images of these pixel samplers, whatever is bound; tx_overs: any) */
static Shader *ps_force; /* (passes merged) the pixel shader of the draw, not the device's */
static VkShaderModule module_ex(const u32 *code, u32 nw, int flags, const Sm3Info *same) {
	Sm3Info n2;
	char err[256];
	VkShaderModule m = VK_NULL_HANDLE;
	if (sm3_translate_ex(code, nw, &n2, err, sizeof err, flags)) {
		if (!same || n2.nwords != same->nwords || memcmp(n2.spirv, same->spirv, n2.nwords * 4)) { /* (else: the same code) */
			VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
			mi.codeSize = n2.nwords * 4;
			mi.pCode = n2.spirv;
			VKC(vkCreateShaderModule(vd, &mi, 0, &m));
			xrc_gil_audio_poll();
		}
		sm3_free(&n2);
	}
	return m;
}
static u32 shader_serial;
static void pl_shader_new(Shader *s);
static void pl_shader_gone(Shader *s);
static u32 serial_of_hash(unsigned long long h, const u32 *code, u32 nw);
static void shader_module_free(VkShaderModule m);
/* the translation of this bytecode made already (another copy's, or one made ahead), or 0 */
static ShMods *smt_find(unsigned long long h, const u32 *code, u32 nw) {
	ShMods *m;
	for (m = smt[(u32)(h ^ (h >> 32)) & 4095u]; m; m = m->next) if (m->h == h && m->nw == nw && m->code && !memcmp(m->code, code, (size_t)nw * 4)) return m;
	return 0;
}
/* a translation and its modules, made (the drawing thread, or a pipeline builder: st_*) -- in no table yet */
static ShMods *shmods_make(const u32 *code, u32 nw, unsigned long long h) {
	ShMods *m = (ShMods *)calloc(1, sizeof *m);
	if (!m) return 0;
	m->h = h; m->nw = nw;
	m->code = (u32 *)malloc((size_t)nw * 4); if (m->code) memcpy(m->code, code, (size_t)nw * 4); /* (kept: vk_il.h's variants made later from it) */
	m->ok = sm3_translate(code, nw, &m->info, m->err, sizeof m->err);
	if (m->ok) {
		VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
		mi.codeSize = m->info.nwords * 4;
		mi.pCode = m->info.spirv;
		VKC(vkCreateShaderModule(vd, &mi, 0, &m->mod));
		xrc_gil_audio_poll();
		if (m->info.ps) {
			m->mod_noat = module_ex(code, nw, SM3_NO_ALPHA_TEST, &m->info); /* (none: no test in it) */
			if (m->info.writes_depth) {
				m->mod_nz = module_ex(code, nw, SM3_NO_DEPTH_OUT, 0);
				if (m->mod_nz && m->mod_noat) m->mod_noat_nz = module_ex(code, nw, SM3_NO_DEPTH_OUT | SM3_NO_ALPHA_TEST, 0);
			}
		}
		sm3_free(&m->info);
	}
	return m;
}
/* a translation made ahead that no shader took: its modules (in no pipeline) and itself freed */
static void shmods_discard(ShMods *m) {
	if (!m) return;
	if (m->mod) vkDestroyShaderModule(vd, m->mod, 0);
	if (m->mod_noat) vkDestroyShaderModule(vd, m->mod_noat, 0);
	if (m->mod_nz) vkDestroyShaderModule(vd, m->mod_nz, 0);
	if (m->mod_noat_nz) vkDestroyShaderModule(vd, m->mod_noat_nz, 0);
	free(m->code); free(m);
}
/* s's translation: an earlier copy's of the same bytecode, or made now */
static ShMods *shader_mods(Shader *s, const u32 *code, u32 nw) {
	static int on = -1;
	ShMods *m, **b = &smt[(u32)(s->h ^ (s->h >> 32)) & 4095u];
	if (on < 0) on = !(xrc_getenv("XRC_VK_SHADER_CACHE") && !atoi(xrc_getenv("XRC_VK_SHADER_CACHE")));
	if (on) m = smt_find(s->h, code, nw);
	if (!on || !m) {
		if (!(m = shmods_make(code, nw, s->h))) die("calloc", VK_ERROR_OUT_OF_HOST_MEMORY);
		if (on) { m->next = *b; *b = m; }
	}
	if (m->nusers == m->capusers) { m->capusers = m->capusers ? m->capusers * 2 : 4; m->users = (Shader **)realloc(m->users, m->capusers * sizeof *m->users); }
	m->users[m->nusers++] = s;
	return m;
}
/* a released shader's hold on its translation: the modules destroyed with the last copy */
static void shader_mods_drop(Shader *s) {
	ShMods *m = s->sm, **b;
	u32 i;
	if (!m) return;
	s->sm = 0;
	for (i = 0; i < m->nusers; i++) if (m->users[i] == s) { m->users[i] = m->users[--m->nusers]; break; }
	if (m->nusers) return;
	for (b = &smt[(u32)(m->h ^ (m->h >> 32)) & 4095u]; *b; b = &(*b)->next) if (*b == m) { *b = m->next; break; }
	shader_module_free(m->mod); shader_module_free(m->mod_noat); shader_module_free(m->mod_nz); shader_module_free(m->mod_noat_nz);
	for (i = 0; i < 4; i++) shader_module_free(m->mod_il[i]);
	for (i = 0; i < m->nfsv; i++) shader_module_free(m->fsv[i].m);
	free(m->fsv);
	free(m->code); free(m->users); free(m);
}
/* the bytecode's hash: 64-bit, a multiply-xorshift a word (never 0) */
static unsigned long long sh_hash(const u32 *code, u32 nw) {
	unsigned long long h = 0x84222325cbf29ce4ull ^ nw;
	u32 i;
	for (i = 0; i < nw; i++) { h = (h ^ code[i]) * 0x9e3779b97f4a7c15ull; h ^= h >> 31; }
	return h ? h : 1;
}
static void st_collect(void);
static int shader_build(Shader *s, const u32 *code, u32 nw, char *err, int errlen) {
	{
		s->h = sh_hash(code, nw);
		/* (the same bytecode, the same serial: the game makes the same shader many times over, and each copy's own
		 * pipelines were made again -- the pipelines use the serials only to tell the code apart) */
		{ /* (XRC_VK_SHADER_SHARE=0: each copy its own serial, as before) */
			static int share = -1;
			if (share < 0) share = !(xrc_getenv("XRC_VK_SHADER_SHARE") && !atoi(xrc_getenv("XRC_VK_SHADER_SHARE")));
			if (share) s->serial = serial_of_hash(s->h, code, nw);
		}
	}
	s->sm = shader_mods(s, code, nw);
	if (!s->sm->ok) { snprintf(err, (size_t)errlen, "%s", s->sm->err); return 0; }
	s->info = s->sm->info; /* (its spirv freed: the metadata) */
	s->mod = s->sm->mod; s->mod_noat = s->sm->mod_noat; s->mod_nz = s->sm->mod_nz; s->mod_noat_nz = s->sm->mod_noat_nz;
	pl_shader_new(s);
	return 1;
}
static Shader *shader_of(Obj *o) {
	Shader *s = (Shader *)o->host;
	char err[256];
	if (s) return s->bad ? 0 : s;
	if (o->pre) { /* (its translation being made ahead, st_*: taken if done -- else made here as before, that one not used) */
		st_collect();
		if ((s = (Shader *)o->host)) return s->bad ? 0 : s;
		if (o->pre) { *(int *)o->pre = 1; o->pre = 0; } /* (STJob.cancel: its first field) */
	}
	s = (Shader *)calloc(1, sizeof *s);
	o->host = s;
	s->serial = s->inst = ++shader_serial;
#ifndef XRC_NO_TOOLS
	if (xrc_getenv("XRC_VK_DUMP_SH")) { /* (XRC_VK_DUMP_SH=DIR: each shader's bytecode, DIR/sh_<serial>.bin) */
		char fn[512];
		FILE *f;
		snprintf(fn, sizeof fn, "%s/sh_%u.bin", xrc_getenv("XRC_VK_DUMP_SH"), s->serial);
		if ((f = fopen(fn, "wb"))) { fwrite(xrc_mem + o->mem, 1, o->size, f); fclose(f); }
	}
#endif
	if (!shader_build(s, (const uint32_t *)(xrc_mem + o->mem), o->size / 4, err, sizeof err)) {
		xrc_log("xrc: vulkan: shader %u not translated: %s (its draws are skipped)\n", M32(o->guest + 4), err);
		s->bad = 1;
		return 0;
	}
	return s;
}

/* ============================================================================================ pipelines */
typedef struct {
	u32 vs, ps;                          /* shader serials */
	u8 topo, cull, fill, nattr, nbind, nrt, atoc, dbias;
	u8 at;                               /* the alpha test on (the pixel shader with it: Shader.mod / mod_noat) */
	u8 ms, a2c;                          /* samples (0/1: one), alpha to coverage (multisampled only) */
	u8 nz;                               /* 1: the pixel shader without its oDepth write (Shader.mod_nz) -- see zout_drop; 2: its
	                                      * interlaced variant (vk_il.h, ps_il_module) */
	u8 zt, zw, zf, st, s2;               /* depth test / write / func, stencil enable / two-sided */
	u8 sf[2][4];                         /* stencil fail zfail pass func: front, back */
	u8 be, sb, db, bo, sba, dba, boa;    /* blend */
	u8 wm[4];
	u32 rtf[4], dsf;
	struct { u8 loc, bind, fmt, pad; u16 off, pad2; } attr[16];
	struct { u16 stride; u8 slot, pad; } bind[16];
} PKey;
#define KEY_FSM(k) ((k).attr[0].pad2) /* (vk_il.h field sampling: the pixel samplers reading a field -- SM3_FIELD_SAMPLERS; in a
                                        * spare field: the key's size, the saved pipeline lists', unchanged) */
typedef struct { PKey k; VkPipeline p; u32 hash; int pending; int ahead; int tries; double again; /* (refused by the driver: pipeline_for) */ } PEnt;
static u32 w_occ = ~0u; /* (occ_count) */
static void velo_record(unsigned long long base, const PKey *k, Shader *vs, const Obj *vso, const VkBuffer *vb, const VkDeviceSize *vo, u32 used,
                        int indexed, VkBuffer ib, VkDeviceSize io, VkIndexType it, u32 nidx, u32 nv, u32 ninst, int32_t vofs, const float *pc,
                        float dbc, float dbs); /* (vk_velo.h) */
static float velo_pc[8]; static int velo_pc_ok; /* (be_draw2: this draw's push constants, for velo_record) */
/* (be_draw2: this draw's textures and constants' offsets, for velo_overlay) */
static VkDescriptorImageInfo velo_ii[20]; static u32 velo_dst[20], velo_nw; static VkDeviceSize velo_uo[2]; static Res *velo_rs[20];
static void velo_overlay(int kind, const PKey *k, Shader *vs, Shader *ps, const VkBuffer *vb, const VkDeviceSize *vo, u32 used, int indexed, VkBuffer ib,
                         VkDeviceSize io, VkIndexType it, u32 nidx, u32 nv, u32 ninst, int32_t vofs, const float *pc); /* (vk_velo.h) */ /* (ahead: queued to be made ahead, see pl_*) */
/* XRC_VK_PLAIN_SHADOWS=1 (default 0 until tested in game): the game's shadow and lighting shaders run as the
 * straight translation -- the depth pre-pass's and the shadow maps' pixel shaders keep their oDepth write (zout_drop
 * off), and a draw sampling a shadow map is never one of the half-resolution effects (fx_wanted). (2026-11-23: shadows
 * odd in places, lit objects flickering with them -- for testing against the game's own) */
static int plain_shadows(void) {
	static int on = -1;
	if (on < 0) on = xrc_getenv("XRC_VK_PLAIN_SHADOWS") && atoi(xrc_getenv("XRC_VK_PLAIN_SHADOWS"));
	return on;
}
/* The game's depth pre-pass (a 1280x720 R32F target of linear depth, and the shadow maps) has pixel shaders writing
 * oDepth: a per-pixel linear depth -- the one its vertex shader also makes the rasterized depth (z*w, so z/w is the
 * linear depth; the field's shaders seen), only interpolated correctly (the rasterized one: linearly on the screen). A shader writing depth keeps the GPU from testing depth before it runs,
 * and that pass draws ~3x over. Its depth buffer is cleared before the pass and read by nothing after it: only its
 * own draws' tests use it. For such a buffer the shaders run without the oDepth write (Res.zread: no read of the
 * buffer in the last 120 frames -- one now and then is a rendering split while the field loads) -- the tests between
 * its draws then use the rasterized depth, a close match; the color written (the linear depth sampled later) is the
 * same. XRC_VK_ZOUT_DROP=0: not done; =1 done -- by default unless XRC_VK_PLAIN_SHADOWS=1. */
static int zout_drop(void) {
	static int on = -1;
	if (on < 0) on = xrc_getenv("XRC_VK_ZOUT_DROP") ? atoi(xrc_getenv("XRC_VK_ZOUT_DROP")) != 0 : !plain_shadows();
	return on && !DBG_OFF(DBG_ZOUT);
}
/* (vk_il.h) a pixel shader's interlaced variant: v 1 without the alpha test, 2 without oDepth -- each falling back to
 * the one with it; 0: none (not translated) */
static VkShaderModule ps_il_module(const Shader *ps, int v) {
	ShMods *m = ps->sm;
	VkShaderModule *mo;
	int nz, na, fl = SM3_INTERLACE;
	if (!m || !ps->info.ps) return VK_NULL_HANDLE;
	mo = m->mod_il;
	if (!m->il_tried) {
		m->il_tried = 1;
		if (m->code && (mo[0] = module_ex(m->code, m->nw, fl, 0))) {
			if (m->mod_noat) mo[1] = module_ex(m->code, m->nw, fl | SM3_NO_ALPHA_TEST, 0);
			if (m->mod_nz) {
				mo[2] = module_ex(m->code, m->nw, fl | SM3_NO_DEPTH_OUT, 0);
				if (mo[2] && m->mod_noat_nz) mo[3] = module_ex(m->code, m->nw, fl | SM3_NO_DEPTH_OUT | SM3_NO_ALPHA_TEST, 0);
			}
		}
	}
	nz = (v & 2) && mo[2];
	na = (v & 1) && mo[nz ? 3 : 1];
	return mo[(nz ? 2 : 0) | (na ? 1 : 0)];
}
/* (vk_il.h field sampling) the variant reading fields from the pixel samplers of k's KEY_FSM; 0: none */
static VkShaderModule ps_fs_module(const Shader *ps, const PKey *k) {
	ShMods *m = ps->sm;
	int fl = SM3_FIELD_SAMPLERS(KEY_FSM(*k));
	u32 i;
	if (!m || !m->code || !ps->info.ps) return VK_NULL_HANDLE;
	if (k->nz & 2) fl |= SM3_INTERLACE;
	if ((k->nz & 1) && m->mod_nz) fl |= SM3_NO_DEPTH_OUT;
	if (!k->at && ((fl & SM3_NO_DEPTH_OUT) ? m->mod_noat_nz : m->mod_noat)) fl |= SM3_NO_ALPHA_TEST;
	for (i = 0; i < m->nfsv; i++) if (m->fsv[i].flags == fl) return m->fsv[i].m;
	if (m->nfsv == m->capfsv) {
		u32 nc = m->capfsv ? m->capfsv * 2 : 4;
		void *nb = realloc(m->fsv, nc * sizeof *m->fsv);
		if (!nb) return VK_NULL_HANDLE;
		m->fsv = nb; m->capfsv = nc;
	}
	m->fsv[m->nfsv].flags = fl; m->fsv[m->nfsv].m = module_ex(m->code, m->nw, fl, 0);
	return m->fsv[m->nfsv++].m;
}
static VkShaderModule ps_module(const Shader *ps, const PKey *k) {
	if (KEY_FSM(*k)) { VkShaderModule m = ps_fs_module(ps, k); if (m) return m; }
	if (k->nz & 2) { VkShaderModule m = ps_il_module(ps, (k->at ? 0 : 1) | (k->nz & 1 ? 2 : 0)); if (m) return m; } /* (vk_il.h: the interlaced variant) */
	if ((k->nz & 1) && ps->mod_nz) return !k->at && ps->mod_noat_nz ? ps->mod_noat_nz : ps->mod_nz;
	return !k->at && ps->mod_noat ? ps->mod_noat : ps->mod;
}
static PEnt *ptab;
static u32 pcap, pcount;
static u32 hash_key(const PKey *k) {
	/* 8 bytes a step (once a draw: the byte-wise FNV was a ~260-step multiply chain) */
	const unsigned char *p = (const unsigned char *)k;
	unsigned long long h = 0x9e3779b97f4a7c15ull, w;
	size_t i;
	for (i = 0; i + 8 <= sizeof *k; i += 8) { memcpy(&w, p + i, 8); h = (h ^ w) * 0xff51afd7ed558ccdull; h ^= h >> 29; }
	for (; i < sizeof *k; i++) h = (h ^ p[i]) * 0x100000001b3ull;
	h ^= h >> 32;
	return (u32)h ? (u32)h : 1;
}
static const VkFormat decl_fmt[17] = {
	VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT,
	VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_USCALED, VK_FORMAT_R16G16_SSCALED, VK_FORMAT_R16G16B16A16_SSCALED,
	VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R16G16_SNORM, VK_FORMAT_R16G16B16A16_SNORM, VK_FORMAT_R16G16_UNORM,
	VK_FORMAT_R16G16B16A16_UNORM, VK_FORMAT_A2B10G10R10_USCALED_PACK32, VK_FORMAT_A2B10G10R10_SNORM_PACK32,
	VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT};
/* the formats used (decl_fmt, or a substitute where the GPU cannot read decl_fmt's as vertex input: Adreno has no
 * USCALED / SSCALED, so UBYTE4, SHORT2, SHORT4 and UDEC3 are read as UNORM / SNORM and the vertex shader scales them back
 * and rounds: SM3_SPEC_SCALE in vk_sm3.h). Set by decl_formats_init; XRC_VK_NO_SCALED=1 substitutes on any GPU. */
static VkFormat decl_use[17];
static float decl_scale[17][4];
static u32 n_pipe_sub; /* (XRC_VK_LOG: pipelines made with a substitute) */
static u8 decl_sub[17];
static void decl_formats_init(void) {
	static const struct { u8 t; VkFormat f; float s[4]; } subs[] = {
		{5, VK_FORMAT_R8G8B8A8_UNORM, {255, 255, 255, 255}},              /* UBYTE4 */
		{6, VK_FORMAT_R16G16_SNORM, {32767, 32767, 1, 1}},               /* SHORT2 (z, w: the 0, 1 filled in) */
		{7, VK_FORMAT_R16G16B16A16_SNORM, {32767, 32767, 32767, 32767}}, /* SHORT4 (-32768 reads as -32767) */
		{13, VK_FORMAT_A2B10G10R10_UNORM_PACK32, {1023, 1023, 1023, 3}}, /* UDEC3 */
	};
	int force = xrc_tool_env("XRC_VK_NO_SCALED") && atoi(xrc_tool_env("XRC_VK_NO_SCALED")), i, k;
	for (i = 0; i < 17; i++) {
		VkFormatProperties fp;
		decl_use[i] = decl_fmt[i]; decl_sub[i] = 0;
		vkGetPhysicalDeviceFormatProperties(phys, decl_fmt[i], &fp);
		if (!force && (fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT)) continue;
		for (k = 0; k < (int)(sizeof subs / sizeof subs[0]); k++) if (subs[k].t == i) break;
		if (k == (int)(sizeof subs / sizeof subs[0])) {
			if (!force) fprintf(stderr, "xrc: vulkan: vertex type %d (format %d) cannot be read by this GPU\n", i, (int)decl_fmt[i]);
			continue;
		}
		decl_use[i] = subs[k].f; decl_sub[i] = 1;
		memcpy(decl_scale[i], subs[k].s, sizeof decl_scale[i]);
		if (vlog) fprintf(stderr, "xrc: vulkan: vertex type %d read as format %d, scaled in the shader\n", i, (int)subs[k].f);
	}
}
static VkBlendFactor blend_factor(u32 b, int alpha) {
	switch (b) {
	case 1: return VK_BLEND_FACTOR_ZERO;
	case 2: return VK_BLEND_FACTOR_ONE;
	case 3: return alpha ? VK_BLEND_FACTOR_SRC_ALPHA : VK_BLEND_FACTOR_SRC_COLOR;
	case 4: return alpha ? VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA : VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
	case 5: return VK_BLEND_FACTOR_SRC_ALPHA;
	case 6: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
	case 7: return VK_BLEND_FACTOR_DST_ALPHA;
	case 8: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
	case 9: return alpha ? VK_BLEND_FACTOR_DST_ALPHA : VK_BLEND_FACTOR_DST_COLOR;
	case 10: return alpha ? VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA : VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
	case 11: return alpha ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
	case 12: return VK_BLEND_FACTOR_SRC_ALPHA;              /* BOTHSRCALPHA (as source; the destination below) */
	case 13: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
	case 14: return alpha ? VK_BLEND_FACTOR_CONSTANT_ALPHA : VK_BLEND_FACTOR_CONSTANT_COLOR;
	case 15: return alpha ? VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA : VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
	default: return VK_BLEND_FACTOR_ONE;
	}
}
static VkBlendOp blend_op(u32 o) {
	switch (o) {
	case 2: return VK_BLEND_OP_SUBTRACT;
	case 3: return VK_BLEND_OP_REVERSE_SUBTRACT;
	case 4: return VK_BLEND_OP_MIN;
	case 5: return VK_BLEND_OP_MAX;
	default: return VK_BLEND_OP_ADD;
	}
}
static VkCompareOp cmp_op(u32 f) { return f >= 1 && f <= 8 ? (VkCompareOp)(f - 1) : VK_COMPARE_OP_ALWAYS; }
static VkStencilOp st_op(u32 o) { return o >= 1 && o <= 8 ? (VkStencilOp)(o - 1) : VK_STENCIL_OP_KEEP; }

static __thread int pj_on_builder; /* (a pipeline builder thread: pj_thread) */
/* miss: the pixel shader's inputs the vertex shader does not write (locations; SM3_SPEC_NOIN) */
static VkPipeline make_pipeline_m(const PKey *k, VkShaderModule vsm, VkShaderModule psm, u32 miss) {
	VkSpecializationMapEntry pse[32];
	u32 psd[32], npsp = 0;
	VkSpecializationInfo pinfo = {0, pse, 0, psd};
	VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
	VkPipelineShaderStageCreateInfo st[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
	VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
	VkVertexInputAttributeDescription at[16];
	VkVertexInputBindingDescription bd[16];
	VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
	VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
	VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
	VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
	VkPipelineDepthStencilStateCreateInfo dss = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
	VkPipelineColorBlendStateCreateInfo cbs = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
	VkPipelineColorBlendAttachmentState ba[4];
	VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
	VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
	                        VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
	                        VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_DEPTH_BIAS};
	VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
	VkFormat cf[4];
	VkSpecializationMapEntry spe[80];
	u32 spd[80], nsp = 0;
	VkSpecializationInfo sinfo;
	VkPipeline p;
	u32 i;
	VkResult r;
	st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = vsm; st[0].pName = "main";
	st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = psm; st[1].pName = "main";
	for (i = 0; i < k->nattr; i++) {
		at[i].location = k->attr[i].loc; at[i].binding = k->attr[i].bind;
		at[i].format = k->attr[i].fmt == 255 ? VK_FORMAT_R32G32B32A32_SFLOAT : decl_use[k->attr[i].fmt];
		at[i].offset = k->attr[i].off;
		if (k->attr[i].fmt != 255 && decl_sub[k->attr[i].fmt] && nsp + 5 <= 80) { /* (read through a substitute: scaled back in the shader) */
			u32 c, loc = k->attr[i].loc;
			for (c = 0; c < 4; c++) {
				spe[nsp].constantID = SM3_SPEC_SCALE + 4 * loc + c; spe[nsp].offset = nsp * 4; spe[nsp].size = 4;
				memcpy(&spd[nsp], &decl_scale[k->attr[i].fmt][c], 4); nsp++;
			}
			spe[nsp].constantID = SM3_SPEC_ROUND + loc; spe[nsp].offset = nsp * 4; spe[nsp].size = 4; spd[nsp] = 1; nsp++;
		}
	}
	if (nsp) __atomic_fetch_add(&n_pipe_sub, 1, __ATOMIC_RELAXED);
	for (i = 0; sm3_finite == 1 && i < 32; i++) if (miss >> i & 1) { pse[npsp].constantID = SM3_SPEC_NOIN + i; pse[npsp].offset = npsp * 4; pse[npsp].size = 4; psd[npsp++] = 1; }
	if (npsp) { pinfo.mapEntryCount = npsp; pinfo.dataSize = npsp * 4; st[1].pSpecializationInfo = &pinfo; }
	{ /* (tools: XRC_VK_DROP_VTYPE=N makes no pipeline that reads vertex type N -- its draws skipped, as on a GPU that cannot read it) */
		const char *e = xrc_tool_env("XRC_VK_DROP_VTYPE");
		if (e) for (i = 0; i < k->nattr; i++) if (k->attr[i].fmt == (u8)atoi(e)) return VK_NULL_HANDLE;
	}
	if (vlog >= 2) { /* (the vertex types of each new pipeline: XRC_VK_LOG=2) */
		char b[200]; int n = 0;
		for (i = 0; i < k->nattr && n < 180; i++) n += snprintf(b + n, sizeof b - (size_t)n, " v%u:%u", k->attr[i].loc, k->attr[i].fmt);
		fprintf(stderr, "xrc: vulkan: pipeline vertex types%s\n", n ? b : " (none)");
	}
	if (nsp) { sinfo.mapEntryCount = nsp; sinfo.pMapEntries = spe; sinfo.dataSize = nsp * 4; sinfo.pData = spd; st[0].pSpecializationInfo = &sinfo; }
	for (i = 0; i < k->nbind; i++) { bd[i].binding = k->bind[i].slot; bd[i].stride = k->bind[i].stride; bd[i].inputRate = k->bind[i].pad ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX; }
	vi.vertexAttributeDescriptionCount = k->nattr; vi.pVertexAttributeDescriptions = at;
	vi.vertexBindingDescriptionCount = k->nbind; vi.pVertexBindingDescriptions = bd;
	ia.topology = (VkPrimitiveTopology)k->topo;
	vp.viewportCount = 1; vp.scissorCount = 1;
	rs.polygonMode = k->fill == 1 && have_fill_nonsolid ? VK_POLYGON_MODE_POINT : k->fill == 2 && have_fill_nonsolid ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
	rs.cullMode = k->cull == 2 ? VK_CULL_MODE_FRONT_BIT : k->cull == 3 ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
	rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
	rs.depthBiasEnable = k->dbias;
	rs.lineWidth = 1.0f;
	ms.rasterizationSamples = (VkSampleCountFlagBits)(k->ms > 1 ? k->ms : 1);
	ms.alphaToCoverageEnable = k->a2c; /* (one sample: alpha to coverage is done as an alpha test, see draw) */
	dss.depthTestEnable = k->zt;
	dss.depthWriteEnable = k->zw;
	dss.depthCompareOp = cmp_op(k->zf);
	dss.stencilTestEnable = k->st;
	dss.front.failOp = st_op(k->sf[0][0]); dss.front.depthFailOp = st_op(k->sf[0][1]); dss.front.passOp = st_op(k->sf[0][2]); dss.front.compareOp = cmp_op(k->sf[0][3]);
	dss.back.failOp = st_op(k->sf[1][0]); dss.back.depthFailOp = st_op(k->sf[1][1]); dss.back.passOp = st_op(k->sf[1][2]); dss.back.compareOp = cmp_op(k->sf[1][3]);
	for (i = 0; i < k->nrt; i++) {
		memset(&ba[i], 0, sizeof ba[i]);
		/* (be bit 0: D3D blending on; bits 4 + i: target i's format cannot blend. Without independentBlend every
		 * attachment's state must be the same: D3D9 blends all its targets alike, so blending on all of them, or off
		 * on all of them when one cannot -- never on a format that cannot) */
		ba[i].blendEnable = (k->be & 1) && !(k->be & (have_independent_blend ? 1u << (4 + i) : 0xf0u & ((1u << (4 + k->nrt)) - 1))) ? 1 : 0;
		ba[i].srcColorBlendFactor = blend_factor(k->sb, 0);
		ba[i].dstColorBlendFactor = k->sb == 12 ? VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA : k->sb == 13 ? VK_BLEND_FACTOR_SRC_ALPHA : blend_factor(k->db, 0);
		ba[i].colorBlendOp = blend_op(k->bo);
		ba[i].srcAlphaBlendFactor = blend_factor(k->sba, 1);
		ba[i].dstAlphaBlendFactor = k->sba == 12 ? VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA : k->sba == 13 ? VK_BLEND_FACTOR_SRC_ALPHA : blend_factor(k->dba, 1);
		ba[i].alphaBlendOp = blend_op(k->boa);
		ba[i].colorWriteMask = have_independent_blend ? k->wm[i] : k->wm[0];
		cf[i] = (VkFormat)k->rtf[i];
	}
	cbs.attachmentCount = k->nrt; cbs.pAttachments = ba;
	dy.dynamicStateCount = sizeof dyn / sizeof dyn[0]; dy.pDynamicStates = dyn;
	ri.colorAttachmentCount = k->nrt; ri.pColorAttachmentFormats = cf;
	ri.depthAttachmentFormat = (VkFormat)k->dsf;
	ri.stencilAttachmentFormat = k->dsf == VK_FORMAT_D24_UNORM_S8_UINT || k->dsf == VK_FORMAT_D32_SFLOAT_S8_UINT || k->dsf == VK_FORMAT_D16_UNORM_S8_UINT ? (VkFormat)k->dsf : VK_FORMAT_UNDEFINED;
	gi.pNext = &ri;
	gi.stageCount = 2; gi.pStages = st;
	gi.pVertexInputState = &vi; gi.pInputAssemblyState = &ia; gi.pViewportState = &vp; gi.pRasterizationState = &rs;
	gi.pMultisampleState = &ms; gi.pDepthStencilState = &dss; gi.pColorBlendState = &cbs; gi.pDynamicState = &dy;
	gi.layout = playout;
	xrc_gil_audio_poll();
	r = vkCreateGraphicsPipelines(vd, pj_on_builder ? pcache : VK_NULL_HANDLE, 1, &gi, 0, &p); /* (the main thread's own -- blits: never through the cache, whose lock a builder holds while it compiles) */
	xrc_gil_audio_poll();
#ifndef XRC_NO_TOOLS
	{ /* XRC_VK_FAIL_PIPES=N (tools): every Nth pipeline refused the first time, as a driver out of memory does */
		static int nth = -1; static unsigned c; const char *e;
		if (nth < 0) { e = xrc_tool_env("XRC_VK_FAIL_PIPES"); nth = e ? atoi(e) : 0; }
		if (nth > 0 && r >= 0 && pj_on_builder && __atomic_add_fetch(&c, 1, __ATOMIC_RELAXED) % (unsigned)nth == 0) { p = VK_NULL_HANDLE; r = VK_ERROR_OUT_OF_DEVICE_MEMORY; }
	}
#endif
	if (r != VK_SUCCESS) { /* (asked again later: pipeline_for) */
		static volatile unsigned nfail;
		if (__atomic_fetch_add(&nfail, 1, __ATOMIC_RELAXED) < 12u) xrc_log("xrc: vulkan: the driver refused a pipeline of the game's (%d; shaders %u / %u): asked again later\n", (int)r, k->vs, k->ps);
		return VK_NULL_HANDLE;
	}
	return p;
}
static VkPipeline make_pipeline(const PKey *k, VkShaderModule vsm, VkShaderModule psm) { return make_pipeline_m(k, vsm, psm, 0); }
/* the pipeline cache file (XRC_VK_PCACHE) */
static const char *pc_path(void) {
	const char *e = xrc_getenv("XRC_VK_PCACHE");
	if (e && (!*e || !strcmp(e, "-"))) return 0;
	return e ? e : "vk_pipelines.bin";
}
/* its contents when they are this driver's and GPU's (the header: length, version 1, vendor, device, cache UUID) */
static void *pc_load(size_t *n) {
	const char *path = pc_path();
	FILE *f;
	unsigned char *d = 0;
	long len;
	u32 h[4];
	*n = 0;
	if (!path || !(f = fopen(path, "rb"))) return 0;
	if (fseek(f, 0, SEEK_END) == 0 && (len = ftell(f)) >= 32 && fseek(f, 0, SEEK_SET) == 0 && (d = (unsigned char *)malloc((size_t)len)) != 0
	    && fread(d, 1, (size_t)len, f) == (size_t)len) {
		memcpy(h, d, 16);
		if (h[0] >= 32 && h[1] == VK_PIPELINE_CACHE_HEADER_VERSION_ONE && h[2] == props.vendorID && h[3] == props.deviceID
		    && !memcmp(d + 16, props.pipelineCacheUUID, VK_UUID_SIZE)) *n = (size_t)len;
		else LOG("xrc: vulkan: %s is another driver's or GPU's pipeline cache: not used\n", path);
	}
	fclose(f);
	if (!*n) { free(d); d = 0; }
	return d;
}
typedef struct { void *d; size_t n; } PcSave;
static void pc_write(PcSave *w);
static void *pc_writer(void *arg) {
#if !defined(_WIN32) && !defined(XRC_NO_TOOLS)
	xrc_thread_name("vk-pcache");
#endif
#ifdef __ANDROID__
	xrc_android_pipe_thread(); /* (its lock holds the builders: beside them) */
#endif
	pc_write((PcSave *)arg);
	return 0;
}
static void pc_write(PcSave *w) {
	const char *path = pc_path();
	char tmp[1024];
	FILE *f;
	/* the cache's contents, here and not on the main thread: serializing it (megabytes) and the checksum took
	 * several ms of a frame (a hiccup in the profile: pc_maybe_save in Present). The cache is internally synchronized:
	 * the builders may add to it meanwhile */
	if (vkGetPipelineCacheData(vd, pcache, &w->n, 0) != VK_SUCCESS || !w->n || !(w->d = malloc(w->n))
	    || vkGetPipelineCacheData(vd, pcache, &w->n, w->d) < 0) goto done;
	{ /* unchanged (the new pipelines were all in the cache already): not written again (one writer at a time: pc_saving) */
		static size_t last_n;
		static u32 last_sum;
		u32 sum = 2166136261u;
		size_t i;
		for (i = 0; i < w->n; i++) sum = (sum ^ ((unsigned char *)w->d)[i]) * 16777619u;
		if (w->n == last_n && sum == last_sum) goto done;
		last_n = w->n; last_sum = sum;
	}
	snprintf(tmp, sizeof tmp, "%s.tmp", path);
	if ((f = fopen(tmp, "wb")) != 0) {
		int ok = fwrite(w->d, 1, w->n, f) == w->n;
		ok = fclose(f) == 0 && ok;
#ifdef _WIN32
		if (ok) ok = MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING) != 0;
#else
		if (ok) ok = rename(tmp, path) == 0;
#endif
		if (!ok) { fprintf(stderr, "xrc: vulkan: cannot write the pipeline cache %s\n", path); remove(tmp); }
		else LOG("xrc: vulkan: pipeline cache saved (%zu KB)\n", w->n / 1024);
	}
done:
	free(w->d); free(w);
	__atomic_store_n(&pc_saving, 0, __ATOMIC_RELEASE);
}
/* once per frame: the cache saved when pipelines were made and none for PC_QUIET ms (not in the middle of a burst) --
 * or PC_MAX_WAIT ms after the first of them, in a stream that never pauses (2026-12-16: a long area's pipelines were
 * on disk only once the player stood still) */
#define PC_QUIET 3000.0
#define PC_MAX_WAIT 60000.0
static double pc_first_ms; /* (the first frame that saw new pipelines since the last save) */
static void pc_maybe_save(void) {
	PcSave *w;
	pthread_t t;
	double now;
	if (!pc_new_ms || !pc_path() || __atomic_load_n(&pc_saving, __ATOMIC_ACQUIRE)) return;
	now = now_ms();
	if (!pc_first_ms) pc_first_ms = now;
	if (now - pc_new_ms < PC_QUIET && now - pc_first_ms < PC_MAX_WAIT) return;
	pc_new_ms = 0; pc_first_ms = 0;
	w = (PcSave *)calloc(1, sizeof *w); /* (filled by the writer) */
	pc_saving = 1;
	if (xrc_thread_big(&t, pc_writer, w) != 0) { pc_saving = 0; free(w->d); free(w); return; }
	pthread_detach(t);
}
/* at exit (atexit: xrc_exit_now's, any way the game ends but a crash): the pipelines made since the last save written
 * here and now -- before, those of the last seconds (PC_QUIET) were made again by the driver in the next run, a hitch
 * each where the previous one had ended. A save under way finished first (up to 3 s) */
static void pc_exit_save(void) {
	PcSave *w;
	int i;
	if (!pcache || !pc_path()) return;
	for (i = 0; i < 300 && __atomic_load_n(&pc_saving, __ATOMIC_ACQUIRE); i++) {
#ifdef _WIN32
		Sleep(10);
#else
		usleep(10000);
#endif
	}
	if (!pc_new_ms || __atomic_load_n(&pc_saving, __ATOMIC_ACQUIRE)) return;
	pc_new_ms = 0;
	if (!(w = (PcSave *)calloc(1, sizeof *w))) return;
	pc_saving = 1;
	LOG("xrc: vulkan: pipeline cache: the game is ending, the new pipelines saved\n");
	pc_write(w);
}
/* the pipeline builder: a thread makes the pipelines (vkCreateGraphicsPipelines, through the cache: compiling, and the
 * driver putting the code in GPU memory -- milliseconds even on a cache hit) while the game goes on; a draw whose
 * pipeline is not made yet is skipped (a frame or two). The table (ptab) is the main thread's: made pipelines come back
 * on the done list and are put in at the next lookup. Shader modules a queued job uses are destroyed only once the
 * queue is empty (dead_mods). XRC_VK_SYNC_PIPELINES=1: made in the draw instead (as before).
 * XRC_VK_PIPE_THREADS=N: N builders taking jobs from the one queue (default half the CPU threads, 1 to 8: the
 * launcher's Pipeline Build Threads "Best". Measured 2026-11-18 from an empty cache on the user's Ryzen, 3 builders
 * skipped no fewer draws than 1 -- each pipeline is made within the frame that first needs it -- so more mostly help
 * slower CPUs; idle builders cost nothing). make_pipeline uses only its locals, and the pipeline cache is internally synchronized (no
 * EXTERNALLY_SYNCHRONIZED flag), so they need nothing else; pj_pending is the main thread's alone. */
/* The main thread never waits for a builder (2026-11-28: on phones the game's one core must never stall behind the
 * builders' cores -- a builder preempted while holding the queue's lock held the main thread with it). The main thread
 * pushes its jobs onto lock-free stacks (pj_in: for a draw, pj_lin: made ahead, pj_urg: an ahead job a draw needs now,
 * by key), wakes a builder with a semaphore post (one per job; never blocks), and takes the made pipelines back with one
 * exchange of pj_done. pj_lock is the builders' alone, over their FIFO queues (pj_head for draws first, then pj_lhead). */
typedef struct PJob { PKey k; u32 hash, miss; VkShaderModule vm, pm; VkPipeline p; void *gci; struct PJob *next; } PJob;
/* (2026-12-20, user: nothing that can stall the main thread) a pipeline of the renderer's own passes with their own
 * create info -- TAA / the motion vectors, HDR, interlacing: pipe_own -- made by a builder from a whole copy of it. The
 * shape those passes use: 2 stages (no specialization), no vertex input, up to 4 colour attachments, up to 4 dynamic
 * states, dynamic rendering's formats (vk_rpemu.h's render passes made from them as for any pipeline). */
typedef struct GciCopy {
	VkGraphicsPipelineCreateInfo gi;
	VkPipelineShaderStageCreateInfo st[2];
	VkPipelineVertexInputStateCreateInfo vi;
	VkPipelineInputAssemblyStateCreateInfo ia;
	VkPipelineViewportStateCreateInfo vp;
	VkPipelineRasterizationStateCreateInfo rs;
	VkPipelineMultisampleStateCreateInfo ms;
	VkPipelineDepthStencilStateCreateInfo dss;
	VkPipelineColorBlendStateCreateInfo cbs;
	VkPipelineColorBlendAttachmentState ba[4];
	VkPipelineDynamicStateCreateInfo ds;
	VkDynamicState dyn[4];
	VkPipelineRenderingCreateInfo ri;
	VkFormat fmts[4];
} GciCopy;
static void *pj_next_gci; /* (pipe_own -> pj_queue_m: the next job's create info) */
static GciCopy *gci_copy(const VkGraphicsPipelineCreateInfo *gi) {
	const VkPipelineRenderingCreateInfo *ri = (const VkPipelineRenderingCreateInfo *)gi->pNext;
	GciCopy *c;
	u32 k;
	if (gi->stageCount > 2 || gi->renderPass || gi->pTessellationState || !ri || ri->sType != VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO ||
	    ri->pNext || ri->colorAttachmentCount > 4 || !gi->pVertexInputState || gi->pVertexInputState->pNext ||
	    gi->pVertexInputState->vertexBindingDescriptionCount || gi->pVertexInputState->vertexAttributeDescriptionCount ||
	    !gi->pInputAssemblyState || gi->pInputAssemblyState->pNext || !gi->pViewportState || gi->pViewportState->pNext ||
	    gi->pViewportState->pViewports || gi->pViewportState->pScissors || !gi->pRasterizationState || gi->pRasterizationState->pNext ||
	    !gi->pMultisampleState || gi->pMultisampleState->pNext || gi->pMultisampleState->pSampleMask ||
	    (gi->pDepthStencilState && gi->pDepthStencilState->pNext) || !gi->pColorBlendState || gi->pColorBlendState->pNext ||
	    gi->pColorBlendState->attachmentCount > 4 || (gi->pDynamicState && (gi->pDynamicState->pNext || gi->pDynamicState->dynamicStateCount > 4)))
		return 0;
	for (k = 0; k < gi->stageCount; k++) if (gi->pStages[k].pNext || gi->pStages[k].pSpecializationInfo) return 0;
	if (!(c = (GciCopy *)calloc(1, sizeof *c))) return 0;
	c->gi = *gi;
	for (k = 0; k < gi->stageCount; k++) c->st[k] = gi->pStages[k]; /* (pName: the passes' "main", a literal) */
	c->gi.pStages = c->st;
	c->vi = *gi->pVertexInputState; c->gi.pVertexInputState = &c->vi;
	c->ia = *gi->pInputAssemblyState; c->gi.pInputAssemblyState = &c->ia;
	c->vp = *gi->pViewportState; c->gi.pViewportState = &c->vp;
	c->rs = *gi->pRasterizationState; c->gi.pRasterizationState = &c->rs;
	c->ms = *gi->pMultisampleState; c->gi.pMultisampleState = &c->ms;
	if (gi->pDepthStencilState) { c->dss = *gi->pDepthStencilState; c->gi.pDepthStencilState = &c->dss; }
	c->cbs = *gi->pColorBlendState;
	for (k = 0; k < c->cbs.attachmentCount; k++) c->ba[k] = gi->pColorBlendState->pAttachments[k];
	c->cbs.pAttachments = c->ba; c->gi.pColorBlendState = &c->cbs;
	if (gi->pDynamicState) {
		c->ds = *gi->pDynamicState;
		for (k = 0; k < c->ds.dynamicStateCount; k++) c->dyn[k] = gi->pDynamicState->pDynamicStates[k];
		c->ds.pDynamicStates = c->dyn; c->gi.pDynamicState = &c->ds;
	}
	c->ri = *ri;
	for (k = 0; k < ri->colorAttachmentCount; k++) c->fmts[k] = ri->pColorAttachmentFormats[k];
	c->ri.pColorAttachmentFormats = c->fmts; c->gi.pNext = &c->ri;
	return c;
}
static volatile unsigned pj_slowest_ms;
/* (a builder) the pipeline of a copied create info; the copy freed */
static VkPipeline gci_make(void *v) {
	GciCopy *c = (GciCopy *)v;
	VkPipeline p = VK_NULL_HANDLE;
	xrc_gil_audio_poll();
	{ /* (a driver that refuses a pipeline leaves its draws out for good, a slow one for as long as it takes: both in the player's log --
	   * 2026-12-23, a Windows on ARM report of effects that sometimes do not show) */
		static volatile unsigned nfail;
		unsigned long long t = xrc_now_us();
		VkResult r = vkCreateGraphicsPipelines(vd, pcache, 1, &c->gi, 0, &p);
		unsigned ms = (unsigned)((xrc_now_us() - t) / 1000u), was = __atomic_load_n(&pj_slowest_ms, __ATOMIC_RELAXED);
		if (r != VK_SUCCESS) {
			p = VK_NULL_HANDLE;
			if (__atomic_fetch_add(&nfail, 1, __ATOMIC_RELAXED) < 8u) xrc_log("xrc: vulkan: the driver refused a pipeline (%d): what it draws stays missing\n", (int)r);
		}
		while (ms > was && !__atomic_compare_exchange_n(&pj_slowest_ms, &was, ms, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
	}
	xrc_gil_audio_poll();
	free(c);
	return p;
}
/* (once a minute, only when draws were left out meanwhile) */
static void pj_skip_log(unsigned long long skipped) {
	static unsigned long long next, last;
	unsigned long long now = xrc_now_us();
	if (now < next) return;
	if (next && skipped > last + 100u) xrc_log("xrc: vulkan: %llu draws left out in the last minute, their pipelines still being made (the slowest took %u ms)\n", skipped - last, __atomic_exchange_n(&pj_slowest_ms, 0u, __ATOMIC_RELAXED));
	last = skipped; next = now + 60000000ull;
}
typedef struct PUrg { PKey k; u32 hash; struct PUrg *next; } PUrg;
#ifdef __APPLE__
#include <dispatch/dispatch.h>
static dispatch_semaphore_t pj_sem;
static void pj_sem_init(void) { pj_sem = dispatch_semaphore_create(0); }
static void pj_post(void) { dispatch_semaphore_signal(pj_sem); }
static void pj_wait(void) { dispatch_semaphore_wait(pj_sem, DISPATCH_TIME_FOREVER); }
#else
#include <semaphore.h>
static sem_t pj_sem;
static void pj_sem_init(void) { sem_init(&pj_sem, 0, 0); }
static void pj_post(void) { sem_post(&pj_sem); }
static void pj_wait(void) { while (sem_wait(&pj_sem) != 0) {} } /* (EINTR) */
#endif
static pthread_mutex_t pj_lock = PTHREAD_MUTEX_INITIALIZER;
static PJob *pj_in, *pj_lin, *pj_done;      /* (lock-free stacks, newest first) */
/* (2026-12-21) a shader's translation made ahead: the game made the shader (be_created -- mostly while it loads), a
 * builder translates it (between the draws' pipelines and the ahead ones), and the drawing thread takes it (st_collect:
 * a frame's start, or the shader's first draw) -- the shader made then, so the listed pipelines it completes go to the
 * builders before any draw asks for them. Without it the shader was translated at its first draw: its listed pipelines
 * started only then, and that draw and the next few were skipped. cancel: its object released, or its first draw came
 * first (translated there as before) -- the result is not used. */
typedef struct STJob { int cancel; Obj *o; u32 *code, nw; unsigned long long h; ShMods *m; struct STJob *next; } STJob;
static STJob *st_in, *st_head, *st_tail, *st_done;
static unsigned long long st_sent, st_used, st_wasted;
static void st_push(STJob **s, STJob *t) {
	STJob *o = __atomic_load_n(s, __ATOMIC_RELAXED);
	do t->next = o; while (!__atomic_compare_exchange_n(s, &o, t, 1, __ATOMIC_RELEASE, __ATOMIC_RELAXED));
}
static PUrg *pj_urg;
static PJob *pj_head, *pj_tail, *pj_lhead, *pj_ltail; /* (the builders' queues, under pj_lock) */
static int pj_started, pj_sync = -1;
static volatile int pj_pending;             /* queued or being made, not yet put in the table (the main thread's) */
static unsigned long long n_pipe_waits;      /* draws skipped while their pipeline was being made */
static unsigned n_pipe_async;
static VkShaderModule *dead_mods; static u32 ndead_mods, capdead_mods;
static void pj_push(PJob **s, PJob *j) {
	PJob *o = __atomic_load_n(s, __ATOMIC_RELAXED);
	do j->next = o; while (!__atomic_compare_exchange_n(s, &o, j, 1, __ATOMIC_RELEASE, __ATOMIC_RELAXED));
}
/* (under pj_lock) a stack taken whole (newest first) to the end of a queue, oldest first */
static void pj_append(PJob *s, PJob **h, PJob **t) {
	PJob *r = 0, *last = s;
	if (!s) return;
	while (s) { PJob *n = s->next; s->next = r; r = s; s = n; }
	if (*t) (*t)->next = r; else *h = r;
	*t = last;
}
static void *pj_thread(void *arg) {
#if !defined(_WIN32) && !defined(XRC_NO_TOOLS)
	xrc_thread_name("vk-pipelines");
#endif
#ifdef __ANDROID__
	xrc_android_pipe_thread();
#endif
	(void)arg;
	pj_on_builder = 1;
	for (;;) {
		PJob *j = 0;
		STJob *t = 0;
		PUrg *u;
		pj_wait();
		pthread_mutex_lock(&pj_lock);
		pj_append(__atomic_exchange_n(&pj_in, (PJob *)0, __ATOMIC_ACQUIRE), &pj_head, &pj_tail);
		pj_append(__atomic_exchange_n(&pj_lin, (PJob *)0, __ATOMIC_ACQUIRE), &pj_lhead, &pj_ltail);
		{ /* (translations made ahead: oldest first) */
			STJob *r = 0, *x = __atomic_exchange_n(&st_in, (STJob *)0, __ATOMIC_ACQUIRE), *last = x;
			while (x) { STJob *n = x->next; x->next = r; r = x; x = n; }
			if (r) { if (st_tail) st_tail->next = r; else st_head = r; st_tail = last; }
		}
		for (u = __atomic_exchange_n(&pj_urg, (PUrg *)0, __ATOMIC_ACQUIRE); u;) { /* (ahead jobs a draw waits for: to the front) */
			PUrg *n = u->next;
			PJob **pp, *prev = 0;
			for (pp = &pj_lhead; *pp; prev = *pp, pp = &(*pp)->next)
				if ((*pp)->hash == u->hash && xrc_memeq(&(*pp)->k, &u->k, sizeof u->k)) {
					PJob *x = *pp;
					*pp = x->next;
					if (pj_ltail == x) pj_ltail = prev;
					x->next = pj_head;
					pj_head = x;
					if (!pj_tail) pj_tail = x;
					break;
				}
			free(u);
			u = n;
		}
		if (pj_head) { j = pj_head; pj_head = j->next; if (!pj_head) pj_tail = 0; }
		else if (st_head) { t = st_head; st_head = t->next; if (!st_head) st_tail = 0; }
		else if (pj_lhead) { j = pj_lhead; pj_lhead = j->next; if (!pj_lhead) pj_ltail = 0; }
		pthread_mutex_unlock(&pj_lock);
		if (t) { t->m = shmods_make(t->code, t->nw, t->h); free(t->code); t->code = 0; st_push(&st_done, t); continue; }
		if (!j) continue; /* (a post per job: not reached) */
		j->p = j->gci ? gci_make(j->gci) : make_pipeline_m(&j->k, j->vm, j->pm, j->miss);
		pj_push(&pj_done, j);
	}
	return 0;
}
/* the builders: XRC_VK_PIPE_THREADS (1..16), else half the CPU threads, 1 to 8 (the launcher's Best); Android: one per background core
 * whatever XRC_VK_PIPE_THREADS says (xrc_android.c ca_decide: the 2 cores after the main thread's and the game threads' -- 2026-11-30) */
static int pj_threads(void) {
#ifdef __ANDROID__
	return xrc_android_pipe_cores();
#else
	const char *e = xrc_getenv("XRC_VK_PIPE_THREADS");
	int n;
#ifdef _WIN32
	SYSTEM_INFO si;
	GetSystemInfo(&si);
	n = (int)si.dwNumberOfProcessors;
#else
	n = (int)sysconf(_SC_NPROCESSORS_ONLN);
#endif
	if (e && atoi(e) > 0) return atoi(e) > 16 ? 16 : atoi(e);
	n /= 2;
	return n < 1 ? 1 : n > 8 ? 8 : n;
#endif
}
static PEnt *ptab_find(const PKey *k, u32 h) {
	u32 i;
	for (i = h & (pcap - 1); ptab[i].hash; i = (i + 1) & (pcap - 1))
		if (ptab[i].hash == h && xrc_memeq(&ptab[i].k, k, sizeof *k)) return &ptab[i];
	return 0;
}
static double pw_burst; /* (pj_await: the time waited since the builders' queue was last empty) */
/* the made pipelines put in the table (one exchange: never a lock); the deferred shader modules destroyed once nothing is queued */
static void pj_collect(void) {
	PJob *d;
	if (!__atomic_load_n(&pj_done, __ATOMIC_ACQUIRE) && (pj_pending || !ndead_mods)) return;
	d = __atomic_exchange_n(&pj_done, (PJob *)0, __ATOMIC_ACQUIRE);
	while (d) {
		PJob *n = d->next;
		PEnt *e = ptab_find(&d->k, d->hash);
		if (e) {
			if (d->p && e->tries && !e->p) { static int said; if (said++ < 12) xrc_log("xrc: vulkan: a pipeline refused before is made now (try %d)\n", e->tries + 1); }
			e->p = d->p; e->pending = 0; e->ahead = 0;
		}
		pj_pending--;
		if (!pj_pending) pw_burst = 0; /* (the burst over: pj_await may wait again) */
		pc_new_ms = now_ms();
		free(d);
		d = n;
	}
	if (!pj_pending && ndead_mods) {
		u32 k;
		for (k = 0; k < ndead_mods; k++) vkDestroyShaderModule(vd, dead_mods[k], 0);
		ndead_mods = 0;
	}
}
/* a released shader's module: destroyed now, or once the queued pipelines that may use it are made */
static void shader_module_free(VkShaderModule m) {
	if (!m) return;
	if (!pj_pending) { vkDestroyShaderModule(vd, m, 0); return; }
	if (ndead_mods == capdead_mods) { capdead_mods = capdead_mods ? capdead_mods * 2 : 64; dead_mods = (VkShaderModule *)realloc(dead_mods, capdead_mods * sizeof *dead_mods); }
	dead_mods[ndead_mods++] = m;
}
static void pl_record(const PKey *k, const Shader *vs, const Shader *ps);
/* room in the table for one more */
static void ptab_room(void) {
	if (pcount * 2 >= pcap) { /* grow (rehash) */
		u32 nc = pcap ? pcap * 2 : 1024, j;
		PEnt *nt = (PEnt *)calloc(nc, sizeof(PEnt));
		for (j = 0; j < pcap; j++) if (ptab[j].hash) {
			u32 x = ptab[j].hash & (nc - 1);
			while (nt[x].hash) x = (x + 1) & (nc - 1);
			nt[x] = ptab[j];
		}
		free(ptab);
		ptab = nt; pcap = nc;
	}
}
static void pj_start(void) {
	if (!pj_started) {
		int n = pj_threads(), b;
		pj_sem_init();
		for (b = 0; b < n; b++) {
			pthread_t t;
			if (xrc_thread_big(&t, pj_thread, 0) != 0) { if (!b) die("starting the pipeline builder", VK_ERROR_INITIALIZATION_FAILED); break; }
			pthread_detach(t);
		}
		LOG("xrc: vulkan: %d pipeline builder thread%s\n", b, b == 1 ? "" : "s");
		pj_started = 1;
	}
}
/* a job for the builders: k in the table, pending (slot i, not yet in the table) */
static void pj_queue_m(const PKey *k, u32 h, u32 i, VkShaderModule vm, VkShaderModule pm, int ahead);
static u32 pj_next_miss; /* (pj_queue -> pj_queue_m) */
static void pj_queue(const PKey *k, u32 h, u32 i, Shader *vs, Shader *ps, int ahead) { pj_next_miss = ps->info.io & ~vs->info.io; pj_queue_m(k, h, i, vs->mod, ps_module(ps, k), ahead); }
static void pj_queue_m(const PKey *k, u32 h, u32 i, VkShaderModule vm, VkShaderModule pm, int ahead) {
	PJob *j = (PJob *)calloc(1, sizeof *j);
	pj_start();
	j->k = *k; j->hash = h; j->vm = vm; j->pm = pm;
	j->miss = pj_next_miss; pj_next_miss = 0;
#ifndef XRC_NO_TOOLS
	if (vlog && j->miss) fprintf(stderr, "xrc: vulkan: pixel shader %u reads locations %x that vertex shader %u does not write\n", k->ps, j->miss, k->vs);
#endif
	j->gci = pj_next_gci; pj_next_gci = 0; /* (pipe_own's: its create info) */
	ptab[i].p = VK_NULL_HANDLE;
	ptab[i].pending = 1;
	ptab[i].ahead = ahead;
	pj_pending++;
	n_pipe_async++;
	HC(npipe, 1);
	pj_push(ahead ? &pj_lin : &pj_in, j);
	pj_post();
}
/* (each frame: nothing left to give -- every job is pushed at once) */
static void pj_flush(void) { st_collect(); } /* (a frame's start: the translations made ahead taken) */
static int pipe_not_ready; /* (pipe_own: the last pass pipeline asked for is being made -- not a failure; its pass waits) */
/* A pass's pipeline (its create info gi: TAA, HDR, interlacing) made by the builders, never in the frame (2026-12-20).
 * 1: made, *p (0: it failed); 0: being made -- asked for now the first time, pipe_not_ready set: the pass is skipped (or
 * done another way) this frame. id, a, b: which one (the key's shader serials, which the game's never reach; formats) */
static int pipe_own(const VkGraphicsPipelineCreateInfo *gi, u32 id, u32 a, u32 b, VkPipeline *p) {
	PKey k;
	u32 h, i;
	PEnt *e;
	*p = VK_NULL_HANDLE;
	memset(&k, 0, sizeof k);
	k.vs = k.ps = 0xfff00000u | id;
	k.rtf[0] = a; k.rtf[1] = b;
	h = hash_key(&k);
	ptab_room();
	pj_collect();
	if ((e = ptab_find(&k, h)) != 0) {
		if (e->pending) { pipe_not_ready = 1; return 0; }
		*p = e->p;
		return 1;
	}
	for (i = h & (pcap - 1); ptab[i].hash; i = (i + 1) & (pcap - 1)) {}
	ptab[i].k = k;
	ptab[i].hash = h;
	pcount++;
	if (!(pj_next_gci = gci_copy(gi))) { /* (not a shape the copy takes: failed -- the pass's other way, for good) */
		xrc_log("xrc: vulkan: a pass's pipeline (%x) cannot be made by the builders: its pass off\n", id);
		ptab[i].p = VK_NULL_HANDLE; ptab[i].pending = 0; ptab[i].ahead = 0;
		return 1;
	}
	pj_queue_m(&k, h, i, VK_NULL_HANDLE, VK_NULL_HANDLE, 0);
	pipe_not_ready = 1;
	return 0;
}
/* The renderer's own pipelines (the blits: copies, FXAA / picture adjust, the half-resolution effects' composite, the
 * overlays; the depth halving) made by the builders as the game's are, never in the frame (2026-12-20, user: nothing
 * that can stall the main thread -- a pipeline not made yet means its pass is skipped or done another way meanwhile:
 * blit_draw's callers blit with vkCmdBlitImage, the effects stay at full resolution, an overlay waits a frame). id: which
 * one (in the key's shader serials, which the game's never reach). 0 until made (or if it failed: the other way then). */
static VkPipeline pipe_async(PKey *k, VkShaderModule vm, VkShaderModule pm, u32 id) {
	u32 h, i;
	PEnt *e;
	k->vs = k->ps = 0xfff00000u | id;
	h = hash_key(k);
	ptab_room();
	pj_collect();
	pipe_not_ready = 0;
	if ((e = ptab_find(k, h)) != 0) { pipe_not_ready = e->pending; return e->pending ? VK_NULL_HANDLE : e->p; }
	for (i = h & (pcap - 1); ptab[i].hash; i = (i + 1) & (pcap - 1)) {}
	ptab[i].k = *k;
	ptab[i].hash = h;
	pcount++;
	pj_queue_m(k, h, i, vm, pm, 0);
	pipe_not_ready = 1; /* (being made: blit_pipe's callers tell it from a failure -- DLSS / FSR, 2026-12-21) */
	return VK_NULL_HANDLE;
}
/* A draw whose pipeline is being made WAITS for it (12-13: skipped before -- a character first shown in a cutscene was
 * invisible for a frame, then drawn in parts, then whole: "models load in parts"; retail's D3D9 makes its shaders in the
 * call, a hitch, never a gap), up to XRC_VK_PIPE_WAIT_MS of each frame in all (0, the default since 2026-12-20: never
 * waits, skipped as before 12-13 -- the user's choice: no frame held for pipeline building; 100 was the default). Past the budget
 * the frame's other new pipelines are skipped as before. Returns the pipeline, or 0 (still not made).
 * 2026-12-19 (WhiteRecomp #81, "stutters when actions are performed in battle and in transition between subareas"; as
 * XIII-2 since 12-15): and up to XRC_VK_PIPE_BURST_MS (default: XRC_VK_PIPE_WAIT_MS) in all until the builders' queue
 * is empty again -- a burst of new pipelines (an attack's effects, a new area's materials) cost every frame of it up to
 * 100 ms (an encounter's ~120 new pipelines: ~1.5 s at 7 fps on the dev PC); now one wait, then the rest drawn as
 * they come (a frame or two late, as v0.0.38 did them all). 0: no burst limit (the 12-13 behaviour). */
static int pw_ms = -1, pwb_ms = -1;
static double pw_used; /* (waited this frame; pw_burst: since the builders' queue was last empty) */
static unsigned long long pw_frame, n_pipe_waited;
double xrc_pw_total_ms; /* (all of pj_await's waits, ms: the XRC_VK_LOG line) */
static VkPipeline pj_await(const PKey *k, u32 h) {
	double t0, t;
	if (pw_ms < 0) {
		const char *e = xrc_getenv("XRC_VK_PIPE_WAIT_MS");
		pw_ms = e && *e ? atoi(e) : 0; /* (2026-12-20, user: no waiting on pipeline building -- all of it async, every
		                                * platform, as XIII-2: a draw whose pipeline is not made yet is skipped until it is) */
		if (pw_ms < 0) pw_ms = 0;
		e = xrc_getenv("XRC_VK_PIPE_BURST_MS");
		pwb_ms = e && *e ? atoi(e) : pw_ms;
		if (pwb_ms < 0) pwb_ms = 0;
	}
	if (!pw_ms) return VK_NULL_HANDLE;
	if (pw_frame != frame_no) { pw_frame = frame_no; pw_used = 0; }
	if (pw_used >= pw_ms || (pwb_ms && pw_burst >= pwb_ms)) return VK_NULL_HANDLE;
	t0 = now_ms();
	for (;;) {
		PEnt *e;
		double lim = pw_ms - pw_used;
		if (pwb_ms && pwb_ms - pw_burst < lim) lim = pwb_ms - pw_burst;
		pj_collect();
		t = now_ms();
		if ((e = ptab_find(k, h)) == 0) { pw_used += t - t0; xrc_pw_total_ms += t - t0; pw_burst += t - t0; return VK_NULL_HANDLE; }
		if (!e->pending) { pw_used += t - t0; xrc_pw_total_ms += t - t0; pw_burst += t - t0; n_pipe_waited++; return e->p; }
		if (t - t0 >= lim) { pw_used += t - t0; xrc_pw_total_ms += t - t0; pw_burst += t - t0; return VK_NULL_HANDLE; }
#ifdef _WIN32
		SwitchToThread();
#else
		sched_yield();
#endif
	}
}
/* the pipeline for a draw: 0 and *waiting = 1 while it is being made */
static VkPipeline pipeline_for(const PKey *k, Shader *vs, Shader *ps, int *waiting) {
	/* (the last draw's key and its made pipeline: consecutive draws mostly have the same one -- no hash, no probes of
	 * the table; pipelines are never destroyed) */
	static PKey last_k;
	static VkPipeline last_p;
	u32 h, i;
	PEnt *e;
	*waiting = 0;
	if (last_p && xrc_memeq(&last_k, k, sizeof *k)) return last_p;
	h = hash_key(k);
	if (pj_sync < 0) pj_sync = xrc_getenv("XRC_VK_SYNC_PIPELINES") && atoi(xrc_getenv("XRC_VK_SYNC_PIPELINES")) ? 1 : 0;
	ptab_room();
	pj_collect();
	if ((e = ptab_find(k, h)) != 0) {
		if (e->pending) {
			*waiting = 1; n_pipe_waits++;
			if (e->ahead) { /* (made ahead, not yet made, and a draw needs it now: the builders move it to the front) */
				PUrg *u = (PUrg *)malloc(sizeof *u), *o;
				if (u) {
					u->k = *k; u->hash = h;
					o = __atomic_load_n(&pj_urg, __ATOMIC_RELAXED);
					do u->next = o; while (!__atomic_compare_exchange_n(&pj_urg, &o, u, 1, __ATOMIC_RELEASE, __ATOMIC_RELAXED));
				}
				e->ahead = 0;
			}
			{
				VkPipeline p = pj_await(k, h);
				if (p) { *waiting = 0; n_pipe_waits--; last_k = *k; last_p = p; return p; }
			}
		} else if (e->p) { last_k = *k; last_p = e->p; }
		else if (!pj_sync && e->tries < 4) {
			/* (2026-12-24, #83: a pipeline the driver refused was never asked for again, and what it draws stayed missing until the
			 * next start. Asked again after 0.5, 2, 8 and 32 s, by the builders) */
			double now = now_ms();
			if (!e->again) e->again = now + 500.0 * (double)(1 << (2 * e->tries));
			else if (now >= e->again) {
				e->again = 0; e->tries++;
				pj_queue(k, h, (u32)(e - ptab), vs, ps, 0);
				*waiting = 1;
			}
		}
		return e->p;
	}
	pl_record(k, vs, ps);
	for (i = h & (pcap - 1); ptab[i].hash; i = (i + 1) & (pcap - 1)) {}
	ptab[i].k = *k;
	ptab[i].hash = h;
	pcount++;
	if (pj_sync) {
		HC(npipe, 1);
		ptab[i].p = make_pipeline_m(k, vs->mod, ps_module(ps, k), ps->info.io & ~vs->info.io);
		pc_new_ms = now_ms();
		return ptab[i].p;
	}
	pj_queue(k, h, i, vs, ps, 0);
	{
		VkPipeline p = pj_await(k, h);
		if (p) { last_k = *k; last_p = p; return p; }
	}
	*waiting = 1;
	n_pipe_waits++;
	return VK_NULL_HANDLE;
}

/* ============================================================================================ the pipeline list */
/* Ahead-of-time pipelines. A pipeline is made by the driver the first time a draw needs it (the builder threads: that
 * draw and the next few are skipped meanwhile), and the pipeline cache (XRC_VK_PCACHE) only makes the second time
 * cheaper. The list remembers which pipelines the game has needed -- each one's two shaders by their bytecode's hash
 * (the same in every run, unlike the serials) and the rest of its key -- and when a shader is created, every listed
 * pipeline whose two shaders both exist now is queued for the builders at once, before any draw asks for it.
 *   XRC_VK_PLIST=file  the list, read at start and added to as new pipelines are made (default vk_pipelist.bin in the
 *                      run directory; "-": no list at all, nothing recorded or made ahead)
 *   XRC_VK_PLIST_SEED=file  another list, read only (default: the one built into the game, vk_pipeseed.h -- recorded
 *                      playing through the game, other GPUs' entries fitted to this one, pl_seed_fit; "-": none)
 * The file: "XRCPL001", the key's size (u32; another size: a list of another version, ignored -- the main one is
 * started again, the old one kept as .old), then records of {u64 vs hash, u64 ps hash, PKey with vs = ps = 0}. Its
 * keys hold Vulkan formats and sample counts: entries this GPU cannot draw with (another GPU's list) are not made. */
typedef struct { unsigned long long vh, ph; PKey k; } PLEnt;
typedef struct { unsigned long long h; Shader *live; u32 *e, n, cap, serial; u32 *code, nw; u8 pre; } PLSh; /* a shader's hash: its listed pipelines (pre: its translation being made ahead, st_*) */
static PLEnt *pl;
static u32 npl, cappl, *pl_set, pl_setcap; /* (pl_set: open addressing, entry index + 1) */
static PLSh *plsh;
static u32 nplsh, plshcap;
static FILE *pl_out;
static int pl_on = -1;
static unsigned long long pl_recorded, pl_warmed, pl_unusable;
static const char pl_magic[8] = {'X', 'R', 'C', 'P', 'L', '0', '0', '1'};
static u32 pl_hash(const PLEnt *e) {
	unsigned long long h = hash_key(&e->k) ^ (e->vh * 0x9e3779b97f4a7c15ull) ^ (e->ph * 0xc2b2ae3d27d4eb4full);
	h ^= h >> 29;
	return (u32)h ? (u32)h : 1;
}
static PLSh *plsh_get(unsigned long long h, int make) {
	u32 i;
	if (!plshcap) { if (!make) return 0; plshcap = 1024; plsh = (PLSh *)calloc(plshcap, sizeof *plsh); }
	for (i = (u32)(h ^ (h >> 32)) & (plshcap - 1); plsh[i].h; i = (i + 1) & (plshcap - 1)) if (plsh[i].h == h) return &plsh[i];
	if (!make) return 0;
	if ((nplsh + 1) * 2 > plshcap) { /* grow */
		u32 nc = plshcap * 2, j;
		PLSh *nt = (PLSh *)calloc(nc, sizeof *nt);
		for (j = 0; j < plshcap; j++) if (plsh[j].h) {
			u32 x = (u32)(plsh[j].h ^ (plsh[j].h >> 32)) & (nc - 1);
			while (nt[x].h) x = (x + 1) & (nc - 1);
			nt[x] = plsh[j];
		}
		free(plsh);
		plsh = nt; plshcap = nc;
		for (i = (u32)(h ^ (h >> 32)) & (plshcap - 1); plsh[i].h; i = (i + 1) & (plshcap - 1)) {}
	}
	plsh[i].h = h;
	nplsh++;
	return &plsh[i];
}
static void plsh_add(unsigned long long h, u32 idx) {
	PLSh *s = plsh_get(h, 1);
	if (s->n == s->cap) { s->cap = s->cap ? s->cap * 2 : 8; s->e = (u32 *)realloc(s->e, s->cap * sizeof *s->e); }
	s->e[s->n++] = idx;
}
static int pl_find(const PLEnt *e, u32 h) {
	u32 i;
	if (!pl_setcap) return -1;
	for (i = h & (pl_setcap - 1); pl_set[i]; i = (i + 1) & (pl_setcap - 1))
		if (!memcmp(&pl[pl_set[i] - 1], e, sizeof *e)) return (int)pl_set[i] - 1;
	return -1;
}
/* in the list (once): 1 if it was new */
static int pl_add(const PLEnt *e) {
	u32 h = pl_hash(e), i;
	if (pl_find(e, h) >= 0) return 0;
	if ((npl + 1) * 2 > pl_setcap) {
		u32 nc = pl_setcap ? pl_setcap * 2 : 4096, j;
		free(pl_set);
		pl_set = (u32 *)calloc(nc, 4);
		pl_setcap = nc;
		for (j = 0; j < npl; j++) {
			u32 x = pl_hash(&pl[j]) & (nc - 1);
			while (pl_set[x]) x = (x + 1) & (nc - 1);
			pl_set[x] = j + 1;
		}
	}
	if (npl == cappl) { cappl = cappl ? cappl * 2 : 1024; pl = (PLEnt *)realloc(pl, cappl * sizeof *pl); }
	pl[npl] = *e;
	for (i = h & (pl_setcap - 1); pl_set[i]; i = (i + 1) & (pl_setcap - 1)) {}
	pl_set[i] = npl + 1;
	plsh_add(e->vh, npl);
	if (e->ph != e->vh) plsh_add(e->ph, npl);
	npl++;
	return 1;
}
/* a record a draw could have made (a damaged file's would index past the key's arrays or make an invalid pipeline) */
static int pl_valid(const PLEnt *e) {
	const PKey *k = &e->k;
	u32 i, j;
	if (k->nattr > 16 || k->nbind > 16 || k->nrt > 4 || k->ms > 64 || (k->ms & (k->ms - 1)) || k->topo > VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP) return 0;
	if ((k->be & 0x0e) || k->sb > 17 || k->db > 17 || k->sba > 17 || k->dba > 17 || k->bo > 5 || k->boa > 5 || k->cull > 3 || k->fill > 3 || k->zf > 8) return 0;
	for (i = 0; i < 2; i++) for (j = 0; j < 4; j++) if (k->sf[i][j] > 8) return 0;
	for (i = 0; i < k->nrt; i++) if (k->wm[i] > 0xf) return 0;
	for (i = 0; i < k->nbind; i++) {
		if (k->bind[i].slot > 15) return 0;
		for (j = 0; j < i; j++) if (k->bind[j].slot == k->bind[i].slot) return 0;
	}
	for (i = 0; i < k->nattr; i++) {
		int bound = 0;
		if ((k->attr[i].fmt >= 17 && k->attr[i].fmt != 255) || k->attr[i].loc > 15) return 0;
		for (j = 0; j < i; j++) if (k->attr[j].loc == k->attr[i].loc) return 0;
		for (j = 0; j < k->nbind; j++) if (k->bind[j].slot == k->attr[i].bind) bound = 1;
		if (!bound) return 0;
	}
	return 1;
}
/* a record as pl_record writes it: both shader hashes, the key's serials 0, a key a draw could have made */
static int pl_rec_ok(const PLEnt *e) { return e->vh && e->ph && !e->k.vs && !e->k.ps && pl_valid(e); }
/* a list file's entries into the list: how many (-1: not a list of this version). good (if not 0): its whole records,
 * in file order, and *repair: something was left out (the caller writes the file again from them).
 * Read whole, in stretches between headers: Windows runs before 11-25 wrote a header at every start (an "ab" file's
 * position is 0 there until its first write, so pl_init's ftell said "empty"), and each run's records are aligned to
 * the header before them. A stretch's tail short of a record is one cut short (a run killed while writing it, or the
 * old cut-off's damage) and left out. (Not realigned a byte at a time: windows into the zero-rich records pass the
 * checks.) */
/* (2026-12-21) a seed list's entry fitted to this GPU (another GPU's list): D3D9's D24S8 is the device's fmt_d24s8 (D24S8,
 * or D32S8 where D24S8 cannot be drawn into -- AMD) and D24X8 its fmt_d24x8 (X8D24 or D32F), so the other of each pair
 * is taken for this GPU's. (On NVIDIA an AMD list's D32S8 might also have been D24FS8, its D32F D32F_LOCKABLE: such a
 * pipeline is then made at its first draw, as without a list.) Multisampled entries only of the game's -MSAA= (in
 * XRC_GAME_ARGS; none there: all kept). 0: left out. */
static int pl_seed_fit(PLEnt *e) {
	static int msaa = -2;
	u32 f = e->k.dsf;
	if (msaa == -2) {
		const char *a = xrc_getenv("XRC_GAME_ARGS"), *m = a ? strstr(a, "-MSAA=") : 0;
		msaa = m ? atoi(m + 6) : -1;
	}
	if (msaa >= 0 && e->k.ms > 1 && (int)e->k.ms != msaa) return 0;
	if (fmt_d24s8 && (f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT)) e->k.dsf = fmt_d24s8;
	else if (fmt_d24x8 && (f == VK_FORMAT_X8_D24_UNORM_PACK32 || f == VK_FORMAT_D32_SFLOAT)) e->k.dsf = fmt_d24x8;
	return 1;
}
/* a list's bytes into the list (pl_read's; seed: pl_seed_fit each entry) */
static long pl_parse(const unsigned char *b, long sz, const char *path, int seed, PLEnt **good, long *ngood, int *repair) {
	long pos, end, k, n = 0, rec = 0, hdr = 0, cut = 0, lost = 0, bad = 0, cap = 0;
	u32 ks;
	PLEnt e;
	if (sz < 12) return -1;
	memcpy(&ks, b + 8, 4);
	if (memcmp(b, pl_magic, 8) || ks != (u32)sizeof(PKey)) return -1;
	for (pos = 12; pos < sz; pos = end + 12) {
		for (end = pos; end + 12 <= sz && (memcmp(b + end, pl_magic, 8) || memcmp(b + end + 8, &ks, 4)); end++) {} /* (the next header) */
		if (end + 12 > sz) end = sz;
		for (k = pos; k + (long)sizeof e <= end; k += (long)sizeof e) {
			memcpy(&e, b + k, sizeof e);
			if (!pl_rec_ok(&e)) { bad++; continue; }
			rec++;
			if (seed && !pl_seed_fit(&e)) continue;
			n += pl_add(&e);
			if (good) {
				if (*ngood == cap) { /* (no memory: none kept, no repair) */
					PLEnt *g = (PLEnt *)realloc(*good, (size_t)(cap = cap ? cap * 2 : 1024) * sizeof e);
					if (!g) { free(*good); *good = 0; *ngood = 0; good = 0; }
					else *good = g;
				}
				if (good) (*good)[(*ngood)++] = e;
			}
		}
		if (k < end) { cut++; lost += end - k; }
		if (end < sz) hdr++;
	}
	if (hdr || cut || bad) {
		fprintf(stderr, "xrc: vulkan: pipeline list %s: %ld records; left out: %ld headers in mid-file, %ld records cut short (%ld bytes), %ld not valid\n", path, rec, hdr, cut, lost, bad);
		if (good) *repair = 1;
	}
	return n;
}
static long pl_read(const char *path, int seed, PLEnt **good, long *ngood, int *repair) {
	FILE *f = fopen(path, "rb");
	unsigned char *b = 0;
	long sz = -1, n;
	if (good) { *good = 0; *ngood = 0; *repair = 0; }
	if (!f) return 0;
	if (fseek(f, 0, SEEK_END) == 0) sz = ftell(f);
	if (sz < 12 || fseek(f, 0, SEEK_SET) || !(b = (unsigned char *)malloc((size_t)sz)) || fread(b, 1, (size_t)sz, f) != (size_t)sz) { fclose(f); free(b); return -1; }
	fclose(f);
	n = pl_parse(b, sz, path, seed, good, ngood, repair);
	free(b);
	return n;
}
/* (2026-12-21) the seed list built into the game (vk_pipeseed.h, tools/plist_merge -c: the pipelines of test runs and play
 * through the game, merged): read when XRC_VK_PLIST_SEED is not set -- so a first run, or one after Clear Cache, makes
 * ahead what those runs needed, as the shaders are made, instead of skipping draws until each is built. */
#include "vk_pipeseed.h"
static long pl_read_builtin(void) {
	unsigned char *b;
	long n;
	u32 i, o = 0;
	if (xrc_pipeseed_raw < 12 || !(b = (unsigned char *)malloc(xrc_pipeseed_raw))) return 0;
	for (i = 0; i < xrc_pipeseed_len && o < xrc_pipeseed_raw; i++) {
		if (xrc_pipeseed[i]) { b[o++] = xrc_pipeseed[i]; continue; }
		if (++i >= xrc_pipeseed_len) break;
		{ u32 z = xrc_pipeseed[i]; if (z > xrc_pipeseed_raw - o) z = xrc_pipeseed_raw - o; memset(b + o, 0, z); o += z; }
	}
	n = o == xrc_pipeseed_raw ? pl_parse(b, (long)o, "(built in)", 1, 0, 0, 0) : -1;
	free(b);
	return n;
}
/* the list written again: a header, the records (a new file put in its place: a crash midway leaves the old one) */
static int pl_rewrite(const char *path, const PLEnt *g, long n) {
	char tmp[1040];
	u32 ks = (u32)sizeof(PKey);
	FILE *f;
	int ok;
	snprintf(tmp, sizeof tmp, "%s.tmp", path);
	if (!(f = fopen(tmp, "wb"))) return 0;
	ok = fwrite(pl_magic, 1, 8, f) == 8 && fwrite(&ks, 4, 1, f) == 1 && (!n || fwrite(g, sizeof *g, (size_t)n, f) == (size_t)n);
	ok = fclose(f) == 0 && ok;
#ifdef _WIN32
	if (ok) ok = MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING) != 0;
#else
	if (ok) ok = rename(tmp, path) == 0;
#endif
	if (!ok) remove(tmp);
	return ok;
}
static void pl_init(void) {
	const char *path = xrc_getenv("XRC_VK_PLIST"), *seed = xrc_getenv("XRC_VK_PLIST_SEED");
	long n = 0, ns = 0, ngood = 0;
	PLEnt *good = 0;
	int repair = 0;
	if (pl_on >= 0) return;
	pl_on = 0;
	if (path && (!*path || !strcmp(path, "-"))) return;
	if (!path) path = "vk_pipelist.bin";
	pl_on = 1;
	if (!seed) { /* (the built-in seed list; XRC_VK_PLIST_SEED=- none) */
		if ((ns = pl_read_builtin()) < 0) { fprintf(stderr, "xrc: vulkan: the built-in pipeline list is not one of this version (tools/plist_merge -c again): not used\n"); ns = 0; }
	} else if (*seed && strcmp(seed, "-") && (ns = pl_read(seed, 1, 0, 0, 0)) < 0) { fprintf(stderr, "xrc: vulkan: pipeline list %s: not one of this version, not used\n", seed); ns = 0; }
	if ((n = pl_read(path, 0, &good, &ngood, &repair)) < 0) { /* (another version's: kept aside, started again) */
		char old[1024];
		snprintf(old, sizeof old, "%s.old", path);
		remove(old);
		rename(path, old);
		fprintf(stderr, "xrc: vulkan: pipeline list %s: of another version, kept as %s; started again\n", path, old);
		n = 0;
	} else if (repair) { /* (stray headers / broken records passed over: the file written again with its whole records only) */
		if (pl_rewrite(path, good, ngood)) fprintf(stderr, "xrc: vulkan: pipeline list %s: written again, %ld records\n", path, ngood);
		else fprintf(stderr, "xrc: vulkan: pipeline list %s: cannot write it again (read realigned again next time)\n", path);
	}
	free(good);
	if ((pl_out = fopen(path, "ab")) != 0) {
		fseek(pl_out, 0, SEEK_END); /* (Windows: an "a" file's position is 0 until its first write -- without this the header went in again, mid-file, every run) */
		if (ftell(pl_out) == 0) { u32 ks = (u32)sizeof(PKey); fwrite(pl_magic, 1, 8, pl_out); fwrite(&ks, 4, 1, pl_out); fflush(pl_out); }
	} else fprintf(stderr, "xrc: vulkan: pipeline list %s: cannot write it (new pipelines not recorded)\n", path);
	fprintf(stderr, "xrc: vulkan: pipeline list: %ld pipelines known (%s), %ld more from the seed list\n", n, path, ns);
}
/* the key drawable on this GPU: its formats render targets of it, its sample count supported */
static int pl_usable(const PKey *k) {
	static struct { u32 f; int color, depth; } fc[64];
	static int nfc;
	u32 i, j;
	if (k->ms > 1 && !(props.limits.framebufferColorSampleCounts & k->ms)) return 0;
	for (i = 0; i <= k->nrt; i++) {
		u32 f = i < k->nrt ? k->rtf[i] : k->dsf;
		int want_depth = i == k->nrt, ok = -1;
		if (!f) continue;
		for (j = 0; j < (u32)nfc; j++) if (fc[j].f == f) { ok = want_depth ? fc[j].depth : fc[j].color; break; }
		if (ok < 0) {
			VkFormatProperties fp;
			vkGetPhysicalDeviceFormatProperties(phys, (VkFormat)f, &fp);
			ok = want_depth ? (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0 : (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) != 0;
			if (nfc < 64) {
				fc[nfc].f = f;
				fc[nfc].color = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) != 0;
				fc[nfc].depth = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0;
				nfc++;
			}
		}
		if (!ok) return 0;
	}
	return 1;
}
/* a new pipeline a draw needed: recorded */
static void pl_record(const PKey *k, const Shader *vs, const Shader *ps) {
	PLEnt e;
	pl_init();
	if (!pl_on || !vs->h || !ps->h) return;
	memset(&e, 0, sizeof e);
	e.vh = vs->h; e.ph = ps->h; e.k = *k; e.k.vs = e.k.ps = 0;
	if (!pl_add(&e)) return;
	pl_recorded++;
	if (pl_out) { fwrite(&e, sizeof e, 1, pl_out); fflush(pl_out); }
}
/* a shader made: the listed pipelines it completes queued for the builders */
static void pl_shader_new(Shader *s) {
	PLSh *sh;
	u32 i;
	pl_init();
	if (!pl_on || !s->h) return;
	sh = plsh_get(s->h, 1);
	sh->live = s;
	if (pj_sync < 0) pj_sync = xrc_getenv("XRC_VK_SYNC_PIPELINES") && atoi(xrc_getenv("XRC_VK_SYNC_PIPELINES")) ? 1 : 0;
	if (pj_sync) return;
	for (i = 0; i < sh->n; i++) {
		const PLEnt *e = &pl[sh->e[i]];
		PLSh *a = plsh_get(e->vh, 0), *b = plsh_get(e->ph, 0);
		Shader *vs = a ? a->live : 0, *ps = b ? b->live : 0;
		PKey k;
		u32 h, j;
		if (!vs || !ps || vs->info.ps || !ps->info.ps) continue;
		if (((e->k.nz & 2) || KEY_FSM(e->k)) && !il_enabled()) continue; /* (vk_il.h: an interlaced pipeline -- only while it is on) */
		k = e->k;
		k.vs = vs->serial; k.ps = ps->serial;
		if (!pl_usable(&k)) { pl_unusable++; continue; }
		h = hash_key(&k);
		ptab_room();
		if (ptab_find(&k, h)) continue;
		for (j = h & (pcap - 1); ptab[j].hash; j = (j + 1) & (pcap - 1)) {}
		ptab[j].k = k;
		ptab[j].hash = h;
		pcount++;
		pj_queue(&k, h, j, vs, ps, 1);
		pl_warmed++;
	}
}
static u32 serial_of_hash(unsigned long long h, const u32 *code, u32 nw) {
	PLSh *sh = plsh_get(h, 1);
	if (!sh->serial) {
		sh->serial = ++shader_serial;
		sh->code = (u32 *)malloc((size_t)nw * 4);
		if (sh->code) { memcpy(sh->code, code, (size_t)nw * 4); sh->nw = nw; }
		return sh->serial;
	}
	if (!sh->code || sh->nw != nw || memcmp(sh->code, code, (size_t)nw * 4)) { /* (another shader, the same hash: its own serial) */
		static int said;
		if (said++ < 8) fprintf(stderr, "xrc: vulkan: shader hash %016llx: two different shaders (%u and %u words), not shared\n", h, sh->nw, nw);
		return ++shader_serial;
	}
	return sh->serial;
}
/* translations made ahead (STJob, above): XRC_VK_SHADER_AHEAD=0 turns them off; never in the synchronous mode, without builders,
 * or without the shared translations (XRC_VK_SHADER_CACHE=0: each copy translated at its first draw) */
static int st_on(void) {
	static int on = -1;
	if (on < 0) {
		if (pj_sync < 0) pj_sync = xrc_getenv("XRC_VK_SYNC_PIPELINES") && atoi(xrc_getenv("XRC_VK_SYNC_PIPELINES")) ? 1 : 0;
		on = !pj_sync && pj_threads() > 0 && !(xrc_getenv("XRC_VK_SHADER_CACHE") && !atoi(xrc_getenv("XRC_VK_SHADER_CACHE"))) &&
		     !(xrc_getenv("XRC_VK_SHADER_AHEAD") && !atoi(xrc_getenv("XRC_VK_SHADER_AHEAD")));
		LOG("xrc: vulkan: shaders translated %s\n", on ? "ahead, on the pipeline builders (as the game makes them)" : "at their first draw");
	}
	return on;
}
/* (the HLE: the game made shader o) its translation sent to the builders -- unless the same bytecode's is made or on its way */
static void be_created(Obj *o) {
	STJob *t;
	PLSh *p;
	const u32 *code;
	unsigned long long h;
	u32 nw;
	if ((o->kind != K_VS && o->kind != K_PS) || !o->mem || o->size < 8 || o->host || o->pre || !st_on()) return;
	code = (const u32 *)(xrc_mem + o->mem); nw = o->size / 4;
	h = sh_hash(code, nw);
	if (smt_find(h, code, nw) || (p = plsh_get(h, 1))->pre) return;
	if (!(t = (STJob *)calloc(1, sizeof *t)) || !(t->code = (u32 *)malloc((size_t)nw * 4))) { free(t); return; }
	memcpy(t->code, code, (size_t)nw * 4); /* (its own copy: the guest's may go first) */
	t->nw = nw; t->h = h; t->o = o;
	p->pre = 1; o->pre = t; st_sent++;
	pj_start();
	st_push(&st_in, t);
	pj_post();
}
/* the translations made: each one in the table, and its shader made (its listed pipelines queued) -- a frame's start, or
 * a shader's first draw; never waits */
static void st_collect(void) {
	STJob *t = __atomic_load_n(&st_done, __ATOMIC_ACQUIRE) ? __atomic_exchange_n(&st_done, (STJob *)0, __ATOMIC_ACQUIRE) : 0;
	while (t) {
		STJob *n = t->next;
		PLSh *p = plsh_get(t->h, 0);
		if (p) p->pre = 0;
		if (t->cancel) { shmods_discard(t->m); st_wasted++; }
		else {
			Obj *o = t->o;
			o->pre = 0;
			if (t->m && t->m->ok && t->m->code && !smt_find(t->h, t->m->code, t->m->nw)) {
				ShMods **b = &smt[(u32)(t->h ^ (t->h >> 32)) & 4095u];
				t->m->next = *b; *b = t->m;
				if (!o->host) (void)shader_of(o);
				st_used++;
			} else { shmods_discard(t->m); st_wasted++; } /* (not translated: its first draw says why) */
		}
		free(t);
		t = n;
	}
}
static void pl_shader_gone(Shader *s) {
	PLSh *sh = s->h ? plsh_get(s->h, 0) : 0;
	u32 i;
	if (!sh || sh->live != s) return;
	sh->live = 0;
	if (s->sm) for (i = 0; i < s->sm->nusers; i++) if (s->sm->users[i] != s && !s->sm->users[i]->bad) { sh->live = s->sm->users[i]; break; } /* (another copy still there) */
}

/* ============================================================================================ samplers */
typedef struct { u32 k[8]; VkSampler s; } SEnt;
static SEnt stab[512];
static u32 nsamp;
static uint16_t shash[1024]; /* (stab's index + 1 by its key's hash, open addressing; 0: empty) */
/* stage s's sampler; nolin: for a format without linear filtering (every filter nearest) */
/* the GPU's name (xrc_android.c: what is known of one phone's) */
const char *xrc_vk_gpu_name(void);
const char *xrc_vk_gpu_name(void) { return props.deviceName; }
/* (lv: an HD texture whose smaller levels are made here (Obj.hd_lv, hd_mips.h): 1 not there yet: level 0 alone; 2: read smoothly
 * between them, one level sharper than the size asks for: up to half the texture's size it is drawn as it was, from level 0) */
static VkSampler sampler_for(u32 s, int nolin, u32 lv) {
	const u32 *ss = dev.ss[s];
	u32 key[8] = {ss[1], ss[2], ss[3], ss[4], ss[5] | ss[6] << 8 | ss[7] << 16 | (nolin ? 1u << 24 : 0) | (u32)force_aniso << 25 | lv << 30, ss[8], ss[9], ss[10]}; /* (force_aniso: the in-game menu changes it) */
	VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
	VkSamplerAddressMode am[6] = {VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT,
	                              VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER, VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE};
	u32 i, h = 2166136261u;
	float bias;
	static struct { u32 k[8], n; VkSampler s; } last[32]; /* (each stage's last: mostly the same sampler again) */
	if (s < 32 && last[s].n && last[s].n <= nsamp && xrc_memeq(last[s].k, key, sizeof key)) return last[s].s;
	for (i = 0; i < 8; i++) h = (h ^ key[i]) * 16777619u;
	for (h &= 1023; shash[h]; h = (h + 1) & 1023) if (xrc_memeq(stab[shash[h] - 1].k, key, sizeof key)) {
		i = shash[h] - 1u;
		if (s < 32) { memcpy(last[s].k, key, sizeof key); last[s].n = i + 1; last[s].s = stab[i].s; }
		return stab[i].s;
	}
	if (nsamp == 512) return stab[0].s;
	shash[h] = (uint16_t)(nsamp + 1); /* (the slot found empty: this new one's) */
	si.magFilter = ss[5] >= 2 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
	si.minFilter = ss[6] >= 2 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
	si.mipmapMode = ss[7] == 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
	si.addressModeU = am[ss[1] < 6 ? ss[1] : 0];
	si.addressModeV = am[ss[2] < 6 ? ss[2] : 0];
	si.addressModeW = am[ss[3] < 6 ? ss[3] : 0];
	if (si.addressModeU == VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE || si.addressModeV == VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE || si.addressModeW == VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE) {
		if (si.addressModeU == VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE) si.addressModeU = VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
		if (si.addressModeV == VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE) si.addressModeV = VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
		if (si.addressModeW == VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE) si.addressModeW = VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
	}
	memcpy(&bias, &ss[8], 4);
#ifndef XRC_NO_TOOLS
	{ static float tb = -99; if (tb < -98) tb = xrc_tool_env("XRC_VK_TEST_LODBIAS") ? (float)atof(xrc_tool_env("XRC_VK_TEST_LODBIAS")) : 0; bias += tb; }
#endif
	si.mipLodBias = no_lod_bias ? 0.0f : bias; /* (MoltenVK: Metal has no LOD bias; it would be ignored anyway) */
	si.minLod = (float)ss[9];
	si.maxLod = ss[7] == 0 ? (float)ss[9] : VK_LOD_CLAMP_NONE;
	if ((ss[5] == 3 || ss[6] == 3) && have_aniso) {
		si.anisotropyEnable = 1;
		si.maxAnisotropy = (float)(ss[10] < 1 ? 1 : ss[10] > 16 ? 16 : ss[10]);
		if (force_aniso > si.maxAnisotropy) si.maxAnisotropy = (float)force_aniso;
		if (si.maxAnisotropy > props.limits.maxSamplerAnisotropy) si.maxAnisotropy = props.limits.maxSamplerAnisotropy;
		si.magFilter = si.minFilter = VK_FILTER_LINEAR;
	} else if (force_aniso && have_aniso && ss[6] >= 2 && ss[7] != 0) {
		/* (Anisotropic Filtering: On -- every filtered mipmapped texture the game samples bilinear / trilinear: the ground
		 * and walls seen at a glancing angle stay sharp; render targets and shadow maps have no mipmaps: untouched) */
		si.anisotropyEnable = 1;
		si.maxAnisotropy = (float)force_aniso;
		if (si.maxAnisotropy > props.limits.maxSamplerAnisotropy) si.maxAnisotropy = props.limits.maxSamplerAnisotropy;
		si.magFilter = si.minFilter = VK_FILTER_LINEAR;
	}
	if (lv == 1) { si.minLod = si.maxLod = 0; si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST; }
	else if (lv == 2) { si.minFilter = VK_FILTER_LINEAR; si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR; si.mipLodBias = no_lod_bias ? 0.0f : -1.0f; si.minLod = 0; si.maxLod = VK_LOD_CLAMP_NONE; }
	if (nolin) { si.magFilter = si.minFilter = VK_FILTER_NEAREST; si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST; si.anisotropyEnable = 0; si.maxAnisotropy = 1; }
	si.borderColor = ss[4] == 0 ? VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK : ss[4] == 0xff000000u ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK
	               : (ss[4] >> 24) >= 0x80 ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
	memcpy(stab[nsamp].k, key, sizeof key);
	VKC(vkCreateSampler(vd, &si, 0, &stab[nsamp].s));
	return stab[nsamp++].s;
}

/* placeholder images for samplers with nothing (or the wrong kind) bound: 1x1, (0, 0, 0, 1) */
static VkImageView dummy_view[5];
static Res *dummy_res[5];
static void make_dummies(void) {
	int k;
	for (k = 2; k <= 4; k++) {
		Res *r = (Res *)calloc(1, sizeof *r);
		VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
		VkMemoryRequirements rq;
		VkClearColorValue col;
		VkImageSubresourceRange sr = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS};
		r->fmt = VK_FORMAT_R8G8B8A8_UNORM;
		r->cube = k == 3; r->vol = k == 4; r->layers = r->cube ? 6 : 1; r->levels = 1;
		ci.flags = r->cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
		ci.imageType = r->vol ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
		ci.format = r->fmt;
		ci.extent.width = ci.extent.height = ci.extent.depth = 1;
		ci.mipLevels = 1; ci.arrayLayers = r->layers; ci.samples = VK_SAMPLE_COUNT_1_BIT;
		ci.tiling = VK_IMAGE_TILING_OPTIMAL;
		ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
		VKC(vkCreateImage(vd, &ci, 0, &r->img));
		vkGetImageMemoryRequirements(vd, r->img, &rq);
		r->mem = mem_alloc(rq, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
		VKC(vkBindImageMemory(vd, r->img, blocks[r->mem.block].mem, r->mem.off));
		r->view = make_view(r, r->cube ? VK_IMAGE_VIEW_TYPE_CUBE : r->vol ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D, SW(I_, I_, I_, I_), 0, 1, 0, r->layers, 0);
		img_use(r, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
		memset(&col, 0, sizeof col);
		col.float32[3] = 1.0f;
		vkCmdClearColorImage(cb, r->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &col, 1, &sr);
		dummy_res[k] = r;
		dummy_view[k] = r->view;
	}
	barrier();
	for (k = 0; k < 5; k++) if (dummy_res[k]) img_use(dummy_res[k], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

/* ============================================================================================ rendering */
static float f32(u32 b) { float f; memcpy(&f, &b, 4); return f; }

static void ms_mismatch(void) {
	static int said;
	if (!said++) fprintf(stderr, "xrc: vulkan: render targets of different sample counts together: the others are left out\n");
}
/* the attachments: the device's render targets and depth surface; a rendering begins when they changed (on the GPU:
 * render_go) */
static int begin_render(void) {
	VkRenderingAttachmentInfo *ca = r_ca, *da = &r_da, *sa = &r_sa;
	VkRenderingInfo *ri = &r_ri;
	u32 k, w = 0xffffffffu, h = 0xffffffffu, n = 0, sm;
	Res *dr = 0;
	if (in_fx) end_render();
	if (in_render && xrc_memeq(cur_rt, dev.rt, sizeof cur_rt) && cur_ds == dev.ds) {
		if (!dev.rs[52] || !r_ri.pDepthAttachment || !r_dres->stencil || r_dres->sused) return 1;
		r_dres->sused = 1; /* (its first stencil draw: a rendering that keeps it) */
	}
	end_render();
	if ((il_force ? il_force > 1 : il_pick()) && il_begin()) return 1; /* (vk_il.h: into the targets' fields) */
	il_plain(); /* (vk_il.h: a target drawn interlaced: its whole image woven first) */
	sm = rt_samples(); /* (attachments of other sample counts are left out: Vulkan wants them all alike) */
	memset(ca, 0, sizeof r_ca);
	for (k = 0; k < 4; k++) {
		Obj *s = dev_rt(k);
		u32 face, level;
		Res *r;
		if (!s) continue;
		r = surface_image(s, &face, &level);
		if (!r || r->depth) continue;
		if (r->samples != sm) { ms_mismatch(); continue; }
		ca[n].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
		r_res[n] = r; r_fl[n][0] = face; r_fl[n][1] = level;
		ca[n].imageView = attach_view(r, face, level);
		ca[n].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		ca[n].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
		ca[n].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		if (dim(r->w, level) < w) w = dim(r->w, level);
		if (dim(r->h, level) < h) h = dim(r->h, level);
		n++;
	}
	memset(da, 0, sizeof *da);
	memset(sa, 0, sizeof *sa);
	{
		Obj *s = dev_ds();
		u32 face, level;
		if (s && (dr = surface_image(s, &face, &level)) && dr->depth && dr->samples != sm) { ms_mismatch(); dr = 0; }
		if (dr && dr->depth && n && r_res[0]->upof && !face && !level && dr->w == r_res[0]->upof->w && dr->h == r_res[0]->upof->h)
			dr = up_depth(dr, r_res[0]); /* (a stand-in's rendering: the depth's twin of its size -- XRC_INTERNAL_RES) */
		if (dr && dr->depth) {
			da->sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
			r_dres = dr; r_dfl[0] = face; r_dfl[1] = level;
			da->imageView = attach_view(dr, face, level);
			da->imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
			da->loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
			da->storeOp = VK_ATTACHMENT_STORE_OP_STORE;
			*sa = *da;
			/* a stencil part never cleared nor used holds nothing: not loaded, not stored -- LIGHTNING RETURNS clears color and
			 * depth alone: loading its shadow maps' stencil counted as a read of the depth (zout_drop, zstore_skip) */
			if (dr->stencil && !dr->sused) { if (dev.rs[52]) dr->sused = 1; else { sa->loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; sa->storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE; } }
			if (dim(dr->w, level) < w) w = dim(dr->w, level);
			if (dim(dr->h, level) < h) h = dim(dr->h, level);
		} else dr = 0;
	}
	if (!n && !dr) return 0;
	memset(ri, 0, sizeof *ri);
	ri->sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
	ri->renderArea.extent.width = w; ri->renderArea.extent.height = h;
	ri->layerCount = 1;
	ri->colorAttachmentCount = n;
	ri->pColorAttachments = ca;
	if (dr) { ri->pDepthAttachment = da; if (dr->stencil) ri->pStencilAttachment = sa; }
	r_pending = 1; r_cleared = 0; r_folded = 0;
	if (npcl) { /* deferred clears of these attachments: the load ops when the rendering covers them, else made now */
		int i;
		for (k = 0; k < n; k++) {
			if ((i = pcl_find(r_res[k], r_fl[k][0], r_fl[k][1])) < 0) continue;
			if (pcl[i].w != w || pcl[i].h != h || pcl[i].asp != VK_IMAGE_ASPECT_COLOR_BIT) { clear_emit(i); continue; }
			ca[k].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; ca[k].clearValue = pcl[i].cv;
			r_cleared = 1; r_folded++;
			pcl_drop(i);
		}
		if (dr && (i = pcl_find(dr, r_dfl[0], r_dfl[1])) >= 0) {
			if (pcl[i].w != w || pcl[i].h != h || (pcl[i].asp & VK_IMAGE_ASPECT_COLOR_BIT)) { clear_emit(i); }
			else {
				if (pcl[i].asp & VK_IMAGE_ASPECT_DEPTH_BIT) { da->loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; da->clearValue = pcl[i].dv; }
				if (pcl[i].asp & VK_IMAGE_ASPECT_STENCIL_BIT) { sa->loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; sa->clearValue = pcl[i].dv; }
				r_cleared = 1; r_folded++;
				pcl_drop(i);
			}
		}
	}
	in_render = 1;
	memcpy(cur_rt, dev.rt, sizeof cur_rt);
	cur_ds = dev.ds;
	cur_extent = ri->renderArea.extent;
	up_kx = up_ky = 1;
	if (n && r_res[0]->upof) { up_kx = (float)r_res[0]->w / (float)r_res[0]->upof->w; up_ky = (float)r_res[0]->h / (float)r_res[0]->upof->h; }
	return 1;
}
static void render_go(void) {
	u32 k;
	if (!r_pending) return;
	if (r_il) il_go(); /* (vk_il.h: the fields it loads made current first) */
	pend_at_render();
	r_pending = 0;
	for (k = 0; k < r_ri.colorAttachmentCount; k++) { /* (passes merged: a use of a watched target) */
		Res *r = r_res[k];
		if (!(r->fz_watch | r->fz_stale)) continue;
		if (r_ca[k].loadOp != VK_ATTACHMENT_LOAD_OP_LOAD && !r_fl[k][0] && !r_fl[k][1] && r_ri.renderArea.extent.width == r->w && r_ri.renderArea.extent.height == r->h) fz_write(r);
		else fz_read(r);
	}
	for (k = 0; k < r_ri.colorAttachmentCount; k++) {
		bq_add(r_res[k], r_ca[k].imageLayout);
		img_access(r_res[k], 1, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
	}
	if (r_ri.pDepthAttachment) {
		if (r_da.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD || (r_ri.pStencilAttachment && r_sa.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD)) ZREAD(r_dres);
#ifndef XRC_NO_TOOLS
		if (r_dres->ztest) { r_dres->ztest = 0; r_da.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; r_da.clearValue.depthStencil.depth = 0; }
#endif
		if (zskip_on < 0) zskip_on = !xrc_getenv("XRC_VK_ZSTORE") || atoi(xrc_getenv("XRC_VK_ZSTORE"));
		if (zskip_on && !DBG_OFF(DBG_ZSTORE) && !r_dres->zread && r_dres->znr >= ZNEW && !taa_keeps_depth(r_dres) && r_da.imageLayout != VK_IMAGE_LAYOUT_GENERAL) { /* (see the depth stores skipped) */
			r_da.storeOp = r_sa.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
			r_dres->zlost = 1;
			n_zskip++;
		} else { r_dres->zlost = 0; if (r_dres->znr < ZNEW) r_dres->znr++; }
		bq_add(r_dres, r_da.imageLayout);
		img_access(r_dres, 1, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
		           VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
	}
	if (in_fx && fx_zpend) { bq_add(fx_sdepth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL); img_access(fx_sdepth, 0, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT); }
	bq_go();
	for (k = 0; k < r_ri.colorAttachmentCount; k++) r_res[k]->wframe = frame_no + 1;
	if (r_ri.pDepthAttachment) r_dres->wframe = frame_no + 1;
	CAP(cap_pass_begin());
#ifndef XRC_NO_TOOLS
	if (ppool && pp_rec[fi] && pp_n[fi] < PP_MAX) {
		PPass *q = &pp[fi][pp_n[fi]];
		Obj *s0 = obj_of(cur_rt[0]), *sd = obj_of(cur_ds);
		u32 f0, l0;
		Res *r0 = s0 ? surface_image(s0, &f0, &l0) : 0, *rd = sd ? surface_image(sd, &f0, &l0) : 0;
		vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, ppool, (u32)fi * 2u * PP_MAX + 2u * pp_n[fi]);
		memset(q, 0, sizeof *q);
		q->w = r_ri.renderArea.extent.width; q->h = r_ri.renderArea.extent.height; q->ncol = r_ri.colorAttachmentCount;
		q->depth = r_ri.pDepthAttachment != 0; q->rt0 = cur_rt[0];
		q->fmt = r0 && !r0->depth ? (u32)r0->fmt : rd ? (u32)rd->fmt : 0;
		q->clears = (u32)r_folded;
		q->blits = pp_ops[0]; q->fills = pp_ops[1]; q->ups = pp_ops[2]; q->upb = pp_ops[3]; q->reads = pp_ops[4];
		memset(pp_ops, 0, sizeof pp_ops);
		pp_open = 1;
		if (rpp_stat) vkCmdBeginQuery(cb, rpp_stat, (u32)fi * PP_MAX + pp_n[fi], 0);
		if (!PP_QUIET)
			fprintf(stderr, "xrc: vulkan: (the frame of the renderings below) rendering %u: rt0 %08x img %p load %d store %d, depth %08x img %p load %d store %d\n", pp_n[fi], cur_rt[0],
			        r0 ? (void *)r0->img : 0, (int)r_ca[0].loadOp, (int)r_ca[0].storeOp, cur_ds, rd ? (void *)rd->img : 0, (int)r_da.loadOp, (int)r_da.storeOp);
	}
#endif
	vkCmdBeginRendering(cb, &r_ri);
	if (in_fx && fx_zpend) { fx_zpend = 0; fx_zdown(); }
#ifndef XRC_NO_TOOLS
	if (dt_rec[fi] && dt_n[fi] < DT_MAX) {
		DtDraw *d = &dt[fi][dt_n[fi]];
		memset(d, 0, sizeof *d);
		d->pass = ++dt_pass;
		vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, dtpool, (u32)fi * DT_MAX + dt_n[fi]);
		if (dspool) { /* (an empty one: every query read back must have been written) */
			vkCmdBeginQuery(cb, dspool, (u32)fi * DT_MAX + dt_n[fi], dt_qf);
			vkCmdEndQuery(cb, dspool, (u32)fi * DT_MAX + dt_n[fi]);
		}
		dt_n[fi]++;
	}
#endif
	n_renders++; n_px += (double)r_ri.renderArea.extent.width * r_ri.renderArea.extent.height;
}

static void set_viewport_scissor(void) {
	VkViewport v;
	VkRect2D sc;
	float x = (float)(int)dev.vp[0], y = (float)(int)dev.vp[1], w = (float)dev.vp[2], h = (float)dev.vp[3];
	if (in_fx) { /* (half resolution: the same picture, half the pixels) */
		float sx = (float)cur_extent.width / (float)fx_scene->w, sy = (float)cur_extent.height / (float)fx_scene->h;
		x *= sx; w *= sx; y *= sy; h *= sy;
	}
	if (up_kx != 1 || up_ky != 1) { x *= up_kx; w *= up_kx; y *= up_ky; h *= up_ky; } /* (a stand-in: the same picture, more pixels -- XRC_INTERNAL_RES) */
	if (r_il) { y = (y - (float)il_par + 0.5f) * 0.5f; h *= 0.5f; } /* (vk_il.h: the field, a frame of parity p its rows 2j + p) */
#ifndef XRC_NO_TOOLS
	{ /* (XRC_IL_SQUASH=N, tools, a measurement only: the fields' 3D N times flatter still -- what of a pass does not scale with its rows) */
		static int sq = -1;
		if (sq < 0) sq = xrc_tool_env("XRC_IL_SQUASH") ? atoi(xrc_tool_env("XRC_IL_SQUASH")) : 0;
		if (r_il && sq > 1) { y /= (float)sq; h /= (float)sq; }
	}
#endif
	v.x = x; v.y = y + h; v.width = w; v.height = -h;
	v.minDepth = f32(dev.vp[4]); v.maxDepth = f32(dev.vp[5]);
	vkCmdSetViewport(cb, 0, 1, &v);
	sc.offset.x = 0; sc.offset.y = 0; sc.extent = cur_extent;
	if (r_il) sc.extent = r_ri.renderArea.extent;
	if (dev.rs[174]) { /* SCISSORTESTENABLE: RECT left top right bottom */
		int l = (int)dev.scissor[0], t = (int)dev.scissor[1], r = (int)dev.scissor[2], b = (int)dev.scissor[3];
		if (in_fx) { /* (the effects' image: half or quarter size -- hfx_div, as fx_scene to cur_extent) */
			int dv = cur_extent.width ? (int)((fx_scene->w + cur_extent.width - 1) / cur_extent.width) : 2;
			if (dv < 1) dv = 1;
			l /= dv; t /= dv; r = (r + dv - 1) / dv; b = (b + dv - 1) / dv;
		}
		if (up_kx != 1 || up_ky != 1) { l = (int)floorf(l * up_kx); t = (int)floorf(t * up_ky); r = (int)ceilf(r * up_kx); b = (int)ceilf(b * up_ky); }
		if (r_il) { t = t > 0 ? (t - il_par + 1) / 2 : 0; b = b > 0 ? (b - il_par + 1) / 2 : 0; } /* (vk_il.h: the field's rows -- 2j + parity within t..b) */
		if (l < 0) l = 0;
		if (t < 0) t = 0;
		if (r > (int)sc.extent.width) r = (int)sc.extent.width;
		if (b > (int)sc.extent.height) b = (int)sc.extent.height;
		sc.offset.x = l; sc.offset.y = t;
		sc.extent.width = r > l ? (u32)(r - l) : 0; sc.extent.height = b > t ? (u32)(b - t) : 0;
	}
	if (xt(1024) && dev.rs[7]) sc.extent.width = sc.extent.height = 0; /* (tools: vertices only) */
	vkCmdSetScissor(cb, 0, 1, &sc);
}

/* vertices per primitive count */
static u32 vcount(u32 type, u32 n) {
	switch (type) {
	case 1: return n;
	case 2: return 2 * n;
	case 3: return n + 1;
	case 4: return 3 * n;
	case 5: case 6: return n + 2;
	default: return 0;
	}
}
/* D3D's DEPTHBIAS is in depth units (the offset itself); Vulkan's constant factor is in units of r, the format's least
 * representable difference. With VK_EXT_depth_bias_control: its float representation (r = 1: the bias as it is), else
 * r forced to 2^-n of the attachment's bits (UNORM: 16 / 24; float: its 24 mantissa bits) -- exact where the device can.
 * Without: scaled by the game's depth format -- D16 2^16, D24 (on D32F too, when the GPU has no D24) 2^24, and the game's
 * own float formats 2^23 (DXVK's: r varies with the depth there). XRC_VK_DEPTH_BIAS=0: 2^24 for every format, as before. */
static int dbias_mode(void) { static int m = -1; if (m < 0) m = !(xrc_getenv("XRC_VK_DEPTH_BIAS") && !atoi(xrc_getenv("XRC_VK_DEPTH_BIAS"))); return m; }
static float dbias_scale(u32 d3dfmt, u32 vkfmt) {
	if (!dbias_mode()) return 16777216.0f;
	if (vkr_vkCmdSetDepthBias2EXT) {
		if (dbc_rep == VK_DEPTH_BIAS_REPRESENTATION_FLOAT_EXT) return 1.0f;
		return vkfmt == VK_FORMAT_D16_UNORM || vkfmt == VK_FORMAT_D16_UNORM_S8_UINT ? 65536.0f : 16777216.0f;
	}
	switch (d3dfmt) {
	case 80: return 65536.0f;          /* D16 */
	case 82: case 83: return 8388608.0f; /* D32F_LOCKABLE, D24FS8 */
	default: return 16777216.0f;       /* the D24 ones (and D32, D15S1: made D24) */
	}
}
static VkPrimitiveTopology topo_of(u32 type) {
	switch (type) {
	case 1: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
	case 2: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
	case 3: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
	case 5: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
	default: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; /* (fans become lists) */
	}
}

static unsigned long long nskipped;
static void skip(const char *why) {
	static unsigned long long warned;
	nskipped++;
	CAP(cap_note("a draw skipped: %s", why));
	if (warned < 20) { warned++; xrc_log("xrc: vulkan: a draw skipped: %s\n", why); }
}

/* the vertex and the pixel shader's constants: their blocks in this frame's ring (set 1, dynamic offsets) */
static void bind_consts(VkDeviceSize vs_off, VkDeviceSize ps_off) {
	uint32_t o[2] = {(uint32_t)vs_off, (uint32_t)ps_off};
	vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, playout, 1, 1, &F->uset, 2, o);
}
static void be_draw2(int method, const u32 *a);
#ifndef XRC_NO_TOOLS
static unsigned dbg_trace_left, dbg_tr_draws, dbg_tr_skin, dbg_tr_prims; /* (dbg_cmd_poll "trace N") */
#endif
#ifndef XRC_NO_TOOLS
static void cap_draw(int method, const Obj *vso, const Obj *pso, u32 type, u32 np, u32 nv, const PKey *key);
#endif
static void be_draw(int method, const u32 *a) {
#ifndef XRC_NO_TOOLS
	int timed = vlog || hitch_ms || xrc_prof_on; /* (timed only for a report that shows it: two clock reads a draw) */
#else
	int timed = vlog;
#endif
	double t = timed ? now_ms() : 0;
	be_draw2(method, a);
#ifndef XRC_NO_TOOLS
	if (pp_open) pp[fi][pp_n[fi]].draws++;
#endif
	if (timed) { double dt = now_ms() - t; draw_ms += dt; HC(draw, dt); }
	HC(ndraw, 1);
}
static int fx_wanted(const PKey *key, const Shader *ps, u32 type);
static int fx_begin(void);
static double n_fx, n_fx_seg;
#define start_render() (fx_use ? (fx_begin() || (fx_use = 0, begin_render())) : begin_render())
/* A draw's objects -- shaders, declaration, index / vertex buffers, targets, textures: ~20 -- are each a chain of cache
 * misses (the guest object's marker and index, its Obj, then the backend's Res / Shader), mostly not in the cache by
 * the time of the draw (the game's own work in between evicts them). Resolved one by one, between the draw's other
 * work, they come one after another: ~1000 samples a battle profile in obj_of alone. Here every bound one is fetched
 * first, a level at a time across all of them -- the misses of a level overlap. XRC_VK_NO_PREFETCH=1: not.
 * (With Dev's Obj caches -- hle_d3d9.h dev_tex() ... -- the guest blocks are not read: the Objs are fetched from them) */
static void draw_prefetch(void) {
	static int off = -1;
	u32 g[64], n = 0, m = 0, k;
	const char *h[64];
	if (off < 0) off = xrc_getenv("XRC_VK_NO_PREFETCH") != 0;
	if (off) return;
	if (__builtin_expect(d3_ocache, 1)) {
#define PF_O(x) do { const char *o_ = (const char *)(x); if (o_) { __builtin_prefetch(o_); __builtin_prefetch(o_ + 64); __builtin_prefetch(o_ + 127); h[m++] = o_; } } while (0)
		PF_O(dev.vso); PF_O(dev.pso); PF_O(dev.declo); PF_O(dev.ibo); PF_O(dev.dso);
		for (k = 0; k < 4; k++) PF_O(dev.rto[k]);
		for (k = 0; k < 20; k++) PF_O(dev.texo[k]);
		for (k = 0; k < 16; k++) PF_O(dev.vbo[k]);
#undef PF_O
		goto hosts;
	}
#define PF_G(x) do { if (x) g[n++] = (x); } while (0)
	PF_G(dev.vs); PF_G(dev.ps); PF_G(dev.decl); PF_G(dev.ib); PF_G(dev.ds);
	for (k = 0; k < 4; k++) PF_G(dev.rt[k]);
	for (k = 0; k < 20; k++) PF_G(dev.tex[k]);
	for (k = 0; k < 16; k++) PF_G(dev.stream[k][0]);
#undef PF_G
	for (k = 0; k < n; k++) __builtin_prefetch(xrc_mem + g[k] + 4);
	for (k = 0; k < n; k++) { /* (obj_of's checks) */
		u32 i = M32(g[k] + 4);
		if (M32(g[k] + 8) == 0xd3d90b1eu && i && i < d3_nobjs) {
			const char *o = (const char *)&d3_ochunks[i / 1024u][i % 1024u];
			__builtin_prefetch(o); __builtin_prefetch(o + 64); __builtin_prefetch(o + 127);
			h[m++] = o;
		}
	}
hosts:
	for (k = 0; k < m; k++) {
		const Obj *o = (const Obj *)h[k];
		const char *x = (const char *)o->host;
		if (x) { __builtin_prefetch(x); __builtin_prefetch(x + 64); __builtin_prefetch(x + 128); __builtin_prefetch(x + 192); }
	}
}
#ifndef XRC_NO_TOOLS
static void rp_list_draw(int method, u32 type, u32 np, u32 nidx, u32 nv, u32 ninst, const Shader *vs, const Shader *ps, const Obj *pso, const Obj *vso, const PKey *key, Res *const *tx);
#endif
static void be_draw2(int method, const u32 *a) {
	if (ph_hud_frame == frame_no && ph_active) return; /* (vk_photo.h: the free camera's picture without the HUD -- the draws after the 3D image went into the HUD's surface) */
	draw_prefetch();
	il_force = 0;
	u32 type = a[0], np, nv, base_vertex = 0, first = 0, nidx = 0, min_index = 0, ib_off = 0, k;
	int indexed = method == 1 || method == 3, isz = 2;
	Obj *vso = dev_vs(), *pso = dev_ps(), *decl = dev_decl();
	Shader *vs, *ps;
	PKey key;
	VkPipeline pipe;
	VkBuffer vbuf[16];
	VkDeviceSize voff[16];
	u32 used_streams = 0;
	VkBuffer ibuf = VK_NULL_HANDLE;
	VkDeviceSize ioff = 0;
	VkIndexType itype = VK_INDEX_TYPE_UINT16;
	u32 noa = 0; /* (the render targets without alpha in D3D) */
	u32 ninst = 1, inst_streams = 0; /* (instancing: how many instances; the streams read per instance) */
	u32 zd3d = 0; /* (the depth surface's D3D format: dbias_scale) */
	switch (method) {
	case 0: np = a[2]; nv = vcount(type, np); first = a[1]; break;                               /* type start count */
	case 1: np = a[5]; nidx = vcount(type, np); base_vertex = a[1]; min_index = a[2]; nv = a[3]; first = a[4]; break; /* type base min nv start count */
	case 2: np = a[1]; nv = vcount(type, np); break;                                              /* type count data stride */
	default: np = a[3]; nidx = vcount(type, np); min_index = a[1]; nv = a[2]; isz = a[5] == 102 ? 4 : 2; break; /* type min nv count idata ifmt vdata stride */
	}
	if (!np || (!nv && !indexed)) return;
	{ /* XRC_NO_SHADOWS=1 (the launcher's Shadow Resolution: Off): nothing drawn into the shadow maps -- the game's square
	   * R32F targets of its -Shadow size (its global at 026e4f3c); their clears stay (no shadow anywhere) */
		static int no_shadows = -1;
		static unsigned g;
		if (no_shadows < 0 || XRC_ENV_CHANGED(g)) no_shadows = xrc_getenv("XRC_NO_SHADOWS") && atoi(xrc_getenv("XRC_NO_SHADOWS")) ? 1 : 0; /* (the in-game menu: at once) */
		if (no_shadows && !DBG_OFF(DBG_SHADOWS)) {
			Obj *s0 = dev_rt(0);
			u32 f, l, n = M32(0x026e4f3cu);
			Res *r0 = s0 ? surface_image(s0, &f, &l) : 0;
			if (r0 && r0->d3dfmt == 114 /* R32F */ && dim(r0->w, l) == n && dim(r0->h, l) == n) { CAP(cap_note("a draw skipped: into a shadow map (Shadows Off: R32F %ux%u, img %p)", n, n, (void *)r0->img)); return; }
		}
	}
	{ static int nd = -1; if (nd < 0) nd = xrc_tool_env("XRC_VK_NODRAW") != 0; if (nd) return; } /* (debugging) */
	if (!vso || !pso) { skip("fixed-function (no shader)"); return; }
	if (!decl) { skip("FVF (no declaration)"); return; }
	vs = shader_of(vso);
	ps = ps_force ? ps_force : shader_of(pso);
	if (!vs || !ps) { CAP(cap_note("a draw skipped: its %s shader is not translated", !vs ? "vertex" : "pixel")); return; }
	/* D3D9 instancing (2026-12-01; skipped before -- XIII-2's rain streaks are drawn so, players saw no rain at all):
	 * stream 0 D3DSTREAMSOURCE_INDEXEDDATA | n, the other streams D3DSTREAMSOURCE_INSTANCEDATA | 1 (a step per
	 * instance) -- a DrawIndexedPrimitive only, as in D3D9 (the others ignore it) */
	if (method == 1 && (dev.freq[0] & 0x40000000u)) {
		ninst = dev.freq[0] & 0x3fffffffu;
		if (!ninst) ninst = 1;
		for (k = 1; k < 15; k++) if (dev.freq[k] & 0x80000000u) {
			if ((dev.freq[k] & 0x3fffffffu) > 1) { skip("instancing with a step over 1"); return; }
			inst_streams |= 1u << k;
		}
		{ static int said; if (!said++) xrc_log("xrc: vulkan: instanced draws (%u instances, streams %04x per instance)\n", ninst, inst_streams); }
	} else if (dev.freq[0] & 0x80000000u) { skip("instancing: stream 0 per instance"); return; }
	if (type == 6 && np > 21845) { skip("a fan too large"); return; }
	/* textures first (their uploads end a rendering) */
	{
		il_fs_begin(ps->sm != 0);
		for (k = 0; k < 20; k++) {
			Obj *t = (k < 16 ? ps : vs)->info.sampler[k] ? dev_tex(k) : 0; /* (only the stages the shaders sample: an
			                                                                         * unsampled one is not read, nor its depth) */
			Res *tr = tx_overs && k < 16 && tx_over[k] ? tx_over[k] : t && (t->kind == K_TEX || t->kind == K_CUBE || t->kind == K_VTEX) ? texture_ready(t) : 0;
			if (npcl && tr) clears_flush(tr);
			if (tr && !il_fs_try(sampled_as(tr), k)) { il_why = "sampled"; il_read(tr); il_read(sampled_as(tr)); } /* (vk_il.h: drawn interlaced: the whole image woven -- or its field read: il_fs_try) */
			if (tr && tr->depth) ZREAD(tr);
			if (tr) { Res *sr = sampled_as(tr); if ((sr->fz_watch | sr->fz_stale) && !(tx_overs && (sr == tx_over[k < 16 ? k : 0] || tr == tx_over[k < 16 ? k : 0]))) fz_read(sr); }
		}
	}
	memset(&key, 0, sizeof key);
	key.vs = vs->serial; key.ps = ps->serial;
	/* vertex input: the shader's v# from the declaration's elements of the same semantic (vcache: the last ones, per
	 * vertex shader and declaration -- a declaration never changes; XRC_VK_NO_VCACHE=1: found every draw) */
	{
		static struct { u32 vs, decl; u8 nattr, zero_bind; u16 used; __typeof__(key.attr[0]) attr[16]; } vcache[64];
		static int no_vcache = -1;
		const Sm3Info *vi = &vs->info;
		u32 nel = decl->size ? decl->size - 1 : 0, v, zero_bind = 0, vh = (vs->serial * 31u + decl->serial) & 63u;
		if (no_vcache < 0) no_vcache = xrc_getenv("XRC_VK_NO_VCACHE") != 0;
		if (!no_vcache && vcache[vh].vs == vs->serial && vcache[vh].decl == decl->serial) {
			key.nattr = vcache[vh].nattr;
			xrc_memcpy(key.attr, vcache[vh].attr, sizeof key.attr[0] * key.nattr);
			used_streams = vcache[vh].used;
			zero_bind = vcache[vh].zero_bind;
			v = 16; /* (found) */
		} else v = 0;
		{ int vmiss = v == 0;
		for (; v < 16; v++) {
			u32 e;
			int found = 0;
			if (!(vi->in_mask & (1u << v))) continue;
			for (e = 0; e < nel; e++) {
				u32 p = decl->mem + 8 * e;
				if (M8(p + 6) == vi->in_usage[v] && M8(p + 7) == vi->in_index[v] && M8(p + 4) <= 16) {
					u32 s = M16(p);
					if (s >= 15) break;
					key.attr[key.nattr].loc = (u8)v;
					key.attr[key.nattr].bind = (u8)s;
					key.attr[key.nattr].fmt = M8(p + 4);
					key.attr[key.nattr].off = M16(p + 2);
					key.nattr++;
					used_streams |= 1u << s;
					found = 1;
					break;
				}
			}
			if (!found) { /* (not in the declaration: (0,0,0,0) from binding 15) */
				key.attr[key.nattr].loc = (u8)v; key.attr[key.nattr].bind = 15; key.attr[key.nattr].fmt = 255; key.attr[key.nattr].off = 0;
				key.nattr++;
				zero_bind = 1;
			}
		}
		if (vmiss && !no_vcache) {
			vcache[vh].vs = vs->serial; vcache[vh].decl = decl->serial; vcache[vh].nattr = key.nattr;
			xrc_memcpy(vcache[vh].attr, key.attr, sizeof key.attr[0] * key.nattr);
			vcache[vh].used = (u16)used_streams; vcache[vh].zero_bind = (u8)zero_bind;
		} }
		for (k = 0; k < 15; k++) if (used_streams & (1u << k)) {
			key.bind[key.nbind].slot = (u8)k;
			key.bind[key.nbind].stride = (u16)(method >= 2 ? (k == 0 ? (method == 2 ? a[3] : a[7]) : dev.stream[k][2]) : dev.stream[k][2]);
			key.bind[key.nbind].pad = (u8)((inst_streams >> k) & 1u); /* (1: per instance) */
			key.nbind++;
		}
		if (zero_bind) { key.bind[key.nbind].slot = 15; key.bind[key.nbind].stride = 0; key.nbind++; }
	}
	/* vertex data: streamed (dynamic buffers, UP data: copied from the draw's first vertex on) or the static buffer
	 * (bound at that vertex): every stream starts at first_v, the draw numbers its vertices from there */
	{
		u32 first_v = method == 1 ? base_vertex + min_index : method == 0 ? first : 0;
		u32 vcopied = 0; /* (the streams copied from the draw's first vertex on: not offset to it below) */
		if (F->ring_used > RING / 4 * 3) flush_wait(); /* (a draw's ring allocations never wrap) */
		for (k = 0; k < 15; k++) {
			Obj *vb;
			u32 stride, off;
			if (!(used_streams & (1u << k))) continue;
			if (method >= 2) {
				u32 data = method == 2 ? a[2] : a[6];
				void *p;
				stride = method == 2 ? a[3] : a[7];
				if (k != 0) { skip("an UP draw with more than one stream"); return; }
				voff[k] = draw_alloc((VkDeviceSize)stride * (nv + min_index), &p, &vbuf[k]);
				xrc_memcpy(p, xrc_mem + data, (size_t)stride * (nv + min_index));
				vcopied |= 1u << k;
				continue;
			}
			vb = dev_vb(k);
			if (!vb || vb->kind != K_VB || !vb->mem) { skip("a stream without a vertex buffer"); return; }
			off = dev.stream[k][1];
			stride = dev.stream[k][2];
			if (inst_streams & (1u << k)) { /* (per instance: from the stream's offset, an element an instance) */
				u32 n = ninst * stride;
				if (off >= vb->size) { skip("instances outside their buffer"); return; }
				if (off + n > vb->size) n = vb->size - off;
				if (streamed(vb)) {
					void *p;
					voff[k] = draw_alloc(n ? n : 4, &p, &vbuf[k]);
					xrc_memcpy(p, xrc_mem + vb->mem + off, n);
				} else {
					Res *r = buffer_ready(vb);
					vbuf[k] = r->buf;
					voff[k] = off;
				}
				vcopied |= 1u << k; /* (not moved to first_v below) */
				continue;
			}
			if (streamed(vb)) {
				u32 lo = off + first_v * stride, n = nv * stride;
				void *p;
				if (lo >= vb->size) { skip("vertices outside their buffer"); return; }
				if (lo + n > vb->size) n = vb->size - lo;
				voff[k] = draw_alloc(n ? n : 4, &p, &vbuf[k]);
				xrc_memcpy(p, xrc_mem + vb->mem + lo, n);
				vcopied |= 1u << k;
			} else {
				Res *r = buffer_ready(vb);
				vbuf[k] = r->buf;
				voff[k] = off;
			}
		}
		/* (the static buffers: bound at vertex first_v, like the streamed copies) */
		if (method <= 1)
			for (k = 0; k < 15; k++) if ((used_streams & ~vcopied & (1u << k))) voff[k] += (VkDeviceSize)first_v * dev.stream[k][2];
		if (key.nbind && key.bind[key.nbind - 1].slot == 15) {
			void *p;
			VkDeviceSize zoff = ring_alloc(16, 16, &p);
			memset(p, 0, 16);
			vbuf[15] = F->ring; voff[15] = zoff;
			used_streams |= 1u << 15;
		}
		/* indices */
		if (indexed) {
			u32 isrc, n = nidx * (u32)isz;
			void *p;
			if (method == 1) {
				Obj *ib = dev_ib();
				if (!ib || ib->kind != K_IB || !ib->mem) { skip("no index buffer"); return; }
				isz = ib->fmt == 102 ? 4 : 2;
				n = nidx * (u32)isz;
				ib_off = first * (u32)isz;
				if (ib_off + n > ib->size) { skip("indices outside their buffer"); return; }
				isrc = ib->mem + ib_off;
				if (!streamed(ib) && type != 6) {
					Res *r = buffer_ready(ib);
					ibuf = r->buf; ioff = ib_off;
				}
			} else isrc = a[4];
			itype = isz == 4 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
			if (!ibuf) {
				if (type == 6) { /* a fan: as a list */
					u32 t;
					n = np * 3 * (u32)isz;
					ioff = draw_alloc(n, &p, &ibuf);
					for (t = 0; t < np; t++) {
						if (isz == 4) {
							u32 *o = (u32 *)p + 3 * t;
							o[0] = M32(isrc); o[1] = M32(isrc + 4 * (t + 1)); o[2] = M32(isrc + 4 * (t + 2));
						} else {
							uint16_t *o = (uint16_t *)p + 3 * t;
							o[0] = M16(isrc); o[1] = M16(isrc + 2 * (t + 1)); o[2] = M16(isrc + 2 * (t + 2));
						}
					}
					nidx = np * 3;
				} else {
					ioff = draw_alloc(n, &p, &ibuf);
					xrc_memcpy(p, xrc_mem + isrc, n);
				}
			}
		} else if (type == 6) { /* a non-indexed fan: list indices */
			void *p;
			u32 t;
			ioff = draw_alloc((VkDeviceSize)np * 3 * 2, &p, &ibuf);
			for (t = 0; t < np; t++) { uint16_t *o = (uint16_t *)p + 3 * t; o[0] = 0; o[1] = (uint16_t)(t + 1); o[2] = (uint16_t)(t + 2); }
			itype = VK_INDEX_TYPE_UINT16;
			nidx = np * 3;
			indexed = 2;
		}
		key.topo = (u8)topo_of(type);
		{
			/* render targets */
			u32 n = 0;
			noa = 0;
			for (k = 0; k < 4; k++) {
				Obj *s = dev_rt(k);
				u32 face, level;
				Res *r;
				if (!s) continue;
				r = surface_image(s, &face, &level);
				if (!r || r->depth) continue;
				key.rtf[n] = r->fmt;
				if (!r->blend_ok) key.be |= (u8)(1 << (4 + n));
				switch (r->d3dfmt) { case 22: case 23: case 24: case 33: case 34: case 50: case 111: case 112: case 114: case 115: noa++; } /* (no alpha in D3D) */
				key.wm[n] = (u8)((k == 0 ? dev.rs[168] : dev.rs[190 + k - 1]) & 0xf);
				n++;
			}
			key.nrt = (u8)n;
			{
				Obj *s = dev_ds();
				u32 face, level;
				Res *r = s ? surface_image(s, &face, &level) : 0;
				key.dsf = r && r->depth ? r->fmt : 0;
				zd3d = r && r->depth ? r->d3dfmt : 0;
			}
		}
		key.cull = (u8)dev.rs[22];
		key.fill = (u8)dev.rs[8];
		key.dbias = dev.rs[195] || dev.rs[175];
#ifndef XRC_NO_TOOLS
		if (key.dbias && vlog) { /* (which draws use a depth bias, and on what: the first 24 different ones) */
			static u32 seen[24][4]; static int nseen;
			Obj *o0 = dev_rt(0); u32 f0 = 0, l0 = 0; Res *r0 = o0 ? surface_image(o0, &f0, &l0) : 0;
			u32 v[4] = {dev.rs[195], dev.rs[175], r0 ? r0->d3dfmt : 0, (r0 ? r0->w : 0) << 16 | (r0 ? r0->h : 0)};
			int q; for (q = 0; q < nseen; q++) if (!memcmp(seen[q], v, sizeof v)) break;
			if (q == nseen && nseen < 24) { memcpy(seen[nseen++], v, sizeof v); fprintf(stderr, "xrc: vulkan: depth bias %g slope %g: rt fmt %u %ux%u, depth vk fmt %u\n", (double)f32(v[0]), (double)f32(v[1]), v[2], v[3] >> 16, v[3] & 0xffff, key.dsf); }
		}
#endif
		key.zt = dev.rs[7] && key.dsf;
		key.zw = key.zt && dev.rs[14];
		key.zf = (u8)dev.rs[23];
		key.st = dev.rs[52] && key.dsf;
		if (key.st) {
			key.sf[0][0] = (u8)dev.rs[53]; key.sf[0][1] = (u8)dev.rs[54]; key.sf[0][2] = (u8)dev.rs[55]; key.sf[0][3] = (u8)dev.rs[56];
			if (dev.rs[185]) { key.sf[1][0] = (u8)dev.rs[186]; key.sf[1][1] = (u8)dev.rs[187]; key.sf[1][2] = (u8)dev.rs[188]; key.sf[1][3] = (u8)dev.rs[189]; }
			else memcpy(key.sf[1], key.sf[0], 4);
		}
		if (dev.rs[27]) {
			key.be |= 1;
			key.sb = (u8)dev.rs[19]; key.db = (u8)dev.rs[20]; key.bo = (u8)dev.rs[171];
			if (dev.rs[206]) { key.sba = (u8)dev.rs[207]; key.dba = (u8)dev.rs[208]; key.boa = (u8)dev.rs[209]; }
			else { key.sba = key.sb; key.dba = key.db; key.boa = key.bo; }
			/* (targets without alpha in D3D -- X8R8G8B8, X1R5G5B5 ... -- whose images have one: D3D reads their alpha as 1,
			 * so DESTALPHA is ONE and INVDESTALPHA ZERO -- the image's alpha channel holds whatever was written into it.
			 * Only when all the targets are such (one blend state). XRC_VK_NOALPHA_DEST=0: not done) */
			if (noa && noa == key.nrt) {
				static int on = -1;
				if (on < 0) on = !(xrc_getenv("XRC_VK_NOALPHA_DEST") && !atoi(xrc_getenv("XRC_VK_NOALPHA_DEST")));
				if (on) {
#define NOA(f) ((f) == 7 ? 2 : (f) == 8 ? 1 : (f)) /* (D3DBLEND_DESTALPHA -> ONE, INVDESTALPHA -> ZERO) */
					key.sb = (u8)NOA(key.sb); key.db = (u8)NOA(key.db); key.sba = (u8)NOA(key.sba); key.dba = (u8)NOA(key.dba);
#undef NOA
				}
			}
		}
		if (!key.nrt && !key.dsf) { skip("no render target"); return; }
#ifndef XRC_NO_TOOLS
		{ /* XRC_VK_FXDUMP=P (tools): every P-th frame's blended draws that test depth without writing it -- the effects */
			static long fx_at = -2;
			if (fx_at == -2) fx_at = xrc_tool_env("XRC_VK_FXDUMP") ? atol(xrc_tool_env("XRC_VK_FXDUMP")) : -1;
			if (fx_at > 0 && (long)frame_no % fx_at == 0 && (key.be & 1) && key.zt && !key.zw) {
				Obj *r0o = dev_rt(0);
				u32 f0, l0, kk;
				Res *r0 = r0o ? surface_image(r0o, &f0, &l0) : 0;
				char tx[256]; int tl = 0;
				for (kk = 0; kk < 16; kk++) if (ps->info.sampler[kk]) {
					Obj *t = dev_tex(kk);
					Res *tr = t && (t->kind == K_TEX || t->kind == K_CUBE || t->kind == K_VTEX) ? image_of(t) : 0;
					tl += snprintf(tx + tl, sizeof tx - (size_t)tl, " s%u=%ux%u/f%u%s", kk, tr ? tr->w : 0, tr ? tr->h : 0, tr ? tr->d3dfmt : 0, tr && tr->depth ? "D" : "");
					if (tl > 200) break;
				}
				fprintf(stderr, "xrc: fx %llu: rt %ux%u f%u vs %u ps %u prim %u n %u blend %u/%u/%u a %u/%u/%u sep %u wm %x at %u zf %u ps-vpos %d kill %d psize %u sprite %u%s\n",
				        (unsigned long long)frame_no, r0 ? r0->w : 0, r0 ? r0->h : 0, r0 ? r0->d3dfmt : 0, vs->serial, ps->serial, type, np,
				        key.sb, key.db, key.bo, key.sba, key.dba, key.boa, dev.rs[206], dev.rs[168], key.at, key.zf, ps->info.uses_vpos, ps->info.kills,
				        dev.rs[154], dev.rs[156], tx);
			}
		}
#endif
		fx_use = fx_wanted(&key, ps, type);
		{
			int waiting;
			{ /* the alpha test (as the push constants below say it) */
				int af = dev.rs[15] ? (int)dev.rs[25] : 8;
				int amd = dev.rs[154] == FOURCC('A', '2', 'M', '1'), nv = dev.rs[181] == FOURCC('A', 'T', 'O', 'C');
				il_force = il_now() + 1; /* (vk_il.h: an interlaced rendering -- decided for the pipeline, kept by begin_render) */
				key.ms = il_force > 1 ? 1 : (u8)rt_samples(); /* (vk_il.h: the fields one sample) */
				/* alpha to coverage, as the drivers (and DXVK) do the two hacks: ATI's POINTSIZE 'A2M1' on its own, NVIDIA's
				 * ADAPTIVETESS_Y 'ATOC' only with the alpha test enabled -- and then in place of the test. The game (which is
				 * told it has an NVIDIA GPU) sets both for its hair and eyelashes, with the alpha test on: that was a hard
				 * cutout here before, the test kept and no coverage. With one sample there is no coverage: the game's own test,
				 * or (test off) one at 0.5 */
				if (key.ms > 1 && il_force < 2 && (amd || (nv && af != 8))) { key.a2c = 1; af = 8; }
				else if ((key.ms <= 1 || il_force > 1) && af == 8 && (amd || nv)) af = 7;
				static int at_all = -1; /* (XRC_VK_ALPHA_ALWAYS=1, tools builds: every draw with the test, as before -- to compare) */
				if (at_all < 0) at_all = xrc_tool_env("XRC_VK_ALPHA_ALWAYS") != 0;
				key.at = af != 8 || at_all;
			}
			if (ps->mod_nz && zout_drop()) { /* (see zout_drop) */
				Obj *so = dev_ds();
				u32 f, l;
				Res *dr = so ? surface_image(so, &f, &l) : 0;
				if (dr && dr->depth && (!dr->zread || frame_no > dr->zread + 120)) key.nz = 1;
			}
			if (il_force > 1 && ps_il_module(ps, 0)) key.nz |= 2; /* (vk_il.h: the pixel shader's interlaced variant) */
			KEY_FSM(key) = (u16)il_fsmask; /* (vk_il.h field sampling: its variant) */
#ifndef XRC_NO_TOOLS
			{ /* XRC_VK_ATRACE=1 (tools): each new combination of the alpha test / coverage hack states, once */
				static int on = -1;
				static u32 seen[512][4];
				static int nseen;
				if (on < 0) on = xrc_tool_env("XRC_VK_ATRACE") != 0;
				if (on && (dev.rs[15] || dev.rs[154] == FOURCC('A', '2', 'M', '1') || dev.rs[181] == FOURCC('A', 'T', 'O', 'C'))) {
					u32 sig[4], i;
					sig[0] = ps->serial; sig[1] = dev.rs[15] | dev.rs[25] << 1 | (dev.rs[24] & 0xff) << 5 | (u32)(dev.rs[154] == FOURCC('A', '2', 'M', '1')) << 13 | (u32)(dev.rs[181] == FOURCC('A', 'T', 'O', 'C')) << 14;
					sig[2] = dev.rs[27] | dev.rs[19] << 1 | dev.rs[20] << 6 | dev.rs[7] << 11 | dev.rs[14] << 13 | dev.rs[23] << 14 | (dev.rs[168] & 15) << 18;
					sig[3] = key.ms | key.a2c << 8 | key.at << 9 | vs->serial << 10;
					for (i = 0; i < (u32)nseen && memcmp(seen[i], sig, sizeof sig); i++) {}
					if (i == (u32)nseen && nseen < 512) {
						memcpy(seen[nseen++], sig, sizeof sig);
						fprintf(stderr, "xrc atrace f%llu: vs %u ps %u ATE %u func %u ref %u A2M1 %d ATOC %d | blend %u %u/%u | z %u zw %u zf %u cw %x | ms %u a2c %u at %u kills %d\n",
						        (unsigned long long)frame_no, vs->serial, ps->serial, dev.rs[15], dev.rs[25], dev.rs[24] & 0xff, dev.rs[154] == FOURCC('A', '2', 'M', '1'),
						        dev.rs[181] == FOURCC('A', 'T', 'O', 'C'), dev.rs[27], dev.rs[19], dev.rs[20], dev.rs[7], dev.rs[14], dev.rs[23], dev.rs[168] & 15,
						        key.ms, key.a2c, key.at, ps->info.kills);
					}
				}
			}
#endif
			pipe = pipeline_for(&key, vs, ps, &waiting);
			if (fu_dry) { fu_dry = pipe ? 2 : 3; il_force = 0; return; } /* (vk_fuse.h: only whether it is there) */
			if (!pipe) { if (waiting) { nskipped++; HC(nskip, 1); CAP(cap_note("a draw skipped: its pipeline is still being made")); } else skip("the pipeline failed"); return; }
#ifndef XRC_NO_TOOLS
			if (pp_open) { /* (what the draws of a pass do that costs: XRC_VK_PASSES) */
				PPass *q = &pp[fi][pp_n[fi]];
				q->n_at += key.at; q->n_zout += ps->info.writes_depth && !(key.nz & 1); q->n_blend += key.be & 1; q->n_zt += key.zt; q->n_zw += key.zw;
				if (!PP_QUIET && pp_rec[fi]) { /* (the pixel shaders of a rendering and what they sample, once a shader a rendering) */
					static u32 seen_pass = ~0u, seen[64], nseen;
					u32 k2, t2;
					if (seen_pass != pp_n[fi] + 1000u * (u32)fi) { seen_pass = pp_n[fi] + 1000u * (u32)fi; nseen = 0; }
					for (k2 = 0; k2 < nseen && seen[k2] != ps->serial; k2++) {}
					if (k2 == nseen && nseen < 64) {
						char tl[600];
						int o2 = 0;
						seen[nseen++] = ps->serial;
						tl[0] = 0;
						for (t2 = 0; t2 < 20 && o2 < 500; t2++) {
							Obj *to = dev_tex(t2);
							Res *tr = to && to->host ? res_of(to) : 0;
							if (tr) o2 += snprintf(tl + o2, sizeof tl - (size_t)o2, " s%u=%08x(%ux%u f%u%s)", t2, dev.tex[t2], tr->w, tr->h, tr->d3dfmt, tr->depth ? " depth" : "");
						}
						fprintf(stderr, "xrc: vulkan: (the frame of the renderings below) rendering %u uses ps %u vs %u blend %d %u/%u zt %d wm %x rtf %u:%s\n", pp_n[fi], ps->serial, vs->serial,
						        key.be & 1, key.sb, key.db, key.zt, key.wm[0], key.rtf[0], tl);
					}
				}
			}
			{ /* XRC_VK_DUMP_SHADERS=dir: each vertex + pixel shader pair's bytecode, once (vs_<serial>.bin, ps_<serial>.bin) */
				static const char *dd = (const char *)1;
				static u8 done[8192];
				if (dd == (const char *)1) dd = xrc_tool_env("XRC_VK_DUMP_SHADERS");
				if (dd && ps->serial < sizeof done * 8 / 2 && !(done[ps->serial / 8] & (1 << (ps->serial % 8)))) {
					char fn[1024];
					FILE *f;
					Obj *ob[2];
					int k3;
					ob[0] = dev_vs(); ob[1] = dev_ps();
					done[ps->serial / 8] |= (u8)(1 << (ps->serial % 8));
					for (k3 = 0; k3 < 2; k3++) {
						if (!ob[k3]) continue;
						snprintf(fn, sizeof fn, "%s/%s_%u_%u%s.bin", dd, k3 ? "ps" : "vs", ps->serial, k3 ? ps->serial : vs->serial, ps->info.writes_depth ? "_zout" : "");
						if ((f = fopen(fn, "wb")) != 0) { fwrite(xrc_mem + ob[k3]->mem, 1, ob[k3]->size, f); fclose(f); }
					}
				}
			}
#endif
		}
		/* constants: the shader's block (c, i, b) */
		{
			VkDeviceSize uoff[2];
			int st;
			/* only the c registers the shader reads (info.max_const; relative addressing: all), into the ring -- mapped
			 * GPU memory, slow to write: ~8.7 KB a draw before. A stage's block is reused while what the shader reads of
			 * it is unchanged (ucache: the last one written, this frame's ring) */
			static struct { unsigned epoch; u32 n, ib; VkDeviceSize off; float c[256 * 4]; int i[16 * 4], b[16]; } ucache[2];
			static int no_ucache = -1;
			if (no_ucache < 0) no_ucache = xrc_getenv("XRC_VK_NO_UCACHE") != 0; /* (to compare) */
			for (st = 0; st < 2; st++) {
				unsigned char *p;
				u32 j, n = (st ? ps : vs)->info.max_const, nf, ib = (st ? ps : vs)->info.uses_ib;
				const float *cf = st ? dev.psf : dev.vsf;
				const int *ci = st ? dev.psi : dev.vsi, *cbl = st ? dev.psb : dev.vsb;
				if (n > 256) n = 256;
				nf = st && n > 224 ? 224 : n; /* (a pixel shader's c224-255: zeros) */
				if (no_ucache) ib = 3;
				/* (the integer / boolean constants only for a shader that reads them: ucache's ib, those it holds) */
				if (!no_ucache && ucache[st].epoch == ring_epoch && n <= ucache[st].n && (ib & ~ucache[st].ib) == 0 && xrc_memeq(ucache[st].c, cf, (size_t)nf * 16) &&
				    (!(ib & 1) || xrc_memeq(ucache[st].i, ci, sizeof ucache[st].i)) && (!(ib & 2) || xrc_memeq(ucache[st].b, cbl, sizeof ucache[st].b))) {
					uoff[st] = ucache[st].off;
					n_ureuse++;
					continue;
				}
				uoff[st] = ring_alloc(SM3_UBO_SIZE, props.limits.minUniformBufferOffsetAlignment > 16 ? props.limits.minUniformBufferOffsetAlignment : 16, (void **)&p);
				if (no_ucache) nf = n = st ? 224 : 256;
				xrc_memcpy(p, cf, (size_t)nf * 16);
				if (n > nf) memset(p + nf * 16, 0, (size_t)(n - nf) * 16);
				if (no_ucache && st) memset(p + 224 * 16, 0, 32 * 16);
				if (ib & 1) xrc_memcpy(p + 4096, ci, 256);
				if (ib & 2) for (j = 0; j < 16; j++) { int b = cbl[j]; memset(p + 4352 + 16 * j, 0, 16); memcpy(p + 4352 + 16 * j, &b, 4); }
				ucache[st].epoch = ring_epoch; ucache[st].n = n; ucache[st].off = uoff[st]; ucache[st].ib = ib;
				xrc_memcpy(ucache[st].c, cf, (size_t)nf * 16);
				if (ib & 1) xrc_memcpy(ucache[st].i, ci, sizeof ucache[st].i);
				if (ib & 2) xrc_memcpy(ucache[st].b, cbl, sizeof ucache[st].b);
			}
			if (!start_render()) { il_force = 0; skip("no attachment"); return; }
			if (r_il != (il_force > 1)) { il_force = 0; skip("interlaced"); return; } /* (vk_il.h: as the pipeline was made) */
			if (key.zt && r_ri.pDepthAttachment) il_mark(); /* (vk_il.h: its targets a 3D image's) */
			n_fx += in_fx;
			if (dev.rs[7] && r_ri.pDepthAttachment) { if (z3d_frame != frame_no + 1) { z3d_frame = frame_no + 1; z3d_draws = 0; } z3d_draws++; }
#ifndef XRC_NO_TOOLS
			if (dbg_trace_left) { dbg_tr_draws++; if (vs->info.max_const >= 128) { dbg_tr_skin++; dbg_tr_prims += np; } }
#endif
			Res *tx[20]; /* (the stages' images: the layouts' and the descriptors') */
			{ /* the textures' layouts: read-only, or GENERAL when this rendering draws into it (changed outside it: a
			   * rendering under way is ended, and begun again) */
				int pass2, need = 0;
				for (k = 0; k < 20; k++) {
					u32 want = k < 16 ? ps->info.sampler[k] : vs->info.sampler[k];
					Obj *t = want ? dev_tex(k) : 0;
					Res *r = t && (t->kind == K_TEX || t->kind == K_CUBE || t->kind == K_VTEX) ? sampled_as(image_of(t)) : 0;
					if (tx_overs && k < 16 && tx_over[k] && want) r = tx_over[k];
					if (r && ((want == 2 && (r->cube || r->vol)) || (want == 3 && !r->cube) || (want == 4 && !r->vol))) r = 0;
					if (k < 16 && ((il_fsmask >> k) & 1)) r = il_fsres[k]; /* (vk_il.h field sampling: the field) */
					tx[k] = r;
				}
				for (pass2 = 0; pass2 < 2; pass2++) {
					for (k = 0; k < 20; k++) {
						Res *r = tx[k];
						u32 j;
						int att = 0;
						if (!r) continue;
						for (j = 0; j < r_ri.colorAttachmentCount; j++)
							if (r_res[j] == r) {
								att = 1;
								if (r_ca[j].imageLayout != VK_IMAGE_LAYOUT_GENERAL) { if (pass2) r_ca[j].imageLayout = VK_IMAGE_LAYOUT_GENERAL; else need = 1; }
							}
						if (r_ri.pDepthAttachment && r_dres == r) {
							att = 1;
							if (r_da.imageLayout != VK_IMAGE_LAYOUT_GENERAL) { if (pass2) r_da.imageLayout = r_sa.imageLayout = VK_IMAGE_LAYOUT_GENERAL; else need = 1; }
						}
						if (!att) {
							VkPipelineStageFlags st = k < 16 ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_VERTEX_SHADER_BIT;
							if (!pass2) { if (r->lay != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL || r->pw || full_barriers > 0) need = 1; }
							else { bq_add(r, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL); img_access(r, 0, st, VK_ACCESS_SHADER_READ_BIT); }
						}
					}
					if (!pass2) {
						if (bufs_written || bq_global || nbq) need = 1; /* (static vertex / index data copied since the last sync; a barrier waiting) */
						if (need && !r_pending) { /* (under way: split -- a barrier only outside a rendering) */
							end_render();
							n_split++;
							if (!start_render()) { il_force = 0; skip("no attachment"); return; }
						}
					} else if (bufs_written) sync_need(VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT);
				}
			}
			cv_qi = -1;
			if (r_pending && cvpool) { /* (see the color loads skipped; with the render thread too: its queries are packets, vk_cs.h) */
				u32 j, w = r_ri.renderArea.extent.width, h = r_ri.renderArea.extent.height;
				int cand = 0;
				for (j = 0; j < r_ri.colorAttachmentCount; j++) {
					if (r_ca[j].loadOp == VK_ATTACHMENT_LOAD_OP_LOAD) cand = 1;
					if (r_ca[j].imageLayout == VK_IMAGE_LAYOUT_GENERAL || key.wm[j] != 0xf) { cand = 0; break; }
				}
				if (cand && !(key.be & 1) && !key.at && !key.a2c && !ps->info.kills && !key.zt && !key.st && key.fill == 3 &&
				    dev.vp[0] == 0 && dev.vp[1] == 0 && dev.vp[2] >= w && dev.vp[3] >= h && nv <= 64 && (!indexed || nidx <= 192) &&
				    !vs->info.sampler[16] && !vs->info.sampler[17] && !vs->info.sampler[18] && !vs->info.sampler[19]) {
					uint64_t hs = 0xcbf29ce484222325ull;
					u32 hv[16], first_v = method == 1 ? base_vertex + min_index : method == 0 ? first : 0, nel = decl->size ? decl->size - 1 : 0;
					int ok = 1;
					hv[0] = ps->inst; hv[1] = vs->inst; /* (the copies' own: shared, a draw's coverage learned elsewhere skipped a battle transition's load -- bright garbage for seconds) */ hv[2] = (u32)method; hv[3] = type; hv[4] = np; hv[5] = nv; hv[6] = nidx;
					hv[7] = key.cull; hv[8] = dev.rs[152]; hv[9] = dev.rs[174]; hv[10] = w; hv[11] = h; hv[12] = key.ms; hv[13] = (u32)isz;
					hv[14] = min_index; hv[15] = 0;
					hs = fnv(hs, hv, sizeof hv);
					hs = fnv(hs, dev.vp, 6 * sizeof dev.vp[0]);
					if (dev.rs[174]) hs = fnv(hs, dev.scissor, 4 * sizeof dev.scissor[0]);
					hs = fnv(hs, xrc_mem + decl->mem, 8 * nel);
					for (k = 0; k < 15 && ok; k++) {
						if (!(used_streams & (1u << k))) continue;
						if (method >= 2) {
							u32 stride = method == 2 ? a[3] : a[7];
							hs = fnv(hs, &stride, 4);
							hs = fnv(hs, xrc_mem + (method == 2 ? a[2] : a[6]), (size_t)stride * (nv + min_index));
						} else {
							Obj *vb = dev_vb(k);
							u32 stride = dev.stream[k][2], lo = dev.stream[k][1] + first_v * stride;
							if (!vb || !vb->mem || lo + nv * stride > vb->size) { ok = 0; break; }
							hs = fnv(hs, &stride, 4);
							hs = fnv(hs, xrc_mem + vb->mem + lo, (size_t)nv * stride);
						}
					}
					if (ok && indexed == 1) { /* (the game's indices -- not a fan's made here, indexed 2: they follow from np, hashed above; a
						 * DrawPrimitive(UP) has no a[4] -- hashing that read past the guest's 2 GB and crashed, 2026-11-22) */
						if (method == 1) {
							Obj *ib = dev_ib();
							if (!ib || !ib->mem || first * (u32)isz + nidx * (u32)isz > ib->size) ok = 0;
							else hs = fnv(hs, xrc_mem + ib->mem + first * (u32)isz, (size_t)nidx * (u32)isz);
						} else hs = fnv(hs, xrc_mem + a[4], (size_t)nidx * (u32)isz);
					}
					if (ok) {
						CovSig *c;
						hs = fnv(hs, dev.vsf, (size_t)(vs->info.max_const < 256 ? vs->info.max_const : 256) * 16);
						hs = fnv(hs, dev.vsi, sizeof dev.vsi);
						hs = fnv(hs, dev.vsb, sizeof dev.vsb);
						hs |= 1; /* (0: an empty slot) */
						c = cov_find(hs, 1);
						if (c && c->st == 2 && !DBG_OFF(DBG_LOADSKIP)) {
							for (j = 0; j < r_ri.colorAttachmentCount; j++)
								if (r_ca[j].loadOp == VK_ATTACHMENT_LOAD_OP_LOAD) {
									r_ca[j].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; n_lskip++; CAP(cap_lskip = 1);
#ifndef XRC_NO_TOOLS
									if (tiler_test()) { static const float mg[4] = {1, 0, 1, 1}; r_ca[j].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; memcpy(r_ca[j].clearValue.color.float32, mg, sizeof mg); }
#endif
								}
						} else if (c && c->st == 0 && cov_misses(method, a, w, h)) c->st = 3;
						else if (c && c->st == 0 && cv_n[fi] < CV_Q) {
							c->st = 1;
							cv_qi = (int)cv_n[fi]++;
							cv_sg[fi][cv_qi] = hs;
							cv_px[fi][cv_qi] = w * h * (key.ms ? key.ms : 1);
						}
					}
				}
			}
			render_go();
#ifndef XRC_NO_TOOLS
			tex_check();
			if (rp_list > 0) rp_list_draw(method, type, np, nidx, nv, ninst, vs, ps, pso, vso, &key, tx);
			CAP(cap_draw(method, vso, pso, type, np, nv, &key));
#endif
			bq_go(); /* (a rendering under way: the uses marked; nothing to record) */
			draws_since = 1; draw_ts = tsync; acc_st |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT;
			vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
			{
				VkWriteDescriptorSet wr[20];
				VkDescriptorImageInfo ii[20];
				u32 nw = 0;
				bind_consts(uoff[0], uoff[1]);
				if (ph_draw(vso, vs->info.max_const, vs->info.uses_ib, &uoff[0])) bind_consts(uoff[0], uoff[1]); /* (vk_photo.h: the free camera) */
				for (k = 0; k < 20; k++) {
					u32 want = k < 16 ? ps->info.sampler[k] : vs->info.sampler[k];
					Res *r = tx[k]; /* (resolved above: the same image) */
					if (!want) continue;
					ii[k].sampler = sampler_for(k, r && !r->lin_ok, r && dev.texo[k] ? dev.texo[k]->hd_lv : 0);
					if (r && xrc_tool_env("XRC_VK_LOG_SAMPLING")) { /* (tools: each format / stage / filter sampled, once) */
						static u32 seen[256]; static u32 nseen;
						const u32 *ss = dev.ss[k];
						u32 lin = ss[5] >= 2 || ss[6] >= 2, sig = (u32)r->fmt << 3 | (k >= 16) << 2 | lin << 1 | 1, q;
						for (q = 0; q < nseen && seen[q] != sig; q++) {}
						if (q == nseen && nseen < 256) { seen[nseen++] = sig; fprintf(stderr, "xrc: vulkan: sampling: %s sampler %u, format %d %ux%u, %s filter (linear filtering %s)\n", k >= 16 ? "VERTEX shader" : "pixel shader", k, (int)r->fmt, r->w, r->h, lin ? "linear" : "point", fmt_supports(r->fmt, VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) ? "supported" : "NOT supported"); }
					}
					ii[k].imageView = r ? r->view : dummy_view[want];
					ii[k].imageLayout = r ? r->lay : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
					memset(&wr[nw], 0, sizeof wr[nw]);
					wr[nw].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
					wr[nw].dstBinding = 2 + k;
					wr[nw].descriptorCount = 1;
					wr[nw].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
					wr[nw].pImageInfo = &ii[k];
					nw++;
				}
				if (nw) vkCmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, playout, 0, nw, wr);
				if (taa_enabled()) { /* (vk_velo.h: the draw's textures, kept -- for an overlay; taa_draw tells after this) */
					u32 q;
					for (q = 0; q < nw; q++) { velo_ii[q] = *wr[q].pImageInfo; velo_dst[q] = wr[q].dstBinding; velo_rs[q] = tx[wr[q].dstBinding - 2]; }
					velo_nw = nw; velo_uo[0] = uoff[0]; velo_uo[1] = uoff[1];
				}
			}
		}
		/* push constants: the half-pixel fix, the alpha test */
		{
			struct { float fix[4]; int afunc; float aref; float pad[2]; } pc;
			float vw = (float)dev.vp[2], vh = (float)dev.vp[3];
			pc.fix[0] = vw > 0 ? 1.0f / vw : 0; pc.fix[1] = vh > 0 ? -1.0f / vh : 0; pc.fix[2] = pc.fix[3] = 0;
			if (fix_w) { pc.fix[0] = 1.0f / (float)fix_w; pc.fix[1] = -1.0f / (float)fix_h; }
			taa_draw(vso, pc.fix, vw, vh); /* (XRC_TAA: the sub-pixel jitter) */
			if (r_il) { pc.fix[2] = -0.5f; pc.fix[3] = (float)il_par - 1.0f; } /* (vk_sm3.h SM3_INTERLACE: vPos = (FragCoord.x, FragCoord.y x 2) + these) */
			pc.afunc = dev.rs[15] ? (int)dev.rs[25] : 8;
			pc.aref = (float)(dev.rs[24] & 0xff) / 255.0f;
			/* alpha to coverage (ATI: POINTSIZE 'A2M1'; NVIDIA: ADAPTIVETESS_Y 'ATOC') without multisampling: a test at 0.5,
			 * what coverage from alpha is with one sample -- in place of the game's own test too: its hair and eyelashes set
			 * the test to GREATER 0 alongside the hack (the coverage being what cuts them out), and that test alone drew every
			 * faint texel opaque: hard, stair-stepped strands with dark fringes (2026-11-22; seen on every GPU with the
			 * default FXAA, i.e. no MSAA -- DXVK's one-sample coverage on the same AMD GPU looked right) */
			if (key.a2c) pc.afunc = 8; /* (the coverage in place of the test) */
			else if (dev.rs[154] == FOURCC('A', '2', 'M', '1') || dev.rs[181] == FOURCC('A', 'T', 'O', 'C')) { pc.afunc = 7; pc.aref = 0.5f; }
			pc.pad[0] = KEY_FSM(key) ? il_fsofs : 0; pc.pad[1] = 0; /* (vk_sm3.h fieldofs: vk_il.h field sampling) */
			vkCmdPushConstants(cb, playout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, SM3_PUSH_SIZE, &pc);
			memcpy(velo_pc, &pc, sizeof velo_pc); velo_pc_ok = 1;
		}
		set_viewport_scissor();
		if (key.st) {
			vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, dev.rs[57] & 0xff);
			vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, dev.rs[58] & 0xff);
			vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, dev.rs[59] & 0xff);
		} else {
			vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
			vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xff);
			vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xff);
		}
		{
			u32 bf = dev.rs[193];
			float bc[4] = {((bf >> 16) & 0xff) / 255.0f, ((bf >> 8) & 0xff) / 255.0f, (bf & 0xff) / 255.0f, (bf >> 24) / 255.0f};
			vkCmdSetBlendConstants(cb, bc);
		}
		vkCmdSetDepthBias(cb, f32(dev.rs[195]) * dbias_scale(zd3d, key.dsf), 0, f32(dev.rs[175]));
		for (k = 0; k < 16; k++) if (used_streams & (1u << k)) vkCmdBindVertexBuffers(cb, k, 1, &vbuf[k], &voff[k]);
		/* vertex numbering: every bound stream starts at first_v (the static ones were offset to it) */
#ifndef XRC_NO_TOOLS
		int dt_i = dt_rec[fi] && dt_n[fi] < DT_MAX ? (int)dt_n[fi]++ : -1;
		if (dt_i >= 0 && dspool) vkCmdBeginQuery(cb, dspool, (u32)fi * DT_MAX + (u32)dt_i, dt_qf);
#endif
		if (cv_qi >= 0) vkCmdBeginQuery(cb, cvpool, (u32)fi * CV_Q + (u32)cv_qi, VK_QUERY_CONTROL_PRECISE_BIT);
		if (indexed) {
			vkCmdBindIndexBuffer(cb, ibuf, ioff, itype);
			if (method == 1) vkCmdDrawIndexed(cb, nidx, ninst, 0, (int32_t)base_vertex - (int32_t)first_v, 0);
			else if (method == 3) vkCmdDrawIndexed(cb, nidx, 1, 0, 0, 0);
			else vkCmdDrawIndexed(cb, nidx, 1, 0, 0, 0); /* (a non-indexed fan, from vertex first_v = first) */
		} else if (method == 0) vkCmdDraw(cb, nv, 1, 0, 0);
		else vkCmdDraw(cb, nv, 1, 0, 0);
		if (cv_qi >= 0) { vkCmdEndQuery(cb, cvpool, (u32)fi * CV_Q + (u32)cv_qi); cv_qi = -1; }
		if (taa_scene_draw && velo_pc_ok) { /* (vk_velo.h: a jittered scene draw -- kept for the per-object motion vectors) */
			uint64_t vb = fnv(0xcbf29ce484222325ull, &vs->serial, 4);
			u32 dk[8] = {method, type, first, nidx, nv, base_vertex, dev.ib, used_streams};
			vb = fnv(vb, dk, sizeof dk);
			for (k = 0; k < 16; k++) if (used_streams & (1u << k)) vb = fnv(vb, dev.stream[k], sizeof dev.stream[k]);
			velo_record(vb, &key, vs, vso, vbuf, voff, used_streams, indexed, ibuf, ioff, itype, nidx, nv, method == 1 ? ninst : 1,
			            method == 1 ? (int32_t)base_vertex - (int32_t)first_v : 0, velo_pc, f32(dev.rs[195]) * dbias_scale(zd3d, key.dsf), f32(dev.rs[175]));
		}
		if (taa_ov_draw && velo_pc_ok && (key.be & 1) && key.sb == 5 && key.db == 6) /* (vk_velo.h: an alpha-blended 2D overlay over the scene before the resolve) */
			velo_overlay(0, &key, vs, ps, vbuf, voff, used_streams, indexed, ibuf, ioff, itype, nidx, nv, method == 1 ? ninst : 1,
			             method == 1 ? (int32_t)base_vertex - (int32_t)first_v : 0, velo_pc);
		else if (taa_scene_draw && velo_pc_ok && (key.be & 1) && key.zt && !key.zw && key.bo == 1 &&
		         ((key.sb == 5 && key.db == 6) || ((key.sb == 5 || key.sb == 2) && key.db == 2))) /* (vk_velo.h: a 3D transparency) */
			velo_overlay(1, &key, vs, ps, vbuf, voff, used_streams, indexed, ibuf, ioff, itype, nidx, nv, method == 1 ? ninst : 1,
			             method == 1 ? (int32_t)base_vertex - (int32_t)first_v : 0, velo_pc);
		velo_pc_ok = 0;
#ifndef XRC_NO_TOOLS
		if (dt_i >= 0) {
			DtDraw *d = &dt[fi][dt_i];
			u32 j;
			if (dspool) vkCmdEndQuery(cb, dspool, (u32)fi * DT_MAX + (u32)dt_i);
			vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, dtpool, (u32)fi * DT_MAX + (u32)dt_i);
			d->ps = ps->serial; d->vs = vs->serial; d->pass = dt_pass; d->blend = key.be & 1; d->at = key.at;
			d->nv = indexed ? nidx : nv; d->w = cur_extent.width; d->h = cur_extent.height;
			d->nsmp = 0;
			for (j = 0; j < 16; j++) d->nsmp += ps->info.sampler[j] != 0;
			d->words = pso ? pso->size / 4 : 0;
		}
#endif
	}
}

/* ============================================================================================ clears and copies */
static void be_clear(const u32 *a) {
	u32 n = a[0], rects = a[1], flags = a[2], color = a[3], st = a[5], k, na = 0;
	float z = f32(a[4]);
	VkClearAttachment ca[5];
	VkClearRect cr[64];
	u32 ncr = 0;
	int x0, y0, x1, y1;
	if (!(z >= 0.0f)) z = 0.0f; else if (z > 1.0f) z = 1.0f; /* (D3D's Z range: a value outside it, or NaN, is invalid in Vulkan's clears) */
	il_force = 0;
	if (flags & 4) { Obj *s_ = dev_ds(); u32 f_, l_; Res *r_ = s_ ? surface_image(s_, &f_, &l_) : 0; if (r_ && r_->depth && !r_->sused) { r_->sused = 1; if (in_render && r_ri.pDepthAttachment && r_dres == r_) end_render(); } }
	if (!begin_render()) return;
	if (flags & 1) {
		u32 j = 0;
		for (k = 0; k < 4; k++) {
			Obj *s = dev_rt(k);
			u32 face, level;
			Res *r;
			if (!s) continue;
			r = surface_image(s, &face, &level);
			if (!r || r->depth) continue;
			ca[na].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			ca[na].colorAttachment = j++;
			ca[na].clearValue.color.float32[0] = ((color >> 16) & 0xff) / 255.0f;
			ca[na].clearValue.color.float32[1] = ((color >> 8) & 0xff) / 255.0f;
			ca[na].clearValue.color.float32[2] = (color & 0xff) / 255.0f;
			ca[na].clearValue.color.float32[3] = (color >> 24) / 255.0f;
			na++;
		}
	}
	if (flags & 6) {
		Obj *s = dev_ds();
		u32 face, level;
		Res *r = s ? surface_image(s, &face, &level) : 0;
		if (r && r->depth) {
			ca[na].aspectMask = (flags & 2 ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (flags & 4 && r->stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
			ca[na].colorAttachment = 0;
			ca[na].clearValue.depthStencil.depth = z;
			ca[na].clearValue.depthStencil.stencil = st & 0xff;
			if (ca[na].aspectMask) na++;
		}
	}
	if (!na) return;
	/* the viewport (and the scissor rect, when on), and the rects */
	x0 = (int)dev.vp[0]; y0 = (int)dev.vp[1]; x1 = x0 + (int)dev.vp[2]; y1 = y0 + (int)dev.vp[3];
	if (dev.rs[174]) {
		if ((int)dev.scissor[0] > x0) x0 = (int)dev.scissor[0];
		if ((int)dev.scissor[1] > y0) y0 = (int)dev.scissor[1];
		if ((int)dev.scissor[2] < x1) x1 = (int)dev.scissor[2];
		if ((int)dev.scissor[3] < y1) y1 = (int)dev.scissor[3];
	}
	if (up_kx != 1 || up_ky != 1) { x0 = (int)floorf(x0 * up_kx); y0 = (int)floorf(y0 * up_ky); x1 = (int)ceilf(x1 * up_kx); y1 = (int)ceilf(y1 * up_ky); } /* (a stand-in: XRC_INTERNAL_RES) */
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > (int)cur_extent.width) x1 = (int)cur_extent.width;
	if (y1 > (int)cur_extent.height) y1 = (int)cur_extent.height;
	for (k = 0; k < (rects && n ? n : 1) && ncr < 64; k++) {
		int l = x0, t = y0, r = x1, b = y1;
		if (rects && n) {
			int rl = (int)M32(rects + 16 * k), rt = (int)M32(rects + 16 * k + 4), rr = (int)M32(rects + 16 * k + 8), rb = (int)M32(rects + 16 * k + 12);
			if (up_kx != 1 || up_ky != 1) { rl = (int)floorf(rl * up_kx); rt = (int)floorf(rt * up_ky); rr = (int)ceilf(rr * up_kx); rb = (int)ceilf(rb * up_ky); }
			if (rl > l) l = rl;
			if (rt > t) t = rt;
			if (rr < r) r = rr;
			if (rb < b) b = rb;
		}
		if (r <= l || b <= t) continue;
		cr[ncr].rect.offset.x = l; cr[ncr].rect.offset.y = t;
		cr[ncr].rect.extent.width = (u32)(r - l); cr[ncr].rect.extent.height = (u32)(b - t);
		cr[ncr].baseArrayLayer = 0; cr[ncr].layerCount = 1;
		ncr++;
	}
	if (!ncr) return;
	if (r_pending && ncr == 1 && cr[0].rect.offset.x == 0 && cr[0].rect.offset.y == 0 && cr[0].rect.extent.width == cur_extent.width &&
	    cr[0].rect.extent.height == cur_extent.height) {
		/* the whole target, before anything was drawn: the load ops (see r_pending) */
		for (k = 0; k < na; k++) {
			if (ca[k].aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) {
				r_ca[ca[k].colorAttachment].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
				r_ca[ca[k].colorAttachment].clearValue = ca[k].clearValue;
			}
			if (ca[k].aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) { r_da.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; r_da.clearValue = ca[k].clearValue; }
			if (ca[k].aspectMask & VK_IMAGE_ASPECT_STENCIL_BIT) { r_sa.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; r_sa.clearValue = ca[k].clearValue; }
		}
		r_cleared = 1; r_folded++;
		return;
	}
	if (r_il) /* (vk_il.h: the rects in the field's rows -- the whole width) */
		for (k = 0; k < ncr; k++) {
			int y0 = cr[k].rect.offset.y, y1 = y0 + (int)cr[k].rect.extent.height;
			int t = y0 > 0 ? (y0 - il_par + 1) / 2 : 0, b = y1 > 0 ? (y1 - il_par + 1) / 2 : 0;
			if (b > (int)r_ri.renderArea.extent.height) b = (int)r_ri.renderArea.extent.height;
			cr[k].rect.offset.y = t; cr[k].rect.extent.height = b > t ? (u32)(b - t) : 1;
		}
	render_go();
	vkCmdClearAttachments(cb, na, ca, ncr, cr);
#ifndef XRC_NO_TOOLS
	if (pp_open) pp[fi][pp_n[fi]].clears++;
#endif
}

/* StretchRect(src, srcRect, dst, dstRect, filter): a blit */
static void rect_of(u32 p, u32 w, u32 h, VkOffset3D o[2]) {
	o[0].x = 0; o[0].y = 0; o[0].z = 0; o[1].x = (int)w; o[1].y = (int)h; o[1].z = 1;
	if (p) { o[0].x = (int)M32(p); o[0].y = (int)M32(p + 4); o[1].x = (int)M32(p + 8); o[1].y = (int)M32(p + 12); }
}
static Res *surface_ready(Obj *s, u32 *face, u32 *level) {
	Res *r = surface_image(s, face, level);
	Obj *t = s->parent ? obj_of(s->parent) : s;
	if (r && t) { u32 f, any = 0; for (f = 0; f < r->layers; f++) any |= r->dirty[f]; if (any) upload_image(t, r); }
	return r;
}
/* A scaling StretchRect drawn: the source sampled (a one-level view, in the shader-read layout) into the destination
 * as an attachment, instead of vkCmdBlitImage -- which an AMD GPU (Ryzen integrated) runs slowly: its 1280x720 ->
 * 640x360 one cost ~0.65 ms, a draw ~0.05. The shaders are D3D9 bytecode put through vk_sm3 like the game's: a vertex
 * shader passing position and texcoord, a pixel shader sampling s0. One pipeline per destination format.
 * XRC_VK_BLIT_DRAW=0: always vkCmdBlitImage (A/B). */
#define SM3_REG(t, n) (0x80000000u | (((t) & 7u) << 28) | (((t) & 0x18u) << 8) | (n))
static const u32 blit_vs_code[] = {
	0xfffe0300u,
	0x0200001fu, 0x80000000u, SM3_REG(1, 0) | 0xf0000u, /* dcl_position v0 */
	0x0200001fu, 0x80000005u, SM3_REG(1, 1) | 0xf0000u, /* dcl_texcoord v1 */
	0x0200001fu, 0x80000000u, SM3_REG(6, 0) | 0xf0000u, /* dcl_position o0 */
	0x0200001fu, 0x80000005u, SM3_REG(6, 1) | 0xf0000u, /* dcl_texcoord o1 */
	0x02000001u, SM3_REG(6, 0) | 0xf0000u, SM3_REG(1, 0) | 0xe40000u, /* mov o0, v0 */
	0x02000001u, SM3_REG(6, 1) | 0xf0000u, SM3_REG(1, 1) | 0xe40000u, /* mov o1, v1 */
	0x0000ffffu};
static const u32 blit_ps_code[] = {
	0xffff0300u,
	0x0200001fu, 0x80000005u, SM3_REG(1, 0) | 0xf0000u,  /* dcl_texcoord v0 */
	0x0200001fu, 0x90000000u, SM3_REG(10, 0) | 0xf0000u, /* dcl_2d s0 */
	0x03000042u, SM3_REG(0, 0) | 0xf0000u, SM3_REG(1, 0) | 0xe40000u, SM3_REG(10, 0) | 0xe40000u, /* texld r0, v0, s0 */
	0x02000001u, SM3_REG(8, 0) | 0xf0000u, SM3_REG(0, 0) | 0xe40000u, /* mov oC0, r0 */
	0x0000ffffu};
/* the game's picture adjusted (pic_adjust: Brightness, Contrast, Saturation): rgb' = (c0 c1 c2) rgb + c3, saturated;
 * alpha as it was */
static const u32 cadj_ps_code[] = {
	0xffff0300u,
	0x0200001fu, 0x80000005u, SM3_REG(1, 0) | 0xf0000u,  /* dcl_texcoord v0 */
	0x0200001fu, 0x90000000u, SM3_REG(10, 0) | 0xf0000u, /* dcl_2d s0 */
	0x03000042u, SM3_REG(0, 0) | 0xf0000u, SM3_REG(1, 0) | 0xe40000u, SM3_REG(10, 0) | 0xe40000u, /* texld r0, v0, s0 */
	0x02000001u, SM3_REG(0, 1) | 0xf0000u, SM3_REG(0, 0) | 0xe40000u,                            /* mov r1, r0 */
	0x03000008u, SM3_REG(0, 1) | 0x10000u, SM3_REG(0, 0) | 0xe40000u, SM3_REG(2, 0) | 0xe40000u, /* dp3 r1.x, r0, c0 */
	0x03000008u, SM3_REG(0, 1) | 0x20000u, SM3_REG(0, 0) | 0xe40000u, SM3_REG(2, 1) | 0xe40000u, /* dp3 r1.y, r0, c1 */
	0x03000008u, SM3_REG(0, 1) | 0x40000u, SM3_REG(0, 0) | 0xe40000u, SM3_REG(2, 2) | 0xe40000u, /* dp3 r1.z, r0, c2 */
	0x03000002u, SM3_REG(0, 1) | 0x70000u, SM3_REG(0, 1) | 0xe40000u, SM3_REG(2, 3) | 0xe40000u, /* add r1.xyz, r1, c3 */
	0x02000001u, SM3_REG(8, 0) | 0x1f0000u, SM3_REG(0, 1) | 0xe40000u,                           /* mov_sat oC0, r1 */
	0x0000ffffu};
/* FXAA (Lottes' FXAA 2, the fast variant: 9 samples) -- assembled from:
 *   c0 = (1/w, 1/h, 0, 0); c5 = (reduce_mul / 4, reduce_min, span_max, -span_max); c1 luma weights, c3 / c4 steps
 *   NW NE SW SE M = s0 at v0 + (-1,-1) (1,-1) (-1,1) (1,1) texels, and v0; their lumas (dp3 with c1)
 *   dir = ((SW+SE) - (NW+NE), (NW+SW) - (NE+SE)); reduce = max((sum of the 4) * c5.x, c5.y)
 *   dir = clamp(dir / (min(|dir.x|, |dir.y|) + reduce), -span, span) * c0.xy
 *   A = (s0(v0 + dir * -1/6) + s0(v0 + dir * 1/6)) / 2; B = A / 2 + (s0(v0 - dir / 2) + s0(v0 + dir / 2)) / 4
 *   out.rgb = luma(B) inside [min, max] of the 5 lumas ? B : A; out.a = M.a */
static const u32 fxaa_ps_code[] = {
	0xffff0300u, 0x05000051u, 0xa00f0001u, 0x3e991687u, 0x3f1645a2u, 0x3de978d5u, 0x00000000u, 0x05000051u,
	0xa00f0003u, 0xbe2aaaabu, 0x3e2aaaabu, 0xbf000000u, 0x3f000000u, 0x05000051u, 0xa00f0004u, 0xbf800000u,
	0x3f800000u, 0x3f000000u, 0x3e800000u, 0x0200001fu, 0x80000005u, 0x900f0000u, 0x0200001fu, 0x90000000u,
	0xa00f0800u, 0x02000001u, 0x800f0001u, 0xa0aa0004u, 0x04000004u, 0x80030001u, 0xa0e40000u, 0xa0000004u,
	0x90e40000u, 0x03000042u, 0x800f0002u, 0x80e40001u, 0xa0e40800u, 0x03000008u, 0x8001000au, 0x80e40002u,
	0xa0e40001u, 0x04000004u, 0x80030001u, 0xa0e40000u, 0xa0010004u, 0x90e40000u, 0x03000042u, 0x800f0002u,
	0x80e40001u, 0xa0e40800u, 0x03000008u, 0x8002000au, 0x80e40002u, 0xa0e40001u, 0x04000004u, 0x80030001u,
	0xa0e40000u, 0xa0540004u, 0x90e40000u, 0x03000042u, 0x800f0002u, 0x80e40001u, 0xa0e40800u, 0x03000008u,
	0x8004000au, 0x80e40002u, 0xa0e40001u, 0x04000004u, 0x80030001u, 0xa0e40000u, 0xa0550004u, 0x90e40000u,
	0x03000042u, 0x800f0002u, 0x80e40001u, 0xa0e40800u, 0x03000008u, 0x8008000au, 0x80e40002u, 0xa0e40001u,
	0x03000042u, 0x800f0000u, 0x90e40000u, 0xa0e40800u, 0x03000008u, 0x8001000bu, 0x80e40000u, 0xa0e40001u,
	0x0300000au, 0x80030003u, 0x8054000au, 0x80fe000au, 0x0300000au, 0x80010003u, 0x80000003u, 0x80550003u,
	0x0300000au, 0x8002000bu, 0x80000003u, 0x8000000bu, 0x0300000bu, 0x80030003u, 0x8054000au, 0x80fe000au,
	0x0300000bu, 0x80010003u, 0x80000003u, 0x80550003u, 0x0300000bu, 0x8004000bu, 0x80000003u, 0x8000000bu,
	0x03000002u, 0x80010004u, 0x8000000au, 0x8055000au, 0x03000002u, 0x80020004u, 0x80aa000au, 0x80ff000au,
	0x03000002u, 0x80040004u, 0x8000000au, 0x80aa000au, 0x03000002u, 0x80080004u, 0x8055000au, 0x80ff000au,
	0x03000002u, 0x80010005u, 0x80550004u, 0x81000004u, 0x03000002u, 0x80020005u, 0x80aa0004u, 0x81ff0004u,
	0x03000002u, 0x80010006u, 0x80000004u, 0x80550004u, 0x03000005u, 0x80010006u, 0x80000006u, 0xa0000005u,
	0x0300000bu, 0x80010006u, 0x80000006u, 0xa0550005u, 0x0300000au, 0x80020006u, 0x8b000005u, 0x8b550005u,
	0x03000002u, 0x80020006u, 0x80550006u, 0x80000006u, 0x02000006u, 0x80020006u, 0x80550006u, 0x03000005u,
	0x80030005u, 0x80e40005u, 0x80550006u, 0x0300000au, 0x80030005u, 0x80e40005u, 0xa0aa0005u, 0x0300000bu,
	0x80030005u, 0x80e40005u, 0xa0ff0005u, 0x03000005u, 0x80030005u, 0x80e40005u, 0xa0e40000u, 0x04000004u,
	0x80030001u, 0x80e40005u, 0xa0000003u, 0x90e40000u, 0x03000042u, 0x800f0002u, 0x80e40001u, 0xa0e40800u,
	0x04000004u, 0x80030001u, 0x80e40005u, 0xa0550003u, 0x90e40000u, 0x03000042u, 0x800f0003u, 0x80e40001u,
	0xa0e40800u, 0x03000002u, 0x800f0002u, 0x80e40002u, 0x80e40003u, 0x03000005u, 0x800f0002u, 0x80e40002u,
	0xa0aa0004u, 0x04000004u, 0x80030001u, 0x80e40005u, 0xa0aa0003u, 0x90e40000u, 0x03000042u, 0x800f0003u,
	0x80e40001u, 0xa0e40800u, 0x04000004u, 0x80030001u, 0x80e40005u, 0xa0ff0003u, 0x90e40000u, 0x03000042u,
	0x800f0007u, 0x80e40001u, 0xa0e40800u, 0x03000002u, 0x800f0003u, 0x80e40003u, 0x80e40007u, 0x03000005u,
	0x800f0003u, 0x80e40003u, 0xa0ff0004u, 0x04000004u, 0x800f0003u, 0x80e40002u, 0xa0aa0004u, 0x80e40003u,
	0x03000008u, 0x80040006u, 0x80e40003u, 0xa0e40001u, 0x03000002u, 0x80080006u, 0x80aa0006u, 0x8155000bu,
	0x03000002u, 0x80080007u, 0x80aa000bu, 0x81aa0006u, 0x0300000au, 0x80080006u, 0x80ff0006u, 0x80ff0007u,
	0x04000058u, 0x800f0008u, 0x80ff0006u, 0x80e40003u, 0x80e40002u, 0x02000001u, 0x80080008u, 0x80ff0000u,
	0x02000001u, 0x800f0800u, 0x80e40008u, 0x0000ffffu};
static VkShaderModule blit_vsm, blit_psm, fxaa_psm, cadj_psm, lz_psm, gl_psm; /* (lz_psm: vk_linz.h; gl_psm: vk_glare.h) */
static Res *blit_ex[5]; /* (prog 6: its sources s1..s5) */
static VkSampler blit_smp[2];
static struct { VkFormat f; int prog; VkPipeline p; } blit_pipes[16];
static int blit_state; /* 0 not set up, 1 ready, -1 off / failed */
static int blit_all;   /* (XRC_VK_BLIT_DRAW=2, a test: same-size copies drawn too) */
static int blit_draw_on = -1;
static int blit_setup(void) {
	Sm3Info vi, pi;
	char err[256];
	VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
	VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
	int k;
	const char *e = xrc_getenv("XRC_VK_BLIT_DRAW");
	if (blit_state) return blit_state > 0;
	blit_state = -1;
	blit_all = e && atoi(e) == 2;
	(void)e;
	memset(&vi, 0, sizeof vi); memset(&pi, 0, sizeof pi);
	if (!sm3_translate_ex(blit_vs_code, sizeof blit_vs_code / 4, &vi, err, sizeof err, 0)) { fprintf(stderr, "xrc: vulkan: the blit vertex shader: %s\n", err); return 0; }
	if (!sm3_translate_ex(blit_ps_code, sizeof blit_ps_code / 4, &pi, err, sizeof err, SM3_NO_ALPHA_TEST)) { fprintf(stderr, "xrc: vulkan: the blit pixel shader: %s\n", err); sm3_free(&vi); return 0; }
	mi.codeSize = vi.nwords * 4; mi.pCode = vi.spirv;
	VKC(vkCreateShaderModule(vd, &mi, 0, &blit_vsm));
	mi.codeSize = pi.nwords * 4; mi.pCode = pi.spirv;
	VKC(vkCreateShaderModule(vd, &mi, 0, &blit_psm));
	sm3_free(&vi); sm3_free(&pi);
	memset(&pi, 0, sizeof pi);
	if (sm3_translate_ex(fxaa_ps_code, sizeof fxaa_ps_code / 4, &pi, err, sizeof err, SM3_NO_ALPHA_TEST)) {
		mi.codeSize = pi.nwords * 4; mi.pCode = pi.spirv;
		VKC(vkCreateShaderModule(vd, &mi, 0, &fxaa_psm));
		sm3_free(&pi);
	} else fprintf(stderr, "xrc: vulkan: the FXAA pixel shader: %s\n", err);
	memset(&pi, 0, sizeof pi);
	if (sm3_translate_ex(cadj_ps_code, sizeof cadj_ps_code / 4, &pi, err, sizeof err, SM3_NO_ALPHA_TEST)) {
		mi.codeSize = pi.nwords * 4; mi.pCode = pi.spirv;
		VKC(vkCreateShaderModule(vd, &mi, 0, &cadj_psm));
		sm3_free(&pi);
	} else fprintf(stderr, "xrc: vulkan: the picture adjustment's pixel shader: %s\n", err);
	for (k = 0; k < 2; k++) {
		si.magFilter = si.minFilter = k ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
		si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
		si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		si.maxLod = 0.25f;
		VKC(vkCreateSampler(vd, &si, 0, &blit_smp[k]));
	}
	blit_state = 1;
	return 1;
}
static VkPipeline blit_pipe(VkFormat f, int prog) {
	u32 k;
	PKey key;
	pipe_not_ready = 0; /* (1 after: the pipeline is being made -- pipe_async) */
	for (k = 0; k < sizeof blit_pipes / sizeof blit_pipes[0] && blit_pipes[k].p; k++) if (blit_pipes[k].f == f && blit_pipes[k].prog == prog) return blit_pipes[k].p;
	if (prog == 1 && !fxaa_psm) return VK_NULL_HANDLE;
	if (prog == 4 && !cadj_psm) return VK_NULL_HANDLE;
	if (prog == 5 && !lz_psm) return VK_NULL_HANDLE;
	if (prog == 6 && !gl_psm) return VK_NULL_HANDLE;
	if (k == sizeof blit_pipes / sizeof blit_pipes[0]) return VK_NULL_HANDLE;
	memset(&key, 0, sizeof key);
	key.topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; key.cull = 1; key.fill = 3;
	key.nattr = 2; key.nbind = 1; key.nrt = 1; key.ms = 1;
	key.zf = 8; key.sf[0][0] = key.sf[0][1] = key.sf[0][2] = key.sf[1][0] = key.sf[1][1] = key.sf[1][2] = 1; key.sf[0][3] = key.sf[1][3] = 8;
	key.sb = key.sba = 2; key.db = key.dba = 1; key.bo = key.boa = 1;
	if (prog == 2) { key.be = 1; key.db = key.dba = 2; } /* (added: the half-resolution effects' composite) */
	if (prog == 3) { key.be = 1; key.db = key.dba = 6; } /* (over it, premultiplied alpha: ONE, INVSRCALPHA -- the touch controls) */
	key.wm[0] = 0xf;
	key.rtf[0] = (u32)f; key.dsf = (u32)VK_FORMAT_UNDEFINED;
	key.attr[0].loc = 0; key.attr[0].fmt = 255; key.attr[0].off = 0;
	key.attr[1].loc = 1; key.attr[1].fmt = 255; key.attr[1].off = 16;
	key.bind[0].slot = 0; key.bind[0].stride = 32;
	blit_pipes[k].p = pipe_async(&key, blit_vsm, prog == 1 ? fxaa_psm : prog == 4 ? cadj_psm : prog == 5 ? lz_psm : prog == 6 ? gl_psm : blit_psm, 0x100u | (u32)prog); /* (0 the first frames: not made yet) */
	if (blit_pipes[k].p) { blit_pipes[k].f = f; blit_pipes[k].prog = prog; }
	return blit_pipes[k].p;
}
/* 1: drawn; 0: not this way (the caller blits). prog 0: a copy; 1: FXAA, its constants c0..c5 in pc6; 2: added to d;
 * 3: blended over d (s premultiplied by its alpha) */
static int blit_draw(Res *s, u32 sf, u32 sl, Res *d, u32 df, u32 dl, const VkImageBlit *b, int linear, int prog, const float *pc6) {
	VkPipeline pipe;
	VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
	VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
	VkWriteDescriptorSet wr[6];
	VkDescriptorImageInfo ii, ix[5];
	VkViewport vp;
	VkRect2D sc;
	VkDeviceSize voff, uoff;
	float *v;
	void *u;
	u32 dw = dim(d->w, dl), dh = dim(d->h, dl), sw = dim(s->w, sl), sh = dim(s->h, sl), k;
	struct { float fix[4]; int afunc; float aref; float pad[2]; } pc;
	float x0, y0, x1, y1, u0, v0, u1, v1;
	if (s == d || (s->depth && prog != 5) || d->depth || s->samples > 1 || d->samples > 1 || s->vol || d->vol || !d->can_att || !blit_setup()) return 0;
	if (!fmt_supports(s->fmt, VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | (linear ? VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT : 0))) return 0;
	if ((prog == 2 || prog == 3) && !d->blend_ok) return 0; /* (they blend: d's format must allow it) */
	if (!(pipe = blit_pipe(d->fmt, prog))) return 0;
	/* (ring space first: getting it may submit what is recorded) */
	voff = ring_alloc(6 * 32, 16, (void **)&v);
	uoff = ring_alloc(SM3_UBO_SIZE, props.limits.minUniformBufferOffsetAlignment > 16 ? props.limits.minUniformBufferOffsetAlignment : 16, &u);
	memset(u, 0, SM3_UBO_SIZE);
	if (pc6) memcpy(u, pc6, 6 * 16); /* (the pixel shader's c0..c5) */
	x0 = 2.0f * (float)b->dstOffsets[0].x / (float)dw - 1.0f; x1 = 2.0f * (float)b->dstOffsets[1].x / (float)dw - 1.0f;
	y0 = 2.0f * (float)b->dstOffsets[0].y / (float)dh - 1.0f; y1 = 2.0f * (float)b->dstOffsets[1].y / (float)dh - 1.0f;
	u0 = (float)b->srcOffsets[0].x / (float)sw; u1 = (float)b->srcOffsets[1].x / (float)sw;
	v0 = (float)b->srcOffsets[0].y / (float)sh; v1 = (float)b->srcOffsets[1].y / (float)sh;
	{
		const float q[6][4] = {{x0, y0, u0, v0}, {x1, y0, u1, v0}, {x0, y1, u0, v1}, {x1, y0, u1, v0}, {x1, y1, u1, v1}, {x0, y1, u0, v1}};
		for (k = 0; k < 6; k++) {
			v[k * 8 + 0] = q[k][0]; v[k * 8 + 1] = q[k][1]; v[k * 8 + 2] = 0.0f; v[k * 8 + 3] = 1.0f;
			v[k * 8 + 4] = q[k][2]; v[k * 8 + 5] = q[k][3]; v[k * 8 + 6] = 0.0f; v[k * 8 + 7] = 1.0f;
		}
	}
	bq_add(s, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL); bq_add(d, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
	img_access(s, 0, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
	if (prog == 6) for (k = 0; k < 5; k++) { bq_add(blit_ex[k], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL); img_access(blit_ex[k], 0, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT); }
	img_access(d, 1, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT);
	bq_go();
	ca.imageView = attach_view(d, df, dl);
	ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	/* (all of it drawn over, without blending: not loaded -- a tile-based GPU reads nothing back) */
	ca.loadOp = (prog != 2 && prog != 3 && b->dstOffsets[0].x == 0 && b->dstOffsets[0].y == 0 && b->dstOffsets[1].x == (int)dw && b->dstOffsets[1].y == (int)dh) ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD;
	ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	ri.renderArea.extent.width = dw; ri.renderArea.extent.height = dh;
	ri.layerCount = 1;
	ri.colorAttachmentCount = 1; ri.pColorAttachments = &ca;
	vkCmdBeginRendering(cb, &ri);
	vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
	memset(wr, 0, sizeof wr);
	bind_consts(uoff, uoff);
	ii.sampler = blit_smp[linear ? 1 : 0];
	ii.imageView = s->depth ? s->view /* (its depth alone: prog 5) */ : (s->unpack == 3 || d->unpack == 3) && !raw_copy_ok(s, d) ? sem_view(s, sf, sl) : attach_view(s, sf, sl); /* (see cv_wanted) */
	ii.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	wr[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; wr[0].dstBinding = 2; wr[0].descriptorCount = 1;
	wr[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; wr[0].pImageInfo = &ii;
	if (prog == 6) { /* (vk_glare.h) */
		ii.imageView = s->view;
		for (k = 0; k < 5; k++) { ix[k].sampler = ii.sampler; ix[k].imageView = blit_ex[k]->view; ix[k].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; wr[k + 1] = wr[0]; wr[k + 1].dstBinding = 3 + k; wr[k + 1].pImageInfo = &ix[k]; }
	}
	vkCmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, playout, 0, prog == 6 ? 6 : 1, wr);
	memset(&pc, 0, sizeof pc);
	pc.afunc = 8;
	vkCmdPushConstants(cb, playout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, SM3_PUSH_SIZE, &pc);
	vp.x = 0; vp.y = 0; vp.width = (float)dw; vp.height = (float)dh; vp.minDepth = 0; vp.maxDepth = 1;
	vkCmdSetViewport(cb, 0, 1, &vp);
	sc.offset.x = sc.offset.y = 0; sc.extent.width = dw; sc.extent.height = dh;
	vkCmdSetScissor(cb, 0, 1, &sc);
	{
		float bc[4] = {0, 0, 0, 0};
		vkCmdSetBlendConstants(cb, bc);
		vkCmdSetDepthBias(cb, 0, 0, 0);
		vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
		vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xff);
		vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xff);
	}
	vkCmdBindVertexBuffers(cb, 0, 1, &F->ring, &voff);
	vkCmdDraw(cb, 6, 1, 0, 0);
	vkCmdEndRendering(cb);
	return 1;
}
/* copies held back (see be_stretch_rect): full-size StretchRects not made yet */
#define NPEND 4
typedef struct { u32 a[5]; Res *s, *d; } PCopy;
static PCopy pend[NPEND];
static int npend, defer_on = -1;
/* XRC_FXAA=2|4|8 (the launcher's Anti-alias Method FXAA, Quality 2x / 4x / 8x): FXAA (the shader above) before the
 * HUD. The game ends a frame by copying its finished 3D image into a surface, drawing the HUD over it, and copying
 * that to the back buffer. The surface copied to the back buffer (hud_next, then hud_rt from the next frame on) is
 * that one: the frame's first full-size copy into it is drawn through FXAA instead. A frame without one gets none
 * (some menus). Quality: the longest edge smoothed (span 4 / 8 / 16 texels) and how little contrast makes one. */
static u32 hud_rt, hud_next;
static unsigned long long fxaa_frame = ~0ull;
static int fxaa_q = -1;
static int fxaa_copy(Res *s, Res *d, const VkImageBlit *b) {
	float pc[24];
	if (fxaa_q < 0) { fxaa_q = xrc_getenv("XRC_FXAA") ? atoi(xrc_getenv("XRC_FXAA")) : 0; if (fxaa_q > 1) LOG("xrc: vulkan: FXAA %dx\n", fxaa_q); }
	if (fxaa_q <= 1 || fxaa_frame == frame_no) return 0;
	memset(pc, 0, sizeof pc);
	pc[0] = 1.0f / (float)s->w; pc[1] = 1.0f / (float)s->h;
	pc[20] = fxaa_q >= 8 ? 1.0f / 64.0f : fxaa_q >= 4 ? 1.0f / 32.0f : 1.0f / 16.0f; /* reduce_mul / 4: reduce_mul 1/16, 1/8, 1/4 */
	pc[21] = fxaa_q >= 8 ? 1.0f / 256.0f : 1.0f / 128.0f;                             /* reduce_min */
	pc[22] = fxaa_q >= 8 ? 16.0f : fxaa_q >= 4 ? 8.0f : 4.0f; pc[23] = -pc[22];        /* span */
	{
		static int said;
		if (said++ < 3) LOG("xrc: vulkan: FXAA copy %ux%u (%d,%d)-(%d,%d) -> %ux%u (%d,%d)-(%d,%d)\n", s->w, s->h, b->srcOffsets[0].x, b->srcOffsets[0].y, b->srcOffsets[1].x, b->srcOffsets[1].y,
		                    d->w, d->h, b->dstOffsets[0].x, b->dstOffsets[0].y, b->dstOffsets[1].x, b->dstOffsets[1].y);
	}
	if (!blit_draw(s, 0, 0, d, 0, 0, b, 1, 1, pc)) return 0;
	fxaa_frame = frame_no;
	return 1;
}
/* ============================================================================================ effects at half resolution */
/* The game's effects (fire, sparks, glows, magic: in battle, most of a frame's GPU time on a bandwidth-bound GPU) are
 * drawn into its 3D image after the scene: blended, tested against the scene's depth without writing it -- often many
 * layers deep. Those that add to the image (destination factor ONE, color and alpha: all of them in the field) are drawn
 * here into an image of half the size instead (a quarter of the pixels), cleared to 0, and that is added to the 3D
 * image when they end (bilinear: the composite) -- the same sum, as adding is in any order (and saturates the same).
 *   - The depth they test against: the scene's, halved (the farthest of each 2x2: an effect behind an edge shows at
 *     it), drawn as the half image's rendering begins (fx_zdown).
 *   - The run of effect draws: consecutive draws of that kind into the same 3D image with its depth. The rendering of
 *     the 3D image is ended for it (its depth stored) and begun again after: worth it only for a long run -- one is
 *     taken when the same run (by its place in the frame) was long the frame before, or once it gets long.
 *   - Not taken: a draw reading the pixel position (vPos), points, wireframe, stencil, multisampling.
 * XRC_VK_HALF_FX (the launcher's Effects Resolution): 0 or unset Full (off -- the default since 12-10), 1 Half, 2 Quarter
 * (hfx_div 4: a sixteenth of the pixels; the depth's farthest of each 4x4 block's corners). XRC_VK_HALF_FX_MIN=n: a long
 * run (6 draws). */
static int hfx_on = -1, hfx_min = 6, hfx_div = 2;
static Res *fx_c, *fx_z;
static VkShaderModule zdown_psm;
static struct { VkFormat cf, df; VkPipeline p; } zd_pipes[4];
static VkDeviceSize fx_voff, fx_uoff;
static unsigned long long fx_frame = ~0ull;
static int fx_run, fx_runi;
static uint16_t fx_prev[64], fx_cur[64];
/* c0 = the offset to a block's corner texel of the full depth (x, y, -x, -y: half 0.5 texel, quarter 1.5): the farthest of
 * the 4 corner texels around v0 */
static const u32 zdown_ps_code[] = {
	0xffff0300u,
	0x0200001fu, 0x80000005u, SM3_REG(1, 0) | 0xf0000u,  /* dcl_texcoord v0 */
	0x0200001fu, 0x90000000u, SM3_REG(10, 0) | 0xf0000u, /* dcl_2d s0 */
	0x03000002u, SM3_REG(0, 0) | 0x30000u, SM3_REG(1, 0) | 0xe40000u, SM3_REG(2, 0) | 0xe40000u,  /* add r0.xy, v0, c0.xy */
	0x03000042u, SM3_REG(0, 1) | 0xf0000u, SM3_REG(0, 0) | 0xe40000u, SM3_REG(10, 0) | 0xe40000u, /* texld r1, r0, s0 */
	0x03000002u, SM3_REG(0, 0) | 0x30000u, SM3_REG(1, 0) | 0xe40000u, SM3_REG(2, 0) | 0xee0000u,  /* add r0.xy, v0, c0.zw */
	0x03000042u, SM3_REG(0, 2) | 0xf0000u, SM3_REG(0, 0) | 0xe40000u, SM3_REG(10, 0) | 0xe40000u, /* texld r2, r0, s0 */
	0x0300000bu, SM3_REG(0, 1) | 0x10000u, SM3_REG(0, 1), SM3_REG(0, 2),                            /* max r1.x, r1.x, r2.x */
	0x03000002u, SM3_REG(0, 0) | 0x30000u, SM3_REG(1, 0) | 0xe40000u, SM3_REG(2, 0) | 0xa80000u,  /* add r0.xy, v0, c0.xz */
	0x03000042u, SM3_REG(0, 2) | 0xf0000u, SM3_REG(0, 0) | 0xe40000u, SM3_REG(10, 0) | 0xe40000u, /* texld r2, r0, s0 */
	0x0300000bu, SM3_REG(0, 1) | 0x10000u, SM3_REG(0, 1), SM3_REG(0, 2),                            /* max r1.x, r1.x, r2.x */
	0x03000002u, SM3_REG(0, 0) | 0x30000u, SM3_REG(1, 0) | 0xe40000u, SM3_REG(2, 0) | 0x560000u,  /* add r0.xy, v0, c0.zy */
	0x03000042u, SM3_REG(0, 2) | 0xf0000u, SM3_REG(0, 0) | 0xe40000u, SM3_REG(10, 0) | 0xe40000u, /* texld r2, r0, s0 */
	0x0300000bu, SM3_REG(0, 1) | 0x10000u, SM3_REG(0, 1), SM3_REG(0, 2),                            /* max r1.x, r1.x, r2.x */
	0x02000001u, SM3_REG(9, 0) | 0x10000u, SM3_REG(0, 1),                                           /* mov oDepth, r1.x */
	0x02000001u, SM3_REG(8, 0) | 0xf0000u, SM3_REG(2, 0) | 0xe40000u,                               /* mov oC0, c0 (not written) */
	0x0000ffffu};
static VkPipeline zdown_pipe(VkFormat cf, VkFormat df) {
	u32 k;
	PKey key;
	if (!blit_setup()) return VK_NULL_HANDLE;
	if (!zdown_psm) {
		Sm3Info pi;
		char err[256];
		VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
		memset(&pi, 0, sizeof pi);
		if (!sm3_translate_ex(zdown_ps_code, sizeof zdown_ps_code / 4, &pi, err, sizeof err, SM3_NO_ALPHA_TEST)) {
			fprintf(stderr, "xrc: vulkan: the depth halving shader: %s (half-resolution effects off)\n", err);
			hfx_on = 0;
			return VK_NULL_HANDLE;
		}
		mi.codeSize = pi.nwords * 4; mi.pCode = pi.spirv;
		VKC(vkCreateShaderModule(vd, &mi, 0, &zdown_psm));
		sm3_free(&pi);
	}
	for (k = 0; k < 4 && zd_pipes[k].p; k++) if (zd_pipes[k].cf == cf && zd_pipes[k].df == df) return zd_pipes[k].p;
	if (k == 4) return VK_NULL_HANDLE;
	memset(&key, 0, sizeof key);
	key.topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; key.cull = 1; key.fill = 3;
	key.nattr = 2; key.nbind = 1; key.nrt = 1; key.ms = 1;
	key.zt = 1; key.zw = 1; key.zf = 8;
	key.sf[0][0] = key.sf[0][1] = key.sf[0][2] = key.sf[1][0] = key.sf[1][1] = key.sf[1][2] = 1; key.sf[0][3] = key.sf[1][3] = 8;
	key.sb = key.sba = 2; key.db = key.dba = 1; key.bo = key.boa = 1;
	key.wm[0] = 0;
	key.rtf[0] = (u32)cf; key.dsf = (u32)df;
	key.attr[0].loc = 0; key.attr[0].fmt = 255; key.attr[0].off = 0;
	key.attr[1].loc = 1; key.attr[1].fmt = 255; key.attr[1].off = 16;
	key.bind[0].slot = 0; key.bind[0].stride = 32;
	zd_pipes[k].p = pipe_async(&key, blit_vsm, zdown_psm, 0x200u); /* (0 the first frames: not made yet) */
	if (zd_pipes[k].p) { zd_pipes[k].cf = cf; zd_pipes[k].df = df; }
	return zd_pipes[k].p;
}
static void fx_retire(Res *r) {
	Frame *fr = F;
	if (!r) return;
	if (fr->ndead == fr->capdead) { fr->capdead = fr->capdead ? fr->capdead * 2 : 64; fr->dead = (Res **)realloc(fr->dead, fr->capdead * sizeof(Res *)); }
	fr->dead[fr->ndead++] = r;
}
/* the half (or quarter) image (color or depth) like like, made or remade (another size or format) */
static Res *fx_image(Res *old, const Res *like, u32 w, u32 h) {
	VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	VkMemoryRequirements rq;
	Res *t;
	if (old && old->fmt == like->fmt && old->w == w && old->h == h) return old;
	if (old) { end_render(); fx_retire(old); }
	t = (Res *)calloc(1, sizeof *t);
	t->kind = K_SURF; t->d3dfmt = like->d3dfmt; t->fmt = like->fmt; t->sw = like->d3dfmt == 114 ? like->sw : SW(I_, I_, I_, I_); t->w = w; t->h = h; t->d = 1;
	t->levels = 1; t->layers = 1; t->bpp_block = like->bpp_block; t->blend_ok = like->blend_ok; t->samples = 1; t->lin_ok = like->lin_ok;
	t->depth = like->depth; t->stencil = like->stencil; t->can_att = !like->depth;
	ci.imageType = VK_IMAGE_TYPE_2D; ci.format = t->fmt;
	ci.extent.width = w; ci.extent.height = h; ci.extent.depth = 1;
	ci.mipLevels = 1; ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT; ci.tiling = VK_IMAGE_TILING_OPTIMAL;
	ci.usage = like->depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT; /* (DST: vk_hdr.h hdr_scene_snap copies into one) */
	ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	VKC(vkCreateImage(vd, &ci, 0, &t->img));
	vkGetImageMemoryRequirements(vd, t->img, &rq);
	t->mem = mem_alloc(rq, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
	if (t->mem.block < 0) die("allocating image memory", VK_ERROR_OUT_OF_DEVICE_MEMORY);
	VKC(vkBindImageMemory(vd, t->img, blocks[t->mem.block].mem, t->mem.off));
	t->view = make_view(t, VK_IMAGE_VIEW_TYPE_2D, t->sw, 0, 1, 0, 1, 0);
	t->att = (VkImageView *)calloc(1, sizeof(VkImageView));
	t->lay = VK_IMAGE_LAYOUT_UNDEFINED;
	LOG("xrc: vulkan: half-resolution effects: a %ux%u %s image\n", w, h, like->depth ? "depth" : "color");
	return t;
}
/* ============================================================================================ internal resolution */
/* XRC_INTERNAL_RES=<height> (the launcher's Internal Resolution, with DLSS or FSR; 2026-12-09): hle_kernel32.c
 * build_cmdline gives the game that size, of the output's shape, and the output size here as XRC_UP_OUT=WxH. The game
 * draws everything at the internal size; DLSS / FSR make its finished 3D image at the output size as the game copies it
 * into the surface it draws the HUD over (stretch_do -> taa_copy). From that copy on, that surface and the back buffer
 * are output-size images standing in for the game's (Res.up, given by surface_image): the HUD, the menus and the movies
 * drawn into them at the output size -- the viewport, scissor, clear and copy rectangles the game gives scaled
 * (up_kx / up_ky, up_rect) -- and the back buffer presented at it. A depth surface bound with a stand-in gets a twin of
 * the stand-in's size (up_depth: the scene's depth copied in, once a frame -- the 3D HUD pieces drawn after the resolve
 * test against it). The HUD surface's stand-in is copied back into the game's each frame (up_present: a later frame may
 * sample it); a read-back of either (GetRenderTargetData) gets the game's size (up_down). Without DLSS / FSR at the
 * resolve (failed, or not this GPU's) the 3D image is scaled up as it is copied. */
static int up_state = -1;
static u32 up_ow, up_oh;
static int up_on(void) {
	if (up_state < 0) {
		const char *e = xrc_getenv("XRC_UP_OUT");
		unsigned w = 0, h = 0;
		up_state = e && sscanf(e, "%ux%u", &w, &h) == 2 && w >= 320 && h >= 200 && w <= 16384 && h <= 16384;
		if (up_state) { up_ow = w; up_oh = h; }
	}
	return up_state;
}
/* the stand-in for r (or a depth twin): r's format, conversion and channel mapping, at w x h */
static Res *up_image(const Res *like, u32 w, u32 h) {
	VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	VkMemoryRequirements rq;
	Res *t = (Res *)calloc(1, sizeof *t);
	t->kind = K_SURF; t->d3dfmt = like->d3dfmt; t->fmt = like->fmt; t->sw = like->sw; t->w = w; t->h = h; t->d = 1;
	t->levels = 1; t->layers = 1; t->bpp_block = like->bpp_block; t->blend_ok = like->blend_ok; t->samples = 1; t->lin_ok = like->lin_ok;
	t->unpack = like->unpack; t->depth = like->depth; t->stencil = like->stencil; t->can_att = !like->depth;
	ci.imageType = VK_IMAGE_TYPE_2D; ci.format = t->fmt;
	ci.extent.width = w; ci.extent.height = h; ci.extent.depth = 1;
	ci.mipLevels = 1; ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT; ci.tiling = VK_IMAGE_TILING_OPTIMAL;
	ci.usage = (like->depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT) |
	           VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	VKC(vkCreateImage(vd, &ci, 0, &t->img));
	vkGetImageMemoryRequirements(vd, t->img, &rq);
	t->mem = mem_alloc(rq, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
	if (t->mem.block < 0) die("allocating image memory", VK_ERROR_OUT_OF_DEVICE_MEMORY);
	VKC(vkBindImageMemory(vd, t->img, blocks[t->mem.block].mem, t->mem.off));
	t->view = make_view(t, VK_IMAGE_VIEW_TYPE_2D, t->sw, 0, 1, 0, 1, 0);
	t->att = (VkImageView *)calloc(1, sizeof(VkImageView));
	t->lay = VK_IMAGE_LAYOUT_UNDEFINED;
	return t;
}
/* a scaled copy of the whole of s into the whole of d (color: drawn, linear) */
static void up_copy(Res *s, Res *d) {
	VkImageBlit b;
	memset(&b, 0, sizeof b);
	b.srcSubresource.aspectMask = b.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	b.srcSubresource.layerCount = b.dstSubresource.layerCount = 1;
	b.srcOffsets[1].x = (int)s->w; b.srcOffsets[1].y = (int)s->h; b.srcOffsets[1].z = 1;
	b.dstOffsets[1].x = (int)d->w; b.dstOffsets[1].y = (int)d->h; b.dstOffsets[1].z = 1;
	clears_flush(s); clears_flush(d);
	end_render();
	if (!blit_draw(s, 0, 0, d, 0, 0, &b, 1, 0, 0)) {
		static int said;
		if (!said++) xrc_log("xrc: vulkan: internal resolution: a %ux%u -> %ux%u copy failed\n", s->w, s->h, d->w, d->h);
	}
}
/* r (the back buffer, or the HUD's surface) given its output-size stand-in (its contents copied in): 1 if it has one */
static int up_attach(Res *r) {
	if (!r || r->upof) return r != 0 && r->upof != 0;
	if (r->up) return 1;
	if (!up_on() || r->depth || r->samples != 1 || !r->can_att || r->levels != 1 || r->layers != 1 || r->narrow) return 0;
	if (r->w != dev.pp[0] || r->h != dev.pp[1] || (up_ow <= r->w && up_oh <= r->h)) return 0; /* (the back buffer's size only) */
	r->up = up_image(r, up_ow, up_oh);
	r->up->upof = r;
	up_copy(r, r->up);
	{
		static int said;
		if (said++ < 4) xrc_log("xrc: vulkan: internal resolution: a %ux%u surface drawn at %ux%u\n", r->w, r->h, up_ow, up_oh);
	}
	return 1;
}
/* the depth twin of dr for a rendering into the stand-in c (the scene's depth copied in once a frame; cleared when the
 * GPU cannot scale-copy that depth format) */
static Res *up_depth(Res *dr, const Res *c) {
	Res *t = dr->zup;
	if (t && (t->w != c->w || t->h != c->h)) { end_render(); fx_retire(t); t = dr->zup = 0; }
	if (!t) t = dr->zup = up_image(dr, c->w, c->h);
	if (dr->zup_frame != frame_no + 1) {
		VkImageAspectFlags asp = VK_IMAGE_ASPECT_DEPTH_BIT | (dr->stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
		int lost = dr->zlost; /* (not stored by its last rendering: kept from now on -- ZREAD -- cleared this once) */
		dr->zup_frame = frame_no + 1;
		clears_flush(dr);
		ZREAD(dr);
		if (fmt_supports(dr->fmt, VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT) && !lost) {
			VkImageBlit b;
			memset(&b, 0, sizeof b);
			b.srcSubresource.aspectMask = b.dstSubresource.aspectMask = asp;
			b.srcSubresource.layerCount = b.dstSubresource.layerCount = 1;
			b.srcOffsets[1].x = (int)dr->w; b.srcOffsets[1].y = (int)dr->h; b.srcOffsets[1].z = 1;
			b.dstOffsets[1].x = (int)t->w; b.dstOffsets[1].y = (int)t->h; b.dstOffsets[1].z = 1;
			bq_add(dr, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL); bq_add(t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
			IMG_R_XFER(dr); IMG_W_XFER(t); bq_go();
			vkCmdBlitImage(cb, dr->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_NEAREST);
		} else {
			VkClearDepthStencilValue cv = {1.0f, 0};
			VkImageSubresourceRange sr;
			static int said;
			if (!lost && !said++) xrc_log("xrc: vulkan: internal resolution: this GPU cannot scale-copy depth format %d: the HUD's depth cleared instead\n", (int)dr->fmt);
			memset(&sr, 0, sizeof sr);
			sr.aspectMask = asp; sr.levelCount = 1; sr.layerCount = 1;
			bq_add(t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL); IMG_W_XFER(t); bq_go();
			vkCmdClearDepthStencilImage(cb, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &sr);
		}
	}
	return t;
}
/* a rectangle the game gave for its surface, made the stand-in's (r: the stand-in) */
static void up_rect(const Res *r, VkOffset3D o[2]) {
	double kx, ky;
	if (!r || !r->upof) return;
	kx = (double)r->w / r->upof->w; ky = (double)r->h / r->upof->h;
	o[0].x = (int)floor(o[0].x * kx); o[0].y = (int)floor(o[0].y * ky);
	o[1].x = (int)ceil(o[1].x * kx); o[1].y = (int)ceil(o[1].y * ky);
	if (o[1].x > (int)r->w) o[1].x = (int)r->w;
	if (o[1].y > (int)r->h) o[1].y = (int)r->h;
}
/* (be_rt_data) the stand-in's picture in the game's surface, at the game's size: the surface returned */
static Res *up_down(Res *r) {
	if (!r || !r->upof) return r;
	up_copy(r, r->upof);
	return r->upof;
}
/* the window's size for the game's w x h: the output's (the game's own first 1x1 device left alone) */
static void up_out_size(int *w, int *h) {
	if (up_on() && *w >= 320 && *h >= 200 && ((u32)*w < up_ow || (u32)*h < up_oh)) { *w = (int)up_ow; *h = (int)up_oh; }
}
/* (be_present) the back buffer given its stand-in; the HUD's surface's copied back into the game's (a later frame, or
 * the game's own effects, may sample it) */
static void up_present(Obj *bbo, Res *hud) {
	u32 f, l;
	Res *bg = bbo ? surface_game(bbo, &f, &l) : 0;
	if (!up_on()) return;
	if (bg && !f && !l) up_attach(bg);
	if (hud && hud->up && hud != bg) up_copy(hud->up, hud);
}
/* the current 3D image and depth, when the effects can be drawn at half resolution into them (0: not) */
static int fx_targets(Res **ps_, Res **pd) {
	Obj *so = dev_rt(0), *dso = dev_ds();
	u32 f = 1, l = 1, df = 1, dl = 1, k;
	Res *s = so ? surface_image(so, &f, &l) : 0, *d = dso ? surface_image(dso, &df, &dl) : 0;
	for (k = 1; k < 4; k++) if (dev.rt[k]) return 0;
	if (il_now()) return 0; /* (vk_il.h: drawn interlaced -- the effects too) */
	if (!s || !d || s->depth || !d->depth || f || l || df || dl || s->samples != 1 || d->samples != 1 || !s->can_att || s->narrow) return 0;
	if (s->w != d->w || s->h != d->h || s->w < 64 || s->h < 64 || s->cube || s->vol || d->cube) return 0;
	*ps_ = s; *pd = d;
	return 1;
}
static int fx_wanted(const PKey *key, const Shader *ps, u32 type) {
	int el;
	Res *s, *d;
	if (hfx_on < 0) {
		const char *e = xrc_getenv("XRC_VK_HALF_FX"), *m = xrc_getenv("XRC_VK_HALF_FX_MIN");
		int v = e ? atoi(e) : 0;
		hfx_on = v == 1 || v == 2;
		hfx_div = v == 2 ? 4 : 2;
		if (m && atoi(m) > 0) hfx_min = atoi(m);
		LOG("xrc: vulkan: effects at %s resolution\n", !hfx_on ? "full" : hfx_div == 4 ? "quarter" : "half");
	}
	if (!hfx_on || DBG_OFF(DBG_HALFFX)) return 0;
	if (plain_shadows()) { /* (a shadow map sampled: a square R32F render target -- the lighting, kept whole) */
		u32 kk;
		for (kk = 0; kk < 16; kk++) if (ps->info.sampler[kk]) {
			Obj *t = dev_tex(kk);
			Res *tr = t && t->kind == K_TEX ? res_of(t) : 0;
			if (tr && tr->can_att && tr->d3dfmt == 114 && tr->w == tr->h) return 0;
		}
	}
	el = (key->be & 1) && !(key->be & 0x10) && key->zt && !key->zw && !key->st && key->nrt == 1 && (key->zf == 2 || key->zf == 4) &&
	     key->bo == 1 && key->db == 2 && key->sb >= 1 && key->sb <= 6 && key->boa == 1 && key->dba == 2 && key->sba >= 1 && key->sba <= 6 &&
	     !ps->info.uses_vpos && type != 1 && key->fill == 3 && rt_samples() == 1 &&
	     dev.rs[154] != FOURCC('A', '2', 'M', '1') && dev.rs[181] != FOURCC('A', 'T', 'O', 'C');
	if (fx_frame != frame_no) { /* (a new frame: its runs) */
		if (fx_run && fx_runi < 64) fx_cur[fx_runi] = (uint16_t)(fx_run < 65535 ? fx_run : 65535);
		memcpy(fx_prev, fx_cur, sizeof fx_prev); memset(fx_cur, 0, sizeof fx_cur);
		fx_run = fx_runi = 0; fx_frame = frame_no;
	}
	if (!el) {
		if (fx_run) { if (fx_runi < 64) fx_cur[fx_runi] = (uint16_t)(fx_run < 65535 ? fx_run : 65535); fx_runi++; fx_run = 0; }
		return 0;
	}
	fx_run++;
	if (!in_fx && !(fx_runi < 64 && fx_prev[fx_runi] >= hfx_min) && fx_run < hfx_min) return 0;
	if (!fx_targets(&s, &d)) return 0;
	if (in_fx && fx_scene == s && fx_sdepth == d) return 1;
	{ /* the depth must be there: stored by the rendering under way, or by the last one (and kept from now on: read here) */
		int lost = in_render && !r_pending && r_ri.pDepthAttachment && r_dres == d ? r_da.storeOp != VK_ATTACHMENT_STORE_OP_STORE : d->zlost;
		ZREAD(d);
		if (lost) return 0;
	}
	if (!(fx_c = fx_image(fx_c, s, (s->w + hfx_div - 1) / hfx_div, (s->h + hfx_div - 1) / hfx_div)) || !(fx_z = fx_image(fx_z, d, (s->w + hfx_div - 1) / hfx_div, (s->h + hfx_div - 1) / hfx_div))) return 0;
	if (!zdown_pipe(s->fmt, d->fmt) || !blit_pipe(s->fmt, 2) || !fmt_supports(s->fmt, VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)) return 0;
	return 1;
}
static void fx_pend_settle(Res *r);
/* the effects' rendering begun (instead of begin_render): into the half image, its depth halved first (fx_zdown) */
static int fx_begin(void) {
	Res *s, *d;
	float *v, *u;
	u32 hw, hh, k;
	if (!fx_targets(&s, &d)) return 0;
	if (in_render && in_fx && fx_scene == s && fx_sdepth == d) return 1;
	end_render();
	fx_pend_settle(s);
	clears_flush(s); clears_flush(d);
	il_why = "effects"; il_written(s, 0); il_read(d); /* (vk_il.h) */
	if (s->fz_watch | s->fz_stale) fz_read(s);
	hw = fx_c->w; hh = fx_c->h;
	fx_voff = ring_alloc(6 * 32, 16, (void **)&v);
	fx_uoff = ring_alloc(SM3_UBO_SIZE, props.limits.minUniformBufferOffsetAlignment > 16 ? props.limits.minUniformBufferOffsetAlignment : 16, (void **)&u);
	{
		const float q[6][4] = {{-1, -1, 0, 0}, {1, -1, 1, 0}, {-1, 1, 0, 1}, {1, -1, 1, 0}, {1, 1, 1, 1}, {-1, 1, 0, 1}};
		for (k = 0; k < 6; k++) {
			v[k * 8 + 0] = q[k][0]; v[k * 8 + 1] = q[k][1]; v[k * 8 + 2] = 0.0f; v[k * 8 + 3] = 1.0f;
			v[k * 8 + 4] = q[k][2]; v[k * 8 + 5] = q[k][3]; v[k * 8 + 6] = 0.0f; v[k * 8 + 7] = 1.0f;
		}
	}
	memset(u, 0, SM3_UBO_SIZE);
	u[0] = ((float)hfx_div * 0.5f - 0.5f) / (float)d->w; u[1] = ((float)hfx_div * 0.5f - 0.5f) / (float)d->h; u[2] = -u[0]; u[3] = -u[1]; /* (the block's corner texels: half 2x2 -- all of it --, quarter 4x4) */
	fx_scene = s; fx_sdepth = d;
	memset(r_ca, 0, sizeof r_ca);
	r_ca[0].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
	r_ca[0].imageView = attach_view(fx_c, 0, 0);
	r_ca[0].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	r_ca[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; /* (0: nothing added) */
	r_ca[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	r_res[0] = fx_c; r_fl[0][0] = r_fl[0][1] = 0;
	memset(&r_da, 0, sizeof r_da);
	r_da.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
	r_da.imageView = attach_view(fx_z, 0, 0);
	r_da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
	r_da.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; /* (fx_zdown writes all of it) */
	r_da.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
	r_sa = r_da;
	r_dres = fx_z; r_dfl[0] = r_dfl[1] = 0;
	memset(&r_ri, 0, sizeof r_ri);
	r_ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
	r_ri.renderArea.extent.width = hw; r_ri.renderArea.extent.height = hh;
	r_ri.layerCount = 1;
	r_ri.colorAttachmentCount = 1; r_ri.pColorAttachments = r_ca;
	r_ri.pDepthAttachment = &r_da;
	if (fx_z->stencil) r_ri.pStencilAttachment = &r_sa;
	r_pending = 1; r_cleared = 1; r_folded = 0;
	in_render = 1; in_fx = 1; fx_zpend = 1;
	memcpy(cur_rt, dev.rt, sizeof cur_rt);
	cur_ds = dev.ds;
	cur_extent = r_ri.renderArea.extent;
	up_kx = up_ky = 1; /* (the scene's half image: never a stand-in's) */
	n_fx_seg++;
	return 1;
}
/* the scene's depth halved into the effects' (the rendering just begun: render_go) */
static void fx_zdown(void) {
	VkWriteDescriptorSet wr[1];
	VkDescriptorImageInfo ii;
	VkViewport vp;
	VkRect2D sc;
	float bc[4] = {0, 0, 0, 0};
	struct { float fix[4]; int afunc; float aref; float pad[2]; } pc;
	VkPipeline pipe = zdown_pipe(fx_c->fmt, fx_z->fmt);
	if (!pipe) return;
	vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
	memset(wr, 0, sizeof wr);
	bind_consts(fx_uoff, fx_uoff);
	ii.sampler = blit_smp[0];
	ii.imageView = fx_sdepth->view;
	ii.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	wr[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; wr[0].dstBinding = 2; wr[0].descriptorCount = 1;
	wr[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; wr[0].pImageInfo = &ii;
	vkCmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, playout, 0, 1, wr);
	memset(&pc, 0, sizeof pc);
	pc.afunc = 8;
	vkCmdPushConstants(cb, playout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, SM3_PUSH_SIZE, &pc);
	vp.x = 0; vp.y = 0; vp.width = (float)fx_z->w; vp.height = (float)fx_z->h; vp.minDepth = 0; vp.maxDepth = 1;
	vkCmdSetViewport(cb, 0, 1, &vp);
	sc.offset.x = sc.offset.y = 0; sc.extent.width = fx_z->w; sc.extent.height = fx_z->h;
	vkCmdSetScissor(cb, 0, 1, &sc);
	vkCmdSetBlendConstants(cb, bc);
	vkCmdSetDepthBias(cb, 0, 0, 0);
	vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
	vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xff);
	vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xff);
	vkCmdBindVertexBuffers(cb, 0, 1, &F->ring, &fx_voff);
	vkCmdDraw(cb, 6, 1, 0, 0);
}
/* the effects' rendering ended (end_render): the half image added to the 3D image */
static void fx_composite(void) {
	VkImageBlit b;
	memset(&b, 0, sizeof b);
	b.srcSubresource.aspectMask = b.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	b.srcSubresource.layerCount = b.dstSubresource.layerCount = 1;
	b.srcOffsets[1].x = (int)fx_c->w; b.srcOffsets[1].y = (int)fx_c->h; b.srcOffsets[1].z = 1;
	b.dstOffsets[1].x = (int)fx_scene->w; b.dstOffsets[1].y = (int)fx_scene->h; b.dstOffsets[1].z = 1;
	if (!blit_draw(fx_c, 0, 0, fx_scene, 0, 0, &b, 1, 2, 0)) {
		static int said;
		if (!said++) fprintf(stderr, "xrc: vulkan: half-resolution effects: the composite failed (effects at full resolution)\n");
		hfx_on = 0;
	}
}


/* ============================================================================================ the game's picture
 * Options > Graphics > Brightness / Contrast / Saturation (the F1 menu's GAME BRIGHTNESS...): XRC_GAME_BRIGHTNESS 50..150,
 * XRC_GAME_CONTRAST 50..150, XRC_GAME_SATURATION 0..200, percent, 100 = as is -- the cutscenes' own are apart
 * (XRC_MOVIE_*: hle_d3d9.c movie_shader_colors, folded into the movie shader). The finished frame (the HUD in it) is
 * drawn once more through a 3x4 matrix into an image of its own (pic_img) at be_present, and that is what is shown --
 * the F1 page, the touch controls, the OSD drawn over it after, unadjusted; nothing of the game's own drawing changes
 * (the game's back buffer is untouched: it reads it again for its own effects). The same
 * three steps as the movies', on the game's (gamma-encoded) values: saturation about the pixel's luma (Rec. 709
 * weights: gray stays gray), contrast about mid-gray, brightness a gain. All three at 100: no pass at all.
 * Not while a movie is shown (hle_d3d9.c movie_quad counts xrc_movie_draws): the cutscene sliders are the movies'. Live:
 * read again on each change of the environment (the F1 menu). With HDR (vk_hdr.h hdr_pass): the 3D image it keeps
 * from before the HUD is adjusted the same way, so it still tells the HUD apart. */
extern volatile unsigned xrc_movie_draws;
static Res *pic_img[2];
static unsigned long long pic_frame = ~0ull;
static int pic_skip; /* (this frame: a movie on the screen -- or nothing to change) */
static float pic_c[24];
static float pic_pct(const char *name, int lo, int hi) {
	const char *e = xrc_getenv(name);
	char *end;
	long v;
	if (!e || !*e) return 1.0f;
	v = strtol(e, &end, 10);
	if (end == e) return 1.0f;
	return (float)(v < lo ? lo : v > hi ? hi : v) / 100.0f;
}
/* the frame's matrix (pic_c: c0..c2 the rows, c3 the offsets) and whether there is anything to do: 0 none */
static int pic_setup(void) {
	static unsigned g, seen;
	static unsigned long long movie_at;
	static int on;
	static float bri = 1, con = 1, sat = 1;
	if (pic_frame == frame_no) return !pic_skip;
	pic_frame = frame_no;
	if (XRC_ENV_CHANGED(g) || frame_no < 2) {
		float nb = pic_pct("XRC_GAME_BRIGHTNESS", 50, 150), nc = pic_pct("XRC_GAME_CONTRAST", 50, 150), ns = pic_pct("XRC_GAME_SATURATION", 0, 200);
		if (nb != bri || nc != con || ns != sat || frame_no < 2) {
			static const float w[3] = {0.2126f, 0.7152f, 0.0722f};
			int i, j;
			bri = nb; con = nc; sat = ns;
			on = bri != 1.0f || con != 1.0f || sat != 1.0f;
			memset(pic_c, 0, sizeof pic_c);
			for (i = 0; i < 3; i++) {
				for (j = 0; j < 3; j++) pic_c[i * 4 + j] = bri * con * ((1.0f - sat) * w[j] + (i == j ? sat : 0.0f));
				pic_c[12 + i] = bri * 0.5f * (1.0f - con);
			}
			if (on || frame_no >= 2) xrc_log("xrc: vulkan: the game's picture: brightness %.0f%%, contrast %.0f%%, saturation %.0f%%%s\n", bri * 100, con * 100, sat * 100, on ? "" : " (as is)");
		}
	}
	if (xrc_movie_draws != seen) { seen = xrc_movie_draws; movie_at = frame_no + 1; }
	pic_skip = !on || (movie_at && frame_no + 1 - movie_at < 15); /* (a movie drawn in the last 15 frames) */
	return !pic_skip;
}
/* src adjusted into pic_img[slot] (0 the back buffer, 1 HDR's 3D image) -- src itself when there is nothing to do or
 * it cannot be drawn */
static Res *pic_adjust(Res *src, int slot) {
	VkImageBlit b;
	Res *o;
	if (!src || src->samples > 1 || src->depth || !pic_setup() || !blit_setup() || !cadj_psm) return src;
	end_render();
	if (!(o = pic_img[slot] = fx_image(pic_img[slot], src, src->w, src->h))) return src;
	memset(&b, 0, sizeof b);
	b.srcSubresource.aspectMask = b.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	b.srcSubresource.layerCount = b.dstSubresource.layerCount = 1;
	b.srcOffsets[1].x = b.dstOffsets[1].x = (int)src->w; b.srcOffsets[1].y = b.dstOffsets[1].y = (int)src->h;
	b.srcOffsets[1].z = b.dstOffsets[1].z = 1;
	if (!blit_draw(src, 0, 0, o, 0, 0, &b, 0, 4, pic_c)) {
		static int said;
		if (!said++) xrc_log("xrc: vulkan: the game's picture could not be adjusted (%ux%u, format %d): shown as is\n", src->w, src->h, (int)src->fmt);
		return src;
	}
	return o;
}

#ifndef XRC_NO_TOOLS
static void pp_mark(u32 tag, u32 w, u32 h, u32 nc, u32 z) { /* (a pass of the runtime's own: tag 0: its end) */
	if (!tag) {
		if (!pp_open) return;
		if (rpp_stat) vkCmdEndQuery(cb, rpp_stat, (u32)fi * PP_MAX + pp_n[fi]);
		vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, ppool, (u32)fi * 2u * PP_MAX + 2u * pp_n[fi] + 1u);
		pp_n[fi]++; pp_open = 0;
	} else if (ppool && pp_rec[fi] && pp_n[fi] < PP_MAX && !pp_open) {
		PPass *q = &pp[fi][pp_n[fi]];
		vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, ppool, (u32)fi * 2u * PP_MAX + 2u * pp_n[fi]);
		memset(q, 0, sizeof *q);
		q->w = w; q->h = h; q->ncol = nc; q->depth = z; q->rt0 = tag;
		pp_open = 1;
		if (rpp_stat) vkCmdBeginQuery(cb, rpp_stat, (u32)fi * PP_MAX + pp_n[fi], 0);
	}
}
#endif
#include "vk_taa.h"
#include "vk_photo.h"
#include "vk_il.h" /* (XRC_INTERLACE: interlaced rendering -- after vk_taa.h: its full-screen triangle, taa_enabled) */
#include "vk_hdr.h" /* (XRC_HDR: an HDR swap chain, the SDR frame expanded -- after vk_taa.h: its full-screen triangle) */
/* A whole picture copied by a draw (2026-12-26): on AMD vkCmdCopyImage of a 1920x1080 one takes about three times as long
 * as drawing it (its compressed colour is undone for it). The same bits: a texel to a pixel, no filter. Not then: small
 * ones, depth, several levels, samples or layers, other than 8 bits a channel, no room in the ring (it would submit).
 * XRC_VK_COPY_DRAW=0 / 1; unset: on AMD. 1: done */
static int blit_draw(Res *s, u32 sf, u32 sl, Res *d, u32 df, u32 dl, const VkImageBlit *b, int linear, int prog, const float *pc6);
static int copy_draw(Res *s, Res *d) {
	static int on = -1;
	VkImageBlit b;
	if (on < 0) { const char *e = xrc_getenv("XRC_VK_COPY_DRAW"); on = e ? atoi(e) != 0 : props.vendorID == 0x1002u; }
	if (!on || s == d || s->depth || d->depth || s->w != d->w || s->h != d->h || s->w < 256 || s->h < 256 || s->levels != 1 || d->levels != 1 || s->layers != 1 || d->layers != 1 ||
	    s->samples > 1 || d->samples > 1 || s->fmt != d->fmt || s->fmt != VK_FORMAT_B8G8R8A8_UNORM || !raw_copy_ok(s, d) || !d->can_att || (in_render && !r_pending) || !ring_fits(SM3_UBO_SIZE + 1024, 256)) return 0;
	memset(&b, 0, sizeof b);
	b.srcSubresource.aspectMask = b.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; b.srcSubresource.layerCount = b.dstSubresource.layerCount = 1;
	b.srcOffsets[1].x = b.dstOffsets[1].x = (int)s->w; b.srcOffsets[1].y = b.dstOffsets[1].y = (int)s->h; b.srcOffsets[1].z = b.dstOffsets[1].z = 1;
	return blit_draw(s, 0, 0, d, 0, 0, &b, 0, 0, 0);
}
static int whole_rects(const VkImageBlit *b, const Res *s, const Res *d) {
	return !b->srcOffsets[0].x && !b->srcOffsets[0].y && b->srcOffsets[1].x == (int)s->w && b->srcOffsets[1].y == (int)s->h && !b->dstOffsets[0].x && !b->dstOffsets[0].y && b->dstOffsets[1].x == (int)d->w && b->dstOffsets[1].y == (int)d->h;
}
static int cp_dead_on(void);
static void stretch_do(const u32 *a, int may_defer) {
	Obj *so = obj_of(a[0]), *dso = obj_of(a[2]);
	u32 sf, sl, df, dl;
	Res *s, *d;
	VkImageBlit b;
	int up_res = 0; /* (XRC_INTERNAL_RES: the 3D image into the HUD surface's stand-in -- DLSS / FSR upscale it) */
	int ilc;
	if (!so || !dso) return;
	s = surface_ready(so, &sf, &sl);
	d = surface_image(dso, &df, &dl);
	if (!s || !d) return;
	d->wframe = frame_no + 1;
	CAP(cap_note("a copy (StretchRect): img %p %ux%u -> img %p %ux%u%s", (void *)s->img, s->w, s->h, (void *)d->img, d->w, d->h, may_defer ? " (may be held back)" : ""));
	if (s->depth) ZREAD(s);
	clears_flush(s); clears_flush(d);
	end_render();
	ilc = a[2] != hud_rt && il_copy_ok(s, d, sf | sl | df | dl, a[1] || a[3]); /* (vk_il.h the field chain: field into field -- below, when made) */
	if (!ilc) { il_why = "copied"; il_read(s); il_why = "copied into"; il_written(d, 0); } /* (vk_il.h) */
	memset(&b, 0, sizeof b);
	b.srcSubresource.aspectMask = s->depth ? VK_IMAGE_ASPECT_DEPTH_BIT | (s->stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0) : VK_IMAGE_ASPECT_COLOR_BIT;
	b.srcSubresource.mipLevel = sl; b.srcSubresource.baseArrayLayer = sf; b.srcSubresource.layerCount = 1;
	b.dstSubresource = b.srcSubresource;
	b.dstSubresource.aspectMask = d->depth ? VK_IMAGE_ASPECT_DEPTH_BIT | (d->stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0) : VK_IMAGE_ASPECT_COLOR_BIT;
	b.dstSubresource.mipLevel = dl; b.dstSubresource.baseArrayLayer = df;
	rect_of(a[1], dim(s->w, sl), dim(s->h, sl), b.srcOffsets);
	rect_of(a[3], dim(d->w, dl), dim(d->h, dl), b.dstOffsets);
	if (a[1]) up_rect(s, b.srcOffsets); /* (the game's rectangles on a stand-in: XRC_INTERNAL_RES) */
	if (a[3]) up_rect(d, b.dstOffsets);
	if (s->depth != d->depth || (s->depth && s->fmt != d->fmt)) return;
	if (s->samples > 1) { /* multisampled: resolved (straight into d when it is the same size and format) */
		if (d->samples == 1 && s->fmt == d->fmt && s->w == dim(d->w, dl) && s->h == dim(d->h, dl) && b.srcOffsets[0].x == 0 && b.srcOffsets[0].y == 0 &&
		    b.srcOffsets[1].x == (int)s->w && b.srcOffsets[1].y == (int)s->h && !memcmp(b.srcOffsets, b.dstOffsets, sizeof b.srcOffsets) && !s->depth) {
			VkImageResolve rv;
			memset(&rv, 0, sizeof rv);
			rv.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; rv.srcSubresource.layerCount = 1;
			rv.dstSubresource = b.dstSubresource;
			rv.extent.width = s->w; rv.extent.height = s->h; rv.extent.depth = 1;
			PP_OP(0);
			bq_add(s, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL); bq_add(d, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
			IMG_R_XFER(s); IMG_W_XFER(d); bq_go();
			vkCmdResolveImage(cb, s->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rv);
			return;
		}
		if (!(s = resolved_of(s))) return;
		b.srcSubresource.mipLevel = 0; b.srcSubresource.baseArrayLayer = 0;
	}
	if (d->samples > 1) { /* (into a multisampled surface: not done) */
		static int said;
		if (!said++) fprintf(stderr, "xrc: vulkan: StretchRect into a multisampled surface: skipped\n");
		return;
	}
	{ /* XRC_INTERNAL_RES: the finished 3D image into the HUD's surface -- from now on that surface's output-size stand-in (up_attach) */
		int whole = b.srcOffsets[0].x == 0 && b.srcOffsets[0].y == 0 && b.srcOffsets[1].x == (int)s->w && b.srcOffsets[1].y == (int)s->h;
		if (a[2] == hud_rt && hud_rt && whole && s != d && !d->upof && !s->depth && !d->depth && s->samples == 1 && !sf && !sl && !df && !dl &&
		    s->w == d->w && s->h == d->h && !memcmp(b.srcOffsets, b.dstOffsets, sizeof b.srcOffsets) && up_on() && up_attach(d)) {
			d = d->up;
			b.dstOffsets[1].x = (int)d->w; b.dstOffsets[1].y = (int)d->h;
		}
		up_res = d->upof && d->upof->w == s->w && d->upof->h == s->h && whole && b.dstOffsets[0].x == 0 && b.dstOffsets[0].y == 0 &&
		         b.dstOffsets[1].x == (int)d->w && b.dstOffsets[1].y == (int)d->h;
	}
	if (a[2] == hud_rt && hud_rt && s != d && !s->depth && s->samples == 1 && sf == 0 && sl == 0 && dl == 0 && df == 0 && ((s->w == d->w && s->h == d->h) || up_res))
		ph_hud_frame = frame_no; /* (vk_photo.h: the HUD comes after this) */
	if (a[2] == hud_rt && hud_rt && s != d && !s->depth && s->samples == 1 && sf == 0 && sl == 0 && dl == 0 && df == 0 &&
	    ((s->w == d->w && s->h == d->h && b.srcOffsets[0].x == 0 && b.srcOffsets[0].y == 0 && b.srcOffsets[1].x == (int)s->w && b.srcOffsets[1].y == (int)s->h &&
	      !memcmp(b.srcOffsets, b.dstOffsets, sizeof b.srcOffsets)) || up_res) &&
	    (taa_copy(s, d, &b) || (!up_res && fxaa_copy(s, d, &b)))) {
		if (hdr_want > 0) hdr_scene_snap(d); /* (XRC_HDR: the 3D image before the HUD -- as TAA / FXAA left it) */
		return; /* (the 3D image into the HUD's surface: through TAA or FXAA) */
	}
	if (hdr_want > 0 && a[2] == hud_rt && hud_rt && s != d && !s->depth && s->samples == 1 && sf == 0 && sl == 0 && dl == 0 && df == 0 && s->w == d->w && s->h == d->h)
		hdr_scene_snap(s); /* (XRC_HDR: the 3D image before the HUD, copied as it is) */
	if (may_defer && npend < NPEND) { /* (be_stretch_rect: a full-size copy) */
		memcpy(pend[npend].a, a, sizeof pend[npend].a);
		/* (no rectangles: the whole surfaces, as full_copy checked. The game's are pointers into its stack, gone by
		 * the time a held-back copy is made -- the copy into the back buffer that a movie frame's texture locks
		 * made came out black: the 1920x1080 movies flickered) */
		pend[npend].a[1] = pend[npend].a[3] = 0;
		pend[npend].s = s; pend[npend].d = d;
		npend++;
		return;
	}
	if (ilc && il_copy_fields(s, d)) return; /* (vk_il.h) */
	PP_OP(0);
#ifndef XRC_NO_TOOLS
	if (ppool && pp_rec[fi] && !hitch_ms)
		fprintf(stderr, "xrc: vulkan: (the frame of the renderings below) blit %08x %ux%u fmt %u%s -> %08x %ux%u fmt %u, rects %d,%d-%d,%d -> %d,%d-%d,%d, filter %u, before rendering %u (bb %d swap %u)\n",
		        a[0], s->w, s->h, (u32)s->fmt, s->depth ? " (depth)" : "", a[2], d->w, d->h, (u32)d->fmt, b.srcOffsets[0].x, b.srcOffsets[0].y, b.srcOffsets[1].x,
		        b.srcOffsets[1].y, b.dstOffsets[0].x, b.dstOffsets[0].y, b.dstOffsets[1].x, b.dstOffsets[1].y, a[4], pp_n[fi], a[2] == dev.backbuf, dev.pp[6]);
#endif
	if (blit_draw_on < 0) blit_draw_on = !(xrc_getenv("XRC_VK_BLIT_DRAW") && !atoi(xrc_getenv("XRC_VK_BLIT_DRAW")));
	if (blit_draw_on && ((blit_setup() && blit_all) || !(raw_copy_ok(s, d) && b.srcOffsets[1].x - b.srcOffsets[0].x == b.dstOffsets[1].x - b.dstOffsets[0].x &&
	                                    b.srcOffsets[1].y - b.srcOffsets[0].y == b.dstOffsets[1].y - b.dstOffsets[0].y)) &&
	    blit_draw(s, b.srcSubresource.baseArrayLayer, b.srcSubresource.mipLevel, d, df, dl, &b, !(s->depth || (a[4] == 1 && !s->upof && !d->upof)), 0, 0))
		return; /* (scaled or converted: drawn) */
	if (whole_rects(&b, s, d) && !sf && !sl && !df && !dl && copy_draw(s, d)) return;
	{ /* (the same image: GENERAL) */
		VkImageLayout sl2 = s == d ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dl2 = s == d ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		bq_add(s, sl2); bq_add(d, dl2);
		IMG_R_XFER(s); IMG_W_XFER(d); bq_go();
	}
	if (raw_copy_ok(s, d) && b.srcOffsets[1].x - b.srcOffsets[0].x == b.dstOffsets[1].x - b.dstOffsets[0].x &&
	    b.srcOffsets[1].y - b.srcOffsets[0].y == b.dstOffsets[1].y - b.dstOffsets[0].y && b.srcOffsets[1].x > b.srcOffsets[0].x &&
	    b.srcOffsets[1].y > b.srcOffsets[0].y && b.dstOffsets[0].x >= 0 && b.dstOffsets[0].y >= 0 && b.srcOffsets[0].x >= 0 && b.srcOffsets[0].y >= 0) {
		/* the same size and format: a copy (no filtering to do; a blit may take a slower path -- on an AMD GPU two
		 * 1280x720 blits took ~2.8 ms) */
		VkImageCopy ic;
		ic.srcSubresource = b.srcSubresource; ic.dstSubresource = b.dstSubresource;
		ic.srcOffset = b.srcOffsets[0]; ic.dstOffset = b.dstOffsets[0];
		ic.extent.width = (u32)(b.srcOffsets[1].x - b.srcOffsets[0].x);
		ic.extent.height = (u32)(b.srcOffsets[1].y - b.srcOffsets[0].y);
		ic.extent.depth = 1;
		vkCmdCopyImage(cb, s->img, s->lay, d->img, d->lay, 1, &ic);
	} else
		vkCmdBlitImage(cb, s->img, s->lay, d->img, d->lay, 1, &b,
		               s->depth || (a[4] == 1 && !s->upof && !d->upof) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR); /* (a stand-in's: scaled -- linear) */
}
static void be_color_fill(const u32 *a) {
	Obj *so = (PP_OP(1), obj_of(a[0]));
	u32 f, l, c = a[2];
	Res *r;
	VkClearColorValue col;
	VkImageSubresourceRange sr;
	if (!so || !(r = surface_image(so, &f, &l)) || r->depth || is_dxt(r->d3dfmt)) return;
	end_render();
	clears_flush(r);
	il_written(r, !a[1] && !f && !l); /* (vk_il.h) */
	col.float32[0] = ((c >> 16) & 0xff) / 255.0f; col.float32[1] = ((c >> 8) & 0xff) / 255.0f;
	col.float32[2] = (c & 0xff) / 255.0f; col.float32[3] = (c >> 24) / 255.0f;
	sr.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; sr.baseMipLevel = l; sr.levelCount = 1; sr.baseArrayLayer = f; sr.layerCount = 1;
	if (a[1]) { /* a rect: as a clear in a rendering of that surface */
		VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
		VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
		VkClearAttachment cl;
		VkClearRect cr;
		VkOffset3D o[2];
		if (!fmt_supports(r->fmt, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) return;
		rect_of(a[1], dim(r->w, l), dim(r->h, l), o);
		up_rect(r, o); /* (a stand-in: XRC_INTERNAL_RES) */
		bq_add(r, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
		img_access(r, 1, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
		bq_go();
		ca.imageView = attach_view(r, f, l); ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		ca.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		ri.renderArea.extent.width = dim(r->w, l); ri.renderArea.extent.height = dim(r->h, l);
		ri.layerCount = 1; ri.colorAttachmentCount = 1; ri.pColorAttachments = &ca;
		vkCmdBeginRendering(cb, &ri);
		cl.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; cl.colorAttachment = 0; cl.clearValue.color = col;
		cr.rect.offset.x = o[0].x; cr.rect.offset.y = o[0].y;
		cr.rect.extent.width = (u32)(o[1].x - o[0].x); cr.rect.extent.height = (u32)(o[1].y - o[0].y);
		cr.baseArrayLayer = 0; cr.layerCount = 1;
		if (o[1].x > o[0].x && o[1].y > o[0].y) vkCmdClearAttachments(cb, 1, &cl, 1, &cr);
		vkCmdEndRendering(cb);
	} else {
		bq_add(r, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL); IMG_W_XFER(r); bq_go();
		vkCmdClearColorImage(cb, r->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &col, 1, &sr);
	}
}

/* an image level read back into memory (waits for the GPU); raw: as the image stores it (a converted one's -- unpack 3
 * -- B8G8R8A8, 4 bytes a texel; else in its D3D format) */
static int read_back(Res *r, u32 face, u32 level, void *dst, u32 size, int raw) {
	VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	VkMemoryRequirements rq;
	VkBuffer b;
	Alloc m;
	VkBufferImageCopy bc;
	u32 conv;
	clears_flush(r);
	il_why = "read back"; il_read(r); /* (vk_il.h) */
	if (r->samples > 1) { if (!(r = resolved_of(r))) return 0; face = level = 0; }
	conv = r->unpack == 3 && !raw ? dim(r->w, level) * dim(r->h, level) : 0; /* (texels converted back) */
	if (conv && (unsigned long long)conv * fmt_bytes(r->d3dfmt) > size) return 0;
	bi.size = conv ? (VkDeviceSize)conv * 4 : size;
	bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	VKC(vkCreateBuffer(vd, &bi, 0, &b));
	vkGetBufferMemoryRequirements(vd, b, &rq);
	m = mem_alloc(rq, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 1);
	if (m.block < 0) { vkDestroyBuffer(vd, b, 0); return 0; }
	VKC(vkBindBufferMemory(vd, b, blocks[m.block].mem, m.off));
	end_render();
	memset(&bc, 0, sizeof bc);
	bc.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	bc.imageSubresource.mipLevel = level; bc.imageSubresource.baseArrayLayer = face; bc.imageSubresource.layerCount = 1;
	bc.imageExtent.width = dim(r->w, level); bc.imageExtent.height = dim(r->h, level); bc.imageExtent.depth = 1;
	PP_OP(4);
	bq_add(r, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL); IMG_R_XFER(r); bq_go();
	vkCmdCopyImageToBuffer(cb, r->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b, 1, &bc);
	barrier();
	flush_wait();
	if (conv) {
		const u8 *sp = (const u8 *)blocks[m.block].map + m.off;
		u32 i, bpp = fmt_bytes(r->d3dfmt), c;
		for (i = 0; i < conv; i++) { memcpy(&c, sp + (size_t)i * 4, 4); cv_put(r->d3dfmt, (u8 *)dst + (size_t)i * bpp, c); }
	} else memcpy(dst, (unsigned char *)blocks[m.block].map + m.off, size);
	vkDestroyBuffer(vd, b, 0);
	mem_free(m);
	return 1;
}
static u32 be_rt_data(const u32 *a) {
	Obj *so = obj_of(a[0]), *d = obj_of(a[1]);
	u32 f, l, pitch, bits;
	Res *r;
	if (!so || !d || !(r = surface_image(so, &f, &l)) || r->depth || r->narrow || so->fmt != d->fmt) {
		LOG("xrc: vulkan: GetRenderTargetData %x -> %x failed (formats %u %u)\n", a[0], a[1], so ? so->fmt : 0, d ? d->fmt : 0);
		return 0x8876086cu;
	}
	r = up_down(r); /* (a stand-in: its picture at the game's size -- XRC_INTERNAL_RES) */
	bits = surf_bits(d, &pitch);
	if (pitch * rows_of(d->fmt, d->h) < r->bpp_block * dim(r->w, l) * dim(r->h, l)) { LOG("xrc: vulkan: GetRenderTargetData: too small\n"); return 0x8876086cu; }
	LOG("xrc: vulkan: GetRenderTargetData %ux%u\n", dim(r->w, l), dim(r->h, l));
	read_back(r, f, l, xrc_mem + bits, r->bpp_block * dim(r->w, l) * dim(r->h, l), 0);
	return 0;
}

/* the submit thread (the render thread off; XRC_VK_NO_SUBMIT_THREAD=1: none): a frame's last submit and its present
 * -- the driver's work, ~0.3-0.5 ms on the main thread (amdvlk) -- are handed to it, and the main thread goes on with
 * the next frame. It holds at most one job; the main thread waits for it (sp_wait) before anything else that uses the
 * queue, the swap chain or a fence: a submit, acquire, a fence wait (cs_wait), vkDeviceWaitIdle. An out-of-date present
 * only flags the swap chain (swap_ok = 0: rebuilt at the next present, as with the render thread) */
static struct {
	pthread_mutex_t m;
	pthread_cond_t c;
	int on, busy;
	VkCommandBuffer cb;
	VkSemaphore wait, signal;
	VkFence fence;
	u32 img;
	uint64_t id; /* (0: no present id) */
} sp_ = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, -1, 0, 0, 0, 0, 0, 0, 0};
static double sp_ms; /* (the thread's time in submit + present: the stats) */
#ifdef XRC_LSFG_HERE
#include "vk_lsfg.h"
#endif
static int sp_handoff; /* (submit_frame: the job made, not submitted) */
static void *sp_thread(void *a) {
	(void)a;
	xrc_thread_name("vk-submit");
#ifdef __ANDROID__
	xrc_android_game_thread("the submit thread"); /* (beside the game's threads, off the main core) */
#endif
	pthread_mutex_lock(&sp_.m);
	for (;;) {
		while (!sp_.busy) pthread_cond_wait(&sp_.c, &sp_.m);
		pthread_mutex_unlock(&sp_.m);
		{
			double t0 = now_ms();
			VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
			VkPipelineStageFlags ws = swap_wait_stage(); /* (the acquire: see swap_barrier) */
			VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
			VkPresentIdKHR pid = {VK_STRUCTURE_TYPE_PRESENT_ID_KHR};
			VkResult r;
			si.commandBufferCount = 1; si.pCommandBuffers = &sp_.cb;
			si.waitSemaphoreCount = 1; si.pWaitSemaphores = &sp_.wait; si.pWaitDstStageMask = &ws;
			si.signalSemaphoreCount = 1; si.pSignalSemaphores = &sp_.signal;
			VKC(vkQueueSubmit(queue, 1, &si, sp_.fence));
			pi.waitSemaphoreCount = 1; pi.pWaitSemaphores = &sp_.signal;
			pi.swapchainCount = 1; pi.pSwapchains = &swapchain; pi.pImageIndices = &sp_.img;
			if (sp_.id) { pid.swapchainCount = 1; pid.pPresentIds = &sp_.id; pi.pNext = &pid; }
#ifdef XRC_LSFG_HERE
			if (!swap_fg || !fg_go(sp_.img, sp_.signal, &r)) /* (or presented there, a made frame before it) */
#endif
			{ pthread_mutex_lock(&q_mu); r = vkQueuePresentKHR(queue, &pi); pthread_mutex_unlock(&q_mu); }
			win_presented(r);
			if (sp_.id && (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR)) {
				pw_last = sp_.id;
				if (sp_.id - 1 >= pw_first) vkWaitForPresentKHR_(vd, swapchain, sp_.id - 1, 40000000ull);
			}
			if (SWAP_REMAKE(r)) __atomic_store_n(&swap_ok, 0, __ATOMIC_RELEASE);
			else if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) { LOG("xrc: vulkan: present: %d\n", (int)r); present_error(r); }
			sp_ms += now_ms() - t0;
		}
		pthread_mutex_lock(&sp_.m);
		sp_.busy = 0;
		pthread_cond_broadcast(&sp_.c);
	}
	return 0;
}
static int sp_start(void) {
	pthread_t th;
	if (sp_.on >= 0) return sp_.on;
	sp_.on = 0;
	if (cs_on) return 0;
	if (xrc_getenv("XRC_VK_NO_SUBMIT_THREAD") && !swap_fg) { sp_.on = -1; return 0; } /* (asked again: the frame generation needs it) */
	if (xrc_thread_big(&th, sp_thread, 0) != 0) return 0;
	sp_.on = 1;
	LOG("xrc: vulkan: the submits and presents at a frame's end run on a thread (XRC_VK_NO_SUBMIT_THREAD=1: not)\n");
	return 1;
}
/* the submit thread idle (its job done); the GIL let go while waiting */
static void sp_wait(void) {
	if (sp_.on <= 0 || !__atomic_load_n(&sp_.busy, __ATOMIC_ACQUIRE)) return;
	{
		double t0 = now_ms();
		int tsp = xrc_ts_push(XS_PRESENT);
		xrc_gil_release();
		pthread_mutex_lock(&sp_.m);
		while (sp_.busy) pthread_cond_wait(&sp_.c, &sp_.m);
		pthread_mutex_unlock(&sp_.m);
		xrc_gil_acquire();
		xrc_ts_pop(tsp);
		{ double d_ = now_ms() - t0; present_ms += d_; blk_ms += d_; xrc_present_block_us += (unsigned long long)(d_ * 1000.0); }
	}
}

/* ============================================================================================ frames */
static int bf_flush; /* (begin_frame from flush_wait: in the middle of a frame -- its own staging buffers kept) */
/* the in-game menu's changes (xrc_menu.c) that the renderer keeps, taken between frames: FXAA, effects at half size,
 * anisotropic filtering (in the samplers' keys: new ones), HDR's paper white and peak, TAA on / off (not to or from
 * FSR / DLSS: their libraries are set up once -- the next start) */
static void vk_env_poll(void) {
	static unsigned g;
	const char *e;
	if (!XRC_ENV_CHANGED(g)) return;
	fxaa_q = -1;
	hfx_on = -1;
	il_on = -1; /* (vk_il.h: XRC_INTERLACE read again -- live) */
	force_aniso = aniso_env();
#ifdef XRC_LSFG_HERE
	if (fg_env() != fg.on) { fg.on = fg_env(); if (surface && swapchain && fg.have && fg.dev) __atomic_store_n(&swap_ok, 0, __ATOMIC_RELEASE); } /* (frame generation switched: the same) */
#endif
	if (vsync_env_off() != vsync_off && surface && swapchain) __atomic_store_n(&swap_ok, 0, __ATOMIC_RELEASE); /* (VSync switched: a new swap chain at this frame's present, as for a resize) */
	if ((e = xrc_getenv("XRC_HDR_PAPER")) && atof(e) >= 80.0 && atof(e) <= 1000.0) hdr_paper = (float)atof(e);
	if ((e = xrc_getenv("XRC_HDR_PEAK")) && atof(e) >= 100.0 && atof(e) <= 10000.0) hdr_peak = (float)atof(e);
	if (hdr_peak < hdr_paper) hdr_peak = hdr_paper;
#ifdef XRC_DLSS
	if (taa_on >= 0 && !taa_fsr && !taa_dlss) {
#else
	if (taa_on >= 0 && !taa_fsr) {
#endif
		const char *t = xrc_getenv("XRC_TAA"), *s = xrc_getenv("XRC_FSR"), *d = xrc_getenv("XRC_DLSS");
		int want = t && atoi(t) > 0;
		if (!(s && atoi(s) > 0) && !(d && atoi(d) > 0) && want != taa_on) {
			taa_on = -1; /* (taa_enabled: read again) */
			taa_hist_ok = 0; taa_prev_ok = 0; taa_resolved = ~0ull;
			if (!want) xrc_log("xrc: vulkan: TAA off\n");
		}
	}
}
#ifndef XRC_NO_TOOLS
/* XRC_MENU_SCRIPT (tools: tests of the in-game menu): "frame:sc+sc+...,frame:..." -- SDL scancodes pressed and let go (dSC only pressed, uSC only let go)
 * through boost_key, as the window's keys are, at those frames (in order) */
static void menu_script(void) {
	static const char *s;
	static int read;
	if (!read) { s = xrc_tool_env("XRC_MENU_SCRIPT"); read = 1; }
	while (s && *s) {
		char *e;
		unsigned long long f = strtoull(s, &e, 10);
		if (*e != ':' || f > frame_no) return;
		s = e + 1;
		for (;;) { /* (dNN: only pressed, uNN: only let go -- a key held from one to the other) */
			if (*s == 'c' || *s == 'n') { /* (cX;Y: a left click there, in thousandths of the page; nN: a controller's button, XRC_MN_*) */
				int k = *s++, x = (int)strtol(s, &e, 10), y = 0;
				if (k == 'c' && *e == ';') y = (int)strtol(e + 1, &e, 10);
				if (k == 'n') xrc_menu_nav(x);
				else { int k2, w = (int)swap_ext.width, h = (int)swap_ext.height; for (k2 = 0; k2 < 3; k2++) xrc_menu_mouse(k2 == 2 ? 4 : k2, (float)x * (float)w / 1000.0f, (float)y * (float)h / 1000.0f, w, h); }
				xrc_log("xrc: menu script: frame %llu: %s %d,%d\n", frame_no, k == 'c' ? "click" : "controller", x, y);
				s = e;
				if (*s != '+') break;
				s++;
				continue;
			}
			int ud = *s == 'd' || *s == 'u' ? *s++ : 0, sc = (int)strtol(s, &e, 10);
			if (ud != 'u') boost_key(sc, 1, 0);
			if (ud != 'd') boost_key(sc, 0, 0);
			xrc_log("xrc: menu script: frame %llu: key %d%s\n", frame_no, sc, ud == 'd' ? " down" : ud == 'u' ? " up" : "");
			s = e;
			if (*s != '+') break;
			s++;
		}
		if (*s == ',') s++; else s = 0;
	}
}
#endif
static void begin_frame(void) {
#ifndef XRC_NO_TOOLS
	{ /* XRC_MENU_MOVE=x,y,x,y,... (tools: one pointer move per frame) */
		static const char *s; static int read;
		if (!read) { s = xrc_tool_env("XRC_MENU_MOVE"); read = 1; }
		if (s && *s && xrc_menu_is_open() && xrc_menu_mouse_ready()) {
			int x, y, n = 0;
			if (sscanf(s, "%d,%d%n", &x, &y, &n) == 2) { xrc_menu_mouse(0, (float)x, (float)y, 0, 0); s += n; if (*s == ',') s++; }
			else s = 0;
		}
	}
	{ /* XRC_MENU_CLICK=x,y (tools: one left click on the page at that point, then done) */
		static const char *e; static int read, done;
		if (!read) { e = xrc_tool_env("XRC_MENU_CLICK"); read = 1; }
		if (e && !done && xrc_menu_is_open() && xrc_menu_mouse_ready()) { int x, y; if (sscanf(e, "%d,%d", &x, &y) == 2) { xrc_log("xrc: menu: click %d,%d\n", x, y); xrc_menu_mouse(1, (float)x, (float)y, (int)swap_ext.width, (int)swap_ext.height); xrc_menu_mouse(4, (float)x, (float)y, (int)swap_ext.width, (int)swap_ext.height); done = 1; } }
	}
	{ /* XRC_MENU_TAP=x,y (tools: one finger's tap on the page at that point, its pixels -- the touch path, xrc_menu_touch -- then done) */
		static const char *e; static int read, done;
		if (!read) { e = xrc_tool_env("XRC_MENU_TAP"); read = 1; }
		if (e && !done && xrc_menu_is_open() && xrc_menu_mouse_ready()) { int x, y; if (sscanf(e, "%d,%d", &x, &y) == 2) { xrc_log("xrc: menu: tap %d,%d\n", x, y); xrc_menu_touch(0, (float)x, (float)y, 0, 0); xrc_menu_touch(2, (float)x, (float)y, 0, 0); done = 1; } }
	}
	menu_script();
#endif
	vk_env_poll();
	VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	u32 k, nd = F->ndead, ndb = bf_flush ? 0 : F->ndeadb; /* (only what died before the waits below: the GIL goes in
	                                        * them, and what other threads release meanwhile may be in the frame just
	                                        * submitted, which this fence does not cover. In a flush stage_own's buffers
	                                        * are kept: this frame's, a draw may yet bind one) */
	if (F->submitted) {
		double t = now_ms();
		cs_wait(F->serial); /* (the render thread has submitted it) */
		if (sp_.fence == F->fence) sp_wait(); /* (or the submit thread) */
		int tsp = xrc_ts_push(XS_GPU);
		xrc_gil_release();
		VKC(vkWaitForFences(vd, 1, &F->fence, 1, ~0ull));
		xrc_gil_acquire();
		xrc_ts_pop(tsp);
		wait_ms += now_ms() - t;
		blk_ms += now_ms() - t; /* (the counter: waiting on the GPU, not the CPU's work) */
		HC(fwait, now_ms() - t);
#ifndef XRC_NO_TOOLS
		{ /* XRC_VK_TEST_GPU_WAIT=ms: the wait for the GPU made that much longer (the GIL let go), as on a GPU-bound computer --
		   * for testing what the game's other threads do meanwhile (rec_gate) */
			static int tw = -1;
			if (tw < 0) tw = xrc_tool_env("XRC_VK_TEST_GPU_WAIT") ? atoi(xrc_tool_env("XRC_VK_TEST_GPU_WAIT")) : 0;
			if (tw > 0) xrc_sleep((u32)tw); /* (it lets the GIL go itself) */
		}
#endif
		F->submitted = 0;
		pj_skip_log(n_pipe_waits);
		if (cvpool && cv_n[fi]) { /* (the coverage measured: see the color loads skipped) */
			uint64_t res[CV_Q];
			u32 j;
			int got = vkGetQueryPoolResults(vd, cvpool, (u32)fi * CV_Q, cv_n[fi], sizeof res, res, sizeof res[0], VK_QUERY_RESULT_64_BIT) == VK_SUCCESS;
			for (j = 0; j < cv_n[fi]; j++) {
				CovSig *c = cov_find(cv_sg[fi][j], 0);
				if (c && c->st == 1) c->st = !got ? 0 : res[j] == cv_px[fi][j] ? 2 : 3; /* (exactly: more samples than the target has are
				                                                                            * triangles over each other, or a driver counting a draw twice -- neither says it covers) */
			}
		}
	}
	if (cvpool) cv_n[fi] = 0;
	VKC(vkResetFences(vd, 1, &F->fence));
#ifndef XRC_NO_TOOLS
	int h_show = 0;
	double h_gpu = -1;
	if (tspool && F->ts_written) {
		uint64_t ts[2];
		if (vkGetQueryPoolResults(vd, tspool, (u32)fi * 2u, 2, sizeof ts, ts, sizeof ts[0], VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && ts[1] >= ts[0]) {
			double ms = (double)(ts[1] - ts[0]) * props.limits.timestampPeriod / 1e6;
			{ /* (the GPU's busy time, the union of the command buffers' spans -- the next one's start written while the
			   * last one's work still drains is not counted twice; the frame report's GPU figure) */
				static uint64_t end_prev;
				extern double xrc_gpu_busy_ms_total;
				uint64_t st = ts[0] > end_prev ? ts[0] : end_prev;
				double busy = ts[1] > st ? (double)(ts[1] - st) * props.limits.timestampPeriod / 1e6 : 0;
				xrc_gpu_busy_ms_total += busy;
				if (ts[1] > end_prev) end_prev = ts[1];
				gpu_acc += busy; /* (the frame-time overlay's GPU figure) */
			}
			gpu_ms += ms;
			if (F->ends_frame) { gpu_last = gpu_acc; xrc_prof_gpu(prof_slot_frame[fi], gpu_acc); gpu_acc = 0; }
			h_gpu = ms;
			{ extern double xrc_gpu_ms_total; xrc_gpu_ms_total += ms; }
		}
		F->ts_written = 0;
	}
	if (hitch_ms && hitch[fi].valid) {
		Hitch *h = &hitch[fi];
		h_show = h->interval > hitch_ms || h_gpu > hitch_ms;
		if (h_show) {
			h_reported++;
			hprint("xrc: HITCH frame %llu (ends at %llu us): %.2f ms present to present (avg %.2f), GPU %.2f ms (avg %.2f) | main thread: %.2f ms CPU; %.2f in %u draws (images made %.2f, uploads %.2f), %.2f in vkQueueSubmit, %.2f in acquire+present, %.2f waiting for the GPU (frame fence), %.2f frame limiter, %.2f waiting for the GIL, %.2f in %u flushes (ring full / read-back), %.2f in %u memory allocations, %.2f the rest (the game's own work) | %u images made, %u pipelines requested, %u draws skipped (pipeline not ready), %.0f KB uploaded | in the game's waits %.2f ms (%u; longest %.2f in %s, handle %x, timeout %u)\n",
			        h->frame, h->t_end, h->interval, h_avg_int, h_gpu, h_avg_gpu, h->cpu, h->draw, h->ndraw, h->img, h->up, h->submit, h->present, h->fwait, h->limit, h->gil, h->flush, h->nflush, h->alloc, h->nalloc,
			        h->interval - h->draw - h->submit - h->present - h->fwait - h->limit - h->gil - h->flush - h->alloc, h->nimg, h->npipe, h->nskip, h->upkb,
			        h->mw, h->mw_n, h->mw_long, h->mw_what ? h->mw_what : "-", h->mw_h, h->mw_tmo);
			{ static double last_out; double t = now_ms(); if (t - last_out >= 1000.0) { last_out = t; hitch_out(); } }
		}
		if (h_gpu >= 0) h_avg_gpu = h_avg_gpu ? h_avg_gpu * 0.98 + h_gpu * 0.02 : h_gpu;
		h_avg_int = h_avg_int ? h_avg_int * 0.98 + h->interval * 0.02 : h->interval;
		h->valid = 0;
	}
	if (dt_rec[fi]) {
		static uint64_t ts[DT_MAX], fr[DT_MAX * DT_NST];
		u32 n = dt_n[fi], j;
		if (n && vkGetQueryPoolResults(vd, dtpool, (u32)fi * DT_MAX, n, sizeof ts, ts, sizeof ts[0], VK_QUERY_RESULT_64_BIT) == VK_SUCCESS
		    && (!dspool || vkGetQueryPoolResults(vd, dspool, (u32)fi * DT_MAX, n, sizeof fr, fr, sizeof fr[0] * DT_NST, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)) {
			double per = props.limits.timestampPeriod / 1e6;
			uint64_t prev = 0;
			dt_frames++;
			for (j = 0; j < n; j++) {
				DtDraw *d = &dt[fi][j];
				if (!d->ps) { prev = ts[j]; continue; }
				if (d->ps < 8192) {
					DtSum *q = &dt_sum[d->ps];
					q->ms += prev && ts[j] >= prev ? (double)(ts[j] - prev) * per : 0;
					if (dspool) {
						const uint64_t *st = fr + (size_t)j * DT_NST;
						if (dt_qf) { q->frags += (double)st[0]; q->verts += (double)st[0]; } else q->verts += (double)st[0], q->vsi += (double)st[1], q->cin += (double)st[2], q->cout += (double)st[3], q->frags += (double)st[4];
						if (st[2] && !dt_qf) { dt_all_draws++; if (!st[3]) { dt_off_draws++; dt_off_vsi += (double)st[1]; dt_off_cin += (double)st[2]; } }
					}
					q->draws++;
					q->blend = d->blend; q->at = d->at; q->w = d->w; q->h = d->h; q->nsmp = d->nsmp; q->words = d->words; q->vs = d->vs;
				}
				prev = ts[j];
			}
		}
		dt_rec[fi] = 0;
		if (dt_frames >= 20) { /* (the report: the costliest pixel shaders over the frames sampled since the last) */
			static u32 idx[8192];
			u32 m = 0, a, b2;
			double tot = 0;
			for (j = 1; j < 8192; j++) if (dt_sum[j].draws) { idx[m++] = j; tot += dt_sum[j].ms; }
			for (a = 1; a < m; a++) for (b2 = a; b2 > 0 && dt_sum[idx[b2]].ms > dt_sum[idx[b2 - 1]].ms; b2--) { u32 t = idx[b2]; idx[b2] = idx[b2 - 1]; idx[b2 - 1] = t; }
			{
				double tv = 0, tvs = 0, tci = 0, tco = 0, tfr = 0;
				for (a = 0; a < m; a++) { DtSum *q = &dt_sum[idx[a]]; tv += q->verts; tvs += q->vsi; tci += q->cin; tco += q->cout; tfr += q->frags; }
				hprint("xrc: vulkan: draw statistics per frame: %.0f k vertices in, %.0f k vertex shader runs, %.0f k primitives into clipping, %.0f k out (%.0f%% kept), %.2f Mpx shaded; "
				       "wholly off screen: %.1f of %.1f draws, %.0f k vertex runs, %.0f k primitives\n",
				       tv / dt_frames / 1e3, tvs / dt_frames / 1e3, tci / dt_frames / 1e3, tco / dt_frames / 1e3, tci > 0 ? 100.0 * tco / tci : 0, tfr / dt_frames / 1e6,
				       dt_off_draws / dt_frames, dt_all_draws / dt_frames, dt_off_vsi / dt_frames / 1e3, dt_off_cin / dt_frames / 1e3);
				dt_off_draws = dt_off_vsi = dt_off_cin = dt_all_draws = 0;
			}
			hprint("xrc: vulkan: draw times at frame %llu, %u frames sampled, %.2f ms GPU per frame in draws; per pixel shader (ms per frame, draws per frame, Mpx shaded per frame, ns per pixel, blend, alpha test, target, samplers, bytecode words, vs; k vertex runs, k prims in / out of clipping):\n", frame_no, dt_frames, tot / dt_frames);
			for (a = 0; a < m && a < 30; a++) {
				DtSum *q = &dt_sum[idx[a]];
				hprint("xrc:   ps %4u  %6.3f ms  %6.1f draws  %6.2f Mpx  %6.2f ns/px  blend %u at %u  %4ux%-4u  smp %u  words %4u  vs %u  vsr %6.1fk  prims %6.1fk/%6.1fk\n", idx[a], q->ms / dt_frames, (double)q->draws / dt_frames,
				       q->frags / dt_frames / 1e6, q->frags > 0 ? q->ms * 1e6 / q->frags : 0, q->blend, q->at, q->w, q->h, q->nsmp, q->words, q->vs,
				       q->vsi / dt_frames / 1e3, q->cin / dt_frames / 1e3, q->cout / dt_frames / 1e3);
			}
			memset(dt_sum, 0, sizeof dt_sum);
			dt_frames = 0;
		}
	}
	if (ppool && pp_rec[fi] && hitch_ms && !h_show) pp_rec[fi] = 0; /* (an ordinary frame: its renderings not shown) */
	if (ppool && pp_rec[fi]) {
		static uint64_t ts[2 * PP_MAX];
		u32 n = pp_n[fi], j;
		if (n && vkGetQueryPoolResults(vd, ppool, (u32)fi * 2u * PP_MAX, 2u * n, sizeof ts, ts, sizeof ts[0], VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
			if (rpp_on) { rpp_take(ts, n, fi); goto pp_done; }
			double sum = 0, per = props.limits.timestampPeriod / 1e6;
			hprint("xrc: vulkan: a frame's renderings (GPU ms, the gap before it, size, color attachments + depth, format, draws, clears, rt0; work outside renderings before it: blits, fills, image / buffer uploads, read-backs; draws with the alpha test, depth written by the shader, blending, depth test, depth write):\n");
			for (j = 0; j < n; j++) {
				PPass *q = &pp[fi][j];
				double ms = ts[2 * j + 1] >= ts[2 * j] ? (double)(ts[2 * j + 1] - ts[2 * j]) * per : 0;
				sum += ms;
				double gap = j && ts[2 * j] >= ts[2 * j - 1] ? (double)(ts[2 * j] - ts[2 * j - 1]) * per : 0;
				hprint("xrc:   %3u  %6.3f ms (gap %6.3f)  %4ux%-4u  %u%s  fmt %3u  %4u draws  %u clears  %08x   %u %u %u %u %u   at %u zout %u blend %u zt %u zw %u\n", j, ms, gap, q->w, q->h, q->ncol,
				        q->depth ? "+d" : "  ", q->fmt, q->draws, q->clears, q->rt0, q->blits, q->fills, q->ups, q->upb, q->reads, q->n_at, q->n_zout, q->n_blend, q->n_zt, q->n_zw);
			}
			hprint("xrc:   %.3f ms in %u renderings; first to last %.3f ms\n", sum, n, (double)(ts[2 * n - 1] - ts[0]) * per);
		}
	pp_done:
		pp_rec[fi] = 0;
	}
#endif
	for (k = 0; k < nd; k++) res_destroy(F->dead[k]);
	if (nd < F->ndead) memmove(F->dead, F->dead + nd, (F->ndead - nd) * sizeof F->dead[0]); /* (the rest: this frame's next turn) */
	F->ndead -= nd;
	for (k = 0; k < ndb; k++) { vkDestroyBuffer(vd, F->dead_buf[k], 0); mem_free(F->dead_buf_mem[k]); } /* (stage_alloc's) */
	if (ndb < F->ndeadb) { memmove(F->dead_buf, F->dead_buf + ndb, (F->ndeadb - ndb) * sizeof F->dead_buf[0]); memmove(F->dead_buf_mem, F->dead_buf_mem + ndb, (F->ndeadb - ndb) * sizeof F->dead_buf_mem[0]); }
	F->ndeadb -= ndb;
	F->ring_used = 0;
	ring_epoch++; /* (the ring's earlier allocations are gone: ucache) */
	cb = F->cb;
	VKC(vkResetCommandBuffer(cb, 0));
	bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	VKC(vkBeginCommandBuffer(cb, &bi));
	cb_rec = 1;
	rec_set(1);
	if (cvpool) vkCmdResetQueryPool(cb, cvpool, (u32)fi * CV_Q, CV_Q);
#ifndef XRC_NO_TOOLS
	if (tspool) {
		vkCmdResetQueryPool(cb, tspool, (u32)fi * 2u, 2);
		vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, tspool, (u32)fi * 2u);
	}
	if (dtpool && !cs_on && frame_no % dt_every == 0) {
		vkCmdResetQueryPool(cb, dtpool, (u32)fi * DT_MAX, DT_MAX);
		if (dspool) vkCmdResetQueryPool(cb, dspool, (u32)fi * DT_MAX, DT_MAX);
		dt_rec[fi] = 1; dt_n[fi] = 0;
	}
	if (ppool && (rpp_on ? frame_no % (unsigned)rpp_period == 0 : hitch_ms || frame_no % 600 == 300)) {
		if (rpp_stat) vkCmdResetQueryPool(cb, rpp_stat, (u32)fi * PP_MAX, PP_MAX);
		vkCmdResetQueryPool(cb, ppool, (u32)fi * 2u * PP_MAX, 2u * PP_MAX);
		pp_rec[fi] = 1; pp_n[fi] = 0; pp_open = 0;
	}
#endif
	in_render = 0; r_pending = 0;
}
static void submit_frame(int wait_acquired, VkSemaphore signal) {
	VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
	VkPipelineStageFlags ws = swap_wait_stage(); /* (the acquire: see swap_barrier) */
	rec_set(0);
	end_render();
#ifndef XRC_NO_TOOLS
	if (tspool) { vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, tspool, (u32)fi * 2u + 1u); F->ts_written = 1; }
	F->ends_frame = submit_presents;
	submit_presents = 0;
#endif
	cb_rec = 0;
	VKC(vkEndCommandBuffer(cb));
	si.commandBufferCount = 1; si.pCommandBuffers = &cb;
	if (wait_acquired) { si.waitSemaphoreCount = 1; si.pWaitSemaphores = &F->acquired; si.pWaitDstStageMask = &ws; }
	if (signal) { si.signalSemaphoreCount = 1; si.pSignalSemaphores = &signal; }
	if (sp_handoff) { /* (the present's submit: the submit thread's job, started by the present -- sp_go) */
		sp_wait();
		sp_.cb = cb; sp_.wait = F->acquired; sp_.signal = signal; sp_.fence = F->fence;
		F->submitted = 1;
		F->serial = cs_serial;
		return;
	}
	{
#ifndef XRC_NO_TOOLS
		double ts = now_ms();
#endif
		sp_wait();
		VKC(vkQueueSubmit(queue, 1, &si, F->fence));
		HC(submit, now_ms() - ts);
	}
	F->submitted = 1;
	F->serial = cs_serial;
}
/* everything recorded so far: submitted and waited for; recording goes on in the same frame (its ring from 0) */
static void flush_wait(void) {
	int k;
#ifndef XRC_NO_TOOLS
	double tf = now_ms();
#endif
	submit_frame(0, VK_NULL_HANDLE);
	for (k = 0; k < NFRAMES; k++) if (k != fi && frames[k].submitted) { /* (the other frames too: what dies may be theirs) */
		double tw = now_ms();
		cs_wait(frames[k].serial);
		int tsp = xrc_ts_push(XS_GPU);
		xrc_gil_release();
		VKC(vkWaitForFences(vd, 1, &frames[k].fence, 1, ~0ull));
		xrc_gil_acquire();
		xrc_ts_pop(tsp);
		blk_ms += now_ms() - tw;
	}
	bf_flush = 1;
	begin_frame(); /* (the next draw begins a rendering again) */
	bf_flush = 0;
	HC(flush, now_ms() - tf); HC(nflush, 1);
}

static int swap_made, swap_fail; /* (one was made before; the last try failed) */
static void make_swapchain(void) {
	VkSurfaceCapabilitiesKHR caps;
	static VkSurfaceFormatKHR sf[256]; /* (HDR displays offer dozens: one past the table was as if not there) */
	VkPresentModeKHR pm[16];
	u32 n = 256, k, npm = 16;
	VkSwapchainCreateInfoKHR ci = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
	VkSwapchainKHR old = swapchain;
	int w, h;
	VkResult r;
	if ((r = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surface, &caps)) == VK_ERROR_SURFACE_LOST_KHR) { swap_ok = 0; __atomic_store_n(&surf_lost, 1, __ATOMIC_RELEASE); return; } /* (be_present: made anew) */
	if (r < 0) die("vkGetPhysicalDeviceSurfaceCapabilitiesKHR", r);
	VKC(vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &n, sf));
	if (!n) { swap_ok = 0; return; } /* (none now -- a display going away: asked again at the next Present) */
	swap_fmt = sf[0].format; swap_cs = sf[0].colorSpace;
	for (k = 0; k < n; k++) if ((sf[k].format == VK_FORMAT_B8G8R8A8_UNORM || sf[k].format == VK_FORMAT_R8G8B8A8_UNORM) && sf[k].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) { swap_fmt = sf[k].format; swap_cs = sf[k].colorSpace; break; }
	hdr_mode = hdr_pick(sf, n, &swap_fmt, &swap_cs); /* (XRC_HDR: HDR10 or scRGB where offered -- vk_hdr.h) */
	plat_size(&w, &h);
	swap_plat_w = w; swap_plat_h = h; /* (compared with the window's at each Present: a resize. Not swap_ext, which a
	                                   * driver may report in other units than the window's) */
	swap_ext = caps.currentExtent;
	if (swap_ext.width == 0xffffffffu) { /* (Wayland: the size is ours to say, within what the surface takes) */
		swap_ext.width = (u32)(w > 0 ? w : 0); swap_ext.height = (u32)(h > 0 ? h : 0);
		if (swap_ext.width && swap_ext.height && caps.maxImageExtent.width && caps.maxImageExtent.height) {
			if (swap_ext.width > caps.maxImageExtent.width) swap_ext.width = caps.maxImageExtent.width;
			if (swap_ext.height > caps.maxImageExtent.height) swap_ext.height = caps.maxImageExtent.height;
			if (swap_ext.width < caps.minImageExtent.width) swap_ext.width = caps.minImageExtent.width;
			if (swap_ext.height < caps.minImageExtent.height) swap_ext.height = caps.minImageExtent.height;
		}
	}
	if (!swap_ext.width || !swap_ext.height) { swap_ok = 0; return; } /* (minimised: no swap chain until it has a size) */
	{ extern unsigned xrc_swap_gen; xrc_swap_gen++; } /* (the frame limiter: ovr_game.c) */
	swap_ok = 1;
	ci.surface = surface;
	ci.minImageCount = caps.minImageCount < 3 ? (caps.maxImageCount && caps.maxImageCount < 3 ? caps.maxImageCount : 3) : caps.minImageCount;
	/* (not two without present wait, though that keeps at most one finished frame waiting for the display: at 1080p,
	 * 10-12 ms of GPU and 12 ms of main thread per frame, a missed refresh made the next frame wait a whole one too --
	 * stretches at 30 fps) */
	if (xrc_tool_env("XRC_VK_SWAP_IMAGES")) { /* (a test: the swap chain's length) */
		u32 n = (u32)atoi(xrc_tool_env("XRC_VK_SWAP_IMAGES"));
		if (n >= caps.minImageCount && (!caps.maxImageCount || n <= caps.maxImageCount)) ci.minImageCount = n;
	}
	ci.imageFormat = swap_fmt;
	ci.imageColorSpace = swap_cs;
	ci.imageExtent = swap_ext;
	ci.imageArrayLayers = 1;
	ci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
#ifdef XRC_LSFG_HERE
	swap_fg = 0;
	if (fg_wanted() && !cs_on && !hdr_mode) { /* (the generated frames: read by their copy, two images out at once) */
		u32 want = ci.minImageCount > caps.minImageCount + 1 ? ci.minImageCount : caps.minImageCount + 1;
		if (want < 4) want = 4;
		if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) || (caps.maxImageCount && caps.maxImageCount < want) || want > 8) xrc_log("xrc: LSFG: the display's swap chain has no room for it (%u images at most, usage %#x): no frame generation\n", caps.maxImageCount, (unsigned)caps.supportedUsageFlags);
		else { swap_fg = 1; ci.minImageCount = want; ci.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT; }
	}
#endif
	ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
	/* (no transform: the image as drawn, the compositor turning it if the display is turned -- a phone held landscape
	 * reports ROTATE_90 here, and passing that on said "already turned": shown sideways, with the extent read the other
	 * way round) */
	ci.preTransform = caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : caps.currentTransform;
	/* (opaque; a surface that does not offer it -- older Androids have INHERIT alone --: the first it has) */
	ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
	if (caps.supportedCompositeAlpha && !(caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR))
		ci.compositeAlpha = caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR ? VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR :
		                    (VkCompositeAlphaFlagBitsKHR)(caps.supportedCompositeAlpha & (~caps.supportedCompositeAlpha + 1u));
	/* FIFO (vsync: no frame is drawn that the display does not show) whenever the driver has it -- Vulkan requires it,
	 * so this is every driver -- else IMMEDIATE. Not MAILBOX: it does not work on every system (and draws frames that
	 * are never shown). */
	VKC(vkGetPhysicalDeviceSurfacePresentModesKHR(phys, surface, &npm, pm));
	{
		int fifo = 0, immediate = 0;
		for (k = 0; k < npm; k++) {
			if (pm[k] == VK_PRESENT_MODE_FIFO_KHR) fifo = 1;
			if (pm[k] == VK_PRESENT_MODE_IMMEDIATE_KHR) immediate = 1;
		}
		ci.presentMode = fifo || !immediate ? VK_PRESENT_MODE_FIFO_KHR : VK_PRESENT_MODE_IMMEDIATE_KHR;
		if (immediate && xrc_tool_env("XRC_UNLOCKED")) ci.presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR; /* (a benchmark: ovr_game.c) */
		/* VSync off (XRC_VSYNC=0): IMMEDIATE; without it MAILBOX, which does not hold the game either (Wayland, many
		 * phones); with neither (iPhones) FIFO stays, and the menu says so */
		vsync_off = vsync_env_off();
		if (vsync_off) {
			int mailbox = 0;
			for (k = 0; k < npm; k++) if (pm[k] == VK_PRESENT_MODE_MAILBOX_KHR) mailbox = 1;
			if (immediate) ci.presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
			else if (mailbox) ci.presentMode = VK_PRESENT_MODE_MAILBOX_KHR;
		}
		{ /* XRC_VK_PRESENT=fifo|mailbox|immediate: that one, if the driver has it */
			const char *want = xrc_getenv("XRC_VK_PRESENT");
			VkPresentModeKHR wm = !want ? ci.presentMode : !strcmp(want, "mailbox") ? VK_PRESENT_MODE_MAILBOX_KHR : !strcmp(want, "immediate") ? VK_PRESENT_MODE_IMMEDIATE_KHR : VK_PRESENT_MODE_FIFO_KHR;
			for (k = 0; k < npm; k++) if (pm[k] == wm) ci.presentMode = wm;
		}
		swap_fifo = ci.presentMode == VK_PRESENT_MODE_FIFO_KHR;
		__atomic_store_n(&xrc_vsync_free, (vsync_off && !swap_fifo) || swap_fg, __ATOMIC_RELEASE); /* (generated frames: two presents to a frame of the game's, which the limiter paces) */
		__atomic_store_n(&xrc_vsync_forced, vsync_off && swap_fifo, __ATOMIC_RELEASE);
		{
			static int was;
			if (vsync_off != was) xrc_log("xrc: vulkan: VSync %s\n", !vsync_off ? "on" : swap_fifo ? "off asked for, but the display offers nothing else: on" : ci.presentMode == VK_PRESENT_MODE_IMMEDIATE_KHR ? "off (IMMEDIATE)" : "off (MAILBOX)");
			was = vsync_off;
		}
		{
			static const char *nm[] = {"IMMEDIATE", "MAILBOX", "FIFO", "FIFO_RELAXED"};
			char have[64] = "";
			for (k = 0; k < npm; k++) if ((u32)pm[k] < 4) { strcat(have, " "); strcat(have, nm[pm[k]]); }
			LOG("xrc: vulkan: present mode %s (the driver has:%s)\n", (u32)ci.presentMode < 4 ? nm[ci.presentMode] : "?", have);
		}
	}
	{ /* (what the surface offered, once) */
		static int said;
		if (!said++) {
			char fl[256] = "";
			for (k = 0; k < n && strlen(fl) < 200; k++) sprintf(fl + strlen(fl), " %d/%d", (int)sf[k].format, (int)sf[k].colorSpace);
			fprintf(stderr, "xrc: vulkan: swap chain %ux%u format %d (offered:%s), transform %#x (supported %#x), window %dx%d, images %u..%u\n",
			        swap_ext.width, swap_ext.height, (int)swap_fmt, fl, (unsigned)caps.currentTransform, (unsigned)caps.supportedTransforms, w, h,
			        caps.minImageCount, caps.maxImageCount);
		}
	}
	ci.clipped = 1;
	ci.oldSwapchain = old;
	if ((r = vkCreateSwapchainKHR(vd, &ci, 0, &swapchain)) == VK_ERROR_SURFACE_LOST_KHR || r == VK_ERROR_NATIVE_WINDOW_IN_USE_KHR) {
		/* (the window going away: no swap chain -- the old one is retired all the same; the frames not presented) */
		swapchain = VK_NULL_HANDLE;
		if (old) vkDestroySwapchainKHR(vd, old, 0);
		swap_ok = 0;
		if (r == VK_ERROR_SURFACE_LOST_KHR) __atomic_store_n(&surf_lost, 1, __ATOMIC_RELEASE);
		fprintf(stderr, "xrc: vulkan: no swap chain on the window (%d)\n", (int)r);
		return;
	}
	if (r < 0 && r != VK_ERROR_DEVICE_LOST && swap_made) {
		/* (2026-12-24: a driver may refuse one for a moment -- the display changing its mode, waking up, full screen on or
		 * off --; the game ended there. Now the frames go unpresented and it is asked again at each Present; the end after 20 s) */
		static double since;
		double t = now_ms();
		swapchain = VK_NULL_HANDLE;
		if (old) vkDestroySwapchainKHR(vd, old, 0);
		swap_ok = 0;
		if (!swap_fail) { since = t; xrc_log("xrc: vulkan: vkCreateSwapchainKHR: %d: tried again until it works\n", (int)r); }
		swap_fail = 1;
		if (t - since > 20000.0) die("vkCreateSwapchainKHR", r);
		{ struct timespec ts = {0, 10000000}; nanosleep(&ts, 0); } /* (nothing is shown: no use in a tight loop) */
		return;
	}
	if (r < 0) die("vkCreateSwapchainKHR", r);
	if (swap_fail) { swap_fail = 0; xrc_log("xrc: vulkan: a swap chain again\n"); }
	swap_made = 1;
	pw_first = pw_last + 1; /* (ids presented before are the old swap chain's) */
	if (old) vkDestroySwapchainKHR(vd, old, 0);
	nswap = 0;
	VKC(vkGetSwapchainImagesKHR(vd, swapchain, &nswap, 0));
	if (nswap > NSWAP) { xrc_log("xrc: vulkan: a swap chain of %u images\n", nswap); die("a swap chain of too many images", VK_ERROR_INITIALIZATION_FAILED); } /* (an image past the tables would be written outside them) */
	VKC(vkGetSwapchainImagesKHR(vd, swapchain, &nswap, swap_img));
	for (k = 0; k < nswap; k++) if (!swap_done[k]) {
		VkSemaphoreCreateInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
		VKC(vkCreateSemaphore(vd, &si, 0, &swap_done[k]));
	}
#ifdef XRC_LSFG_HERE
	if (swap_fg) fg_want();
#endif
	{ static unsigned said_n; if (said_n++ < 4) xrc_log("xrc: vulkan: swap chain %ux%u, %u images, format %d, %s\n", swap_ext.width, swap_ext.height, nswap, (int)swap_fmt, swap_fifo ? "FIFO" : "not FIFO"); }
}

/* the swap chain and the surface destroyed (nothing of Vulkan's on the window any more): the render and submit threads
 * idle, the GPU done with the swap chain's images */
static void surface_drop(void) {
	vkDeviceWaitIdle(vd); /* (vk_cs.h's: the render thread drained, the submit thread waited for) */
	if (swapchain) vkDestroySwapchainKHR(vd, swapchain, 0);
	swapchain = VK_NULL_HANDLE;
	__atomic_store_n(&swap_ok, 0, __ATOMIC_RELEASE);
	if (surface) vkDestroySurfaceKHR(inst, surface, 0);
	surface = VK_NULL_HANDLE;
#ifdef __ANDROID__
	pthread_mutex_lock(&wl_m); /* (the window forgotten too: see xrc_vk_window_lost) */
	window = 0;
	wl_have = 0;
	pthread_cond_broadcast(&wl_c);
	pthread_mutex_unlock(&wl_m);
#endif
}
/* a surface on the window (plat_surface) and its swap chain: 0 when there is none */
static int surface_make(void) {
	VkBool32 pr = 0;
	if (!plat_surface(inst, &surface)) { surface = VK_NULL_HANDLE; return 0; }
	if (vkGetPhysicalDeviceSurfaceSupportKHR(phys, qfam, surface, &pr) < 0 || !pr) {
		fprintf(stderr, "xrc: vulkan: the queue cannot present to the new surface: drawing without one\n");
		surface_drop(); /* (Android: the window let go too) */
		return 0;
	}
	make_swapchain();
	return 1;
}
#ifdef __ANDROID__
/* The window's lifecycle (xrc_android.c, the activity's thread): APP_CMD_TERM_WINDOW -- nothing may use the window once
 * that returns -- calls xrc_vk_window_lost, which asks the game's thread (the one Vulkan is used on: its device's, which
 * presents) to take the swap chain and surface off it, and waits. The activity's thread itself never calls Vulkan nor
 * takes the GIL (the game's thread may be waiting in Vulkan, or for the render thread, without it; or hold it while it
 * waits for the GPU). The game's thread does it at its next Present (wl_check; its acquire, if it is in one, gives up:
 * swap_acquire): the render and submit threads drained, the GPU idle, swap chain and surface destroyed, the window
 * forgotten -- then wl_have is 0 and the activity's thread goes on. Until a new window the frames are drawn and submitted
 * (their fences signal) but not presented: no surface, be_present's no-swap-chain path. APP_CMD_INIT_WINDOW calls
 * xrc_vk_window_new: the next Present makes a surface and swap chain on xrc_android_window. wl_m: wl_have (a surface on
 * the window), wl_new; the surface is made under it, so a window going meanwhile waits for the surface to be taken off. */
int xrc_vk_window_lost(int timeout_ms) {
	struct timespec ts;
	int ok;
	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_sec += timeout_ms / 1000; ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
	if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
	pthread_mutex_lock(&wl_m);
	wl_new = 0;
	if (wl_have) __atomic_store_n(&wl_lost, 1, __ATOMIC_RELEASE);
	while (wl_have) if (pthread_cond_timedwait(&wl_c, &wl_m, &ts) != 0 && wl_have) break; /* (a timeout: given up) */
	ok = !wl_have;
	if (ok) __atomic_store_n(&wl_lost, 0, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&wl_m);
	return ok;
}
void xrc_vk_window_new(void) {
	pthread_mutex_lock(&wl_m);
	wl_new = 1;
	pthread_mutex_unlock(&wl_m);
}
/* (xrc_android.c's frame rate watch) the swap chain made again at the next Present */
void xrc_vk_swap_again(void) { __atomic_store_n(&swap_ok, 0, __ATOMIC_RELEASE); }
/* (the game's thread, at a Present) */
static void wl_check(void) {
	if (!inst || !vd) return;
	if (__atomic_load_n(&wl_lost, __ATOMIC_ACQUIRE)) {
		surface_drop(); /* (wl_have 0: the activity's thread goes on) */
		__atomic_store_n(&wl_lost, 0, __ATOMIC_RELEASE);
		fprintf(stderr, "xrc: vulkan: the window is gone: frames not presented until there is one again\n");
	}
	if (__atomic_load_n(&wl_new, __ATOMIC_ACQUIRE) && !surface && have_swapchain_ext) {
		if (surface_make()) fprintf(stderr, "xrc: vulkan: a swap chain on the new window\n");
	}
}
#endif

/* XRC_SHOT: the back buffer as a PNG */
void xrc_png_write(const char *path, const unsigned char *bgrx, int pitch, unsigned w, unsigned h);
#ifndef XRC_NO_TOOLS
static void dbg_png(Res *bb, const char *path);
#endif
static void maybe_shot(Res *bb) {
#ifndef XRC_NO_TOOLS
	if (maybe_shot_now && bb && xrc_tool_env("XRC_REPLAY_SHOT")) { maybe_shot_now = 0; dbg_png(bb, xrc_tool_env("XRC_REPLAY_SHOT")); }
#endif
	static double next = -2, t0;
	static const char *p;
	struct timespec ts;
	double now;
	char path[64];
	unsigned char *buf;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	now = (double)ts.tv_sec + ts.tv_nsec * 1e-9;
	static int byf; /* (XRC_SHOT=fN,fM: at those Presents instead of seconds) */
	{ extern int xrc_bench_on(void); extern unsigned long long xrc_qpc(void); if (xrc_bench_on()) now = (double)xrc_qpc() * 1e-7; } /* (XRC_BENCH: on its stepped clock) */
	if (next == -2) { p = xrc_tool_env("XRC_SHOT"); byf = p && *p == 'f'; next = p ? atof(p + byf) : -1; t0 = now; }
	{ /* XRC_SHOT_FRAMES=secs,count[,x,y,w,h] (tools): from the first frame at or after secs (the XRC_SHOT clock: with
	   * XRC_BENCH its stepped one -- each frame one logic step however long the PNG takes), count frames in a row as
	   * frames/f_<frame>.png, cropped to x,y,w,h -- animation checked frame by frame */
		static int fn = -2, fx, fy, fw, fh;
		static double fs;
		if (fn == -2) {
			const char *e = xrc_tool_env("XRC_SHOT_FRAMES");
			fn = -1;
			if (e && sscanf(e, "%lf,%d,%d,%d,%d,%d", &fs, &fn, &fx, &fy, &fw, &fh) < 2) fn = -1;
			if (fn > 0) {
#ifdef _WIN32
				_mkdir("frames");
#else
				mkdir("frames", 0755);
#endif
			}
		}
		if (fn > 0 && now - t0 >= fs && bb && (bb->bpp_block == 4 || bb->fmt == VK_FORMAT_R16G16B16A16_SFLOAT)) {
			size_t sz = (size_t)bb->w * bb->h * bb->bpp_block;
			unsigned char *fb = (unsigned char *)malloc(sz);
			if (fb && read_back(bb, 0, 0, fb, (u32)sz, 1)) {
				u32 x0 = (u32)fx < bb->w ? (u32)fx : 0, y0 = (u32)fy < bb->h ? (u32)fy : 0, w = fw > 0 ? (u32)fw : bb->w, h = fh > 0 ? (u32)fh : bb->h, yy, xx;
				unsigned char *o;
				if (x0 + w > bb->w) w = bb->w - x0;
				if (y0 + h > bb->h) h = bb->h - y0;
				o = (unsigned char *)malloc((size_t)w * h * 4);
				if (o) {
					char fpath[64];
					for (yy = 0; yy < h; yy++) for (xx = 0; xx < w; xx++) {
						const unsigned char *q = fb + ((size_t)(y0 + yy) * bb->w + x0 + xx) * bb->bpp_block;
						unsigned char *d = o + ((size_t)yy * w + xx) * 4;
						if (bb->fmt == VK_FORMAT_R16G16B16A16_SFLOAT) {
							int k;
							for (k = 0; k < 3; k++) {
								unsigned short hv = (unsigned short)(q[2 * k] | q[2 * k + 1] << 8);
								int e2 = (hv >> 10) & 31; float f = e2 ? ldexpf((float)((hv & 1023) | 1024), e2 - 25) : ldexpf((float)(hv & 1023), -24);
								if (hv & 0x8000) f = 0;
								d[2 - k] = (unsigned char)(f >= 1 ? 255 : f * 255 + 0.5f);
							}
							d[3] = 255;
						} else if (bb->fmt == VK_FORMAT_R8G8B8A8_UNORM) { d[0] = q[2]; d[1] = q[1]; d[2] = q[0]; d[3] = q[3]; }
						else memcpy(d, q, 4);
					}
					snprintf(fpath, sizeof fpath, "frames/f_%06llu.png", frame_no);
					xrc_png_write(fpath, o, (int)w * 4, w, h); { extern unsigned long long xrc_qpc(void); fprintf(stderr, "shf: %llu %llu\n", frame_no, xrc_qpc() / 10000ull); }
					free(o);
				}
			}
			free(fb);
			if (--fn == 0) fprintf(stderr, "xrc: vulkan: XRC_SHOT_FRAMES done (frame %llu)\n", frame_no);
		}
	}
	if (next < 0 || (byf ? (double)frame_no < next : now - t0 < next) || !bb || bb->bpp_block != 4) return;
	snprintf(path, sizeof path, byf ? "shot_f%g.png" : "shot_%g.png", next);
	buf = (unsigned char *)malloc((size_t)bb->w * bb->h * 4);
	if (buf && read_back(bb, 0, 0, buf, bb->w * bb->h * 4, 1)) {
		if (bb->fmt == VK_FORMAT_R8G8B8A8_UNORM) { size_t i; for (i = 0; i < (size_t)bb->w * bb->h; i++) { unsigned char t = buf[4 * i]; buf[4 * i] = buf[4 * i + 2]; buf[4 * i + 2] = t; } }
		xrc_png_write(path, buf, (int)bb->w * 4, bb->w, bb->h);
		fprintf(stderr, "xrc: vulkan: %s (%ux%u, frame %llu)\n", path, bb->w, bb->h, frame_no);
	}
	free(buf);
	p = strchr(p, ',');
	if (p && byf && p[1] == 'f') p++;
	next = p ? atof(++p) : -1;
}

#ifndef XRC_NO_TOOLS
/* ============================================================================================ the debug keys
 * (tools builds, XRC_VK_DEBUG_KEYS=1) -- for a picture gone wrong, examined while it is on the screen:
 *   F1-F8  one of the renderer's shortcuts off / on again, from the next frame: F1 the shadow maps' draws skipped
 *          (Shadows Off), F2 the color loads skipped, F3 the deferred clears, F4 the held-back copies (and sampling
 *          their source), F5 the merged passes, F6 the depth writes dropped, F7 the depth stores skipped, F8 the
 *          half-resolution effects. Each press: the screen as debug_NN_a_before.png, and 30 frames later
 *          debug_NN_b_after_off-<the ones off>.png
 *   F10    all of them off / all on again (the same pictures)
 *   F9     the next frame captured: each rendering's color targets as it ends, capture_NN/pPPP_cK_<image>.png
 *          (floats clamped to 0..1; one channel grey, from its smallest value to its largest; NaN magenta, infinity
 *          cyan) with their statistics, and the frame's renderings (targets, load / store, clears), draws (shaders,
 *          textures sampled), copies and skipped draws in the log ("xrc: cap:"); capture_NN/zz_shown.png what is shown
 * The pictures go to the working directory (the game's folder). Always in tools builds: tex_check -- a draw sampling
 * a render target nothing has drawn, cleared or copied into, a depth buffer not stored, or a merged pass's target is
 * said once per image. */
#ifdef _WIN32
#include <direct.h>
#define cap_mkdir(p) _mkdir(p)
#else
#include <sys/stat.h>
#define cap_mkdir(p) mkdir((p), 0755)
#endif
#define CAP_MAX 320
typedef struct { VkBuffer b; VkDeviceMemory m; VkImage img; u32 w, h, pass, k, size, bpp, d3dfmt; VkFormat fmt; int narrow, stale; } Cap;
static Cap caps[CAP_MAX];
static u32 ncaps, cap_pass, cap_draws, cap_no, cap_lines, cap_full;
static unsigned long long cap_bytes;
static int cap_req, dbg_before;
static unsigned dbg_next, dbg_seq;
static long long dbg_after = -1;
static char cap_dir[32];
static const char *const dbg_name[DBG_N] = {"shadow maps' draws skipped (Shadows Off)", "color loads skipped", "deferred clears",
                                            "held-back copies", "merged passes", "depth writes dropped", "depth stores skipped",
                                            "half-resolution effects"};
static const char *const dbg_tag[DBG_N] = {"shadows", "loadskip", "clears", "copies", "merge", "zout", "zstore", "halffx"};
static int dbg_keys_on(void) {
	static int on = -1;
	if (on < 0) on = xrc_tool_env("XRC_VK_DEBUG_KEYS") && atoi(xrc_tool_env("XRC_VK_DEBUG_KEYS"));
	return on;
}
/* a key (SDL scancode): 1 if it is a debug key (not the game's) */
static int dbg_key(int sc, int down, int repeat) {
	int n;
	if (sc < 58 || sc > 67 || !dbg_keys_on()) return 0; /* (F1: SDL_SCANCODE_F1 58 ... F10: 67) */
	if (!down || repeat) return 1;
	n = sc - 57;
	if (n == 9) { cap_req = 1; fprintf(stderr, "xrc: debug: F9: the next frame captured\n"); return 1; }
	dbg_next = n == 10 ? (dbg_next ? 0u : (1u << DBG_N) - 1u) : dbg_next ^ (1u << (n - 1));
	dbg_before = 1;
	return 1;
}
static void dbg_list(unsigned m, char *s, size_t n) {
	u32 b;
	size_t k = 0;
	s[0] = 0;
	for (b = 0; b < DBG_N; b++)
		if ((m >> b) & 1u) k += (size_t)snprintf(s + k, k < n ? n - k : 0, "%s%s", k ? "+" : "", dbg_tag[b]);
	if (!k) snprintf(s, n, "none");
}
/* (bit tests, not isnan / isinf: the runtime is built with finite math assumed -- those would be folded away) */
static float cap_bits(u32 b) { float f; memcpy(&f, &b, 4); return f; }
static int cap_kind(float x) { u32 b; memcpy(&b, &x, 4); return (b & 0x7f800000u) != 0x7f800000u ? 0 : (b & 0x7fffffu) ? 1 : 2; } /* 0 finite, 1 NaN, 2 infinite */
static float cap_h2f(unsigned h) {
	unsigned e = (h >> 10) & 31u, m = h & 1023u;
	float v;
	if (e == 31) return cap_bits((h & 0x8000u) << 16 | 0x7f800000u | (m ? 0x400000u : 0));
	v = e == 0 ? ldexpf((float)m, -24) : ldexpf((float)(m | 1024u), (int)e - 25);
	return (h & 0x8000u) ? -v : v;
}
/* one pixel of format f: its channels (RGBA order) into v, their number; 0: a format not read here */
static int cap_px(VkFormat f, const unsigned char *p, float *v) {
	uint16_t s[4];
	u32 x, k;
	switch (f) {
	case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB: v[0] = p[2] / 255.f; v[1] = p[1] / 255.f; v[2] = p[0] / 255.f; v[3] = p[3] / 255.f; return 4;
	case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: for (k = 0; k < 4; k++) v[k] = p[k] / 255.f; return 4;
	case VK_FORMAT_R8G8_UNORM: v[0] = p[0] / 255.f; v[1] = p[1] / 255.f; return 2;
	case VK_FORMAT_R8_UNORM: v[0] = p[0] / 255.f; return 1;
	case VK_FORMAT_R16G16B16A16_SFLOAT: memcpy(s, p, 8); for (k = 0; k < 4; k++) v[k] = cap_h2f(s[k]); return 4;
	case VK_FORMAT_R16G16_SFLOAT: memcpy(s, p, 4); v[0] = cap_h2f(s[0]); v[1] = cap_h2f(s[1]); return 2;
	case VK_FORMAT_R16_SFLOAT: memcpy(s, p, 2); v[0] = cap_h2f(s[0]); return 1;
	case VK_FORMAT_R16G16B16A16_UNORM: memcpy(s, p, 8); for (k = 0; k < 4; k++) v[k] = s[k] / 65535.f; return 4;
	case VK_FORMAT_R16G16_UNORM: memcpy(s, p, 4); v[0] = s[0] / 65535.f; v[1] = s[1] / 65535.f; return 2;
	case VK_FORMAT_R16_UNORM: memcpy(s, p, 2); v[0] = s[0] / 65535.f; return 1;
	case VK_FORMAT_R32G32B32A32_SFLOAT: memcpy(v, p, 16); return 4;
	case VK_FORMAT_R32G32_SFLOAT: memcpy(v, p, 8); return 2;
	case VK_FORMAT_R32_SFLOAT: memcpy(v, p, 4); return 1;
	case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
		memcpy(&x, p, 4); v[0] = (x & 1023u) / 1023.f; v[1] = ((x >> 10) & 1023u) / 1023.f; v[2] = ((x >> 20) & 1023u) / 1023.f; v[3] = (x >> 30) / 3.f; return 4;
	case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
		memcpy(&x, p, 4); v[2] = (x & 1023u) / 1023.f; v[1] = ((x >> 10) & 1023u) / 1023.f; v[0] = ((x >> 20) & 1023u) / 1023.f; v[3] = (x >> 30) / 3.f; return 4;
	case VK_FORMAT_R5G6B5_UNORM_PACK16: x = (u32)p[0] | (u32)p[1] << 8; v[0] = (x >> 11) / 31.f; v[1] = ((x >> 5) & 63u) / 63.f; v[2] = (x & 31u) / 31.f; return 3;
	case VK_FORMAT_B5G6R5_UNORM_PACK16: x = (u32)p[0] | (u32)p[1] << 8; v[2] = (x >> 11) / 31.f; v[1] = ((x >> 5) & 63u) / 63.f; v[0] = (x & 31u) / 31.f; return 3;
	default: return 0;
	}
}
static unsigned char cap_u8(float x) { return x <= 0.f ? 0 : x >= 1.f ? 255 : (unsigned char)(x * 255.f + .5f); }
/* w x h pixels of format f (bpp bytes each) to path as a PNG, their statistics into st; 0: a format not read here */
static int cap_png(const char *path, VkFormat f, const unsigned char *p, u32 w, u32 h, u32 bpp, char *st, size_t nst) {
	size_t n = (size_t)w * h, i, m = 0;
	float v[4], lo[4], hi[4];
	double sum[4] = {0, 0, 0, 0};
	unsigned long long nan = 0, inf = 0, over = 0, fin[4] = {0, 0, 0, 0};
	int nc, c;
	unsigned char *o;
	if (!n || !(nc = cap_px(f, p, v))) { snprintf(st, nst, "format %d not read here", (int)f); return 0; }
	for (c = 0; c < 4; c++) { lo[c] = 3.4e38f; hi[c] = -3.4e38f; }
	for (i = 0; i < n; i++) {
		cap_px(f, p + i * bpp, v);
		for (c = 0; c < nc; c++) {
			if (cap_kind(v[c]) == 1) { nan++; continue; }
			if (cap_kind(v[c]) == 2) { inf++; continue; }
			if (v[c] > 1.f && c < 3) over++;
			if (v[c] < lo[c]) lo[c] = v[c];
			if (v[c] > hi[c]) hi[c] = v[c];
			sum[c] += v[c];
			fin[c]++;
		}
	}
	m += (size_t)snprintf(st + m, nst - m, "%ux%u", w, h);
	for (c = 0; c < nc && m < nst; c++)
		m += (size_t)snprintf(st + m, nst - m, " %c[%g..%g mean %g]", "rgba"[c], fin[c] ? lo[c] : 0.f, fin[c] ? hi[c] : 0.f, fin[c] ? sum[c] / (double)fin[c] : 0.0);
	if (m < nst) snprintf(st + m, nst - m, "; NaN %llu, infinite %llu, over 1 %llu (of %llu values)", nan, inf, over, (unsigned long long)n * (unsigned)nc);
	if (!(o = (unsigned char *)malloc(n * 4))) return 0;
	for (i = 0; i < n; i++) {
		unsigned char *q = o + 4 * i;
		int bad = 0;
		cap_px(f, p + i * bpp, v);
		for (c = 0; c < nc; c++) { int kd = cap_kind(v[c]); if (kd == 1) bad = 1; else if (kd == 2 && !bad) bad = 2; }
		if (bad == 1) { q[0] = 255; q[1] = 0; q[2] = 255; }        /* (NaN: magenta) */
		else if (bad == 2) { q[0] = 255; q[1] = 255; q[2] = 0; }   /* (infinite: cyan) */
		else if (nc == 1) q[0] = q[1] = q[2] = cap_u8(hi[0] > lo[0] ? (v[0] - lo[0]) / (hi[0] - lo[0]) : v[0]);
		else { q[2] = cap_u8(v[0]); q[1] = cap_u8(v[1]); q[0] = nc > 2 ? cap_u8(v[2]) : 0; }
		q[3] = 255;
	}
	xrc_png_write(path, o, (int)w * 4, w, h);
	free(o);
	return 1;
}
/* image r (face 0, level 0) as a PNG, now */
static void dbg_png(Res *r, const char *path) {
	char st[512];
	unsigned char *buf;
	u32 size;
	float v[4];
	unsigned char z[16] = {0};
	if (!r || r->depth || is_dxt(r->d3dfmt) || !cap_px(r->fmt, z, v)) return;
	size = r->w * r->h * (r->unpack == 3 ? 4 : r->bpp_block); /* (as the image stores it) */
	buf = (unsigned char *)malloc(size);
	if (buf && read_back(r, 0, 0, buf, size, 1) && cap_png(path, r->fmt, buf, r->w, r->h, r->unpack == 3 ? 4 : r->bpp_block, st, sizeof st))
		fprintf(stderr, "xrc: debug: %s: %s\n", path, st);
	free(buf);
}
static void cap_note(const char *fmt, ...) {
	va_list ap;
	if (cap_lines >= 40000) return;
	cap_lines++;
	fprintf(stderr, "xrc: cap:   ");
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fprintf(stderr, "\n");
}
static const char *cap_lop(VkAttachmentLoadOp o) { return o == VK_ATTACHMENT_LOAD_OP_LOAD ? "load" : o == VK_ATTACHMENT_LOAD_OP_CLEAR ? "clear" : "dont-care (contents undefined)"; }
static const char *cap_sop(VkAttachmentStoreOp o) { return o == VK_ATTACHMENT_STORE_OP_STORE ? "store" : "dont-care"; }
/* a rendering begins (render_go): its targets */
static void cap_pass_begin(void) {
	u32 k;
	cap_pass++;
	if (cap_lines >= 40000) return;
	cap_lines++;
	fprintf(stderr, "xrc: cap: pass %u: %ux%u%s%s\n", cap_pass, r_ri.renderArea.extent.width, r_ri.renderArea.extent.height,
	        in_fx ? " (half-resolution effects)" : "", cap_lskip ? " (color loads skipped: its first draw was measured to cover the targets)" : "");
	for (k = 0; k < r_ri.colorAttachmentCount; k++) {
		Res *r = r_res[k];
		fprintf(stderr, "xrc: cap:   color %u: img %p %ux%u D3D format %u (Vulkan %d)%s, face %u level %u: %s", k, (void *)r->img, r->w, r->h,
		        r->d3dfmt, (int)r->fmt, r->narrow ? " made R16F" : "", (unsigned)r_fl[k][0], (unsigned)r_fl[k][1], cap_lop(r_ca[k].loadOp));
		if (r_ca[k].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR)
			fprintf(stderr, " %g %g %g %g", r_ca[k].clearValue.color.float32[0], r_ca[k].clearValue.color.float32[1],
			        r_ca[k].clearValue.color.float32[2], r_ca[k].clearValue.color.float32[3]);
		fprintf(stderr, ", %s%s%s\n", cap_sop(r_ca[k].storeOp), r->fz_watch ? " (merge: watched)" : "", r->fz_stale ? " (merge: contents not the game's)" : "");
	}
	if (r_ri.pDepthAttachment && r_dres)
		fprintf(stderr, "xrc: cap:   depth: img %p %ux%u D3D format %u: %s, %s%s\n", (void *)r_dres->img, r_dres->w, r_dres->h, r_dres->d3dfmt,
		        cap_lop(r_da.loadOp), cap_sop(r_da.storeOp), r_dres->zlost ? " (not stored: depth stores skipped)" : "");
	cap_lskip = 0;
}
/* a rendering that only clears, deferred (end_render) */
static void cap_deferred(void) {
	u32 k;
	for (k = 0; k < r_ri.colorAttachmentCount; k++)
		if (r_ca[k].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR)
			cap_note("a clear deferred: img %p %ux%u (color %g %g %g %g)", (void *)r_res[k]->img, r_res[k]->w, r_res[k]->h, r_ca[k].clearValue.color.float32[0],
			         r_ca[k].clearValue.color.float32[1], r_ca[k].clearValue.color.float32[2], r_ca[k].clearValue.color.float32[3]);
	if (r_ri.pDepthAttachment && r_da.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR)
		cap_note("a depth clear deferred: img %p (depth %g)", (void *)r_dres->img, r_da.clearValue.depthStencil.depth);
}
/* a rendering ended (end_render): its color targets copied out, read at the frame's end (cap_finish) */
static void cap_pass_end(void) {
	u32 k;
	for (k = 0; k < r_ri.colorAttachmentCount; k++) {
		Res *r = r_res[k];
		u32 face = (u32)r_fl[k][0], lv = (u32)r_fl[k][1], w, h, size;
		Cap *c;
		VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
		VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
		VkMemoryRequirements rq;
		VkBufferImageCopy bc;
		float v[4];
		unsigned char z[16] = {0};
		if (!r || r->samples > 1 || r->depth || is_dxt(r->d3dfmt) || !cap_px(r->fmt, z, v)) continue;
		w = dim(r->w, lv); h = dim(r->h, lv); size = w * h * (r->unpack == 3 ? 4 : r->bpp_block); /* (as the image stores it) */
		if (ncaps == CAP_MAX || cap_bytes + size > (1ull << 30)) { if (!cap_full++) cap_note("(the capture is full: no more images)"); return; }
		c = &caps[ncaps];
		memset(c, 0, sizeof *c);
		bi.size = size;
		bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
		if (vkCreateBuffer(vd, &bi, 0, &c->b) != VK_SUCCESS) return;
		vkGetBufferMemoryRequirements(vd, c->b, &rq);
		ai.allocationSize = rq.size;
		ai.memoryTypeIndex = mem_type(rq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0);
		if (ai.memoryTypeIndex == 0xffffffffu || vkAllocateMemory(vd, &ai, 0, &c->m) != VK_SUCCESS) { vkDestroyBuffer(vd, c->b, 0); return; }
		vkBindBufferMemory(vd, c->b, c->m, 0);
		memset(&bc, 0, sizeof bc);
		bc.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		bc.imageSubresource.mipLevel = lv; bc.imageSubresource.baseArrayLayer = face; bc.imageSubresource.layerCount = 1;
		bc.imageExtent.width = w; bc.imageExtent.height = h; bc.imageExtent.depth = 1;
		bq_add(r, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL); IMG_R_XFER(r); bq_go();
		vkCmdCopyImageToBuffer(cb, r->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, c->b, 1, &bc);
		c->img = r->img; c->w = w; c->h = h; c->pass = cap_pass; c->k = k; c->size = size; c->bpp = r->unpack == 3 ? 4 : r->bpp_block;
		c->d3dfmt = r->d3dfmt; c->fmt = r->fmt; c->narrow = r->narrow; c->stale = r->fz_stale;
		ncaps++;
		cap_bytes += size;
	}
}
/* a draw being made in a captured frame: what it is and samples */
static void cap_draw(int method, const Obj *vso, const Obj *pso, u32 type, u32 np, u32 nv, const PKey *key) {
	static const char *const mn[4] = {"DrawPrimitive", "DrawIndexedPrimitive", "DrawPrimitiveUP", "DrawIndexedPrimitiveUP"};
	char t[1400];
	size_t n = 0;
	u32 k;
	cap_draws++;
	if (cap_lines >= 40000) return;
	n += (size_t)snprintf(t, sizeof t, "draw %u: %s type %u, %u primitives, %u vertices; vs %u ps %u; blend %u ztest %u zwrite %u atest %u", cap_draws,
	                      mn[method & 3], type, np, nv, vso ? M32(vso->guest + 4) : 0, pso ? M32(pso->guest + 4) : 0, key->be & 1u, key->zt, key->zw, key->at);
	n += (size_t)snprintf(t + n, sizeof t - n, "; vp %d,%d %ux%u", (int)dev.vp[0], (int)dev.vp[1], dev.vp[2], dev.vp[3]);
	if (dev.rs[174]) n += (size_t)snprintf(t + n, sizeof t - n, "; scissor %d,%d-%d,%d", (int)dev.scissor[0], (int)dev.scissor[1], (int)dev.scissor[2], (int)dev.scissor[3]);
	if (dev.rs[52]) n += (size_t)snprintf(t + n, sizeof t - n, "; stencil func %u ref %u", dev.rs[56], dev.rs[57]);
	for (k = 0; k < 20 && n + 160 < sizeof t; k++) {
		Obj *o = dev_tex(k);
		Res *r, *s;
		if (!o || !o->host || !(r = res_of(o))) continue;
		s = sampled_as(r);
		n += (size_t)snprintf(t + n, sizeof t - n, "; s%u img %p %ux%u fmt %u%s%s", k, (void *)s->img, s->w, s->h, s->d3dfmt,
		                      s != r ? " (a held-back copy's source)" : "",
		                      s->depth ? (s->zlost ? " depth:NOT STORED" : " depth") :
		                      s->can_att ? (s->wframe == frame_no + 1 ? " rt:this frame" : s->wframe ? " rt:earlier frame" : " rt:NEVER WRITTEN") : "");
	}
	cap_note("%s", t);
}
/* every draw (tools builds): what it samples that holds no picture of the game's -- said once per image */
static void tex_check(void) {
	static Res *seen[64];
	static int nseen;
	u32 k;
	int i;
	for (k = 0; k < 20; k++) {
		Obj *o = dev_tex(k);
		Res *r;
		const char *why;
		if (!o || !o->host || !(r = res_of(o))) continue;
		r = sampled_as(r);
		why = r->depth ? (r->zlost ? "a depth buffer its last rendering did not store (depth stores skipped)" : 0) :
		      r->fz_stale ? "a merged pass's target (its contents not the game's)" :
		      r->can_att && !r->wframe ? "a render target nothing has drawn, cleared or copied into yet" : 0;
		if (!why) continue;
		for (i = 0; i < nseen && seen[i] != r; i++) {}
		if (i < nseen) continue;
		if (nseen < 64) seen[nseen++] = r;
		fprintf(stderr, "xrc: vulkan: check: a draw (frame %llu, ps %u) samples img %p (%ux%u, D3D format %u) at s%u: %s\n", frame_no,
		        dev_ps() ? M32(dev_ps()->guest + 4) : 0, (void *)r->img, r->w, r->h, r->d3dfmt, k, why);
	}
}
static void cap_begin(void) {
	char list[160];
	dbg_list(dbg_off, list, sizeof list);
	cap_no++;
	snprintf(cap_dir, sizeof cap_dir, "capture_%02u", cap_no);
	(void)cap_mkdir(cap_dir);
	ncaps = cap_pass = cap_draws = cap_lines = cap_full = 0;
	cap_bytes = 0;
	cap_on = 1;
	fprintf(stderr, "xrc: cap: ---- capture %u: the frame after %llu (shortcuts off: %s) -> %s/\n", cap_no, frame_no, list, cap_dir);
}
static void cap_finish(Res *bb) {
	u32 i;
	char path[128], st[512];
	barrier();
	flush_wait();
	for (i = 0; i < ncaps; i++) {
		Cap *c = &caps[i];
		void *p = 0;
		snprintf(path, sizeof path, "%s/p%03u_c%u_%p_%ux%u_fmt%u.png", cap_dir, c->pass, c->k, (void *)c->img, c->w, c->h, c->d3dfmt);
		if (vkMapMemory(vd, c->m, 0, VK_WHOLE_SIZE, 0, &p) == VK_SUCCESS) {
			if (cap_png(path, c->fmt, (const unsigned char *)p, c->w, c->h, c->bpp, st, sizeof st))
				fprintf(stderr, "xrc: cap: pass %u color %u img %p%s%s -> %s: %s\n", c->pass, c->k, (void *)c->img, c->narrow ? " (made R16F)" : "",
				        c->stale ? " (merge: not the game's)" : "", path, st);
		}
		vkDestroyBuffer(vd, c->b, 0);
		vkFreeMemory(vd, c->m, 0); /* (unmapped with it) */
	}
	snprintf(path, sizeof path, "%s/zz_shown.png", cap_dir);
	dbg_png(bb, path);
	fprintf(stderr, "xrc: cap: ---- capture %u done: %u renderings, %u draws, %u images (%llu MB)%s\n", cap_no, cap_pass, cap_draws, ncaps,
	        cap_bytes >> 20, cap_full ? " -- full: the later renderings not captured" : "");
	ncaps = 0;
}
/* at each Present: the keys' actions */
/* XRC_VK_DEBUG_KEYS=1 without a keyboard (a phone): commands in the file xrc_dbg_cmd.txt in the working directory, read
 * (and deleted) every 15 frames -- "f1".."f10" as those keys (f9: a frame capture), "burst N" the next N frames each
 * saved (burst_SSS_FFF.png: the burst's number, the frame's), "state" the shortcuts off said in the log */
static unsigned dbg_burst_left, dbg_burst_seq, dbg_burst_k;
static int dbg_gpu_wait; static unsigned dbg_sleep_ms; /* ("gpuwait": each frame waited for on the GPU after its submit; "sleep N": the main thread sleeps N ms a frame, the GIL let go) */
/* "trace N" (xrc_dbg_cmd.txt): N frames of "trace F: D draws, S skinned (P prims)" -- skinned: a vertex shader that reads 128+
 * constants (bone palettes) */
static void rp_want(const char *name); /* (vk_replay.h) */
static void dbg_cmd_poll(Res *bb) {
	if (dbg_trace_left) {
		fprintf(stderr, "xrc: trace %llu: %u draws, %u skinned (%u prims)\n", frame_no, dbg_tr_draws, dbg_tr_skin, dbg_tr_prims);
		dbg_tr_draws = dbg_tr_skin = dbg_tr_prims = 0;
		if (!--dbg_trace_left) fprintf(stderr, "xrc: debug: trace done\n");
	}
	static unsigned tick;
	char text[256], path[64], *s;
	FILE *f;
	size_t n;
	if (dbg_burst_left && bb) {
		snprintf(path, sizeof path, "burst_%03u_%03u.png", dbg_burst_seq, dbg_burst_k++);
		dbg_png(bb, path);
		if (!--dbg_burst_left) fprintf(stderr, "xrc: debug: burst %u done (%u frames)\n", dbg_burst_seq, dbg_burst_k);
	}
	if (++tick % 15 || !dbg_keys_on() || !(f = fopen("xrc_dbg_cmd.txt", "rb"))) return;
	n = fread(text, 1, sizeof text - 1, f);
	fclose(f);
	remove("xrc_dbg_cmd.txt");
	text[n] = 0;
	for (s = strtok(text, ",;\r\n"); s; s = strtok(0, ",;\r\n")) {
		while (*s == ' ') s++;
		if ((s[0] == 'f' || s[0] == 'F') && atoi(s + 1) >= 1 && atoi(s + 1) <= 10) { dbg_key(57 + atoi(s + 1), 1, 0); dbg_key(57 + atoi(s + 1), 0, 0); }
		else if (!strncmp(s, "burst", 5)) { dbg_burst_left = (unsigned)atoi(s + 5); if (!dbg_burst_left) dbg_burst_left = 30; dbg_burst_seq++; dbg_burst_k = 0; }
		else if (!strncmp(s, "trace", 5)) { dbg_trace_left = (unsigned)atoi(s + 5); if (!dbg_trace_left) dbg_trace_left = 1800; dbg_tr_draws = dbg_tr_skin = dbg_tr_prims = 0; }
		else if (!strncmp(s, "framecap ", 9)) rp_want(s + 9);
		else if (!strcmp(s, "gpuwait")) { dbg_gpu_wait = !dbg_gpu_wait; fprintf(stderr, "xrc: debug: gpuwait %s\n", dbg_gpu_wait ? "on" : "off"); }
		else if (!strncmp(s, "sleep", 5)) { dbg_sleep_ms = (unsigned)atoi(s + 5); fprintf(stderr, "xrc: debug: sleep %u ms a frame\n", dbg_sleep_ms); }
		else if (!strcmp(s, "state")) { char l[160]; dbg_list(dbg_next, l, sizeof l); fprintf(stderr, "xrc: debug: shortcuts off: %s\n", l); }
		fprintf(stderr, "xrc: debug: command \"%s\"\n", s);
	}
}
static void dbg_present(Res *bb) {
	char list[160], path[200];
	u32 b;
	dbg_cmd_poll(bb);
	if (dbg_sleep_ms) xrc_sleep(dbg_sleep_ms);
	if (cap_on) { cap_on = 0; cap_finish(bb); }
	if (dbg_before) {
		dbg_before = 0;
		dbg_seq++;
		snprintf(path, sizeof path, "debug_%02u_a_before.png", dbg_seq);
		dbg_png(bb, path);
	}
	if (dbg_next != dbg_off) {
		for (b = 0; b < DBG_N; b++)
			if (((dbg_next ^ dbg_off) >> b) & 1u)
				fprintf(stderr, "xrc: debug: frame %llu: F%u %s: %s\n", frame_no, b + 1, dbg_name[b], (dbg_next >> b) & 1u ? "OFF" : "on again");
		dbg_off = dbg_next;
		dbg_list(dbg_off, list, sizeof list);
		fprintf(stderr, "xrc: debug: switched off now: %s\n", list);
		dbg_after = (long long)frame_no + 30;
	}
	if (dbg_after >= 0 && (long long)frame_no >= dbg_after) {
		dbg_list(dbg_off, list, sizeof list);
		snprintf(path, sizeof path, "debug_%02u_b_after_off-%s.png", dbg_seq, list);
		dbg_png(bb, path);
		dbg_after = -1;
	}
	{ /* XRC_VK_CAPTURE_AT=secs (tools): F9 at that time (secs after the first present) -- for scripted runs */
		static double at = -2, t0;
		struct timespec ts;
		double now;
		clock_gettime(CLOCK_MONOTONIC, &ts);
		now = (double)ts.tv_sec + ts.tv_nsec * 1e-9;
		if (at == -2) { at = xrc_tool_env("XRC_VK_CAPTURE_AT") ? atof(xrc_tool_env("XRC_VK_CAPTURE_AT")) : -1; t0 = now; }
		if (at >= 0 && now - t0 >= at) { at = -1; cap_req = 1; fprintf(stderr, "xrc: debug: XRC_VK_CAPTURE_AT: the next frame captured\n"); }
	}
	{ /* XRC_VK_CAPTURE_FRAMES=n,n,... (tools): the frames after these captured */
		static const char *s; static int read;
		if (!read) { read = 1; s = xrc_tool_env("XRC_VK_CAPTURE_FRAMES"); }
		if (s && *s && (long long)frame_no >= atoll(s)) { cap_req = 1; fprintf(stderr, "xrc: debug: XRC_VK_CAPTURE_FRAMES: frame %llu\n", (unsigned long long)frame_no); s = strchr(s, ','); if (s) s++; }
	}
	if (cap_req) { cap_req = 0; cap_begin(); }
}
#endif

/* ============================================================================================ the frame rate counter
 * (debug tools builds), in the swap chain image -- white 5x7 letters on dark boxes, made on the CPU and copied in after
 * the back buffer (no shader; 8-bit 4-channel swap chain formats only, the ones make_swapchain prefers):
 *   top right, three lines:  "60 FPS"     the presents per second, averaged over half a second
 *                            "CPU 9.8 ms" the main thread's last frame: present to present, less its frame-limiter wait
 *                                         (ovr_game.c xrc_frame_wait_us) and its time blocked in acquire / present
 *                            "GPU 6.1 ms" the last frame the GPU finished (the timestamps around its command buffer;
 *                                         "GPU --" without them: XRC_VK_GPU_TIME=0, a CPU device)
 *                            (the CPU and GPU values refreshed 4 times a second; red while over the budget)
 *   bottom left, a console:  "CPU over: 23.4ms" / "GPU over: ..." for a frame over the budget (1000/XRC_FRAME_LIMIT ms,
 *                            else 1000/30), up 4 s each, the newest at the bottom, at most 12; a kind at most twice a
 *                            second (an over-budget stretch is not a line a frame)
 * XRC_FRAME_TIME=0: none of it. */
/* (the font, ft_rgb and ft_box: every build -- the game's on-screen note, draw_osd, uses them too) */
static const struct { char c; unsigned char r[7]; } ft_font[] = { /* 5 bits a row, the left column in bit 4 */
	{'0', {14, 17, 19, 21, 25, 17, 14}}, {'1', {4, 12, 4, 4, 4, 4, 14}}, {'2', {14, 17, 1, 2, 4, 8, 31}},
	{'3', {31, 2, 4, 2, 1, 17, 14}}, {'4', {2, 6, 10, 18, 31, 2, 2}}, {'5', {31, 16, 30, 1, 1, 17, 14}},
	{'6', {6, 8, 16, 30, 17, 17, 14}}, {'7', {31, 1, 2, 4, 8, 8, 8}}, {'8', {14, 17, 17, 14, 17, 17, 14}},
	{'9', {14, 17, 17, 15, 1, 2, 12}}, {'F', {31, 16, 16, 30, 16, 16, 16}}, {'P', {30, 17, 17, 30, 16, 16, 16}},
	{'S', {15, 16, 16, 14, 1, 1, 30}}, {'C', {14, 17, 16, 16, 16, 17, 14}}, {'G', {14, 17, 16, 23, 17, 17, 15}},
	{'U', {17, 17, 17, 17, 17, 17, 14}}, {'m', {0, 0, 26, 21, 21, 17, 17}}, {'s', {0, 0, 15, 16, 14, 1, 30}},
	{'o', {0, 0, 14, 17, 17, 17, 14}}, {'v', {0, 0, 17, 17, 17, 10, 4}}, {'e', {0, 0, 14, 17, 31, 16, 14}},
	{'r', {0, 0, 22, 25, 16, 16, 16}}, {'.', {0, 0, 0, 0, 0, 12, 12}}, {':', {0, 12, 12, 0, 12, 12, 0}},
	{'-', {0, 0, 0, 31, 0, 0, 0}},
	/* (the capitals and % for the on-screen note) */
	{'A', {14, 17, 17, 31, 17, 17, 17}}, {'B', {30, 17, 17, 30, 17, 17, 30}}, {'D', {28, 18, 17, 17, 17, 18, 28}},
	{'E', {31, 16, 16, 30, 16, 16, 31}}, {'H', {17, 17, 17, 31, 17, 17, 17}}, {'I', {14, 4, 4, 4, 4, 4, 14}},
	{'J', {7, 2, 2, 2, 2, 18, 12}}, {'K', {17, 18, 20, 24, 20, 18, 17}}, {'L', {16, 16, 16, 16, 16, 16, 31}},
	{'M', {17, 27, 21, 21, 17, 17, 17}}, {'N', {17, 17, 25, 21, 19, 17, 17}}, {'O', {14, 17, 17, 17, 17, 17, 14}},
	{'Q', {14, 17, 17, 17, 21, 18, 13}}, {'R', {30, 17, 17, 30, 20, 18, 17}}, {'T', {31, 4, 4, 4, 4, 4, 4}},
	{'V', {17, 17, 17, 17, 17, 10, 4}}, {'W', {17, 17, 17, 21, 21, 21, 10}}, {'X', {17, 17, 10, 4, 10, 17, 17}},
	{'Y', {17, 17, 10, 4, 4, 4, 4}}, {'Z', {31, 1, 2, 4, 8, 16, 31}}, {'%', {24, 25, 2, 4, 8, 19, 3}},
	/* (the in-game menu's, xrc_menu.c) */
	{'<', {2, 4, 8, 16, 8, 4, 2}}, {'>', {8, 4, 2, 1, 2, 4, 8}}, {'/', {1, 1, 2, 4, 8, 16, 16}}, {'(', {2, 4, 8, 8, 8, 4, 2}},
	{')', {8, 4, 2, 2, 2, 4, 8}}, {'*', {0, 4, 21, 14, 21, 4, 0}}, {'+', {0, 4, 4, 31, 4, 4, 0}}, {',', {0, 0, 0, 0, 12, 4, 8}},
	/* (the Boosters' speed bar: a cell empty .. full by quarters -- a track underneath, the fill above it, the right column a gap) */
	{0x10, {0, 0, 0, 0, 0, 0, 30}}, {0x11, {0, 16, 16, 16, 16, 16, 30}}, {0x12, {0, 24, 24, 24, 24, 24, 30}},
	{0x13, {0, 28, 28, 28, 28, 28, 30}}, {0x14, {0, 30, 30, 30, 30, 30, 30}}};
static u32 ft_rgb(unsigned r, unsigned g, unsigned b) { /* (in the swap chain's byte order) */
	int bgra = swap_fmt == VK_FORMAT_B8G8R8A8_UNORM || swap_fmt == VK_FORMAT_B8G8R8A8_SRGB;
	return 0xff000000u | (bgra ? r << 16 | g << 8 | b : b << 16 | g << 8 | r);
}
/* the swap chain formats the boxes can be drawn into: the 8-bit ones, and the HDR ones (XRC_HDR, vk_hdr.h: HDR10
 * A2B10G10R10 / A2R10G10B10, scRGB FP16) -- there a color is put at paper white, as the HDR pass puts the game's HUD
 * (before 11-29 the boxes were skipped with HDR on: no Boosters note) */
static int ft_fmt_ok(void) {
	switch (swap_fmt) {
	case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB: case VK_FORMAT_R8G8B8A8_SRGB:
	case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_A2R10G10B10_UNORM_PACK32: case VK_FORMAT_R16G16B16A16_SFLOAT: return 1;
	default: return 0;
	}
}
static u16 ft_half(float v) { /* (a non-negative float, to an IEEE half: no NaN / infinities here) */
	union { float f; u32 u; } x;
	int e;
	x.f = v;
	e = (int)(x.u >> 23 & 255) - 127 + 15;
	if (v <= 0.0f || e <= 0) return 0;
	if (e >= 31) return 0x7bff;
	return (u16)(e << 10 | (x.u >> 13 & 0x3ff));
}
/* an ft_rgb color as the swap chain's pixel: 8-bit as it is (4 bytes); HDR10 PQ code values of BT.2020 (4 bytes); scRGB
 * halfs (8 bytes) -- the 8-bit value read as gamma 2.2 SDR, its white at paper white (hdr.frag's HUD) */
static u64 ft_pixel(u32 c) {
	float lin[3], nits[3], o[3];
	int k;
	if (swap_fmt != VK_FORMAT_A2B10G10R10_UNORM_PACK32 && swap_fmt != VK_FORMAT_A2R10G10B10_UNORM_PACK32 && swap_fmt != VK_FORMAT_R16G16B16A16_SFLOAT) return c;
	for (k = 0; k < 3; k++) lin[k] = powf((float)(c >> (8 * k) & 255) / 255.0f, 2.2f); /* (R in the low byte: ft_rgb for these) */
	for (k = 0; k < 3; k++) nits[k] = lin[k] * hdr_paper;
	if (swap_fmt == VK_FORMAT_R16G16B16A16_SFLOAT)
		return (u64)ft_half(nits[0] / 80.0f) | (u64)ft_half(nits[1] / 80.0f) << 16 | (u64)ft_half(nits[2] / 80.0f) << 32 | (u64)0x3c00 << 48;
	o[0] = 0.6274040f * nits[0] + 0.3292820f * nits[1] + 0.0433136f * nits[2]; /* (BT.709 -> BT.2020, hdr.frag to2020) */
	o[1] = 0.0690970f * nits[0] + 0.9195400f * nits[1] + 0.0113612f * nits[2];
	o[2] = 0.0163916f * nits[0] + 0.0880132f * nits[1] + 0.8955950f * nits[2];
	for (k = 0; k < 3; k++) { /* (SMPTE ST 2084, hdr.frag pq) */
		const float m1 = 2610.0f / 16384.0f, m2 = 2523.0f / 4096.0f * 128.0f, c1 = 3424.0f / 4096.0f, c2 = 2413.0f / 4096.0f * 32.0f, c3 = 2392.0f / 4096.0f * 32.0f;
		float y = powf(fminf(fmaxf(o[k] / 10000.0f, 0.0f), 1.0f), m1);
		o[k] = powf((c1 + c2 * y) / (1.0f + c3 * y), m2);
	}
	{
		u32 r = (u32)(o[0] * 1023.0f + 0.5f), g = (u32)(o[1] * 1023.0f + 0.5f), b = (u32)(o[2] * 1023.0f + 0.5f);
		return swap_fmt == VK_FORMAT_A2B10G10R10_UNORM_PACK32 ? 3u << 30 | b << 20 | g << 10 | r : 3u << 30 | r << 20 | g << 10 | b;
	}
}
/* a box of n lines (each its color) with its top left at x0, y0 (px; scale: the letters' size), into img */
static void ft_box(VkImage img, int x0, int y0, int scale, const char *const *lines, const u32 *colors, int n) {
	int k, w = 0, bw, bh, x, y;
	u32 *px, bg = 0xff181818u; /* (gray: the same in BGRA and RGBA) */
	int wide = swap_fmt == VK_FORMAT_R16G16B16A16_SFLOAT; /* (8 bytes a pixel) */
	u64 enc[64], ebg; /* (the in-game menu's lines: up to 64) */
	VkDeviceSize ro;
	VkBuffer ub;
	VkBufferImageCopy bc;
	for (k = 0; k < n; k++) { int l = (int)strlen(lines[k]); if (l > w) w = l; }
	bw = (w * 6 + 3) * scale; bh = (n * 9 + 2) * scale;
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x0 + bw > (int)swap_ext.width || y0 + bh > (int)swap_ext.height || !n) return;
	if (n > (int)(sizeof enc / sizeof enc[0])) n = (int)(sizeof enc / sizeof enc[0]);
	ro = ui_alloc((VkDeviceSize)bw * bh * (wide ? 8 : 4), (void **)&px, &ub);
	ebg = ft_pixel(bg);
	for (k = 0; k < n; k++) enc[k] = ft_pixel(colors[k]);
#define FT_PUT(i, v) do { if (wide) ((u64 *)px)[i] = (v); else px[i] = (u32)(v); } while (0)
	for (y = 0; y < bh; y++) for (x = 0; x < bw; x++) FT_PUT(y * bw + x, ebg);
	for (k = 0; k < n; k++) {
		const char *ch;
		int top = (2 + k * 9) * scale;
		for (ch = lines[k], x = 2 * scale; *ch; ch++, x += 6 * scale) {
			unsigned gi, r, c, i, j;
			for (gi = 0; gi < sizeof ft_font / sizeof ft_font[0] && ft_font[gi].c != *ch; gi++) {}
			if (gi == sizeof ft_font / sizeof ft_font[0]) continue; /* (a space, or a letter there is none of) */
			for (r = 0; r < 7; r++) for (c = 0; c < 5; c++) {
				if (!(ft_font[gi].r[r] >> (4 - c) & 1)) continue;
				for (j = 0; j < (unsigned)scale; j++) for (i = 0; i < (unsigned)scale; i++) FT_PUT((top + (int)(r * scale + j)) * bw + x + (int)(c * scale + i), enc[k]);
			}
		}
	}
#undef FT_PUT
	memset(&bc, 0, sizeof bc);
	bc.bufferOffset = ro;
	bc.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; bc.imageSubresource.layerCount = 1;
	bc.imageOffset.x = x0; bc.imageOffset.y = y0;
	bc.imageExtent.width = (u32)bw; bc.imageExtent.height = (u32)bh; bc.imageExtent.depth = 1;
	vkCmdCopyBufferToImage(cb, ub, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bc);
}
#ifndef XRC_NO_TOOLS
#define FT_TOASTS 12
static struct { char text[32]; double until; } ft_toast[FT_TOASTS];
static int ft_ntoast;
static void ft_toast_add(const char *kind, double ms, double t) {
	if (ft_ntoast == FT_TOASTS) { memmove(&ft_toast[0], &ft_toast[1], sizeof ft_toast[0] * (FT_TOASTS - 1)); ft_ntoast--; }
	snprintf(ft_toast[ft_ntoast].text, sizeof ft_toast[0].text, "%s over: %.1fms", kind, ms);
	ft_toast[ft_ntoast].until = t + 4000;
	ft_ntoast++;
}
static void draw_frame_time(VkImage img) {
	extern unsigned long long xrc_frame_wait_us;
#ifdef XRC_FRAME_LIMIT
	const double budget = 1000.0 / xrc_frame_limit();
#else
	const double budget = 1000.0 / 30;
#endif
	static double last, acc, shown = -1, since, since_ms, cpu_show = -1, gpu_show = -1, blk0, cpu_said, gpu_said, gpu_seen = -1, cpu_peak = -1, gpu_peak = -1;
	static unsigned long long wait0;
	static int n, off = -1;
	double t = now_ms(), cpu = -1, wait;
	char l0[24], l1[24], l2[24];
	const char *lines[FT_TOASTS];
	u32 colors[FT_TOASTS], white, red;
	int scale, k;
	if (off < 0) off = xrc_tool_env("XRC_FRAME_TIME") && atoi(xrc_tool_env("XRC_FRAME_TIME")) == 0;
	if (off || !ft_fmt_ok()) return;
	/* the CPU's time on the last frame (present to present), its critical path: the main thread working, and waiting
	 * for the other threads' game code (the GIL; the game's workers, whose jobs it waits for) -- not the frame
	 * limiter's wait, the GPU's, the render thread's or the display's (xrc_ts_*: exact, the states add up) */
	{
		static unsigned long long ts_c0;
		unsigned long long st[XS_N], c1;
		xrc_ts_read(st);
		c1 = st[XS_WORK] + st[XS_GIL] + st[XS_GUEST];
		if (last > 0) { cpu = (double)(c1 - ts_c0) / 1000.0; acc += t - last; n++; }
		ts_c0 = c1;
	}
	(void)wait; (void)wait0; (void)blk0;
	last = t;
	if (cpu > budget && t - cpu_said >= 500) { cpu_said = t; ft_toast_add("CPU", cpu, t); }
	if (cpu > cpu_peak) cpu_peak = cpu;
	if (gpu_last >= 0 && gpu_last != gpu_seen) { /* (a new GPU time: the frame NFRAMES ago, read when its fence was) */
		gpu_seen = gpu_last;
		if (gpu_last > gpu_peak) gpu_peak = gpu_last;
		if (gpu_last > budget && t - gpu_said >= 500) { gpu_said = t; ft_toast_add("GPU", gpu_last, t); }
	}
	if (t - since >= 500 && n) { shown = acc / n; acc = 0; n = 0; since = t; }
	/* (the counter: each 250 ms the window's worst frame -- a sampled frame missed the spikes the toasts report) */
	if (t - since_ms >= 250) { since_ms = t; if (cpu_peak >= 0) cpu_show = cpu_peak; if (gpu_peak >= 0) gpu_show = gpu_peak; cpu_peak = gpu_peak = -1; }
	while (ft_ntoast && ft_toast[0].until <= t) { memmove(&ft_toast[0], &ft_toast[1], sizeof ft_toast[0] * (FT_TOASTS - 1)); ft_ntoast--; }
	if (shown < 0) return;
	white = 0xffffffffu; red = ft_rgb(255, 90, 90);
	scale = (int)swap_ext.height / 360; if (scale < 1) scale = 1;
	barrier(); /* (after the blit into the same image) */
	snprintf(l0, sizeof l0, "%.0f FPS", shown > 0 ? 1000.0 / shown : 0.0);
	if (cpu_show >= 0) snprintf(l1, sizeof l1, "CPU %.1f ms", cpu_show); else snprintf(l1, sizeof l1, "CPU --");
	if (gpu_show >= 0) snprintf(l2, sizeof l2, "GPU %.1f ms", gpu_show); else snprintf(l2, sizeof l2, "GPU --");
	lines[0] = l0; lines[1] = l1; lines[2] = l2;
	colors[0] = white; colors[1] = cpu_show > budget ? red : white; colors[2] = gpu_show > budget ? red : white;
	{
		int w = 0;
		for (k = 0; k < 3; k++) { int l = (int)strlen(lines[k]); if (l > w) w = l; }
		ft_box(img, (int)swap_ext.width - (w * 6 + 3) * scale - 4 * scale, 4 * scale, scale, lines, colors, 3);
	}
	if (ft_ntoast) {
		for (k = 0; k < ft_ntoast; k++) { lines[k] = ft_toast[k].text; colors[k] = red; }
		ft_box(img, 4 * scale, (int)swap_ext.height - (ft_ntoast * 9 + 2) * scale - 4 * scale, scale, lines, colors, ft_ntoast);
	}
}
#endif

/* the game's on-screen note (xrc_osd_show: the Boosters' states after F1-F4, F8) at the top left, over the picture: white,
 * a '+' line green, a '-' line gray (8-bit 4-channel swap chain formats, as the frame-time overlay).
 * At the start (2026-12-01) the keys' hint there instead -- the in-game menu and fullscreen (Android: the menu's OPTIONS
 * button and the controller pair of Input Map > Options Menu; no fullscreen key, the app is) -- until the window has been on screen 5 s: only presented frames
 * count (this runs for those alone: not minimized, hidden or an Android app in the background), each at most 250 ms (a
 * hitch, the first frame after a restore). Gone for good once the menu opens. A Boosters note takes its place while up */
static const char *osd_hint[] = {
#if defined(__ANDROID__) || defined(XRC_IOS)
	"OPTIONS -> MENU", "SELECT + START -> MENU", /* (the second: Input Map > Options Menu's pair -- draw_osd) */
#else
	"F1  -> MENU", "F11 -> FULLSCREEN",
#endif
};
#define OSD_HINT_MS 5000.0
static void draw_osd(VkImage img) {
	static int hint_done;
	static double hint_ms, hint_last;
	char t[XRC_OSD_LINES][32];
	const char *lines[XRC_OSD_LINES];
	u32 colors[XRC_OSD_LINES];
	int n = xrc_osd_read(t), k, scale;
	if (!hint_done) {
		double now = now_ms();
		if (xrc_menu_is_open()) hint_done = 1;
		else {
			if (hint_last) hint_ms += now - hint_last > 250.0 ? 250.0 : now - hint_last;
			hint_last = now;
			if (hint_ms >= OSD_HINT_MS) hint_done = 1;
		}
	}
	if (!ft_fmt_ok() || xrc_menu_is_open()) return; /* (the menu shows the Boosters' states itself) */
	if (!n && !hint_done) {
#if defined(__ANDROID__) || defined(XRC_IOS)
		{
			const char *e = xrc_getenv("XRC_MENU_COMBO");
			osd_hint[1] = e && !strcmp(e, "lbrbhold") ? "HOLD LB + RB -> MENU" : e && !strcmp(e, "lbrb") ? "LB + RB -> MENU" : "SELECT + START -> MENU";
		}
#endif
		n = (int)(sizeof osd_hint / sizeof osd_hint[0]);
		for (k = 0; k < n; k++) { lines[k] = osd_hint[k]; colors[k] = 0xffffffffu; }
	} else if (!n) return;
	else for (k = 0; k < n; k++) {
		char m = t[k][0];
		lines[k] = m == '+' || m == '-' ? t[k] + 1 : t[k];
		colors[k] = m == '+' ? ft_rgb(110, 230, 110) : m == '-' ? ft_rgb(150, 150, 150) : 0xffffffffu;
	}
	scale = (int)swap_ext.height / 360;
	if (scale < 1) scale = 1;
	barrier(); /* (after the copy into the same image) */
	ft_box(img, 8 * scale, 8 * scale, scale, lines, colors, n);
}

/* the in-game menu (xrc_menu.c) in the middle of the picture, over everything: its debug font, 9 x 9 cells -- a line a
 * row; the box as wide as XRC_MENU_W - 4 letters always (the values change: it does not move); on Android bigger, for
 * fingers (a 150th of the height a pixel), the rows that fit scrolled */
static int menu_theme = -1; /* (the options page's look: 1 the game's own (no mod needed), 0 the box -- XRC_MENU_STYLE=plain) */
static int menu_box; /* (this back buffer cannot take the page: the box, until one of another size or format -- menu_page) */
static void draw_menu(VkImage img) {
	static XrcMenuLine ml[64];
	static char pad0[XRC_MENU_W + 8];
	const char *lines[64];
	u32 colors[64];
	int n, k, scale, max, W = (int)swap_ext.width, H = (int)swap_ext.height, cols = XRC_MENU_W - 4, bw, bh, x0, y0;
	if (menu_theme < 0) menu_theme = xrc_theme_ready();
	if ((menu_theme && !menu_box) || !xrc_menu_is_open() || !ft_fmt_ok() || W < 64 || H < 64) return; /* (the page's look is the game's: the box is never the first frame of it, whichever thread opened the menu between the two draws) */
#if defined(__ANDROID__) || defined(XRC_IOS)
	scale = H / 150;
#else
	scale = H / 360;
#endif
	if (scale < 1) scale = 1;
	while (scale > 1 && (cols * 6 + 3) * scale > W - 8) scale--;
	max = (H * 9 / 10 / scale - 2) / 9;
	if (max > 64) max = 64;
	if (!(n = xrc_menu_lines(ml, max))) return;
	for (k = 0; k < n; k++) {
		lines[k] = ml[k].text;
		switch (ml[k].kind) {
		case XRC_ML_TITLE: colors[k] = 0xffffffffu; break;
		case XRC_ML_HEAD: colors[k] = ft_rgb(120, 190, 255); break;
		case XRC_ML_SEL: colors[k] = ft_rgb(255, 215, 80); break;
		case XRC_ML_SEL_ON: colors[k] = ft_rgb(200, 255, 120); break;
		case XRC_ML_ON: colors[k] = ft_rgb(110, 230, 110); break;
		case XRC_ML_OFF: case XRC_ML_HINT: colors[k] = ft_rgb(150, 150, 150); break;
		default: colors[k] = ft_rgb(215, 215, 215); break;
		}
	}
	for (k = 0; k < n; k++) if ((int)strlen(ml[k].text) > cols) cols = (int)strlen(ml[k].text); /* (a long one: wider) */
	snprintf(pad0, sizeof pad0, "%-*s", cols, ml[0].text); /* (the width: the first line padded) */
	lines[0] = pad0;
	bw = (cols * 6 + 3) * scale; bh = (n * 9 + 2) * scale;
	x0 = (W - bw) / 2; y0 = (H - bh) / 2;
	if (x0 < 0 || y0 < 0) return;
	barrier(); /* (after the copy into the same image) */
	ft_box(img, x0, y0, scale, lines, colors, n);
	xrc_menu_geom(x0, y0, bw, 9 * scale, y0 + 2 * scale, W, H);
}

/* the options page in the game's own look (xrc_theme.c: its Settings screen's bands, text and pointer), into the back
 * buffer before the HDR pass -- as the game's own UI is -- so HDR and the SDR picture treat it alike, and XRC_SHOT shows
 * it. Painted and uploaded once per change (xrc_menu_version), blended over the picture by blit_draw (prog 3:
 * premultiplied alpha). 1: it drew; 0: not this frame -- closed, or XRC_MENU_STYLE=plain (menu_theme 0: the plain box then draws).
 * Painted at the back buffer's size, up to 4K's pixels (MENU_PX: 33 MB here and in the upload): over that (7680x3200, issue
 * #91: until 2026-12-24 larger than the upload ring, and the box from then on) at the same shape with that many pixels,
 * scaled up as it is blended. The mouse and the fingers go by the painted size (xrc_menu_mouse_geom). */
#define MENU_PX (3840u * 2160u)
static Res *menu_img;
static unsigned *menu_px;
static u32 menu_w, menu_h;
static unsigned menu_painted;
static int menu_page(Res *bb) {
	static u32 waited; /* (frames the open page has waited for its pipeline) */
	static u32 box_w, box_h; static VkFormat box_fmt; /* (the back buffer that could not take it) */
	u32 pw, ph;
	XrcMenuPage pg;
	VkImageBlit b;
	if (!bb || bb->w < 64 || bb->h < 64) return 0;
	/* (its pipeline -- blit_draw prog 3 into this back buffer's format -- asked for before the menu is ever opened: made
	 * by the builders, pipe_async, so the first F1 finds it ready) */
	if (menu_theme && bb->can_att && bb->blend_ok && blit_setup()) (void)blit_pipe(bb->fmt, 3);
	if (!xrc_menu_is_open()) { waited = 0; return 0; }
	if (menu_theme < 0) menu_theme = xrc_theme_ready();
	if (!menu_theme) return 0;
	if (menu_box) {
		if (box_w == bb->w && box_h == bb->h && box_fmt == bb->fmt) return 0;
		menu_box = 0; waited = 0; /* (another back buffer: tried again) */
	}
	pw = bb->w; ph = bb->h;
	if ((unsigned long long)pw * ph > MENU_PX) {
		double k = sqrt((double)MENU_PX / ((double)pw * ph));
		pw = (u32)(pw * k) & ~1u; ph = (u32)(ph * k) & ~1u;
		if (pw < 64) pw = 64;
		if (ph < 64) ph = 64;
	}
	/* 2026-12-21 (v22, "the F1 menu works but does not show"): the pipeline still being made is NOT "this back buffer
	 * cannot take the page" -- that gave the page up for good the first frame (the renderer's own pipelines made in the
	 * background since 12-20), leaving the plain box, which some swap chains do not draw either. The page waits, a frame
	 * at a time (nothing drawn meanwhile, never a stall); the box only if it is not made in 300 frames */
	if (bb->can_att && bb->blend_ok && blit_setup() && !blit_pipe(bb->fmt, 3) && ++waited < 300) return 1;
	if (!menu_img || menu_w != pw || menu_h != ph) {
		if (menu_img) fx_retire(menu_img);
		free(menu_px);
		menu_img = 0; menu_px = 0; menu_w = pw; menu_h = ph;
		menu_px = (unsigned *)malloc((size_t)menu_w * menu_h * 4);
		if (!menu_px) return 0;
		{
			VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
			VkMemoryRequirements rq;
			menu_img = (Res *)calloc(1, sizeof *menu_img);
			if (!menu_img) { free(menu_px); menu_px = 0; return 0; }
			menu_img->kind = K_SURF; menu_img->d3dfmt = 21; menu_img->fmt = VK_FORMAT_R8G8B8A8_UNORM; menu_img->sw = SW(I_, I_, I_, I_);
			menu_img->w = menu_w; menu_img->h = menu_h; menu_img->d = 1; menu_img->levels = 1; menu_img->layers = 1; menu_img->bpp_block = 4; menu_img->samples = 1;
			ci.imageType = VK_IMAGE_TYPE_2D; ci.format = menu_img->fmt;
			ci.extent.width = menu_w; ci.extent.height = menu_h; ci.extent.depth = 1;
			ci.mipLevels = 1; ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT; ci.tiling = VK_IMAGE_TILING_OPTIMAL;
			ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
			ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
			VKC(vkCreateImage(vd, &ci, 0, &menu_img->img));
			vkGetImageMemoryRequirements(vd, menu_img->img, &rq);
			menu_img->mem = mem_alloc(rq, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
			if (menu_img->mem.block < 0) die("allocating image memory", VK_ERROR_OUT_OF_DEVICE_MEMORY);
			VKC(vkBindImageMemory(vd, menu_img->img, blocks[menu_img->mem.block].mem, menu_img->mem.off));
			menu_img->view = make_view(menu_img, VK_IMAGE_VIEW_TYPE_2D, menu_img->sw, 0, 1, 0, 1, 0);
			menu_img->att = (VkImageView *)calloc(1, sizeof(VkImageView));
			menu_img->lay = VK_IMAGE_LAYOUT_UNDEFINED;
		}
		menu_painted = ~0u;
	}
	if (xrc_menu_version() != menu_painted) { /* (a change: the page painted and uploaded again) */
		void *p;
		VkDeviceSize off;
		VkBuffer ub;
		VkBufferImageCopy bc;
		unsigned ver = xrc_menu_version();
		if (!xrc_menu_page(&pg)) return 0;
		xrc_theme_paint(menu_px, (int)menu_w, (int)menu_h, &pg);
		end_render();
		off = ui_alloc((VkDeviceSize)menu_w * menu_h * 4, &p, &ub);
		memcpy(p, menu_px, (size_t)menu_w * menu_h * 4);
		memset(&bc, 0, sizeof bc);
		bc.bufferOffset = off;
		bc.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; bc.imageSubresource.layerCount = 1;
		bc.imageExtent.width = menu_w; bc.imageExtent.height = menu_h; bc.imageExtent.depth = 1;
		bq_add(menu_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL); IMG_W_XFER(menu_img); bq_go();
		vkCmdCopyBufferToImage(cb, ub, menu_img->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bc);
		menu_painted = ver;
	}
	memset(&b, 0, sizeof b);
	b.srcSubresource.aspectMask = b.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	b.srcSubresource.layerCount = b.dstSubresource.layerCount = 1;
	b.srcOffsets[1].x = (int)menu_img->w; b.srcOffsets[1].y = (int)menu_img->h; b.srcOffsets[1].z = 1;
	b.dstOffsets[1].x = (int)bb->w; b.dstOffsets[1].y = (int)bb->h; b.dstOffsets[1].z = 1;
	if (!blit_draw(menu_img, 0, 0, bb, 0, 0, &b, 1, 3, 0)) {
		static int said;
		if (!said++) xrc_log("xrc: menu: this back buffer cannot take the page (the plain box)\n");
		menu_box = 1; box_w = bb->w; box_h = bb->h; box_fmt = bb->fmt;
		return 0;
	}
	return 1;
}


/* the achievement pop-up (xrc_ach.c: where there is no Steam -- Android, iOS) at the top of the picture, over what the
 * game drew and the touch controls: painted (xrc_theme.c xrc_theme_paint_toast, a 5:1 panel 15% of the picture's
 * height) and uploaded once per pop-up, slid in and out by where it is blended (blit_draw prog 3: premultiplied). With
 * the touch controls showing it sits below their top row. XRC_MENU_STYLE=plain: the on-screen note says it instead */
static Res *ach_img;
static unsigned *ach_px;
static u32 ach_w, ach_h;
static unsigned ach_painted;
static Res *ach_image(u32 w, u32 h) {
	VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	VkMemoryRequirements rq;
	Res *r = (Res *)calloc(1, sizeof *r);
	if (!r) return 0;
	r->kind = K_SURF; r->d3dfmt = 21; r->fmt = VK_FORMAT_R8G8B8A8_UNORM; r->sw = SW(I_, I_, I_, I_);
	r->w = w; r->h = h; r->d = 1; r->levels = 1; r->layers = 1; r->bpp_block = 4; r->samples = 1;
	ci.imageType = VK_IMAGE_TYPE_2D; ci.format = r->fmt;
	ci.extent.width = w; ci.extent.height = h; ci.extent.depth = 1;
	ci.mipLevels = 1; ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT; ci.tiling = VK_IMAGE_TILING_OPTIMAL;
	ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
	ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	VKC(vkCreateImage(vd, &ci, 0, &r->img));
	vkGetImageMemoryRequirements(vd, r->img, &rq);
	r->mem = mem_alloc(rq, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
	if (r->mem.block < 0) die("allocating image memory", VK_ERROR_OUT_OF_DEVICE_MEMORY);
	VKC(vkBindImageMemory(vd, r->img, blocks[r->mem.block].mem, r->mem.off));
	r->view = make_view(r, VK_IMAGE_VIEW_TYPE_2D, r->sw, 0, 1, 0, 1, 0);
	r->att = (VkImageView *)calloc(1, sizeof(VkImageView));
	r->lay = VK_IMAGE_LAYOUT_UNDEFINED;
	return r;
}
static void toast_page(Res *bb) {
	XrcAchToast t;
	VkImageBlit b;
	u32 tw, th;
	int x, y, top;
	if (!bb || bb->w < 64 || bb->h < 64 || !xrc_ach_toast(&t)) return;
	if (menu_theme < 0) menu_theme = xrc_theme_ready();
	if (!menu_theme) {
		static unsigned said;
		if (said != t.id) {
			char l2[40];
			const char *ls[2];
			said = t.id;
			snprintf(l2, sizeof l2, "+%.30s", t.title);
			ls[0] = t.head[0] ? "ACHIEVEMENT UNLOCKED" : "QUICK SAVE"; ls[1] = l2;
			xrc_osd_show(ls, 2, t.head[0] ? 5000 : 3000);
		}
		return;
	}
	th = bb->h * 15 / 100;
	if (th < 40) th = 40;
	tw = th * 5;
	if (tw > bb->w * 96 / 100) { tw = bb->w * 96 / 100; th = tw / 5; }
	if (!ach_img || ach_w != tw || ach_h != th) {
		if (ach_img) fx_retire(ach_img);
		free(ach_px);
		ach_w = tw; ach_h = th;
		ach_px = (unsigned *)malloc((size_t)tw * th * 4);
		ach_img = ach_px ? ach_image(tw, th) : 0;
		ach_painted = 0;
		if (!ach_img) return;
	}
	if (ach_painted != t.id) {
		void *p;
		VkDeviceSize off;
		VkBuffer ub;
		VkBufferImageCopy bc;
		xrc_theme_paint_toast(ach_px, (int)tw, (int)th, t.head, t.title, t.desc);
		end_render();
		off = ui_alloc((VkDeviceSize)tw * th * 4, &p, &ub);
		memcpy(p, ach_px, (size_t)tw * th * 4);
		memset(&bc, 0, sizeof bc);
		bc.bufferOffset = off;
		bc.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; bc.imageSubresource.layerCount = 1;
		bc.imageExtent.width = tw; bc.imageExtent.height = th; bc.imageExtent.depth = 1;
		bq_add(ach_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL); IMG_W_XFER(ach_img); bq_go();
		vkCmdCopyBufferToImage(cb, ub, ach_img->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bc);
		ach_painted = t.id;
	}
	top = (int)(bb->h * 3 / 100);
#if defined(__ANDROID__) || defined(XRC_IOS)
	if (xrc_touch_state() >> 31) top = (int)(bb->h * 17 / 100); /* (below the touch controls' top row: LB, L3, OPTIONS, R3, RB) */
#endif
	x = ((int)bb->w - (int)tw) / 2;
	y = (int)((float)(top + (int)th) * t.slide) - (int)th;
	memset(&b, 0, sizeof b);
	b.srcSubresource.aspectMask = b.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	b.srcSubresource.layerCount = b.dstSubresource.layerCount = 1;
	b.srcOffsets[1].x = (int)tw; b.srcOffsets[1].y = (int)th; b.srcOffsets[1].z = 1;
	b.dstOffsets[0].x = x; b.dstOffsets[0].y = y;
	b.dstOffsets[1].x = x + (int)tw; b.dstOffsets[1].y = y + (int)th; b.dstOffsets[1].z = 1;
	if (y + (int)th > 0) blit_draw(ach_img, 0, 0, bb, 0, 0, &b, 1, 3, 0);
}

/* the back buffer into the swapchain image: a copy when it is the same size and format (a blit -- the scaling path --
 * is slow on an AMD GPU: ~0.6 ms more for a 1280x720 one, as the game's own showed) */
static void present_copy(Res *bb, const VkImageBlit *b0, VkImage dst) {
	/* the picture stretched by one pixel more to the right and down (within the window): some systems showed a 1-pixel
	 * line of blue or white along the window's right edge -- a column of the swapchain image the picture did not
	 * cover. XRC_PRESENT_BLEED=0: exactly the rectangle, as before */
	static int bleed = -1;
	VkImageBlit e = *b0;
	const VkImageBlit *b = &e;
	if (bleed < 0) { const char *v = xrc_getenv("XRC_PRESENT_BLEED"); bleed = !(v && !strcmp(v, "0")); }
	if (bleed) { /* (only an axis being scaled: a picture shown 1:1 -- centred, the rest cleared black -- keeps the exact copy) */
		if (e.dstOffsets[1].x - e.dstOffsets[0].x != (int)bb->w && e.dstOffsets[1].x < (int)swap_ext.width) e.dstOffsets[1].x++;
		if (e.dstOffsets[1].y - e.dstOffsets[0].y != (int)bb->h && e.dstOffsets[1].y < (int)swap_ext.height) e.dstOffsets[1].y++;
	}
	if (bb->fmt == swap_fmt && b->dstOffsets[1].x - b->dstOffsets[0].x == (int)bb->w && b->dstOffsets[1].y - b->dstOffsets[0].y == (int)bb->h) {
		VkImageCopy ic;
		memset(&ic, 0, sizeof ic);
		ic.srcSubresource = b->srcSubresource; ic.dstSubresource = b->dstSubresource;
		ic.dstOffset = b->dstOffsets[0];
		ic.extent.width = bb->w; ic.extent.height = bb->h; ic.extent.depth = 1;
		vkCmdCopyImage(cb, bb->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
	} else
		vkCmdBlitImage(cb, bb->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, b, VK_FILTER_LINEAR);
}
#if defined(__ANDROID__) || defined(XRC_IOS)
/* ============================================================================================ touch controls
 * xrc_touch.c's (Android, iOS: LB LT RB RT, L3 "1" OPTIONS "0" R3, the A B X Y diamond, the analog sticks while held) drawn over the back buffer before it is shown: an RGBA image of
 * half its size (premultiplied alpha), made on the CPU when what is held changes, blended over it by blit_draw (prog
 * 3: linear, so its edges stay soft). Nothing while they are hidden (a controller in use, XRC_TOUCH=0). */
static Res *tov;
static u32 *tov_px, tov_w, tov_h;
static unsigned tov_st = ~0u;
static Res *tov_image(u32 w, u32 h) {
	VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	VkMemoryRequirements rq;
	Res *t = (Res *)calloc(1, sizeof *t);
	t->kind = K_SURF; t->d3dfmt = 21; t->fmt = VK_FORMAT_R8G8B8A8_UNORM; t->sw = SW(I_, I_, I_, I_); t->w = w; t->h = h; t->d = 1;
	t->levels = 1; t->layers = 1; t->bpp_block = 4; t->samples = 1;
	ci.imageType = VK_IMAGE_TYPE_2D; ci.format = t->fmt;
	ci.extent.width = w; ci.extent.height = h; ci.extent.depth = 1;
	ci.mipLevels = 1; ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT; ci.tiling = VK_IMAGE_TILING_OPTIMAL;
	ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT; /* (SRC: touch_bars) */
	ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	VKC(vkCreateImage(vd, &ci, 0, &t->img));
	vkGetImageMemoryRequirements(vd, t->img, &rq);
	t->mem = mem_alloc(rq, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
	if (t->mem.block < 0) die("allocating image memory", VK_ERROR_OUT_OF_DEVICE_MEMORY);
	VKC(vkBindImageMemory(vd, t->img, blocks[t->mem.block].mem, t->mem.off));
	t->view = make_view(t, VK_IMAGE_VIEW_TYPE_2D, t->sw, 0, 1, 0, 1, 0);
	t->att = (VkImageView *)calloc(1, sizeof(VkImageView));
	t->lay = VK_IMAGE_LAYOUT_UNDEFINED;
	return t;
}
/* premultiplied RGBA (R in the low byte: R8G8B8A8) over the pixel, at coverage c (0..1) */
static void tov_put(int x, int y, float r, float g, float b, float a, float c) {
	u32 *p, d;
	float k, dr, dg, db, da;
	if (x < 0 || y < 0 || x >= (int)tov_w || y >= (int)tov_h || c <= 0.0f) return;
	if (c > 1.0f) c = 1.0f;
	a *= c; p = &tov_px[y * tov_w + x]; d = *p; k = 1.0f - a;
	dr = (float)(d & 255) / 255.0f; dg = (float)(d >> 8 & 255) / 255.0f; db = (float)(d >> 16 & 255) / 255.0f; da = (float)(d >> 24) / 255.0f;
	dr = r * a + dr * k; dg = g * a + dg * k; db = b * a + db * k; da = a + da * k;
	*p = (u32)(dr * 255.0f + 0.5f) | (u32)(dg * 255.0f + 0.5f) << 8 | (u32)(db * 255.0f + 0.5f) << 16 | (u32)(da * 255.0f + 0.5f) << 24;
}
/* a disc (inner 0) or ring (inner: its hole's radius), edges smoothed over a pixel */
static void tov_disc(float cx, float cy, float rad, float inner, float r, float g, float b, float a) {
	int x, y;
	for (y = (int)(cy - rad - 1); y <= (int)(cy + rad + 1); y++)
		for (x = (int)(cx - rad - 1); x <= (int)(cx + rad + 1); x++) {
			float dx = x + 0.5f - cx, dy = y + 0.5f - cy, d = sqrtf(dx * dx + dy * dy);
			float c = rad + 0.5f - d;
			if (inner > 0.0f && d - inner + 0.5f < c) c = d - inner + 0.5f;
			tov_put(x, y, r, g, b, a, c);
		}
}
/* the labels: KenVector Future (touch_font.h, CC0), rasterized by stb_truetype (public domain) -- smooth, cached per
 * letter and size */
#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "stb_truetype.h"
#include "touch_font.h"
static stbtt_fontinfo tov_font;
static int tov_font_ok = -1;
#define TOV_NGL 64 /* (the Boosters menu's words too) */
static struct { char ch; int px, w, h, xo, yo; unsigned char *bm; } tov_gl[TOV_NGL];
static int tov_gl_next; /* (full: the oldest made again) */
/* letter ch at px pixels high, from the cache (-1: none -- no font, too small, or a blank) */
static int tov_gl_get(char ch, float px) {
	int k;
	if (tov_font_ok < 0) tov_font_ok = stbtt_InitFont(&tov_font, kenvector_future_ttf, stbtt_GetFontOffsetForIndex(kenvector_future_ttf, 0)) != 0;
	if (!tov_font_ok || px < 4) return -1;
	for (k = 0; k < TOV_NGL && tov_gl[k].bm && !(tov_gl[k].ch == ch && tov_gl[k].px == (int)px); k++) {}
	if (k == TOV_NGL) { k = tov_gl_next; tov_gl_next = (tov_gl_next + 1) % TOV_NGL; free(tov_gl[k].bm); tov_gl[k].bm = 0; }
	if (!tov_gl[k].bm) {
		float sc = stbtt_ScaleForPixelHeight(&tov_font, px);
		tov_gl[k].ch = ch; tov_gl[k].px = (int)px;
		tov_gl[k].bm = stbtt_GetCodepointBitmap(&tov_font, sc, sc, ch, &tov_gl[k].w, &tov_gl[k].h, &tov_gl[k].xo, &tov_gl[k].yo);
		if (!tov_gl[k].bm) return -1;
	}
	return k;
}
/* xrc_android.c's waiting screen (xrc_android_wait.h, drawn before there is a renderer): a line of s in font ttf, px
 * pixels high, its left at x and its middle at cy, as coverage (0..255) max'ed into cov (w x h); the line's width back
 * (cov 0: only measured). Its own font object, no cache: not tov_gl (the render thread's) */
float xrc_text_cov(const unsigned char *ttf, unsigned char *cov, int w, int h, float x, float cy, float px, const char *s) {
	stbtt_fontinfo f;
	float sc, pen = x;
	int asc, desc, gap, adv, lsb, i, base;
	if (px < 4) return 0;
	if (!ttf || !stbtt_InitFont(&f, ttf, stbtt_GetFontOffsetForIndex(ttf, 0))) /* (ttf: a font of the system's; else the touch font) */
		if (!stbtt_InitFont(&f, kenvector_future_ttf, stbtt_GetFontOffsetForIndex(kenvector_future_ttf, 0))) return 0;
	sc = stbtt_ScaleForPixelHeight(&f, px);
	stbtt_GetFontVMetrics(&f, &asc, &desc, &gap);
	base = (int)(cy + (float)(asc + desc) * sc * 0.5f + 0.5f);
	for (i = 0; s[i]; i++) {
		unsigned char ch = (unsigned char)s[i];
		if (cov && ch != ' ') {
			int gw, gh, xo, yo, gx, gy;
			unsigned char *bm = stbtt_GetCodepointBitmap(&f, sc, sc, ch, &gw, &gh, &xo, &yo);
			if (bm) {
				for (gy = 0; gy < gh; gy++)
					for (gx = 0; gx < gw; gx++) {
						int X = (int)(pen + 0.5f) + xo + gx, Y = base + yo + gy;
						unsigned char c = bm[gy * gw + gx];
						if (X >= 0 && X < w && Y >= 0 && Y < h && c > cov[(size_t)Y * w + X]) cov[(size_t)Y * w + X] = c;
					}
				stbtt_FreeBitmap(bm, 0);
			}
		}
		stbtt_GetCodepointHMetrics(&f, ch, &adv, &lsb);
		pen += (float)adv * sc;
		if (s[i + 1]) pen += sc * (float)stbtt_GetCodepointKernAdvance(&f, ch, (unsigned char)s[i + 1]);
	}
	return pen - x;
}
/* a rectangle with rounded ends (radius rr), edges smoothed over a pixel; inner > 0: only its outline that wide */
static void tov_rrect(float x0, float y0, float w, float h, float rr, float inner, float r, float g, float b, float a) {
	int x, y;
	float hx = w * 0.5f - rr, hy = h * 0.5f - rr, mx = x0 + w * 0.5f, my = y0 + h * 0.5f;
	for (y = (int)y0 - 1; y <= (int)(y0 + h) + 1; y++)
		for (x = (int)x0 - 1; x <= (int)(x0 + w) + 1; x++) {
			float dx = fabsf(x + 0.5f - mx) - hx, dy = fabsf(y + 0.5f - my) - hy;
			float ox = dx > 0 ? dx : 0, oy = dy > 0 ? dy : 0;
			float d = sqrtf(ox * ox + oy * oy) + fminf(fmaxf(dx, dy), 0.0f) - rr; /* (signed distance to the edge) */
			float c = 0.5f - d;
			if (inner > 0.0f && d + inner + 0.5f < c) c = d + inner + 0.5f;
			tov_put(x, y, r, g, b, a, c);
		}
}
static void tov_glyph(char ch, float cx, float cy, float px, float a) {
	int k = tov_gl_get(ch, px), x, y;
	if (k < 0) return;
	{ /* (the glyph's own box centred on the button) */
		int x0 = (int)(cx - tov_gl[k].w * 0.5f + 0.5f), y0 = (int)(cy - tov_gl[k].h * 0.5f + 0.5f);
		for (y = 0; y < tov_gl[k].h; y++)
			for (x = 0; x < tov_gl[k].w; x++) {
				unsigned char c = tov_gl[k].bm[y * tov_gl[k].w + x];
				if (c) tov_put(x0 + x, y0 + y, 1, 1, 1, a, c / 255.0f);
			}
	}
}
/* a line of text centred at (cx, cy), px high (the classic OPTIONS bar's label: XRC_TOUCH_LAYOUT=classic, as before 2026-12-10) */
static void tov_text(const char *s, float cx, float cy, float px, float a) {
	float sc, w = 0, pen;
	int asc, desc, gap, adv, lsb, i, x, y, base;
	if (tov_font_ok < 0) tov_font_ok = stbtt_InitFont(&tov_font, kenvector_future_ttf, stbtt_GetFontOffsetForIndex(kenvector_future_ttf, 0)) != 0;
	if (!tov_font_ok || px < 4) return;
	sc = stbtt_ScaleForPixelHeight(&tov_font, px);
	stbtt_GetFontVMetrics(&tov_font, &asc, &desc, &gap);
	for (i = 0; s[i]; i++) { stbtt_GetCodepointHMetrics(&tov_font, (unsigned char)s[i], &adv, &lsb); w += (float)adv * sc; }
	pen = cx - w * 0.5f;
	base = (int)(cy + (float)(asc + desc) * sc * 0.5f + 0.5f); /* (the line's middle at cy) */
	for (i = 0; s[i]; i++) {
		int k = s[i] == ' ' ? -1 : tov_gl_get(s[i], px);
		if (k >= 0)
			for (y = 0; y < tov_gl[k].h; y++)
				for (x = 0; x < tov_gl[k].w; x++) {
					unsigned char c = tov_gl[k].bm[y * tov_gl[k].w + x];
					if (c) tov_put((int)(pen + 0.5f) + tov_gl[k].xo + x, base + tov_gl[k].yo + y, 1, 1, 1, a, c / 255.0f);
				}
		stbtt_GetCodepointHMetrics(&tov_font, (unsigned char)s[i], &adv, &lsb);
		pen += (float)adv * sc;
	}
}
/* the controls at (cw x ch window) pixels, the picture at (px0, py0) pw x ph in it -- tov is the window at half size.
 * Each control at its own opacity (the layout editor's) times the one of all (xrc_touch_draw_alpha); the editor open: every control with a dashed-
 * looking outline (seen even faded), the chosen one ringed in gold, and the editor's panel (xrc_touch_edit_panel) */
static void tov_paint(int cw, int ch, int px0, int py0, int pw, int ph, unsigned st) {
	XrcTouchCtl c[XRC_TC_N];
	float k = (float)tov_w / (float)cw, cx, cy, kx, ky, reach = xrc_touch_stick_reach(ch) * k;
	int i, ed = xrc_touch_editing(), sel = xrc_touch_edit_sel();
	(void)px0; (void)py0; (void)pw; (void)ph; /* (2026-12-10: laid out on the window's safe area, not the picture) */
	memset(tov_px, 0, (size_t)tov_w * tov_h * 4);
	if (ed) { /* (the editor: the game's picture dimmed a little, so the controls stand out) */
		u32 n = tov_w * tov_h, q;
		for (q = 0; q < n; q++) tov_px[q] = 0x59000000u; /* (black at 35%, premultiplied) */
	}
	xrc_touch_layout(cw, ch, c);
	for (i = 0; i < XRC_TC_N; i++) { /* (round, translucent grey, a white label -- OPTIONS: three white bars) */
		float x = c[i].x * k, y = c[i].y * k, r = c[i].r * k, am = xrc_touch_draw_alpha(i);
		const char *label = xrc_touch_label(i);
		int held = !ed && ((st >> i) & 1);
		if (r <= 0) continue; /* (classic: LT, RT, L3, R3 not there) */
		if (ed) { /* (its outline whatever its opacity; the chosen one: a gold ring) */
			if (xrc_touch_edit_chosen(i)) tov_disc(x, y, r + fmaxf(3.0f, r * 0.12f), r + fmaxf(1.0f, r * 0.04f), 1.0f, 0.80f, 0.25f, i == sel ? 0.95f : 0.70f); /* (MOVE: GROUP: its whole group) */
			else tov_disc(x, y, r + fmaxf(1.5f, r * 0.05f), r, 1, 1, 1, 0.45f);
		}
		if (xrc_touch_classic()) { /* (XRC_TOUCH_LAYOUT=classic: the look before 2026-12-10 -- dark discs with a white rim, the OPTIONS bar) */
			if (i == XRC_TC_OPT) {
				float bw = 8.0f * r, bh = 2.0f * r, bx = x - bw * 0.5f, by = y - bh * 0.5f;
				tov_rrect(bx, by, bw, bh, bh * 0.5f, 0, 0, 0, 0, 0.30f * am);
				tov_rrect(bx, by, bw, bh, bh * 0.5f, fmaxf(1.0f, bh * 0.07f), 1, 1, 1, 0.55f * am);
				tov_text("OPTIONS", x, y, bh * 0.45f, 0.85f * am);
				continue;
			}
			tov_disc(x, y, r, 0, held ? 1.0f : 0.0f, held ? 1.0f : 0.0f, held ? 1.0f : 0.0f, (held ? 0.40f : 0.28f) * am);
			tov_disc(x, y, r, r - fmaxf(1.5f, r * 0.07f), 1, 1, 1, 0.55f * am);
			if (!label[1]) tov_glyph(label[0], x, y, r * 1.1f, (held ? 1.0f : 0.85f) * am);
			else { tov_glyph(label[0], x - r * 0.33f, y, r * 0.8f, (held ? 1.0f : 0.85f) * am); tov_glyph(label[1], x + r * 0.33f, y, r * 0.8f, (held ? 1.0f : 0.85f) * am); }
			continue;
		}
		tov_disc(x, y, r, 0, held ? 0.85f : 0.50f, held ? 0.85f : 0.50f, held ? 0.85f : 0.50f, (held ? 0.62f : 0.42f) * am);
		tov_disc(x, y, r, r - fmaxf(1.0f, r * 0.05f), 1, 1, 1, 0.30f * am);
		if (!label[0]) { /* (OPTIONS: the in-game menu, xrc_menu.c -- drawn by draw_menu, the controls hidden while it is open) */
			float bw = r * 1.0f, bh = fmaxf(1.0f, r * 0.16f);
			int b;
			for (b = -1; b <= 1; b++) tov_rrect(x - bw * 0.5f, y + (float)b * r * 0.32f - bh * 0.5f, bw, bh, bh * 0.5f, 0, 1, 1, 1, (held ? 1.0f : 0.9f) * am);
		} else if (!label[1]) tov_glyph(label[0], x, y, r * 1.1f, (held ? 1.0f : 0.92f) * am);
		else { /* (two letters, smaller, side by side) */
			tov_glyph(label[0], x - r * 0.33f, y, r * 0.8f, (held ? 1.0f : 0.92f) * am);
			tov_glyph(label[1], x + r * 0.33f, y, r * 0.8f, (held ? 1.0f : 0.92f) * am);
		}
	}
	if (ed) { /* (the editor's panel: what to do, the chosen control's size and opacity, its buttons) */
		XrcTouchRect pn, b[XRC_TE_N];
		char line[96];
		float u, tx;
		xrc_touch_edit_panel(cw, ch, &pn, b);
		u = (float)ch * k;
		tov_rrect(pn.x * k, pn.y * k, pn.w * k, pn.h * k, 0.03f * u, 0, 0.05f, 0.06f, 0.09f, 0.88f);
		tov_rrect(pn.x * k, pn.y * k, pn.w * k, pn.h * k, 0.03f * u, fmaxf(1.0f, 0.003f * u), 1.0f, 0.80f, 0.25f, 0.9f);
		tx = (pn.x + pn.w * 0.5f) * k;
		tov_text("TOUCH LAYOUT", tx, pn.y * k + 0.045f * u, 0.042f * u, 1.0f);
		if (sel >= 0) snprintf(line, sizeof line, "%s   SIZE %d   OPACITY %d", xrc_touch_edit_sel_name(), (int)(xrc_touch_scale(sel) * 100.0f + 0.5f), (int)(xrc_touch_alpha(sel) * 100.0f + 0.5f));
		else { int op = (int)(xrc_touch_opacity() * 100.0f + 0.5f); snprintf(line, sizeof line, "%s   ALL: OPACITY %d.%02dX", xrc_touch_edit_label(XRC_TE_GROUP)[6] == 'G' ? "TAP A GROUP, DRAG IT, PINCH" : "TAP A BUTTON, DRAG IT, PINCH", op / 100, op % 100); }
		tov_text(line, tx, pn.y * k + 0.105f * u, 0.032f * u, 0.92f);
		for (i = 0; i < XRC_TE_N; i++) {
			int dim = sel < 0 && i <= XRC_TE_RESET && i != XRC_TE_OPA_DN && i != XRC_TE_OPA_UP, done = i == XRC_TE_DONE;
			float bx = b[i].x * k, by = b[i].y * k, bw = b[i].w * k, bh = b[i].h * k;
			tov_rrect(bx, by, bw, bh, bh * 0.3f, 0, done ? 0.85f : 0.30f, done ? 0.65f : 0.32f, done ? 0.20f : 0.38f, dim ? 0.35f : 0.9f);
			tov_text(xrc_touch_edit_label(i), bx + bw * 0.5f, by + bh * 0.5f, bh * 0.38f, dim ? 0.4f : 1.0f);
		}
		return; /* (no sticks while editing) */
	}
	for (i = 0; i < 2; i++) /* (the sticks: a ring, its reach, around a white knob) */
		if (xrc_touch_stick(i, &cx, &cy, &kx, &ky)) {
			float am = xrc_touch_draw_alpha(XRC_TC_N);
			tov_disc(cx * k, cy * k, reach, 0, 0, 0, 0, 0.22f * am);
			tov_disc(cx * k, cy * k, reach, reach - fmaxf(1.5f, reach * 0.05f), 1, 1, 1, 0.6f * am);
			tov_disc(kx * k, ky * k, reach * 0.42f, 0, 1, 1, 1, 0.9f * am);
		}
}
/* The controls are laid out on the screen (the window), not only the picture: on a phone wider than 16:9 the picture is
 * pillarboxed and LB, RB, "E" and "M" sit in the bars. tov is the whole window at half size; its part over the picture is
 * blended over the back buffer here (touch_overlay), its parts over the bars copied into the swap chain image after the
 * picture (touch_bars: the bars are cleared black, and the image is premultiplied -- over black, a copy is the blend). */
static int tov_px0, tov_py0, tov_pw, tov_ph; /* (the picture in the window, as last painted) */
static void touch_overlay(Res *bb) {
	if (xrc_touch_state() >> 31) xrc_touch_tick(xrc_now_us());
	unsigned st = xrc_touch_state(), ver = xrc_touch_version();
	u32 w, h, cw = swap_ext.width, ch = swap_ext.height;
	int px0, py0, pw, ph;
	VkImageBlit b;
	if (!(st >> 31) || xrc_menu_is_open() || !xrc_touch_visible() || !bb || bb->w < 64 || bb->h < 64 || cw < 64 || ch < 64) return; /* (the in-game menu open: none) */
	xrc_view_rect((int)cw, (int)ch, (int)bb->w, (int)bb->h, &px0, &py0, &pw, &ph);
	if (pw <= 0 || ph <= 0) return;
	w = cw / 2; h = ch / 2;
	end_render();
	if (!tov || tov_w != w || tov_h != h) {
		if (tov) fx_retire(tov);
		free(tov_px);
		tov_w = w; tov_h = h;
		tov_px = (u32 *)malloc((size_t)w * h * 4);
		tov = tov_px ? tov_image(w, h) : 0;
		tov_st = ~0u;
		if (!tov) return;
	}
	if (px0 != tov_px0 || py0 != tov_py0 || pw != tov_pw || ph != tov_ph) { tov_px0 = px0; tov_py0 = py0; tov_pw = pw; tov_ph = ph; tov_st = ~0u; }
	{ /* (the Boosters menu open: a new boosters' note -- a row's state changed -- paints it again too) */
		static unsigned osd_was;
		unsigned og = xrc_osd_gen();
		if ((st >> 30 & 1) && og != osd_was && !(og & 1u)) tov_st = ~0u;
		osd_was = og;
	}
	if (ver != tov_st) { /* (what is held or where a stick is changed: painted and uploaded again) */
		void *p;
		VkDeviceSize off;
		VkBuffer ub;
		VkBufferImageCopy bc;
		tov_st = ver;
		tov_paint((int)cw, (int)ch, px0, py0, pw, ph, st);
		off = ui_alloc((VkDeviceSize)w * h * 4, &p, &ub);
		memcpy(p, tov_px, (size_t)w * h * 4);
		memset(&bc, 0, sizeof bc);
		bc.bufferOffset = off;
		bc.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; bc.imageSubresource.layerCount = 1;
		bc.imageExtent.width = w; bc.imageExtent.height = h; bc.imageExtent.depth = 1;
		bq_add(tov, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL); IMG_W_XFER(tov); bq_go();
		vkCmdCopyBufferToImage(cb, ub, tov->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bc);
	}
	memset(&b, 0, sizeof b);
	b.srcOffsets[0].x = px0 / 2; b.srcOffsets[0].y = py0 / 2;
	b.srcOffsets[1].x = (px0 + pw) / 2; b.srcOffsets[1].y = (py0 + ph) / 2; b.srcOffsets[1].z = 1;
	b.dstOffsets[1].x = (int)bb->w; b.dstOffsets[1].y = (int)bb->h; b.dstOffsets[1].z = 1;
	if (!blit_draw(tov, 0, 0, bb, 0, 0, &b, 1, 3, 0)) {
		static int said;
		if (!said++) LOG("xrc: vulkan: the touch controls cannot be drawn over this back buffer\n");
	}
}
/* the controls' parts over the black bars into the swap chain image dst (TRANSFER_DST), after the picture */
static void touch_bars(VkImage dst) {
	VkImageBlit b[4];
	int n = 0, k, cw = (int)swap_ext.width, ch = (int)swap_ext.height;
	if (!tov || !(xrc_touch_state() >> 31) || xrc_menu_is_open() || !xrc_touch_visible() || tov_pw <= 0 || tov_ph <= 0 || (int)tov_w != cw / 2 || (int)tov_h != ch / 2) return;
	memset(b, 0, sizeof b);
#define TB(sx0, sy0, sx1, sy1) do { if ((sx1) > (sx0) && (sy1) > (sy0)) { \
		b[n].srcOffsets[0].x = (sx0) / 2; b[n].srcOffsets[0].y = (sy0) / 2; b[n].srcOffsets[1].x = (sx1) / 2; b[n].srcOffsets[1].y = (sy1) / 2; \
		b[n].dstOffsets[0].x = (sx0); b[n].dstOffsets[0].y = (sy0); b[n].dstOffsets[1].x = (sx1); b[n].dstOffsets[1].y = (sy1); \
		if (b[n].srcOffsets[1].x > b[n].srcOffsets[0].x && b[n].srcOffsets[1].y > b[n].srcOffsets[0].y) n++; } } while (0)
	TB(0, 0, tov_px0, ch);                          /* (left bar) */
	TB(tov_px0 + tov_pw, 0, cw, ch);                /* (right) */
	TB(tov_px0, 0, tov_px0 + tov_pw, tov_py0);      /* (top) */
	TB(tov_px0, tov_py0 + tov_ph, tov_px0 + tov_pw, ch); /* (bottom) */
#undef TB
	if (!n) return;
	for (k = 0; k < n; k++) {
		b[k].srcSubresource.aspectMask = b[k].dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		b[k].srcSubresource.layerCount = b[k].dstSubresource.layerCount = 1;
		b[k].srcOffsets[1].z = b[k].dstOffsets[1].z = 1;
	}
	bq_add(tov, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL); IMG_R_XFER(tov); bq_go();
	vkCmdBlitImage(cb, tov->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, (u32)n, b, VK_FILTER_LINEAR);
}
#endif
/* ---------------------------------------------------------------------------------- the warm-up ("PREPARING GRAPHICS")
 * (2026-12-21) A fully cold start -- no pipeline cache of this driver and GPU (vk_pipelines.bin) -- with the pipeline list
 * on (its own file and / or the built-in seed): whenever the game has just made shaders whose listed pipelines (and their
 * translations) are now queued, at least WU_MIN of them, the game is held at the frame's end while the builders make them
 * -- frames are still presented, the game's last picture with a box over it: PREPARING GRAPHICS, a bar, a percentage
 * (only once a hold has lasted WU_SHOW_MS: a short one shows nothing). The draws after it then find their pipelines made
 * instead of being skipped. Not while a movie plays (its sound would run ahead); each hold at most WU_MAX_MS. The window
 * stays live (be_present pumps its events; closing it quits); the GIL is let go between frames. Only in the first
 * WU_WINDOW_MS after the first frame (the start: later bursts -- a battle's first -- are short and their pipelines
 * mostly made before they are drawn; a hold there would only pause the game). XRC_VK_WARMUP=0: never held; =1: also on
 * a warm start; =2: also after the start. Tools builds: XRC_VK_WARMUP_MIN_MS=N, each hold at least N ms (to see it). */
/* Live Auto resolution (2026-12-21): with Auto, a window resized after the start -- dragged, maximized, full screen and
 * back -- has the game draw at the new size (no longer the picture scaled): once the window's inside has kept one size
 * for 0.4 s and no movie is playing, this gives that size (Auto's limits: no wider than 48:9, no taller than square, even,
 * at least 320 x 200) to hle_d3d9.c, which has the game make its render targets again at it (the device lost and Reset,
 * as the game does after Alt+Tab in full screen). Not with Internal Resolution (the game's size then is not the
 * window's) nor XRC_LIVE_RES=0. Polled at each Present (the game thread); cw x ch: the back buffer's size now. */
static int live_pending; /* (Auto chosen in the in-game menu: the window measured now, resized or not) */
int xrc_live_res_poll(unsigned cw, unsigned ch, unsigned *nw, unsigned *nh) {
	static int pw, ph, off = -1, pending;
	static unsigned seen_gen;
	static unsigned long long since;
	extern unsigned xrc_swap_gen; /* (one more at each swap chain made: the window resized by the OS -- be_present -- or a Reset) */
	extern volatile unsigned long long xrc_movie_frame_us;
	unsigned long long now, mv;
	int w, h;
	if (off < 0) { const char *e = xrc_getenv("XRC_LIVE_RES"); off = e && *e == '0'; }
	if (!auto_live || off || up_on() || !window) return 0;
	/* only after a resize: nothing done on the frames between (no size read); then until that size is settled */
	if (xrc_swap_gen != seen_gen) { seen_gen = xrc_swap_gen; pending = 1; }
	if (__atomic_exchange_n(&live_pending, 0, __ATOMIC_ACQ_REL)) pending = 1;
	if (!pending) return 0;
	plat_size(&w, &h);
	if (w <= 0 || h <= 0) { pw = ph = 0; return 0; } /* (minimized) */
	if (h > w) h = w;
	if ((long long)w * 9 > (long long)h * 48) w = (int)((long long)h * 48 / 9);
	w &= ~1; h &= ~1;
	if (w < 320 || h < 200 || w > 16384 || h > 16384 || ((unsigned)w == cw && (unsigned)h == ch)) { pw = ph = pending = 0; return 0; }
	now = xrc_now_us();
	if (w != pw || h != ph) { pw = w; ph = h; since = now; return 0; }
	mv = __atomic_load_n(&xrc_movie_frame_us, __ATOMIC_ACQUIRE);
	if (now - since < 400000ull || (mv && now - mv < 500000ull)) return 0;
	pw = ph = pending = 0; /* (asked once a resize: a game that does not change -- XIII-2 at 1280 x 720 -- is not asked again each frame) */
	*nw = (unsigned)w; *nh = (unsigned)h;
	return 1;
}
/* The in-game menu's ASPECT RATIO / RESOLUTION (xrc_menu.c, hle_d3d9.c xrc_res_ask), on the game's side here:
 * xrc_vk_res_live: 1 -- a size can be changed while the game runs: a computer, a window, no upscaler (its libraries and the game's
 *   smaller size are set up once), not XRC_LIVE_RES=0;
 * xrc_vk_res_auto: Auto on (the window measured again) or off, at once; -1: is it on;
 * xrc_vk_res_window: the window's size for a new resolution -- as a start with it gives (not full screen, nor maximized) */
int xrc_vk_res_live(void) {
#if defined(__ANDROID__) || defined(XRC_IOS)
	return 0; /* (phones: at the next start -- the change while running is only tested on computers) */
#endif
	static int off = -1;
	const char *f = xrc_getenv("XRC_FSR"), *d = xrc_getenv("XRC_DLSS");
	if (off < 0) { const char *e = xrc_getenv("XRC_LIVE_RES"); off = e && *e == '0'; }
	return !off && window && !up_on() && !(f && atoi(f) > 0) && !(d && atoi(d) > 0);
}
int xrc_vk_res_auto(int on) {
	if (on >= 0) {
		__atomic_store_n(&auto_live, on, __ATOMIC_RELEASE);
		if (on) __atomic_store_n(&live_pending, 1, __ATOMIC_RELEASE);
	}
	return __atomic_load_n(&auto_live, __ATOMIC_ACQUIRE);
}
/* is there room for a back buffer of w x h instead of w0 x h0: what this process has of the GPU's own memory, and what the
 * larger targets take, within the heap. RES_BPP, the bytes a pixel of the back buffer: about 55 measured without MSAA
 * (640x360 -> 5760x3240, Windows), here 120 for MSAA's samples and what else runs on the GPU. A phone's or an integrated
 * GPU's is the system's memory, whatever part of it is called the GPU's: half of all its heaps at most */
#define RES_BPP 120ull
int xrc_vk_res_room(unsigned w0, unsigned h0, unsigned w, unsigned h) {
	unsigned long long used = 0, heap = 0, px0 = (unsigned long long)w0 * h0, px = (unsigned long long)w * h, more;
	int k, own = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
	u32 i, hi = 0;
	for (i = 0; !own && i < memprops.memoryHeapCount; i++) heap += memprops.memoryHeaps[i].size / 2;
	for (i = 0; own && i < memprops.memoryHeapCount; i++) if ((memprops.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && memprops.memoryHeaps[i].size > heap) { heap = memprops.memoryHeaps[i].size; hi = i; }
	for (k = 0; k < nblocks; k++) if (blocks[k].type < memprops.memoryTypeCount && (!own || memprops.memoryTypes[blocks[k].type].heapIndex == hi)) used += blocks[k].size;
	if (w > props.limits.maxImageDimension2D || h > props.limits.maxImageDimension2D) return 0;
	if (px <= px0 || !heap) return 1;
	more = (px - px0) * RES_BPP;
	xrc_log("xrc: resolution: %ux%u needs about %llu MB more; %llu of %llu MB in use\n", w, h, more >> 20, used >> 20, heap >> 20);
	return used + more <= heap / 10 * 9;
}
static unsigned long long res_win; /* (w << 32 | h, for be_present) */
void xrc_vk_res_window(unsigned w, unsigned h) { __atomic_store_n(&res_win, __atomic_load_n(&auto_live, __ATOMIC_ACQUIRE) ? 0ull : (unsigned long long)w << 32 | h, __ATOMIC_RELEASE); }
static int res_trim; /* (the old size's empty memory blocks given back at the next present) */
void xrc_vk_res_settled(void) { __atomic_store_n(&res_trim, 1, __ATOMIC_RELEASE); }
static void res_window_poll(void) {
	unsigned long long v = __atomic_exchange_n(&res_win, 0ull, __ATOMIC_ACQ_REL);
	if (__atomic_exchange_n(&res_trim, 0, __ATOMIC_ACQ_REL)) mem_trim();
	if (!v || !window) return;
#ifdef XRC_RES_SDL
	auto_res = 0;
	if (sdl_fs || (SDL_GetWindowFlags_ && (SDL_GetWindowFlags_(window) & 0x80u /* SDL_WINDOW_MAXIMIZED */))) return;
#endif
	plat_resize((int)(v >> 32), (int)(v & 0xffffffffu));
}
#define WU_MIN 24
#define WU_SHOW_MS 120.0
#define WU_MAX_MS 60000.0
#define WU_WINDOW_MS 120000.0 /* (only this long after the first frame: the start -- later bursts are short, a hold there only a pause) */
static int wu_cold;       /* (vkCreatePipelineCache: no cache loaded) */
static int wu_in;         /* (a hold running: be_present's frames are the warm-up's) */
static double wu_t0;      /* (the hold's start) */
static long wu_peak;      /* (the most work outstanding in this hold) */
static int wu_pct;        /* (shown, never going back) */
static long wu_backlog(void) {
	long tr = (long)(st_sent - st_used - st_wasted);
	return (long)pj_pending + (tr > 0 ? tr : 0);
}
/* the box, centred, over the picture in the swap chain image (TRANSFER_DST): its title, a bar (the Boosters' cells,
 * quarters), the percentage */
static void draw_warmup(VkImage img) {
	static char bar[24], pct[16];
	const char *lines[3];
	u32 colors[3];
	int scale, cells = 18, k, q, bw, bh;
	if (!wu_in || now_ms() - wu_t0 < WU_SHOW_MS || !ft_fmt_ok()) return;
	q = wu_pct * cells * 4 / 100; /* (quarter cells filled) */
	for (k = 0; k < cells; k++) { int f = q - k * 4; bar[k] = (char)(0x10 + (f >= 4 ? 4 : f > 0 ? f : 0)); }
	bar[cells] = 0;
	snprintf(pct, sizeof pct, "       %3d%%", wu_pct);
	lines[0] = "PREPARING GRAPHICS"; lines[1] = bar; lines[2] = pct;
	colors[0] = 0xffffffffu; colors[1] = ft_rgb(120, 190, 255); colors[2] = ft_rgb(200, 200, 200);
	scale = (int)swap_ext.height / 270;
	if (scale < 1) scale = 1;
	bw = (cells * 6 + 3) * scale; bh = (3 * 9 + 2) * scale;
	while (scale > 1 && bw > (int)swap_ext.width - 8) { scale--; bw = (cells * 6 + 3) * scale; bh = (3 * 9 + 2) * scale; }
	barrier(); /* (after the copy into the same image) */
	ft_box(img, ((int)swap_ext.width - bw) / 2, ((int)swap_ext.height - bh) / 2, scale, lines, colors, 3);
}
static void be_present(void);
/* (be_present's end: the frame's translations taken, their listed pipelines queued) held while there is enough to make */
static void wu_hold(void) {
	static int on = -1;
	static double first, min_ms;
	extern volatile unsigned long long xrc_movie_frame_us;
	unsigned long long mv;
	long b, made0;
	int frames = 0;
	if (wu_in) return;
	if (on < 0) {
		const char *e = xrc_getenv("XRC_VK_WARMUP");
		on = e ? atoi(e) : 1; /* (1: on a cold start; 2 ("1" said outright): every start; 3 ("2"): every start, the whole run) */
		if (e && on >= 1) on++;
		if (on == 1 && !wu_cold) on = 0;
		first = now_ms();
#ifndef XRC_NO_TOOLS
		if ((e = xrc_getenv("XRC_VK_WARMUP_MIN_MS"))) min_ms = atof(e);
#endif
		if (on && (pl_on <= 0 || pj_threads() <= 0)) on = 0;
	}
	if (!on || (on < 3 && now_ms() - first > WU_WINDOW_MS)) return;
	pj_collect();
	if ((b = wu_backlog()) < WU_MIN) return;
	mv = __atomic_load_n(&xrc_movie_frame_us, __ATOMIC_ACQUIRE);
	{ unsigned long long xrc_now_us(void); if (mv && xrc_now_us() - mv < 500000ull) return; } /* (a movie playing) */
	wu_in = 1; wu_t0 = now_ms(); wu_peak = b; wu_pct = 0;
	made0 = (long)pl_warmed;
	while ((b > 0 || now_ms() - wu_t0 < min_ms) && now_ms() - wu_t0 < WU_MAX_MS) {
		double t0 = now_ms();
		int p;
		if (b > wu_peak) wu_peak = b;
		p = (int)(100 - b * 100 / wu_peak);
		if (min_ms > 0 && b == 0) p = (int)((now_ms() - wu_t0) * 100 / min_ms); /* (a test's long hold: the bar moves anyway) */
		if (p > wu_pct) wu_pct = p > 99 ? 99 : p;
		be_present(); /* (a frame of the game's last picture, the box over it; the translations taken, their pipelines queued) */
		frames++;
		if (now_ms() - t0 < 8.0) xrc_sleep(8); /* (no vsync to wait for: not a busy loop -- xrc_sleep lets the GIL go meanwhile) */
		pj_collect();
		b = wu_backlog();
	}
	wu_in = 0;
	xrc_log("xrc: vulkan: warm-up (PREPARING GRAPHICS): the game held %.0f ms, %d frames, while %ld pipelines and translations were made (%ld listed ones queued meanwhile)%s\n",
	        now_ms() - wu_t0, frames, wu_peak, (long)pl_warmed - made0, b > 0 ? "; given up, still making" : "");
}
static void fz_read(Res *r);
static void be_present(void) {
	static u32 bb_from; /* (the surface shown instead of the back buffer, its copy not made) */
	rec_set(0); /* (until begin_frame at its end: the GIL is let go for the swap chain) */
	ph_frame(); /* (vk_photo.h: the free camera's vote and pose -- for the next frame's draws) */
#ifndef XRC_NO_TOOLS
	load_log();
#endif
#ifdef __ANDROID__
	xrc_android_frame();
#endif
	Obj *bbo = obj_of(dev.backbuf);
	u32 f, l, img = 0;
	Res *bb = bbo ? surface_image(bbo, &f, &l) : 0;
	VkResult r;
	int hidden;
	end_render();
	{ /* a held-back copy into the back buffer: with DISCARD (its contents undefined after Present) the copy's source is
	   * shown instead and the copy dropped; else it is made (see be_stretch_rect) */
		int k, got = 0;
		for (k = 0; k < npend; k++)
			if (pend[k].d == bb) {
				PCopy c = pend[k];
				got = 1;
				pend[k] = pend[--npend];
				/* (LIGHTNING RETURNS asks for D3DSWAPEFFECT_COPY, the back buffer kept -- and copies its whole picture into
				 * it every frame all the same: once that was seen 120 times in a row, unread, not made either) */
				if (dev.pp[6] == 1) { clears_flush(c.s); bb = c.s; }
				else if (bb->cp_dead >= 120 && !bb->cp_never && !(bb->fz_watch | bb->fz_stale) && cp_dead_on()) { clears_flush(c.s); bb->fz_stale = 255; bb_from = c.a[0]; bb = c.s; }
				else { stretch_do(c.a, 0); if (!(bb->fz_watch | bb->fz_stale)) bb->fz_watch = 255; }
				break;
			}
		if (!got && bb && bb->fz_stale == 255) { /* (shown without a new copy after all: from its source, and copied from here on) */
			Obj *fo = bb_from ? obj_of(bb_from) : 0;
			Res *fr = fo ? surface_image(fo, &f, &l) : 0;
			fz_read(bb);
			if (fr && !fr->depth && fr->samples == 1 && fr->w == bb->w && fr->h == bb->h) { clears_flush(fr); bb = fr; }
		}
	}
	hud_rt = hud_next; hud_next = 0; /* (FXAA: what next frame's HUD is drawn into -- see fxaa_copy) */
	if (up_on()) { /* (XRC_INTERNAL_RES: the back buffer's stand-in made; the HUD's copied back into the game's surface) */
		Obj *ho = hud_rt ? obj_of(hud_rt) : 0;
		u32 hf = 0, hl = 0;
		Res *hg = ho ? surface_game(ho, &hf, &hl) : 0;
		up_present(bbo, hg && !hf && !hl && ho->parent ? hg : 0); /* (only a texture's surface: one the game can sample) */
	}
	clears_flush(bb);
	Res *bb_game = bb; /* (the game's own back buffer, or its stand-in -- bb from here on the picture shown) */
	/* (bb from here on the picture shown: Brightness / Contrast / Saturation drawn into an image of its own first,
	 * pic_adjust; the F1 page and the touch controls over that, unadjusted) */
	if (bb) bb = pic_adjust(bb, 0);
	if (bb) menu_page(bb); /* (the options page in the game's own look, in the picture -- the box draws later when it is not) */
#if defined(__ANDROID__) || defined(XRC_IOS)
	touch_overlay(bb);
#endif
	if (bb) toast_page(bb); /* (an achievement's pop-up, xrc_ach.c: no Steam here) */
#ifndef XRC_NO_TOOLS
	dbg_present(bb);
#endif
#ifndef XRC_NO_TOOLS
	hdr_debug(bb); /* (XRC_HDR_DEBUG: what HDR expands, over the back buffer) */
	taa_trace_frame();
#endif
	maybe_shot(bb);
	res_window_poll();
	pump_events();
	if (bb_game) { const Res *vb = bb_game->upof ? bb_game->upof : bb_game; xrc_view_w = (int)vb->w; xrc_view_h = (int)vb->h; } /* (the input side's mapping: xrc_view_map -- the game's size, a stand-in's too) */
#ifdef __ANDROID__
	wl_check(); /* (the window gone, or a new one: xrc_vk_window_lost / _new) */
#endif
	if (__atomic_exchange_n(&surf_lost, 0, __ATOMIC_ACQ_REL) && surface) { /* (VK_ERROR_SURFACE_LOST_KHR: a new surface and swap chain) */
		xrc_log("xrc: vulkan: the window's surface was lost: made anew\n");
		surface_drop();
		if (!surface_make()) xrc_log("xrc: vulkan: no new surface: frames not presented\n");
	}
	if (surface && swapchain && __atomic_load_n(&swap_ok, __ATOMIC_ACQUIRE)) {
		/* the window resized (it is resizable): a swap chain of the new size -- not every driver
		 * reports the old one out of date. The game's picture stays its size, scaled to fit (below) */
		int w, h;
		plat_size(&w, &h);
		if (w > 0 && h > 0 && (w != swap_plat_w || h != swap_plat_h)) __atomic_store_n(&swap_ok, 0, __ATOMIC_RELEASE);
	}
	{ /* minimized: the frame drawn but not presented (the game goes on: no image to wait for, no swap chain remade
	   * each frame); shown again: the frame limiter watches the queue a while (ovr_game.c xrc_swap_shown) */
		static int was;
		hidden = surface && plat_hidden();
		if (hidden != was) {
			extern unsigned xrc_swap_shown;
			was = hidden;
			if (!hidden) xrc_swap_shown++;
			fprintf(stderr, "xrc: vulkan: the window %s\n", hidden ? "minimized: frames not presented" : "shown again");
		}
	}
	{ /* the frame limiter's vsync pacing (ovr_game.c): the display's refresh rate (once a second), and whether the display
	   * paces the frames -- FIFO waits for the vertical blank, present wait keeps the queue to a frame */
		static double hz_at;
		double t = now_ms();
		if (!hz_at || t - hz_at > 1000.0) {
			int hz = plat_refresh_hz();
			hz_at = t;
			if (hz != xrc_display_hz) xrc_log("xrc: vulkan: the display at %d Hz\n", hz);
			xrc_display_hz = hz;
		}
		/* (present wait keeps one frame queued; without it -- the AMD Windows driver -- a swap chain of 3 images at most
		 * does the same: the acquire waits until frame N-1 is on the screen, the moment present wait waits for) */
		xrc_vk_vsync = surface && swapchain && swap_fifo && !swap_fg && (vkWaitForPresentKHR_ || (nswap >= 2 && nswap <= 3)) && !hidden && __atomic_load_n(&swap_ok, __ATOMIC_ACQUIRE);
		if (xrc_vk_vsync && bb) xrc_vk_vsync_frames++;
		xrc_vk_present_wait = vkWaitForPresentKHR_ != 0;
	}
	if (surface && !hidden && !__atomic_load_n(&swap_ok, __ATOMIC_ACQUIRE)) { cs_drain(); vkDeviceWaitIdle(vd); make_swapchain(); }
	if (!swapchain || !bb || !swap_ok || hidden) {
#ifndef XRC_NO_TOOLS
		submit_presents = 1;
#endif
		submit_frame(0, VK_NULL_HANDLE);
	} else if (cs_on) { /* (the render thread acquires and presents: the swap chain image is a placeholder here) */
		static unsigned long long prev;
		VkImage si = CS_SWAP_IMG;
		VkImageBlit b;
		end_render();
		cs_acquire(swapchain, F->acquired);
		swap_barrier(si, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
		memset(&b, 0, sizeof b);
		b.srcSubresource.aspectMask = b.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		b.srcSubresource.layerCount = b.dstSubresource.layerCount = 1;
		b.srcOffsets[1].x = (int)bb->w; b.srcOffsets[1].y = (int)bb->h; b.srcOffsets[1].z = 1;
		{
			int x, y, w, h;
			xrc_view_rect((int)swap_ext.width, (int)swap_ext.height, (int)bb->w, (int)bb->h, &x, &y, &w, &h);
			VkClearColorValue black;
			VkImageSubresourceRange sr = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
			memset(&black, 0, sizeof black);
			if (w != (int)swap_ext.width || h != (int)swap_ext.height) { vkCmdClearColorImage(cb, si, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &sr); bars_cleared(); }
			b.dstOffsets[0].x = x; b.dstOffsets[0].y = y;
			b.dstOffsets[1].x = x + w; b.dstOffsets[1].y = y + h; b.dstOffsets[1].z = 1;
		}
		{ Res *pb = hdr_pass(bb, 0); /* (XRC_HDR: the HDR picture -- bb itself without HDR) */
		  bq_add(pb, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL); IMG_R_XFER(pb); bq_go();
		  present_copy(pb, &b, si); }
#if defined(__ANDROID__) || defined(XRC_IOS)
		touch_bars(si);
#endif
#ifndef XRC_NO_TOOLS
		draw_frame_time(si);
#endif
		draw_osd(si);
		draw_menu(si);
		draw_warmup(si);
		swap_barrier(si, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
#ifndef XRC_NO_TOOLS
		submit_presents = 1;
#endif
		submit_frame(1, CS_SWAP_DONE);
		cs_present(queue, swapchain);
		/* at most a frame ahead of the render thread: the previous frame's submit must be done */
		{
			double t0 = now_ms();
			cs_wait(prev);
			{ double d_ = now_ms() - t0; present_ms += d_; blk_ms += d_; xrc_present_block_us += (unsigned long long)(d_ * 1000.0); }
			HC(present, now_ms() - t0);
		}
		prev = F->serial;
	} else {
		VkImageBlit b;
		end_render();
		{
			double t0 = now_ms();
			extern unsigned long long xrc_acquire_wait_us;
			sp_wait(); /* (the swap chain: the last present done) */
			int tsp = xrc_ts_push(XS_PRESENT);
			xrc_gil_release();
			r = swap_acquire(swapchain, F->acquired, &img);
			xrc_acquire_wait_us += (unsigned long long)((now_ms() - t0) * 1000.0); /* (the frame limiter: vblank lock) */
			xrc_gil_acquire();
			xrc_ts_pop(tsp);
			{ double d_ = now_ms() - t0; present_ms += d_; blk_ms += d_; xrc_present_block_us += (unsigned long long)(d_ * 1000.0); }
			HC(present, now_ms() - t0);
		}
		if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
			/* no image (F->acquired not signalled): the frame submitted without waiting for it, and not presented */
			if (r == VK_ERROR_DEVICE_LOST) dev_lost("vkAcquireNextImageKHR");
			submit_frame(0, VK_NULL_HANDLE);
			if (r == VK_ERROR_OUT_OF_DATE_KHR) { vkDeviceWaitIdle(vd); make_swapchain(); }
			else if (r == VK_ERROR_SURFACE_LOST_KHR) __atomic_store_n(&surf_lost, 1, __ATOMIC_RELEASE); /* (the next Present: anew) */
			else if (r < 0) { /* (anything else: the swap chain made anew at the next Present) */
				static int said;
				if (said++ < 8) xrc_log("xrc: vulkan: vkAcquireNextImageKHR: %d: the swap chain made anew\n", (int)r);
				__atomic_store_n(&swap_ok, 0, __ATOMIC_RELEASE);
			}
			fi = (fi + 1) % NFRAMES;
			frame_no++;
			begin_frame();
			return;
		}
		swap_barrier(swap_img[img], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
		memset(&b, 0, sizeof b);
		b.srcSubresource.aspectMask = b.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		b.srcSubresource.layerCount = b.dstSubresource.layerCount = 1;
		b.srcOffsets[1].x = (int)bb->w; b.srcOffsets[1].y = (int)bb->h; b.srcOffsets[1].z = 1;
		{ /* the back buffer scaled to fit, its aspect kept (XRC_STRETCH=1: to fill the window -- xrc_view_rect) */
			int x, y, w, h;
			xrc_view_rect((int)swap_ext.width, (int)swap_ext.height, (int)bb->w, (int)bb->h, &x, &y, &w, &h);
			VkClearColorValue black;
			VkImageSubresourceRange sr = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
			memset(&black, 0, sizeof black);
			if (w != (int)swap_ext.width || h != (int)swap_ext.height) { vkCmdClearColorImage(cb, swap_img[img], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &sr); bars_cleared(); }
			b.dstOffsets[0].x = x; b.dstOffsets[0].y = y;
			b.dstOffsets[1].x = x + w; b.dstOffsets[1].y = y + h; b.dstOffsets[1].z = 1;
		}
		{ Res *pb = hdr_pass(bb, 0); /* (XRC_HDR: the HDR picture -- bb itself without HDR) */
		  bq_add(pb, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL); IMG_R_XFER(pb); bq_go();
		  present_copy(pb, &b, swap_img[img]); }
#if defined(__ANDROID__) || defined(XRC_IOS)
		touch_bars(swap_img[img]);
#endif
#ifndef XRC_NO_TOOLS
		draw_frame_time(swap_img[img]);
#endif
		draw_osd(swap_img[img]);
		draw_menu(swap_img[img]);
		draw_warmup(swap_img[img]);
		swap_barrier(swap_img[img], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
#ifndef XRC_NO_TOOLS
		submit_presents = 1;
#endif
		if (sp_start()) {
			sp_handoff = 1;
			submit_frame(1, swap_done[img]);
			sp_handoff = 0;
			sp_.img = img;
			sp_.id = PW_ON ? pw_last + 1 : 0;
			pthread_mutex_lock(&sp_.m);
			sp_.busy = 1;
			pthread_cond_signal(&sp_.c);
			pthread_mutex_unlock(&sp_.m);
		} else {
		submit_frame(1, swap_done[img]);
#ifndef XRC_NO_TOOLS
		if (dbg_gpu_wait) vkDeviceWaitIdle(vd); /* (debug "gpuwait") */
#endif
		{
			VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
			pi.waitSemaphoreCount = 1; pi.pWaitSemaphores = &swap_done[img];
			VkPresentIdKHR pid = {VK_STRUCTURE_TYPE_PRESENT_ID_KHR};
			uint64_t id = pw_last + 1;
			pi.swapchainCount = 1; pi.pSwapchains = &swapchain; pi.pImageIndices = &img;
			if (PW_ON) { pid.swapchainCount = 1; pid.pPresentIds = &id; pi.pNext = &pid; }
			double t0 = now_ms();
			int tsp = xrc_ts_push(XS_PRESENT);
			xrc_gil_release();
			pthread_mutex_lock(&q_mu);
			r = vkQueuePresentKHR(queue, &pi);
			pthread_mutex_unlock(&q_mu);
			win_presented(r);
			if (PW_ON && (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR)) {
				pw_last = id;
				/* (the frame before on the screen; a time limit: a window the display does not show -- covered,
				 * another desktop -- may never complete one) */
				if (id - 1 >= pw_first) vkWaitForPresentKHR_(vd, swapchain, id - 1, 40000000ull);
			}
			xrc_gil_acquire();
			xrc_ts_pop(tsp);
			{ double d_ = now_ms() - t0; present_ms += d_; blk_ms += d_; xrc_present_block_us += (unsigned long long)(d_ * 1000.0); }
			HC(present, now_ms() - t0);
			if (SWAP_REMAKE(r)) { vkDeviceWaitIdle(vd); make_swapchain(); }
			else if (r != VK_SUBOPTIMAL_KHR) present_error(r);
		}
		}
	}
#ifndef XRC_NO_TOOLS
	prof_slot_frame[fi] = frame_no; /* (the frame whose GPU time this slot's timestamps hold: xrc_prof_gpu) */
	if (hitch_ms || xrc_prof_on) {
		extern unsigned long long xrc_frame_wait_us;
		unsigned long long xrc_main_gil_wait_us(void);
		static unsigned long long lw0, gw0;
		static double cpu0;
		double t = now_ms(), cpu = h_thread_cpu_ms();
		hcur.cpu = cpu0 ? cpu - cpu0 : 0;
		cpu0 = cpu;
		{ unsigned long long xrc_now_us(void); hcur.t_end = xrc_now_us(); }
		unsigned long long lw = xrc_frame_wait_us, gw = xrc_main_gil_wait_us();
		hcur.limit = (double)(lw - lw0) / 1000.0; hcur.gil = (double)(gw - gw0) / 1000.0;
		{ void xrc_main_waits_take(double *, unsigned *, double *, const char **, unsigned *, unsigned *); xrc_main_waits_take(&hcur.mw, &hcur.mw_n, &hcur.mw_long, &hcur.mw_what, &hcur.mw_h, &hcur.mw_tmo); }
		lw0 = lw; gw0 = gw;
		hcur.interval = h_last_present ? t - h_last_present : 0;
		hcur.frame = frame_no;
		hcur.valid = h_last_present != 0;
		h_last_present = t;
		if (xrc_prof_on && hcur.valid)
			xrc_prof_frame_info(frame_no, hcur.t_end, hcur.interval, hcur.cpu, hcur.draw, hcur.submit, hcur.present, hcur.fwait, hcur.limit, hcur.gil, hcur.flush, hcur.alloc);
		hitch[fi] = hcur;
		memset(&hcur, 0, sizeof hcur);
	}
#endif
	fi = (fi + 1) % NFRAMES;
	frame_no++;
	begin_frame();
	pj_flush();
	pc_maybe_save();
	wu_hold(); /* (a cold start: the listed pipelines just queued made first -- the warm-up, above) */
	if (vlog && frame_no % 600 == 0) {
		fprintf(stderr, "xrc: vulkan: %u pipelines (%u made by the builder, %u with vertex formats substituted), %u samplers, %llu draws skipped (%llu waiting for their pipeline; %llu waited for instead, %.0f ms in all); per frame: %.2f ms GPU, %.2f ms waiting for the GPU, %.2f ms in acquire+present, %.2f ms in draws, %.0f KB uploaded, %.1f renderings (%.2f Mpx), %.1f layout changes, %.2f renderings split for one, %.1f barriers\n",
		        pcount, n_pipe_async, n_pipe_sub, nsamp, nskipped, n_pipe_waits, n_pipe_waited, xrc_pw_total_ms, gpu_ms / 600, wait_ms / 600, present_ms / 600, draw_ms / 600, up_bytes / 600 / 1024, n_renders / 600, n_px / 600 / 1e6,
		        n_relayout / 600, n_split / 600, n_bar / 600);
		wait_ms = draw_ms = up_bytes = n_renders = n_px = gpu_ms = present_ms = n_relayout = n_split = n_bar = 0;
		fprintf(stderr, "xrc: vulkan: per frame: %.1f constant blocks reused, %.1f redundant state calls dropped, %.2f ms on the submit thread\n", n_ureuse / 600.0, stc_saved / 600.0, sp_ms / 600);
		if (st_sent) fprintf(stderr, "xrc: vulkan: shaders translated ahead: %llu sent, %llu taken, %llu not used\n", st_sent, st_used, st_wasted);
		n_ureuse = 0; stc_saved = 0; sp_ms = 0;
		if (pl_on > 0) fprintf(stderr, "xrc: vulkan: pipeline list: %u known, %llu recorded this run, %llu made ahead (%llu not for this GPU)\n", npl, pl_recorded, pl_warmed, pl_unusable);
		if (n_fx_seg) fprintf(stderr, "xrc: vulkan: per frame: %.1f effect draws at half resolution in %.2f runs\n", n_fx / 600, n_fx_seg / 600);
		n_fx = n_fx_seg = 0;
		fprintf(stderr, "xrc: vulkan: per frame: %.1f color loads skipped, %.1f depth stores skipped (%.0f reads of a depth not stored); %u draw shapes measured%s; %.1f held-back copies never made; %.1f passes merged (%.0f merged targets read)\n",
		        n_lskip / 600, n_zskip / 600, n_zlost, cov_used, cvpool ? "" : " (no precise occlusion queries: no color load skipped)", n_cdrop / 600, n_fused / 600, n_fmiss);
		n_lskip = n_zskip = n_cdrop = n_fused = 0;
	}
}

static void be_locked(Obj *o, u32 face, u32 level, u32 off, u32 size) {
	Res *r = res_of(o);
	if (!r || o->kind == K_VS || o->kind == K_PS) return;
	if (r->is_buf) {
		u32 hi = size && size <= r->size && off <= r->size - size ? off + size : r->size; /* (a range past the end, or wrapping: to the end) */
		if (off > r->size) off = r->size;
		if (r->lock_frame != frame_no) { r->lock_frame = frame_no; if (++r->lock_frames >= 8 && !r->hot) { r->hot = 1; LOG("xrc: vulkan: buffer %x (%u bytes) is streamed from now on\n", o->guest, o->size); } }
		if (r->dhi <= r->dlo) { r->dlo = off; r->dhi = hi; }
		else { if (off < r->dlo) r->dlo = off; if (hi > r->dhi) r->dhi = hi; }
		if (!size) r->dlo = 0;
		return;
	}
	if (face < 6 && level < 32) r->dirty[face] |= 1u << level;
}
static void be_release(Obj *o) {
	void *h = o->host;
	u32 k;
	if (o->pre) { ((STJob *)o->pre)->cancel = 1; o->pre = 0; } /* (its translation being made ahead: not used) */
	for (k = 0; k < 4; k++) if (cur_rt[k] == o->guest) { end_render(); cur_rt[k] = 0; }
	if (cur_ds == o->guest) { end_render(); cur_ds = 0; }
	o->host = 0;
	if (!h) return;
	if (o->kind == K_VS || o->kind == K_PS) { Shader *s = (Shader *)h; pl_shader_gone(s); shader_mods_drop(s); free(s); return; } /* (the modules: with the last copy) */
	if (o->kind == K_DECL || o->kind == K_QUERY || o->kind == K_SB || o->kind == K_DEV) return;
	clears_forget((Res *)h);
	{ /* still in use by the frames in flight: destroyed when this frame is next begun (all the frames before it are then done) */
		Frame *fr = F;
		if (fr->ndead == fr->capdead) { fr->capdead = fr->capdead ? fr->capdead * 2 : 64; fr->dead = (Res **)realloc(fr->dead, fr->capdead * sizeof(Res *)); }
		fr->dead[fr->ndead++] = (Res *)h;
	}
}
static void be_reset(void) {
	end_render();
	memset(cur_rt, 0, sizeof cur_rt);
	cur_ds = 0;
}

/* Full-size copies (StretchRect of a whole surface into another of its size and format, the game's way of passing
 * whole frames around) are held back (pend[]), and made only when something needs them -- a draw sampling the copy or
 * rendering into either surface, a clear of either, a lock, ... -- or not at all:
 *   - a copy whose destination is overwritten by another full copy before anything read it is dropped;
 *   - a copy out of a held-back copy's destination is made from that copy's source instead;
 *   - one into the back buffer is not made: with the swap effect DISCARD (the game's: the back buffer's contents
 *     undefined after Present) Present shows its source (be_present).
 * Per frame the game copies its finished image into a surface (then made through FXAA), draws the HUD over it, and
 * copies that to the back buffer, and copies it once more into one the next frame overwrites first: two full-screen
 * copies less. XRC_VK_COPY_DEFER=0 (or the older XRC_VK_BB_DEFER=0): none held back. */
/* (making one can end a rendering, whose render_go settles others -- pend_at_render: a loop over pend[] checks k < npend
 * after each make) */
static void pend_make(int k) { PCopy c; if (k < 0 || k >= npend) return; c = pend[k]; pend[k] = pend[--npend]; stretch_do(c.a, 0); }
static void pend_flush(void) { while (npend) pend_make(npend - 1); }
/* (2026-12-25) A held-back copy whose source is about to change, and whose destination nothing has read before its next whole
 * overwrite for 120 copies in a row (Res.cp_dead, by fz_watch CP_WATCH -- the games copy their scene for refractions that
 * mostly are not there): not made (1). Its destination then holds an old picture (fz_stale CP_WATCH): a draw that samples
 * it after all is skipped (w_draw: cp_skip) and its copies are made from then on. XRC_VK_COPY_DEAD=0: always made. */
#define CP_WATCH 255
#ifndef XRC_NO_TOOLS
#define CPT(...) do { static int t_ = -1; if (t_ < 0) t_ = xrc_tool_env("XRC_VK_COPY_LOG") != 0; if (t_) fprintf(stderr, __VA_ARGS__); } while (0)
#else
#define CPT(...) ((void)0)
#endif
static u32 n_cdead, n_cpst;
static int cp_dead_on(void) { static int on = -1; if (on < 0) on = !(xrc_getenv("XRC_VK_COPY_DEAD") && !atoi(xrc_getenv("XRC_VK_COPY_DEAD"))); return on; }
static int cp_dead(int k) {
	Res *d = pend[k].d;
	Obj *o = obj_of(pend[k].a[2]);
	if (!cp_dead_on() || pend[k].a[2] == dev.backbuf || (hud_rt && pend[k].a[2] == hud_rt) || !o || d->fz_watch || d->fz_stale) return 0;
	CPT("xrc: copy: frame %llu -> %p: source to change; dead %u never %u\n", (unsigned long long)frame_no, (void *)d, d->cp_dead, d->cp_never);
	if (d->cp_dead < 120 || d->cp_never) { d->fz_watch = CP_WATCH; return 0; }
	alias_forget(d);
	d->fz_stale = CP_WATCH; n_cpst++; n_cdead++;
	pend[k] = pend[--npend];
	return 1;
}
/* the held-back copies into or out of r made (the effects' composite writes it outside a rendering of it) */
static void fx_pend_settle(Res *r) {
	int k;
	for (k = npend - 1; k >= 0; k--) if (k < npend && (pend[k].s == r || pend[k].d == r)) { alias_forget(pend[k].d); pend_make(k); }
}
static int is_image(Obj *o) { return o->kind == K_TEX || o->kind == K_CUBE || o->kind == K_VTEX || o->kind == K_SURF || o->kind == K_VOL; }
/* a whole-surface copy: its source and destination images, else 0 */
static int full_copy(const u32 *a, Res **rs, Res **rd) {
	Obj *so = obj_of(a[0]), *dso = obj_of(a[2]);
	u32 sf, sl, df, dl;
	VkOffset3D o1[2], o2[2];
	Res *s, *d;
	if (!so || !dso || !(s = surface_image(so, &sf, &sl)) || !(d = surface_image(dso, &df, &dl))) return 0;
	if (s == d || s->depth || d->depth || s->samples > 1 || d->samples > 1 || sf || sl || df || dl || !raw_copy_ok(s, d) || s->w != d->w || s->h != d->h ||
	    s->layers != 1 || d->layers != 1 || s->levels != 1 || d->levels != 1)
		return 0;
	rect_of(a[1], s->w, s->h, o1); rect_of(a[3], d->w, d->h, o2);
	if (o1[0].x || o1[0].y || o1[1].x != (int)s->w || o1[1].y != (int)s->h || memcmp(o1, o2, sizeof o1)) return 0;
	*rs = s; *rd = d;
	return 1;
}
static void be_stretch_rect(const u32 *a) {
	u32 a2[5];
	Res *s = 0, *d = 0;
	int full, k;
	if (defer_on < 0)
		defer_on = !(xrc_getenv("XRC_VK_COPY_DEFER") && !atoi(xrc_getenv("XRC_VK_COPY_DEFER"))) && !(xrc_getenv("XRC_VK_BB_DEFER") && !atoi(xrc_getenv("XRC_VK_BB_DEFER")));
	if (a[2] == dev.backbuf) hud_next = a[0]; /* (FXAA: see fxaa_copy) */
	memcpy(a2, a, sizeof a2);
	full = defer_on && !DBG_OFF(DBG_COPIES) && full_copy(a, &s, &d);
	for (k = npend - 1; k >= 0; k--) {
		Res *ps, *pd;
		if (k >= npend) continue;
		ps = pend[k].s; pd = pend[k].d;
		if (full && d == pd && s != pd) { pend[k] = pend[--npend]; continue; } /* (overwritten before any use: dropped) */
		if (full && s == pd && d != ps) { a2[0] = pend[k].a[0]; a2[1] = pend[k].a[1]; s = ps; continue; } /* (from its source) */
		if (s == pd || d == ps || d == pd || (!full && 1)) {
			/* (any other StretchRect: the held-back copies it may touch made first -- not knowing its images, all) */
			if (full) pend_make(k); else { pend_flush(); break; }
		}
	}
	if (npend == NPEND) pend_make(0);
	stretch_do(a2, full);
}
/* a draw or clear: the held-back copies made that it reads (sampling a destination) or writes (into a source or a
 * destination) */
static int pend_bound(Res *r, int tex) {
	u32 k, f, l;
	Obj *o;
	for (k = 0; k < 4; k++) if ((o = dev_rt(k)) && surface_image(o, &f, &l) == r) return 1;
	if ((o = dev_ds()) && surface_image(o, &f, &l) == r) return 1;
	if (tex) for (k = 0; k < 20; k++) if ((o = dev_tex(k)) && o->host && res_of(o) == r) return 1;
	return 0;
}
/* Sampled from the source (XRC_VK_COPY_ALIAS=0: off): a draw that samples a held-back copy's destination, without drawing
 * into either image, samples its source instead -- the same contents, as the copy is still held back (anything writing
 * the source makes it first) -- and the copy stays held back. A draw into its destination settles it when its rendering
 * begins (pend_at_render): a rendering that does not load the destination (it clears it, or its first draw covers it:
 * the color loads skipped) drops the copy, any other makes it then. In the game's frame: its finished 3D image copied
 * into a texture that one post pass samples, which a later full-screen pass overwrites -- the copy is never made. */
static int alias_on = -1;
static int pend_tex(Res *r) {
	u32 k;
	Obj *o;
	for (k = 0; k < 20; k++) if ((o = dev_tex(k)) && o->host && res_of(o) == r) return 1;
	return 0;
}
/* a copy whose source is a target of this draw can wait for the rendering's begin (pend_at_render: exchanged, made or left
 * out there), unless that rendering is already open. Not a clear's (tex 0): it can be held back itself, and would then come
 * before the copy */
static int cswap_on(void);
static int pend_wait(void) { return cswap_on() && !(in_render && xrc_memeq(cur_rt, dev.rt, sizeof cur_rt) && cur_ds == dev.ds); }
static void pend_use(int tex) {
	int k;
	if (alias_on < 0) alias_on = !(xrc_getenv("XRC_VK_COPY_ALIAS") && !atoi(xrc_getenv("XRC_VK_COPY_ALIAS")));
	nalias = 0;
	for (k = npend - 1; k >= 0; k--) {
		int d_att, d_tex;
		if (k >= npend) continue;
		d_att = pend_bound(pend[k].d, 0); d_tex = tex && pend_tex(pend[k].d);
		if (pend_bound(pend[k].s, 0) || (!d_att && !d_tex)) { if (pend_bound(pend[k].s, 0) && (d_att || d_tex || (!(tex && pend_wait()) && !cp_dead(k)))) pend_make(k); continue; }
		if (!tex || !alias_on || DBG_OFF(DBG_COPIES) || (d_att && d_tex)) { pend_make(k); continue; }
		if (d_tex && nalias < 4) { alias_d[nalias] = pend[k].d; alias_s[nalias] = pend[k].s; nalias++; continue; }
		if (!d_att) pend_make(k); /* (d_att alone: settled when its rendering begins) */
	}
}
/* a rendering about to begin (render_go: none begun on the GPU, so copies can be recorded): the held-back copies of its
 * attachments -- into a source: made; into a destination it loads: made; one it does not load: dropped */
static int fu_copy_swap(Obj *so, Obj *dso, Res *s, Res *d);
static u32 n_cswap;
static int cswap_on(void) { static int on = -1; if (on < 0) on = !(xrc_getenv("XRC_VK_COPY_SWAP") && !atoi(xrc_getenv("XRC_VK_COPY_SWAP"))); return on; }
/* a copy whose source this rendering overwrites wholly (its colors not loaded): the images exchanged, the rendering into
 * what was the destination's -- LIGHTNING RETURNS: its scene kept for refractions, its FXAA drawn over it. 1: done */
static int pend_swap(int k) {
	Res *s = pend[k].s, *d = pend[k].d;
	int i;
	u32 j, at = ~0u;
	if (!cswap_on() || in_fx || pend[k].a[0] == dev.backbuf || pend[k].a[2] == dev.backbuf) return 0;
	for (j = 0; j < r_ri.colorAttachmentCount; j++) { if (r_res[j] == d) return 0; if (r_res[j] == s) { if (at != ~0u) return 0; at = j; } }
	if (at == ~0u || r_ca[at].loadOp == VK_ATTACHMENT_LOAD_OP_LOAD || r_fl[at][0] || r_fl[at][1] || r_ri.renderArea.offset.x || r_ri.renderArea.offset.y ||
	    r_ri.renderArea.extent.width != s->w || r_ri.renderArea.extent.height != s->h || (r_ri.pDepthAttachment && (r_dres == s || r_dres == d))) return 0;
	for (i = 0; i < npend; i++) if (i != k && (pend[i].s == s || pend[i].d == s || pend[i].s == d || pend[i].d == d)) return 0;
	for (i = 0; i < nalias; i++) if (alias_d[i] == s || alias_d[i] == d || alias_s[i] == s || alias_s[i] == d) return 0;
	if (!fu_copy_swap(obj_of(pend[k].a[0]), obj_of(pend[k].a[2]), s, d)) return 0;
	r_res[at] = d; r_ca[at].imageView = attach_view(d, 0, 0);
	pend[k] = pend[--npend];
	n_cswap++;
	return 1;
}
static void pend_at_render(void) {
	int k;
	u32 j;
	for (k = npend - 1; k >= 0; k--) {
		int mk = 0, drop = 0, ms = 0;
		for (j = 0; j < r_ri.colorAttachmentCount; j++) {
			if (r_res[j] == pend[k].s) ms = 1;
			if (r_res[j] == pend[k].d) { /* (dropped only when the rendering covers all of it: outside its area the copy shows) */
				if (r_ca[j].loadOp == VK_ATTACHMENT_LOAD_OP_LOAD || r_fl[j][0] || r_fl[j][1] || r_ri.renderArea.extent.width != pend[k].d->w ||
				    r_ri.renderArea.extent.height != pend[k].d->h) mk = 1;
				else drop = 1;
			}
		}
		if (r_ri.pDepthAttachment && (r_dres == pend[k].s || r_dres == pend[k].d)) mk = 1;
		for (j = 0; j < (u32)nalias; j++) if (alias_d[j] == pend[k].d) mk |= ms; /* (this draw samples it) */
		if (ms && !mk && !drop && cp_dead(k)) continue;
		if (ms && !mk && !drop && pend_swap(k)) continue;
		mk |= ms;
		if (mk || drop) alias_forget(pend[k].d);
		if (mk) {
			PCopy c = pend[k];
			VkImageCopy ic;
			pend[k] = pend[--npend];
			memset(&ic, 0, sizeof ic);
			ic.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; ic.srcSubresource.layerCount = 1;
			ic.dstSubresource = ic.srcSubresource;
			ic.extent.width = c.s->w; ic.extent.height = c.s->h; ic.extent.depth = 1;
			PP_OP(0);
			if (copy_draw(c.s, c.d)) continue; /* (nothing of the draw about to begin is bound yet) */
			VkImageLayout sl = c.s->lay; /* (the source's layout as the draw about to begin set it: sampled, perhaps) */
			bq_add(c.s, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL); bq_add(c.d, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
			IMG_R_XFER(c.s); IMG_W_XFER(c.d); bq_go();
			vkCmdCopyImage(cb, c.s->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, c.d->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
			/* back to it: the draw's textures were made ready before this, and its descriptors say SHADER_READ_ONLY -- left in
			 * TRANSFER_SRC, the draw sampled an image in another layout (NVIDIA does not mind; AMD's compressed images do).
			 * (The attachments get theirs again in render_go, after this.) */
			if (sl == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL && c.s != c.d) {
				bq_add(c.s, sl);
				img_access(c.s, 0, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
				bq_go();
			}
		} else if (drop) { pend[k] = pend[--npend]; n_cdrop++; }
	}
}
/* ============================================================================================ passes merged */
/* OFF by default since 2026-11-22 (XRC_VK_MERGE=1: on). Chapter 8 battles merged the bloom composite and color grading
 * (pixel shaders 313 + 316) every frame and the picture went white, magenta at the vignetted edges, for the whole battle;
 * F5 (merge off) fixed it. The splice itself was checked word by word and is right (a's c#/s#/r# moved past b's, the 8-bit
 * rounding, b's texld from s0 a mov); the merged draw ran on normal inputs (3D image mean 0.18, bloom near black) and
 * wrote white -- cause not found. Known flaw besides: a draw whose pipeline is still being made is skipped (pipeline_for
 * waiting) and the merge swaps the two images anyway. In FF13 this pair is the only one sm3_fuse accepts, so the saving
 * was one 1280x720 pass a frame in battles.
 * Two full-screen passes, the second sampling the first's output at its own pixel, as one:
 * the game's bloom composite (its 3D image and the bloom levels into a surface) and color grading (that surface through
 * a color table, into another), each a full-screen quad.
 *   - A draw that could be the first (one A8R8G8B8 target fully covered: no depth, blending, alpha test, scissor) is
 *     held back with the state it was made with (fz_hold); anything but the next draw makes it (fz_replay).
 *   - The next draw is the second when it samples the held one's target, from one interpolant, at exactly its texel
 *     centers, with the same vertex positions (both draws' vertex shaders run here on their vertices: sm3_vs_eval), the
 *     first's inputs the same values in it. The two pixel shaders are spliced into one (sm3_fuse: the first's output
 *     rounded to 8 bits, as its target kept it), drawn into the first's target with both draws' textures and
 *     constants, and the two targets' images swapped: the second's surface has the result; the first's has what the
 *     second's had -- not what the game drew into it.
 *   - So the first's target must be overwritten before anything reads it (the game's: next frame's copy of its 3D
 *     image into it): a pair is merged after 3 frames of it seen so (fz_watch), and never again once something read
 *     it (fz_stale: that frame wrong) -- as the depth stores skipped.
 * One full-screen pass (its writes and reads of 1280x720 pixels) less per frame. */
#define FZ_LO offsetof(Dev, rt)
#define FZ_HI offsetof(Dev, xf)
#define DEVR(d) ((char *)(d) + FZ_LO)
static Dev fz_dev, fz_save; /* (only [FZ_LO, FZ_HI): the draw state) */
static int fz_on = -1, fz_held, fz_method;
static u32 fz_a[4], fz_up, fz_ps_mem, fz_ps_n;
static Shader *fz_ps;
static Res *fz_rt;
typedef struct { u32 ps1, ps2, rt1, dead; u8 banned; u32 zs; Shader *fused; Sm3Fuse m; } FzShape;
#define NFZ 32
static FzShape fzs[NFZ];
static int nfzs;
static void fz_ban(int k, const char *why) {
	if (!fzs[k].banned) LOG("xrc: vulkan: passes (pixel shaders %u, %u) not merged: %s\n", fzs[k].ps1, fzs[k].ps2, why);
	fzs[k].banned = 1;
}
static void fu_read(Res *r);
static void fu_write(Res *r);
static void fz_read(Res *r) {
	if (r->fz_watch == 255) { CPT("xrc: copy: frame %llu %p read (dead %u)\n", (unsigned long long)frame_no, (void *)r, r->cp_dead); r->fz_watch = 0; r->cp_dead = 0; }
	if (r->fz_stale == 255) { r->fz_stale = 0; r->cp_never = 1; r->cp_dead = 0; n_fmiss++; xrc_log("xrc: vulkan: a copy taken for not needed (%ux%u) is read after all: made always from here on\n", r->w, r->h); }
	if (r->fz_watch >= 128 || r->fz_stale >= 128) { fu_read(r); return; }
	if (r->fz_watch) { fz_ban(r->fz_watch - 1, "the first one's target is read later"); r->fz_watch = 0; }
	if (r->fz_stale) { fz_ban(r->fz_stale - 1, "the first one's target was read after a merge (that frame wrong)"); n_fmiss++; r->fz_stale = 0; }
}
static void fz_write(Res *r) {
	if (r->fz_watch == 255) { r->fz_watch = 0; if (r->cp_dead < 200) r->cp_dead++; CPT("xrc: copy: frame %llu %p overwritten unread (dead %u)\n", (unsigned long long)frame_no, (void *)r, r->cp_dead); }
	if (r->fz_stale == 255) r->fz_stale = 0;
	if (r->fz_watch >= 128 || r->fz_stale >= 128) { fu_write(r); return; } if (r->fz_watch) { fzs[r->fz_watch - 1].dead++; r->fz_watch = 0; } r->fz_stale = 0;
}
#define FZR(r) do { Res *fzr_ = (r); if (fzr_ && (fzr_->fz_watch | fzr_->fz_stale)) fz_read(fzr_); } while (0)
static void draw_plain(int method, const u32 *a) { if (npend) pend_use(1); be_draw(method, a); nalias = 0; }
/* one A8R8G8B8 target, all of it in the viewport; no depth, blending, alpha test, scissor, clip planes */
static int fz_plain(const Dev *D, Res **rt) {
	Obj *o = obj_of(D->rt[0]);
	u32 f, l;
	Res *r;
	if (!o || D->rt[1] || D->rt[2] || D->rt[3] || D->ds) return 0;
	if (D->rs[27] || D->rs[15] || (D->rs[168] & 0xf) != 0xf || D->rs[194] || D->rs[174] || D->rs[152]) return 0;
	if (!(r = surface_image(o, &f, &l)) || f || l || r->levels != 1 || r->layers != 1 || r->samples != 1 || r->d3dfmt != 21 || r->depth) return 0;
	if (D->vp[0] || D->vp[1] || D->vp[2] != r->w || D->vp[3] != r->h) return 0;
	*rt = r;
	return 1;
}
static int fz_quad(int method, const u32 *a) {
	u32 nv = vcount(a[0], method == 0 ? a[2] : a[1]);
	return (method == 0 || method == 2) && ((nv == 4 && (a[0] == 5 || a[0] == 6)) || (nv == 6 && a[0] == 4));
}
static int fz_hold(int method, const u32 *a) {
	Obj *pso;
	Shader *ps;
	Res *rt;
	u32 k;
	if (fz_on < 0) fz_on = xrc_getenv("XRC_VK_MERGE") && atoi(xrc_getenv("XRC_VK_MERGE")); /* (off by default: see above) */
	if (!fz_on || DBG_OFF(DBG_MERGE) || !fz_quad(method, a) || !dev_vs() || !dev_decl()) return 0;
	if (!(pso = dev_ps()) || !(ps = shader_of(pso)) || ps->fz_no) return 0;
	if (ps->fz_held > 120 && !ps->fz_fused) { ps->fz_no = 1; return 0; }
	if (ps->info.kills || ps->info.writes_depth || !fz_plain(&dev, &rt)) return 0;
	for (k = 0; k < 20; k++) { Obj *t = dev_tex(k); if (t && t->host && res_of(t) == rt) return 0; }
	memcpy(fz_a, a, (method == 0 ? 3 : 4) * sizeof(u32));
	if (method == 2) {
		u32 n = vcount(a[0], a[1]) * a[3];
		if (n > 4096) return 0;
		if (!fz_up) fz_up = xrc_alloc(4096, 16);
		memcpy(xrc_mem + fz_up, xrc_mem + a[2], n); /* (the game's is on its stack: gone by the time the draw is made) */
		fz_a[2] = fz_up;
	}
	memcpy(DEVR(&fz_dev), DEVR(&dev), FZ_HI - FZ_LO);
	fz_method = method; fz_ps = ps; fz_ps_mem = pso->mem; fz_ps_n = pso->size / 4; fz_rt = rt;
	fz_held = 1;
	ps->fz_held++;
	return 1;
}
static void fz_replay(void) {
	if (!fz_held) return;
	fz_held = 0;
	memcpy(DEVR(&fz_save), DEVR(&dev), FZ_HI - FZ_LO);
	memcpy(DEVR(&dev), DEVR(&fz_dev), FZ_HI - FZ_LO);
	draw_plain(fz_method, fz_a);
	memcpy(DEVR(&dev), DEVR(&fz_save), FZ_HI - FZ_LO);
}
/* the vertices: the vertex shader run on each */
typedef struct { const Dev *D; int method; const u32 *a; u32 vi; } FzV;
static int fz_in(void *ud, int usage, int index, float v[4]) {
	FzV *q = (FzV *)ud;
	Obj *decl = obj_of(q->D->decl);
	u32 nel, e;
	v[0] = v[1] = v[2] = v[3] = 0.0f; /* (not in the declaration: zeros, as the draw has) */
	if (!decl) return 0;
	nel = decl->size ? decl->size - 1 : 0;
	for (e = 0; e < nel; e++) {
		u32 p = decl->mem + 8 * e, st, off, ty, addr, j;
		if (M8(p + 6) != (u32)usage || M8(p + 7) != (u32)index || M8(p + 4) > 16) continue;
		st = M16(p); off = M16(p + 2); ty = M8(p + 4);
		if (ty > 3 || st >= 16) return 0; /* (a stream number past the 16: the Dev's stream table read out of bounds) */
		if (q->method == 2) { if (st) return 0; addr = q->a[2] + q->vi * q->a[3] + off; }
		else {
			Obj *vb = obj_of(q->D->stream[st][0]);
			if (!vb || !vb->mem) return 0;
			addr = vb->mem + q->D->stream[st][1] + (q->a[1] + q->vi) * q->D->stream[st][2] + off;
		}
		v[3] = 1.0f;
		for (j = 0; j <= ty; j++) { u32 b = M32(addr + 4 * j); memcpy(&v[j], &b, 4); }
		return 1;
	}
	return 1;
}
typedef struct { u32 nv; float o[6][12][4]; u8 ou[12], oi[12]; u32 omask; } FzGeo;
static int fz_geo(const Dev *D, int method, const u32 *a, FzGeo *g) {
	Obj *vso = obj_of(D->vs);
	u32 v;
	memset(g, 0, sizeof *g);
	g->nv = vcount(a[0], method == 0 ? a[2] : a[1]);
	if (!vso || !vso->mem || g->nv > 6) return 0;
	for (v = 0; v < g->nv; v++) {
		FzV q;
		q.D = D; q.method = method; q.a = a; q.vi = v;
		if (!sm3_vs_eval((const u32 *)(xrc_mem + vso->mem), vso->size / 4, D->vsf, fz_in, &q, g->o[v], g->ou, g->oi, &g->omask)) return 0;
	}
	return 1;
}
static const float *fz_out(const FzGeo *g, u32 v, int usage, int index) {
	u32 k;
	for (k = 0; k < 12; k++) if ((g->omask >> k & 1) && g->ou[k] == usage && g->oi[k] == index) return g->o[v][k];
	return 0;
}
/* 1: a draw's triangles surely leave a corner, a side's middle or the middle of a w x h target free (0: they cover them, or not known) */
static int cov_misses(int method, const u32 *a, u32 w, u32 h) {
	FzGeo g;
	float x[6], y[6], ex = 2.0f / (float)w, ey = 2.0f / (float)h;
	u32 v, k, np, i;
	if (method != 0 && method != 2) return 0;
	np = method == 0 ? a[2] : a[1];
	if (a[0] < 4 || a[0] > 6 || !np || vcount(a[0], np) > 6 || !fz_geo(&dev, method, a, &g)) return 0;
	for (v = 0; v < g.nv; v++) {
		const float *p = fz_out(&g, v, 0, 0);
		if (!p || !(p[3] > 1e-6f)) return 0;
		x[v] = p[0] / p[3]; y[v] = p[1] / p[3];
	}
	for (i = 0; i < 9; i++) { /* (pixel i's center: 2 i / w - 1; a pixel and a half of tolerance) */
		float px = (float)(i % 3) * (1.0f - 0.5f * ex) - 1.0f, py = 1.0f - (float)(i / 3) * (1.0f - 0.5f * ey);
		int in = 0;
		for (k = 0; k < np && !in; k++) {
			u32 t[3] = {a[0] == 4 ? 3 * k : a[0] == 5 ? k : 0, a[0] == 4 ? 3 * k + 1 : k + 1, a[0] == 4 ? 3 * k + 2 : k + 2}, e;
			float lo = 0, hi = 0;
			for (e = 0; e < 3; e++) {
				u32 m = t[e], n = t[(e + 1) % 3];
				float dx = x[n] - x[m], dy = y[n] - y[m], c = dx * (py - y[m]) - dy * (px - x[m]), tol = 1.5f * (fabsf(dx) * ey + fabsf(dy) * ex);
				if (c < -tol) lo = 1;
				if (c > tol) hi = 1;
			}
			in = !(lo && hi);
		}
		if (!in) return 1;
	}
	return 0;
}
static int fz_near(float a, float b, float tol) { float d = a - b; return d <= tol && d >= -tol; }
/* the second draw's checks (0: why) */
static const char *fz_check(int method, const u32 *a, const FzShape *sh, const Res *rt) {
	FzGeo g1, g2;
	u32 v, k;
	float minx = 1e30f, maxx = -1e30f, miny = 1e30f, maxy = -1e30f, W = (float)rt->w, H = (float)rt->h;
	int tris[2][3], corner[6];
	if (a[0] != fz_a[0] || method != fz_method) return "another primitive type";
	if (!fz_geo(&fz_dev, fz_method, fz_a, &g1) || !fz_geo(&dev, method, a, &g2)) return "a vertex shader or vertex format not evaluated";
	if (g1.nv != g2.nv) return "another vertex count";
	for (v = 0; v < g2.nv; v++) {
		const float *p1 = fz_out(&g1, v, 0, 0), *p2 = fz_out(&g2, v, 0, 0), *tc = fz_out(&g2, v, sh->m.tc_usage, sh->m.tc_index);
		float x, y;
		if (!p1 || !p2 || !tc) return "no position or texture coordinate";
		for (k = 0; k < 4; k++) if (!fz_near(p1[k], p2[k], 1e-6f * (1.0f + fabsf(p2[k])))) return "other vertex positions";
		if (!fz_near(p2[3], fz_out(&g2, 0, 0, 0)[3], 1e-6f) || p2[3] <= 0.0f) return "not a flat quad";
		x = p2[0] / p2[3]; y = p2[1] / p2[3];
		/* (D3D9: pixel i's center at x = 2i/W - 1; texel i's at u = (i + 0.5) / W) */
		if (!fz_near(tc[0], (x + 1.0f) * 0.5f + 0.5f / W, 1e-3f / W) || !fz_near(tc[1], (1.0f - y) * 0.5f + 0.5f / H, 1e-3f / H)) return "not sampled at the texel centers";
		for (k = 0; k < sh->m.n_in; k++) {
			const float *i1 = fz_out(&g1, v, sh->m.in_usage[k], sh->m.in_index[k]), *i2 = fz_out(&g2, v, sh->m.in_usage[k], sh->m.in_index[k]);
			u32 j;
			if (!i1 || !i2) return "an input of the first not made";
			for (j = 0; j < 4; j++) if (!fz_near(i1[j], i2[j], 1e-6f * (1.0f + fabsf(i2[j])))) return "an input of the first another value";
		}
		if (x < minx) minx = x;
		if (x > maxx) maxx = x;
		if (y < miny) miny = y;
		if (y > maxy) maxy = y;
	}
	if (!(minx <= -1.0f + 1e-5f && maxx > 1.0f - 2.0f / W + 1e-5f && maxy >= 1.0f - 1e-5f && miny < -1.0f + 2.0f / H - 1e-5f)) return "not all pixels";
	for (v = 0; v < g2.nv; v++) { /* the corners: the two triangles the two halves of the rectangle */
		const float *p = fz_out(&g2, v, 0, 0);
		float x = p[0] / p[3], y = p[1] / p[3];
		int cx = fz_near(x, maxx, 1e-6f) ? 1 : fz_near(x, minx, 1e-6f) ? 0 : -1, cy = fz_near(y, maxy, 1e-6f) ? 1 : fz_near(y, miny, 1e-6f) ? 0 : -1;
		if (cx < 0 || cy < 0) return "not a rectangle";
		corner[v] = cx | cy << 1;
	}
	for (k = 0; k < 2; k++) for (v = 0; v < 3; v++)
		tris[k][v] = corner[a[0] == 4 ? 3 * k + v : a[0] == 5 ? k + v : (v == 0 ? 0 : k + v)];
	{
		int om[2];
		for (k = 0; k < 2; k++) {
			if (tris[k][0] == tris[k][1] || tris[k][1] == tris[k][2] || tris[k][0] == tris[k][2]) return "not a rectangle";
			om[k] = 6 - tris[k][0] - tris[k][1] - tris[k][2];
		}
		if ((om[0] ^ om[1]) != 3) return "not a rectangle";
	}
	return 0;
}
/* the draw after a held one: merged with it (1), or the held one made and this one drawn and watched (1), or 0 */
static int fz_try(int method, const u32 *a) {
	Obj *pso = dev_ps(), *o1, *o2, *h1, *h2;
	Shader *ps;
	Res *rt;
	u32 zs = 99, k;
	int si;
	FzShape *sh;
	if (!fz_quad(method, a) || !pso || !(ps = shader_of(pso)) || ps->info.kills || ps->info.writes_depth || !fz_plain(&dev, &rt) || rt == fz_rt) return 0;
	if (rt->w != fz_rt->w || rt->h != fz_rt->h) return 0;
	for (k = 0; k < 20; k++) {
		Obj *t = dev_tex(k);
		Res *r = t && t->host && (t->kind == K_TEX) ? res_of(t) : 0;
		if (!r) continue;
		if (r == rt) return 0;
		if (r == fz_rt) { if (k >= 16 || zs != 99 || !ps->info.sampler[k]) return 0; zs = k; }
	}
	if (zs == 99 || dev.ss[zs][11] /* SRGBTEXTURE */) return 0;
	for (si = 0; si < nfzs; si++) {
		if (fzs[si].ps1 != fz_ps->inst || fzs[si].ps2 != ps->inst) continue;
		if (fzs[si].rt1 == fz_dev.rt[0]) break;
		if (fzs[si].banned && !fzs[si].fused) return 0; /* (the shaders not spliced: on any targets) */
	}
	if (si == nfzs) {
		u32 buf[8192], n;
		char err[160];
		if (nfzs == NFZ) {
			static int said;
			if (!said++) LOG("xrc: vulkan: passes merged: %d pairs seen, no more looked at\n", NFZ);
			return 0;
		}
		sh = &fzs[nfzs++];
		memset(sh, 0, sizeof *sh);
		sh->ps1 = fz_ps->inst; sh->ps2 = ps->inst; sh->rt1 = fz_dev.rt[0]; sh->zs = zs;
		n = sm3_fuse((const u32 *)(xrc_mem + fz_ps_mem), fz_ps_n, (const u32 *)(xrc_mem + pso->mem), pso->size / 4, zs, buf, 8192, &sh->m, err, sizeof err);
		if (n) {
			sh->fused = (Shader *)calloc(1, sizeof(Shader));
			sh->fused->serial = sh->fused->inst = ++shader_serial;
			if (!shader_build(sh->fused, buf, n, err, sizeof err)) { shader_mods_drop(sh->fused); free(sh->fused); sh->fused = 0; }
		}
		if (!sh->fused) fz_ban(si, err);
		else LOG("xrc: vulkan: passes (pixel shaders %u, %u) to be merged (as %u), once seen to be mergeable\n", sh->ps1, sh->ps2, sh->fused->serial);
	}
	sh = &fzs[si];
	if (sh->banned || sh->zs != zs) return 0;
	{
		const char *why = fz_check(method, a, sh, rt);
		if (why) { fz_ban(si, why); return 0; }
	}
	o1 = obj_of(fz_dev.rt[0]); o2 = dev_rt(0);
	h1 = o1->parent ? obj_of(o1->parent) : o1; h2 = o2->parent ? obj_of(o2->parent) : o2;
	if (!h1 || !h2 || h1->kind != h2->kind || !h1->host || !h2->host) { fz_ban(si, "targets of other kinds"); return 0; }
	if (sh->dead < 3) { /* (seen first: made as they are, and the first's target watched) */
		fz_replay();
		draw_plain(method, a);
		fz_rt->fz_watch = (u8)(si + 1);
		return 1;
	}
	/* merged: the second draw with the spliced shader into the first's target, then the two images swapped */
	{
		Res *Rf = rt, *Rx = fz_rt;
		void *t;
		fz_held = 0;
		memcpy(DEVR(&fz_save), DEVR(&dev), FZ_HI - FZ_LO);
		dev.rt[0] = fz_dev.rt[0]; dev.rto[0] = fz_dev.rto[0]; /* (with their Obj caches: hle_d3d9.h) */
		dev.tex[zs] = 0; dev.texo[zs] = 0;
		for (k = 0; k < 16; k++)
			if (sh->m.a_samplers >> k & 1) { dev.tex[k + sh->m.s_off] = fz_dev.tex[k]; dev.texo[k + sh->m.s_off] = fz_dev.texo[k]; memcpy(dev.ss[k + sh->m.s_off], fz_dev.ss[k], sizeof dev.ss[0]); }
		memcpy(dev.psf + 4 * sh->m.c_off, fz_dev.psf, 16 * sh->m.a_consts);
		for (k = 0; k < (u32)npend; k++) if (pend[k].d == Rf) { pend[k] = pend[--npend]; k--; } /* (the second's target: all drawn over) */
		ps_force = sh->fused;
		draw_plain(method, a);
		ps_force = 0;
		end_render();
		memcpy(DEVR(&dev), DEVR(&fz_save), FZ_HI - FZ_LO);
		t = h1->host; h1->host = h2->host; h2->host = t;
		memset(cur_rt, 0, sizeof cur_rt);
		Rx->fz_watch = Rx->fz_stale = 0;
		Rf->fz_watch = 0; Rf->fz_stale = (u8)(si + 1);
		fz_ps->fz_fused++;
		n_fused++;
	}
	return 1;
}
static void so_flush(void);
#include "vk_lazy.h" /* (the depth pre-pass made only when needed: XRC_VK_LAZY_Z) */
#include "vk_fuse.h" /* (full-screen passes joined: XRC_VK_FUSE) */
#define GL_READ(r) FZR(r) /* (read by the sum) */
#include "vk_glare.h" /* (the bloom's levels added once, small: XRC_VK_GLARE) */
#include "vk_sort.h" /* (opaque meshes front to back: XRC_VK_SORT) */
#include "vk_cull.h" /* (meshes outside the view: XRC_VK_CULL) */
#include "vk_atlas.h" /* (shadow maps drawn in their atlas: XRC_VK_ATLAS) */
#include "vk_linz.h" /* (LIGHTNING RETURNS' depth pre-pass without its color: XRC_VK_LINZ) */
/* a draw that samples a copy not made (cp_dead): skipped, this once */
static int cp_skip(void) {
	Obj *pso = dev_ps(), *o;
	Shader *ps = pso ? shader_of(pso) : 0;
	u32 k;
	int sk = 0;
	if (ps) for (k = 0; k < 16; k++) if (ps->info.sampler[k] && (o = dev_tex(k)) && o->host) { Res *r = res_of(o); if (r->fz_stale == CP_WATCH) { fz_read(r); sk = 1; } }
	return sk;
}
/* Upscalers' motion vectors know a mesh drawn several times by its number among them (vk_velo.h): counted here, in the
 * game's order, since the sorting and the culling below change which comes when. ~0: no upscaler */
static u32 occ_count(int method, const u32 *a) {
	static struct { unsigned long long key, frame; u32 n; } t[4096];
	unsigned long long k;
	u32 h, j;
	if (method > 1 || !dev.ds || !dev.rs[7] || !taa_enabled() || !velo_enabled()) return ~0u;
	k = fnv(0xcbf29ce484222325ull ^ (u32)method, a, (method == 1 ? 6 : 3) * 4);
	k = fnv(k, &dev.vs, 4); k = fnv(k, &dev.ib, 4); k = fnv(k, dev.stream, 3 * sizeof dev.stream[0]);
	for (h = (u32)(k ^ k >> 29) & 4095, j = 0; j < 64; j++, h = (h + 1) & 4095) {
		if (t[h].frame != frame_no + 1) { t[h].frame = frame_no + 1; t[h].key = k; t[h].n = 1; return 0; }
		if (t[h].key == k) return t[h].n++;
	}
	return ~0u;
}
static void w_draw_(int method, const u32 *a) {
	w_occ = occ_count(method, a);
	if (cu_draw(method, a)) return;
	if (n_cpst && cp_skip()) return;
	switch (lz_draw(method, a)) {
	case 1: return;
	case 2: { u32 cw = dev.rs[168]; fz_replay(); so_flush(); dev.rs[168] = 0; draw_plain(method, a); dev.rs[168] = cw; return; }
	}
	if (fz_held && gl_is()) fz_replay();
	if (!fz_held) {
		int so_ok = so_can(method);
		if (!so_ok) so_flush();
		if (zl_draw(method, a)) return;
		{
			int zq = zs_look();
			if (zq) { /* (the linear depth, the small one) */
				tx_over[zq - 1] = zs.res; tx_overo[zq - 1] = zl_cont(zl_lin_dev.rto[0]); tx_overs = 1;
				if (!fu_draw(method, a)) draw_plain(method, a);
				tx_over[zq - 1] = 0; tx_overo[zq - 1] = 0; tx_overs = 0;
				return;
			}
		}
		if (gl_draw(method, a) || fu_draw(method, a) || (so_ok && so_draw(method, a))) return;
		if (zl.late) { so_flush(); zl_split(); }
	}
	if (fz_held && fz_try(method, a)) return;
	fz_replay();
	if (fz_hold(method, a)) return;
#ifndef XRC_NO_TOOLS
	if (dev.rs[27] && !dev.rs[14] && dev.ds && xt(8192 | 16384 | 32768 | 131072 | 262144)) { /* (experiments: what the effects' cost is) */
		u32 b = dev.rs[27], m = dev.rs[168], z = dev.rs[7];
		if (xt(8192)) dev.rs[27] = 0;
		if (xt(16384)) dev.rs[168] = 0;
		if (xt(32768)) dev.rs[7] = 0;
		u32 t15 = dev.rs[15], t24 = dev.rs[24], t25 = dev.rs[25];
		if (xt(262144) && dev.rs[19] == 5) { dev.rs[15] = 1; dev.rs[25] = 5; dev.rs[24] = 0; }
		if (xt(131072)) { static Shader *cs; static const u32 cc[] = {0xffff0300u, 81 | 5u << 24, 0xa00f0000u, 0, 0, 0, 0, 1 | 2u << 24, 0x800f0800u, 0xa0e40000u, 0xffffu}; char e_[100];
			if (!cs) { cs = (Shader *)calloc(1, sizeof *cs); cs->serial = cs->inst = ++shader_serial; shader_build(cs, cc, sizeof cc / 4, e_, sizeof e_); }
			ps_force = cs; }
		draw_plain(method, a);
		dev.rs[15] = t15; dev.rs[24] = t24; dev.rs[25] = t25;
		ps_force = 0;
		dev.rs[27] = b; dev.rs[168] = m; dev.rs[7] = z;
		return;
	}
#endif
	draw_plain(method, a);
}
static void w_draw(int method, const u32 *a) {
	const AtRec *q;
	rec_gate();
	if (at_n && (q = at_draw())) { at_in(q); w_draw_(method, a); at_out(); return; }
	w_draw_(method, a);
}
static Res *fz_surf(u32 g) { Obj *o = obj_of(g); u32 f, l; return o && o->kind == K_SURF ? surface_image(o, &f, &l) : 0; }
static void w_clear(const u32 *a) {
	u32 k;
	rec_gate();
	fz_replay();
	so_flush();
	lz_clear(a);
	if (zl_clear(a) || (at_n && at_clear(a))) return;
	if (fu_live) { int fu_f = !a[0] && !dev.rs[174] && (a[2] & 1); for (k = 0; k < 4; k++) if (dev_rt(k) && (a[2] & 1)) fu_change(fu_cont(dev_rt(k)), fu_f, 0); if (dev_ds() && (a[2] & 6)) fu_change(fu_cont(dev_ds()), 0, 0); }
	for (k = 0; k < 4; k++) {
		Res *r = fz_surf(dev.rt[k]);
		if (!r || !(r->fz_watch | r->fz_stale)) continue;
		if (!a[0] && !dev.rs[174] && (a[2] & 1)) fz_write(r); else fz_read(r);
	}
	if (npend) pend_use(0);
	be_clear(a);
}
static void w_locked(Obj *o, u32 face, u32 level, u32 off, u32 size) {
	if (npend || fz_held || zl.st || so.n || lz.st) rec_gate(); /* (what a lock records) */
	lz_use(o);
	fz_replay();
	so_use(o, 1);
	zl_use(o, "locked");
	if (fu_live) { if (is_image(o)) fu_use(o, 1, "locked"); else fu_buf(o); }
	if (is_image(o)) {
		u32 f, l;
		Res *r = o->kind == K_SURF ? surface_image(o, &f, &l) : res_of(o);
		if (r && r->depth) ZREAD(r);
		FZR(r);
		pend_flush();
	}
	be_locked(o, face, level, off, size);
}
static void w_release(Obj *o) { if (npend || fz_held || zl.st || so.n || lz.st) rec_gate(); fz_replay(); lz_use(o); if (o->host && o->host == (void *)lz.cl) lz.cl = 0; so_use(o, 0); zl_use(o, "released"); fu_release(o); if (at_n) at_release(o); if (is_image(o)) pend_flush(); be_release(o); }
static void w_color_fill(const u32 *a) { rec_gate(); fz_replay(); lz_use(obj_of(a[0])); so_flush(); zl_use(obj_of(a[0]), "filled"); fu_use(obj_of(a[0]), 1, "filled"); FZR(fz_surf(a[0])); pend_flush(); be_color_fill(a); }
static u32 w_rt_data(const u32 *a) { rec_gate(); fz_replay(); lz_use(obj_of(a[0])); so_flush(); zl_use(obj_of(a[0]), "copied"); fu_use(obj_of(a[0]), 0, "copied"); FZR(fz_surf(a[0])); pend_flush(); return be_rt_data(a); }
static void w_reset(void) { rec_gate(); fz_replay(); so_flush(); zl_reset(); lz_reset(); fu_reset(); at_reset(); pend_flush(); be_reset(); }
static void w_present(void) { fz_replay(); lz_fin(); so_present(); cu_present(); zl_present(); fu_present(); at_present(); be_present(); }
static void w_stretch(const u32 *a) {
	Res *s = fz_surf(a[0]), *d = fz_surf(a[2]), *fs, *fd;
	rec_gate();
	fz_replay();
	so_flush();
	zl_use(obj_of(a[0]), "copied"); zl_use(obj_of(a[2]), "copied into");
	fu_use(obj_of(a[0]), 0, "copied");
	if (d && fu_live && full_copy(a, &fs, &fd)) fu_change(fu_cont(obj_of(a[2])), 1, 0); /* (all of it: a held pass into it is not made at all) */
	else fu_use(obj_of(a[2]), 1, "copied into");
	lz_use(obj_of(a[0])); lz_use(obj_of(a[2]));
	if (at_on() && at_stretch(a)) return;
	FZR(s);
	if (d && (d->fz_watch | d->fz_stale)) { if (full_copy(a, &fs, &fd)) fz_write(d); else fz_read(d); }
	be_stretch_rect(a);
	if (at_n) at_after(a);
}
#ifndef XRC_NO_TOOLS
#include "vk_replay.h" /* (frames captured and replayed: XRC_FRAMECAP, XRC_REPLAY) */
static const D3Backend vk_backend = {rp_w_draw, rp_w_clear, rp_w_present, rp_w_locked, w_release, rp_w_stretch, rp_w_color_fill, w_rt_data, w_reset, be_created};
#else
static const D3Backend vk_backend = {w_draw, w_clear, w_present, w_locked, w_release, w_stretch, w_color_fill, w_rt_data, w_reset, be_created};
#endif

/* ============================================================================================ start */
static int has_ext(const VkExtensionProperties *e, u32 n, const char *name) {
	u32 k;
	for (k = 0; k < n; k++) if (!strcmp(e[k].extensionName, name)) return 1;
	return 0;
}

#ifdef XRC_NO_TOOLS
/* Debug & Profile Tools off: no debugging, validation, capture or profiling layer gets into the game, whatever the
 * player's environment or installed tools ask for -- the Vulkan loader's own layer filter (loader 1.3.234 and later:
 * VK_LOADER_LAYERS_DISABLE, globs; VK_LOADER_LAYERS_ALLOW wins over it), set before the loader is opened:
 *   ~explicit~           every explicit layer (they load only when asked for: VK_INSTANCE_LAYERS, the game asking --
 *                        validation, API dump, GFXReconstruct, the Khronos emulation layers ...)
 *   the implicit ones of debuggers / profilers / recorders by name: Khronos and LunarG, RenderDoc, Nsight, NVIDIA's GPU
 *                        trace, Steam's Fossilize (pipeline recording; Steam's own launches only)
 *   Steam's overlay (VK_LAYER_VALVE_steam_overlay; on Linux _64: matched with a glob): allowed with Steam Integration on (host_steam.c enables it), else
 *                        disabled too
 * Kept on purpose (cheap: they hook present and work only while in use), allowed by name so no glob can catch them:
 * OBS's game capture (VK_LAYER_OBS_HOOK) and Steam's overlay (above). Other implicit layers that are not tools stay
 * too: GPU-selection layers of the drivers, other overlays.
 * The environment that forces or adds layers is cleared (an older loader, without the filter, still loses those). */
static void env_put(const char *k, const char *v) { xrc_setenv(k, v, 1); } /* (the process environment too: the loader reads that) */
static void no_debug_layers(void) {
	/* XRC_ALLOW_VK_LAYERS=1 (2026-12-20, WhiteRecomp #80): the player's own layers stay -- the environment and the loader's
	 * choice untouched, as with Debug & Profile Tools on (e.g. a Wayland Steam overlay layer, ge-steam-overlay-wayland) */
	{ const char *al = xrc_getenv("XRC_ALLOW_VK_LAYERS"); if (al && *al && *al != '0') { xrc_log("xrc: XRC_ALLOW_VK_LAYERS: Vulkan layers not filtered\n"); return; } }
	static const char *const cleared[] = {"VK_INSTANCE_LAYERS", "VK_LOADER_LAYERS_ENABLE", "VK_LAYER_PATH", "VK_ADD_LAYER_PATH",
		"VK_IMPLICIT_LAYER_PATH", "VK_ADD_IMPLICIT_LAYER_PATH", "VK_LOADER_DEBUG", "ENABLE_VULKAN_RENDERDOC_CAPTURE",
		"ENABLE_VK_LAYER_VALVE_steam_fossilize_1"};
	const char *ns = xrc_getenv("XRC_NO_STEAM");
	int steam = !(ns && *ns && *ns != '0');
	unsigned k;
	for (k = 0; k < sizeof cleared / sizeof cleared[0]; k++) env_put(cleared[k], 0);
	env_put("VK_LOADER_LAYERS_DISABLE", steam ? "~explicit~,*validation*,*KHRONOS*,*khronos*,*LUNARG*,*lunarg*,*RENDERDOC*,*renderdoc*,"
	                                           "*nsight*,*Nsight*,*GPU_Trace*,*fossilize*"
	                                         : "~explicit~,*validation*,*KHRONOS*,*khronos*,*LUNARG*,*lunarg*,*RENDERDOC*,*renderdoc*,"
	                                           "*nsight*,*Nsight*,*GPU_Trace*,*fossilize*,VK_LAYER_VALVE_steam_overlay*");
	env_put("VK_LOADER_LAYERS_ALLOW", steam ? "VK_LAYER_OBS_HOOK,VK_LAYER_VALVE_steam_overlay*" : "VK_LAYER_OBS_HOOK");
}
#endif
#if defined(__linux__) && !defined(__ANDROID__) && !defined(XRC_NO_TOOLS)
/* XRC_VK_VALIDATION (Linux tools builds): each validation error also gets the stack that made it (raw addresses: map
 * them with addr2line -f -e <the game>), so a timing-dependent misuse can be found without a debugger */
#include <execinfo.h>
static VKAPI_ATTR VkBool32 VKAPI_CALL val_cb(VkDebugUtilsMessageSeverityFlagBitsEXT sev, VkDebugUtilsMessageTypeFlagsEXT ty,
                                             const VkDebugUtilsMessengerCallbackDataEXT *d, void *u) {
	void *bt[32];
	int n, k;
	(void)ty; (void)u;
	if (!(sev & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT)) return VK_FALSE;
	n = backtrace(bt, 32);
	fprintf(stderr, "xrc: vulkan: validation error %s, from:", d->pMessageIdName ? d->pMessageIdName : "?");
	for (k = 1; k < n; k++) fprintf(stderr, " %p", bt[k]);
	fprintf(stderr, "\n");
	if (d->pMessage) fprintf(stderr, "xrc: vulkan: validation text: %.900s\n", d->pMessage);
	return VK_FALSE;
}
static void val_messenger(void) {
	VkDebugUtilsMessengerCreateInfoEXT mi = {VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
	VkDebugUtilsMessengerEXT m;
	PFN_vkCreateDebugUtilsMessengerEXT f = (PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr_(inst, "vkCreateDebugUtilsMessengerEXT");
	mi.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
	mi.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT;
	mi.pfnUserCallback = val_cb;
	if (f) f(inst, &mi, 0, &m);
}
#endif
/* something recorded while no frame's commands are being recorded (another game thread's D3D call while the main thread
 * waits outside the GIL between submit_frame and begin_frame?): said, with the thread and, in Linux tools builds, the
 * stack (the first 20) */
static void rec_outside(const char *what) {
	static int n;
	if (n >= 20) return;
	n++;
	fprintf(stderr, "xrc: vulkan: %s recorded outside a frame's commands, on guest thread %x (%d of 20 told)", what, xrc_thread_id(), n);
#if defined(__linux__) && !defined(__ANDROID__) && !defined(XRC_NO_TOOLS)
	{ void *bt[24]; int m = backtrace(bt, 24), k; fprintf(stderr, ", from:"); for (k = 1; k < m; k++) fprintf(stderr, " %p", bt[k]); }
#endif
	fprintf(stderr, "\n");
}
/* The GPU: the launcher's choice (XRC_VK_GPU "vvvv:dddd", the device's PCI vendor and device ids in hex, "#n" the nth
 * of several alike -- Options > GPU), else XRC_VK_DEVICE=n (tools: the nth device), else the one with the best score.
 * The score (the launcher's Auto shows the same pick: launcher/gpu.odin gpu_score -- keep the two alike): a discrete
 * GPU 999999, integrated 100000, virtual 10000, other 1000, a CPU (llvmpipe, SwiftShader) 0; then 100 a Vulkan 1.x
 * minor version, 10 a core feature it has (of VkPhysicalDeviceFeatures' 55), 1 a device extension, 25 a GiB of its
 * largest device-local memory heap (up to 64). A device that cannot draw into the window (no graphics queue that
 * presents to it, or no VK_KHR_swapchain) is passed over, even when chosen. The first of equal scores wins. */
static int vk_gpu_usable(VkPhysicalDevice p, VkSurfaceKHR surf) {
	VkQueueFamilyProperties qf[16];
	u32 nq = 16, k, ne = 0;
	int q = 0;
	vkGetPhysicalDeviceQueueFamilyProperties(p, &nq, qf);
	for (k = 0; k < nq && !q; k++) {
		VkBool32 pr = 1;
		if (!(qf[k].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
		if (surf) vkGetPhysicalDeviceSurfaceSupportKHR(p, k, surf, &pr);
		q = pr != 0;
	}
	if (!q) return 0;
	if (!surf) return 1;
	if (vkEnumerateDeviceExtensionProperties(p, 0, &ne, 0) < 0 || !ne) return 0;
	{
		VkExtensionProperties *ep = (VkExtensionProperties *)calloc(ne, sizeof *ep);
		int sc = 0;
		if (!ep) return 1;
		if (vkEnumerateDeviceExtensionProperties(p, 0, &ne, ep) >= 0)
			for (k = 0; k < ne; k++) if (!strcmp(ep[k].extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) sc = 1;
		free(ep);
		return sc;
	}
}
static long long vk_gpu_score(VkPhysicalDevice p, const VkPhysicalDeviceProperties *pr) {
	VkPhysicalDeviceFeatures f;
	VkPhysicalDeviceMemoryProperties mp;
	long long s = 0, heap = 0;
	u32 k, ne = 0;
	const VkBool32 *fb = (const VkBool32 *)&f;
	switch (pr->deviceType) {
	case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: s = 999999; break;
	case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: s = 100000; break;
	case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: s = 10000; break;
	case VK_PHYSICAL_DEVICE_TYPE_CPU: s = 0; break;
	default: s = 1000; break;
	}
	s += 100 * (long long)VK_API_VERSION_MINOR(pr->apiVersion);
	memset(&f, 0, sizeof f);
	vkGetPhysicalDeviceFeatures(p, &f);
	for (k = 0; k < sizeof f / sizeof(VkBool32); k++) if (fb[k]) s += 10;
	if (vkEnumerateDeviceExtensionProperties(p, 0, &ne, 0) >= 0) s += ne;
	vkGetPhysicalDeviceMemoryProperties(p, &mp);
	for (k = 0; k < mp.memoryHeapCount; k++)
		if ((mp.memoryHeaps[k].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && (long long)(mp.memoryHeaps[k].size >> 30) > heap) heap = (long long)(mp.memoryHeaps[k].size >> 30);
	s += 25 * (heap > 64 ? 64 : heap);
	return s;
}
static const char *vk_gpu_kind(VkPhysicalDeviceType t) {
	return t == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? "discrete" : t == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? "integrated" :
		t == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU ? "virtual" : t == VK_PHYSICAL_DEVICE_TYPE_CPU ? "CPU" : "other";
}
static int vk_pick_gpu(VkPhysicalDevice *pd, u32 n, VkSurfaceKHR surf) {
	const char *want = xrc_getenv("XRC_VK_GPU");
	unsigned wv = 0, wd = 0, wn = 1;
	int forced = -1, best = -1, i;
	long long bs = -1;
	if (want && *want && sscanf(want, "%x:%x#%u", &wv, &wd, &wn) < 2) want = 0;
	if (want && !*want) want = 0;
	if (wn < 1) wn = 1;
	for (i = 0; i < (int)n; i++) {
		VkPhysicalDeviceProperties pr;
		int ok = vk_gpu_usable(pd[i], surf);
		long long s;
		vkGetPhysicalDeviceProperties(pd[i], &pr);
		s = vk_gpu_score(pd[i], &pr);
		if (want && pr.vendorID == wv && pr.deviceID == wd && --wn == 0) forced = ok ? i : -2;
		xrc_log("xrc: vulkan: GPU %d: %s (%04x:%04x, %s, Vulkan 1.%u): score %lld%s\n", i, pr.deviceName, pr.vendorID, pr.deviceID,
			vk_gpu_kind(pr.deviceType), VK_API_VERSION_MINOR(pr.apiVersion), s, ok ? "" : " -- cannot draw into the window, passed over");
		if (ok && s > bs) { bs = s; best = i; }
	}
	if (forced >= 0) { xrc_log("xrc: vulkan: GPU %d, as chosen (Options > GPU: %s)\n", forced, want); return forced; }
	if (want) xrc_log("xrc: vulkan: the GPU chosen (%s) is %s: the best one instead\n", want, forced == -2 ? "not one that can draw into the window" : "not here");
	if (xrc_getenv("XRC_VK_DEVICE")) {
		int d = atoi(xrc_getenv("XRC_VK_DEVICE"));
		if (d >= 0 && d < (int)n) { xrc_log("xrc: vulkan: GPU %d (XRC_VK_DEVICE)\n", d); return d; }
	}
	if (best < 0) best = 0; /* (none draws into the window: the first, as before -- its own errors say why) */
	xrc_log("xrc: vulkan: GPU %d, the best score\n", best);
	return best;
}
#ifdef __APPLE__
/* A Mac patched by OpenCore Legacy Patcher (an older Metal of its own: Metal.framework's MetalOld.dylib) aborts in MoltenVK's
 * argument-buffer probe while the instance is made (2026-12-03: MacBookPro9,1 on macOS 14, GeForce 650M / HD 4000). There
 * MoltenVK is told not to use argument buffers (VK_EXT_layer_settings, read before it looks at the GPUs). The variable
 * MVK_CONFIG_USE_METAL_ARGUMENT_BUFFERS (0 / 1) decides instead when it is set. */
static VkBool32 mvk_argbuf_off = VK_FALSE;
static uint32_t mvk_heap_never = 0; /* (MVK_CONFIG_USE_MTLHEAP_NEVER) */
static VkLayerSettingEXT mvk_ls[2];
static VkLayerSettingsCreateInfoEXT mvk_ls_info = {VK_STRUCTURE_TYPE_LAYER_SETTINGS_CREATE_INFO_EXT, 0, 0, mvk_ls};
static int mvk_no_argbuf(void) {
	const char *e = xrc_getenv("MVK_CONFIG_USE_METAL_ARGUMENT_BUFFERS");
	if (e && *e) return *e == '0';
	return access("/System/Library/Frameworks/Metal.framework/Versions/A/MetalOld.dylib", F_OK) == 0;
}
/* macOS before 12 (the .app's MoltenVK 1.4.0): Metal placement heaps off. On 10.15.8 with a GeForce GT 650M every
 * vkAllocateMemory failed (newHeapWithDescriptor gave nothing; 2026-12-03). MVK_CONFIG_USE_MTLHEAP set decides instead. */
static int mvk_no_heaps(void) {
	char v[32] = {0};
	size_t n = sizeof v - 1;
	const char *e = xrc_getenv("MVK_CONFIG_USE_MTLHEAP");
	if (e && *e) return *e == '0';
	if (sysctlbyname("kern.osproductversion", v, &n, 0, 0) != 0) return 0;
	return atoi(v) > 0 && atoi(v) < 12;
}
/* the MoltenVK settings this Mac needs (0: none) */
static int mvk_settings(void) {
	u32 k = 0;
	if (mvk_no_argbuf()) mvk_ls[k++] = (VkLayerSettingEXT){"MoltenVK", "MVK_CONFIG_USE_METAL_ARGUMENT_BUFFERS", VK_LAYER_SETTING_TYPE_BOOL32_EXT, 1, &mvk_argbuf_off};
	if (mvk_no_heaps()) mvk_ls[k++] = (VkLayerSettingEXT){"MoltenVK", "MVK_CONFIG_USE_MTLHEAP", VK_LAYER_SETTING_TYPE_UINT32_EXT, 1, &mvk_heap_never};
	mvk_ls_info.settingCount = k;
	return k > 0;
}
#endif
const D3Backend *d3_be_init(void) {
	VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
	VkInstanceCreateInfo ii = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
	const char *iext[16];
	u32 niext = 0, n, k;
	VkPhysicalDevice pd[16];
	int headless = xrc_getenv("XRC_VK_HEADLESS") != 0;
	static int inited;
	if (inited && !vd) return 0; /* (the first device found no Vulkan: none for this one either -- not a backend without a device) */
	if (inited) { /* another device (the game makes a 1x1 one first): the same Vulkan device, the window at its size */
		if (window && surface) {
			void *w = plat_device_window();
			plat_resize((int)dev.pp[0], (int)dev.pp[1]);
			pump_events();
			submit_frame(0, VK_NULL_HANDLE);
			vkDeviceWaitIdle(vd);
			F->submitted = 0;
			if (w && w != window) { /* another window (Windows: the game's first device is on a temporary one) */
				VkBool32 pr = 0;
				if (swapchain) vkDestroySwapchainKHR(vd, swapchain, 0);
				swapchain = VK_NULL_HANDLE;
				vkDestroySurfaceKHR(inst, surface, 0);
				surface = VK_NULL_HANDLE;
				window = w;
				if (!plat_surface(inst, &surface)) { fprintf(stderr, "xrc: vulkan: no surface on the new window\n"); surface = VK_NULL_HANDLE; }
				else vkGetPhysicalDeviceSurfaceSupportKHR(phys, qfam, surface, &pr);
				LOG("xrc: vulkan: drawing in another window\n");
			}
			if (surface) make_swapchain();
			begin_frame();
		}
		memset(cur_rt, 0, sizeof cur_rt);
		cur_ds = 0;
		return &vk_backend;
	}
	inited = 1;
	dev_tid = xrc_thread_id();
	vlog = xrc_tool_env("XRC_VK_LOG") ? atoi(xrc_tool_env("XRC_VK_LOG")) : 0;
#ifdef XRC_NO_TOOLS
	no_debug_layers();
#endif
	vk_lib = 0;
#ifdef _WIN32
	vk_lib = dlopen("vulkan-1.dll", 0);
#endif
#ifdef __ANDROID__
	{ extern void *xrc_android_vulkan_lib(void); vk_lib = xrc_android_vulkan_lib(); } /* (XRC_VK_DRIVER=turnip: Mesa's Turnip under the system's loader -- xrc_android.c; 0: the system's driver) */
#endif
#ifndef _WIN32
	if (!vk_lib) { /* the Vulkan loader: XRC_VK_LIB, else the system's; macOS: the Vulkan SDK's / Homebrew's loader, or MoltenVK
	   * itself (a Vulkan driver with vkGetInstanceProcAddr of its own: no loader needed) */
#ifdef XRC_IOS
		static const char *const names[] = {"@rpath/MoltenVK.framework/MoltenVK", "@executable_path/Frameworks/MoltenVK.framework/MoltenVK", 0}; /* (the app's own) */
#else
		static const char *const names[] = {"libvulkan.so.1", "libvulkan.so", "libvulkan.1.dylib", "libvulkan.dylib",
		                                    "libMoltenVK.dylib", 0};
#endif
		const char *found = 0;
		vk_lib = xrc_dlopen_any("XRC_VK_LIB", names, RTLD_NOW | RTLD_LOCAL, &found);
		/* (SDL loads Vulkan again for the window's surface, by its own search: the same library, or the surface would
		 * be of another instance -- on macOS its search misses Homebrew's) */
		if (vk_lib && found) xrc_setenv("SDL_VULKAN_LIBRARY", found, 0);
	}
#endif
	if (!vk_lib) {
		xrc_log("xrc: vulkan: no Vulkan loader (vulkan-1.dll / libvulkan.so.1 / libvulkan.1.dylib or libMoltenVK.dylib): nothing is drawn\n");
#ifdef _WIN32
		plat_unusable("No Vulkan library was found (vulkan-1.dll): the graphics driver has no Vulkan.");
#else
		plat_unusable("No Vulkan library was found (macOS: MoltenVK, libMoltenVK.dylib -- the launcher's app has it in Contents/Frameworks; Build the game again from it).");
#endif
		return 0;
	}
	vkGetInstanceProcAddr_ = (PFN_vkGetInstanceProcAddr)dlsym(vk_lib, "vkGetInstanceProcAddr");
	if (!vkGetInstanceProcAddr_) { xrc_log("xrc: vulkan: the Vulkan loader has no vkGetInstanceProcAddr\n"); plat_unusable("The Vulkan library is incomplete (no vkGetInstanceProcAddr)."); return 0; }
#define LG(f) f = (PFN_##f)vkGetInstanceProcAddr_(0, #f);
	VK_FNS(LG)
#undef LG
	/* the window */
	if (!headless) plat_window(iext, &niext);
	ai.pApplicationName = "ff13";
	ai.pEngineName = "xrc";
	{ /* (a Vulkan 1.0 loader -- no vkEnumerateInstanceVersion -- refuses an instance asking for more than 1.0) */
		PFN_vkEnumerateInstanceVersion eiv = (PFN_vkEnumerateInstanceVersion)vkGetInstanceProcAddr_(0, "vkEnumerateInstanceVersion");
		u32 iv = VK_API_VERSION_1_0;
		if (eiv && eiv(&iv) != VK_SUCCESS) iv = VK_API_VERSION_1_0;
		if (xrc_tool_env("XRC_VK_API_MINOR")) { /* (tools: an older Vulkan -- 0: a 1.0 loader, as old Android has; 1, 2: an instance of 1.1 / 1.2, the GPU used at that) */
			int m = atoi(xrc_tool_env("XRC_VK_API_MINOR"));
			m = m < 0 ? 0 : m > 3 ? 3 : m;
			if (m < 1) iv = VK_API_VERSION_1_0;
			else if (VK_API_VERSION_MINOR(iv) > (u32)m) iv = VK_MAKE_API_VERSION(0, 1, (u32)m, 0);
		}
		inst_11 = VK_API_VERSION_MINOR(iv) >= 1 || VK_API_VERSION_MAJOR(iv) > 1;
		ai.apiVersion = !inst_11 ? VK_API_VERSION_1_0 : VK_API_VERSION_MINOR(iv) >= 3 ? VK_API_VERSION_1_3 : xrc_tool_env("XRC_VK_API_MINOR") ? iv : VK_API_VERSION_1_3;
		ai_version = ai.apiVersion;
	}
	ii.pApplicationInfo = &ai;
	{ /* (macOS: MoltenVK is a "portability" driver, which the loader lists only to an instance that asks for those) */
		VkExtensionProperties ie[64];
		u32 nie = 64;
		if (vkEnumerateInstanceExtensionProperties(0, &nie, ie) >= 0 && has_ext(ie, nie, "VK_KHR_portability_enumeration") && niext < 16) {
			iext[niext++] = "VK_KHR_portability_enumeration";
			ii.flags |= 0x00000001; /* VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR */
		}
#ifdef __APPLE__
		if (mvk_settings() && has_ext(ie, nie, "VK_EXT_layer_settings") && niext < 16) { /* (older Macs: above) */
			u32 k;
			iext[niext++] = "VK_EXT_layer_settings";
			ii.pNext = &mvk_ls_info;
			for (k = 0; k < mvk_ls_info.settingCount; k++) LOG("xrc: vulkan: MoltenVK %s off (an older Mac)\n", mvk_ls[k].pSettingName);
		}
#endif
		if (!inst_11 && !xrc_tool_env("XRC_VK_NO_P2") && has_ext(ie, nie, "VK_KHR_get_physical_device_properties2") && niext < 16) { iext[niext++] = "VK_KHR_get_physical_device_properties2"; inst_p2 = 1; } /* (Vulkan 1.0: vkGetPhysicalDeviceFeatures2KHR) */
		if (hdr_wanted() && !hdr_dbg && has_ext(ie, nie, "VK_EXT_swapchain_colorspace") && niext < 16) { iext[niext++] = "VK_EXT_swapchain_colorspace"; hdr_ext = 1; } /* (XRC_HDR: vk_hdr.h) */
#ifdef XRC_DLSS
		if (dlss_wanted()) { /* (XRC_DLSS: NGX's instance extensions, those the system has -- vk_dlss_rt.h) */
			const char *const *ne, *const *nd;
			unsigned nne, nnd, k, j;
			if (xrc_dlss_required(&ne, &nne, &nd, &nnd))
				for (k = 0; k < nne; k++) {
					int dup = 0;
					for (j = 0; j < niext; j++) dup |= !strcmp(iext[j], ne[k]);
					if (!dup && has_ext(ie, nie, ne[k]) && niext < 16) iext[niext++] = ne[k];
				}
		}
#endif
	}
	if (xrc_tool_env("XRC_VK_VALIDATION")) {
		static const char *layer = "VK_LAYER_KHRONOS_validation";
		ii.enabledLayerCount = 1;
		ii.ppEnabledLayerNames = &layer;
#if defined(__linux__) && !defined(__ANDROID__) && !defined(XRC_NO_TOOLS)
		if (niext < 16) iext[niext++] = "VK_EXT_debug_utils"; /* (val_messenger: a stack trace with each error) */
#endif
	}
	/* (counted here, after every addition above: set before them, the portability (macOS), colour-space (HDR), properties2
	 * and debug-utils extensions were listed but never enabled -- fixed 2026-11-27) */
	ii.enabledExtensionCount = niext;
	ii.ppEnabledExtensionNames = iext;
	if (vkCreateInstance(&ii, 0, &inst) < 0) {
		xrc_log("xrc: vulkan: no Vulkan instance (Vulkan 1.%u asked): nothing is drawn\n", VK_API_VERSION_MINOR(ai.apiVersion));
		plat_unusable("Vulkan would not start (vkCreateInstance failed).");
		return 0;
	}
#if defined(__linux__) && !defined(__ANDROID__) && !defined(XRC_NO_TOOLS)
	if (xrc_tool_env("XRC_VK_VALIDATION")) val_messenger();
#endif
#define LI(f) f = (PFN_##f)vkGetInstanceProcAddr_(inst, #f);
	VKI_FNS(LI)
#undef LI
	if (!inst_11) vkGetPhysicalDeviceFeatures2 = inst_p2 ? (PFN_vkGetPhysicalDeviceFeatures2)vkGetInstanceProcAddr_(inst, "vkGetPhysicalDeviceFeatures2KHR") : 0;
	if (window && !plat_surface(inst, &surface)) {
		xrc_log("xrc: vulkan: no window surface: drawing without one\n");
		surface = VK_NULL_HANDLE;
		plat_unusable("Vulkan cannot draw into the game's window (no window surface).");
	}
	n = 16;
	VKC(vkEnumeratePhysicalDevices(inst, &n, pd));
	if (!n) { xrc_log("xrc: vulkan: no GPU: nothing is drawn\n"); plat_unusable("Vulkan found no GPU."); return 0; }
	phys = pd[vk_pick_gpu(pd, n, surface)]; /* (the launcher's choice, else the best score: vk_pick_gpu) */
	vkGetPhysicalDeviceProperties(phys, &props);
	vkGetPhysicalDeviceMemoryProperties(phys, &memprops);
	{ /* (vk_sm3.h) Qualcomm's GPUs (phones, Windows on Arm): D3D9's finite arithmetic; elsewhere the plain one, as always */
		const char *e = xrc_getenv("XRC_SM3_FINITE");
		{ extern int sm3_shadow_br; const char *b = xrc_getenv("XRC_VK_SHADOW_BRANCH"); sm3_shadow_br = !(b && *b == '0'); } /* (vk_sm3_shadow.h) */
		sm3_finite = e && *e ? atoi(e) : props.vendorID == 0x5143 || props.vendorID == 0x4D4F4351;
#ifdef XRC_NO_TOOLS
		sm3_finite = sm3_finite != 0;
#endif
#ifndef XRC_NO_TOOLS
		{ extern int sm3_test_colw; const char *q = xrc_tool_env("XRC_SM3_TEST_COLW"); if (q) sm3_test_colw = atoi(q); }
		{ extern unsigned sm3_test_ofs_m; extern float sm3_test_ofs[2]; const char *q = xrc_tool_env("XRC_SM3_TEST_SOFS"); if (q) sscanf(q, "%i:%f:%f", (int *)&sm3_test_ofs_m, &sm3_test_ofs[0], &sm3_test_ofs[1]); }
		{ extern unsigned sm3_test_lod_m; extern float sm3_test_lod; const char *q = xrc_tool_env("XRC_SM3_TEST_SLOD"); if (q) sscanf(q, "%i:%f", (int *)&sm3_test_lod_m, &sm3_test_lod); }
		{ extern unsigned sm3_test_szero; const char *q = xrc_tool_env("XRC_SM3_TEST_SZERO"); if (q) sm3_test_szero = (unsigned)strtoul(q, 0, 0); }
		{ extern int sm3_test_sbias_s; extern float sm3_test_sbias; const char *q = xrc_tool_env("XRC_SM3_TEST_SBIAS"); if (q) sscanf(q, "%d:%f", &sm3_test_sbias_s, &sm3_test_sbias); }
		{ extern float sm3_test_zerolod; const char *q = xrc_tool_env("XRC_SM3_TEST_ZEROLOD"); if (q) sm3_test_zerolod = (float)atof(q); }
		{ extern float sm3_noin[4]; const char *q = xrc_tool_env("XRC_SM3_NOIN_TEST"); if (q && sscanf(q, "%f,%f,%f,%f", &sm3_noin[0], &sm3_noin[1], &sm3_noin[2], &sm3_noin[3]) == 4) sm3_finite = 1; }
#endif
		if (sm3_finite) xrc_log("xrc: vulkan: shaders with Direct3D 9's finite arithmetic (%s)\n", e && *e ? "XRC_SM3_FINITE" : "a Qualcomm GPU");
	}
	/* Vulkan 1.0 to 1.3. Of 1.3 only dynamic rendering is used: on 1.0 - 1.2 VK_KHR_dynamic_rendering instead (old_api),
	 * and without that either (every 1.0 driver, many 1.1 / 1.2 Android ones) render passes in its place (vk_rpemu.h).
	 * Of 1.1 only maintenance1's flipped viewports (a negative height): VK_KHR_maintenance1 on 1.0 */
	/* (the version the device is used at: its own, but no more than the instance's -- a 1.0 instance keeps a 1.3 GPU at 1.0) */
	if (VK_API_VERSION_MINOR(ai_version) < VK_API_VERSION_MINOR(props.apiVersion) && VK_API_VERSION_MAJOR(props.apiVersion) == 1) props.apiVersion = ai_version;
	old_api = VK_API_VERSION_MAJOR(props.apiVersion) == 1 && VK_API_VERSION_MINOR(props.apiVersion) < 3;
	{ /* the queue: graphics (and present) */
		VkQueueFamilyProperties qf[16];
		u32 nq = 16;
		vkGetPhysicalDeviceQueueFamilyProperties(phys, &nq, qf);
		qfam = 0xffffffffu;
		for (k = 0; k < nq; k++) {
			VkBool32 pr = 1;
			if (!(qf[k].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
			if (surface) vkGetPhysicalDeviceSurfaceSupportKHR(phys, k, surface, &pr);
			if (pr) { qfam = k; break; }
		}
		if (qfam == 0xffffffffu) { xrc_log("xrc: vulkan: no graphics queue\n"); plat_unusable("The GPU's Vulkan driver has no graphics queue that draws into the window."); return 0; }
	}
	{ /* the device: features and extensions */
		VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
		VkPhysicalDeviceDynamicRenderingFeatures dr = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES}; /* (old_api) */
		VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
		VkDeviceCreateInfo di = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
		VkDeviceQueueCreateInfo qi = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
		float prio = 1.0f;
		VkExtensionProperties *ex;
		u32 nex = 0;
		const char *dext[40];
		u32 ndext = 0;
		VkPhysicalDevicePresentIdFeaturesKHR pid_f;
		VkPhysicalDevicePresentWaitFeaturesKHR pw_f;
		VkPhysicalDeviceDepthBiasControlFeaturesEXT dbc_f = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_BIAS_CONTROL_FEATURES_EXT};
		int want_pw = 0, want_dbc = 0, want_gdt = 0;
		/* FSR 4.1 (XRC_FSR=4, an AMD GPU, Windows -- 2026-12-09): the features AMD's own sample device turns on for its ML
		 * upscaler (FidelityFX SDK 2.4's Cauldron2 device_vk.cpp: every Vulkan 1.1 / 1.2 feature, the 1.3 compute ones,
		 * cooperative matrix, compute shader derivatives -- "FSR4 INT8 prepass" --, float8), each where the GPU has it. The
		 * SDK's DLL picks the model itself: FP8 on RX 9000, INT8 on RX 6000 / 7000, the INT8 "Lite" one on Ryzen AI / Z2
		 * handheld APUs. Without them its FSR 4 context was not made on those GPUs: FSR 3.1 in its place */
		VkPhysicalDeviceVulkan11Features f11 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
		VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
		VkPhysicalDeviceVulkan13Features f13s = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
		VkPhysicalDeviceCooperativeMatrixFeaturesKHR cm_f = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR};
		VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR csd_f = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR};
		VkPhysicalDeviceShaderFloat8FeaturesEXT f8_f = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT};
		int fsr_dev = 0, fsr_13 = 0;
		VkBool32 fsr_i16 = 0, fsr_i64 = 0;
#ifdef XRC_DLSS
		VkPhysicalDeviceBufferDeviceAddressFeaturesEXT bda_f;
		memset(&bda_f, 0, sizeof bda_f);
#endif
		memset(&pid_f, 0, sizeof pid_f); memset(&pw_f, 0, sizeof pw_f);
		vkEnumerateDeviceExtensionProperties(phys, 0, &nex, 0);
		ex = (VkExtensionProperties *)calloc(nex ? nex : 1, sizeof *ex);
		vkEnumerateDeviceExtensionProperties(phys, 0, &nex, ex);
		{
			u32 minor = VK_API_VERSION_MINOR(props.apiVersion);
			const char *e = xrc_getenv("XRC_VK_RENDERPASS");
			int force_rp = e && atoi(e) > 0;
			if (minor < 1) { /* (Vulkan 1.0: maintenance1 for the flipped viewports, core from 1.1) */
				if (!has_ext(ex, nex, "VK_KHR_maintenance1")) {
					fprintf(stderr, "xrc: vulkan: %s has Vulkan 1.0 without VK_KHR_maintenance1 (flipped viewports): nothing is drawn\n", props.deviceName);
					free(ex);
					plat_unusable("The GPU's Vulkan 1.0 driver lacks VK_KHR_maintenance1.");
					return 0;
				}
				dext[ndext++] = "VK_KHR_maintenance1";
			}
			if (force_rp || !feat2_chain_ok()) rp_emu = 1;
			else if (old_api) {
				/* (VK_KHR_dynamic_rendering needs VK_KHR_depth_stencil_resolve -> create_renderpass2 (core in 1.2) -> multiview and
				 * maintenance2 (core in 1.1)) */
				int ok = has_ext(ex, nex, "VK_KHR_dynamic_rendering");
				if (minor < 2) ok = ok && has_ext(ex, nex, "VK_KHR_create_renderpass2") && has_ext(ex, nex, "VK_KHR_depth_stencil_resolve");
				if (minor < 1) ok = ok && has_ext(ex, nex, "VK_KHR_multiview") && has_ext(ex, nex, "VK_KHR_maintenance2");
				if (xrc_tool_env("XRC_VK_LOG")) fprintf(stderr, "xrc: vulkan: dynamic rendering exts: dr %d rp2 %d dsr %d mv %d m2 %d\n", has_ext(ex, nex, "VK_KHR_dynamic_rendering"), has_ext(ex, nex, "VK_KHR_create_renderpass2"), has_ext(ex, nex, "VK_KHR_depth_stencil_resolve"), has_ext(ex, nex, "VK_KHR_multiview"), has_ext(ex, nex, "VK_KHR_maintenance2"));
				if (ok) {
					f2.pNext = &dr;
					feat2(phys, &f2);
					f2.pNext = 0;
					ok = dr.dynamicRendering;
				}
				if (xrc_tool_env("XRC_VK_LOG")) fprintf(stderr, "xrc: vulkan: dynamic rendering feature %d (Features2 %p)\n", ok, (void *)vkGetPhysicalDeviceFeatures2);
				if (ok) {
					dext[ndext++] = "VK_KHR_dynamic_rendering";
					if (minor < 2) { dext[ndext++] = "VK_KHR_create_renderpass2"; dext[ndext++] = "VK_KHR_depth_stencil_resolve"; }
					if (minor < 1) { dext[ndext++] = "VK_KHR_multiview"; dext[ndext++] = "VK_KHR_maintenance2"; }
					f13.dynamicRendering = 1;
				} else rp_emu = 1;
			} else {
				f2.pNext = &f13;
				feat2(phys, &f2);
				f2.pNext = 0;
				if (!f13.dynamicRendering) rp_emu = 1;
			}
			if (rp_emu) f13.dynamicRendering = 0;
			feat2(phys, &f2); /* (the core features, whatever the chain above) */
			fprintf(stderr, "xrc: vulkan: %s: Vulkan %u.%u device, %u.%u instance%s; %s\n", props.deviceName, VK_API_VERSION_MAJOR(props.apiVersion), minor,
			        VK_API_VERSION_MAJOR(ai_version), VK_API_VERSION_MINOR(ai_version), !inst_11 ? (inst_p2 ? " (+properties2)" : " (no properties2)") : "",
			        rp_emu ? (force_rp ? "render passes (XRC_VK_RENDERPASS=1)" : "no dynamic rendering: render passes in its place") : old_api ? "VK_KHR_dynamic_rendering" : "dynamic rendering");
		}
		if (has_ext(ex, nex, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME) && !xrc_getenv("XRC_VK_NO_PUSH_DESCRIPTOR")) dext[ndext++] = VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME;
		else { no_push = 1; fprintf(stderr, "xrc: vulkan: no %s: descriptor sets from pools instead\n", VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME); }
#ifdef __ANDROID__
		/* (with no window yet as well: one may come -- xrc_vk_window_new) */
		if (surface || (!headless && has_ext(ex, nex, VK_KHR_SWAPCHAIN_EXTENSION_NAME))) { dext[ndext++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME; have_swapchain_ext = 1; }
#else
		if (surface) dext[ndext++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
#endif
		if (has_ext(ex, nex, "VK_KHR_portability_subset")) {
			VkPhysicalDeviceFeatures2 q = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
			dext[ndext++] = "VK_KHR_portability_subset";
			memset(&port_f, 0, sizeof port_f);
			port_f.sType = (VkStructureType)1000163000;
			q.pNext = &port_f;
			feat2(phys, &q);
			port_f.pNext = 0;
			have_port = 1;
			no_lod_bias = !port_f.samplerMipLodBias;
			LOG("xrc: vulkan: a portability device (MoltenVK):%s%s%s\n", port_f.samplerMipLodBias ? "" : " no sampler LOD bias,",
			    port_f.imageViewFormatSwizzle ? "" : " no view swizzles,", port_f.vertexAttributeAccessBeyondStride ? "" : " no attributes past the stride");
		}
		if (surface && has_ext(ex, nex, VK_KHR_PRESENT_ID_EXTENSION_NAME) && has_ext(ex, nex, VK_KHR_PRESENT_WAIT_EXTENSION_NAME)
		    && !(xrc_getenv("XRC_VK_PRESENT_WAIT") && !atoi(xrc_getenv("XRC_VK_PRESENT_WAIT")))) {
			VkPhysicalDeviceFeatures2 q = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
			pid_f.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR;
			pw_f.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR;
			q.pNext = &pid_f; pid_f.pNext = &pw_f;
			feat2(phys, &q);
			if (pid_f.presentId && pw_f.presentWait) {
				dext[ndext++] = VK_KHR_PRESENT_ID_EXTENSION_NAME;
				dext[ndext++] = VK_KHR_PRESENT_WAIT_EXTENSION_NAME;
				pid_f.pNext = &pw_f; pw_f.pNext = 0;
				f13.pNext = &pid_f; /* (enabled with the device, below) */
				want_pw = 1;
			}
		}
#if defined(__ANDROID__)
		if (surface && has_ext(ex, nex, VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME)) { dext[ndext++] = VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME; want_gdt = 1; }
#endif
		if (has_ext(ex, nex, VK_EXT_DEPTH_BIAS_CONTROL_EXTENSION_NAME) && dbias_mode() && ndext < 12) { /* (see dbias_scale) */
			VkPhysicalDeviceFeatures2 q = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
			q.pNext = &dbc_f;
			feat2(phys, &q);
			dbc_f.pNext = 0;
			if (dbc_f.depthBiasControl && (dbc_f.floatRepresentation || dbc_f.leastRepresentableValueForceUnormRepresentation)) {
				dext[ndext++] = VK_EXT_DEPTH_BIAS_CONTROL_EXTENSION_NAME;
				dbc_rep = dbc_f.floatRepresentation ? VK_DEPTH_BIAS_REPRESENTATION_FLOAT_EXT : VK_DEPTH_BIAS_REPRESENTATION_LEAST_REPRESENTABLE_VALUE_FORCE_UNORM_EXT;
				dbc_exact = dbc_f.depthBiasExact;
				if (dbc_f.floatRepresentation) dbc_f.leastRepresentableValueForceUnormRepresentation = 0; /* (only what is used) */
				dbc_f.pNext = f13.pNext; f13.pNext = &dbc_f; /* (enabled with the device, below) */
				want_dbc = 1;
			}
		}
#ifdef XRC_DLSS
		if (dlss_wanted() && props.vendorID == 0x10DE) { /* (XRC_DLSS on an NVIDIA GPU: NGX's device extensions -- vk_dlss_rt.h) */
			const char *const *ne, *const *nd;
			unsigned nne, nnd, k, j;
			if (xrc_dlss_required(&ne, &nne, &nd, &nnd)) {
				dlss_dev_ok = 1;
				for (k = 0; k < nnd; k++) {
					int dup = 0;
					if (!has_ext(ex, nex, nd[k])) { dlss_dev_ok = 0; xrc_log("xrc: vulkan: DLSS: the GPU has no %s\n", nd[k]); continue; }
					for (j = 0; j < ndext; j++) dup |= !strcmp(dext[j], nd[k]);
					if (!dup && ndext < 24) dext[ndext++] = nd[k];
					if (!strcmp(nd[k], "VK_EXT_buffer_device_address")) { /* (its feature too) */
						VkPhysicalDeviceFeatures2 q = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
						bda_f.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES_EXT;
						q.pNext = &bda_f;
						feat2(phys, &q);
						bda_f.pNext = 0;
						if (bda_f.bufferDeviceAddress) {
							bda_f.bufferDeviceAddressCaptureReplay = 0; bda_f.bufferDeviceAddressMultiDevice = 0;
							bda_f.pNext = f13.pNext; f13.pNext = &bda_f; /* (enabled with the device, below) */
						}
					}
				}
			}
		}
#endif
#ifdef XRC_LSFG_HERE
		VkPhysicalDeviceVulkan12Features fg12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES}; /* (frame generation: vk_lsfg.h) */
		VkPhysicalDeviceFeatures fg_want_f;
		memset(&fg_want_f, 0, sizeof fg_want_f);
		fg_files();
		if (fg.have) {
			VkPhysicalDeviceVulkan12Features q12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
			VkPhysicalDeviceFeatures2 q = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
			q.pNext = &q12;
			if (VK_API_VERSION_MINOR(props.apiVersion) < 2 || !feat2_chain_ok()) xrc_log("xrc: LSFG: this GPU's driver is older than Vulkan 1.2: no frame generation\n");
			else { feat2(phys, &q); fg.dev = fg_features(&q.features, &q12, &fg_want_f, &fg12); }
		}
#endif
#ifdef _WIN32
		{ /* (FSR 4.1: the features above, where the GPU has them) */
			const char *fs = xrc_getenv("XRC_FSR");
			u32 minor = VK_API_VERSION_MINOR(props.apiVersion);
			if (fs && *fs == '4' && props.vendorID == 0x1002 && minor >= 2 && feat2_chain_ok() && !xrc_getenv("XRC_FSR4_NO_FEATURES")) {
				VkPhysicalDeviceFeatures2 q = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
				void **tail = &f12.pNext;
				const char *csd_ext = has_ext(ex, nex, VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME) ? VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME
				                      : has_ext(ex, nex, VK_NV_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME) ? VK_NV_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME : 0;
				int has_cm = has_ext(ex, nex, VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME), has_f8 = has_ext(ex, nex, VK_EXT_SHADER_FLOAT8_EXTENSION_NAME);
				fsr_dev = 1;
				fsr_13 = minor >= 3 && !rp_emu && !old_api; /* (the 1.3 struct is chained only then: below) */
				q.pNext = &f11; f11.pNext = &f12; f12.pNext = 0;
				if (fsr_13) { *tail = &f13s; tail = &f13s.pNext; }
				if (has_cm) { *tail = &cm_f; tail = &cm_f.pNext; }
				if (csd_ext) { *tail = &csd_f; tail = &csd_f.pNext; }
				if (has_f8) { *tail = &f8_f; tail = &f8_f.pNext; }
				feat2(phys, &q);
				fsr_i16 = q.features.shaderInt16; fsr_i64 = q.features.shaderInt64;
				f11.protectedMemory = 0; /* (a protected queue is not made) */
				f11.pNext = 0; f12.pNext = 0; f13s.pNext = 0;
				if (has_cm && cm_f.cooperativeMatrix && ndext < 40) { cm_f.cooperativeMatrixRobustBufferAccess = 0; dext[ndext++] = VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME; cm_f.pNext = f13.pNext; f13.pNext = &cm_f; }
				if (csd_ext && (csd_f.computeDerivativeGroupQuads || csd_f.computeDerivativeGroupLinear) && ndext < 40) { dext[ndext++] = csd_ext; csd_f.pNext = f13.pNext; f13.pNext = &csd_f; }
				if (has_f8 && f8_f.shaderFloat8 && ndext < 40) { dext[ndext++] = VK_EXT_SHADER_FLOAT8_EXTENSION_NAME; f8_f.pNext = f13.pNext; f13.pNext = &f8_f; }
				xrc_log("xrc: vulkan: FSR 4: device features for AMD's upscaler: int8 %u, float16 %u, 8-bit storage %u, int16 %u, int64 %u, "
				        "cooperative matrix %u, compute derivatives %u, float8 %u, subgroup size control %u, integer dot product %u\n",
				        f12.shaderInt8, f12.shaderFloat16, f12.storageBuffer8BitAccess, fsr_i16, fsr_i64, has_cm ? cm_f.cooperativeMatrix : 0,
				        csd_ext ? (csd_f.computeDerivativeGroupQuads | csd_f.computeDerivativeGroupLinear) : 0, has_f8 ? f8_f.shaderFloat8 : 0,
				        fsr_13 ? f13s.subgroupSizeControl : 0, fsr_13 ? f13s.shaderIntegerDotProduct : 0);
			}
		}
#endif
		free(ex);
		have_aniso = f2.features.samplerAnisotropy;
		{
			force_aniso = aniso_env();
			if (force_aniso) xrc_log("xrc: vk: anisotropic filtering %dx on every mipmapped texture%s\n", force_aniso, have_aniso ? "" : " (not supported by this GPU: off)");
		}
		have_bc = f2.features.textureCompressionBC;
		{ /* (vk_sm3.h: a texture read at one fixed point) */
			const char *e = xrc_getenv("XRC_SM3_FLAT_LOD");
			sm3_flat_lod = e && *e ? atoi(e) != 0 : !have_bc;
			if (sm3_flat_lod) xrc_log("xrc: vulkan: texture reads at one fixed point kept at their first level (%s)\n", e && *e ? "XRC_SM3_FLAT_LOD" : "a GPU without the BC formats");
		}
		if (!have_bc && f2.features.textureCompressionASTC_LDR) { /* (Android's GPUs: ASTC for the DXT textures, tex_astc.h) */
			VkFormatProperties fp;
			const char *e = xrc_getenv("XRC_VK_ASTC");
			VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
			vkGetPhysicalDeviceFormatProperties(phys, VK_FORMAT_ASTC_4x4_UNORM_BLOCK, &fp);
			have_astc = (fp.optimalTilingFeatures & need) == need && !(e && !atoi(e));
		}
		decl_formats_init();
		have_independent_blend = f2.features.independentBlend;
		have_fill_nonsolid = f2.features.fillModeNonSolid;
		{ /* only what is used */
			VkPhysicalDeviceFeatures want;
			memset(&want, 0, sizeof want);
			want.samplerAnisotropy = f2.features.samplerAnisotropy;
			want.textureCompressionBC = f2.features.textureCompressionBC;
			want.textureCompressionASTC_LDR = (VkBool32)have_astc;
			want.independentBlend = f2.features.independentBlend;
			want.fillModeNonSolid = f2.features.fillModeNonSolid;
			if (!xrc_getenv("XRC_VK_SKIP_LOAD") || atoi(xrc_getenv("XRC_VK_SKIP_LOAD"))) want.occlusionQueryPrecise = have_occ_precise = f2.features.occlusionQueryPrecise;
#ifndef XRC_NO_TOOLS
			if (xrc_tool_env("XRC_VK_DRAWTIME") || rpp_on > 1) want.pipelineStatisticsQuery = have_pstats = f2.features.pipelineStatisticsQuery;
#endif
			if (fsr_dev) { want.shaderInt16 = fsr_i16; want.shaderInt64 = fsr_i64; }
#ifdef XRC_LSFG_HERE
			if (fg.dev) {
				want.shaderStorageImageExtendedFormats = fg_want_f.shaderStorageImageExtendedFormats;
				want.shaderStorageImageWriteWithoutFormat = fg_want_f.shaderStorageImageWriteWithoutFormat;
				want.shaderStorageImageReadWithoutFormat = fg_want_f.shaderStorageImageReadWithoutFormat;
				want.shaderInt16 = fg_want_f.shaderInt16;
			}
#endif
			f2.features = want;
			memset((char *)&f13 + offsetof(VkPhysicalDeviceVulkan13Features, robustImageAccess), 0,
			       sizeof f13 - offsetof(VkPhysicalDeviceVulkan13Features, robustImageAccess));
			f13.dynamicRendering = !rp_emu;
			if (fsr_13) { /* (FSR 4.1: the 1.3 compute features) */
				f13.subgroupSizeControl = f13s.subgroupSizeControl;
				f13.computeFullSubgroups = f13s.computeFullSubgroups;
				f13.shaderIntegerDotProduct = f13s.shaderIntegerDotProduct;
				f13.shaderDemoteToHelperInvocation = f13s.shaderDemoteToHelperInvocation;
				f13.shaderZeroInitializeWorkgroupMemory = f13s.shaderZeroInitializeWorkgroupMemory;
				f13.maintenance4 = f13s.maintenance4;
				f13.synchronization2 = f13s.synchronization2;
			}
		}
		qi.queueFamilyIndex = qfam; qi.queueCount = 1; qi.pQueuePriorities = &prio;
		if (have_port) { port_f.pNext = f13.pNext; f13.pNext = &port_f; } /* (its features, enabled as they are: the rule) */
		/* (the features enabled: the 1.3 struct on 1.3; before it VK_KHR_dynamic_rendering's; with render passes neither -- the
		 * extensions' structs, chained on f13.pNext above, either way) */
		if (rp_emu) f2.pNext = f13.pNext;
		else if (old_api) { dr.pNext = f13.pNext; dr.dynamicRendering = 1; f2.pNext = &dr; }
		else f2.pNext = &f13;
		if (fsr_dev) { f12.pNext = f2.pNext; f11.pNext = &f12; f2.pNext = &f11; } /* (FSR 4.1: the 1.1 / 1.2 features, ahead of the rest) */
#ifdef XRC_LSFG_HERE
		if (fg.dev) { fg12.pNext = f2.pNext; f2.pNext = &fg12; }
#endif
		if (feat2_chain_ok()) di.pNext = &f2;
		else { f2.pNext = 0; di.pEnabledFeatures = &f2.features; } /* (a 1.0 instance without properties2: the core features alone) */
		di.queueCreateInfoCount = 1; di.pQueueCreateInfos = &qi;
		di.enabledExtensionCount = ndext; di.ppEnabledExtensionNames = dext;
		VKC(vkCreateDevice(phys, &di, 0, &vd));
		if (want_pw) vkWaitForPresentKHR_ = (PFN_vkWaitForPresentKHR)vkGetDeviceProcAddr(vd, "vkWaitForPresentKHR");
#if defined(__ANDROID__)
		if (want_gdt) gdt_refresh = (PFN_vkGetRefreshCycleDurationGOOGLE)vkGetDeviceProcAddr(vd, "vkGetRefreshCycleDurationGOOGLE");
#else
		(void)want_gdt;
#endif
		fprintf(stderr, "xrc: vulkan: present wait %s\n", vkWaitForPresentKHR_ ? "on" : "not available");
		if (want_dbc) vkr_vkCmdSetDepthBias2EXT = (PFN_vkCmdSetDepthBias2EXT)vkGetDeviceProcAddr(vd, "vkCmdSetDepthBias2EXT");
		LOG("xrc: vulkan: depth bias: %s\n", vkr_vkCmdSetDepthBias2EXT ? (dbc_rep == VK_DEPTH_BIAS_REPRESENTATION_FLOAT_EXT ? "VK_EXT_depth_bias_control, float" : "VK_EXT_depth_bias_control, unorm")
		                                     : dbias_mode() ? "scaled by the depth format" : "XRC_VK_DEPTH_BIAS=0 (2^24 for every format)");
	}
#define LD(f) f = (PFN_##f)vkGetDeviceProcAddr(vd, #f);
	VKD_FNS(LD)
#undef LD
#define LD(f) vkr_##f = (PFN_##f)vkGetDeviceProcAddr(vd, #f);
	CS_FNS(LD)
#undef LD
	if (no_push) {
		pd_real_begin = vkr_vkBeginCommandBuffer;
		vkr_vkBeginCommandBuffer = pd_emu_begin;
		vkr_vkCmdPushDescriptorSetKHR = pd_emu_push;
		pd_CreatePool = (PFN_vkCreateDescriptorPool)vkGetDeviceProcAddr(vd, "vkCreateDescriptorPool");
		pd_ResetPool = (PFN_vkResetDescriptorPool)vkGetDeviceProcAddr(vd, "vkResetDescriptorPool");
		pd_Alloc = (PFN_vkAllocateDescriptorSets)vkGetDeviceProcAddr(vd, "vkAllocateDescriptorSets");
		pd_Update = (PFN_vkUpdateDescriptorSets)vkGetDeviceProcAddr(vd, "vkUpdateDescriptorSets");
		pd_Bind = (PFN_vkCmdBindDescriptorSets)vkGetDeviceProcAddr(vd, "vkCmdBindDescriptorSets");
		if (!xrc_getenv("XRC_VK_PD_SYNC")) {
			pthread_t t;
			pd_async = xrc_thread_big(&t, pd_thread, 0) == 0;
			if (pd_async) pthread_detach(t);
		}
	}
	if (rp_emu) { /* (render passes for renderings: vk_rpemu.h) */
		if (!rp_install()) { fprintf(stderr, "xrc: vulkan: the render pass functions are missing: nothing is drawn\n"); plat_unusable("The GPU's Vulkan driver lacks render passes."); return 0; }
	} else if (old_api) { /* (the extension's names) */
		vkr_vkCmdBeginRendering = (PFN_vkCmdBeginRendering)vkGetDeviceProcAddr(vd, "vkCmdBeginRenderingKHR");
		vkr_vkCmdEndRendering = (PFN_vkCmdEndRendering)vkGetDeviceProcAddr(vd, "vkCmdEndRenderingKHR");
	}
	vkGetDeviceQueue(vd, qfam, 0, &queue);
#ifndef XRC_NO_TOOLS
	/* (only with XRC_VK_LOG, which reports them: reading the results back can block in a driver -- lavapipe waits there) */
	hitch_ms = xrc_tool_env("XRC_HITCH_MS") ? atof(xrc_tool_env("XRC_HITCH_MS")) : 0;
	if (hitch_ms) atexit(hitch_flush);
	/* (also for the fps report's GPU time: on in debug builds unless XRC_VK_GPU_TIME=0; not on a CPU device, lavapipe) */
	if ((xrc_tool_env("XRC_VK_LOG") || hitch_ms || ((!xrc_tool_env("XRC_VK_GPU_TIME") || atoi(xrc_tool_env("XRC_VK_GPU_TIME"))) && props.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU))
	    && props.limits.timestampComputeAndGraphics && props.limits.timestampPeriod > 0.0f) {
		VkQueryPoolCreateInfo qi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
		extern double xrc_gpu_ms_total;
		qi.queryType = VK_QUERY_TYPE_TIMESTAMP; qi.queryCount = 2 * NFRAMES;
		if (vkCreateQueryPool(vd, &qi, 0, &tspool) != VK_SUCCESS) tspool = VK_NULL_HANDLE;
		else if (xrc_gpu_ms_total < 0) xrc_gpu_ms_total = 0;
	}
	if (have_occ_precise) { /* (the color loads skipped) */
		VkQueryPoolCreateInfo qi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
		qi.queryType = VK_QUERY_TYPE_OCCLUSION; qi.queryCount = CV_Q * NFRAMES;
		if (vkCreateQueryPool(vd, &qi, 0, &cvpool) != VK_SUCCESS) cvpool = VK_NULL_HANDLE;
	}
	if ((xrc_tool_env("XRC_VK_PASSES") || hitch_ms || rpp_on) && props.limits.timestampComputeAndGraphics && props.limits.timestampPeriod > 0.0f) {
		VkQueryPoolCreateInfo qi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
		qi.queryType = VK_QUERY_TYPE_TIMESTAMP; qi.queryCount = 2 * PP_MAX * NFRAMES;
		if (vkCreateQueryPool(vd, &qi, 0, &ppool) != VK_SUCCESS) ppool = VK_NULL_HANDLE;
	}
	if (xrc_tool_env("XRC_VK_DRAWTIME") && props.limits.timestampComputeAndGraphics && props.limits.timestampPeriod > 0.0f) {
		VkQueryPoolCreateInfo qi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
		dt_every = (u32)atoi(xrc_tool_env("XRC_VK_DRAWTIME"));
		if (dt_every < 2) dt_every = 30;
		qi.queryType = VK_QUERY_TYPE_TIMESTAMP; qi.queryCount = DT_MAX * NFRAMES;
		if (vkCreateQueryPool(vd, &qi, 0, &dtpool) != VK_SUCCESS) dtpool = VK_NULL_HANDLE;
		if (dtpool && have_pstats) {
			qi.queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS;
			qi.pipelineStatistics = VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_VERTICES_BIT | VK_QUERY_PIPELINE_STATISTIC_VERTEX_SHADER_INVOCATIONS_BIT |
			                        VK_QUERY_PIPELINE_STATISTIC_CLIPPING_INVOCATIONS_BIT | VK_QUERY_PIPELINE_STATISTIC_CLIPPING_PRIMITIVES_BIT |
			                        VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT; /* (DT_NST, in this order) */
			if (xrc_tool_env("XRC_VK_DRAWOCC")) { qi.queryType = VK_QUERY_TYPE_OCCLUSION; qi.pipelineStatistics = 0; dt_qf = VK_QUERY_CONTROL_PRECISE_BIT; }
			if (vkCreateQueryPool(vd, &qi, 0, &dspool) != VK_SUCCESS) dspool = VK_NULL_HANDLE;
		}
		fprintf(stderr, "xrc: vulkan: draw times every %u frames%s\n", dt_every, dspool ? ", with pixel counts" : " (no pipeline statistics: no pixel counts)");
	}
#endif
	fprintf(stderr, "xrc: vulkan: %s (Vulkan %u.%u)%s\n", props.deviceName, VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion),
	        surface ? "" : ", no window");
	if (!have_bc) fprintf(stderr, "xrc: vulkan: no BC (DXT) textures on this GPU: decoded on the CPU instead\n");
#ifndef XRC_NO_TOOLS
	{ /* XRC_VK_DBG_OFF=mask (tools): the debug keys' shortcuts off from the start (bit b: F(b+1) -- 0x02 loadskip, 0x04 clears, 0x08
	   * copies, 0x10 merge, 0x20 zout, 0x40 zstore, 0x80 halffx) */
		const char *m = xrc_getenv("XRC_VK_DBG_OFF");
		if (m) { dbg_off = dbg_next = (unsigned)strtoul(m, 0, 0); fprintf(stderr, "xrc: debug: XRC_VK_DBG_OFF=0x%x\n", dbg_off); }
	}
#endif
	fmt_d24s8 = fmt_supports(VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) ? VK_FORMAT_D24_UNORM_S8_UINT : VK_FORMAT_D32_SFLOAT_S8_UINT;
	fmt_d24x8 = fmt_supports(VK_FORMAT_X8_D24_UNORM_PACK32, VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) ? VK_FORMAT_X8_D24_UNORM_PACK32 : VK_FORMAT_D32_SFLOAT;
	/* the descriptor set layout (push descriptors) and the pipeline layout */
	{
		VkDescriptorSetLayoutBinding b[22];
		VkDescriptorSetLayout sl[2];
		VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
		VkPipelineLayoutCreateInfo pi = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
		VkPushConstantRange pr = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, SM3_PUSH_SIZE};
		VkPipelineCacheCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
		/* set 0, pushed: the samplers (bindings 2-21, as the shaders number them); set 1, a set of each frame's bound
		 * with dynamic offsets: the vertex and the pixel shader's constants (bindings 0, 1). Apart, the samplers of
		 * consecutive draws -- the same for about half of them -- are pushed again only when they change (the push's
		 * state cache, vk_cs.h), where the constants' offsets, new at most draws, made every push differ before */
		memset(b, 0, sizeof b);
		for (k = 0; k < 20; k++) {
			b[k].binding = 2 + k;
			b[k].descriptorCount = 1;
			b[k].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
			b[k].stageFlags = k >= 16 ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
		}
		li.flags = no_push ? 0 : VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
		li.bindingCount = 20; li.pBindings = b;
		VKC(vkCreateDescriptorSetLayout(vd, &li, 0, &dsl));
		memset(b, 0, sizeof b);
		for (k = 0; k < 2; k++) {
			b[k].binding = k;
			b[k].descriptorCount = 1;
			b[k].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
			b[k].stageFlags = k == 0 ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_VERTEX_BIT; /* (1: also vk_velo.h's vertex shaders' last-frame constants) */
		}
		li.flags = 0;
		li.bindingCount = 2; li.pBindings = b;
		VKC(vkCreateDescriptorSetLayout(vd, &li, 0, &dsl_u));
		sl[0] = dsl; sl[1] = dsl_u;
		pi.setLayoutCount = 2; pi.pSetLayouts = sl;
		pi.pushConstantRangeCount = 1; pi.pPushConstantRanges = &pr;
		VKC(vkCreatePipelineLayout(vd, &pi, 0, &playout));
		ci.pInitialData = pc_load(&ci.initialDataSize);
		wu_cold = !ci.pInitialData; /* (the warm-up: a cold start) */
		if (ci.pInitialData) LOG("xrc: vulkan: pipeline cache %s loaded (%zu KB)\n", pc_path(), ci.initialDataSize / 1024);
		VKC(vkCreatePipelineCache(vd, &ci, 0, &pcache));
		atexit(pc_exit_save);
		free((void *)ci.pInitialData);
	}
	/* frames */
	{
		VkCommandPoolCreateInfo pi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
		pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
		pi.queueFamilyIndex = qfam;
		VKC(vkCreateCommandPool(vd, &pi, 0, &cpool));
		for (k = 0; k < NFRAMES; k++) {
			Frame *fr = &frames[k];
			VkCommandBufferAllocateInfo ai2 = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
			VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
			VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
			VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
			VkMemoryRequirements rq;
			ai2.commandPool = cpool; ai2.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ai2.commandBufferCount = 1;
			VKC(vkAllocateCommandBuffers(vd, &ai2, &fr->cb));
			VKC(vkCreateFence(vd, &fci, 0, &fr->fence));
			VKC(vkCreateSemaphore(vd, &sci, 0, &fr->acquired));
			bi.size = RING;
			bi.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
			VKC(vkCreateBuffer(vd, &bi, 0, &fr->ring));
			vkGetBufferMemoryRequirements(vd, fr->ring, &rq);
			fr->ring_mem = mem_alloc(rq, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 1);
			if (fr->ring_mem.block < 0) die("allocating the ring", VK_ERROR_OUT_OF_DEVICE_MEMORY);
			VKC(vkBindBufferMemory(vd, fr->ring, blocks[fr->ring_mem.block].mem, fr->ring_mem.off));
			fr->ring_map = (unsigned char *)blocks[fr->ring_mem.block].map + fr->ring_mem.off;
		}
		{ /* (each frame's constants set: its ring, offset 0 -- the draws' offsets are dynamic) */
			VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 2 * NFRAMES};
			VkDescriptorPoolCreateInfo dpi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
			VkDescriptorPool upool;
			dpi.maxSets = NFRAMES; dpi.poolSizeCount = 1; dpi.pPoolSizes = &ps;
			VKC(vkCreateDescriptorPool(vd, &dpi, 0, &upool));
			for (k = 0; k < NFRAMES; k++) {
				Frame *fr = &frames[k];
				VkDescriptorSetAllocateInfo ai3 = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
				VkDescriptorBufferInfo ub[2];
				VkWriteDescriptorSet uw[2];
				u32 j;
				ai3.descriptorPool = upool; ai3.descriptorSetCount = 1; ai3.pSetLayouts = &dsl_u;
				VKC(vkAllocateDescriptorSets(vd, &ai3, &fr->uset));
				memset(uw, 0, sizeof uw);
				for (j = 0; j < 2; j++) {
					ub[j].buffer = fr->ring; ub[j].offset = 0; ub[j].range = SM3_UBO_SIZE;
					uw[j].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; uw[j].dstSet = fr->uset; uw[j].dstBinding = j;
					uw[j].descriptorCount = 1; uw[j].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC; uw[j].pBufferInfo = &ub[j];
				}
				vkUpdateDescriptorSets(vd, 2, uw, 0, 0);
			}
		}
	}
	fi = 0;
	begin_frame();
	make_dummies();
	if (surface) make_swapchain();
	cs_start();
	return &vk_backend;
}
#endif
