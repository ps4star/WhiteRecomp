/* xrc_ios.c -- the iOS / iPadOS app around the game (-DXRC_IOS; the same file in WhiteRecomp, AlbaRecomp and
 * WeissRecomp: the game's names come from xrc_ios_game.h).
 *
 * main() runs UIApplicationMain on the process's main thread: an app delegate, a full-screen window, a view controller
 * (no status bar, the home indicator hidden, landscape only, the screen's edges' gestures deferred to the game) and its
 * view, whose layer is a CAMetalLayer -- the game draws into it with Vulkan through MoltenVK (VK_EXT_metal_surface; the
 * app's Frameworks/MoltenVK.framework). The game's own main() (xrc_rt.c, renamed xrc_ios_game_main) runs on a thread of
 * its own with a large stack, as on Android; it takes this file's events (vk_d3d9.c pump_events: xrc_ios_poll) and, while
 * the app is in the background, waits in xrc_ios_park (an app may not send work to the GPU from the background).
 * Plain C over the Objective-C runtime (objc_msgSend cast to each method's exact type -- never called as a variadic
 * function: arm64 passes those arguments elsewhere), the classes made at run time (objc_allocateClassPair), as the macOS
 * window (xrc_cocoa.c) is; the frameworks linked (the iPhoneOS SDK's .tbd stubs).
 *
 * The player's files: the app's Documents folder, which the Files app shows ("On My iPhone / iPad" > the app's name:
 * UIFileSharingEnabled + LSSupportsOpeningDocumentsInPlace) and a Mac's Finder or Windows' Apple Devices app can copy to
 * (File Sharing):
 *   Documents/<the game's folder>   the game, copied from a PC (FINAL FANTASY XIII: white_data/prog/win/bin/ffxiiiimg.exe
 *                                   in it) -- or Documents itself, or the folder named in Documents/game_dir.txt
 *   Documents/<App>.cfg             the game's options (KEY=value lines, as the launcher writes them), over the app's own
 *                                   <App>.cfg (the options it was built with: in the app bundle)
 *   Documents/<App>.log             everything the game prints (the last run's: <App>.prev.log)
 *   Documents/cdrive                the saves (and the pipeline cache) -- in the app's container, kept by iCloud /
 *                                   Finder backups
 * Until the game's folder is there the screen says where to put it, and looks again every 2 s.
 *
 * Touch: the touch controls (xrc_touch.c) over the picture, inside the safe area (the notch / Dynamic Island, the
 * rounded corners, the home indicator: the view's safeAreaInsets). Game controllers: the GameController framework
 * (GCController's extended gamepads: Xbox, PlayStation, MFi, Switch Pro), read 120 times a second on the main thread,
 * merged with the touch controls into the one controller the game sees (hle_dinput.c: xrc_android_player -- the same
 * three calls as Android's). A hardware keyboard: its keys (UIKey's HID usage = SDL's scancode) as the keyboard. */
#ifdef XRC_IOS
#include <objc/runtime.h>
#include <objc/message.h>
#include <CoreGraphics/CGGeometry.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "xrc_env.h"
#include "xrc_ios.h"
#include "xrc_posix.h" /* (xrc_mono_ns, xrc_cond_wait_mono) */
#include "xrc_ios_game.h" /* (XRC_IOS_APP, XRC_IOS_FOLDER, XRC_IOS_EXE, XRC_IOS_TITLE) */
#include "xrc_touch.h"
#include "xrc_menu.h"

int xrc_ios_game_main(int argc, char **argv); /* (xrc_rt.c's main) */
void host_audio_mute_all(int on);           /* (host_audio.c: its header not included -- its xrc_quiet.h would change this file's fprintf) */
extern int UIApplicationMain(int argc, char **argv, id principal, id delegate);
void *objc_autoreleasePoolPush(void); /* (the runtime's, not in its public headers) */
void objc_autoreleasePoolPop(void *pool);
extern void NSSetUncaughtExceptionHandler(void (*handler)(id)); /* (Foundation) */

/* ---- messages: SEND(return type, (id, SEL, argument types...), receiver, "selector:", arguments...); SEND0 without
 * arguments (two macros: a SEND in another's arguments must expand) */
#define SELN(name) ({ static SEL s_; if (!s_) s_ = sel_registerName(name); s_; })
#define SEND(R, ARGS, o, name, ...) ({ id o_ = (id)(o); SEL s_ = SELN(name); ((R(*) ARGS)(void *)objc_msgSend)(o_, s_, __VA_ARGS__); })
#define SEND0(R, ARGS, o, name) ({ id o_ = (id)(o); SEL s_ = SELN(name); ((R(*) ARGS)(void *)objc_msgSend)(o_, s_); })
#define CLS(name) ((id)objc_getClass(name))
typedef struct { CGFloat top, left, bottom, right; } XEdge; /* (UIEdgeInsets) */
static id nsstr(const char *s) { return SEND(id, (id, SEL, const char *), CLS("NSString"), "stringWithUTF8String:", s); }
static const char *utf8(id s) { return s ? SEND0(const char *, (id, SEL), s, "UTF8String") : 0; }
static int responds(id o, const char *sel) { return o && SEND(BOOL, (id, SEL, SEL), o, "respondsToSelector:", sel_registerName(sel)); }
static id ns_index(id arr, unsigned long i) { return SEND(id, (id, SEL, unsigned long), arr, "objectAtIndex:", i); }
static unsigned long ns_count(id arr) { return arr ? SEND0(unsigned long, (id, SEL), arr, "count") : 0; }

/* ---- the state shared with the game's thread */
static id app_obj, win_obj, vc_obj, view_obj, label_obj, poll_timer;
static void *volatile layer_obj;
static volatile int px_w, px_h, in_bg = 1, active, refresh_hz = 60;
static char docs[1024], gamedir[1200], app_bundle[1024]; /* (app_bundle: the .app -- the game in it, game/: the launcher's Game in the App) */
static volatile int game_started;

/* events for the game's thread */
#define QN 512u
static XrcIEvent q[QN];
static unsigned qh, qt;
static pthread_mutex_t qm = PTHREAD_MUTEX_INITIALIZER;
static void push(int type, int a, int b) {
	pthread_mutex_lock(&qm);
	if (qh - qt < QN) { XrcIEvent *e = &q[qh++ % QN]; e->type = type; e->a = a; e->b = b; }
	pthread_mutex_unlock(&qm);
}
int xrc_ios_poll(XrcIEvent *e) {
	int r;
	pthread_mutex_lock(&qm);
	r = qt != qh;
	if (r) *e = q[qt++ % QN];
	pthread_mutex_unlock(&qm);
	return r;
}
void *xrc_ios_layer(void) { return layer_obj; }
void xrc_ios_pixel_size(int *w, int *h) { *w = px_w; *h = px_h; }
int xrc_ios_hidden(void) { return __atomic_load_n(&in_bg, __ATOMIC_ACQUIRE); }
int xrc_ios_refresh_hz(void) { return refresh_hz; }

/* ---- the background: the game's thread waits in xrc_ios_park while the app is there */
static pthread_mutex_t pk_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pk_c = PTHREAD_COND_INITIALIZER;
static int parked;
void xrc_ios_park(void) {
	if (!__atomic_load_n(&in_bg, __ATOMIC_ACQUIRE)) return;
	pthread_mutex_lock(&pk_m);
	if (in_bg) {
		fprintf(stderr, "xrc: ios: in the background: the game waits\n");
		parked = 1;
		pthread_cond_broadcast(&pk_c);
		while (in_bg) pthread_cond_wait(&pk_c, &pk_m);
		parked = 0;
		fprintf(stderr, "xrc: ios: in front again: the game goes on\n");
	}
	pthread_mutex_unlock(&pk_m);
}
static void bg_set(int on) {
	pthread_mutex_lock(&pk_m);
	__atomic_store_n(&in_bg, on, __ATOMIC_RELEASE);
	pthread_cond_broadcast(&pk_c);
	if (on && game_started) { /* (up to 1.5 s for the game's thread to stop at its next frame: nothing submitted after) */
		unsigned long long until = xrc_mono_ns() + 1500000000ull; /* (not the wall clock's: set back meanwhile, iOS ended the app for it) */
		while (!parked && in_bg) if (!xrc_cond_wait_mono(&pk_c, &pk_m, until)) break;
		if (!parked) fprintf(stderr, "xrc: ios: the game's thread did not stop within 1.5 s of going to the background\n");
	}
	pthread_mutex_unlock(&pk_m);
}

/* ---- a message to the player */
typedef struct { char title[256], text[2048]; volatile int done; } Alert;
static void alert_show(void *ctx) {
	Alert *a = (Alert *)ctx;
	id ac, ok;
	if (!vc_obj) { a->done = 1; return; }
	ac = SEND(id, (id, SEL, id, id, long), CLS("UIAlertController"), "alertControllerWithTitle:message:preferredStyle:", nsstr(a->title), nsstr(a->text), 1L /* UIAlertControllerStyleAlert */);
	ok = SEND(id, (id, SEL, id, long, void (^)(id)), CLS("UIAlertAction"), "actionWithTitle:style:handler:", nsstr("OK"), 0L, ^(id act) { (void)act; a->done = 1; });
	SEND(void, (id, SEL, id), ac, "addAction:", ok);
	SEND(void, (id, SEL, id, BOOL, id), vc_obj, "presentViewController:animated:completion:", ac, (BOOL)1, (id)0);
}
void xrc_ios_alert(const char *title, const char *text) {
	static Alert a;
	fprintf(stderr, "xrc: %s: %s\n", title, text);
	fflush(stderr);
	if (!vc_obj || pthread_main_np()) return; /* (no window yet; or the main thread itself: it cannot wait for its own alert) */
	snprintf(a.title, sizeof a.title, "%s", title);
	snprintf(a.text, sizeof a.text, "%s", text);
	a.done = 0;
	dispatch_async_f(dispatch_get_main_queue(), &a, alert_show);
	while (!a.done) usleep(50000);
}

/* ---- the view's size, scale and safe area (the main thread) */
static void geom_update(void) {
	CGRect b;
	CGFloat s;
	XEdge in;
	int w, h;
	if (!view_obj) return;
	b = SEND0(CGRect, (id, SEL), view_obj, "bounds");
	s = SEND0(CGFloat, (id, SEL), view_obj, "contentScaleFactor");
	w = (int)(b.size.width * s + 0.5); h = (int)(b.size.height * s + 0.5);
	if (w <= 0 || h <= 0) return;
	if (layer_obj) SEND(void, (id, SEL, CGSize), (id)layer_obj, "setDrawableSize:", CGSizeMake((CGFloat)w, (CGFloat)h));
	in = SEND0(XEdge, (id, SEL), view_obj, "safeAreaInsets");
	if (w != px_w || h != px_h) fprintf(stderr, "xrc: ios: the view: %dx%d pixels (%.0fx%.0f points, scale %.2f)\n", w, h, b.size.width, b.size.height, s);
	px_w = w; px_h = h;
	xrc_touch_window(w, h);
	{
		int l = (int)(in.left * s + 0.5), t = (int)(in.top * s + 0.5), r = (int)(in.right * s + 0.5), bo = (int)(in.bottom * s + 0.5);
		static int was[4] = {-1, -1, -1, -1};
		if (l != was[0] || t != was[1] || r != was[2] || bo != was[3]) {
			fprintf(stderr, "xrc: ios: the safe area's insets: %d %d %d %d pixels (left top right bottom)\n", l, t, r, bo);
			was[0] = l; was[1] = t; was[2] = r; was[3] = bo;
		}
		xrc_touch_insets(l, t, r, bo);
	}
}

/* ---- touches: UITouch objects to small ids (stable while each is down) */
#define TM_N 16
static struct { id t; int id; } tm[TM_N];
static int ntm, tm_next = 1;
static int touch_id(id t, int add) {
	int k;
	for (k = 0; k < ntm; k++) if (tm[k].t == t) return tm[k].id;
	if (!add || ntm >= TM_N) return -1;
	tm[ntm].t = t; tm[ntm].id = tm_next++;
	return tm[ntm++].id;
}
static void touch_forget(id t) {
	int k;
	for (k = 0; k < ntm; k++) if (tm[k].t == t) { tm[k] = tm[--ntm]; return; }
}
static void touch_at(id t, float *x, float *y) {
	CGPoint p = SEND(CGPoint, (id, SEL, id), t, "locationInView:", view_obj);
	CGFloat s = SEND0(CGFloat, (id, SEL), view_obj, "contentScaleFactor");
	*x = (float)(p.x * s); *y = (float)(p.y * s);
}
/* phase 0 began, 1 moved, 2 ended, 3 cancelled */
static void touches(id set, int phase) {
	id arr = set ? SEND0(id, (id, SEL), set, "allObjects") : 0;
	unsigned long n = ns_count(arr), i;
	if (!xrc_touch_on()) return;
	geom_update();
	for (i = 0; i < n; i++) {
		id t = ns_index(arr, i);
		float x, y;
		int k;
		touch_at(t, &x, &y);
		if (phase == 0) { int first = ntm == 0; if ((k = touch_id(t, 1)) >= 0) xrc_touch_down(k, x, y, first); }
		else if (phase == 1) { if ((k = touch_id(t, 0)) >= 0) xrc_touch_move(k, x, y); }
		else {
			if ((k = touch_id(t, 0)) >= 0) xrc_touch_up(k, x, y);
			touch_forget(t);
		}
	}
	if (phase >= 2 && ntm == 0) xrc_touch_cancel(); /* (the last finger up: anything left let go) */
}
static void m_touches_began(id self, SEL s, id set, id ev) { (void)self; (void)s; (void)ev; touches(set, 0); }
static void m_touches_moved(id self, SEL s, id set, id ev) { (void)self; (void)s; (void)ev; touches(set, 1); }
static void m_touches_ended(id self, SEL s, id set, id ev) { (void)self; (void)s; (void)ev; touches(set, 2); }
static void m_touches_cancelled(id self, SEL s, id set, id ev) { (void)self; (void)s; (void)ev; touches(set, 3); ntm = 0; xrc_touch_cancel(); }

/* ---- a hardware keyboard (iPad): UIPress's key (iOS 13.4): its keyCode is the HID usage -- SDL's scancode */
static void presses(id set, int down) {
	id arr = set ? SEND0(id, (id, SEL), set, "allObjects") : 0;
	unsigned long n = ns_count(arr), i;
	for (i = 0; i < n; i++) {
		id p = ns_index(arr, i), key = responds(p, "key") ? SEND0(id, (id, SEL), p, "key") : 0;
		long code = key ? SEND0(long, (id, SEL), key, "keyCode") : 0;
		if (code > 0 && code < 512) push(XRC_IE_KEY, (int)code, down);
	}
}
static void m_presses_began(id self, SEL s, id set, id ev) { (void)self; (void)s; (void)ev; presses(set, 1); }
static void m_presses_ended(id self, SEL s, id set, id ev) { (void)self; (void)s; (void)ev; presses(set, 0); }

/* ---- game controllers (GameController: GCController's extended gamepads), read on the main thread
 * (2026-12-17, hardened after an iPhone player's report -- a controller connected at the start, the app gone at once):
 * every message to a GameController object first asked (respondsToSelector:) -- a profile or element some controller
 * or iOS version lacks is read as nothing, never sent; the controllers' list read inside its own autorelease pool (the
 * timer's 120 reads a second); each slot's controller retained while it is in it (compared by identity: a freed one
 * may not come back at the same address as another); its name published by a sequence count (the game's thread reads
 * it: never half written); nothing read before the window is up; an Objective-C exception logged before the app
 * ends (NSSetUncaughtExceptionHandler: the player's log says what it was) */
static int ui_started; /* (ui_start: the window is up) */
typedef struct {
	volatile int attached;
	volatile unsigned name_seq; /* (odd: being written) */
	char name[64];
	volatile short axis[6];
	volatile unsigned char btn[15];
	id gc;
} Pad;
#define NPAD 8 /* (controllers at once, merged: xrc_android_player) */
static Pad pads[NPAD];
static id gget(id o, const char *what) { /* (an object property, only when o has it) */
	return responds(o, what) ? SEND0(id, (id, SEL), o, what) : 0;
}
static float gv(id el, const char *what) { /* (an element's float property: "value") */
	return responds(el, what) ? SEND0(float, (id, SEL), el, what) : 0.0f;
}
static int gb(id gp, const char *button) { /* (a button of the gamepad, pressed -- 0 when it has none: optional ones are nil) */
	id b = gget(gp, button);
	return responds(b, "isPressed") ? SEND0(BOOL, (id, SEL), b, "isPressed") != 0 : 0;
}
static short ax(float v) { v = v != v ? 0 : v < -1 ? -1 : v > 1 ? 1 : v; return (short)(v * 32767.0f); }
static void pad_drop(Pad *p, int k) {
	if (p->attached) {
		fprintf(stderr, "xrc: ios: controller %d gone\n", k);
		__atomic_store_n(&p->attached, 0, __ATOMIC_RELEASE);
		memset((void *)p->axis, 0, sizeof p->axis);
		memset((void *)p->btn, 0, sizeof p->btn);
	}
	if (p->gc) { SEND0(void, (id, SEL), p->gc, "release"); p->gc = 0; }
}
static void pad_name(Pad *p, id c) {
	const char *nm = 0;
	char tmp[64];
	id s = gget(c, "vendorName");
	if (s && responds(s, "UTF8String")) nm = utf8(s);
	snprintf(tmp, sizeof tmp, "%s", nm && *nm ? nm : "Game controller");
	__atomic_add_fetch(&p->name_seq, 1, __ATOMIC_ACQ_REL);
	memcpy(p->name, tmp, sizeof tmp);
	__atomic_add_fetch(&p->name_seq, 1, __ATOMIC_ACQ_REL);
}
static void pads_read(void) {
	static int said_none;
	id gcc = CLS("GCController"), list;
	unsigned long n, i;
	int k, used = 0;
	void *pool;
	if (!ui_started) return;
	if (!gcc || !responds(gcc, "controllers")) {
		if (!said_none++) fprintf(stderr, "xrc: ios: no GameController framework: no controllers\n");
		return;
	}
	pool = objc_autoreleasePoolPush();
	list = SEND0(id, (id, SEL), gcc, "controllers");
	n = ns_count(list);
	for (k = 0; k < NPAD; k++) {
		Pad *p = &pads[k];
		id c = (unsigned long)k < n ? ns_index(list, (unsigned long)k) : 0, gp = gget(c, "extendedGamepad");
		if (!gp) { pad_drop(p, k); continue; }
		if (p->gc != c) {
			if (p->gc) pad_drop(p, k);
			p->gc = SEND0(id, (id, SEL), c, "retain");
			pad_name(p, c);
			fprintf(stderr, "xrc: ios: controller %d: %s\n", k, p->name);
		}
		{
			id ls = gget(gp, "leftThumbstick"), rs = gget(gp, "rightThumbstick"), dp = gget(gp, "dpad");
			short a[6];
			unsigned char b[15];
			a[0] = ax(gv(gget(ls, "xAxis"), "value")); a[1] = ax(-gv(gget(ls, "yAxis"), "value")); /* (up is + there: down + here) */
			a[2] = ax(gv(gget(rs, "xAxis"), "value")); a[3] = ax(-gv(gget(rs, "yAxis"), "value"));
			a[4] = ax(gv(gget(gp, "leftTrigger"), "value")); a[5] = ax(gv(gget(gp, "rightTrigger"), "value"));
			memset(b, 0, sizeof b);
			b[0] = (unsigned char)gb(gp, "buttonA"); b[1] = (unsigned char)gb(gp, "buttonB"); b[2] = (unsigned char)gb(gp, "buttonX"); b[3] = (unsigned char)gb(gp, "buttonY");
			b[4] = (unsigned char)gb(gp, "buttonOptions"); b[5] = (unsigned char)gb(gp, "buttonHome"); b[6] = (unsigned char)gb(gp, "buttonMenu");
			b[7] = (unsigned char)gb(gp, "leftThumbstickButton"); b[8] = (unsigned char)gb(gp, "rightThumbstickButton");
			b[9] = (unsigned char)gb(gp, "leftShoulder"); b[10] = (unsigned char)gb(gp, "rightShoulder");
			b[11] = (unsigned char)gb(dp, "up"); b[12] = (unsigned char)gb(dp, "down"); b[13] = (unsigned char)gb(dp, "left"); b[14] = (unsigned char)gb(dp, "right");
			for (i = 0; i < 15; i++) used |= b[i];
			for (i = 0; i < 4; i++) used |= a[i] > 16000 || a[i] < -16000;
			used |= a[4] > 16000 || a[5] > 16000;
			memcpy((void *)p->axis, a, sizeof a);
			memcpy((void *)p->btn, b, sizeof b);
			__atomic_store_n(&p->attached, 1, __ATOMIC_RELEASE);
		}
	}
	objc_autoreleasePoolPop(pool);
	if (used) xrc_touch_show(0); /* (a controller in use: no touch controls -- the screen touched shows them again) */
}
/* the one controller the game sees (hle_dinput.c's XRC_PLATFORM_PAD calls, named as Android's): the touch controls
 * (while shown) and every controller, merged -- each axis the one pushed furthest, buttons held on any */
int xrc_android_player(short axis[6], unsigned char btn[15]) {
	int any = xrc_touch_pad(axis, btn), i, k;
	for (i = 0; i < NPAD; i++) {
		const Pad *p = &pads[i];
		if (!__atomic_load_n(&p->attached, __ATOMIC_ACQUIRE)) continue;
		any = 1;
		if (axis) {
			for (k = 0; k < 4; k += 2) { /* (a stick: X and Y from the one pushed furthest -- two never make a longer push; 2026-12-18) */
				long long x = p->axis[k], y = p->axis[k + 1], ox = axis[k], oy = axis[k + 1];
				if (x * x + y * y > ox * ox + oy * oy) { axis[k] = (short)x; axis[k + 1] = (short)y; }
			}
			for (k = 4; k < 6; k++) { int v = p->axis[k]; if (v > axis[k]) axis[k] = (short)v; } /* (a trigger: the furthest pulled) */
		}
		if (btn) for (k = 0; k < 15; k++) btn[k] |= p->btn[k];
	}
	return any;
}
const char *xrc_android_player_name(void) { /* (the game's thread: a copy of the name, never one half written) */
	static __thread char out[64];
	int i, tries;
	for (i = 0; i < NPAD; i++) {
		if (!__atomic_load_n(&pads[i].attached, __ATOMIC_ACQUIRE)) continue;
		for (tries = 0; tries < 100; tries++) {
			unsigned s = __atomic_load_n(&pads[i].name_seq, __ATOMIC_ACQUIRE);
			if (s & 1) continue;
			memcpy(out, pads[i].name, sizeof out);
			__atomic_thread_fence(__ATOMIC_ACQUIRE);
			if (__atomic_load_n(&pads[i].name_seq, __ATOMIC_ACQUIRE) == s) { out[sizeof out - 1] = 0; return out; }
		}
		return "Game controller";
	}
	return "Touch controls";
}
/* an Objective-C exception no one caught: into the player's log before the app ends */
static void on_objc_exception(id e) {
	const char *n = utf8(gget(e, "name")), *r = utf8(gget(e, "reason"));
	fprintf(stderr, "xrc: ios: an Objective-C exception ended the app: %s: %s\n", n ? n : "?", r ? r : "?");
	fflush(stderr);
}
void xrc_android_rumble(float strength, unsigned ms) { /* (not on iOS yet: GCController's haptics need Core Haptics) */
	static int said;
	(void)strength; (void)ms;
	if (!said) { said = 1; fprintf(stderr, "xrc: ios: controller vibration is not supported here\n"); }
}

/* ---- the game */
static int is_game_dir(const char *d) {
	char p[1400];
	struct stat st;
	snprintf(p, sizeof p, "%s/%s", d, XRC_IOS_EXE);
	return stat(p, &st) == 0 && S_ISREG(st.st_mode);
}
static int find_game(char *out, size_t n) {
	char p[1400];
	FILE *f;
	snprintf(p, sizeof p, "%s/game_dir.txt", docs);
	if ((f = fopen(p, "r"))) {
		char line[1024];
		if (fgets(line, sizeof line, f)) {
			char *e = line + strlen(line);
			while (e > line && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == '/')) *--e = 0;
			if (line[0] && is_game_dir(line)) { fclose(f); snprintf(out, n, "%s", line); return 1; }
		}
		fclose(f);
	}
	if (app_bundle[0]) { /* (the game in the app itself: read-only, the saves and settings in Documents as ever) */
		snprintf(p, sizeof p, "%s/game", app_bundle);
		if (is_game_dir(p)) { snprintf(out, n, "%s", p); return 1; }
	}
	snprintf(p, sizeof p, "%s/%s", docs, XRC_IOS_FOLDER);
	if (is_game_dir(p)) { snprintf(out, n, "%s", p); return 1; }
	if (is_game_dir(docs)) { snprintf(out, n, "%s", docs); return 1; }
	return 0;
}
static void *game(void *arg) {
	static char a0[] = XRC_IOS_APP;
	char *argv[] = {a0, 0};
	int r;
	(void)arg;
	pthread_setname_np("game");
	r = xrc_ios_game_main(1, argv);
	fprintf(stderr, "xrc: ios: the game ended (%d)\n", r);
	fflush(stderr);
	exit(r);
	return 0;
}
static void game_start(void) {
	char p[1400];
	pthread_attr_t at;
	pthread_t t;
	if (game_started) return;
	fprintf(stderr, "xrc: ios: the game: %s\n", gamedir);
	xrc_setenv("XRC_GAME_DIR", gamedir, 1);
	snprintf(p, sizeof p, "%s/%s", gamedir, XRC_IOS_EXE);
	xrc_setenv("XRC_EXE", p, 1);
	if (label_obj) { SEND0(void, (id, SEL), label_obj, "removeFromSuperview"); label_obj = 0; }
	game_started = 1;
	pthread_attr_init(&at);
	pthread_attr_setstacksize(&at, 64u << 20);
	if (pthread_create(&t, &at, game, 0) != 0) { fprintf(stderr, "xrc: ios: no game thread\n"); exit(1); }
	pthread_attr_destroy(&at);
}
/* the waiting screen's words: where the game's folder goes */
static void label_show(void) {
	char t[3000];
	CGRect b;
	if (label_obj || !view_obj) return;
	b = SEND0(CGRect, (id, SEL), view_obj, "bounds");
	snprintf(t, sizeof t,
	         "%s\n\nCopy your %s folder (the one with %s in it) into this app's folder:\n"
	         "Files app > On My %s > %s\n"
	         "(or with a computer: a Mac's Finder, or Apple Devices / iTunes on Windows -- File Sharing)\n\n"
	         "The game starts by itself once it is there.\n\nThis app's folder: %s",
	         XRC_IOS_TITLE, XRC_IOS_FOLDER, XRC_IOS_DATA, b.size.width > 1000 ? "iPad" : "iPhone", XRC_IOS_APP, docs);
	label_obj = SEND(id, (id, SEL, CGRect), SEND0(id, (id, SEL), CLS("UILabel"), "alloc"), "initWithFrame:", CGRectInset(b, 40, 20));
	SEND(void, (id, SEL, id), label_obj, "setText:", nsstr(t));
	SEND(void, (id, SEL, long), label_obj, "setNumberOfLines:", 0L);
	SEND(void, (id, SEL, long), label_obj, "setTextAlignment:", 1L /* NSTextAlignmentCenter */);
	SEND(void, (id, SEL, id), label_obj, "setTextColor:", SEND0(id, (id, SEL), CLS("UIColor"), "whiteColor"));
	SEND(void, (id, SEL, long), label_obj, "setAutoresizingMask:", 18L /* flexible width | height */);
	SEND(void, (id, SEL, id), view_obj, "addSubview:", label_obj);
}
/* every 2 s until the game's folder is there -- then (its exe the same size twice: not still being copied) the game */
static void m_poll(id self, SEL s, id timer) {
	static long long last_size = -1;
	(void)self; (void)s;
	if (game_started) { SEND0(void, (id, SEL), timer, "invalidate"); return; }
	if (find_game(gamedir, sizeof gamedir)) {
		char p[1400];
		struct stat st;
		snprintf(p, sizeof p, "%s/%s", gamedir, XRC_IOS_EXE);
		if (stat(p, &st) == 0 && (long long)st.st_size == last_size && st.st_size > 0) {
			SEND0(void, (id, SEL), timer, "invalidate");
			poll_timer = 0;
			game_start();
			return;
		}
		last_size = stat(p, &st) == 0 ? (long long)st.st_size : -1;
		return;
	}
	last_size = -1;
	label_show();
}
static void m_tick(id self, SEL s, id timer) { (void)self; (void)s; (void)timer; pads_read(); }

/* ---- the view controller and the view */
static BOOL m_yes(id self, SEL s) { (void)self; (void)s; return 1; }
static unsigned long m_edges(id self, SEL s) { (void)self; (void)s; return 15; /* UIRectEdgeAll: the edges' swipes need a second swipe */ }
static unsigned long m_orient(id self, SEL s) { (void)self; (void)s; return 24; /* UIInterfaceOrientationMaskLandscape */ }
static Class view_class;
static id m_layer_class(id self, SEL s) { (void)self; (void)s; return CLS("CAMetalLayer"); }
static void m_load_view(id self, SEL s) {
	id scr = SEND0(id, (id, SEL), CLS("UIScreen"), "mainScreen");
	CGRect b = SEND0(CGRect, (id, SEL), scr, "bounds");
	CGFloat sc = SEND0(CGFloat, (id, SEL), scr, "nativeScale");
	id v = SEND(id, (id, SEL, CGRect), SEND0(id, (id, SEL), (id)view_class, "alloc"), "initWithFrame:", b);
	(void)s;
	SEND(void, (id, SEL, BOOL), v, "setMultipleTouchEnabled:", (BOOL)1);
	SEND(void, (id, SEL, CGFloat), v, "setContentScaleFactor:", sc);
	SEND(void, (id, SEL, id), v, "setBackgroundColor:", SEND0(id, (id, SEL), CLS("UIColor"), "blackColor"));
	SEND(void, (id, SEL, id), self, "setView:", v);
	view_obj = v;
	layer_obj = SEND0(id, (id, SEL), v, "layer");
	SEND(void, (id, SEL, BOOL), (id)layer_obj, "setOpaque:", (BOOL)1);
	if (responds(scr, "maximumFramesPerSecond")) refresh_hz = (int)SEND0(long, (id, SEL), scr, "maximumFramesPerSecond");
	fprintf(stderr, "xrc: ios: the screen: %.0fx%.0f points, scale %.2f, up to %d Hz\n", b.size.width, b.size.height, sc, refresh_hz);
}
static void m_layout(id self, SEL s) { (void)self; (void)s; geom_update(); }
static void m_did_appear(id self, SEL s, BOOL anim) { (void)s; (void)anim; SEND0(BOOL, (id, SEL), self, "becomeFirstResponder"); geom_update(); }

/* ---- the app delegate, and the scene delegate (2026-12-15: an app built with the iOS 27 SDK must use the UIScene life
 * cycle -- a WhiteRecomp v0.0.40 .ipa, SDK 27.2, no scene manifest, did not start on the player's iPhone, while a fork's
 * build with a scene delegate did. The Info.plist (launcher/ios_sign.odin ios_info_plist) names XrcSceneDelegate; its
 * window is made with the scene (initWithWindowScene:) when the scene connects, and the scene's activity calls take the
 * place of the app's, which UIKit no longer sends. An older app's Info.plist without the manifest: the window at launch,
 * as before) */
static void ui_start(id win, id timer_target) {
	if (ui_started++) return;
	win_obj = win;
	vc_obj = SEND0(id, (id, SEL), SEND0(id, (id, SEL), CLS("XrcViewController"), "alloc"), "init");
	SEND(void, (id, SEL, id), win_obj, "setRootViewController:", vc_obj);
	SEND0(void, (id, SEL), win_obj, "makeKeyAndVisible");
	SEND(void, (id, SEL, BOOL), app_obj, "setIdleTimerDisabled:", (BOOL)1); /* (no screen lock while playing) */
	geom_update();
	__atomic_store_n(&in_bg, 0, __ATOMIC_RELEASE);
	active = 1;
	xrc_touch_init();
	SEND(id, (id, SEL, double, id, SEL, id, BOOL), CLS("NSTimer"), "scheduledTimerWithTimeInterval:target:selector:userInfo:repeats:",
	     1.0 / 120.0, timer_target, sel_registerName("xrcTick:"), (id)0, (BOOL)1);
	if (find_game(gamedir, sizeof gamedir)) game_start();
	else {
		fprintf(stderr, "xrc: ios: %s is not in %s (nor named in game_dir.txt there): waiting for it\n", XRC_IOS_FOLDER, docs);
		label_show();
		poll_timer = SEND(id, (id, SEL, double, id, SEL, id, BOOL), CLS("NSTimer"), "scheduledTimerWithTimeInterval:target:selector:userInfo:repeats:",
		                  2.0, timer_target, sel_registerName("xrcPoll:"), (id)0, (BOOL)1);
	}
}
static int uses_scenes(void) { /* (the app's Info.plist has UIApplicationSceneManifest) */
	id b = SEND0(id, (id, SEL), CLS("NSBundle"), "mainBundle");
	return b && SEND(id, (id, SEL, id), b, "objectForInfoDictionaryKey:", nsstr("UIApplicationSceneManifest")) != (id)0;
}
static BOOL m_launched(id self, SEL s, id app, id opts) {
	(void)s; (void)opts;
	app_obj = app;
	if (uses_scenes()) { fprintf(stderr, "xrc: ios: launched; the window comes with the scene\n"); return 1; }
	{
		id scr = SEND0(id, (id, SEL), CLS("UIScreen"), "mainScreen");
		CGRect b = SEND0(CGRect, (id, SEL), scr, "bounds");
		ui_start(SEND(id, (id, SEL, CGRect), SEND0(id, (id, SEL), CLS("UIWindow"), "alloc"), "initWithFrame:", b), self);
	}
	return 1;
}
static void m_scene_connect(id self, SEL s, id scene, id session, id opts) {
	(void)s; (void)session; (void)opts;
	if (!app_obj) app_obj = SEND0(id, (id, SEL), CLS("UIApplication"), "sharedApplication");
	fprintf(stderr, "xrc: ios: the scene connected\n");
	ui_start(SEND(id, (id, SEL, id), SEND0(id, (id, SEL), CLS("UIWindow"), "alloc"), "initWithWindowScene:", scene), self);
}
static void m_resign(id self, SEL s, id app) {
	(void)self; (void)s; (void)app;
	active = 0;
	ntm = 0;
	xrc_touch_cancel();
	push(XRC_IE_FOCUS, 0, 0);
}
static void m_active(id self, SEL s, id app) {
	(void)self; (void)s; (void)app;
	active = 1;
	host_audio_mute_all(0); /* (the sound's queues started again: an interruption -- a call, Siri -- stopped them) */
	push(XRC_IE_FOCUS, 1, 0);
}
static void m_background(id self, SEL s, id app) {
	(void)self; (void)s; (void)app;
	fprintf(stderr, "xrc: ios: the app went to the background\n");
	host_audio_mute_all(1);
	bg_set(1);
	fflush(stderr);
}
static void m_foreground(id self, SEL s, id app) {
	(void)self; (void)s; (void)app;
	bg_set(0);
	host_audio_mute_all(0);
}
static void m_terminate(id self, SEL s, id app) { (void)self; (void)s; (void)app; fprintf(stderr, "xrc: ios: the app is ending\n"); fflush(stderr); }
static id m_window(id self, SEL s) { (void)self; (void)s; return win_obj; }
static void m_set_window(id self, SEL s, id w) { (void)self; (void)s; (void)w; }

static void classes(void) {
	Class d = objc_allocateClassPair((Class)objc_getClass("UIResponder"), "XrcAppDelegate", 0);
	Class vc = objc_allocateClassPair((Class)objc_getClass("UIViewController"), "XrcViewController", 0);
	Class v = objc_allocateClassPair((Class)objc_getClass("UIView"), "XrcMetalView", 0);
	class_addProtocol(d, objc_getProtocol("UIApplicationDelegate"));
	class_addMethod(d, sel_registerName("application:didFinishLaunchingWithOptions:"), (IMP)m_launched, "B@:@@");
	class_addMethod(d, sel_registerName("applicationWillResignActive:"), (IMP)m_resign, "v@:@");
	class_addMethod(d, sel_registerName("applicationDidBecomeActive:"), (IMP)m_active, "v@:@");
	class_addMethod(d, sel_registerName("applicationDidEnterBackground:"), (IMP)m_background, "v@:@");
	class_addMethod(d, sel_registerName("applicationWillEnterForeground:"), (IMP)m_foreground, "v@:@");
	class_addMethod(d, sel_registerName("applicationWillTerminate:"), (IMP)m_terminate, "v@:@");
	class_addMethod(d, sel_registerName("window"), (IMP)m_window, "@@:");
	class_addMethod(d, sel_registerName("setWindow:"), (IMP)m_set_window, "v@:@");
	class_addMethod(d, sel_registerName("xrcPoll:"), (IMP)m_poll, "v@:@");
	class_addMethod(d, sel_registerName("xrcTick:"), (IMP)m_tick, "v@:@");
	objc_registerClassPair(d);
	{ /* the scene delegate (the Info.plist's UISceneDelegateClassName): the window at the scene's connection, the scene's
	   * activity as the app's was */
		Class sd = objc_allocateClassPair((Class)objc_getClass("UIResponder"), "XrcSceneDelegate", 0);
		Protocol *sp = objc_getProtocol("UIWindowSceneDelegate");
		if (sp) class_addProtocol(sd, sp);
		class_addMethod(sd, sel_registerName("scene:willConnectToSession:options:"), (IMP)m_scene_connect, "v@:@@@");
		class_addMethod(sd, sel_registerName("sceneWillResignActive:"), (IMP)m_resign, "v@:@");
		class_addMethod(sd, sel_registerName("sceneDidBecomeActive:"), (IMP)m_active, "v@:@");
		class_addMethod(sd, sel_registerName("sceneDidEnterBackground:"), (IMP)m_background, "v@:@");
		class_addMethod(sd, sel_registerName("sceneWillEnterForeground:"), (IMP)m_foreground, "v@:@");
		class_addMethod(sd, sel_registerName("window"), (IMP)m_window, "@@:");
		class_addMethod(sd, sel_registerName("setWindow:"), (IMP)m_set_window, "v@:@");
		class_addMethod(sd, sel_registerName("xrcPoll:"), (IMP)m_poll, "v@:@");
		class_addMethod(sd, sel_registerName("xrcTick:"), (IMP)m_tick, "v@:@");
		objc_registerClassPair(sd);
	}
	class_addMethod(vc, sel_registerName("loadView"), (IMP)m_load_view, "v@:");
	class_addMethod(vc, sel_registerName("viewDidLayoutSubviews"), (IMP)m_layout, "v@:");
	class_addMethod(vc, sel_registerName("viewSafeAreaInsetsDidChange"), (IMP)m_layout, "v@:");
	class_addMethod(vc, sel_registerName("viewDidAppear:"), (IMP)m_did_appear, "v@:B");
	class_addMethod(vc, sel_registerName("prefersStatusBarHidden"), (IMP)m_yes, "B@:");
	class_addMethod(vc, sel_registerName("prefersHomeIndicatorAutoHidden"), (IMP)m_yes, "B@:");
	class_addMethod(vc, sel_registerName("canBecomeFirstResponder"), (IMP)m_yes, "B@:");
	class_addMethod(vc, sel_registerName("preferredScreenEdgesDeferringSystemGestures"), (IMP)m_edges, "Q@:");
	class_addMethod(vc, sel_registerName("supportedInterfaceOrientations"), (IMP)m_orient, "Q@:");
	class_addMethod(vc, sel_registerName("pressesBegan:withEvent:"), (IMP)m_presses_began, "v@:@@");
	class_addMethod(vc, sel_registerName("pressesEnded:withEvent:"), (IMP)m_presses_ended, "v@:@@");
	class_addMethod(vc, sel_registerName("pressesCancelled:withEvent:"), (IMP)m_presses_ended, "v@:@@");
	objc_registerClassPair(vc);
	class_addMethod(object_getClass((id)v), sel_registerName("layerClass"), (IMP)m_layer_class, "#@:");
	class_addMethod(v, sel_registerName("touchesBegan:withEvent:"), (IMP)m_touches_began, "v@:@@");
	class_addMethod(v, sel_registerName("touchesMoved:withEvent:"), (IMP)m_touches_moved, "v@:@@");
	class_addMethod(v, sel_registerName("touchesEnded:withEvent:"), (IMP)m_touches_ended, "v@:@@");
	class_addMethod(v, sel_registerName("touchesCancelled:withEvent:"), (IMP)m_touches_cancelled, "v@:@@");
	class_addMethod(v, sel_registerName("safeAreaInsetsDidChange"), (IMP)m_layout, "v@:");
	objc_registerClassPair(v);
	view_class = v;
}

/* KEY=value lines into the environment, a value already there kept (load_cfg's rule: the player's .cfg in Documents,
 * applied first, wins over the app's own) */
static void cfg_file(const char *path, const char *what) {
	FILE *f = fopen(path, "rb");
	char line[4096];
	int n = 0;
	if (!f) return;
	while (fgets(line, sizeof line, f)) {
		char *eq, *e;
		for (e = line + strlen(line); e > line && (e[-1] == '\n' || e[-1] == '\r'); ) *--e = 0;
		if (line[0] == '#' || !(eq = strchr(line, '='))) continue;
		*eq = 0;
		xrc_setenv(line, eq + 1, 0);
		n++;
	}
	fclose(f);
	fprintf(stderr, "xrc: ios: %s: %d settings (%s)\n", what, n, path);
}
/* the log: stdout and stderr into Documents/<App>.log from the start (the last run's kept as <App>.prev.log); xrc_rt.c's
 * log_file_start finds it already there (XRC_APP_BASE) */
static void log_start(void) {
	char p[1200], prev[1300];
	int fd;
	snprintf(p, sizeof p, "%s/%s.log", docs, XRC_IOS_APP);
	snprintf(prev, sizeof prev, "%s/%s.prev.log", docs, XRC_IOS_APP);
	remove(prev);
	rename(p, prev);
	if ((fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644)) < 0) return;
	dup2(fd, 2);
	dup2(fd, 1);
	if (fd > 2) close(fd);
	setvbuf(stdout, 0, _IOLBF, 0);
	setvbuf(stderr, 0, _IONBF, 0);
}

int main(int argc, char **argv) {
	char p[1400], bundle[1024];
	const char *home;
	void *pool;
	int r;
	xrc_env_init();
	home = xrc_getenv("HOME");
	snprintf(docs, sizeof docs, "%s/Documents", home && *home ? home : ".");
	mkdir(docs, 0755);
	log_start();
	fprintf(stderr, "xrc: ios: %s, the app's folder %s\n", XRC_IOS_APP, docs);
	NSSetUncaughtExceptionHandler(on_objc_exception);
	{ /* the app bundle: the program's folder */
		char *sl;
		snprintf(bundle, sizeof bundle, "%s", argv && argv[0] ? argv[0] : ".");
		if ((sl = strrchr(bundle, '/'))) *sl = 0;
		snprintf(app_bundle, sizeof app_bundle, "%s", bundle);
	}
	snprintf(p, sizeof p, "%s/%s", docs, XRC_IOS_APP);
	xrc_setenv("XRC_APP_DIR", docs, 1);
	xrc_setenv("XRC_APP_BASE", p, 1); /* (xrc_rt.c: the .cfg the in-game menu writes, the log) */
	snprintf(p, sizeof p, "%s/%s.cfg", docs, XRC_IOS_APP);
	cfg_file(p, "the player's settings");
	snprintf(p, sizeof p, "%s/%s.cfg", bundle, XRC_IOS_APP);
	cfg_file(p, "the app's own settings (made at its Build)");
	snprintf(p, sizeof p, "%s/button_icons", bundle); /* (the PlayStation / Xbox button icons the player imported in the launcher: ios_build.odin) */
	if (access(p, R_OK) == 0) xrc_setenv("XRC_BUTTON_ICONS", p, 1);
	snprintf(p, sizeof p, "%s/cdrive", docs);
	mkdir(p, 0755);
	xrc_setenv("XRC_CDRIVE", p, 0);
	xrc_setenv("XRC_NO_STEAM", "1", 0);
	xrc_setenv("XRC_MOVIES", "bink", 0); /* (the game's own Bink2 movies, translated: no MP4 player here) */
	if (chdir(docs) != 0) fprintf(stderr, "xrc: ios: cannot enter %s\n", docs);
	classes();
	pool = objc_autoreleasePoolPush();
	r = UIApplicationMain(argc, argv, (id)0, nsstr("XrcAppDelegate"));
	objc_autoreleasePoolPop(pool);
	return r;
}
#endif
