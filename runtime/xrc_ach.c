/* xrc_ach.c -- the achievements where there is no Steam: kept in a file, shown in an in-game pop-up (xrc_ach.h).
 * The file (xrc_achievements.txt), a line each:
 *   A <Steam name> <unix time>      an achievement earned here
 *   S <stat name> <8 hex digits>    a stat's 32 bits (LR)
 * written whole (a .tmp, then renamed) at each unlock and StoreStats. The calls come from the game's threads (the GIL
 * held), the pop-up's reads from the renderer's: one lock. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#include <pthread.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#endif
#include "xrc_rt.h"
#include "xrc_env.h"
#include "xrc_ach.h"
#include "xrc_rlach.h"
#if defined(__has_include)
#if __has_include("xrc_game.h")
#include "xrc_game.h"
#endif
#endif
#ifndef XRC_GAME_FF13
#define XRC_GAME_FF13 1 /* (WhiteRecomp has no xrc_game.h) */
#endif
#include "xrc_ach_list.h"

/* the game's folder in the runtime's C: drive (its saves' parent) */
#if defined(XRC_GAME_LR) && XRC_GAME_LR
#define ACH_GUEST "C:\\Users\\Player\\AppData\\Local\\" XRC_GAME_LOCAL "\\xrc_achievements.txt"
#elif XRC_GAME_FF13
#define ACH_GUEST "C:\\Users\\Player\\AppData\\Local\\SquareEnix\\FinalFantasyXIII\\xrc_achievements.txt"
#else
#define ACH_GUEST "C:\\Users\\Player\\AppData\\Local\\SquareEnix\\FinalFantasyXIII-2\\xrc_achievements.txt"
#endif
#define NDEF ((int)(sizeof xrc_ach_defs / sizeof xrc_ach_defs[0]))
#define MAX_EXTRA 32 /* (names the list does not have: kept too) */
#define MAX_STATS 128
#define QMAX 16
/* the pop-up's times (ms): sliding in, held, sliding out; a pause before the next */
#define T_IN 350.0
#define T_HOLD 5000.0
#define T_OUT 350.0
#define T_GAP 400.0

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static int loaded;
static char path[1200];
static long long got[NDEF];                 /* (when earned: unix time; 0 not) */
static struct { char name[64]; long long t; } extra[MAX_EXTRA];
static int nextra;
static struct { char name[64]; unsigned raw; } stat_[MAX_STATS];
static int nstat;
static int q[QMAX], qn;                      /* (the pop-ups waiting: an index into xrc_ach_defs, or -1 - an extra's) */
static int cur = -2;                         /* (the one up: as q's; -2 none) */
static unsigned cur_id;
static double cur_t0, next_ok;               /* (cur_t0: when it first showed, 0 not yet; next_ok: no new one before) */

static double now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec * 1e-6;
}
int xrc_ach_on(void) {
	static int on = -1;
	if (on < 0) {
		const char *e = xrc_getenv("XRC_ACH_LOCAL");
		if (e && *e) on = *e != '0';
		else {
#if defined(__ANDROID__) || defined(XRC_IOS)
			on = 1;
#else
			on = 0;
#endif
		}
		if (on) xrc_log("xrc: achievements: kept on this device, an in-game pop-up for each (no Steam here)\n");
	}
	return on;
}
static int def_of(const char *name) {
	int i;
	for (i = 0; i < NDEF; i++) if (!strcmp(xrc_ach_defs[i].name, name)) return i;
	return -1;
}
static void mkdirs_of(const char *file) { /* (the file's folders, made if missing) */
	char d[1200];
	size_t i;
	snprintf(d, sizeof d, "%s", file);
	for (i = 1; d[i]; i++) {
		if (d[i] != '/' && d[i] != '\\') continue;
		if (i == 2 && d[1] == ':') continue;
		{
			char c = d[i];
			d[i] = 0;
#ifdef _WIN32
			_mkdir(d);
#else
			mkdir(d, 0755);
#endif
			d[i] = c;
		}
	}
}
static void load_locked(void) {
	FILE *f;
	char l[256];
	if (loaded) return;
	loaded = 1;
	if (!xrc_host_path(ACH_GUEST, path, sizeof path)) { path[0] = 0; xrc_log("xrc: achievements: no place for the file (%s)\n", ACH_GUEST); return; }
	if (!(f = fopen(path, "rb"))) return;
	while (fgets(l, sizeof l, f)) {
		char nm[64];
		long long t;
		unsigned raw;
		int i;
		if (l[0] == 'A' && sscanf(l, "A %63s %lld", nm, &t) == 2) {
			if ((i = def_of(nm)) >= 0) got[i] = t ? t : 1;
			else if (nextra < MAX_EXTRA) { snprintf(extra[nextra].name, sizeof extra[nextra].name, "%s", nm); extra[nextra++].t = t ? t : 1; }
		} else if (l[0] == 'S' && sscanf(l, "S %63s %x", nm, &raw) == 2 && nstat < MAX_STATS) {
			snprintf(stat_[nstat].name, sizeof stat_[nstat].name, "%s", nm);
			stat_[nstat++].raw = raw;
		}
	}
	fclose(f);
	{
		int n = nextra;
		for (int i = 0; i < NDEF; i++) n += got[i] != 0;
		xrc_log("xrc: achievements: %d of %d earned here (%s)\n", n, NDEF, path);
	}
}
static void save_locked(void) {
	char tmp[1300];
	FILE *f;
	int i;
	if (!path[0]) return;
	snprintf(tmp, sizeof tmp, "%s.tmp", path);
	if (!(f = fopen(tmp, "wb"))) { mkdirs_of(tmp); f = fopen(tmp, "wb"); }
	if (!f) { xrc_log("xrc: achievements: cannot write %s (%s)\n", tmp, strerror(errno)); return; }
	fprintf(f, "# the achievements earned on this device (no Steam here) and the game's stats: the runtime's, xrc_ach.c\n");
	for (i = 0; i < NDEF; i++) if (got[i]) fprintf(f, "A %s %lld\n", xrc_ach_defs[i].name, got[i]);
	for (i = 0; i < nextra; i++) fprintf(f, "A %s %lld\n", extra[i].name, extra[i].t);
	for (i = 0; i < nstat; i++) fprintf(f, "S %s %08x\n", stat_[i].name, stat_[i].raw);
	if (fclose(f) != 0) { remove(tmp); return; }
#ifdef _WIN32
	remove(path); /* (rename does not replace on Windows) */
#endif
	if (rename(tmp, path) != 0) { xrc_log("xrc: achievements: cannot replace %s (%s)\n", path, strerror(errno)); remove(tmp); }
}

void xrc_ach_unlock(const char *name) {
	int i, k;
	long long t = (long long)time(0);
	if (!name || !*name || !xrc_ach_on()) return;
	pthread_mutex_lock(&mu);
	load_locked();
	if ((i = def_of(name)) >= 0) {
		if (got[i]) { pthread_mutex_unlock(&mu); return; }
		got[i] = t;
		k = i;
	} else {
		for (k = 0; k < nextra; k++) if (!strcmp(extra[k].name, name)) { pthread_mutex_unlock(&mu); return; }
		if (nextra >= MAX_EXTRA) { pthread_mutex_unlock(&mu); return; }
		snprintf(extra[nextra].name, sizeof extra[nextra].name, "%s", name);
		extra[nextra].t = t;
		k = -1 - nextra++;
	}
	save_locked();
	if (qn < QMAX) q[qn++] = k;
	pthread_mutex_unlock(&mu);
	xrc_log("xrc: achievements: %s unlocked (%s)\n", name, i >= 0 ? xrc_ach_defs[i].title : "not in this game's list");
}
void xrc_ach_unlock_n(unsigned n) {
	const char *name = xrc_rlach_name(n);
	if (name) xrc_ach_unlock(name);
	else if (xrc_ach_on()) xrc_log("xrc: achievements: number %u is not this game's\n", n);
}
int xrc_ach_has(const char *name) {
	int i, r = 0;
	if (!name || !xrc_ach_on()) return 0;
	pthread_mutex_lock(&mu);
	load_locked();
	if ((i = def_of(name)) >= 0) r = got[i] != 0;
	else for (i = 0; i < nextra; i++) if (!strcmp(extra[i].name, name)) r = 1;
	pthread_mutex_unlock(&mu);
	return r;
}
int xrc_ach_stat_get(const char *name, unsigned *raw) {
	int i, r = 0;
	if (!name || !xrc_ach_on()) return 0;
	pthread_mutex_lock(&mu);
	load_locked();
	for (i = 0; i < nstat; i++) if (!strcmp(stat_[i].name, name)) { *raw = stat_[i].raw; r = 1; break; }
	pthread_mutex_unlock(&mu);
	return r;
}
void xrc_ach_stat_set(const char *name, unsigned raw) {
	int i;
	if (!name || !*name || !xrc_ach_on()) return;
	pthread_mutex_lock(&mu);
	load_locked();
	for (i = 0; i < nstat; i++) if (!strcmp(stat_[i].name, name)) break;
	if (i == nstat && nstat < MAX_STATS) snprintf(stat_[nstat++].name, sizeof stat_[0].name, "%s", name);
	if (i < nstat) stat_[i].raw = raw;
	pthread_mutex_unlock(&mu);
}
void xrc_ach_store(void) {
	if (!xrc_ach_on()) return;
	pthread_mutex_lock(&mu);
	load_locked();
	save_locked();
	pthread_mutex_unlock(&mu);
}

static float ease(float x) { return x <= 0 ? 0 : x >= 1 ? 1 : x * x * (3.0f - 2.0f * x); }
static struct { char title[64], desc[128]; unsigned n; double t0; volatile int up; } note; /* (mu) */
#define NOTE_HOLD 2600.0
void xrc_toast_note(const char *title, const char *desc) {
	pthread_mutex_lock(&mu);
	snprintf(note.title, sizeof note.title, "%s", title ? title : "");
	snprintf(note.desc, sizeof note.desc, "%s", desc ? desc : "");
	if (!note.up || now_ms() - note.t0 > T_IN + NOTE_HOLD) note.t0 = now_ms();
	else note.t0 = now_ms() - T_IN; /* (one is up: its words changed where it is) */
	note.n++;
	note.up = 1;
	pthread_mutex_unlock(&mu);
}
int xrc_ach_toast(XrcAchToast *t) {
	double now;
	int r = 0;
	if (note.up) {
		double e;
		pthread_mutex_lock(&mu);
		e = now_ms() - note.t0;
		if (e >= T_IN + NOTE_HOLD + T_OUT) note.up = 0;
		else {
			t->head[0] = 0;
			memcpy(t->title, note.title, sizeof t->title); memcpy(t->desc, note.desc, sizeof t->desc);
			t->id = 0x80000000u | note.n;
			t->slide = e < T_IN ? ease((float)(e / T_IN)) : e < T_IN + NOTE_HOLD ? 1.0f : ease((float)(1.0 - (e - T_IN - NOTE_HOLD) / T_OUT));
			r = 1;
		}
		pthread_mutex_unlock(&mu);
		if (r) return 1; /* (an achievement's waits: its own time starts when it is first drawn) */
	}
	if (!xrc_ach_on()) return 0;
	now = now_ms();
#ifndef XRC_NO_TOOLS
	{ /* (tests, tools builds: XRC_ACH_TEST=NAME,NAME... unlocked here 8 s after the first frame -- nothing goes to Steam) */
		static double t_first;
		static int done;
		const char *e;
		if (!t_first) t_first = now;
		if (!done && now - t_first > 8000.0 && (done = 1) && (e = xrc_tool_env("XRC_ACH_TEST")) && *e) {
			char nm[64];
			while (*e) {
				size_t k = strcspn(e, ",");
				snprintf(nm, sizeof nm, "%.*s", (int)(k < sizeof nm - 1 ? k : sizeof nm - 1), e);
				xrc_log("xrc: achievements: test: %s\n", nm);
				xrc_ach_unlock(nm);
				e += k + (e[k] == ',');
			}
		}
	}
#endif
	pthread_mutex_lock(&mu);
	if (cur == -2 && qn && now >= next_ok) { /* (the next one: its time starts when it is first drawn) */
		cur = q[0];
		memmove(q, q + 1, (size_t)(qn - 1) * sizeof q[0]);
		qn--;
		cur_id++;
		cur_t0 = now;
	}
	if (cur != -2) {
		double e = now - cur_t0;
		if (e >= T_IN + T_HOLD + T_OUT) { cur = -2; next_ok = now + T_GAP; }
		else {
			snprintf(t->head, sizeof t->head, "ACHIEVEMENT UNLOCKED");
			if (cur >= 0) {
				snprintf(t->title, sizeof t->title, "%s", xrc_ach_defs[cur].title);
				snprintf(t->desc, sizeof t->desc, "%s", xrc_ach_defs[cur].desc);
			} else {
				snprintf(t->title, sizeof t->title, "%s", extra[-1 - cur].name);
				t->desc[0] = 0;
			}
			t->id = cur_id;
			t->slide = e < T_IN ? ease((float)(e / T_IN)) : e < T_IN + T_HOLD ? 1.0f : ease((float)(1.0 - (e - T_IN - T_HOLD) / T_OUT));
			r = 1;
		}
	}
	pthread_mutex_unlock(&mu);
	return r;
}
