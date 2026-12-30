/* vblank.c - the display's refresh, for the frame limiter (ovr_game.c, XRC_FRAME_LIMIT builds).
 *
 * The limiter and the display each kept their own 60 Hz clock. When the limiter ran a hair faster than the refresh,
 * the swap chain's queue filled (FIFO) and every frame reached the screen up to two refreshes late: input lag at a
 * steady 60 fps, in and out as the two clocks drifted. Here a thread waits for each vertical blank of the monitor the
 * game's window is on (DXGI: IDXGIOutput::WaitForVBlank, windowed and fullscreen alike) and counts them; the limiter
 * releases each frame at a refresh, so there is one clock and the queue cannot creep up.
 *
 * Windows; Android from the Choreographer (below, 2026-12-08). (Linux drivers mostly have VK_KHR_present_wait: vk_d3d9.c.) XRC_VSYNC_LOCK=0: off (the limiter's own
 * clock, as before). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int xrc_vblank_start(void);
unsigned long long xrc_vblank_count(double *hz);

/* VSync (2026-12-23, the launcher's and the F1 menu's option; WhiteRecomp #89: with it forced on, streaming the game to
 * another computer paced it by the wrong display). XRC_VSYNC=0: the swap chain presents without waiting for the display
 * (vk_d3d9.c make_swapchain: IMMEDIATE, else MAILBOX -- read again between frames, so live), and the frame limiter
 * keeps the frame rate on its own clock: no vertical blank counted here is given to it. Unset or 1: as always.
 * (Here, not in vk_d3d9.c: the builds without Vulkan have the limiter and the menu too.) */
int xrc_vsync_free;   /* (the swap chain does not wait for the display) */
int xrc_vsync_forced; /* (off was asked for, but the display has nothing but VSync: the menu says so) */
int (*xrc_lsfg_state)(void); /* (frame generation, vk_lsfg.h, for the menu's row; 0: a build without it) */

#ifdef _WIN32
#define COBJMACROS
#include <windows.h>
#include <dxgi.h>
#include "xrc_rt.h"

static volatile LONG64 vb_n;      /* vertical blanks counted */
static volatile LONG64 vb_hz_x1k; /* the refresh rate measured, in mHz (0: not yet) */
static volatile LONG64 vb_last_q;  /* QueryPerformanceCounter at the last one counted */
static IDXGIOutput *output;
static HMONITOR out_mon, asked_mon; /* (output's; the one asked for -- not the same when DXGI does not list the window's) */
static LONGLONG min_gap; /* (QPC ticks: less than this between two vertical blanks is the same one) */
/* min_gap for output o: 2.5 ms, or half a refresh where that is less -- over 200 Hz (2026-12-24: on a 360 Hz display, 2.8 ms a
 * refresh, those that came a little early were taken for repeats: the rate measured low, the limiter off the display's) */
static void gap_for(IDXGIOutput *o, LONGLONG freq) {
	DXGI_OUTPUT_DESC d;
	DEVMODEW m;
	min_gap = freq / 400;
	memset(&m, 0, sizeof m);
	m.dmSize = sizeof m;
	if (IDXGIOutput_GetDesc(o, &d) == S_OK && EnumDisplaySettingsW(d.DeviceName, ENUM_CURRENT_SETTINGS, &m) && m.dmDisplayFrequency > 200 && m.dmDisplayFrequency < 2000)
		min_gap = freq / (2 * (LONGLONG)m.dmDisplayFrequency);
}

/* the DXGI output of the monitor the game's window is on (else the first one) */
static IDXGIOutput *find_output(HMONITOR want, HMONITOR *got) {
	static const GUID iid_factory1 = {0x770aae78, 0xf26f, 0x4dba, {0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87}};
	static HRESULT(WINAPI * create)(REFIID, void **);
	IDXGIFactory1 *f = 0;
	IDXGIAdapter1 *a;
	IDXGIOutput *o, *first = 0, *pick = 0;
	HMONITOR first_mon = 0;
	UINT i, j;
	if (!create) {
		HMODULE m = LoadLibraryA("dxgi.dll");
		if (m) *(FARPROC *)&create = GetProcAddress(m, "CreateDXGIFactory1");
		if (!create) return 0;
	}
	if (FAILED(create(&iid_factory1, (void **)&f))) return 0;
	for (i = 0; !pick && IDXGIFactory1_EnumAdapters1(f, i, &a) == S_OK; i++) {
		for (j = 0; !pick && IDXGIAdapter1_EnumOutputs(a, j, &o) == S_OK; j++) {
			DXGI_OUTPUT_DESC d;
			if (IDXGIOutput_GetDesc(o, &d) == S_OK && d.AttachedToDesktop) {
				if (d.Monitor == want) { pick = o; *got = d.Monitor; continue; }
				if (!first) { first = o; first_mon = d.Monitor; continue; }
			}
			IDXGIOutput_Release(o);
		}
		IDXGIAdapter1_Release(a);
	}
	IDXGIFactory1_Release(f);
	if (pick) { if (first) IDXGIOutput_Release(first); return pick; }
	*got = first_mon;
	return first;
}

static DWORD WINAPI vblank_thread(void *arg) {
	LARGE_INTEGER fq, t, t0;
	long long n0 = 0;
	DWORD last_check = 0;
	int fails = 0;
	(void)arg;
	QueryPerformanceFrequency(&fq);
	QueryPerformanceCounter(&t0);
	for (;;) {
		DWORD now = GetTickCount();
		if (!output || now - last_check > 1000) { /* (the window may move to another monitor) */
			HMONITOR m = MonitorFromWindow((HWND)xrc_view_window, MONITOR_DEFAULTTOPRIMARY);
			last_check = now;
			/* (2026-12-24: a monitor DXGI does not list -- asked for again only once the window is on another, not every
			 * second: each time walks all the graphics cards, and the rate was measured anew) */
			if (!output || (m != out_mon && m != asked_mon)) {
				asked_mon = m;
				HMONITOR got = 0;
				IDXGIOutput *o = find_output(m, &got);
				if (o) {
					if (output) IDXGIOutput_Release(output);
					output = o; out_mon = got;
					gap_for(o, fq.QuadPart);
					InterlockedExchange64(&vb_hz_x1k, 0); /* (measured again) */
					n0 = vb_n; QueryPerformanceCounter(&t0);
				}
			}
			if (!output) { Sleep(1000); continue; } /* (no display at all: a remote session) */
		}
		if (IDXGIOutput_WaitForVBlank(output) != S_OK) {
			/* (no vertical blank to wait for -- the monitor off, a remote session): not locked */
			if (++fails > 3) InterlockedExchange64(&vb_hz_x1k, 0);
			if (fails >= 60) { IDXGIOutput_Release(output); output = 0; out_mon = 0; fails = 0; Sleep(1000); continue; } /* (a second of it: the output is no longer good -- a mode change, the driver started again --: looked for again. 2026-12-24: the limiter stayed off the display's clock for good) */
			Sleep(16);
			continue;
		}
		fails = 0;
		QueryPerformanceCounter(&t);
		/* (WaitForVBlank returns at once when called within the blanking interval: the same vertical blank again.
		 * Counted twice, the rate came out 60.2-60.5 Hz on a 60 Hz display -- the limiter a little faster than it, the
		 * queue filling again. Under min_gap after the last one: the same one) */
		{
			static LONGLONG last;
			static int diag = -1;
			if (diag < 0) diag = xrc_getenv("XRC_HITCH_MS") != 0;
			/* (and, once the rate is known, under 60% of a refresh: in fullscreen the AMD driver's WaitForVBlank was
			 * suspected of returning twice a refresh, the limiter then faster than the display and the queue full) */
			LONG64 hzk = InterlockedCompareExchange64(&vb_hz_x1k, 0, 0);
			if (last && hzk > 0 && (double)(t.QuadPart - last) * (double)hzk < 0.6 * 1000.0 * (double)fq.QuadPart) {
				if (diag) fprintf(stderr, "xrc: vblank: at %llu us, %.2f ms after the last: under 60%% of a refresh, taken as the same one\n", xrc_now_us(), (double)(t.QuadPart - last) * 1000.0 / (double)fq.QuadPart);
				continue;
			}
			if (last && t.QuadPart - last < min_gap) {
				if (diag) fprintf(stderr, "xrc: vblank: at %llu us, %.2f ms after the last: taken as the same one\n", xrc_now_us(), (double)(t.QuadPart - last) * 1000.0 / (double)fq.QuadPart);
				continue;
			}
			if (diag && last && vb_hz_x1k && (double)(t.QuadPart - last) / (double)fq.QuadPart > 1.5 * 1000.0 / (double)vb_hz_x1k)
				fprintf(stderr, "xrc: vblank: at %llu us, %.2f ms after the last counted one (one or more not counted)\n", xrc_now_us(), (double)(t.QuadPart - last) * 1000.0 / (double)fq.QuadPart);
			last = t.QuadPart;
		}
		InterlockedExchange64(&vb_last_q, t.QuadPart);
		InterlockedIncrement64(&vb_n);
		/* the rate: over each 2 s or so (a vertical blank missed now and then counts it a little low: kept steady by
		 * averaging, and what it is for -- a multiple of the limit or not -- has a margin) */
		if (t.QuadPart - t0.QuadPart >= 2 * fq.QuadPart) {
			double hz = (double)(vb_n - n0) * (double)fq.QuadPart / (double)(t.QuadPart - t0.QuadPart);
			InterlockedExchange64(&vb_hz_x1k, (LONG64)(hz * 1000.0));
			{
				static int diag2 = -1;
				if (diag2 < 0) diag2 = xrc_getenv("XRC_HITCH_MS") != 0;
				if (diag2) fprintf(stderr, "xrc: vblank: %.2f Hz measured\n", hz);
			}
			n0 = vb_n; t0 = t;
		}
	}
	return 0;
}

int xrc_vblank_start(void) {
	static int started = -1;
	if (started < 0) {
		const char *e = xrc_getenv("XRC_VSYNC_LOCK");
		started = 0;
		if (!(e && !atoi(e)) && CreateThread(0, 0, vblank_thread, 0, 0, 0)) started = 1;
	}
	return started;
}
/* the vertical blanks so far, and the refresh rate (0: not known: the limiter keeps its own clock). None counted for
 * 100 ms: the rate 0 too. WaitForVBlank can block for good while the display changes mode (fullscreen on or off): the
 * count stopped, and the limiter, releasing frames only at a vertical blank, held the game -- a loading screen that
 * never ended. On its own clock until they come again (then locked again). */
unsigned long long xrc_vblank_count(double *hz) {
	static LARGE_INTEGER fq;
	static int stale;
	LARGE_INTEGER now;
	LONG64 last = InterlockedCompareExchange64(&vb_last_q, 0, 0);
	if (!fq.QuadPart) QueryPerformanceFrequency(&fq);
	QueryPerformanceCounter(&now);
	*hz = (double)InterlockedCompareExchange64(&vb_hz_x1k, 0, 0) / 1000.0;
	if (__atomic_load_n(&xrc_vsync_free, __ATOMIC_ACQUIRE)) { *hz = 0; return (unsigned long long)InterlockedCompareExchange64(&vb_n, 0, 0); } /* (VSync off: the limiter's own clock) */
	if (last && (now.QuadPart - last) * 10 > fq.QuadPart) {
		if (!stale) { stale = 1; fprintf(stderr, "xrc: vblank: none for %.0f ms: the limiter's own clock until they come again\n", (double)(now.QuadPart - last) * 1000.0 / (double)fq.QuadPart); }
		*hz = 0;
	} else if (stale) { stale = 0; fprintf(stderr, "xrc: vblank: counted again\n"); }
	return (unsigned long long)InterlockedCompareExchange64(&vb_n, 0, 0);
}
#elif defined(__ANDROID__)
/* Android (2026-12-08: AlbaRecomp #14 "the videos stutter every few seconds", Bink and MP4 alike; WhiteRecomp #65's log:
 * "frame limiter: on (no FIFO present with one frame queued at most)" -- the phone's swap chain has 4 images and no
 * present wait, so the limiter ran its own 60 Hz clock beside the display's: a frame held or doubled at each beat of
 * the two, every few seconds -- a 30 fps movie's cadence broken there). The display's vertical blanks from the
 * Choreographer: a thread with its own looper, each frame callback's frameTimeNanos the vsync's time (CLOCK_MONOTONIC,
 * the clock xrc_qpc runs on). Counted (xrc_vblank_count: FF13's limiter locks its releases to them) and as a grid on
 * xrc_qpc's clock (xrc_vblank_grid: XIII-2's). The period: the median of the last 15 intervals; a callback that came
 * late counts the vsyncs it spans. None for 100 ms (the app in the background): not known -- the limiter's own clock.
 * Only while a movie plays (hle_bink's per-frame calls in the last 250 ms: xrc_movie_frame_us): in the game a phone's
 * frames of 17-30 ms then waited for the next vertical blank (XIII-2's grid releases at one): 30 fps (2026-11-30, the
 * same for vsync pacing) -- a movie's frames are cheap. XRC_VSYNC_LOCK=2: always (a test). XRC_VSYNC_LOCK=0 /
 * XRC_VBLANK_GRID=0: off. */
#include <pthread.h>
#include <time.h>
#include <dlfcn.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include "xrc_rt.h"
unsigned long long xrc_qpc(void);
typedef struct AChoreographer AChoreographer;
typedef struct ALooper ALooper;
typedef void (*ChFrame64)(int64_t, void *);
typedef void (*ChFrame)(long, void *);
static AChoreographer *(*ch_inst)(void);
static void (*ch_post64)(AChoreographer *, ChFrame64, void *);
static void (*ch_post)(AChoreographer *, ChFrame, void *);
static ALooper *(*lp_prepare)(int);
static int (*lp_poll)(int, int *, int *, void **);
static AChoreographer *chor;
static pthread_mutex_t vb_m = PTHREAD_MUTEX_INITIALIZER;
static unsigned long long vb_n;  /* vertical blanks counted */
static long long vb_t;           /* the last one's time (ns, CLOCK_MONOTONIC; 0: none yet) */
static double vb_per;            /* the period (ns; 0: not known yet) */
static long long vb_iv[15];
static int vb_niv, vb_k;
static long long mono_ns(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (long long)ts.tv_sec * 1000000000ll + ts.tv_nsec; }
static int cmp_ll(const void *a, const void *b) { long long x = *(const long long *)a, y = *(const long long *)b; return x < y ? -1 : x > y; }
static void on_frame64(int64_t t, void *d);
static void on_frame(long t, void *d) { on_frame64((int64_t)t, d); }
static void repost(void) { if (ch_post64) ch_post64(chor, on_frame64, 0); else ch_post(chor, on_frame, 0); }
static void on_frame64(int64_t t, void *d) {
	(void)d;
	pthread_mutex_lock(&vb_m);
	if (vb_t && t > vb_t) {
		long long dt = t - vb_t, s[15];
		unsigned long long k = 1;
		if (dt >= 2000000ll && dt <= 50000000ll) { vb_iv[vb_k] = dt; vb_k = (vb_k + 1) % 15; if (vb_niv < 15) vb_niv++; }
		if (vb_niv >= 5) { memcpy(s, vb_iv, (size_t)vb_niv * sizeof s[0]); qsort(s, (size_t)vb_niv, sizeof s[0], cmp_ll); vb_per = (double)s[vb_niv / 2]; }
		if (vb_per > 0) { double r = (double)dt / vb_per; if (r >= 1.5) k = (unsigned long long)(r + 0.5); }
		vb_n += k;
		vb_t = t;
	} else if (!vb_t) { vb_n = 1; vb_t = t; }
	pthread_mutex_unlock(&vb_m);
	repost();
}
static void *vb_thread(void *a) {
	(void)a;
	lp_prepare(0);
	if (!(chor = ch_inst())) { xrc_log("xrc: vblank: no Choreographer on its thread: the frame limiter's own clock\n"); return 0; }
	repost();
	for (;;) lp_poll(-1, 0, 0, 0);
	return 0;
}
static int vb_begin(void) {
	static int started = -1;
	if (started < 0) {
		void *lib = dlopen("libandroid.so", RTLD_NOW);
		pthread_t th;
		started = 0;
		if (lib) {
			*(void **)&ch_inst = dlsym(lib, "AChoreographer_getInstance");
			*(void **)&ch_post64 = dlsym(lib, "AChoreographer_postFrameCallback64"); /* (API 29) */
			*(void **)&ch_post = dlsym(lib, "AChoreographer_postFrameCallback");     /* (API 24) */
			*(void **)&lp_prepare = dlsym(lib, "ALooper_prepare");
			*(void **)&lp_poll = dlsym(lib, "ALooper_pollOnce");
		}
		if (ch_inst && (ch_post64 || ch_post) && lp_prepare && lp_poll && pthread_create(&th, 0, vb_thread, 0) == 0) {
			pthread_detach(th);
			started = 1;
			xrc_log("xrc: vblank: the display's vertical blanks from the Choreographer\n");
		} else xrc_log("xrc: vblank: no Choreographer: the frame limiter's own clock\n");
	}
	return started;
}
extern volatile unsigned long long xrc_movie_frame_us;
unsigned long long xrc_now_us(void);
static void vb_read(unsigned long long *n, long long *t, double *per) {
	static int always = -1;
	unsigned long long mv = __atomic_load_n(&xrc_movie_frame_us, __ATOMIC_ACQUIRE);
	if (always < 0) { const char *e = xrc_getenv("XRC_VSYNC_LOCK"); always = e && atoi(e) == 2; }
	pthread_mutex_lock(&vb_m);
	*n = vb_n; *t = vb_t; *per = vb_per;
	pthread_mutex_unlock(&vb_m);
	if (!*t || mono_ns() - *t > 100000000ll) *per = 0; /* (none for 100 ms: not known) */
	if (!always && !(mv && xrc_now_us() - mv < 250000ull)) *per = 0; /* (no movie playing: not known) */
}
int xrc_vblank_start(void) {
	static int env = -1;
	if (env < 0) { const char *e = xrc_getenv("XRC_VSYNC_LOCK"); env = !(e && !atoi(e)); }
	return env && vb_begin();
}
unsigned long long xrc_vblank_count(double *hz) {
	unsigned long long n;
	long long t;
	double per;
	static int said;
	vb_read(&n, &t, &per);
	*hz = per > 0 && !__atomic_load_n(&xrc_vsync_free, __ATOMIC_ACQUIRE) ? 1e9 / per : 0; /* (VSync off: the limiter's own clock) */
	if (*hz > 0 && !said) { said = 1; xrc_log("xrc: vblank: %.3f Hz (the Choreographer's frames)\n", *hz); }
	return n;
}
#elif defined(__EMSCRIPTEN__)
/* The browser (2026-12-20): the display's refreshes from the page's requestAnimationFrame (wasm/index.html vbTick):
 * xrc_wasm_vb[0] counts them (a late callback counts the refreshes it spans), [1] the refresh rate in mHz (the median
 * of the last 15 intervals; 0 not known yet). Each one notifies [0] (Atomics.notify): the 1 ms timer that runs XIII's
 * frame pacer (hle_system.c, xrc_sleep_vblank) ticks at once, and the limiter locks its releases to them. A browser
 * worker's timed waits end on the system's timer tick (Windows: up to 15.6 ms, not 1): the pacer's 1 ms ticks came
 * ~3 ms apart on average and in bursts, the title screen at 38 fps instead of 60 (Brave). None for 100 ms (the tab
 * hidden: no callbacks): not known -- the limiter's own clock. XRC_VSYNC_LOCK=0: off. */
#include <stdint.h>
#include <emscripten.h>
#include "xrc_rt.h"
unsigned long long xrc_now_us(void);
volatile int32_t xrc_wasm_vb[2];
int xrc_vblank_start(void) {
	static int started = -1;
	if (started < 0) {
		const char *e = xrc_getenv("XRC_VSYNC_LOCK");
		started = !(e && !atoi(e));
		if (started) {
			MAIN_THREAD_ASYNC_EM_ASM({ Module.xrcVb = $0; }, (double)(uintptr_t)xrc_wasm_vb);
			xrc_log("xrc: vblank: the display's refreshes from the page (requestAnimationFrame)\n");
		}
	}
	return started;
}
unsigned long long xrc_vblank_count(double *hz) {
	static int32_t seen;
	static unsigned long long seen_at;
	static int said;
	int32_t n = __atomic_load_n(&xrc_wasm_vb[0], __ATOMIC_ACQUIRE), h = __atomic_load_n(&xrc_wasm_vb[1], __ATOMIC_ACQUIRE);
	unsigned long long now = xrc_now_us();
	if (n != seen || !seen_at) { seen = n; seen_at = now; }
	*hz = h > 0 && now - seen_at < 100000ull ? h / 1000.0 : 0;
	if (*hz > 0 && !said) { said = 1; xrc_log("xrc: vblank: %.3f Hz (the page's frames)\n", *hz); }
	return (unsigned long long)(uint32_t)n;
}
#else
int xrc_vblank_start(void) { return 0; }
unsigned long long xrc_vblank_count(double *hz) { *hz = 0; return 0; }
#endif
