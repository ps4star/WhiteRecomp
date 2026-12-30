/* host_discord.c - Discord's "Playing FINAL FANTASY XIII" (Rich Presence), as the original game gets.
 *
 * Discord recognises the original by its process name alone (ffxiiiimg.exe, in its list of games:
 * discord.com/api/applications/detectable, application 496757542479724554 "FINAL FANTASY XIII"); the port's process
 * is WhiteRecomp, which it never matches. So the game tells Discord itself, through Discord's local IPC (the
 * protocol of discord-rpc / the Game SDK): a named pipe \\.\pipe\discord-ipc-N on Windows, a Unix socket
 * discord-ipc-N elsewhere ($XDG_RUNTIME_DIR, $TMPDIR, /tmp; Flatpak and Snap Discord's own folders too). Frames:
 * u32 opcode, u32 length (little-endian), JSON. Opcode 0 the handshake {"v":1,"client_id":...}, 1 a command
 * (SET_ACTIVITY with our pid: Discord drops the activity when the process ends), 2 close, 3 ping -> 4 pong.
 *
 * The activity is the game's own application (its name and icon), with the time played since the start. A thread of
 * its own: it connects, keeps the connection open (reading Discord's replies, answering pings), and when there is no
 * Discord or it closes, tries again every 20 s -- Discord started after the game is seen. XRC_DISCORD=0: nothing.
 * Android: nothing (no Discord IPC there). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "xrc_rt.h"

#define DISCORD_APP "496757542479724554" /* FINAL FANTASY XIII (Discord's detectable games) */

#if defined(_WIN32) || ((defined(__linux__) || defined(__APPLE__)) && !defined(__ANDROID__) && !defined(XRC_IOS))

#ifdef _WIN32
#include <windows.h>
typedef HANDLE Conn;
#define NO_CONN INVALID_HANDLE_VALUE
static Conn dc_open(void) {
	char name[64];
	int i;
	for (i = 0; i < 10; i++) {
		HANDLE h;
		snprintf(name, sizeof name, "\\\\.\\pipe\\discord-ipc-%d", i);
		h = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, 0, OPEN_EXISTING, 0, 0);
		if (h != INVALID_HANDLE_VALUE) return h;
	}
	return NO_CONN;
}
static int dc_write(Conn c, const void *b, int n) {
	DWORD w;
	return WriteFile(c, b, (DWORD)n, &w, 0) && (int)w == n;
}
static int dc_read(Conn c, void *b, int n) { /* (all n bytes, or 0) */
	DWORD got;
	char *p = (char *)b;
	while (n > 0) {
		if (!ReadFile(c, p, (DWORD)n, &got, 0) || !got) return 0;
		p += got, n -= (int)got;
	}
	return 1;
}
static void dc_close(Conn c) { CloseHandle(c); }
static void dc_sleep(int s) { Sleep((DWORD)s * 1000); }
static unsigned long dc_pid(void) { return GetCurrentProcessId(); }
static DWORD WINAPI dc_thread(LPVOID a);
static void dc_spawn(void) { HANDLE t = CreateThread(0, 0, dc_thread, 0, 0, 0); if (t) CloseHandle(t); }
#define THREAD_RET DWORD WINAPI
#define THREAD_ARG LPVOID
#else
#include <errno.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
typedef int Conn;
#define NO_CONN (-1)
static Conn dc_open(void) {
	static const char *const sub[] = {"", "app/com.discordapp.Discord/", "snap.discord/", "app/dev.vencord.Vesktop/", ".flatpak/dev.vencord.Vesktop/xdg-run/"};
	const char *base[4];
	int nb = 0, b, s, i;
	if (xrc_getenv("XDG_RUNTIME_DIR")) base[nb++] = xrc_getenv("XDG_RUNTIME_DIR");
	if (xrc_getenv("TMPDIR")) base[nb++] = xrc_getenv("TMPDIR");
	if (xrc_getenv("TMP")) base[nb++] = xrc_getenv("TMP");
	base[nb++] = "/tmp";
	for (b = 0; b < nb; b++)
		for (s = 0; s < (int)(sizeof sub / sizeof sub[0]); s++)
			for (i = 0; i < 10; i++) {
				struct sockaddr_un a;
				const char *d = base[b];
				size_t l = strlen(d);
				int fd;
				memset(&a, 0, sizeof a);
				a.sun_family = AF_UNIX;
				if (snprintf(a.sun_path, sizeof a.sun_path, "%s%s%sdiscord-ipc-%d", d, l && d[l - 1] == '/' ? "" : "/", sub[s], i) >= (int)sizeof a.sun_path) continue;
				if ((fd = socket(AF_UNIX, SOCK_STREAM, 0)) < 0) return NO_CONN;
				if (connect(fd, (struct sockaddr *)&a, sizeof a) == 0) return fd;
				close(fd);
			}
	return NO_CONN;
}
static int dc_write(Conn c, const void *b, int n) {
	const char *p = (const char *)b;
	while (n > 0) {
#ifdef MSG_NOSIGNAL
		ssize_t w = send(c, p, (size_t)n, MSG_NOSIGNAL); /* (Discord gone: an error, not SIGPIPE) */
#else
		ssize_t w = write(c, p, (size_t)n);
#endif
		if (w <= 0) { if (w < 0 && errno == EINTR) continue; return 0; }
		p += w, n -= (int)w;
	}
	return 1;
}
static int dc_read(Conn c, void *b, int n) {
	char *p = (char *)b;
	while (n > 0) {
		ssize_t got = read(c, p, (size_t)n);
		if (got <= 0) { if (got < 0 && errno == EINTR) continue; return 0; }
		p += got, n -= (int)got;
	}
	return 1;
}
static void dc_close(Conn c) { close(c); }
static void dc_sleep(int s) { sleep((unsigned)s); }
static unsigned long dc_pid(void) { return (unsigned long)getpid(); }
static void *dc_thread(void *a);
static void dc_spawn(void) {
	pthread_t t;
	if (pthread_create(&t, 0, dc_thread, 0) == 0) pthread_detach(t);
}
#define THREAD_RET void *
#define THREAD_ARG void *
#endif

static int dc_send(Conn c, unsigned op, const char *json, int n) {
	unsigned char h[8];
	unsigned len = (unsigned)n;
	h[0] = op & 255, h[1] = (op >> 8) & 255, h[2] = (op >> 16) & 255, h[3] = op >> 24;
	h[4] = len & 255, h[5] = (len >> 8) & 255, h[6] = (len >> 16) & 255, h[7] = len >> 24;
	return dc_write(c, h, 8) && dc_write(c, json, n);
}
/* one frame from Discord: its opcode (-1: the connection is gone); the payload in buf (cut to cap - 1) */
static int dc_recv(Conn c, char *buf, int cap, int *len) {
	unsigned char h[8];
	unsigned n, k;
	char skip[256];
	if (!dc_read(c, h, 8)) return -1;
	n = h[4] | h[5] << 8 | h[6] << 16 | (unsigned)h[7] << 24;
	if (n > (1u << 24)) return -1;
	k = n < (unsigned)cap - 1 ? n : (unsigned)cap - 1;
	if (k && !dc_read(c, buf, (int)k)) return -1;
	buf[k] = 0;
	*len = (int)k;
	for (n -= k; n; ) { /* (the rest of a long one) */
		unsigned m = n < sizeof skip ? n : (unsigned)sizeof skip;
		if (!dc_read(c, skip, (int)m)) return -1;
		n -= m;
	}
	return (int)(h[0] | h[1] << 8 | h[2] << 16 | (unsigned)h[3] << 24);
}

static THREAD_RET dc_thread(THREAD_ARG a) {
	long long start = (long long)time(0);
	int said = 0;
	(void)a;
	for (;;) {
		char msg[512], in[4096] = "";
		int n, op, len = 0, ok = 0;
		Conn c = dc_open();
		if (c == NO_CONN) {
			if (!said) { xrc_log("xrc: discord: Discord is not running: looking again every 20 s\n"); said = 1; }
			dc_sleep(20);
			continue;
		}
		n = snprintf(msg, sizeof msg, "{\"v\":1,\"client_id\":\"%s\"}", DISCORD_APP);
		if (dc_send(c, 0, msg, n) && (op = dc_recv(c, in, sizeof in, &len)) == 1) { /* (READY) */
			n = snprintf(msg, sizeof msg,
			             "{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":%lu,\"activity\":{\"timestamps\":{\"start\":%lld},\"instance\":false}},\"nonce\":\"1\"}",
			             dc_pid(), start);
			ok = dc_send(c, 1, msg, n);
		}
		if (ok) {
			int answered = 0;
			said = 0;
			while ((op = dc_recv(c, in, sizeof in, &len)) >= 0) {
				if (op == 3) { if (!dc_send(c, 4, in, len)) break; } /* (ping) */
				else if (op == 2) break;                              /* (Discord closed it) */
				else if (op == 1 && strstr(in, "\"evt\":\"ERROR\"")) xrc_log("xrc: discord: refused: %.300s\n", in);
				else if (op == 1 && !answered && strstr(in, "SET_ACTIVITY")) { xrc_log("xrc: discord: showing \"Playing FINAL FANTASY XIII\"\n"); answered = 1; }
			}
			xrc_log("xrc: discord: the connection closed: looking again every 20 s\n");
		} else {
			xrc_log("xrc: discord: Discord did not accept the connection: %.300s\n", in);
		}
		dc_close(c);
		dc_sleep(20);
	}
	return 0;
}

void host_discord_start(void) {
	static int started;
	const char *e = xrc_getenv("XRC_DISCORD");
	if (started || (e && *e == '0')) return;
	started = 1;
	dc_spawn();
}

#else
void host_discord_start(void) {}
#endif
