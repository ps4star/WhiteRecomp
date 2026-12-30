/* xrc_touch.c -- the touch controls of the phone and tablet ports (see xrc_touch.h): their layout, which control each
 * finger holds, the two floating sticks, and the controller they make for the game. The same file in WhiteRecomp,
 * AlbaRecomp and WeissRecomp. Android (xrc_android.c) and iOS (xrc_ios.c) feed it the fingers; vk_d3d9.c draws it.
 * (Until 2026-12-10 this was inside xrc_android.c: A, B, "0", "1", "E", "M", LB, RB and a bottom-centre OPTIONS bar.) */
#if defined(__ANDROID__) || defined(XRC_IOS) || defined(XRC_TOUCH_TEST)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include "xrc_env.h"
#include "xrc_menu.h"
#include "xrc_touch.h"
#include "xrc_quiet.h"
float xrc_mouse_sens(void); /* (xrc_rt.c: XRC_MOUSE_SENS -- the right-side camera stick) */

static int t_off = -1;              /* XRC_TOUCH=0 */
static volatile unsigned t_st;      /* xrc_touch_state */
static volatile unsigned t_ver;     /* xrc_touch_version */
static volatile int t_cw, t_ch;     /* the window (pixels) */
static volatile int t_in[4];        /* the safe area's insets: left, top, right, bottom */
static volatile int t_rc[4];        /* the rounded corners' radii: top left, top right, bottom right, bottom left */
static volatile short t_axis[6];
static volatile unsigned char t_btn[15];
static struct { volatile int on; volatile float cx, cy, kx, ky; } stk[2];
static volatile int t_edit; /* (xrc_touch_edit: the layout editor open) */

/* ---- the edited layout (xrc_touch.h: the editor) ----
 * per layout (0 new, 1 classic) and control: moved (its centre at fx, fy of the window), resized (s x as made) and its
 * opacity (a) -- kept in xrc_cfg_path + ".touch", one line a control changed: "new A 0.8123 0.7012 1.20 0.80" (x, y
 * -1: not moved) */
extern char xrc_cfg_path[]; /* (xrc_rt.c: the .cfg read) */
static struct { float fx, fy, s, a; int moved; } ov[2][XRC_TC_N];
static int ov_ready;
static int ed_group = 1; /* (MOVE: GROUP -- the editor's mode, kept in the .touch file: "mode group" / "mode button") */
static const char *const tc_name[XRC_TC_N] = {"A", "B", "X", "Y", "LB", "RB", "LT", "RT", "L3", "R3", "BACK", "START", "OPTIONS"};
const char *xrc_touch_name(int k) { return k >= 0 && k < XRC_TC_N ? tc_name[k] : ""; }
static void ov_reset(int lay, int k) { ov[lay][k].fx = ov[lay][k].fy = -1; ov[lay][k].s = 1; ov[lay][k].a = 1; ov[lay][k].moved = 0; }
static void ov_file(char *p, size_t n) { snprintf(p, n, "%s.touch", xrc_cfg_path[0] ? xrc_cfg_path : "xrc"); }
static void ov_load(void) {
	char p[4200], line[256];
	FILE *f;
	int lay, k;
	ov_ready = 1;
	for (lay = 0; lay < 2; lay++) for (k = 0; k < XRC_TC_N; k++) ov_reset(lay, k);
	ed_group = 1;
	ov_file(p, sizeof p);
	if (!(f = fopen(p, "r"))) return;
	while (fgets(line, sizeof line, f)) {
		char ln[16], nm[16];
		float x, y, sc, a;
		if (sscanf(line, "mode %15s", nm) == 1) { ed_group = strcmp(nm, "button") != 0; continue; }
		if (line[0] == '#' || sscanf(line, "%15s %15s %f %f %f %f", ln, nm, &x, &y, &sc, &a) != 6) continue;
		lay = !strcmp(ln, "classic");
		if (!lay && strcmp(ln, "new")) continue;
		for (k = 0; k < XRC_TC_N && strcmp(nm, tc_name[k]); k++) {}
		if (k == XRC_TC_N) continue;
		ov[lay][k].moved = x >= 0 && x <= 1 && y >= 0 && y <= 1;
		ov[lay][k].fx = ov[lay][k].moved ? x : -1; ov[lay][k].fy = ov[lay][k].moved ? y : -1;
		ov[lay][k].s = sc >= 0.5f && sc <= 2.5f ? sc : 1;
		ov[lay][k].a = a >= 0.1f && a <= 1.0f ? a : 1;
	}
	fclose(f);
}
/* tmp (written and closed) made path: a rename; else its bytes written over path in place; else path removed and
 * tmp renamed to it -- Android's shared storage (Android/data/<app>/files) may refuse the app's rename over a file
 * another of the system's users put there (adb push, a file manager): 2026-12-21, the F1 menu's changes lost at each
 * start on a phone whose ff13.cfg had been pushed (xrc_menu.c: the same). 1: done (tmp gone); 0: not (the reason logged, tmp removed) */
static int replace_file(const char *tmp, const char *path, const char *who) {
	FILE *s, *d = 0;
	char b[8192];
	size_t n;
	int ok, e;
	if (rename(tmp, path) == 0) return 1;
	e = errno;
	ok = (s = fopen(tmp, "rb")) != 0 && (d = fopen(path, "wb")) != 0;
	while (ok && (n = fread(b, 1, sizeof b, s)) > 0) ok = fwrite(b, 1, n, d) == n;
	if (d) ok = fclose(d) == 0 && ok;
	if (s) fclose(s);
	if (ok) { remove(tmp); xrc_log("xrc: %s: %s written in place (a rename over it refused: %s)\n", who, path, strerror(e)); return 1; }
	if (remove(path) == 0 && rename(tmp, path) == 0) { xrc_log("xrc: %s: %s replaced (removed first)\n", who, path); return 1; }
	xrc_log("xrc: %s: could not replace %s (%s)\n", who, path, strerror(e));
	remove(tmp);
	return 0;
}
static void ov_save(void) {
	char p[4200], tmp[4300];
	FILE *f;
	int lay, k, n = 0;
	ov_file(p, sizeof p);
	snprintf(tmp, sizeof tmp, "%s.tmp", p);
	if (!(f = fopen(tmp, "w"))) { xrc_log("xrc: touch: could not write %s\n", tmp); return; }
	fprintf(f, "# the touch controls as edited on this device (the in-game menu's EDIT TOUCH LAYOUT): layout control x y size opacity\n");
	fprintf(f, "mode %s\n", ed_group ? "group" : "button");
	for (lay = 0; lay < 2; lay++)
		for (k = 0; k < XRC_TC_N; k++) {
			if (!ov[lay][k].moved && ov[lay][k].s == 1 && ov[lay][k].a == 1) continue;
			fprintf(f, "%s %s %.4f %.4f %.2f %.2f\n", lay ? "classic" : "new", tc_name[k], (double)ov[lay][k].fx, (double)ov[lay][k].fy, (double)ov[lay][k].s, (double)ov[lay][k].a);
			n++;
		}
	if (fclose(f) != 0) { remove(tmp); xrc_log("xrc: touch: could not write %s\n", tmp); return; }
	if (!replace_file(tmp, p, "touch")) return;
	xrc_log("xrc: touch: the layout saved (%d controls changed) to %s\n", n, p);
}
float xrc_touch_alpha(int k) { if (!ov_ready) ov_load(); return k >= 0 && k < XRC_TC_N ? ov[xrc_touch_classic()][k].a : 1; }
float xrc_touch_scale(int k) { if (!ov_ready) ov_load(); return k >= 0 && k < XRC_TC_N ? ov[xrc_touch_classic()][k].s : 1; }
/* the opacity of all of it (xrc_touch.h) */
#define SHOW_US 4000000ull /* (faint controls shown so long) */
#define HOLD_US 1000000ull /* (a finger still for so long shows them) */
#define SHOW_A 0.6f
#define FAINT 0.25f /* (under this the controls count as faint) */
static volatile int t_reveal; /* (shown for a while whatever the opacity) */
static volatile int t_ask;    /* (asked for: the next tick starts the time) */
float xrc_touch_opacity(void) {
	const char *e = xrc_getenv("XRC_TOUCH_OPACITY");
	int v = e && *e ? atoi(e) : 100;
	return (float)(v < 0 ? 0 : v > 100 ? 100 : v) / 100.0f;
}
float xrc_touch_draw_alpha(int k) {
	float a = (k < XRC_TC_N ? xrc_touch_alpha(k) : 1.0f) * xrc_touch_opacity();
	return t_reveal && !t_edit && a < SHOW_A ? SHOW_A : a;
}
int xrc_touch_visible(void) { return t_edit || t_reveal || xrc_touch_opacity() > 0; }
__attribute__((weak)) void xrc_haptic_tick(void) {} /* (no vibrator here: xrc_android.c has the real one) */
static void haptic(void) { /* (XRC_TOUCH_HAPTICS=0: none) */
	const char *e = xrc_getenv("XRC_TOUCH_HAPTICS");
	if (!(e && *e == '0')) xrc_haptic_tick();
}

unsigned xrc_touch_state(void) { return __atomic_load_n(&t_st, __ATOMIC_ACQUIRE); }
unsigned xrc_touch_version(void) { return __atomic_load_n(&t_ver, __ATOMIC_ACQUIRE); }
int xrc_touch_on(void) { return t_off == 0; }
static void bump(void) { __atomic_add_fetch(&t_ver, 1, __ATOMIC_RELEASE); }

static int t_classic = -1; /* XRC_TOUCH_LAYOUT=classic (xrc_touch.h) */
int xrc_touch_classic(void) {
	if (t_classic < 0) { const char *e = xrc_getenv("XRC_TOUCH_LAYOUT"); t_classic = e && (!strcmp(e, "classic") || !strcmp(e, "1")); }
	return t_classic;
}
const char *xrc_touch_label(int k) {
	static const char *const l[XRC_TC_N] = {"A", "B", "X", "Y", "LB", "RB", "LT", "RT", "L3", "R3", "1", "0", ""};
	static const char *const lc[XRC_TC_N] = {"A", "B", "M", "E", "LB", "RB", "", "", "", "", "1", "0", "OPTIONS"}; /* (classic: X the map, Y the main menu) */
	return k >= 0 && k < XRC_TC_N ? (xrc_touch_classic() ? lc : l)[k] : "";
}
float xrc_touch_stick_reach(int ch) { return 0.13f * (float)ch; }

/* a control that would reach past a rounded corner's curve (radius rad, the corner at (ex, ey): the screen's) moved in
 * along x, away from that corner, until it is inside */
static void corner_fit(XrcTouchCtl *c, float ex, float ey, float rad, float sx, float sy) {
	/* (sx, sy: +1 / -1, the way into the screen from that corner) */
	float ccx = ex + sx * rad, ccy = ey + sy * rad, k;
	if (rad <= 0) return;
	for (k = 0; k < 64; k++) {
		float dx = c->x - ccx, dy = c->y - ccy, d = __builtin_sqrtf(dx * dx + dy * dy);
		/* (only the corner's square matters: past its centre either way the edge is straight) */
		if (dx * sx >= 0 || dy * sy >= 0 || d + c->r <= rad) return;
		c->x += sx * rad * 0.02f;
	}
}

int xrc_view_map(int cw, int ch, int *x0, int *y0, int *w, int *h); /* (xrc_rt.c: the picture in the window) */
/* the classic layout (XRC_TOUCH_LAYOUT=classic: xrc_android.c's until 2026-12-10, the same places and sizes): A, B, "1",
 * "0" and the OPTIONS bar on the picture (pillarboxed on a phone wider than 16:9), sized by its height; LB, RB, "E", "M"
 * by the screen's top corners. OPTIONS: a bar 8 r wide and 2 r high around its centre (hit, tov_paint) */
static void layout_classic(int cw, int ch, XrcTouchCtl c[XRC_TC_N]) {
	int px0 = 0, py0 = 0, pw = cw, ph = ch;
	float u, x0, y0, w, h, v = (float)ch, r = 0.065f * v, rs = 0.06f * v, pad = 0.012f * v;
	if (!xrc_view_map(cw, ch, &px0, &py0, &pw, &ph) || pw <= 0 || ph <= 0) { px0 = py0 = 0; pw = cw; ph = ch; }
	u = (float)ph; x0 = (float)px0; y0 = (float)py0; w = (float)pw; h = (float)ph;
	memset(c, 0, sizeof(XrcTouchCtl) * XRC_TC_N); /* (LT, RT, L3, R3: none) */
#define SET(k, X, Y, R) (c[k].x = (X), c[k].y = (Y), c[k].r = (R))
	SET(XRC_TC_A, x0 + w - 0.12f * u, y0 + h - 0.15f * u, 0.10f * u);
	SET(XRC_TC_B, x0 + w - 0.31f * u, y0 + h - 0.30f * u, 0.075f * u);
	SET(XRC_TC_BACK, x0 + w * 0.5f - 0.11f * u, y0 + 0.075f * u, 0.05f * u);
	SET(XRC_TC_START, x0 + w * 0.5f + 0.11f * u, y0 + 0.075f * u, 0.05f * u);
	SET(XRC_TC_LB, pad + rs, pad + rs, rs);
	SET(XRC_TC_RB, (float)cw - pad - rs, pad + rs, rs);
	SET(XRC_TC_Y, pad + r, 2.0f * pad + 2.0f * rs + r, r); /* ("E") */
	SET(XRC_TC_X, 2.0f * pad + 3.0f * r, 2.0f * pad + 2.0f * rs + r, r); /* ("M") */
	SET(XRC_TC_OPT, x0 + w * 0.5f, y0 + u - 0.035f * u - 0.0325f * u, 0.0325f * u); /* (the bar: 0.26 x 0.065 of the height, as before) */
#undef SET
}
/* in the window's pixels: sized by the window's height (u), placed from the safe area's edges -- the picture is
 * scaled to the window, so the controls sit on it or, on a phone wider than 16:9, partly over the bars */
void xrc_touch_layout(int cw, int ch, XrcTouchCtl c[XRC_TC_N]) {
	float u = (float)ch, l = (float)t_in[0], t = (float)t_in[1], r = (float)cw - (float)t_in[2], b = (float)ch - (float)t_in[3];
	float rs = 0.055f * u, rf = 0.062f * u, m = 0.014f * u, d = 0.125f * u, mx = (l + r) * 0.5f, ty = t + 0.088f * u;
	float fx = r - m - rf - d, fy = b - 0.24f * u; /* (the face buttons' diamond: its centre) */
	int k;
	if (xrc_touch_classic()) { layout_classic(cw, ch, c); goto corners; }
	if (r - l < 4.0f * u * 0.3f) { l = 0; r = (float)cw; } /* (insets that leave no room: none) */
	if (b - t < u * 0.5f) { t = 0; b = (float)ch; ty = 0.088f * u; fy = b - 0.24f * u; }
#define SET(k, X, Y, R) (c[k].x = (X), c[k].y = (Y), c[k].r = (R))
	SET(XRC_TC_LB, l + m + rs, t + 0.10f * u, rs);
	SET(XRC_TC_LT, l + m + rs, t + 0.245f * u, rs);
	SET(XRC_TC_RB, r - m - rs, t + 0.10f * u, rs);
	SET(XRC_TC_RT, r - m - rs, t + 0.245f * u, rs);
	SET(XRC_TC_L3, mx - 0.24f * u, ty, rs);
	SET(XRC_TC_BACK, mx - 0.105f * u, ty, rs);
	SET(XRC_TC_OPT, mx, ty, 0.034f * u);
	SET(XRC_TC_START, mx + 0.105f * u, ty, rs);
	SET(XRC_TC_R3, mx + 0.24f * u, ty, rs);
	SET(XRC_TC_Y, fx, fy - d, rf);
	SET(XRC_TC_X, fx - d, fy, rf);
	SET(XRC_TC_B, fx + d, fy, rf);
	SET(XRC_TC_A, fx, fy + d, rf);
#undef SET
corners:
	{ /* (the editor's: each control's own place and size -- xrc_touch.h) */
		int lay = xrc_touch_classic();
		if (!ov_ready) ov_load();
		for (k = 0; k < XRC_TC_N; k++) {
			if (c[k].r <= 0) continue;
			c[k].r *= ov[lay][k].s;
			if (ov[lay][k].moved) { c[k].x = ov[lay][k].fx * (float)cw; c[k].y = ov[lay][k].fy * (float)ch; }
		}
	}
	for (k = 0; k < XRC_TC_N; k++) { /* (the screen's rounded corners: in from each one's curve) */
		if (c[k].r <= 0 || ov[xrc_touch_classic()][k].moved) continue; /* (one moved by hand: where it was put) */
		corner_fit(&c[k], 0, 0, (float)t_rc[0], 1, 1);
		corner_fit(&c[k], (float)cw, 0, (float)t_rc[1], -1, 1);
		corner_fit(&c[k], (float)cw, (float)ch, (float)t_rc[2], -1, -1);
		corner_fit(&c[k], 0, (float)ch, (float)t_rc[3], 1, -1);
	}
}

/* ---- the fingers ---- */
#define TP_N 10
#define TC_STICK XRC_TC_N /* (a finger on stick k is TC_STICK + k; -1 nothing, -2 the menu's or let go for it) */
static struct { int id, ctl; float x, y; } tp[TP_N]; /* (x, y: where the finger last was -- the editor's pinch) */
static int ntp, menu_id = -1; /* (menu_id: the finger the open menu follows) */

/* the control at a window position: the nearest whose (a little larger than drawn) circle holds it, -1 none */
static int hit(float x, float y) {
	XrcTouchCtl c[XRC_TC_N];
	float best = 0;
	int k, at = -1;
	if (t_cw <= 0 || t_ch <= 0) return -1;
	xrc_touch_layout(t_cw, t_ch, c);
	for (k = 0; k < XRC_TC_N; k++) {
		float dx = x - c[k].x, dy = y - c[k].y, q;
		if (c[k].r <= 0) continue; /* (classic: not there) */
		if (k == XRC_TC_OPT && xrc_touch_classic()) { /* (the classic OPTIONS bar: its rectangle, a little larger) */
			float sl = 0.012f * (float)t_ch;
			if (dx >= -4.0f * c[k].r - sl && dx <= 4.0f * c[k].r + sl && dy >= -c[k].r - sl && dy <= c[k].r + sl) return k;
			continue;
		}
		q = (dx * dx + dy * dy) / (c[k].r * c[k].r);
		if (q <= 1.35f * 1.35f && (at < 0 || q < best)) { at = k; best = q; }
	}
	return at;
}
/* stick k's knob to the finger at (x, y), kept inside its ring; its axes set (-32767..32767, down positive) */
static void stick_move(int k, float x, float y) {
	float r = xrc_touch_stick_reach(t_ch), dx = x - stk[k].cx, dy = y - stk[k].cy, dd = __builtin_sqrtf(dx * dx + dy * dy);
	if (r <= 0) return;
	if (dd > r && dd > 0) { dx *= r / dd; dy *= r / dd; }
	stk[k].kx = stk[k].cx + dx; stk[k].ky = stk[k].cy + dy;
	{ /* (the right stick, the camera: XRC_MOUSE_SENS -- the deflection scaled, at most full) */
		float s = k == 1 ? xrc_mouse_sens() : 1.0f, ax = dx / r * 32767.0f * s, ay = dy / r * 32767.0f * s;
		t_axis[k * 2] = (short)(ax > 32767.0f ? 32767.0f : ax < -32767.0f ? -32767.0f : ax);
		t_axis[k * 2 + 1] = (short)(ay > 32767.0f ? 32767.0f : ay < -32767.0f ? -32767.0f : ay);
	}
}
static void stick_end(int k) { stk[k].on = 0; t_axis[k * 2] = t_axis[k * 2 + 1] = 0; }

/* what is held, to the game's controller and the drawing */
static void publish(void) {
	unsigned st = 1u << 31;
	int k;
	if (xrc_menu_is_open()) st |= 1u << 30; /* (the menu: nothing held for the game) */
	else for (k = 0; k < ntp; k++) if (tp[k].ctl >= 0 && tp[k].ctl < XRC_TC_N) st |= 1u << tp[k].ctl;
	t_btn[0] = st >> XRC_TC_A & 1; t_btn[1] = st >> XRC_TC_B & 1; t_btn[2] = st >> XRC_TC_X & 1; t_btn[3] = st >> XRC_TC_Y & 1;
	t_btn[4] = st >> XRC_TC_BACK & 1; t_btn[6] = st >> XRC_TC_START & 1; t_btn[7] = st >> XRC_TC_L3 & 1; t_btn[8] = st >> XRC_TC_R3 & 1;
	t_btn[9] = st >> XRC_TC_LB & 1; t_btn[10] = st >> XRC_TC_RB & 1;
	t_axis[4] = (st >> XRC_TC_LT & 1) ? 32767 : 0; t_axis[5] = (st >> XRC_TC_RT & 1) ? 32767 : 0; /* (the triggers: pulled all the way) */
	if (st >> 30 & 1) { t_axis[0] = t_axis[1] = t_axis[2] = t_axis[3] = 0; }
	__atomic_store_n(&t_st, st, __ATOMIC_RELEASE);
	bump();
}
int xrc_touch_pad(short axis[6], unsigned char btn[15]) {
	int on = (int)(xrc_touch_state() >> 31), k;
	if (axis) for (k = 0; k < 6; k++) axis[k] = on ? t_axis[k] : 0;
	if (btn) for (k = 0; k < 15; k++) btn[k] = on ? t_btn[k] : 0;
	return on;
}

/* once a frame (the drawing's thread; the fingers come from another): faint controls shown for a while -- asked for as
 * they come on, or by a finger off the buttons held still (a stick let rest at its middle) */
void xrc_touch_tick(unsigned long long now) {
	static unsigned long long until, still;
	static float op_was = -1;
	float op = xrc_touch_opacity(), r = xrc_touch_stick_reach(t_ch) * 0.15f;
	int k, hold = 0;
	if (op != op_was) { op_was = op; bump(); }
	for (k = 0; k < 2; k++) if (stk[k].on) { float dx = stk[k].kx - stk[k].cx, dy = stk[k].ky - stk[k].cy; if (dx * dx + dy * dy < r * r) hold = 1; }
	if (!hold || t_edit || xrc_menu_is_open()) still = 0;
	else if (!still) still = now;
	else if (now - still >= HOLD_US) t_ask = 1;
	if (t_ask) { t_ask = 0; until = now + SHOW_US; if (!t_reveal && op < FAINT) { t_reveal = 1; bump(); } }
	if (t_reveal && now >= until) { t_reveal = 0; bump(); }
}

/* ---- the layout editor (xrc_touch.h) ---- */
static int ed_sel = -1, ed_drag = -1, ed_pinch = -1; /* (the control chosen; the fingers dragging and pinching it) */
static float ed_ox, ed_oy, ed_d0, ed_s0;
static int ed_pdrag = -1; /* (the finger dragging the panel by its text: out of the way of what is under it) */
static float ed_px = -1, ed_py, ed_pox, ed_poy; /* (the panel put by hand, its corner in window fractions; -1: placed by itself) */
int xrc_touch_editing(void) { return t_edit; }
int xrc_touch_edit_sel(void) { return t_edit ? ed_sel : -1; }
const char *xrc_touch_edit_label(int k) {
	static const char *const l[XRC_TE_N] = {"SIZE -", "SIZE +", "OPACITY -", "OPACITY +", "RESET", "RESET ALL", "MOVE: GROUP", "DONE"};
	if (k == XRC_TE_GROUP && !ed_group) return "MOVE: BUTTON";
	return k >= 0 && k < XRC_TE_N ? l[k] : "";
}
/* the panel: in the screen's middle, out of the chosen control's way (then at the top or the bottom); two lines of text
 * (what to do, the chosen control's size and opacity) over SIZE - + OPACITY - + and RESET, RESET ALL, DONE */
void xrc_touch_edit_panel(int cw, int ch, XrcTouchRect *pn, XrcTouchRect b[XRC_TE_N]) {
	float u = (float)ch, w = 0.92f * (float)cw < 1.25f * u ? 0.92f * (float)cw : 1.25f * u, h = 0.37f * u;
	float x0 = ((float)cw - w) * 0.5f, y0 = ((float)ch - h) * 0.5f, g = 0.016f * u, bh = 0.085f * u, bw;
	int k;
	{ /* (the middle, the top or the bottom: where it covers the fewest controls -- never the chosen one if it can help it) */
		XrcTouchCtl c[XRC_TC_N];
		float cand[3], best_y = y0;
		int j, best = 1 << 30;
		cand[0] = y0; cand[1] = (float)t_in[1] + 0.02f * u; cand[2] = (float)ch - (float)t_in[3] - h - 0.02f * u;
		xrc_touch_layout(cw, ch, c);
		for (j = 0; j < 3; j++) {
			int n = 0;
			for (k = 0; k < XRC_TC_N; k++)
				if (c[k].r > 0 && c[k].x + c[k].r > x0 && c[k].x - c[k].r < x0 + w && c[k].y + c[k].r > cand[j] && c[k].y - c[k].r < cand[j] + h)
					n += xrc_touch_edit_chosen(k) ? 100 : 1;
			if (n < best) { best = n; best_y = cand[j]; }
		}
		y0 = best_y;
	}
	if (ed_px >= 0) { /* (dragged there) */
		x0 = ed_px * (float)cw; y0 = ed_py * (float)ch;
		if (x0 > (float)cw - w) x0 = (float)cw - w;
		if (y0 > (float)ch - h) y0 = (float)ch - h;
		if (x0 < 0) x0 = 0;
		if (y0 < 0) y0 = 0;
	}
	pn->x = x0; pn->y = y0; pn->w = w; pn->h = h;
	bw = (w - 5.0f * g) / 4.0f;
	for (k = 0; k < 4; k++) { b[k].x = x0 + g + (float)k * (bw + g); b[k].y = y0 + h - 2.0f * bh - 2.0f * g; b[k].w = bw; b[k].h = bh; }
	bw = (w - (float)(XRC_TE_N - 3) * g) / (float)(XRC_TE_N - 4);
	for (k = 4; k < XRC_TE_N; k++) { b[k].x = x0 + g + (float)(k - 4) * (bw + g); b[k].y = y0 + h - bh - g; b[k].w = bw; b[k].h = bh; }
}
static int tp_at(int id) { int k; for (k = 0; k < ntp && tp[k].id != id; k++) {} return k; }
void xrc_touch_edit(int on) {
	if (t_off || !on == !t_edit) return;
	if (!ov_ready) ov_load();
	ntp = 0; menu_id = -1; ed_drag = ed_pinch = ed_pdrag = -1; ed_sel = -1; ed_px = -1;
	stick_end(0); stick_end(1);
	t_edit = on;
	if (on) { xrc_touch_show(1); xrc_log("xrc: touch: the layout editor open\n"); }
	else ov_save();
	publish();
}
static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }
/* the groups (MOVE: GROUP): per layout, each control's (-1: none -- not there). New: the face buttons; LB + LT; RB + RT;
 * the top row (L3, "1", OPTIONS, "0", R3). Classic: A + B; LB with E and M under it; RB; "1" + "0"; the OPTIONS bar */
static const signed char grp_of[2][XRC_TC_N] = {
	/* A  B  X  Y  LB RB LT RT L3 R3 BACK START OPT */
	{0, 0, 0, 0, 1, 2, 1, 2, 3, 3, 3, 3, 3},
	{0, 0, 1, 1, 1, 2, -1, -1, -1, -1, 3, 3, 4},
};
static const char *const grp_name[2][5] = {{"FACE BUTTONS", "LEFT SHOULDER", "RIGHT SHOULDER", "TOP ROW", ""}, {"A AND B", "LB, E AND M", "RB", "1 AND 0", "OPTIONS"}};
int xrc_touch_edit_chosen(int k) {
	int lay = xrc_touch_classic();
	if (!t_edit || ed_sel < 0 || k < 0 || k >= XRC_TC_N) return 0;
	return k == ed_sel || (ed_group && grp_of[lay][k] >= 0 && grp_of[lay][k] == grp_of[lay][ed_sel]);
}
const char *xrc_touch_edit_sel_name(void) {
	int lay = xrc_touch_classic();
	if (!t_edit || ed_sel < 0) return "";
	return ed_group && grp_of[lay][ed_sel] >= 0 ? grp_name[lay][(int)grp_of[lay][ed_sel]] : tc_name[ed_sel];
}
/* the chosen controls as they are now (window pixels: their centres, radii; their sizes) -- a gesture's start */
static float g0x[XRC_TC_N], g0y[XRC_TC_N], g0r[XRC_TC_N], g0s[XRC_TC_N], g0cx, g0cy;
static void grp_snap(void) {
	XrcTouchCtl c[XRC_TC_N];
	int k, n = 0, lay = xrc_touch_classic();
	xrc_touch_layout(t_cw, t_ch, c);
	g0cx = g0cy = 0;
	for (k = 0; k < XRC_TC_N; k++) {
		g0x[k] = c[k].x; g0y[k] = c[k].y; g0r[k] = c[k].r; g0s[k] = ov[lay][k].s;
		if (xrc_touch_edit_chosen(k) && c[k].r > 0) { g0cx += c[k].x; g0cy += c[k].y; n++; }
	}
	if (n) { g0cx /= (float)n; g0cy /= (float)n; }
}
/* the chosen controls placed at their snapshot's places moved by (dx, dy) and scaled about its middle by q (sizes too),
 * kept on the screen as one (moved back in together) */
static void grp_place(float dx, float dy, float q) {
	int k, lay = xrc_touch_classic();
	float lo_x = -1e9f, hi_x = 1e9f, lo_y = -1e9f, hi_y = 1e9f, sx, sy;
	for (k = 0; k < XRC_TC_N; k++) { /* (q: within every chosen one's size limits) */
		if (!xrc_touch_edit_chosen(k) || g0r[k] <= 0 || g0s[k] <= 0) continue;
		if (q * g0s[k] < 0.5f) q = 0.5f / g0s[k];
		if (q * g0s[k] > 2.5f) q = 2.5f / g0s[k];
	}
	for (k = 0; k < XRC_TC_N; k++) { /* (how far the group may move: each one inside the window) */
		float x, y, r;
		if (!xrc_touch_edit_chosen(k) || g0r[k] <= 0) continue;
		x = g0cx + (g0x[k] - g0cx) * q; y = g0cy + (g0y[k] - g0cy) * q; r = g0r[k] * q;
		if (r - x > lo_x) lo_x = r - x;
		if ((float)t_cw - r - x < hi_x) hi_x = (float)t_cw - r - x;
		if (r - y > lo_y) lo_y = r - y;
		if ((float)t_ch - r - y < hi_y) hi_y = (float)t_ch - r - y;
	}
	sx = lo_x > hi_x ? (lo_x + hi_x) * 0.5f : dx < lo_x ? lo_x : dx > hi_x ? hi_x : dx;
	sy = lo_y > hi_y ? (lo_y + hi_y) * 0.5f : dy < lo_y ? lo_y : dy > hi_y ? hi_y : dy;
	for (k = 0; k < XRC_TC_N; k++) {
		if (!xrc_touch_edit_chosen(k) || g0r[k] <= 0) continue;
		ov[lay][k].fx = (g0cx + (g0x[k] - g0cx) * q + sx) / (float)t_cw;
		ov[lay][k].fy = (g0cy + (g0y[k] - g0cy) * q + sy) / (float)t_ch;
		ov[lay][k].s = clampf(g0s[k] * q, 0.5f, 2.5f);
		ov[lay][k].moved = 1;
	}
}
static void ed_action(int k) {
	int lay = xrc_touch_classic(), c = ed_sel, i;
	switch (k) {
	case XRC_TE_SIZE_DN: case XRC_TE_SIZE_UP:
		if (c >= 0) {
			float s = clampf((float)(int)(ov[lay][c].s * 10.0f + (k == XRC_TE_SIZE_UP ? 1.5f : -0.5f)) / 10.0f, 0.5f, 2.5f);
			if (ed_group && t_cw > 0 && t_ch > 0) { grp_snap(); grp_place(0, 0, s / ov[lay][c].s); } /* (the group about its middle) */
			else ov[lay][c].s = s;
		}
		break;
	case XRC_TE_OPA_DN: case XRC_TE_OPA_UP:
		if (c >= 0) {
			float a = clampf((float)(int)(ov[lay][c].a * 10.0f + (k == XRC_TE_OPA_UP ? 1.5f : -0.5f)) / 10.0f, 0.1f, 1.0f);
			for (i = 0; i < XRC_TC_N; i++) if (xrc_touch_edit_chosen(i)) ov[lay][i].a = a;
		} else { /* (nothing chosen: the opacity of all of it, 0..1 -- the menu's TOUCH OPACITY, into the .cfg) */
			char v[8];
			int p = ((int)(xrc_touch_opacity() * 100.0f + 0.5f) + (k == XRC_TE_OPA_UP ? 5 : -5) + 2) / 5 * 5;
			snprintf(v, sizeof v, "%d", p < 0 ? 0 : p > 100 ? 100 : p);
			xrc_menu_set("XRC_TOUCH_OPACITY", v);
		}
		break;
	case XRC_TE_RESET: if (c >= 0) { for (i = 0; i < XRC_TC_N; i++) if (i != c && xrc_touch_edit_chosen(i)) ov_reset(lay, i); ov_reset(lay, c); } break;
	case XRC_TE_RESET_ALL: for (i = 0; i < XRC_TC_N; i++) ov_reset(lay, i); break;
	case XRC_TE_GROUP: ed_group = !ed_group; break;
	case XRC_TE_DONE: xrc_touch_edit(0); return;
	}
}
static int in_rect(const XrcTouchRect *r, float x, float y) { return x >= r->x && x < r->x + r->w && y >= r->y && y < r->y + r->h; }
static int hit(float x, float y);
static void ed_down(int id, float x, float y, int first) {
	XrcTouchRect pn, b[XRC_TE_N];
	int k;
	if (first) { ntp = 0; ed_drag = ed_pinch = ed_pdrag = -1; }
	if (ntp < TP_N) { tp[ntp].id = id; tp[ntp].ctl = -3; tp[ntp].x = x; tp[ntp].y = y; ntp++; }
	if (t_cw <= 0 || t_ch <= 0) return;
	xrc_touch_edit_panel(t_cw, t_ch, &pn, b);
	for (k = 0; k < XRC_TE_N; k++) if (in_rect(&b[k], x, y)) { haptic(); ed_action(k); bump(); return; }
	if (ed_drag >= 0 && ed_pinch < 0 && ed_sel >= 0) { /* (a second finger: a pinch, the chosen control resized) */
		int d = tp_at(ed_drag);
		if (d < ntp) {
			float dx = x - tp[d].x, dy = y - tp[d].y;
			ed_pinch = id; ed_d0 = __builtin_sqrtf(dx * dx + dy * dy); ed_s0 = ov[xrc_touch_classic()][ed_sel].s;
			grp_snap(); /* (MOVE: GROUP -- scaled from here) */
			return;
		}
	}
	if (in_rect(&pn, x, y)) { ed_pdrag = id; ed_pox = pn.x - x; ed_poy = pn.y - y; return; } /* (the panel itself, over whatever is under it) */
	k = hit(x, y);
	if (k >= 0) {
		XrcTouchCtl c[XRC_TC_N];
		xrc_touch_layout(t_cw, t_ch, c);
		ed_sel = k; ed_drag = id; ed_ox = c[k].x - x; ed_oy = c[k].y - y;
		grp_snap(); /* (MOVE: GROUP -- moved from here) */
		haptic();
	} else ed_sel = -1;
	bump();
}
static void ed_move(int id, float x, float y) {
	int k = tp_at(id), lay = xrc_touch_classic();
	if (k == ntp) return;
	tp[k].x = x; tp[k].y = y;
	if (id == ed_pdrag && t_cw > 0 && t_ch > 0) {
		ed_px = clampf((x + ed_pox) / (float)t_cw, 0, 1); ed_py = clampf((y + ed_poy) / (float)t_ch, 0, 1);
		bump();
		return;
	}
	if (ed_sel < 0 || t_cw <= 0 || t_ch <= 0) return;
	if (ed_pinch >= 0 && (id == ed_pinch || id == ed_drag)) {
		int a = tp_at(ed_drag), b = tp_at(ed_pinch);
		if (a < ntp && b < ntp && ed_d0 > 8.0f) {
			float dx = tp[a].x - tp[b].x, dy = tp[a].y - tp[b].y;
			if (ed_group) grp_place(0, 0, __builtin_sqrtf(dx * dx + dy * dy) / ed_d0);
			else ov[lay][ed_sel].s = clampf(ed_s0 * __builtin_sqrtf(dx * dx + dy * dy) / ed_d0, 0.5f, 2.5f);
			bump();
		}
	} else if (id == ed_drag && ed_group) { /* (the group: as placed, moved with the finger) */
		grp_place(x + ed_ox - g0x[ed_sel], y + ed_oy - g0y[ed_sel], 1);
		bump();
	} else if (id == ed_drag) {
		XrcTouchCtl c[XRC_TC_N];
		float r;
		xrc_touch_layout(t_cw, t_ch, c);
		r = c[ed_sel].r;
		ov[lay][ed_sel].fx = clampf((x + ed_ox) / (float)t_cw, r / (float)t_cw, 1.0f - r / (float)t_cw);
		ov[lay][ed_sel].fy = clampf((y + ed_oy) / (float)t_ch, r / (float)t_ch, 1.0f - r / (float)t_ch);
		ov[lay][ed_sel].moved = 1;
		bump();
	}
}
static void ed_up(int id) {
	int k = tp_at(id);
	if (id == ed_pinch || id == ed_drag) { ed_pinch = -1; ed_drag = -1; }
	if (id == ed_pdrag) ed_pdrag = -1;
	if (k < ntp) tp[k] = tp[--ntp];
	bump();
}

void xrc_touch_show(int on) {
	unsigned st = xrc_touch_state();
	if (!on && t_edit) xrc_touch_edit(0); /* (a controller used: the editor ends, saved) */
	if (t_off || !on == !(st >> 31)) return;
	if (!on) {
		memset((void *)t_btn, 0, sizeof t_btn);
		memset((void *)t_axis, 0, sizeof t_axis);
		stk[0].on = stk[1].on = 0;
		ntp = 0; menu_id = -1;
		st = 0;
	} else {
		st = 1u << 31;
		t_ask = 1; /* (come on: seen for a while, however faint -- xrc_touch_tick) */
		if (xrc_getenv("XRC_BOOST_MENU_OPEN") && !xrc_menu_is_open()) xrc_menu_show(1); /* (tests: the menu open whenever the controls show) */
		if (xrc_menu_is_open()) st |= 1u << 30;
	}
	__atomic_store_n(&t_st, st, __ATOMIC_RELEASE);
	bump();
}
void xrc_touch_init(void) {
	const char *e = xrc_getenv("XRC_TOUCH");
	t_off = e && atoi(e) == 0;
	if (!t_off) xrc_touch_show(1);
}
void xrc_touch_window(int cw, int ch) {
	if (cw == t_cw && ch == t_ch) return;
	t_cw = cw; t_ch = ch;
	bump();
}
void xrc_touch_insets(int l, int t, int r, int b) {
	if (l == t_in[0] && t == t_in[1] && r == t_in[2] && b == t_in[3]) return;
	t_in[0] = l < 0 ? 0 : l; t_in[1] = t < 0 ? 0 : t; t_in[2] = r < 0 ? 0 : r; t_in[3] = b < 0 ? 0 : b;
	bump();
}
void xrc_touch_corners(int tl, int tr, int br, int bl) {
	if (tl == t_rc[0] && tr == t_rc[1] && br == t_rc[2] && bl == t_rc[3]) return;
	t_rc[0] = tl; t_rc[1] = tr; t_rc[2] = br; t_rc[3] = bl;
	bump();
}

/* the menu opened from the touch screen: every finger now the menu's (the game gets nothing held, the sticks centred) */
static void menu_open(void) {
	int k;
	for (k = 0; k < ntp; k++) tp[k].ctl = -2;
	stick_end(0); stick_end(1);
	xrc_menu_show(1);
}
void xrc_touch_cancel(void) {
	if (t_off) return;
	if (t_edit) { ntp = 0; ed_drag = ed_pinch = ed_pdrag = -1; bump(); return; }
	if (menu_id >= 0 && xrc_menu_is_open() && t_cw > 0) xrc_menu_touch(3, 0, 0, t_cw, t_ch);
	ntp = 0; menu_id = -1;
	stick_end(0); stick_end(1);
	if (xrc_touch_state() >> 31) publish();
}
void xrc_touch_down(int id, float x, float y, int first) {
	int ctl = -1, k;
	if (t_off) return;
	if (t_edit) { ed_down(id, x, y, first); return; }
	if (first) { ntp = 0; menu_id = -1; stick_end(0); stick_end(1); }
	xrc_touch_show(1);
	if (xrc_menu_is_open()) { /* (the in-game menu: the first finger taps / drags it) */
		if (menu_id < 0 && t_cw > 0) { menu_id = id; xrc_menu_touch(0, x, y, t_cw, t_ch); }
		ctl = -2;
	} else if (t_cw > 0 && t_ch > 0) {
		ctl = hit(x, y);
		if (ctl >= 0) haptic(); /* (a button: a tick -- XRC_TOUCH_HAPTICS) */
		if (ctl == XRC_TC_OPT) { menu_open(); ctl = -2; } /* (OPTIONS: the menu, at once) */
		else if (ctl < 0) { /* (off the buttons: a stick, by the half of the screen it is on -- one finger each) */
			int s = x >= (float)t_cw * 0.5f;
			if (!stk[s].on) {
				stk[s].cx = x; stk[s].cy = y;
				stick_move(s, x, y);
				stk[s].on = 1;
				ctl = TC_STICK + s;
			}
		}
	}
	if (ntp < TP_N) { tp[ntp].id = id; tp[ntp].ctl = ctl; tp[ntp].x = x; tp[ntp].y = y; ntp++; }
	{ /* (the pair Input Map > Options Menu names -- XRC_MENU_COMBO -- both held: the menu, neither alone. "startselect"
	   * (default) "1" + "0", "lbrb" LB + RB; "lbrbhold" (XIII-2: LB + RB is the game's) none -- OPTIONS is the touch way) */
		static int c1 = -2, c2;
		if (c1 == -2) {
			const char *e = xrc_getenv("XRC_MENU_COMBO");
			if (e && !strcmp(e, "lbrbhold")) c1 = -1;
			else if (e && !strcmp(e, "lbrb")) { c1 = XRC_TC_LB; c2 = XRC_TC_RB; }
			else { c1 = XRC_TC_BACK; c2 = XRC_TC_START; }
		}
		if (c1 >= 0 && (ctl == c1 || ctl == c2)) {
			int h1 = 0, h2 = 0;
			for (k = 0; k < ntp; k++) { h1 |= tp[k].ctl == c1; h2 |= tp[k].ctl == c2; }
			if (h1 && h2) menu_open();
		}
	}
	publish();
}
void xrc_touch_move(int id, float x, float y) {
	int k;
	if (t_off) return;
	if (t_edit) { ed_move(id, x, y); return; }
	for (k = 0; k < ntp && tp[k].id != id; k++) {}
	if (k == ntp) return;
	if (xrc_menu_is_open()) {
		if (id == menu_id && t_cw > 0) xrc_menu_touch(1, x, y, t_cw, t_ch);
		return;
	}
	if (tp[k].ctl >= TC_STICK) stick_move(tp[k].ctl - TC_STICK, x, y);
	else if (tp[k].ctl >= 0 || tp[k].ctl == -1) { /* (a finger sliding from one button to another presses that one; off them, none) */
		int b = hit(x, y);
		if (b == XRC_TC_OPT) b = -1; /* (OPTIONS only by a tap on it) */
		if (b >= 0 || tp[k].ctl >= 0) {
			if (b == tp[k].ctl) return;
			if (b >= 0) haptic(); /* (slid onto another button) */
			tp[k].ctl = b;
		} else return;
	} else return;
	publish();
}
void xrc_touch_up(int id, float x, float y) {
	int k;
	if (t_off) return;
	if (t_edit) { ed_up(id); return; }
	for (k = 0; k < ntp && tp[k].id != id; k++) {}
	if (id == menu_id) {
		if (xrc_menu_is_open() && t_cw > 0) xrc_menu_touch(2, x, y, t_cw, t_ch);
		menu_id = -1;
	}
	if (k < ntp) {
		if (tp[k].ctl >= TC_STICK) stick_end(tp[k].ctl - TC_STICK);
		tp[k] = tp[--ntp];
	}
	publish();
}
int xrc_touch_stick(int k, float *cx, float *cy, float *kx, float *ky) {
	if (!stk[k].on) return 0;
	*cx = stk[k].cx; *cy = stk[k].cy; *kx = stk[k].kx; *ky = stk[k].ky;
	return 1;
}
#endif
