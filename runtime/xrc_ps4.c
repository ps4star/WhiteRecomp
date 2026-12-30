/* xrc_ps4.c - the PS4 build's own pieces (tools/xrc_build.sh ps4, -DXRC_PS4; the rest of the port: xrc_ps4.h, and
 * #ifdef XRC_PS4 in xrc_rt.c / xrc_thread.c).
 *
 * Thread stacks. The system maps a thread's stack in the process's flexible memory -- a few hundred MB in all on the
 * console (and in shadPS4) -- and the translated code wants big stacks (it recurses as deep as the game, with bigger
 * frames: 64 MB on the other systems): the fourth guest thread's could not be mapped. Here every thread's stack is a
 * block of direct memory instead, given with pthread_attr_setstack: the game's main thread 64 MB (main below runs the
 * runtime's own main on such a thread), a guest thread 16 MB, a runtime thread 4 MB. A stack whose thread ended is
 * kept and used again -- not before two seconds have passed (its thread's last instructions run on it after it said it
 * was done). */
#ifdef XRC_PS4
#include <pthread.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include <orbis/libkernel.h>

typedef struct { void *p; size_t n; double at; } Spare;
static Spare spare[64];
static int nspare;
static pthread_mutex_t spare_mu = PTHREAD_MUTEX_INITIALIZER;
static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }

/* a stack of n bytes (a multiple of 64 KB): one kept from an ended thread, else new direct memory; 0: none */
void *xrc_ps4_stack(size_t n) {
	off_t phys = 0;
	void *q = 0;
	int k;
	double t = now_s();
	pthread_mutex_lock(&spare_mu);
	for (k = 0; k < nspare; k++)
		if (spare[k].n == n && t - spare[k].at > 2.0) { q = spare[k].p; spare[k] = spare[--nspare]; break; }
	pthread_mutex_unlock(&spare_mu);
	if (q) return q;
	if (sceKernelAllocateDirectMemory(0, (off_t)sceKernelGetDirectMemorySize(), n, 64u << 10, 0 /* WB_ONION */, &phys) != 0) return 0;
	if (sceKernelMapDirectMemory(&q, n, 0x03 /* CPU read / write */, 0, phys, 64u << 10) != 0) return 0;
	return q;
}
/* the stack of a thread that is ending (its last call): kept for another */
void xrc_ps4_stack_done(void *p, size_t n) {
	if (!p) return;
	pthread_mutex_lock(&spare_mu);
	if (nspare < (int)(sizeof spare / sizeof spare[0])) { spare[nspare].p = p; spare[nspare].n = n; spare[nspare].at = now_s(); nspare++; }
	pthread_mutex_unlock(&spare_mu);
}
/* big host blocks (the software renderer's images, 1 MB and up) in direct memory, zeroed: the libc heap is too small
 * for them. xrc_ps4_big_free: 1 if p was one (unmapped and released), else 0 */
static struct { void *p; off_t phys; size_t n; } big[4096];
static int nbig;
static pthread_mutex_t big_mu = PTHREAD_MUTEX_INITIALIZER;
void *xrc_ps4_big_alloc(size_t n) {
	off_t phys = 0;
	void *q = 0;
	n = (n + (64u << 10) - 1) & ~(size_t)((64u << 10) - 1);
	pthread_mutex_lock(&big_mu);
	if (nbig == (int)(sizeof big / sizeof big[0])) { pthread_mutex_unlock(&big_mu); return 0; }
	if (sceKernelAllocateDirectMemory(0, (off_t)sceKernelGetDirectMemorySize(), n, 64u << 10, 0 /* WB_ONION */, &phys) != 0) { pthread_mutex_unlock(&big_mu); return 0; }
	if (sceKernelMapDirectMemory(&q, n, 0x03 /* CPU read / write */, 0, phys, 64u << 10) != 0) { sceKernelReleaseDirectMemory(phys, n); pthread_mutex_unlock(&big_mu); return 0; }
	big[nbig].p = q; big[nbig].phys = phys; big[nbig].n = n; nbig++;
	pthread_mutex_unlock(&big_mu);
	memset(q, 0, n);
	return q;
}
int xrc_ps4_big_free(void *p) {
	int k;
	pthread_mutex_lock(&big_mu);
	for (k = 0; k < nbig; k++) if (big[k].p == p) {
		sceKernelMunmap(p, big[k].n);
		sceKernelReleaseDirectMemory(big[k].phys, big[k].n);
		big[k] = big[--nbig];
		pthread_mutex_unlock(&big_mu);
		return 1;
	}
	pthread_mutex_unlock(&big_mu);
	return 0;
}
/* pthread_create with a stack of n bytes from xrc_ps4_stack (attr: the caller's, or 0) */
int xrc_ps4_thread(pthread_t *t, pthread_attr_t *attr, size_t n, void *(*fn)(void *), void *arg, void **stack) {
	pthread_attr_t own;
	void *s = xrc_ps4_stack(n);
	int r;
	if (stack) *stack = s;
	if (!s) return -1;
	if (!attr) { pthread_attr_init(&own); attr = &own; }
	pthread_attr_setstack(attr, s, n);
	r = pthread_create(t, attr, fn, arg);
	if (attr == &own) pthread_attr_destroy(&own);
	if (r) xrc_ps4_stack_done(s, n);
	return r;
}

/* ---- the picture (sw_d3d9.c, the software renderer: its finished frames). VideoOut on the main bus at 1920x1080,
 * three linear A8R8G8B8 buffers in direct memory; each frame scaled into the next free one (nearest pixel, the game's
 * aspect kept: bars around) and flipped at the next vertical blank. */
int32_t sceVideoOutOpen(int32_t user, int32_t bus, int32_t index, const void *param);
int32_t sceVideoOutRegisterBuffers(int32_t h, int32_t start, void *const *addrs, int32_t n, const void *attr);
void sceVideoOutSetBufferAttribute(void *attr, uint32_t pixfmt, uint32_t tiling, uint32_t aspect, uint32_t w, uint32_t h, uint32_t pitch);
int32_t sceVideoOutSubmitFlip(int32_t h, int32_t idx, uint32_t mode, int64_t arg);
int32_t sceVideoOutIsFlipPending(int32_t h);
#define VO_W 1920
#define VO_H 1080
#define VO_N 3
static int vo_h = -1, vo_next;
static uint32_t *vo_fb[VO_N];
static int64_t vo_arg;
static void *vo_dmem(size_t n) {
	off_t phys = 0;
	void *q = 0;
	int r;
	n = (n + (2u << 20) - 1) & ~(size_t)((2u << 20) - 1); /* (whole 2 MB pages) */
	if ((r = sceKernelAllocateDirectMemory(0, (off_t)sceKernelGetDirectMemorySize(), n, 2u << 20, 3 /* WC_GARLIC */, &phys)) != 0) { fprintf(stderr, "xrc: ps4: display buffer: allocate %x\n", (unsigned)r); return 0; }
	if ((r = sceKernelMapDirectMemory(&q, n, 0x33 /* CPU + GPU read / write */, 0, phys, 2u << 20)) != 0) { fprintf(stderr, "xrc: ps4: display buffer: map %x\n", (unsigned)r); return 0; }
	return q;
}
int xrc_sw_show(const uint32_t *px, uint32_t w, uint32_t h, uint32_t pitch) {
	static uint8_t attr[64];
	static uint32_t *xmap;
	static uint32_t xmap_w, xmap_ow;
	uint32_t ow, oh, ox, oy, y, x, *fb;
	int k;
	if (vo_h == -2) return 1;
	if (vo_h < 0) {
		vo_h = sceVideoOutOpen(255, 0, 0, 0);
		if (vo_h < 0) { fprintf(stderr, "xrc: ps4: VideoOut did not open (%x): no picture\n", (unsigned)vo_h); vo_h = -2; return 1; }
		for (k = 0; k < VO_N; k++) if (!(vo_fb[k] = (uint32_t *)vo_dmem((size_t)VO_W * VO_H * 4))) { fprintf(stderr, "xrc: ps4: no memory for the display buffers\n"); vo_h = -2; return 1; }
		sceVideoOutSetBufferAttribute(attr, 0x80000000u /* A8R8G8B8 sRGB */, 1 /* linear */, 0, VO_W, VO_H, VO_W);
		k = sceVideoOutRegisterBuffers(vo_h, 0, (void *const *)vo_fb, VO_N, attr);
		fprintf(stderr, "xrc: ps4: VideoOut %d, %dx%d x%d buffers (register %d)\n", vo_h, VO_W, VO_H, VO_N, k);
		for (k = 0; k < VO_N; k++) memset(vo_fb[k], 0, (size_t)VO_W * VO_H * 4);
	}
	/* the frame's place: as large as fits, its aspect kept */
	if ((uint64_t)w * VO_H > (uint64_t)h * VO_W) { ow = VO_W; oh = (uint32_t)((uint64_t)h * VO_W / w); }
	else { oh = VO_H; ow = (uint32_t)((uint64_t)w * VO_H / h); }
	ox = (VO_W - ow) / 2; oy = (VO_H - oh) / 2;
	if (!xmap || xmap_w != w || xmap_ow != ow) {
		free(xmap);
		xmap = (uint32_t *)malloc(ow * sizeof(uint32_t));
		for (x = 0; x < ow; x++) xmap[x] = (uint32_t)((uint64_t)x * w / ow);
		xmap_w = w; xmap_ow = ow;
	}
	/* a buffer not on the screen nor waiting to be: at most VO_N - 1 flips pending */
	for (k = 0; k < 2000 && sceVideoOutIsFlipPending(vo_h) >= VO_N - 1; k++) usleep(500);
	fb = vo_fb[vo_next];
	for (y = 0; y < oh; y++) {
		const uint32_t *s = px + (size_t)((uint64_t)y * h / oh) * pitch;
		uint32_t *d = fb + (size_t)(oy + y) * VO_W + ox;
		for (x = 0; x < ow; x++) d[x] = s[xmap[x]] | 0xff000000u;
	}
	sceVideoOutSubmitFlip(vo_h, vo_next, 1 /* vsync */, ++vo_arg);
	vo_next = (vo_next + 1) % VO_N;
	return 1;
}

/* ---- the controller: player 1's DualShock 4 (scePad), in SDL's numbering for hle_dinput.c (XRC_PLATFORM_PAD): axes
 * 0/1 left stick, 2/3 right, 4/5 L2/R2; buttons 0 A (Cross), 1 B (Circle), 2 X (Square), 3 Y (Triangle), 4 Back
 * (the touch pad's click), 6 Start (Options), 7/8 L3/R3, 9/10 L1/R1, 11-14 the d-pad */
#include <orbis/Pad.h>
#include <orbis/UserService.h>
static int pad_h = -2; /* scePad's handle; -2 not opened yet, -1 none */
static OrbisPadData pad_d;
static double pad_at;
static short stick_v(uint8_t v) { int x = ((int)v - 128) * 258; return (short)(x < -32767 ? -32767 : x > 32767 ? 32767 : x); }
int xrc_android_player(short axis[6], unsigned char btn[15]) {
	static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
	double t = now_s();
	uint32_t b;
	pthread_mutex_lock(&mu);
	if (pad_h == -2) {
		int32_t user = -1;
		pad_h = -1;
		sceUserServiceInitialize(0);
		if (scePadInit() == 0 && sceUserServiceGetInitialUser(&user) == 0) pad_h = scePadOpen(user, 0, 0, 0);
		fprintf(stderr, "xrc: ps4: controller %s (user %d, handle %d)\n", pad_h >= 0 ? "opened" : "not opened", (int)user, pad_h);
		if (pad_h < 0) pad_h = -1;
	}
	if (pad_h >= 0 && t - pad_at > 0.002) { /* (read at most every 2 ms: the game asks per axis and button) */
		OrbisPadData d;
		if (scePadReadState(pad_h, &d) == 0) pad_d = d;
		pad_at = t;
	}
	b = pad_d.buttons;
	if (axis) {
		axis[0] = stick_v(pad_d.leftStick.x); axis[1] = stick_v(pad_d.leftStick.y);
		axis[2] = stick_v(pad_d.rightStick.x); axis[3] = stick_v(pad_d.rightStick.y);
		axis[4] = (short)(pad_d.analogButtons.l2 * 128); axis[5] = (short)(pad_d.analogButtons.r2 * 128);
	}
	if (btn) {
		btn[0] = !!(b & ORBIS_PAD_BUTTON_CROSS); btn[1] = !!(b & ORBIS_PAD_BUTTON_CIRCLE);
		btn[2] = !!(b & ORBIS_PAD_BUTTON_SQUARE); btn[3] = !!(b & ORBIS_PAD_BUTTON_TRIANGLE);
		btn[4] = !!(b & ORBIS_PAD_BUTTON_TOUCH_PAD); btn[5] = 0; btn[6] = !!(b & ORBIS_PAD_BUTTON_OPTIONS);
		btn[7] = !!(b & ORBIS_PAD_BUTTON_L3); btn[8] = !!(b & ORBIS_PAD_BUTTON_R3);
		btn[9] = !!(b & ORBIS_PAD_BUTTON_L1); btn[10] = !!(b & ORBIS_PAD_BUTTON_R1);
		btn[11] = !!(b & ORBIS_PAD_BUTTON_UP); btn[12] = !!(b & ORBIS_PAD_BUTTON_DOWN);
		btn[13] = !!(b & ORBIS_PAD_BUTTON_LEFT); btn[14] = !!(b & ORBIS_PAD_BUTTON_RIGHT);
	}
	pthread_mutex_unlock(&mu);
	return pad_h >= 0;
}
const char *xrc_android_player_name(void) { return "Wireless Controller"; }
void xrc_android_rumble(float strength, unsigned ms) {
	OrbisPadVibeParam v;
	(void)ms;
	if (pad_h < 0) return;
	v.lgMotor = v.smMotor = (uint8_t)(strength < 0 ? 0 : strength > 1 ? 255 : strength * 255.0f);
	scePadSetVibration(pad_h, &v);
}

/* the runtime's main (xrc_rt.c, renamed for the PS4 build) on a 64 MB stack */
int xrc_ps4_main(int argc, char **argv);
static int m_argc, m_ret;
static char **m_argv;
static void *main_thread(void *a) { (void)a; m_ret = xrc_ps4_main(m_argc, m_argv); return 0; }
int main(int argc, char **argv) {
	pthread_t t;
	m_argc = argc; m_argv = argv;
	if (xrc_ps4_thread(&t, 0, 64u << 20, main_thread, 0, 0) != 0) { fprintf(stderr, "xrc: ps4: no stack for the game's main thread\n"); return 1; }
	pthread_join(t, 0);
	return m_ret;
}
#endif
