/* xrc_bink_dll.c - the game's own bink2w32.dll, translated (xrc --override=bink2w32: the pages page_1000..1004.c and
 * the table bink_table.c, its symbols xrc_bink_*), in place of hle_bink.c's MP4 player: the cutscenes play from the
 * game's .wmp files as the original does, no conversion. XRC_MOVIES=bink (the launcher's Cutscene Files: Bink2) turns
 * it on while the .wmp files here are whole; also, without it, when the movie folder has no MP4 at all and its .wmp files
 * are whole (bink_here). Otherwise (or XRC_SKIP_MOVIES=1: every cutscene skipped) hle_bink.c plays the MP4s.
 *
 * Like the Windows loader, at start-up:
 *   1. the DLL file (C:\FINAL FANTASY XIII\white_data\prog\win\bin\bink2w32.dll, beside the game's exe) is mapped at its
 *      image base 10000000 -- where the translation expects it (no relocation) -- and checked to be the file it was
 *      translated from (the hash of its data sections). Its code sections are zeroed (all translated). The heap and
 *      VirtualAlloc leave its range alone (xrc_heap_hole_*: in the 2 GB layout the heap's region spans it).
 *   2. its imports get the runtime's import slots (the HLE: kernel32, user32, ole32, winmm, gdi32; what is not
 *      implemented stops the run with its name if it is ever called -- BinkBuffer's GDI blitting and the waveOut sound,
 *      which the game does not use);
 *   3. its translated functions go into the dispatcher (xrc_bink_add: before the dispatch table is built);
 *   4. once the game's exe is loaded, the exe's imports from bink2w32.dll are pointed at the DLL's exports
 *      (xrc_bink_bind: by name, from its export table) in place of the HLE's;
 *   5. its entry point (the CRT's _DllMainCRTStartup -> DllMain) runs with DLL_PROCESS_ATTACH before the game's
 *      (xrc_bink_attach). No thread attach / detach notifications (it calls DisableThreadLibraryCalls).
 * If any step before 4 fails (no file, another version), it says why and the game keeps the MP4 player.
 *
 * The DLL then works as on Windows: the game's reader (BinkSetIO) reads the .wmp, Bink decodes into the game's frame
 * buffers on the threads the game starts for it (BinkStartAsyncThread: CreateThread suspended, ResumeThread), and its
 * sound goes to the game's XAudio2 (BinkSetSoundSystem(BinkOpenXAudio2, IXAudio2 *): hle_xaudio2.c). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "xrc_rt.h"

extern const XrcFn xrc_bink_fns[];
extern const unsigned xrc_bink_nfns;
extern const unsigned xrc_bink_entry;
extern const XrcRange xrc_bink_hash_ranges[];
extern const unsigned xrc_bink_nhash_ranges;
extern const unsigned long long xrc_bink_data_hash;
extern const XrcManual xrc_manual_bink[];
extern const unsigned xrc_manual_bink_n;

#define BINK_BASE 0x10000000u
u32 xrc_bink_base; /* BINK_BASE once loaded, else 0 */
static u32 image_size;

int xrc_bink_wanted(void) {
	const char *e = xrc_getenv("XRC_MOVIES");
	if (xrc_skip_movies()) return 0;
	return e && xrc_ieq(e, "bink");
}

/* Bink2 plays the .wmp files themselves: only when this computer has them whole. Cutscene Files follows the PC the
 * launcher runs on, and an Android APK or a Cross-Compile build takes the setting with it, while the copy of the
 * game folder there may have its movie files cut down (Discard Movies: 4 KB and a .heads) or left out, with the MP4s
 * kept. Then the MP4 player. The other way round, the MP4 player chosen but no MP4 there at all (a copy of the folder
 * made before Convert Movies) and the movie files whole: Bink2, rather than every cutscene skipped -- unless the .cfg
 * says XRC_MOVIES=mp4 itself. */
typedef struct { char dir[1024]; int n, cut, mp4; } WmpScan;
static void wmp_one(void *ud, const char *name) {
	WmpScan *s = (WmpScan *)ud;
	char p[1300];
	snprintf(p, sizeof p, "%s/%s", s->dir, name);
	long long sz = xrc_host_size(p);
	if (sz >= 0 && sz <= 16) return; /* (the game's own 16-byte placeholders -- z000_1.win32.wmp and the like, 36 in the
	                                  * Steam install: "WMP" and a version, no movie -- are neither whole nor cut down) */
	s->n++;
	if (sz <= (1 << 20)) s->cut++; /* (a cut-down one is 4 KB; the smallest whole one is tens of MB) */
}
static void mp4_one(void *ud, const char *name) { (void)name; ((WmpScan *)ud)->mp4++; }
static int movies_scan(WmpScan *s) {
	memset(s, 0, sizeof *s);
	if (!xrc_host_path("C:\\FINAL FANTASY XIII\\white_data\\movie", s->dir, sizeof s->dir)) return 0;
	xrc_host_dir_each(s->dir, "", ".wmp", wmp_one, s);
	xrc_host_dir_each(s->dir, "", ".mp4", mp4_one, s);
	return 1;
}
static int prefer; /* Bink2 first (else MP4 first); the other player is the fallback for a movie that does not open */
int xrc_bink_prefer(void) { return xrc_bink_base && prefer; }
/* the movie shader: for Bink2's full-range frames whenever the DLL is here (MP4 first or not) -- MP4 frames are
 * expanded to that range as they are copied (hle_bink.c). Not the other way: Bink2's own buffers are its reference
 * frames, and changing them in place broke every frame decoded after (blocks, wrong colours) */
int xrc_movie_shader_bink(void) { return xrc_bink_base != 0; }
static int bink_here(void) {
	WmpScan s;
	const char *e = xrc_getenv("XRC_MOVIES");
	if (!movies_scan(&s)) return 0;
	if (xrc_bink_wanted()) {
		if (s.n > s.cut) { /* (per movie: a cut-down one falls back to its MP4 -- hle_bink.c dll_open) */
			if (s.cut) xrc_log("xrc: Bink2: %d of the %d movie files (.wmp) in %s are cut down (Discard Movies): those cutscenes use their MP4s\n", s.cut, s.n, s.dir);
			return 1;
		}
		xrc_log("xrc: Bink2: no whole movie files (.wmp) in %s: the cutscenes use their MP4s\n", s.dir);
		return 0;
	}
	if (xrc_skip_movies()) return 0;
	if ((e && xrc_ieq(e, "mp4")) || s.mp4 || !s.n || s.cut) return 0;
	xrc_log("xrc: movies: no MP4s in %s and its %d movie files whole: the cutscenes play from them (Bink2)\n", s.dir, s.n);
	return 1;
}

/* 1-3. Before the dispatch table is built. Returns 1 if the DLL is in. */
int xrc_bink_add(void) {
	char hp[1024];
	FILE *f;
	u8 *d;
	long n;
	u32 pe, opt, nsec, sec, k;
	if (xrc_skip_movies()) return 0;
	prefer = bink_here(); /* (loaded either way: the fallback of the MP4 player) */
	if (!xrc_host_path("C:\\FINAL FANTASY XIII\\white_data\\prog\\win\\bin\\bink2w32.dll", hp, sizeof hp) || !(f = fopen(hp, "rb"))) {
		xrc_log("xrc: bink2w32.dll: not found (%s): the cutscenes use their MP4s\n", hp);
		return 0;
	}
	fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
	d = (u8 *)malloc((size_t)n);
	if (!d || fread(d, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(d); return 0; }
	fclose(f);
#define R16(o) ((u32)d[o] | (u32)d[(o) + 1] << 8)
#define R32(o) (R16(o) | R16((o) + 2) << 16)
	pe = n > 0x40 ? R32(0x3c) : 0;
	if (!pe || pe + 248 > (u32)n || R32(pe) != 0x4550 || R32(pe + 24 + 28) != BINK_BASE) {
		xrc_log("xrc: bink2w32.dll: not the DLL this was translated from: the cutscenes use their MP4s\n");
		free(d);
		return 0;
	}
	nsec = R16(pe + 6);
	opt = pe + 24;
	image_size = R32(opt + 56);
	if ((u64)BINK_BASE + image_size > XRC_GUEST_SIZE) { free(d); return 0; }
	memset(xrc_mem + BINK_BASE, 0, image_size);
	memcpy(xrc_mem + BINK_BASE, d, R32(opt + 60) < (u32)n ? R32(opt + 60) : (u32)n); /* headers */
	sec = opt + R16(pe + 20);
	for (k = 0; k < nsec; k++, sec += 40) {
		u32 va = R32(sec + 12), rawsz = R32(sec + 16), raw = R32(sec + 20), vsz = R32(sec + 8);
		u32 sz = rawsz < vsz || vsz == 0 ? rawsz : vsz;
		if (raw + sz > (u32)n) sz = (u32)n > raw ? (u32)n - raw : 0;
		if (va + sz <= image_size) memcpy(xrc_mem + BINK_BASE + va, d + raw, sz);
	}
	free(d);
#undef R16
#undef R32
	{ /* the same DLL: its data as translated */
		unsigned long long h = 0xcbf29ce484222325ull;
		u32 i;
		for (k = 0; k < xrc_bink_nhash_ranges; k++)
			for (i = 0; i < xrc_bink_hash_ranges[k].len; i++) h = (h ^ xrc_mem[xrc_bink_hash_ranges[k].addr + i]) * 0x100000001b3ull;
		if (h != xrc_bink_data_hash) {
			xrc_log("xrc: bink2w32.dll: another version (data hash %016llx, expected %016llx): the cutscenes use their MP4s\n", h,
			        xrc_bink_data_hash);
			memset(xrc_mem + BINK_BASE, 0, image_size);
			return 0;
		}
	}
	/* code sections: all translated */
	sec = opt + M16(BINK_BASE + pe + 20);
	for (k = 0; k < nsec; k++, sec += 40) {
		u32 s = BINK_BASE + sec;
		if (M32(s + 36) & 0x20000000u) memset(xrc_mem + BINK_BASE + M32(s + 12), 0, M32(s + 8) ? M32(s + 8) : M32(s + 16));
	}
	/* 2. its imports */
	{
		u32 irva = M32(BINK_BASE + opt + 104), desc;
		for (desc = BINK_BASE + irva; irva && M32(desc + 12); desc += 20) {
			const char *dll = (const char *)xrc_mem + BINK_BASE + M32(desc + 12);
			u32 look = BINK_BASE + (M32(desc) ? M32(desc) : M32(desc + 16)), iat = BINK_BASE + M32(desc + 16);
			for (; M32(look); look += 4, iat += 4) {
				u32 t = M32(look);
				char nm[96];
				if (t & 0x80000000u) snprintf(nm, sizeof nm, "#%u", t & 0xffffu);
				else snprintf(nm, sizeof nm, "%s", (const char *)xrc_mem + BINK_BASE + t + 2);
				M32(iat) = xrc_import_slot(dll, nm);
			}
		}
	}
	/* 3. its functions */
	xrc_add_fns(xrc_bink_fns, xrc_bink_nfns);
	xrc_add_manual(xrc_manual_bink, xrc_manual_bink_n);
	xrc_heap_hole_lo = BINK_BASE;
	xrc_heap_hole_hi = BINK_BASE + ((image_size + 0xffffu) & ~0xffffu);
	xrc_bink_base = BINK_BASE;
	return 1;
}

/* an export of the DLL by name: its guest address, or 0 */
u32 xrc_bink_export(const char *name) {
	u32 opt, ed, names, ords, funcs, n, k;
	if (!xrc_bink_base) return 0;
	opt = BINK_BASE + M32(BINK_BASE + 0x3c) + 24;
	ed = M32(opt + 96);
	if (!ed) return 0;
	ed += BINK_BASE;
	n = M32(ed + 24);
	funcs = BINK_BASE + M32(ed + 28);
	names = BINK_BASE + M32(ed + 32);
	ords = BINK_BASE + M32(ed + 36);
	for (k = 0; k < n; k++)
		if (strcmp((const char *)xrc_mem + BINK_BASE + M32(names + 4 * k), name) == 0) return BINK_BASE + M32(funcs + 4 * M16(ords + 2 * k));
	return 0;
}

/* XRC_BINK_TRACE=1 (tools builds): the exe's calls into the DLL go through bink_trace, which prints each with its first
 * four stack arguments and its result */
static XFn bink_fn(u32 a) {
	unsigned k;
	for (k = 0; k < xrc_bink_nfns; k++) if (xrc_bink_fns[k].addr == a) return xrc_bink_fns[k].fn;
	for (k = 0; k < xrc_manual_bink_n; k++) if (xrc_manual_bink[k].addr == a) return xrc_manual_bink[k].fn;
	return 0;
}
static void bink_trace(XCtx *c) {
	char nm[96]; /* (a copy: xrc_cur_import points into the import table, which an import added while the DLL runs (f) may move) */
	u32 a, a0 = xrc_arg(c, 0), a1 = xrc_arg(c, 1), a2 = xrc_arg(c, 2), a3 = xrc_arg(c, 3);
	XFn f;
	snprintf(nm, sizeof nm, "%s", xrc_cur_import ? xrc_cur_import : "?");
	a = xrc_bink_export(nm);
	f = bink_fn(a);
	if (!f) xrc_fatal(c, "bink trace: no translation of %s (%08x)", nm, a);
	f(c);
	fprintf(stderr, "xrc: bink thread %x %s(%08x, %08x, %08x, %08x) = %08x\n", xrc_thread_id(), nm, a0, a1, a2, a3, c->eax);
}

/* The movie log (always on; XRC_BINK_LOG=0 turns it off): every call the game makes into the DLL goes through bink_log.
 * Its setup calls (BinkSetIO, BinkSetSoundSystem, BinkOpenXAudio2, ...), BinkOpen (with Bink's own error text when it
 * fails) and the frame buffers are logged as they happen; the per-frame calls are counted, a line every 300 frames
 * says where the movie is, and BinkClose prints the counts (what the game called, how often, how often it returned 0). */
typedef struct { const char *name; XFn fn; unsigned calls, zero; } BinkLogFn;
static BinkLogFn blog[64];
static unsigned nblog;
static double blog_t_open;
static double blog_now(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (double)ts.tv_sec + ts.tv_nsec * 1e-9; }
static BinkLogFn *blog_of(const char *nm) {
	unsigned k;
	for (k = 0; k < nblog; k++) if (blog[k].name == nm || !strcmp(blog[k].name, nm)) return &blog[k];
	return 0;
}
static int is_(const char *nm, const char *base) { size_t l = strlen(base); return nm[0] == '_' && !strncmp(nm + 1, base, l) && nm[1 + l] == '@'; }
static void blog_counts(const char *why) {
	char line[2048];
	size_t o = 0;
	unsigned k;
	for (k = 0; k < nblog && o < sizeof line - 80; k++)
		if (blog[k].calls) o += (size_t)snprintf(line + o, sizeof line - o, " %s %u%s", blog[k].name, blog[k].calls, "");
	line[o] = 0;
	xrc_log("xrc: Bink2: %s; calls since BinkOpen:%s\n", why, o ? line : " none");
	for (k = 0, o = 0; k < nblog && o < sizeof line - 80; k++)
		if (blog[k].zero) o += (size_t)snprintf(line + o, sizeof line - o, " %s %u", blog[k].name, blog[k].zero);
	line[o] = 0;
	if (o) xrc_log("xrc: Bink2:   of those, returned 0:%s\n", line);
	for (k = 0; k < nblog; k++) blog[k].calls = blog[k].zero = 0;
}
/* what a decoded frame looks like (2026-11-22: players' Bink2 cutscenes black -- decoded but not shown, or not
 * decoded at all?): the averages of a 64 x 36 grid of the frame buffer the game shows (BINKFRAMEBUFFERS: +0x14 the
 * buffer decoded last; per buffer at +0x18 + 0x30 * i the planes {Allocate, Buffer, Pitch}: Y +0, cR +0xc, cB +0x18).
 * Black is Y ~16 with cR / cB ~128; never written (zeros) shows green */
static u32 blog_fb;
static void blog_picture(u32 frame) {
	u32 fb = blog_fb, i, w, h, cw, ch, b, sy, sr, sb, gy, gx;
	unsigned long long ty = 0, tr = 0, tb = 0;
	if (!fb) return;
	i = M32(fb + 0x14); w = M32(fb + 4); h = M32(fb + 8); cw = M32(fb + 12); ch = M32(fb + 16);
	if (i >= M32(fb) || i > 8 || !w || !h || !cw || !ch) { xrc_log("xrc: Bink2: frame %u: no buffer to look at (buffer %d)\n", frame, (int)i); return; }
	b = fb + 0x18 + 0x30 * i;
	sy = M32(b + 4); sr = M32(b + 0x10); sb = M32(b + 0x1c);
	if (!sy || !sr || !sb) { xrc_log("xrc: Bink2: frame %u: buffer %u has no planes\n", frame, i); return; }
	for (gy = 0; gy < 36; gy++)
		for (gx = 0; gx < 64; gx++) {
			u32 x = gx * w / 64, y = gy * h / 36, x2 = gx * cw / 64, y2 = gy * ch / 36;
			ty += xrc_mem[sy + y * M32(b + 8) + x];
			tr += xrc_mem[sr + y2 * M32(b + 0x14) + x2];
			tb += xrc_mem[sb + y2 * M32(b + 0x20) + x2];
		}
	xrc_log("xrc: Bink2: frame %u (buffer %u): picture Y %u, cR %u, cB %u on average%s\n", frame, i, (unsigned)(ty / 2304), (unsigned)(tr / 2304),
	        (unsigned)(tb / 2304), !ty && !tr && !tb ? " (never written: shows green)" : ty / 2304 <= 17 && tr / 2304 >= 126 && tr / 2304 <= 130 ? " (black)" : "");
}
static void bink_log(XCtx *c) {
	char nm[96]; /* (a copy, as in bink_trace: used after e->fn) */
	u32 a0 = xrc_arg(c, 0), a1 = xrc_arg(c, 1), a2 = xrc_arg(c, 2), r;
	BinkLogFn *e;
	snprintf(nm, sizeof nm, "%s", xrc_cur_import ? xrc_cur_import : "?");
	e = blog_of(nm);
	if (!e) xrc_fatal(c, "bink log: no translation of %s", nm);
	if (is_(nm, "BinkOpen")) {
		blog_counts("before BinkOpen");
		blog_t_open = blog_now();
	}
	e->fn(c);
	r = c->eax;
	__atomic_add_fetch(&e->calls, 1, __ATOMIC_RELAXED);
	if (!r) __atomic_add_fetch(&e->zero, 1, __ATOMIC_RELAXED);
	if (is_(nm, "BinkOpen")) {
		char fn[64] = "";
		unsigned k;
		for (k = 0; k < sizeof fn - 1 && a0 && xrc_mem[a0 + k] >= 32 && xrc_mem[a0 + k] < 127; k++) fn[k] = (char)xrc_mem[a0 + k];
		fn[k] = 0;
		if (r) xrc_log("xrc: Bink2: BinkOpen(\"%s\", flags %08x) = %08x: %ux%u, %u frames at %u/%u fps (the game opened %s at %lld)\n", fn, a1, r, M32(r), M32(r + 4),
		               M32(r + 8), M32(r + 0x14), M32(r + 0x18), xrc_last_open_path[0] ? xrc_last_open_path : "no file", (long long)xrc_last_open_seek);
		else {
			u32 ge = xrc_bink_export("_BinkGetError@0"), er = ge ? xrc_call_guest(c, ge, 0, 0) : 0;
			char es[256] = "";
			for (k = 0; k < sizeof es - 1 && er && xrc_mem[er + k] && xrc_mem[er + k] != '\n'; k++) es[k] = (char)xrc_mem[er + k];
			es[k] = 0;
			xrc_log("xrc: Bink2: BinkOpen(\"%s\", flags %08x) FAILED: Bink says \"%s\" (the game opened %s at %lld): the game skips the movie\n", fn, a1,
			        es[0] ? es : "?", xrc_last_open_path[0] ? xrc_last_open_path : "no file", (long long)xrc_last_open_seek);
			c->eax = r;
		}
	} else if (is_(nm, "BinkClose")) {
		char why[96];
		snprintf(why, sizeof why, "BinkClose(%08x), %.1f s after BinkOpen", a0, blog_now() - blog_t_open);
		blog_counts(why);
	} else if (is_(nm, "BinkGetFrameBuffersInfo") && a1) {
		xrc_log("xrc: Bink2: frame buffers for %08x: %u buffers, Y %ux%u, cR/cB %ux%u\n", a0, M32(a1), M32(a1 + 4), M32(a1 + 8), M32(a1 + 12), M32(a1 + 16));
	} else if (is_(nm, "BinkDoFrameAsyncWait") && r) {
		if (e->calls == 1 || e->calls == 30 || e->calls % 300 == 0) blog_picture(e->calls);
#ifndef XRC_NO_TOOLS
		{ /* XRC_BINK_PLANES=N (tools): the raw planes of the Nth decoded frame to bink_planes_<frame>.yuv (Y, then cB, then cR,
		   * each w x h unpadded) -- to check the YUV -> RGB conversion against Bink's own */
			const char *pv = xrc_tool_env("XRC_BINK_PLANES");
			u32 fb = blog_fb, i = fb ? M32(fb + 0x14) : 99;
			if (pv && e->calls == (unsigned)atoi(pv) && fb && i < M32(fb) && i <= 8) {
				u32 b = fb + 0x18 + 0x30 * i, w = M32(fb + 4), h = M32(fb + 8), cw = M32(fb + 12), ch = M32(fb + 16), y, fr = a0 ? M32(a0 + 0xc) : 0;
				char pn[64]; FILE *pf;
				snprintf(pn, sizeof pn, "bink_planes_%u.yuv", fr);
				if ((pf = fopen(pn, "wb"))) {
					for (y = 0; y < h; y++) fwrite(xrc_mem + M32(b + 4) + y * M32(b + 8), 1, w, pf);
					for (y = 0; y < ch; y++) fwrite(xrc_mem + M32(b + 0x1c) + y * M32(b + 0x20), 1, cw, pf);
					for (y = 0; y < ch; y++) fwrite(xrc_mem + M32(b + 0x10) + y * M32(b + 0x14), 1, cw, pf);
					fclose(pf);
					fprintf(stderr, "xrc: Bink2: planes of frame %u (call %u) to %s: Y %ux%u, cB / cR %ux%u\n", fr, e->calls, pn, w, h, cw, ch);
				}
			}
		}
#endif
	} else if (is_(nm, "BinkRegisterFrameBuffers") && a1) {
		blog_fb = a1;
		if (e->calls > 1) return; /* (the game registers them again every frame: the first is logged) */
		u32 fr = a1 + 0x18;
		xrc_log("xrc: Bink2: frame buffers registered for %08x: buffer 0 Y %08x pitch %u, cR %08x, cB %08x%s\n", a0, M32(fr + 4), M32(fr + 8), M32(fr + 0x10),
		        M32(fr + 0x1c), M32(fr + 4) && M32(fr + 0x10) && M32(fr + 0x1c) ? "" : " (NOT SET: nothing can be shown)");
	} else if (is_(nm, "BinkNextFrame")) {
		if (e->calls == 1 || e->calls % 300 == 0)
			xrc_log("xrc: Bink2: %08x at frame %u of %u, %.1f s after BinkOpen\n", a0, a0 ? M32(a0 + 0xc) : 0, a0 ? M32(a0 + 8) : 0, blog_now() - blog_t_open);
	} else if (is_(nm, "BinkDoFrameAsync") || is_(nm, "BinkDoFrameAsyncWait") || is_(nm, "BinkDoFrame") || is_(nm, "BinkWait") || is_(nm, "BinkShouldSkip")
	           || is_(nm, "BinkGetRealtime") || is_(nm, "RADTimerRead") || is_(nm, "BinkSetSpeakerVolumes") || is_(nm, "BinkSetVolume")) {
		/* (counted only) */
	} else if (is_(nm, "BinkPause")) {
		if (e->calls <= 8) xrc_log("xrc: Bink2: BinkPause(%08x, %u) = %08x, %.2f s after BinkOpen\n", a0, a1, r, blog_now() - blog_t_open);
	} else if (e->calls <= 4) /* (the setup calls: BinkSetIO, BinkSetSoundSystem, BinkOpenXAudio2, BinkSetSoundTrack, BinkSetMemory, ...) */
		xrc_log("xrc: Bink2: %s(%08x, %08x, %08x) = %08x\n", nm, a0, a1, a2, r);
}

/* 4. the exe's imports from bink2w32.dll: to the DLL's exports (after the exe is loaded) */
/* the DLL's side of each of the exe's Bink imports (its export, or the log / trace wrapper around it): the exe's imports stay
 * on hle_bink.c, which routes each movie to the player that opened it (xrc_bink_target) */
static struct { const char *name; u32 a; } tgt[64];
static unsigned ntgt;
u32 xrc_bink_target(const char *name) {
	unsigned k;
	for (k = 0; k < ntgt; k++) if (!strcmp(tgt[k].name, name)) return tgt[k].a;
	return 0;
}
void xrc_bink_bind(void) {
	u32 opt, irva, desc;
	unsigned bound = 0, missing = 0;
	if (!xrc_bink_base) return;
	opt = XRC_IMAGE_BASE + M32(XRC_IMAGE_BASE + 0x3c) + 24;
	irva = M32(opt + 104);
	for (desc = XRC_IMAGE_BASE + irva; irva && M32(desc + 12); desc += 20) {
		u32 look, iat;
		if (!xrc_ieq((const char *)xrc_mem + XRC_IMAGE_BASE + M32(desc + 12), "bink2w32.dll")) continue;
		look = XRC_IMAGE_BASE + (M32(desc) ? M32(desc) : M32(desc + 16));
		iat = XRC_IMAGE_BASE + M32(desc + 16);
		for (; M32(look); look += 4, iat += 4) {
			u32 t = M32(look), a = 0;
			if (!(t & 0x80000000u)) a = xrc_bink_export((const char *)xrc_mem + XRC_IMAGE_BASE + t + 2);
			if (a && xrc_tool_env("XRC_BINK_TRACE")) a = xrc_import_add("bink2w32.dll", (const char *)xrc_mem + XRC_IMAGE_BASE + t + 2, bink_trace);
			else if (a && !(xrc_getenv("XRC_BINK_LOG") && !atoi(xrc_getenv("XRC_BINK_LOG"))) && nblog < sizeof blog / sizeof blog[0] && bink_fn(a)) {
				const char *nm = (const char *)xrc_mem + XRC_IMAGE_BASE + t + 2;
				u32 w = xrc_import_add("bink2w32.dll", nm, bink_log);
				if (w) { blog[nblog].name = nm; blog[nblog].fn = bink_fn(a); nblog++; a = w; }
			}
			if (a) {
				const char *nm = (const char *)xrc_mem + XRC_IMAGE_BASE + t + 2;
				unsigned h;
				for (h = 0; h < xrc_hle_bink_n && strcmp(xrc_hle_bink[h].name, nm); h++) {}
				if (h == xrc_hle_bink_n) M32(iat) = a; /* (one hle_bink.c has not: the DLL's for every movie) */
				else if (ntgt < sizeof tgt / sizeof tgt[0]) { tgt[ntgt].name = nm; tgt[ntgt].a = a; ntgt++; }
				bound++;
			}
			else { missing++; xrc_log("xrc: bink2w32.dll exports no %s: the HLE's\n", (t & 0x80000000u) ? "(ordinal)" : (const char *)xrc_mem + XRC_IMAGE_BASE + t + 2); }
		}
	}
	xrc_log("xrc: cutscenes: the game's bink2w32.dll loaded (translated: %u functions; %u of the game's Bink calls can go to it%s); %s first, the other player if a movie does not open\n",
	        xrc_bink_nfns, bound, missing ? ", some not" : "", xrc_bink_prefer() ? "Bink2" : "MP4");
}

/* 5. DllMain(hinst, DLL_PROCESS_ATTACH, 0), on the main thread's stack before the game's entry */
void xrc_bink_attach(XCtx *c) {
	u32 args[3] = {BINK_BASE, 1u, 0u};
	if (!xrc_bink_base) return;
	/* Bink's CPU check (100026c0) wants cpuid's MMX bit before it looks at SSE / SSE2, and the virtual CPU (xrc_cpuid)
	 * reports no MMX, so Bink would see no SIMD and skip its Bink2 video decoder (it needs SSE2: flag 8). Its cached
	 * result (the 0x80000000 bit marks it detected) is preset instead: MMX 1, SSE 4, SSE2 8 -- the ops the translator
	 * has; no SSE3 / SSSE3. */
	M32(0x10051b64u) = M32(0x10051b7cu) = 0x8000000du;
	if (!xrc_call_guest(c, xrc_bink_entry, 3, args)) xrc_log("xrc: bink2w32.dll: DllMain failed\n");
}
