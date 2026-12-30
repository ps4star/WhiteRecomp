/* hle_kernel32.c - KERNEL32 for the portable runtime: what the game's statically linked CRT (VC9) needs to start, plus
 * the simple process / memory / string / locale queries. Single guest thread for now: critical sections are no-ops,
 * Interlocked* are plain read-modify-writes. Every function pops its stdcall arguments (the count is the real API's).
 *
 * Kernel objects and files are in hle_kernel32_io.c. Not here yet (they stop the run by name): SEH
 * (RaiseException; RtlUnwind is modelled), DLL loading beyond module-handle lookups. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdint.h>
#include "xrc_rt.h"
#include "xrc_env.h" /* (xrc_setenv: XRC_UP_OUT, build_cmdline) */
#include <pthread.h>
#ifdef _WIN32 /* (the monitor's few: not windows.h, whose names this file defines for the guest) */
typedef struct { unsigned long cb, faults; size_t peak_ws, ws, qpp, qp, qpnp, qnp, pagefile, peak_pagefile, priv; } XPmc;
__declspec(dllimport) int __stdcall K32GetProcessMemoryInfo(void *proc, XPmc *pmc, unsigned long cb);
__declspec(dllimport) void *__stdcall GetCurrentProcess(void);
__declspec(dllimport) void __stdcall Sleep(unsigned long ms);
#else
#include <unistd.h>
#endif

#define A(i) xrc_arg(c, (i))
#define RET(v, n) do { c->eax = (u32)(v); xrc_stdcall_ret(c, (n)); return; } while (0)
#define S(a) ((char *)(xrc_mem + (u32)(a)))       /* a guest char string */
#define W16(a) ((u16 *)(xrc_mem + (u32)(a)))      /* a guest UTF-16 string */

/* Win32 error codes the stubs set */
#define ERROR_FILE_NOT_FOUND 2
#define ERROR_INVALID_HANDLE 6
#define ERROR_NOT_ENOUGH_MEMORY 8
#define ERROR_INSUFFICIENT_BUFFER 122
#define ERROR_PROC_NOT_FOUND 127
#define ERROR_MOD_NOT_FOUND 126
#define ERROR_INVALID_PARAMETER 87

/* GetLastError lives in the TEB (LastErrorValue, fs:[0x34]), where code may also read it directly */
static void set_err(u32 e) { M32(xrc_teb + 0x34) = e; }
/* XRC_TRACE_MEM=1 (tools): a line per VirtualAlloc / VirtualFree and big heap block */
static int mem_trace = -1;
#define MTRACE(...) do { if (mem_trace < 0) mem_trace = xrc_tool_env("XRC_TRACE_MEM") != 0; if (mem_trace) fprintf(stderr, __VA_ARGS__); } while (0)

static unsigned long long now_100ns(void) {
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	/* FILETIME: 100 ns units since 1601-01-01 */
	return (unsigned long long)ts.tv_sec * 10000000ull + (unsigned long long)ts.tv_nsec / 100ull + 116444736000000000ull;
}

/* ============================================================================================ guest memory
 * Two allocators in guest memory, under one lock (the HLE runs under the GIL, but the runtime's own threads use them
 * too).
 *
 * Address ranges (va_*): VirtualAlloc's reservations and the heap's big blocks share [XRC_VA_LO, XRC_VA_HI) in 64 KB
 * granules (Windows' allocation granularity): a bitmap of the granules in use and, at each range's first granule, its
 * length and kind. A free clears the range's bits, so it is one run with any free neighbours at once; a request takes
 * the first run it fits (from the bottom; xrc_va_down: from the top, above the heap). A freed range goes back to the
 * host (xrc_host_release): VirtualFree's decommitted as Windows does (on Windows a touch afterwards faults, as it would
 * there), the heap's big blocks discarded (the RAM given back, the pages still readable: the game has races). va_dirty:
 * granules that may hold old bytes, cleared before a range that must read zero is handed out; va_gone: granules
 * decommitted, committed again when reused.
 *
 * Heap (small blocks) in [XRC_HEAP_LO, XRC_HEAP_HI): each block has a 16-byte header {size, SMALL_MARK, magic,
 * capacity} before its payload (capacity: a multiple of 16). Free space is kept in host memory, never in the guest's
 * (a freed payload keeps its contents, as Windows' heap mostly does -- the game has races where a thread still calls
 * through an object just deleted by another): free blocks {header's address, size with the header} in TLSF bins (a
 * power of two split in 8; a request takes a block from the first non-empty bin whose every block fits it, and the
 * rest of that block stays free) and in two hashes, by start and by end, so a freed block merges with the free blocks
 * either side of it at once. Free space at the top goes back to the bump pointer (heap_next: the heap shrinks).
 * Blocks of BIG_MIN bytes and more are ranges (above), with the header {size, BIG_MARK, magic, capacity + 16}, as
 * Windows serves its big heap blocks with VirtualAlloc. All heap handles share it. XRC_MEM_RELEASE=0: freed ranges
 * are not given back to the host (xrc_rt.c). */
#define HEAP_MAGIC 0x50414548u /* "HEAP" */
#define BIG_MIN 0x80000u /* (Windows' x86 heap goes to VirtualAlloc from ~508 KB) */
#define BIG_MARK 0xffu
#define SMALL_MARK 0xfeu
#define GRAN 0x10000u
#define VA_VIRTUAL 1 /* a VirtualAlloc reservation */
#define VA_BIG 2     /* a big heap block */
#define BIT(m, g) ((unsigned)((m)[(g) >> 6] >> ((g) & 63)) & 1u)
static pthread_mutex_t mem_lock = PTHREAD_MUTEX_INITIALIZER;
static u32 heap_next;
/* guest memory the heap and VirtualAlloc leave alone: a DLL image loaded at its own base (xrc_bink_dll.c) */
u32 xrc_heap_hole_lo, xrc_heap_hole_hi;
/* the small blocks' free space (see above) */
#define FL_N 32
#define SL_BITS 3
#define SL_N (1u << SL_BITS)
typedef struct { u32 addr, size, next, prev, hs, he; } FreeBlk; /* next / prev: its bin's list; hs / he: the hashes' chains */
static FreeBlk *fb;                          /* (entry 0 unused: index 0 is "none") */
static u32 fb_cap, fb_spare, fb_count;       /* spare: unused entries (through next) */
static u32 bin_head[FL_N][SL_N], fl_map, sl_map[FL_N];
static u32 *hs_head, *he_head, h_bits;       /* the hashes: 1 << h_bits buckets each */
static u32 heap_free_bytes;
static u32 va_ng;                     /* granules in the region */
static unsigned long long *va_used, *va_dirty, *va_gone;
static u32 *va_len;                    /* at a range's first granule: its length in granules (else 0) */
static u8 *va_kind;                    /* at a range's first granule: VA_VIRTUAL / VA_BIG */
static u32 va_bytes[3];                /* in use, by kind */
static u32 va_low;                     /* the lowest range's address (xrc_va_down: the heap's limit), XRC_VA_HI if none */
static unsigned long long n_va_take, n_va_free, released_bytes; /* (the monitor's counts: XRC_MEM_EVERY_MS) */
static void mem_report(void);
static void mem_monitor_start(void);
static void mem_selftest(void);
static void h_grow(void);

void xrc_heap_init(void) {
	u32 w;
	heap_next = XRC_HEAP_LO;
	va_ng = (XRC_VA_HI - XRC_VA_LO) / GRAN;
	w = (va_ng + 63) / 64;
	va_used = calloc(w, 8); va_dirty = calloc(w, 8); va_gone = calloc(w, 8);
	va_len = calloc(va_ng, 4); va_kind = calloc(va_ng, 1);
	if (!va_used || !va_dirty || !va_gone || !va_len || !va_kind) { fprintf(stderr, "xrc: no memory for the guest allocator\n"); exit(2); }
	va_low = XRC_VA_HI;
	h_grow(); /* (the free list's hashes) */
	mem_monitor_start();
	if (xrc_tool_env("XRC_MEM_SELFTEST")) mem_selftest();
}

static void va_bits(unsigned long long *m, u32 g, u32 n, int v) {
	for (; n; g++, n--) {
		if (!(g & 63) && n >= 64) { m[g >> 6] = v ? ~0ull : 0; g += 63; n -= 63; continue; }
		if (v) m[g >> 6] |= 1ull << (g & 63); else m[g >> 6] &= ~(1ull << (g & 63));
	}
}
static u32 va_addr(u32 g) { return XRC_VA_LO + g * GRAN; }
static u32 heap_limit(void) { return xrc_va_down ? va_low : XRC_HEAP_HI; }
/* xrc_va_down: the first granule above the heap (the ranges stay above it) */
static u32 va_first(void) { return xrc_va_down && heap_next > XRC_VA_LO ? (heap_next - XRC_VA_LO + GRAN - 1) / GRAN : 0; }
static int va_busy(u32 g) {
	u32 a = va_addr(g);
	return BIT(va_used, g) || (xrc_heap_hole_hi && a < xrc_heap_hole_hi && a + GRAN > xrc_heap_hole_lo);
}
/* the first granule of a free run of n (xrc_va_down: the highest such run), or va_ng */
static u32 va_find(u32 n) {
	u32 g, run = 0, lo = va_first();
	if (!n || n > va_ng) return va_ng;
	if (!xrc_va_down) {
		for (g = lo; g < va_ng; g++) {
			if (!(g & 63) && va_used[g >> 6] == ~0ull) { run = 0; g += 63; continue; }
			if (va_busy(g)) { run = 0; continue; }
			if (++run == n) return g + 1 - n;
		}
	} else {
		for (g = va_ng; g-- > lo;) {
			if (va_busy(g)) { run = 0; continue; }
			if (++run == n) return g;
		}
	}
	return va_ng;
}
/* the largest free run, in bytes (what the next big request can still get) */
static u32 va_largest(void) {
	u32 g, run = 0, best = 0;
	for (g = va_first(); g < va_ng; g++) {
		if (va_busy(g)) run = 0;
		else if (++run > best) best = run;
	}
	return best * GRAN;
}
/* the range [g, g + n) taken (free: the caller checked); zero: it reads as zeros */
static u32 va_take(u32 g, u32 n, int kind, int zero) {
	u32 a = va_addr(g), k, e;
	for (k = 0; k < n; k++) /* (decommitted granules back) */
		if (BIT(va_gone, g + k)) {
			for (e = k; e < n && BIT(va_gone, g + e); e++) {}
			xrc_host_commit(va_addr(g + k), (e - k) * GRAN);
			k = e - 1;
		}
	va_bits(va_gone, g, n, 0);
	if (zero)
		for (k = 0; k < n; k++)
			if (BIT(va_dirty, g + k)) {
				for (e = k; e < n && BIT(va_dirty, g + e); e++) {}
				memset(xrc_mem + va_addr(g + k), 0, (size_t)(e - k) * GRAN);
				k = e - 1;
			}
	va_bits(va_used, g, n, 1);
	va_bits(va_dirty, g, n, 1);
	va_len[g] = n;
	va_kind[g] = (u8)kind;
	va_bytes[kind] += n * GRAN;
	n_va_take++;
	if (a < va_low) va_low = a;
	mem_report();
	return a;
}
static u32 va_alloc(u32 n, int kind, int zero) {
	u32 g = va_find(n);
	return g == va_ng ? 0 : va_take(g, n, kind, zero);
}
/* the first granule of the range holding guest address a, or va_ng */
static u32 va_owner(u32 a) {
	u32 g;
	if (a < XRC_VA_LO || a >= XRC_VA_HI) return va_ng;
	g = (a - XRC_VA_LO) / GRAN;
	if (g >= va_ng || !BIT(va_used, g)) return va_ng;
	while (!va_len[g]) g--; /* (the granules between a range's first and a are all its own) */
	return g;
}
/* the range starting at granule g freed, and given back to the host (how: XRC_HOST_DECOMMIT / _DISCARD) */
static void va_free(u32 g, int how) {
	u32 n = va_len[g], a = va_addr(g);
	va_bits(va_used, g, n, 0);
	va_bytes[va_kind[g]] -= n * GRAN;
	va_len[g] = 0;
	va_kind[g] = 0;
	n_va_free++;
	released_bytes += (unsigned long long)n * GRAN;
	if (xrc_host_release(a, n * GRAN, how)) va_bits(va_dirty, g, n, 0);
	if (how == XRC_HOST_DECOMMIT) va_bits(va_gone, g, n, 1);
	if (a == va_low) {
		for (g += n; g < va_ng && !BIT(va_used, g); g++) {}
		va_low = g < va_ng ? va_addr(g) : XRC_VA_HI;
	}
}

static void fb_oom(void) { fprintf(stderr, "xrc: no memory for the heap's free list\n"); exit(2); }
static int fls32(u32 v) { return 31 - __builtin_clz(v); }
static void bin_of(u32 size, u32 *f, u32 *s) { /* (size >= 32) */
	int l = fls32(size);
	*f = (u32)l;
	*s = (size >> (l - SL_BITS)) & (SL_N - 1u);
}
static u32 h_of(u32 a) { return (u32)((a >> 4) * 2654435761u) >> (32 - h_bits); }
static void h_add(u32 i) {
	u32 h = h_of(fb[i].addr);
	fb[i].hs = hs_head[h]; hs_head[h] = i;
	h = h_of(fb[i].addr + fb[i].size);
	fb[i].he = he_head[h]; he_head[h] = i;
}
/* the hashes twice as big (kept at no more entries than buckets) */
static void h_grow(void) {
	u32 b = h_bits ? h_bits + 1u : 12u, f, s, i, *a = calloc((size_t)1 << b, 4), *e = calloc((size_t)1 << b, 4);
	if (!a || !e) fb_oom();
	free(hs_head); free(he_head);
	hs_head = a; he_head = e; h_bits = b;
	for (f = 0; f < FL_N; f++)
		for (s = 0; s < SL_N; s++)
			for (i = bin_head[f][s]; i; i = fb[i].next) h_add(i);
}
static void fb_link(u32 i) {
	u32 f, s;
	bin_of(fb[i].size, &f, &s);
	fb[i].prev = 0;
	fb[i].next = bin_head[f][s];
	if (fb[i].next) fb[fb[i].next].prev = i;
	bin_head[f][s] = i;
	fl_map |= 1u << f;
	sl_map[f] |= 1u << s;
	h_add(i);
	heap_free_bytes += fb[i].size;
	fb_count++;
}
static void fb_del(u32 i) {
	u32 f, s, *pp;
	bin_of(fb[i].size, &f, &s);
	if (fb[i].prev) fb[fb[i].prev].next = fb[i].next; else bin_head[f][s] = fb[i].next;
	if (fb[i].next) fb[fb[i].next].prev = fb[i].prev;
	if (!bin_head[f][s]) { sl_map[f] &= ~(1u << s); if (!sl_map[f]) fl_map &= ~(1u << f); }
	for (pp = &hs_head[h_of(fb[i].addr)]; *pp != i; pp = &fb[*pp].hs) {}
	*pp = fb[i].hs;
	for (pp = &he_head[h_of(fb[i].addr + fb[i].size)]; *pp != i; pp = &fb[*pp].he) {}
	*pp = fb[i].he;
	heap_free_bytes -= fb[i].size;
	fb_count--;
	fb[i].next = fb_spare;
	fb_spare = i;
}
/* [addr, addr + size) free (size >= 32) */
static void fb_new(u32 addr, u32 size) {
	u32 i;
	if (!fb_spare) {
		u32 n = fb_cap ? fb_cap * 2u : 4096u, k;
		FreeBlk *q = realloc(fb, (size_t)n * sizeof *fb);
		if (!q) fb_oom();
		fb = q;
		for (k = n; k-- > (fb_cap ? fb_cap : 1u);) { fb[k].next = fb_spare; fb_spare = k; }
		fb_cap = n;
	}
	if (fb_count + 1u > (1u << h_bits)) h_grow();
	i = fb_spare;
	fb_spare = fb[i].next;
	fb[i].addr = addr;
	fb[i].size = size;
	fb_link(i);
}
static u32 fb_starting(u32 a) { u32 i = hs_head[h_of(a)]; while (i && fb[i].addr != a) i = fb[i].hs; return i; }
static u32 fb_ending(u32 a) { u32 i = he_head[h_of(a)]; while (i && fb[i].addr + fb[i].size != a) i = fb[i].he; return i; }
/* a free block of at least t bytes (from the first bin all of whose blocks are that big), or 0 */
static u32 fb_find(u32 t) {
	u32 f, s, m, r = t + (1u << (fls32(t) - SL_BITS)) - 1u;
	if (r < t) return 0;
	bin_of(r, &f, &s);
	m = sl_map[f] & (~0u << s);
	if (!m) {
		m = f + 1u < FL_N ? fl_map & (~0u << (f + 1u)) : 0;
		if (!m) return 0;
		f = (u32)__builtin_ctz(m);
		m = sl_map[f];
	}
	return bin_head[f][__builtin_ctz(m)];
}
/* the heap's bump pointer moved on by t bytes: the block's header address, or 0 (no room) */
static u32 heap_bump(u32 t) {
	u32 b = heap_next;
	if (xrc_heap_hole_hi && b < xrc_heap_hole_hi && b + t > xrc_heap_hole_lo) { /* (over a loaded DLL: bink2w32.dll) */
		if (xrc_heap_hole_lo > b && xrc_heap_hole_lo - b >= 32u) fb_new(b, xrc_heap_hole_lo - b); /* (the gap below it: free) */
		b = xrc_heap_hole_hi;
	}
	if (b + t < b || b + t > heap_limit()) return 0;
	heap_next = b + t;
	mem_report();
	return b;
}

static unsigned big_dirty_reuse; static unsigned long long big_dirty_bytes; /* (big blocks reused dirty, without HEAP_ZERO_MEMORY) */
static u32 big_alloc(u32 n, int zero) {
	u32 k, a;
	if (n > 0xffffffffu - 16u - GRAN) return 0;
	k = (n + 16u + GRAN - 1u) / GRAN;
	/* (always zeros, HEAP_ZERO_MEMORY or not: Windows' heap gives a block this big its own fresh VirtualAlloc memory, and
	 * games count on it -- since freed blocks are kept, not discarded (12-10), a reused one held its old bytes: White /
	 * Alba "models load in parts" 12-12 / 12-13. Only reused granules are cleared.) */
	{ /* XRC_BIGZERO=0: as before 12-13 (cleared only for HEAP_ZERO_MEMORY). Counted: reused dirty blocks the game took
	   * without asking for zeros (XRC_MEM_EVERY_MS / the tools log) */
		static int bz = -1;
		u32 g;
		if (bz < 0) { const char *e = xrc_getenv("XRC_BIGZERO"); bz = !e || *e != '0'; }
		if ((g = va_find(k)) == va_ng) return 0;
		if (!zero) {
			u32 j;
			for (j = 0; j < k; j++) if (BIT(va_dirty, g + j)) { big_dirty_reuse++; big_dirty_bytes += (unsigned long long)k * GRAN; break; }
		}
		a = va_take(g, k, VA_BIG, bz ? 1 : zero);
	}
	M32(a) = n; M32(a + 4) = BIG_MARK; M32(a + 8) = HEAP_MAGIC; M32(a + 12) = k * GRAN;
	MTRACE("xrc mem: big alloc %x -> %08x (cap %x)\n", n, a + 16u, k * GRAN);
	return a + 16u;
}

/* a small block's size with its header, for an n-byte payload (at least 16 bytes of payload) */
static u32 small_size(u32 n) { return 16u + (n > 16u ? (n + 15u) & ~15u : 16u); }

static u32 heap_alloc_nl(u32 n, int zero) {
	u32 t, b, i, s;
	if (n > 0x7fffffffu) return 0;
	if (n >= BIG_MIN) return big_alloc(n, zero);
	t = small_size(n);
	if ((i = fb_find(t)) != 0) {
		b = fb[i].addr;
		s = fb[i].size;
		fb_del(i);
		if (s - t >= 32u) fb_new(b + t, s - t); /* (the rest stays free) */
		else t = s;
	} else if (!(b = heap_bump(t))) {
		return 0;
	}
	M32(b) = n; M32(b + 4) = SMALL_MARK; M32(b + 8) = HEAP_MAGIC; M32(b + 12) = t - 16u;
	if (zero) memset(xrc_mem + b + 16u, 0, n);
	return b + 16u;
}

/* p a live heap block's payload: 1 (a small block) or 2 (a big one), else 0 */
static int heap_block(u32 p) {
	u32 g;
	if (p >= XRC_HEAP_LO + 16u && p < heap_next) return M32(p - 8) == HEAP_MAGIC && M32(p - 12) == SMALL_MARK;
	if (p < 16u || (g = va_owner(p - 16u)) == va_ng || va_kind[g] != VA_BIG || va_addr(g) != p - 16u) return 0;
	return M32(p - 8) == HEAP_MAGIC ? 2 : 0;
}
static u32 block_cap(u32 p) { return M32(p - 12) == BIG_MARK ? M32(p - 4) - 16u : M32(p - 4); }

static int heap_free_nl(u32 p) {
	u32 b, t, i;
	int k;
	if (!p) return 1;
	if (!(k = heap_block(p))) return 0;
	M32(p - 8) = 0; /* (a double free is then caught) */
	if (k == 2) {
		MTRACE("xrc mem: big free %08x (cap %x)\n", p, M32(p - 4));
		va_free(va_owner(p - 16u), XRC_HOST_DISCARD);
		return 1;
	}
	b = p - 16u;
	t = M32(p - 4) + 16u;
	if ((i = fb_starting(b + t)) != 0) { t += fb[i].size; fb_del(i); } /* (merged with the free block after it) */
	if ((i = fb_ending(b)) != 0) { b = fb[i].addr; t += fb[i].size; fb_del(i); } /* (and the one before) */
	if (b + t == heap_next) heap_next = b; /* (at the top: back to the bump pointer) */
	else fb_new(b, t);
	return 1;
}

/* a small block grown in place to an n-byte payload (n < BIG_MIN), from the free block after it or the top: 1 if done */
static int small_grow(u32 p, u32 n) {
	u32 cap = M32(p - 4), want = small_size(n) - 16u, end = p + cap, i, s, room;
	if (want <= cap) return 1;
	if ((i = fb_starting(end)) != 0 && cap + fb[i].size >= want) {
		s = fb[i].size;
		fb_del(i);
		room = cap + s;
		if (room - want >= 32u) { fb_new(p + want, room - want); room = want; }
		M32(p - 4) = room;
		return 1;
	}
	if (end == heap_next && !(xrc_heap_hole_hi && end < xrc_heap_hole_hi && p + want > xrc_heap_hole_lo) && p + want > p && p + want <= heap_limit()) {
		heap_next = p + want;
		M32(p - 4) = want;
		mem_report();
		return 1;
	}
	return 0;
}

static u32 heap_realloc_nl(u32 p, u32 n, int zero) {
	u32 old, q;
	int k;
	if (!p) return heap_alloc_nl(n, zero);
	if (!(k = heap_block(p))) return 0;
	old = M32(p - 16);
	if ((n >= BIG_MIN) == (k == 2) && (n <= block_cap(p) || (k == 1 && small_grow(p, n)))) {
		if (zero && n > old) memset(xrc_mem + p + old, 0, n - old);
		M32(p - 16) = n;
		return p;
	}
	q = heap_alloc_nl(n, 0);
	if (!q) return 0;
	memcpy(xrc_mem + q, xrc_mem + p, old < n ? old : n);
	if (zero && n > old) memset(xrc_mem + q + old, 0, n - old);
	heap_free_nl(p);
	return q;
}

u32 xrc_heap_alloc(u32 n, int zero) {
	u32 p;
	pthread_mutex_lock(&mem_lock);
	p = heap_alloc_nl(n, zero);
	pthread_mutex_unlock(&mem_lock);
	return p;
}
int xrc_heap_free(u32 p) {
	int r;
	pthread_mutex_lock(&mem_lock);
	r = heap_free_nl(p);
	pthread_mutex_unlock(&mem_lock);
	return r;
}
u32 xrc_heap_size(u32 p) {
	u32 r;
	pthread_mutex_lock(&mem_lock);
	r = heap_block(p) ? M32(p - 16) : 0xffffffffu;
	pthread_mutex_unlock(&mem_lock);
	return r;
}
u32 xrc_heap_realloc(u32 p, u32 n, int zero) {
	u32 q;
	pthread_mutex_lock(&mem_lock);
	q = heap_realloc_nl(p, n, zero);
	pthread_mutex_unlock(&mem_lock);
	return q;
}

/* XRC_MEM_SELFTEST=1 (tools): random small / big heap block and VirtualAlloc traffic, checked (every block keeps its
 * own fill: nothing overlaps; zeroed requests read zero; all freed, the ranges are one free run again), then exit */
static void mem_selftest(void) {
	enum { N = 2048, OPS = 30000 };
	static u32 ptr[N], len[N];
	static u8 kind[N], fill[N];
	unsigned s = 12345u;
	u32 i, j, k, n, start_largest = va_largest(), start_heap = heap_next, bad = 0, nz = 0, nva = 0, nbig = 0, nre = 0;
	long op;
	for (op = 0; op < OPS * 2 && !bad; op++) {
		s = s * 1103515245u + 12345u;
		i = (s >> 8) % N;
		if (ptr[i]) {
			u32 step = len[i] > 65536u ? 4093u : 1u;
			for (j = 0; j < len[i]; j += step) if (xrc_mem[ptr[i] + j] != fill[i]) { bad = 1; fprintf(stderr, "xrc mem selftest: block %08x+%x byte %x is %02x, not %02x\n", ptr[i], len[i], j, xrc_mem[ptr[i] + j], fill[i]); break; }
			if (!bad && kind[i] == 1 && ((s >> 20) & 3) == 0) { /* (a realloc: the bytes kept, then a new fill) */
				u32 n2 = ((s >> 4) & 1) ? len[i] + 1u + (s >> 12) % 8192u : 1u + (s >> 12) % 65536u, q = heap_realloc_nl(ptr[i], n2, 0), m = len[i] < n2 ? len[i] : n2;
				if (!q) { bad = 7; fprintf(stderr, "xrc mem selftest: realloc to %x failed\n", n2); break; }
				for (j = 0; j < m; j += step) if (xrc_mem[q + j] != fill[i]) { bad = 8; fprintf(stderr, "xrc mem selftest: realloc %08x+%x -> %08x+%x byte %x is %02x, not %02x\n", ptr[i], len[i], q, n2, j, xrc_mem[q + j], fill[i]); break; }
				ptr[i] = q; len[i] = n2; fill[i] = (u8)(1u + (op * 13u) % 255u);
				memset(xrc_mem + q, fill[i], n2);
				nre++;
				continue;
			}
			if (kind[i] == 2) { if (!(va_owner(ptr[i]) < va_ng)) bad = 2; else va_free(va_owner(ptr[i]), XRC_HOST_DECOMMIT); }
			else if (!heap_free_nl(ptr[i])) bad = 3;
			ptr[i] = 0;
			continue;
		}
		s = s * 1103515245u + 12345u;
		k = (s >> 16) % 10;
		s = s * 1103515245u + 12345u;
		n = k < 7 ? 1 + (s >> 8) % 65536u : k < 9 ? BIG_MIN + (s >> 4) % 0x400000u : 1 + (s >> 4) % 0x1000000u;
		kind[i] = k < 9 ? 1 : 2;
		{
			int zero = kind[i] == 2 || (s & 1);
			u32 p = kind[i] == 2 ? va_alloc((n + GRAN - 1) / GRAN, VA_VIRTUAL, 1) : heap_alloc_nl(n, zero);
			if (!p) { fprintf(stderr, "xrc mem selftest: no memory for %x bytes (op %ld)\n", n, op); bad = 4; break; }
			if (zero) {
				u32 step = n > 65536u ? 4093u : 1u;
				for (j = 0; j < n; j += step) if (xrc_mem[p + j]) { bad = 5; fprintf(stderr, "xrc mem selftest: zeroed block %08x+%x byte %x is %02x\n", p, n, j, xrc_mem[p + j]); break; }
				nz++;
			}
			ptr[i] = p; len[i] = n; fill[i] = (u8)(1u + (op * 7u) % 255u);
			memset(xrc_mem + p, fill[i], n);
			if (kind[i] == 2) nva++; else if (n >= BIG_MIN) nbig++;
		}
	}
	for (i = 0; i < N; i++)
		if (ptr[i]) { if (kind[i] == 2) va_free(va_owner(ptr[i]), XRC_HOST_DECOMMIT); else heap_free_nl(ptr[i]); }
	{
		/* (xrc_va_down: the heap grew into the shared region meanwhile) */
		u32 want = start_largest - (xrc_va_down ? ((heap_next - start_heap + GRAN - 1u) / GRAN + 1u) * GRAN : 0), used = 0;
		for (i = 0; i < (va_ng + 63) / 64; i++) used |= va_used[i] != 0;
		if (!bad && (used || va_bytes[VA_VIRTUAL] || va_bytes[VA_BIG] || va_largest() < want || heap_next != start_heap || fb_count || heap_free_bytes)) bad = 6;
	}
	if (bad == 6) {
		fprintf(stderr, "xrc mem selftest: after freeing all: VirtualAlloc %u, big %u bytes in use, largest free %u of %u MB; heap top %08x (from %08x), %u free blocks of %u bytes\n", va_bytes[VA_VIRTUAL], va_bytes[VA_BIG], va_largest() >> 20, start_largest >> 20, heap_next, start_heap, fb_count, heap_free_bytes);
	}
	fprintf(stderr, "xrc mem selftest: %s (%ld ops, %u zeroed checked, %u reallocs, %u big blocks, %u VirtualAlloc ranges; free blocks hashed: %u buckets)\n", bad ? "FAILED" : "ok", op, nz, nre, nbig, nva, 1u << h_bits);
	exit(bad ? 1 : 0);
}

static void hle_GetProcessHeap(XCtx *c) { RET(XRC_PROCESS_HEAP, 0); }
static void hle_HeapCreate(XCtx *c) { static u32 n; RET(XRC_PROCESS_HEAP + 0x10000u * ++n, 3); }
static void mem_fail(const char *what, u32 n) {
	fprintf(stderr, "xrc: %s(%u bytes) failed: heap at %08x of %08x; VirtualAlloc %u MB + big blocks %u MB in use, largest free range %u MB\n",
	        what, n, heap_next, heap_limit(), va_bytes[VA_VIRTUAL] >> 20, va_bytes[VA_BIG] >> 20, va_largest() >> 20);
	set_err(ERROR_NOT_ENOUGH_MEMORY);
}
static void hle_HeapAlloc(XCtx *c) {
	u32 p;
	pthread_mutex_lock(&mem_lock);
	p = heap_alloc_nl(A(2), (A(1) & 8) != 0); /* HEAP_ZERO_MEMORY */
	if (!p) mem_fail("HeapAlloc", A(2));
	pthread_mutex_unlock(&mem_lock);
	RET(p, 3);
}
static void hle_HeapFree(XCtx *c) { RET(xrc_heap_free(A(2)), 3); }
static void hle_HeapReAlloc(XCtx *c) {
	u32 p, q = A(2);
	pthread_mutex_lock(&mem_lock);
	if (A(1) & 0x10) /* HEAP_REALLOC_IN_PLACE_ONLY */
	{
		int k = heap_block(q);
		p = k && (A(3) >= BIG_MIN) == (k == 2) && (A(3) <= block_cap(q) || (k == 1 && small_grow(q, A(3)))) ? heap_realloc_nl(q, A(3), (A(1) & 8) != 0) : 0;
	}
	else
		p = heap_realloc_nl(q, A(3), (A(1) & 8) != 0);
	if (!p) { if (A(1) & 0x10) set_err(ERROR_NOT_ENOUGH_MEMORY); else mem_fail("HeapReAlloc", A(3)); }
	pthread_mutex_unlock(&mem_lock);
	RET(p, 4);
}
static void hle_HeapSize(XCtx *c) { RET(xrc_heap_size(A(2)), 3); }
static void hle_LocalAlloc(XCtx *c) { RET(xrc_heap_alloc(A(1), (A(0) & 0x40) != 0), 2); } /* LMEM_ZEROINIT */
static void hle_LocalFree(XCtx *c) { RET(xrc_heap_free(A(0)) ? 0 : A(0), 1); }
static void hle_GlobalLock(XCtx *c) { RET(A(0), 1); }
static void hle_GlobalUnlock(XCtx *c) { RET(1, 1); }

/* the guest memory in use, printed each time it reaches another 64 MB (a high-water mark) */
static void mem_report(void) {
	static u32 last;
	u32 h = (heap_next - XRC_HEAP_LO - heap_free_bytes) >> 20, v = (va_bytes[VA_VIRTUAL] + va_bytes[VA_BIG]) >> 20;
	if ((h + v) / 64 > last) {
		last = (h + v) / 64;
		fprintf(stderr, "xrc: guest memory in use: heap %u MB, VirtualAlloc %u MB + big blocks %u MB, of %u MB\n", h,
		        va_bytes[VA_VIRTUAL] >> 20, va_bytes[VA_BIG] >> 20, (u32)((xrc_va_down ? XRC_VA_HI - XRC_HEAP_LO : (XRC_HEAP_HI - XRC_HEAP_LO) + (XRC_VA_HI - XRC_VA_LO)) >> 20));
	}
}
/* XRC_MEM_EVERY_MS=N: every N ms, a line of the memory in use -- the guest's: the heap's small blocks (as far as they
 * reached: freed ones are reused, not returned), its big blocks and VirtualAlloc's in use, and the largest free range
 * left (fragmentation); the process's: its working set (the RAM it has) and its commit / virtual size */
static void *mem_monitor(void *arg) {
	u32 ms = (u32)(uintptr_t)arg;
	for (;;) {
		unsigned long long ws = 0, priv = 0;
		u32 heap, hfree, big, va, largest;
		static unsigned long long faults_prev, take_prev, free_prev, rel_prev;
		unsigned long long faults = 0, takes, frees, rel;
#ifdef _WIN32
		XPmc pm;
		Sleep(ms);
		memset(&pm, 0, sizeof pm);
		pm.cb = sizeof pm;
		if (K32GetProcessMemoryInfo(GetCurrentProcess(), &pm, sizeof pm)) { ws = pm.ws; priv = pm.priv; faults = pm.faults; }
#else
		struct timespec ts = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000L};
		FILE *f;
		unsigned long sz = 0, res = 0;
		nanosleep(&ts, 0);
		if ((f = fopen("/proc/self/statm", "r")) != 0) {
			if (fscanf(f, "%lu %lu", &sz, &res) == 2) { ws = (unsigned long long)res * (unsigned long long)sysconf(_SC_PAGESIZE); priv = (unsigned long long)sz * (unsigned long long)sysconf(_SC_PAGESIZE); }
			fclose(f);
		}
#endif
		pthread_mutex_lock(&mem_lock);
		heap = (heap_next - XRC_HEAP_LO - heap_free_bytes) >> 20;
		hfree = heap_free_bytes >> 20;
		big = va_bytes[VA_BIG] >> 20;
		va = va_bytes[VA_VIRTUAL] >> 20;
		largest = va_largest() >> 20;
		takes = n_va_take; frees = n_va_free; rel = released_bytes;
		pthread_mutex_unlock(&mem_lock);
		fprintf(stderr, "xrc: mem: guest heap %u MB (+ %u MB free in it), big blocks %u MB, VirtualAlloc %u MB, largest free range %u MB | process: working set %llu MB, %s %llu MB\n",
		        heap, hfree, big, va, largest, ws >> 20,
#ifdef _WIN32
		        "commit",
#else
		        "virtual",
#endif
		        priv >> 20);
		fprintf(stderr, "xrc: mem: in the last %u ms: %llu page faults, %llu ranges taken and %llu freed (VirtualAlloc + big heap blocks), %llu MB given back to the system; big blocks reused with old bytes (no HEAP_ZERO_MEMORY): %u so far, %llu MB\n", ms, faults - faults_prev, takes - take_prev, frees - free_prev, (rel - rel_prev) >> 20, big_dirty_reuse, big_dirty_bytes >> 20);
		faults_prev = faults; take_prev = takes; free_prev = frees; rel_prev = rel;
	}
	return 0;
}
static void mem_monitor_start(void) {
	const char *e = xrc_getenv("XRC_MEM_EVERY_MS");
	pthread_t th;
	u32 ms = e ? (u32)atoi(e) : 0;
	if (!ms) return;
	if (ms < 100) ms = 100;
	if (pthread_create(&th, 0, mem_monitor, (void *)(uintptr_t)ms) == 0) pthread_detach(th);
}

#ifndef XRC_NO_TOOLS
/* (tools: XRC_LIVE_DUMP) the projection matrices with y scale = asp * x scale, in the ranges in use, as xrc_mem_find_pairs; only
 * those with 80 bytes before and 192 after in their granule */
static int find_proj(u32 a, u32 e, float asp, u32 *out, int found, int max) {
	u32 q;
	for (q = a + 80; q + 192 <= e && found < max; q += 4) {
		const u32 *w = (const u32 *)(xrc_mem + q);
		float x, y;
		memcpy(&x, w, 4); memcpy(&y, w + 5, 4);
		if (x > 0.05f && x < 100.0f && !w[1] && !w[2] && !w[3] && !w[4] && y > asp * x * 0.9995f && y < asp * x * 1.0005f) out[found++] = q;
	}
	return found;
}
int xrc_mem_find_proj(float asp, u32 *out, int max) {
	u32 g, a;
	int found = 0;
	for (g = 0; g < va_ng && found < max; g++) {
		pthread_mutex_lock(&mem_lock);
		if (BIT(va_used, g) && !BIT(va_gone, g)) found = find_proj(va_addr(g), va_addr(g) + GRAN, asp, out, found, max);
		pthread_mutex_unlock(&mem_lock);
	}
	for (a = XRC_HEAP_LO; found < max; a += GRAN) {
		u32 top;
		pthread_mutex_lock(&mem_lock);
		top = heap_next;
		if (a < top) found = find_proj(a, top - a > GRAN ? a + GRAN : top, asp, out, found, max);
		pthread_mutex_unlock(&mem_lock);
		if (a >= top) break;
	}
	return found;
}
#endif
/* (hle_d3d9.c, live_cam) whether the n bytes at a are in a range in use, or in the small blocks' heap: a look at words around a
 * place the scan found, without a fault where the block before it is not there. Any thread */
int xrc_mem_used(u32 a, u32 n) {
	u32 e = a + n - 1u, g;
	int ok = 0;
	if (!n || e < a) return 0;
	pthread_mutex_lock(&mem_lock);
	if (a >= XRC_HEAP_LO && e < heap_next) ok = 1;
	else if (a >= XRC_VA_LO && (e - XRC_VA_LO) / GRAN < va_ng) {
		ok = 1;
		for (g = (a - XRC_VA_LO) / GRAN; g <= (e - XRC_VA_LO) / GRAN; g++) if (!BIT(va_used, g) || BIT(va_gone, g)) ok = 0;
	}
	pthread_mutex_unlock(&mem_lock);
	return ok;
}
/* (a live resolution change, hle_d3d9.c) each place in the ranges in use -- VirtualAlloc's and the big heap blocks -- where
 * one of the n pairs of u32s (pairs[2i], pairs[2i + 1]; the second ffffffff: any) stands, 4-aligned: up to max addresses into out. Any thread: one
 * granule at a time under the allocator's lock (a range cannot be freed or decommitted while it is read; the game's
 * threads wait at most one granule's scan, a few microseconds). */
int xrc_mem_find_pairs(const u32 *pairs, int n, u32 *out, int max) {
	u32 g = 0;
	int found = 0, k;
	while (g < va_ng && found < max) {
		u32 a, q;
		pthread_mutex_lock(&mem_lock);
		if (!BIT(va_used, g) || BIT(va_gone, g)) { pthread_mutex_unlock(&mem_lock); g++; continue; }
		a = va_addr(g);
		for (q = a; q < a + GRAN - 4u && found < max; q += 4) {
			u32 v = *(const u32 *)(xrc_mem + q);
			for (k = 0; k < n; k++)
				if (v == pairs[2 * k] && (pairs[2 * k + 1] == 0xffffffffu || *(const u32 *)(xrc_mem + q + 4) == pairs[2 * k + 1])) { out[found++] = q; break; }
		}
		pthread_mutex_unlock(&mem_lock);
		g++;
	}
	{ /* (the small blocks' heap too, 64 KB at a time: [XRC_HEAP_LO, its top)) */
		u32 a = XRC_HEAP_LO, top, q, e;
		while (found < max) {
			pthread_mutex_lock(&mem_lock);
			top = heap_next;
			if (a >= top) { pthread_mutex_unlock(&mem_lock); break; }
			e = top - a > GRAN ? a + GRAN : top;
			for (q = a; q + 8 <= e && found < max; q += 4) {
				u32 v = *(const u32 *)(xrc_mem + q);
				for (k = 0; k < n; k++)
					if (v == pairs[2 * k] && (pairs[2 * k + 1] == 0xffffffffu || *(const u32 *)(xrc_mem + q + 4) == pairs[2 * k + 1])) { out[found++] = q; break; }
			}
			pthread_mutex_unlock(&mem_lock);
			a = e;
		}
	}
	return found;
}

/* VirtualAlloc / VirtualFree on the address ranges above. A reservation is committed as a whole (its pages are all
 * there: committing within it only brings back pages VirtualFree decommitted); MEM_RESET is a no-op (the contents
 * may stay). An address outside the region is returned as given (as before: nothing there to manage). */
#define MEM_COMMIT_ 0x1000u
#define MEM_RESERVE_ 0x2000u
#define MEM_DECOMMIT_ 0x4000u
#define MEM_RELEASE_ 0x8000u
#define MEM_RESET_ 0x80000u
#define MEM_RESET_UNDO_ 0x1000000u
#define ERROR_INVALID_ADDRESS 487
static void hle_VirtualAlloc(XCtx *c) {
	u32 addr = A(0), size = A(1), type = A(2), p = 0, g, n, k, end;
	MTRACE("xrc mem: VirtualAlloc(%08x, %x, type %x, prot %x) from %08x\n", addr, size, type, A(3), M32(c->esp));
	pthread_mutex_lock(&mem_lock);
	if (type & (MEM_RESET_ | MEM_RESET_UNDO_)) {
		p = addr;
	} else if (!addr) {
		n = (u32)(((unsigned long long)size + GRAN - 1u) / GRAN);
		if (n) p = va_alloc(n, VA_VIRTUAL, 1);
		if (!p) mem_fail("VirtualAlloc", size);
	} else if ((g = va_owner(addr)) != va_ng) { /* committing in a reservation */
		end = va_addr(g) + va_len[g] * GRAN;
		p = addr & ~0xfffu;
		{ unsigned long long e = ((unsigned long long)addr + size + 0xfffu) & ~0xfffull; k = e < end ? (u32)e : end; }
		if (type & MEM_COMMIT_) xrc_host_commit(p, k - p);
	} else if (addr >= XRC_VA_LO && addr < XRC_VA_HI) { /* a reservation where the caller wants it */
		g = (addr - XRC_VA_LO) / GRAN;
		n = (u32)(((unsigned long long)addr + size - va_addr(g) + GRAN - 1u) / GRAN);
		for (k = 0; k < n && g + k < va_ng && g + k >= va_first() && !va_busy(g + k); k++) {}
		if (n && k == n) p = va_take(g, n, VA_VIRTUAL, 1);
		else set_err(ERROR_INVALID_ADDRESS);
	} else {
		p = addr & ~0xfffu;
	}
	pthread_mutex_unlock(&mem_lock);
	RET(p, 4);
}
static void hle_VirtualFree(XCtx *c) {
	u32 addr = A(0), size = A(1), type = A(2), g, ok = 1, lo, hi, end, k;
	MTRACE("xrc mem: VirtualFree(%08x, %x, type %x) from %08x\n", addr, size, type, M32(c->esp));
	pthread_mutex_lock(&mem_lock);
	g = va_owner(addr);
	if (g == va_ng || va_kind[g] != VA_VIRTUAL) {
		/* not a reservation: outside the region, as given back by VirtualAlloc (nothing to do); in it, an error */
		if (addr >= XRC_VA_LO && addr < XRC_VA_HI) { ok = 0; set_err(ERROR_INVALID_ADDRESS); }
	} else if (type & MEM_RELEASE_) {
		if (addr != va_addr(g) || size) { ok = 0; set_err(ERROR_INVALID_PARAMETER); }
		else va_free(g, XRC_HOST_DECOMMIT);
	} else if (type & MEM_DECOMMIT_) {
		end = va_addr(g) + va_len[g] * GRAN;
		lo = addr & ~0xfffu;
		hi = size && (unsigned long long)addr + size + 0xfffu < end ? (u32)((addr + size + 0xfffu) & ~0xfffu) : end;
		if (xrc_host_release(lo, hi - lo, XRC_HOST_DECOMMIT)) /* (the granules it covers whole read zero again) */
			for (k = (lo - XRC_VA_LO + GRAN - 1u) / GRAN; va_addr(k) + GRAN <= hi; k++) va_dirty[k >> 6] &= ~(1ull << (k & 63));
		else /* (not given back -- XRC_MEM_RELEASE=0, huge pages, a host page only partly in it: still there, so zeroed
		      * here: Windows gives zeros when the pages are committed again) */
			memset(xrc_mem + lo, 0, hi - lo);
		for (k = (lo - XRC_VA_LO) / GRAN; va_addr(k) < hi; k++) va_gone[k >> 6] |= 1ull << (k & 63);
	} else {
		ok = 0;
		set_err(ERROR_INVALID_PARAMETER);
	}
	pthread_mutex_unlock(&mem_lock);
	RET(ok, 3);
}

static void hle_GlobalMemoryStatus(XCtx *c) {
	u32 p = A(0);
	memset(xrc_mem + p, 0, 32);
	M32(p + 0) = 32; M32(p + 4) = 25;           /* dwLength, dwMemoryLoad */
	M32(p + 8) = 0x7fff0000u; M32(p + 12) = 0x60000000u; /* total / available physical */
	M32(p + 16) = 0xffff0000u; M32(p + 20) = 0xc0000000u; /* page file */
	if (xrc_guest_2gb) { M32(p + 24) = 0x7ffe0000u; M32(p + 28) = 0x60000000u; } /* virtual: 2 GB (as the original gets) */
	else { M32(p + 24) = 0xfffe0000u; M32(p + 28) = 0xc0000000u; } /* virtual (a large-address-aware 32-bit process) */
	RET(0, 1);
}
static void hle_GlobalMemoryStatusEx(XCtx *c) {
	u32 p = A(0);
	memset(xrc_mem + p, 0, 64);
	M32(p + 0) = 64; M32(p + 4) = 25;
	M32(p + 8) = 0; M32(p + 12) = 2;            /* ullTotalPhys 8 GB */
	M32(p + 16) = 0; M32(p + 20) = 1;           /* ullAvailPhys 4 GB */
	M32(p + 24) = 0; M32(p + 28) = 3;           /* ullTotalPageFile */
	M32(p + 32) = 0; M32(p + 36) = 2;
	M32(p + 40) = xrc_guest_2gb ? 0x7ffe0000u : 0xfffe0000u; M32(p + 44) = 0; /* ullTotalVirtual 2 / 4 GB */
	M32(p + 48) = xrc_guest_2gb ? 0x60000000u : 0xc0000000u; M32(p + 52) = 0;
	RET(1, 1);
}

/* ============================================================================================ TLS */
#define TLS_SLOTS 64
static u8 tls_used[TLS_SLOTS];
/* the slots are the TEB's TlsSlots (fs:[0xe10 + 4 * i]), where compiled code may read them directly */
static void hle_TlsAlloc(XCtx *c) {
	u32 i;
	for (i = 0; i < TLS_SLOTS; i++)
		if (!tls_used[i]) { tls_used[i] = 1; M32(xrc_teb + 0xe10 + 4 * i) = 0; RET(i, 0); }
	RET(0xffffffffu, 0); /* TLS_OUT_OF_INDEXES */
}
static void hle_TlsFree(XCtx *c) { if (A(0) < TLS_SLOTS) tls_used[A(0)] = 0; RET(1, 1); }
static void hle_TlsGetValue(XCtx *c) {
	if (A(0) >= TLS_SLOTS) { set_err(ERROR_INVALID_PARAMETER); RET(0, 1); }
	set_err(0);
	RET(M32(xrc_teb + 0xe10 + 4 * A(0)), 1);
}
static void hle_TlsSetValue(XCtx *c) {
	if (A(0) >= TLS_SLOTS) RET(0, 2);
	M32(xrc_teb + 0xe10 + 4 * A(0)) = A(1);
	RET(1, 2);
}

/* ============================================================================================ synchronization */
/* CRITICAL_SECTION: DebugInfo LockCount RecursionCount OwningThread LockSemaphore SpinCount; kept in the guest's
 * struct (RecursionCount, OwningThread = the thread id) */
static void cs_init(u32 cs, u32 spin) { memset(xrc_mem + cs, 0, 24); M32(cs + 4) = 0xffffffffu; M32(cs + 20) = spin; }
static void hle_InitializeCriticalSection(XCtx *c) { cs_init(A(0), 0); RET(0, 1); }
static void hle_InitializeCriticalSectionAndSpinCount(XCtx *c) { cs_init(A(0), A(1)); RET(1, 2); }
static int cs_try(u32 cs) {
	u32 me = xrc_thread_id();
	if (M32(cs + 12) && M32(cs + 12) != me) return 0;
	M32(cs + 12) = me;
	M32(cs + 8)++;
	return 1;
}
static int cs_ready(void *p) { return cs_try((u32)(uintptr_t)p); }
static void hle_EnterCriticalSection(XCtx *c) {
	if (!cs_try(A(0))) {
		uintptr_t key = A(0);
		XRC_WAIT_NOTE("EnterCriticalSection (owner thread in the handle)", M32(A(0) + 12));
		xrc_block_wait_keys(&key, 1, cs_ready, (void *)(uintptr_t)A(0), 0xffffffffu);
	}
	RET(0, 1);
}
static void hle_LeaveCriticalSection(XCtx *c) {
	u32 cs = A(0);
	if (M32(cs + 12) == xrc_thread_id() && M32(cs + 8) && --M32(cs + 8) == 0) {
		M32(cs + 12) = 0;
		xrc_wake(cs);
	}
	RET(0, 1);
}
static void hle_TryEnterCriticalSection(XCtx *c) { RET(cs_try(A(0)), 1); }
static void hle_DeleteCriticalSection(XCtx *c) { RET(0, 1); }
static void hle_InterlockedIncrement(XCtx *c) { RET(++M32(A(0)), 1); }
static void hle_InterlockedDecrement(XCtx *c) { RET(--M32(A(0)), 1); }
static void hle_InterlockedExchange(XCtx *c) { u32 o = M32(A(0)); M32(A(0)) = A(1); RET(o, 2); }
static void hle_InterlockedExchangeAdd(XCtx *c) { u32 o = M32(A(0)); M32(A(0)) = o + A(1); RET(o, 2); }
static void hle_InterlockedCompareExchange(XCtx *c) {
	u32 o = M32(A(0));
	if (o == A(2)) M32(A(0)) = A(1);
	RET(o, 3);
}

/* ============================================================================================ process / thread */
static void hle_GetCurrentProcessId(XCtx *c) { RET(0x1000, 0); }
static void hle_GetCurrentThreadId(XCtx *c) { RET(xrc_thread_id(), 0); }
static void hle_GetCurrentProcess(XCtx *c) { RET(0xffffffffu, 0); }
static void hle_GetCurrentThread(XCtx *c) { RET(0xfffffffeu, 0); }
static void hle_GetLastError(XCtx *c) { RET(M32(xrc_teb + 0x34), 0); }
static void hle_SetLastError(XCtx *c) { set_err(A(0)); RET(0, 1); }
static void hle_ExitProcess(XCtx *c) {
	fflush(stdout);
	fprintf(stderr, "xrc: ExitProcess(%d)\n", (int)A(0));
	xrc_print_stack();
	xrc_exit_now((int)A(0));
}
static void hle_TerminateProcess(XCtx *c) {
	fflush(stdout);
	fprintf(stderr, "xrc: TerminateProcess(%08x, %d)\n", A(0), (int)A(1));
	xrc_exit_now((int)A(1));
}
static void hle_IsDebuggerPresent(XCtx *c) { RET(0, 0); }
/* RaiseException(code, flags, nargs, args). 0x406D1388 is the MSVC "set thread name" convention (args: THREADNAME_INFO
 * {0x1000, name, thread id, flags}), caught by the raiser's own __except when no debugger takes it: returning has the
 * same effect. Real exception dispatch (C++ throw 0xE06D7363 through the guest's SEH chain) is not modelled yet. */
static void hle_RaiseException(XCtx *c) {
	u32 code = A(0), a = A(3);
	if (code == 0x406d1388u && A(2) >= 3 && a && M32(a) == 0x1000) {
		if (xrc_tool_env("XRC_TRACE_THREADS"))
			fprintf(stderr, "xrc: thread %x is named \"%s\"\n", M32(a + 8) == 0xffffffffu ? 0 : M32(a + 8), M32(a + 4) ? S(M32(a + 4)) : "");
		RET(0, 4);
	}
	if (code == 0xe06d7363u && A(2) >= 3)
		xrc_fatal(c, "C++ exception thrown (object %08x, throw info %08x): guest exception dispatch is not implemented yet", M32(a + 4), M32(a + 8));
	xrc_fatal(c, "RaiseException(%08x, flags %x, %u args): guest exception dispatch is not implemented yet", code, A(1), A(2));
}
/* RtlUnwind(target frame, target ip, exception record, return value): the CRT's __global_unwind2 and longjmp. Each SEH
 * registration of the thread's chain (fs:[0]) before the target frame (all of them for 0) has its handler called to
 * unwind -- EXCEPTION_UNWINDING (| EXCEPTION_EXIT_UNWIND without a target), so its __finally blocks run -- and is
 * unlinked. Then back to the caller, eax the return value: the CRT's target ip is the call's own return address. The
 * callee-saved registers are kept (the handlers run guest code). */
static void hle_RtlUnwind(XCtx *c) {
	u32 target = A(0), rec = A(2), rv = A(3), sp = c->esp, reg, er, ctx, disp, guard = 0;
	u32 sv[4] = {c->ebx, c->esi, c->edi, c->ebp};
	c->esp = (c->esp - 0x400u) & ~15u;
	er = c->esp; ctx = er + 0x60; disp = ctx + 0x2d0; /* EXCEPTION_RECORD (80 bytes), CONTEXT (0x2cc), dispatcher context */
	memset(xrc_mem + er, 0, 0x60 + 0x2d0 + 16);
	if (rec) memcpy(xrc_mem + er, xrc_mem + rec, 80);
	else M32(er) = 0xc0000027u; /* STATUS_UNWIND */
	M32(er + 4) |= target ? 2u : 6u;
	M32(ctx) = 0x10007u; /* CONTEXT_FULL (i386) */
	M32(ctx + 0xb0) = rv; M32(ctx + 0xc4) = sp; M32(ctx + 0xb4) = sv[3]; /* Eax Esp Ebp */
	for (reg = FS32(0); reg && reg != 0xffffffffu && reg != target && guard < 4096; reg = FS32(0), guard++) {
		u32 a[4] = {er, reg, ctx, disp};
		xrc_call_guest(c, M32(reg + 4), 4, a); /* (handler: ExceptionContinueSearch -- unwinding goes on either way) */
		FS32_SET(0, M32(reg));
	}
	c->esp = sp;
	c->ebx = sv[0]; c->esi = sv[1]; c->edi = sv[2]; c->ebp = sv[3];
	RET(rv, 4);
}
static u32 unhandled_filter;
static void hle_SetUnhandledExceptionFilter(XCtx *c) { u32 o = unhandled_filter; unhandled_filter = A(0); RET(o, 1); }
static void hle_UnhandledExceptionFilter(XCtx *c) { RET(0, 1); } /* EXCEPTION_CONTINUE_SEARCH */
static void hle_GetProcessAffinityMask(XCtx *c) {
	if (A(1)) M32(A(1)) = 1;
	if (A(2)) M32(A(2)) = 1;
	RET(1, 3);
}
static void hle_SetThreadPriority(XCtx *c) { RET(1, 2); }
static void hle_GetThreadPriority(XCtx *c) { RET(0, 1); }
static void hle_SetThreadIdealProcessor(XCtx *c) { RET(0, 2); }
static void hle_IsBadReadPtr(XCtx *c) { RET(A(0) == 0 && A(1) != 0, 2); }
static void hle_OutputDebugStringA(XCtx *c) { fprintf(stderr, "[debug] %s", S(A(0))); RET(0, 1); }
static void hle_Sleep(XCtx *c) { xrc_ev('Z', A(0)); xrc_sleep(A(0)); RET(0, 1); } /* (XRC_SYNC_TRACE: Z a sleep, its ms) */
static void hle_SleepEx(XCtx *c) { xrc_sleep(A(0)); RET(0, 2); }

/* GetStartupInfoA: an STARTUPINFOA of a console-less GUI start (no std handle inheritance) */
static void hle_GetStartupInfoA(XCtx *c) {
	u32 p = A(0);
	memset(xrc_mem + p, 0, 68);
	M32(p) = 68;
	RET(0, 1);
}

/* ============================================================================================ time */
static void hle_GetSystemTimeAsFileTime(XCtx *c) {
	unsigned long long t = now_100ns();
	M32(A(0)) = (u32)t; M32(A(0) + 4) = (u32)(t >> 32);
	RET(0, 1);
}
int xrc_bench_on(void);
unsigned long long xrc_qpc(void);
/* (XRC_BENCH: the stepped clock, in ms) */
/* (2026-12-24: the wall clock's milliseconds before -- they jumped with it: the clock set, or corrected by a time server,
 * an hour of the game's timers at once. Now that clock's reading at the first call, a different one each run, and real
 * time from there, never backwards) */
static void hle_GetTickCount(XCtx *c) {
	static unsigned long long base;
	struct timespec ts;
	unsigned long long ms;
	if (xrc_bench_on()) RET(xrc_qpc() / 10000ull, 0);
	clock_gettime(CLOCK_MONOTONIC, &ts);
	ms = (unsigned long long)ts.tv_sec * 1000ull + (unsigned long long)ts.tv_nsec / 1000000ull;
	if (!base) base = now_100ns() / 10000ull - ms; /* (under the GIL, as every import) */
	RET(base + ms, 0);
}
/* the performance counter: 100 ns ticks of a monotonic clock since "boot" (the runtime's start, minus a minute as
 * timeGetTime has it) -- code that has not seen the counter yet takes its first reading as the time since 0 */
static unsigned long long qpc_real(void) {
	static unsigned long long t0;
	struct timespec ts;
	unsigned long long t;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	t = (unsigned long long)ts.tv_sec * 10000000ull + (unsigned long long)ts.tv_nsec / 100ull;
	static double scale = -1;
	if (scale < 0) scale = xrc_tool_env("XRC_TIME_SCALE") ? atof(xrc_tool_env("XRC_TIME_SCALE")) : 1.0;
	if (!t0) t0 = t - 600000000ull;
	/* XRC_TIME_SCALE (benchmarks): the counter runs that many times faster, so the game's frame limiter waits less */
	{
		/* XRC_TIME_SCALE_AT=secs: real time until then, scaled after (menus and XRC_INPUT taps at real speed first) */
		static double at = -1;
		unsigned long long r = t - t0, from;
		if (at < 0) at = xrc_tool_env("XRC_TIME_SCALE_AT") ? atof(xrc_tool_env("XRC_TIME_SCALE_AT")) : 0.0;
		from = 600000000ull + (unsigned long long)(at * 1e7);
		if (scale != 1.0 && scale > 0 && r > from) r = from + (unsigned long long)((double)(r - from) * scale);
		return r;
	}
}
/* XRC_BENCH (xrc_bench.c): the game sees its fixed-step clock; the bench itself the real one */
unsigned long long xrc_bench_time(unsigned long long real);
unsigned long long xrc_qpc_real(void) { return qpc_real(); }
static unsigned long long qpc_now(void) { return xrc_bench_time(qpc_real()); }
unsigned long long xrc_qpc(void) { return qpc_now(); }
static void hle_QueryPerformanceCounter(XCtx *c) {
	unsigned long long t = qpc_now();
	M32(A(0)) = (u32)t; M32(A(0) + 4) = (u32)(t >> 32);
	RET(1, 1);
}
static void hle_QueryPerformanceFrequency(XCtx *c) { M32(A(0)) = 10000000u; M32(A(0) + 4) = 0; RET(1, 1); }
/* TIME_ZONE_INFORMATION: UTC, no daylight saving */
static void hle_GetTimeZoneInformation(XCtx *c) { memset(xrc_mem + A(0), 0, 172); RET(0, 1); } /* TIME_ZONE_ID_UNKNOWN */

/* ============================================================================================ command line / env */
/* the exe's Windows path as the retail install has it; GetModuleFileName and argv[0] */
static const char exe_path[] = "C:\\FINAL FANTASY XIII\\white_data\\prog\\win\\bin\\ffxiiiimg.exe";

static u32 guest_strdup(const char *s) {
	u32 n = (u32)strlen(s) + 1, p = xrc_heap_alloc(n, 0);
	memcpy(xrc_mem + p, s, n);
	return p;
}
static u32 cmdline_a, env_a, env_w;
static void build_cmdline(void) {
	char buf[4096];
	int k;
	size_t n;
	if (cmdline_a) return;
	n = (size_t)snprintf(buf, sizeof buf, "\"%s\"", exe_path);
	for (k = 0; k < xrc_argc && n < sizeof buf - 2; k++) n += (size_t)snprintf(buf + n, sizeof buf - n, " %s", xrc_argv[k]);
	/* XRC_GAME_ARGS (the launcher's .cfg: e.g. "-Shadow=1024 -MSAA=4", as the retail launcher passes them): more of them.
	 * XRC_RESOLUTION=WxH (the launcher writes it too; RecompLauncher's game page sets it alone -- 2026-12-06, as
	 * AlbaRecomp's): the resolution, in place of any -Width= / -Height= there */
	{
		const char *ga = xrc_getenv("XRC_GAME_ARGS"), *rs = xrc_getenv("XRC_RESOLUTION"), *vo = xrc_getenv("XRC_VOICE");
		unsigned w = 0, h = 0;
		/* XRC_VOICE=jp|en (RecompLauncher's game page, 2026-12-14: it cannot edit XRC_GAME_ARGS): the voices' language, in
		 * place of a -VoiceJPMode there; unset: XRC_GAME_ARGS's as it is */
		int voice = !vo ? -1 : !strcmp(vo, "jp") || !strcmp(vo, "japanese") ? 1 : !strcmp(vo, "en") || !strcmp(vo, "english") ? 0 : -1;
		if (!(rs && sscanf(rs, "%ux%u", &w, &h) == 2 && w >= 320 && h >= 200 && w <= 16384 && h <= 16384)) w = h = 0;
		{ /* XRC_INTERNAL_RES=<height> (the launcher's Internal Resolution, 2026-12-09): with DLSS or FSR, the game draws at
		   * that height -- the output's shape -- and the renderer has DLSS / FSR make the output size (XRC_RESOLUTION's, or
		   * -Width= / -Height='s) from it: XRC_UP_OUT=WxH, vk_d3d9.c up_on. Not below 200 lines, not at or above the output's */
			const char *ir = xrc_getenv("XRC_INTERNAL_RES"), *e;
			unsigned ow = w, oh = h, ih = ir ? (unsigned)atoi(ir) : 0;
			int up = 0;
#ifdef XRC_DLSS
			if ((e = xrc_getenv("XRC_DLSS")) && atoi(e) > 0) up = 1;
#endif
			if ((e = xrc_getenv("XRC_FSR")) && atoi(e) > 0) up = 1;
			if (!ow && ga) { /* (the output from the game's own arguments) */
				const char *pw = strstr(ga, "-Width="), *ph = strstr(ga, "-Height=");
				if (pw && ph) { ow = (unsigned)atoi(pw + 7); oh = (unsigned)atoi(ph + 8); }
			}
			if (ih && !up) xrc_log("xrc: internal resolution %u lines: neither DLSS nor FSR -- the output resolution\n", ih);
			else if (ih && (ow < 320 || oh < 200 || ow > 16384 || oh > 16384)) xrc_log("xrc: internal resolution %u lines: no output size known -- not used\n", ih);
			else if (ih && (ih < 200 || ih >= oh)) xrc_log("xrc: internal resolution %u lines: %s -- the output's, %ux%u\n", ih, ih >= oh ? "not below the output" : "too small", ow, oh);
			else if (ih) {
				char b[32];
				unsigned iw = (unsigned)(((unsigned long long)ow * ih + oh / 2) / oh) & ~1u; /* (the output's shape; even) */
				snprintf(b, sizeof b, "%ux%u", ow, oh);
				xrc_setenv("XRC_UP_OUT", b, 1);
				xrc_log("xrc: internal resolution %ux%u, output %ux%u (%.2fx): DLSS / FSR upscale\n", iw, ih, ow, oh, (double)oh / ih);
				w = iw; h = ih;
			}
		}
		if (ga) {
			const char *p = ga;
			while (*p && n < sizeof buf - 2) {
				const char *q;
				size_t len;
				while (*p == ' ' || *p == '\t') p++;
				for (q = p; *q && *q != ' ' && *q != '\t'; q++) {}
				len = (size_t)(q - p);
				if (len && !(w && (!strncmp(p, "-Width=", 7) || !strncmp(p, "-Height=", 8))) && !(voice >= 0 && len == 12 && !strncmp(p, "-VoiceJPMode", 12)))
					n += (size_t)snprintf(buf + n, sizeof buf - n, " %.*s", (int)len, p);
				p = q;
			}
		}
		if (w && n < sizeof buf - 2) n += (size_t)snprintf(buf + n, sizeof buf - n, " -Width=%u -Height=%u", w, h);
		if (voice == 1 && n < sizeof buf - 14) n += (size_t)snprintf(buf + n, sizeof buf - n, " -VoiceJPMode");
		if (n >= sizeof buf) n = sizeof buf - 1;
	}
	cmdline_a = guest_strdup(buf);
}
static void hle_GetCommandLineA(XCtx *c) { build_cmdline(); RET(cmdline_a, 0); }

/* the environment block: NAME=value\0 ... \0 (a small fixed one: the game has no use for the host's) */
static const char *const env_vars[] = {"SystemRoot=C:\\Windows", "windir=C:\\Windows", "TEMP=C:\\Temp", "TMP=C:\\Temp", 0};
static void build_env(void) {
	u32 n = 1, k, p, q;
	if (env_a) return;
	for (k = 0; env_vars[k]; k++) n += (u32)strlen(env_vars[k]) + 1;
	env_a = xrc_heap_alloc(n, 1);
	env_w = xrc_heap_alloc(2 * n, 1);
	for (k = 0, p = 0; env_vars[k]; k++) {
		for (q = 0; env_vars[k][q]; q++, p++) {
			M8(env_a + p) = (u8)env_vars[k][q];
			W16(env_w)[p] = (u8)env_vars[k][q];
		}
		p++; /* the NULs are already there */
	}
}
static void hle_GetEnvironmentStrings(XCtx *c) { build_env(); RET(env_a, 0); }
static void hle_GetEnvironmentStringsW(XCtx *c) { build_env(); RET(env_w, 0); }
static void hle_FreeEnvironmentStringsA(XCtx *c) { RET(1, 1); }
static void hle_FreeEnvironmentStringsW(XCtx *c) { RET(1, 1); }
static void hle_SetEnvironmentVariableA(XCtx *c) { RET(1, 2); }

/* ============================================================================================ modules */
/* module handles: the exe's is its base; a known system DLL gets a fake handle (only GetProcAddress uses it) */
static const char *const known_dlls[] = {"kernel32.dll", "user32.dll", "gdi32.dll", "advapi32.dll", "ole32.dll",
                                         "oleaut32.dll", "shell32.dll", "winmm.dll", "ws2_32.dll", "version.dll",
                                         "imm32.dll", "d3d9.dll", "d3dx9_43.dll", "dinput8.dll", "bink2w32.dll",
                                         "ntdll.dll", "mscoree.dll",
                                         "sgw.dll", /* the Steam wrapper the game insists on (hle_system.c) */
                                         0};
#define DLL_HANDLE(i) (0x70000000u + 0x00100000u * (u32)(i))

static int dll_index(const char *name) {
	char b[64];
	size_t n;
	int k;
	const char *s = strrchr(name, '\\');
	s = s ? s + 1 : name;
	snprintf(b, sizeof b, "%s", s);
	n = strlen(b);
	if (n < 4 || !xrc_ieq(b + n - 4, ".dll")) snprintf(b + n, sizeof b - n, ".dll");
	for (k = 0; known_dlls[k]; k++)
		if (xrc_ieq(b, known_dlls[k])) return k;
	return -1;
}
static void wide_to_ascii(u32 w, char *b, size_t cap) {
	size_t k;
	for (k = 0; k + 1 < cap && W16(w)[k]; k++) b[k] = W16(w)[k] < 0x80 ? (char)W16(w)[k] : '?';
	b[k] = 0;
}
/* bink2w32.dll by name (a path or not), when the translated one is loaded (xrc_bink_dll.c): its own image base */
static int is_bink(const char *s) {
	const char *b = s, *p;
	for (p = s; *p; p++) if (*p == '\\' || *p == '/') b = p + 1;
	return xrc_ieq(b, "bink2w32.dll") || xrc_ieq(b, "bink2w32");
}
static void hle_GetModuleHandleA(XCtx *c) {
	int k;
	if (!A(0)) RET(XRC_IMAGE_BASE, 1);
	if (xrc_bink_base && is_bink(S(A(0)))) RET(xrc_bink_base, 1);
	k = dll_index(S(A(0)));
	if (k < 0) { set_err(ERROR_MOD_NOT_FOUND); RET(0, 1); }
	RET(DLL_HANDLE(k), 1);
}
static void hle_GetModuleHandleW(XCtx *c) {
	char b[260];
	int k;
	if (!A(0)) RET(XRC_IMAGE_BASE, 1);
	wide_to_ascii(A(0), b, sizeof b);
	k = dll_index(b);
	if (k < 0) { set_err(ERROR_MOD_NOT_FOUND); RET(0, 1); }
	RET(DLL_HANDLE(k), 1);
}
static void hle_LoadLibraryA(XCtx *c) {
	int k;
	if (xrc_bink_base && is_bink(S(A(0)))) RET(xrc_bink_base, 1);
	k = dll_index(S(A(0)));
	if (k < 0) { fprintf(stderr, "xrc: LoadLibraryA(\"%s\") -> not found\n", S(A(0))); set_err(ERROR_MOD_NOT_FOUND); RET(0, 1); }
	RET(DLL_HANDLE(k), 1);
}
static void hle_LoadLibraryW(XCtx *c) {
	char b[260];
	int k;
	wide_to_ascii(A(0), b, sizeof b);
	k = dll_index(b);
	if (k < 0) { fprintf(stderr, "xrc: LoadLibraryW(\"%s\") -> not found\n", b); set_err(ERROR_MOD_NOT_FOUND); RET(0, 1); }
	RET(DLL_HANDLE(k), 1);
}
static void hle_FreeLibrary(XCtx *c) { RET(1, 1); }
static void hle_GetProcAddress(XCtx *c) {
	u32 h = A(0), n = A(1), a;
	const char *dll = 0;
	if (n < 0x10000u) { set_err(ERROR_PROC_NOT_FOUND); RET(0, 2); } /* by ordinal: none implemented */
	if (xrc_bink_base && h == xrc_bink_base) { a = xrc_bink_export(S(n)); if (!a) set_err(ERROR_PROC_NOT_FOUND); RET(a, 2); }
	if (h >= DLL_HANDLE(0) && (h - DLL_HANDLE(0)) % 0x00100000u == 0 && (h - DLL_HANDLE(0)) / 0x00100000u < sizeof known_dlls / sizeof *known_dlls) dll = known_dlls[(h - DLL_HANDLE(0)) / 0x00100000u];
	a = xrc_import_addr(dll, S(n));
	if (xrc_tool_env("XRC_TRACE_IMPORTS")) fprintf(stderr, "xrc: GetProcAddress(%s, %s) -> %08x\n", dll ? dll : "?", S(n), a);
	if (!a) set_err(ERROR_PROC_NOT_FOUND);
	RET(a, 2);
}
/* the path of a module: the exe's, a DLL that ships with the game next to it (its file is read as data -- the
 * Steam wrapper check hashes sgw.dll), or a system DLL in system32 */
static int module_path(u32 h, char *out, size_t n) {
	const char *dll;
	if (!h || h == XRC_IMAGE_BASE) { snprintf(out, n, "%s", exe_path); return 1; }
	if (xrc_bink_base && h == xrc_bink_base) { snprintf(out, n, "C:\\FINAL FANTASY XIII\\white_data\\prog\\win\\bin\\bink2w32.dll"); return 1; }
	if (h < DLL_HANDLE(0) || (h - DLL_HANDLE(0)) % 0x00100000u != 0 || (h - DLL_HANDLE(0)) / 0x00100000u >= sizeof known_dlls / sizeof *known_dlls) return 0;
	dll = known_dlls[(h - DLL_HANDLE(0)) / 0x00100000u];
	if (xrc_ieq(dll, "sgw.dll") || xrc_ieq(dll, "bink2w32.dll"))
		snprintf(out, n, "C:\\FINAL FANTASY XIII\\white_data\\prog\\win\\bin\\%s", dll);
	else
		snprintf(out, n, "C:\\WINDOWS\\system32\\%s", dll);
	return 1;
}
static void hle_GetModuleFileNameA(XCtx *c) {
	char p[300];
	u32 buf = A(1), cap = A(2), n;
	if (!module_path(A(0), p, sizeof p)) { set_err(ERROR_MOD_NOT_FOUND); RET(0, 3); }
	n = (u32)strlen(p);
	if (!cap) RET(0, 3);
	if (n >= cap) { memcpy(S(buf), p, cap - 1); M8(buf + cap - 1) = 0; set_err(ERROR_INSUFFICIENT_BUFFER); RET(cap, 3); }
	memcpy(S(buf), p, n + 1);
	RET(n, 3);
}
static void hle_GetModuleFileNameW(XCtx *c) {
	u32 buf = A(1), cap = A(2), n = (u32)strlen(exe_path), k;
	if (A(0) && A(0) != XRC_IMAGE_BASE) RET(0, 3);
	if (!cap) RET(0, 3);
	for (k = 0; k < n && k + 1 < cap; k++) W16(buf)[k] = (u8)exe_path[k];
	W16(buf)[k] = 0;
	if (n >= cap) { set_err(ERROR_INSUFFICIENT_BUFFER); RET(cap, 3); }
	RET(n, 3);
}

/* ============================================================================================ std handles */
#define H_STDIN 0x10u
#define H_STDOUT 0x14u
#define H_STDERR 0x18u
static void hle_GetStdHandle(XCtx *c) {
	switch (A(0)) {
	case 0xfffffff6u: RET(H_STDIN, 1);
	case 0xfffffff5u: RET(H_STDOUT, 1);
	case 0xfffffff4u: RET(H_STDERR, 1);
	}
	set_err(ERROR_INVALID_HANDLE);
	RET(0xffffffffu, 1);
}
static void hle_SetStdHandle(XCtx *c) { RET(1, 2); }
static void hle_SetHandleCount(XCtx *c) { RET(A(0), 1); }
static void hle_GetConsoleMode(XCtx *c) { RET(0, 2); } /* no console */
static void hle_GetConsoleCP(XCtx *c) { RET(437, 0); }
static void hle_GetConsoleOutputCP(XCtx *c) { RET(437, 0); }
static FILE *std_file(u32 h) { return h == H_STDOUT ? stdout : h == H_STDERR ? stderr : 0; }
static void hle_WriteConsoleA(XCtx *c) {
	FILE *f = std_file(A(0));
	if (f) fwrite(xrc_mem + A(1), 1, (unsigned long long)A(1) + A(2) > XRC_GUEST_SIZE ? (size_t)(XRC_GUEST_SIZE - A(1)) : A(2), f);
	if (A(3)) M32(A(3)) = A(2);
	RET(f != 0, 5);
}
static void hle_WriteConsoleW(XCtx *c) {
	FILE *f = std_file(A(0));
	u32 k;
	if (f) for (k = 0; k < A(2); k++) fputc(W16(A(1))[k] < 0x80 ? W16(A(1))[k] : '?', f);
	if (A(3)) M32(A(3)) = A(2);
	RET(f != 0, 5);
}

/* ============================================================================================ code pages / strings
 * Code page 1252 (the game's ACP) is treated as Latin-1 and 65001 as UTF-8; the CRT only converts its own
 * environment, command line and locale names at startup. */
#define CP_ACP 0
#define CP_OEMCP 1
#define CP_UTF8 65001
static u32 real_cp(u32 cp) { return cp == CP_ACP ? 1252 : cp == CP_OEMCP ? 437 : cp; }
static void hle_GetACP(XCtx *c) { RET(1252, 0); }
static void hle_GetOEMCP(XCtx *c) { RET(437, 0); }
static void hle_IsValidCodePage(XCtx *c) { u32 cp = A(0); RET(cp == 1252 || cp == 437 || cp == 65001 || cp == 20127, 1); }
static void hle_GetCPInfo(XCtx *c) {
	u32 cp = real_cp(A(0)), p = A(1);
	memset(xrc_mem + p, 0, 20);
	M32(p) = cp == CP_UTF8 ? 4 : 1; /* MaxCharSize */
	M8(p + 4) = '?';                /* DefaultChar; LeadByte[] all zero: no DBCS */
	RET(1, 2);
}

/* one code point from a multibyte string; returns the bytes used */
static u32 mb_decode(u32 cp, const u8 *s, u32 n, u32 *out) {
	if (cp != CP_UTF8 || s[0] < 0x80) { *out = s[0]; return 1; }
	if ((s[0] & 0xe0) == 0xc0 && n >= 2) { *out = (u32)(s[0] & 0x1f) << 6 | (s[1] & 0x3f); return 2; }
	if ((s[0] & 0xf0) == 0xe0 && n >= 3) { *out = (u32)(s[0] & 0x0f) << 12 | (u32)(s[1] & 0x3f) << 6 | (s[2] & 0x3f); return 3; }
	if ((s[0] & 0xf8) == 0xf0 && n >= 4) {
		*out = (u32)(s[0] & 0x07) << 18 | (u32)(s[1] & 0x3f) << 12 | (u32)(s[2] & 0x3f) << 6 | (s[3] & 0x3f);
		return 4;
	}
	*out = 0xfffd;
	return 1;
}
/* MultiByteToWideChar(CodePage, dwFlags, lpMultiByteStr, cbMultiByte, lpWideCharStr, cchWideChar) */
static void hle_MultiByteToWideChar(XCtx *c) {
	u32 cp = real_cp(A(0)), src = A(2), n = A(3), dst = A(4), cap = A(5), i = 0, o = 0;
	if (n == 0xffffffffu) n = (u32)strlen(S(src)) + 1;
	while (i < n) {
		u32 ch, k = mb_decode(cp, xrc_mem + src + i, n - i, &ch);
		i += k;
		if (ch >= 0x10000) { /* surrogate pair */
			if (cap) {
				if (o + 2 > cap) { set_err(ERROR_INSUFFICIENT_BUFFER); RET(0, 6); }
				W16(dst)[o] = (u16)(0xd800 + ((ch - 0x10000) >> 10));
				W16(dst)[o + 1] = (u16)(0xdc00 + ((ch - 0x10000) & 0x3ff));
			}
			o += 2;
		} else {
			if (cap) {
				if (o + 1 > cap) { set_err(ERROR_INSUFFICIENT_BUFFER); RET(0, 6); }
				W16(dst)[o] = (u16)ch;
			}
			o++;
		}
	}
	RET(o, 6);
}
/* WideCharToMultiByte(CodePage, dwFlags, lpWideCharStr, cchWideChar, lpMultiByteStr, cbMultiByte, lpDefaultChar,
 *                     lpUsedDefaultChar) */
static void hle_WideCharToMultiByte(XCtx *c) {
	u32 cp = real_cp(A(0)), src = A(2), n = A(3), dst = A(4), cap = A(5), i, o = 0, used = 0;
	u8 def = A(6) ? M8(A(6)) : '?';
	if (n == 0xffffffffu) { for (n = 0; W16(src)[n]; n++) {} n++; }
	for (i = 0; i < n; i++) {
		u32 ch = W16(src)[i];
		u8 b[4];
		u32 k = 0, j;
		if (ch >= 0xd800 && ch < 0xdc00 && i + 1 < n && W16(src)[i + 1] >= 0xdc00 && W16(src)[i + 1] < 0xe000) { ch = 0x10000 + ((ch - 0xd800) << 10) + (W16(src)[i + 1] - 0xdc00); i++; }
		if (cp == CP_UTF8) {
			if (ch < 0x80) b[k++] = (u8)ch;
			else if (ch < 0x800) { b[k++] = (u8)(0xc0 | ch >> 6); b[k++] = (u8)(0x80 | (ch & 0x3f)); }
			else if (ch < 0x10000) { b[k++] = (u8)(0xe0 | ch >> 12); b[k++] = (u8)(0x80 | (ch >> 6 & 0x3f)); b[k++] = (u8)(0x80 | (ch & 0x3f)); }
			else { b[k++] = (u8)(0xf0 | ch >> 18); b[k++] = (u8)(0x80 | (ch >> 12 & 0x3f)); b[k++] = (u8)(0x80 | (ch >> 6 & 0x3f)); b[k++] = (u8)(0x80 | (ch & 0x3f)); }
		} else {
			b[k++] = ch < 0x100 ? (u8)ch : (used = 1, def);
		}
		if (cap) {
			if (o + k > cap) { set_err(ERROR_INSUFFICIENT_BUFFER); RET(0, 8); }
			for (j = 0; j < k; j++) M8(dst + o + j) = b[j];
		}
		o += k;
	}
	if (A(7)) M32(A(7)) = used;
	RET(o, 8);
}

/* C1 character type flags (CT_CTYPE1) of a code unit, ASCII / Latin-1 */
static u16 ctype1(u32 ch) {
	u16 f = 0;
	if (ch >= 'A' && ch <= 'Z') f |= 0x001 | 0x100;
	if (ch >= 'a' && ch <= 'z') f |= 0x002 | 0x100;
	if (ch >= 0xc0 && ch <= 0xde && ch != 0xd7) f |= 0x001 | 0x100;
	if (ch >= 0xdf && ch <= 0xff && ch != 0xf7) f |= 0x002 | 0x100;
	if (ch >= '0' && ch <= '9') f |= 0x004 | 0x080;
	if ((ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F')) f |= 0x080;
	if (ch == ' ' || (ch >= 9 && ch <= 13)) f |= 0x008;
	if (ch == ' ' || ch == 9) f |= 0x040;
	if (ch < 0x20 || ch == 0x7f) f |= 0x020;
	if ((ch >= 0x21 && ch <= 0x2f) || (ch >= 0x3a && ch <= 0x40) || (ch >= 0x5b && ch <= 0x60) || (ch >= 0x7b && ch <= 0x7e) ||
	    (ch >= 0xa1 && ch <= 0xbf) || ch == 0xd7 || ch == 0xf7)
		f |= 0x010;
	if (ch == 0xa0) f |= 0x008 | 0x040;
	return f;
}
/* GetStringTypeW(dwInfoType, lpSrcStr, cchSrc, lpCharType) */
static void hle_GetStringTypeW(XCtx *c) {
	u32 src = A(1), n = A(2), out = A(3), k;
	if (n == 0xffffffffu) { for (n = 0; W16(src)[n]; n++) {} n++; }
	for (k = 0; k < n; k++) W16(out)[k] = A(0) == 1 ? ctype1(W16(src)[k]) : 0;
	RET(1, 4);
}
/* GetStringTypeA(Locale, dwInfoType, lpSrcStr, cchSrc, lpCharType) */
static void hle_GetStringTypeA(XCtx *c) {
	u32 src = A(2), n = A(3), out = A(4), k;
	if (n == 0xffffffffu) n = (u32)strlen(S(src)) + 1;
	for (k = 0; k < n; k++) W16(out)[k] = A(1) == 1 ? ctype1(M8(src + k)) : 0;
	RET(1, 5);
}
static u32 map_case(u32 ch, u32 flags) {
	if (flags & 0x100) { if ((ch >= 'A' && ch <= 'Z') || (ch >= 0xc0 && ch <= 0xde && ch != 0xd7)) ch += 32; } /* LCMAP_LOWERCASE */
	if (flags & 0x200) { if ((ch >= 'a' && ch <= 'z') || (ch >= 0xe0 && ch <= 0xfe && ch != 0xf7)) ch -= 32; } /* LCMAP_UPPERCASE */
	return ch;
}
/* LCMapStringW(Locale, dwMapFlags, lpSrcStr, cchSrc, lpDestStr, cchDest): case mapping (sort keys unsupported) */
static void hle_LCMapStringW(XCtx *c) {
	u32 fl = A(1), src = A(2), n = A(3), dst = A(4), cap = A(5), k;
	if (fl & 0x400) xrc_fatal(c, "LCMapStringW: LCMAP_SORTKEY is not implemented");
	if (n == 0xffffffffu) { for (n = 0; W16(src)[n]; n++) {} n++; }
	if (!cap) RET(n, 6);
	if (n > cap) { set_err(ERROR_INSUFFICIENT_BUFFER); RET(0, 6); }
	for (k = 0; k < n; k++) W16(dst)[k] = (u16)map_case(W16(src)[k], fl);
	RET(n, 6);
}
static void hle_LCMapStringA(XCtx *c) {
	u32 fl = A(1), src = A(2), n = A(3), dst = A(4), cap = A(5), k;
	if (fl & 0x400) xrc_fatal(c, "LCMapStringA: LCMAP_SORTKEY is not implemented");
	if (n == 0xffffffffu) n = (u32)strlen(S(src)) + 1;
	if (!cap) RET(n, 6);
	if (n > cap) { set_err(ERROR_INSUFFICIENT_BUFFER); RET(0, 6); }
	for (k = 0; k < n; k++) M8(dst + k) = (u8)map_case(M8(src + k), fl);
	RET(n, 6);
}
/* CompareString(Locale, dwCmpFlags, s1, n1, s2, n2): code-unit order, NORM_IGNORECASE honoured */
static int cmp_units(u32 (*get)(u32, u32), u32 a, u32 na, u32 b, u32 nb, u32 fl) {
	u32 k;
	for (k = 0; k < na && k < nb; k++) {
		u32 x = get(a, k), y = get(b, k);
		if (fl & 1) { x = map_case(x, 0x100); y = map_case(y, 0x100); }
		if (x != y) return x < y ? 1 : 3;
	}
	return na < nb ? 1 : na > nb ? 3 : 2;
}
static u32 get_w(u32 s, u32 k) { return W16(s)[k]; }
static u32 get_a(u32 s, u32 k) { return M8(s + k); }
static void hle_CompareStringW(XCtx *c) {
	u32 n1 = A(3), n2 = A(5);
	if (n1 == 0xffffffffu) for (n1 = 0; W16(A(2))[n1]; n1++) {}
	if (n2 == 0xffffffffu) for (n2 = 0; W16(A(4))[n2]; n2++) {}
	RET(cmp_units(get_w, A(2), n1, A(4), n2, A(1)), 6);
}
static void hle_CompareStringA(XCtx *c) {
	u32 n1 = A(3), n2 = A(5);
	if (n1 == 0xffffffffu) n1 = (u32)strlen(S(A(2)));
	if (n2 == 0xffffffffu) n2 = (u32)strlen(S(A(4)));
	RET(cmp_units(get_a, A(2), n1, A(4), n2, A(1)), 6);
}
static void hle_lstrcpyA(XCtx *c) { strcpy(S(A(0)), S(A(1))); RET(A(0), 2); }
static void hle_lstrcatA(XCtx *c) { strcat(S(A(0)), S(A(1))); RET(A(0), 2); }

/* ============================================================================================ locale (en-US) */
static const char *locale_info(u32 type) {
	switch (type & 0xffff) { /* (LOCALE_NOUSEROVERRIDE etc. in the high bits) */
	case 0x0001: return "0409";          /* LOCALE_ILANGUAGE */
	case 0x0002: return "English (United States)";
	case 0x0003: return "ENU";           /* LOCALE_SABBREVLANGNAME */
	case 0x0007: return "USA";           /* LOCALE_SABBREVCTRYNAME */
	case 0x0005: return "1";             /* LOCALE_ICOUNTRY */
	case 0x0006: return "United States";
	case 0x000b: return "437";           /* LOCALE_IDEFAULTCODEPAGE */
	case 0x000c: return ",";             /* LOCALE_SLIST */
	case 0x000e: return ".";             /* LOCALE_SDECIMAL */
	case 0x000f: return ",";             /* LOCALE_STHOUSAND */
	case 0x0010: return "3;0";           /* LOCALE_SGROUPING */
	case 0x0014: return "$";             /* LOCALE_SCURRENCY */
	case 0x0016: return ".";             /* LOCALE_SMONDECIMALSEP */
	case 0x0017: return ",";             /* LOCALE_SMONTHOUSANDSEP */
	case 0x0018: return "3;0";           /* LOCALE_SMONGROUPING */
	case 0x0019: return "2";             /* LOCALE_ICURRDIGITS */
	case 0x001b: return "0";             /* LOCALE_ICURRENCY */
	case 0x001c: return "0";             /* LOCALE_INEGCURR */
	case 0x001d: return "/";             /* LOCALE_SDATE */
	case 0x001e: return ":";             /* LOCALE_STIME */
	case 0x001f: return "M/d/yyyy";      /* LOCALE_SSHORTDATE */
	case 0x0020: return "dddd, MMMM d, yyyy";
	case 0x1003: return "h:mm:ss tt";    /* LOCALE_STIMEFORMAT */
	case 0x0028: return "AM";
	case 0x0029: return "PM";
	case 0x0050: return "";              /* LOCALE_SPOSITIVESIGN */
	case 0x0051: return "-";             /* LOCALE_SNEGATIVESIGN */
	case 0x0059: return "en";            /* LOCALE_SISO639LANGNAME */
	case 0x005a: return "US";            /* LOCALE_SISO3166CTRYNAME */
	case 0x1001: return "English";       /* LOCALE_SENGLANGUAGE */
	case 0x1002: return "United States"; /* LOCALE_SENGCOUNTRY */
	case 0x1004: return "1252";          /* LOCALE_IDEFAULTANSICODEPAGE */
	}
	return 0;
}
static void put_locale(XCtx *c, int wide) {
	u32 type = A(1), buf = A(2), cap = A(3), n, k;
	const char *v = locale_info(type);
	if (!v) {
		if (xrc_tool_env("XRC_TRACE_IMPORTS")) fprintf(stderr, "xrc: GetLocaleInfo type %08x not known\n", type);
		set_err(ERROR_INVALID_PARAMETER);
		RET(0, 4);
	}
	if (type & 0x20000000u) { /* LOCALE_RETURN_NUMBER: a DWORD */
		if (cap < (wide ? 2u : 4u)) { set_err(ERROR_INSUFFICIENT_BUFFER); RET(0, 4); }
		M32(buf) = (u32)strtoul(v, 0, 10);
		RET(wide ? 2 : 4, 4);
	}
	n = (u32)strlen(v) + 1;
	if (!cap) RET(n, 4);
	if (n > cap) { set_err(ERROR_INSUFFICIENT_BUFFER); RET(0, 4); }
	for (k = 0; k < n; k++) {
		if (wide) W16(buf)[k] = (u8)v[k]; else M8(buf + k) = (u8)v[k];
	}
	RET(n, 4);
}
static void hle_GetLocaleInfoA(XCtx *c) { put_locale(c, 0); }
static void hle_GetLocaleInfoW(XCtx *c) { put_locale(c, 1); }
static void hle_GetUserDefaultLCID(XCtx *c) { RET(0x0409, 0); }
static void hle_IsValidLocale(XCtx *c) { RET(A(0) == 0x0409 || A(0) == 0x0400 || A(0) == 0x0800, 2); }
/* EnumSystemLocalesA(lpLocaleEnumProc, dwFlags): would call back into guest code with "00000409"; report one
 * locale by calling the callback through the dispatcher */
static void hle_EnumSystemLocalesA(XCtx *c) {
	u32 cb = A(0), s = guest_strdup("00000409"), ret_esp;
	ret_esp = c->esp;
	c->esp -= 4; M32(c->esp) = s;            /* the callback's one argument (it is CALLBACK = stdcall) */
	c->esp -= 4; M32(c->esp) = XRC_RET_MAGIC;
	xrc_dispatch(c, cb);
	c->esp = ret_esp;
	xrc_heap_free(s);
	RET(1, 2);
}

/* ============================================================================================ the table */
/* ---- for bink2w32.dll (the translated one: XRC_MOVIES=bink) */
/* DisableThreadLibraryCalls(h): no DLL gets thread notifications here anyway */
static void hle_DisableThreadLibraryCalls(XCtx *c) { RET(1, 1); }
/* GetSystemInfo(SYSTEM_INFO *): an x86 with 4 KB pages, 64 KB allocation granularity, the user range of a 32-bit
 * process, and 2 processors (guest threads take turns on the GIL: more would not decode faster) */
static void hle_GetSystemInfo(XCtx *c) {
	u32 p = A(0);
	memset(S(p), 0, 36);
	M16(p + 0) = 0;               /* PROCESSOR_ARCHITECTURE_INTEL */
	M32(p + 4) = 0x1000u;         /* dwPageSize */
	M32(p + 8) = 0x00010000u;     /* lpMinimumApplicationAddress */
	M32(p + 12) = 0x7ffeffffu;    /* lpMaximumApplicationAddress */
	M32(p + 16) = 3u;             /* dwActiveProcessorMask */
	M32(p + 20) = 2u;             /* dwNumberOfProcessors */
	M32(p + 24) = 586u;           /* dwProcessorType: PROCESSOR_INTEL_PENTIUM */
	M32(p + 28) = 0x00010000u;    /* dwAllocationGranularity */
	M16(p + 32) = 6;              /* wProcessorLevel */
	M16(p + 34) = 0x0f0b;         /* wProcessorRevision (as cpuid's model 15 stepping 11) */
	xrc_stdcall_ret(c, 1);
}
/* GetEnvironmentVariableA(name, buf, size): the guest has no environment variables */
static void hle_GetEnvironmentVariableA(XCtx *c) { set_err(203 /* ERROR_ENVVAR_NOT_FOUND */); RET(0, 3); }
/* GetWindowsDirectoryA(buf, size) */
static void hle_GetWindowsDirectoryA(XCtx *c) {
	static const char w[] = "C:\\WINDOWS";
	if (A(1) < sizeof w) RET(sizeof w, 2);
	memcpy(S(A(0)), w, sizeof w);
	RET(sizeof w - 1, 2);
}
/* SetErrorMode(mode): the previous mode */
static void hle_SetErrorMode(XCtx *c) { RET(0, 1); }

#define E(n) {"KERNEL32.dll", #n, hle_##n}
const XrcImport xrc_hle_kernel32[] = {
	E(GetProcessHeap), E(HeapCreate), E(HeapAlloc), E(HeapFree), E(HeapReAlloc), E(HeapSize), E(LocalAlloc),
	E(LocalFree), E(GlobalLock), E(GlobalUnlock), E(VirtualAlloc), E(VirtualFree), E(GlobalMemoryStatus),
	E(GlobalMemoryStatusEx),
	E(TlsAlloc), E(TlsFree), E(TlsGetValue), E(TlsSetValue),
	E(InitializeCriticalSection), E(InitializeCriticalSectionAndSpinCount), E(EnterCriticalSection),
	E(LeaveCriticalSection), E(TryEnterCriticalSection), E(DeleteCriticalSection), E(InterlockedIncrement),
	E(InterlockedDecrement), E(InterlockedExchange), E(InterlockedExchangeAdd), E(InterlockedCompareExchange),
	E(GetCurrentProcessId), E(GetCurrentThreadId), E(GetCurrentProcess), E(GetCurrentThread), E(GetLastError),
	E(SetLastError), E(ExitProcess), E(TerminateProcess), E(IsDebuggerPresent), E(RaiseException), E(RtlUnwind), E(SetUnhandledExceptionFilter),
	E(UnhandledExceptionFilter), E(GetProcessAffinityMask), E(SetThreadPriority), E(GetThreadPriority),
	E(SetThreadIdealProcessor), E(IsBadReadPtr), E(OutputDebugStringA), E(Sleep), E(SleepEx), E(GetStartupInfoA),
	E(GetSystemTimeAsFileTime), E(GetTickCount), E(QueryPerformanceCounter), E(QueryPerformanceFrequency),
	E(GetTimeZoneInformation),
	E(GetCommandLineA), E(GetEnvironmentStrings), E(GetEnvironmentStringsW), E(FreeEnvironmentStringsA),
	E(FreeEnvironmentStringsW), E(SetEnvironmentVariableA),
	E(GetModuleHandleA), E(GetModuleHandleW), E(LoadLibraryA), E(LoadLibraryW), E(FreeLibrary), E(GetProcAddress),
	E(GetModuleFileNameA), E(GetModuleFileNameW),
	E(DisableThreadLibraryCalls), E(GetSystemInfo), E(GetEnvironmentVariableA), E(GetWindowsDirectoryA), E(SetErrorMode),
	E(GetStdHandle), E(SetStdHandle), E(SetHandleCount), E(GetConsoleMode), E(GetConsoleCP),
	E(GetConsoleOutputCP), E(WriteConsoleA), E(WriteConsoleW),
	E(GetACP), E(GetOEMCP), E(IsValidCodePage), E(GetCPInfo), E(MultiByteToWideChar), E(WideCharToMultiByte),
	E(GetStringTypeW), E(GetStringTypeA), E(LCMapStringW), E(LCMapStringA), E(CompareStringW), E(CompareStringA),
	E(lstrcpyA), E(lstrcatA),
	E(GetLocaleInfoA), E(GetLocaleInfoW), E(GetUserDefaultLCID), E(IsValidLocale), E(EnumSystemLocalesA),
};
const unsigned xrc_hle_kernel32_n = sizeof xrc_hle_kernel32 / sizeof xrc_hle_kernel32[0];
