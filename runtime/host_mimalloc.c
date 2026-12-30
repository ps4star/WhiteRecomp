/* host_mimalloc.c: mimalloc (src/runtime/mimalloc, v3.7.2, MIT), the whole library as one unit (its src/static.c) --
 * the allocator of the runtime's own malloc / free (xrc_alloc.h). Release build: no assertions, no statistics; not
 * overriding the C library's malloc (MI_MALLOC_OVERRIDE unset: only our objects call it, xrc_alloc.h).
 *
 * Windows, the fixed guest base (xrc.h XRC_FIXED_BASE 0x7fff0000): mimalloc reserves its arenas where Windows puts
 * them (bottom-up) until it has the randomness for its own hints (2 TiB and up) -- a first arena could land on the
 * guest's 4 GB, which reserve_guest (xrc_rt.c) must then have. So that window is held (reserved, no access) from
 * before anything allocates (a constructor of the first priority) and let go by reserve_guest just before it takes it
 * (xrc_guest_unhold). */
#include "xrc_alloc.h"
#ifdef XRC_MIMALLOC
#ifndef MI_BUILD_RELEASE
#define MI_BUILD_RELEASE 1
#endif
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
#include "mimalloc/src/static.c"
#pragma clang diagnostic pop
#endif

#ifdef XRC_MIMALLOC
/* no memory left: said once in the player's log -- what fails next (a NULL most callers cannot do without) is then
 * explained (2026-12-24) */
#include <errno.h>
#include "xrc_rt.h"
static void mi_said(int err, void *arg) {
	static int said;
	(void)arg;
	if (err == ENOMEM && !__atomic_exchange_n(&said, 1, __ATOMIC_ACQ_REL)) { xrc_log("xrc: the system has no memory left for the game: what follows may fail\n"); xrc_log_flush(); }
}
__attribute__((constructor)) static void mi_say(void) { mi_register_error(mi_said, 0); }
#endif

#include "xrc.h"
#if defined(_WIN32) && defined(XRC_FIXED_BASE)
#include <windows.h>
static void *guest_hold;
__attribute__((constructor(101))) static void guest_hold_take(void) {
	guest_hold = VirtualAlloc((void *)(unsigned long long)(XRC_FIXED_BASE), (SIZE_T)0x100000000ull, MEM_RESERVE, PAGE_NOACCESS);
}
void xrc_guest_unhold(void) {
	if (guest_hold) { VirtualFree(guest_hold, 0, MEM_RELEASE); guest_hold = 0; }
}
#else
void xrc_guest_unhold(void) {}
#endif
