/* xrc_theme.h -- the game's own look for the in-game options page (FFXIII-2's Settings screen): its row bands, a
 * pointer at the chosen row, the pad's button glyphs, the clockwork disc. The page's rows are xrc_menu.c's options,
 * unchanged: only the drawing is the game's. No mod is needed: the text is set in a built-in face (Noto Sans, OFL) and
 * the pictures are drawn -- with the HD GUI pack installed (XRC_HD_DIR) its font sheets, hand cursor and button glyphs
 * are used instead.
 *
 * The renderer paints RGBA8 premultiplied pixels (vk_d3d9.c uploads them and blends them over the picture, as the
 * Android touch controls are). XRC_MENU_STYLE=plain keeps the plain box. */
#ifndef XRC_THEME_H
#define XRC_THEME_H

#include "xrc_menu.h"

/* 1: the faces are made (the HD pack's sheets or the built-in one) -- the caller draws the page, not the plain box;
 * 0 only with XRC_MENU_STYLE=plain (or out of memory) */
int xrc_theme_ready(void);
/* the page into px (w x h, RGBA premultiplied; the whole surface: the dim, the bands, the text) */
void xrc_theme_paint(unsigned *px, int w, int h, const XrcMenuPage *p);
/* the achievement pop-up (xrc_ach.c) into px (w x h, RGBA premultiplied; the whole of it is the pop-up: a 5:1 panel --
 * its head line, the title, the description in up to two lines) */
void xrc_theme_paint_toast(unsigned *px, int w, int h, const char *head, const char *title, const char *desc);
/* (tests) the faces and pictures back */
void xrc_theme_free(void);

#endif
