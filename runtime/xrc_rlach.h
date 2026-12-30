/* xrc_rlach.h - RecompLauncher's achievements: the game's Steam achievements reported to RecompLauncher when it
 * started the game (RL_SESSION) -- xrc_rlach.c. Nothing without RL_SESSION. */
#ifndef XRC_RLACH_H
#define XRC_RLACH_H
void xrc_rlach_frame(void);                     /* each present (the first one starts the session) */
void xrc_rlach_unlock(unsigned n);              /* the game's achievement number (sgw.dll's [1](n): XIII, XIII-2) */
void xrc_rlach_event(const char *name);         /* by its Steam name (LR's SetAchievement) */
void xrc_rlach_progress(const char *name, unsigned value, unsigned target); /* (LR's IndicateAchievementProgress) */
void xrc_rlach_save_loaded(void);               /* a save loaded ("save_loaded": a burst of unlocks after it is not Ranked) */
void xrc_rlach_file_read(const char *path, unsigned long long n); /* a read of n bytes: a save's body -> xrc_rlach_save_loaded */
const char *xrc_rlach_name(unsigned n);         /* the Steam name of achievement n (0: none) */
#endif
