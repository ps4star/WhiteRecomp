/* hle_kernel32_io.c - KERNEL32 kernel objects and the file system for the portable runtime.
 *
 * Handles: one table of objects (handle = 0x1000 + 4 * index): files, file mappings, find searches, mutexes, events,
 * semaphores, threads. The std handles (0x10 / 0x14 / 0x18, GetStdHandle) are the host's stdin / stdout / stderr.
 *
 * Synchronization: guest threads are host threads under the runtime's GIL (xrc_thread.c); a wait polls its object
 * in xrc_block_wait, and whatever signals an object calls xrc_state_changed. A thread handle is signalled when the
 * thread has exited.
 *
 * Paths: the guest sees Windows paths. Drive C: is the host directory $XRC_CDRIVE (default ./cdrive), so the game
 * install is $XRC_CDRIVE/FINAL FANTASY XIII/... (the exe's own path, see GetModuleFileNameA). '\' and '/' both
 * separate, and each component is matched case-insensitively against the host directory (the game's file names are
 * not case-consistent; Linux file systems are case-sensitive). Relative paths resolve against the guest's current
 * directory (initially the exe's directory). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <sys/stat.h>
#include <utime.h>
#include "xrc_rt.h"
#include "xrc_rlach.h"
#include "host_steam.h"
#include "xrc_ach.h" /* (xrc_toast_note) */
#include "host_movie_convert.h" /* (host_movie_mp4s: a movie file's stand-in) */
/* stat with a 64-bit size: the UCRT's plain stat() fails (EOVERFLOW) on files over 2 GB -- the movies' .wmp files are up to
 * 2.9 GB, and a failed stat made them "not found" (2026-11-23: Bink2 cutscenes skipped in launcher builds, then a crash) */
#ifdef _WIN32
typedef struct _stat64 XStat;
#define xstat _stat64
#else
typedef struct stat XStat;
#define xstat stat
#endif
#ifdef _WIN32
#include <direct.h>
#include <io.h>
#define mkdir_(p) _mkdir(p)
__declspec(dllimport) int __stdcall MoveFileExA(const char *from, const char *to, unsigned long flags); /* (the exe's manifest: UTF-8 code page) */
#else
#include <unistd.h>
#include <fcntl.h>
#include <limits.h>
#define mkdir_(p) mkdir((p), 0777)
#endif
void xrc_gil_acquire_front(void); /* (xrc_thread.c: the GIL at the head of its queue -- also in xrc_rt.h) */
#if !defined(_WIN32) || defined(__MINGW32__)
#include <dirent.h>
#define HAVE_DIRENT 1 /* (mingw has it too) */
#else
#define HAVE_DIRENT 0
#endif

#define A(i) xrc_arg(c, (i))
#define RET(v, n) do { c->eax = (u32)(v); xrc_stdcall_ret(c, (n)); return; } while (0)
#define S(a) ((char *)(xrc_mem + (u32)(a)))

#define ERROR_FILE_NOT_FOUND 2
#define ERROR_PATH_NOT_FOUND 3
#define ERROR_ACCESS_DENIED 5
#define ERROR_INVALID_HANDLE 6
#define ERROR_NO_MORE_FILES 18
#define ERROR_FILE_EXISTS 80
#define ERROR_ALREADY_EXISTS 183
#define INVALID_HANDLE 0xffffffffu
#define WAIT_OBJECT_0 0u
#define WAIT_TIMEOUT 0x102u
#define INFINITE 0xffffffffu

static void set_err(u32 e) { M32(xrc_teb + 0x34) = e; }

/* ============================================================================================ objects */
enum { O_FREE, O_FILE, O_MAPPING, O_FIND, O_MUTEX, O_EVENT, O_SEMAPHORE, O_THREAD };
/* a thread blocked on an object: queued on it; granted = the object was handed to it */
typedef struct WaitOn { struct Obj *o; u32 tid; int granted; struct WaitOn *next; } WaitOn;
typedef struct Obj {
	int kind;
	char name[260];     /* named sync objects (CreateMutexA "..."): opened again by name (MAX_PATH: a longer one is not found -- a new object) */
	FILE *f;            /* O_FILE */
	char path[1024];    /* O_FILE / O_MAPPING: host path; O_FIND: the directory */
	char pat[260];      /* O_FIND: the file-name pattern */
	void *dir;          /* O_FIND: DIR * */
	u32 size;           /* O_MAPPING: bytes (0: the file's size) */
	u32 file;           /* O_MAPPING: the file handle (or INVALID_HANDLE: page-file backed) */
	int count, max;     /* O_MUTEX: recursion count (0: free); O_EVENT: signalled; O_SEMAPHORE: count / max */
	int manual;         /* O_EVENT: manual reset */
	struct WaitOn *wq, *wq_tail; /* the threads blocked on it, first come first served (see grant) */
	u32 owner;          /* O_MUTEX: the owning thread id */
	u32 sig_tid, sig_ret; /* XRC_TRACE_WAITS: who signalled it last (thread, guest return address) */
	int thread;         /* O_THREAD: the runtime's thread index when made */
	u32 tid;            /* O_THREAD: its id -- the slot may hold another thread once it exited (xrc_thread.c new_slot) */
	int refs;
	int written;        /* O_FILE: WriteFile used (a save: CloseHandle tells host_steam.c, the Steam Cloud) */
	int io_busy;        /* O_FILE: ReadFiles running without the GIL (hle_ReadFile): the FILE stays open till the last ends */
	int last_op;        /* O_FILE: 1 a read, 2 a write last (C: a read after a write, or a write after a read, needs a seek
	                     * between -- else the stream fails it; 0 a seek since) */
	int close_pending;  /* O_FILE: closed by the guest (or being closed) -- obj() refuses the handle; the slot stays taken */
	int whole;          /* O_FILE: written whole -- to <path>.xrctmp, put in its place at the close (hle_CreateFileA, close_whole) */
	int stand_in;       /* O_FILE: a missing movie's empty stand-in (movie_stand_in): its position kept here, in vpos --
	                     * the null device's own is always 0, and hle_bink.c needs where the game seeked (the stream) */
	long long vpos;
	FILE *ext;          /* O_FILE: a mod's entries read as if appended to this archive (XRC_MOD_DIR: mod_attach, mod_read) */
	long long ext_base, ext_len; /* (the archive's size: where the appended part begins; the part's size) */
	char (*vl)[1024];   /* O_FIND, the saves' fallback: the listing (host paths: save_list) */
	int vn, vi;
} Obj;
static void note_signal(void); /* XRC_TRACE_WAITS */
#define MAXOBJ 4096
static Obj objs[MAXOBJ];
#define H_OF(i) (0x1000u + 4u * (u32)(i))
static Obj *obj(u32 h, int kind) {
	u32 i = (h - 0x1000u) / 4u;
	if (h < 0x1000u || (h & 3) || i >= MAXOBJ || objs[i].kind == O_FREE || objs[i].close_pending) return 0;
	if (kind && objs[i].kind != kind) return 0;
	return &objs[i];
}
static u32 new_obj(int kind, Obj **out) {
	int i;
	for (i = 0; i < MAXOBJ; i++)
		if (objs[i].kind == O_FREE) {
			memset(&objs[i], 0, sizeof objs[i]);
			objs[i].kind = kind;
			objs[i].refs = 1;
			*out = &objs[i];
			return H_OF(i);
		}
	xrc_fatal(0, "out of kernel object handles");
	return 0;
}
/* a named sync object of `kind`: the existing one (another reference, ERROR_ALREADY_EXISTS) or 0 */
static u32 find_named(int kind, u32 name) {
	int i;
	if (!name || !*S(name) || strlen(S(name)) >= sizeof objs[0].name) return 0;
	for (i = 0; i < MAXOBJ; i++)
		if (objs[i].kind == kind && strcmp(objs[i].name, S(name)) == 0) {
			objs[i].refs++;
			set_err(ERROR_ALREADY_EXISTS);
			return H_OF(i);
		}
	return 0;
}

/* ============================================================================================ paths */
static const char *cdrive(void) {
	const char *e = xrc_getenv("XRC_CDRIVE");
	return e && *e ? e : "cdrive";
}
/* the guest's current directory (Windows form, no trailing '\') */
static char cwd[1024] = "C:\\FINAL FANTASY XIII\\white_data\\prog\\win\\bin";

/* an absolute guest path with '\' separators, "." / ".." folded: out = "C:\a\b" */
static void full_guest_path(const char *p, char *out, size_t n) {
	char tmp[2048];
	char *parts[256];
	int np = 0, k;
	char *s, *save;
	if (((p[0] | 32) >= 'a' && (p[0] | 32) <= 'z') && p[1] == ':') {
		snprintf(tmp, sizeof tmp, "%s", p);
	} else if (p[0] == '\\' || p[0] == '/') {
		snprintf(tmp, sizeof tmp, "C:%s", p);
	} else {
		snprintf(tmp, sizeof tmp, "%s\\%s", cwd, p);
	}
	for (s = tmp; *s; s++) if (*s == '/') *s = '\\';
	s = strtok_r(tmp + 2, "\\", &save);
	while (s) {
		if (strcmp(s, "..") == 0) { if (np) np--; }
		else if (strcmp(s, ".") != 0 && *s) { if (np < 256) parts[np++] = s; }
		s = strtok_r(0, "\\", &save);
	}
	snprintf(out, n, "%c:", tmp[0] & ~32);
	for (k = 0; k < np; k++) { strncat(out, "\\", n - strlen(out) - 1); strncat(out, parts[k], n - strlen(out) - 1); }
	if (np == 0) strncat(out, "\\", n - strlen(out) - 1);
}

/* XRC_MOD_DIR (Features & Mods > Hard Mode: the game-data mods the launcher applies -- launcher/mods.odin): an
 * archive's filelist, whole, the entries the mods change in it pointing past the archive's end, and <archive>.xrcext,
 * those entries -- read as if appended to the archive (mod_attach, mod_read). The install, and HD Textures' copies, are
 * never changed. <dir>/xrc_mods.txt: a line "<filelist> <archive> <size>" for each (white_data-relative, '/'; filelist
 * "-": none to swap in -- a zone's, an entry of the region's archive, changed there by its own pair; size: the
 * archive's -- as the game opens it, HD Textures' copy or the install's -- when the launcher made the pair). A pair whose
 * archive is another size now is not used (logged): the game reads its own filelist. The .xrcext: "XRCEXT01", the
 * archive's size (u64), then the bytes from that offset on. */
typedef struct { char list[160], arc[160], game[1200]; long long base; int state; const char *dir; } ModPair; /* (state 0 unchecked, 1 used, -1 not; dir: its files' folder -- XRC_MOD_DIR, or the encounter edits' cache) */
#define MOD_MAX 128 /* (a translation pack: every zone's archive -- launcher/translation.odin) */
static ModPair mod_pairs[MOD_MAX];
static int mod_n = -1;
static const char *mod_dir;
static int mod_ieq_n(const char *a, const char *b, size_t n) { size_t i; for (i = 0; i < n; i++) { int x = a[i] == '\\' ? '/' : (unsigned char)a[i], y = b[i] == '\\' ? '/' : (unsigned char)b[i]; if (x >= 'A' && x <= 'Z') x += 32; if (y >= 'A' && y <= 'Z') y += 32; if (x != y) return 0; if (!x) return 1; } return 1; }
static int mod_ieq(const char *a, const char *b) { size_t la = strlen(a), lb = strlen(b); return la == lb && mod_ieq_n(a, b, la); }
static void mod_init(void) {
	char p[1200], l[512];
	FILE *f;
	if (mod_n >= 0) return;
	mod_n = 0;
	mod_dir = xrc_getenv("XRC_MOD_DIR");
	if (!mod_dir || !*mod_dir) mod_dir = 0;
	else {
		snprintf(p, sizeof p, "%s/xrc_mods.txt", mod_dir);
		if (!(f = fopen(p, "rb"))) xrc_log("xrc: mods: %s is not there: no game-data mods\n", p);
		else {
			while (mod_n < MOD_MAX && fgets(l, sizeof l, f)) {
				ModPair *m = &mod_pairs[mod_n];
				if (sscanf(l, "%159s %159s %lld", m->list, m->arc, &m->base) == 3) { m->dir = mod_dir; mod_n++; }
			}
			fclose(f);
			xrc_log("xrc: mods: %d archives changed (%s)\n", mod_n, mod_dir);
		}
	}
}
/* the host path the game opens for white_data/<rel>: HD Textures' copy (XRC_HD_DIR) when it has one, else the install's */
static int mod_game_path(const char *rel, char *out, size_t n) {
	const char *gd = xrc_getenv("XRC_GAME_DIR"), *hd = xrc_getenv("XRC_HD_DIR");
	FILE *f;
	if (!gd || !*gd) return 0;
	if (hd && *hd && snprintf(out, n, "%s/%s", hd, rel) < (int)n && (f = fopen(out, "rb")) != 0) { fclose(f); return 1; }
	return snprintf(out, n, "%s/white_data/%s", gd, rel) < (int)n;
}
static int mod_ok(ModPair *m) {
	if (!m->state) {
		XStat st;
		long long sz = mod_game_path(m->arc, m->game, sizeof m->game) && xstat(m->game, &st) == 0 ? (long long)st.st_size : -1;
		m->state = sz == m->base ? 1 : -1;
		if (m->state < 0) xrc_log("xrc: mods: %s is %lld bytes, the mods were made for %lld: not used (open the launcher again)\n", m->game, sz, m->base);
		else xrc_log("xrc: mods: %s with its mods (%s)\n", m->arc, m->list);
	}
	return m->state > 0;
}
/* host_path's: white_data/<a changed filelist> read from XRC_MOD_DIR */
static void mod_overlay(char *out, size_t n) {
	const char *gd = xrc_getenv("XRC_GAME_DIR");
	size_t gl;
	int k;
	mod_init();
	if (!mod_n || !gd || !*gd) return;
	gl = strlen(gd);
	if (strlen(out) <= gl + 12 || !mod_ieq_n(out, gd, gl) || !mod_ieq_n(out + gl, "/white_data/", 12)) return;
	for (k = 0; k < mod_n; k++)
		if (mod_ieq(out + gl + 12, mod_pairs[k].list) && mod_ok(&mod_pairs[k])) { snprintf(out, n, "%s/%s", mod_pairs[k].dir, mod_pairs[k].list); return; }
}
/* XRC_HD_DIR (Features & Mods > HD Textures: the FF XIII HD Project's archives, made by the launcher from the mod's ZIP):
 * a folder laid out as white_data/ (sys/, zone/) holding the archives the mod changes. A file of the install's
 * white_data/ that is there too is read from there instead; the install itself is never changed. */
static void hd_overlay(char *out, size_t n) {
	static const char *hd, *gd;
	static int init;
	char alt[2048];
	size_t gl;
	FILE *f;
	if (!init) { init = 1; hd = xrc_getenv("XRC_HD_DIR"); gd = xrc_getenv("XRC_GAME_DIR"); if (hd && !*hd) hd = 0; }
	if (!hd || !gd || !*gd) return;
	gl = strlen(gd);
#ifdef _WIN32 /* (case-insensitive, as NTFS: host_path keeps the guest's spelling here, not the disk's -- since 2026-11-25) */
	if (_strnicmp(out, gd, gl) != 0 || (_strnicmp(out + gl, "/white_data/", 12) != 0 && _strnicmp(out + gl, "\\white_data/", 12) != 0)) return;
#else
	if (strncmp(out, gd, gl) != 0 || (strncmp(out + gl, "/white_data/", 12) != 0 && strncmp(out + gl, "\\white_data/", 12) != 0)) return;
#endif
	if (snprintf(alt, sizeof alt, "%s/%s", hd, out + gl + 12) >= (int)sizeof alt) return;
	if (!(f = fopen(alt, "rb"))) return;
	fclose(f);
	xrc_log("xrc: hd: %s\n", alt);
	snprintf(out, n, "%s", alt);
}

#ifndef _WIN32
/* p (its part from base on: the guest's) is there as spelled, on a file system that tells case apart (p with every letter
 * after base in the other case is not there) -- the case-insensitive match would find this same spelling, without a
 * folder read. 0: missing, or case-insensitive (macOS, Android's shared storage, a FAT card: the folders are read for the
 * names' real case, as before). After 8 case-insensitive answers in a row it is not tried again (no stats for nothing) */
static int exact_case_ok(const char *p, size_t base) {
	static int ci_run;
	char flip[1024];
	size_t k, l = strlen(p);
	int letters = 0;
	XStat st;
	if (ci_run >= 8 || l >= sizeof flip || xstat(p, &st) != 0) return 0;
	memcpy(flip, p, l + 1);
	for (k = base; k < l; k++)
		if ((flip[k] | 32) >= 'a' && (flip[k] | 32) <= 'z') { flip[k] ^= 32; letters = 1; }
	if (letters && xstat(flip, &st) == 0) { ci_run++; return 0; }
	ci_run = 0;
	return 1;
}
#endif
/* the host path of a guest path; components matched case-insensitively against what exists (a missing tail keeps
 * the guest's spelling, so files can be created). Returns 0 for a drive other than C:. A path there as spelled on a
 * case-sensitive file system needs no folder read (exact_case_ok); Windows reads none (NTFS is case-insensitive) --
 * 2026-11-25: an opendir + readdir of every component, on every file call */
static int host_path(const char *guest, char *out, size_t n) {
	char g[1024], *s, *save, *parts[256];
	int np = 0, k;
	size_t base;
	full_guest_path(guest, g, sizeof g);
	if (g[0] != 'C') return 0;
	snprintf(out, n, "%s", cdrive());
	s = strtok_r(g + 2, "\\", &save);
	/* XRC_GAME_DIR: where C:\FINAL FANTASY XIII is (the install, wherever it is: the launcher's way, no link needed) */
	{
		const char *gd = xrc_getenv("XRC_GAME_DIR");
		if (gd && *gd && s && xrc_ieq(s, "FINAL FANTASY XIII")) {
			snprintf(out, n, "%s", gd);
			s = strtok_r(0, "\\", &save);
		}
	}
	for (; s && np < 256; s = strtok_r(0, "\\", &save)) parts[np++] = s;
	/* XRC_SAVE_PER_ACCOUNT (host_steam.c host_save_account_sub): the game's save folder, C:\Users\<user>\AppData\Local\
	 * SquareEnix\FinalFantasyXIII\save, is the Steam account's own folder inside it */
	if (np >= 7 && np < 255 && xrc_ieq(parts[0], "Users") && xrc_ieq(parts[2], "AppData") && xrc_ieq(parts[3], "Local") &&
	    xrc_ieq(parts[4], "SquareEnix") && xrc_ieq(parts[5], "FinalFantasyXIII") && xrc_ieq(parts[6], "save")) {
		static int seeded;
		const char *sub = host_save_account_sub();
		if (sub) {
			if (!seeded) { /* (the first time: the shared folder's host path, then its copy into the account's -- once) */
				char b[2048];
				size_t l = strlen(out);
				seeded = 1;
				snprintf(b, sizeof b, "%s", out);
				for (k = 0; k < 7; k++) { l = strlen(b); snprintf(b + l, sizeof b - l, "/%s", parts[k]); }
				host_save_account_seed(b);
			}
			memmove(parts + 8, parts + 7, (size_t)(np - 7) * sizeof parts[0]);
			parts[7] = (char *)sub;
			np++;
		}
	}
	base = strlen(out);
	for (k = 0; k < np; k++) { size_t l = strlen(out); snprintf(out + l, n - l, "/%s", parts[k]); }
#ifndef _WIN32
	if (np && !exact_case_ok(out, base)) {
		out[base] = 0;
		for (k = 0; k < np; k++) {
			size_t l = strlen(out);
			int found = 0;
#if HAVE_DIRENT
			DIR *d = opendir(out);
			if (d) {
				struct dirent *e;
				while ((e = readdir(d)) != 0)
					if (xrc_ieq(e->d_name, parts[k])) { snprintf(out + l, n - l, "/%s", e->d_name); found = 1; break; }
				closedir(d);
			}
#endif
			if (!found) snprintf(out + l, n - l, "/%s", parts[k]);
		}
	}
#else
	(void)base;
#endif
	mod_overlay(out, n); /* (XRC_MOD_DIR: a filelist the mods changed) */
	hd_overlay(out, n);
	return 1;
}

int xrc_host_path(const char *guest, char *out, size_t n) { return host_path(guest, out, n); }

static int exists(const char *hp); /* (below) */
/* a host file, its last component matched case-insensitively in its folder (host_path's way, for names the runtime
 * derives from another file's -- a movie's MP4s and .heads: a copy to a case-sensitive file system, a phone's microSD
 * or a Linux disk, may have changed their case). 1 = found (its real path in out), else 0 (path as is in out). */
int xrc_host_ci(const char *path_in, char *out, size_t n) {
	char path[1024];
	const char *sl;
	snprintf(path, sizeof path, "%s", path_in); /* (out may be path_in) */
	sl = strrchr(path, '/');
	snprintf(out, n, "%s", path);
	if (exists(path)) return 1;
#if HAVE_DIRENT
	if (sl) {
		char dir[1024];
		size_t dl = (size_t)(sl - path);
		DIR *d;
		int found = 0;
		if (dl >= sizeof dir) return 0;
		memcpy(dir, path, dl);
		dir[dl] = 0;
		if ((d = opendir(dl ? dir : "/")) != 0) {
			struct dirent *e;
			while ((e = readdir(d)) != 0)
				if (xrc_ieq(e->d_name, sl + 1)) { snprintf(out, n, "%s/%s", dir, e->d_name); found = 1; break; }
			closedir(d);
		}
		return found;
	}
#endif
	return 0;
}
/* a host file's size (64-bit: the movies are up to 2.9 GB), -1 if it is not there */
long long xrc_host_size(const char *hp) { XStat st; return xstat(hp, &st) == 0 ? (long long)st.st_size : -1; }
/* the files in folder dir whose names start with prefix and end with suffix (case-insensitive): fn(ud, their name) for
 * each; returns how many */
int xrc_host_dir_each(const char *dir, const char *prefix, const char *suffix, void (*fn)(void *, const char *), void *ud) {
	int k = 0;
#if HAVE_DIRENT
	size_t pl = strlen(prefix), sl = strlen(suffix);
	DIR *d = opendir(dir);
	struct dirent *e;
	if (!d) return 0;
	while ((e = readdir(d)) != 0) {
		size_t l = strlen(e->d_name);
		char p[256];
		if (l < pl + sl || pl >= sizeof p) continue;
		memcpy(p, e->d_name, pl); p[pl] = 0;
		if (!xrc_ieq(p, prefix) || !xrc_ieq(e->d_name + l - sl, suffix)) continue;
		fn(ud, e->d_name);
		k++;
	}
	closedir(d);
#else
	(void)dir; (void)prefix; (void)suffix; (void)fn; (void)ud;
#endif
	return k;
}

static unsigned long long ft_of(time_t t) { return (unsigned long long)t * 10000000ull + 116444736000000000ull; }
static void put_ft(u32 p, unsigned long long ft) { if (p) { M32(p) = (u32)ft; M32(p + 4) = (u32)(ft >> 32); } }

/* ============================================================================================ sync objects */
static void hle_CreateMutexA(XCtx *c) {
	Obj *o;
	u32 h = find_named(O_MUTEX, A(2));
	if (h) RET(h, 3);
	h = new_obj(O_MUTEX, &o);
	if (A(2)) snprintf(o->name, sizeof o->name, "%s", S(A(2)));
	o->count = A(1) ? 1 : 0;
	o->owner = A(1) ? xrc_thread_id() : 0;
	set_err(0);
	RET(h, 3);
}
/* Windows hands a signalled object to the threads already waiting for it, longest waiter first, before anyone else
 * can take it: a released mutex is owned by the first waiter at once (the releaser's next wait blocks), a semaphore's
 * count goes to waiters, an auto-reset event releases exactly one, a manual-reset event all of them (even if it is
 * reset before they run). Without it a thread that releases and re-waits in a loop (FF13's main thread on its frame
 * mutex) keeps the object for seconds. */
static void grant(Obj *o) {
	for (;;) {
		WaitOn *w = o->wq;
		if (!w) break;
		if (o->kind == O_MUTEX) {
			if (o->count) break;
			o->owner = w->tid; o->count = 1;
		} else if (o->kind == O_SEMAPHORE) {
			if (o->count <= 0) break;
			o->count--;
		} else if (o->kind == O_EVENT) {
			if (!o->count) break;
			if (!o->manual) o->count = 0;
		} else break;
		w->granted = 1;
		o->wq = w->next;
		if (!o->wq) o->wq_tail = 0;
	}
	xrc_wake((uintptr_t)o);
}
static void hle_ReleaseMutex(XCtx *c) {
	Obj *o = obj(A(0), O_MUTEX);
	if (!o || o->count == 0 || o->owner != xrc_thread_id()) { set_err(288 /* ERROR_NOT_OWNER */); RET(0, 1); }
	if (--o->count == 0) { o->owner = 0; o->sig_tid = xrc_thread_id(); o->sig_ret = xrc_stack_at(c, 1); note_signal(); grant(o); }
	RET(1, 1);
}
static void hle_CreateEventA(XCtx *c) {
	Obj *o;
	u32 h = find_named(O_EVENT, A(3));
	if (h) RET(h, 4);
	h = new_obj(O_EVENT, &o);
	if (A(3)) snprintf(o->name, sizeof o->name, "%s", S(A(3)));
	o->manual = A(1) != 0;
	o->count = A(2) != 0;
	set_err(0);
	RET(h, 4);
}
static void hle_SetEvent(XCtx *c) { Obj *o = obj(A(0), O_EVENT); if (o) { xrc_ev('S', A(0)); o->count = 1; o->sig_tid = xrc_thread_id(); o->sig_ret = xrc_stack_at(c, 1); note_signal(); grant(o); } RET(o != 0, 1); }
static void hle_ResetEvent(XCtx *c) { Obj *o = obj(A(0), O_EVENT); if (o) o->count = 0; RET(o != 0, 1); }
static void hle_CreateSemaphoreA(XCtx *c) {
	Obj *o;
	u32 h = find_named(O_SEMAPHORE, A(3));
	if (h) RET(h, 4);
	h = new_obj(O_SEMAPHORE, &o);
	if (A(3)) snprintf(o->name, sizeof o->name, "%s", S(A(3)));
	o->count = (int)A(1);
	o->max = (int)A(2);
	set_err(0);
	RET(h, 4);
}
static void hle_ReleaseSemaphore(XCtx *c) {
	Obj *o = obj(A(0), O_SEMAPHORE);
	if (!o || o->count + (int)A(1) > o->max) { set_err(298 /* ERROR_TOO_MANY_POSTS */); RET(0, 3); }
	if (A(2)) M32(A(2)) = (u32)o->count;
	o->count += (int)A(1);
	xrc_ev('S', A(0));
	o->sig_tid = xrc_thread_id(); o->sig_ret = xrc_stack_at(c, 1); note_signal();
	grant(o);
	RET(1, 3);
}
/* takes the object if it is signalled (the wait's side effect: an auto-reset event resets, a semaphore counts down,
 * a mutex is owned) */
static int try_take(Obj *o) {
	switch (o->kind) {
	case O_MUTEX:
		if (o->count && o->owner != xrc_thread_id()) return 0;
		o->owner = xrc_thread_id();
		o->count++;
		return 1;
	case O_EVENT:
		if (!o->count) return 0;
		if (!o->manual) o->count = 0;
		return 1;
	case O_SEMAPHORE:
		if (o->count <= 0) return 0;
		o->count--;
		return 1;
	case O_THREAD: { int i = xrc_thread_by_id(o->tid); return i < 0 || xrc_thread_done(i, 0); } /* (gone: exited) */
	default: return 1; /* files ...: signalled */
	}
}
static int ready_take(void *p) {
	WaitOn *w = (WaitOn *)p;
	return w->granted || (w->o->kind == O_THREAD && try_take(w->o));
}
static void unqueue(WaitOn *w) {
	WaitOn **pp, *prev = 0;
	for (pp = &w->o->wq; *pp; prev = *pp, pp = &(*pp)->next)
		if (*pp == w) {
			*pp = w->next;
			if (w->o->wq_tail == w) w->o->wq_tail = prev;
			return;
		}
}
static int never(void *p) { (void)p; return 0; }
/* XRC_TRACE_WAITS: the blocking waits (thread, handle, timeout, guest caller) with their time and who ended them
 * (the signaller's thread and return address, or a timeout); xrc_wait_report lists the longest per frame */
typedef struct WaitAcct { u32 tid, h, ms, ret, ret2, kind, sig_tid, sig_ret; unsigned long long n, us, nto, us0, n0, gap, gap0; } WaitAcct;
#define NWACCT 512
static WaitAcct wacct[NWACCT];
static int nwacct, trace_waits = -1;
static unsigned long long w_now(void);
static unsigned long long last_sig_us[64]; /* XRC_TRACE_WAITS: each thread's last signal (us) */
static void note_signal(void) {
	int ti;
	if (trace_waits < 0) trace_waits = xrc_tool_env("XRC_TRACE_WAITS") != 0;
	if (!trace_waits) return;
	ti = xrc_thread_index();
	if (ti >= 0 && ti < 64) last_sig_us[ti] = w_now();
}
static unsigned long long w_now(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (unsigned long long)ts.tv_sec * 1000000ull + (unsigned long long)ts.tv_nsec / 1000ull;
}
static void wait_acct(XCtx *c, u32 h, u32 ms, Obj *o, int r, unsigned long long us, unsigned long long t0) {
	u32 tid = xrc_thread_id(), ret = xrc_stack_at(c, 1), ret2 = xrc_stack_at(c, 2), st = r ? o->sig_tid : 0, sr = r ? o->sig_ret : 0;
	int k;
	for (k = 0; k < nwacct; k++) {
		WaitAcct *w = &wacct[k];
		if (w->tid == tid && w->h == h && w->ret == ret && w->ms == ms && w->sig_tid == st && w->sig_ret == sr) break;
	}
	if (k == nwacct) {
		if (nwacct == NWACCT) return;
		nwacct++;
		wacct[k].tid = tid; wacct[k].h = h; wacct[k].ret = ret; wacct[k].ret2 = ret2; wacct[k].ms = ms; wacct[k].kind = (u32)o->kind;
		wacct[k].sig_tid = st; wacct[k].sig_ret = sr;
	}
	wacct[k].n++; wacct[k].us += us;
	{ int ti = xrc_thread_index(); if (ti >= 0 && ti < 64 && last_sig_us[ti] && t0 > last_sig_us[ti]) wacct[k].gap += t0 - last_sig_us[ti]; }
	if (!r) wacct[k].nto++;
}
void xrc_wait_report(FILE *f, unsigned long long nframes) {
	int k, j, top[64], n = 0;
	if (!nframes) nframes = 1;
	for (k = 0; k < nwacct; k++) {
		unsigned long long d = wacct[k].us - wacct[k].us0;
		for (j = 0; j < n && d <= wacct[top[j]].us - wacct[top[j]].us0; j++) {}
		if (j < 64 && d) {
			if (n < 64) n++;
			memmove(top + j + 1, top + j, (size_t)(n - 1 - j) * sizeof *top);
			top[j] = k;
		}
	}
	if (f) {
		fprintf(f, "xrc:   blocking waits, ms/frame (thread handle kind timeout caller -> ended by; gap: average us from the waiter's own last signal to the wait):\n");
		for (j = 0; j < n; j++) {
			WaitAcct *w = &wacct[top[j]];
			fprintf(f, "xrc:     %7.2f ms %6.1f/frame  thread %x  h %x kind %u  %d ms  in %08x < %08x -> %s %x in %08x  gap %.0f us\n",
			        (double)(w->us - w->us0) / 1000.0 / (double)nframes, (double)(w->n - w->n0) / (double)nframes, w->tid, w->h,
			        w->kind, (int)w->ms, w->ret, w->ret2, w->sig_tid ? "signalled by thread" : (w->nto ? "timeout" : "free"), w->sig_tid, w->sig_ret,
			        w->n > w->n0 ? (double)(w->gap - w->gap0) / (double)(w->n - w->n0) : 0.0);
		}
	}
	for (k = 0; k < nwacct; k++) { wacct[k].us0 = wacct[k].us; wacct[k].n0 = wacct[k].n; wacct[k].gap0 = wacct[k].gap; }
}
static void hle_WaitForSingleObject(XCtx *c) {
	u32 h = A(0), ms = A(1);
	Obj *o = obj(h, 0);
	if (h == 0xfffffffeu || h == 0xffffffffu) { /* the current thread / process: never signalled while running */
		if (ms == INFINITE) xrc_fatal(c, "WaitForSingleObject on the current thread / process, INFINITE");
		XRC_WAIT_NOTE("WaitForSingleObject (itself: a sleep)", h);
		xrc_block_wait(never, 0, ms);
		RET(WAIT_TIMEOUT, 2);
	}
	if (!o) { set_err(ERROR_INVALID_HANDLE); RET(0xffffffffu, 2); }
	{
		uintptr_t key = (uintptr_t)o;
		int r;
		/* free and nobody before us, or a mutex this thread owns already (recursion) */
		if ((!o->wq || (o->kind == O_MUTEX && o->count && o->owner == xrc_thread_id())) && try_take(o)) r = 1;
		else if (ms == 0) r = 0;
		else {
			WaitOn w;
			w.o = o; w.tid = xrc_thread_id(); w.granted = 0; w.next = 0;
			if (o->kind != O_THREAD) {
				if (o->wq_tail) o->wq_tail->next = &w; else o->wq = &w;
				o->wq_tail = &w;
			}
			unsigned long long t0 = 0;
			if (trace_waits < 0) trace_waits = xrc_tool_env("XRC_TRACE_WAITS") != 0;
			if (trace_waits) t0 = w_now();
			XRC_WAIT_NOTE(o->kind == O_EVENT ? "WaitForSingleObject (event)" : o->kind == O_SEMAPHORE ? "WaitForSingleObject (semaphore)" : o->kind == O_MUTEX ? "WaitForSingleObject (mutex)" : o->kind == O_THREAD ? "WaitForSingleObject (thread)" : "WaitForSingleObject", h);
			r = xrc_block_wait_keys(&key, 1, ready_take, &w, ms);
			if (!w.granted && o->kind != O_THREAD) unqueue(&w);
			if (trace_waits) wait_acct(c, h, ms, o, r, w_now() - t0, t0);
		}
		RET(r ? WAIT_OBJECT_0 : WAIT_TIMEOUT, 2);
	}
}
/* CreateThread(attr, stack, start, param, flags, *tid) */
static void hle_CreateThread(XCtx *c) {
	Obj *o;
	u32 h, tid = 0;
	int t;
	t = xrc_thread_create_s(A(2), A(3), A(1), &tid, (A(4) & 4) != 0); /* (CREATE_SUSPENDED: bink2w32.dll's decode threads) */
	if (!t) { set_err(8 /* ERROR_NOT_ENOUGH_MEMORY */); RET(0, 6); }
	h = new_obj(O_THREAD, &o);
	o->thread = t;
	o->tid = tid;
	if (A(5)) M32(A(5)) = tid;
	RET(h, 6);
}
/* OpenThread(access, inherit, tid) */
static void hle_OpenThread(XCtx *c) {
	Obj *o;
	u32 h;
	int t = xrc_thread_by_id(A(2));
	if (t < 0) { set_err(87); RET(0, 3); }
	h = new_obj(O_THREAD, &o);
	o->thread = t;
	o->tid = A(2);
	RET(h, 3);
}
static void hle_ExitThread(XCtx *c) { xrc_thread_exit(A(0)); }
/* ResumeThread(h): the previous suspend count */
static void hle_ResumeThread(XCtx *c) {
	Obj *o = obj(A(0), O_THREAD);
	if (!o) { set_err(6 /* ERROR_INVALID_HANDLE */); RET(0xffffffffu, 1); }
	{ int i = xrc_thread_by_id(o->tid); RET(i > 0 ? xrc_thread_resume(i) : 0, 1); }
}
/* SetThreadAffinityMask(h, mask): the host schedules guest threads as it likes; the old mask is "every CPU" */
static void hle_SetThreadAffinityMask(XCtx *c) { RET(1, 2); }

/* ============================================================================================ files */
#define H_STDIN 0x10u
#define H_STDOUT 0x14u
#define H_STDERR 0x18u
static FILE *file_of(u32 h) {
	Obj *o;
	if (h == H_STDIN) return stdin;
	if (h == H_STDOUT) return stdout;
	if (h == H_STDERR) return stderr;
	o = obj(h, O_FILE);
	return o ? o->f : 0;
}
static int is_dir(const char *hp) { XStat st; return xstat(hp, &st) == 0 && (st.st_mode & S_IFMT) == S_IFDIR; }
static int exists(const char *hp) { XStat st; return xstat(hp, &st) == 0; }

XRC_THREAD char xrc_last_open_path[1024]; /* (per thread: the Bink reader opens its file on the thread that calls BinkOpen -- another thread's open must not replace it) */
/* a movie (.wmp) the game cannot open: always logged (both cutscene players start from it) */
static void movie_open_failed(const char *guest, const char *hp, const char *why) {
	size_t n = strlen(guest);
	if (n > 4 && xrc_ieq(guest + n - 4, ".wmp")) xrc_log("xrc: movie file %s (%s) does not open: %s\n", guest, hp, why);
}
static int ieq_n(const char *a, const char *b, size_t n) { /* (ASCII case-insensitive, / and \\ alike) */
	for (; n; n--, a++, b++) {
		char x = *a == '/' ? '\\' : *a >= 'A' && *a <= 'Z' ? (char)(*a + 32) : *a, y = *b == '/' ? '\\' : *b >= 'A' && *b <= 'Z' ? (char)(*b + 32) : *b;
		if (x != y || !x) return 0;
	}
	return 1;
}
/* one of the game's archives that it cannot start without -- white_data/sys/filelist<r>, filelist_scr<r>, white_img<r>,
 * white_scr<r> (.win32.bin; r = u English voices, c Japanese) -- not there, neither in the install nor in HD Textures'
 * folder (host_path already looked there): the game would wait at the Square Enix logo for ever (issue #51: HD
 * Textures' Discard Old Assets had deleted the install's copies, then the HD folder went too). A message saying which
 * file and how to get it back, and the end. (filelist.win32.bin without the region letter is a probe the game makes
 * every start: not one of these.) */
static void archive_missing(const char *guest, const char *hp) {
	static const char *const arc[] = {"filelist", "filelist_scr", "white_img", "white_scr"};
	const char *b = guest + strlen(guest);
	char msg[2048], where[1024];
	unsigned k;
	while (b > guest && b[-1] != '\\' && b[-1] != '/') b--;
	if (b - guest < 15 || !ieq_n(b - 15, "white_data\\sys\\", 15)) return;
	for (k = 0; k < sizeof arc / sizeof arc[0]; k++) {
		size_t n = strlen(arc[k]);
		if (ieq_n(b, arc[k], n) && (b[n] == 'u' || b[n] == 'c' || b[n] == 'U' || b[n] == 'C') && xrc_ieq(b + n + 1, ".win32.bin")) break;
	}
	if (k == sizeof arc / sizeof arc[0]) return;
	if (k == 0 && (b[8] == 'u' || b[8] == 'U')) { /* (filelistu: also the game's probe for the voice set -- 004054d0 tries
		 * filelist, filelistu, then filelistc, and takes the first there, when no voice region is set yet (no -VoiceJPMode).
		 * The Asian edition has only the "c" set (2026-12-03 player report: "filelistu is missing" on a complete Asian
		 * install): with filelistc there, the game goes on to it -- not an error) */
		char g2[1024], h2[1024];
		snprintf(g2, sizeof g2, "%s", guest);
		g2[(b - guest) + 8] = 'c';
		if (host_path(g2, h2, sizeof h2) && exists(h2)) return;
	}
	snprintf(where, sizeof where, "%s", hp);
#ifdef _WIN32
	for (k = 0; where[k]; k++) if (where[k] == '/') where[k] = '\\';
#endif
	snprintf(msg, sizeof msg,
	         "The game cannot start: its file white_data\\sys\\%s is missing (%s).\n\n"
	         "Restore the game's files: in Steam, FINAL FANTASY XIII > Properties > Installed Files > Verify integrity of game files. "
	         "If this folder is your own copy of the game, copy white_data\\sys and white_data\\zone from the Steam install again.\n\n"
	         "HD Textures' \"Discard Old Assets\" deletes the game's own copies of these files: the game then needs the HD "
	         "Textures folder, and once that is gone, the originals again. Import HD Textures again afterwards if you use it.",
	         b, where);
	xrc_error_box("FINAL FANTASY XIII", msg);
	xrc_exit_now(1);
}
XRC_THREAD long long xrc_last_open_seek; /* (the last SetFilePointer(Ex) on that file: a movie's stream, hle_bink.c) */
static XRC_THREAD u32 last_open_h;
static void save_redirect(char *hp, size_t n, int writing); /* (the saves' fallback: below) */
static const char *save_entry(const char *hp);
static int is_save_dir(const char *hp);
/* a movie (.wmp) that is not there but has MP4s beside it -- the game folder copied without its large movie files, to a
 * phone or another computer: opened read-only as an empty file. The game's Bink reader only opens it and seeks to the
 * stream it wants; hle_bink.c then plays that stream's MP4 (host_movie_streams: the streams from the MP4s) */
static int movie_stand_in(const char *hp) {
	size_t n = strlen(hp);
	unsigned long long off[1];
	return n > 4 && xrc_ieq(hp + n - 4, ".wmp") && host_movie_mp4s(hp, off, 1) > 0;
}
#ifdef _WIN32
#define NULL_DEVICE "NUL"
#else
#define NULL_DEVICE "/dev/null"
#endif
/* ---- files written whole (2026-11-25): one opened for writing with truncation (CREATE_ALWAYS / TRUNCATE_EXISTING: the
 * saves) is written to <path>.xrctmp and put in its place at CloseHandle -- flushed, synced, renamed over it. Before, the
 * open emptied the file and it stayed partial till the close: the game killed mid-save (an Android app swiped away, a
 * crash) lost the save. Now the old file stays till the new one is whole; another open of the path meanwhile sees the old
 * one; a failed write removes the .xrctmp (the old file kept). A .xrctmp left by a killed run is hidden from the game's
 * listings and removed there (find_next). XRC_ATOMIC_WRITES=0: written in place, as before */
#define TMP_EXT ".xrctmp"
static int whole_on(void) {
	static int on = -1;
	if (on < 0) { const char *e = xrc_getenv("XRC_ATOMIC_WRITES"); on = !(e && *e == '0'); }
	return on;
}
static int is_tmp_name(const char *s) { size_t l = strlen(s); return l > 7 && xrc_ieq(s + l - 7, TMP_EXT); }
#ifdef _WIN32
static int writable(const char *p) { return _access(p, 2) == 0; }
#else
static int writable(const char *p) { return access(p, W_OK) == 0; }
#endif
/* where a file written whole goes, and its .xrctmp: a symbolic link's target (the link kept, as writing through it did) */
static void whole_paths(const char *path, char *dst, size_t dn, char *tmp, size_t tn) {
#ifndef _WIN32
	struct stat ls;
	char rp[PATH_MAX];
	if (lstat(path, &ls) == 0 && S_ISLNK(ls.st_mode) && realpath(path, rp)) snprintf(dst, dn, "%s", rp);
	else
#endif
		snprintf(dst, dn, "%s", path);
	snprintf(tmp, tn, "%s" TMP_EXT, dst);
}
/* a handle writing path (or the file a link of it is) whole -- open, or being closed: its .xrctmp is in use
 * (case-insensitive: a false match only keeps a file) */
static int whole_busy(const char *path) {
	int i;
	for (i = 0; i < MAXOBJ; i++)
		if (objs[i].kind == O_FILE && objs[i].whole) {
			char dst[1024], tmp[1100];
			if (xrc_ieq(objs[i].path, path)) return 1;
			whole_paths(objs[i].path, dst, sizeof dst, tmp, sizeof tmp);
			if (xrc_ieq(dst, path)) return 1;
		}
	return 0;
}
/* ---- save backups (2026-12-21): a save about to be replaced by different bytes is kept first, in the save folder's
 * xrc_backups/ as <name>.<UTC yyyymmdd-hhmmss> (its modified time the old save's) -- the game never sees it (no ".dat"
 * at the end, in a subfolder). A save written for the first time (a new slot) keeps nothing. The launcher's View Save
 * Backups lists them: restore to the slot, or as a new save, or delete. The newest XRC_SAVE_BACKUPS_MAX (default 20) per
 * slot are kept, the older removed. XRC_SAVE_BACKUPS=0: none. A save: <letters>-NN.dat under SquareEnix (ff13-, ff13_2-,
 * lrff13-). Called without the GIL where it can be (it reads both files) */
static int sb_is_save(const char *path, const char **name) {
	const char *n = path, *p;
	size_t l;
	char low[1024];
	for (p = path; *p; p++) if (*p == '/' || *p == '\\') n = p + 1;
	l = strlen(n);
	if (l < 8 || !xrc_ieq(n + l - 4, ".dat") || n[l - 7] != '-' || n[l - 6] < '0' || n[l - 6] > '9' || n[l - 5] < '0' || n[l - 5] > '9') return 0;
	snprintf(low, sizeof low, "%s", path);
	for (p = low; *p; p++) if (*p >= 'A' && *p <= 'Z') *(char *)p = (char)(*p - 'A' + 'a');
	if (!strstr(low, "squareenix")) return 0;
	*name = n;
	return 1;
}
static unsigned char *sb_read(const char *p, long *n) {
	FILE *f = fopen(p, "rb");
	unsigned char *d = 0;
	long len;
	*n = -1;
	if (!f) return 0;
	if (fseek(f, 0, SEEK_END) == 0 && (len = ftell(f)) >= 0 && fseek(f, 0, SEEK_SET) == 0 && (d = (unsigned char *)malloc((size_t)len + 1)) != 0) {
		if (fread(d, 1, (size_t)len, f) == (size_t)len) *n = len;
		else { free(d); d = 0; }
	}
	fclose(f);
	return d;
}
static int sb_cmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
/* dst: the save about to be replaced; the new bytes in newfile (its .xrctmp), or nd / nn */
void xrc_save_backup(const char *dst, const char *newfile, const void *nd, long nn) {
	static int on = -1, keep = 20;
	const char *name;
	unsigned char *old, *nw = 0;
	long on_, nwn = nn;
	char dir[1024], bk[1300];
	XStat st;
	if (on < 0) {
		const char *e = xrc_getenv("XRC_SAVE_BACKUPS"), *m = xrc_getenv("XRC_SAVE_BACKUPS_MAX");
		on = !(e && *e == '0');
		if (m && atoi(m) > 0) keep = atoi(m);
	}
	if (!on || !dst || !sb_is_save(dst, &name) || xstat(dst, &st) != 0 || st.st_size <= 0) return;
	if (!(old = sb_read(dst, &on_)) || on_ <= 0) { free(old); return; }
	if (newfile) { nw = sb_read(newfile, &nwn); nd = nw; }
	if (nd && nwn == on_ && !memcmp(nd, old, (size_t)on_)) { free(old); free(nw); return; } /* (the same bytes again: nothing replaced) */
	free(nw);
	snprintf(dir, sizeof dir, "%.*s" "xrc_backups", (int)(name - dst), dst);
	mkdir_(dir);
	{
		time_t t = time(0);
		struct tm g;
		int k;
		FILE *f;
#ifdef _WIN32
		gmtime_s(&g, &t);
#else
		gmtime_r(&t, &g);
#endif
		for (k = 1; k < 100; k++) {
			XStat s2;
			if (k == 1) snprintf(bk, sizeof bk, "%s/%s.%04d%02d%02d-%02d%02d%02d", dir, name, g.tm_year + 1900, g.tm_mon + 1, g.tm_mday, g.tm_hour, g.tm_min, g.tm_sec);
			else snprintf(bk, sizeof bk, "%s/%s.%04d%02d%02d-%02d%02d%02d-%d", dir, name, g.tm_year + 1900, g.tm_mon + 1, g.tm_mday, g.tm_hour, g.tm_min, g.tm_sec, k);
			if (xstat(bk, &s2) != 0) break;
		}
		if (!(f = fopen(bk, "wb")) || fwrite(old, 1, (size_t)on_, f) != (size_t)on_ || fclose(f) != 0) {
			xrc_log("xrc: saves: %s is being replaced, but cannot be kept in %s first\n", name, dir);
			free(old);
			remove(bk);
			return;
		}
		{ /* (the backup's modified time: when the old save was made) */
			struct utimbuf ut;
			ut.actime = (time_t)st.st_atime; ut.modtime = (time_t)st.st_mtime;
			utime(bk, &ut);
		}
		xrc_log("xrc: saves: %s replaced: the old one kept as %s\n", name, bk);
	}
	free(old);
#if HAVE_DIRENT
	{ /* (only the newest keep of this slot's) */
		DIR *d = opendir(dir);
		struct dirent *e;
		char *list[512];
		int n = 0, i;
		size_t nl = strlen(name);
		if (!d) return;
		while ((e = readdir(d)) && n < 512)
			if (strlen(e->d_name) > nl + 1 && !strncmp(e->d_name, name, nl) && e->d_name[nl] == '.') list[n++] = strdup(e->d_name);
		closedir(d);
		qsort(list, (size_t)n, sizeof list[0], sb_cmp);
		for (i = 0; i < n; i++) {
			if (i < n - keep) { char p[1600]; snprintf(p, sizeof p, "%s/%s", dir, list[i]); remove(p); }
			free(list[i]);
		}
	}
#endif
}
/* the .xrctmp of a file written whole: synced, then renamed over the file (failed: 0, the old file kept). Without the GIL */
static int close_whole(FILE *f, const char *path, int failed) {
	char dst[1024], tmp[1100];
	int ok;
	whole_paths(path, dst, sizeof dst, tmp, sizeof tmp);
	ok = !failed && (fflush)(f) == 0; /* ((fflush): the function -- xrc_quiet.h makes the name a statement) */
	if (ok) { /* (the data on the disk before the rename: else a power cut could leave the new name on an empty file) */
#ifdef _WIN32
		_commit(_fileno(f));
#else
		fsync(fileno(f));
#endif
	}
	if (fclose(f) != 0) ok = 0;
	if (!ok) { remove(tmp); xrc_log("xrc: file: %s: the write failed: not saved, the old file kept\n", path); return 0; }
	xrc_save_backup(dst, tmp, 0, 0); /* (a save replaced: the old one kept first -- above) */
#ifdef _WIN32
	if (MoveFileExA(tmp, dst, 0x1 /* REPLACE_EXISTING */ | 0x8 /* WRITE_THROUGH */)) return 1;
#else
	if (rename(tmp, dst) == 0) {
		const char *sl = strrchr(dst, '/');
		char dir[1024];
		int fd;
		if (sl && sl > dst && (size_t)(sl - dst) < sizeof dir) { /* (the rename itself on the disk) */
			memcpy(dir, dst, (size_t)(sl - dst));
			dir[sl - dst] = 0;
			if ((fd = open(dir, O_RDONLY)) >= 0) { fsync(fd); close(fd); }
		}
		return 1;
	}
#endif
	{ /* (not renamed -- on Windows, the file open elsewhere without delete sharing: copied into it, in place, as before) */
		FILE *a = fopen(tmp, "rb"), *b = a ? fopen(dst, "wb") : 0;
		char buf[65536];
		size_t r;
		ok = a && b;
		while (ok && (r = fread(buf, 1, sizeof buf, a)) > 0) ok = fwrite(buf, 1, r, b) == r;
		if (a) fclose(a);
		if (b && fclose(b) != 0) ok = 0;
		xrc_log("xrc: file: %s could not replace %s: copied into it%s\n", tmp, dst, ok ? "" : " -- FAILED (the new data stays in the .xrctmp)");
		if (ok) remove(tmp);
		return ok;
	}
}
static void mod_attach(Obj *o); /* (below: XRC_MOD_DIR) */
static long long seek(FILE *f, long long off, u32 method);
static void hle_CreateFileA(XCtx *c) {
	char hp[1024];
	u32 access = A(1), disp = A(4);
	int w = (access & 0x40000000u) != 0 || (access & 0x10000000u) != 0, r = (access & 0x80000000u) != 0 || !w;
	int ex, whole = 0;
	const char *mode;
	FILE *f = 0;
	Obj *o;
	u32 h;
	if (!host_path(S(A(0)), hp, sizeof hp)) { set_err(ERROR_PATH_NOT_FOUND); RET(INVALID_HANDLE, 7); }
	save_redirect(hp, sizeof hp, w || disp == 1 || disp == 2 || disp == 5);
	if (xrc_tool_env("XRC_TRACE_FILES")) fprintf(stderr, "xrc: CreateFileA(\"%s\" -> %s, %s%s, disp %u)\n", S(A(0)), hp, r ? "r" : "", w ? "w" : "", disp);
	ex = exists(hp);
	if (ex && is_dir(hp)) { set_err(ERROR_ACCESS_DENIED); RET(INVALID_HANDLE, 7); }
	switch (disp) {
	case 1: /* CREATE_NEW */ if (ex) { set_err(ERROR_FILE_EXISTS); RET(INVALID_HANDLE, 7); } mode = r ? "w+b" : "wb"; break;
	case 2: /* CREATE_ALWAYS */ mode = r ? "w+b" : "wb"; whole = w; break;
	case 3: /* OPEN_EXISTING */
		if (!ex && !w && movie_stand_in(hp)) { mode = 0; break; } /* (a movie's MP4s without it: an empty stand-in) */
		if (!ex) { if (!w) archive_missing(S(A(0)), hp); movie_open_failed(S(A(0)), hp, "not found"); set_err(ERROR_FILE_NOT_FOUND); RET(INVALID_HANDLE, 7); }
		mode = w ? "r+b" : "rb";
		break;
	case 4: /* OPEN_ALWAYS */ mode = ex ? (w ? "r+b" : "rb") : (r ? "w+b" : "wb"); break;
	case 5: /* TRUNCATE_EXISTING */ if (!ex) { set_err(ERROR_FILE_NOT_FOUND); RET(INVALID_HANDLE, 7); } mode = r ? "w+b" : "wb"; whole = w; break;
	default: set_err(87); RET(INVALID_HANDLE, 7);
	}
	if (!mode) {
		f = fopen(NULL_DEVICE, "rb");
		xrc_log("xrc: movie file %s is not there: opened empty, its MP4s play\n", hp);
	} else {
		/* (written whole, to its .xrctmp. In place: one another handle is writing so already, a .xrctmp that cannot be made,
		 * and a file that cannot be written -- read-only: its open fails, as before, not its close) */
		if (whole && whole_on() && (!ex || writable(hp)) && !whole_busy(hp)) {
			char dst[1024], tmp[1100];
			whole_paths(hp, dst, sizeof dst, tmp, sizeof tmp);
			f = fopen(tmp, mode);
		}
		if (!f) { whole = 0; f = fopen(hp, mode); }
	}
	if (!f) {
		int e = errno;
		movie_open_failed(S(A(0)), hp, strerror(e));
		if (w) xrc_log("xrc: file: %s cannot be opened to write (%s): a save or setting is not written\n", hp, strerror(e)); /* (rare: saves, the game's settings -- the player's log says why) */
		set_err(ex ? ERROR_ACCESS_DENIED : ERROR_PATH_NOT_FOUND);
		RET(INVALID_HANDLE, 7);
	}
	h = new_obj(O_FILE, &o);
	o->f = f;
	o->whole = whole;
	o->stand_in = !mode;
	snprintf(o->path, sizeof o->path, "%s", hp);
	if (!w && mode) mod_attach(o); /* (XRC_MOD_DIR: an archive with a mod's entries) */
	snprintf(xrc_last_open_path, sizeof xrc_last_open_path, "%s", hp);
	last_open_h = h;
	xrc_last_open_seek = 0;
	set_err((disp == 2 || disp == 4) && ex ? ERROR_ALREADY_EXISTS : 0);
	RET(h, 7);
}
/* XRC_TRACE_IO (tools builds): each ReadFile / SetFilePointer(Ex) on a file: thread, file, offset, size (asked / got)
 * and the guest callers */
#ifndef XRC_NO_TOOLS
static int trace_io = -1;
static __thread double io_tr_ms, io_tr_gw; static __thread int io_tr_nogil; /* (the read's time, and whether it let the GIL go) */
static int io_tracing(void) { if (trace_io < 0) trace_io = xrc_tool_env("XRC_TRACE_IO") != 0; return trace_io; }
static void io_trace(XCtx *c, const char *op, const Obj *o, long long off, long long a, long long b) {
	const char *nm;
	if (!io_tracing()) return;
	nm = o ? strrchr(o->path, '/') : 0;
	nm = nm ? nm + 1 : o ? o->path : "?";
	fprintf(stderr, "xrc io: %.3f s thread %x %s %s @%lld %lld %lld %.2f ms%s gilwait %.2f  < %08x %08x %08x %08x\n", (double)xrc_now_us() / 1e6, xrc_thread_id(), op, nm, off, a, b,
	        !strcmp(op, "read") ? io_tr_ms : 0.0, !strcmp(op, "read") ? (io_tr_nogil ? " nogil" : " GIL") : "", !strcmp(op, "read") ? io_tr_gw : 0.0,
	        xrc_stack_at(c, 1), xrc_stack_at(c, 2), xrc_stack_at(c, 3), xrc_stack_at(c, 4));
}
#define IO_TRACE(...) io_trace(__VA_ARGS__)
#else
#define io_tracing() 0
#define IO_TRACE(c_, op_, o_, off_, a_, b_) ((void)(off_))
#endif
#ifdef __ANDROID__
/* a guest thread that has read more than 1 MB: one of the game's loaders (its zlib inflate runs beside the GIL) -- to
 * the I/O cores, the fastest after the main thread's (xrc_android.c). Index 0 is the main thread: its own cores. Under
 * the GIL. */
void xrc_android_io_thread(void);
static void io_thread_note(unsigned long long n) {
	static u32 io_tid[64];
	static unsigned long long io_got[64];
	int t = xrc_thread_index();
	u32 id = xrc_thread_id();
	if (t <= 0 || t >= 64) return;
	if (io_tid[t] != id) { io_tid[t] = id; io_got[t] = 0; }
	if (io_got[t] == ~0ull) return;
	if ((io_got[t] += n) >= (1ull << 20)) { io_got[t] = ~0ull; xrc_android_io_thread(); }
}
#endif
/* (the loading log, vk_d3d9.c load_log: nanoseconds and bytes in ReadFile, from any thread; xrc_read_gil_ns: of the large
 * reads, the wait for the GIL after the read -- not in xrc_read_ns since 2026-11-25) */
unsigned long long xrc_read_ns, xrc_read_bytes, xrc_read_calls, xrc_read_gil_ns;
static unsigned long long io_now_ns(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec; }
static void file_close(Obj *o); /* (CloseHandle's, below) */
/* an archive a mod changed (XRC_MOD_DIR): its .xrcext attached to the guest's handle, when the file is the one the
 * mods were made for */
static void mod_attach(Obj *o) {
	char p[1200], hdr[16];
	long long hb;
	int k;
	mod_init();
	for (k = 0; k < mod_n; k++) {
		ModPair *m = &mod_pairs[k];
		FILE *e;
		if (!mod_ok(m) || !mod_ieq(m->game, o->path)) continue;
		snprintf(p, sizeof p, "%s/%s.xrcext", m->dir, m->arc);
		if (!(e = fopen(p, "rb"))) { xrc_log("xrc: mods: %s is missing\n", p); return; }
		if (fread(hdr, 1, 16, e) != 16 || memcmp(hdr, "XRCEXT01", 8) || (memcpy(&hb, hdr + 8, 8), hb) != m->base) { xrc_log("xrc: mods: %s is not for this archive\n", p); fclose(e); return; }
		o->ext = e;
		o->ext_base = m->base;
		o->ext_len = seek(e, 0, 2) - 16;
		if (o->ext_len < 0) o->ext_len = 0;
		xrc_log("xrc: mods: %s read with %s (%lld bytes)\n", o->path, p, o->ext_len);
		return;
	}
}
/* ReadFile of an archive with a mod's entries: the archive up to its end, the .xrcext's bytes after it */
static size_t mod_read(Obj *o, FILE *f, u8 *buf, size_t len) {
	long long pos = seek(f, 0, 1);
	size_t n = 0;
	if (pos < 0) return 0;
	if (pos < o->ext_base) {
		size_t m = (long long)len > o->ext_base - pos ? (size_t)(o->ext_base - pos) : len;
		n = fread(buf, 1, m, f);
		if (n < m) return n;
		pos += (long long)n;
	}
	if (n < len) {
		if (seek(o->ext, 16 + pos - o->ext_base, 0) >= 0) { size_t m = fread(buf + n, 1, len - n, o->ext); n += m; pos += (long long)m; }
		seek(f, pos, 0); /* (the guest's position, past the archive's end: a seek of the FILE beyond it) */
	}
	return n;
}
/* A read the system fails half way (a drive that drops out for a moment: a USB disk or SD card, a network share, a phone's
 * storage provider) is asked for again, a few times, from where it stopped; *bad: it never came. 2026-12-24: the game was
 * told such a read had worked, and went on with the bytes that were in its buffer before */
static size_t io_fread(Obj *o, FILE *f, u8 *buf, size_t len, int *bad) {
	size_t n;
	int t;
	*bad = 0;
	if (o && o->ext) return mod_read(o, f, buf, len);
	n = fread(buf, 1, len, f);
	if (n == len || !ferror(f)) return n; /* (all of it, or the end of the file) */
	for (t = 0; t < 5 && n < len && ferror(f); t++) {
		struct timespec ts = {0, 20000000L << t}; /* (20 ms .. 320 ms: 0.6 s in all) */
		int e = errno;
		long long at = seek(f, 0, 1); /* (64-bit everywhere: Windows' ftello is not) */
		if (t == 0) xrc_log("xrc: file: %s: a read failed (%s): trying again\n", o ? o->path : "?", strerror(e));
		clearerr(f);
		nanosleep(&ts, 0);
		if (at >= 0) seek(f, at, 0); /* (the stream's own place: after what it gave) */
		n += fread(buf + n, 1, len - n, f);
	}
	*bad = n < len && ferror(f);
	if (*bad) {
		xrc_log("xrc: file: %s: %u of %u bytes could not be read\n", o ? o->path : "?", (unsigned)(len - n), (unsigned)len);
#if !defined(__EMSCRIPTEN__) && !defined(XRC_PS4)
		{ /* (said on the screen too: the game has no message for this, its loading screen just stays) */
			char d[200];
			const char *b = o ? o->path : "?", *s;
			for (s = b; *s; s++) if (*s == '/' || *s == '\\') b = s + 1;
			snprintf(d, sizeof d, "%.100s: check the disk, or verify the game's files in Steam.", b);
			xrc_toast_note("A game file can't be read", d);
		}
#endif
	}
	return n;
}
/* a guest buffer's length cut at the end of the guest's memory (a host write past it: host memory) */
static u32 guest_len(u32 p, u32 n) { return (unsigned long long)p + n > XRC_GUEST_SIZE ? (p < XRC_GUEST_SIZE ? (u32)(XRC_GUEST_SIZE - p) : 0) : n; } /* (2 GB layout: a pointer past it gets none) */
/* XRC_IO_NOGIL_MIN (bytes, default 0: every read): a read of at least this many bytes lets the GIL go while it reads
 * (below). 2026-12-16: 64 KB before -- the streaming threads' small reads during play kept it (LR: 4-18 KB of a sound stream about
 * every second, an encounter's 48-byte .. 60 KB headers), and a read the system had to fetch from the disk then held the
 * main thread for as long: in LR, with every read made 10 ms slower (XRC_IO_DELAY_US), 36 frames of 25-38 ms in a minute
 * of play at 64 KB, none from reads at 0; its loads took no longer (an area's 1397 reads 5.95 s vs 5.94 s, the files in
 * the system's cache) -- the GIL is taken back at the head of the line. */
static u32 io_nogil_min(void) {
	static u32 v;
	static int read;
	if (!read) { const char *e = xrc_getenv("XRC_IO_NOGIL_MIN"); v = e && *e ? (u32)strtoul(e, 0, 0) : 0; read = 1; }
	return v;
}
#ifndef XRC_NO_TOOLS
/* XRC_IO_DELAY_US=us[@secs] (tools builds): every read takes `us` longer (a sleep in it), from `secs` after the first read
 * on -- a slow disk, or files not in the system's cache, to see what a read's wait does to the frames */
static void io_delay(void) {
	static long us = -1;
	static unsigned long long from, t0;
	unsigned long long t = xrc_now_us();
	if (us < 0) {
		const char *e = xrc_tool_env("XRC_IO_DELAY_US"), *at = e ? strchr(e, '@') : 0;
		us = e ? atol(e) : 0;
		from = at ? (unsigned long long)(atof(at + 1) * 1e6) : 0;
		t0 = t;
	}
	if (us > 0 && t - t0 >= from) { struct timespec ts = { us / 1000000, (us % 1000000) * 1000 }; nanosleep(&ts, 0); }
}
#else
#define io_delay() ((void)0)
#endif
static void hle_ReadFile(XCtx *c) {
	u32 len = guest_len(A(1), A(2));
	FILE *f = file_of(A(0));
	Obj *o = obj(A(0), O_FILE);
	size_t n;
	unsigned long long t0, t1;
	long long at = 0;
	int bad;
	if (!f) { set_err(ERROR_INVALID_HANDLE); RET(0, 5); }
	if (A(4)) xrc_fatal(c, "ReadFile with OVERLAPPED is not implemented");
	if (io_tracing()) at = (long long)ftello(f); /* (XRC_TRACE_IO only: a C library call per read, on Windows a system call) */
	if (o && o->last_op == 2) fseek(f, 0, SEEK_CUR); /* (a read after a write: the stream needs a seek between) */
	if (o) o->last_op = 1;
	t0 = io_now_ns();
	/* a read (XRC_IO_NOGIL_MIN: every read) without the GIL: the other guest threads -- the main thread above all -- go
	 * on while the disk works, as they would on Windows. Only the caller's buffer and this
	 * file are touched. A CloseHandle of it meanwhile (another thread) only marks it (io_busy, close_pending): the last
	 * read closes it after -- before, the FILE was freed under the read (the UCRT may even give it to the next fopen).
	 * The GIL is taken back at the head of its queue: a loader does not wait a whole slice per read */
	if (len >= io_nogil_min() && xrc_gil_held()) {
		if (o) o->io_busy++;
		xrc_gil_release();
		io_delay();
		n = io_fread(o, f, xrc_mem + A(1), len, &bad);
		t1 = io_now_ns();
		xrc_gil_acquire_front();
		__atomic_fetch_add(&xrc_read_gil_ns, io_now_ns() - t1, __ATOMIC_RELAXED);
#ifndef XRC_NO_TOOLS
		io_tr_gw = (double)(io_now_ns() - t1) / 1e6;
#endif
		if (o) o->io_busy--;
	} else {
#ifndef XRC_NO_TOOLS
		io_tr_gw = 0;
#endif
		io_delay();
		n = io_fread(o, f, xrc_mem + A(1), len, &bad);
		t1 = io_now_ns();
	}
	__atomic_fetch_add(&xrc_read_ns, t1 - t0, __ATOMIC_RELAXED);
#ifndef XRC_NO_TOOLS
	io_tr_ms = (double)(t1 - t0) / 1e6; io_tr_nogil = !xrc_gil_held() || len >= io_nogil_min();
#endif
	__atomic_fetch_add(&xrc_read_bytes, (unsigned long long)n, __ATOMIC_RELAXED);
	__atomic_fetch_add(&xrc_read_calls, 1ull, __ATOMIC_RELAXED);
#ifdef __ANDROID__
	io_thread_note((unsigned long long)n);
#endif
	IO_TRACE(c, "read", o, at, (long long)len, (long long)n);
	if (o && n >= 0x10000u) xrc_rlach_file_read(o->path, (unsigned long long)n); /* (a save's body: RecompLauncher's "save_loaded" -- xrc_rlach.c) */
	if (o && !o->io_busy && o->close_pending && o->f) file_close(o); /* (closed while it read: now) */
	if (A(3)) M32(A(3)) = (u32)n;
	if (bad) { set_err(30 /* ERROR_READ_FAULT */); RET(0, 5); }
	RET(1, 5);
}
static void hle_WriteFile(XCtx *c) {
	u32 len = guest_len(A(1), A(2));
	FILE *f = file_of(A(0));
	size_t n;
	if (!f) { set_err(ERROR_INVALID_HANDLE); RET(0, 5); }
	{ Obj *o = obj(A(0), O_FILE); if (o) { if (o->last_op == 1) fseek(f, 0, SEEK_CUR); o->last_op = 2; } } /* (a write after a read: a seek between) */
	n = fwrite(xrc_mem + A(1), 1, len, f);
	{
		Obj *o = obj(A(0), 0);
		if (o) {
			if (n != A(2) && o->written != 2) xrc_log("xrc: file: %s: a write failed (%u of %u bytes%s%s): not saved\n", o->path, (unsigned)n, A(2), ferror(f) ? ": " : "", ferror(f) ? strerror(errno) : ""); /* (once a handle) */
			o->written = n == A(2) && o->written != 2 ? 1 : 2; /* (2: a write failed) */
		}
	}
	if (A(3)) M32(A(3)) = (u32)n;
	if (n != A(2)) { set_err(112 /* ERROR_DISK_FULL */); RET(0, 5); } /* (a short write: failed -- not a saved game) */
	RET(1, 5);
}
static long long seek(FILE *f, long long off, u32 method) {
	int wh = method == 1 ? SEEK_CUR : method == 2 ? SEEK_END : SEEK_SET;
#ifdef _WIN32
	if (_fseeki64(f, off, wh) != 0) return -1;
	return _ftelli64(f);
#else
	if (fseeko(f, (off_t)off, wh) != 0) return -1;
	return (long long)ftello(f);
#endif
}
/* a seek on handle h (a stand-in keeps its own position: SEEK_END is from its size, 0) */
static long long obj_seek(u32 h, FILE *f, long long off, u32 method) {
	Obj *o = obj(h, O_FILE);
	if (o && o->stand_in) {
		long long r = method == 1 ? o->vpos + off : off;
		if (r < 0) return -1;
		return o->vpos = r;
	}
	if (o) o->last_op = 0;
	if (o && o->ext && method == 2) return seek(f, o->ext_base + o->ext_len + off, 0); /* (XRC_MOD_DIR: the end is the appended part's) */
	return seek(f, off, method);
}
static void hle_SetFilePointer(XCtx *c) {
	FILE *f = file_of(A(0));
	long long off = (long long)(s32)A(1), r;
	if (A(2)) off = (long long)(((u64)M32(A(2)) << 32) | A(1));
	if (!f) { set_err(ERROR_INVALID_HANDLE); RET(0xffffffffu, 4); }
	r = obj_seek(A(0), f, off, A(3));
	IO_TRACE(c, "seek", obj(A(0), O_FILE), r, off, (long long)A(3));
	if (A(0) == last_open_h && r >= 0) xrc_last_open_seek = r;
	if (r < 0) { set_err(131 /* ERROR_NEGATIVE_SEEK */); RET(0xffffffffu, 4); }
	if (!A(2) && r >= 0xffffffffll) { set_err(87 /* ERROR_INVALID_PARAMETER: past 4 GB with no high word for it */); RET(0xffffffffu, 4); }
	if (A(2)) M32(A(2)) = (u32)((u64)r >> 32);
	set_err(0);
	RET((u32)r, 4);
}
static void hle_SetFilePointerEx(XCtx *c) {
	FILE *f = file_of(A(0));
	long long r;
	if (!f) { set_err(ERROR_INVALID_HANDLE); RET(0, 5); }
	r = obj_seek(A(0), f, (long long)(((u64)A(2) << 32) | A(1)), A(4));
	IO_TRACE(c, "seekx", obj(A(0), O_FILE), r, (long long)(((u64)A(2) << 32) | A(1)), (long long)A(4));
	if (A(0) == last_open_h && r >= 0) xrc_last_open_seek = r;
	if (r < 0) { set_err(131); RET(0, 5); }
	if (A(3)) { M32(A(3)) = (u32)r; M32(A(3) + 4) = (u32)((u64)r >> 32); }
	RET(1, 5);
}
static void hle_SetEndOfFile(XCtx *c) {
	FILE *f = file_of(A(0));
	long long pos;
	if (!f) { set_err(ERROR_INVALID_HANDLE); RET(0, 1); }
	fflush(f);
	pos = seek(f, 0, 1);
#ifdef _WIN32
	RET(_chsize_s(_fileno(f), pos) == 0, 1);
#else
	RET(ftruncate(fileno(f), (off_t)pos) == 0, 1);
#endif
}
static void hle_FlushFileBuffers(XCtx *c) { FILE *f = file_of(A(0)); if (f) fflush(f); RET(f != 0, 1); }
static void hle_GetFileType(XCtx *c) {
	u32 h = A(0);
	if (h == H_STDIN || h == H_STDOUT || h == H_STDERR) RET(2 /* FILE_TYPE_CHAR */, 1);
	RET(obj(h, O_FILE) ? 1 /* FILE_TYPE_DISK */ : 0, 1);
}
static void hle_GetFileTime(XCtx *c) {
	Obj *o = obj(A(0), O_FILE);
	XStat st;
	char dst[1024], tmp[1100];
	if (o && o->whole) whole_paths(o->path, dst, sizeof dst, tmp, sizeof tmp); /* (written whole: the file it is, its .xrctmp) */
	if (!o || xstat(o->whole ? tmp : o->path, &st) != 0) { set_err(ERROR_INVALID_HANDLE); RET(0, 4); }
	put_ft(A(1), ft_of(st.st_mtime));
	put_ft(A(2), ft_of(st.st_atime));
	put_ft(A(3), ft_of(st.st_mtime));
	RET(1, 4);
}
/* a file's real close (CloseHandle, or the last of the reads it waited for). The handle is dead from here (close_pending:
 * obj() refuses it -- a stale or second CloseHandle cannot reach the FILE), the slot taken till the end. fclose writes what
 * is buffered: a failed write or close is no save -- not put in place (written whole) nor pushed to the Steam Cloud. The
 * sync, the rename and the upload without the GIL (the Steam helper may take seconds; a phone's fsync tens of ms -- every
 * guest thread, the audio engine too, stalled through each save), from copies: nothing reads o meanwhile */
static void file_close(Obj *o) {
	char path[1024];
	FILE *f = o->f;
	int push = o->written == 1, failed = o->written == 2, g = xrc_gil_held(), ok;
	snprintf(path, sizeof path, "%s", o->path);
	o->f = 0;
	if (o->ext) { fclose(o->ext); o->ext = 0; }
	o->close_pending = 1;
	if (o->whole) {
		if (g) xrc_gil_release();
		ok = close_whole(f, path, failed);
		if (push && ok) host_steam_file_written(path);
		if (g) xrc_gil_acquire();
	} else {
		ok = fclose(f) == 0;
		if (push && ok) { if (g) xrc_gil_release(); host_steam_file_written(path); if (g) xrc_gil_acquire(); }
	}
	o->whole = 0;
	o->close_pending = 0;
	o->kind = O_FREE;
}
static void hle_CloseHandle(XCtx *c) {
	u32 h = A(0);
	Obj *o = obj(h, 0);
	if (h == H_STDIN || h == H_STDOUT || h == H_STDERR || h == 0xfffffffeu || h == 0xffffffffu) RET(1, 1);
	if (!o) { set_err(ERROR_INVALID_HANDLE); RET(0, 1); }
	if (--o->refs > 0) RET(1, 1);
	if (o->kind == O_FILE && o->io_busy) { o->close_pending = 1; RET(1, 1); } /* (being read without the GIL: its last read closes it) */
	if (o->kind == O_FILE && o->f) { file_close(o); RET(1, 1); }
#if HAVE_DIRENT
	if (o->kind == O_FIND) { free(o->vl); o->vl = 0; } /* (as FindClose: the saves' listing too) */
	if (o->kind == O_FIND && o->dir) closedir((DIR *)o->dir);
#endif
	o->kind = O_FREE;
	RET(1, 1);
}
static void hle_DeleteFileA(XCtx *c) {
	char hp[1024];
	if (!host_path(S(A(0)), hp, sizeof hp)) { set_err(ERROR_FILE_NOT_FOUND); RET(0, 1); }
	if (save_entry(hp)) { /* (the saves' fallback: only the fallback folder's copy can go -- where it was found is kept) */
		char nm[260];
		const char *wd = host_save_write_dir();
		snprintf(nm, sizeof nm, "%s", save_entry(hp));
		if (!wd) { set_err(ERROR_ACCESS_DENIED); RET(0, 1); }
		snprintf(hp, sizeof hp, "%s/%s", wd, nm);
	}
	if (remove(hp) != 0) { set_err(ERROR_FILE_NOT_FOUND); RET(0, 1); }
	RET(1, 1);
}
static void hle_CreateDirectoryA(XCtx *c) {
	char hp[1024];
	if (!host_path(S(A(0)), hp, sizeof hp)) { set_err(ERROR_PATH_NOT_FOUND); RET(0, 2); }
	if (exists(hp)) { set_err(ERROR_ALREADY_EXISTS); RET(0, 2); }
	if (mkdir_(hp) != 0) { set_err(ERROR_PATH_NOT_FOUND); RET(0, 2); }
	RET(1, 2);
}
static void hle_GetFileAttributesA(XCtx *c) {
	char hp[1024];
	XStat st;
	if (!host_path(S(A(0)), hp, sizeof hp)) { set_err(ERROR_FILE_NOT_FOUND); RET(0xffffffffu, 1); }
	if (is_save_dir(hp)) RET(0x10u, 1); /* (the saves' fallback: the save folder is there, as the game sees it) */
	save_redirect(hp, sizeof hp, 0);
	if (xstat(hp, &st) != 0) { set_err(ERROR_FILE_NOT_FOUND); RET(0xffffffffu, 1); }
	RET((st.st_mode & S_IFMT) == S_IFDIR ? 0x10u /* DIRECTORY */ : 0x80u /* NORMAL */, 1);
}
static void hle_GetDriveTypeA(XCtx *c) { RET(A(0) && (*S(A(0)) | 32) != 'c' ? 1 /* NO_ROOT_DIR */ : 3 /* FIXED */, 1); }
static void hle_GetDiskFreeSpaceExA(XCtx *c) {
	const u64 g = 64ull << 30; /* report 64 GB free of 256 GB */
	if (A(1)) { M32(A(1)) = (u32)g; M32(A(1) + 4) = (u32)(g >> 32); }
	if (A(2)) { M32(A(2)) = 0; M32(A(2) + 4) = (u32)((g * 4) >> 32); }
	if (A(3)) { M32(A(3)) = (u32)g; M32(A(3) + 4) = (u32)(g >> 32); }
	RET(1, 4);
}
static u32 put_str(u32 buf, u32 cap, const char *s) {
	u32 n = (u32)strlen(s);
	if (n + 1 > cap) return n + 1; /* the size needed, with the terminator */
	memcpy(xrc_mem + buf, s, n + 1);
	return n;
}
static void hle_GetCurrentDirectoryA(XCtx *c) { RET(put_str(A(1), A(0), cwd), 2); }
static void hle_SetCurrentDirectoryA(XCtx *c) {
	char g[1024], hp[1024];
	full_guest_path(S(A(0)), g, sizeof g);
	if (!host_path(g, hp, sizeof hp) || !is_dir(hp)) { set_err(ERROR_PATH_NOT_FOUND); RET(0, 1); }
	if (strlen(g) > 3 && g[strlen(g) - 1] == '\\') g[strlen(g) - 1] = 0;
	snprintf(cwd, sizeof cwd, "%s", g);
	RET(1, 1);
}
static void hle_GetFullPathNameA(XCtx *c) {
	char g[1024];
	u32 n;
	full_guest_path(S(A(0)), g, sizeof g);
	n = put_str(A(2), A(1), g);
	if (A(3) && n < A(1)) {
		char *last = strrchr(S(A(2)), '\\');
		M32(A(3)) = last && last[1] ? A(2) + (u32)(last + 1 - S(A(2))) : 0;
	}
	RET(n, 4);
}
static void hle_GetSystemDirectoryA(XCtx *c) { RET(put_str(A(0), A(1), "C:\\WINDOWS\\system32"), 2); }
static void hle_FileTimeToLocalFileTime(XCtx *c) { M32(A(1)) = M32(A(0)); M32(A(1) + 4) = M32(A(0) + 4); RET(1, 2); } /* UTC */
static void hle_FileTimeToSystemTime(XCtx *c) {
	u64 ft = ((u64)M32(A(0) + 4) << 32) | M32(A(0));
	time_t t = (time_t)((ft - 116444736000000000ull) / 10000000ull);
	struct tm tmv, *tm;
	u32 p = A(1);
#ifdef _WIN32
	tm = gmtime_s(&tmv, &t) == 0 ? &tmv : 0;
#else
	tm = gmtime_r(&t, &tmv);
#endif
	if (!tm) RET(0, 2);
	M16(p) = (u16)(tm->tm_year + 1900); M16(p + 2) = (u16)(tm->tm_mon + 1); M16(p + 4) = (u16)tm->tm_wday;
	M16(p + 6) = (u16)tm->tm_mday; M16(p + 8) = (u16)tm->tm_hour; M16(p + 10) = (u16)tm->tm_min;
	M16(p + 12) = (u16)tm->tm_sec; M16(p + 14) = (u16)((ft / 10000ull) % 1000ull);
	RET(1, 2);
}

/* FindFirstFileA / FindNextFileA: one directory, a pattern with * and ? (case-insensitive) */
static int wild(const char *p, const char *s) {
	for (; *p; p++, s++) {
		if (*p == '*') {
			while (p[1] == '*') p++;
			if (!p[1]) return 1;
			for (; *s; s++) if (wild(p + 1, s)) return 1;
			return 0;
		}
		if (!*s) return 0;
		if (*p != '?' && (*p | 32) != (*s | 32)) return 0;
	}
	return *s == 0;
}
/* ---- the saves' fallback (host_steam.c fb_start: the game's save folder cannot be used): the game's view of its save
 * folder is the saves found where they are (read in place), the fallback folder's and whatever the save folder has --
 * the newest copy of each name; what the game writes there goes into the fallback folder */
static int path_eq(const char *a, const char *b, size_t n) {
	size_t k;
	for (k = 0; k < n; k++) {
		char x = a[k] == '\\' ? '/' : (char)(a[k] >= 'A' && a[k] <= 'Z' ? a[k] | 32 : a[k]);
		char y = b[k] == '\\' ? '/' : (char)(b[k] >= 'A' && b[k] <= 'Z' ? b[k] | 32 : b[k]);
		if (x != y) return 0;
	}
	return 1;
}
static int is_save_dir(const char *hp) {
	const char *sd = host_saves_fallback() ? host_save_folder() : 0;
	size_t l = sd ? strlen(sd) : 0, hl = strlen(hp);
	while (hl > l && (hp[hl - 1] == '/' || hp[hl - 1] == '\\')) hl--;
	return l && hl == l && path_eq(hp, sd, l);
}
/* the file's name when hp is in the save folder (the fallback on); else 0 */
static const char *save_entry(const char *hp) {
	const char *sl = strrchr(hp, '/'), *b = strrchr(hp, '\\'), *sd;
	if (b > sl) sl = b;
	if (!sl || !host_saves_fallback() || !(sd = host_save_folder()) || !*sd) return 0;
	return (size_t)(sl - hp) == strlen(sd) && path_eq(hp, sd, strlen(sd)) && sl[1] ? sl + 1 : 0;
}
/* the newest copy of a save name: the save folder's, the fallback folder's or where it was found (ties: that order) */
static int save_read_path(const char *nm, char *out, size_t n) {
	char p[3][2048];
	const char *wd = host_save_write_dir(), *src = host_save_source(nm);
	long long bt = -1;
	int k, best = -1;
	snprintf(p[0], sizeof p[0], "%s/%s", host_save_folder(), nm);
	p[1][0] = p[2][0] = 0;
	if (wd) snprintf(p[1], sizeof p[1], "%s/%s", wd, nm);
	if (src) snprintf(p[2], sizeof p[2], "%s", src);
	for (k = 0; k < 3; k++) {
		XStat st;
		if (p[k][0] && xstat(p[k], &st) == 0 && (st.st_mode & S_IFMT) != S_IFDIR && (long long)st.st_mtime > bt) { bt = (long long)st.st_mtime; best = k; }
	}
	if (best < 0) return 0;
	snprintf(out, n, "%s", p[best]);
	return 1;
}
/* hp (a path in the save folder, the fallback on) where the game reads or writes it */
static void save_redirect(char *hp, size_t n, int writing) {
	const char *e = save_entry(hp), *wd = host_save_write_dir();
	char nm[260], alt[2048];
	if (!e) return;
	snprintf(nm, sizeof nm, "%s", e);
	if (!writing) { if (save_read_path(nm, alt, sizeof alt)) snprintf(hp, n, "%s", alt); return; }
	if (!wd) return; /* (nowhere to write: it fails, as before) */
	snprintf(alt, sizeof alt, "%s/%s", wd, nm);
	if (!exists(alt)) { /* (changed in place: the newest copy first brought into the fallback folder) */
		char src[2048];
		FILE *a, *b;
		if (save_read_path(nm, src, sizeof src) && (a = fopen(src, "rb")) != 0) {
			if ((b = fopen(alt, "wb")) != 0) {
				char buf[65536];
				size_t r;
				while ((r = fread(buf, 1, sizeof buf, a)) > 0) fwrite(buf, 1, r, b);
				fclose(b);
			}
			fclose(a);
		}
	}
	snprintf(hp, n, "%s", alt);
}
/* the save folder's listing (the fallback on): every name, each the newest copy's host path */
static void save_list(Obj *o, const char *pat) {
	const char *wd = host_save_write_dir(), *dirs[2];
	char (*v)[1024] = 0;
	int nv = 0, cap = 0, k, i;
	const char *nm;
	char names[256][64];
	int nn = 0;
	dirs[0] = host_save_folder(); dirs[1] = wd;
#define ADD_NAME(s) do { int j_; if (strlen(s) >= 64 || !wild(pat, s) || nn == 256) break; \
		for (j_ = 0; j_ < nn && !path_eq(names[j_], s, strlen(s) + 1); j_++) {} \
		if (j_ == nn) snprintf(names[nn++], 64, "%s", s); } while (0)
	for (i = 0; (nm = host_save_found(i)) != 0; i++) ADD_NAME(nm);
#if HAVE_DIRENT
	for (k = 0; k < 2; k++) {
		DIR *d = dirs[k] ? opendir(dirs[k]) : 0;
		struct dirent *e;
		if (!d) continue; /* (a folder that is not there: skipped) */
		while ((e = readdir(d)) != 0) if (e->d_name[0] != '.' && !is_tmp_name(e->d_name)) ADD_NAME(e->d_name); /* (a .xrctmp: not a save) */
		closedir(d);
	}
#endif
#undef ADD_NAME
	for (i = 0; i < nn; i++) {
		char hp[2048];
		if (!save_read_path(names[i], hp, sizeof hp) || strlen(hp) >= 1024) continue;
		if (nv == cap) { cap = cap ? cap * 2 : 32; v = realloc(v, (size_t)cap * sizeof *v); if (!v) return; }
		snprintf(v[nv++], 1024, "%s", hp);
	}
	o->vl = v;
	o->vn = nv;
	o->vi = 0;
}

/* WIN32_FIND_DATAA: attrs, ftCreate, ftAccess, ftWrite, sizeHigh, sizeLow, res0, res1, cFileName[260], alt[14] */
static int find_next(Obj *o, u32 fd) {
#if !HAVE_DIRENT
	(void)o; (void)fd;
	return 0;
#else
	struct dirent *e;
	if (o->vl) { /* (the saves' fallback: save_list) */
		while (o->vi < o->vn) {
			const char *p = o->vl[o->vi++], *b = strrchr(p, '/'), *b2 = strrchr(p, '\\');
			XStat st;
			if (b2 > b) b = b2;
			if (xstat(p, &st) != 0) continue;
			memset(xrc_mem + fd, 0, 320);
			M32(fd) = 0x80u;
			put_ft(fd + 4, ft_of(st.st_mtime));
			put_ft(fd + 12, ft_of(st.st_atime));
			put_ft(fd + 20, ft_of(st.st_mtime));
			M32(fd + 32) = (u32)st.st_size;
			snprintf(S(fd + 44), 260, "%s", b ? b + 1 : p);
			return 1;
		}
		return 0;
	}
	while (o->dir && (e = readdir((DIR *)o->dir)) != 0) {
		char hp[2048];
		XStat st;
		if (is_tmp_name(e->d_name)) { /* (a file being written whole: not shown; one no handle writes -- a killed run's -- removed) */
			char of[2048];
			size_t l = (size_t)snprintf(hp, sizeof hp, "%s/%s", o->path, e->d_name);
			if (l < sizeof hp) {
				snprintf(of, sizeof of, "%.*s", (int)(l - strlen(TMP_EXT)), hp);
				if (!whole_busy(of) && remove(hp) == 0) xrc_log("xrc: file: %s (a write never finished) removed\n", hp);
			}
			continue;
		}
		if (!wild(o->pat, e->d_name)) continue;
		snprintf(hp, sizeof hp, "%s/%s", o->path, e->d_name);
		if (xstat(hp, &st) != 0) continue;
		memset(xrc_mem + fd, 0, 320);
		M32(fd) = (st.st_mode & S_IFMT) == S_IFDIR ? 0x10u : 0x80u;
		put_ft(fd + 4, ft_of(st.st_mtime));
		put_ft(fd + 12, ft_of(st.st_atime));
		put_ft(fd + 20, ft_of(st.st_mtime));
		M32(fd + 28) = (u32)((u64)st.st_size >> 32);
		M32(fd + 32) = (u32)st.st_size;
		snprintf(S(fd + 44), 260, "%s", e->d_name);
		return 1;
	}
	return 0;
#endif
}
static void hle_FindFirstFileA(XCtx *c) {
	char g[1024], hp[1024], *slash;
	Obj *o;
	u32 h;
	full_guest_path(S(A(0)), g, sizeof g);
	slash = strrchr(g, '\\');
	if (!slash) { set_err(ERROR_PATH_NOT_FOUND); RET(INVALID_HANDLE, 2); }
	*slash = 0;
	if (!host_path(*g && g[strlen(g) - 1] != ':' ? g : "C:\\", hp, sizeof hp) || (!is_save_dir(hp) && !is_dir(hp))) { set_err(ERROR_PATH_NOT_FOUND); RET(INVALID_HANDLE, 2); }
	h = new_obj(O_FIND, &o);
	snprintf(o->path, sizeof o->path, "%s", hp);
	snprintf(o->pat, sizeof o->pat, "%s", strcmp(slash + 1, "*.*") == 0 ? "*" : slash + 1); /* *.* is everything */
	if (is_save_dir(hp)) save_list(o, o->pat); /* (the saves' fallback) */
#if HAVE_DIRENT
	else o->dir = opendir(hp);
#endif
	if (!find_next(o, A(1))) {
		o->kind = O_FREE;
		free(o->vl);
		o->vl = 0;
#if HAVE_DIRENT
		if (o->dir) closedir((DIR *)o->dir);
#endif
		set_err(ERROR_FILE_NOT_FOUND);
		RET(INVALID_HANDLE, 2);
	}
	RET(h, 2);
}
static void hle_FindNextFileA(XCtx *c) {
	Obj *o = obj(A(0), O_FIND);
	if (!o) { set_err(ERROR_INVALID_HANDLE); RET(0, 2); }
	if (!find_next(o, A(1))) { set_err(ERROR_NO_MORE_FILES); RET(0, 2); }
	RET(1, 2);
}
static void hle_FindClose(XCtx *c) {
	Obj *o = obj(A(0), O_FIND);
	if (!o) RET(0, 1);
#if HAVE_DIRENT
	free(o->vl);
	o->vl = 0;
	if (o->dir) closedir((DIR *)o->dir);
#endif
	o->kind = O_FREE;
	RET(1, 1);
}

/* file mappings: a view is a guest heap copy of the file range (read-only use; written-to views are not written back) */
static void hle_CreateFileMappingA(XCtx *c) {
	Obj *o;
	u32 h = new_obj(O_MAPPING, &o);
	o->file = A(0);
	o->size = A(4); /* the low size (high ignored: < 4 GB) */
	if (A(5)) snprintf(o->name, sizeof o->name, "%s", S(A(5)));
	set_err(0);
	RET(h, 6);
}
static void hle_MapViewOfFile(XCtx *c) {
	Obj *m = obj(A(0), O_MAPPING);
	FILE *f;
	u32 off = A(3), n = A(4), p;
	if (!m) { set_err(ERROR_INVALID_HANDLE); RET(0, 5); }
	f = m->file == INVALID_HANDLE ? 0 : file_of(m->file);
	if (!n) {
		n = m->size;
		if (!n && f) { long long cur = seek(f, 0, 1), end = seek(f, 0, 2); seek(f, cur, 0); n = (u32)end - off; }
	}
	p = xrc_heap_alloc(n ? n : 1, 1);
	if (!p) { set_err(8); RET(0, 5); }
	if (f) {
		long long cur = seek(f, 0, 1);
		seek(f, off, 0);
		if (fread(xrc_mem + p, 1, n, f)) {}
		seek(f, cur, 0);
	}
	RET(p, 5);
}
static void hle_UnmapViewOfFile(XCtx *c) { RET(xrc_heap_free(A(0)), 1); }

/* ============================================================================================ the table */
#define E(n) {"KERNEL32.dll", #n, hle_##n}
const XrcImport xrc_hle_kernel32_io[] = {
	E(CreateMutexA), E(ReleaseMutex), E(CreateEventA), E(SetEvent), E(ResetEvent), E(CreateSemaphoreA),
	E(ReleaseSemaphore), E(WaitForSingleObject), E(CreateThread), E(OpenThread), E(ExitThread), E(ResumeThread), E(SetThreadAffinityMask), E(CloseHandle),
	E(CreateFileA), E(ReadFile), E(WriteFile), E(SetFilePointer), E(SetFilePointerEx), E(SetEndOfFile),
	E(FlushFileBuffers), E(GetFileType), E(GetFileTime), E(DeleteFileA), E(CreateDirectoryA), E(GetFileAttributesA),
	E(GetDriveTypeA), E(GetDiskFreeSpaceExA), E(GetCurrentDirectoryA), E(SetCurrentDirectoryA), E(GetFullPathNameA),
	E(GetSystemDirectoryA), E(FileTimeToLocalFileTime), E(FileTimeToSystemTime), E(FindFirstFileA), E(FindNextFileA),
	E(FindClose), E(CreateFileMappingA), E(MapViewOfFile), E(UnmapViewOfFile),
};
const unsigned xrc_hle_kernel32_io_n = sizeof xrc_hle_kernel32_io / sizeof xrc_hle_kernel32_io[0];
