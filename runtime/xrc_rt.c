#define _GNU_SOURCE
/* xrc_rt.c - portable runtime of the ff xrc translations: guest memory, exe image, TEB/PEB/TLS, guest stack, dispatch,
 * import (HLE) registry, entry. See xrc_rt.h. Plain C99 plus one OS call to reserve the guest address space. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#include <stdint.h>
#include <unistd.h>
#include "xrc_rt.h"
#include "xrc_apkfs.h" /* (XRC_APKFS test builds) */
#include "xrc_android.h"
#include "host_movie_convert.h"
#include "host_audio.h"

#ifdef _WIN32
#include <windows.h>
#include <mmsystem.h>
#else
#include <sys/mman.h>
#endif
#ifdef _WIN32
/* (the sampler's view of a stopped thread: x64 or Windows on ARM; CALL_BEFORE: the bytes before a return address are a
 * call -- x64 call rel32 / call [rip+] / call reg / call [reg+d8]; ARM64 BL / BLR) */
#if defined(__aarch64__)
#define CTX_PC(c) ((c).Pc)
#define CTX_SP(c) ((c).Sp)
#define CALL_BEFORE(r) (((const u32 *)(r))[-1] >> 26 == 0x25u || (((const u32 *)(r))[-1] & 0xfffffc1fu) == 0xd63f0000u)
#else
#define CTX_PC(c) ((c).Rip)
#define CTX_SP(c) ((c).Rsp)
#define CALL_BEFORE(r) ((r)[-5] == 0xe8 || ((r)[-6] == 0xff && (r)[-5] == 0x15) || ((r)[-2] == 0xff && ((r)[-1] & 0xf8) == 0xd0) || ((r)[-3] == 0xff && (((r)[-2] >> 3) & 7) == 2 && ((r)[-2] >> 6) == 1))
#endif
#endif
#ifdef __APPLE__
#include <mach-o/dyld.h> /* (_NSGetExecutablePath) */
#endif
#ifdef XRC_PS4
#include <orbis/libkernel.h> /* (the guest's direct memory: reserve_guest) */
#endif

u8 *xrc_mem;
int xrc_argc;
char **xrc_argv;
#ifdef _WIN32
unsigned xrc_tls_slot;
/* the slot, before main (TlsSlots[] in the TEB holds the first 64) */
__attribute__((constructor)) static void tls_init(void) {
	DWORD k = TlsAlloc();
	if (k == TLS_OUT_OF_INDEXES || k >= 64) { fprintf(stderr, "xrc: TlsAlloc gave %lu (need < 64)\n", (unsigned long)k); exit(2); }
	xrc_tls_slot = (unsigned)k;
}
XrcTls *xrc_tls_new(void) {
	XrcTls *p = (XrcTls *)TlsGetValue(xrc_tls_slot);
	if (p) return p;
	p = (XrcTls *)calloc(1, sizeof *p); /* (16-byte aligned) */
	if (!p) { fprintf(stderr, "xrc: no memory for a thread block\n"); exit(2); }
	p->teb = XRC_TEB;
	TlsSetValue(xrc_tls_slot, p);
	return p;
}
#else
XRC_THREAD XrcTls xrc_tls_v = {.teb = XRC_TEB};
#endif

/* ------------------------------------------------------------------------------------------------ guest memory */
int xrc_write_watch; /* Windows: guest memory tracks written pages (GetWriteWatch: the reference d3d9's uploads) */
#ifndef _WIN32
static int xrc_guest_hugetlb; /* Linux: guest memory on explicit huge pages (reserve_guest) */
#endif
u32 xrc_stack_lo = 0x30000000u, xrc_heap_lo = 0x40000000u, xrc_heap_hi = 0x7f000000u, xrc_va_lo = 0x80000000u, xrc_va_hi = 0xffe00000u;
int xrc_guest_2gb, xrc_va_down;
/* UW_MM (0x02871f14, ultrawide.s): the minimap camera's aspect factor -- its aspect's (xrc_uw_mm_base: 1.0 at 16:9 and
 * 16:10, 4/3 wider -- hle_d3d9.c xrc_widescreen), or sqrt 2 with XRC_MINIMAP_CIRCLE=1 (Minimap Shape: Circle). Again
 * from the in-game menu (xrc_menu.c) */
u32 xrc_uw_mm_base = 0x3f800000u;
void xrc_minimap_apply(void) {
	const char *mm = xrc_getenv("XRC_MINIMAP_CIRCLE");
	M32(0x02871f14u) = mm && *mm == '1' ? 0x3fb504f3u : xrc_uw_mm_base;
}
/* XRC_MOUSE_SENS (percent, 20..400; 100: the game's own): the mouse's relative movement scaled -- the camera's speed
 * (hle_dinput.c xrc_input_mouse, hle_user32.c's mouse look); Android: the touch screen's right-side camera stick
 * (xrc_android.c stick_move). The launcher's Mouse Sensitivity; live from the in-game menu (xrc_menu.c) */
float xrc_mouse_sens(void) {
	static float v = -1.0f;
	static unsigned g;
	if (v < 0.0f || XRC_ENV_CHANGED(g)) {
		const char *e = xrc_getenv("XRC_MOUSE_SENS");
		int p = e && *e ? atoi(e) : 100;
		v = (float)(p < 20 ? 20 : p > 400 ? 400 : p) / 100.0f;
	}
	return v;
}
/* a relative motion d scaled by it, the fraction kept in *acc for the next (slow movements not lost) */
int xrc_mouse_scale(int d, float *acc) {
	float f = (float)d * xrc_mouse_sens() + *acc;
	int r = (int)f;
	*acc = f - (float)r;
	return r;
}
int xrc_frame_limit(void) {
	static int v;
	static unsigned g;
	if (!v || XRC_ENV_CHANGED(g)) {
#ifdef XRC_FRAME_LIMIT
		const char *e = xrc_getenv("XRC_FPS");
		v = XRC_FRAME_LIMIT == 30 || (e && atoi(e) == 30) ? 30 : 60;
#else
		v = 60;
#endif
	}
	return v;
}
/* every cutscene skipped: a developer's test switch only (2026-12-03: no longer a player option -- the launcher's
 * Cutscenes Auto-skip and the in-game menu's row are gone; a player skips each cutscene with the game's own button).
 * A -DXRC_SKIP_MOVIES build, or XRC_SKIP_MOVIES=1 in a tools build; a launcher build (-DXRC_NO_TOOLS) never skips --
 * not even with the line an older launcher or menu left in its .cfg */
int xrc_skip_movies(void) {
#ifdef XRC_SKIP_MOVIES
	return 1;
#elif defined(XRC_NO_TOOLS)
	return 0;
#else
	static int v = -1;
	static unsigned g;
	if (v < 0 || XRC_ENV_CHANGED(g)) { const char *e = xrc_getenv("XRC_SKIP_MOVIES"); v = e && *e && *e != '0'; }
	return v;
#endif
}

/* Giving freed guest memory back to the host (hle_kernel32.c's allocator: VirtualFree, freed big heap blocks).
 * how: XRC_HOST_DECOMMIT -- as Windows' VirtualFree: the pages are gone until xrc_host_commit (on Windows a touch
 * faults; elsewhere they read as zeros); XRC_HOST_DISCARD -- the RAM is given back but the pages stay usable (a late
 * reader sees zeros or the old bytes, never a fault). Returns 1 when the range now reads as zeros (it need not be
 * cleared before reuse). XRC_MEM_RELEASE=0: nothing is given back (the memory stays as it was); =1: given back.
 * Default (2026-12-10): kept, except on Android (its memory is tighter). Measured on Windows, a free and reuse of a range
 * the game then touches whole: kept (a memset) 64 KB 0.95 us, 1 MB 17 us, 16 MB 0.74 ms; given back (decommit /
 * discard: page faults again) 16-19 us, 264-273 us, 4.2-8.4 ms -- and the game frees little (a battle: ~6 MB of big
 * blocks; working set the same either way). VirtualFree is then bookkeeping only (the range reused, as the old no-op
 * VirtualFree left it readable) -- the long-session crash once put on it was the 4097th sound voice. */
#ifdef __ANDROID__
#define HOST_RELEASE_DEFAULT 1
#else
#define HOST_RELEASE_DEFAULT 0
#endif
static int host_release_on = -1;
static int host_release_enabled(void) {
	if (host_release_on < 0) { const char *e = xrc_getenv("XRC_MEM_RELEASE"); host_release_on = e && *e ? strcmp(e, "0") != 0 : HOST_RELEASE_DEFAULT; }
	return host_release_on;
}
int xrc_host_release(u32 a, u32 n, int how) {
	if (!n || !host_release_enabled()) return 0;
#ifdef _WIN32
	if (how == XRC_HOST_DECOMMIT) return VirtualFree(xrc_mem + a, n, MEM_DECOMMIT) != 0;
	{
		typedef DWORD(WINAPI * DiscardFn)(PVOID, SIZE_T);
		static DiscardFn discard;
		static int looked;
		if (!looked) { HMODULE k = GetModuleHandleA("kernel32.dll"); discard = k ? (DiscardFn)(void *)GetProcAddress(k, "DiscardVirtualMemory") : 0; looked = 1; }
		if (!discard || discard(xrc_mem + a, n) != 0) VirtualAlloc(xrc_mem + a, n, MEM_RESET, PAGE_READWRITE); /* (Windows 7) */
		return 0;
	}
#elif defined(XRC_PS4) || defined(__EMSCRIPTEN__)
	(void)a; (void)how;
	return 0; /* (PS4: one block of direct memory, kept whole -- FreeBSD's MADV_DONTNEED neither frees nor zeros; the
	           * browser: WebAssembly memory is never given back) */
#else
	(void)how;
	if (xrc_guest_hugetlb) return 0; /* (explicit huge pages: reserved for good at the start) */
	{ /* only whole host pages (16 KB on Apple silicon and the Pi 5, 64 KB on some arm64 kernels): madvise rounds the length
	   * UP -- a 4 KB-aligned VirtualFree would zero live bytes past its end -- so a partial page at either end keeps its
	   * bytes, and the range does not read as zeros then */
		static uintptr_t pg;
		uintptr_t lo = (uintptr_t)a, hi = (uintptr_t)a + n;
		if (!pg) pg = (uintptr_t)sysconf(_SC_PAGESIZE);
		lo = (lo + pg - 1) & ~(pg - 1);
		hi &= ~(pg - 1);
		if (hi <= lo) return 0;
#ifdef __APPLE__
		/* (macOS: MADV_DONTNEED neither frees nor zeros -- fresh pages mapped over the range instead, as reserve_guest maps them) */
		if (mmap(xrc_mem + lo, hi - lo, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) == MAP_FAILED) return 0;
#else
		if (madvise(xrc_mem + lo, hi - lo, MADV_DONTNEED) != 0) return 0; /* (private anonymous memory: zeros on the next touch) */
#endif
		return lo == (uintptr_t)a && hi == (uintptr_t)a + n;
	}
#endif
}
/* the range usable again after an XRC_HOST_DECOMMIT (a no-op for pages still there) */
void xrc_host_commit(u32 a, u32 n) {
#ifdef _WIN32
	if (n && host_release_enabled() && !VirtualAlloc(xrc_mem + a, n, MEM_COMMIT, PAGE_READWRITE))
		fprintf(stderr, "xrc: guest memory %08x+%x: commit failed (%lu)\n", a, n, (unsigned long)GetLastError());
#else
	(void)a; (void)n;
#endif
}

static void layout_2gb(void) { /* (the 2 GB layout, the launcher's Memory: 2GB) */
	xrc_guest_2gb = 1;
	xrc_stack_lo = 0x02c00000u;
	xrc_heap_lo = xrc_va_lo = 0x03000000u;
	xrc_heap_hi = xrc_va_hi = 0x7f000000u;
	xrc_va_down = 1;
}
static u8 *reserve_guest_(void);
static int guest_nomem; /* (refused for want of memory, not for its address) */
/* the guest's memory: 4 GB; where the system has not got that to promise (Windows commits it at once, against the RAM and the
 * page file: a small or switched-off page file; Linux with overcommit off or a memory limit; an iPhone without the entitlement) the
 * 2 GB the original exe had, which the game was made for. 2026-12-24: the game did not start there */
static u8 *reserve_guest(void) {
	u8 *p = reserve_guest_();
	if (!p && guest_nomem && !xrc_guest_2gb) {
		xrc_log("xrc: guest memory: the system has no 4 GB to give: 2 GB, as the original game\n");
		layout_2gb();
		guest_nomem = 0;
		p = reserve_guest_();
	}
	return p;
}
static u8 *reserve_guest_(void) {
	size_t n;
	{
		const char *g = xrc_getenv("XRC_GUEST_2GB");
		if (g && atoi(g) != 0) layout_2gb();
	}
	n = (size_t)XRC_GUEST_SIZE;
#if defined(XRC_FIXED_BASE) && defined(__EMSCRIPTEN__)
	{ /* the browser, -DXRC_FIXED_BASE (tools/xrc_build.sh XRC_WASM_LOWBASE=1, 2026-12-22): the 2 GB layout at that
	   * address, under the runtime's static data, stack and heap (all linked past it: -sGLOBAL_BASE) -- the WebAssembly
	   * memory there is never written before, so zero, and backed as it is touched. Every guest access's base is then
	   * a constant: folded into its load / store's offset (a variable base is an i32.add each, and a local held) */
		static char probe;
		xrc_guest_2gb = 1;
		xrc_stack_lo = 0x02c00000u;
		xrc_heap_lo = xrc_va_lo = 0x03000000u;
		xrc_heap_hi = xrc_va_hi = 0x7f000000u;
		xrc_va_down = 1;
		n = (size_t)XRC_GUEST_SIZE;
		if ((uintptr_t)&probe < (uintptr_t)(XRC_FIXED_BASE) + n || (uintptr_t)sbrk(0) < (uintptr_t)(XRC_FIXED_BASE) + n) {
			xrc_log("xrc: guest memory: the runtime is linked below %#llx, inside the guest's (-sGLOBAL_BASE)\n", (unsigned long long)(XRC_FIXED_BASE) + n);
			return 0;
		}
		return (u8 *)(uintptr_t)(XRC_FIXED_BASE);
	}
#elif defined(XRC_FIXED_BASE)
	{
		void *want = (void *)(uintptr_t)(XRC_FIXED_BASE);
		u8 *q;
#ifdef _WIN32
		q = 0;
		{ extern void xrc_guest_unhold(void); xrc_guest_unhold(); } /* (the window held since start-up from mimalloc's first arenas: host_mimalloc.c) */
		if (!xrc_getenv("XRC_NO_WRITE_WATCH")) q = (u8 *)VirtualAlloc(want, n, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
		if (q) xrc_write_watch = 1;
		else q = (u8 *)VirtualAlloc(want, n, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
		if (!q) { DWORD e = GetLastError(); if (e == ERROR_COMMITMENT_LIMIT || e == ERROR_NOT_ENOUGH_MEMORY || e == ERROR_OUTOFMEMORY) { guest_nomem = 1; return 0; } }
#else
		const char *e = xrc_getenv("XRC_HUGEPAGES");
		void *m = mmap(want, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
		q = m == MAP_FAILED ? 0 : (u8 *)m;
		if (!q && errno == ENOMEM) { guest_nomem = 1; return 0; }
		if (q && q != (u8 *)want) { munmap(q, n); q = 0; } /* (a kernel without MAP_FIXED_NOREPLACE: a hint only) */
		if (q && (!e || strcmp(e, "0"))) madvise(q, n, MADV_HUGEPAGE);
#endif
		if (q != (u8 *)want) {
			xrc_log("xrc: guest memory: the host address %p (this build's fixed base) is taken; a build with XRC_NO_FIXED_BASE=1 finds its own\n", want);
#ifdef _WIN32 /* (shown: a build without the tools prints nothing, and this ends it before the window opens) */
			{ /* (what is there: the regions in use below 6 GB) */
				MEMORY_BASIC_INFORMATION mi;
				u8 *a = (u8 *)0x10000;
				char mod[260];
				while ((uintptr_t)a < 0x180000000ull && VirtualQuery(a, &mi, sizeof mi) == sizeof mi) {
					if (mi.State != MEM_FREE) {
						mod[0] = 0;
						if (mi.Type == MEM_IMAGE) GetModuleFileNameA((HMODULE)mi.AllocationBase, mod, sizeof mod);
						xrc_log("xrc:   in use: %p-%p (%s%s) %s\n", mi.BaseAddress, (u8 *)mi.BaseAddress + mi.RegionSize,
						        mi.Type == MEM_IMAGE ? "image" : mi.Type == MEM_MAPPED ? "mapped" : "private", mi.State == MEM_RESERVE ? ", reserved" : "", mod);
					}
					a = (u8 *)mi.BaseAddress + mi.RegionSize;
				}
			}
			MessageBoxA(0, "The game's memory could not be reserved at its fixed address (another program or driver has loaded "
			            "something there).\n\nRebuilding without the fixed address avoids this: tools/xrc_build.sh with "
			            "XRC_NO_FIXED_BASE=1.", "FINAL FANTASY XIII", 0x10 /* MB_ICONERROR */);
#endif
			return 0;
		}
		return q;
	}
#endif
#ifdef XRC_PS4
	{ /* PS4: the 2 GB layout (XRC_GUEST_2GB) in the console's direct memory -- an app's ordinary (flexible) memory is a
	   * few hundred MB, and nothing is backed lazily there: one block of direct memory, write-back (CPU-cached, the
	   * GPU coherent through Onion), mapped for both. The kernel hands direct memory out zeroed. */
		void *q = 0;
		off_t phys = 0;
		xrc_guest_2gb = 1;
		xrc_stack_lo = 0x02c00000u;
		xrc_heap_lo = xrc_va_lo = 0x03000000u;
		xrc_heap_hi = xrc_va_hi = 0x7f000000u;
		xrc_va_down = 1;
		n = (size_t)XRC_GUEST_SIZE;
		if (sceKernelAllocateDirectMemory(0, (off_t)sceKernelGetDirectMemorySize(), n, 2u << 20, 0 /* WB_ONION */, &phys) != 0) {
			fprintf(stderr, "xrc: guest memory: no %zu MB of direct memory (%zu MB in all)\n", n >> 20, sceKernelGetDirectMemorySize() >> 20);
			return 0;
		}
		if (sceKernelMapDirectMemory(&q, n, 0x33 /* CPU and GPU read / write */, 0, phys, 2u << 20) != 0) {
			fprintf(stderr, "xrc: guest memory: direct memory not mapped\n");
			return 0;
		}
		return (u8 *)q;
	}
#elif defined(__EMSCRIPTEN__)
	{ /* the browser: the 2 GB layout (XRC_GUEST_2GB) in the WebAssembly memory -- grown for it (sbrk: memory.grow, new
	   * memory zeroed, backed as it is touched; malloc's own zeroing would touch all of it), 64 KB-aligned */
		void *q;
		uintptr_t a;
		xrc_guest_2gb = 1;
		xrc_stack_lo = 0x02c00000u;
		xrc_heap_lo = xrc_va_lo = 0x03000000u;
		xrc_heap_hi = xrc_va_hi = 0x7f000000u;
		xrc_va_down = 1;
		n = (size_t)XRC_GUEST_SIZE;
		q = sbrk((intptr_t)(n + 0x10000));
		if (q == (void *)-1) return 0;
		a = ((uintptr_t)q + 0xffffu) & ~(uintptr_t)0xffffu;
		return (u8 *)a;
	}
#elif defined(_WIN32)
	/* committed lazily by the OS (pages are only backed once touched); with MEM_WRITE_WATCH unless XRC_NO_WRITE_WATCH */
	u8 *p = 0;
	if (!xrc_getenv("XRC_NO_WRITE_WATCH")) p = (u8 *)VirtualAlloc(0, n, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
	if (p) { xrc_write_watch = 1; return p; }
	if (!(p = (u8 *)VirtualAlloc(0, n, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE))) guest_nomem = 1;
	return p;
#else
	/* Linux: on huge pages (fewer TLB misses over the game's scattered 4 GB). 1 GB pages, else 2 MB ones, when the
	 * system has a pool of them for all of it (/sys/kernel/mm/hugepages: reserved at the mmap, so a short pool fails
	 * here, not as a SIGBUS later; they stay resident); else ordinary pages the kernel backs with transparent 2 MB ones
	 * (MADV_HUGEPAGE: THP "madvise" or "always"). Explicit huge pages cannot be write-protected 4 KB at a time, so
	 * protect_image then leaves the image's read-only sections writable. XRC_HUGEPAGES=0: none of it; =thp: no pool. */
	const char *e = xrc_getenv("XRC_HUGEPAGES");
	void *p;
#ifdef MAP_HUGETLB /* (Linux) */
	int k;
	static const struct { const char *pool; int shift; const char *name; } hp[] = {
		{"/sys/kernel/mm/hugepages/hugepages-1048576kB/free_hugepages", 30, "1 GB"},
		{"/sys/kernel/mm/hugepages/hugepages-2048kB/free_hugepages", 21, "2 MB"},
	};
	for (k = 0; (!e || (strcmp(e, "0") && strcmp(e, "thp"))) && k < 2; k++) {
		FILE *f = fopen(hp[k].pool, "r");
		unsigned long nfree = 0;
		if (!f) continue;
		if (fscanf(f, "%lu", &nfree) != 1) nfree = 0;
		fclose(f);
		if (nfree < (n >> hp[k].shift)) continue;
		p = mmap(0, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB | (hp[k].shift << MAP_HUGE_SHIFT), -1, 0);
		if (p == MAP_FAILED) continue;
		xrc_guest_hugetlb = 1;
		if (xrc_tool_env("XRC_VERBOSE")) fprintf(stderr, "xrc: guest memory on %s pages\n", hp[k].name);
		return (u8 *)p;
	}
#endif
	/* (macOS: ordinary pages -- 16 KB on Apple silicon -- backed as they are touched) */
	p = mmap(0, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (p == MAP_FAILED) { guest_nomem = 1; return 0; } /* (reserve_guest: the 2 GB layout) */
#ifdef MADV_HUGEPAGE
	if (!e || strcmp(e, "0")) madvise(p, n, MADV_HUGEPAGE);
#else
	(void)e;
#endif
	return (u8 *)p;
#endif
}

#ifdef XRC_ABI_CHECK
/* xrc.h XRC_ABI_CHECK: a direct callee that changed a register the ABI has it preserve -- each target once */
void xrc_abi_violation(u32 target, u32 ra, unsigned mask) {
	static u32 seen[4096];
	static unsigned nseen;
	unsigned k;
	for (k = 0; k < nseen; k++) if (seen[k] == target) return;
	if (nseen < 4096) seen[nseen++] = target;
	fprintf(stderr, "xrc: ABI: %08x changed%s%s%s%s (called from %08x)\n", target, mask & 1 ? " ebx" : "", mask & 2 ? " esi" : "",
	        mask & 4 ? " edi" : "", mask & 8 ? " ebp" : "", ra);
}
#endif
/* (from the guest heap: its own bump pointer here once started at the heap's start too, over the HLE heap's blocks) */
u32 xrc_alloc(u32 size, u32 align) {
	u32 a = xrc_heap_alloc(size + (align > 16 ? align : 0), 0);
	if (!a) xrc_fatal(0, "guest heap exhausted (%u bytes)", size);
	if (align > 16) a = (a + align - 1) & ~(align - 1);
	return a;
}

/* ------------------------------------------------------------------------------------------------ diagnostics */
#define XRC_MAXDEPTH 4096
/* each guest thread's call stack (diagnostics: XRC_WATCH, faults, the profiler). The dispatcher finds its thread's
 * without thread-local storage (mingw's is emulated: a call per access): XCtx.pad holds the index + 1, set on the
 * thread's first call (one XCtx per guest thread). */
#define XRC_MAXT 64
#ifdef XRC_DEEP_STACKS /* (the type is xrc.h's then: the translated code's direct calls write it too) */
typedef XrcTStack TStack;
TStack xrc_tstacks[XRC_MAXT];
#define tstacks xrc_tstacks
#else
typedef struct { u32 calls[XRC_MAXDEPTH]; volatile int depth; u32 tid; unsigned long long n; XCtx *ctx; } TStack; /* (n: calls, tools builds) */
static TStack tstacks[XRC_MAXT];
#endif
static int nall;
#define TS_DEPTH(ts) ((ts)->depth < XRC_MAXDEPTH ? (ts)->depth : XRC_MAXDEPTH) /* (the recorded frames: deep stacks only count past the array) */
#define my_ts (*(TStack **)&xrc_tls()->ts)
static unsigned long long ncalls;
static TStack *bind_stack(XCtx *c) {
	if (!my_ts) {
		int k;
		/* (an exited thread's entry again -- tid 0, xrc_stack_unbind: guest threads come and go, Bink's per cutscene) */
		for (k = 0; k < nall; k++)
			if (!tstacks[k].tid) {
				my_ts = &tstacks[k];
				my_ts->depth = 0;
				my_ts->n = 0;
				my_ts->tid = xrc_thread_id();
#ifdef _WIN32
				{ /* (the Windows profiler samples the slot's thread by this handle: this one's now, not the exited one's) */
					extern void *xrc_prof_handles[];
					HANDLE h = 0, old;
					if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS)) h = 0;
					old = (HANDLE)__atomic_exchange_n(&xrc_prof_handles[k], (void *)h, __ATOMIC_ACQ_REL);
					if (old) CloseHandle(old);
				}
#endif
				c->pad = (u32)k + 1u;
				my_ts->ctx = c;
				return my_ts;
			}
		if (nall >= XRC_MAXT) xrc_fatal(c, "more than %d guest threads", XRC_MAXT);
		my_ts = &tstacks[nall];
		my_ts->tid = xrc_thread_id();
#ifdef _WIN32
		{
			extern void *xrc_prof_handles[];
			DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &xrc_prof_handles[nall], 0, FALSE,
			                DUPLICATE_SAME_ACCESS);
		}
#endif
		__atomic_store_n(&nall, nall + 1, __ATOMIC_RELEASE);
	}
	c->pad = (u32)(my_ts - tstacks) + 1u;
	my_ts->ctx = c;
	return my_ts;
}
/* this thread's guest context is going away (it lives on the host thread's stack): no walk of it from now on -- a crash
 * report walking every thread read an exited one's and faulted itself (2026-11-22) */
void xrc_stack_unbind(void) {
	if (!my_ts) return;
	__atomic_store_n(&my_ts->ctx, (XCtx *)0, __ATOMIC_RELEASE);
	my_ts->tid = 0; /* (free: the next new thread's) */
	my_ts = 0;
}
FILE *xrc_stack_out; /* (the call stacks below: to this file while a crash report is written; 0: stderr) */
#define SOUT (xrc_stack_out ? xrc_stack_out : stderr)
/* the crash report's lines (rprintf: to a FILE, or -- POSIX -- to CRASH_OUT: a static buffer, written out with write() to
 * stderr and the crash file, crash_fd, whenever it fills and at the end. The signal handler uses no stdio and no malloc:
 * the fault may be inside either, holding its lock -- a heap corruption's abort then hung there, with no report) */
#ifndef _WIN32
#include <errno.h>
static char crash_buf[64u << 10];
static unsigned crash_len;
static int crash_fd = -1;
#define CRASH_OUT ((FILE *)(void *)crash_buf)
static void crash_put(int fd, const char *p, size_t n) {
	while (n) {
		ssize_t w = write(fd, p, n);
		if (w < 0 && errno == EINTR) continue;
		if (w <= 0) return;
		p += w;
		n -= (size_t)w;
	}
}
static void crash_flush(void) {
	crash_put(2, crash_buf, crash_len);
	if (crash_fd >= 0) crash_put(crash_fd, crash_buf, crash_len);
	crash_len = 0;
}
#endif
static void rprintf(FILE *o, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void rprintf(FILE *o, const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
#ifndef _WIN32
	if (o == CRASH_OUT) {
		va_list aq;
		int n;
		va_copy(aq, ap);
		n = vsnprintf(crash_buf + crash_len, sizeof crash_buf - crash_len, fmt, ap);
		if (n >= 0 && (size_t)n >= sizeof crash_buf - crash_len) { /* (no room: what is there out first, then again) */
			crash_flush();
			n = vsnprintf(crash_buf, sizeof crash_buf, fmt, aq);
			if (n >= (int)sizeof crash_buf) n = (int)sizeof crash_buf - 1;
		}
		if (n > 0) crash_len += (unsigned)n;
		va_end(aq);
	} else
#endif
		(vfprintf)(o, fmt, ap);
	va_end(ap);
}
/* The guest stack, walked: translated calls push the original's return addresses (src/include/xrc.h, x_ra_), so the
 * guest's own frame-pointer chain gives the callers the dispatcher's record (tstacks: dispatched calls only, as most
 * calls are direct) does not have -- without recording every call (XRC_DEEP_STACKS does that, at a cost). From the
 * thread's XCtx: [esp] (the return address of the call the thread is in: exact for a thread blocked in an import, the
 * registers are spilled at every call), then [ebp + 4] up the chain of saved ebps. A running thread's XCtx is as of its
 * last call (the innermost frames may be missing or stale). out: the functions containing the return addresses
 * (innermost first); n of them. (Async-signal-safe: guest memory reads only.) */
static u32 image_size; /* (the image's: below) */
static u32 fn_containing(u32 a) {
	unsigned lo = 0, hi = xrc_nfns;
	if (a < XRC_IMAGE_BASE || a >= XRC_IMAGE_BASE + image_size || !xrc_nfns || a <= xrc_fns[0].addr) return 0;
	while (hi - lo > 1) { unsigned m = (lo + hi) / 2; if (xrc_fns[m].addr < a) lo = m; else hi = m; }
	return xrc_fns[lo].addr;
}
int xrc_walk_stack(XCtx *c, u32 *out, int max) {
	u32 esp, ebp, last = 0;
	int n = 0, k;
	if (!c) return 0;
	esp = c->esp; ebp = c->ebp;
	if (esp > XRC_GUEST_SIZE - 8u) return 0; /* (outside guest memory: a context gone bad) */
	{
		u32 f = fn_containing(M32(esp));
		if (f && n < max) { out[n++] = f; last = M32(esp); }
	}
	for (k = 0; k < 256 && n < max; k++) {
		u32 ra, nx;
		if (ebp < esp || ebp - esp > (16u << 20) || (ebp & 3u) || ebp > XRC_GUEST_SIZE - 8u) break;
		ra = M32(ebp + 4u);
		nx = M32(ebp);
		if (ra != last) {
			u32 f = fn_containing(ra);
			if (!f) break;
			out[n++] = f;
		}
		last = 0;
		if (nx <= ebp) break;
		ebp = nx;
	}
	/* (an XRC_CSV gen: the guest's saved ebps are mostly not written, the chain ends at once. The return addresses are:
	 * every value from esp up that points into the code past a function's start -- to the end of its 64 KB, the unit stacks
	 * are mapped in. An old frame's leftovers may be among them) */
	if (n < 4 && xrc_dfn_tab) {
		u32 p, end = (esp | 0xffffu) - 3u;
		n = 0; last = 0;
		for (p = esp & ~3u; p < end && n < max; p += 4) {
			u32 v = M32(p), f;
			if (v < XRC_IMAGE_BASE || !xrc_nfns || v > xrc_fns[xrc_nfns - 1].addr + 0x10000u) continue;
			f = fn_containing(v);
			if (!f || f == v || f == last) continue;
			out[n++] = last = f;
		}
	}
	return n;
}
#ifndef XRC_DEEP_STACKS
static void print_walk(TStack *ts, int depth) {
	u32 w[64];
	int n = xrc_walk_stack(ts->ctx, w, depth < 64 ? depth : 64), k;
	if (!n) return;
	rprintf(SOUT, "    (frame chain:");
	for (k = 0; k < n; k++) rprintf(SOUT, " %08x", w[k]);
	rprintf(SOUT, ")\n");
}
#else
#define print_walk(ts, depth) ((void)0)
#endif
/* XRC_WATCH=secs: every secs, each guest thread: its calls since the last snapshot (0: it made no progress), what it
 * is blocked in now (the wait, its handle, for how long: xrc_wait_describe), and its guest call stack, innermost
 * first, XRC_STACK_DEPTH deep (default 24; imports by name) -- read without stopping the threads */
const char *xrc_import_name(u32 a);
static void *watchdog(void *arg) {
#if !defined(_WIN32) && !defined(XRC_NO_TOOLS)
	xrc_thread_name("xrc-watch");
#endif
	unsigned secs = (unsigned)(uintptr_t)arg;
	unsigned long long last = 0, tlast[XRC_MAXT] = {0};
	int depth = xrc_tool_env("XRC_STACK_DEPTH") && atoi(xrc_tool_env("XRC_STACK_DEPTH")) > 0 ? atoi(xrc_tool_env("XRC_STACK_DEPTH")) : 24;
	for (;;) {
		int t, k;
		sleep(secs);
		fprintf(stderr, "xrc watch: %llu calls (+%llu)\n", ncalls, ncalls - last);
		last = ncalls;
		for (t = 0; t < nall; t++) {
			int d = TS_DEPTH(&tstacks[t]);
			unsigned long long n = tstacks[t].n;
#ifndef XRC_NO_TOOLS
			char wd[160];
			if (!xrc_wait_describe(tstacks[t].tid, wd, sizeof wd)) snprintf(wd, sizeof wd, "running");
#else
			const char *wd = "";
#endif
			fprintf(stderr, "  thread %x: +%llu calls, %s; depth %d:", tstacks[t].tid, n - tlast[t], wd, d);
			tlast[t] = n;
			for (k = d - 1; k >= 0 && k >= d - depth; k--) {
				u32 a = tstacks[t].calls[k];
				const char *nm = xrc_import_name(a);
				if (nm) fprintf(stderr, " %s", nm); else fprintf(stderr, " %08x", a);
			}
			fprintf(stderr, "\n");
#ifdef __ANDROID__
			/* (not on Android: the walk reads a running thread's frame pointers, and guest memory not allocated there
			 * faults when read -- the game died at a snapshot. XRC_WATCH_WALK=1: anyway) */
			if (xrc_tool_env("XRC_WATCH_WALK"))
#endif
			print_walk(&tstacks[t], depth);
		}
	}
	return 0;
}

static void fatal_report(const char *msg, XCtx *c);
void xrc_print_stack(void);
void xrc_fatal(XCtx *c, const char *fmt, ...) {
#ifdef XRC_PZCHK_ON
	if (!strncmp(fmt, "poison: %08x stores", 19)) { /* (a test gen's marker in a register passed on: noted once a function, gone on -- it may have come through memory the game never set) */
		static u32 seen[512];
		static unsigned n;
		unsigned k;
		va_list ap;
		u32 a;
		va_start(ap, fmt); a = va_arg(ap, u32); va_end(ap);
		for (k = 0; k < n; k++) if (seen[k] == a) return;
		if (n < 512) { seen[n++] = a; va_start(ap, fmt); fprintf(stderr, "xrc: pzpass: "); vfprintf(stderr, fmt, ap); fputc(10, stderr); va_end(ap); }
		return;
	}
#endif
	va_list ap;
	int k;
	char msg[512];
	fflush(stdout);
	(fprintf)(stderr, "\nxrc: ");
	va_start(ap, fmt);
	(vfprintf)(stderr, fmt, ap);
	va_end(ap);
	va_start(ap, fmt);
	vsnprintf(msg, sizeof msg, fmt, ap);
	va_end(ap);
	(fprintf)(stderr, "\n");
	if (c)
		(fprintf)(stderr, "  eax %08x ecx %08x edx %08x ebx %08x esp %08x ebp %08x esi %08x edi %08x\n", c->eax, c->ecx,
		        c->edx, c->ebx, c->esp, c->ebp, c->esi, c->edi);
	(void)k;
	xrc_print_stack();
	fatal_report(msg, c);
	xrc_log_flush();
	exit(3);
}

/* another guest thread's call stack (by thread id; read without stopping it) */
void xrc_print_thread_stack(u32 tid) {
	int i, k;
	for (i = 0; i < nall; i++)
		if (tstacks[i].tid == tid) {
			int d = TS_DEPTH(&tstacks[i]);
			rprintf(SOUT, "  thread %x guest call stack (innermost first):\n", tid);
			for (k = d - 1; k >= 0 && k >= d - 24; k--) rprintf(SOUT, "    %08x\n", tstacks[i].calls[k]);
			print_walk(&tstacks[i], 32);
			return;
		}
	rprintf(SOUT, "  thread %x: no call stack\n", tid);
}
/* the k-th dispatched guest function of c's thread's call stack (0: the innermost, e.g. the running import; 0: none) */
u32 xrc_stack_at(XCtx *c, int k) {
	TStack *ts = c->pad ? &tstacks[c->pad - 1u] : 0;
	return ts && TS_DEPTH(ts) - 1 - k >= 0 ? ts->calls[TS_DEPTH(ts) - 1 - k] : 0;
}
/* the guest call stack (innermost first) and the call count, on stderr */
void xrc_print_stack(void) {
	int k;
	rprintf(SOUT, "  %llu calls dispatched; guest call stack (innermost first):\n", ncalls);
	if (!my_ts) return;
	for (k = TS_DEPTH(my_ts) - 1; k >= 0 && k >= TS_DEPTH(my_ts) - 32; k--) {
		const char *nm = xrc_import_name(my_ts->calls[k]);
		if (nm) rprintf(SOUT, "    %s\n", nm); else rprintf(SOUT, "    %08x\n", my_ts->calls[k]);
	}
	print_walk(my_ts, 32);
}

/* ------------------------------------------------------------------------------------------------ imports */
/* fn: the HLE function (0: none); wrap: a forwarder run instead of fn (none since 2026-11-22: no target calls a real DLL) */
typedef struct ImpSlot { char dll[64], name[96]; XrcHle fn, wrap; } ImpSlot;
static ImpSlot *imps;
static unsigned nimps;

/* (xrc_arg, xrc_stdcall_ret, xrc_cdecl_ret: inline in xrc_rt.h) */

#if (defined(__APPLE__) && !defined(XRC_IOS)) || defined(XRC_COCOA_EMU)
#include "xrc_cocoa.h" /* (xrc_mac_alert) */
#endif
#ifdef XRC_IOS
#include "xrc_ios.h" /* (xrc_ios_alert) */
#endif
#if !defined(_WIN32)
#include <dlfcn.h>
#endif
void xrc_error_box(const char *title, const char *text) {
	xrc_log("xrc: %s: %s\n", title, text);
	if (xrc_getenv("XRC_VK_HEADLESS") || xrc_getenv("XRC_NO_GPU")) return;
#if defined(_WIN32)
	{
		static wchar_t wt[256], wx[4096];
		if (MultiByteToWideChar(CP_UTF8, 0, title, -1, wt, 256) && MultiByteToWideChar(CP_UTF8, 0, text, -1, wx, 4096))
			MessageBoxW(0, wx, wt, MB_ICONERROR | MB_TOPMOST | MB_SETFOREGROUND);
	}
#elif defined(XRC_IOS)
	xrc_ios_alert(title, text);
#elif defined(__APPLE__) || defined(XRC_COCOA_EMU)
	xrc_mac_alert(title, text);
#elif !defined(__ANDROID__)
	{
		void *lib = xrc_dlopen_sdl2(RTLD_NOW | RTLD_LOCAL);
		int (*box)(unsigned, const char *, const char *, void *) = lib ? (int (*)(unsigned, const char *, const char *, void *))xrc_dlsym(lib, "SDL_ShowSimpleMessageBox") : 0;
		if (box) box(0x10u /* SDL_MESSAGEBOX_ERROR */, title, text, 0);
	}
#endif
}
int xrc_ieq(const char *a, const char *b) {
	for (; *a && *b; a++, b++) {
		char x = *a, y = *b;
		if (x >= 'A' && x <= 'Z') x += 32;
		if (y >= 'A' && y <= 'Z') y += 32;
		if (x != y) return 0;
	}
	return *a == *b;
}

/* the HLE registry: one table per DLL (src/runtime/hle_*.c). An import not in any stops the run with its name. */
static const XrcImport *const hle_tables[] = {xrc_hle_kernel32, xrc_hle_kernel32_io, xrc_hle_system, xrc_hle_com, xrc_hle_user32, xrc_hle_d3d9, xrc_hle_dinput, xrc_hle_xaudio2, xrc_hle_bink};
static const unsigned *hle_counts[] = {&xrc_hle_kernel32_n, &xrc_hle_kernel32_io_n, &xrc_hle_system_n, &xrc_hle_com_n, &xrc_hle_user32_n, &xrc_hle_d3d9_n, &xrc_hle_dinput_n, &xrc_hle_xaudio2_n, &xrc_hle_bink_n};

static XrcHle hle_find(const char *dll, const char *name) {
	unsigned t, k;
	for (t = 0; t < sizeof hle_tables / sizeof hle_tables[0]; t++)
		for (k = 0; k < *hle_counts[t]; k++) {
			const XrcImport *e = &hle_tables[t][k];
			if ((!dll || xrc_ieq(e->dll, dll)) && strcmp(e->name, name) == 0) return e->fn;
		}
	return 0;
}

static unsigned imp_cap;
unsigned xrc_nimports(void) { return nimps; }
static u32 add_import(const char *dll, const char *name, XrcHle fn) {
	ImpSlot *s;
	if (nimps == imp_cap) {
		imp_cap = imp_cap ? imp_cap * 2 : 512;
		imps = (ImpSlot *)realloc(imps, imp_cap * sizeof(ImpSlot));
	}
	s = &imps[nimps];
	snprintf(s->dll, sizeof s->dll, "%s", dll);
	snprintf(s->name, sizeof s->name, "%s", name);
	s->fn = fn;
	s->wrap = 0;
	return XRC_IMP_BASE + 16u * nimps++;
}

/* an import slot running fn (a runtime-made import: xrc_bink_dll.c's XRC_BINK_TRACE forwarders) */
u32 xrc_import_add(const char *dll, const char *name, XrcHle fn) { return add_import(dll, name, fn); }

/* GetProcAddress: a guest address for a function the HLE implements (0 if none: the caller's fallback runs) */
u32 xrc_import_addr(const char *dll, const char *name) {
	unsigned k;
	XrcHle fn = hle_find(dll, name);
	if (!fn) fn = hle_find(0, name);
	if (!fn) return 0;
	for (k = 0; k < nimps; k++)
		if (imps[k].fn == fn && strcmp(imps[k].name, name) == 0) return XRC_IMP_BASE + 16u * k;
	return add_import(dll ? dll : "?", name, fn);
}

/* an import slot for dll!name whether or not the HLE has it (COM vtables: a method without one stops the run with
 * its name when called) */
/* an import by name only (any DLL): the byte-matched code's calls of imports (ff xrcmatch) */
u32 xrc_import_named(const char *name) {
	unsigned k, found = ~0u;
	char nm[16];
	/* (the lifted code names an import by ordinal ordN: the runtime's #N) */
	if (strncmp(name, "ord", 3) == 0 && name[3] >= '0' && name[3] <= '9') { snprintf(nm, sizeof nm, "#%s", name + 3); name = nm; }
	for (k = 0; k < nimps; k++)
		if (strcmp(imps[k].name, name) == 0) {
			if (found != ~0u && !xrc_ieq(imps[found].dll, imps[k].dll))
				xrc_fatal(0, "byte-matched code calls %s, which both %s and %s export", name, imps[found].dll, imps[k].dll);
			found = k;
		}
	if (found == ~0u) xrc_fatal(0, "byte-matched code calls %s, which the exe does not import", name);
	return XRC_IMP_BASE + 16u * found;
}
/* the same, or the stdcall-decorated _name@<nbytes> (bink2w32.dll's exports) */
u32 xrc_import_named_n(const char *name, int nbytes) {
	unsigned k;
	char dn[128];
	for (k = 0; k < nimps; k++) if (strcmp(imps[k].name, name) == 0) return xrc_import_named(name);
	snprintf(dn, sizeof dn, "_%s@%d", name, nbytes);
	for (k = 0; k < nimps; k++) if (strcmp(imps[k].name, dn) == 0) return XRC_IMP_BASE + 16u * k;
	return xrc_import_named(name);
}
u32 xrc_import_slot(const char *dll, const char *name) {
	unsigned k;
	for (k = 0; k < nimps; k++)
		if (strcmp(imps[k].name, name) == 0 && xrc_ieq(imps[k].dll, dll)) return XRC_IMP_BASE + 16u * k;
	return add_import(dll, name, hle_find(dll, name));
}

/* a guest thread's context: the stack top, the Win32 start state (x87 CW 0x27f, MXCSR 0x1f80 = exceptions masked,
 * round to nearest; EFLAGS IF) */
void xrc_ctx_init(XCtx *c, u32 esp) {
	memset(c, 0, sizeof *c);
	c->esp = esp;
	c->fcw = 0x27f;
	c->mxcsr = 0x1f80;
	c->eflags_sys = 0x202;
}

u32 xrc_call_guest(XCtx *c, u32 fn, int nargs, const u32 *args) {
	u32 sp = c->esp;
	int k;
	for (k = nargs - 1; k >= 0; k--) { c->esp -= 4; M32(c->esp) = args[k]; }
	c->esp -= 4;
	M32(c->esp) = XRC_RET_MAGIC;
	xrc_dispatch(c, fn);
	c->esp = sp;
	return c->eax;
}
u32 xrc_call_fn(XCtx *c, XFn f, u32 fn, int nargs, const u32 *args) {
	u32 sp = c->esp;
	int k;
	for (k = nargs - 1; k >= 0; k--) { c->esp -= 4; M32(c->esp) = args[k]; }
	c->esp -= 4;
	M32(c->esp) = XRC_RET_MAGIC;
	XRC_PREEMPT()
	XRC_DS_PUSH(fn) f(c); XRC_DS_POP()
	if (c->eip != XRC_RET_MAGIC) xrc_bad_return(c, fn);
	c->esp = sp;
	return c->eax;
}

/* ------------------------------------------------------------------------------------------------ exe image */
static u32 entry_point, image_size;

/* the image's read-only sections, protected once the imports are bound (a write there is a bug -- on Windows too) */
static u32 ro_lo[16], ro_hi[16];
static int nro;
#ifndef _WIN32
#include <signal.h>
#include <sys/mman.h>
#ifdef __ANDROID__
#include <dlfcn.h>
#include <ucontext.h>
#endif
#if defined(__x86_64__) && defined(__linux__) && !defined(__ANDROID__) && !defined(XRC_PS4) /* (Linux's register names: an Intel Mac's ucontext has none -- 12-04 Catalina build error) */
/* XRC_WATCH=ADDR:LEN (hex; debugging): logs each distinct host code address that touches the guest range (the page
 * is protected; an access there single-steps with the page open, then closes it again). Host addresses: nm the exe. */
#include <ucontext.h>
static u32 watch_lo, watch_hi, watch_pg;
static void on_watch_trap(int sig, siginfo_t *si, void *uc) {
	ucontext_t *u = (ucontext_t *)uc;
	(void)sig; (void)si;
	mprotect(xrc_mem + watch_pg, 4096, PROT_NONE);
	u->uc_mcontext.gregs[REG_EFL] &= ~0x100LL;
}
static int watch_fault(siginfo_t *si, void *uc) {
	unsigned long long a = (unsigned long long)(uintptr_t)si->si_addr - (unsigned long long)(uintptr_t)xrc_mem;
	ucontext_t *u = (ucontext_t *)uc;
	static unsigned long long seen[256];
	static int ns;
	if (!watch_hi || a < watch_pg || a >= watch_pg + 4096ull) return 0;
	if (a >= watch_lo && a < watch_hi) {
		unsigned long long ip = (unsigned long long)u->uc_mcontext.gregs[REG_RIP];
		int k;
		for (k = 0; k < ns && seen[k] != ip; k++) {}
		if (k == ns && ns < 256) { seen[ns++] = ip; fprintf(stderr, "xrc: watch %08llx from host %llx\n", a, ip); }
	}
	mprotect(xrc_mem + watch_pg, 4096, PROT_READ | PROT_WRITE);
	u->uc_mcontext.gregs[REG_EFL] |= 0x100LL;
	return 1;
}
static void watch_init(void) {
	const char *w = xrc_getenv("XRC_WATCH");
	struct sigaction sa;
	char *e;
	if (!w) return;
	watch_lo = (u32)strtoul(w, &e, 16);
	watch_hi = watch_lo + (*e == ':' ? (u32)strtoul(e + 1, 0, 16) : 4);
	watch_pg = watch_lo & ~4095u;
	memset(&sa, 0, sizeof sa);
	sa.sa_sigaction = on_watch_trap;
	sa.sa_flags = SA_SIGINFO;
	sigaction(SIGTRAP, &sa, 0);
	mprotect(xrc_mem + watch_pg, 4096, PROT_NONE);
}
#else
static int watch_fault(siginfo_t *si, void *uc) { (void)si; (void)uc; return 0; }
static void watch_init(void) {}
#endif
/* ---- the crash report (Linux, macOS, Android). A fatal signal in any thread -- SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT
 * (abort, an uncaught Objective-C exception: xrc_cocoa.c logs it first), SIGTRAP (__builtin_trap: brk on ARM64), SIGSYS
 * -- writes a report to the log (stderr) and to <exe>-crash.txt beside the program (the latest crash; macOS: beside
 * WhiteRecomp.log), then the signal is raised again with the default action (macOS then writes its own crash report
 * too: ~/Library/Logs/DiagnosticReports). The report: the signal and what it means, the faulting address (in guest
 * memory: as a guest address), the thread (host id and name, guest id), the HLE import running and the file opened
 * last, the host registers, the host call stack twice (walked from the faulting frame's frame pointer, then libc's
 * backtrace), each frame as module + offset and the nearest symbol (macOS: the translated functions' names, xf_<guest
 * address>; elsewhere `nm` the program), and the guest side: this thread's registers and call stack, then every guest
 * thread's call stack. Each thread runs its handler on its own signal stack (xrc_crash_thread_init), so a stack
 * overflow is reported too. A fault while reporting ends the process at once; a second thread crashing meanwhile waits.
 * XRC_NO_CRASH_HANDLER=1: none (a debugger's view instead). */
#if !defined(__ANDROID__) && !defined(XRC_PS4) && !defined(__EMSCRIPTEN__) /* (PS4, the browser: no backtrace / thread names in their libc) */
#include <execinfo.h>
#endif
#include <sys/time.h>
#ifdef __APPLE__
#include <sys/ucontext.h>
#elif defined(__linux__)
#include <sys/syscall.h>
#include <ucontext.h>
#endif
#ifndef __ANDROID__
#include <dlfcn.h>
#endif
#include <fcntl.h>
static char crash_path[4096];
static volatile int crash_state; /* 0, 1 reporting */
static pthread_t crash_thread;
static struct timeval crash_t0;
#ifdef __APPLE__
int pthread_main_np(void); /* (<pthread.h> on macOS: declared again, as vk_d3d9.c does) */
#endif
static int pthread_main_np_(void) {
#ifdef __APPLE__
	return pthread_main_np();
#elif defined(__linux__)
	return (long)syscall(SYS_gettid) == (long)getpid();
#else
	return 0;
#endif
}
static const char *sig_name(int s) {
	switch (s) {
	case SIGSEGV: return "SIGSEGV (bad memory access)";
	case SIGBUS: return "SIGBUS (bad memory access: unmapped / misaligned / a file mapping gone)";
	case SIGILL: return "SIGILL (illegal instruction)";
	case SIGFPE: return "SIGFPE (arithmetic: integer divide by zero?)";
	case SIGABRT: return "SIGABRT (abort: a failed check, or an uncaught exception)";
	case SIGTRAP: return "SIGTRAP (a trap instruction: __builtin_trap / brk)";
#ifdef SIGSYS
	case SIGSYS: return "SIGSYS (bad system call)";
#endif
	default: return "?";
	}
}
static const char *code_name(int s, int c) {
	if (c == SI_USER) return "sent by kill()";
#ifdef SI_TKILL
	if (c == SI_TKILL) return "sent by tkill() / raise()";
#endif
	if (s == SIGSEGV) return c == SEGV_MAPERR ? "address not mapped" : c == SEGV_ACCERR ? "no permission for the access (read-only / not executable)" : "?";
	if (s == SIGBUS) return c == BUS_ADRALN ? "misaligned address" : c == BUS_ADRERR ? "no such physical address" : c == BUS_OBJERR ? "object error" : "?";
	if (s == SIGFPE) return c == FPE_INTDIV ? "integer divide by zero" : c == FPE_INTOVF ? "integer overflow" : c == FPE_FLTDIV ? "float divide by zero" : "?";
	if (s == SIGILL) return c == ILL_ILLOPC ? "illegal opcode" : c == ILL_ILLOPN ? "illegal operand" : c == ILL_PRVOPC ? "privileged opcode" : "?";
	return "";
}
#if defined(__linux__) && !defined(__ANDROID__)
/* Linux: the program's own symbols (its .symtab, from /proc/self/exe: an executable exports none, so dladdr names
 * nothing in it) -- the translated functions are xf_<guest address>. Found at the start (crash_install: the handler
 * must not allocate) and mapped, not read: none of it is in memory until a crash reads it */
#include <elf.h>
static const Elf64_Sym *esyms;
static size_t nesyms;
static const char *estrs;
static size_t nestrs;
static int etype;
static const void *elf_map(int fd, unsigned long long off, unsigned long long n) {
	unsigned long long pg = (unsigned long long)sysconf(_SC_PAGESIZE), lo = off & ~(pg - 1);
	void *p;
	if (!n) return 0;
	p = mmap(0, (size_t)(off - lo + n), PROT_READ, MAP_PRIVATE, fd, (off_t)lo);
	return p == MAP_FAILED ? 0 : (const char *)p + (off - lo);
}
static void elf_load(void) {
	static int done;
	Elf64_Ehdr eh;
	Elf64_Shdr *sh = 0;
	int fd, k;
	if (done++) return;
	if ((fd = open("/proc/self/exe", O_RDONLY | O_CLOEXEC)) < 0) return;
	if (pread(fd, &eh, sizeof eh, 0) == (ssize_t)sizeof eh && !memcmp(eh.e_ident, ELFMAG, SELFMAG) && eh.e_ident[EI_CLASS] == ELFCLASS64 && eh.e_shnum &&
	    eh.e_shentsize == sizeof(Elf64_Shdr) && (sh = (Elf64_Shdr *)malloc(sizeof *sh * eh.e_shnum)) != 0 &&
	    pread(fd, sh, sizeof *sh * eh.e_shnum, (off_t)eh.e_shoff) == (ssize_t)(sizeof *sh * eh.e_shnum)) {
		etype = eh.e_type;
		for (k = 0; k < eh.e_shnum; k++)
			if (sh[k].sh_type == SHT_SYMTAB && sh[k].sh_link < eh.e_shnum) {
				Elf64_Shdr *st = &sh[sh[k].sh_link];
				const void *sy = elf_map(fd, sh[k].sh_offset, sh[k].sh_size), *ss = elf_map(fd, st->sh_offset, st->sh_size);
				if (sy && ss) {
					esyms = (const Elf64_Sym *)sy;
					nesyms = sh[k].sh_size / sizeof(Elf64_Sym);
					estrs = (const char *)ss;
					nestrs = st->sh_size;
					while (nestrs && estrs[nestrs - 1]) nestrs--; /* (names end before the table does: read-only, no 0 added) */
				}
				break;
			}
	}
	free(sh);
	close(fd);
}
/* the function of the program containing a (its load base: base), or 0 */
static const char *elf_sym(uintptr_t a, uintptr_t base, unsigned long long *off) {
	size_t k, best = (size_t)-1;
	unsigned long long v = (unsigned long long)(a - (etype == ET_DYN ? base : 0));
	elf_load();
	for (k = 0; k < nesyms; k++) {
		const Elf64_Sym *s = &esyms[k];
		if (ELF64_ST_TYPE(s->st_info) != STT_FUNC || !s->st_value || s->st_value > v || s->st_name >= nestrs) continue;
		if (best == (size_t)-1 || s->st_value > esyms[best].st_value) best = k;
	}
	if (best == (size_t)-1 || (esyms[best].st_size && v - esyms[best].st_value > esyms[best].st_size + 64)) return 0;
	*off = v - esyms[best].st_value;
	return estrs + esyms[best].st_name;
}
#endif
/* where a host address is: module + offset (symbol + offset) */
static void host_where(FILE *o, const char *what, uintptr_t a) {
	Dl_info di;
	memset(&di, 0, sizeof di);
	if (a && dladdr((void *)a, &di) && di.dli_fname) {
		const char *b = strrchr(di.dli_fname, '/');
		rprintf(o, "  %s %#llx  %s+%#llx", what, (unsigned long long)a, b ? b + 1 : di.dli_fname, (unsigned long long)(a - (uintptr_t)di.dli_fbase));
		if (di.dli_sname) rprintf(o, "  (%s+%#llx)", di.dli_sname, (unsigned long long)(a - (uintptr_t)di.dli_saddr));
#if defined(__linux__) && !defined(__ANDROID__)
		if (!di.dli_sname) {
			Dl_info me;
			unsigned long long off = 0;
			const char *nm;
			if (dladdr((void *)host_where, &me) && me.dli_fbase == di.dli_fbase && (nm = elf_sym(a, (uintptr_t)di.dli_fbase, &off)) != 0)
				rprintf(o, "  (%s+%#llx)", nm, off);
		}
#endif
		rprintf(o, "\n");
	} else rprintf(o, "  %s %#llx  (not in a loaded module)\n", what, (unsigned long long)a);
}
static int host_readable(uintptr_t a) { /* (8 bytes at a: mapped -- msync on its page, no fault) */
	long pg = sysconf(_SC_PAGESIZE);
	if (!a || (a & 7)) return 0;
	return msync((void *)(a & ~(uintptr_t)(pg - 1)), (size_t)pg, MS_ASYNC) == 0;
}
static void crash_report(FILE *o, int sig, siginfo_t *si, void *uc) {
	unsigned long long a = (unsigned long long)(uintptr_t)si->si_addr, b = (unsigned long long)(uintptr_t)xrc_mem;
	uintptr_t pc = 0, fp = 0, sp = 0, lr = 0;
	struct timeval now;
	char tn[64] = "";
	unsigned long long htid = 0;
	gettimeofday(&now, 0);
	rprintf(o, "\n======== WhiteRecomp crash ========\n");
	rprintf(o, "signal %d: %s; %s\n", sig, sig_name(sig), code_name(sig, si->si_code));
	if ((sig == SIGSEGV || sig == SIGBUS || sig == SIGILL || sig == SIGFPE || sig == SIGTRAP) && si->si_code != SI_USER
#ifdef __linux__
	    && si->si_code > 0
#endif
	) {
		if (a >= b && a < b + 0x100000000ull)
			rprintf(o, "address: guest %08x%s\n", (u32)(a - b),
			        (u32)(a - b) >= XRC_IMAGE_BASE && (u32)(a - b) < XRC_IMAGE_BASE + image_size ? " (inside the game's image: a write to read-only data?)" : "");
		else rprintf(o, "address: host %#llx\n", a);
	}
	rprintf(o, "%.1f s after start; pid %d\n", (now.tv_sec - crash_t0.tv_sec) + (now.tv_usec - crash_t0.tv_usec) / 1e6, (int)getpid());
#if defined(__APPLE__)
	pthread_threadid_np(0, &htid);
#elif defined(__linux__)
	htid = (unsigned long long)syscall(SYS_gettid);
#endif
#if !defined(__ANDROID__) && !defined(XRC_PS4) && !defined(__EMSCRIPTEN__) /* (PS4, the browser: no backtrace / thread names in their libc) */
	pthread_getname_np(pthread_self(), tn, sizeof tn);
#endif
	if (my_ts) rprintf(o, "thread: host %llu \"%s\"%s; guest thread %x\n", htid, tn, pthread_main_np_() ? " (the main thread)" : "", my_ts->tid);
	else rprintf(o, "thread: host %llu \"%s\"%s; not a guest thread (one of the runtime's or a library's)\n", htid, tn, pthread_main_np_() ? " (the main thread)" : "");
	if (xrc_cur_import) rprintf(o, "HLE import running last: %s\n", xrc_cur_import);
	if (xrc_last_open_path[0]) rprintf(o, "file opened last: %s\n", xrc_last_open_path);
	rprintf(o, "%llu guest calls dispatched\n", ncalls);
	/* host registers */
	if (uc) {
#if defined(__APPLE__) && defined(__aarch64__)
		ucontext_t *u = (ucontext_t *)uc;
		int k;
		pc = (uintptr_t)u->uc_mcontext->__ss.__pc; fp = (uintptr_t)u->uc_mcontext->__ss.__fp; sp = (uintptr_t)u->uc_mcontext->__ss.__sp; lr = (uintptr_t)u->uc_mcontext->__ss.__lr;
		rprintf(o, "host registers (arm64): pc %016llx lr %016llx sp %016llx fp %016llx cpsr %08x far %016llx esr %08x\n", (unsigned long long)pc,
		        (unsigned long long)lr, (unsigned long long)sp, (unsigned long long)fp, u->uc_mcontext->__ss.__cpsr, (unsigned long long)u->uc_mcontext->__es.__far,
		        u->uc_mcontext->__es.__esr);
		for (k = 0; k < 29; k++) rprintf(o, "  x%-2d %016llx%s", k, (unsigned long long)u->uc_mcontext->__ss.__x[k], k % 4 == 3 ? "\n" : "");
		rprintf(o, "\n");
#elif defined(__APPLE__) && defined(__x86_64__)
		ucontext_t *u = (ucontext_t *)uc;
		__typeof__(u->uc_mcontext->__ss) *s = &u->uc_mcontext->__ss;
		pc = (uintptr_t)s->__rip; fp = (uintptr_t)s->__rbp; sp = (uintptr_t)s->__rsp;
		rprintf(o, "host registers (x86-64): rip %016llx rsp %016llx rbp %016llx rflags %016llx\n  rax %016llx rbx %016llx rcx %016llx rdx %016llx\n"
		           "  rsi %016llx rdi %016llx r8  %016llx r9  %016llx\n  r10 %016llx r11 %016llx r12 %016llx r13 %016llx r14 %016llx r15 %016llx\n",
		        s->__rip, s->__rsp, s->__rbp, s->__rflags, s->__rax, s->__rbx, s->__rcx, s->__rdx, s->__rsi, s->__rdi, s->__r8, s->__r9, s->__r10, s->__r11,
		        s->__r12, s->__r13, s->__r14, s->__r15);
#elif defined(__linux__) && defined(__x86_64__)
		ucontext_t *u = (ucontext_t *)uc;
		greg_t *g = u->uc_mcontext.gregs;
		pc = (uintptr_t)g[REG_RIP]; fp = (uintptr_t)g[REG_RBP]; sp = (uintptr_t)g[REG_RSP];
		rprintf(o, "host registers (x86-64): rip %016llx rsp %016llx rbp %016llx eflags %016llx\n  rax %016llx rbx %016llx rcx %016llx rdx %016llx\n"
		           "  rsi %016llx rdi %016llx r8  %016llx r9  %016llx\n  r10 %016llx r11 %016llx r12 %016llx r13 %016llx r14 %016llx r15 %016llx\n",
		        (unsigned long long)g[REG_RIP], (unsigned long long)g[REG_RSP], (unsigned long long)g[REG_RBP], (unsigned long long)g[REG_EFL],
		        (unsigned long long)g[REG_RAX], (unsigned long long)g[REG_RBX], (unsigned long long)g[REG_RCX], (unsigned long long)g[REG_RDX],
		        (unsigned long long)g[REG_RSI], (unsigned long long)g[REG_RDI], (unsigned long long)g[REG_R8], (unsigned long long)g[REG_R9],
		        (unsigned long long)g[REG_R10], (unsigned long long)g[REG_R11], (unsigned long long)g[REG_R12], (unsigned long long)g[REG_R13],
		        (unsigned long long)g[REG_R14], (unsigned long long)g[REG_R15]);
#elif defined(__linux__) && defined(__aarch64__)
		ucontext_t *u = (ucontext_t *)uc;
		int k;
		pc = (uintptr_t)u->uc_mcontext.pc; fp = (uintptr_t)u->uc_mcontext.regs[29]; sp = (uintptr_t)u->uc_mcontext.sp; lr = (uintptr_t)u->uc_mcontext.regs[30];
		rprintf(o, "host registers (arm64): pc %016llx lr %016llx sp %016llx fp %016llx pstate %016llx fault %016llx\n", (unsigned long long)pc,
		        (unsigned long long)lr, (unsigned long long)sp, (unsigned long long)fp, (unsigned long long)u->uc_mcontext.pstate,
		        (unsigned long long)u->uc_mcontext.fault_address);
		for (k = 0; k < 29; k++) rprintf(o, "  x%-2d %016llx%s", k, (unsigned long long)u->uc_mcontext.regs[k], k % 4 == 3 ? "\n" : "");
		rprintf(o, "\n");
#endif
	}
	/* the host call stack: from the faulting frame (its frame-pointer chain) */
	rprintf(o, "host call stack (from the faulting frame):\n");
	if (pc) host_where(o, "#0 ", pc);
	if (lr) host_where(o, "lr ", lr);
	{
		int k;
		for (k = 1; k < 64 && fp && host_readable(fp) && host_readable(fp + 8); k++) {
			uintptr_t ret = ((uintptr_t *)fp)[1], next = ((uintptr_t *)fp)[0];
			char w[8];
			if (!ret) break;
			snprintf(w, sizeof w, "#%-2d", k);
			host_where(o, w, ret);
			if (next <= fp || next - fp > (64u << 20)) break; /* (the chain must go up the stack) */
			fp = next;
		}
	}
#if !defined(__ANDROID__) && !defined(XRC_PS4) && !defined(__EMSCRIPTEN__) /* (PS4, the browser: no backtrace / thread names in their libc) */
	{ /* ... and libc's unwinder (from this handler: the frames above the signal trampoline are the faulting thread's) */
		void *bt[128];
		int n = backtrace(bt, 128), k;
		rprintf(o, "host call stack (backtrace, from the handler):\n");
		for (k = 0; k < n; k++) {
			char w[8];
			snprintf(w, sizeof w, "#%-2d", k);
			host_where(o, w, (uintptr_t)bt[k]);
		}
	}
#endif
	/* the guest side */
	if (my_ts && my_ts->ctx) {
		XCtx *c = my_ts->ctx;
		rprintf(o, "guest registers (as of this thread's last call): eax %08x ecx %08x edx %08x ebx %08x esp %08x ebp %08x esi %08x edi %08x eip %08x\n", c->eax,
		        c->ecx, c->edx, c->ebx, c->esp, c->ebp, c->esi, c->edi, c->eip);
		if (c->esp && c->esp < 0xfffff000u) {
			int k;
			rprintf(o, "guest stack at esp:");
			for (k = 0; k < 16; k++) rprintf(o, "%s%08x", k % 8 ? " " : "\n  ", M32(c->esp + 4u * (u32)k));
			rprintf(o, "\n");
		}
	}
	xrc_stack_out = o;
	xrc_print_stack();
	{
		int t, n = __atomic_load_n(&nall, __ATOMIC_ACQUIRE);
		rprintf(o, "every guest thread (%d):\n", n);
		for (t = 0; t < n; t++) xrc_print_thread_stack(tstacks[t].tid);
	}
	xrc_stack_out = 0;
	rprintf(o, "======== end of the crash report ========\n");
	if (o == CRASH_OUT) crash_flush(); else (fflush)(o);
}
static void on_crash(int sig, siginfo_t *si, void *uc) {
	if ((sig == SIGSEGV || sig == SIGBUS) && watch_fault(si, uc)) return;
	if (__sync_lock_test_and_set(&crash_state, 1)) {
		if (pthread_equal(crash_thread, pthread_self())) { /* (a fault in the report itself: what it has so far, then the end) */
			static const char m[] = "\nxrc: crashed again while writing the crash report\n";
			crash_flush();
			if (write(2, m, sizeof m - 1) < 0) {}
			_exit(3);
		}
		for (;;) pause(); /* (another thread is reporting: it ends the process, or the alarm does) */
	}
	/* (a hang from here on -- a lock the fault left held: the audio library's, the unwinder's -- ends the process in
	 * 10 s, SIGALRM's default action; a second crasher waits for it in pause) */
	signal(SIGALRM, SIG_DFL);
	alarm(10);
	crash_thread = pthread_self();
	if (crash_path[0]) crash_fd = open(crash_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
	crash_report(CRASH_OUT, sig, si, uc); /* (to stderr and the file alike, as the buffer fills: crash_flush) */
	if (crash_fd >= 0) {
		close(crash_fd);
		crash_fd = -1;
		rprintf(CRASH_OUT, "xrc: the crash report is also in %s\n", crash_path);
		crash_flush();
	}
	xrc_audio_silence(); /* (after the report: it takes the audio library's locks) */
	(fflush)(stderr);
	xrc_log_flush(); /* (the copy to the terminal too) */
	signal(sig, SIG_DFL); /* (again, with the default action: the system's own crash report, the usual exit status) */
	{
		sigset_t s;
		sigemptyset(&s);
		sigaddset(&s, sig);
		pthread_sigmask(SIG_UNBLOCK, &s, 0);
	}
	{
		int sent = sig == SIGABRT || si->si_code == SI_USER;
#ifdef __linux__
		sent |= si->si_code <= 0; /* (kill, tkill, raise, sigqueue) */
#endif
		if (sent) raise(sig);
		else { alarm(0); return; }
	} /* (a fault: the instruction runs again and faults, now with the default action) */
	_exit(3);
}
/* each thread's own signal stack (the handler's room when the thread's stack has overflowed) */
static XRC_THREAD void *crash_altstack; /* (this thread's, from xrc_crash_thread_init: freed at its end) */
void xrc_crash_thread_init(void) {
	stack_t ss;
	if (xrc_getenv("XRC_NO_CRASH_HANDLER")) return;
	memset(&ss, 0, sizeof ss);
	ss.ss_size = 256u << 10;
	ss.ss_sp = malloc(ss.ss_size);
	if (ss.ss_sp && sigaltstack(&ss, 0) != 0) free(ss.ss_sp);
	else if (ss.ss_sp) crash_altstack = ss.ss_sp;
}
/* the thread is ending: its signal stack off and freed (a guest thread's; 256 KB each, Bink's per cutscene) */
void xrc_crash_thread_done(void) {
	stack_t ss, cur;
	if (!crash_altstack) return;
	if (sigaltstack(0, &cur) == 0 && cur.ss_sp == crash_altstack && !(cur.ss_flags & SS_DISABLE)) {
		memset(&ss, 0, sizeof ss);
		ss.ss_flags = SS_DISABLE;
		if (sigaltstack(&ss, 0) != 0) return; /* (still in use: kept) */
	}
	free(crash_altstack);
	crash_altstack = 0;
}
/* XRC_CRASH_TEST=SECS[:abort|:trap] (checking the report): a host thread faults (a write to address 8), aborts or traps SECS
 * seconds after the start */
static void *crash_test(void *a) {
	const char *e = (const char *)a, *k = strchr(e, ':');
	usleep((useconds_t)(atof(e) * 1e6));
	if (k && !strcmp(k, ":abort")) abort();
	if (k && !strcmp(k, ":trap")) __builtin_trap();
	*(volatile int *)(uintptr_t)8 = 1;
	return 0;
}
static void crash_install(void) {
	static const int sigs[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTRAP,
#ifdef SIGSYS
	                           SIGSYS,
#endif
	};
	struct sigaction sa;
	unsigned k;
	gettimeofday(&crash_t0, 0);
	if (xrc_getenv("XRC_NO_CRASH_HANDLER") && atoi(xrc_getenv("XRC_NO_CRASH_HANDLER"))) return;
#if defined(XRC_IOS)
	/* (iOS: in the app's Documents folder, beside the log -- the bundle is read-only) */
	snprintf(crash_path, sizeof crash_path - 16, "%s", xrc_getenv("XRC_APP_BASE") ? xrc_getenv("XRC_APP_BASE") : "");
#elif defined(__APPLE__)
	{
		char raw[4096];
		uint32_t sz = (uint32_t)sizeof raw;
		if (_NSGetExecutablePath(raw, &sz) == 0 && realpath(raw, crash_path)) {}
		else crash_path[0] = 0;
	}
#elif defined(XRC_PS4)
	/* (PS4: stderr goes nowhere one sees -- the report into the app's data folder, beside its log) */
	snprintf(crash_path, sizeof crash_path - 16, "%s/ff13", XRC_PS4_DATA);
#elif defined(__linux__) && !defined(__ANDROID__)
	{
		ssize_t n = readlink("/proc/self/exe", crash_path, sizeof crash_path - 16);
		crash_path[n > 0 ? n : 0] = 0;
	}
#endif
	if (crash_path[0] && strlen(crash_path) < sizeof crash_path - 16) {
		char *sl = strrchr(crash_path, '/'), *dot = strrchr(crash_path, '.');
		if (dot && (!sl || dot > sl) && strcmp(dot, ".AppImage")) *dot = 0;
		if (xrc_getenv("APPIMAGE") && *xrc_getenv("APPIMAGE") && strlen(xrc_getenv("APPIMAGE")) < sizeof crash_path - 16) { /* (beside the .AppImage, not in its read-only mount) */
			snprintf(crash_path, sizeof crash_path - 16, "%s", xrc_getenv("APPIMAGE"));
			if ((dot = strrchr(crash_path, '.')) != 0 && !strcmp(dot, ".AppImage")) *dot = 0;
		}
		strcat(crash_path, "-crash.txt");
	} else crash_path[0] = 0;
	/* (what the handler would otherwise allocate at its first use: the program's symbols, backtrace's unwinder) */
#if defined(__linux__) && !defined(__ANDROID__)
	elf_load();
#endif
#if !defined(__ANDROID__) && !defined(XRC_PS4) && !defined(__EMSCRIPTEN__) /* (PS4, the browser: no backtrace / thread names in their libc) */
	{
		void *bt[4];
		backtrace(bt, 4);
	}
#endif
	xrc_crash_thread_init();
	memset(&sa, 0, sizeof sa);
	sa.sa_sigaction = on_crash;
	sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
	sigemptyset(&sa.sa_mask);
	for (k = 0; k < sizeof sigs / sizeof sigs[0]; k++) {
		if (sigs[k] == SIGTRAP && xrc_getenv("XRC_WATCH")) continue; /* (XRC_WATCH's single steps) */
		sigaction(sigs[k], &sa, 0);
	}
	if (xrc_getenv("XRC_CRASH_TEST")) {
		pthread_t t;
		if (pthread_create(&t, 0, crash_test, (void *)xrc_getenv("XRC_CRASH_TEST")) == 0) pthread_detach(t);
	}
}
static void protect_image(void) {
	int k;
	if (xrc_getenv("XRC_NO_PROTECT") || xrc_guest_hugetlb) return; /* (huge pages: no 4 KB protection) */
#ifdef __EMSCRIPTEN__
	return; /* (the browser: wasm memory has no page protection) */
#endif
	{ /* (only whole host pages: on a host with 16 or 64 KB pages, e.g. ARM64, a read-only range's partial pages hold
	   * writable data too) */
		unsigned long long pg = (unsigned long long)sysconf(_SC_PAGESIZE);
		for (k = 0; k < nro; k++) {
			unsigned long long lo = ((unsigned long long)ro_lo[k] + pg - 1) & ~(pg - 1), hi = (unsigned long long)ro_hi[k] & ~(pg - 1);
			if (hi > lo) mprotect(xrc_mem + lo, hi - lo, PROT_READ);
		}
	}
	/* XRC_NO_TEXT: the first section (.text) unreadable: finds what still reads the original code bytes (the
	 * retail .text is encrypted; only the data sections come from the player's exe) */
	if (xrc_getenv("XRC_NO_TEXT") && nro) mprotect(xrc_mem + ro_lo[0], ro_hi[0] - ro_lo[0], PROT_NONE);
	watch_init(); /* (the faults themselves: on_crash, installed at the start) */
}
#else
/* Windows: a fault in our own code (or a stack overflow anywhere) is reported here, with the guest call stack: left
 * alone, the exception search through frames without unwind data ends in a fail-fast (0xc0000409 in ntdll, exit code 9
 * from WSL) that says nothing. Faults in a DLL go on to its own handlers (drivers catch some on purpose); one nobody
 * handles reaches the unhandled filter. The host address is an offset from the image base (`x86_64-w64-mingw32-nm`). */
/* the host side (2026-11-22): the registers, and -- after the guest side, so that a fault while walking a broken stack
 * (which ends the report: win_report) loses only this part -- the call stack unwound from the faulting frame by the x64
 * unwind data (.pdata: every Windows x64 function that calls has it; at the fault, a leaf's return address is at rsp),
 * each step's stack pointer and frame register checked to be on this thread's committed stack first; when that stops
 * short, a scan of the stack above rsp for return addresses (values right after a call instruction; some may be
 * stale). Each address: module + offset and the nearest symbol -- in the program its COFF symbol table, read from the
 * exe at the first crash (the loader maps none of it; the translated functions are xf_<guest address>), in a DLL the
 * nearest export before it */
static FILE *volatile win_report_file; /* (the crash file being written: flushed if the report itself faults) */
static char win_report_path[MAX_PATH + 16];
#ifndef XRC_NO_TOOLS /* (the host side: only with the Debug & Profile tools) */
static unsigned char *wsyms;
static char *wstrs;
static DWORD nwsyms, nwstrs;
static void *win_alloc(size_t n) { return VirtualAlloc(0, n ? n : 1, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE); } /* (not the C heap: the fault may be in it) */
static int win_read_at(HANDLE h, unsigned long long off, void *p, DWORD n) {
	LARGE_INTEGER li;
	DWORD got = 0;
	li.QuadPart = (LONGLONG)off;
	return SetFilePointerEx(h, li, 0, FILE_BEGIN) && ReadFile(h, p, n, &got, 0) && got == n;
}
static IMAGE_NT_HEADERS64 *win_nt(void *m) { return (IMAGE_NT_HEADERS64 *)((unsigned char *)m + ((IMAGE_DOS_HEADER *)m)->e_lfanew); }
static void win_syms_load(void) {
	static int done;
	IMAGE_NT_HEADERS64 *nt = win_nt(GetModuleHandleA(0));
	DWORD ptr = nt->FileHeader.PointerToSymbolTable, n = nt->FileHeader.NumberOfSymbols, ssz = 0;
	unsigned long long st;
	char p[MAX_PATH];
	HANDLE h;
	if (done++ || !ptr || !n || n > (64u << 20) / 18u) return;
	if (!GetModuleFileNameA(0, p, MAX_PATH)) return;
	h = CreateFileA(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0, OPEN_EXISTING, 0, 0);
	if (h == INVALID_HANDLE_VALUE) return;
	st = (unsigned long long)ptr + (unsigned long long)n * 18u; /* (the string table after the symbols: its size, then the names) */
	if ((wsyms = (unsigned char *)win_alloc((size_t)n * 18u)) != 0 && win_read_at(h, ptr, wsyms, n * 18u) && win_read_at(h, st, &ssz, 4) &&
	    ssz >= 4 && ssz < (256u << 20) && (wstrs = (char *)win_alloc((size_t)ssz + 1)) != 0 && win_read_at(h, st, wstrs, ssz)) {
		wstrs[ssz] = 0;
		nwsyms = n;
		nwstrs = ssz;
	}
	CloseHandle(h);
}
/* the program's function containing a (nb: room for a short name), or 0 */
static const char *win_exe_sym(uintptr_t a, char *nb, unsigned long long *off) {
	unsigned char *b = (unsigned char *)GetModuleHandleA(0);
	IMAGE_NT_HEADERS64 *nt = win_nt(b);
	IMAGE_SECTION_HEADER *sec = IMAGE_FIRST_SECTION(nt);
	int nsec = nt->FileHeader.NumberOfSections;
	DWORD rva = (DWORD)(a - (uintptr_t)b), best = 0, k, z, so;
	long long bi = -1;
	win_syms_load();
	for (k = 0; k < nwsyms; k += 1u + wsyms[(size_t)k * 18u + 17u]) { /* (18-byte records, each followed by its aux ones) */
		const unsigned char *s = wsyms + (size_t)k * 18u;
		short sn;
		WORD ty;
		DWORD v;
		memcpy(&v, s + 8, 4); memcpy(&sn, s + 12, 2); memcpy(&ty, s + 14, 2);
		if (sn <= 0 || sn > nsec || !(sec[sn - 1].Characteristics & (IMAGE_SCN_CNT_CODE | IMAGE_SCN_MEM_EXECUTE))) continue;
		if (s[16] != IMAGE_SYM_CLASS_EXTERNAL && !(s[16] == IMAGE_SYM_CLASS_STATIC && (ty & 0x30) == 0x20)) continue; /* (functions: no section or label symbols) */
		v += sec[sn - 1].VirtualAddress; /* (the value: from its section's start) */
		if (v > rva || (bi >= 0 && v <= best)) continue;
		best = v;
		bi = (long long)k;
	}
	if (bi < 0) return 0;
	*off = rva - best;
	memcpy(&z, wsyms + (size_t)bi * 18u, 4); memcpy(&so, wsyms + (size_t)bi * 18u + 4, 4);
	if (!z) return so < nwstrs ? wstrs + so : 0; /* (a long name: in the string table) */
	memcpy(nb, wsyms + (size_t)bi * 18u, 8);
	nb[8] = 0;
	return nb;
}
/* in a DLL: its nearest export at or before a, or 0 */
static const char *win_export_sym(HMODULE m, uintptr_t a, unsigned long long *off) {
	unsigned char *b = (unsigned char *)m;
	IMAGE_DATA_DIRECTORY *dd = &win_nt(b)->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
	IMAGE_EXPORT_DIRECTORY *ed;
	DWORD *fn, *nm, rva = (DWORD)(a - (uintptr_t)b), best = 0, k;
	WORD *ord;
	const char *bn = 0;
	if (!dd->VirtualAddress || !dd->Size) return 0;
	ed = (IMAGE_EXPORT_DIRECTORY *)(b + dd->VirtualAddress);
	fn = (DWORD *)(b + ed->AddressOfFunctions); nm = (DWORD *)(b + ed->AddressOfNames); ord = (WORD *)(b + ed->AddressOfNameOrdinals);
	for (k = 0; k < ed->NumberOfNames; k++) {
		DWORD f;
		if (ord[k] >= ed->NumberOfFunctions) continue;
		f = fn[ord[k]];
		if (f >= dd->VirtualAddress && f < dd->VirtualAddress + dd->Size) continue; /* (a forwarder) */
		if (f <= rva && f >= best) { best = f; bn = (const char *)(b + nm[k]); }
	}
	if (bn) *off = rva - best;
	return bn;
}
/* where a host address is: module + offset (symbol + offset) */
static void win_where(FILE *o, const char *what, uintptr_t a) {
	HMODULE m = 0, me = GetModuleHandleA(0);
	char mn[MAX_PATH], nb[9];
	const char *s, *bn;
	unsigned long long off = 0;
	if (a && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)a, &m) && m &&
	    GetModuleFileNameA(m, mn, sizeof mn)) {
		bn = strrchr(mn, '\\');
		bn = bn ? bn + 1 : mn;
		(fprintf)(o, "  %s %#llx  %s+%#llx", what, (unsigned long long)a, bn, (unsigned long long)(a - (uintptr_t)m));
		if ((s = m == me ? win_exe_sym(a, nb, &off) : win_export_sym(m, a, &off)) != 0)
			(fprintf)(o, m == me ? "  (%s+%#llx)" : "  (after the export %s: +%#llx)", s, off);
		(fprintf)(o, "\n");
	} else (fprintf)(o, "  %s %#llx  (not in a loaded module)\n", what, (unsigned long long)a);
}
/* 8 bytes at a: on this thread's stack (lo..hi) and committed */
static int win_on_stack(uintptr_t a, uintptr_t lo, uintptr_t hi) {
	MEMORY_BASIC_INFORMATION mi;
	return a >= lo && a + 8 <= hi && !(a & 7) && VirtualQuery((void *)a, &mi, sizeof mi) && mi.State == MEM_COMMIT &&
	       !(mi.Protect & (PAGE_GUARD | PAGE_NOACCESS));
}
/* v: right after a call instruction (e8 rel32, or ff /2 with its operand) in executable memory */
static int win_after_call(uintptr_t v) {
	MEMORY_BASIC_INFORMATION mi;
	const unsigned char *p = (const unsigned char *)v;
	if (v < 0x10000 || !VirtualQuery((void *)(v - 7), &mi, sizeof mi) || mi.State != MEM_COMMIT || (mi.Protect & PAGE_GUARD) ||
	    !(mi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) ||
	    (uintptr_t)mi.BaseAddress + mi.RegionSize < v)
		return 0;
	if (p[-5] == 0xe8) return 1;
	{
		int k;
		for (k = 2; k <= 7; k++)
			if (p[-k] == 0xff && (p[1 - k] & 0x38) == 0x10) return 1;
	}
	return 0;
}
static void win_host_stack(FILE *o, const CONTEXT *ctx) {
	NT_TIB *tib = (NT_TIB *)NtCurrentTeb();
	MEMORY_BASIC_INFORMATION mi;
	uintptr_t lo, hi = (uintptr_t)tib->StackBase;
	CONTEXT cx = *ctx;
	const char *why = 0;
	int k;
	/* (the stack's low end: its whole reservation -- a stack overflow's rsp is below the old StackLimit) */
	lo = VirtualQuery((void *)(uintptr_t)ctx->Rsp, &mi, sizeof mi) ? (uintptr_t)mi.AllocationBase : (uintptr_t)tib->StackLimit;
	(fprintf)(o, "host call stack (unwound from the faulting frame; this thread's stack %#llx..%#llx):\n", (unsigned long long)lo, (unsigned long long)hi);
	for (k = 0;; k++) {
		DWORD64 ib = 0, est = 0;
		PVOID hd = 0;
		PRUNTIME_FUNCTION f;
		uintptr_t sp = (uintptr_t)cx.Rsp;
		char w[8];
		if (!cx.Rip) break; /* (past the thread's first frame: the whole stack) */
		if (k == 64) { why = "64 frames shown"; break; }
		snprintf(w, sizeof w, "#%-2d", k);
		win_where(o, w, (uintptr_t)cx.Rip);
		if (!win_on_stack(sp, lo, hi)) { why = "rsp is off this thread's stack"; break; }
		f = RtlLookupFunctionEntry(cx.Rip, &ib, 0);
		if (!f) {
			if (k) { why = "a return address without unwind data"; break; }
			cx.Rip = *(const DWORD64 *)sp; /* (the faulting function a leaf, or a call to a bad address: the return address at rsp) */
			cx.Rsp = sp + 8;
			continue;
		}
		if (!(f->UnwindData & 1)) { /* (its frame register, if any: the unwind reads the saved registers from it) */
			BYTE fr = ((const BYTE *)(uintptr_t)(ib + f->UnwindData))[3] & 15;
			if (fr && !win_on_stack((uintptr_t)(&cx.Rax)[fr], lo, hi)) { why = "its frame register is off this thread's stack"; break; }
		}
		RtlVirtualUnwind(UNW_FLAG_NHANDLER, ib, cx.Rip, f, &cx, &hd, &est, 0);
		if ((uintptr_t)cx.Rsp <= sp) { why = "the stack pointer did not go up"; break; }
	}
	if (why) {
		uintptr_t a = (uintptr_t)ctx->Rsp, top;
		int n = 0;
		(fprintf)(o, "  (the unwind stopped: %s)\nhost stack scan (return addresses above the faulting rsp; some may be stale):\n", why);
		if (a < lo) a = lo;
		a = (a + 7) & ~(uintptr_t)7;
		top = hi - a > (256u << 10) ? a + (256u << 10) : hi;
		for (; a + 8 <= top && n < 48; a += 8) {
			uintptr_t v;
			HMODULE m = 0;
			char w[32];
			if ((a & 0xfff) == 0 && !win_on_stack(a, lo, hi)) break;
			v = *(const uintptr_t *)a;
			if (!win_after_call(v) ||
			    !GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)v, &m) || !m)
				continue;
			snprintf(w, sizeof w, "rsp+%#llx", (unsigned long long)(a - (uintptr_t)ctx->Rsp));
			win_where(o, w, v);
			n++;
		}
	}
}
#endif
static void win_report_to(FILE *o, EXCEPTION_POINTERS *ep, const char *how) {
	EXCEPTION_RECORD *r = ep->ExceptionRecord;
	uintptr_t base = (uintptr_t)GetModuleHandleA(0), ip = (uintptr_t)r->ExceptionAddress;
	unsigned long long a = r->NumberParameters >= 2 ? (unsigned long long)r->ExceptionInformation[1] : 0, b = (unsigned long long)(uintptr_t)xrc_mem;
	(fprintf)(o, "\nxrc: host exception %08lx (%s) at ", (unsigned long)r->ExceptionCode, how);
	if (ip >= base && ip < base + 0x10000000u) (fprintf)(o, "image offset %llx", (unsigned long long)(ip - base));
	else (fprintf)(o, "%p (outside the image)", (void *)ip);
	if (r->ExceptionCode == 0xc0000005u) {
		if (a >= b && a < b + 0x100000000ull) (fprintf)(o, ", %s guest address %08x", r->ExceptionInformation[0] ? "writing" : "reading", (u32)(a - b));
		else (fprintf)(o, ", %s host address %llx", r->ExceptionInformation[0] ? "writing" : "reading", a);
	}
	(fprintf)(o, "; host thread %lu\n", (unsigned long)GetCurrentThreadId());
#ifndef XRC_NO_TOOLS
	{
		const CONTEXT *x = ep->ContextRecord;
		(fprintf)(o, "host registers (x86-64): rip %016llx rsp %016llx rbp %016llx eflags %08lx\n  rax %016llx rbx %016llx rcx %016llx rdx %016llx\n"
		           "  rsi %016llx rdi %016llx r8  %016llx r9  %016llx\n  r10 %016llx r11 %016llx r12 %016llx r13 %016llx r14 %016llx r15 %016llx\n",
		        x->Rip, x->Rsp, x->Rbp, (unsigned long)x->EFlags, x->Rax, x->Rbx, x->Rcx, x->Rdx, x->Rsi, x->Rdi, x->R8, x->R9, x->R10, x->R11, x->R12, x->R13,
		        x->R14, x->R15);
	}
#endif
	xrc_stack_out = o;
	xrc_print_stack();
	{
		int t;
		(fprintf)(o, "every guest thread (%d):\n", nall);
		for (t = 0; t < nall; t++) xrc_print_thread_stack(tstacks[t].tid);
	}
	xrc_stack_out = 0;
	(fflush)(o);
#ifndef XRC_NO_TOOLS
	win_host_stack(o, ep->ContextRecord);
#endif
	(fprintf)(o, "(the end of the crash report)\n");
	(fflush)(o);
}
/* the report on stderr and in <exe>-crash.txt beside the program (the latest crash: a build without the tools has no console) */
static volatile DWORD win_reporting; /* (the host thread writing the crash report; 0: none) */
static void win_report(EXCEPTION_POINTERS *ep, const char *how) {
	static volatile LONG once;
	char p[MAX_PATH + 16], *dot;
	DWORD n;
	FILE *f;
	if (InterlockedExchange(&once, 1)) {
		if (win_reporting == GetCurrentThreadId()) { /* (a fault in the report itself: what is written stays) */
			(fprintf)(stderr, "\nxrc: crashed again while writing the crash report (%s)%s%s\n", how, win_report_file ? "; what was written is in " : "",
			          win_report_file ? win_report_path : "");
			if (win_report_file) {
				(fprintf)(win_report_file, "\nxrc: crashed again while writing the crash report (%s)\n", how);
				(fflush)(win_report_file);
			}
			(fflush)(stderr); xrc_log_flush(); TerminateProcess(GetCurrentProcess(), 3);
		}
		for (;;) Sleep(INFINITE);
	}
	win_reporting = GetCurrentThreadId();
	/* (the file first: a fault in the report itself -- walking a broken stack -- then leaves it with what was written) */
	n = GetModuleFileNameA(0, p, MAX_PATH);
	p[n > 0 && n < MAX_PATH ? n : 0] = 0;
	if (p[0]) {
		if ((dot = strrchr(p, '.')) != 0) *dot = 0;
		strcat(p, "-crash.txt");
		memcpy(win_report_path, p, sizeof win_report_path);
		if ((f = fopen(p, "w")) != 0) { win_report_file = f; win_report_to(f, ep, how); win_report_file = 0; fclose(f); }
		else p[0] = 0;
	}
	win_report_to(stderr, ep, how);
	if (p[0]) (fprintf)(stderr, "xrc: the crash report is also in %s\n", p);
	(fflush)(stderr); xrc_log_flush(); TerminateProcess(GetCurrentProcess(), 3);
}
static LONG WINAPI win_vectored(EXCEPTION_POINTERS *ep) {
	DWORD k = ep->ExceptionRecord->ExceptionCode;
	uintptr_t base = (uintptr_t)GetModuleHandleA(0), ip = (uintptr_t)ep->ExceptionRecord->ExceptionAddress;
	if (k == 0xc00000fdu) win_report(ep, "stack overflow");
	if (k != 0x406d1388u /* a thread's name */ && k != 0x40010006u && k != 0x4001000au /* debug output */) {
		/* a fault in a DLL: said (once per address) before its own handlers get it -- if none does, the search ends in
		 * a fail-fast without a word */
		static uintptr_t seen[32];
		static int nseen;
		int s_, dup = 0;
		for (s_ = 0; s_ < nseen; s_++) dup |= seen[s_] == ip;
		if (win_reporting == GetCurrentThreadId()) dup = 1; /* (in the crash report: win_report says it) */
		if (!dup && nseen < 32) {
			HMODULE m = 0;
			char mn[MAX_PATH] = "?";
			seen[nseen++] = ip;
			if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)ip, &m))
				GetModuleFileNameA(m, mn, sizeof mn);
			fprintf(stderr, "xrc: first-chance exception %08lx at %s+%llx (host thread %lu)", (unsigned long)k, mn,
			        (unsigned long long)(ip - (uintptr_t)m), (unsigned long)GetCurrentThreadId());
			if (k == 0xc0000005u && ep->ExceptionRecord->NumberParameters >= 2)
				fprintf(stderr, ", %s %llx", ep->ExceptionRecord->ExceptionInformation[0] ? "writing" : "reading",
				        (unsigned long long)ep->ExceptionRecord->ExceptionInformation[1]);
			fprintf(stderr, "\n");
			xrc_print_stack();
		}
	}
	if ((k == 0xc0000005u || k == 0xc000001du || k == 0xc0000094u || k == 0xc0000096u || k == 0xc0000095u) && ip >= base && ip < base + 0x10000000u)
		win_report(ep, "in our code");
	return EXCEPTION_CONTINUE_SEARCH;
}
static LONG WINAPI win_unhandled(EXCEPTION_POINTERS *ep) { win_report(ep, "unhandled"); return EXCEPTION_EXECUTE_HANDLER; }
/* XRC_CRASH_TEST=SECS[:abort|:trap] (checking the report, as on Linux/macOS): a host thread faults (a write to address
 * 8), aborts or traps SECS seconds after the handlers are in. (:abort: the C runtime may end the process with a
 * fail-fast, which no handler sees -- then no report) */
#ifndef XRC_NO_TOOLS
static DWORD WINAPI crash_test(void *a) {
	const char *e = (const char *)a, *k = strchr(e, ':');
	Sleep((DWORD)(atof(e) * 1000.0));
	if (k && !strcmp(k, ":abort")) abort();
	if (k && !strcmp(k, ":trap")) __builtin_trap();
	*(volatile int *)(uintptr_t)8 = 1;
	return 0;
}
#endif
/* the handlers: in main as soon as the log is open (2026-12-16, WhiteRecomp #71: a Windows on ARM player's game ended
 * after its first log lines without a word -- a fault while the exe was loaded or the main thread set up, before
 * protect_image, had no handler and so no report) */
static void win_handlers(void) {
	ULONG guarantee = 64u << 10;
	if (!xrc_getenv("XRC_NO_VEH")) AddVectoredExceptionHandler(1, win_vectored); /* XRC_NO_VEH: none (to compare) */
	SetUnhandledExceptionFilter(win_unhandled);
	SetThreadStackGuarantee(&guarantee); /* (room to report a stack overflow of the main thread) */
}
static void protect_image(void) {
#ifndef XRC_NO_TOOLS
	if (xrc_getenv("XRC_CRASH_TEST")) {
		HANDLE t = CreateThread(0, 0, crash_test, (void *)xrc_getenv("XRC_CRASH_TEST"), 0, 0);
		if (t) CloseHandle(t);
	}
#endif
}
#endif
/* xrc_fatal's report in <exe>-crash.txt as well (a stop on purpose -- a check that failed -- is no fault: without this a
 * player had only the log): the message, the registers, every guest thread's call stack */
static void fatal_report(const char *msg, XCtx *c) {
	char p[4096];
	FILE *f;
	int t;
#ifdef _WIN32
	char *dot;
	DWORD n = GetModuleFileNameA(0, p, MAX_PATH);
	p[n > 0 && n < MAX_PATH ? n : 0] = 0;
	if (!p[0]) return;
	if ((dot = strrchr(p, '.')) != 0) *dot = 0;
	strcat(p, "-crash.txt");
#else
	if (!crash_path[0]) return;
	snprintf(p, sizeof p, "%s", crash_path);
#endif
	if (!(f = fopen(p, "w"))) return;
	(fprintf)(f, "xrc: the game stopped: %s\n", msg);
	if (c)
		(fprintf)(f, "  eax %08x ecx %08x edx %08x ebx %08x esp %08x ebp %08x esi %08x edi %08x\n", c->eax, c->ecx, c->edx, c->ebx, c->esp,
		          c->ebp, c->esi, c->edi);
	xrc_stack_out = f;
	xrc_print_stack();
	(fprintf)(f, "every guest thread (%d):\n", nall);
	for (t = 0; t < nall; t++) xrc_print_thread_stack(tstacks[t].tid);
	xrc_stack_out = 0;
	(fprintf)(f, "(the end of the crash report)\n");
	fclose(f);
	(fprintf)(stderr, "xrc: the crash report is also in %s\n", p);
}
/* a dword of the image's read-only data changed by the runtime (a game option: the camera's aspect, xrc_widescreen):
 * the host page opened for the write and closed again if protect_image had protected it */
void xrc_write_image32(u32 a, u32 v) {
#if !defined(_WIN32) && !defined(__EMSCRIPTEN__) /* (the browser: no page protection -- mprotect only warns there) */
	unsigned long long pg = (unsigned long long)sysconf(_SC_PAGESIZE), p = (unsigned long long)a & ~(pg - 1);
	int k, was = 0;
	if (!xrc_getenv("XRC_NO_PROTECT") && !xrc_guest_hugetlb)
		for (k = 0; k < nro; k++) {
			unsigned long long lo = ((unsigned long long)ro_lo[k] + pg - 1) & ~(pg - 1), hi = (unsigned long long)ro_hi[k] & ~(pg - 1);
			if (p >= lo && p + pg <= hi) was = 1;
		}
	if (was) mprotect(xrc_mem + p, pg, PROT_READ | PROT_WRITE);
	M32(a) = v;
	if (was) mprotect(xrc_mem + p, pg, PROT_READ);
#else
	M32(a) = v;
#endif
}
/* Other editions of the same build of FINAL FANTASY XIII, which the translation runs as they are: their data sections
 * hashed as xrc_data_hash is (xrc_hash_ranges). The region-locked Asian one (Steam) has the same PDB GUID and link
 * time, the same sections; its .text and SteamStub .bind differ only by its encryption, its data by one 16-byte
 * edition key (02622d40: the second of the three keys 00e923b0 compares it with, the NA / Europe one the third) --
 * which the game reads itself. (Hashes: tools/ff13_fingerprint, or XRC_ANY_EXE=1 and this check's message.) */
static const struct { unsigned long long hash; const char *name; } xrc_other_editions[] = {
	{0x9727f06b4c294964ull, "the Asian edition of the game (its edition key: the same code)"},
};
static int load_exe(const char *path) {
	FILE *f = fopen(path, "rb");
	u8 *d;
	long n;
	u32 pe, opt, nsec, sec, k, tlsdir;
	if (!f) { xrc_log("xrc: cannot open %s\n", path); return 0; }
	fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
	d = n >= 0x400 && n < (256l << 20) ? (u8 *)malloc((size_t)n) : 0;
	if (!d || fread(d, 1, (size_t)n, f) != (size_t)n) { xrc_log("xrc: cannot read %s (%ld bytes)\n", path, n); fclose(f); free(d); return 0; }
	fclose(f);
#define R16(o) ((u32)d[o] | (u32)d[(o) + 1] << 8)
#define R32(o) (R16(o) | R16((o) + 2) << 16)
	pe = R32(0x3c);
	/* (every offset below is the file's: a damaged one -- cut short by a full disk, a failed download -- is said to be so) */
	if (pe > (u32)n - 0x200u || R32(pe) != 0x4550 || pe + 24u + R16(pe + 20) + 40u * R16(pe + 6) > (u32)n) { xrc_log("xrc: %s is not a PE file, or damaged\n", path); free(d); return 0; }
	nsec = R16(pe + 6);
	opt = pe + 24;
	if (R32(opt + 28) != XRC_IMAGE_BASE) { xrc_log("xrc: unexpected image base %08x\n", R32(opt + 28)); free(d); return 0; }
	entry_point = XRC_IMAGE_BASE + R32(opt + 16);
	image_size = R32(opt + 56);
	if (xrc_guest_2gb && XRC_IMAGE_BASE + image_size > XRC_STACK_LO) { xrc_log("xrc: the image (%u MB) reaches the 2 GB layout's stack\n", image_size >> 20); free(d); return 0; }
	if (image_size > 0x08000000u || R32(opt + 60) > (u32)n) { xrc_log("xrc: %s is damaged (an image of %u MB)\n", path, image_size >> 20); free(d); return 0; }
	memcpy(xrc_mem + XRC_IMAGE_BASE, d, R32(opt + 60)); /* headers */
	sec = opt + R16(pe + 20);
	for (k = 0; k < nsec; k++, sec += 40) {
		u32 va = R32(sec + 12), rawsz = R32(sec + 16), raw = R32(sec + 20), vsz = R32(sec + 8);
		u32 sz = rawsz < vsz || vsz == 0 ? rawsz : vsz;
		if (va > image_size || sz > image_size - va) { xrc_log("xrc: %s is damaged (section %u)\n", path, k); free(d); return 0; }
		if ((unsigned long long)raw + sz > (unsigned long long)n) sz = (u32)n > raw ? (u32)n - raw : 0;
		memcpy(xrc_mem + XRC_IMAGE_BASE + va, d + raw, sz); /* (the rest of the section stays zero) */
		if (!(R32(sec + 36) & 0x80000000u) && nro < 16) { /* not IMAGE_SCN_MEM_WRITE: read-only once loaded */
			ro_lo[nro] = XRC_IMAGE_BASE + va;
			ro_hi[nro] = XRC_IMAGE_BASE + va + (((vsz ? vsz : rawsz) + 0xfffu) & ~0xfffu);
			nro++;
		}
	}
	/* .text: none of it is used (it is all translated, its switch tables too; the retail copy's is encrypted anyway):
	 * zero, so a read of it is a plain 0 (XRC_NO_TEXT: a fault, to find one). The entry point from the dispatch table
	 * (the retail one is in SteamStub's .bind) */
	sec = opt + R16(pe + 20);
	for (k = 0; k < nsec; k++, sec += 40)
		if (R32(sec + 36) & 0x20000000u /* CODE */) memset(xrc_mem + XRC_IMAGE_BASE + R32(sec + 12), 0, R32(sec + 8) ? R32(sec + 8) : R32(sec + 16));
	entry_point = xrc_entry;
	free(d);
#undef R16
#undef R32
	/* the same game: every other section as translated -- or another edition of the same build (xrc_other_editions) */
	{
		unsigned long long h = 0xcbf29ce484222325ull;
		u32 i;
		int known = 0;
		for (k = 0; k < xrc_nhash_ranges; k++)
			for (i = 0; i < xrc_hash_ranges[k].len; i++) h = (h ^ xrc_mem[xrc_hash_ranges[k].addr + i]) * 0x100000001b3ull;
		for (k = 0; k < sizeof xrc_other_editions / sizeof xrc_other_editions[0]; k++)
			if (h == xrc_other_editions[k].hash) { known = 1; fprintf(stderr, "xrc: %s: %s\n", path, xrc_other_editions[k].name); }
		if (h != xrc_data_hash && !known && !xrc_getenv("XRC_ANY_EXE")) {
			xrc_log("xrc: %s is not the version of FINAL FANTASY XIII this was translated from (data hash %016llx, expected %016llx)\n", path, h, xrc_data_hash);
			return 0;
		}
	}
	/* the ultrawide patches' values (xrc_widescreen, hle_d3d9.c; past .data's virtual size, zeros): their 16:9 defaults,
	 * the constants the patched instructions read before (16/9, 2.0, 1280.0, 1.0) */
	M32(0x02871f08u) = 0x3fe38e39u; M32(0x02871f0cu) = 0x40000000u; M32(0x02871f10u) = 0x44a00000u; M32(0x02871f14u) = 0x3f800000u;
	M32(0x02871f34u) = 0x44340000u; /* UW_CANH 720.0 */
	{ /* XRC_MINIMAP_CIRCLE=1 (the launcher's Minimap Shape: Circle): UW_MM, the minimap camera's aspect factor (ultrawide.s
	   * c_a0548d, at every aspect), sqrt 2 -- the minimap narrowed by 1 / sqrt 2 = cos 45: its 45-degree tilt's oval
	   * (00a05290: 248 x 175) a circle (xrc_widescreen sets it again for its aspects) */
		xrc_minimap_apply();
	}
	/* imports: every IAT slot gets a fake address that dispatches to the HLE registry */
	{
		u32 hdr = XRC_IMAGE_BASE + pe, o = hdr + 24;
		u32 irva = M32(o + 104), desc;
		unsigned count = 0;
		for (desc = XRC_IMAGE_BASE + irva; irva && M32(desc + 12); desc += 20)
			for (k = M32(desc) ? M32(desc) : M32(desc + 16); M32(XRC_IMAGE_BASE + k); k += 4) count++;
		(void)count;
		for (desc = XRC_IMAGE_BASE + irva; irva && M32(desc + 12); desc += 20) {
			const char *dll = (const char *)xrc_mem + XRC_IMAGE_BASE + M32(desc + 12);
			u32 look = XRC_IMAGE_BASE + (M32(desc) ? M32(desc) : M32(desc + 16));
			u32 iat = XRC_IMAGE_BASE + M32(desc + 16);
			for (; M32(look); look += 4, iat += 4) {
				u32 t = M32(look);
				char nm[96];
				if (t & 0x80000000u)
					snprintf(nm, sizeof nm, "#%u", t & 0xffffu);
				else
					snprintf(nm, sizeof nm, "%s", (const char *)xrc_mem + XRC_IMAGE_BASE + t + 2);
				M32(iat) = add_import(dll, nm, hle_find(dll, nm));
			}
		}
		/* static TLS (__declspec(thread)): one block for the main thread, index 0 */
		tlsdir = M32(o + 96 + 9 * 8);
		if (tlsdir) {
			u32 t = XRC_IMAGE_BASE + tlsdir, lo = M32(t), hi = M32(t + 4), idx = M32(t + 8);
			if (hi > lo) memcpy(xrc_mem + XRC_TLS_BLOCK, xrc_mem + lo, hi - lo);
			xrc_tls_lo = lo; xrc_tls_hi = hi; xrc_tls_zfill = M32(t + 16);
			if (idx) M32(idx) = 0;
		}
	}
	return 1;
}

u32 xrc_tls_lo, xrc_tls_hi, xrc_tls_zfill;
static void setup_thread(void) {
	u32 t = XRC_TEB;
	M32(t + 0x00) = 0xffffffffu;                    /* SEH chain end */
	M32(t + 0x04) = XRC_STACK_LO + XRC_STACK_SIZE;  /* stack base */
	M32(t + 0x08) = XRC_STACK_LO;                   /* stack limit */
	M32(t + 0x18) = t;                              /* self */
	M32(t + 0x20) = 0x1000;                         /* process id */
	M32(t + 0x24) = 0x1004;                         /* thread id */
	M32(t + 0x2c) = t + 0x800;                      /* ThreadLocalStoragePointer -> [TLS block of module 0] */
	M32(t + 0x800) = XRC_TLS_BLOCK;
	M32(t + 0x30) = XRC_PEB;
	M32(XRC_PEB + 0x08) = XRC_IMAGE_BASE;           /* ImageBaseAddress */
	M32(XRC_PEB + 0x18) = XRC_PROCESS_HEAP;         /* ProcessHeap (a handle value; HeapAlloc is HLE) */
}

/* ------------------------------------------------------------------------------------------------ dispatch */

/* the hand-written replacements; they take precedence over translations (build_htab enters them last) */
static const XrcManual **manual;
static unsigned nmanual, cmanual;
XFn xrc_translation_of(u32 addr) {
	unsigned k;
	for (k = 0; k < xrc_nfns; k++) if (xrc_fns[k].addr == addr) return xrc_fns[k].fn;
	xrc_fatal(0, "no translation of %08x", addr);
	return 0;
}
static void add_manual(const XrcManual *t, unsigned n) {
	unsigned i;
	for (i = 0; i < n; i++) {
		if (!t[i].fn) continue;
		if (nmanual == cmanual) {
			cmanual = cmanual ? 2 * cmanual : 256;
			manual = (const XrcManual **)realloc((void *)manual, cmanual * sizeof *manual);
		}
		manual[nmanual++] = &t[i];
	}
}
void xrc_add_manual(const XrcManual *t, unsigned n) { add_manual(t, n); }
/* translated functions of a DLL loaded beside the exe (bink2w32.dll: xrc_bink_dll.c), entered with the exe's */
static const XrcFn *extra_fns;
static unsigned n_extra_fns;
void xrc_add_fns(const XrcFn *f, unsigned n) { extra_fns = f; n_extra_fns = n; }
/* the byte-matched functions (ff xrcmatch: the old project's matched source as C), in place of their translations.
 * XRC_NO_MATCH=1: none of them; XRC_MATCH_LO / XRC_MATCH_HI (hex): only those in [lo, hi) (bisecting) */
static void add_matched(void) {
	static XrcManual *sel;
	u32 lo = xrc_getenv("XRC_MATCH_LO") ? (u32)strtoul(xrc_getenv("XRC_MATCH_LO"), 0, 16) : 0;
	u32 hi = xrc_getenv("XRC_MATCH_HI") ? (u32)strtoul(xrc_getenv("XRC_MATCH_HI"), 0, 16) : 0xffffffffu;
	unsigned k, n = 0;
	if (xrc_getenv("XRC_NO_MATCH")) return;
	sel = (XrcManual *)calloc(xrc_manual_match_n + 1, sizeof *sel);
	for (k = 0; k < xrc_manual_match_n; k++)
		if (xrc_manual_match[k].addr >= lo && xrc_manual_match[k].addr < hi) sel[n++] = xrc_manual_match[k];
	add_manual(sel, n);
	if (n) fprintf(stderr, "xrc: %u byte-matched functions in place of their translations\n", n);
}

/* every function by guest address, for xrc_dispatch: open addressing (linear probing, at most half full), the
 * hand-written versions entered last so they replace the translations */
typedef struct { u32 addr, di; XFn fn; } HEnt; /* (di: its xrc_fns index + 1 while its function is that table's own) */
static HEnt *htab;
static u32 hmask;
static inline u32 hhash(u32 a) { return (a * 0x9e3779b1u) >> 7; }
static void hput(u32 a, XFn f) {
	u32 i = hhash(a) & hmask;
	while (htab[i].addr && htab[i].addr != a) i = (i + 1) & hmask;
	htab[i].addr = a;
	htab[i].fn = f;
	htab[i].di = 0;
}
static void build_htab(void) {
	unsigned n = 1024, k;
	while (n < 2u * (xrc_nfns + n_extra_fns + nmanual)) n <<= 1;
	htab = (HEnt *)calloc(n, sizeof *htab);
	hmask = n - 1;
	for (k = 0; k < xrc_nfns; k++) hput(xrc_fns[k].addr, xrc_fns[k].fn);
	if (xrc_dfn_tab) for (k = 0; k < xrc_nfns; k++) {
		u32 i = hhash(xrc_fns[k].addr) & hmask;
		while (htab[i].addr != xrc_fns[k].addr) i = (i + 1) & hmask;
		htab[i].di = k + 1;
	}
	for (k = 0; k < n_extra_fns; k++) hput(extra_fns[k].addr, extra_fns[k].fn);
	for (k = 0; k < nmanual; k++) hput(manual[k]->addr, manual[k]->fn);
}
static inline XFn hfind(u32 a) {
	u32 i = hhash(a) & hmask;
	for (;;) {
		if (htab[i].addr == a) return htab[i].fn;
		if (!htab[i].addr) return 0;
		i = (i + 1) & hmask;
	}
}
/* hfind behind a small direct-mapped cache (16 KB): an inline-cache miss at a site with many targets (a dispatcher, a
 * virtual call over many classes) looked its target up in htab -- megabytes, every entry on its own cache line and
 * page: 78% of xrc_dispatch_ic's time was that one load (LR battle, 12-06). htab never changes after build_htab; the
 * callers run guest code (the GIL held), so the two fields are never torn */
#define HOT_BITS 10
static HEnt hot_ents[1u << HOT_BITS];
static inline XFn hfind_hot(u32 a) {
	HEnt *h = &hot_ents[(a * 0x9e3779b1u) >> (32 - HOT_BITS)];
	XFn f;
	if (h->addr == a && a) return h->fn;
	f = hfind(a);
	if (f) { h->addr = a; h->fn = f; }
	return f;
}

const char *xrc_cur_import; /* the name of the import being run (generic COM method handlers) */
XrcHle xrc_cur_body;        /* its HLE function (for a reference forwarder) */
unsigned xrc_cur_slot;      /* its slot index */
static int trace_imports = -1;
/* XRC_IMPORT_TIME: wall time of each import (the outermost one of a thread: nested imports count in their caller),
 * split into time holding the GIL and time without it (blocked); per frame in xrc_import_report */
static int imp_time = -1;
#define imp_depth (xrc_tls()->imp_depth)
static unsigned long long *imp_n, *imp_held, *imp_off, *imp_pn, *imp_ph, *imp_po;
static unsigned it_cap;
static unsigned long long imp_now(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (unsigned long long)ts.tv_sec * 1000000ull + (unsigned long long)ts.tv_nsec / 1000ull;
}
static void imp_acct(unsigned i, unsigned long long held, unsigned long long off) {
	if (i >= it_cap) { /* (under the GIL) */
		unsigned n = nimps + 64, k;
		unsigned long long **v[6] = {&imp_n, &imp_held, &imp_off, &imp_pn, &imp_ph, &imp_po};
		for (k = 0; k < 6; k++) {
			*v[k] = (unsigned long long *)realloc(*v[k], n * sizeof **v[k]);
			memset(*v[k] + it_cap, 0, (n - it_cap) * sizeof **v[k]);
		}
		it_cap = n;
	}
	imp_n[i]++; imp_held[i] += held; imp_off[i] += off;
}
void xrc_import_report(FILE *f, unsigned long long nframes) {
	unsigned i, k, n = 0, top[48];
	double th = 0, to = 0;
	if (!nframes) nframes = 1;
	for (i = 0; i < it_cap; i++) {
		unsigned long long dh = imp_held[i] - imp_ph[i];
		th += (double)dh; to += (double)(imp_off[i] - imp_po[i]);
		/* the 48 with the most held time */
		for (k = 0; k < n && dh <= imp_held[top[k]] - imp_ph[top[k]]; k++) {}
		if (k < 48 && dh) {
			if (n < 48) n++;
			memmove(top + k + 1, top + k, (n - 1 - k) * sizeof *top);
			top[k] = i;
		}
	}
	if (f) {
		fprintf(f, "xrc:   imports, ms/frame with the GIL / without: all %.2f / %.2f\n", th / 1000.0 / (double)nframes,
		        to / 1000.0 / (double)nframes);
		for (k = 0; k < n; k++) {
			i = top[k];
			fprintf(f, "xrc:     %8.3f / %8.3f  %7.1f calls  %s!%s\n", (double)(imp_held[i] - imp_ph[i]) / 1000.0 / (double)nframes,
			        (double)(imp_off[i] - imp_po[i]) / 1000.0 / (double)nframes, (double)(imp_n[i] - imp_pn[i]) / (double)nframes,
			        imps[i].dll, imps[i].name);
		}
	}
	for (i = 0; i < it_cap; i++) { imp_pn[i] = imp_n[i]; imp_ph[i] = imp_held[i]; imp_po[i] = imp_off[i]; }
}
static int trace_calls = -1; /* XRC_TRACE_CALLS: every dispatched call with the registers */
/* XRC_DISP_STATS=1: the dispatched calls by target and by (nearest dispatched caller, target), the most frequent
 * listed at frame XRC_DISP_STATS (hle_d3d9.c; to find what makes calls go through the dispatcher) */
static int disp_stats = -1;
#define DSN (1u << 16)
static struct { u32 t, from; unsigned long long n; } dst_t[DSN], dst_p[DSN];
static void dst_add(u32 t, u32 from) {
	u32 i = (t * 2654435761u) & (DSN - 1), j = ((t ^ (from * 0x85ebca6bu)) * 2654435761u) & (DSN - 1), g = 0;
	while (dst_t[i].n && dst_t[i].t != t && ++g < DSN) i = (i + 1) & (DSN - 1);
	dst_t[i].t = t; dst_t[i].n++;
	g = 0;
	while (dst_p[j].n && (dst_p[j].t != t || dst_p[j].from != from) && ++g < DSN) j = (j + 1) & (DSN - 1);
	dst_p[j].t = t; dst_p[j].from = from; dst_p[j].n++;
}
static int dst_cmp(const void *a, const void *b) {
	unsigned long long x = *(const unsigned long long *)((const u8 *)a + 8), y = *(const unsigned long long *)((const u8 *)b + 8);
	return x < y ? 1 : x > y ? -1 : 0;
}
void xrc_disp_dump(void) {
	unsigned k;
	qsort(dst_t, DSN, sizeof dst_t[0], dst_cmp);
	qsort(dst_p, DSN, sizeof dst_p[0], dst_cmp);
#ifndef XRC_NO_IC
	{ extern unsigned long long xrc_ic_misses, xrc_ic_hits2;
	  fprintf(stderr, "xrc: dispatch stats: inline-cache misses %llu, second-entry hits %llu\n", xrc_ic_misses, xrc_ic_hits2); }
#endif
	fprintf(stderr, "xrc: dispatch stats: %llu calls; top targets:\n", ncalls);
	for (k = 0; k < 40 && dst_t[k].n; k++) fprintf(stderr, "xrc:   %12llu  %08x\n", dst_t[k].n, dst_t[k].t);
	fprintf(stderr, "xrc: top (dispatched caller -> target):\n");
	for (k = 0; k < 60 && dst_p[k].n; k++) fprintf(stderr, "xrc:   %12llu  %08x -> %08x\n", dst_p[k].n, dst_p[k].from, dst_p[k].t);
}
unsigned long long xrc_ncalls(void) { return ncalls; }
/* XRC_DATA_WATCH=ADDR or PTR+OFF (hex; PTR+OFF: the dword at [PTR] + OFF, looked up again each time -- 0 at PTR: not
 * yet): each change of that guest dword is reported, old -> new, with the thread and its guest call stack (16 deep),
 * at the first recorded call after the write (every call in XRC_DEEP_STACKS builds, else the dispatched ones) -- so the
 * innermost frames are the writer or its next call. XRC_DATA_WATCH_N: at most that many reports (default 500). */
volatile u32 xrc_dwatch_on;
#ifndef XRC_NO_TOOLS
static u32 dw_ptr, dw_off, dw_addr, dw_val, dw_left;
static int dw_have;
static void dwatch_init(void) {
	const char *e = xrc_tool_env("XRC_DATA_WATCH"), *n = xrc_tool_env("XRC_DATA_WATCH_N");
	char *end;
	if (!e) return;
	dw_left = n ? (u32)atoi(n) : 500;
	dw_addr = (u32)strtoul(e, &end, 16);
	if (*end == '+') { dw_ptr = dw_addr; dw_off = (u32)strtoul(end + 1, 0, 16); dw_addr = 0; }
	fprintf(stderr, "xrc: XRC_DATA_WATCH: %s%08x%s+%x\n", dw_ptr ? "[" : "", dw_ptr ? dw_ptr : dw_addr, dw_ptr ? "]" : "", dw_off);
	xrc_dwatch_on = 1;
}
void xrc_dwatch_check(XCtx *c) {
	u32 a = dw_ptr ? (M32(dw_ptr) ? M32(dw_ptr) + dw_off : 0) : dw_addr, v;
	TStack *ts;
	int k, d;
	if (!a) return;
	v = M32(a);
	if (dw_have && v == dw_val) return;
	if (!dw_have) { dw_have = 1; dw_val = v; fprintf(stderr, "xrc data watch: %08x = %08x (thread %x)\n", a, v, xrc_thread_id()); return; }
	fprintf(stderr, "xrc data watch: %08x %08x -> %08x  thread %x:", a, dw_val, v, xrc_thread_id());
	dw_val = v;
	ts = c->pad ? &tstacks[c->pad - 1u] : 0;
	d = ts ? TS_DEPTH(ts) : 0;
	for (k = d - 1; k >= 0 && k >= d - 16; k--) fprintf(stderr, " %08x", ts->calls[k]);
	fprintf(stderr, "\n");
	if (dw_left && !--dw_left) xrc_dwatch_on = 0;
}
#else
void xrc_dwatch_check(XCtx *c) { (void)c; }
static void dwatch_init(void) {}
#endif
/* XRC_TRACE_FROM=ADDR[,ADDR..] (hex, up to 8): each dispatched call made by those functions (the virtual and indirect
 * ones: the nearest recorded caller -- every function in XRC_DEEP_STACKS builds), with the target, ecx, the first stack
 * argument and the return value (eax) */
#ifndef XRC_NO_TOOLS
static int trace_from = -1;
static u32 tf_addr[8];
static void trace_from_init(void) {
	const char *e = xrc_tool_env("XRC_TRACE_FROM");
	int n = 0;
	while (e && *e && n < 8) { char *end; tf_addr[n++] = (u32)strtoul(e, &end, 16); e = *end == ',' ? end + 1 : 0; }
	trace_from = n;
}
static int trace_from_hit(u32 a) { int k; for (k = 0; k < trace_from; k++) if (tf_addr[k] == a) return 1; return 0; }
#endif
/* an import's "DLL!name" by its address in the import area (0: not an import) */
const char *xrc_import_name(u32 a) {
	static char buf[XRC_MAXT][176];
	static unsigned k;
	char *b;
	unsigned i;
	if (a < XRC_IMP_BASE) return 0;
	i = (a - XRC_IMP_BASE) / 16u;
	if (i >= nimps) return 0;
	b = buf[__atomic_fetch_add(&k, 1, __ATOMIC_RELAXED) % XRC_MAXT];
	snprintf(b, sizeof buf[0], "%s!%s", imps[i].dll, imps[i].name);
	return b;
}
#ifndef XRC_NO_TOOLS
/* XRC_NATIVE_TRACE=FILE (tools): the game's script natives called (the dispatched calls into the addresses FILE lists:
 * lines "ADDR NAME ..." -- ~/scratch_night1202/x13/natives.txt), their counts logged every 5 s, most first: what a stalled
 * script keeps polling. Turns the inline cache off (every call dispatched). */
static int ntr = -1;
static u32 ntr_lo = 0xffffffffu, ntr_hi;
static struct { u32 t, n; char name[40]; } ntr_tab[2048];
static unsigned long long ntr_t;
static void ntr_init(void) {
	const char *f = xrc_tool_env("XRC_NATIVE_TRACE");
	FILE *fp;
	char ln[256];
	ntr = 0;
	if (!f || !(fp = fopen(f, "r"))) return;
	while (fgets(ln, sizeof ln, fp)) {
		char nm[40] = "";
		unsigned a;
		if (sscanf(ln, "%x %39s", &a, nm) < 1 || !a) continue;
		{ unsigned h = (a >> 4) & 2047u; while (ntr_tab[h].t && ntr_tab[h].t != a) h = (h + 1u) & 2047u;
		  ntr_tab[h].t = a; snprintf(ntr_tab[h].name, sizeof ntr_tab[h].name, "%s", nm); }
		if (a < ntr_lo) ntr_lo = a;
		if (a > ntr_hi) ntr_hi = a;
	}
	fclose(fp);
	ntr = ntr_hi != 0;
	xrc_log("xrc: native trace: %s, %08x..%08x\n", f, ntr_lo, ntr_hi);
}
/* XRC_NATIVE_ARGS=1 (with XRC_NATIVE_TRACE): every traced native call logged with its first 3 argument slots (the VM's
 * stack [vm+0x114], the last argument first: u16 type -- 5 a string, else the u32 shown as an int), but the per-frame
 * ones (api*, drawSync, getCurrentState, getWork*, print*) */
static int ntr_args = -1;
static void ntr_arg_log(const char *nm, u32 vm) {
	u32 sp, i; char b[400]; int o = 0;
	if (!nm[0] || !strncmp(nm, "api", 3) || !strcmp(nm, "drawSync") || !strcmp(nm, "getCurrentState") || !strncmp(nm, "getWork", 7) || !strncmp(nm, "print", 5)) return;
	if (vm < 0x10000u || vm > 0xfff00000u) return;
	sp = M32(vm + 0x114u);
	if (sp < 0x10000u || sp > 0xfff00000u) return;
	for (i = 0; i < 3u && o < 360; i++) {
		u32 ty = M16(sp + 8u * i), v = M32(sp + 8u * i + 4u);
		if (ty == 5u && v > 0x10000u && v < 0xfff00000u) o += snprintf(b + o, sizeof b - o, " \"%.40s\"", (const char *)xrc_mem + v);
		else o += snprintf(b + o, sizeof b - o, " %d", (int)v);
	}
	b[o] = 0;
	xrc_log("xrc: native %.2f %s:%s\n", xrc_now_us() / 1e6, nm, b);
}
static void ntr_hit(u32 t, u32 vm) {
	unsigned h = (t >> 4) & 2047u, k, i;
	unsigned long long now = xrc_now_us();
	while (ntr_tab[h].t && ntr_tab[h].t != t) h = (h + 1u) & 2047u;
	if (ntr_tab[h].t == t) ntr_tab[h].n++;
	if (ntr_args < 0) ntr_args = xrc_tool_env("XRC_NATIVE_ARGS") != 0;
	if (ntr_args && ntr_tab[h].t == t) ntr_arg_log(ntr_tab[h].name, vm);
	if (!ntr_t) ntr_t = now;
	if (now - ntr_t < 5000000ull) return;
	ntr_t = now;
	{ char b[1400]; int o = 0;
	  for (k = 0; k < 40 && o < 1300; k++) { /* (the most called first: 40 at most) */
		unsigned best = 2048u, bn = 0;
		for (i = 0; i < 2048u; i++) if (ntr_tab[i].n > bn) { bn = ntr_tab[i].n; best = i; }
		if (best == 2048u) break;
		o += snprintf(b + o, sizeof b - o, " %s %u", ntr_tab[best].name, bn);
		ntr_tab[best].n = 0;
	  }
	  b[o] = 0;
	  xrc_log("xrc: natives (5 s):%s\n", b); }
	for (i = 0; i < 2048u; i++) ntr_tab[i].n = 0;
}
#endif
#ifdef XRC_COUNT_CALLS
static void disp_count(u32 t);
static void site_count(u32 ra, u32 t);
#endif
void xrc_dispatch(XCtx *c, u32 t) {
	XFn f;
	TStack *ts;
	const u32 ra = M32(c->esp); /* the return address the caller pushed (the original's, or XRC_RET_MAGIC from the runtime) */
	ncalls++;
	if (trace_calls < 0) trace_calls = xrc_tool_env("XRC_TRACE_CALLS") != 0;
#ifndef XRC_NO_TOOLS
	if (ntr) { if (ntr < 0) ntr_init(); if (ntr && t >= ntr_lo && t <= ntr_hi) ntr_hit(t, M32(c->esp + 4u)); }
#endif
	ts = c->pad ? &tstacks[c->pad - 1u] : bind_stack(c);
#ifndef XRC_DEEP_STACKS
	if (ts->depth >= XRC_MAXDEPTH) xrc_fatal(c, "guest call depth over %d (runaway recursion?) at %08x", XRC_MAXDEPTH, t);
#else
	if (ts->depth >= 1000000) xrc_fatal(c, "guest call depth over a million (runaway recursion?) at %08x", t);
#endif
	if (disp_stats) {
		if (disp_stats < 0) { disp_stats = xrc_tool_env("XRC_DISP_STATS") != 0; }
		if (disp_stats) dst_add(t, TS_DEPTH(ts) ? ts->calls[TS_DEPTH(ts) - 1] : 0);
	}
#ifdef XRC_DEEP_STACKS
	if (ts->depth < XRC_MAXDEPTH) ts->calls[ts->depth] = t;
	ts->depth++;
#else
	ts->calls[ts->depth++] = t;
#endif
	if (xrc_dwatch_on) xrc_dwatch_check(c);
#ifndef XRC_NO_TOOLS
	ts->n++;
#endif
	if (xrc_gil_waiters) xrc_preempt();
	if (trace_calls) fprintf(stderr, "xrc: call %08x  eax %08x ecx %08x edx %08x ebx %08x esp %08x ebp %08x esi %08x edi %08x\n", t, c->eax,
	                         c->ecx, c->edx, c->ebx, c->esp, c->ebp, c->esi, c->edi);
	if (t >= XRC_IMP_BASE) {
		unsigned i = (t - XRC_IMP_BASE) / 16u;
		if (i >= nimps) xrc_fatal(c, "call to %08x in the import area (no such import)", t);
		if (!imps[i].fn && !imps[i].wrap) xrc_fatal(c, "unimplemented import %s!%s", imps[i].dll, imps[i].name);
		if (trace_imports < 0) trace_imports = xrc_tool_env("XRC_TRACE_IMPORTS") != 0;
		if (trace_imports) fprintf(stderr, "xrc: import %s!%s\n", imps[i].dll, imps[i].name);
		xrc_cur_import = imps[i].name;
		xrc_cur_body = imps[i].fn;
		xrc_cur_slot = i;
		if (imp_time < 0) imp_time = xrc_tool_env("XRC_IMPORT_TIME") ? atoi(xrc_tool_env("XRC_IMPORT_TIME")) : 0;
		if (imp_time && !imp_depth) {
			unsigned long long t0 = imp_now(), o0 = xrc_gil_off_us(), dt, off;
			imp_depth++;
			(imps[i].wrap ? imps[i].wrap : imps[i].fn)(c);
			imp_depth--;
			dt = imp_now() - t0;
			off = xrc_gil_off_us() - o0;
			if (off > dt) off = dt;
			imp_acct(i, dt - off, off);
		} else (imps[i].wrap ? imps[i].wrap : imps[i].fn)(c);
	} else if ((f = hfind(t)) != 0) {
#ifdef XRC_COUNT_CALLS
		disp_count(t);
#endif
#ifndef XRC_NO_TOOLS
		if (trace_from) {
			u32 from = TS_DEPTH(ts) >= 2 ? ts->calls[TS_DEPTH(ts) - 2] : 0;
			if (trace_from < 0) trace_from_init();
			if (trace_from > 0 && from && trace_from_hit(from)) {
				u32 a0 = M32(c->esp + 4), ecx = c->ecx;
				unsigned long long t0 = xrc_now_us();
				f(c);
				fprintf(stderr, "xrc from: thread %x %08x -> %08x (ecx %08x, [esp+4] %08x) = %08x  %llu us\n", xrc_thread_id(), from, t, ecx, a0, c->eax,
				        xrc_now_us() - t0);
				goto traced;
			}
		}
#endif
		f(c);
	} else {
		unsigned k;
		for (k = 0; k < xrc_noverrides; k++)
			if (xrc_overrides[k].addr == t) xrc_fatal(c, "%08x needs a hand-written override (%s)", t, xrc_overrides[k].why);
		if (t >= XRC_IMAGE_BASE && t < XRC_IMAGE_BASE + image_size)
			xrc_fatal(c, "no translation for %08x (not a function start: a computed jump into a function?)", t);
		xrc_fatal(c, "call to %08x, outside the image (a bad function pointer)", t);
	}
#ifndef XRC_NO_TOOLS
traced:
#endif
	if (c->eip != ra) {
		const char *nm = xrc_import_name(t);
		xrc_fatal(c, "%08x%s%s%s returned to %08x, not to its caller (%08x)", t, nm ? " (" : "", nm ? nm : "", nm ? ")" : "", c->eip, ra);
	}
	ts->depth--;
}

#ifndef XRC_NO_IC
/* an XCALL site's inline cache missed (src/include/xrc.h): dispatch, then cache the target -- not while a
 * diagnostic must see every call (XRC_TRACE_CALLS / XRC_TRACE_IMPORTS / XRC_IMPORT_TIME / counts),
 * and not a target that is neither an import nor in the table (it stopped in xrc_dispatch). XRC_NO_IC=1 (env): never
 * cache (to compare). XRC_DISP_STATS counts the misses only. */
static int ic_off = -1;
unsigned long long xrc_ic_misses;
void xrc_imp_enter(u32 i) {
	xrc_cur_import = imps[i].name;
	xrc_cur_body = imps[i].fn;
	xrc_cur_slot = i;
}
unsigned long long xrc_ic_hits2;
/* XCALL of an XRC_DIC gen past its direct entry (xrc.h): the cached import / override -- a hit as before -- or a miss. The
 * target's direct entry, if it has one (xrc_table.c, none for an override put over the translation: hput), is noted
 * first; a target without one leaves the last one noted: a site that goes back and forth keeps it. */
const XrcDfn *xrc_dfn_tab;
#ifdef XRC_PZCHK_ON
void xrc_pz_note(u32 fn, u32 mask, u32 site) {
	static u32 seen[256];
	static unsigned n;
	unsigned k;
	for (k = 0; k < n; k++) if (seen[k] == site) return;
	if (n < 256) { seen[n++] = site; fprintf(stderr, "xrc: pznote: %08x before the call returning to %08x: unset callee-saved registers %02x\n", fn, site, mask); }
}
#endif
void xrc_call_ic(XCtx *c, u32 t, XIcD *id) {
	XIc *ic = &id->ic;
	if (t == ic->addr && ic->fn) {
		u32 ra = M32(c->esp);
		if (ic->imp) xrc_imp_enter(ic->imp - 1u);
		XRC_DS_PUSH(t) ic->fn(c); XRC_DS_POP()
		if (c->eip != ra) xrc_bad_return(c, t);
		return;
	}
	if (xrc_dfn_tab && !ic_off && !disp_stats && t != ic->addr2) {
		u32 i = hhash(t) & hmask;
		while (htab[i].addr && htab[i].addr != t) i = (i + 1) & hmask;
		if (htab[i].addr && htab[i].di) {
			const XrcDfn *d = &xrc_dfn_tab[htab[i].di - 1u];
			if (d->fn) { id->dfn = d->fn; id->n = d->n; id->daddr = t; }
		}
	}
	xrc_dispatch_ic(c, t, ic);
}
static inline void ic_shift(XIc *ic) { if (ic->fn) { ic->addr2 = ic->addr; ic->imp2 = ic->imp; ic->fn2 = ic->fn; } }
#ifdef XRC_IMPN_PROF
/* XRC_IMPN_PROF builds: each import's stack effect, measured around every call of it (imports are never cached here, so
 * every call comes through): XRC_IMPN_FILE=FILE gets "dll name N" at exit -- N the bytes it popped besides the return
 * address, the same at every call (an import seen with two is left out) -- xrc_translator's data\\import_stack.txt */
static int impn_seen[4096];
static u32 impn_n[4096];
static void impn_dump(void) {
	const char *file = xrc_getenv("XRC_IMPN_FILE");
	FILE *f;
	unsigned k;
	if (!file || !(f = fopen(file, "w"))) return;
	for (k = 0; k < nimps && k < 4096; k++) if (impn_seen[k] == 1) fprintf(f, "%s %s %u\n", imps[k].dll, imps[k].name, impn_n[k]);
	fclose(f);
}
static void impn_note(u32 i, u32 d) {
	static int reg;
	if (!reg) { reg = 1; atexit(impn_dump); }
	if (i >= 4096 || d < 4u || d > 4u + 0x400u) { if (i < 4096) impn_seen[i] = 2; return; }
	if (!impn_seen[i]) { impn_seen[i] = 1; impn_n[i] = d - 4u; }
	else if (impn_n[i] != d - 4u) impn_seen[i] = 2;
}
#endif
void xrc_dispatch_ic(XCtx *c, u32 t, XIc *ic) {
#ifdef XRC_IMPN_PROF
	if (t >= XRC_IMP_BASE) { u32 e0 = c->esp; xrc_dispatch(c, t); impn_note((t - XRC_IMP_BASE) / 16u, c->esp - e0); return; }
#endif
	static int ic2 = -1; /* XRC_NO_IC2=1: one entry only (to compare) */
	if (ic2 < 0) ic2 = !xrc_getenv("XRC_NO_IC2");
	if (t == ic->addr2 && ic->fn2 && ic2) { /* (as XCALL's hit) */
		XFn f = ic->fn2;
		u32 im = ic->imp2, ra = M32(c->esp);
		xrc_ic_hits2++;
		XRC_PREEMPT()
		if (im) xrc_imp_enter(im - 1u);
		XRC_DS_PUSH(t) f(c); XRC_DS_POP()
		if (c->eip != ra) xrc_bad_return(c, t);
		return;
	}
	xrc_ic_misses++;
	/* a miss at a site with more targets than the cache holds (a dispatcher: 00ccb170 in battle, ~800 a frame): the
	 * target looked up and called as a hit is (no call-stack record, no checks of xrc_dispatch's), then cached */
	if (!ic_off && !disp_stats && t < XRC_IMP_BASE) {
		XFn f = hfind_hot(t);
		if (f) {
			u32 ra = M32(c->esp);
			ic_shift(ic);
			ic->fn = f; ic->imp = 0; ic->addr = t;
			XRC_PREEMPT()
			XRC_DS_PUSH(t) f(c); XRC_DS_POP()
			if (c->eip != ra) xrc_bad_return(c, t);
			return;
		}
	}
#ifdef XRC_COUNT_CALLS
	site_count(M32(c->esp), t); /* (the call's pushed return address: its site) */
#endif
	xrc_dispatch(c, t);
	if (ic_off) {
		if (ic_off > 0) return;
		ic_off = xrc_getenv("XRC_NO_IC") || xrc_tool_env("XRC_TRACE_CALLS") || xrc_tool_env("XRC_NATIVE_TRACE") || xrc_tool_env("XRC_TRACE_IMPORTS") || xrc_tool_env("XRC_IMPORT_TIME") ||
		         xrc_tool_env("XRC_TRACE_FROM");
#ifdef XRC_COUNT_CALLS
		ic_off = 1;
#endif
		if (ic_off) return;
	}
	if (t >= XRC_IMP_BASE) {
		unsigned i = (t - XRC_IMP_BASE) / 16u;
		ic_shift(ic);
		ic->fn = imps[i].wrap ? imps[i].wrap : imps[i].fn;
		ic->imp = i + 1u;
		ic->addr = t;
	} else {
		XFn f = hfind(t);
		if (!f) return;
		ic_shift(ic);
		ic->fn = f;
		ic->imp = 0;
		ic->addr = t;
	}
}
#endif

/* XRC_COUNT_CALLS builds: each translated function's call count (registered at its first call). XRC_COUNT_FILE=FILE
 * gets "count addr dispatched" lines, the most called first, of the calls after XRC_PROFILE_DELAY seconds (xrc_count_mark) */
#ifdef XRC_COUNT_CALLS
/* (and how many of each function's calls came through xrc_dispatch: an indirect call, a computed jump, a callback) */
#define DCN (1u << 17)
static struct { u32 a; unsigned long long n, base; } dcnt[DCN];
static void disp_count(u32 t) {
	u32 i = (t * 2654435761u) & (DCN - 1);
	while (dcnt[i].a && dcnt[i].a != t) i = (i + 1) & (DCN - 1);
	dcnt[i].a = t;
	dcnt[i].n++;
}
static unsigned long long disp_of(u32 t) {
	u32 i = (t * 2654435761u) & (DCN - 1);
	while (dcnt[i].a && dcnt[i].a != t) i = (i + 1) & (DCN - 1);
	return dcnt[i].a ? dcnt[i].n - dcnt[i].base : 0;
}
/* (and each indirect call site's targets: "calls return-address target" in XRC_SITE_FILE -- the translator's
 * speculative devirtualization, xrc_translator XRC_DEVIRT, reads it) */
#define SCN (1u << 18)
static struct { u32 ra, t; unsigned long long n, base; } scnt[SCN];
static void site_count(u32 ra, u32 t) {
	u32 i = ((ra * 2654435761u) ^ (t * 40503u)) & (SCN - 1);
	while (scnt[i].ra && (scnt[i].ra != ra || scnt[i].t != t)) i = (i + 1) & (SCN - 1);
	scnt[i].ra = ra;
	scnt[i].t = t;
	scnt[i].n++;
}
static int site_cmp(const void *a, const void *b) {
	unsigned long long x = scnt[*(const u32 *)a].n - scnt[*(const u32 *)a].base, y = scnt[*(const u32 *)b].n - scnt[*(const u32 *)b].base;
	return x < y ? 1 : x > y ? -1 : 0;
}
static void site_dump(void) {
	const char *file = xrc_tool_env("XRC_SITE_FILE");
	u32 *v, n = 0, i;
	FILE *f;
	if (!file || !(f = fopen(file, "w"))) return;
	v = (u32 *)malloc(SCN * sizeof *v);
	for (i = 0; i < SCN; i++) if (scnt[i].ra && scnt[i].n > scnt[i].base) v[n++] = i;
	qsort(v, n, sizeof *v, site_cmp);
	for (i = 0; i < n; i++) fprintf(f, "%llu %08x %08x\n", scnt[v[i]].n - scnt[v[i]].base, scnt[v[i]].ra, scnt[v[i]].t);
	fclose(f);
	free(v);
	fprintf(stderr, "xrc: %u indirect call sites' targets in %s\n", n, file);
}
static XrcCount *count_list;
static unsigned count_n;
void xrc_count_reg(XrcCount *k) { k->reg = 1; k->next = count_list; count_list = k; count_n++; }
static int count_cmp(const void *a, const void *b) {
	unsigned long long x = (*(XrcCount *const *)a)->n - (*(XrcCount *const *)a)->base, y = (*(XrcCount *const *)b)->n - (*(XrcCount *const *)b)->base;
	return x < y ? 1 : x > y ? -1 : 0;
}
static unsigned long long count_disp0;
void xrc_count_mark(void) {
	XrcCount *k;
	u32 i;
	for (k = count_list; k; k = k->next) k->base = k->n;
	for (i = 0; i < DCN; i++) dcnt[i].base = dcnt[i].n;
	for (i = 0; i < SCN; i++) scnt[i].base = scnt[i].n;
	count_disp0 = ncalls;
}
void xrc_count_dump(void) {
	const char *file = xrc_tool_env("XRC_COUNT_FILE");
	XrcCount **v, *k;
	unsigned i = 0;
	FILE *f;
	if (!file || !(f = fopen(file, "w"))) return;
	v = (XrcCount **)malloc((count_n + 1) * sizeof *v);
	for (k = count_list; k && i < count_n; k = k->next) v[i++] = k;
	qsort(v, i, sizeof *v, count_cmp);
	for (unsigned j = 0; j < i; j++)
		if (v[j]->n - v[j]->base) fprintf(f, "%llu %08x %llu\n", v[j]->n - v[j]->base, v[j]->addr, disp_of(v[j]->addr));
	fprintf(f, "# %llu calls through xrc_dispatch\n", ncalls - count_disp0);
	fclose(f);
	free(v);
	fprintf(stderr, "xrc: call counts of %u functions in %s\n", i, file);
	site_dump();
}
void xrc_count_slice(unsigned long long frame) { /* (XRC_COUNT_EVERY: the counts since the last mark to XRC_COUNT_FILE.<frame>) */
	const char *file = xrc_tool_env("XRC_COUNT_FILE");
	char path[1024];
	XrcCount *k;
	FILE *f;
	if (!file) return;
	snprintf(path, sizeof path, "%s.%llu", file, frame);
	if (!(f = fopen(path, "w"))) return;
	for (k = count_list; k; k = k->next) if (k->n - k->base) fprintf(f, "%llu %08x\n", k->n - k->base, k->addr);
	fclose(f);
}
#else
void xrc_count_mark(void) {}
void xrc_count_dump(void) {}
void xrc_count_slice(unsigned long long frame) { (void)frame; }
#endif

/* a directly called translation (XCALLD) returned somewhere else than to its caller */
void xrc_bad_return(XCtx *c, u32 t) {
	const char *nm = xrc_import_name(t);
	xrc_fatal(c, "%08x%s%s%s returned to %08x, not to its caller", t, nm ? " (" : "", nm ? nm : "", nm ? ")" : "", c->eip);
}
/* -DXRC_XMASK_CHECK (xrc.h): a register a masked call left out changed in the callee -- its mask is wrong (the first 64
 * sites, once each) */
void xrc_xmask_bad(const char *file, int line, unsigned xm, int k) {
	static struct { const char *f; int l; } seen[64]; static int n;
	for (int i = 0; i < n; i++) if (seen[i].l == line && seen[i].f == file) return;
	if (n < 64) { seen[n].f = file; seen[n].l = line; n++; }
	xrc_log("xrc: XMASK BAD %s:%d mask %02x: xmm%d changed\n", file, line, xm, k);
}
void xrc_stack_bad(XCtx *c, u32 t, u32 esp, u32 want) { xrc_fatal(c, "%08x returned with esp %08x, not %08x (XRC_STACK_VERIFY)", t, esp, want); }
void xrc_imp_bad(XCtx *c, u32 slot, u32 site) {
	u32 t = M32(slot);
	const char *nm = xrc_import_name(t);
	xrc_fatal(c, "the call at %08x to %s (IAT slot %08x) left esp at %08x: not what the translation took its stack effect to be (data\\import_stack.txt: XRC_IMPN=0 to translate without it)",
	          site, nm ? nm : "an import", slot, c->esp);
}

/* ------------------------------------------------------------------------------------------------ profiler
 * XRC_PROFILE=FILE: SIGPROF samples (1 kHz of CPU time) of the running guest function (the top of the sampled thread's
 * call stack) and the host PC; at exit FILE gets one line per sample "guest host-offset thread guest-caller time-us
 * caller2 .. caller7" (the host PC relative to __executable_start, as nm prints the symbols of the PIE binary; time:
 * xrc_now_us; callers: the guest call stack below the top, 0 past its bottom), and "#frame time-us" per Present
 * (xrc_prof_frame) -- the Windows sampler's format, but of CPU time: a blocked thread has no samples.
 * XRC_PROFILE_SECS: written after that long (after XRC_PROFILE_DELAY) by a thread of its own while the game carries on --
 * the reliable way: a dump at SIGINT / SIGTERM sometimes stalls (not understood).
 * XRC_PROFILE_WALL=1: the main thread only, every millisecond of real time -- where its time goes, blocked included (a
 * PC in a library becomes its nearest caller in the executable). "#lib" lines map the libraries' code (the samples'
 * offsets outside the executable). */
/* (Android: the same, but not XRC_PROFILE_WALL -- no backtrace before API 33 -- and the host offsets from libmain.so's
 * load address, dladdr's: the game is a shared library there, without __executable_start; nm on the unstripped
 * libmain.so in build/android_x64 or build/android_arm64) */
#if !defined(_WIN32) && !defined(__APPLE__) && !defined(XRC_PS4) && !defined(__EMSCRIPTEN__)
#include <sys/time.h>
#include <ucontext.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/syscall.h>
#ifdef __ANDROID__
#include <dlfcn.h>
#include <link.h>
#include <unwind.h>
static uintptr_t prof_base; /* (libmain.so's load address) */
#define EXE_START prof_base
/* XRC_PROFILE_LIBCALLER=1: a sample in a library (the Vulkan driver...) is the nearest caller in libmain.so's code
 * instead -- which of the game's calls the library's time is for (the unwinder, from the signal frame) */
static int prof_libcaller;
static uintptr_t prof_text0, prof_text1; /* (libmain.so's code) */
typedef struct { uintptr_t pc; int seen, n; } PUnw;
static _Unwind_Reason_Code prof_unw(struct _Unwind_Context *ctx, void *arg) {
	PUnw *u = (PUnw *)arg;
	uintptr_t ip = (uintptr_t)_Unwind_GetIP(ctx);
	if (++u->n > 64) return _URC_END_OF_STACK;
	if (!u->seen) { if (ip >= prof_text0 && ip < prof_text1) return _URC_NO_REASON; u->seen = 1; return _URC_NO_REASON; } /* (past the handler's own frames) */
	if (ip >= prof_text0 && ip < prof_text1) { u->pc = ip - 1; return _URC_END_OF_STACK; }
	return _URC_NO_REASON;
}
static int prof_phdr(struct dl_phdr_info *info, size_t size, void *arg) {
	int k;
	(void)size; (void)arg;
	if ((uintptr_t)info->dlpi_addr != prof_base) return 0;
	for (k = 0; k < info->dlpi_phnum; k++)
		if (info->dlpi_phdr[k].p_type == PT_LOAD && (info->dlpi_phdr[k].p_flags & PF_X)) {
			prof_text0 = prof_base + info->dlpi_phdr[k].p_vaddr;
			prof_text1 = prof_text0 + info->dlpi_phdr[k].p_memsz;
		}
	return 1;
}
#else
#include <execinfo.h>
extern char __executable_start[], etext[];
#define EXE_START ((uintptr_t)__executable_start)
#endif
static int prof_wall; /* XRC_PROFILE_WALL=1: the main thread only, every ms of real time (blocked or not) */
static int prof_gil; /* XRC_PROFILE_GIL=1 (with XRC_PROFILE_WALL): when another thread holds the GIL, that thread is sampled */
extern volatile u32 xrc_gil_owner;
int xrc_thread_ktid_by_id(u32 tid);
#define NPROF (1u << 22)
#define PROF_DEPTH 8
static u32 *prof_guest, *prof_stack, *prof_tid;
static unsigned long long *prof_host; /* (64 bits: a PC in a shared library is far from the executable) */
static unsigned long long *prof_tm, *prof_frames;
static volatile unsigned prof_n, prof_nframes;
#define NPFRAMES (1u << 20)
static const char *prof_file;
static double prof_from;
static void on_prof(int sig, siginfo_t *si, void *ucv) {
	ucontext_t *uc = (ucontext_t *)ucv;
	unsigned i;
	(void)sig; (void)si;
	if (prof_from) { /* XRC_PROFILE_DELAY: no samples before then */
		struct timespec ts;
		clock_gettime(CLOCK_MONOTONIC, &ts);
		if ((double)ts.tv_sec + (double)ts.tv_nsec * 1e-9 < prof_from) return;
	}
#ifndef __ANDROID__
	if (prof_gil && si && si->si_code == SI_TIMER) {
		/* XRC_PROFILE_GIL=1 (with XRC_PROFILE_WALL): the main thread's tick while another guest thread holds the GIL
		 * -- what it waits on -- samples that thread instead (forwarded: it records its own PC, its own thread id). By its
		 * kernel thread id, not pthread_kill: the thread may exit meanwhile (detached: its pthread_t then points at freed
		 * memory); a gone id is an error, one reused within the process a sample of that thread */
		u32 o = xrc_gil_owner;
		int kt;
		if (o && o != 0x1004u && (kt = xrc_thread_ktid_by_id(o)) > 0) { syscall(SYS_tgkill, (int)getpid(), kt, SIGPROF); return; }
	}
#endif
	i = __atomic_fetch_add(&prof_n, 1u, __ATOMIC_RELAXED);
	if (i >= NPROF) return;
	{
		TStack *t = my_ts;
		int d = t ? TS_DEPTH(t) : 0, k;
		prof_guest[i] = d ? t->calls[d - 1] : 0;
#ifdef XRC_DEEP_STACKS
		for (k = 0; k < PROF_DEPTH - 1; k++) prof_stack[(size_t)i * PROF_DEPTH + k] = d - 2 - k >= 0 ? t->calls[d - 2 - k] : 0;
#else
		{ /* the callers: the guest frame chain (every call, not only the dispatched ones) */
			u32 w[PROF_DEPTH - 1];
			int nw = t ? xrc_walk_stack(t->ctx, w, PROF_DEPTH - 1) : 0;
			for (k = 0; k < PROF_DEPTH - 1; k++) prof_stack[(size_t)i * PROF_DEPTH + k] = k < nw ? w[k] : 0;
		}
#endif
		prof_tid[i] = t ? t->tid : 0;
	}
	{
#if defined(__aarch64__)
		uintptr_t pc = (uintptr_t)uc->uc_mcontext.pc;
#else
		uintptr_t pc = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
#endif
#ifndef __ANDROID__
		if (prof_wall && (pc < (uintptr_t)__executable_start || pc >= (uintptr_t)etext)) {
			/* (blocked or busy in a library: the nearest caller in the executable instead -- what waits) */
			void *bt[48];
			int nb = backtrace(bt, 48), k, at = -1;
			for (k = 0; k < nb; k++) if ((uintptr_t)bt[k] == pc) { at = k; break; }
			for (k = at < 0 ? 0 : at + 1; k < nb; k++)
				if ((uintptr_t)bt[k] >= (uintptr_t)__executable_start && (uintptr_t)bt[k] < (uintptr_t)etext && (void *)bt[k] != (void *)on_prof) {
					pc = (uintptr_t)bt[k] - 1;
					break;
				}
		}
#endif
#ifdef __ANDROID__
		if (prof_libcaller && (pc < prof_text0 || pc >= prof_text1)) {
			PUnw u = {0, 0, 0};
			_Unwind_Backtrace(prof_unw, &u);
			if (u.pc) pc = u.pc;
		}
#endif
		prof_host[i] = (unsigned long long)(pc - EXE_START);
	}
	prof_tm[i] = xrc_now_us();
}
/* the dump runs from a signal handler too (SIGINT / SIGTERM): no stdio, no allocation -- another thread may hold their
 * locks when it lands (a hang until killed, the file empty). The file is opened at the start; lines are formatted here. */
static int prof_fd = -1;
static char prof_buf[1 << 16];
static unsigned prof_len;
static void pb_flush(void) {
	unsigned o = 0;
	while (o < prof_len) { ssize_t w = write(prof_fd, prof_buf + o, prof_len - o); if (w <= 0) break; o += (unsigned)w; }
	prof_len = 0;
}
static void pb_str(const char *t) { while (*t) { if (prof_len == sizeof prof_buf) pb_flush(); prof_buf[prof_len++] = *t++; } }
static void pb_hex(unsigned long long v, int width) {
	char t[24];
	int n = 0;
	do { t[n++] = "0123456789abcdef"[v & 15]; v >>= 4; } while (v || n < width);
	if (prof_len + 24 > sizeof prof_buf) pb_flush();
	while (n) prof_buf[prof_len++] = t[--n];
}
static void pb_dec(unsigned long long v) {
	char t[24];
	int n = 0;
	do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v);
	if (prof_len + 24 > sizeof prof_buf) pb_flush();
	while (n) prof_buf[prof_len++] = t[--n];
}
static unsigned long long hexnum(const char **q) {
	unsigned long long v = 0;
	for (;; (*q)++) {
		char ch = **q;
		if (ch >= '0' && ch <= '9') v = v * 16 + (unsigned)(ch - '0');
		else if (ch >= 'a' && ch <= 'f') v = v * 16 + (unsigned)(ch - 'a' + 10);
		else return v;
	}
}
static void prof_dump(void) {
	static volatile int once;
	unsigned k, j, n = prof_n < NPROF ? prof_n : NPROF;
	struct itimerval it;
	memset(&it, 0, sizeof it);
	setitimer(ITIMER_PROF, &it, 0);
	if (prof_wall) signal(SIGPROF, SIG_IGN);
/* a signal-safe write to stderr (none with -DXRC_NO_TOOLS: xrc_quiet.h) */
#ifdef XRC_NO_TOOLS
#define xrc_errwrite(buf, n) ((ssize_t)(n))
#else
#define xrc_errwrite(buf, n) write(2, buf, n)
#endif
#define TCK(m) if (xrc_tool_env("XRC_TRACE_TERM")) { ssize_t w_ = xrc_errwrite(m "\n", sizeof m); (void)w_; }
	TCK("xrc: dump: timer off")
	if (prof_fd < 0 || __atomic_exchange_n(&once, 1, __ATOMIC_SEQ_CST)) return;
	TCK("xrc: dump: imports")
	for (k = 0; k < nimps; k++) {
		pb_str("# "); pb_hex(XRC_IMP_BASE + 16u * k, 8); pb_str(" "); pb_str(imps[k].dll); pb_str("!"); pb_str(imps[k].name); pb_str("\n");
	}
	{ /* the shared libraries ("#lib start end file-offset path", relative to __executable_start, as the samples): a PC
	   * outside the executable is resolved with the library's own symbols */
		int mf = open("/proc/self/maps", O_RDONLY);
		static char mb[1 << 16];
		if (mf >= 0) {
			ssize_t got;
			unsigned ml = 0;
			while ((got = read(mf, mb + ml, sizeof mb - 1 - ml)) > 0) ml += (unsigned)got;
			close(mf);
			mb[ml] = 0;
			{
				char *l = mb, *e;
				for (; *l; l = e + 1) {
					unsigned long long a0, a1, off;
					const char *q, *perm;
					char *path;
					e = strchr(l, '\n');
					if (!e) break;
					*e = 0;
					path = strchr(l, '/');
					/* "start-end perms offset ..." (parsed by hand: no stdio here) */
					q = l; a0 = hexnum(&q); q++; a1 = hexnum(&q); q++; perm = q; q += 5; off = hexnum(&q);
					if (path && perm[2] == 'x') {
						pb_str("#lib "); pb_hex(a0 - (unsigned long long)EXE_START, 1); pb_str(" ");
						pb_hex(a1 - (unsigned long long)EXE_START, 1); pb_str(" "); pb_hex(off, 1); pb_str(" ");
						pb_str(path); pb_str("\n");
					}
				}
			}
		}
	}
	TCK("xrc: dump: samples")
	for (k = 0; k < n; k++) {
		const u32 *cs = prof_stack + (size_t)k * PROF_DEPTH;
		pb_hex(prof_guest[k], 8); pb_str(" "); pb_hex(prof_host[k], 1); pb_str(" "); pb_dec(prof_tid[k]); pb_str(" ");
		pb_hex(cs[0], 8); pb_str(" "); pb_dec(prof_tm[k]);
		for (j = 1; j < PROF_DEPTH - 1; j++) { pb_str(" "); pb_hex(cs[j], 8); }
		pb_str("\n");
	}
	for (k = 0; k < prof_nframes && k < NPFRAMES; k++) { pb_str("#frame "); pb_dec(prof_frames[k]); pb_str("\n"); }
	pb_flush();
	close(prof_fd);
	prof_fd = -1;
	pb_str("xrc: "); pb_dec(n); pb_str(" profile samples in "); pb_str(prof_file); pb_str("\n");
	{ ssize_t w = xrc_errwrite(prof_buf, prof_len); (void)w; }
	prof_len = 0;
	prof_file = 0;
}
void xrc_prof_frame(void) {
	unsigned i;
	struct timespec ts;
	if (!prof_frames || !prof_file) return;
	if (prof_from) {
		clock_gettime(CLOCK_MONOTONIC, &ts);
		if ((double)ts.tv_sec + (double)ts.tv_nsec * 1e-9 < prof_from) return;
	}
	i = __atomic_fetch_add(&prof_nframes, 1u, __ATOMIC_RELAXED);
	if (i < NPFRAMES) prof_frames[i] = xrc_now_us();
}
/* SIGINT / SIGTERM: the handler only wakes the dump thread (it may land on a thread inside anything) */
#include <errno.h>
#include <pthread.h>
#ifdef __APPLE__
/* (macOS has no unnamed POSIX semaphores: sem_init fails and sem_wait returns -1 at once -- the dump thread spun on a
 * core. A dispatch semaphore instead; the waits below keep sem_*'s shape) */
#include <dispatch/dispatch.h>
typedef dispatch_semaphore_t term_sem_t;
static int term_sem_init(term_sem_t *s) { *s = dispatch_semaphore_create(0); return *s ? 0 : -1; }
static int term_sem_wait(term_sem_t *s) { return (int)dispatch_semaphore_wait(*s, DISPATCH_TIME_FOREVER); }
static int term_sem_post(term_sem_t *s) { dispatch_semaphore_signal(*s); return 0; }
static int term_sem_timedwait(term_sem_t *s, const struct timespec *abs) { /* (abs: CLOCK_REALTIME, as sem_timedwait's) */
	struct timespec now;
	long long ns;
	clock_gettime(CLOCK_REALTIME, &now);
	ns = (long long)(abs->tv_sec - now.tv_sec) * 1000000000ll + (abs->tv_nsec - now.tv_nsec);
	if (dispatch_semaphore_wait(*s, dispatch_time(DISPATCH_TIME_NOW, ns > 0 ? ns : 0)) == 0) return 0;
	errno = ETIMEDOUT;
	return -1;
}
#else
#include <semaphore.h>
typedef sem_t term_sem_t;
#define term_sem_init(s) sem_init((s), 0, 0)
#define term_sem_wait sem_wait
#define term_sem_post sem_post
#define term_sem_timedwait sem_timedwait
#endif
static term_sem_t term_sem;
static int term_thread_up;
static double prof_until; /* XRC_PROFILE_SECS: the dump at this time (CLOCK_REALTIME, for sem_timedwait) */
static void *term_thread(void *arg) {
#if !defined(_WIN32) && !defined(XRC_NO_TOOLS)
	xrc_thread_name("xrc-term");
#endif
	(void)arg;
	if (prof_until) {
		struct timespec ts;
		int r;
		ts.tv_sec = (time_t)prof_until;
		ts.tv_nsec = (long)((prof_until - (double)ts.tv_sec) * 1e9);
		while ((r = term_sem_timedwait(&term_sem, &ts)) != 0 && errno == EINTR) {}
		if (r != 0) { /* the time is up: the samples so far, and the game carries on */
			prof_dump();
			while (term_sem_wait(&term_sem) != 0) {}
			{ (fflush)(stderr); _exit(124); }
		}
	} else
		while (term_sem_wait(&term_sem) != 0) {}
	if (xrc_tool_env("XRC_TRACE_TERM")) { ssize_t w = xrc_errwrite("xrc: dumping\n", 13); (void)w; }
	prof_dump();
	xrc_count_dump();
	(fflush)(stderr); _exit(124);
	return 0;
}
static void on_term(int sig) {
	(void)sig;
	{ ssize_t w = xrc_errwrite("xrc: a termination signal: stopping\n", 36); (void)w; }
	if (term_thread_up) term_sem_post(&term_sem);
	else { (fflush)(stderr); _exit(124); }
}
static void term_setup(void) {
	pthread_t t;
	if (term_thread_up) return;
	if (term_sem_init(&term_sem) != 0) return;
	if (pthread_create(&t, 0, term_thread, 0) == 0) term_thread_up = 1;
}
static void prof_start(void) {
	struct sigaction sa;
	struct itimerval it;
	prof_file = xrc_tool_env("XRC_PROFILE");
	if (xrc_tool_env("XRC_COUNT_FILE")) { term_setup(); signal(SIGTERM, on_term); signal(SIGINT, on_term); atexit(xrc_count_dump); }
	if (!prof_file || !*prof_file) return;
#ifdef __ANDROID__
	{
		Dl_info di;
		if (dladdr((void *)on_prof, &di) && di.dli_fbase) prof_base = (uintptr_t)di.dli_fbase;
		dl_iterate_phdr(prof_phdr, 0);
		prof_libcaller = xrc_tool_env("XRC_PROFILE_LIBCALLER") != 0 && prof_text1 > prof_text0;
	}
#endif
	if (xrc_tool_env("XRC_PROFILE_DELAY")) {
		struct timespec ts;
		clock_gettime(CLOCK_MONOTONIC, &ts);
		prof_from = (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9 + atof(xrc_tool_env("XRC_PROFILE_DELAY"));
	}
	if ((prof_fd = open(prof_file, O_WRONLY | O_CREAT | O_TRUNC, 0644)) < 0) { perror(prof_file); return; }
	prof_guest = (u32 *)calloc(NPROF, 4);
	prof_host = (unsigned long long *)calloc(NPROF, 8);
	prof_tid = (u32 *)calloc(NPROF, 4);
	prof_stack = (u32 *)calloc((size_t)NPROF * PROF_DEPTH, 4);
	prof_tm = (unsigned long long *)calloc(NPROF, 8);
	prof_frames = (unsigned long long *)calloc(NPFRAMES, 8);
	memset(&sa, 0, sizeof sa);
	sa.sa_sigaction = on_prof;
	sa.sa_flags = SA_SIGINFO | SA_RESTART;
	sigaction(SIGPROF, &sa, 0);
	if (xrc_tool_env("XRC_PROFILE_SECS") && atof(xrc_tool_env("XRC_PROFILE_SECS")) > 0) {
		struct timespec ts;
		clock_gettime(CLOCK_REALTIME, &ts);
		prof_until = (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9 + atof(xrc_tool_env("XRC_PROFILE_SECS")) +
		             (xrc_tool_env("XRC_PROFILE_DELAY") ? atof(xrc_tool_env("XRC_PROFILE_DELAY")) : 0);
	}
	term_setup();
	signal(SIGTERM, on_term);
	signal(SIGINT, on_term);
	atexit(prof_dump);
	it.it_interval.tv_sec = 0; it.it_interval.tv_usec = 1000;
	if (xrc_tool_env("XRC_PROFILE_CPU_US")) it.it_interval.tv_usec = atoi(xrc_tool_env("XRC_PROFILE_CPU_US")) > 50 ? atoi(xrc_tool_env("XRC_PROFILE_CPU_US")) : 50; /* (XRC_PROFILE_CPU_US=n: a sample every n us of CPU time, not 1000) */
	it.it_value = it.it_interval;
#ifndef __ANDROID__
	if ((prof_wall = xrc_tool_env("XRC_PROFILE_WALL") != 0)) {
		prof_gil = xrc_tool_env("XRC_PROFILE_GIL") != 0;
		/* the calling (main) thread's own real-time timer: its samples blocked too; outside the executable a sample
		 * takes the nearest caller in it (backtrace, primed here: its first call loads the unwinder) */
		struct sigevent sev;
		timer_t tm;
		struct itimerspec its;
		void *bt[4];
		backtrace(bt, 4);
		memset(&sev, 0, sizeof sev);
		sev.sigev_notify = SIGEV_THREAD_ID;
		sev.sigev_signo = SIGPROF;
		sev._sigev_un._tid = (int)syscall(SYS_gettid);
		if (timer_create(CLOCK_MONOTONIC, &sev, &tm) == 0) {
			its.it_interval.tv_sec = 0; its.it_interval.tv_nsec = 1000000;
			if (xrc_tool_env("XRC_PROFILE_CPU_US") && atoi(xrc_tool_env("XRC_PROFILE_CPU_US")) >= 50) its.it_interval.tv_nsec = 1000L * atoi(xrc_tool_env("XRC_PROFILE_CPU_US")); /* (here: real time) */
			its.it_value = its.it_interval;
			timer_settime(tm, 0, &its, 0);
			fprintf(stderr, "xrc: XRC_PROFILE_WALL: the main thread, every ms of real time\n");
			return;
		}
	}
#endif
	setitimer(ITIMER_PROF, &it, 0);
}
#elif defined(__APPLE__) || defined(XRC_PS4) || defined(__EMSCRIPTEN__)
/* macOS, PS4: no sampling profiler (the Linux one above is built on Linux's linker symbols, /proc/self/maps and
 * per-thread timers) */
void xrc_prof_frame(void) {}
static void prof_start(void) {
	if (xrc_tool_env("XRC_PROFILE")) fprintf(stderr, "xrc: XRC_PROFILE: there is no profiler on this system\n");
}
#else
/* Windows: a sampler thread suspends each guest thread every millisecond (of real time) and reads its RIP; after
 * XRC_PROFILE_SECS (default 20; after XRC_PROFILE_DELAY seconds) it writes FILE: "guest host-offset thread guest-caller
 * time-us caller2 .. caller7" per sample (time: xrc_now_us; callers: the guest call stack below the top, 0 past its
 * bottom), the host offset relative to the image base (as `x86_64-w64-mingw32-nm` addresses minus the ImageBase), ~0
 * when the thread was outside the image (blocked in the system: then also "module+offset image-return", the system
 * address and the nearest 4 return addresses into the image, from a scan of its stack); and "#frame time-us" per Present in that time
 * (xrc_prof_frame): a slow frame's samples are the ones between its two Presents. Written by the sampler itself: a
 * process killed from WSL runs no exit handlers. */
void *xrc_prof_handles[XRC_MAXT];
#define NPROF (1u << 23) /* (8M samples, ~70 bytes each: 3.5 minutes of XRC_PROFILE_US=25) */
#define PROF_DEPTH 8
static unsigned long long *prof_frames;
static volatile unsigned prof_nframes, prof_on;
static volatile long prof_stop, prof_written; /* (xrc_exit_now: sampling ends and the file is written before the exit) */
#define NPFRAMES (1u << 20)
void xrc_prof_frame(void) {
	unsigned i;
	if (!prof_on) return;
	i = __atomic_fetch_add(&prof_nframes, 1u, __ATOMIC_RELAXED);
	if (i < NPFRAMES) prof_frames[i] = xrc_now_us();
}
extern volatile u32 xrc_gil_owner;         /* (xrc_thread.c) */
extern volatile int xrc_main_gil_waiting;
/* XRC_PROFILE_MAIN=1 + XRC_PROFILE_US: the light samples' host offset is the main thread's state -- fffffffe running,
 * fffffffc asleep in a wait (the frame limiter's mostly), fffffffb queued for the GIL; with each, when another thread holds
 * the GIL, a sample of that thread's guest stack (fffffffd, its thread number): what the main thread waits on */
static DWORD WINAPI prof_thread(LPVOID arg) {
	const char *file = (const char *)arg;
	const char *e = xrc_tool_env("XRC_PROFILE_SECS");
	unsigned secs = e && atoi(e) > 0 ? (unsigned)atoi(e) : 20, n = 0, k, j, nf;
	/* XRC_PROFILE_US=N with XRC_PROFILE_MAIN=1: the main thread (thread 0) only, two kinds of sample. Every N
	 * microseconds (spinning, not Sleep(1): ~2 ms) its guest call stack of dispatched calls is read without stopping it
	 * (host offset fffffffe in the file: no host PC; racy, harmless); every 1 ms at most it is also suspended for a
	 * full sample (each costs ~25 us of the main thread: suspending it every few us stops the game). At exit: the rates
	 * reached and how much of the time the main thread was held. */
	const char *us_e = xrc_tool_env("XRC_PROFILE_US");
	int main_only = xrc_tool_env("XRC_PROFILE_MAIN") != 0;
	LARGE_INTEGER qf, q0, q1, qnext;
	double us = us_e ? atof(us_e) : 0, held = 0;
	unsigned long long ticks = 0, nfull = 0;
	u32 *h = (u32 *)calloc(NPROF, 4), *st = (u32 *)calloc((size_t)NPROF * PROF_DEPTH, 4);
	unsigned long long *tm = (unsigned long long *)calloc(NPROF, 8);
	u8 *th = (u8 *)calloc(NPROF, 1);
	unsigned long long *rip = (unsigned long long *)calloc(NPROF, 8);
	u32 *hc = (u32 *)calloc((size_t)NPROF * 4, 4); /* (up to 4 return addresses into the image) */
	uintptr_t base = (uintptr_t)GetModuleHandleA(0), lim;
	static DWORD64 pstk[8192]; /* (a copy of a sampled stack: 64 KB -- the Vulkan driver's frames can be deep) */
	DWORD t0;
	FILE *f;
	{ /* the image's extent (its pages are all mapped: the call bytes before a return address can be read) */
		const IMAGE_DOS_HEADER *dh = (const IMAGE_DOS_HEADER *)base;
		const IMAGE_NT_HEADERS *nh = (const IMAGE_NT_HEADERS *)(base + (uintptr_t)dh->e_lfanew);
		lim = base + nh->OptionalHeader.SizeOfImage;
	}
	if (!h || !st || !tm || !th || !rip || !hc || !prof_frames) { fprintf(stderr, "xrc: profiler: out of memory\n"); return 0; }
	if ((e = xrc_tool_env("XRC_PROFILE_DELAY")) != 0 && atoi(e) > 0) Sleep((DWORD)atoi(e) * 1000u); /* (seconds before sampling) */
	prof_on = 1;
	t0 = GetTickCount();
	QueryPerformanceFrequency(&qf);
	QueryPerformanceCounter(&qnext);
	if (us > 0) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
	while (GetTickCount() - t0 < secs * 1000u && n + XRC_MAXT < NPROF && !prof_stop) {
		int i, na = __atomic_load_n(&nall, __ATOMIC_ACQUIRE);
		if (main_only && na > 1) na = 1;
		ticks++;
		if (main_only && us > 0 && na == 1) { /* (the light sample; a full one only every 1 ms) */
			static LARGE_INTEGER qfull;
			LARGE_INTEGER now;
			int d = TS_DEPTH(&tstacks[0]);
			QueryPerformanceCounter(&now);
			if (d < 0) d = 0;
			for (j = 0; j < PROF_DEPTH; j++) st[(size_t)n * PROF_DEPTH + j] = d > (int)j ? tstacks[0].calls[d - 1 - (int)j] : 0;
			h[n] = xrc_main_asleep_us ? 0xfffffffcu : xrc_main_gil_waiting ? 0xfffffffbu : 0xfffffffeu; th[n] = 0; rip[n] = 0; tm[n] = xrc_now_us();
			hc[(size_t)n * 4] = hc[(size_t)n * 4 + 1] = hc[(size_t)n * 4 + 2] = hc[(size_t)n * 4 + 3] = 0xffffffffu;
			n++;
			{ /* (and the GIL's holder when it is another thread: what the main thread waits for; host offset fffffffd) */
				u32 o = xrc_gil_owner;
				int k2, nt = __atomic_load_n(&nall, __ATOMIC_ACQUIRE);
				if (o && o != tstacks[0].tid)
					for (k2 = 1; k2 < nt; k2++)
						if (tstacks[k2].tid == o) {
							int d2 = TS_DEPTH(&tstacks[k2]);
							if (d2 < 0) d2 = 0;
							for (j = 0; j < PROF_DEPTH; j++) st[(size_t)n * PROF_DEPTH + j] = d2 > (int)j ? tstacks[k2].calls[d2 - 1 - (int)j] : 0;
							h[n] = 0xfffffffdu; th[n] = (u8)k2; rip[n] = 0; tm[n] = tm[n - 1];
							hc[(size_t)n * 4] = hc[(size_t)n * 4 + 1] = hc[(size_t)n * 4 + 2] = hc[(size_t)n * 4 + 3] = 0xffffffffu;
							n++;
							break;
						}
			}
			if (now.QuadPart - qfull.QuadPart < qf.QuadPart / 1000) na = 0;
			else qfull = now;
		}
		for (i = 0; i < na; i++) {
			CONTEXT ctx;
			HANDLE t = (HANDLE)xrc_prof_handles[i];
			QueryPerformanceCounter(&q0);
			if (!t || SuspendThread(t) == (DWORD)-1) continue;
			memset(&ctx, 0, sizeof ctx);
			ctx.ContextFlags = CONTEXT_CONTROL;
			if (GetThreadContext(t, &ctx)) {
				int d = TS_DEPTH(&tstacks[i]);
				rip[n] = CTX_PC(ctx);
				hc[(size_t)n * 4] = hc[(size_t)n * 4 + 1] = hc[(size_t)n * 4 + 2] = hc[(size_t)n * 4 + 3] = 0xffffffffu;
				if (CTX_PC(ctx) < base || CTX_PC(ctx) >= lim) {
					/* outside the image: the nearest return addresses into it, found by scanning the stack (copied with
					 * ReadProcessMemory, which fails instead of faulting) for values just after a call instruction in
					 * the image. (Not RtlVirtualUnwind: a thread stopped anywhere, e.g. in a driver without unwind data,
					 * can make it raise STATUS_BAD_FUNCTION_TABLE.) */
					SIZE_T got_b = 0;
					int got = 0;
					unsigned w;
					{ /* (as much as can be read: a read past the stack's top fails as a whole) */
						SIZE_T want = sizeof pstk - (CTX_SP(ctx) & 4095); /* (ending on a page boundary) */
						while (want >= 8 && (!ReadProcessMemory(GetCurrentProcess(), (LPCVOID)(uintptr_t)CTX_SP(ctx), pstk, want, &got_b) || !got_b)) {
							got_b = 0;
							want = want > 4096 ? want - 4096 : 0;
						}
					}
					for (w = 0; w < got_b / 8 && got < 4; w++) {
						DWORD64 q = pstk[w];
						const u8 *r = (const u8 *)(uintptr_t)q;
						if (q < base + 0x1000 + 8 || q >= lim) continue;
						if (CALL_BEFORE(r))
							hc[(size_t)n * 4 + got++] = (u32)(q - base);
					}
				}
				for (j = 0; j < PROF_DEPTH; j++) st[(size_t)n * PROF_DEPTH + j] = d > (int)j ? tstacks[i].calls[d - 1 - (int)j] : 0;
				h[n] = CTX_PC(ctx) >= base && CTX_PC(ctx) < lim ? (u32)(CTX_PC(ctx) - base) : 0xffffffffu;
				th[n] = (u8)i;
				tm[n] = xrc_now_us();
				n++;
			}
			ResumeThread(t);
			if (i == 0) { QueryPerformanceCounter(&q1); held += (double)(q1.QuadPart - q0.QuadPart); nfull++; }
		}
		if (us > 0) { /* (spin to the next tick: a missed one is not made up) */
			LARGE_INTEGER now;
			qnext.QuadPart += (LONGLONG)(us * (double)qf.QuadPart / 1e6);
			do { QueryPerformanceCounter(&now); YieldProcessor(); } while (now.QuadPart < qnext.QuadPart);
			if (now.QuadPart - qnext.QuadPart > qf.QuadPart / 1000) qnext = now;
		} else Sleep(1);
	}
	prof_on = 0;
	{
		double el = (double)(GetTickCount() - t0) / 1000.0;
		fprintf(stderr, "xrc: profiler: %llu ticks in %.1f s (%.0f a second), %llu full samples of the main thread (%.0f a second), which held it %.1f%% of the time (%.1f us each)\n",
		        ticks, el, el > 0 ? (double)ticks / el : 0.0, nfull, el > 0 ? (double)nfull / el : 0.0, el > 0 ? 100.0 * held / (double)qf.QuadPart / el : 0.0, nfull ? held / (double)qf.QuadPart * 1e6 / (double)nfull : 0.0);
	}
	nf = prof_nframes < NPFRAMES ? prof_nframes : NPFRAMES;
	if ((f = fopen(file, "w")) != 0) {
		for (k = 0; k < nimps; k++) fprintf(f, "# %08x %s!%s\n", XRC_IMP_BASE + 16u * k, imps[k].dll, imps[k].name);
		for (k = 0; k < (unsigned)__atomic_load_n(&nall, __ATOMIC_ACQUIRE); k++) fprintf(f, "#thread %u %x\n", k, tstacks[k].tid);
		for (k = 0; k < nf; k++) fprintf(f, "#frame %llu\n", prof_frames[k]);
		for (k = 0; k < n; k++) {
			u32 *s = st + (size_t)k * PROF_DEPTH;
			fprintf(f, "%08x %x %u %08x %llu", s[0], h[k], th[k], s[1], tm[k]);
			for (j = 2; j < PROF_DEPTH; j++) fprintf(f, " %08x", s[j]);
			if (h[k] == 0xffffffffu) { /* outside: the module and offset, and the image's return address below it */
				HMODULE m = 0;
				char mn[MAX_PATH], *b;
				static HMODULE lm; static char lmn[MAX_PATH];
				if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)(uintptr_t)rip[k], &m) && m) {
					if (m != lm) { lm = m; if (!GetModuleFileNameA(m, lmn, sizeof lmn)) strcpy(lmn, "?"); }
					strcpy(mn, lmn);
					b = strrchr(mn, '\\');
					fprintf(f, " %s+%llx", b ? b + 1 : mn, (unsigned long long)(rip[k] - (uintptr_t)m));
				} else fprintf(f, " ?+%llx", rip[k]);
				for (j = 0; j < 4; j++) fprintf(f, " %x", hc[(size_t)k * 4 + j]);
			}
			fputc('\n', f);
		}
		fclose(f);
	}
	fprintf(stderr, "xrc: %u profile samples, %u frames in %s\n", n, nf, file);
	InterlockedExchange(&prof_written, 1);
	return 0;
}
/* (the exit: a sampling in progress ends there and its file is written -- up to 60 s) */
static void prof_finish(void) {
	int k;
	if (!prof_on || prof_written) return;
	InterlockedExchange(&prof_stop, 1);
	fprintf(stderr, "xrc: ending: writing the profile first\n");
	for (k = 0; k < 6000 && !prof_written; k++) Sleep(10);
}
static void prof_start(void) {
	const char *file = xrc_tool_env("XRC_PROFILE");
	if (!file || !*file) return;
	prof_frames = (unsigned long long *)calloc(NPFRAMES, 8);
	CloseHandle(CreateThread(0, 0, prof_thread, (LPVOID)file, 0, 0));
}
#endif

/* ------------------------------------------------------------------------------------------------ ending */
#ifndef XRC_CLOSE_WAIT_MS
#define XRC_CLOSE_WAIT_MS 3000
#endif
void xrc_audio_silence(void) {
	host_audio_silence_all();
}
#ifndef _WIN32
#include <dlfcn.h>
void *xrc_dlopen_any(const char *env, const char *const *names, int flags, const char **found) {
	static char pick[4200];
	const char *e = env ? xrc_getenv(env) : 0;
	void *h;
	int k;
	if (e && *e) { /* (only that one: a wrong path should say so, not quietly load another) */
		if (!(h = dlopen(e, flags))) fprintf(stderr, "xrc: %s=%s does not load: %s\n", env, e, dlerror());
		if (found) *found = e;
		return h;
	}
	for (k = 0; names[k]; k++)
		if ((h = dlopen(names[k], flags)) != 0) { if (found) *found = names[k]; return h; }
#ifdef __APPLE__
	{
		char exe[4096], dir[4096];
		uint32_t sz = (uint32_t)sizeof exe;
		const char *dirs[4] = {0, "/opt/homebrew/lib", "/usr/local/lib", 0};
		char *sl;
		int d;
		if (_NSGetExecutablePath(exe, &sz) == 0 && realpath(exe, dir) && (sl = strrchr(dir, '/')) != 0) { *sl = 0; dirs[0] = dir; }
		for (d = dirs[0] ? 0 : 1; dirs[d]; d++)
			for (k = 0; names[k]; k++) {
				if (strchr(names[k], '/')) continue;
				snprintf(pick, sizeof pick, "%s/%s", dirs[d], names[k]);
				if ((h = dlopen(pick, flags)) != 0) { if (found) *found = pick; return h; }
			}
	}
#endif
	return 0;
}
/* SDL2: the system's own, by its full path first (2026-11-22: added to Steam as a non-Steam game, the sound broke --
 * Steam starts it with LD_LIBRARY_PATH (macOS: DYLD_*) pointing at the Steam Runtime's libraries, and a search by name
 * found Steam's SDL2, with the runtime's older audio libraries under it). By name after that (NixOS, Guix, other
 * layouts), XRC_SDL_LIB before all (the macOS .app's own: build_game.odin writes it to the .cfg). The one loaded is
 * logged (xrc_sdl2_loaded) */
static const char *sdl2_found;
const char *xrc_sdl2_loaded(void) { return sdl2_found ? sdl2_found : "?"; }
void *xrc_dlopen_sdl2(int flags) {
	static const char *const names[] = {
#ifdef __APPLE__
		"/opt/homebrew/lib/libSDL2-2.0.0.dylib", "/usr/local/lib/libSDL2-2.0.0.dylib", "/Library/Frameworks/SDL2.framework/SDL2",
		"libSDL2-2.0.0.dylib", "libSDL2.dylib",
#else
#if defined(__aarch64__)
		"/usr/lib/aarch64-linux-gnu/libSDL2-2.0.so.0", "/lib/aarch64-linux-gnu/libSDL2-2.0.so.0",
#elif defined(__x86_64__)
		"/usr/lib/x86_64-linux-gnu/libSDL2-2.0.so.0", "/lib/x86_64-linux-gnu/libSDL2-2.0.so.0",
#endif
		/* (Fedora / openSUSE: lib64; Arch / SteamOS: lib -- a 32-bit one there, as on Fedora, does not load and is skipped) */
		"/usr/lib64/libSDL2-2.0.so.0", "/lib64/libSDL2-2.0.so.0", "/usr/lib/libSDL2-2.0.so.0", "/lib/libSDL2-2.0.so.0",
		"/usr/local/lib64/libSDL2-2.0.so.0", "/usr/local/lib/libSDL2-2.0.so.0",
		"libSDL2-2.0.so.0", "libSDL2.so",
#endif
		0};
	void *h;
	sdl2_found = 0;
	h = xrc_dlopen_any("XRC_SDL_LIB", names, flags, &sdl2_found);
	if (!h) sdl2_found = 0;
	return h;
}
void *xrc_dlsym(void *lib, const char *name) { return dlsym(lib, name); }
#else
/* Windows: SDL2 is linked into the game (libSDL2.a, sdl_static.c; no SDL2.dll since 2026-11-22): "the library" is its
 * table of the functions the runtime uses */
void *xrc_sdl_static_sym(const char *name);
static char sdl_static_lib;
void *xrc_dlopen_sdl2(int flags) { (void)flags; return &sdl_static_lib; }
const char *xrc_sdl2_loaded(void) { return "linked into the game"; }
void *xrc_dlsym(void *lib, const char *name) { return lib == (void *)&sdl_static_lib ? xrc_sdl_static_sym(name) : (void *)GetProcAddress((HMODULE)lib, name); }
#endif
#ifdef _WIN32
static DWORD WINAPI cexit_thread(LPVOID p) { (void)p; _cexit(); return 0; }
#endif
#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
static void *exit_watch(void *p) {
	struct timespec ts = {3, 0};
	while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {}
	xrc_log("xrc: the exit handlers took over 3 s: the game ends anyway\n");
	_exit(*(int *)p);
	return 0;
}
#endif
void xrc_exit_now(int code) {
	static volatile long ending;
	xrc_audio_silence();
#ifdef _WIN32
	if (InterlockedExchange(&ending, 1)) for (;;) Sleep(INFINITE); /* (the other caller ends it) */
#ifndef XRC_NO_TOOLS
	prof_finish();
	xrc_prof_finish();
#endif
	fflush(stdout);
	/* the atexit handlers and the streams' flush, without ExitProcess's DLL detach -- on a thread of its own, 3 s at
	 * most (2026-12-20, WhiteRecomp #71: QUIT GAME did not end the game on Windows on ARM; an atexit handler -- the
	 * pipeline cache's save in the GPU driver, a log flush -- that blocks must not keep the game running) */
	{
		HANDLE ct = CreateThread(0, 0, cexit_thread, 0, 0, 0);
		if (ct) { if (WaitForSingleObject(ct, 3000) != WAIT_OBJECT_0) xrc_log("xrc: the exit handlers took over 3 s: the game ends anyway\n"); }
		else _cexit();
	}
	(fflush)(stderr); TerminateProcess(GetCurrentProcess(), (UINT)code);
	for (;;) Sleep(INFINITE);
#else
	if (__sync_lock_test_and_set(&ending, 1)) for (;;) pause();
#ifdef __ANDROID__
	xrc_android_exit(code); /* (the activity finished first: Android does not restart it) */
#endif
#ifndef __EMSCRIPTEN__
	{ /* (as on Windows, above: an exit handler that blocks -- the pipeline cache's save in the GPU driver -- must not keep
	   * the game running unseen: the end after 3 s. 2026-12-24) */
		static int ec;
		pthread_t w;
		ec = code;
		if (pthread_create(&w, 0, exit_watch, &ec) == 0) pthread_detach(w);
	}
#endif
	exit(code);
#endif
}
#ifdef _WIN32
static DWORD WINAPI close_watch(LPVOID p) {
	(void)p;
	Sleep(XRC_CLOSE_WAIT_MS);
	fprintf(stderr, "xrc: the window was closed and the game did not end in %d ms: ending it\n", XRC_CLOSE_WAIT_MS);
	xrc_exit_now(0);
	return 0;
}
#else
static void *close_watch(void *p) {
	(void)p;
	usleep(XRC_CLOSE_WAIT_MS * 1000);
	fprintf(stderr, "xrc: the window was closed and the game did not end in %d ms: ending it\n", XRC_CLOSE_WAIT_MS);
	xrc_exit_now(0);
	return 0;
}
#endif
int xrc_view_w, xrc_view_h;
void *xrc_view_window;
/* XRC_STRETCH=1 (the launcher's Window Scaling: Stretch): the picture fills the window, its proportions not kept --
 * no black bars when the window is not 16:9 (maximized: the title bar and taskbar take some of the height) */
int xrc_view_stretch(void) {
	static int on = -1;
	static unsigned g;
	if (on < 0 || XRC_ENV_CHANGED(g)) { const char *e = xrc_getenv("XRC_STRETCH"); on = e && atoi(e) != 0; }
	return on;
}
/* where the picture goes in a cw x ch window (be_present and the pointer's mapping alike) */
void xrc_view_rect(int cw, int ch, int vw, int vh, int *x0, int *y0, int *w, int *h) {
	double sx = (double)cw / vw, sy = (double)ch / vh, s = sx < sy ? sx : sy;
	if (xrc_view_stretch()) { *x0 = *y0 = 0; *w = cw; *h = ch; return; }
	*w = (int)(vw * s); *h = (int)(vh * s);
	*x0 = (cw - *w) / 2; *y0 = (ch - *h) / 2;
}
int xrc_view_map(int cw, int ch, int *x0, int *y0, int *w, int *h) {
	if (xrc_view_w <= 0 || xrc_view_h <= 0 || cw <= 0 || ch <= 0 || (cw == xrc_view_w && ch == xrc_view_h)) return 0;
	xrc_view_rect(cw, ch, xrc_view_w, xrc_view_h, x0, y0, w, h);
	return *w > 0 && *h > 0;
}
void xrc_close_requested(void) {
	static volatile long started;
#ifdef _WIN32
	HANDLE h;
	if (InterlockedExchange(&started, 1)) return;
	if ((h = CreateThread(0, 0, close_watch, 0, 0, 0))) CloseHandle(h);
#else
	pthread_t t;
	if (__sync_lock_test_and_set(&started, 1)) return;
	if (!pthread_create(&t, 0, close_watch, 0)) pthread_detach(t);
#endif
}

/* ------------------------------------------------------------------------------------------------ entry */
#ifdef _WIN32
/* Ctrl-C / Ctrl-Break / the console closing (a timeout from WSL): end now. The default handler's ExitProcess can hang
 * in a DLL's detach (the driver's threads killed mid-call). */
static BOOL WINAPI on_console(DWORD ev) {
	(void)ev;
	xrc_audio_silence();
	(fflush)(stderr);
	TerminateProcess(GetCurrentProcess(), 124);
	return TRUE;
}
#endif
/* <this program without its extension>.cfg beside it (the launcher writes WhiteRecomp.cfg): "NAME=value" lines, each
 * set in the environment unless it is set already (XRC_GAME_DIR, XRC_CDRIVE, ...); XRC_EXE is the
 * game's exe when the command line names none -- so the built game starts by itself, with a double click. */
/* a build without the Vulkan renderer (the headless targets) with XRC_FRAME_LIMIT: the frame limiter's vsync inputs
 * (vk_d3d9.c's) as "no vsync" -- the limiter holds the frames itself */
#ifndef XRC_VULKAN
int xrc_vk_vsync, xrc_display_hz, xrc_vk_present_wait;
unsigned xrc_vk_vsync_frames;
unsigned long long xrc_present_block_us;
#endif
#ifdef XRC_NAN_PROBE
unsigned long long xrc_nonfinite_n[2];
/* where the NaN tests found one: host addresses (the page code after the call) and their counts, the top ones printed by
 * xrc_nan_sites_print (with the frame line) */
#define NS_N 4096
static struct { void *a; unsigned long long n; } nan_site[NS_N];
__attribute__((noinline)) void xrc_nan_hit(int k) {
	void *a = __builtin_return_address(0);
	unsigned h = (unsigned)(((unsigned long long)(size_t)a >> 2) * 2654435761u) % NS_N, i;
	__atomic_fetch_add(&xrc_nonfinite_n[k], 1, __ATOMIC_RELAXED);
	for (i = 0; i < 64; i++, h = (h + 1) % NS_N) {
		if (nan_site[h].a == a) { nan_site[h].n++; return; }
		if (!nan_site[h].a) { nan_site[h].a = a; nan_site[h].n = 1; return; }
	}
}
void xrc_nan_sites_print(void) {
	int k, i, best;
	unsigned char used[NS_N];
	memset(used, 0, sizeof used);
	for (k = 0; k < 16; k++) {
		best = -1;
		for (i = 0; i < NS_N; i++) if (nan_site[i].a && !used[i] && (best < 0 || nan_site[i].n > nan_site[best].n)) best = i;
		if (best < 0) break;
		used[best] = 1;
		fprintf(stderr, "xrc:   nan site %p: %llu\n", nan_site[best].a, nan_site[best].n);
	}
}
#endif
char xrc_cfg_path[4096]; /* (the .cfg read -- the one the in-game menu, xrc_menu.c, writes its changes into) */
#ifdef XRC_PS4
/* PS4: the program's "own path" for its .cfg and log. The app's folder (/app0: the package, read-only) holds a default
 * ff13.cfg; XRC_PS4_DATA (/data/WhiteRecomp: the console's writable storage) the player's -- read instead when it is
 * there, and where the in-game menu writes, the log goes. p: that folder's "ff13" (the .cfg / .log beside it). */
#include <sys/stat.h>
static size_t xrc_ps4_base(char *p, size_t n) {
	FILE *f;
	mkdir(XRC_PS4_DATA, 0777);
	if ((f = fopen(XRC_PS4_DATA "/ff13.cfg", "r")) != 0) { fclose(f); return (size_t)snprintf(p, n, "%s", XRC_PS4_DATA "/ff13"); }
	snprintf(xrc_cfg_path, sizeof xrc_cfg_path, "%s", XRC_PS4_DATA "/ff13.cfg"); /* (the menu's changes: written there) */
	return (size_t)snprintf(p, n, "/app0/ff13");
}
#endif
static void load_cfg(void) {
	char self[4096], line[4096];
	FILE *f;
	size_t n;
	char *dot, *sl;
#ifdef _WIN32
	n = GetModuleFileNameA(0, self, (DWORD)sizeof self - 8);
#elif defined(XRC_IOS)
	/* (iOS: the app bundle is read-only -- the app's Documents folder instead, set by xrc_ios.c: its <App>.cfg) */
	n = xrc_getenv("XRC_APP_BASE") ? (size_t)snprintf(self, sizeof self, "%s", xrc_getenv("XRC_APP_BASE")) : 0;
#elif defined(__APPLE__)
	{
		uint32_t sz = (uint32_t)sizeof self - 8;
		char raw[4096];
		n = 0;
		if (_NSGetExecutablePath(raw, &sz) == 0 && realpath(raw, self)) n = strlen(self);
	}
#elif defined(__ANDROID__)
	/* (the program is the system's app_process: the app's own folder instead, set by xrc_android.c -- its ff13.cfg) */
	n = xrc_getenv("XRC_APP_DIR") ? (size_t)snprintf(self, sizeof self, "%s/ff13", xrc_getenv("XRC_APP_DIR")) : 0;
#elif defined(XRC_PS4)
	n = xrc_ps4_base(self, sizeof self);
#elif defined(__EMSCRIPTEN__)
	n = (size_t)snprintf(self, sizeof self, "/WhiteRecomp/ff13"); /* (the browser: the player's folder, xrc_wasm.c) */
#else
	ssize_t r = readlink("/proc/self/exe", self, sizeof self - 8);
	n = r > 0 ? (size_t)r : 0;
#endif
	if (!n || n >= sizeof self - 8) return;
	self[n] = 0;
	dot = strrchr(self, '.');
	sl = strrchr(self, '/');
	if (!sl || (strrchr(self, '\\') && strrchr(self, '\\') > sl)) sl = strrchr(self, '\\');
	if (dot && (!sl || dot > sl)) strcpy(dot, ".cfg"); else strcat(self, ".cfg");
#if !defined(_WIN32) && !defined(__APPLE__) && !defined(__ANDROID__)
	/* a Linux AppImage: the .cfg beside the .AppImage and named after it (WhiteRecomp-x86_64.cfg), when there, instead of
	 * the one inside -- the launcher keeps it up to date with its Game Options, which then need no Build (2026-11-30) */
	{
		const char *ai = xrc_getenv("APPIMAGE");
		if (ai && *ai && strlen(ai) < sizeof self - 8) {
			char o[4096], *od, *os;
			snprintf(o, sizeof o, "%s", ai);
			od = strrchr(o, '.'); os = strrchr(o, '/');
			if (od && (!os || od > os)) strcpy(od, ".cfg"); else strcat(o, ".cfg");
			if ((f = fopen(o, "r"))) { fclose(f); snprintf(self, sizeof self, "%s", o); sl = strrchr(self, '/'); }
			snprintf(xrc_cfg_path, 4096, "%s", o); /* (the menu's changes beside the .AppImage: the one inside is read-only) */
		}
	}
#endif
	if (!xrc_cfg_path[0]) snprintf(xrc_cfg_path, 4096, "%s", self);
	if (!(f = fopen(self, "r"))) return;
	if (sl) sl[1] = 0; else self[0] = 0; /* (self: the program's folder, for the values that start with ./) */
	while (fgets(line, sizeof line, f)) {
		char *eq = strchr(line, '='), *e, *v;
		char full[8192];
		if (line[0] == '#' || !eq) continue;
		*eq = 0;
		for (e = eq + 1 + strlen(eq + 1); e > eq + 1 && (e[-1] == '\n' || e[-1] == '\r'); ) *--e = 0;
		if (xrc_getenv(line)) continue;
		/* a value starting with ./ is a path from the program's folder (a cross-compiled build's .cfg: the folder
		 * is copied to the other machine, the game's install beside it) */
		v = eq + 1;
		if (v[0] == '.' && (v[1] == '/' || v[1] == '\\')) { snprintf(full, sizeof full, "%s%s", self, v + 2); v = full; }
		xrc_setenv(line, v, 0);
	}
	fclose(f);
}
/* ---- the log file (Windows, Linux, macOS; Android: ff13.log, xrc_android.c). Everything the program prints -- stdout
 * and stderr: the runtime's lines, the crash report, the libraries' own (SDL, the Vulkan loader and layers, MoltenVK)
 * -- goes to <program>.log beside the program (WhiteRecomp.log; a Linux AppImage: beside the .AppImage), a new one
 * each run, the last run's kept as <program>.prev.log. Nobody has to redirect anything: stdout and stderr ARE that
 * file from the start of main (written as they are printed; Windows: within 100 ms -- log_buffer_start -- and at once
 * on a crash or an exit), and where they went before (a
 * terminal, Windows' console, a pipe) gets a copy from a thread that follows the file (log_echo_flush: what is left,
 * on every way out). Started with its output already in that very file (a shell's redirect to it): left as it is.
 * XRC_LOG_FILE=path: that file instead; XRC_LOG_FILE=0: none (the output stays where it was). Until 2026-11-22 only
 * macOS had a log file, and only without a terminal. */
#ifndef __ANDROID__
#include <fcntl.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <io.h>
#define LOG_OPEN_W(p) _open((p), _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY, _S_IREAD | _S_IWRITE)
#define LOG_OPEN_R(p) _open((p), _O_RDONLY | _O_BINARY)
#define LOG_READ _read
#define LOG_WRITE _write
#else
#define LOG_OPEN_W(p) open((p), O_WRONLY | O_CREAT | O_TRUNC, 0644)
#define LOG_OPEN_R(p) open((p), O_RDONLY)
#define LOG_READ read
#define LOG_WRITE write
#endif
static int log_in = -1, log_out = -1; /* the log file read back / where the output went before (-1: nowhere) */
static volatile int log_busy;
/* the program's own path less its extension (the AppImage's, for one), into p; 0: not known */
static int log_program_base(char *p, size_t n) {
	char *sl, *dot;
#ifdef _WIN32
	DWORD k = GetModuleFileNameA(0, p, (DWORD)n);
	if (k == 0 || k >= n) return 0;
	sl = strrchr(p, '\\');
#else
#if defined(XRC_IOS)
	/* (iOS: Documents/<App> -- xrc_ios.c already sends the output to its .log from the start: left as it is) */
	if (!xrc_getenv("XRC_APP_BASE") || strlen(xrc_getenv("XRC_APP_BASE")) + 16 >= n) return 0;
	snprintf(p, n, "%s", xrc_getenv("XRC_APP_BASE"));
#elif defined(__APPLE__)
	char raw[4096];
	uint32_t sz = (uint32_t)sizeof raw;
	if (_NSGetExecutablePath(raw, &sz) != 0 || !realpath(raw, p)) return 0;
#else
	ssize_t k;
#ifdef XRC_PS4
	if (xrc_ps4_base(p, n)) { (void)k; snprintf(p, n, "%s", XRC_PS4_DATA "/ff13"); return 1; } /* (the log: always in the writable folder) */
#endif
#ifdef __EMSCRIPTEN__
	(void)k; snprintf(p, n, "/WhiteRecomp/ff13"); return 1;
#endif
	if (xrc_getenv("APPIMAGE") && *xrc_getenv("APPIMAGE") && strlen(xrc_getenv("APPIMAGE")) < n) snprintf(p, n, "%s", xrc_getenv("APPIMAGE")); /* (not in its read-only mount) */
	else if ((k = readlink("/proc/self/exe", p, n - 1)) > 0) p[k] = 0;
	else return 0;
#endif
	sl = strrchr(p, '/');
#endif
	dot = strrchr(p, '.');
	if (dot && (!sl || dot > sl)) *dot = 0;
	return strlen(p) + 16 < n;
}
/* the new lines of the log to where the output went before; spin lock: also called from a crash handler */
static void log_echo_flush(void) {
	char b[16384];
	int n, tries = 0;
	if (log_in < 0) return;
	(fflush)(stdout); (fflush)(stderr);
	while (__sync_lock_test_and_set(&log_busy, 1)) {
		if (++tries > 2000) return; /* (~0.2 s: the thread holding it is stuck -- the file has it all anyway) */
#ifdef _WIN32
		Sleep(0);
#else
		usleep(100);
#endif
	}
	while ((n = (int)LOG_READ(log_in, b, sizeof b)) > 0) {
		int off = 0;
		while (off < n) {
			int w = (int)LOG_WRITE(log_out, b + off, (unsigned)(n - off));
			if (w <= 0) { off = n; break; }
			off += w;
		}
	}
	__sync_lock_release(&log_busy);
}
static void *log_echo_thread(void *a) {
	(void)a;
	for (;;) {
		log_echo_flush();
#ifdef _WIN32
		Sleep(30);
#else
		usleep(30000);
#endif
	}
	return 0;
}
static void log_echo_at_exit(void) { log_echo_flush(); }
static void log_file_start(void) {
	char path[4096], prev[4100];
	const char *e = xrc_getenv("XRC_LOG_FILE");
	int fd, out = -1, same = 0;
	if (e && !strcmp(e, "0")) return;
	if (e && *e && strlen(e) < sizeof path) snprintf(path, sizeof path, "%s", e);
	else if (log_program_base(path, sizeof path - 8)) strcat(path, ".log");
	else return;
	{ /* (already in that file: left as it is) */
#ifdef _WIN32
		HANDLE h2 = (HANDLE)_get_osfhandle(2), hf;
		BY_HANDLE_FILE_INFORMATION a, b;
		hf = CreateFileA(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0, OPEN_EXISTING, 0, 0);
		if (hf != INVALID_HANDLE_VALUE) {
			same = h2 != INVALID_HANDLE_VALUE && GetFileType(h2) == FILE_TYPE_DISK && GetFileInformationByHandle(h2, &a) &&
			       GetFileInformationByHandle(hf, &b) && a.dwVolumeSerialNumber == b.dwVolumeSerialNumber &&
			       a.nFileIndexHigh == b.nFileIndexHigh && a.nFileIndexLow == b.nFileIndexLow;
			CloseHandle(hf);
		}
#else
		struct stat a, b;
		same = fstat(2, &a) == 0 && stat(path, &b) == 0 && S_ISREG(a.st_mode) && a.st_dev == b.st_dev && a.st_ino == b.st_ino;
#endif
		if (same) return;
	}
	snprintf(prev, sizeof prev, "%.*s.prev.log", (int)(strlen(path) - 4), path); /* (the last run's) */
	remove(prev);
	rename(path, prev);
	if ((fd = LOG_OPEN_W(path)) < 0) return;
	(fflush)(stdout); (fflush)(stderr);
	{ /* where the output went before: copied there too, unless that was nowhere */
#ifdef _WIN32
		HANDLE h2 = (HANDLE)_get_osfhandle(_fileno(stderr));
		DWORD mode, t = h2 != INVALID_HANDLE_VALUE && h2 ? GetFileType(h2) : FILE_TYPE_UNKNOWN;
		if (t == FILE_TYPE_DISK || t == FILE_TYPE_PIPE || (t == FILE_TYPE_CHAR && GetConsoleMode(h2, &mode))) out = _dup(_fileno(stderr));
		if (out >= 0) _setmode(out, _O_BINARY);
		if (_fileno(stderr) < 0) freopen("NUL", "w", stderr); /* (no stderr at all: one to point at the file) */
		if (_fileno(stdout) < 0) freopen("NUL", "w", stdout);
		_dup2(fd, _fileno(stderr));
		_dup2(fd, _fileno(stdout));
		SetStdHandle(STD_ERROR_HANDLE, (HANDLE)_get_osfhandle(_fileno(stderr))); /* (the libraries that write to the handles) */
		SetStdHandle(STD_OUTPUT_HANDLE, (HANDLE)_get_osfhandle(_fileno(stdout)));
#else
		struct stat a, nul;
		if (fstat(2, &a) == 0 && !(S_ISCHR(a.st_mode) && stat("/dev/null", &nul) == 0 && a.st_rdev == nul.st_rdev)) out = dup(2);
		dup2(fd, 2);
		dup2(fd, 1);
#endif
	}
	if (fd > 2) {
#ifdef _WIN32
		_close(fd);
#else
		close(fd);
#endif
	}
	setvbuf(stdout, 0, _IOLBF, 0);
	if (out >= 0 && (log_in = LOG_OPEN_R(path)) >= 0) {
		pthread_t t;
		log_out = out;
		atexit(log_echo_at_exit);
		if (pthread_create(&t, 0, log_echo_thread, 0) == 0) pthread_detach(t);
	}
}
void xrc_log_flush(void) { log_echo_flush(); }
#else
void xrc_log_flush(void) {}
#endif
/* stderr (the log): buffered, 64 KB, written out every 100 ms by a thread of its own (and on every exit: the fatal
 * and crash paths flush it). It was unbuffered -- on Windows mingw's printf then writes a line in many small pieces, one
 * WriteFile each: 2026-11-22's hitch profile found the renderer's 600-frame report (XRC_VK_LOG) taking ~100 ms of the
 * main thread every 10 s. XRC_LOG_UNBUFFERED=1: as before. Windows only: elsewhere stderr stays unbuffered (one write per line already; on macOS, buffered
 * and freopen'd to WhiteRecomp.log, the game's lines went missing from the log -- 2026-11-22 Mac report). */
static void *log_flusher(void *a) {
	(void)a;
	for (;;) {
#ifdef _WIN32
		Sleep(100);
#else
		usleep(100000);
#endif
		(fflush)(stderr);
	}
	return 0;
}
static void log_buffer_start(void) {
	pthread_t t;
#ifndef _WIN32
	setvbuf(stderr, 0, _IONBF, 0);
	return;
#endif
	if (xrc_getenv("XRC_LOG_UNBUFFERED") && atoi(xrc_getenv("XRC_LOG_UNBUFFERED"))) { setvbuf(stderr, 0, _IONBF, 0); return; }
	setvbuf(stderr, 0, _IOFBF, 1u << 16);
	if (pthread_create(&t, 0, log_flusher, 0) == 0) pthread_detach(t); else setvbuf(stderr, 0, _IONBF, 0);
}
/* A launcher cannot swap the game's libraries (2026-11-22: added to Steam as a non-Steam game, the sound broke, on
 * Windows and Linux alike):
 *   - SDL_DYNAMIC_API: even linked in (Windows), SDL loads the library that variable names and sends every call to
 *     it. Cleared before SDL's first call, everywhere.
 *   - Linux: Steam starts its games with LD_LIBRARY_PATH on the Steam Runtime's folders (ubuntu12_32/steam-runtime,
 *     ubuntu12_64), and every library loaded by name -- SDL2's sound servers (PulseAudio, PipeWire, ALSA), the
 *     Vulkan loader -- came from there. The game starts itself again (exec: the same process) without those folders,
 *     once. Not inside Steam's container runtime (pressure-vessel) or a Flatpak: there the paths are that runtime's
 *     own and needed. XRC_KEEP_LD_PATH=1: left as it is.
 * What was removed is logged once the log is open (env_guard_log). */
static void env_guard(char **argv) {
	const char *d = xrc_getenv("SDL_DYNAMIC_API");
	if (d && *d) { /* (kept for the log, which opens later -- and after a start again: env_guard_log) */
		xrc_setenv("XRC_DYNAPI_CLEARED", d, 1);
	}
	xrc_unsetenv("SDL_DYNAMIC_API");
#if defined(__linux__) && !defined(__ANDROID__)
	{
		const char *lp = xrc_getenv("LD_LIBRARY_PATH");
		if (lp && *lp && !xrc_getenv("XRC_LDPATH_CLEANED") && !(xrc_getenv("XRC_KEEP_LD_PATH") && atoi(xrc_getenv("XRC_KEEP_LD_PATH"))) &&
		    !xrc_getenv("PRESSURE_VESSEL_RUNTIME") && !xrc_getenv("FLATPAK_ID") && access("/.flatpak-info", F_OK) != 0 &&
		    access("/run/pressure-vessel", F_OK) != 0) {
			size_t n = strlen(lp) + 1;
			char *orig = strdup(lp), *tmp = strdup(lp), *keep = (char *)calloc(1, n), *gone = (char *)calloc(1, n), *s, *save = 0;
			if (orig && tmp && keep && gone) {
				for (s = strtok_r(tmp, ":", &save); s; s = strtok_r(0, ":", &save)) {
					char *to = strstr(s, "steam-runtime") || strstr(s, "/ubuntu12_32") || strstr(s, "/ubuntu12_64") ? gone : keep;
					if (*to) strcat(to, ":");
					strcat(to, s);
				}
				if (*gone) {
					xrc_setenv("XRC_LDPATH_CLEANED", gone, 1);
					if (*keep) xrc_setenv("LD_LIBRARY_PATH", keep, 1);
					else xrc_unsetenv("LD_LIBRARY_PATH");
					execv("/proc/self/exe", argv);
					/* (it did not start: on as it is) */
					xrc_setenv("LD_LIBRARY_PATH", orig, 1);
					xrc_setenv("XRC_LDPATH_CLEANED", "(exec failed: kept)", 1);
				}
			}
			free(orig); free(tmp); free(keep); free(gone);
		}
	}
#else
	(void)argv;
#endif
}
static void env_guard_log(void) {
	const char *g = xrc_getenv("XRC_LDPATH_CLEANED"), *dy = xrc_getenv("XRC_DYNAPI_CLEARED");
	if (dy && *dy) xrc_log("xrc: SDL_DYNAMIC_API=%s was set (it swaps SDL for another library): cleared\n", dy);
	if (g && *g) xrc_log("xrc: started again without the Steam Runtime's library folders (LD_LIBRARY_PATH): %.600s\n", g);
}
#ifdef XRC_PS4
#define main xrc_ps4_main /* (xrc_ps4.c: main runs it on a big stack) */
#endif
#ifdef XRC_IOS
#define main xrc_ios_game_main /* (xrc_ios.c: the app's main runs UIKit, this on a thread of its own) */
#endif
#ifdef _WIN32
/* a stop before the window: said in a message too (a player build prints nothing else, and has no console) */
static void win_stop_box(const char *msg) {
	xrc_log_flush();
	MessageBoxA(0, msg, "The game cannot start", 0x10 | 0x40000 /* MB_ICONERROR | MB_TOPMOST */);
}
static int file_here(const char *p) {
	DWORD a = GetFileAttributesA(p);
	return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
/* The game's folder is not where the .cfg says (2026-12-16, WhiteRecomp #71: a Windows on ARM build's "./FINAL FANTASY
 * XIII" beside it had no game in it -- a shortcut in its place, or nothing copied yet -- and the game ended without a
 * word): the folder of that name in the PC's Steam libraries instead (Steam's registry keys, the usual places, each
 * one's steamapps\libraryfolders.vdf), XRC_GAME_DIR and XRC_EXE set to it; else a message that says where it looked.
 * The exe's path is the game folder's and the rest (white_data\prog\win\bin\ffxiiiimg.exe, LRFF13.exe ...). */
static int game_dir_check(void) {
	const char *gd = xrc_getenv("XRC_GAME_DIR"), *ex = xrc_getenv("XRC_EXE");
	static char roots[4][1024], libs[24][1024], cexe[2048];
	char name[260], rest[1024], cdir[1400], msg[2600];
	size_t gl, s;
	int nr = 0, nl = 0, i, j;
	DWORD k, t;
	if (!ex || !*ex || file_here(ex)) return 1; /* (there, or no .cfg path to check: as before) */
	if (!gd || !*gd) goto none;
	gl = strlen(gd);
	while (gl && (gd[gl - 1] == '/' || gd[gl - 1] == '\\')) gl--;
	if (_strnicmp(ex, gd, gl) != 0 || (ex[gl] != '/' && ex[gl] != '\\')) goto none; /* (an exe outside the game folder) */
	snprintf(rest, sizeof rest, "%s", ex + gl + 1);
	for (s = gl; s && gd[s - 1] != '/' && gd[s - 1] != '\\' && gd[s - 1] != ':'; s--) {}
	snprintf(name, sizeof name, "%.*s", (int)(gl - s), gd + s);
	if (!name[0]) goto none;
	k = sizeof roots[0];
	if (RegGetValueA(HKEY_CURRENT_USER, "Software\\Valve\\Steam", "SteamPath", RRF_RT_REG_SZ, &t, roots[nr], &k) == ERROR_SUCCESS) nr++;
	k = sizeof roots[0];
	if (RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\WOW6432Node\\Valve\\Steam", "InstallPath", RRF_RT_REG_SZ, &t, roots[nr], &k) == ERROR_SUCCESS) nr++;
	snprintf(roots[nr++], sizeof roots[0], "C:\\Program Files (x86)\\Steam");
	snprintf(roots[nr++], sizeof roots[0], "C:\\Program Files\\Steam");
	for (i = 0; i < nr; i++) {
		char vdf[1100], line[1200];
		FILE *f;
		if (nl < 24) snprintf(libs[nl++], sizeof libs[0], "%s", roots[i]);
		snprintf(vdf, sizeof vdf, "%s\\steamapps\\libraryfolders.vdf", roots[i]);
		if (!(f = fopen(vdf, "r"))) continue;
		while (nl < 24 && fgets(line, sizeof line, f)) { /* ("path"		"D:\\SteamLibrary") */
			char *p = strstr(line, "\"path\""), *q, *o;
			if (!p || !(p = strchr(p + 6, '"')) || !(q = strrchr(p + 1, '"')) || q == p + 1) continue;
			for (o = libs[nl], ++p; p < q && o < libs[nl] + sizeof libs[0] - 1; p++) {
				if (*p == '\\' && p[1] == '\\') p++;
				*o++ = *p;
			}
			*o = 0;
			nl++;
		}
		fclose(f);
	}
	for (i = 0; i < nl; i++) {
		int dup = 0;
		for (j = 0; j < i; j++) dup |= !_stricmp(libs[i], libs[j]);
		if (dup) continue;
		snprintf(cdir, sizeof cdir, "%s\\steamapps\\common\\%s", libs[i], name);
		snprintf(cexe, sizeof cexe, "%s\\%s", cdir, rest);
		if (!file_here(cexe)) continue;
		xrc_log("xrc: the game is not in %s: the one in the Steam library %s instead\n", gd, libs[i]);
		xrc_setenv("XRC_GAME_DIR", cdir, 1);
		xrc_setenv("XRC_EXE", cexe, 1);
		return 1;
	}
	xrc_log("xrc: the game is not in %s (no %s), nor in %d Steam librar%s\n", gd, ex, nl, nl == 1 ? "y" : "ies");
	snprintf(msg, sizeof msg, "The game's files were not found:\n\n%s\n\nPut your %s folder (the whole folder from Steam, not a "
	         "shortcut to it) there, or install the game with Steam on this PC, or set XRC_GAME_DIR and XRC_EXE in the .cfg "
	         "beside the game to where it is.", ex, name);
	win_stop_box(msg);
	return 0;
none:
	xrc_log("xrc: the game's exe is not there: %s\n", ex);
	snprintf(msg, sizeof msg, "The game's files were not found:\n\n%s\n\nSet XRC_GAME_DIR and XRC_EXE in the .cfg beside the game "
	         "to where your game folder is.", ex);
	win_stop_box(msg);
	return 0;
}
#endif

int main(int argc, char **argv) {
	static XCtx c;
#ifdef __EMSCRIPTEN__
	{ extern void xrc_wasm_init(void); xrc_wasm_init(); } /* (the browser: the game's folder, the player's -- xrc_wasm.c) */
#endif
	xrc_env_init(); /* (first of all: the environment table, xrc_env.h) */
	env_guard(argv); /* (first: before anything loads a library) */
#ifndef _WIN32
	signal(SIGPIPE, SIG_IGN); /* (a write to a pipe nobody reads any more -- the terminal's copy of the log, its reader gone: an error, not the end of the game) */
#endif
	load_cfg(); /* (first: its XRC_LOG_FILE, XRC_LOG_UNBUFFERED, XRC_NO_CRASH_HANDLER count) */
#ifndef __ANDROID__
	log_file_start();
#endif
	log_buffer_start();
	env_guard_log();
#ifdef _WIN32
	win_handlers();
	/* (res/whiterecomp.manifest makes the ANSI code page UTF-8, the launcher's paths': on Windows before 10 1903 it is not) */
	if (GetACP() != 65001u) xrc_log("xrc: the Windows code page is %u, not UTF-8 (Windows 10 1903 or later): a path with other characters (the saves', the Save Folders') may not open\n", (unsigned)GetACP());
#endif
#ifndef _WIN32
	crash_install();
#endif
#ifdef _WIN32
	SetConsoleCtrlHandler(on_console, TRUE);
#endif
#if defined(XRC_APKFS) && !defined(__ANDROID__) && !defined(XRC_NO_TOOLS)
	{ /* (a Linux test of the Android build's game files in APKs, xrc_apkfs.c -- built with -DXRC_APKFS and its --wrap
	   *  flags: XRC_APKFS=a.apk:b.apk:..., the game folder then XRC_GAME_DIR=/xrc-apk/game) */
		const char *l = xrc_tool_env("XRC_APKFS");
		if (l && *l) {
			char *c = strdup(l), *sv = 0, *t;
			const char *ps[64];
			int np = 0;
			for (t = strtok_r(c, ":", &sv); t && np < 64; t = strtok_r(0, ":", &sv)) ps[np++] = t;
			xrc_apkfs_init(ps, np);
			free(c);
		}
	}
#endif
#ifdef _WIN32
	if (argc <= 1 && !game_dir_check()) return 2; /* (the game folder not there: the Steam library's, else a message) */
#endif
	const char *exe = argc > 1 ? argv[1] : xrc_getenv("XRC_EXE") ? xrc_getenv("XRC_EXE") : "ffxiiiimg.exe.unpacked.exe";
	xrc_argc = argc > 2 ? argc - 2 : 0;
	xrc_argv = argv + 2; /* the game's own arguments follow the exe path */
	xrc_mem = reserve_guest();
	xrc_host_fp_mode();
	if (!xrc_mem) {
		xrc_log("xrc: cannot reserve %s of guest address space\n", xrc_guest_2gb ? "2 GB" : "4 GB");
#if defined(_WIN32) && !defined(XRC_FIXED_BASE) /* (the fixed base's says so itself: reserve_guest) */
		win_stop_box("The game's memory (4 GB of address space) could not be reserved.");
#elif defined(_WIN32)
		if (guest_nomem) win_stop_box("Windows has no memory left for the game (it needs 2 GB). Close other programs, or let Windows manage the page file's size (System > About > Advanced system settings > Performance > Advanced > Virtual memory).");
#elif !defined(__EMSCRIPTEN__)
		if (guest_nomem) xrc_error_box("FINAL FANTASY XIII", "The system has no memory left for the game (it needs 2 GB): close other programs and try again.");
#endif
		return 2;
	}
	if (xrc_guest_2gb) fprintf(stderr, "xrc: guest memory: 2 GB (XRC_GUEST_2GB)\n");
	xrc_heap_init();
#if defined(XRC_VULKAN) && !defined(XRC_NO_TOOLS)
	if (xrc_tool_env("XRC_REPLAY")) { /* (captured frames drawn in a loop, no game: vk_replay.h) */
		extern int xrc_replay_main(const char *path);
		int r;
		setup_thread();
#ifdef _WIN32
		timeBeginPeriod(1);
#endif
		xrc_gil_mark_main();
		xrc_gil_acquire();
		r = xrc_replay_main(xrc_tool_env("XRC_REPLAY"));
		xrc_log_flush();
		exit(r);
	}
#endif
	add_matched();
	/* XRC_NO_OVERRIDES=1: none of the hand-written routines (ovr_*.c) -- with a translation made without overrides.tsv
	 * (every function translated; a test build), the game runs on its translations alone */
	if (!xrc_getenv("XRC_NO_OVERRIDES") || !atoi(xrc_getenv("XRC_NO_OVERRIDES"))) {
		add_manual(xrc_manual_crt_math, xrc_manual_crt_math_n);
		add_manual(xrc_manual_crt_sort, xrc_manual_crt_sort_n);
		add_manual(xrc_manual_game, xrc_manual_game_n);
		add_manual(xrc_manual_simd, xrc_manual_simd_n);
	} else xrc_log("xrc: XRC_NO_OVERRIDES: no hand-written routines, only translations\n");
	xrc_bink_add(); /* (XRC_MOVIES=bink: the game's bink2w32.dll, translated) */
	build_htab();
	if (!load_exe(exe)) {
		xrc_log("xrc: the game's exe (%s) was not loaded: stopped\n", exe);
		xrc_log_flush();
#ifdef _WIN32
		{ char t[1400]; snprintf(t, sizeof t, "The game's exe could not be loaded:\n\n%s\n\nThe .log beside the game says why.", exe); win_stop_box(t); }
#endif
		return 2;
	}
	xrc_bink_bind();
	setup_thread();
	protect_image();
	prof_start();
	xrc_prof_start(); /* (XRC_PROF: the capture profiler, xrc_prof.c) */
#ifdef _WIN32
	timeBeginPeriod(1); /* 1 ms sleeps (the game asks winmm for it; its frame limiter sleeps) */
	{ /* (Windows 11 ignores that for a process whose window is hidden or occluded -- a background test run: the timed
	   * waits of the GIL and the blocked waits, xrc_thread.c, then round up to 15.6 ms -- unless it opts out: its power
	   * throttling's IGNORE_TIMER_RESOLUTION off. Windows 8 and later; ignored where unknown) */
		typedef BOOL(WINAPI * SetPiFn)(HANDLE, int, LPVOID, DWORD);
		struct { ULONG Version, ControlMask, StateMask; } pt = {1 /* PROCESS_POWER_THROTTLING_CURRENT_VERSION */,
		                                                     4 /* PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION */, 0 /* honoured */};
		HMODULE k = GetModuleHandleA("kernel32.dll");
		SetPiFn set_pi = k ? (SetPiFn)(void *)GetProcAddress(k, "SetProcessInformation") : 0;
		if (set_pi) set_pi(GetCurrentProcess(), 4 /* ProcessPowerThrottling */, &pt, (DWORD)sizeof pt);
	}
#endif
#ifdef XRC_VULKAN
	{ /* (Auto resolution, XRC_RESOLUTION=auto: the window made now and measured -- before the game reads its -Width= /
	   * -Height=; after the guest memory is reserved, so nothing of SDL's lands in it. vk_d3d9.c) */
		extern void xrc_auto_resolution(void);
		xrc_auto_resolution();
	}
#endif
	xrc_gil_mark_main();
	xrc_gil_acquire();
	dwatch_init();
	if (xrc_tool_env("XRC_WATCH")) {
		pthread_t w;
		pthread_create(&w, 0, watchdog, (void *)(uintptr_t)(atoi(xrc_tool_env("XRC_WATCH")) > 0 ? atoi(xrc_tool_env("XRC_WATCH")) : 5));
		pthread_detach(w);
	}
	xrc_log("xrc: %s loaded, %u translated functions, %u overrides, %u imports; entry %08x\n", exe, xrc_nfns,
	        xrc_noverrides, nimps, entry_point);
	xrc_ctx_init(&c, XRC_STACK_LO + XRC_STACK_SIZE - 64);
	xrc_bink_attach(&c); /* (its DllMain, as the loader runs it before the exe's entry) */
	xrc_ctx_init(&c, XRC_STACK_LO + XRC_STACK_SIZE - 64);
	c.esp -= 4;
	M32(c.esp) = XRC_RET_MAGIC;
	xrc_env_running();
	xrc_dispatch(&c, entry_point);
	fprintf(stderr, "xrc: entry returned, eax %08x\n", c.eax);
	return (int)c.eax;
}

/* an invalid instruction reached (#UD). The guest's SEH would see STATUS_ILLEGAL_INSTRUCTION; not modelled yet. */
/* XRC_FL_VERIFY translations: a condition the flag plan got wrong (each address once, up to 64) */
void xrc_flbad(u32 addr) {
	static u32 seen[64];
	static int n;
	for (int i = 0; i < n; i++) if (seen[i] == addr) return;
	if (n >= 64) return;
	seen[n++] = addr;
	fprintf(stderr, "xrc: flag plan wrong at %08x\n", addr);
}

void xrc_ud(XCtx *c, u32 addr) {
	xrc_fatal(c, "invalid instruction (#UD) at %08x", addr);
}

/* ------------------------------------------------------------------------------------------------ on-screen note */
/* (xrc_rt.h xrc_osd_show: a seqlock -- the writer makes seq odd while it copies; a reader retries on a change) */
static char osd_text[XRC_OSD_LINES][32];
static int osd_n;
static char osd_boost[XRC_OSD_LINES][32]; /* (the last BOOSTERS note: the menu's rows show its states, whatever note came after) */
static int osd_boost_n;
static unsigned long long osd_until;
static unsigned osd_seq, osd_wlock;
unsigned xrc_osd_hot;
void xrc_osd_show(const char *const *lines, int n, int ms) {
	int k;
	if (ms == 0 && __atomic_exchange_n(&xrc_osd_hot, 0u, __ATOMIC_ACQ_REL)) ms = 3000; /* (a Booster hotkey's change: shown even where the game's own changes are not -- XIII, 12-08) */
	if (n > XRC_OSD_LINES) n = XRC_OSD_LINES;
	while (__atomic_exchange_n(&osd_wlock, 1u, __ATOMIC_ACQUIRE)) {}
	__atomic_add_fetch(&osd_seq, 1u, __ATOMIC_SEQ_CST);
	for (k = 0; k < n; k++) { /* (a line's key, "+F2 INVINCIBLE ON": left out -- the keys are the Input Map's hotkeys, 12-18) */
		const char *s = lines[k], *q;
		char pre[2] = {0, 0};
		if (*s == '+' || *s == '-') pre[0] = *s++;
		if (s[0] == 'F' && s[1] >= '1' && s[1] <= '9') { q = s + 2; if (*q >= '0' && *q <= '9') q++; if (*q == ' ') s = q + 1; }
		snprintf(osd_text[k], sizeof osd_text[k], "%s%s", pre, s);
	}
	osd_n = n;
	if (n && !strcmp(osd_text[0], "BOOSTERS")) { memcpy(osd_boost, osd_text, sizeof osd_boost); osd_boost_n = n; }
	osd_until = xrc_now_us() + (unsigned long long)ms * 1000u;
	__atomic_add_fetch(&osd_seq, 1u, __ATOMIC_SEQ_CST);
	__atomic_store_n(&osd_wlock, 0u, __ATOMIC_RELEASE);
}
int xrc_osd_read(char out[XRC_OSD_LINES][32]) {
	unsigned s;
	int n;
	do {
		while ((s = __atomic_load_n(&osd_seq, __ATOMIC_SEQ_CST)) & 1u) {}
		n = osd_n;
		if (n) memcpy(out, osd_text, sizeof osd_text);
		if (xrc_now_us() >= osd_until) n = 0;
	} while (__atomic_load_n(&osd_seq, __ATOMIC_SEQ_CST) != s);
	return n;
}
int xrc_osd_last(char out[XRC_OSD_LINES][32]) {
	unsigned s;
	int n;
	do {
		while ((s = __atomic_load_n(&osd_seq, __ATOMIC_SEQ_CST)) & 1u) {}
		n = osd_boost_n;
		if (n) memcpy(out, osd_boost, sizeof osd_boost);
	} while (__atomic_load_n(&osd_seq, __ATOMIC_SEQ_CST) != s);
	return n;
}
unsigned xrc_osd_gen(void) { return __atomic_load_n(&osd_seq, __ATOMIC_SEQ_CST); }
unsigned xrc_boost_press;
int xrc_boost_speed = 100;
int xrc_boost_on(void) {
	static int on = -1;
	if (on < 0) { const char *e = xrc_getenv("XRC_BOOST"); on = e && e[0] == '1'; }
	return on;
}
