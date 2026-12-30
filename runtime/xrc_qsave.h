/* xrc_qsave.h -- Quick Save / Quick Load (2026-12-23, FINAL FANTASY XIII): F1's QUICK SAVE section. See xrc_qsave.c. */
#ifndef XRC_QSAVE_H
#define XRC_QSAVE_H
#define XRC_QSAVE_SLOTS 10
#define XRC_QSAVE_COPIES 4 /* (of each slot: a ring) */
int xrc_qsave_have(void);                          /* 1: the slots' file is there (the menu's rows show) */
int xrc_qsave_slot(void);                          /* the chosen slot, 0..9 (XRC_QSAVE_SLOT) */
int xrc_qsave_used(int slot);                      /* 1: its chosen copy holds a save */
void xrc_qsave_text(int slot, char *o, size_t n);  /* "Slot 3, copy 2: Archylte Steppe, 23 Dec 14:05" */
int xrc_qsave_rot(int slot);                       /* the slot's rotation index, 0..3: the copy a load takes, the last one saved unless chosen otherwise */
void xrc_qsave_rot_step(int slot, int d);          /* on by d, around */
void xrc_qsave_next_text(int slot, char *o, size_t n); /* "Slot 3: saves to copy 3, replacing 23 Dec 13:50" */
void xrc_qsave_ask(int load);                      /* a save into / a load of the chosen slot, done at the next frames */
int xrc_qsave_key(int sc, unsigned mod, int down, int repeat); /* Alt + 0..9 (SDL scancode, SDL modifiers): 1 -- taken: a save into that slot; with Shift a load of it */
void xrc_qsave_frame(XCtx *c, unsigned long long frame); /* (hle_d3d9.c, at present, on the game's main thread) */
#endif
