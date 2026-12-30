/* xrc_wasm.c - the browser build's own pieces (tools/xrc_build.sh wasm: Emscripten, 64-bit WebAssembly, the game's
 * main on a worker -- PROXY_TO_PTHREAD -- and every thread a worker; the page: src/runtime/wasm/index.html).
 *   - the game's folder: /game, the web server's game/ (its list of files game/__manifest.txt: "path<TAB>size" lines),
 *     each file read where it is read (xrc_wasm_fs.cpp); the player's folder /WhiteRecomp (the C: drive, saves) in memory
 *   - the picture: the software renderer's frames (sw_d3d9.c) to the page's canvas
 *   - the keyboard: the page's key events (KeyboardEvent.code -> USB usage, as SDL's scancodes) to hle_dinput.c */
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include <emscripten/wasmfs.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

char *xrc_wasm_get_text(const char *url);
int xrc_wasm_add_file(const char *path, const char *url, double size);
void xrc_input_key(int scancode, int down);
void xrc_input_release_all(void);

static void mkdirs(char *p) { /* every folder of path p (a file's: not its last part) */
	char *s;
	for (s = p + 1; *s; s++)
		if (*s == '/') { *s = 0; mkdir(p, 0777); *s = '/'; }
}

/* before anything else in main: the folders */
void xrc_wasm_init(void) {
	char *m, *line, *next, path[1024], url[1024];
	int nf = 0;
	/* the player's folder in the browser's Origin Private File System (the saves, the .cfg, the log: kept from one visit
	 * to the next; index.html's Import / Export reach it there); XRC_WASM_NO_OPFS=1 (the page's query): in memory */
	{
		const char *e = getenv("XRC_WASM_NO_OPFS");
		int opfs = 0;
		if (!(e && *e == '1')) {
			backend_t ob = wasmfs_create_opfs_backend();
			opfs = ob && wasmfs_create_directory("/WhiteRecomp", 0777, ob) == 0;
		}
		if (!opfs) mkdir("/WhiteRecomp", 0777);
		fprintf(stderr, "xrc: wasm: the player's folder (saves): %s\n", opfs ? "the browser's storage (OPFS)" : "memory only");
	}
	mkdir("/WhiteRecomp/cdrive", 0777);
	mkdir("/game", 0777);
	if (!(m = xrc_wasm_get_text("game/__manifest.txt"))) { fprintf(stderr, "xrc: wasm: the server lists no game folder (game/__manifest.txt)\n"); return; }
	for (line = m; line && *line; line = next) {
		char *tab, *end;
		double size;
		next = strchr(line, '\n');
		if (next) *next++ = 0;
		if ((end = strchr(line, '\r'))) *end = 0;
		if (!(tab = strchr(line, '\t'))) continue;
		*tab = 0;
		size = strtod(tab + 1, 0);
		if (snprintf(path, sizeof path, "/game/%s", line) >= (int)sizeof path) continue;
		snprintf(url, sizeof url, "game/%s", line);
		mkdirs(path);
		if (xrc_wasm_add_file(path, url, size) == 0) nf++;
	}
	free(m);
	fprintf(stderr, "xrc: wasm: the game's folder: %d files\n", nf);
}

/* ---- the picture: each frame converted to RGBA in one of two buffers, handed to the page's thread (xrcPresent in
 * index.html draws it and clears the flag); a frame finished while the page still draws the last one is dropped */
static uint8_t *pic[2];
static size_t pic_n;
static int pic_cur;
static atomic_int pic_busy;
int xrc_sw_show(const uint32_t *px, uint32_t w, uint32_t h, uint32_t pitch) {
	uint32_t x, y;
	uint32_t *d;
	if (atomic_load(&pic_busy)) return 1;
	if (pic_n < (size_t)w * h * 4) {
		free(pic[0]); free(pic[1]);
		pic_n = (size_t)w * h * 4;
		pic[0] = (uint8_t *)malloc(pic_n); pic[1] = (uint8_t *)malloc(pic_n);
		if (!pic[0] || !pic[1]) { pic_n = 0; return 1; }
	}
	d = (uint32_t *)pic[pic_cur];
	for (y = 0; y < h; y++) {
		const uint32_t *s = px + (size_t)y * pitch;
		for (x = 0; x < w; x++) { uint32_t v = s[x]; *d++ = 0xff000000u | (v & 0x0000ff00u) | ((v >> 16) & 0xffu) | ((v & 0xffu) << 16); } /* (BGRA -> RGBA) */
	}
	atomic_store(&pic_busy, 1);
	MAIN_THREAD_ASYNC_EM_ASM({ if (Module.xrcPresent) Module.xrcPresent($0, $1, $2, $3); else Atomics.store(new Int32Array(wasmMemory.buffer), $3 / 4, 0); },
	                         (double)(uintptr_t)pic[pic_cur], (double)w, (double)h, (double)(uintptr_t)&pic_busy);
	pic_cur ^= 1;
	return 1;
}

/* thread names (Emscripten has no pthread_setname_np: its own call, the names the browser's tools show) */
#include <pthread.h>
#include <emscripten/threading.h>
int pthread_setname_np(pthread_t t, const char *name) { emscripten_set_thread_name(t, name); return 0; }

/* the guest call stacks of threads 1000..10ff (the page's console: Module._xrc_wasm_stacks() -- a stall's where) */
void xrc_print_thread_stack(uint32_t tid);
EMSCRIPTEN_KEEPALIVE void xrc_wasm_stacks(void) {
	uint32_t t;
	for (t = 0x1000; t < 0x1100; t += 4) xrc_print_thread_stack(t);
}

/* ---- the controller: the page's first gamepad (the Gamepad API, polled by index.html each animation frame), in SDL's
 * numbering for hle_dinput.c (XRC_PLATFORM_PAD) */
static volatile short pad_axis[6];
static volatile unsigned pad_btn;
static volatile int pad_on;
EMSCRIPTEN_KEEPALIVE void xrc_wasm_pad(int on, int lx, int ly, int rx, int ry, int lt, int rt, unsigned btn) {
	pad_axis[0] = (short)lx; pad_axis[1] = (short)ly; pad_axis[2] = (short)rx; pad_axis[3] = (short)ry; pad_axis[4] = (short)lt; pad_axis[5] = (short)rt;
	pad_btn = btn;
	pad_on = on;
}
int xrc_android_player(short axis[6], unsigned char btn[15]) {
	int k;
	if (axis) for (k = 0; k < 6; k++) axis[k] = pad_axis[k];
	if (btn) for (k = 0; k < 15; k++) btn[k] = (pad_btn >> k) & 1;
	return pad_on;
}
const char *xrc_android_player_name(void) { return "Gamepad"; }
void xrc_android_rumble(float strength, unsigned ms) {
	MAIN_THREAD_ASYNC_EM_ASM({ const p = navigator.getGamepads ? [...navigator.getGamepads()].find((g) => g && g.connected) : null;
		if (p && p.vibrationActuator) p.vibrationActuator.playEffect('dual-rumble', { duration: $1, strongMagnitude: $0, weakMagnitude: $0 }).catch(() => {}); },
		(double)strength, (double)(ms ? ms : 1000));
}

/* ---- the keyboard (index.html: the page's key events) */
/* (the in-game menu's first: F1 opens it, and while it is open every key is its -- as the desktop's, vk_d3d9.c boost_key;
 * a held key's repeats only for it, the game takes presses and releases) */
#include "xrc_menu.h"
void xrc_input_release_all(void);
void xrc_user32_mouse_release_all(void);
EMSCRIPTEN_KEEPALIVE void xrc_wasm_key(int scancode, int down, int repeat) {
	int was = xrc_menu_is_open();
	if (xrc_menu_key(scancode, down, repeat)) {
		if (!was && xrc_menu_is_open()) { xrc_input_release_all(); xrc_user32_mouse_release_all(); } /* (opened: nothing held for the game) */
		return;
	}
	if (!repeat) xrc_input_key(scancode, down);
}
/* the mouse over the canvas, for the menu only (phase 0 moved, 1 left click, 2 right click, 4 let go; x, y in the
 * canvas' CSS pixels of cw x ch): 1 when the menu took it */
EMSCRIPTEN_KEEPALIVE int xrc_wasm_mouse(int phase, double x, double y, double cw, double ch) {
	if (!xrc_menu_is_open()) return 0;
	xrc_menu_mouse(phase, (float)x, (float)y, (int)cw, (int)ch);
	return 1;
}
EMSCRIPTEN_KEEPALIVE void xrc_wasm_keys_up(void) { xrc_input_release_all(); }

/* clock_gettime (the link's -Wl,--wrap=clock_gettime, tools/xrc_build.sh wasm): the monotonic clock straight from
 * emscripten_get_now. Emscripten's own goes through a JS call taking a 64-bit pointer and a 64-bit precision (BigInt
 * conversions) that writes the result through the heap's views (checked for a grown memory each time): the game's
 * thread spent ~10% of a field frame in it (Brave profile 2026-12-20: waits, xrc_preempt, timeGetTime). */
#include <time.h>
int __real_clock_gettime(clockid_t id, struct timespec *ts);
int __wrap_clock_gettime(clockid_t id, struct timespec *ts) {
	if (id == CLOCK_MONOTONIC && ts) {
		double ms = emscripten_get_now();
		long long ns = (long long)(ms * 1e6);
		ts->tv_sec = (time_t)(ns / 1000000000);
		ts->tv_nsec = (long)(ns % 1000000000);
		return 0;
	}
	return __real_clock_gettime(id, ts);
}
#endif
