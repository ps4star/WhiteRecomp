/* xrc_qsave.c - Quick Save / Quick Load (FINAL FANTASY XIII, 2026-12-23): ten slots, F1's QUICK SAVE section.
 *
 * THE SAVE. The game writes its whole save into memory first: 00806d50 (thiscall, a save manager) fills an image from every
 * block's writer. The manager [[0281c9bc] + 0x374] is its Retry's: its image stays in memory, in [manager + 0x68], an object
 * to lock (+ 0x1c), read (+ 4 the bytes, + 8 how many) and unlock (+ 0x20). (+ 0x370 is the save station's: never touched
 * here.) A quick save is that image and the leader's place and facing -- the image itself only knows a start point.
 *   in the field, and with the main menu open: made at once.
 *   in a battle: the moment before it. That image is made at each battle's start, while it loads (5 ms), with the place the
 *   leader was at up to 4 s before the enemies were met -- not beside them.
 * Whatever image the Retry manager had is put back after: the scripts make one before some battles, for the game's own Retry.
 *   in a cutscene or a conversation: refused.
 *
 * THE LOAD. The image is put in its block and the game goes its own way back to it, as Retry does. The zone's state machine
 * ([[02811190] + 0x14]; the names of its states at 026a1818, of its events at 026a1728; events by 00817400):
 *   the field: ENCOUNT_BACK --RESTART_REQ--> RESTART (a job: reset, the image read, the zone made) --> INIT --> FIELD_IDLE
 *   the main menu: closed as its own Back does (00817a30), then as the field
 *   a battle: PAUSE_REQ, then BATTLE_ABORT_REQ as the pause screen's button; its question answered "Retry" ([[02826a4c] +
 *   0xa4c] = 7); the battle ends itself, and ENCOUNT_BACK goes on to RESTART
 *   the Game Over screen: "Retry" chosen on it
 * then the leader is put where he stood. NEVER 0080ba30 (what RESTART's job runs) from the main thread: it waits for it.
 *
 * THE FILE. xrc_quicksave.bin in the save folder: a head, then XRC_QSAVE_SLOTS slots of XRC_QSAVE_COPIES copies each, a copy
 * of a fixed size (SLOT_SIZE), all there from the start and zero until used. A slot's copies are a ring: its rotation index
 * (the head's rot[slot]; F1's ROTATION INDEX) is the copy a load takes; a save goes to the next one, 3 -> 0, and the index
 * with it -- so the three saves before it are kept. (A slot whose chosen copy is empty: into that one, the index stays.) Each
 * slot has a ring of its own: saves into one never use up another's copies. A save is written the moment it is made: the
 * copy's head cleared, the image, the head with its CRC, then the index -- a run killed between leaves that copy empty and
 * the index on the save before. Its name is not a
 * save's (ff13-NN.dat), so neither the game nor Steam's cloud takes it. All of its reading and writing is on a thread of its
 * own: the game never waits for the disk.
 *
 * THE KEYS. Alt + 0..9: a save into that slot; Alt + Shift + 0..9: a load of it (xrc_qsave_key).
 *
 * XRC_QSAVE_SLOT: the chosen slot (without it: the newest save's). XRC_QSAVE=0: the feature off. Tools builds: XRC_QSAVE_TEST="s3000:4,l3600:4,...": a save
 * into / a load of a slot at those frames (S, L: so many frames into a battle; "r4000:42": slot 4's rotation index 2). */
#include "xrc_rt.h"
#ifndef XRC_GAME_FF13
#define XRC_GAME_FF13 1
#endif
#include "xrc_qsave.h"
#if XRC_GAME_FF13 && !defined(__EMSCRIPTEN__) && !defined(XRC_PS4)
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif
#include "xrc_env.h"
#include "xrc_tool_env.h"
#include "xrc_ach.h"
#include "xrc_menu.h"
#include "host_steam.h"
const char *host_save_folder(void);
const char *host_save_write_dir(void);
void host_mkdirs(const char *p); /* (host_steam.c) */

#define G M32(0x0282b230u)  /* (the progress block) */
#define ZM M32(0x02811190u) /* (the zone manager) */
#define SM M32(M32(0x0281c9bcu) + 0x374u)
enum { ST_INIT = 1, ST_FIELD_INIT, ST_FIELD, ST_FIELD_UNINIT, ST_ENCOUNT, ST_BATTLE_INIT, ST_BATTLE, ST_BATTLE_UNINIT, ST_EV_BATTLE_INIT = 0x10, ST_EV_BATTLE, ST_EV_BATTLE_UNINIT,
	ST_EV_BATTLE_PAUSE = 0x16, ST_FIELD_PAUSE = 0x17, ST_BATTLE_PAUSE = 0x18, ST_FIELD_PAUSE_WAIT = 0x1b, ST_BATTLE_PAUSE_WAIT = 0x1c, ST_FIELD_PAUSE_END = 0x1f, ST_BATTLE_PAUSE_END = 0x20,
	ST_ENCOUNT_BACK = 0x26, ST_SUMMON_INIT, ST_SUMMON, ST_SUMMON_UNINIT, ST_SAVE = 0x3c, ST_MENU_INIT, ST_MENU, ST_MENU_UNINIT, ST_INIT_START = 0x4a, ST_PAUSE_TO_RESTART, ST_FIELD_TO_RESET, ST_RESTART };
enum { EV_PAUSE = 0x18, EV_BATTLE_ABORT = 0x35, EV_RESTART = 0x37 };

/* ------------------------------------------------------------------------------------------------ the file */
#define HEAD_SIZE 4096
#define SLOT_SIZE 0x60000          /* (the image is 299,904 bytes; the head 256) */
#define IMG_MAX (SLOT_SIZE - 256)
#define FVERSION 2 /* (1: one copy a slot; test builds of 2026-12-23 only) */
typedef struct { char magic[8]; u32 version, slots, slot_size, head_size, copies, rot[XRC_QSAVE_SLOTS]; } FHead;
#define ROT_AT ((long)offsetof(FHead, rot))
typedef struct {
	u32 magic, version, n, crc;      /* (magic 0: an empty slot; crc: the image's and this head's, with crc 0) */
	long long when;                  /* (unix time) */
	u32 zone, lead, have_p, kind;    /* (kind: 0 the field, 1 the menu, 2 before a battle) */
	float p[3], ry;
	u32 rest[50];
} SHead;
_Static_assert(sizeof(SHead) == 256, "a slot's head is 256 bytes");
#define SMAGIC 0x544f4c53u /* "SLOT" */
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER; /* (heads, io_*: the menu's reads, the file's thread, the game's) */
static SHead heads[XRC_QSAVE_SLOTS][XRC_QSAVE_COPIES];
static u32 rot[XRC_QSAVE_SLOTS];   /* (the rotation indices; mu) */
static volatile int rot_new;       /* (chosen in the menu: to be written) */
static char path[1200];
static volatile int have;          /* (0 not looked, 1 there, -1 no file can be made) */
static volatile int io_busy;       /* (its thread runs: IO_*) */
static volatile int io_done;       /* (it ended: 1 well, -1 not; taken by the frame) */
enum { IO_OPEN = 1, IO_WRITE, IO_READ, IO_ROT };
static struct { int op, slot, copy; SHead h; unsigned char *img; } io;
static u32 crc_of(const SHead *h, const unsigned char *img) {
	static u32 t[256];
	SHead c = *h;
	const unsigned char *p = (const unsigned char *)&c;
	u32 r = 0xffffffffu, i, k;
	if (!t[1]) for (i = 256; i-- > 0;) { u32 v = i; for (k = 0; k < 8; k++) v = v & 1u ? 0xedb88320u ^ (v >> 1) : v >> 1; t[i] = v; }
	c.crc = 0;
	for (i = 0; i < sizeof c; i++) r = t[(r ^ p[i]) & 255u] ^ (r >> 8);
	for (i = 0; i < h->n; i++) r = t[(r ^ img[i]) & 255u] ^ (r >> 8);
	return ~r;
}
static int sync_(FILE *f) {
	if ((fflush)(f)) return 0; /* (not the macro of xrc_quiet.h) */
#ifdef _WIN32
	return _commit(_fileno(f)) == 0;
#else
	return fsync(fileno(f)) == 0;
#endif
}
static long slot_at(int s, int k) { return HEAD_SIZE + ((long)s * XRC_QSAVE_COPIES + k) * SLOT_SIZE; }
static int put_at(FILE *f, long at, const void *d, size_t n) { return fseek(f, at, SEEK_SET) == 0 && fwrite(d, 1, n, f) == n; }
static int file_ok(FILE *f, FHead *h) {
	return fread(h, sizeof *h, 1, f) == 1 && !memcmp(h->magic, "XRCQSAVE", 8) && h->version == FVERSION && h->slots == XRC_QSAVE_SLOTS && h->copies == XRC_QSAVE_COPIES && h->slot_size == SLOT_SIZE && h->head_size == HEAD_SIZE
		&& fseek(f, 0, SEEK_END) == 0 && ftell(f) >= slot_at(XRC_QSAVE_SLOTS, 0);
}
static int file_make(void) { /* (whole, all its slots zero, under another name first) */
	char tmp[1240];
	static const unsigned char zero[4096];
	FHead h = {{'X', 'R', 'C', 'Q', 'S', 'A', 'V', 'E'}, FVERSION, XRC_QSAVE_SLOTS, SLOT_SIZE, HEAD_SIZE, XRC_QSAVE_COPIES, {0}};
	FILE *f;
	long k;
	int r = 1;
	snprintf(tmp, sizeof tmp, "%s.new", path);
	if (!(f = fopen(tmp, "wb"))) { /* (a new install: the game makes its save folder at its first save only -- made here. 2026-12-24) */
		char d[1240];
		size_t n;
		snprintf(d, sizeof d, "%s", path);
		for (n = strlen(d); n && d[n - 1] != '/' && d[n - 1] != '\\'; n--) {}
		if (n < 2) return 0;
		d[n - 1] = 0;
		host_mkdirs(d);
		if (!(f = fopen(tmp, "wb"))) return 0;
	}
	for (k = 0; r && k < slot_at(XRC_QSAVE_SLOTS, 0); k += (long)sizeof zero) r = fwrite(zero, 1, sizeof zero, f) == sizeof zero;
	r = r && put_at(f, 0, &h, sizeof h) && sync_(f);
	if (fclose(f)) r = 0;
	if (r && rename(tmp, path)) r = 0;
	if (!r) remove(tmp);
	return r;
}
static int io_open(void) {
	FILE *f;
	FHead h;
	SHead hs[XRC_QSAVE_SLOTS][XRC_QSAVE_COPIES];
	u32 ro[XRC_QSAVE_SLOTS];
	int s, k, ok, n = 0;
	memset(hs, 0, sizeof hs);
	memset(ro, 0, sizeof ro);
	if ((f = fopen(path, "rb"))) {
		ok = file_ok(f, &h);
		if (ok) for (s = 0; s < XRC_QSAVE_SLOTS; s++) {
			int any = 0, best = 0;
			for (k = 0; k < XRC_QSAVE_COPIES; k++) {
				SHead *p = &hs[s][k];
				if (fseek(f, slot_at(s, k), SEEK_SET) || fread(p, sizeof *p, 1, f) != 1 || p->magic != SMAGIC || p->version != 1 || !p->n || p->n > IMG_MAX) memset(p, 0, sizeof *p);
				else any = 1;
				if (p->when > hs[s][best].when) best = k;
			}
			n += any;
			ro[s] = h.rot[s] < XRC_QSAVE_COPIES ? h.rot[s] : (u32)best;
		}
		fclose(f);
		if (!ok) { /* (not one of ours, or cut short: kept beside, never written over) */
			char old[1260];
			snprintf(old, sizeof old, "%s.%lld.bad", path, (long long)time(0));
			xrc_log("xrc: quick save: %s is not a whole quick save file: kept as %s\n", path, old);
			if (rename(path, old) || !file_make()) return 0;
		}
	} else if (!file_make()) return 0;
	pthread_mutex_lock(&mu);
	memcpy(heads, hs, sizeof heads);
	memcpy(rot, ro, sizeof rot);
	pthread_mutex_unlock(&mu);
	xrc_log("xrc: quick save: %s, %d of %d slots used\n", path, n, XRC_QSAVE_SLOTS);
	return 1;
}
static int io_write(void) {
	FILE *f = fopen(path, "r+b");
	SHead z;
	long at = slot_at(io.slot, io.copy);
	u32 k = (u32)io.copy;
	int r;
	if (!f) return 0;
	memset(&z, 0, sizeof z);
	pthread_mutex_lock(&mu);
	heads[io.slot][io.copy] = z;
	pthread_mutex_unlock(&mu);
	r = put_at(f, at, &z, sizeof z) && sync_(f) && put_at(f, at + (long)sizeof z, io.img, io.h.n) && sync_(f) && put_at(f, at, &io.h, sizeof io.h) && sync_(f)
		&& put_at(f, ROT_AT + (long)io.slot * 4, &k, 4) && sync_(f);
	if (fclose(f)) r = 0;
	if (r) { pthread_mutex_lock(&mu); heads[io.slot][io.copy] = io.h; rot[io.slot] = k; pthread_mutex_unlock(&mu); }
	return r;
}
static int io_rot(void) { /* (the indices as the menu has them) */
	FILE *f = fopen(path, "r+b");
	u32 ro[XRC_QSAVE_SLOTS];
	int r;
	if (!f) return 0;
	pthread_mutex_lock(&mu);
	memcpy(ro, rot, sizeof ro);
	pthread_mutex_unlock(&mu);
	r = put_at(f, ROT_AT, ro, sizeof ro) && sync_(f);
	if (fclose(f)) r = 0;
	return r;
}
static int io_read(void) {
	FILE *f = fopen(path, "rb");
	int r;
	if (!f) return 0;
	r = fseek(f, slot_at(io.slot, io.copy), SEEK_SET) == 0 && fread(&io.h, sizeof io.h, 1, f) == 1 && io.h.magic == SMAGIC && io.h.version == 1 && io.h.n && io.h.n <= IMG_MAX
		&& (io.img = (unsigned char *)malloc(io.h.n)) != 0 && fread(io.img, 1, io.h.n, f) == io.h.n && crc_of(&io.h, io.img) == io.h.crc;
	fclose(f);
	if (!r) { free(io.img); io.img = 0; }
	return r;
}
static void *io_thread(void *a) {
	static int said;
	int r = 0;
	(void)a;
	switch (io.op) {
	case IO_OPEN: r = io_open(); __atomic_store_n(&have, r ? 1 : -1, __ATOMIC_RELEASE); if (!r && !said) { said = 1; xrc_log("xrc: quick save: %s cannot be made or read: no quick saves for now\n", path); } break;
	case IO_WRITE: r = io_write(); break;
	case IO_READ: r = io_read(); break;
	case IO_ROT: r = io_rot(); break;
	}
	__atomic_store_n(&io_done, r ? 1 : -1, __ATOMIC_RELEASE);
	return 0;
}
static int io_start(int op) { /* (io's fields set; one at a time) */
	pthread_t t;
	io.op = op;
	io_done = 0;
	__atomic_store_n(&io_busy, op, __ATOMIC_RELEASE);
	if (pthread_create(&t, 0, io_thread, 0)) { io_busy = 0; return 0; }
	pthread_detach(t);
	return 1;
}

/* ------------------------------------------------------------------------------------------------ the menu's */
static volatile int asked; /* (1 + slot a save, 101 + slot a load; taken by the frame) */
static const char *place_of(u32 z) {
	static const struct { unsigned char z; const char *n; } t[] = {
		{2, "Lake Bresha"}, {3, "Palamecia"}, {4, "Vile Peaks"}, {6, "Nautilus"}, {8, "Palumpolum"}, {10, "Sunleth Waterscape"}, {15, "Gapra Whitewood"}, {16, "Hanging Edge"},
		{17, "Pulse Vestige"}, {18, "Fifth Ark"}, {19, "Eden"}, {20, "Yaschas Massif"}, {21, "Vallis Media"}, {22, "Mah'habara"}, {23, "Archylte Steppe"}, {24, "Sulyya Springs"},
		{26, "Taejin's Tower"}, {27, "Oerba"}, {29, "Orphan's Cradle"}, {30, "Faultwarrens"}, {105, "Seventh Ark"}};
	unsigned k;
	for (k = 0; k < sizeof t / sizeof t[0]; k++) if (t[k].z == z) return t[k].n;
	return "Somewhere";
}
int xrc_qsave_have(void) { return __atomic_load_n(&have, __ATOMIC_ACQUIRE) == 1; }
int xrc_qsave_slot(void) {
	const char *e = xrc_getenv("XRC_QSAVE_SLOT");
	int s = e && *e ? atoi(e) : 0;
	return s < 0 || s >= XRC_QSAVE_SLOTS ? 0 : s;
}
int xrc_qsave_used(int s) {
	int r;
	pthread_mutex_lock(&mu);
	r = s >= 0 && s < XRC_QSAVE_SLOTS && heads[s][rot[s]].magic == SMAGIC;
	pthread_mutex_unlock(&mu);
	return r;
}
int xrc_qsave_rot(int s) {
	int r;
	pthread_mutex_lock(&mu);
	r = s >= 0 && s < XRC_QSAVE_SLOTS ? (int)rot[s] : 0;
	pthread_mutex_unlock(&mu);
	return r;
}
void xrc_qsave_rot_step(int s, int d) {
	if (s < 0 || s >= XRC_QSAVE_SLOTS) return;
	pthread_mutex_lock(&mu);
	rot[s] = (rot[s] + (d < 0 ? XRC_QSAVE_COPIES - 1u : 1u)) % XRC_QSAVE_COPIES;
	pthread_mutex_unlock(&mu);
	__atomic_store_n(&rot_new, 1, __ATOMIC_RELEASE);
}
/* the copy a save into the slot goes to */
static int copy_next(int s) {
	int k;
	pthread_mutex_lock(&mu);
	k = (int)rot[s];
	if (heads[s][k].magic == SMAGIC) k = (k + 1) % XRC_QSAVE_COPIES;
	pthread_mutex_unlock(&mu);
	return k;
}
static void when_of(const SHead *h, char *o, size_t n) { /* ("23 Dec 14:05") */
	static const char *const mon[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
	time_t t = (time_t)h->when;
	struct tm g;
	memset(&g, 0, sizeof g);
#ifdef _WIN32
	localtime_s(&g, &t);
#else
	localtime_r(&t, &g);
#endif
	snprintf(o, n, "%d %s %02d:%02d", g.tm_mday, mon[g.tm_mon % 12], g.tm_hour, g.tm_min);
}
static void what_of(const SHead *h, char *o, size_t n) { /* ("Archylte Steppe, 23 Dec 14:05") */
	char w[40];
	when_of(h, w, sizeof w);
	snprintf(o, n, "%s%s, %s", h->kind == 2 ? "before a battle, " : "", place_of(h->zone), w);
}
void xrc_qsave_text(int s, char *o, size_t n) {
	SHead h;
	char w[80];
	int k;
	if (s < 0 || s >= XRC_QSAVE_SLOTS) s = 0;
	pthread_mutex_lock(&mu);
	k = (int)rot[s];
	h = heads[s][k];
	pthread_mutex_unlock(&mu);
	if (h.magic != SMAGIC) { snprintf(o, n, "Slot %d, copy %d: empty", s, k); return; }
	what_of(&h, w, sizeof w);
	snprintf(o, n, "Slot %d, copy %d: %s", s, k, w);
}
void xrc_qsave_next_text(int s, char *o, size_t n) {
	SHead h;
	char w[40];
	int k;
	if (s < 0 || s >= XRC_QSAVE_SLOTS) s = 0;
	k = copy_next(s);
	pthread_mutex_lock(&mu);
	h = heads[s][k];
	pthread_mutex_unlock(&mu);
	if (h.magic != SMAGIC) { snprintf(o, n, "Slot %d: saves to copy %d", s, k); return; }
	when_of(&h, w, sizeof w);
	snprintf(o, n, "Slot %d: saves to copy %d, replacing %s", s, k, w);
}
/* Alt + a number key (the top row's; not the keypad's, whose digits with Alt type a character on Windows): a save into that
 * slot; Alt + Shift + it: a load of it. The slot is the chosen one from then on (an empty one's load: not). Not with Ctrl
 * (AltGr is Ctrl + Alt there) */
int xrc_qsave_key(int sc, unsigned mod, int down, int repeat) {
	char v[2] = {0, 0};
	int s = sc == 39 ? 0 : sc - 29, load = (mod & 3u) != 0;
	if (sc < 30 || sc > 39 || !down || !(mod & 0x300u) || (mod & 0xc0u) || !xrc_qsave_have()) return 0;
	if (repeat) return 1;
	v[0] = (char)('0' + s);
	if (s != xrc_qsave_slot() && (!load || xrc_qsave_used(s))) xrc_menu_set("XRC_QSAVE_SLOT", v);
	xrc_log("xrc: quick save: Alt+%s%d\n", load ? "Shift+" : "", s);
	__atomic_store_n(&asked, (load ? 101 : 1) + s, __ATOMIC_RELEASE);
	return 1;
}
void xrc_qsave_ask(int load) { __atomic_store_n(&asked, (load ? 101 : 1) + xrc_qsave_slot(), __ATOMIC_RELEASE); }

/* ------------------------------------------------------------------------------------------------ the game's */
static int ok(u32 p) { return p >= 0x10000u && p < 0xfff00000u; }
static u32 call(XCtx *c, u32 fn, u32 ecx, int n, u32 *a) { /* (the registers kept) */
	u32 eax = c->eax, cx = c->ecx, dx = c->edx, bx = c->ebx, r;
	c->ecx = ecx;
	r = xrc_call_guest(c, fn, n, a);
	c->eax = eax; c->ecx = cx; c->edx = dx; c->ebx = bx;
	return r;
}
static void event(XCtx *c, u32 e) { u32 a[1]; a[0] = e; call(c, 0x00817400u, M32(ZM + 0x14u), 1, a); }
/* the leader's engine handle, as ovr_game.c vst_eh: by the character's name */
static u32 leader(XCtx *c, int *who) {
	static const u32 rec[6] = {13, 16, 14, 9, 17, 11};
	static const char *const nm[6] = {"lightning", "snow", "sazz", "fang", "vanira", "hope"};
	static u32 gs[6];
	u32 lead = M32(G + 0x80u), esp0 = c->esp, obj, out, ob, sl, h = 0xffffffffu, eh = 0xffffffffu, e, a[2];
	int k;
	for (k = 0; k < 6 && rec[k] != lead; k++) {}
	*who = k;
	if (k == 6) return eh;
	if (!gs[k]) { gs[k] = xrc_alloc(32, 16); memset(xrc_mem + gs[k], 0, 32); strcpy((char *)xrc_mem + gs[k], nm[k]); }
	c->esp -= 0x80u; obj = c->esp + 0x20u; out = c->esp + 0x40u; ob = c->esp + 0x60u; sl = c->esp + 0x70u;
	a[0] = gs[k]; call(c, 0x004112b0u, obj, 1, a);
	a[0] = out; a[1] = obj; e = call(c, 0x00b27680u, 0, 2, a);
	if (ok(e)) h = M32(e + 0xcu);
	if (h != 0xffffffffu) {
		M16(ob) = 1; M16(ob + 2u) = 0; M32(ob + 4u) = h; M16(sl) = 2; M16(sl + 2u) = 0; M32(sl + 4u) = ob; M32(out) = 0xffffffffu;
		a[0] = out; a[1] = sl; call(c, 0x00bf69b0u, 0, 2, a); eh = M32(out);
	}
	c->esp = esp0;
	return eh;
}
static void place_get(XCtx *c, u32 eh, float *p, float *ry) {
	u32 esp0 = c->esp, b, a[2];
	float z[3];
	c->esp -= 0x80u; b = c->esp + 0x20u;
	a[0] = eh; a[1] = b; call(c, 0x006c3550u, 0, 2, a); memcpy(p, xrc_mem + b, 12);
	a[0] = eh; a[1] = b; call(c, 0x006c3170u, 0, 2, a); memcpy(z, xrc_mem + b + 0x20u, 12);
	*ry = atan2f(z[0], z[2]);
	c->esp = esp0;
}
static void place_put(XCtx *c, u32 eh, const float *p, float ry) {
	u32 esp0 = c->esp, b, a[3];
	float one = 1.0f;
	c->esp -= 0x40u; b = c->esp + 0x20u;
	memcpy(xrc_mem + b, p, 12); memcpy(xrc_mem + b + 12u, &one, 4);
	a[0] = eh; a[1] = b; a[2] = 1; call(c, 0x006c3450u, 0, 3, a);
	a[0] = eh; memcpy(&a[1], &ry, 4); call(c, 0x006c3ad0u, 0, 2, a);
	c->esp = esp0;
}
/* the Retry manager's image. what: 1 a copy into *b (malloc); 2 *b (n bytes) into it. Its size, 0: there is none */
static u32 image(XCtx *c, int what, unsigned char **b, u32 n) {
	u32 h = M32(SM + 0x68u), v, p, len;
	if (!ok(h) || !ok(v = M32(h))) return 0;
	call(c, M32(v + 0x1cu), h, 0, 0);
	len = call(c, M32(v + 8u), h, 0, 0);
	p = call(c, M32(v + 4u), h, 0, 0);
	if (!ok(p) || len < 0x10000u || len > IMG_MAX) len = 0;
	else if (what == 1) { if (!(*b = (unsigned char *)malloc(len))) len = 0; else memcpy(*b, xrc_mem + p, len); }
	else if (what == 2) { if (len != n) len = 0; else memcpy(xrc_mem + p, *b, len); }
	call(c, M32(v + 0x20u), h, 0, 0);
	return len;
}
static void image_make(XCtx *c) { call(c, 0x00806d50u, SM, 0, 0); }
/* an image of now (malloc), the one the manager had put back. Its size, 0: none */
static u32 snap(XCtx *c, unsigned char **img) {
	unsigned char *was = 0;
	u32 wn = image(c, 1, &was, 0), n;
	image_make(c);
	n = image(c, 1, img, 0);
	if (wn && !image(c, 2, &was, wn)) xrc_log("xrc: quick save: the Retry image could not be put back\n");
	free(was);
	return n;
}
/* the image put in its block (made first when there is none, or of another size) */
static int image_put(XCtx *c, unsigned char *img, u32 n) {
	if (image(c, 2, &img, n)) return 1;
	image_make(c);
	return image(c, 2, &img, n) != 0;
}
/* the state machine put into a state, no entry or exit run (only from the idle field) */
static int state_put(u32 st) {
	u32 f = M32(M32(ZM + 0x14u) + 0x50u), t, n;
	if (!ok(f) || !ok(t = M32(f + 0x2cu)) || !ok(t = M32(t + 8u)) || !ok(n = M32(t + st * 4u))) return 0;
	M32(f) = M32(n + 0x18u);
	return 1;
}

/* ------------------------------------------------------------------------------------------------ a save, a load */
enum { K_FIELD, K_MENU, K_BATTLE };
static int sv_slot = -1; static unsigned long long sv_until; /* (a save waiting for a moment it can be made) */
static SHead bt_h; static unsigned char *bt_img;            /* (the battle now: its start's image, 0 none; the place) */
static struct { float p[3], ry; } trail[8]; static int ntrail; static unsigned long long trail_at; /* (where the leader was, each half second in the field; the newest last) */
static struct {
	int step, slot, copy, sent, placed; /* (step: 0 none, 1 its file read, 2 to the restart, 3 the restart runs, 4 settling) */
	unsigned long long t0, until, at;
	u32 st;
	SHead h;
	unsigned char *img;
} ld;
static void say(const char *t, const char *d) { xrc_log("xrc: quick save: %s%s%s\n", t, d && *d ? " -- " : "", d ? d : ""); xrc_toast_note(t, d); }
static int in_battle(u32 st) {
	return st == ST_ENCOUNT || st == ST_BATTLE_INIT || st == ST_BATTLE || (st >= ST_EV_BATTLE_INIT && st <= ST_EV_BATTLE_UNINIT) || st == ST_EV_BATTLE_PAUSE || st == ST_BATTLE_PAUSE || st == ST_BATTLE_PAUSE_WAIT
		|| st == ST_BATTLE_PAUSE_END || (st >= ST_SUMMON_INIT && st <= ST_SUMMON_UNINIT) || st == ST_PAUSE_TO_RESTART;
}
static int passing(u32 st) { /* (soon another: worth waiting for) */
	return st == ST_INIT || st == ST_FIELD_INIT || st == ST_FIELD_UNINIT || st == ST_BATTLE_UNINIT || st == ST_ENCOUNT_BACK || st == ST_FIELD_PAUSE_WAIT || st == ST_FIELD_PAUSE_END || st == ST_SAVE || st == ST_MENU_INIT || st == ST_MENU_UNINIT || st == ST_INIT_START || st == ST_RESTART;
}
static void head_now(XCtx *c, SHead *h, int kind) {
	int who;
	u32 eh;
	memset(h, 0, sizeof *h);
	h->magic = SMAGIC; h->version = 1; h->kind = (u32)kind; h->when = (long long)time(0); h->zone = M32(G + 0x1d68u);
	if ((eh = leader(c, &who)) != 0xffffffffu) { h->have_p = 1; place_get(c, eh, h->p, &h->ry); }
	h->lead = (u32)who;
}
static int save_now(XCtx *c, int slot, int kind) {
	unsigned long long t = xrc_now_us();
	SHead h;
	unsigned char *img = 0;
	if (kind == K_BATTLE) {
		h = bt_h; h.when = (long long)time(0);
		if (!(img = (unsigned char *)malloc(h.n))) return 0;
		memcpy(img, bt_img, h.n);
	} else { head_now(c, &h, kind); if (!(h.n = snap(c, &img))) return 0; }
	h.crc = 0;
	io.slot = slot; io.copy = copy_next(slot); io.h = h; io.img = img;
	io.h.crc = crc_of(&h, img);
	if (!io_start(IO_WRITE)) { free(img); io.img = 0; return 0; }
	xrc_log("xrc: quick save: slot %d copy %d: %u bytes, zone %u, leader %u at %.2f %.2f %.2f%s, %.2f ms\n", slot, io.copy, h.n, h.zone, h.lead, h.p[0], h.p[1], h.p[2], kind == K_BATTLE ? " (before this battle)" : kind == K_MENU ? " (the menu open)" : "", (double)(xrc_now_us() - t) / 1000.0);
	return 1;
}
static void save_step(XCtx *c, u32 st) {
	int kind = st == ST_FIELD || st == ST_FIELD_PAUSE ? K_FIELD : st == ST_MENU ? K_MENU : in_battle(st) && bt_img ? K_BATTLE : -1, s = sv_slot;
	if (kind < 0) {
		if ((passing(st) || st == ST_ENCOUNT || st == ST_BATTLE_INIT) && xrc_now_us() < sv_until) return;
		sv_slot = -1;
		say("Not saved", "Quick Save works in the field, in the menu and in battle, not in a scene.");
		return;
	}
	if (io_busy) return;
	sv_slot = -1;
	if (!save_now(c, s, kind)) say("Not saved", "The game had no save to give. Try again in the field.");
}
static void load_end(const char *t, const char *d) {
	if (t) say(t, d);
	free(ld.img);
	memset(&ld, 0, sizeof ld);
}
/* the Game Over screen's Retry pressed ([02826a4c] + 0x990: its panel; the panel's list: + 0x70 the choice, 1 Retry, + 0x38's
 * third byte 3 once it is taken -- what 008ed980 waits for) */
static int gameover_retry(XCtx *c) {
	u32 m = M32(0x02826a4cu), a[2], w, l = 0;
	if (!ok(m) || !M32(m + 0xa50u) || M32(m + 0x990u) == 0xffffffffu) return 0;
	call(c, 0x008e8690u, m, 0, 0);
	a[0] = M32(m + 0x990u); a[1] = 1;
	w = call(c, 0x008ee9c0u, m, 2, a);
	if (ok(w) && ok(M32(w))) l = call(c, M32(M32(w) + 0x58u), w, 0, 0);
	if (ok(l)) { M32(l + 0x70u) = 1; M32(l + 0x38u) = (M32(l + 0x38u) & 0xff00ffffu) | 0x30000u; }
	call(c, 0x008e86b0u, m, 0, 0);
	return ok(l);
}
/* the pause screen's question (Retry / Quit / Cancel) answered Retry: + 0xa4c 1 before its window is made, 2 while it is up
 * (the window, by its name at 02826a90, closed as its own button does it: 008ec88e), 7 what 008ecf70 takes for Retry */
static int pause_retry(XCtx *c) {
	u32 m = M32(0x02826a4cu), a[2], w, k;
	if (!ok(m) || (M32(m + 0xa4cu) != 1 && M32(m + 0xa4cu) != 2)) return 0;
	call(c, 0x008e8690u, m, 0, 0);
	if (M32(m + 0xa4cu) == 2) {
		a[0] = 0x02826a90u; a[1] = 0;
		w = call(c, 0x008eea60u, m, 2, a);
		k = ok(w) && ok(M32(w)) ? call(c, M32(M32(w) + 4u), w, 0, 0) : 0;
		if (ok(k) && ok(M32(k))) { a[0] = 0; call(c, M32(M32(k) + 0x10cu), k, 1, a); }
	}
	M32(m + 0xa4cu) = 7;
	call(c, 0x008e86b0u, m, 0, 0);
	return 1;
}
static void load_step(XCtx *c, u32 st, unsigned long long frame) {
	unsigned long long now = xrc_now_us();
	int fresh = st != ld.st; /* (this state's first frame) */
	if (fresh) { xrc_log("xrc: quick save: load: state %02x (%.1f s)\n", st, (double)(now - ld.t0) / 1e6); ld.st = st; ld.at = frame; ld.sent = 0; }
	if (ld.step >= 2 && now > ld.until) { load_end("Not loaded", "The game did not come to rest. Try again in the field."); return; }
	if (ld.step == 2) {
		if (st == ST_RESTART) { ld.step = 3; return; }
		if (st == ST_FIELD) {
			if (!image_put(c, ld.img, ld.h.n)) { load_end("Not loaded", "This save does not fit this version of the game."); return; }
			if (!state_put(ST_ENCOUNT_BACK)) { load_end("Not loaded", ""); return; }
			event(c, EV_RESTART);
			ld.step = 3;
		} else if (st == ST_MENU) {
			if (!ld.sent) { ld.sent = 1; call(c, 0x00817a30u, M32(ZM + 0x14u), 0, 0); }
		} else if (st == ST_BATTLE || st == ST_FIELD_PAUSE) {
			if (!ld.sent && frame > ld.at + 2) { if (st == ST_BATTLE && ld.placed) { load_end("Not loaded", "This battle cannot be left."); return; } ld.sent = 1; M32(M32(ZM + 0x14u) + 0x94u) = 0; event(c, EV_PAUSE); }
		} else if (st == ST_BATTLE_PAUSE) {
			if (!ld.sent && frame > ld.at + 2) { /* (here a second time: the battle's question was refused -- on again) */
				ld.sent = 1;
				M32(M32(ZM + 0x14u) + 0x94u) = 0;
				if (ld.placed) event(c, EV_PAUSE);
				else { ld.placed = 1; event(c, EV_BATTLE_ABORT); }
			}
		} else if (st == ST_PAUSE_TO_RESTART) {
			if (!ld.sent && pause_retry(c)) ld.sent = 1;
		} else if (st == ST_BATTLE_UNINIT || st == ST_ENCOUNT_BACK) {
			if (fresh && !image_put(c, ld.img, ld.h.n)) xrc_log("xrc: quick save: the image does not go in here\n");
			if (st == ST_ENCOUNT_BACK && !ld.sent && gameover_retry(c)) { ld.sent = 1; xrc_log("xrc: quick save: Game Over: Retry chosen\n"); }
		} else if (!passing(st) && !in_battle(st)) load_end("Not loaded", "Quick Load works in the field, in the menu and in battle, not in a scene.");
	} else if (ld.step == 3) {
		if (st == ST_RESTART) ld.placed = 2;
		else if (st == ST_FIELD && ld.placed == 2) { ld.step = 4; ld.at = frame + 5; }
	} else if (ld.step == 4 && frame >= ld.at) {
		int who;
		u32 eh = leader(c, &who);
		char t[40];
		if (eh != 0xffffffffu && ld.h.have_p) place_put(c, eh, ld.h.p, ld.h.ry);
		xrc_log("xrc: quick save: slot %d copy %d loaded in %.1f s: zone %u (saved %u), leader %d (saved %u)\n", ld.slot, ld.copy, (double)(now - ld.t0) / 1e6, M32(G + 0x1d68u), ld.h.zone, who, ld.h.lead);
		snprintf(t, sizeof t, "Slot %d, copy %d loaded", ld.slot, ld.copy);
		load_end(t, place_of(ld.h.zone));
	}
}
static void io_take(void) { /* (the file's thread ended) */
	int r = __atomic_load_n(&io_done, __ATOMIC_ACQUIRE), op = io_busy;
	char t[40], d[100];
	if (!op || !r) return;
	io_done = 0;
	if (op == IO_OPEN) { /* (no slot chosen, or the .cfg made again by the launcher: the newest save's) */
		const char *e = xrc_getenv("XRC_QSAVE_SLOT");
		int s, k;
		long long best = 0;
		if (!e || !*e) {
			snprintf(t, sizeof t, "0");
			for (s = 0; s < XRC_QSAVE_SLOTS; s++) for (k = 0; k < XRC_QSAVE_COPIES; k++) if (heads[s][k].when > best) { best = heads[s][k].when; snprintf(t, sizeof t, "%d", s); }
			xrc_setenv("XRC_QSAVE_SLOT", t, 1);
		}
	} else if (op == IO_WRITE) {
		free(io.img); io.img = 0;
		snprintf(t, sizeof t, "Saved to slot %d, copy %d", io.slot, io.copy);
		what_of(&io.h, d, sizeof d);
		if (d[0] == 'b') d[0] = 'B';
		if (r > 0) say(t, d);
		else say("Not saved", "The quick save file cannot be written. Is the disk full?");
	} else if (op == IO_READ && ld.step == 1) {
		ld.h = io.h; ld.img = io.img; io.img = 0;
		if (r > 0) { ld.step = 2; snprintf(t, sizeof t, "Loading slot %d, copy %d", ld.slot, ld.copy); what_of(&ld.h, d, sizeof d); if (d[0] == 'b') d[0] = 'B'; say(t, d); }
		else { ld.img = 0; load_end("Not loaded", "This copy is damaged. Choose another with Rotation Index in F1."); }
	}
	else if (op == IO_ROT && r < 0) xrc_log("xrc: quick save: the rotation index could not be written\n");
	__atomic_store_n(&io_busy, 0, __ATOMIC_RELEASE);
}
void xrc_qsave_frame(XCtx *c, unsigned long long frame) {
	static u32 was;
	static int off = -1;
	static unsigned long long again;
	static unsigned long long bt_at; /* (tests: the frame a battle was first idle) */
	u32 st;
	int q;
	if (off < 0) { const char *e = xrc_getenv("XRC_QSAVE"); off = e && *e == '0'; }
	if (off) return;
	if (io_busy) io_take();
	if (have != 1 && !io_busy && (!have || frame >= again)) { /* (the file, made when it is not there; again each 10 s or so where it cannot be yet) */
		const char *d = host_save_write_dir();
		char own[1100];
		again = frame + 600;
		if (!d || !*d) d = host_save_folder();
		if (!d || !*d) d = xrc_host_path("C:\\Users\\Player\\AppData\\Local\\SquareEnix\\FinalFantasyXIII\\save", own, sizeof own) ? own : 0; /* (XRC_STEAM_CLOUD=0: host_steam.c looks at no folder) */
		if (!d || !*d) { have = -1; return; }
		snprintf(path, sizeof path, "%s/xrc_quicksave.bin", d);
		if (!io_start(IO_OPEN)) have = -1;
		return;
	}
	if (have != 1) return;
	if (rot_new && !io_busy) { rot_new = 0; if (!io_start(IO_ROT)) rot_new = 1; }
#ifndef XRC_NO_TOOLS
	{ /* (tests: XRC_QSAVE_TEST) */
		static const char *s = (const char *)-1;
		if (s == (const char *)-1) s = xrc_tool_env("XRC_QSAVE_TEST");
		if (*(s ? s : "") == 'S' || *(s ? s : "") == 'L' ? bt_at && frame >= bt_at + strtoull(s + 1, 0, 10) : s && *s && frame >= strtoull(s + 1, 0, 10)) {
			const char *k = strchr(s, ':');
			int n = k ? atoi(k + 1) : 0;
			if (*s == 'r') while (xrc_qsave_rot(n / 10) != n % 10 % XRC_QSAVE_COPIES) xrc_qsave_rot_step(n / 10, 1); /* ("r4000:42": slot 4's index 2) */
			else asked = (*s == 'l' || *s == 'L' ? 101 : 1) + n;
			xrc_log("xrc: quick save: test: %.8s\n", s);
			s = strchr(s, ','); s = s ? s + 1 : "";
		}
	}
#endif
	q = __atomic_exchange_n(&asked, 0, __ATOMIC_ACQ_REL);
	if (!ok(M32(0x0281c9bcu)) || !ok(ZM) || !ok(M32(ZM + 0x14u)) || !ok(M32(M32(ZM + 0x14u) + 0x50u)) || !ok(G) || !ok(SM)) {
		if (q) say(q > 100 ? "Not loaded" : "Not saved", "Start or load a game first.");
		return;
	}
	st = M32(M32(M32(ZM + 0x14u) + 0x50u) + 4u);
	if (st != was) {
#ifndef XRC_NO_TOOLS
		if (xrc_tool_env("XRC_QSAVE_TEST")) xrc_log("xrc: quick save: frame %llu: state %02x -> %02x\n", frame, was, st);
#endif
		if (st == ST_ENCOUNT) { /* (enemies met: the place; the image once the battle loads, 90 frames on) */
			head_now(c, &bt_h, K_BATTLE);
			if (ntrail) { memcpy(bt_h.p, trail[0].p, sizeof bt_h.p); bt_h.ry = trail[0].ry; }
			free(bt_img); bt_img = 0;
		} else if (st == ST_BATTLE_INIT && was == ST_ENCOUNT && !bt_img) {
			unsigned long long t = xrc_now_us();
			bt_h.n = snap(c, &bt_img);
			if (!bt_h.n) bt_img = 0;
			xrc_log("xrc: quick save: a battle: its start kept, %u bytes, %.2f ms\n", bt_h.n, (double)(xrc_now_us() - t) / 1000.0);
		} else if ((st == ST_FIELD || st == ST_INIT) && bt_img) { free(bt_img); bt_img = 0; }
		if (st == ST_FIELD || st == ST_INIT) ntrail = 0;
		if (st == ST_BATTLE && !bt_at) bt_at = frame;
		else if (st == ST_FIELD) bt_at = 0;
		was = st;
	}
	if (st == ST_FIELD && !ld.step && frame >= trail_at) {
		int who;
		u32 eh = leader(c, &who);
		trail_at = frame + 30;
		if (eh != 0xffffffffu) {
			if (ntrail == 8) memmove(trail, trail + 1, sizeof trail[0] * 7), ntrail--;
			place_get(c, eh, trail[ntrail].p, &trail[ntrail].ry);
			ntrail++;
		}
	}
	if (q > 100) {
		if (ld.step) return;
		if (!xrc_qsave_used(q - 101)) { char t[40]; snprintf(t, sizeof t, "Slot %d, copy %d is empty", q - 101, xrc_qsave_rot(q - 101)); say(t, "Nothing to load."); return; }
		memset(&ld, 0, sizeof ld);
		ld.slot = q - 101; ld.step = 5; ld.t0 = xrc_now_us(); ld.until = ld.t0 + 60000000ull; ld.st = ~0u;
		sv_slot = -1;
	} else if (q && !ld.step) { sv_slot = q - 1; sv_until = xrc_now_us() + 8000000ull; }
	if (ld.step == 5 && !io_busy) { /* (its turn at the file) */
		io.slot = ld.slot; io.copy = ld.copy = xrc_qsave_rot(ld.slot); io.img = 0; ld.step = 1;
		if (!io_start(IO_READ)) load_end("Not loaded", "");
	}
	if (ld.step >= 2 && ld.step <= 4) load_step(c, st, frame);
	if (sv_slot >= 0) save_step(c, st);
}
#else
int xrc_qsave_have(void) { return 0; }
int xrc_qsave_slot(void) { return 0; }
int xrc_qsave_used(int s) { (void)s; return 0; }
void xrc_qsave_text(int s, char *o, size_t n) { (void)s; if (n) *o = 0; }
int xrc_qsave_rot(int s) { (void)s; return 0; }
void xrc_qsave_rot_step(int s, int d) { (void)s; (void)d; }
void xrc_qsave_next_text(int s, char *o, size_t n) { (void)s; if (n) *o = 0; }
void xrc_qsave_ask(int load) { (void)load; }
int xrc_qsave_key(int sc, unsigned mod, int down, int repeat) { (void)sc; (void)mod; (void)down; (void)repeat; return 0; }
void xrc_qsave_frame(XCtx *c, unsigned long long frame) { (void)c; (void)frame; }
#endif
