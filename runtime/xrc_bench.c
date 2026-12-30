/* xrc_bench.c - CPU benchmarks with little run-to-run noise (tools builds; for headless Linux runs).
 *
 * XRC_BENCH=secs,count[,label]: from the first frame at or after secs (seconds since the start, real time: menus,
 * loads and XRC_INPUT taps as in a normal run), count frames measured on a fixed-step clock, then a summary and exit.
 *
 * What makes runs differ, and what is done about it:
 *   - the work: the game simulates the time that passed, so a slow frame changes the next one (more steps, other work).
 *     Here a fixed-step clock: from the window's first Present on,
 *     the game's clocks (QueryPerformanceCounter, GetTickCount, timeGetTime; hle_kernel32.c, hle_system.c) say exactly
 *     1/60 s more at each Present, whatever the frame really took; within a frame they run at real speed but stop just
 *     short of the next frame's time (so a frame never sees more than one step pass). Taps (hle_dinput.c) are on this clock too, so one in the
 *     window lands on the same frame every run. In XRC_FRAME_LIMIT builds the limiter releases each frame at once
 *     from half a second before the window (XRC_UNLOCKED, set here), so a run takes as long as its CPU work. Without XRC_FRAME_LIMIT the game's own pacer
 *     would wait for time that does not come: the clock is then left alone (measured only).
 *     No Present for over 1 s (a loading stall): the clock runs on at real speed after its step, and the next Present
 *     starts the schedule again from there ("re-anchored" in the summary -- a measured window should have none).
 *   - the measure: the main thread's own CPU time (CLOCK_THREAD_CPUTIME_ID: accounted by the scheduler, not sampled;
 *     waits for the GIL, the GPU or a sleep are not in it), the process's CPU time, the wall time, the dispatcher's
 *     slow-path lookups (ncalls: only a rough check of the work, it varies about 2% between identical runs), and on Linux machines
 *     that have them the main thread's user-mode instructions retired (perf_event_open; WSL2 has none).
 *   - the statistics: an exact frame window, so runs are the same length; per metric the median, the mean, the
 *     trimmed mean (the middle 80%), p90, p99, the standard deviation and the window's total.
 *
 * More switches: XRC_BENCH_OUT=file  one line per run appended ("bench label=... key=value ..."; tools/benchcmp reads
 * them); XRC_BENCH_CSV=file  each measured frame (main_cpu_us, proc_cpu_us, wall_us, calls, instr); XRC_BENCH_PIN=n
 * the main thread kept on CPU n (Linux: no migrations). Use with XRC_NO_GPU=1 (no renderer: lavapipe's own CPU work is
 * noise) or XRC_VK_HEADLESS=1, and the same XRC_INPUT script for every run. */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE /* (sched_setaffinity) */
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "xrc_rt.h"

#ifdef XRC_NO_TOOLS
int xrc_bench_on(void) { return 0; }
unsigned long long xrc_bench_time(unsigned long long real) { return real; }
void xrc_bench_present(unsigned long long real) { (void)real; }
#else
#include <pthread.h>
#include <math.h>
#ifdef _WIN32
#include <windows.h>
#include <intrin.h>
#endif
#if defined(__linux__) && !defined(__ANDROID__)
#include <sched.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <linux/perf_event.h>
#endif

unsigned long long xrc_ncalls(void);

static int on = -1;       /* XRC_BENCH given */
static int fixed;         /* the fixed-step clock (XRC_FRAME_LIMIT builds) */
static unsigned long long ck_hz = 60; /* (XRC_BENCH_HZ: its steps a second -- 120 for an XRC_FPS=120 run) */
static double b_secs;              /* (the window starts at the first frame at or after this, seconds) */
static unsigned long long b_count;
static char b_label[64];

static unsigned long long ck_stall_v = 10000000ull; /* (the bench clock's stall threshold: below) */
int xrc_bench_on(void) {
	if (on < 0) {
		const char *e = xrc_getenv("XRC_BENCH"), *c;
		on = 0;
		if (e && *e) {
			b_secs = strtod(e, (char **)&c);
			if (*c == ',') b_count = strtoull(c + 1, (char **)&c, 10);
			if (*c == ',') snprintf(b_label, sizeof b_label, "%s", c + 1);
			if (!b_label[0]) snprintf(b_label, sizeof b_label, "run");
			if (!b_count) b_count = 600;
			on = 1;
			ck_stall_v = (c = xrc_getenv("XRC_BENCH_STALL_MS")) && atoi(c) > 0 ? (unsigned long long)atoi(c) * 10000ull : 10000000ull;
#ifdef XRC_FRAME_LIMIT
			fixed = 1;
			if ((c = xrc_getenv("XRC_BENCH_HZ")) && atoi(c) >= 30 && atoi(c) <= 1000) ck_hz = (unsigned long long)atoi(c);
			if (!xrc_getenv("XRC_UNLOCKED")) { /* (ovr_game.c: no frame limit from then on -- before the stepped clock, whose
			                                 time stands still until a Present: a limiter waiting on it would stall) */
				char u[64];
				snprintf(u, sizeof u, "%.3f", b_secs > 0.5 ? b_secs - 0.5 : 0.0);
				xrc_setenv("XRC_UNLOCKED", u, 1);
			}
#endif
			fprintf(stderr, "xrc: bench: %llu frames measured from %.1f s (%s)%s\n", b_count, b_secs, b_label,
			        fixed ? "; the game's clocks step 1/rate s a frame (XRC_BENCH_HZ, else 60), the frame limiter released"
			              : "; NOT an XRC_FRAME_LIMIT build: the game's clocks left real (more noise)");
		}
	}
	return on;
}

/* ------------------------------------------------------------------------------------------- the fixed-step clock
 * times in 100 ns units (the performance counter's); real = the clock as it would be */
static pthread_mutex_t ck_m = PTHREAD_MUTEX_INITIALIZER;
static int ck_started;
static unsigned long long ck_anchor, ck_k, ck_vstart, ck_rstart, ck_reanchors;
/* (1 s without a Present; XRC_BENCH_STALL_MS: longer -- a slow platform's frames, the PS4's software renderer: a
 * second or more each, the clock ran at real speed and scripted taps came far too early) */
#define CK_STALL ck_stall_v
static unsigned long long ck_target(unsigned long long k) { return ck_anchor + (k * 10000000ull + ck_hz / 2) / ck_hz; }
static unsigned long long ck_read(unsigned long long real) {
	unsigned long long e = real > ck_rstart ? real - ck_rstart : 0, step = ck_target(ck_k + 1) - ck_vstart;
	if (e < CK_STALL) return ck_vstart + (e < step - 1 ? e : step - 1);
	return ck_vstart + (step - 1) + (e - CK_STALL);
}
unsigned long long xrc_bench_time(unsigned long long real) {
	unsigned long long v;
	if (!xrc_bench_on() || !fixed) return real;
	pthread_mutex_lock(&ck_m);
	v = ck_started ? ck_read(real) : real;
	pthread_mutex_unlock(&ck_m);
	return v;
}
static void ck_present(unsigned long long real) {
	pthread_mutex_lock(&ck_m);
	if (!ck_started) {
		ck_started = 1;
		ck_anchor = ck_vstart = real; ck_rstart = real; ck_k = 0;
	} else {
		unsigned long long v = ck_read(real), t = ck_target(ck_k + 1);
		if (v > t) { ck_anchor = v; ck_k = 0; t = v; ck_reanchors++; } else ck_k++;
		ck_vstart = t; ck_rstart = real;
	}
	pthread_mutex_unlock(&ck_m);
}

/* ------------------------------------------------------------------------------------------- the measurements */
typedef struct { double main_cpu, proc_cpu, wall, calls, instr, need; } Sample;
static Sample *smp;
static unsigned long long nsmp, re0;
static int measuring;
static double p_main, p_proc, p_wall, p_calls, p_instr, p_limit;
/* the frame limiter's wait so far (ms; the frame report's XS_LIMIT): a frame's need = its wall time less that */
static double limit_ms(void) { unsigned long long us[XS_N]; xrc_ts_read(us); return (double)us[XS_LIMIT] / 1000.0; }
static int perf_fd = -1;

static double clock_ms(int id) {
	struct timespec ts;
	clock_gettime(id, &ts);
	return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}
static double main_cpu_ms(void) {
#ifdef _WIN32
	/* (Windows, 2026-12-17: CLOCK_THREAD_CPUTIME_ID is winpthreads' GetThreadTimes, which moves in scheduler ticks
	 * (15.6 ms) -- most frames read 0 or one tick. QueryThreadCycleTime counts the thread's own cycles exactly (TSC
	 * rate), made ms with the TSC rate measured once against QueryPerformanceCounter) */
	static double cyc_per_ms;
	ULONG64 c = 0;
	if (cyc_per_ms <= 0) {
		LARGE_INTEGER f, q0, q1;
		unsigned long long t0, t1;
		QueryPerformanceFrequency(&f);
		QueryPerformanceCounter(&q0); t0 = __rdtsc();
		Sleep(50);
		QueryPerformanceCounter(&q1); t1 = __rdtsc();
		cyc_per_ms = (double)(t1 - t0) / ((double)(q1.QuadPart - q0.QuadPart) * 1000.0 / (double)f.QuadPart);
		fprintf(stderr, "xrc: bench: main-thread CPU time from QueryThreadCycleTime (%.0f MHz)\n", cyc_per_ms / 1000.0);
	}
	QueryThreadCycleTime(GetCurrentThread(), &c);
	return (double)c / cyc_per_ms;
#elif defined(CLOCK_THREAD_CPUTIME_ID)
	return clock_ms(CLOCK_THREAD_CPUTIME_ID);
#else
	return clock_ms(CLOCK_MONOTONIC);
#endif
}
static double proc_cpu_ms(void) {
#ifdef CLOCK_PROCESS_CPUTIME_ID
	return clock_ms(CLOCK_PROCESS_CPUTIME_ID);
#else
	return clock_ms(CLOCK_MONOTONIC);
#endif
}
static double instr_now(void) {
#if defined(__linux__) && !defined(__ANDROID__)
	long long n;
	if (perf_fd >= 0 && read(perf_fd, &n, sizeof n) == (ssize_t)sizeof n) return (double)n;
#endif
	return 0;
}
static void start_measuring(void) {
#if defined(__linux__) && !defined(__ANDROID__)
	{ /* the main thread's user-mode instructions (this thread: the one that presents) */
		struct perf_event_attr a;
		memset(&a, 0, sizeof a);
		a.type = PERF_TYPE_HARDWARE; a.size = sizeof a; a.config = PERF_COUNT_HW_INSTRUCTIONS;
		a.exclude_kernel = 1; a.exclude_hv = 1;
		perf_fd = (int)syscall(SYS_perf_event_open, &a, 0, -1, -1, 0);
		if (perf_fd < 0) fprintf(stderr, "xrc: bench: no instruction counter here (perf_event_open): CPU times only\n");
	}
	{
		const char *pin = xrc_getenv("XRC_BENCH_PIN");
		if (pin) {
			cpu_set_t s;
			CPU_ZERO(&s);
			CPU_SET(atoi(pin), &s);
			if (sched_setaffinity(0, sizeof s, &s) == 0) fprintf(stderr, "xrc: bench: the main thread kept on CPU %d\n", atoi(pin));
			else fprintf(stderr, "xrc: bench: XRC_BENCH_PIN=%s: could not pin\n", pin);
		}
	}
#endif
	smp = (Sample *)calloc((size_t)b_count, sizeof *smp);
	p_main = main_cpu_ms(); p_proc = proc_cpu_ms(); p_wall = clock_ms(CLOCK_MONOTONIC);
	p_calls = (double)xrc_ncalls(); p_instr = instr_now(); p_limit = limit_ms();
	re0 = ck_reanchors;
}
static int cmp_d(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }
typedef struct { double med, mean, trim, p90, p99, sd, total, min; } Stats;
static Stats stats_of(double *v, unsigned long long n) {
	Stats s;
	unsigned long long k, lo = n / 10, hi = n - n / 10;
	double sum = 0, tsum = 0, sq = 0;
	memset(&s, 0, sizeof s);
	if (!n) return s;
	qsort(v, (size_t)n, sizeof *v, cmp_d);
	for (k = 0; k < n; k++) sum += v[k];
	s.total = sum; s.mean = sum / (double)n; s.min = v[0];
	for (k = 0; k < n; k++) sq += (v[k] - s.mean) * (v[k] - s.mean);
	s.sd = n > 1 ? sqrt(sq / (double)(n - 1)) : 0;
	for (k = lo; k < hi; k++) tsum += v[k];
	s.trim = hi > lo ? tsum / (double)(hi - lo) : s.mean;
	s.med = n & 1 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2;
	s.p90 = v[(n * 90) / 100 < n ? (n * 90) / 100 : n - 1];
	s.p99 = v[(n * 99) / 100 < n ? (n * 99) / 100 : n - 1];
	return s;
}
static void finish(void) {
	const char *outp = xrc_getenv("XRC_BENCH_OUT"), *csvp = xrc_getenv("XRC_BENCH_CSV");
	double *v = (double *)malloc((size_t)nsmp * sizeof *v);
	Stats m, p, w, c, in, nd;
	unsigned long long k;
	char line[1024];
	if (csvp) {
		FILE *f = fopen(csvp, "w");
		if (f) {
			fprintf(f, "window_frame,main_cpu_us,proc_cpu_us,wall_us,calls,instr\n");
			for (k = 0; k < nsmp; k++)
				fprintf(f, "%llu,%.1f,%.1f,%.1f,%.0f,%.0f\n", k + 1, smp[k].main_cpu * 1e3, smp[k].proc_cpu * 1e3, smp[k].wall * 1e3, smp[k].calls, smp[k].instr);
			fclose(f);
		}
	}
#define ST(field, out) for (k = 0; k < nsmp; k++) v[k] = smp[k].field; out = stats_of(v, nsmp);
	ST(main_cpu, m) ST(proc_cpu, p) ST(wall, w) ST(calls, c) ST(instr, in) ST(need, nd)
#undef ST
	snprintf(line, sizeof line,
	         "bench label=%s frames=%llu main_cpu_med_ms=%.4f main_cpu_trim_ms=%.4f main_cpu_mean_ms=%.4f main_cpu_p90_ms=%.4f main_cpu_p99_ms=%.4f "
	         "main_cpu_sd_ms=%.4f main_cpu_total_ms=%.2f proc_cpu_med_ms=%.4f proc_cpu_trim_ms=%.4f proc_cpu_total_ms=%.2f wall_med_ms=%.4f "
	         "wall_trim_ms=%.4f need_med_ms=%.4f need_trim_ms=%.4f lookups_per_frame=%.1f instr_med=%.0f instr_total=%.0f reanchored=%llu fixed_clock=%d",
	         b_label, (unsigned long long)nsmp, m.med, m.trim, m.mean, m.p90, m.p99, m.sd, m.total, p.med, p.trim, p.total, w.med, w.trim, nd.med, nd.trim,
	         c.mean, in.med, in.total, ck_reanchors - re0, fixed);
	fprintf(stderr, "xrc: bench: %llu frames: main thread CPU %.3f ms median, %.3f trimmed mean, %.3f p90, %.3f p99 (sd %.3f); "
	                "process CPU %.3f ms median; wall %.3f ms median; %.0f dispatcher lookups a frame (a rough check that runs did the same work)%s\n",
	        (unsigned long long)nsmp, m.med, m.trim, m.p90, m.p99, m.sd, p.med, w.med, c.mean, ck_reanchors - re0 ? "; RE-ANCHORED (a stall in the window)" : "");
	fprintf(stderr, "xrc: %s\n", line);
	if (outp) {
		FILE *f = fopen(outp, "a");
		if (f) { fprintf(f, "%s\n", line); fclose(f); }
	}
	fflush(stderr);
	exit(0);
}
void xrc_bench_present(unsigned long long real) {
	if (!xrc_bench_on()) return;
	if (!measuring) { /* (the performance counter starts at a minute: hle_kernel32.c qpc_real) */
		if (real < 600000000ull + (unsigned long long)(b_secs * 1e7)) return;
		measuring = 1;
		if (fixed) ck_present(real);
		start_measuring();
		return;
	}
	if (fixed) ck_present(real);
	if (nsmp < b_count) {
		double mc = main_cpu_ms(), pc = proc_cpu_ms(), wl = clock_ms(CLOCK_MONOTONIC), ca = (double)xrc_ncalls(), in = instr_now(), lm = limit_ms();
		Sample *s = &smp[nsmp++];
		s->main_cpu = mc - p_main; s->proc_cpu = pc - p_proc; s->wall = wl - p_wall; s->calls = ca - p_calls; s->instr = in - p_instr;
		s->need = (wl - p_wall) - (lm - p_limit);
		p_main = mc; p_proc = pc; p_wall = wl; p_calls = ca; p_instr = in; p_limit = lm;
		if (nsmp == b_count) finish();
	}
}
#endif
