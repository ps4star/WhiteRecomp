/* ffx_compat.h (WhiteRecomp): what the FidelityFX SDK v1.1.4 sources take from MSVC/Windows, for clang on Linux/Android */
#pragma once
#include <stdint.h>
#include <string.h>
#include <wchar.h>
#ifdef __cplusplus
#include <cstdlib>
#include <new>
#include <cstdio>
#include <cwchar>
#include <cmath>
#include <locale>
#include <codecvt>
#include <string>
#endif
#ifndef _countof
#define _countof(a) (sizeof(a) / sizeof((a)[0]))
#endif
#ifdef __cplusplus
/* MSVC's "secure" string functions (truncating copies here) */
template <size_t N> static inline int wcscpy_s(wchar_t (&d)[N], const wchar_t *s) { wcsncpy(d, s, N - 1); d[N - 1] = 0; return 0; }
static inline int wcscpy_s(wchar_t *d, size_t n, const wchar_t *s) { if (!n) return 22; wcsncpy(d, s, n - 1); d[n - 1] = 0; return 0; }
template <size_t N> static inline int strcpy_s(char (&d)[N], const char *s) { strncpy(d, s, N - 1); d[N - 1] = 0; return 0; }
static inline int strcpy_s(char *d, size_t n, const char *s) { if (!n) return 22; strncpy(d, s, n - 1); d[n - 1] = 0; return 0; }
template <size_t N> static inline int wcscat_s(wchar_t (&d)[N], const wchar_t *s) { wcsncat(d, s, N - 1 - wcslen(d)); return 0; }
static inline int wcscat_s(wchar_t *d, size_t n, const wchar_t *s) { wcsncat(d, s, n - 1 - wcslen(d)); return 0; }
template <size_t N> static inline int strcat_s(char (&d)[N], const char *s) { strncat(d, s, N - 1 - strlen(d)); return 0; }
#define swprintf_s swprintf
#define sprintf_s snprintf
#define _snprintf snprintf
#define _wcsicmp wcscasecmp
#define _stricmp strcasecmp
#define strncpy_s(d, n, s, c) (strncpy((d), (s), (n) - 1), (d)[(n) - 1] = 0, 0)
#define wcsncpy_s(d, n, s, c) (wcsncpy((d), (s), (n) - 1), (d)[(n) - 1] = 0, 0)
#include <strings.h>
#endif
#ifndef FFX_UNUSED
#define FFX_UNUSED(x) ((void)(x))
#endif
