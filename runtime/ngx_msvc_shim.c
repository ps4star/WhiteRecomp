/* ngx_msvc_shim.c -- what NVIDIA's NGX static library (nvsdk_ngx_s.lib, the DLSS SDK's: compiled by MSVC with /MT)
 * takes from the MSVC runtime, for a MinGW (clang) link: the game is not an MSVC program, so these few come from here.
 * Linked only into a DLSS build (the launcher's Build with DLSS on: vk_dlss.c). 2026-11-29.
 *   - the buffer-overrun check (/GS): __security_cookie, __security_check_cookie, __GSHandlerCheck(_EH)
 *   - thread-safe local statics ("magic statics"): _Init_thread_header / _footer / _epoch, as the C++ standard's
 *     semantics (vcruntime's protocol: the guard 0 = not yet, -1 = being initialised, else the epoch it finished in)
 *   - the UCRT's printf family entry points, onto the C library's
 *   - operator new / delete (msvcrt.dll has them, the UCRT not)
 *   - std::_Xlength_error / std::_Xbad_alloc (the STL's throws): no C++ exceptions across this boundary -- abort
 * Windows only. */
#if defined(_WIN32) && defined(XRC_DLSS) /* (only a DLSS build: MinGW's CRT has its own /GS cookie) */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <stdint.h>
#include <limits.h>
#include <wchar.h>

int _fltused = 0x9875;

/* Control Flow Guard: the library is built with /guard:cf, so before an indirect call it calls through
 * __guard_check_icall_fptr (the CRT's: a pointer to a do-nothing `ret`). MSYS2 UCRT64's GCC-built libmingwex
 * (mingw_cfguard_support.o) puts that `ret` in its .00cfg DATA section -- .rdata in the exe, not executable: DLSS
 * crashed at its first call with an execute fault inside the game's image (12-13 report, any DLSS version). LLVM-MinGW's
 * is in .text, and both define the symbol (ours would be a duplicate there), so at start-up the page under the target is
 * made executable when it is not (a no-op with LLVM-MinGW). Tested: a GCC-CRT link faulted c0000005 before, runs now. */
extern void (*const __guard_check_icall_fptr)(void *);
__attribute__((constructor)) static void ngx_guard_fix(void) {
	MEMORY_BASIC_INFORMATION mi;
	void *t = (void *)__guard_check_icall_fptr;
	DWORD old;
	if (!t || VirtualQuery(t, &mi, sizeof mi) != sizeof mi) return;
	if (mi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) return;
	VirtualProtect(t, 1, PAGE_EXECUTE_READ, &old);
}

/* /GS: a fixed cookie (no protection gained or lost: the library checks it against itself) */
uintptr_t __security_cookie = (uintptr_t)0x00002B992DDFA232ull;
void __security_check_cookie(uintptr_t c) {
	if (c != __security_cookie) { fputs("xrc: NGX: stack cookie mismatch\n", stderr); abort(); }
}
/* the frame handlers MSVC names for functions with a cookie: nothing to do but go on searching (no MSVC C++
 * exceptions are caught across into this program) */
EXCEPTION_DISPOSITION __GSHandlerCheck(PEXCEPTION_RECORD r, void *frame, PCONTEXT c, void *dc) {
	(void)r; (void)frame; (void)c; (void)dc;
	return ExceptionContinueSearch;
}
EXCEPTION_DISPOSITION __GSHandlerCheck_EH(PEXCEPTION_RECORD r, void *frame, PCONTEXT c, void *dc) {
	(void)r; (void)frame; (void)c; (void)dc;
	return ExceptionContinueSearch;
}

/* magic statics: `if (guard > _Init_thread_epoch) { _Init_thread_header(&guard); if (guard == -1) { init; _Init_thread_footer(&guard); } }` */
__thread int _Init_thread_epoch = INT_MIN;
static int ngx_global_epoch = INT_MIN;
static SRWLOCK ngx_once_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE ngx_once_cv = CONDITION_VARIABLE_INIT;
void _Init_thread_header(int *once) {
	AcquireSRWLockExclusive(&ngx_once_lock);
	if (*once == 0) *once = -1;
	else {
		while (*once == -1) {
			SleepConditionVariableSRW(&ngx_once_cv, &ngx_once_lock, INFINITE, 0);
			if (*once == 0) { *once = -1; ReleaseSRWLockExclusive(&ngx_once_lock); return; }
		}
		_Init_thread_epoch = ngx_global_epoch;
	}
	ReleaseSRWLockExclusive(&ngx_once_lock);
}
void _Init_thread_footer(int *once) {
	AcquireSRWLockExclusive(&ngx_once_lock);
	++ngx_global_epoch;
	*once = ngx_global_epoch;
	_Init_thread_epoch = ngx_global_epoch;
	ReleaseSRWLockExclusive(&ngx_once_lock);
	WakeAllConditionVariable(&ngx_once_cv);
}
void _Init_thread_abort(int *once) {
	AcquireSRWLockExclusive(&ngx_once_lock);
	*once = 0;
	ReleaseSRWLockExclusive(&ngx_once_lock);
	WakeAllConditionVariable(&ngx_once_cv);
}

#ifndef _UCRT /* (the UCRT has it) */
void _invalid_parameter_noinfo_noreturn(void) { fputs("xrc: NGX: invalid parameter\n", stderr); abort(); }
#endif
/* operator new / delete (their MSVC names; msvcrt.dll has them, the UCRT not): malloc / free -- new never returns null */
void *ngx_new(unsigned long long n) __asm__("??2@YAPEAX_K@Z");
void *ngx_new(unsigned long long n) { void *p = malloc(n ? n : 1); if (!p) { fputs("xrc: NGX: out of memory\n", stderr); abort(); } return p; }
void *ngx_newa(unsigned long long n) __asm__("??_U@YAPEAX_K@Z");
void *ngx_newa(unsigned long long n) { return ngx_new(n); }
void ngx_del(void *p) __asm__("??3@YAXPEAX@Z");
void ngx_del(void *p) { free(p); }
void ngx_dels(void *p, unsigned long long n) __asm__("??3@YAXPEAX_K@Z");
void ngx_dels(void *p, unsigned long long n) { (void)n; free(p); }
void ngx_dela(void *p) __asm__("??_V@YAXPEAX@Z");
void ngx_dela(void *p) { free(p); }
/* std::_Xlength_error(const char *), std::_Xbad_alloc() (their MSVC names) */
void ngx_xlength(const char *m) __asm__("?_Xlength_error@std@@YAXPEBD@Z");
void ngx_xlength(const char *m) { fprintf(stderr, "xrc: NGX: %s\n", m ? m : "length error"); abort(); }
void ngx_xbadalloc(void) __asm__("?_Xbad_alloc@std@@YAXXZ");
void ngx_xbadalloc(void) { fputs("xrc: NGX: out of memory\n", stderr); abort(); }

/* (with the UCRT -- MSYS2 UCRT64 and other UCRT toolchains -- these are the C library's own: not defined here) */
#ifndef _UCRT
/* the UCRT's printf entry points (options: the legacy-behaviour bits -- ignored), locale ignored */
int __stdio_common_vsprintf_s(unsigned long long o, char *b, size_t n, const char *f, void *loc, va_list a) {
	int r;
	(void)o; (void)loc;
	if (!b || !n) return -1;
	r = vsnprintf(b, n, f, a);
	if (r < 0 || (size_t)r >= n) { b[0] = 0; return -1; }
	return r;
}
int __stdio_common_vswprintf_s(unsigned long long o, wchar_t *b, size_t n, const wchar_t *f, void *loc, va_list a) {
	int r;
	(void)o; (void)loc;
	if (!b || !n) return -1;
	r = _vsnwprintf(b, n, f, a);
	if (r < 0 || (size_t)r >= n) { b[0] = 0; return -1; }
	return r;
}
int __stdio_common_vfprintf(unsigned long long o, FILE *s, const char *f, void *loc, va_list a) { (void)o; (void)loc; return vfprintf(s, f, a); }
int __stdio_common_vfprintf_s(unsigned long long o, FILE *s, const char *f, void *loc, va_list a) { (void)o; (void)loc; return vfprintf(s, f, a); }
#endif
#endif
