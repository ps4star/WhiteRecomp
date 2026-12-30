/* xrc_menu.c -- the in-game options menu (xrc_menu.h). The rows are the launcher's Game Options (launcher/build_game.odin
 * cfg_game_lines: the same variables, the same values) and the Boosters' keys. The state is the input threads' and the
 * renderer's: one lock. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <pthread.h>
#ifdef _WIN32
#include <windows.h>
#endif
#include "xrc_rt.h"
#include "xrc_menu.h"
#include "xrc_env.h"
/* (one file for the three ports: xrc_game.h says which game -- AlbaRecomp's, WeissRecomp's; none in WhiteRecomp: FF13) */
#if defined(__has_include)
#if __has_include("xrc_game.h")
#include "xrc_game.h"
#endif
#endif
#ifndef XRC_GAME_FF13
#define XRC_GAME_FF13 1
#endif

void xrc_minimap_apply(void); /* (xrc_rt.c: UW_MM from XRC_MINIMAP_CIRCLE, now) */
void xrc_uw_hud_apply(void);  /* (hle_d3d9.c: HUD Layout -- the minimap's ultrawide move, now) */
#if XRC_GAME_FF13
#include "xrc_qsave.h"
int xrc_airship_can_return(void); /* (XIII's ovr_game.c, Airship: the row shown -- on, unlocked, away from Orphan's Cradle) */
void xrc_airship_return(void);    /* (pressed: the jump back, once the field is idle) */
#endif
extern int (*xrc_lsfg_state)(void); /* (vblank.c: frame generation, vk_lsfg.h -- 0 not here, 1 off, 2 starting, 3 on, 4 no room on the display, -1 failed) */
extern int xrc_vsync_forced; /* (vblank.c: VSync off asked for, not to be had here) */
extern char xrc_cfg_path[]; /* (xrc_rt.c load_cfg: the .cfg to write) */

enum { MI_HEAD, MI_CHOICE, MI_NUM, MI_AA, MI_BOOST, MI_SPEED, MI_CLOSE, MI_QUIT, MI_AIRSHIP, MI_TOUCHED, MI_QSAVE, MI_QLOAD, MI_QROT, MI_ASPECT, MI_RES };
enum { MF_DESK = 1, MF_NEXT = 2, MF_HDR = 4, MF_BOOST = 8, MF_AIRSHIP = 16, MF_STRETCH = 32, MF_MULTI = 64, MF_NOSAVE = 128, MF_TOUCH = 256, MF_LSFG = 512, MF_QSAVE = 1024 }; /* (MF_NOSAVE: not written to the .cfg -- off at each start) */
typedef struct {
	unsigned char kind;
	unsigned short flags;
	const char *label, *key;
	const char *const *vals, *const *names; /* (MI_CHOICE: the values, as the launcher writes them, and their names) */
	int nv, def;                            /* (the values' count; the one taken when unset) */
	int lo, hi, step;                       /* (MI_NUM; def its value when unset) */
	void (*apply)(void);                    /* (after a change: what the environment alone does not do) */
} MItem;

/* Display (several displays: vk_d3d9.c disp_*): the window's display, live; "last": where it was when last moved */
int xrc_display_count; /* (here, not in vk_d3d9.c: headless builds have no window code -- set by its disp_log) */
static const char *const v_disp[] __attribute__((unused)) = {"0", "1", "2", "3", "4", "last"};
static const char *const n_disp[] __attribute__((unused)) = {"PRIMARY", "1", "2", "3", "4", "LAST USED"};
static const char *const v01[] = {"0", "1"}, *const v10[] = {"1", "0"}, *const v012[] = {"0", "1", "2"};
#if XRC_GAME_FF13
static const char *const n_far[] = {"ORIGINAL", "LOUDER"};
#endif
static const char *const n_offon[] = {"OFF", "ON"}, *const n_onoff[] = {"ON", "OFF"};
static const char *const n_hud[] = {"NORMAL", "ADJUSTED"};
static const char *const n_mm[] __attribute__((unused)) = {"OVAL", "CIRCLE"}, *const n_fx[] = {"FULL", "HALF", "QUARTER"}, *const n_pad[] = {"ALWAYS", "AT START"};
static const char *const v_aniso[] = {"0", "16"}, *const n_aniso[] = {"OFF", "16X"};
/* Window Size (Stretch To Fill on, windowed): the window's size, live (vk_d3d9.c win_size_poll); the game still draws at
 * its own resolution, scaled to the window. "0": the game's resolution, as it started */
static const char *const v_wsz[] __attribute__((unused)) = {"0", "1280x720", "1600x900", "1920x1080", "2560x1440", "1280x800", "1920x1200",
	"2560x1080", "3440x1440", "1024x768", "1280x960", "1600x1200"};
static const char *const n_wsz[] __attribute__((unused)) = {"GAME", "1280X720", "1600X900", "1920X1080", "2560X1440", "1280X800", "1920X1200",
	"2560X1080", "3440X1440", "1024X768", "1280X960", "1600X1200"};
static const char *const v_col[] = {"corrected", "original"}, *const n_col[] = {"CORRECTED", "ORIGINAL"};
/* (every system, phones too since 2026-12-10: over 60 asks the display for that rate -- vk_d3d9.c android_ask_hz) */
static const char *const v_fps[] = {"30", "60", "vsync", "90", "120", "144", "165", "240"}, *const n_fps[] = {"30", "60", "MATCH DISPLAY", "90", "120", "144", "165", "240"}; /* (90: 2026-12-20; vsync: the display's rate, a cap with VSync off, too) */
#define NFPS 8
/* Button Prompts (XRC_FORCE_BUTTONS, hle_d3d9.c bbi_*: the launcher's Force Console Buttons): live. PlayStation and Xbox
 * need the imported icons (choice_ok). Phones: no keyboard, the game's own controller buttons unless told otherwise */
int xrc_bbi_have(void);
#if defined(__ANDROID__) || defined(XRC_IOS) || defined(XRC_BTN_MOBILE)
static const char *const v_btn[] = {"generic", "auto", "ps", "xb"}, *const n_btn[] = {"GENERIC", "AUTO", "PLAYSTATION", "XBOX"};
#elif defined(XRC_GAME_LR)
static const char *const v_btn[] = {"auto", "keyboard", "generic", "ps", "xb", "game"}, *const n_btn[] = {"AUTO", "KEYBOARD", "GENERIC", "PLAYSTATION", "XBOX", "GAME'S SETTING"};
#else
static const char *const v_btn[] = {"auto", "keyboard", "generic", "ps", "xb"}, *const n_btn[] = {"AUTO", "KEYBOARD", "GENERIC", "PLAYSTATION", "XBOX"};
#endif
#define CH(lab, key, v, n, d, fl) {MI_CHOICE, fl, lab, key, v, n, (int)(sizeof v / sizeof v[0]), d, 0, 0, 0, 0}
#define NUM(lab, key, lo, hi, st, d, fl) {MI_NUM, fl, lab, key, 0, 0, 0, d, lo, hi, st, 0}
#define HEAD(lab, fl) {MI_HEAD, fl, lab, 0, 0, 0, 0, 0, 0, 0, 0, 0}
#if XRC_GAME_FF13
static const char *const v_slot[] = {"0", "1", "2", "3", "4", "5", "6", "7", "8", "9"};
#endif
/* ASPECT RATIO and RESOLUTION (2026-12-24, issue #92): the launcher's (launcher/options.odin RESOLUTIONS and its groups: the
 * same sizes in the same order), and Auto, the window's inside. Live where the game can be made again at another size
 * (hle_d3d9.c xrc_res_ask: 0.8 s after the last step; not with FSR / DLSS), else at the next start ('*'). In the .cfg:
 * XRC_RESOLUTION=WxH or auto -- a live one only once the game has drawn with it, so one that does not work is not there at
 * the next start either. (The environment's XRC_RESOLUTION is the running game's: not the choice -- cfg_val) */
#if XRC_GAME_FF13 && !defined(__EMSCRIPTEN__)
#define RES_ROWS 1
void xrc_res_ask(unsigned w, unsigned h);
void xrc_res_size(unsigned *w, unsigned *h);
int xrc_res_live(void);
__attribute__((weak)) int xrc_vk_res_auto(int on) { (void)on; return 0; } /* (the real one: vk_d3d9.c) */
#include "xrc_ach.h" /* (xrc_toast_note) */
static const struct { unsigned short w, h; } r_size[] = {
	{640, 360}, {854, 480}, {960, 540}, {960, 544}, {1280, 720}, {1334, 750}, {1600, 900}, {1920, 1080}, {2560, 1440}, {3200, 1800}, {3840, 2160},
	{5760, 3240}, {7680, 4320}, {1560, 720}, {2340, 1080}, {2400, 1080}, {2532, 1170}, {2556, 1179}, {2622, 1206}, {2796, 1290}, {2868, 1320},
	{3120, 1440}, {3200, 1440}, {740, 312}, {854, 360}, {1024, 432}, {1280, 540}, {2560, 1080}, {3440, 1440}, {3840, 1600}, {5120, 2160}, {5760, 2400},
	{7680, 3200}, {904, 254}, {1280, 360}, {1920, 540}, {2560, 720}, {3840, 1080}, {5120, 1440}, {5760, 1620}, {7680, 2160}, {1108, 208}, {1920, 360},
	{2880, 540}, {3840, 720}, {5760, 1080}, {7680, 1440}, {608, 380}, {768, 480}, {960, 600}, {1024, 640}, {1152, 720}, {1200, 750}, {1280, 800},
	{1440, 900}, {1680, 1050}, {1920, 1200}, {2400, 1504}, {2560, 1600}, {2880, 1800}, {3840, 2400}, {5760, 3600}, {7680, 4800}, {554, 416}, {640, 480},
	{750, 560}, {800, 600}, {960, 720}, {1024, 768}, {1280, 960}, {1440, 1080}, {1600, 1200}, {1920, 1440}, {2048, 1536}, {2732, 2048}, {2752, 2064},
	{2880, 2160}, {4320, 3240}, {5760, 4320}, {720, 480}, {960, 640}, {720, 720}, {1240, 1080}, {2266, 1488}, {2360, 1640}, {2388, 1668}, {2420, 1668}};
enum { RG_16_9, RG_16_10, RG_WIDE, RG_4_3, RG_HAND, RG_AUTO, RG_N };
static const unsigned char r_from[RG_AUTO] = {0, 47, 13, 63, 79}, r_to[RG_AUTO] = {13, 63, 47, 79, 87};
_Static_assert(sizeof r_size / sizeof r_size[0] == 87, "the launcher's 87 sizes, their groups' places above");
static const char *const r_names[RG_N] = {"16:9", "16:10", "ULTRAWIDE", "4:3", "HANDHELD", "AUTO"};
static int r_w, r_h, r_auto;    /* the choice */
static int r_ref;               /* (the height ASPECT RATIO keeps to: the last one chosen in RESOLUTION, or the start's -- not each group's nearest in turn) */
static int r_w0, r_h0, r_auto0; /* what the game runs with */
static int r_wait;              /* (asked live, not drawn with yet: not in the .cfg) */
static char r_text[24];         /* (the choice as the .cfg has it) */
/* (a phone: up to 6 million pixels -- a larger one would end the app for its memory, at every start: the .cfg has it) */
static int res_ok(int k) {
#if defined(__ANDROID__) || defined(XRC_IOS)
	return (int)r_size[k].w * r_size[k].h <= 6000000;
#else
	(void)k;
	return 1;
#endif
}
static int res_find(int w, int h) { int k; for (k = 0; k < 87; k++) if (r_size[k].w == w && r_size[k].h == h) return k; return -1; }
static int res_group(void) {
	int k = res_find(r_w, r_h), g;
	float a = (float)r_w / (float)(r_h ? r_h : 1);
	if (r_auto) return RG_AUTO;
	for (g = 0; k >= 0 && g < RG_AUTO; g++) if (k >= r_from[g] && k < r_to[g]) return g;
	return a > 1.8f ? RG_WIDE : a > 1.75f ? RG_16_9 : a > 1.58f && a < 1.62f ? RG_16_10 : a > 1.31f && a < 1.35f ? RG_4_3 : RG_HAND; /* (a size of the player's own, in the .cfg by hand) */
}
/* the size of group g nearest in height (into the ultrawide ones: a 21:9; into 16:9: 720 lines at least) -- launcher
 * res_for_aspect */
static int res_near(int g, int from) {
	int k, best = r_from[g], bd = 1 << 30;
	for (k = r_from[g]; k < r_to[g]; k++) {
		int d = r_size[k].h - r_ref;
		float a = (float)r_size[k].w / (float)r_size[k].h;
		if (d < 0) d = -d;
		if (!res_ok(k)) continue;
		if (g == RG_WIDE && from != g && (a < 2.3f || a > 2.9f)) continue;
		if (g == RG_16_9 && from != g && r_size[k].h < 720) continue;
		if (d < bd) { bd = d; best = k; }
	}
	return best;
}
static void res_text(char *o, size_t n) {
	float a = (float)r_w / (float)(r_h ? r_h : 1);
	int g = res_group();
	const char *s = g == RG_WIDE ? (a < 2.2f ? "19.5:9" : a < 2.3f ? "20:9" : a < 2.9f ? "21:9" : a < 4.4f ? "32:9" : "48:9") :
	                g == RG_HAND ? (a < 1.05f ? "1:1" : a < 1.3f ? "8:7" : a < 1.48f ? "IPAD" : "3:2") : 0;
	snprintf(o, n, s ? "%dX%d (%s)" : "%dX%d", r_w, r_h, s);
}
#endif
static MItem items[] = {
	HEAD("DISPLAY", 0),
#ifdef RES_ROWS
	{MI_ASPECT, 0, "ASPECT RATIO", 0, 0, 0, 0, 0, 0, 0, 0, 0},
	{MI_RES, 0, "RESOLUTION", 0, 0, 0, 0, 0, 0, 0, 0, 0}, /* (with Auto: not there) */
#endif
#if !defined(__ANDROID__) && !defined(XRC_IOS)
	CH("FULLSCREEN", "XRC_FULLSCREEN", v01, n_offon, 0, 0),
#endif
	CH("STRETCH TO FILL", "XRC_STRETCH", v01, n_offon, 0, 0),
#if !defined(__ANDROID__) && !defined(XRC_IOS) && !defined(__APPLE__) && !defined(XRC_COCOA_EMU)
	CH("DISPLAY", "XRC_DISPLAY", v_disp, n_disp, 0, MF_MULTI), /* (with 2 displays or more: vk_d3d9.c disp_follow) */
#endif
#if XRC_GAME_FF13 && !defined(__ANDROID__) && !defined(XRC_IOS) && !defined(__APPLE__) && !defined(XRC_COCOA_EMU)
	CH("WINDOW SIZE", "XRC_WINDOW_SIZE", v_wsz, n_wsz, 0, MF_STRETCH),
#endif
#if XRC_GAME_FF13
	{MI_CHOICE, 0, "MINIMAP SHAPE", "XRC_MINIMAP_CIRCLE", v01, n_mm, 2, 0, 0, 0, 0, xrc_minimap_apply},
	{MI_CHOICE, 0, "HUD LAYOUT", "XRC_UW_HUD", v01, n_hud, 2, 0, 0, 0, 0, xrc_uw_hud_apply}, /* (ultrawide: NORMAL the HUD 16:9, ADJUSTED at the edges) */
#endif
#if !defined(__ANDROID__) && !defined(XRC_IOS)
	CH("HDR", "XRC_HDR", v01, n_offon, 0, MF_NEXT),
	NUM("HDR PEAK (NITS)", "XRC_HDR_PEAK", 400, 4000, 100, 1000, MF_HDR),
	NUM("HDR PAPER WHITE (NITS)", "XRC_HDR_PAPER", 80, 400, 10, 200, MF_HDR),
#endif
	HEAD("GRAPHICS", 0),
	{MI_CHOICE, 0, "FRAME RATE", "XRC_FPS", v_fps, n_fps, NFPS, 1, 0, 0, 0, 0},
#ifndef __EMSCRIPTEN__
	CH("FRAME GENERATION", "XRC_LSFG", v01, n_offon, 0, MF_LSFG), /* (Lossless Scaling's, Android, with the player's own Lossless.dll: vk_lsfg.h; live) */
	CH("VSYNC", "XRC_VSYNC", v10, n_onoff, 0, 0), /* (vk_d3d9.c make_swapchain: live, a new swap chain; the frame rate's cap stays) */
#endif
	NUM("FIELD OF VIEW", "XRC_FOV", 80, 150, 5, 100, 0), /* (hle_d3d9.c fov_frame: every 3D camera's own fov scaled; F5 / F6 / F7 too) */
	/* (the game's picture, not the cutscenes': vk_d3d9.c pic_adjust at present -- live) */
	NUM("GAME BRIGHTNESS", "XRC_GAME_BRIGHTNESS", 50, 150, 5, 100, 0),
	NUM("GAME CONTRAST", "XRC_GAME_CONTRAST", 50, 150, 5, 100, 0),
	NUM("GAME SATURATION", "XRC_GAME_SATURATION", 0, 200, 5, 100, 0),
	{MI_AA, 0, "ANTI-ALIASING", 0, 0, 0, 0, 0, 0, 0, 0, 0},
	CH("ANISOTROPIC FILTERING", "XRC_VK_ANISO", v_aniso, n_aniso, 0, 0),
	CH("EFFECTS RESOLUTION", "XRC_VK_HALF_FX", v012, n_fx, 0, 0), /* (vk_d3d9.c hfx_div: 0 full -- the default --, 1 half, 2 quarter) */
	CH("INTERLACED 3D", "XRC_INTERLACE", v01, n_offon, 0, 0), /* (vk_il.h: the 3D alternate rows a frame -- live) */
#if XRC_GAME_FF13
	CH("SHADOWS", "XRC_NO_SHADOWS", v01, n_onoff, 0, 0), /* (XIII-2: its shadow maps not known -- vk_d3d9.c) */
	NUM("GUI SCALE", "XRC_GUI_SCALE", 50, 200, 5, 100, 0), /* (hle_d3d9.c gui_xform: the battle HUD and menus, the field's centred menus and prompts) */
#endif
	HEAD("AUDIO", 0),
	CH("SOUND", "XRC_NO_AUDIO", v01, n_onoff, 0, 0),
	NUM("MUSIC", "XRC_VOL_MUSIC", 0, 200, 5, 100, 0),
	NUM("SOUND EFFECTS", "XRC_VOL_SFX", 0, 200, 5, 100, 0),
	NUM("VOICES", "XRC_VOL_VOICE", 0, 200, 5, 100, 0),
#if XRC_GAME_FF13
	CH("DISTANT VOICES", "XRC_VOICE_FAR", v01, n_far, 0, 0), /* (hle_xaudio2.c voice_near) */
#endif
	HEAD("CONTROLS", 0),
#if defined(__ANDROID__) || defined(XRC_IOS)
	NUM("CAMERA SENSITIVITY", "XRC_MOUSE_SENS", 20, 400, 10, 100, 0), /* (the touch screen's right side) */
#else
	NUM("MOUSE SENSITIVITY", "XRC_MOUSE_SENS", 20, 400, 10, 100, 0),
#endif
#if !defined(__ANDROID__) && !defined(XRC_IOS) && !defined(__APPLE__) && !defined(XRC_COCOA_EMU)
	CH("KEEP MOUSE IN WINDOW", "XRC_MOUSE_CONFINE", v01, n_offon, 0, 0), /* (vk_d3d9.c: SDL_SetWindowGrab while focused) */
#endif
#if XRC_GAME_FF13 /* (the vibration's events, Better Camera's records: XIII's ovr_game.c) */
	CH("VIBRATION", "XRC_VIBRATION", v10, n_onoff, 0, 0),
	CH("BETTER CAMERA", "XRC_BETTER_CAMERA", v01, n_offon, 0, 0),
	CH("CAMERA DAMPING", "XRC_CAMERA_DAMPING", v10, n_onoff, 0, 0),
#endif
	CH("BUTTON PROMPTS", "XRC_FORCE_BUTTONS", v_btn, n_btn, 0, 0), /* (hle_d3d9.c bbi_*: live) */
	CH("GAMEPAD SCANNING", "XRC_PAD_ONCE", v01, n_pad, 0, 0),
#if defined(__ANDROID__) || defined(XRC_IOS)
	NUM("TOUCH OPACITY", "XRC_TOUCH_OPACITY", 0, 100, 5, 100, MF_TOUCH), /* (0.00X..1.00X: all the touch controls, over each one's own -- xrc_touch.c) */
	{MI_TOUCHED, 0, "EDIT TOUCH LAYOUT", 0, 0, 0, 0, 0, 0, 0, 0, 0}, /* (xrc_touch.c's editor: the menu closed, the controls moved / sized / faded by hand) */
#endif
#if defined(__ANDROID__)
	CH("TOUCH HAPTICS", "XRC_TOUCH_HAPTICS", v10, n_onoff, 0, 0), /* (a tick from the phone at each touch button pressed: xrc_android.c xrc_haptic_tick) */
#endif
#if XRC_GAME_FF13
	HEAD("QUICK SAVE", MF_QSAVE), /* (xrc_qsave.c: ten slots of four copies, one file) */
	CH("SAVE SLOT", "XRC_QSAVE_SLOT", v_slot, v_slot, 0, MF_QSAVE),
	{MI_QROT, MF_QSAVE, "ROTATION INDEX", 0, 0, 0, 0, 0, 0, 0, 0, 0}, /* (the chosen slot's copy, 0..3: kept in the saves' file, not in the .cfg) */
	{MI_QSAVE, MF_QSAVE, "SAVE NOW", 0, 0, 0, 0, 0, 0, 0, 0, 0},
	{MI_QLOAD, MF_QSAVE, "LOAD", 0, 0, 0, 0, 0, 0, 0, 0, 0},
	HEAD("GAMEPLAY", 0),
	CH("QUICK PARADIGM SHIFT", "XRC_QUICK_SHIFT", v01, n_offon, 0, 0),
	CH("ACCESSORIZE", "XRC_ACCESSORIZE", v01, n_offon, 0, 0), /* (ovr_game.c acz_*: up to 7 accessories, the Equipment screen's second page -- live) */ /* (ovr_game.c qs_live: every shift as the later ones -- live) */
	CH("AIRSHIP", "XRC_AIRSHIP", v01, n_offon, 0, 0), /* (ovr_game.c: Orphan's Cradle's portals list every area -- after the game's end) */
	{MI_AIRSHIP, MF_AIRSHIP, "RETURN TO ORPHAN'S CRADLE", 0, 0, 0, 0, 0, 0, 0, 0, 0},
	HEAD("PHOTO MODE", 0), /* (hle_dinput.c xrc_photo_*, vk_photo.h: 2026-12-11 -- not kept: off at each start) */
	CH("FREE CAMERA", "XRC_FREE_CAMERA", v01, n_offon, 0, MF_NOSAVE),
	CH("CINEMATOGRAPHY", "XRC_CINEMA", v01, n_offon, 0, MF_NOSAVE),
#endif
	HEAD("CUTSCENES", 0),
	CH("CUTSCENE BLUR", "XRC_CUTSCENE_BLUR", v10, n_onoff, 0, 0),
	CH("COLORS", "XRC_MOVIE_COLORS", v_col, n_col, 0, 0),
	NUM("BRIGHTNESS", "XRC_MOVIE_BRIGHTNESS", 50, 150, 5, 100, 0),
	NUM("CONTRAST", "XRC_MOVIE_CONTRAST", 50, 150, 5, 100, 0),
	NUM("SATURATION", "XRC_MOVIE_SATURATION", 50, 150, 5, 100, 0),
	HEAD("BOOSTERS", MF_BOOST),
	{MI_SPEED, MF_BOOST, "SPEED", 0, 0, 0, 0, 0, 0, 0, 0, 0}, /* (a slider, 1x..8x by 0.25x: xrc_boost_speed) */
	{MI_BOOST, MF_BOOST, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0},
	{MI_BOOST, MF_BOOST, 0, 0, 0, 0, 2, 0, 0, 0, 0, 0}, {MI_BOOST, MF_BOOST, 0, 0, 0, 0, 3, 0, 0, 0, 0, 0},
	{MI_BOOST, MF_BOOST, 0, 0, 0, 0, 4, 0, 0, 0, 0, 0},
#if XRC_GAME_FF13
	{MI_BOOST, MF_BOOST, 0, 0, 0, 0, 5, 0, 0, 0, 0, 0}, {MI_BOOST, MF_BOOST, 0, 0, 0, 0, 6, 0, 0, 0, 0, 0}, /* (F9, F10: FF13's; XIII-2 has F1-F4, F8) */
#endif
	{MI_CLOSE, 0, "CLOSE", 0, 0, 0, 0, 0, 0, 0, 0, 0},
	{MI_QUIT, 0, "QUIT GAME", 0, 0, 0, 0, 0, 0, 0, 0, 0}, /* (twice: the first press asks -- then as the window's closing: xrc_exit_now) */
};
#define NITEMS ((int)(sizeof items / sizeof items[0]))
_Static_assert(NITEMS <= XRC_MENU_PAGE_ROWS, "every menu item must fit on the page (XRC_MENU_PAGE_ROWS)");
/* (MI_BOOST: nv is the booster -- xrc_boost_press bit, its line in the boosters' note + 1) */

static pthread_mutex_t mlock = PTHREAD_MUTEX_INITIALIZER;
static volatile int m_open;
static int m_sel = -1, m_first, m_rows = 1, m_src; /* (m_src: what was used last -- 0 keys, 1 a controller, 2 touch) */
static unsigned m_ver;
static char *m_start[NITEMS]; /* (MF_NEXT: the value the game started with -- '*' while it differs) */
static int m_aa_start = -1;
static int m_said_save;
static int m_quit; /* (MI_QUIT: 1 asked once, 2 chosen -- the game ended once the lock is let go: quit_check) */
/* the drawn lines: each one's item (-1 none), where they were drawn */
static int m_line_item[XRC_MENU_PAGE_ROWS + 2], m_nlines; /* (+ the plain box's title and hint) */
static struct { int x0, y0, w, lh, top, sw, sh; } m_geo;
static struct { int down, drag, first0; float y0; } m_touch;
static int m_auto, m_suppress, m_settings_up; /* (m_auto: this open is the game's Settings screen's; m_suppress: it was closed -- not again until that screen's own is) */
static int m_ms_n, m_ms_w, m_ms_h, m_ms_drag = -1; /* (m_ms_drag: the slider a press is dragging) */
static float m_ms_x, m_ms_y, m_ms_t, m_ms_px, m_ms_py; /* (the pointer, where it was, and the dragged slider's last place) */
static XrcMenuHit m_ms_hit[XRC_MENU_PAGE_ROWS];

#if defined(__ANDROID__) || defined(XRC_IOS)
#include "xrc_touch.h"
#endif
static int visible(const MItem *it) {
	if ((it->flags & MF_LSFG) && (!xrc_lsfg_state || !xrc_lsfg_state())) return 0;
#if defined(__ANDROID__) || defined(XRC_IOS)
	if ((it->kind == MI_TOUCHED || (it->flags & MF_TOUCH)) && !xrc_touch_on()) return 0; /* (XRC_TOUCH=0: no touch controls) */
#endif
	if ((it->flags & MF_BOOST) && !xrc_boost_on()) return 0;
#if XRC_GAME_FF13
	if ((it->flags & MF_AIRSHIP) && !xrc_airship_can_return()) return 0;
	if ((it->flags & MF_QSAVE) && !xrc_qsave_have()) return 0;
#endif
#ifdef RES_ROWS
	if (it->kind == MI_RES && r_auto) return 0;
#endif
	if (it->flags & MF_HDR) { const char *e = xrc_getenv("XRC_HDR"); if (!(e && atoi(e) > 0)) return 0; }
	if ((it->flags & MF_MULTI) && xrc_display_count < 2) return 0; /* (vk_d3d9.c disp_log counts them) */
	if (it->flags & MF_STRETCH) { /* (Stretch To Fill on, and a window: Window Size) */
		const char *s = xrc_getenv("XRC_STRETCH"), *f = xrc_getenv("XRC_FULLSCREEN");
		if (!(s && atoi(s) != 0) || (f && atoi(f) > 0)) return 0;
	}
	return 1;
}
static int selectable(int i) { return i >= 0 && i < NITEMS && items[i].kind != MI_HEAD && visible(&items[i]); }

/* ---------------------------------------------------------------------------------------- values */
static int choice_of(const MItem *it, const char *e) {
	int k;
	if (!e || !*e) return it->def;
	for (k = 0; k < it->nv; k++) if (!strcmp(e, it->vals[k])) return k;
	if (!strcmp(it->key, "XRC_FPS") && !strcmp(e, "max")) return 2;
	if (!strcmp(it->key, "XRC_MOVIE_COLORS") && !strcmp(e, "0")) return 1;
	for (k = 0; k < it->nv; k++) if ((e[0] >= '0' && e[0] <= '9') && atoi(e) == atoi(it->vals[k]) && it->vals[k][0] >= '0' && it->vals[k][0] <= '9') return k;
	if (it->vals == v01) return atoi(e) > 0; /* (a flag: anything but 0 on) */
	if (it->vals == v_aniso) return atoi(e) >= 2;
	if (it->vals == v10) return atoi(e) == 0;
	return it->def;
}
static int choice_ok(const MItem *it, int k) { /* (a choice that would do nothing is not offered: PlayStation / Xbox without the icons) */
	return it->vals != v_btn || (strcmp(v_btn[k], "ps") && strcmp(v_btn[k], "xb")) || xrc_bbi_have();
}
static int choice_index(const MItem *it) {
	int k = choice_of(it, xrc_getenv(it->key)), j;
	if (!choice_ok(it, k)) for (j = 0; j < it->nv; j++) if (!strcmp(it->vals[j], "generic")) return j; /* (what the game shows then) */
	return k;
}
static int num_value(const MItem *it) {
	const char *e = xrc_getenv(it->key);
	int v = e && *e ? atoi(e) : it->def;
	return v < it->lo ? it->lo : v > it->hi ? it->hi : v;
}
static void num_text(const MItem *it, char *o, size_t n) { /* ("100%", nits bare, a factor "0.80X") */
	int v = num_value(it);
	if (it->flags & MF_TOUCH) snprintf(o, n, "%d.%02dX", v / 100, v % 100);
	else snprintf(o, n, "%d%s", v, strstr(it->label, "NITS") ? "" : "%");
}
/* anti-aliasing: 0 off, 1-3 FXAA 2x / 4x / 8x, 4 TAA, 5 FSR 3.1, 6 FSR 4, 7 DLSS, 8 MSAA -- from XRC_FXAA / XRC_TAA / XRC_FSR /
 * XRC_DLSS. MSAA is the game's own (-MSAA=N in XRC_GAME_ARGS, the launcher's Method MSAA): XRC_FXAA empty or unset with it;
 * Off is XRC_FXAA=1 (the launcher's Quality 1) -- so the launcher tells them apart (cfg_import) */
#define NAA 9
static char aa_msaa_name[16] = "MSAA";
static const char *const aa_names[NAA] = {"OFF", "FXAA 2X", "FXAA 4X", "FXAA 8X", "TAA", "FSR 3.1", "FSR 4.1 / LITE", "DLSS", aa_msaa_name}; /* (FSR 4.1 / Lite: AMD's DLL picks the model by GPU) */
static int m_msaa_start; /* (-MSAA=N at the start) */
static int envi(const char *k) { const char *e = xrc_getenv(k); return e && *e ? atoi(e) : 0; }
static int aa_mode(void) {
	int f = envi("XRC_FXAA");
	if (envi("XRC_DLSS") > 0) return 7;
	if (envi("XRC_FSR") == 4) return 6;
	if (envi("XRC_FSR") > 0) return 5;
	if (envi("XRC_TAA") > 0) return 4;
	if (f >= 2) return f >= 8 ? 3 : f >= 4 ? 2 : 1;
	{ const char *e = xrc_getenv("XRC_FXAA"); if (e && *e) return 0; }
	return m_msaa_start > 1 ? 8 : 0;
}
/* the modes offered: off, FXAA, TAA (not on Android, as the launcher), and the game's own at the start when it was FSR /
 * DLSS (those need the files the launcher found: no other) */
static int aa_ok(int m) {
#if defined(__ANDROID__) || defined(XRC_IOS)
	if (m >= 4) return 0;
#endif
	return m <= 4 || m == m_aa_start; /* (MSAA too: only the start's) */
}
static int aa_next(int m, int d) {
	int k;
	for (k = 0; k < NAA; k++) { m = (m + d + NAA) % NAA; if (aa_ok(m)) return m; }
	return 0;
}
static void aa_set(int m) {
	static const char *const fx[4] = {"1", "2", "4", "8"};
	xrc_setenv("XRC_FXAA", m <= 3 ? fx[m] : m == 8 ? "" : "0", 1);
	xrc_setenv("XRC_TAA", m == 4 ? "1" : "0", 1);
	xrc_setenv("XRC_FSR", m == 5 ? "1" : m == 6 ? "4" : "0", 1);
	xrc_setenv("XRC_DLSS", m == 7 ? "1" : "0", 1);
}
/* '*': applies at the next start (FSR / DLSS, to or from: their libraries, set up once) */
static int aa_pending(void) { int m = aa_mode(); return m != m_aa_start && (m >= 5 || m_aa_start >= 5); }
static int pending(int i) {
	const MItem *it = &items[i];
	const char *e;
	if (it->kind == MI_AA) return aa_pending();
#ifdef RES_ROWS
	if (it->kind == MI_ASPECT || it->kind == MI_RES) return !r_wait && (r_auto != r_auto0 || (!r_auto && (r_w != r_w0 || r_h != r_h0)));
#endif
	if (!(it->flags & MF_NEXT)) return 0;
	e = xrc_getenv(it->key);
	if (it->kind == MI_CHOICE) return choice_of(it, e) != choice_of(it, m_start[i]);
	return strcmp(e ? e : "", m_start[i] ? m_start[i] : "") != 0;
}
static void init_once(void) {
	static int done;
	int i;
	if (done) return;
	done = 1;
	for (i = 0; i < NITEMS; i++) if (items[i].flags & MF_NEXT) { const char *e = xrc_getenv(items[i].key); m_start[i] = strdup(e ? e : ""); }
	{ /* (the game's MSAA: -MSAA=N in its arguments) */
		const char *a = xrc_getenv("XRC_GAME_ARGS"), *p = a ? strstr(a, "-MSAA=") : 0;
		m_msaa_start = p ? atoi(p + 6) : 0;
		if (m_msaa_start > 1) snprintf(aa_msaa_name, sizeof aa_msaa_name, "MSAA %dX", m_msaa_start);
	}
	m_aa_start = aa_mode();
#ifdef RES_ROWS
	{ /* (the resolution the game runs at: XRC_RESOLUTION, as vk_d3d9.c auto_apply measured it with Auto; else -Width= / -Height=) */
		const char *e = xrc_getenv("XRC_RESOLUTION"), *a = xrc_getenv("XRC_GAME_ARGS"), *p;
		if (!e || sscanf(e, "%dx%d", &r_w, &r_h) != 2 || r_w < 320 || r_h < 200) {
			r_w = 1280; r_h = 720;
			if (a && (p = strstr(a, "-Width="))) r_w = atoi(p + 7);
			if (a && (p = strstr(a, "-Height="))) r_h = atoi(p + 8);
		}
		r_auto = xrc_vk_res_auto(-1) > 0;
		r_w0 = r_w; r_h0 = r_ref = r_h; r_auto0 = r_auto;
	}
#endif
}

/* ---------------------------------------------------------------------------------------- the .cfg */
/* the keys written: each the menu changed (KEY=value lines replaced, or added at the end; the others kept as they were),
 * and XRC_MENU_KEYS=their names (with those of the line already there): the launcher takes those -- and only those -- back
 * into its settings (launcher/options.odin cfg_import), then writes the .cfg without the line */
#define NSAVE 64
static const char *m_saved[NSAVE];
static int m_nsaved;
static void save_key(const char *k) {
	int i;
	for (i = 0; i < m_nsaved; i++) if (!strcmp(m_saved[i], k)) return;
	if (m_nsaved < NSAVE) m_saved[m_nsaved++] = k;
}
/* tmp (written and closed) made path: a rename; else its bytes written over path in place; else path removed and
 * tmp renamed to it -- Android's shared storage (Android/data/<app>/files) may refuse the app's rename over a file
 * another of the system's users put there (adb push, a file manager): 2026-12-21, the F1 menu's changes lost at each
 * start on a phone whose ff13.cfg had been pushed. 1: done (tmp gone); 0: not (the reason logged, tmp removed) */
static __attribute__((unused)) int replace_file(const char *tmp, const char *path, const char *who) {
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
/* a key's value for the .cfg: the environment's -- the resolution chosen, which is not (above) */
static const char *cfg_val(const char *k) {
#ifdef RES_ROWS
	if (!strcmp(k, "XRC_RESOLUTION")) return r_text;
#endif
	return xrc_getenv(k);
}
static void cfg_write(void) {
	char tmp[4200], *old = 0, *out, *p;
	size_t nold = 0, cap, n = 0;
	unsigned char done[NSAVE];
	char keys[2048];
	size_t nk = 0;
	FILE *f;
	int i;
	if (!xrc_cfg_path[0] || !m_nsaved) return;
	if ((f = fopen(xrc_cfg_path, "rb"))) {
		long l;
		if (fseek(f, 0, SEEK_END) == 0 && (l = ftell(f)) > 0 && l < (1 << 22) && fseek(f, 0, SEEK_SET) == 0 && (old = (char *)malloc((size_t)l + 1))) {
			nold = fread(old, 1, (size_t)l, f);
			old[nold] = 0;
		}
		fclose(f);
	}
	cap = nold + 8192; /* (the lines replaced or added: NSAVE at most, and the keys line) */
	if (!(out = (char *)malloc(cap))) { free(old); return; }
	memset(done, 0, sizeof done);
	keys[0] = 0;
	for (i = 0; i < m_nsaved; i++) nk += (size_t)snprintf(keys + nk, sizeof keys - nk, "%s%s", nk ? "," : "", m_saved[i]);
	for (p = old; p && *p; ) {
		char *eol = strchr(p, '\n'), *eq = strchr(p, '=');
		size_t ll = eol ? (size_t)(eol - p + 1) : strlen(p);
		int hit = -1;
		if (eq && (!eol || eq < eol) && p[0] != '#')
			for (i = 0; i < m_nsaved; i++) if (strlen(m_saved[i]) == (size_t)(eq - p) && !memcmp(p, m_saved[i], (size_t)(eq - p))) { hit = i; break; }
		if (eq && (!eol || eq < eol) && eq - p == 13 && !memcmp(p, "XRC_MENU_KEYS", 13)) { /* (the earlier sessions' keys: kept in the new line) */
			char *q = eq + 1;
			while (q < p + ll && *q != '\n' && *q != '\r') {
				char k[64];
				size_t kl = 0;
				while (q < p + ll && *q != ',' && *q != '\n' && *q != '\r') { if (kl < sizeof k - 1) k[kl++] = *q; q++; }
				k[kl] = 0;
				if (*q == ',') q++;
				if (kl) { char pat[70]; snprintf(pat, sizeof pat, ",%s,", k); { char cur[2100]; snprintf(cur, sizeof cur, ",%s,", keys); if (!strstr(cur, pat) && nk + kl + 2 < sizeof keys) nk += (size_t)snprintf(keys + nk, sizeof keys - nk, "%s%s", nk ? "," : "", k); } }
			}
			p += ll;
			continue;
		}
		if (hit < 0) { memcpy(out + n, p, ll); n += ll; if (!eol && ll && p[ll - 1] != '\n') out[n++] = '\n'; }
		else if (!done[hit]) {
			const char *v = cfg_val(m_saved[hit]);
			n += (size_t)snprintf(out + n, cap - n, "%s=%s\n", m_saved[hit], v ? v : "");
			done[hit] = 1;
		} /* (a second line of the key: dropped) */
		p += ll;
	}
	for (i = 0; i < m_nsaved; i++)
		if (!done[i]) { const char *v = cfg_val(m_saved[i]); n += (size_t)snprintf(out + n, cap - n, "%s=%s\n", m_saved[i], v ? v : ""); }
	n += (size_t)snprintf(out + n, cap - n, "XRC_MENU_KEYS=%s\n", keys);
	free(old);
	snprintf(tmp, sizeof tmp, "%s.tmp", xrc_cfg_path);
	if ((f = fopen(tmp, "wb"))) {
		int ok = fwrite(out, 1, n, f) == n;
		ok = fclose(f) == 0 && ok;
#ifdef _WIN32
		ok = ok && MoveFileExA(tmp, xrc_cfg_path, MOVEFILE_REPLACE_EXISTING);
#else
		if (!ok) remove(tmp);
		else ok = replace_file(tmp, xrc_cfg_path, "menu");
#endif
		if (!ok) remove(tmp);
		if (!m_said_save++ || !ok) xrc_log("xrc: menu: %s %s\n", ok ? "the options written to" : "could not write", xrc_cfg_path);
	} else if (!m_said_save++) xrc_log("xrc: menu: could not write %s\n", tmp);
	free(out);
}

/* ---------------------------------------------------------------------------------------- changes */
/* closing: the next automatic open waits until the game's own Settings screen has closed too */
static int dl_item = -1, dl_n, dl_sel, dl_top, dl_cur; /* (the open list of choices: its row's item, -1 none; dl_val: what each choice is to change() */
static short dl_val[160];
static int dl_pick = -1; /* (change(): this choice, not the next one) */
static void menu_close_locked(void) {
	m_open = 0;
	dl_item = -1;
	m_quit = 0;
	m_ms_drag = -1;
	if (m_auto) { m_auto = 0; m_suppress = 1; }
}
/* ---------------------------------------------------------------------------------------- changes */
static void spd_step(int d, int shown); /* (the Boosters' hotkeys, below) */
#ifdef RES_ROWS
static void res_save(void) {
	if (r_auto) snprintf(r_text, sizeof r_text, "auto"); else snprintf(r_text, sizeof r_text, "%dx%d", r_w, r_h);
	save_key("XRC_RESOLUTION");
	cfg_write();
}
static void res_change(int aspect, int d) {
	int g = res_group(), k, live = xrc_res_live() && !(m_aa_start >= 5 && m_aa_start <= 7), was = r_auto;
	if (aspect) {
		int from = g;
		g = dl_pick >= 0 ? dl_pick : (g + d + RG_N) % RG_N;
		r_auto = g == RG_AUTO;
		if (!r_auto) { k = res_near(g, from); r_w = r_size[k].w; r_h = r_size[k].h; }
	} else {
		if (g == RG_AUTO) return;
		if (dl_pick >= 0) k = dl_pick;
		else if ((k = res_find(r_w, r_h)) >= 0) do k = r_from[g] + (k - r_from[g] + d + r_to[g] - r_from[g]) % (r_to[g] - r_from[g]); while (!res_ok(k));
		else k = res_near(g, g);
		r_w = r_size[k].w; r_h = r_ref = r_size[k].h;
	}
	if (r_auto) xrc_log("xrc: menu: resolution AUTO%s\n", live ? "" : " (at the next start)");
	else xrc_log("xrc: menu: resolution %dx%d%s\n", r_w, r_h, live ? "" : " (at the next start)");
	if (!live) { r_wait = 0; res_save(); return; }
	if (r_auto != was || r_auto != r_auto0) xrc_vk_res_auto(r_auto);
	if (r_auto) { xrc_res_ask(0, 0); r_wait = 0; r_auto0 = 1; res_save(); } /* (vk_d3d9.c xrc_live_res_poll takes it from here) */
	else { r_wait = 1; xrc_res_ask((unsigned)r_w, (unsigned)r_h); }
}
/* (hle_d3d9.c, the game's thread) the size asked for: 1 the game draws at it, 0 not now -- at the next start, -1 no room */
void xrc_menu_res_done(int how) {
	pthread_mutex_lock(&mlock);
	if (r_wait) {
		unsigned w, h;
		r_wait = 0;
		if (how >= 0) {
			if (how) { r_w0 = r_w; r_h0 = r_h; r_auto0 = 0; }
			res_save();
		} else {
			char t[40];
			snprintf(t, sizeof t, "%d x %d", r_w, r_h);
			xrc_res_size(&w, &h);
			r_w = r_w0 = (int)w; r_h = r_h0 = r_ref = (int)h; r_auto0 = 0;
			res_save();
			xrc_toast_note(t, "Not enough graphics memory for this resolution.");
		}
		m_ver++;
	}
	pthread_mutex_unlock(&mlock);
}
#else
void xrc_menu_res_done(int how) { (void)how; }
#endif
static void change(int i, int d) { /* (d: -1 / +1; mlock held) */
	MItem *it = &items[i];
	char b[16];
#ifdef RES_ROWS
	if (it->kind == MI_ASPECT || it->kind == MI_RES) { res_change(it->kind == MI_ASPECT, d); return; }
#endif
	if (it->kind == MI_CHOICE) {
		int k = dl_pick >= 0 && dl_pick < it->nv ? dl_pick : (choice_index(it) + d + it->nv) % it->nv;
		while (!choice_ok(it, k)) k = (k + d + it->nv) % it->nv;
		xrc_setenv(it->key, it->vals[k], 1);
		if (!(it->flags & MF_NOSAVE)) save_key(it->key);
		xrc_log("xrc: menu: %s %s (%s=%s)\n", it->label, it->names[k], it->key, it->vals[k]);
	} else if (it->kind == MI_NUM) {
		int v = num_value(it) + d * it->step;
		if (v < it->lo) v = it->lo;
		if (v > it->hi) v = it->hi;
		snprintf(b, sizeof b, "%d", v);
		xrc_setenv(it->key, b, 1);
		save_key(it->key);
		xrc_log("xrc: menu: %s %d (%s)\n", it->label, v, it->key);
	} else if (it->kind == MI_AA) {
		int m = dl_pick >= 0 ? dl_pick : aa_next(aa_mode(), d);
		aa_set(m);
		save_key("XRC_FXAA"); save_key("XRC_TAA"); save_key("XRC_FSR"); save_key("XRC_DLSS");
		xrc_log("xrc: menu: anti-aliasing %s%s\n", aa_names[m], aa_pending() ? " (at the next start)" : "");
	} else if (it->kind == MI_SPEED) { /* (the Boosters' game speed asked for: not the .cfg's -- they start off each time; the Speedhack mode decides when it applies) */
		spd_step(d, 0);
		return;
	} else if (it->kind == MI_BOOST) {
		__atomic_fetch_or(&xrc_boost_press, 1u << it->nv, __ATOMIC_SEQ_CST);
		return;
	} else if (it->kind == MI_CLOSE) {
		menu_close_locked();
		return;
#if XRC_GAME_FF13
	} else if (it->kind == MI_AIRSHIP) {
		xrc_airship_return();
		xrc_log("xrc: menu: airship: return to Orphan's Cradle\n");
		menu_close_locked();
		return;
	} else if (it->kind == MI_QSAVE || it->kind == MI_QLOAD) { /* (an empty slot's load says so) */
		if (d < 0) return;
		xrc_qsave_ask(it->kind == MI_QLOAD);
		xrc_log("xrc: menu: quick %s, slot %d\n", it->kind == MI_QLOAD ? "load" : "save", xrc_qsave_slot());
		menu_close_locked();
		return;
	} else if (it->kind == MI_QROT) {
		xrc_qsave_rot_step(xrc_qsave_slot(), dl_pick >= 0 ? dl_pick - xrc_qsave_rot(xrc_qsave_slot()) : d);
		xrc_log("xrc: menu: slot %d, rotation index %d\n", xrc_qsave_slot(), xrc_qsave_rot(xrc_qsave_slot()));
		return;
#endif
#if defined(__ANDROID__) || defined(XRC_IOS)
	} else if (it->kind == MI_TOUCHED) {
		menu_close_locked();
		xrc_touch_edit(1);
		return;
#endif
	} else if (it->kind == MI_QUIT) {
		m_quit = d < 0 ? 0 : m_quit ? 2 : 1; /* (left: not asked) */
#ifdef RES_ROWS
		if (m_quit == 2 && r_wait) res_save(); /* (chosen a moment ago: at the next start) */
#endif
		xrc_log("xrc: menu: quit%s\n", m_quit == 2 ? "" : " (asked)");
		return;
	} else return;
	if (it->apply) it->apply();
	cfg_write();
}
static void move(int d) {
	int k, i = m_sel;
	m_quit = 0;
	for (k = 0; k < NITEMS; k++) {
		i = (i + d + NITEMS) % NITEMS;
		if (selectable(i)) { m_sel = i; return; }
	}
}
/* Left / Right (keys, d-pad, stick): the row's value -- but CLOSE and QUIT GAME are two buttons beside each other at the
 * page's foot, CLOSE at the left: there they move between the two, and only Enter / Space / A presses one. (Until
 * 2026-12-23 Left and Right pressed them too: Down reaches CLOSE first, and Right, toward QUIT GAME, closed the menu) */
static void side(int d) {
	int k = m_sel >= 0 ? items[m_sel].kind : MI_HEAD, j;
	if (k == MI_QSAVE || k == MI_QLOAD) return; /* (Enter / A only: a save or a load is never made by a stick's side) */
	if (k != MI_CLOSE && k != MI_QUIT) { change(m_sel, d); return; }
	m_quit = 0;
	j = m_sel + (k == MI_CLOSE ? 1 : -1);
	if ((d > 0) == (k == MI_CLOSE) && selectable(j) && items[j].kind == (k == MI_CLOSE ? MI_QUIT : MI_CLOSE)) m_sel = j;
}
/* the first row of the previous / next section (the page's cards: Page Up / Down) */
static void section_jump(int d) {
	int i, k;
	m_quit = 0;
	i = m_sel;
	for (k = 0; k < NITEMS; k++) { /* (to the head of this section first, then on by d) */
		if (i < 0 || i >= NITEMS) break;
		if (items[i].kind == MI_HEAD && visible(&items[i])) break;
		i--;
	}
	if (i < 0) i = 0;
	if (d < 0 && m_sel != i + 1 && selectable(i + 1)) { m_sel = i + 1; return; } /* (Page Up from inside a section: its first row) */
	for (k = 0; k < NITEMS; k++) {
		i = (i + (d < 0 ? -1 : 1) + NITEMS) % NITEMS;
		if (items[i].kind == MI_HEAD && visible(&items[i]) && selectable(i + 1)) { m_sel = i + 1; return; }
	}
}
static void fix_sel(void) {
	if (!selectable(m_sel)) { m_sel = -1; move(1); }
	if (dl_item >= 0 && (dl_item != m_sel || !selectable(dl_item))) dl_item = -1;
}
/* ---- the list of a row's choices (White issue #99): Enter, Space, A or a click on the value's middle opens it; Up / Down
 * and the mouse mark one, Enter / A / a click takes it -- once, not every one on the way as Left / Right do (a resolution
 * between two is not drawn at) --, Escape / B / a click off it closes it. Rows with two choices are switched, as before.
 * Not on the plain box (the theme not there: xrc_menu_mouse_ready) */
#define DL_MAX ((int)(sizeof dl_val / sizeof dl_val[0]))
static int dl_fill(int i) { /* (the choices of item i into dl_val, the one in force into dl_cur; their number) */
	const MItem *it = &items[i];
	int n = 0, k;
	dl_cur = -1;
	if (it->kind == MI_CHOICE) {
		int c = choice_index(it);
		for (k = 0; k < it->nv && n < DL_MAX; k++) if (choice_ok(it, k)) { if (k == c) dl_cur = n; dl_val[n++] = (short)k; }
	} else if (it->kind == MI_AA) {
		int c = aa_mode();
		for (k = 0; k < NAA; k++) if (k == c || aa_ok(k)) { if (k == c) dl_cur = n; dl_val[n++] = (short)k; }
	}
#ifdef RES_ROWS
	else if (it->kind == MI_ASPECT) { for (k = 0; k < RG_N; k++) dl_val[n++] = (short)k; dl_cur = res_group(); }
	else if (it->kind == MI_RES) {
		int g = res_group(), at = res_find(r_w, r_h);
		if (g != RG_AUTO) for (k = r_from[g]; k < r_to[g] && n < DL_MAX; k++) if (res_ok(k)) { if (k == at) dl_cur = n; dl_val[n++] = (short)k; }
	}
#endif
#if XRC_GAME_FF13
	else if (it->kind == MI_QROT) { for (k = 0; k < 4; k++) dl_val[n++] = (short)k; dl_cur = xrc_qsave_rot(xrc_qsave_slot()); }
#endif
	return n;
}
static void dl_name(int i, int v, char *o, size_t n) {
	const MItem *it = &items[i];
	if (it->kind == MI_CHOICE) snprintf(o, n, "%s", it->names[v]);
	else if (it->kind == MI_AA) snprintf(o, n, "%s", aa_names[v]);
#ifdef RES_ROWS
	else if (it->kind == MI_ASPECT) snprintf(o, n, "%s", r_names[v]);
	else if (it->kind == MI_RES) snprintf(o, n, "%dX%d", r_size[v].w, r_size[v].h);
#endif
#if XRC_GAME_FF13
	else if (it->kind == MI_QROT) snprintf(o, n, "%d", v);
#endif
	else o[0] = 0;
}
static void dl_show(void) { /* (the marked one in sight) */
	int r = dl_n < XRC_MENU_DROP_ROWS ? dl_n : XRC_MENU_DROP_ROWS;
	if (dl_sel < 0) dl_sel = 0;
	if (dl_sel >= dl_n) dl_sel = dl_n - 1;
	if (dl_top > dl_sel) dl_top = dl_sel;
	if (dl_top < dl_sel - r + 1) dl_top = dl_sel - r + 1;
	if (dl_top > dl_n - r) dl_top = dl_n - r;
	if (dl_top < 0) dl_top = 0;
}
static void press(int i) { /* (Enter / A on item i: its list, or -- a switch, a number, a button -- its change) */
	if (m_ms_n > 0 && i >= 0 && i < NITEMS && (dl_n = dl_fill(i)) > 2) {
		dl_item = i; dl_sel = dl_cur < 0 ? 0 : dl_cur; dl_top = dl_sel - XRC_MENU_DROP_ROWS / 2;
		dl_show();
		return;
	}
	change(i, 1);
}
static void dl_take(void) {
	int i = dl_item, k = dl_sel;
	dl_item = -1;
	if (i < 0 || k < 0 || k >= dl_n || k == dl_cur) return;
	dl_pick = dl_val[k];
	change(i, 1);
	dl_pick = -1;
}
static int hit_ok(int k) { return dl_item >= 0 ? m_ms_hit[k].item >= XRC_MENU_DROP_ITEM : m_ms_hit[k].item < XRC_MENU_DROP_ITEM; } /* (the list open: only its rows) */
/* (called with the lock let go: the game ended as when its window is closed -- sound stopped, the logs flushed) */
static void quit_check(void) {
	if (__atomic_load_n(&m_quit, __ATOMIC_ACQUIRE) != 2) return;
	xrc_log("xrc: menu: the game ends (QUIT GAME)\n");
	xrc_exit_now(0);
}
void xrc_menu_set(const char *key, const char *val) {
	pthread_mutex_lock(&mlock);
	init_once();
	xrc_setenv(key, val, 1);
	save_key(key);
	xrc_log("xrc: menu: %s=%s\n", key, val);
	cfg_write();
	m_ver++;
	pthread_mutex_unlock(&mlock);
}
int xrc_menu_is_open(void) { return __atomic_load_n(&m_open, __ATOMIC_ACQUIRE); }
int xrc_menu_over_settings(void) { return __atomic_load_n(&m_open, __ATOMIC_ACQUIRE) && __atomic_load_n(&m_auto, __ATOMIC_ACQUIRE); }
void xrc_menu_show(int on) {
	pthread_mutex_lock(&mlock);
	init_once();
	if (on && !m_open) { fix_sel(); m_src = 0; xrc_log("xrc: menu: open\n"); }
	if (!on && m_auto) { m_auto = 0; __atomic_store_n(&m_suppress, 1, __ATOMIC_RELEASE); } /* (closed: the game's own Settings screen is what shows) */
	m_quit = 0;
	dl_item = -1;
	if (!on) m_ms_drag = -1;
	__atomic_store_n(&m_open, on ? 1 : 0, __ATOMIC_RELEASE);
	m_touch.down = 0;
	m_ver++;
	pthread_mutex_unlock(&mlock);
}
void xrc_menu_nav(int what) {
	pthread_mutex_lock(&mlock);
	m_src = 1;
	if (m_open) {
		fix_sel();
		if (dl_item >= 0) switch (what) {
		case XRC_MN_UP: dl_sel = (dl_sel + dl_n - 1) % dl_n; dl_show(); break;
		case XRC_MN_DOWN: dl_sel = (dl_sel + 1) % dl_n; dl_show(); break;
		case XRC_MN_SECT_PREV: dl_sel -= XRC_MENU_DROP_ROWS; dl_show(); break;
		case XRC_MN_SECT_NEXT: dl_sel += XRC_MENU_DROP_ROWS; dl_show(); break;
		case XRC_MN_OK: dl_take(); break;
		case XRC_MN_BACK: case XRC_MN_LEFT: dl_item = -1; break;
		} else switch (what) {
		case XRC_MN_UP: move(-1); break;
		case XRC_MN_DOWN: move(1); break;
		case XRC_MN_LEFT: side(-1); break;
		case XRC_MN_RIGHT: side(1); break;
		case XRC_MN_OK: press(m_sel); break;
		case XRC_MN_BACK: menu_close_locked(); break;
		case XRC_MN_SECT_PREV: section_jump(-1); break;
		case XRC_MN_SECT_NEXT: section_jump(1); break;
		}
	}
	m_ver++;
	pthread_mutex_unlock(&mlock);
	quit_check();
}
/* SDL scancodes: F1-F12 58-69, Right 79, Left 80, Down 81, Up 82, Enter 40, Escape 41, Backspace 42, Space 44, Home 74,
 * Page Up 75, End 77, Page Down 78, keypad Enter 88 */
/* ---------------------------------------------------------------------------------------- the Boosters' hotkeys */
/* (2026-12-18 user: the Boosters' keys back, in the launchers' Input Map, the old F keys by default; then the Speedhack
 * button and its mode, and a controller button for any of them.) XRC_BOOST_HOTKEYS = "id=key,...": a key is an SDL
 * scancode, "pad:NAME" a controller input (the Input Map's names: a b x y lb rb back start ls rs up down left right lt rt
 * -- on a phone the touch controls are the controller), 0 none. Ids: speedup / speeddown the game speed by 0.25x (1x..8x,
 * the menu's slider), timeup / timedown LIGHTNING RETURNS' Time Hack by 0.25x (0x..4x), b1..b6 the game's boosters
 * (xrc_boost_press bits 1..6, its menu rows' order), speedhack the Speedhack button (XRC_SPEED_MODE below). Without it the
 * keys of before: F2-F4 b1-b3, F8-F10 b4-b6. Only with Boosters on (XRC_BOOST=1); a hotkey is the Boosters' then, not the
 * game's (a controller input that is one reads as let go -- hle_dinput.c pm_raw). A press shows the states at the top left
 * (xrc_osd_hot). The same in WhiteRecomp, AlbaRecomp and WeissRecomp */
enum { HOT_N = 11, HOT_SPEEDHACK = 10 };
static const char *const hot_ids[HOT_N] = {"speedup", "speeddown", "timeup", "timedown", "b1", "b2", "b3", "b4", "b5", "b6", "speedhack"};
static unsigned char hot_sc[HOT_N] = {0, 0, 0, 0, 59, 60, 61, 65, 66, 67, 0};
static unsigned char hot_pad[HOT_N]; /* (a controller input + 1: the Input Map's numbering) */
unsigned xrc_boost_pad_eat; /* (the controller inputs that are hotkeys, bits: never the game's) */
static pthread_once_t hot_once = PTHREAD_ONCE_INIT;
static int pad_input_id(const char *s, size_t n) {
	static const char *const names[16] = {"a", "b", "x", "y", "lb", "rb", "back", "start", "ls", "rs", "up", "down", "left", "right", "lt", "rt"};
	int k;
	for (k = 0; k < 16; k++) if (strlen(names[k]) == n && !memcmp(names[k], s, n)) return k;
	return -1;
}
/* The Speedhack mode -- XRC_SPEED_MODE: "always" (default, as before: the menu's speed all the time), "toggle" (a press
 * switches between 1x and it), "hold" (it while the button is held, 1x otherwise), "cycle" (a press: 1x 2x 4x 8x, then 1x
 * again; the menu's slider sets it too). The menu's slider is the speed asked for (spd_set); xrc_boost_speed the one the
 * game runs at, which the game thread takes once a frame. */
static pthread_mutex_t spd_m = PTHREAD_MUTEX_INITIALIZER;
static int spd_mode = -1, spd_set = -1, spd_on;
static unsigned spd_held; /* (hold: 1 the key, 2 the controller) */
static const char *const spd_names[4] = {"always", "toggle", "hold", "cycle 1/2/4/8"};
static void spd_init_locked(void) {
	if (spd_set < 0) spd_set = __atomic_load_n(&xrc_boost_speed, __ATOMIC_ACQUIRE);
	if (spd_mode < 0) {
		const char *e = xrc_getenv("XRC_SPEED_MODE");
		spd_mode = !e ? 0 : !strcmp(e, "toggle") ? 1 : !strcmp(e, "hold") ? 2 : !strcmp(e, "cycle") ? 3 : 0;
		xrc_log("xrc: boosters: speedhack mode %s\n", spd_names[spd_mode]);
	}
}
static void spd_apply_locked(int shown) {
	int e = spd_mode == 1 ? (spd_on ? spd_set : 100) : spd_mode == 2 ? (spd_held ? spd_set : 100) : spd_set;
	if (e == __atomic_load_n(&xrc_boost_speed, __ATOMIC_ACQUIRE)) return;
	if (shown) __atomic_store_n(&xrc_osd_hot, 1u, __ATOMIC_RELEASE);
	__atomic_store_n(&xrc_boost_speed, e, __ATOMIC_RELEASE);
	xrc_log("xrc: boosters: game speed %d.%02dx (asked %d.%02dx, %s)\n", e / 100, e % 100, spd_set / 100, spd_set % 100, spd_names[spd_mode]);
}
/* the speed asked for (the menu's slider shows it) */
int xrc_boost_speed_value(void) {
	int v;
	pthread_mutex_lock(&spd_m);
	spd_init_locked();
	v = spd_set;
	pthread_mutex_unlock(&spd_m);
	return v;
}
/* the slider (the menu; speedup / speeddown): d steps of 0.25x */
static void spd_step(int d, int shown) {
	pthread_mutex_lock(&spd_m);
	spd_init_locked();
	spd_set += d * 25;
	if (spd_set < 100) spd_set = 100;
	if (spd_set > 800) spd_set = 800;
	spd_apply_locked(shown);
	pthread_mutex_unlock(&spd_m);
}
/* the Speedhack button: down (1) or up (0), from the key (src 1) or the controller (src 2) */
static void spd_button(int down, unsigned src) {
	pthread_mutex_lock(&spd_m);
	spd_init_locked();
	if (spd_mode == 2) { if (down) spd_held |= src; else spd_held &= ~src; }
	else if (down && spd_mode == 1) spd_on = !spd_on;
	else if (down && spd_mode == 3) spd_set = spd_set >= 800 ? 100 : spd_set >= 400 ? 800 : spd_set >= 200 ? 400 : 200;
	spd_apply_locked(1);
	pthread_mutex_unlock(&spd_m);
}
/* (focus lost: nothing held -- xrc_input_release_all) */
void xrc_boost_release_all(void) {
	pthread_mutex_lock(&spd_m);
	if (spd_held) { spd_held = 0; spd_apply_locked(0); }
	pthread_mutex_unlock(&spd_m);
}
static void hot_init(void) {
	const char *e = xrc_getenv("XRC_BOOST_HOTKEYS");
	int k;
	if (e) {
		memset(hot_sc, 0, sizeof hot_sc);
		while (*e) {
			const char *eq = strchr(e, '='), *end = strchr(e, ',');
			if (!end) end = e + strlen(e);
			if (eq && eq < end) {
				for (k = 0; k < HOT_N; k++) {
					if ((size_t)(eq - e) == strlen(hot_ids[k]) && !memcmp(e, hot_ids[k], (size_t)(eq - e))) {
						if (!strncmp(eq + 1, "pad:", 4)) { int p = pad_input_id(eq + 5, (size_t)(end - eq - 5)); hot_sc[k] = 0; hot_pad[k] = (unsigned char)(p >= 0 ? p + 1 : 0); }
						else { int sc = atoi(eq + 1); hot_sc[k] = (unsigned char)(sc > 0 && sc < 256 ? sc : 0); hot_pad[k] = 0; }
					}
				}
			}
			e = *end ? end + 1 : end;
		}
	}
	for (k = 0; k < HOT_N; k++) {
		if (hot_sc[k]) xrc_log("xrc: boosters: hotkey %s = key %d\n", hot_ids[k], hot_sc[k]);
		if (hot_pad[k]) { xrc_log("xrc: boosters: hotkey %s = controller input %d\n", hot_ids[k], hot_pad[k] - 1); if (xrc_boost_on()) xrc_boost_pad_eat |= 1u << (hot_pad[k] - 1); }
	}
}
static int menu_own_key(int sc) { /* (the open menu's keys (xrc_menu_key): never a hotkey there) */
	switch (sc) { case 82: case 81: case 75: case 78: case 74: case 77: case 80: case 79: case 40: case 88: case 44: case 41: case 42: return 1; }
	return 0;
}
static int hot_find(int sc) {
	int k;
	if (sc <= 0 || sc > 255 || !xrc_boost_on()) return -1;
	pthread_once(&hot_once, hot_init);
	for (k = 0; k < HOT_N; k++) if (hot_sc[k] == sc) return k;
	return -1;
}
#if defined(XRC_GAME_LR) && XRC_GAME_LR /* (Time Hack) */
static void hot_step(int *v, int d, int lo, int hi, const char *what) {
	int o = __atomic_load_n(v, __ATOMIC_ACQUIRE), n = o + d;
	if (n < lo) n = lo;
	if (n > hi) n = hi;
	if (n == o) return;
	__atomic_store_n(&xrc_osd_hot, 1u, __ATOMIC_RELEASE);
	__atomic_store_n(v, n, __ATOMIC_RELEASE);
	xrc_log("xrc: boosters: hotkey: %s %d.%02dx\n", what, n / 100, n % 100);
}
#endif
/* a hotkey pressed (down 1) or let go (0), from the key (src 1) or the controller (src 2) */
static void hot_do2(int k, int down, unsigned src) {
	if (k == HOT_SPEEDHACK) { spd_button(down, src); return; }
	if (!down) return;
	if (k < 2) { spd_step(k ? -1 : 1, 1); return; }
#if defined(XRC_GAME_LR) && XRC_GAME_LR
	if (k < 4) { hot_step(&xrc_boost_time, k == 3 ? -25 : 25, 0, 400, "time hack"); return; }
#else
	if (k < 4) return;
#endif
	__atomic_store_n(&xrc_osd_hot, 1u, __ATOMIC_RELEASE);
	__atomic_fetch_or(&xrc_boost_press, 1u << (k - 3), __ATOMIC_SEQ_CST);
	xrc_log("xrc: boosters: hotkey: %s\n", hot_ids[k]);
}
static void hot_do(int k) { hot_do2(k, 1, 1); }
/* (vk_d3d9.c boost_key, the window's keys with the menu closed: 1 -- a hotkey's, taken) */
int xrc_boost_hotkey(int sc, int down, int repeat) {
	int k = hot_find(sc);
	if (k < 0) return 0;
	if (down && !repeat) hot_do(k); /* (let go: xrc_menu_key, before anything -- the menu may be open then) */
	return 1;
}
/* the controller's hotkey inputs held now (bits; hle_dinput.c, at each read of the controller -- slot: which one) */
void xrc_boost_pad_poll(int slot, unsigned held) {
	static unsigned was[8];
	unsigned ch;
	int k;
	if (!xrc_boost_on()) return;
	pthread_once(&hot_once, hot_init);
	if (slot < 0 || slot >= 8) slot = 0;
	ch = held ^ was[slot];
	was[slot] = held;
	for (k = 0; ch && k < HOT_N; k++) {
		int p = hot_pad[k] - 1;
		if (p < 0 || !(ch >> p & 1)) continue;
		if (held >> p & 1) { if (!xrc_menu_is_open()) hot_do2(k, 1, 2); }
		else hot_do2(k, 0, 2);
	}
}
unsigned xrc_boost_pad_inputs(void) { if (!xrc_boost_on()) return 0; pthread_once(&hot_once, hot_init); return xrc_boost_pad_eat; }
int xrc_menu_key(int sc, int down, int repeat) {
	int hot = sc == 58 || menu_own_key(sc) ? -1 : hot_find(sc), boost = sc == 58 || hot >= 0;
	if (!down && hot_find(sc) == HOT_SPEEDHACK) spd_button(0, 1); /* (the Speedhack button let go: Hold) */
	if (!xrc_menu_is_open()) {
		if (sc != 58) return 0;
		if (down && !repeat) { xrc_menu_show(1); pthread_mutex_lock(&mlock); m_src = 0; pthread_mutex_unlock(&mlock); }
		return 1;
	}
	if ((sc >= 62 && sc <= 64) || sc == 68 || sc == 69) return 0; /* (F5-F7: the ultrawide fov; F11 fullscreen; F12) */
	if (!down) return 1;
	pthread_mutex_lock(&mlock);
	m_src = 0;
	fix_sel();
	if (boost) {
		if (!repeat) {
			if (sc == 58) { m_open = 0; dl_item = -1; } /* (F1 closes it again) */
			else hot_do(hot); /* (a Booster hotkey: the Input Map's -- 12-08 to 12-18 none, the menu's rows only) */
		}
	} else if (dl_item >= 0) switch (sc) {
	case 82: dl_sel = (dl_sel + dl_n - 1) % dl_n; dl_show(); break;
	case 81: dl_sel = (dl_sel + 1) % dl_n; dl_show(); break;
	case 75: dl_sel -= XRC_MENU_DROP_ROWS; dl_show(); break;
	case 78: dl_sel += XRC_MENU_DROP_ROWS; dl_show(); break;
	case 74: dl_sel = 0; dl_show(); break;
	case 77: dl_sel = dl_n - 1; dl_show(); break;
	case 40: case 88: case 44: if (!repeat) dl_take(); break;
	case 41: case 42: case 80: if (!repeat) dl_item = -1; break;
	} else switch (sc) {
	case 82: move(-1); break;
	case 81: move(1); break;
	case 75: section_jump(-1); break; /* (Page Up / Down: the previous / next section) */
	case 78: section_jump(1); break;
	case 74: m_sel = -1; move(1); break;
	case 77: m_sel = 0; move(-1); break;
	case 80: side(-1); break;
	case 79: side(1); break;
	case 40: case 88: case 44: if (!repeat) press(m_sel); break;
	case 41: case 42: if (!repeat) menu_close_locked(); break;
	}
	m_ver++;
	pthread_mutex_unlock(&mlock);
	quit_check();
	return 1;
}
/* (and the Boosters' note's: a booster row shows the state the game thread wrote there (xrc_osd_show) -- a frame after the
 * press that changed it. Before 2026-12-16 the page was painted again only at the next key: the row showed the old state
 * until a move, then the one after the press -- a press seemed to do nothing, and a second one stepped past, WhiteRecomp
 * #72) */
unsigned xrc_menu_version(void) { return __atomic_load_n(&m_ver, __ATOMIC_ACQUIRE) + xrc_osd_gen(); }

/* ---------------------------------------------------------------------------------------- the lines */
static void row_text(int i, char *o, size_t n, int sel, unsigned char *kind) {
	const MItem *it = &items[i];
	char v[40];
	*kind = sel ? XRC_ML_SEL : XRC_ML_ITEM;
	switch (it->kind) {
	case MI_HEAD: snprintf(o, n, "%s", it->label); *kind = XRC_ML_HEAD; return;
	case MI_CLOSE: case MI_AIRSHIP: case MI_TOUCHED: case MI_QSAVE: case MI_QLOAD: snprintf(o, n, "%s%s", sel ? "> " : "  ", it->label); return;
	case MI_QUIT: snprintf(o, n, "%s%s", sel ? "> " : "  ", m_quit ? "QUIT GAME? PRESS AGAIN TO QUIT" : it->label); *kind = sel ? (m_quit ? XRC_ML_SEL_ON : XRC_ML_SEL) : XRC_ML_ITEM; return;
	case MI_BOOST: { /* (its line in the boosters' note: "+F1 SPEED 2X" -- before the first, its key alone) */
		static const char *const keys[7] = {"SPEED", "MAX STATS", "MAX GIL", "ONE-HIT KILLS", "MAX CP", "CP MULTIPLIER", "ITEM DROPS"};
		char osd[XRC_OSD_LINES][32];
		int nl = xrc_osd_last(osd), on = 0;
		const char *t = keys[it->nv];
		if (nl > it->nv + 1 && !strcmp(osd[0], "BOOSTERS")) { t = osd[it->nv + 1]; on = t[0] == '+'; if (t[0] == '+' || t[0] == '-') t++; }
		snprintf(o, n, "%s%s", sel ? "> " : "  ", t);
		*kind = sel ? (on ? XRC_ML_SEL_ON : XRC_ML_SEL) : on ? XRC_ML_ON : XRC_ML_OFF;
		return;
	}
	case MI_SPEED: { /* ("1.25X" and a bar: 7 cells, a cell 1x, filled by quarters -- vk_d3d9.c's glyphs 0x10..0x14) */
		int s = xrc_boost_speed_value(), q = (s - 100) / 25, k; /* (the speed asked for) */
		char bar[8];
		for (k = 0; k < 7; k++) bar[k] = (char)(0x10 + (q - 4 * k >= 4 ? 4 : q - 4 * k <= 0 ? 0 : q - 4 * k));
		bar[7] = 0;
		snprintf(o, n, "%s%-23s%s%d.%02dX%s %s", sel ? "> " : "  ", it->label, sel ? "< " : "", s / 100, s % 100, sel ? " >" : "", bar);
		*kind = sel ? (s > 100 ? XRC_ML_SEL_ON : XRC_ML_SEL) : s > 100 ? XRC_ML_ON : XRC_ML_OFF;
		return;
	}
	case MI_CHOICE: snprintf(v, sizeof v, "%s", it->names[choice_index(it)]); break;
	case MI_NUM: num_text(it, v, sizeof v); break;
	case MI_AA: snprintf(v, sizeof v, "%s", aa_names[aa_mode()]); break;
	case MI_QROT: snprintf(v, sizeof v, "%d", xrc_qsave_rot(xrc_qsave_slot())); break;
#ifdef RES_ROWS
	case MI_ASPECT: snprintf(v, sizeof v, "%s", r_names[res_group()]); break;
	case MI_RES: res_text(v, sizeof v); break;
#endif
	}
	snprintf(o, n, "%s%-23s%s%s%s%s", sel ? "> " : "  ", it->label, sel ? "< " : "", v, sel ? " >" : "", pending(i) ? " *" : "");
}
int xrc_menu_lines(XrcMenuLine *out, int max) {
	int vis[NITEMS], nvis = 0, i, k, n = 0, at = 0, any_pending = 0;
	if (!xrc_menu_is_open() || max < 5) return 0;
	pthread_mutex_lock(&mlock);
	fix_sel();
	for (i = 0; i < NITEMS; i++) if (visible(&items[i])) { if (i == m_sel) at = nvis; vis[nvis++] = i; if (pending(i)) any_pending = 1; }
	m_rows = max - 4; /* (the title, MORE BELOW, the hint, one spare: '*' -- 12-14: was max - 3, one line past the caller's array with all four) */
	if (m_rows > nvis) m_rows = nvis;
	if (!m_touch.drag) { /* (the chosen row in sight -- not while a finger scrolls) */
		if (at < m_first) m_first = at;
		if (at >= m_first + m_rows) m_first = at - m_rows + 1;
		if (at > 0 && items[vis[at - 1]].kind == MI_HEAD && at - 1 < m_first) m_first = at - 1; /* (its section's name too) */
	}
	if (m_first > nvis - m_rows) m_first = nvis - m_rows;
	if (m_first < 0) m_first = 0;
	snprintf(out[n].text, XRC_MENU_W, "OPTIONS%s", m_first > 0 ? "   (MORE ABOVE)" : "");
	out[n].kind = XRC_ML_TITLE; m_line_item[n++] = -1;
	for (k = m_first; k < m_first + m_rows && k < nvis && n < max - 3; k++) {
		row_text(vis[k], out[n].text, XRC_MENU_W, vis[k] == m_sel, &out[n].kind);
		m_line_item[n++] = vis[k];
	}
	if (m_first + m_rows < nvis) { snprintf(out[n].text, XRC_MENU_W, "  (MORE BELOW)"); out[n].kind = XRC_ML_HINT; m_line_item[n++] = -1; }
	if (any_pending) { snprintf(out[n].text, XRC_MENU_W, "* AT THE NEXT START"); out[n].kind = XRC_ML_HINT; m_line_item[n++] = -1; }
	snprintf(out[n].text, XRC_MENU_W, "%s", m_src == 2 ? "TAP: CHANGE   DRAG: SCROLL" : m_src == 1 ? "A: CHANGE   B: CLOSE" : xrc_boost_on() ? "ARROWS: CHANGE   ESC: CLOSE" : "ARROWS: CHANGE   ESC / F1: CLOSE");
	out[n].kind = XRC_ML_HINT; m_line_item[n++] = -1;
	m_nlines = n;
	pthread_mutex_unlock(&mlock);
	return n;
}
/* The game's own Settings screen, in the page's place: XIII-2's (its GUI manager's Settings mode -- AlbaRecomp's
 * xrc_menu.c) is not known for this game yet, so the page opens only by F1 / the pad's combination; the page is never
 * opaque over the game. Called from the renderer's present, once a frame. */
void xrc_menu_watch_settings(void) {}
/* the row's icon (xrc_theme.c draws them), by its label: the heads get their section's */
static int icon_of(const char *l) {
	static const struct { const char *s; unsigned char ic; } t[] = {
		{"DISPLAY", XRC_IC_MONITOR}, {"GRAPHICS", XRC_IC_GAUGE}, {"AUDIO", XRC_IC_SPEAKER}, {"CONTROLS", XRC_IC_PAD},
		{"CUTSCENES", XRC_IC_FILM}, {"BOOSTERS", XRC_IC_BOLT}, {"GAMEPLAY", XRC_IC_SWORD}, {"PHOTO MODE", XRC_IC_EYE}, {"FREE CAMERA", XRC_IC_EYE}, {"CINEMATOGRAPHY", XRC_IC_FILM},
		{"MINIMAP", XRC_IC_LAYOUT}, {"GUI SCALE", XRC_IC_EXPAND}, {"SHADOWS", XRC_IC_SUN_DIM}, {"BETTER CAMERA", XRC_IC_EYE}, {"CAMERA DAMPING", XRC_IC_SMOOTH},
		{"QUICK PARADIGM", XRC_IC_BOLT}, {"ACCESSORIZE", XRC_IC_STAR}, {"AIRSHIP", XRC_IC_EXPAND}, {"ORPHAN", XRC_IC_EXPAND},
		{"QUICK SAVE", XRC_IC_SAVE}, {"SAVE SLOT", XRC_IC_GRID}, {"ROTATION INDEX", XRC_IC_LAYOUT}, {"SAVE NOW", XRC_IC_SAVE}, {"LOAD", XRC_IC_LOAD},
		{"BUTTON PROMPTS", XRC_IC_PAD}, {"OUTERWORLD", XRC_IC_GRID}, {"MAX STATS", XRC_IC_SHIELD}, {"MULTIPLIER", XRC_IC_STAR}, {"DROPS", XRC_IC_COIN},
		{"FULLSCREEN", XRC_IC_MONITOR}, {"DISPLAY", XRC_IC_MONITOR}, {"KEEP MOUSE", XRC_IC_MOUSE}, {"STRETCH", XRC_IC_EXPAND}, {"WINDOW SIZE", XRC_IC_EXPAND}, {"HUD LAYOUT", XRC_IC_LAYOUT}, {"HDR PEAK", XRC_IC_SUN_UP},
		{"HDR PAPER", XRC_IC_SUN_DIM}, {"HDR", XRC_IC_SUN}, {"FRAME RATE", XRC_IC_GAUGE}, {"FRAME GENERATION", XRC_IC_GAUGE}, {"VSYNC", XRC_IC_MONITOR}, {"FIELD OF VIEW", XRC_IC_EYE},
		{"GAME BRIGHTNESS", XRC_IC_BRIGHT}, {"GAME CONTRAST", XRC_IC_CONTRAST}, {"GAME SATURATION", XRC_IC_PALETTE},
		{"ANTI-ALIASING", XRC_IC_SMOOTH}, {"ANISOTROPIC", XRC_IC_GRID}, {"EFFECTS RESOLUTION", XRC_IC_HALF}, {"ASPECT RATIO", XRC_IC_EXPAND}, {"RESOLUTION", XRC_IC_GRID},
		{"SOUND EFFECTS", XRC_IC_WAVE}, {"SOUND", XRC_IC_SPEAKER}, {"MUSIC", XRC_IC_NOTE}, {"DISTANT VOICES", XRC_IC_MIC}, {"VOICES", XRC_IC_MIC},
		{"HAPTICS", XRC_IC_VIBRATE}, {"TOUCH LAYOUT", XRC_IC_LAYOUT}, {"TOUCH OPACITY", XRC_IC_EYE},
		{"MOUSE", XRC_IC_MOUSE}, {"VIBRATION", XRC_IC_VIBRATE}, {"GAMEPAD", XRC_IC_PAD},
		{"CUTSCENE BLUR", XRC_IC_DROP}, {"SKIP RECAPS", XRC_IC_FILM}, {"COLORS", XRC_IC_PALETTE}, {"BRIGHTNESS", XRC_IC_BRIGHT}, {"CONTRAST", XRC_IC_CONTRAST},
		{"SATURATION", XRC_IC_DROP},
		{"SPEED", XRC_IC_BOLT}, {"INVINCIBLE", XRC_IC_SHIELD}, {"GIL", XRC_IC_COIN}, {"ONE-HIT", XRC_IC_SWORD}, {"MAX CP", XRC_IC_STAR},
		{"CLOSE", XRC_IC_X}, {"QUIT", XRC_IC_POWER}
	};
	unsigned k;
	for (k = 0; k < sizeof t / sizeof t[0]; k++) if (strstr(l, t[k].s)) return t[k].ic;
	return XRC_IC_MONITOR;
}
/* what a row does, one sentence for the page's help bar (by the label's word, as icon_of) */
static const char *help_of(const char *l) {
	static const struct { const char *s, *t; } t[] = {
		{"KEEP MOUSE", "Keeps the pointer inside the game's window while it has the focus. Alt+Tab still leaves."},
		{"DISPLAY", "The display the game is on: the window or the fullscreen picture moves there now."},
		{"FULLSCREEN", "Fullscreen or a window. F11 switches it too."},
		{"STRETCH", "Fill the whole window and ignore the aspect ratio: no black bars."},
		{"WINDOW SIZE", "The window's size, any shape, now. The game still draws at its own resolution."},
		{"MINIMAP", "The minimap as a circle or an oval."},
		{"HUD LAYOUT", "Ultrawide and 16:10: the minimap at the screen's corner, or in its 16:9 place."},
		{"HDR PEAK", "The brightest highlight in nits. Set it to your display's peak."},
		{"HDR PAPER", "How bright the game's white is in HDR, in nits."},
		{"HDR", "HDR output on an HDR display. Takes effect at the next start."},
		{"FRAME RATE", "The frame cap. MATCH DISPLAY: your display's refresh rate, with VSync on or off."},
		{"FRAME GENERATION", "Lossless Scaling: twice the frames shown. Needs a 120 Hz screen, or 30 FPS on 60 Hz."},
		{"VSYNC", "On: no tearing. Off: frames do not wait for the display; better for streaming."},
		{"FIELD OF VIEW", "Widens or narrows every 3D camera. 100% is the game's own."},
		{"ANTI-ALIASING", "FXAA, TAA, FSR, DLSS or MSAA. FSR and DLSS apply at the next start."},
		{"ANISOTROPIC", "Sharper textures at steep angles."},
		{"EFFECTS RESOLUTION", "Fire and glows at full, half or quarter size: smaller is faster, softer."},
#ifdef RES_ROWS
		{"ASPECT RATIO", "The picture's shape. AUTO: the game draws at the window's size, and follows it."},
		{"RESOLUTION", "What the game draws at: larger than your screen for smoother edges. Applied after a second."},
#endif
		{"INTERLACED 3D", "The 3D draws alternate rows each frame, for weak GPUs: a little softer. Not with TAA, FSR, DLSS or MSAA."},
		{"SHADOWS", "Shadow maps on or off."},
		{"SOUND EFFECTS", "Effects, footsteps, ambience and menu sounds. 100% is the game's own."},
		{"SOUND", "All game audio on or off."},
		{"MUSIC", "Music volume. 100% is the game's own mix."},
		{"DISTANT VOICES", "LOUDER: party members far away are easier to hear. ORIGINAL: the game's own mix."},
		{"VOICES", "Character voice volume. 100% is the game's own."},
		{"MOUSE", "Mouse look speed. 100% is the game's own."},
		{"HAPTICS", "A light tick from the phone each time a touch button is pressed."},
		{"TOUCH LAYOUT", "Drag the touch buttons where you want them, pinch to resize, fade them. Saved on this device."},
		{"TOUCH OPACITY", "All touch controls: 0.00X unseen, 1.00X full. Hold a finger still for a second to see them."},
		{"VIBRATION", "Rumble on game events: the controller's, or the phone's own while you play with the touch buttons."},
		{"GAMEPAD", "Look for controllers all the time, or only when the game first asks."},
		{"CUTSCENE BLUR", "Off keeps cutscenes sharp by skipping their depth-of-field blur."},
		{"GUI SCALE", "The size of the battle HUD and the menus. 100% is the game's own."},
		{"FREE CAMERA", "Fly the view: WASD/left stick move, Q E/triggers down up, mouse/right stick look."},
		{"CINEMATOGRAPHY", "Hold the world still. Period/D-pad right: next frame; Slash/D-pad up held: slow."},
		{"BETTER CAMERA", "A centred field camera, closer behind the party."},
		{"CAMERA DAMPING", "Off: the field camera follows at once, with no lag."},
		{"QUICK PARADIGM", "Paradigm Shift without the long change animation."},
		{"ACCESSORIZE", "Up to seven accessories, on the Equipment screen's second page."},
		{"ORPHAN", "Back to Orphan's Cradle from here."},
		{"AIRSHIP", "After the ending: Orphan's Cradle's portals lead to every area."},
		{"OUTERWORLD", "Outerworld services offline. Listed in the main menu the next time it opens."},
		{"MAX STATS", "The party's stats at their highest in battle (the menus show the real ones)."},
		{"MULTIPLIER", "More CP from each battle."},
		{"DROPS", "Enemies always drop their items."},
		{"SKIP RECAPS", "Skip \"The story so far...\" after loading a save."},
		{"COLORS", "Corrected fixes crushed blacks and blown highlights. Original is retail."},
		{"GAME BRIGHTNESS", "The game's picture, not the cutscenes'. 100% leaves it as it is."},
		{"GAME CONTRAST", "The game's contrast about mid-grey. 100% leaves it as it is."},
		{"GAME SATURATION", "The game's colour strength. Above 100% for richer colours."},
		{"BRIGHTNESS", "Cutscene video brightness. 100% leaves it as it is."},
		{"CONTRAST", "Cutscene video contrast. 100% leaves it as it is."},
		{"SATURATION", "Cutscene colour strength. 100% leaves it as it is."},
		{"SPEED", "Game speed from 1x to 8x. It starts at 1x each time."},
		{"INVINCIBLE", "The party takes no damage."},
		{"GIL", "Gil held at 999,999,999."},
		{"ONE-HIT", "Enemies fall in a single hit."},
		{"MAX CP", "CP held at 999,999."},
		{"CLOSE", "Close this page. Your changes are already saved."},
		{"QUIT", "Quit the game. Press again to confirm."}
	};
	unsigned k;
#if XRC_GAME_FF13
	if (!strcmp(l, "SAVE SLOT") || !strcmp(l, "ROTATION INDEX") || !strcmp(l, "SAVE NOW") || !strcmp(l, "LOAD")) { /* (what the chosen slot holds; under mlock) */
		static char o[100]; /* (the page's help holds 99) */
		char s[90];
		int sl = xrc_qsave_slot(), used = xrc_qsave_used(sl);
		xrc_qsave_text(sl, s, sizeof s);
#if defined(__ANDROID__) || defined(XRC_IOS)
#define SLOT_KEY(k) (void)0
#else
#define SLOT_KEY(k) do { size_t n_ = strlen(o); snprintf(o + n_, sizeof o - n_, " (" k "+%d)", sl); } while (0)
#endif
		if (l[0] == 'L') { snprintf(o, sizeof o, "%s.%s", s, used ? " Loads it now." : ""); if (used) SLOT_KEY("Alt+Shift"); }
		else if (l[5] == 'N') { xrc_qsave_next_text(sl, s, sizeof s); snprintf(o, sizeof o, "%s.", s); SLOT_KEY("Alt"); }
		else if (l[0] == 'R') snprintf(o, sizeof o, "%s.%s", s, used ? " Load takes this copy." : "");
		else snprintf(o, sizeof o, "%s.", s);
#undef SLOT_KEY
		return o;
	}
#endif
	if (!strcmp(l, "BUTTON PROMPTS")) {
#if defined(__ANDROID__) || defined(XRC_IOS) || defined(XRC_BTN_MOBILE)
		return xrc_bbi_have() ? "The buttons the game shows. Auto: by the controller connected; none: the game's own." : "The game's own controller buttons. PlayStation / Xbox: import them in the launcher, then build again.";
#elif defined(XRC_GAME_LR)
		return xrc_bbi_have() ? "The buttons the game shows. Auto: by what was used last." : "The buttons the game shows. PlayStation / Xbox: import the icons in the launcher (Features & Mods).";
#else
		return xrc_bbi_have() ? "The buttons the game shows. Auto: by what is plugged in." : "The buttons the game shows. PlayStation / Xbox: import the icons in the launcher (Features & Mods).";
#endif
	}
	if (!strcmp(l, "FRAME GENERATION") && xrc_lsfg_state) {
		int st = xrc_lsfg_state();
		if (st == 2) return "Lossless Scaling: getting ready, a few seconds.";
		if (st == 4) return "This screen has no room for twice the frames: set the frame rate to 30.";
		if (st < 0) return "Lossless Scaling's shaders would not start here (see the log).";
	}
#ifdef RES_ROWS
	if ((!strcmp(l, "ASPECT RATIO") || !strcmp(l, "RESOLUTION")) && (!xrc_res_live() || (m_aa_start >= 5 && m_aa_start <= 7)))
		return l[0] == 'A' ? "The picture's shape. AUTO: the window's size. Takes effect at the next start." : "What the game draws at. Takes effect at the next start.";
#endif
	if (!strcmp(l, "VSYNC") && __atomic_load_n(&xrc_vsync_forced, __ATOMIC_ACQUIRE)) return "This display offers nothing but VSync: it stays on.";
	for (k = 0; k < sizeof t / sizeof t[0]; k++) if (strstr(l, t[k].s)) return t[k].t;
	return "";
}
/* the page xrc_theme.c draws: the rows as words and values (the plain box's lines, split) */
static void page_row(int i, XrcMenuRow *r, int sel) {
	const MItem *it = &items[i];
	char v[40];
	r->item = (short)i;
	r->pending = (unsigned char)pending(i);
	r->bar = 0; r->vtype = XRC_VT_TEXT; r->on = 0; r->frac = 0;
	r->icon = (unsigned char)icon_of(it->label ? it->label : "");
	r->kind = sel ? XRC_MR_SEL : XRC_MR_ITEM;
	v[0] = 0;
	switch (it->kind) {
	case MI_HEAD: snprintf(r->label, sizeof r->label, "%s", it->label); r->value[0] = 0; r->kind = XRC_MR_HEAD; r->pending = 0; return;
	case MI_CLOSE: snprintf(r->label, sizeof r->label, "%s", it->label); r->value[0] = 0; r->kind = XRC_MR_CLOSE; return;
	case MI_AIRSHIP: snprintf(r->label, sizeof r->label, "%s", it->label); snprintf(r->value, sizeof r->value, "GO"); return;
	case MI_QSAVE: snprintf(r->label, sizeof r->label, "%s", it->label); snprintf(r->value, sizeof r->value, "GO"); return;
	case MI_QLOAD: snprintf(r->label, sizeof r->label, "%s", it->label); snprintf(r->value, sizeof r->value, "%s", xrc_qsave_used(xrc_qsave_slot()) ? "GO" : "EMPTY"); return;
	case MI_TOUCHED: snprintf(r->label, sizeof r->label, "%s", it->label); snprintf(r->value, sizeof r->value, "OPEN"); return;
	case MI_QUIT: snprintf(r->label, sizeof r->label, "%s", it->label); snprintf(r->value, sizeof r->value, "%s", m_quit ? "PRESS AGAIN" : ""); r->kind = XRC_MR_QUIT; return;
	case MI_SPEED: {
		int s = xrc_boost_speed_value(); /* (the speed asked for) */
		snprintf(r->label, sizeof r->label, "%s", it->label);
		snprintf(r->value, sizeof r->value, "%d.%02dX", s / 100, s % 100);
		r->bar = (unsigned char)((s - 100) / 25 < 0 ? 0 : (s - 100) / 25 > 28 ? 28 : (s - 100) / 25);
		r->vtype = XRC_VT_SLIDER; r->frac = (short)((s - 100) * 1000 / 700);
		return;
	}
	case MI_BOOST: { /* (its line in the boosters' note: "+F2 INVINCIBLE ON" -- the label, the state) */
		static const char *const keys[7] = {"SPEED", "MAX STATS", "MAX GIL", "ONE-HIT KILLS", "MAX CP", "CP MULTIPLIER", "ITEM DROPS"};
		char osd[XRC_OSD_LINES][32], *sp;
		int nl = xrc_osd_last(osd);
		const char *t = keys[it->nv];
		if (nl > it->nv + 1 && !strcmp(osd[0], "BOOSTERS")) { t = osd[it->nv + 1]; if (t[0] == '+' || t[0] == '-') t++; }
		snprintf(r->label, sizeof r->label, "%s", t);
		if ((sp = strrchr(r->label, ' '))) { snprintf(r->value, sizeof r->value, "%s", sp + 1); *sp = 0; }
		r->icon = (unsigned char)icon_of(r->label);
		if (!strcmp(r->value, "ON") || !strcmp(r->value, "OFF")) { r->vtype = XRC_VT_TOGGLE; r->on = r->value[1] == 'N'; }
		return;
	}
	case MI_CHOICE:
		snprintf(v, sizeof v, "%s", it->names[choice_index(it)]);
		if (it->names == n_offon || it->names == n_onoff) { r->vtype = XRC_VT_TOGGLE; r->on = v[1] == 'N'; } else r->vtype = XRC_VT_CHOICE;
		break;
	case MI_NUM:
		num_text(it, v, sizeof v);
		r->vtype = XRC_VT_SLIDER; r->frac = (short)((num_value(it) - it->lo) * 1000 / (it->hi - it->lo));
		break;
	case MI_AA: snprintf(v, sizeof v, "%s", aa_names[aa_mode()]); r->vtype = XRC_VT_CHOICE; break;
	case MI_QROT: snprintf(v, sizeof v, "%d", xrc_qsave_rot(xrc_qsave_slot())); r->vtype = XRC_VT_CHOICE; break;
#ifdef RES_ROWS
	case MI_ASPECT: snprintf(v, sizeof v, "%s", r_names[res_group()]); r->vtype = XRC_VT_CHOICE; break;
	case MI_RES: res_text(v, sizeof v); r->vtype = XRC_VT_CHOICE; break;
#endif
	}
	snprintf(r->label, sizeof r->label, "%s", it->label);
	snprintf(r->value, sizeof r->value, "%s", v);
}
int xrc_menu_page(XrcMenuPage *p) {
	int vis[NITEMS], nvis = 0, i, k;
	if (!xrc_menu_is_open()) return 0;
	pthread_mutex_lock(&mlock);
	fix_sel();
	for (i = 0; i < NITEMS; i++) if (visible(&items[i])) vis[nvis++] = i;
	if (nvis > XRC_MENU_PAGE_ROWS) nvis = XRC_MENU_PAGE_ROWS;
	p->n = 0; p->sel = -1; p->help[0] = 0;
	p->opaque = (unsigned char)__atomic_load_n(&m_settings_up, __ATOMIC_ACQUIRE); /* (the game's own Settings screen behind: covered) */
	p->mouse = (unsigned char)(m_src == 3 && m_ms_n > 0);
	p->mx = m_ms_x; p->my = m_ms_y;
	snprintf(p->hint, sizeof p->hint, "%s", m_src == 3 ? "CLICK: SELECT / CHANGE   RIGHT-CLICK: BACK" : m_src == 2 ? "TAP: CHANGE   DRAG: SCROLL" : m_src == 1 ? "A: CHANGE   B: CLOSE" : "UP / DOWN: SELECT   LEFT / RIGHT: CHANGE");
	for (k = 0; k < nvis; k++, p->n++) {
		page_row(vis[k], &p->row[p->n], vis[k] == m_sel);
		m_line_item[p->n] = vis[k];
		if (vis[k] == m_sel) {
			const char *l = items[vis[k]].label ? items[vis[k]].label : p->row[p->n].label;
			p->sel = p->n;
			snprintf(p->help, sizeof p->help, "%s", help_of(l));
		}
	}
	m_nlines = p->n;
	memset(&p->drop, 0, sizeof p->drop);
	if (dl_item >= 0 && p->sel >= 0) {
		dl_show();
		p->drop.row = p->sel; p->drop.n = dl_n; p->drop.top = dl_top; p->drop.sel = dl_sel; p->drop.cur = dl_cur;
		p->drop.rows = dl_n < XRC_MENU_DROP_ROWS ? dl_n : XRC_MENU_DROP_ROWS;
		for (k = 0; k < p->drop.rows; k++) dl_name(dl_item, dl_val[dl_top + k], p->drop.text[k], sizeof p->drop.text[k]);
	}
	pthread_mutex_unlock(&mlock);
	return 1;
}
/* ---- the mouse ---- */
int xrc_menu_mouse_ready(void) { return m_ms_n > 0; }
void xrc_menu_mouse_geom(int surf_w, int surf_h, int n, const XrcMenuHit *hit) {
	int k;
	pthread_mutex_lock(&mlock);
	if (n > XRC_MENU_PAGE_ROWS) n = XRC_MENU_PAGE_ROWS;
	m_ms_n = n; m_ms_w = surf_w; m_ms_h = surf_h;
	for (k = 0; k < n; k++) m_ms_hit[k] = hit[k];
	pthread_mutex_unlock(&mlock);
}
/* a click on a number's slider: the value at that place (the nearest step). commit: written to the .cfg too -- a drag
 * moves the value live and writes once, when the button is let go */
static void set_num_at(int i, float t, int commit) {
	MItem *it = &items[i];
	char b[16];
	int v;
	if (t < 0) t = 0;
	if (t > 1) t = 1;
	v = it->lo + (int)((float)(it->hi - it->lo) * t / (float)it->step + 0.5f) * it->step;
	if (v < it->lo) v = it->lo;
	if (v > it->hi) v = it->hi;
	snprintf(b, sizeof b, "%d", v);
	xrc_setenv(it->key, b, 1);
	if (commit) {
		save_key(it->key);
		xrc_log("xrc: menu: %s %d (%s)\n", it->label, v, it->key);
		cfg_write();
	}
	m_ver++;
}
void xrc_menu_mouse(int phase, float x, float y, int cw, int ch) {
	int n, k, hit = -1, item = -1, quit = 0;
	float sx = 0, sy = 0;
	if (!xrc_menu_is_open()) return;
	pthread_mutex_lock(&mlock);
	m_src = 3;
	n = m_ms_n;
	{
		float px = m_ms_x, py = m_ms_y; /* (where it was: a move repaints the pointer too) */
		if (n > 0) {
			if (cw > 0 && ch > 0) { sx = x * (float)m_ms_w / (float)cw; sy = y * (float)m_ms_h / (float)ch; }
			else { sx = x; sy = y; } /* (already in the page's pixels: the tools' click) */
			m_ms_x = sx; m_ms_y = sy; /* (the pointer, where the page paints it) */
			for (k = 0; k < n; k++) if (hit_ok(k) && sy >= (float)m_ms_hit[k].y0 && sy < (float)m_ms_hit[k].y1 && sx >= (float)m_ms_hit[k].x0 && sx < (float)m_ms_hit[k].x1) { hit = k; break; }
			if (hit >= 0) item = m_ms_hit[hit].item;
		}
		m_ms_px = px; m_ms_py = py;
	}
	if (phase == 4) { /* (let go: a dragged slider is written once) */
		if (m_ms_drag >= 0) { int d = m_ms_drag; m_ms_drag = -1; set_num_at(d, m_ms_t, 1); }
		pthread_mutex_unlock(&mlock);
		return;
	}
	if (n > 0 && dl_item >= 0) { /* (the list open: its rows, its arrows; anything else closes it) */
		int k0 = item - XRC_MENU_DROP_ITEM;
		if (item == XRC_MENU_DROP_UP || item == XRC_MENU_DROP_DOWN) {
			if (phase == 1) { int r = XRC_MENU_DROP_ROWS; dl_top += item == XRC_MENU_DROP_UP ? 1 - r : r - 1; if (dl_top > dl_n - r) dl_top = dl_n - r; if (dl_top < 0) dl_top = 0; if (dl_sel < dl_top) dl_sel = dl_top; if (dl_sel >= dl_top + r) dl_sel = dl_top + r - 1; }
		} else if (phase == 2) dl_item = -1;
		else if (item >= 0 && k0 >= 0 && k0 < dl_n) { dl_sel = k0; if (phase == 1) dl_take(); }
		else if (phase == 1) dl_item = -1;
		m_ver++;
		pthread_mutex_unlock(&mlock);
		return;
	}
	if (n > 0) { /* (the theme's page: the row under the pointer) */
		if (phase == 0) { /* (moved: the row under it is chosen; a held slider follows the pointer) */
			if (m_ms_drag >= 0) {
				for (k = 0; k < n && m_ms_hit[k].item != m_ms_drag; k++) {}
				if (k < n) {
					const XrcMenuHit *h = &m_ms_hit[k];
					m_ms_t = h->m1 > h->m0 ? (sx - (float)h->m0) / (float)(h->m1 - h->m0) : (sx - (float)h->cx0) / (float)(h->cx1 - h->cx0);
					set_num_at(m_ms_drag, m_ms_t, 0);
				}
			} else if (item >= 0 && selectable(item) && m_sel != item) { m_sel = item; m_ver++; }
			else if (sx != m_ms_px || sy != m_ms_py) m_ver++; /* (the pointer moved: the page paints it there) */
		} else if (phase == 2) { /* (a right click: back, as B -- off a row too) */
			menu_close_locked(); m_ver++;
		} else if (phase == 1 && item >= 0 && selectable(item)) {
			const XrcMenuHit *h = &m_ms_hit[hit];
			int in_ctl = sx >= (float)h->cx0 && sx < (float)h->cx1;
			int row_btn = items[item].kind == MI_CLOSE || items[item].kind == MI_QUIT || items[item].kind == MI_BOOST || items[item].kind == MI_AIRSHIP || items[item].kind == MI_TOUCHED || items[item].kind == MI_QSAVE || items[item].kind == MI_QLOAD;
			m_sel = item;
			if (items[item].kind == MI_NUM) {
				if (in_ctl && h->cx1 > h->cx0) {
					m_ms_t = h->m1 > h->m0 ? (sx - (float)h->m0) / (float)(h->m1 - h->m0) : (sx - (float)h->cx0) / (float)(h->cx1 - h->cx0);
					set_num_at(item, m_ms_t, 0);
					m_ms_drag = item; /* (a drag edits it; the button's release writes it) */
				} else m_ver++; /* (the row's name: chosen only) */
			} else if (row_btn || in_ctl) { /* (a switch, a choice's value, a footer button) */
				int edge = (h->cx1 - h->cx0) * 3 / 10, most = m_ms_h / 36; /* (a choice's arrows: its ends step it; its middle opens the list) */
				int left, right;
				if (edge > most) edge = most;
				left = h->a1 > h->a0 ? h->a0 : h->cx0 + edge; right = h->a1 > h->a0 ? h->a1 : h->cx1 - edge; /* (the page says where its arrows are: a click on the text itself always opens the list) */
				if (row_btn || !in_ctl) change(item, 1);
				else if (dl_fill(item) < 2) change(item, sx < (float)(h->cx0 + h->cx1) * 0.5f ? -1 : 1);
				else if (sx < (float)left) change(item, -1);
				else if (sx >= (float)right) change(item, 1);
				else press(item);
				m_ver++;
				quit = m_quit == 2;
			} else m_ver++; /* (the row's name: chosen only) */
		}
		pthread_mutex_unlock(&mlock);
		if (quit) quit_check();
		return;
	}
	pthread_mutex_unlock(&mlock);
	if (phase) { /* (the plain box: its own tap: on a row it is chosen and changed, off it closes) */
		xrc_menu_touch(0, x, y, cw, ch);
		xrc_menu_touch(2, x, y, cw, ch);
	}
}
void xrc_menu_geom(int x0, int y0, int w, int line_h, int top, int surf_w, int surf_h) {
	pthread_mutex_lock(&mlock);
	m_geo.x0 = x0; m_geo.y0 = y0; m_geo.w = w; m_geo.lh = line_h; m_geo.top = top; m_geo.sw = surf_w; m_geo.sh = surf_h;
	pthread_mutex_unlock(&mlock);
}
/* a finger on the themed page (xrc_theme.c: the default look since 2026-12-10, no mod needed -- on Android and iOS
 * too), through the mouse's handling where the page drew its rows: down on a control presses it at once (a slider's
 * track sets it and drags it), moving chooses / drags, and a tap elsewhere on a row is a click on its control (a switch
 * flips, a choice steps on, a button is pressed; a slider's name only chooses it); a tap off every row closes, as off
 * the plain box. The window's pixels go through the picture's place in it (xrc_view_map: letterboxed) as the mouse's
 * do (vk_d3d9.c); no pointer is painted for a finger */
static int page_touch(int phase, float x, float y, int cw, int ch) {
	static int down, pressed, moved;
	static float tx0, ty0;
	XrcMenuHit h;
	int k, at = -1, vx0 = 0, vy0 = 0, vw, vh;
	float sx = 0, sy = 0;
	memset(&h, 0, sizeof h);
	pthread_mutex_lock(&mlock);
	if (cw > 0 && ch > 0 && xrc_view_w == m_ms_w && xrc_view_h == m_ms_h && xrc_view_map(cw, ch, &vx0, &vy0, &vw, &vh)) { x -= (float)vx0; y -= (float)vy0; cw = vw; ch = vh; }
	if (cw > 0 && ch > 0) { sx = x * (float)m_ms_w / (float)cw; sy = y * (float)m_ms_h / (float)ch; }
	else { sx = x; sy = y; } /* (already in the page's pixels: the tools' tap) */
	for (k = 0; k < m_ms_n; k++) if (hit_ok(k) && sy >= (float)m_ms_hit[k].y0 && sy < (float)m_ms_hit[k].y1 && sx >= (float)m_ms_hit[k].x0 && sx < (float)m_ms_hit[k].x1) { at = k; h = m_ms_hit[k]; break; }
	pthread_mutex_unlock(&mlock);
	/* (below: the page's own pixels -- xrc_menu_mouse with no window size takes them as they are) */
	if (phase == 0) {
		down = 1; moved = 0; pressed = 0; tx0 = sx; ty0 = sy;
		xrc_menu_mouse(0, sx, sy, 0, 0);
		if (at >= 0 && h.cx1 > h.cx0 && sx >= (float)h.cx0 && sx < (float)h.cx1) { xrc_menu_mouse(1, sx, sy, 0, 0); pressed = 1; }
	} else if (phase == 1) {
		if (down) {
			if ((sx - tx0) * (sx - tx0) + (sy - ty0) * (sy - ty0) > (float)(m_ms_h / 30) * (float)(m_ms_h / 30)) moved = 1;
			xrc_menu_mouse(0, sx, sy, 0, 0);
		}
	} else if (phase == 2) {
		if (down && !pressed && !moved) {
			if (at >= 0) xrc_menu_mouse(1, h.cx1 > h.cx0 && h.m1 <= h.m0 ? (float)(h.cx0 + h.cx1) * 0.5f + 1.0f : sx, sy, 0, 0);
			else xrc_menu_mouse(2, sx, sy, 0, 0); /* (off the rows: closed -- the right button's "back") */
		}
		if (down) xrc_menu_mouse(4, sx, sy, 0, 0); /* (a dragged slider written) */
		down = 0;
	} else { /* (cancelled) */
		if (down) xrc_menu_mouse(4, sx, sy, 0, 0);
		down = 0;
	}
	pthread_mutex_lock(&mlock);
	m_src = 2; m_ver++; /* (a finger: the chosen row's pointer, not the mouse's) */
	pthread_mutex_unlock(&mlock);
	return 1;
}
/* a tap: on a row, chosen -- and changed (its left third: back a value, else on one); off the box: closed. A drag
 * scrolls the rows (a line per line's height moved) */
int xrc_menu_touch(int phase, float x, float y, int cw, int ch) {
	if (!xrc_menu_is_open()) return 0;
	if (xrc_menu_mouse_ready()) return page_touch(phase, x, y, cw, ch);
	pthread_mutex_lock(&mlock);
	m_src = 2;
	if (m_geo.lh > 0 && cw > 0 && ch > 0) { x *= (float)m_geo.sw / (float)cw; y *= (float)m_geo.sh / (float)ch; } /* (the window's pixels to the surface's) */
	if (phase == 3) m_touch.down = m_touch.drag = 0; /* (cancelled) */
	else if (phase == 0) { m_touch.down = 1; m_touch.drag = 0; m_touch.y0 = y; m_touch.first0 = m_first; }
	else if (phase == 1 && m_touch.down && m_geo.lh > 0) {
		int d = (int)((m_touch.y0 - y) / (float)m_geo.lh);
		if (d || m_touch.drag) { m_touch.drag = 1; m_first = m_touch.first0 + d; if (m_first < 0) m_first = 0; }
	} else if (phase == 2 && m_touch.down) {
		m_touch.down = 0;
		if (!m_touch.drag && m_geo.lh > 0) {
			int line = (int)((y - (float)m_geo.top) / (float)m_geo.lh);
			if (x < (float)m_geo.x0 || x > (float)(m_geo.x0 + m_geo.w) || y < (float)m_geo.y0 || y > (float)(m_geo.top + m_nlines * m_geo.lh + m_geo.lh / 2)) { m_open = 0; m_quit = 0; }
			else if (line >= 0 && line < m_nlines && selectable(m_line_item[line])) {
				int i = m_line_item[line];
				if (items[i].kind != MI_QUIT) m_quit = 0;
				m_sel = i;
				change(i, x < (float)m_geo.x0 + (float)m_geo.w / 3.0f && items[i].kind != MI_BOOST && items[i].kind != MI_CLOSE && items[i].kind != MI_QUIT && items[i].kind != MI_AIRSHIP && items[i].kind != MI_TOUCHED && items[i].kind != MI_QSAVE && items[i].kind != MI_QLOAD ? -1 : 1);
			}
		}
		if (m_touch.drag) { /* (the chosen row kept where the finger left the list: the nearest one in sight) */
			int vis[NITEMS], nvis = 0, i, at = -1;
			for (i = 0; i < NITEMS; i++) if (visible(&items[i])) { if (i == m_sel) at = nvis; vis[nvis++] = i; }
			if (at < m_first || at >= m_first + m_rows) {
				for (i = m_first; i < nvis && i < m_first + m_rows; i++) if (selectable(vis[i])) { m_sel = vis[i]; break; }
			}
			m_touch.drag = 0;
		}
	}
	m_ver++;
	pthread_mutex_unlock(&mlock);
	quit_check();
	return 1;
}
