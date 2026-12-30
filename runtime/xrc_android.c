/* xrc_android.c -- the Android app around the game (the APK's libmain.so: a NativeActivity, no Java code).
 *
 * android_main (native_app_glue's thread) finds the game's files, waits for the window, starts the game's own main() on
 * a thread of its own (a large stack, as the Windows build's) and then handles the activity's events for good: the
 * window coming and going (Home: the game goes on without one -- on_cmd), focus, and input -- keyboard, mouse and
 * touch -- which it queues for the game's thread
 * (vk_d3d9.c's pump_events: xrc_android_poll). Touch is the left mouse button at the finger; Back is Escape. Game
 * controllers (Android's gamepad buttons and joystick axes) are kept as SDL's numbering for hle_dinput.c, found at start
 * and every 2 s (InputDevice, through JNI: plugged in and out) and on their first event.
 *
 * The game's files (the FINAL FANTASY XIII folder copied from a PC: white_data/prog/win/bin/ffxiiiimg.exe in it), the
 * first of:
 *   - the path in game_dir.txt in the app's folder (/sdcard/Android/data/<package>/files)
 *   - that app folder's "FINAL FANTASY XIII" (adb push "FINAL FANTASY XIII" /sdcard/Android/data/<package>/files/: no
 *     permission needed)
 *   - /sdcard/FINAL FANTASY XIII, /sdcard/Download/FINAL FANTASY XIII, BlueStacks' shared Windows folders
 *     (/mnt/windows/Documents|BstSharedFolder/FINAL FANTASY XIII -- a link to the Steam folder there does: mklink /J --
 *     and /sdcard/Windows/...): these need the storage permission,
 *     which the app asks for when the game is not in its own folder (and, Android 11 and later, "all files access",
 *     whose settings page it opens)
 * Everything the game writes -- saves (cdrive/), the pipeline cache, ff13.log (all it prints) -- is in the app's folder
 * (the saves also copied to /storage/emulated/0/WhiteRecomp Saves, which the player can reach, and taken in from there,
 * the internal storage's top and Download: host_steam.c XRC_SAVE_SHARE);
 * ff13.cfg there sets the game's options as the launcher's .cfg does (KEY=value lines), over the APK's own
 * assets/WhiteRecomp.cfg (the options the launcher's Cross-Compile Build was made with: launcher/apk.odin). */
#ifdef __ANDROID__
#include <android/asset_manager.h>
#include "xrc_env.h" /* (the environment: xrc_getenv / xrc_setenv) */
#include "xrc_tool_env.h"
#include <android/log.h>
#include <android/native_activity.h>
#include <android/window.h>
#include <android_native_app_glue.h>
#include <errno.h>
#include <jni.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "xrc_android.h"
#include "xrc_apkfs.h" /* (the game's files inside the app's APKs) */
#include "xrc_menu.h" /* (the in-game options menu: the OPTIONS button, LB + RB) */
float xrc_mouse_sens(void); /* (xrc_rt.c: XRC_MOUSE_SENS -- the right-side camera stick) */
int xrc_frame_limit(void); /* (xrc_rt.c: 30 or 60 -- the perf hint's frame period) */
/* (xrc_rt.h's: the picture's size and where it is in the window -- the touch controls' positions) */
extern int xrc_view_w, xrc_view_h;
int xrc_view_map(int cw, int ch, int *x0, int *y0, int *w, int *h);

int main(int argc, char **argv); /* (xrc_rt.c: the game) */
/* (vk_d3d9.c: the window going -- the swap chain and surface taken off it, the frames not presented meanwhile: 1 once
 * nothing of Vulkan's holds it any more, 0 not within timeout_ms; a window again -- the next Present makes them anew
 * from xrc_android_window) */
int xrc_vk_window_lost(int timeout_ms);
void xrc_vk_window_new(void);
void host_audio_mute_all(int on); /* (host_audio.c; its header not included here: its xrc_quiet.h would change this file's fprintf) */

static struct android_app *app;
static void *volatile win;
static volatile int resumed, game_started;
static volatile int ws_waiting, ws_tapped; /* (the waiting screen: xrc_android_wait.h) */
static void ws_close(void);

/* ---------------------------------------------------------------------------------------- input, for the game's thread */
#define QN 1024u
static XrcAEvent q[QN];
static unsigned qh, qt;
static pthread_mutex_t qm = PTHREAD_MUTEX_INITIALIZER;
static void push(int type, int a, int b, int c, int d) {
	pthread_mutex_lock(&qm);
	if (qh - qt < QN) { XrcAEvent *e = &q[qh++ % QN]; e->type = type; e->a = a; e->b = b; e->c = c; e->d = d; }
	pthread_mutex_unlock(&qm);
}
int xrc_android_poll(XrcAEvent *e) {
	int r;
	pthread_mutex_lock(&qm);
	r = qt != qh;
	if (r) *e = q[qt++ % QN];
	pthread_mutex_unlock(&qm);
	return r;
}
void *xrc_android_window(void) { return win; }
int xrc_android_hidden(void) { return !win || !resumed; }
void xrc_android_exit(int code) {
	(void)code;
	if (app) ANativeActivity_finish(app->activity);
	usleep(200000); /* (the activity finishing first: a process that just dies may be started again) */
}

/* ---------------------------------------------------------------------------------------- game controllers */
static XrcAPad apads[XRC_APAD_N];
XrcAPad *xrc_android_pads(void) { return apads; }
static int is_pad_source(int src) {
	return (src & AINPUT_SOURCE_GAMEPAD) == AINPUT_SOURCE_GAMEPAD || (src & AINPUT_SOURCE_JOYSTICK) == AINPUT_SOURCE_JOYSTICK;
}
/* ---- which input devices are controllers (2026-12-09) ----
 * Android classes a device as a gamepad when its driver declares any button of the gamepad ranges -- some fingerprint
 * sensors' do (Xiaomi / POCO: "uinput-fpc", "uinput-goodix"): taken for a built-in controller (a handheld's), such a
 * device got a slot and the game's vibration buzzed the phone (rum_thread: a built-in controller's motors are the
 * device's). A controller now is a device that is not virtual, not named as a sensor, and has a joystick's X / Y axes
 * or the A and B buttons (InputDevice.hasKeys: a handheld's controls sent as a keyboard's have those). Decided once per
 * device id (pad_devices' scan, or the device's first event), logged. XRC_PAD_ANY=1: every gamepad / joystick device,
 * as before. */
#define PV_N 64
static struct { int id; signed char ok; } pv[PV_N];
static int pv_n;
static int pv_lower_has(const char *name, const char *w) {
	char b[96];
	size_t k;
	for (k = 0; name[k] && k < sizeof b - 1; k++) b[k] = (char)(name[k] >= 'A' && name[k] <= 'Z' ? name[k] + 32 : name[k]);
	b[k] = 0;
	return strstr(b, w) != 0;
}
static int pv_sensor_name(const char *name) {
	static const char *const bad[] = {"fpc", "goodix", "fingerprint", "finger_print", "uinput_nav", "uinput-nav", "gf_input",
	                                  "silead", "egistec", "sunwave", "chipone", "elan_fp", "uinput-elan", "betterlife", "fp_nav"};
	unsigned k;
	for (k = 0; k < sizeof bad / sizeof bad[0]; k++) if (pv_lower_has(name, bad[k])) return 1;
	return 0;
}
/* a Java exception pending: cleared (1) -- a JNI call made with one pending ends the app */
static int jx(JNIEnv *env) { if (!(*env)->ExceptionCheck(env)) return 0; (*env)->ExceptionClear(env); return 1; }
/* (env attached) the verdict on InputDevice d: 1 a controller */
static int pv_judge(JNIEnv *env, jobject d, int id, char *name, size_t nn) {
	jclass dc = (*env)->GetObjectClass(env, d);
	jmethodID src_m, virt_m, name_m, range_m, keys_m;
	int src = 0, virt = 0, xy = 0, ab = 0, ok;
	const char *why;
	name[0] = 0;
	if (!dc) return 0;
	src_m = (*env)->GetMethodID(env, dc, "getSources", "()I"); if (jx(env)) src_m = 0;
	virt_m = (*env)->GetMethodID(env, dc, "isVirtual", "()Z"); if (jx(env)) virt_m = 0;
	name_m = (*env)->GetMethodID(env, dc, "getName", "()Ljava/lang/String;"); if (jx(env)) name_m = 0;
	range_m = (*env)->GetMethodID(env, dc, "getMotionRange", "(II)Landroid/view/InputDevice$MotionRange;"); if (jx(env)) range_m = 0;
	keys_m = (*env)->GetMethodID(env, dc, "hasKeys", "([I)[Z"); if (jx(env)) keys_m = 0;
	if (src_m) { src = (*env)->CallIntMethod(env, d, src_m); if (jx(env)) src = 0; }
	if (virt_m) { virt = (*env)->CallBooleanMethod(env, d, virt_m); if (jx(env)) virt = 0; }
	if (name_m) {
		jstring js = (jstring)(*env)->CallObjectMethod(env, d, name_m);
		if (jx(env)) js = 0;
		if (js) {
			const char *c = (*env)->GetStringUTFChars(env, js, 0);
			if (c) { snprintf(name, nn, "%s", c); (*env)->ReleaseStringUTFChars(env, js, c); }
			(*env)->DeleteLocalRef(env, js);
		}
	}
	if (range_m && (src & AINPUT_SOURCE_JOYSTICK) == AINPUT_SOURCE_JOYSTICK) {
		jobject rx = (*env)->CallObjectMethod(env, d, range_m, (jint)AMOTION_EVENT_AXIS_X, (jint)AINPUT_SOURCE_JOYSTICK), ry;
		if (jx(env)) rx = 0;
		ry = (*env)->CallObjectMethod(env, d, range_m, (jint)AMOTION_EVENT_AXIS_Y, (jint)AINPUT_SOURCE_JOYSTICK);
		if (jx(env)) ry = 0;
		xy = rx && ry;
		if (rx) (*env)->DeleteLocalRef(env, rx);
		if (ry) (*env)->DeleteLocalRef(env, ry);
	}
	if (keys_m) {
		jint want[2] = {AKEYCODE_BUTTON_A, AKEYCODE_BUTTON_B};
		jintArray ka = (*env)->NewIntArray(env, 2);
		if (ka) {
			jbooleanArray r;
			(*env)->SetIntArrayRegion(env, ka, 0, 2, want);
			r = (jbooleanArray)(*env)->CallObjectMethod(env, d, keys_m, ka);
			if (jx(env)) r = 0;
			if (r) {
				jboolean h[2] = {0, 0};
				(*env)->GetBooleanArrayRegion(env, r, 0, 2, h);
				ab = h[0] && h[1];
				(*env)->DeleteLocalRef(env, r);
			}
			(*env)->DeleteLocalRef(env, ka);
		}
	}
	if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
	(*env)->DeleteLocalRef(env, dc);
	if (xrc_getenv("XRC_PAD_ANY") && atoi(xrc_getenv("XRC_PAD_ANY"))) { ok = is_pad_source(src); why = "XRC_PAD_ANY"; }
	else if (virt) { ok = 0; why = "a virtual device"; }
	else if (pv_sensor_name(name)) { ok = 0; why = "a sensor's name (fingerprint)"; }
	else if (xy) { ok = 1; why = "a joystick's X / Y axes"; }
	else if (ab) { ok = 1; why = "the A and B buttons"; }
	else { ok = 0; why = "no stick axes, no A / B buttons"; }
	fprintf(stderr, "xrc: android: input device %d \"%s\" (sources %x): %s (%s)\n", id, name, (unsigned)src, ok ? "a controller" : "not a controller", why);
	return ok;
}
/* the verdict on device id (judged once; env: an attached JNIEnv, or 0 -- attached here); name: its name when judged now */
static int pad_ok(JNIEnv *env, jobject d, int id) {
	int k, ok, attach = 0;
	char name[96];
	jclass dc;
	jmethodID get_m;
	for (k = 0; k < pv_n; k++) if (pv[k].id == id) return pv[k].ok;
	if (!env) {
		JavaVM *vm = app->activity->vm;
		if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) != JNI_OK) { /* (attached here only if not already: detached after) */
			env = 0;
			if ((*vm)->AttachCurrentThread(vm, &env, 0) != 0) return 1; /* (no Java: as before) */
			attach = 1;
		}
	}
	if (d) ok = pv_judge(env, d, id, name, sizeof name);
	else if ((dc = (*env)->FindClass(env, "android/view/InputDevice")) &&
	         (get_m = (*env)->GetStaticMethodID(env, dc, "getDevice", "(I)Landroid/view/InputDevice;")) &&
	         (d = (*env)->CallStaticObjectMethod(env, dc, get_m, (jint)id)) && !jx(env)) {
		ok = pv_judge(env, d, id, name, sizeof name);
		(*env)->DeleteLocalRef(env, d);
	} else ok = -1; /* (no such device now: as before, not remembered -- the scan decides later) */
	if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
	if (attach) (*app->activity->vm)->DetachCurrentThread(app->activity->vm);
	if (ok < 0) return 1;
	if (pv_n < PV_N) { pv[pv_n].id = id; pv[pv_n].ok = (signed char)ok; pv_n++; }
	else { memmove(pv, pv + 1, sizeof pv[0] * (PV_N - 1)); pv[PV_N - 1].id = id; pv[PV_N - 1].ok = (signed char)ok; }
	return ok;
}
/* the slot of device id (a new one taken for a device not seen yet; 0 when all are taken) */
static XrcAPad *pad_of(int id, const char *name) {
	int k;
	for (k = 0; k < XRC_APAD_N; k++) if (apads[k].attached && apads[k].id == id) return &apads[k];
	for (k = 0; k < XRC_APAD_N; k++)
		if (!apads[k].attached) {
			XrcAPad *p = &apads[k];
			memset((void *)p->axis, 0, sizeof p->axis);
			memset((void *)p->btn, 0, sizeof p->btn);
			memset((void *)p->hat_btn, 0, sizeof p->hat_btn);
			memset((void *)p->key_btn, 0, sizeof p->key_btn);
			snprintf(p->name, sizeof p->name, "%s", name && *name ? name : "Android game controller");
			p->id = id;
			p->rs_x = AMOTION_EVENT_AXIS_Z; p->rs_y = AMOTION_EVENT_AXIS_RZ; /* (Android's standard mapping, until the device's ranges are read) */
			p->lt = AMOTION_EVENT_AXIS_LTRIGGER; p->rt = AMOTION_EVENT_AXIS_RTRIGGER; p->lt2 = AMOTION_EVENT_AXIS_BRAKE; p->rt2 = AMOTION_EVENT_AXIS_GAS; p->trig_lo = 0; p->axes_logged = 0;
			__atomic_store_n(&p->attached, 1, __ATOMIC_RELEASE);
			fprintf(stderr, "xrc: android: game controller %d: %s (device %d)\n", k + 1, p->name, id);
			return p;
		}
	return 0;
}
/* an Android gamepad key code as an SDL controller button; -1: none (L2 / R2: the triggers, -2 / -3) */
static int pad_button(int k) {
	switch (k) {
	case AKEYCODE_BUTTON_A: return 0;
	case AKEYCODE_BUTTON_B: return 1;
	case AKEYCODE_BUTTON_X: return 2;
	case AKEYCODE_BUTTON_Y: return 3;
	case AKEYCODE_BUTTON_SELECT: case AKEYCODE_BACK: return 4;
	case AKEYCODE_BUTTON_MODE: return 5;
	case AKEYCODE_BUTTON_START: case AKEYCODE_MENU: return 6;
	case AKEYCODE_BUTTON_THUMBL: return 7;
	case AKEYCODE_BUTTON_THUMBR: return 8;
	case AKEYCODE_BUTTON_L1: return 9;
	case AKEYCODE_BUTTON_R1: return 10;
	case AKEYCODE_DPAD_UP: return 11;
	case AKEYCODE_DPAD_DOWN: return 12;
	case AKEYCODE_DPAD_LEFT: return 13;
	case AKEYCODE_DPAD_RIGHT: return 14;
	case AKEYCODE_BUTTON_L2: return -2;
	case AKEYCODE_BUTTON_R2: return -3;
	}
	return -1;
}
static int pad_known(int id) {
	int k;
	for (k = 0; k < XRC_APAD_N; k++) if (apads[k].attached && apads[k].id == id) return 1;
	return 0;
}
static int pad_only_key(int k) { return (k >= AKEYCODE_BUTTON_A && k <= AKEYCODE_BUTTON_MODE) || (k >= AKEYCODE_BUTTON_1 && k <= AKEYCODE_BUTTON_16); }
static short ax16(float v) { if (v > 1) v = 1; if (v < -1) v = -1; return (short)(v * 32767.0f); }
static float axis_of(const AInputEvent *ev, int a) { return AMotionEvent_getAxisValue(ev, a, 0); }
static float trig_of(const XrcAPad *p, const AInputEvent *ev, int a, int a2) {
	float v = axis_of(ev, a);
	if (v == 0.0f && a2 >= 0) v = axis_of(ev, a2); /* (some controllers' triggers: BRAKE / GAS) */
	if (p->trig_lo) v = (v + 1.0f) * 0.5f; /* (a -1..1 trigger: -1 released) */
	return v > 0 ? v : 0;
}
static void pad_motion(XrcAPad *p, const AInputEvent *ev) {
	float hx = axis_of(ev, AMOTION_EVENT_AXIS_HAT_X), hy = axis_of(ev, AMOTION_EVENT_AXIS_HAT_Y);
	int k;
	p->axis[0] = ax16(axis_of(ev, AMOTION_EVENT_AXIS_X));
	p->axis[1] = ax16(axis_of(ev, AMOTION_EVENT_AXIS_Y));
	p->axis[2] = ax16(axis_of(ev, p->rs_x));
	p->axis[3] = ax16(axis_of(ev, p->rs_y));
	p->axis[4] = ax16(trig_of(p, ev, p->lt, p->lt2));
	p->axis[5] = ax16(trig_of(p, ev, p->rt, p->rt2));
	p->hat_btn[0] = hy < -0.5f; p->hat_btn[1] = hy > 0.5f; p->hat_btn[2] = hx < -0.5f; p->hat_btn[3] = hx > 0.5f;
	for (k = 0; k < 4; k++) p->btn[11 + k] = p->hat_btn[k] || p->key_btn[k];
}
static void pad_key(XrcAPad *p, int b, int down) {
	if (b >= 11 && b <= 14) { p->key_btn[b - 11] = (unsigned char)down; p->btn[b] = p->key_btn[b - 11] || p->hat_btn[b - 11]; }
	else if (b >= 0) p->btn[b] = (unsigned char)down;
	else if (b == -2) p->axis[4] = down ? 32767 : 0; /* (digital triggers) */
	else if (b == -3) p->axis[5] = down ? 32767 : 0;
}

/* ---------------------------------------------------------------------------------------- touch controls */
/* (the controls themselves -- layout, fingers, sticks, the controller they make -- are xrc_touch.c's, shared with iOS
 * since 2026-12-10; here: Android's touch events into it, the window's size and safe area, the controllers' menu keys) */
static XrcAPad tpad = {.id = -1000, .name = "Touch controls"}; /* (only its name: the touch controls' state is xrc_touch.c's) */
XrcAPad *xrc_android_pad(int i) { return i == 0 ? &tpad : i <= XRC_APAD_N ? &apads[i - 1] : 0; }
/* the safe area (2026-12-10): the display cutout's insets (DisplayCutout, API 28) and the rounded corners' radii
 * (WindowInsets.getRoundedCorner, API 31) of the window, through JNI from the decor view's root insets (null until the
 * view is attached: asked again at the next window change or touch). The window covers the cutout
 * (windowLayoutInDisplayCutoutMode shortEdges: res/android/values/styles.xml), so the controls keep out of it */
static int ins_got;
static double ins_last;
static void touch_insets_update(void) {
	JavaVM *vm;
	JNIEnv *env;
	jobject act, w, dv, wi, dc;
	jclass ac, wc, vc, ic, cc;
	jmethodID m;
	int in[4] = {0, 0, 0, 0}, rc[4] = {0, 0, 0, 0}, k;
	struct timespec ts;
	if (!app || !xrc_touch_on()) return;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	ins_last = ts.tv_sec + ts.tv_nsec * 1e-9;
	vm = app->activity->vm; act = app->activity->clazz;
	if ((*vm)->AttachCurrentThread(vm, &env, 0) != 0) return;
	ac = (*env)->GetObjectClass(env, act);
	m = ac ? (*env)->GetMethodID(env, ac, "getWindow", "()Landroid/view/Window;") : 0;
	w = m ? (*env)->CallObjectMethod(env, act, m) : 0;
	wc = w ? (*env)->GetObjectClass(env, w) : 0;
	m = wc ? (*env)->GetMethodID(env, wc, "getDecorView", "()Landroid/view/View;") : 0;
	dv = m ? (*env)->CallObjectMethod(env, w, m) : 0;
	vc = dv ? (*env)->GetObjectClass(env, dv) : 0;
	m = vc ? (*env)->GetMethodID(env, vc, "getRootWindowInsets", "()Landroid/view/WindowInsets;") : 0;
	wi = m ? (*env)->CallObjectMethod(env, dv, m) : 0;
	if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); wi = 0; }
	if (wi) {
		ic = (*env)->GetObjectClass(env, wi);
		m = ic ? (*env)->GetMethodID(env, ic, "getDisplayCutout", "()Landroid/view/DisplayCutout;") : 0;
		dc = m ? (*env)->CallObjectMethod(env, wi, m) : 0;
		if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); dc = 0; }
		if (dc && (cc = (*env)->GetObjectClass(env, dc))) {
			static const char *const nm[4] = {"getSafeInsetLeft", "getSafeInsetTop", "getSafeInsetRight", "getSafeInsetBottom"};
			for (k = 0; k < 4; k++) {
				m = (*env)->GetMethodID(env, cc, nm[k], "()I");
				if (m) in[k] = (*env)->CallIntMethod(env, dc, m);
				if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); in[k] = 0; }
			}
		}
		if (android_get_device_api_level() >= 31 && ic && (m = (*env)->GetMethodID(env, ic, "getRoundedCorner", "(I)Landroid/view/RoundedCorner;"))) {
			for (k = 0; k < 4; k++) { /* (POSITION_TOP_LEFT 0, TOP_RIGHT 1, BOTTOM_RIGHT 2, BOTTOM_LEFT 3) */
				jobject r = (*env)->CallObjectMethod(env, wi, m, (jint)k);
				jclass rcc = r ? (*env)->GetObjectClass(env, r) : 0;
				jmethodID gr = rcc ? (*env)->GetMethodID(env, rcc, "getRadius", "()I") : 0;
				if (gr) rc[k] = (*env)->CallIntMethod(env, r, gr);
				if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); rc[k] = 0; }
			}
		}
		if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
		{
			static int was[8] = {-1};
			if (memcmp(was, in, sizeof in) || memcmp(was + 4, rc, sizeof rc)) {
				fprintf(stderr, "xrc: android: the screen's safe area: cutout insets %d %d %d %d (left top right bottom), rounded corners %d %d %d %d px\n",
				        in[0], in[1], in[2], in[3], rc[0], rc[1], rc[2], rc[3]);
				memcpy(was, in, sizeof in); memcpy(was + 4, rc, sizeof rc);
			}
		}
		xrc_touch_insets(in[0], in[1], in[2], in[3]);
		xrc_touch_corners(rc[0], rc[1], rc[2], rc[3]);
		ins_got = 1;
	}
	if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
	(*vm)->DetachCurrentThread(vm);
}
/* the menu from a game controller (2026-11-30): LB + RB held together open it -- also while the touch controls are
 * hidden, a controller being used --; while it is open (from anywhere) the d-pad or the left stick move its cursor (up /
 * down) and change the row (left / right), A changes it too, B, Back, Start or LB + RB again close it, and the game gets
 * nothing from the controllers (their buttons let go, sticks centred). (The touch controls' LB + RB and OPTIONS:
 * xrc_touch.c) */
static int pad_nav_y, pad_nav_x; /* (the stick / hat's last direction: -1, 1, 0 centred -- a step per push) */
static void pad_release_all(void) {
	int k;
	for (k = 0; k < XRC_APAD_N; k++) {
		memset((void *)apads[k].axis, 0, sizeof apads[k].axis);
		memset((void *)apads[k].btn, 0, sizeof apads[k].btn);
		memset((void *)apads[k].hat_btn, 0, sizeof apads[k].hat_btn);
		memset((void *)apads[k].key_btn, 0, sizeof apads[k].key_btn);
	}
}
/* (each controller slot's two menu buttons held -- the pair below) */
static unsigned char pad_m1[XRC_APAD_N + 1], pad_m2[XRC_APAD_N + 1];
static void pad_menu_open(int on) {
	if (on) {
		pad_release_all();
		pad_nav_y = pad_nav_x = 0;
	}
	xrc_menu_show(on);
	if (on) xrc_menu_nav(-1); /* (a controller's: its hints) */
	memset(pad_m1, 0, sizeof pad_m1); memset(pad_m2, 0, sizeof pad_m2);
	xrc_touch_cancel(); /* (the drawing told: the controls hidden / shown with the menu) */
}
/* the pair that opens the menu -- XRC_MENU_COMBO (Input Map > Options Menu): "startselect" (default) Back + Start,
 * "lbrb" LB + RB, "lbrbhold" LB + RB held 600 ms first (XIII-2: pressed together they are the game's; a quick press of
 * both still reaches it -- xrc_android_menu_tick, from the game's controller reads) */
static int menu_mode = -1, menu_b1 = 4, menu_b2 = 6;
static long long menu_hold_since; /* (ms; 0: not held) */
static void menu_mode_init(void) {
	const char *e;
	if (menu_mode >= 0) return;
	e = xrc_getenv("XRC_MENU_COMBO");
	menu_mode = e && !strcmp(e, "lbrb") ? 1 : e && !strcmp(e, "lbrbhold") ? 2 : 0;
	if (menu_mode) { menu_b1 = 9; menu_b2 = 10; }
	fprintf(stderr, "xrc: android: options menu on the controller: %s\n", menu_mode == 0 ? "Start + Select" : menu_mode == 1 ? "LB + RB" : "LB + RB held");
}
static long long menu_now_ms(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000 + 1; }
/* the held pair (lbrbhold): the menu once both were held 600 ms */
void xrc_android_menu_tick(void) {
	int s;
	if (menu_mode != 2 || xrc_menu_is_open()) { menu_hold_since = 0; return; }
	for (s = 0; s <= XRC_APAD_N; s++) if (pad_m1[s] && pad_m2[s]) break;
	if (s > XRC_APAD_N) { menu_hold_since = 0; return; }
	if (!menu_hold_since) menu_hold_since = menu_now_ms();
	else if (menu_now_ms() - menu_hold_since >= 600) { menu_hold_since = 0; pad_menu_open(1); }
}
/* a controller's button (pad_button's numbering: 0 A, 1 B, 4 Back, 6 Start, 9 / 10 LB / RB, 11-14 the d-pad up, down, left,
 * right) going down (1) / up (0), slot s -- 1: the menu's (the game gets none) */
static int pad_menu_key(int s, int b, int down) {
	if (s < 0 || s > XRC_APAD_N) return 0;
	menu_mode_init();
	if (b == menu_b1) pad_m1[s] = (unsigned char)down;
	if (b == menu_b2) pad_m2[s] = (unsigned char)down;
	if (!xrc_menu_is_open()) {
		if (menu_mode != 2 && down && (b == menu_b1 || b == menu_b2) && pad_m1[s] && pad_m2[s]) { pad_menu_open(1); return 1; }
		return 0; /* (lbrbhold: the game gets both while they are held -- xrc_android_menu_tick opens it) */
	}
	if (!down) return 1;
	if ((b == menu_b1 || b == menu_b2) && pad_m1[s] && pad_m2[s]) pad_menu_open(0);
	else if (b == 11) xrc_menu_nav(XRC_MN_UP);
	else if (b == 12) xrc_menu_nav(XRC_MN_DOWN);
	else if (b == 13) xrc_menu_nav(XRC_MN_LEFT);
	else if (b == 14) xrc_menu_nav(XRC_MN_RIGHT);
	else if (b == 0) xrc_menu_nav(XRC_MN_OK);
	else if (b == 1 || ((b == 4 || b == 6) && b != menu_b1 && b != menu_b2)) pad_menu_open(0);
	return 1;
}
/* a controller's stick / hat while the menu is open: a step per push */
static void pad_menu_motion(const AInputEvent *ev) {
	float y = AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_Y, 0), hy = AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_HAT_Y, 0);
	float x = AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_X, 0), hx = AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_HAT_X, 0);
	int d = (y < -0.6f || hy < -0.5f) ? -1 : (y > 0.6f || hy > 0.5f) ? 1 : 0, e = (x < -0.6f || hx < -0.5f) ? -1 : (x > 0.6f || hx > 0.5f) ? 1 : 0;
	if (d && e) { /* (up or down with a little left or right: that alone -- hle_dinput.c pad_menu_nav's rule) */
		if (__builtin_fabsf(hy) > 0.5f || (__builtin_fabsf(hx) <= 0.5f && __builtin_fabsf(y) >= __builtin_fabsf(x))) e = 0; else d = 0;
	}
	if (d) { if (d != pad_nav_y) xrc_menu_nav(d < 0 ? XRC_MN_UP : XRC_MN_DOWN); pad_nav_y = d; }
	else if (__builtin_fabsf(y) < 0.3f && __builtin_fabsf(hy) < 0.3f) pad_nav_y = 0; /* (back near the centre: the next push moves again) */
	if (e) { if (e != pad_nav_x) xrc_menu_nav(e < 0 ? XRC_MN_LEFT : XRC_MN_RIGHT); pad_nav_x = e; }
	else if (__builtin_fabsf(x) < 0.3f && __builtin_fabsf(hx) < 0.3f) pad_nav_x = 0;
}
/* a touchscreen's motion event -- 1: handled (0: the touch controls are off, XRC_TOUCH=0 -- the touch is the mouse) */
static int touch_event(AInputEvent *ev) {
	int act = AMotionEvent_getAction(ev), m = act & AMOTION_EVENT_ACTION_MASK;
	int ai = (act & AMOTION_EVENT_ACTION_POINTER_INDEX_MASK) >> AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;
	int n = (int)AMotionEvent_getPointerCount(ev), i;
	if (!xrc_touch_on()) return 0;
	if (win) xrc_touch_window(ANativeWindow_getWidth(win), ANativeWindow_getHeight(win));
	if (m == AMOTION_EVENT_ACTION_DOWN && !ins_got) { /* (the safe area not known yet: asked again, at most once a second) */
		struct timespec ts;
		clock_gettime(CLOCK_MONOTONIC, &ts);
		if (ts.tv_sec + ts.tv_nsec * 1e-9 - ins_last >= 1.0) touch_insets_update();
	}
	if (m == AMOTION_EVENT_ACTION_DOWN || m == AMOTION_EVENT_ACTION_POINTER_DOWN)
		xrc_touch_down(AMotionEvent_getPointerId(ev, (size_t)ai), AMotionEvent_getX(ev, (size_t)ai), AMotionEvent_getY(ev, (size_t)ai), m == AMOTION_EVENT_ACTION_DOWN);
	else if (m == AMOTION_EVENT_ACTION_MOVE)
		for (i = 0; i < n; i++) xrc_touch_move(AMotionEvent_getPointerId(ev, (size_t)i), AMotionEvent_getX(ev, (size_t)i), AMotionEvent_getY(ev, (size_t)i));
	else if (m == AMOTION_EVENT_ACTION_POINTER_UP)
		xrc_touch_up(AMotionEvent_getPointerId(ev, (size_t)ai), AMotionEvent_getX(ev, (size_t)ai), AMotionEvent_getY(ev, (size_t)ai));
	else if (m == AMOTION_EVENT_ACTION_UP) { /* (the last finger up: it, then anything left let go) */
		xrc_touch_up(AMotionEvent_getPointerId(ev, (size_t)ai), AMotionEvent_getX(ev, (size_t)ai), AMotionEvent_getY(ev, (size_t)ai));
		xrc_touch_cancel();
	} else if (m == AMOTION_EVENT_ACTION_CANCEL) xrc_touch_cancel();
	return 1;
}

/* player 1 (xrc_android.h): the touch controls' pad (attached while shown) and every attached controller, merged */
static const XrcAPad *player_src(int i) { return &apads[i - 1]; } /* (1..XRC_APAD_N: the controllers) */
int xrc_android_player(short axis[6], unsigned char btn[15]) {
	int i, k, any = xrc_touch_pad(axis, btn); /* (the touch controls, while shown: zeros else) */
	for (i = 1; i <= XRC_APAD_N; i++) {
		const XrcAPad *p = player_src(i);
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
#ifndef XRC_NO_TOOLS
/* (tools: every source's axes into b, for the draw trace) */
void xrc_android_pad_dump(char *b, int n) {
	int i, o = 0;
	short ta[6];
	b[0] = 0;
	if (xrc_touch_pad(ta, 0)) o += snprintf(b, (size_t)n, " [touch: %d %d %d %d %d %d]", ta[0], ta[1], ta[2], ta[3], ta[4], ta[5]);
	for (i = 1; i <= XRC_APAD_N && o < n - 64; i++) {
		const XrcAPad *p = player_src(i);
		if (!__atomic_load_n(&p->attached, __ATOMIC_ACQUIRE)) continue;
		o += snprintf(b + o, (size_t)(n - o), " [pad: %d %d %d %d %d %d]", p->axis[0], p->axis[1], p->axis[2], p->axis[3], p->axis[4], p->axis[5]);
	}
}
#endif
const char *xrc_android_player_name(void) {
	int i;
	for (i = 1; i <= XRC_APAD_N; i++) if (__atomic_load_n(&apads[i - 1].attached, __ATOMIC_ACQUIRE)) return apads[i - 1].name;
	return tpad.name;
}

/* the device's axes (InputDevice.getMotionRange): the right stick Z / RZ (Android's standard mapping: Xbox, most
 * handhelds' built-in controls) or RX / RY when it has those and no Z / RZ -- or both, Z / RZ then being its triggers
 * when it has no trigger axes (some PlayStation and generic USB pads); the triggers LTRIGGER / RTRIGGER, else BRAKE /
 * GAS; a trigger range starting at -1: trig_lo */
static void pad_axes(JNIEnv *env, jobject d, jmethodID range_m, jmethodID min_m, XrcAPad *p) {
	enum { Z = AMOTION_EVENT_AXIS_Z, RZ = AMOTION_EVENT_AXIS_RZ, RX = AMOTION_EVENT_AXIS_RX, RY = AMOTION_EVENT_AXIS_RY };
	float lo[64];
	int has[64] = {0}, a, lt, rt;
	static const int want[] = {Z, RZ, RX, RY, AMOTION_EVENT_AXIS_LTRIGGER, AMOTION_EVENT_AXIS_RTRIGGER, AMOTION_EVENT_AXIS_BRAKE, AMOTION_EVENT_AXIS_GAS};
	unsigned k;
	for (k = 0; k < sizeof want / sizeof want[0]; k++) {
		jobject r = (*env)->CallObjectMethod(env, d, range_m, (jint)want[k]);
		a = want[k];
		if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); r = 0; }
		if (!r) continue;
		has[a] = 1;
		lo[a] = (*env)->CallFloatMethod(env, r, min_m);
		if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); lo[a] = 0; }
		(*env)->DeleteLocalRef(env, r);
	}
	lt = has[AMOTION_EVENT_AXIS_LTRIGGER] ? AMOTION_EVENT_AXIS_LTRIGGER : has[AMOTION_EVENT_AXIS_BRAKE] ? AMOTION_EVENT_AXIS_BRAKE : -1;
	rt = has[AMOTION_EVENT_AXIS_RTRIGGER] ? AMOTION_EVENT_AXIS_RTRIGGER : has[AMOTION_EVENT_AXIS_GAS] ? AMOTION_EVENT_AXIS_GAS : -1;
	if (has[RX] && has[RY] && (!has[Z] || !has[RZ] || (lt < 0 && rt < 0))) {
		p->rs_x = RX; p->rs_y = RY;
		if (lt < 0 && rt < 0 && has[Z] && has[RZ]) { lt = Z; rt = RZ; }
	} else { p->rs_x = Z; p->rs_y = RZ; }
	p->lt = lt >= 0 ? lt : AMOTION_EVENT_AXIS_LTRIGGER; p->rt = rt >= 0 ? rt : AMOTION_EVENT_AXIS_RTRIGGER;
	p->lt2 = p->lt == AMOTION_EVENT_AXIS_LTRIGGER && has[AMOTION_EVENT_AXIS_BRAKE] ? AMOTION_EVENT_AXIS_BRAKE : -1;
	p->rt2 = p->rt == AMOTION_EVENT_AXIS_RTRIGGER && has[AMOTION_EVENT_AXIS_GAS] ? AMOTION_EVENT_AXIS_GAS : -1;
	if (lt < 0 && rt < 0) { p->lt2 = AMOTION_EVENT_AXIS_BRAKE; p->rt2 = AMOTION_EVENT_AXIS_GAS; } /* (none reported: both looked at) */
	{ /* XRC_PAD_AXES (ff13.cfg): rx -- the right stick RX / RY, the triggers Z / RZ; z -- the stick Z / RZ (for a controller guessed wrong) */
		const char *e = xrc_getenv("XRC_PAD_AXES");
		if (e && !strcmp(e, "rx")) { p->rs_x = RX; p->rs_y = RY; p->lt = Z; p->rt = RZ; p->lt2 = p->rt2 = -1; lt = has[Z] ? Z : -1; }
		else if (e && !strcmp(e, "z")) { p->rs_x = Z; p->rs_y = RZ; }
	}
	p->trig_lo = lt >= 0 && lo[lt] < -0.5f;
	if (!p->axes_logged) {
		p->axes_logged = 1;
		fprintf(stderr, "xrc: android: controller %s: right stick axes %d / %d, triggers %d / %d%s\n", p->name, p->rs_x, p->rs_y, p->lt, p->rt, p->trig_lo ? " (-1..1)" : "");
	}
}
/* the controllers Android has (InputDevice, through JNI): new ones into slots, the ones gone out */
static void pad_devices(void) {
	JavaVM *vm = app->activity->vm;
	JNIEnv *env;
	jclass dc;
	jmethodID ids_m, get_m, src_m, name_m, range_m, min_m = 0;
	jclass rc;
	jintArray arr;
	jint *ids = 0, n = 0, k;
	int seen[XRC_APAD_N] = {0}, s;
	if ((*vm)->AttachCurrentThread(vm, &env, 0) != 0) return;
	dc = (*env)->FindClass(env, "android/view/InputDevice");
	ids_m = dc ? (*env)->GetStaticMethodID(env, dc, "getDeviceIds", "()[I") : 0;
	get_m = dc ? (*env)->GetStaticMethodID(env, dc, "getDevice", "(I)Landroid/view/InputDevice;") : 0;
	src_m = dc ? (*env)->GetMethodID(env, dc, "getSources", "()I") : 0;
	name_m = dc ? (*env)->GetMethodID(env, dc, "getName", "()Ljava/lang/String;") : 0;
	range_m = dc ? (*env)->GetMethodID(env, dc, "getMotionRange", "(I)Landroid/view/InputDevice$MotionRange;") : 0;
	if ((rc = (*env)->FindClass(env, "android/view/InputDevice$MotionRange"))) { min_m = (*env)->GetMethodID(env, rc, "getMin", "()F"); (*env)->DeleteLocalRef(env, rc); }
	if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); range_m = min_m = 0; }
	if (ids_m && get_m && src_m && name_m && (arr = (jintArray)(*env)->CallStaticObjectMethod(env, dc, ids_m))) {
		n = (*env)->GetArrayLength(env, arr);
		ids = (*env)->GetIntArrayElements(env, arr, 0);
		for (k = 0; k < n; k++) {
			jobject d = (*env)->CallStaticObjectMethod(env, dc, get_m, ids[k]);
			XrcAPad *p;
			int src;
			/* (2026-12-17: every Java call's exception taken here -- a JNI call made with one pending ends the app; a
			 * device going away while it is looked at may throw) */
			if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); d = 0; }
			if (!d) continue;
			src = (*env)->CallIntMethod(env, d, src_m);
			if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); src = 0; }
			if (is_pad_source(src) && pad_ok(env, d, ids[k])) {
				char name[64] = "";
				jstring js = (jstring)(*env)->CallObjectMethod(env, d, name_m);
				if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); js = 0; }
				if (js) {
					const char *c = (*env)->GetStringUTFChars(env, js, 0);
					if (c) { snprintf(name, sizeof name, "%s", c); (*env)->ReleaseStringUTFChars(env, js, c); }
					(*env)->DeleteLocalRef(env, js);
				}
				if ((p = pad_of(ids[k], name))) {
					seen[p - apads] = 1;
					if (range_m && min_m) pad_axes(env, d, range_m, min_m, p);
				}
			}
			(*env)->DeleteLocalRef(env, d);
		}
		(*env)->ReleaseIntArrayElements(env, arr, ids, JNI_ABORT);
		(*env)->DeleteLocalRef(env, arr);
		for (s = 0; s < XRC_APAD_N; s++)
			if (apads[s].attached && !seen[s]) {
				fprintf(stderr, "xrc: android: game controller %d unplugged\n", s + 1);
				__atomic_store_n(&apads[s].attached, 0, __ATOMIC_RELEASE);
			}
	}
	if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
#ifndef XRC_NO_TOOLS
	{ /* XRC_PAD_JUDGE_ALL=1 (tools; tests of the controller filter and the vibration's JNI calls on a device without a
	   * controller): once, every input device judged and its vibration facts logged -- nothing vibrates */
		static int done;
		jmethodID ext_m, ven_m, pro_m, vib_m, has_m = 0;
		jclass vc;
		if (!done && xrc_tool_env("XRC_PAD_JUDGE_ALL") && ids_m && get_m && (arr = (jintArray)(*env)->CallStaticObjectMethod(env, dc, ids_m))) {
			done = 1;
			ext_m = (*env)->GetMethodID(env, dc, "isExternal", "()Z");
			ven_m = (*env)->GetMethodID(env, dc, "getVendorId", "()I");
			pro_m = (*env)->GetMethodID(env, dc, "getProductId", "()I");
			vib_m = (*env)->GetMethodID(env, dc, "getVibrator", "()Landroid/os/Vibrator;");
			if ((vc = (*env)->FindClass(env, "android/os/Vibrator"))) { has_m = (*env)->GetMethodID(env, vc, "hasVibrator", "()Z"); (*env)->DeleteLocalRef(env, vc); }
			if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
			n = (*env)->GetArrayLength(env, arr);
			ids = (*env)->GetIntArrayElements(env, arr, 0);
			for (k = 0; k < n; k++) {
				jobject d = (*env)->CallStaticObjectMethod(env, dc, get_m, ids[k]), v;
				int ok, ext = -1, ven = -1, pro = -1, has = -1;
				if (!d) continue;
				ok = pad_ok(env, d, ids[k]);
				if (ext_m) ext = (*env)->CallBooleanMethod(env, d, ext_m);
				if (ven_m) ven = (*env)->CallIntMethod(env, d, ven_m);
				if (pro_m) pro = (*env)->CallIntMethod(env, d, pro_m);
				if (vib_m && has_m && (v = (*env)->CallObjectMethod(env, d, vib_m))) { has = (*env)->CallBooleanMethod(env, v, has_m); (*env)->DeleteLocalRef(env, v); }
				if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); fprintf(stderr, "xrc: android: pad test: device %d: a JNI call threw\n", ids[k]); }
				fprintf(stderr, "xrc: android: pad test: device %d: %s, %04x:%04x, external %d, motors %d\n", ids[k], ok ? "a controller" : "not a controller", ven & 0xffff, pro & 0xffff, ext, has);
				(*env)->DeleteLocalRef(env, d);
			}
			(*env)->ReleaseIntArrayElements(env, arr, ids, JNI_ABORT);
			(*env)->DeleteLocalRef(env, arr);
			ids = 0; n = 0;
		}
	}
#endif
	(*vm)->DetachCurrentThread(vm);
}

/* ---- controller vibration (2026-11-30: hle_dinput.c xrc_vibrate's pulses) ----
 * Each attached controller's own vibrator (InputDevice.getVibrator: Android 4.1+; a pulse at a strength through
 * VibrationEffect from Android 8, on / off before), in a thread of its own: those are binder calls, not for the game's
 * thread. Needs the VIBRATE permission (tools/android_apk.sh's manifest); refused (an older APK): nothing, said once.
 * The device's own vibrator (12-08, White #66: an AYN Odin 3's built-in pad, "Xbox Wireless Controller" 0000:0000, has
 * no vibrator of its own -- a handheld's motors are the system vibrator): used for a BUILT-IN controller
 * (InputDevice.isExternal false, Android 10+), and for none else -- a phone held apart from its Bluetooth pad is not
 * buzzed. XRC_VIB_DEVICE=1: the device's vibrator always too; =0: never.
 * (2026-12-21) A phone played with its touch controls (xrc_touch: shown, no controller used) buzzes itself for the
 * game's pulses too, and gives a short click at each touch button pressed (xrc_haptic_tick, XRC_TOUCH_HAPTICS=0 none):
 * VibrationEffect.createPredefined(EFFECT_CLICK) from Android 10, a 12 ms pulse before. */
#include "xrc_touch.h"
static pthread_mutex_t rum_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t rum_cv = PTHREAD_COND_INITIALIZER;
static float rum_s;
static unsigned rum_ms, rum_seq;
static int rum_started;
static unsigned rum_tick_seq; /* (xrc_haptic_tick: one more each) */
/* one pulse (ms 0: stop) on a Vibrator */
static void rum_one(JNIEnv *env, jobject v, float s, unsigned ms, jclass ec, jmethodID one_m, jmethodID eff_m, jmethodID on_m, jmethodID cancel_m) {
	if (!ms) (*env)->CallVoidMethod(env, v, cancel_m);
	else if (eff_m && one_m) {
		jobject fx = (*env)->CallStaticObjectMethod(env, ec, one_m, (jlong)ms, (jint)(s >= 1.0f ? 255 : s <= 0.0f ? 1 : 1 + (int)(s * 254.0f)));
		if (fx) { (*env)->CallVoidMethod(env, v, eff_m, fx); (*env)->DeleteLocalRef(env, fx); }
	} else (*env)->CallVoidMethod(env, v, on_m, (jlong)ms);
}
/* a gaming handheld's maker (ro.product.manufacturer / brand): its controls are built in, whatever bus Android reports
 * them on -- AYN's Odin, Retroid's Pocket, Anbernic, AYANEO, GPD, Logitech's G Cloud, ... (their motors: the device's) */
#include <sys/system_properties.h>
static int rum_handheld(void) {
	static const char *const mk[] = {"ayn", "retroid", "moorechip", "anbernic", "ayaneo", "gpd", "logitech", "powkiddy", "miyoo", "ktpocket"};
	static const char *const pr[] = {"ro.product.manufacturer", "ro.product.brand", "ro.product.vendor.manufacturer"};
	unsigned i, k;
	for (i = 0; i < sizeof pr / sizeof pr[0]; i++) {
		char v[PROP_VALUE_MAX] = "";
		if (__system_property_get(pr[i], v) <= 0) continue;
		for (k = 0; k < sizeof mk / sizeof mk[0]; k++) if (!strcasecmp(v, mk[k])) return 1; /* (the whole name: "ayn" is in others') */
	}
	return 0;
}
static void *rum_thread(void *arg) {
	JavaVM *vm = app->activity->vm;
	JNIEnv *env;
	jclass dc = 0, vc = 0, ec = 0, t;
	jmethodID get_m = 0, vib_m = 0, has_m = 0, cancel_m = 0, on_m = 0, one_m = 0, eff_m = 0, ext_m = 0, ven_m = 0, pro_m = 0, pre_m = 0;
	jobject devv = 0; /* (the device's own vibrator: global ref) */
	unsigned seen = 0, tick_seen = 0;
	int api = android_get_device_api_level(), said = 0, dev_mode = -1, told = 0, hh = rum_handheld();
	const char *dm = xrc_getenv("XRC_VIB_DEVICE");
	(void)arg;
	xrc_android_bg_thread("vibration");
	if ((*vm)->AttachCurrentThread(vm, &env, 0) != 0) return 0;
	if ((t = (*env)->FindClass(env, "android/view/InputDevice"))) { dc = (*env)->NewGlobalRef(env, t); (*env)->DeleteLocalRef(env, t); }
	if ((t = (*env)->FindClass(env, "android/os/Vibrator"))) { vc = (*env)->NewGlobalRef(env, t); (*env)->DeleteLocalRef(env, t); }
	if (api >= 26 && (t = (*env)->FindClass(env, "android/os/VibrationEffect"))) { ec = (*env)->NewGlobalRef(env, t); (*env)->DeleteLocalRef(env, t); }
	if (dc) { get_m = (*env)->GetStaticMethodID(env, dc, "getDevice", "(I)Landroid/view/InputDevice;"); vib_m = (*env)->GetMethodID(env, dc, "getVibrator", "()Landroid/os/Vibrator;"); }
	if (vc) {
		has_m = (*env)->GetMethodID(env, vc, "hasVibrator", "()Z");
		cancel_m = (*env)->GetMethodID(env, vc, "cancel", "()V");
		on_m = (*env)->GetMethodID(env, vc, "vibrate", "(J)V");
		if (ec) eff_m = (*env)->GetMethodID(env, vc, "vibrate", "(Landroid/os/VibrationEffect;)V");
	}
	if (ec) one_m = (*env)->GetStaticMethodID(env, ec, "createOneShot", "(JI)Landroid/os/VibrationEffect;");
	if (ec && api >= 29) pre_m = (*env)->GetStaticMethodID(env, ec, "createPredefined", "(I)Landroid/os/VibrationEffect;");
	if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
	if (dm && *dm) dev_mode = *dm == '0' ? 0 : 1;
	if (dc && api >= 29) ext_m = (*env)->GetMethodID(env, dc, "isExternal", "()Z");
	if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); ext_m = 0; }
	if (dc) { ven_m = (*env)->GetMethodID(env, dc, "getVendorId", "()I"); pro_m = (*env)->GetMethodID(env, dc, "getProductId", "()I"); }
	if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); ven_m = pro_m = 0; }
	if (dev_mode != 0 && vc && has_m) { /* (the touch controls' clicks and pulses, a built-in controller's -- Context.getSystemService("vibrator") -- deprecated from Android 12, still there) */
		jobject act = app->activity->clazz, v = 0;
		jclass ac = (*env)->GetObjectClass(env, act);
		jmethodID sm = ac ? (*env)->GetMethodID(env, ac, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;") : 0;
		jstring nm = (*env)->NewStringUTF(env, "vibrator");
		if (sm && nm) v = (*env)->CallObjectMethod(env, act, sm, nm);
		if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); v = 0; }
		if (v && (*env)->CallBooleanMethod(env, v, has_m)) devv = (*env)->NewGlobalRef(env, v);
		if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
		if (v) (*env)->DeleteLocalRef(env, v);
		if (nm) (*env)->DeleteLocalRef(env, nm);
		if (ac) (*env)->DeleteLocalRef(env, ac);
	}
	if (!get_m || !vib_m || !has_m || !cancel_m || !on_m) { fprintf(stderr, "xrc: android: no controller vibration (InputDevice.getVibrator)\n"); return 0; }
	for (;;) {
		float s;
		unsigned ms;
		int k, tick, pulse;
		pthread_mutex_lock(&rum_mu);
		while (rum_seq == seen && rum_tick_seq == tick_seen) pthread_cond_wait(&rum_cv, &rum_mu);
		tick = rum_tick_seq != tick_seen; pulse = rum_seq != seen;
		tick_seen = rum_tick_seq; seen = rum_seq; s = rum_s; ms = rum_ms;
		pthread_mutex_unlock(&rum_mu);
		if (tick && devv) { /* (a touch button pressed: a click -- the phone's own vibrator) */
			jobject fx = 0;
			if (pre_m) fx = (*env)->CallStaticObjectMethod(env, ec, pre_m, (jint)0); /* (EFFECT_CLICK) */
			else if (one_m) fx = (*env)->CallStaticObjectMethod(env, ec, one_m, (jlong)12, (jint)120);
			if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); fx = 0; }
			if (fx && eff_m) (*env)->CallVoidMethod(env, devv, eff_m, fx);
			else if (!fx) (*env)->CallVoidMethod(env, devv, on_m, (jlong)12);
			if (fx) (*env)->DeleteLocalRef(env, fx);
			if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); if (!said++) fprintf(stderr, "xrc: android: the device's vibration was refused (the VIBRATE permission: build the APK again)\n"); }
		}
		if (!pulse) continue;
		{
			/* (the touch controls in use -- shown: no controller used since -- the phone itself buzzes) */
			int use_dev = dev_mode == 1 || (dev_mode != 0 && xrc_touch_on() && (xrc_touch_state() >> 31)), own = 0, any = 0;
			for (k = 0; k < XRC_APAD_N; k++) {
				jobject d, v;
				int has = 0, inside = 0, ext = -1, ven = -1, pro = -1;
				if (!__atomic_load_n(&apads[k].attached, __ATOMIC_ACQUIRE)) continue;
				if (!(d = (*env)->CallStaticObjectMethod(env, dc, get_m, (jint)apads[k].id))) continue;
				any = 1;
				if (ext_m) { ext = (*env)->CallBooleanMethod(env, d, ext_m); if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); ext = -1; } }
				if (ven_m && pro_m) { ven = (*env)->CallIntMethod(env, d, ven_m); pro = (*env)->CallIntMethod(env, d, pro_m); if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); ven = pro = -1; } }
				v = (*env)->CallObjectMethod(env, d, vib_m);
				if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); v = 0; }
				if (v) { has = (*env)->CallBooleanMethod(env, v, has_m); if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); has = 0; } }
				if (v && has) {
					own = 1;
					rum_one(env, v, s, ms, ec, one_m, eff_m, on_m, cancel_m);
				}
				/* built in: Android says not external -- or (2026-12-09, #66 still: the AYN Odin 3's pad, "Xbox Wireless
				 * Controller" 0000:0000, may be on the device's internal USB, which Android counts as external) a pad with
				 * no USB / Bluetooth ids at all (vendor and product 0: no external pad has those) and no motors of its
				 * own, or any pad without motors on a gaming handheld (rum_handheld) */
				inside = ext == 0 || (ven == 0 && pro == 0 && !has) || (hh && !has);
				if (inside && dev_mode != 0) use_dev = 1;
				if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); if (!said++) fprintf(stderr, "xrc: android: a controller's vibration was refused (the VIBRATE permission: build the APK again)\n"); }
				if (!(told & 1 << k)) {
					told |= 1 << k;
					fprintf(stderr, "xrc: android: controller %d (%04x:%04x, %s) vibration: %s%s\n", k + 1, ven & 0xffff, pro & 0xffff,
					        ext < 0 ? "external: not known" : ext ? "external" : "not external", has ? "its own motors" : "no motors of its own",
						inside ? (devv && dev_mode != 0 ? " (built in: the device's vibrator)" : " (built in; the device has no vibrator)") : "");
				}
				if (v) (*env)->DeleteLocalRef(env, v);
				(*env)->DeleteLocalRef(env, d);
			}
			if (ms && !own && !(use_dev && devv) && !(told & 0x10000)) { /* (once: why nothing buzzed -- the players' logs) */
				told |= 0x10000;
				fprintf(stderr, "xrc: android: the game's vibration: %s\n", any ? "no controller here has motors Android can reach (InputDevice.getVibrator)" : "no controller attached");
			}
			if (use_dev && devv) {
				rum_one(env, devv, s, ms, ec, one_m, eff_m, on_m, cancel_m);
				if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); if (!said++) fprintf(stderr, "xrc: android: the device's vibration was refused (the VIBRATE permission: build the APK again)\n"); }
			}
		}
	}
	return 0;
}
void xrc_haptic_tick(void) {
	pthread_mutex_lock(&rum_mu);
	rum_tick_seq++;
	if (!rum_started) {
		pthread_t t;
		rum_started = 1;
		if (pthread_create(&t, 0, rum_thread, 0) == 0) pthread_detach(t);
	}
	pthread_cond_signal(&rum_cv);
	pthread_mutex_unlock(&rum_mu);
}
void xrc_android_rumble(float strength, unsigned ms) {
	pthread_mutex_lock(&rum_mu);
	rum_s = strength; rum_ms = ms; rum_seq++;
	if (!rum_started) {
		pthread_t t;
		rum_started = 1;
		if (pthread_create(&t, 0, rum_thread, 0) == 0) pthread_detach(t);
	}
	pthread_cond_signal(&rum_cv);
	pthread_mutex_unlock(&rum_mu);
}

/* an Android key code as an SDL scancode (what the DirectInput HLE takes); 0: not one of the game's */
static int sc_of(int k) {
	if (k >= AKEYCODE_A && k <= AKEYCODE_Z) return 4 + (k - AKEYCODE_A);
	if (k >= AKEYCODE_1 && k <= AKEYCODE_9) return 30 + (k - AKEYCODE_1);
	if (k >= AKEYCODE_F1 && k <= AKEYCODE_F12) return 58 + (k - AKEYCODE_F1);
	if (k >= AKEYCODE_NUMPAD_1 && k <= AKEYCODE_NUMPAD_9) return 89 + (k - AKEYCODE_NUMPAD_1);
	switch (k) {
	case AKEYCODE_0: return 39;
	case AKEYCODE_ENTER: return 40;
	case AKEYCODE_ESCAPE: case AKEYCODE_BACK: return 41;
	case AKEYCODE_DEL: return 42; /* (Backspace) */
	case AKEYCODE_TAB: return 43;
	case AKEYCODE_SPACE: return 44;
	case AKEYCODE_MINUS: return 45;
	case AKEYCODE_EQUALS: return 46;
	case AKEYCODE_LEFT_BRACKET: return 47;
	case AKEYCODE_RIGHT_BRACKET: return 48;
	case AKEYCODE_BACKSLASH: return 49;
	case AKEYCODE_SEMICOLON: return 51;
	case AKEYCODE_APOSTROPHE: return 52;
	case AKEYCODE_GRAVE: return 53;
	case AKEYCODE_COMMA: return 54;
	case AKEYCODE_PERIOD: return 55;
	case AKEYCODE_SLASH: return 56;
	case AKEYCODE_CAPS_LOCK: return 57;
	case AKEYCODE_INSERT: return 73;
	case AKEYCODE_MOVE_HOME: return 74;
	case AKEYCODE_PAGE_UP: return 75;
	case AKEYCODE_FORWARD_DEL: return 76;
	case AKEYCODE_MOVE_END: return 77;
	case AKEYCODE_PAGE_DOWN: return 78;
	case AKEYCODE_DPAD_RIGHT: return 79;
	case AKEYCODE_DPAD_LEFT: return 80;
	case AKEYCODE_DPAD_DOWN: return 81;
	case AKEYCODE_DPAD_UP: return 82;
	case AKEYCODE_NUMPAD_0: return 98;
	case AKEYCODE_NUMPAD_ENTER: return 88;
	case AKEYCODE_CTRL_LEFT: return 224;
	case AKEYCODE_SHIFT_LEFT: return 225;
	case AKEYCODE_ALT_LEFT: return 226;
	case AKEYCODE_CTRL_RIGHT: return 228;
	case AKEYCODE_SHIFT_RIGHT: return 229;
	case AKEYCODE_ALT_RIGHT: return 230;
	}
	return 0;
}

static int32_t on_input(struct android_app *a, AInputEvent *ev) {
	static float lx, ly;
	static int have_last, mbuttons;
	int src = AInputEvent_getSource(ev);
	(void)a;
	if (ws_waiting && !game_started) { /* (the waiting screen: a finger lifted opens the permission setting again; keys -- Back -- as the system does) */
		if (AInputEvent_getType(ev) != AINPUT_EVENT_TYPE_MOTION) return 0;
		if ((AMotionEvent_getAction(ev) & AMOTION_EVENT_ACTION_MASK) == AMOTION_EVENT_ACTION_UP) ws_tapped = 1;
		return 1;
	}
	/* a game controller's: from a gamepad / joystick source, from a device known as a controller, or a key only gamepads
	 * have (BUTTON_A .. BUTTON_MODE, BUTTON_1 .. 16: some handhelds' built-in controls send those tagged as a keyboard) */
	if ((is_pad_source(src) || pad_known(AInputEvent_getDeviceId(ev)) ||
	     (AInputEvent_getType(ev) == AINPUT_EVENT_TYPE_KEY && pad_only_key(AKeyEvent_getKeyCode(ev)))) &&
	    (pad_known(AInputEvent_getDeviceId(ev)) || pad_ok(0, 0, AInputEvent_getDeviceId(ev)))) {
		XrcAPad *p = pad_of(AInputEvent_getDeviceId(ev), 0);
		if (AInputEvent_getType(ev) == AINPUT_EVENT_TYPE_KEY) {
			int b = pad_button(AKeyEvent_getKeyCode(ev)), act = AKeyEvent_getAction(ev);
			if (b == -1) return 0;
			if ((act == AKEY_EVENT_ACTION_DOWN && AKeyEvent_getRepeatCount(ev) == 0) || act == AKEY_EVENT_ACTION_UP) {
				int was = xrc_menu_is_open();
				if (pad_menu_key(p ? (int)(p - apads) : XRC_APAD_N, b, act == AKEY_EVENT_ACTION_DOWN)) return 1;
				if (was) return 1;
			} else if (xrc_menu_is_open()) return 1;
			if (act == AKEY_EVENT_ACTION_DOWN) xrc_touch_show(0); /* (a controller in use: no touch controls) */
			if (p && (act == AKEY_EVENT_ACTION_DOWN || act == AKEY_EVENT_ACTION_UP)) pad_key(p, b, act == AKEY_EVENT_ACTION_DOWN);
			return 1;
		}
		if (AInputEvent_getType(ev) == AINPUT_EVENT_TYPE_MOTION && (src & AINPUT_SOURCE_CLASS_JOYSTICK)) {
			if (xrc_menu_is_open()) { pad_menu_motion(ev); return 1; } /* (the menu's: the game's sticks stay centred) */
			if (p) pad_motion(p, ev);
			if (__builtin_fabsf(AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_X, 0)) > 0.6f || __builtin_fabsf(AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_Y, 0)) > 0.6f ||
			    __builtin_fabsf(AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_HAT_X, 0)) > 0.5f || __builtin_fabsf(AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_HAT_Y, 0)) > 0.5f)
				xrc_touch_show(0);
			return 1;
		}
	}
	if (AInputEvent_getType(ev) == AINPUT_EVENT_TYPE_KEY) {
		int sc = sc_of(AKeyEvent_getKeyCode(ev)), act = AKeyEvent_getAction(ev);
		if (!sc) return 0; /* (volume and the like: the system's) */
		if (act == AKEY_EVENT_ACTION_DOWN && AKeyEvent_getRepeatCount(ev) == 0) push(XRC_AE_KEY, sc, 1, 0, 0);
		else if (act == AKEY_EVENT_ACTION_UP) push(XRC_AE_KEY, sc, 0, 0, 0);
		return 1;
	}
	if (AInputEvent_getType(ev) == AINPUT_EVENT_TYPE_MOTION && (src & AINPUT_SOURCE_TOUCHSCREEN) == AINPUT_SOURCE_TOUCHSCREEN && touch_event(ev)) return 1;
	if (AInputEvent_getType(ev) == AINPUT_EVENT_TYPE_MOTION && (src & AINPUT_SOURCE_CLASS_POINTER)) {
		int act = AMotionEvent_getAction(ev) & AMOTION_EVENT_ACTION_MASK;
		float x = AMotionEvent_getX(ev, 0), y = AMotionEvent_getY(ev, 0);
		if (act == AMOTION_EVENT_ACTION_SCROLL) {
			float v = AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_VSCROLL, 0);
			if (v != 0.0f) push(XRC_AE_WHEEL, v > 0 ? 1 : -1, 0, 0, 0);
			return 1;
		}
		push(XRC_AE_MOTION, (int)x, (int)y, have_last ? (int)(x - lx) : 0, have_last ? (int)(y - ly) : 0);
		lx = x; ly = y; have_last = 1;
		if ((src & AINPUT_SOURCE_MOUSE) == AINPUT_SOURCE_MOUSE) { /* the buttons held: what changed */
			static const int bit[3] = {AMOTION_EVENT_BUTTON_PRIMARY, AMOTION_EVENT_BUTTON_TERTIARY, AMOTION_EVENT_BUTTON_SECONDARY};
			int now = AMotionEvent_getButtonState(ev), k;
			for (k = 0; k < 3; k++)
				if ((now ^ mbuttons) & bit[k]) push(XRC_AE_BUTTON, k + 1, (now & bit[k]) != 0, 0, 0);
			mbuttons = now;
		} else if (act == AMOTION_EVENT_ACTION_DOWN) push(XRC_AE_BUTTON, 1, 1, 0, 0); /* (touch: the left button) */
		else if (act == AMOTION_EVENT_ACTION_UP || act == AMOTION_EVENT_ACTION_CANCEL) push(XRC_AE_BUTTON, 1, 0, 0, 0);
		return 1;
	}
	return 0;
}

/* the touch controls and the controllers let go of (the focus elsewhere, the window gone: their releases would never
 * come -- a button held through Home stayed held) */
static void input_release(void) {
	int k;
	xrc_touch_cancel();
	for (k = 0; k < XRC_APAD_N; k++) {
		XrcAPad *p = &apads[k];
		memset((void *)p->axis, 0, sizeof p->axis);
		memset((void *)p->btn, 0, sizeof p->btn);
		memset((void *)p->hat_btn, 0, sizeof p->hat_btn);
		memset((void *)p->key_btn, 0, sizeof p->key_btn);
	}
}
/* the game ended at once (the activity going away), its last log lines out first (the log thread writes them: _exit
 * does not wait for it). Its saves are whole (written beside and renamed at CloseHandle) */
static void end_now(const char *why) {
	fprintf(stderr, "xrc: android: %s: ending the game\n", why);
	usleep(100000);
	_exit(0);
}
/* in the background (no window, or paused) and back: logged, and the sound muted meanwhile (host_audio_mute_all: the
 * outputs go on consuming at their rate, so the game's timing is unchanged) */
static void bg_note(void) {
	static int was;
	int bg = !win || !resumed;
	if (!game_started || bg == was) return;
	was = bg;
	host_audio_mute_all(bg);
	fprintf(stderr, "xrc: android: %s\n", bg ? "in the background: the game goes on, its frames not shown" : "in the foreground again");
}
static void on_cmd(struct android_app *a, int32_t cmd) {
	switch (cmd) {
	case APP_CMD_INIT_WINDOW:
		__atomic_store_n(&win, a->window, __ATOMIC_RELEASE);
		if (game_started) { fprintf(stderr, "xrc: android: a window again: the game's swap chain made on it\n"); xrc_vk_window_new(); }
		break;
	case APP_CMD_TERM_WINDOW:
		/* (Home, the app switcher, the screen off: nothing may use the window once this returns. win cleared first, so
		 * nothing takes it again; the game's swap chain and surface taken off it (vk_d3d9.c) and the game goes on without
		 * one until the next window -- or, not done within 3 s, it ends as it always did here. Before the game starts it
		 * waits, e.g. under the settings page. 3 s: the system's thread waits for this one -- 5 s is an ANR) */
		__atomic_store_n(&win, 0, __ATOMIC_RELEASE);
		input_release();
		if (!game_started) ws_close(); /* (the waiting screen's swap chain off it: xrc_android_wait.h) */
		if (game_started) {
			if (!xrc_vk_window_lost(3000)) end_now("the window was closed and the game's swap chain was not off it within 3 s");
			fprintf(stderr, "xrc: android: the window was closed: the game goes on without it\n");
		}
		break;
	case APP_CMD_RESUME: resumed = 1; break;
	case APP_CMD_PAUSE: resumed = 0; break;
	case APP_CMD_GAINED_FOCUS: push(XRC_AE_FOCUS, 1, 0, 0, 0); if (game_started) touch_insets_update(); break;
	case APP_CMD_WINDOW_RESIZED: case APP_CMD_CONFIG_CHANGED: case APP_CMD_CONTENT_RECT_CHANGED: if (game_started) touch_insets_update(); break;
	case APP_CMD_LOST_FOCUS: input_release(); push(XRC_AE_FOCUS, 0, 0, 0, 0); break;
	case APP_CMD_LOW_MEMORY: fprintf(stderr, "xrc: android: the system is low on memory\n"); break; /* (nothing to give back from here) */
	/* the activity finished (the game's own end, xrc_android_exit; swiped away) or destroyed by the system ("Don't keep
	 * activities"): it cannot be destroyed while android_main runs (its glue waits for it to return -- an ANR) and a new
	 * one would start a second game in this process: the game ends */
	case APP_CMD_DESTROY: if (game_started) end_now("the activity was destroyed"); break;
	}
	bg_note();
}

/* waits up to ms for the activity's events (handled) */
static void events(int ms) {
	int ev;
	struct android_poll_source *src = 0;
	if (ALooper_pollOnce(ms, 0, &ev, (void **)&src) >= 0 && src) src->process(app, src);
}

/* ---------------------------------------------------------------------------------------- the log: stdout and stderr */
static FILE *logf;
static void *log_thread(void *p) {
	int fd = (int)(intptr_t)p;
	char buf[4096];
	size_t n = 0;
	for (;;) {
		ssize_t r = read(fd, buf + n, sizeof buf - 1 - n);
		char *s, *nl;
		if (r <= 0) { if (r < 0 && errno == EINTR) continue; break; }
		n += (size_t)r;
		buf[n] = 0;
		s = buf;
		for (;;) {
			nl = strchr(s, '\n');
			if (!nl && !(s == buf && n == sizeof buf - 1)) break; /* (a part line: kept for the next read, unless it fills the buffer) */
			if (nl) *nl = 0;
			__android_log_write(ANDROID_LOG_INFO, "ff13", s);
			if (logf) { fputs(s, logf); fputc('\n', logf); fflush(logf); }
			if (!nl) { s = buf + n; break; }
			s = nl + 1;
		}
		n -= (size_t)(s - buf);
		memmove(buf, s, n);
	}
	return 0;
}
static void log_start(const char *path) {
	int pf[2];
	pthread_t t;
	logf = fopen(path, "w");
	if (pipe(pf) != 0) return;
	dup2(pf[1], 1);
	dup2(pf[1], 2);
	setvbuf(stdout, 0, _IOLBF, 0);
	setvbuf(stderr, 0, _IONBF, 0);
	if (pthread_create(&t, 0, log_thread, (void *)(intptr_t)pf[0]) == 0) pthread_detach(t);
}

/* ---------------------------------------------------------------------------------------- the game's files */
static int is_game_dir(const char *d) {
	char p[2048];
	snprintf(p, sizeof p, "%s/white_data/prog/win/bin/ffxiiiimg.exe", d);
	return access(p, R_OK) == 0;
}
#include <dirent.h>
/* the tops of the mounted volumes other than the internal storage (/storage/XXXX-XXXX: a microSD card, a USB drive).
 * Listing /storage is not enough: on Android 11 and later an app usually may not read that directory (SELinux: opendir
 * fails, even with "all files access" -- the SD card was then never looked at), so the volumes also come from
 * /proc/self/mounts and from the app's own folder on each volume (Context.getExternalFilesDirs, through JNI:
 * /storage/XXXX-XXXX/Android/data/<package>/files -> /storage/XXXX-XXXX) */
#define VOL_MAX 16
static int vol_add(char roots[][256], int nr, const char *r, size_t len) {
	const char *name;
	int i;
	if (nr >= VOL_MAX || len < 10 || len >= 256 || strncmp(r, "/storage/", 9)) return nr;
	name = r + 9;
	if (memchr(name, '/', len - 9)) return nr; /* (only a volume's top: /storage/<name>) */
	if ((len - 9 == 8 && !strncmp(name, "emulated", 8)) || (len - 9 == 4 && !strncmp(name, "self", 4))) return nr;
	for (i = 0; i < nr; i++) if (strlen(roots[i]) == len && !strncmp(roots[i], r, len)) return nr;
	memcpy(roots[nr], r, len);
	roots[nr][len] = 0;
	return nr + 1;
}
static int volume_roots(char roots[][256], int max) {
	char line[1024], r[300];
	int nr = 0;
	FILE *f;
	(void)max;
	{ /* the app's folder on every volume Android has mounted */
		JavaVM *vm = app->activity->vm;
		JNIEnv *env;
		if ((*vm)->AttachCurrentThread(vm, &env, 0) == 0) {
			jobject act = app->activity->clazz;
			jclass ac = (*env)->GetObjectClass(env, act), fc = (*env)->FindClass(env, "java/io/File");
			jmethodID m = ac ? (*env)->GetMethodID(env, ac, "getExternalFilesDirs", "(Ljava/lang/String;)[Ljava/io/File;") : 0;
			jmethodID ap = fc ? (*env)->GetMethodID(env, fc, "getAbsolutePath", "()Ljava/lang/String;") : 0;
			jobjectArray dirs = m && ap ? (jobjectArray)(*env)->CallObjectMethod(env, act, m, (jstring)0) : 0;
			if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); dirs = 0; }
			if (dirs) {
				jsize k, nd = (*env)->GetArrayLength(env, dirs);
				for (k = 0; k < nd; k++) {
					jobject d = (*env)->GetObjectArrayElement(env, dirs, k); /* (null: a volume not ready) */
					jstring js = d ? (jstring)(*env)->CallObjectMethod(env, d, ap) : 0;
					if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); js = 0; }
					if (js) {
						const char *s = (*env)->GetStringUTFChars(env, js, 0), *a = s ? strstr(s, "/Android/data/") : 0;
						if (a) nr = vol_add(roots, nr, s, (size_t)(a - s));
						if (s) (*env)->ReleaseStringUTFChars(env, js, s);
						(*env)->DeleteLocalRef(env, js);
					}
					if (d) (*env)->DeleteLocalRef(env, d);
				}
			}
			(*vm)->DetachCurrentThread(vm);
		}
	}
	if ((f = fopen("/proc/self/mounts", "r"))) { /* (device, mount point, ...: /storage/XXXX-XXXX) */
		while (fgets(line, sizeof line, f)) {
			char *mp = strchr(line, ' '), *e;
			if (!mp) continue;
			mp++;
			if (!(e = strchr(mp, ' '))) continue;
			nr = vol_add(roots, nr, mp, (size_t)(e - mp));
		}
		fclose(f);
	}
	{ /* /storage itself, where it may be listed */
		DIR *d = opendir("/storage");
		struct dirent *e;
		if (d) {
			while ((e = readdir(d))) {
				if (e->d_name[0] == '.') continue;
				snprintf(r, sizeof r, "/storage/%s", e->d_name);
				nr = vol_add(roots, nr, r, strlen(r));
			}
			closedir(d);
		}
	}
	return nr;
}
/* the app's APKs (ApplicationInfo sourceDir and splitSourceDirs, through JNI) indexed for the game's files the launcher
 * put in them (xrc_apkfs.c): once, before the game is looked for */
static void apk_game_files(void) {
	JavaVM *vm = app->activity->vm;
	JNIEnv *env;
	char *paths[64];
	int np = 0, k;
	if ((*vm)->AttachCurrentThread(vm, &env, 0) != 0) return;
	{
		jobject act = app->activity->clazz;
		jclass ac = (*env)->GetObjectClass(env, act);
		jmethodID gai = ac ? (*env)->GetMethodID(env, ac, "getApplicationInfo", "()Landroid/content/pm/ApplicationInfo;") : 0;
		jobject ai = gai ? (*env)->CallObjectMethod(env, act, gai) : 0;
		jclass aic = ai ? (*env)->GetObjectClass(env, ai) : 0;
		jfieldID sd = aic ? (*env)->GetFieldID(env, aic, "sourceDir", "Ljava/lang/String;") : 0;
		jfieldID ssd = aic ? (*env)->GetFieldID(env, aic, "splitSourceDirs", "[Ljava/lang/String;") : 0;
		jstring base;
		jobjectArray splits;
		if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); goto out; }
		base = sd ? (jstring)(*env)->GetObjectField(env, ai, sd) : 0;
		splits = ssd ? (jobjectArray)(*env)->GetObjectField(env, ai, ssd) : 0;
		if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); goto out; }
		if (base) {
			const char *s = (*env)->GetStringUTFChars(env, base, 0);
			if (s) { paths[np++] = strdup(s); (*env)->ReleaseStringUTFChars(env, base, s); }
		}
		if (splits) {
			jsize i, ns = (*env)->GetArrayLength(env, splits);
			for (i = 0; i < ns && np < 64; i++) {
				jstring js = (jstring)(*env)->GetObjectArrayElement(env, splits, i);
				const char *s = js ? (*env)->GetStringUTFChars(env, js, 0) : 0;
				if (s) { paths[np++] = strdup(s); (*env)->ReleaseStringUTFChars(env, js, s); }
				if (js) (*env)->DeleteLocalRef(env, js);
			}
		}
	}
out:
	(*vm)->DetachCurrentThread(vm);
	for (k = 0; k < np; k++) fprintf(stderr, "xrc: android: APK %s\n", paths[k] ? paths[k] : "?");
	xrc_apkfs_init((const char *const *)paths, np);
	for (k = 0; k < np; k++) free(paths[k]);
}
static int find_game(const char *appdir, char *out, size_t n) {
	static const char *const shared[] = {
		"/sdcard/FINAL FANTASY XIII", "/sdcard/Download/FINAL FANTASY XIII", "/sdcard/Windows/Documents/FINAL FANTASY XIII",
		"/sdcard/Windows/Downloads/FINAL FANTASY XIII", "/sdcard/Windows/BstSharedFolder/FINAL FANTASY XIII",
		"/mnt/windows/Documents/FINAL FANTASY XIII", "/mnt/windows/BstSharedFolder/FINAL FANTASY XIII", /* (BlueStacks 5's own mounts) */
		"/storage/emulated/0/FINAL FANTASY XIII", 0};
	char p[2048];
	{ /* (tools: XRC_TEST_NO_GAME=1 the waiting screen shown whatever is there, =N the game hidden for its first N seconds --
	   *  xrc_android_wait.h's hand-over to the game's swap chain) */
		const char *t = xrc_tool_env("XRC_TEST_NO_GAME");
		static struct timespec t0;
		struct timespec now;
		if (t && atoi(t) > 0) {
			clock_gettime(CLOCK_MONOTONIC, &now);
			if (!t0.tv_sec) t0 = now;
			if (atoi(t) == 1 || now.tv_sec - t0.tv_sec < atoi(t)) return 0;
		}
	}
	FILE *f;
	int k;
	/* the game in the app itself (the launcher's Build put it into the APKs): before anything on the storage */
	if (xrc_apkfs_on() && is_game_dir(XRC_APKFS_ROOT)) { snprintf(out, n, "%s", XRC_APKFS_ROOT); return 1; }
	snprintf(p, sizeof p, "%s/game_dir.txt", appdir);
	if ((f = fopen(p, "r"))) {
		char line[2048];
		if (fgets(line, sizeof line, f)) {
			size_t l = strlen(line);
			while (l && (line[l - 1] == '\n' || line[l - 1] == '\r' || line[l - 1] == ' ' || line[l - 1] == '/')) line[--l] = 0;
			if (l && is_game_dir(line)) { snprintf(out, n, "%s", line); fclose(f); return 1; }
		}
		fclose(f);
	}
	snprintf(p, sizeof p, "%s/FINAL FANTASY XIII", appdir);
	if (is_game_dir(p)) { snprintf(out, n, "%s", p); return 1; }
	for (k = 0; shared[k]; k++) if (is_game_dir(shared[k])) { snprintf(out, n, "%s", shared[k]); return 1; }
	/* every other mounted volume -- a microSD card or a USB drive, /storage/XXXX-XXXX: the folder at its top (read with
	 * "all files access"), or in this app's folder on it (Android/data/<package>/files: no permission needed, but
	 * hidden from file managers on Android 11+ and deleted with the app) */
	{
		char roots[VOL_MAX][256];
		const char *app_rel = strstr(appdir, "/Android/data/");
		int nr = volume_roots(roots, VOL_MAX), i;
		for (i = 0; i < nr; i++) {
			snprintf(p, sizeof p, "%s/FINAL FANTASY XIII", roots[i]);
			if (is_game_dir(p)) { snprintf(out, n, "%s", p); return 1; }
			if (app_rel) {
				snprintf(p, sizeof p, "%s%s/FINAL FANTASY XIII", roots[i], app_rel);
				if (is_game_dir(p)) { snprintf(out, n, "%s", p); return 1; }
			}
		}
	}
	return 0;
}

/* the screen shown while the game's files are not found (xrc_android_wait.h: shared by WhiteRecomp and AlbaRecomp) */
#define WS_APP "WhiteRecomp"
#define WS_FOLDER "FINAL FANTASY XIII"
#define WS_DATA "white_data"
#define WS_EXE "white_data/prog/win/bin/ffxiiiimg.exe"
static void ask_storage(void);

/* RecompLauncher's achievements (xrc_rlach.c): on Android the launcher passes RL_SESSION ("tcp:<port>:<key>") as a
 * string extra of the intent that opens the game, not in the environment */
static void rl_session_extra(void) {
	JavaVM *vm = app->activity->vm;
	JNIEnv *env;
	jobject act = app->activity->clazz, in;
	jclass ac, ic;
	jmethodID gi, ge;
	if ((*vm)->AttachCurrentThread(vm, &env, 0) != 0) return;
	ac = (*env)->GetObjectClass(env, act);
	gi = ac ? (*env)->GetMethodID(env, ac, "getIntent", "()Landroid/content/Intent;") : 0;
	in = gi ? (*env)->CallObjectMethod(env, act, gi) : 0;
	ic = in ? (*env)->GetObjectClass(env, in) : 0;
	ge = ic ? (*env)->GetMethodID(env, ic, "getStringExtra", "(Ljava/lang/String;)Ljava/lang/String;") : 0;
	if (ge) {
		jstring s = (jstring)(*env)->CallObjectMethod(env, in, ge, (*env)->NewStringUTF(env, "RL_SESSION"));
		if (s && !(*env)->ExceptionCheck(env)) {
			const char *v = (*env)->GetStringUTFChars(env, s, 0);
			if (v) {
				if (*v) { xrc_setenv("RL_SESSION", v, 1); fprintf(stderr, "xrc: android: started by RecompLauncher (achievements)\n"); }
				(*env)->ReleaseStringUTFChars(env, s, v);
			}
		}
	}
	if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
	(*vm)->DetachCurrentThread(vm);
}
/* asks for the storage permission (the shared folders); Android 11 and later: opens "all files access" for the app */
static void ask_storage(void) {
	JavaVM *vm = app->activity->vm;
	JNIEnv *env;
	jobject act = app->activity->clazz;
	jclass ac, sc;
	jmethodID m;
	if ((*vm)->AttachCurrentThread(vm, &env, 0) != 0) return;
	ac = (*env)->GetObjectClass(env, act);
	sc = (*env)->FindClass(env, "java/lang/String");
	if (ac && sc && (m = (*env)->GetMethodID(env, ac, "requestPermissions", "([Ljava/lang/String;I)V"))) {
		jobjectArray arr = (*env)->NewObjectArray(env, 2, sc, 0);
		(*env)->SetObjectArrayElement(env, arr, 0, (*env)->NewStringUTF(env, "android.permission.READ_EXTERNAL_STORAGE"));
		(*env)->SetObjectArrayElement(env, arr, 1, (*env)->NewStringUTF(env, "android.permission.WRITE_EXTERNAL_STORAGE"));
		(*env)->CallVoidMethod(env, act, m, arr, 1);
	}
	if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
	if (android_get_device_api_level() >= 30) {
		jclass ec = (*env)->FindClass(env, "android/os/Environment");
		jmethodID im = ec ? (*env)->GetStaticMethodID(env, ec, "isExternalStorageManager", "()Z") : 0;
		if (im && !(*env)->CallStaticBooleanMethod(env, ec, im)) {
			jclass ic = (*env)->FindClass(env, "android/content/Intent"), uc = (*env)->FindClass(env, "android/net/Uri");
			jmethodID pkg = (*env)->GetMethodID(env, ac, "getPackageName", "()Ljava/lang/String;");
			if (ic && uc && pkg) {
				jstring name = (jstring)(*env)->CallObjectMethod(env, act, pkg);
				const char *nm = (*env)->GetStringUTFChars(env, name, 0);
				char uri[512];
				jobject in, u;
				snprintf(uri, sizeof uri, "package:%s", nm);
				(*env)->ReleaseStringUTFChars(env, name, nm);
				in = (*env)->NewObject(env, ic, (*env)->GetMethodID(env, ic, "<init>", "(Ljava/lang/String;)V"),
				                       (*env)->NewStringUTF(env, xrc_tool_env("XRC_TEST_BAD_INTENT") ? "android.settings.XRC_NO_SUCH_PAGE" : "android.settings.MANAGE_APP_ALL_FILES_ACCESS_PERMISSION"));
				u = (*env)->CallStaticObjectMethod(env, uc, (*env)->GetStaticMethodID(env, uc, "parse", "(Ljava/lang/String;)Landroid/net/Uri;"), (*env)->NewStringUTF(env, uri));
				(*env)->CallObjectMethod(env, in, (*env)->GetMethodID(env, ic, "setData", "(Landroid/net/Uri;)Landroid/content/Intent;"), u);
				(*env)->CallVoidMethod(env, act, (*env)->GetMethodID(env, ac, "startActivity", "(Landroid/content/Intent;)V"), in);
				/* (2026-12-02, issue #51: some systems have no page for one app's all files access -- ActivityNotFoundException,
				 * nothing opened, the app waiting on a black screen. Then the list of every app's, else this app's own page) */
				if ((*env)->ExceptionCheck(env)) {
					static const char *const next[2] = {"android.settings.MANAGE_ALL_FILES_ACCESS_PERMISSION", "android.settings.APPLICATION_DETAILS_SETTINGS"};
					int k;
					(*env)->ExceptionClear(env);
					for (k = 0; k < 2; k++) {
						jobject in2 = (*env)->NewObject(env, ic, (*env)->GetMethodID(env, ic, "<init>", "(Ljava/lang/String;)V"), (*env)->NewStringUTF(env, next[k]));
						if (k == 1) (*env)->CallObjectMethod(env, in2, (*env)->GetMethodID(env, ic, "setData", "(Landroid/net/Uri;)Landroid/content/Intent;"), u);
						(*env)->CallVoidMethod(env, act, (*env)->GetMethodID(env, ac, "startActivity", "(Landroid/content/Intent;)V"), in2);
						if (!(*env)->ExceptionCheck(env)) { fprintf(stderr, "xrc: android: no page for this app's all files access: opened %s\n", next[k]); break; }
						(*env)->ExceptionClear(env);
						fprintf(stderr, "xrc: android: %s did not open either\n", next[k]);
					}
				}
			}
		}
		if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
	}
	(*vm)->DetachCurrentThread(vm);
}
#include "xrc_android_wait.h"

/* ---------------------------------------------------------------------------------------- the game */
static void *game(void *p) {
	static char a0[] = "ff13";
	char *argv[] = {a0, 0};
	int r;
	(void)p;
	xrc_android_main_thread(); /* (its core, its priority) */
	r = main(1, argv);
	fprintf(stderr, "xrc: android: the game ended (%d)\n", r);
	xrc_android_exit(r);
	exit(r);
	return 0;
}

/* KEY=value lines into the environment, a value already there kept (load_cfg's rule: so ff13.cfg's, applied first, win
 * over the APK's) */
static void cfg_apply(char *text) {
	char *line = text, *next;
	for (; line && *line; line = next) {
		char *eq, *e;
		next = strchr(line, '\n');
		if (next) *next++ = 0;
		for (e = line + strlen(line); e > line && e[-1] == '\r'; ) *--e = 0;
		if (line[0] == '#' || !(eq = strchr(line, '='))) continue;
		*eq = 0;
		xrc_setenv(line, eq + 1, 0);
	}
}
static void ca_early(void); /* (the cores: below) */
static void apply_cfgs(struct android_app *a, const char *appdir) {
	char path[2048], *buf;
	FILE *f;
	AAsset *as;
	snprintf(path, sizeof path, "%s/ff13.cfg", appdir);
	if ((f = fopen(path, "rb"))) {
		long n;
		fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
		if (n > 0 && n < (1 << 20) && (buf = calloc(1, (size_t)n + 1))) {
			if (fread(buf, 1, (size_t)n, f) == (size_t)n) cfg_apply(buf);
			free(buf);
		}
		fclose(f);
	}
	if (a->activity->assetManager && (as = AAssetManager_open(a->activity->assetManager, "WhiteRecomp.cfg", AASSET_MODE_BUFFER))) {
		off_t n = AAsset_getLength(as);
		if (n > 0 && n < (1 << 20) && (buf = calloc(1, (size_t)n + 1))) {
			if (AAsset_read(as, buf, (size_t)n) == (int)n) { cfg_apply(buf); fprintf(stderr, "xrc: android: the APK's WhiteRecomp.cfg applied\n"); }
			free(buf);
		}
		AAsset_close(as);
	}
}

/* the cores (2026-11-30: v20's roles on 5 cores -- ca_decide, below). -DXRC_ONE_CORE=N (a build flag, never the launcher's):
 * every thread on core N instead (one_core_start) */
#ifdef XRC_ONE_CORE
static void one_core_start(void);
#endif
/* ---------------------------------------------------------------------------------------- system bars
 * (2026-12-17, a player's Nova phone: "the white bar is permanently present") The theme (Theme.NoTitleBar.Fullscreen)
 * and AWINDOW_FLAG_FULLSCREEN hide the status bar only: the navigation bar -- three buttons, or the gesture handle's
 * strip, white on some makers' phones (Huawei's EMUI) -- stayed for the whole game. Now immersive: both bars hidden, the
 * window laid out under them (the picture fills the screen; the touch controls keep to the cutout's safe area), and a
 * swipe from the edge shows them only for a moment, over the picture, black. Both ways are used: the insets controller
 * (API 30+) and the older immersive-sticky flags, which some makers' systems still go by. A View must be changed on the
 * UI thread: this runs from the activity's own onResume and onWindowFocusChanged (ANativeActivity calls them on the UI
 * thread, with its env), chained in front of the glue's. XRC_IMMERSIVE=0 (.cfg): off, the bars as before. */
static void (*sb_glue_focus)(ANativeActivity *, int);
static void (*sb_glue_resume)(ANativeActivity *);
static int sb_off = -1;
static jmethodID sb_mid(JNIEnv *env, jobject o, const char *name, const char *sig) {
	jclass c = o ? (*env)->GetObjectClass(env, o) : 0;
	jmethodID m = c ? (*env)->GetMethodID(env, c, name, sig) : 0;
	if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); m = 0; }
	if (c) (*env)->DeleteLocalRef(env, c);
	return m;
}
static int sb_ok(JNIEnv *env) { if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); return 0; } return 1; }
static void sb_hide(ANativeActivity *act) {
	JNIEnv *env = act ? act->env : 0;
	jobject w = 0, dv = 0, ic = 0;
	jmethodID m;
	int api = android_get_device_api_level();
	if (!env || sb_off == 1) return;
	if ((*env)->PushLocalFrame(env, 16) != 0) { sb_ok(env); return; }
	if ((m = sb_mid(env, act->clazz, "getWindow", "()Landroid/view/Window;"))) { w = (*env)->CallObjectMethod(env, act->clazz, m); if (!sb_ok(env)) w = 0; }
	if (w) {
		/* the bars' own colours black (shown for a moment after a swipe): the window draws their backgrounds itself */
		if ((m = sb_mid(env, w, "clearFlags", "(I)V"))) { (*env)->CallVoidMethod(env, w, m, (jint)(0x04000000 | 0x08000000)); sb_ok(env); } /* (TRANSLUCENT_STATUS | _NAVIGATION) */
		if ((m = sb_mid(env, w, "addFlags", "(I)V"))) { (*env)->CallVoidMethod(env, w, m, (jint)0x80000000); sb_ok(env); } /* (DRAWS_SYSTEM_BAR_BACKGROUNDS) */
		if ((m = sb_mid(env, w, "setNavigationBarColor", "(I)V"))) { (*env)->CallVoidMethod(env, w, m, (jint)0xff000000); sb_ok(env); }
		if ((m = sb_mid(env, w, "setStatusBarColor", "(I)V"))) { (*env)->CallVoidMethod(env, w, m, (jint)0xff000000); sb_ok(env); }
		if (api >= 29 && (m = sb_mid(env, w, "setNavigationBarContrastEnforced", "(Z)V"))) { (*env)->CallVoidMethod(env, w, m, JNI_FALSE); sb_ok(env); }
		if ((m = sb_mid(env, w, "getDecorView", "()Landroid/view/View;"))) { dv = (*env)->CallObjectMethod(env, w, m); if (!sb_ok(env)) dv = 0; }
		/* what no picture covers: black (the window's own background, under the bars) */
		if (dv && (m = sb_mid(env, dv, "setBackgroundColor", "(I)V"))) { (*env)->CallVoidMethod(env, dv, m, (jint)0xff000000); sb_ok(env); }
		if (api >= 30) {
			jclass tc;
			jmethodID sm;
			jint types = 0;
			if ((m = sb_mid(env, w, "setDecorFitsSystemWindows", "(Z)V"))) { (*env)->CallVoidMethod(env, w, m, JNI_FALSE); sb_ok(env); }
			if ((m = sb_mid(env, w, "getInsetsController", "()Landroid/view/WindowInsetsController;"))) { ic = (*env)->CallObjectMethod(env, w, m); if (!sb_ok(env)) ic = 0; }
			tc = (*env)->FindClass(env, "android/view/WindowInsets$Type");
			if (!sb_ok(env)) tc = 0;
			sm = tc ? (*env)->GetStaticMethodID(env, tc, "systemBars", "()I") : 0;
			if (!sb_ok(env)) sm = 0;
			if (sm) { types = (*env)->CallStaticIntMethod(env, tc, sm); if (!sb_ok(env)) types = 0; }
			if (ic) {
				if ((m = sb_mid(env, ic, "setSystemBarsBehavior", "(I)V"))) { (*env)->CallVoidMethod(env, ic, m, (jint)2); sb_ok(env); } /* (BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE) */
				if (types && (m = sb_mid(env, ic, "hide", "(I)V"))) { (*env)->CallVoidMethod(env, ic, m, types); sb_ok(env); }
			}
		}
		/* IMMERSIVE_STICKY | FULLSCREEN | HIDE_NAVIGATION | LAYOUT_FULLSCREEN | LAYOUT_HIDE_NAVIGATION | LAYOUT_STABLE */
		if (dv && (m = sb_mid(env, dv, "setSystemUiVisibility", "(I)V"))) { (*env)->CallVoidMethod(env, dv, m, (jint)(0x1000 | 0x4 | 0x2 | 0x400 | 0x200 | 0x100)); sb_ok(env); }
	}
	(*env)->PopLocalFrame(env, 0);
}
static void sb_on_focus(ANativeActivity *act, int focused) {
	if (sb_glue_focus) sb_glue_focus(act, focused);
	if (focused) sb_hide(act);
}
static void sb_on_resume(ANativeActivity *act) {
	if (sb_glue_resume) sb_glue_resume(act);
	sb_hide(act);
}
/* (android_main, before the window is up: the activity's callbacks chained; the first focus comes with the window) */
static void sb_start(ANativeActivity *act) {
	const char *e = xrc_getenv("XRC_IMMERSIVE");
	sb_off = e && e[0] == '0';
	if (sb_off || !act || !act->callbacks || act->callbacks->onWindowFocusChanged == sb_on_focus) return;
	sb_glue_focus = act->callbacks->onWindowFocusChanged;
	sb_glue_resume = act->callbacks->onResume;
	act->callbacks->onWindowFocusChanged = sb_on_focus;
	act->callbacks->onResume = sb_on_resume;
	fprintf(stderr, "xrc: android: immersive (system bars hidden; XRC_IMMERSIVE=0 keeps them)\n");
}

void android_main(struct android_app *a) {
	const char *appdir = a->activity->externalDataPath, *home = a->activity->internalDataPath;
	char path[2048], gamedir[2048];
	pthread_attr_t at;
	pthread_t t;
	int asked = 0;
	app = a;
	xrc_env_init();
	a->onAppCmd = on_cmd;
	a->onInputEvent = on_input;
	if (!appdir) appdir = home;
	mkdir(appdir, 0755);
	snprintf(path, sizeof path, "%s/ff13.log", appdir);
	log_start(path);
	fprintf(stderr, "xrc: android: API %d, the app's folder %s\n", android_get_device_api_level(), appdir);
	ANativeActivity_setWindowFlags(a->activity, AWINDOW_FLAG_KEEP_SCREEN_ON | AWINDOW_FLAG_FULLSCREEN, 0);
	xrc_setenv("XRC_APP_DIR", appdir, 1);
	xrc_setenv("HOME", home ? home : appdir, 1);
	apply_cfgs(a, appdir);
	sb_start(a->activity); /* (after the cfg: XRC_IMMERSIVE) */
	rl_session_extra();
#ifdef XRC_ONE_CORE
	one_core_start();
#endif
	ca_early(); /* (the cores decided now, from the cfg: their defaults -- spins -- in place before any thread reads them) */
	snprintf(path, sizeof path, "%s/cdrive", appdir);
	mkdir(path, 0755);
	xrc_setenv("XRC_CDRIVE", path, 0);
	xrc_setenv("XRC_NO_STEAM", "1", 0);
	if (chdir(appdir) != 0) fprintf(stderr, "xrc: android: cannot enter %s\n", appdir);

	/* the game's files: in the APKs, or waits (asking for the permission once) until they are there */
	apk_game_files();
	while (!find_game(appdir, gamedir, sizeof gamedir)) {
		if (!asked) {
			fprintf(stderr, "xrc: android: FINAL FANTASY XIII is not in %s/FINAL FANTASY XIII, /sdcard/FINAL FANTASY XIII, the top of a microSD card "
			                "(/storage/XXXX-XXXX/FINAL FANTASY XIII), BlueStacks' shared folders (or the folder named in %s/game_dir.txt): asking for the storage permission, waiting for it\n", appdir, appdir);
			{ /* (what it could see: for a player's ff13.log) */
				char roots[VOL_MAX][256];
				int nr = volume_roots(roots, VOL_MAX), i;
				fprintf(stderr, "xrc: android: other volumes found: %d", nr);
				for (i = 0; i < nr; i++) fprintf(stderr, "%s %s", i ? "," : "", roots[i]);
				fprintf(stderr, "\n");
			}
			ask_storage();
			asked = 1;
		}
		ws_update(appdir); /* (what is missing, on the screen: xrc_android_wait.h) */
		events(1000);
		if (a->destroyRequested) _exit(0);
	}
	if (asked) { /* (it appeared while waiting: being copied, perhaps -- the exe no longer growing first) */
		struct stat a1, a2;
		snprintf(path, sizeof path, "%s/white_data/prog/win/bin/ffxiiiimg.exe", gamedir);
		do {
			stat(path, &a1);
			events(3000);
			stat(path, &a2);
			if (a->destroyRequested) _exit(0); /* (as in the waits around it: the activity's glue waits for android_main) */
		} while (a1.st_size != a2.st_size || a1.st_mtime != a2.st_mtime);
	}
	ws_end(); /* (the waiting screen's swap chain off the window: the game makes its own) */
	fprintf(stderr, "xrc: android: the game: %s\n", gamedir);
	xrc_setenv("XRC_GAME_DIR", gamedir, 1);
	snprintf(path, sizeof path, "%s/white_data/prog/win/bin/ffxiiiimg.exe", gamedir);
	xrc_setenv("XRC_EXE", path, 1);

	while (!win) { events(-1); if (a->destroyRequested) _exit(0); }
	pad_devices();
	xrc_touch_init(); /* (after the .cfgs: XRC_TOUCH) */
	touch_insets_update(); /* (the cutout, the rounded corners: also at each window change below) */
	game_started = 1;
	pthread_attr_init(&at);
	pthread_attr_setstacksize(&at, 64u << 20);
	if (pthread_create(&t, &at, game, 0) != 0) { fprintf(stderr, "xrc: android: no game thread\n"); _exit(1); }
	pthread_attr_destroy(&at);
	for (;;) { /* (the controllers looked at again every 2 s: plugged in and out) */
		static double last;
		struct timespec ts;
		double now;
		events(2000);
		clock_gettime(CLOCK_MONOTONIC, &ts);
		now = ts.tv_sec + ts.tv_nsec * 1e-9;
		if (now - last >= 2.0) { last = now; pad_devices(); }
	}
}

/* ---- the performance hint (ADPF, Android 13+: libandroid's APerformanceHint, looked up at run time) ----
 * Android picks a thread's core (efficiency, middle, fast) and the cores' clocks from how busy the thread looks; a game
 * that sleeps in its frame limiter looks moderately busy, and on the S24 FE its threads ran on the middle cores at half
 * clock while the fastest core idled -- frames over budget, and the game's loading (only in each frame's leftover
 * time: ovr_game.c) starved. A hint session tells the system the frame's target and each frame's actual work, and it
 * boosts the session's threads when the work runs over. The session holds the main thread and the threads doing work
 * (more than 3% of a core in the last 2 s; the game makes threads as it goes), refreshed every 2 s.
 * XRC_PERF_HINT=0: none. */
#include <dlfcn.h>
#include <dirent.h>
#include <sys/syscall.h>
#include <sys/resource.h>
/* ---- the cores and priorities (all threads of the game; 2026-11-30: v20's roles, on fewer cores) ----
 * The game's code runs one thread at a time (the GIL), and the main thread often waits on a guest thread's code:
 * whichever core runs that thread is the frame's speed. v20 (the layout players measured fastest; issue #31 and the
 * 11-30 reports of drops since) gave the main thread the fastest core alone and spread every other thread over the
 * rest; the later one-core layout (everything of the game on the fastest core, no submit thread, spins off) and the
 * vsync pacing made phones slower. Now v20's roles, but on few cores -- threads on many cores have been the trouble on
 * Android (wake-ups across clusters, the system moving them) -- and never on the slowest cluster (the efficiency
 * cores: S24 FE 0-3, mostly at 672 MHz; unless that leaves under 3 cores):
 *   the main core (XRC_CPU_MAIN): the fastest core alone (the last of the highest top clock; S24 FE 9, the X4) -- the
 *     main thread only (it runs the frame and presents it);
 *   the game cores (XRC_CPU_GAME): every other core of the set (S24 FE 4-8; SD870 4-6) -- the game's other threads
 *     (they share the GIL with the main thread: one runs at a time), the file readers (their zlib inflate runs beside
 *     the GIL: ovr_unlocked.c), the Vulkan submit thread, and the runtime's helpers (XRC_CPU_BG, the same cores by
 *     default: the pipeline builders, one per core; the descriptor-pool resets, the pipeline cache's saving, the
 *     memory allocated ahead, the movie readers), the sound's callback and the system's threads in the process.
 *     (Until 2026-12-09 the game's threads had the next 2 cores and the helpers the 2 after: issue #65 -- the main
 *     thread waited 11-12 ms a frame for jobs whose threads queued behind spinning ones on those 2; 42 -> 52-58 fps in
 *     the S24 FE's field test.)
 * 2026-12-09 night, the default now XRC_CPU_LAYOUT=shared: the game's threads ON the main core with the main thread
 * (they take turns there anyway: the GIL), spin waits off (a spinner on that core would hold off the thread it waits
 * for), and the threads that work beside the GIL (the submit / render thread, the file readers -- CR_SIDE) with the
 * helpers on the rest of the set. On the S24 FE in Archylte's field and battles, after cooling down each run: 37-38 ->
 * 60 fps (the main thread waited 11.6 ms a frame on jobs whose threads sat on middle cores at ~700 MHz -- the system
 * never clocked those cores up for them, hint session or not -- and 1.8 ms with them on the main core). Unlike the
 * 11-25 one-core layout (#31), the submit thread, the pipeline builders, the file readers and the movie readers stay
 * off the main core. XRC_CPU_LAYOUT=spread: the layout above (the game's threads on the other cores, spins on).
 * Each thread takes its cores as it starts (a new thread otherwise inherits its maker's -- the main core); a thread the runtime did not make is placed when first seen (ph_busy, every 2 s). XRC_CPU_MASK
 * (hex): the cores to use at all (0: the system's choice for every thread); XRC_CPU_MAIN / GAME / SIDE / BG (hex): a
 * set of one's own (XRC_CPU_IO and XRC_CPU_PIPE, older names, are read as GAME and BG). Cores all alike or unknown
 * (emulators, BlueStacks): the system's choice, as v20.
 * Priorities (nice, setpriority on the thread itself): the main thread and the game's threads -10 (the foreground
 * app's display priority: ahead of other apps' threads that land on their cores), the XAudio2 engine thread -16
 * (hle_xaudio2.c: its 10 ms passes must not wait), the helpers 0. */
static int32_t ph_main; /* (the main thread: the one presenting frames) */
static unsigned long long ca_main, ca_game, ca_bg, ca_side; /* (the affinity masks: cores 0-63) */
static int ca_on = -1; /* -1 not decided, 0 off, 1 on */
static int ca_n;       /* (the cores, and their top clocks) */
static long ca_mx[64];
static pthread_mutex_t ca_m = PTHREAD_MUTEX_INITIALIZER; /* (the decision, the role table, each mask set) */
enum { CR_GAME, CR_BG, CR_MAIN, CR_SIDE }; /* (CR_SIDE: the threads that work beside the GIL -- the file readers'
 * inflate, the Vulkan submit / render thread: the game cores, or off the main core when the game's threads share it) */
int xrc_thread_is_guest_ktid(int ktid); /* (xrc_thread.c) */
#define CA_ROLES 128
static struct { int32_t tid; int role; } ca_role[CA_ROLES];
static int ca_nrole;
static int ca_count(unsigned long long m) { return __builtin_popcountll(m); }
static unsigned long long ca_all(void) { return ca_n >= 64 ? ~0ull : (1ull << ca_n) - 1ull; }
#ifndef CA_SYSFS
#define CA_SYSFS "/sys/devices/system/cpu" /* (a test harness points it at a made-up tree) */
#endif
static int ca_dom[64];  /* (each core's clock domain: the first core of its cpufreq policy -- related_cpus) */
static long ca_cap[64]; /* (the scheduler's cpu_capacity of each core, 0-1024; -1 unknown: only for the log) */
/* (a cpu list -- "6-7", "0 1 2", "0-3,7" -- as a mask) */
static unsigned long long ca_list(const char *s) {
	unsigned long long m = 0;
	while (*s) {
		char *e;
		long a, b;
		while (*s && (*s < '0' || *s > '9')) s++;
		if (!*s) break;
		a = b = strtol(s, &e, 10);
		s = e;
		if (*s == '-') { b = strtol(s + 1, &e, 10); s = e; }
		for (; a <= b && a < 64; a++) if (a >= 0) m |= 1ull << a;
	}
	return m;
}
static void ca_freqs(void) {
	int i;
	for (ca_n = 0; ca_n < 64; ca_n++) {
		char buf[128];
		FILE *f;
		snprintf(buf, sizeof buf, CA_SYSFS "/cpu%d/cpufreq/cpuinfo_max_freq", ca_n);
		if (!(f = fopen(buf, "r"))) break;
		if (fscanf(f, "%ld", &ca_mx[ca_n]) != 1) ca_mx[ca_n] = 0;
		fclose(f);
		ca_cap[ca_n] = -1;
		snprintf(buf, sizeof buf, CA_SYSFS "/cpu%d/cpu_capacity", ca_n);
		if ((f = fopen(buf, "r"))) { if (fscanf(f, "%ld", &ca_cap[ca_n]) != 1) ca_cap[ca_n] = -1; fclose(f); }
	}
	/* (2026-12-22: the clock domains -- the cores one cpufreq policy clocks together. The Snapdragon 8 Elite's two Oryon
	 * prime cores (6-7) are ONE policy: whatever runs on core 6 runs at the main core's clock and shares its L2. Without
	 * related_cpus: a run of cores of one top clock.) */
	for (i = 0; i < ca_n; i++) {
		char buf[128], l[256];
		FILE *f;
		unsigned long long m = 0;
		snprintf(buf, sizeof buf, CA_SYSFS "/cpu%d/cpufreq/related_cpus", i);
		if ((f = fopen(buf, "r"))) { if (fgets(l, sizeof l, f)) m = ca_list(l); fclose(f); }
		m &= ca_all();
		if (m >> i & 1) ca_dom[i] = __builtin_ctzll(m);
		else ca_dom[i] = i > 0 && ca_mx[i - 1] == ca_mx[i] ? ca_dom[i - 1] : i;
	}
}
/* (the cores of core c's clock domain) */
static unsigned long long ca_domain(int c) {
	unsigned long long m = 0;
	int i;
	for (i = 0; i < ca_n; i++) if (ca_dom[i] == ca_dom[c]) m |= 1ull << i;
	return m;
}
/* (the SoC, for the log: ro.soc.manufacturer / ro.soc.model, Android 12+ -- e.g. QTI SM8750 = the Snapdragon 8 Elite) */
static void ca_soc(char *out, size_t n) {
	char a[PROP_VALUE_MAX] = "", b[PROP_VALUE_MAX] = "";
	__system_property_get("ro.soc.manufacturer", a);
	__system_property_get("ro.soc.model", b);
	if (!b[0]) __system_property_get("ro.board.platform", b);
	snprintf(out, n, "%s%s%s", a, a[0] && b[0] ? " " : "", b[0] ? b : a[0] ? "" : "unknown");
}
/* (one line: the domains, their top clocks and capacities, the SoC) */
static void ca_topology_log(void) {
	char soc[2 * PROP_VALUE_MAX + 2], line[1024];
	size_t o = 0;
	int i, nd = 0;
	unsigned long long done = 0;
	ca_soc(soc, sizeof soc);
	line[0] = 0;
	for (i = 0; i < ca_n && o < sizeof line - 64; i++) {
		unsigned long long d;
		int lo, hi;
		if (done >> i & 1) continue;
		d = ca_domain(i);
		done |= d;
		lo = __builtin_ctzll(d);
		hi = 63 - __builtin_clzll(d);
		if (lo == hi) o += (size_t)snprintf(line + o, sizeof line - o, "%s%d %ld MHz", nd++ ? ", " : "", lo, ca_mx[i] / 1000);
		else o += (size_t)snprintf(line + o, sizeof line - o, "%s%d%s%d %ld MHz", nd++ ? ", " : "", lo, ca_count(d) == hi - lo + 1 ? "-" : "..", hi, ca_mx[i] / 1000);
		if (ca_cap[i] > 0) o += (size_t)snprintf(line + o, sizeof line - o, " (capacity %ld)", ca_cap[i]);
	}
	fprintf(stderr, "xrc: android: cores: %d in %d clock domain%s: %s; SoC %s\n", ca_n, nd, nd == 1 ? "" : "s", line, soc);
}
/* the n fastest cores of m (by top clock; of a clock, the last first), as a mask */
static unsigned long long ca_pick(unsigned long long m, int n) {
	unsigned long long out = 0;
	while (n-- > 0) {
		long best = -1;
		int c = -1, i;
		for (i = 0; i < ca_n; i++) if ((m >> i & 1) && !(out >> i & 1) && ca_mx[i] >= best) { best = ca_mx[i]; c = i; }
		if (c < 0) break;
		out |= 1ull << c;
	}
	return out;
}
/* a set from the cfg (hex; k, else its older name k2): 1 when there is one */
static int ca_env(const char *k, const char *k2, unsigned long long *m) {
	const char *e = xrc_getenv(k);
	if (!e && k2) e = xrc_getenv(k2);
	if (!e) return 0;
	*m = strtoull(e, 0, 16) & ca_all();
	return 1;
}
/* XRC_CPU_LAYOUT (the launcher's Android "CPU Core Layout"; unset or "auto": per device, below):
 *   shared -- the game's threads on the main core with the main thread (the default on phones, 2026-12-09);
 *   spread -- the game's threads on the other cores (the default on gaming handhelds, 2026-12-14);
 *   pair   -- the game's threads on the core(s) sharing the main core's clock domain (the Snapdragon 8 Elite's other
 *             prime core: always at the main core's clock, the same L2), the helpers off that domain; no spin waits.
 *             A main core alone in its domain (most phones): shared;
 *   system -- no cores set at all (the system's choice for every thread; as XRC_CPU_MASK=0).
 * 2026-12-22 (Snapdragon 8 Elite players: slower than the 8 Gen 2 with the same options): shared and pair keep the main
 * core's clock-domain partners FREE of the helpers -- the file readers, the submit thread, the pipeline builders and
 * the system's threads. Before, the 8 Elite (no little cluster: every core in the set) had them on cores 0-6, the
 * main core's own prime partner 6 included: pipeline builders and driver threads at 4.3 GHz beside the main thread in
 * one L2 and one power budget, and 7 pipeline builders at once. Now cores 0-5 (6 builders): the shape the 8 Gen 2 has
 * (its X3 alone; the helpers on the middle cores). Topologies modelled (fake cpufreq trees, ~/scratch_agent36/cores):
 * 8 Gen 2 1+4+3, 8 Gen 3 1+3+2+2, 8 Elite 2+6, Exynos 2400 1+2+3+4, Exynos 2500, Dimensity 9300/9400, Tensor G2/G4,
 * SD845 4+4 -- unchanged everywhere but where the main core has a partner in its domain. */
static void ca_decide(void) {
	const char *e = xrc_getenv("XRC_CPU_MASK"), *lay = xrc_getenv("XRC_CPU_LAYOUT");
	unsigned long long set = 0, m, dom, sib, rest;
	long lo = -1, hi = -1;
	int i, own = 0, layout; /* 0 shared, 1 spread, 2 pair */
	const char *why;
	ca_on = 0;
	ca_main = ca_game = ca_bg = ca_side = 0;
	ca_freqs();
	ca_topology_log();
	for (i = 0; i < ca_n; i++) {
		if (lo < 0 || ca_mx[i] < lo) lo = ca_mx[i];
		if (ca_mx[i] > hi) hi = ca_mx[i];
	}
	if (lay && !strcmp(lay, "system")) { fprintf(stderr, "xrc: android: cores: the system's choice (XRC_CPU_LAYOUT=system)\n"); return; }
	own = ca_env("XRC_CPU_MAIN", 0, &m) | ca_env("XRC_CPU_GAME", "XRC_CPU_IO", &m) | ca_env("XRC_CPU_BG", "XRC_CPU_PIPE", &m) | ca_env("XRC_CPU_SIDE", 0, &m);
	if (e) {
		set = strtoull(e, 0, 16) & ca_all();
		if (!set) { fprintf(stderr, "xrc: android: cores: the system's choice (XRC_CPU_MASK=0)\n"); return; }
	} else if (ca_n < 2 || lo <= 0 || (lo == hi && !own)) {
		fprintf(stderr, "xrc: android: cores: %s (%d): the system's choice\n", ca_n < 2 || lo <= 0 ? "not known" : "all alike", ca_n);
		return;
	} else {
		for (i = 0; i < ca_n; i++) if (lo == hi || ca_mx[i] > lo) set |= 1ull << i; /* (not the slowest cluster -- */
		if (ca_count(set) < 3) set = ca_all(); /* (-- unless that leaves too few: all big cores, as the Snapdragon 8 Elite's) */
	}
	if (!ca_env("XRC_CPU_MAIN", 0, &ca_main)) ca_main = ca_pick(set, 1);
	/* (the main core's clock domain in the set, its partners there, and the set without the domain) */
	dom = ca_main ? ca_domain(__builtin_ctzll(ca_main)) & set : 0;
	sib = dom & ~ca_main;
	rest = set & ~dom & ~ca_main;
	/* (2026-12-09 #65: the game's other threads on every core of the set but the main thread's, the helpers on the same --
	 * on the S24 FE two cores for them gave 42 fps in the field (the main thread waiting 11-12 ms a frame for jobs
	 * whose threads queued behind spinning ones), all five 52-58 fps; the SD870 player's log: two too) */
	/* (shared, the default on phones; spread, the default on gaming handhelds -- 2026-12-14, WhiteRecomp #73: an AYN
	 * Odin 2 Portal Pro (Snapdragon 8 Gen 2) stuttered with v0.0.37's shared layout and ran smoothly with v0.0.36's
	 * spread one: a handheld's governor keeps its mid cores fast (a fan, a performance mode), so the game's threads
	 * there run beside the main thread instead of taking turns on its core. Phones -- the S24 FE's mid cores parked at
	 * 672 MHz -- keep shared: 38 -> 60 fps there.) */
	if (lay && !strcmp(lay, "spread")) layout = 1, why = " (XRC_CPU_LAYOUT)";
	else if (lay && !strcmp(lay, "shared")) layout = 0, why = " (XRC_CPU_LAYOUT)";
	else if (lay && !strcmp(lay, "pair")) layout = 2, why = " (XRC_CPU_LAYOUT)";
	else {
		if (lay && *lay && strcmp(lay, "auto")) fprintf(stderr, "xrc: android: XRC_CPU_LAYOUT=%s not known (auto, shared, spread, pair, system): auto\n", lay);
		layout = rum_handheld() ? 1 : 0;
		why = layout ? " (auto: a gaming handheld)" : " (auto: a phone)";
	}
	if (layout == 2 && !sib) { layout = 0; why = " (pair asked, but no core shares the main core's clock: shared)"; }
	fprintf(stderr, "xrc: android: cores: the %s layout%s\n", layout == 1 ? "spread" : layout == 2 ? "pair" : "shared", why);
	if (!ca_env("XRC_CPU_GAME", "XRC_CPU_IO", &ca_game)) ca_game = layout == 0 ? ca_main : layout == 2 ? sib : set & ~ca_main;
	/* (shared / pair: the helpers off the main core's domain when the set has other cores; spread: as v0.0.36) */
	if (!ca_env("XRC_CPU_SIDE", 0, &ca_side)) ca_side = layout == 1 ? ca_game : rest ? rest : set & ~ca_main & ~ca_game;
	if (!ca_env("XRC_CPU_BG", "XRC_CPU_PIPE", &ca_bg)) ca_bg = layout == 1 ? ca_game : ca_side;
	if (layout != 1 && sib && rest) fprintf(stderr, "xrc: android: cores: %llx share%s the main core's clock domain: kept free of the helpers\n", sib, ca_count(sib) == 1 ? "s" : "");
	/* (too few cores for every set: the slower roles share the next one up) */
	if (!ca_game) ca_game = ca_bg ? ca_bg : ca_main;
	if (!ca_bg) ca_bg = ca_game;
	if (!ca_side) ca_side = ca_game;
	if (!ca_main) ca_main = ca_game;
	if (!ca_main) { fprintf(stderr, "xrc: android: cores: none usable: the system's choice\n"); return; }
	ca_on = 1;
	if ((ca_game & ca_main) || layout == 2) { /* (the game's threads on the main core: no spin waits, even the cfg's -- a
		 * thread spinning there holds off the very thread it waits for, on the same core, until the scheduler's next
		 * tick; pair: a spin on the partner core burns the prime domain's power budget, which the main core runs on) */
		static const char *const sp[] = {"XRC_WAIT_SPIN_US", "XRC_WAIT_SPIN_BG_US", "XRC_SPIN", "XRC_SPIN_BG"};
		for (i = 0; i < 4; i++) {
			const char *v = xrc_getenv(sp[i]);
			if (v && strcmp(v, "0")) fprintf(stderr, "xrc: android: %s=%s not taken: the %s layout (XRC_CPU_LAYOUT=spread: spins)\n", sp[i], v, layout == 2 ? "pair" : "shared");
			xrc_setenv(sp[i], "0", 1);
		}
	}
	fprintf(stderr, "xrc: android: cores: the main thread on %llx, the game's other threads on %llx, the file readers and the "
	        "submit thread on %llx, the helpers and the system's threads on %llx (%d pipeline builder%s)%s\n",
	        ca_main, ca_game, ca_side, ca_bg, ca_count(ca_bg), ca_count(ca_bg) == 1 ? "" : "s", (ca_game & ca_main) || layout == 2 ? "; no spin waits" : "");
}
static void ca_early(void) {
	pthread_mutex_lock(&ca_m);
	if (ca_on < 0) ca_decide();
	pthread_mutex_unlock(&ca_m);
}
static int ca_free; /* (1: every thread may run on every core for now -- the frame rate's watch, rc_step) */
static unsigned long long ca_mask(int role) { return ca_free ? ca_all() : role == CR_MAIN ? ca_main : role == CR_BG ? ca_bg : role == CR_SIDE ? ca_side : ca_game; }
/* (under ca_m) a thread's role: taken (the table), else the main thread, a guest thread (the game's), or the system's */
static int ca_role_of(int32_t tid) {
	int k;
	for (k = 0; k < ca_nrole; k++) if (ca_role[k].tid == tid) return ca_role[k].role;
	return tid == ph_main ? CR_MAIN : xrc_thread_is_guest_ktid((int)tid) ? CR_GAME : CR_BG;
}
static void ca_set_locked(int32_t tid, int role) {
	unsigned long long m;
	if (ca_on < 0) ca_decide();
	if (ca_on <= 0 || !(m = ca_mask(role))) return;
	if (syscall(__NR_sched_setaffinity, (pid_t)tid, sizeof m, &m) != 0) {
		static int said;
		if (said++ < 4) fprintf(stderr, "xrc: android: thread %d: cores %llx refused (%s)\n", (int)tid, m, strerror(errno));
	}
}
static void ca_apply(int32_t tid) {
	pthread_mutex_lock(&ca_m);
	ca_set_locked(tid, ca_role_of(tid));
	pthread_mutex_unlock(&ca_m);
}
/* the calling thread takes a role: to its cores, and kept there (ph_busy's later look reads the table). A slot of a
 * thread that has ended is reused (thread ids are). */
static void ca_take(int role, const char *what) {
	int32_t tid = (int32_t)gettid();
	int k, slot = -1;
	static int said[4];
	pthread_mutex_lock(&ca_m);
	for (k = 0; k < ca_nrole && slot < 0; k++) if (ca_role[k].tid == tid) slot = k;
	if (slot < 0 && ca_nrole < CA_ROLES) slot = ca_nrole++;
	for (k = 0; k < ca_nrole && slot < 0; k++) {
		char p[64];
		struct stat st;
		snprintf(p, sizeof p, "/proc/self/task/%d", (int)ca_role[k].tid);
		if (stat(p, &st) != 0) slot = k;
	}
	if (slot >= 0) { ca_role[slot].tid = tid; ca_role[slot].role = role; }
	ca_set_locked(tid, role);
	if (said[role]++ < 6 && ca_on > 0) fprintf(stderr, "xrc: android: thread %d (%s) on cores %llx\n", (int)tid, what, ca_mask(role));
	pthread_mutex_unlock(&ca_m);
}
void xrc_android_nice(int nice, const char *what) {
	static int said_[3];
	int *said = &said_[nice < -10 ? 2 : nice < 0];
	errno = 0;
	if (setpriority(PRIO_PROCESS, 0, nice) != 0) { if ((*said)++ < 4) fprintf(stderr, "xrc: android: %s: nice %d refused (%s)\n", what, nice, strerror(errno)); }
	else if ((*said)++ < 4) fprintf(stderr, "xrc: android: %s at nice %d\n", what, nice);
}
void xrc_android_main_thread(void) {
	ph_main = (int32_t)gettid();
	ca_take(CR_MAIN, "the game's main thread");
	xrc_android_nice(-10, "the game's main thread");
}
void xrc_android_game_thread(const char *what) {
	/* (the submit thread and the render thread -- vk_d3d9.c / vk_cs.h -- work beside the GIL: CR_SIDE) */
	ca_take(strstr(what, "submit") || strstr(what, "render") ? CR_SIDE : CR_GAME, what);
	xrc_android_nice(-10, what);
}
void xrc_android_io_thread(void) { ca_take(CR_SIDE, "reads files"); }
void xrc_android_bg_thread(const char *what) { ca_take(CR_BG, what); }
void xrc_android_pipe_thread(void) { ca_take(CR_BG, "pipeline builder"); }
/* AAudio's callback thread (host_audio.c aa_cb, its first call): it only copies from the mixer's ring and never takes the
 * GIL -- with the helpers, off the main and game cores (on the main thread's core it ran late: the sound cut out) */
void xrc_android_audio_thread(void) { ca_take(CR_BG, "audio callback"); }
/* the pipeline builders: one per background core (16 at most); without core sets, all the cores but one */
int xrc_android_bg_cores(void) {
	int n;
	pthread_mutex_lock(&ca_m);
	if (ca_on < 0) ca_decide();
	n = ca_on > 0 ? ca_count(ca_bg) : (int)sysconf(_SC_NPROCESSORS_ONLN) - 1;
	pthread_mutex_unlock(&ca_m);
	return n < 1 ? 1 : n > 16 ? 16 : n;
}
int xrc_android_pipe_cores(void) { return xrc_android_bg_cores(); }
#ifdef XRC_ONE_CORE
/* -DXRC_ONE_CORE=N (a build flag, never the launcher's): every thread of the game on core N alone (-1: the fastest core,
 * the last of the highest top clock) -- the threads already there now, the rest as they start; no submit thread, no
 * spin waits (on one core a spin only holds back the thread it waits for) */
static void one_core_start(void) {
	int core = XRC_ONE_CORE, n;
	DIR *d;
	struct dirent *e;
	pthread_mutex_lock(&ca_m);
	ca_freqs();
	if (core < 0) core = __builtin_ctzll(ca_pick(ca_all(), 1) | 1ull << 63);
	if (core >= 63) core = 0;
	ca_main = ca_game = ca_bg = ca_side = 1ull << core;
	ca_on = 1;
	n = 0;
	if ((d = opendir("/proc/self/task"))) {
		while ((e = readdir(d))) {
			int tid = atoi(e->d_name);
			if (tid > 0 && syscall(__NR_sched_setaffinity, (pid_t)tid, sizeof ca_main, &ca_main) == 0) n++;
		}
		closedir(d);
	}
	xrc_setenv("XRC_VK_NO_SUBMIT_THREAD", "1", 1);
	xrc_setenv("XRC_SPIN", "0", 1);
	xrc_setenv("XRC_SPIN_BG", "0", 1);
	xrc_setenv("XRC_WAIT_SPIN_US", "0", 1);
	xrc_setenv("XRC_WAIT_SPIN_BG_US", "0", 1);
	fprintf(stderr, "xrc: android: XRC_ONE_CORE: the game's threads on core %d (%d now); no submit thread, no spin waits\n", core, n);
	pthread_mutex_unlock(&ca_m);
}
#endif
typedef struct APerformanceHintManager APHM;
typedef struct APerformanceHintSession APHS;
static APHM *(*ph_get)(void);
static APHS *(*ph_create)(APHM *, const int32_t *, size_t, int64_t);
static int (*ph_report)(APHS *, int64_t);
static int (*ph_threads)(APHS *, const int32_t *, size_t); /* (Android 14+) */
static void (*ph_close)(APHS *);
static APHS *ph_s;
static int ph_state; /* 0 not tried, 1 on, -1 off */
static long long ph_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (long long)t.tv_sec * 1000000000ll + t.tv_nsec; }
#define PH_MAXT 32
static struct { int32_t tid; unsigned long long cpu; } ph_seen[256];
static int ph_nseen;
/* the threads that used more than 3% of a core since the last look (and the main thread) */
static int ph_busy(int32_t *out, double secs) {
	DIR *d = opendir("/proc/self/task");
	struct dirent *e;
	int n = 0, k;
	out[n++] = ph_main;
	if (!d) return n;
	while ((e = readdir(d))) {
		char p[64], buf[512], *s;
		int32_t tid = (int32_t)atoi(e->d_name);
		unsigned long long ut = 0, st = 0, cpu, was = 0;
		FILE *f;
		if (tid <= 0) continue;
		snprintf(p, sizeof p, "/proc/self/task/%d/stat", (int)tid);
		if (!(f = fopen(p, "r"))) continue;
		buf[0] = 0;
		if (!fgets(buf, sizeof buf, f)) buf[0] = 0;
		fclose(f);
		if (!(s = strrchr(buf, ')')) || sscanf(s + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &ut, &st) != 2) continue;
		cpu = ut + st; /* (clock ticks: 100 a second) */
		if (tid == ph_main && ca_on > 0) { /* (2026-12-22: where the main thread last ran -- field 39 -- outside its cores =
			 * the system overrode the affinity (a core paused / isolated by the vendor's core control): said in the log) */
			static int said;
			const char *q = s + 2;
			int fld = 3, c;
			while (*q && fld < 39) { if (*q++ == ' ') fld++; }
			if (fld == 39 && (c = atoi(q)) >= 0 && c < 64 && !(ca_main >> c & 1) && said < 3) {
				said++;
				fprintf(stderr, "xrc: android: cores: the main thread was on core %d, outside its cores %llx (the system moved it: a paused or isolated core?)\n", c, ca_main);
			}
		}
		for (k = 0; k < ph_nseen && ph_seen[k].tid != tid; k++) {}
		if (k < ph_nseen) was = ph_seen[k].cpu;
		else if (ph_nseen < 256) { k = ph_nseen++; ph_seen[k].tid = tid; was = cpu; ca_apply(tid); } /* (a thread seen first: to its role's cores) */
		else continue;
		ph_seen[k].cpu = cpu;
		if (tid != ph_main && n < PH_MAXT && (double)(cpu - was) > secs * 100.0 * 0.03) out[n++] = tid;
	}
	closedir(d);
	return n;
}
/* each presented frame (vk_d3d9.c be_present, the main thread): the frame's work = its time minus the frame limiter's
 * blocked wait -- the loading its idle callback does in the wait counts as work (it is what is starved) */
/* every 30 s, a line in the log: the frames, the worst one, the main thread's share of its core and that core's clock
 * now (of its top) -- slow phones' reports (WhiteRecomp #65: ~10 fps, the GPU at 12%, no performance hint session):
 * a core at a low clock, or the main thread waiting on something. XRC_FRAME_STATS=0: none. */
/* (the clock of core c now, kHz; -1: unknown) */
static long fs_khz(int c) {
	char p[96];
	long v = -1;
	FILE *f;
	snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq", c);
	if ((f = fopen(p, "r"))) { if (fscanf(f, "%ld", &v) != 1) v = -1; fclose(f); }
	return v;
}
/* (2026-12-09: the line also has the frame times' median and 99th percentile, the frames over 20 ms (a 60 Hz refresh
 * missed) and over 34 ms (two), the main core's AVERAGE clock (sampled 4 times a second: one reading said little, the
 * governor moves it every few ms) and each cluster's average clock -- for the next Android reports. XRC_FRAME_STATS_S=N:
 * every N s instead of 30.) */
#define FS_CL 8
static void fs_frame(long long t) {
	static long long t0, prev, worst, period, t_smp, t_first;
	static unsigned n, lines, hist[101], late20, late34;
	static unsigned long long cpu0;
	static int on = -1, ncl, cl_core[FS_CL], cl_last[FS_CL];
	static double main_khz, cl_khz[FS_CL];
	static long cap_min; /* (the main core's lowest clock limit seen: a thermal cap below its top) */
	static unsigned main_n, cl_n;
	if (on < 0) {
		const char *e = xrc_getenv("XRC_FRAME_STATS"), *p = xrc_getenv("XRC_FRAME_STATS_S");
		on = !(e && *e == '0');
		period = (p && atoi(p) > 0 ? atoi(p) : 30) * 1000000000ll;
		{ /* (the clusters: cores in a row of one top clock) */
			long last = -2;
			int c;
			for (c = 0; c < 64 && ncl < FS_CL; c++) {
				char q[96];
				long mx = -1;
				FILE *f;
				snprintf(q, sizeof q, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", c);
				if (!(f = fopen(q, "r"))) break;
				if (fscanf(f, "%ld", &mx) != 1) mx = -1;
				fclose(f);
				if (mx != last) { if (ncl) cl_last[ncl - 1] = c - 1; cl_core[ncl++] = c; last = mx; }
				cl_last[ncl - 1] = c;
			}
		}
	}
	if (!on) return;
	if (prev) {
		long long d = t - prev;
		int ms = (int)(d / 1000000);
		if (d > worst) worst = d;
		hist[ms > 100 ? 100 : ms]++;
		if (d > 20000000ll) late20++;
		if (d > 34000000ll) late34++;
	}
	prev = t;
	n++;
	if (!t0) t0 = t_first = t;
	if (t - t_smp >= 250000000ll) { /* (the clocks, 4 times a second) */
		unsigned uc = 0;
		int k;
		long v;
		t_smp = t;
		if (syscall(SYS_getcpu, &uc, (void *)0, (void *)0) == 0 && (v = fs_khz((int)uc)) > 0) {
			char q[96];
			FILE *f;
			long cap = -1;
			main_khz += (double)v; main_n++;
			snprintf(q, sizeof q, "/sys/devices/system/cpu/cpu%u/cpufreq/scaling_max_freq", uc);
			if ((f = fopen(q, "r"))) { if (fscanf(f, "%ld", &cap) != 1) cap = -1; fclose(f); }
			if (cap > 0 && (cap_min <= 0 || cap < cap_min)) cap_min = cap;
		}
		for (k = 0; k < ncl; k++) cl_khz[k] += (double)((v = fs_khz(cl_core[k])) > 0 ? v : 0);
		cl_n++;
	}
	if (t - t0 >= period) {
		char p[96], buf[512], *s;
		unsigned long long ut = 0, st = 0, cpu = 0;
		long cur = -1, top = -1;
		unsigned ucore = 0, acc = 0, p50 = 0, p99 = 0, tot = 0;
		int core = syscall(SYS_getcpu, &ucore, (void *)0, (void *)0) == 0 ? (int)ucore : -1; /* (sched_getcpu needs _GNU_SOURCE first) */
		int k;
		FILE *f;
		snprintf(p, sizeof p, "/proc/self/task/%d/stat", (int)gettid());
		if ((f = fopen(p, "r"))) {
			buf[0] = 0;
			if (fgets(buf, sizeof buf, f) && (s = strrchr(buf, ')')) &&
			    sscanf(s + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &ut, &st) == 2) cpu = ut + st;
			fclose(f);
		}
		if (core >= 0) {
			cur = fs_khz(core);
			snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", core);
			if ((f = fopen(p, "r"))) { if (fscanf(f, "%ld", &top) != 1) top = -1; fclose(f); }
		}
		for (k = 0; k <= 100; k++) tot += hist[k];
		for (k = 0; k <= 100; k++) {
			acc += hist[k];
			if (!p50 && acc * 2 >= tot) p50 = (unsigned)k + 1;
			if (!p99 && acc * 100 >= tot * 99) p99 = (unsigned)k + 1;
		}
		if (lines++ < 240) {
			double secs = (double)(t - t0) / 1e9;
			fprintf(stderr, "xrc: android: the last %.0f s: %u frames (%.1f fps, the worst %.1f ms); the main thread busy %.0f%% of core %d",
			        secs, n, n / secs, worst / 1e6, cpu0 && cpu ? (double)(cpu - cpu0) / secs : -1.0, core);
			if (cur > 0) fprintf(stderr, ", at %ld MHz (top %ld)", cur / 1000, top > 0 ? top / 1000 : -1);
			fprintf(stderr, "; frames: median <%u ms, 99%% <%u ms, %u over 20 ms, %u over 34 ms", p50, p99, late20, late34);
			if (main_n) fprintf(stderr, "; the main thread's core averaged %.0f MHz", main_khz / main_n / 1000.0);
			if (cap_min > 0 && top > 0 && cap_min < top) fprintf(stderr, " (capped at %ld MHz: heat or power saving)", cap_min / 1000);
			if (cl_n && ncl > 1) {
				fprintf(stderr, "; clusters averaged");
				for (k = 0; k < ncl; k++) fprintf(stderr, " %d-%d %.0f", cl_core[k], cl_last[k], cl_khz[k] / cl_n / 1000.0);
				fprintf(stderr, " MHz");
			}
			fprintf(stderr, "; hint session %s; at %.0f s\n", ph_state > 0 ? "on" : "off", (double)(t - t_first) / 1e9);
		}
		t0 = t; n = 0; worst = 0; cpu0 = cpu;
		memset(hist, 0, sizeof hist); late20 = late34 = 0;
		main_khz = 0; main_n = 0; cl_n = 0; cap_min = 0;
		for (k = 0; k < ncl; k++) cl_khz[k] = 0;
	}
}
static void rc_frame(long long t);
void xrc_android_frame(void) {
	extern unsigned long long xrc_frame_block_us __attribute__((weak));
	static long long t_last, t_threads, period;
	static unsigned long long w_last;
	long long t = ph_ns();
	unsigned long long w = &xrc_frame_block_us ? xrc_frame_block_us : 0;
	fs_frame(t);
	rc_frame(t);
	if (ph_state < 0) { /* (no hint session: the cores still, every 2 s) */
		static long long t_scan;
		if (t - t_scan > 2000000000ll) { int32_t tids[PH_MAXT]; if (!ph_main) ph_main = (int32_t)gettid(); t_scan = t; ph_busy(tids, 2); }
		return;
	}
	if (!ph_state) {
		void *lib = dlopen("libandroid.so", RTLD_NOW);
		const char *off = xrc_getenv("XRC_PERF_HINT");
		int32_t tids[PH_MAXT];
		APHM *m;
		ph_state = -1;
		if (off && !atoi(off)) { fprintf(stderr, "xrc: android: performance hint off (XRC_PERF_HINT=0)\n"); return; }
		if (lib) {
			ph_get = (APHM * (*)(void)) dlsym(lib, "APerformanceHint_getManager");
			ph_create = (APHS * (*)(APHM *, const int32_t *, size_t, int64_t)) dlsym(lib, "APerformanceHint_createSession");
			ph_report = (int (*)(APHS *, int64_t))dlsym(lib, "APerformanceHint_reportActualWorkDuration");
			ph_threads = (int (*)(APHS *, const int32_t *, size_t))dlsym(lib, "APerformanceHint_setThreads");
			ph_close = (void (*)(APHS *))dlsym(lib, "APerformanceHint_closeSession");
		}
		if (!ph_get || !ph_create || !ph_report || !(m = ph_get())) { fprintf(stderr, "xrc: android: no performance hint API (Android 13+)\n"); return; }
#ifdef XRC_FRAME_LIMIT
		period = 1000000000ll / xrc_frame_limit();
#else
		period = 1000000000ll / 60;
#endif
		{ /* XRC_PERF_HINT_TARGET=pct: the target this share of the frame period (tests: headroom) */
			const char *tp = xrc_getenv("XRC_PERF_HINT_TARGET");
			if (tp && atoi(tp) >= 20 && atoi(tp) <= 200) period = period * atoi(tp) / 100;
		}
		ph_main = (int32_t)gettid();
		{
			int n = ph_busy(tids, 1);
			if (!(ph_s = ph_create(m, tids, (size_t)n, period))) { fprintf(stderr, "xrc: android: performance hint session not made\n"); return; }
			fprintf(stderr, "xrc: android: performance hint session: target %.1f ms, %d threads\n", period / 1e6, n);
		}
		ph_state = 1;
		t_last = t_threads = t; w_last = w;
		return;
	}
	{
		long long work = (t - t_last) - (long long)(w - w_last) * 1000ll;
		/* (no idle at all -- blocked under 1 ms: the loading fills whatever time the frame has, so its "work" is the
		 * target at any clock; reported over it, or the system sees a frame on time and never speeds anything up) */
		if (w - w_last < 1000 && work < period * 3 / 2) work = period * 3 / 2;
		if (work < 100000) work = 100000;
		ph_report(ph_s, work);
	}
	t_last = t; w_last = w;
	if (t - t_threads > 2000000000ll) { /* (the busy threads again) */
		int32_t tids[PH_MAXT];
		int n = ph_busy(tids, (double)(t - t_threads) / 1e9);
		static int said;
		t_threads = t;
		if (ph_threads) ph_threads(ph_s, tids, (size_t)n);
		else if (ph_close) { /* (Android 13: a new session for the new set) */
			APHS *s = ph_create(ph_get(), tids, (size_t)n, period);
			if (s) { ph_close(ph_s); ph_s = s; }
		}
		if (said++ < 3) fprintf(stderr, "xrc: android: performance hint: %d threads\n", n);
	}
}

/* ---- the frame rate's watch (2026-12-24, WhiteRecomp #94: a Xiaomi Mi 9 -- Snapdragon 855, Android 11 -- dropped after a movie or
 * a menu and stayed slow until the home screen and back; a Huawei P30 did not) ----
 * What that round trip changes: the window's swap chain is made again, and on the kernels of those years moving the
 * process between the system's core groups resets every thread's cores (sched_setaffinity's) to all of them. So when the
 * frames stay slow (under 3/4 of what they lately were, for 8 s), the game does the same by itself and measures: first
 * the other core layout -- all cores for every thread, or, where the system had taken our layout away, ours again -- and,
 * no better, the first layout back and a new swap chain. What helps (15% more frames) stays. A scene that is
 * just heavier costs one such try: then not again for 1, 2, 4 .. 16 minutes. On by itself on an Adreno 640 (the Snapdragon
 * 855's GPU, the only one the slowdown was reported from: 2026-12-29), elsewhere with XRC_FPS_WATCH=1; =0: never. (It has
 * not been seen running on such a phone yet.) */
enum { RC_NONE, RC_TOGGLE, RC_BACK, RC_BACK_SWAP, RC_SWAP, RC_KEPT, RC_SWAP_KEPT, RC_GIVEUP };
typedef struct { double best, base, sum, next, gap; int low, state, win, swaps; } RcWatch;
/* a 2 s window's frame rate f at time t (s); layouts: there are two to choose from */
static int rc_step(RcWatch *w, double t, double f, int layouts) {
	if (w->gap <= 0) w->gap = 60;
	if (!w->state) {
		w->best *= 0.998;
		if (f > w->best) w->best = f;
		if (f >= 0.75 * w->best) { w->low = 0; w->sum = 0; return RC_NONE; }
		w->low++; w->sum += f;
		if (w->low < 4 || t < w->next) { if (w->low >= 4) { w->low = 0; w->sum = 0; } return RC_NONE; }
		w->base = w->sum / w->low;
		w->sum = 0; w->win = 0;
		if (!layouts && w->swaps >= 3) { w->low = 0; w->next = t + 960; return RC_NONE; }
		w->state = layouts ? 1 : 2;
		if (!layouts) w->swaps++;
		return layouts ? RC_TOGGLE : RC_SWAP;
	}
	if (++w->win < 2) return RC_NONE; /* (the first window after a change: not counted) */
	w->sum += f;
	if (w->win < 3) return RC_NONE;
	f = w->sum / 2; w->sum = 0; w->win = 0; w->low = 0;
	if (f >= w->base * 1.15) { /* (helped) */
		int s = w->state;
		w->state = 0; w->gap = 60; w->next = t + 60;
		return s == 1 ? RC_KEPT : RC_SWAP_KEPT;
	}
	if (w->state == 1 && w->swaps < 3) { w->state = 2; w->swaps++; return RC_BACK_SWAP; }
	{ int s = w->state; w->state = 0; w->best = f; w->next = t + w->gap; if (w->gap < 960) w->gap *= 2; return s == 1 ? RC_BACK : RC_GIVEUP; }
}
const char *xrc_vk_gpu_name(void); /* (vk_d3d9.c) */
void xrc_vk_swap_again(void); /* (vk_d3d9.c: the swap chain made again at the next Present) */
extern volatile unsigned long long xrc_movie_frame_us;
static void rc_cores(int all) { /* (every thread of the process to its cores, or to all) */
	DIR *d = opendir("/proc/self/task");
	struct dirent *e;
	if (!d) return;
	pthread_mutex_lock(&ca_m);
	ca_free = all;
	while ((e = readdir(d))) { int32_t tid = (int32_t)atoi(e->d_name); if (tid > 0) ca_set_locked(tid, ca_role_of(tid)); }
	pthread_mutex_unlock(&ca_m);
	closedir(d);
}
static void rc_frame(long long t) {
	static int on = -1, was_free;
	static long long t0;
	static unsigned n;
	static RcWatch w;
	double f;
	int a, lost = 0;
	if (on < 0) { const char *e = xrc_getenv("XRC_FPS_WATCH"); on = e && *e ? atoi(e) > 0 : strstr(xrc_vk_gpu_name(), "640") && strstr(xrc_vk_gpu_name(), "Adreno"); if (on) fprintf(stderr, "xrc: android: the frame rate is watched (%s)\n", xrc_vk_gpu_name()); }
	if (!on) return;
	if (!t0 || xrc_menu_is_open() || xrc_android_hidden() || __atomic_load_n(&xrc_movie_frame_us, __ATOMIC_ACQUIRE)) { t0 = t; n = 0; return; } /* (gameplay only) */
	n++;
	if (t - t0 < 2000000000ll) return;
	f = (double)n * 1e9 / (double)(t - t0);
	t0 = t; n = 0;
	if (ca_on > 0 && !ca_free) { /* (the main thread's cores still ours?) */
		static int said;
		unsigned long long m = 0;
		if (syscall(__NR_sched_getaffinity, 0, sizeof m, &m) > 0 && m != ca_main) {
			lost = 1;
			if (!said++) fprintf(stderr, "xrc: android: cores: the system set the main thread's cores to %llx (ours: %llx) -- left so while the frames are fast\n", m, ca_main);
		}
	}
	a = rc_step(&w, (double)t / 1e9, f, ca_on > 0);
	switch (a) {
	case RC_TOGGLE:
		was_free = ca_free || lost;
		fprintf(stderr, "xrc: android: slow for 8 s: %.1f fps (lately %.1f): trying %s\n", w.base, w.best, was_free ? "the game's core layout again" : "every core for every thread");
		rc_cores(!was_free);
		break;
	case RC_BACK: case RC_BACK_SWAP:
		rc_cores(was_free);
		fprintf(stderr, "xrc: android: no faster: the cores as before%s\n", a == RC_BACK_SWAP ? "; trying a new swap chain" : "");
		if (a == RC_BACK_SWAP) xrc_vk_swap_again();
		break;
	case RC_SWAP: fprintf(stderr, "xrc: android: slow for 8 s: %.1f fps (lately %.1f): trying a new swap chain\n", w.base, w.best); xrc_vk_swap_again(); break;
	case RC_KEPT: fprintf(stderr, "xrc: android: faster than %.1f fps now: kept (%s)\n", w.base, was_free ? "the game's core layout" : "every core for every thread"); break;
	case RC_SWAP_KEPT: fprintf(stderr, "xrc: android: faster than %.1f fps with the new swap chain\n", w.base); break;
	case RC_GIVEUP: fprintf(stderr, "xrc: android: no faster with a new swap chain either: the scene, or the system's clocks\n"); break;
	}
}

/* ---- the GPU driver: the system's, or Mesa's Turnip (2026-12-17) ----
 * XRC_VK_DRIVER=turnip (the launcher's Cross-Compile > GPU Driver: Turnip, into the APK's .cfg; the player's own .cfg
 * may say system to go back): Vulkan through Mesa's open driver for Qualcomm Adreno GPUs in place of the phone's own --
 * a driver often newer and fixed sooner than the phone's (old Adreno drivers: rendering faults, slow shader compiles).
 * The system's own Vulkan loader is kept (its swap chains are Android's), opened again through libadrenotools
 * (third_party/adrenotools: a private copy of /system/lib64/libvulkan.so whose driver lookup is sent to Turnip). The APK
 * carries the driver and the loader's three libraries in assets/turnip/; they are copied into the app's own files
 * folder (only there may the linker load an app's file, and an APK's lib/ folder is not unpacked: extractNativeLibs
 * false) -- again only when the APK's differ. Not an Adreno (no /dev/kgsl-3d0), the libraries missing, the loader
 * refused, or Turnip seeing no GPU (Adreno 5xx and older: not Turnip's): the system's driver, the reason in the log. */
#include <fcntl.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
static int tn_copy(AAssetManager *am, const char *name, const char *dir) {
	char path[600], tmp[620], buf[1 << 16];
	AAsset *as = AAssetManager_open(am, name, AASSET_MODE_STREAMING);
	off64_t len;
	struct stat st;
	int same = 0, n, fd;
	const char *base = strrchr(name, '/') ? strrchr(name, '/') + 1 : name;
	if (!as) return 0;
	len = AAsset_getLength64(as);
	snprintf(path, sizeof path, "%s%s", dir, base);
	if (stat(path, &st) == 0 && st.st_size == len) { /* (the same size: the same bytes?) */
		FILE *f = fopen(path, "rb");
		char fb[1 << 16];
		same = f != 0;
		while (same && (n = AAsset_read(as, buf, sizeof buf)) > 0) same = fread(fb, 1, (size_t)n, f) == (size_t)n && !memcmp(fb, buf, (size_t)n);
		if (f) fclose(f);
		if (same) { AAsset_close(as); return 1; }
		AAsset_close(as);
		if (!(as = AAssetManager_open(am, name, AASSET_MODE_STREAMING))) return 0;
	}
	snprintf(tmp, sizeof tmp, "%s.new", path);
	if ((fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0700)) < 0) { AAsset_close(as); return 0; }
	while ((n = AAsset_read(as, buf, sizeof buf)) > 0)
		if (write(fd, buf, (size_t)n) != n) { n = -1; break; }
	AAsset_close(as);
	if (close(fd) != 0 || n < 0 || rename(tmp, path) != 0) { unlink(tmp); return 0; }
	fprintf(stderr, "xrc: android: Turnip: %s copied out of the APK (%lld bytes)\n", base, (long long)len);
	return 1;
}
/* a file of the APK's assets, malloc'd, its size in *n (n 0: only whether it is there) -- vk_lsfg.h */
void *xrc_android_asset(const char *name, size_t *n) {
	static char there;
	AAsset *as = app && app->activity && app->activity->assetManager ? AAssetManager_open(app->activity->assetManager, name, AASSET_MODE_STREAMING) : 0;
	char *b = 0;
	off64_t len, at = 0;
	int k;
	if (n) *n = 0;
	if (!as) return 0;
	if (!n) { AAsset_close(as); return &there; }
	len = AAsset_getLength64(as);
	if (len > 0 && len < (64 << 20) && (b = (char *)malloc((size_t)len)) != 0) {
		while (at < len && (k = AAsset_read(as, b + at, (size_t)(len - at))) > 0) at += k;
		if (at != len) { free(b); b = 0; } else *n = (size_t)len;
	}
	AAsset_close(as);
	return b;
}
/* (Turnip's own instance: does it see a GPU -- the loader opened, the driver may still refuse the phone's) */
static int tn_gpus(void *lib) {
	PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
	PFN_vkCreateInstance ci;
	PFN_vkEnumeratePhysicalDevices epd;
	PFN_vkDestroyInstance di;
	PFN_vkGetPhysicalDeviceProperties gpp;
	VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
	VkInstanceCreateInfo ii = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
	VkInstance inst = 0;
	VkPhysicalDevice pd[4];
	uint32_t n = 4;
	if (!gipa || !(ci = (PFN_vkCreateInstance)gipa(0, "vkCreateInstance"))) return 0;
	ai.apiVersion = VK_API_VERSION_1_1;
	ii.pApplicationInfo = &ai;
	if (ci(&ii, 0, &inst) != VK_SUCCESS || !inst) return 0;
	epd = (PFN_vkEnumeratePhysicalDevices)gipa(inst, "vkEnumeratePhysicalDevices");
	di = (PFN_vkDestroyInstance)gipa(inst, "vkDestroyInstance");
	gpp = (PFN_vkGetPhysicalDeviceProperties)gipa(inst, "vkGetPhysicalDeviceProperties");
	if (!epd || epd(inst, &n, pd) < 0) n = 0;
	if (n && gpp) {
		VkPhysicalDeviceProperties p;
		gpp(pd[0], &p);
		fprintf(stderr, "xrc: android: Turnip: %s, driver %u.%u.%u\n", p.deviceName, VK_API_VERSION_MAJOR(p.driverVersion), VK_API_VERSION_MINOR(p.driverVersion), VK_API_VERSION_PATCH(p.driverVersion));
	}
	if (di) di(inst, 0);
	return (int)n;
}
void *xrc_android_vulkan_lib(void) {
	static const char *const files[] = {"turnip/libadrenotools.so", "turnip/libhook_impl.so", "turnip/libmain_hook.so", "turnip/libvulkan_freedreno.so"};
	typedef void *(*open_fn)(int, int, const char *, const char *, const char *, const char *, const char *, void **);
	const char *e = xrc_getenv("XRC_VK_DRIVER");
	char dir[512], p[600];
	void *at, *lib;
	open_fn op;
	unsigned k;
	if (!e || strcmp(e, "turnip")) return 0;
	if (access("/dev/kgsl-3d0", F_OK) != 0 && !xrc_tool_env("XRC_TURNIP_NO_KGSL_CHECK")) { /* (tools: the check skipped -- the copying and the fallbacks tried on an emulator) */ fprintf(stderr, "xrc: android: Turnip: not an Adreno GPU (no /dev/kgsl-3d0): the system's driver\n"); return 0; }
	if (!app || !app->activity || !app->activity->assetManager || !app->activity->internalDataPath) return 0;
	snprintf(dir, sizeof dir, "%s/turnip/", app->activity->internalDataPath);
	mkdir(dir, 0700);
	for (k = 0; k < sizeof files / sizeof files[0]; k++)
		if (!tn_copy(app->activity->assetManager, files[k], dir)) {
			fprintf(stderr, "xrc: android: Turnip: %s is not in the APK (or could not be copied): the system's driver\n", files[k]);
			return 0;
		}
	snprintf(p, sizeof p, "%slibadrenotools.so", dir);
	if (!(at = dlopen(p, RTLD_NOW | RTLD_LOCAL))) { fprintf(stderr, "xrc: android: Turnip: the loader would not load (%s): the system's driver\n", dlerror()); return 0; }
	if (!(op = (open_fn)dlsym(at, "adrenotools_open_libvulkan"))) { fprintf(stderr, "xrc: android: Turnip: the loader is incomplete: the system's driver\n"); return 0; }
	/* (1: ADRENOTOOLS_DRIVER_CUSTOM -- the driver by its name from dir; the hooks from dir too) */
	if (!(lib = op(RTLD_NOW | RTLD_LOCAL, 1, 0, dir, dir, "libvulkan_freedreno.so", 0, 0))) {
		fprintf(stderr, "xrc: android: Turnip: the system's Vulkan loader could not be redirected (this Android's linker): the system's driver\n");
		return 0;
	}
	if (tn_gpus(lib) <= 0) {
		fprintf(stderr, "xrc: android: Turnip sees no GPU here (an Adreno older than the 6xx, or a driver refused): the system's driver\n");
		return 0; /* (the private loader stays loaded, unused: closing a Vulkan loader is not safe) */
	}
	fprintf(stderr, "xrc: android: Vulkan through Mesa's Turnip driver (XRC_VK_DRIVER=system: the phone's own)\n");
	return lib;
}
#endif /* __ANDROID__ (the whole file: it is compiled on every system, empty elsewhere) */
