/* xrc_thread.c -- guest threads.
 *
 * Each guest thread is a host thread with its own XCtx, guest stack, TEB and static TLS block, but only one runs
 * guest code at a time: the global lock (the GIL, a fair ticket lock) is held while guest code or the HLE runs. That
 * keeps the HLE's tables and the translated code's locked instructions (lock xadd / cmpxchg become plain C) correct
 * without making either thread-safe. The GIL changes hands
 *   - in blocking waits (xrc_block_wait: WaitForSingleObject, EnterCriticalSection ...) and Sleep,
 *   - every XRC_SLICE dispatched calls when another thread is waiting for it (xrc_preempt from xrc_dispatch: the
 *     calling translated function has its registers in its XCtx at that point).
 * A guest spin loop with no call in it would not yield; none has been seen so far.
 *
 * Waits poll their condition: a thread that changes something a waiter may be waiting for calls xrc_state_changed,
 * which wakes the waiters to check again (they also recheck every 10 ms). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* (pthread_setname_np) */
#endif
#ifdef __EMSCRIPTEN__
#include <emscripten/stack.h>
#include <emscripten/threading.h>
#endif
#include <errno.h>
#include <setjmp.h>
/* ExitThread jumps back to its thread's start without unwinding: on Windows _setjmp with no frame (MinGW's setjmp
 * passes the frame, and its x64 longjmp then unwinds with RtlUnwindEx through every host frame between -- that stopped
 * with STATUS_BAD_STACK in a guest thread). (Not __builtin_setjmp: clang on Win64 saves the frame pointer as rbp minus
 * its frame offset and restores it as rbp -- every local read after the jump was off.) */
#if defined(_WIN32) && defined(__aarch64__)
/* (Windows on ARM: a pair of our own that never unwinds -- MinGW's setjmp there is _setjmpex, whose longjmp unwinds
 * through the SEH frames, and LLVM-MinGW 2026-11 dropped __mingw_setjmp. Saves the callee-saved x19-x30, sp and d8-d15;
 * x18 (the TEB) is the same thread's) */
typedef unsigned long long xrc_jmp_buf[21];
int xrc_jb_set(unsigned long long *b) __attribute__((returns_twice, nothrow));
__attribute__((noreturn, nothrow)) void xrc_jb_jump(unsigned long long *b, int v);
__asm__(".text\n.globl xrc_jb_set\n.p2align 2\nxrc_jb_set:\n"
	"\tstp x19, x20, [x0, #0]\n\tstp x21, x22, [x0, #16]\n\tstp x23, x24, [x0, #32]\n\tstp x25, x26, [x0, #48]\n"
	"\tstp x27, x28, [x0, #64]\n\tstp x29, x30, [x0, #80]\n\tmov x2, sp\n\tstr x2, [x0, #96]\n"
	"\tstp d8, d9, [x0, #104]\n\tstp d10, d11, [x0, #120]\n\tstp d12, d13, [x0, #136]\n\tstp d14, d15, [x0, #152]\n"
	"\tmov w0, #0\n\tret\n"
	".globl xrc_jb_jump\n.p2align 2\nxrc_jb_jump:\n"
	"\tldp x19, x20, [x0, #0]\n\tldp x21, x22, [x0, #16]\n\tldp x23, x24, [x0, #32]\n\tldp x25, x26, [x0, #48]\n"
	"\tldp x27, x28, [x0, #64]\n\tldp x29, x30, [x0, #80]\n\tldr x2, [x0, #96]\n\tmov sp, x2\n"
	"\tldp d8, d9, [x0, #104]\n\tldp d10, d11, [x0, #120]\n\tldp d12, d13, [x0, #136]\n\tldp d14, d15, [x0, #152]\n"
	"\tcmp w1, #0\n\tcsinc w0, w1, wzr, ne\n\tret\n");
#define XRC_EXIT_JMP_BUF xrc_jmp_buf
#define XRC_EXIT_SETJMP(b_) xrc_jb_set(b_)
#define XRC_EXIT_LONGJMP(b_) xrc_jb_jump((b_), 1)
#elif defined(_WIN32)
#define XRC_EXIT_SETJMP(b_) _setjmp((b_), NULL)
#else
#define XRC_EXIT_SETJMP(b_) setjmp(b_)
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#include <sched.h>
#include "xrc_rt.h"
#if defined(__x86_64__) || defined(__i386__) || defined(_M_X64)
#include <xmmintrin.h>
#endif
#ifdef _WIN32
#include <windows.h>
#endif
#ifdef __APPLE__
#include <mach/mach.h> /* (thread_info: a thread's CPU time) */
#endif
#if !defined(_WIN32) && !defined(__APPLE__)
#include <sys/syscall.h> /* (SYS_gettid: a thread's kernel id, for the profiler) */
long syscall(long number, ...); /* (<unistd.h>'s, which is not included: its acct() is another one here) */
#endif

/* the lock and condition variables of the GIL and the waits: Windows' own (SRW locks, condition variables: futex-like,
 * much cheaper to hand over than winpthreads'), pthreads elsewhere. Timed waits take an absolute CLOCK_MONOTONIC
 * time in ms; they return 0 on a timeout. */
#if defined(_WIN32) && !defined(XRC_PTHREAD_LOCKS)
#include <windows.h>
typedef SRWLOCK xmtx;
typedef CONDITION_VARIABLE xcv;
#define XM_INIT SRWLOCK_INIT
static inline void xm_lock(xmtx *m) { AcquireSRWLockExclusive(m); }
static inline void xm_unlock(xmtx *m) { ReleaseSRWLockExclusive(m); }
static inline void xc_init(xcv *cv) { InitializeConditionVariable(cv); }
static inline void xc_wait(xcv *cv, xmtx *m) { SleepConditionVariableSRW(cv, m, INFINITE, 0); }
static inline void xc_signal(xcv *cv) { WakeConditionVariable(cv); }
static unsigned long long now_ms(void);
static inline int xc_wait_until(xcv *cv, xmtx *m, unsigned long long until) {
	unsigned long long t = now_ms();
	if (t >= until) return 0;
	return SleepConditionVariableSRW(cv, m, (DWORD)(until - t), 0) || GetLastError() != ERROR_TIMEOUT;
}
#else
typedef pthread_mutex_t xmtx;
typedef pthread_cond_t xcv;
#define XM_INIT PTHREAD_MUTEX_INITIALIZER
static inline void xm_lock(xmtx *m) { pthread_mutex_lock(m); }
static inline void xm_unlock(xmtx *m) { pthread_mutex_unlock(m); }
static inline void xc_init(xcv *cv) { xrc_cond_init_mono(cv); }
static inline void xc_wait(xcv *cv, xmtx *m) { pthread_cond_wait(cv, m); }
static inline void xc_signal(xcv *cv) { pthread_cond_signal(cv); }
static inline int xc_wait_until(xcv *cv, xmtx *m, unsigned long long until) { return xrc_cond_wait_mono(cv, m, until * 1000000ull); }
#endif

/* Futex-direct parking (2026-12-11, XRC_GIL_FUTEX; Linux and Android: on unless XRC_GIL_FUTEX=0, elsewhere off): a GIL
 * waiter and a blocked wait sleep on a word of their own (futex / WaitOnAddress) instead of a condition variable under
 * the queue's lock. A hand-over is then one atomic exchange, and the wake-up -- a system call only when the other
 * thread really sleeps -- is made after the lock is let go, so the woken thread never finds it still held (with a
 * condition variable it woke inside the waker's lock and could go to sleep again on the mutex). A wake-up that comes
 * late (the word's thread already gone on) is harmless: every sleep re-checks its word. */
#if defined(__linux__)
#define XF_HAVE 1
static inline void xf_wait(volatile int *a, int v, unsigned ms) { /* (ms 0: no timeout) */
	struct timespec ts;
	ts.tv_sec = ms / 1000u;
	ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
	syscall(SYS_futex, a, 128 /* FUTEX_WAIT_PRIVATE */, v, ms ? &ts : (struct timespec *)0, 0, 0);
}
static inline void xf_wake(volatile int *a) { syscall(SYS_futex, a, 129 /* FUTEX_WAKE_PRIVATE */, 1, 0, 0, 0); }
static int xf_init(void) { return 1; }
#elif defined(_WIN32)
#define XF_HAVE 1
/* (WaitOnAddress / WakeByAddressSingle: Windows 8 and later, looked up -- without them the condition variables, as before) */
static BOOL(WINAPI *xf_woa)(volatile VOID *, PVOID, SIZE_T, DWORD);
static VOID(WINAPI *xf_wba)(PVOID);
static void xf_wait(volatile int *a, int v, unsigned ms) { xf_woa(a, &v, sizeof v, ms ? ms : INFINITE); }
static void xf_wake(volatile int *a) { xf_wba((PVOID)a); }
static int xf_init(void) {
	HMODULE m = GetModuleHandleA("kernelbase.dll");
	if (!m) m = LoadLibraryA("api-ms-win-core-synch-l1-2-0.dll");
	if (!m) return 0;
	xf_woa = (BOOL(WINAPI *)(volatile VOID *, PVOID, SIZE_T, DWORD))(void (*)(void))GetProcAddress(m, "WaitOnAddress");
	xf_wba = (VOID(WINAPI *)(PVOID))(void (*)(void))GetProcAddress(m, "WakeByAddressSingle");
	return xf_woa && xf_wba;
}
#else
#define XF_HAVE 0
static inline void xf_wait(volatile int *a, int v, unsigned ms) { (void)a; (void)v; (void)ms; }
static inline void xf_wake(volatile int *a) { (void)a; }
static int xf_init(void) { return 0; }
#endif
/* XRC_GIL_FUTEX: 1 futex-direct parking, 0 the condition variables (the old way). Default: on for Linux and Android,
 * off on Windows (not measured there yet: XRC_GIL_FUTEX=1 tries it) and macOS / iOS (no such call) */
static int xf_on = -1;
static int xf_mode(void) {
	if (xf_on < 0) {
		const char *e = xrc_getenv("XRC_GIL_FUTEX");
#if defined(__linux__)
		int want = !e || atoi(e) != 0;
#else
		int want = e && atoi(e) != 0;
#endif
		xf_on = XF_HAVE && want && xf_init();
	}
	return xf_on;
}

#define XRC_SLICE 512 /* calls between looks at the clock */

/* ============================================================================================ the GIL
 * A FIFO of waiting threads, each on its own condition variable: a release hands the lock to exactly the first one
 * (no thundering herd), and a yield goes to the back of the line. */
struct Waiter;
/* parked: the blocked wait (Waiter) of the thread this entry was queued for by a waker (wake_matching), asleep there */
/* st (futex mode, xf_mode): 0 queued, 1 asleep on st, 2 handed the GIL -- the word it sleeps on */
typedef struct GilW { xcv cv; volatile int go; int init, sleeping, prio; struct GilW *next; struct Waiter *parked; volatile int st; } GilW;
typedef struct Waiter {
	xcv cv;
	int init, woken, nkeys;
	int queued, main; /* queued: woken into the GIL queue (g: the thread's entry) -- it sleeps on until handed the GIL */
	volatile int wf;  /* (futex mode: 1 asleep on it -- set and cleared under sm; a waker clears it and wakes the word) */
	GilW *g;
	const uintptr_t *keys;
	struct Waiter *next, *prev;
} Waiter;
/* this file's per-thread state, in the thread's XrcTls block (xrc.h: by hand on Windows, MinGW's emulated TLS cost a
 * call per access) */
typedef struct ThrTls {
	GilW gself;
	Waiter wself;
	int gil_mine, cur, is_main, sm_held;
	unsigned slice;
	unsigned long long gil_t0, gil_rel_t, gil_off;
	void *sleep_timer;
	unsigned spin_score; /* (xrc_block_wait_keys' adaptive spin, a background thread's: how many recent waits were short) */
	int gil_prio; /* (xrc_gil_prio_me) */
	volatile int *pend_wake; /* (futex mode: a wake-up xrc_gil_release left for after sm, which the caller holds) */
} ThrTls;
_Static_assert(sizeof(ThrTls) <= sizeof(((XrcTls *)0)->thr), "XrcTls.thr: too small for ThrTls");
#define TT ((ThrTls *)xrc_tls()->thr)
#define gself (TT->gself)
#define wself (TT->wself)
#define gil_mine (TT->gil_mine)
#define cur (TT->cur)
#define is_main (TT->is_main)
#define sm_held (TT->sm_held)
#define slice (TT->slice)
#define gil_t0 (TT->gil_t0)
#define gil_rel_t (TT->gil_rel_t)
#define gil_off (TT->gil_off)
#define sleep_timer (TT->sleep_timer)
#define spin_score (TT->spin_score)
#define gil_prio (TT->gil_prio)
#define pend_wake (TT->pend_wake)
/* the calling thread queues for the GIL as xrc_gil_acquire_front does, every time: right behind the main thread (the
 * XAudio2 engine thread on Android -- its sound cut out while it waited behind the other threads) */
void xrc_gil_prio_me(void) { gil_prio = 1; }
static xmtx gm = XM_INIT;
static xmtx sm = XM_INIT; /* (the blocked waits' lock: see "waits" below) */
static int wake_q = -1;   /* XRC_WAKE_QUEUE=0: a waker holding the GIL wakes a waiter directly (the old way) */
static GilW *gq_head, *gq_tail;
static int gil_held;
/* main-thread priority (XRC_GIL_FIFO=1: off, a plain FIFO): the main thread (index 0: it runs the frame) goes to the
 * front of the line, and while it waits, the thread holding the GIL hands it over after a short slice (XRC_SLICE_BG_US,
 * default 200 us) instead of a full one. The others still get the GIL whenever the main thread blocks (several times a
 * frame) or at the end of its slice. */
volatile int xrc_main_gil_waiting; /* (the main thread queued for the GIL; read by the profiler too, xrc_rt.c) */
#define main_waiting xrc_main_gil_waiting
static int gil_fifo = -1;
/* XRC_GIL_FIFO: set -> the GIL in arrival order (the main thread not first). The browser's default (XRC_GIL_FIFO=0 there
 * for the main-thread-first order): 2026-12-21, Brave, the Archylte Steppe field, interleaved A/B 54.6 -> 54.9 fps (as
 * good as main-first with a 50 us background slice, below, and fewer hand-overs -- each a slow wake-up there) */
static int gil_fifo_env(void) {
	const char *e = xrc_getenv("XRC_GIL_FIFO");
#ifdef __EMSCRIPTEN__
	return !e || *e != '0';
#else
	return e != 0;
#endif
}
static GilW *main_gw; /* (the main thread's entry: xrc_gil_acquire_front queues behind it) */
void xrc_gil_mark_main(void) { is_main = 1; main_gw = &gself; } /* (xrc_rt.c, on the main thread before its first acquire) */
/* the monotonic clock in microseconds. Windows: QueryPerformanceCounter with the frequency read once (winpthreads'
 * clock_gettime reads the frequency and divides on every call; this is read every few hundred guest calls) */
unsigned long long xrc_now_us(void) {
#ifdef _WIN32
	static unsigned long long freq;
	LARGE_INTEGER c;
	if (!freq) { LARGE_INTEGER f; QueryPerformanceFrequency(&f); freq = (unsigned long long)f.QuadPart; }
	QueryPerformanceCounter(&c);
	return (unsigned long long)c.QuadPart / freq * 1000000ull + (unsigned long long)c.QuadPart % freq * 1000000ull / freq;
#else
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (unsigned long long)ts.tv_sec * 1000000ull + (unsigned long long)ts.tv_nsec / 1000ull;
#endif
}
#define now_us xrc_now_us
static inline void cpu_relax(void) {
#if defined(__x86_64__) || defined(__i386__)
	__builtin_ia32_pause();
#endif
}
volatile int xrc_gil_waiters;
/* the guest thread id (xrc_thread_id) holding the GIL, 0: none -- read racily by the profiler (xrc_rt.c) */
volatile u32 xrc_gil_owner;
int xrc_gil_held(void) { return gil_mine; }
static void acct_gil(int hold, unsigned long long us);
/* time this thread spent without the GIL (from a release to the next acquire's return): xrc_gil_off_us */
/* the accounting is on with XRC_THREAD_CPU or XRC_IMPORT_TIME only (a clock read per hand-over otherwise) */
static int acct_on = -1;
static int acct(void) {
	if (acct_on < 0) acct_on = xrc_getenv("XRC_THREAD_CPU") || xrc_tool_env("XRC_IMPORT_TIME") || xrc_tool_env("XRC_HITCH_MS");
	return acct_on;
}
unsigned long long xrc_gil_off_us(void) { return gil_off; }

#ifndef XRC_NO_TOOLS
static unsigned long long ts_acc[XS_N], ts_last;
static int ts_cur;
unsigned long long xrc_main_spin_us;
int xrc_ts_push(int s) {
	unsigned long long t;
	int p;
	if (!is_main) return -1;
	t = now_us();
	if (ts_last) ts_acc[ts_cur] += t - ts_last;
	ts_last = t;
	p = ts_cur;
	ts_cur = s;
	return p;
}
void xrc_ts_pop(int prev) {
	unsigned long long t;
	if (prev < 0) return;
	t = now_us();
	if (ts_last) ts_acc[ts_cur] += t - ts_last;
	ts_last = t;
	ts_cur = prev;
}
int xrc_ts_cur(void) { return is_main ? ts_cur : -1; }
void xrc_ts_read(unsigned long long *us) { /* (the main thread's: the frame report runs there) */
	unsigned long long t = now_us();
	if (ts_last) ts_acc[ts_cur] += t - ts_last;
	ts_last = t;
	memcpy(us, ts_acc, sizeof ts_acc);
}
#endif
/* the sound thread (xrc_gil_prio_me) queued for the GIL, and since when (0: not waiting) -- under gm, the time read racily */
static GilW *audio_gw;
static volatile unsigned long long audio_wait_t0;
/* front: xrc_gil_acquire_front's place in the line (a constant: the two copies are xrc_gil_acquire's code) */
static inline __attribute__((always_inline)) void gil_acquire(int front) {
	GilW *w = &gself;
	if (!w->init) { xc_init(&w->cv); w->init = 1; }
	if (gil_fifo < 0) gil_fifo = gil_fifo_env();
	xm_lock(&gm);
	if (!gil_held && !gq_head) {
		gil_held = 1;
		xm_unlock(&gm);
		gil_mine = 1; xrc_gil_owner = xrc_thread_id();
		gil_t0 = now_us();
		if (acct() && gil_rel_t) gil_off += gil_t0 - gil_rel_t;
		return;
	}
	unsigned long long tw = acct() ? now_us() : 0;
	int ts_prev = xrc_ts_push(XS_GIL);
	w->go = 0;
	w->prio = 0;
	w->sleeping = 0;
	w->next = 0;
	if (is_main && !gil_fifo) { /* the main thread: to the front */
		w->next = gq_head;
		gq_head = w;
		if (!gq_tail) gq_tail = w;
		main_waiting = 1;
	} else if ((front || gil_prio) && !gil_fifo) {
		/* back from a short host call (a read made without the GIL): ahead of the other background threads, behind the
		 * main thread and those queued ahead the same way (as wake_matching's prio) */
		GilW **pp = &gq_head;
		while (*pp && (*pp == main_gw || (*pp)->prio)) pp = &(*pp)->next;
		w->prio = 1;
		w->next = *pp;
		*pp = w;
		if (!w->next) gq_tail = w;
	} else {
		if (gq_tail) gq_tail->next = w; else gq_head = w;
		gq_tail = w;
	}
	if (gil_prio) { audio_gw = w; __atomic_store_n(&audio_wait_t0, now_us(), __ATOMIC_RELEASE); } /* (xrc_gil_audio_poll) */
	xrc_gil_waiters++;
	int xf = xf_mode(), head = gq_head == w;
	if (xf) { w->st = 0; if (!head) xm_unlock(&gm); }
	/* the first in line spins a little before sleeping: most hand-overs then need no wake-up (which costs from tens of
	 * microseconds to a millisecond on Windows, with the GIL idle meanwhile) */
	if (head) {
		int k;
		xm_unlock(&gm);
		/* (XRC_SPIN: the main thread's spin count; XRC_SPIN_BG the others': a long spin there only burns a core) */
		static int spin = -1, spin_bg = -1;
		if (spin < 0) spin = xrc_getenv("XRC_SPIN") ? atoi(xrc_getenv("XRC_SPIN")) : 20000;
		if (spin_bg < 0) spin_bg = xrc_getenv("XRC_SPIN_BG") ? atoi(xrc_getenv("XRC_SPIN_BG")) : gil_fifo ? spin : 2000;
		int n = is_main ? spin : spin_bg;
#ifndef XRC_NO_TOOLS
		unsigned long long sp0 = is_main ? now_us() : 0;
#endif
		/* (ARM64: n bare rounds, no pause -- as v18; v20's timed 0.8 ms spin was undone 2026-11-27, issues #29 / #31) */
		for (k = 0; k < n && !__atomic_load_n(&w->go, __ATOMIC_ACQUIRE); k++) cpu_relax();
#ifndef XRC_NO_TOOLS
		if (sp0) xrc_main_spin_us += now_us() - sp0;
#endif
		if (!xf) xm_lock(&gm);
	}
	if (xf) { /* (futex mode: asleep on st until the hand-over makes it 2; the lock taken again only for the books) */
		int z = 0;
		if (!__atomic_load_n(&w->go, __ATOMIC_ACQUIRE) && __atomic_compare_exchange_n(&w->st, &z, 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
			while (__atomic_load_n(&w->st, __ATOMIC_ACQUIRE) != 2) xf_wait(&w->st, 1, 0);
		while (!__atomic_load_n(&w->go, __ATOMIC_ACQUIRE)) cpu_relax(); /* (st 2 is stored after go: never waits here) */
		xm_lock(&gm);
	}
	while (!w->go) { w->sleeping = 1; xc_wait(&w->cv, &gm); }
	w->sleeping = 0;
	xrc_gil_waiters--;
	if (gil_prio) { audio_gw = 0; __atomic_store_n(&audio_wait_t0, 0ull, __ATOMIC_RELEASE); }
	if (is_main) main_waiting = 0;
	xm_unlock(&gm);
	gil_mine = 1; xrc_gil_owner = xrc_thread_id();
	gil_t0 = now_us();
	if (tw) acct_gil(0, gil_t0 - tw);
	if (acct() && gil_rel_t) gil_off += gil_t0 - gil_rel_t;
	xrc_ts_pop(ts_prev);
}
void xrc_gil_acquire(void) { gil_acquire(0); }
void xrc_gil_acquire_front(void) { gil_acquire(1); }
/* (the main thread's wake-ups of other threads, for the report: GIL hand-overs to a sleeping thread, a spinning one
 * (no wake-up), and blocked waits woken -- each wake-up is a system call) */
static unsigned long long n_hand_sleep, n_hand_spin, n_wake_sig, n_wake_calls, n_rel, n_wake_q, n_wake_first;
static int main_first = -1; /* XRC_MAIN_WAKE_FIRST=0: a thread the main thread wakes queues for the GIL at the back */
/* the calling thread was handed the GIL in the queue a waker put it in (wake_matching): what xrc_gil_acquire does once
 * its turn comes */
static void gil_granted(void) {
	xm_lock(&gm);
	xrc_gil_waiters--;
	if (is_main) main_waiting = 0;
	xm_unlock(&gm);
	gil_mine = 1; xrc_gil_owner = xrc_thread_id();
	gil_t0 = now_us();
	if (acct() && gil_rel_t) gil_off += gil_t0 - gil_rel_t;
}
void xrc_gil_release(void) {
	if (acct()) {
		gil_rel_t = now_us();
		acct_gil(1, gil_rel_t - gil_t0);
	}
	Waiter *pk = 0;
	GilW *pw = 0;
	volatile int *wk = 0;
	int xf = xf_mode();
	gil_mine = 0; xrc_gil_owner = 0;
	xm_lock(&gm);
	if (gq_head) { /* handed over: the lock stays held */
		GilW *w = gq_head;
		int slept = 0;
		gq_head = w->next;
		if (!gq_head) gq_tail = 0;
		w->prio = 0;
		pk = w->parked;
		w->parked = 0;
		if (pk) pw = w; /* (its go: below, under sm) */
		else if (xf) { /* (futex mode: the wake-up, if it sleeps, once gm is let go) */
			__atomic_store_n(&w->go, 1, __ATOMIC_RELEASE);
			if ((slept = __atomic_exchange_n(&w->st, 2, __ATOMIC_SEQ_CST) == 1)) wk = &w->st;
		} else {
			__atomic_store_n(&w->go, 1, __ATOMIC_RELEASE);
			if ((slept = w->sleeping)) xc_signal(&w->cv);
		}
		if (is_main) { if (pk || slept) n_hand_sleep++; else n_hand_spin++; }
	} else gil_held = 0;
	if (is_main) n_rel++;
	xm_unlock(&gm);
	if (wk) xf_wake(wk);
	if (pk) {
		/* (a thread asleep in its blocked wait, queued by its waker: woken there, once, now that it has the GIL. Its go
		 * is set here, under sm: the waiter sees it only once this holds sm, and gets past its own lock of sm only once
		 * this is done -- set under gm before, it could take the GIL and end its thread, pk and pw (its thread-local
		 * blocks) gone, before these stores) */
		if (!sm_held) xm_lock(&sm);
		__atomic_store_n(&pw->go, 1, __ATOMIC_RELEASE);
		pk->woken = 1;
		if (!xf) xc_signal(&pk->cv);
		else if (pk->wf) { pk->wf = 0; wk = &pk->wf; } /* (futex mode: woken after sm -- the caller's, if it holds it) */
		if (!sm_held) xm_unlock(&sm);
		if (xf && wk) { if (sm_held) pend_wake = wk; else xf_wake(wk); }
	}
}
/* the main thread, holding the GIL in a long stretch of the runtime's own code (a pipeline made in the draw, a texture
 * converted, a shader made: vk_d3d9.c): when the sound thread (xrc_gil_prio_me: the XAudio2 engine) has waited 4 ms or
 * more, the GIL goes to it -- to it alone, out of the line, so no other game thread runs in the middle of the
 * renderer's work -- for its pass, and comes back (this thread first in line again). Without it, the passes waited
 * for the main thread's next release: on Android, everything on one core with the pipelines made in the draw, gaps
 * over the sound's 100 ms buffer and the sound cut out (2026-11-25). Costs two wake-ups, only when it waits that long. */
unsigned long long xrc_gil_audio_handoffs;
void xrc_gil_audio_poll(void) {
	unsigned long long t0 = __atomic_load_n(&audio_wait_t0, __ATOMIC_ACQUIRE);
	GilW *me, *a, *prev = 0, **pp;
	if (!t0 || !is_main || !gil_mine || now_us() - t0 < 4000) return;
	me = &gself;
	if (!me->init) { xc_init(&me->cv); me->init = 1; }
	xm_lock(&gm);
	a = audio_gw;
	for (pp = &gq_head; a && *pp && *pp != a; prev = *pp, pp = &(*pp)->next) {}
	if (!a || !*pp || a->parked) { xm_unlock(&gm); return; }
	*pp = a->next; /* (out of the line) */
	if (gq_tail == a) gq_tail = prev;
	a->next = 0;
	a->prio = 0;
	me->go = 0; me->prio = 0; me->sleeping = 0; me->parked = 0; /* (this thread: first in line) */
	me->next = gq_head;
	gq_head = me;
	if (!gq_tail) gq_tail = me;
	main_waiting = 1;
	xrc_gil_waiters++;
	xrc_gil_audio_handoffs++;
	gil_mine = 0; xrc_gil_owner = 0;
	__atomic_store_n(&a->go, 1, __ATOMIC_RELEASE); /* (the GIL stays held: handed over) */
	if (xf_mode()) { /* (futex mode: as xrc_gil_release / gil_acquire) */
		int z = 0, slept = __atomic_exchange_n(&a->st, 2, __ATOMIC_SEQ_CST) == 1;
		me->st = 0;
		xm_unlock(&gm);
		if (slept) xf_wake(&a->st);
		if (__atomic_compare_exchange_n(&me->st, &z, 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
			while (__atomic_load_n(&me->st, __ATOMIC_ACQUIRE) != 2) xf_wait(&me->st, 1, 0);
		while (!__atomic_load_n(&me->go, __ATOMIC_ACQUIRE)) cpu_relax();
		xm_lock(&gm);
	} else if (a->sleeping) xc_signal(&a->cv);
	while (!me->go) { me->sleeping = 1; xc_wait(&me->cv, &gm); }
	me->sleeping = 0;
	xrc_gil_waiters--;
	main_waiting = 0;
	xm_unlock(&gm);
	gil_mine = 1; xrc_gil_owner = xrc_thread_id();
	gil_t0 = now_us();
}
#ifdef __EMSCRIPTEN__
/* (the browser's WebGPU stats, wg_d3d9.c: the main thread's blocked waits -- us until woken, us from then to the GIL,
 * count -- and its GIL hand-overs at the end of a slice: us without it, count) */
unsigned long long xrc_mb_us[5];
#endif
void xrc_yield(void) {
#ifdef __EMSCRIPTEN__
	unsigned long long y0 = is_main ? now_us() : 0;
#endif
	xrc_gil_release();
	xrc_gil_acquire();
#ifdef __EMSCRIPTEN__
	if (y0) { xrc_mb_us[3] += now_us() - y0; xrc_mb_us[4]++; }
#endif
}
/* a guest spin loop (XRC_SPIN_YIELD): what it waits for needs another thread to run, so the GIL goes now */
void xrc_spin_yield(void) { xrc_yield(); }
/* a thread keeps the GIL for at least a time slice (XRC_SLICE_US, default 4000 us; 2000 with XRC_GIL_FIFO; a background
 * thread XRC_SLICE_BG_US = 200 us while the main thread waits) before handing it to a waiting one:
 * every hand-over may cost a wake-up */
static unsigned long long slice_us, slice_bg_us;
/* XRC_PREEMPT's slow path: XRC_PREEMPT_N calls counted at once */
void xrc_preempt_n(XCtx *c) {
	c->pre_n = 0;
	slice += XRC_PREEMPT_N - 1u;
	xrc_preempt();
}
/* set while code must run without handing the GIL over (tools/xmb's capture runs) */
volatile int xrc_preempt_off;
void xrc_preempt(void) {
	unsigned long long lim;
	if (XRC_UNL(xrc_preempt_off)) return;
	/* (a background thread looks at the clock more often while the main thread waits) */
	if (++slice < (main_waiting && !is_main ? XRC_SLICE / 8 : XRC_SLICE)) return;
	slice = 0;
	if (!slice_us) {
		const char *e = xrc_getenv("XRC_SLICE_US"), *b = xrc_getenv("XRC_SLICE_BG_US");
		if (gil_fifo < 0) gil_fifo = gil_fifo_env();
		slice_us = e && atoi(e) > 0 ? (unsigned long long)atoi(e) : gil_fifo ? 2000 : 4000;
#ifdef __EMSCRIPTEN__
		/* (the browser with XRC_GIL_FIFO=0 -- FIFO, its default, gives every thread slice_us: 50 us -- 2026-12-20, Brave,
		 * the Archylte Steppe field 46-48 -> 51-52 fps: the main thread waited out the background threads' 200 us for
		 * the GIL; 10 us and a longer main-thread spin gave no more) */
		slice_bg_us = b && atoi(b) > 0 ? (unsigned long long)atoi(b) : 50;
#else
		slice_bg_us = b && atoi(b) > 0 ? (unsigned long long)atoi(b) : 200;
#endif
	}
#ifdef __EMSCRIPTEN__
	{ /* (the deepest stack use seen, per thread: logged past 1 MB, then each further MB -- start_host's 4 MB) */
		static _Thread_local uintptr_t deep = 1u << 20;
		uintptr_t used = emscripten_stack_get_base() - emscripten_stack_get_current();
		if (XRC_UNL(used > deep)) { deep = (used + (1u << 20)) & ~(uintptr_t)0xfffff; xrc_log("xrc: wasm: thread %d: %.1f MB of its stack in use\n", xrc_thread_index(), used / 1048576.0); }
	}
#endif
	lim = is_main || !main_waiting || gil_fifo ? slice_us : slice_bg_us;
	if (xrc_gil_waiters > 0 && now_us() - gil_t0 >= lim) xrc_yield();
}

/* ============================================================================================ waits
 * A blocked thread sleeps on its own condition variable, registered with the keys (guest objects) it waits for;
 * whoever changes one calls xrc_wake(key), which wakes exactly those waiters (xrc_state_changed wakes all). A waiter
 * checks its condition holding the GIL and registers before releasing it, and wakers run holding the GIL, so no
 * wake is lost; the 1 s recheck is only a safety net. */
static Waiter *wlist;

/* XRC_WATCH (tools builds): what each thread is blocked in right now -- the kind of wait and its handle (noted by the
 * HLE import just before it blocks: xrc_wait_note), its timeout and since when; xrc_wait_describe prints it */
static unsigned long long now_ms(void);
#ifndef XRC_NO_TOOLS
typedef struct { const char *what; u32 h, ms; unsigned long long since; } WaitNow;
static WaitNow wnow[64];
void xrc_wait_note(const char *what, u32 h) { xrc_ev('W', h); int t = xrc_thread_index(); if (t >= 0 && t < 64) { wnow[t].what = what; wnow[t].h = h; } }
/* XRC_SYNC_TRACE=FILE (tools builds): a timeline of the threads' synchronisation -- each event "us thread kind arg"
 * (kind: S a signal (SetEvent / ReleaseSemaphore: arg the handle), W a wait about to block (the handle), B blocked
 * (the GIL released), K woken (before taking the GIL), G the GIL taken, R the wait returned; others: hle_xaudio2.c,
 * hle_kernel32.c), the last 1M of them (from XRC_SYNC_TRACE_DELAY seconds on, default 30) in memory, written when the
 * game ends */
#define NEV (1u << 20)
typedef struct { unsigned long long us; u32 a; u16 t; char k; } SyncEv;
static SyncEv *evs;
static unsigned nev;
static int ev_on = -1;
static unsigned long long ev_from, ev_until;
static void ev_write(void) { /* (at exit: the ring in order) */
	unsigned n = __atomic_load_n(&nev, __ATOMIC_ACQUIRE), j, first = n > NEV ? n % NEV : 0, cnt = n > NEV ? NEV : n;
	FILE *f = fopen(xrc_tool_env("XRC_SYNC_TRACE"), "w");
	if (!f) return;
	for (j = 0; j < cnt; j++) { const SyncEv *e = &evs[(first + j) % NEV]; fprintf(f, "%llu %x %c %x\n", e->us, e->t, e->k ? e->k : '?', e->a); }
	fclose(f);
	fprintf(stderr, "xrc: XRC_SYNC_TRACE: %u events written\n", cnt);
}
void xrc_ev(char k, u32 a) {
	unsigned i;
	unsigned long long t;
	if (ev_on < 0) {
		ev_on = xrc_tool_env("XRC_SYNC_TRACE") != 0;
		if (ev_on) {
			evs = (SyncEv *)calloc(NEV, sizeof *evs);
			ev_from = now_us() + 1000000ull * (unsigned long long)(xrc_tool_env("XRC_SYNC_TRACE_DELAY") ? atoi(xrc_tool_env("XRC_SYNC_TRACE_DELAY")) : 30);
			if (evs) atexit(ev_write);
			/* XRC_SYNC_TRACE_SECS=N: written after N s of it (Android: the app is stopped, never exits) */
			if (xrc_tool_env("XRC_SYNC_TRACE_SECS")) ev_until = ev_from + 1000000ull * (unsigned long long)atoi(xrc_tool_env("XRC_SYNC_TRACE_SECS"));
		}
	}
	if (!ev_on || !evs) return;
	t = now_us();
	if (t < ev_from) return;
	i = __atomic_fetch_add(&nev, 1u, __ATOMIC_RELAXED) % NEV;
	evs[i].us = t; evs[i].a = a; evs[i].t = (u16)xrc_thread_id(); evs[i].k = k;
	if (ev_until && t >= ev_until) {
		static int written;
		if (!__atomic_exchange_n(&written, 1, __ATOMIC_ACQ_REL)) { ev_on = 0; ev_write(); }
	}
}
/* the main thread's time in the game's waits and sleeps, for XRC_HITCH_MS (vk_d3d9.c: per frame, xrc_main_waits_take):
 * the sum, how many, and the longest one's kind, handle and timeout */
static unsigned long long mw_t0, mw_us, mw_long;
static unsigned mw_n, mw_long_h, mw_long_ms;
static const char *mw_long_what;
void xrc_main_waits_take(double *ms, unsigned *n, double *longest, const char **what, unsigned *h, unsigned *tmo) {
	*ms = (double)mw_us / 1000.0; *n = mw_n; *longest = (double)mw_long / 1000.0; *what = mw_long_what ? mw_long_what : "a wait"; *h = mw_long_h; *tmo = mw_long_ms;
	mw_us = mw_long = 0; mw_n = 0; mw_long_what = 0;
}
static void wait_begin(u32 ms) { int t = xrc_thread_index(); if (t >= 0 && t < 64) { wnow[t].ms = ms; __atomic_store_n(&wnow[t].since, now_ms(), __ATOMIC_RELEASE); if (t == 0) mw_t0 = xrc_now_us(); } }
static void wait_end(void) {
	int t = xrc_thread_index();
	if (t == 0 && mw_t0) {
		unsigned long long d = xrc_now_us() - mw_t0;
		mw_t0 = 0; mw_us += d; mw_n++;
		if (d > mw_long) { mw_long = d; mw_long_what = wnow[0].what; mw_long_h = wnow[0].h; mw_long_ms = wnow[0].ms; }
	}
	if (t >= 0 && t < 64) { __atomic_store_n(&wnow[t].since, 0, __ATOMIC_RELEASE); wnow[t].what = 0; wnow[t].h = 0; }
}
int xrc_wait_describe(u32 tid, char *buf, size_t n) {
	int t = xrc_thread_by_id(tid);
	unsigned long long s;
	if (t < 0 || t >= 64 || !(s = __atomic_load_n(&wnow[t].since, __ATOMIC_ACQUIRE))) return 0;
	if (wnow[t].ms == 0xffffffffu) snprintf(buf, n, "blocked %.1f s in %s (handle %x, no timeout)", (double)(now_ms() - s) / 1000.0, wnow[t].what ? wnow[t].what : "a wait", wnow[t].h);
	else snprintf(buf, n, "blocked %.1f s in %s (handle %x, timeout %u ms)", (double)(now_ms() - s) / 1000.0, wnow[t].what ? wnow[t].what : "a wait", wnow[t].h, wnow[t].ms);
	return 1;
}
#else
void xrc_ev(char k, u32 a) { (void)k; (void)a; }
#define wait_begin(ms) ((void)0)
#define wait_end() ((void)0)
#endif

static unsigned long long now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (unsigned long long)ts.tv_sec * 1000ull + (unsigned long long)ts.tv_nsec / 1000000ull;
}
static void wake_matching(uintptr_t key, int all) {
	Waiter *w;
	volatile int *wk[16];
	int nwk = 0, xf = xf_mode();
	xm_lock(&sm);
	for (w = wlist; w; w = w->next) {
		int k, hit = all;
		for (k = 0; !hit && k < w->nkeys; k++) hit = w->keys[k] == key;
		if (!hit || w->woken) continue;
		w->woken = 1;
		/* the waker holds the GIL, which the waiter needs first thing: instead of waking it now (to find the GIL held,
		 * spin and sleep again, to be woken a second time when it is handed over), it joins the GIL's queue asleep and
		 * is woken once, by the hand-over (xrc_gil_release) */
		if (wake_q && gil_mine && w->g) {
			GilW *g = w->g;
			xm_lock(&gm);
			g->go = 0; g->sleeping = 0; g->next = 0; g->parked = w; g->prio = 0;
			if (main_first < 0) main_first = !xrc_getenv("XRC_MAIN_WAKE_FIRST") || atoi(xrc_getenv("XRC_MAIN_WAKE_FIRST")) != 0;
			if (w->main && !gil_fifo) { g->next = gq_head; gq_head = g; if (!gq_tail) gq_tail = g; main_waiting = 1; }
			else if (is_main && main_first && !gil_fifo) {
				/* woken by the main thread: ahead of the other background threads (after those it woke before), the
				 * main thread being about to wait for it (a job hand-off: the opening battle's physics steps, 5 a
				 * frame, each ~5 us of the worker's -- queued behind a game thread's 150-350 us slice otherwise) */
				GilW **pp = &gq_head;
				while (*pp && (*pp)->prio) pp = &(*pp)->next;
				g->prio = 1;
				g->next = *pp;
				*pp = g;
				if (!g->next) gq_tail = g;
				n_wake_first++;
			}
			else { if (gq_tail) gq_tail->next = g; else gq_head = g; gq_tail = g; }
			xrc_gil_waiters++;
			xm_unlock(&gm);
			w->queued = 1;
			if (is_main) n_wake_q++;
		} else {
			if (!xf) xc_signal(&w->cv);
			else if (w->wf) { /* (futex mode: woken once sm is let go) */
				w->wf = 0;
				if (nwk < 16) wk[nwk++] = &w->wf; else xf_wake(&w->wf);
			}
			if (is_main) n_wake_sig++;
		}
	}
	xm_unlock(&sm);
	while (nwk > 0) xf_wake(wk[--nwk]);
}
/* the waiters per key (hashed; updated under sm by the waiters, which hold the GIL as they register): a wake whose key
 * no one waits for -- most of them (a ReleaseMutex / SetEvent nobody is blocked on: ~1000 a frame) -- returns without
 * taking the lock or walking the list */
#define WKEYS 1024u
static int wkey_n[WKEYS];
static inline u32 wkey_h(uintptr_t k) { return (u32)((k >> 3) ^ (k >> 13) ^ (k >> 23)) & (WKEYS - 1u); }
void xrc_wake(uintptr_t key) {
	if (!__atomic_load_n(&wlist, __ATOMIC_ACQUIRE) || !__atomic_load_n(&wkey_n[wkey_h(key)], __ATOMIC_ACQUIRE)) return;
	if (is_main) n_wake_calls++;
	wake_matching(key, 0);
}
void xrc_state_changed(void) { if (wlist) wake_matching(0, 1); }

static int nthreads_alive = 1, nblocked_forever;
/* A background thread's adaptive spin (XRC_WAIT_SPIN_BG_US unset): it spins SPIN_ADAPT_US before sleeping only while
 * most of its recent blocking waits ended within that -- a job thread the main thread wakes several times a frame,
 * handing it a step and waiting for it at once (the opening battle's physics workers: 5 a frame, a wake-up costing
 * ~200 us on WSL). A thread that mostly waits long (a frame, a timer, a loader) does not spin. spin_score: a moving
 * average, 0..256, of short (256) and long (0) waits. XRC_WAIT_SPIN_BG_US=N: N us for every background wait (0: none). */
#define SPIN_ADAPT_US 300
#define SPIN_SCORE_ON 128
static inline void wait_scored(unsigned long long us) {
	spin_score = (spin_score * 7u + (us <= SPIN_ADAPT_US ? 256u : 0u)) / 8u;
}
/* since when the main thread is asleep in a wait (xrc_now_us; 0: not asleep) -- the frame limiter's wait mostly: vk_d3d9.c's
 * ahead pipeline builders start work only then */
volatile unsigned long long xrc_main_asleep_us;
/* (futex mode) a blocked wait asleep on its word, sm held on entry and on return; until: the CLOCK_MONOTONIC ms to wake
 * by (0: none). 0 when that time has come */
static int wf_sleep(Waiter *w, unsigned long long until) {
	unsigned long long t = until ? now_ms() : 0;
	if (until && t >= until) return 0;
	w->wf = 1;
	xm_unlock(&sm);
	xf_wait(&w->wf, 1, until ? (unsigned)(until - t) : 0u);
	xm_lock(&sm);
	w->wf = 0;
	return !until || now_ms() < until;
}
int xrc_block_wait_keys(const uintptr_t *keys, int nkeys, int (*ready)(void *), void *arg, u32 ms) {
	unsigned long long t_in = now_ms(), deadline = ms == 0xffffffffu ? 0 : t_in + ms, warn = t_in + 20000; /* (one clock read) */
	int forever = ms == 0xffffffffu, warned = 0;
	(void)warn; (void)warned; /* (XRC_NO_TOOLS: no warning) */
	Waiter *w = &wself;
	int ts_prev, blocked = 0;
	unsigned long long wt0 = 0;
	if (!w->init) { xc_init(&w->cv); w->init = 1; }
	wait_begin(ms);
	ts_prev = xrc_ts_push(xrc_ts_cur() == XS_LIMIT ? XS_LIMIT : XS_GUEST); /* (the frame limiter's semaphore: its own) */
	for (;;) {
		unsigned long long t, until;
		if (ready(arg)) {
			if (blocked) xrc_ev('R', 0);
			if (blocked && !is_main) wait_scored(now_us() - wt0);
			wait_end(); xrc_ts_pop(ts_prev); return 1;
		}
		t = now_ms();
		if (!forever && t >= deadline) { wait_end(); xrc_ts_pop(ts_prev); return 0; }
		/* (tools builds only: the game's worker threads wait forever by design -- a player's log got their stacks without
		 * this line, its fprintf dropped by XRC_NO_TOOLS, and looked like a crash report) */
#ifndef XRC_NO_TOOLS
		if (forever && !warned && t >= warn) {
			fprintf(stderr, "xrc: thread %x has been blocked for 20 s (%d of %d threads blocked without a timeout)\n",
			        xrc_thread_id(), nblocked_forever + 1, nthreads_alive);
			xrc_print_stack();
			warned = 1;
		}
#endif
		until = forever ? t + 1000 : (deadline - t > 1000 ? t + 1000 : deadline);
		xm_lock(&sm);
		w->keys = keys; w->nkeys = nkeys; w->woken = 0; w->queued = 0;
		if (wake_q < 0) wake_q = !xrc_getenv("XRC_WAKE_QUEUE") || atoi(xrc_getenv("XRC_WAKE_QUEUE")) != 0;
		if (gil_fifo < 0) gil_fifo = gil_fifo_env();
		{ GilW *g = &gself; if (!g->init) { xc_init(&g->cv); g->init = 1; } w->g = g; w->main = is_main; }
		{ int k; for (k = 0; k < nkeys; k++) __atomic_add_fetch(&wkey_n[wkey_h(keys[k])], 1, __ATOMIC_RELEASE); }
		if (!blocked) { blocked = 1; wt0 = now_us(); }
		w->prev = 0; w->next = wlist;
		if (wlist) wlist->prev = w;
		wlist = w;
		if (forever) nblocked_forever++;
		sm_held = 1;
		xrc_ev('B', 0);
#ifdef __EMSCRIPTEN__
		unsigned long long mb_t0 = is_main ? now_us() : 0;
#endif
		xrc_gil_release();
		sm_held = 0;
		if (pend_wake) { volatile int *p = pend_wake; pend_wake = 0; xm_unlock(&sm); xf_wake(p); xm_lock(&sm); } /* (futex mode) */
		/* the main thread spins a little before sleeping (XRC_WAIT_SPIN_US, default 400; not in the frame limiter): most
		 * of its waits are for a job another thread finishes within that, and the wake-up then costs nothing. Its waker
		 * queues it for the GIL (go, by the hand-over) or signals it (woken) -- both read here without the lock */
		if (ms && xrc_ts_cur() != XS_LIMIT) {
			static int spin_us = -1, spin_bg_us = -2;
			if (spin_us < 0) spin_us = xrc_getenv("XRC_WAIT_SPIN_US") ? atoi(xrc_getenv("XRC_WAIT_SPIN_US")) : 400;
			if (spin_bg_us < -1) spin_bg_us = xrc_getenv("XRC_WAIT_SPIN_BG_US") ? atoi(xrc_getenv("XRC_WAIT_SPIN_BG_US")) : -1;
			int sp = is_main ? spin_us : spin_bg_us >= 0 ? spin_bg_us : spin_score >= SPIN_SCORE_ON ? SPIN_ADAPT_US : 0;
			if (sp > 0) {
				unsigned long long s0 = now_us(), lim = s0 + (unsigned long long)sp;
				xm_unlock(&sm);
				for (;;) {
					int k;
					if (__atomic_load_n(&w->woken, __ATOMIC_ACQUIRE) &&
					    (!__atomic_load_n(&w->queued, __ATOMIC_ACQUIRE) || __atomic_load_n(&w->g->go, __ATOMIC_ACQUIRE))) break;
					for (k = 0; k < 64; k++) cpu_relax();
					if (now_us() >= lim) break;
				}
				xm_lock(&sm);
			}
		}
		if (is_main) __atomic_store_n(&xrc_main_asleep_us, now_us(), __ATOMIC_RELAXED); /* (asleep: the pipeline builders' cue, vk_d3d9.c) */
		if (xf_mode()) {
			while (!w->woken)
				if (!wf_sleep(w, until)) break;
		} else {
			while (!w->woken)
				if (!xc_wait_until(&w->cv, &sm, until)) break;
		}
		if (is_main) __atomic_store_n(&xrc_main_asleep_us, 0, __ATOMIC_RELAXED);
		/* (queued by a waker -- maybe just as this timed out: the GIL is coming; it waits for it, woken by the hand-over) */
		if (xf_mode()) { while (w->queued && !__atomic_load_n(&w->g->go, __ATOMIC_ACQUIRE)) wf_sleep(w, 0); }
		else while (w->queued && !__atomic_load_n(&w->g->go, __ATOMIC_ACQUIRE)) xc_wait(&w->cv, &sm);
		if (w->prev) w->prev->next = w->next; else wlist = w->next;
		if (w->next) w->next->prev = w->prev;
		{ int k; for (k = 0; k < nkeys; k++) __atomic_sub_fetch(&wkey_n[wkey_h(keys[k])], 1, __ATOMIC_RELEASE); }
		if (forever) nblocked_forever--;
		xm_unlock(&sm);
		xrc_ev('K', w->queued);
#ifdef __EMSCRIPTEN__
		unsigned long long mb_t1 = mb_t0 ? now_us() : 0;
#endif
		if (w->queued) gil_granted(); /* (handed the GIL already) */
		else xrc_gil_acquire();
#ifdef __EMSCRIPTEN__
		if (mb_t0) { xrc_mb_us[0] += mb_t1 - mb_t0; xrc_mb_us[1] += now_us() - mb_t1; xrc_mb_us[2]++; }
#endif
		xrc_ev('G', 0);
	}
}
int xrc_block_wait(int (*ready)(void *), void *arg, u32 ms) { return xrc_block_wait_keys(0, 0, ready, arg, ms); }
#ifdef _WIN32
/* Windows: a high-resolution waitable timer (~0.5 ms), as Sleep is 15.6 ms unless the timer resolution is raised --
 * and Windows 11 ignores timeBeginPeriod for a process whose window is hidden or occluded (a background test run):
 * the game's 1 ms timeSetEvent thread, its frame pacer's clock, then ticked at 64 Hz */
static void host_sleep_ms(u32 ms) {
	if (!sleep_timer) sleep_timer = CreateWaitableTimerExW(0, 0, 0x2 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, 0x1f0003 /* TIMER_ALL_ACCESS */);
	if (sleep_timer) {
		LARGE_INTEGER due;
		due.QuadPart = -(LONGLONG)ms * 10000;
		if (SetWaitableTimer(sleep_timer, &due, 0, 0, 0, FALSE)) { WaitForSingleObject(sleep_timer, INFINITE); return; }
	}
	Sleep(ms);
}
#endif
void xrc_sleep(u32 ms) {
	int ts_prev;
	if (ms == 0) { if (xrc_gil_waiters) xrc_yield(); return; }
#ifndef XRC_NO_TOOLS
	xrc_wait_note("Sleep", 0);
	wait_begin(ms);
#endif
	ts_prev = xrc_ts_push(XS_SLEEP);
	xrc_gil_release();
#ifdef _WIN32
	host_sleep_ms(ms);
#else
	{
		struct timespec ts;
		ts.tv_sec = ms / 1000;
		ts.tv_nsec = (long)(ms % 1000) * 1000000L;
		while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {}
	}
#endif
	xrc_gil_acquire();
	xrc_ts_pop(ts_prev);
	wait_end();
}

#ifdef __EMSCRIPTEN__
/* the browser: Sleep's wait, also ended by the display's next refresh (vblank.c: the page's requestAnimationFrame
 * notifies xrc_wasm_vb[0]); 1: a refresh came. (hle_system.c's 1 ms timer: XIII's frame pacer) */
int xrc_sleep_vblank(u32 ms) {
	extern volatile int32_t xrc_wasm_vb[2];
	int32_t v = __atomic_load_n(&xrc_wasm_vb[0], __ATOMIC_ACQUIRE);
	int ts_prev = xrc_ts_push(XS_SLEEP);
	xrc_gil_release();
	emscripten_futex_wait((volatile void *)&xrc_wasm_vb[0], (uint32_t)v, (double)ms);
	xrc_gil_acquire();
	xrc_ts_pop(ts_prev);
	return __atomic_load_n(&xrc_wasm_vb[0], __ATOMIC_ACQUIRE) != v;
}
#endif

/* ============================================================================================ threads */
typedef struct {
	u32 tid, start, param, teb, stack_lo, stack_hi;
	u32 stack_raw, teb_raw, tls_raw; /* (the guest heap blocks: freed when an exited thread's slot is reused) */
	volatile int done;
	u32 code;
#ifdef XRC_EXIT_JMP_BUF
	XRC_EXIT_JMP_BUF exit_jb;
#else
	jmp_buf exit_jb; /* (XRC_EXIT_SETJMP) */
#endif
	int suspended;    /* created with CREATE_SUSPENDED: no host thread until xrc_thread_resume */
	pthread_t host;
#if !defined(_WIN32) && !defined(__APPLE__)
	int ktid; /* (its kernel thread id, once it runs: the profiler's XRC_PROFILE_GIL; 0: none yet) */
#endif
	/* accounting for xrc_thread_report: the host thread's CPU clock, and time (us) holding / waiting for the GIL */
	int clk_ok;
#ifdef _WIN32
	void *h;
#elif defined(__APPLE__)
	unsigned mach; /* (its Mach thread port: thread_info) */
#else
	clockid_t clk;
#endif
	volatile unsigned long long gil_hold, gil_wait;
#ifdef XRC_PS4
	void *ps4_stack; /* (its host stack: direct memory, xrc_ps4.c) */
#endif
} Thread;
#define MAXTHREADS 64
static Thread threads[MAXTHREADS];
static int nthreads = 1; /* 0: the main thread */

u32 xrc_thread_id(void) { return threads[cur].tid ? threads[cur].tid : 0x1004u; }
int xrc_thread_index(void) { return cur; }
int xrc_thread_done(int i, u32 *code) {
	if (i <= 0 || i >= nthreads) return 0;
	if (threads[i].done && code) *code = threads[i].code;
	return threads[i].done;
}
int xrc_thread_by_id(u32 tid) {
	int i;
	for (i = 0; i < nthreads; i++)
		if (xrc_thread_id_of(i) == tid) return i;
	return -1;
}
u32 xrc_thread_id_of(int i) { return i == 0 ? 0x1004u : threads[i].tid; }
#if !defined(_WIN32) && !defined(__APPLE__)
/* (the profiler, XRC_PROFILE_GIL: the kernel thread id of a running guest thread, from a signal handler; 0: none) */
int xrc_thread_ktid_by_id(u32 tid) {
	int i = xrc_thread_by_id(tid);
	if (i <= 0 || threads[i].done || threads[i].suspended) return 0;
	return threads[i].ktid;
}
/* (xrc_android.c: whether a kernel thread is one of the game's -- they share the GIL, so they share the main thread's core) */
int xrc_thread_is_guest_ktid(int ktid) {
	int i;
	if (ktid <= 0) return 0;
	for (i = 1; i < MAXTHREADS; i++) if (threads[i].ktid == ktid && !threads[i].done) return 1;
	return 0;
}
#endif

/* ---- per-thread accounting (xrc_thread_report) */
static void self_clock(Thread *t) {
#ifdef _WIN32
	HANDLE h = 0;
	if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
		t->h = h;
		t->clk_ok = 1;
	}
#elif defined(__APPLE__)
	t->mach = pthread_mach_thread_np(pthread_self());
	t->clk_ok = t->mach != 0;
#else
	if (pthread_getcpuclockid(pthread_self(), &t->clk) == 0) t->clk_ok = 1;
#endif
}
/* the main thread (index 0) is the one that runs the constructors */
__attribute__((constructor)) static void main_clock(void) { self_clock(&threads[0]); }
unsigned long long xrc_main_gil_wait_us(void) { return threads[0].gil_wait; } /* (vk_d3d9.c's XRC_HITCH_MS) */
static void acct_gil(int hold, unsigned long long us) {
	Thread *t = &threads[cur];
	if (hold) t->gil_hold += us; else t->gil_wait += us;
}
static unsigned long long thread_cpu_us(Thread *t) {
	if (!t->clk_ok) return 0;
#ifdef _WIN32
	{
		FILETIME cr, ex, k, u;
		if (!GetThreadTimes((HANDLE)t->h, &cr, &ex, &k, &u)) return 0;
		return ((((unsigned long long)k.dwHighDateTime << 32) | k.dwLowDateTime) +
		        (((unsigned long long)u.dwHighDateTime << 32) | u.dwLowDateTime)) / 10ull;
	}
#elif defined(__APPLE__)
	{
		thread_basic_info_data_t bi;
		mach_msg_type_number_t n = THREAD_BASIC_INFO_COUNT;
		if (thread_info((thread_act_t)t->mach, THREAD_BASIC_INFO, (thread_info_t)&bi, &n) != KERN_SUCCESS) return 0;
		return (unsigned long long)(bi.user_time.seconds + bi.system_time.seconds) * 1000000ull +
		       (unsigned long long)(bi.user_time.microseconds + bi.system_time.microseconds);
	}
#else
	{
		struct timespec ts;
		if (clock_gettime(t->clk, &ts) != 0) return 0;
		return (unsigned long long)ts.tv_sec * 1000000ull + (unsigned long long)ts.tv_nsec / 1000ull;
	}
#endif
}
/* one line per busy thread since the last call: CPU, GIL held and GIL waited (spinning or asleep), in ms per frame
 * over nframes frames; the busiest first (f 0: only sets the baseline). Threads with under 0.1 ms/frame of any of them are left out. */
void xrc_thread_report(FILE *f, unsigned long long nframes) {
	static unsigned long long pc[MAXTHREADS], ph[MAXTHREADS], pw[MAXTHREADS];
	double cpu[MAXTHREADS], hold[MAXTHREADS], wait[MAXTHREADS], tc = 0, th = 0, tw = 0;
	int order[MAXTHREADS], n = nthreads, i, j, k = 0;
	if (!nframes) nframes = 1;
	for (i = 0; i < n; i++) {
		unsigned long long c = thread_cpu_us(&threads[i]), h = threads[i].gil_hold, w = threads[i].gil_wait;
		cpu[i] = (double)(c - pc[i]) / 1000.0 / (double)nframes;
		hold[i] = (double)(h - ph[i]) / 1000.0 / (double)nframes;
		wait[i] = (double)(w - pw[i]) / 1000.0 / (double)nframes;
		pc[i] = c; ph[i] = h; pw[i] = w;
		tc += cpu[i]; th += hold[i]; tw += wait[i];
		if (!f) continue;
		if (cpu[i] >= 0.1 || hold[i] >= 0.1 || wait[i] >= 0.1) order[k++] = i;
	}
	for (i = 1; i < k; i++) /* by CPU, descending */
		for (j = i; j > 0 && cpu[order[j]] > cpu[order[j - 1]]; j--) { int x = order[j]; order[j] = order[j - 1]; order[j - 1] = x; }
	if (!f) return;
	fprintf(f, "xrc:   threads, ms/frame cpu / GIL held / GIL waited: all %.2f / %.2f / %.2f\n", tc, th, tw);
	{
		static unsigned long long a0, b0, c0, d0, e0;
		double nf = (double)nframes;
		static unsigned long long q0;
		fprintf(f, "xrc:   main thread a frame: %.1f GIL releases, %.1f hand-overs to a sleeping thread (a wake-up) + %.1f to a spinning one; %.1f wakes of a waited-for object, %.1f waiters woken now + %.1f queued for the GIL (woken by the hand-over)\n",
		        (double)(n_rel - e0) / nf, (double)(n_hand_sleep - a0) / nf, (double)(n_hand_spin - b0) / nf, (double)(n_wake_calls - d0) / nf, (double)(n_wake_sig - c0) / nf, (double)(n_wake_q - q0) / nf);
		a0 = n_hand_sleep; b0 = n_hand_spin; c0 = n_wake_sig; d0 = n_wake_calls; e0 = n_rel; q0 = n_wake_q;
	}
	for (i = 0; i < k; i++) {
		Thread *t = &threads[order[i]];
		char nm[16];
		if (order[i] == 0) snprintf(nm, sizeof nm, "main");
		else snprintf(nm, sizeof nm, "%08x", t->start);
		fprintf(f, "xrc:     %04x %-8s %6.2f / %6.2f / %6.2f%s\n", xrc_thread_id_of(order[i]), nm, cpu[order[i]],
		        hold[order[i]], wait[order[i]], t->done ? " (exited)" : "");
	}
}

/* the TEB of a thread (as setup_thread in xrc_rt.c does for the main one) */
static u32 make_teb(u32 tid, u32 lo, u32 hi, u32 *teb_raw, u32 *tls_raw) {
	u32 raw = xrc_alloc(0x2000, 0), t = (raw + 0xfffu) & ~0xfffu, tls, n; /* (xrc_alloc: none left ends the game with a message) */
	memset(xrc_mem + raw, 0, 0x2000);
	*teb_raw = raw;
	M32(t + 0x00) = 0xffffffffu;
	M32(t + 0x04) = hi;
	M32(t + 0x08) = lo;
	M32(t + 0x18) = t;
	M32(t + 0x20) = 0x1000;
	M32(t + 0x24) = tid;
	M32(t + 0x2c) = t + 0x800;
	M32(t + 0x30) = XRC_PEB;
	/* static TLS: a fresh copy of the template */
	n = xrc_tls_hi > xrc_tls_lo ? xrc_tls_hi - xrc_tls_lo : 0;
	tls = xrc_alloc(n + xrc_tls_zfill + 16, 0);
	memset(xrc_mem + tls, 0, n + xrc_tls_zfill + 16);
	if (n) memcpy(xrc_mem + tls, xrc_mem + xrc_tls_lo, n);
	M32(t + 0x800) = tls;
	*tls_raw = tls;
	return t;
}
/* a slot for a new thread, with its id. 2026-11-22: slots were never reused -- each cutscene's Bink decode threads
 * (CreateThread) and each timeSetEvent took new ones, and with all 64 gone CreateThread failed. When the table is
 * full, an exited thread's slot is reused: its guest stack, TEB and TLS freed (nothing runs on them: its host thread
 * set done with the GIL held and touches no guest memory after releasing it). Ids stay unique (a thread handle holds
 * the id, hle_kernel32_io.c: a stale one finds no thread and reads as exited). With the GIL held. */
static Thread *new_slot(void) {
	static u32 next_tid = 0x1004u + 4u * MAXTHREADS;
	Thread *t;
	int i;
	if (nthreads < MAXTHREADS) {
		t = &threads[nthreads++];
		memset(t, 0, sizeof *t);
		t->tid = 0x1004u + 4u * (u32)(t - threads);
		return t;
	}
	for (i = 1; i < nthreads; i++)
		if (threads[i].done) break;
	if (i == nthreads) return 0;
	t = &threads[i];
	if (t->stack_raw) xrc_heap_free(t->stack_raw);
	if (t->teb_raw) xrc_heap_free(t->teb_raw);
	if (t->tls_raw) xrc_heap_free(t->tls_raw);
#ifdef _WIN32
	if (t->h) CloseHandle(t->h);
#endif
	memset(t, 0, sizeof *t);
	t->tid = next_tid;
	next_tid += 4u;
	if (next_tid < 0x1004u) next_tid = 0x1004u + 4u * MAXTHREADS; /* (wrapped: ~1e9 threads) */
	return t;
}

/* XRC_DENORMALS=0: the host's SSE flushes denormal results to zero and reads denormal inputs as zero (MXCSR FTZ |
 * DAZ) on every thread that runs guest code -- no slow microcode paths for tiny values, but results unlike the
 * original's (its MXCSR was the default 0x1f80: denormals on). Set on the main thread and each guest thread. */
void xrc_host_fp_mode(void) {
#if defined(__x86_64__) || defined(__i386__) || defined(_M_X64)
	static int off = -1;
	if (off < 0) { const char *e = xrc_getenv("XRC_DENORMALS"); off = e && atoi(e) == 0 && *e == '0'; }
	if (off) _mm_setcsr(_mm_getcsr() | 0x8040u);
#endif
}
#ifdef XRC_PS4
#define PS4_GUEST_STACK (16u << 20)
int xrc_ps4_thread(pthread_t *t, pthread_attr_t *attr, size_t n, void *(*fn)(void *), void *arg, void **stack);
void xrc_ps4_stack_done(void *p, size_t n);
#endif
static void *thread_main(void *p) {
	Thread *t = (Thread *)p;
	XCtx c;
#ifdef XRC_PS4
	void *own_stack = t->ps4_stack; /* (read now: the slot is another thread's once this one is done) */
#endif
#ifdef _WIN32
	{ ULONG g = 64u << 10; SetThreadStackGuarantee(&g); } /* (room to report a stack overflow: win_report, xrc_rt.c) */
#endif
	xrc_host_fp_mode();
	cur = (int)(t - threads);
#if !defined(_WIN32) && !defined(__APPLE__) && !defined(XRC_PS4) && !defined(__EMSCRIPTEN__) /* (PS4: FreeBSD's syscall numbers -- not Linux's gettid; the browser: none) */
	t->ktid = (int)syscall(SYS_gettid);
#endif
#ifdef __ANDROID__
	{ extern void xrc_android_game_thread(const char *); xrc_android_game_thread("a guest thread"); } /* (its cores, nice -10: before any guest code) */
#endif
#ifndef _WIN32
	xrc_crash_thread_init();
#endif
	self_clock(t);
#ifndef XRC_NO_TOOLS
	{ /* (the guest thread id as the host thread's name: top -H, /proc/PID/task/T/comm) */
		char nm[16];
		snprintf(nm, sizeof nm, "g%x", t->tid);
		xrc_thread_name(nm);
	}
#endif
	xrc_gil_acquire();
	xrc_teb = t->teb;
	xrc_ctx_init(&c, t->stack_hi - 64);
	if (!XRC_EXIT_SETJMP(t->exit_jb)) {
		u32 a = t->param;
		xrc_call_guest(&c, t->start, 1, &a);
		t->code = c.eax;
	}
	xrc_stack_unbind(); /* (c, on this stack, is going away) */
	t->done = 1;
	nthreads_alive--;
	if (xrc_tool_env("XRC_TRACE_THREADS")) fprintf(stderr, "xrc: thread %x exited (%u)\n", t->tid, t->code);
	xrc_state_changed();
	xrc_gil_release();
#ifdef _WIN32
	if (sleep_timer) { CloseHandle(sleep_timer); sleep_timer = 0; } /* (its Sleep timer: a handle left per thread otherwise) */
#else
	xrc_crash_thread_done(); /* (its signal stack: 256 KB left per thread otherwise) */
#endif
#ifdef XRC_PS4
	xrc_ps4_stack_done(own_stack, PS4_GUEST_STACK); /* (kept for another thread: xrc_ps4.c) */
#endif
	return 0;
}

/* starts the host thread of guest thread t */
static void start_host(Thread *t) {
	pthread_attr_t at;
	/* host stack: the translated code recurses as deep as the guest does, with bigger frames */
	pthread_attr_init(&at);
#ifdef XRC_PS4 /* (16 MB of direct memory: xrc_ps4.c) */
	if (xrc_ps4_thread(&t->host, &at, PS4_GUEST_STACK, thread_main, t, &t->ps4_stack) != 0) xrc_fatal(0, "pthread_create failed");
#else
#ifdef __EMSCRIPTEN__
	/* (the browser: 4 MB -- only the locals that live in memory go there, the calls themselves on the browser's own
	 * stack; 64 MB x 32 threads did not fit next to the guest's 2 GB in a 32-bit WebAssembly memory, 2026-12-20: none
	 * used 1 MB in the Ch13 field (Brave); xrc_preempt logs a thread's deepest use over 1 MB) */
	pthread_attr_setstacksize(&at, 4u << 20);
#else
	pthread_attr_setstacksize(&at, 64u << 20);
#endif
	{ /* (no room for 64 MB of address space -- a memory limit, an iPhone's small address space: a smaller stack, which
	   * the game's threads fit too, rather than the end. 2026-12-24) */
		unsigned mb = 64;
		int r;
		while ((r = pthread_create(&t->host, &at, thread_main, t)) != 0) {
#ifndef __EMSCRIPTEN__
			if ((mb /= 2) >= 4) { pthread_attr_setstacksize(&at, (size_t)mb << 20); continue; }
#endif
			xrc_fatal(0, "a thread could not be started (error %d): the system has no memory or threads left", r);
		}
		if (mb < 64) { static int said; if (!said++) xrc_log("xrc: threads: stacks of %u MB (no room for 64)\n", mb); }
	}
#endif
	pthread_attr_destroy(&at);
	pthread_detach(t->host);
}
/* a new guest thread running start(param); returns its index (0 on failure), *tid its id. suspended (CreateThread
 * CREATE_SUSPENDED): it starts at xrc_thread_resume. */
int xrc_thread_create(u32 start, u32 param, u32 stack, u32 *tid) { return xrc_thread_create_s(start, param, stack, tid, 0); }
int xrc_thread_create_s(u32 start, u32 param, u32 stack, u32 *tid, int suspended) {
	Thread *t;
	u32 raw;
	if (stack < 0x40000u) stack = 0x100000u;
	stack = (stack + 0xfffu) & ~0xfffu;
	raw = xrc_heap_alloc(stack + 0x1000u, 0);
	if (!raw) return 0;
	if (!(t = new_slot())) { xrc_heap_free(raw); return 0; }
	t->stack_raw = raw;
	t->stack_lo = (raw + 0xfffu) & ~0xfffu;
	t->stack_hi = t->stack_lo + stack;
	t->start = start;
	t->param = param;
	t->suspended = 0;
	t->teb = make_teb(t->tid, t->stack_lo, t->stack_hi, &t->teb_raw, &t->tls_raw);
	nthreads_alive++;
	t->suspended = suspended;
	if (!suspended) start_host(t);
	if (xrc_tool_env("XRC_TRACE_THREADS"))
		fprintf(stderr, "xrc: thread %x created: start %08x(%08x), stack %08x..%08x\n", t->tid, start, param, t->stack_lo, t->stack_hi);
	if (tid) *tid = t->tid;
	return (int)(t - threads);
}
/* ResumeThread: the previous suspend count (a thread created suspended starts now) */
int xrc_thread_resume(int i) {
	if (i <= 0 || i >= nthreads || !threads[i].suspended) return 0;
	threads[i].suspended = 0;
	start_host(&threads[i]);
	return 1;
}
/* makes the calling host thread (one the runtime did not start: a DLL's callback thread) a guest thread with its own
 * stack and TEB, and *c its context. With the GIL held. */
void xrc_thread_adopt(XCtx *c) {
	Thread *t;
	u32 raw, stack = 0x40000u;
#ifdef _WIN32
	{ ULONG g = 64u << 10; SetThreadStackGuarantee(&g); } /* (room to report a stack overflow: win_report, xrc_rt.c) */
#endif
	if (!(t = new_slot())) xrc_fatal(0, "too many threads (adopting a host thread): %d alive", MAXTHREADS);
	raw = xrc_alloc(stack + 0x1000u, 0);
	t->stack_raw = raw;
	t->stack_lo = (raw + 0xfffu) & ~0xfffu;
	t->stack_hi = t->stack_lo + stack;
	t->teb = make_teb(t->tid, t->stack_lo, t->stack_hi, &t->teb_raw, &t->tls_raw);
	cur = (int)(t - threads);
#if !defined(_WIN32) && !defined(__APPLE__) && !defined(XRC_PS4) && !defined(__EMSCRIPTEN__) /* (PS4: FreeBSD's syscall numbers -- not Linux's gettid; the browser: none) */
	t->ktid = (int)syscall(SYS_gettid);
#endif
	self_clock(t);
	xrc_teb = t->teb;
	nthreads_alive++;
	xrc_ctx_init(c, t->stack_hi - 64);
	if (xrc_tool_env("XRC_TRACE_THREADS")) fprintf(stderr, "xrc: host thread adopted as %x\n", t->tid);
}
void xrc_thread_exit(u32 code) {
	if (cur == 0) {
		fprintf(stderr, "xrc: ExitThread(%u) on the main thread\n", code);
		exit((int)code);
	}
	threads[cur].code = code;
#ifdef XRC_EXIT_LONGJMP
	XRC_EXIT_LONGJMP(threads[cur].exit_jb);
#else
	longjmp(threads[cur].exit_jb, 1);
#endif
}

/* a host thread of the runtime's own (not a guest thread) with a 16 MB stack: the default is 8 MB on Linux but 512 KB on
 * macOS (and 1-2 MB on Windows), too little for what some of them call -- the pipeline builders' vkCreateGraphicsPipelines
 * is, on MoltenVK, SPIRV-Cross translating each shader to Metal (recursive) and Metal's compiler; the movie threads run
 * FFmpeg's decoders. Returns pthread_create's result. */
int xrc_thread_big(pthread_t *t, void *(*fn)(void *), void *arg) {
	pthread_attr_t at;
	int r;
	pthread_attr_init(&at);
#ifdef XRC_PS4 /* (4 MB of direct memory: xrc_ps4.c -- none of FFmpeg's or a shader compiler's work here) */
	r = xrc_ps4_thread(t, &at, 4u << 20, fn, arg, 0);
#else
	pthread_attr_setstacksize(&at, 16u << 20);
	r = pthread_create(t, &at, fn, arg);
#endif
	pthread_attr_destroy(&at);
	return r;
}
