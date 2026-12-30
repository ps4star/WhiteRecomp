/* hle_d3d9.c -- Direct3D 9 (d3d9.dll), headless: a device that keeps the state the game sets and the memory of the
 * resources it creates and locks, and draws nothing yet (a rendering backend goes under the same objects later).
 *
 * Objects are guest memory {vtable, id} like the other COM objects (hle_com.c); id indexes the host-side object
 * table. Every method of the interfaces is in the vtables: the ones here run, a setter / draw without its own
 * function is accepted (D3D_OK, its arguments popped: the generic handler knows each method's argument count), and
 * anything else stops the run with Interface::Method. Reference counts are kept; a resource's memory is freed when it
 * reaches 0. The adapter is one fixed GPU (NVIDIA-like, shader model 3, 1 GB). */
#include <stdio.h>
#include "xrc_env.h" /* (the environment: xrc_getenv / xrc_setenv) */
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <math.h>
#ifdef _WIN32 /* (windows.h clashes with names here) */
__declspec(dllimport) void *__stdcall GetCurrentProcess(void);
__declspec(dllimport) int __stdcall GetProcessTimes(void *, unsigned long long *, unsigned long long *, unsigned long long *, unsigned long long *);
__declspec(dllimport) void *__stdcall GetCurrentThread(void);
__declspec(dllimport) int __stdcall GetThreadTimes(void *, unsigned long long *, unsigned long long *, unsigned long long *, unsigned long long *);
__declspec(dllimport) int __stdcall QueryThreadCycleTime(void *, unsigned long long *);
#if defined(__x86_64__) || defined(__i386__)
#include <x86intrin.h> /* (__rdtsc) */
#else /* (Windows on ARM: the virtual counter, CNTVCT_EL0) */
static inline unsigned long long __rdtsc(void) { unsigned long long v; __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v)); return v; }
#endif
#endif
#include "hle_d3d9.h"
#include "xrc_mem.h"
#include "xrc_rlach.h"
#include "xrc_menu.h"
#include "xrc_theme.h"

#define A(i) xrc_arg(c, (i))
#define RET(v, n) do { c->eax = (u32)(v); xrc_stdcall_ret(c, (n)); return; } while (0)
#define S(a) ((char *)(xrc_mem + (u32)(a)))

#define D3D_OK 0u
#define D3DERR_NOTAVAILABLE 0x8876086au
#define D3DERR_INVALIDCALL 0x8876086cu
#define E_NOINTERFACE 0x80004002u
#define E_OUTOFMEMORY 0x8007000eu
#define D3DERR_OUTOFVIDEOMEMORY 0x8876017cu

/* a guest range [a, a + n) inside guest memory: what a host memcpy / memset at xrc_mem + a may touch (M32 & co. wrap at
 * 4 GB; a plain copy does not, and would run past the reservation) */
static inline int guest_span(u32 a, unsigned long long n) { return (unsigned long long)a + n <= XRC_GUEST_SIZE; }
#ifndef XRC_NO_TOOLS
static void dt_frame(void); /* (XRC_DRAW_TRACE, below) */
#endif
/* the largest resource made: its levels and faces together (D3D's own limits are lower; a size past this one is a
 * garbage argument, and its byte count would overflow the u32 sizes below) */
#define MAX_RES_BYTES 0x40000000ull
#define MAX_DIM 16384u

static int disp_w(void) { const char *e = xrc_getenv("XRC_WIDTH"); return e && atoi(e) > 0 ? atoi(e) : 1280; }
static int disp_h(void) { const char *e = xrc_getenv("XRC_HEIGHT"); return e && atoi(e) > 0 ? atoi(e) : 720; }
static int trace = -1;
static int tracing(void) {
	if (trace < 0) trace = xrc_getenv("XRC_TRACE_D3D") != 0;
	return trace;
}

#define NAME(m, a) #m,
#define NARG(m, a) a,
#define DEFI(id, name, LIST) \
	static const char *const id##_m[] = {LIST(NAME)}; \
	static const int id##_a[] = {LIST(NARG)}; \
	static Iface id = {name, id##_m, id##_a, (int)(sizeof id##_a / sizeof id##_a[0]), 0};
DEFI(if_d3d9, "IDirect3D9", I_D3D9)
DEFI(if_dev, "IDirect3DDevice9", I_DEVICE)
DEFI(if_tex, "IDirect3DTexture9", I_TEXTURE)
DEFI(if_cube, "IDirect3DCubeTexture9", I_CUBE)
DEFI(if_vtex, "IDirect3DVolumeTexture9", I_VOLTEX)
DEFI(if_surf, "IDirect3DSurface9", I_SURFACE)
DEFI(if_vol, "IDirect3DVolume9", I_VOLUME)
DEFI(if_vb, "IDirect3DVertexBuffer9", I_VB)
DEFI(if_ib, "IDirect3DIndexBuffer9", I_IB)
DEFI(if_decl, "IDirect3DVertexDeclaration9", I_DECL)
DEFI(if_vs, "IDirect3DVertexShader9", I_SHADER)
DEFI(if_ps, "IDirect3DPixelShader9", I_SHADER)
DEFI(if_query, "IDirect3DQuery9", I_QUERY)
DEFI(if_sb, "IDirect3DStateBlock9", I_SB)
DEFI(if_swap, "IDirect3DSwapChain9", I_SWAP)
DEFI(if_ctab, "ID3DXConstantTable", I_CTAB)
DEFI(if_buf, "ID3DXBuffer", I_BUF)
Iface *const d3_ifaces[] = {&if_d3d9, &if_dev, &if_tex, &if_cube, &if_vtex, &if_surf, &if_vol, &if_vb,
                                &if_ib, &if_decl, &if_vs, &if_ps, &if_query, &if_sb, &if_swap, &if_ctab, &if_buf};
#define NIFACES (int)(sizeof d3_ifaces / sizeof d3_ifaces[0])
const int d3_nifaces = NIFACES;
#define ifaces d3_ifaces

static u32 vtable_of(Iface *f) {
	if (!f->vtable) {
		char nm[96];
		int k;
		f->vtable = xrc_heap_alloc(4u * (u32)f->n, 1);
		for (k = 0; k < f->n; k++) {
			snprintf(nm, sizeof nm, "%s::%s", f->iface, f->m[k]);
			M32(f->vtable + 4u * (u32)k) = xrc_import_slot("d3d9", nm);
		}
	}
	return f->vtable;
}

/* ============================================================================================ objects */
/* the table is allocated in chunks that never move: Obj pointers stay valid while new objects are created */
#define OCHUNK 1024
#define MAXCHUNKS 1024
Obj *d3_ochunks[MAXCHUNKS];
u32 d3_nobjs;
#define ochunks d3_ochunks
#define nobjs d3_nobjs
static u32 cap_objs;
static u32 free_hint = 1; /* no free object below it */
#define OBJ(i) (ochunks[(u32)(i) / OCHUNK][(u32)(i) % OCHUNK])
/* Dev's Obj caches (hle_d3d9.h: each obj_of of its bound pointer) kept so when obj_of's answer changes without a bind:
 * an object freed while bound -- only by an extra Release of the game's (a bound one holds a reference) -- is no cache's
 * (its slot reused for another object: never reached through a stale cache), and an object made at a pointer still
 * bound (that freed one's 16 bytes given to it) is that slot's, as obj_of would find it. ~60 compares an object made or
 * freed */
int d3_ocache = 1;
#define DEV_OCACHES(X) \
	X(dev.rt[0], dev.rto[0]) X(dev.rt[1], dev.rto[1]) X(dev.rt[2], dev.rto[2]) X(dev.rt[3], dev.rto[3]) X(dev.ds, dev.dso) \
	X(dev.ib, dev.ibo) X(dev.decl, dev.declo) X(dev.vs, dev.vso) X(dev.ps, dev.pso)
static void dev_obj_gone(Obj *o) {
	int k;
	for (k = 0; k < 32; k++) if (dev.texo[k] == o) dev.texo[k] = 0;
	for (k = 0; k < 16; k++) if (dev.vbo[k] == o) dev.vbo[k] = 0;
#define X(g_, o_) if (o_ == o) o_ = 0;
	DEV_OCACHES(X)
#undef X
}
static void dev_obj_made(u32 g, Obj *o) {
	int k;
	if (!g) return; /* (an empty slot is none's) */
	for (k = 0; k < 32; k++) if (dev.tex[k] == g) dev.texo[k] = o;
	for (k = 0; k < 16; k++) if (dev.stream[k][0] == g) dev.vbo[k] = o;
#define X(g_, o_) if (g_ == g) o_ = o;
	DEV_OCACHES(X)
#undef X
}
/* (o is about to be freed: the next new_obj looks from it) */
static void obj_freed(Obj *o) { u32 i = M32(o->guest + 4); if (i && i < free_hint) free_hint = i; dev_obj_gone(o); }
/* an object's guest block {vtable, id, marker} freed: its marker cleared first (a pointer kept to it is no object's,
 * whatever object its id is given to next) */
static void guest_free(u32 g) { M32(g + 8) = 0; xrc_heap_free(g); }
static void hdt_drop(XCtx *c, u32 hd); /* (HD textures: below, by SetTexture) */
#if defined(XRC_VULKAN) && !defined(__EMSCRIPTEN__)
static void hdm_frame(void);
#endif
static u32 hd_app[32];

static u32 new_obj(int kind, Iface *f) {
	u32 i;
	for (i = free_hint > 1 ? free_hint : 1; i < nobjs; i++)
		if (OBJ(i).kind == K_FREE) break;
	free_hint = i + 1;
	if (i >= nobjs) {
		if (nobjs == 0) nobjs = 1; /* id 0: none */
		if (nobjs >= cap_objs) {
			if (cap_objs / OCHUNK == MAXCHUNKS) xrc_fatal(0, "d3d9: too many objects");
			ochunks[cap_objs / OCHUNK] = (Obj *)calloc(OCHUNK, sizeof(Obj));
			if (!ochunks[cap_objs / OCHUNK]) xrc_fatal(0, "d3d9: out of memory for the object table");
			cap_objs += OCHUNK;
		}
		i = nobjs++;
	}
	memset(&OBJ(i), 0, sizeof(Obj));
	OBJ(i).kind = kind;
	OBJ(i).refs = 1;
	{ static u32 serial; OBJ(i).serial = ++serial; }
	OBJ(i).guest = xrc_heap_alloc(16, 1);
	M32(OBJ(i).guest) = vtable_of(f);
	M32(OBJ(i).guest + 4) = i;
	M32(OBJ(i).guest + 8) = 0xd3d90b1eu;
	dev_obj_made(OBJ(i).guest, &OBJ(i));
	return i;
}

static Obj *self(XCtx *c) {
	Obj *o = obj_of(A(0));
	if (!o) xrc_fatal(c, "d3d9: %s on a bad object %08x", xrc_cur_import, A(0));
	return o;
}

/* formats: bytes per pixel, or per 4x4 block for the DXT ones */
#define FOURCC(a, b, c_, d) ((u32)(a) | (u32)(b) << 8 | (u32)(c_) << 16 | (u32)(d) << 24)
int is_dxt(u32 f) { return f == FOURCC('D', 'X', 'T', '1') || (f >= FOURCC('D', 'X', 'T', '2') && f <= FOURCC('D', 'X', 'T', '5')) || f == FOURCC('A', 'T', 'I', '1') || f == FOURCC('A', 'T', 'I', '2'); }
u32 fmt_bytes(u32 f) {
	if (is_dxt(f)) return f == FOURCC('D', 'X', 'T', '1') || f == FOURCC('A', 'T', 'I', '1') ? 8 : 16;
	switch (f) {
	case 28: case 50: case 41: return 1;                       /* A8 L8 P8 */
	case 23: case 24: case 25: case 26: case 51: case 80: case 81: case 111: case 60: case 70: return 2;
	case 36: case 113: case 115: case 64: return 8;            /* A16B16G16R16 (F) G32R32F Q16W16V16U16 */
	case 116: return 16;                                        /* A32B32G32R32F */
	default: return 4;
	}
}
u32 pitch_of(u32 f, u32 w) { return is_dxt(f) ? ((w + 3) / 4 ? (w + 3) / 4 : 1) * fmt_bytes(f) : w * fmt_bytes(f); }
u32 rows_of(u32 f, u32 h) { return is_dxt(f) ? ((h + 3) / 4 ? (h + 3) / 4 : 1) : h; }
u32 dim(u32 x, u32 l) { x >>= l; return x ? x : 1; }
u32 level_size(Obj *o, u32 l) { return pitch_of(o->fmt, dim(o->w, l)) * rows_of(o->fmt, dim(o->h, l)) * (o->kind == K_VTEX ? dim(o->d, l) : 1); }
static u32 nlevels(u32 w, u32 h, u32 d, u32 want) {
	u32 n = 1, m = w > h ? w : h;
	if (d > m) m = d;
	while (m > 1) { m >>= 1; n++; }
	if (want && want < n) n = want;
	return n > MAXLEVELS ? MAXLEVELS : n;
}

/* (c, here and below: the calling thread's context -- every release can free an object whose private data holds a
 * guest interface, Released on it (pd_free): never another thread's registers and stack) */
static void release_obj(XCtx *c, Obj *o);
static void dev_released(XCtx *c);
static void ct_el_drop(Obj *o);
static unsigned n_ct_el;
static u32 surface_mem(Obj *o);
/* private data (SetPrivateData): see r_SetPrivateData */
typedef struct { u32 obj, guid[4], data, size, iunk; } PData;
static PData *pdata;
static unsigned npdata, cap_pdata;
static void pd_free(XCtx *c, Obj *o, PData *p);
static void pd_free_all(XCtx *c, Obj *o);
static void xrc_call_guest_addref(XCtx *c, u32 i);
static void xrc_call_guest_release(XCtx *c, u32 i);
/* a level surface's references are its texture's (as in D3D9: the surface lives as long as the container) */
static Obj *counted(u32 g) {
	Obj *o = obj_of(g);
	if (o && o->parent) o = obj_of(o->parent);
	return o;
}
static void addref_now(u32 g) { Obj *o = counted(g); if (o) o->refs++; }
static void release_now(XCtx *c, u32 g) {
	Obj *o = counted(g);
	if (o && o->refs && --o->refs == 0) release_obj(c, o);
}
/* the references of binds (bind: SetTexture, SetStreamSource, ...), deferred: ~1600 bind changes a frame in battle, mostly
 * the same few objects bound and unbound again, each a reference taken and one let go -- in the guest object and in
 * its Obj, two cache misses each. Their net counts wait here (keyed by the guest pointer) until anything else reads
 * or changes a count (ref_flush: addref_g / release_g / AddRef / Release / ...), or the frame ends; a count a bind
 * lets go of is never let go before the binds that take one (the takes are applied first). XRC_D3D_REF_NOW=1: at once */
#define RP_N 512
static struct { u32 g; int d; } rp[RP_N];
static u16 rp_used[RP_N];
static unsigned rp_n;
static int rp_off = -1;
/* (the pending counts taken out of the table first, then applied: a release here can free an object whose own release
 * lets go of others -- release_g, ref_flush -- which would otherwise apply this flush's takes a second time and empty
 * the table under this loop) */
static void ref_flush_(XCtx *c) {
	struct { u32 g; int d; } t[RP_N / 2 + 1];
	unsigned k, n = rp_n;
	for (k = 0; k < n; k++) {
		t[k].g = rp[rp_used[k]].g; t[k].d = rp[rp_used[k]].d;
		rp[rp_used[k]].g = 0; rp[rp_used[k]].d = 0;
	}
	rp_n = 0;
	for (k = 0; k < n; k++) /* (the takes first) */
		if (t[k].d > 0) { Obj *o = counted(t[k].g); if (o) o->refs += (u32)t[k].d; }
	for (k = 0; k < n; k++) { int d = t[k].d; while (d++ < 0) release_now(c, t[k].g); }
}
static inline void ref_flush(XCtx *c) { if (rp_n) ref_flush_(c); }
static void ref_defer(XCtx *c, u32 g, int d) {
	u32 i;
	if (rp_off < 0) rp_off = xrc_getenv("XRC_D3D_REF_NOW") != 0;
	if (rp_off) { if (d > 0) addref_now(g); else release_now(c, g); return; }
	if (rp_n >= RP_N / 2) ref_flush_(c);
	for (i = (g * 2654435761u) >> 23; rp[i].g && rp[i].g != g; i = (i + 1) & (RP_N - 1)) {}
	if (!rp[i].g) { rp[i].g = g; rp_used[rp_n++] = (u16)i; }
	rp[i].d += d;
}
static void addref_g(XCtx *c, u32 g) { ref_flush(c); addref_now(g); }
static void release_g(XCtx *c, u32 g) { ref_flush(c); release_now(c, g); }
/* bound objects keep a reference while bound. os: the slot's Obj cache (Dev's; 0: a slot without one -- hd_app) */
static void bind(XCtx *c, u32 *slot, Obj **os, u32 g) {
	if (*slot == g) return; /* (rebinding what is bound: the same references -- and the same Obj) */
	if (g) ref_defer(c, g, 1);
	if (*slot) ref_defer(c, *slot, -1);
	*slot = g;
	if (os) *os = obj_of(g); /* (after: a release above may free the old one, taking it out of the caches) */
}
static void release_obj(XCtx *c, Obj *o) {
	int f, l;
	if (o->parent) { /* a level surface: it lives as long as its texture */
		o->refs = 0;
		return;
	}
	for (f = 0; f < 6; f++)
		for (l = 0; l < MAXLEVELS; l++) {
			if (o->lvl[f][l]) xrc_heap_free(o->lvl[f][l]);
			if (o->sub[f][l]) {
				Obj *s = obj_of(o->sub[f][l]);
				if (s) { pd_free_all(c, s); ref_d3d_release(s); obj_freed(s); guest_free(s->guest); s->kind = K_FREE; }
			}
		}
	if (o->hd) { u32 hd = o->hd; o->hd = 0; hdt_drop(c, hd); }
	if (o->kind == K_CTAB && n_ct_el) ct_el_drop(o);
	if (o->mem) xrc_heap_free(o->mem);
	if (o->kind == K_DEV) dev_released(c);
	pd_free_all(c, o);
	ref_d3d_release(o);
	obj_freed(o);
	guest_free(o->guest);
	o->kind = K_FREE;
}

/* a guest interface's AddRef / Release (private data's D3DSPD_IUNKNOWN pointers): ours counted here, the game's
 * called on the calling thread's context */
static void xrc_call_guest_addref(XCtx *c, u32 i) {
	if (obj_of(i)) { addref_g(c, i); return; }
	if (c) xrc_call_guest(c, M32(M32(i) + 4), 1, &i);
}
static void xrc_call_guest_release(XCtx *c, u32 i) {
	if (obj_of(i)) { release_g(c, i); return; }
	if (c) xrc_call_guest(c, M32(M32(i) + 8), 1, &i);
}

/* ============================================================================================ IUnknown */
static void m_AddRef(XCtx *c) { Obj *o; ref_flush(c); o = counted(A(0)); RET(o ? ++o->refs : 0, 1); }
static void m_Release(XCtx *c) {
	Obj *o = self(c);
	ref_flush(c);
	u32 r;
	if (o->parent) { /* level surfaces count on the texture */
		Obj *p = obj_of(o->parent);
		r = p && p->refs ? p->refs - 1 : 0;
		release_g(c, o->parent);
		RET(r, 1);
	}
	r = o->refs ? o->refs - 1 : 0;
	release_g(c, A(0));
	RET(r, 1);
}
static void m_QueryInterface(XCtx *c) { /* the object itself for any interface it could be asked for */
	if (!A(2)) RET(0x80004003u /* E_POINTER */, 3);
	addref_g(c, A(0));
	M32(A(2)) = A(0);
	RET(D3D_OK, 3);
}
u32 the_dev;
static void m_GetDevice(XCtx *c) {
	if (!A(1)) RET(D3DERR_INVALIDCALL, 2);
	M32(A(1)) = the_dev;
	if (the_dev) addref_g(c, the_dev);
	RET(the_dev ? D3D_OK : D3DERR_INVALIDCALL, 2);
}

/* the generic method: setters / draws are accepted; anything else is not implemented */
static int nargs_of(const char *name) {
	const char *m = strstr(name, "::");
	int k, i;
	char iface[64];
	if (!m || (size_t)(m - name) >= sizeof iface) return -1;
	memcpy(iface, name, (size_t)(m - name));
	iface[m - name] = 0;
	for (k = 0; k < NIFACES; k++) {
		if (strcmp(ifaces[k]->iface, iface)) continue;
		for (i = 0; i < ifaces[k]->n; i++)
			if (strcmp(ifaces[k]->m[i], m + 2) == 0) return ifaces[k]->nargs[i];
	}
	return -1;
}
static unsigned long long ndraws;
const D3Backend *d3_be;
#if !defined(XRC_VULKAN) && !defined(XRC_SWR) /* (XRC_SWR: sw_d3d9.c, the software renderer) */
const D3Backend *d3_be_init(void) { return 0; }
#endif
/* XRC_D3D_SURVEY=DIR: what the game draws with (for the rendering backend): every shader's bytecode to DIR/<id>.vs|ps,
 * and DIR/survey.txt (rewritten every 600 frames): per draw method / primitive type, shader pairs, fixed-function
 * draws, each render / sampler state's values at draws, the formats of the textures and targets drawn with */
static const char *survey_dir(void) { static const char *d; static int k; if (!k) { d = xrc_tool_env("XRC_D3D_SURVEY"); k = 1; } return d; }
#define SV_MAXV 12
static u32 sv_rs[256][SV_MAXV], sv_ss[16][SV_MAXV], sv_tfmt[64], sv_rtfmt[16], sv_dsfmt[16], sv_decl_t[32], sv_decl_u[32];
static unsigned sv_nrs[256], sv_nss[16];
static unsigned long long sv_draw[4][8], sv_ffp_vs, sv_ffp_ps, sv_fvf_draws, sv_inst, sv_ntex[17], sv_mrt[5];
static u32 sv_pair[4096][2]; static unsigned long long sv_pairn[4096]; static unsigned sv_npair;
static void sv_add(u32 *set, unsigned *n, u32 v, unsigned max) { unsigned k; for (k = 0; k < *n; k++) if (set[k] == v) return; if (*n < max) set[(*n)++] = v; }
static void sv_add0(u32 *set, u32 v, unsigned max) { unsigned k; for (k = 0; k < max && set[k]; k++) if (set[k] == v) return; if (k < max) set[k] = v; }
static void survey_draw(int kind, u32 prim) {
	unsigned k, nt = 0, nrt = 0;
	if (!survey_dir()) return;
	sv_draw[kind][prim & 7]++;
	if (!dev.vs) sv_ffp_vs++;
	if (!dev.ps) sv_ffp_ps++;
	if (!dev.decl) sv_fvf_draws++;
	if (dev.freq[0] & 0x40000000u) sv_inst++;
	for (k = 0; k < sv_npair; k++) if (sv_pair[k][0] == dev.vs && sv_pair[k][1] == dev.ps) break;
	if (k == sv_npair && k < 4096) { sv_pair[k][0] = dev.vs; sv_pair[k][1] = dev.ps; sv_npair++; }
	if (k < 4096) sv_pairn[k]++;
	for (k = 0; k < 256; k++) sv_add(sv_rs[k], &sv_nrs[k], dev.rs[k], SV_MAXV);
	for (k = 0; k < 20; k++) {
		Obj *t = obj_of(dev.tex[k]);
		if (!t) continue;
		nt++;
		sv_add0(sv_tfmt, t->fmt | (u32)t->kind << 24, 64);
		if (k < 16) { unsigned j; for (j = 0; j < 14; j++) sv_add(sv_ss[j], &sv_nss[j], dev.ss[k][j], SV_MAXV); }
	}
	sv_ntex[nt > 16 ? 16 : nt]++;
	for (k = 0; k < 4; k++) { Obj *r = obj_of(dev.rt[k]); if (r) { nrt++; sv_add0(sv_rtfmt, r->fmt, 16); } }
	sv_mrt[nrt]++;
	{ Obj *d = obj_of(dev.ds); if (d) sv_add0(sv_dsfmt, d->fmt, 16); }
	{
		Obj *d = obj_of(dev.decl);
		if (d) for (k = 0; k + 1 < d->size; k++) {
			sv_add0(sv_decl_t, 1 + M8(d->mem + 8 * k + 4), 32);
			sv_add0(sv_decl_u, 1 + (M8(d->mem + 8 * k + 6) | M8(d->mem + 8 * k + 7) << 8), 32);
		}
	}
}
static void survey_write(void) {
	char p[1024];
	FILE *f;
	unsigned k, j;
	static const char *const dn[4] = {"DrawPrimitive", "DrawIndexedPrimitive", "DrawPrimitiveUP", "DrawIndexedPrimitiveUP"};
	if (!survey_dir()) return;
	snprintf(p, sizeof p, "%s/survey.txt", survey_dir());
	if (!(f = fopen(p, "w"))) return;
	fprintf(f, "frames %llu\n", dev.frames);
	for (k = 0; k < 4; k++) for (j = 0; j < 8; j++) if (sv_draw[k][j]) fprintf(f, "draw %s prim %u: %llu\n", dn[k], j, sv_draw[k][j]);
	fprintf(f, "no vs %llu, no ps %llu, fvf (no decl) %llu, instanced %llu\n", sv_ffp_vs, sv_ffp_ps, sv_fvf_draws, sv_inst);
	fprintf(f, "textures bound per draw:"); for (k = 0; k < 17; k++) if (sv_ntex[k]) fprintf(f, " %u:%llu", k, sv_ntex[k]); fprintf(f, "\n");
	fprintf(f, "render targets per draw:"); for (k = 0; k < 5; k++) if (sv_mrt[k]) fprintf(f, " %u:%llu", k, sv_mrt[k]); fprintf(f, "\n");
	fprintf(f, "texture formats (kind<<24|fmt):"); for (k = 0; k < 64 && sv_tfmt[k]; k++) fprintf(f, " %08x", sv_tfmt[k]); fprintf(f, "\n");
	fprintf(f, "rt formats:"); for (k = 0; k < 16 && sv_rtfmt[k]; k++) fprintf(f, " %u", sv_rtfmt[k]); fprintf(f, "\n");
	fprintf(f, "ds formats:"); for (k = 0; k < 16 && sv_dsfmt[k]; k++) fprintf(f, " %u", sv_dsfmt[k]); fprintf(f, "\n");
	fprintf(f, "decl types+1:"); for (k = 0; k < 32 && sv_decl_t[k]; k++) fprintf(f, " %u", sv_decl_t[k]); fprintf(f, "\n");
	fprintf(f, "decl usage+1|idx<<8:"); for (k = 0; k < 32 && sv_decl_u[k]; k++) fprintf(f, " %x", sv_decl_u[k]); fprintf(f, "\n");
	for (k = 0; k < 256; k++) if (sv_nrs[k] > 1 || (sv_nrs[k] == 1 && sv_rs[k][0])) {
		fprintf(f, "rs %u:", k); for (j = 0; j < sv_nrs[k]; j++) fprintf(f, " %x", sv_rs[k][j]); fprintf(f, "%s\n", sv_nrs[k] == SV_MAXV ? " ..." : "");
	}
	for (k = 0; k < 14; k++) if (sv_nss[k]) { fprintf(f, "ss %u:", k); for (j = 0; j < sv_nss[k]; j++) fprintf(f, " %x", sv_ss[k][j]); fprintf(f, "\n"); }
	fprintf(f, "shader pairs %u\n", sv_npair);
	for (k = 0; k < sv_npair; k++) {
		Obj *v = obj_of(sv_pair[k][0]), *q = obj_of(sv_pair[k][1]);
		fprintf(f, "pair vs %u ps %u: %llu\n", v ? M32(sv_pair[k][0] + 4) : 0, q ? M32(sv_pair[k][1] + 4) : 0, sv_pairn[k]);
	}
	fclose(f);
}
static void survey_shader(u32 g, u32 mem, u32 n, int ps) {
	char p[1024];
	FILE *f;
	if (!survey_dir()) return;
	snprintf(p, sizeof p, "%s/%u.%s", survey_dir(), M32(g + 4), ps ? "ps" : "vs");
	if ((f = fopen(p, "wb"))) { fwrite(xrc_mem + mem, 1, n, f); fclose(f); }
}
/* (each import name's answer kept, by its pointer -- imps[].name, fixed: the lookup below is string compares over every
 * interface's methods, and 2026-11-22's hitch profile found it most of some slow frames' main-thread time) */
static void m_generic(XCtx *c) {
	static struct { const char *p; int n; int draw; } gc[512];
	const char *name = xrc_cur_import, *m;
	unsigned s = (unsigned)(((uintptr_t)name >> 3) & 511);
	if (gc[s].p != name) {
		static const char *const accept[] = {"Set", "Draw", "Begin", "End", "Clear", "LightEnable", "Multiply", "Evict",
		                                     "Update", "Stretch", "ColorFill", "Free", "PreLoad", "GenerateMip", "AddDirty",
		                                     "Delete", "Apply", "Capture", "Issue", "ProcessVertices", "ShowCursor"};
		unsigned k;
		int n = nargs_of(name);
		m = strstr(name, "::");
		if (n < 0 || !m) xrc_fatal(c, "d3d9: unknown method %s", name);
		for (k = 0; k < sizeof accept / sizeof accept[0] && strncmp(m + 2, accept[k], strlen(accept[k])); k++) {}
		if (k == sizeof accept / sizeof accept[0]) xrc_fatal(c, "d3d9: %s is not implemented yet", name);
		gc[s].n = n;
		gc[s].draw = m[2] == 'D' && m[3] == 'r';
		gc[s].p = name;
	}
	if (gc[s].draw) ndraws++;
	RET(D3D_OK, gc[s].n);
}

/* ============================================================================================ IDirect3D9 */
#define NMODES 7
static const u32 modes[NMODES][2] = {{640, 480}, {800, 600}, {1024, 768}, {1280, 720}, {1280, 1024}, {1600, 900}, {1920, 1080}};
static void d_RegisterSoftwareDevice(XCtx *c) { RET(D3DERR_NOTAVAILABLE, 2); }
static void d_GetAdapterCount(XCtx *c) { RET(1, 1); }
/* D3DADAPTER_IDENTIFIER9: Driver[512] Description[512] DeviceName[32] DriverVersion(1056) VendorId DeviceId SubSysId
 * Revision DeviceIdentifier(1080, GUID) WHQLLevel(1096) */
static void d_GetAdapterIdentifier(XCtx *c) {
	u32 p = A(3);
	if (A(1) != 0) RET(D3DERR_INVALIDCALL, 4);
	memset(xrc_mem + p, 0, 1100);
	snprintf(S(p), 512, "nvd3dum.dll");
	snprintf(S(p + 512), 512, "NVIDIA GeForce GTX 560");
	snprintf(S(p + 1024), 32, "\\\\.\\DISPLAY1");
	M32(p + 1056) = 0x00000fd4u | (0x000dU << 16); M32(p + 1060) = 0x00090012u; /* 9.18.13.4052 */
	M32(p + 1064) = 0x10de; M32(p + 1068) = 0x1201; M32(p + 1072) = 0; M32(p + 1076) = 0xa1;
	M32(p + 1080) = 0xd7b71e3eu; M32(p + 1084) = 0x41c111e9u; M32(p + 1088) = 0x6800cd70u; M32(p + 1092) = 0x35c3a6c9u;
	M32(p + 1096) = 1;
	RET(D3D_OK, 4);
}
static int display_format(u32 f) { return f == 22 || f == 23; } /* X8R8G8B8, R5G6B5 */
static void d_GetAdapterModeCount(XCtx *c) { RET(display_format(A(2)) ? NMODES : 0, 3); }
static void put_mode(u32 p, u32 w, u32 h, u32 f) { M32(p) = w; M32(p + 4) = h; M32(p + 8) = 60; M32(p + 12) = f; }
static void d_EnumAdapterModes(XCtx *c) {
	if (!display_format(A(2)) || A(3) >= NMODES) RET(D3DERR_INVALIDCALL, 5);
	put_mode(A(4), modes[A(3)][0], modes[A(3)][1], A(2));
	RET(D3D_OK, 5);
}
static void d_GetAdapterDisplayMode(XCtx *c) { put_mode(A(2), (u32)disp_w(), (u32)disp_h(), 22); RET(D3D_OK, 3); }
static void d_CheckDeviceType(XCtx *c) { RET(D3D_OK, 6); }
/* CheckDeviceFormat(adapter, type, adapterFmt, usage, rtype, fmt) */
static void d_CheckDeviceFormat(XCtx *c) {
	u32 f = A(6), usage = A(4);
	int ok;
	switch (f) {
	case 20: case 21: case 22: case 23: case 24: case 25: case 26: case 28: case 31: case 32: case 33: case 34: case 35:
	case 36: case 50: case 51: case 71: case 75: case 77: case 80: case 81: case 111: case 112: case 113: case 114:
	case 115: case 116: case 60: case 63: case 64:
		ok = 1;
		break;
	default:
		ok = is_dxt(f) || f == FOURCC('I', 'N', 'T', 'Z') || f == FOURCC('N', 'U', 'L', 'L') || f == FOURCC('D', 'F', '2', '4') ||
		     f == FOURCC('A', 'T', 'O', 'C');
	}
	if (ok && is_dxt(f) && (usage & 1 /* RENDERTARGET */)) ok = 0;
	if (tracing() || !ok) fprintf(stderr, "xrc: d3d9 CheckDeviceFormat(usage %x, rtype %u, fmt %08x) -> %s\n", usage, A(5), f, ok ? "ok" : "not available");
	RET(ok ? D3D_OK : D3DERR_NOTAVAILABLE, 7);
}
static void d_CheckDeviceMultiSampleType(XCtx *c) {
	u32 t = A(5);
	if (A(6)) M32(A(6)) = t == 0 ? 1 : 4;
	RET(t == 0 || t == 1 || t == 2 || t == 4 || t == 8 ? D3D_OK : D3DERR_NOTAVAILABLE, 7);
}
static void d_CheckDepthStencilMatch(XCtx *c) { RET(D3D_OK, 6); }
static void d_CheckDeviceFormatConversion(XCtx *c) { RET(D3D_OK, 5); }
static u32 f32bits(float f) { u32 u; memcpy(&u, &f, 4); return u; }
static float u2f(u32 u) { float f; memcpy(&f, &u, 4); return f; }
static void fill_caps(u32 p) {
	memset(xrc_mem + p, 0, 304);
	M32(p + 0) = 1;            /* D3DDEVTYPE_HAL */
	M32(p + 8) = 0x00020000u;  /* Caps: READ_SCANLINE */
	M32(p + 12) = 0xe0020000u; /* Caps2: FULLSCREENGAMMA CANAUTOGENMIPMAP DYNAMICTEXTURES CANSHARERESOURCE */
	M32(p + 16) = 0x000003a0u; /* Caps3 */
	M32(p + 20) = 0x8000000fu; /* PresentationIntervals */
	M32(p + 24) = 1;
	M32(p + 28) = 0x001bbef0u; /* DevCaps: HWTRANSFORMANDLIGHT PUREDEVICE HWRASTERIZATION ... */
	M32(p + 32) = 0x002ecff2u; /* PrimitiveMiscCaps (incl. SEPARATEALPHABLEND, MRTINDEPENDENTBITDEPTHS) */
	M32(p + 36) = 0x07732191u; /* RasterCaps (incl. SCISSORTEST, DEPTHBIAS, SLOPESCALEDEPTHBIAS, ANISOTROPY) */
	M32(p + 40) = 0xff; M32(p + 44) = 0x3fff; M32(p + 48) = 0x3fff; M32(p + 52) = 0xff;
	M32(p + 56) = 0x00084208u;
	M32(p + 60) = 0x0001ec45u; /* TextureCaps: PERSPECTIVE ALPHA PROJECTED CUBEMAP VOLUMEMAP MIPMAP MIPVOLUMEMAP MIPCUBEMAP */
	M32(p + 64) = 0x03030700u; M32(p + 68) = 0x03030300u; M32(p + 72) = 0x03030300u;
	M32(p + 76) = 0x3f; M32(p + 80) = 0x3f; M32(p + 84) = 0x1f;
	M32(p + 88) = 8192; M32(p + 92) = 8192; M32(p + 96) = 2048; M32(p + 100) = 8192; M32(p + 104) = 8192;
	M32(p + 108) = 16;
	M32(p + 112) = f32bits(1e10f);
	M32(p + 116) = f32bits(-1e8f); M32(p + 120) = f32bits(-1e8f); M32(p + 124) = f32bits(1e8f); M32(p + 128) = f32bits(1e8f);
	M32(p + 136) = 0x1ff;      /* StencilCaps */
	M32(p + 140) = 0x00180008u;
	M32(p + 144) = 0x03feffffu;
	M32(p + 148) = 8; M32(p + 152) = 8;
	M32(p + 156) = 0x0000017bu;
	M32(p + 160) = 8; M32(p + 164) = 8; M32(p + 168) = 4; M32(p + 172) = 0;
	M32(p + 176) = f32bits(8192.0f);
	M32(p + 180) = 0x00ffffffu; M32(p + 184) = 0x00ffffffu;
	M32(p + 188) = 16; M32(p + 192) = 255;
	M32(p + 196) = 0xfffe0300u; M32(p + 200) = 256;
	M32(p + 204) = 0xffff0300u; M32(p + 208) = f32bits(3.4e38f);
	M32(p + 212) = 0x51u;      /* DevCaps2: STREAMOFFSET VERTEXELEMENTSCANSHARESTREAMOFFSET CAN_STRETCHRECT_FROM_TEXTURES */
	M32(p + 216) = f32bits(1.0f);
	M32(p + 224) = 0; M32(p + 228) = 0; M32(p + 232) = 1;
	M32(p + 236) = 0x3ff;      /* DeclTypes */
	M32(p + 240) = 4;          /* NumSimultaneousRTs */
	M32(p + 244) = 0x03000300u;
	M32(p + 248) = 1; M32(p + 252) = 24; M32(p + 256) = 32; M32(p + 260) = 4;                   /* VS20Caps */
	M32(p + 264) = 0x1f; M32(p + 268) = 24; M32(p + 272) = 32; M32(p + 276) = 4; M32(p + 280) = 512; /* PS20Caps */
	M32(p + 284) = 0x03000300u;
	M32(p + 288) = 0xffff; M32(p + 292) = 0xffff; M32(p + 296) = 32768; M32(p + 300) = 32768;
}
static void d_GetDeviceCaps(XCtx *c) { fill_caps(A(3)); RET(D3D_OK, 4); }
static void d_GetAdapterMonitor(XCtx *c) { RET(0x00012340u, 2); }

/* ============================================================================================ the device */
Dev dev;

static u32 new_surface(u32 w, u32 h, u32 fmt, u32 usage, u32 pool, u32 ms, u32 msq) {
	u32 i = new_obj(K_SURF, &if_surf);
	Obj *o = &OBJ(i);
	o->w = w; o->h = h; o->d = 1; o->fmt = fmt; o->usage = usage; o->pool = pool; o->ms = ms; o->msq = msq; o->levels = 1;
	if (ms) fprintf(stderr, "xrc: d3d9 a multisampled surface %08x: %ux%u fmt %08x, %s, %u samples (quality %u)\n", o->guest, w, h, fmt, usage == 2 ? "depth" : "render target", ms, msq);
	return o->guest;
}
/* the device's states as CreateDevice / Reset leave them: IDirect3DDevice9's documented defaults (D3DRENDERSTATETYPE,
 * D3DSAMPLERSTATETYPE, D3DTEXTURESTAGESTATETYPE; what is not listed is 0). ZENABLE: D3DZB_TRUE with an automatic depth
 * stencil (EnableAutoDepthStencil, pp[9]), else FALSE. XRC_D3D_OLD_DEFAULTS=1: the table before 2026-11-25 (its
 * indices were off from 52 on -- the stencil test on, STENCILREF 0xff, TEXTUREFACTOR 0 -- and SPECULARENABLE on) */
#define F1 0x3f800000u /* 1.0f */
static const u32 rs_defaults[][2] = {
	{8, 3}, {9, 2},                         /* FILLMODE solid, SHADEMODE gouraud */
	{14, 1}, {16, 1},                       /* ZWRITEENABLE, LASTPIXEL */
	{19, 2}, {20, 1}, {22, 3}, {23, 4},     /* SRCBLEND one, DESTBLEND zero, CULLMODE ccw, ZFUNC lessequal */
	{25, 8},                                /* ALPHAFUNC always */
	{37, F1}, {38, F1},                     /* FOGEND, FOGDENSITY */
	{53, 1}, {54, 1}, {55, 1}, {56, 8},     /* STENCILFAIL / ZFAIL / PASS keep, STENCILFUNC always */
	{58, 0xffffffffu}, {59, 0xffffffffu},   /* STENCILMASK, STENCILWRITEMASK */
	{60, 0xffffffffu},                      /* TEXTUREFACTOR */
	{136, 1}, {137, 1}, {141, 1}, {142, 1}, /* CLIPPING, LIGHTING, COLORVERTEX, LOCALVIEWER */
	{145, 1}, {146, 2},                     /* DIFFUSEMATERIALSOURCE color1, SPECULARMATERIALSOURCE color2 */
	{154, F1}, {155, F1}, {158, F1},        /* POINTSIZE, POINTSIZE_MIN, POINTSCALE_A */
	{161, 1}, {162, 0xffffffffu},           /* MULTISAMPLEANTIALIAS, MULTISAMPLEMASK */
	{166, 0x42800000u},                     /* POINTSIZE_MAX 64.0 */
	{168, 0xf}, {171, 1},                   /* COLORWRITEENABLE, BLENDOP add */
	{172, 3}, {173, 1},                     /* POSITIONDEGREE cubic, NORMALDEGREE linear */
	{178, F1}, {179, F1}, {182, F1},        /* MIN / MAXTESSELLATIONLEVEL, ADAPTIVETESS_Z */
	{186, 1}, {187, 1}, {188, 1}, {189, 8}, /* CCW_STENCILFAIL / ZFAIL / PASS keep, CCW_STENCILFUNC always */
	{190, 0xf}, {191, 0xf}, {192, 0xf},     /* COLORWRITEENABLE1-3 */
	{193, 0xffffffffu},                     /* BLENDFACTOR */
	{207, 2}, {208, 1}, {209, 1},           /* SRCBLENDALPHA one, DESTBLENDALPHA zero, BLENDOPALPHA add */
};
#undef F1
static void default_states(void) {
	int k, s;
	const char *old = xrc_getenv("XRC_D3D_OLD_DEFAULTS");
	memset(dev.rs, 0, sizeof dev.rs);
	if (!(old && *old == '1')) { memset(dev.ss, 0, sizeof dev.ss); memset(dev.tss, 0, sizeof dev.tss); } /* (Reset: every state back, not only the non-zero ones) */
	if (old && *old == '1') {
		dev.rs[7] = 1; dev.rs[8] = 3; dev.rs[9] = 2; dev.rs[14] = 1; dev.rs[19] = 2; dev.rs[20] = 1; dev.rs[22] = 3;
		dev.rs[23] = 4; dev.rs[25] = 8; dev.rs[29] = 1; dev.rs[52] = 8; dev.rs[57] = dev.rs[58] = dev.rs[59] = 0xffffffffu;
		dev.rs[168] = 0xf; dev.rs[171] = 1;
	} else {
		for (k = 0; k < (int)(sizeof rs_defaults / sizeof rs_defaults[0]); k++) dev.rs[rs_defaults[k][0]] = rs_defaults[k][1];
		dev.rs[7] = dev.pp[9] ? 1 : 0; /* ZENABLE */
	}
	for (s = 0; s < 32; s++) {
		dev.ss[s][1] = dev.ss[s][2] = dev.ss[s][3] = 1; /* ADDRESSU/V/W wrap */
		dev.ss[s][5] = dev.ss[s][6] = 1;                /* MAG/MINFILTER point */
		dev.ss[s][10] = 1;                              /* MAXANISOTROPY */
	}
	for (k = 0; k < 8; k++) {
		dev.tss[k][1] = k ? 1 : 4; dev.tss[k][2] = 2; dev.tss[k][3] = 1;     /* COLOROP modulate / disable, COLORARG1 texture, 2 current */
		dev.tss[k][4] = k ? 1 : 2; dev.tss[k][5] = 2; dev.tss[k][6] = 1;     /* ALPHAOP selectarg1 / disable, ALPHAARG1 texture, 2 current */
		dev.tss[k][11] = (u32)k;                                             /* TEXCOORDINDEX */
		if (!(old && *old == '1')) dev.tss[k][26] = dev.tss[k][27] = dev.tss[k][28] = 1; /* COLORARG0, ALPHAARG0, RESULTARG current */
	}
}
static void setup_buffers(XCtx *c) {
	u32 w = dev.pp[0], h = dev.pp[1];
	if (!w) dev.pp[0] = w = (u32)disp_w();
	if (!h) dev.pp[1] = h = (u32)disp_h();
	if (!dev.pp[2]) dev.pp[2] = 22;
	if (!dev.pp[3]) dev.pp[3] = 1;
	if (dev.backbuf) release_g(c, dev.backbuf);
	if (dev.depth) release_g(c, dev.depth);
	dev.backbuf = new_surface(w, h, dev.pp[2], 1, 0, dev.pp[4], dev.pp[5]);
	dev.depth = dev.pp[9] ? new_surface(w, h, dev.pp[10], 2, 0, dev.pp[4], dev.pp[5]) : 0;
	memset(dev.rt, 0, sizeof dev.rt);
	memset(dev.rto, 0, sizeof dev.rto);
	dev.rt[0] = dev.backbuf; dev.rto[0] = obj_of(dev.backbuf); /* (the slots hold references; with their Obj caches) */
	addref_g(c, dev.backbuf);
	dev.ds = dev.depth; dev.dso = obj_of(dev.depth);
	if (dev.depth) addref_g(c, dev.depth);
	dev.vp[0] = 0; dev.vp[1] = 0; dev.vp[2] = w; dev.vp[3] = h; dev.vp[4] = 0; dev.vp[5] = f32bits(1.0f);
	dev.scissor[0] = 0; dev.scissor[1] = 0; dev.scissor[2] = w; dev.scissor[3] = h;
	fprintf(stderr, "xrc: d3d9 back buffer %ux%u fmt %u x%u, %s, depth fmt %u, interval %x\n", w, h, dev.pp[2], dev.pp[3],
	        dev.pp[8] ? "windowed" : "fullscreen", dev.pp[9] ? dev.pp[10] : 0, dev.pp[13]);
}
/* Wider than 16:9 (ultrawide: the launcher's 21:9 and 32:9 resolutions, -Width= / -Height=): the 13UW mod's way
 * (its [Black Bars] patches). The game draws the 3D into a 16:9 rectangle in the middle (pillarboxed) whatever the
 * back buffer; its graphics settings (the object at [026e8004], vtable 01099de4, made by 00e851c0 before the device)
 * hold two sizes with their aspects, height / width: +0x18 +0x1c +0x20 (the 3D) and +0x24 +0x28 +0x2c (the frame),
 * 1280 x 720 and 9/16, which the GraphicsManager copies (00e95180, after this). Both set to the back buffer's size and
 * aspect, as the mod's hook in 00e851c0 does. The rest are the mod's code patches, translated in (xrc_translator
 * overrides/Final Fantasy XIII/ultrawide.s, xrc.cfg `patch`): the UI laid out at 1280 x 720 and its camera widened,
 * the 2D canvas 720 x aspect wide and centred, the cameras' default aspect, the minimap, the scissor, a centred 16:9
 * quad. They run the mod's version only while UW_FLAG is set (below), with these values (zeros in the image: their
 * 16:9 defaults are written at load, xrc_rt.c). XRC_ULTRAWIDE=0: the game's pillarbox. */
#define UW_FLAG 0x02871f00u
extern u32 xrc_uw_mm_base; /* (xrc_rt.c) */
void xrc_minimap_apply(void);
/* HUD Layout (the launcher's Options, the F1 menu; 2026-12-04, issue #60): Normal (the default) -- at an ultrawide the
 * HUD where it is at 16:9, in the 16:9 middle with the rest of the UI (as the 13UW mod and the official port have it);
 * Adjusted (XRC_UW_HUD=1) -- the battle HUD pushed out to the screen's edges, the minimap as far from the right edge as
 * at 16:9, the target box's clamp widened (hud_push in gui_xform, xrc_pj_clamp, UW_MMX). Read live. */
int xrc_uw_hud_on(void) {
	const char *v = xrc_getenv("XRC_UW_HUD");
	return v && atoi(v) != 0;
}
static u32 uw_mmx_adj; /* (UW_MMX with the HUD Adjusted, at this aspect: xrc_widescreen) */
/* Field of View (XRC_FOV: the launcher's Display > Field of View, the in-game menu's FIELD OF VIEW, F5 / F6 / F7 --
 * 80 .. 150 %, 100 the game's own). ultrawide.s c_fovv widens every camera's fov in its render update (006b65f0) to
 * 2 atan(tan(fov / 2) x UW_VERT) -- the 16:10 Vert+ factor; that factor times XRC_FOV / 100 here, so the field, a battle
 * and the 3D of a cutscene each keep their own framing, only wider or narrower; the HUD, the menus and the movies are not
 * those cameras. 0 (the game's own instructions) at 16:9 and 100 %. Live: Present (a frame at most behind) */
static float uw_vert_base; /* (the aspect's factor: xrc_widescreen; 0 = none, 1.0) */
static void fov_frame(int force) {
	static unsigned g;
	static int seen;
	static float k = 1.0f;
	float v;
	if (seen && !force && !XRC_ENV_CHANGED(g)) return;
	if (!seen) (void)XRC_ENV_CHANGED(g);
	seen = 1;
	{
		const char *e = xrc_getenv("XRC_FOV");
		int n = e && *e ? atoi(e) : 100;
		if (n < 80 || n > 150) n = 100; /* (0, unset or nonsense: the game's own) */
		k = (float)n / 100.0f;
	}
	v = (uw_vert_base != 0.0f ? uw_vert_base : 1.0f) * k;
	M32(UW_FLAG + 0x28) = uw_vert_base == 0.0f && k == 1.0f ? 0u : f32bits(v); /* UW_VERT */
}
void xrc_uw_hud_apply(void) { M32(UW_FLAG + 0x60) = xrc_uw_hud_on() ? uw_mmx_adj : 0u; }
/* (the values the game started with, before the first change: a live resolution change back to 16:9 puts them back --
 * the aspect fields of UW_FLAG's block, not UW_FOVADD, UW_BTL nor the projections; the graphics settings' sizes) */
static u32 uw_snap[0x64 / 4], gs_snap[0x18 / 4], uw_snap_mm;
static int uw_snapped, gs_snapped;
static void xrc_widescreen(u32 w, u32 h) {
	u32 o = M32(0x026e8004u);
	float hw, wh, uidiv;
	u32 f;
	int tall;
	const char *e = xrc_getenv("XRC_ULTRAWIDE");
	if (!uw_snapped) { memcpy(uw_snap, xrc_mem + UW_FLAG, sizeof uw_snap); uw_snap_mm = xrc_uw_mm_base; uw_snapped = 1; }
	if (!gs_snapped && o && M32(o) == 0x01099de4u) { memcpy(gs_snap, xrc_mem + o + 0x18, sizeof gs_snap); gs_snapped = 1; }
	M32(UW_FLAG + 0x20) = w; M32(UW_FLAG + 0x24) = h; /* UW_BBW, UW_BBH: any aspect (the enemy intel Notes scissor, ultrawide.s c_94c934) */
	if (!w || !h || (e && *e == '0')) return;
	tall = (unsigned long long)w * 9u + h / 8u < (unsigned long long)h * 16u; /* narrower than 16:9 (16:10, 4:3) */
	if (h < 200u || ((unsigned long long)w * 9u <= (unsigned long long)h * 16u + h / 8u && !tall)) return; /* (16:9, give or take a few pixels; the 1 x 1 probe device. 200: the launcher's 48:9 1108 x 208, 2026-12-11) */
	if (!o || M32(o) != 0x01099de4u || M32(o + 0x20) != 0x3f100000u || M32(o + 0x2c) != 0x3f100000u) {
		xrc_log("xrc: ultrawide: not the expected graphics settings: left 16:9\n");
		return;
	}
	hw = (float)h / (float)w; wh = (float)w / (float)h;
	M32(o + 0x18) = w; M32(o + 0x1c) = h; M32(o + 0x24) = w; M32(o + 0x28) = h;
	M32(o + 0x20) = f32bits(hw); M32(o + 0x2c) = f32bits(hw);
	/* UW_GMW, UW_GMH: the GraphicsManager's own size (it copies these), which its render-target pool is made at; the
	 * GUI filter (the battle transition, ultrawide.s c_8fad4d) asks for its targets at that size, not at the 1280 x 720
	 * c_905ba8 sets. (tools: XRC_UW_GMFIX=0 leaves them 0: the filter as before, its lookups failing) */
	{ const char *g = xrc_tool_env("XRC_UW_GMFIX"); if (!g || *g != '0') { M32(UW_FLAG + 0x3c) = w; M32(UW_FLAG + 0x40) = h; } }
	if (xrc_tool_env("XRC_UW_KEEP_HW")) { M32(o + 0x20) = M32(o + 0x2c) = 0x3f100000u; xrc_log("xrc: 16:10 test: the graphics settings' aspects kept 9/16\n"); } /* (tools: a test) */
	M32(UW_FLAG + 0x04) = f32bits(wh);              /* UW_ASP */
	M32(UW_FLAG + 0x08) = f32bits(wh);              /* UW_ASP16 */
	f = 0x3fe6cab7u; memcpy(&uidiv, &f, 4);         /* (the mod's 1.80307) */
	M32(UW_FLAG + 0x0c) = f32bits(wh / uidiv * 2.0f); /* UW_UIDIV: the UI camera's fov / this (was / 2) */
	M32(UW_FLAG + 0x10) = f32bits(720.0f * wh);     /* UW_CANVAS */
	M32(UW_FLAG + 0x14) = xrc_uw_mm_base = 0x3faaaaabu; /* UW_MM: 4/3 */
	M32(UW_FLAG + 0x18) = h;               /* UW_SCRH */
	{ /* UW_MMX (ultrawide.s c_a054ef): with the HUD Adjusted, the minimap as far from the screen's right edge as at 16:9 --
	   * Normal (the mod's): where it is in a 16:9 box in the middle. In the minimap's units, x (16/9) / aspect of the UI's:
	   * 640 (1 - (16/9) / aspect) */
		uw_mmx_adj = tall ? 0u : f32bits(640.0f * (1.0f - 16.0f / 9.0f / wh));
		xrc_uw_hud_apply();
	}
	if (tall) { /* narrower than 16:9 (16:10): the UI as at 16:9 (1280 wide, centred), the 3D Vert+ */
		M32(UW_FLAG + 0x0c) = 0x40000000u;        /* UW_UIDIV 2.0 */
		M32(UW_FLAG + 0x10) = 0x44a00000u;        /* UW_CANVAS 1280 */
		M32(UW_FLAG + 0x14) = xrc_uw_mm_base = 0x3f800000u; /* UW_MM 1.0 */
		M32(UW_FLAG + 0x28) = f32bits(16.0f / 9.0f / wh); /* UW_VERT (x the Field of View: fov_frame) */
		M32(UW_FLAG + 0x34) = f32bits(1280.0f / wh);                      /* UW_CANH: 800 at 16:10 */
		M32(UW_FLAG + 0x2c) = f32bits(1280.0f / wh / 720.0f);             /* UW_CANS */
		M32(UW_FLAG + 0x30) = f32bits((1280.0f / wh - 720.0f) * 0.5f);   /* UW_CANY */
		M32(UW_FLAG + 0x38) = f32bits(wh * 9.0f / 16.0f);                 /* UW_LBY: the movie letterboxed */
	}
	{ /* (XRC_MINIMAP_CIRCLE=1: the minimap a circle at these aspects too -- UW_MM sqrt 2, as xrc_rt.c sets it for 16:9) */
		xrc_minimap_apply();
	}
	{ const char *v; if ((v = xrc_tool_env("XRC_UW_CANVAS"))) M32(UW_FLAG + 0x10) = f32bits((float)atof(v)); if ((v = xrc_tool_env("XRC_UW_UIDIV"))) M32(UW_FLAG + 0x0c) = f32bits((float)atof(v)); if ((v = xrc_tool_env("XRC_UW_VERT"))) M32(UW_FLAG + 0x28) = f32bits((float)atof(v)); }
	uw_vert_base = u2f(M32(UW_FLAG + 0x28)); /* (the aspect's Vert+ factor, or 0: the Field of View on top -- fov_frame) */
	fov_frame(1);
	{ /* (tools: the 16:10 values one by one -- CANH the Vfx BaseCamera's height and the Notes scissor's, CANS / CANY the
	   * 3D->2D projection's y, LBY the movie's height) */
		const char *v;
		if ((v = xrc_tool_env("XRC_UW_CANH"))) M32(UW_FLAG + 0x34) = f32bits((float)atof(v));
		if ((v = xrc_tool_env("XRC_UW_CANS"))) M32(UW_FLAG + 0x2c) = f32bits((float)atof(v));
		if ((v = xrc_tool_env("XRC_UW_CANY"))) M32(UW_FLAG + 0x30) = f32bits((float)atof(v));
		if ((v = xrc_tool_env("XRC_UW_LBY"))) M32(UW_FLAG + 0x38) = f32bits((float)atof(v));
		if (xrc_tool_env("XRC_UW_CANH") || xrc_tool_env("XRC_UW_CANS") || xrc_tool_env("XRC_UW_CANY") || xrc_tool_env("XRC_UW_LBY") || xrc_tool_env("XRC_UW_VERT"))
			xrc_log("xrc: 16:10 test values: VERT %.4f CANH %.1f CANS %.4f CANY %.1f LBY %.4f\n", (double)u2f(M32(UW_FLAG + 0x28)), (double)u2f(M32(UW_FLAG + 0x34)), (double)u2f(M32(UW_FLAG + 0x2c)), (double)u2f(M32(UW_FLAG + 0x30)), (double)u2f(M32(UW_FLAG + 0x38)));
	}
	M32(UW_FLAG) = tall ? 2u : 1u;
	{ /* (tools: tests -- the patches' aspects, the flag itself: 0 = the settings changed, no patch active) */
		const char *v;
		if ((v = xrc_tool_env("XRC_UW_ASP"))) M32(UW_FLAG + 0x04) = f32bits((float)atof(v));
		if ((v = xrc_tool_env("XRC_UW_ASP16"))) M32(UW_FLAG + 0x08) = f32bits((float)atof(v));
		if ((v = xrc_tool_env("XRC_UW_FLAG"))) M32(UW_FLAG) = (u32)atoi(v);
		{ /* (a test translation, build/xg_uw: each group of patches reads its own copy of the flag, 02871f44 + 4 (g - 1); XRC_UW_OFF=bits: groups off) */
			u32 off = (v = xrc_tool_env("XRC_UW_OFF")) ? (u32)strtoul(v, 0, 0) : 0, g;
			for (g = 1; g <= 7; g++) M32(0x02871f40u + 4 * g) = (off >> g) & 1 ? 0 : M32(UW_FLAG);
			if (off) xrc_log("xrc: 16:10 test: patch groups off: %#x\n", off);
		}
		if (xrc_tool_env("XRC_UW_ASP") || xrc_tool_env("XRC_UW_ASP16") || xrc_tool_env("XRC_UW_FLAG"))
			xrc_log("xrc: 16:10 test values: FLAG %u ASP %.4f ASP16 %.4f\n", M32(UW_FLAG), (double)u2f(M32(UW_FLAG + 0x04)), (double)u2f(M32(UW_FLAG + 0x08)));
	}
	if (tall) xrc_log("xrc: narrower than 16:9: %ux%u, aspect %.3f, the 3D Vert+ (fov tan x %.3f), the UI 1280 x 720 in a 1280 x %.0f canvas, movies letterboxed\n", w, h, wh, 16.0f / 9.0f / wh, 1280.0f / wh);
	else xrc_log("xrc: ultrawide: %ux%u, aspect %.3f, 2D canvas %.0f x 720\n", w, h, wh, 720.0f * wh);
}
/* (a live resolution change: the aspect's fixes made again for w x h, from the values the game started with) */
static void xrc_widescreen_again(u32 w, u32 h) {
	u32 o = M32(0x026e8004u), k;
	if (uw_snapped) {
		for (k = 0; k < sizeof uw_snap / 4; k++) if (k != 0x1c / 4) M32(UW_FLAG + 4 * k) = uw_snap[k];
		xrc_uw_mm_base = uw_snap_mm;
	}
	if (gs_snapped && o && M32(o) == 0x01099de4u) memcpy(xrc_mem + o + 0x18, gs_snap, sizeof gs_snap);
	uw_vert_base = 0.0f; uw_mmx_adj = 0;
	xrc_widescreen(w, h);
	fov_frame(1); xrc_uw_hud_apply(); xrc_minimap_apply();
}
/* CreateDevice(adapter, type, hwnd, flags, D3DPRESENT_PARAMETERS *, IDirect3DDevice9 **) */
static void d_CreateDevice(XCtx *c) {
	u32 i;
	if (!A(5) || !A(6)) RET(D3DERR_INVALIDCALL, 7);
	if (the_dev) xrc_fatal(c, "d3d9: a second device");
	memcpy(dev.pp, xrc_mem + A(5), sizeof dev.pp);
	dev.devtype = A(2); dev.hwnd = A(3); dev.flags = A(4); dev.d3d = A(0);
	addref_g(c, dev.d3d); /* (the device holds its IDirect3D9, as D3D: let go in dev_released) */
	xrc_widescreen(dev.pp[0], dev.pp[1]);
	i = new_obj(K_DEV, &if_dev);
	the_dev = OBJ(i).guest;
	fprintf(stderr, "xrc: d3d9 CreateDevice(hwnd %08x, flags %x; back buffer %ux%u format %u x%u, multisample %u, swap effect %u, windowed %u, flags %x, interval %x)\n", A(3), A(4),
	        dev.pp[0], dev.pp[1], dev.pp[2], dev.pp[3], dev.pp[4], dev.pp[6], dev.pp[8], dev.pp[11], dev.pp[13]);
	default_states();
	setup_buffers(c);
	{ const char *e = xrc_getenv("XRC_D3D_OBJ_CACHE"); d3_ocache = !(e && *e == '0'); } /* (0: the draws' objects by obj_of, as before 2026-11-25) */
	if (!xrc_getenv("XRC_NO_GPU")) d3_be = d3_be_init();
	memcpy(xrc_mem + A(5), dev.pp, sizeof dev.pp);
	M32(A(6)) = the_dev;
	RET(D3D_OK, 7);
}

/* the device's last reference: what it holds goes, and a new device may be created */
static void dev_released(XCtx *c) {
	u32 *held[] = {&dev.backbuf, &dev.depth, &dev.ib, &dev.decl, &dev.vs, &dev.ps, &dev.swap};
	unsigned k;
	fprintf(stderr, "xrc: d3d9 device released\n");
	for (k = 0; k < 4; k++) if (dev.rt[k]) release_g(c, dev.rt[k]);
	if (dev.ds) release_g(c, dev.ds);
	for (k = 0; k < 32; k++) if (dev.tex[k]) release_g(c, dev.tex[k]);
	for (k = 0; k < 32; k++) if (hd_app[k]) { release_g(c, hd_app[k]); hd_app[k] = 0; }
	for (k = 0; k < 16; k++) if (dev.stream[k][0]) release_g(c, dev.stream[k][0]);
	for (k = 0; k < sizeof held / sizeof held[0]; k++) if (*held[k]) release_g(c, *held[k]);
	if (dev.d3d) release_g(c, dev.d3d);
	memset(&dev, 0, sizeof dev);
	the_dev = 0;
}
/* Live Auto resolution (2026-12-21; vk_d3d9.c xrc_live_res_poll: the window's new size, Auto only): the game made again
 * at that size, as after a lost device -- what it keeps of its size, found with XRC_TEST_LOST (tools, below):
 *  - its render targets (d3d9ricore's, 00ec47e0 / 00ec4820): each keeps its GetLevelDesc as the device is lost and is
 *    made again from it after Reset -- lost_scale: those of the back buffer's size, or 1/2, 1/4 .. of it, report the
 *    new size's;
 *  - Reset's size: the swap chain's GetPresentParameters (00eb3900) -- dev.pp, set at once;
 *  - copies of the back buffer's size, and of the GraphicsManager's (the 3D's: 1280 x 720 at 16:9, the back buffer's
 *    with the aspect's fixes; the render-target pool's ~30 entries -- a u32 1 after the pair -- and pairs after their
 *    h / w float), as two u32s in its big heap blocks and its .data: found by a scan (xrc_mem_find_pairs, on a thread:
 *    ~1 GB, the game playing on meanwhile) and written over -- live_apply;
 *  - the aspect's fixes (xrc_widescreen) made again, or the values the game started with back (16:9).
 * The game asks TestCooperativeLevel at every frame (00eb3900): D3DERR_DEVICELOST at a Present, then DEVICENOTRESET until
 * its Reset. Tools: XRC_TEST_LOST=<frame> starts one at that frame, to XRC_TEST_LOST_SIZE=WxH (else the same size). */
#include <pthread.h>
static int lost_state, lost_n;
static u32 lost_ow, lost_oh, lost_nw, lost_nh; /* (the back buffer's size before and after) */
static u32 lost_sw0, lost_sh0, lost_sw1, lost_sh1; /* (the 3D's size before and after: live_apply) */
unsigned long long xrc_test_reset_frame; /* (tools: the frame of the last such Reset, for XRC_TRACE_CREATE) */
static unsigned long long tcl_calls, tcl_frame;
int xrc_live_res_poll(unsigned cw, unsigned ch, unsigned *nw, unsigned *nh); /* (vk_d3d9.c) */
/* The in-game menu's ASPECT RATIO / RESOLUTION (xrc_menu.c, 2026-12-24, issue #92): a size asked there comes the same way
 * -- once the menu has kept it for 0.8 s (the rows are stepped through) and no movie is playing. Only where the renderer
 * says it can (xrc_vk_res_live: a window, no upscaler); else the menu keeps it for the next start. The menu is told how
 * it went (xrc_menu_res_done): the new size drawn at for 30 frames (1), the game not asking for the device's state (0),
 * no room for it in the graphics memory (-1). */
static unsigned res_ask_w, res_ask_h;
static unsigned long long res_ask_us; /* (0: nothing asked) */
static int res_going; /* (1: the scan or the lost device is a menu's change) */
static unsigned long long res_ok_at; /* (the frame it counts as done) */
void xrc_menu_res_done(int how); /* (xrc_menu.c) */
#ifdef XRC_VULKAN
int xrc_vk_res_live(void);
int xrc_vk_res_room(unsigned w0, unsigned h0, unsigned w, unsigned h);
void xrc_vk_res_window(unsigned w, unsigned h);
void xrc_vk_res_settled(void);
#endif
void xrc_res_ask(unsigned w, unsigned h) { /* (any thread: the menu's) */
	__atomic_store_n(&res_ask_us, 0ull, __ATOMIC_SEQ_CST);
	__atomic_store_n(&res_ask_w, w, __ATOMIC_SEQ_CST); __atomic_store_n(&res_ask_h, h, __ATOMIC_SEQ_CST);
	__atomic_store_n(&res_ask_us, w && h ? xrc_now_us() : 0ull, __ATOMIC_SEQ_CST);
}
void xrc_res_size(unsigned *w, unsigned *h) { *w = dev.pp[0]; *h = dev.pp[1]; }
int xrc_res_live(void) { /* (1: a size asked applies now) */
#ifdef XRC_VULKAN
	return tcl_calls && dev.frames - tcl_frame < 120 && xrc_vk_res_live();
#else
	return 0;
#endif
}
#define LIVE_MAX 8192
static int live_st, live_np;
static volatile int live_done, live_found;
static u32 live_w, live_h, live_pairs[2 * 24], *live_hits;
/* (issue #92) the scene cameras, of two layouts: the simple one (025fc720: 00ce2e90 makes its projection) with its aspect, w / h,
 * at +0xa4, and the field's and the shadows' (025fc828, 025fc008: 00ce3290 sets the aspect) with it at +0x134; the angle after it, the
 * projection from +0x44 on -- x scale there, y scale at +0x58 = the aspect times it --, and bit 4 of the u16 at +0xc6 / +0x14e: the
 * aspect is new, make the projection again. Found by the aspect, known by the two scales. */
static float live_asp0;
static u32 live_cam(u32 q) { /* (q: a word that is the old aspect: the camera's flags' address, or 0) */
	static const u16 at[2][2] = {{0xa4, 0xc6}, {0x134, 0x14e}};
	int k;
	for (k = 0; k < 2; k++) {
		u32 c = q - at[k][0];
		float x, y, a;
		if (q < 0x10000u + at[k][0] || !xrc_mem_used(c, at[k][1] + 2u)) continue;
		x = u2f(M32(c + 0x44)); y = u2f(M32(c + 0x58)); a = u2f(M32(q + 4));
		if (x > 0.05f && x < 100.0f && a > 0.005f && a < 3.14f && y > live_asp0 * x * 0.999f && y < live_asp0 * x * 1.001f) return c + at[k][1];
	}
	return 0;
}
/* a camera's settings (007bebc0 makes them: angle, near, far, aspect in a row; 007bed80 copies them): what the game sets its field
 * camera from again and again -- with the old aspect left here, the camera's own was the old one again a frame later */
static int live_camset(u32 q) {
	float a, n, f;
	if (q < 0x1000cu || !xrc_mem_used(q - 12u, 16u)) return 0;
	a = u2f(M32(q - 12)); n = u2f(M32(q - 8)); f = u2f(M32(q - 4));
	return a > 0.005f && a < 3.14f && n > 0.0005f && n < 100.0f && f > n * 10.0f && f >= 50.0f && f < 1e8f;
}
static unsigned long long live_t0;
static pthread_t live_th;
static void *live_scan(void *u) {
	(void)u;
	live_found = xrc_mem_find_pairs(live_pairs, live_np, live_hits, LIVE_MAX);
	__atomic_store_n(&live_done, 1, __ATOMIC_RELEASE);
	return 0;
}
/* (2026-12-27, issue #98) The game's texture objects keep their size too: those of half, a quarter, an eighth of the picture -- the
 * steps of the blurred copy behind PAUSE and the battle results -- kept the old one, and the copy was made of a corner of
 * them (a small picture in the upper left, or black). Known by their classes' vtables, the size 12 to 20 bytes after them. */
static int live_texobj(u32 q) {
	return guest_span(q - 20, 32) && M32(q + 8) == 1 && (M32(q - 12) == 0x02624914u || M32(q - 16) == 0x02624910u || M32(q - 20) == 0x026249fcu);
}
static int step_of(u32 v, u32 full, int k, int *up);
static int live_step(u32 *w, u32 *h, u32 w0, u32 h0, u32 w1, u32 h1) { /* (a size that is w0 x h0's half, quarter or eighth: w1 x h1's) */
	int k, uw, uh;
	for (k = 1; k <= 3; k++)
		if (step_of(*w, w0, k, &uw) && step_of(*h, h0, k, &uh)) {
			u32 d = 1u << k;
			*w = (w1 + (uw ? d - 1 : 0)) / d; *h = (h1 + (uh ? d - 1 : 0)) / d;
			return 1;
		}
	return 0;
}
static void live_steps(u32 w, u32 h) { /* (their sizes into the scan's pairs, rounded down and up) */
	int k, i, j;
	for (k = 1; k <= 3; k++) for (i = 0; i < 4; i++) {
		u32 d = 1u << k, a = (w + (i & 1 ? d - 1 : 0)) / d, b = (h + (i & 2 ? d - 1 : 0)) / d;
		for (j = 0; j < live_np && !(live_pairs[2 * j] == a && live_pairs[2 * j + 1] == b); j++) ;
		if (j == live_np && live_np < 23) { live_pairs[2 * live_np] = a; live_pairs[2 * live_np + 1] = b; live_np++; }
	}
}
static u32 gs_obj(void) { u32 o = M32(0x026e8004u); return o && M32(o) == 0x01099de4u ? o : 0; } /* (the graphics settings: xrc_widescreen) */
static void live_start(u32 w, u32 h) {
	u32 o = gs_obj();
	if (!live_hits && !(live_hits = malloc(LIVE_MAX * sizeof *live_hits))) return;
	live_w = w; live_h = h; live_np = 0;
	live_pairs[live_np * 2] = dev.pp[0]; live_pairs[live_np * 2 + 1] = dev.pp[1]; live_np++;
	if (o && (M32(o + 0x18) != dev.pp[0] || M32(o + 0x1c) != dev.pp[1])) { live_pairs[live_np * 2] = M32(o + 0x18); live_pairs[live_np * 2 + 1] = M32(o + 0x1c); live_np++; }
	live_asp0 = u2f(M32(UW_FLAG + 8));
	{ u32 a = f32bits(live_asp0) - 1u; int i; for (i = 0; i < 3; i++) { live_pairs[live_np * 2] = a + (u32)i; live_pairs[live_np * 2 + 1] = 0xffffffffu; live_np++; } } /* (w / h and 1 / (h / w): a bit apart) */
	live_steps(o ? M32(o + 0x18) : dev.pp[0], o ? M32(o + 0x1c) : dev.pp[1]);
	live_done = 0; live_t0 = xrc_now_us();
	if (pthread_create(&live_th, 0, live_scan, 0) != 0) return;
	live_st = 1;
}
static void xrc_widescreen(u32 w, u32 h);
static void xrc_widescreen_again(u32 w, u32 h);
/* the image's writable sections (.data, .bss): each place where a pair stands, into out */
static int image_pairs(const u32 *pairs, int np, u32 *out, int n, int max) {
	u32 b = 0x400000u, pe, ns, so, k;
	if (M16(b) != 0x5a4d) return n;
	pe = b + M32(b + 0x3c);
	if (M32(pe) != 0x4550) return n;
	ns = M16(pe + 6); so = M16(pe + 20);
	for (k = 0; k < ns; k++) {
		u32 sh = pe + 24 + so + 40 * k, lo = b + M32(sh + 12), len = M32(sh + 8), q;
		int i;
		if (!(M32(sh + 36) & 0x80000000u)) continue; /* (IMAGE_SCN_MEM_WRITE) */
		for (q = lo; q + 8 <= lo + len && n < max; q += 4)
			for (i = 0; i < np; i++) if (M32(q) == pairs[2 * i] && M32(q + 4) == pairs[2 * i + 1]) { out[n++] = q; break; }
	}
	return n;
}
#ifndef XRC_NO_TOOLS
static float live_dump_a[2]; static unsigned long long live_dump_at;
/* (tools, XRC_LIVE_DUMP: 300 frames after a change: which projections have the old aspect, which the new, and which lone words are the old one) */
static void live_dump_later(void) {
	u32 *hit = malloc(LIVE_MAX * sizeof *hit); int i, c, w;
	if (!hit) return;
	for (w = 0; w < 2; w++) {
		c = xrc_mem_find_proj(live_dump_a[w], hit, 60);
		xrc_log("xrc: live dump: later: %d projections with the %s aspect\n", c, w ? "new" : "old");
		for (i = 0; i < c; i++) xrc_log("xrc: live dump: later: %s projection at %08x x %.4f y %.4f\n", w ? "new" : "old", hit[i], (double)u2f(M32(hit[i])), (double)u2f(M32(hit[i] + 20)));
	}
	free(hit);
}
#endif
static void live_apply(void) {
	u32 o = gs_obj(), ow = dev.pp[0], oh = dev.pp[1], nw = live_w, nh = live_h, sw0 = 0, sh0 = 0, hs0 = 0, hb0, sw1, sh1, hs1, hb1;
	u32 gm = M32(0x0283e36cu); /* (the GraphicsManager: +0x14 the back buffer's w h h/w, +0x20 the UI's -- 1280 x 720 -- with
	                            * the 3D's h/w, +0x2c the 3D's: 12-21, at 16:9 and ultrawide starts) */
	int n = live_found, k, nb = 0, ns = 0, nc = 0, ncs = 0, nco = 0, nt = 0, nfc = 0;
	float asp0 = u2f(M32(UW_FLAG + 8)), asp1; /* (UW_ASP16, 02871f08: what a new camera takes -- 16:9 without the fixes) */
	unsigned long long scan_ms = (xrc_now_us() - live_t0) / 1000;
	if (o) { sw0 = M32(o + 0x18); sh0 = M32(o + 0x1c); hs0 = M32(o + 0x20); }

	hb0 = f32bits((float)oh / (float)ow);
	n = image_pairs(live_pairs, live_np, live_hits, n, LIVE_MAX);
	xrc_widescreen_again(nw, nh); /* (the aspect's fixes for the new size: the settings' sizes and aspects too) */
	asp1 = u2f(M32(UW_FLAG + 8));
	sw1 = o ? M32(o + 0x18) : nw; sh1 = o ? M32(o + 0x1c) : nh;
	hs1 = o ? M32(o + 0x20) : f32bits((float)nh / (float)nw); hb1 = f32bits((float)nh / (float)nw);
	for (k = 0; k < n; k++) {
		u32 q = live_hits[k], a, b, tw, th, th_w;
		int is_s;
		if ((o && q + 8 > o && q < o + 0x30) || (q + 8 > UW_FLAG && q < UW_FLAG + 0x100)) continue; /* (ours: xrc_widescreen's) */
		if (gm && q + 8 > gm + 0x14 && q < gm + 0x38) continue; /* (the GraphicsManager's own: below) */
		a = M32(q); b = M32(q + 4);
		if (a - (f32bits(live_asp0) - 1u) <= 2u) { /* (a camera: made with the aspect of its time -- kept, the 3D was squeezed or stretched until the next area) */
			u32 fl = live_cam(q);
			if (fl) {
				M32(q) = f32bits(asp1); M16(fl) |= 0x10u; nc++;
#ifndef XRC_NO_TOOLS
				xrc_log("xrc: resolution: a camera: its aspect at %08x, its flags at %08x\n", q, fl);
#endif
			} else if (live_camset(q)) { M32(q) = f32bits(asp1); ncs++; }
			else {
				nco++;
#ifndef XRC_NO_TOOLS
				if (xrc_tool_env("XRC_LIVE_DUMP") && xrc_mem_used(q - 32u, 64u)) xrc_log("xrc: live dump: the old aspect at %08x: %08x %08x %08x %08x [] %08x %08x %08x %08x\n", q, M32(q - 16), M32(q - 12), M32(q - 8), M32(q - 4), M32(q + 4), M32(q + 8), M32(q + 12), M32(q + 16));
#endif
			}
			continue;
		}
		if (a == ow && b == oh) is_s = o && sw0 == ow && sh0 == oh && (M32(q + 8) == 1 || (hs0 && M32(q - 4) == hs0));
		else if (o && a == sw0 && b == sh0) { is_s = M32(q + 8) == 1 || (hs0 && M32(q - 4) == hs0); if (!is_s) continue; }
		else if (live_texobj(q) && live_step(&a, &b, o ? sw0 : ow, o ? sh0 : oh, sw1, sh1)) { M32(q) = a; M32(q + 4) = b; nt++; continue; }
		else continue; /* (changed since the scan, or another thing of a half's size) */
		tw = is_s ? sw1 : nw; th = is_s ? sh1 : nh; th_w = is_s ? hs1 : hb1;
		M32(q) = tw; M32(q + 4) = th;
		if (M32(q + 8) == hs0 || M32(q + 8) == hb0) M32(q + 8) = th_w;
		if (M32(q - 4) == hs0 || M32(q - 4) == hb0) M32(q - 4) = th_w;
		if (is_s) ns++; else nb++;
	}
	{ /* (the field's camera manager, [027ff554]: the aspect it gives its camera each frame -- 00628070, 00628eb0; set by 00629dc0) */
		u32 m = M32(0x027ff554u);
		if (m && xrc_mem_used(m + 0x3fcu, 4u) && M32(m + 0x3fcu) - (f32bits(live_asp0) - 1u) <= 2u) { M32(m + 0x3fcu) = f32bits(asp1); nfc = 1; }
	}
	if (gm && M32(gm + 0x14) == ow && M32(gm + 0x18) == oh && M32(gm + 0x20) == 1280u && M32(gm + 0x24) == 720u) {
		M32(gm + 0x14) = nw; M32(gm + 0x18) = nh; M32(gm + 0x1c) = hb1;
		M32(gm + 0x28) = hs1;
		M32(gm + 0x2c) = sw1; M32(gm + 0x30) = sh1; M32(gm + 0x34) = hs1;
	} else if (gm) xrc_log("xrc: resolution: the GraphicsManager not as expected (%ux%u, %ux%u): left\n", M32(gm + 0x14), M32(gm + 0x18), M32(gm + 0x20), M32(gm + 0x24));
#ifndef XRC_NO_TOOLS
	if (xrc_tool_env("XRC_LIVE_DUMP")) { live_dump_a[0] = asp0; live_dump_a[1] = asp1; live_dump_at = dev.frames + 300; }
	if (xrc_tool_env("XRC_LIVE_DUMP")) { /* (what still holds the old size, or its half, quarter, eighth: the words around each) */
		u32 pr[8], *hit = malloc(LIVE_MAX * sizeof *hit);
		int c, i, j;
		for (i = 0; i < 4; i++) pr[2 * i] = ow >> i, pr[2 * i + 1] = oh >> i;
		c = hit ? xrc_mem_find_pairs(pr, 4, hit, LIVE_MAX) : 0;
		c = hit ? image_pairs(pr, 4, hit, c, LIVE_MAX) : 0;
		xrc_log("xrc: live dump: %d places\n", c);
		for (i = 0; i < c; i++) {
			char l[400]; int m = snprintf(l, sizeof l, "xrc: live dump: %08x:", hit[i]);
			for (j = -10; j < 10; j++) m += snprintf(l + m, sizeof l - (size_t)m, j == 0 ? " [%x" : j == 1 ? " %x]" : " %x", guest_span(hit[i] + (u32)(4 * j), 4) ? M32(hit[i] + (u32)(4 * j)) : 0xdeadu);
			xrc_log("%s\n", l);
		}
		free(hit);
	}
	if (xrc_tool_env("XRC_LIVE_DUMP")) { /* (the projections with the old aspect -- x scale, 4 zeros, y scale = the aspect times it --: the words around) */
		u32 *hit = malloc(LIVE_MAX * sizeof *hit), w[68];
		int c = hit ? xrc_mem_find_proj(live_asp0, hit, 60) : 0, i, j;
		xrc_log("xrc: live dump: %d projections\n", c);
		for (i = 0; i < c; i++) {
			char l[900]; int m = snprintf(l, sizeof l, "xrc: live dump: projection at %08x:", hit[i]);
			memcpy(w, xrc_mem + hit[i] - 80, sizeof w); /* (within its 64 KB: the scan's rule) */
			for (j = 0; j < 68; j++) m += snprintf(l + m, sizeof l - (size_t)m, j == 20 ? " [%x]" : " %x", w[j]);
			xrc_log("%s\n", l);
		}
		free(hit);
	}
#endif
	lost_ow = ow; lost_oh = oh; lost_nw = nw; lost_nh = nh;
	lost_sw0 = o ? sw0 : ow; lost_sh0 = o ? sh0 : oh; lost_sw1 = sw1; lost_sh1 = sh1;
	dev.pp[0] = nw; dev.pp[1] = nh;
	lost_state = 1; lost_n = 0;
	{ char r[32]; snprintf(r, sizeof r, "%ux%u", nw, nh); xrc_setenv("XRC_RESOLUTION", r, 1); }
	xrc_log("xrc: resolution: the game now at %ux%u (was %ux%u): %d copies of the back buffer's size and %d of the 3D's changed, %d of its smaller textures', %d cameras' aspects and %d of their settings'%s %.3f -> %.3f (%d other places with it left) (%d places found, %llu ms on a thread)\n",
	        nw, nh, ow, oh, nb, ns, nt, nc, ncs, nfc ? ", the field's" : "", (double)asp0, (double)asp1, nco, n, scan_ms);
}
/* at each Present, before it: 1 while the device is lost (the Present then returns D3DERR_DEVICELOST) */
static int lost_tick(void) {
#ifndef XRC_NO_TOOLS
	if (live_dump_at && dev.frames >= live_dump_at) { live_dump_at = 0; live_dump_later(); }
#endif
	if (lost_state) {
		if (++lost_n == 300) xrc_log("xrc: resolution: the game has not called Reset in 300 frames\n");
		return 1;
	}
	if (live_st == 1) {
		if (!__atomic_load_n(&live_done, __ATOMIC_ACQUIRE)) return 0;
		pthread_join(live_th, 0);
		live_st = 0;
		if (dev.frames - tcl_frame > 2) { xrc_log("xrc: resolution: the game does not ask TestCooperativeLevel: its size stays\n"); if (res_going) { res_going = 0; xrc_menu_res_done(0); } return 0; }
		live_apply();
		return 1;
	}
	{
		unsigned w, h;
#ifndef XRC_NO_TOOLS
		static long long at = -2;
		if (at == -2) { const char *e = xrc_tool_env("XRC_TEST_LOST"); at = e ? atoll(e) : -1; }
		if (at >= 0 && (long long)dev.frames >= at) {
			const char *e = xrc_tool_env("XRC_TEST_LOST_SIZE");
			at = -1;
			if (!(e && sscanf(e, "%ux%u", &w, &h) == 2 && w >= 320 && h >= 200)) { w = dev.pp[0]; h = dev.pp[1]; }
			xrc_log("xrc: resolution: TEST: %ux%u at frame %llu\n", w, h, dev.frames);
			live_start(w, h);
			return 0;
		}
#endif
#ifdef XRC_VULKAN /* (the window's size: vk_d3d9.c -- the software renderer's builds have none) */
		if (res_ok_at && dev.frames >= res_ok_at) { res_ok_at = 0; xrc_vk_res_settled(); xrc_menu_res_done(1); }
		{ /* (the in-game menu's) */
			extern volatile unsigned long long xrc_movie_frame_us;
			unsigned long long at0 = __atomic_load_n(&res_ask_us, __ATOMIC_ACQUIRE);
			if (at0 && !res_ok_at) {
				unsigned long long now = xrc_now_us(), mv = __atomic_load_n(&xrc_movie_frame_us, __ATOMIC_ACQUIRE);
				if (now - at0 > 800000ull && !(mv && now - mv < 500000ull) && __atomic_compare_exchange_n(&res_ask_us, &at0, 0ull, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
					w = __atomic_load_n(&res_ask_w, __ATOMIC_ACQUIRE); h = __atomic_load_n(&res_ask_h, __ATOMIC_ACQUIRE);
					if (w == dev.pp[0] && h == dev.pp[1]) xrc_menu_res_done(1);
					else if (!xrc_res_live()) xrc_menu_res_done(0);
					else if (!xrc_vk_res_room(dev.pp[0], dev.pp[1], w, h)) xrc_menu_res_done(-1);
					else { live_start(w, h); if (live_st) res_going = 1; else xrc_menu_res_done(0); }
					return 0;
				}
			}
		}
		if (tcl_calls && dev.pp[0] && xrc_live_res_poll(dev.pp[0], dev.pp[1], &w, &h)) live_start(w, h);
#endif
	}
	return 0;
}
static void v_TestCooperativeLevel(XCtx *c) {
	if (!tcl_calls++) fprintf(stderr, "xrc: d3d9 TestCooperativeLevel: the game asks (frame %llu)\n", dev.frames);
	tcl_frame = dev.frames;
	if (lost_state) RET(0x88760869u, 1); /* D3DERR_DEVICENOTRESET */
	RET(D3D_OK, 1);
}
static void v_GetAvailableTextureMem(XCtx *c) { RET(0x3ff00000u, 1); }
static void v_GetDirect3D(XCtx *c) { M32(A(1)) = dev.d3d; addref_g(c, dev.d3d); RET(D3D_OK, 2); }
static void v_GetDeviceCaps(XCtx *c) { fill_caps(A(1)); RET(D3D_OK, 2); }
static void v_GetDisplayMode(XCtx *c) { put_mode(A(2), (u32)disp_w(), (u32)disp_h(), 22); RET(D3D_OK, 3); }
/* D3DDEVICE_CREATION_PARAMETERS: AdapterOrdinal DeviceType hFocusWindow BehaviorFlags */
static void v_GetCreationParameters(XCtx *c) {
	M32(A(1)) = 0; M32(A(1) + 4) = dev.devtype; M32(A(1) + 8) = dev.hwnd; M32(A(1) + 12) = dev.flags;
	RET(D3D_OK, 2);
}
static void v_GetNumberOfSwapChains(XCtx *c) { RET(1, 1); }
static void v_GetSwapChain(XCtx *c) {
	if (A(1)) RET(D3DERR_INVALIDCALL, 3);
	if (!dev.swap) dev.swap = OBJ(new_obj(K_SWAP, &if_swap)).guest;
	addref_g(c, dev.swap);
	M32(A(2)) = dev.swap;
	RET(D3D_OK, 3);
}
/* Reset: the device's state goes back to the defaults, and what was bound is unbound (released) */
static void unbind_all(XCtx *c) {
	u32 *held[] = {&dev.ib, &dev.decl, &dev.vs, &dev.ps};
	Obj **heldo[] = {&dev.ibo, &dev.declo, &dev.vso, &dev.pso}; /* (their Obj caches) */
	unsigned k;
	for (k = 0; k < 4; k++) if (dev.rt[k]) { release_g(c, dev.rt[k]); dev.rt[k] = 0; dev.rto[k] = 0; }
	if (dev.ds) { release_g(c, dev.ds); dev.ds = 0; dev.dso = 0; }
	for (k = 0; k < 32; k++) if (dev.tex[k]) { release_g(c, dev.tex[k]); dev.tex[k] = 0; dev.texo[k] = 0; }
	for (k = 0; k < 32; k++) if (hd_app[k]) { release_g(c, hd_app[k]); hd_app[k] = 0; }
	for (k = 0; k < 16; k++) if (dev.stream[k][0]) { release_g(c, dev.stream[k][0]); dev.stream[k][0] = 0; dev.vbo[k] = 0; }
	for (k = 0; k < sizeof held / sizeof held[0]; k++) if (*held[k]) { release_g(c, *held[k]); *held[k] = 0; *heldo[k] = 0; }
}
static void v_Reset(XCtx *c) {
	if (!A(1)) RET(D3DERR_INVALIDCALL, 2);
	unbind_all(c);
	memcpy(dev.pp, xrc_mem + A(1), sizeof dev.pp);
	fprintf(stderr, "xrc: d3d9 Reset (frame %llu, %ux%u asked%s; ra %08x)\n", dev.frames, dev.pp[0], dev.pp[1], lost_state ? ", after the device was lost" : "", M32(c->esp));
	if (lost_state) { xrc_test_reset_frame = dev.frames; xrc_log("xrc: resolution: the game's Reset at %ux%u (frame %llu)\n", dev.pp[0], dev.pp[1], dev.frames); }
	lost_state = 0;
	setup_buffers(c);
	default_states();
	if (d3_be) d3_be->reset();
#ifdef XRC_VULKAN
	if (res_going) { res_going = 0; res_ok_at = dev.frames + 30; xrc_vk_res_window(dev.pp[0], dev.pp[1]); }
#endif
	memcpy(xrc_mem + A(1), dev.pp, sizeof dev.pp);
	RET(D3D_OK, 2);
}
/* a report at the first frame, then every 10 s: frames per second and draws per frame since the last one */
/* every XRC_FPS_MS (default 10000) ms: frames per second, draws per frame and the process's CPU time per frame (all
 * threads: the cost of a frame, also when the frame rate is locked) */

/* the frame report's "frame time" line (tools builds): the main thread's wall time per frame by what it did (xrc_ts_*:
 * the states add up to the frame time), its exact CPU time (Windows: QueryThreadCycleTime, the cycles converted at the
 * TSC's rate measured over the same span; GetThreadTimes is tick-sampled), the GPU's busy time (its command buffers'
 * spans, overlaps counted once) and the render thread's, and which of them limits the frame rate. n 0: the baseline. */
#ifndef XRC_NO_TOOLS
/* each frame: the frames that needed more than a refresh (the frame limiter's wait not counted), and what their main
 * thread did, for the report */
static unsigned long long ft_slow, ft_frames;
static double ft_slow_need, ft_slow_st[XS_N];
static void frame_tick(void) {
	static unsigned long long p[XS_N], pq;
	unsigned long long st[XS_N], q = xrc_now_us();
	int k;
	xrc_ts_read(st);
	if (pq) {
		double wall = (double)(q - pq) / 1000.0, need = wall - (double)(st[XS_LIMIT] - p[XS_LIMIT]) / 1000.0;
#ifdef XRC_FRAME_LIMIT
		double budget = 1000.0 / xrc_frame_limit();
#else
		double budget = 1000.0 / 30;
#endif
		ft_frames++;
		if (need > budget) {
			ft_slow++; ft_slow_need += need;
			for (k = 0; k < XS_N; k++) ft_slow_st[k] += (double)(st[k] - p[k]) / 1000.0;
		}
	}
	memcpy(p, st, sizeof p); pq = q;
}
#endif
static void frame_time_report(unsigned long long t_ms, unsigned long long n) {
#ifndef XRC_NO_TOOLS
	extern double xrc_gpu_busy_ms_total, xrc_rt_work_ms, xrc_gpu_ms_total;
	static unsigned long long s0[XS_N], spin0, cyc0, tsc0, q0, ct0;
	static double gb0, rt0;
	unsigned long long s[XS_N], cyc = 0, tsc = 0, q = xrc_now_us(), ct = 0;
	double per[XS_N], wall, cpu, spin, gpu, rt, hz;
	int k;
	const char *lim;
	xrc_ts_read(s);
#ifdef _WIN32
	{
		unsigned long long c64 = 0;
		QueryThreadCycleTime(GetCurrentThread(), &c64);
		cyc = c64;
		tsc = __rdtsc();
	}
#else
	{
		struct timespec ts;
		clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
		ct = (unsigned long long)ts.tv_sec * 1000000ull + (unsigned long long)ts.tv_nsec / 1000ull;
	}
#endif
	if (n && q > q0) {
		wall = (double)(q - q0) / 1000.0 / (double)n;
		for (k = 0; k < XS_N; k++) per[k] = (double)(s[k] - s0[k]) / 1000.0 / (double)n;
		hz = tsc > tsc0 ? (double)(tsc - tsc0) / (double)(q - q0) : 0; /* (TSC ticks per us) */
		cpu = hz > 0 ? (double)(cyc - cyc0) / hz / 1000.0 / (double)n : (double)(ct - ct0) / 1000.0 / (double)n;
		spin = (double)(xrc_main_spin_us - spin0) / 1000.0 / (double)n;
		gpu = xrc_gpu_ms_total >= 0 ? (xrc_gpu_busy_ms_total - gb0) / (double)n : -1;
		rt = (xrc_rt_work_ms - rt0) / (double)n;
		/* (the limit: the GPU when it is busy 90% of the frame; else the main thread when it works 85% of it; else the
		 * display -- frames waiting for the vertical blank -- or nothing: the frame limiter's wait) */
		{
			double need = wall - per[XS_LIMIT]; /* (the frame's time without the limiter's idle wait) */
			char gs[48];
			/* (the frames are released on the refresh: one that needs over a period waits for the next refresh in the
			 * limiter -- that wait is not time to spare. The budget: a period of the frame limit) */
#ifdef XRC_FRAME_LIMIT
			double budget = 1000.0 / xrc_frame_limit();
#else
			double budget = 0;
#endif
			lim = budget > 0 && need <= 0.95 * budget ? "none (the frames are done within the refresh; time to spare)" :
			      gpu >= 0.9 * (budget > 0 ? budget : wall) && gpu >= 0.8 * need ? "the GPU" :
			      per[XS_WORK] + per[XS_GIL] >= 0.75 * need ? "the main thread (CPU)" :
			      per[XS_GUEST] >= 0.2 * need ? "the main thread waiting on the game's worker threads" :
			      per[XS_PRESENT] + per[XS_GPU] + per[XS_RENDER] >= 0.25 * need ? "the GPU / display (the main thread waits for it)" : "mixed";
			if (gpu >= 0) snprintf(gs, sizeof gs, "%.2f ms (%.0f%% of the frame)", gpu, 100.0 * gpu / wall); else snprintf(gs, sizeof gs, "not measured");
			fprintf(stderr, "xrc: frame time %.2f ms (%.1f fps; %.2f of it needed, the rest the limiter's wait for a refresh) | main thread: %.2f working, %.2f waiting for the GIL (other threads' game code; %.2f of it spinning), %.2f waiting on the game's threads, %.2f in the frame limiter, %.2f sleeping, %.2f waiting for the GPU, %.2f for the render thread, %.2f in acquire/present | main thread on a CPU %.2f ms | GPU busy %s | render thread %.2f ms | limit: %s\n",
			        wall, 1000.0 / wall, need, per[XS_WORK], per[XS_GIL], spin, per[XS_GUEST], per[XS_LIMIT], per[XS_SLEEP], per[XS_GPU], per[XS_RENDER], per[XS_PRESENT],
			        cpu, gs, rt, lim);
			if (ft_frames && ft_slow) {
				double m = (double)ft_slow;
				fprintf(stderr, "xrc:   frames over a refresh: %llu of %llu (%.0f%%), needing %.2f ms on average: main thread %.2f working, %.2f GIL, %.2f the game's threads, %.2f GPU, %.2f render thread, %.2f acquire/present, %.2f sleeping\n",
				        ft_slow, ft_frames, 100.0 * m / (double)ft_frames, ft_slow_need / m, ft_slow_st[XS_WORK] / m, ft_slow_st[XS_GIL] / m,
				        ft_slow_st[XS_GUEST] / m, ft_slow_st[XS_GPU] / m, ft_slow_st[XS_RENDER] / m, ft_slow_st[XS_PRESENT] / m, ft_slow_st[XS_SLEEP] / m);
			}
		}
	}
	memcpy(s0, s, sizeof s0);
	spin0 = xrc_main_spin_us; cyc0 = cyc; tsc0 = tsc; q0 = q; ct0 = ct;
	gb0 = xrc_gpu_busy_ms_total; rt0 = xrc_rt_work_ms;
	ft_slow = ft_frames = 0; ft_slow_need = 0; memset(ft_slow_st, 0, sizeof ft_slow_st);
	(void)t_ms;
#else
	(void)t_ms; (void)n;
#endif
}

void xrc_bench_present(unsigned long long real);
unsigned long long xrc_qpc_real(void);
#ifndef XRC_NO_TOOLS
/* XRC_TRACE_RT=a,b (tools): frames a..b -- render targets, viewports, clears, copies, draws and presents, a line each */
static int tr_st = -1;
static unsigned long long tr_fa, tr_fb;
void xrc_trace_frames(unsigned n) { tr_st = 1; tr_fa = dev.frames + 1; tr_fb = dev.frames + n; } /* (hle_dinput.c's XRC_WALK R step) */
static int tr_on(void) {
	int st = tr_st;
	unsigned long long fa = tr_fa, fb = tr_fb;
	if (st < 0) {
		const char *e = xrc_tool_env("XRC_TRACE_RT"), *p;
		st = 0;
		if (e) { fa = strtoull(e, 0, 10); p = strchr(e, ','); fb = p ? strtoull(p + 1, 0, 10) : fa; st = 1; }
		tr_st = st; tr_fa = fa; tr_fb = fb;
	}
	return st && dev.frames >= fa && dev.frames <= fb;
}
static const char *tr_obj(u32 g, char *buf) {
	Obj *o = g ? obj_of(g) : 0;
	if (!o) sprintf(buf, "%08x", g); else sprintf(buf, "%08x(%ux%u k%d f%u p%08x)", g, o->w, o->h, o->kind, o->fmt, o->parent);
	return buf;
}
static const char *tr_rect(u32 p, char *buf) {
	if (!p) strcpy(buf, "all"); else sprintf(buf, "%d,%d-%d,%d", (int)M32(p), (int)M32(p + 4), (int)M32(p + 8), (int)M32(p + 12));
	return buf;
}
/* XRC_TRACE_RING=1 (tools): the same lines for every frame kept in memory (the last few seconds); F12 writes them to
 * xrc_trace_N.txt in the working directory (vk_d3d9.c fov_key sets xrc_trace_dump) */
#define TRL 320
static u32 TRN = 98304; /* (lines; XRC_TRACE_RING_LINES=N: more history -- N x 320 bytes of memory) */
static char *tr_ring;
static u32 tr_next, tr_used;
volatile int xrc_trace_dump;
static int tr_ring_on(void) {
	static int on = -1;
	if (on < 0) {
		const char *n = xrc_tool_env("XRC_TRACE_RING_LINES");
		if (n && atoi(n) >= 1024) TRN = (u32)atoi(n);
		on = xrc_tool_env("XRC_TRACE_RING") != 0; if (on && !(tr_ring = (char *)malloc((size_t)TRL * TRN))) on = 0;
	}
	return on;
}
static void tr_emit(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void tr_emit(const char *fmt, ...) {
	va_list ap;
	if (tr_on()) { va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap); }
	if (tr_ring_on()) {
		va_start(ap, fmt); vsnprintf(tr_ring + (size_t)tr_next * TRL, TRL, fmt, ap); va_end(ap);
		tr_next = (tr_next + 1) % TRN;
		if (tr_used < TRN) tr_used++;
	}
}
static void tr_dump(void) {
	static int n;
	char name[64];
	FILE *f;
	u32 k, i;
	xrc_trace_dump = 0;
	if (!tr_ring_on()) return;
	snprintf(name, sizeof name, "xrc_trace_%ux%u_%d.txt", M32(0x026e5168u), M32(0x026e516cu), ++n);
	if (!(f = fopen(name, "w"))) return;
	for (k = 0; k < tr_used; k++) { i = (tr_next + TRN - tr_used + k) % TRN; fputs(tr_ring + (size_t)i * TRL, f); }
	fclose(f);
	xrc_log("xrc: trace: %u lines written to %s\n", tr_used, name);
}
#define TR(...) do { if (tr_on() || tr_ring_on()) tr_emit(__VA_ARGS__); } while (0)

#else
#define TR(...) do {} while (0)
#endif
/* XRC_STATE_HASH=FILE (tools): a line per frame -- "frame hash draws" -- the hash over the shader constants set and the
 * draw calls (their counts, no pointers) of that frame: two runs of the stepped-clock bench (XRC_BENCH) that did the
 * same work write the same lines (the game is deterministic there), so it compares a build against another, e.g. a
 * batch of fast overrides against their translations (XRC_FAST_SKIP / XRC_NO_FAST) */
#ifndef XRC_NO_TOOLS
static int sh_on = -1;
static unsigned long long sh_h = 1469598103934665603ull, sh_n;
static FILE *sh_f;
static void sh_mix(const void *p, unsigned n) {
	const unsigned char *b = (const unsigned char *)p;
	unsigned long long h = sh_h;
	unsigned i;
	for (i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; }
	sh_h = h;
}
static int sh_init(void) {
	const char *f = xrc_tool_env("XRC_STATE_HASH");
	sh_on = 0;
	if (f && *f && (sh_f = fopen(f, "w")) != 0) sh_on = 1;
	return sh_on;
}
#define SH_ON() (sh_on < 0 ? sh_init() : sh_on)
static long long sh_dump_at = -2;
static FILE *sh_df;

static void sh_dump(const char *what, u32 reg, const void *p, unsigned n) {
	unsigned k;
	if (!sh_df) return;
	fprintf(sh_df, "%s %u:", what, reg);
	for (k = 0; k + 4 <= n; k += 4) fprintf(sh_df, " %08x", *(const u32 *)((const u8 *)p + k));
	fprintf(sh_df, "\n");
}
#define SH_MIX(p_, n_) do { if (SH_ON()) sh_mix((p_), (n_)); } while (0)
#define SH_DUMP(w_, r_, p_, n_) do { if (sh_df) sh_dump((w_), (r_), (p_), (n_)); } while (0)
static void sh_draw(int kind, const u32 *a) {
	u32 v[8];
	int k, n = 0;
	if (!SH_ON()) return;
	v[n++] = (u32)kind;
	for (k = 0; k < 8; k++) {
		if ((kind == 2 && k == 2) || (kind == 3 && (k == 4 || k == 6))) continue; /* (pointers) */
		v[n++] = a[k];
		if (n == 8) break;
	}
	sh_mix(v, (unsigned)n * 4);
	sh_n++;
	SH_DUMP("draw", (u32)kind, v, (unsigned)n * 4);
}
static void sh_frame(unsigned long long frame) {
	if (!SH_ON()) return;
	fprintf(sh_f, "%llu %016llx %llu\n", frame, sh_h, sh_n);
	if (sh_dump_at == -2) { const char *e = xrc_tool_env("XRC_STATE_HASH_DUMP"); sh_dump_at = e ? atoll(e) : -1; }
	if (sh_df) { fclose(sh_df); sh_df = 0; }
	if (sh_dump_at >= 0 && (long long)frame + 1 == sh_dump_at) { char nm[600]; snprintf(nm, sizeof nm, "%s.dump", xrc_tool_env("XRC_STATE_HASH")); sh_df = fopen(nm, "w"); }
	if ((frame & 63) == 0) fflush(sh_f);
	sh_h = 1469598103934665603ull; sh_n = 0;
}
#else
#define SH_MIX(p_, n_) do { } while (0)
#define SH_DUMP(w_, r_, p_, n_) do { } while (0)
#define sh_draw(k_, a_) do { } while (0)
#define sh_frame(f_) do { } while (0)
#endif
static void present(XCtx *c) {
	xrc_rlach_frame(); /* (RecompLauncher's achievements: the session started at the first frame -- xrc_rlach.c) */
	static int sheets;
	if (!sheets) { sheets = 1; xrc_theme_ready(); } /* (the page's faces -- the HD pack's sheets or the built-in one -- at the first frame: no box before the page) */
	xrc_menu_watch_settings(); /* (the game's own Settings screen: the options page in its place -- XIII-2's only, so far) */
#ifndef XRC_NO_TOOLS
	sh_frame(dev.frames);
	{ /* (XRC_TEST_BTN=frame: from then on the game's Controller Type chosen, as in its Settings -- issue #100) */
		static long long at = -2;
		if (at == -2) at = xrc_tool_env("XRC_TEST_BTN") ? atoll(xrc_tool_env("XRC_TEST_BTN")) : -1;
		if (at >= 0 && (long long)dev.frames >= at) { u32 cfg = M32(0x0282b148u); if (cfg && guest_span(cfg + 0x2c, 4)) M32(cfg + 0x2c) &= ~(1u << 13); M32(0x02826bf4u) = 0; }
	}
	{ /* XRC_TRACE_RING_AT=frame[,frame..] (up to 8): the ring written at those frames too */
		static long long at[8]; static int nat = -1, i;
		if (nat < 0) { const char *s = xrc_tool_env("XRC_TRACE_RING_AT"); char *e; nat = 0; while (s && *s && nat < 8) { at[nat++] = strtoll(s, &e, 10); s = *e == ',' ? e + 1 : ""; } }
		for (i = 0; i < nat; i++) if (at[i] > 0 && (long long)dev.frames == at[i]) xrc_trace_dump = 1;
		if (xrc_trace_dump) tr_dump();
	}
	TR("xrc: tr: f%llu Present (back buffer %08x)\n", dev.frames, dev.backbuf);
	{ /* (the test translation build/xg_uw: its probe in 00e551b0, the render-target pool lookup, rings each miss at
	   * 02871f70 (8 of: caller, w, h, format), the count at 02871f64. Each new kind logged once, the total every 600 frames;
	   * the pools' entries (w x h format) at the first miss.) */
		static u32 seen_n, kinds[64][4], nk, logged_total;
		u32 n = M32(0x02871f64u), i, k;
		if (n != seen_n) {
			if (!seen_n) { /* (the pools: [[0283a1c4] + 0x14 / 0x28] vectors of 8-byte entries) */
				u32 pm = M32(0x0283a1c4u), off;
				for (off = 0x14; pm && off <= 0x28; off += 0x14) {
					u32 b = M32(pm + off + 4), e = M32(pm + off + 8), p;
					char line[1024]; int len = 0;
					for (p = b; b && p < e && p < b + 8 * 48 && len < 900; p += 8) { u32 t = M32(p); if (t) len += snprintf(line + len, sizeof line - len, " %ux%u/%u%s", M32(t + 0x10), M32(t + 0x14), M32(t + 0x20), M8(p + 4) ? "*" : ""); }
					line[len] = 0;
					xrc_log("xrc: pool probe: pool +%#x (%u entries):%s\n", off, b ? (e - b) / 8 : 0, line);
				}
			}
			for (i = n - seen_n > 8 ? n - 8 : seen_n; i != n; i++) {
				u32 a = 0x02871f70u + (i & 7) * 16, r = M32(a), w = M32(a + 4), h = M32(a + 8), f = M32(a + 12);
				for (k = 0; k < nk && !(kinds[k][0] == r && kinds[k][1] == w && kinds[k][2] == h && kinds[k][3] == f); k++) {}
				if (k == nk && nk < 64) {
					kinds[nk][0] = r; kinds[nk][1] = w; kinds[nk][2] = h; kinds[nk][3] = f; nk++;
					xrc_log("xrc: pool probe: frame %llu: miss from %08x: %ux%u format %u (GM +0x20 %ux%u, +0x2c %ux%u)\n", dev.frames, r, w, h, f,
						M32(M32(0x0283e36cu) + 0x20), M32(M32(0x0283e36cu) + 0x24), M32(M32(0x0283e36cu) + 0x2c), M32(M32(0x0283e36cu) + 0x30));
				}
			}
			seen_n = n;
		}
		if (dev.frames % 600 == 0 && n != logged_total) { logged_total = n; xrc_log("xrc: pool probe: %u misses by frame %llu\n", n, dev.frames); }
	}
	{ /* XRC_SCAN_U32=frame:v1,v2,... (tools, Linux: untouched guest pages read as zeros): at that frame, where in guest
	   * memory each dword value is stored */
		static long long at = -2;
		static u32 vals[8], nv;
		if (at == -2) {
			const char *e = xrc_tool_env("XRC_SCAN_U32"), *p;
			at = -1;
			if (e && (p = strchr(e, ':'))) { at = atoll(e); for (p++; *p && nv < 8; ) { vals[nv++] = (u32)strtoul(p, (char **)&p, 16); if (*p == ',') p++; else break; } }
		}
		if (at > 0 && (long long)dev.frames == at) {
			u32 j, hits = 0;
			unsigned long long a;
			for (a = 0x00400000ull; a < 0xffe00000ull && hits < 256; a += 4) {
				u32 w = *(const u32 *)(xrc_mem + a);
				if (!w) continue;
				for (j = 0; j < nv; j++) if (w == vals[j]) { fprintf(stderr, "xrc: scan: %08x at %08llx\n", w, a); hits++; }
				if (nv == 2 && vals[0] > vals[1] && w >= vals[1] && w < vals[0]) { fprintf(stderr, "xrc: scan: %08x at %08llx (in range)\n", w, a); hits++; } /* (two values, the first larger: a range hi,lo) */
			}
			fprintf(stderr, "xrc: scan: done (%u hits)\n", hits);
			{ const char *d = xrc_tool_env("XRC_SCAN_DUMP"); u32 da, dn, i; if (d && sscanf(d, "%x,%x", &da, &dn) == 2) for (i = 0; i < dn; i += 16) fprintf(stderr, "xrc: dump: %08x: %08x %08x %08x %08x\n", da + i, M32(da + i), M32(da + i + 4), M32(da + i + 8), M32(da + i + 12)); }
		}
	}
	{ /* XRC_MEMDUMP=frame[,frame..] (tools; up to 16): at those frames guest memory into XRC_MEMDUMP_DIR (default .)
	   * /dump_<frame>.bin -- "XRCDMP01", then runs of 4 KB pages not all zero: {u32 address, u32 length, bytes}
	   * (tools/memscan reads them). XRC_MEMPOKE=frame[+]:addr=value[/addr=value..][;..] (hex addresses, decimal
	   * values; "f" after a value: a float): those dwords written at that frame ("+": at every frame from it on) */
		static long long at[16]; static int nat = -1, i;
		static struct { long long f; int every; u32 n, a[16], v[16], ind[16]; } pk[16];
		static int npk;
		if (nat < 0) {
			const char *s = xrc_tool_env("XRC_MEMDUMP"); char *e;
			nat = 0;
			while (s && *s && nat < 16) { at[nat++] = strtoll(s, &e, 10); s = *e == ',' ? e + 1 : ""; }
			s = xrc_tool_env("XRC_MEMPOKE");
			while (s && *s && npk < 16) {
				pk[npk].f = strtoll(s, &e, 10); s = e;
				if (*s == '+') { pk[npk].every = 1; s++; }
				if (*s == ':') s++;
				while (*s && *s != ';' && pk[npk].n < 16) {
					u32 a, v, ind = 0;
					if (*s == '[') { ind = (u32)strtoul(s + 1, &e, 16); if (*e != ']' || e[1] != '+') break; s = e + 2; } /* ([base]+off: a pointer's target) */
					a = (u32)strtoul(s, &e, 16);
					if (*e != '=') break;
					pk[npk].ind[pk[npk].n] = ind;
					s = e + 1;
					{ char *fe; double dv = strtod(s, &fe); if (*fe == 'f') { float fv = (float)dv; memcpy(&v, &fv, 4); e = fe + 1; } else v = (u32)strtoll(s, &e, 10); }
					pk[npk].a[pk[npk].n] = a; pk[npk].v[pk[npk].n] = v; pk[npk].n++;
					s = *e == '/' ? e + 1 : e;
				}
				npk++;
				while (*s && *s != ';') s++;
				if (*s == ';') s++;
			}
			if (npk) xrc_log("xrc: memdump: %d pokes\n", npk);
		}
		for (i = 0; i < npk; i++)
			if ((long long)dev.frames == pk[i].f || (pk[i].every && (long long)dev.frames > pk[i].f)) {
				u32 k;
				for (k = 0; k < pk[i].n; k++) { u32 a = pk[i].a[k] + (pk[i].ind[k] ? M32(pk[i].ind[k]) : 0u); if (a >= 0x10000u) M32(a) = pk[i].v[k]; }
				if ((long long)dev.frames == pk[i].f) xrc_log("xrc: memdump: frame %llu: %u dwords poked (first %08x = %u)\n", dev.frames, pk[i].n, pk[i].a[0], pk[i].v[0]);
			}
#ifndef _WIN32 /* (Windows: reading an untouched page would give it RAM) */
		for (i = 0; i < nat; i++) if (at[i] > 0 && (long long)dev.frames == at[i]) {
			const char *d = xrc_tool_env("XRC_MEMDUMP_DIR");
			char fn[1024];
			FILE *f;
			unsigned long long a, run = 0, total = 0;
			snprintf(fn, sizeof fn, "%s/dump_%llu.bin", d ? d : ".", dev.frames);
			if (!(f = fopen(fn, "wb"))) { xrc_log("xrc: memdump: %s not written\n", fn); continue; }
			fwrite("XRCDMP01", 1, 8, f);
			for (a = 0x00400000ull; a <= 0xfffff000ull; a += 4096) { /* (a page not all zero: into the run) */
				const unsigned long long *p = (const unsigned long long *)(xrc_mem + a);
				u32 j, nz = 0;
				for (j = 0; j < 512 && !nz; j++) nz = p[j] != 0;
				if (nz && !run) run = a;
				if ((!nz || a == 0xfffff000ull) && run) {
					u32 ra = (u32)run, rn = (u32)((nz ? a + 4096 : a) - run);
					fwrite(&ra, 4, 1, f); fwrite(&rn, 4, 1, f); fwrite(xrc_mem + ra, 1, rn, f);
					total += rn; run = 0;
				}
			}
			fclose(f);
			xrc_log("xrc: memdump: frame %llu: %s (%llu MB)\n", dev.frames, fn, total >> 20);
		}
#endif
	}
#endif
	xrc_bench_present(xrc_qpc_real()); /* (XRC_BENCH, xrc_bench.c: counts frames, steps its clock, measures) */
	static unsigned long long t0, f0, d0, c0, m0, w0;
	extern unsigned long long xrc_frame_wait_us;
	extern double xrc_gpu_ms_total;
	static double g0;
	static long every = -1;
	struct timespec ts;
	unsigned long long t, cpu, mcpu;
	if (every < 0) every = xrc_tool_env("XRC_FPS_MS") ? atol(xrc_tool_env("XRC_FPS_MS")) : 10000;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	t = (unsigned long long)ts.tv_sec * 1000ull + (unsigned long long)ts.tv_nsec / 1000000ull;
	cpu = mcpu = 0;
	if (dev.frames == 0 || t - t0 >= (unsigned long long)every) { /* (only for the report below: frames is counted after this) */
#ifdef _WIN32
	{ /* (winpthreads' process CPU clock counts only the calling thread) */
		unsigned long long cr, ex, kt, ut; /* (FILETIMEs: 100 ns) */
		GetProcessTimes(GetCurrentProcess(), &cr, &ex, &kt, &ut);
		cpu = (kt + ut) / 10ull;
		GetThreadTimes(GetCurrentThread(), &cr, &ex, &kt, &ut);
		mcpu = (kt + ut) / 10ull;
	}
#else
	clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
	cpu = (unsigned long long)ts.tv_sec * 1000000ull + (unsigned long long)ts.tv_nsec / 1000ull;
	clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts); /* (the presenting thread: the game's main thread) */
	mcpu = (unsigned long long)ts.tv_sec * 1000000ull + (unsigned long long)ts.tv_nsec / 1000ull;
#endif
	}
	{ extern void xrc_bbi_frame(XCtx *); xrc_bbi_frame(c); } /* (button icons: the controller kind; the game's option to match) */
	{ extern void xrc_gestalt_frame(XCtx *); xrc_gestalt_frame(c); } /* (an Eidolon battle's last press, xrc_gestalt.c) */
	{ extern void xrc_qsave_frame(XCtx *, unsigned long long); xrc_qsave_frame(c, dev.frames); } /* (Quick Save / Quick Load: xrc_qsave.c) */
	xrc_prof_frame();
#ifndef XRC_NO_TOOLS
	frame_tick();
	dt_frame();
#endif
	dev.frames++;
#if defined(XRC_VULKAN) && !defined(__EMSCRIPTEN__)
	hdm_frame(); /* (HD textures: smaller levels that are ready) */
#endif
	ref_flush(c);
	if (dev.frames % 600 == 0) survey_write();
	{ /* (call counts from XRC_PROFILE_DELAY seconds on) */
		static unsigned long long tm;
		void xrc_count_mark(void);
		if (!tm) tm = t + (xrc_tool_env("XRC_PROFILE_DELAY") ? (unsigned long long)(atof(xrc_tool_env("XRC_PROFILE_DELAY")) * 1000.0) : 0) + 1;
		if (tm != 1 && t >= tm) { xrc_count_mark(); tm = 1; }
	}
#ifndef XRC_NO_TOOLS
	{ /* XRC_COUNT_WIN=A,B (XRC_COUNT_CALLS builds): the counts of Presents A to B alone, to XRC_COUNT_FILE at B */
		static unsigned long long wa, wb; static int w = -1;
		void xrc_count_dump(void), xrc_count_mark(void);
		if (w < 0) { const char *v = xrc_tool_env("XRC_COUNT_WIN"); w = v && sscanf(v, "%llu,%llu", &wa, &wb) == 2; }
		if (w && dev.frames == wa) xrc_count_mark();
		if (w && dev.frames == wb) { xrc_count_dump(); xrc_log("xrc: counts of Presents %llu to %llu written\n", wa, wb); }
		{ /* XRC_COUNT_EVERY=N: each N Presents' counts to XRC_COUNT_FILE.<frame> (slices: summed by what the frames were) */
		  static int ev = -1; if (ev < 0) { const char *v = xrc_tool_env("XRC_COUNT_EVERY"); ev = v ? atoi(v) : 0; }
		  if (ev > 0 && dev.frames % (unsigned)ev == 0) { void xrc_count_slice(unsigned long long); if (dev.frames > (unsigned)ev) xrc_count_slice(dev.frames); xrc_count_mark(); } }
	}
#endif
	static unsigned long long t_first; /* (the first frame: the time since, on each line) */
	if (!t_first) t_first = t;
	if (dev.frames == 1 || t - t0 >= (unsigned long long)every) {
		if (dev.frames > 1)
			fprintf(stderr, "xrc: d3d9 frame %llu: %.1f fps, %llu draws/frame, %.2f ms cpu/frame (main thread %.2f; busy %.2f ms/frame); at %.2f s\n", dev.frames,
			        (double)(dev.frames - f0) * 1000.0 / (double)(t - t0), (ndraws - d0) / (dev.frames - f0),
			        (double)(cpu - c0) / 1000.0 / (double)(dev.frames - f0), (double)(mcpu - m0) / 1000.0 / (double)(dev.frames - f0),
			        ((double)(t - t0) * 1000.0 - (double)(xrc_frame_wait_us - w0)) / 1000.0 / (double)(dev.frames - f0), (double)(t - t_first) / 1000.0);
		if (dev.frames > 1 && xrc_gpu_ms_total >= 0) /* (the GPU's time: its command buffers, start to end) */
			fprintf(stderr, "xrc: d3d9 frame %llu: GPU %.2f ms/frame\n", dev.frames, (xrc_gpu_ms_total - g0) / (double)(dev.frames - f0));
		frame_time_report(t, dev.frames > 1 ? dev.frames - f0 : 0);
#ifdef XRC_NAN_PROBE
		{
			extern unsigned long long xrc_nonfinite_n[2];
			fprintf(stderr, "xrc:   non-finite so far: %llu NaNs found by tests, %llu compares with an infinity\n", xrc_nonfinite_n[0], xrc_nonfinite_n[1]);
			{ extern void xrc_nan_sites_print(void); xrc_nan_sites_print(); }
		}
#endif
		{ /* XRC_DISP_STATS: and the dispatched calls per frame */
			unsigned long long xrc_ncalls(void);
			static unsigned long long n0;
			unsigned long long n = xrc_ncalls();
			if (xrc_tool_env("XRC_DISP_STATS") && dev.frames > 1) fprintf(stderr, "xrc:   %.0f dispatched calls/frame\n", (double)(n - n0) / (double)(dev.frames - f0));
			n0 = n;
			{ void xrc_disp_dump(void); static int done; if (!done && xrc_tool_env("XRC_DISP_STATS") && dev.frames >= (unsigned long long)atoll(xrc_tool_env("XRC_DISP_STATS"))) { done = 1; xrc_disp_dump(); } }
		}
		/* XRC_THREAD_CPU: and the per-thread breakdown (a silent baseline at the first frame) */
		if (xrc_getenv("XRC_THREAD_CPU")) xrc_thread_report(dev.frames > 1 ? stderr : 0, dev.frames > 1 ? dev.frames - f0 : 1);
		if (xrc_tool_env("XRC_IMPORT_TIME")) xrc_import_report(dev.frames > 1 ? stderr : 0, dev.frames > 1 ? dev.frames - f0 : 1);
		if (xrc_tool_env("XRC_TRACE_WAITS")) {
			void xrc_wait_report(FILE *f, unsigned long long nframes);
			xrc_wait_report(dev.frames > 1 ? stderr : 0, dev.frames > 1 ? dev.frames - f0 : 1);
		}
		if (dev.frames == 1) fprintf(stderr, "xrc: d3d9 frame 1\n");
		t0 = t; f0 = dev.frames; d0 = ndraws; c0 = cpu; m0 = mcpu; w0 = xrc_frame_wait_us; g0 = xrc_gpu_ms_total;
	}
}
/* Movie letterbox (2026-11-30): at an aspect other than 16:9 (UW_FLAG 1, ultrawide; 2, taller) an FMV is drawn into the
 * middle 16:9 only (ultrawide.s c_1008fb6: a centred quad; 16:10, letterboxed by UW_LBY) and the rest of the back buffer
 * keeps whatever was there -- artifacts (the user's report: "FMVs rendering artifacts in regions that should be blacked
 * out at ultrawide"). While a movie plays (xrc_movie_mark from hle_bink.c: its per-frame calls, BinkDoFrameAsync /
 * BinkNextFrame / BinkWait, the MP4 path's and the Bink2 DLL's alike; BinkClose ends it at once) the back buffer outside
 * the middle 16:9 is filled black just before the Present (two ColorFills: bars at the sides, or above and below).
 * Real-time cutscenes are left as they are (their extra picture is wanted). XRC_MOVIE_LETTERBOX=0: off (live).
 * The main menu (2026-12-01, the user: "when you press E in the field ... it's completely rendered wrong" at ultrawide):
 * it is laid out as a centred 16:9 block, but its backdrop stops short of the edges, the field shows through at the
 * sides and its rule lines run off unevenly. While it is open (its per-frame update 009b5720: gm_frame, below) the
 * sides are blacked out the same way -- ultrawide only (a 16:10 menu fills its screen). XRC_MENU_PILLARBOX=0: off (live). */
static volatile unsigned long long cs_frame; /* (dev.frames + 1 when a movie's frame was last asked for; 0 none) */
static volatile unsigned long long gm_frame; /* (dev.frames + 1 when the main menu's update last ran: xrc_gui_menu_mark) */
volatile unsigned long long xrc_movie_frame_us; /* (vblank.c: a movie's per-frame calls lately -- Android's vsync lock while one plays) */
void xrc_movie_mark(int on) { cs_frame = on ? dev.frames + 1 : 0; __atomic_store_n(&xrc_movie_frame_us, on ? xrc_now_us() : 0ull, __ATOMIC_RELEASE); }
static int uw_menu_on(void); /* (the ultrawide menu laid out instead: menu_uw, below) */
static void cs_letterbox(void) {
	static int on = -1, mon = -1;
	static unsigned g;
	static u32 rc;
	static int was, mwas;
	unsigned long long f = cs_frame, m = gm_frame;
	int now, menu;
	Obj *bb;
	u32 w, h, k, a[3], r[2][4];
	if (on < 0 || XRC_ENV_CHANGED(g)) {
		const char *e = xrc_getenv("XRC_MOVIE_LETTERBOX"), *e2 = xrc_getenv("XRC_MENU_PILLARBOX");
		on = !(e && *e == '0');
		mon = !(e2 && *e2 == '0');
	}
	now = on && f && dev.frames <= f + 30 && M32(UW_FLAG); /* (held half a second past the last call: a 30 fps movie's calls are not every frame) */
	menu = mon && !uw_menu_on() && m && dev.frames <= m + 4 && M32(UW_FLAG) == 1; /* (the main menu's update runs while it is open; 4 frames: a 30 fps update leaves no gaps) */
	if (now != was) { was = now; xrc_log("xrc: d3d9: movie letterbox %s (frame %llu)\n", now ? "on" : "off", dev.frames); }
	if (menu != mwas) { mwas = menu; xrc_log("xrc: d3d9: main menu pillarbox %s (frame %llu)\n", menu ? "on" : "off", dev.frames); }
	if ((!now && !menu) || !d3_be || !dev.backbuf || !(bb = obj_of(dev.backbuf))) return;
	w = bb->w; h = bb->h;
	if (w < 16 || h < 16) return;
	if (!now && (unsigned long long)w * 9 <= (unsigned long long)h * 16) return; /* (the menu: side bars only) */
	if ((unsigned long long)w * 9 > (unsigned long long)h * 16) { /* (wider: bars at the sides) */
		u32 vw = (u32)(((unsigned long long)h * 16 + 4) / 9), x0 = (w - vw) / 2;
		r[0][0] = 0; r[0][1] = 0; r[0][2] = x0; r[0][3] = h;
		r[1][0] = x0 + vw; r[1][1] = 0; r[1][2] = w; r[1][3] = h;
	} else { /* (taller: above and below) */
		u32 vh = (u32)(((unsigned long long)w * 9 + 8) / 16), y0 = (h - vh) / 2;
		r[0][0] = 0; r[0][1] = 0; r[0][2] = w; r[0][3] = y0;
		r[1][0] = 0; r[1][1] = y0 + vh; r[1][2] = w; r[1][3] = h;
	}
	if (!rc) rc = xrc_alloc(16, 16);
	for (k = 0; k < 2; k++) {
		if (r[k][2] <= r[k][0] || r[k][3] <= r[k][1]) continue;
		memcpy(xrc_mem + rc, r[k], 16);
		a[0] = dev.backbuf; a[1] = rc; a[2] = 0xff000000u;
		d3_be->color_fill(a);
	}
}
static void hud_frame(void); /* (the ultrawide battle HUD: below) */
static void v_Present(XCtx *c) { if (lost_tick()) { dev.frames++; RET(0x88760868u, 5); } hud_frame(); fov_frame(0); cs_letterbox(); if (d3_be) d3_be->present(); present(c); RET(D3D_OK, 5); }
static void v_GetBackBuffer(XCtx *c) {
	if (A(1) || A(2)) RET(D3DERR_INVALIDCALL, 5);
	addref_g(c, dev.backbuf);
	M32(A(4)) = dev.backbuf;
	RET(D3D_OK, 5);
}
/* D3DRASTER_STATUS: InVBlank ScanLine */
static void v_GetRasterStatus(XCtx *c) { M32(A(2)) = 0; M32(A(2) + 4) = 0; RET(D3D_OK, 3); }
static void v_GetGammaRamp(XCtx *c) {
	u32 p = A(2), k;
	for (k = 0; k < 256; k++) M16(p + 2 * k) = M16(p + 512 + 2 * k) = M16(p + 1024 + 2 * k) = (u16)(k * 257);
	RET(0, 3);
}

/* textures */
/* a texture's bytes, every level and face (0: a size not made -- a dimension 0 or over MAX_DIM, or too many bytes) */
static unsigned long long tex_bytes(int kind, u32 w, u32 h, u32 d, u32 levels, u32 fmt) {
	unsigned long long n = 0;
	u32 l;
	if (!w || !h || !d || w > MAX_DIM || h > MAX_DIM || d > (kind == K_VTEX ? 2048u : 1u)) return 0;
	for (l = 0; l < levels; l++)
		n += (unsigned long long)pitch_of(fmt, dim(w, l)) * rows_of(fmt, dim(h, l)) * (kind == K_VTEX ? dim(d, l) : 1);
	if (kind == K_CUBE) n *= 6;
	return n <= MAX_RES_BYTES ? n : 0;
}
/* (0: not made -- the size; tex_bytes) */
static u32 make_tex(int kind, Iface *f, u32 w, u32 h, u32 d, u32 levels, u32 usage, u32 fmt, u32 pool) {
	u32 n = (usage & 0x400 /* AUTOGENMIPMAP */) ? 1 : nlevels(w, kind == K_CUBE ? w : h, kind == K_VTEX ? d : 1, levels), i;
	Obj *o;
	if (!tex_bytes(kind, w, h, d, n, fmt)) {
		xrc_log("xrc: d3d9 create %s %ux%ux%u fmt %08x: not a size made (D3DERR_INVALIDCALL)\n", f->iface, w, h, d, fmt);
		return 0;
	}
	i = new_obj(kind, f);
	o = &OBJ(i);
	o->w = w; o->h = h; o->d = d; o->fmt = fmt; o->usage = usage; o->pool = pool;
	o->levels = n;
	if (tracing()) fprintf(stderr, "xrc: d3d9 create %s %ux%ux%u levels %u fmt %08x usage %x pool %u -> %08x\n", f->iface, w, h, d, o->levels, fmt, usage, pool, o->guest);
	return o->guest;
}
/* (Create*: the object out, or D3DERR_INVALIDCALL -- *out 0 -- for no out pointer or a size not made) */
#define CREATED(out_, g_, n_) do { u32 o_ = (out_), g__; if (!o_) RET(D3DERR_INVALIDCALL, n_); g__ = (g_); M32(o_) = g__; RET(g__ ? D3D_OK : D3DERR_INVALIDCALL, n_); } while (0)
static void v_CreateTexture(XCtx *c) {
#ifndef XRC_NO_TOOLS
	if (A(7) && xrc_tool_env("XRC_TRACE_CREATE")) { /* (tools: each texture made, its size, usage, format and caller) */
		u32 g = make_tex(K_TEX, &if_tex, A(1), A(2), 1, A(3), A(4), A(5), A(6));
		fprintf(stderr, "xrc: create: frame %llu texture %08x %ux%u levels %u usage %x fmt %u pool %u ra %08x\n", dev.frames, g, A(1), A(2), A(3), A(4), A(5), A(6), M32(c->esp));
		{ extern unsigned long long xrc_test_reset_frame; if (xrc_test_reset_frame && dev.frames == xrc_test_reset_frame && A(1) >= 1000) { unsigned k, n = 0; fprintf(stderr, "xrc: create:   stack:"); for (k = 0; k < 200 && n < 10; k++) { u32 v = M32(c->esp + 4 * k); if (v >= 0x00401000u && v < 0x02600000u) { fprintf(stderr, " +%x:%08x", 4 * k, v); n++; } } fprintf(stderr, "\n"); } }
		M32(A(7)) = g;
		RET(g ? D3D_OK : D3DERR_INVALIDCALL, 9);
	}
#endif
	CREATED(A(7), make_tex(K_TEX, &if_tex, A(1), A(2), 1, A(3), A(4), A(5), A(6)), 9);
}
static void v_CreateVolumeTexture(XCtx *c) { CREATED(A(8), make_tex(K_VTEX, &if_vtex, A(1), A(2), A(3), A(4), A(5), A(6), A(7)), 10); }
static void v_CreateCubeTexture(XCtx *c) { CREATED(A(6), make_tex(K_CUBE, &if_cube, A(1), A(1), 1, A(2), A(3), A(4), A(5)), 8); }
static void v_CreateVertexBuffer(XCtx *c) {
	u32 i;
	Obj *o;
	if (!A(5)) RET(D3DERR_INVALIDCALL, 7);
	if (A(1) > MAX_RES_BYTES) { M32(A(5)) = 0; RET(D3DERR_OUTOFVIDEOMEMORY, 7); }
	i = new_obj(K_VB, &if_vb);
	o = &OBJ(i);
	o->size = A(1); o->usage = A(2); o->fvf = A(3); o->pool = A(4); o->fmt = 100; /* D3DFMT_VERTEXDATA */
	M32(A(5)) = o->guest;
	RET(D3D_OK, 7);
}
static void v_CreateIndexBuffer(XCtx *c) {
	u32 i;
	Obj *o;
	if (!A(5)) RET(D3DERR_INVALIDCALL, 7);
	if (A(1) > MAX_RES_BYTES) { M32(A(5)) = 0; RET(D3DERR_OUTOFVIDEOMEMORY, 7); }
	i = new_obj(K_IB, &if_ib);
	o = &OBJ(i);
	o->size = A(1); o->usage = A(2); o->fmt = A(3); o->pool = A(4);
	M32(A(5)) = o->guest;
	RET(D3D_OK, 7);
}
/* (a surface of a size not made: 0, as make_tex) */
static u32 new_surface_ok(u32 w, u32 h, u32 fmt, u32 usage, u32 pool, u32 ms, u32 msq) {
	if (!tex_bytes(K_SURF, w, h, 1, 1, fmt)) { xrc_log("xrc: d3d9 create a %ux%u surface fmt %08x: not a size made (D3DERR_INVALIDCALL)\n", w, h, fmt); return 0; }
	return new_surface(w, h, fmt, usage, pool, ms, msq);
}
static void v_CreateRenderTarget(XCtx *c) { CREATED(A(7), new_surface_ok(A(1), A(2), A(3), 1, 0, A(4), A(5)), 9); }
static void v_CreateDepthStencilSurface(XCtx *c) { CREATED(A(7), new_surface_ok(A(1), A(2), A(3), 2, 0, A(4), A(5)), 9); }
static void v_CreateOffscreenPlainSurface(XCtx *c) { CREATED(A(5), new_surface_ok(A(1), A(2), A(3), 0, A(4), 0, 0), 7); }
static void v_SetRenderTarget(XCtx *c) {
	{ char b1[96]; (void)b1; TR("xrc: tr: f%llu SetRenderTarget %u %s\n", dev.frames, A(1), tr_obj(A(2), b1)); }
	if (A(1) >= 4) RET(D3DERR_INVALIDCALL, 3);
	bind(c, &dev.rt[A(1)], &dev.rto[A(1)], A(2)); /* (deferred, as the other binds: ~28 a frame, each a flush of the bind queue before) */
	if (A(1) == 0 && A(2)) {
		Obj *o = obj_of(A(2));
		if (o) {
			dev.vp[0] = dev.vp[1] = 0; dev.vp[2] = o->w; dev.vp[3] = o->h; dev.vp[4] = 0; dev.vp[5] = f32bits(1.0f);
			dev.scissor[0] = dev.scissor[1] = 0; dev.scissor[2] = o->w; dev.scissor[3] = o->h;
		}
	}
	RET(D3D_OK, 3);
}
static void v_GetRenderTarget(XCtx *c) {
	u32 s = A(1) < 4 ? dev.rt[A(1)] : 0;
	if (!s) { M32(A(2)) = 0; RET(0x8876087du /* D3DERR_NOTFOUND */, 3); }
	addref_g(c, s);
	M32(A(2)) = s;
	RET(D3D_OK, 3);
}
static void v_SetDepthStencilSurface(XCtx *c) {
	bind(c, &dev.ds, &dev.dso, A(1));
	RET(D3D_OK, 2);
}
static void v_GetDepthStencilSurface(XCtx *c) {
	if (!dev.ds) { M32(A(1)) = 0; RET(0x8876087du, 2); }
	addref_g(c, dev.ds);
	M32(A(1)) = dev.ds;
	RET(D3D_OK, 2);
}
/* ---- HD textures by content (XRC_HD_DIR/hd_textures/: the "HD Fonts and GUI" mod's folder, installed by the launcher
 * from the mod's archive). The mod is a version.dll that wraps the device; this does what it does, here:
 *   - a texture is looked up the first time it is bound (SetTexture), once, by its hash: FNV-1a 64 over level 0's rows
 *     (DXT: rows of 4x4 blocks), only a lockable one (not a D3DPOOL_DEFAULT one unless dynamic) of a format the mod
 *     knows -- the hash made when level 0 was filled (hdt_unlocked), else there;
 *   - hd_textures/hash_database.txt ("<16 hex digits> <name>" lines, # comments) names its replacement:
 *     hd_textures/<name>.dds (DXT1, DXT3, DXT5, A8R8G8B8, X8R8G8B8; its mip levels), made a texture of its own --
 *     one for every texture with that name, released with the last of them;
 *   - that is bound in its place (the draws sample it); GetTexture still returns the game's (hd_app below).
 * XRC_HD_LOG=1: every miss logged too (the mod's "miss" lines: for making database entries). */
typedef struct { unsigned long long h; char *name; int failed; } HdtEnt; /* (failed: its file not loaded once -- not read again) */
typedef struct { char *name; u32 g; u32 users; } HdtTex;
static HdtEnt *hdt_db;
static int hdt_n, hdt_state = -1, hdt_log, hdt_bind, hdt_dds_old; /* (-1: not looked for yet; 0: none; 1: on) */
static char hdt_root[1024];
static HdtTex *hdt_tex;
static int hdt_ntex, hdt_cap;
static u32 hd_app[32]; /* the game's texture of a stage whose HD replacement is in dev.tex (0: dev.tex is the game's) */
static int hdt_cmp(const void *a, const void *b) {
	unsigned long long x = ((const HdtEnt *)a)->h, y = ((const HdtEnt *)b)->h;
	return x < y ? -1 : x > y;
}
static void hdt_init(void) {
	const char *hd = xrc_getenv("XRC_HD_DIR");
	char path[1100], line[1024];
	FILE *f;
	int cap = 0;
	hdt_state = 0;
	hdt_log = xrc_getenv("XRC_HD_LOG") && *xrc_getenv("XRC_HD_LOG") == '1';
	hdt_bind = xrc_getenv("XRC_HD_HASH_BIND") && *xrc_getenv("XRC_HD_HASH_BIND") == '1';
	hdt_dds_old = xrc_getenv("XRC_HD_DDS_OLD") && *xrc_getenv("XRC_HD_DDS_OLD") == '1';
	if (!hd || !*hd) return;
	snprintf(hdt_root, sizeof hdt_root, "%s/hd_textures", hd);
	snprintf(path, sizeof path, "%s/hash_database.txt", hdt_root);
	if (!(f = fopen(path, "rb"))) return;
	while (fgets(line, sizeof line, f)) {
		char *p = line, *e;
		unsigned long long h;
		size_t l;
		while (*p == ' ' || *p == '\t') p++;
		if (*p == '#' || *p == '\r' || *p == '\n' || !*p) continue;
		h = strtoull(p, &e, 16);
		if (e == p) continue;
		while (*e == ' ' || *e == '\t') e++;
		l = strlen(e);
		while (l && (e[l - 1] == '\r' || e[l - 1] == '\n' || e[l - 1] == ' ' || e[l - 1] == '\t')) e[--l] = 0;
		if (!l) continue;
		if (hdt_n == cap) {
			HdtEnt *q = (HdtEnt *)realloc(hdt_db, (size_t)(cap ? cap * 2 : 1024) * sizeof *hdt_db);
			if (!q) break;
			hdt_db = q; cap = cap ? cap * 2 : 1024;
		}
		if (!(hdt_db[hdt_n].name = strdup(e))) break;
		hdt_db[hdt_n].h = h;
		hdt_db[hdt_n].failed = 0;
		hdt_n++;
	}
	fclose(f);
	if (!hdt_n) return;
	qsort(hdt_db, (size_t)hdt_n, sizeof *hdt_db, hdt_cmp);
	hdt_state = 1;
	xrc_log("xrc: hd textures: %d hashes (%s)\n", hdt_n, path);
}
/* the mod's row size of a level 0 (0: a format it does not hash) */
static u32 hdt_rowbytes(u32 f, u32 w) {
	if (f == FOURCC('D', 'X', 'T', '1')) return ((w + 3) >> 2) * 8;
	if (f >= FOURCC('D', 'X', 'T', '2') && f <= FOURCC('D', 'X', 'T', '5')) return ((w + 3) >> 2) * 16;
	switch (f) {
	case 0x14: return w * 3;
	case 0x15: case 0x16: case 0x1f: case 0x20: case 0x21: case 0x22: case 0x23: case 0x70: case 0x72: return w * 4;
	case 0x17: case 0x18: case 0x19: case 0x1a: case 0x1e: case 0x33: case 0x6f: return w * 2;
	case 0x1c: case 0x32: return w;
	case 0x24: case 0x71: case 0x73: return w * 8;
	case 0x74: return w * 16;
	}
	return 0;
}
/* a .dds made a managed texture (its guest object, 0 if unreadable or of a format not handled). 32-bit RGB: masks
 * R 0xff0000 G 0xff00 B 0xff (A8R8G8B8 / X8R8G8B8), or R and B the other way round (ABGR: swapped while copied);
 * dwMipMapCount only with DDSD_MIPMAPCOUNT (else one level), as D3DX9 reads a .dds. XRC_HD_DDS_OLD=1: as before
 * 2026-11-25 (the masks not looked at, dwMipMapCount always) */
/* a file's bytes (malloc'd; 0: none, or under min bytes) -- read without the GIL when it is held (megabytes from disk:
 * the other threads, the sound's mixer among them, run meanwhile; it is taken back at the head of its queue) */
static unsigned char *hdt_read(const char *path, long min, long *size) {
	FILE *f;
	long sz;
	unsigned char *b = 0;
	int gil = xrc_gil_held();
	if (gil) xrc_gil_release();
	if ((f = fopen(path, "rb")) != 0) {
		fseek(f, 0, SEEK_END); sz = ftell(f); fseek(f, 0, SEEK_SET);
		if (sz >= min && (b = (unsigned char *)malloc((size_t)sz)) != 0 && fread(b, 1, (size_t)sz, f) != (size_t)sz) { free(b); b = 0; }
		fclose(f);
		*size = sz;
	}
	if (gil) xrc_gil_acquire_front();
	return b;
}
/* The smaller levels of an HD texture that came with one (hd_mips.h; issue #103): made by a thread, handed over at a frame's end */
#if defined(XRC_VULKAN) && !defined(__EMSCRIPTEN__)
#define HDM_ON 1
#include "hd_mips.h"
typedef struct HdmJob { struct HdmJob *next; unsigned char *file, *out; u32 g, serial, w, h, fmt; int swap, n, lv; size_t off; } HdmJob;
static pthread_mutex_t hdm_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t hdm_cv = PTHREAD_COND_INITIALIZER;
static HdmJob *hdm_q, *hdm_done; /* (both under hdm_m) */
static int hdm_th, hdm_open; /* (the main thread's: the thread started; textures not finished yet) */
static void *hdm_thread(void *p) {
	(void)p;
	for (;;) {
		HdmJob *j, **e;
		pthread_mutex_lock(&hdm_m);
		while (!hdm_q) pthread_cond_wait(&hdm_cv, &hdm_m);
		j = hdm_q; hdm_q = j->next; j->next = 0;
		pthread_mutex_unlock(&hdm_m);
		hdm_make(j->file + 128, j->fmt, j->w, j->h, j->n, j->out);
		free(j->file); j->file = 0;
		if (j->swap) { size_t z = 0, k; int l; for (l = 1; l <= j->n; l++) z += hdm_size(j->fmt, j->w >> l, j->h >> l); for (k = 0; k + 4 <= z; k += 4) { unsigned char t = j->out[k]; j->out[k] = j->out[k + 2]; j->out[k + 2] = t; } }
		pthread_mutex_lock(&hdm_m);
		for (e = &hdm_done; *e; e = &(*e)->next) {}
		*e = j;
		pthread_mutex_unlock(&hdm_m);
	}
	return 0;
}
/* how many levels to make for a w x h file with one level (0: none) */
static int hdm_want(u32 w, u32 h) {
	static int on = -1;
	if (on < 0) { const char *e = xrc_getenv("XRC_HD_MIPS"); on = !e || *e != '0'; }
	return on && w >= 64 && h >= 64 ? hdm_levels(w, h) : 0;
}
/* the file's bytes b (malloc'd) go to the thread, which frees them; 0: not taken */
static int hdm_give(Obj *o, unsigned char *b, int swap, int n) {
	HdmJob *j = (HdmJob *)calloc(1, sizeof *j), **e;
	size_t z = 0;
	int l;
	for (l = 1; l <= n; l++) z += hdm_size(o->fmt, o->w >> l, o->h >> l);
	if (!j || !(j->out = (unsigned char *)malloc(z))) { free(j); return 0; }
	if (!hdm_th) { pthread_t t; if (pthread_create(&t, 0, hdm_thread, 0) != 0) { free(j->out); free(j); return 0; } pthread_detach(t); hdm_th = 1; }
	j->file = b; j->g = o->guest; j->serial = o->serial; j->w = o->w; j->h = o->h; j->fmt = o->fmt; j->swap = swap; j->n = n; j->lv = 1;
	hdm_open++;
	pthread_mutex_lock(&hdm_m);
	for (e = &hdm_q; *e; e = &(*e)->next) {}
	*e = j;
	pthread_cond_signal(&hdm_cv);
	pthread_mutex_unlock(&hdm_m);
	return 1;
}
/* each frame's end: one level of a finished texture put in its place (its upload: with the texture's next draw) */
static void hdm_frame(void) {
	HdmJob *j;
	Obj *o;
	u32 m;
	size_t z;
	if (!hdm_open) return;
	pthread_mutex_lock(&hdm_m);
	j = hdm_done;
	pthread_mutex_unlock(&hdm_m);
	if (!j) return;
	o = obj_of(j->g);
	z = hdm_size(j->fmt, j->w >> j->lv, j->h >> j->lv);
	if (o && o->kind == K_TEX && o->serial == j->serial && j->lv < (int)o->levels && z == level_size(o, (u32)j->lv)) { /* (else: released meanwhile) */
		if (!o->lvl[0][j->lv]) o->lvl[0][j->lv] = xrc_heap_alloc((u32)z, 1);
		if ((m = o->lvl[0][j->lv]) != 0) {
			memcpy(xrc_mem + m, j->out + j->off, z);
			if (d3_be) d3_be->locked(o, 0, (u32)j->lv, 0, 0);
			j->off += z;
			if (++j->lv <= j->n) return; /* (the next one: next frame) */
			o->hd_lv = 2;
		} /* (no room in the game's memory: level 0 alone, as before) */
	}
	pthread_mutex_lock(&hdm_m);
	hdm_done = j->next;
	pthread_mutex_unlock(&hdm_m);
	hdm_open--;
	free(j->out); free(j);
}
#endif
static u32 hdt_load_bytes(XCtx *c, unsigned char *b, long sz, const char *path, const char *name) { /* (b: malloc'd, freed here) */
	u32 w, h, mips, pff, cc, bits, rmask, gmask, bmask, amask, fmt, off = 128, l, g;
	int swap = 0, gen = 0; /* (gen: smaller levels to be made for it, hd_mips.h) */
	Obj *o;
#define DW(o_) ((u32)b[o_] | (u32)b[(o_) + 1] << 8 | (u32)b[(o_) + 2] << 16 | (u32)b[(o_) + 3] << 24)
	if (DW(0) != FOURCC('D', 'D', 'S', ' ') || DW(4) != 124) { free(b); return 0; }
	h = DW(12); w = DW(16); mips = (DW(8) & 0x20000u) || hdt_dds_old ? DW(28) : 1; /* (DDSD_MIPMAPCOUNT) */
	pff = DW(80); cc = DW(84); bits = DW(88); rmask = DW(92); gmask = DW(96); bmask = DW(100); amask = DW(104);
#undef DW
	if (hdt_dds_old) rmask = 0xff0000u, gmask = 0xff00u, bmask = 0xffu;
	if (pff & 4) fmt = (cc == FOURCC('D', 'X', 'T', '1') || cc == FOURCC('D', 'X', 'T', '3') || cc == FOURCC('D', 'X', 'T', '5')) ? cc : 0;
	else if ((pff & 0x40) && bits == 32 && gmask == 0xff00u && ((rmask == 0xff0000u && bmask == 0xffu) || (rmask == 0xffu && bmask == 0xff0000u))) {
		fmt = (pff & 1) && amask ? 0x15 : 0x16; /* A8R8G8B8 / X8R8G8B8 */
		swap = rmask == 0xffu;
	} else fmt = 0;
	if (!fmt || !w || !h || w > 16384 || h > 16384) { xrc_log("xrc: hd textures: %s: a format not handled\n", path); free(b); return 0; }
	if (!mips) mips = 1;
#ifdef HDM_ON
	gen = mips == 1 ? hdm_want(w, h) : 0;
#endif
	g = make_tex(K_TEX, &if_tex, w, h, 1, gen ? 1 + (u32)gen : mips, 0, fmt, 1 /* D3DPOOL_MANAGED */);
	if (!(o = obj_of(g))) { free(b); return 0; }
	for (l = 0; l < (gen ? 1 : o->levels); l++) {
		u32 n = level_size(o, l);
		unsigned char *d;
		if (off + n > (u32)sz) break;
		d = xrc_mem + level_mem(o, 0, l);
		memcpy(d, b + off, n);
		if (swap) { u32 k; for (k = 0; k + 4 <= n; k += 4) { unsigned char t = d[k]; d[k] = d[k + 2]; d[k + 2] = t; } } /* (R G B A -> B G R A) */
		if (d3_be) d3_be->locked(o, 0, l, 0, 0);
		off += n;
	}
	if (l < (gen ? 1 : o->levels)) { xrc_log("xrc: hd textures: %s: shorter than its levels\n", path); free(b); release_g(c, g); return 0; }
#ifdef HDM_ON
	if (gen) { o->hd_lv = 1; if (hdm_give(o, b, swap, gen)) b = 0; }
#endif
	free(b);
	xrc_log("xrc: hd textures: loaded %s (%ux%u, %u levels)\n", name, w, h, o->levels);
	return g;
}
static u32 hdt_load_file(XCtx *c, const char *path, const char *name) {
	long sz = 0;
	unsigned char *b = hdt_read(path, 128, &sz);
	if (!b) { if (hdt_log) xrc_log("xrc: hd textures: no %s\n", path); return 0; }
	return hdt_load_bytes(c, b, sz, path, name);
}
static u32 hdt_load(XCtx *c, const char *name) {
	char path[2200];
	snprintf(path, sizeof path, "%s/%s.dds", hdt_root, name);
	return hdt_load_file(c, path, name);
}
/* the bytes of level 0 the mod hashes (0: a texture it does not hash -- not a lockable 2D one of a format it knows;
 * its rows as long as the pitch: contiguous) */
static size_t hdt_bytes(Obj *o) {
	u32 rb;
	if (o->kind != K_TEX || !o->lvl[0][0] || (o->pool == 0 && !(o->usage & 0x200))) return 0;
	rb = hdt_rowbytes(o->fmt, o->w);
	if (!rb || rb != pitch_of(o->fmt, o->w)) return 0;
	return (size_t)rows_of(o->fmt, o->h) * rb;
}
/* FNV-1a 64: the mod's (its database's hashes) */
static unsigned long long hdt_fnv(const unsigned char *p, size_t n) {
	unsigned long long hv = 0xcbf29ce484222325ull;
	size_t a;
	for (a = 0; a < n; a++) { hv ^= p[a]; hv *= 0x100000001b3ull; }
	return hv;
}
/* Level 0 hashed when it is filled, by the thread that fills it (a loader's mostly), not at the first SetTexture on
 * the main thread (FNV-1a, a byte at a time: ~1 GB/s -- 4 ms there for a 2048 x 2048 DXT5, 16 for an A8R8G8B8; a hitch
 * when a scene's textures are first drawn). A texture not looked up yet counts the
 * changes of its level 0 (hd_gen): a lock that may write it (hdt_lock), an UpdateSurface / UpdateTexture /
 * GetRenderTargetData into it (hdt_changed); each one makes the hash kept no longer its own (hd_hok 0). The unlock of a
 * lock of the whole level hashes it (hdt_unlocked); a lock of a part does not (a glyph cache's updates: the level hashed
 * at each), nor any other change: those are hashed at the first SetTexture, as before.
 * A large level is hashed without the GIL. Its bytes do not change meanwhile: the game writes them only inside a lock
 * (D3D9's rule: the pointer LockRect gave is not to be used after UnlockRect), and every other writer here -- a lock,
 * the updates above, the texture released and its memory used again (not while its UnlockRect runs: the caller holds a
 * reference) -- needs the GIL and is seen afterwards (hd_gen, the serial): the hash is kept only when none happened
 * while it was made. Freed, the memory would still read (a big heap block is given back XRC_HOST_DISCARD: no fault).
 * Textures never bound are hashed too (system-memory ones UpdateTexture copies from): off the main thread mostly,
 * and only while hd_checked is 0 -- once looked up, a texture's locks hash nothing. Only with the HD textures on (hdt_state 1:
 * XRC_HD_DIR and its hash_database.txt; the launcher writes XRC_HD_DIR when its HD Textures switch is on).
 * XRC_HD_HASH_BIND=1: each hashed at its first SetTexture, as before 2026-11-25 */
static void hdt_lock(Obj *t, u32 rect) {
	int whole = !rect || (M32(rect) == 0 && M32(rect + 4) == 0 && M32(rect + 8) == t->w && M32(rect + 12) == t->h);
	t->hd_gen++;
	t->hd_hok = 0;
	t->hd_lk = whole ? 1 : 2;
}
static void hdt_changed(Obj *o) { /* (o: a texture, or a surface -- of a texture's level 0: that texture) */
	if (o->parent && (o->level || o->face || !(o = obj_of(o->parent)))) return;
	if (o->kind == K_TEX) { o->hd_gen++; o->hd_hok = 0; }
}
static void hdt_unlocked(Obj *t) {
	int lk = t->hd_lk;
	u32 mem, gen, serial;
	size_t n;
	unsigned long long hv;
	t->hd_lk = 0;
	if (lk != 1 || t->hd_checked) return;
	if (hdt_state < 0) hdt_init();
	if (hdt_state <= 0 || hdt_bind || !(n = hdt_bytes(t))) return;
	mem = t->lvl[0][0]; gen = t->hd_gen; serial = t->serial;
	if (n >= 0x10000u && xrc_gil_held()) { /* (64 KB and more: as ReadFile's reads -- the GIL taken back at the head of its queue) */
		xrc_gil_release();
		hv = hdt_fnv(xrc_mem + mem, n);
		xrc_gil_acquire_front();
		if (t->kind != K_TEX || t->serial != serial || t->hd_gen != gen || t->hd_checked) return; /* (changed meanwhile) */
	} else
		hv = hdt_fnv(xrc_mem + mem, n);
	t->hd_hash = hv;
	t->hd_hok = 1;
}
/* a texture's replacement (0: none): looked up at its first SetTexture */
static u32 hdt_check(XCtx *c, Obj *o) {
	u32 lo, hi;
	size_t n;
	unsigned long long hv;
	const char *name;
	int k;
	o->hd_checked = 1;
	if (!(n = hdt_bytes(o))) return 0;
	hv = o->hd_hok ? o->hd_hash : hdt_fnv(xrc_mem + o->lvl[0][0], n);
	for (lo = 0, hi = (u32)hdt_n; lo < hi;) { u32 m = (lo + hi) / 2; if (hdt_db[m].h < hv) lo = m + 1; else hi = m; }
	if (lo == (u32)hdt_n || hdt_db[lo].h != hv) {
		if (hdt_log) xrc_log("xrc: hd textures: miss %016llx %ux%u fmt %x\n", hv, o->w, o->h, o->fmt);
		return 0;
	}
	name = hdt_db[lo].name;
	for (k = 0; k < hdt_ntex; k++) if (hdt_tex[k].g && !strcmp(hdt_tex[k].name, name)) { hdt_tex[k].users++; return hdt_tex[k].g; }
	if (hdt_db[lo].failed) return 0;
	{
		u32 serial = o->serial, g = hdt_load(c, name); /* (the GIL let go while its file is read: o and the list looked at again) */
		if (!g) { hdt_db[lo].failed = 1; return 0; }
		if (o->kind != K_TEX || o->serial != serial) { release_g(c, g); return 0; } /* (released meanwhile) */
		for (k = 0; k < hdt_ntex; k++) if (hdt_tex[k].g && !strcmp(hdt_tex[k].name, name)) { release_g(c, g); hdt_tex[k].users++; return hdt_tex[k].g; } /* (loaded meanwhile) */
		for (k = 0; k < hdt_ntex && hdt_tex[k].g; k++) {}
		if (k == hdt_ntex) {
			if (hdt_ntex == hdt_cap) {
				HdtTex *q = (HdtTex *)realloc(hdt_tex, (size_t)(hdt_cap ? hdt_cap * 2 : 64) * sizeof *hdt_tex);
				if (!q) { release_g(c, g); return 0; }
				hdt_tex = q; hdt_cap = hdt_cap ? hdt_cap * 2 : 64;
			}
			hdt_ntex++;
		}
		hdt_tex[k].name = (char *)name; hdt_tex[k].g = g; hdt_tex[k].users = 1;
		return g;
	}
}
/* a texture with a replacement released: the replacement's user gone (released with its last) */
static void hdt_drop(XCtx *c, u32 hd) {
	int k;
	for (k = 0; k < hdt_ntex; k++)
		if (hdt_tex[k].g == hd) {
			if (--hdt_tex[k].users == 0) { hdt_tex[k].g = 0; release_g(c, hd); }
			return;
		}
}
/* ---- Better Button Icons and Force Console Buttons (one block, the same in WhiteRecomp, AlbaRecomp and WeissRecomp) ----
 * The controller prompts are one texture of system.win32's, "button_set01": XIII and XIII-2 256 x 128 A8R8G8B8 (the same
 * picture), LR 128 x 128; XIII-2's Cinematic Action prompts are another, cinema_parts02. Each game's "Console Button
 * Prompts" mod changes only those: the launcher cuts them out of the player's copy (launcher/buttons.odin) as
 * button_ps.dds and button_xb.dds (XIII-2: cinema_ps / cinema_xb too) and gives the folder, XRC_BUTTON_ICONS (phones: in
 * the app -- button_icons/ among Android's assets, xrc_ios.c's folder in the .app).
 *   - a texture of that size and format that held exactly the original pictures once (its level 0's FNV-1a 64: bbi_set;
 *     looked at before and after each write of it) is marked for good (bb_match), and its pixels kept: bound as the
 *     PlayStation or the Xbox one, whatever the game wrote in it since;
 *   - keyboard keys: each game writes them over the same texture, by its own option --
 *     XIII: "On-Screen Button Explanations", bit 13 (1 Keyboard Type) of [[0282b148] + 0x2c] (read by 00b4ba00); 008fd340
 *     sees it change and draws the keyboard settings' keys in (008fd5f0) or copies the pictures back (008fd520);
 *     XIII-2: bit 17 of [[05151c04] + 0x2c] (getter 00954830), 007a19b0 (keys 007a1440, back 007a1630);
 *     LR: ovr_weiss.c lr_prompts, told by XRC_PROMPTS (its Auto: the device used last; XRC_FORCE_BUTTONS=game: the saved option left alone; flag 0x1a, bit 26 of [[050f69b0] + 0x2c]).
 *     XIII and XIII-2 copy the pictures back from a texture of their own made at the start: started with the keyboard's keys
 *     it holds those, and the way back brings keys. The kept pixels are bound instead then (bbi_tex[][0]).
 * XRC_FORCE_BUTTONS (the launcher's Force Console Buttons, the in-game menu's BUTTON PROMPTS; live): keyboard, generic
 * (the game's own controller pictures), ps, xb (without the imported icons: generic), auto or unset: with the icons and
 * the launcher's Button Icons switch on (XRC_BUTTON_ICONS_AUTO not 0) by the controller plugged in (xrc_pad_kind) -- none:
 * the keyboard's keys, PlayStation: its buttons, any other: Xbox's; else the game's own option, untouched (put back as it
 * was before the first change made here). Phones (BBI_MOBILE): never the keyboard's keys -- unset and keyboard are
 * generic; auto: by the controller, none generic.
 * XRC_BUTTON_ICONS_KIND=ps|xb|none|cycle (tools): a controller kind made up (cycle: changing every 300 frames). */
#if defined(__ANDROID__) || defined(XRC_IOS) || defined(XRC_BTN_MOBILE) /* (XRC_BTN_MOBILE: the phones' rules in a computer's build, for tests) */
#define BBI_MOBILE 1
#else
#define BBI_MOBILE 0
#endif
/* (sig: the FNV-1a of 1 KB from the middle, looked at first: a texture that is not the one costs a microsecond, not the
 * whole level's hash) */
static const struct { u32 w, h, fmt, bytes; unsigned long long hash, sig; const char *ps, *xb, *what; } bbi_set[] = {
#ifdef XRC_GAME_LR
	{128, 128, 0x15, 128u * 128u * 4u, 0x6552362debb3b84bull, 0xaf117c780b603fa2ull, "button_ps", "button_xb", "controller pictures"},
#else
	{256, 128, 0x15, 256u * 128u * 4u, 0x46d02befe4d6d946ull, 0x47630e67fec1b5d1ull, "button_ps", "button_xb", "controller pictures"},
#endif
#if defined(XRC_GAME_XIII2) && XRC_GAME_XIII2
	{256, 256, FOURCC('D', 'X', 'T', '5'), 256u * 256u, 0xb3e3a225bb442ff6ull, 0x9c38d08d12d9f852ull, "cinema_ps", "cinema_xb", "Cinematic Action prompts"},
#endif
};
#define NBBI ((int)(sizeof bbi_set / sizeof bbi_set[0]))
static int bbi_state = -1;  /* -1 the settings not read yet */
static int bbi_force;       /* 0 by the controllers (or the game's option), 1 keyboard, 2 generic, 3 PlayStation, 4 Xbox */
static int bbi_have;        /* the imported icons are there */
static int bbi_auto;        /* ... and used in Auto */
static int bbi_kind;        /* bound now: 0 the game's own, 1 Xbox, 2 PlayStation */
static int bbi_ctrl = -1;   /* the prompts asked for now: 1 a controller's, 0 the keyboard's; -1 the game's own option, never touched here */
static char bbi_dir[1024];
static u32 bbi_tex[NBBI][3]; /* [set][0] the kept originals, [1] Xbox, [2] PlayStation (0: not made yet); bbi_bad: unreadable, not tried again */
static int bbi_bad[NBBI][3];
static unsigned char *bbi_px[NBBI]; /* the original level 0's bytes */
static int bbi_log_fix = 1;
extern int xrc_pad_kind(void);
#ifdef __ANDROID__
extern void *xrc_android_asset(const char *name, size_t *n); /* (xrc_android.c) */
#endif
static int bbi_there(const char *nm) { /* (an icon file: in the folder, or in the app) */
	char p[1200];
	FILE *f;
	if (bbi_dir[0]) {
		snprintf(p, sizeof p, "%s/%s.dds", bbi_dir, nm);
		if ((f = fopen(p, "rb"))) { fclose(f); return 1; }
	}
#ifdef __ANDROID__
	snprintf(p, sizeof p, "button_icons/%s.dds", nm);
	if (xrc_android_asset(p, 0)) return 1;
#endif
	return 0;
}
static u32 bbi_load(XCtx *c, const char *nm) {
	char p[1200];
	u32 g = 0;
	if (bbi_dir[0]) { snprintf(p, sizeof p, "%s/%s.dds", bbi_dir, nm); g = hdt_load_file(c, p, nm); }
#ifdef __ANDROID__
	if (!g) {
		size_t n = 0;
		unsigned char *b;
		snprintf(p, sizeof p, "button_icons/%s.dds", nm);
		if ((b = (unsigned char *)xrc_android_asset(p, &n)) != 0) { if (n >= 128) g = hdt_load_bytes(c, b, (long)n, p, nm); else free(b); }
	}
#endif
	if (!g) xrc_log("xrc: button icons: %s not loaded\n", nm);
	return g;
}
/* the settings: at the start, and again after each change of the environment (the in-game menu) */
static void bbi_init(void) {
	const char *d = xrc_getenv("XRC_BUTTON_ICONS"), *f = xrc_getenv("XRC_FORCE_BUTTONS"), *a = xrc_getenv("XRC_BUTTON_ICONS_AUTO");
	static const char *const names[] = {"auto", "keyboard", "generic", "ps", "xb"};
	static const char *const what[] = {"by the controllers", "the keyboard's keys", "the game's own controller pictures", "PlayStation buttons", "Xbox 360 buttons"};
	int k, first = bbi_state < 0, was = bbi_force, had = bbi_have;
	bbi_force = BBI_MOBILE && (!f || !*f) ? 2 : 0;
	if (f) for (k = 1; k < 5; k++) if (!strcmp(f, names[k]) || (f[0] - '0' == k && !f[1])) bbi_force = k;
	if (BBI_MOBILE && bbi_force == 1) bbi_force = 2; /* (no keyboard there: a setting carried over) */
	if (!d) d = "";
	if (first || strcmp(d, bbi_dir)) {
		snprintf(bbi_dir, sizeof bbi_dir, "%s", d);
		bbi_have = bbi_there(bbi_set[0].ps) && bbi_there(bbi_set[0].xb);
		for (k = 0; k < NBBI; k++) bbi_bad[k][1] = bbi_bad[k][2] = !bbi_have; /* (none imported: the game's own controller pictures) */
	}
	bbi_auto = bbi_have && !(a && a[0] == '0');
	bbi_state = 1;
	if (bbi_have != had) xrc_log("xrc: button icons: imported ones %s\n", bbi_have ? "found" : "not found");
	if (bbi_force != was) xrc_log("xrc: button icons: %s\n", what[bbi_force]);
}
int xrc_bbi_have(void) { return bbi_have; } /* (xrc_menu.c: PlayStation / Xbox offered) */
static int bbi_which(const Obj *t) { /* (the index + 1 of the set t has the shape of; 0 none) */
	int i;
	if (t->kind != K_TEX || !t->lvl[0][0]) return 0;
	for (i = 0; i < NBBI; i++) if (t->w == bbi_set[i].w && t->h == bbi_set[i].h && t->fmt == bbi_set[i].fmt) return i + 1;
	return 0;
}
/* what t's level 0 holds, once after each write: the original pictures (bb_orig; the first time: marked, the pixels
 * kept), or something else */
static void bb_look(Obj *t) {
	const unsigned char *p;
	int w, orig;
	if (t->bb_seen == t->bb_gen + 1 || !(w = bbi_which(t))) return;
	t->bb_seen = t->bb_gen + 1;
	p = xrc_mem + t->lvl[0][0];
	orig = hdt_fnv(p + bbi_set[w - 1].bytes / 2, 1024) == bbi_set[w - 1].sig && hdt_fnv(p, bbi_set[w - 1].bytes) == bbi_set[w - 1].hash;
#ifndef XRC_NO_TOOLS
	if (t->bb_match && xrc_tool_env("XRC_BUTTON_ICONS_HASHLOG")) xrc_log("xrc: button icons: %08x gen %u holds %016llx (f%llu)\n", t->guest, t->bb_gen, hdt_fnv(p, bbi_set[w - 1].bytes), dev.frames);
#endif
	t->bb_orig = (unsigned char)orig;
	if (!orig || t->bb_match) return;
	t->bb_match = (unsigned char)w;
	if (!bbi_px[w - 1] && (bbi_px[w - 1] = (unsigned char *)malloc(bbi_set[w - 1].bytes)) != 0) memcpy(bbi_px[w - 1], p, bbi_set[w - 1].bytes);
	xrc_log("xrc: button icons: the %s (texture %08x)\n", bbi_set[w - 1].what, t->guest);
}
/* level 0 of a texture (or of a texture's surface: its texture) written: before (pre 1: a lock that may write -- what it
 * held is looked at first) or after (an unlock, an update) */
static void bb_touch(Obj *o, int pre) {
	if (o && o->parent && !(o = obj_of(o->parent))) return;
	if (!o || o->kind != K_TEX) return;
	if (pre) bb_look(o);
	o->bb_gen++;
	if (!pre) bb_look(o);
}
#ifndef XRC_GAME_LR
/* XIII, XIII-2: the option's bit as asked for (want 1 a controller's prompts, 0 the keyboard's; -1: back to the player's
 * own), and the prompts on screen to match: the game's function writes the texture over when flag (1: the keyboard's keys
 * are in it) differs. The game calls it itself only at some moments (starting, its Settings): a change mid-game would show
 * the old ones. Once the GUI is up (the pointers it reads), at most every 30 frames. 1: nothing more to do */
static int bbi_option(XCtx *c, int want) {
#if defined(XRC_GAME_XIII2) && XRC_GAME_XIII2
	/* (007a19b0 does nothing when -PadOnlyMode cleared [[[0252a164]+4]+0xe6]; 007a1440 / 007a1630 read [[0514e2b0]+4] unchecked) */
	enum { CFG = 0x05151c04, BIT = 17, FLAG = 0x0514e2b8, GUI = 0x0252a164, FN = 0x007a19b0 };
#else
	enum { CFG = 0x0282b148, BIT = 13, FLAG = 0x02826bf4, GUI = 0x02811220, FN = 0x008fd340 };
#endif
	static unsigned long long next_fix;
	static int own = -1, set; /* (the player's own bit: before the first change here, or put in by the game since -- its save loaded, its Settings) */
	u32 cfg = M32(CFG), v, nv, g, keys, was, a0 = 0;
	if (!cfg || !guest_span(cfg + 0x2c, 4)) return 0;
	v = M32(cfg + 0x2c);
	if (own >= 0 && (int)(v >> BIT & 1u) != set) own = (int)(v >> BIT & 1u);
	if (want < 0) { nv = own < 0 ? v : (v & ~(1u << BIT)) | (u32)own << BIT; }
	else {
		if (own < 0) own = (int)(v >> BIT & 1u);
		nv = want ? v & ~(1u << BIT) : v | (1u << BIT);
	}
	if (nv != v) M32(cfg + 0x2c) = nv;
	keys = nv >> BIT & 1u;
	set = (int)keys;
	was = M32(FLAG);
	if (was == keys) { bbi_log_fix = 1; if (want < 0) own = -1; return 1; }
	if (dev.frames < next_fix || !(g = M32(GUI)) || !guest_span(g + 4, 4) || !(g = M32(g + 4)) || !guest_span(g + 0xe6, 1) || !M8(g + 0xe6)) return 0;
#if defined(XRC_GAME_XIII2) && XRC_GAME_XIII2
	if (!(g = M32(0x0514e2b0u)) || !guest_span(g + 4, 4) || !M32(g + 4)) return 0;
#else
	if (!M32(0x02826be8u)) return 0;
#endif
	next_fix = dev.frames + 30;
	xrc_call_guest(c, FN, 1, &a0);
	if (bbi_log_fix) xrc_log("xrc: button icons: prompts rewritten for %s (%u -> %u)\n", keys ? "the keyboard" : "a controller", was, M32(FLAG)); /* (once, while it does not take) */
	bbi_log_fix = M32(FLAG) != was;
	return 0;
}
#endif
#ifdef XRC_GAME_LR
/* LIGHTNING RETURNS: keycaps or controller buttons are two layouts of the prompts' text (flag bit 26 of [[050f69b0] + 0x2c],
 * changed by ovr_weiss.c lr_prompts as XRC_PROMPTS says), and a text already on the screen keeps the layout it was made
 * with: the battle's own prompts turned into pieces of buttons after a change during it (2026-12-23). So the change waits
 * until no prompt has been drawn for a moment -- the battle over, the menu closed; PlayStation / Xbox / generic, one
 * layout, change at once. Drawn: the texture of the prompts ([[050f19f4] + 0x39c], keycaps or buttons) is bound. */
static u32 lr_ptex;                   /* (that texture: the guest's IDirect3DTexture9) */
static unsigned long long lr_pframe;  /* (the frame a prompt was drawn in) */
static u32 lr_find_tex(u32 p) { /* (its entry in the texture list: + 0x38 the resource, whose + 0x28 is the D3D texture) */
	Obj *o;
	if (p < 0x10000u || !guest_span(p, 0x3c) || (p = M32(p + 0x38)) < 0x10000u || !guest_span(p, 0x2c) || (p = M32(p + 0x28)) < 0x10000u || !guest_span(p, 12)) return 0;
	return (o = obj_of(p)) != 0 && o->kind == K_TEX ? p : 0;
}
static void lr_layout(void) {
	extern volatile int xrc_input_device;
	static char base[24];
	static u32 t_was;
	static int first = 1, held;
	const char *p = xrc_getenv("XRC_PROMPTS"), *f = xrc_getenv("XRC_FORCE_BUTTONS"), *w;
	u32 g = M32(0x050f19f4u), db = M32(0x050f69b0u), t;
	int cur = db && guest_span(db + 0x2c, 4) ? (int)(M32(db + 0x2c) >> 26 & 1u) : -1;
	if (first) { first = 0; snprintf(base, sizeof base, "%s", p && *p ? p : "auto"); }
	t = g && guest_span(g + 0x39c, 4) ? M32(g + 0x39c) : 0;
	if (t != t_was || (t && !lr_ptex && !(dev.frames & 63))) { t_was = t; lr_ptex = lr_find_tex(t); }
	w = bbi_force == 1 ? "keyboard" : bbi_force || BBI_MOBILE ? "controller" : f && !strcmp(f, "game") ? "game" : f && *f ? "auto" : base;
	if (!strcmp(w, "auto")) w = xrc_input_device == 1 ? "keyboard" : xrc_input_device == 2 ? "controller" : p && *p && strcmp(p, "auto") && strcmp(p, "game") ? p : "auto";
	if (cur >= 0 && (!strcmp(w, "keyboard") || !strcmp(w, "controller")) && (w[0] == 'k') != cur && lr_pframe && dev.frames - lr_pframe < 15) {
		if (!held) { held = 1; xrc_log("xrc: button icons: %s when the prompts on the screen are gone\n", w[0] == 'k' ? "the keyboard's keys" : "the controller's buttons"); }
		w = cur ? "keyboard" : "controller";
	} else held = 0;
	if (strcmp(p ? p : "", w)) xrc_setenv("XRC_PROMPTS", w, 1);
}
#endif
/* once a frame, on the game's main thread: the pictures to bind, and the game's option to match */
void xrc_bbi_frame(XCtx *c) {
	static unsigned env;
	static int was = -1, back; /* (back: Auto again after a change made here -- the player's option being put back) */
	int k, ctrl, kind;
	if (bbi_state < 0 || XRC_ENV_CHANGED(env)) bbi_init();
#ifdef XRC_GAME_LR
	lr_layout();
#endif
	if (!bbi_force && !bbi_auto && !BBI_MOBILE) { /* (the game's own option) */
		bbi_kind = 0;
#ifndef XRC_GAME_LR
		if (bbi_ctrl >= 0) back = 1;
		if (back) {
			if (bbi_option(c, -1)) back = 0;
			bbi_ctrl = -1;
		}
#else
		(void)back;
		bbi_ctrl = -1;
#endif
		if (was != -1) xrc_log("xrc: button icons: as the game's own setting says\n");
		was = -1;
		return;
	}
	back = 0;
	k = xrc_pad_kind();
#ifndef XRC_NO_TOOLS
	{ const char *f = xrc_tool_env("XRC_BUTTON_ICONS_KIND"); if (f) k = !strcmp(f, "ps") ? 2 : !strcmp(f, "xb") ? 1 : !strcmp(f, "cycle") ? (int)((dev.frames / 300) % 3) : !strcmp(f, "cycle1") ? (int)((dev.frames / 300 + 1) % 3) : 0; } /* (cycle: none, Xbox, PlayStation, 300 frames each -- the switch while running) */
#endif
	ctrl = bbi_force == 1 ? 0 : bbi_force >= 2 || BBI_MOBILE ? 1 : k != 0;
	kind = bbi_force == 1 || bbi_force == 2 ? 0 : bbi_force == 3 ? 2 : bbi_force == 4 ? 1 : k;
	if (!bbi_have) kind = 0;
#ifdef XRC_GAME_LR
	{ /* (what lr_prompts put on the screen: in Auto by the device used last) */
		u32 db = M32(0x050f69b0u);
		if (db && guest_span(db + 0x2c, 4)) ctrl = !(M32(db + 0x2c) >> 26 & 1u);
	}
#endif
	bbi_kind = ctrl ? kind : 0;
	bbi_ctrl = ctrl;
	if (bbi_kind * 2 + ctrl != was) xrc_log("xrc: button icons: %s\n", bbi_kind == 2 ? "PlayStation buttons" : bbi_kind == 1 ? "Xbox 360 buttons" : ctrl ? "the game's own controller pictures" : "keyboard keys");
	was = bbi_kind * 2 + ctrl;
#ifndef XRC_GAME_LR
	bbi_option(c, ctrl);
#endif
}
/* the game's own option (Auto without imported icons) shows a controller's prompts: 1. Its texture may hold keyboard keys all
 * the same: started with the keyboard's, or with a save not yet loaded, the copy the game goes back to has keys in it, and
 * a controller's prompt was drawn from an empty part of them (White issue #100). The kept pictures are bound then */
static int bbi_game_ctrl(void) {
#ifdef XRC_GAME_LR
	return 0; /* (two layouts, not one texture written over: lr_prompts) */
#else
#if defined(XRC_GAME_XIII2) && XRC_GAME_XIII2
	enum { CFG = 0x05151c04, BIT = 17, FLAG = 0x0514e2b8 };
#else
	enum { CFG = 0x0282b148, BIT = 13, FLAG = 0x02826bf4 };
#endif
	u32 cfg = M32(CFG);
#ifndef XRC_NO_TOOLS
	{ static int off = -1; if (off < 0) off = xrc_tool_env("XRC_TEST_NO100") != 0; if (off) return 0; }
#endif
	return cfg && guest_span(cfg + 0x2c, 4) && !(M32(cfg + 0x2c) >> BIT & 1u) && !M32(FLAG);
#endif
}
/* the texture to bind in t's place: 0 none -- t itself, or its HD copy; t's own guest object: t itself, not its HD copy
 * (keyboard keys in it: the HD copy would show the controller pictures) */
static u32 bbi_for(XCtx *c, Obj *t) {
	int w, kind = bbi_kind;
	u32 g;
#ifdef XRC_GAME_LR
	if (t->guest == lr_ptex || t->bb_match) lr_pframe = dev.frames;
#endif
	if (!bbi_which(t)) return 0;
	bb_look(t);
	if (!t->bb_match) return 0;
	w = t->bb_match - 1;
	if (bbi_ctrl != 1 && !(bbi_ctrl < 0 && !t->bb_orig && bbi_game_ctrl())) return t->bb_orig ? 0 : t->guest;
	if (kind) {
		if (!bbi_tex[w][kind] && !bbi_bad[w][kind]) {
			g = bbi_load(c, kind == 2 ? bbi_set[w].ps : bbi_set[w].xb); /* (the GIL let go meanwhile: another thread may have loaded it) */
			if (bbi_tex[w][kind]) { if (g) release_g(c, g); }
			else if (!(bbi_tex[w][kind] = g)) bbi_bad[w][kind] = 1;
		}
		if (bbi_tex[w][kind]) return bbi_tex[w][kind];
	}
	if (t->bb_orig || t->hd || !bbi_px[w]) return 0;
	if (!bbi_tex[w][0] && !bbi_bad[w][0]) { /* (keys in it: the pictures it had) */
		Obj *o;
		bbi_bad[w][0] = 1;
		g = make_tex(K_TEX, &if_tex, t->w, t->h, 1, 1, 0, t->fmt, 1 /* D3DPOOL_MANAGED */);
		if ((o = obj_of(g)) != 0) {
			memcpy(xrc_mem + level_mem(o, 0, 0), bbi_px[w], bbi_set[w].bytes);
			if (d3_be) d3_be->locked(o, 0, 0, 0, 0);
			bbi_tex[w][0] = g;
			xrc_log("xrc: button icons: the %s: the kept copy (the keyboard's keys are in the game's)\n", bbi_set[w].what);
		}
	}
	return bbi_tex[w][0];
}
static void v_SetTexture(XCtx *c) {
	u32 s = A(1);
	if (s >= 257 && s <= 260) s = 16 + (s - 257); /* D3DVERTEXTEXTURESAMPLER0.. */
	if (s >= 32) RET(D3DERR_INVALIDCALL, 3);
	{ /* (button icons: before the HD textures) */
		Obj *t = obj_of(A(2));
		u32 r = t ? bbi_for(c, t) : 0;
		if (r) { bind(c, &hd_app[s], 0, r == A(2) ? 0 : A(2)); bind(c, &dev.tex[s], &dev.texo[s], r); RET(D3D_OK, 3); }
		if (hd_app[s]) bind(c, &hd_app[s], 0, 0);
	}
	if (hdt_state < 0) hdt_init();
	if (hdt_state > 0) { /* (HD textures: the replacement bound, the game's kept for GetTexture) */
		Obj *t = obj_of(A(2));
		if (t && !t->hd_checked) t->hd = hdt_check(c, t);
		if (t && t->hd) { bind(c, &hd_app[s], 0, A(2)); bind(c, &dev.tex[s], &dev.texo[s], t->hd); RET(D3D_OK, 3); }
		bind(c, &hd_app[s], 0, 0);
	}
	bind(c, &dev.tex[s], &dev.texo[s], A(2));
	RET(D3D_OK, 3);
}
static void v_GetTexture(XCtx *c) {
	u32 s = A(1);
	if (s >= 257 && s <= 260) s = 16 + (s - 257);
	if (s >= 32) RET(D3DERR_INVALIDCALL, 3);
	{
		u32 g = hd_app[s] ? hd_app[s] : dev.tex[s]; /* (the game's, not its HD replacement) */
		if (g) addref_g(c, g);
		M32(A(2)) = g;
	}
	RET(D3D_OK, 3);
}
static void v_SetStreamSource(XCtx *c) {
	if (A(1) >= 16) RET(D3DERR_INVALIDCALL, 5);
	bind(c, &dev.stream[A(1)][0], &dev.vbo[A(1)], A(2));
	dev.stream[A(1)][1] = A(3); dev.stream[A(1)][2] = A(4);
	RET(D3D_OK, 5);
}
static void v_GetStreamSource(XCtx *c) {
	if (A(1) >= 16) RET(D3DERR_INVALIDCALL, 5);
	if (dev.stream[A(1)][0]) addref_g(c, dev.stream[A(1)][0]);
	M32(A(2)) = dev.stream[A(1)][0]; M32(A(3)) = dev.stream[A(1)][1]; M32(A(4)) = dev.stream[A(1)][2];
	RET(D3D_OK, 5);
}
static void v_SetStreamSourceFreq(XCtx *c) { if (A(1) < 16) dev.freq[A(1)] = A(2); RET(D3D_OK, 3); }
static void v_GetStreamSourceFreq(XCtx *c) { M32(A(2)) = A(1) < 16 ? dev.freq[A(1)] : 1; RET(D3D_OK, 3); }
#ifndef XRC_NO_TOOLS
/* (the trace: a shader by its bytecode's hash -- the same pass in two runs; a draw's targets, textures, states and,
 * for an UP draw, its first vertices' x y) */
static u32 tr_ra; /* (the UP draw's caller, for the trace) */
static u32 tr_sh(u32 g) {
	static u32 ck[4096], cm[4096], cv[4096];
	Obj *o = g ? obj_of(g) : 0;
	u32 h = 2166136261u, k, i;
	if (!o || !o->mem) return 0;
	i = (g * 2654435761u) >> 20;
	if (ck[i] == g && cm[i] == o->mem) return cv[i];
	for (k = 0; k < o->size && k < 8192; k++) h = (h ^ xrc_mem[o->mem + k]) * 16777619u;
	ck[i] = g; cm[i] = o->mem; cv[i] = h;
	{ /* XRC_TRACE_SHDUMP=dir (tools): each shader's bytecode, as dir/sh_<hash>.bin */
		static const char *dd = (const char *)1;
		if (dd == (const char *)1) dd = xrc_tool_env("XRC_TRACE_SHDUMP");
		if (dd) { char fn[1024]; FILE *f; snprintf(fn, sizeof fn, "%s/sh_%08x.bin", dd, h); if ((f = fopen(fn, "rb")) != 0) fclose(f); else if ((f = fopen(fn, "wb")) != 0) { fwrite(xrc_mem + o->mem, 1, o->size, f); fclose(f); } }
	}
	return h;
}
#ifndef XRC_NO_TOOLS
/* XRC_DRAW_TRACE=1 (tools): a frame whose draw count jumps by 40+ logs the draws' call sites that came or went -- each
 * draw's first 4 code addresses on the guest stack (return addresses, roughly), counted in this frame and the last.
 * (2026-11-25, the Android field "Lightning vanishes" hunt: the game stops issuing her draws) */
#define DT_N 2048
static struct { u32 a[4]; unsigned n[2]; } dt_tab[DT_N];
static unsigned dt_cur, dt_draws[2], dt_full, dt_skin, dt_skin_prev;
static int dt_on = -1;
static void dt_draw(XCtx *c) {
	u32 a[4] = {0, 0, 0, 0}, p, h = 2166136261u, i;
	int k = 0;
	if (dt_on < 0) dt_on = xrc_tool_env("XRC_DRAW_TRACE") != 0;
	if (!dt_on) return;
	dt_draws[dt_cur]++;
	{ /* (skinned: a declaration with BLENDWEIGHT or BLENDINDICES) */
		Obj *d = dev_decl();
		u32 e;
		if (d && d->kind == K_DECL && d->mem) for (e = 0; e + 1 < d->size; e++) { u8 us = M8(d->mem + 8 * e + 6); if (us == 1 || us == 2) { dt_skin++; break; } }
	}
	for (p = c->esp; k < 4 && p < c->esp + 0x600 && guest_span(p, 4); p += 4) { u32 v = M32(p); if (v >= 0x00401000u && v < 0x01100000u) a[k++] = v; }
	for (k = 0; k < 4; k++) h = (h ^ a[k]) * 16777619u;
	for (i = 0; i < 64; i++) {
		unsigned s = (h + i) % DT_N;
		if (!dt_tab[s].a[0] && !dt_tab[s].a[1]) { memcpy(dt_tab[s].a, a, sizeof a); dt_tab[s].n[dt_cur] = 1; return; }
		if (!memcmp(dt_tab[s].a, a, sizeof a)) { dt_tab[s].n[dt_cur]++; return; }
	}
	dt_full++;
}
static void dt_frame(void) {
	unsigned o = dt_cur ^ 1, i, d = dt_draws[dt_cur], pd = dt_draws[o];
	if (dt_on <= 0) return;
	if (pd && (d + 40 < pd || d > pd + 40)) {
		xrc_log("xrc: draw trace: frame %llu: %u -> %u draws; the call sites that changed (last -> this):\n", (unsigned long long)dev.frames, pd, d);
		{ unsigned used = 0, shown = 0; for (i = 0; i < DT_N; i++) if (dt_tab[i].a[0] || dt_tab[i].a[1]) { used++; if (shown < 6 && (dt_tab[i].n[0] || dt_tab[i].n[1])) { shown++; xrc_log("xrc:   (sample) %08x %08x %08x %08x: %u, %u\n", dt_tab[i].a[0], dt_tab[i].a[1], dt_tab[i].a[2], dt_tab[i].a[3], dt_tab[i].n[0], dt_tab[i].n[1]); } } xrc_log("xrc:   (%u call sites known, %u draws not counted: the table full)\n", used, dt_full); }
		for (i = 0; i < DT_N; i++)
			if (dt_tab[i].n[0] != dt_tab[i].n[1] && (dt_tab[i].n[o] > dt_tab[i].n[dt_cur] ? dt_tab[i].n[o] - dt_tab[i].n[dt_cur] : dt_tab[i].n[dt_cur] - dt_tab[i].n[o]) >= 2)
				xrc_log("xrc:   %08x %08x %08x %08x: %u -> %u\n", dt_tab[i].a[0], dt_tab[i].a[1], dt_tab[i].a[2], dt_tab[i].a[3], dt_tab[i].n[o], dt_tab[i].n[dt_cur]);
	}
	if (dt_skin + 15 <= dt_skin_prev || dt_skin >= dt_skin_prev + 15) xrc_log("xrc: skin trace: frame %llu: %u -> %u skinned draws (%u draws)\n", (unsigned long long)dev.frames, dt_skin_prev, dt_skin, d);
	dt_skin_prev = dt_skin; dt_skin = 0;
	dt_cur = o;
	dt_draws[dt_cur] = 0;
	for (i = 0; i < DT_N; i++) dt_tab[i].n[dt_cur] = 0; /* (entries stay: an open-addressed table) */
}
#endif
static void tr_draw(int kind, const u32 *a) {
	char b1[96], t[4][24], v[128];
	u32 k;
	if (!tr_on() && !tr_ring_on()) return;
	for (k = 0; k < 4; k++) { Obj *o = dev.tex[k] ? obj_of(dev.tex[k]) : 0; if (o) snprintf(t[k], sizeof t[k], "%ux%u", o->w, o->h); else strcpy(t[k], "-"); }
	v[0] = 0;
	if (kind == 2 && a[2] && a[3] >= 8) {
		float f[8];
		for (k = 0; k < 4; k++) memcpy(&f[2 * k], xrc_mem + a[2] + k * a[3], 8);
		snprintf(v, sizeof v, " v %.4g,%.4g %.4g,%.4g %.4g,%.4g %.4g,%.4g", f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7]);
	}
	TR("xrc: tr: f%llu draw%d type %u n %u rt0 %s vp %u,%u %ux%u sc %d %d,%d-%d,%d vs %08x ps %08x tex %s %s %s %s blend %u %u/%u z %u/%u cw %x%s\n", dev.frames, kind, a[0],
	   kind == 0 ? a[2] : kind == 1 ? a[5] : kind == 2 ? a[1] : a[3], tr_obj(dev.rt[0], b1), dev.vp[0], dev.vp[1], dev.vp[2], dev.vp[3], dev.rs[174] != 0,
	   (int)dev.scissor[0], (int)dev.scissor[1], (int)dev.scissor[2], (int)dev.scissor[3], tr_sh(dev.vs), tr_sh(dev.ps), t[0], t[1], t[2], t[3],
	   dev.rs[27], dev.rs[19], dev.rs[20], dev.rs[7], dev.rs[14], dev.rs[168], v);
	if (kind == 1 && dev.stream[0][0] && dev.stream[0][2] >= 12 && a[3] > 4 && a[3] <= 4096) { /* (an indexed batch: its vertices' x y bounds, the vs's c0-c3) */
		Obj *vb = obj_of(dev.stream[0][0]);
		if (vb && vb->mem) {
			float x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f, f[2]; u32 base = vb->mem + dev.stream[0][1] + (a[1] + a[2]) * dev.stream[0][2];
			for (k = 0; k < a[3]; k++) { memcpy(f, xrc_mem + base + k * dev.stream[0][2], 8); if (f[0] < x0) x0 = f[0]; if (f[0] > x1) x1 = f[0]; if (f[1] < y0) y0 = f[1]; if (f[1] > y1) y1 = f[1]; }
			TR("xrc: tr: f%llu   vbbox %u verts stride %u: x %.5g..%.5g y %.5g..%.5g | vsc0 %.5g %.5g %.5g %.5g | %.5g %.5g %.5g %.5g | %.5g %.5g %.5g %.5g | %.5g %.5g %.5g %.5g\n", dev.frames, a[3], dev.stream[0][2], x0, x1, y0, y1,
			   dev.vsf[0], dev.vsf[1], dev.vsf[2], dev.vsf[3], dev.vsf[4], dev.vsf[5], dev.vsf[6], dev.vsf[7], dev.vsf[8], dev.vsf[9], dev.vsf[10], dev.vsf[11], dev.vsf[12], dev.vsf[13], dev.vsf[14], dev.vsf[15]);
			{ u32 r[10]; memcpy(r, xrc_mem + base, 40); TR("xrc: tr: f%llu   vbraw %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x decl %08x\n", dev.frames, r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], r[8], r[9], dev.decl); }
			{ const float *m = dev.vsf + 32; /* (c8-c11: a model shader's worldViewProjMatrix; c169 c170 its bbox scale, offset) */
			  TR("xrc: tr: f%llu   vbbox c8 %.5g %.5g %.5g %.5g | %.5g %.5g %.5g %.5g | %.5g %.5g %.5g %.5g | %.5g %.5g %.5g %.5g c169 %.5g %.5g %.5g %.5g c170 %.5g %.5g %.5g %.5g\n", dev.frames, m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11], m[12], m[13], m[14], m[15],
			     dev.vsf[169 * 4], dev.vsf[169 * 4 + 1], dev.vsf[169 * 4 + 2], dev.vsf[169 * 4 + 3], dev.vsf[170 * 4], dev.vsf[170 * 4 + 1], dev.vsf[170 * 4 + 2], dev.vsf[170 * 4 + 3]); }
		}
	}
	if (((kind == 0 && a[2] <= 2) || (kind == 1 && a[5] <= 2 && a[3] <= 4)) && dev.stream[0][0] && dev.stream[0][2] >= 12) { /* (a vertex-buffer quad, indexed or not: its first 4 vertices' x y z, the vs's c0-c3) */
		Obj *vb = obj_of(dev.stream[0][0]);
		if (vb && vb->mem) {
			float f[12]; u32 base = vb->mem + dev.stream[0][1] + (kind == 0 ? a[1] : a[1] + a[2]) * dev.stream[0][2];
			for (k = 0; k < 4; k++) memcpy(&f[3 * k], xrc_mem + base + k * dev.stream[0][2], 12);
			TR("xrc: tr: f%llu   vbquad stride %u start %u: %.5g,%.5g,%.5g %.5g,%.5g,%.5g %.5g,%.5g,%.5g %.5g,%.5g,%.5g | vsc0 %.5g %.5g %.5g %.5g | %.5g %.5g %.5g %.5g | %.5g %.5g %.5g %.5g | %.5g %.5g %.5g %.5g\n", dev.frames, dev.stream[0][2], a[1],
			   f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11],
			   dev.vsf[0], dev.vsf[1], dev.vsf[2], dev.vsf[3], dev.vsf[4], dev.vsf[5], dev.vsf[6], dev.vsf[7], dev.vsf[8], dev.vsf[9], dev.vsf[10], dev.vsf[11], dev.vsf[12], dev.vsf[13], dev.vsf[14], dev.vsf[15]);
		}
	}
	if (kind == 2 && a[2] && a[3] >= 20 && a[1] <= 2 && (tr_on() || tr_ring_on())) {
		/* (an UP quad: its vertices' x y u v, its textures' handles, the blend factor + the vertex shader's first
		 * constants -- what the screen effects are made of) */
		float f[20], c4[48];
		for (k = 0; k < 4; k++) { memcpy(&f[5 * k], xrc_mem + a[2] + k * a[3], 20); }
		memcpy(c4, dev.vsf, sizeof c4);
		TR("xrc: tr: f%llu   quad uv %.4g,%.4g %.4g,%.4g %.4g,%.4g %.4g,%.4g z %.4g s0 %08x s1 %08x bf %08x cwe %x srgb %u at %u/%u ref %u ra %08x\n", dev.frames, f[3], f[4], f[8], f[9], f[13], f[14], f[18], f[19], f[2],
		   dev.tex[0], dev.tex[1], dev.rs[193], dev.rs[168], dev.rs[194], dev.rs[15], dev.rs[25], dev.rs[24], tr_ra);
		for (k = 0; k < 8; k += 4)
			TR("xrc: tr: f%llu   psc c%u: %.5g %.5g %.5g %.5g | %.5g %.5g %.5g %.5g | %.5g %.5g %.5g %.5g | %.5g %.5g %.5g %.5g\n", dev.frames, k, dev.psf[k * 4], dev.psf[k * 4 + 1], dev.psf[k * 4 + 2], dev.psf[k * 4 + 3],
			   dev.psf[k * 4 + 4], dev.psf[k * 4 + 5], dev.psf[k * 4 + 6], dev.psf[k * 4 + 7], dev.psf[k * 4 + 8], dev.psf[k * 4 + 9], dev.psf[k * 4 + 10], dev.psf[k * 4 + 11], dev.psf[k * 4 + 12], dev.psf[k * 4 + 13], dev.psf[k * 4 + 14], dev.psf[k * 4 + 15]);
		for (k = 0; k < 12; k += 4)
			TR("xrc: tr: f%llu   vsc c%u: %.5g %.5g %.5g %.5g | %.5g %.5g %.5g %.5g | %.5g %.5g %.5g %.5g | %.5g %.5g %.5g %.5g\n", dev.frames, k, c4[k * 4], c4[k * 4 + 1], c4[k * 4 + 2], c4[k * 4 + 3],
			   c4[k * 4 + 4], c4[k * 4 + 5], c4[k * 4 + 6], c4[k * 4 + 7], c4[k * 4 + 8], c4[k * 4 + 9], c4[k * 4 + 10], c4[k * 4 + 11], c4[k * 4 + 12], c4[k * 4 + 13], c4[k * 4 + 14], c4[k * 4 + 15]);
	}
}
#else
#define tr_draw(kind, a) ((void)0)
#endif
/* 16:10 (UW_FLAG 2): the UI stays a 16:9 1280 x 720 in the middle of a 1280 x 800 canvas (ultrawide.s c_6b8694, its
 * camera 00905b80), so the game's 2D elements drawn edge to edge of the UI's 720 leave a band above and below: the
 * main menu's header and footer bars, the low-HP warning's red edges, the Datalog's frame-feedback quad (the last
 * frame drawn back over the whole screen, uv 0..1 -- squeezed into the middle, every frame: streaks down the screen).
 * Their edges are taken out to the canvas's: in a 2D draw (a vertex shader whose only constant is wvpMatrix, c0-c3,
 * set to the UI camera's: 2 / 1280 per unit of x, 2 / UW_CANH of y) that is large -- half the width or half the height
 * of the UI, or more (2026-11-30: until then only the whole 1280 width; the stagger and low-HP screen-edge effects were
 * reported inset at 4:3 -- side strips and the like) -- and reaches the UI's top or bottom, each vertex on or past the
 * UI's top (y <= 0) moves up by UW_CANY and each on or past its bottom (y >= 720) down by it --
 * in a copy, drawn as the UP draw of it (the backend copies an UP draw's vertices during the call). An element wholly
 * past an edge (sliding in) moves with it: still off the canvas. XRC_UI_EDGES=0: off.
 * Ultrawide (UW_FLAG 1, 2026-12-01: "when quickly shifting through menus inside the Datalog ... this artifacting /
 * 'squeezing' effect with the background menu layer"): the same frame-feedback quad -- the UI's whole 1280 x 720, its
 * texture a copy of the whole (wider) back buffer -- lands in the middle 16:9 of the wider canvas, so each frame the last
 * one comes back narrowed towards the middle: vertical strips, thinner to the centre. Only that (stage 0 sized as the back
 * buffer, the draw covering the UI's whole width and height): its left edge moves left and its right edge right by
 * E = (UW_CANVAS - 1280) / 2 -- the copy back over the whole screen, as at 16:9.
 * And the stagger's radial blur (2026-12-01: "the circle arc edges ... at 720p this covers the entire screen but at
 * ultrawide it doesn't"): a ring of 49 vertices in clip space (its vertex shader passes them through: mTextureMatrix,
 * vBlurParam, vColor), sampling the screen copy at uvs that follow the positions (u = 0.5 + x / 2). The game makes it a
 * circle in pixels, 2.2 half-heights across: at 16:9 it reaches x = +-1.24, past the sides; at 21:9 only +-0.93 --
 * short of them. Its xs and its us' distances from the middle are scaled by (the back buffer's aspect) / (16 / 9): the
 * ring as wide as at 16:9, the picture under it unmoved. */
static int rb_vs(Obj *o) { /* (the radial blur's vertex shader: its constant table names vBlurParam and mTextureMatrix) */
	if (!o->rbchk) {
		const u8 *b = xrc_mem + o->mem;
		u32 n = o->size, k;
		int f1 = 0, f2 = 0;
		for (k = 0; k + 14 <= n && k < 2048; k++) {
			if (!memcmp(b + k, "vBlurParam", 11)) f1 = 1;
			if (!memcmp(b + k, "mTextureMatrix", 15)) f2 = 1;
		}
		o->rbchk = f1 && f2 && n < 2048 ? 1 : -1;
	}
	return o->rbchk == 1;
}
static int rb_uv(Obj *d) { /* (a declaration's TEXCOORD0 FLOAT2, stream 0: its offset; else -1) */
	u32 e, p;
	for (e = 0; e + 1 < d->size; e++) { /* (size: its elements, the end one too -- as ui2d_pos) */
		p = d->mem + 8 * e;
		if (M16(p) == 0xff) break;
		if (M16(p) == 0 && M8(p + 4) == 1 && M8(p + 6) == 5 && M8(p + 7) == 0) return (int)M16(p + 2);
	}
	return -1;
}
static int ui2d_vs(Obj *o) {
	if (!o->uichk) {
		u32 n = o->size / 4, i = 1, t, len, nc, ci, name;
		const u8 *b = xrc_mem + o->mem;
		u16 set, idx, cnt;
		int ok = 0;
		while (i + 2 < n) { /* (the comment tokens after the version: the constant table's) */
			memcpy(&t, b + 4 * i, 4);
			if ((t & 0xffffu) != 0xfffeu) break;
			len = (t >> 16) & 0x7fffu;
			if (!len || i + 1 + len > n) break;
			if (len >= 9 && !memcmp(b + 4 * i + 4, "CTAB", 4)) {
				const u8 *ct = b + 4 * i + 8;
				u32 csz = (len - 1) * 4;
				memcpy(&nc, ct + 12, 4); memcpy(&ci, ct + 16, 4);
				if (nc == 1 && ci <= csz - 20) {
					memcpy(&name, ct + ci, 4); memcpy(&set, ct + ci + 4, 2); memcpy(&idx, ct + ci + 6, 2); memcpy(&cnt, ct + ci + 8, 2);
					ok = set == 2 && idx == 0 && cnt == 4 && name <= csz - 10 && !memcmp(ct + name, "wvpMatrix", 10);
				}
				break;
			}
			i += 1 + len;
		}
		o->uichk = ok ? 1 : 2;
	}
	return o->uichk == 1;
}
static int ui2d_pos(Obj *d) { /* (a declaration of stream 0 only, with a float position: its offset; else -1) */
	if (!d->uichk) {
		u32 e, p;
		int pos = -1, one = 1;
		for (e = 0; e + 1 < d->size; e++) {
			p = d->mem + 8 * e;
			if (M16(p)) one = 0;
			if (M8(p + 6) == 0 && M8(p + 7) == 0 && M8(p + 4) >= 1 && M8(p + 4) <= 3) pos = (int)M16(p + 2); /* (POSITION 0: FLOAT2..4) */
		}
		d->uichk = one && pos >= 0 ? pos + 1 : -1;
	}
	return d->uichk - 1;
}
static u32 prim_verts(u32 type, u32 np) { return type == 4 ? np * 3 : type == 5 || type == 6 ? np + 2 : type == 1 ? np : type == 2 ? np * 2 : type == 3 ? np + 1 : 0; }
#define UI_EDGE_MAX (256u * 1024u)
int xrc_gui_battle_up(void);
/* The UI camera (x and y scaled alone, row-vector m4x4 -- c3 the translation, w from it) for a canvas nominally *w x *h:
 * its two scales within 5% of that and the same both ways; then *w, *h = the canvas it really shows (2 c15 / c0, 2 c15 /
 * -c5). (2026-12-14: at 48:9 the game's UI camera stands a little back -- 1.972 for 2, a 3895-wide canvas for 3840 --,
 * and the 2% test here before took none of the main menu's draws: its columns, bands and parked lists left as at 16:9) */
static int ui_cam(const float *c, float *w, float *h) {
	float sx, sy;
	if (c[1] != 0.0f || c[4] != 0.0f || !(c[15] > 0.0f) || !(c[0] > 0.0f) || !(-c[5] > 0.0f)) return 0;
	sx = c[0] / c[15] * *w * 0.5f; sy = -c[5] / c[15] * *h * 0.5f;
	if (!(fabsf(sx - 1.0f) < 0.05f && fabsf(sy - 1.0f) < 0.05f && fabsf(sx - sy) < 0.005f)) return 0;
	*w = 2.0f * c[15] / c[0]; *h = 2.0f * c[15] / -c[5];
	return 1;
}
static unsigned long long gui_rs_frame; /* (dev.frames + 1 when a battle results bar was last drawn -- gui_xform) */
static int ui_edges(int kind, const u32 *a) {
	static int on = -1;
	static u32 buf, nsaid;
	const float *c = dev.vsf;
	float cany, canh, x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f, xy[2];
	Obj *vs, *decl, *vb = 0;
	u32 np, nv, min = 0, stride, k, b[8] = {0};
	unsigned long long src; /* (64-bit: the game's vertex indices times the stride) */
	int pos, touch = 0, m, uw = M32(UW_FLAG) == 1, res = 0, fb = 0, vg = 0;
	float e = 0.0f, band = 0.0f;
	if (M32(UW_FLAG) != 2 && !uw) return 0;
	if (on < 0) on = !(xrc_getenv("XRC_UI_EDGES") && !atoi(xrc_getenv("XRC_UI_EDGES")));
	if (!on || !(vs = dev_vs()) || vs->kind != K_VS || !vs->mem || vs->size < 16 || !ui2d_vs(vs)) return 0;
	if (!(decl = dev_decl()) || decl->kind != K_DECL || !decl->mem || (pos = ui2d_pos(decl)) < 0) return 0;
	if (uw) { /* (ultrawide: the feedback quad -- stage 0 a texture the back buffer's size --; and, 2026-12-07, the battle results'
		   * panels and bars: wide draws running past the 16:9 screen's edge, off it in retail, ended short of the screen's at
		   * 21:9 -- their vertices past the edges moved out by the canvas's extra, as the feedback quad's) */
		Obj *t = dev_tex(0), *bb = dev.backbuf ? obj_of(dev.backbuf) : 0;
		float cw;
		res = gui_rs_frame && dev.frames <= gui_rs_frame && !xrc_gui_battle_up();
		if (!bb || (unsigned long long)bb->w * 9 <= (unsigned long long)bb->h * 16) return 0;
		fb = t && t->w == bb->w && t->h == bb->h;
		/* (2026-12-13: also -- whatever the screen -- full-screen tints and fades, a small texture or none stretched over
		 * the 16:9 screen (the low-HP red edges: 12 verts, 256x128), and the Paradigm Shift banner's black backing, which
		 * starts just off the 16:9 screen's left (x -114) and so ended in mid-screen at 21:9: its left end moved to the
		 * screen's. Both tested below from the vertices) */
		vg = !fb && (!t || (t->w <= 512 && t->h <= 512));
		memcpy(&cw, xrc_mem + UW_FLAG + 0x10, 4); /* UW_CANVAS */
		if (!(cw > 1290.0f && cw < 8000.0f)) return 0;
		{ float h = 720.0f; if (!ui_cam(c, &cw, &h)) return 0; } /* (cw: the canvas the camera shows) */
		e = (cw - 1280.0f) * 0.5f;
		cany = 0.0f;
	} else {
	memcpy(&cany, xrc_mem + UW_FLAG + 0x30, 4); memcpy(&canh, xrc_mem + UW_FLAG + 0x34, 4); /* UW_CANY, UW_CANH */
	if (!(cany > 0.0f && cany < 1000.0f && canh > 720.0f)) return 0;
	/* (the UI camera: x and y scaled alone, row-vector m4x4 -- c3 the translation, w from it) */
	if (c[1] != 0.0f || c[4] != 0.0f || !(c[15] > 0.0f) || !(fabsf(c[0] / c[15] * 1280.0f - 2.0f) < 0.02f) || !(fabsf(-c[5] / c[15] * canh - 2.0f) < 0.02f)) return 0;
	}
	switch (kind) {
	case 0: np = a[2]; nv = prim_verts(a[0], np); stride = dev.stream[0][2]; vb = dev_vb(0); src = (unsigned long long)a[1] * stride; break;
	case 1: /* (BaseVertexIndex an INT: below 0 with MinVertexIndex over it, as before; the sum below 0 is outside the buffer) */
		np = a[5]; nv = a[3]; min = a[2]; stride = dev.stream[0][2]; vb = dev_vb(0);
		if ((long long)(int)a[1] + a[2] < 0) return 0;
		src = (unsigned long long)((long long)(int)a[1] + a[2]) * stride;
		break;
	case 2: np = a[1]; nv = prim_verts(a[0], np); stride = a[3]; src = a[2]; break;
	default: np = a[3]; nv = a[2]; min = a[1]; stride = a[7]; src = a[6] + (unsigned long long)min * stride; break;
	}
	if (!np || !nv || nv > 65536 || stride < (u32)pos + 8 || stride > 256 || ((unsigned long long)min + nv) * stride > UI_EDGE_MAX) return 0;
	if (uw && !fb && !res && nv != 18 && !(vg && nv <= 96)) return 0; /* (neither the feedback quad nor the results screen, nor a draw that may be its bar, a tint or the banner) */
	if (kind <= 1) {
		if (!vb || vb->kind != K_VB || !vb->mem || (unsigned long long)dev.stream[0][1] + src + (unsigned long long)nv * stride > vb->size) return 0;
		src += (unsigned long long)vb->mem + dev.stream[0][1];
	} else if (!src || src + (unsigned long long)nv * stride > XRC_GUEST_SIZE) return 0; /* (inside guest memory: as guest_span) */
	for (k = 0; k < nv; k++) {
		memcpy(xy, xrc_mem + src + k * stride + pos, 8);
		if (xy[0] < x0) x0 = xy[0];
		if (xy[0] > x1) x1 = xy[0];
		if (xy[1] < y0) y0 = xy[1];
		if (xy[1] > y1) y1 = xy[1];
		if (xy[1] <= 0.5f || xy[1] >= 719.5f) touch = 1;
	}
	if (uw && nv == 18 && y1 - y0 >= 36.0f && y1 - y0 <= 48.0f && x0 < 0.0f && x1 - x0 >= 1600.0f && !xrc_gui_battle_up()) /* (a results bar: as gui_xform's
		   * rule, which returns before it at GUI Scale 100) */
		gui_rs_frame = dev.frames + 1, res = 1;
	if (uw && vg && x0 <= 0.5f && x1 >= 1279.5f && y0 <= 0.5f && y1 >= 719.5f && !(cs_frame && dev.frames <= cs_frame + 60)) fb = 1; /* (a full-screen tint: its edges, as the feedback quad's;
	    * not just after a movie: that fade stays in the movie's 16:9 box -- the title's, 2026-12-13) */
	else if (uw && vg && !xrc_uw_hud_on() && xrc_gui_battle_up() && x0 < -0.5f && x0 > -e + 0.5f && x1 > 100.0f && x1 - x0 < 900.0f && y1 - y0 >= 30.0f && y1 - y0 <= 60.0f)
		band = x0; /* (the banner: its left end to the screen's) */
	else if (uw && !fb && !res) return 0;
	if (uw && res && x1 - x0 >= 640.0f && (x0 <= -0.5f || x1 >= 1280.5f)) ; /* (a results panel or bar) */
	else if (uw && band < 0.0f) ;
	else if (uw ? !(fb && x0 <= 0.5f && x1 >= 1279.5f && y0 <= 0.5f && y1 >= 719.5f) : !touch || !(x1 - x0 >= 640.0f || y1 - y0 >= 360.0f)) return 0;
	if (!buf) buf = xrc_alloc(UI_EDGE_MAX, 16);
	memcpy(xrc_mem + buf + min * stride, xrc_mem + src, nv * stride);
	for (k = 0; k < nv; k++) {
		u32 p = buf + (min + k) * stride + pos + 4;
		float y;
		if (uw) {
			float x;
			memcpy(&x, xrc_mem + p - 4, 4);
			if (band < 0.0f) { if (x < -0.5f) x = -e; else continue; } /* (its quads end at -114 and -100: every vertex off the 16:9 screen) */
			else if (x <= 0.5f) x -= e; else if (x >= 1279.5f) x += e; else continue;
			memcpy(xrc_mem + p - 4, &x, 4);
			continue;
		}
		memcpy(&y, xrc_mem + p, 4);
		if (y <= 0.5f) y -= cany; else if (y >= 719.5f) y += cany; else continue;
		memcpy(xrc_mem + p, &y, 4);
	}
	if (kind == 0 || kind == 2) { b[0] = a[0]; b[1] = np; b[2] = buf; b[3] = stride; m = 2; }
	else {
		b[0] = a[0]; b[1] = min; b[2] = nv; b[3] = np; b[6] = buf; b[7] = stride; m = 3;
		if (kind == 3) { b[4] = a[4]; b[5] = a[5]; }
		else {
			Obj *ib = dev_ib();
			u32 isz;
			if (!ib || ib->kind != K_IB || !ib->mem) return 0;
			isz = ib->fmt == 102 ? 4 : 2;
			if ((unsigned long long)(a[4] + (unsigned long long)prim_verts(a[0], np)) * isz > ib->size) return 0;
			b[4] = ib->mem + a[4] * isz; b[5] = ib->fmt == 102 ? 102 : 101;
		}
	}
	if (nsaid < 4) { nsaid++; xrc_log("xrc: d3d9: %s: a large 2D draw's edges moved out to the screen's (%u vertices, x %.2f..%.2f, y %.2f..%.2f, frame %llu)\n", uw ? "ultrawide" : "16:10", nv, x0, x1, y0, y1, dev.frames); }
	TR("xrc: tr: f%llu   ui_edges: drawn as method %d (x %.0f..%.0f, y %.0f..%.0f)\n", dev.frames, m, x0, x1, y0, y1);
	if (d3_be) d3_be->draw(m, b);
	return 1;
}
static int rb_ring(int kind, const u32 *a) { /* (the stagger's radial blur ring at an ultrawide: above, by rb_vs) */
	static u32 vbuf, ibuf;
	static int on = -1;
	Obj *vs, *decl, *vb, *ib, *bb;
	u32 np, nv, min, stride, ni, isz, k, b[8] = {0};
	unsigned long long src, isrc;
	float x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f, xy[2], rs;
	int pos, uv;
	if (M32(UW_FLAG) != 1 || kind != 1) return 0;
	if (on < 0) on = !(xrc_getenv("XRC_UI_EDGES") && !atoi(xrc_getenv("XRC_UI_EDGES")));
	if (!on || !(vs = dev_vs()) || vs->kind != K_VS || !vs->mem || vs->size < 16 || !rb_vs(vs)) return 0;
	if (!(decl = dev_decl()) || decl->kind != K_DECL || !decl->mem || (pos = ui2d_pos(decl)) < 0 || (uv = rb_uv(decl)) < 0) return 0;
	if (!(bb = dev.backbuf ? obj_of(dev.backbuf) : 0) || bb->h < 16) return 0;
	rs = (float)bb->w * 9.0f / ((float)bb->h * 16.0f);
	if (!(rs > 1.01f && rs < 8.0f)) return 0;
	np = a[5]; nv = a[3]; min = a[2]; stride = dev.stream[0][2];
	vb = dev_vb(0); ib = dev_ib();
	if (!np || !nv || nv > 4096 || stride > 256 || stride < (u32)pos + 8 || stride < (u32)uv + 8 || (long long)(int)a[1] + a[2] < 0) return 0;
	if (!vb || vb->kind != K_VB || !vb->mem || !ib || ib->kind != K_IB || !ib->mem) return 0;
	src = (unsigned long long)((long long)(int)a[1] + a[2]) * stride;
	/* (its NumVertices, 49, is one more than the buffer holds -- the 49th would be read past its end, as D3D9 lets pass:
	 * the count cut to what is there, the indices checked against it below) */
	if ((unsigned long long)dev.stream[0][1] + src + (unsigned long long)nv * stride > vb->size) {
		unsigned long long have = (unsigned long long)dev.stream[0][1] + src < vb->size ? (vb->size - dev.stream[0][1] - src) / stride : 0;
		if (have < 8) return 0;
		nv = (u32)have;
	}
	src += (unsigned long long)vb->mem + dev.stream[0][1];
	isz = ib->fmt == 102 ? 4 : 2;
	ni = prim_verts(a[0], np);
	if (!ni || ni > 8192 || ((unsigned long long)a[4] + ni) * isz > ib->size) return 0;
	isrc = (unsigned long long)ib->mem + (unsigned long long)a[4] * isz;
	for (k = 0; k < nv; k++) {
		memcpy(xy, xrc_mem + src + k * stride + pos, 8);
		if (xy[0] < x0) x0 = xy[0];
		if (xy[0] > x1) x1 = xy[0];
		if (xy[1] < y0) y0 = xy[1];
		if (xy[1] > y1) y1 = xy[1];
	}
	if (!(y0 <= -1.5f && y1 >= 1.5f && x1 > 0.3f && x1 < 1.05f && fabsf(x0 + x1) < 0.05f)) return 0;
	if (!vbuf) { vbuf = xrc_alloc(4096u * 256u, 16); ibuf = xrc_alloc(8192u * 2u, 16); }
	memcpy(xrc_mem + vbuf, xrc_mem + src, nv * stride); /* (its vertices from 0, the indices re-based to them) */
	for (k = 0; k < ni; k++) {
		u32 i = isz == 4 ? M32((u32)isrc + 4 * k) : M16((u32)isrc + 2 * k);
		if (i < min || i - min >= nv) return 0;
		M16(ibuf + 2 * k) = (u16)(i - min);
	}
	for (k = 0; k < nv; k++) {
		u32 p = vbuf + k * stride;
		float x, u;
		memcpy(&x, xrc_mem + p + pos, 4); memcpy(&u, xrc_mem + p + uv, 4);
		x *= rs; u = 0.5f + (u - 0.5f) * rs;
		memcpy(xrc_mem + p + pos, &x, 4); memcpy(xrc_mem + p + uv, &u, 4);
	}
	b[0] = a[0]; b[1] = 0; b[2] = nv; b[3] = np; b[4] = ibuf; b[5] = 101; b[6] = vbuf; b[7] = stride;
	{ static int said; if (!said) { said = 1; xrc_log("xrc: d3d9: ultrawide: the stagger's ring widened x %.2f (%u vertices, frame %llu)\n", rs, nv, dev.frames); } }
	if (d3_be) d3_be->draw(3, b);
	return 1;
}
/* The battle HUD at an ultrawide's edges, and GUI Scale (2026-11-30).
 * - Ultrawide (UW_FLAG 1; the user: "in-battle HUD elements pushed further towards left and right screen edges ... to
 *   mirror the appearance of these in 16:9 gameplay"): the mod's ultrawide keeps the 1280 x 720 UI in the middle of
 *   the wider 2D canvas (UW_CANVAS = 720 x aspect, ultrawide.s c_6b84f7 / c_905ba8), so the battle's panels -- the
 *   command menu and ATB bottom left, the party bottom right, the target's bar top left -- sat in a 16:9 box. In a
 *   battle the left ones move left by the canvas's extra half width E = (UW_CANVAS - 1280) / 2, the right ones right.
 * - GUI Scale (XRC_GUI_SCALE, percent 50..200, live; the launcher's Options and the F1 menu -- the user's own take on
 *   the "Honey I Shrunk the HUD" mod, not its code): in a battle every HUD panel and battle menu scaled toward its own
 *   corner or edge; in the field the centred menus and button prompts scaled about the screen's middle. Not the main
 *   menu (its per-frame update 009b5720, hooked in ovr_game.c: xrc_gui_menu_mark), not the minimap (its
 *   own camera), not anything else.
 * Which draws: 2D ones with the UI camera (as ui_edges: the wvpMatrix-only vertex shader; x scale 2 / the canvas's
 * width, y 2 / its height). Not: the full-screen ones (900 x 500 or more), the world-attached (a projection of a 3D
 * point, 006b84e0 -- damage numbers, ability names over their users, target marks: the first vertex has pj_mark's
 * fraction, near a projected point, UW_PJ; then followed while it moves -- world_attached). In a scene (a movie, a
 * real-time scene) and in the field: the subtitles (centred, ending in the bottom sixth) about 640, 720. A battle: the battle HUD's update 00c09f80 ran this frame or
 * the 2 before (ovr_game.c bt_update -- every frame the HUD is up: its opening, waits for commands, tutorial pauses; not the
 * results screen, left as the game draws it, 16:9 in the middle). In a battle the anchor is the UI's corner or edge on the
 * draw's panel's side -- x 0 for the paradigm box and the ATB row (y 440..545) and what starts left of 300 or ends left
 * of 580, 1280 for what starts right of 700, else by its middle (left of 540, right of 740, else 640); y 0 in the top half, else 720 -- and
 * the ultrawide's E goes with x 0 / 1280. In the field (a draw reaching the middle half of the width): about 640, 360.
 * Done in the matrix for that draw: v' = a + (v - a) s + push -- rows 0 and 1 times s, row 3 plus the translation.
 * The ultrawide push only with the HUD Layout Adjusted (XRC_UW_HUD=1: xrc_uw_hud_on); Normal leaves the HUD 16:9. */
#define UW_PJ_MAX 15u
static float pj_prev[UW_PJ_MAX][2];
static u32 pj_nprev, btl_last;
static unsigned long long btl_frame;
static volatile unsigned long long fd_frame; /* (dev.frames + 1 when the field's gameplay update last ran: ovr_game.c fld_update) */
void xrc_gui_menu_mark(void) { gm_frame = dev.frames + 1; }
static volatile int gm_screen = -1; /* (the main menu's screen: -1 the top one, else its sub-screen's index -- ovr_game.c gm_update) */
void xrc_gui_menu_screen(int n) { gm_screen = n; }
void xrc_gui_field_mark(void) { fd_frame = dev.frames + 1; }
static volatile unsigned long long bt_frame; /* (dev.frames + 1 when the battle HUD's update 00c09f80 last ran: ovr_game.c bt_update) */
void xrc_gui_battle_mark(void) { bt_frame = dev.frames + 1; }
int xrc_gui_battle_up(void) { return bt_frame && dev.frames <= bt_frame + 2; } /* (the battle HUD up: hle_dinput.c's XRC_WALK G step) */
/* 006b84e0's projections (ovr_game.c pj_project): this frame's, with their callers, PJ_MAX at most. XRC_PJ_LOG=1 (tools):
 * every 120th battle frame the list, for telling the world-attached marks' callers from the rest. */
#define PJ_MAX 64u
typedef struct { u32 ret; float x, y; } Pj;
static Pj pj_cur[PJ_MAX], pj_last[PJ_MAX];
static volatile u32 pj_ncur;
static u32 pj_nlast;
/* The mark of a projected point (2026-11-30): a world-attached label (a damage number, an ability's name over its user,
 * the TARGET gauge) is drawn at a point 006b84e0 projected plus whole or half pixels -- so pj_project snaps that point's
 * x and y to PJ_W modulo a quarter pixel (at most an eighth of a pixel away, unseen; a quarter: the damage numbers are centred on half their width, n.25 or n.75), and a UI draw whose first vertex has it
 * there is world-attached. Nearness alone took HUD parts that animate (fractional vertices) beside a label for labels:
 * the chain bonus digits under the enemy's name, the PARADIGM SHIFT banner's text -- left in place while the rest of
 * their HUD moved (GUI Scale, the ultrawide HUD). An animating HUD vertex has the mark on x or y by chance about once in 300 (on both, about once in 400 000). */
#define PJ_W 0.3046875f /* (39/128, 7/128 modulo a quarter: no fraction the game's own sizes and animations favour) */
static float pj_mark(float v) { return floorf((v - PJ_W) * 4.0f + 0.5f) * 0.25f + PJ_W; }
static int pj_marked(float v) { return v == v && fabsf(v) < 1e6f && fabsf(v - pj_mark(v)) < 0.0002f; } /* (a few float steps at 2048: the marked values stay exact -- whole and quarter pixels added) */
static float tb_raw[2]; static int tb_have; /* (00c19f30's projection before its mark and clamp: xrc_pj_clamp) */
void xrc_pj_note(u32 ret, u32 out) {
	u32 n = pj_ncur;
	if (ret == 0x00c19fd3u && out && out <= XRC_GUEST_SIZE - 8) { memcpy(tb_raw, xrc_mem + out, 8); tb_have = 1; }
	if (n >= PJ_MAX || !out || out > XRC_GUEST_SIZE - 8) return;
	pj_cur[n].ret = ret;
	memcpy(&pj_cur[n].x, xrc_mem + out, 4);
	memcpy(&pj_cur[n].y, xrc_mem + out + 4, 4);
	{ float v[2]; int k; memcpy(v, xrc_mem + out, 8);
	  for (k = 0; k < 2; k++) if (v[k] == v[k] && fabsf(v[k]) < 1e6f) v[k] = pj_mark(v[k]);
	  memcpy(xrc_mem + out, v, 8); }
	pj_ncur = n + 1;
}
/* the target box's position (ovr_game.c tb_position, from 00c19f30: its projection clamped to the 16:9 safe area) at an
 * ultrawide with the HUD pushed: the clamp a canvas's extra half width E wider on the side it held, the result marked */
void xrc_pj_clamp(u32 pos) {
	float p[2], cw, e;
	int k;
	if (!tb_have || !pos || pos > XRC_GUEST_SIZE - 8) return;
	tb_have = 0;
	if (M32(UW_FLAG) != 1) return;
	if (!xrc_uw_hud_on()) return; /* (HUD Layout Normal: the game's clamp) */
	memcpy(&cw, xrc_mem + UW_FLAG + 0x10, 4);
	if (!(cw > 1280.0f && cw < 20000.0f)) return;
	e = (cw - 1280.0f) * 0.5f;
	memcpy(p, xrc_mem + pos, 8);
	if (!(p[0] == p[0]) || !(tb_raw[0] == tb_raw[0])) return;
	if (tb_raw[0] < p[0] - 0.5f) p[0] = fmaxf(tb_raw[0], p[0] - e); /* (held at the left bound) */
	else if (tb_raw[0] > p[0] + 0.5f) p[0] = fminf(tb_raw[0], p[0] + e); /* (the right) */
	for (k = 0; k < 2; k++) if (p[k] == p[k] && fabsf(p[k]) < 1e6f) p[k] = pj_mark(p[k]);
	memcpy(xrc_mem + pos, p, 8);
}
static void pj_frame(int battle) {
	u32 n = pj_ncur, k;
#ifndef XRC_NO_TOOLS
	static int lg = -1;
	if (lg < 0) lg = xrc_tool_env("XRC_PJ_LOG") && *xrc_tool_env("XRC_PJ_LOG") == '1';
	if (lg && battle && dev.frames % 120 == 0) {
		xrc_log("xrc: pj: frame %llu, %u projections:", dev.frames, n);
		for (k = 0; k < n; k++) xrc_log(" %08x(%.0f,%.0f)", pj_cur[k].ret, (double)pj_cur[k].x, (double)pj_cur[k].y);
		xrc_log("\n");
	}
#endif
	(void)battle;
	if (n > PJ_MAX) n = PJ_MAX;
	memcpy(pj_last, pj_cur, n * sizeof(Pj));
	pj_nlast = n;
	pj_ncur = 0;
	(void)k;
}
static void hud_frame(void) { /* (at each Present: the battle's count, the projections made) */
	u32 n, b = M32(UW_FLAG + 0x68);
	if (b != btl_last) { btl_last = b; btl_frame = dev.frames + 1; }
	pj_frame(btl_frame && dev.frames <= btl_frame + 8);
	n = M32(UW_FLAG + 0x80);
	if (n > UW_PJ_MAX) n = UW_PJ_MAX;
	memcpy(pj_prev, xrc_mem + UW_FLAG + 0x84, n * 8);
	pj_nprev = n;
	M32(UW_FLAG + 0x80) = 0;
}
static int pj_near(float x0, float x1, float y0, float y1) {
	u32 k, n = M32(UW_FLAG + 0x80);
	float p[2];
	if (n > UW_PJ_MAX) n = UW_PJ_MAX;
	for (k = 0; k < n + pj_nprev; k++) {
		if (k < n) memcpy(p, xrc_mem + UW_FLAG + 0x84 + 8 * k, 8); else { p[0] = pj_prev[k - n][0]; p[1] = pj_prev[k - n][1]; }
		if (p[0] >= x0 - 160.0f && p[0] <= x1 + 160.0f && p[1] >= y0 - 200.0f && p[1] <= y1 + 200.0f) return 1;
	}
	return 0;
}
/* a projected point of this frame or the last (006b84e0's, pj_project) that a draw is built from: its vertices' x or
 * y have the point's fraction (a mark is drawn at the point plus whole pixels) -- out: the point, the match (1 x, 2 y) */
#ifndef XRC_NO_TOOLS
static void pj_nearest(float cx, float cy, float *px, float *py, u32 *ret) { /* (tracing) */
	u32 k, n = pj_ncur; float best = 1e30f;
	if (n > PJ_MAX) n = PJ_MAX;
	for (k = 0; k < n + pj_nlast; k++) {
		const Pj *p = k < n ? &pj_cur[k] : &pj_last[k - n];
		float d = (p->x - cx) * (p->x - cx) + (p->y - cy) * (p->y - cy);
		if (d < best) { best = d; *px = p->x; *py = p->y; *ret = p->ret; }
	}
}
#endif
/* World-attached draws are followed from frame to frame: a label keeps the mark while it stands still, but loses it
 * when it rises, fades or drifts after its user (an animated offset) -- so a draw where one of the last frame's
 * world-attached draws was (its centre, left or right edge within 12 pixels -- a damage number spins through its digits, its width changing --, its height within 6) stays world-attached. A new mark (no world-attached
 * draw there last frame) on x and y counts at once; on x or y alone, from its second frame on: a HUD part that slides
 * (the PARADIGM SHIFT text) can have that by chance for a frame, and is not to be taken for good. */
#define WR_MAX 256u
typedef struct { float cx, cy, w, h; int lvl; } Wr; /* (lvl 1: marked once; 2: world-attached) */
static Wr wr_cur[WR_MAX], wr_last[WR_MAX];
static u32 wr_ncur, wr_nlast;
static unsigned long long wr_frame;
static int world_attached(int frac, int marked, int near, float x0, float x1, float y0, float y1) {
	float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f, w = x1 - x0, h = y1 - y0;
	int was = 0, still = 0, lvl;
	u32 k;
	if (wr_frame != dev.frames) { memcpy(wr_last, wr_cur, wr_ncur * sizeof wr_cur[0]); wr_nlast = wr_frame + 1 == dev.frames ? wr_ncur : 0; wr_ncur = 0; wr_frame = dev.frames; }
	if (!frac) return 0;
	for (k = 0; k < wr_nlast; k++) {
		const Wr *r = &wr_last[k];
		float dx = fminf(fabsf(r->cx - cx), fminf(fabsf((r->cx - r->w * 0.5f) - x0), fabsf((r->cx + r->w * 0.5f) - x1)));
		if (dx <= 12.0f && fabsf(r->cy - cy) <= 12.0f && fabsf(r->w - w) <= 64.0f && fabsf(r->h - h) <= 6.0f && r->lvl > was) {
			was = r->lvl;
			still = fabsf((r->cx - r->w * 0.5f) - x0) < 0.5f && fabsf((r->cy - r->h * 0.5f) - y0) < 0.5f; /* (its left top where it was) */
		}
	}
	/* following is for a label that moves after its user; one that has come to rest with no mark and no projected point
	 * near is a HUD part that got there (2026-12-02: the target's info flies from above the enemy to its top-right
	 * corner, followed all the way; at rest its frame and HP bar -- whole pixels: !frac -- were pushed, but the chain
	 * gauge's fill and the chain % kept fractions of their own and stayed unpushed for good, mid-screen). A world-attached
	 * label standing still keeps its marks */
	if (was == 2 && still && !marked && !near) was = 0;
	lvl = was == 2 || (near && (marked == 3 || (marked && was == 1))) ? 2 : marked && near ? 1 : 0;
	/* a part of a world-attached label drawn on its own (2026-12-01): within one of this frame's world-attached draws'
	 * width and touching it above or below -- the chain % under the target's bar, the bar's fill (their offsets have
	 * fractions of their own: no mark) */
	for (k = 0; lvl < 2 && k < wr_ncur; k++) {
		const Wr *r = &wr_cur[k];
		if (r->lvl == 2 && x0 >= r->cx - r->w * 0.5f - 4.0f && x1 <= r->cx + r->w * 0.5f + 4.0f && y0 <= r->cy + r->h * 0.5f + 6.0f && y1 >= r->cy - r->h * 0.5f - 6.0f) lvl = 2;
	}
	if (lvl && wr_ncur < WR_MAX) { Wr r = {cx, cy, w, h, lvl}; wr_cur[wr_ncur++] = r; }
	return lvl == 2;
}
static int gui_xform(int kind, const u32 *a) {
	static int hud_on = -1, pct = 100;
	static unsigned g;
	static u32 nsaid;
	float *c = dev.vsf, cw = 1280.0f, ch = 720.0f, e = 0.0f, s, x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f, xy[2], cx, cy, ax, ay, tx, ty, keep[16];
	Obj *vs, *decl, *vb = 0;
	u32 nv, stride, k, flag = M32(UW_FLAG);
	unsigned long long src;
	int pos, frac = 0, battle, field, cut, sub, atb, off, icon, psb, ps, intel;
	static unsigned long long ps_frame; /* (dev.frames + 1 when a Paradigm Shift row banner was last drawn) */
	if (hud_on < 0 || XRC_ENV_CHANGED(g)) {
		const char *p = xrc_getenv("XRC_GUI_SCALE");
		hud_on = xrc_uw_hud_on();
		pct = p ? atoi(p) : 100;
		if (pct < 50) pct = 50; else if (pct > 200) pct = 200;
	}
	if (!d3_be) return 0;
	cut = cs_frame && dev.frames <= cs_frame + 30; /* (a movie) */
	battle = !cut && bt_frame && dev.frames <= bt_frame + 2; /* (the battle HUD's update ran: ovr_game.c bt_update, 00c09f80 -- every frame the HUD is up) */
	field = !cut && !battle && fd_frame && dev.frames <= fd_frame + 8 && !(gm_frame && dev.frames <= gm_frame + 8);
	cut = cut || (!battle && !field && !(gm_frame && dev.frames <= gm_frame + 8)); /* (a movie or a real-time scene: its subtitles alone) */
	{ static unsigned long long said; if (said != dev.frames) { said = dev.frames; TR("xrc: tr: f%llu   gui: gates: movie %llu battle %llu field %llu menu %llu update %llu\n", dev.frames, cs_frame, btl_frame, fd_frame, gm_frame, bt_frame); } }
	if (flag == 1 && battle && hud_on) memcpy(&cw, xrc_mem + UW_FLAG + 0x10, 4), e = (cw - 1280.0f) * 0.5f; /* UW_CANVAS */
	else if (flag == 1) memcpy(&cw, xrc_mem + UW_FLAG + 0x10, 4);
	if (flag == 2) memcpy(&ch, xrc_mem + UW_FLAG + 0x34, 4); /* UW_CANH */
	s = pct * 0.01f;
	off = (pct == 100 && e == 0.0f) || (!battle && (pct == 100 || (!field && !cut))); /* (the field and the scenes: GUI Scale only -- not the main menu) */
#ifdef XRC_NO_TOOLS
	if (off) return 0;
#else
	if (off && !tr_on()) return 0; /* (tracing: the draws left alone are shown too) */
#endif
	if (!(cw >= 1280.0f && cw < 20000.0f && ch >= 720.0f && ch < 20000.0f)) return 0;
	if (!(vs = dev_vs()) || vs->kind != K_VS || !vs->mem || vs->size < 16 || !ui2d_vs(vs)) { TR("xrc: tr: f%llu   gui: not the UI vertex shader (vs %08x)\n", dev.frames, dev.vs); return 0; }
	if (!(decl = dev_decl()) || decl->kind != K_DECL || !decl->mem || (pos = ui2d_pos(decl)) < 0) { TR("xrc: tr: f%llu   gui: not the UI vertex layout\n", dev.frames); return 0; }
	{ float w2 = cw, h2 = ch; if (ui_cam(c, &w2, &h2)) { if (flag == 1) { cw = w2; if (e != 0.0f) e = (cw - 1280.0f) * 0.5f; } } else { TR("xrc: tr: f%llu   gui: not the UI camera: %.5g %.5g %.5g %.3g | %.5g %.5g %.5g %.3g | %.3g %.3g %.3g %.3g | %.5g %.5g %.5g %.5g\n", dev.frames, c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7], c[8], c[9], c[10], c[11], c[12], c[13], c[14], c[15]); return 0; } }
	switch (kind) {
	case 0: nv = prim_verts(a[0], a[2]); stride = dev.stream[0][2]; vb = dev_vb(0); src = (unsigned long long)a[1] * stride; break;
	case 1:
		nv = a[3]; stride = dev.stream[0][2]; vb = dev_vb(0);
		if ((long long)(int)a[1] + a[2] < 0) return 0;
		src = (unsigned long long)((long long)(int)a[1] + a[2]) * stride;
		break;
	case 2: nv = prim_verts(a[0], a[1]); stride = a[3]; src = a[2]; break;
	default: nv = a[2]; stride = a[7]; src = a[6] + (unsigned long long)a[1] * stride; break;
	}
	if (!nv || nv > 65536 || stride < (u32)pos + 8 || stride > 256) return 0;
	if (kind <= 1) {
		if (!vb || vb->kind != K_VB || !vb->mem || (unsigned long long)dev.stream[0][1] + src + (unsigned long long)nv * stride > vb->size) return 0;
		src += (unsigned long long)vb->mem + dev.stream[0][1];
	} else if (!src || src + (unsigned long long)nv * stride > XRC_GUEST_SIZE) return 0;
	for (k = 0; k < nv; k++) {
		memcpy(xy, xrc_mem + src + k * stride + pos, 8);
		if (!(xy[0] == xy[0]) || !(xy[1] == xy[1])) return 0;
		if (xy[0] < x0) x0 = xy[0];
		if (xy[0] > x1) x1 = xy[0];
		if (xy[1] < y0) y0 = xy[1];
		if (xy[1] > y1) y1 = xy[1];
		if (fabsf(xy[0] - floorf(xy[0] + 0.5f)) > 0.01f || fabsf(xy[1] - floorf(xy[1] + 0.5f)) > 0.01f) frac = 1;
	}
	atb = battle && y0 >= 440.0f && y1 <= 560.0f && y1 - y0 < 60.0f; /* (the ATB row: its bar is 1080 wide) */
	/* the Paradigm Shift screen (2026-12-01, user's trace at 21:9): a row per party member under the paradigm list, each on
	 * a banner (12 vertices, 905 x 42: 326..1231 / 356..1261 / 386..1291, y 521 / 571 / 621) -- taken for a full-screen
	 * draw and left, while what is on it went three ways (the ATB band's rule left, a middle 640, past 700 right). While
	 * the screen is up (a banner this frame or the one before), its lower half goes two ways, each kept whole: the paradigm
	 * list (and its pointer, all left of 324) left with the paradigm box, the rows (banners, portraits, names, HP -- 326 and
	 * on) right, against the screen's right edge (the user's wish) */
	psb = battle && nv == 12 && x1 - x0 >= 880.0f && x1 - x0 <= 930.0f && y1 - y0 >= 36.0f && y1 - y0 <= 48.0f && y0 >= 440.0f && y1 <= 720.0f;
	if (psb) ps_frame = dev.frames + 1;
	ps = battle && ps_frame && dev.frames <= ps_frame && (psb || (y0 + y1) * 0.5f >= 360.0f);
	{ /* the battle's pause screen (2026-12-01, user's trace: 0 then 1, "Are you sure you wish to retry?" at 21:9): drawn
	   * over the HUD, after its "PAUSED" bar (42 vertices, x 144..1132, y 319..335 -- a full-screen draw, left as it is); its
	   * menu and the retry box went with the battle rules (their middle in the ATB band: left), part of the box not -- split.
	   * Everything after the bar in that frame stays where the game puts it: centred, as the bar */
		static unsigned long long pz_frame; /* (dev.frames + 1 when the bar was drawn) */
		if (battle && nv == 42 && x0 >= 130.0f && x0 <= 160.0f && x1 >= 1115.0f && x1 <= 1150.0f && y0 >= 305.0f && y1 <= 350.0f && y1 - y0 < 30.0f) pz_frame = dev.frames + 1;
		else if (battle && pz_frame == dev.frames + 1) { TR("xrc: tr: f%llu   gui: pause screen, left (x %.0f..%.0f, y %.0f..%.0f)\n", dev.frames, x0, x1, y0, y1); return 0; }
	}
	{ /* the battle results (2026-12-04, issue #57: at GUI Scale under 100 its stats shrank to the middle -- the field's rule
	   * -- while its full-width bands stayed): its header and footer bars (18 vertices, 42 high, 1663 wide from x -280 / -70)
	   * are drawn every frame it is up, after the rest -- that frame and the next left as the game draws them (the field and
	   * scenes only: not a battle's HUD) */
		if (!battle && nv == 18 && y1 - y0 >= 36.0f && y1 - y0 <= 48.0f && x0 < 0.0f && x1 - x0 >= 1600.0f) gui_rs_frame = dev.frames + 1;
		if (!battle && gui_rs_frame && dev.frames <= gui_rs_frame) { TR("xrc: tr: f%llu   gui: results screen, left (x %.0f..%.0f, y %.0f..%.0f)\n", dev.frames, x0, x1, y0, y1); return 0; }
	}
	{ /* the enemy intel screen (2026-12-07, Libra's scan -- C / R1 in a battle -- at 64:27): its 8th vulnerability row (y 450..486)
	   * went left with the ATB band's rule while the 7 above went right, its Notes text left of its frame. Drawn after its
	   * target rings (48 vertices, square, about the screen's centre, 528..768 wide as they open): the draws after them that
	   * frame go by panel -- the left half's left, the right half's right, what spans the middle (the Notes) where it is */
		static unsigned long long li_frame; /* (dev.frames + 1 when a ring was drawn) */
		if (battle && nv == 48 && fabsf((x0 + x1) * 0.5f - 640.0f) < 4.0f && fabsf((y0 + y1) * 0.5f - 360.0f) < 4.0f && fabsf((x1 - x0) - (y1 - y0)) < 4.0f && x1 - x0 >= 200.0f) li_frame = dev.frames + 1;
		intel = battle && li_frame == dev.frames + 1;
	}
	if (off) { TR("xrc: tr: f%llu   gui: off (x %.0f..%.0f, y %.0f..%.0f)\n", dev.frames, x0, x1, y0, y1); return 0; }
	/* (2026-12-07, a summon's Gestalt HUD: its gauge dial's outer ring, pulsing to 548 high from y 381, and the line under
	 * "GESTALT MODE", x -442..525, are not full-screen -- in a battle, what starts below 300 or ends left of the middle
	 * goes with the rules below, with the dial and the label they belong to) */
	if ((x1 - x0 >= 900.0f && !atb && !psb && !(battle && x1 < 640.0f)) || (y1 - y0 >= 500.0f && !(battle && y0 >= 300.0f))) { TR("xrc: tr: f%llu   gui: full-screen, left (%u verts, x %.0f..%.0f, y %.0f..%.0f)\n", dev.frames, nv, x0, x1, y0, y1); return 0; } /* (full-screen: backgrounds, fades, edge lines) */
	cx = (x0 + x1) * 0.5f; cy = (y0 + y1) * 0.5f;
	/* subtitles: centred, ending in the bottom sixth -- in a scene (a movie, a real-time scene) nothing else is (not the title
	 * screen, its dialogs, Now Loading); in the field about the bottom too (not the screen's centre, as its menus) */
	sub = !battle && y1 >= 600.0f && y0 >= 420.0f && fabsf(cx - 640.0f) <= 24.0f; /* (by their bottom: lines are added above) */
	if (cut && !sub) { TR("xrc: tr: f%llu   gui: scene draw, left (x %.0f..%.0f, y %.0f..%.0f)\n", dev.frames, x0, x1, y0, y1); return 0; }
	memcpy(xy, xrc_mem + src + pos, 8); /* (the first vertex: marked? -- pj_mark) */
	{ int mk = frac ? pj_marked(xy[0]) | pj_marked(xy[1]) << 1 : 0, nr = mk && pj_near(x0, x1, y0, y1);
	  if (world_attached(frac, mk, nr, x0, x1, y0, y1)) { TR("xrc: tr: f%llu   gui: world-attached, left (x %.0f..%.0f, y %.0f..%.0f; marked %d near %d)\n", dev.frames, x0, x1, y0, y1, mk, nr); return 0; }
	  if (mk) TR("xrc: tr: f%llu   gui: marked (near %d), not yet world-attached (x %.0f..%.0f, y %.0f..%.0f)\n", dev.frames, nr, x0, x1, y0, y1); }
#ifndef XRC_NO_TOOLS
	if (frac && pj_near(x0, x1, y0, y1)) { float qx = 0, qy = 0; u32 qr = 0; pj_nearest((x0 + x1) * 0.5f, (y0 + y1) * 0.5f, &qx, &qy, &qr); TR("xrc: tr: f%llu   gui: near a point, unmarked (first %.4f,%.4f; x %.0f..%.0f, y %.0f..%.0f; nearest %08x %.1f,%.1f)\n", dev.frames, (double)xy[0], (double)xy[1], x0, x1, y0, y1, qr, (double)qx, (double)qy); }
#endif
	if (battle) {
		/* by panel, not by each draw's middle (2026-12-01: the ATB's queued commands went three ways -- left, middle,
		 * right -- and a gauge or a help line whose middle crossed a threshold as it grew jumped by E): the paradigm box
		 * and the ATB row (bar and slots, y 440..545 in the middle) with the command menu on the left; what starts right
		 * of 700 (the party) on the right; what starts left of 300 (and ends before 900) or ends left of 580 on the left; the rest by its middle.
		 * In the ATB band, what ends right of 1010 (2026-12-07: a summon's "<Eidolon> / GESTALT MODE" banner, x 856..1382 --
		 * the ATB's parts end by 1004) goes right, with the party it belongs to */
		{ int ix = (int)floorf(x0 + 0.5f), m = ((ix - 760) % 30 + 30) % 30; /* (the party's status icons: 30-pixel squares in a row leftwards from the party panel's 760 + 30 a row -- right) */
		  icon = y0 >= 560.0f && x0 >= 400.0f && x1 - x0 >= 26.0f && x1 - x0 <= 34.0f && y1 - y0 >= 26.0f && y1 - y0 <= 34.0f && m <= 1; }
		{ static float ir[48][4]; static int in; static unsigned long long irf; int q; /* (and what is drawn inside one of this frame's icons: their arrows, timers) */
		  if (irf != dev.frames) irf = dev.frames, in = 0;
		  if (icon && in < 48) ir[in][0] = x0, ir[in][1] = x1, ir[in][2] = y0, ir[in][3] = y1, in++;
		  for (q = 0; !icon && q < in; q++) icon = x0 >= ir[q][0] - 2.0f && x1 <= ir[q][1] + 2.0f && y0 >= ir[q][2] - 2.0f && y1 <= ir[q][3] + 2.0f; }
		ax = intel ? (x1 <= 640.0f ? 0.0f : x0 >= 640.0f ? 1280.0f : 640.0f) : ps ? (x0 >= 324.0f ? 1280.0f : 0.0f) : icon ? 1280.0f : cy >= 440.0f && cy < 545.0f && x1 > 1010.0f ? 1280.0f : (cy >= 440.0f && cy < 545.0f) || (x0 < 300.0f && x1 < 900.0f) || x1 <= 580.0f ? 0.0f : x0 >= 700.0f ? 1280.0f : cx < 540.0f ? 0.0f : cx > 740.0f ? 1280.0f : 640.0f;
		ay = ax == 640.0f && cy > 240.0f && cy < 480.0f ? 360.0f : cy < 360.0f ? 0.0f : 720.0f; /* (the middle of the screen: about its centre -- the battle's opening zoom) */
		tx = ax * (1.0f - s) + (ax == 0.0f ? -e : ax == 1280.0f ? e : 0.0f);
	} else if (sub) {
		ax = 640.0f; ay = 720.0f;
		if (s > 1.0f && (x1 - x0) * s > 1260.0f) s = fmaxf(1.0f, 1260.0f / (x1 - x0)); /* (a long line, larger: kept on the screen) */
		tx = ax * (1.0f - s);
	} else {
		if (x1 < 320.0f || x0 > 960.0f) return 0; /* (the field: only what reaches the middle half -- the centred menus, the prompts) */
		ax = 640.0f; ay = 360.0f;
		tx = ax * (1.0f - s);
	}
	ty = ay * (1.0f - s);
	if (s == 1.0f && tx == 0.0f) return 0;
	memcpy(keep, c, sizeof keep);
	/* (the move made after the projection: an NDC offset times each vertex's w -- the same as moving x and y for the flat
	 * UI camera, w = c15; 2026-12-07: a summon's Gestalt gauge is a UI draw with depth, w = z + c15 (c8-c11 0 0 1 1),
	 * and moved before the projection it fell behind its labels by its depth) */
	{ float dxn = (tx * keep[0] + ty * keep[4]) / keep[15], dyn = (tx * keep[1] + ty * keep[5]) / keep[15];
	  for (k = 0; k < 4; k++) { c[k] = keep[k] * s; c[4 + k] = keep[4 + k] * s; }
	  for (k = 0; k < 4; k++) { c[4 * k] += dxn * c[4 * k + 3]; c[4 * k + 1] += dyn * c[4 * k + 3]; } }
	TR("xrc: tr: f%llu   gui: %s x %.2f about %.0f,%.0f, %+.0f (x %.0f..%.0f, y %.0f..%.0f)\n", dev.frames, intel ? "intel" : battle ? "battle" : sub ? "subtitle" : "field", (double)s, ax, ay, (double)(tx - ax * (1.0f - s)), x0, x1, y0, y1);
	if (nsaid < 2) { nsaid++; xrc_log("xrc: d3d9: %s GUI draw x %.2f about %.0f,%.0f, moved %+.0f (x %.0f..%.0f, frame %llu)\n", battle ? "a battle" : sub ? "a subtitle" : "a field", (double)s, ax, ay, (double)(tx - ax * (1.0f - s)), x0, x1, dev.frames); }
	/* a scissor the game gives in the 1280 x 720 layout's pixels (2026-12-07: the Gestalt gauge's needle, clipped to its
	 * dial -- 104,457..251,604, clamped to the back buffer -- a retail bug at any size but 720p, as the enemy intel's Notes
	 * were): a rect less than the viewport that the draw overlaps in layout pixels is moved and scaled with the draw (the
	 * needle turns: its middle can lie outside); an edge at the back buffer's (clamped) taken as the draw's own. (The intel
	 * screen's Notes rect, already in the screen's pixels -- ultrawide.s c_94c934 --: left.) */
	if (dev.rs[174] && flag == 1 && dev.vp[2] && dev.vp[3]) {
		float sx = (float)dev.vp[2] / cw, sy = (float)dev.vp[3] / 720.0f, ox = (cw - 1280.0f) * 0.5f, r[4], mx = (x0 + x1) * 0.5f, my = (y0 + y1) * 0.5f;
		float smx = (mx * s + tx + ox) * sx, smy = (my * s + ty) * sy;
		int keep_sc[4], k2;
		memcpy(keep_sc, dev.scissor, 16);
		for (k2 = 0; k2 < 4; k2++) r[k2] = (float)keep_sc[k2];
		(void)mx; (void)my; (void)smx; (void)smy;
		if (!intel && x1 > r[0] && x0 < r[2] && y1 > r[1] && y0 < r[3] && (r[0] > 0.0f || r[1] > 0.0f || r[2] < (float)dev.vp[2] || r[3] < (float)dev.vp[3])) {
			int ns[4];
			if (r[2] >= (float)dev.vp[2]) r[2] = x1;
			if (r[3] >= (float)dev.vp[3]) r[3] = y1;
			ns[0] = (int)floorf((r[0] * s + tx + ox) * sx); ns[1] = (int)floorf((r[1] * s + ty) * sy);
			ns[2] = (int)ceilf((r[2] * s + tx + ox) * sx); ns[3] = (int)ceilf((r[3] * s + ty) * sy);
			for (k2 = 0; k2 < 4; k2++) { int lim = (int)(k2 & 1 ? dev.vp[3] : dev.vp[2]); if (ns[k2] < 0) ns[k2] = 0; if (ns[k2] > lim) ns[k2] = lim; }
			memcpy(dev.scissor, ns, 16);
			TR("xrc: tr: f%llu   gui: scissor %d,%d-%d,%d (layout pixels) -> %d,%d-%d,%d\n", dev.frames, keep_sc[0], keep_sc[1], keep_sc[2], keep_sc[3], ns[0], ns[1], ns[2], ns[3]);
			d3_be->draw(kind, a);
			memcpy(dev.scissor, keep_sc, 16);
			memcpy(c, keep, sizeof keep);
			return 1;
		}
	}
	d3_be->draw(kind, a);
	memcpy(c, keep, sizeof keep);
	return 1;
}
/* The main menu at an ultrawide (2026-12-07, issue #60: "Menu Screen (Behavior in Official Steam Port)"): laid out as the
 * official port lays it out, no pillarbox -- the backdrop filling the screen, the full-width bands (the help line's, the
 * party bar's, the footer's) out to the screen's edges, the left column (the menu list and its label, the Status
 * screen's character panel) against the left edge, the right one (Role Summary, Resistances) against the right edge,
 * the footer's clock and gil left and its button prompts right; the middle (the help text, the party's portraits and
 * their Party Status label, the bars' captions) stays in the middle. The 2D canvas (UW_CANVAS, 720 x aspect) is wider
 * than the 1280 x 720 layout by 2E (E = (UW_CANVAS - 1280) / 2), so: the backdrop -- the cloud board (a model with
 * a 2D projection: c8-c11 x and y scales only, x 750 of w 853, short of the edges) and the Status screen's full-screen
 * picture (a UI draw 0..1280 x 0..720) -- scaled by UW_CANVAS / 1280 about the middle; a UI draw's vertices on its
 * edges (x 0, 1280) moved out by E; the columns moved by E. Which column (the user's Steam screenshots, the game's own
 * coordinates): left -- ending left of 420, under the header (y 75) and above 560 (the Party Status label, 568, stays);
 * right -- from 760 on, under the header and above 560, unless the party's portraits (480 high, 120..140 wide) are up
 * (their right-hand ones are in the middle); the footer (from 636 down) -- each quad by its middle. While the main
 * menu's update runs (gm_frame), ultrawide (UW_FLAG 1) only. XRC_UW_MENU=0: the old pillarbox (XRC_MENU_PILLARBOX). */
static int uw_menu_on(void) {
	static int on = -1;
	static unsigned g;
	if (on < 0 || XRC_ENV_CHANGED(g)) { const char *e = xrc_getenv("XRC_UW_MENU"); on = !(e && *e == '0'); }
	return on;
}
static int uw_menu_active(float *cw) {
	unsigned long long m = gm_frame;
	if (M32(UW_FLAG) != 1 || !m || dev.frames > m + 4 || !uw_menu_on()) return 0;
	memcpy(cw, xrc_mem + UW_FLAG + 0x10, 4); /* UW_CANVAS */
	return *cw > 1290.0f && *cw < 20000.0f;
}
#define MU_MAX (256u * 1024u)
static unsigned long long mu_open; /* (menu_uw: ms when the menu opened) */
static int mu_opening;
static unsigned long long mu_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (unsigned long long)t.tv_sec * 1000 + (unsigned long long)t.tv_nsec / 1000000; }
static int menu_uw(int kind, const u32 *a) {
	static u32 buf, nsaid;
	static unsigned long long pt_frame; /* (dev.frames + 1 when the party's portraits were last drawn) */
	static float pr[2][8][4]; /* (the party's portraits, x0 x1 y0 y1: this frame's, the last frame's) */
	static int prn[2];
	static unsigned long long prf;
	float *c = dev.vsf, cw, e, k, x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f, xy[2], keep[16];
	Obj *vs, *decl, *vb = 0;
	u32 np, nv, min = 0, stride, i, j, q, b[8] = {0};
	unsigned long long src;
	int pos, m, party, cols, any = 0, in_pt = 0;
	float ec; /* (the columns' and footer's shift: e, but none past 32:9 -- below) */
	if (!d3_be || !uw_menu_active(&cw)) return 0;
	e = (cw - 1280.0f) * 0.5f; k = cw / 1280.0f;
	if (!(vs = dev_vs()) || vs->kind != K_VS || !vs->mem || vs->size < 16) return 0;
	if (!ui2d_vs(vs)) { /* (the grey board and its clouds: c8-c11 a projection of x and y scales alone) */
		const float *p = c + 32;
		if (!(p[0] >= 50.0f && p[5] >= 50.0f && p[1] == 0.0f && p[2] == 0.0f && p[3] == 0.0f && p[4] == 0.0f && p[6] == 0.0f && p[7] == 0.0f &&
		      p[8] == 0.0f && p[9] == 0.0f && p[12] == 0.0f && p[13] == 0.0f && p[15] > 0.0f)) return 0;
		memcpy(keep, c + 32, 8 * 4);
		c[32] = keep[0] * k; c[37] = keep[5] * k;
		if (p[10] == 0.0f && p[11] == 0.0f) c[32] *= 1.12f, c[37] *= 1.12f; /* (the grey board, a flat fill: k alone left a strip at the edges) */
		if (nsaid < 2) { nsaid++; xrc_log("xrc: d3d9: ultrawide menu: the backdrop scaled %.3f (frame %llu)\n", (double)k, dev.frames); }
		TR("xrc: tr: f%llu   menu: backdrop x %.3f\n", dev.frames, (double)k);
		d3_be->draw(kind, a);
		memcpy(c + 32, keep, 8 * 4);
		return 1;
	}
	if (!(decl = dev_decl()) || decl->kind != K_DECL || !decl->mem || (pos = ui2d_pos(decl)) < 0) return 0;
	{ float h = 720.0f; if (!ui_cam(c, &cw, &h)) return 0; e = (cw - 1280.0f) * 0.5f; k = cw / 1280.0f; } /* (the canvas the camera shows) */
	/* (2026-12-20, WhiteRecomp #69 at 48:9 -- three monitors: the Status screen's columns and the footer at the outer edges, on
	 * the side monitors. Past 32:9 (a canvas over 2600 wide at 720: 48:9 is 3840) they stay where 16:9 has them, on the middle
	 * monitor -- what the request asked of 48:9 ("HUD centering"); the backdrop and the bands still fill every monitor) */
	ec = cw > 2600.0f ? 0.0f : e;
	switch (kind) {
	case 0: np = a[2]; nv = prim_verts(a[0], np); stride = dev.stream[0][2]; vb = dev_vb(0); src = (unsigned long long)a[1] * stride; break;
	case 1:
		np = a[5]; nv = a[3]; min = a[2]; stride = dev.stream[0][2]; vb = dev_vb(0);
		if ((long long)(int)a[1] + a[2] < 0) return 0;
		src = (unsigned long long)((long long)(int)a[1] + a[2]) * stride;
		break;
	case 2: np = a[1]; nv = prim_verts(a[0], np); stride = a[3]; src = a[2]; break;
	default: np = a[3]; nv = a[2]; min = a[1]; stride = a[7]; src = a[6] + (unsigned long long)min * stride; break;
	}
	if (!np || !nv || nv > 65536 || stride < (u32)pos + 8 || stride > 256 || ((unsigned long long)min + nv) * stride > MU_MAX) return 0;
	if (kind <= 1) {
		if (!vb || vb->kind != K_VB || !vb->mem || (unsigned long long)dev.stream[0][1] + src + (unsigned long long)nv * stride > vb->size) return 0;
		src += (unsigned long long)vb->mem + dev.stream[0][1];
	} else if (!src || src + (unsigned long long)nv * stride > XRC_GUEST_SIZE) return 0;
	for (i = 0; i < nv; i++) {
		memcpy(xy, xrc_mem + src + i * stride + pos, 8);
		if (!(xy[0] == xy[0]) || !(xy[1] == xy[1])) return 0;
		if (xy[0] < x0) x0 = xy[0];
		if (xy[0] > x1) x1 = xy[0];
		if (xy[1] < y0) y0 = xy[1];
		if (xy[1] > y1) y1 = xy[1];
	}
	if (prf != dev.frames) { memcpy(pr[1], pr[0], sizeof pr[0]); prn[1] = prf + 1 == dev.frames ? prn[0] : 0; prn[0] = 0; prf = dev.frames; }
	if (y1 - y0 >= 400.0f && x1 - x0 >= 110.0f && x1 - x0 <= 150.0f) { /* (a portrait) */
		pt_frame = dev.frames + 1;
		if (prn[0] < 8) pr[0][prn[0]][0] = x0, pr[0][prn[0]][1] = x1, pr[0][prn[0]][2] = y0, pr[0][prn[0]][3] = y1, prn[0]++;
	}
	party = pt_frame && dev.frames <= pt_frame;
	{ /* (2026-12-27, issue #101) The menu opening: the columns at the edges from its first frame, before the portraits tell the top
	   * screen. A sub-screen: its rows where they belong from their first frame -- the top screen's portraits are still leaving then, and
	   * for those 0.4 s its short labels stood at the edge, its long ones and its bars did not */
		static unsigned long long lf;
		if (lf != dev.frames) {
			unsigned long long now = mu_ms();
			if (!lf || dev.frames > lf + 8) mu_opening = 1, mu_open = now;
			if (party || gm_screen >= 0 || now - mu_open > 1500) mu_opening = 0;
			lf = dev.frames;
		}
	}
	cols = gm_screen >= 0 ? gm_screen == 1 : party || mu_opening; /* (the columns moved on the top screen (its party portraits up: [menu+0x84] stays set on Paradigms) and Status alone -- the two the user's Steam screenshots show; the
	                                            * other screens' parts are drawn mixed -- a row's name and its values in one draw, prompts split at 640 --:
	                                            * centred as the game lays them out, the backdrop and the bands filling the screen) */
	if (x0 <= 0.5f && x1 >= 1279.5f && y0 <= 0.5f && y1 >= 719.5f) { /* (the backdrop picture, its shading: scaled about the middle) */
		memcpy(keep, c, sizeof keep);
		{ /* (2026-12-27, #101: the screen's own copy -- what the menu fades in over -- is as wide as the screen already: widened alone; scaled
		   * both ways it stood 1.33 times too large at 21:9 while the menu opened) */
			Obj *t = dev_tex(0), *bb = dev.backbuf ? obj_of(dev.backbuf) : 0;
			float ky = k;
			if (t && bb && t->w >= 256 && bb->h && fabsf((float)t->w * (float)bb->h / ((float)t->h * (float)bb->w) - 1.0f) < 0.02f) ky = 1.0f;
			for (i = 0; i < 4; i++) { c[12 + i] = keep[12 + i] + 640.0f * (1.0f - k) * keep[i] + 360.0f * (1.0f - ky) * keep[4 + i]; c[i] = keep[i] * k; c[4 + i] = keep[4 + i] * ky; }
		}
		TR("xrc: tr: f%llu   menu: full-screen x %.3f (x %.0f..%.0f, y %.0f..%.0f)\n", dev.frames, (double)k, x0, x1, y0, y1);
		d3_be->draw(kind, a);
		memcpy(c, keep, sizeof keep);
		return 1;
	}
	if (!buf) buf = xrc_alloc(MU_MAX, 16);
	memcpy(xrc_mem + buf + min * stride, xrc_mem + src, nv * stride);
	{ /* (a draw centred on a portrait stays whole: the hand cursor on one -- 2026-12-15, WhiteRecomp #69 at 21:9 and 48:9: picking a
	   * character on Status, the hand (x 351..406, its edge over the portrait's, 24 vertices: 6-vertex quads taken by 4 below) had
	   * the groups whose middle fell left of the portrait moved with the list, their triangles drawn out into a dark streak across
	   * the gap the moved list left) */
		float mx = (x0 + x1) * 0.5f, my = (y0 + y1) * 0.5f; int f, r;
		for (f = 0; f < 2 && !in_pt; f++) for (r = 0; r < prn[f] && !in_pt; r++) in_pt = mx >= pr[f][r][0] && mx <= pr[f][r][1] && my >= pr[f][r][2] && my <= pr[f][r][3];
	}
	for (q = 0; q < nv; q += 4) { /* (by quads of 4 vertices where the draw is made of them, else the draw whole) */
		u32 n = nv % 4 == 0 ? 4 : nv;
		float qx0 = 1e30f, qx1 = -1e30f, qy0 = 1e30f, qy1 = -1e30f, sh;
		for (j = 0; j < n; j++) {
			memcpy(xy, xrc_mem + src + (q + j) * stride + pos, 8);
			if (xy[0] < qx0) qx0 = xy[0];
			if (xy[0] > qx1) qx1 = xy[0];
			if (xy[1] < qy0) qy0 = xy[1];
			if (xy[1] > qy1) qy1 = xy[1];
		}
		{ float mx = (qx0 + qx1) * 0.5f, my = (qy0 + qy1) * 0.5f; int f, r, in = 0; /* (what is drawn on a portrait -- its HP, the leader's flag -- stays with it) */
		  for (f = 0; f < 2 && !in; f++) for (r = 0; r < prn[f] && !in; r++) in = mx >= pr[f][r][0] && mx <= pr[f][r][1] && my >= pr[f][r][2] && my <= pr[f][r][3];
		  if (in || in_pt) { sh = 0.0f; goto edges; } }
		if (!cols) sh = 0.0f;
		else if (y0 >= 75.0f && y1 <= (gm_screen == 1 && !party ? 600.0f : 560.0f) && x1 <= 420.0f) sh = -ec; /* (the left column: its label, y 83, too; on Status
		    * down to 600: its Passive Abilities list, one draw, ends at y 567 with five -- 2026-12-13 it stayed behind) */
		else if (y0 >= 84.0f && y1 <= 560.0f && x0 >= 760.0f && !party) sh = ec; /* (the right column) */
		else if (y0 >= 636.0f && qx1 - qx0 < 900.0f) sh = (qx0 + qx1) * 0.5f < 640.0f ? -ec : ec; /* (the footer's clock and gil, its prompts) */
		else sh = 0.0f;
		if (sh == 0.0f && (qx1 <= 0.0f || qx0 >= 1280.0f)) sh = qx1 <= 0.0f ? -e : e; /* (wholly off the 16:9 screen -- the menu level left, parked
		    * at x -512..-112 after Paradigms (#48:9 report, 12-14), a list waiting to slide in: off the wider screen too, as at 16:9) */
	edges:
		for (j = 0; j < n; j++) {
			u32 p = buf + (min + q + j) * stride + pos;
			float x, x2;
			memcpy(&x, xrc_mem + p, 4);
			x2 = x + sh;
			if (sh == 0.0f) { if (x <= 0.5f) x2 = x - e; else if (x >= 1279.5f) x2 = x + e; }
			if (x2 != x) { memcpy(xrc_mem + p, &x2, 4); any = 1; }
		}
		if (n == nv) break;
	}
	TR("xrc: tr: f%llu   menu: %s (x %.0f..%.0f, y %.0f..%.0f; screen %d, portraits %d, opening %d, %u vertices)\n", dev.frames, any ? "moved" : "left", x0, x1, y0, y1, gm_screen, party, mu_opening, nv);
	if (!any) return 0;
	if (kind == 0 || kind == 2) { b[0] = a[0]; b[1] = np; b[2] = buf; b[3] = stride; m = 2; }
	else {
		b[0] = a[0]; b[1] = min; b[2] = nv; b[3] = np; b[6] = buf; b[7] = stride; m = 3;
		if (kind == 3) { b[4] = a[4]; b[5] = a[5]; }
		else {
			Obj *ib = dev_ib();
			u32 isz;
			if (!ib || ib->kind != K_IB || !ib->mem) return 0;
			isz = ib->fmt == 102 ? 4 : 2;
			if ((unsigned long long)(a[4] + (unsigned long long)prim_verts(a[0], np)) * isz > ib->size) return 0;
			b[4] = ib->mem + a[4] * isz; b[5] = ib->fmt == 102 ? 102 : 101;
		}
	}
	d3_be->draw(m, b);
	return 1;
}
#ifndef XRC_NO_TOOLS
/* XRC_D3D_OBJ_CHECK=1: Dev's Obj caches checked against obj_of of their pointers at every draw (the first 32 that
 * differ logged, "xrc: d3d9: obj cache:") */
static void ocache_check(void) {
	static int on = -1;
	static unsigned nbad;
	int k;
	if (on < 0) on = xrc_tool_env("XRC_D3D_OBJ_CHECK") && *xrc_tool_env("XRC_D3D_OBJ_CHECK") == '1';
	if (!on) return;
#define OC(name_, k_, g_, o_) do { Obj *w_ = obj_of(g_); if (w_ != (o_) && nbad++ < 32) xrc_log("xrc: d3d9: obj cache: %s[%d] %08x cached %p, obj_of %p (frame %llu)\n", name_, k_, g_, (void *)(o_), (void *)w_, dev.frames); } while (0)
	for (k = 0; k < 4; k++) OC("rt", k, dev.rt[k], dev.rto[k]);
	OC("ds", 0, dev.ds, dev.dso);
	for (k = 0; k < 32; k++) OC("tex", k, dev.tex[k], dev.texo[k]);
	for (k = 0; k < 16; k++) OC("stream", k, dev.stream[k][0], dev.vbo[k]);
	OC("ib", 0, dev.ib, dev.ibo); OC("decl", 0, dev.decl, dev.declo); OC("vs", 0, dev.vs, dev.vso); OC("ps", 0, dev.ps, dev.pso);
#undef OC
}
#else
#define ocache_check() do { } while (0)
#endif
/* the draws: counted, surveyed (XRC_D3D_SURVEY), drawn by the backend */
static void draw(XCtx *c, int kind, int n) {
	u32 a[8] = {0}, k; /* (zeros past the method's own arguments: the backend reads a fixed set) */
	for (k = 0; k < (u32)n - 1 && k < 8; k++) a[k] = A(k + 1);
	ndraws++;
	ocache_check();
	if (survey_dir()) survey_draw(kind, a[0]);
#ifndef XRC_NO_TOOLS
	dt_draw(c);
#endif
	sh_draw(kind, a);
	tr_draw(kind, a);
	if (rb_ring(kind, a)) return;
	if (menu_uw(kind, a)) return; /* (before ui_edges: the menu's full-screen pictures scaled, not stretched) */
	if (ui_edges(kind, a)) return;
	if (gui_xform(kind, a)) return;
	if (d3_be) d3_be->draw(kind, a);
}
static void v_DrawPrimitive(XCtx *c) { draw(c, 0, 4); RET(D3D_OK, 4); }
static void v_DrawIndexedPrimitive(XCtx *c) { draw(c, 1, 7); RET(D3D_OK, 7); }
/* FF13's screen-effect quads (FF13Fix's "misaligned screen effects" fix, github.com/rebtd7/FF13Fix): a DrawPrimitiveUP
 * fan of two (xyz + uv, stride 20) whose corners carry D3D9's half-pixel offset for 1280x720 -- (+-1 - 1/1280, +-1 +
 * 1/720), whatever the resolution. At 2560x1440 that is a whole pixel: the uvs land exactly on the texel edges of a
 * full-size image, and each of the fan's two triangles rounds them its own way -- a static line from the top-left
 * corner to the bottom-right (the retail game's 1440p bug, DXVK issue 1854; 2561x1440 hid it); at 1080p the effects are
 * a quarter pixel off. The corners are given the offset of the game's internal resolution ([026e5168] / [026e516c],
 * as FF13Fix does); at 1280x720 that is the game's own. XRC_FF13_QUAD_FIX=0: off. */
static const float quad720[20] = {-1.0f - 1.0f / 1280.0f, 1.0f + 1.0f / 720.0f,  0.0f, 0.0f, 0.0f,
                                  1.0f - 1.0f / 1280.0f,  1.0f + 1.0f / 720.0f,  0.0f, 1.0f, 0.0f,
                                  1.0f - 1.0f / 1280.0f,  -1.0f + 1.0f / 720.0f, 0.0f, 1.0f, 1.0f,
                                  -1.0f - 1.0f / 1280.0f, -1.0f + 1.0f / 720.0f, 0.0f, 0.0f, 1.0f};
static u32 quad_fixed(u32 type, u32 np, u32 data, u32 stride) {
	static int on = -1;
	static u32 buf, said;
	float v[20];
	u32 w, h, k;
	if (type != 6 || np != 2 || stride != 20 || !data) return 0; /* (D3DPT_TRIANGLEFAN) */
	if (on < 0) on = !(xrc_getenv("XRC_FF13_QUAD_FIX") && !atoi(xrc_getenv("XRC_FF13_QUAD_FIX")));
	w = M32(0x026e5168u); h = M32(0x026e516cu);
	if (!on || w < 16 || h < 16 || w > 16384 || h > 16384 || (w == 1280 && h == 720)) return 0;
	memcpy(v, xrc_mem + data, sizeof v);
	for (k = 0; k < 20; k++) if (!(fabsf(v[k] - quad720[k]) <= 1e-6f)) return 0;
	for (k = 0; k < 4; k++) {
		v[k * 5] = (k == 0 || k == 3 ? -1.0f : 1.0f) - 1.0f / (float)w;
		v[k * 5 + 1] = (k < 2 ? 1.0f : -1.0f) + 1.0f / (float)h;
	}
	if (!buf) buf = xrc_alloc(sizeof v, 16);
	memcpy(xrc_mem + buf, v, sizeof v); /* (the draw copies it at once, as it does the game's own -- on its stack) */
	if (!said++) xrc_log("xrc: d3d9: the game's screen-effect quads given the half-pixel offset of %ux%u (theirs: 1280x720's; first into a %ux%u viewport)\n", w, h, dev.vp[2], dev.vp[3]);
	return buf;
}
/* The movies' edges (2026-11-30: "with Bink2 decoding, right and bottom edge 1px artifacts render during FMVs" -- the
 * retail game's own above 720p). The movie is a DrawPrimitiveUP fan (xyz + uv, stride 20) with the movie pixel shader
 * (movie_shader_colors: o->uichk 5), its corners given 1280x720's half-pixel offset whatever the resolution, its uvs the
 * picture's part of the planes (1280x720 of Bink's 1280x736 buffers: v to 0.9783). Above 720p the last column and row
 * are left partly uncovered, and the pixels there sample past the picture -- into the padding rows below it, into the
 * left column across the right edge. Here: the corners snapped to whole pixels of the viewport (its own half-pixel
 * offset), and the uvs so that the outermost pixels' centres sample the outermost texels' centres (the picture
 * stretched by a texel: nothing outside it is ever filtered in). At 1280x720 the game's own. XRC_MOVIE_EDGE_FIX=0: off. */
volatile unsigned xrc_movie_draws; /* (the movie quads drawn: vk_d3d9.c pic_setup) */
static u32 movie_quad(u32 type, u32 np, u32 data, u32 stride) {
	static int on = -1;
	static u32 buf, said;
	float v[20], x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f, u0 = 1e30f, u1 = -1e30f, t0 = 1e30f, t1 = -1e30f;
	float W = (float)dev.vp[2], H = (float)dev.vp[3], ex0, ex1, ey0, ey1, cw, ch, su0, su1, sv0, sv1;
	Obj *ps = dev.pso, *tx = dev.texo[0];
	u32 k;
	if (type != 6 || np != 2 || stride != 20 || !data || !ps || ps->kind != K_PS || ps->uichk != 5) return 0;
	xrc_movie_draws++; /* (a movie on the screen: the game's picture adjustment left off -- vk_d3d9.c pic_setup) */
	if (on < 0) on = !(xrc_getenv("XRC_MOVIE_EDGE_FIX") && !atoi(xrc_getenv("XRC_MOVIE_EDGE_FIX")));
	if (!on || !tx || tx->w < 16 || tx->h < 16 || W < 16.0f || H < 16.0f) return 0;
	memcpy(v, xrc_mem + data, sizeof v);
	for (k = 0; k < 4; k++) {
		float *p = v + 5 * k;
		if (!(p[0] == p[0] && p[1] == p[1] && p[3] == p[3] && p[4] == p[4])) return 0;
		if (p[0] < x0) x0 = p[0]; if (p[0] > x1) x1 = p[0];
		if (p[1] < y0) y0 = p[1]; if (p[1] > y1) y1 = p[1];
		if (p[3] < u0) u0 = p[3]; if (p[3] > u1) u1 = p[3];
		if (p[4] < t0) t0 = p[4]; if (p[4] > t1) t1 = p[4];
	}
	if (!(x1 - x0 > 0.1f && y1 - y0 > 0.1f && u1 - u0 > 0.01f && t1 - t0 > 0.01f)) return 0;
	/* the edges in pixels (x right, y down), the 720p half-pixel taken back (half of W / 1280 pixels), to whole pixels */
	ex0 = floorf((x0 + 1.0f) * 0.5f * W + 0.5f * W / 1280.0f + 0.5f); ex1 = floorf((x1 + 1.0f) * 0.5f * W + 0.5f * W / 1280.0f + 0.5f);
	ey0 = floorf((1.0f - y1) * 0.5f * H + 0.5f * H / 720.0f + 0.5f); ey1 = floorf((1.0f - y0) * 0.5f * H + 0.5f * H / 720.0f + 0.5f);
	if (!(ex1 - ex0 >= 2.0f && ey1 - ey0 >= 2.0f)) return 0;
	/* the picture in texels; its outermost texels' centres on the outermost pixels' centres */
	cw = (u1 - u0) * (float)tx->w; ch = (t1 - t0) * (float)tx->h;
	if (cw < 2.0f || ch < 2.0f) return 0;
	su0 = 0.5f - 0.5f * (cw - 1.0f) / (ex1 - ex0 - 1.0f); su1 = 0.5f + (ex1 - ex0 - 0.5f) * (cw - 1.0f) / (ex1 - ex0 - 1.0f);
	sv0 = 0.5f - 0.5f * (ch - 1.0f) / (ey1 - ey0 - 1.0f); sv1 = 0.5f + (ey1 - ey0 - 0.5f) * (ch - 1.0f) / (ey1 - ey0 - 1.0f);
	for (k = 0; k < 4; k++) {
		float *p = v + 5 * k;
		int right = p[0] > (x0 + x1) * 0.5f, bottom = p[1] < (y0 + y1) * 0.5f;
		p[0] = (right ? ex1 : ex0) / W * 2.0f - 1.0f - 1.0f / W; /* (D3D9's half-pixel offset for this viewport) */
		p[1] = 1.0f - (bottom ? ey1 : ey0) / H * 2.0f + 1.0f / H;
		p[3] = u0 + ((p[3] > (u0 + u1) * 0.5f) ? su1 : su0) / (float)tx->w;
		p[4] = t0 + ((p[4] > (t0 + t1) * 0.5f) ? sv1 : sv0) / (float)tx->h;
	}
	if (!buf) buf = xrc_alloc(sizeof v, 16);
	memcpy(xrc_mem + buf, v, sizeof v);
	if (!said++) xrc_log("xrc: d3d9: the movie's edges fitted to %.0fx%.0f (pixels %.0f..%.0f x %.0f..%.0f, the picture %.0fx%.0f texels)\n", W, H, ex0, ex1, ey0, ey1, cw, ch);
	return buf;
}
/* the UP draws leave stream 0 unset (and DrawIndexedPrimitiveUP the indices), as the real ones do */
static void v_DrawPrimitiveUP(XCtx *c) {
	u32 q;
#ifndef XRC_NO_TOOLS
	{ /* XRC_TRACE_UP=1 (tools): each distinct small UP draw (its vertices and caller), once */
		static int on = -1;
		static unsigned long long seen[512];
		static u32 nseen;
		if (on < 0) on = xrc_tool_env("XRC_TRACE_UP") != 0;
		if (on && A(3)) {
			u32 type = A(1), np = A(2), stride = A(4), nv = type == 4 ? np * 3 : type == 5 || type == 6 ? np + 2 : 0, k, j, nf = stride / 4 < 8 ? stride / 4 : 8;
			unsigned long long hs = 1469598103934665603ull ^ M32(c->esp);
			if (nv && nv <= 6) {
				for (k = 0; k < nv * stride; k++) hs = (hs ^ xrc_mem[A(3) + k]) * 1099511628211ull;
				for (k = 0; k < nseen && seen[k] != hs; k++) {}
				if (k == nseen && nseen < 512) {
					seen[nseen++] = hs;
					fprintf(stderr, "xrc: up: frame %llu ra %08x/%08x type %u np %u stride %u vp %u,%u %ux%u rt0 %08x:", dev.frames, M32(c->esp), M32(c->ebp + 4), type, np, stride, dev.vp[0], dev.vp[1], dev.vp[2], dev.vp[3], dev.rt[0]);
					for (k = 0; k < nv; k++) { fprintf(stderr, " ("); for (j = 0; j < nf; j++) { float f; memcpy(&f, xrc_mem + A(3) + k * stride + j * 4, 4); fprintf(stderr, j ? " %.6g" : "%.6g", f); } fprintf(stderr, ")"); }
					fprintf(stderr, "\n");
				}
			}
		}
	}
#endif
#ifndef XRC_NO_TOOLS
	tr_ra = M32(c->esp);
#endif
	q = quad_fixed(A(1), A(2), A(3), A(4));
	if (!q) q = movie_quad(A(1), A(2), A(3), A(4));
	if (q) {
		u32 a[8] = {A(1), A(2), q, A(4)};
		ndraws++;
		ocache_check();
		tr_draw(2, a);
		if (survey_dir()) survey_draw(2, a[0]);
		if (d3_be) d3_be->draw(2, a);
	} else
		draw(c, 2, 5);
	bind(c, &dev.stream[0][0], &dev.vbo[0], 0); dev.stream[0][1] = dev.stream[0][2] = 0;
	RET(D3D_OK, 5);
}
static void v_DrawIndexedPrimitiveUP(XCtx *c) {
	draw(c, 3, 9);
	bind(c, &dev.stream[0][0], &dev.vbo[0], 0); dev.stream[0][1] = dev.stream[0][2] = 0;
	bind(c, &dev.ib, &dev.ibo, 0);
	RET(D3D_OK, 9);
}
static void v_Clear(XCtx *c) {
	u32 a[6] = {A(1), A(2), A(3), A(4), A(5), A(6)};
	{ char b1[96]; (void)b1; TR("xrc: tr: f%llu Clear n%u %s flags %x color %08x (rt0 %s, vp %u,%u %ux%u)\n", dev.frames, a[0], a[0] ? tr_rect(a[1], b1) : "all", a[2], a[3], tr_obj(dev.rt[0], b1 + 48), dev.vp[0], dev.vp[1], dev.vp[2], dev.vp[3]); }
	if (d3_be) d3_be->clear(a);
	RET(D3D_OK, 7);
}
/* a RECT (0: none, the whole surface) inside a w x h surface and not empty -- D3D9's own check for StretchRect and
 * ColorFill (D3DERR_INVALIDCALL); past it the backend's copy / clear would be outside the image */
static int rect_inside(u32 p, Obj *o) {
	s32 l, t, r, b;
	if (!p) return 1;
	l = (s32)M32(p); t = (s32)M32(p + 4); r = (s32)M32(p + 8); b = (s32)M32(p + 12);
	return l >= 0 && t >= 0 && l < r && t < b && (u32)r <= o->w && (u32)b <= o->h;
}
static void rect_refused(const char *what, u32 p) {
	static int n;
	if (n++ < 8) xrc_log("xrc: d3d9 %s: a rect outside its surface (%d,%d)-(%d,%d): D3DERR_INVALIDCALL\n", what, (int)M32(p), (int)M32(p + 4), (int)M32(p + 8), (int)M32(p + 12));
}
static void v_StretchRect(XCtx *c) {
	u32 a[5] = {A(1), A(2), A(3), A(4), A(5)};
	{ char b1[96], b2[96], r1[48], r2[48]; (void)b1; (void)b2; (void)r1; (void)r2; TR("xrc: tr: f%llu StretchRect %s %s -> %s %s filter %u\n", dev.frames, tr_obj(a[0], b1), tr_rect(a[1], r1), tr_obj(a[2], b2), tr_rect(a[3], r2), a[4]); }
	Obj *s = obj_of(a[0]), *d = obj_of(a[2]);
	if (!s || !d) RET(D3DERR_INVALIDCALL, 6);
	if (!rect_inside(a[1], s)) { rect_refused("StretchRect (source)", a[1]); RET(D3DERR_INVALIDCALL, 6); }
	if (!rect_inside(a[3], d)) { rect_refused("StretchRect (destination)", a[3]); RET(D3DERR_INVALIDCALL, 6); }
	if (d3_be) d3_be->stretch_rect(a);
	RET(D3D_OK, 6);
}
static void v_ColorFill(XCtx *c) {
	u32 a[3] = {A(1), A(2), A(3)};
	{ char b1[96], r1[48]; (void)b1; (void)r1; TR("xrc: tr: f%llu ColorFill %s %s %08x\n", dev.frames, tr_obj(a[0], b1), tr_rect(a[1], r1), a[2]); }
	Obj *s = obj_of(a[0]);
	if (!s) RET(D3DERR_INVALIDCALL, 4);
	if (!rect_inside(a[1], s)) { rect_refused("ColorFill", a[1]); RET(D3DERR_INVALIDCALL, 4); }
	if (d3_be) d3_be->color_fill(a);
	RET(D3D_OK, 4);
}
static void v_GetRenderTargetData(XCtx *c) {
	u32 a[2] = {A(1), A(2)};
	if (hdt_state) { Obj *d = obj_of(a[1]); if (d) hdt_changed(d); }
	RET(d3_be ? d3_be->rt_data(a) : D3D_OK, 3);
}
/* UpdateSurface(src, srcRect, dst, dstPoint) / UpdateTexture(src, dst): copied in guest memory (what the GPU has of
 * the destination follows from its next use) */
static void v_UpdateSurface(XCtx *c) {
	Obj *s = obj_of(A(1)), *d = obj_of(A(3));
	u32 sp, dp, sb, db, x0 = 0, y0 = 0, x1, y1, dx = 0, dy = 0, bpp, y, rows, bx;
	if (!s || !d || s->kind != K_SURF || d->kind != K_SURF || s->fmt != d->fmt) RET(D3DERR_INVALIDCALL, 5); /* (surfaces only, as D3D) */
	x1 = s->w; y1 = s->h;
	if (A(2)) { x0 = M32(A(2)); y0 = M32(A(2) + 4); x1 = M32(A(2) + 8); y1 = M32(A(2) + 12); }
	if (A(4)) { dx = M32(A(4)); dy = M32(A(4) + 4); }
	if (x0 > x1 || y0 > y1 || x1 > s->w || y1 > s->h || dx > d->w || dy > d->h || x1 - x0 > d->w - dx || y1 - y0 > d->h - dy)
		RET(D3DERR_INVALIDCALL, 5); /* (outside a surface: rows copied past its level into the guest heap) */
	sb = surf_bits(s, &sp); db = surf_bits(d, &dp);
	bpp = fmt_bytes(s->fmt);
	if (is_dxt(s->fmt)) { /* (whole 4x4 blocks only, as D3D: an edge may end at the surface's own) */
		if ((x0 | y0 | dx | dy) & 3 || ((x1 & 3) && x1 != s->w) || ((y1 & 3) && y1 != s->h)) RET(D3DERR_INVALIDCALL, 5);
		x0 /= 4; x1 = (x1 + 3) / 4; y0 /= 4; y1 = (y1 + 3) / 4; dx /= 4; dy /= 4;
	}
	rows = y1 > y0 ? y1 - y0 : 0;
	bx = x1 > x0 ? (x1 - x0) * bpp : 0;
	for (y = 0; y < rows; y++) memmove(xrc_mem + db + (dy + y) * dp + dx * bpp, xrc_mem + sb + (y0 + y) * sp + x0 * bpp, bx);
	if (hdt_state) hdt_changed(d);
	if (!d->level && !d->face) bb_touch(d, 0);
	if (d3_be) {
		if (d->parent) d3_be->locked(obj_of(d->parent), d->face, d->level, 0, 0);
		else d3_be->locked(d, 0, 0, 0, 0);
	}
	RET(D3D_OK, 5);
}
static void v_UpdateTexture(XCtx *c) {
	Obj *s = obj_of(A(1)), *d = obj_of(A(2));
	u32 f, l, k, faces;
	if (!s || !d || s->kind != d->kind || s->fmt != d->fmt) RET(D3DERR_INVALIDCALL, 3);
	bb_touch(d, 1); /* (button icons) */
	if (hdt_state) hdt_changed(d);
	faces = d->kind == K_CUBE ? 6 : 1;
	for (l = 0; l < d->levels; l++) /* (the source level of the same size) */
		for (k = 0; k < s->levels; k++)
			if (dim(s->w, k) == dim(d->w, l) && dim(s->h, k) == dim(d->h, l) && (d->kind != K_VTEX || dim(s->d, k) == dim(d->d, l))) { /* (a volume's depth too: else its copy reads past the source level) */
				for (f = 0; f < faces; f++) {
					memcpy(xrc_mem + level_mem(d, f, l), xrc_mem + level_mem(s, f, k), level_size(d, l));
					if (d3_be) d3_be->locked(d, f, l, 0, 0);
				}
				break;
			}
	RET(D3D_OK, 3);
}
static void v_SetIndices(XCtx *c) { bind(c, &dev.ib, &dev.ibo, A(1)); RET(D3D_OK, 2); }
static void v_GetIndices(XCtx *c) { if (dev.ib) addref_g(c, dev.ib); M32(A(1)) = dev.ib; RET(D3D_OK, 2); }
static void v_SetVertexDeclaration(XCtx *c) { bind(c, &dev.decl, &dev.declo, A(1)); RET(D3D_OK, 2); }
static void v_GetVertexDeclaration(XCtx *c) { if (dev.decl) addref_g(c, dev.decl); M32(A(1)) = dev.decl; RET(D3D_OK, 2); }
static void v_SetVertexShader(XCtx *c) { bind(c, &dev.vs, &dev.vso, A(1)); RET(D3D_OK, 2); }
static void v_GetVertexShader(XCtx *c) { if (dev.vs) addref_g(c, dev.vs); M32(A(1)) = dev.vs; RET(D3D_OK, 2); }
static void v_SetPixelShader(XCtx *c) { bind(c, &dev.ps, &dev.pso, A(1)); RET(D3D_OK, 2); }
static void v_GetPixelShader(XCtx *c) { if (dev.ps) addref_g(c, dev.ps); M32(A(1)) = dev.ps; RET(D3D_OK, 2); }
static void v_SetFVF(XCtx *c) { dev.fvf = A(1); RET(D3D_OK, 2); }
static void v_GetFVF(XCtx *c) { M32(A(1)) = dev.fvf; RET(D3D_OK, 2); }
static void v_SetRenderState(XCtx *c) { if (A(1) < 256) dev.rs[A(1)] = A(2); RET(D3D_OK, 3); }
static void v_GetRenderState(XCtx *c) { M32(A(2)) = A(1) < 256 ? dev.rs[A(1)] : 0; RET(D3D_OK, 3); }
static u32 sampler(u32 s) { return s >= 257 && s <= 260 ? 16 + (s - 257) : s; }
static void v_SetSamplerState(XCtx *c) { u32 s = sampler(A(1)); if (s < 32 && A(2) < 16) dev.ss[s][A(2)] = A(3); RET(D3D_OK, 4); }
static void v_GetSamplerState(XCtx *c) { u32 s = sampler(A(1)); M32(A(3)) = s < 32 && A(2) < 16 ? dev.ss[s][A(2)] : 0; RET(D3D_OK, 4); }
static void v_SetTextureStageState(XCtx *c) { if (A(1) < 8 && A(2) < 33) dev.tss[A(1)][A(2)] = A(3); RET(D3D_OK, 4); }
static void v_GetTextureStageState(XCtx *c) { M32(A(3)) = A(1) < 8 && A(2) < 33 ? dev.tss[A(1)][A(2)] : 0; RET(D3D_OK, 4); }
static void v_SetTransform(XCtx *c) { if (A(1) < 512) memcpy(dev.xf[A(1)], xrc_mem + A(2), 64); RET(D3D_OK, 3); }
static void v_GetTransform(XCtx *c) { if (A(1) < 512) memcpy(xrc_mem + A(2), dev.xf[A(1)], 64); RET(D3D_OK, 3); }
static void v_SetViewport(XCtx *c) { memcpy(dev.vp, xrc_mem + A(1), 24); TR("xrc: tr: f%llu SetViewport %u,%u %ux%u\n", dev.frames, dev.vp[0], dev.vp[1], dev.vp[2], dev.vp[3]); RET(D3D_OK, 2); }
static void v_GetViewport(XCtx *c) { memcpy(xrc_mem + A(1), dev.vp, 24); RET(D3D_OK, 2); }
/* fixed-function state the renderer does not use (the game draws with shaders): kept so the getters give back what was
 * set, as D3D does -- clip planes (4 floats), the material (D3DMATERIAL9, 68 bytes), lights (D3DLIGHT9, 104 bytes: Type
 * Diffuse Specular Ambient Position Direction Range ...; a light never set is D3DERR_INVALIDCALL), the clip status
 * (8 bytes), palettes (256 PALETTEENTRY) */
#define NFF_LIGHTS 64
#define NFF_PALETTES 64
static struct {
	u32 clip[6][4], material[17], clip_status[2], cur_palette;
	u32 light[NFF_LIGHTS][26];
	u8 light_set[NFF_LIGHTS], light_on[NFF_LIGHTS];
	u32 palette[NFF_PALETTES][256];
} ff;
static void v_SetClipPlane(XCtx *c) { if (A(1) >= 6) RET(D3DERR_INVALIDCALL, 3); memcpy(ff.clip[A(1)], xrc_mem + A(2), 16); RET(D3D_OK, 3); }
static void v_GetClipPlane(XCtx *c) { if (A(1) >= 6) RET(D3DERR_INVALIDCALL, 3); memcpy(xrc_mem + A(2), ff.clip[A(1)], 16); RET(D3D_OK, 3); }
static void v_SetMaterial(XCtx *c) { memcpy(ff.material, xrc_mem + A(1), 68); RET(D3D_OK, 2); }
static void v_GetMaterial(XCtx *c) { memcpy(xrc_mem + A(1), ff.material, 68); RET(D3D_OK, 2); }
static void v_SetLight(XCtx *c) {
	if (A(1) < NFF_LIGHTS) { memcpy(ff.light[A(1)], xrc_mem + A(2), 104); ff.light_set[A(1)] = 1; }
	RET(D3D_OK, 3);
}
static void v_GetLight(XCtx *c) {
	if (A(1) >= NFF_LIGHTS || !ff.light_set[A(1)]) RET(D3DERR_INVALIDCALL, 3);
	memcpy(xrc_mem + A(2), ff.light[A(1)], 104);
	RET(D3D_OK, 3);
}
static void v_LightEnable(XCtx *c) {
	if (A(1) < NFF_LIGHTS) {
		if (!ff.light_set[A(1)]) { /* (D3D: enabling a light never set gives it the default one, white and directional) */
			memset(ff.light[A(1)], 0, 104);
			ff.light[A(1)][0] = 3; /* D3DLIGHT_DIRECTIONAL */
			ff.light[A(1)][1] = ff.light[A(1)][2] = ff.light[A(1)][3] = 0x3f800000u; /* diffuse (1, 1, 1, 0) */
			ff.light[A(1)][18] = 0x3f800000u; /* direction (0, 0, 1) */
			ff.light_set[A(1)] = 1;
		}
		ff.light_on[A(1)] = A(2) != 0;
	}
	RET(D3D_OK, 3);
}
static void v_GetLightEnable(XCtx *c) {
	if (A(1) >= NFF_LIGHTS || !ff.light_set[A(1)]) RET(D3DERR_INVALIDCALL, 3);
	M32(A(2)) = ff.light_on[A(1)] ? 128u : 0u; /* (the value D3D gives for an enabled light) */
	RET(D3D_OK, 3);
}
static void v_SetClipStatus(XCtx *c) { memcpy(ff.clip_status, xrc_mem + A(1), 8); RET(D3D_OK, 2); }
static void v_GetClipStatus(XCtx *c) { memcpy(xrc_mem + A(1), ff.clip_status, 8); RET(D3D_OK, 2); }
static void v_SetPaletteEntries(XCtx *c) {
	if (A(1) < NFF_PALETTES) memcpy(ff.palette[A(1)], xrc_mem + A(2), 1024);
	RET(D3D_OK, 3);
}
static void v_GetPaletteEntries(XCtx *c) {
	if (A(1) >= NFF_PALETTES) RET(D3DERR_INVALIDCALL, 3);
	memcpy(xrc_mem + A(2), ff.palette[A(1)], 1024);
	RET(D3D_OK, 3);
}
static void v_SetCurrentTexturePalette(XCtx *c) { ff.cur_palette = A(1); RET(D3D_OK, 2); }
static void v_GetCurrentTexturePalette(XCtx *c) { M32(A(1)) = ff.cur_palette; RET(D3D_OK, 2); }
/* CreateAdditionalSwapChain(params, out): one swap chain only (the device's) -- a second window's is not available */
static void v_CreateAdditionalSwapChain(XCtx *c) { if (A(2)) M32(A(2)) = 0; RET(D3DERR_NOTAVAILABLE, 3); }
/* GetFrontBufferData(swap chain, dst): the frame's image into a system-memory surface -- the back buffer's (through
 * the backend's GetRenderTargetData: the frame shown, between a Present and the next frame's drawing) */
static void v_GetFrontBufferData(XCtx *c) {
	u32 a[2] = {dev.backbuf, A(2)};
	if (A(1) != 0 || !A(2) || !dev.backbuf) RET(D3DERR_INVALIDCALL, 3);
	if (hdt_state) { Obj *d = obj_of(a[1]); if (d) hdt_changed(d); }
	RET(d3_be ? d3_be->rt_data(a) : D3D_OK, 3);
}
static void sw_GetFrontBufferData(XCtx *c) {
	u32 a[2] = {dev.backbuf, A(1)};
	if (!A(1) || !dev.backbuf) RET(D3DERR_INVALIDCALL, 2);
	if (hdt_state) { Obj *d = obj_of(a[1]); if (d) hdt_changed(d); }
	RET(d3_be ? d3_be->rt_data(a) : D3D_OK, 2);
}
static void v_SetScissorRect(XCtx *c) {
	memcpy(dev.scissor, xrc_mem + A(1), 16);
#ifndef XRC_NO_TOOLS
	{ /* XRC_TRACE_SCISSOR=1 (tools): each new rect and who set it (00eabfe0's caller, when it was that) */
		static int on = -1;
		static u32 last[4];
		if (on < 0) on = xrc_tool_env("XRC_TRACE_SCISSOR") != 0;
		if (on && memcmp(last, dev.scissor, 16)) {
			memcpy(last, dev.scissor, 16);
			fprintf(stderr, "xrc: scissor %d,%d-%d,%d from %08x via %08x (screen %ux%u, bb %ux%u; stored by %08x/%08x at screen h %u)\n", (int)dev.scissor[0], (int)dev.scissor[1], (int)dev.scissor[2], (int)dev.scissor[3],
			        M32(c->esp), M32(c->esp) == 0xeac033u ? M32(c->esp + 0x20) : 0, M32(0x026e5168u), M32(0x026e516cu), M32(0x02871f20u), M32(0x02871f24u), M32(0x02871f28u), M32(0x02871f2cu), M32(0x02871f30u));
		}
	}
#endif
	RET(D3D_OK, 2);
}
static void v_GetScissorRect(XCtx *c) { memcpy(xrc_mem + A(1), dev.scissor, 16); RET(D3D_OK, 2); }
#define CONSTS(name, arr, max, w) \
	static void v_Set##name(XCtx *c) { if (A(1) <= (max) && A(3) <= (max) - A(1)) { xrc_memcpy(&dev.arr[A(1) * (w)], xrc_mem + A(2), A(3) * (w) * 4); SH_MIX(&dev.arr[A(1) * (w)], A(3) * (w) * 4); SH_DUMP(#name, A(1), &dev.arr[A(1) * (w)], A(3) * (w) * 4); } RET(D3D_OK, 4); } \
	static void v_Get##name(XCtx *c) { if (A(1) <= (max) && A(3) <= (max) - A(1)) memcpy(xrc_mem + A(2), &dev.arr[A(1) * (w)], A(3) * (w) * 4); RET(D3D_OK, 4); }
CONSTS(VertexShaderConstantF, vsf, 256, 4)
CONSTS(PixelShaderConstantF, psf, 224, 4)
CONSTS(VertexShaderConstantI, vsi, 16, 4)
CONSTS(PixelShaderConstantI, psi, 16, 4)
CONSTS(VertexShaderConstantB, vsb, 16, 1)
CONSTS(PixelShaderConstantB, psb, 16, 1)
static void v_GetSoftwareVertexProcessing(XCtx *c) { RET(0, 1); }
static void v_GetNPatchMode(XCtx *c) { c->st0 = 0.0; RET(0, 1); }
static void v_ValidateDevice(XCtx *c) { if (A(1)) M32(A(1)) = 1; RET(D3D_OK, 2); }
static void v_EndStateBlock(XCtx *c) { M32(A(1)) = OBJ(new_obj(K_SB, &if_sb)).guest; RET(D3D_OK, 2); }
static void v_CreateStateBlock(XCtx *c) { M32(A(2)) = OBJ(new_obj(K_SB, &if_sb)).guest; RET(D3D_OK, 3); }
static void v_Present_sw(XCtx *c) { if (lost_tick()) { dev.frames++; RET(0x88760868u, 6); } hud_frame(); fov_frame(0); cs_letterbox(); if (d3_be) d3_be->present(); present(c); RET(D3D_OK, 6); }

/* shaders and declarations keep a copy of their bytecode / elements */
/* the token after the one at dword k of shader bytecode p: shader model 2 and later -- instructions give their length
 * (bits 24..27), comments theirs (0xfffe, length in bits 16..30): an operand never taken for a token (a def's 0.99999988
 * read as a comment, a defi's 65535 as the end); 1.x: the next dword (they give none; only comments skipped) */
static u32 sh_next(u32 p, u32 k) {
	u32 t = M32(p + 4 * k);
	if ((t & 0xffffu) == 0xfffeu) return k + 1 + ((t >> 16) & 0x7fffu);
	if (((M32(p) >> 8) & 0xffu) >= 2) return k + 1 + ((t >> 24) & 0xfu);
	return k + 1;
}
static u32 shader_len(u32 p) {
	u32 n = 1;
	if (((M32(p) >> 8) & 0xffu) >= 2) { /* (the instructions walked: the end token at dword n - 1) */
		u32 k = 1;
		while (k < (1u << 20) && M32(p + 4 * k) != 0x0000ffffu) k = sh_next(p, k);
		n = k + 1;
		if (n > (1u << 20)) n = 1u << 20;
		return 4 * n;
	}
	for (;;) { /* (the version token, then instructions; comments -- 0xfffe, length in the high word -- skipped whole) */
		u32 t = M32(p + 4 * (n - 1));
		if (t == 0x0000ffffu || n >= (1u << 20)) break;
		if (n > 1 && (t & 0xffffu) == 0xfffeu) n += t >> 16;
		n++;
	}
	if (n > (1u << 20)) n = 1u << 20;
	return 4 * n;
}
/* a shader object with a copy of its bytecode (0: no memory for it) */
static u32 new_shader(int kind, Iface *f, u32 code) {
	u32 n = shader_len(code), m, i;
	if (!guest_span(code, n) || !(m = xrc_heap_alloc(n, 0))) return 0;
	i = new_obj(kind, f);
	OBJ(i).size = n; OBJ(i).mem = m;
	memcpy(xrc_mem + m, xrc_mem + code, n);
	if (d3_be && d3_be->created) d3_be->created(&OBJ(i)); /* (2026-12-21: translated now, on the pipeline builders -- its pipelines can be made before its first draw) */
	return i;
}
static void v_CreateVertexShader(XCtx *c) {
	u32 i;
	if (!A(1) || !A(2)) RET(D3DERR_INVALIDCALL, 3);
	if (!(i = new_shader(K_VS, &if_vs, A(1)))) { M32(A(2)) = 0; RET(E_OUTOFMEMORY, 3); }
	M32(A(2)) = OBJ(i).guest;
	survey_shader(OBJ(i).guest, OBJ(i).mem, OBJ(i).size, 0);
#ifndef XRC_NO_TOOLS
	{ /* (tools: XRC_CTAB_DUMP=1 -- each vertex shader's float constants by name, a line a shader: which draw TAA jitters) */
		static int on = -1;
		if (on < 0) on = xrc_tool_env("XRC_CTAB_DUMP") != 0;
		if (on) {
			const u8 *b = xrc_mem + OBJ(i).mem;
			u32 n = OBJ(i).size / 4, k = 1, t, len;
			char line[1024]; size_t o = 0;
			line[0] = 0;
			while (k + 2 < n) {
				memcpy(&t, b + 4 * k, 4);
				if ((t & 0xffffu) != 0xfffeu) break;
				len = (t >> 16) & 0x7fffu;
				if (!len || k + 1 + len > n) break;
				if (len >= 9 && !memcmp(b + 4 * k + 4, "CTAB", 4)) {
					const u8 *ct = b + 4 * k + 8;
					u32 csz = (len - 1) * 4, nc, ci, j, nm;
					u16 set, idx, cnt;
					memcpy(&nc, ct + 12, 4); memcpy(&ci, ct + 16, 4);
					for (j = 0; j < nc && ci + 20 * (j + 1) <= csz && o < sizeof line - 80; j++) {
						memcpy(&nm, ct + ci + 20 * j, 4); memcpy(&set, ct + ci + 20 * j + 4, 2); memcpy(&idx, ct + ci + 20 * j + 6, 2); memcpy(&cnt, ct + ci + 20 * j + 8, 2);
						if (nm >= csz || !memchr(ct + nm, 0, csz - nm)) continue;
						o += (size_t)snprintf(line + o, sizeof line - o, " %s%s:c%ux%u", set == 2 ? "" : "s", (const char *)ct + nm, idx, cnt);
					}
					break;
				}
				k += 1 + len;
			}
			{ /* (and the code: instructions, constant-register reads, dp4 / m4x4 count) */
				u32 p = 1, ni = 0, nc = 0, nd = 0, tk, op, l2, a;
				while (p < n) {
					memcpy(&tk, b + 4 * p, 4);
					if (tk == 0x0000ffffu) break;
					op = tk & 0xffffu;
					if (op == 0xfffeu) { p += 1 + ((tk >> 16) & 0x7fffu); continue; }
					l2 = (tk >> 24) & 0xfu;
					if (op != 0x51 && op != 0x1f) { ni++; if (op == 9 || op == 0x14) nd++; for (a = 2; a <= l2 && p + a < n; a++) { u32 s; memcpy(&s, b + 4 * (p + a), 4); if ((((s >> 28) & 7) | ((s >> 8) & 0x18)) == 2) nc++; } }
					p += 1 + l2;
				}
				o += (size_t)snprintf(line + o, sizeof line - o, " | %u ins, %u const reads, %u dp4/m4x4", ni, nc, nd);
			}
			xrc_log("xrc: ctab: vs %08x (%u bytes):%s\n", OBJ(i).guest, OBJ(i).size, line);
		}
	}
#endif
	RET(D3D_OK, 3);
}
/* Cutscene colors. The game's movie pixel shaders (two of them) turn the movie's Y / Cb / Cr planes into RGB with three
 * def constants, c0..c2 = R, G, B rows of BT.601 *limited* range (Y from 16..235, chroma 16..240):
 *   R = c0.x Y + c0.y Cr + c0.z      G = c1.x Y + c1.y Cb + c1.z Cr + c1.w      B = c2.x Y + c2.y Cb + c2.z
 * But FF13's Bink 2 videos are full range -- Bink's own decoder (BinkCopyToBuffer) converts them as full-range BT.601
 * (measured 2026-11-23: its RGB matched full 601 to 1.7 / 255 on an exact frame, limited 601 off by 9). So the retail PC
 * port crushes the movies' darks to black and blows out their brights. The paths here:
 *   - XRC_MOVIES=bink (the game's Bink decoder: its raw planes): Corrected = the full-range rows; Original = as is.
 *   - the MP4s (made from Bink's own RGB, encoded limited BT.601: the shader as is gives Bink's colors): Corrected = as
 *     is; Original = the retail look -- each plane first expanded as a limited-range one (Y 16..235 -> 0..1, chroma
 *     16..240 -> 0..1 about 0.5), then the rows as they are: folded into the same three rows.
 * XRC_MOVIE_COLORS=original: the retail look; anything else (default): corrected. The shader is known by those exact
 * constants.
 * Then the launcher's picture adjustments (Features & Mods > Cutscenes), percentages read at start, 100 = as is:
 *   XRC_MOVIE_SATURATION  the color away from gray: each row's chroma terms scaled about the chroma center (the rows are
 *                         a YCbCr matrix: their luma-weighted sum is the Y term alone, so gray stays gray)
 *   XRC_MOVIE_CONTRAST    about mid-gray: v' = (v - 0.5) c + 0.5 -- each row scaled, its bias moved
 *   XRC_MOVIE_BRIGHTNESS  a gain: v' = v b (black stays black)
 * All three are linear, so they fold into the same rows: R keeps (Y, Cr, 1), G (Y, Cb, Cr, 1), B (Y, Cb, 1). */
static int movie_colors_corrected(void) {
	static int on = -1;
	static unsigned g;
	if (on < 0 || XRC_ENV_CHANGED(g)) { const char *e = xrc_getenv("XRC_MOVIE_COLORS"); on = !(e && (!strcmp(e, "original") || !strcmp(e, "0"))); }
	return on;
}
/* a percentage from the environment, 0..200 (100: unset or not a number) */
static float movie_pct(const char *name) {
	const char *e = xrc_getenv(name);
	char *end;
	long v;
	if (!e || !*e) return 1.0f;
	v = strtol(e, &end, 10);
	if (end == e) return 1.0f;
	return (float)(v < 0 ? 0 : v > 200 ? 200 : v) / 100.0f;
}
static int movie_shader_colors(u32 mem, u32 n) { /* (1: a movie shader) */
	static const float lim[3][4] = {{1.164384f, 1.596027f, -0.874202f, 0.0f}, {1.164384f, -0.391721f, -0.812926f, 0.531626f},
	                                {1.164384f, 2.017232f, -1.085631f, 0.0f}};
	u32 *w = (u32 *)(xrc_mem + mem), nw = n / 4, k = 1, j;
	float *row[3] = {0, 0, 0}, out[3][4];
	int bink = xrc_movie_shader_bink(), corr = movie_colors_corrected(); /* (the player tried first; a movie the other plays is converted to match: hle_bink.c) */
	while (k < nw && w[k] != 0xffffu) {
		u32 op = w[k] & 0xffffu, len = op == 0xfffeu ? (w[k] >> 16) & 0x7fffu : (w[k] >> 24) & 0xfu;
		if (op == 0x51u && len == 5 && k + 5 < nw && ((w[k + 1] >> 28) & 7) == 2 && ((w[k + 1] >> 11) & 3) == 0 && (w[k + 1] & 0x7ffu) < 3)
			row[w[k + 1] & 0x7ffu] = (float *)&w[k + 2]; /* (def c0..c2: register type 2 = const) */
		k += 1 + len;
	}
	if (!row[0] || !row[1] || !row[2]) return 0;
	for (k = 0; k < 3; k++) for (j = 0; j < 4; j++) if (fabsf(row[k][j] - lim[k][j]) > 1e-5f) return 0;
	memcpy(out, lim, sizeof out);
	if (bink == !corr) {
		/* (Bink + Original, MP4 + Corrected: the rows as they are) */
	} else if (bink) { /* full-range BT.601: Y as is, chroma about 128 / 255 */
		const float h = 128.0f / 255.0f;
		out[0][0] = 1.0f; out[0][1] = 1.402f; out[0][2] = -1.402f * h; out[0][3] = 0;
		out[1][0] = 1.0f; out[1][1] = -0.344136f; out[1][2] = -0.714136f; out[1][3] = (0.344136f + 0.714136f) * h;
		out[2][0] = 1.0f; out[2][1] = 1.772f; out[2][2] = -1.772f * h; out[2][3] = 0;
	} else { /* the rows on planes expanded as limited ones: Y' = (Y - 16/255) 255/219, C' = (C - 128/255) 255/224 + 128/255 */
		const float sy = 255.0f / 219.0f, sc = 255.0f / 224.0f, h = 128.0f / 255.0f, oy = -16.0f / 219.0f, oc = h - h * sc;
		/* each row: coefficients scaled, the planes' offsets folded into its bias (its last used component) */
		out[0][0] = lim[0][0] * sy; out[0][1] = lim[0][1] * sc; out[0][2] = lim[0][2] + lim[0][0] * oy + lim[0][1] * oc;
		out[1][0] = lim[1][0] * sy; out[1][1] = lim[1][1] * sc; out[1][2] = lim[1][2] * sc; out[1][3] = lim[1][3] + lim[1][0] * oy + (lim[1][1] + lim[1][2]) * oc;
		out[2][0] = lim[2][0] * sy; out[2][1] = lim[2][1] * sc; out[2][2] = lim[2][2] + lim[2][0] * oy + lim[2][1] * oc;
	}
	{ /* the picture adjustments; per row the chroma terms and the bias (the last used component) */
		static const int nchroma[3] = {1, 2, 1};
		const float sat = movie_pct("XRC_MOVIE_SATURATION"), con = movie_pct("XRC_MOVIE_CONTRAST"), bri = movie_pct("XRC_MOVIE_BRIGHTNESS");
		const float h = 128.0f / 255.0f;
		int q;
		for (k = 0; k < 3; k++) {
			int nb = 1 + nchroma[k]; /* (the bias' index) */
			for (q = 1; q <= nchroma[k]; q++) { out[k][nb] += (1.0f - sat) * out[k][q] * h; out[k][q] *= sat; }
			for (q = 0; q <= nb; q++) out[k][q] *= con * bri;
			out[k][nb] += 0.5f * (1.0f - con) * bri;
		}
		if (sat != 1.0f || con != 1.0f || bri != 1.0f)
			xrc_log("xrc: movie shader: saturation %.0f%%, contrast %.0f%%, brightness %.0f%%\n", sat * 100, con * 100, bri * 100);
	}
	if (!memcmp(out, lim, sizeof out)) return 1; /* (nothing to change) */
	for (k = 0; k < 3; k++) memcpy(row[k], out[k], 16);
	xrc_log("xrc: movie shader: colors %s (%s)\n", corr ? "corrected (full range)" : "original (the retail limited range)", bink ? "Bink2" : "MP4");
	return 1;
}
static void v_CreatePixelShader(XCtx *c) {
	u32 i;
	if (!A(1) || !A(2)) RET(D3DERR_INVALIDCALL, 3);
	if (!(i = new_shader(K_PS, &if_ps, A(1)))) { M32(A(2)) = 0; RET(E_OUTOFMEMORY, 3); }
	if (movie_shader_colors(OBJ(i).mem, OBJ(i).size)) OBJ(i).uichk = 5; /* (the movie's: movie_quad) */
	M32(A(2)) = OBJ(i).guest;
	survey_shader(OBJ(i).guest, OBJ(i).mem, OBJ(i).size, 1);
	RET(D3D_OK, 3);
}
static void s_GetFunction(XCtx *c) {
	Obj *o = self(c);
	if (!A(1)) { M32(A(2)) = o->size; RET(D3D_OK, 3); }
	if (M32(A(2)) < o->size) RET(D3DERR_INVALIDCALL, 3);
	memcpy(xrc_mem + A(1), xrc_mem + o->mem, o->size);
	RET(D3D_OK, 3);
}
/* D3DVERTEXELEMENT9 {Stream u16, Offset u16, Type u8, Method u8, Usage u8, UsageIndex u8}, ends with Stream 0xff */
static void v_CreateVertexDeclaration(XCtx *c) {
	u32 i, n = 1, p = A(1), m;
	if (!p || !A(2)) RET(D3DERR_INVALIDCALL, 3);
	while (M16(p + 8 * (n - 1)) != 0xff && n < 65) n++;
	if (!(m = xrc_heap_alloc(8 * n, 0))) RET(E_OUTOFMEMORY, 3);
	i = new_obj(K_DECL, &if_decl);
	OBJ(i).size = n; OBJ(i).mem = m; memcpy(xrc_mem + m, xrc_mem + p, 8 * n);
	M32(A(2)) = OBJ(i).guest;
	RET(D3D_OK, 3);
}
static void dc_GetDeclaration(XCtx *c) {
	Obj *o = self(c);
	if (A(1)) memcpy(xrc_mem + A(1), xrc_mem + o->mem, 8 * o->size);
	M32(A(2)) = o->size;
	RET(D3D_OK, 3);
}

/* queries: everything is done at once */
static void v_CreateQuery(XCtx *c) {
	u32 i;
	if (!A(2)) RET(D3D_OK, 3); /* "is this query type supported" */
	i = new_obj(K_QUERY, &if_query);
	OBJ(i).qtype = A(1);
	M32(A(2)) = OBJ(i).guest;
	RET(D3D_OK, 3);
}
static u32 query_size(u32 t) {
	switch (t) {
	case 8: return 4;  /* EVENT: BOOL */
	case 9: return 4;  /* OCCLUSION: DWORD */
	case 10: return 8; /* TIMESTAMP: UINT64 */
	case 11: return 4; /* TIMESTAMPDISJOINT */
	case 12: return 8; /* TIMESTAMPFREQ */
	default: return 0;
	}
}
static void q_GetType(XCtx *c) { RET(self(c)->qtype, 1); }
static void q_GetDataSize(XCtx *c) { RET(query_size(self(c)->qtype), 1); }
static void q_GetData(XCtx *c) {
	Obj *o = self(c);
	u32 n = query_size(o->qtype);
	if (A(1) && A(2)) { /* (the query's data only -- not all of dwSize: a larger buffer keeps the rest, as in D3D) */
		u32 k = n ? (A(2) < n ? A(2) : n) : (A(2) < 64 ? A(2) : 64); /* (a type without a size here: zeros, as before) */
		if (!guest_span(A(1), k)) RET(D3DERR_INVALIDCALL, 4);
		memset(xrc_mem + A(1), 0, k);
		if (o->qtype == 8 && k >= 4) M32(A(1)) = 1;
		if (o->qtype == 9 && k >= 4) M32(A(1)) = 1000;
		if (o->qtype == 10 && k >= 8) M64(A(1)) = dev.frames * 16666667ull;
		if (o->qtype == 12 && k >= 8) M64(A(1)) = 1000000000ull;
	}
	RET(D3D_OK, 4);
}

/* ============================================================================================ resources */
static u32 res_type(Obj *o) {
	switch (o->kind) {
	case K_SURF: return 1; case K_VOL: return 2; case K_TEX: return 3; case K_VTEX: return 4;
	case K_CUBE: return 5; case K_VB: return 6; case K_IB: return 7;
	}
	return 0;
}
static void r_GetType(XCtx *c) { RET(res_type(self(c)), 1); }
static void r_GetPriority(XCtx *c) { RET(0, 1); }
static void r_SetPriority(XCtx *c) { RET(0, 2); }
/* private data: per object, by GUID; D3DSPD_IUNKNOWN (1) data is an interface pointer, AddRef'd while stored. Each
 * object counts its entries (Obj.npd): the game's proxy sets some on every resource it wraps, and a lookup or a release
 * scanned the whole table -- ~3 scans per resource made, 1-2 per one freed. o: g's object (0: g is none -- scanned, as
 * before, and not counted) */
static PData *pd_find(Obj *o, u32 g, u32 guid) {
	unsigned k, seen = 0;
	if (o && !o->npd) return 0;
	for (k = 0; k < npdata; k++)
		if (pdata[k].obj == g) {
			if (!memcmp(pdata[k].guid, xrc_mem + guid, 16)) return &pdata[k];
			if (o && ++seen == o->npd) return 0; /* (all of its own looked at) */
		}
	return 0;
}
/* (the entry out of the table first, then its interface released: that Release can run the game's code, which may set
 * or free private data -- the table reallocated or reordered under a pointer still in use) */
static void pd_free(XCtx *c, Obj *o, PData *p) {
	u32 data = p->data, iunk = p->iunk;
	*p = pdata[--npdata];
	if (o && o->npd) o->npd--;
	if (iunk) { u32 i = M32(data); if (i) xrc_call_guest_release(c, i); }
	xrc_heap_free(data);
}
/* every entry of an object freed (its release). (Each Release in pd_free may run the game's code, which can free other
 * entries -- the table's last moved into a hole before k: looked through again from the start while some are left) */
static void pd_free_all(XCtx *c, Obj *o) {
	while (o->npd) {
		unsigned k = 0, n0 = o->npd;
		while (k < npdata && o->npd) { if (pdata[k].obj == o->guest) pd_free(c, o, &pdata[k]); else k++; }
		if (o->npd == n0) { o->npd = 0; break; } /* (none found: the count was off) */
	}
}
static void r_SetPrivateData(XCtx *c) {
	Obj *o = obj_of(A(0));
	PData *p;
	u32 size = A(3), flags = A(4), n = (flags & 1) ? 4 : size, data;
	if (!A(1) || (!(flags & 1) && size && !guest_span(A(2), size))) RET(D3DERR_INVALIDCALL, 5);
	if ((p = pd_find(o, A(0), A(1)))) {
		pd_free(c, o, p);
		o = obj_of(A(0)); /* (that Release ran the game's code) */
	}
	if (!(data = xrc_heap_alloc(n ? n : 1, 0))) RET(E_OUTOFMEMORY, 5);
	if (npdata == cap_pdata) {
		PData *q = (PData *)realloc(pdata, (cap_pdata ? cap_pdata * 2 : 256) * sizeof(PData));
		if (!q) { xrc_heap_free(data); RET(E_OUTOFMEMORY, 5); }
		pdata = q;
		cap_pdata = cap_pdata ? cap_pdata * 2 : 256;
	}
	p = &pdata[npdata++];
	if (o) o->npd++;
	p->obj = A(0);
	memcpy(p->guid, xrc_mem + A(1), 16);
	p->size = n;
	p->data = data;
	p->iunk = flags & 1;
	if (p->iunk) { M32(p->data) = A(2); if (A(2)) xrc_call_guest_addref(c, A(2)); }
	else if (size) memcpy(xrc_mem + p->data, xrc_mem + A(2), size);
	RET(D3D_OK, 5);
}
static void r_GetPrivateData(XCtx *c) {
	PData *p = pd_find(obj_of(A(0)), A(0), A(1));
	u32 size;
	if (!p) RET(0x8876087du /* D3DERR_NOTFOUND */, 4);
	size = p->size;
	if (!A(3)) RET(D3DERR_INVALIDCALL, 4);
	if (!A(2)) { M32(A(3)) = size; RET(D3D_OK, 4); }
	if (M32(A(3)) < size) { M32(A(3)) = size; RET(0x88760868u /* D3DERR_MOREDATA */, 4); }
	if (!guest_span(A(2), size)) RET(D3DERR_INVALIDCALL, 4);
	memcpy(xrc_mem + A(2), xrc_mem + p->data, size);
	if (p->iunk && M32(p->data)) xrc_call_guest_addref(c, M32(p->data)); /* (p not used after: that AddRef may run the game's code) */
	M32(A(3)) = size;
	RET(D3D_OK, 4);
}
static void r_FreePrivateData(XCtx *c) {
	Obj *o = obj_of(A(0));
	PData *p = pd_find(o, A(0), A(1));
	if (!p) RET(0x8876087du, 2);
	pd_free(c, o, p);
	RET(D3D_OK, 2);
}
static void t_GetLevelCount(XCtx *c) { RET(self(c)->levels, 1); }
static void t_GetLOD(XCtx *c) { RET(0, 1); }
static void t_SetLOD(XCtx *c) { RET(0, 2); }
static void t_GetAutoGenFilterType(XCtx *c) { RET(2, 1); }
static void put_sdesc(u32 p, u32 fmt, u32 type, u32 usage, u32 pool, u32 ms, u32 msq, u32 w, u32 h) {
	M32(p) = fmt; M32(p + 4) = type; M32(p + 8) = usage; M32(p + 12) = pool; M32(p + 16) = ms; M32(p + 20) = msq;
	M32(p + 24) = w; M32(p + 28) = h;
}
u32 level_mem(Obj *t, u32 face, u32 l) {
	if (!t->lvl[face][l]) {
		t->lvl[face][l] = xrc_heap_alloc(level_size(t, l), 1);
		if (!t->lvl[face][l]) xrc_fatal(0, "d3d9: out of guest memory for a %ux%u texture level", dim(t->w, l), dim(t->h, l));
	}
	return t->lvl[face][l];
}
/* LockRect into D3DLOCKED_RECT {Pitch, pBits}; rect (optional) offsets the pointer */
static void lock_out(u32 lr, u32 base, u32 fmt, u32 w, u32 rect) {
	u32 pitch = pitch_of(fmt, w), p = base;
	if (rect) {
		u32 x = M32(rect), y = M32(rect + 4);
		p += is_dxt(fmt) ? (y / 4) * pitch + (x / 4) * fmt_bytes(fmt) : y * pitch + x * fmt_bytes(fmt);
	}
	M32(lr) = pitch;
	M32(lr + 4) = p;
}
/* (a live resolution change: while the device is lost, a render target or depth texture of the default pool reports
 * its size at the new resolution -- the game's render targets (d3d9ricore's) keep their GetLevelDesc as the device is
 * lost and are made again at that size after Reset. 12-21, the targets at 16:9 and ultrawide starts: the back buffer's
 * size (12 of them), and a chain of 1/2, 1/4 .. 1/128 of the GraphicsManager's 3D size -- 1280 x 720 at 16:9 (640 x 360
 * ...), the back buffer's at ultrawide -- each axis rounded up or down (405: 203 and 202). Each keeps its step and its
 * rounding at the new size.) */
static int step_of(u32 v, u32 base, int k, int *up) {
	u32 d = 1u << k;
	if (v == (base + d - 1) / d) { *up = 1; return 1; }
	if (v == base / d) { *up = 0; return 1; }
	return 0;
}
static void lost_scale(u32 usage, u32 pool, u32 *w, u32 *h) {
	int k, uw, uh;
	if (!lost_state || !lost_nw || pool != 0 || !(usage & 3)) return;
	if (*w == lost_ow && *h == lost_oh) { *w = lost_nw; *h = lost_nh; return; }
	if (!lost_sw0 || !lost_sh0) return;
	for (k = 1; k <= 7; k++)
		if (step_of(*w, lost_sw0, k, &uw) && step_of(*h, lost_sh0, k, &uh)) {
			u32 d = 1u << k;
			*w = uw ? (lost_sw1 + d - 1) / d : lost_sw1 / d;
			*h = uh ? (lost_sh1 + d - 1) / d : lost_sh1 / d;
			if (!*w) *w = 1;
			if (!*h) *h = 1;
			return;
		}
}
static void tx_GetLevelDesc(XCtx *c) {
	Obj *o = self(c);
	if (A(1) >= o->levels) RET(D3DERR_INVALIDCALL, 3);
	{ u32 w = dim(o->w, A(1)), h = dim(o->h, A(1)); lost_scale(o->usage, o->pool, &w, &h);
	put_sdesc(A(2), o->fmt, 1, o->usage, o->pool, 0, 0, w, h); }
	RET(D3D_OK, 3);
}
static u32 level_surface(Obj *t, u32 face, u32 l) {
	if (!t->sub[face][l]) {
		u32 g = new_surface(dim(t->w, l), dim(t->h, l), t->fmt, t->usage, t->pool, 0, 0);
		Obj *s = obj_of(g);
		s->parent = t->guest; s->level = l; s->face = face;
		t->sub[face][l] = g;
	}
	return t->sub[face][l];
}
static void tx_GetSurfaceLevel(XCtx *c) {
	Obj *o = self(c);
	if (A(1) >= o->levels) RET(D3DERR_INVALIDCALL, 3);
	M32(A(2)) = level_surface(o, 0, A(1));
	o->refs++;
	RET(D3D_OK, 3);
}
static void tx_LockRect(XCtx *c) {
	Obj *o = self(c);
	if (A(1) >= o->levels) RET(D3DERR_INVALIDCALL, 5);
	lock_out(A(2), level_mem(o, 0, A(1)), o->fmt, dim(o->w, A(1)), A(3));
	TR("xrc: tr: f%llu TexLock %08x %ux%u f%u levels %u level %u rect %08x flags %x\n", dev.frames, A(0), o->w, o->h, o->fmt, o->levels, A(1), A(3), A(4));
	if (d3_be && !(A(4) & 0x10)) d3_be->locked(o, 0, A(1), 0, 0); /* (not D3DLOCK_READONLY) */
	if (A(1) == 0 && hdt_state && !(A(4) & 0x10) && !o->hd_checked) hdt_lock(o, A(3)); /* (HD textures: level 0 hashed at its unlock) */
	if (A(1) == 0 && !(A(4) & 0x10)) bb_touch(o, 1); /* (button icons: level 0 to be written) */
	RET(D3D_OK, 5);
}
static void tx_UnlockRect(XCtx *c) {
	if (A(1) == 0) { Obj *o = obj_of(A(0)); if (o) bb_touch(o, 0); }
	if (A(1) == 0 && hdt_state) { Obj *o = obj_of(A(0)); if (o && o->hd_lk) hdt_unlocked(o); }
#ifndef XRC_NO_TOOLS
	if (tr_on() || tr_ring_on()) { /* (a small 32-bit texture's contents: their hash and a few texels -- lookup tables) */
		Obj *o = self(c);
		if (o && A(1) == 0 && (o->fmt == 21 || o->fmt == 22) && o->w * o->h <= 4096) {
			u32 m = level_mem(o, 0, 0), n = o->w * o->h, h = 2166136261u, k;
			for (k = 0; k < n * 4; k++) h = (h ^ xrc_mem[m + k]) * 16777619u;
			TR("xrc: tr: f%llu TexUnlock %08x %ux%u hash %08x texels %08x %08x %08x %08x %08x\n", dev.frames, A(0), o->w, o->h, h, M32(m), M32(m + (n / 4) * 4), M32(m + (n / 2) * 4), M32(m + (3 * n / 4) * 4), M32(m + (n - 1) * 4));
		}
	}
#endif
	RET(D3D_OK, 2);
}
static void cb_GetLevelDesc(XCtx *c) { tx_GetLevelDesc(c); }
static void cb_GetCubeMapSurface(XCtx *c) {
	Obj *o = self(c);
	if (A(1) >= 6 || A(2) >= o->levels) RET(D3DERR_INVALIDCALL, 4);
	M32(A(3)) = level_surface(o, A(1), A(2));
	o->refs++;
	RET(D3D_OK, 4);
}
static void cb_LockRect(XCtx *c) {
	Obj *o = self(c);
	if (A(1) >= 6 || A(2) >= o->levels) RET(D3DERR_INVALIDCALL, 6);
	lock_out(A(3), level_mem(o, A(1), A(2)), o->fmt, dim(o->w, A(2)), A(4));
	if (d3_be && !(A(5) & 0x10)) d3_be->locked(o, A(1), A(2), 0, 0);
	RET(D3D_OK, 6);
}
static void cb_UnlockRect(XCtx *c) { RET(D3D_OK, 3); }
/* D3DVOLUME_DESC: Format Type Usage Pool Width Height Depth; D3DLOCKED_BOX: RowPitch SlicePitch pBits */
static void vt_GetLevelDesc(XCtx *c) {
	Obj *o = self(c);
	u32 p = A(2), l = A(1);
	if (l >= o->levels) RET(D3DERR_INVALIDCALL, 3);
	M32(p) = o->fmt; M32(p + 4) = 2; M32(p + 8) = o->usage; M32(p + 12) = o->pool;
	M32(p + 16) = dim(o->w, l); M32(p + 20) = dim(o->h, l); M32(p + 24) = dim(o->d, l);
	RET(D3D_OK, 3);
}
static void vt_LockBox(XCtx *c) {
	Obj *o = self(c);
	u32 l = A(1), b = A(2), pitch;
	if (l >= o->levels) RET(D3DERR_INVALIDCALL, 5);
	pitch = pitch_of(o->fmt, dim(o->w, l));
	M32(b) = pitch;
	M32(b + 4) = pitch * rows_of(o->fmt, dim(o->h, l));
	M32(b + 8) = level_mem(o, 0, l);
	if (A(3)) M32(b + 8) += M32(A(3) + 16) * M32(b + 4) + M32(A(3) + 4) * pitch + M32(A(3)) * fmt_bytes(o->fmt);
	if (d3_be && !(A(4) & 0x10)) d3_be->locked(o, 0, l, 0, 0);
	RET(D3D_OK, 5);
}
/* a volume texture level's IDirect3DVolume9 (made once, it lives as long as its texture: as a level surface) */
static u32 level_volume(Obj *t, u32 l) {
	if (!t->sub[0][l]) {
		u32 i = new_obj(K_VOL, &if_vol), g = OBJ(i).guest; /* (new_obj gives the table index, not the guest address) */
		Obj *v = &OBJ(i);
		v->w = dim(t->w, l); v->h = dim(t->h, l); v->d = dim(t->d, l); v->fmt = t->fmt; v->usage = t->usage; v->pool = t->pool;
		v->levels = 1; v->parent = t->guest; v->level = l; v->face = 0;
		t->sub[0][l] = g;
	}
	return t->sub[0][l];
}
static void vt_GetVolumeLevel(XCtx *c) {
	Obj *o = self(c);
	if (A(1) >= o->levels) RET(D3DERR_INVALIDCALL, 3);
	M32(A(2)) = level_volume(o, A(1));
	o->refs++;
	RET(D3D_OK, 3);
}
static void vt_UnlockBox(XCtx *c) { RET(D3D_OK, 2); }
/* IDirect3DVolume9 (a level of a volume texture): GetDesc(D3DVOLUME_DESC *), LockBox(D3DLOCKED_BOX *, const D3DBOX *,
 * flags), UnlockBox, GetContainer(riid, void **) */
static void vl_GetDesc(XCtx *c) {
	Obj *o = self(c);
	u32 p = A(1);
	M32(p) = o->fmt; M32(p + 4) = 2; M32(p + 8) = o->usage; M32(p + 12) = o->pool;
	M32(p + 16) = o->w; M32(p + 20) = o->h; M32(p + 24) = o->d;
	RET(D3D_OK, 2);
}
static void vl_LockBox(XCtx *c) {
	Obj *o = self(c), *t = obj_of(o->parent);
	u32 b = A(1), pitch;
	if (!t) RET(D3DERR_INVALIDCALL, 4);
	pitch = pitch_of(o->fmt, o->w);
	M32(b) = pitch;
	M32(b + 4) = pitch * rows_of(o->fmt, o->h);
	M32(b + 8) = level_mem(t, 0, o->level);
	if (A(2)) M32(b + 8) += M32(A(2) + 16) * M32(b + 4) + M32(A(2) + 4) * pitch + M32(A(2)) * fmt_bytes(o->fmt);
	if (d3_be && !(A(3) & 0x10)) d3_be->locked(t, 0, o->level, 0, 0);
	RET(D3D_OK, 4);
}
static void vl_UnlockBox(XCtx *c) { RET(D3D_OK, 1); }
static void vl_GetContainer(XCtx *c) {
	Obj *o = self(c);
	if (!o->parent) { M32(A(2)) = 0; RET(E_NOINTERFACE, 3); }
	addref_g(c, o->parent);
	M32(A(2)) = o->parent;
	RET(D3D_OK, 3);
}

/* surfaces */
static void sf_GetDesc(XCtx *c) {
	Obj *o = self(c);
	u32 w = o->w, h = o->h;
	if (!o->parent) lost_scale(o->usage, o->pool, &w, &h); /* (a CreateRenderTarget / CreateDepthStencilSurface one: the main scene's, made again after a live resolution change) */
	put_sdesc(A(1), o->fmt, 1, o->usage, o->pool, o->ms, o->msq, w, h);
	RET(D3D_OK, 2);
}
/* the container: a level surface's texture (any texture interface asked for), otherwise the device or the swap chain
 * only when that interface is the one asked for */
static void sf_GetContainer(XCtx *c) {
	Obj *o = self(c);
	u32 iid = M32(A(1)), g = 0;
	if (o->parent) {
		if (iid != 0xd0223b96u && iid != 0x794950f2u) g = o->parent;
	} else if (iid == 0xd0223b96u) {
		g = the_dev;
	} else if (iid == 0x794950f2u) {
		if (!dev.swap) dev.swap = OBJ(new_obj(K_SWAP, &if_swap)).guest;
		g = dev.swap;
	}
	if (!g) { M32(A(2)) = 0; RET(E_NOINTERFACE, 3); }
	addref_g(c, g);
	M32(A(2)) = g;
	RET(D3D_OK, 3);
}
static void sf_LockRect(XCtx *c) {
	Obj *o = self(c);
	u32 base;
	if (o->parent) base = level_mem(obj_of(o->parent), o->face, o->level);
	else {
		if (!o->mem) o->mem = surface_mem(o);
		base = o->mem;
	}
	lock_out(A(1), base, o->fmt, o->w, A(2));
	if (d3_be && !(A(3) & 0x10)) {
		if (o->parent) d3_be->locked(obj_of(o->parent), o->face, o->level, 0, 0);
		else d3_be->locked(o, 0, 0, 0, 0);
	}
	if (o->parent && !o->level && !o->face && !(A(3) & 0x10)) bb_touch(o, 1); /* (button icons: a texture's level 0 written) */
	if (o->parent && !o->level && !o->face && hdt_state && !(A(3) & 0x10)) { /* (HD textures: a texture's level 0, hashed at its unlock) */
		Obj *t = obj_of(o->parent);
		if (t && !t->hd_checked) hdt_lock(t, A(2));
	}
	RET(D3D_OK, 4);
}
static void sf_UnlockRect(XCtx *c) {
	{ Obj *o = obj_of(A(0)); if (o && o->parent && !o->level && !o->face) bb_touch(o, 0); }
	if (hdt_state) {
		Obj *o = obj_of(A(0)), *t;
		if (o && o->parent && !o->level && !o->face && (t = obj_of(o->parent)) && t->hd_lk) hdt_unlocked(t);
	}
	RET(D3D_OK, 1);
}
static void sf_GetDC(XCtx *c) { M32(A(1)) = 0x00017000u; RET(D3D_OK, 2); }
static void sf_ReleaseDC(XCtx *c) { RET(D3D_OK, 2); }

/* vertex / index buffers: Lock(offset, size, void **, flags) */
static void b_Lock(XCtx *c) {
	Obj *o = self(c);
	{ /* (XRC_TRACE_BLOCK=N, tools: the first N buffer locks said -- thread, buffer, range, flags) */
		static int left = -2; static u32 from;
		if (left == -2) { const char *e = xrc_tool_env("XRC_TRACE_BLOCK"); left = e ? atoi(e) : -1; from = e && strchr(e, '@') ? (u32)atoi(strchr(e, '@') + 1) : 0; } /* (N@F: from frame F) */
		if (left > 0 && (u32)dev.frames >= from) { left--; fprintf(stderr, "xrc: block: thread %x buffer %x (%u bytes, usage %x pool %u) off %u size %u flags %x frame %u\n", xrc_thread_id(), o->guest, o->size, o->usage, o->pool, A(1), A(2), A(4), (unsigned)dev.frames); }
	}
	if (!o->mem) {
		o->mem = xrc_heap_alloc(o->size ? o->size : 1, 1);
		if (!o->mem) xrc_fatal(c, "d3d9: out of guest memory for a %u-byte buffer", o->size);
	}
	if (!A(3)) RET(D3DERR_INVALIDCALL, 5);
	M32(A(3)) = o->mem + A(1);
	if (d3_be && !(A(4) & 0x10)) { /* (the range the backend uploads kept inside the buffer; size 0: all of it) */
		u32 off = A(1) < o->size ? A(1) : o->size, n = A(2);
		if (n > o->size - off) n = o->size - off;
		if (!A(2)) d3_be->locked(o, 0, 0, 0, 0);
		else if (n) d3_be->locked(o, 0, 0, off, n); /* (n 0: a lock past the end -- nothing of the buffer) */
	}
	RET(D3D_OK, 5);
}
static void b_Unlock(XCtx *c) { RET(D3D_OK, 1); }
/* D3DVERTEXBUFFER_DESC: Format Type Usage Pool Size FVF; D3DINDEXBUFFER_DESC: Format Type Usage Pool Size */
static void b_GetDesc(XCtx *c) {
	Obj *o = self(c);
	u32 p = A(1);
	M32(p) = o->fmt; M32(p + 4) = res_type(o); M32(p + 8) = o->usage; M32(p + 12) = o->pool; M32(p + 16) = o->size;
	if (o->kind == K_VB) M32(p + 20) = o->fvf;
	RET(D3D_OK, 2);
}

/* swap chain */
static void sw_GetBackBuffer(XCtx *c) {
	if (A(1)) RET(D3DERR_INVALIDCALL, 4);
	addref_g(c, dev.backbuf);
	M32(A(3)) = dev.backbuf;
	RET(D3D_OK, 4);
}
static void sw_GetPresentParameters(XCtx *c) { memcpy(xrc_mem + A(1), dev.pp, sizeof dev.pp); RET(D3D_OK, 2); }
static void sw_GetDisplayMode(XCtx *c) { put_mode(A(1), (u32)disp_w(), (u32)disp_h(), 22); RET(D3D_OK, 2); }
static void sw_GetRasterStatus(XCtx *c) { M32(A(1)) = 0; M32(A(1) + 4) = 0; RET(D3D_OK, 2); }

/* ============================================================================================ D3DX (d3dx9_43.dll)
 * ID3DXConstantTable: the CTAB comment block of the shader's bytecode, copied into guest memory (the names, type
 * infos and defaults are then guest pointers into it). D3DXSHADER_CONSTANTTABLE: Size Creator Version Constants
 * ConstantInfo Flags Target; D3DXSHADER_CONSTANTINFO (20 bytes): Name RegisterSet:16 RegisterIndex:16
 * RegisterCount:16 Reserved:16 TypeInfo DefaultValue; D3DXSHADER_TYPEINFO: Class Type Rows Columns Elements
 * StructMembers (u16 each) StructMemberInfo. Offsets are from the table's start. A D3DXHANDLE is the guest address of
 * the constant's CONSTANTINFO (a top-level constant) -- or of its name string, which D3DX also accepts. */
/* a constant table's offsets checked once, when it is made (they come from the shader's bytecode, and every method
 * follows them): the table header inside it, the infos array inside it, and each info's name / type info / default
 * inside it -- the constants up to the first that is not, the count cut there (Constants, in the table itself) */
static void ct_validate(u32 m, u32 sz) {
	u32 n, info, k;
	if (sz < 28) { if (sz >= 16) M32(m + 12) = 0; return; }
	n = M32(m + 12); info = M32(m + 16);
	if (info > sz || n > (sz - info) / 20) n = info > sz ? 0 : (sz - info) / 20;
	for (k = 0; k < n; k++) {
		u32 ci = m + info + 20 * k, name = M32(ci), ti = M32(ci + 12), dv = M32(ci + 16);
		if (name >= sz || ti > sz - 16 || (dv && dv >= sz)) break;
	}
	if (k != M32(m + 12)) xrc_log("xrc: D3DX constant table: %u of %u constants inside it (the rest dropped)\n", k, M32(m + 12));
	M32(m + 12) = k;
	if (M32(m + 4) >= sz) M32(m + 4) = sz; /* (Creator: the terminating 0 after the table) */
}
static u32 ct_base(Obj *o) { return o->mem; }
static u32 ct_count(Obj *o) { return M32(o->mem + 12); }
static u32 ct_info(Obj *o, u32 i) { return o->mem + M32(o->mem + 16) + 20 * i; }
/* GetConstantElement's handles: an array element's own CONSTANTINFO and TYPEINFO (guest heap; offsets still from the
 * table's start), its registers the element's share of the array's */
static struct { u32 tab, base, idx, h; } *ct_el;
static unsigned cap_ct_el;
static u32 ct_element(Obj *o, u32 ci, u32 idx) {
	u32 ti = o->mem + M32(ci + 12), n = M16(ti + 8) ? M16(ti + 8) : 1, h, t, per;
	unsigned k;
	for (k = 0; k < n_ct_el; k++) if (ct_el[k].tab == o->guest && ct_el[k].base == ci && ct_el[k].idx == idx) return ct_el[k].h;
	h = xrc_heap_alloc(36, 1);
	if (!h) return 0;
	t = h + 20;
	memcpy(xrc_mem + h, xrc_mem + ci, 20);
	memcpy(xrc_mem + t, xrc_mem + ti, 16);
	per = M16(ci + 8) / n;
	M16(h + 6) = (u16)(M16(ci + 6) + idx * per); /* RegisterIndex */
	M16(h + 8) = (u16)(per ? per : 1);         /* RegisterCount */
	M32(h + 12) = t - o->mem;                   /* TypeInfo */
	M32(h + 16) = 0;                            /* DefaultValue */
	M16(t + 8) = 0;                             /* Elements: one */
	if (n_ct_el == cap_ct_el) {
		void *q = realloc(ct_el, (cap_ct_el ? 2 * cap_ct_el : 64) * sizeof *ct_el);
		if (!q) return h; /* (not remembered: a second call makes another) */
		ct_el = q; cap_ct_el = cap_ct_el ? 2 * cap_ct_el : 64;
	}
	ct_el[n_ct_el].tab = o->guest; ct_el[n_ct_el].base = ci; ct_el[n_ct_el].idx = idx; ct_el[n_ct_el].h = h;
	n_ct_el++;
	return h;
}
/* a constant table let go: its element handles too (another table at the same address must not find them) */
static void ct_el_drop(Obj *o) {
	unsigned i, k = 0;
	for (i = 0; i < n_ct_el; i++) {
		if (ct_el[i].tab == o->guest) { xrc_heap_free(ct_el[i].h); continue; }
		ct_el[k++] = ct_el[i];
	}
	n_ct_el = k;
}
static u32 ct_handle(Obj *o, u32 h) { /* a handle (or a name) -> CONSTANTINFO, 0 if none */
	u32 i, n = ct_count(o);
	if (!h) return 0;
	for (i = 0; i < n; i++) if (ct_info(o, i) == h) return h;
	for (i = 0; i < n_ct_el; i++) if (ct_el[i].tab == o->guest && ct_el[i].h == h) return h;
	for (i = 0; i < n; i++) if (strcmp(S(ct_base(o) + M32(ct_info(o, i))), S(h)) == 0) return ct_info(o, i);
	return 0;
}
static void hle_D3DXGetShaderConstantTable(XCtx *c) {
	u32 p = A(0), k, i;
	if (!p || !A(1)) RET(D3DERR_INVALIDCALL, 2);
	for (k = 1; k < (1u << 20); k = sh_next(p, k)) { /* tokens after the version */
		u32 t = M32(p + 4 * k);
		if (t == 0x0000ffffu) break;
		if ((t & 0xffffu) == 0xfffeu) {
			u32 len = (t >> 16) & 0x7fffu;
			if (len >= 1 && M32(p + 4 * k + 4) == FOURCC('C', 'T', 'A', 'B')) {
				u32 sz = (len - 1) * 4, m = xrc_heap_alloc((sz < 28 ? 28 : sz) + 1, 1); /* (zeroed, a header's worth at least: a tiny table has 0 constants) */
				if (!m) { M32(A(1)) = 0; RET(E_OUTOFMEMORY, 2); }
				memcpy(xrc_mem + m, xrc_mem + p + 4 * k + 8, sz);
				M8(m + sz) = 0; /* (a name at the very end still ends) */
				ct_validate(m, sz);
				i = new_obj(K_CTAB, &if_ctab);
				OBJ(i).size = sz;
				OBJ(i).mem = m;
				M32(A(1)) = OBJ(i).guest;
				RET(D3D_OK, 2);
			}
		}
	}
	M32(A(1)) = 0;
	RET(0x80004005u /* E_FAIL: no constant table */, 2);
}
static void ct_GetBufferPointer(XCtx *c) { RET(self(c)->mem, 1); }
static void ct_GetBufferSize(XCtx *c) { RET(self(c)->size, 1); }
/* D3DXCONSTANTTABLE_DESC: Creator Version Constants */
static void ct_GetDesc(XCtx *c) {
	Obj *o = self(c);
	M32(A(1)) = o->mem + M32(o->mem + 4);
	M32(A(1) + 4) = M32(o->mem + 8);
	M32(A(1) + 8) = ct_count(o);
	RET(D3D_OK, 2);
}
/* D3DXCONSTANT_DESC: Name RegisterSet RegisterIndex RegisterCount Class Type Rows Columns Elements StructMembers
 * Bytes DefaultValue */
static void ct_GetConstantDesc(XCtx *c) {
	Obj *o = self(c);
	u32 ci = ct_handle(o, A(1)), d = A(2), ti;
	if (!ci) RET(D3DERR_INVALIDCALL, 4);
	if (A(3) && !d) { M32(A(3)) = 1; RET(D3D_OK, 4); }
	ti = o->mem + M32(ci + 12);
	M32(d) = o->mem + M32(ci);
	M32(d + 4) = M16(ci + 4); M32(d + 8) = M16(ci + 6); M32(d + 12) = M16(ci + 8);
	M32(d + 16) = M16(ti); M32(d + 20) = M16(ti + 2); M32(d + 24) = M16(ti + 4); M32(d + 28) = M16(ti + 6);
	M32(d + 32) = M16(ti + 8) ? M16(ti + 8) : 1; M32(d + 36) = M16(ti + 10);
	M32(d + 40) = 4u * M16(ti + 4) * M16(ti + 6) * (M16(ti + 8) ? M16(ti + 8) : 1);
	M32(d + 44) = M32(ci + 16) ? o->mem + M32(ci + 16) : 0;
	if (A(3)) M32(A(3)) = 1;
	RET(D3D_OK, 4);
}
static void ct_GetSamplerIndex(XCtx *c) {
	Obj *o = self(c);
	u32 ci = ct_handle(o, A(1));
	RET(ci && M16(ci + 4) == 3 ? M16(ci + 6) : 0xffffffffu, 2);
}
static void ct_GetConstant(XCtx *c) {
	Obj *o = self(c);
	if (A(1)) xrc_fatal(c, "ID3DXConstantTable::GetConstant of a struct member: not implemented yet");
	RET(A(2) < ct_count(o) ? ct_info(o, A(2)) : 0, 3);
}
static void ct_GetConstantByName(XCtx *c) {
	Obj *o = self(c);
	u32 i, n = ct_count(o);
	if (A(1)) xrc_fatal(c, "ID3DXConstantTable::GetConstantByName in a struct (%s): not implemented yet", S(A(2)));
	for (i = 0; i < n; i++)
		if (strcmp(S(o->mem + M32(ct_info(o, i))), S(A(2))) == 0) RET(ct_info(o, i), 3);
	RET(0, 3);
}
/* GetConstantElement(constant, index): element index of an array constant (0 if none; a constant that is no array has
 * element 0, itself) */
static void ct_GetConstantElement(XCtx *c) {
	Obj *o = self(c);
	u32 ci = ct_handle(o, A(1)), ti, n;
	if (!ci) RET(0, 3);
	ti = o->mem + M32(ci + 12);
	n = M16(ti + 8);
	if (!n) RET(A(2) == 0 ? ci : 0, 3);
	RET(A(2) < n ? ct_element(o, ci, A(2)) : 0, 3);
}

/* ID3DXBuffer: bytes in guest memory (mem, size; freed with the object) -- D3DXSaveSurfaceToFileInMemory's file, a
 * shader compiler's messages */
static u32 new_buffer(const void *p, u32 n) {
	u32 i = new_obj(K_BUF, &if_buf);
	Obj *o = &OBJ(i);
	o->mem = xrc_heap_alloc(n ? n : 1, 1);
	if (!o->mem) { obj_freed(o); guest_free(o->guest); o->kind = K_FREE; return 0; }
	if (p) memcpy(xrc_mem + o->mem, p, n);
	o->size = n;
	return o->guest;
}
static void bf_GetBufferPointer(XCtx *c) { RET(self(c)->mem, 1); }
static void bf_GetBufferSize(XCtx *c) { RET(self(c)->size, 1); }

/* pixel conversion between the common uncompressed formats (through 8-bit ARGB) */
static int px_ok(u32 f) { return f == 21 || f == 22 || f == 32 || f == 33 || f == 23 || f == 25 || f == 24 || f == 26 || f == 28 || f == 50 || f == 51; }
static u32 px_get(u32 f, u32 a) { /* -> A8R8G8B8 */
	u32 v, r, g, b, al;
	switch (f) {
	case 21: return M32(a);
	case 22: return M32(a) | 0xff000000u;
	case 32: v = M32(a); return (v & 0xff00ff00u) | (v & 0xff) << 16 | (v >> 16 & 0xff);
	case 33: v = M32(a); return 0xff000000u | (v & 0xff00u) | (v & 0xff) << 16 | (v >> 16 & 0xff);
	case 23: v = M16(a); r = v >> 11; g = v >> 5 & 63; b = v & 31; return 0xff000000u | (r * 255 / 31) << 16 | (g * 255 / 63) << 8 | b * 255 / 31;
	case 24: case 25: v = M16(a); al = f == 25 ? (v >> 15 ? 255 : 0) : 255; r = v >> 10 & 31; g = v >> 5 & 31; b = v & 31;
		return al << 24 | (r * 255 / 31) << 16 | (g * 255 / 31) << 8 | b * 255 / 31;
	case 26: v = M16(a); return (v >> 12) * 17u << 24 | (v >> 8 & 15) * 17u << 16 | (v >> 4 & 15) * 17u << 8 | (v & 15) * 17u;
	case 28: return (u32)M8(a) << 24;
	case 50: v = M8(a); return 0xff000000u | v << 16 | v << 8 | v;
	case 51: v = M8(a); return (u32)M8(a + 1) << 24 | v << 16 | v << 8 | v;
	}
	return 0;
}
static void px_put(u32 f, u32 a, u32 p) {
	u32 al = p >> 24, r = p >> 16 & 255, g = p >> 8 & 255, b = p & 255;
	switch (f) {
	case 21: case 22: M32(a) = p; break;
	case 32: case 33: M32(a) = al << 24 | b << 16 | g << 8 | r; break;
	case 23: M16(a) = (u16)((r >> 3) << 11 | (g >> 2) << 5 | b >> 3); break;
	case 24: case 25: M16(a) = (u16)((al >> 7) << 15 | (r >> 3) << 10 | (g >> 3) << 5 | b >> 3); break;
	case 26: M16(a) = (u16)((al >> 4) << 12 | (r >> 4) << 8 | (g >> 4) << 4 | b >> 4); break;
	case 28: M8(a) = (u8)al; break;
	case 50: M8(a) = (u8)((r * 77 + g * 151 + b * 28) >> 8); break;
	case 51: M8(a) = (u8)((r * 77 + g * 151 + b * 28) >> 8); M8(a + 1) = (u8)al; break;
	}
}
/* a standalone surface's own memory, made at its first use */
static u32 surface_mem(Obj *o) {
	u32 m = xrc_heap_alloc(pitch_of(o->fmt, o->w) * rows_of(o->fmt, o->h), 1);
	if (!m) xrc_fatal(0, "d3d9: out of guest memory for a %ux%u surface", o->w, o->h);
	return m;
}
/* a surface's memory and pitch (a texture level's, or its own) */
u32 surf_bits(Obj *o, u32 *pitch) {
	*pitch = pitch_of(o->fmt, o->w);
	if (o->parent) return level_mem(obj_of(o->parent), o->face, o->level);
	if (!o->mem) o->mem = surface_mem(o);
	return o->mem;
}
/* ============================================================================================ D3DX through the vtables
 * D3DX works on the objects it is given the way the real DLL does: through their vtables (creating with the device's
 * Create* methods, reading and writing with LockRect / UnlockRect). The game may hand it its own wrappers of the
 * runtime's objects (FF13's proxy device wraps every resource; its methods unwrap and call ours). */
static int mslot(Iface *f, const char *m) {
	int k;
	for (k = 0; k < f->n; k++) if (!strcmp(f->m[k], m)) return k;
	xrc_fatal(0, "d3d9: %s has no method %s", f->iface, m);
	return -1;
}
/* obj->method(args...) through the object's own vtable (n arguments after this) */
static u32 gcall(XCtx *c, u32 obj, Iface *f, const char *m, int n, const u32 *args) {
	u32 a[12];
	int k;
	a[0] = obj;
	for (k = 0; k < n; k++) a[k + 1] = args[k];
	return xrc_call_guest(c, M32(M32(obj) + 4u * (u32)mslot(f, m)), n + 1, a);
}
/* guest scratch memory below the stack (the HLE function's own arguments stay above it) */
static u32 scratch(XCtx *c, u32 n) { c->esp -= (n + 15u) & ~15u; return c->esp; }
typedef struct { u32 bits, pitch, fmt, w, h; } View;
/* a surface (any object with the surface vtable) locked: its description and memory */
static int view_surface(XCtx *c, u32 s, View *v, u32 flags) {
	u32 sp = c->esp, desc = scratch(c, 32), lr = scratch(c, 8), a[3];
	int ok;
	a[0] = desc;
	ok = gcall(c, s, &if_surf, "GetDesc", 1, a) == D3D_OK;
	a[0] = lr; a[1] = 0; a[2] = flags;
	ok = ok && gcall(c, s, &if_surf, "LockRect", 3, a) == D3D_OK;
	if (ok) { v->fmt = M32(desc); v->w = M32(desc + 24); v->h = M32(desc + 28); v->pitch = M32(lr); v->bits = M32(lr + 4); }
	c->esp = sp;
	return ok;
}
static void unview_surface(XCtx *c, u32 s) { gcall(c, s, &if_surf, "UnlockRect", 0, 0); }

/* copies a source image (bits, pitch, format, rect; its size sw x sh, 0 x 0 when not known) into a surface rect: the
 * same format and size row by row, else pixel by pixel (point sampling when the sizes differ). 0: a rect outside its
 * image, or empty / inverted (D3DERR_INVALIDCALL -- copied, its rows would run outside the images and guest memory) */
static int blit_to_surface(const View *d, u32 drect, u32 src, u32 sfmt, u32 spitch, u32 srect, u32 sw, u32 sh) {
	u32 dpitch = d->pitch, dbits = d->bits;
	int dl = 0, dt = 0, dr = (int)d->w, db = (int)d->h, sl, st, sr, sb, x, y;
	if (drect) { dl = (int)M32(drect); dt = (int)M32(drect + 4); dr = (int)M32(drect + 8); db = (int)M32(drect + 12); }
	if (!srect) return 0;
	sl = (int)M32(srect); st = (int)M32(srect + 4); sr = (int)M32(srect + 8); sb = (int)M32(srect + 12);
	if (dl < 0 || dt < 0 || dl >= dr || dt >= db || (u32)dr > d->w || (u32)db > d->h || sl < 0 || st < 0 || sl >= sr || st >= sb ||
	    (sw && ((u32)sr > sw || (u32)sb > sh)))
		return 0;
	if (sfmt == d->fmt && sr - sl == dr - dl && sb - st == db - dt) {
		u32 rows = rows_of(sfmt, (u32)(sb - st)), w = pitch_of(sfmt, (u32)(sr - sl)), k;
		u32 so = is_dxt(sfmt) ? (u32)(st / 4) * spitch + (u32)(sl / 4) * fmt_bytes(sfmt) : (u32)st * spitch + (u32)sl * fmt_bytes(sfmt);
		u32 dof = is_dxt(sfmt) ? (u32)(dt / 4) * dpitch + (u32)(dl / 4) * fmt_bytes(sfmt) : (u32)dt * dpitch + (u32)dl * fmt_bytes(sfmt);
		for (k = 0; k < rows; k++) {
			u32 da = dbits + dof + k * dpitch, sa = src + so + k * spitch; /* (guest addresses: u32, as the game's) */
			if (!guest_span(da, w) || !guest_span(sa, w)) return 0;
			memmove(xrc_mem + da, xrc_mem + sa, w);
		}
		return 1;
	}
	if (!px_ok(sfmt) || !px_ok(d->fmt)) return -1;
	for (y = dt; y < db; y++)
		for (x = dl; x < dr; x++) {
			int sx = sl + (x - dl) * (sr - sl) / (dr - dl), sy = st + (y - dt) * (sb - st) / (db - dt);
			u32 p = px_get(sfmt, src + (u32)sy * spitch + (u32)sx * fmt_bytes(sfmt));
			px_put(d->fmt, dbits + (u32)y * dpitch + (u32)x * fmt_bytes(d->fmt), p);
		}
	return 1;
}
/* D3DXLoadSurfaceFromMemory(dest, destPalette, destRect, src, srcFormat, srcPitch, srcPalette, srcRect, filter, key) */
static void hle_D3DXLoadSurfaceFromMemory(XCtx *c) {
	u32 a[10], k;
	View d;
	int r;
	for (k = 0; k < 10; k++) a[k] = A(k);
	if (!a[0] || !view_surface(c, a[0], &d, 0)) RET(D3DERR_INVALIDCALL, 10);
	r = blit_to_surface(&d, a[2], a[3], a[4], a[5], a[7], 0, 0);
	unview_surface(c, a[0]);
	if (r < 0) xrc_fatal(c, "D3DXLoadSurfaceFromMemory: format %08x -> %08x not implemented yet", a[4], d.fmt);
	RET(r ? D3D_OK : D3DERR_INVALIDCALL, 10);
}
/* D3DXLoadSurfaceFromSurface(dest, destPalette, destRect, src, srcPalette, srcRect, filter, key) */
static void hle_D3DXLoadSurfaceFromSurface(XCtx *c) {
	u32 a[8], k, sp, rect;
	View d, sv;
	int r;
	for (k = 0; k < 8; k++) a[k] = A(k);
	if (!a[0] || !a[3] || !view_surface(c, a[3], &sv, 0x10 /* READONLY */)) RET(D3DERR_INVALIDCALL, 8);
	if (!view_surface(c, a[0], &d, 0)) { unview_surface(c, a[3]); RET(D3DERR_INVALIDCALL, 8); }
	sp = c->esp;
	rect = scratch(c, 16);
	if (a[5]) memcpy(xrc_mem + rect, xrc_mem + a[5], 16);
	else { M32(rect) = 0; M32(rect + 4) = 0; M32(rect + 8) = sv.w; M32(rect + 12) = sv.h; }
	r = blit_to_surface(&d, a[2], sv.bits, sv.fmt, sv.pitch, rect, sv.w, sv.h);
	c->esp = sp;
	unview_surface(c, a[0]);
	unview_surface(c, a[3]);
	if (r < 0) xrc_fatal(c, "D3DXLoadSurfaceFromSurface: format %08x -> %08x not implemented yet", sv.fmt, d.fmt);
	RET(r ? D3D_OK : D3DERR_INVALIDCALL, 8);
}
/* D3DXLoadVolumeFromMemory(dest, destPalette, destBox, src, srcFormat, srcRowPitch, srcSlicePitch, srcPalette, srcBox,
 * filter, key): slice by slice as D3DXLoadSurfaceFromMemory (a D3DBOX starts as a RECT: Left Top Right Bottom, then
 * Front Back); the volume through its vtable (GetDesc: D3DVOLUME_DESC Format .. Width Height Depth; LockBox) */
static void hle_D3DXLoadVolumeFromMemory(XCtx *c) {
	u32 a[11], k, sp, desc, lb, z;
	int r = 1, dfront = 0, dback, sfront, sback;
	View d;
	for (k = 0; k < 11; k++) a[k] = A(k);
	if (!a[0] || !a[3] || !a[8]) RET(D3DERR_INVALIDCALL, 11);
	sp = c->esp;
	desc = scratch(c, 32); lb = scratch(c, 16);
	{
		u32 g[3] = {desc, 0, 0};
		if (gcall(c, a[0], &if_vol, "GetDesc", 1, g) != D3D_OK) { c->esp = sp; RET(D3DERR_INVALIDCALL, 11); }
		g[0] = lb; g[1] = 0; g[2] = 0;
		if (gcall(c, a[0], &if_vol, "LockBox", 3, g) != D3D_OK) { c->esp = sp; RET(D3DERR_INVALIDCALL, 11); }
	}
	d.fmt = M32(desc); d.w = M32(desc + 16); d.h = M32(desc + 20); d.pitch = M32(lb);
	dback = (int)M32(desc + 24);
	if (a[2]) { dfront = (int)M32(a[2] + 16); dback = (int)M32(a[2] + 20); }
	sfront = (int)M32(a[8] + 16); sback = (int)M32(a[8] + 20);
	if (dfront < 0 || dfront >= dback || (u32)dback > M32(desc + 24) || sfront < 0 || sfront >= sback) r = 0; /* (a box outside the volume, or empty) */
	for (z = (u32)dfront; (int)z < dback && r > 0; z++) {
		int sz = dback > dfront ? sfront + ((int)z - dfront) * (sback - sfront) / (dback - dfront) : sfront;
		d.bits = M32(lb + 8) + z * M32(lb + 4);
		r = blit_to_surface(&d, a[2], a[3] + (u32)sz * a[6], a[4], a[5], a[8], 0, 0);
	}
	gcall(c, a[0], &if_vol, "UnlockBox", 0, 0);
	c->esp = sp;
	if (r < 0) xrc_fatal(c, "D3DXLoadVolumeFromMemory: format %08x -> %08x not implemented yet", a[4], d.fmt);
	RET(r ? D3D_OK : D3DERR_INVALIDCALL, 11);
}
unsigned char *xrc_png_encode(const unsigned char *bgrx, int pitch, unsigned w, unsigned h, size_t *size);
/* D3DXSaveSurfaceToFileInMemory(out buffer, format, surface, palette, rect): D3DXIFF_BMP 0 (24-bit), D3DXIFF_PNG 5,
 * D3DXIFF_DDS 4 (A8R8G8B8) of the surface's uncompressed formats */
static void hle_D3DXSaveSurfaceToFileInMemory(XCtx *c) {
	u32 out = A(0), ff_ = A(1), s = A(2), rect = A(4), x, y, l = 0, t = 0, w, h, buf = 0;
	View v;
	u8 *px, *file = 0;
	size_t n = 0;
	if (!out || !s) RET(D3DERR_INVALIDCALL, 5);
	M32(out) = 0;
	if (ff_ != 0 && ff_ != 4 && ff_ != 5) {
		xrc_log("xrc: D3DXSaveSurfaceToFileInMemory: file format %u not implemented (BMP, DDS, PNG are)\n", ff_);
		RET(D3DERR_INVALIDCALL, 5);
	}
	if (!view_surface(c, s, &v, 0x10 /* READONLY */)) RET(D3DERR_INVALIDCALL, 5);
	w = v.w; h = v.h;
	if (rect) { l = M32(rect); t = M32(rect + 4); w = M32(rect + 8) > l ? M32(rect + 8) - l : 0; h = M32(rect + 12) > t ? M32(rect + 12) - t : 0; }
	if (!px_ok(v.fmt) || !w || !h || l >= v.w || t >= v.h || w > v.w - l || h > v.h - t) { /* (no u32 wrap: l + w past 4 G) */
		unview_surface(c, s);
		if (!px_ok(v.fmt)) xrc_log("xrc: D3DXSaveSurfaceToFileInMemory: surface format %08x not implemented\n", v.fmt);
		RET(D3DERR_INVALIDCALL, 5);
	}
	px = (u8 *)malloc((size_t)w * h * 4);
	if (!px) { unview_surface(c, s); RET(0x8007000eu /* E_OUTOFMEMORY */, 5); }
	for (y = 0; y < h; y++)
		for (x = 0; x < w; x++) {
			u32 p = px_get(v.fmt, v.bits + (t + y) * v.pitch + (l + x) * fmt_bytes(v.fmt));
			memcpy(px + ((size_t)y * w + x) * 4, &p, 4); /* (A8R8G8B8 little-endian: B G R A) */
		}
	unview_surface(c, s);
	if (ff_ == 5) file = xrc_png_encode(px, (int)(w * 4), w, h, &n);
	else if (ff_ == 0) { /* BMP: BITMAPFILEHEADER + BITMAPINFOHEADER, 24-bit rows bottom-up, 4-byte aligned */
		u32 row = (3 * w + 3) & ~3u, data = row * h;
		n = 54 + data;
		file = (u8 *)calloc(1, n);
		if (file) {
			u32 hd[13] = {(u32)n, 0, 54, 40, w, h, 1u | 24u << 16, 0, data, 2835, 2835, 0, 0};
			file[0] = 'B'; file[1] = 'M';
			memcpy(file + 2, hd, sizeof hd);
			for (y = 0; y < h; y++)
				for (x = 0; x < w; x++) memcpy(file + 54 + (size_t)(h - 1 - y) * row + 3 * x, px + ((size_t)y * w + x) * 4, 3);
		}
	} else { /* DDS: the header (124 bytes), a 32-bit ARGB pixel format, the rows */
		n = 128 + (size_t)w * h * 4;
		file = (u8 *)calloc(1, n);
		if (file) {
			u32 q[32] = {0};
			q[0] = 0x20534444u; q[1] = 124; q[2] = 0x100f; q[3] = h; q[4] = w; q[5] = 4 * w; /* magic Size Flags Height Width Pitch */
			q[19] = 32; q[20] = 0x41; q[22] = 32; q[23] = 0x00ff0000u; q[24] = 0x0000ff00u; q[25] = 0x000000ffu; q[26] = 0xff000000u;
			q[27] = 0x1000; /* DDSCAPS_TEXTURE */
			memcpy(file, q, sizeof q);
			memcpy(file + 128, px, (size_t)w * h * 4);
		}
	}
	free(px);
	if (file) buf = new_buffer(file, (u32)n);
	free(file);
	if (!buf) RET(0x8007000eu, 5);
	M32(out) = buf;
	RET(D3D_OK, 5);
}
/* D3DXCompileShader(src, len, defines, include, function, profile, flags, out shader, out errors, out constant table)
 * and D3DXCompileShaderFromFileA(file, defines, include, function, profile, flags, out shader, out errors, out table):
 * there is no HLSL compiler here -- E_FAIL, the reason in the error buffer (the game's shaders are precompiled) */
static void compile_fail(u32 shader, u32 errors, u32 table, const char *what) {
	static const char msg[] = "xrc: D3DX has no HLSL compiler in this port (precompiled shaders only)";
	static int logged;
	if (!logged++) xrc_log("xrc: %s: no HLSL compiler (precompiled shaders only)\n", what);
	if (shader) M32(shader) = 0;
	if (table) M32(table) = 0;
	if (errors) M32(errors) = new_buffer(msg, sizeof msg);
}
static void hle_D3DXCompileShader(XCtx *c) { compile_fail(A(7), A(8), A(9), "D3DXCompileShader"); RET(0x80004005u, 10); }
static void hle_D3DXCompileShaderFromFileA(XCtx *c) { compile_fail(A(6), A(7), A(8), "D3DXCompileShaderFromFileA"); RET(0x80004005u, 9); }

u8 *xrc_png_decode(const u8 *d, size_t max, u32 *pw, u32 *ph);
static u32 pow2up(u32 v) { u32 p = 1; while (p < v) p <<= 1; return p; }
/* a DDS file's format (D3DFMT), 0 if not one handled: the DXT FourCCs, 32-bit ARGB / XRGB / ABGR, 16-bit 565 */
static u32 dds_format(u32 h) {
	u32 pf = h + 76, fl = M32(pf + 4), fcc = M32(pf + 8), bits = M32(pf + 12), r = M32(pf + 16), a = M32(pf + 28);
	if (fl & 4) return fcc == 0x74 ? 116 : fcc == 0x71 ? 113 : fcc == 0x72 ? 114 : fcc; /* FourCC (or a D3DFMT number) */
	if (bits == 32) return r == 0x00ff0000u ? (a && (fl & 1) ? 21 : 22) : (a && (fl & 1) ? 32 : 33);
	if (bits == 16 && r == 0xf800u) return 23;
	if (bits == 8 && (fl & 0x20000)) return 50;
	return 0;
}
/* a texture made by the device (its vtable): K_TEX / K_CUBE / K_VTEX; 0 and *hr on failure */
static u32 dx_new(XCtx *c, u32 dev, int kind, u32 w, u32 h, u32 d, u32 mips, u32 usage, u32 fmt, u32 pool, u32 *hr) {
	u32 sp = c->esp, out = scratch(c, 4), a[9], r;
	M32(out) = 0;
	if (kind == K_TEX) {
		a[0] = w; a[1] = h; a[2] = mips; a[3] = usage; a[4] = fmt; a[5] = pool; a[6] = out; a[7] = 0;
		*hr = gcall(c, dev, &if_dev, "CreateTexture", 8, a);
	} else if (kind == K_CUBE) {
		a[0] = w; a[1] = mips; a[2] = usage; a[3] = fmt; a[4] = pool; a[5] = out; a[6] = 0;
		*hr = gcall(c, dev, &if_dev, "CreateCubeTexture", 7, a);
	} else {
		a[0] = w; a[1] = h; a[2] = d; a[3] = mips; a[4] = usage; a[5] = fmt; a[6] = pool; a[7] = out; a[8] = 0;
		*hr = gcall(c, dev, &if_dev, "CreateVolumeTexture", 9, a);
	}
	r = *hr == D3D_OK ? M32(out) : 0;
	c->esp = sp;
	return r;
}
/* a 2D texture's level locked (through its vtable) */
static int view_level(XCtx *c, u32 t, u32 l, View *v) {
	u32 sp = c->esp, desc = scratch(c, 32), lr = scratch(c, 8), a[4];
	int ok;
	a[0] = l; a[1] = desc;
	ok = gcall(c, t, &if_tex, "GetLevelDesc", 2, a) == D3D_OK;
	a[0] = l; a[1] = lr; a[2] = 0; a[3] = 0;
	ok = ok && gcall(c, t, &if_tex, "LockRect", 4, a) == D3D_OK;
	if (ok) { v->fmt = M32(desc); v->w = M32(desc + 24); v->h = M32(desc + 28); v->pitch = M32(lr); v->bits = M32(lr + 4); }
	c->esp = sp;
	return ok;
}
static void unview_level(XCtx *c, u32 t, u32 l) { gcall(c, t, &if_tex, "UnlockRect", 1, &l); }

/* D3DXCreateTextureFromFileInMemoryEx(device, data, size, w, h, mips, usage, fmt, pool, filter, mipfilter, colorkey,
 * D3DXIMAGE_INFO *, palette, texture **). PNG: decoded to RGBA, point-scaled to the requested size (D3DX_DEFAULT:
 * the next power of two), mips box-filtered, stored in the requested format (default A8R8G8B8). DDS (2D): the file's
 * levels as they are (its own format). */
static void hle_D3DXCreateTextureFromFileInMemoryEx(XCtx *c) {
	u32 dev = A(0), p = A(1), n = A(2), info = A(12), tex, fmt = A(7), mips = A(5), tw = A(3), th = A(4), usage = A(6), pool = A(8);
	u32 outp = A(14), hr, nl;
	View v;
	unsigned long long max = n == 0xffffffffu || (unsigned long long)p + n > XRC_GUEST_SIZE ? XRC_GUEST_SIZE - p : n;
	u32 iw, ih, l;
	if (!p || !outp || (unsigned long long)p >= XRC_GUEST_SIZE) RET(D3DERR_INVALIDCALL, 15);
	if (max >= 128 && M32(p) == 0x20534444u /* "DDS " */) {
		u32 h = p + 4, f = dds_format(h), caps2 = M32(h + 108), off = p + 128, nm = M32(h + 24) ? M32(h + 24) : 1;
		iw = M32(h + 12); ih = M32(h + 8);
		if (!f || (caps2 & 0x200200u)) xrc_fatal(c, "D3DX DDS texture: format %08x / caps2 %x not handled yet", f, caps2);
		if (fmt && fmt != 0xffffffffu && fmt != 0xfffffffdu && fmt != f) xrc_fatal(c, "D3DX DDS texture: converting %08x to %08x not handled yet", f, fmt);
		tex = dx_new(c, dev, K_TEX, iw, ih, 1, nm, usage, f, pool, &hr);
		if (!tex) { M32(outp) = 0; RET(hr, 15); }
		nl = gcall(c, tex, &if_tex, "GetLevelCount", 0, 0);
		for (l = 0; l < nl && l < nm; l++) {
			u32 lw = iw >> l ? iw >> l : 1, lh = ih >> l ? ih >> l : 1, rows = rows_of(f, lh), row = pitch_of(f, lw), k;
			if ((unsigned long long)off - p + (unsigned long long)rows * row > max) break; /* (a file shorter than its levels: the rest as made) */
			if (view_level(c, tex, l, &v)) {
				u32 cp = row < v.pitch ? row : v.pitch, kr = rows < rows_of(f, v.h) ? rows : rows_of(f, v.h); /* (never past the level made) */
				for (k = 0; k < kr; k++) memcpy(xrc_mem + v.bits + k * v.pitch, xrc_mem + off + k * row, cp);
				unview_level(c, tex, l);
			}
			off += rows * row;
		}
		if (info) { M32(info) = iw; M32(info + 4) = ih; M32(info + 8) = 1; M32(info + 12) = nm; M32(info + 16) = f; M32(info + 20) = 3; M32(info + 24) = 4; }
		M32(outp) = tex;
		RET(D3D_OK, 15);
	}
	{
		u8 *rgba = xrc_png_decode(xrc_mem + p, (size_t)max, &iw, &ih), *cur;
		u32 cw, ch;
		if (!rgba) xrc_fatal(c, "D3DXCreateTextureFromFileInMemoryEx: not a PNG / DDS the runtime decodes (%02x %02x %02x %02x)", M8(p), M8(p + 1), M8(p + 2), M8(p + 3));
		if (!iw || !ih) { free(rgba); M32(outp) = 0; RET(D3DERR_INVALIDCALL, 15); }
		if (fmt == 0 || fmt == 0xffffffffu || fmt == 0xfffffffdu) fmt = 21;
		if (!px_ok(fmt)) xrc_fatal(c, "D3DX texture from a PNG into format %08x: not handled yet", fmt);
		tw = tw == 0xfffffffeu ? iw : (tw == 0 || tw == 0xffffffffu || tw == 0xfffffffdu) ? pow2up(iw) : tw;
		th = th == 0xfffffffeu ? ih : (th == 0 || th == 0xffffffffu || th == 0xfffffffdu) ? pow2up(ih) : th;
		mips = mips == 0xfffffffdu ? 1 : mips == 0xffffffffu ? 0 : mips;
		tex = dx_new(c, dev, K_TEX, tw, th, 1, mips, usage, fmt, pool, &hr);
		if (!tex) { free(rgba); M32(outp) = 0; RET(hr, 15); }
		nl = gcall(c, tex, &if_tex, "GetLevelCount", 0, 0);
		/* level 0: point-scaled from the image */
		if (!(cur = (u8 *)malloc((size_t)tw * th * 4))) { free(rgba); gcall(c, tex, &if_tex, "Release", 0, 0); M32(outp) = 0; RET(E_OUTOFMEMORY, 15); }
		{ /* (64-bit products: an image and a texture thousands wide overflow u32 -- reads past the image) */
			u32 x, y;
			for (y = 0; y < th; y++)
				for (x = 0; x < tw; x++)
					memcpy(cur + ((size_t)y * tw + x) * 4, rgba + ((size_t)((unsigned long long)y * ih / th) * iw + (size_t)((unsigned long long)x * iw / tw)) * 4, 4);
		}
		free(rgba);
		cw = tw; ch = th;
		for (l = 0; l < nl; l++) {
			u32 x, y;
			if (view_level(c, tex, l, &v)) {
				for (y = 0; y < ch && y < v.h; y++)
					for (x = 0; x < cw && x < v.w; x++) {
						const u8 *q = cur + ((size_t)y * cw + x) * 4;
						px_put(v.fmt, v.bits + y * v.pitch + x * fmt_bytes(v.fmt), (u32)q[3] << 24 | (u32)q[0] << 16 | (u32)q[1] << 8 | q[2]);
					}
				unview_level(c, tex, l);
			}
			if (l + 1 < nl) { /* the next level: 2x2 box */
				u32 nw = cw > 1 ? cw / 2 : 1, nh = ch > 1 ? ch / 2 : 1, k;
				u8 *nx = (u8 *)malloc((size_t)nw * nh * 4);
				if (!nx) break; /* (the smaller levels left as made) */
				for (y = 0; y < nh; y++)
					for (x = 0; x < nw; x++)
						for (k = 0; k < 4; k++) {
							u32 x0 = x * cw / nw, y0 = y * ch / nh, x1 = cw > 1 ? x0 + 1 : x0, y1 = ch > 1 ? y0 + 1 : y0;
							nx[((size_t)y * nw + x) * 4 + k] = (u8)((cur[((size_t)y0 * cw + x0) * 4 + k] + cur[((size_t)y0 * cw + x1) * 4 + k] +
							                                         cur[((size_t)y1 * cw + x0) * 4 + k] + cur[((size_t)y1 * cw + x1) * 4 + k] + 2) / 4);
						}
				free(cur);
				cur = nx; cw = nw; ch = nh;
			}
		}
		free(cur);
		if (info) { M32(info) = iw; M32(info + 4) = ih; M32(info + 8) = 1; M32(info + 12) = 1; M32(info + 16) = 21; M32(info + 20) = 3; M32(info + 24) = 3; }
		M32(outp) = tex;
		RET(D3D_OK, 15);
	}
}

static u32 str_vs, str_ps;
static u32 guest_str(u32 *slot, const char *s) {
	if (!*slot) { *slot = xrc_heap_alloc((u32)strlen(s) + 1, 0); memcpy(S(*slot), s, strlen(s) + 1); }
	return *slot;
}
static void hle_D3DXGetVertexShaderProfile(XCtx *c) { RET(guest_str(&str_vs, "vs_3_0"), 1); }
static void hle_D3DXGetPixelShaderProfile(XCtx *c) { RET(guest_str(&str_ps, "ps_3_0"), 1); }
/* D3DX_DEFAULT (0xffffffff) sizes: 256; mips 0 / D3DX_DEFAULT: the full chain */
static u32 dx_def(u32 v, u32 d) { return v == 0xffffffffu || v == 0 ? d : v; }
static u32 dx_mips(u32 v) { return v == 0xffffffffu ? 0 : v == 0xfffffffeu ? 1 : v; }
static u32 dx_fmt(u32 f) { return f == 0 || f == 0xffffffffu ? 21 : f; }
/* D3DXCreateTexture(device, w, h, mips, usage, fmt, pool, tex **) */
static void hle_D3DXCreateTexture(XCtx *c) {
	u32 a[8], k, hr;
	for (k = 0; k < 8; k++) a[k] = A(k);
	M32(a[7]) = dx_new(c, a[0], K_TEX, dx_def(a[1], 256), dx_def(a[2], 256), 1, dx_mips(a[3]), a[4], dx_fmt(a[5]), a[6], &hr);
	RET(hr, 8);
}
/* D3DXCreateCubeTexture(device, size, mips, usage, fmt, pool, tex **) */
static void hle_D3DXCreateCubeTexture(XCtx *c) {
	u32 a[7], k, hr;
	for (k = 0; k < 7; k++) a[k] = A(k);
	M32(a[6]) = dx_new(c, a[0], K_CUBE, dx_def(a[1], 256), 0, 1, dx_mips(a[2]), a[3], dx_fmt(a[4]), a[5], &hr);
	RET(hr, 7);
}
/* D3DXCreateVolumeTexture(device, w, h, d, mips, usage, fmt, pool, tex **) */
static void hle_D3DXCreateVolumeTexture(XCtx *c) {
	u32 a[9], k, hr;
	for (k = 0; k < 9; k++) a[k] = A(k);
	M32(a[8]) = dx_new(c, a[0], K_VTEX, dx_def(a[1], 256), dx_def(a[2], 256), dx_def(a[3], 1), dx_mips(a[4]), a[5], dx_fmt(a[6]), a[7], &hr);
	RET(hr, 9);
}

/* ============================================================================================ d3d9.dll exports */
static void hle_Direct3DCreate9(XCtx *c) {
	u32 i = new_obj(K_D3D, &if_d3d9);
	fprintf(stderr, "xrc: Direct3DCreate9(%u)\n", A(0));
	RET(OBJ(i).guest, 1);
}
static void hle_D3DPERF_BeginEvent(XCtx *c) { RET(0, 2); }
static void hle_D3DPERF_EndEvent(XCtx *c) { RET(0, 0); }

/* ============================================================================================ the table
 * explicit methods first (hle_find takes the first match), then every method of every interface -> m_generic */
#define D(i, m, f) {"d3d9", i "::" #m, f}
#define GEN_D3D9(m, a) {"d3d9", "IDirect3D9::" #m, m_generic},
#define GEN_DEV(m, a) {"d3d9", "IDirect3DDevice9::" #m, m_generic},
#define GEN_TEX(m, a) {"d3d9", "IDirect3DTexture9::" #m, m_generic},
#define GEN_CUBE(m, a) {"d3d9", "IDirect3DCubeTexture9::" #m, m_generic},
#define GEN_VTEX(m, a) {"d3d9", "IDirect3DVolumeTexture9::" #m, m_generic},
#define GEN_SURF(m, a) {"d3d9", "IDirect3DSurface9::" #m, m_generic},
#define GEN_VOL(m, a) {"d3d9", "IDirect3DVolume9::" #m, m_generic},
#define GEN_VB(m, a) {"d3d9", "IDirect3DVertexBuffer9::" #m, m_generic},
#define GEN_IB(m, a) {"d3d9", "IDirect3DIndexBuffer9::" #m, m_generic},
#define GEN_DECL(m, a) {"d3d9", "IDirect3DVertexDeclaration9::" #m, m_generic},
#define GEN_VS(m, a) {"d3d9", "IDirect3DVertexShader9::" #m, m_generic},
#define GEN_PS(m, a) {"d3d9", "IDirect3DPixelShader9::" #m, m_generic},
#define GEN_QUERY(m, a) {"d3d9", "IDirect3DQuery9::" #m, m_generic},
#define GEN_SB(m, a) {"d3d9", "IDirect3DStateBlock9::" #m, m_generic},
#define GEN_SWAP(m, a) {"d3d9", "IDirect3DSwapChain9::" #m, m_generic},
#define GEN_CTAB(m, a) {"d3d9", "ID3DXConstantTable::" #m, m_generic},
#define GEN_BUF(m, a) {"d3d9", "ID3DXBuffer::" #m, m_generic},
/* IUnknown + IDirect3DResource9 for every interface that has them */
#define COMMON(i) D(i, QueryInterface, m_QueryInterface), D(i, AddRef, m_AddRef), D(i, Release, m_Release), \
	D(i, GetDevice, m_GetDevice)
#define RESOURCE(i) COMMON(i), D(i, GetType, r_GetType), D(i, GetPriority, r_GetPriority), \
	D(i, SetPriority, r_SetPriority), D(i, GetPrivateData, r_GetPrivateData), D(i, SetPrivateData, r_SetPrivateData), \
	D(i, FreePrivateData, r_FreePrivateData)
#define BASETEXTURE(i) RESOURCE(i), D(i, GetLevelCount, t_GetLevelCount), D(i, GetLOD, t_GetLOD), \
	D(i, SetLOD, t_SetLOD), D(i, GetAutoGenFilterType, t_GetAutoGenFilterType)
const XrcImport xrc_hle_d3d9[] = {
	{"d3d9.dll", "Direct3DCreate9", hle_Direct3DCreate9},
	{"d3d9.dll", "D3DPERF_BeginEvent", hle_D3DPERF_BeginEvent},
	{"d3d9.dll", "D3DPERF_EndEvent", hle_D3DPERF_EndEvent},
	{"d3dx9_43.dll", "D3DXGetShaderConstantTable", hle_D3DXGetShaderConstantTable},
	{"d3dx9_43.dll", "D3DXGetVertexShaderProfile", hle_D3DXGetVertexShaderProfile},
	{"d3dx9_43.dll", "D3DXGetPixelShaderProfile", hle_D3DXGetPixelShaderProfile},
	{"d3dx9_43.dll", "D3DXCreateTexture", hle_D3DXCreateTexture},
	{"d3dx9_43.dll", "D3DXCreateTextureFromFileInMemoryEx", hle_D3DXCreateTextureFromFileInMemoryEx},
	{"d3dx9_43.dll", "D3DXLoadSurfaceFromMemory", hle_D3DXLoadSurfaceFromMemory},
	{"d3dx9_43.dll", "D3DXLoadSurfaceFromSurface", hle_D3DXLoadSurfaceFromSurface},
	{"d3dx9_43.dll", "D3DXLoadVolumeFromMemory", hle_D3DXLoadVolumeFromMemory},
	{"d3dx9_43.dll", "D3DXSaveSurfaceToFileInMemory", hle_D3DXSaveSurfaceToFileInMemory},
	{"d3dx9_43.dll", "D3DXCompileShader", hle_D3DXCompileShader},
	{"d3dx9_43.dll", "D3DXCompileShaderFromFileA", hle_D3DXCompileShaderFromFileA},
	{"d3dx9_43.dll", "D3DXCreateCubeTexture", hle_D3DXCreateCubeTexture},
	{"d3dx9_43.dll", "D3DXCreateVolumeTexture", hle_D3DXCreateVolumeTexture},
	D("ID3DXConstantTable", QueryInterface, m_QueryInterface), D("ID3DXConstantTable", AddRef, m_AddRef),
	D("ID3DXConstantTable", Release, m_Release),
	D("ID3DXConstantTable", GetBufferPointer, ct_GetBufferPointer), D("ID3DXConstantTable", GetBufferSize, ct_GetBufferSize),
	D("ID3DXConstantTable", GetDesc, ct_GetDesc), D("ID3DXConstantTable", GetConstantDesc, ct_GetConstantDesc),
	D("ID3DXConstantTable", GetSamplerIndex, ct_GetSamplerIndex), D("ID3DXConstantTable", GetConstant, ct_GetConstant),
	D("ID3DXConstantTable", GetConstantByName, ct_GetConstantByName), D("ID3DXConstantTable", GetConstantElement, ct_GetConstantElement),
	D("ID3DXBuffer", QueryInterface, m_QueryInterface), D("ID3DXBuffer", AddRef, m_AddRef), D("ID3DXBuffer", Release, m_Release),
	D("ID3DXBuffer", GetBufferPointer, bf_GetBufferPointer), D("ID3DXBuffer", GetBufferSize, bf_GetBufferSize),
	D("IDirect3DSwapChain9", GetFrontBufferData, sw_GetFrontBufferData),
	D("IDirect3DDevice9", SetClipPlane, v_SetClipPlane), D("IDirect3DDevice9", GetClipPlane, v_GetClipPlane), D("IDirect3DDevice9", SetMaterial, v_SetMaterial), D("IDirect3DDevice9", GetMaterial, v_GetMaterial), D("IDirect3DDevice9", SetLight, v_SetLight), D("IDirect3DDevice9", GetLight, v_GetLight), D("IDirect3DDevice9", LightEnable, v_LightEnable),
	D("IDirect3DDevice9", GetLightEnable, v_GetLightEnable), D("IDirect3DDevice9", SetClipStatus, v_SetClipStatus), D("IDirect3DDevice9", GetClipStatus, v_GetClipStatus), D("IDirect3DDevice9", SetPaletteEntries, v_SetPaletteEntries), D("IDirect3DDevice9", GetPaletteEntries, v_GetPaletteEntries),
	D("IDirect3DDevice9", SetCurrentTexturePalette, v_SetCurrentTexturePalette), D("IDirect3DDevice9", GetCurrentTexturePalette, v_GetCurrentTexturePalette), D("IDirect3DDevice9", CreateAdditionalSwapChain, v_CreateAdditionalSwapChain), D("IDirect3DDevice9", GetFrontBufferData, v_GetFrontBufferData),
	D("IDirect3D9", QueryInterface, m_QueryInterface), D("IDirect3D9", AddRef, m_AddRef), D("IDirect3D9", Release, m_Release),
	D("IDirect3D9", RegisterSoftwareDevice, d_RegisterSoftwareDevice), D("IDirect3D9", GetAdapterCount, d_GetAdapterCount),
	D("IDirect3D9", GetAdapterIdentifier, d_GetAdapterIdentifier), D("IDirect3D9", GetAdapterModeCount, d_GetAdapterModeCount),
	D("IDirect3D9", EnumAdapterModes, d_EnumAdapterModes), D("IDirect3D9", GetAdapterDisplayMode, d_GetAdapterDisplayMode),
	D("IDirect3D9", CheckDeviceType, d_CheckDeviceType), D("IDirect3D9", CheckDeviceFormat, d_CheckDeviceFormat),
	D("IDirect3D9", CheckDeviceMultiSampleType, d_CheckDeviceMultiSampleType),
	D("IDirect3D9", CheckDepthStencilMatch, d_CheckDepthStencilMatch),
	D("IDirect3D9", CheckDeviceFormatConversion, d_CheckDeviceFormatConversion),
	D("IDirect3D9", GetDeviceCaps, d_GetDeviceCaps), D("IDirect3D9", GetAdapterMonitor, d_GetAdapterMonitor),
	D("IDirect3D9", CreateDevice, d_CreateDevice),
#define DV(m) D("IDirect3DDevice9", m, v_##m)
	D("IDirect3DDevice9", QueryInterface, m_QueryInterface), D("IDirect3DDevice9", AddRef, m_AddRef),
	D("IDirect3DDevice9", Release, m_Release),
	DV(TestCooperativeLevel), DV(GetAvailableTextureMem), DV(GetDirect3D), DV(GetDeviceCaps), DV(GetDisplayMode),
	DV(GetCreationParameters), DV(GetNumberOfSwapChains), DV(GetSwapChain), DV(Reset), DV(Present), DV(GetBackBuffer),
	DV(GetRasterStatus), DV(GetGammaRamp), DV(CreateTexture), DV(CreateVolumeTexture), DV(CreateCubeTexture),
	DV(CreateVertexBuffer), DV(CreateIndexBuffer), DV(CreateRenderTarget), DV(CreateDepthStencilSurface),
	DV(CreateOffscreenPlainSurface), DV(SetRenderTarget), DV(GetRenderTarget), DV(SetDepthStencilSurface),
	DV(GetDepthStencilSurface), DV(SetTexture), DV(GetTexture), DV(SetStreamSource), DV(GetStreamSource),
	DV(SetStreamSourceFreq), DV(GetStreamSourceFreq), DV(SetIndices), DV(GetIndices), DV(DrawPrimitiveUP), DV(DrawIndexedPrimitiveUP), DV(SetVertexDeclaration),
	DV(DrawPrimitive), DV(DrawIndexedPrimitive), DV(Clear), DV(StretchRect), DV(ColorFill), DV(GetRenderTargetData),
	DV(UpdateSurface), DV(UpdateTexture),
	DV(GetVertexDeclaration), DV(SetVertexShader), DV(GetVertexShader), DV(SetPixelShader), DV(GetPixelShader),
	DV(SetFVF), DV(GetFVF), DV(SetRenderState), DV(GetRenderState), DV(SetSamplerState), DV(GetSamplerState),
	DV(SetTextureStageState), DV(GetTextureStageState), DV(SetTransform), DV(GetTransform), DV(SetViewport),
	DV(GetViewport), DV(SetScissorRect), DV(GetScissorRect), DV(SetVertexShaderConstantF),
	DV(GetVertexShaderConstantF), DV(SetPixelShaderConstantF), DV(GetPixelShaderConstantF),
	DV(SetVertexShaderConstantI), DV(GetVertexShaderConstantI), DV(SetPixelShaderConstantI),
	DV(GetPixelShaderConstantI), DV(SetVertexShaderConstantB), DV(GetVertexShaderConstantB),
	DV(SetPixelShaderConstantB), DV(GetPixelShaderConstantB), DV(GetSoftwareVertexProcessing), DV(GetNPatchMode),
	DV(ValidateDevice), DV(EndStateBlock), DV(CreateStateBlock), DV(CreateVertexShader), DV(CreatePixelShader),
	DV(CreateVertexDeclaration), DV(CreateQuery),
	BASETEXTURE("IDirect3DTexture9"), D("IDirect3DTexture9", GetLevelDesc, tx_GetLevelDesc),
	D("IDirect3DTexture9", GetSurfaceLevel, tx_GetSurfaceLevel), D("IDirect3DTexture9", LockRect, tx_LockRect),
	D("IDirect3DTexture9", UnlockRect, tx_UnlockRect),
	BASETEXTURE("IDirect3DCubeTexture9"), D("IDirect3DCubeTexture9", GetLevelDesc, cb_GetLevelDesc),
	D("IDirect3DCubeTexture9", GetCubeMapSurface, cb_GetCubeMapSurface), D("IDirect3DCubeTexture9", LockRect, cb_LockRect),
	D("IDirect3DCubeTexture9", UnlockRect, cb_UnlockRect),
	BASETEXTURE("IDirect3DVolumeTexture9"), D("IDirect3DVolumeTexture9", GetLevelDesc, vt_GetLevelDesc),
	D("IDirect3DVolumeTexture9", LockBox, vt_LockBox), D("IDirect3DVolumeTexture9", UnlockBox, vt_UnlockBox),
	D("IDirect3DVolumeTexture9", GetVolumeLevel, vt_GetVolumeLevel),
	COMMON("IDirect3DVolume9"), D("IDirect3DVolume9", GetPrivateData, r_GetPrivateData), D("IDirect3DVolume9", SetPrivateData, r_SetPrivateData),
	D("IDirect3DVolume9", FreePrivateData, r_FreePrivateData), D("IDirect3DVolume9", GetDesc, vl_GetDesc),
	D("IDirect3DVolume9", LockBox, vl_LockBox), D("IDirect3DVolume9", UnlockBox, vl_UnlockBox),
	D("IDirect3DVolume9", GetContainer, vl_GetContainer),
	RESOURCE("IDirect3DSurface9"), D("IDirect3DSurface9", GetDesc, sf_GetDesc),
	D("IDirect3DSurface9", GetContainer, sf_GetContainer), D("IDirect3DSurface9", LockRect, sf_LockRect),
	D("IDirect3DSurface9", UnlockRect, sf_UnlockRect), D("IDirect3DSurface9", GetDC, sf_GetDC),
	D("IDirect3DSurface9", ReleaseDC, sf_ReleaseDC),
	RESOURCE("IDirect3DVertexBuffer9"), D("IDirect3DVertexBuffer9", Lock, b_Lock),
	D("IDirect3DVertexBuffer9", Unlock, b_Unlock), D("IDirect3DVertexBuffer9", GetDesc, b_GetDesc),
	RESOURCE("IDirect3DIndexBuffer9"), D("IDirect3DIndexBuffer9", Lock, b_Lock),
	D("IDirect3DIndexBuffer9", Unlock, b_Unlock), D("IDirect3DIndexBuffer9", GetDesc, b_GetDesc),
	COMMON("IDirect3DVertexDeclaration9"), D("IDirect3DVertexDeclaration9", GetDeclaration, dc_GetDeclaration),
	COMMON("IDirect3DVertexShader9"), D("IDirect3DVertexShader9", GetFunction, s_GetFunction),
	COMMON("IDirect3DPixelShader9"), D("IDirect3DPixelShader9", GetFunction, s_GetFunction),
	COMMON("IDirect3DQuery9"), D("IDirect3DQuery9", GetType, q_GetType), D("IDirect3DQuery9", GetDataSize, q_GetDataSize),
	D("IDirect3DQuery9", GetData, q_GetData),
	COMMON("IDirect3DStateBlock9"),
	COMMON("IDirect3DSwapChain9"), D("IDirect3DSwapChain9", Present, v_Present_sw),
	D("IDirect3DSwapChain9", GetBackBuffer, sw_GetBackBuffer),
	D("IDirect3DSwapChain9", GetPresentParameters, sw_GetPresentParameters),
	D("IDirect3DSwapChain9", GetDisplayMode, sw_GetDisplayMode), D("IDirect3DSwapChain9", GetRasterStatus, sw_GetRasterStatus),
	I_D3D9(GEN_D3D9) I_DEVICE(GEN_DEV) I_TEXTURE(GEN_TEX) I_CUBE(GEN_CUBE) I_VOLTEX(GEN_VTEX) I_SURFACE(GEN_SURF)
	I_VOLUME(GEN_VOL) I_VB(GEN_VB) I_IB(GEN_IB) I_DECL(GEN_DECL) I_SHADER(GEN_VS) I_SHADER(GEN_PS) I_QUERY(GEN_QUERY)
	I_SB(GEN_SB) I_SWAP(GEN_SWAP) I_CTAB(GEN_CTAB) I_BUF(GEN_BUF)
};
const unsigned xrc_hle_d3d9_n = sizeof xrc_hle_d3d9 / sizeof xrc_hle_d3d9[0];
