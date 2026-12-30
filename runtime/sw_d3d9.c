/* sw_d3d9.c -- a software renderer for the D3D9 HLE (hle_d3d9.c's D3Backend), for the targets without Vulkan: the PS4
 * (OpenOrbis homebrew: the picture flipped to VideoOut, xrc_ps4.c) and the browser (WebAssembly: the picture put on a
 * canvas, xrc_wasm.c); on Linux for testing (linux_x64_sw: no window, XRC_SW_SHOT frames written as PNG).
 *
 * Everything on the CPU, from the HLE's state as the Vulkan backend (vk_d3d9.c) draws it:
 *   - images: each texture / surface the game renders into or samples has host copies of its levels (Obj.host: SwImg),
 *     8-bit formats as A8R8G8B8 words, the rest as 4 floats, depth as floats + a stencil byte. A texture's level is
 *     decoded from guest memory when first sampled and again after a lock (D3Backend.locked); a level rendered into is
 *     the host copy only, written back to guest memory where the game reads it (GetRenderTargetData).
 *   - shaders: vs_3_0 / ps_3_0 bytecode decoded once (the subset vk_sm3.c translates: arithmetic, texld/texldp/texldb/
 *     texldl/texldd, texkill, if/ifc/else/endif, rep/endrep, break/breakc, dsx/dsy) and interpreted 4 lanes at a time:
 *     4 vertices, or a pixel quad (2x2: its derivatives and texture levels from the lanes' differences).
 *   - draws: vertices fetched by the declaration, the vertex shader run once per vertex used, triangles clipped (near and
 *     far planes), culled, rasterized at D3D9's pixel centres (integer coordinates; top-left rule), the pixel shader run
 *     per quad, then alpha test, depth / stencil, blending, colour write masks into up to 4 targets. Large draws are
 *     split by rows over worker threads (XRC_SW_THREADS, default the cores - 1, at most 8).
 *   - lines are drawn 1 pixel wide; points not at all.
 * Not done: multisampling (one sample), anisotropic filtering (linear), fixed-function draws (FF13 has none). */
#ifdef XRC_SWR
#include "hle_d3d9.h"
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

#ifndef FOURCC
#define FOURCC(a, b, c, d) ((u32)(a) | (u32)(b) << 8 | (u32)(c) << 16 | (u32)(d) << 24)
#endif
#include <unistd.h>
#include "xrc_env.h"
#ifndef XRC_PS4
#include "xrc_posix.h"
#include "xrc_theme.h"
#define sw_thread_name(n) xrc_thread_name(n)
#else
#define sw_thread_name(n) ((void)0)
#endif
#define SWLOG(...) xrc_log(__VA_ARGS__)
static int sw_ncpu(void) {
#ifdef XRC_PS4
	return 7; /* (the game's 6 cores and a half of the 7th: sysconf says 1) */
#else
	long n = sysconf(_SC_NPROCESSORS_ONLN);
	return n > 0 ? (int)n : 4;
#endif
}
/* the vertices a primitive count needs: 1 points 2 lines 3 line strip 4 triangles 5 strip 6 fan */
static u32 vcount_sw(u32 type, u32 n) { switch (type) { case 1: return n; case 2: return 2 * n; case 3: return n + 1; case 4: return 3 * n; case 5: case 6: return n + 2; } return 0; }

static inline float sw_f32(u32 v) { float f; memcpy(&f, &v, 4); return f; }
static inline float clamp01(float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; }
static inline float half_to_float(u16 h) {
	u32 s = (u32)(h >> 15) << 31, e = (h >> 10) & 31, m = h & 1023, v;
	if (e == 0) {
		if (!m) v = s;
		else { e = 113; while (!(m & 1024)) { m <<= 1; e--; } m &= 1023; v = s | e << 23 | m << 13; }
	} else if (e == 31) v = s | 0x7f800000u | m << 13;
	else v = s | (e + 112) << 23 | m << 13;
	return sw_f32(v);
}
static inline u16 float_to_half(float f) {
	u32 x, s, e, m;
	memcpy(&x, &f, 4);
	s = (x >> 16) & 0x8000u; e = (x >> 23) & 255; m = x & 0x7fffffu;
	if (e == 255) return (u16)(s | 0x7c00u | (m ? 0x200u : 0));
	if (e > 142) return (u16)(s | 0x7c00u);
	if (e < 113) { if (e < 103) return (u16)s; m |= 0x800000u; return (u16)(s | (m >> (126 - e))); }
	return (u16)(s | (e - 112) << 10 | (m >> 13));
}

/* ============================================================================================ images */
enum { ST_U32 = 1, ST_F4 = 2, ST_DEPTH = 3 };
typedef struct {
	void *px;            /* ST_U32: u32 A8R8G8B8; ST_F4: float[4] RGBA; ST_DEPTH: float */
	u8 *stencil;         /* ST_DEPTH */
	u32 w, h, d;
	u8 valid;            /* the host copy holds the level (decoded, cleared or rendered) */
	u8 rendered;         /* rendered into since its last decode: newer than guest memory */
} SwLevel;
typedef struct {
	u32 fmt, st, kind;   /* storage ST_*; Obj kind */
	u32 w, h, d, levels, faces;
	int noalpha;         /* D3D's format has no alpha: reads 1 */
	int rt;              /* made as a render target / depth surface: never decoded from guest memory */
	SwLevel lv[6][MAXLEVELS];
} SwImg;

static int fmt_is_depth(u32 f) { return f == 75 || f == 73 || f == 77 || f == 71 || f == 79 || f == 80 || f == 82 || f == 83 || f == FOURCC('I', 'N', 'T', 'Z') || f == FOURCC('D', 'F', '2', '4') || f == FOURCC('D', 'F', '1', '6'); }
static u32 fmt_storage(u32 f) {
	if (fmt_is_depth(f)) return ST_DEPTH;
	switch (f) {
	case 36: case 34: case 111: case 112: case 113: case 114: case 115: case 116: case 31: case 35: return ST_F4;
	default: return ST_U32;
	}
}
static int fmt_noalpha(u32 f) { switch (f) { case 22: case 23: case 24: case 33: case 34: case 50: case 111: case 112: case 114: case 115: return 1; } return 0; }

static SwImg *img_of(Obj *o) {
	SwImg *im = (SwImg *)o->host;
	if (im) return im;
	if (!(o->kind == K_TEX || o->kind == K_CUBE || o->kind == K_VTEX || o->kind == K_SURF)) return 0;
	im = (SwImg *)calloc(1, sizeof *im);
	im->fmt = o->fmt; im->st = fmt_storage(o->fmt); im->kind = o->kind;
	im->w = o->w ? o->w : 1; im->h = o->h ? o->h : 1; im->d = o->kind == K_VTEX && o->d ? o->d : 1;
	im->levels = o->kind == K_SURF ? 1 : (o->levels ? o->levels : 1);
	if (im->levels > MAXLEVELS) im->levels = MAXLEVELS;
	im->faces = o->kind == K_CUBE ? 6 : 1;
	im->noalpha = fmt_noalpha(o->fmt);
	im->rt = (o->usage & 3) != 0 || im->st == ST_DEPTH || (o->kind == K_SURF && o->pool == 0 && !o->parent);
	o->host = im;
	o->host_owned = 1;
	return im;
}
static size_t st_bytes(u32 st) { return st == ST_F4 ? 16 : 4; }
/* an image level's pixels, zeroed: the PS4's big ones in direct memory (its libc heap ran out at Chapter 1's opening
 * battle, 2026-12-04: "out of memory for a 2048x2048 image") */
#ifdef XRC_PS4
void *xrc_ps4_big_alloc(size_t n);
int xrc_ps4_big_free(void *p);
static void *px_alloc(size_t n) { void *p = n >= (1u << 20) ? xrc_ps4_big_alloc(n) : 0; return p ? p : calloc(n, 1); }
static void px_free(void *p) { if (p && !xrc_ps4_big_free(p)) free(p); }
#else
static void *px_alloc(size_t n) { return calloc(n, 1); }
static void px_free(void *p) { free(p); }
#endif
static SwLevel *level_alloc(SwImg *im, u32 face, u32 l) {
	SwLevel *L = &im->lv[face][l];
	if (!L->px) {
		L->w = dim(im->w, l); L->h = dim(im->h, l); L->d = im->kind == K_VTEX ? dim(im->d, l) : 1;
		L->px = px_alloc((size_t)L->w * L->h * L->d * st_bytes(im->st));
		if (im->st == ST_DEPTH) { L->stencil = (u8 *)calloc((size_t)L->w * L->h, 1); { size_t k, n = (size_t)L->w * L->h; float *z = (float *)L->px; for (k = 0; k < n; k++) z[k] = 1.0f; } }
		if (!L->px) xrc_fatal(0, "sw: out of memory for a %ux%u image", L->w, L->h);
	}
	return L;
}
static void img_free(SwImg *im) {
	u32 f, l;
	for (f = 0; f < 6; f++) for (l = 0; l < MAXLEVELS; l++) { px_free(im->lv[f][l].px); free(im->lv[f][l].stencil); }
	free(im);
}

/* ---- decoding guest texels (D3D formats) into the host copy */
static inline u32 c565(u32 c) { u32 r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31; return 0xff000000u | ((r << 3 | r >> 2) << 16) | ((g << 2 | g >> 4) << 8) | (b << 3 | b >> 2); }
static void dxt_colors(const u8 *p, u32 col[4], int dxt1) {
	u32 c0 = p[0] | p[1] << 8, c1 = p[2] | p[3] << 8, a = c565(c0), b = c565(c1), k;
	col[0] = a; col[1] = b;
	if (!dxt1 || c0 > c1) {
		u32 r = 0, s;
		for (k = 0; k < 3; k++) { s = 16 - 8 * k; r |= ((((a >> s) & 255) * 2 + ((b >> s) & 255)) / 3) << s; }
		col[2] = 0xff000000u | r; r = 0;
		for (k = 0; k < 3; k++) { s = 16 - 8 * k; r |= ((((a >> s) & 255) + ((b >> s) & 255) * 2) / 3) << s; }
		col[3] = 0xff000000u | r;
	} else {
		u32 r = 0, s;
		for (k = 0; k < 3; k++) { s = 16 - 8 * k; r |= ((((a >> s) & 255) + ((b >> s) & 255)) / 2) << s; }
		col[2] = 0xff000000u | r; col[3] = 0;
	}
}
static void bc4_vals(const u8 *p, u8 v[8]) {
	u32 a0 = p[0], a1 = p[1], k;
	v[0] = (u8)a0; v[1] = (u8)a1;
	if (a0 > a1) for (k = 1; k < 7; k++) v[k + 1] = (u8)(((7 - k) * a0 + k * a1) / 7);
	else { for (k = 1; k < 5; k++) v[k + 1] = (u8)(((5 - k) * a0 + k * a1) / 5); v[6] = 0; v[7] = 255; }
}
static void decode_dxt(u32 fmt, const u8 *src, u32 pitch, u32 w, u32 h, u32 *dst) {
	u32 bx, by, x, y, bw = (w + 3) / 4, bh = (h + 3) / 4, bs = fmt == FOURCC('D', 'X', 'T', '1') ? 8 : 16;
	for (by = 0; by < bh; by++) for (bx = 0; bx < bw; bx++) {
		const u8 *b = src + (size_t)by * pitch + (size_t)bx * bs;
		u32 col[4], texel[16];
		if (fmt == FOURCC('A', 'T', 'I', '2')) { /* BC5: x from the first block, y from the second (D3D: G, R?) -- as two BC4 */
			u8 vx[8], vy[8];
			u64 ix = 0, iy = 0;
			bc4_vals(b, vx); bc4_vals(b + 8, vy);
			memcpy(&ix, b + 2, 6); memcpy(&iy, b + 10, 6);
			for (x = 0; x < 16; x++) texel[x] = 0xff000000u | (u32)vx[(ix >> (3 * x)) & 7] << 16 | (u32)vy[(iy >> (3 * x)) & 7] << 8;
		} else {
			const u8 *cb = bs == 16 ? b + 8 : b;
			u32 idx = cb[4] | cb[5] << 8 | cb[6] << 16 | (u32)cb[7] << 24;
			dxt_colors(cb, col, bs == 8);
			for (x = 0; x < 16; x++) texel[x] = col[(idx >> (2 * x)) & 3];
			if (fmt == FOURCC('D', 'X', 'T', '2') || fmt == FOURCC('D', 'X', 'T', '3')) {
				for (x = 0; x < 16; x++) { u32 a = (b[x / 2] >> (4 * (x & 1))) & 15; texel[x] = (texel[x] & 0xffffffu) | (a * 17) << 24; }
			} else if (fmt == FOURCC('D', 'X', 'T', '4') || fmt == FOURCC('D', 'X', 'T', '5')) {
				u8 av[8];
				u64 ia = 0;
				bc4_vals(b, av);
				memcpy(&ia, b + 2, 6);
				for (x = 0; x < 16; x++) texel[x] = (texel[x] & 0xffffffu) | (u32)av[(ia >> (3 * x)) & 7] << 24;
			}
		}
		for (y = 0; y < 4; y++) for (x = 0; x < 4; x++) {
			u32 px = bx * 4 + x, py = by * 4 + y;
			if (px < w && py < h) dst[(size_t)py * w + px] = texel[y * 4 + x];
		}
	}
}
/* one texel of an 8-bit-stored format as A8R8G8B8 */
static inline u32 texel_u32(u32 f, const u8 *p) {
	u32 v;
	switch (f) {
	case 21: memcpy(&v, p, 4); return v;
	case 22: memcpy(&v, p, 4); return v | 0xff000000u;
	case 32: memcpy(&v, p, 4); return (v & 0xff00ff00u) | (v & 0xff) << 16 | ((v >> 16) & 0xff); /* A8B8G8R8 */
	case 33: memcpy(&v, p, 4); return 0xff000000u | (v & 0xff00u) | (v & 0xff) << 16 | ((v >> 16) & 0xff);
	case 23: return c565(p[0] | p[1] << 8);
	case 24: case 25: { u32 c = p[0] | p[1] << 8, r = (c >> 10) & 31, g = (c >> 5) & 31, b = c & 31; return (f == 24 || (c & 0x8000) ? 0xff000000u : 0) | (r << 3 | r >> 2) << 16 | (g << 3 | g >> 2) << 8 | (b << 3 | b >> 2); }
	case 26: { u32 c = p[0] | p[1] << 8; return ((c >> 12) & 15) * 17 << 24 | ((c >> 8) & 15) * 17 << 16 | ((c >> 4) & 15) * 17 << 8 | (c & 15) * 17; }
	case 28: return (u32)p[0] << 24; /* A8 */
	case 50: return 0xff000000u | p[0] * 0x010101u; /* L8 */
	case 51: return (u32)p[1] << 24 | p[0] * 0x010101u; /* A8L8 */
	default: return 0xffff00ffu; /* (unknown: magenta) */
	}
}
static inline void texel_f4(u32 f, const u8 *p, float o[4]) {
	switch (f) {
	case 111: { u16 h; memcpy(&h, p, 2); o[0] = half_to_float(h); o[1] = o[2] = o[3] = 1.0f; return; }
	case 112: { u16 h[2]; memcpy(h, p, 4); o[0] = half_to_float(h[0]); o[1] = half_to_float(h[1]); o[2] = o[3] = 1.0f; return; }
	case 113: { u16 h[4]; int k; memcpy(h, p, 8); for (k = 0; k < 4; k++) o[k] = half_to_float(h[k]); return; }
	case 114: memcpy(o, p, 4); o[1] = o[2] = o[3] = 1.0f; return;
	case 115: memcpy(o, p, 8); o[2] = o[3] = 1.0f; return;
	case 116: memcpy(o, p, 16); return;
	case 34: { u16 h[2]; memcpy(h, p, 4); o[0] = h[0] / 65535.0f; o[1] = h[1] / 65535.0f; o[2] = o[3] = 1.0f; return; }
	case 36: { u16 h[4]; int k; memcpy(h, p, 8); for (k = 0; k < 4; k++) o[k] = h[k] / 65535.0f; return; }
	case 31: { u32 v; memcpy(&v, p, 4); o[0] = (v & 1023) / 1023.0f; o[1] = ((v >> 10) & 1023) / 1023.0f; o[2] = ((v >> 20) & 1023) / 1023.0f; o[3] = (v >> 30) / 3.0f; return; }
	case 35: { u32 v; memcpy(&v, p, 4); o[2] = (v & 1023) / 1023.0f; o[1] = ((v >> 10) & 1023) / 1023.0f; o[0] = ((v >> 20) & 1023) / 1023.0f; o[3] = (v >> 30) / 3.0f; return; }
	default: o[0] = 1; o[1] = 0; o[2] = 1; o[3] = 1; return;
	}
}
/* the level's host copy from guest memory (a texture's level, a lockable surface) */
static void level_decode(Obj *o, SwImg *im, u32 face, u32 l) {
	SwLevel *L = level_alloc(im, face, l);
	u32 g, pitch, rows, z, y, x, fb = fmt_bytes(im->fmt), slice;
	if (o->kind == K_SURF) { if (o->parent) return; g = surf_bits(o, &pitch); }
	else { g = level_mem(o, face, l); pitch = pitch_of(im->fmt, L->w); }
	if (!g) return;
	rows = rows_of(im->fmt, L->h);
	slice = pitch * rows;
	for (z = 0; z < L->d; z++) {
		const u8 *s = xrc_mem + g + (size_t)z * slice;
		if (is_dxt(im->fmt)) { decode_dxt(im->fmt, s, pitch, L->w, L->h, (u32 *)L->px + (size_t)z * L->w * L->h); continue; }
		for (y = 0; y < L->h; y++) {
			const u8 *row = s + (size_t)y * pitch;
			if (im->st == ST_U32) {
				u32 *d = (u32 *)L->px + ((size_t)z * L->h + y) * L->w;
				if (im->fmt == 21) memcpy(d, row, (size_t)L->w * 4);
				else for (x = 0; x < L->w; x++) d[x] = texel_u32(im->fmt, row + (size_t)x * fb);
			} else if (im->st == ST_F4) {
				float *d = (float *)L->px + (((size_t)z * L->h + y) * L->w) * 4;
				for (x = 0; x < L->w; x++) texel_f4(im->fmt, row + (size_t)x * fb, d + 4 * x);
			} else { /* depth: D24S8 / D24X8 as 24-bit fractions, D16, D32F */
				float *d = (float *)L->px + (size_t)y * L->w;
				for (x = 0; x < L->w; x++) {
					u32 v = 0;
					if (fb >= 4) memcpy(&v, row + 4 * x, 4); else if (fb == 2) { u16 h; memcpy(&h, row + 2 * x, 2); v = h; }
					d[x] = im->fmt == 82 || im->fmt == 83 ? sw_f32(v) : fb == 2 ? v / 65535.0f : (v >> 8) / 16777215.0f;
					if (L->stencil) L->stencil[(size_t)y * L->w + x] = (u8)v;
				}
			}
		}
	}
}
/* the level as the game sees it: decoded when not yet / no longer valid (never a render target's: it is the host copy) */
static SwLevel *level_ready(Obj *o, SwImg *im, u32 face, u32 l) {
	SwLevel *L = level_alloc(im, face, l);
	if (!L->valid) {
		if (!im->rt) level_decode(o, im, face, l);
		L->valid = 1;
	}
	return L;
}
/* a level's host copy into guest memory in its D3D format (GetRenderTargetData's destination, a locked render target) */
static void level_encode(SwLevel *L, u32 fmt, u32 st, u32 g, u32 pitch) {
	u32 x, y, fb = fmt_bytes(fmt);
	if (!g || is_dxt(fmt)) return;
	for (y = 0; y < L->h; y++) {
		u8 *row = xrc_mem + g + (size_t)y * pitch;
		for (x = 0; x < L->w; x++) {
			u8 *p = row + (size_t)x * fb;
			float c[4];
			u32 v;
			if (st == ST_U32) {
				v = ((u32 *)L->px)[(size_t)y * L->w + x];
				c[0] = ((v >> 16) & 255) / 255.0f; c[1] = ((v >> 8) & 255) / 255.0f; c[2] = (v & 255) / 255.0f; c[3] = (v >> 24) / 255.0f;
			} else if (st == ST_F4) memcpy(c, (float *)L->px + ((size_t)y * L->w + x) * 4, 16);
			else { c[0] = c[1] = c[2] = c[3] = ((float *)L->px)[(size_t)y * L->w + x]; }
			switch (fmt) {
			case 21: case 22: v = (u32)(clamp01(c[3]) * 255.0f + 0.5f) << 24 | (u32)(clamp01(c[0]) * 255.0f + 0.5f) << 16 | (u32)(clamp01(c[1]) * 255.0f + 0.5f) << 8 | (u32)(clamp01(c[2]) * 255.0f + 0.5f); memcpy(p, &v, 4); break;
			case 32: case 33: v = (u32)(clamp01(c[3]) * 255.0f + 0.5f) << 24 | (u32)(clamp01(c[2]) * 255.0f + 0.5f) << 16 | (u32)(clamp01(c[1]) * 255.0f + 0.5f) << 8 | (u32)(clamp01(c[0]) * 255.0f + 0.5f); memcpy(p, &v, 4); break;
			case 23: { u16 h = (u16)((u32)(clamp01(c[0]) * 31.0f + 0.5f) << 11 | (u32)(clamp01(c[1]) * 63.0f + 0.5f) << 5 | (u32)(clamp01(c[2]) * 31.0f + 0.5f)); memcpy(p, &h, 2); break; }
			case 28: p[0] = (u8)(clamp01(c[3]) * 255.0f + 0.5f); break;
			case 50: p[0] = (u8)(clamp01(c[0]) * 255.0f + 0.5f); break;
			case 51: p[0] = (u8)(clamp01(c[0]) * 255.0f + 0.5f); p[1] = (u8)(clamp01(c[3]) * 255.0f + 0.5f); break;
			case 111: { u16 h = float_to_half(c[0]); memcpy(p, &h, 2); break; }
			case 112: { u16 h[2] = {float_to_half(c[0]), float_to_half(c[1])}; memcpy(p, h, 4); break; }
			case 113: { u16 h[4] = {float_to_half(c[0]), float_to_half(c[1]), float_to_half(c[2]), float_to_half(c[3])}; memcpy(p, h, 8); break; }
			case 114: memcpy(p, c, 4); break;
			case 115: memcpy(p, c, 8); break;
			case 116: memcpy(p, c, 16); break;
			case 34: { u16 h[2] = {(u16)(clamp01(c[0]) * 65535.0f + 0.5f), (u16)(clamp01(c[1]) * 65535.0f + 0.5f)}; memcpy(p, h, 4); break; }
			case 36: { u16 h[4]; int k; for (k = 0; k < 4; k++) h[k] = (u16)(clamp01(c[k]) * 65535.0f + 0.5f); memcpy(p, h, 8); break; }
			default: break;
			}
		}
	}
}

/* ---- texel reads (as floats) */
static inline void read_texel(const SwImg *im, const SwLevel *L, u32 x, u32 y, u32 z, float o[4]) {
	size_t i = ((size_t)z * L->h + y) * L->w + x;
	if (im->st == ST_U32) {
		u32 v = ((const u32 *)L->px)[i];
		o[0] = ((v >> 16) & 255) * (1.0f / 255.0f); o[1] = ((v >> 8) & 255) * (1.0f / 255.0f); o[2] = (v & 255) * (1.0f / 255.0f);
		o[3] = im->noalpha ? 1.0f : (v >> 24) * (1.0f / 255.0f);
	} else if (im->st == ST_F4) {
		memcpy(o, (const float *)L->px + i * 4, 16);
		if (im->noalpha) o[3] = 1.0f;
	} else o[0] = o[1] = o[2] = o[3] = ((const float *)L->px)[i];
}
typedef struct {
	u32 addr[3], border, mag, min, mip, maxmip, srgb;
	float bias;
} SampState;
static inline int wrap_coord(int i, int n, u32 mode) {
	switch (mode) {
	case 1: i %= n; return i < 0 ? i + n : i; /* wrap */
	case 2: case 5: { int p = 2 * n, j = i % p; if (j < 0) j += p; return j < n ? j : p - 1 - j; } /* mirror (mirror once: as mirror) */
	case 4: return i < 0 || i >= n ? -1 : i; /* border */
	default: return i < 0 ? 0 : i >= n ? n - 1 : i; /* clamp */
	}
}
static float srgb_lut[256];
static inline float srgb_dec(float c) { return c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f); }
static void fetch_wrapped(const SwImg *im, const SwLevel *L, const SampState *ss, int x, int y, int z, float o[4]) {
	int ix = wrap_coord(x, (int)L->w, ss->addr[0]), iy = wrap_coord(y, (int)L->h, ss->addr[1]), iz = L->d > 1 ? wrap_coord(z, (int)L->d, ss->addr[2]) : 0;
	if (ix < 0 || iy < 0 || iz < 0) { u32 b = ss->border; o[0] = ((b >> 16) & 255) / 255.0f; o[1] = ((b >> 8) & 255) / 255.0f; o[2] = (b & 255) / 255.0f; o[3] = (b >> 24) / 255.0f; return; }
	read_texel(im, L, (u32)ix, (u32)iy, (u32)iz, o);
}
static inline void bilerp(const SwImg *im, const SwLevel *L, const SampState *ss, int x0, int y0, int z, float ax, float ay, float o[4]) {
	float t[4][4];
	int k;
	if (L->d <= 1 && x0 >= 0 && y0 >= 0 && x0 + 1 < (int)L->w && y0 + 1 < (int)L->h) { /* (inside: no wrapping) */
		read_texel(im, L, (u32)x0, (u32)y0, 0, t[0]); read_texel(im, L, (u32)x0 + 1, (u32)y0, 0, t[1]);
		read_texel(im, L, (u32)x0, (u32)y0 + 1, 0, t[2]); read_texel(im, L, (u32)x0 + 1, (u32)y0 + 1, 0, t[3]);
	} else {
		fetch_wrapped(im, L, ss, x0, y0, z, t[0]); fetch_wrapped(im, L, ss, x0 + 1, y0, z, t[1]);
		fetch_wrapped(im, L, ss, x0, y0 + 1, z, t[2]); fetch_wrapped(im, L, ss, x0 + 1, y0 + 1, z, t[3]);
	}
	for (k = 0; k < 4; k++) o[k] = (t[0][k] * (1 - ax) + t[1][k] * ax) * (1 - ay) + (t[2][k] * (1 - ax) + t[3][k] * ax) * ay;
}
static void sample_level(const SwImg *im, const SwLevel *L, const SampState *ss, float u, float v, float w, int linear, float o[4]) {
	float x = u * (float)L->w, y = v * (float)L->h, z = w * (float)L->d;
	if (!(x == x)) x = 0;
	if (!(y == y)) y = 0;
	if (!(z == z)) z = 0;
	if (x > 1e6f) x = 1e6f; else if (x < -1e6f) x = -1e6f;
	if (y > 1e6f) y = 1e6f; else if (y < -1e6f) y = -1e6f;
	if (z > 1e6f) z = 1e6f; else if (z < -1e6f) z = -1e6f;
	if (!linear) { fetch_wrapped(im, L, ss, (int)floorf(x), (int)floorf(y), (int)floorf(z), o); return; }
	{
		float fx = x - 0.5f, fy = y - 0.5f;
		int x0 = (int)floorf(fx), y0 = (int)floorf(fy), k;
		float ax = fx - (float)x0, ay = fy - (float)y0;
		if (L->d <= 1) { bilerp(im, L, ss, x0, y0, 0, ax, ay, o); return; }
		{ /* (volume: between two slices) */
			float fz = z - 0.5f, q[4];
			int z0 = (int)floorf(fz);
			float az = fz - (float)z0;
			bilerp(im, L, ss, x0, y0, z0, ax, ay, o);
			bilerp(im, L, ss, x0, y0, z0 + 1, ax, ay, q);
			for (k = 0; k < 4; k++) o[k] = o[k] * (1 - az) + q[k] * az;
		}
	}
}

/* ============================================================================================ shaders */
#define RTYPE(tok) ((((tok) >> 28) & 7) | (((tok) >> 8) & 0x18))
#define RNUM(tok) ((tok) & 0x7ff)
enum { R_TEMP = 0, R_INPUT = 1, R_CONST = 2, R_ADDR = 3, R_OUTPUT = 6, R_CONSTINT = 7, R_COLOROUT = 8, R_DEPTHOUT = 9, R_SAMPLER = 10,
       R_CONSTBOOL = 14, R_LOOP = 15, R_MISCTYPE = 17, R_PREDICATE = 19 };
typedef struct { u8 type, mod, rel, relcomp; u16 num; u8 sw[4]; u8 fast; } Src; /* fast: no modifier, not relative (fetch's inline path) */
typedef struct { u8 type, mask, sat; u16 num; float scale; } Dst;
typedef struct {
	u16 op;
	u8 ctrl, nsrc;
	Dst d;
	Src s[4];
	int jump;   /* if/ifc: its else or endif (+1); else: its endif (+1); rep: its endrep (+1); endrep: its rep */
	u16 samp;   /* texld*: the sampler */
} Ins;
typedef struct {
	int ps, bad;
	Ins *ins;
	int nins;
	float defc[256][4];
	u8 hasdef[256], hasdefi[16], hasdefb[16];
	int defi[16][4], defb[16];
	u32 in_mask, out_mask;
	u8 in_usage[16], in_index[16], out_usage[12], out_index[12];
	u8 samp[20];         /* 0 none, 2 2D, 3 cube, 4 volume */
	int writes_depth, kills, uses_vpos, has_rel, pos_out, has_flow;
	u32 oc_mask;
} Prog;

static int decode_src(u32 tok, u32 rel, Src *s) {
	u32 sw = (tok >> 16) & 0xff;
	s->type = (u8)RTYPE(tok); s->num = (u16)RNUM(tok); s->mod = (u8)((tok >> 24) & 0xf);
	s->sw[0] = sw & 3; s->sw[1] = (sw >> 2) & 3; s->sw[2] = (sw >> 4) & 3; s->sw[3] = (sw >> 6) & 3;
	s->rel = (tok & (1u << 13)) != 0; s->relcomp = (u8)((rel >> 16) & 3);
	if (s->rel && RTYPE(rel) == R_LOOP) s->rel = 2; /* (relative to aL) */
	s->fast = !s->rel && !s->mod && (s->type == R_TEMP || s->type == R_INPUT || s->type == R_CONST);
	return !(s->mod && s->mod != 1 && s->mod != 11 && s->mod != 12);
}
static Prog *prog_decode(const u32 *w, u32 nw) {
	Prog *p = (Prog *)calloc(1, sizeof *p);
	u32 i, cap = 256;
	int stack[64], sp = 0;
	p->ins = (Ins *)calloc(cap, sizeof(Ins));
	p->pos_out = -1;
	if (nw < 2 || ((w[0] >> 16) != 0xfffe && (w[0] >> 16) != 0xffff) || ((w[0] >> 8) & 0xff) != 3) { p->bad = 1; return p; }
	p->ps = (w[0] >> 16) == 0xffff;
	for (i = 1; i < nw;) {
		u32 tok = w[i], op = tok & 0xffff, len = (tok >> 24) & 0xf, ctrl = (tok >> 16) & 0xff, k, np = 0, pos[4];
		const u32 *a = &w[i + 1];
		Ins *in;
		int has_dst;
		if (op == 0xffff) break;
		if (op == 0xfffe) { i += 1 + ((tok >> 16) & 0x7fff); continue; }
		if (tok & (1u << 28)) { p->bad = 1; SWLOG("xrc: sw: a predicated instruction (%u): shader not drawn\n", op); break; }
		if (i + 1 + len > nw) { p->bad = 1; break; }
		i += 1 + len;
		if (op == 0) continue;
		if (op == 31) { /* dcl */
			u32 d = a[0], r = a[1], ty = RTYPE(r), n = RNUM(r);
			if (ty == R_INPUT && n < 16) { p->in_mask |= 1u << n; p->in_usage[n] = (u8)(d & 0x1f); p->in_index[n] = (u8)((d >> 16) & 0xf); }
			else if (ty == R_OUTPUT && n < 12) { p->out_mask |= 1u << n; p->out_usage[n] = (u8)(d & 0x1f); p->out_index[n] = (u8)((d >> 16) & 0xf); if ((d & 0x1f) == 0 && ((d >> 16) & 0xf) == 0) p->pos_out = (int)n; }
			else if (ty == R_SAMPLER && n < 16) p->samp[p->ps ? n : 16 + (n & 3)] = (u8)((d >> 27) & 0xf);
			else if (ty == R_MISCTYPE && n == 0) p->uses_vpos = 1;
			continue;
		}
		if (op == 81) { u32 n = RNUM(a[0]); if (n < 256) { p->hasdef[n] = 1; memcpy(p->defc[n], &a[1], 16); } continue; }
		if (op == 48) { u32 n = RNUM(a[0]); if (n < 16) { p->hasdefi[n] = 1; memcpy(p->defi[n], &a[1], 16); } continue; }
		if (op == 47) { u32 n = RNUM(a[0]); if (n < 16) { p->hasdefb[n] = 1; p->defb[n] = (int)a[1]; } continue; }
		if ((u32)p->nins + 1 >= cap) { cap *= 2; p->ins = (Ins *)realloc(p->ins, cap * sizeof(Ins)); }
		in = &p->ins[p->nins];
		memset(in, 0, sizeof *in);
		in->op = (u16)op; in->ctrl = (u8)ctrl;
		has_dst = !(op == 40 || op == 41 || op == 42 || op == 43 || op == 38 || op == 39 || op == 44 || op == 45 || op == 65);
		if (op == 65) { /* texkill: its operand as a destination (the components it tests) */
			in->d.type = (u8)RTYPE(a[0]); in->d.num = (u16)RNUM(a[0]); in->d.mask = (u8)((a[0] >> 16) & 0xf);
			p->kills = 1;
		}
		if (has_dst) {
			u32 d = a[0], sh = (d >> 24) & 0xf;
			in->d.type = (u8)RTYPE(d); in->d.num = (u16)RNUM(d); in->d.mask = (u8)((d >> 16) & 0xf); in->d.sat = (u8)(((d >> 20) & 0xf) & 1);
			in->d.scale = sh ? (sh < 8 ? (float)(1 << sh) : 1.0f / (float)(1 << (16 - sh))) : 1.0f;
			if (in->d.type == R_DEPTHOUT) p->writes_depth = 1;
			if (in->d.type == R_COLOROUT && in->d.num < 4) p->oc_mask |= 1u << in->d.num;
			if (d & (1u << 13)) { p->bad = 1; SWLOG("xrc: sw: a relative destination: shader not drawn\n"); }
		}
		for (k = has_dst ? 1 : 0; k < len && np < 4; k++) {
			pos[np++] = k;
			if (a[k] & (1u << 13) && k + 1 < len) k++;
		}
		for (k = 0; k < np; k++) {
			if (!decode_src(a[pos[k]], (a[pos[k]] & (1u << 13)) && pos[k] + 1 < len ? a[pos[k] + 1] : 0, &in->s[k])) { p->bad = 1; SWLOG("xrc: sw: source modifier %u: shader not drawn\n", in->s[k].mod); }
			if (in->s[k].rel) p->has_rel = 1;
		}
		in->nsrc = (u8)np;
		switch (op) {
		case 1: case 2: case 3: case 4: case 5: case 6: case 7: case 8: case 9: case 10: case 11: case 12: case 13: case 14: case 15:
		case 18: case 19: case 32: case 35: case 36: case 37: case 46: case 88: case 90: case 91: case 92: case 65: break;
		case 66: case 95: case 93: if (np >= 2) in->samp = in->s[1].num; else p->bad = 1; break;
		case 40: case 41: case 38: if (sp == 64) { p->bad = 1; break; } stack[sp++] = p->nins; p->has_flow = 1; break;
		case 42: if (!sp || (p->ins[stack[sp - 1]].op != 40 && p->ins[stack[sp - 1]].op != 41)) { p->bad = 1; break; } p->ins[stack[sp - 1]].jump = p->nins + 1; stack[sp - 1] = p->nins; break;
		case 43: if (!sp) { p->bad = 1; break; } p->ins[stack[--sp]].jump = p->nins + 1; break;
		case 39: if (!sp || p->ins[stack[sp - 1]].op != 38) { p->bad = 1; break; } p->ins[stack[sp - 1]].jump = p->nins + 1; in->jump = stack[--sp]; break;
		case 44: case 45: break;
		default: p->bad = 1; SWLOG("xrc: sw: opcode %u not interpreted: shader not drawn\n", op); break;
		}
		p->nins++;
		if (p->bad) break;
	}
	if (sp) p->bad = 1;
	return p;
}

/* ---- the interpreter: NL lanes (component-major: v[component][lane]) -- 16 vertices, or 4 pixel quads (lanes 4q..4q+3:
 * quad q's (x, y) (x+1, y) (x, y+1) (x+1, y+1)); one dispatch of an instruction for all 16 (was 4: the dispatch was
 * most of a frame) */
#define NL 16
#define LFULL 0xffffu
typedef float V4[4][NL];
typedef struct SwTex SwTex;
typedef struct {
	const Prog *p;
	const float (*c)[4];   /* the constants (the shader's defs in place) */
	int ci[16][4], cb[16];
	SwTex *tex;            /* the samplers (20) */
	int lod_explicit;      /* (vertex shaders: level 0 unless texldl) */
} Env;
typedef struct {
	V4 r[32];
	V4 in[16];
	V4 o[12];              /* vs outputs */
	V4 oc[4];              /* ps colours */
	float od[NL];           /* ps depth */
	int a0[4][NL];
	int aL[NL];
	float vpos[4][NL];      /* (ps) vPos */
	float face;
	u32 kill;              /* lanes killed */
} Ctx;

struct SwTex {
	Obj *o;
	SwImg *im;
	SampState ss;
	u32 type;              /* 2 2D, 3 cube, 4 volume */
	u32 lmin, lmax;        /* the levels sampled */
};
static void tex_sample(SwTex *t, float u, float v, float w, float lod, int has_lod, float o[4]);

static void fetch_slow(const Src *s, Ctx *x, const Env *e, V4 out);
/* a source operand's 4 lanes: temporaries, inputs and constants without a modifier inline (most of them), the rest
 * out of line */
static inline __attribute__((always_inline)) void fetch(const Src *s, Ctx *x, const Env *e, V4 out) {
	if (s->fast) {
		int c, l;
		if (s->type == R_CONST) {
			const float *k = e->c[s->num & 255];
			for (c = 0; c < 4; c++) { float v = k[s->sw[c]]; for (l = 0; l < NL; l++) out[c][l] = v; }
		} else {
			const float (*v)[NL] = s->type == R_TEMP ? x->r[s->num & 31] : x->in[s->num & 15];
			for (c = 0; c < 4; c++) memcpy(out[c], v[s->sw[c]], sizeof(float) * NL);
		}
		return;
	}
	fetch_slow(s, x, e, out);
}
static __attribute__((noinline)) void fetch_slow(const Src *s, Ctx *x, const Env *e, V4 out) {
	V4 tmp;
	float (*v)[NL] = 0;
	int c, l;
	switch (s->type) {
	case R_TEMP: v = x->r[s->num & 31]; break;
	case R_INPUT: v = x->in[s->num & 15]; break;
	case R_CONST:
		if (s->rel) {
			for (l = 0; l < NL; l++) {
				int idx = (int)s->num + (s->rel == 2 ? x->aL[l] : x->a0[s->relcomp][l]);
				if (idx < 0) idx = 0; else if (idx > 255) idx = 255;
				for (c = 0; c < 4; c++) tmp[c][l] = e->c[idx][c];
			}
		} else { const float *k = e->c[s->num & 255]; for (c = 0; c < 4; c++) for (l = 0; l < NL; l++) tmp[c][l] = k[c]; }
		v = tmp;
		break;
	case R_ADDR: for (c = 0; c < 4; c++) for (l = 0; l < NL; l++) tmp[c][l] = (float)x->a0[c][l]; v = tmp; break;
	case R_CONSTINT: for (c = 0; c < 4; c++) for (l = 0; l < NL; l++) tmp[c][l] = (float)e->ci[s->num & 15][c]; v = tmp; break;
	case R_LOOP: for (c = 0; c < 4; c++) for (l = 0; l < NL; l++) tmp[c][l] = (float)x->aL[l]; v = tmp; break;
	case R_MISCTYPE:
		if (s->num == 0) v = x->vpos;
		else { for (c = 0; c < 4; c++) for (l = 0; l < NL; l++) tmp[c][l] = x->face; v = tmp; }
		break;
	case R_OUTPUT: v = x->o[s->num % 12]; break;
	default: memset(tmp, 0, sizeof tmp); v = tmp; break;
	}
	if (s->sw[0] == 0 && s->sw[1] == 1 && s->sw[2] == 2 && s->sw[3] == 3) { if (v != out) memcpy(out, v, sizeof(V4)); }
	else { V4 t2; memcpy(t2, v, sizeof t2); for (c = 0; c < 4; c++) memcpy(out[c], t2[s->sw[c]], sizeof(float) * NL); }
	switch (s->mod) {
	case 1: for (c = 0; c < 4; c++) for (l = 0; l < NL; l++) out[c][l] = -out[c][l]; break;
	case 11: for (c = 0; c < 4; c++) for (l = 0; l < NL; l++) out[c][l] = fabsf(out[c][l]); break;
	case 12: for (c = 0; c < 4; c++) for (l = 0; l < NL; l++) out[c][l] = -fabsf(out[c][l]); break;
	}
}
static inline void store(const Dst *d, Ctx *x, V4 v, u32 lanes) {
	float (*r)[NL];
	int c, l;
	if (d->scale != 1.0f) for (c = 0; c < 4; c++) for (l = 0; l < NL; l++) v[c][l] *= d->scale;
	if (d->sat) for (c = 0; c < 4; c++) for (l = 0; l < NL; l++) v[c][l] = v[c][l] > 0.0f ? (v[c][l] < 1.0f ? v[c][l] : 1.0f) : 0.0f; /* (NaN: 0) */
	switch (d->type) {
	case R_TEMP: r = x->r[d->num & 31]; break;
	case R_OUTPUT: r = x->o[d->num % 12]; break;
	case R_COLOROUT: r = x->oc[d->num & 3]; break;
	case R_DEPTHOUT: for (l = 0; l < NL; l++) if (lanes & (1u << l)) x->od[l] = v[0][l]; return;
	case R_ADDR:
		for (c = 0; c < 4; c++) if (d->mask & (1u << c)) for (l = 0; l < NL; l++) if (lanes & (1u << l)) x->a0[c][l] = (int)floorf(v[c][l] + 0.5f);
		return;
	default: return;
	}
	if (lanes == LFULL) { for (c = 0; c < 4; c++) if (d->mask & (1u << c)) memcpy(r[c], v[c], sizeof(float) * NL); }
	else for (c = 0; c < 4; c++) if (d->mask & (1u << c)) for (l = 0; l < NL; l++) if (lanes & (1u << l)) r[c][l] = v[c][l];
}
static inline int cmp_ok(u32 ctrl, float a, float b) {
	switch (ctrl) { case 1: return a > b; case 2: return a == b; case 3: return a >= b; case 4: return a < b; case 5: return a != b; case 6: return a <= b; }
	return 0;
}
/* texld's coordinates' derivatives across the quad: lane 0 (x, y), 1 (x+1, y), 2 (x, y+1), 3 (x+1, y+1) */
static inline float ddx(const float *v, int l) { const float *q = v + (l & ~3); return (l & 3) < 2 ? q[1] - q[0] : q[3] - q[2]; }
static inline float ddy(const float *v, int l) { const float *q = v + (l & ~3); return (l & 1) ? q[3] - q[1] : q[2] - q[0]; }
/* log2 for the level of detail: ~0.005 off (exponent + a quadratic over the mantissa) -- libm's log2f was 4% of a frame */
static inline float lod_log2(float x) {
	u32 i;
	float m, e;
	memcpy(&i, &x, 4);
	e = (float)(int)((i >> 23) & 255) - 127.0f;
	i = (i & 0x007fffffu) | 0x3f800000u;
	memcpy(&m, &i, 4);
	return e + (-0.34484843f * m + 2.02466578f) * m - 1.67487759f;
}
static float tex_lod(SwTex *t, V4 co, int l) {
	float w = (float)t->im->w, h = (float)t->im->h, dux, dvx, duy, dvy, r;
	if (t->type == 3) { /* (a cube: the direction's change over its size) */
		float m = fmaxf(fmaxf(fabsf(co[0][l]), fabsf(co[1][l])), fabsf(co[2][l]));
		float dx = sqrtf(ddx(co[0], l) * ddx(co[0], l) + ddx(co[1], l) * ddx(co[1], l) + ddx(co[2], l) * ddx(co[2], l));
		float dy = sqrtf(ddy(co[0], l) * ddy(co[0], l) + ddy(co[1], l) * ddy(co[1], l) + ddy(co[2], l) * ddy(co[2], l));
		r = (dx > dy ? dx : dy) / (m > 1e-20f ? m : 1e-20f) * w * 0.5f;
	} else {
		dux = ddx(co[0], l) * w; dvx = ddx(co[1], l) * h; duy = ddy(co[0], l) * w; dvy = ddy(co[1], l) * h;
		r = fmaxf(dux * dux + dvx * dvx, duy * duy + dvy * dvy); /* (squared: half its log2) */
		return r > 1e-40f && r < 1e30f ? 0.5f * lod_log2(r) : r >= 1e30f ? 64.0f : -64.0f;
	}
	return r > 1e-20f ? log2f(r) : -64.0f;
}
static void run(const Env *e, Ctx *x, u32 lanes) {
	const Prog *p = e->p;
	const Ins *ins = p->ins;
	int pc = 0, n = p->nins;
	u32 mask = lanes;
	struct { u32 before, cond; int loop; } ifs[32];
	struct { int start, iter, count; u32 before, brk; } loops[8];
	int nif = 0, nloop = 0;
	V4 a, b, c, r;
	int k, l;
	while (pc < n) {
		const Ins *in = &ins[pc];
		u32 op = in->op;
		pc++;
		if (!mask && !(op >= 38 && op <= 45) && op != 65) continue;
		if (!mask && op == 65) continue;
		switch (op) {
		case 1: fetch(&in->s[0], x, e, r); break;
		case 2: fetch(&in->s[0], x, e, a); fetch(&in->s[1], x, e, b); for (k = 0; k < 4; k++) for (l = 0; l < NL; l++) r[k][l] = a[k][l] + b[k][l]; break;
		case 3: fetch(&in->s[0], x, e, a); fetch(&in->s[1], x, e, b); for (k = 0; k < 4; k++) for (l = 0; l < NL; l++) r[k][l] = a[k][l] - b[k][l]; break;
		case 4: fetch(&in->s[0], x, e, a); fetch(&in->s[1], x, e, b); fetch(&in->s[2], x, e, c); for (k = 0; k < 4; k++) for (l = 0; l < NL; l++) r[k][l] = a[k][l] * b[k][l] + c[k][l]; break;
		case 5: fetch(&in->s[0], x, e, a); fetch(&in->s[1], x, e, b); for (k = 0; k < 4; k++) for (l = 0; l < NL; l++) r[k][l] = a[k][l] * b[k][l]; break;
		case 6: fetch(&in->s[0], x, e, a); for (l = 0; l < NL; l++) { float v = 1.0f / a[0][l]; for (k = 0; k < 4; k++) r[k][l] = v; } break;
		case 7: fetch(&in->s[0], x, e, a); for (l = 0; l < NL; l++) { float v = 1.0f / sqrtf(fabsf(a[0][l])); for (k = 0; k < 4; k++) r[k][l] = v; } break;
		case 8: fetch(&in->s[0], x, e, a); fetch(&in->s[1], x, e, b); for (l = 0; l < NL; l++) { float v = a[0][l] * b[0][l] + a[1][l] * b[1][l] + a[2][l] * b[2][l]; for (k = 0; k < 4; k++) r[k][l] = v; } break;
		case 9: fetch(&in->s[0], x, e, a); fetch(&in->s[1], x, e, b); for (l = 0; l < NL; l++) { float v = a[0][l] * b[0][l] + a[1][l] * b[1][l] + a[2][l] * b[2][l] + a[3][l] * b[3][l]; for (k = 0; k < 4; k++) r[k][l] = v; } break;
		case 10: fetch(&in->s[0], x, e, a); fetch(&in->s[1], x, e, b); for (k = 0; k < 4; k++) for (l = 0; l < NL; l++) r[k][l] = fminf(a[k][l], b[k][l]); break;
		case 11: fetch(&in->s[0], x, e, a); fetch(&in->s[1], x, e, b); for (k = 0; k < 4; k++) for (l = 0; l < NL; l++) r[k][l] = fmaxf(a[k][l], b[k][l]); break;
		case 12: fetch(&in->s[0], x, e, a); fetch(&in->s[1], x, e, b); for (k = 0; k < 4; k++) for (l = 0; l < NL; l++) r[k][l] = a[k][l] < b[k][l] ? 1.0f : 0.0f; break;
		case 13: fetch(&in->s[0], x, e, a); fetch(&in->s[1], x, e, b); for (k = 0; k < 4; k++) for (l = 0; l < NL; l++) r[k][l] = a[k][l] >= b[k][l] ? 1.0f : 0.0f; break;
		case 14: fetch(&in->s[0], x, e, a); for (l = 0; l < NL; l++) { float v = exp2f(a[0][l]); for (k = 0; k < 4; k++) r[k][l] = v; } break;
		case 15: fetch(&in->s[0], x, e, a); for (l = 0; l < NL; l++) { float v = log2f(fabsf(a[0][l])); for (k = 0; k < 4; k++) r[k][l] = v; } break;
		case 18: fetch(&in->s[0], x, e, a); fetch(&in->s[1], x, e, b); fetch(&in->s[2], x, e, c); for (k = 0; k < 4; k++) for (l = 0; l < NL; l++) r[k][l] = c[k][l] + a[k][l] * (b[k][l] - c[k][l]); break;
		case 19: fetch(&in->s[0], x, e, a); for (k = 0; k < 4; k++) for (l = 0; l < NL; l++) r[k][l] = a[k][l] - floorf(a[k][l]); break;
		case 32: fetch(&in->s[0], x, e, a); fetch(&in->s[1], x, e, b); for (l = 0; l < NL; l++) { float v = powf(fabsf(a[0][l]), b[0][l]); for (k = 0; k < 4; k++) r[k][l] = v; } break;
		case 35: fetch(&in->s[0], x, e, a); for (k = 0; k < 4; k++) for (l = 0; l < NL; l++) r[k][l] = fabsf(a[k][l]); break;
		case 36: fetch(&in->s[0], x, e, a); for (l = 0; l < NL; l++) { float d = a[0][l] * a[0][l] + a[1][l] * a[1][l] + a[2][l] * a[2][l], s = 1.0f / sqrtf(d); for (k = 0; k < 4; k++) r[k][l] = a[k][l] * s; } break;
		case 37: fetch(&in->s[0], x, e, a); for (l = 0; l < NL; l++) { r[0][l] = cosf(a[0][l]); r[1][l] = sinf(a[0][l]); r[2][l] = r[3][l] = 0; } break;
		case 46: fetch(&in->s[0], x, e, r); break;
		case 88: fetch(&in->s[0], x, e, a); fetch(&in->s[1], x, e, b); fetch(&in->s[2], x, e, c); for (k = 0; k < 4; k++) for (l = 0; l < NL; l++) r[k][l] = a[k][l] >= 0.0f ? b[k][l] : c[k][l]; break;
		case 90: fetch(&in->s[0], x, e, a); fetch(&in->s[1], x, e, b); fetch(&in->s[2], x, e, c); for (l = 0; l < NL; l++) { float v = a[0][l] * b[0][l] + a[1][l] * b[1][l] + c[0][l]; for (k = 0; k < 4; k++) r[k][l] = v; } break;
		case 91: fetch(&in->s[0], x, e, a); for (k = 0; k < 4; k++) for (l = 0; l < NL; l++) r[k][l] = ddx(a[k], l); break;
		case 92: fetch(&in->s[0], x, e, a); for (k = 0; k < 4; k++) for (l = 0; l < NL; l++) r[k][l] = ddy(a[k], l); break;
		case 66: case 95: case 93: {
			SwTex *t = &e->tex[p->ps ? (in->samp & 15) : 16 + (in->samp & 3)];
			const u8 *sw = in->s[1].sw;
			fetch(&in->s[0], x, e, a);
			if (op == 66 && in->ctrl == 1) for (l = 0; l < NL; l++) { float q = 1.0f / a[3][l]; a[0][l] *= q; a[1][l] *= q; a[2][l] *= q; }
			if (op == 93) { fetch(&in->s[2], x, e, b); fetch(&in->s[3], x, e, c); }
			for (l = 0; l < NL; l++) {
				float o[4], lod = 0.0f;
				int has = 1;
				if (!t->im) { o[0] = o[1] = o[2] = 0; o[3] = 1; }
				else {
					if (op == 95 || e->lod_explicit) lod = op == 95 ? a[3][l] : 0.0f;
					else if (op == 93) { float w2 = (float)t->im->w, h2 = (float)t->im->h, rx = sqrtf(b[0][l] * w2 * b[0][l] * w2 + b[1][l] * h2 * b[1][l] * h2), ry = sqrtf(c[0][l] * w2 * c[0][l] * w2 + c[1][l] * h2 * c[1][l] * h2), rr = fmaxf(rx, ry); lod = rr > 1e-20f ? log2f(rr) : -64.0f; }
					else { lod = tex_lod(t, a, l); if (in->ctrl == 2) lod += a[3][l]; }
					tex_sample(t, a[0][l], a[1][l], a[2][l], lod, has, o);
				}
				for (k = 0; k < 4; k++) r[k][l] = o[sw[k]];
			}
			break;
		}
		case 65: { /* texkill */
			Src s;
			memset(&s, 0, sizeof s);
			s.type = in->d.type; s.num = in->d.num; s.sw[0] = 0; s.sw[1] = 1; s.sw[2] = 2; s.sw[3] = 3;
			fetch(&s, x, e, a);
			for (l = 0; l < NL; l++) if (mask & (1u << l)) for (k = 0; k < 4; k++) if ((in->d.mask & (1u << k)) && a[k][l] < 0.0f) x->kill |= 1u << l;
			continue;
		}
		case 40: case 41: { /* if b# / ifc (lanes off stay off; a broken loop's lanes too: brk) */
			u32 cond = 0;
			if (!mask) { /* (no lane here: past its else / endif at once, as a whole) */
				int j = in->jump;
				while (j > 0 && j <= n && ins[j - 1].op == 42) j = ins[j - 1].jump;
				pc = j;
				continue;
			}
			if (op == 40) { int bv = in->s[0].type == R_CONSTBOOL ? e->cb[in->s[0].num & 15] : 0; cond = bv ? LFULL : 0; }
			else { fetch(&in->s[0], x, e, a); fetch(&in->s[1], x, e, b); for (l = 0; l < NL; l++) if (cmp_ok(in->ctrl, a[0][l], b[0][l])) cond |= 1u << l; }
			if (nif == 32) return;
			ifs[nif].before = mask; ifs[nif].cond = cond; ifs[nif].loop = nloop; nif++;
			mask &= cond;
			if (!mask && in->jump > 0 && ins[in->jump - 1].op == 43) { pc = in->jump; nif--; mask = ifs[nif].before; } /* (nothing true, no else) */
			continue;
		}
		case 42: /* else */
			if (!nif) return;
			mask = ifs[nif - 1].before & ~ifs[nif - 1].cond;
			if (nloop && ifs[nif - 1].loop == nloop) mask &= ~loops[nloop - 1].brk;
			continue;
		case 43: /* endif */
			if (!nif) return;
			nif--;
			mask = ifs[nif].before;
			if (nloop && ifs[nif].loop == nloop) mask &= ~loops[nloop - 1].brk;
			continue;
		case 38: { /* rep i#: i.x times */
			int cnt = in->s[0].type == R_CONSTINT ? e->ci[in->s[0].num & 15][0] : 0;
			if (cnt < 0) cnt = 0; else if (cnt > 255) cnt = 255;
			if (nloop == 8) return;
			loops[nloop].start = pc; loops[nloop].iter = 0; loops[nloop].count = cnt; loops[nloop].before = mask; loops[nloop].brk = 0;
			if (!cnt || !mask) { pc = in->jump; continue; }
			nloop++;
			continue;
		}
		case 39: { /* endrep */
			if (!nloop) return;
			if (++loops[nloop - 1].iter < loops[nloop - 1].count && (loops[nloop - 1].before & ~loops[nloop - 1].brk)) {
				mask = loops[nloop - 1].before & ~loops[nloop - 1].brk;
				pc = loops[nloop - 1].start;
			} else { nloop--; mask = loops[nloop].before; }
			continue;
		}
		case 44: /* break */
			if (nloop) { loops[nloop - 1].brk |= mask; mask = 0; }
			continue;
		case 45: { /* breakc */
			u32 cond = 0;
			fetch(&in->s[0], x, e, a); fetch(&in->s[1], x, e, b);
			for (l = 0; l < NL; l++) if (cmp_ok(in->ctrl, a[0][l], b[0][l])) cond |= 1u << l;
			if (nloop) { loops[nloop - 1].brk |= mask & cond; mask &= ~cond; }
			continue;
		}
		default: continue;
		}
		store(&in->d, x, r, mask);
	}
}

/* ============================================================================================ sampling */
static int lvl_guest_ok(SwImg *im, SwLevel *L) { (void)L; return !im->rt; }
static SwLevel *lvl(SwTex *t, u32 face, u32 l) { return &t->im->lv[face][l]; } /* (made ready before the draw: tex_prepare) */
static void tex_sample(SwTex *t, float u, float v, float w, float lod, int has_lod, float o[4]) {
	SwImg *im = t->im;
	u32 face = 0, l0, l1, flt;
	float f = 0.0f;
	(void)has_lod;
	if (t->type == 3) { /* the cube's face: the major axis */
		float ax = fabsf(u), ay = fabsf(v), az = fabsf(w), sc, tc, ma;
		if (ax >= ay && ax >= az) { ma = ax; face = u >= 0 ? 0 : 1; sc = u >= 0 ? -w : w; tc = -v; }
		else if (ay >= az) { ma = ay; face = v >= 0 ? 2 : 3; sc = u; tc = v >= 0 ? w : -w; }
		else { ma = az; face = w >= 0 ? 4 : 5; sc = w >= 0 ? u : -u; tc = -v; }
		if (ma < 1e-20f) ma = 1e-20f;
		u = (sc / ma + 1.0f) * 0.5f; v = (tc / ma + 1.0f) * 0.5f; w = 0.0f;
	}
	lod += t->ss.bias;
	flt = lod <= 0.0f ? t->ss.mag : t->ss.min;
	if (t->ss.mip == 0 || t->lmax == t->lmin || lod <= 0.0f) l0 = l1 = t->lmin;
	else if (t->ss.mip == 1) { int k = (int)floorf(lod + 0.5f); l0 = l1 = (u32)(k < (int)t->lmin ? (int)t->lmin : k > (int)t->lmax ? (int)t->lmax : k); }
	else {
		int k = (int)floorf(lod);
		f = lod - (float)k;
		if (k < (int)t->lmin) { k = (int)t->lmin; f = 0.0f; }
		if (k >= (int)t->lmax) { k = (int)t->lmax; f = 0.0f; }
		l0 = (u32)k; l1 = f > 0.0f ? (u32)k + 1 : (u32)k;
	}
	sample_level(im, lvl(t, face, l0), &t->ss, u, v, w, flt >= 2, o);
	if (l1 != l0) {
		float q[4];
		int k;
		sample_level(im, lvl(t, face, l1), &t->ss, u, v, w, flt >= 2, q);
		for (k = 0; k < 4; k++) o[k] = o[k] * (1.0f - f) + q[k] * f;
	}
	if (t->ss.srgb && im->st == ST_U32) { int k; for (k = 0; k < 3; k++) o[k] = srgb_dec(o[k]); }
}
/* a draw's sampler: its texture's levels ready (decoded) before the rasterizer's threads read them */
static void tex_prepare(SwTex *t, u32 unit, u32 type) {
	Obj *o = dev_tex(unit);
	const u32 *ss = dev.ss[unit];
	u32 f, l;
	memset(t, 0, sizeof *t);
	t->type = type;
	if (!o || !(o->kind == K_TEX || o->kind == K_CUBE || o->kind == K_VTEX)) return;
	t->o = o;
	t->im = img_of(o);
	if (!t->im) return;
	t->ss.addr[0] = ss[1] ? ss[1] : 1; t->ss.addr[1] = ss[2] ? ss[2] : 1; t->ss.addr[2] = ss[3] ? ss[3] : 1;
	t->ss.border = ss[4]; t->ss.mag = ss[5]; t->ss.min = ss[6]; t->ss.mip = ss[7] > 2 ? 2 : ss[7];
	t->ss.bias = sw_f32(ss[8]); t->ss.maxmip = ss[9]; t->ss.srgb = ss[11];
	t->lmax = t->im->levels - 1;
	t->lmin = t->ss.maxmip > t->lmax ? t->lmax : t->ss.maxmip;
	for (f = 0; f < t->im->faces; f++) for (l = t->lmin; l <= t->lmax; l++) level_ready(o, t->im, f, l);
}

/* ============================================================================================ vertices */
static inline void decl_read(u32 type, const u8 *p, float o[4]) {
	o[0] = o[1] = o[2] = 0.0f; o[3] = 1.0f;
	switch (type) {
	case 0: memcpy(o, p, 4); break;
	case 1: memcpy(o, p, 8); break;
	case 2: memcpy(o, p, 12); break;
	case 3: memcpy(o, p, 16); break;
	case 4: o[0] = p[2] / 255.0f; o[1] = p[1] / 255.0f; o[2] = p[0] / 255.0f; o[3] = p[3] / 255.0f; break; /* D3DCOLOR (B G R A in memory) */
	case 5: o[0] = p[0]; o[1] = p[1]; o[2] = p[2]; o[3] = p[3]; break;
	case 8: o[0] = p[0] / 255.0f; o[1] = p[1] / 255.0f; o[2] = p[2] / 255.0f; o[3] = p[3] / 255.0f; break;
	case 6: case 7: case 9: case 10: { short s[4]; int k, n = type == 6 || type == 9 ? 2 : 4; memcpy(s, p, 2 * n); for (k = 0; k < n; k++) o[k] = type >= 9 ? fmaxf(s[k] / 32767.0f, -1.0f) : (float)s[k]; break; }
	case 11: case 12: { u16 s[4]; int k, n = type == 11 ? 2 : 4; memcpy(s, p, 2 * n); for (k = 0; k < n; k++) o[k] = s[k] / 65535.0f; break; }
	case 13: { u32 v; memcpy(&v, p, 4); o[0] = (float)(v & 1023); o[1] = (float)((v >> 10) & 1023); o[2] = (float)((v >> 20) & 1023); break; }
	case 14: { u32 v; int k; memcpy(&v, p, 4); for (k = 0; k < 3; k++) { int s = (int)((v >> (10 * k)) & 1023); if (s & 512) s -= 1024; o[k] = fmaxf(s / 511.0f, -1.0f); } break; }
	case 15: { u16 h[2]; memcpy(h, p, 4); o[0] = half_to_float(h[0]); o[1] = half_to_float(h[1]); break; }
	case 16: { u16 h[4]; int k; memcpy(h, p, 8); for (k = 0; k < 4; k++) o[k] = half_to_float(h[k]); break; }
	default: break;
	}
}
#define MAXVAR 12
typedef struct { float pos[4]; float v[MAXVAR][4]; } Vtx;

/* ============================================================================================ the draw */
typedef struct {
	/* targets */
	SwImg *rt_im[4];
	SwLevel *rt[4];
	u32 rt_fmt[4], nrt, wmask[4];
	SwLevel *ds;
	u32 tw, th;                     /* the first target's size: the clip */
	int cx0, cy0, cx1, cy1;         /* the clip rect (viewport, scissor, targets) */
	/* state */
	int zenable, zwrite, zfunc, cull, stencil, twosided, alphatest, afunc, blend, sepalpha, srgbw;
	u32 sfail, szfail, spass, sfunc, ref, smask, swmask, bfail, bzfail, bpass, bfunc;
	u32 sb, db, bop, sba, dba, bopa;
	float aref, bf[4], dbias, slope;
	float vpx, vpy, vpw, vph, minz, maxz;
	/* shaders */
	Env pe;
	int nvar;                       /* the pixel shader's inputs: Vtx.v[k] -> its v# var_reg[k] */
	u8 var_reg[MAXVAR];
	int ps_needed;
	SwTex tex[20];
	float pc[256][4];
} DrawSt;

static inline int zcmp(u32 f, float a, float b) {
	switch (f) { case 1: return 0; case 2: return a < b; case 3: return a == b; case 4: return a <= b; case 5: return a > b; case 6: return a != b; case 7: return a >= b; default: return 1; }
}
static inline u32 sop(u32 op, u32 v, u32 ref) {
	switch (op) { case 2: return 0; case 3: return ref & 255; case 4: return v < 255 ? v + 1 : 255; case 5: return v ? v - 1 : 0; case 6: return ~v & 255; case 7: return (v + 1) & 255; case 8: return (v - 1) & 255; default: return v; }
}
static inline void bfactor(u32 f, const float *s, const float *d, const float *bf, float o[4], int alpha) {
	int k;
	switch (f) {
	case 1: o[0] = o[1] = o[2] = o[3] = 0; break;
	case 2: o[0] = o[1] = o[2] = o[3] = 1; break;
	case 3: for (k = 0; k < 4; k++) o[k] = s[k]; break;
	case 4: for (k = 0; k < 4; k++) o[k] = 1 - s[k]; break;
	case 5: case 12: o[0] = o[1] = o[2] = o[3] = s[3]; break;
	case 6: case 13: o[0] = o[1] = o[2] = o[3] = 1 - s[3]; break;
	case 7: o[0] = o[1] = o[2] = o[3] = d[3]; break;
	case 8: o[0] = o[1] = o[2] = o[3] = 1 - d[3]; break;
	case 9: for (k = 0; k < 4; k++) o[k] = d[k]; break;
	case 10: for (k = 0; k < 4; k++) o[k] = 1 - d[k]; break;
	case 11: { float a = fminf(s[3], 1 - d[3]); o[0] = o[1] = o[2] = a; o[3] = 1; break; }
	case 14: for (k = 0; k < 4; k++) o[k] = bf[k]; break;
	case 15: for (k = 0; k < 4; k++) o[k] = 1 - bf[k]; break;
	default: o[0] = o[1] = o[2] = o[3] = 1; break;
	}
	(void)alpha;
}
static inline float bop_apply(u32 op, float s, float d) {
	switch (op) { case 2: return s - d; case 3: return d - s; case 4: return fminf(s, d); case 5: return fmaxf(s, d); default: return s + d; }
}
static inline float srgb_enc(float c) { c = clamp01(c); return c <= 0.0031308f ? c * 12.92f : 1.055f * powf(c, 1.0f / 2.4f) - 0.055f; }
/* a pixel's colour into target k (blend, write mask) */
static inline void put_color(const DrawSt *d, int k, u32 x, u32 y, const float *src0) {
	SwLevel *L = d->rt[k];
	size_t i = (size_t)y * L->w + x;
	u32 st = d->rt_im[k]->st, wm = d->wmask[k];
	float s[4], dst[4], o[4];
	int c;
	memcpy(s, src0, 16);
	if (st == ST_U32) for (c = 0; c < 4; c++) s[c] = clamp01(s[c]);
	if (d->blend || wm != 15) {
		if (st == ST_U32) {
			u32 v = ((u32 *)L->px)[i];
			dst[0] = ((v >> 16) & 255) * (1.0f / 255.0f); dst[1] = ((v >> 8) & 255) * (1.0f / 255.0f); dst[2] = (v & 255) * (1.0f / 255.0f);
			dst[3] = d->rt_im[k]->noalpha ? 1.0f : (v >> 24) * (1.0f / 255.0f);
			if (d->srgbw) for (c = 0; c < 3; c++) dst[c] = srgb_lut[(v >> (16 - 8 * c)) & 255];
		} else if (st == ST_F4) memcpy(dst, (float *)L->px + i * 4, 16);
		else return;
	}
	if (d->blend) {
		float fs[4], fd[4], fsa[4], fda[4];
		bfactor(d->sb, s, dst, d->bf, fs, 0); bfactor(d->db, s, dst, d->bf, fd, 0);
		for (c = 0; c < 3; c++) o[c] = bop_apply(d->bop, s[c] * fs[c], dst[c] * fd[c]);
		if (d->sepalpha) { bfactor(d->sba, s, dst, d->bf, fsa, 1); bfactor(d->dba, s, dst, d->bf, fda, 1); o[3] = bop_apply(d->bopa, s[3] * fsa[3], dst[3] * fda[3]); }
		else o[3] = bop_apply(d->bop, s[3] * fs[3], dst[3] * fd[3]);
		if (d->bop == 4 || d->bop == 5) for (c = 0; c < 3; c++) o[c] = bop_apply(d->bop, s[c], dst[c]); /* (min / max: no factors) */
		if (d->sepalpha ? (d->bopa == 4 || d->bopa == 5) : (d->bop == 4 || d->bop == 5)) o[3] = bop_apply(d->sepalpha ? d->bopa : d->bop, s[3], dst[3]);
	} else memcpy(o, s, 16);
	if (wm != 15) for (c = 0; c < 4; c++) if (!(wm & (1u << c))) o[c] = dst[c];
	if (st == ST_U32) {
		u32 r, g, b, a;
		if (d->srgbw) { o[0] = srgb_enc(o[0]); o[1] = srgb_enc(o[1]); o[2] = srgb_enc(o[2]); }
		r = (u32)(clamp01(o[0]) * 255.0f + 0.5f); g = (u32)(clamp01(o[1]) * 255.0f + 0.5f); b = (u32)(clamp01(o[2]) * 255.0f + 0.5f); a = (u32)(clamp01(o[3]) * 255.0f + 0.5f);
		((u32 *)L->px)[i] = a << 24 | r << 16 | g << 8 | b;
	} else memcpy((float *)L->px + i * 4, o, 16);
}

typedef struct { float x, y, z, q; float v[MAXVAR][4]; } SV; /* a screen-space vertex: q = 1/w; v already * q */
typedef struct {
	const DrawSt *d;
	int tid, nth;
} RasterJob;

/* one triangle into the targets, the quad rows of this thread (tid of nth): rows y/2 % nth == tid */
static void raster_tri(const DrawSt *d, const SV *a, const SV *b, const SV *c, float face, int tid, int nth, Ctx *x) {
	float area = (b->x - a->x) * (c->y - a->y) - (c->x - a->x) * (b->y - a->y);
	float minx, maxx, miny, maxy, ia, dzdx, dzdy, zb = d->dbias;
	int x0, x1, y0, y1, px, py, k, l, j;
	const SV *v[3];
	if (!(area != 0.0f) || !(area == area)) return;
	if (area < 0) { v[0] = a; v[1] = c; v[2] = b; area = -area; } else { v[0] = a; v[1] = b; v[2] = c; }
	minx = fminf(fminf(a->x, b->x), c->x); maxx = fmaxf(fmaxf(a->x, b->x), c->x);
	miny = fminf(fminf(a->y, b->y), c->y); maxy = fmaxf(fmaxf(a->y, b->y), c->y);
	x0 = (int)ceilf(minx); x1 = (int)floorf(maxx); y0 = (int)ceilf(miny); y1 = (int)floorf(maxy);
	if (x0 < d->cx0) x0 = d->cx0;
	if (y0 < d->cy0) y0 = d->cy0;
	if (x1 > d->cx1 - 1) x1 = d->cx1 - 1;
	if (y1 > d->cy1 - 1) y1 = d->cy1 - 1;
	if (x0 > x1 || y0 > y1) return;
	ia = 1.0f / area;
	{ /* depth's slope (screen space): the slope-scaled bias */
		float e1x = v[1]->x - v[0]->x, e1y = v[1]->y - v[0]->y, e2x = v[2]->x - v[0]->x, e2y = v[2]->y - v[0]->y, z1 = v[1]->z - v[0]->z, z2 = v[2]->z - v[0]->z;
		dzdx = (z1 * e2y - z2 * e1y) * ia; dzdy = (z2 * e1x - z1 * e2x) * ia;
		if (d->slope != 0.0f) zb += d->slope * fmaxf(fabsf(dzdx), fabsf(dzdy));
	}
	x->face = face;
	/* blocks of 4 quads in a row (8x2 pixels): the interpreter's 16 lanes; lane l at (px + LX(l), py + LY(l)) */
#define LX(l_) (2 * ((l_) >> 2) + ((l_) & 1))
#define LY(l_) (((l_) >> 1) & 1)
	for (py = y0 & ~1; py <= y1; py += 2) {
		if (((py >> 1) % nth) != tid) continue;
		for (px = x0 & ~1; px <= x1; px += 8) {
			float w0[NL], w1[NL], w2[NL], zz[NL];
			u32 cov = 0, pass = 0;
			for (l = 0; l < NL; l++) {
				int qx = px + LX(l), qy = py + LY(l);
				float sx = (float)qx, sy = (float)qy;
				/* edge functions (clockwise on the screen, y down): inside when all >= 0; on an edge only its top / left */
				float e0 = (v[2]->x - v[1]->x) * (sy - v[1]->y) - (v[2]->y - v[1]->y) * (sx - v[1]->x);
				float e1 = (v[0]->x - v[2]->x) * (sy - v[2]->y) - (v[0]->y - v[2]->y) * (sx - v[2]->x);
				float e2 = (v[1]->x - v[0]->x) * (sy - v[0]->y) - (v[1]->y - v[0]->y) * (sx - v[0]->x);
				int in0 = e0 > 0 || (e0 == 0 && ((v[2]->y - v[1]->y) < 0 || ((v[2]->y == v[1]->y) && (v[2]->x - v[1]->x) > 0)));
				int in1 = e1 > 0 || (e1 == 0 && ((v[0]->y - v[2]->y) < 0 || ((v[0]->y == v[2]->y) && (v[0]->x - v[2]->x) > 0)));
				int in2 = e2 > 0 || (e2 == 0 && ((v[1]->y - v[0]->y) < 0 || ((v[1]->y == v[0]->y) && (v[1]->x - v[0]->x) > 0)));
				/* (each edge function is twice the area of the edge and the point: the barycentric weights over the triangle's) */
				w0[l] = e0 * ia; w1[l] = e1 * ia; w2[l] = e2 * ia;
				if (in0 && in1 && in2 && qx >= x0 && qx <= x1 && qy >= y0 && qy <= y1) cov |= 1u << l;
				zz[l] = w0[l] * v[0]->z + w1[l] * v[1]->z + w2[l] * v[2]->z + zb;
			}
			if (!cov) continue;
			/* early depth / stencil: only when the shader cannot change the outcome */
			pass = cov;
			if (d->ds && (d->zenable || d->stencil) && !d->pe.p->writes_depth && !d->pe.p->kills && !d->alphatest && !d->stencil) {
				SwLevel *D = d->ds;
				for (l = 0; l < NL; l++) if (pass & (1u << l)) {
					u32 qx = (u32)(px + LX(l)), qy = (u32)(py + LY(l));
					if (qx >= D->w || qy >= D->h) continue;
					if (d->zenable && !zcmp(d->zfunc, zz[l], ((float *)D->px)[(size_t)qy * D->w + qx])) pass &= ~(1u << l);
				}
				if (!pass) continue;
			}
			/* the pixel shader */
			if (d->ps_needed) {
				for (j = 0; j < d->nvar; j++) {
					float (*dst)[NL] = x->in[d->var_reg[j]];
					for (l = 0; l < NL; l++) {
						float q = w0[l] * v[0]->q + w1[l] * v[1]->q + w2[l] * v[2]->q, iq = q != 0.0f ? 1.0f / q : 0.0f;
						for (k = 0; k < 4; k++) dst[k][l] = (w0[l] * v[0]->v[j][k] + w1[l] * v[1]->v[j][k] + w2[l] * v[2]->v[j][k]) * iq;
					}
				}
				if (d->pe.p->uses_vpos) for (l = 0; l < NL; l++) { x->vpos[0][l] = (float)(px + LX(l)); x->vpos[1][l] = (float)(py + LY(l)); x->vpos[2][l] = zz[l]; x->vpos[3][l] = 1.0f; }
				x->kill = 0;
				for (l = 0; l < NL; l++) x->od[l] = zz[l];
				memset(x->oc, 0, sizeof x->oc);
				run(&d->pe, x, LFULL);
				pass &= ~x->kill;
				if (d->pe.p->writes_depth) for (l = 0; l < NL; l++) zz[l] = clamp01(x->od[l]);
				if (d->alphatest) for (l = 0; l < NL; l++) if ((pass & (1u << l)) && !zcmp(d->afunc, clamp01(x->oc[0][3][l]), d->aref)) pass &= ~(1u << l);
			}
			for (l = 0; l < NL; l++) {
				u32 qx = (u32)(px + LX(l)), qy = (u32)(py + LY(l));
				if (!(pass & (1u << l))) continue;
				if (d->ds && (d->zenable || d->stencil) && qx < d->ds->w && qy < d->ds->h) {
					SwLevel *D = d->ds;
					size_t i = (size_t)qy * D->w + qx;
					float *zp = (float *)D->px + i;
					int zok = !d->zenable || zcmp(d->zfunc, zz[l], *zp);
					if (d->stencil && D->stencil) {
						int back = d->twosided && face < 0;
						u32 sv = D->stencil[i], func = back ? d->bfunc : d->sfunc, ok = zcmp(func, (float)(d->ref & d->smask), (float)(sv & d->smask)), nv;
						if (!ok) nv = sop(back ? d->bfail : d->sfail, sv, d->ref);
						else if (!zok) nv = sop(back ? d->bzfail : d->szfail, sv, d->ref);
						else nv = sop(back ? d->bpass : d->spass, sv, d->ref);
						D->stencil[i] = (u8)((sv & ~d->swmask) | (nv & d->swmask));
						if (!ok) continue;
					}
					if (!zok) continue;
					if (d->zwrite && d->zenable) *zp = zz[l];
				}
				if (d->ps_needed) for (k = 0; k < (int)d->nrt; k++) if (d->rt[k] && d->wmask[k] && qx < d->rt[k]->w && qy < d->rt[k]->h) {
					float col[4];
					for (j = 0; j < 4; j++) col[j] = x->oc[k][j][l];
					put_color(d, k, qx, qy, col);
				}
			}
		}
	}
#undef LX
#undef LY
}

/* ---- the targets of a surface: (image, face, level) */
static SwLevel *surface_level(Obj *s, SwImg **imo) {
	Obj *t = s;
	u32 face = 0, l = 0;
	SwImg *im;
	SwLevel *L;
	if (s->parent) { t = obj_of(s->parent); if (!t) return 0; face = s->face; l = s->level; }
	im = img_of(t);
	if (!im || face >= im->faces || l >= im->levels) return 0;
	L = level_ready(t, im, face, l);
	if (imo) *imo = im;
	return L;
}

/* ---- worker threads (a large draw's quad rows split between them) */
typedef struct { float x, y, z, w; float v[MAXVAR][4]; } CV; /* a clip-space vertex */
typedef struct { SV v[3]; float face; } Tri;
static Tri *tris;
static size_t ntris, captris;
static int nthreads = -1;
static pthread_t workers[16];
static pthread_mutex_t wmu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wgo = PTHREAD_COND_INITIALIZER, wdone = PTHREAD_COND_INITIALIZER;
static unsigned wgen;
static int wleft;
static const DrawSt *wdraw;
static Ctx *wctx[17];
static void (*wjob)(int tid, int nth); /* (the pool's job: a draw's rows (raster_job) or its vertices (vs_job)) */
static void raster_all(const DrawSt *d, int tid, int nth) {
	size_t k;
	Ctx *x = wctx[tid];
	for (k = 0; k < ntris; k++) raster_tri(d, &tris[k].v[0], &tris[k].v[1], &tris[k].v[2], tris[k].face, tid, nth, x);
}
static void *worker(void *arg) {
	int tid = (int)(intptr_t)arg;
	unsigned seen = 0;
	sw_thread_name("xrc-sw");
	for (;;) {
		pthread_mutex_lock(&wmu);
		while (wgen == seen) pthread_cond_wait(&wgo, &wmu);
		seen = wgen;
		pthread_mutex_unlock(&wmu);
		wjob(tid, nthreads);
		pthread_mutex_lock(&wmu);
		if (--wleft == 0) pthread_cond_signal(&wdone);
		pthread_mutex_unlock(&wmu);
	}
	return 0;
}
static void threads_init(void) {
	const char *e = xrc_getenv("XRC_SW_THREADS");
	int k, n;
	if (nthreads > 0) return;
	n = e ? atoi(e) : sw_ncpu() - 1;
	if (n < 1) n = 1;
	if (n > 16) n = 16;
	if (!e && n > 8) n = 8;
	nthreads = n;
	for (k = 0; k <= n; k++) wctx[k] = (Ctx *)calloc(1, sizeof(Ctx));
	for (k = 1; k < n; k++) pthread_create(&workers[k], 0, worker, (void *)(intptr_t)k);
	SWLOG("xrc: sw: software renderer, %d thread%s\n", n, n == 1 ? "" : "s");
}
/* the job on every thread of the pool, this one too (as thread 0); back once all are done */
static void pool_run(void (*job)(int, int)) {
	pthread_mutex_lock(&wmu);
	wjob = job; wleft = nthreads - 1; wgen++;
	pthread_cond_broadcast(&wgo);
	pthread_mutex_unlock(&wmu);
	job(0, nthreads);
	pthread_mutex_lock(&wmu);
	while (wleft) pthread_cond_wait(&wdone, &wmu);
	pthread_mutex_unlock(&wmu);
}
static void raster_job(int tid, int nth) { raster_all(wdraw, tid, nth); }
static void raster_run(const DrawSt *d, double area) {
	int k;
	if (nthreads <= 1 || area < 16384.0) { raster_all(d, 0, 1); return; }
	for (k = 0; k < nthreads; k++) memcpy(wctx[k]->in, wctx[0]->in, sizeof wctx[0]->in); /* (inputs no vertex gives: 0) */
	wdraw = d;
	pool_run(raster_job);
}

/* A large draw's rasterizing without the GIL: once its vertices are shaded and its textures decoded, it reads only
 * the renderer's own memory, so the game's other threads run meanwhile -- the loader most, which otherwise had the
 * GIL only between frames (a slow machine's main thread is busy rasterizing nearly all of a frame: the opening's
 * loading took minutes in the browser, 2026-12-04). sw_mu: the backend's other entry points (another thread's texture
 * lock or release) wait for it. */
static pthread_mutex_t sw_mu = PTHREAD_MUTEX_INITIALIZER;
static void raster_unlocked(const DrawSt *d, double area) {
	int g = area >= 8192.0 && xrc_gil_held();
	pthread_mutex_lock(&sw_mu);
	if (g) xrc_gil_release();
	raster_run(d, area);
	pthread_mutex_unlock(&sw_mu);
	if (g) xrc_gil_acquire();
}

/* ---- clipping (clip space: z >= 0, z <= w, a guard band in x and y) and the screen */
static int clip_poly(CV *in, int n, CV *out, int nvar) {
	static const float pl[6][4] = {{0, 0, 1, 0}, {0, 0, -1, 1}, {1, 0, 0, 16}, {-1, 0, 0, 16}, {0, 1, 0, 16}, {0, -1, 0, 16}};
	CV buf[2][24], *src = in, *dst;
	int p, k, m, j, c;
	for (p = 0; p < 6; p++) {
		dst = buf[p & 1];
		m = 0;
		for (k = 0; k < n && m < 22; k++) {
			const CV *a = &src[k], *b = &src[(k + 1) % n];
			float da = pl[p][0] * a->x + pl[p][1] * a->y + pl[p][2] * a->z + pl[p][3] * a->w, db = pl[p][0] * b->x + pl[p][1] * b->y + pl[p][2] * b->z + pl[p][3] * b->w;
			if (da >= 0) dst[m++] = *a;
			if ((da >= 0) != (db >= 0)) {
				float t = da / (da - db);
				CV *o = &dst[m++];
				o->x = a->x + (b->x - a->x) * t; o->y = a->y + (b->y - a->y) * t; o->z = a->z + (b->z - a->z) * t; o->w = a->w + (b->w - a->w) * t;
				for (j = 0; j < nvar; j++) for (c = 0; c < 4; c++) o->v[j][c] = a->v[j][c] + (b->v[j][c] - a->v[j][c]) * t;
			}
		}
		n = m;
		src = dst;
		if (n < 3) return 0;
	}
	memcpy(out, src, sizeof(CV) * (size_t)n);
	return n;
}
static inline void to_screen(const DrawSt *d, const CV *c, SV *s, int nvar) {
	float q = 1.0f / c->w;
	int j, k;
	s->x = d->vpx + (c->x * q + 1.0f) * d->vpw * 0.5f;
	s->y = d->vpy + (1.0f - c->y * q) * d->vph * 0.5f;
	s->z = d->minz + c->z * q * (d->maxz - d->minz);
	s->q = q;
	for (j = 0; j < nvar; j++) for (k = 0; k < 4; k++) s->v[j][k] = c->v[j][k] * q;
}
static double tri_add(const DrawSt *d, const Vtx *a, const Vtx *b, const Vtx *c) {
	CV in[3], out[24];
	const Vtx *v[3] = {a, b, c};
	int k, n, j;
	double area_sum = 0;
	int inside = 1;
	for (k = 0; k < 3; k++) {
		in[k].x = v[k]->pos[0]; in[k].y = v[k]->pos[1]; in[k].z = v[k]->pos[2]; in[k].w = v[k]->pos[3];
		memcpy(in[k].v, v[k]->v, sizeof(float) * 4 * (size_t)d->nvar);
		if (!(in[k].z >= 0 && in[k].z <= in[k].w && fabsf(in[k].x) <= 16 * in[k].w && fabsf(in[k].y) <= 16 * in[k].w && in[k].w > 0)) inside = 0;
	}
	if (inside) { memcpy(out, in, sizeof in); n = 3; }
	else n = clip_poly(in, 3, out, d->nvar);
	for (k = 1; k + 1 < n; k++) {
		SV s0, s1, s2;
		float area;
		to_screen(d, &out[0], &s0, d->nvar); to_screen(d, &out[k], &s1, d->nvar); to_screen(d, &out[k + 1], &s2, d->nvar);
		area = (s1.x - s0.x) * (s2.y - s0.y) - (s2.x - s0.x) * (s1.y - s0.y);
		if (!(area != 0.0f)) continue;
		/* D3D9: CW (2) culls the clockwise ones, CCW (3, the default) the counter-clockwise (on the screen, y down: area > 0 is clockwise) */
		if ((d->cull == 2 && area > 0) || (d->cull == 3 && area < 0)) continue;
		if (ntris == captris) { captris = captris ? captris * 2 : 1024; tris = (Tri *)realloc(tris, captris * sizeof(Tri)); }
		tris[ntris].v[0] = s0; tris[ntris].v[1] = s1; tris[ntris].v[2] = s2;
		tris[ntris].face = area > 0 ? 1.0f : -1.0f;
		ntris++;
		area_sum += fabs(area) * 0.5;
		(void)j;
	}
	return area_sum;
}

/* ---- programs of the shader objects */
static Prog *prog_of(Obj *o) {
	Prog *p = (Prog *)o->host;
	if (!p) {
		p = prog_decode((const u32 *)(xrc_mem + o->mem), o->size / 4);
		if (p->bad) SWLOG("xrc: sw: shader %08x not interpreted (its draws are skipped)\n", o->guest);
		o->host = p;
		o->host_owned = 1;
	}
	return p->bad ? 0 : p;
}
static void consts_of(const Prog *p, const float *dc, u32 n, float out[256][4]) {
	u32 k;
	memcpy(out, dc, sizeof(float) * 4 * n);
	if (n < 256) memset(out[n], 0, sizeof(float) * 4 * (256 - n));
	for (k = 0; k < 256; k++) if (p->hasdef[k]) memcpy(out[k], p->defc[k], 16);
}

static Vtx *verts;
static size_t capverts;
/* a draw's vertex shading: groups of 4 vertices, split between the pool's threads in blocks of VS_BLOCK groups when
 * there are many (a character: thousands) -- each thread with its own Ctx; the shader, its constants and the
 * textures only read */
#define VS_BLOCK 4
typedef struct { u32 reg, stream, off, type; } VsEl;
static struct {
	const Env *ve; const Prog *vs; const VsEl *el; u32 nel, method, first_v, vcount, inst, inst_streams, nvar;
	const u32 *a, *vs_out_of;
} vsj;
static void vs_groups(Ctx *x, u32 g0, u32 g1) {
	u32 i;
	for (i = g0 * NL; i < g1 * NL && i < vsj.vcount; i += NL) {
		u32 l, j, c;
		memset(x->in, 0, sizeof(V4) * 16);
		for (l = 0; l < NL; l++) {
			u32 vi = vsj.first_v + i + l;
			if (i + l >= vsj.vcount) break;
			for (j = 0; j < vsj.nel; j++) {
				u32 s = vsj.el[j].stream, addr, stride, lim;
				float f[4];
				if (vsj.method >= 2) { if (s != 0) continue; addr = vsj.method == 2 ? vsj.a[2] : vsj.a[6]; stride = vsj.method == 2 ? vsj.a[3] : vsj.a[7]; lim = 0; }
				else {
					Obj *vb = dev_vb(s);
					if (!vb || vb->kind != K_VB || !vb->mem) continue;
					addr = vb->mem + dev.stream[s][1]; stride = dev.stream[s][2]; lim = vb->mem + vb->size;
				}
				addr += ((vsj.inst_streams >> s) & 1 ? vsj.inst : vi) * stride + vsj.el[j].off;
				if (lim && addr + 16 > lim && addr + 4 > lim) continue;
				decl_read(vsj.el[j].type, xrc_mem + addr, f);
				for (c = 0; c < 4; c++) x->in[vsj.el[j].reg][c][l] = f[c];
			}
		}
		memset(x->o, 0, sizeof x->o);
		for (l = 0; l < NL; l++) x->o[vsj.vs->pos_out][3][l] = 1.0f;
		run(vsj.ve, x, LFULL);
		for (l = 0; l < NL && i + l < vsj.vcount; l++) {
			Vtx *o = &verts[i + l];
			for (c = 0; c < 4; c++) o->pos[c] = x->o[vsj.vs->pos_out][c][l];
			for (j = 0; j < vsj.nvar; j++) for (c = 0; c < 4; c++) o->v[j][c] = x->o[vsj.vs_out_of[j]][c][l];
		}
	}
}
static void vs_job(int tid, int nth) {
	u32 ng = (vsj.vcount + NL - 1) / NL, nb = (ng + VS_BLOCK - 1) / VS_BLOCK, b;
	for (b = (u32)tid; b < nb; b += (u32)nth) vs_groups(wctx[tid], b * VS_BLOCK, (b + 1) * VS_BLOCK);
}
static u64 nskipped;
static void skip_note(const char *why) { if (nskipped++ < 16) SWLOG("xrc: sw: a draw skipped: %s\n", why); }

static void sw_draw(int method, const u32 *a) {
	static DrawSt D;
	DrawSt *d = &D;
	u32 type = a[0], np, nv, base_vertex = 0, first = 0, nidx = 0, min_index = 0, k, inst, ninst = 1, inst_streams = 0, isz = 2, idata = 0;
	int indexed = method == 1 || method == 3;
	Obj *vso = dev_vs(), *pso = dev_ps(), *decl = dev_decl();
	Prog *vs, *ps;
	Env ve;
	VsEl el[16];
	u32 nel = 0, vin_zero = 0, vs_out_of[MAXVAR];
	Ctx *x;
	double area = 0;
	threads_init();
	x = wctx[0];
	switch (method) {
	case 0: np = a[2]; nv = vcount_sw(type, np); first = a[1]; break;
	case 1: np = a[5]; nidx = vcount_sw(type, np); base_vertex = a[1]; min_index = a[2]; nv = a[3]; first = a[4]; break;
	case 2: np = a[1]; nv = vcount_sw(type, np); break;
	default: np = a[3]; nidx = vcount_sw(type, np); min_index = a[1]; nv = a[2]; isz = a[5] == 102 ? 4 : 2; idata = a[4]; break;
	}
	if (!np || !nv) return;
	if (type == 1) { skip_note("points"); return; }
	if (type == 2 || type == 3) { skip_note("lines"); return; }
	if (!vso || !pso || !decl) { skip_note("no shaders / declaration (fixed function)"); return; }
	if (!(vs = prog_of(vso)) || !(ps = prog_of(pso))) return;
	if (vs->ps || !ps->ps) return;
	if (method == 1 && (dev.freq[0] & 0x40000000u)) {
		ninst = dev.freq[0] & 0x3fffffffu;
		if (!ninst) ninst = 1;
		for (k = 1; k < 15; k++) if (dev.freq[k] & 0x80000000u) inst_streams |= 1u << k;
	}
	memset(d, 0, sizeof(DrawSt) - sizeof d->pc - sizeof d->tex);
	/* targets */
	for (k = 0; k < 4; k++) {
		Obj *s = dev_rt(k);
		SwImg *im = 0;
		SwLevel *L = s ? surface_level(s, &im) : 0;
		u32 wm = k == 0 ? dev.rs[168] : dev.rs[189 + k];
		if (!L || !(ps->oc_mask & (1u << k))) continue;
		d->rt[k] = L; d->rt_im[k] = im; d->wmask[k] = wm & 15;
		if (k + 1 > d->nrt) d->nrt = k + 1;
		L->valid = 1; L->rendered = 1;
	}
	if (dev_ds()) {
		SwImg *im = 0;
		SwLevel *L = surface_level(dev_ds(), &im);
		if (L && im->st == ST_DEPTH) d->ds = L;
	}
	if (d->rt[0]) { d->tw = d->rt[0]->w; d->th = d->rt[0]->h; }
	else if (d->ds) { d->tw = d->ds->w; d->th = d->ds->h; }
	else return;
	/* state */
	d->vpx = (float)dev.vp[0]; d->vpy = (float)dev.vp[1]; d->vpw = (float)dev.vp[2]; d->vph = (float)dev.vp[3];
	d->minz = sw_f32(dev.vp[4]); d->maxz = sw_f32(dev.vp[5]);
	d->cx0 = (int)dev.vp[0]; d->cy0 = (int)dev.vp[1]; d->cx1 = d->cx0 + (int)dev.vp[2]; d->cy1 = d->cy0 + (int)dev.vp[3];
	if (dev.rs[174]) {
		if ((int)dev.scissor[0] > d->cx0) d->cx0 = (int)dev.scissor[0];
		if ((int)dev.scissor[1] > d->cy0) d->cy0 = (int)dev.scissor[1];
		if ((int)dev.scissor[2] < d->cx1) d->cx1 = (int)dev.scissor[2];
		if ((int)dev.scissor[3] < d->cy1) d->cy1 = (int)dev.scissor[3];
	}
	if (d->cx0 < 0) d->cx0 = 0;
	if (d->cy0 < 0) d->cy0 = 0;
	if (d->cx1 > (int)d->tw) d->cx1 = (int)d->tw;
	if (d->cy1 > (int)d->th) d->cy1 = (int)d->th;
	if (d->cx0 >= d->cx1 || d->cy0 >= d->cy1) return;
	d->zenable = dev.rs[7] != 0 && d->ds; d->zwrite = dev.rs[14] != 0; d->zfunc = dev.rs[23];
	d->cull = (int)dev.rs[22];
	d->stencil = dev.rs[52] != 0 && d->ds && d->ds->stencil;
	d->sfail = dev.rs[53]; d->szfail = dev.rs[54]; d->spass = dev.rs[55]; d->sfunc = dev.rs[56]; d->ref = dev.rs[57]; d->smask = dev.rs[58] & 255; d->swmask = dev.rs[59] & 255;
	d->twosided = dev.rs[185] != 0;
	d->bfail = dev.rs[186]; d->bzfail = dev.rs[187]; d->bpass = dev.rs[188]; d->bfunc = dev.rs[189];
	d->alphatest = dev.rs[15] != 0 && dev.rs[25] != 8; d->afunc = dev.rs[25]; d->aref = (dev.rs[24] & 255) / 255.0f;
	d->blend = dev.rs[27] != 0;
	d->sb = dev.rs[19]; d->db = dev.rs[20]; d->bop = dev.rs[171] ? dev.rs[171] : 1;
	d->sepalpha = dev.rs[206] != 0; d->sba = dev.rs[207]; d->dba = dev.rs[208]; d->bopa = dev.rs[209] ? dev.rs[209] : 1;
	{ u32 f = dev.rs[193]; d->bf[0] = ((f >> 16) & 255) / 255.0f; d->bf[1] = ((f >> 8) & 255) / 255.0f; d->bf[2] = (f & 255) / 255.0f; d->bf[3] = (f >> 24) / 255.0f; }
	d->srgbw = dev.rs[194] != 0;
	d->dbias = sw_f32(dev.rs[195]); d->slope = sw_f32(dev.rs[175]);
	if (!d->ds) d->zenable = d->stencil = 0;
	/* the pixel shader's inputs: the vertex shader's outputs of the same semantic */
	{
		u32 v, o;
		for (v = 0; v < 16 && d->nvar < MAXVAR; v++) if (ps->in_mask & (1u << v)) {
			for (o = 0; o < 12; o++) if ((vs->out_mask & (1u << o)) && vs->out_usage[o] == ps->in_usage[v] && vs->out_index[o] == ps->in_index[v]) break;
			if (o == 12) continue;
			d->var_reg[d->nvar] = (u8)v; vs_out_of[d->nvar] = o; d->nvar++;
		}
	}
	{ int any = 0; for (k = 0; k < d->nrt; k++) if (d->rt[k] && d->wmask[k]) any = 1; d->ps_needed = any || ps->kills || d->alphatest || ps->writes_depth; }
	if (!d->ps_needed && !(d->zenable && d->zwrite) && !d->stencil) return;
	/* constants, samplers */
	consts_of(ps, dev.psf, 224, d->pc);
	d->pe.p = ps; d->pe.c = (const float (*)[4])d->pc; d->pe.tex = d->tex;
	for (k = 0; k < 16; k++) { int j; for (j = 0; j < 4; j++) d->pe.ci[k][j] = ps->hasdefi[k] ? ps->defi[k][j] : dev.psi[k * 4 + j]; d->pe.cb[k] = ps->hasdefb[k] ? ps->defb[k] : dev.psb[k]; }
	for (k = 0; k < 16; k++) if (ps->samp[k]) tex_prepare(&d->tex[k], k, ps->samp[k]); else memset(&d->tex[k], 0, sizeof d->tex[k]);
	for (k = 16; k < 20; k++) if (vs->samp[k]) tex_prepare(&d->tex[k], k, vs->samp[k]); else memset(&d->tex[k], 0, sizeof d->tex[k]);
	{
		static float vc[256][4];
		consts_of(vs, dev.vsf, 256, vc);
		memset(&ve, 0, sizeof ve);
		ve.p = vs; ve.c = (const float (*)[4])vc; ve.tex = d->tex; ve.lod_explicit = 1;
		for (k = 0; k < 16; k++) { int j; for (j = 0; j < 4; j++) ve.ci[k][j] = vs->hasdefi[k] ? vs->defi[k][j] : dev.vsi[k * 4 + j]; ve.cb[k] = vs->hasdefb[k] ? vs->defb[k] : dev.vsb[k]; }
	}
	/* the declaration's elements for the vertex shader's inputs */
	{
		u32 v, e, ne = decl->size ? decl->size - 1 : 0;
		for (v = 0; v < 16; v++) if (vs->in_mask & (1u << v)) {
			for (e = 0; e < ne; e++) {
				u32 p = decl->mem + 8 * e;
				if (M8(p + 6) == vs->in_usage[v] && M8(p + 7) == vs->in_index[v] && M8(p + 4) <= 16) {
					el[nel].reg = v; el[nel].stream = M16(p); el[nel].off = M16(p + 2); el[nel].type = M8(p + 4);
					if (el[nel].stream < 16) nel++;
					break;
				}
			}
			if (e == ne) vin_zero |= 1u << v;
		}
	}
	if (vs->pos_out < 0) { skip_note("a vertex shader without a position"); return; }
	ntris = 0;
	for (inst = 0; inst < ninst; inst++) {
		u32 first_v = method == 1 ? base_vertex + min_index : method == 0 ? first : 0, vcount = method == 1 || method == 3 ? nv : nv, i;
		if (method == 3) first_v = 0, vcount = min_index + nv;
		if (vcount > 1u << 22) { skip_note("too many vertices"); return; }
		if (capverts < vcount) { capverts = vcount + 1024; free(verts); verts = (Vtx *)malloc(capverts * sizeof(Vtx)); }
		/* the vertex shader: 4 vertices at a time (many: on the pool's threads) */
		vsj.ve = &ve; vsj.vs = vs; vsj.el = el; vsj.nel = nel; vsj.method = (u32)method; vsj.first_v = first_v; vsj.vcount = vcount;
		vsj.inst = inst; vsj.inst_streams = inst_streams; vsj.nvar = (u32)d->nvar; vsj.a = a; vsj.vs_out_of = vs_out_of;
		if (nthreads > 1 && vcount >= NL * VS_BLOCK * 2u) pool_run(vs_job);
		else vs_groups(x, 0, (vcount + NL - 1) / NL);
		memset(x->in, 0, sizeof(V4) * 16); /* (the pixel shader's inputs no vertex gives: 0) */
		(void)i;
		(void)vin_zero;
		/* triangles */
		{
			u32 n = indexed ? nidx : nv, t, i0, i1, i2;
			const u8 *ib = 0;
			if (method == 1) {
				Obj *io = dev_ib();
				if (!io || !io->mem) { skip_note("no index buffer"); return; }
				isz = io->fmt == 102 ? 4 : 2;
				if ((unsigned long long)(first + nidx) * isz > io->size) { skip_note("indices past the buffer"); return; }
				ib = xrc_mem + io->mem + (size_t)first * isz;
			} else if (method == 3) ib = xrc_mem + idata;
#define IDX(k_) (ib ? (isz == 4 ? ((const u32 *)ib)[k_] : (u32)((const u16 *)ib)[k_]) - (method == 1 ? min_index : 0) : (u32)(k_))
			for (t = 0; t + 2 < n || (type == 6 && t + 2 < n); ) {
				if (type == 4) { i0 = IDX(t); i1 = IDX(t + 1); i2 = IDX(t + 2); t += 3; }
				else if (type == 5) { if (t & 1) { i0 = IDX(t + 1); i1 = IDX(t); } else { i0 = IDX(t); i1 = IDX(t + 1); } i2 = IDX(t + 2); t += 1; }
				else if (type == 6) { i0 = IDX(0); i1 = IDX(t + 1); i2 = IDX(t + 2); t += 1; }
				else break;
				if (i0 >= vcount || i1 >= vcount || i2 >= vcount) continue;
				area += tri_add(d, &verts[i0], &verts[i1], &verts[i2]);
			}
#undef IDX
		}
	}
	if (!ntris) return;
	raster_unlocked(d, area);
}

/* ============================================================================================ clears, copies */
static void clip_rect(int *x0, int *y0, int *x1, int *y1, u32 w, u32 h) {
	if (*x0 < 0) *x0 = 0;
	if (*y0 < 0) *y0 = 0;
	if (*x1 > (int)w) *x1 = (int)w;
	if (*y1 > (int)h) *y1 = (int)h;
}
static void fill_color(SwImg *im, SwLevel *L, int x0, int y0, int x1, int y1, u32 color, u32 wm) {
	int x, y;
	float c[4] = {((color >> 16) & 255) / 255.0f, ((color >> 8) & 255) / 255.0f, (color & 255) / 255.0f, (color >> 24) / 255.0f};
	clip_rect(&x0, &y0, &x1, &y1, L->w, L->h);
	for (y = y0; y < y1; y++) for (x = x0; x < x1; x++) {
		size_t i = (size_t)y * L->w + x;
		int k;
		if (im->st == ST_U32) {
			u32 *p = (u32 *)L->px + i, v = color;
			if (wm != 15) { u32 m = (wm & 1 ? 0xff0000u : 0) | (wm & 2 ? 0xff00u : 0) | (wm & 4 ? 0xffu : 0) | (wm & 8 ? 0xff000000u : 0); v = (*p & ~m) | (color & m); }
			*p = v;
		} else if (im->st == ST_F4) { float *p = (float *)L->px + i * 4; for (k = 0; k < 4; k++) if (wm & (1u << k)) p[k] = c[k]; }
	}
}
static void sw_clear(const u32 *a) {
	u32 n = a[0], rects = a[1], flags = a[2], color = a[3], st = a[5], k, r;
	float z = sw_f32(a[4]);
	int vx0 = (int)dev.vp[0], vy0 = (int)dev.vp[1], vx1 = vx0 + (int)dev.vp[2], vy1 = vy0 + (int)dev.vp[3];
	if (!(z >= 0.0f)) z = 0.0f; else if (z > 1.0f) z = 1.0f;
	if (dev.rs[174]) {
		if ((int)dev.scissor[0] > vx0) vx0 = (int)dev.scissor[0];
		if ((int)dev.scissor[1] > vy0) vy0 = (int)dev.scissor[1];
		if ((int)dev.scissor[2] < vx1) vx1 = (int)dev.scissor[2];
		if ((int)dev.scissor[3] < vy1) vy1 = (int)dev.scissor[3];
	}
	for (r = 0; r < (rects && n ? n : 1); r++) {
		int x0 = vx0, y0 = vy0, x1 = vx1, y1 = vy1;
		if (rects && n) {
			int rl = (int)M32(rects + 16 * r), rt = (int)M32(rects + 16 * r + 4), rr = (int)M32(rects + 16 * r + 8), rb = (int)M32(rects + 16 * r + 12);
			if (rl > x0) x0 = rl;
			if (rt > y0) y0 = rt;
			if (rr < x1) x1 = rr;
			if (rb < y1) y1 = rb;
		}
		if (x1 <= x0 || y1 <= y0) continue;
		if (flags & 1) for (k = 0; k < 4; k++) {
			Obj *s = dev_rt(k);
			SwImg *im = 0;
			SwLevel *L = s ? surface_level(s, &im) : 0;
			if (!L || im->st == ST_DEPTH) continue;
			fill_color(im, L, x0, y0, x1, y1, color, 15);
			L->valid = 1; L->rendered = 1;
		}
		if (flags & 6) {
			Obj *s = dev_ds();
			SwImg *im = 0;
			SwLevel *L = s ? surface_level(s, &im) : 0;
			int xx0 = x0, yy0 = y0, xx1 = x1, yy1 = y1, x, y;
			if (!L || im->st != ST_DEPTH) continue;
			clip_rect(&xx0, &yy0, &xx1, &yy1, L->w, L->h);
			for (y = yy0; y < yy1; y++) for (x = xx0; x < xx1; x++) {
				size_t i = (size_t)y * L->w + x;
				if (flags & 2) ((float *)L->px)[i] = z;
				if ((flags & 4) && L->stencil) L->stencil[i] = (u8)st;
			}
			L->valid = 1; L->rendered = 1;
		}
	}
}
static void rect_get(u32 g, u32 w, u32 h, int r[4]) {
	if (g) { r[0] = (int)M32(g); r[1] = (int)M32(g + 4); r[2] = (int)M32(g + 8); r[3] = (int)M32(g + 12); }
	else { r[0] = 0; r[1] = 0; r[2] = (int)w; r[3] = (int)h; }
}
/* StretchRect(src, srcRect, dst, dstRect, filter) */
static void sw_stretch(const u32 *a) {
	Obj *so = obj_of(a[0]), *dso = obj_of(a[2]);
	SwImg *si = 0, *di = 0;
	SwLevel *S, *Dl;
	int sr[4], dr[4], x, y;
	SampState ss;
	if (!so || !dso) return;
	S = surface_level(so, &si); Dl = surface_level(dso, &di);
	if (!S || !Dl || S == Dl) return;
	rect_get(a[1], S->w, S->h, sr); rect_get(a[3], Dl->w, Dl->h, dr);
	if (dr[2] <= dr[0] || dr[3] <= dr[1] || sr[2] <= sr[0] || sr[3] <= sr[1]) return;
	memset(&ss, 0, sizeof ss);
	ss.addr[0] = ss.addr[1] = ss.addr[2] = 3;
	for (y = dr[1] < 0 ? 0 : dr[1]; y < dr[3] && y < (int)Dl->h; y++) for (x = dr[0] < 0 ? 0 : dr[0]; x < dr[2] && x < (int)Dl->w; x++) {
		float u = (sr[0] + (x - dr[0] + 0.5f) * (float)(sr[2] - sr[0]) / (float)(dr[2] - dr[0])) / (float)S->w;
		float v = (sr[1] + (y - dr[1] + 0.5f) * (float)(sr[3] - sr[1]) / (float)(dr[3] - dr[1])) / (float)S->h;
		size_t i = (size_t)y * Dl->w + x;
		if (di->st == ST_DEPTH || si->st == ST_DEPTH) {
			if (di->st == ST_DEPTH && si->st == ST_DEPTH) {
				u32 sx = (u32)(u * S->w), sy = (u32)(v * S->h);
				if (sx >= S->w) sx = S->w - 1;
				if (sy >= S->h) sy = S->h - 1;
				((float *)Dl->px)[i] = ((float *)S->px)[(size_t)sy * S->w + sx];
				if (Dl->stencil && S->stencil) Dl->stencil[i] = S->stencil[(size_t)sy * S->w + sx];
			}
			continue;
		}
		{
			float c[4];
			sample_level(si, S, &ss, u, v, 0, a[4] >= 2 && (sr[2] - sr[0] != dr[2] - dr[0] || sr[3] - sr[1] != dr[3] - dr[1]), c);
			if (di->st == ST_U32) ((u32 *)Dl->px)[i] = (u32)(clamp01(c[3]) * 255.0f + 0.5f) << 24 | (u32)(clamp01(c[0]) * 255.0f + 0.5f) << 16 | (u32)(clamp01(c[1]) * 255.0f + 0.5f) << 8 | (u32)(clamp01(c[2]) * 255.0f + 0.5f);
			else memcpy((float *)Dl->px + i * 4, c, 16);
		}
	}
	Dl->valid = 1; Dl->rendered = 1;
}
static void sw_color_fill(const u32 *a) {
	Obj *s = obj_of(a[0]);
	SwImg *im = 0;
	SwLevel *L = s ? surface_level(s, &im) : 0;
	int r[4];
	if (!L || im->st == ST_DEPTH) return;
	rect_get(a[1], L->w, L->h, r);
	fill_color(im, L, r[0], r[1], r[2], r[3], a[2], 15);
	L->valid = 1; L->rendered = 1;
}
/* GetRenderTargetData(rt, dst): the render target into the system-memory surface's guest memory */
static u32 sw_rt_data(const u32 *a) {
	Obj *so = obj_of(a[0]), *dso = obj_of(a[1]);
	SwImg *si = 0, *di;
	SwLevel *S;
	u32 pitch, g;
	if (!so || !dso) return 0x8876086cu; /* D3DERR_INVALIDCALL */
	S = surface_level(so, &si);
	if (!S) return 0;
	g = surf_bits(dso, &pitch);
	if (dso->parent) { Obj *t = obj_of(dso->parent); if (t) { g = level_mem(t, dso->face, dso->level); pitch = pitch_of(t->fmt, dim(t->w, dso->level)); } }
	if (S->w == dim(dso->w, 0) || 1) level_encode(S, dso->fmt, si->st, g, pitch);
	if ((di = (SwImg *)dso->host) && !dso->parent && dso->kind == K_SURF) { di->lv[0][0].valid = 0; di->lv[0][0].rendered = 0; di->rt = 0; }
	return 0;
}
static void sw_locked(Obj *o, u32 face, u32 level, u32 off, u32 size) {
	SwImg *im;
	SwLevel *L;
	(void)off; (void)size;
	if (o->kind == K_VS || o->kind == K_PS || o->kind == K_VB || o->kind == K_IB) return;
	im = (SwImg *)o->host;
	if (!im || face >= 6 || level >= MAXLEVELS) return;
	L = &im->lv[face][level];
	if (L->rendered && L->px) { /* (the game reads what was rendered: written back first) */
		u32 g, pitch;
		if (o->kind == K_SURF) g = surf_bits(o, &pitch);
		else { g = level_mem(o, face, level); pitch = pitch_of(o->fmt, dim(o->w, level)); }
		level_encode(L, o->fmt, im->st, g, pitch);
	}
	L->valid = 0; L->rendered = 0;
	im->rt = 0; /* (from now on its guest memory holds it) */
}
static void sw_release(Obj *o) {
	void *h = o->host;
	o->host = 0;
	if (!h) return;
	if (o->kind == K_VS || o->kind == K_PS) { Prog *p = (Prog *)h; free(p->ins); free(p); return; }
	if (o->kind == K_TEX || o->kind == K_CUBE || o->kind == K_VTEX || o->kind == K_SURF) img_free((SwImg *)h);
}
static void sw_reset(void) {}

/* ============================================================================================ present */
/* the platform's (xrc_ps4.c, xrc_wasm.c): the finished frame, A8R8G8B8 rows; 0 when none (then PNG shots, XRC_SW_SHOT) */
__attribute__((weak)) int xrc_sw_show(const u32 *px, u32 w, u32 h, u32 pitch_px) { (void)px; (void)w; (void)h; (void)pitch_px; return 0; }
static u32 crc_tab[256];
static u32 crc32_(u32 c, const u8 *p, size_t n) {
	size_t k;
	if (!crc_tab[1]) { u32 i, j, v; for (i = 0; i < 256; i++) { v = i; for (j = 0; j < 8; j++) v = v & 1 ? 0xedb88320u ^ (v >> 1) : v >> 1; crc_tab[i] = v; } }
	c = ~c;
	for (k = 0; k < n; k++) c = crc_tab[(c ^ p[k]) & 255] ^ (c >> 8);
	return ~c;
}
static void be32(u8 *p, u32 v) { p[0] = (u8)(v >> 24); p[1] = (u8)(v >> 16); p[2] = (u8)(v >> 8); p[3] = (u8)v; }
static void png_chunk(FILE *f, const char *type, const u8 *data, u32 n) {
	u8 h[8];
	u32 c;
	be32(h, n); memcpy(h + 4, type, 4);
	fwrite(h, 1, 8, f);
	if (n) fwrite(data, 1, n, f);
	c = crc32_(0, (const u8 *)type, 4);
	c = crc32_(c, data, n);
	be32(h, c);
	fwrite(h, 1, 4, f);
}
/* a PNG of the frame (stored deflate blocks: no compressor needed) */
static void png_write(const char *path, const u32 *px, u32 w, u32 h, u32 pitch) {
	FILE *f = fopen(path, "wb");
	size_t raw = (size_t)h * (1 + 3 * (size_t)w), nblk = (raw + 65534) / 65535, z = 2 + raw + 5 * nblk + 4, o = 0, k;
	u8 *buf, *r, ihdr[13];
	u32 x, y, s1 = 1, s2 = 0;
	if (!f) return;
	buf = (u8 *)malloc(z);
	r = (u8 *)malloc(raw);
	for (y = 0; y < h; y++) {
		u8 *q = r + (size_t)y * (1 + 3 * (size_t)w);
		*q++ = 0;
		for (x = 0; x < w; x++) { u32 v = px[(size_t)y * pitch + x]; *q++ = (u8)(v >> 16); *q++ = (u8)(v >> 8); *q++ = (u8)v; }
	}
	buf[o++] = 0x78; buf[o++] = 0x01;
	for (k = 0; k < nblk; k++) {
		size_t n = raw - k * 65535 > 65535 ? 65535 : raw - k * 65535;
		buf[o++] = k + 1 == nblk ? 1 : 0;
		buf[o++] = (u8)n; buf[o++] = (u8)(n >> 8); buf[o++] = (u8)~n; buf[o++] = (u8)(~n >> 8);
		memcpy(buf + o, r + k * 65535, n);
		o += n;
	}
	for (k = 0; k < raw; k++) { s1 = (s1 + r[k]) % 65521; s2 = (s2 + s1) % 65521; }
	be32(buf + o, s2 << 16 | s1); o += 4;
	fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
	be32(ihdr, w); be32(ihdr + 4, h); ihdr[8] = 8; ihdr[9] = 2; ihdr[10] = ihdr[11] = ihdr[12] = 0;
	png_chunk(f, "IHDR", ihdr, 13);
	png_chunk(f, "IDAT", buf, (u32)o);
	png_chunk(f, "IEND", 0, 0);
	fclose(f);
	free(buf); free(r);
}
/* the in-game menu (F1, xrc_menu.c) over the picture (2026-12-17: the browser's build): xrc_theme.c's page, painted
 * once per change (xrc_menu_version) as the Vulkan backend's menu_page does, blended (its premultiplied RGBA) over a
 * copy of the back buffer -- the game's own surface untouched. XRC_MENU_STYLE=plain: none (no plain box here) */
static const u32 *sw_menu_over(const u32 *px, u32 w, u32 h) {
	static u32 *page, *out, pw, ph;
	static unsigned ver = ~0u;
	static int theme = -1;
	XrcMenuPage pg;
	size_t i, n = (size_t)w * h;
	if (w < 64 || h < 64 || !xrc_menu_is_open()) return px;
	if (theme < 0) theme = xrc_theme_ready();
	if (!theme) return px;
	if (pw != w || ph != h) {
		free(page); free(out);
		page = (u32 *)malloc(n * 4); out = (u32 *)malloc(n * 4);
		pw = w; ph = h; ver = ~0u;
		if (!page || !out) { free(page); free(out); page = out = 0; pw = ph = 0; return px; }
	}
	if (xrc_menu_version() != ver) {
		unsigned v = xrc_menu_version();
		if (!xrc_menu_page(&pg)) return px;
		xrc_theme_paint((unsigned *)page, (int)w, (int)h, &pg);
		ver = v;
	}
	for (i = 0; i < n; i++) {
		u32 s = page[i], d = px[i], a = s >> 24, ia = 255 - a;
		u32 r = (s & 0xffu) + (((d >> 16) & 0xffu) * ia + 127) / 255, g = ((s >> 8) & 0xffu) + (((d >> 8) & 0xffu) * ia + 127) / 255,
		    b = ((s >> 16) & 0xffu) + ((d & 0xffu) * ia + 127) / 255;
		out[i] = 0xff000000u | (r > 255 ? 255 : r) << 16 | (g > 255 ? 255 : g) << 8 | (b > 255 ? 255 : b); /* (page RGBA, picture BGRA) */
	}
	return out;
}
static void sw_present(void) {
	Obj *bb = obj_of(dev.backbuf);
	SwImg *im = 0;
	SwLevel *L = bb ? surface_level(bb, &im) : 0;
	static u64 frame;
	frame++;
	if (!L || im->st != ST_U32) return;
	xrc_sw_show(sw_menu_over((const u32 *)L->px, L->w, L->h), L->w, L->h, L->w);
	{ /* XRC_SW_SHOT=N,M,... (frames) or every:N: PNGs shot_<frame>.png in XRC_SW_SHOT_DIR (default .) */
		static const char *shots;
		static int init;
		static u64 every;
		const char *dir;
		char path[1024];
		int want = 0;
		if (!init) { init = 1; shots = xrc_getenv("XRC_SW_SHOT"); if (shots && !strncmp(shots, "every:", 6)) every = strtoull(shots + 6, 0, 10); }
		if (!shots) return;
		if (every) want = frame % every == 0;
		else { const char *p = shots; while (*p) { char *e; u64 n = strtoull(p, &e, 10); if (e == p) break; if (n == frame) want = 1; p = *e ? e + 1 : e; } }
		if (!want) return;
		dir = xrc_getenv("XRC_SW_SHOT_DIR");
		snprintf(path, sizeof path, "%s/shot_%05llu.png", dir ? dir : ".", (unsigned long long)frame);
		png_write(path, (const u32 *)L->px, L->w, L->h, L->w);
		SWLOG("xrc: sw: frame %llu -> %s\n", (unsigned long long)frame, path);
	}
}

/* (the entry points other threads may call while a draw rasterizes without the GIL: after it) */
static void sw_clear_l(const u32 *a) { pthread_mutex_lock(&sw_mu); sw_clear(a); pthread_mutex_unlock(&sw_mu); }
static void sw_locked_l(Obj *o, u32 face, u32 level, u32 off, u32 size) { pthread_mutex_lock(&sw_mu); sw_locked(o, face, level, off, size); pthread_mutex_unlock(&sw_mu); }
static void sw_release_l(Obj *o) { pthread_mutex_lock(&sw_mu); sw_release(o); pthread_mutex_unlock(&sw_mu); }
static void sw_stretch_l(const u32 *a) { pthread_mutex_lock(&sw_mu); sw_stretch(a); pthread_mutex_unlock(&sw_mu); }
static void sw_color_fill_l(const u32 *a) { pthread_mutex_lock(&sw_mu); sw_color_fill(a); pthread_mutex_unlock(&sw_mu); }
static u32 sw_rt_data_l(const u32 *a) { u32 r; pthread_mutex_lock(&sw_mu); r = sw_rt_data(a); pthread_mutex_unlock(&sw_mu); return r; }
/* XRC_SW_STATS=1: every 60 frames, the frame time and the part of it in the draws (where a frame's time goes) */
static int sw_stats = -1;
static double st_draw_ms, st_last, st_acc, st_n, st_ndraw;
static double sw_ms(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec * 1e3 + ts.tv_nsec * 1e-6; }
static void sw_draw_t(int method, const u32 *a) {
	double t0;
	if (sw_stats < 0) sw_stats = xrc_getenv("XRC_SW_STATS") && atoi(xrc_getenv("XRC_SW_STATS")) ? 1 : 0;
	if (!sw_stats) { sw_draw(method, a); return; }
	t0 = sw_ms();
	sw_draw(method, a);
	st_draw_ms += sw_ms() - t0;
	st_ndraw++;
}
static void sw_present_t(void) {
	double t = sw_ms();
	sw_present();
	if (sw_stats <= 0) return;
	if (st_last) { st_acc += t - st_last; st_n++; }
	st_last = t;
	if (st_n >= 30) {
		char b[256];
		snprintf(b, sizeof b, "xrc: sw: %.2f fps: %.1f ms/frame, draws %.1f ms/frame (%.0f%%), %.0f draws/frame\n", st_n * 1000.0 / st_acc, st_acc / st_n, st_draw_ms / st_n,
		         100.0 * st_draw_ms / st_acc, st_ndraw / st_n);
		SWLOG("%s", b);
#ifdef __EMSCRIPTEN__
		MAIN_THREAD_EM_ASM({ console.log(UTF8ToString($0)); }, b); /* (the page's console: tools see it) */
#endif
		st_acc = st_n = st_draw_ms = st_ndraw = 0;
	}
}
static const D3Backend sw_be = {sw_draw_t, sw_clear_l, sw_present_t, sw_locked_l, sw_release_l, sw_stretch_l, sw_color_fill_l, sw_rt_data_l, sw_reset};
#ifdef XRC_WGPU
const D3Backend *sw_be_init(void) { /* (the browser's build: wg_d3d9.c's d3_be_init picks WebGPU or this) */
#else
const D3Backend *d3_be_init(void) {
#endif
	int k;
	for (k = 0; k < 256; k++) srgb_lut[k] = srgb_dec(k / 255.0f);
	threads_init();
	return &sw_be;
}
#endif /* XRC_SWR */
