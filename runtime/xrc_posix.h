/* xrc_posix.h -- the POSIX threads and clocks the runtime uses, where macOS differs from Linux.
 *
 * macOS has no pthread_condattr_setclock
 * (condition variables time out on CLOCK_REALTIME), no pthread_getcpuclockid, and names only the calling thread
 * (pthread_setname_np(name)). These wrappers are the Linux calls on Linux and portable equivalents on macOS. Built
 * with -DXRC_POSIX_COMPAT, Linux uses the portable ones too: the way to run them where there is no Mac.
 *   xrc_thread_name(name)                 the calling thread's name (debuggers, top -H)
 *   xrc_cond_init_mono(cv)                a condition variable for xrc_cond_wait_mono
 *   xrc_cond_wait_mono(cv, m, until_ns)   waits until a CLOCK_MONOTONIC time (ns): 0 when that time passed
 * (Windows has its own implementations of all this in each file -- but the two condition variable ones, for xrc_thread.c
 * built with -DXRC_PTHREAD_LOCKS: winpthreads' timed waits take a CLOCK_REALTIME time, as macOS's do. Unnamed semaphores
 * and per-thread timers, which macOS lacks too, are used only by the Linux sampling profiler in xrc_rt.c, which macOS
 * builds leave out.) */
#ifndef XRC_POSIX_H
#define XRC_POSIX_H
#ifdef _WIN32
#include <pthread.h> /* (winpthreads) */
void xrc_win_thread_desc(const char *name); /* (xrc_prof.c: SetThreadDescription -- what Windows tools and the profiler see) */
static inline void xrc_thread_name(const char *name) { pthread_setname_np(pthread_self(), name); xrc_win_thread_desc(name); }
#ifdef XRC_PTHREAD_LOCKS
#include <errno.h>
#include <time.h>
#endif
#else
#include <errno.h>
#include <pthread.h>
#include <time.h>
#if defined(__APPLE__) && !defined(XRC_POSIX_COMPAT)
#define XRC_POSIX_COMPAT 1
#endif

#ifndef __APPLE__
int pthread_setname_np(pthread_t thread, const char *name); /* (glibc declares it only with _GNU_SOURCE) */
#endif
static inline void xrc_thread_name(const char *name) {
#ifdef __APPLE__
	pthread_setname_np(name);
#else
	pthread_setname_np(pthread_self(), name);
#endif
}
#endif

#if !defined(_WIN32) || defined(XRC_PTHREAD_LOCKS)
static inline unsigned long long xrc_mono_ns(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec;
}

static inline void xrc_cond_init_mono(pthread_cond_t *cv) {
#if defined(XRC_POSIX_COMPAT) || defined(_WIN32)
	pthread_cond_init(cv, 0); /* (its timeouts are CLOCK_REALTIME ones: xrc_cond_wait_mono converts) */
#else
	pthread_condattr_t ca;
	pthread_condattr_init(&ca);
	pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
	pthread_cond_init(cv, &ca);
	pthread_condattr_destroy(&ca);
#endif
}

static inline int xrc_cond_wait_mono(pthread_cond_t *cv, pthread_mutex_t *m, unsigned long long until_ns) {
	struct timespec ts;
#if defined(__APPLE__)
	/* (macOS / iOS: a wait for a length of time, whatever the wall clock does -- 2026-12-24: through CLOCK_REALTIME, as
	 * below, a clock set back an hour during a 1 ms wait made that wait an hour long) */
	unsigned long long now = xrc_mono_ns(), left;
	if (until_ns <= now) return 0;
	left = until_ns - now;
	ts.tv_sec = (time_t)(left / 1000000000ull);
	ts.tv_nsec = (long)(left % 1000000000ull);
	return pthread_cond_timedwait_relative_np(cv, m, &ts) != ETIMEDOUT;
#elif defined(XRC_POSIX_COMPAT) || defined(_WIN32)
	/* (the monotonic deadline as a real-time one: what is left of it from now -- a real-time clock set meanwhile
	 * only moves this one wait) */
	unsigned long long now = xrc_mono_ns(), left, r;
	if (until_ns <= now) return 0;
	left = until_ns - now;
	clock_gettime(CLOCK_REALTIME, &ts);
	r = (unsigned long long)ts.tv_nsec + left % 1000000000ull;
	ts.tv_sec += (time_t)(left / 1000000000ull + r / 1000000000ull);
	ts.tv_nsec = (long)(r % 1000000000ull);
#else
	ts.tv_sec = (time_t)(until_ns / 1000000000ull);
	ts.tv_nsec = (long)(until_ns % 1000000000ull);
#endif
#ifndef __APPLE__
	return pthread_cond_timedwait(cv, m, &ts) != ETIMEDOUT;
#endif
}

#endif
#endif
