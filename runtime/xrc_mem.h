/* xrc_mem.h -- inline memory compare / copy for the runtime's hot paths (the D3D9 HLE and its Vulkan backend: state
 * compares, constant blocks, cache keys).
 *
 * On Windows the C library is msvcrt.dll: its memcmp compares a byte at a time, and every memcpy / memcmp of a size
 * the compiler does not know is a call into it -- ~5% of the main thread's work in battle (the D3D proxy's constant
 * compares, ~7000 a frame, alone ~2%). These are inline, 32 / 16 bytes a step (AVX2 / SSE2), for the sizes they see
 * (16 bytes to a few KB); elsewhere (no SSE2: ARM) they are the C library's, which is fast there.
 *
 *   xrc_memeq(a, b, n)   1 when the n bytes are equal (memcmp(a, b, n) == 0; no order)
 *   xrc_memcpy(d, s, n)  memcpy (no overlap); n of 4 KB and more: the C library's (its large copies are fine) */
#ifndef XRC_MEM_H
#define XRC_MEM_H
#include <stddef.h>
#include <string.h>
#if defined(__SSE2__) && !defined(XRC_MEM_LIBC)
#include <immintrin.h>

static inline __attribute__((always_inline)) int xrc_memeq(const void *a_, const void *b_, size_t n) {
	const unsigned char *a = (const unsigned char *)a_, *b = (const unsigned char *)b_;
	if (n >= 16) {
		size_t i = 0;
#ifdef __AVX2__
		for (; i + 32 <= n; i += 32) {
			__m256i x = _mm256_xor_si256(_mm256_loadu_si256((const __m256i *)(a + i)), _mm256_loadu_si256((const __m256i *)(b + i)));
			if (!_mm256_testz_si256(x, x)) return 0;
		}
#endif
		for (; i + 16 <= n; i += 16)
			if (_mm_movemask_epi8(_mm_cmpeq_epi8(_mm_loadu_si128((const __m128i *)(a + i)), _mm_loadu_si128((const __m128i *)(b + i)))) != 0xffff) return 0;
		if (i < n) /* (the last 16 bytes, overlapping) */
			return _mm_movemask_epi8(_mm_cmpeq_epi8(_mm_loadu_si128((const __m128i *)(a + n - 16)), _mm_loadu_si128((const __m128i *)(b + n - 16)))) == 0xffff;
		return 1;
	}
	if (n >= 8) {
		unsigned long long x, y, z, w;
		memcpy(&x, a, 8); memcpy(&y, b, 8); memcpy(&z, a + n - 8, 8); memcpy(&w, b + n - 8, 8);
		return ((x ^ y) | (z ^ w)) == 0;
	}
	if (n >= 4) {
		unsigned x, y, z, w;
		memcpy(&x, a, 4); memcpy(&y, b, 4); memcpy(&z, a + n - 4, 4); memcpy(&w, b + n - 4, 4);
		return ((x ^ y) | (z ^ w)) == 0;
	}
	{
		size_t i;
		for (i = 0; i < n; i++) if (a[i] != b[i]) return 0;
		return 1;
	}
}

static inline __attribute__((always_inline)) void xrc_memcpy(void *d_, const void *s_, size_t n) {
	unsigned char *d = (unsigned char *)d_;
	const unsigned char *s = (const unsigned char *)s_;
	if (n >= 4096) { memcpy(d, s, n); return; }
	if (n >= 16) {
		size_t i = 0;
#ifdef __AVX2__
		for (; i + 32 <= n; i += 32) _mm256_storeu_si256((__m256i *)(d + i), _mm256_loadu_si256((const __m256i *)(s + i)));
#endif
		for (; i + 16 <= n; i += 16) _mm_storeu_si128((__m128i *)(d + i), _mm_loadu_si128((const __m128i *)(s + i)));
		if (i < n) _mm_storeu_si128((__m128i *)(d + n - 16), _mm_loadu_si128((const __m128i *)(s + n - 16))); /* (overlapping) */
		return;
	}
	if (n >= 8) {
		unsigned long long x, y;
		memcpy(&x, s, 8); memcpy(&y, s + n - 8, 8); memcpy(d, &x, 8); memcpy(d + n - 8, &y, 8);
		return;
	}
	if (n >= 4) {
		unsigned x, y;
		memcpy(&x, s, 4); memcpy(&y, s + n - 4, 4); memcpy(d, &x, 4); memcpy(d + n - 4, &y, 4);
		return;
	}
	while (n--) *d++ = *s++;
}
#elif defined(__wasm_simd128__) && !defined(XRC_MEM_LIBC)
/* the browser: Emscripten's memcmp (musl's) compares a byte at a time -- 1.6% of the game thread in the Archylte Steppe
 * field (Brave, 2026-12-22: the D3D proxy's constant compares, wg_d3d9.c's constant blocks); 16 bytes a step here */
#include <wasm_simd128.h>
static inline __attribute__((always_inline)) int xrc_memeq(const void *a_, const void *b_, size_t n) {
	const unsigned char *a = (const unsigned char *)a_, *b = (const unsigned char *)b_;
	if (n >= 16) {
		size_t i = 0;
		v128_t d = wasm_i64x2_const(0, 0);
		for (; i + 64 <= n; i += 64) {
			d = wasm_v128_or(d, wasm_v128_xor(wasm_v128_load(a + i), wasm_v128_load(b + i)));
			d = wasm_v128_or(d, wasm_v128_xor(wasm_v128_load(a + i + 16), wasm_v128_load(b + i + 16)));
			d = wasm_v128_or(d, wasm_v128_xor(wasm_v128_load(a + i + 32), wasm_v128_load(b + i + 32)));
			d = wasm_v128_or(d, wasm_v128_xor(wasm_v128_load(a + i + 48), wasm_v128_load(b + i + 48)));
			if (wasm_v128_any_true(d)) return 0;
		}
		for (; i + 16 <= n; i += 16) d = wasm_v128_or(d, wasm_v128_xor(wasm_v128_load(a + i), wasm_v128_load(b + i)));
		if (i < n) d = wasm_v128_or(d, wasm_v128_xor(wasm_v128_load(a + n - 16), wasm_v128_load(b + n - 16))); /* (the last 16, overlapping) */
		return !wasm_v128_any_true(d);
	}
	if (n >= 8) {
		unsigned long long x, y, z, w;
		memcpy(&x, a, 8); memcpy(&y, b, 8); memcpy(&z, a + n - 8, 8); memcpy(&w, b + n - 8, 8);
		return ((x ^ y) | (z ^ w)) == 0;
	}
	if (n >= 4) {
		unsigned x, y, z, w;
		memcpy(&x, a, 4); memcpy(&y, b, 4); memcpy(&z, a + n - 4, 4); memcpy(&w, b + n - 4, 4);
		return ((x ^ y) | (z ^ w)) == 0;
	}
	{
		size_t i;
		for (i = 0; i < n; i++) if (a[i] != b[i]) return 0;
		return 1;
	}
}
static inline void xrc_memcpy(void *d, const void *s, size_t n) { memcpy(d, s, n); }
#else
static inline int xrc_memeq(const void *a, const void *b, size_t n) { return memcmp(a, b, n) == 0; }
static inline void xrc_memcpy(void *d, const void *s, size_t n) { memcpy(d, s, n); }
#endif
#endif
