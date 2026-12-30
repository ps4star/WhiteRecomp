/* xrc_cocoa.c: the game's window on macOS -- AppKit itself (NSApplication, NSWindow, a CAMetalLayer-backed NSView for
 * MoltenVK's VK_EXT_metal_surface) and its events, read by the game's main thread (the process's first: Cocoa takes
 * windows and events only there) in vk_d3d9.c's pump_events.
 * Plain C over the Objective-C runtime: every framework is loaded at run time (dlopen), as Vulkan and SDL are, so the
 * game links as it always has. Each message goes through the runtime's dispatch cast to the method's exact C type
 * (objc_msgSend must never be called as a variadic function: on arm64 that passes the arguments elsewhere).
 * -DXRC_COCOA_EMU (Linux, tests only): the same code against GNUstep's AppKit on X11 (libgnustep-gui, the GCC runtime's
 * objc_msg_lookup in place of objc_msgSend; no CAMetalLayer -- vk_d3d9.c draws through an Xlib surface on its window).
 * Compiled on every system, empty but on macOS (and in that test). */
#if (defined(__APPLE__) && !defined(XRC_IOS)) || defined(XRC_COCOA_EMU) /* (iOS: xrc_ios.c) */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* (glibc: RTLD_DEFAULT -- the GNUstep test) */
#endif
#include <dlfcn.h>
#include "xrc_env.h" /* (the environment: xrc_getenv / xrc_setenv) */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "xrc_cocoa.h"
#ifndef RTLD_DEFAULT
#define RTLD_DEFAULT ((void *)0)
#endif

typedef void *id;
typedef void *SEL;
typedef void *Class;
typedef void (*IMP_)(void);
typedef struct { double x, y; } MPoint;
typedef struct { double w, h; } MSize;
typedef struct { MPoint o; MSize s; } MRect;

static Class (*p_getClass)(const char *);
static SEL (*p_sel)(const char *);
static Class (*p_allocClassPair)(Class, const char *, size_t);
static unsigned char (*p_addMethod)(Class, SEL, IMP_, const char *);
static void (*p_registerClassPair)(Class);
#ifdef XRC_COCOA_EMU
static IMP_ (*p_lookup)(id, SEL);
static void *(*p_GSCurrentServer)(void);
static IMP_ imp_of(id o, SEL s) { return p_lookup(o, s); }
static IMP_ imp_stret(id o, SEL s) { return p_lookup(o, s); }
#else
static IMP_ p_msgSend, p_msgSend_stret;
static IMP_ imp_of(id o, SEL s) { (void)o; (void)s; return p_msgSend; }
/* (x86-64: a method returning a struct in memory -- NSRect -- goes through objc_msgSend_stret; arm64 has no such) */
static IMP_ imp_stret(id o, SEL s) { (void)o; (void)s; return p_msgSend_stret ? p_msgSend_stret : p_msgSend; }
#endif
static int (*p_CGAssociateMouse)(int);         /* CGAssociateMouseAndMouseCursorPosition */
static int (*p_CGWarpMouse)(MPoint);           /* CGWarpMouseCursorPosition */
static id def_mode;                            /* NSDefaultRunLoopMode */

#define SELN(name) ({ static SEL s_; if (!s_) s_ = p_sel(name); s_; })
/* SEND(return type, (id, SEL, argument types...), receiver, "selector:", arguments...); SEND0 / SEND_RECT0: a selector
 * without arguments, (id, SEL). (Two macros, not __VA_OPT__: Apple clang 12 -- the newest on macOS 10.15 -- has no
 * __VA_OPT__ in C; and GNU's ", ## __VA_ARGS__" would stop a SEND inside another's arguments from expanding) */
#define SEND(R, ARGS, o, name, ...) ({ id o_ = (id)(o); SEL s_ = SELN(name); ((R(*) ARGS)imp_of(o_, s_))(o_, s_, __VA_ARGS__); })
#define SEND0(R, ARGS, o, name) ({ id o_ = (id)(o); SEL s_ = SELN(name); ((R(*) ARGS)imp_of(o_, s_))(o_, s_); })
#define SEND_RECT0(ARGS, o, name) ({ id o_ = (id)(o); SEL s_ = SELN(name); ((MRect(*) ARGS)imp_stret(o_, s_))(o_, s_); })
#define CLS(name) ({ static Class c_; if (!c_) c_ = p_getClass(name); c_; })
#define NEW(name) SEND0(id, (id, SEL), SEND0(id, (id, SEL), CLS(name), "alloc"), "init")

static int has(id o, const char *sel) { return o && SEND(signed char, (id, SEL, SEL), o, "respondsToSelector:", p_sel(sel)) != 0; }
static id nsstr(const char *s) { return SEND(id, (id, SEL, const char *), CLS("NSString"), "stringWithUTF8String:", s); }
static id pool_push(void) { return NEW("NSAutoreleasePool"); }
static void pool_pop(id p) { SEND0(void, (id, SEL), p, "drain"); }

/* an uncaught Objective-C exception (NSSetUncaughtExceptionHandler): its name, reason and call stack, on stderr (the log) */
static const char *utf8(id s) { return s ? SEND0(const char *, (id, SEL), s, "UTF8String") : 0; }
static void on_objc_exception(id ex) {
	const char *nm = ex ? utf8(SEND0(id, (id, SEL), ex, "name")) : 0, *rs = ex ? utf8(SEND0(id, (id, SEL), ex, "reason")) : 0;
	id st = ex ? SEND0(id, (id, SEL), ex, "callStackSymbols") : 0;
	const char *sd = st ? utf8(SEND0(id, (id, SEL), st, "description")) : 0;
	fprintf(stderr, "\n======== an uncaught Objective-C exception ========\nname: %s\nreason: %s\ncall stack:\n%s\n", nm ? nm : "?", rs ? rs : "?", sd ? sd : "?");
	fflush(stderr);
}

/* ---- the frameworks */
static void *sym(void *const *libs, int n, const char *name) {
	for (int k = 0; k < n; k++) {
		void *p = libs[k] ? dlsym(libs[k], name) : 0;
		if (p) return p;
	}
	return dlsym(RTLD_DEFAULT, name);
}
static int load(void) {
	static int state; /* 1 loaded, -1 failed */
	void *libs[6] = {0};
	if (state) return state > 0;
	state = -1;
#ifdef XRC_COCOA_EMU
	static const char *const paths[] = {"libobjc.so.4", "libgnustep-base.so.1.31", "libgnustep-gui.so.0.32", 0};
#else
	static const char *const paths[] = {"/usr/lib/libobjc.A.dylib", "/System/Library/Frameworks/Foundation.framework/Foundation",
	                                    "/System/Library/Frameworks/AppKit.framework/AppKit",
	                                    "/System/Library/Frameworks/QuartzCore.framework/QuartzCore",
	                                    "/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics", 0};
#endif
	int n = 0;
	for (; paths[n]; n++) {
		libs[n] = dlopen(paths[n], RTLD_NOW | RTLD_GLOBAL);
		if (!libs[n] && n < 3) { fprintf(stderr, "xrc: window: cannot load %s (%s)\n", paths[n], dlerror()); return 0; }
	}
	*(void **)&p_getClass = sym(libs, n, "objc_getClass");
	*(void **)&p_sel = sym(libs, n, "sel_registerName");
	*(void **)&p_allocClassPair = sym(libs, n, "objc_allocateClassPair");
	*(void **)&p_addMethod = sym(libs, n, "class_addMethod");
	*(void **)&p_registerClassPair = sym(libs, n, "objc_registerClassPair");
#ifdef XRC_COCOA_EMU
	*(void **)&p_lookup = sym(libs, n, "objc_msg_lookup");
	*(void **)&p_GSCurrentServer = sym(libs, n, "GSCurrentServer");
	{ /* (GNUstep's base wants the process's arguments before anything else) */
		static char *argv[] = {"WhiteRecomp", 0};
		extern char **environ;
		void (*init)(int, char **, char **);
		*(void **)&init = sym(libs, n, "GSInitializeProcess");
		if (init) init(1, argv, environ);
	}
	if (!p_lookup) { fprintf(stderr, "xrc: window: no objc_msg_lookup\n"); return 0; }
#else
	*(void **)&p_msgSend = sym(libs, n, "objc_msgSend");
#ifdef __x86_64__
	*(void **)&p_msgSend_stret = sym(libs, n, "objc_msgSend_stret");
#endif
	if (!p_msgSend) { fprintf(stderr, "xrc: window: no objc_msgSend\n"); return 0; }
#endif
	*(void **)&p_CGAssociateMouse = sym(libs, n, "CGAssociateMouseAndMouseCursorPosition");
	*(void **)&p_CGWarpMouse = sym(libs, n, "CGWarpMouseCursorPosition");
	if (!p_getClass || !p_sel || !p_allocClassPair || !p_addMethod || !p_registerClassPair) {
		fprintf(stderr, "xrc: window: the Objective-C runtime is incomplete\n");
		return 0;
	}
	{
		id *m = (id *)sym(libs, n, "NSDefaultRunLoopMode");
		def_mode = m ? *m : 0;
	}
	if (!def_mode || !CLS("NSApplication") || !CLS("NSWindow")) { fprintf(stderr, "xrc: window: AppKit is incomplete\n"); return 0; }
#ifndef XRC_COCOA_EMU
	{ /* an uncaught Objective-C exception: logged with its own call stack (the abort that follows: the crash report, xrc_rt.c) */
		void (*set_handler)(void (*)(id));
		*(void **)&set_handler = sym(libs, n, "NSSetUncaughtExceptionHandler");
		if (set_handler) set_handler(on_objc_exception);
	}
#endif
	state = 1;
	return 1;
}

/* ---- the events, queued: the delegates' (closing, focus) and the ones read */
static XrcMacEvent q[128];
static unsigned qh, qt;
static void push(XrcMacEvent e) { if (qt - qh < 128) q[qt++ % 128] = e; }
static void push3(int type, int a, int b) { XrcMacEvent e; memset(&e, 0, sizeof e); e.type = type; e.a = a; e.b = b; push(e); }

static id app, win, view, layer;
static int relative, layer_is_metal;

/* the delegates and the view: classes made at run time */
static signed char d_should_close(id self, SEL s, id sender) { (void)self; (void)s; (void)sender; push3(XRC_ME_CLOSE, 0, 0); return 0; }
static void d_became_key(id self, SEL s, id n) { (void)self; (void)s; (void)n; push3(XRC_ME_FOCUS, 1, 0); }
static void d_resigned_key(id self, SEL s, id n) { (void)self; (void)s; (void)n; push3(XRC_ME_FOCUS, 0, 0); }
static void scale_layer(void) {
	if (layer && win && has(win, "backingScaleFactor") && has(layer, "setContentsScale:"))
		SEND(void, (id, SEL, double), layer, "setContentsScale:", SEND0(double, (id, SEL), win, "backingScaleFactor"));
}
static void d_backing_changed(id self, SEL s, id n) { (void)self; (void)s; (void)n; scale_layer(); }
static unsigned long a_should_terminate(id self, SEL s, id sender) { (void)self; (void)s; (void)sender; push3(XRC_ME_CLOSE, 0, 0); return 0; /* NSTerminateCancel: the game ends itself */ }
static signed char a_no(id self, SEL s, id sender) { (void)self; (void)s; (void)sender; return 0; }
static id v_backing_layer(id self, SEL s) { (void)self; (void)s; return SEND0(id, (id, SEL), CLS("CAMetalLayer"), "layer"); }
static signed char v_yes(id self, SEL s) { (void)self; (void)s; return 1; }
static signed char v_yes1(id self, SEL s, id e) { (void)self; (void)s; (void)e; return 1; }
static void v_ignore(id self, SEL s, id e) { (void)self; (void)s; (void)e; } /* (keys: read from the queue, no beep) */

static Class make_class(const char *super, const char *name) {
	Class c = p_getClass(name);
	if (c) return 0; /* (made already) */
	return p_allocClassPair(p_getClass(super), name, 0);
}
#define METHOD(c, name, fn, types) p_addMethod(c, p_sel(name), (IMP_)(fn), types)

/* ---- keys: macOS's virtual key codes (Carbon's kVK_*) to USB HID usages, which are SDL's scancodes (as the Linux
 * window gives the game) */
#ifndef XRC_COCOA_EMU
static const unsigned char mac_keys[128] = {
	4, 22, 7, 9, 11, 10, 29, 27, 6, 25, 100, 5, 20, 26, 8, 21,           /* 0x00 a s d f h g z x c v (ISO §) b q w e r */
	28, 23, 30, 31, 32, 33, 35, 34, 46, 38, 36, 45, 37, 39, 48, 18,      /* 0x10 y t 1 2 3 4 6 5 = 9 7 - 8 0 ] o */
	24, 47, 12, 19, 40, 15, 13, 52, 14, 51, 49, 54, 56, 17, 16, 55,      /* 0x20 u [ i p return l j ' k ; \ , / n m . */
	43, 44, 53, 42, 88, 41, 231, 227, 225, 57, 226, 224, 229, 230, 228, 0, /* 0x30 tab space ` delete (enter) escape rcmd cmd shift caps option control rshift roption rcontrol fn */
	108, 99, 0, 85, 0, 87, 0, 83, 128, 129, 127, 84, 88, 0, 86, 109,     /* 0x40 f17 kp. - kp* - kp+ - clear vol+ vol- mute kp/ kpenter - kp- f18 */
	110, 103, 98, 89, 90, 91, 92, 93, 94, 95, 111, 96, 97, 137, 135, 133, /* 0x50 f19 kp= kp0..kp7 f20 kp8 kp9 yen ro kp, */
	62, 63, 64, 60, 65, 66, 145, 68, 144, 104, 107, 105, 0, 67, 101, 69, /* 0x60 f5 f6 f7 f3 f8 f9 eisu f11 kana f13 f16 f14 - f10 menu f12 */
	0, 106, 73, 74, 75, 76, 61, 77, 59, 78, 58, 80, 79, 81, 82, 0,       /* 0x70 - f15 help/insert home pgup fwd-delete f4 end f2 pgdn f1 left right down up - */
};
#else
/* (GNUstep on X11: the key code is X's -- Linux evdev + 8) */
static int emu_key(unsigned k) {
	static const unsigned char t[128] = {
		[9] = 41, [10] = 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 45, 46, 42, 43, 20, 26, 8, 21, 23, 28, 24, 12, 18, 19, 47, 48,
		40, 224, 4, 22, 7, 9, 10, 11, 13, 14, 15, 51, 52, 53, 225, 49, 29, 27, 6, 25, 5, 17, 16, 54, 55, 56, 229, 85, 226,
		44, 57, 58, 59, 60, 61, 62, 63, 64, 65, 66, 67, [95] = 68, 69, [105] = 228, [108] = 230, [110] = 74, 82, 75, 80,
		79, 77, 81, 78, 73, 76};
	return k < 128 ? t[k] : 0;
}
#endif

/* ---- the window */
static MRect screen_visible(void) {
	MRect r = {{0, 0}, {1280, 800}};
	id scr = has(win, "screen") ? SEND0(id, (id, SEL), win, "screen") : 0;
	if (!scr) scr = SEND0(id, (id, SEL), CLS("NSScreen"), "mainScreen");
	if (scr) r = SEND_RECT0((id, SEL), scr, "visibleFrame");
	return r;
}
/* w x h points, made smaller (proportions kept) to fit the screen's free part with its title bar: a 1920x1080 game is
 * larger than a MacBook's screen in points */
static int auto_on; /* (Auto resolution: the window's content auto_pts points, whatever size is asked -- xrc_mac_auto_size) */
static MSize auto_pts;
static MSize fit(int w, int h) {
	MRect v;
	if (auto_on) return auto_pts;
	v = screen_visible();
	double mw = v.s.w * 0.95, mh = (v.s.h - 32) * 0.95, k = 1;
	MSize s;
	if (w > mw) k = mw / w;
	if (h * k > mh) k = mh / h;
	s.w = (double)(int)(w * k);
	s.h = (double)(int)(h * k);
	if (s.w < 64) s.w = 64;
	if (s.h < 64) s.h = 64;
	return s;
}

/* AppKit's application object, a regular app's (Dock icon, menu bar, can come to the front): a plain program (not an
 * .app) is a background one to AppKit until it says otherwise -- no key window, its windows need not come forward */
static id get_app(void) {
	if (app || !load()) return app;
	app = SEND0(id, (id, SEL), CLS("NSApplication"), "sharedApplication");
	if (app && has(app, "setActivationPolicy:")) SEND(signed char, (id, SEL, long), app, "setActivationPolicy:", 0L); /* NSApplicationActivationPolicyRegular */
	{ /* no App Nap: a game whose window is covered must keep its timers (the frame pacing, the sound) */
		id pool = pool_push();
		id pi = SEND0(id, (id, SEL), CLS("NSProcessInfo"), "processInfo");
		if (pi && has(pi, "beginActivityWithOptions:reason:")) {
			id act = SEND(id, (id, SEL, unsigned long long, id), pi, "beginActivityWithOptions:reason:",
			              (0x00FFFFFFull & ~(1ull << 20)) | 0xFF00000000ull, /* UserInitiatedAllowingIdleSystemSleep | LatencyCritical */
			              nsstr("FINAL FANTASY XIII is running"));
			if (act) SEND0(id, (id, SEL), act, "retain");
		}
		pool_pop(pool);
	}
	return app;
}

void xrc_mac_alert(const char *title, const char *text) {
	id pool, a;
	if (!get_app()) return;
	pool = pool_push();
	a = NEW("NSAlert");
	if (a) {
		SEND(void, (id, SEL, id), a, "setMessageText:", nsstr(title));
		SEND(void, (id, SEL, id), a, "setInformativeText:", nsstr(text));
		if (has(app, "activate")) SEND0(void, (id, SEL), app, "activate");
		else if (has(app, "activateIgnoringOtherApps:")) SEND(void, (id, SEL, signed char), app, "activateIgnoringOtherApps:", (signed char)1);
		SEND0(long, (id, SEL), a, "runModal");
	}
	pool_pop(pool);
}

int xrc_mac_open(int w, int h, const char *title) {
	id pool;
	MSize sz;
	MRect r;
#ifdef __APPLE__
	extern int pthread_main_np(void);
	if (!pthread_main_np()) fprintf(stderr, "xrc: window: made off the main thread (Cocoa does not allow that)\n");
#endif
	if (!load()) return 0;
	pool = pool_push();
	if (!get_app()) { fprintf(stderr, "xrc: window: no NSApplication\n"); pool_pop(pool); return 0; }
	{ /* the app's delegate: Quit (Dock, Cmd-Q) ends the game as closing the window does */
		Class c = make_class("NSObject", "XrcAppDelegate");
		if (c) {
			METHOD(c, "applicationShouldTerminate:", a_should_terminate, "Q@:@");
			METHOD(c, "applicationShouldTerminateAfterLastWindowClosed:", a_no, "c@:@");
			p_registerClassPair(c);
		}
		SEND(void, (id, SEL, id), app, "setDelegate:", NEW("XrcAppDelegate"));
	}
	{ /* the menu bar: the app's menu with Quit, and full screen (Cmd-Ctrl-F, as every Mac app has it) */
		id bar = NEW("NSMenu"), item = NEW("NSMenuItem"), menu = NEW("NSMenu"), q2;
		SEND(void, (id, SEL, id), bar, "addItem:", item);
		if (has(item, "setSubmenu:")) SEND(void, (id, SEL, id), item, "setSubmenu:", menu);
		q2 = SEND(id, (id, SEL, id, SEL, id), SEND0(id, (id, SEL), CLS("NSMenuItem"), "alloc"), "initWithTitle:action:keyEquivalent:",
		          nsstr("Enter Full Screen"), p_sel("toggleFullScreen:"), nsstr("f"));
		if (q2 && has(q2, "setKeyEquivalentModifierMask:")) SEND(void, (id, SEL, unsigned long), q2, "setKeyEquivalentModifierMask:", (1ul << 20) | (1ul << 18));
		if (q2) SEND(void, (id, SEL, id), menu, "addItem:", q2);
		q2 = SEND(id, (id, SEL, id, SEL, id), SEND0(id, (id, SEL), CLS("NSMenuItem"), "alloc"), "initWithTitle:action:keyEquivalent:",
		          nsstr("Quit FINAL FANTASY XIII"), p_sel("terminate:"), nsstr("q"));
		if (q2) SEND(void, (id, SEL, id), menu, "addItem:", q2);
		SEND(void, (id, SEL, id), app, "setMainMenu:", bar);
	}
	if (has(app, "finishLaunching")) SEND0(void, (id, SEL), app, "finishLaunching"); /* (what [NSApp run] does first) */

	{ /* the view: layer-backed by a CAMetalLayer (MoltenVK's surface), takes the keys without a beep */
		Class c = make_class("NSView", "XrcMetalView");
		if (c) {
			if (CLS("CAMetalLayer")) {
				METHOD(c, "makeBackingLayer", v_backing_layer, "@@:");
				METHOD(c, "wantsUpdateLayer", v_yes, "c@:");
			}
			METHOD(c, "acceptsFirstResponder", v_yes, "c@:");
			METHOD(c, "acceptsFirstMouse:", v_yes1, "c@:@");
			METHOD(c, "keyDown:", v_ignore, "v@:@");
			METHOD(c, "keyUp:", v_ignore, "v@:@");
			METHOD(c, "flagsChanged:", v_ignore, "v@:@");
			p_registerClassPair(c);
		}
	}
	sz = fit(w, h);
	r.o.x = r.o.y = 0;
	r.s = sz;
	win = SEND(id, (id, SEL, MRect, unsigned long, unsigned long, signed char), SEND0(id, (id, SEL), CLS("NSWindow"), "alloc"),
	           "initWithContentRect:styleMask:backing:defer:", r, 1ul | 2ul | 4ul | 8ul /* titled closable miniaturizable resizable */,
	           2ul /* NSBackingStoreBuffered */, (signed char)0);
	if (!win) { fprintf(stderr, "xrc: window: NSWindow failed\n"); pool_pop(pool); return 0; }
	SEND(void, (id, SEL, signed char), win, "setReleasedWhenClosed:", (signed char)0);
	SEND(void, (id, SEL, id), win, "setTitle:", nsstr(title));
	SEND(void, (id, SEL, signed char), win, "setAcceptsMouseMovedEvents:", (signed char)1);
	if (has(win, "setCollectionBehavior:")) SEND(void, (id, SEL, unsigned long), win, "setCollectionBehavior:", 1ul << 7); /* FullScreenPrimary */
	view = SEND(id, (id, SEL, MRect), SEND0(id, (id, SEL), CLS("XrcMetalView"), "alloc"), "initWithFrame:", r);
	if (has(view, "setWantsLayer:")) SEND(void, (id, SEL, signed char), view, "setWantsLayer:", (signed char)1);
	SEND(void, (id, SEL, id), win, "setContentView:", view);
	layer = has(view, "layer") ? SEND0(id, (id, SEL), view, "layer") : 0;
	layer_is_metal = layer && CLS("CAMetalLayer") && SEND(signed char, (id, SEL, Class), layer, "isKindOfClass:", CLS("CAMetalLayer"));
	if (!layer_is_metal) layer = 0;
	scale_layer();
	{ /* the window's delegate: closing, focus, another screen's scale */
		Class c = make_class("NSObject", "XrcWindowDelegate");
		if (c) {
			METHOD(c, "windowShouldClose:", d_should_close, "c@:@");
			METHOD(c, "windowDidBecomeKey:", d_became_key, "v@:@");
			METHOD(c, "windowDidResignKey:", d_resigned_key, "v@:@");
			METHOD(c, "windowDidChangeBackingProperties:", d_backing_changed, "v@:@");
			p_registerClassPair(c);
		}
		SEND(void, (id, SEL, id), win, "setDelegate:", NEW("XrcWindowDelegate"));
	}
	SEND0(void, (id, SEL), win, "center");
	SEND(void, (id, SEL, id), win, "makeKeyAndOrderFront:", (id)0);
	/* (macOS 14 and later activate an app only if the active one -- the launcher -- lets it: in front regardless) */
	if (has(win, "orderFrontRegardless")) SEND0(void, (id, SEL), win, "orderFrontRegardless");
	SEND(signed char, (id, SEL, id), win, "makeFirstResponder:", view);
	if (has(app, "activate")) SEND0(void, (id, SEL), app, "activate"); /* (macOS 14) */
	else if (has(app, "activateIgnoringOtherApps:")) SEND(void, (id, SEL, signed char), app, "activateIgnoringOtherApps:", (signed char)1);
	{
		int pw, ph;
		xrc_mac_pixel_size(&pw, &ph);
		fprintf(stderr, "xrc: window: AppKit window %dx%d points (%dx%d pixels)%s, visible %d, app active %d\n", (int)sz.w,
		        (int)sz.h, pw, ph, layer ? ", Metal layer" : ", no Metal layer",
		        (int)SEND0(signed char, (id, SEL), win, "isVisible"), has(app, "isActive") ? (int)SEND0(signed char, (id, SEL), app, "isActive") : -1);
	}
	pool_pop(pool);
	return 1;
}

void *xrc_mac_layer(void) { return layer; }

/* Auto resolution (2026-12-21, vk_d3d9.c xrc_auto_resolution -- before the window): the content's size in pixels the
 * window will have -- the main screen's free part less a title bar, or (full screen) the whole screen -- and the window
 * made that size (fit). (A notched MacBook's full screen is a little shorter: the picture scaled into it) */
void xrc_mac_auto_size(int fullscreen, int *w, int *h) {
	id pool, scr;
	double sc = 1;
	*w = *h = 0;
	if (!get_app()) return;
	pool = pool_push();
	scr = SEND0(id, (id, SEL), CLS("NSScreen"), "mainScreen");
	if (scr) {
		MRect r = fullscreen ? SEND_RECT0((id, SEL), scr, "frame") : SEND_RECT0((id, SEL), scr, "visibleFrame");
		if (has(scr, "backingScaleFactor")) sc = SEND0(double, (id, SEL), scr, "backingScaleFactor");
		if (sc <= 0) sc = 1;
		if (!fullscreen) r.s.h -= 28; /* (the title bar) */
		if (r.s.w >= 64 && r.s.h >= 64) {
			auto_pts.w = (double)(int)r.s.w;
			auto_pts.h = (double)(int)r.s.h;
			auto_on = 1;
			*w = (int)(auto_pts.w * sc + 0.5);
			*h = (int)(auto_pts.h * sc + 0.5);
		}
	}
	pool_pop(pool);
}
void xrc_mac_point_size(int *w, int *h) {
	MRect b = view ? SEND_RECT0((id, SEL), view, "bounds") : (MRect){{0, 0}, {0, 0}};
	*w = (int)b.s.w;
	*h = (int)b.s.h;
}
void xrc_mac_pixel_size(int *w, int *h) {
	MRect b = view ? SEND_RECT0((id, SEL), view, "bounds") : (MRect){{0, 0}, {0, 0}};
	double sc = win && has(win, "backingScaleFactor") ? SEND0(double, (id, SEL), win, "backingScaleFactor") : 1;
	if (sc <= 0) sc = 1;
	*w = (int)(b.s.w * sc + 0.5);
	*h = (int)(b.s.h * sc + 0.5);
}
int xrc_mac_hidden(void) {
	if (!win) return 0;
	if (SEND0(signed char, (id, SEL), win, "isMiniaturized")) return 1;
	/* (wholly covered, or on another Space: a FIFO present there waits on a drawable that never comes in time) */
	if (has(win, "occlusionState") && !(SEND0(unsigned long, (id, SEL), win, "occlusionState") & 2ul)) return 1; /* NSWindowOcclusionStateVisible */
	return 0;
}
void xrc_mac_set_size(int w, int h) {
	id pool;
	MSize s;
	if (!win) return;
	pool = pool_push();
	s = fit(w, h);
	if (has(win, "styleMask") && (SEND0(unsigned long, (id, SEL), win, "styleMask") & (1ul << 14))) { pool_pop(pool); return; } /* (full screen: kept) */
	SEND(void, (id, SEL, MSize), win, "setContentSize:", s);
	SEND0(void, (id, SEL), win, "center");
	pool_pop(pool);
}
void xrc_mac_toggle_fullscreen(void) {
	if (win && has(win, "toggleFullScreen:")) SEND(void, (id, SEL, id), win, "toggleFullScreen:", (id)0);
}
void xrc_mac_set_relative(int on) {
	id pool;
	if (!win || on == relative) return;
	pool = pool_push();
	relative = on;
	if (on) {
		/* the pointer to the window's middle, then held there (the motion still comes: deltaX / deltaY) and hidden */
		if (p_CGWarpMouse) {
			MRect f = SEND_RECT0((id, SEL), win, "frame");
			id scr0 = SEND(id, (id, SEL, unsigned long), SEND0(id, (id, SEL), CLS("NSScreen"), "screens"), "objectAtIndex:", 0ul);
			MRect s0 = scr0 ? SEND_RECT0((id, SEL), scr0, "frame") : f;
			MPoint p = {f.o.x + f.s.w / 2, s0.s.h - (f.o.y + f.s.h / 2)}; /* (CoreGraphics: from the main screen's top left) */
			p_CGWarpMouse(p);
		}
		if (p_CGAssociateMouse) p_CGAssociateMouse(0);
		SEND0(void, (id, SEL), CLS("NSCursor"), "hide");
	} else {
		if (p_CGAssociateMouse) p_CGAssociateMouse(1);
		SEND0(void, (id, SEL), CLS("NSCursor"), "unhide");
	}
	pool_pop(pool);
}

/* one event read from AppKit: the system's part done (sendEvent: moves, resizes, closes, the menu), the game's queued */
static unsigned long mod_flags; /* (the last FlagsChanged's) */
static unsigned char key_down[128];
static void key_event(id ev, unsigned long type) {
	unsigned kc = SEND0(unsigned short, (id, SEL), ev, "keyCode");
	unsigned long fl = SEND0(unsigned long, (id, SEL), ev, "modifierFlags");
	int sc;
	XrcMacEvent e;
#ifdef XRC_COCOA_EMU
	sc = emu_key(kc);
#else
	sc = kc < 128 ? mac_keys[kc] : 0;
#endif
	if (type == 12) { /* FlagsChanged: a modifier key went down or up -- which: its key code's state flips, unless its
	                   * kind's flag is now clear (both of a pair up: up) */
		static const struct { unsigned char kc; unsigned long mask; } mods[] = {
			{56, 1ul << 17}, {60, 1ul << 17}, {59, 1ul << 18}, {62, 1ul << 18}, {58, 1ul << 19}, {61, 1ul << 19},
			{55, 1ul << 20}, {54, 1ul << 20}, {57, 1ul << 16}};
		int down = kc < 128 ? !key_down[kc] : 1;
#ifndef XRC_COCOA_EMU
		for (unsigned k = 0; k < sizeof mods / sizeof mods[0]; k++)
			if (mods[k].kc == kc && !(fl & mods[k].mask)) down = 0;
		if (kc == 57) down = (fl & (1ul << 16)) != 0; /* (caps lock: its state) */
#else
		(void)mods;
#endif
		mod_flags = fl;
		if (!sc || kc >= 128) return;
		key_down[kc] = (unsigned char)down;
		memset(&e, 0, sizeof e);
		e.type = XRC_ME_KEY; e.a = sc; e.b = down;
		push(e);
		return;
	}
#ifndef XRC_COCOA_EMU
	if (fl & (1ul << 20)) { /* Command held: the menu's (Cmd-Q, Cmd-Ctrl-F, Cmd-H...), not the game's */
		if (type == 10) SEND(void, (id, SEL, id), app, "sendEvent:", ev);
		return;
	}
#endif
	if (!sc) return;
	if (kc < 128) key_down[kc] = type == 10;
	memset(&e, 0, sizeof e);
	e.type = XRC_ME_KEY;
	e.a = sc;
	e.b = type == 10;
	e.c = type == 10 && SEND0(signed char, (id, SEL), ev, "isARepeat");
	push(e);
}
static int in_view(id ev, double *x, double *y) {
	MPoint p = SEND0(MPoint, (id, SEL), ev, "locationInWindow");
	MRect b = SEND_RECT0((id, SEL), view, "bounds");
	p = SEND(MPoint, (id, SEL, MPoint, id), view, "convertPoint:fromView:", p, (id)0);
	*x = p.x - b.o.x;
	*y = b.s.h - (p.y - b.o.y); /* (from the top) */
	return *x >= 0 && *y >= 0 && *x < b.s.w && *y < b.s.h;
}
static void handle(id ev) {
	unsigned long type = SEND0(unsigned long, (id, SEL), ev, "type");
	id w = has(ev, "window") ? SEND0(id, (id, SEL), ev, "window") : 0;
	XrcMacEvent e;
	double x = 0, y = 0;
	static int trace = -1;
	if (trace < 0) trace = xrc_getenv("XRC_MAC_TRACE") != 0;
	if (trace && type != 5 && type != 6) fprintf(stderr, "xrc: window: event %lu%s\n", type, w == win ? "" : " (another window's)");
	memset(&e, 0, sizeof e);
	switch (type) {
	case 10: case 11: case 12: /* KeyDown KeyUp FlagsChanged (the window's: the key one) */
		if (SEND0(signed char, (id, SEL), win, "isKeyWindow")) key_event(ev, type);
		else SEND(void, (id, SEL, id), app, "sendEvent:", ev);
		return;
	case 1: case 2: case 3: case 4: case 25: case 26: { /* the buttons: Left Right Other, Down Up */
		/* a press in the picture is the game's alone (AppKit would run a context menu's or a drag's loop, which keeps the
		 * release: a button held for ever) -- but for a left one on a window not yet the key one (it activates it); a
		 * release is the game's always (a drag from the picture ends anywhere); anything else (the title bar, the edges)
		 * is AppKit's */
		int down = type == 1 || type == 3 || type == 25, b = type <= 2 ? 1 : type <= 4 ? 3 : 0;
		int inside = w == win && in_view(ev, &x, &y);
		if (!b) {
			long n = SEND0(long, (id, SEL), ev, "buttonNumber");
			b = n == 2 ? 2 : n == 3 ? 4 : n == 4 ? 5 : 0;
		}
		if (trace) fprintf(stderr, "xrc: window: button %d %s at %.1f,%.1f%s\n", b, down ? "down" : "up", x, y, inside ? "" : " (outside the picture)");
		if (b && (inside || (!down && w == win))) { e.type = XRC_ME_BUTTON; e.a = b; e.b = down; push(e); }
		if (!inside || (type == 1 && !SEND0(signed char, (id, SEL), win, "isKeyWindow"))) SEND(void, (id, SEL, id), app, "sendEvent:", ev);
		return;
	}
	case 5: case 6: case 7: case 27: /* MouseMoved, the Dragged ones */
		SEND(void, (id, SEL, id), app, "sendEvent:", ev);
		if (w != win && !relative) return;
		if (w == win) in_view(ev, &x, &y); else x = y = 0;
		if (trace) fprintf(stderr, "xrc: window: motion to %.1f,%.1f\n", x, y);
		e.type = XRC_ME_MOTION; e.x = x; e.y = y;
		e.dx = SEND0(double, (id, SEL), ev, "deltaX");
		e.dy = SEND0(double, (id, SEL), ev, "deltaY");
		push(e);
		return;
	case 22: { /* ScrollWheel: a trackpad's is precise (pixels: a notch about every 10) */
		double d = SEND0(double, (id, SEL), ev, "deltaY");
		if (has(ev, "hasPreciseScrollingDeltas") && SEND0(signed char, (id, SEL), ev, "hasPreciseScrollingDeltas")) d *= 0.1;
		if (w != win || d == 0) return;
		e.type = XRC_ME_WHEEL; e.dy = d;
		push(e);
		return;
	}
	default:
		SEND(void, (id, SEL, id), app, "sendEvent:", ev);
	}
}

int xrc_mac_poll(XrcMacEvent *out) {
	if (qh == qt && app) {
		id pool = pool_push();
		id past = SEND0(id, (id, SEL), CLS("NSDate"), "distantPast");
		while (qh == qt) {
			id ev = SEND(id, (id, SEL, unsigned long long, id, id, signed char), app, "nextEventMatchingMask:untilDate:inMode:dequeue:",
			             ~0ull, past, def_mode, (signed char)1);
			if (!ev) break;
			handle(ev);
		}
		if (has(app, "updateWindows")) SEND0(void, (id, SEL), app, "updateWindows");
		pool_pop(pool);
	}
	if (qh == qt) return 0;
	*out = q[qh++ % 128];
	return 1;
}

#ifdef XRC_COCOA_EMU
int xrc_mac_x11(void **display, unsigned long *xwindow) {
	void *srv = p_GSCurrentServer ? p_GSCurrentServer() : 0;
	long num;
	if (!srv || !win) return 0;
	num = SEND0(long, (id, SEL), win, "windowNumber");
	*display = SEND0(void *, (id, SEL), srv, "serverDevice");
	*xwindow = (unsigned long)SEND(void *, (id, SEL, long), srv, "windowDevice:", num);
	return *display && *xwindow;
}
#endif
#endif
