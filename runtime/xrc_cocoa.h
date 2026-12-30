/* xrc_cocoa.h: the game's window on macOS, in AppKit itself (xrc_cocoa.c) -- used by vk_d3d9.c's macOS part.
 * -DXRC_COCOA_EMU (Linux, tests only): the same code against GNUstep's AppKit on X11 instead (see xrc_cocoa.c). */
#ifndef XRC_COCOA_H
#define XRC_COCOA_H

enum { XRC_ME_KEY = 1, XRC_ME_MOTION, XRC_ME_BUTTON, XRC_ME_WHEEL, XRC_ME_FOCUS, XRC_ME_CLOSE };
typedef struct {
	int type;
	int a, b, c;          /* KEY: a = USB HID (SDL) scancode, b = down, c = a repeat; BUTTON: a = 1 left 2 middle 3 right
	                       * 4 / 5 back / forward (SDL's), b = down; FOCUS: a = gained */
	double x, y, dx, dy;  /* MOTION: x y in the content's points from its top left, dx dy the device's motion (points,
	                       * also while the pointer is held: xrc_mac_set_relative); WHEEL: dy notches, up positive */
} XrcMacEvent;

int xrc_mac_open(int w, int h, const char *title); /* the window (w x h points, fitted to the screen), shown; 0: none (said why) */
void *xrc_mac_layer(void);                         /* its CAMetalLayer (VK_EXT_metal_surface), 0 if it has none */
int xrc_mac_poll(XrcMacEvent *e);                  /* the next event (the system's handled on the way); 0: none waiting */
void xrc_mac_auto_size(int fullscreen, int *w, int *h); /* Auto resolution: the content's pixels the window will have (0: none) */
void xrc_mac_pixel_size(int *w, int *h);           /* the content's size in pixels (the drawable: Retina 2x) */
void xrc_mac_point_size(int *w, int *h);           /* ... in points (the events' coordinates) */
int xrc_mac_hidden(void);                          /* minimized, or wholly covered */
void xrc_mac_set_size(int w, int h);               /* the content w x h points (fitted to the screen) */
void xrc_mac_toggle_fullscreen(void);
void xrc_mac_set_relative(int on);                 /* the pointer held in the window and hidden (mouse look) */
void xrc_mac_alert(const char *title, const char *text); /* a message box, waited for (no window needed) */
#ifdef XRC_COCOA_EMU
int xrc_mac_x11(void **display, unsigned long *xwindow); /* (GNUstep: the X11 window, for an Xlib surface) */
#endif
#endif
