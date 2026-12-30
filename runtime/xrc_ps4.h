/* xrc_ps4.h - the PS4 build's corrections to the OpenOrbis headers (tools/xrc_build.sh ps4: force-included into every
 * unit, -include xrc_ps4.h). OpenOrbis' libc headers are musl's, partly converted to the FreeBSD values of the PS4's
 * kernel (libkernel: mmap, clock_gettime, pthreads, open -- the system's own calls); these two were not:
 *   - CLOCK_MONOTONIC: musl's 1 is FreeBSD's CLOCK_VIRTUAL (the process's user time); the monotonic clock is 4
 *   - struct sigaction: the macro sa_sigaction names a member the union calls __sa_sigaction */
#ifndef XRC_PS4_H
#define XRC_PS4_H
#include <time.h>
#include <signal.h>
#undef CLOCK_MONOTONIC
#define CLOCK_MONOTONIC 4
#undef sa_sigaction
#define sa_sigaction __sa_handler.__sa_sigaction
/* the console's writable folder for the player's ff13.cfg, the log, saves (xrc_rt.c xrc_ps4_base) */
#define XRC_PS4_DATA "/data/WhiteRecomp"
#endif
