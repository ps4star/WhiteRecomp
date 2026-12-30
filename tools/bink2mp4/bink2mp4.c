/* bink2mp4 -- converts the movies of FINAL FANTASY XIII, XIII-2 and LIGHTNING RETURNS (.wmp: a 16-byte "WMP" header + a Bink 2 stream)
 * to MP4, once per install: the game's own bink2w32.dll decodes, FFmpeg encodes. The launcher makes this program at the first Build,
 * on the player's computer and for its system: its translator turns the player's bink2w32.dll into C, which is compiled with these
 * files (bink_host.c gives it memory and files). No Windows, no Wine and no 32-bit program needed. All paths are UTF-8.
 *
 *   bink2mp4 probe FILE.wmp                    its streams; a stream's (--stream N, 0) tracks, a decoded frame's checksum
 *   bink2mp4 convert FILE.wmp OUT.mp4          every stream not converted yet: OUT.mp4, OUT_<offset>.mp4 ...
 *   bink2mp4 all MOVIEDIR OUTDIR               every movie not converted yet (OUTDIR/<name>.mp4, <name>_<offset>.mp4)
 *   bink2mp4 list LIST.txt                     the streams listed, a line each: IN<tab>OFFSET<tab>OUT.mp4 (those whose OUT
 *                                              is not there yet). FINAL FANTASY XIII-2 / LIGHTNING RETURNS keep their movies
 *                                              in archives (movie*.win32.bin: streams one after the other, each at 2048;
 *                                              zone archives: a few among other files): the launcher finds them and lists them
 *   options (first): --dll PATH (default MOVIEDIR/../prog/win/bin/bink2w32.dll), --ffmpeg EXE (default ffmpeg),
 *                    --crf N (18), --preset P (medium), --frames N (stop after N: tests), --threads N (ffmpeg's
 *                    encoder and filter threads; default: ffmpeg's own, one per core. The game's background conversion
 *                    passes 1). FFmpeg ends with this program, however that ends
 *
 * The Bink API is used by its exports' names (no SDK): the BINK struct's first fields (Width, Height, Frames,
 * FrameNum, LastFrameNum, FrameRate, FrameRateDiv) and BINKTRACK's (Frequency, Bits, Channels, MaxSize) are checked
 * against the file's own header. Video: BinkCopyToBuffer as 32-bit BGR (this Bink 2 build writes nothing for its YUV
 * surface types) -> ffmpeg rawvideo on a pipe -> 4:2:0 H.264 in BT.601 limited range: the game's own YUV (its movie
 * shader's matrix), so a player can put the decoded planes into the game's frame buffers as they are. FF13's movies are coded 1280x736: rows 720-735 are
 * black padding (the game shows 1280x720), cropped. Audio: each Bink audio track read raw (BinkOpenTrack / BinkGetTrackData, 16-bit PCM per frame) to a temp
 * file; FF13's four tracks are 5.1 split as stereo FL FR, mono FC, mono LFE, stereo BL BR, joined into one AAC 5.1
 * track in the final mux. A movie with several such sets (XIII-2's title movie: 8 tracks, the game plays 4-7): an AAC
 * 5.1 track each, in their order (the player takes the one the game asks for: tracks 4N.. = the MP4's audio track N). */
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
#ifdef __linux__
#include <sys/prctl.h>
#endif
#include "bink_host.h"
#define PATHN 4096

typedef struct { unsigned Width, Height, Frames, FrameNum, LastFrameNum, FrameRate, FrameRateDiv; } BinkHead;
typedef struct { unsigned Frequency, Bits, Channels, MaxSize; } TrackHead;

#define BINKFILEOFFSET 0x00000020u
#define BINKNOTHREADEDIO 0x08000000u /* (the file read as it is needed, no thread for it: bink_host.c has one thread) */
#define BINKCOPYALL 0x80000000u
#define BINKSURFACE32 3u

static const char *opt_dll, *opt_ffmpeg = "ffmpeg", *opt_preset = "medium";
static int opt_crf = 18, opt_frames = 0, opt_threads = 0, opt_stream = 0;
static unsigned snd; /* (guest memory for a frame's PCM) */
#define SNDN (1u << 20)

/* ---- the system: files by UTF-8 names, FFmpeg as a child that ends with us */
typedef struct {
	FILE *in; /* its standard input */
#ifdef _WIN32
	HANDLE p;
#else
	pid_t p;
#endif
} Child;
#ifdef _WIN32
static wchar_t *wide(const char *s) { static wchar_t b[4][PATHN]; static int k; k = (k + 1) & 3; if (!MultiByteToWideChar(CP_UTF8, 0, s, -1, b[k], PATHN)) b[k][0] = 0; return b[k]; }
static int file_exists(const char *p) { return GetFileAttributesW(wide(p)) != INVALID_FILE_ATTRIBUTES; }
static void file_delete(const char *p) { DeleteFileW(wide(p)); }
static int file_rename(const char *a, const char *b) { return MoveFileExW(wide(a), wide(b), MOVEFILE_REPLACE_EXISTING) != 0; }
static void dir_make(const char *p) { CreateDirectoryW(wide(p), 0); }
static int file_cut(const char *p, unsigned long long n) {
	HANDLE h = CreateFileW(wide(p), GENERIC_WRITE, 0, 0, OPEN_EXISTING, 0, 0); LARGE_INTEGER at; int ok;
	at.QuadPart = (LONGLONG)n; ok = h != INVALID_HANDLE_VALUE && SetFilePointerEx(h, at, 0, FILE_BEGIN) && SetEndOfFile(h);
	if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
	return ok;
}
static double now(void) { return (double)GetTickCount64() / 1000.0; }
static int seek64(FILE *f, unsigned long long o, int how) { return _fseeki64(f, (long long)o, how); }
static unsigned long long tell64(FILE *f) { return (unsigned long long)_ftelli64(f); }
/* one argument as Windows programs take their command line apart */
static size_t quote(wchar_t *d, size_t at, size_t max, const wchar_t *a) {
	size_t bs = 0;
	if (at) d[at++] = ' ';
	d[at++] = '"';
	for (;; a++) {
		if (at + 2 * bs + 8 > max) return 0;
		if (*a == '\\') { bs++; continue; }
		if (!*a || *a == '"') bs = 2 * bs + (*a ? 1 : 0);
		while (bs) { d[at++] = '\\'; bs--; }
		if (!*a) break;
		d[at++] = *a;
	}
	d[at++] = '"'; d[at] = 0;
	return at;
}
static int child_start(Child *c, const char *const *arg, int piped) {
	static wchar_t line[32768]; static HANDLE job; size_t at = 0; int k; STARTUPINFOW si; PROCESS_INFORMATION pi; HANDLE r = 0, w = 0; SECURITY_ATTRIBUTES sa = {sizeof sa, 0, TRUE};
	if (!job) { JOBOBJECT_EXTENDED_LIMIT_INFORMATION li; memset(&li, 0, sizeof li); li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE; job = CreateJobObjectW(0, 0); if (job) SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li); }
	for (k = 0; arg[k]; k++) if (!(at = quote(line, at, 32768, wide(arg[k])))) return 0;
	memset(&si, 0, sizeof si); si.cb = sizeof si; si.dwFlags = STARTF_USESTDHANDLES;
	if (piped) { if (!CreatePipe(&r, &w, &sa, 1 << 20)) return 0; SetHandleInformation(w, HANDLE_FLAG_INHERIT, 0); }
	else r = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ, &sa, OPEN_EXISTING, 0, 0);
	si.hStdInput = r; si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE); si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
	SetHandleInformation(si.hStdOutput, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT); SetHandleInformation(si.hStdError, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
	k = CreateProcessW(0, line, 0, 0, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, 0, 0, &si, &pi); CloseHandle(r);
	if (!k) { if (w) CloseHandle(w); return 0; }
	if (job) AssignProcessToJobObject(job, pi.hProcess);
	ResumeThread(pi.hThread); CloseHandle(pi.hThread); c->p = pi.hProcess;
	c->in = piped ? _fdopen(_open_osfhandle((intptr_t)w, _O_BINARY), "wb") : 0;
	return 1;
}
static int child_end(Child *c) { DWORD r = 1; if (c->in) fclose(c->in); WaitForSingleObject(c->p, INFINITE); GetExitCodeProcess(c->p, &r); CloseHandle(c->p); return (int)r; }
static void child_kill(Child *c) { TerminateProcess(c->p, 1); WaitForSingleObject(c->p, 5000); }
#else
static int file_exists(const char *p) { struct stat st; return stat(p, &st) == 0; }
static void file_delete(const char *p) { unlink(p); }
static int file_rename(const char *a, const char *b) { return rename(a, b) == 0; }
static void dir_make(const char *p) { mkdir(p, 0777); }
static int file_cut(const char *p, unsigned long long n) { return truncate(p, (off_t)n) == 0; }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec * 1e-9; }
static int seek64(FILE *f, unsigned long long o, int how) { return fseeko(f, (off_t)o, how); }
static unsigned long long tell64(FILE *f) { return (unsigned long long)ftello(f); }
static int child_start(Child *c, const char *const *arg, int piped) {
	int fd[2] = {-1, -1};
	pid_t me = getpid();
	if (piped) { if (pipe(fd)) return 0; fcntl(fd[1], F_SETFD, FD_CLOEXEC); }
	fflush(0);
	if ((c->p = fork()) < 0) return 0;
	if (!c->p) {
#ifdef __linux__
		prctl(PR_SET_PDEATHSIG, SIGKILL);
#endif
		if (getppid() != me) _exit(126);
		if (!piped) fd[0] = open("/dev/null", O_RDONLY);
		dup2(fd[0], 0); if (fd[0] > 0) close(fd[0]);
		signal(SIGPIPE, SIG_DFL);
		execvp(arg[0], (char *const *)arg);
		_exit(127);
	}
	c->in = 0;
	if (piped) { close(fd[0]); c->in = fdopen(fd[1], "wb"); }
	return 1;
}
static int child_end(Child *c) { int st = 1; if (c->in) fclose(c->in); while (waitpid(c->p, &st, 0) < 0) {} return WIFEXITED(st) ? WEXITSTATUS(st) : 128; }
static void child_kill(Child *c) { int st; kill(c->p, SIGKILL); waitpid(c->p, &st, 0); }
#endif
static int ends(const char *s, const char *e) {
	size_t n = strlen(s), m = strlen(e), k;
	if (n < m) return 0;
	for (k = 0; k < m; k++) { int c = (unsigned char)s[n - m + k]; if (c >= 'A' && c <= 'Z') c += 32; if (c != e[k]) return 0; }
	return 1;
}

/* the conversion in progress: its output, FFmpeg, its PCM files */
static char cur_out[PATHN];
static Child cur_ff;
static int cur_ff_on;
static FILE *cur_pcm[16];
static void delete_temps(const char *out) {
	char p[PATHN + 32];
	int k;
	snprintf(p, sizeof p, "%s.video.tmp.mp4", out); file_delete(p);
	snprintf(p, sizeof p, "%s.tmp.mp4", out); file_delete(p);
	for (k = 0; k < 16; k++) { snprintf(p, sizeof p, "%s.track%d.tmp.pcm", out, k); file_delete(p); strcat(p, ".51"); file_delete(p); }
}
static void die(const char *fmt, ...) {
	va_list a;
	int k;
	fprintf(stderr, "bink2mp4: "); va_start(a, fmt); vfprintf(stderr, fmt, a); va_end(a); fprintf(stderr, "\n");
	/* a conversion that failed leaves nothing behind: FFmpeg ended, its files closed and deleted */
	if (cur_out[0]) {
		if (cur_ff_on) child_kill(&cur_ff);
		for (k = 0; k < 16; k++) if (cur_pcm[k]) fclose(cur_pcm[k]);
		delete_temps(cur_out);
	}
	exit(1);
}
static const char *bink_error(void) { return (const char *)bh_ptr(bh_call("_BinkGetError@0", 0)); }
static void load_bink(const char *movie) {
	static int on;
	char path[PATHN];
	const char *why;
	if (on) return;
	if (opt_dll) snprintf(path, sizeof path, "%s", opt_dll);
	else {
		const char *a = strrchr(movie, '/'), *b = strrchr(movie, '\\'), *e = a > b ? a : b;
		snprintf(path, sizeof path, "%.*s/../prog/win/bin/bink2w32.dll", e ? (int)(e - movie) : 1, e ? movie : ".");
	}
	if ((why = bh_load(path)) != 0) die("%s %s", path, why);
	if (!(snd = bh_alloc(SNDN))) die("not enough memory");
	on = 1;
}

/* a .wmp holds one Bink 2 stream or several, one after the other (z016_us: 8): the first at 16, each next one at the
 * previous one's offset + its size (header +4) + 8. The game opens the .wmp and seeks to the one it plays. MP4s: the
 * stream at 16 -> OUT.mp4, one at offset N -> OUT_N.mp4 (runtime/hle_bink.c, movies.odin: the same names) */
#define MAXSTREAMS 64
typedef unsigned long long u64;
static int streams(const char *path, u64 *offs, int max) {
	unsigned char b[16];
	FILE *f = bh_fopen(path, "rb");
	u64 off = 16, size;
	int n = 0;
	int arc;
	if (!f) die("cannot open %s", path);
	if (fread(b, 1, 16, f) != 16 || (memcmp(b, "WMP", 3) && memcmp(b, "KB2", 3))) { fclose(f); return 0; }
	arc = !memcmp(b, "KB2", 3); /* (an archive of streams: XIII-2's movie*.win32.bin, the first at 0, each at 2048) */
	if (arc) off = 0;
	seek64(f, 0, SEEK_END);
	size = tell64(f);
	while (n < max && off + 0x60 <= size) {
		unsigned len;
		if (seek64(f, off, SEEK_SET) != 0 || fread(b, 1, 8, f) != 8 || memcmp(b, "KB2", 3)) break;
		len = (unsigned)b[4] | (unsigned)b[5] << 8 | (unsigned)b[6] << 16 | (unsigned)b[7] << 24;
		offs[n++] = off;
		if (!len) break;
		off += (u64)len + 8;
		if (arc) off = (off + 2047) & ~(u64)2047;
	}
	fclose(f);
	return n;
}
/* the MP4 of the stream at off, for out (the first stream's) */
static void stream_out(const char *out, u64 off, char *dst) {
	size_t n = strlen(out);
	if (off == 16) { snprintf(dst, PATHN, "%s", out); return; } /* (an archive's are at 0 or a multiple of 2048: all _N) */
	if (n > 4 && ends(out, ".mp4")) n -= 4;
	snprintf(dst, PATHN, "%.*s_%llu.mp4", (int)n, out, off);
}

/* the stream's own Bink header (at off; the .wmp's 16-byte header first): 0 if this is no movie (the 16-byte stubs) */
typedef struct { unsigned w, h, frames, num, den, ntracks; } FileHead;
static int file_head(const char *path, u64 off, FileHead *fh) {
	unsigned char b[0x80], w[16];
	FILE *f = bh_fopen(path, "rb");
	size_t n = 0;
	if (!f) die("cannot open %s", path);
	if (fread(w, 1, 16, f) == 16 && seek64(f, off, SEEK_SET) == 0) n = fread(b, 1, sizeof b, f); /* (a .wmp, or an archive) */
	fclose(f);
#define U32(o) ((unsigned)b[o] | (unsigned)b[(o) + 1] << 8 | (unsigned)b[(o) + 2] << 16 | (unsigned)b[(o) + 3] << 24)
	if (n < 0x50 || memcmp(b, "KB2", 3)) return 0;
	fh->frames = U32(8);
	fh->w = U32(20);
	fh->h = U32(24);
	fh->num = U32(28);
	fh->den = U32(32);
	fh->ntracks = U32(40);
	if (fh->ntracks > 16) fh->ntracks = 16;
#undef U32
	return 1;
}

static unsigned open_movie(const char *path, u64 off, const FileHead *fh) {
	const BinkHead *h;
	unsigned b, name = bh_alloc((unsigned)strlen(path) + 1);
	strcpy((char *)bh_ptr(name), path);
	bh_call("_BinkSetSoundTrack@8", 2, 0u, 0u); /* no playback: the tracks are read raw */
	bh_call("_BinkSetFileOffset@8", 2, (unsigned)off, (unsigned)(off >> 32));
	b = bh_call("_BinkOpen@8", 2, name, BINKFILEOFFSET | BINKNOTHREADEDIO);
	bh_free(name);
	if (!b) die("BinkOpen failed: %s", bink_error());
	h = (const BinkHead *)bh_ptr(b);
	if (h->Width != fh->w || h->Height != fh->h || h->Frames != fh->frames || h->FrameRate != fh->num || h->FrameRateDiv != fh->den)
		die("Bink reads %ux%u, %u frames at %u/%u, the file says %ux%u, %u frames at %u/%u", h->Width, h->Height, h->Frames, h->FrameRate, h->FrameRateDiv, fh->w, fh->h, fh->frames, fh->num, fh->den);
	return b;
}
#define FRAME(b) (((const BinkHead *)bh_ptr(b))->FrameNum)

static unsigned fnv(const unsigned char *p, size_t n) {
	unsigned x = 2166136261u;
	while (n--) x = (x ^ *p++) * 16777619u;
	return x;
}

static int cmd_probe(const char *path) {
	FileHead fh;
	unsigned b, t[16], k, f, w, h, got[16], buf;
	u64 offs[MAXSTREAMS], off;
	int ns = streams(path, offs, MAXSTREAMS), i;
	if (!ns) { printf("%s: no movie\n", path); return 0; }
	printf("%s: %d stream(s)\n", path, ns);
	for (i = 0; i < ns; i++)
		if (file_head(path, offs[i], &fh))
			printf("  stream %d at %llu: %ux%u, %u frames at %u/%u, %u tracks\n", i, offs[i], fh.w, fh.h, fh.frames, fh.num, fh.den, fh.ntracks);
	if (opt_stream >= ns) die("there is no stream %s", "--stream");
	off = offs[opt_stream];
	if (!file_head(path, off, &fh)) { printf("%s: no movie at the stream\n", path); return 0; }
	load_bink(path);
	b = open_movie(path, off, &fh);
	w = fh.w; h = fh.h;
	printf("stream %d: %ux%u, %u frames at %u/%u, %u tracks\n", opt_stream, w, h, fh.frames, fh.num, fh.den, fh.ntracks);
	for (k = 0; k < fh.ntracks; k++) {
		const TrackHead *th;
		t[k] = bh_call("_BinkOpenTrack@8", 2, b, k);
		if (!t[k]) { printf("  track %u: BinkOpenTrack failed (%s)\n", k, bink_error()); continue; }
		th = (const TrackHead *)bh_ptr(t[k]);
		printf("  track %u: %u Hz %u bits %u ch, max %u bytes\n", k, th->Frequency, th->Bits, th->Channels, th->MaxSize);
		got[k] = 0;
	}
	/* audio per frame for the first frames, then frame 1500 (or the last) as probe_bgr.raw (32-bit BGR, w x h) */
	buf = bh_alloc(w * h * 4 + 64);
	{
		unsigned pcm = 2166136261u;
		for (f = 0; f < (opt_frames > 0 ? (unsigned)opt_frames : 1500u) && f + 1 < fh.frames; f++) {
			bh_call("_BinkDoFrame@4", 1, b);
			if (f < 3) printf("  frame %u audio bytes:", FRAME(b));
			for (k = 0; k < fh.ntracks; k++) if (t[k]) {
				got[k] = bh_call("_BinkGetTrackData@8", 2, t[k], snd);
				pcm = (pcm ^ fnv((const unsigned char *)bh_ptr(snd), got[k])) * 16777619u;
				if (f < 3) printf(" %u", got[k]);
			}
			if (f < 3) printf("\n");
			bh_call("_BinkNextFrame@4", 1, b);
		}
		printf("  audio of %u frames: fnv %08x\n", f, pcm);
	}
	bh_call("_BinkDoFrame@4", 1, b);
	bh_call("_BinkCopyToBuffer@28", 7, b, buf, w * 4, h, 0u, 0u, BINKSURFACE32 | BINKCOPYALL);
	printf("  frame %u: fnv %08x\n", FRAME(b), fnv((const unsigned char *)bh_ptr(buf), (size_t)w * h * 4));
	for (k = 0; k < fh.ntracks; k++) if (t[k]) bh_call("_BinkCloseTrack@4", 1, t[k]);
	bh_call("_BinkClose@4", 1, b);
	return 0;
}

/* ------------------------------------------------------------------------------------------------ convert */
static const char *arg[256];
static char argt[64][PATHN + 64];
static int na, nt;
static void arg_new(void) { na = nt = 0; arg[na++] = opt_ffmpeg; }
static void add(const char *s) { if (na < 255) arg[na++] = s; arg[na] = 0; }
static void addf(const char *fmt, ...) { va_list a; if (nt == 64) die("too many options for FFmpeg"); va_start(a, fmt); vsnprintf(argt[nt], sizeof argt[0], fmt, a); va_end(a); add(argt[nt++]); }
static void adds(const char *words) { static char b[8][512]; static int k; char *p; k = (k + 1) & 7; snprintf(b[k], sizeof b[0], "%s", words); for (p = strtok(b[k], " "); p; p = strtok(0, " ")) add(p); }

/* FF13's four tracks (stereo FL FR, mono FC, mono LFE, stereo BL BR) as one of six channels, n samples: over the first of the files. (Not by
 * FFmpeg's join filter: now and then it left the last packets of the sound out, and it never ended with uneven tracks) */
static void join51(char f[][PATHN + 32], unsigned long long n) {
	static short a[4096 * 2], b[4096], c[4096], d[4096 * 2], o[4096 * 6];
	static const int ch[4] = {2, 1, 1, 2};
	short *in[4] = {a, b, c, d};
	char tmp[PATHN + 64];
	FILE *r[4], *w;
	int k;
	snprintf(tmp, sizeof tmp, "%s.51", f[0]);
	for (k = 0; k < 4; k++) if (!(r[k] = bh_fopen(f[k], "rb"))) die("cannot open %s", f[k]);
	if (!(w = bh_fopen(tmp, "wb"))) die("cannot write %s", tmp);
	while (n) {
		size_t m = n < 4096 ? (size_t)n : 4096, i;
		for (k = 0; k < 4; k++) if (fread(in[k], 2 * (size_t)ch[k], m, r[k]) != m) die("%s ends early", f[k]);
		for (i = 0; i < m; i++) { short *q = o + 6 * i; q[0] = a[2 * i]; q[1] = a[2 * i + 1]; q[2] = b[i]; q[3] = c[i]; q[4] = d[2 * i]; q[5] = d[2 * i + 1]; }
		if (fwrite(o, 12, m, w) != m) die("cannot write %s (is the disk full?)", tmp);
		n -= m;
	}
	for (k = 0; k < 4; k++) { fclose(r[k]); file_delete(f[k]); }
	if (fclose(w) || !file_rename(tmp, f[0])) die("cannot write %s (is the disk full?)", f[0]);
}

/* one stream (at off) to out */
static int convert_stream(const char *in, u64 off, const char *out) {
	FileHead fh;
	unsigned b, t[16];
	TrackHead th[16];
	char tmpv[PATHN + 32], tmpa[16][PATHN + 32], tmpo[PATHN + 32];
	unsigned k, f, n, w, h, fsz, oh, ntr = 0, sets, buf;
	unsigned long long samples[16], least;
	double t0 = now();
	if (!file_head(in, off, &fh)) return 0;
	load_bink(in);
	b = open_movie(in, off, &fh);
	w = fh.w; h = fh.h;
	fsz = w * h * 4;
	oh = h == 736 ? 720 : h & ~1u;
	n = opt_frames > 0 && (unsigned)opt_frames < fh.frames ? (unsigned)opt_frames : fh.frames;
	snprintf(tmpv, sizeof tmpv, "%s.video.tmp.mp4", out);
	snprintf(tmpo, sizeof tmpo, "%s.tmp.mp4", out);
	delete_temps(out); /* (a conversion that was stopped) */
	snprintf(cur_out, sizeof cur_out, "%s", out);
	for (k = 0; k < fh.ntracks; k++) {
		t[ntr] = bh_call("_BinkOpenTrack@8", 2, b, k);
		if (!t[ntr]) { fprintf(stderr, "bink2mp4: %s: track %u does not open (%s), skipped\n", in, k, bink_error()); continue; }
		th[ntr] = *(const TrackHead *)bh_ptr(t[ntr]);
		if (th[ntr].Bits != 16 || th[ntr].MaxSize > SNDN || !th[ntr].Channels) die("%s: a track is not 16-bit", in);
		snprintf(tmpa[ntr], sizeof tmpa[0], "%s.track%u.tmp.pcm", out, k);
		cur_pcm[ntr] = bh_fopen(tmpa[ntr], "wb");
		if (!cur_pcm[ntr]) die("cannot write %s", tmpa[ntr]);
		samples[ntr] = 0;
		ntr++;
	}
	printf("%s: %ux%u (out %ux%u), %u frames at %.3f fps, %u audio tracks -> %s\n", in, w, h, w, oh, n, (double)fh.num / fh.den, ntr, out);
	arg_new();
	adds("-hide_banner -loglevel error -y -f rawvideo -pix_fmt bgr0 -s"); addf("%ux%u", w, h); add("-framerate"); addf("%u/%u", fh.num, fh.den); adds("-i pipe:0");
	if (opt_threads > 0) { add("-filter_threads"); addf("%d", opt_threads); add("-threads"); addf("%d", opt_threads); }
	add("-vf"); addf("crop=%u:%u:0:0,scale=out_color_matrix=bt601:out_range=tv", w, oh);
	adds("-c:v libx264 -preset"); add(opt_preset); add("-crf"); addf("%d", opt_crf);
	adds("-pix_fmt yuv420p -colorspace smpte170m -color_primaries smpte170m -color_trc smpte170m -color_range tv"); add(tmpv);
	if (!child_start(&cur_ff, arg, 1)) die("cannot run %s", opt_ffmpeg);
	cur_ff_on = 1;
	if (!(buf = bh_alloc(fsz + 64))) die("not enough memory");
	for (f = 0; f < n; f++) {
		bh_call("_BinkDoFrame@4", 1, b);
		bh_call("_BinkCopyToBuffer@28", 7, b, buf, w * 4, h, 0u, 0u, BINKSURFACE32 | BINKCOPYALL);
		if (fwrite(bh_ptr(buf), 1, fsz, cur_ff.in) != fsz) die("%s: ffmpeg stopped taking frames", in);
		for (k = 0; k < ntr; k++) {
			unsigned got = bh_call("_BinkGetTrackData@8", 2, t[k], snd);
			if (fwrite(bh_ptr(snd), 1, got, cur_pcm[k]) != got) die("cannot write %s (is the disk full?)", tmpa[k]);
			samples[k] += got / (2 * th[k].Channels);
		}
		if (f + 1 < n) bh_call("_BinkNextFrame@4", 1, b);
		if ((f + 1) % 300 == 0) fprintf(stderr, "\r  frame %u / %u (%.1f fps)", f + 1, n, (f + 1) / (now() - t0 + 0.001));
	}
	fprintf(stderr, "\r");
	cur_ff_on = 0;
	if (child_end(&cur_ff) != 0) die("%s: the video encode failed", in);
	for (k = 0; k < ntr; k++) bh_call("_BinkCloseTrack@4", 1, t[k]);
	bh_call("_BinkClose@4", 1, b);
	bh_free(buf);
	for (k = 0; k < ntr; k++) {
		if (fclose(cur_pcm[k])) { cur_pcm[k] = 0; die("cannot write %s (is the disk full?)", tmpa[k]); }
		cur_pcm[k] = 0;
		printf("  track %u: %u ch, %.2f s of audio (video %.2f s)\n", k, th[k].Channels, (double)samples[k] / th[k].Frequency,
		       (double)n * fh.den / fh.num);
	}
	/* every track as long as the shortest one: Bink can hand one track a sample more (z004_us: the stereo ones 3565155, the mono ones 3565154) */
	for (least = ~0ull, k = 0; k < ntr; k++) if (samples[k] < least) least = samples[k];
	for (k = 0; k < ntr; k++) if (samples[k] > least && !file_cut(tmpa[k], least * 2 * th[k].Channels)) die("%s: cannot cut a track to the others' length", in);
	/* the mux: the video as encoded; the tracks joined (FF13's 2+1+1+2 channels: 5.1) to AAC */
	{
		for (sets = ntr >= 4 && ntr % 4 == 0 ? ntr / 4 : 0, k = 0; k < sets * 4; k += 4)
			if (th[k].Channels != 2 || th[k + 1].Channels != 1 || th[k + 2].Channels != 1 || th[k + 3].Channels != 2) sets = 0;
		for (k = 0; k < sets; k++) join51(tmpa + 4 * k, least);
		arg_new(); adds("-hide_banner -loglevel error -y -i"); add(tmpv);
		for (k = 0; k < ntr; k += sets ? 4 : 1) { adds("-f s16le -ar"); addf("%u", th[k].Frequency); add("-ac"); addf("%u", sets ? 6 : th[k].Channels); add("-i"); add(tmpa[k]); }
		adds("-map 0:v");
		for (k = 0; k < (sets ? sets : ntr); k++) { add("-map"); addf("%u:a", k + 1); } /* (each set of four: 5.1, an AAC track of its own) */
		if (ntr) adds(sets ? "-c:a aac -b:a 384k" : "-c:a aac -b:a 192k");
		if (opt_threads > 0) { add("-threads"); addf("%d", opt_threads); }
		adds("-c:v copy -movflags +faststart"); add(tmpo);
		if (!child_start(&cur_ff, arg, 0) || child_end(&cur_ff) != 0) die("%s: the mux failed", in);
	}
	file_delete(tmpv);
	for (k = 0; k < ntr; k++) file_delete(tmpa[k]);
	if (!file_rename(tmpo, out)) die("cannot rename to %s", out);
	cur_out[0] = 0;
	printf("  done in %.0f s\n", now() - t0);
	return 1;
}
/* every stream of in that has no MP4 yet (out: the first one's; stream_out): the number converted, -1 if none is a movie */
static int convert(const char *in, const char *out) {
	u64 offs[MAXSTREAMS];
	int ns = streams(in, offs, MAXSTREAMS), i, done = 0;
	char o[PATHN];
	if (!ns) return -1;
	for (i = 0; i < ns; i++) {
		stream_out(out, offs[i], o);
		if (file_exists(o)) continue;
		if (ns > 1) printf("%s: stream %d of %d (at %llu)\n", in, i + 1, ns, offs[i]);
		if (convert_stream(in, offs[i], o)) done++;
	}
	return done;
}

static int by_name(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
static int cmd_all(const char *dir, const char *outdir) {
	static char *name[4096], in[PATHN], out[PATHN];
	int nn = 0, k, done = 0, skipped = 0, none = 0;
#ifdef _WIN32
	WIN32_FIND_DATAW fd;
	HANDLE fh;
	snprintf(in, sizeof in, "%s\\*", dir);
	fh = FindFirstFileW(wide(in), &fd);
	if (fh != INVALID_HANDLE_VALUE) {
		do { char u[1024]; if (nn < 4096 && WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, u, sizeof u, 0, 0) && ends(u, ".wmp")) name[nn++] = _strdup(u); } while (FindNextFileW(fh, &fd));
		FindClose(fh);
	}
#else
	DIR *d = opendir(dir);
	struct dirent *e;
	if (d) { while ((e = readdir(d)) != 0) if (nn < 4096 && ends(e->d_name, ".wmp")) name[nn++] = strdup(e->d_name); closedir(d); }
#endif
	if (!nn) die("no .wmp files in %s", dir);
	qsort(name, (size_t)nn, sizeof *name, by_name);
	dir_make(outdir);
	for (k = 0; k < nn; k++) {
		int r;
		snprintf(in, sizeof in, "%s/%s", dir, name[k]);
		snprintf(out, sizeof out, "%s/%.*s.mp4", outdir, (int)strlen(name[k]) - 4, name[k]);
		r = convert(in, out);
		if (r < 0) none++;
		else if (!r) skipped++;
		else done += r;
	}
	printf("bink2mp4: %d streams converted, %d movies already there, %d stubs (no movie)\n", done, skipped, none);
	return 0;
}

/* the streams a list names (IN<tab>OFFSET<tab>OUT a line), those not converted yet */
static int cmd_list(const char *list) {
	FILE *l = bh_fopen(list, "r");
	static char line[2 * PATHN + 64];
	int done = 0, skipped = 0;
	if (!l) die("cannot open %s", list);
	while (fgets(line, sizeof line, l)) {
		char *in = line, *o, *out, *e;
		u64 off;
		if ((e = strpbrk(line, "\r\n")) != 0) *e = 0;
		if (!(o = strchr(in, '\t'))) continue;
		*o++ = 0;
		if (!(out = strchr(o, '\t'))) continue;
		*out++ = 0;
		off = strtoull(o, 0, 10);
		if (file_exists(out)) { skipped++; continue; }
		if (convert_stream(in, off, out)) done++;
		else fprintf(stderr, "bink2mp4: %s: no movie at %llu\n", in, off);
	}
	fclose(l);
	printf("bink2mp4: %d streams converted, %d already there\n", done, skipped);
	return 0;
}

int main(int argc, char **argv) {
	int i = 1;
	setvbuf(stderr, 0, _IONBF, 0);
#ifdef _WIN32
	{ /* (the arguments as UTF-8, whatever the system's code page) */
		int n, k;
		wchar_t **w = CommandLineToArgvW(GetCommandLineW(), &n);
		char **u = (char **)calloc((size_t)n + 1, sizeof *u);
		for (k = 0; w && u && k < n; k++) { u[k] = (char *)malloc(PATHN); WideCharToMultiByte(CP_UTF8, 0, w[k], -1, u[k], PATHN, 0, 0); }
		if (w && u) { argc = n; argv = u; }
	}
#else
	signal(SIGPIPE, SIG_IGN); /* (FFmpeg gone: the write fails, and is told) */
#endif
	setvbuf(stdout, 0, _IONBF, 0);
	for (; i < argc && !strncmp(argv[i], "--", 2); i += 2) {
		if (i + 1 >= argc) die("%s needs a value", argv[i]);
		if (!strcmp(argv[i], "--dll")) opt_dll = argv[i + 1];
		else if (!strcmp(argv[i], "--ffmpeg")) opt_ffmpeg = argv[i + 1];
		else if (!strcmp(argv[i], "--preset")) opt_preset = argv[i + 1];
		else if (!strcmp(argv[i], "--crf")) opt_crf = atoi(argv[i + 1]);
		else if (!strcmp(argv[i], "--frames")) opt_frames = atoi(argv[i + 1]);
		else if (!strcmp(argv[i], "--threads")) opt_threads = atoi(argv[i + 1]);
		else if (!strcmp(argv[i], "--stream")) opt_stream = atoi(argv[i + 1]);
		else die("unknown option %s", argv[i]);
	}
	if (i + 1 < argc && !strcmp(argv[i], "probe")) return cmd_probe(argv[i + 1]);
	if (i + 2 < argc && !strcmp(argv[i], "convert")) return convert(argv[i + 1], argv[i + 2]) >= 0 ? 0 : 1;
	if (i + 2 < argc && !strcmp(argv[i], "all")) return cmd_all(argv[i + 1], argv[i + 2]);
	if (i + 1 < argc && !strcmp(argv[i], "list")) return cmd_list(argv[i + 1]);
	fprintf(stderr, "usage: bink2mp4 [options] (probe FILE.wmp | convert FILE.wmp OUT.mp4 | all MOVIEDIR OUTDIR | list LIST.txt)\n");
	return 2;
}
