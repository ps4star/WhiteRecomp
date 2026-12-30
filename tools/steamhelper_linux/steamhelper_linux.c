/* steamhelper_linux.c - Steam for the Linux ARM64 game: an x86-64 Linux program the game runs (host_steam.c, its
 * aarch64 part) through the x86 emulator the player's Steam itself runs under (FEX or Box64: Steam's steamclient.so is
 * x86-64 code, which an ARM64 process cannot load). It is the x86-64 Linux game's own Steam code -- host_steam.c,
 * compiled whole into it -- driven over pipes, as tools/steamhelper.exe is on Windows.
 *
 *   steamhelper_linux_x64 GAMEDIR REPLYFD
 *     GAMEDIR  the FINAL FANTASY XIII folder (sgw.dll's achievement names, the app ID from Steam's manifest)
 *     REPLYFD  the file descriptor the cloud replies go to (stdout may carry Steam's own messages)
 *   stdin: one request a line, as steamhelper.exe takes them:
 *     A <n>             unlock achievement n (1..35); no reply
 *     L                 the cloud's files:  "L <on> <count>\n", then "<size> <time> <name>\n" each
 *     R <size> <name>   read one:           "R <got>\n" and <got> bytes (-1: none)
 *     W <size> <name>   then <size> bytes:  "W <1|0>\n"
 *   stderr (and stdout): messages, put in the game's log. Ends when stdin closes (the game ended).
 *   Exit: 0, 3 (Steam is not running or cannot be reached: the game sees the pipe close). */
#include "glibc_compat.c" /* (first: its .symver binds the calls below) */
#include "../../runtime/host_steam.c"
/* (the runtime's environment cache, xrc_env.c: plain getenv here -- a helper reads a few variables once) */
const char *xrc_env_bind_(XrcEnvSlot **slot, const char *name) { (void)slot; return getenv(name); }
const char *xrc_getenv_str(const char *name) { return getenv(name); }
int xrc_setenv(const char *name, const char *value, int overwrite) { return setenv(name, value, overwrite); }
int xrc_unsetenv(const char *name) { return unsetenv(name); }
#include <stdarg.h>
#include <stdint.h>

static int rfd;
static int put(const void *b, size_t n) {
	const char *p = (const char *)b;
	while (n) {
		ssize_t w = write(rfd, p, n);
		if (w <= 0) return 0;
		p += w, n -= (size_t)w;
	}
	return 1;
}
static int putf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static int putf(const char *fmt, ...) {
	char l[600];
	va_list a;
	int k;
	va_start(a, fmt);
	k = vsnprintf(l, sizeof l, fmt, a);
	va_end(a);
	return k > 0 && put(l, (size_t)k < sizeof l ? (size_t)k : sizeof l - 1);
}
static int get(void *b, size_t n) { /* (stdin, exactly n bytes) */
	char *p = (char *)b;
	while (n) {
		ssize_t r = read(0, p, n);
		if (r <= 0) return 0;
		p += r, n -= (size_t)r;
	}
	return 1;
}
static int get_line(char *b, size_t n) {
	size_t k = 0;
	while (k < n - 1) {
		if (!get(b + k, 1)) return 0;
		if (b[k] == '\n') break;
		k++;
	}
	b[k] = 0;
	return 1;
}

int main(int argc, char **argv) {
	char l[400], name[300];
	int size;
	if (argc < 3) { fprintf(stderr, "usage: steamhelper_linux_x64 GAMEDIR REPLYFD\n"); return 1; }
	rfd = atoi(argv[2]);
	setvbuf(stderr, 0, _IONBF, 0);
	setvbuf(stdout, 0, _IONBF, 0);
	signal(SIGPIPE, SIG_IGN);
	setenv("XRC_STEAM_OVERLAY", "0", 1); /* (an overlay in this process would draw nowhere) */
	host_steam_start(argv[1]);
	if (!started) return 3;
	fprintf(stderr, "steamhelper: Steam ready (app %s)\n", getenv("SteamAppId") ? getenv("SteamAppId") : "?");
	while (get_line(l, sizeof l)) {
		if (l[0] == 'A') host_steam_unlock((unsigned)atoi(l + 1));
		else if (l[0] == 'L') {
			CloudFile f[64];
			int on = 0, n = cl_list(f, 64, &on), i;
			if (n < 0) n = 0;
			putf("L %d %d\n", on, n);
			for (i = 0; i < n; i++) putf("%d %lld %s\n", f[i].size, f[i].time, f[i].name);
		} else if (l[0] == 'R' && sscanf(l, "R %d %299[^\n]", &size, name) == 2 && size >= 0 && size <= (64 << 20)) {
			char *b = (char *)malloc((size_t)size + 1);
			int got = b ? cl_read(name, b, size) : -1;
			putf("R %d\n", got);
			if (got > 0) put(b, (size_t)got);
			free(b);
		} else if (l[0] == 'W' && sscanf(l, "W %d %299[^\n]", &size, name) == 2 && size >= 0 && size <= (64 << 20)) {
			char *b = (char *)malloc((size_t)size + 1);
			if (!b || !get(b, (size_t)size)) { free(b); break; }
			putf("W %d\n", cl_write(name, b, size));
			free(b);
		}
	}
	return 0;
}
