/* vk_sort.h - the scene's opaque meshes drawn front to back (2026-12-25; included by vk_d3d9.c after vk_fuse.h).
 *
 * The game draws its opaque meshes by material, the sky first: most of the screen is shaded about twice, what is behind
 * first. Opaque draws that test and write depth (LESSEQUAL) give the same picture in any order, so they are kept as they
 * come (SoRec: the state each was made with) and made nearest first when anything else happens to their targets -- a
 * blended draw, another target, a copy, a clear, the end of the frame: the GPU's depth test then stops most hidden pixels
 * before they are shaded. A mesh's distance: the box around its vertices (computed once a mesh) through the draw's own
 * worldViewProjMatrix (and its first bone); a mesh not understood goes first, in the game's order.
 * XRC_VK_SORT=0: off. Tools: XRC_VK_SORT_LOG=1 a line every 300 frames. */
#define SO_MAX 1024
typedef struct { float d; u32 ord, occ, off, used; u8 nvs, nps, all, late; int method; u32 a[6]; const Obj *o[24]; } SoRec;
typedef struct { const Obj *o; u32 mem; short wvp, sc, of, jt; signed char sk; u8 v, usable; } SoVs;
typedef struct { u32 vb, key[5], t; float lo[3], hi[3]; u8 ok; } SoBox;
static struct { int on, log, busy; u32 n, used, cap; unsigned char *mem; SoRec r[SO_MAX]; u32 rt, ds; double s_f, s_n, s_fl, s_un; } so;
static SoVs so_vs[512];
static SoBox so_box[2048][4]; static u32 so_clock;
static u16 so_gen[65536]; /* (by its vertex buffer's serial: written) */

static SoVs *so_shader(const Obj *o) {
	SoVs *q = &so_vs[(u32)(((uintptr_t)o >> 4) * 2654435761u) >> 23];
	const u8 *b;
	u32 n, k = 1, t, len;
	if (q->o == o && q->mem == o->mem) return q;
	memset(q, 0, sizeof *q);
	q->o = o; q->mem = o->mem; q->wvp = q->sc = q->of = q->jt = -1; q->sk = -1; q->v = 255;
	b = xrc_mem + o->mem; n = o->size / 4;
	while (k + 2 < n) {
		memcpy(&t, b + 4 * k, 4);
		if ((t & 0xffffu) == 0xfffeu) {
			len = (t >> 16) & 0x7fffu;
			if (len >= 9 && !memcmp(b + 4 * k + 4, "CTAB", 4)) {
				const u8 *ct = b + 4 * k + 8;
				u32 csz = (len - 1) * 4, nc, ci, j;
				memcpy(&nc, ct + 12, 4); memcpy(&ci, ct + 16, 4);
				for (j = 0; j < nc && ci + 20 * (j + 1) <= csz; j++) {
					u32 name; u16 set, idx; const char *nm;
					memcpy(&name, ct + ci + 20 * j, 4); memcpy(&set, ct + ci + 20 * j + 4, 2); memcpy(&idx, ct + ci + 20 * j + 6, 2);
					if (name >= csz || !memchr(ct + name, 0, csz - name)) continue;
					nm = (const char *)ct + name;
					if (set == 0 && strstr(nm, "kin")) q->sk = (signed char)idx;
					if (set != 2) continue;
					if (!strcmp(nm, "worldViewProjMatrix") || !strcmp(nm, "localProjectionMatrix")) q->wvp = (short)idx;
					else if (!strcmp(nm, "ModelBBoxScale")) q->sc = (short)idx;
					else if (!strcmp(nm, "ModelBBoxOffSet")) q->of = (short)idx;
					else if (!strcmp(nm, "jointMatrices")) q->jt = (short)idx;
				}
			}
			k += 1 + len;
			continue;
		}
		if ((t & 0xffffu) == 31 && k + 2 < n) { /* dcl_position v# */
			u32 u, r; memcpy(&u, b + 4 * k + 4, 4); memcpy(&r, b + 4 * k + 8, 4);
			if ((u & 0x1f) == 0 && ((u >> 16) & 0xf) == 0 && ((r >> 28) & 7) == 1 && !(r & 0x1800)) q->v = (u8)(r & 0xf);
			k += 3; continue;
		}
		if ((t & 0xffffu) == 0xffffu) break;
		k += 1 + ((t >> 24) & 0xf);
	}
	q->usable = q->wvp >= 0 && q->v != 255 && (q->sk < 0 || q->jt >= 0);
	return q;
}
static float so_half(u32 h) { u32 s = (h & 0x8000) << 16, e = (h >> 10) & 31, m = h & 1023, r; float f; if (!e) return 0; r = s | (e + 112) << 23 | m << 13; memcpy(&f, &r, 4); return f; }
#ifndef XRC_NO_TOOLS
static int so_why(int k, u32 v) { static u32 n; if (so.log && n++ < 24) fprintf(stderr, "xrc: sort: no distance: reason %d, %u\n", k, v); return 0; }
#else
#define so_why(k, v) 0
#endif
/* the box around a draw's vertices, as its position attribute holds them */
static SoBox *so_bounds(int method, const u32 *a) {
	Obj *decl = dev_decl(), *vb;
	u32 e, nel = decl && decl->size ? decl->size - 1 : 0, first = method == 1 ? a[1] + a[2] : a[1], nv = method == 1 ? a[3] : vcount(a[0], a[2]), key[5], h, k, v;
	SoBox *q;
	for (e = 0; e < nel; e++) { u32 p = decl->mem + 8 * e; if (M8(p + 6) == 0 && M8(p + 7) == 0) break; }
	if (e == nel) return so_why(2, nel), (SoBox *)0;
	{
		u32 p = decl->mem + 8 * e, st = M16(p), off = M16(p + 2), ty = M8(p + 4), stride, base;
		if (st >= 3 || !(vb = dev_vb(st)) || !vb->mem) return so_why(3, st), (SoBox *)0;
		stride = dev.stream[st][2]; base = dev.stream[st][1] + first * stride + off;
		key[0] = base; key[1] = nv; key[2] = stride; key[3] = ty; key[4] = so_gen[vb->serial & 65535];
		h = vb->serial * 2654435761u;
		for (k = 0; k < 4; k++) h = (h ^ key[k]) * 0x01000193u;
		q = so_box[(h ^ h >> 15) & 2047];
		for (k = 0; k < 4; k++) if (q[k].vb == vb->serial && !memcmp(q[k].key, key, sizeof key)) { q[k].t = ++so_clock; return q[k].ok ? &q[k] : 0; }
		for (k = 1, v = 0; k < 4; k++) if (q[k].t < q[v].t) v = k;
		q += v; q->t = ++so_clock;
		q->vb = vb->serial; memcpy(q->key, key, sizeof key); q->ok = 0;
		if (!nv || !stride || base + (nv - 1) * stride + (ty == 2 ? 12 : ty == 3 ? 16 : 8) > vb->size || !(ty == 2 || ty == 3 || ty == 7 || ty == 10 || ty == 16)) return so_why(4, ty), (SoBox *)0;
		for (k = 0; k < 3; k++) { q->lo[k] = 1e30f; q->hi[k] = -1e30f; }
		for (v = 0; v < nv; v++) {
			const u8 *s = xrc_mem + vb->mem + base + v * stride;
			for (k = 0; k < 3; k++) {
				float f;
				if (ty <= 3) memcpy(&f, s + 4 * k, 4);
				else { int16_t w; memcpy(&w, s + 2 * k, 2); f = ty == 16 ? so_half((u16)w) : ty == 10 ? (float)w / 32767.0f : (float)w; }
				if (f < q->lo[k]) q->lo[k] = f;
				if (f > q->hi[k]) q->hi[k] = f;
			}
		}
		q->ok = 1;
	}
	return q;
}
/* how far the draw's mesh is: its middle's clip w; -1: not known */
static float so_dist(int method, const u32 *a, const Obj *vso) {
	SoVs *s = so_shader(vso);
	SoBox *b;
	float c[3], x[3], w, r = 0;
	const float *m;
	u32 k;
	if (!s->usable) { so_why(1, (u32)s->wvp << 16 | s->v << 8 | (u8)s->sk); return -1; }
	if (!(b = so_bounds(method, a))) return -1;
	m = dev.vsf + 4 * s->wvp;
	for (k = 0; k < 3; k++) {
		float sc = s->sc >= 0 ? dev.vsf[4 * s->sc + k] : 1, of = s->of >= 0 ? dev.vsf[4 * s->of + k] : 0;
		c[k] = 0.5f * (b->lo[k] + b->hi[k]) * sc + of; x[k] = 0.5f * (b->hi[k] - b->lo[k]) * fabsf(sc);
	}
	if (s->sk >= 0 && dev.vsb[s->sk]) { /* (its first bone's) */
		const float *j = dev.vsf + 4 * s->jt;
		float t[3];
		for (k = 0; k < 3; k++) t[k] = j[4 * k] * c[0] + j[4 * k + 1] * c[1] + j[4 * k + 2] * c[2] + j[4 * k + 3];
		memcpy(c, t, sizeof c);
	}
	{
		u32 i = m[3] || m[7] || m[11] ? 3 : 2; /* (no perspective: by its z) */
		w = c[0] * m[i] + c[1] * m[4 + i] + c[2] * m[8 + i] + m[12 + i];
		if (i == 2) w = w * 0.5f + 1.0f; /* (0..1 and a bit outside: above 0) */
		for (k = 0; k < 3; k++) r += fabsf(x[k] * m[4 * k + i]) * (i == 2 ? 0.5f : 1.0f);
	}
	{ float n = w - r; if (n < 0) n = 0; w = xt(16) ? n : xt(32) ? w : 0.5f * (n + w); }
	return w < 0 ? 0 : w;
}
static u32 so_state(unsigned char *p, int store, const SoRec *r) {
	unsigned char *p0 = p;
	u32 k;
	ZL_CP(ZLO(rt), ZLO(ss));
	for (k = 0; k < 20; k++) if (r->used >> k & 1) ZL_CP(ZLO(ss) + k * sizeof dev.ss[0], ZLO(ss) + (k + 1) * sizeof dev.ss[0]);
	ZL_CP(ZLO(vp), ZLO(vsf)); ZL_CP(ZLO(vsf), ZLO(vsf) + 16 * (size_t)(r->all & 1 ? 256 : r->nvs)); ZL_CP(ZLO(psf), ZLO(psf) + 16 * (size_t)(r->all & 2 ? 224 : r->nps));
	ZL_CP(ZLO(vsi), ZLO(xf));
	return (u32)(p - p0);
}
static int so_cmp(const void *a, const void *b) {
	const SoRec *x = &so.r[*(const u16 *)a], *y = &so.r[*(const u16 *)b];
	if (x->late != y->late) return x->late ? 1 : -1; /* (vk_lazy.h) */
	return x->d < y->d ? -1 : x->d > y->d ? 1 : x->ord < y->ord ? -1 : 1;
}
static Dev so_save;
static void so_flush(void) {
	static u16 ix[SO_MAX];
	u32 k, n = so.n, occ = w_occ;
	if (!n || so.busy) return;
	so.busy = 1; so.n = 0;
	for (k = 0; k < n; k++) ix[k] = (u16)k;
	qsort(ix, n, sizeof ix[0], so_cmp);
	memcpy(DEVR(&so_save), DEVR(&dev), FZ_HI - FZ_LO);
	for (k = 0; k < n; k++) { SoRec *r = &so.r[ix[k]]; if (r->late) zl_split(); so_state(so.mem + r->off, 0, r); w_occ = r->occ; draw_plain(r->method, r->a); }
	w_occ = occ;
	memcpy(DEVR(&dev), DEVR(&so_save), FZ_HI - FZ_LO);
	so.used = 0; so.busy = 0; so.s_fl++;
}
/* whether the order this draw is made in, among others such, changes nothing (w_draw, before anything else sees it) */
static int so_can(int method) {
	Obj *o;
	Res *r;
	u32 f, l;
	if (so.on <= 0) {
		if (so.on < 0) return 0;
		so.on = xrc_getenv("XRC_VK_SORT") && !atoi(xrc_getenv("XRC_VK_SORT")) ? -1 : 1;
		so.log = xrc_tool_env("XRC_VK_SORT_LOG") != 0;
		if (so.on < 0) return 0;
	}
	if (dev.rs[27] || !dev.rs[7] || !dev.rs[14] || dev.rs[23] != 4 || method > 1 || !dev.ds || !dev.rt[0] || dev.rt[1] || dev.rs[195] || dev.rs[175] || (dev.rs[168] & 0xf) == 0 || (dev.freq[0] & 0xc0000000u)) return 0;
	/* (stencil: only what the nearest surface leaves -- always passing, written where the depth test passes) */
	if (dev.rs[52] && !(dev.rs[56] == 8 && dev.rs[53] == 1 && dev.rs[54] == 1 && dev.rs[55] <= 3 && !dev.rs[185])) return 0;
	if (so.n) return dev.rt[0] == so.rt && dev.ds == so.ds;
	if (!(o = dev_rt(0)) || !(r = surface_image(o, &f, &l)) || r->w < 640 || r->w <= r->h || r->d3dfmt == 114) return 0; /* (not the shadow maps, nor LIGHTNING RETURNS' R32F pre-pass: whole rooms in a few meshes, no better by distance) */
	return 1;
}
/* w_draw, after the others: 1: kept */
static int so_draw(int method, const u32 *a) {
	Obj *pso, *vso, *o;
	Shader *ps, *vs;
	SoRec *r;
	u32 k, m = 0;
	if (!(pso = dev_ps()) || !(vso = dev_vs()) || !(ps = shader_of(pso)) || !(vs = shader_of(vso)) || !dev_decl()) return 0;
	if (method == 1 && (!(o = dev_ib()) || streamed(o))) return 0;                                  /* (its data may be rewritten: made now -- in any order) */
	for (k = 0; k < 3; k++) if (dev.stream[k][0] && (!(o = dev_vb(k)) || streamed(o))) return 0;
	if (so.n == SO_MAX) so_flush();
	if (so.used + 20480 > so.cap) { unsigned char *p = (unsigned char *)realloc(so.mem, so.cap + (1u << 20)); if (!p) return 0; so.mem = p; so.cap += 1u << 20; }
	r = &so.r[so.n];
	r->used = 0;
	r->o[0] = vso; r->o[1] = pso; r->o[2] = dev_decl(); r->o[3] = dev_ib(); r->o[4] = dev_vb(0); r->o[5] = dev_vb(1); r->o[6] = dev_vb(2); r->o[7] = 0; m = 8;
	for (k = 0; k < 20; k++) if ((k < 16 ? ps : vs)->info.sampler[k]) { r->used |= 1u << k; if (m < 24) r->o[m++] = dev_tex(k); }
	for (; m < 24; m++) r->o[m] = 0;
	r->all = (u8)((vs->info.max_const >= 256) | (ps->info.max_const >= 224) << 1);
	r->nvs = (u8)(vs->info.max_const < 256 ? vs->info.max_const : 0); r->nps = (u8)(ps->info.max_const < 224 ? ps->info.max_const : 0);
	r->late = (u8)zl.late;
	r->method = method; memcpy(r->a, a, (method == 1 ? 6 : 3) * 4); r->occ = w_occ;
	r->d = so_dist(method, a, vso); r->ord = so.n; r->off = so.used;
	if (r->d < 0) so.s_un++;
	so.used += so_state(so.mem + so.used, 1, r);
	so.rt = dev.rt[0]; so.ds = dev.ds;
	so.n++; so.s_n++;
	return 1;
}
/* an object changes or goes */
static void so_use(const Obj *o, int locked) {
	u32 k, j;
	const Obj *c;
	if (locked && o && o->kind == K_VB) so_gen[o->serial & 65535]++;
	if (!so.n || !o) return;
	c = o->parent ? obj_of(o->parent) : o;
	if (o->guest == so.rt || o->guest == so.ds) { so_flush(); return; }
	for (k = 0; k < so.n; k++) for (j = 0; j < 24; j++) if (so.r[k].o[j] == o || (c && so.r[k].o[j] == c)) { so_flush(); return; }
}
static void so_present(void) {
	so_flush();
	if (so.log && ++so.s_f >= 300) { fprintf(stderr, "xrc: sort: a frame: %.1f draws kept, made at %.2f moments, %.1f without a distance; %.1f copies not made\n", so.s_n / so.s_f, so.s_fl / so.s_f, so.s_un / so.s_f, (double)n_cdead / so.s_f); n_cdead = 0; so.s_f = so.s_n = so.s_fl = so.s_un = 0; }
}
