/* host_steam.c - Steam achievements (Windows only), through the 32-bit helper tools/steamhelper (see its source).
 *
 * The game unlocks an achievement through its Steam wrapper's interface (sgw.dll's white_steam_init; hle_system.c
 * stands in for it): method [1] with the achievement's number. The port cannot load the 32-bit sgw.dll and
 * steam_api.dll, so host_steam_start runs steamhelper.exe, which loads the player's own copies, and
 * host_steam_unlock has the number sent down a pipe ("A <n>\n", by a thread of its own: the game's call never waits
 * for the pipe, which a Steam Cloud request may be using). When the game ends (however: the pipe closes) the helper
 * shuts Steam down and ends.
 *
 * Finding the helper: XRC_STEAM_HELPER (default: beside the game's exe, then ..\tools\ -- the launcher's layout).
 * With Steam running, the game also loads Steam's overlay (steam_overlay: Shift+Tab, the achievement pop-ups).
 * XRC_NO_STEAM=1: neither (no achievements; Steam does not show the game as running). Without Steam running, nothing is
 * started and the unlocks go nowhere (Steam started later is not seen). Linux (x86-64): the player's steamclient.so
 * directly, no helper (below). Linux ARM64: that same code in an x86-64 helper (tools/steamhelper_linux), run through
 * FEX / Box64 as the player's Steam is (below). macOS: Steam for Mac's steamclient.dylib directly, as on Linux x86-64. Android: nothing. */
#include <stdio.h>
#include "xrc_env.h" /* (the environment: xrc_getenv / xrc_setenv) */
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "host_steam.h"
#include <dirent.h>
#include <strings.h>
#ifndef PATHN
#define PATHN 1024
#endif
/* a Steam Cloud file (cl_list) */
typedef struct { char name[260]; int size; long long time; } CloudFile;

/* a manifest's "installdir" value (into out), 1 if it has one */
static int acf_installdir(const char *path, char *out, size_t n) {
	char line[1024], *q, *v, *end;
	FILE *f = fopen(path, "r");
	int found = 0;
	if (!f) return 0;
	while (!found && fgets(line, sizeof line, f)) {
		for (q = line; *q == ' ' || *q == '\t'; q++) {}
		if (strncmp(q, "\"installdir\"", 12) || !(v = strchr(q + 12, '"')) || !(end = strchr(v + 1, '"')) || (size_t)(end - v - 1) >= n) continue;
		memcpy(out, v + 1, (size_t)(end - v - 1));
		out[end - v - 1] = 0;
		found = 1;
	}
	fclose(f);
	return found;
}

int host_steam_manifest(const char *game_dir, char *path, size_t pn, char *app, size_t an) {
	char lib[1024], name[256], inst[256], p[1400];
	const char *base;
	size_t n;
	int k, found = 0;
	DIR *d;
	struct dirent *e;
	if (!game_dir || strlen(game_dir) >= sizeof lib) return 0;
	strcpy(lib, game_dir);
	n = strlen(lib);
	while (n > 1 && (lib[n - 1] == '/' || lib[n - 1] == '\\')) lib[--n] = 0;
	for (base = lib + n; base > lib && base[-1] != '/' && base[-1] != '\\'; base--) {}
	if (!*base || strlen(base) >= sizeof name) return 0;
	strcpy(name, base);
	/* steamapps: two folders up, by name (not "../..": an install that is a link would lead out of its library) */
	for (k = 0; k < 2; k++) {
		while (n > 1 && (lib[n - 1] == '/' || lib[n - 1] == '\\')) lib[--n] = 0;
		while (n > 0 && lib[n - 1] != '/' && lib[n - 1] != '\\') lib[--n] = 0;
		while (n > 1 && (lib[n - 1] == '/' || lib[n - 1] == '\\')) lib[--n] = 0;
	}
	if (!n || !(d = opendir(lib))) return 0;
	/* (292120's first: the North America / Europe edition's, when two claim the folder) */
	snprintf(p, sizeof p, "%s/appmanifest_292120.acf", lib);
	if (acf_installdir(p, inst, sizeof inst) && !strcasecmp(inst, name)) {
		snprintf(path, pn, "%s", p);
		snprintf(app, an, "292120");
		found = 1;
	}
	while (!found && (e = readdir(d)) != 0) {
		const char *s = e->d_name;
		size_t l = strlen(s);
		if (strncmp(s, "appmanifest_", 12) || l < 17 || strcmp(s + l - 4, ".acf") || l - 16 >= an) continue;
		snprintf(p, sizeof p, "%s/%s", lib, s);
		if (!acf_installdir(p, inst, sizeof inst) || strcasecmp(inst, name)) continue;
		snprintf(path, pn, "%s", p);
		memcpy(app, s + 12, l - 16);
		app[l - 16] = 0;
		found = 1;
	}
	closedir(d);
	return found;
}

const char *host_steam_app_id(const char *game_dir) {
	static char id[32];
	char path[1400];
	FILE *f;
	if (id[0]) return id;
	if (host_steam_manifest(game_dir, path, sizeof path, id, sizeof id)) {
		xrc_log("xrc: steam: app %s (%s)\n", id, path);
		return id;
	}
	snprintf(path, sizeof path, "%s/white_data/prog/win/bin/steam_appid.txt", game_dir ? game_dir : ".");
	if ((f = fopen(path, "r")) != 0) {
		if (!fgets(id, sizeof id, f)) id[0] = 0;
		fclose(f);
		id[strcspn(id, "\r\n \t")] = 0;
	}
	if (!id[0] || strspn(id, "0123456789") != strlen(id)) strcpy(id, "292120");
	xrc_log("xrc: steam: app %s (no Steam manifest for the install found; %s)\n", id, f ? "its steam_appid.txt" : "the default");
	return id;
}

#ifdef _WIN32
#include <windows.h>

#undef PATHN
#define PATHN 1024
static HANDLE pipe_w = INVALID_HANDLE_VALUE;
static HANDLE reply_r = INVALID_HANDLE_VALUE; /* the helper's replies to the Steam Cloud requests (cl_*) */
/* lock: one Steam Cloud request at a time, its reply waited for (up to 20 s); send_lock: one request written to the pipe
 * at a time (a cloud request's line and bytes, an unlock's line) -- never held while a reply is waited for */
static CRITICAL_SECTION lock, send_lock;
/* the unlocks, written to the helper by a thread of their own (au_thread): host_steam_unlock comes with the GIL held
 * (sgw_m1), and the pipe may be busy with a cloud request (cl_write, from the save path) -- every guest thread would
 * wait for it */
#define AU_N 64
static CRITICAL_SECTION au_lock;
static HANDLE au_ev; /* (auto-reset: unlocks queued; 0: no thread, written by host_steam_unlock) */
static unsigned au_q[AU_N];
static int au_n;

/* the helper's messages (its stdout and stderr: a pipe), printed as the game's own */
static DWORD WINAPI relay(LPVOID h) {
	char buf[512];
	DWORD got;
	while (ReadFile((HANDLE)h, buf, sizeof buf - 1, &got, 0) && got) { buf[got] = 0; xrc_log("%s", buf); }
	CloseHandle((HANDLE)h);
	return 0;
}

static int file_exists(const char *p) { DWORD a = GetFileAttributesA(p); return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY); }

static int find_helper(char *tool, size_t n) {
	char exe[PATHN], *sl;
	const char *e = xrc_getenv("XRC_STEAM_HELPER");
	if (e && *e) { snprintf(tool, n, "%s", e); return file_exists(tool); }
	if (!GetModuleFileNameA(0, exe, (DWORD)sizeof exe)) return 0;
	if (!(sl = strrchr(exe, '\\'))) return 0;
	*sl = 0;
	snprintf(tool, n, "%s\\steamhelper.exe", exe);
	if (file_exists(tool)) return 1;
	snprintf(tool, n, "%s\\..\\tools\\steamhelper.exe", exe);
	return file_exists(tool);
}

/* Steam running: Steam's own record of its process (HKCU\Software\Valve\Steam\ActiveProcess pid), a live one */
static int steam_running(void) {
	DWORD pid = 0, n = sizeof pid, t;
	HANDLE h;
	if (RegGetValueA(HKEY_CURRENT_USER, "Software\\Valve\\Steam\\ActiveProcess", "pid", RRF_RT_REG_DWORD, &t, &pid, &n) != ERROR_SUCCESS || !pid) return 0;
	if (!(h = OpenProcess(SYNCHRONIZE, FALSE, pid))) return 0;
	t = WaitForSingleObject(h, 0);
	CloseHandle(h);
	return t == WAIT_TIMEOUT;
}

/* Steam's in-game overlay in the game's window: Shift+Tab, and the achievement pop-ups (Steam shows them in the game's
 * overlay although the helper is what talks to Steam -- tested). Its Vulkan layer (VK_LAYER_VALVE_steam_overlay,
 * registered by Steam, off unless ENABLE_VK_LAYER_VALVE_steam_overlay_1=1) and the GameOverlayRenderer64.dll it works
 * with, from the player's Steam folder (HKCU\Software\Valve\Steam SteamPath), loaded before the window and the Vulkan
 * instance exist (white_steam_init comes first); SteamAppId / SteamGameId: the game's. Vulkan only (the D3D9 driver:
 * none). XRC_STEAM_OVERLAY=0: not loaded. */
static void steam_overlay(const char *id) {
	const char *e = xrc_getenv("XRC_STEAM_OVERLAY");
	char dir[PATHN], dll[PATHN + 32];
	DWORD n = sizeof dir, t;
	HMODULE m;
	if (e && *e == '0') return;
	xrc_setenv("SteamAppId", id, 1);
	xrc_setenv("SteamGameId", id, 1);
	xrc_setenv("ENABLE_VK_LAYER_VALVE_steam_overlay_1", "1", 1);
	if (RegGetValueA(HKEY_CURRENT_USER, "Software\\Valve\\Steam", "SteamPath", RRF_RT_REG_SZ, &t, dir, &n) != ERROR_SUCCESS) {
		xrc_log("xrc: steam overlay: no Steam installed\n");
		return;
	}
	snprintf(dll, sizeof dll, "%s\\GameOverlayRenderer64.dll", dir);
	for (char *p = dll; *p; p++) if (*p == '/') *p = '\\';
	m = LoadLibraryExA(dll, 0, LOAD_WITH_ALTERED_SEARCH_PATH);
	xrc_log("xrc: steam overlay: %s %s (%lu)\n", dll, m ? "loaded" : "not loaded", m ? 0 : GetLastError());
}

/* (under send_lock) */
static int send_all(const char *p, size_t n) {
	DWORD w;
	if (pipe_w == INVALID_HANDLE_VALUE) return 0;
	while (n) {
		if (!WriteFile(pipe_w, p, (DWORD)(n > (1u << 20) ? (1u << 20) : n), &w, 0) || !w) return 0;
		p += w, n -= w;
	}
	return 1;
}
/* an unlock to the helper (its line: no reply) */
static void au_send(unsigned n) {
	char l[32];
	int k = snprintf(l, sizeof l, "A %u\n", n);
	EnterCriticalSection(&send_lock);
	if (pipe_w != INVALID_HANDLE_VALUE && !send_all(l, (size_t)k)) { CloseHandle(pipe_w); pipe_w = INVALID_HANDLE_VALUE; } /* (the helper ended: no Steam) */
	LeaveCriticalSection(&send_lock);
}
static DWORD WINAPI au_thread(LPVOID arg) {
	(void)arg;
	for (;;) {
		unsigned q[AU_N];
		int n, i;
		WaitForSingleObject(au_ev, INFINITE);
		EnterCriticalSection(&au_lock);
		n = au_n;
		memcpy(q, au_q, (size_t)n * sizeof q[0]);
		au_n = 0;
		LeaveCriticalSection(&au_lock);
		for (i = 0; i < n; i++) au_send(q[i]); /* (in order: between two cloud requests, never inside one) */
	}
	return 0;
}

void host_steam_start(const char *game_dir) {
	static int tried;
	char tool[PATHN], bin[PATHN], cmd[3 * PATHN], sgw[PATHN + 16];
	const char *e = xrc_getenv("XRC_NO_STEAM");
	SECURITY_ATTRIBUTES sa = {sizeof sa, 0, TRUE};
	STARTUPINFOA si;
	PROCESS_INFORMATION pi;
	HANDLE rd, wr, ord, owr, th, rrd = INVALID_HANDLE_VALUE, rwr = INVALID_HANDLE_VALUE;
	if (tried) return;
	tried = 1;
	InitializeCriticalSection(&lock);
	InitializeCriticalSection(&send_lock);
	InitializeCriticalSection(&au_lock);
	if (e && *e && *e != '0') return;
	if (!steam_running()) { xrc_log("xrc: steam: Steam is not running: no achievements, no overlay\n"); return; }
	steam_overlay(host_steam_app_id(game_dir));
	if (!find_helper(tool, sizeof tool)) { xrc_log("xrc: steam: no steamhelper.exe (XRC_STEAM_HELPER): no achievements\n"); return; }
	snprintf(cmd, sizeof cmd, "%s\\white_data\\prog\\win\\bin", game_dir);
	for (char *p = cmd; *p; p++) if (*p == '/') *p = '\\';
	if (!GetFullPathNameA(cmd, (DWORD)sizeof bin, bin, 0)) return; /* (the helper runs from there) */
	snprintf(sgw, sizeof sgw, "%s\\sgw.dll", bin);
	if (!file_exists(sgw)) { xrc_log("xrc: steam: no %s: no achievements\n", sgw); return; }
	if (!CreatePipe(&rd, &wr, &sa, 0)) return;
	if (!CreatePipe(&ord, &owr, &sa, 0)) { CloseHandle(rd); CloseHandle(wr); return; }
	SetHandleInformation(wr, HANDLE_FLAG_INHERIT, 0); /* (only the helper's ends go to it) */
	SetHandleInformation(ord, HANDLE_FLAG_INHERIT, 0);
	if (CreatePipe(&rrd, &rwr, &sa, 1 << 20)) SetHandleInformation(rrd, HANDLE_FLAG_INHERIT, 0); /* (its write end inherited) */
	else rrd = rwr = INVALID_HANDLE_VALUE;
	memset(&si, 0, sizeof si);
	si.cb = sizeof si;
	si.dwFlags = STARTF_USESTDHANDLES;
	si.hStdInput = rd;
	si.hStdOutput = owr;
	si.hStdError = owr;
	/* (the app ID: the install's own; then the cloud replies' pipe: its handle's number) */
	snprintf(cmd, sizeof cmd, "\"%s\" \"%s\" %s %lu", tool, bin, host_steam_app_id(game_dir), rwr != INVALID_HANDLE_VALUE ? (unsigned long)(ULONG_PTR)rwr : 0ul);
	if (!CreateProcessA(0, cmd, 0, 0, TRUE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, 0, 0, &si, &pi)) {
		xrc_log("xrc: steam: cannot start %s (%lu)\n", tool, GetLastError());
		CloseHandle(ord);
		CloseHandle(owr);
		CloseHandle(rd);
		CloseHandle(wr);
		if (rrd != INVALID_HANDLE_VALUE) { CloseHandle(rrd); CloseHandle(rwr); }
		return;
	}
	CloseHandle(rd);
	CloseHandle(owr);
	if (rwr != INVALID_HANDLE_VALUE) CloseHandle(rwr);
	reply_r = rrd;
	if ((th = CreateThread(0, 0, relay, ord, 0, 0)) != 0) CloseHandle(th);
	else CloseHandle(ord);
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	pipe_w = wr;
	if ((au_ev = CreateEventA(0, FALSE, FALSE, 0)) != 0) {
		if ((th = CreateThread(0, 0, au_thread, 0, 0, 0)) != 0) CloseHandle(th);
		else { CloseHandle(au_ev); au_ev = 0; }
	}
}

void host_steam_unlock(unsigned n) {
	int full = 0;
	if (pipe_w == INVALID_HANDLE_VALUE) { xrc_log("xrc: steam: achievement %u (no Steam helper)\n", n); return; }
	if (!au_ev) au_send(n);
	else {
		EnterCriticalSection(&au_lock);
		if (!(full = au_n == AU_N)) au_q[au_n++] = n;
		LeaveCriticalSection(&au_lock);
		SetEvent(au_ev);
	}
	if (full) xrc_log("xrc: steam: achievement %u dropped (%d waiting for the helper already)\n", n, AU_N);
	else xrc_log("xrc: steam: achievement %u\n", n);
}

/* Steam Cloud through the helper (its "L" / "R" / "W" requests, replied to on reply_r). A reply not there in 20 s (the
 * helper's first one waits for Steam's start) or the helper gone: the cloud is given up on for the run. */
static int cl_dead;
static int rd_exact(char *b, size_t n) {
	DWORD t0 = GetTickCount(), av, got;
	while (n) {
		if (!PeekNamedPipe(reply_r, 0, 0, 0, &av, 0)) return 0;
		if (!av) {
			if (GetTickCount() - t0 > 20000) return 0;
			Sleep(2);
			continue;
		}
		if (!ReadFile(reply_r, b, (DWORD)(n < av ? n : av), &got, 0) || !got) return 0;
		b += got, n -= got;
	}
	return 1;
}
static int rd_line(char *b, size_t n) {
	size_t k = 0;
	while (k < n - 1) {
		if (!rd_exact(b + k, 1)) return 0;
		if (b[k] == '\n') break;
		k++;
	}
	b[k] = 0;
	return k < n - 1;
}
/* a request whole (its line, and a write's bytes) */
static int cl_send(const char *l, const char *data, int size) {
	int ok;
	EnterCriticalSection(&send_lock);
	ok = send_all(l, strlen(l)) && (!data || send_all(data, (size_t)size));
	LeaveCriticalSection(&send_lock);
	return ok;
}
static int cl_ready(void) { return !cl_dead && pipe_w != INVALID_HANDLE_VALUE && reply_r != INVALID_HANDLE_VALUE; }
static int cl_fail(void) { cl_dead = 1; xrc_log("xrc: steam cloud: no reply from the helper: the cloud is not used\n"); return -1; }
static int cl_list(CloudFile *f, int max, int *on) {
	char l[400];
	int n = 0, i, got = 0;
	if (!cl_ready()) return -1;
	EnterCriticalSection(&lock);
	if (!cl_send("L\n", 0, 0) || !rd_line(l, sizeof l) || sscanf(l, "L %d %d", on, &n) != 2) { LeaveCriticalSection(&lock); return cl_fail(); }
	for (i = 0; i < n; i++) {
		CloudFile t;
		if (!rd_line(l, sizeof l)) { LeaveCriticalSection(&lock); return cl_fail(); }
		if (sscanf(l, "%d %lld %259[^\n]", &t.size, &t.time, t.name) == 3 && got < max) f[got++] = t;
	}
	LeaveCriticalSection(&lock);
	return got;
}
static int cl_read(const char *name, char *buf, int size) {
	char l[400];
	int got = -1;
	if (!cl_ready()) return -1;
	snprintf(l, sizeof l, "R %d %s\n", size, name);
	EnterCriticalSection(&lock);
	if (!cl_send(l, 0, 0) || !rd_line(l, sizeof l) || sscanf(l, "R %d", &got) != 1 || got > size || (got > 0 && !rd_exact(buf, (size_t)got))) {
		LeaveCriticalSection(&lock);
		return cl_fail();
	}
	LeaveCriticalSection(&lock);
	return got;
}
static int cl_write(const char *name, const char *data, int size) {
	char l[400];
	int ok = 0;
	if (!cl_ready()) return 0;
	snprintf(l, sizeof l, "W %d %s\n", size, name);
	EnterCriticalSection(&lock);
	if (!cl_send(l, data, size) || !rd_line(l, sizeof l) || sscanf(l, "W %d", &ok) != 1) { LeaveCriticalSection(&lock); cl_fail(); return 0; }
	LeaveCriticalSection(&lock);
	return ok == 1;
}
/* Steam's folders, where it may be (its userdata\: the cloud files' copies): the registry's, then the usual places */
static int steam_roots(char (*out)[PATHN], int max) {
	int n = 0;
	DWORD k, t;
	k = PATHN;
	if (n < max && RegGetValueA(HKEY_CURRENT_USER, "Software\\Valve\\Steam", "SteamPath", RRF_RT_REG_SZ, &t, out[n], &k) == ERROR_SUCCESS) n++;
	k = PATHN;
	if (n < max && RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\WOW6432Node\\Valve\\Steam", "InstallPath", RRF_RT_REG_SZ, &t, out[n], &k) == ERROR_SUCCESS) n++;
	if (n < max) snprintf(out[n++], PATHN, "C:\\Program Files (x86)\\Steam");
	if (n < max) snprintf(out[n++], PATHN, "C:\\Program Files\\Steam");
	for (int i = 0; i < n; i++) for (char *p = out[i]; *p; p++) if (*p == '/') *p = '\\';
	return n;
}
#elif (defined(__linux__) && defined(__x86_64__) && !defined(__ANDROID__)) || (defined(__APPLE__) && !defined(XRC_IOS)) /* (iOS: no Steam -- the stub below) */
/* Linux: the player's own Steam client library (steamclient.so, from their Steam install: nothing of Valve's is
 * shipped), talked to directly -- what Valve's libsteam_api.so does for a game: CreateInterface("SteamClient017"),
 * a pipe, the signed-in user, ISteamUserStats (version 011, as the game's sgw.dll uses). The achievement names (the
 * game's numbers 1..35 -> ACV_EVENT_00 ...) are read from the install's sgw.dll (its table, .data at +0xf008: 0x18c
 * bytes an entry, +4 the name). All Steam calls are made by one thread (steam_thread): an unlock waits until the
 * player's stats have arrived (GetAchievement succeeds), up to 60 s; one already unlocked is left alone.
 * Finding Steam: XRC_STEAMCLIENT=path, else ~/.steam/sdk64/steamclient.so, then the Steam folders' linux64/; Steam
 * running: ~/.steam/steam.pid a live process. The overlay (Shift+Tab, the pop-ups): its Vulkan layer
 * (VK_LAYER_VALVE_steam_overlay_64, ENABLE_VK_LAYER_VALVE_steam_overlay_1) and gameoverlayrenderer.so (dlopen'd: Steam
 * normally preloads it into the games it starts; XRC_STEAM_OVERLAY=0: neither). XRC_STEAM_TEST_PROGRESS=n: 10 s after
 * the stats arrive, achievement n's progress pop-up (1 of 2; nothing set or unlocked; only for one not unlocked). */
/* macOS: the same, with Steam for Mac's steamclient.dylib (the same C++ interfaces; universal -- arm64 and x86-64 -- since
 * Steam went native on Apple silicon in 2025): ~/Library/Application Support/Steam/Steam.AppBundle/Steam/Contents/MacOS/,
 * Steam running: a process named steam_osx (libproc). No overlay (Steam's Mac overlay does not hook Vulkan on Metal). */
#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <libproc.h>
#endif

#undef PATHN
#define PATHN 1024
#define NACV 36
static char acv[NACV][32];          /* the achievements' names (acv[n], n 1..35) */
static pthread_mutex_t q_lock = PTHREAD_MUTEX_INITIALIZER;
static int queue[64], nqueue;       /* unlocks asked for, not yet sent to Steam */
static int started;

/* the steamclient.so interfaces (Itanium C++ ABI: virtual calls with this first) */
typedef void *(*create_fn)(const char *name, int *ret);
typedef int32_t (*v_pipe_fn)(void *self);
typedef int32_t (*v_user_fn)(void *self, int32_t pipe);
typedef void *(*v_iface_fn)(void *self, int32_t user, int32_t pipe, const char *ver);
typedef uint8_t (*v_bool0_fn)(void *self);
typedef uint8_t (*v_getach_fn)(void *self, const char *name, uint8_t *got);
typedef uint8_t (*v_name_fn)(void *self, const char *name);
typedef uint8_t (*v_progress_fn)(void *self, const char *name, uint32_t cur, uint32_t max);
typedef struct { int32_t user; int32_t id; uint8_t *data; int32_t size; } CallbackMsg; /* (the SDK's CallbackMsg_t) */
typedef uint8_t (*bgetcb_fn)(int32_t pipe, CallbackMsg *msg);
typedef uint8_t (*freecb_fn)(int32_t pipe);
#define VT(o_, k_) ((*(void ***)(o_))[k_])

static int file_exists(const char *p) { return access(p, R_OK) == 0; }

#ifdef __APPLE__
/* Steam running: a process named steam_osx (Steam for Mac's client; /Applications/Steam.app only starts it) */
static int steam_running(const char *home) {
	int n = proc_listallpids(0, 0), i, found = 0;
	pid_t *p;
	(void)home;
	if (n <= 0 || !(p = (pid_t *)malloc(sizeof(pid_t) * (size_t)(n + 64)))) return 0;
	n = proc_listallpids(p, (int)(sizeof(pid_t) * (size_t)(n + 64)));
	for (i = 0; i < n && !found; i++) {
		char nm[256];
		if (proc_name(p[i], nm, sizeof nm) > 0 && strcmp(nm, "steam_osx") == 0) found = 1;
	}
	free(p);
	return found;
}
#else
/* Steam running: ~/.steam/steam.pid (written by the client) names a live process */
static int steam_running(const char *home) {
	char p[PATHN];
	FILE *f;
	long pid = 0;
	snprintf(p, sizeof p, "%s/.steam/steam.pid", home);
	if (!(f = fopen(p, "r"))) return 0;
	if (fscanf(f, "%ld", &pid) != 1) pid = 0;
	fclose(f);
	return pid > 0 && kill((pid_t)pid, 0) == 0;
}
#endif

static int find_client(const char *home, char *out, size_t n) {
#ifdef __APPLE__
	static const char *rel[] = {"Library/Application Support/Steam/Steam.AppBundle/Steam/Contents/MacOS/steamclient.dylib", "Library/Application Support/Steam/steamclient.dylib"};
#else
	static const char *rel[] = {".steam/sdk64/steamclient.so", ".steam/steam/linux64/steamclient.so", ".local/share/Steam/linux64/steamclient.so",
	                            ".var/app/com.valvesoftware.Steam/.steam/sdk64/steamclient.so", ".var/app/com.valvesoftware.Steam/.local/share/Steam/linux64/steamclient.so"};
#endif
	const char *e = xrc_getenv("XRC_STEAMCLIENT");
	unsigned k;
	if (e && *e) { snprintf(out, n, "%s", e); return file_exists(out); }
	for (k = 0; k < sizeof rel / sizeof rel[0]; k++) {
		snprintf(out, n, "%s/%s", home, rel[k]);
		if (file_exists(out)) return 1;
	}
	return 0;
}

/* the achievements' names from sgw.dll (a PE file; its table holds pointers into .rdata) */
static int read_names(const char *dll) {
	FILE *f = fopen(dll, "rb");
	unsigned char *b;
	long sz;
	uint32_t pe, ib, ns, osz, k, n, got = 0;
	struct { uint32_t va, vs, ro, rs; } sec[16];
	if (!f) return 0;
	fseek(f, 0, SEEK_END);
	sz = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (sz < 0x400 || sz > (16 << 20) || !(b = (unsigned char *)malloc((size_t)sz))) { fclose(f); return 0; }
	if (fread(b, 1, (size_t)sz, f) != (size_t)sz) { fclose(f); free(b); return 0; }
	fclose(f);
#define RD32(o_) ((uint32_t)b[o_] | (uint32_t)b[(o_) + 1] << 8 | (uint32_t)b[(o_) + 2] << 16 | (uint32_t)b[(o_) + 3] << 24)
#define RD16(o_) ((uint32_t)b[o_] | (uint32_t)b[(o_) + 1] << 8)
	pe = RD32(0x3c);
	if (pe + 0x100 > (uint32_t)sz || RD32(pe) != 0x4550) { free(b); return 0; }
	ns = RD16(pe + 6); osz = RD16(pe + 20); ib = RD32(pe + 24 + 28);
	if (ns > 16) ns = 16;
	for (k = 0; k < ns; k++) {
		uint32_t o = pe + 24 + osz + 40 * k;
		if (o + 40 > (uint32_t)sz) { ns = k; break; }
		sec[k].vs = RD32(o + 8); sec[k].va = RD32(o + 12); sec[k].rs = RD32(o + 16); sec[k].ro = RD32(o + 20);
	}
	for (n = 1; n < NACV; n++) {
		uint32_t rva = 0xf008 + n * 0x18c + 4, off = 0, p, so = 0, j;
		for (k = 0; k < ns; k++) if (rva >= sec[k].va && rva - sec[k].va < sec[k].rs) off = sec[k].ro + rva - sec[k].va;
		if (!off || off + 4 > (uint32_t)sz) continue;
		p = RD32(off) - ib;
		for (k = 0; k < ns; k++) if (p >= sec[k].va && p - sec[k].va < sec[k].rs) so = sec[k].ro + p - sec[k].va;
		if (!so) continue;
		for (j = 0; j < sizeof acv[0] - 1 && so + j < (uint32_t)sz && b[so + j]; j++) acv[n][j] = (char)b[so + j];
		acv[n][j] = 0;
		if (strncmp(acv[n], "ACV_", 4) != 0) acv[n][0] = 0;
		else got++;
	}
#undef RD32
#undef RD16
	free(b);
	return got == NACV - 1;
}

static double now_s(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (double)ts.tv_sec + ts.tv_nsec / 1e9; }

/* the connection (made by host_steam_start, used by steam_thread and the cloud calls, under s_lock) */
static void *s_stats, *s_rs; /* ISteamUserStats 011, ISteamRemoteStorage 012 */
static bgetcb_fn s_bget;
static freecb_fn s_bfree;
static int32_t s_pipe;
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static int steam_connect(const char *path) {
	void *lib = dlopen(path, RTLD_NOW | RTLD_LOCAL), *client;
	create_fn create = lib ? (create_fn)dlsym(lib, "CreateInterface") : 0;
	int32_t user;
	s_bget = lib ? (bgetcb_fn)dlsym(lib, "Steam_BGetCallback") : 0;
	s_bfree = lib ? (freecb_fn)dlsym(lib, "Steam_FreeLastCallback") : 0;
	if (!create) { xrc_log("xrc: steam: cannot load %s (%s): no achievements\n", path, dlerror()); return 0; }
	if (!(client = create("SteamClient017", 0))) { xrc_log("xrc: steam: %s has no SteamClient017: no achievements\n", path); return 0; }
	s_pipe = ((v_pipe_fn)VT(client, 0))(client);                         /* CreateSteamPipe */
	user = s_pipe ? ((v_user_fn)VT(client, 2))(client, s_pipe) : 0;      /* ConnectToGlobalUser */
	s_stats = user ? ((v_iface_fn)VT(client, 13))(client, user, s_pipe, "STEAMUSERSTATS_INTERFACE_VERSION011") : 0;
	if (!s_stats) { xrc_log("xrc: steam: cannot connect to Steam (pipe %d, user %d): no achievements\n", (int)s_pipe, (int)user); return 0; }
	s_rs = ((v_iface_fn)VT(client, 17))(client, user, s_pipe, "STEAMREMOTESTORAGE_INTERFACE_VERSION012"); /* GetISteamRemoteStorage */
	((v_bool0_fn)VT(s_stats, 0))(s_stats); /* RequestCurrentStats */
	xrc_log("xrc: steam: connected (app %s)%s%s\n", xrc_getenv("SteamAppId") ? xrc_getenv("SteamAppId") : "?", s_bget && s_bfree ? "" : ", no callbacks", s_rs ? "" : ", no cloud");
	return 1;
}

static void *steam_thread(void *arg) {
	void *stats = s_stats;
	bgetcb_fn bget = s_bget;
	freecb_fn bfree = s_bfree;
	int32_t pipe = s_pipe;
	int ready = 0, test_n = xrc_getenv("XRC_STEAM_TEST_PROGRESS") ? atoi(xrc_getenv("XRC_STEAM_TEST_PROGRESS")) : 0, tested = 0;
	double t0 = now_s(), ready_at = 0, asked = t0;
	(void)arg;
	for (;;) {
		int i;
		pthread_mutex_lock(&s_lock);
		if (bget && bfree) { /* (Steam's notifications: read and dropped -- the state is asked for below) */
			CallbackMsg m;
			int k = 0;
			while (k++ < 64 && bget(pipe, &m)) bfree(pipe);
		}
		if (!ready) {
			uint8_t got = 0;
			if (((v_getach_fn)VT(stats, 6))(stats, acv[1], &got)) { /* (GetAchievement: false until the stats are in) */
				char list[256] = "";
				int n, cnt = 0;
				ready = 1;
				ready_at = now_s();
				for (n = 1; n < NACV; n++) {
					got = 0;
					if (((v_getach_fn)VT(stats, 6))(stats, acv[n], &got) && got) {
						cnt++;
						if (strlen(list) < sizeof list - 8) snprintf(list + strlen(list), sizeof list - strlen(list), " %d", n);
					}
				}
				xrc_log("xrc: steam: the player's stats arrived: %d of 35 achievements unlocked already%s%s\n", cnt, cnt ? ":" : "", list);
			} else if (now_s() - asked > 15) { asked = now_s(); ((v_bool0_fn)VT(stats, 0))(stats); } /* (asked again) */
		}
		pthread_mutex_lock(&q_lock);
		for (i = 0; i < nqueue;) {
			int n = queue[i], drop = 0;
			if (ready) {
				uint8_t got = 0;
				((v_getach_fn)VT(stats, 6))(stats, acv[n], &got);
				if (got) xrc_log("xrc: steam: achievement %d (%s) unlocked already\n", n, acv[n]);
				else {
					uint8_t ok = ((v_name_fn)VT(stats, 7))(stats, acv[n]); /* SetAchievement */
					uint8_t st = ((v_bool0_fn)VT(stats, 10))(stats);       /* StoreStats */
					xrc_log("xrc: steam: achievement %d (%s) %s\n", n, acv[n], ok && st ? "unlocked" : "not stored");
				}
				drop = 1;
			} else if (now_s() - t0 > 60) { xrc_log("xrc: steam: achievement %d dropped: Steam never sent the stats\n", n); drop = 1; }
			if (drop) queue[i] = queue[--nqueue];
			else i++;
		}
		pthread_mutex_unlock(&q_lock);
		if (ready && test_n > 0 && !tested && now_s() - ready_at > 10) {
			uint8_t got = 0;
			tested = 1;
			if (test_n >= NACV || !acv[test_n][0] || (((v_getach_fn)VT(stats, 6))(stats, acv[test_n], &got) && got))
				xrc_log("xrc: steam: test: achievement %d is unlocked already (or not one): no pop-up\n", test_n);
			else xrc_log("xrc: steam: test: progress pop-up for achievement %d (%s): %s\n", test_n, acv[test_n],
			             ((v_progress_fn)VT(stats, 13))(stats, acv[test_n], 1, 2) ? "asked" : "refused");
		}
		pthread_mutex_unlock(&s_lock);
		usleep(100000);
	}
	return 0;
}

#ifndef __APPLE__
/* Steam's overlay in the game's window (best effort: Steam itself preloads it into the games it starts) */
static void steam_overlay(const char *home, const char *client) {
	const char *e = xrc_getenv("XRC_STEAM_OVERLAY");
	char p[PATHN], *sl;
	void *m = 0;
	if (e && *e == '0') return;
	xrc_setenv("ENABLE_VK_LAYER_VALVE_steam_overlay_1", "1", 1);
	/* gameoverlayrenderer.so: beside the Steam client's linux64/ folder, in ubuntu12_64/ */
	snprintf(p, sizeof p, "%s", client);
	if ((sl = strstr(p, "/linux64/steamclient.so")) != 0) { strcpy(sl, "/ubuntu12_64/gameoverlayrenderer.so"); if (file_exists(p)) m = dlopen(p, RTLD_NOW | RTLD_GLOBAL); }
	if (!m) {
		snprintf(p, sizeof p, "%s/.steam/steam/ubuntu12_64/gameoverlayrenderer.so", home);
		if (file_exists(p)) m = dlopen(p, RTLD_NOW | RTLD_GLOBAL);
	}
	xrc_log("xrc: steam overlay: gameoverlayrenderer.so %s\n", m ? "loaded" : "not loaded (the Vulkan layer alone)");
}
#endif

void host_steam_start(const char *game_dir) {
	static int tried;
	static char client[PATHN];
	const char *e = xrc_getenv("XRC_NO_STEAM"), *home = xrc_getenv("HOME");
	char dll[PATHN + 64], id[32] = "292120", real[4096]; /* (realpath: PATH_MAX) */
	pthread_t th;
	if (tried) return;
	tried = 1;
	if (e && *e && *e != '0') return;
	if (!home || !*home) return;
	if (!steam_running(home)) { xrc_log("xrc: steam: Steam is not running: no achievements, no overlay\n"); return; }
	snprintf(dll, sizeof dll, "%s/white_data/prog/win/bin/sgw.dll", game_dir);
	if (!read_names(dll)) { xrc_log("xrc: steam: no achievement names in %s: no achievements\n", dll); return; }
	if (!find_client(home, client, sizeof client)) { xrc_log("xrc: steam: no Steam client library (steamclient.so / .dylib) found (XRC_STEAMCLIENT): no achievements\n"); return; }
	if (realpath(client, real) && strlen(real) < sizeof client) memcpy(client, real, strlen(real) + 1);
	snprintf(id, sizeof id, "%s", host_steam_app_id(game_dir));
	xrc_setenv("SteamAppId", id, 1);
	xrc_setenv("SteamGameId", id, 1);
#ifndef __APPLE__
	steam_overlay(home, client);
#endif
	if (!steam_connect(client)) return;
	if (pthread_create(&th, 0, steam_thread, 0) == 0) { pthread_detach(th); started = 1; }
}

void host_steam_unlock(unsigned n) {
	if (!started) { xrc_log("xrc: steam: achievement %u (no Steam)\n", n); return; }
	if (n < 1 || n >= NACV || !acv[n][0]) { xrc_log("xrc: steam: achievement %u: not one of the game's\n", n); return; }
	pthread_mutex_lock(&q_lock);
	if (nqueue < 64) queue[nqueue++] = (int)n;
	pthread_mutex_unlock(&q_lock);
	xrc_log("xrc: steam: achievement %u (%s)\n", n, acv[n]);
}

/* Steam Cloud: ISteamRemoteStorage 012 (what sgw.dll uses): [0] FileWrite, [1] FileRead, [13] GetFileTimestamp,
 * [15] GetFileCount, [16] GetFileNameAndSize, [17] GetQuota, [18] IsCloudEnabledForAccount, [19] ...ForApp */
typedef uint8_t (*rs_write_fn)(void *self, const char *name, const void *data, int32_t size);
typedef int32_t (*rs_read_fn)(void *self, const char *name, void *buf, int32_t size);
typedef int64_t (*rs_time_fn)(void *self, const char *name);
typedef int32_t (*rs_count_fn)(void *self);
typedef const char *(*rs_name_fn)(void *self, int32_t i, int32_t *size);
typedef uint8_t (*rs_quota_fn)(void *self, uint64_t *total, uint64_t *avail);
static int cl_ready(void) { return s_rs != 0; }
static int cl_list(CloudFile *f, int max, int *on) {
	int32_t n, i;
	int got = 0;
	uint64_t total = 0, avail = 0;
	if (!s_rs) return -1;
	pthread_mutex_lock(&s_lock);
	((rs_quota_fn)VT(s_rs, 17))(s_rs, &total, &avail);
	*on = ((v_bool0_fn)VT(s_rs, 18))(s_rs) && ((v_bool0_fn)VT(s_rs, 19))(s_rs) && (uint32_t)total > 0;
	n = ((rs_count_fn)VT(s_rs, 15))(s_rs);
	for (i = 0; i < n && got < max; i++) {
		int32_t sz = 0;
		const char *nm = ((rs_name_fn)VT(s_rs, 16))(s_rs, i, &sz);
		if (!nm || !*nm || strlen(nm) >= sizeof f->name) continue;
		snprintf(f[got].name, sizeof f->name, "%s", nm);
		f[got].size = sz;
		f[got].time = (long long)((rs_time_fn)VT(s_rs, 13))(s_rs, nm);
		got++;
	}
	pthread_mutex_unlock(&s_lock);
	return got;
}
static int cl_read(const char *name, char *buf, int size) {
	int32_t got;
	if (!s_rs) return -1;
	pthread_mutex_lock(&s_lock);
	got = ((rs_read_fn)VT(s_rs, 1))(s_rs, name, buf, size);
	pthread_mutex_unlock(&s_lock);
	return got;
}
static int cl_write(const char *name, const char *data, int size) {
	uint8_t ok;
	if (!s_rs) return 0;
	pthread_mutex_lock(&s_lock);
	ok = ((rs_write_fn)VT(s_rs, 0))(s_rs, name, data, size);
	pthread_mutex_unlock(&s_lock);
	return ok != 0;
}
/* Steam's folders, where it may be (its userdata/: the cloud files' copies): regular, Flatpak, Snap */
static int steam_roots(char (*out)[PATHN], int max) {
#ifdef __APPLE__
	static const char *rel[] = {"Library/Application Support/Steam"};
#else
	static const char *rel[] = {".steam/steam", ".local/share/Steam", ".steam/root", ".var/app/com.valvesoftware.Steam/.local/share/Steam",
	                            ".var/app/com.valvesoftware.Steam/.steam/steam", "snap/steam/common/.local/share/Steam"};
#endif
	const char *home = xrc_getenv("HOME");
	int n = 0;
	unsigned k;
	if (!home || !*home) return 0;
	for (k = 0; k < sizeof rel / sizeof rel[0] && n < max; k++) snprintf(out[n++], PATHN, "%s/%s", home, rel[k]);
	return n;
}
#elif defined(__linux__) && defined(__aarch64__) && !defined(__ANDROID__)
/* Linux ARM64: Steam's steamclient.so is x86-64 code (the player's Steam runs under an x86 emulator, FEX or Box64), so
 * this process cannot load it. The helper tools/steamhelper_linux (x86-64 Linux: the x86-64 game's Steam code above,
 * compiled whole) does instead, run through that same emulator: the kernel's binfmt_misc first (FEX and Box64 register
 * themselves there), else FEXInterpreter, FEXLoader, box64 from PATH. Requests on its stdin, as steamhelper.exe takes
 * them on Windows ("A <n>", "L", "R", "W"), the cloud replies on its fd 3, its messages (stderr) into the game's log.
 * Finding it: XRC_STEAM_HELPER, else steamhelper_linux_x64 beside the game, else ../tools/ (the launcher's layout).
 * No overlay (gameoverlayrenderer.so is x86-64 too). Steam running: ~/.steam/steam.pid a live process. */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#undef PATHN
#define PATHN 1024
static int pipe_w = -1, reply_r = -1, cl_dead;
/* lock: one Steam Cloud request at a time, its reply waited for; send_lock: one request written at a time -- as on
 * Windows. The unlocks: by a thread of their own (au_thread), as there */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER, send_lock = PTHREAD_MUTEX_INITIALIZER;
#define AU_N 64
static pthread_mutex_t au_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t au_cv = PTHREAD_COND_INITIALIZER;
static unsigned au_q[AU_N];
static int au_n, au_on;

static int file_exists(const char *p) { return access(p, R_OK) == 0; }
static int steam_running(const char *home) {
	char p[PATHN];
	FILE *f;
	long pid = 0;
	snprintf(p, sizeof p, "%s/.steam/steam.pid", home);
	if (!(f = fopen(p, "r"))) return 0;
	if (fscanf(f, "%ld", &pid) != 1) pid = 0;
	fclose(f);
	return pid > 0 && kill((pid_t)pid, 0) == 0;
}
static int find_helper(char *out, size_t n) {
	const char *e = xrc_getenv("XRC_STEAM_HELPER");
	char exe[PATHN], *sl;
	ssize_t k;
	if (e && *e) { snprintf(out, n, "%s", e); return file_exists(out); }
	if ((k = readlink("/proc/self/exe", exe, sizeof exe - 1)) <= 0) return 0;
	exe[k] = 0;
	if ((sl = strrchr(exe, '/')) != 0) *sl = 0;
	snprintf(out, n, "%s/steamhelper_linux_x64", exe);
	if (file_exists(out)) return 1;
	snprintf(out, n, "%s/../tools/steamhelper_linux_x64", exe);
	return file_exists(out);
}
static void *relay(void *a) {
	int fd = (int)(intptr_t)a;
	char buf[512];
	ssize_t n;
	while ((n = read(fd, buf, sizeof buf - 1)) > 0) { buf[n] = 0; xrc_log("%s", buf); }
	close(fd);
	return 0;
}
/* (under send_lock) */
static int send_all(const char *p, size_t n) {
	while (n) {
		ssize_t w = write(pipe_w, p, n);
		if (w < 0 && errno == EINTR) continue;
		if (w <= 0) return 0;
		p += w, n -= (size_t)w;
	}
	return 1;
}
/* an unlock to the helper (its line: no reply) */
static void au_send(unsigned n) {
	char l[32];
	int k = snprintf(l, sizeof l, "A %u\n", n);
	pthread_mutex_lock(&send_lock);
	if (pipe_w >= 0 && !send_all(l, (size_t)k)) { close(pipe_w); pipe_w = -1; } /* (the helper ended: no Steam) */
	pthread_mutex_unlock(&send_lock);
}
static void *au_thread(void *arg) {
	(void)arg;
	for (;;) {
		unsigned q[AU_N];
		int n, i;
		pthread_mutex_lock(&au_lock);
		while (!au_n) pthread_cond_wait(&au_cv, &au_lock);
		n = au_n;
		memcpy(q, au_q, (size_t)n * sizeof q[0]);
		au_n = 0;
		pthread_mutex_unlock(&au_lock);
		for (i = 0; i < n; i++) au_send(q[i]); /* (in order: between two cloud requests, never inside one) */
	}
	return 0;
}

void host_steam_start(const char *game_dir) {
	static int tried;
	const char *e = xrc_getenv("XRC_NO_STEAM"), *home = xrc_getenv("HOME");
	char tool[PATHN], gdir[4096], fd3[] = "3";
	char *const emu[] = {"FEXInterpreter", "FEXLoader", "box64"};
	char *argv[5];
	int req[2], rep[2], err[2];
	pid_t pid;
	pthread_t th;
	unsigned k;
	if (tried) return;
	tried = 1;
	if (e && *e && *e != '0') return;
	if (!home || !*home) return;
	if (!steam_running(home)) { xrc_log("xrc: steam: Steam is not running: no achievements\n"); return; }
	if (!find_helper(tool, sizeof tool)) { xrc_log("xrc: steam: no steamhelper_linux_x64 (XRC_STEAM_HELPER): no achievements\n"); return; }
	if (!realpath(game_dir, gdir)) snprintf(gdir, sizeof gdir, "%s", game_dir);
	if (pipe(req)) return;
	if (pipe(rep)) { close(req[0]); close(req[1]); return; }
	if (pipe(err)) { close(req[0]); close(req[1]); close(rep[0]); close(rep[1]); return; }
	{ /* (a write to the helper once it is gone: an error, not SIGPIPE ending the game) */
		struct sigaction sa;
		if (sigaction(SIGPIPE, 0, &sa) == 0 && sa.sa_handler == SIG_DFL) signal(SIGPIPE, SIG_IGN);
	}
	xrc_setenv("SteamAppId", host_steam_app_id(game_dir), 1);
	xrc_setenv("SteamGameId", host_steam_app_id(game_dir), 1);
	argv[0] = tool, argv[1] = gdir, argv[2] = fd3, argv[3] = 0;
	if ((pid = fork()) == 0) { /* (only exec and write from here: the game has threads) */
		char *ea[6];
		dup2(req[0], 0);
		dup2(err[1], 1);
		dup2(err[1], 2);
		dup2(rep[1], 3);
		for (k = 4; k < 1024; k++) close((int)k);
		execv(tool, argv);
		for (k = 0; k < sizeof emu / sizeof emu[0]; k++) {
			ea[0] = emu[k], ea[1] = tool, ea[2] = gdir, ea[3] = fd3, ea[4] = 0;
			execvp(emu[k], ea);
		}
		{
			static const char m[] = "xrc: steam: cannot run steamhelper_linux_x64: no x86-64 emulator (FEX, Box64) found: no achievements\n";
			ssize_t w = write(2, m, sizeof m - 1);
			(void)w;
		}
		_exit(127);
	}
	close(req[0]);
	close(rep[1]);
	close(err[1]);
	if (pid < 0) { close(req[1]); close(rep[0]); close(err[0]); return; }
	fcntl(req[1], F_SETFD, FD_CLOEXEC);
	fcntl(rep[0], F_SETFD, FD_CLOEXEC);
	fcntl(err[0], F_SETFD, FD_CLOEXEC);
	pipe_w = req[1];
	reply_r = rep[0];
	if (pthread_create(&th, 0, relay, (void *)(intptr_t)err[0]) == 0) pthread_detach(th);
	else close(err[0]);
	if (pthread_create(&th, 0, au_thread, 0) == 0) { pthread_detach(th); au_on = 1; }
	xrc_log("xrc: steam: started %s (app %s)\n", tool, xrc_getenv("SteamAppId"));
}

void host_steam_unlock(unsigned n) {
	int full = 0;
	if (pipe_w < 0) { xrc_log("xrc: steam: achievement %u (no Steam helper)\n", n); return; }
	if (!au_on) au_send(n); /* (no thread for them: written here) */
	else {
		pthread_mutex_lock(&au_lock);
		if (!(full = au_n == AU_N)) au_q[au_n++] = n;
		pthread_cond_signal(&au_cv);
		pthread_mutex_unlock(&au_lock);
	}
	if (full) xrc_log("xrc: steam: achievement %u dropped (%d waiting for the helper already)\n", n, AU_N);
	else xrc_log("xrc: steam: achievement %u\n", n);
}
/* a request whole (its line, and a write's bytes) */
static int cl_send(const char *l, const char *data, int size) {
	int ok;
	pthread_mutex_lock(&send_lock);
	ok = send_all(l, strlen(l)) && (!data || send_all(data, (size_t)size));
	pthread_mutex_unlock(&send_lock);
	return ok;
}

/* the cloud through the helper, as on Windows: a reply not there in 20 s (the emulator's start, Steam's) or the helper
 * gone: the cloud is given up on for the run */
static int rd_exact(char *b, size_t n) {
	struct timespec t0, t;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	while (n) {
		struct pollfd p = {reply_r, POLLIN, 0};
		ssize_t got;
		int left;
		clock_gettime(CLOCK_MONOTONIC, &t);
		left = 20000 - (int)((t.tv_sec - t0.tv_sec) * 1000 + (t.tv_nsec - t0.tv_nsec) / 1000000);
		if (left <= 0 || poll(&p, 1, left) <= 0) return 0;
		got = read(reply_r, b, n);
		if (got < 0 && errno == EINTR) continue;
		if (got <= 0) return 0;
		b += got, n -= (size_t)got;
	}
	return 1;
}
static int rd_line(char *b, size_t n) {
	size_t k = 0;
	while (k < n - 1) {
		if (!rd_exact(b + k, 1)) return 0;
		if (b[k] == '\n') break;
		k++;
	}
	b[k] = 0;
	return k < n - 1;
}
static int cl_ready(void) { return !cl_dead && pipe_w >= 0 && reply_r >= 0; }
static int cl_fail(void) { cl_dead = 1; xrc_log("xrc: steam cloud: no reply from the helper: the cloud is not used\n"); return -1; }
static int cl_list(CloudFile *f, int max, int *on) {
	char l[400];
	int n = 0, i, got = 0;
	if (!cl_ready()) return -1;
	pthread_mutex_lock(&lock);
	if (!cl_send("L\n", 0, 0) || !rd_line(l, sizeof l) || sscanf(l, "L %d %d", on, &n) != 2) { pthread_mutex_unlock(&lock); return cl_fail(); }
	for (i = 0; i < n; i++) {
		CloudFile t;
		if (!rd_line(l, sizeof l)) { pthread_mutex_unlock(&lock); return cl_fail(); }
		if (sscanf(l, "%d %lld %259[^\n]", &t.size, &t.time, t.name) == 3 && got < max) f[got++] = t;
	}
	pthread_mutex_unlock(&lock);
	return got;
}
static int cl_read(const char *name, char *buf, int size) {
	char l[400];
	int got = -1;
	if (!cl_ready()) return -1;
	snprintf(l, sizeof l, "R %d %s\n", size, name);
	pthread_mutex_lock(&lock);
	if (!cl_send(l, 0, 0) || !rd_line(l, sizeof l) || sscanf(l, "R %d", &got) != 1 || got > size || (got > 0 && !rd_exact(buf, (size_t)got))) {
		pthread_mutex_unlock(&lock);
		return cl_fail();
	}
	pthread_mutex_unlock(&lock);
	return got;
}
static int cl_write(const char *name, const char *data, int size) {
	char l[400];
	int ok = 0;
	if (!cl_ready()) return 0;
	snprintf(l, sizeof l, "W %d %s\n", size, name);
	pthread_mutex_lock(&lock);
	if (!cl_send(l, data, size) || !rd_line(l, sizeof l) || sscanf(l, "W %d", &ok) != 1) { pthread_mutex_unlock(&lock); cl_fail(); return 0; }
	pthread_mutex_unlock(&lock);
	return ok == 1;
}
/* Steam's folders (its userdata/: the cloud files' copies): regular, Flatpak, Snap -- FEX / Box64 Steam keeps the usual ones */
static int steam_roots(char (*out)[PATHN], int max) {
	static const char *rel[] = {".steam/steam", ".local/share/Steam", ".steam/root", ".var/app/com.valvesoftware.Steam/.local/share/Steam",
	                            ".var/app/com.valvesoftware.Steam/.steam/steam", "snap/steam/common/.local/share/Steam"};
	const char *home = xrc_getenv("HOME");
	int n = 0;
	unsigned k;
	if (!home || !*home) return 0;
	for (k = 0; k < sizeof rel / sizeof rel[0] && n < max; k++) snprintf(out[n++], PATHN, "%s/%s", home, rel[k]);
	return n;
}
#else
void host_steam_start(const char *game_dir) { (void)game_dir; }
void host_steam_unlock(unsigned n) { xrc_log("xrc: steam: achievement %u (no Steam here)\n", n); }
static int cl_ready(void) { return 0; }
static int cl_list(CloudFile *f, int max, int *on) { (void)f; (void)max; (void)on; return -1; }
static int cl_read(const char *name, char *buf, int size) { (void)name; (void)buf; (void)size; return -1; }
static int cl_write(const char *name, const char *data, int size) { (void)name; (void)data; (void)size; return 0; }
/* (no Steam folders: Android) */
static int steam_roots(char (*out)[PATHN], int max) {
	(void)out; (void)max;
	return 0;
}
#endif

/* ============================================================================================ Steam Cloud saves
 * The game keeps its saves (one file, ff13-00.dat: every slot) either in its save folder (%LOCALAPPDATA%\SquareEnix\
 * FinalFantasyXIII\save) or, with Steam Cloud on, only in the cloud (sgw.dll's [2]..[9]: SteamRemoteStorage; Steam keeps
 * their copy in userdata/<account>/<app>/remote/). The port always uses the save folder (sgw [2]: cloud off) and keeps it
 * in step with the cloud instead, so a save made by the original game, or on another PC, is seen here, and one made here
 * goes to the cloud:
 *   at the start (host_steam_cloud_sync, before the game reads its saves): each cloud file newer than the save folder's
 *     (or not there) is copied in, its time kept; each of the folder's newer than the cloud's (or not in it) is sent;
 *   each save written (host_steam_file_written: the game closed a file it wrote in the save folder) is sent.
 * Whatever is replaced (the folder's file, or the cloud's) is kept first in the folder beside it, save_cloud_backup/
 * (<name>.local-<when> / .cloud-<when>). Not only the cloud is looked in: Steam's folders and the original game's save
 * folders too (find_saves, below) -- a save put there by hand (which the API does not list: Steam lists only the files
 * it synced itself) or one Steam has but cannot be asked for (not running; macOS) is found. Sending: only with Steam
 * Cloud on through the API. XRC_STEAM_CLOUD=0 or XRC_NO_STEAM=1: none of it; XRC_STEAM_CLOUD=pull: nothing sent.
 * 12-09 (the user's): NONE of the above by default -- the game reads and writes only its own save folder (and the Save
 * Folders, XRC_SAVE_DIRS, and the shared folder, XRC_SAVE_SHARE); the original game's saves (Steam Cloud's, its own save
 * folder's) come in only by the launcher's Import Saves (launcher/saves.odin), and nothing is sent back. XRC_STEAM_CLOUD=
 * sync (or pull) turns the sync above on again. */
#include <sys/stat.h>
#include <time.h>
#include <utime.h>
#include <errno.h>
#ifdef _WIN32
#include <direct.h>
#include <io.h>
#define MKDIR(p_) _mkdir(p_)
#define SL '\\'
static int file_sync(FILE *f) { return _commit(_fileno(f)) == 0; }
#else
#include <unistd.h>
#define MKDIR(p_) mkdir(p_, 0755)
#define SL '/'
/* (a file system that cannot -- some FUSE ones: as before, unsynced) */
static int file_sync(FILE *f) { return fsync(fileno(f)) == 0 || errno == EINVAL || errno == ENOTSUP || errno == ENOSYS; }
#endif
#define CLOUD_MAX (16 << 20)
static char save_dir[1024];
static int cloud_on; /* sends the saves written */
static int retail_on; /* XRC_STEAM_CLOUD=sync / pull: Steam Cloud and the original game's folders looked in (above) */
static int folder_on; /* Steam not reachable: the saves written go into its remote/ folders instead (rdirs, sync_to_folders) */

static long long file_time(const char *p) {
	struct stat s;
	return stat(p, &s) == 0 && !(s.st_mode & S_IFDIR) ? (long long)s.st_mtime : -1;
}
static char *read_all(const char *p, int *n) {
	FILE *f = fopen(p, "rb");
	long sz;
	char *b;
	if (!f) return 0;
	fseek(f, 0, SEEK_END);
	sz = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (sz < 0 || sz > CLOUD_MAX || !(b = (char *)malloc((size_t)sz + 1))) { fclose(f); return 0; }
	if (fread(b, 1, (size_t)sz, f) != (size_t)sz) { fclose(f); free(b); return 0; }
	fclose(f);
	*n = (int)sz;
	return b;
}
static void mkdirs(const char *p) {
	char t[1024];
	size_t k;
	snprintf(t, sizeof t, "%s", p);
	for (k = 1; t[k]; k++)
		if ((t[k] == '/' || t[k] == '\\') && t[k - 1] != ':') { char c = t[k]; t[k] = 0; MKDIR(t); t[k] = c; }
	MKDIR(t);
}
void host_mkdirs(const char *p) { mkdirs(p); }
/* the file written whole beside it (p.cloudtmp, flushed to the disk), then put in its place in one step -- POSIX: rename
 * over it; Windows: MoveFileEx, written through -- so the old one is there until the new one is, whatever happens; its
 * time set to t (t < 0: now). A .cloudtmp a crash left: tmp_left, at the next sync */
static int write_all(const char *p, const char *d, int n, long long t) {
	char tmp[1100];
	FILE *f;
	snprintf(tmp, sizeof tmp, "%s.cloudtmp", p);
	if (!(f = fopen(tmp, "wb"))) return 0;
	if (fwrite(d, 1, (size_t)n, f) != (size_t)n || (fflush)(f) != 0 || !file_sync(f)) { fclose(f); remove(tmp); return 0; }
	if (fclose(f) != 0) { remove(tmp); return 0; }
#ifdef _WIN32
	if (!MoveFileExA(tmp, p, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) { remove(tmp); return 0; } /* (UTF-8: the exe's manifest) */
#else
	if (rename(tmp, p) != 0) { remove(tmp); return 0; }
#endif
	if (t >= 0) { struct utimbuf u; u.actime = u.modtime = (time_t)t; utime(p, &u); }
	return 1;
}
static int keep_copy(const char *name, const char *d, int n, const char *what) {
	char dir[1100], p[1300], when[32];
	time_t now = time(0);
	struct tm *tm = localtime(&now);
	int ok;
	snprintf(dir, sizeof dir, "%s_cloud_backup", save_dir);
	mkdirs(dir);
	if (!tm || !strftime(when, sizeof when, "%Y%m%d-%H%M%S", tm)) snprintf(when, sizeof when, "%lld", (long long)now);
	snprintf(p, sizeof p, "%s%c%s.%s-%s", dir, SL, name, what, when);
	ok = write_all(p, d, n, -1);
	xrc_log("xrc: steam cloud: %s's %s kept as %s: %s\n", what, name, p, ok ? "ok" : "FAILED");
	return ok;
}
/* a cloud name the save folder can hold (no folders: the game's are ff13-00.dat ...) */
static int name_ok(const char *n) { return *n && *n != '.' && !strpbrk(n, "/\\:") && strlen(n) < 200; }
static int is_save(const char *n) { size_t l = strlen(n); return name_ok(n) && l > 4 && !strcasecmp(n + l - 4, ".dat") && !strstr(n, ".cloudtmp"); }

/* the .cloudtmp files a crash left in a folder (write_all cut short: the file it was to replace is still whole there,
 * or was never there -- what was being copied is still where it came from, and this sync copies it again): never used,
 * removed -- a save's bytes kept first in _cloud_backup (<name>.cloudtmp-<when>) when keep */
static void tmp_left(const char *dir, int keep) {
	DIR *d;
	struct dirent *e;
	if (!(d = opendir(dir))) return;
	while ((e = readdir(d)) != 0) {
		char p[PATHN * 2 + 300], name[260];
		size_t l = strlen(e->d_name);
		int n = 0, kept = 1;
		char *b;
		if (l <= 9 || strcmp(e->d_name + l - 9, ".cloudtmp") || l - 9 >= sizeof name) continue;
		snprintf(p, sizeof p, "%s%c%s", dir, SL, e->d_name);
		memcpy(name, e->d_name, l - 9);
		name[l - 9] = 0;
		if (keep && is_save(name) && (b = read_all(p, &n)) != 0) { if (n > 0) kept = keep_copy(name, b, n, "cloudtmp"); free(b); }
		xrc_log("xrc: steam cloud: %s, left by a write cut short: %s\n", p, !kept ? "kept (no copy could be made)" : remove(p) == 0 ? "removed" : "cannot be removed");
	}
	closedir(d);
}

/* a cloud file (its bytes d, n; its time t) into the save folder when it differs: 1 copied in, 0 the same (its time set
 * to t), -1 not (a local file there that cannot be read is never replaced: it could not be kept first) */
static int take_failed; /* (a copy into the save folder could not be written: the fallback, below) */
static int take_in(const char *name, const char *d, int n, long long t, const char *from) {
	char lp[1300];
	int ln = 0, same;
	char *l;
	struct stat ls;
	snprintf(lp, sizeof lp, "%s%c%s", save_dir, SL, name);
	l = read_all(lp, &ln);
	if (!l && stat(lp, &ls) == 0) { /* (there but unreadable: its permissions, a lock, over CLOUD_MAX) */
		xrc_log("xrc: steam cloud: %s is there but cannot be read (%lld bytes): not replaced by %s's\n", lp, (long long)ls.st_size, from);
		take_failed = 1;
		return -1;
	}
	same = l && ln == n && !memcmp(l, d, (size_t)n);
	if (same) { struct utimbuf u; u.actime = u.modtime = (time_t)t; utime(lp, &u); free(l); return 0; } /* (the same: its time the copy's) */
	if (l) keep_copy(name, l, ln, "local");
	free(l);
	if (!write_all(lp, d, n, t)) { xrc_log("xrc: steam cloud: cannot write %s\n", lp); take_failed = 1; return -1; }
	xrc_log("xrc: steam cloud: %s (%d bytes) copied in from %s\n", name, n, from);
	return 1;
}
static void send_out(const char *name, const char *d, int n, int have_cloud, int cloud_n) {
	if (n <= 0) return; /* (an empty file: not a save) */
	if (have_cloud && cloud_n > 0 && cloud_n <= CLOUD_MAX) { /* (the cloud's copy kept first) */
		char *c = (char *)malloc((size_t)cloud_n);
		int got = c ? cl_read(name, c, cloud_n) : -1;
		if (c && got == n && n >= 0 && !memcmp(c, d, (size_t)n)) { free(c); return; } /* (the same) */
		if (got > 0) keep_copy(name, c, got, "cloud");
		free(c);
	}
	xrc_log("xrc: steam cloud: %s (%d bytes) sent to the cloud: %s\n", name, n, cl_write(name, d, n) ? "ok" : "FAILED");
}

/* ---- where saves may be found (the newest copy of each wins: copied into the save folder when newer than its own)
 *   Steam Cloud through the API (Steam running, cloud on);
 *   Steam's userdata folders (every Steam folder found, every account, every app ID -- the regional editions'
 *     included, whatever their ID): <app>/remote/, and <app>/ and the account's folder itself (a file put there by
 *     hand);
 *   the original game's own save folders: %LOCALAPPDATA%\SquareEnix\FinalFantasyXIII\save (Windows) and Proton's
 *     (steamapps/compatdata/<app>/pfx/.../AppData/Local/SquareEnix/FinalFantasyXIII/save, every Steam library found).
 * A file there is taken for a save when it is ff13-NN.dat in a folder of the game's (its app ID, 292120, the original's
 * save folders), else when it is a .dat of the save's size (SAVE_SIZE: every save file is that size) -- one not named
 * ff13-NN.dat (renamed by hand) is taken for ff13-00.dat. Its time: its modified time -- in a Save Folder the player
 * listed (XRC_SAVE_DIRS) when it arrived there instead (the later of its modified and created / changed times: a copy
 * put there keeps the modified time of the original, and is meant to be used). Not in the others: a restore (rsync,
 * cp -a, tar), a chmod or a Windows Explorer copy (ctime there: the creation time) would make an old copy look new, and
 * it would replace a newer save. A copy brought in keeps its own modified time (mt), so it goes to the cloud only when
 * that is newer than the cloud's. Each found is logged. */
#define SAVE_SIZE 300600
/* path "": Steam Cloud (API); t: its time as compared (above), mt: its modified time; took: it is the save folder's now */
typedef struct { char name[32]; char path[PATHN * 2]; long long t, mt; int size, took; } Cand;
#define NCAND 128 /* (save names: ff13-00 .. ff13-99 and others -- was 16: a player with 20 saves lost 4, 11-24) */
static Cand cand[NCAND];
static int ncand, nlooked;

static int game_name(const char *n) { /* ff13-NN.dat */
	return strlen(n) == 11 && !strncasecmp(n, "ff13-", 5) && n[5] >= '0' && n[5] <= '9' && n[6] >= '0' && n[6] <= '9' && !strcasecmp(n + 7, ".dat");
}
static long long arrival_time(const struct stat *s) { return (long long)(s->st_mtime > s->st_ctime ? s->st_mtime : s->st_ctime); }
static const char *when_s(long long t, char *b, size_t n) {
	time_t tt = (time_t)t;
	struct tm *tm = t > 0 ? localtime(&tt) : 0;
	if (!tm || !strftime(b, n, "%Y-%m-%d %H:%M:%S", tm)) snprintf(b, n, "%lld", t);
	return b;
}
static void offer(const char *name, const char *path, long long t, long long mt, int size) {
	int i;
	char w[40], w2[40];
	if (t != mt) xrc_log("xrc: steam cloud: found %s (%d bytes, arrived %s, modified %s) in %s\n", name, size, when_s(t, w, sizeof w), when_s(mt, w2, sizeof w2), path);
	else xrc_log("xrc: steam cloud: found %s (%d bytes, %s) in %s\n", name, size, when_s(t, w, sizeof w), path[0] ? path : "Steam Cloud");
	for (i = 0; i < ncand && strcasecmp(cand[i].name, name); i++) {}
	if (i == ncand) { if (ncand == NCAND) { xrc_log("xrc: steam cloud: more than %d save names: %s not taken\n", NCAND, name); return; } ncand++; cand[i].t = -1; }
	if (t <= cand[i].t) return;
	snprintf(cand[i].name, sizeof cand[i].name, "%s", name);
	snprintf(cand[i].path, sizeof cand[i].path, "%s", path);
	cand[i].t = t;
	cand[i].mt = mt;
	cand[i].size = size;
	cand[i].took = 0;
}
static int same_dir(const char *a, const char *b) {
	for (; *a && *b; a++, b++) {
		char x = *a == '\\' ? '/' : (char)(*a | 32), y = *b == '\\' ? '/' : (char)(*b | 32);
		if (x != y) return 0;
	}
	return !*a && !*b;
}
/* the saves in a folder; known: one of the game's (any ff13-NN.dat), else only files of the save's size. Dated by their
 * modified time, by their arrival in a listed Save Folder (scan_listed: by_arrival) */
static int by_arrival;
static void scan_dir(const char *dir, int known) {
	DIR *d;
	struct dirent *e;
	if (same_dir(dir, save_dir) || !(d = opendir(dir))) return;
	nlooked++;
	while ((e = readdir(d)) != 0) {
		char p[PATHN * 2];
		struct stat s;
		size_t l = strlen(e->d_name);
		long long t;
		if (l < 5 || strcasecmp(e->d_name + l - 4, ".dat") || strstr(e->d_name, ".cloudtmp")) continue;
		snprintf(p, sizeof p, "%s%c%s", dir, SL, e->d_name);
		if (stat(p, &s) != 0 || (s.st_mode & S_IFDIR) || s.st_size <= 0 || s.st_size > CLOUD_MAX) continue;
		t = by_arrival ? arrival_time(&s) : (long long)s.st_mtime;
		if (game_name(e->d_name) && (known || s.st_size == SAVE_SIZE)) offer(e->d_name, p, t, (long long)s.st_mtime, (int)s.st_size);
		else if (s.st_size == SAVE_SIZE) offer("ff13-00.dat", p, t, (long long)s.st_mtime, (int)s.st_size); /* (renamed) */
	}
	closedir(d);
}
/* Steam's remote/ folders of the game seen by scan_userdata (they exist: Steam made them): when the cloud cannot be
 * reached through the API (Steam not running), the saves written here are put there instead -- Steam sends them at its
 * next start, as it does a file changed while it was offline (sync_to_folders) */
static char rdirs[8][PATHN * 2];
static int nrdirs;
static int opendir_ok(const char *p) { DIR *d = opendir(p); if (d) closedir(d); return d != 0; }
static int is_digits(const char *s) { return *s && strspn(s, "0123456789") == strlen(s); }
/* Steam's userdata/<account>/<app>/remote (and <app>/, <account>/) */
static void scan_userdata(const char *root, const char *app) {
	char ud[PATHN + 16];
	DIR *d, *d2;
	struct dirent *e, *e2;
	snprintf(ud, sizeof ud, "%s%cuserdata", root, SL);
	if (!(d = opendir(ud))) return;
	while ((e = readdir(d)) != 0) {
		char acct[PATHN * 2];
		if (!is_digits(e->d_name)) continue;
		if (host_save_account_sub() && strcmp(host_save_account_sub() + 6, e->d_name) != 0) continue; /* (saves per Steam account: its own only) */
		snprintf(acct, sizeof acct, "%s%c%s", ud, SL, e->d_name);
		scan_dir(acct, 0);
		if (!(d2 = opendir(acct))) continue;
		while ((e2 = readdir(d2)) != 0) {
			char ap[PATHN * 2], rp[PATHN * 2];
			int known;
			if (!is_digits(e2->d_name)) continue;
			known = !strcmp(e2->d_name, app) || !strcmp(e2->d_name, "292120");
			snprintf(ap, sizeof ap, "%s%c%s", acct, SL, e2->d_name);
			snprintf(rp, sizeof rp, "%s%cremote", ap, SL);
			if (known && nrdirs < 8 && opendir_ok(rp)) snprintf(rdirs[nrdirs++], sizeof rdirs[0], "%s", rp);
			scan_dir(rp, known);
			scan_dir(ap, known);
		}
		closedir(d2);
	}
	closedir(d);
}
/* Proton's save folders for the original game: <steamapps>/compatdata/<app>/pfx/drive_c/users/<user>/AppData/Local/... */
static void scan_compat(const char *steamapps) {
	char cd[PATHN + 16];
	DIR *d, *d2;
	struct dirent *e, *e2;
	snprintf(cd, sizeof cd, "%s%ccompatdata", steamapps, SL);
	if (!(d = opendir(cd))) return;
	while ((e = readdir(d)) != 0) {
		char users[PATHN * 2];
		if (!is_digits(e->d_name)) continue;
		snprintf(users, sizeof users, "%s%c%s%cpfx%cdrive_c%cusers", cd, SL, e->d_name, SL, SL, SL);
		if (!(d2 = opendir(users))) continue;
		while ((e2 = readdir(d2)) != 0) {
			char p[PATHN * 2 + 128];
			if (e2->d_name[0] == '.') continue;
			snprintf(p, sizeof p, "%s%c%s%cAppData%cLocal%cSquareEnix%cFinalFantasyXIII%csave", users, SL, e2->d_name, SL, SL, SL, SL, SL);
			scan_dir(p, 1);
		}
		closedir(d2);
	}
	closedir(d);
}
/* the Steam folders, each once: the install's own first (<root>/steamapps/common/<install>), then steam_roots' */
static char roots[8][PATHN];
static int nroots;
static void find_roots(const char *game_dir) {
	char r[8][PATHN];
	int n = 0, k, i, j;
	const char *s;
	if ((s = strstr(game_dir, "steamapps")) != 0) {
		snprintf(r[n], PATHN, "%.*s", (int)(s - game_dir - 1 > 0 ? s - game_dir - 1 : 0), game_dir);
		if (r[n][0]) n++;
	}
	k = steam_roots(r + n, 8 - n);
	n += k > 0 ? k : 0;
	for (nroots = i = 0; i < n; i++) {
		for (j = 0; j < nroots && !same_dir(r[i], roots[j]); j++) {}
		if (j == nroots) snprintf(roots[nroots++], PATHN, "%s", r[i]);
	}
}
/* ============================================================================================ saves per Steam account
 * XRC_SAVE_PER_ACCOUNT=1 (the launcher's Options > Saves "Saves per Steam Account", WhiteRecomp #68): each Steam account
 * that plays on this computer gets its own save folder, steam_<account id> inside the game's save folder (hle_kernel32_io.c
 * host_path puts every path of the game's save folder there). The account: the one signed in to Steam now (Windows: the
 * registry's HKCU\Software\Valve\Steam\ActiveProcess ActiveUser; Linux / macOS: registry.vdf's), else the one that signed
 * in last (config/loginusers.vdf: "MostRecent" "1"). None found: the shared save folder, as without the switch. The
 * first account folder made gets a copy of the shared folder's saves (the player who turns it on keeps playing); the
 * others start empty -- Import Saves (the launcher) brings each account's Steam Cloud saves into its own. */
#ifndef _WIN32
static unsigned acct_from_vdf_active(const char *root) {
	char p[PATHN + 32], buf[8192];
	FILE *f;
	size_t n;
	const char *k;
	snprintf(p, sizeof p, "%s%cregistry.vdf", root, SL);
	if (!(f = fopen(p, "rb"))) { /* (~/.steam/registry.vdf sits beside ~/.steam/steam) */
		snprintf(p, sizeof p, "%s%c..%cregistry.vdf", root, SL, SL);
		if (!(f = fopen(p, "rb"))) return 0;
	}
	n = fread(buf, 1, sizeof buf - 1, f);
	fclose(f);
	buf[n] = 0;
	if (!(k = strstr(buf, "\"ActiveUser\""))) return 0;
	k += 12;
	while (*k && *k != '"') k++;
	return *k ? (unsigned)strtoul(k + 1, 0, 10) : 0u;
}
#endif
static unsigned acct_from_loginusers(const char *root) {
	char p[PATHN + 32];
	static char buf[65536];
	FILE *f;
	size_t n;
	char *q, *best = 0;
	snprintf(p, sizeof p, "%s%cconfig%cloginusers.vdf", root, SL, SL);
	if (!(f = fopen(p, "rb"))) return 0;
	n = fread(buf, 1, sizeof buf - 1, f);
	fclose(f);
	buf[n] = 0;
	/* "users" { "7656119xxxxxxxxxx" { ... "MostRecent" "1" ... } ... }: the id of the block with MostRecent 1 */
	for (q = buf; (q = strstr(q, "\"7656119")) != 0; q++) {
		char *end = strchr(q + 1, '}'), *mr = strstr(q, "\"MostRecent\"");
		if (mr && end && mr < end) {
			char *v = mr + 12;
			while (*v && *v != '"') v++;
			if (*v == '"' && v[1] == '1') { best = q; break; }
		}
	}
	if (!best) return 0;
	{
		unsigned long long id = strtoull(best + 1, 0, 10);
		return id > 76561197960265728ull ? (unsigned)(id - 76561197960265728ull) : 0u;
	}
}
unsigned host_steam_account(void) {
	char r[8][PATHN];
	int n, i;
	unsigned id = 0;
#ifdef _WIN32
	{
		DWORD v = 0, k = sizeof v, t;
		if (RegGetValueA(HKEY_CURRENT_USER, "Software\\Valve\\Steam\\ActiveProcess", "ActiveUser", RRF_RT_REG_DWORD, &t, &v, &k) == ERROR_SUCCESS && v) return (unsigned)v;
	}
#endif
	n = steam_roots(r, 8);
#ifndef _WIN32
	for (i = 0; i < n && !id; i++) id = acct_from_vdf_active(r[i]);
#endif
	for (i = 0; i < n && !id; i++) id = acct_from_loginusers(r[i]);
	return id;
}
static char acct_sub[32];
static int acct_state = -1; /* -1 not decided, 0 shared folder, 1 acct_sub */
const char *host_save_account_sub(void) {
	if (acct_state < 0) {
		const char *e = xrc_getenv("XRC_SAVE_PER_ACCOUNT");
		unsigned id;
		acct_state = 0;
		if (!e || !*e || *e == '0') return 0;
		if (!(id = host_steam_account())) {
			xrc_log("xrc: saves: per Steam account: no Steam account found (Steam not installed, or never signed in): the shared save folder\n");
			return 0;
		}
		snprintf(acct_sub, sizeof acct_sub, "steam_%u", id);
		acct_state = 1;
		xrc_log("xrc: saves: per Steam account: account %u, save folder ...%csave%c%s\n", id, SL, SL, acct_sub);
	}
	return acct_state > 0 ? acct_sub : 0;
}
/* (hle_kernel32_io.c, once the account's folder is known: base = the shared save folder) the first account folder made
 * gets a copy of the shared folder's saves */
void host_save_account_seed(const char *base) {
	char own[PATHN * 2];
	DIR *d;
	struct dirent *e;
	int others = 0, copied = 0;
	if (acct_state <= 0) return;
	snprintf(own, sizeof own, "%s%c%s", base, SL, acct_sub);
	if (opendir_ok(own)) return;
	if ((d = opendir(base))) {
		while ((e = readdir(d)) != 0) if (!strncmp(e->d_name, "steam_", 6)) others = 1;
		closedir(d);
	}
	mkdirs(own);
	if (others || !(d = opendir(base))) { xrc_log("xrc: saves: per Steam account: a new save folder for this account (empty)\n"); return; }
	while ((e = readdir(d)) != 0) {
		char sp[PATHN * 3], dp[PATHN * 3], buf[65536];
		size_t l = strlen(e->d_name), k;
		FILE *in, *out;
		if (l < 5 || strcasecmp(e->d_name + l - 4, ".dat") != 0) continue;
		snprintf(sp, sizeof sp, "%s%c%s", base, SL, e->d_name);
		snprintf(dp, sizeof dp, "%s%c%s", own, SL, e->d_name);
		if (!(in = fopen(sp, "rb"))) continue;
		if (!(out = fopen(dp, "wb"))) { fclose(in); continue; }
		while ((k = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, k, out);
		fclose(in);
		if (fclose(out) == 0) copied++;
	}
	closedir(d);
	xrc_log("xrc: saves: per Steam account: the first account folder: %d save file%s copied in from the shared save folder\n", copied, copied == 1 ? "" : "s");
}
/* Wine prefixes (Linux, macOS): CrossOver's and Whisky's bottles, Bottles', ~/.wine -- the original game run there keeps
 * its saves in the prefix's AppData (or XP-style Local Settings/Application Data), and a Windows Steam there its
 * userdata (and Proton-style compatdata) */
#ifndef _WIN32
static void scan_prefix(const char *pfx, const char *app) {
	static const char *steam[] = {"drive_c/Program Files (x86)/Steam", "drive_c/Program Files/Steam"};
	char users[PATHN * 2];
	DIR *d;
	struct dirent *e;
	unsigned k;
	snprintf(users, sizeof users, "%s/drive_c/users", pfx);
	if ((d = opendir(users)) != 0) {
		while ((e = readdir(d)) != 0) {
			char p[PATHN * 2 + 128];
			if (e->d_name[0] == '.') continue;
			snprintf(p, sizeof p, "%s/%s/AppData/Local/SquareEnix/FinalFantasyXIII/save", users, e->d_name);
			scan_dir(p, 1);
			snprintf(p, sizeof p, "%s/%s/Local Settings/Application Data/SquareEnix/FinalFantasyXIII/save", users, e->d_name);
			scan_dir(p, 1);
		}
		closedir(d);
	}
	for (k = 0; k < sizeof steam / sizeof steam[0]; k++) {
		char s[PATHN * 2 + 64];
		snprintf(s, sizeof s, "%s/%s", pfx, steam[k]);
		scan_userdata(s, app);
		snprintf(s, sizeof s, "%s/%s/steamapps", pfx, steam[k]);
		scan_compat(s);
	}
}
static void scan_prefixes(const char *app) {
#ifdef __APPLE__
	static const char *bottles[] = {"Library/Application Support/CrossOver/Bottles", "Library/Containers/com.isaacmarovitz.Whisky/Bottles"};
#else
	static const char *bottles[] = {".local/share/bottles/bottles", ".var/app/com.usebottles.bottles/data/bottles/bottles"};
#endif
	const char *home = xrc_getenv("HOME");
	char p[PATHN * 2];
	unsigned k;
	if (!home || !*home) return;
	snprintf(p, sizeof p, "%s/.wine", home);
	scan_prefix(p, app);
	for (k = 0; k < sizeof bottles / sizeof bottles[0]; k++) {
		DIR *d;
		struct dirent *e;
		snprintf(p, sizeof p, "%s/%s", home, bottles[k]);
		if (!(d = opendir(p))) continue;
		while ((e = readdir(d)) != 0) {
			char b[PATHN * 2 + 256];
			if (e->d_name[0] == '.') continue;
			snprintf(b, sizeof b, "%s/%s", p, e->d_name);
			scan_prefix(b, app);
		}
		closedir(d);
	}
}
#endif
/* the original game's own save folders: %LOCALAPPDATA%\SquareEnix\FinalFantasyXIII\save (Windows) and Proton's
 * (every Steam library's compatdata) */
static void scan_original(void) {
	char p[PATHN * 2];
	int i;
	for (i = 0; i < nroots; i++) {
		snprintf(p, sizeof p, "%s%csteamapps", roots[i], SL);
		scan_compat(p);
	}
#ifdef _WIN32
	{
		const char *s = xrc_getenv("LOCALAPPDATA");
		if (s && *s) {
			snprintf(p, sizeof p, "%s\\SquareEnix\\FinalFantasyXIII\\save", s);
			scan_dir(p, 1);
		}
	}
#endif
}
/* XRC_SAVE_DIRS: more folders, "|" between them (the launcher's Features & Mods > Save Folders): each one's own .dat files
 * (not its subfolders'), taken as the game's folders are -- ff13-NN.dat of any size, another .dat of the save's size as
 * ff13-00.dat -- but dated by when they arrived there (above) */
static void scan_listed(void) {
	const char *e = xrc_getenv("XRC_SAVE_DIRS");
	by_arrival = 1;
	while (e && *e) {
		const char *bar = strchr(e, '|');
		size_t l = bar ? (size_t)(bar - e) : strlen(e);
		char d[PATHN];
		int before = nlooked;
		if (l > 0 && l < sizeof d) {
			memcpy(d, e, l); d[l] = 0;
			scan_dir(d, 1);
			if (nlooked == before && !same_dir(d, save_dir)) xrc_log("xrc: steam cloud: the save folder %s (XRC_SAVE_DIRS) cannot be opened\n", d);
		}
		e = bar ? bar + 1 : 0;
	}
	by_arrival = 0;
}
/* XRC_SAVE_SHARE: a folder the player can reach -- on Android (its default there: SHARE_DEFAULT) the app's own folder
 * (Android/data/<package>) cannot be written, nor on newer Androids even read, by the phone's file managers or a PC over
 * USB. Its .dat files are taken in as a Save Folder's (by when they arrived), and every save the game has or writes is
 * copied into it (share_out: a different one there replaced, kept first in _cloud_backup as <name>.shared-<when>), so
 * the saves can be copied off the phone and others put on it. Unset (other platforms), empty or 0: none. Android also
 * takes in the saves at the top of the internal storage and in its Download folder (files of the save's size only) */
#ifdef __ANDROID__
#define SHARE_DEFAULT "/storage/emulated/0/WhiteRecomp Saves"
#endif
static char share_dir[PATHN * 2];
static void share_init(void) {
	const char *e = xrc_getenv("XRC_SAVE_SHARE");
#ifdef SHARE_DEFAULT
	if (!e) e = SHARE_DEFAULT;
#endif
	share_dir[0] = 0;
	if (!e || !*e || !strcmp(e, "0") || same_dir(e, save_dir)) return;
	snprintf(share_dir, sizeof share_dir, "%s", e);
	mkdirs(share_dir);
	if (!opendir_ok(share_dir)) { xrc_log("xrc: saves: the shared save folder %s cannot be opened or made (Android: the app has no access to the storage)\n", share_dir); share_dir[0] = 0; }
	else xrc_log("xrc: saves: the shared save folder is %s: saves put there are taken in, and the game's saves are copied there\n", share_dir);
}
static void scan_shared(void) {
	by_arrival = 1;
	if (share_dir[0]) scan_dir(share_dir, 1);
#ifdef __ANDROID__
	scan_dir("/storage/emulated/0", 0);
	scan_dir("/storage/emulated/0/Download", 0);
#endif
	by_arrival = 0;
}
/* the save folder's saves (only: that one) copied into the shared folder where it has none or a different one */
static void share_out(const char *only) {
	DIR *d;
	struct dirent *de;
	if (!share_dir[0] || !save_dir[0] || !(d = opendir(save_dir))) return;
	while ((de = readdir(d)) != 0) {
		char lp[PATHN * 2 + 40], sp[PATHN * 2 + 40], *l, *r;
		int ln = 0, rn = 0;
		long long lt;
		if (!game_name(de->d_name) || (only && strcasecmp(only, de->d_name))) continue;
		snprintf(lp, sizeof lp, "%s%c%s", save_dir, SL, de->d_name);
		snprintf(sp, sizeof sp, "%s%c%s", share_dir, SL, de->d_name);
		if ((lt = file_time(lp)) < 0 || !(l = read_all(lp, &ln))) continue;
		if (ln <= 0) { free(l); continue; }
		r = read_all(sp, &rn);
		if (r && rn == ln && !memcmp(r, l, (size_t)ln)) { free(r); free(l); continue; } /* (the same) */
		if (r) keep_copy(de->d_name, r, rn, "shared");
		free(r);
		xrc_log("xrc: saves: %s (%d bytes) copied to the shared save folder: %s\n", de->d_name, ln, write_all(sp, l, ln, lt) ? "ok" : "FAILED");
		free(l);
	}
	closedir(d);
}
static void find_saves(const char *app) {
	int i;
	for (i = 0; i < nroots; i++) scan_userdata(roots[i], app);
	scan_original();
#ifndef _WIN32
	scan_prefixes(app);
#endif
	scan_listed();
	scan_shared();
}


/* the save folder's saves (only: one name) into Steam's remote/ folders where theirs are older or missing -- Steam not
 * running, so not through the API. What is replaced is kept first (save_cloud_backup/<name>.steamfolder-<when>); the
 * time kept, so the copy is not newer than the save it is. */
static void sync_to_folders(const char *only) {
	DIR *d;
	struct dirent *de;
	int i;
	if (!(d = opendir(save_dir))) return;
	while ((de = readdir(d)) != 0) {
		char lp[1300];
		long long lt;
		int ln = 0;
		char *l;
		if (!game_name(de->d_name) || (only && strcasecmp(only, de->d_name))) continue;
		snprintf(lp, sizeof lp, "%s%c%s", save_dir, SL, de->d_name);
		if ((lt = file_time(lp)) < 0 || !(l = read_all(lp, &ln))) continue;
		if (ln <= 0) { free(l); continue; }
		for (i = 0; i < nrdirs; i++) {
			char rp[PATHN * 2 + 64];
			int rn = 0;
			char *r;
			long long rt;
			snprintf(rp, sizeof rp, "%s%c%s", rdirs[i], SL, de->d_name);
			rt = file_time(rp);
			if (rt >= 0 && lt <= rt + 2) continue; /* (Steam's is as new) */
			r = read_all(rp, &rn);
			if (r && rn == ln && !memcmp(r, l, (size_t)ln)) { free(r); continue; }
			if (r) keep_copy(de->d_name, r, rn, "steamfolder");
			free(r);
			xrc_log("xrc: steam cloud: %s (%d bytes) put in %s: %s\n", de->d_name, ln, rdirs[i], write_all(rp, l, ln, lt) ? "ok" : "FAILED");
		}
		free(l);
	}
	closedir(d);
}

/* ---- the fallback: the save folder cannot be used (it cannot be opened, made or written -- e.g. a path the system
 * cannot spell -- or a save could not be copied into it). The saves are then read where they were found, in place (the
 * newest copy of each: cand[] -- the Steam folders, the Save Folders, the original game's folder), and the game's view of
 * its save folder is all of them together with the fallback folder's (hle_kernel32_io.c: CreateFileA, FindFirstFileA
 * ...). The saves the game makes go into the fallback folder: the original game's own save folder (Windows:
 * %LOCALAPPDATA%\SquareEnix\FinalFantasyXIII\save), else the first Save Folder (XRC_SAVE_DIRS) outside Steam's userdata
 * that can be written; none: they cannot be made (the saves found still load). A folder that does not exist is skipped. */
static int fb_on;
static char fb_write[PATHN * 2];
static int dir_writable(const char *p) {
	char t[PATHN * 2 + 40];
	if (!opendir_ok(p)) return 0;
	snprintf(t, sizeof t, "%s%cwhiterecomp_write_test.tmp", p, SL);
	if (!write_all(t, "x", 1, -1)) return 0;
	remove(t);
	return 1;
}
static int try_fb(const char *p) {
	if (!p || !*p || same_dir(p, save_dir)) return 0;
	mkdirs(p);
	if (!dir_writable(p)) return 0;
	snprintf(fb_write, sizeof fb_write, "%s", p);
	return 1;
}
static void fb_start(const char *why) {
	const char *e = xrc_getenv("XRC_SAVE_DIRS");
	int i;
	if (fb_on) return;
	fb_on = 1;
	fb_write[0] = 0;
	if (share_dir[0]) try_fb(share_dir); /* (the shared folder first: the player can reach it) */
#ifdef _WIN32
	if (retail_on) { /* (not without the sync: the original game's folder is never written then) */
		const char *s = xrc_getenv("LOCALAPPDATA");
		char p[PATHN * 2];
		if (s && *s) { snprintf(p, sizeof p, "%s\\SquareEnix\\FinalFantasyXIII\\save", s); try_fb(p); }
	}
#endif
	while (!fb_write[0] && e && *e) {
		char d[PATHN * 2], low[PATHN * 2];
		size_t n = strcspn(e, "|"), k;
		if (n && n < sizeof d) {
			memcpy(d, e, n); d[n] = 0;
			for (k = 0; k <= n; k++) low[k] = d[k] == '\\' ? '/' : (char)tolower((unsigned char)d[k]);
			if (!strstr(low, "/userdata/")) try_fb(d); /* (not Steam's own folders: Steam keeps those) */
		}
		e += n + (e[n] == '|');
	}
	xrc_log("xrc: saves: %s: the saves are read where they were found; new saves go into %s\n", why, fb_write[0] ? fb_write : "(no folder that can be written: none can be made)");
	if (fb_write[0]) tmp_left(fb_write, 1);
	/* (a save only in Steam Cloud, not in a folder: brought into the fallback folder, to be read there) */
	for (i = 0; i < ncand; i++) {
		char lp[PATHN * 2 + 40], *b;
		int got;
		if (cand[i].path[0] || !fb_write[0]) continue;
		snprintf(lp, sizeof lp, "%s%c%s", fb_write, SL, cand[i].name);
		if (file_time(lp) >= cand[i].t) { snprintf(cand[i].path, sizeof cand[i].path, "%s", lp); continue; }
		b = cand[i].size > 0 && cand[i].size <= CLOUD_MAX ? (char *)malloc((size_t)cand[i].size) : 0;
		got = b ? cl_read(cand[i].name, b, cand[i].size) : -1;
		if (got == cand[i].size && write_all(lp, b, got, cand[i].t)) snprintf(cand[i].path, sizeof cand[i].path, "%s", lp);
		free(b);
	}
	for (i = 0; i < ncand; i++) if (cand[i].path[0]) xrc_log("xrc: saves: %s read from %s\n", cand[i].name, cand[i].path);
}
int host_saves_fallback(void) { return fb_on; }
const char *host_save_folder(void) { return save_dir; }
const char *host_save_write_dir(void) { return fb_on && fb_write[0] ? fb_write : 0; }
const char *host_save_source(const char *name) {
	int i;
	for (i = 0; i < ncand; i++) if (!strcasecmp(cand[i].name, name)) return cand[i].path[0] ? cand[i].path : 0;
	return 0;
}
const char *host_save_found(int i) { return i >= 0 && i < ncand ? cand[i].name : 0; }

void host_steam_cloud_sync(const char *game_dir, const char *dir) {
	const char *e = xrc_getenv("XRC_STEAM_CLOUD"), *ns = xrc_getenv("XRC_NO_STEAM");
	static CloudFile f[NCAND];
	int n, on = 0, i;
	DIR *d;
	struct dirent *de;
	char w[40];
	int no_steam = ns && *ns && *ns != '0';
	if (e && *e == '0') return;
	retail_on = e && (!strcmp(e, "sync") || !strcmp(e, "pull") || !strcmp(e, "1"));
	snprintf(save_dir, sizeof save_dir, "%s", dir);
	mkdirs(save_dir);
	if (!opendir_ok(save_dir)) xrc_log("xrc: saves: the game's save folder %s cannot be opened or made: no save can be loaded or made (a path with characters outside the Windows code page?)\n", save_dir);
	else xrc_log("xrc: saves: the game's save folder is %s\n", save_dir);
	share_init(); /* (XRC_SAVE_SHARE; Android: its default) */
	{ /* (the .cloudtmp files of a write a crash cut short: its backups' first -- a save's is kept there) */
		char bd[1100];
		snprintf(bd, sizeof bd, "%s_cloud_backup", save_dir);
		tmp_left(bd, 0);
		tmp_left(save_dir, 1);
	}
	/* Steam Integration off (XRC_NO_STEAM): no Steam API, nothing sent -- but the saves in Steam's folders (userdata/<account>/
	 * <app>/remote: the cloud's copies) are still looked for and copied in (before, nothing was: a player with Steam off,
	 * or Steam not running, never got their cloud saves) */
	if (!retail_on) xrc_log("xrc: saves: only the game's own save folder is used (Steam Cloud and the original game's save folder are not read or written: the launcher's Import Saves brings their saves in)\n");
	else if (no_steam) xrc_log("xrc: steam cloud: Steam Integration is off: the saves in Steam's folders are copied in, nothing is sent\n");
	n = retail_on && !no_steam && cl_ready() ? cl_list(f, NCAND, &on) : -1;
	if (n >= 0 && !on) xrc_log("xrc: steam cloud: off (Steam's setting, for the account or the game): saves are not sent\n");
	if (n < 0 || !on) n = 0;
	else {
		cloud_on = retail_on && !(e && !strcmp(e, "pull")); /* (XRC_STEAM_CLOUD=pull: copied in, nothing sent) */
		xrc_log("xrc: steam cloud: on, %d file%s there%s\n", n, n == 1 ? "" : "s", cloud_on ? "" : " (pull only: nothing is sent)");
	}
	ncand = nlooked = nrdirs = 0;
	if (retail_on) {
		const char *app;
		find_roots(game_dir);
		app = host_steam_app_id(game_dir);
		for (i = 0; i < n; i++) if (game_name(f[i].name)) offer(f[i].name, "", f[i].time, f[i].time, f[i].size);
		find_saves(app);
	} else { scan_listed(); scan_shared(); } /* (the Save Folders and the shared folder only) */
	for (i = 0; i < nrdirs; i++) tmp_left(rdirs[i], 0); /* (Steam's remote/ folders: copies of the save folder's) */
	xrc_log("xrc: steam cloud: looked in %d Steam / original-game folders\n", nlooked);
	if (!dir_writable(save_dir)) fb_start("the game's save folder cannot be opened or written");
	take_failed = 0;
	for (i = 0; i < ncand && !fb_on; i++) {
		char lp[1300];
		long long lt;
		snprintf(lp, sizeof lp, "%s%c%s", save_dir, SL, cand[i].name);
		lt = file_time(lp);
		{ /* (a local file not of the save's size -- not a save the game can use -- never wins over one that is: kept in _cloud_backup) */
			struct stat ls;
			if (lt >= 0 && cand[i].size == SAVE_SIZE && stat(lp, &ls) == 0 && ls.st_size != SAVE_SIZE) { xrc_log("xrc: steam cloud: %s: the save folder's is %lld bytes, not a save: replaced\n", cand[i].name, (long long)ls.st_size); lt = -1; }
		}
		if (lt >= 0 && cand[i].t <= lt) {
			xrc_log("xrc: steam cloud: %s: the save folder's (%s) is the newest\n", cand[i].name, when_s(lt, w, sizeof w));
			continue;
		}
		{
			int got = -1;
			char *b = 0;
			if (!cand[i].path[0]) {
				b = cand[i].size > 0 && cand[i].size <= CLOUD_MAX ? (char *)malloc((size_t)cand[i].size) : 0;
				got = b ? cl_read(cand[i].name, b, cand[i].size) : -1;
			} else b = read_all(cand[i].path, &got);
			/* (its modified time kept: a copy that arrived late never looks newer than it is -- to the cloud, below) */
			if (b && got == cand[i].size) cand[i].took = take_in(cand[i].name, b, got, cand[i].mt, cand[i].path[0] ? cand[i].path : "Steam Cloud") >= 0;
			else xrc_log("xrc: steam cloud: cannot read %s (%d of %d bytes)\n", cand[i].path[0] ? cand[i].path : cand[i].name, got, cand[i].size);
			free(b);
		}
	}
	if (take_failed) fb_start("a save could not be copied into the game's save folder");
	if (!fb_on) share_out(0); /* (the shared folder, XRC_SAVE_SHARE: the saves there as here) */
	/* Steam Integration on but Steam not reachable (not running): its remote/ folders brought up to date instead */
	folder_on = retail_on && !no_steam && !cl_ready() && !(e && !strcmp(e, "pull")) && nrdirs > 0;
	if (folder_on) {
		for (i = 0; i < nrdirs; i++) xrc_log("xrc: steam cloud: Steam is not running: saves made here go into %s (Steam sends them when it starts)\n", rdirs[i]);
		sync_to_folders(0);
	}
	if (!cloud_on) return;
	if ((d = opendir(save_dir)) != 0) { /* the folder's saves newer than the cloud's, or not in it: sent */
		while ((de = readdir(d)) != 0) {
			char lp[1300];
			int ln = 0, k, in = -1, ci;
			long long lt;
			char *l;
			if (!game_name(de->d_name)) continue;
			for (k = 0; k < n; k++) if (!strcasecmp(f[k].name, de->d_name)) in = k;
			snprintf(lp, sizeof lp, "%s%c%s", save_dir, SL, de->d_name);
			lt = file_time(lp);
			for (ci = 0; ci < ncand && strcasecmp(cand[ci].name, de->d_name); ci++) {}
			/* (one brought in from a folder just now: by that copy's modified time -- never sent over a newer cloud save) */
			if (ci < ncand && cand[ci].took && cand[ci].path[0] && cand[ci].mt < lt) lt = cand[ci].mt;
			if (in >= 0 && lt <= f[in].time + 2) continue;
			if ((l = read_all(lp, &ln)) != 0) { send_out(de->d_name, l, ln, in >= 0, in >= 0 ? f[in].size : 0); free(l); }
		}
		closedir(d);
	}
}

void host_steam_file_written(const char *path) {
	/* (the fallback folder's saves, the fallback on: as the save folder's) */
	int fb = fb_on && fb_write[0] && !strncasecmp(path, fb_write, strlen(fb_write)) && (path[strlen(fb_write)] == '/' || path[strlen(fb_write)] == '\\');
	const char *base = fb ? fb_write : save_dir;
	size_t l = strlen(base);
	const char *name = path + l + 1;
	char *b;
	int n = 0;
	if (!fb && folder_on && l && !strncasecmp(path, save_dir, l) && (path[l] == '/' || path[l] == '\\') && game_name(name)) sync_to_folders(name);
	if (!fb && share_dir[0] && l && !strncasecmp(path, save_dir, l) && (path[l] == '/' || path[l] == '\\') && game_name(name)) share_out(name);
	if (!cloud_on || !l || strncasecmp(path, base, l) != 0 || (path[l] != '/' && path[l] != '\\') || !is_save(name)) return;
	if ((b = read_all(path, &n)) != 0) { send_out(name, b, n, 0, 0); free(b); }
}
