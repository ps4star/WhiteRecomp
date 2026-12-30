/* bink_host.c: runs the translated bink2w32.dll (bink_host.h). One thread; Bink's own threads belong to calls bink2mp4 does not make. */
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#define XRC_RUNTIME
#include "xrc.h"
#include "bink_host.h"
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

typedef struct { u32 addr; XFn fn; } Fn;
typedef struct { u32 addr; XFn fn; const char *name; } Manual;
typedef struct { u32 addr, len; } Range;
extern const Fn xrc_bink_fns[]; extern const unsigned xrc_bink_nfns; extern const Manual xrc_manual_bink[]; extern const unsigned xrc_manual_bink_n;
extern const unsigned xrc_bink_entry; extern const Range xrc_bink_hash_ranges[]; extern const unsigned xrc_bink_nhash_ranges; extern const unsigned long long xrc_bink_data_hash;

#define BASE 0x10000000u  /* where the DLL was translated to run */
#define HEAP 0x18000000u
#define SPACE 0x58000000u /* (1 GB of heap: reserved, used as needed) */
#define STACK_TOP 0x0ff00000u
#define STACK_SIZE 0x00400000u
#define TEB 0x00020000u
#define IMP 0xfff00000u   /* the imports' made-up addresses, 16 apart */
#define MAGIC 0xfeedf00du

u8 *xrc_mem;
volatile int xrc_gil_waiters;
static XCtx ctx;
static u32 image_size;
static struct { char name[64]; XFn fn; } imp[256];
static u32 nimp;

static void fail(const char *fmt, ...) { va_list a; va_start(a, fmt); fprintf(stderr, "bink2mp4: "); vfprintf(stderr, fmt, a); fprintf(stderr, "\n"); va_end(a); exit(3); }
#ifdef _WIN32
unsigned xrc_tls_slot;
XrcTls *xrc_tls_new(void) { static XrcTls t; TlsSetValue(xrc_tls_slot, &t); return &t; }
static int need(u32 a, u32 n) { return VirtualAlloc(xrc_mem + a, n, MEM_COMMIT, PAGE_READWRITE) != 0; }
#else
XRC_THREAD XrcTls xrc_tls_v;
static int need(u32 a, u32 n) { (void)a; (void)n; return 1; }
#endif
void xrc_preempt_n(XCtx *c) { c->pre_n = 0; }
void xrc_imp_enter(u32 slot) { (void)slot; }
void xrc_bad_return(XCtx *c, u32 t) { fail("Bink: %08x returned to %08x, not to its caller", t, c->eip); }
void xrc_imp_bad(XCtx *c, u32 slot, u32 site) { (void)c; fail("Bink: the call at %08x left the stack wrong (%u)", site, slot); }
void xrc_ud(XCtx *c, u32 addr) { (void)c; fail("Bink: an invalid instruction at %08x", addr); }
void xrc_fatal(XCtx *c, const char *fmt, ...) { va_list a; (void)c; va_start(a, fmt); fprintf(stderr, "bink2mp4: "); vfprintf(stderr, fmt, a); fprintf(stderr, "\n"); va_end(a); exit(3); }

static XFn find(u32 t) {
	u32 lo = 0, hi = xrc_bink_nfns, k;
	if (t >= IMP) { k = (t - IMP) / 16; if (k < nimp) { if (!imp[k].fn) fail("Bink asks for the Windows function %s, which this program does not have", imp[k].name); return imp[k].fn; } }
	for (k = 0; k < xrc_manual_bink_n; k++) if (xrc_manual_bink[k].addr == t) return xrc_manual_bink[k].fn;
	while (lo < hi) { k = (lo + hi) / 2; if (xrc_bink_fns[k].addr < t) lo = k + 1; else hi = k; }
	if (lo < xrc_bink_nfns && xrc_bink_fns[lo].addr == t) return xrc_bink_fns[lo].fn;
	fail("Bink calls %08x, where no function is", t);
	return 0;
}
void xrc_dispatch(XCtx *c, u32 t) { u32 ra = M32(c->esp); find(t)(c); if (c->eip != ra) xrc_bad_return(c, t); }
void xrc_dispatch_ic(XCtx *c, u32 t, XIc *ic) {
	XFn f = find(t); u32 ra = M32(c->esp);
	ic->fn = f; ic->imp = 0; ic->addr = t;
	f(c); if (c->eip != ra) xrc_bad_return(c, t);
}
void xrc_call_ic(XCtx *c, u32 t, XIcD *id) { xrc_dispatch_ic(c, t, &id->ic); }

/* ---- memory for the DLL: blocks with a 16-byte head {size, free, -, -}, one after the other; freed neighbours join when looked at */
static u32 top = HEAP, have = HEAP;
unsigned bh_alloc(unsigned n) {
	u32 a = HEAP, sz = (n + 63u) & ~31u; /* (Bink works on 16-byte lines and reads a little past the end of a buffer) */
	if (n > 0x20000000u) return 0;
	while (a < top) {
		u32 s = M32(a);
		if (M32(a + 4)) {
			while (a + 32 + s < top && M32(a + 32 + s + 4)) s += 32 + M32(a + 32 + s);
			M32(a) = s;
			if (s >= sz) { if (s >= sz + 64) { M32(a + 32 + sz) = s - sz - 32; M32(a + 32 + sz + 4) = 1; M32(a) = sz; } M32(a + 4) = 0; memset(xrc_mem + a + 32, 0, n); return a + 32; }
		}
		a += 32 + s;
	}
	if (top + 32 + sz + 64 > SPACE) return 0;
	if (top + 32 + sz + 64 > have) { u32 e = (top + 32 + sz + 64 + 0xfffffu) & ~0xfffffu; if (e > SPACE) e = SPACE; if (!need(have, e - have)) return 0; have = e; }
	a = top; M32(a) = sz; M32(a + 4) = 0; top += 32 + sz; memset(xrc_mem + a + 32, 0, n);
	return a + 32;
}
void bh_free(unsigned a) { if (a >= HEAP + 32 && a < top) M32(a - 32 + 4) = 1; }
void *bh_ptr(unsigned a) { return xrc_mem + a; }

/* ---- the Windows functions Bink's decoding asks for */
#define A(i) M32(c->esp + 4u + 4u * (i))
#define RET(n, v) do { u32 v_ = (u32)(v); c->eip = M32(c->esp); c->esp += 4u + 4u * (n); c->eax = v_; return; } while (0)
#define W(name) static void XRC_CC w_##name(XCtx *c)
static FILE *files[16];
FILE *bh_fopen(const char *p, const char *mode) {
#ifdef _WIN32
	wchar_t w[1024], m[8];
	if (!MultiByteToWideChar(CP_UTF8, 0, p, -1, w, 1024) || !MultiByteToWideChar(CP_UTF8, 0, mode, -1, m, 8)) return 0;
	return _wfopen(w, m);
#else
	return fopen(p, mode);
#endif
}
static int seek(FILE *f, long long o, int how) {
#ifdef _WIN32
	return _fseeki64(f, o, how);
#else
	return fseeko(f, (off_t)o, how);
#endif
}
static long long tell(FILE *f) {
#ifdef _WIN32
	return _ftelli64(f);
#else
	return (long long)ftello(f);
#endif
}
#ifdef _WIN32
static unsigned long long ns(void) { LARGE_INTEGER t, f; QueryPerformanceCounter(&t); QueryPerformanceFrequency(&f); return (unsigned long long)((double)t.QuadPart * 1e9 / (double)f.QuadPart); }
#else
static unsigned long long ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (unsigned long long)t.tv_sec * 1000000000ull + (unsigned long long)t.tv_nsec; }
#endif
static u32 last_error;
W(CreateFileA) {
	u32 k; FILE *f;
	for (k = 0; k < 16 && files[k]; k++) ;
	if (k == 16 || M32(c->esp + 4 + 16) != 3u /* OPEN_EXISTING */ || !(f = bh_fopen((const char *)xrc_mem + A(0), "rb"))) { last_error = 2; RET(7, 0xffffffffu); }
	files[k] = f; RET(7, 0x100u + 4 * k);
}
static FILE *file_of(u32 h) { return h >= 0x100u && h < 0x140u ? files[(h - 0x100u) / 4] : 0; }
W(ReadFile) {
	FILE *f = file_of(A(0)); size_t n;
	if (!f) { last_error = 6; RET(5, 0); }
	n = fread(xrc_mem + A(1), 1, A(2), f); if (A(3)) M32(A(3)) = (u32)n;
	RET(5, 1);
}
W(SetFilePointer) {
	FILE *f = file_of(A(0)); long long o = (int)A(1), at; u32 hi = A(2);
	if (!f) { last_error = 6; RET(4, 0xffffffffu); }
	if (hi) o = (long long)((unsigned long long)M32(hi) << 32 | A(1));
	if (seek(f, o, (int)A(3))) { last_error = 131; RET(4, 0xffffffffu); }
	at = tell(f); if (hi) M32(hi) = (u32)((unsigned long long)at >> 32);
	last_error = 0; RET(4, at);
}
W(CloseHandle) { u32 h = A(0); FILE *f = file_of(h); if (f) { fclose(f); files[(h - 0x100u) / 4] = 0; } RET(1, 1); }
W(GetLastError) { RET(0, last_error); }
W(HeapCreate) { RET(3, 0x200); }
W(HeapAlloc) { RET(3, bh_alloc(A(2))); }
W(HeapFree) { bh_free(A(2)); RET(3, 1); }
W(LocalAlloc) { RET(2, bh_alloc(A(1))); }
W(EnterCriticalSection) { RET(1, 0); }
W(LeaveCriticalSection) { RET(1, 0); }
W(InitializeCriticalSection) { RET(1, 0); }
W(DeleteCriticalSection) { RET(1, 0); }
W(CreateMutexA) { RET(3, 0x204); }
W(CreateSemaphoreA) { RET(4, 0x208); }
W(ReleaseMutex) { RET(1, 1); }
W(ReleaseSemaphore) { RET(3, 1); }
W(WaitForSingleObject) { RET(2, 0); } /* (one thread: nobody else holds it) */
W(GetCurrentThread) { RET(0, 0xfffffffeu); }
W(GetThreadPriority) { RET(1, 0); }
W(SetThreadPriority) { RET(2, 1); }
W(SetThreadAffinityMask) { RET(2, 1); }
W(DisableThreadLibraryCalls) { RET(1, 1); }
W(SetUnhandledExceptionFilter) { RET(1, 0); }
W(GetEnvironmentVariableA) { RET(3, 0); }
W(SetErrorMode) { RET(1, 0); }
W(GetModuleHandleA) { RET(1, 0); }
W(LoadLibraryA) { RET(1, 0); } /* (DirectDraw and the like: not here) */
W(FreeLibrary) { RET(1, 1); }
W(GetProcAddress) { RET(2, 0); }
W(GetSystemInfo) { u32 p = A(0); memset(xrc_mem + p, 0, 36); M32(p + 4) = 4096; M32(p + 8) = 0x10000; M32(p + 12) = 0x7ffeffff; M32(p + 16) = 1; M32(p + 20) = 1; M32(p + 24) = 586; M32(p + 28) = 0x10000; RET(1, 0); }
W(GetCurrentProcessId) { RET(0, 4); }
W(OutputDebugStringA) { RET(1, 0); }
W(Sleep) { RET(1, 0); }
W(QueryPerformanceCounter) { M64(A(0)) = ns() / 100; RET(1, 1); }
W(QueryPerformanceFrequency) { M64(A(0)) = 10000000; RET(1, 1); }
W(GetTickCount) { RET(0, ns() / 1000000); }
W(timeGetTime) { RET(0, ns() / 1000000); }
W(timeBeginPeriod) { RET(1, 0); }
W(timeEndPeriod) { RET(1, 0); }
W(GetCursorPos) { u32 p = A(0); M32(p) = 0; M32(p + 4) = 0; RET(1, 1); }
W(GetActiveWindow) { RET(0, 0); }
W(GetSystemMetrics) { RET(1, 0); }
static u32 text_out(u32 p, u32 n, const char *t) { u32 l = (u32)strlen(t); if (!p || n <= l) return 0; memcpy(xrc_mem + p, t, l + 1); return l; }
W(GetModuleFileNameA) { RET(3, text_out(A(1), A(2), "C:\\bink2w32.dll")); }
W(GetWindowsDirectoryA) { RET(2, text_out(A(0), A(1), "C:\\Windows")); }
W(GetSystemDirectoryA) { RET(2, text_out(A(0), A(1), "C:\\Windows\\System32")); }
W(InterlockedExchange) { u32 p = A(0), o = M32(p); M32(p) = A(1); RET(2, o); }
#undef W
#define W(n) {#n, w_##n}
static const struct { const char *name; XFn fn; } win[] = {W(CreateFileA), W(ReadFile), W(SetFilePointer), W(CloseHandle), W(GetLastError), W(HeapCreate), W(HeapAlloc), W(HeapFree), W(LocalAlloc),
	W(EnterCriticalSection), W(LeaveCriticalSection), W(InitializeCriticalSection), W(DeleteCriticalSection), W(CreateMutexA), W(CreateSemaphoreA), W(ReleaseMutex), W(ReleaseSemaphore), W(WaitForSingleObject),
	W(GetCurrentThread), W(GetThreadPriority), W(SetThreadPriority), W(SetThreadAffinityMask), W(DisableThreadLibraryCalls), W(SetUnhandledExceptionFilter), W(GetEnvironmentVariableA), W(SetErrorMode),
	W(GetModuleHandleA), W(LoadLibraryA), W(FreeLibrary), W(GetProcAddress), W(GetSystemInfo), W(GetCurrentProcessId), W(OutputDebugStringA), W(Sleep), W(QueryPerformanceCounter), W(QueryPerformanceFrequency),
	W(GetTickCount), W(timeGetTime), W(timeBeginPeriod), W(timeEndPeriod), W(InterlockedExchange), W(GetCursorPos), W(GetActiveWindow), W(GetSystemMetrics), W(GetModuleFileNameA), W(GetWindowsDirectoryA), W(GetSystemDirectoryA)};
#undef W

/* ---- loading */
static u32 call(u32 fn, int n, const u32 *a) {
	XCtx *c = &ctx; u32 sp = c->esp; int k;
	for (k = n - 1; k >= 0; k--) { c->esp -= 4; M32(c->esp) = a[k]; }
	c->esp -= 4; M32(c->esp) = MAGIC;
	xrc_dispatch(c, fn);
	if (c->esp != sp) fail("Bink: %08x took another number of arguments than %d", fn, n);
	return c->eax;
}
unsigned bh_call(const char *name, int n, ...) {
	u32 o = BASE + M32(BASE + 0x3c) + 24, ed = BASE + M32(o + 96), k, a[8]; va_list v; int i;
	va_start(v, n); for (i = 0; i < n && i < 8; i++) a[i] = va_arg(v, unsigned); va_end(v);
	for (k = 0; k < M32(ed + 24); k++)
		if (!strcmp((const char *)xrc_mem + BASE + M32(BASE + M32(ed + 32) + 4 * k), name)) return call(BASE + M32(BASE + M32(ed + 28) + 4 * M16(BASE + M32(ed + 36) + 2 * k)), n, a);
	fail("bink2w32.dll has no %s", name);
	return 0;
}
const char *bh_load(const char *dll) {
	FILE *f = bh_fopen(dll, "rb"); u8 *d; long n; u32 pe, opt, ns_, k, sec, desc, args[3] = {BASE, 1, 0}; unsigned long long h = 0xcbf29ce484222325ull;
	if (!f) return "cannot be read";
	fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET); d = (u8 *)malloc((size_t)(n > 0 ? n : 1));
	if (!d || n < 0x400 || fread(d, 1, (size_t)n, f) != (size_t)n) { fclose(f); return "cannot be read"; }
	fclose(f);
#define D32(o) ((u32)d[o] | (u32)d[(o) + 1] << 8 | (u32)d[(o) + 2] << 16 | (u32)d[(o) + 3] << 24)
	pe = D32(0x3c);
	if (pe > (u32)n - 256 || D32(pe) != 0x4550 || D32(pe + 52) != BASE) return "is not the game's bink2w32.dll";
	opt = pe + 24; ns_ = D32(pe + 4) >> 16; image_size = D32(opt + 56); sec = opt + (D32(pe + 20) & 0xffff);
	if (image_size > HEAP - BASE || sec + 40 * ns_ > (u32)n) return "is not the game's bink2w32.dll";
#ifdef _WIN32
	xrc_tls_slot = TlsAlloc();
	xrc_mem = (u8 *)VirtualAlloc(0, SPACE, MEM_RESERVE, PAGE_READWRITE);
	if (!xrc_mem || xrc_tls_slot >= 64) return "cannot be loaded: not enough memory";
#else
	xrc_mem = (u8 *)mmap(0, SPACE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (xrc_mem == (u8 *)MAP_FAILED) return "cannot be loaded: not enough memory";
#endif
	if (!need(BASE, image_size) || !need(STACK_TOP - STACK_SIZE, STACK_SIZE + 0x1000) || !need(TEB, 0x1000)) return "cannot be loaded: not enough memory";
	memcpy(xrc_mem + BASE, d, D32(opt + 60) < (u32)n ? D32(opt + 60) : (u32)n);
	for (k = 0; k < ns_; k++, sec += 40) {
		u32 va = D32(sec + 12), raw = D32(sec + 20), rs = D32(sec + 16), vs = D32(sec + 8), z = rs < vs || !vs ? rs : vs;
		if (raw > (u32)n || z > (u32)n - raw || va > image_size || z > image_size - va) return "is damaged";
		memcpy(xrc_mem + BASE + va, d + raw, z);
	}
	free(d);
	for (k = 0; k < xrc_bink_nhash_ranges; k++) { u32 i; for (i = 0; i < xrc_bink_hash_ranges[k].len; i++) h = (h ^ xrc_mem[xrc_bink_hash_ranges[k].addr + i]) * 0x100000001b3ull; }
	if (h != xrc_bink_data_hash) return "is another version than the one this converter was built from: Clear Cache and Build again";
	for (desc = BASE + M32(BASE + opt + 104); desc != BASE && M32(desc + 12); desc += 20) {
		u32 l = BASE + (M32(desc) ? M32(desc) : M32(desc + 16)), at = BASE + M32(desc + 16);
		for (; M32(l); l += 4, at += 4) {
			if (nimp == 256) return "has too many imports";
			snprintf(imp[nimp].name, sizeof imp[0].name, "%s", M32(l) & 0x80000000u ? "(by number)" : (const char *)xrc_mem + BASE + M32(l) + 2);
			for (k = 0; k < sizeof win / sizeof *win; k++) if (!strcmp(win[k].name, imp[nimp].name)) imp[nimp].fn = win[k].fn;
			M32(at) = IMP + 16 * nimp++;
		}
	}
	ctx.esp = STACK_TOP - 0x100; ctx.fcw = 0x27f; ctx.mxcsr = 0x1f80; ctx.eflags_sys = 0x202;
	xrc_tls()->teb = TEB; M32(TEB) = 0xffffffffu; M32(TEB + 4) = STACK_TOP; M32(TEB + 8) = STACK_TOP - STACK_SIZE; M32(TEB + 0x18) = TEB;
	if (!call(xrc_bink_entry, 3, args)) return "does not start";
	return 0;
}
