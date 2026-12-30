/* wg_d3d9.c -- the browser build's GPU renderer: the D3D9 HLE (hle_d3d9.c's D3Backend) drawn with WebGPU
 * (tools/xrc_build.sh wasm: -DXRC_WGPU). The software renderer (sw_d3d9.c) stays the fallback: a browser without
 * WebGPU (or the page's ?XRC_GPU=sw) gets that one (d3_be_init below).
 *
 * WebGPU's objects live on the page's own thread (its canvas is there, and only a thread that returns to the browser
 * gets its promises and presents), the game's draws come from a worker. So this side -- on the game's thread, under the
 * GIL as every backend call -- does all the D3D9 work (state, formats, shaders to WGSL by wg_sm3.c, the caches of
 * pipelines, samplers, bind groups) and writes commands into a buffer in the shared memory; at each Present (or when
 * the buffer fills) the batch is handed to the page's thread, whose executor (src/runtime/wasm/xrc_wgpu.js) makes the
 * WebGPU calls. Two batches alternate: the game fills one while the page runs the other.
 *
 * Each batch: commands (u32 words, op | words << 8) and a data area (bytes: constants, vertices and indices streamed
 * by the draws, texture and buffer uploads, WGSL text). The executor writes the whole data area into its ring buffer
 * (one writeBuffer) and then records the commands into one encoder -- uploads are copies from the ring, so they stay
 * in order with the draws -- and submits it.
 *
 * As vk_d3d9.c (the reference for the D3D state): D3D9's pixel centres and viewport in the vertex shader (wg_sm3.h
 * header fix), the alpha test in the pixel shader, fans as lists, NVIDIA's ATOC / ATI's A2M1 hair hack as a test at 0.5,
 * formats WebGPU lacks converted at upload to B8G8R8A8 (cv_*), DXT as BC (decoded when the GPU has no BC, or the size
 * is not whole blocks). Not done: multisampling, point sprites, user clip planes, sRGB, wireframe, LOD bias. */
#if defined(XRC_SWR) && defined(XRC_WGPU) && defined(__EMSCRIPTEN__)
#include "hle_d3d9.h"
#include "wg_sm3.h"
#include "xrc_env.h"
#include "xrc_mem.h"
#include "xrc_menu.h"
#include "xrc_theme.h"
#include <emscripten.h>
#include <math.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifndef FOURCC
#define FOURCC(a, b, c, d) ((u32)(a) | (u32)(b) << 8 | (u32)(c) << 16 | (u32)(d) << 24)
#endif
/* (logs also on the page's own console: a worker's stderr is in the worker's, which page tools may not see) */
static void wlog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#define WLOG(...) wlog(__VA_ARGS__)
const D3Backend *sw_be_init(void); /* (sw_d3d9.c: the software renderer) */

static void wlog(const char *fmt, ...) {
	char b[1024];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(b, sizeof b, fmt, ap);
	va_end(ap);
	xrc_log("%s", b);
	MAIN_THREAD_EM_ASM({ console.log(UTF8ToString($0)); }, b);
}
static double now_ms(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec * 1e3 + ts.tv_nsec * 1e-6; }
static inline float f32(u32 b) { float f; memcpy(&f, &b, 4); return f; }
static inline u32 fbits(float f) { u32 b; memcpy(&b, &f, 4); return b; }

/* ============================================================================================ the command stream */
enum {
	C_TEX = 1, C_TEX_FREE, C_VIEW, C_BUF, C_BUF_FREE, C_COPY_B2B, C_COPY_B2T, C_COPY_T2T, C_SAMPLER, C_MODULE, C_BGL,
	C_PIPELINE, C_BINDGROUP, C_BINDGROUP_FREE, C_PASS, C_PASS_END, C_DRAW, C_PRESENT, C_READBACK, C_VIEW_FREE
};
/* the WebGPU texture formats (xrc_wgpu.js WF) */
enum { WF_NONE, WF_BGRA8, WF_RGBA8, WF_RGB10A2, WF_R16F, WF_RG16F, WF_RGBA16F, WF_R32F, WF_RG32F, WF_RGBA32F,
       WF_BC1, WF_BC2, WF_BC3, WF_BC5, WF_D24S8, WF_D24, WF_D16, WF_D32F, WF_D32FS8 };
#define RING (40u << 20)          /* the data area of a batch (the executor's ring buffer is this + slack) */
#define UBO_VS (32 + 512 + 4096)  /* the uniform blocks (wg_sm3.h): header, i, b, c */
#define UBO_PS (32 + 512 + 3584)

typedef struct {
	u32 *cmd; u32 ncmd, cmdcap;
	unsigned char *data; u32 ndata;
} Batch;
static Batch bt[2];
static int bcur;
static u32 batch_gen = 1; /* (counts the batches handed over) */
/* the words the executor and this side share: [0..1] a batch busy (set here, cleared when run), [2] frames in flight,
 * [3] read-back done, [4] the device lost */
static _Atomic int ctl[8];
static int have_bc, have_f32blend, have_d32s8;
static int stats_on;
static struct { double draws, skipped, flushes, data, pipes, bgs, uploads, tex_bytes, frames, wait_ms, be_ms, feedback, dsmis, bew_ms; } st;
/* (xrc_thread.c, for the stats: threads queued for the GIL -- the backend's time with some waiting -- and the main
 * thread's blocked waits and slice-end hand-overs) */
extern volatile int xrc_gil_waiters;
extern unsigned long long xrc_mb_us[5];

static void gil_off(int *g) { *g = xrc_gil_held(); if (*g) xrc_gil_release(); }
static void gil_on(int g) { if (g) xrc_gil_acquire(); }

static void flush(int present);
static void pass_lost(void); /* (a batch handed over: its render pass closed by the executor) */
static void cmd_room(u32 n) {
	Batch *b = &bt[bcur];
	if (b->ncmd + n > b->cmdcap) {
		u32 c = b->cmdcap ? b->cmdcap : 65536;
		while (b->ncmd + n > c) c *= 2;
		b->cmd = (u32 *)realloc(b->cmd, (size_t)c * 4);
		b->cmdcap = c;
	}
}
static u32 *cmd_put(u32 op, u32 n) { /* n words after the header */
	Batch *b = &bt[bcur];
	u32 *p;
	cmd_room(n + 1);
	p = b->cmd + b->ncmd;
	p[0] = op | (n + 1) << 8;
	b->ncmd += n + 1;
	return p + 1;
}
/* room for n bytes of data (aligned): 1 when it fits now, else the batch is flushed first (0: too big for any) */
static int data_room(u32 n, u32 align) {
	Batch *b = &bt[bcur];
	if ((b->ndata + align - 1) / align * align + n <= RING) return 1;
	if (n + align > RING) return 0;
	flush(0);
	return 1;
}
static u32 data_alloc(u32 n, u32 align, void **p) { /* (after data_room) */
	Batch *b = &bt[bcur];
	u32 o = (b->ndata + align - 1) / align * align;
	if (o + n > RING) { flush(0); b = &bt[bcur]; o = 0; }
	b->ndata = o + n;
	*p = b->data + o;
	return o;
}

/* the batch to the page's thread; the next one waits until its arena is free */
static void flush(int present) {
	Batch *b = &bt[bcur];
	int g;
	double t0;
	if (!b->ncmd && !present) return;
	pass_lost();
	atomic_store(&ctl[bcur], 1);
	if (present) atomic_fetch_add(&ctl[2], 1);
	MAIN_THREAD_ASYNC_EM_ASM({ Module.xrcGpuRun($0, $1, $2, $3, $4, $5); }, (double)(uintptr_t)b->cmd, (double)b->ncmd, (double)(uintptr_t)b->data,
	                         (double)b->ndata, (double)(uintptr_t)&ctl[0], (double)bcur);
	st.flushes++; st.data += b->ndata;
	bcur ^= 1;
	batch_gen++;
	b = &bt[bcur];
	t0 = now_ms();
	while (atomic_load(&ctl[bcur])) usleep(200); /* (the GIL kept: other threads' calls write into this batch) */
	b->ncmd = 0; b->ndata = 0;
	if (present && atomic_load(&ctl[2]) > 2) { /* (frames ahead of the GPU: at most 2) */
		gil_off(&g);
		while (atomic_load(&ctl[2]) > 2) usleep(500);
		gil_on(g);
	}
	st.wait_ms += now_ms() - t0;
}

/* ============================================================================================ ids */
typedef struct { u32 next, *free, nfree, cap; } Ids;
static Ids id_tex, id_view, id_buf, id_samp, id_mod, id_bgl, id_pipe, id_bg;
static u32 id_new(Ids *s) { if (s->nfree) return s->free[--s->nfree]; return ++s->next; }
static void id_put(Ids *s, u32 id) {
	if (s->nfree == s->cap) { s->cap = s->cap ? s->cap * 2 : 256; s->free = (u32 *)realloc(s->free, s->cap * 4); }
	s->free[s->nfree++] = id;
}

/* ============================================================================================ formats */
static int fmt_depth(u32 f) { return f == 75 || f == 73 || f == 77 || f == 71 || f == 79 || f == 80 || f == 82 || f == 83 || f == FOURCC('I', 'N', 'T', 'Z') || f == FOURCC('D', 'F', '2', '4') || f == FOURCC('D', 'F', '1', '6'); }
/* the WebGPU format of a D3D one, and how its texels are uploaded (conv: 0 as they are, 1 to B8G8R8A8 by cv_get,
 * 2 DXT decoded to B8G8R8A8); fill: what sampling it reads for missing channels (the header's noa: 1 alpha 1,
 * 2 (r, 1, 1, 1), 3 (r, g, 1, 1)) */
static u32 wf_of(u32 f, u32 w, u32 h, int *conv, int *fill) {
	*conv = 0; *fill = 0;
	switch (f) {
	case 21: return WF_BGRA8;
	case 22: *fill = 1; return WF_BGRA8;
	case 23: case 24: case 25: case 26: case 28: case 50: case 51: case 34: case 35: case 36: *conv = 1; return WF_BGRA8;
	case 31: return WF_RGB10A2;
	case 32: return WF_RGBA8;
	case 33: *fill = 1; return WF_RGBA8;
	case 111: *fill = 2; return WF_R16F;
	case 112: *fill = 3; return WF_RG16F;
	case 113: return WF_RGBA16F;
	case 114: *fill = 2; return WF_R32F;
	case 115: *fill = 3; return WF_RG32F;
	case 116: return WF_RGBA32F;
	case 75: case 73: case 71: case 79: return WF_D24S8;
	case 77: return WF_D24;
	case 80: return WF_D16;
	case 82: return WF_D32F;
	case 83: return have_d32s8 ? WF_D32FS8 : WF_D24S8;
	}
	if (fmt_depth(f)) return WF_D24S8;
	if (is_dxt(f)) {
		if (!have_bc || (w & 3) || (h & 3)) { *conv = 2; return WF_BGRA8; }
		if (f == FOURCC('D', 'X', 'T', '1')) return WF_BC1;
		if (f == FOURCC('D', 'X', 'T', '2') || f == FOURCC('D', 'X', 'T', '3')) return WF_BC2;
		if (f == FOURCC('D', 'X', 'T', '4') || f == FOURCC('D', 'X', 'T', '5')) return WF_BC3;
		if (f == FOURCC('A', 'T', 'I', '2')) return WF_BC5;
		*conv = 2; return WF_BGRA8;
	}
	*conv = 1;
	return WF_BGRA8;
}
static int wf_is_depth(u32 wf) { return wf >= WF_D24S8; }
static int wf_stencil(u32 wf) { return wf == WF_D24S8 || wf == WF_D32FS8; }
static int wf_bc(u32 wf) { return wf >= WF_BC1 && wf <= WF_BC5; }
static u32 wf_texel(u32 wf) { /* bytes per texel (BC: per 4x4 block) */
	switch (wf) {
	case WF_R16F: return 2;
	case WF_RG16F: case WF_R32F: return 4;
	case WF_RGBA16F: case WF_RG32F: return 8;
	case WF_RGBA32F: return 16;
	case WF_BC1: return 8;
	case WF_BC2: case WF_BC3: case WF_BC5: return 16;
	default: return 4;
	}
}
static int wf_blendable(u32 wf) { return !(wf == WF_R32F || wf == WF_RG32F || wf == WF_RGBA32F) || have_f32blend; }
/* D3D texels -> A8R8G8B8 (as vk_d3d9.c cv_get) */
static u32 cv_get(u32 f, const u8 *p) {
	u32 v, r, g, b;
	switch (f) {
	case 23: v = p[0] | (u32)p[1] << 8; r = v >> 11; g = v >> 5 & 63; b = v & 31; return 0xff000000u | (r * 255 / 31) << 16 | (g * 255 / 63) << 8 | b * 255 / 31;
	case 24: case 25: v = p[0] | (u32)p[1] << 8; r = v >> 10 & 31; g = v >> 5 & 31; b = v & 31;
		return (f == 25 && !(v >> 15) ? 0 : 0xff000000u) | (r * 255 / 31) << 16 | (g * 255 / 31) << 8 | b * 255 / 31;
	case 26: v = p[0] | (u32)p[1] << 8; return (v >> 12) * 17u << 24 | (v >> 8 & 15) * 17u << 16 | (v >> 4 & 15) * 17u << 8 | (v & 15) * 17u;
	case 28: return (u32)p[0] << 24;
	case 50: return 0xff000000u | (u32)p[0] * 0x010101u;
	case 51: return (u32)p[1] << 24 | (u32)p[0] * 0x010101u;
	case 35: memcpy(&v, p, 4); r = (v >> 22) & 255; g = v >> 12 & 255; b = (v >> 2) & 255; return (v >> 30) * 85u << 24 | r << 16 | g << 8 | b;
	case 34: return 0xff0000ffu | (u32)p[1] << 16 | (u32)p[3] << 8;
	case 36: return (u32)p[7] << 24 | (u32)p[1] << 16 | (u32)p[3] << 8 | p[5];
	}
	memcpy(&v, p, 4);
	return v;
}
static void cv_put(u32 f, u8 *p, u32 c) { /* A8R8G8B8 -> D3D */
	u32 a = c >> 24, r = c >> 16 & 255, g = c >> 8 & 255, b = c & 255, v;
	switch (f) {
	case 23: v = (r >> 3) << 11 | (g >> 2) << 5 | b >> 3; p[0] = (u8)v; p[1] = (u8)(v >> 8); break;
	case 24: case 25: v = (a >> 7) << 15 | (r >> 3) << 10 | (g >> 3) << 5 | b >> 3; p[0] = (u8)v; p[1] = (u8)(v >> 8); break;
	case 26: v = (a >> 4) << 12 | (r >> 4) << 8 | (g >> 4) << 4 | b >> 4; p[0] = (u8)v; p[1] = (u8)(v >> 8); break;
	case 28: p[0] = (u8)a; break;
	case 50: p[0] = (u8)r; break;
	case 51: p[0] = (u8)r; p[1] = (u8)a; break;
	case 35: v = (a / 85u) << 30 | r * 1023u / 255u << 20 | g * 1023u / 255u << 10 | b * 1023u / 255u; memcpy(p, &v, 4); break;
	case 34: p[0] = p[1] = (u8)r; p[2] = p[3] = (u8)g; break;
	case 36: p[0] = p[1] = (u8)r; p[2] = p[3] = (u8)g; p[4] = p[5] = (u8)b; p[6] = p[7] = (u8)a; break;
	default: memcpy(p, &c, 4);
	}
}
/* DXT -> B8G8R8A8 (no BC on the GPU, or a size that is not whole blocks) */
static void bc_colors(const u8 *b, u8 c[4][4], int bc1) {
	u32 c0 = b[0] | (u32)b[1] << 8, c1 = b[2] | (u32)b[3] << 8, k;
	for (k = 0; k < 2; k++) {
		u32 v = k ? c1 : c0;
		c[k][2] = (u8)((v >> 11) * 255 / 31); c[k][1] = (u8)((v >> 5 & 63) * 255 / 63); c[k][0] = (u8)((v & 31) * 255 / 31); c[k][3] = 255;
	}
	for (k = 0; k < 3; k++) {
		if (c0 > c1 || !bc1) { c[2][k] = (u8)((2 * c[0][k] + c[1][k]) / 3); c[3][k] = (u8)((c[0][k] + 2 * c[1][k]) / 3); }
		else { c[2][k] = (u8)((c[0][k] + c[1][k]) / 2); c[3][k] = 0; }
	}
	c[2][3] = 255; c[3][3] = (c0 > c1 || !bc1) ? 255 : 0;
}
static void bc_alpha8(const u8 *b, u8 a[8]) {
	u32 k;
	a[0] = b[0]; a[1] = b[1];
	if (a[0] > a[1]) for (k = 0; k < 6; k++) a[2 + k] = (u8)(((6 - k) * a[0] + (1 + k) * a[1]) / 7);
	else { for (k = 0; k < 4; k++) a[2 + k] = (u8)(((4 - k) * a[0] + (1 + k) * a[1]) / 5); a[6] = 0; a[7] = 255; }
}
static u32 bc_bits48(const u8 *b, u32 i) { u32 bit = 16 + 3 * i, v = b[bit / 8] | (u32)b[bit / 8 + 1] << 8; return (v >> (bit & 7)) & 7; }
static void dxt_decode(u32 fmt, const u8 *src, u32 spitch, u32 w, u32 h, u8 *dst, u32 dpitch) {
	u32 bx, by, x, y, bs = fmt == FOURCC('D', 'X', 'T', '1') ? 8 : 16;
	int ati2 = fmt == FOURCC('A', 'T', 'I', '2'), bc2 = fmt == FOURCC('D', 'X', 'T', '2') || fmt == FOURCC('D', 'X', 'T', '3');
	for (by = 0; by < (h + 3) / 4; by++) for (bx = 0; bx < (w + 3) / 4; bx++) {
		const u8 *b = src + by * spitch + bx * bs;
		u8 c[4][4], al[8], a2[8];
		if (ati2) { bc_alpha8(b, al); bc_alpha8(b + 8, a2); }
		else bc_colors(bs == 8 ? b : b + 8, c, bs == 8);
		if (bs == 16 && !bc2 && !ati2) bc_alpha8(b, al);
		for (y = 0; y < 4; y++) for (x = 0; x < 4; x++) {
			u32 px = bx * 4 + x, py = by * 4 + y, i = y * 4 + x;
			u8 *o;
			if (px >= w || py >= h) continue;
			o = dst + (size_t)py * dpitch + px * 4;
			if (ati2) { o[2] = al[bc_bits48(b, i)]; o[1] = a2[bc_bits48(b + 8, i)]; o[0] = 0; o[3] = 255; continue; }
			{
				const u8 *cb = bs == 8 ? b : b + 8;
				u32 idx = (cb[4 + y] >> (2 * x)) & 3;
				o[0] = c[idx][0]; o[1] = c[idx][1]; o[2] = c[idx][2]; o[3] = c[idx][3];
			}
			if (bc2) o[3] = (u8)(((b[i / 2] >> (4 * (i & 1))) & 15) * 17);
			else if (bs == 16) o[3] = al[bc_bits48(b, i)];
		}
	}
}

/* ============================================================================================ resources */
enum { H_IMG = 0x494d4731, H_BUF = 0x42554631, H_SH = 0x53484431 };
typedef struct {
	u32 magic;
	u32 tid, d3fmt, wf, w, h, d, levels, faces;
	u8 conv, fill, depth, stencil, rt, vol, cube;
	u32 dirty[6];               /* levels to upload from guest memory, per face */
	u32 view;                   /* the sampling view (every level) */
	u32 aview[6][MAXLEVELS];    /* one level of one face (attachments, blits) */
	u32 sview[MAXLEVELS];       /* levels 0..k-1 (sampled while level k is drawn into) */
	u32 serial;
} WImg;
typedef struct {
	u32 magic;
	u32 bid, size;
	u32 dlo, dhi;               /* the range to upload (dhi > dlo) */
	u8 streamed;                /* copied with each draw instead */
	u32 nlock;
	unsigned long long lock_frame;
} WBuf;
typedef struct {
	u32 magic;
	int ok;
	WgInfo info;
	u32 *code, nw;
	u32 serial;
} WSh;
static u32 dummy_view[5], dummy_tex[5];

static WImg *img_of(Obj *o) {
	WImg *r = (WImg *)o->host;
	u32 *p;
	int conv, fill;
	if (r && r->magic == H_IMG) return r;
	if (!(o->kind == K_TEX || o->kind == K_CUBE || o->kind == K_VTEX || (o->kind == K_SURF && !o->parent))) return 0;
	r = (WImg *)calloc(1, sizeof *r);
	r->magic = H_IMG;
	r->d3fmt = o->fmt;
	r->w = o->w ? o->w : 1; r->h = o->h ? o->h : 1; r->d = o->kind == K_VTEX && o->d ? o->d : 1;
	r->levels = o->kind == K_SURF ? 1 : (o->levels ? o->levels : 1);
	if (r->levels > MAXLEVELS) r->levels = MAXLEVELS;
	r->faces = o->kind == K_CUBE ? 6 : 1;
	r->cube = o->kind == K_CUBE; r->vol = o->kind == K_VTEX;
	r->wf = wf_of(o->fmt, r->w, r->h, &conv, &fill);
	r->conv = (u8)conv; r->fill = (u8)fill;
	r->depth = (u8)wf_is_depth(r->wf); r->stencil = (u8)wf_stencil(r->wf);
	r->rt = (o->usage & 3) != 0 || r->depth || (o->kind == K_SURF && o->pool == 0);
	if (r->rt && r->conv) { r->wf = WF_BGRA8; } /* (a render target of a converted format: B8G8R8A8) */
	if (r->rt && wf_bc(r->wf)) { r->wf = WF_BGRA8; r->conv = 2; }
	{ u32 f; for (f = 0; f < r->faces; f++) r->dirty[f] = r->rt ? 0 : (1u << r->levels) - 1; }
	r->tid = id_new(&id_tex);
	r->serial = o->serial;
	p = cmd_put(C_TEX, 8);
	p[0] = r->tid; p[1] = r->vol ? 3 : 1; p[2] = r->wf; p[3] = r->w; p[4] = r->h; p[5] = r->vol ? r->d : r->faces; p[6] = r->levels;
	p[7] = wf_bc(r->wf) ? 0 : 1; /* (render attachment usage) */
	r->view = id_new(&id_view);
	p = cmd_put(C_VIEW, 8);
	p[0] = r->view; p[1] = r->tid; p[2] = r->vol ? 3 : r->cube ? 2 : 1; p[3] = 0; p[4] = r->levels; p[5] = 0; p[6] = r->vol ? 1 : r->faces; p[7] = r->depth;
	o->host = r;
	o->host_owned = 1;
	return r;
}
/* a view of one level of one face (2D) */
static u32 level_view(WImg *r, u32 face, u32 level) {
	u32 *p;
	if (face >= 6 || level >= MAXLEVELS) return 0;
	if (r->aview[face][level]) return r->aview[face][level];
	r->aview[face][level] = id_new(&id_view);
	p = cmd_put(C_VIEW, 8);
	p[0] = r->aview[face][level]; p[1] = r->tid; p[2] = 1; p[3] = level; p[4] = 1; p[5] = face; p[6] = 1; p[7] = r->depth;
	return r->aview[face][level];
}
static u32 below_view(WImg *r, u32 level) { /* levels 0..level-1 */
	u32 *p;
	if (!level || level >= MAXLEVELS) return 0;
	if (r->sview[level]) return r->sview[level];
	r->sview[level] = id_new(&id_view);
	p = cmd_put(C_VIEW, 8);
	p[0] = r->sview[level]; p[1] = r->tid; p[2] = r->vol ? 3 : r->cube ? 2 : 1; p[3] = 0; p[4] = level; p[5] = 0; p[6] = r->vol ? 1 : r->faces; p[7] = r->depth;
	return r->sview[level];
}
/* the image a surface is (its texture's, or its own) */
static WImg *surface_img(Obj *s, u32 *face, u32 *level) {
	*face = 0; *level = 0;
	if (s->kind != K_SURF) return 0;
	if (s->parent) {
		Obj *t = obj_of(s->parent);
		WImg *r = t ? img_of(t) : 0;
		if (!r) return 0;
		*face = s->face; *level = s->level;
		if (*face >= r->faces || *level >= r->levels) return 0;
		return r;
	}
	return img_of(s);
}

static void pass_end(void);
/* a level from guest memory into the texture (rows padded to 256 bytes: copyBufferToTexture's rule) */
static void upload_level(Obj *o, WImg *r, u32 face, u32 l) {
	u32 w = dim(r->w, l), h = dim(r->h, l), d = r->vol ? dim(r->d, l) : 1, src, spitch, srows, bw, bh, rowb, dpitch, z, y0, nrows;
	int bc = wf_bc(r->wf);
	if (o->kind == K_SURF) { src = surf_bits(o, &spitch); }
	else { src = level_mem(o, face, l); spitch = pitch_of(o->fmt, w); }
	srows = rows_of(o->fmt, h);
	bw = bc ? (w + 3) / 4 : w; bh = bc ? (h + 3) / 4 : h;
	rowb = bw * wf_texel(r->wf);
	dpitch = (rowb + 255) & ~255u;
	pass_end();
	st.uploads++;
	for (z = 0; z < d; z++) {
		const u8 *s = xrc_mem + src + (size_t)z * spitch * srows;
		for (y0 = 0; y0 < bh; y0 += nrows) {
			u8 *p;
			u32 off, y, *c;
			nrows = bh - y0;
			if ((u64)nrows * dpitch > RING / 2) nrows = (RING / 2) / dpitch;
			if (r->conv == 2 && nrows < bh - y0) nrows &= ~3u;
			if (!nrows) nrows = r->conv == 2 ? 4 : 1;
			data_room(nrows * dpitch, 256);
			off = data_alloc(nrows * dpitch, 256, (void **)&p);
			if (r->conv == 2) {
				/* (decoded rows: 4 texel rows per block row of the source) */
				u32 yy;
				for (yy = 0; yy < nrows; yy += 4) {
					u32 by = (y0 + yy) / 4, n = nrows - yy < 4 ? nrows - yy : 4;
					static u8 tmp[4 * 16384 * 4];
					if (w > 16384) break;
					dxt_decode(o->fmt, s + (size_t)by * spitch, spitch, w, n, tmp, w * 4);
					for (y = 0; y < n; y++) memcpy(p + (size_t)(yy + y) * dpitch, tmp + (size_t)y * w * 4, (size_t)w * 4);
				}
			} else if (r->conv == 1) {
				u32 bpp = fmt_bytes(o->fmt), x;
				for (y = 0; y < nrows; y++) {
					const u8 *sr = s + (size_t)(y0 + y) * spitch;
					u32 *dr = (u32 *)(p + (size_t)y * dpitch);
					for (x = 0; x < w; x++) dr[x] = cv_get(o->fmt, sr + x * bpp);
				}
			} else for (y = 0; y < nrows; y++) memcpy(p + (size_t)y * dpitch, s + (size_t)(y0 + y) * spitch, rowb < spitch ? rowb : spitch);
			st.tex_bytes += (double)nrows * dpitch;
			c = cmd_put(C_COPY_B2T, 11);
			c[0] = off; c[1] = dpitch; c[2] = nrows; c[3] = r->tid; c[4] = l;
			c[5] = 0; c[6] = (bc ? y0 * 4 : y0); c[7] = r->vol ? z : face;
			c[8] = bc ? bw * 4 : w; c[9] = bc ? nrows * 4 : nrows; c[10] = r->vol ? 1 : 1;
		}
	}
}
static void img_ready(Obj *o, WImg *r) {
	u32 f, l;
	for (f = 0; f < r->faces; f++) {
		if (!r->dirty[f]) continue;
		for (l = 0; l < r->levels; l++) if (r->dirty[f] & (1u << l)) upload_level(o, r, f, l);
		r->dirty[f] = 0;
	}
}

static WBuf *buf_of(Obj *o) {
	WBuf *b = (WBuf *)o->host;
	if (b && b->magic == H_BUF) return b;
	if (o->kind != K_VB && o->kind != K_IB) return 0;
	b = (WBuf *)calloc(1, sizeof *b);
	b->magic = H_BUF;
	b->size = (o->size + 3) & ~3u;
	if (!b->size) b->size = 4;
	b->dlo = 0; b->dhi = o->size;
	b->streamed = (o->usage & 0x200) || o->pool == 2; /* (DYNAMIC, SYSTEMMEM: copied with each draw) */
	o->host = b;
	o->host_owned = 1;
	return b;
}
/* a static buffer's GPU copy up to date (0: streamed) */
static u32 buf_ready(Obj *o, WBuf *b) {
	if (b->streamed) return 0;
	if (!b->bid) {
		u32 *p;
		b->bid = id_new(&id_buf);
		p = cmd_put(C_BUF, 2);
		p[0] = b->bid; p[1] = b->size;
	}
	if (b->dhi > b->dlo && o->mem) {
		u32 lo = b->dlo & ~3u, hi = (b->dhi + 3) & ~3u, n, off, *c;
		void *p;
		if (hi > b->size) hi = b->size;
		n = hi - lo;
		pass_end();
		if (!data_room(n, 16)) { b->streamed = 1; return 0; }
		off = data_alloc(n, 16, &p);
		memcpy(p, xrc_mem + o->mem + lo, lo + n <= o->size ? n : o->size - lo);
		c = cmd_put(C_COPY_B2B, 4);
		c[0] = off; c[1] = b->bid; c[2] = lo; c[3] = n;
		st.uploads++;
	}
	b->dlo = b->dhi = 0;
	return b->bid;
}

/* ============================================================================================ hash tables */
typedef struct { u32 *k; u32 kw; u32 id; } HEnt;
typedef struct { HEnt *e; u32 cap, n, kw; } HTab;
static u32 hk(const u32 *k, u32 n) { u32 h = 2166136261u, i; for (i = 0; i < n; i++) h = (h ^ k[i]) * 16777619u; return h ^ (h >> 15); }
static u32 *ht_find(HTab *t, const u32 *k, u32 n) {
	u32 h, i;
	if (!t->cap) return 0;
	for (h = hk(k, n) & (t->cap - 1), i = 0; i < t->cap; h = (h + 1) & (t->cap - 1), i++) {
		HEnt *e = &t->e[h];
		if (!e->k) return 0;
		if (e->kw == n && xrc_memeq(e->k, k, n * 4)) return &e->id;
	}
	return 0;
}
static void ht_add(HTab *t, const u32 *k, u32 n, u32 id) {
	u32 h;
	if ((t->n + 1) * 2 > t->cap) {
		HTab o = *t;
		u32 i;
		t->cap = o.cap ? o.cap * 2 : 1024;
		t->e = (HEnt *)calloc(t->cap, sizeof(HEnt));
		t->n = 0;
		for (i = 0; i < o.cap; i++) if (o.e[i].k) {
			for (h = hk(o.e[i].k, o.e[i].kw) & (t->cap - 1); t->e[h].k; h = (h + 1) & (t->cap - 1)) {}
			t->e[h] = o.e[i]; t->n++;
		}
		free(o.e);
	}
	for (h = hk(k, n) & (t->cap - 1); t->e[h].k; h = (h + 1) & (t->cap - 1)) {}
	t->e[h].k = (u32 *)malloc(n * 4);
	memcpy(t->e[h].k, k, n * 4);
	t->e[h].kw = n; t->e[h].id = id;
	t->n++;
}
/* every entry whose key holds one of the ids (bind groups of a view gone): taken out, freed by free_fn */
static void ht_drop_if(HTab *t, u32 from, u32 step, const u32 *ids, u32 nids, void (*free_fn)(u32 id)) {
	u32 i, j, k;
	int any = 0;
	for (i = 0; i < t->cap; i++) {
		HEnt *e = &t->e[i];
		int hit = 0;
		if (!e->k) continue;
		for (j = from; j < e->kw && !hit; j += step) for (k = 0; k < nids; k++) if (ids[k] && e->k[j] == ids[k]) { hit = 1; break; }
		if (!hit) continue;
		free_fn(e->id);
		free(e->k); e->k = 0; t->n--; any = 1;
	}
	if (any) { /* (rehash: open addressing has no holes) */
		HTab o = *t;
		t->e = (HEnt *)calloc(t->cap, sizeof(HEnt));
		t->n = 0;
		for (i = 0; i < o.cap; i++) if (o.e[i].k) {
			u32 h;
			for (h = hk(o.e[i].k, o.e[i].kw) & (t->cap - 1); t->e[h].k; h = (h + 1) & (t->cap - 1)) {}
			t->e[h] = o.e[i]; t->n++;
		}
		free(o.e);
	}
}
static HTab t_samp, t_mod, t_bgl, t_pipe, t_bg;

/* ============================================================================================ samplers, layouts, bind groups */
static u32 sampler_for(u32 s) {
	const u32 *ss = dev.ss[s];
	u32 key[7], *f, *p, id;
	u32 mip = ss[7], minl = ss[9];
	key[0] = ss[1] < 6 ? ss[1] : 1; key[1] = ss[2] < 6 ? ss[2] : 1; key[2] = ss[3] < 6 ? ss[3] : 1;
	key[3] = ss[5] >= 2; key[4] = ss[6] >= 2; key[5] = mip; key[6] = minl | ((ss[5] == 3 || ss[6] == 3) && ss[10] > 1 ? (ss[10] > 16 ? 16 : ss[10]) << 8 : 0);
	if ((f = ht_find(&t_samp, key, 7))) return *f;
	id = id_new(&id_samp);
	p = cmd_put(C_SAMPLER, 8);
	p[0] = id; p[1] = key[0]; p[2] = key[1]; p[3] = key[2]; p[4] = key[3]; p[5] = key[4]; p[6] = mip; p[7] = key[6];
	ht_add(&t_samp, key, 7, id);
	return id;
}
/* the bind group layout of the samplers a pair of shaders reads: (slot, kind) */
static u32 bgl_for(const u8 *kinds, u32 mask) {
	u32 key[21], n = 1, s, *f, *p, id, j;
	key[0] = mask;
	for (s = 0; s < 20; s++) if (mask & (1u << s)) key[n++] = kinds[s];
	if ((f = ht_find(&t_bgl, key, n))) return *f;
	id = id_new(&id_bgl);
	p = cmd_put(C_BGL, 1 + 2 * (n - 1));
	p[0] = id;
	for (s = 0, j = 1; s < 20; s++) if (mask & (1u << s)) { p[j++] = s; p[j++] = kinds[s]; }
	ht_add(&t_bgl, key, n, id);
	return id;
}
static void bg_free(u32 id) { u32 *p = cmd_put(C_BINDGROUP_FREE, 1); p[0] = id; id_put(&id_bg, id); }
static u32 bg_for(u32 bgl, u32 mask, const u32 *views, const u32 *samps) {
	u32 key[41], n = 1, s, *f, *p, id;
	key[0] = bgl;
	for (s = 0; s < 20; s++) if (mask & (1u << s)) { key[n++] = views[s]; key[n++] = samps[s]; }
	if ((f = ht_find(&t_bg, key, n))) return *f;
	id = id_new(&id_bg);
	p = cmd_put(C_BINDGROUP, 2 + 3 * (n - 1) / 2);
	p[0] = id; p[1] = bgl;
	{ u32 j = 2; for (s = 0; s < 20; s++) if (mask & (1u << s)) { p[j++] = s; p[j++] = views[s]; p[j++] = samps[s]; } }
	ht_add(&t_bg, key, n, id);
	st.bgs++;
	return id;
}
/* (a view gone: the bind groups holding it) */
static void views_gone(const u32 *v, u32 n) { ht_drop_if(&t_bg, 1, 2, v, n, bg_free); }

/* ============================================================================================ shaders */
static WSh *shader_of(Obj *o) {
	WSh *s = (WSh *)o->host;
	char err[256];
	if (s && s->magic == H_SH) return s->ok ? s : 0;
	if (!o->mem || o->size < 8) return 0;
	s = (WSh *)calloc(1, sizeof *s);
	s->magic = H_SH;
	s->nw = o->size / 4;
	s->code = (u32 *)malloc(o->size);
	memcpy(s->code, xrc_mem + o->mem, o->size);
	s->serial = o->serial;
	s->ok = wg_sm3_translate(s->code, s->nw, 0, &s->info, 0, err, sizeof err);
	if (!s->ok) { static int said; if (said++ < 20) WLOG("xrc: webgpu: a %s shader not translated: %s\n", o->kind == K_PS ? "pixel" : "vertex", err); }
	o->host = s;
	o->host_owned = 1;
	return s->ok ? s : 0;
}
static u32 module_for(WSh *s, const WgVariant *var) {
	u32 key[1 + (sizeof(WgVariant) + 3) / 4], *f, *p, id, len, off;
	char *text = 0, err[256];
	WgInfo info;
	void *dp;
	memset(key, 0, sizeof key);
	key[0] = s->serial;
	memcpy(key + 1, var, sizeof *var);
	if ((f = ht_find(&t_mod, key, sizeof key / 4))) return *f;
	if (!wg_sm3_translate(s->code, s->nw, var, &info, &text, err, sizeof err) || !text) { WLOG("xrc: webgpu: a shader variant failed: %s\n", err); free(text); return 0; }
	len = (u32)strlen(text);
	if (!data_room(len + 1, 4)) { free(text); return 0; }
	off = data_alloc(len + 1, 4, &dp);
	memcpy(dp, text, len + 1);
	free(text);
	id = id_new(&id_mod);
	p = cmd_put(C_MODULE, 3);
	p[0] = id; p[1] = off; p[2] = len;
	ht_add(&t_mod, key, sizeof key / 4, id);
	return id;
}
/* the module of hand-written WGSL (the clear and blit draws) */
static u32 module_text(const char *text) {
	u32 len = (u32)strlen(text), off, id, *p;
	void *dp;
	data_room(len + 1, 4);
	off = data_alloc(len + 1, 4, &dp);
	memcpy(dp, text, len + 1);
	id = id_new(&id_mod);
	p = cmd_put(C_MODULE, 3);
	p[0] = id; p[1] = off; p[2] = len;
	return id;
}

/* ============================================================================================ pipelines */
/* the key (all u32, hashed and sent as it is): see C_PIPELINE in xrc_wgpu.js */
typedef struct {
	u32 vsm, psm, bgl, topo, cull;
	u32 nbind, bstride[8], bstep[8];
	u32 nattr, aloc[16], abind[16], afmt[16], aoff[16];
	u32 nrt, rtf[4], wm[4], blend[4];      /* blend: on | sb << 1 | db << 6 | bo << 11 | sba << 14 | dba << 19 | boa << 24 */
	u32 dsf, zw, zf, st, sfront, sback, smask, swmask, dbias, dslope;
	u32 sif;                               /* strips drawn indexed: the index size (2, 4) */
} PKey;
static u32 pipe_for(const PKey *k) {
	u32 *f, *p, id, n = sizeof *k / 4;
	if ((f = ht_find(&t_pipe, (const u32 *)k, n))) return *f;
	id = id_new(&id_pipe);
	p = cmd_put(C_PIPELINE, 1 + n);
	p[0] = id;
	memcpy(p + 1, k, sizeof *k);
	ht_add(&t_pipe, (const u32 *)k, n, id);
	st.pipes++;
	return id;
}
/* D3DDECLTYPE -> the WebGPU vertex format (xrc_wgpu.js VF) and the shader's input type */
static int decl_fmt(u32 t, u8 *vin) {
	*vin = WG_VIN_FLOAT;
	switch (t) {
	case 0: return 1; case 1: return 2; case 2: return 3; case 3: return 4; /* float32..x4 */
	case 4: *vin = WG_VIN_BGRA; return 5;     /* D3DCOLOR: unorm8x4, read .zyxw */
	case 5: *vin = WG_VIN_UINT; return 6;     /* UBYTE4: uint8x4 */
	case 6: *vin = WG_VIN_SINT; return 7;     /* SHORT2: sint16x2 */
	case 7: *vin = WG_VIN_SINT; return 8;     /* SHORT4 */
	case 8: return 5;                          /* UBYTE4N: unorm8x4 */
	case 9: return 9; case 10: return 10;      /* SHORT2N / 4N: snorm16 */
	case 11: return 11; case 12: return 12;    /* USHORT2N / 4N: unorm16 */
	case 15: return 13; case 16: return 14;    /* FLOAT16_2 / 4 */
	}
	*vin = WG_VIN_NONE;
	return 0;
}

/* ============================================================================================ the render pass */
/* the pass the draws go into: its attachments (views), pending until its first draw (clears fold into its load ops) */
static struct {
	int open, pending;
	u32 cv[4], ncv, dv, w, h;
	u32 cload[4], ccol[4][4], dload, sload, dclear, sclear, dstencil;
	WImg *cimg[4], *dimg; u32 clevel[4];
} ps_;
static void pass_lost(void) { if (ps_.open) { ps_.open = 0; ps_.pending = 1; } } /* (open: the executor ended it -- drawn on with LOAD) */
static void pass_end(void) {
	if (ps_.pending && !ps_.open) { /* (clears never drawn after: the pass made for them) */
		int any = ps_.dload || ps_.sload;
		u32 k;
		for (k = 0; k < ps_.ncv; k++) any |= ps_.cload[k] != 0;
		if (any) {
			extern void wg_pass_emit(void);
			wg_pass_emit();
		}
	}
	if (ps_.open) cmd_put(C_PASS_END, 0);
	ps_.open = 0;
	ps_.pending = 0;
}
void wg_pass_emit(void) {
	u32 *p, k;
	p = cmd_put(C_PASS, 1 + 6 * 4 + 8);
	p[0] = ps_.ncv;
	for (k = 0; k < 4; k++) {
		p[1 + 6 * k] = k < ps_.ncv ? ps_.cv[k] : 0;
		p[2 + 6 * k] = ps_.cload[k];
		memcpy(&p[3 + 6 * k], ps_.ccol[k], 16);
	}
	p[25] = ps_.dv; p[26] = ps_.dload; p[27] = ps_.dclear; p[28] = ps_.sload; p[29] = ps_.sclear; p[30] = ps_.dstencil; p[31] = ps_.w; p[32] = ps_.h;
	ps_.open = 1;
	for (k = 0; k < 4; k++) ps_.cload[k] = 0;
	ps_.dload = ps_.sload = 0;
}
/* the pass for these attachments (views), made pending if it is not the one open */
static void pass_want(const u32 *cv, u32 ncv, u32 dv, u32 w, u32 h, int dstencil, WImg *const *cimg, const u32 *clevel, WImg *dimg) {
	u32 k;
	if ((ps_.open || ps_.pending) && ps_.ncv == ncv && ps_.dv == dv && ps_.w == w && ps_.h == h && xrc_memeq(ps_.cv, cv, ncv * 4)) return;
	pass_end();
	ps_.ncv = ncv; ps_.dv = dv; ps_.w = w; ps_.h = h; ps_.dstencil = (u32)dstencil;
	for (k = 0; k < 4; k++) { ps_.cload[k] = 0; ps_.cimg[k] = k < ncv ? cimg[k] : 0; ps_.clevel[k] = k < ncv ? clevel[k] : 0; ps_.cv[k] = k < ncv ? cv[k] : 0; }
	ps_.dimg = dimg;
	ps_.dload = ps_.sload = 0;
	ps_.pending = 1;
}
static void pass_begin(void) { if (!ps_.open) { wg_pass_emit(); ps_.pending = 1; } }

/* the device's targets as a pass (0: none) */
static int pass_of_dev(u32 *cv, u32 *ncv_, u32 *dv_, u32 *w_, u32 *h_, int *dst, WImg **cimg, u32 *clevel, WImg **dimg, u32 *rtk) {
	u32 k, ncv = 0, w = 0, h = 0, dv = 0;
	*dimg = 0;
	(void)rtk;
	for (k = 0; k < 4; k++) { /* (by slot: a target missing is a gap, as the pixel shader's oC# are by slot) */
		Obj *s = dev_rt(k);
		u32 f, l;
		WImg *r = s ? surface_img(s, &f, &l) : 0;
		cv[k] = 0; cimg[k] = 0; clevel[k] = 0;
		if (!r || r->depth) continue;
		if (ncv && (dim(r->w, l) != w || dim(r->h, l) != h)) continue;
		w = dim(r->w, l); h = dim(r->h, l);
		cimg[k] = r; clevel[k] = l;
		cv[k] = level_view(r, f, l);
		ncv = k + 1;
	}
	{
		Obj *s = dev_ds();
		u32 f, l;
		WImg *r = s ? surface_img(s, &f, &l) : 0;
		if (r && r->depth) {
			if (ncv && (dim(r->w, l) != w || dim(r->h, l) != h)) { st.dsmis++; r = 0; } /* (WebGPU: the same size) */
			if (r) { dv = level_view(r, f, l); w = dim(r->w, l); h = dim(r->h, l); *dimg = r; *dst = r->stencil; }
		}
	}
	*ncv_ = ncv; *dv_ = dv; *w_ = w; *h_ = h;
	return ncv || dv;
}

/* ============================================================================================ special draws */
static u32 m_clear, m_blit, bgl_none, bgl_blit, bg_none;
static const char *CLEAR_WGSL =
	"struct VO { @builtin(position) p: vec4f, @location(0) c: vec4f }\n"
	"@vertex fn vs(@location(0) p: vec4f, @location(1) c: vec4f) -> VO { var o: VO; o.p = p; o.c = c; return o; }\n"
	"struct FO { @location(0) c0: vec4f, @location(1) c1: vec4f, @location(2) c2: vec4f, @location(3) c3: vec4f }\n"
	"@fragment fn fs(i: VO) -> FO { var o: FO; o.c0 = i.c; o.c1 = i.c; o.c2 = i.c; o.c3 = i.c; return o; }\n";
static const char *BLIT_WGSL =
	"@group(1) @binding(0) var t0: texture_2d<f32>;\n@group(1) @binding(1) var s0: sampler;\n"
	"struct VO { @builtin(position) p: vec4f, @location(0) uv: vec2f }\n"
	"@vertex fn vs(@location(0) p: vec4f) -> VO { var o: VO; o.p = vec4f(p.xy, 0.0, 1.0); o.uv = p.zw; return o; }\n"
	"@fragment fn fs(i: VO) -> @location(0) vec4f { return textureSampleLevel(t0, s0, i.uv, 0.0); }\n";
static void specials_init(void) {
	u8 kinds[20] = {0};
	m_clear = module_text(CLEAR_WGSL);
	m_blit = module_text(BLIT_WGSL);
	bgl_none = bgl_for(kinds, 0);
	kinds[0] = 2;
	bgl_blit = bgl_for(kinds, 1);
	{ u32 v[20] = {0}, s[20] = {0}; bg_none = bg_for(bgl_none, 0, v, s); }
}
static u32 ubo_zero; /* (a zeroed uniform block: the special draws' group 0) */
/* a draw of the clear / blit kind: vertices (floats) streamed, group 0 at ubo_zero, the pass's whole area */
static void special_draw(u32 pipe, u32 bg, const float *verts, u32 nfloats, u32 nverts, u32 sref) {
	u32 off, *p, z[2];
	void *dp;
	data_room(nfloats * 4 + UBO_VS + 512, 256);
	off = data_alloc(nfloats * 4, 16, &dp);
	memcpy(dp, verts, nfloats * 4);
	{ void *u; z[0] = data_alloc(UBO_VS, 256, &u); memset(u, 0, UBO_VS); z[1] = z[0]; }
	pass_begin();
	p = cmd_put(C_DRAW, 23);
	p[0] = pipe; p[1] = bg; p[2] = z[0]; p[3] = z[1];
	p[4] = 0; p[5] = 0; p[6] = ps_.w; p[7] = ps_.h; p[8] = sref; p[9] = 0; p[10] = 0; p[11] = fbits(1.0f);
	p[12] = 1; p[13] = 0; p[14] = 0; p[15] = off;
	p[16] = ~0u; p[17] = 0; p[18] = 0; p[19] = nverts; p[20] = 1; p[21] = 0; p[22] = 0;
}
/* a rect of the pass's attachments cleared (D3D Clear / ColorFill not of the whole target): a quad */
static void clear_quad(int x0, int y0, int x1, int y1, int color, const float *rgba, int depth, float z, int stencil, u32 sv) {
	PKey k;
	float v[6 * 8];
	u32 i;
	float l = 2.0f * x0 / ps_.w - 1, r = 2.0f * x1 / ps_.w - 1, t = 1 - 2.0f * y0 / ps_.h, b = 1 - 2.0f * y1 / ps_.h;
	const float q[6][2] = {{l, t}, {r, t}, {l, b}, {r, t}, {r, b}, {l, b}};
	memset(&k, 0, sizeof k);
	k.vsm = m_clear; k.psm = m_clear; k.bgl = bgl_none; k.topo = 3;
	k.nbind = 1; k.bstride[0] = 32; k.nattr = 2; k.aloc[1] = 1; k.afmt[0] = 4; k.afmt[1] = 4; k.aoff[1] = 16;
	k.nrt = ps_.ncv;
	for (i = 0; i < ps_.ncv; i++) if (ps_.cimg[i]) { k.rtf[i] = ps_.cimg[i]->wf; k.wm[i] = color ? 15 : 0; }
	if (ps_.dv) {
		k.dsf = ps_.dimg->wf; k.zw = depth; k.zf = 8;
		if (stencil && ps_.dstencil) { k.st = 1; k.sfront = k.sback = 1 | 1 << 4 | 3 << 8 | 8 << 16; k.smask = 0xff; k.swmask = 0xff; } /* (keep keep replace... : pass -> replace) */
	}
	for (i = 0; i < 6; i++) {
		float *o = v + 8 * i;
		o[0] = q[i][0]; o[1] = q[i][1]; o[2] = z; o[3] = 1;
		memcpy(o + 4, rgba, 16);
	}
	special_draw(pipe_for(&k), bg_none, v, 48, 6, sv);
}

/* ============================================================================================ draws */
static u32 vcount(u32 type, u32 n) { switch (type) { case 1: return n; case 2: return 2 * n; case 3: return n + 1; case 4: return 3 * n; case 5: case 6: return n + 2; } return 0; }
static u32 blend_word(void) {
	u32 sb = dev.rs[19], db = dev.rs[20], bo = dev.rs[171] ? dev.rs[171] : 1, sba, dba, boa;
	if (dev.rs[206]) { sba = dev.rs[207]; dba = dev.rs[208]; boa = dev.rs[209] ? dev.rs[209] : 1; }
	else { sba = sb; dba = db; boa = bo; }
	return 1 | (sb & 31) << 1 | (db & 31) << 6 | (bo & 7) << 11 | (sba & 31) << 14 | (dba & 31) << 19 | (boa & 7) << 24;
}
static void skip(const char *why) {
	static int n;
	st.skipped++;
	if (n++ < 24) WLOG("xrc: webgpu: a draw skipped: %s\n", why);
}
/* the constant block of a stage (header + i + b + c) into the batch; the last one again when unchanged */
static u32 ubo_put(int stage, const WSh *s, const u32 *hdr) {
	static struct { u32 gen, off, n, ib; u32 hdr[8]; float c[256 * 4]; int i[64], b[16]; } uc[2];
	u32 n = s->info.max_const, nf, ib = s->info.uses_ib, off, j;
	const float *cf = stage ? dev.psf : dev.vsf;
	const int *ci = stage ? dev.psi : dev.vsi, *cb = stage ? dev.psb : dev.vsb;
	u8 *p;
	if (n > (stage ? 224u : 256u)) n = stage ? 224 : 256;
	if (s->info.rel) n = stage ? 224 : 256;
	nf = n;
	if (uc[stage].gen == batch_gen && uc[stage].n >= n &&
	    (ib & ~uc[stage].ib) == 0 && xrc_memeq(uc[stage].hdr, hdr, 32) && xrc_memeq(uc[stage].c, cf, (size_t)nf * 16) &&
	    (!(ib & 1) || xrc_memeq(uc[stage].i, ci, 256)) && (!(ib & 2) || xrc_memeq(uc[stage].b, cb, 64)) && !s->info.rel)
		return uc[stage].off;
	off = data_alloc(32 + 512 + nf * 16, 256, (void **)&p);
	memcpy(p, hdr, 32);
	if (ib & 1) memcpy(p + 32, ci, 256);
	if (ib & 2) for (j = 0; j < 16; j++) { int v = cb[j]; memset(p + 288 + 16 * j, 0, 16); memcpy(p + 288 + 16 * j, &v, 4); }
	memcpy(p + 544, cf, (size_t)nf * 16);
	if (s->info.rel) for (j = 0; j < (u32)s->info.ndef; j++) if (s->info.def_reg[j] < nf) memcpy(p + 544 + 16 * s->info.def_reg[j], s->info.def_val[j], 16);
	uc[stage].gen = batch_gen; uc[stage].off = off; uc[stage].n = n; uc[stage].ib = ib;
	memcpy(uc[stage].hdr, hdr, 32);
	memcpy(uc[stage].c, cf, (size_t)nf * 16);
	if (ib & 1) memcpy(uc[stage].i, ci, 256);
	if (ib & 2) memcpy(uc[stage].b, cb, 64);
	return off;
}

static void wg_draw(int method, const u32 *a) {
	u32 type = a[0], np, nv, base_vertex = 0, first = 0, nidx = 0, min_index = 0, k, isz = 2;
	int indexed = method == 1 || method == 3;
	Obj *vso = dev_vs(), *pso = dev_ps(), *decl = dev_decl();
	WSh *vs, *ps;
	PKey key;
	u32 cv[4], ncv, dv, W, H, clevel[4], rtk[4], ninst = 1, inst_streams = 0, used_streams = 0, slot_of[16];
	int dstencil = 0;
	WImg *cimg[4], *dimg;
	WgVariant vvar, pvar;
	u32 views[20], samps[20], smask, texkinds_mask;
	u8 kinds[20];
	u32 need, af;
	float aref;
	double t0 = stats_on ? now_ms() : 0;
	int gw0 = xrc_gil_waiters > 0;
	switch (method) {
	case 0: np = a[2]; nv = vcount(type, np); first = a[1]; break;
	case 1: np = a[5]; nidx = vcount(type, np); base_vertex = a[1]; min_index = a[2]; nv = a[3]; first = a[4]; break;
	case 2: np = a[1]; nv = vcount(type, np); break;
	default: np = a[3]; nidx = vcount(type, np); min_index = a[1]; nv = a[2]; isz = a[5] == 102 ? 4 : 2; break;
	}
	if (!np || (!nv && !indexed) || !type || type > 6) return;
	if (!vso || !pso) { skip("fixed function"); return; }
	if (!decl || !decl->mem) { skip("no declaration"); return; }
	if (!(vs = shader_of(vso)) || !(ps = shader_of(pso))) { st.skipped++; return; }
	if (method == 1 && (dev.freq[0] & 0x40000000u)) {
		ninst = dev.freq[0] & 0x3fffffffu;
		if (!ninst) ninst = 1;
		for (k = 1; k < 15; k++) if (dev.freq[k] & 0x80000000u) inst_streams |= 1u << k;
	}
	if (!pass_of_dev(cv, &ncv, &dv, &W, &H, &dstencil, cimg, clevel, &dimg, rtk)) { skip("no render target"); return; }
	st.draws++;
	memset(&key, 0, sizeof key);
	/* textures (uploads first: they end the pass) */
	smask = (vs->info.samp_used & 0xf0000u) | (ps->info.samp_used & 0xffffu);
	texkinds_mask = 0;
	for (k = 0; k < 20; k++) {
		u32 want = k < 16 ? ps->info.sampler[k] : vs->info.sampler[k];
		Obj *t;
		WImg *r = 0;
		kinds[k] = 0; views[k] = 0; samps[k] = 0;
		if (!(smask & (1u << k))) continue;
		kinds[k] = (u8)want;
		t = dev_tex(k);
		if (t && (t->kind == K_TEX || t->kind == K_CUBE || t->kind == K_VTEX)) r = img_of(t);
		if (r && ((want == 2 && (r->cube || r->vol)) || (want == 3 && !r->cube) || (want == 4 && !r->vol) || r->depth)) r = 0;
		if (r) {
			u32 j;
			img_ready(t, r);
			views[k] = r->view;
			for (j = 0; j < ncv; j++) if (cimg[j] == r) { views[k] = below_view(r, clevel[j]); st.feedback++; } /* (drawn into: the levels below it, or none) */
			if (dimg == r) views[k] = 0;
			if (views[k] && r->fill && k < 16) texkinds_mask |= (u32)r->fill << (2 * k);
		}
		if (!views[k]) views[k] = dummy_view[want];
		samps[k] = sampler_for(k);
	}
	/* vertex input: the shader's v# from the declaration's elements of the same semantic */
	memset(&vvar, 0, sizeof vvar);
	memset(&pvar, 0, sizeof pvar);
	{
		u32 nel = decl->size ? decl->size - 1 : 0, v, e; /* (size: the elements with D3DDECL_END) */
		for (k = 0; k < 16; k++) slot_of[k] = ~0u;
		for (v = 0; v < 16; v++) {
			u8 vin = WG_VIN_NONE;
			vvar.vin[v] = WG_VIN_NONE;
			if (!(vs->info.in_mask & (1u << v))) continue;
			for (e = 0; e < nel; e++) {
				u32 p = decl->mem + 8 * e, s = M16(p);
				int vf;
				if (M8(p + 6) != vs->info.in_usage[v] || M8(p + 7) != vs->info.in_index[v] || s >= 15) continue;
				vf = decl_fmt(M8(p + 4), &vin);
				if (!vf) break;
				if (slot_of[s] == ~0u) {
					if (key.nbind == 8) { skip("more than 8 vertex streams"); return; }
					slot_of[s] = key.nbind;
					key.bstride[key.nbind] = method >= 2 ? (method == 2 ? a[3] : a[7]) : dev.stream[s][2];
					key.bstep[key.nbind] = (inst_streams >> s) & 1;
					key.nbind++;
					used_streams |= 1u << s;
				}
				key.aloc[key.nattr] = v; key.abind[key.nattr] = slot_of[s]; key.afmt[key.nattr] = (u32)vf; key.aoff[key.nattr] = M16(p + 2);
				key.nattr++;
				vvar.vin[v] = vin;
				break;
			}
		}
	}
	/* the alpha test (as vk_d3d9.c: NVIDIA's ATOC / ATI's A2M1 with one sample a test at 0.5) */
	af = dev.rs[15] ? dev.rs[25] : 8;
	aref = (float)(dev.rs[24] & 0xff) / 255.0f;
	if (dev.rs[154] == FOURCC('A', '2', 'M', '1') || dev.rs[181] == FOURCC('A', 'T', 'O', 'C')) { af = 7; aref = 0.5f; }
	pvar.alpha_test = af != 8;
	vvar.extra_loc = ps->info.loc_mask & ~vs->info.loc_mask;
	/* data needed: constants, streamed vertices / indices (an estimate: the batch flushed first when it would not fit) */
	need = 2 * (UBO_VS + 256) + 4096;
	if (method >= 2) need += (method == 2 ? a[3] : a[7]) * (nv + min_index) + 64;
	for (k = 0; k < 15; k++) if (used_streams & (1u << k) && method < 2) {
		Obj *vb = dev_vb(k);
		WBuf *b = vb ? buf_of(vb) : 0;
		if (b) need += (b->streamed || (dev.stream[k][1] & 3) ? (nv + ninst) * dev.stream[k][2] : 0) + 64;
	}
	if (indexed) need += nidx * 4 + np * 12 + 64;
	else if (type == 6) need += np * 6 + 64;
	/* the static buffers' uploads (end the pass), then everything else in the same batch */
	if (method < 2) {
		for (k = 0; k < 15; k++) if (used_streams & (1u << k)) {
			Obj *vb = dev_vb(k);
			WBuf *b = vb && vb->kind == K_VB && vb->mem ? buf_of(vb) : 0;
			if (!b) { skip("a stream without a vertex buffer"); return; }
			if (!b->streamed && (b->dhi > b->dlo || !b->bid)) buf_ready(vb, b);
		}
		if (method == 1) {
			Obj *ib = dev_ib();
			WBuf *b = ib && ib->kind == K_IB && ib->mem ? buf_of(ib) : 0;
			if (!b) { skip("no index buffer"); return; }
			if (!b->streamed && (b->dhi > b->dlo || !b->bid)) buf_ready(ib, b);
		}
	}
	if (!data_room(need, 256)) { skip("too much data"); return; }
	/* modules, pipeline */
	{
		u32 vsm = module_for(vs, &vvar), psm = module_for(ps, &pvar), j;
		if (!vsm || !psm) { st.skipped++; return; }
		if (!data_room(need, 256)) { skip("too much data"); return; }
		key.vsm = vsm; key.psm = psm;
		{
			u8 kk[20];
			for (j = 0; j < 20; j++) kk[j] = kinds[j];
			key.bgl = bgl_for(kk, smask);
		}
		key.topo = type == 1 ? 0 : type == 2 ? 1 : type == 3 ? 2 : type == 5 ? 4 : 3;
		key.cull = dev.rs[22] == 2 ? 2 : dev.rs[22] == 3 ? 1 : 0;
		if (indexed && (key.topo == 2 || key.topo == 4)) key.sif = method == 1 ? (dev_ib()->fmt == 102 ? 4 : 2) : isz;
		key.nrt = ncv;
		{
			u32 noa = 0, bw = dev.rs[27] ? blend_word() : 0;
			u32 nrt = 0;
			for (j = 0; j < ncv; j++) if (cimg[j]) { nrt++; switch (cimg[j]->d3fmt) { case 22: case 23: case 24: case 33: case 34: case 50: case 111: case 112: case 114: case 115: noa++; } }
			if (bw && noa && noa == nrt) { /* (targets without alpha: DESTALPHA reads 1) */
				u32 f[4] = {(bw >> 1) & 31, (bw >> 6) & 31, (bw >> 14) & 31, (bw >> 19) & 31}, q;
				for (q = 0; q < 4; q++) f[q] = f[q] == 7 ? 2 : f[q] == 8 ? 1 : f[q];
				bw = (bw & ~(31u << 1 | 31u << 6 | 31u << 14 | 31u << 19)) | f[0] << 1 | f[1] << 6 | f[2] << 14 | f[3] << 19;
			}
			for (j = 0; j < ncv; j++) {
				u32 wm = (j == 0 ? dev.rs[168] : dev.rs[190 + j - 1]) & 15;
				if (!cimg[j]) continue;
				key.rtf[j] = cimg[j]->wf;
				key.wm[j] = (ps->info.oc_mask & (1u << j)) ? wm : 0;
				key.blend[j] = bw && wf_blendable(cimg[j]->wf) ? bw : 0;
			}
		}
		if (dv) {
			key.dsf = dimg->wf;
			if (dev.rs[7]) { key.zf = dev.rs[23] >= 1 && dev.rs[23] <= 8 ? dev.rs[23] : 8; key.zw = dev.rs[14] != 0; }
			else { key.zf = 8; key.zw = 0; }
			if (dev.rs[52] && dstencil) {
				key.st = 1;
				key.sfront = (dev.rs[53] & 15) | (dev.rs[54] & 15) << 4 | (dev.rs[55] & 15) << 8 | (dev.rs[56] & 15) << 16;
				key.sback = dev.rs[185] ? ((dev.rs[186] & 15) | (dev.rs[187] & 15) << 4 | (dev.rs[188] & 15) << 8 | (dev.rs[189] & 15) << 16) : key.sfront;
				key.smask = dev.rs[58] & 0xff; key.swmask = dev.rs[59] & 0xff;
			}
			if ((dev.rs[195] || dev.rs[175]) && key.topo >= 3) {
				float sc = dimg->wf == WF_D16 ? 65536.0f : dimg->wf == WF_D32F || dimg->wf == WF_D32FS8 ? 8388608.0f : 16777216.0f;
				key.dbias = (u32)(int)lrintf(f32(dev.rs[195]) * sc);
				key.dslope = dev.rs[175];
			}
		}
	}
	{
		u32 pipe = pipe_for(&key), bg = bg_for(key.bgl, smask, views, samps), hv[8], hp[8], uvs, ups, *p, nvb = 0, vb[8][2];
		u32 ibuf = ~0u, ioff = 0, count, firstx = 0;
		int basev = 0;
		u32 first_v = method == 1 ? base_vertex + min_index : method == 0 ? first : 0;
		int all_static = 1;
		/* headers: the viewport (vertex: wg_sm3.h fix), the alpha test and fills (pixel) */
		{
			float vx = (float)(int)dev.vp[0], vy = (float)(int)dev.vp[1], vw = (float)dev.vp[2], vh = (float)dev.vp[3], fx[4];
			fx[0] = vw / (float)W; fx[1] = vh / (float)H;
			fx[2] = (vw + 2 * vx + 1) / (float)W - 1; fx[3] = 1 - (vh + 2 * vy + 1) / (float)H;
			memcpy(hv, fx, 16);
			hv[4] = 8; hv[5] = 0; hv[6] = texkinds_mask >> 0 & 0; hv[7] = 0;
			{ u32 q, m = 0; for (q = 16; q < 20; q++) if (views[q] && (smask & (1u << q))) { Obj *t = dev_tex(q); WImg *r = t ? (WImg *)t->host : 0; if (r && r->magic == H_IMG && r->fill) m |= (u32)r->fill << (2 * (q - 16)); } hv[6] = m; }
			memset(hp, 0, 16);
			hp[4] = af; hp[5] = fbits(aref); hp[6] = texkinds_mask & 0xffffffffu; hp[7] = 0;
		}
		uvs = ubo_put(0, vs, hv);
		ups = ubo_put(1, ps, hp);
		/* vertex data */
		for (k = 0; k < 15; k++) {
			u32 stride, off;
			Obj *vbo;
			WBuf *b;
			if (!(used_streams & (1u << k))) continue;
			stride = key.bstride[slot_of[k]];
			if (method >= 2) {
				void *dp;
				u32 data = method == 2 ? a[2] : a[6], n = stride * (nv + min_index);
				vb[nvb][0] = 0; vb[nvb][1] = data_alloc(n ? n : 4, 16, &dp);
				memcpy(dp, xrc_mem + data, n);
				nvb++; all_static = 0;
				continue;
			}
			vbo = dev_vb(k); b = buf_of(vbo);
			off = dev.stream[k][1];
			if (inst_streams & (1u << k)) {
				if (b->streamed || (off & 3)) {
					void *dp; u32 n = ninst * stride;
					if (off >= vbo->size) { skip("instances outside their buffer"); return; }
					if (off + n > vbo->size) n = vbo->size - off;
					vb[nvb][0] = 0; vb[nvb][1] = data_alloc(n ? n : 4, 16, &dp);
					memcpy(dp, xrc_mem + vbo->mem + off, n);
				} else { vb[nvb][0] = b->bid; vb[nvb][1] = off; }
				nvb++;
				continue;
			}
			if (b->streamed || ((off + first_v * stride) & 3)) {
				u32 lo = off + first_v * stride, n = nv * stride;
				void *dp;
				if (lo >= vbo->size) { skip("vertices outside their buffer"); return; }
				if (lo + n > vbo->size) n = vbo->size - lo;
				vb[nvb][0] = 0; vb[nvb][1] = data_alloc(n ? n : 4, 16, &dp);
				memcpy(dp, xrc_mem + vbo->mem + lo, n);
				all_static = 0;
			} else { vb[nvb][0] = b->bid; vb[nvb][1] = off + first_v * stride; }
			nvb++;
		}
		(void)all_static;
		/* indices */
		count = indexed ? nidx : nv;
		if (indexed) {
			u32 isrc, n;
			void *dp;
			if (method == 1) {
				Obj *ib = dev_ib();
				WBuf *b = buf_of(ib);
				isz = ib->fmt == 102 ? 4 : 2;
				n = nidx * isz;
				if (first * isz + n > ib->size) { skip("indices outside their buffer"); return; }
				isrc = ib->mem + first * isz;
				if (!b->streamed && type != 6) { ibuf = b->bid; ioff = first * isz; }
			} else isrc = a[4];
			n = nidx * isz;
			if (ibuf == ~0u) {
				if (type == 6) {
					u32 t;
					ioff = data_alloc(np * 3 * isz, 16, &dp);
					for (t = 0; t < np; t++) {
						if (isz == 4) { u32 *o = (u32 *)dp + 3 * t; o[0] = M32(isrc); o[1] = M32(isrc + 4 * (t + 1)); o[2] = M32(isrc + 4 * (t + 2)); }
						else { uint16_t *o = (uint16_t *)dp + 3 * t; o[0] = M16(isrc); o[1] = M16(isrc + 2 * (t + 1)); o[2] = M16(isrc + 2 * (t + 2)); }
					}
					count = np * 3;
				} else { ioff = data_alloc((n + 3) & ~3u, 16, &dp); memcpy(dp, xrc_mem + isrc, n); }
				ibuf = 0;
			}
			basev = method == 1 ? (int)base_vertex - (int)first_v : 0;
		} else if (type == 6) {
			void *dp;
			u32 t;
			ioff = data_alloc(np * 6 + 4, 16, &dp);
			for (t = 0; t < np; t++) { uint16_t *o = (uint16_t *)dp + 3 * t; o[0] = 0; o[1] = (uint16_t)(t + 1); o[2] = (uint16_t)(t + 2); }
			ibuf = 0; isz = 2; count = np * 3;
		}
		/* scissor: the viewport, the scissor rect when on, the target */
		{
			int x0 = (int)dev.vp[0], y0 = (int)dev.vp[1], x1 = x0 + (int)dev.vp[2], y1 = y0 + (int)dev.vp[3];
			if (dev.rs[174]) {
				if ((int)dev.scissor[0] > x0) x0 = (int)dev.scissor[0];
				if ((int)dev.scissor[1] > y0) y0 = (int)dev.scissor[1];
				if ((int)dev.scissor[2] < x1) x1 = (int)dev.scissor[2];
				if ((int)dev.scissor[3] < y1) y1 = (int)dev.scissor[3];
			}
			if (x0 < 0) x0 = 0;
			if (y0 < 0) y0 = 0;
			if (x1 > (int)W) x1 = (int)W;
			if (y1 > (int)H) y1 = (int)H;
			if (x1 <= x0 || y1 <= y0) return;
			pass_want(cv, ncv, dv, W, H, dstencil, cimg, clevel, dimg);
			pass_begin();
			p = cmd_put(C_DRAW, 16 + 3 * nvb + 7);
			p[0] = pipe; p[1] = bg; p[2] = uvs; p[3] = ups;
			p[4] = (u32)x0; p[5] = (u32)y0; p[6] = (u32)(x1 - x0); p[7] = (u32)(y1 - y0);
			p[8] = dev.rs[57] & 0xff; p[9] = dev.rs[193];
			{ float mn = f32(dev.vp[4]), mx = f32(dev.vp[5]); if (!(mn >= 0)) mn = 0; if (mn > 1) mn = 1; if (!(mx >= mn)) mx = mn; if (mx > 1) mx = 1; p[10] = fbits(mn); p[11] = fbits(mx); }
			p[12] = nvb;
			for (k = 0; k < nvb; k++) { p[13 + 3 * k] = k; p[14 + 3 * k] = vb[k][0]; p[15 + 3 * k] = vb[k][1]; }
			p += 13 + 3 * nvb;
			p[0] = ibuf; p[1] = ioff; p[2] = isz; p[3] = count; p[4] = ninst; p[5] = firstx; p[6] = (u32)basev;
		}
	}
	if (stats_on) { double d_ = now_ms() - t0; st.be_ms += d_; if (gw0) st.bew_ms += d_; }
}

/* ============================================================================================ clears, copies */
static void wg_clear(const u32 *a) {
	u32 n = a[0], rects = a[1], flags = a[2], color = a[3], sv = a[5] & 0xff, cv[4], ncv, dv, W, H, clevel[4], rtk[4], k;
	float z = f32(a[4]), rgba[4];
	int dst = 0, x0, y0, x1, y1;
	WImg *cimg[4], *dimg;
	if (!(z >= 0.0f)) z = 0.0f; else if (z > 1.0f) z = 1.0f;
	if (!pass_of_dev(cv, &ncv, &dv, &W, &H, &dst, cimg, clevel, &dimg, rtk)) return;
	rgba[0] = ((color >> 16) & 255) / 255.0f; rgba[1] = ((color >> 8) & 255) / 255.0f; rgba[2] = (color & 255) / 255.0f; rgba[3] = (color >> 24) / 255.0f;
	x0 = (int)dev.vp[0]; y0 = (int)dev.vp[1]; x1 = x0 + (int)dev.vp[2]; y1 = y0 + (int)dev.vp[3];
	if (dev.rs[174]) {
		if ((int)dev.scissor[0] > x0) x0 = (int)dev.scissor[0];
		if ((int)dev.scissor[1] > y0) y0 = (int)dev.scissor[1];
		if ((int)dev.scissor[2] < x1) x1 = (int)dev.scissor[2];
		if ((int)dev.scissor[3] < y1) y1 = (int)dev.scissor[3];
	}
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > (int)W) x1 = (int)W;
	if (y1 > (int)H) y1 = (int)H;
	pass_want(cv, ncv, dv, W, H, dst, cimg, clevel, dimg);
	for (k = 0; k < (rects && n ? n : 1); k++) {
		int l = x0, t = y0, r = x1, b = y1;
		if (rects && n) {
			int rl = (int)M32(rects + 16 * k), rt = (int)M32(rects + 16 * k + 4), rr = (int)M32(rects + 16 * k + 8), rb = (int)M32(rects + 16 * k + 12);
			if (rl > l) l = rl;
			if (rt > t) t = rt;
			if (rr < r) r = rr;
			if (rb < b) b = rb;
		}
		if (r <= l || b <= t) continue;
		if (!ps_.open && l == 0 && t == 0 && r == (int)W && b == (int)H) { /* (the whole target before a draw: the load ops) */
			u32 j;
			if (flags & 1) for (j = 0; j < ncv; j++) if (cv[j]) { ps_.cload[j] = 1; memcpy(ps_.ccol[j], rgba, 16); }
			if ((flags & 2) && dv) { ps_.dload = 1; ps_.dclear = fbits(z); }
			if ((flags & 4) && dv && dst) { ps_.sload = 1; ps_.sclear = sv; }
			continue;
		}
		clear_quad(l, t, r, b, flags & 1, rgba, (flags & 2) && dv, z, (flags & 4) && dv && dst, sv);
	}
}
static void rect_get(u32 g, u32 w, u32 h, int r[4]) {
	if (g) { r[0] = (int)M32(g); r[1] = (int)M32(g + 4); r[2] = (int)M32(g + 8); r[3] = (int)M32(g + 12); }
	else { r[0] = 0; r[1] = 0; r[2] = (int)w; r[3] = (int)h; }
}
/* StretchRect(src, srcRect, dst, dstRect, filter): a copy when nothing scales, else a drawn quad */
static void wg_stretch(const u32 *a) {
	Obj *so = obj_of(a[0]), *dso = obj_of(a[2]);
	u32 sf, sl, df, dl, sw, sh, dw, dh;
	WImg *s, *d;
	int sr[4], dr[4];
	if (!so || !dso) return;
	s = surface_img(so, &sf, &sl); d = surface_img(dso, &df, &dl);
	if (!s || !d) return;
	if (so->kind == K_SURF && !so->parent) img_ready(so, s);
	else if (so->parent) { Obj *t = obj_of(so->parent); if (t) img_ready(t, s); }
	sw = dim(s->w, sl); sh = dim(s->h, sl); dw = dim(d->w, dl); dh = dim(d->h, dl);
	rect_get(a[1], sw, sh, sr); rect_get(a[3], dw, dh, dr);
	if (sr[0] < 0) sr[0] = 0;
	if (sr[1] < 0) sr[1] = 0;
	if (sr[2] > (int)sw) sr[2] = (int)sw;
	if (sr[3] > (int)sh) sr[3] = (int)sh;
	if (dr[0] < 0) dr[0] = 0;
	if (dr[1] < 0) dr[1] = 0;
	if (dr[2] > (int)dw) dr[2] = (int)dw;
	if (dr[3] > (int)dh) dr[3] = (int)dh;
	if (sr[2] <= sr[0] || sr[3] <= sr[1] || dr[2] <= dr[0] || dr[3] <= dr[1]) return;
	if (s == d && sf == df && sl == dl) return;
	if (s->depth || d->depth) { /* (depth: whole and the same only) */
		u32 *p;
		if (s->wf != d->wf || sw != dw || sh != dh || s->depth != d->depth) return;
		pass_end();
		p = cmd_put(C_COPY_T2T, 11);
		p[0] = s->tid; p[1] = sl; p[2] = sf; p[3] = 0; p[4] = 0; p[5] = d->tid; p[6] = dl; p[7] = df; p[8] = 0; p[9] = 0; p[10] = sw | sh << 16;
		return;
	}
	if (s->wf == d->wf && sr[2] - sr[0] == dr[2] - dr[0] && sr[3] - sr[1] == dr[3] - dr[1] && !wf_bc(s->wf)) {
		u32 *p;
		pass_end();
		p = cmd_put(C_COPY_T2T, 11);
		p[0] = s->tid; p[1] = sl; p[2] = sf; p[3] = (u32)sr[0]; p[4] = (u32)sr[1]; p[5] = d->tid; p[6] = dl; p[7] = df; p[8] = (u32)dr[0]; p[9] = (u32)dr[1];
		p[10] = (u32)(sr[2] - sr[0]) | (u32)(sr[3] - sr[1]) << 16;
		return;
	}
	{ /* a quad into the destination, sampling the source's level */
		PKey k;
		u32 v1 = level_view(d, df, dl), sv[20] = {0}, ss[20] = {0}, samp, *p;
		float u0 = (float)sr[0] / sw, v0 = (float)sr[1] / sh, u1 = (float)sr[2] / sw, vv1 = (float)sr[3] / sh;
		float l = 2.0f * dr[0] / dw - 1, r = 2.0f * dr[2] / dw - 1, t = 1 - 2.0f * dr[1] / dh, b = 1 - 2.0f * dr[3] / dh;
		float q[6 * 4] = {l, t, u0, v0, r, t, u1, v0, l, b, u0, vv1, r, t, u1, v0, r, b, u1, vv1, l, b, u0, vv1};
		WImg *ci[1] = {d};
		u32 cl[1] = {dl};
		pass_end();
		sv[0] = level_view(s, sf, sl);
		{ /* (a sampler of its own: clamped, linear when the filter asks) */
			u32 key[7] = {3, 3, 3, a[4] >= 2, a[4] >= 2, 0, 0}, *f;
			if ((f = ht_find(&t_samp, key, 7))) samp = *f;
			else {
				samp = id_new(&id_samp);
				p = cmd_put(C_SAMPLER, 8);
				p[0] = samp; p[1] = 3; p[2] = 3; p[3] = 3; p[4] = key[3]; p[5] = key[4]; p[6] = 0; p[7] = 0;
				ht_add(&t_samp, key, 7, samp);
			}
		}
		ss[0] = samp;
		memset(&k, 0, sizeof k);
		k.vsm = m_blit; k.psm = m_blit; k.bgl = bgl_blit; k.topo = 3;
		k.nbind = 1; k.bstride[0] = 16; k.nattr = 1; k.afmt[0] = 4;
		k.nrt = 1; k.rtf[0] = d->wf; k.wm[0] = 15;
		pass_want(&v1, 1, 0, dw, dh, 0, ci, cl, 0);
		special_draw(pipe_for(&k), bg_for(bgl_blit, 1, sv, ss), q, 24, 6, 0);
		pass_end();
	}
}
static void wg_color_fill(const u32 *a) {
	Obj *so = obj_of(a[0]);
	u32 f, l, v, w, h;
	WImg *r;
	int rc[4];
	float rgba[4];
	WImg *ci[1];
	u32 cl[1];
	if (!so || !(r = surface_img(so, &f, &l)) || r->depth) return;
	w = dim(r->w, l); h = dim(r->h, l);
	rect_get(a[1], w, h, rc);
	if (rc[0] < 0) rc[0] = 0;
	if (rc[1] < 0) rc[1] = 0;
	if (rc[2] > (int)w) rc[2] = (int)w;
	if (rc[3] > (int)h) rc[3] = (int)h;
	if (rc[2] <= rc[0] || rc[3] <= rc[1]) return;
	rgba[0] = ((a[2] >> 16) & 255) / 255.0f; rgba[1] = ((a[2] >> 8) & 255) / 255.0f; rgba[2] = (a[2] & 255) / 255.0f; rgba[3] = (a[2] >> 24) / 255.0f;
	v = level_view(r, f, l);
	ci[0] = r; cl[0] = l;
	pass_end();
	pass_want(&v, 1, 0, w, h, 0, ci, cl, 0);
	if (rc[0] == 0 && rc[1] == 0 && rc[2] == (int)w && rc[3] == (int)h) { ps_.cload[0] = 1; memcpy(ps_.ccol[0], rgba, 16); }
	else clear_quad(rc[0], rc[1], rc[2], rc[3], 1, rgba, 0, 0, 0, 0);
	pass_end();
}
/* GetRenderTargetData(rt, dst): the GPU's picture read back into the system-memory surface's guest memory */
static u32 wg_rt_data(const u32 *a) {
	Obj *so = obj_of(a[0]), *dso = obj_of(a[1]);
	u32 f, l, w, h, rowb, bpr, *p, g, pitch, y, x;
	WImg *s;
	u8 *buf;
	int gl;
	double t0 = now_ms();
	if (!so || !dso) return 0x8876086cu;
	if (!(s = surface_img(so, &f, &l)) || s->depth || wf_bc(s->wf)) return 0;
	w = dim(s->w, l); h = dim(s->h, l);
	rowb = w * wf_texel(s->wf);
	bpr = (rowb + 255) & ~255u;
	buf = (u8 *)malloc((size_t)bpr * h);
	if (!buf) return 0;
	pass_end();
	atomic_store(&ctl[3], 0);
	p = cmd_put(C_READBACK, 8);
	p[0] = s->tid; p[1] = l; p[2] = f; p[3] = w; p[4] = h; p[5] = bpr; p[6] = (u32)(uintptr_t)buf; p[7] = (u32)((uint64_t)(uintptr_t)buf >> 32);
	flush(0);
	gil_off(&gl);
	while (!atomic_load(&ctl[3])) usleep(200);
	gil_on(gl);
	g = surf_bits(dso, &pitch);
	if (dso->parent) { Obj *t = obj_of(dso->parent); if (t) { g = level_mem(t, dso->face, dso->level); pitch = pitch_of(t->fmt, dim(t->w, dso->level)); } }
	for (y = 0; y < h && y < rows_of(dso->fmt, dso->h ? dso->h : h); y++) {
		const u8 *sr = buf + (size_t)y * bpr;
		u8 *dr = xrc_mem + g + (size_t)y * pitch;
		if (s->wf == WF_BGRA8 && (dso->fmt == 21 || dso->fmt == 22)) memcpy(dr, sr, w * 4 < pitch ? w * 4 : pitch);
		else if (s->wf == WF_BGRA8) { u32 bpp = fmt_bytes(dso->fmt); for (x = 0; x < w && (x + 1) * bpp <= pitch; x++) { u32 c; memcpy(&c, sr + 4 * x, 4); cv_put(dso->fmt, dr + x * bpp, c); } }
		else memcpy(dr, sr, rowb < pitch ? rowb : pitch);
	}
	free(buf);
	{ static int n; if (n++ < 8) WLOG("xrc: webgpu: GetRenderTargetData %ux%u (%.1f ms)\n", w, h, now_ms() - t0); }
	return 0;
}
static void wg_locked(Obj *o, u32 face, u32 level, u32 off, u32 size) {
	if (o->kind == K_VB || o->kind == K_IB) {
		WBuf *b = buf_of(o);
		u32 lo = size ? off : 0, hi = size ? off + size : o->size;
		if (!b) return;
		if (b->dhi <= b->dlo) { b->dlo = lo; b->dhi = hi; }
		else { if (lo < b->dlo) b->dlo = lo; if (hi > b->dhi) b->dhi = hi; }
		if (b->lock_frame != dev.frames) { b->lock_frame = dev.frames; if (++b->nlock >= 3 && !b->streamed) b->streamed = 1; } /* (locked again and again: copied with the draws) */
		return;
	}
	if (o->kind == K_TEX || o->kind == K_CUBE || o->kind == K_VTEX || (o->kind == K_SURF && !o->parent)) {
		WImg *r = (WImg *)o->host;
		if (r && r->magic == H_IMG && face < 6 && level < MAXLEVELS) {
			if (r->cube && !face) { u32 f; for (f = 0; f < 6; f++) r->dirty[f] |= 1u << level; } /* (a cube face's surface locked: told as face 0) */
			else r->dirty[face] |= 1u << level;
		}
	}
}
static void wg_release(Obj *o) {
	void *h = o->host;
	o->host = 0;
	if (!h) return;
	if (((WSh *)h)->magic == H_SH) { WSh *s = (WSh *)h; free(s->code); free(s); return; } /* (its modules and pipelines stay: the ids in the caches) */
	if (((WBuf *)h)->magic == H_BUF) {
		WBuf *b = (WBuf *)h;
		if (b->bid) { u32 *p = cmd_put(C_BUF_FREE, 1); p[0] = b->bid; id_put(&id_buf, b->bid); }
		free(b);
		return;
	}
	if (((WImg *)h)->magic == H_IMG) {
		WImg *r = (WImg *)h;
		u32 v[6 * MAXLEVELS + MAXLEVELS + 1], nv = 0, f, l, *p;
		if (ps_.open || ps_.pending) {
			u32 k;
			int used = ps_.dimg == r;
			for (k = 0; k < ps_.ncv; k++) used |= ps_.cimg[k] == r;
			if (used) pass_end(), ps_.ncv = 0, ps_.dv = 0;
		}
		v[nv++] = r->view;
		for (f = 0; f < 6; f++) for (l = 0; l < MAXLEVELS; l++) if (r->aview[f][l]) v[nv++] = r->aview[f][l];
		for (l = 0; l < MAXLEVELS; l++) if (r->sview[l]) v[nv++] = r->sview[l];
		views_gone(v, nv);
		for (f = 0; f < nv; f++) { p = cmd_put(C_VIEW_FREE, 1); p[0] = v[f]; id_put(&id_view, v[f]); }
		p = cmd_put(C_TEX_FREE, 1); p[0] = r->tid; id_put(&id_tex, r->tid);
		free(r);
	}
}
static void wg_reset(void) { pass_end(); }

/* ============================================================================================ present */
static u32 menu_tex, menu_w, menu_h, menu_ver = ~0u;
static u32 menu_overlay(u32 w, u32 h) {
	static int theme = -1;
	XrcMenuPage pg;
	if (w < 64 || h < 64 || !xrc_menu_is_open()) return 0;
	if (theme < 0) theme = xrc_theme_ready();
	if (!theme) return 0;
	if (menu_w != w || menu_h != h) {
		u32 *p;
		if (menu_tex) { p = cmd_put(C_TEX_FREE, 1); p[0] = menu_tex; }
		menu_tex = id_new(&id_tex);
		p = cmd_put(C_TEX, 8);
		p[0] = menu_tex; p[1] = 1; p[2] = WF_RGBA8; p[3] = w; p[4] = h; p[5] = 1; p[6] = 1; p[7] = 0;
		menu_w = w; menu_h = h; menu_ver = ~0u;
	}
	if (xrc_menu_version() != menu_ver) {
		unsigned ver = xrc_menu_version();
		u32 bpr = (w * 4 + 255) & ~255u, off, *c, y;
		u8 *dp;
		unsigned *page = (unsigned *)malloc((size_t)w * h * 4);
		if (!page || !xrc_menu_page(&pg)) { free(page); return menu_tex; }
		xrc_theme_paint(page, (int)w, (int)h, &pg);
		data_room(bpr * h, 256);
		off = data_alloc(bpr * h, 256, (void **)&dp);
		for (y = 0; y < h; y++) memcpy(dp + (size_t)y * bpr, page + (size_t)y * w, (size_t)w * 4);
		free(page);
		c = cmd_put(C_COPY_B2T, 11);
		c[0] = off; c[1] = bpr; c[2] = h; c[3] = menu_tex; c[4] = 0; c[5] = 0; c[6] = 0; c[7] = 0; c[8] = w; c[9] = h; c[10] = 1;
		menu_ver = ver;
	}
	return menu_tex;
}
static double fr_last, fr_acc;
static void wg_present(void) {
	Obj *bb = obj_of(dev.backbuf);
	u32 f, l, *p;
	WImg *r = bb ? surface_img(bb, &f, &l) : 0;
	double t = now_ms();
	pass_end();
	if (r) {
		u32 mt;
		pass_end();
		mt = menu_overlay(dim(r->w, l), dim(r->h, l));
		p = cmd_put(C_PRESENT, 4);
		p[0] = level_view(r, f, l); p[1] = dim(r->w, l); p[2] = dim(r->h, l); p[3] = mt;
	}
	flush(1);
	st.frames++;
	if (fr_last) fr_acc += t - fr_last;
	fr_last = t;
	if (stats_on && st.frames >= 60) {
		WLOG("xrc: webgpu: %.1f fps (%.1f ms/frame): draws %.0f/frame (%.0f skipped), backend %.2f ms/frame (%.2f with threads waiting for the GIL), main blocked %.2f + %.2f ms to the GIL (%.0f waits)/frame, yields %.2f ms (%.0f)/frame, waits %.2f ms/frame, "
		     "%.1f flushes/frame, data %.0f KB/frame, uploads %.0f (%.0f KB), new pipelines %.0f, bind groups %.0f, feedback %.0f, depth size misses %.0f\n",
		     fr_acc > 0 ? st.frames * 1000.0 / fr_acc : 0, fr_acc / st.frames, st.draws / st.frames, st.skipped, st.be_ms / st.frames, st.bew_ms / st.frames, xrc_mb_us[0] / 1000.0 / st.frames, xrc_mb_us[1] / 1000.0 / st.frames, xrc_mb_us[2] / st.frames, xrc_mb_us[3] / 1000.0 / st.frames, xrc_mb_us[4] / st.frames, st.wait_ms / st.frames,
		     st.flushes / st.frames, st.data / st.frames / 1024, st.uploads, st.tex_bytes / 1024, st.pipes, st.bgs, st.feedback, st.dsmis);
		memset(&st, 0, sizeof st);
		memset(xrc_mb_us, 0, sizeof xrc_mb_us);
		fr_acc = 0;
	}
}

static const D3Backend wg_be = {wg_draw, wg_clear, wg_present, wg_locked, wg_release, wg_stretch, wg_color_fill, wg_rt_data, wg_reset};
const D3Backend *d3_be_init(void) {
	const char *e = xrc_getenv("XRC_GPU");
	u32 k, *p;
	static const D3Backend *chosen;
	if (chosen) return chosen; /* (a device made again: the same renderer, its objects kept) */
	if (!e || strcmp(e, "webgpu")) { WLOG("xrc: webgpu: not used (XRC_GPU=%s): the software renderer\n", e ? e : ""); return sw_be_init(); }
	have_bc = xrc_getenv("XRC_WGPU_BC") && atoi(xrc_getenv("XRC_WGPU_BC")) == 1;
	have_f32blend = xrc_getenv("XRC_WGPU_F32BLEND") && atoi(xrc_getenv("XRC_WGPU_F32BLEND")) == 1;
	have_d32s8 = xrc_getenv("XRC_WGPU_D32S8") && atoi(xrc_getenv("XRC_WGPU_D32S8")) == 1;
	stats_on = xrc_getenv("XRC_WGPU_STATS") && atoi(xrc_getenv("XRC_WGPU_STATS"));
	for (k = 0; k < 2; k++) bt[k].data = (unsigned char *)malloc(RING + 4096);
	/* the placeholders: 1x1 (0, 0, 0, 1) 2D, cube, volume */
	for (k = 2; k <= 4; k++) {
		u32 off, *c, f;
		u8 *dp;
		dummy_tex[k] = id_new(&id_tex);
		p = cmd_put(C_TEX, 8);
		p[0] = dummy_tex[k]; p[1] = k == 4 ? 3 : 1; p[2] = WF_BGRA8; p[3] = 1; p[4] = 1; p[5] = k == 3 ? 6 : 1; p[6] = 1; p[7] = 0;
		dummy_view[k] = id_new(&id_view);
		p = cmd_put(C_VIEW, 8);
		p[0] = dummy_view[k]; p[1] = dummy_tex[k]; p[2] = k == 4 ? 3 : k == 3 ? 2 : 1; p[3] = 0; p[4] = 1; p[5] = 0; p[6] = k == 3 ? 6 : 1; p[7] = 0;
		for (f = 0; f < (k == 3 ? 6u : 1u); f++) {
			data_room(256, 256);
			off = data_alloc(256, 256, (void **)&dp);
			memset(dp, 0, 256); dp[3] = 255;
			c = cmd_put(C_COPY_B2T, 11);
			c[0] = off; c[1] = 256; c[2] = 1; c[3] = dummy_tex[k]; c[4] = 0; c[5] = 0; c[6] = 0; c[7] = f; c[8] = 1; c[9] = 1; c[10] = 1;
		}
	}
	specials_init();
	(void)ubo_zero;
	WLOG("xrc: webgpu: the renderer (BC textures %s, float32 blending %s)\n", have_bc ? "yes" : "no (decoded)", have_f32blend ? "yes" : "no");
	return chosen = &wg_be;
}
#endif
