/* xrc_ios.h -- the iOS / iPadOS app around the game (xrc_ios.c, -DXRC_IOS: the same file in WhiteRecomp, AlbaRecomp and
 * WeissRecomp, the game's names from xrc_ios_game.h). A UIKit app whose main thread runs UIApplicationMain (the window,
 * the touches, the controllers, the app's comings and goings) and whose game runs on a thread of its own: the game's
 * main() (xrc_rt.c, renamed xrc_ios_game_main), drawing with Vulkan (MoltenVK) into the view's CAMetalLayer. */
#ifndef XRC_IOS_H
#define XRC_IOS_H
#ifdef XRC_IOS
enum {
	XRC_IE_KEY = 1, /* a: SDL scancode (a hardware keyboard's: UIKey's HID usage), b: down */
	XRC_IE_FOCUS,   /* a: active (0: the app resigned active -- a call, the app switcher: everything held let go) */
};
typedef struct { int type, a, b; } XrcIEvent;
void *xrc_ios_layer(void);               /* the view's CAMetalLayer (VK_EXT_metal_surface) -- 0 until the window is up */
void xrc_ios_pixel_size(int *w, int *h); /* the view's size in pixels (the layer's drawable size) */
int xrc_ios_hidden(void);                /* the app is in the background (or not yet shown): nothing is drawn */
int xrc_ios_poll(XrcIEvent *e);          /* the next event for the game's thread: 0 when there is none */
/* the game's thread, once a frame (vk_d3d9.c pump_events, before the frame is submitted): while the app is in the
 * background it waits here -- iOS ends an app that sends the GPU work from the background -- and returns when it is
 * back in front */
void xrc_ios_park(void);
/* a message to the player (the game's thread: waits until it is dismissed; drawn by UIKit on the main thread) */
void xrc_ios_alert(const char *title, const char *text);
int xrc_ios_refresh_hz(void); /* the screen's maximum refresh rate (60, or 120 on ProMotion screens) */
#endif
#endif
