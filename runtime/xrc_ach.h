/* xrc_ach.h -- the achievements where there is no Steam (2026-12-16): Android and iOS. Each one the game unlocks -- the
 * same calls that unlock it on Steam (XIII / XIII-2: sgw.dll's [1](n), hle_system.c sgw_m1; LR: SetAchievement,
 * hle_steam_api.c) -- is kept in a file of the game's (xrc_achievements.txt in its AppData\Local folder of the runtime's
 * C: drive, beside its saves) and shown once in an in-game pop-up: "ACHIEVEMENT UNLOCKED", its title and description
 * (xrc_ach_list.h), sliding in at the top of the picture for a few seconds (vk_d3d9.c toast_page, drawn by xrc_theme.c
 * in the options page's look). An achievement already in the file is not shown again. LR also keeps its stats there
 * (GetStat / SetStat / StoreStats: some of its achievements count them) and answers GetAchievement from it.
 * XRC_ACH_LOCAL=1 turns it on elsewhere (a test: Windows / Linux), =0 off. Steam's own (host_steam.c) and
 * RecompLauncher's (xrc_rlach.c) are unchanged. Same file in WhiteRecomp, AlbaRecomp and WeissRecomp. */
#ifndef XRC_ACH_H
#define XRC_ACH_H

int xrc_ach_on(void);                                  /* 1: kept here and shown (Android, iOS; XRC_ACH_LOCAL) */
void xrc_ach_unlock(const char *name);                 /* an achievement, by its Steam name (ACV_EVENT_00, ACH_LEVEL_0) */
void xrc_ach_unlock_n(unsigned n);                     /* XIII / XIII-2: by sgw.dll's number (1..) */
int xrc_ach_has(const char *name);                     /* 1: earned here */
int xrc_ach_stat_get(const char *name, unsigned *raw); /* 1: kept here (its 32 bits, int or float as the game set them) */
void xrc_ach_stat_set(const char *name, unsigned raw);
void xrc_ach_store(void);                              /* the stats into the file (the game's StoreStats) */

/* the pop-up up now (the renderer, each frame): 1 while one shows. id: a new one each pop-up (paint it again);
 * slide: how far in, 0..1 (eased: in, held, out) */
typedef struct { char head[32], title[64], desc[128]; unsigned id; float slide; } XrcAchToast;
int xrc_ach_toast(XrcAchToast *t);
/* a note of the runtime's own in the same place, on every platform (Quick Save, xrc_qsave.c): shown at once, a new one
 * instead of the last; its head is empty (xrc_theme.c draws a floppy disk instead of the trophy) */
void xrc_toast_note(const char *title, const char *desc);

#endif
