/* xrc_menu.h -- the in-game options menu (2026-11-30): the launcher's Game Options changed while the game runs.
 *
 * F1 opens it (Android: the touch controls' OPTIONS button, or LB + RB on a controller). Up / Down choose a row, Left /
 * Right (Enter, Space) change it, Escape or Backspace close it; F1-F4 and F8-F10 inside it press the Boosters' keys as
 * they did before (XRC_BOOST=1: their rows are in it too). A change is put into the environment at once (xrc_setenv:
 * xrc_env_gen moves, and each reader that keeps what it made of a variable reads it again -- XRC_ENV_CHANGED) and written
 * into the game's .cfg (the launcher takes it back from there). A few options (HDR, FSR / DLSS) apply at the next start:
 * marked '*'. While it is open the game gets no keys. Drawn by the renderer (vk_d3d9.c draw_menu: its debug font). */
#ifndef XRC_MENU_H
#define XRC_MENU_H

#define XRC_MENU_W 48 /* (a line's characters, with its 0) */
enum { XRC_ML_TITLE, XRC_ML_HEAD, XRC_ML_ITEM, XRC_ML_SEL, XRC_ML_ON, XRC_ML_OFF, XRC_ML_HINT, XRC_ML_SEL_ON };
typedef struct { char text[XRC_MENU_W]; unsigned char kind; } XrcMenuLine;

/* ---- the page (xrc_theme.c: the game's own Settings screen's look -- the plain box above stays the fallback) ---- */
#define XRC_MENU_PAGE_ROWS 128 /* (12-14: was 48 -- FF13 with the Boosters on had more: MAX CP, CP MULTIPLIER, ITEM DROPS, CLOSE cut off; xrc_menu.c checks every item fits) */
enum { XRC_MR_HEAD, XRC_MR_ITEM, XRC_MR_SEL, XRC_MR_CLOSE, XRC_MR_QUIT };
/* the rows' icons (xrc_theme.c draws them: a rounded tile in the section's colour, a white glyph): grouped by section */
enum {
	XRC_IC_MONITOR, XRC_IC_EXPAND, XRC_IC_LAYOUT, XRC_IC_SUN, XRC_IC_SUN_UP, XRC_IC_SUN_DIM,   /* display */
	XRC_IC_GAUGE, XRC_IC_EYE, XRC_IC_SMOOTH, XRC_IC_GRID, XRC_IC_HALF,                          /* graphics */
	XRC_IC_SPEAKER, XRC_IC_NOTE, XRC_IC_WAVE, XRC_IC_MIC,                                        /* audio */
	XRC_IC_MOUSE, XRC_IC_VIBRATE, XRC_IC_PAD,                                                    /* controls */
	XRC_IC_FILM, XRC_IC_DROP, XRC_IC_PALETTE, XRC_IC_BRIGHT, XRC_IC_CONTRAST,                    /* cutscenes */
	XRC_IC_BOLT, XRC_IC_SHIELD, XRC_IC_COIN, XRC_IC_SWORD, XRC_IC_STAR,                         /* boosters */
	XRC_IC_X, XRC_IC_POWER,                                                                       /* actions */
	XRC_IC_SAVE, XRC_IC_LOAD                                                                      /* quick save */
};
/* how a row's value is drawn: words, an ON / OFF switch, a slider, a choice between words */
enum { XRC_VT_TEXT, XRC_VT_TOGGLE, XRC_VT_SLIDER, XRC_VT_CHOICE };
typedef struct {
	char label[40];  /* (the row's word: "FIELD OF VIEW", "F2 INVINCIBLE") */
	char value[40];  /* (its right column: "100%", "ON", "2.50X"; empty for a section's or CLOSE's) */
	unsigned char kind, pending, bar, icon; /* (kind: XRC_MR_*; pending: at the next start; bar: the Boosters' speed 0..28, 0 none; icon: XRC_IC_*) */
	unsigned char vtype, on; /* (vtype: XRC_VT_*; on: a switch's state) */
	short frac;      /* (a slider's place, 0..1000) */
	short item;      /* (its entry in xrc_menu.c's items -- -1 for a section's) */
} XrcMenuRow;
/* the open list of a row's choices (White issue #99): under the row, or over it where there is no room; its rows' hits have
 * the items XRC_MENU_DROP_ITEM + k (the k-th choice), its arrows' XRC_MENU_DROP_UP / _DOWN */
#define XRC_MENU_DROP_ROWS 14
enum { XRC_MENU_DROP_ITEM = 1000, XRC_MENU_DROP_UP = 2000, XRC_MENU_DROP_DOWN = 2001 };
typedef struct {
	int row;                            /* (the page's row it belongs to) */
	int n, top, rows, sel, cur;         /* (n choices, 0: closed; rows of them shown from top; sel the marked one, cur the one in force) */
	char text[XRC_MENU_DROP_ROWS][40];
} XrcMenuDrop;
typedef struct {
	XrcMenuRow row[XRC_MENU_PAGE_ROWS];
	XrcMenuDrop drop;
	int n, sel;                         /* (sel: the chosen row's index, -1 none) */
	char help[100];                     /* (what the chosen row does, one sentence) */
	unsigned char opaque;               /* (over the game's own Settings screen: the background is black, not the dimmed picture) */
	unsigned char mouse;                /* (the mouse moved last: the pointer is drawn at mx, my, not at the chosen row) */
	float mx, my;                       /* (the pointer, in the surface's pixels) */
	char hint[72];                      /* (the footer's keys: what the last input used) */
} XrcMenuPage;
/* the rows in sight and the chosen one (xrc_menu.c's own; at most XRC_MENU_PAGE_ROWS); 0 while closed */
int xrc_menu_page(XrcMenuPage *p);
/* the game's own Settings screen, into the page's place: open while it is up, closed when it is closed */
void xrc_menu_watch_settings(void);
int xrc_menu_over_settings(void);

int xrc_menu_is_open(void);
void xrc_menu_show(int on);/* a key (SDL scancode): 1 -- the menu's (F1 opening it, anything while it is open but F5-F7, F11, F12) */
int xrc_menu_key(int scancode, int down, int repeat);
int xrc_boost_hotkey(int scancode, int down, int repeat);
void xrc_boost_pad_poll(int slot, unsigned held); /* (hle_dinput.c: the controller's hotkey inputs held now) */
extern unsigned xrc_boost_pad_eat; /* (the same, as a variable: read at every controller read) */
unsigned xrc_boost_pad_inputs(void); /* (the controller inputs that are hotkeys, bits: the game reads them as let go) */
void xrc_boost_release_all(void); /* (focus lost: the Speedhack button let go) */
int xrc_boost_speed_value(void); /* (the game speed asked for: the menu's slider) */ /* (the Boosters' hotkeys, XRC_BOOST_HOTKEYS: 1 -- the key's, taken) */
/* a controller's (Android: xrc_android.c) -- one step each */
enum { XRC_MN_UP, XRC_MN_DOWN, XRC_MN_LEFT, XRC_MN_RIGHT, XRC_MN_OK, XRC_MN_BACK, XRC_MN_SECT_PREV, XRC_MN_SECT_NEXT };
void xrc_menu_nav(int what);
/* an option changed from outside the page (xrc_touch.c's editor: XRC_TOUCH_OPACITY), as a row does: into the environment
 * and the .cfg. key: a literal (kept) */
void xrc_menu_set(const char *key, const char *val);
/* the lines to draw (at most max: the rows scrolled to keep the chosen one in sight); 0 while closed */
int xrc_menu_lines(XrcMenuLine *out, int max);
/* where the renderer drew those lines (surface pixels): the box's left / top, its width, a line's height, the first
 * line's top -- and the surface's size (a touch is mapped from the window's pixels) */
void xrc_menu_geom(int x0, int y0, int w, int line_h, int top, int surf_w, int surf_h);
/* a finger (Android): phase 0 down, 1 moved, 2 up; x, y in a cw x ch window -- 1: the menu's (it is open) */
int xrc_menu_touch(int phase, float x, float y, int cw, int ch);
/* the mouse: where the theme drew each row (the surface's pixels: its box, its control's span -- a slider's track, a
 * switch, a choice's pill -- and the item; sections are not in it) */
typedef struct { int x0, x1, y0, y1, cx0, cx1, m0, m1; short item; int a0, a1; } XrcMenuHit; /* (a0, a1: a choice's arrows end / begin there -- its text between them --, 0: no arrows) */
void xrc_menu_mouse_geom(int surf_w, int surf_h, int n, const XrcMenuHit *hit);
/* a mouse event: phase 0 moved, 1 left button, 2 right -- x, y in a cw x ch window (a move picks the row; a left click
 * on a slider's track sets it there, on a choice's left half steps it back, anywhere else forward; a right click steps
 * back, and one outside the rows closes) */
void xrc_menu_mouse(int phase, float x, float y, int cw, int ch);
/* 1: the theme has drawn the page at least once (its rows are known: a click can be placed) */
int xrc_menu_mouse_ready(void);
/* changes whenever what is drawn could have (Android's overlay: painted again) */
unsigned xrc_menu_version(void);

#endif
