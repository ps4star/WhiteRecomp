/* steamhelper.c - Steam achievements for the port (Windows): a 32-bit program around the game's own Steam wrapper.
 *
 * The game (32-bit) reaches Steam through white_data/prog/win/bin/sgw.dll (its export white_steam_init returns an
 * interface; sgw.dll uses the steam_api.dll beside it). The port is 64-bit and cannot load them, so it runs this
 * helper instead (src/runtime/host_steam.c), which loads the player's own sgw.dll and steam_api.dll: nothing of
 * Valve's is shipped. Built with VC++ 2008 (tools/steamhelper/build.sh), like tools/bink2mp4.
 *
 *   steamhelper BINDIR [APPID [REPLY]]
 *     BINDIR  the folder of sgw.dll (white_data\prog\win\bin)
 *     APPID   the install's Steam app ID (the game passes its manifest's); without it, steam_appid.txt in BINDIR
 *     REPLY   (2026-11-22) an inherited pipe handle (its number) the replies to the Steam Cloud requests go to
 *     stdin   a pipe from the game, requests, each a line: "A <n>\n" an achievement unlocked (n: the game's
 *             achievement number, 1..35 (XIII-2: 1..31), the index into sgw.dll's table -- ACV_EVENT_00 ...; no reply); and the Steam
 *             Cloud ones (the game's saves, host_steam.c cloud_*), replied to on REPLY:
 *               "L\n"            the cloud files: "L <on> <n>\n" (on: Steam Cloud on for the account and the app) and n
 *                                lines "<size> <unix time> <name>\n"
 *               "R <size> <name>\n" a file's bytes: "R <got>\n" and got bytes (got < 0: failed)
 *               "W <size> <name>\n" and size bytes: written to the cloud: "W <1|0>\n"
 *             When it closes (the game ended, however), the helper shuts Steam down and ends.
 *     stderr  what it does (the game's console when Debug & Profile Tools is on)
 *   Exit: 0 (the pipe closed), 2 (no sgw.dll), 3 (Steam is not running, or not signed in: SteamAPI_Init failed).
 *
 * The interface (thiscall; the callee pops its arguments), what is used here:
 *   [2] () Steam Cloud on (account and app, and a quota) -- after [3]; [3] () the file list taken (GetQuota,
 *   GetFileCount); [4] () the number of files; [5] (i, int *size) file i's name; [6] (name) its time (64-bit: edx:eax);
 *   [7] (name, data, size) FileWrite (bool); [8] (name, buf, size) FileRead (the bytes read) -- SteamRemoteStorage
 *   (version 012), as the game itself uses them when its saves are in the cloud.
 *   [1] (n) unlock achievement n: SteamUserStats SetAchievement(its name) + StoreStats. Does nothing until the player's
 *       stats have arrived from Steam (sgw.dll requests them at init; the callback sets a flag), or when the
 *       achievement is already unlocked.
 *   [10] () SteamAPI_RunCallbacks: called here every 100 ms (the stats arriving, the stores done).
 *   [11] () shutdown: SteamAPI_Shutdown.
 * An unlock waits until the stats have arrived (sgw.dll's object: +8 its stats object, +0x10 there "received"), up to
 * 60 s; with an sgw.dll of another layout (not the current Steam version's), it is tried after 5 s and again at 30 s.
 * Steam shows the game as running while the helper runs (play time counts). The pop-ups show in the game's window:
 * the game loads Steam's overlay itself (host_steam.c), and Steam shows them there.
 * STEAMHELPER_TEST_PROGRESS=n: a test of that (test_progress).
 *
 * Steamworks mode (2026-12-08, WeissRecomp #8): BINDIR without sgw.dll but with steam_api.dll (LIGHTNING RETURNS: its
 * install folder) -- that steam_api.dll itself: SteamAPI_Init, SteamUserStats (ISteamUserStats 011: [0]
 * RequestCurrentStats, [6] GetAchievement(name, &got), [7] SetAchievement(name), [10] StoreStats), SteamAPI_RunCallbacks
 * every 100 ms, SteamAPI_Shutdown at the end. Requests: "N <name>\n" an achievement unlocked BY NAME (the game's own
 * SetAchievement name); stored once the stats have arrived (GetAchievement answers), up to 60 s, nothing if unlocked
 * already. Steam Cloud (2026-12-15, WeissRecomp's full Steam integration): that steam_api.dll's SteamRemoteStorage
 * (ISteamRemoteStorage 013, MSVC's slots: [0] FileWrite, [1] FileRead, [6] FileDelete, [16] GetFileTimestamp, [18]
 * GetFileCount, [19] GetFileNameAndSize, [20] GetQuota, [21] IsCloudEnabledForAccount, [22] ...ForApp) for "L" / "R" /
 * "W" (as above) and "D <name>\n" (a file deleted: "D <1|0>\n"). And the stats, each replied to on REPLY:
 *   "Q <name>\n"           the player's stats here yet (GetAchievement(name) answers): "Q <1|0>\n" ("Q -1": no stats)
 *   "GA <name>\n"          GetAchievement: "GA <ok> <got>\n"
 *   "GS <slot> <name>\n"   GetStat by the game's vtable slot (1, 2: the float and int32 overloads): "GS <ok> <raw 32 bits, hex>\n"
 *   "SS <slot> <hex> <name>\n" SetStat (slots 3, 4), the value's raw 32 bits: "SS <ok>\n"
 *   "T\n"                  StoreStats (no reply)
 *   "P <cur> <max> <name>\n" IndicateAchievementProgress: Steam's progress pop-up (no reply)
 * The game's own calls, passed through slot for slot: the helper's SteamUserStats is the same steam_api.dll's interface
 * the game would have had. */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* the interface's methods, called as __fastcall (ecx: this, edx: unused, the rest on the stack, popped by the callee:
 * the same as thiscall) -- VC++ 2008 has no __thiscall for plain function pointers */
typedef unsigned char(__fastcall *unlock_fn)(void *self, void *edx, int n);
typedef void(__fastcall *void_fn)(void *self, void *edx);
typedef void *(__cdecl *init_fn)(void);

#define MAXP 64
static struct { int n; DWORD at; int tries; } pend[MAXP];
static int npend;
static void *sgw;
static HMODULE dll;
static int known_layout;

static int stats_ready(void) {
	unsigned char *o = (unsigned char *)sgw, *st;
	if (!known_layout) return -1;
	st = *(unsigned char **)(o + 8);
	return st && st[0x10];
}

/* how many achievements sgw.dll's table names (FF13 35, XIII-2 31: the table ends with a null name) */
static int nacv = 36;
static void count_acv(void) {
	unsigned char *t = (unsigned char *)dll + 0xf008;
	int n;
	for (n = 1; n < 64; n++) {
		const char *nm = *(const char **)(t + n * 0x18c + 4);
		if (!nm || IsBadReadPtr(nm, 4) || strncmp(nm, "ACV_", 4)) break;
	}
	nacv = n;
}

/* the achievements unlocked already (sgw.dll's table: at +0xf008, 0x18c bytes each: +4 the name, +0x188 unlocked) */
static void say_unlocked(void) {
	unsigned char *t = (unsigned char *)dll + 0xf008;
	int n, k = 0;
	char list[1024] = "";
	for (n = 1; n < nacv; n++) {
		if (!t[n * 0x18c + 0x188]) continue;
		k++;
		if (strlen(list) < sizeof list - 8) _snprintf(list + strlen(list), sizeof list - strlen(list) - 1, " %d", n);
	}
	fprintf(stderr, "steamhelper: the player's stats arrived: %d of %d achievements unlocked already%s%s\n", k, nacv - 1, k ? ":" : "", list);
}

/* STEAMHELPER_TEST_PROGRESS=n (a test of the overlay's pop-up): 10 s after the stats arrive, Steam is asked to show
 * achievement n's progress (1 of 2) -- ISteamUserStats (version 011) IndicateAchievementProgress, +0x34: a pop-up only,
 * nothing set or unlocked (Valve's docs); only for an achievement not unlocked yet (no pop-up for one that is) */
typedef unsigned char(__fastcall *progress_fn)(void *self, void *edx, const char *name, unsigned cur, unsigned max);
static void test_progress(int n) {
	unsigned char *t = (unsigned char *)dll + 0xf008 + n * 0x18c;
	void *(__cdecl *user_stats)(void);
	HMODULE api = GetModuleHandleA("steam_api.dll");
	void *us;
	unsigned char ok;
	if (n < 1 || n >= nacv || t[0x188]) { fprintf(stderr, "steamhelper: test: achievement %d is unlocked already (or not one): no pop-up\n", n); return; }
	user_stats = api ? (void *(__cdecl *)(void))GetProcAddress(api, "SteamUserStats") : 0;
	us = user_stats ? user_stats() : 0;
	if (!us) { fprintf(stderr, "steamhelper: test: no SteamUserStats\n"); return; }
	ok = ((progress_fn)(*(void ***)us)[13])(us, 0, *(const char **)(t + 4), 1, 2);
	fprintf(stderr, "steamhelper: test: progress pop-up for achievement %d (%s): %s\n", n, *(const char **)(t + 4), ok ? "asked" : "refused");
}

static void try_unlocks(int last) {
	DWORD now = GetTickCount();
	int i, r = stats_ready();
	void **vt = *(void ***)sgw;
	for (i = 0; i < npend;) {
		int go, drop = 0;
		DWORD age = now - pend[i].at;
		if (r >= 0) go = r == 1, drop = !go && (age > 60000 || last);
		else go = (pend[i].tries == 0 && age >= 5000) || (pend[i].tries == 1 && age >= 30000) || last, drop = 0;
		if (go) {
			unsigned char ok = ((unlock_fn)vt[1])(sgw, 0, pend[i].n);
			pend[i].tries++;
			fprintf(stderr, "steamhelper: achievement %d %s\n", pend[i].n, ok ? "unlocked" : "not stored (already unlocked, or no stats)");
			if (r >= 0 || pend[i].tries >= 2 || last) drop = 1;
		} else if (drop) fprintf(stderr, "steamhelper: achievement %d dropped: Steam never sent the stats\n", pend[i].n);
		if (drop) pend[i] = pend[--npend];
		else i++;
	}
}

/* ---- Steamworks mode (above) */
typedef unsigned char(__fastcall *getach_fn)(void *self, void *edx, const char *name, unsigned char *got);
typedef unsigned char(__fastcall *name_fn)(void *self, void *edx, const char *name);
typedef unsigned char(__fastcall *stats0_fn)(void *self, void *edx);
static HMODULE sw_api;
static void *sw_stats;
static void(__cdecl *sw_run)(void);
#define SW_N 64
static struct { char name[64]; DWORD at; } sw_pend[SW_N];
static int sw_npend, sw_ready;
static DWORD sw_asked;
static void sw_take(const char *l) {
	const char *nm = l + 1;
	while (*nm == ' ') nm++;
	if (!*nm || strlen(nm) >= sizeof sw_pend[0].name || sw_npend == SW_N) return;
	strcpy(sw_pend[sw_npend].name, nm);
	sw_pend[sw_npend].at = GetTickCount();
	sw_npend++;
}
static void sw_unlocks(int last) {
	void **vt = sw_stats ? *(void ***)sw_stats : 0;
	int i;
	if (!vt) { sw_npend = 0; return; }
	for (i = 0; i < sw_npend;) {
		unsigned char got = 0;
		int drop = 0;
		const char *nm = sw_pend[i].name;
		if (((getach_fn)vt[6])(sw_stats, 0, nm, &got)) { /* (false: the stats not here yet, or no such achievement) */
			if (!sw_ready) { sw_ready = 1; fprintf(stderr, "steamhelper: the player's stats arrived\n"); }
			if (got) fprintf(stderr, "steamhelper: achievement %s unlocked already\n", nm);
			else {
				unsigned char ok = ((name_fn)vt[7])(sw_stats, 0, nm), st = ((stats0_fn)vt[10])(sw_stats, 0);
				fprintf(stderr, "steamhelper: achievement %s %s\n", nm, ok && st ? "unlocked" : "not stored");
			}
			drop = 1;
		} else if (GetTickCount() - sw_pend[i].at > 60000 || last) {
			fprintf(stderr, "steamhelper: achievement %s dropped: %s\n", nm, sw_ready ? "not one of the game's" : "Steam does not know it (or never sent the stats)");
			drop = 1;
		} else if (GetTickCount() - sw_asked > 15000) { sw_asked = GetTickCount(); ((stats0_fn)vt[0])(sw_stats, 0); } /* (asked again) */
		if (drop) sw_pend[i] = sw_pend[--sw_npend];
		else i++;
	}
}

/* Steamworks mode's cloud and stats (the notes at the top) */
typedef unsigned char(__fastcall *getstat_fn)(void *self, void *edx, const char *name, unsigned *v);
typedef unsigned char(__fastcall *setstat_fn)(void *self, void *edx, const char *name, unsigned v);
typedef unsigned char(__fastcall *quota_fn)(void *self, void *edx, int *total, int *avail);
static void *sw_rs;
static void replyf(const char *fmt, int a, int b);
static void reply(const void *p, size_t n);
static void sw_query(const char *l) {
	char name[200], out[260];
	unsigned slot = 0, v = 0;
	void **vt = sw_stats ? *(void ***)sw_stats : 0;
	int k;
	if (l[0] == 'Q') {
		unsigned char got = 0;
		if (sscanf(l + 1, " %199s", name) != 1 || !vt) { replyf("Q %d\n", -1, 0); return; }
		k = ((getach_fn)vt[6])(sw_stats, 0, name, &got) != 0;
		if (k && !sw_ready) { sw_ready = 1; fprintf(stderr, "steamhelper: the player's stats arrived\n"); }
		replyf("Q %d\n", k, 0);
	} else if (l[0] == 'G' && l[1] == 'A') {
		unsigned char got = 0;
		k = vt && sscanf(l + 2, " %199s", name) == 1 && ((getach_fn)vt[6])(sw_stats, 0, name, &got);
		replyf("GA %d %d\n", k, got ? 1 : 0);
	} else if (l[0] == 'G' && l[1] == 'S') {
		k = vt && sscanf(l + 2, " %u %199s", &slot, name) == 2 && (slot == 1 || slot == 2) && ((getstat_fn)vt[slot])(sw_stats, 0, name, &v);
		_snprintf(out, sizeof out, "GS %d %x\n", k ? 1 : 0, k ? v : 0u);
		out[sizeof out - 1] = 0;
		reply(out, strlen(out));
	} else if (l[0] == 'S' && l[1] == 'S') {
		k = vt && sscanf(l + 2, " %u %x %199s", &slot, &v, name) == 3 && (slot == 3 || slot == 4) && ((setstat_fn)vt[slot])(sw_stats, 0, name, v);
		replyf("SS %d\n", k ? 1 : 0, 0);
		if (!k) fprintf(stderr, "steamhelper: stat %s = %08x: NOT set\n", name, v); /* (a set one: not logged -- the game sets them often) */
	} else if (l[0] == 'P') {
		unsigned cur = 0, mx = 0;
		if (vt && sscanf(l + 1, " %u %u %199s", &cur, &mx, name) == 3 && !((progress_fn)vt[13])(sw_stats, 0, name, cur, mx))
			fprintf(stderr, "steamhelper: progress %s %u/%u refused\n", name, cur, mx);
	} else if (l[0] == 'T') {
		if (vt && !((stats0_fn)vt[10])(sw_stats, 0)) fprintf(stderr, "steamhelper: stats NOT stored\n");
	}
}

static void take_line(const char *l) {
	int n;
	if (l[0] != 'A' || sscanf(l + 1, "%d", &n) != 1 || n < 1 || n > 255) return;
	if (npend == MAXP) return;
	pend[npend].n = n, pend[npend].at = GetTickCount(), pend[npend].tries = 0, npend++;
}

/* ---- Steam Cloud (the game's saves, for host_steam.c): sgw.dll's [2]..[8] */
typedef unsigned char(__fastcall *bool0_fn)(void *self, void *edx);
typedef int(__fastcall *int0_fn)(void *self, void *edx);
typedef const char *(__fastcall *fname_fn)(void *self, void *edx, int i, int *size);
typedef __int64(__fastcall *ftime_fn)(void *self, void *edx, const char *name);
typedef unsigned char(__fastcall *fwrite_fn)(void *self, void *edx, const char *name, const void *data, int size);
typedef int(__fastcall *fread_fn)(void *self, void *edx, const char *name, void *buf, int size);
#define CLOUD_MAX (64 << 20) /* (the largest file passed: a save is 300600 bytes, XIII-2's 23014096) */
static HANDLE reply_h = INVALID_HANDLE_VALUE;
static char *ib; /* the requests read, not yet taken */
static size_t il, icap;

static void reply(const void *p, size_t n) {
	const char *c = (const char *)p;
	DWORD w;
	while (n && reply_h != INVALID_HANDLE_VALUE) {
		if (!WriteFile(reply_h, c, (DWORD)n, &w, 0) || !w) { CloseHandle(reply_h); reply_h = INVALID_HANDLE_VALUE; return; }
		c += w;
		n -= w;
	}
}
static void replyf(const char *fmt, int a, int b) {
	char l[64];
	int k = _snprintf(l, sizeof l, fmt, a, b);
	if (k > 0) reply(l, (size_t)k);
}
static void cloud_list(void) {
	void **vt;
	int on, n, i;
	if (!sgw && !sw_rs) { replyf("L %d %d\n", 0, 0); return; } /* (Steamworks mode without SteamRemoteStorage: no cloud) */
	if (sgw) {
		vt = *(void ***)sgw;
		((void_fn)vt[3])(sgw, 0);
		on = ((bool0_fn)vt[2])(sgw, 0) != 0;
		n = ((int0_fn)vt[4])(sgw, 0);
	} else { /* (Steamworks mode: ISteamRemoteStorage 013) */
		int total = 0, avail = 0;
		vt = *(void ***)sw_rs;
		((quota_fn)vt[20])(sw_rs, 0, &total, &avail);
		on = ((bool0_fn)vt[21])(sw_rs, 0) && ((bool0_fn)vt[22])(sw_rs, 0);
		n = ((int0_fn)vt[18])(sw_rs, 0);
	}
	if (n < 0 || n > 1000) n = 0;
	replyf("L %d %d\n", on, n);
	for (i = 0; i < n; i++) {
		int size = 0;
		const char *nm = sgw ? ((fname_fn)vt[5])(sgw, 0, i, &size) : ((fname_fn)vt[19])(sw_rs, 0, i, &size);
		char l[400];
		int k;
		__int64 t;
		if (!nm) nm = "";
		t = !*nm ? 0 : sgw ? ((ftime_fn)vt[6])(sgw, 0, nm) : ((ftime_fn)vt[16])(sw_rs, 0, nm);
		k = _snprintf(l, sizeof l, "%d %I64d %s\n", size, t, nm);
		if (k < 0) k = 0;
		reply(l, (size_t)k);
	}
	fprintf(stderr, "steamhelper: cloud: %s, %d file%s\n", on ? "on" : "off (the account's or the game's setting)", n, n == 1 ? "" : "s");
}
static void cloud_read(int size, const char *name) {
	void **vt = sgw ? *(void ***)sgw : sw_rs ? *(void ***)sw_rs : 0;
	char *b = vt && size > 0 && size <= CLOUD_MAX ? (char *)malloc((size_t)size) : 0;
	int got = !b ? -1 : sgw ? ((fread_fn)vt[8])(sgw, 0, name, b, size) : ((fread_fn)vt[1])(sw_rs, 0, name, b, size);
	if (got > size) got = -1;
	replyf("R %d\n", got, 0);
	if (got > 0) reply(b, (size_t)got);
	free(b);
	fprintf(stderr, "steamhelper: cloud: read %s: %d bytes\n", name, got);
}
static void cloud_write(int size, const char *name, const char *data) {
	void **vt = sgw ? *(void ***)sgw : sw_rs ? *(void ***)sw_rs : 0;
	unsigned char ok = !vt ? 0 : sgw ? ((fwrite_fn)vt[7])(sgw, 0, name, data, size) : ((fwrite_fn)vt[0])(sw_rs, 0, name, data, size);
	replyf("W %d\n", ok ? 1 : 0, 0);
	fprintf(stderr, "steamhelper: cloud: wrote %s (%d bytes): %s\n", name, size, ok ? "ok" : "FAILED");
}
static void cloud_delete(const char *name) { /* (Steamworks mode: FileDelete) */
	void **vt = sw_rs ? *(void ***)sw_rs : 0;
	unsigned char ok = vt && !sgw ? ((name_fn)vt[6])(sw_rs, 0, name) : 0;
	replyf("D %d\n", ok ? 1 : 0, 0);
	fprintf(stderr, "steamhelper: cloud: deleted %s: %s\n", name, ok ? "ok" : "FAILED");
}
/* the requests read so far: those complete taken (a write: its line and its bytes) */
static void take_requests(void) {
	size_t at = 0;
	for (;;) {
		char *nl = (char *)memchr(ib + at, '\n', il - at), *line = ib + at, name[300];
		size_t hl;
		int size = 0;
		if (!nl) break;
		*nl = 0;
		hl = (size_t)(nl - line) + 1;
		if (line[0] == 'W') {
			if (sscanf(line + 1, "%d %299[^\n]", &size, name) != 2 || size < 0 || size > CLOUD_MAX) { at += hl; replyf("W %d\n", 0, 0); continue; }
			if (il - at - hl < (size_t)size) { *nl = '\n'; break; } /* (its bytes not all here yet) */
			cloud_write(size, name, line + hl);
			at += hl + (size_t)size;
			continue;
		}
		at += hl;
		if (line[0] == 'A') take_line(line);
		else if (line[0] == 'N') sw_take(line);
		else if (line[0] == 'L') cloud_list();
		else if (line[0] == 'D') { if (sscanf(line + 1, " %299[^\n]", name) == 1) cloud_delete(name); else replyf("D %d\n", 0, 0); }
		else if (line[0] == 'Q' || line[0] == 'T' || line[0] == 'P' || (line[0] == 'G' && (line[1] == 'A' || line[1] == 'S')) || (line[0] == 'S' && line[1] == 'S')) sw_query(line);
		else if (line[0] == 'R') {
			if (sscanf(line + 1, "%d %299[^\n]", &size, name) == 2) cloud_read(size, name);
			else replyf("R %d\n", -1, 0);
		}
	}
	if (at) { memmove(ib, ib + at, il - at); il -= at; }
}

/* the request pipe read (into ib) and the complete requests taken; 0: the game's end closed */
static int read_requests(HANDLE in, int *busy) {
	DWORD avail = 0, got = 0;
	if (!PeekNamedPipe(in, 0, 0, 0, &avail, 0)) return 0;
	while (avail > 0) {
		if (il + avail + 1 > icap) {
			size_t nc = icap ? icap : 4096;
			char *nb;
			while (nc < il + avail + 1) nc *= 2;
			if (!(nb = (char *)realloc(ib, nc))) break;
			ib = nb;
			icap = nc;
		}
		if (!ReadFile(in, ib + il, avail, &got, 0) || !got) break;
		il += got;
		avail = avail > got ? avail - got : 0;
		*busy = 1;
	}
	if (*busy) take_requests();
	return 1;
}

/* Steamworks mode (the notes at the top): BINDIR's steam_api.dll */
static int steamworks(const char *bindir, const char *id, HANDLE in) {
	char path[MAX_PATH * 2];
	unsigned char(__cdecl * init)(void);
	void *(__cdecl * user_stats)(void);
	void(__cdecl * shut)(void);
	int k;
	_snprintf(path, sizeof path, "%s\\steam_api.dll", bindir);
	path[sizeof path - 1] = 0;
	sw_api = LoadLibraryExA(path, 0, LOAD_WITH_ALTERED_SEARCH_PATH);
	if (!sw_api) { fprintf(stderr, "steamhelper: no sgw.dll or steam_api.dll in %s (%lu)\n", bindir, GetLastError()); return 2; }
	init = (unsigned char(__cdecl *)(void))GetProcAddress(sw_api, "SteamAPI_Init");
	user_stats = (void *(__cdecl *)(void))GetProcAddress(sw_api, "SteamUserStats");
	sw_run = (void(__cdecl *)(void))GetProcAddress(sw_api, "SteamAPI_RunCallbacks");
	shut = (void(__cdecl *)(void))GetProcAddress(sw_api, "SteamAPI_Shutdown");
	if (!init || !user_stats || !sw_run || !shut) { fprintf(stderr, "steamhelper: %s lacks SteamAPI_Init / SteamUserStats / ...\n", path); return 2; }
	if (!init()) { fprintf(stderr, "steamhelper: Steam is not running (or not signed in): no achievements\n"); return 3; }
	sw_stats = user_stats();
	{ /* (the cloud: SteamRemoteStorage, as the game's own) */
		void *(__cdecl * rs)(void) = (void *(__cdecl *)(void))GetProcAddress(sw_api, "SteamRemoteStorage");
		sw_rs = rs ? rs() : 0;
	}
	if (sw_stats) ((stats0_fn)(*(void ***)sw_stats)[0])(sw_stats, 0); /* RequestCurrentStats */
	sw_asked = GetTickCount();
	fprintf(stderr, "steamhelper: Steam ready (app %s, steam_api.dll)%s%s\n", id, sw_stats ? "" : ", no SteamUserStats: no achievements", sw_rs ? "" : ", no SteamRemoteStorage: no cloud");
	{ /* STEAMHELPER_TEST_GET=name (a read-only test): that achievement's state once the stats arrive (up to 20 s) */
		const char *tn = getenv("STEAMHELPER_TEST_GET");
		unsigned char got = 0, ok = 0;
		for (k = 0; tn && *tn && sw_stats && k < 200 && !ok; k++) { sw_run(); ok = ((getach_fn)(*(void ***)sw_stats)[6])(sw_stats, 0, tn, &got); if (!ok) Sleep(100); }
		if (tn && *tn) fprintf(stderr, "steamhelper: test: %s %s\n", tn, !ok ? "-- no answer (the stats never arrived, or no such achievement)" : got ? "is unlocked" : "is not unlocked");
	}
	for (;;) {
		int busy = 0;
		if (!read_requests(in, &busy)) break;
		sw_run();
		if (sw_npend) sw_unlocks(0);
		Sleep(busy || il ? 5 : 50);
	}
	for (k = 0; k < 20 && sw_npend; k++) { sw_run(); sw_unlocks(0); Sleep(100); }
	if (sw_npend) sw_unlocks(1);
	for (k = 0; k < 10; k++) { sw_run(); Sleep(50); } /* (the stores sent) */
	shut();
	fprintf(stderr, "steamhelper: the game ended\n");
	return 0;
}

int main(int argc, char **argv) {
	char path[MAX_PATH * 2], id[32] = "292120";
	init_fn init;
	HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
	FILE *f;
	int said = 0, test_n = getenv("STEAMHELPER_TEST_PROGRESS") ? atoi(getenv("STEAMHELPER_TEST_PROGRESS")) : 0;
	DWORD said_at = 0;
	unsigned char *m1;
	setvbuf(stderr, 0, _IONBF, 0); /* (a pipe to the game: each message as it happens) */
	setvbuf(stdout, 0, _IONBF, 0); /* (steam_api's own messages) */
	if (argc < 2) { fprintf(stderr, "usage: steamhelper BINDIR [APPID] (stdin: the game's pipe)\n"); return 1; }
	/* the app ID: APPID (the game passes the install's own, from its Steam manifest: the regional editions differ), else
	 * steam_appid.txt there (SteamAPI_Init reads it from the current directory, or SteamAppId) */
	_snprintf(path, sizeof path, "%s\\steam_appid.txt", argv[1]);
	path[sizeof path - 1] = 0;
	if (argc >= 3 && argv[2][0] && strspn(argv[2], "0123456789") == strlen(argv[2]) && strlen(argv[2]) < sizeof id) {
		strcpy(id, argv[2]);
	} else if ((f = fopen(path, "r")) != 0) {
		if (!fgets(id, sizeof id, f)) strcpy(id, "292120");
		fclose(f);
		id[strcspn(id, "\r\n ")] = 0;
	}
	if (argc >= 4 && argv[3][0]) reply_h = (HANDLE)(ULONG_PTR)strtoul(argv[3], 0, 10); /* (the cloud replies' pipe, inherited) */
	SetEnvironmentVariableA("SteamAppId", id);
	SetEnvironmentVariableA("SteamGameId", id);
	SetCurrentDirectoryA(argv[1]);
	_snprintf(path, sizeof path, "%s\\sgw.dll", argv[1]);
	path[sizeof path - 1] = 0;
	if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) return steamworks(argv[1], id, in);
	/* (its steam_api.dll found beside it) */
	dll = LoadLibraryExA(path, 0, LOAD_WITH_ALTERED_SEARCH_PATH);
	init = dll ? (init_fn)GetProcAddress(dll, "white_steam_init") : 0;
	if (!init) { fprintf(stderr, "steamhelper: cannot load %s (%lu)\n", path, GetLastError()); return 2; }
	sgw = init();
	if (!sgw) { fprintf(stderr, "steamhelper: Steam is not running (or not signed in): no achievements\n"); return 3; }
	/* the current Steam version's sgw.dll: [1] starts mov edx,[esp+4]; mov eax,edx; imul eax,eax,0x18c */
	m1 = (unsigned char *)(*(void ***)sgw)[1];
	if (!IsBadReadPtr(m1, 16) && m1[0] == 0xe9) m1 += 5 + *(int *)(m1 + 1); /* (a jmp to it) */
	known_layout = !IsBadReadPtr(m1, 16) && !memcmp(m1, "\x8b\x54\x24\x04\x8b\xc2\x69\xc0\x8c\x01\x00\x00", 12);
	if (known_layout) count_acv();
	fprintf(stderr, "steamhelper: Steam ready (app %s)%s\n", id, known_layout ? "" : ", an sgw.dll of another version");
	for (;;) {
		DWORD avail = 0, got = 0;
		void **vt = *(void ***)sgw;
		int busy = 0;
		if (!PeekNamedPipe(in, 0, 0, 0, &avail, 0)) break; /* (the game's end of the pipe closed) */
		while (avail > 0) {
			if (il + avail + 1 > icap) {
				size_t nc = icap ? icap : 4096;
				char *nb;
				while (nc < il + avail + 1) nc *= 2;
				if (!(nb = (char *)realloc(ib, nc))) break;
				ib = nb;
				icap = nc;
			}
			if (!ReadFile(in, ib + il, avail, &got, 0) || !got) break;
			il += got;
			avail = avail > got ? avail - got : 0;
			busy = 1;
		}
		if (busy) take_requests();
		((void_fn)vt[10])(sgw, 0);
		if (!said && stats_ready() == 1) { said = 1; said_at = GetTickCount(); say_unlocked(); }
		if (said == 1 && known_layout && test_n > 0 && GetTickCount() - said_at > 10000) { said = 2; test_progress(test_n); }
		if (npend) try_unlocks(0);
		Sleep(busy || il ? 5 : 50); /* (quick while the game is asking: a request waits for its reply) */
	}
	{
		void **vt = *(void ***)sgw;
		int k;
		for (k = 0; k < 20 && npend && stats_ready() == 0; k++) { ((void_fn)vt[10])(sgw, 0); Sleep(100); }
		if (npend) try_unlocks(1);
		for (k = 0; k < 10; k++) { ((void_fn)vt[10])(sgw, 0); Sleep(50); } /* (the stores sent) */
		((void_fn)vt[11])(sgw, 0);
	}
	fprintf(stderr, "steamhelper: the game ended\n");
	return 0;
}
