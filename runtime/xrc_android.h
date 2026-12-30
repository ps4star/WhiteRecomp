/* xrc_android.h -- the Android app around the game (xrc_android.c): a NativeActivity whose android_main finds the
 * game's files, starts the game on a thread of its own and keeps handling the activity's events -- the window, input --
 * which the game's thread takes from a queue (vk_d3d9.c's pump_events). */
#ifndef XRC_ANDROID_H
#define XRC_ANDROID_H
#ifdef __ANDROID__
enum {
	XRC_AE_KEY = 1,  /* a: SDL scancode, b: down */
	XRC_AE_MOTION,   /* a, b: the pointer in window pixels; c, d: its movement (pixels) */
	XRC_AE_BUTTON,   /* a: SDL mouse button (1 left 2 middle 3 right), b: down */
	XRC_AE_WHEEL,    /* a: notches (+ up) */
	XRC_AE_FOCUS,    /* a: focused */
};
typedef struct { int type, a, b, c, d; } XrcAEvent;
void *xrc_android_window(void);     /* the ANativeWindow (0 while there is none) */
int xrc_android_hidden(void);       /* the activity is not on screen (paused, or no window) */
int xrc_android_poll(XrcAEvent *e); /* the next input event: 0 when there is none */
void xrc_android_exit(int code);    /* ends the activity and the process */
/* game controllers (hle_dinput.c shows them to the game as its SDL ones are elsewhere): SDL's numbering -- axes 0 left
 * x, 1 left y, 2 right x, 3 right y (-32767..32767, down / right +), 4 left trigger, 5 right (0..32767); buttons 0 A,
 * 1 B, 2 X, 3 Y, 4 Back, 5 Guide, 6 Start, 7 left stick, 8 right stick, 9 LB, 10 RB, 11-14 d-pad up down left right.
 * Written by the activity's thread, read by the game's (whole values: a read sees the old or the new one). */
#define XRC_APAD_N 8 /* (controllers at once, merged: xrc_android_player) */
typedef struct {
	volatile int id, attached; /* the Android input device; 0: the slot is free */
	char name[64];
	volatile short axis[6];
	volatile unsigned char btn[15];
	volatile unsigned char hat_btn[4], key_btn[4]; /* (the d-pad as a hat's directions or as keys: btn 11-14 either) */
	/* the Android axes this device has for the right stick and the triggers (from its motion ranges, InputDevice:
	 * Z / RZ or RX / RY; LTRIGGER / RTRIGGER, BRAKE / GAS, or Z / RZ when the stick is RX / RY); trig_lo: the triggers
	 * rest at -1 (their range -1..1) */
	int rs_x, rs_y, lt, rt, lt2, rt2, trig_lo, axes_logged;
} XrcAPad;
XrcAPad *xrc_android_pads(void);    /* XRC_APAD_N of them */
/* device index i as the DirectInput HLE counts them (XRC_APAD_N + 1): 0 the touch controls' pad (attached while they
 * are shown), 1.. the controllers' slots */
XrcAPad *xrc_android_pad(int i);
/* The one controller the game sees (hle_dinput.c): player 1, every source at once -- the touch controls (while shown)
 * and every attached controller: each stick axis the one pushed furthest, triggers the furthest pulled, buttons held on
 * any. A single device whose slot never changes, so the game, which reads the first controller it was given, gets the
 * built-in gamepad of a handheld (Odin, Retroid, ...) or a plugged-in one even while the touch controls were first.
 * Returns 1 while there is any source (axis / btn may be 0: only the answer). */
int xrc_android_player(short axis[6], unsigned char btn[15]);
void xrc_android_pad_dump(char *b, int n); /* (tools: each source's axes) */
const char *xrc_android_player_name(void); /* the first attached controller's name, or the touch controls' */
void xrc_android_frame(void);        /* each presented frame: the performance hint (xrc_android.c) */
/* controller vibration (hle_dinput.c xrc_vibrate): every attached controller's own vibrator at strength 0..1 for ms (0: stopped) */
void xrc_android_rumble(float strength, unsigned ms);
/* The cores (xrc_android.c, 2026-11-30): the main thread on the fastest core alone, the game's other threads and file
 * readers on the next 2 (the game cores), the runtime's helpers and the system's threads on the 2 after (the background
 * cores); never the slowest cluster */
void xrc_android_io_thread(void);             /* the calling guest thread reads files (ReadFile: more than 1 MB) */
void xrc_android_bg_thread(const char *what); /* the calling thread is one of the runtime's helpers (what: for the log) */
void xrc_android_pipe_thread(void);            /* the calling thread builds Vulkan pipelines (the background cores) */
void xrc_android_main_thread(void);            /* the calling thread is the game's main thread: the main core, nice -10 */
void xrc_android_game_thread(const char *what); /* the calling thread is one of the game's (a guest thread, the submit thread): the game cores, nice -10 */
void xrc_android_audio_thread(void);           /* the calling thread is AAudio's callback (host_audio.c) */
/* the calling thread's nice value (setpriority on itself; logged once a kind): the game's threads -10 -- the
 * foreground app's UI priority, kept by every guest thread (a thread made by one at nice 0 started at 0, and waited behind
 * the system's on the game's core); the XAudio2 engine thread -16, the system's own audio priority (its 10 ms passes must
 * not wait: the sound's buffer runs dry) */
void xrc_android_nice(int nice, const char *what);
int xrc_android_bg_cores(void);                 /* the background cores (the pipeline builders: one each) */
int xrc_android_pipe_cores(void);               /* the same (the pipeline builders: one per background core) */
/* the touch controls: xrc_touch.c (shared with iOS since 2026-12-10) -- what is drawn (vk_d3d9.c) and the controller they make */
#include "xrc_touch.h"
#endif
void xrc_android_menu_tick(void); /* the options menu's held controller pair (XRC_MENU_COMBO=lbrbhold): from the game's controller reads */
#endif
