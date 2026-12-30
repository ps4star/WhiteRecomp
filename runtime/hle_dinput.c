/* hle_dinput.c -- DirectInput 8 (DINPUT8.dll): the system keyboard and mouse, their states from the host window's
 * events (xrc_input_*: vk_d3d9.c's SDL window; without one, nothing is pressed); game controllers, on every target
 * (Windows too: SDL2 linked in -- sdl_static.c; no real DirectInput anywhere), from SDL's
 * GameController API (SDL2, loaded at the game's first EnumDevices), each shown to the game as the Xbox 360
 * controller's DirectInput device: any controller SDL knows (PlayStation, Switch, Xbox One / Series ...) gets the
 * Xbox 360 layout the game has buttons and prompts for.
 *
 * Objects are {vtable, kind} in guest memory; vtable slots are imports "IDirectInput8A::Method" /
 * "IDirectInputDevice8A::Method" (xrc_import_slot). Methods without their own function are accepted when they only
 * set something (DI_OK, arguments popped from the counts below); others stop the run with their name. */
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>
#include <time.h>
#include "xrc_rt.h"
#include "xrc_menu.h"
#include "xrc_env.h"
const char *xrc_sdl2_loaded(void); /* (xrc_rt.c) */

#define A(i) xrc_arg(c, (i))
#define RET(v, n) do { c->eax = (u32)(v); xrc_stdcall_ret(c, (n)); return; } while (0)
#define S(a) ((char *)(xrc_mem + (u32)(a)))

#define DI_OK 0u
#define DIERR_UNSUPPORTED 0x80004001u
#define DIERR_DEVICENOTREG 0x80040154u
#define DIERR_INVALIDPARAM 0x80070057u

#define I_DI8(X) X(QueryInterface, 3) X(AddRef, 1) X(Release, 1) X(CreateDevice, 4) X(EnumDevices, 5) \
	X(GetDeviceStatus, 2) X(RunControlPanel, 3) X(Initialize, 3) X(FindDevice, 4) X(EnumDevicesBySemantics, 6) \
	X(ConfigureDevices, 5)
#define I_DEV8(X) X(QueryInterface, 3) X(AddRef, 1) X(Release, 1) X(GetCapabilities, 2) X(EnumObjects, 4) \
	X(GetProperty, 3) X(SetProperty, 3) X(Acquire, 1) X(Unacquire, 1) X(GetDeviceState, 3) X(GetDeviceData, 5) \
	X(SetDataFormat, 2) X(SetEventNotification, 2) X(SetCooperativeLevel, 3) X(GetObjectInfo, 4) \
	X(GetDeviceInfo, 2) X(RunControlPanel, 3) X(Initialize, 4) X(CreateEffect, 5) X(EnumEffects, 4) \
	X(GetEffectInfo, 3) X(GetForceFeedbackState, 2) X(SendForceFeedbackCommand, 2) \
	X(EnumCreatedEffectObjects, 4) X(Escape, 2) X(Poll, 1) X(SendDeviceData, 5) X(EnumEffectsInFile, 5) \
	X(WriteEffectToFile, 5) X(BuildActionMap, 4) X(SetActionMap, 4) X(GetImageInfo, 2)
#define NAME(m, a) #m,
#define NARG(m, a) a,
static const char *const di8_m[] = {I_DI8(NAME)};
static const int di8_a[] = {I_DI8(NARG)};
static const char *const dev8_m[] = {I_DEV8(NAME)};
static const int dev8_a[] = {I_DEV8(NARG)};
#define N_DI8 (int)(sizeof di8_a / sizeof di8_a[0])
#define N_DEV8 (int)(sizeof dev8_a / sizeof dev8_a[0])

static u32 make_vtable(const char *iface, const char *const *m, int n) {
	u32 vt = xrc_heap_alloc(4u * (u32)n, 1);
	char nm[96];
	int k;
	for (k = 0; k < n; k++) {
		snprintf(nm, sizeof nm, "%s::%s", iface, m[k]);
		M32(vt + 4u * (u32)k) = xrc_import_slot("DINPUT8.dll", nm);
	}
	return vt;
}
enum { D_KEYBOARD = 1, D_MOUSE = 2, D_CONTROLLER = 3 };
static int trace_input(void); /* (XRC_TRACE_INPUT, below) */
static u32 vt_di8, vt_dev8;
static u32 new_obj(u32 *vt, const char *iface, const char *const *m, int n, u32 kind) {
	u32 o = xrc_heap_alloc(16, 1);
	if (!*vt) *vt = make_vtable(iface, m, n);
	M32(o) = *vt;
	M32(o + 4) = kind;
	M32(o + 8) = 1; /* refs */
	return o;
}

/* the generic method: accept the setters */
static int nargs_of(const char *name) {
	const char *m = strstr(name, "::");
	int k;
	if (!m) return -1;
	if (!strncmp(name, "IDirectInput8A::", 16)) { for (k = 0; k < N_DI8; k++) if (!strcmp(di8_m[k], m + 2)) return di8_a[k]; }
	else for (k = 0; k < N_DEV8; k++) if (!strcmp(dev8_m[k], m + 2)) return dev8_a[k];
	return -1;
}
/* (each import name's answer kept, by its pointer: imps[].name, fixed -- the string compares only once a name) */
static void m_generic(XCtx *c) {
	static struct { const char *p; int n; } gc[64];
	const char *name = xrc_cur_import, *m;
	unsigned s = (unsigned)(((uintptr_t)name >> 3) & 63);
	if (gc[s].p != name) {
		static const char *const accept[] = {"Set", "Acquire", "Unacquire", "Initialize", "SendForceFeedbackCommand", "Escape"};
		unsigned k;
		int n = nargs_of(name);
		m = strstr(name, "::");
		if (n < 0 || !m) xrc_fatal(c, "dinput: unknown method %s", name);
		for (k = 0; k < sizeof accept / sizeof accept[0] && strncmp(m + 2, accept[k], strlen(accept[k])); k++) {}
		if (k == sizeof accept / sizeof accept[0]) xrc_fatal(c, "dinput: %s is not implemented yet", name);
		gc[s].n = n;
		gc[s].p = name;
	}
	if (trace_input()) { /* (the setters the game calls on each device: the first few) */
		static int tn[64];
		if (tn[s]++ < 4) fprintf(stderr, "xrc: input: %s on device kind %u (object %08x)\n", name, strncmp(name, "IDirectInputDevice8A::", 22) ? 0u : M32(A(0) + 4), A(0));
	}
	RET(DI_OK, gc[s].n);
}

static void m_QueryInterface(XCtx *c) { M32(A(0) + 8)++; M32(A(2)) = A(0); RET(DI_OK, 3); }
static void m_AddRef(XCtx *c) { RET(++M32(A(0) + 8), 1); }
static void m_Release(XCtx *c) { u32 r = M32(A(0) + 8); if (r) M32(A(0) + 8) = --r; RET(r, 1); }

#define XRC_SDL_PAD 1 /* (every target, Windows too) */
#ifdef XRC_SDL_PAD
static int pad_create(u32 g, u32 out);
static int pad_enum(XCtx *c, u32 type, u32 cb, u32 ref, u32 flags);
static int pad_status(u32 g);
static void pad_caps(u32 p, int k);
int xrc_dinput_sdl_pads(void);
#endif
/* GUID_SysMouse {6F1D2B60-D5A0-11CF-BFC7-444553540000}, GUID_SysKeyboard {6F1D2B61-...} */
static void di_CreateDevice(XCtx *c) {
	u32 g = A(1), d1 = M32(g);
	u32 kind = d1 == 0x6f1d2b61u ? D_KEYBOARD : d1 == 0x6f1d2b60u ? D_MOUSE : 0;
#ifdef XRC_SDL_PAD
	if (pad_create(g, A(2))) RET(DI_OK, 4);
#endif
	if (!kind || M32(g + 4) != 0x11cfd5a0u) {
		fprintf(stderr, "xrc: DirectInput CreateDevice(%08x-...): no such device\n", d1);
		M32(A(2)) = 0;
		RET(DIERR_DEVICENOTREG, 4);
	}
	M32(A(2)) = new_obj(&vt_dev8, "IDirectInputDevice8A", dev8_m, N_DEV8, kind);
	if (trace_input()) fprintf(stderr, "xrc: input: CreateDevice(%s) -> object %08x\n", kind == D_MOUSE ? "the mouse" : "the keyboard", M32(A(2)));
	RET(DI_OK, 4);
}
static int sys_enum(XCtx *c, u32 type, u32 cb, u32 ref);
/* the system mouse and keyboard (as DirectInput lists them: sys_enum), then the game controllers */
static void di_EnumDevices(XCtx *c) {
	if (!sys_enum(c, A(1), A(2), A(3))) RET(DI_OK, 5); /* (the callback stopped) */
#ifdef XRC_SDL_PAD
	pad_enum(c, A(1), A(2), A(3), A(4));
#endif
	RET(DI_OK, 5);
}
static void di_GetDeviceStatus(XCtx *c) {
	u32 d1 = M32(A(1));
#ifdef XRC_SDL_PAD
	int st = pad_status(A(1));
	if (st >= 0) RET(st ? DI_OK : 1 /* DI_NOTATTACHED */, 2);
#endif
	RET(d1 == 0x6f1d2b61u || d1 == 0x6f1d2b60u ? DI_OK : 1 /* DI_NOTATTACHED */, 2);
}

/* DIDEVCAPS: dwSize dwFlags dwDevType dwAxes dwButtons dwPOVs ... */
static void dv_GetCapabilities(XCtx *c) {
	u32 p = A(1), kind = M32(A(0) + 4);
	u32 sz = M32(p);
	memset(xrc_mem + p + 4, 0, sz > 4 ? sz - 4 : 0);
	M32(p + 4) = 1; /* DIDC_ATTACHED */
#ifdef XRC_SDL_PAD
	if (kind == D_CONTROLLER) { pad_caps(p, (int)M32(A(0) + 12)); RET(DI_OK, 2); }
#endif
	M32(p + 8) = kind == D_KEYBOARD ? 0x413u : 0x112u;
	M32(p + 12) = kind == D_MOUSE ? 3 : 0;
	M32(p + 16) = kind == D_MOUSE ? 5 : 128;
	RET(DI_OK, 2);
}
static void dv_GetProperty(XCtx *c);
/* XRC_INPUT: scripted input for unattended runs (benchmarks): "secs:what,..." taps at seconds since the first device
 * read; what = kHH (a keyboard key, DIK code in hex), mN (mouse button N) or pN (game controller button N, hex: 0 A,
 * 1 B, 2 X, 3 Y, 4 LB, 5 RB, 6 Back, 7 Start; with XRC_PAD_VIRTUAL=1 pressed on SDL's virtual controller, so through SDL)
 * or aAVVVV (the game controller's SDL axis A, as read -- 0/1 left stick x/y, 2/3 right stick x/y, 4/5 the
 * triggers -- at the signed 16-bit value VVVV, hex: a27fff the right stick full right). A tap starts at the first read of its
 * device at or after its time (a loading stall does not lose it) and is held for 150 ms and at least 3 reads. what/secs: held
 * that long instead. q0: the game ended there as a player ends it (xrc_exit_now: the atexit handlers run -- the pipeline
 * cache's save at exit, tested by it; a test harness closing the window closes the tools build's console too, and
 * that ends it at once: on_console). */
static unsigned long long input_t0;
static u32 xrc_pad_taps; /* (pN: the game controller's button N, DirectInput numbering, held for this read) */
static int xrc_pad_axis_set[6]; static short xrc_pad_axis_val[6]; /* (aAVVVV: SDL axis A held at the signed value VVVV, this read) */
#define NTAPS 1024
#ifndef XRC_NO_TOOLS
/* XRC_WALK (tools builds, with XRC_INPUT set; from the issue #62 probe): an autopilot for unattended tests, steps by ';'
 * from XRC_WALK_AT seconds (XRC_INPUT's clock): "x,z" walks the field leader there with WASD relative to the camera
 * (the camera object [027ff554]: the leader at +0x9c..+0xa4, the eye at +0x1a8 / +0x1b0; reached within 0.8, "xrc: walk
 * STUCK" logged each 4 s without getting nearer); "Tn" waits n s; "Khh" taps the key DIK hh, "Bn" the game controller's
 * button n (hex, XRC_INPUT's pN numbering; held 0.08 s -- longer repeats in menus --, 0.4 s a step); "Gn" waits for the battle HUD, then n s more
 * (a battle's menus at a fixed time from its start, however long the way there took); "Mofs,len" logs the party data's
 * words ([0282b230] + ofs, hex), "Pofs,val" sets one (hex); "N" waits for the battle HUD to be gone; "Hhh,secs" holds
 * the key DIK hh (cut short by a battle); "Rn" traces the next n frames (XRC_TRACE_RT's lines). Logs "xrc: walk" lines. */
static u32 walk_pad; static double walk_pad_until;
int xrc_walk_idle; /* (the field idle: the zone manager's state 3 -- set each frame by ovr_game.c, XIII with Airship on) */
static void xrc_walk(u32 kind, u32 p, u32 n, double t) {
	static const char *w; static int init, idx, sub; static double t_step, at, last_t, best;
	const char *s; int k; char buf[64];
	if (!init) { init = 1; w = xrc_tool_env("XRC_WALK"); { const char *e = xrc_tool_env("XRC_WALK_AT"); at = e ? atof(e) : 0; }
		if (w && w[0] == '@') { /* (@path: the steps read from that file -- long walks; newlines and spaces ignored) */
			FILE *f = fopen(w + 1, "rb"); static char *fb; size_t m = 0; int ch;
			w = 0;
			if (f && (fb = (char *)malloc(1 << 16))) { while ((ch = fgetc(f)) != EOF && m < (1u << 16) - 1u) if (ch > ' ') fb[m++] = (char)ch; fb[m] = 0; w = fb; }
			if (f) fclose(f);
			xrc_log("xrc: walk: %u bytes of steps from the file\n", (unsigned)m);
		} }
	if (kind == D_CONTROLLER) { if (t < walk_pad_until) xrc_pad_taps |= walk_pad; return; }
	if (!w || kind != D_KEYBOARD || t < at || n < 0x40) return;
	{ u32 cam = M32(0x027ff554u); float x = 0, y = 0, z = 0, ex = 0, ez = 0, fx, fz, rx, rz, dx, dz, d, f, r;
	  if (cam >= 0x10000u && cam <= XRC_GUEST_SIZE - 0x200u) {
		memcpy(&x, xrc_mem + cam + 0x9c, 4); memcpy(&y, xrc_mem + cam + 0xa0, 4); memcpy(&z, xrc_mem + cam + 0xa4, 4);
		memcpy(&ex, xrc_mem + cam + 0x1a8, 4); memcpy(&ez, xrc_mem + cam + 0x1b0, 4);
	  }
	  for (s = w, k = 0; *s && k < idx; s++) if (*s == ';') k++;
	  if (!*s) { if (sub != -9) { xrc_log("xrc: walk done at %.2f %.2f %.2f, %.2f s\n", x, y, z, t); sub = -9; } return; }
	  for (k = 0; s[k] && s[k] != ';' && k < 63; k++) buf[k] = s[k];
	  buf[k] = 0;
	  if (buf[0] == 'K' || buf[0] == 'B') {
		unsigned v = (unsigned)strtoul(buf + 1, 0, 16);
		if (sub == 0) { t_step = t; sub = 1; xrc_log("xrc: walk %s at %.2f s\n", buf, t); if (buf[0] == 'B' && v < 32) { walk_pad = 1u << v; walk_pad_until = t + 0.08; } }
		if (buf[0] == 'K' && v < n && t - t_step < 0.08) M8(p + v) = 0x80;
		else if (t - t_step > 0.4) { idx++; sub = 0; }
		return;
	  }
	  if (buf[0] == 'M' || buf[0] == 'P') { /* Mofs,len: the party data's words ([0282b230] + ofs, hex) logged; Pofs,val: one set (hex) */
		u32 base = M32(0x0282b230u), ofs = (u32)strtoul(buf + 1, 0, 16), v = strchr(buf, ',') ? (u32)strtoul(strchr(buf, ',') + 1, 0, 16) : 0, k;
		if (base >= 0x10000u && base + ofs + v * (buf[0] == 'M') < XRC_GUEST_SIZE - 4u) {
			if (buf[0] == 'P') { M32(base + ofs) = v; xrc_log("xrc: walk P %08x+%x = %08x\n", base, ofs, v); }
			else for (k = 0; k < v; k += 32) xrc_log("xrc: walk M +%05x %08x %08x %08x %08x %08x %08x %08x %08x\n", ofs + k, M32(base + ofs + k), M32(base + ofs + k + 4), M32(base + ofs + k + 8), M32(base + ofs + k + 12), M32(base + ofs + k + 16), M32(base + ofs + k + 20), M32(base + ofs + k + 24), M32(base + ofs + k + 28));
		}
		idx++; sub = 0; return; }
	  if (buf[0] == 'R') { void xrc_trace_frames(unsigned n); xrc_trace_frames((unsigned)atoi(buf + 1)); xrc_log("xrc: walk R%s at %.2f s\n", buf + 1, t); idx++; sub = 0; return; } /* Rn: XRC_TRACE_RT's trace for the next n frames */
	  if (buf[0] == 'N') { extern int xrc_gui_battle_up(void); /* N: wait for the battle HUD to be gone */
		if (!xrc_gui_battle_up()) { xrc_log("xrc: walk: no battle HUD at %.2f s\n", t); idx++; sub = 0; }
		return; }
	  if (buf[0] == 'H') { /* Hhh,secs: hold the key DIK hh (hex) that long */
		unsigned v = (unsigned)strtoul(buf + 1, 0, 16);
		if (sub == 0) { t_step = t; sub = 1; xrc_log("xrc: walk %s at %.2f s\n", buf, t); }
		{ extern int xrc_gui_battle_up(void); if (xrc_gui_battle_up()) { idx++; sub = 0; return; } } /* (cut short by a battle) */
		if (t - t_step < (strchr(buf, ',') ? atof(strchr(buf, ',') + 1) : 1.0)) { if (v < n) M8(p + v) = 0x80; }
		else { idx++; sub = 0; }
		return; }
	  if (buf[0] == 'G') { extern int xrc_gui_battle_up(void);
		if (sub == 0) { if (!xrc_gui_battle_up()) return; t_step = t; sub = 1; xrc_log("xrc: walk: the battle HUD up at %.2f s\n", t); }
		if (t - t_step >= atof(buf + 1)) { idx++; sub = 0; }
		return; }
	  if (buf[0] == 'A') { extern int xrc_gui_battle_up(void); /* An: up to n s for a battle; one there, Enter tapped each 1.5 s
		                                                   (auto-battle, a game over's retry) until its HUD is gone 4 s */
		static double a_tap, a_gone; static int a_in;
		int up = xrc_gui_battle_up();
		if (sub == 0) { t_step = t; sub = 1; a_in = 0; a_tap = 0; a_gone = t; xrc_log("xrc: walk %s at %.2f s\n", buf, t); }
		if (up) { a_gone = t; if (!a_in) { a_in = 1; xrc_log("xrc: walk: battle at %.2f s\n", t); } }
		static int a_n;
		if (a_in && t - a_tap > 1.5) { a_tap = t; a_n++; }
		if (a_in && t - a_tap < 0.08) { u32 key = a_n % 8 == 7 ? 0x0fu : 0x1cu; if (key < n) M8(p + key) = 0x80; } /* (each 8th: Tab -- a paradigm
		                                                                               tutorial waits for a shift) */
		if ((a_in && t - a_gone > 4.0) || (!a_in && t - t_step >= atof(buf + 1)) || t - t_step > 300.0) {
			xrc_log("xrc: walk %s: %s at %.2f s\n", buf, a_in ? (t - t_step > 300.0 ? "battle TIMEOUT" : "battle over") : "no battle", t); idx++; sub = 0; }
		return; }
	  if (buf[0] == 'I') { extern int xrc_gui_battle_up(void); extern int xrc_walk_idle; /* In: up to n s for the field to be idle */
		static double i_poke; /* (each 6 s not idle: Enter, 3 s later Backspace -- a primer's page, a save station's menu) */
		if (sub == 0) { t_step = t; sub = 1; i_poke = t; }
		if (!xrc_gui_battle_up() && t - i_poke > 6.0) i_poke = t;
		if (t - i_poke > 0.5 && t - i_poke < 0.58 && 0x1cu < n && !xrc_walk_idle) M8(p + 0x1cu) = 0x80;
		if (t - i_poke > 3.5 && t - i_poke < 3.58 && 0x0eu < n && !xrc_walk_idle) M8(p + 0x0eu) = 0x80;
		if ((xrc_walk_idle && !xrc_gui_battle_up()) || t - t_step >= atof(buf + 1)) { xrc_log("xrc: walk %s: %s at %.2f s\n", buf, xrc_walk_idle ? "idle" : "TIMEOUT", t); idx++; sub = 0; }
		return; }
	  if (buf[0] == 'J') { /* Jstep,count: back to step `step` (0-based), count times in all */
		static int j_left[256]; static unsigned char j_set[256];
		int to = atoi(buf + 1), cnt = strchr(buf, ',') ? atoi(strchr(buf, ',') + 1) : 1, me = idx & 255;
		if (!j_set[me]) { j_set[me] = 1; j_left[me] = cnt; }
		if (j_left[me]-- > 0) { xrc_log("xrc: walk J%d (%d left) at %.2f s\n", to, j_left[me], t); idx = to; } else { j_set[me] = 0; idx++; }
		sub = 0; return; }
	  if (buf[0] == 'T') { if (sub == 0) { t_step = t; sub = 1; } if (t - t_step >= atof(buf + 1)) { xrc_log("xrc: walk %s done at %.2f %.2f %.2f, %.2f s\n", buf, x, y, z, t); idx++; sub = 0; } return; }
	  if (x == 0.0f && z == 0.0f) return;
	  { float wx = (float)atof(buf), wz = (float)atof(strchr(buf, ',') ? strchr(buf, ',') + 1 : buf);
	    dx = wx - x; dz = wz - z; d = sqrtf(dx * dx + dz * dz);
	    static int stuck;
	    if (sub == 0) { sub = 1; best = d; last_t = t; stuck = 0; xrc_log("xrc: walk to %.2f %.2f from %.2f %.2f %.2f, %.2f s\n", wx, wz, x, y, z, t); }
	    if (d < 0.8f) { idx++; sub = 0; return; }
	    if (d < best - 0.2f) { best = d; last_t = t; }
	    else if (t - last_t > 4.0) { /* (three STUCKs: the step given up, the next one taken) */
		xrc_log("xrc: walk STUCK at %.2f %.2f %.2f to %.2f %.2f, %.2f s\n", x, y, z, wx, wz, t); last_t = t;
		if (++stuck >= 3) { idx++; sub = 0; return; }
	    }
	    fx = x - ex; fz = z - ez; f = sqrtf(fx * fx + fz * fz); if (f < 1e-3f) return; fx /= f; fz /= f;
	    rx = -fz; rz = fx;
	    f = (dx * fx + dz * fz) / d; r = (dx * rx + dz * rz) / d;
	    { static int keys; static double kt = -1; /* (the keys chosen again every 0.1 s, held between) */
	      if (kt < 0 || t - kt >= 0.1 || t < kt) { kt = t; keys = (f > 0.38f) | (f < -0.38f) << 1 | (r > 0.38f) << 2 | (r < -0.38f) << 3; }
	      if (keys & 1) M8(p + 0x11) = 0x80;
	      if (keys & 2) M8(p + 0x1f) = 0x80;
	      if (keys & 4) M8(p + 0x20) = 0x80;
	      if (keys & 8) M8(p + 0x1e) = 0x80; } } }
}
#endif
void xrc_dinput_scripted(u32 kind, u32 p, u32 n) {
	static const char *script;
	static int read;
	static double start[NTAPS];
	static int reads[NTAPS];
	const char *s;
	struct timespec ts;
	double t;
	int i;
	if (!read) { script = xrc_tool_env("XRC_INPUT"); read = 1; }
	if (!script) return;
	if (kind == D_CONTROLLER) memset(xrc_pad_axis_set, 0, sizeof xrc_pad_axis_set); /* (aAVVVV: set again below while held) */
	clock_gettime(CLOCK_MONOTONIC, &ts);
	{ /* (XRC_BENCH: on its stepped clock -- the same frame every run) */
		extern int xrc_bench_on(void);
		extern unsigned long long xrc_qpc(void);
		unsigned long long ms = xrc_bench_on() ? xrc_qpc() / 10000ull : (unsigned long long)ts.tv_sec * 1000 + (unsigned long long)ts.tv_nsec / 1000000;
		if (!input_t0) input_t0 = ms ? ms : 1;
		t = ((double)ms - (double)input_t0) / 1000.0;
	}
	for (s = script, i = 0; *s && i < NTAPS; i++) {
		char *e;
		double at = strtod(s, &e);
		unsigned v;
		char w;
		int mine;
		double hold;
		if (*e != ':') break;
		w = e[1];
		v = (unsigned)strtoul(e + 2, &e, 16);
		hold = 0.15;
		if (*e == '/') hold = strtod(e + 1, &e); /* (secs:kHH/dur: held for dur seconds) */
		mine = (w == 'k' && kind == D_KEYBOARD && v < n) || (w == 'm' && kind == D_MOUSE && 12 + v < n) ||
		       (w == 'p' && kind == D_CONTROLLER && v < 32) || (w == 'a' && kind == D_CONTROLLER && (v >> 16) < 6);
		if (w == 'q' && t >= at) {
			extern void xrc_exit_now(int code);
			fprintf(stderr, "xrc: input: the game ended (XRC_INPUT q at %.1f s)\n", at);
			xrc_exit_now(0);
		}
		if (mine && t >= at && reads[i] >= 0) {
			if (!reads[i]) {
				start[i] = t;
				if (xrc_tool_env("XRC_TRACE_TAPS")) fprintf(stderr, "xrc: input tap %c%x (at %.1f s) at %.2f s\n", w, v, at, t);
			}
			if (t < start[i] + hold || reads[i] < 3) {
				reads[i]++;
				if (w == 'p') xrc_pad_taps |= 1u << v;
				else if (w == 'a') { xrc_pad_axis_set[v >> 16] = 1; xrc_pad_axis_val[v >> 16] = (short)(v & 0xffffu); }
				else M8(p + (w == 'k' ? v : 12 + v)) = 0x80;
			} else reads[i] = -1; /* done */
		}
		if (*e != ',') break;
		s = e + 1;
	}
#ifndef XRC_NO_TOOLS
	xrc_walk(kind, p, n, t);
#endif
}
/* host input: the window's keyboard and mouse (vk_d3d9.c feeds SDL events here); the devices' states read it */
static volatile u8 host_keys[256], host_mb[8];
/* pressed since the device's last read: reported down at least once, so a press and release between two reads (the
 * game reads once a frame) is not lost */
static volatile u8 host_keys_hit[256], host_mb_hit[8];
static volatile int host_dx, host_dy, host_dz;
/* SDL scancodes (USB usage ids) -> DIK codes */
static int dik_of(int sc) {
	static const u8 az[26] = {0x1e, 0x30, 0x2e, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,
	                          0x31, 0x18, 0x19, 0x10, 0x13, 0x1f, 0x14, 0x16, 0x2f, 0x11, 0x2d, 0x15, 0x2c};
	static const u8 t40[] = {0x1c, 0x01, 0x0e, 0x0f, 0x39, 0x0c, 0x0d, 0x1a, 0x1b, 0x2b, 0x2b, 0x27, 0x28, 0x29, 0x33, 0x34, 0x35, 0x3a, /* 40..57 */
	                         0x3b, 0x3c, 0x3d, 0x3e, 0x3f, 0x40, 0x41, 0x42, 0x43, 0x44, 0x57, 0x58,                            /* F1..F12 */
	                         0xb7, 0x46, 0xc5, 0xd2, 0xc7, 0xc9, 0xd3, 0xcf, 0xd1, 0xcd, 0xcb, 0xd0, 0xc8,                      /* 70..82 */
	                         0x45, 0xb5, 0x37, 0x4a, 0x4e, 0x9c, 0x4f, 0x50, 0x51, 0x4b, 0x4c, 0x4d, 0x47, 0x48, 0x49, 0x52, 0x53}; /* 83..99 */
	static const u8 mods[8] = {0x1d, 0x2a, 0x38, 0xdb, 0x9d, 0x36, 0xb8, 0xdc}; /* 224..231 */
	if (sc >= 4 && sc <= 29) return az[sc - 4];
	if (sc >= 30 && sc <= 38) return 0x02 + sc - 30; /* 1..9 */
	if (sc == 39) return 0x0b;
	if (sc >= 40 && sc < 40 + (int)sizeof t40) return t40[sc - 40];
	if (sc >= 224 && sc <= 231) return mods[sc - 224];
	return 0;
}
/* XRC_TRACE_INPUT=1 (tools builds): the window's keys and buttons as they come, and each change the game reads */
static int trace_input(void) { static int t = -1; if (t < 0) t = xrc_tool_env("XRC_TRACE_INPUT") != 0; return t; }
/* ---- Input Map (the launcher's Input Map tab), keyboard: XRC_KEY_MAP=G=P,... -- the window's key P acts as the game's
 * key G (SDL scancodes, USB usage ids); a key not named acts as itself. The launcher swaps (the key that acted as G
 * then acts as what P did), so every key the game knows stays reachable. A game key held while any key acting as it
 * is down. Read once, at the first key. (Boosters' F-keys, F11 and F12 are taken before this: the keys themselves.) */
static u8 km_game[256];
static int km_on = -1;
static u8 km_down[256];
static void key_map_init(void) {
	const char *e = xrc_getenv("XRC_KEY_MAP");
	int i, n = 0;
	for (i = 0; i < 256; i++) km_game[i] = (u8)i;
	while (e && *e) {
		char *q;
		long g = strtol(e, &q, 10), p;
		if (q == e || *q != '=') break;
		e = q + 1;
		p = strtol(e, &q, 10);
		if (q == e) break;
		if (g > 0 && g < 256 && p > 0 && p < 256 && g != p) { km_game[p] = (u8)g; n++; }
		e = q;
		if (*e != ',') break;
		e++;
	}
	km_on = n > 0;
	if (n) xrc_log("xrc: input map: %d keys remapped (XRC_KEY_MAP)\n", n);
}
void xrc_input_key(int scancode, int down) {
	int k, sc = scancode;
	if (km_on < 0) key_map_init();
	if (km_on && scancode > 0 && scancode < 256) { /* (the Input Map: the game's key this one acts as, down while any key acting as it is) */
		int i, any = down != 0;
		km_down[scancode] = (u8)any;
		sc = km_game[scancode];
		for (i = 1; i < 256 && !any; i++) any = km_game[i] == sc && km_down[i];
		down = any;
	}
	k = dik_of(sc);
	if (trace_input()) fprintf(stderr, "xrc: input: window key scancode %d (as %d) %s -> DIK %02x\n", scancode, sc, down ? "down" : "up", k);
	if (k) { host_keys[k] = down ? 0x80 : 0; if (down) host_keys_hit[k] = 0x80; }
}
void xrc_input_mouse(int dx, int dy, int dz) { static float ax, ay; host_dx += xrc_mouse_scale(dx, &ax); host_dy += xrc_mouse_scale(dy, &ay); host_dz += dz; } /* (XRC_MOUSE_SENS) */
void xrc_input_button(int b, int down) {
	if (trace_input()) fprintf(stderr, "xrc: input: window mouse button %d %s\n", b, down ? "down" : "up");
	if (b >= 1 && b <= 8) { /* (SDL: 1 left 2 middle 3 right) */
		int i = (b == 2 ? 3 : b == 3 ? 2 : b) - 1;
		host_mb[i] = down ? 0x80 : 0;
		if (down) host_mb_hit[i] = 0x80;
	}
}
void xrc_input_release_all(void) { memset((void *)host_keys, 0, sizeof host_keys); memset((void *)host_mb, 0, sizeof host_mb); xrc_boost_release_all(); }
int xrc_input_dik_down(int dik) { return dik > 0 && dik < 256 && host_keys[dik]; }
/* ============================================================================ Photo Mode (XIII, 2026-12-11)
 * The F1 menu's PHOTO MODE rows (not kept in the .cfg: off at each start). Both live (xrc_env_gen).
 *   FREE CAMERA (XRC_FREE_CAMERA=1): the view leaves the game's camera -- vk_photo.h moves it (the renderer: every 3D
 *     draw's view-projection replaced). Keyboard: W A S D move, Q / E (or Ctrl / Space) down / up, Shift faster, Alt
 *     slower, mouse or the arrow keys look, R back to the game's camera. Controller: left stick move, right stick look,
 *     LT / RT down / up, LS (click) faster, Y back to the game's camera. Meanwhile the game gets no keys, mouse or
 *     controller (a neutral state): the party stands still.
 *   CINEMATOGRAPHY (XRC_CINEMA=1): the world held -- the update phases stepped by 0 (ovr_game.c bst_update asks
 *     xrc_photo_step): the party, enemies, effects and the game's camera keep their pose and animation frame. Period
 *     (or the controller's D-pad right) steps one frame on, Slash held (D-pad up held) plays at a quarter speed, Comma
 *     held (D-pad down) at full speed -- the frame to keep is scrubbed to, forward only (the game cannot run back).
 *     Per character (ovr_game.c pose_*, 12-11): Semicolon (D-pad left) picks the next character, Apostrophe (X) holds
 *     its pose or lets it go -- held, it keeps that frame while the world runs --, '[' / ']' (LB / RB) held move a held
 *     one's animation back / forward a frame each frame (Shift: 5), Backslash lets all go.
 * The controller is read where the game reads it (pad_state): xrc_photo_pad; the keys and mouse here as they come. */
static int ph_cam_on, ph_cine_on;
static unsigned ph_g = ~0u;
static void ph_env(void) {
#ifndef XRC_NO_TOOLS
	{ /* (tools, XRC_PHOTO_TEST=cine_s,cam_s: Cinematography, then the free camera, turned on that many seconds after the first look -- tests) */
		static int st = -1;
		static double c1, c2;
		static unsigned long long t0;
		if (st < 0) { const char *e = xrc_tool_env("XRC_PHOTO_TEST"); st = e && sscanf(e, "%lf,%lf", &c1, &c2) == 2 ? 0 : 3; t0 = xrc_now_us(); }
		if (st < 2) {
			double t = (double)(xrc_now_us() - t0) / 1e6;
			if (st == 0 && t >= c1) { xrc_setenv("XRC_CINEMA", "1", 1); st = 1; }
			if (st == 1 && t >= c2) { xrc_setenv("XRC_FREE_CAMERA", "1", 1); st = 2; }
		}
	}
#endif
	if (XRC_ENV_CHANGED(ph_g) || ph_g == ~0u) {
		const char *a = xrc_getenv("XRC_FREE_CAMERA"), *b = xrc_getenv("XRC_CINEMA");
		int ca = a && *a && *a != '0', cb = b && *b && *b != '0';
		if (ca != ph_cam_on || cb != ph_cine_on) xrc_log("xrc: photo mode: free camera %s, cinematography %s\n", ca ? "on" : "off", cb ? "on (the world held)" : "off");
		ph_cam_on = ca; ph_cine_on = cb;
	}
}
int xrc_photo_cam(void) { ph_env(); return ph_cam_on && !xrc_menu_is_open(); }
int xrc_photo_cine(void) { ph_env(); return ph_cine_on; }
static volatile float ph_pad[6]; /* (lx ly rx ry, lt rt: -1..1 / 0..1, a dead zone taken off) */
static volatile unsigned ph_pad_btn; /* (1 Y, 2 LS, 4 D-pad right, 8 D-pad up, 16 D-pad down, 32 D-pad left, 64 X, 128 LB, 256 RB) */
static volatile unsigned long long ph_pad_us;
static volatile u8 ph_kb[256]; /* (the keys as the game last read them -- XRC_INPUT's too) */
static volatile unsigned long long ph_kb_us;
static volatile float ph_mx, ph_my;
/* (vk_photo.h, once a frame) the camera's input: mv = right, up, forward (-1..1; x 4 faster, x 0.25 slower), look = yaw,
 * pitch (radians this frame, at dt seconds). 1: R / Y pressed -- back to the game's camera */
int xrc_photo_input(float dt, float *mv, float *look) {
	static int r_was;
	unsigned long long now = xrc_now_us();
	int pad = ph_pad_us && now - ph_pad_us < 500000ull, kbr = ph_kb_us && now - ph_kb_us < 250000ull, r;
	float sp = 1.0f, kx, ky;
#define PH_K(d) ((kbr ? ph_kb[d] : 0) | host_keys[d])
	mv[0] = (float)((PH_K(0x20) ? 1 : 0) - (PH_K(0x1e) ? 1 : 0));                                     /* D A */
	mv[1] = (float)((PH_K(0x12) || PH_K(0x39) ? 1 : 0) - (PH_K(0x10) || PH_K(0x1d) ? 1 : 0));         /* E Space / Q Ctrl */
	mv[2] = (float)((PH_K(0x11) ? 1 : 0) - (PH_K(0x1f) ? 1 : 0));                                     /* W S */
	if (PH_K(0x2a) || PH_K(0x36)) sp = 4.0f;                                                           /* Shift */
	if (PH_K(0x38) || PH_K(0xb8)) sp = 0.25f;                                                          /* Alt */
	kx = (float)((PH_K(0xcd) ? 1 : 0) - (PH_K(0xcb) ? 1 : 0)); ky = (float)((PH_K(0xc8) ? 1 : 0) - (PH_K(0xd0) ? 1 : 0)); /* arrows */
	look[0] = kx * 1.5f * dt; look[1] = ky * 1.5f * dt;
	look[0] += ph_mx * 0.0025f; look[1] -= ph_my * 0.0025f; ph_mx = ph_my = 0;
	if (pad) {
		mv[0] += ph_pad[0]; mv[2] -= ph_pad[1]; mv[1] += ph_pad[5] - ph_pad[4];
		look[0] += ph_pad[2] * 2.0f * dt; look[1] -= ph_pad[3] * 2.0f * dt;
		if (ph_pad_btn & 2u) sp = 4.0f;
	}
	mv[0] *= sp; mv[1] *= sp; mv[2] *= sp;
	r = PH_K(0x13) || (pad && (ph_pad_btn & 1u));
#undef PH_K
	if (r && !r_was) { r_was = 1; return 1; }
	r_was = r;
	return 0;
}
/* (ovr_game.c bst_update, at the main loop's two update calls: main_call 1 the logic update, 0 the INTERVAL phases after
 * it) the step to run them with: the game's own, or with Cinematography on 0 -- or a frame's on a step key */
int xrc_photo_step(int main_call, int step) {
	static int last, was_step, carry4;
	int out;
	if (!main_call) return last < 0 ? step : last;
	if (!xrc_photo_cine()) { last = -1; was_step = 0; return step; }
	{
		unsigned long long now = xrc_now_us();
		int pad = ph_pad_us && now - ph_pad_us < 500000ull, kbr = ph_kb_us && now - ph_kb_us < 250000ull;
		int one = ((kbr ? ph_kb[0x34] : 0) | host_keys[0x34]) || (pad && (ph_pad_btn & 4u));   /* . */
		int slow = ((kbr ? ph_kb[0x35] : 0) | host_keys[0x35]) || (pad && (ph_pad_btn & 8u));  /* / */
		int full = ((kbr ? ph_kb[0x33] : 0) | host_keys[0x33]) || (pad && (ph_pad_btn & 16u)); /* , */
		out = 0;
		if (full) out = step;
		else if (slow) { int t = step + carry4; out = t / 4; carry4 = t - out * 4; }
		else if (one && !was_step) out = step;
		was_step = one;
	}
	last = out;
	return out;
}
/* (ovr_game.c pose_frame, once a frame with Cinematography on) the per-character pose keys held now: 1 the next
 * character (';' / D-pad left), 2 hold / let go (' / X), 4 frame back ('[' / LB), 8 frame forward (']' / RB), 16 faster
 * (Shift), 32 let all go ('\\') */
unsigned xrc_photo_pose_keys(void) {
	unsigned long long now = xrc_now_us();
	int pad = ph_pad_us && now - ph_pad_us < 500000ull, kbr = ph_kb_us && now - ph_kb_us < 250000ull;
	unsigned r = 0, b = pad ? ph_pad_btn : 0;
#define PP_K(d) ((kbr ? ph_kb[d] : 0) | host_keys[d])
	if (PP_K(0x27) || (b & 32u)) r |= 1u;  /* ; */
	if (PP_K(0x28) || (b & 64u)) r |= 2u;  /* ' */
	if (PP_K(0x1a) || (b & 128u)) r |= 4u; /* [ */
	if (PP_K(0x1b) || (b & 256u)) r |= 8u; /* ] */
	if (PP_K(0x2a) || PP_K(0x36)) r |= 16u;
	if (PP_K(0x2b)) r |= 32u;              /* \\ */
#undef PP_K
	return r;
}
/* ============================================================================ game controllers: SDL */
#ifdef XRC_SDL_PAD
/* XRC_PLATFORM_PAD: the system's own controller, not SDL's -- Android (xrc_android.c), the PS4 (scePad, xrc_ps4.c),
 * the browser (the Gamepad API, xrc_wasm.c): player 1's in SDL's numbering, behind the same calls (below) */
#if defined(__ANDROID__) || defined(XRC_PS4) || defined(__EMSCRIPTEN__) || defined(XRC_IOS) /* (iOS: xrc_ios.c -- GameController and the touch controls) */
#define XRC_PLATFORM_PAD
#endif
#ifndef XRC_PLATFORM_PAD
#include "pad_db.h"
#endif
#ifdef _WIN32
#define RTLD_NOW 2
#define RTLD_LOCAL 0
#else
#include <dlfcn.h>
#endif
/* Up to NPAD controllers SDL knows a mapping for (SDL_IsGameController), each shown to the game as the Xbox 360
 * controller's DirectInput device ("Controller (XBOX 360 For Windows)", 045E:028E): axes X/Y the left stick, Z the
 * triggers (left one up, right one down from the middle), Rx/Ry the right stick; buttons 0 A, 1 B, 2 X, 3 Y, 4 LB, 5 RB,
 * 6 Back, 7 Start, 8 left stick, 9 right stick; POV 0 the d-pad. SDL's names: the same positions on any controller (a
 * PlayStation pad's cross is A).
 * The game asks for the controllers (EnumDevices) every few seconds. The list is SDL's, taken again at most every 2 s
 * (a controller plugged in shows up within that); XRC_PAD_ONCE (compile time, the launcher's Gamepad Scanning: Once):
 * taken once, at the game's first ask -- a controller plugged in later is not seen until the game is restarted.
 * The game's data format (SetDataFormat: c_dfDIJoystick or 2, or its own) is read object by object; DIPROP_RANGE,
 * DEADZONE and SATURATION are kept per axis. No buffered data (GetDeviceData), no force feedback.
 * Which controllers (2026-12-01, a player's report: "PS3 controller, connected via a Bluetooth driver, is not being
 * detected by WhiteRecomp but is ... in the original steam release" -- the game's DirectInput takes any joystick; SDL's
 * game controllers only the ones it has a mapping for, and the rest were passed over). Now:
 *  - SDL's PlayStation 3 driver on (SDL_JOYSTICK_HIDAPI_PS3, and on Windows its Sixaxis-driver hint: off by default
 *    there, as they need a third-party driver -- DsHidMini's SXS mode and the like);
 *  - SDL_GameControllerDB's mappings given to SDL at start (pad_db.h: tools/pad_db.sh, ~2000 controllers -- PS3 pads
 *    behind DsHidMini, ScpToolkit, MotioninJoy and the like, third-party pads, arcade sticks, adapters); the player's own
 *    SDL_GAMECONTROLLERCONFIG (SDL reads it itself) comes first;
 *  - any other joystick SDL sees (its DirectInput, XInput, raw input, HIDAPI, evdev, IOKit devices: whatever a
 *    DirectInput game would see) with at least 4 buttons and 2 axes gets a generic mapping (pad_generic): buttons in the
 *    usual HID gamepad order, axes 0-1 the left stick, 2-3 the right one, hat 0 the d-pad -- the launcher's Input Map
 *    remaps them as any controller's;
 *  - every joystick seen is logged once (name, vendor:product, GUID, axes / buttons / hats, how it is taken): a player's
 *    log says what their controller was. */
#define NPAD 8 /* (controllers open at once: all read as one -- PAD_ALL) */
static void *pad_lib;
static int pad_ok; /* 0 not tried, 1 SDL loaded, -1 none */
static int (*P_InitSubSystem)(unsigned);
static int (*P_NumJoysticks)(void);
static int (*P_IsGameController)(int);
static int (*P_JoystickGetDeviceInstanceID)(int);
static void *(*P_GameControllerOpen)(int);
static void (*P_GameControllerClose)(void *);
static int (*P_GameControllerGetAttached)(void *);
static void *(*P_GameControllerGetJoystick)(void *);
static int (*P_JoystickInstanceID)(void *);
static const char *(*P_GameControllerName)(void *);
static short (*P_GameControllerGetAxis)(void *, int);
static unsigned char (*P_GameControllerGetButton)(void *, int);
static void (*P_GameControllerUpdate)(void);
static const char *(*P_GetError)(void);
static int (*P_JoystickAttachVirtual)(int, int, int, int);
static void *(*P_JoystickOpen)(int);
static int (*P_JoystickSetVirtualButton)(void *, int, unsigned char);
static int (*P_JoystickDetachVirtual)(int);
static int (*P_JoystickIsVirtual)(int);
static void (*P_JoystickClose_)(void *);
typedef struct { unsigned char data[16]; } PadGuid; /* (SDL_JoystickGUID) */
static int (*P_GameControllerAddMapping)(const char *);
static int (*P_GameControllerAddMappingsFromRW)(void *, int);
static void *(*P_RWFromConstMem)(const void *, int);
static PadGuid (*P_JoystickGetDeviceGUID)(int);
static void (*P_JoystickGetGUIDString)(PadGuid, char *, int);
static const char *(*P_JoystickNameForIndex)(int);
static int (*P_JoystickNumAxes)(void *), (*P_JoystickNumButtons)(void *), (*P_JoystickNumHats)(void *);
static void (*P_JoystickClose)(void *);
static void *(*P_JoystickOpenDev)(int);
static int (*P_JoystickIsVirtualDev)(int);
static unsigned short (*P_JoystickGetDeviceVendor)(int), (*P_JoystickGetDeviceProduct)(int);
static void *pad_virt; /* XRC_PAD_VIRTUAL=1 (tools builds): SDL's virtual controller, pressed by XRC_INPUT's pN taps */
static int pad_virt_generic; /* (tools: XRC_PAD_VIRTUAL=generic) */
typedef struct { void *gc; int id, generic; } Pad; /* (generic: a generic mapping -- pad_use) */
static Pad pads[NPAD];
static unsigned long long pad_scanned;

#ifdef XRC_PLATFORM_PAD
/* Android: no SDL -- one controller, player 1 (xrc_android_player: the touch controls and every controller merged, in
 * SDL's numbering), behind the same calls: device index 0, always the same slot (the game keeps reading the first
 * controller it was given: the touch controls, shown at the start, had that slot and a handheld's own gamepad went
 * unread) */
#ifdef __ANDROID__
#include "xrc_android.h"
#else
int xrc_android_player(short axis[6], unsigned char btn[15]); /* (xrc_ps4.c / xrc_wasm.c: the same three) */
const char *xrc_android_player_name(void);
void xrc_android_rumble(float strength, unsigned ms);
#endif
static int a_dummy;
static int a_init(unsigned f) { (void)f; return 0; }
static int a_num(void) { return 1; }
static int a_is(int i) { return i == 0 && xrc_android_player(0, 0); }
static int a_dev_id(int i) { (void)i; return 1; }
static void *a_open(int i) { return a_is(i) ? &a_dummy : 0; }
static void a_close(void *gc) { (void)gc; }
static int a_attached(void *gc) { (void)gc; return xrc_android_player(0, 0); }
static void *a_joy(void *gc) { return gc; }
static int a_inst(void *j) { (void)j; return 1; }
static const char *a_name(void *gc) { (void)gc; return xrc_android_player_name(); }
static short a_axis(void *gc, int a) { short ax[6]; (void)gc; xrc_android_player(ax, 0); return a >= 0 && a < 6 ? ax[a] : 0; }
static unsigned char a_button(void *gc, int b) { unsigned char bt[15]; (void)gc; xrc_android_player(0, bt); return b >= 0 && b < 15 ? bt[b] : 0; }
static void a_update(void) {}
static const char *a_error(void) { return ""; }
#endif
static int pad_load(void) {
	if (pad_ok) return pad_ok > 0;
	pad_ok = -1;
#ifdef XRC_PLATFORM_PAD
	P_InitSubSystem = a_init; P_NumJoysticks = a_num; P_IsGameController = a_is; P_JoystickGetDeviceInstanceID = a_dev_id;
	P_GameControllerOpen = a_open; P_GameControllerClose = a_close; P_GameControllerGetAttached = a_attached;
	P_GameControllerGetJoystick = a_joy; P_JoystickInstanceID = a_inst; P_GameControllerName = a_name;
	P_GameControllerGetAxis = a_axis; P_GameControllerGetButton = a_button; P_GameControllerUpdate = a_update; P_GetError = a_error;
	pad_ok = 1;
	return 1;
#endif
	if (!pad_lib) pad_lib = xrc_dlopen_sdl2(RTLD_NOW | RTLD_LOCAL);
	if (!pad_lib) { fprintf(stderr, "xrc: gamepads: no SDL2 library, no game controllers\n"); return 0; }
#define PS(v, n) if (!(*(void **)&v = xrc_dlsym(pad_lib, n))) { fprintf(stderr, "xrc: gamepads: SDL2 has no %s\n", n); return 0; }
	PS(P_InitSubSystem, "SDL_InitSubSystem") PS(P_NumJoysticks, "SDL_NumJoysticks") PS(P_IsGameController, "SDL_IsGameController")
	PS(P_JoystickGetDeviceInstanceID, "SDL_JoystickGetDeviceInstanceID") PS(P_GameControllerOpen, "SDL_GameControllerOpen")
	PS(P_GameControllerClose, "SDL_GameControllerClose") PS(P_GameControllerGetAttached, "SDL_GameControllerGetAttached")
	PS(P_GameControllerGetJoystick, "SDL_GameControllerGetJoystick") PS(P_JoystickInstanceID, "SDL_JoystickInstanceID")
	PS(P_GameControllerName, "SDL_GameControllerName") PS(P_GameControllerGetAxis, "SDL_GameControllerGetAxis")
	PS(P_GameControllerGetButton, "SDL_GameControllerGetButton") PS(P_GameControllerUpdate, "SDL_GameControllerUpdate")
	PS(P_GetError, "SDL_GetError")
#undef PS
	{
		int (*set_hint)(const char *, const char *);
		if ((*(void **)&set_hint = xrc_dlsym(pad_lib, "SDL_SetHint")) != 0) {
#ifdef _WIN32
			set_hint("SDL_JOYSTICK_THREAD", "1"); /* (the controllers may be read off the window's thread: SDL's own thread takes the devices' messages) */
			set_hint("SDL_JOYSTICK_HIDAPI_PS3_SIXAXIS_DRIVER", "1"); /* (a PS3 pad through Sony's Sixaxis-style drivers) */
#endif
			set_hint("SDL_JOYSTICK_HIDAPI_PS3", "1"); /* (off by default on Windows and macOS: a PS3 pad behind a third-party driver) */
#if !defined(_WIN32) && !defined(__APPLE__)
			/* (Linux: the controllers read whatever the window's focus -- under gamescope (Steam Deck) and some Wayland
			 * compositors SDL may never see the window focused, and then drops every controller event; from AlbaRecomp) */
			set_hint("SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS", "1");
#endif
		}
	}
	if (P_InitSubSystem(0x2000) != 0) { xrc_log("xrc: gamepads: SDL has no game controllers (%s)\n", P_GetError()); return 0; } /* SDL_INIT_GAMECONTROLLER */
	pad_ok = 1;
	{ /* (the player's log: which SDL, and what it sees at the start; from AlbaRecomp) */
		void (*get_version)(unsigned char *);
		unsigned char v[3] = {0, 0, 0};
		int i, n = P_NumJoysticks(), nc = 0;
		if ((*(void **)&get_version = xrc_dlsym(pad_lib, "SDL_GetVersion")) != 0) get_version(v);
		for (i = 0; i < n; i++) nc += P_IsGameController(i) != 0;
		xrc_log("xrc: gamepads: SDL %u.%u.%u (%s): %d joystick(s), %d of them known controllers\n", v[0], v[1], v[2], xrc_sdl2_loaded(), n, nc);
	}
	/* (the optional calls: SDL 2.0.6 or so and later -- without them, SDL's own mappings only) */
	*(void **)&P_GameControllerAddMapping = xrc_dlsym(pad_lib, "SDL_GameControllerAddMapping");
	*(void **)&P_GameControllerAddMappingsFromRW = xrc_dlsym(pad_lib, "SDL_GameControllerAddMappingsFromRW");
	*(void **)&P_RWFromConstMem = xrc_dlsym(pad_lib, "SDL_RWFromConstMem");
	*(void **)&P_JoystickGetDeviceGUID = xrc_dlsym(pad_lib, "SDL_JoystickGetDeviceGUID");
	*(void **)&P_JoystickGetGUIDString = xrc_dlsym(pad_lib, "SDL_JoystickGetGUIDString");
	*(void **)&P_JoystickNameForIndex = xrc_dlsym(pad_lib, "SDL_JoystickNameForIndex");
	*(void **)&P_JoystickNumAxes = xrc_dlsym(pad_lib, "SDL_JoystickNumAxes");
	*(void **)&P_JoystickNumButtons = xrc_dlsym(pad_lib, "SDL_JoystickNumButtons");
	*(void **)&P_JoystickNumHats = xrc_dlsym(pad_lib, "SDL_JoystickNumHats");
	*(void **)&P_JoystickClose = xrc_dlsym(pad_lib, "SDL_JoystickClose");
	*(void **)&P_JoystickOpenDev = xrc_dlsym(pad_lib, "SDL_JoystickOpen");
	*(void **)&P_JoystickIsVirtualDev = xrc_dlsym(pad_lib, "SDL_JoystickIsVirtual");
	*(void **)&P_JoystickGetDeviceVendor = xrc_dlsym(pad_lib, "SDL_JoystickGetDeviceVendor");
	*(void **)&P_JoystickGetDeviceProduct = xrc_dlsym(pad_lib, "SDL_JoystickGetDeviceProduct");
#ifndef XRC_PLATFORM_PAD /* (pad_db.h is not in Android builds: its controllers are read by xrc_android.c, not SDL) */
	if (P_GameControllerAddMappingsFromRW && P_RWFromConstMem) {
		void *rw = P_RWFromConstMem(pad_db, (int)sizeof pad_db - 1);
		int n = rw ? P_GameControllerAddMappingsFromRW(rw, 1) : -1; /* (1: SDL closes it) */
		xrc_log("xrc: gamepads: %d controller mappings added (SDL_GameControllerDB)\n", n);
	}
#endif
	if (xrc_tool_env("XRC_PAD_VIRTUAL")) {
		int i;
		*(void **)&P_JoystickAttachVirtual = xrc_dlsym(pad_lib, "SDL_JoystickAttachVirtual");
		*(void **)&P_JoystickOpen = xrc_dlsym(pad_lib, "SDL_JoystickOpen");
		*(void **)&P_JoystickSetVirtualButton = xrc_dlsym(pad_lib, "SDL_JoystickSetVirtualButton");
		*(void **)&P_JoystickDetachVirtual = xrc_dlsym(pad_lib, "SDL_JoystickDetachVirtual");
		*(void **)&P_JoystickIsVirtual = xrc_dlsym(pad_lib, "SDL_JoystickIsVirtual");
		*(void **)&P_JoystickClose_ = xrc_dlsym(pad_lib, "SDL_JoystickClose");
		/* (SDL_JOYSTICK_TYPE_GAMECONTROLLER: SDL's own buttons and axes, in order; XRC_PAD_VIRTUAL=generic: a joystick SDL
		 * has no mapping for -- 4 axes, 12 buttons, a hat: pad_generic's test) */
		if (!strcmp(xrc_tool_env("XRC_PAD_VIRTUAL"), "generic")) {
			if (P_JoystickAttachVirtual && (i = P_JoystickAttachVirtual(0, 4, 12, 1)) >= 0) pad_virt_generic = 1;
			fprintf(stderr, "xrc: gamepads: SDL's virtual generic joystick %s\n", pad_virt_generic ? "attached" : "not made");
		} else {
			{ /* XRC_PAD_EXTRA=N[,axis,value] (tools: the merged controllers' test): N more virtual controllers first, idle
			   * -- or that SDL axis held at that value on each --, so the one XRC_INPUT presses is the last of N + 1 */
				const char *x = xrc_tool_env("XRC_PAD_EXTRA");
				int nx = x ? atoi(x) : 0, ax = -1, av = 0, j;
				int (*set_axis)(void *, int, short) = 0;
				if (x && strchr(x, ',')) sscanf(strchr(x, ',') + 1, "%d,%d", &ax, &av);
				*(void **)&set_axis = xrc_dlsym(pad_lib, "SDL_JoystickSetVirtualAxis");
				for (j = 0; j < nx && P_JoystickAttachVirtual && P_JoystickOpen; j++) {
					void *js;
					if ((i = P_JoystickAttachVirtual(1, 6, 15, 0)) < 0 || !(js = P_JoystickOpen(i))) break;
					if (ax >= 0 && set_axis) set_axis(js, ax, (short)av);
				}
				if (nx) fprintf(stderr, "xrc: gamepads: %d more virtual controllers attached (axis %d at %d)\n", j, ax, av);
			}
			if (P_JoystickAttachVirtual && P_JoystickOpen && (i = P_JoystickAttachVirtual(1, 6, 15, 0)) >= 0) pad_virt = P_JoystickOpen(i);
			fprintf(stderr, "xrc: gamepads: SDL's virtual controller %s\n", pad_virt ? "attached" : "not made");
		}
	}
	return 1;
}
#ifndef XRC_PLATFORM_PAD
/* a joystick SDL has no mapping for (pad_scan): looked at once -- logged, and given a generic one if it looks like a
 * gamepad. 1 it is a game controller now, 0 not */
static int pad_generic(int i) {
	static char seen[64][33];
	static int nseen;
	char gs[33] = "", map[512], name[96];
	const char *n;
	void *j;
	int na, nb, nh, k, len;
	unsigned short ven = 0, pro = 0;
	if (!P_JoystickGetDeviceGUID || !P_JoystickGetGUIDString || !P_JoystickOpenDev || !P_JoystickClose || !P_JoystickNumAxes || !P_JoystickNumButtons || !P_JoystickNumHats || !P_GameControllerAddMapping) return 0;
	if (P_JoystickIsVirtualDev && P_JoystickIsVirtualDev(i) && !pad_virt_generic) return 0;
	P_JoystickGetGUIDString(P_JoystickGetDeviceGUID(i), gs, sizeof gs);
	for (k = 0; k < nseen; k++) if (!strcmp(seen[k], gs)) return 0; /* (each kind once: one without a mapping stays so) */
	if (nseen < 64) { memcpy(seen[nseen], gs, sizeof gs); nseen++; }
	n = P_JoystickNameForIndex ? P_JoystickNameForIndex(i) : 0;
	for (k = 0, len = 0; n && n[k] && len < (int)sizeof name - 1; k++) if (n[k] != ',' && (unsigned char)n[k] >= 32) name[len++] = n[k]; /* (no commas: the mapping's separator) */
	name[len] = 0;
	if (!len) snprintf(name, sizeof name, "Controller");
	if (P_JoystickGetDeviceVendor) ven = P_JoystickGetDeviceVendor(i);
	if (P_JoystickGetDeviceProduct) pro = P_JoystickGetDeviceProduct(i);
	if (!(j = P_JoystickOpenDev(i))) { xrc_log("xrc: gamepads: joystick \"%s\" (%04x:%04x, %s): no mapping, could not be opened (%s)\n", name, ven, pro, gs, P_GetError()); return 0; }
	na = P_JoystickNumAxes(j); nb = P_JoystickNumButtons(j); nh = P_JoystickNumHats(j);
	P_JoystickClose(j);
	if (nb < 4 || (na < 2 && nh < 1)) { xrc_log("xrc: gamepads: joystick \"%s\" (%04x:%04x, %s): %d axes, %d buttons, %d hats -- no mapping, not a gamepad: left out\n", name, ven, pro, gs, na, nb, nh); return 0; }
	/* (the usual HID gamepad order: 4 face buttons, the shoulders, then the triggers as buttons, select, start, the sticks) */
	len = snprintf(map, sizeof map, "%s,%s,a:b0,b:b1,x:b2,y:b3", gs, name);
	if (nb >= 6) len += snprintf(map + len, sizeof map - len, ",leftshoulder:b4,rightshoulder:b5");
	if (nb >= 10) len += snprintf(map + len, sizeof map - len, ",lefttrigger:b6,righttrigger:b7,back:b8,start:b9");
	else if (nb >= 8) len += snprintf(map + len, sizeof map - len, ",back:b6,start:b7");
	if (nb >= 12) len += snprintf(map + len, sizeof map - len, ",leftstick:b10,rightstick:b11");
	if (nb >= 13) len += snprintf(map + len, sizeof map - len, ",guide:b12");
	if (na >= 2) len += snprintf(map + len, sizeof map - len, ",leftx:a0,lefty:a1");
	if (na >= 4) len += snprintf(map + len, sizeof map - len, ",rightx:a2,righty:a3");
	if (nh >= 1) len += snprintf(map + len, sizeof map - len, ",dpup:h0.1,dpright:h0.2,dpdown:h0.4,dpleft:h0.8");
	if (len >= (int)sizeof map || P_GameControllerAddMapping(map) < 0) { xrc_log("xrc: gamepads: joystick \"%s\" (%04x:%04x, %s): the generic mapping was not taken (%s)\n", name, ven, pro, gs, P_GetError()); return 0; }
	xrc_log("xrc: gamepads: joystick \"%s\" (%04x:%04x, %s): %d axes, %d buttons, %d hats -- no mapping known, a generic one given (Input Map remaps it)\n", name, ven, pro, gs, na, nb, nh);
	return P_IsGameController(i);
}
#endif
/* SDL's controllers into the slots: the ones gone out, new ones in */
static void pad_scan(void) {
	int i, k, n, pass;
	P_GameControllerUpdate(); /* (also SDL's hotplug detection) */
	for (k = 0; k < NPAD; k++)
		if (pads[k].gc && !P_GameControllerGetAttached(pads[k].gc)) {
			fprintf(stderr, "xrc: gamepads: controller %d unplugged\n", k + 1);
			P_GameControllerClose(pads[k].gc);
			pads[k].gc = 0;
		}
	n = P_NumJoysticks();
	/* two passes: the controllers SDL knows first, then the ones given a generic mapping -- wheels, sticks, button boxes
	 * among them: the game reads controller 1, which is to be the player's pad */
	for (pass = 0; pass < 2; pass++)
	for (i = 0; i < n; i++) {
		int id;
		if (!pass && !P_IsGameController(i)) continue;
#ifndef XRC_PLATFORM_PAD
		if (pass && !P_IsGameController(i) && !pad_generic(i)) continue;
#else
		if (pass) break;
#endif
		id = P_JoystickGetDeviceInstanceID(i);
		for (k = 0; k < NPAD && !(pads[k].gc && pads[k].id == id); k++) {}
		if (k < NPAD) continue;
		for (k = 0; k < NPAD && pads[k].gc; k++) {}
		if (k == NPAD) break;
		if (!(pads[k].gc = P_GameControllerOpen(i))) continue;
		pads[k].id = id;
		pads[k].generic = pass;
		{
			char gs[33] = "";
			if (P_JoystickGetDeviceGUID && P_JoystickGetGUIDString) P_JoystickGetGUIDString(P_JoystickGetDeviceGUID(i), gs, sizeof gs);
			xrc_log("xrc: gamepads: controller %d: %s (%04x:%04x, %s)\n", k + 1, P_GameControllerName(pads[k].gc) ? P_GameControllerName(pads[k].gc) : "(no name)",
			        P_JoystickGetDeviceVendor ? P_JoystickGetDeviceVendor(i) : 0, P_JoystickGetDeviceProduct ? P_JoystickGetDeviceProduct(i) : 0, gs);
		}
	}
}
/* the list the game gets: SDL's, taken at most every 2 s (XRC_PAD_ONCE=1 in the .cfg, or the build flag: once) */
static void pad_refresh(void) {
	unsigned long long now = xrc_now_us();
	if (!pad_load()) return;
	static int once = -1;
#ifdef XRC_PAD_ONCE
	once = 1;
#endif
	static unsigned g;
#ifndef XRC_PAD_ONCE
	if (XRC_ENV_CHANGED(g)) once = -1;
#endif
	if (once < 0) { const char *e = xrc_getenv("XRC_PAD_ONCE"); once = e && *e && *e != '0'; }
	if (pad_scanned && (once || now - pad_scanned < 2000000ull)) return;
	pad_scanned = now ? now : 1;
	pad_scan();
}

/* ---- controller vibration (2026-11-30) ----
 * The PC game never vibrates a controller (no XInput, no DirectInput effects: its pad code has none). The runtime does,
 * from the game's events (ovr_game.c: a party member hit, an enemy hit -- xrc_vibrate). A pulse: the low (strong) and
 * high (light) motors' strengths 0..1 for ms; a weaker pulse while a stronger one still runs is dropped, and at most one
 * is sent every 25 ms (a multi-hit attack: one pulse each frame or two). XRC_VIBRATION=0: none (the launcher's
 * Vibration and the in-game menu: live; switched off, a running pulse is stopped). Desktop: SDL's rumble on every
 * connected controller (SDL 2.0.9 and later; a controller without motors ignores it); Android: each controller's own
 * vibrator (xrc_android.c xrc_android_rumble). */
#ifndef XRC_PLATFORM_PAD
static int (*P_GameControllerRumble)(void *, unsigned short, unsigned short, unsigned);
#endif
static int vib_on(void) {
	static int on = -1;
	static unsigned g;
	if (on < 0 || XRC_ENV_CHANGED(g)) {
		const char *e = xrc_getenv("XRC_VIBRATION");
		int was = on;
		on = !(e && *e == '0');
		if (was == 1 && !on) { /* (switched off: the running pulse stopped) */
#ifdef XRC_PLATFORM_PAD
			xrc_android_rumble(0.0f, 0);
#else
			int k;
			if (P_GameControllerRumble) for (k = 0; k < NPAD; k++) if (pads[k].gc) P_GameControllerRumble(pads[k].gc, 0, 0, 0);
#endif
		}
	}
	return on;
}
void xrc_vibrate(float lo, float hi, unsigned ms) {
	static unsigned long long until, last;
	static float cur;
	unsigned long long now = xrc_now_us();
	float s;
	if (!vib_on() || ms == 0) return;
	if (lo > 1.0f) lo = 1.0f;
	if (hi > 1.0f) hi = 1.0f;
	s = lo > hi ? lo : hi;
	if (s <= 0.0f) return;
	if (now < until && s < cur) return;            /* (a stronger pulse is still running) */
	if (now - last < 25000ull && s <= cur) return; /* (one every 25 ms) */
	last = now; until = now + ms * 1000ull; cur = s;
	if (xrc_tool_env("XRC_VIB_LOG")) xrc_log("xrc: vibration: low %.2f high %.2f for %u ms\n", (double)lo, (double)hi, ms);
	if (!pad_load()) return;
#ifdef XRC_PLATFORM_PAD
	xrc_android_rumble(s, ms);
#else
	{
		static int syms;
		int k;
		if (!syms) { syms = 1; *(void **)&P_GameControllerRumble = xrc_dlsym(pad_lib, "SDL_GameControllerRumble"); if (!P_GameControllerRumble) xrc_log("xrc: gamepads: SDL has no rumble (2.0.9 and later): no vibration\n"); }
		if (!P_GameControllerRumble) return;
		for (k = 0; k < NPAD; k++)
			if (pads[k].gc) P_GameControllerRumble(pads[k].gc, (unsigned short)(lo * 65535.0f), (unsigned short)(hi * 65535.0f), ms);
	}
#endif
}

/* the kind of the first controller plugged in (hle_d3d9.c's Better Button Icons): 0 none, 1 Xbox-style (and every other:
 * Nintendo, generic -- A B X Y-like), 2 PlayStation. SDL's controller type (2.0.12 and later) first, else Sony's USB
 * vendor id (054c), else the name. The list as the game's (pad_refresh: looked at again every 2 s) */
static int (*P_GameControllerGetType)(void *);
static unsigned short (*P_GameControllerGetVendor)(void *);
static int pad_kind_syms;
static int kind_by_name(const char *n) {
	static const char *const ps[] = {"PS3", "PS4", "PS5", "PlayStation", "DualShock", "DualSense", "Sony", "Wireless Controller"};
	unsigned i;
	if (!n) return 1;
	for (i = 0; i < sizeof ps / sizeof *ps; i++) if (strstr(n, ps[i])) return 2;
	return 1;
}
int xrc_pad_kind(void) {
	int k;
	pad_refresh();
	if (pad_ok <= 0) return 0;
#ifndef XRC_PLATFORM_PAD
	if (!pad_kind_syms) {
		pad_kind_syms = 1;
		*(void **)&P_GameControllerGetType = xrc_dlsym(pad_lib, "SDL_GameControllerGetType");
		*(void **)&P_GameControllerGetVendor = xrc_dlsym(pad_lib, "SDL_GameControllerGetVendor");
	}
#endif
	for (k = 0; k < NPAD; k++) {
		if (!pads[k].gc) continue;
		if (P_GameControllerGetType) {
			int t = P_GameControllerGetType(pads[k].gc); /* (SDL_CONTROLLER_TYPE_: 3 PS3, 4 PS4, 7 PS5; 1 2 Xbox, 5 Switch Pro, 0 unknown) */
			if (t == 3 || t == 4 || t == 7) return 2;
			if (t == 1 || t == 2) return 1;
		}
		if (P_GameControllerGetVendor && P_GameControllerGetVendor(pads[k].gc) == 0x054c) return 2;
		return kind_by_name(P_GameControllerName(pads[k].gc));
	}
	return 0;
}

/* GUIDs: a controller's instance {50414431+k-5852-4352-...} (made up); the product, as Windows makes it for USB HID
 * devices: {PIDVID-0000-0000-0000-504944564944}; the axis / button / POV types (GUID_XAxis ... {...-C9F3-11CF-BFC7-
 * 444553540000}) */
static const u8 guid_tail[8] = {0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00};
static void put_guid(u32 p, u32 d1, u16 d2, u16 d3, const u8 *d4) { M32(p) = d1; M16(p + 4) = d2; M16(p + 6) = d3; memcpy(xrc_mem + p + 8, d4, 8); }
static void pad_instance_guid(u32 p, int k) { static const u8 t[8] = {'X', 'R', 'C', 'P', 'A', 'D', 0, 0}; put_guid(p, 0x50414431u + (u32)k, 0x5852, 0x4352, t); }
static int pad_of_guid(u32 g) {
	int k = (int)(M32(g) - 0x50414431u);
	return k >= 0 && k < NPAD && M16(g + 4) == 0x5852 && M16(g + 6) == 0x4352 && !memcmp(xrc_mem + g + 8, "XRCPAD", 6) ? k : -1;
}
#define PAD_DEVTYPE 0x10215u /* DI8DEVTYPE_GAMEPAD, DI8DEVTYPEGAMEPAD_STANDARD, DIDEVTYPE_HID */
#define PAD_NAME "Controller (XBOX 360 For Windows)"
#define NAXES 5
#define NBUTTONS 10
static const u32 axis_guid[NAXES] = {0xa36d02e0u, 0xa36d02e1u, 0xa36d02e2u, 0xa36d02f4u, 0xa36d02f5u}; /* X Y Z Rx Ry */
static const char *const axis_name[NAXES] = {"X Axis", "Y Axis", "Z Axis", "X Rotation", "Y Rotation"};
static const u16 axis_usage[NAXES] = {0x30, 0x31, 0x32, 0x33, 0x34};
static const u8 button_sdl[NBUTTONS] = {0, 1, 2, 3, 9, 10, 4, 6, 7, 8}; /* SDL_CONTROLLER_BUTTON_*: A B X Y LB RB Back Start LS RS */
#define GUID_BUTTON 0xa36d02f0u
#define GUID_POV 0xa36d02f2u
/* DIDEVICEINSTANCEA (580 bytes): dwSize guidInstance guidProduct dwDevType tszInstanceName[260] tszProductName[260]
 * guidFFDriver wUsagePage wUsage */
static void pad_device_instance(u32 p, int k) {
	static const u8 pv[8] = {0, 0, 'P', 'I', 'D', 'V', 'I', 'D'};
	memset(xrc_mem + p, 0, 580);
	M32(p) = 580;
	pad_instance_guid(p + 4, k);
	put_guid(p + 20, 0x028e045eu, 0, 0, pv);
	M32(p + 36) = PAD_DEVTYPE;
	snprintf(S(p + 40), 260, PAD_NAME);
	snprintf(S(p + 300), 260, PAD_NAME);
	M16(p + 576) = 1; M16(p + 578) = 5; /* (HID: generic desktop, game pad) */
}

/* a device object's data format and axis properties */
enum { O_NONE, O_AXIS, O_BUTTON, O_POV, O_POV_NONE };
typedef struct {
	u32 obj, size;
	int n, fmt;
	struct { u32 ofs; u8 kind, i; } m[192];
	int lo[NAXES], hi[NAXES], dz[NAXES], sat[NAXES];
} PadDev;
#define NPADDEV 8
static PadDev paddev[NPADDEV];
static PadDev *pad_dev(u32 obj) {
	int k, i;
	for (k = 0; k < NPADDEV; k++) if (paddev[k].obj == obj) return &paddev[k];
	for (k = 0; k < NPADDEV && paddev[k].obj; k++) {}
	if (k == NPADDEV) k = (int)(obj / 16 % NPADDEV); /* (more devices than ever made: one reused) */
	memset(&paddev[k], 0, sizeof paddev[k]);
	paddev[k].obj = obj;
	for (i = 0; i < NAXES; i++) { paddev[k].hi[i] = 65535; paddev[k].sat[i] = 10000; }
	return &paddev[k];
}
/* the default layout (DIJOYSTATE) until the game sets its own */
static u32 pad_default_ofs(int kind, int i) { return kind == O_AXIS ? (u32)(4 * i) : kind == O_POV ? 32u : 48u + (u32)i; }
static u32 pad_ofs(PadDev *d, int kind, int i) {
	int k;
	if (!d->fmt) return pad_default_ofs(kind, i);
	for (k = 0; k < d->n; k++) if (d->m[k].kind == kind && d->m[k].i == i) return d->m[k].ofs;
	return 0xffffffffu;
}
/* SetDataFormat: DIDATAFORMAT {dwSize, dwObjSize, dwFlags, dwDataSize, dwNumObjs, rgodf}, DIOBJECTDATAFORMAT {pguid,
 * dwOfs, dwType, dwFlags}: each object takes the first of the device's of its type (and instance) not taken yet */
static void pad_set_format(PadDev *d, u32 f) {
	u32 n = M32(f + 16), rg = M32(f + 20), k;
	unsigned axes = 0, buttons = 0, povs = 0;
	d->size = M32(f + 12);
	d->n = 0;
	d->fmt = 1;
	for (k = 0; k < n && d->n < (int)(sizeof d->m / sizeof d->m[0]); k++) {
		u32 o = rg + 16 * k, pg = M32(o), ofs = M32(o + 4), t = M32(o + 8), fl = M32(o + 12), g = pg ? M32(pg) : 0;
		int any = (t & 0xffff00u) == 0xffff00u, inst = (int)((t >> 8) & 0xffff), i, kind = O_NONE;
		if ((fl & 0xf00) && (fl & 0xf00) != 0x100) continue; /* (velocity, acceleration, force: not reported, 0) */
		if (g == GUID_POV || (!g && (t & 0x10))) {
			kind = O_POV_NONE;
			if (!povs && (any || inst == 0)) { povs = 1; kind = O_POV; }
			i = 0;
		} else if (g == GUID_BUTTON || (!g && (t & 0xc))) {
			for (i = any ? 0 : inst; i < NBUTTONS && (buttons >> i & 1); i += any ? 1 : NBUTTONS) {}
			if (i < NBUTTONS) { buttons |= 1u << i; kind = O_BUTTON; }
		} else if ((!g && (t & 3)) || g) {
			for (i = 0; i < NAXES; i++)
				if (!(axes >> i & 1) && (!g || g == axis_guid[i]) && (any || inst == i)) break;
			if (i < NAXES) { axes |= 1u << i; kind = O_AXIS; }
		} else continue;
		if (kind == O_NONE) continue;
		d->m[d->n].ofs = ofs; d->m[d->n].kind = (u8)kind; d->m[d->n].i = (u8)i;
		d->n++;
	}
	if (trace_input()) fprintf(stderr, "xrc: input: controller data format: %u bytes, %u objects, %d of them ours\n", d->size, n, d->n);
}
/* the axis a property header {dwSize, dwHeaderSize, dwObj, dwHow} is about (-1: the whole device, -2: none) */
static int pad_prop_axis(PadDev *d, u32 h) {
	u32 obj = M32(h + 8), how = M32(h + 12);
	int k;
	if (how == 0) return -1; /* DIPH_DEVICE */
	if (how == 1) { /* DIPH_BYOFFSET */
		if (!d->fmt) { for (k = 0; k < NAXES; k++) if (obj == pad_default_ofs(O_AXIS, k)) return k; return -2; }
		for (k = 0; k < d->n; k++) if (d->m[k].ofs == obj) return d->m[k].kind == O_AXIS ? d->m[k].i : -2;
		return -2;
	}
	if (how == 2 && (obj & 3)) { k = (int)((obj >> 8) & 0xffff); return k < NAXES ? k : -2; } /* DIPH_BYID */
	return -2;
}
/* ---- Input Map, controller: XRC_PAD_MAP=g=p,... -- the game's controller input g comes from the controller's p (names:
 * a b x y lb rb back start ls rs up down left right lt rt); the others from themselves. A trigger read as a button: past
 * half way; a button read as a trigger: all the way. Read once, at the controller's first read. The touch controls on
 * Android are a controller here too. */
static u8 pm_src[16];
static int pm_on = -1;
static const u8 pm_sdl[14] = {0, 1, 2, 3, 9, 10, 4, 6, 7, 8, 11, 12, 13, 14}; /* (SDL_CONTROLLER_BUTTON_*; lt rt: axes 4 and 5) */
static int pm_name(const char *s, int n) {
	static const char *const names[16] = {"a", "b", "x", "y", "lb", "rb", "back", "start", "ls", "rs", "up", "down", "left", "right", "lt", "rt"};
	int k;
	for (k = 0; k < 16; k++) if ((int)strlen(names[k]) == n && !memcmp(names[k], s, (size_t)n)) return k;
	return -1;
}
static void pad_map_init(void) {
	const char *e = xrc_getenv("XRC_PAD_MAP");
	int k, n = 0;
	for (k = 0; k < 16; k++) pm_src[k] = (u8)k;
	while (e && *e) {
		const char *eq = strchr(e, '='), *end;
		int g, p;
		if (!eq) break;
		end = eq + 1 + strcspn(eq + 1, ",");
		g = pm_name(e, (int)(eq - e));
		p = pm_name(eq + 1, (int)(end - eq - 1));
		if (g >= 0 && p >= 0 && g != p) { pm_src[g] = (u8)p; n++; }
		if (!*end) break;
		e = end + 1;
	}
	pm_on = n > 0;
	if (n) xrc_log("xrc: input map: %d controller inputs remapped (XRC_PAD_MAP)\n", n);
}
/* the controller's input p (0 .. 15, as above): 0 .. 32767 */
/* ---- every controller as one (2026-12-18, user: "make sure all 3 recomps have 8 or more slots for gamepads ... their
 * inputs are OR-ed together ... don't amplify any signals in a way that lets the player cheat"). Up to NPAD (8) open at
 * once; the game gets one controller (pad_enum lists one) that reads them all (PAD_ALL): a button down on any is down;
 * each stick is the one pushed furthest -- X and Y from the same controller, so two never make a longer push or a
 * diagonal of two halves --, each trigger the furthest pulled. Generic-mapped devices (wheels, button boxes: their axes
 * can rest at an end) count only while no real controller is connected. A controller unplugged drops out; one plugged
 * in joins at the next look (pad_scan) */
#define PAD_ALL ((void *)pads)
static int pad_attached(int k);
static int pad_use(int k) {
	int i;
	if (!pad_attached(k)) return 0;
	if (!pads[k].generic) return 1;
	for (i = 0; i < NPAD; i++) if (pad_attached(i) && !pads[i].generic) return 0;
	return 1;
}
static int pad_any(void) { int k; for (k = 0; k < NPAD; k++) if (pad_use(k)) return 1; return 0; }
static int pad_first(void) { int k; for (k = 0; k < NPAD; k++) if (pad_use(k)) return k; return -1; }
static int ga_attached(void *gc) { return gc == PAD_ALL ? pad_any() : P_GameControllerGetAttached(gc); }
static int ga_button(void *gc, int b) {
	int k;
	if (gc != PAD_ALL) return P_GameControllerGetButton(gc, b);
	for (k = 0; k < NPAD; k++) if (pad_use(k) && P_GameControllerGetButton(pads[k].gc, b)) return 1;
	return 0;
}
static int ga_axis(void *gc, int a) { /* (SDL: 0 1 the left stick, 2 3 the right, 4 5 the triggers) */
	int k, best = -1;
	long long bm = -1;
	if (gc != PAD_ALL) return P_GameControllerGetAxis(gc, a);
	for (k = 0; k < NPAD; k++) {
		long long m;
		if (!pad_use(k)) continue;
		if (a < 4) { long long x = P_GameControllerGetAxis(pads[k].gc, a & ~1), y = P_GameControllerGetAxis(pads[k].gc, a | 1); m = x * x + y * y; }
		else { int v = P_GameControllerGetAxis(pads[k].gc, a); m = v < 0 ? 0 : v; }
		if (m > bm) { bm = m; best = k; }
	}
	return best < 0 ? 0 : P_GameControllerGetAxis(pads[best].gc, a);
}
static int pm_raw0(void *gc, int p) {
	if (p >= 14) { int v = ga_axis(gc, p == 14 ? 4 : 5); return v < 0 ? 0 : v; }
	return ga_button(gc, pm_sdl[p]) ? 32767 : 0;
}
/* (as the game reads it: a Booster hotkey's input reads as let go -- xrc_menu.c xrc_boost_pad_inputs; the options menu
 * up, it's the menu's again: its A, B, LB, RB) */
static int pm_raw(void *gc, int p) { return xrc_boost_pad_eat >> p & 1 && !xrc_menu_is_open() ? 0 : pm_raw0(gc, p); }
/* the Booster hotkeys on the controller (Input Map: a controller input for one): at each read of it, before the game's
 * (slot: which controller; taps0: XRC_INPUT's taps, A .. RS) */
static void pad_hotkeys(void *gc, int slot, u32 taps0) {
	unsigned m = xrc_boost_pad_inputs(), held = 0;
	int k;
	if (!m) return;
	for (k = 0; k < 16; k++) if (m >> k & 1 && ((gc && pm_raw0(gc, k) > 16383) || (k < 10 && taps0 >> k & 1))) held |= 1u << k;
	xrc_boost_pad_poll(slot, held);
}
/* the game's input k, through the Input Map: 0 .. 32767, and as a button */
extern volatile unsigned xrc_gest_x; /* (xrc_gestalt.c: X down in what the game last read, 1 the keyboard, 2 the controller) */
#define GEST_X(bit, down) (xrc_gest_x = (down) ? xrc_gest_x | (bit) : xrc_gest_x & ~(unsigned)(bit))
static int pm_value(void *gc, int k) { if (pm_on < 0) pad_map_init(); return pm_raw(gc, pm_on ? pm_src[k] : k); }
static int pm_button(void *gc, int k) { return pm_value(gc, k) > 16383; }
static int pad_axis_value(PadDev *d, void *gc, int i) {
	double f, a, z = d->dz[i] / 10000.0, s = d->sat[i] / 10000.0;
	if (i == 2) f = ((double)pm_value(gc, 14) - (double)pm_value(gc, 15)) / 32767.0; /* triggers (the Input Map's lt, rt) */
	else f = (double)ga_axis(gc, i == 0 ? 0 : i == 1 ? 1 : i == 3 ? 2 : 3) / 32767.0;
#ifndef XRC_NO_TOOLS
	{ /* (XRC_INPUT's aAVVVV, tools: the SDL axis this one reads held at that value) */
		int sa = i == 0 ? 0 : i == 1 ? 1 : i == 3 ? 2 : i == 4 ? 3 : -1;
		if (sa >= 0 && xrc_pad_axis_set[sa]) f = xrc_pad_axis_val[sa] / 32767.0;
	}
#endif
	if (f > 1) f = 1; if (f < -1) f = -1;
	a = f < 0 ? -f : f;
	a = a <= z ? 0 : a >= s || s <= z ? 1 : (a - z) / (s - z);
	f = f < 0 ? -a : a;
	return d->lo[i] + (int)((f + 1) / 2 * ((double)d->hi[i] - (double)d->lo[i]) + 0.5);
}
static u32 pad_pov_value(void *gc) {
	int u = pm_button(gc, 10), dn = pm_button(gc, 11), l = pm_button(gc, 12), r = pm_button(gc, 13); /* (the Input Map's up down left right) */
	int y = u - dn, x = r - l;
	static const u32 ang[3][3] = {{22500, 18000, 13500}, {27000, 0xffffffffu, 9000}, {31500, 0, 4500}}; /* [y+1][x+1] */
	return ang[y + 1][x + 1];
}
/* XRC_PAD_FLAP=down,up (tools builds, with XRC_PAD_VIRTUAL=1): SDL's virtual controller unplugged at <down> s (from
 * the game's first read of a controller) and plugged in again at <up> s -- a flaky controller, for tests */
static void pad_flap(void) {
	static int st = -1;
	static double dn, up;
	static unsigned long long t0;
	double t;
	int i;
	if (st < 0) {
		const char *e = xrc_tool_env("XRC_PAD_FLAP");
		st = e && pad_virt && P_JoystickDetachVirtual && P_JoystickIsVirtual && P_JoystickClose_ && sscanf(e, "%lf,%lf", &dn, &up) == 2 ? 0 : 3;
		t0 = xrc_now_us();
	}
	if (st >= 2) return;
	t = (double)(xrc_now_us() - t0) / 1e6;
	if (st == 0 && t >= dn) {
		P_JoystickClose_(pad_virt);
		pad_virt = 0;
		for (i = 0; i < P_NumJoysticks(); i++) if (P_JoystickIsVirtual(i)) { P_JoystickDetachVirtual(i); break; }
		fprintf(stderr, "xrc: gamepads: flap: the virtual controller unplugged (%.1f s)\n", t);
		st = 1;
	} else if (st == 1 && t >= up) {
		if ((i = P_JoystickAttachVirtual(1, 6, 15, 0)) >= 0) pad_virt = P_JoystickOpen(i);
		fprintf(stderr, "xrc: gamepads: flap: the virtual controller plugged in again (%.1f s): %s\n", t, pad_virt ? "ok" : "failed");
		st = 2;
	}
}
static int pad_attached(int k);
/* Accessorize (issue #58, ovr_game.c acz_*): while the Equipment screen is up with it on (xrc_acz_watch_us, stamped each
 * frame there), R3 / L3 and Page Up / Page Down switch its accessory rows between slots 1-4 and 5-7 -- a press each
 * (xrc_acz_toggle); the keys are not the game's meanwhile */
volatile unsigned xrc_acz_toggle;
volatile unsigned long long xrc_acz_watch_us;
static int acz_watching(void) { unsigned long long t = __atomic_load_n(&xrc_acz_watch_us, __ATOMIC_ACQUIRE); return t && xrc_now_us() - t < 250000ull; }
static void acz_edge(int src, int down) {
	static int was[2];
	if (down && !was[src]) __atomic_fetch_add(&xrc_acz_toggle, 1u, __ATOMIC_ACQ_REL);
	was[src] = down;
}
/* the options page is up: a neutral controller state (the game's own Settings screen behind it must not move) */
static u32 pad_neutral(PadDev *d, u32 p, u32 n) {
	int k;
	if (!d->fmt) {
		for (k = 0; k < NAXES; k++) if (4u * k + 4 <= n) M32(p + 4u * k) = (u32)((d->lo[k] + d->hi[k]) / 2);
		if (36 <= n) M32(p + 32) = 0xffffffffu;
		for (k = 0; k < NBUTTONS; k++) if (48u + k < n) M8(p + 48u + k) = 0;
		return DI_OK;
	}
	for (k = 0; k < d->n; k++) {
		u32 o = d->m[k].ofs;
		switch (d->m[k].kind) {
		case O_AXIS: if (o + 4 <= n && d->m[k].i < NAXES) M32(p + o) = (u32)((d->lo[d->m[k].i] + d->hi[d->m[k].i]) / 2); break;
		case O_POV: case O_POV_NONE: if (o + 4 <= n) M32(p + o) = 0xffffffffu; break;
		case O_BUTTON: if (o < n) M8(p + o) = 0; break;
		}
	}
	return DI_OK;
}
/* the pad while the options page is up: its own up / down / left / right / confirm / back, once a press (the page is
 * opened over the game's Settings screen: that screen must not also move) */
typedef struct { int primed, vdir, hdir, a_was, b_was, lb_was, rb_was; } PadNav;
static PadNav pad_nav[NPAD];
static void pad_menu_nav(PadDev *d, void *gc, u32 taps, PadNav *n) {
	int y = pad_axis_value(d, gc, 1), x = pad_axis_value(d, gc, 0);
	int up = pm_button(gc, 10), dn = pm_button(gc, 11), l = pm_button(gc, 12), r = pm_button(gc, 13);
	int a = pm_button(gc, 0) || (taps >> 0 & 1), b = pm_button(gc, 1) || (taps >> 1 & 1);
	int lb = pm_button(gc, 4) || (taps >> 4 & 1), rb = pm_button(gc, 5) || (taps >> 5 & 1);
	int lo_y = d->lo[1] + (d->hi[1] - d->lo[1]) / 4, hi_y = d->lo[1] + 3 * (d->hi[1] - d->lo[1]) / 4;
	int lo_x = d->lo[0] + (d->hi[0] - d->lo[0]) / 4, hi_x = d->lo[0] + 3 * (d->hi[0] - d->lo[0]) / 4;
	int nd = up || y < lo_y ? -1 : dn || y > hi_y ? 1 : 0;
	int nx = l || x < lo_x ? -1 : r || x > hi_x ? 1 : 0;
	/* (up or down with a little left or right: that alone -- a stick pushed down not quite straight was also "right" and
	 * changed the row it came to, 2026-12-23) */
	if (nd && nx) {
		int cy = d->lo[1] + (d->hi[1] - d->lo[1]) / 2, cx = d->lo[0] + (d->hi[0] - d->lo[0]) / 2, ay = y < cy ? cy - y : y - cy, ax = x < cx ? cx - x : x - cx;
		if (up || dn || (!l && !r && ay >= ax)) nx = 0; else nd = 0;
	}
	if (!n->primed) { /* (just opened: what is held now is not a press -- the A that opened the game's screen) */
		n->primed = 1;
		n->vdir = nd; n->hdir = nx; n->a_was = a; n->b_was = b; n->lb_was = lb; n->rb_was = rb;
		return;
	}
	if (nd && nd != n->vdir) xrc_menu_nav(nd < 0 ? XRC_MN_UP : XRC_MN_DOWN);
	if (nx && nx != n->hdir) xrc_menu_nav(nx < 0 ? XRC_MN_LEFT : XRC_MN_RIGHT);
	n->vdir = nd; n->hdir = nx;
	if (a && !n->a_was) xrc_menu_nav(XRC_MN_OK);
	if (b && !n->b_was) xrc_menu_nav(XRC_MN_BACK);
	if (lb && !n->lb_was) xrc_menu_nav(XRC_MN_SECT_PREV);
	if (rb && !n->rb_was) xrc_menu_nav(XRC_MN_SECT_NEXT);
	n->a_was = a; n->b_was = b; n->lb_was = lb; n->rb_was = rb;
}
/* the options page from a controller (desktop; Android: xrc_android.c pad_menu_key) -- XRC_MENU_COMBO (Input Map >
 * Options Menu): "startselect" (default) Start + Back together, "lbrb" LB + RB together, "lbrbhold" LB + RB held 600 ms
 * first (XIII-2, where LB + RB together are a command of the game's: a quick press of both still reaches it; PR #27).
 * Pressing the pair again closes the page at once. 1: it opened / closed (the game gets a neutral pad this time; what is
 * still held after a close is locked out). F1 on the keyboard always opens it. */
static int menu_combo_mode = -1; /* 0 Start + Back, 1 LB + RB, 2 LB + RB held */
static void menu_combo_init(void) {
	const char *e;
	if (menu_combo_mode >= 0) return;
	e = xrc_getenv("XRC_MENU_COMBO");
	menu_combo_mode = 0;
	if (e && !strcmp(e, "lbrb")) menu_combo_mode = 1;
	if (e && !strcmp(e, "lbrbhold")) menu_combo_mode = 2;
	xrc_log("xrc: options menu on the controller: %s\n", menu_combo_mode == 0 ? "Start + Select" : menu_combo_mode == 1 ? "LB + RB" : "LB + RB held");
}
/* the pair's two buttons, Input Map numbering (4 LB, 5 RB, 6 Back, 7 Start), held on gc or tapped (XRC_INPUT) */
static int menu_combo_btn(void *gc, u32 taps0, int second) {
	int k;
	menu_combo_init();
	k = menu_combo_mode == 0 ? (second ? 7 : 6) : (second ? 5 : 4);
	return pm_button(gc, k) || (taps0 >> k & 1);
}
static int pad_menu_combo(int slot, int lb, int rb) {
#ifdef __ANDROID__
	(void)slot; (void)lb; (void)rb;
	return 0;
#else
	enum { PAD_MENU_HOLD_MS = 600 };
	static unsigned char both[NPAD];
	static long long held_since[NPAD];
	int open;
	menu_combo_init();
	if (slot < 0 || slot >= NPAD) slot = 0;
	if (!(lb && rb)) { both[slot] = 0; held_since[slot] = 0; return 0; }
	if (both[slot]) return 0;
	open = xrc_menu_is_open();
	if (menu_combo_mode == 2 && !open) { /* (held: the game gets both meanwhile) */
		struct timespec ts;
		long long now;
		clock_gettime(CLOCK_MONOTONIC, &ts);
		now = (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000 + 1;
		if (!held_since[slot]) held_since[slot] = now;
		if (now - held_since[slot] < PAD_MENU_HOLD_MS) return 0;
	}
	both[slot] = 1;
	xrc_menu_show(!open);
	if (!open) { xrc_menu_nav(-1); xrc_log("xrc: menu: open (controller)\n"); } /* (a controller's: its hints) */
	return 1;
#endif
}
/* GetDeviceState for a controller: DIERR_INPUTLOST once it is unplugged (and no other one is there) */
static u32 pad_state(u32 self, u32 n, u32 p) {
	PadDev *d = pad_dev(self);
	int slot = (int)M32(self + 12), k;
	void *gc = pad_any() ? PAD_ALL : 0; /* (every controller: PAD_ALL) */
	u32 taps = xrc_pad_taps, taps0 = taps; /* (taps0: XRC_INPUT's, also once the virtual controller took them -- LB + RB) */
	if (pad_ok > 0) P_GameControllerUpdate();
	if (pad_virt) {
		static u32 was;
		for (k = 0; k < NBUTTONS; k++) if ((taps ^ was) >> k & 1) P_JoystickSetVirtualButton(pad_virt, button_sdl[k], (u8)(taps >> k & 1));
		was = taps;
		taps = 0;
		P_GameControllerUpdate();
	}
	xrc_pad_taps = 0;
	pad_hotkeys(gc, slot, taps0); /* (the Booster hotkeys on it -- also with the menu open: a held one let go) */
	{
		static int was_open, lockout;
		int lbrb_l = menu_combo_btn(gc, taps0, 0), lbrb_r = menu_combo_btn(gc, taps0, 1); /* (the options page's pair: XRC_MENU_COMBO) */
		if (xrc_menu_is_open()) { /* (the options page: its navigation, and a neutral pad for the game) */
			was_open = 1;
#ifndef __ANDROID__ /* (Android: xrc_android.c already maps the pad to the page) */
			if (!pad_menu_combo(slot, lbrb_l, lbrb_r)) pad_menu_nav(d, gc, taps, &pad_nav[slot >= 0 && slot < NPAD ? slot : 0]);
#endif
			return pad_neutral(d, p, n);
		}
		if (pad_menu_combo(slot, lbrb_l, lbrb_r)) return pad_neutral(d, p, n); /* (LB + RB: the options page) */
		if (gc && (xrc_photo_cam() || xrc_photo_cine())) { /* (Photo Mode: its controller input -- and with the free camera, none of it the game's) */
			static const int ax[6] = {0, 1, 2, 3, 4, 5};
			int q;
			for (q = 0; q < 6; q++) {
				float f = (float)ga_axis(gc, ax[q]) / 32767.0f, a = f < 0 ? -f : f;
				a = a < 0.15f ? 0 : (a - 0.15f) / 0.85f;
				ph_pad[q] = f < 0 ? -a : a;
			}
			ph_pad_btn = (ga_button(gc, 3) ? 1u : 0) | (ga_button(gc, 7) ? 2u : 0) | (ga_button(gc, 14) ? 4u : 0) |
			             (ga_button(gc, 11) ? 8u : 0) | (ga_button(gc, 12) ? 16u : 0) |
			             (ga_button(gc, 13) ? 32u : 0) | (ga_button(gc, 2) ? 64u : 0) | /* (poses: D-pad left, X, LB, RB) */
			             (ga_button(gc, 9) ? 128u : 0) | (ga_button(gc, 10) ? 256u : 0);
			ph_pad_us = xrc_now_us();
			if (xrc_photo_cam()) return pad_neutral(d, p, n);
		}
		if (was_open) { was_open = 0; lockout = 1; } /* (closed: until the key that closed it is let go, the game's screen behind takes nothing) */
		if (lockout) {
			int k, busy = taps != 0;
			for (k = 0; k < NBUTTONS && !busy; k++) busy = pm_button(gc, k);
			if (!busy) { int y = pad_axis_value(d, gc, 1), x = pad_axis_value(d, gc, 0); busy = y < d->lo[1] + (d->hi[1] - d->lo[1]) / 4 || y > d->lo[1] + 3 * (d->hi[1] - d->lo[1]) / 4 || x < d->lo[0] + (d->hi[0] - d->lo[0]) / 4 || x > d->lo[0] + 3 * (d->hi[0] - d->lo[0]) / 4; }
			if (!busy) lockout = 0;
			else return pad_neutral(d, p, n);
		}
	}
	memset(pad_nav, 0, sizeof pad_nav);
	acz_edge(1, acz_watching() && ((gc && (pm_button(gc, 8) || pm_button(gc, 9))) || (taps >> 8 & 3u))); /* (Accessorize: L3 / R3) */
	pad_flap();
	if (!gc || !ga_attached(gc)) {
		/* (the controller gone -- a flaky one drops out and comes back: the game keeps reading this device and need not
		 * ask for the controllers again, so SDL's are taken again here, at most every 2 s, and one back is reopened in
		 * its slot; XRC_PAD_NO_REOPEN=1, tools builds: not) */
		static int lost[NPAD], stand_in = -1;
		static int no_reopen = -1;
		if (no_reopen < 0) no_reopen = xrc_tool_env("XRC_PAD_NO_REOPEN") != 0;
		if (slot >= 0 && slot < NPAD && !lost[slot]) { lost[slot] = 1; xrc_log("xrc: gamepads: controller %d lost (it is taken again when it is back)\n", slot + 1); }
		if (!no_reopen && pad_load()) { /* (its own 2 s, whatever Gamepad Scanning says: At start too gets it back) */
			static unsigned long long lost_scan;
			unsigned long long now = xrc_now_us();
			if (!lost_scan || now - lost_scan >= 2000000ull) { lost_scan = now ? now : 1; pad_scan(); }
		}
		gc = slot >= 0 && slot < NPAD ? pads[slot].gc : 0;
		if (gc && ga_attached(gc)) {
			lost[slot] = 0;
			stand_in = -1;
			xrc_log("xrc: gamepads: controller %d back\n", slot + 1);
		} else { /* (another controller still there -- two, one gone: that one read in its place until it is back; the
			  * game holds one device and never asks for the list again) */
			for (k = 0; k < NPAD && !pad_attached(k); k++) {}
			if (k == NPAD) return 0x8007001eu; /* DIERR_INPUTLOST */
			if (stand_in != k) { stand_in = k; xrc_log("xrc: gamepads: controller %d gone: controller %d read in its place\n", slot + 1, k + 1); }
			gc = pads[k].gc;
		}
	}
	if (!d->fmt) { /* (no format set: DIJOYSTATE) */
		for (k = 0; k < NAXES; k++) if (4u * k + 4 <= n) M32(p + 4u * k) = (u32)pad_axis_value(d, gc, k);
		if (36 <= n) M32(p + 32) = pad_pov_value(gc);
		for (k = 0; k < NBUTTONS; k++) if (48u + k < n) M8(p + 48u + k) = pm_button(gc, k) || (taps >> k & 1) ? 0x80 : 0;
		GEST_X(2, pm_button(gc, 2) || (taps >> 2 & 1));
		return DI_OK;
	}
	{ /* XRC_PAD_LOG=1: the axes the game reads, when they change */
		static int on = -1;
		static int was[NAXES];
		if (on < 0) on = xrc_tool_env("XRC_PAD_LOG") != 0;
		if (on) {
			int v[NAXES], ch = 0;
			for (k = 0; k < NAXES; k++) { v[k] = pad_axis_value(d, gc, k); ch |= v[k] != was[k]; was[k] = v[k]; }
			if (ch) fprintf(stderr, "xrc: pad %d axes: X %d Y %d Z %d Rx %d Ry %d\n", slot, v[0], v[1], v[2], v[3], v[4]);
		}
	}
	for (k = 0; k < d->n; k++) {
		u32 o = d->m[k].ofs;
		int i = d->m[k].i;
		switch (d->m[k].kind) {
		case O_AXIS: if (o + 4 <= n) M32(p + o) = (u32)pad_axis_value(d, gc, i); break;
		case O_POV: if (o + 4 <= n) M32(p + o) = pad_pov_value(gc); break;
		case O_POV_NONE: if (o + 4 <= n) M32(p + o) = 0xffffffffu; break;
		case O_BUTTON: if (o < n) M8(p + o) = pm_button(gc, i) || (taps >> i & 1) ? 0x80 : 0; break;
		}
	}
	GEST_X(2, pm_button(gc, 2) || (taps >> 2 & 1));
	return DI_OK;
}

/* the guest's callback with a copy of a record on the guest stack (below the import's return address) */
static u32 guest_enum(XCtx *c, u32 cb, u32 ref, const void *rec, u32 size) {
	u32 sp = c->esp, a[2], r;
	c->esp = (c->esp - size - 64) & ~15u;
	memcpy(xrc_mem + c->esp, rec, size);
	a[0] = c->esp;
	a[1] = ref;
	r = xrc_call_guest(c, cb, 2, a);
	c->esp = sp;
	return r;
}
/* EnumDevices of the system mouse and keyboard, as DirectInput lists them: for DI8DEVCLASS_ALL (0), POINTER (2) /
 * KEYBOARD (3) or DI8DEVTYPE_MOUSE (0x12) / KEYBOARD (0x13), the mouse first. The game finds the mouse its menus
 * read (left button: confirm, right: cancel) only this way -- EnumDevices(DI8DEVCLASS_POINTER), its callback 0x822600
 * opening the instance with c_dfDIMouse (kept at 0x2811560): with none listed (2026-11-22, the SDL controllers' HLE
 * enumeration) clicks did nothing. The device's state is the SDL window's (xrc_input_mouse / xrc_input_button).
 * 0: the callback stopped the enumeration. */
static int sys_enum(XCtx *c, u32 type, u32 cb, u32 ref) {
	static const u8 tail[8] = {0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0, 0}; /* {6F1D2B6x-D5A0-11CF-BFC7-444553540000} */
	u32 cls = type & 0xff;
	int k;
	for (k = 0; k < 2; k++) {
		int mouse = k == 0;
		u8 rec[580];
		u32 sz = 580, d1 = mouse ? 0x6f1d2b60u : 0x6f1d2b61u, dt = mouse ? 0x112u : 0x413u; /* DI8DEVTYPE_MOUSE / KEYBOARD (PC enhanced) */
		u16 d2 = 0xd5a0, d3 = 0x11cf, page = 1, usage = mouse ? 2 : 6;
		if (!(cls == 0 || cls == (mouse ? 2u : 3u) || cls == (mouse ? 0x12u : 0x13u))) continue;
		memset(rec, 0, sizeof rec);
		memcpy(rec, &sz, 4);
		memcpy(rec + 4, &d1, 4); memcpy(rec + 8, &d2, 2); memcpy(rec + 10, &d3, 2); memcpy(rec + 12, tail, 8);
		memcpy(rec + 20, rec + 4, 16); /* (guidProduct: the same) */
		memcpy(rec + 36, &dt, 4);
		snprintf((char *)rec + 40, 260, mouse ? "Mouse" : "Keyboard");
		snprintf((char *)rec + 300, 260, mouse ? "Mouse" : "Keyboard");
		memcpy(rec + 576, &page, 2); memcpy(rec + 578, &usage, 2);
		if (trace_input()) fprintf(stderr, "xrc: input: EnumDevices(%#x) lists the %s\n", type, mouse ? "mouse" : "keyboard");
		if (!guest_enum(c, cb, ref, rec, sizeof rec)) return 0;
	}
	return 1;
}
static int pad_attached(int k) { return k >= 0 && k < NPAD && pads[k].gc && P_GameControllerGetAttached(pads[k].gc); }
#endif

static void dv_GetDeviceState(XCtx *c) {
	u32 kind = M32(A(0) + 4), n = A(1), p = A(2), k;
	memset(xrc_mem + p, 0, n);
#ifdef XRC_SDL_PAD
	if (kind == D_CONTROLLER) { u32 r; xrc_dinput_scripted(kind, p, n); r = pad_state(A(0), n, p); RET(r, 3); }
#endif
	if (kind == D_KEYBOARD) {
		static u8 seen[256];
		for (k = 0; k < n && k < 256; k++) {
			M8(p + k) = host_keys[k] | host_keys_hit[k];
			host_keys_hit[k] = 0;
			if (trace_input() && seen[k] != host_keys[k]) { seen[k] = host_keys[k]; fprintf(stderr, "xrc: input: the game reads DIK %02x %s\n", k, seen[k] ? "down" : "up"); }
		}
	}
	else if (kind == D_MOUSE && n >= 16) { /* DIMOUSESTATE(2): lX lY lZ (relative), buttons */
		if (trace_input()) { /* (how often the game reads the mouse: every 2 s) */
			static unsigned long long t0, calls;
			unsigned long long now = xrc_now_us();
			calls++;
			if (!t0) t0 = now;
			if (now - t0 >= 2000000ull) { fprintf(stderr, "xrc: input: the game read the mouse %llu times in 2 s (size %u)\n", calls, n); calls = 0; t0 = now; }
		}
		M32(p) = (u32)host_dx; M32(p + 4) = (u32)host_dy; M32(p + 8) = (u32)host_dz;
		host_dx = host_dy = host_dz = 0;
		for (k = 0; k < 8 && 12 + k < n; k++) { M8(p + 12 + k) = host_mb[k] | host_mb_hit[k]; host_mb_hit[k] = 0; }
		if (trace_input()) for (k = 0; k < 3; k++) if (M8(p + 12 + k)) fprintf(stderr, "xrc: input: the game reads mouse button %u down\n", k);
	}
	xrc_dinput_scripted(kind, p, n);
	if (kind == D_KEYBOARD && n >= 256) { /* (Photo Mode: the keys as read, for its camera and steps) */
		for (k = 0; k < 256; k++) ph_kb[k] = M8(p + k);
		ph_kb_us = xrc_now_us();
	}
	if ((kind == D_KEYBOARD || kind == D_MOUSE) && xrc_photo_cam()) { /* (the free camera: none of it the game's) */
		if (kind == D_MOUSE && n >= 8) { ph_mx += (float)(s32)M32(p); ph_my += (float)(s32)M32(p + 4); }
		memset(xrc_mem + p, 0, n);
		RET(DI_OK, 3);
	}
	if (kind == D_KEYBOARD && n >= 256) {
		GEST_X(1, M8(p + 0x2du)); /* (DIK_X) */
		if (acz_watching()) { acz_edge(0, M8(p + 0xd1u) || M8(p + 0xc9u)); M8(p + 0xd1u) = 0; M8(p + 0xc9u) = 0; } /* (DIK_NEXT, DIK_PRIOR) */
		else acz_edge(0, 0);
	}
	RET(DI_OK, 3);
}
/* GetDeviceData(size, data, *inout, flags): no buffered events */
static void dv_GetDeviceData(XCtx *c) {
	static int n[4];
	u32 kind = M32(A(0) + 4);
	if (trace_input() && kind < 4 && n[kind]++ < 3) fprintf(stderr, "xrc: input: device kind %u GetDeviceData (buffered: none given)\n", kind);
	if (A(3)) M32(A(3)) = 0;
	RET(DI_OK, 5);
}
static void dv_Poll(XCtx *c) { RET(1 /* DI_NOEFFECT */, 1); }
static void dv_EnumObjects(XCtx *c);
static void dv_EnumEffects(XCtx *c) { RET(DI_OK, 4); }
/* DIDEVICEINSTANCEA: dwSize guidInstance guidProduct dwDevType tszInstanceName[260] tszProductName[260] ... */
static void dv_GetDeviceInfo(XCtx *c) {
	u32 p = A(1), kind = M32(A(0) + 4), sz = M32(p);
#ifdef XRC_SDL_PAD
	if (kind == D_CONTROLLER) {
		u8 tmp[580];
		memcpy(tmp, xrc_mem + p, sizeof tmp);
		pad_device_instance(p, (int)M32(A(0) + 12));
		if (sz < 580) memcpy(xrc_mem + p + sz, tmp + sz, 580 - sz); /* (an older, smaller record: only its part) */
		M32(p) = sz;
		RET(DI_OK, 2);
	}
#endif
	memset(xrc_mem + p + 4, 0, sz > 4 ? sz - 4 : 0);
	M32(p + 4) = kind == D_KEYBOARD ? 0x6f1d2b61u : 0x6f1d2b60u; M32(p + 8) = 0x11cfd5a0u;
	M32(p + 12) = 0x4544c7bfu; M32(p + 16) = 0x00005453u; /* (GUID_SysMouse / GUID_SysKeyboard: ...-BFC7-444553540000) */
	memcpy(xrc_mem + p + 20, xrc_mem + p + 4, 16);
	M32(p + 36) = kind == D_KEYBOARD ? 0x413u : 0x112u;
	snprintf(S(p + 40), 260, kind == D_KEYBOARD ? "Keyboard" : "Mouse");
	snprintf(S(p + 300), 260, kind == D_KEYBOARD ? "Keyboard" : "Mouse");
	RET(DI_OK, 2);
}

/* SetDataFormat(format), SetProperty(guid, header): kept for a game controller (accepted for the others) */
static void dv_SetDataFormat(XCtx *c) {
#ifdef XRC_SDL_PAD
	if (M32(A(0) + 4) == D_CONTROLLER && A(1)) pad_set_format(pad_dev(A(0)), A(1));
#endif
	RET(DI_OK, 2);
}
/* DIPROP_RANGE 4 (DIPROPRANGE lMin lMax), DEADZONE 5, SATURATION 6 (DIPROPDWORD dwData): 0..10000 */
static void dv_SetProperty(XCtx *c) {
	if (trace_input()) fprintf(stderr, "xrc: input: device kind %u SetProperty %u\n", M32(A(0) + 4), A(1) < 0x10000 ? A(1) : 0xffffffffu);
#ifdef XRC_SDL_PAD
	u32 prop = A(1), h = A(2);
	if (M32(A(0) + 4) == D_CONTROLLER && prop >= 4 && prop <= 6) {
		PadDev *d = pad_dev(A(0));
		int a = pad_prop_axis(d, h), k;
		if (trace_input()) fprintf(stderr, "xrc: input: controller SetProperty %u axis %d: %d %d\n", prop, a, (int)M32(h + 16), (int)M32(h + 20));
		if (a == -2) RET(0x80070002u /* DIERR_OBJECTNOTFOUND */, 3);
		for (k = 0; k < NAXES; k++) {
			if (a >= 0 && k != a) continue;
			if (prop == 4) { d->lo[k] = (int)M32(h + 16); d->hi[k] = (int)M32(h + 20); }
			else if (prop == 5) d->dz[k] = (int)(M32(h + 16) > 10000 ? 10000 : M32(h + 16));
			else d->sat[k] = (int)(M32(h + 16) > 10000 ? 10000 : M32(h + 16));
		}
	} else if (M32(A(0) + 4) == D_CONTROLLER && trace_input()) fprintf(stderr, "xrc: input: controller SetProperty %u (ignored)\n", prop);
#endif
	RET(DI_OK, 3);
}
static void dv_GetProperty(XCtx *c) {
#ifdef XRC_SDL_PAD
	u32 prop = A(1), h = A(2);
	if (M32(A(0) + 4) == D_CONTROLLER) {
		PadDev *d = pad_dev(A(0));
		int a = pad_prop_axis(d, h);
		if (prop == 0x18) { M32(h + 16) = 0x028e045eu; RET(DI_OK, 3); } /* DIPROP_VIDPID */
		if (prop >= 4 && prop <= 6) {
			if (a < 0) RET(a == -1 ? DIERR_UNSUPPORTED : 0x80070002u, 3);
			if (prop == 4) { M32(h + 16) = (u32)d->lo[a]; M32(h + 20) = (u32)d->hi[a]; }
			else M32(h + 16) = (u32)(prop == 5 ? d->dz[a] : d->sat[a]);
			RET(DI_OK, 3);
		}
		if (trace_input()) fprintf(stderr, "xrc: input: controller GetProperty %u (not known)\n", prop);
	}
#endif
	RET(DIERR_UNSUPPORTED, 3);
}
/* EnumObjects(cb, ref, flags): a controller's axes, buttons and POV (DIDEVICEOBJECTINSTANCEA, 316 bytes: dwSize
 * guidType dwOfs dwType dwFlags tszName[260] dwFFMaxForce dwFFForceResolution wCollectionNumber wDesignatorIndex
 * wUsagePage wUsage dwDimension wExponent wReportId); flags DIDFT_AXIS 3, DIDFT_BUTTON 0xc, DIDFT_POV 0x10 (0 all) */
#ifdef XRC_SDL_PAD
/* a controller object's DIDEVICEOBJECTINSTANCEA (EnumObjects, GetObjectInfo) */
static void pad_obj_rec(PadDev *d, int kind, int i, u8 *r) {
	u32 g = kind == O_AXIS ? axis_guid[i] : kind == O_BUTTON ? GUID_BUTTON : GUID_POV, ofs = pad_ofs(d, kind, i);
	memset(r, 0, 316);
	*(u32 *)r = 316;
	memcpy(r + 4, &g, 4); r[8] = 0xf3; r[9] = 0xc9; r[10] = 0xcf; r[11] = 0x11; memcpy(r + 12, guid_tail, 8);
	*(u32 *)(r + 20) = ofs == 0xffffffffu ? 0 : ofs;
	*(u32 *)(r + 24) = (kind == O_AXIS ? 2u : kind == O_BUTTON ? 4u : 0x10u) | (u32)i << 8;
	*(u32 *)(r + 28) = kind == O_AXIS ? 0x100u : 0; /* DIDOI_ASPECTPOSITION */
	if (kind == O_AXIS) snprintf((char *)r + 32, 260, "%s", axis_name[i]);
	else if (kind == O_BUTTON) snprintf((char *)r + 32, 260, "Button %d", i);
	else snprintf((char *)r + 32, 260, "Hat Switch");
	*(u16 *)(r + 304) = kind == O_BUTTON ? 9 : 1;
	*(u16 *)(r + 306) = kind == O_AXIS ? axis_usage[i] : kind == O_BUTTON ? (u16)(i + 1) : 0x39;
}
#endif
static void dv_EnumObjects(XCtx *c) {
#ifdef XRC_SDL_PAD
	u32 self = A(0), cb = A(1), ref = A(2), fl = A(3) & 0xff;
	if (M32(self + 4) == D_CONTROLLER) {
		PadDev *d = pad_dev(self);
		u8 r[316];
		int kind, i;
		for (kind = O_AXIS; kind <= O_POV; kind++) {
			int n = kind == O_AXIS ? NAXES : kind == O_BUTTON ? NBUTTONS : 1;
			if (fl && !(fl & (kind == O_AXIS ? 3u : kind == O_BUTTON ? 0xcu : 0x10u))) continue;
			for (i = 0; i < n; i++) {
				pad_obj_rec(d, kind, i, r);
				if (!guest_enum(c, cb, ref, r, sizeof r)) RET(DI_OK, 4);
			}
		}
	}
#endif
	RET(DI_OK, 4);
}
/* a keyboard key's name (DIK code), as Windows' GetKeyNameText gives the common ones */
static void dik_name(u32 k, char *out, size_t n) {
	static const struct { u8 k; const char *s; } t[] = {
		{0x01, "Esc"}, {0x0c, "-"}, {0x0d, "="}, {0x0e, "Backspace"}, {0x0f, "Tab"}, {0x1a, "["}, {0x1b, "]"}, {0x1c, "Enter"},
		{0x1d, "Ctrl"}, {0x27, ";"}, {0x28, "'"}, {0x29, "`"}, {0x2a, "Shift"}, {0x2b, "\\"}, {0x33, ","}, {0x34, "."},
		{0x35, "/"}, {0x36, "Right Shift"}, {0x37, "Num *"}, {0x38, "Alt"}, {0x39, "Space"}, {0x3a, "Caps Lock"},
		{0x45, "Pause"}, {0x46, "Scroll Lock"}, {0x47, "Num 7"}, {0x48, "Num 8"}, {0x49, "Num 9"}, {0x4a, "Num -"},
		{0x4b, "Num 4"}, {0x4c, "Num 5"}, {0x4d, "Num 6"}, {0x4e, "Num +"}, {0x4f, "Num 1"}, {0x50, "Num 2"}, {0x51, "Num 3"},
		{0x52, "Num 0"}, {0x53, "Num Del"}, {0x57, "F11"}, {0x58, "F12"}, {0x9c, "Num Enter"}, {0x9d, "Right Ctrl"},
		{0xb5, "Num /"}, {0xb7, "Prnt Scrn"}, {0xb8, "Right Alt"}, {0xc5, "Num Lock"}, {0xc7, "Home"}, {0xc8, "Up"},
		{0xc9, "Page Up"}, {0xcb, "Left"}, {0xcd, "Right"}, {0xcf, "End"}, {0xd0, "Down"}, {0xd1, "Page Down"},
		{0xd2, "Insert"}, {0xd3, "Delete"}, {0xdb, "Left Windows"}, {0xdc, "Right Windows"}, {0xdd, "Application"}};
	static const char row1[] = "QWERTYUIOP", row2[] = "ASDFGHJKL", row3[] = "ZXCVBNM";
	unsigned i;
	if (k >= 0x02 && k <= 0x0b) { snprintf(out, n, "%c", k == 0x0b ? '0' : (char)('1' + k - 2)); return; }
	if (k >= 0x10 && k <= 0x19) { snprintf(out, n, "%c", row1[k - 0x10]); return; }
	if (k >= 0x1e && k <= 0x26) { snprintf(out, n, "%c", row2[k - 0x1e]); return; }
	if (k >= 0x2c && k <= 0x32) { snprintf(out, n, "%c", row3[k - 0x2c]); return; }
	if (k >= 0x3b && k <= 0x44) { snprintf(out, n, "F%u", k - 0x3a); return; }
	for (i = 0; i < sizeof t / sizeof t[0]; i++) if (t[i].k == k) { snprintf(out, n, "%s", t[i].s); return; }
	snprintf(out, n, "Key %02X", k);
}
/* GetObjectInfo(DIDEVICEOBJECTINSTANCEA *, obj, how): how DIPH_BYOFFSET 1 (obj: the data format's offset) or DIPH_BYID 2
 * (a dwType); the keyboard's keys (offset = DIK code), the mouse's axes and buttons (DIMOUSESTATE2 offsets), a
 * controller's objects as EnumObjects lists them */
static void dv_GetObjectInfo(XCtx *c) {
	static const u8 tail[8] = {0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00};
	u32 kind = M32(A(0) + 4), p = A(1), obj = A(2), how = A(3), size;
	u8 r[316];
	memset(r, 0, sizeof r);
	if (!p || (how != 1 && how != 2)) RET(DIERR_INVALIDPARAM, 4);
	size = M32(p);
	if (size < 280 || size > 316) RET(DIERR_INVALIDPARAM, 4);
	if (kind == D_KEYBOARD) {
		u32 k = how == 1 ? obj : (obj >> 8) & 0xffffu;
		if (k >= 256 || (how == 2 && !(obj & 0x0cu))) RET(0x80070002u /* DIERR_OBJECTNOTFOUND */, 4);
		*(u32 *)(r + 4) = 0x55728220u; r[8] = 0x3c; r[9] = 0xd3; r[10] = 0xcf; r[11] = 0x11; memcpy(r + 12, tail, 8); /* GUID_Key */
		*(u32 *)(r + 20) = k;
		*(u32 *)(r + 24) = 0x0cu | k << 8; /* DIDFT_BUTTON */
		dik_name(k, (char *)r + 32, 260);
	} else if (kind == D_MOUSE) {
		u32 i, o = 0, t = 0;
		for (i = 0; i < 11; i++) { /* X Y wheel, buttons 0-7 */
			o = i < 3 ? 4 * i : 12 + (i - 3);
			t = i < 3 ? (2u | i << 8) : (0x0cu | (i - 3) << 8);
			if (how == 1 ? obj == o : (obj & 0xffff00u) == (t & 0xffff00u) && (obj & t & 0xffu)) break;
		}
		if (i == 11) RET(0x80070002u, 4);
		*(u32 *)(r + 4) = i < 3 ? 0xa36d02e0u + i : 0xa36d02f0u; /* GUID_XAxis YAxis ZAxis, GUID_Button */
		r[8] = 0xf3; r[9] = 0xc9; r[10] = 0xcf; r[11] = 0x11; memcpy(r + 12, tail, 8);
		*(u32 *)(r + 20) = o;
		*(u32 *)(r + 24) = t;
		if (i < 3) snprintf((char *)r + 32, 260, "%s", i == 0 ? "X-axis" : i == 1 ? "Y-axis" : "Wheel");
		else snprintf((char *)r + 32, 260, "Button %u", i - 3);
	}
#ifdef XRC_SDL_PAD
	else if (kind == D_CONTROLLER) {
		PadDev *d = pad_dev(A(0));
		int k, i, found = 0;
		for (k = O_AXIS; k <= O_POV && !found; k++) {
			int n = k == O_AXIS ? NAXES : k == O_BUTTON ? NBUTTONS : 1;
			for (i = 0; i < n && !found; i++) {
				u32 t;
				pad_obj_rec(d, k, i, r);
				t = *(u32 *)(r + 24);
				if (how == 1 ? pad_ofs(d, k, i) == obj : (t & 0xffff00u) == (obj & 0xffff00u) && (t & obj & 0xffu)) found = 1;
			}
		}
		if (!found) RET(0x80070002u, 4);
	}
#endif
	else RET(0x80070002u, 4);
	*(u32 *)r = size;
	memcpy(xrc_mem + p, r, size);
	RET(DI_OK, 4);
}
/* the methods for what these devices have none of (force feedback effects, action maps, images, data sent to a device):
 * nothing to list (DI_OK) or DIERR_UNSUPPORTED / DIERR_DEVICENOTREG; argument counts from the method lists */
static void m_none(XCtx *c) { RET(DI_OK, nargs_of(xrc_cur_import)); }
static void m_unsupported(XCtx *c) { RET(DIERR_UNSUPPORTED, nargs_of(xrc_cur_import)); }
static void m_notreg(XCtx *c) { RET(DIERR_DEVICENOTREG, nargs_of(xrc_cur_import)); }
/* CreateEffect(guid, effect, out, outer) */
static void dv_CreateEffect(XCtx *c) { if (A(3)) M32(A(3)) = 0; RET(DIERR_UNSUPPORTED, 5); }
#ifdef XRC_SDL_PAD
/* 1: game controllers are SDL's (every target; Windows' real DirectInput is not used since 2026-11-22) */
int xrc_dinput_sdl_pads(void) { return 1; }
/* a guest GUID that is one of ours (a controller pad_enum listed) */
int xrc_dinput_pad_guid(u32 g) { return g && pad_of_guid(g) >= 0; }
static int pad_create(u32 g, u32 out) {
	int k = pad_of_guid(g);
	u32 o;
	if (k < 0) return 0;
	if (!xrc_dinput_sdl_pads()) return 0;
	o = new_obj(&vt_dev8, "IDirectInputDevice8A", dev8_m, N_DEV8, D_CONTROLLER);
	M32(o + 12) = (u32)k;
	M32(out) = o;
	fprintf(stderr, "xrc: gamepads: the game opened controller %d\n", k + 1);
	return 1;
}
/* EnumDevices(type, cb, ref, flags): type DI8DEVCLASS_ALL 0 / GAMECTRL 4, or DI8DEVTYPE_GAMEPAD 0x15 */
static int pad_enum(XCtx *c, u32 type, u32 cb, u32 ref, u32 flags) {
	int k;
	(void)flags;
	if (!xrc_dinput_sdl_pads()) return 0;
	if ((type & 0xff) != 0 && (type & 0xff) != 4 && (type & 0xff) != 0x15) return 0;
	pad_refresh();
	for (k = 0; k < NPAD; k++) {
		u32 p;
		u8 rec[580];
		if (k != pad_first()) continue; /* (one: it reads them all -- PAD_ALL) */
		p = xrc_heap_alloc(580, 1);
		pad_device_instance(p, k);
		memcpy(rec, xrc_mem + p, sizeof rec);
		xrc_heap_free(p);
		if (!guest_enum(c, cb, ref, rec, sizeof rec)) break;
	}
	return 1;
}
static int pad_status(u32 g) { int k = pad_of_guid(g); return k < 0 || !xrc_dinput_sdl_pads() ? -1 : pad_any(); } /* (any: PAD_ALL) */
/* DIDEVCAPS of a controller: the Xbox 360 controller's (5 axes, 10 buttons, 1 POV) */
static void pad_caps(u32 p, int k) { (void)k; M32(p + 4) = (u32)pad_any(); M32(p + 8) = PAD_DEVTYPE; M32(p + 12) = NAXES; M32(p + 16) = NBUTTONS; M32(p + 20) = 1; }
#endif

/* a device object for a game controller */
u32 xrc_dinput_new_device(void) { return new_obj(&vt_dev8, "IDirectInputDevice8A", dev8_m, N_DEV8, D_CONTROLLER); }

/* DirectInput8Create(hinst, version, riid, out, outer) */
static void hle_DirectInput8Create(XCtx *c) {
	M32(A(3)) = new_obj(&vt_di8, "IDirectInput8A", di8_m, N_DI8, 0);
	RET(DI_OK, 5);
}

#define M(i, n, f) {"DINPUT8.dll", i "::" #n, f}
#define GEN_DI8(m, a) {"DINPUT8.dll", "IDirectInput8A::" #m, m_generic},
#define GEN_DEV8(m, a) {"DINPUT8.dll", "IDirectInputDevice8A::" #m, m_generic},
const XrcImport xrc_hle_dinput[] = {
	{"DINPUT8.dll", "DirectInput8Create", hle_DirectInput8Create},
	M("IDirectInput8A", QueryInterface, m_QueryInterface), M("IDirectInput8A", AddRef, m_AddRef),
	M("IDirectInput8A", Release, m_Release), M("IDirectInput8A", CreateDevice, di_CreateDevice),
	M("IDirectInput8A", EnumDevices, di_EnumDevices), M("IDirectInput8A", GetDeviceStatus, di_GetDeviceStatus),
	M("IDirectInputDevice8A", QueryInterface, m_QueryInterface), M("IDirectInputDevice8A", AddRef, m_AddRef),
	M("IDirectInputDevice8A", Release, m_Release), M("IDirectInputDevice8A", GetCapabilities, dv_GetCapabilities),
	M("IDirectInputDevice8A", GetProperty, dv_GetProperty), M("IDirectInputDevice8A", GetDeviceState, dv_GetDeviceState),
	M("IDirectInputDevice8A", GetDeviceData, dv_GetDeviceData), M("IDirectInputDevice8A", Poll, dv_Poll),
	M("IDirectInputDevice8A", EnumObjects, dv_EnumObjects), M("IDirectInputDevice8A", EnumEffects, dv_EnumEffects),
	M("IDirectInputDevice8A", GetDeviceInfo, dv_GetDeviceInfo), M("IDirectInputDevice8A", SetDataFormat, dv_SetDataFormat),
	M("IDirectInputDevice8A", SetProperty, dv_SetProperty),
	M("IDirectInputDevice8A", GetObjectInfo, dv_GetObjectInfo), M("IDirectInputDevice8A", CreateEffect, dv_CreateEffect),
	M("IDirectInputDevice8A", EnumCreatedEffectObjects, m_none), M("IDirectInputDevice8A", EnumEffectsInFile, m_none),
	M("IDirectInputDevice8A", RunControlPanel, m_none), M("IDirectInputDevice8A", SendDeviceData, m_none),
	M("IDirectInputDevice8A", GetEffectInfo, m_notreg), M("IDirectInputDevice8A", GetForceFeedbackState, m_unsupported),
	M("IDirectInputDevice8A", WriteEffectToFile, m_unsupported), M("IDirectInputDevice8A", BuildActionMap, m_unsupported),
	M("IDirectInputDevice8A", GetImageInfo, m_unsupported),
	M("IDirectInput8A", RunControlPanel, m_none), M("IDirectInput8A", EnumDevicesBySemantics, m_none),
	M("IDirectInput8A", FindDevice, m_notreg), M("IDirectInput8A", ConfigureDevices, m_unsupported),
	I_DI8(GEN_DI8) I_DEV8(GEN_DEV8)
};
const unsigned xrc_hle_dinput_n = sizeof xrc_hle_dinput / sizeof xrc_hle_dinput[0];
