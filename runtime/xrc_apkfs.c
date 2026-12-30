/* xrc_apkfs.c -- the game's files read straight from the app's APKs (Android; a Linux test build with -DXRC_APKFS).
 *
 * The launcher's Android Build (launcher/apk.odin) puts the game folder into the app: its files are stored entries
 * (never compressed) named assets/game/<path in the game folder>, in the base APK and in "data" split APKs beside it
 * (one APK may not pass 4 GB: no zip64 under APK signing). Installed, the APKs are plain files (ApplicationInfo
 * sourceDir and splitSourceDirs, readable by the app), so a game file is a byte range of one of them: no copy on the
 * device, no extraction. A file too big for one APK (an archive past 3.8 GB) is in parts, <file>.xrcpart<k>of<n>, k from 0,
 * in several of them, and read here as the one file it is (launcher/apk.odin cuts it; XRC_APKFS_PART below).
 *
 * xrc_apkfs_init reads the APKs' central directories once (xrc_android.c, before the game is looked for) and keeps
 * path -> (APK file descriptor, offset, size). The game folder is then the virtual folder XRC_APKFS_ROOT. Every libc
 * call that reaches the game's files by name goes through here: the link wraps them (-Wl,--wrap=fopen,... -- tools/
 * xrc_build.sh and the launcher's options.odin add the flags; XRC_APKFS_WRAP below names them):
 *   fopen / fopen64   a read-only FILE (funopen64 on Android, fopencookie on glibc) reading the range with pread --
 *                     thread-safe, every FILE its own position; writes under the root fail (EROFS)
 *   stat / stat64 / lstat   a regular file (0444) or folder (0555), the APK's own time
 *   access            0 for a file or folder that is there (W_OK: EROFS)
 *   opendir / readdir / readdir64 / closedir   the folder's entries ("." and ".." first, as the system's)
 * Any other path goes to the system's function, unchanged. Names match exactly, else case-insensitively (a PC
 * game's names in any case: the game asks for "z000_us.Win32.wmp").
 * Movies (host_movie.c) take the range itself: xrc_apkfs_find -> AMediaExtractor_setDataSourceFd(fd, offset, size). */
#if defined(__ANDROID__) || defined(XRC_APKFS)
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include "xrc_apkfs.h"

#include "xrc_quiet.h" /* (xrc_log: printed even in a build without tools) */

#define APK_PREFIX "assets/game/"
typedef struct { int fd; long long off, size; } Part; /* (a range of an APK) */
typedef struct {
	char *path;       /* the virtual path: XRC_APKFS_ROOT/... */
	char *lower;      /* (lowercase: the case-insensitive match) */
	int fd;           /* (the APK's; -1: a folder) */
	long long off, size; /* (in parts: off is the first one's, size the whole file's) */
	const Part *parts; /* (a file in parts: all of them, in order; 0: one range) */
	int nparts;
	long long mtime;
	int parent;       /* (its folder's index; -1: the root's own entry) */
	int *kids, nkids, capkids; /* (a folder's entries) */
} Ent;
static Ent *ents;
static int nents, capents;
static int *hx, *hl; /* (open-addressing hash tables of the exact / lowercase paths: index + 1, 0 = empty) */
static unsigned hmask;
static int apk_on;
static size_t root_len;

static unsigned hstr(const char *s) { unsigned h = 2166136261u; while (*s) h = (h ^ (unsigned char)*s++) * 16777619u; return h; }
static char *lower_dup(const char *s) {
	char *d = strdup(s), *p;
	if (d) for (p = d; *p; p++) if (*p >= 'A' && *p <= 'Z') *p = (char)(*p + 32);
	return d;
}
static int lookup(const int *tab, const char *key, int lower) {
	unsigned i;
	if (!tab) return -1;
	for (i = hstr(key) & hmask; tab[i]; i = (i + 1) & hmask) {
		const Ent *e = &ents[tab[i] - 1];
		if (!strcmp(lower ? e->lower : e->path, key)) return tab[i] - 1;
	}
	return -1;
}
static int add_ent(const char *path, int fd, long long off, long long size, long long mtime);
/* the folder of path (made when not there yet): its index */
static int folder_of(const char *path) {
	char d[1024];
	const char *sl = strrchr(path, '/');
	size_t l;
	int k;
	if (!sl || (size_t)(sl - path) < root_len) return -1;
	l = (size_t)(sl - path);
	if (l >= sizeof d) return -1;
	memcpy(d, path, l);
	d[l] = 0;
	for (k = 0; k < nents; k++) if (ents[k].fd < 0 && !strcmp(ents[k].path, d)) return k; /* (few folders: a scan) */
	return add_ent(d, -1, 0, 0, 0);
}
static int add_ent(const char *path, int fd, long long off, long long size, long long mtime) {
	Ent *e;
	int p = strlen(path) > root_len ? folder_of(path) : -1, i = nents;
	if (nents == capents) {
		Ent *n = (Ent *)realloc(ents, (size_t)(capents ? capents * 2 : 512) * sizeof *ents);
		if (!n) return -1;
		ents = n;
		capents = capents ? capents * 2 : 512;
	}
	e = &ents[nents++];
	memset(e, 0, sizeof *e);
	e->path = strdup(path);
	e->lower = lower_dup(path);
	e->fd = fd;
	e->off = off;
	e->size = size;
	e->mtime = mtime;
	e->parent = p;
	if (p >= 0) {
		Ent *f = &ents[p];
		if (f->nkids == f->capkids) {
			int *n = (int *)realloc(f->kids, (size_t)(f->capkids ? f->capkids * 2 : 8) * sizeof(int));
			if (!n) return i;
			f->kids = n;
			f->capkids = f->capkids ? f->capkids * 2 : 8;
		}
		f->kids[f->nkids++] = i;
	}
	return i;
}
static unsigned le32(const unsigned char *b) { return (unsigned)b[0] | (unsigned)b[1] << 8 | (unsigned)b[2] << 16 | (unsigned)b[3] << 24; }
static unsigned le16(const unsigned char *b) { return (unsigned)b[0] | (unsigned)b[1] << 8; }
/* the parts found so far of the files cut in parts (XRC_APKFS_PART: the end of a part's name), joined once every APK is
 * read (join_parts): a file whose parts are not all there is left out, and named in the log */
#define XRC_APKFS_PART ".xrcpart"
typedef struct { char *path; Part *parts; int n, got; long long mtime; } Cut;
static Cut *cuts;
static int ncuts;
/* a part (path cut before its .xrcpart): 1; 0: the name is not a part's */
static int add_part(char *path, int fd, long long off, long long size, long long mtime) {
	char *x = strrchr(path, '.'), end;
	int k, n, i;
	Cut *t;
	if (!x || strncmp(x, XRC_APKFS_PART, sizeof XRC_APKFS_PART - 1) ||
	    sscanf(x + sizeof XRC_APKFS_PART - 1, "%dof%d%c", &k, &n, &end) != 2 || n < 1 || n > 4096 || k < 0 || k >= n) return 0;
	*x = 0;
	for (i = 0; i < ncuts && (strcmp(cuts[i].path, path) || cuts[i].n != n); i++) {}
	if (i == ncuts) {
		if (!(t = (Cut *)realloc(cuts, (size_t)(ncuts + 1) * sizeof *cuts))) return 1;
		cuts = t;
		t = &cuts[i];
		t->path = strdup(path); t->parts = (Part *)calloc((size_t)n, sizeof(Part)); t->n = n; t->got = 0; t->mtime = mtime;
		if (!t->path || !t->parts) return 1;
		ncuts++;
	}
	t = &cuts[i];
	if (!t->parts[k].size) t->got++;
	t->parts[k].fd = fd; t->parts[k].off = off; t->parts[k].size = size;
	return 1;
}
static int join_parts(void) { /* how many files */
	int i, k, n = 0;
	for (i = 0; i < ncuts; i++) {
		Cut *t = &cuts[i];
		long long size = 0;
		int e;
		if (t->got != t->n) { xrc_log("xrc: apkfs: %s: %d of its %d parts are in the APKs: not used\n", t->path, t->got, t->n); continue; }
		for (k = 0; k < t->n; k++) size += t->parts[k].size;
		if ((e = add_ent(t->path, t->parts[0].fd, t->parts[0].off, size, t->mtime)) < 0) continue;
		ents[e].parts = t->parts; ents[e].nparts = t->n;
		n++;
	}
	return n;
}
/* one APK's stored assets/game/ entries; how many */
static int add_apk(const char *apk) {
	int fd = open(apk, O_RDONLY | O_CLOEXEC), n = 0;
	struct stat st;
	unsigned char *tail = 0, *cd = 0;
	long long size, tl, eocd = -1, cdo, cds, k;
	unsigned cnt, i;
	size_t at;
	if (fd < 0 || fstat(fd, &st) != 0) { if (fd >= 0) close(fd); return 0; }
	size = (long long)st.st_size;
	tl = size < 65557 ? size : 65557; /* (the end record: within 64 KB + 22 of the end) */
	if (!(tail = (unsigned char *)malloc((size_t)tl)) || pread(fd, tail, (size_t)tl, size - tl) != tl) goto out;
	for (k = tl - 22; k >= 0; k--) if (le32(tail + k) == 0x06054b50u) { eocd = k; break; }
	if (eocd < 0) goto out;
	cnt = le16(tail + eocd + 10);
	cds = le32(tail + eocd + 12);
	cdo = le32(tail + eocd + 16);
	if (cdo + cds > size || !(cd = (unsigned char *)malloc((size_t)cds)) || pread(fd, cd, (size_t)cds, cdo) != cds) goto out;
	for (i = 0, at = 0; i < cnt && at + 46 <= (size_t)cds; i++) {
		unsigned nl = le16(cd + at + 28), xl = le16(cd + at + 30), cl = le16(cd + at + 32), method = le16(cd + at + 10);
		long long csz = le32(cd + at + 20), usz = le32(cd + at + 24), lho = le32(cd + at + 42);
		const char *name = (const char *)cd + at + 46;
		if (le32(cd + at) != 0x02014b50u || at + 46 + nl > (size_t)cds) break;
		if (method == 0 && csz == usz && nl > sizeof APK_PREFIX - 1 && !memcmp(name, APK_PREFIX, sizeof APK_PREFIX - 1) && name[nl - 1] != '/') {
			unsigned char lh[30];
			char path[1024];
			if (pread(fd, lh, 30, lho) == 30 && le32(lh) == 0x04034b50u &&
			    snprintf(path, sizeof path, "%s/%.*s", XRC_APKFS_ROOT, (int)(nl - (sizeof APK_PREFIX - 1)), name + sizeof APK_PREFIX - 1) < (int)sizeof path) {
				long long data = lho + 30 + le16(lh + 26) + le16(lh + 28);
				if (data + usz <= size && (add_part(path, fd, data, usz, (long long)st.st_mtime) || add_ent(path, fd, data, usz, (long long)st.st_mtime) >= 0)) n++;
			}
		}
		at += 46 + nl + xl + cl;
	}
out:
	free(tail);
	free(cd);
	if (!n) close(fd); /* (an APK with none of the game's files: not kept open) */
	return n;
}
int xrc_apkfs_init(const char *const *apks, int napks) {
	int k, nf = 0;
	long long bytes = 0;
	unsigned sz;
	root_len = strlen(XRC_APKFS_ROOT);
	if (nents) return 0; /* (once) */
	add_ent(XRC_APKFS_ROOT, -1, 0, 0, 0);
	for (k = 0; k < napks; k++) if (apks[k] && *apks[k]) nf += add_apk(apks[k]);
	for (k = 0; k < ncuts; k++) nf -= cuts[k].got; /* (a file, not its parts) */
	nf += join_parts();
	if (!nf) return 0;
	for (sz = 1024; sz < (unsigned)nents * 3; sz *= 2) {}
	hmask = sz - 1;
	hx = (int *)calloc(sz, sizeof(int));
	hl = (int *)calloc(sz, sizeof(int));
	if (!hx || !hl) return 0;
	for (k = 0; k < nents; k++) {
		unsigned i;
		for (i = hstr(ents[k].path) & hmask; hx[i]; i = (i + 1) & hmask) {}
		hx[i] = k + 1;
		if (lookup(hl, ents[k].lower, 1) < 0) { for (i = hstr(ents[k].lower) & hmask; hl[i]; i = (i + 1) & hmask) {} hl[i] = k + 1; }
		if (ents[k].fd >= 0) bytes += ents[k].size;
	}
	__atomic_store_n(&apk_on, 1, __ATOMIC_RELEASE);
	xrc_log("xrc: apkfs: %d of the game's files in %d APK(s), %.1f GB, as %s\n", nf, napks, (double)bytes / 1e9, XRC_APKFS_ROOT);
	return nf;
}
int xrc_apkfs_on(void) { return __atomic_load_n(&apk_on, __ATOMIC_ACQUIRE); }

/* path under the root (normalized into buf: no "//", "/./", trailing "/"; ".." taken back): 1 */
static int ours(const char *p, char *buf, size_t n) {
	size_t o = 0;
	if (!p || !xrc_apkfs_on() || strncmp(p, XRC_APKFS_ROOT, root_len) || (p[root_len] && p[root_len] != '/')) return 0;
	while (*p && o + 1 < n) {
		if (*p == '/' || *p == '\\') {
			while (*p == '/' || *p == '\\') p++;
			if (p[0] == '.' && (!p[1] || p[1] == '/')) { p++; continue; }
			if (p[0] == '.' && p[1] == '.' && (!p[2] || p[2] == '/')) { while (o > 0 && buf[o - 1] != '/') o--; if (o > 0) o--; p += 2; continue; }
			if (*p) buf[o++] = '/';
			continue;
		}
		buf[o++] = *p++;
	}
	buf[o] = 0;
	return o >= root_len && !strncmp(buf, XRC_APKFS_ROOT, root_len);
}
static int find(const char *norm) {
	int i = lookup(hx, norm, 0);
	if (i < 0) { char *l = lower_dup(norm); i = l ? lookup(hl, l, 1) : -1; free(l); }
	return i;
}
int xrc_apkfs_find(const char *path, int *fd, long long *off, long long *size) {
	char b[1024];
	int i;
	if (!ours(path, b, sizeof b) || (i = find(b)) < 0 || ents[i].fd < 0 || ents[i].nparts > 1) return 0; /* (in parts: no one range) */
	if (fd) *fd = ents[i].fd;
	if (off) *off = ents[i].off;
	if (size) *size = ents[i].size;
	return 1;
}

/* ---- a game file as a FILE */
typedef struct { Part one; const Part *parts; int n; long long size, pos; } Rd;
static long long rd_read(Rd *r, char *buf, long long len) {
	long long n = r->size - r->pos, got = 0;
	if (len < n) n = len;
	while (got < n) {
		long long at = r->pos + got, m;
		const Part *p = r->parts;
		ssize_t k;
		while (at >= p->size && p < r->parts + r->n - 1) { at -= p->size; p++; }
		m = p->size - at < n - got ? p->size - at : n - got;
		k = pread(p->fd, buf + got, (size_t)m, p->off + at);
		if (k < 0 && errno == EINTR) continue;
		if (k <= 0) break;
		got += k;
	}
	r->pos += got;
	return got;
}
static long long rd_seek(Rd *r, long long o, int wh) {
	long long p = wh == SEEK_SET ? o : wh == SEEK_CUR ? r->pos + o : r->size + o;
	if (p < 0) { errno = EINVAL; return -1; }
	return r->pos = p;
}
#ifdef __ANDROID__
static int a_read(void *c, char *b, int n) { return (int)rd_read((Rd *)c, b, n); }
static fpos64_t a_seek(void *c, fpos64_t o, int wh) { return (fpos64_t)rd_seek((Rd *)c, (long long)o, wh); }
static int a_close(void *c) { free(c); return 0; }
#else
static ssize_t g_read(void *c, char *b, size_t n) { return (ssize_t)rd_read((Rd *)c, b, (long long)n); }
static int g_seek(void *c, off64_t *o, int wh) { long long p = rd_seek((Rd *)c, (long long)*o, wh); if (p < 0) return -1; *o = p; return 0; }
static int g_close(void *c) { free(c); return 0; }
#endif
static FILE *ent_open(const Ent *e) {
	Rd *r = (Rd *)calloc(1, sizeof *r);
	FILE *f;
	if (!r) { errno = ENOMEM; return 0; }
	r->one.fd = e->fd; r->one.off = e->off; r->one.size = e->size;
	r->parts = e->parts ? e->parts : &r->one; r->n = e->parts ? e->nparts : 1; r->size = e->size;
#ifdef __ANDROID__
	f = funopen64(r, a_read, 0, a_seek, a_close);
#else
	{ cookie_io_functions_t io = {g_read, 0, g_seek, g_close}; f = fopencookie(r, "rb", io); }
#endif
	if (!f) { free(r); return 0; }
	setvbuf(f, 0, _IOFBF, 256 * 1024); /* (the game's reads are mostly large: few preads each) */
	return f;
}

/* ---- the wrapped libc calls */
FILE *__real_fopen(const char *, const char *);
FILE *__real_fopen64(const char *, const char *);
int __real_stat(const char *, struct stat *);
int __real_stat64(const char *, void *);
int __real_lstat(const char *, struct stat *);
int __real_access(const char *, int);
DIR *__real_opendir(const char *);
struct dirent *__real_readdir(DIR *);
void *__real_readdir64(DIR *);
int __real_closedir(DIR *);

static FILE *v_fopen(const char *p, const char *m, int *mine) {
	char b[1024];
	int i;
	*mine = ours(p, b, sizeof b);
	if (!*mine) return 0;
	if (strpbrk(m, "wa+")) { errno = EROFS; return 0; }
	if ((i = find(b)) < 0) { errno = ENOENT; return 0; }
	if (ents[i].fd < 0) { errno = EISDIR; return 0; }
	return ent_open(&ents[i]);
}
FILE *__wrap_fopen(const char *p, const char *m) { int mine; FILE *f = v_fopen(p, m, &mine); return mine ? f : __real_fopen(p, m); }
FILE *__wrap_fopen64(const char *p, const char *m) { int mine; FILE *f = v_fopen(p, m, &mine); return mine ? f : __real_fopen64(p, m); }
static int v_stat(const char *p, struct stat *st, int *mine) {
	char b[1024];
	int i;
	*mine = ours(p, b, sizeof b);
	if (!*mine) return 0;
	if ((i = find(b)) < 0) { errno = ENOENT; return -1; }
	memset(st, 0, sizeof *st);
	st->st_mode = ents[i].fd < 0 ? S_IFDIR | 0555 : S_IFREG | 0444;
	st->st_nlink = 1;
	st->st_size = ents[i].fd < 0 ? 4096 : ents[i].size;
	st->st_blksize = 4096;
	st->st_blocks = (st->st_size + 511) / 512;
	st->st_ino = (ino_t)(i + 1);
	st->st_dev = 0x61706b; /* ("apk") */
	st->st_mtime = st->st_atime = st->st_ctime = (time_t)ents[i].mtime;
	return 0;
}
int __wrap_stat(const char *p, struct stat *st) { int mine, r = v_stat(p, st, &mine); return mine ? r : __real_stat(p, st); }
int __wrap_stat64(const char *p, void *st) { int mine, r = v_stat(p, (struct stat *)st, &mine); return mine ? r : __real_stat64(p, st); } /* (struct stat64: the same layout on arm64 and x86-64) */
int __wrap_lstat(const char *p, struct stat *st) { int mine, r = v_stat(p, st, &mine); return mine ? r : __real_lstat(p, st); }
int __wrap_access(const char *p, int mode) {
	char b[1024];
	if (!ours(p, b, sizeof b)) return __real_access(p, mode);
	if (find(b) < 0) { errno = ENOENT; return -1; }
	if (mode & W_OK) { errno = EROFS; return -1; }
	return 0;
}
/* an open virtual folder: a DIR * of our own, known by this table (the system's DIR is opaque) */
typedef struct { int ent, pos; struct dirent de; } VDir;
#define NVD 64
static VDir *vdirs[NVD];
static pthread_mutex_t vd_lock = PTHREAD_MUTEX_INITIALIZER;
static int vd_slot(DIR *d) { int k; for (k = 0; k < NVD; k++) if (__atomic_load_n(&vdirs[k], __ATOMIC_ACQUIRE) == (VDir *)d && d) return k; return -1; }
DIR *__wrap_opendir(const char *p) {
	char b[1024];
	int i, k;
	VDir *v;
	if (!ours(p, b, sizeof b)) return __real_opendir(p);
	if ((i = find(b)) < 0) { errno = ENOENT; return 0; }
	if (ents[i].fd >= 0) { errno = ENOTDIR; return 0; }
	if (!(v = (VDir *)calloc(1, sizeof *v))) { errno = ENOMEM; return 0; }
	v->ent = i;
	pthread_mutex_lock(&vd_lock);
	for (k = 0; k < NVD && vdirs[k]; k++) {}
	if (k < NVD) __atomic_store_n(&vdirs[k], v, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&vd_lock);
	if (k == NVD) { free(v); errno = EMFILE; return 0; }
	return (DIR *)v;
}
static struct dirent *v_readdir(VDir *v) {
	const Ent *f = &ents[v->ent];
	const char *nm;
	int ix;
	memset(&v->de, 0, sizeof v->de);
	if (v->pos < 2) { nm = v->pos ? ".." : "."; v->de.d_type = DT_DIR; ix = v->ent; }
	else if (v->pos - 2 < f->nkids) {
		ix = f->kids[v->pos - 2];
		nm = strrchr(ents[ix].path, '/') + 1;
		v->de.d_type = ents[ix].fd < 0 ? DT_DIR : DT_REG;
	} else return 0;
	v->de.d_ino = (ino_t)(ix + 1);
	v->de.d_off = ++v->pos;
	v->de.d_reclen = sizeof v->de;
	snprintf(v->de.d_name, sizeof v->de.d_name, "%s", nm);
	return &v->de;
}
struct dirent *__wrap_readdir(DIR *d) { return vd_slot(d) >= 0 ? v_readdir((VDir *)d) : __real_readdir(d); }
void *__wrap_readdir64(DIR *d) { return vd_slot(d) >= 0 ? (void *)v_readdir((VDir *)d) : __real_readdir64(d); } /* (struct dirent64: the same layout here) */
int __wrap_closedir(DIR *d) {
	int k = vd_slot(d);
	if (k < 0) return __real_closedir(d);
	pthread_mutex_lock(&vd_lock);
	vdirs[k] = 0;
	pthread_mutex_unlock(&vd_lock);
	free(d);
	return 0;
}
#endif
