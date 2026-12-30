/* xrc_rlach.c - RecompLauncher's achievements ("Recomp Achievements", github.com/elripalda/RecompAchievements
 * docs/SPEC.md, version 1), the game's own Steam achievements reported to RecompLauncher when it started the game.
 *
 * RecompLauncher starts a game with RL_SESSION set: a named pipe (\\.\pipe\RecompLauncher-<session>) on Windows, a
 * Unix socket's path on Linux and macOS, "tcp:<port>:<key>" on Android (127.0.0.1, the key the first line). Both sides
 * send one JSON object per line. Here (written from the spec, as its LICENSE allows; not its library):
 *   - "hello" on each connection (sdk 1, console "pc", memory false, game: the launcher's id of this port);
 *   - an "event" for each achievement the game unlocks, named as on Steam (ACV_EVENT_00 ..., LR's ACH_LEVEL_0 ...):
 *     the list RecompLauncher hosts for the port ("source": "events") has the same names, the conditions are the
 *     game's own -- the same calls that unlock it on Steam (host_steam.c host_steam_unlock: sgw.dll's [1](n) for
 *     XIII / XIII-2, steam_api's SetAchievement(name) for LR) -- each sent once a session;
 *   - "progress" for LR's IndicateAchievementProgress (its id: the list's, the Steam list's order);
 *   - "casual" when Boosters are on (XRC_BOOST: those unlocks cannot be Ranked);
 *   - "save_loaded" when the game loads a save (2026-12-10, the spec's 12-07 addition): unlocks in a burst right after
 *     it are kept but not Ranked -- what the save already had (the games tell Steam an achievement again when a save's
 *     state brings it), or someone else's save. Seen by the file layer: a save file's body read (64 KB and more at once:
 *     XIII's 300080 bytes after its 520-byte header, XIII-2's after its 528 -- their load screens read only headers --
 *     LR's whole lrff13-NN.dat through Steam's remote storage), xrc_rlach_file_read.
 * What the launcher sends ("list", "quiet" -- the toast is the launcher's) is read and logged. A connection lost is
 * looked for again every 2 s, and a new one starts with "hello" again; events not sent yet wait (oldest first).
 * Nothing at all without RL_SESSION. All of it on a thread of its own: the game never waits for the launcher.
 * XRC_RLACH_TEST=<name>[,<name>...] (tools builds): those events sent as the session starts (a test of the channel). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#endif
#include "xrc_rt.h"
#include "xrc_env.h"
#include "xrc_rlach.h"
#if __has_include("xrc_game.h")
#include "xrc_game.h"
#endif
#ifndef XRC_GAME_FF13
#define XRC_GAME_FF13 1 /* (WhiteRecomp has no xrc_game.h) */
#endif

/* the achievements in the game's own numbering (XIII / XIII-2: sgw.dll's table, n 1..; LR: the Steam list's order),
 * the RecompLauncher list's ids being the same numbers */
#if defined(XRC_GAME_LR) && XRC_GAME_LR
#define RL_GAME "weissrecomp"
static const char *const rl_names[] = {0,
	"ACH_LEVEL_0", "ACH_LEVEL_1", "ACH_LEVEL_2", "ACH_LEVEL_3", "ACH_LEVEL_4", "ACH_LEVEL_5", "ACH_LEVEL_6", "ACH_LEVEL_7",
	"ACH_LEVEL_8", "ACH_LEVEL_9", "ACH_LEVEL_10", "ACH_LEVEL_11", "ACH_LEVEL_12", "ACH_LEVEL_13", "ACH_LEVEL_14",
	"ACH_LEVEL_15", "ACH_LEVEL_16", "ACH_LEVEL_17", "ACH_MENU_0", "ACH_MENU_1", "ACH_MENU_2", "ACH_MENU_3", "ACH_MENU_4",
	"ACH_MENU_5", "ACH_MENU_6", "ACH_MENU_7", "ACH_MENU_8", "ACH_MENU_9", "ACH_MENU_10", "ACH_MENU_11", "ACH_MENU_12",
	"ACH_BATTLE_0", "ACH_BATTLE_1", "ACH_BATTLE_2", "ACH_BATTLE_3", "ACH_BATTLE_4", "ACH_BATTLE_5", "ACH_BATTLE_6",
	"ACH_BATTLE_8", "ACH_BATTLE_9", "ACH_BATTLE_10", "ACH_BATTLE_11"};
#elif XRC_GAME_FF13
#define RL_GAME "whiterecomp"
static const char *const rl_names[] = {0,
	"ACV_EVENT_00", "ACV_EVENT_01", "ACV_EVENT_02", "ACV_EVENT_03", "ACV_EVENT_04", "ACV_EVENT_05", "ACV_EVENT_06",
	"ACV_EVENT_07", "ACV_EVENT_08", "ACV_EVENT_09", "ACV_EVENT_10", "ACV_EVENT_11", "ACV_EVENT_12", "ACV_FIELD_00",
	"ACV_FIELD_02", "ACV_FIELD_03", "ACV_FIELD_04", "ACV_FIELD_05", "ACV_FIELD_06", "ACV_FIELD_07", "ACV_FIELD_08",
	"ACV_FIELD_09", "ACV_FIELD_10", "ACV_BATTLE_00", "ACV_BATTLE_01", "ACV_BATTLE_02", "ACV_BATTLE_03", "ACV_BATTLE_04",
	"ACV_BATTLE_05", "ACV_BATTLE_06", "ACV_BATTLE_07", "ACV_BATTLE_08", "ACV_BATTLE_09", "ACV_BATTLE_10", "ACV_BATTLE_11"};
#else
#define RL_GAME "albarecomp"
static const char *const rl_names[] = {0,
	"ACV_EVENT_00", "ACV_EVENT_01", "ACV_EVENT_02", "ACV_EVENT_03", "ACV_EVENT_04", "ACV_EVENT_05", "ACV_EVENT_06",
	"ACV_EVENT_07", "ACV_EVENT_08", "ACV_EVENT_09", "ACV_FIELD_00", "ACV_FIELD_01", "ACV_FIELD_02", "ACV_FIELD_03",
	"ACV_FIELD_04", "ACV_FIELD_05", "ACV_BATTLE_00", "ACV_BATTLE_01", "ACV_BATTLE_02", "ACV_BATTLE_03", "ACV_BATTLE_04",
	"ACV_BATTLE_05", "ACV_BATTLE_06", "ACV_BATTLE_07", "ACV_BATTLE_08", "ACV_BATTLE_09", "ACV_BATTLE_10", "ACV_BATTLE_11",
	"ACV_BATTLE_12", "ACV_BATTLE_13", "ACV_BATTLE_14"};
#endif
#define RL_N ((int)(sizeof rl_names / sizeof rl_names[0]))

const char *xrc_rlach_name(unsigned n) { return n > 0 && n < (unsigned)RL_N ? rl_names[n] : 0; }
static int rl_id(const char *name) {
	int k;
	for (k = 1; k < RL_N; k++)
		if (strcmp(rl_names[k], name) == 0) return k;
	return 0;
}

/* ---- the queue: lines to send, oldest first (the live-only ones -- progress -- dropped while there is no connection) */
#define Q_MAX 128
static char *q[Q_MAX];
static int q_n, q_live[Q_MAX];
static volatile int rl_on = -1; /* (-1: not looked at yet; 0: no RL_SESSION; 1: on) */
static volatile int rl_up;      /* (connected) */
static unsigned rl_frame;
static unsigned char sent[RL_N]; /* (each achievement's event once a session) */
static char session[512];
#ifdef _WIN32
static CRITICAL_SECTION q_cs;
static HANDLE q_ev;
#define Q_LOCK() EnterCriticalSection(&q_cs)
#define Q_UNLOCK() LeaveCriticalSection(&q_cs)
#else
static pthread_mutex_t q_mx = PTHREAD_MUTEX_INITIALIZER;
#define Q_LOCK() pthread_mutex_lock(&q_mx)
#define Q_UNLOCK() pthread_mutex_unlock(&q_mx)
#endif

static void q_push(const char *line, int live) {
	char *s;
	Q_LOCK();
	if (live && !rl_up) { Q_UNLOCK(); return; }
	if (q_n == Q_MAX) { /* (full: the oldest live line goes, else the newest is not kept -- never q[0]: the thread may be
	                     * writing it, outside the lock, part of it sent already) */
		int k;
		for (k = 1; k < q_n && !q_live[k]; k++) {}
		if (k == q_n) { Q_UNLOCK(); xrc_log("xrc: rlach: queue full, dropped %s", line); return; }
		free(q[k]);
		memmove(q + k, q + k + 1, (size_t)(q_n - k - 1) * sizeof *q);
		memmove(q_live + k, q_live + k + 1, (size_t)(q_n - k - 1) * sizeof *q_live);
		q_n--;
	}
	if ((s = (char *)malloc(strlen(line) + 1)) != 0) { strcpy(s, line); q[q_n] = s; q_live[q_n] = live; q_n++; }
	Q_UNLOCK();
#ifdef _WIN32
	if (q_ev) SetEvent(q_ev);
#endif
}
/* a JSON string's characters (names and reasons here are plain ASCII; quotes and backslashes escaped anyway) */
static void jstr(char *out, size_t n, const char *s) {
	size_t o = 0;
	for (; *s && o + 3 < n; s++) {
		if (*s == '"' || *s == '\\') out[o++] = '\\';
		out[o++] = (unsigned char)*s < 0x20 ? ' ' : *s;
	}
	out[o] = 0;
}

/* ---- the connection */
#ifdef _WIN32
typedef HANDLE Conn;
#define NO_CONN INVALID_HANDLE_VALUE
static Conn c_open(void) {
	char path[600];
	HANDLE h;
	int k;
	if (strncmp(session, "\\\\.\\pipe\\", 9) == 0) snprintf(path, sizeof path, "%s", session);
	else snprintf(path, sizeof path, "\\\\.\\pipe\\%s", session);
	for (k = 0; k < 4; k++) { /* (the launcher keeps a spare instance ready: busy for a moment while it swaps) */
		h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
		if (h != INVALID_HANDLE_VALUE || GetLastError() != ERROR_PIPE_BUSY) break;
		if (!WaitNamedPipeA(path, 1000)) break;
	}
	/* (writes that never wait -- as the spec's library: a launcher slow to read, or one writing to us while we write to it,
	 * never stalls the thread, which reads between writes) */
	if (h != INVALID_HANDLE_VALUE) { DWORD m = PIPE_READMODE_BYTE | PIPE_NOWAIT; SetNamedPipeHandleState(h, &m, NULL, NULL); }
	return h;
}
/* as much of p as the pipe takes now: bytes written (0: no room), -1 closed */
static int c_write(Conn c, const char *p, size_t n) {
	DWORD w = 0;
	if (!WriteFile(c, p, (DWORD)n, &w, NULL)) return -1;
	return (int)w;
}
/* what there is to read, without waiting: >0 bytes, 0 none, -1 closed */
static int c_read(Conn c, char *b, int n) {
	DWORD av = 0, r = 0;
	if (!PeekNamedPipe(c, NULL, 0, NULL, &av, NULL)) return -1;
	if (!av) return 0;
	if (!ReadFile(c, b, av < (DWORD)n ? av : (DWORD)n, &r, NULL)) return -1;
	return (int)r;
}
static void c_close(Conn c) { CloseHandle(c); }
static void nap(int ms) { if (q_ev) WaitForSingleObject(q_ev, (DWORD)ms); else Sleep((DWORD)ms); }
#else
typedef int Conn;
#define NO_CONN (-1)
static Conn c_open_(void);
static Conn c_nosig(Conn fd);
static Conn c_open(void) { /* (non-blocking: writes never wait -- see the Windows c_open) */
	Conn fd = c_nosig(c_open_());
	if (fd != NO_CONN) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
	return fd;
}
static Conn c_open_(void) {
	int fd;
	if (strncmp(session, "tcp:", 4) == 0) { /* (Android: tcp:<port>:<key> -- 127.0.0.1, the key the first line) */
		struct sockaddr_in sa;
		const char *key = strchr(session + 4, ':');
		if (!key) return NO_CONN;
		fd = socket(AF_INET, SOCK_STREAM, 0);
		if (fd < 0) return NO_CONN;
		memset(&sa, 0, sizeof sa);
		sa.sin_family = AF_INET;
		sa.sin_port = htons((unsigned short)atoi(session + 4));
		sa.sin_addr.s_addr = htonl(0x7f000001u);
		if (connect(fd, (struct sockaddr *)&sa, sizeof sa) != 0) { close(fd); return NO_CONN; }
		{
			char l[300];
			int n = snprintf(l, sizeof l, "%s\n", key + 1);
			if (n <= 0 || n >= (int)sizeof l || send(fd, l, (size_t)n, 0) != n) { close(fd); return NO_CONN; }
		}
		return fd;
	} else {
		struct sockaddr_un sa;
		if (strlen(session) >= sizeof sa.sun_path) return NO_CONN;
		fd = socket(AF_UNIX, SOCK_STREAM, 0);
		if (fd < 0) return NO_CONN;
		memset(&sa, 0, sizeof sa);
		sa.sun_family = AF_UNIX;
		strcpy(sa.sun_path, session);
		if (connect(fd, (struct sockaddr *)&sa, sizeof sa) != 0) { close(fd); return NO_CONN; }
		return fd;
	}
}
static Conn c_nosig(Conn fd) { /* (macOS has no MSG_NOSIGNAL: a send to a closed socket would end the game with SIGPIPE) */
#ifdef SO_NOSIGPIPE
	int one = 1;
	if (fd != NO_CONN) setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
	return fd;
}
static int c_write(Conn c, const char *p, size_t n) {
	for (;;) {
#ifdef MSG_NOSIGNAL
		ssize_t w = send(c, p, n, MSG_NOSIGNAL);
#else
		ssize_t w = send(c, p, n, 0);
#endif
		if (w >= 0) return (int)w;
		if (errno == EINTR) continue;
		return errno == EAGAIN || errno == EWOULDBLOCK ? 0 : -1;
	}
}
static int c_read(Conn c, char *b, int n) {
	struct pollfd pf;
	ssize_t r;
	pf.fd = c; pf.events = POLLIN; pf.revents = 0;
	if (poll(&pf, 1, 0) <= 0) return 0;
	r = recv(c, b, (size_t)n, 0);
	return r > 0 ? (int)r : -1;
}
static void c_close(Conn c) { close(c); }
static void nap(int ms) { struct timespec ts; ts.tv_sec = ms / 1000; ts.tv_nsec = (long)(ms % 1000) * 1000000L; nanosleep(&ts, 0); }
#endif

static void got_line(const char *l) {
	const char *t = strstr(l, "\"t\"");
	char ty[24] = "";
	if (t) sscanf(t, "\"t\"%*[ :]\"%23[^\"]", ty);
	if (!strcmp(ty, "list")) xrc_log("xrc: rlach: the launcher sent the list (achievements on for this session)\n");
	else if (!strcmp(ty, "quiet")) xrc_log("xrc: rlach: the launcher shows the pop-ups\n");
	else if (ty[0]) xrc_log("xrc: rlach: the launcher sent \"%s\" (not used here)\n", ty);
}
/* (first in the queue: each connection starts with it) */
static void hello(void) {
	char l[256], *s;
	snprintf(l, sizeof l, "{\"t\":\"hello\",\"sdk\":1,\"console\":\"pc\",\"memory\":false,\"game\":\"%s\"}\n", RL_GAME);
	if (!(s = (char *)malloc(strlen(l) + 1))) return;
	strcpy(s, l);
	Q_LOCK();
	if (q_n == Q_MAX) free(q[--q_n]);
	memmove(q + 1, q, (size_t)q_n * sizeof *q);
	memmove(q_live + 1, q_live, (size_t)q_n * sizeof *q_live);
	q[0] = s;
	q_live[0] = 0;
	q_n++;
	Q_UNLOCK();
}
static void drop_live(void) {
	int k, j = 0;
	Q_LOCK();
	for (k = 0; k < q_n; k++) { if (q_live[k]) free(q[k]); else { q[j] = q[k]; q_live[j] = q_live[k]; j++; } }
	q_n = j;
	Q_UNLOCK();
}
#ifdef _WIN32
static DWORD WINAPI rl_thread(LPVOID arg)
#else
static void *rl_thread(void *arg)
#endif
{
	Conn c = NO_CONN;
	char rb[4096], line[8192];
	size_t ll = 0, off = 0; /* (off: how much of the queue's first line is sent) */
	int said_no = 0;
	(void)arg;
	for (;;) {
		if (c == NO_CONN) {
			if ((c = c_open()) == NO_CONN) {
				if (!said_no) { said_no = 1; xrc_log("xrc: rlach: cannot reach RecompLauncher (%s): tried again every 2 s\n", session); }
				nap(2000);
				continue;
			}
			said_no = 0;
			ll = 0;
			off = 0; /* (a line cut off mid-way goes again whole) */
			hello();
			rl_up = 1;
			xrc_log("xrc: rlach: connected to RecompLauncher (%s)\n", session);
		}
		for (;;) { /* (the queue, oldest first, as much as the launcher takes now) */
			char *s;
			size_t len;
			int w;
			Q_LOCK();
			s = q_n ? q[0] : 0;
			Q_UNLOCK();
			if (!s) break;
			len = strlen(s);
			if ((w = c_write(c, s + off, len - off)) < 0) goto lost;
			if (!w) break; /* (no room: read, then again) */
			if ((off += (size_t)w) < len) continue;
			off = 0;
			Q_LOCK();
			free(q[0]);
			memmove(q, q + 1, (size_t)(q_n - 1) * sizeof *q);
			memmove(q_live, q_live + 1, (size_t)(q_n - 1) * sizeof *q_live);
			q_n--;
			Q_UNLOCK();
		}
		for (;;) {
			int n = c_read(c, rb, (int)sizeof rb), k;
			if (n == 0) break;
			if (n < 0) goto lost;
			for (k = 0; k < n; k++) {
				if (rb[k] == '\n') { line[ll] = 0; got_line(line); ll = 0; } else if (ll < sizeof line - 1) line[ll++] = rb[k];
			}
		}
		{
			int pending;
			Q_LOCK();
			pending = q_n;
			Q_UNLOCK();
			nap(pending ? 10 : 100); /* (a closed pipe or socket shows in the read above, or the next write) */
		}
		continue;
	lost:
		c_close(c);
		c = NO_CONN;
		rl_up = 0;
		off = 0;
		drop_live();
		xrc_log("xrc: rlach: the connection to RecompLauncher closed: looked for again\n");
		nap(2000);
	}
	return 0;
}

static void rl_init(void) {
	const char *s = xrc_getenv("RL_SESSION");
	if (rl_on >= 0) return;
	if (!s || !*s || strlen(s) >= sizeof session) { rl_on = 0; return; }
	snprintf(session, sizeof session, "%s", s);
#ifdef _WIN32
	InitializeCriticalSection(&q_cs);
	q_ev = CreateEventA(NULL, FALSE, FALSE, NULL);
	{
		HANDLE th = CreateThread(NULL, 0, rl_thread, NULL, 0, NULL);
		if (!th) { rl_on = 0; xrc_log("xrc: rlach: no thread: achievements not sent to RecompLauncher\n"); return; }
		CloseHandle(th);
	}
#else
	{
		pthread_t th;
		if (pthread_create(&th, NULL, rl_thread, NULL) != 0) { rl_on = 0; xrc_log("xrc: rlach: no thread: achievements not sent to RecompLauncher\n"); return; }
		pthread_detach(th);
	}
#endif
	rl_on = 1;
	xrc_log("xrc: rlach: RecompLauncher session %s (game %s, %d achievements)\n", session, RL_GAME, RL_N - 1);
	{ /* (Boosters on: those unlocks cannot be Ranked) */
		const char *b = xrc_getenv("XRC_BOOST");
		if (b && *b == '1') q_push("{\"t\":\"casual\",\"reason\":\"Boosters\"}\n", 0);
	}
#ifndef XRC_NO_TOOLS
	{ /* XRC_RLACH_TEST=name[,name...]: those events now (the channel's test) */
		const char *t = xrc_getenv("XRC_RLACH_TEST");
		char buf[512], *p, *e;
		if (t && *t) {
			snprintf(buf, sizeof buf, "%s", t);
			for (p = buf; p && *p; p = e) {
				if ((e = strchr(p, ',')) != 0) *e++ = 0;
				rl_on = 1; /* (xrc_rlach_event would init again) */
				xrc_rlach_event(p);
			}
		}
	}
#endif
}

void xrc_rlach_frame(void) {
	if (rl_on < 0) rl_init();
	rl_frame++;
}
void xrc_rlach_event(const char *name) {
	char l[256], nm[96];
	int id;
	if (rl_on < 0) rl_init();
	if (!rl_on || !name || !*name) return;
	id = rl_id(name);
	if (id) {
		Q_LOCK();
		if (sent[id]) { Q_UNLOCK(); return; }
		sent[id] = 1;
		Q_UNLOCK();
	}
	jstr(nm, sizeof nm, name);
	snprintf(l, sizeof l, "{\"t\":\"event\",\"name\":\"%s\",\"frame\":%u}\n", nm, rl_frame);
	q_push(l, 0);
	xrc_log("xrc: rlach: achievement %s%s\n", name, id ? "" : " (not in this game's list)");
}
/* a save loaded: "save_loaded" (reads close together, within 2 s -- a load menu reading several -- one) */
void xrc_rlach_save_loaded(void) {
	static unsigned last;
	static int any;
	char l[64];
	int skip;
	if (rl_on <= 0) return; /* (no session; before the first frame: nothing to tell yet -- rl_init is the main thread's) */
	Q_LOCK();
	skip = any && rl_frame - last < 120u;
	any = 1;
	last = rl_frame;
	Q_UNLOCK();
	if (skip) return;
	snprintf(l, sizeof l, "{\"t\":\"save_loaded\",\"frame\":%u}\n", rl_frame);
	q_push(l, 0);
	xrc_log("xrc: rlach: a save loaded\n");
}
/* the file layer's reads (hle_kernel32_io.c ReadFile; LR's remote storage FileRead): a save's body read -- n bytes at once
 * from a <...ff13...>.dat (ff13-NN.dat, ff13_2-NN.dat, lrff13-NN.dat) -- is a save loaded */
void xrc_rlach_file_read(const char *path, unsigned long long n) {
	const char *b, *b2;
	size_t k;
	if (rl_on <= 0 || n < 0x10000u || !path) return;
	b = strrchr(path, '/'); b2 = strrchr(path, '\\');
	if (b2 > b) b = b2;
	b = b ? b + 1 : path;
	k = strlen(b);
	if (k < 5 || (strcmp(b + k - 4, ".dat") && strcmp(b + k - 4, ".DAT")) || !strstr(b, "ff13")) return;
	xrc_rlach_save_loaded();
}
void xrc_rlach_unlock(unsigned n) {
#if defined(XRC_GAME_LR) && XRC_GAME_LR
	(void)n; /* (LR unlocks by name: SetAchievement -- xrc_rlach_event) */
#else
	const char *name = xrc_rlach_name(n);
	if (name) xrc_rlach_event(name);
	else if (rl_on > 0) xrc_log("xrc: rlach: achievement number %u is not this game's\n", n);
#endif
}
void xrc_rlach_progress(const char *name, unsigned value, unsigned target) {
	char l[160];
	int id;
	if (rl_on < 0) rl_init();
	if (!rl_on || !name || !(id = rl_id(name)) || !target) return;
	snprintf(l, sizeof l, "{\"t\":\"progress\",\"id\":%d,\"value\":%u,\"target\":%u}\n", id, value, target);
	q_push(l, 1);
}
