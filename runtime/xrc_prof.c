/* xrc_prof.c -- the capture profiler (Debug & Profile Tools builds; XRC_PROF=1, the launcher's Options "Profiler").
 *
 * What it is for: where the time goes in a real session -- the CPU threads (the game's, the renderer's, the driver's,
 * the audio's), the GPU, and the slow frames -- without making the game itself slower or hitchy while it measures.
 *
 * Capture: F12 starts and stops it (XRC_PROF=1); XRC_PROF_DELAY=S starts it S seconds after the start by itself, and
 * XRC_PROF_SECS=S stops it after S seconds (else F12 again, the exit, or its sample memory full: XRC_PROF_MB, 256).
 * At the stop the report is written beside the log: <program>-profile-<date>-<time>.txt (and named in the log).
 *
 * How (Windows): a sampler thread wakes about XRC_PROF_HZ (1000) times a second, at a randomly jittered interval
 * (+-30%: never in step with the 60 Hz frame, which would see the same part of every frame). For each thread of the
 * process it first reads its CPU cycle counter (QueryThreadCycleTime: exact, and no need to stop it); a thread that has
 * not run for at least 2% of an interval since its last sample is not touched at all -- most threads are asleep at any
 * moment, and the old sampler (XRC_PROFILE) suspended every guest thread every millisecond, which is what made it
 * laggy. A thread that has run is suspended just long enough to read its registers and copy the top of its stack
 * (XRC_PROF_STACK_KB, 32); nothing that could take a lock is done while it is stopped (a thread stopped holding the
 * loader's or the heap's lock would otherwise hang the sampler, and the game with it). After it runs again, the copy is
 * unwound with the x64 unwind data (every function of the program and of the system's DLLs has it): the full host call
 * stack, translated functions included -- xf_/xd_<guest address> -- so the guest call path comes with it. Each sample
 * is weighted by the cycles the thread ran since its previous one, so the per-thread CPU times are exact and the
 * per-function shares are those of CPU time, not of sample counts; a thread's short bursts below the threshold are
 * carried over to its next sample. The time the sampler holds each thread is measured too (the report's first lines:
 * typically a few microseconds per sample, well under 1% of the main thread).
 *
 * Frames: the renderer reports each present (xrc_prof_frame_info: present-to-present time, the main thread's CPU time,
 * and where its time went -- the draws, vkQueueSubmit, acquire + present, waiting for the GPU, the frame limiter, the
 * GIL, ...) and each frame's GPU time from its timestamp queries (xrc_prof_gpu). The report: frame time percentiles,
 * the averages of the breakdown and what bounds the frame rate; per thread its CPU time and top functions; the main
 * thread's top functions by self and by total time, with their callers; the modules (the game, the driver, the
 * system); and the slowest frames, each with the main thread's top functions within it and the busiest other thread.
 *
 * Elsewhere (Linux, Android, macOS): not yet -- XRC_PROFILE (xrc_rt.c) as before. */
#include "xrc_rt.h"
#include "xrc_tool_env.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32) && !defined(XRC_NO_TOOLS) && defined(__x86_64__)
#include <windows.h>
#include <tlhelp32.h>
#include <x86intrin.h>

int xrc_prof_on; /* XRC_PROF given: the renderer then keeps each frame's breakdown (vk_d3d9.c) */

/* ---------------------------------------------------------------------------------------------- the data */
#define PMAXT 256      /* threads seen in a capture */
#define PMAXD 48       /* frames of a sample's call stack */
#define PMAXF 400000u  /* frames (presents) in a capture: ~1.8 hours at 60 fps */
typedef struct {
	DWORD tid;
	HANDLE h;
	ULONG64 cyc0, cyc_last, cyc_now, carry; /* (cycles: at the capture's start / the last look / now; not yet sampled) */
	unsigned char *teb;
	char name[48];
	unsigned long long nsamp, held_ticks; /* (QPC ticks it was held suspended) */
	int alive, seen;
} PThr;
typedef struct { /* a sample in the arena: then its `depth` return addresses (u64) */
	unsigned t_us;  /* from the capture's start */
	unsigned short thr;
	unsigned char depth, flags;
	unsigned w;     /* cycles it stands for (/16) */
} PSamp;
typedef struct {
	unsigned long long frame;
	unsigned long long t_end;
	float interval, cpu, gpu, draw, submit, present, fwait, limit, gil, flush, alloc;
} PFrame;
static PThr thr[PMAXT];
static int nthr;
static unsigned char *arena;
static size_t arena_cap, arena_len;
static PFrame *frames;
static volatile long nframes;
static unsigned long long frame0 = ~0ull; /* (the first frame number of the capture) */
static volatile int capturing, stop_req, start_req, busy; /* busy: a report being written */
static unsigned long long cap_t0, cap_t1; /* xrc_now_us at the start / stop */
static unsigned long long tsc0, tsc1;
static LARGE_INTEGER qf;
static DWORD main_tid, my_tid;
static unsigned hz = 1000, stack_kb = 32;
static unsigned char *stk_copy; /* (one sample's stack copy, and room past it for a frame that reads beyond) */
#define STK_SLACK (256u << 10)
typedef LONG(NTAPI *NtQIT)(HANDLE, int, PVOID, ULONG, PULONG);
static NtQIT nt_qit;
typedef HRESULT(WINAPI *GetDesc)(HANDLE, PWSTR *);
typedef HRESULT(WINAPI *SetDesc)(HANDLE, PCWSTR);
static GetDesc get_desc;
static unsigned long long total_held_main, nsamp_total, n_skipped_idle, n_suspend_fail;

/* the calling thread's name where Windows tools see it (Task Manager's details, debuggers, this report) */
void xrc_win_thread_desc(const char *name) {
	static SetDesc sd;
	static int looked;
	WCHAR w[64];
	if (!looked) { looked = 1; sd = (SetDesc)(void *)GetProcAddress(GetModuleHandleA("kernel32.dll"), "SetThreadDescription"); }
	if (!sd || !MultiByteToWideChar(CP_UTF8, 0, name, -1, w, 64)) return;
	sd(GetCurrentThread(), w);
}

static void thr_name(PThr *t) {
	PWSTR w = 0;
	t->name[0] = 0;
	if (get_desc && SUCCEEDED(get_desc(t->h, &w)) && w) {
		WideCharToMultiByte(CP_UTF8, 0, w, -1, t->name, sizeof t->name, 0, 0);
		LocalFree(w);
	}
	if (t->tid == main_tid) snprintf(t->name, sizeof t->name, "main (the game, the renderer)");
}

/* the process's threads now (new ones opened, gone ones marked) */
static void scan_threads(void) {
	HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
	THREADENTRY32 te;
	DWORD pid = GetCurrentProcessId();
	int k;
	if (s == INVALID_HANDLE_VALUE) return;
	for (k = 0; k < nthr; k++) thr[k].seen = 0;
	te.dwSize = sizeof te;
	if (Thread32First(s, &te)) do {
		if (te.th32OwnerProcessID != pid || te.th32ThreadID == my_tid) continue;
		for (k = 0; k < nthr; k++) if (thr[k].tid == te.th32ThreadID && thr[k].alive) break;
		if (k < nthr) { thr[k].seen = 1; if (!thr[k].name[0] || thr[k].name[0] == '?') thr_name(&thr[k]); continue; }
		if (nthr >= PMAXT) continue;
		{
			PThr *t = &thr[nthr];
			HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
			struct { LONG st; PVOID teb; PVOID pid, tid; ULONG_PTR aff; LONG pri, base; } tbi;
			if (!h) continue;
			memset(t, 0, sizeof *t);
			t->tid = te.th32ThreadID;
			t->h = h;
			t->alive = t->seen = 1;
			if (nt_qit && nt_qit(h, 0 /* ThreadBasicInformation */, &tbi, sizeof tbi, 0) >= 0) t->teb = (unsigned char *)tbi.teb;
			QueryThreadCycleTime(h, &t->cyc0);
			t->cyc_last = t->cyc_now = t->cyc0;
			thr_name(t);
			nthr++;
		}
	} while (Thread32Next(s, &te));
	CloseHandle(s);
	for (k = 0; k < nthr; k++)
		if (thr[k].alive && !thr[k].seen) { QueryThreadCycleTime(thr[k].h, &thr[k].cyc_now); thr[k].alive = 0; CloseHandle(thr[k].h); thr[k].h = 0; }
}

/* ---- a minimal x64 unwinder over a copied stack (no exceptions: every stack read is checked against the copy) ---- */
typedef struct {
	DWORD64 r[16]; /* rax rcx rdx rbx rsp rbp rsi rdi r8 .. r15 */
	DWORD64 rip;
	DWORD64 cb, ce;   /* the copy */
	DWORD64 olo, ohi; /* the original addresses it holds */
} Unw;
static DWORD64 unw_xl(const Unw *u, DWORD64 v) { return v >= u->olo && v < u->ohi ? v - u->olo + u->cb : v; }
static int unw_rd(const Unw *u, DWORD64 a, DWORD64 *v) {
	if (a < u->cb || a + 8 > u->ce) return 0;
	memcpy(v, (const void *)(uintptr_t)a, 8);
	return 1;
}
/* the top frame stopped in an epilog ([add rsp, n | lea rsp, [fp + n]] pop* ret): done by hand, as the unwind codes describe
 * the prolog only; 1 if it was one */
static int unw_epilog(Unw *u, const unsigned char *p) {
	DWORD64 rsp = u->r[4], v;
	int i = 0, k;
	if ((p[0] & 0xf8) == 0x48 && p[1] == 0x83 && p[2] == 0xc4) { rsp += (DWORD64)(signed char)p[3]; i = 4; }
	else if ((p[0] & 0xf8) == 0x48 && p[1] == 0x81 && p[2] == 0xc4) { int x; memcpy(&x, p + 3, 4); rsp += (DWORD64)(long long)x; i = 7; }
	for (k = 0; k < 16; k++) {
		if (p[i] >= 0x58 && p[i] <= 0x5f) i += 1;
		else if (p[i] == 0x41 && p[i + 1] >= 0x58 && p[i + 1] <= 0x5f) i += 2;
		else break;
	}
	if (p[i] != 0xc3 && p[i] != 0xc2 && !(p[i] == 0xf3 && p[i + 1] == 0xc3)) return 0;
	/* it is one: do it */
	i = 0;
	if ((p[0] & 0xf8) == 0x48 && (p[1] == 0x83 || p[1] == 0x81) && p[2] == 0xc4) i = p[1] == 0x83 ? 4 : 7;
	for (k = 0; k < 16; k++) {
		int reg;
		if (p[i] >= 0x58 && p[i] <= 0x5f) { reg = p[i] - 0x58; i += 1; }
		else if (p[i] == 0x41 && p[i + 1] >= 0x58 && p[i + 1] <= 0x5f) { reg = 8 + p[i + 1] - 0x58; i += 2; }
		else break;
		if (!unw_rd(u, rsp, &v)) return -1;
		u->r[reg] = unw_xl(u, v);
		rsp += 8;
	}
	if (!unw_rd(u, rsp, &v)) return -1;
	u->rip = v;
	u->r[4] = rsp + 8;
	return 1;
}
/* one frame up; 0: no further */
static int unw_step(Unw *u, int top) {
	DWORD64 ib = 0, v, frame;
	PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(u->rip, &ib, 0);
	DWORD off;
	int chain, machframe = 0;
	if (!fe) { /* no unwind data: a leaf (its return address at rsp) -- only believable at the top */
		if (!top || !unw_rd(u, u->r[4], &v)) return 0;
		u->rip = v;
		u->r[4] += 8;
		return 1;
	}
	off = (DWORD)(u->rip - ib - fe->BeginAddress);
	if (top) { int e = unw_epilog(u, (const unsigned char *)(uintptr_t)u->rip); if (e) return e > 0; }
	for (chain = 0; chain < 32; chain++) {
		const unsigned char *ui = (const unsigned char *)(uintptr_t)(ib + fe->UnwindData);
		unsigned flags = ui[0] >> 3, prolog = ui[1], cnt = ui[2], fr = ui[3] & 15, froff = (ui[3] >> 4) * 16u, i;
		const unsigned short *code = (const unsigned short *)(ui + 4);
		if ((ui[0] & 7) != 1 && (ui[0] & 7) != 2) return 0;
		frame = u->r[4];
		if (fr) { /* (a frame register, once the prolog set it: the saves are relative to it) */
			int set = chain > 0 || off >= prolog;
			for (i = 0; !set && i < cnt; i++) if (((code[i] >> 8) & 15) == 3 && (code[i] & 0xff) <= off) set = 1;
			if (set) frame = u->r[fr] - froff;
		}
		for (i = 0; i < cnt;) {
			unsigned at = code[i] & 0xff, op = (code[i] >> 8) & 15, info = code[i] >> 12, n = 1;
			int done = chain > 0 || at <= off; /* (this operation of the prolog has run) */
			switch (op) {
			case 0: /* PUSH_NONVOL */
				if (done) { if (!unw_rd(u, u->r[4], &v)) return 0; u->r[info] = unw_xl(u, v); u->r[4] += 8; }
				break;
			case 1: /* ALLOC_LARGE */
				if (info == 0) { n = 2; if (done) u->r[4] += (DWORD64)code[i + 1] * 8; }
				else { n = 3; if (done) u->r[4] += (DWORD64)code[i + 1] | (DWORD64)code[i + 2] << 16; }
				break;
			case 2: /* ALLOC_SMALL */
				if (done) u->r[4] += info * 8 + 8;
				break;
			case 3: /* SET_FPREG */
				if (done) u->r[4] = u->r[fr] - froff;
				break;
			case 4: /* SAVE_NONVOL */
				n = 2;
				if (done) { if (!unw_rd(u, frame + (DWORD64)code[i + 1] * 8, &v)) return 0; u->r[info] = unw_xl(u, v); }
				break;
			case 5: /* SAVE_NONVOL_FAR */
				n = 3;
				if (done) { if (!unw_rd(u, frame + ((DWORD64)code[i + 1] | (DWORD64)code[i + 2] << 16), &v)) return 0; u->r[info] = unw_xl(u, v); }
				break;
			case 6: n = 2; break; /* EPILOG (version 2) / SAVE_XMM64 */
			case 7: n = 3; break; /* SAVE_XMM64_FAR */
			case 8: n = 2; break; /* SAVE_XMM128 */
			case 9: n = 3; break; /* SAVE_XMM128_FAR */
			case 10: /* PUSH_MACHFRAME: rip and rsp from the machine frame */
				if (done) {
					DWORD64 sp = u->r[4] + (info ? 8 : 0);
					if (!unw_rd(u, sp, &v)) return 0;
					u->rip = v;
					if (!unw_rd(u, sp + 24, &v)) return 0;
					u->r[4] = unw_xl(u, v);
					machframe = 1;
				}
				break;
			default: return 0;
			}
			i += n;
		}
		if (!(flags & 4 /* UNW_FLAG_CHAININFO */)) break;
		fe = (PRUNTIME_FUNCTION)(void *)(code + ((cnt + 1) & ~1u));
	}
	if (!machframe) {
		if (!unw_rd(u, u->r[4], &v)) return 0;
		u->rip = v;
		u->r[4] += 8;
	}
	return 1;
}

/* one sample of thread t (it has run); 0: the arena is full */
static int sample(PThr *t, int ti, ULONG64 cyc) {
	CONTEXT ctx;
	LARGE_INTEGER a, b;
	DWORD64 orig_rsp = 0, copied = 0, pcs[PMAXD];
	int d = 0;
	PSamp *s;
	if (arena_len + sizeof(PSamp) + PMAXD * 8 > arena_cap) return 0;
	QueryPerformanceCounter(&a);
	if (SuspendThread(t->h) == (DWORD)-1) { n_suspend_fail++; return 1; }
	/* --- held: no locks, no allocation, nothing but reading --- */
	memset(&ctx, 0, sizeof ctx);
	ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
	if (GetThreadContext(t->h, &ctx)) {
		DWORD64 lo = 0, hi = 0;
		if (t->teb) { memcpy(&hi, t->teb + 8, 8); memcpy(&lo, t->teb + 16, 8); } /* (NT_TIB: StackBase, StackLimit) */
		orig_rsp = ctx.Rsp;
		if (hi > lo && ctx.Rsp >= lo && ctx.Rsp < hi) {
			copied = hi - ctx.Rsp;
			if (copied > (DWORD64)stack_kb << 10) copied = (DWORD64)stack_kb << 10;
			memcpy(stk_copy, (const void *)(uintptr_t)ctx.Rsp, (size_t)copied);
		}
	} else ctx.Rip = 0;
	ResumeThread(t->h);
	/* --- running again --- */
	QueryPerformanceCounter(&b);
	t->held_ticks += (unsigned long long)(b.QuadPart - a.QuadPart);
	if (t->tid == main_tid) total_held_main += (unsigned long long)(b.QuadPart - a.QuadPart);
	if (!ctx.Rip) return 1;
	/* the unwind, on the copy (xrc_unw_step: our own reading of the x64 unwind data -- RtlVirtualUnwind raises
	 * STATUS_BAD_FUNCTION_TABLE on a frame it finds inconsistent, which nothing here can catch): every register that
	 * points into the copied part of the stack made to point into the copy */
	{
		Unw u;
		int k;
		u.cb = (DWORD64)(uintptr_t)stk_copy;
		u.ce = u.cb + copied;
		u.olo = orig_rsp;
		u.ohi = orig_rsp + copied;
		u.r[0] = ctx.Rax; u.r[1] = ctx.Rcx; u.r[2] = ctx.Rdx; u.r[3] = ctx.Rbx; u.r[4] = ctx.Rsp; u.r[5] = ctx.Rbp; u.r[6] = ctx.Rsi; u.r[7] = ctx.Rdi;
		u.r[8] = ctx.R8; u.r[9] = ctx.R9; u.r[10] = ctx.R10; u.r[11] = ctx.R11; u.r[12] = ctx.R12; u.r[13] = ctx.R13; u.r[14] = ctx.R14; u.r[15] = ctx.R15;
		for (k = 0; k < 16; k++) u.r[k] = unw_xl(&u, u.r[k]);
		u.rip = ctx.Rip;
		for (;;) {
			DWORD64 prev = u.r[4];
			pcs[d++] = u.rip;
			if (d >= PMAXD || !copied || !unw_step(&u, d == 1)) break;
			if (!u.rip || u.r[4] <= prev || u.r[4] < u.cb || u.r[4] > u.ce) break;
		}
	}
	s = (PSamp *)(arena + arena_len);
	s->t_us = (unsigned)(xrc_now_us() - cap_t0);
	s->thr = (unsigned short)ti;
	s->depth = (unsigned char)d;
	s->flags = 0;
	s->w = (unsigned)((cyc >> 4) > 0xffffffffull ? 0xffffffffull : cyc >> 4);
	memcpy(s + 1, pcs, (size_t)d * 8);
	arena_len += sizeof(PSamp) + (size_t)d * 8;
	t->nsamp++;
	nsamp_total++;
	return 1;
}

static void report(void);

static DWORD WINAPI sampler(LPVOID arg) {
	HANDLE tm = CreateWaitableTimerExW(0, 0, 0x2 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
	const char *e;
	unsigned long long auto_stop = 0, rnd = 0x9e3779b97f4a7c15ull ^ (unsigned long long)GetTickCount64();
	double delay = (e = xrc_tool_env("XRC_PROF_DELAY")) ? atof(e) : -1, secs = (e = xrc_tool_env("XRC_PROF_SECS")) ? atof(e) : 0;
	unsigned long long t_start = xrc_now_us(), last_scan = 0;
	(void)arg;
	my_tid = GetCurrentThreadId();
	xrc_win_thread_desc("xrc-profiler");
	if (!tm) tm = CreateWaitableTimerW(0, FALSE, 0); /* (older Windows: ~1 ms steps, with the game's timeBeginPeriod(1)) */
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
	for (;;) {
		unsigned long long now = xrc_now_us();
		if (!capturing) {
			if (delay >= 0 && now - t_start >= (unsigned long long)(delay * 1e6)) { delay = -1; start_req = 1; }
			if (start_req && !busy) {
				int k;
				start_req = 0;
				for (k = 0; k < nthr; k++) if (thr[k].h) CloseHandle(thr[k].h);
				nthr = 0; arena_len = 0; nframes = 0; frame0 = ~0ull;
				nsamp_total = n_skipped_idle = n_suspend_fail = total_held_main = 0;
				scan_threads();
				last_scan = now;
				cap_t0 = xrc_now_us();
				tsc0 = __rdtsc();
				auto_stop = secs > 0 ? cap_t0 + (unsigned long long)(secs * 1e6) : 0;
				capturing = 1;
				xrc_log("xrc: profiler: capturing%s (F10 to stop)\n", secs > 0 ? " for a while" : "");
			}
			Sleep(20);
			continue;
		}
		if (stop_req || (auto_stop && now >= auto_stop)) {
			int k;
			stop_req = 0;
			capturing = 0;
			cap_t1 = xrc_now_us();
			tsc1 = __rdtsc();
			for (k = 0; k < nthr; k++) if (thr[k].alive) QueryThreadCycleTime(thr[k].h, &thr[k].cyc_now);
			busy = 1;
			Sleep(150); /* (the last frames' GPU times come back a few frames late) */
			report();
			busy = 0;
			continue;
		}
		if (now - last_scan >= 250000) { scan_threads(); last_scan = now; }
		{ /* one tick: every thread that ran */
			int k;
			ULONG64 tick_cyc = 0;
			{ /* (cycles per interval: from the TSC rate so far) */
				unsigned long long el = now - cap_t0;
				if (el > 1000) tick_cyc = (ULONG64)((double)(__rdtsc() - tsc0) / (double)el * 1e6 / hz);
			}
			for (k = 0; k < nthr; k++) {
				PThr *t = &thr[k];
				ULONG64 c, dc;
				if (!t->alive || !QueryThreadCycleTime(t->h, &c)) continue;
				dc = c - t->cyc_last + t->carry;
				t->cyc_last = c;
				if (dc == 0) continue;
				if (tick_cyc && dc < tick_cyc / 50) { t->carry = dc; n_skipped_idle++; continue; } /* (asleep nearly all the time: not stopped) */
				t->carry = 0;
				if (!sample(t, k, dc)) { stop_req = 1; xrc_log("xrc: profiler: its memory is full (XRC_PROF_MB): stopping\n"); break; }
			}
		}
		{ /* the next tick: 1/hz +- 30% */
			LARGE_INTEGER due;
			double us;
			rnd ^= rnd << 13; rnd ^= rnd >> 7; rnd ^= rnd << 17;
			us = 1e6 / hz * (0.7 + 0.6 * (double)(rnd >> 11) / 9007199254740992.0);
			due.QuadPart = -(LONGLONG)(us * 10.0); /* (100 ns units, relative) */
			if (tm && SetWaitableTimer(tm, &due, 0, 0, 0, FALSE)) WaitForSingleObject(tm, 50);
			else Sleep(1);
		}
	}
	return 0;
}

void xrc_prof_start(void) {
	const char *e = xrc_tool_env("XRC_PROF");
	size_t mb = 256;
	if (!e || !*e || !strcmp(e, "0")) return;
	if ((e = xrc_tool_env("XRC_PROF_HZ")) && atoi(e) > 0) hz = (unsigned)atoi(e) > 10000u ? 10000u : (unsigned)atoi(e);
	if ((e = xrc_tool_env("XRC_PROF_STACK_KB")) && atoi(e) > 0) stack_kb = (unsigned)atoi(e) > 1024u ? 1024u : (unsigned)atoi(e);
	if ((e = xrc_tool_env("XRC_PROF_MB")) && atoi(e) > 0) mb = (size_t)atoi(e);
	QueryPerformanceFrequency(&qf);
	main_tid = GetCurrentThreadId();
	xrc_win_thread_desc("main");
	nt_qit = (NtQIT)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationThread");
	get_desc = (GetDesc)(void *)GetProcAddress(GetModuleHandleA("kernel32.dll"), "GetThreadDescription");
	arena_cap = mb << 20;
	arena = (unsigned char *)VirtualAlloc(0, arena_cap, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE); /* (pages only as used) */
	frames = (PFrame *)VirtualAlloc(0, (size_t)PMAXF * sizeof(PFrame), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	stk_copy = (unsigned char *)VirtualAlloc(0, ((size_t)stack_kb << 10) + STK_SLACK, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	if (!arena || !frames || !stk_copy) { xrc_log("xrc: profiler: no memory for it\n"); return; }
	xrc_prof_on = 1;
	CloseHandle(CreateThread(0, 0, sampler, 0, 0, 0));
	xrc_log("xrc: profiler: ready -- F10 (or F12) starts and stops a capture%s\n", xrc_tool_env("XRC_PROF_DELAY") ? " (and it starts by itself: XRC_PROF_DELAY)" : "");
}

/* F10 (or F12, which the Steam overlay may keep for its screenshots; XRC_PROF_KEY=N: another SDL scancode): a capture on / off
 * (1: the key was the profiler's) */
int xrc_prof_key(int scancode, int down, int repeat) {
	static int key = -1;
	if (!xrc_prof_on) return 0;
	if (key < 0) key = xrc_tool_env("XRC_PROF_KEY") && atoi(xrc_tool_env("XRC_PROF_KEY")) > 0 ? atoi(xrc_tool_env("XRC_PROF_KEY")) : 67;
	if (scancode != key && scancode != 69) return 0;
	if (down && !repeat) {
		if (capturing) stop_req = 1;
		else if (busy) xrc_log("xrc: profiler: still writing the last report\n");
		else start_req = 1;
	}
	return 1;
}

/* the renderer, at each present (main thread): the frame just ended */
void xrc_prof_frame_info(unsigned long long frame, unsigned long long t_end, double interval, double cpu, double draw, double submit,
                         double present, double fwait, double limit, double gil, double flush, double alloc) {
	long i;
	PFrame *f;
	if (!capturing) return;
	if (frame0 == ~0ull) frame0 = frame;
	if (frame < frame0 || frame - frame0 >= PMAXF) return;
	i = (long)(frame - frame0);
	f = &frames[i];
	f->frame = frame; f->t_end = t_end; f->interval = (float)interval; f->cpu = (float)cpu; f->draw = (float)draw;
	f->submit = (float)submit; f->present = (float)present; f->fwait = (float)fwait; f->limit = (float)limit; f->gil = (float)gil;
	f->flush = (float)flush; f->alloc = (float)alloc;
	f->gpu = -1; /* (its GPU time comes later: xrc_prof_gpu) */
	if (i + 1 > nframes) nframes = i + 1;
}
/* the renderer, when a frame's GPU timestamps are back (a few frames later) */
void xrc_prof_gpu(unsigned long long frame, double ms) {
	if (!xrc_prof_on || frame0 == ~0ull || frame < frame0 || frame - frame0 >= PMAXF) return;
	frames[frame - frame0].gpu = (float)ms;
}
/* the exit: a capture in progress ends with its report (up to 20 s) */
void xrc_prof_finish(void) {
	int k;
	if (!xrc_prof_on || (!capturing && !busy)) return;
	if (capturing) stop_req = 1;
	for (k = 0; k < 2000 && (capturing || busy || stop_req); k++) Sleep(10);
}

/* ---------------------------------------------------------------------------------------------- the report */
typedef struct { unsigned rva; const char *name; } Sym;
static Sym *syms;
static unsigned nsyms;
static int sym_cmp(const void *a, const void *b) { unsigned x = ((const Sym *)a)->rva, y = ((const Sym *)b)->rva; return x < y ? -1 : x > y; }
/* the program's COFF symbol table (the loader maps none of it: read from the file), its functions sorted */
static void load_syms(void) {
	unsigned char *b = (unsigned char *)GetModuleHandleA(0), *tab = 0;
	IMAGE_NT_HEADERS64 *nt = (IMAGE_NT_HEADERS64 *)(b + ((IMAGE_DOS_HEADER *)b)->e_lfanew);
	IMAGE_SECTION_HEADER *sec = IMAGE_FIRST_SECTION(nt);
	DWORD ptr = nt->FileHeader.PointerToSymbolTable, n = nt->FileHeader.NumberOfSymbols, ssz = 0, k;
	char p[MAX_PATH];
	char *strs = 0;
	FILE *f;
	if (!ptr || !n || !GetModuleFileNameA(0, p, MAX_PATH) || !(f = fopen(p, "rb"))) return;
	tab = (unsigned char *)malloc((size_t)n * 18u);
	if (tab && !_fseeki64(f, ptr, SEEK_SET) && fread(tab, 18, n, f) == n && fread(&ssz, 4, 1, f) == 1 && ssz >= 4 && ssz < (512u << 20) &&
	    (strs = (char *)malloc(ssz + 1)) != 0 && !_fseeki64(f, (long long)ptr + (long long)n * 18, SEEK_SET) && fread(strs, 1, ssz, f) == ssz) {
		strs[ssz] = 0;
		syms = (Sym *)malloc((size_t)n * sizeof(Sym));
		for (k = 0; syms && k < n; k += 1u + tab[(size_t)k * 18u + 17u]) {
			const unsigned char *s = tab + (size_t)k * 18u;
			short sn;
			WORD ty;
			DWORD v, z, so;
			memcpy(&v, s + 8, 4); memcpy(&sn, s + 12, 2); memcpy(&ty, s + 14, 2);
			if (sn <= 0 || sn > nt->FileHeader.NumberOfSections || !(sec[sn - 1].Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
			if (s[16] != IMAGE_SYM_CLASS_EXTERNAL && !(s[16] == IMAGE_SYM_CLASS_STATIC && (ty & 0x30) == 0x20)) continue;
			memcpy(&z, s, 4); memcpy(&so, s + 4, 4);
			if (!z) { if (so >= ssz) continue; syms[nsyms].name = strs + so; }
			else { char *nm = (char *)malloc(9); memcpy(nm, s, 8); nm[8] = 0; syms[nsyms].name = nm; }
			syms[nsyms++].rva = v + sec[sn - 1].VirtualAddress;
		}
		qsort(syms, nsyms, sizeof(Sym), sym_cmp);
	}
	free(tab);
	fclose(f);
}

typedef struct { uintptr_t lo, hi; char name[64]; Sym *ex; unsigned nex; int exe, ex_done; } PMod;
static PMod mods[512];
static int nmods;
static void load_mods(void) { /* (Toolhelp: no psapi) */
	HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, 0);
	MODULEENTRY32 me;
	HMODULE exe = GetModuleHandleA(0);
	if (s == INVALID_HANDLE_VALUE) return;
	me.dwSize = sizeof me;
	if (Module32First(s, &me)) do {
		if (nmods >= 512) break;
		mods[nmods].lo = (uintptr_t)me.modBaseAddr;
		mods[nmods].hi = mods[nmods].lo + me.modBaseSize;
		snprintf(mods[nmods].name, sizeof mods[nmods].name, "%s", me.szModule);
		mods[nmods].exe = me.hModule == exe;
		mods[nmods].ex = 0; mods[nmods].nex = 0; mods[nmods].ex_done = 0;
		nmods++;
	} while (Module32Next(s, &me));
	CloseHandle(s);
}
static void mod_exports(PMod *m) {
	unsigned char *b = (unsigned char *)m->lo;
	IMAGE_NT_HEADERS64 *nt = (IMAGE_NT_HEADERS64 *)(b + ((IMAGE_DOS_HEADER *)b)->e_lfanew);
	IMAGE_DATA_DIRECTORY *dd = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
	IMAGE_EXPORT_DIRECTORY *ed;
	DWORD *fn, *nm, k;
	WORD *ord;
	m->ex_done = 1;
	if (!dd->VirtualAddress || !dd->Size) return;
	ed = (IMAGE_EXPORT_DIRECTORY *)(b + dd->VirtualAddress);
	fn = (DWORD *)(b + ed->AddressOfFunctions); nm = (DWORD *)(b + ed->AddressOfNames); ord = (WORD *)(b + ed->AddressOfNameOrdinals);
	m->ex = (Sym *)malloc((ed->NumberOfNames + 1) * sizeof(Sym));
	for (k = 0; m->ex && k < ed->NumberOfNames; k++) {
		DWORD f;
		if (ord[k] >= ed->NumberOfFunctions) continue;
		f = fn[ord[k]];
		if (f >= dd->VirtualAddress && f < dd->VirtualAddress + dd->Size) continue; /* (a forwarder) */
		m->ex[m->nex].rva = f;
		m->ex[m->nex++].name = (const char *)(b + nm[k]);
	}
	if (m->ex) qsort(m->ex, m->nex, sizeof(Sym), sym_cmp);
}
static const Sym *nearest(const Sym *a, unsigned n, unsigned rva) {
	unsigned lo = 0, hi = n;
	if (!n || a[0].rva > rva) return 0;
	while (hi - lo > 1) { unsigned mid = (lo + hi) / 2; if (a[mid].rva <= rva) lo = mid; else hi = mid; }
	return &a[lo];
}

/* the functions: a return address / pc -> a function (its key: its start, or a 4 KB bucket of a module without symbols there) */
typedef struct { unsigned long long key; char name[96]; int mod; double self_main, total_main, self_all; unsigned last; } PFn;
static PFn *fns;
static unsigned nfns, cap_fns;
typedef struct { unsigned long long pc; unsigned fn; } PcEnt;
static PcEnt *pch;
static unsigned pch_mask;
static unsigned fnh_mask;
static unsigned *fnh; /* key -> fn + 1 */
static unsigned long long hmix(unsigned long long x) { x ^= x >> 33; x *= 0xff51afd7ed558ccdull; x ^= x >> 33; return x; }
static unsigned fn_of_key(unsigned long long key, const char *name, int mod) {
	unsigned i = (unsigned)hmix(key) & fnh_mask;
	while (fnh[i]) { if (fns[fnh[i] - 1].key == key) return fnh[i] - 1; i = (i + 1) & fnh_mask; }
	if (nfns == cap_fns) return 0; /* (full: the first function stands in -- not reached at these sizes) */
	fnh[i] = nfns + 1;
	memset(&fns[nfns], 0, sizeof fns[nfns]);
	fns[nfns].key = key;
	fns[nfns].mod = mod;
	fns[nfns].last = ~0u;
	snprintf(fns[nfns].name, sizeof fns[nfns].name, "%s", name);
	return nfns++;
}
static unsigned fn_of(unsigned long long pc, int is_ret) {
	unsigned i = (unsigned)hmix(pc) & pch_mask, f;
	unsigned long long a = is_ret ? pc - 1 : pc; /* (a return address: the call is before it) */
	int m;
	char nb[96];
	while (pch[i].pc) { if (pch[i].pc == pc) return pch[i].fn; i = (i + 1) & pch_mask; }
	for (m = 0; m < nmods; m++) if (a >= mods[m].lo && a < mods[m].hi) break;
	if (m == nmods) {
		snprintf(nb, sizeof nb, "? %llx", a & ~0xffffull);
		f = fn_of_key((a & ~0xffffull) | 1, nb, -1);
	} else if (mods[m].exe) {
		const Sym *s = nearest(syms, nsyms, (unsigned)(a - mods[m].lo));
		if (s) f = fn_of_key(mods[m].lo + s->rva, s->name, m);
		else { snprintf(nb, sizeof nb, "%s+%llx", mods[m].name, (a - mods[m].lo) & ~0xfffull); f = fn_of_key((a & ~0xfffull) | 1, nb, m); }
	} else {
		const Sym *s;
		if (!mods[m].ex_done) mod_exports(&mods[m]);
		s = nearest(mods[m].ex, mods[m].nex, (unsigned)(a - mods[m].lo));
		if (s && a - mods[m].lo - s->rva < 0x4000) { snprintf(nb, sizeof nb, "%s!%s", mods[m].name, s->name); f = fn_of_key(mods[m].lo + s->rva, nb, m); }
		else { snprintf(nb, sizeof nb, "%s+%llx", mods[m].name, (a - mods[m].lo) & ~0xfffull); f = fn_of_key((a & ~0xfffull) | 1, nb, m); }
	}
	pch[i].pc = pc;
	pch[i].fn = f;
	return f;
}

static int cmp_f(const void *a, const void *b) { float x = *(const float *)a, y = *(const float *)b; return x < y ? -1 : x > y; }
static double cyc_per_ms;
static double cms(double cyc) { return cyc_per_ms > 0 ? cyc / cyc_per_ms : 0; }

typedef struct { unsigned idx; double v; } Rank;
static int cmp_rank(const void *a, const void *b) { double x = ((const Rank *)a)->v, y = ((const Rank *)b)->v; return x > y ? -1 : x < y; }

/* a top list of the fns by a field (offset of a double in PFn) */
static unsigned top_fns(Rank *r, unsigned n, size_t off) {
	unsigned k, m = 0;
	for (k = 0; k < nfns; k++) { double v = *(const double *)((const char *)&fns[k] + off); if (v > 0) { r[m].idx = k; r[m++].v = v; } }
	qsort(r, m, sizeof(Rank), cmp_rank);
	return m < n ? m : n;
}

static void report(void) {
	char path[MAX_PATH + 64], *dot, *sl;
	SYSTEMTIME st;
	FILE *o;
	double el_ms = (double)(cap_t1 - cap_t0) / 1000.0, main_w = 0, all_w = 0;
	unsigned k, j, nsamp = 0, main_i = ~0u;
	size_t at;
	Rank *rank;
	int t;
	if (el_ms <= 0) return;
	cyc_per_ms = (double)(tsc1 - tsc0) / el_ms;
	/* the file: beside the program, <program>-profile-<date>-<time>.txt */
	GetLocalTime(&st);
	if (!GetModuleFileNameA(0, path, MAX_PATH)) strcpy(path, "xrc");
	sl = strrchr(path, '\\');
	dot = strrchr(path, '.');
	if (dot && (!sl || dot > sl)) *dot = 0;
	snprintf(path + strlen(path), 64, "-profile-%04u%02u%02u-%02u%02u%02u.txt", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
	if (!(o = fopen(path, "w"))) { xrc_log("xrc: profiler: cannot write %s\n", path); return; }
	xrc_log("xrc: profiler: %.1f s captured; writing the report...\n", el_ms / 1000);
	if (!syms) load_syms();
	nmods = 0;
	load_mods();
	cap_fns = 1u << 18;
	if (!fns) fns = (PFn *)malloc((size_t)cap_fns * sizeof(PFn));
	if (!fnh) fnh = (unsigned *)malloc((size_t)(cap_fns * 2) * sizeof(unsigned));
	fnh_mask = cap_fns * 2 - 1;
	pch_mask = (1u << 20) - 1;
	if (!pch) pch = (PcEnt *)malloc((size_t)(pch_mask + 1) * sizeof(PcEnt));
	rank = (Rank *)malloc((size_t)cap_fns * sizeof(Rank));
	if (!fns || !fnh || !pch || !rank) { fclose(o); return; }
	memset(fnh, 0, (size_t)(cap_fns * 2) * sizeof(unsigned));
	memset(pch, 0, (size_t)(pch_mask + 1) * sizeof(PcEnt));
	nfns = 0;
	for (t = 0; t < nthr; t++) if (thr[t].tid == main_tid) main_i = (unsigned)t;

	/* pass 1: every sample's functions; self / total of the main thread, self of all */
	{
		double *thr_w = (double *)calloc(PMAXT, sizeof(double));
		for (at = 0; at < arena_len; nsamp++) {
			PSamp *s = (PSamp *)(arena + at);
			unsigned long long *pc = (unsigned long long *)(s + 1);
			double w = (double)s->w * 16.0;
			unsigned f0 = fn_of(pc[0], 0);
			fns[f0].self_all += w;
			all_w += w;
			if (thr_w) thr_w[s->thr] += w;
			if (s->thr == main_i) {
				main_w += w;
				fns[f0].self_main += w;
				for (j = 0; j < s->depth; j++) {
					unsigned f = j ? fn_of(pc[j], 1) : f0;
					if (fns[f].last != nsamp) { fns[f].last = nsamp; fns[f].total_main += w; }
				}
			}
			at += sizeof(PSamp) + (size_t)s->depth * 8;
		}
		free(thr_w);
	}

	/* the header */
	fprintf(o, "WhiteRecomp profile: %.1f s, %u samples, %ld frames, %d threads seen; %u Hz target (jittered), stack copies of %u KB\n",
	        el_ms / 1000, nsamp, nframes, nthr, hz, stack_kb);
	fprintf(o, "The profiler's cost: the main thread held %.2f%% of the time (%.1f us a sample on average); %llu idle threads not stopped (looked at only)%s\n\n",
	        100.0 * (double)total_held_main / (double)qf.QuadPart * 1000.0 / el_ms,
	        main_i != ~0u && thr[main_i].nsamp ? (double)thr[main_i].held_ticks / (double)qf.QuadPart * 1e6 / (double)thr[main_i].nsamp : 0.0,
	        n_skipped_idle, n_suspend_fail ? " (some threads could not be stopped)" : "");

	/* frames */
	if (nframes > 1) {
		long n = 0, i, ng = 0;
		float *iv = (float *)malloc((size_t)nframes * sizeof(float)), *gp = (float *)malloc((size_t)nframes * sizeof(float));
		double s_int = 0, s_cpu = 0, s_gpu = 0, s_draw = 0, s_sub = 0, s_pres = 0, s_fw = 0, s_lim = 0, s_gil = 0, s_fl = 0, s_al = 0;
		for (i = 1; iv && gp && i < nframes; i++) { /* (the first: its interval reaches back before the capture) */
			PFrame *f = &frames[i];
			if (f->interval <= 0) continue;
			iv[n++] = f->interval;
			s_int += f->interval; s_cpu += f->cpu; s_draw += f->draw; s_sub += f->submit; s_pres += f->present; s_fw += f->fwait;
			s_lim += f->limit; s_gil += f->gil; s_fl += f->flush; s_al += f->alloc;
			if (f->gpu >= 0) { gp[ng++] = f->gpu; s_gpu += f->gpu; }
		}
		if (n > 0) {
			double a = s_int / n, rest;
			qsort(iv, (size_t)n, sizeof(float), cmp_f);
			if (ng) qsort(gp, (size_t)ng, sizeof(float), cmp_f);
			fprintf(o, "== Frames (present to present, the main thread)\n");
			fprintf(o, "  %ld frames: %.1f fps on average; frame time median %.2f ms, 90%% %.2f, 99%% %.2f, 99.9%% %.2f, worst %.2f ms\n",
			        n, 1000.0 / a, iv[n / 2], iv[n * 9 / 10], iv[n * 99 / 100], iv[n * 999 / 1000], iv[n - 1]);
			if (ng) fprintf(o, "  GPU time: median %.2f ms, 99%% %.2f, worst %.2f, average %.2f\n", gp[ng / 2], gp[ng * 99 / 100], gp[ng - 1], s_gpu / ng);
			else fprintf(o, "  GPU time: not measured (no timestamp queries on this device, or XRC_VK_GPU_TIME=0)\n");
			rest = (s_int - s_draw - s_sub - s_pres - s_fw - s_lim - s_gil - s_fl - s_al) / n;
			fprintf(o, "  A frame on average (%.2f ms), the main thread's time:\n", a);
			fprintf(o, "    %6.2f ms  the game's own work and the rest (translated code, the HLE layer)\n", rest);
			fprintf(o, "    %6.2f ms  the draws (state, shaders, pipelines, uploads)\n", s_draw / n);
			fprintf(o, "    %6.2f ms  vkQueueSubmit\n", s_sub / n);
			fprintf(o, "    %6.2f ms  acquire + present\n", s_pres / n);
			fprintf(o, "    %6.2f ms  waiting for the GPU (the frame fence)\n", s_fw / n);
			fprintf(o, "    %6.2f ms  the frame limiter (time to spare)\n", s_lim / n);
			fprintf(o, "    %6.2f ms  waiting for the GIL (another guest thread had it)\n", s_gil / n);
			fprintf(o, "    %6.2f ms  ring flushes / read-backs, %.2f ms memory allocations\n", s_fl / n, s_al / n);
			fprintf(o, "    (the main thread's CPU time: %.2f ms a frame)\n", s_cpu / n);
			{ /* what bounds it */
				double gpu = ng ? s_gpu / ng : 0, lim = s_lim / n, fw = s_fw / n, gil = s_gil / n;
				const char *v;
				if (lim > 0.15 * a) v = "the frame limiter: the game has time to spare (it would run faster unlimited)";
				else if (fw > 0.2 * a || gpu > 0.9 * a) v = "the GPU: the main thread waits for it";
				else if (gil > 0.15 * a) v = "the GIL: the main thread waits for other guest threads (loading, audio, scripts)";
				else v = "the main thread's CPU work: see its functions below";
				fprintf(o, "  Bound by: %s\n", v);
			}
			fputc('\n', o);
		}
		free(iv);
		free(gp);
	}

	/* threads */
	{
		Rank tr[PMAXT];
		int m = 0;
		fprintf(o, "== Threads (CPU time over the capture; %% of one core)\n");
		for (t = 0; t < nthr; t++) {
			double c = (double)(thr[t].cyc_now - thr[t].cyc0);
			if (c <= 0) continue;
			tr[m].idx = (unsigned)t; tr[m++].v = c;
		}
		qsort(tr, (size_t)m, sizeof(Rank), cmp_rank);
		for (k = 0; k < (unsigned)m; k++) {
			PThr *p = &thr[tr[k].idx];
			double ms = cms(tr[k].v);
			if (ms < el_ms * 0.002 && k >= 12) break; /* (the rest: under 0.2% of a core) */
			fprintf(o, "  %8.1f ms %5.1f%%  thread %5lu %-34s %llu samples\n", ms, 100.0 * ms / el_ms, (unsigned long)p->tid, p->name[0] ? p->name : "(unnamed)", p->nsamp);
		}
		fputc('\n', o);
		/* each busy thread's top functions (self) */
		for (k = 0; k < (unsigned)m && k < 16; k++) {
			PThr *p = &thr[tr[k].idx];
			unsigned ti = tr[k].idx, nr = 0, q;
			double tw = 0;
			Rank *r2;
			if (!p->nsamp || cms(tr[k].v) < el_ms * 0.01) continue;
			/* (per thread: a pass over its samples into a small table) */
			r2 = (Rank *)calloc(nfns, sizeof(Rank));
			if (!r2) continue;
			for (at = 0; at < arena_len;) {
				PSamp *s = (PSamp *)(arena + at);
				if (s->thr == ti) { unsigned f = fn_of(((unsigned long long *)(s + 1))[0], 0); r2[f].idx = f; r2[f].v += (double)s->w * 16.0; tw += (double)s->w * 16.0; }
				at += sizeof(PSamp) + (size_t)s->depth * 8;
			}
			qsort(r2, nfns, sizeof(Rank), cmp_rank);
			for (q = 0; q < nfns && r2[q].v > 0; q++) nr++;
			fprintf(o, "  -- thread %lu %s: its top functions (self)\n", (unsigned long)p->tid, p->name[0] ? p->name : "(unnamed)");
			for (q = 0; q < nr && q < (ti == main_i ? 8u : 10u); q++)
				fprintf(o, "    %5.1f%%  %s\n", 100.0 * r2[q].v / tw, fns[r2[q].idx].name);
			free(r2);
		}
		fputc('\n', o);
	}

	/* the main thread: self, total, callers; modules */
	if (main_w > 0) {
		unsigned n = top_fns(rank, 40, offsetof(PFn, self_main)), q;
		unsigned topf[15], ntop = n < 15 ? n : 15;
		fprintf(o, "== The main thread: functions by self time (the time in the function itself; %% of its sampled CPU time)\n");
		for (q = 0; q < n; q++) {
			fprintf(o, "  %5.2f%%  %7.1f ms  %s\n", 100.0 * rank[q].v / main_w, cms(rank[q].v), fns[rank[q].idx].name);
			if (q < ntop) topf[q] = rank[q].idx;
		}
		fputc('\n', o);
		n = top_fns(rank, 50, offsetof(PFn, total_main));
		fprintf(o, "== The main thread: functions by total time (with what they call)\n");
		for (q = 0; q < n; q++) fprintf(o, "  %5.1f%%  %s\n", 100.0 * rank[q].v / main_w, fns[rank[q].idx].name);
		fputc('\n', o);
		/* callers of the top self functions: their 3 next frames */
		fprintf(o, "== The main thread: where the top functions are called from (the 3 callers above each, most time first)\n");
		for (q = 0; q < ntop; q++) {
			typedef struct { unsigned a, b, c; double w; } Path;
			Path *ps = (Path *)calloc(4096, sizeof(Path));
			unsigned np = 0, i, z;
			double fw = 0;
			if (!ps) break;
			for (at = 0; at < arena_len;) {
				PSamp *s = (PSamp *)(arena + at);
				unsigned long long *pc = (unsigned long long *)(s + 1);
				if (s->thr == main_i && fn_of(pc[0], 0) == topf[q]) {
					unsigned c[3] = {~0u, ~0u, ~0u}, h = 0;
					for (j = 1; j < s->depth && h < 3; j++) { unsigned f = fn_of(pc[j], 1); if (f != topf[q] && (h == 0 || f != c[h - 1])) c[h++] = f; }
					for (i = 0; i < np; i++) if (ps[i].a == c[0] && ps[i].b == c[1] && ps[i].c == c[2]) break;
					if (i == np && np < 4096) { ps[np].a = c[0]; ps[np].b = c[1]; ps[np].c = c[2]; np++; }
					if (i < np) ps[i].w += (double)s->w * 16.0;
					fw += (double)s->w * 16.0;
				}
				at += sizeof(PSamp) + (size_t)s->depth * 8;
			}
			fprintf(o, "  %s (%.1f%%):\n", fns[topf[q]].name, 100.0 * fw / main_w);
			for (z = 0; z < 3 && np; z++) {
				unsigned best = 0;
				for (i = 1; i < np; i++) if (ps[i].w > ps[best].w) best = i;
				if (ps[best].w <= 0) break;
				fprintf(o, "    %5.1f%%  <- %s <- %s <- %s\n", 100.0 * ps[best].w / fw, ps[best].a != ~0u ? fns[ps[best].a].name : "?",
				        ps[best].b != ~0u ? fns[ps[best].b].name : "?", ps[best].c != ~0u ? fns[ps[best].c].name : "?");
				ps[best].w = 0;
			}
			free(ps);
		}
		fputc('\n', o);
		{ /* modules: where the main thread's own time is */
			double mw[513];
			int m;
			memset(mw, 0, sizeof mw);
			for (k = 0; k < nfns; k++) mw[fns[k].mod < 0 ? 512 : fns[k].mod] += fns[k].self_main;
			fprintf(o, "== The main thread: by module (self time)\n");
			for (;;) {
				int b = -1;
				for (m = 0; m <= 512; m++) if (mw[m] > 0 && (b < 0 || mw[m] > mw[b])) b = m;
				if (b < 0 || mw[b] < main_w * 0.001) break;
				fprintf(o, "  %5.1f%%  %s\n", 100.0 * mw[b] / main_w, b == 512 ? "(no module)" : mods[b].name);
				mw[b] = 0;
			}
			fputc('\n', o);
		}
	}

	/* the slowest frames */
	if (nframes > 2) {
		long i, nslow = 0;
		float *iv = (float *)malloc((size_t)nframes * sizeof(float));
		Rank *sr = (Rank *)malloc((size_t)nframes * sizeof(Rank));
		long n = 0;
		double med, thr_ms;
		for (i = 1; iv && i < nframes; i++) if (frames[i].interval > 0) iv[n++] = frames[i].interval;
		if (iv && sr && n > 0) {
			qsort(iv, (size_t)n, sizeof(float), cmp_f);
			med = iv[n / 2];
			thr_ms = med * 1.5 > med + 4 ? med * 1.5 : med + 4;
			for (i = 1; i < nframes; i++) if (frames[i].interval > thr_ms) { sr[nslow].idx = (unsigned)i; sr[nslow++].v = frames[i].interval; }
			qsort(sr, (size_t)nslow, sizeof(Rank), cmp_rank);
			/* XRC_PROF_SLOW_N: how many of the slowest frames are shown (20) */
			long nshow = xrc_tool_env("XRC_PROF_SLOW_N") && atol(xrc_tool_env("XRC_PROF_SLOW_N")) > 0 ? atol(xrc_tool_env("XRC_PROF_SLOW_N")) : 20;
			fprintf(o, "== Slow frames: %ld over %.1f ms (median %.2f); the worst %ld, each with the main thread's top functions in it\n",
			        nslow, thr_ms, med, nslow < nshow ? nslow : nshow);
			for (k = 0; k < (unsigned)nslow && k < (unsigned)nshow; k++) {
				PFrame *f = &frames[sr[k].idx];
				unsigned long long t1 = f->t_end - cap_t0, t0 = t1 > (unsigned long long)(f->interval * 1000) ? t1 - (unsigned long long)(f->interval * 1000) : 0;
				Rank fr[64];
				unsigned nf = 0, q;
				double fw = 0, other[PMAXT];
				int ob = -1;
				memset(other, 0, sizeof other);
				fprintf(o, "  frame %llu at %.2f s: %.2f ms (CPU %.2f, GPU %s%.2f) | draws %.2f, submit %.2f, present %.2f, GPU wait %.2f, limiter %.2f, GIL %.2f, flush %.2f, alloc %.2f\n",
				        f->frame, (double)t1 / 1e6, f->interval, f->cpu, f->gpu < 0 ? "?" : "", f->gpu < 0 ? 0.0 : f->gpu, f->draw, f->submit, f->present, f->fwait, f->limit, f->gil, f->flush, f->alloc);
				for (at = 0; at < arena_len;) {
					PSamp *s = (PSamp *)(arena + at);
					if (s->t_us > t0 && s->t_us <= t1) {
						double w = (double)s->w * 16.0;
						if (s->thr == main_i) {
							unsigned fn = fn_of(((unsigned long long *)(s + 1))[0], 0);
							for (q = 0; q < nf; q++) if (fr[q].idx == fn) break;
							if (q == nf && nf < 64) { fr[nf].idx = fn; fr[nf++].v = 0; }
							if (q < nf) fr[q].v += w;
							fw += w;
						} else other[s->thr] += w;
					}
					at += sizeof(PSamp) + (size_t)s->depth * 8;
				}
				qsort(fr, nf, sizeof(Rank), cmp_rank);
				for (q = 0; q < nf && q < 6; q++) fprintf(o, "      %5.1f%%  %s\n", 100.0 * fr[q].v / fw, fns[fr[q].idx].name);
				if (!nf) fprintf(o, "      (no main-thread samples: it was asleep or blocked -- waiting on the GPU, the GIL, or the system)\n");
				for (t = 0; t < nthr; t++) if (other[t] > 0 && (ob < 0 || other[t] > other[ob])) ob = t;
				if (ob >= 0 && cms(other[ob]) > 1.0)
					fprintf(o, "      busiest other thread: %lu %s, %.1f ms of CPU in this frame\n", (unsigned long)thr[ob].tid, thr[ob].name[0] ? thr[ob].name : "(unnamed)", cms(other[ob]));
				/* the main thread waited for the GIL: what that thread ran meanwhile -- each sample's function, the first
				 * translated function (xd_/xf_/xo_) up its stack and the one above that */
				if (ob >= 0 && f->gil > 2.0) {
					Rank sr2[64];
					unsigned ns2 = 0;
					double sw = 0;
					static char nm2[64][200];
					for (at = 0; at < arena_len;) {
						PSamp *s = (PSamp *)(arena + at);
						if (s->t_us > t0 && s->t_us <= t1 && s->thr == (unsigned)ob) {
							const unsigned long long *st = (const unsigned long long *)(s + 1);
							char b2[200];
							unsigned d, g = ~0u, g2 = ~0u, leaf = fn_of(st[0], 0);
							for (d = 1; d < s->depth; d++) {
								unsigned fd = fn_of(st[d], 1);
								const char *nn = fns[fd].name;
								if (nn[0] == 'x' && (nn[1] == 'd' || nn[1] == 'f' || nn[1] == 'o') && nn[2] == '_') { if (g == ~0u) g = fd; else if (fd != g) { g2 = fd; break; } }
							}
							snprintf(b2, sizeof b2, "%s <- %s <- %s", fns[leaf].name, g == ~0u ? "-" : fns[g].name, g2 == ~0u ? "-" : fns[g2].name);
							for (q = 0; q < ns2; q++) if (!strcmp(nm2[q], b2)) break;
							if (q == ns2 && ns2 < 64) { snprintf(nm2[ns2], sizeof nm2[ns2], "%s", b2); sr2[ns2].idx = ns2; sr2[ns2++].v = 0; }
							if (q < ns2) sr2[q].v += (double)s->w;
							sw += (double)s->w;
						}
						at += sizeof(PSamp) + (size_t)s->depth * 8;
					}
					qsort(sr2, ns2, sizeof(Rank), cmp_rank);
					for (q = 0; q < ns2 && q < 5; q++) fprintf(o, "        %5.1f%%  %s\n", 100.0 * sr2[q].v / sw, nm2[sr2[q].idx]);
				}
			}
			fputc('\n', o);
		}
		free(iv);
		free(sr);
	}

	/* everything, all threads: self */
	{
		unsigned n = top_fns(rank, 40, offsetof(PFn, self_all)), q;
		fprintf(o, "== All threads together: functions by self time (%% of all sampled CPU time)\n");
		for (q = 0; q < n; q++) fprintf(o, "  %5.2f%%  %7.1f ms  %s\n", 100.0 * rank[q].v / all_w, cms(rank[q].v), fns[rank[q].idx].name);
		fputc('\n', o);
	}
	fprintf(o, "(Names: xf_/xd_<address> are the game's functions, translated -- the address is the original exe's; hle_/vk_/xrc_ the\n"
	           " runtime's; module!export or module+offset another DLL's -- the graphics driver's, the system's. Self time: in the\n"
	           " function itself; total: with everything it calls. Times are CPU time: blocked or asleep is not counted.)\n");
	fclose(o);
	free(rank);
	xrc_log("xrc: profiler: report written: %s\n", path);
}

#else /* not Windows x64, or no tools: no capture profiler */
int xrc_prof_on;
void xrc_prof_start(void) {
#ifndef XRC_NO_TOOLS
	if (xrc_tool_env("XRC_PROF") && strcmp(xrc_tool_env("XRC_PROF"), "0")) xrc_log("xrc: profiler: XRC_PROF is Windows-only for now (XRC_PROFILE: the sampling profiler here)\n");
#endif
}
int xrc_prof_key(int scancode, int down, int repeat) { (void)scancode; (void)down; (void)repeat; return 0; }
void xrc_prof_frame_info(unsigned long long frame, unsigned long long t_end, double interval, double cpu, double draw, double submit,
                         double present, double fwait, double limit, double gil, double flush, double alloc) {
	(void)frame; (void)t_end; (void)interval; (void)cpu; (void)draw; (void)submit; (void)present; (void)fwait; (void)limit; (void)gil; (void)flush; (void)alloc;
}
void xrc_prof_gpu(unsigned long long frame, double ms) { (void)frame; (void)ms; }
void xrc_prof_finish(void) {}
#ifdef _WIN32
void xrc_win_thread_desc(const char *name) { (void)name; }
#endif
#endif
