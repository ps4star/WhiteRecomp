/* xrc_touch.h -- the touch controls of the phone and tablet ports (xrc_touch.c: the same file in WhiteRecomp, AlbaRecomp
 * and WeissRecomp), shared by Android (xrc_android.c) and iOS (xrc_ios.c), drawn by vk_d3d9.c (touch_overlay).
 *
 * The layout (2026-12-10, the player's picture of it): round translucent buttons with white labels, inside the screen's
 * safe area (the cutout / notch / Dynamic Island and the rounded corners: xrc_touch_insets, xrc_touch_corners):
 *   top left edge: LB, LT under it; top right edge: RB, RT under it;
 *   top centre, a row: L3, "1" (Back: select / skip), a small OPTIONS button (the in-game options menu, xrc_menu.c), "0"
 *   (Start: pause), R3;
 *   bottom right: the face buttons as a diamond -- Y top, X left, B right, A bottom.
 * No sticks are drawn while unused: a finger put down anywhere off the buttons makes one where it lands (a ring, its
 * reach, around a knob that follows the finger) -- the left stick on the screen's left half, the right stick (the
 * camera) on its right half. A finger landing on a button (or just around it) is that button, never a stick.
 * To the game the controls are one controller (xrc_touch_pad: SDL's numbering) -- A B X Y, Back, Start, L3 R3, LB RB, LT
 * RT as fully pulled triggers (axes 4 / 5), the two sticks (axes 0-3).
 * The in-game menu: the OPTIONS button, or LB + RB held together (both, so neither alone opens it in play); while it is
 * open every touch is the menu's (xrc_menu_touch: a tap on a row changes it, a drag scrolls, a tap off it closes it).
 * Shown from the start and whenever the screen is touched, hidden once a real controller is used (the platform calls
 * xrc_touch_show(0)); XRC_TOUCH=0: none at all (touches are the mouse, as before). */
#ifndef XRC_TOUCH_H
#define XRC_TOUCH_H
enum {
	XRC_TC_A, XRC_TC_B, XRC_TC_X, XRC_TC_Y, XRC_TC_LB, XRC_TC_RB, XRC_TC_LT, XRC_TC_RT, XRC_TC_L3, XRC_TC_R3,
	XRC_TC_BACK, /* "1" */
	XRC_TC_START, /* "0" */
	XRC_TC_OPT, /* the in-game options menu (not a controller button) */
	XRC_TC_N
};
typedef struct { float x, y, r; } XrcTouchCtl; /* a control's centre and radius, in the window's pixels */
/* where the controls go in a cw x ch window (its pixels), inside the safe area */
void xrc_touch_layout(int cw, int ch, XrcTouchCtl c[XRC_TC_N]);
const char *xrc_touch_label(int k); /* a control's label ("" for OPTIONS: drawn as three bars) */
/* XRC_TOUCH_LAYOUT=classic (2026-12-21, the launcher's Touch Controls "Classic"): the layout before 2026-12-10 -- A and B
 * bottom right with B above and left of it, "1" and "0" at the top either side of the middle (all on the picture, sized
 * by its height), LB / RB in the screen's top corners, "E" (Y: the main menu) under LB and "M" (X: the map) right of it,
 * an OPTIONS bar at the picture's bottom centre; no LT, RT, L3, R3 (radius 0: not drawn, never hit). Default: the new one */
int xrc_touch_classic(void);
float xrc_touch_stick_reach(int ch); /* a stick's ring radius (window pixels) for a window ch high */
/* bit 31: shown; bit 30: the in-game menu open; bit k: control k held */
unsigned xrc_touch_state(void);
/* stick k (0 left, 1 right): 1 while a finger holds it, its ring's centre (*cx, *cy) and the knob's (*kx, *ky), in the
 * window's pixels */
int xrc_touch_stick(int k, float *cx, float *cy, float *kx, float *ky);
unsigned xrc_touch_version(void); /* changes whenever what is drawn changes (a button, a stick moving) */
int xrc_touch_on(void);           /* 1: the touch controls are on (not XRC_TOUCH=0) */
/* the controller they are, in SDL's numbering (axes 0 left x, 1 left y, 2 right x, 3 right y -- -32767..32767, down /
 * right + -- 4 / 5 the triggers 0..32767; buttons 0 A, 1 B, 2 X, 3 Y, 4 Back, 6 Start, 7 L3, 8 R3, 9 LB, 10 RB): 1 while
 * shown (attached), 0 when not (axis / btn then zero; either may be 0) */
int xrc_touch_pad(short axis[6], unsigned char btn[15]);

/* ---- the layout editor (2026-12-21: the in-game menu's EDIT TOUCH LAYOUT) ----
 * Every control can be moved (dragged), resized (a second finger pinching, or SIZE - / +) and faded (OPACITY - / +) on
 * its own or -- MOVE: GROUP, the default (2026-12-22) -- with its group (the face buttons, a shoulder's two, the top
 * row...: dragged together as they are placed, pinched / sized about their middle, faded and reset together), on
 * the device itself; kept per device in a file beside the game's .cfg (xrc_cfg_path + ".touch"), the New and the Classic
 * layout each their own. While it is open the game gets nothing from the screen; DONE (or a controller used) ends it,
 * saved. xrc_touch_layout and the drawing give the edited places, sizes and opacities, in play and in the editor. */
enum { XRC_TE_SIZE_DN, XRC_TE_SIZE_UP, XRC_TE_OPA_DN, XRC_TE_OPA_UP, XRC_TE_RESET, XRC_TE_RESET_ALL, XRC_TE_GROUP, XRC_TE_DONE, XRC_TE_N };
typedef struct { float x, y, w, h; } XrcTouchRect; /* (window pixels) */
void xrc_touch_edit(int on);   /* 1: the editor open (the menu closed first by its caller); 0: closed, saved */
int xrc_touch_editing(void);
int xrc_touch_edit_sel(void);  /* the control chosen in the editor, -1 none */
int xrc_touch_edit_chosen(int k); /* 1: control k is chosen -- the chosen one, or (MOVE: GROUP) one of its group */
const char *xrc_touch_edit_sel_name(void); /* what is chosen: its group's name (MOVE: GROUP) or the control's */
/* the editor's panel and its buttons (for a cw x ch window): where they are, for the drawing and the touches alike */
void xrc_touch_edit_panel(int cw, int ch, XrcTouchRect *panel, XrcTouchRect b[XRC_TE_N]);
const char *xrc_touch_edit_label(int k);
const char *xrc_touch_name(int k); /* a control's name for the editor ("A", "LB", "BACK", "OPTIONS", ...) */
float xrc_touch_alpha(int k);      /* a control's own opacity (the editor's), 0.1..1 (1: as made) */
/* ---- the opacity of all of it (2026-12-23: the in-game menu's TOUCH OPACITY, the launcher's Touch Opacity) ----
 * XRC_TOUCH_OPACITY=0..100: one factor, 0.0 to 1.0 (default), on every control and the two sticks, over each control's
 * own; live. The controls work the same at any value, unseen at 0 too. So that nobody is left without them: faint or
 * unseen, they show for 4 s when they come on (the start, or the screen touched after a controller) and whenever a
 * finger off the buttons is held still for a second. In the editor, with nothing chosen, OPACITY - / + set it. */
float xrc_touch_opacity(void);     /* the factor, 0..1 */
float xrc_touch_draw_alpha(int k); /* what control k is drawn with now (k XRC_TC_N: the sticks) */
int xrc_touch_visible(void);       /* 0: nothing of them would be seen now (not drawn at all) */
void xrc_touch_tick(unsigned long long now_us); /* once a frame, by the drawing (the times above) */
float xrc_touch_scale(int k);      /* a control's size, 0.5..2.5 (1: as made) */
/* haptics: a short tick at a button pressed (XRC_TOUCH_HAPTICS, default on) -- the platform's (xrc_android.c); none
 * elsewhere (a weak stand-in) */
void xrc_haptic_tick(void);

/* ---- the platform's side (Android: the activity's thread; iOS: the main thread) ---- */
void xrc_touch_init(void);                          /* after the .cfgs (XRC_TOUCH): shown */
void xrc_touch_show(int on);                        /* 0: a real controller used (hidden); 1: the screen touched */
void xrc_touch_window(int cw, int ch);              /* the window's size in pixels (the touches' coordinates) */
void xrc_touch_insets(int l, int t, int r, int b);  /* the safe area's insets from the window's edges, pixels */
/* the screen's rounded corners' radii (pixels; 0: square), top left, top right, bottom right, bottom left: a control
 * that would reach past a corner's curve moves in along the edge */
void xrc_touch_corners(int tl, int tr, int br, int bl);
/* fingers: id the platform's own (stable while it is down), x y in the window's pixels. first: no other finger was
 * down (Android's ACTION_DOWN -- anything still held is let go first) */
void xrc_touch_down(int id, float x, float y, int first);
void xrc_touch_move(int id, float x, float y);
void xrc_touch_up(int id, float x, float y);
void xrc_touch_cancel(void); /* every finger let go (the last one up, a cancel, the window gone, the app in the background) */
#endif
