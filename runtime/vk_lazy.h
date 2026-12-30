/* vk_lazy.h - the depth pre-pass drawn only when something needs it (2026-12-25; included by vk_d3d9.c before the w_* calls).
 *
 * FINAL FANTASY XIII draws its scene's opaque meshes twice: into an R32F target with a depth buffer of its own (the
 * value: the depth itself), then, shaded, into the scene with ANOTHER depth buffer -- so the first pass saves the second
 * nothing. The R32F target is read by one full-screen pass alone, that makes a linear depth of it (fog, soft particles).
 * The scene's own depth buffer holds the same depths by then. So:
 *   - the pre-pass's clear and draws are kept (ZlRec: the state each was made with), not made;
 *   - the scene's draws are matched with them (the same vertex shader, buffers, indices and world / camera constants);
 *   - (XIII-2 and LIGHTNING RETURNS draw the pre-pass with the meshes' whole shaders into a color target nobody reads and a
 *     depth texture, which the linearization reads -- and the scene, again, with another depth buffer: the same here)
 *   - the linear depth is made from the scene's depth buffer; a kept draw the scene did not draw (or drew with another
 *     alpha test) is then drawn into it, the lesser of the two kept (a blend: MIN) by the pre-pass's pixel shader with
 *     the linearization behind it (zl_patch);
 *   - a scene draw that writes depth the pre-pass does not have (an effect, water whose pre-pass is alpha tested) ends
 *     that: the linear depth is made just before it, with the constants of the last frame's -- checked when the game's
 *     own draw comes.
 *   - anything else that reads or writes the pre-pass's target or depth buffer has the kept draws made first, all of them
 *     as the game asked (zl_make): never a wrong picture, at worst the old cost -- and nothing is kept for a while.
 * In battles XIII reads the linear depth once, in the bright pass, a third of the screen's size: it is then made at that
 * size alone (zs_*), a ninth of the pixels, of the same samples (each its texel's middle one). Seen from the frames before;
 * read otherwise after all: made whole then, and not small for a while. Made ahead (above), too: what is left goes into
 * the small one at the game's own draw (2026-12-26). XRC_VK_LAZY_SMALL=0: off.
 * XRC_VK_LAZY_Z=0: off. Tools: XRC_VK_LAZY_LOG=1 a line every 300 frames. */
/* (shader bytecode: a token's register type; destination and source tokens made) */
#define ZRT(t) ((((t) >> 28) & 7) | (((t) >> 8) & 0x18))
static u32 rg_t_(u32 ty, u32 n) { return 0x80000000u | n | (ty & 7) << 28 | (ty & 0x18) << 8; }
static u32 rg_d_(u32 ty, u32 n, u32 mask) { return rg_t_(ty, n) | mask << 16; }
static u32 rg_s_(u32 ty, u32 n, u32 swz) { return rg_t_(ty, n) | swz << 16; }
#define ZL_MAX 1024
typedef struct { unsigned long long key; int method; u32 a[6], nvs, nps, off; u32 occ; u8 at, func, ref, st, hole; const Obj *o[8]; } ZlRec; /* st: 1 the scene drew it (before the linear depth was made) */
static struct {
	int on, log;
	int st;                    /* 0: nothing kept; 1: the pre-pass (or its clear) kept; 2: the same, the linear depth made */
	Obj *pt, *dt;              /* its target's and its depth buffer's objects (the container's of a texture's surface) */
	Res *pr; int dst;          /* (its image; its depth buffer has a stencil part) */
	ZlRec r[ZL_MAX]; u32 n;
	unsigned char *mem; u32 used, cap;
	u32 clr[4][6]; int nclr;
	Res *cl; Obj *clo; unsigned long long cl_f; /* a depth buffer cleared to 1 this frame, nothing drawn into it yet */
	Res *dm; Obj *dmo; int dm_ok;        /* the scene's depth buffer, cleared to 1 since; dm_ok: it holds nothing the pre-pass lacks */
	int late;                  /* (this draw writes depth the pre-pass has not) */
	u32 nm;                    /* the scene's draws matched so far */
	int wait;                  /* the game's linearization came before the scene (XIII-2): it waits until its target is wanted */
	int early;                 /* the linear depth made ahead of the game's own draw */
	int lin_ok, lin_method; u32 lin_a[6], lin_up;   /* the game's linearization: the last frame's */
	unsigned long long lin_frame; int streak;
	Obj *lp;                   /* the pre-pass's target, or its depth buffer, as the linearization read it */
	int whole;                 /* the depth buffer it is (XIII-2, LR) */
	unsigned long long off_until; u32 off_len;
	double s_frames, s_kept, s_left, s_early, s_made, s_off, s_hole; char why[64];
} zl;
static Dev zl_clr_dev[4], zl_lin_dev, zl_save; /* (only [FZ_LO, FZ_HI)) */
#define ZL_PS 256
static Shader *zl_ps[ZL_PS]; static unsigned long long zl_ps_of[ZL_PS]; static u32 zl_nps; /* (by its bytecode's hash) */

static int fu_draw(int method, const u32 *a);
static void fu_target(Obj *s, int make);
static Obj *zl_cont(Obj *s) { return s && s->parent ? obj_of(s->parent) : s; }
/* a pixel shader's part here: 2 the pre-pass's (its color and its depth the interpolated position's z / w, clamped), 3 the
 * linearization's (c0.w / (s0 + c0.z)), 1 none */
static int zl_kind(Shader *s, const Obj *o) {
	const u32 *w = (const u32 *)(xrc_mem + o->mem);
	u32 n = o->size / 4, i = 1, op[8] = {0}, at[8] = {0}, cnt = 0;
	if (s->zl) return s->zl;
	s->zl = 1;
	if (n < 8 || w[0] != 0xffff0300u) return 1;
	while (i < n && (w[i] & 0xffff) != 0xffff) {
		u32 t = w[i], len = (t & 0xffff) == 0xfffe ? (t >> 16) & 0x7fff : (t >> 24) & 0xf;
		if ((t & 0xffff) != 0xfffe && (t & 0xffff) != 31) { memmove(op, op + 1, 7 * 4); memmove(at, at + 1, 7 * 4); op[7] = t & 0xffff; at[7] = i; cnt++; }
		i += 1 + len;
	}
	if (i >= n) return 1;
#define ZT(k, j) (w[at[k] + (j)])
	/* ... rcp r.y, r.y / mul r.x, r.y, r.x / mov_sat r.xyz, r.x / mov oC0.xyz, r / mov oDepth, r.z */
	if (s->info.writes_depth && cnt >= 8 && op[3] == 6 && op[4] == 5 && op[5] == 1 && op[6] == 1 && op[7] == 1 && ZRT(ZT(7, 1)) == 9 && ZRT(ZT(6, 1)) == 8 && (ZT(6, 1) & 0x7ff) == 0 &&
	    ((ZT(6, 1) >> 16) & 0xf) == 7 && ((ZT(5, 1) >> 16) & 0x1f) == 0x17 && ZRT(ZT(6, 2)) == 0 && ZRT(ZT(5, 1)) == 0 && (ZT(5, 1) & 0x7ff) == (ZT(6, 2) & 0x7ff) && (ZT(7, 2) & 0x7ff) == (ZT(6, 2) & 0x7ff) &&
	    ((ZT(6, 2) >> 16) & 0xff) == 0xe4 && ((ZT(7, 2) >> 16) & 0xff) == 0xaa && ((ZT(5, 2) >> 16) & 0xff) == 0 && s->info.max_const <= 200) s->zl = 2;
	/* texld r, v0, s0 / add r.x, r.x, c0.z / rcp r.x, r.x / mul oC0, r.x, c0.w */
	if (cnt == 4 && op[4] == 66 && op[5] == 2 && op[6] == 6 && op[7] == 5 && (ZT(4, 3) & 0x7ff) == 0 && ZRT(ZT(4, 2)) == 1 && ZRT(ZT(5, 3)) == 2 && (ZT(5, 3) & 0x7ff) == 0 && ((ZT(5, 3) >> 16) & 0xff) == 0xaa &&
	    ZRT(ZT(7, 1)) == 8 && ((ZT(7, 1) >> 16) & 0xf) == 0xf && ZRT(ZT(7, 3)) == 2 && (ZT(7, 3) & 0x7ff) == 0 && ((ZT(7, 3) >> 16) & 0xff) == 0xff) s->zl = 3;
	return s->zl;
}
/* a pre-pass pixel shader with the linearization behind it, its constant in c<max_const>; its alpha as it is (the alpha
 * test), no oDepth: ... / add r.x, vPos.z, cK.z / rcp r.x, r.x / mul oC0.xyz, r.x, cK.w (vPos.z: the pixel's depth here, vk_sm3.c) */
static Shader *zl_patch(const Shader *of, const Obj *o) {
	const u32 *w = (const u32 *)(xrc_mem + o->mem);
	u32 n = o->size / 4, i = 1, m = 0, k, *b, K = of->info.max_const, R = 0, vp = 0, j;
	char err[160] = "";
	Shader *s = 0;
	for (k = 0; k < zl_nps; k++) if (zl_ps_of[k] == of->h) return zl_ps[k];
	if (k == ZL_PS || K >= 224 || of->info.uses_ib & 1) return 0;
	if (!(b = (u32 *)malloc((n + 32) * 4))) return 0;
	while (i < n && (w[i] & 0xffff) != 0xffff) {
		u32 t = w[i], len = (t & 0xffff) == 0xfffe ? (t >> 16) & 0x7fff : (t >> 24) & 0xf;
		if ((t & 0xffff) == 31 && ZRT(w[i + 2]) == 17 && !(w[i + 2] & 0x7ff)) vp = 1;
		else if ((t & 0xffff) != 0xfffe && (t & 0xffff) != 81 && (t & 0xffff) != 31) for (j = 1; j <= len; j++) if (ZRT(w[i + j]) == 0 && (w[i + j] & 0x7ff) >= R) R = (w[i + j] & 0x7ff) + 1;
		i += 1 + len;
	}
	b[m++] = w[0];
	if (!vp) { b[m++] = 31 | 2u << 24; b[m++] = 0x80000000u; b[m++] = rg_d_(17, 0, 15); }
	for (i = 1; i < n && (w[i] & 0xffff) != 0xffff;) {
		u32 t = w[i], len = (t & 0xffff) == 0xfffe ? (t >> 16) & 0x7fff : (t >> 24) & 0xf;
		if ((t & 0xffff) == 0xfffe || ((t & 0xffff) == 1 && ZRT(w[i + 1]) == 9)) { /* (a comment; oDepth) */ }
		else for (j = 0; j <= len; j++) b[m++] = w[i + j];
		i += 1 + len;
	}
	b[m++] = 2 | 3u << 24; b[m++] = rg_d_(0, R, 1); b[m++] = rg_s_(17, 0, 0xaa); b[m++] = rg_s_(2, K, 0xaa);
	b[m++] = 6 | 2u << 24; b[m++] = rg_d_(0, R, 1); b[m++] = rg_s_(0, R, 0);
	b[m++] = 5 | 3u << 24; b[m++] = rg_d_(8, 0, 7); b[m++] = rg_s_(0, R, 0); b[m++] = rg_s_(2, K, 0xff);
	b[m++] = 0xffffu;
	s = (Shader *)calloc(1, sizeof *s);
	s->serial = s->inst = ++shader_serial;
	if (R >= 32 || !shader_build(s, b, m, err, sizeof err)) { LOG("xrc: vulkan: a depth pre-pass's pixel shader not patched: %s\n", err); if (R < 32) shader_mods_drop(s); free(s); s = 0; }
	free(b);
	zl_ps_of[k] = of->h; zl_ps[k] = s; zl_nps++;
	return s;
}
static void zl_off(const char *why) { /* (not worth it, or not understood: the game's way for a while) */
	zl.off_len = zl.off_len ? (zl.off_len < 1800 ? zl.off_len * 2 : 3600) : 60;
	zl.off_until = frame_no + zl.off_len;
	snprintf(zl.why, sizeof zl.why, "%s", why);
	zl.s_off++;
	if (zl.log) fprintf(stderr, "xrc: lazy z: frame %llu: off for %u frames: %s\n", (unsigned long long)frame_no, zl.off_len, why);
}
#define ZLO(f) offsetof(Dev, f)
#define ZL_CP(lo, hi) do { size_t n_ = (hi) - (lo); if (store) memcpy(p, (char *)&dev + (lo), n_); else memcpy((char *)&dev + (lo), p, n_); p += (n_ + 7) & ~(size_t)7; } while (0)
/* a kept draw's state, to / from its memory: what a draw of the pre-pass reads of the device */
static void zl_linear(void);
static void zl_fin(void);
static u32 zl_state(unsigned char *p, int store, u32 nvs, u32 nps) {
	unsigned char *p0 = p;
	ZL_CP(ZLO(rt), ZLO(ss)); ZL_CP(ZLO(ss), ZLO(ss) + (zl.whole ? 16 : 1) * sizeof dev.ss[0]);
	ZL_CP(ZLO(vp), ZLO(vsf)); ZL_CP(ZLO(vsf), ZLO(vsf) + 16 * (size_t)nvs); ZL_CP(ZLO(psf), ZLO(psf) + 16 * (size_t)nps);
	ZL_CP(ZLO(vsi), ZLO(xf));
	return (u32)(p - p0);
}
static void zl_swap_in(void) { memcpy(DEVR(&zl_save), DEVR(&dev), FZ_HI - FZ_LO); }
static void zl_swap_out(void) { memcpy(DEVR(&dev), DEVR(&zl_save), FZ_HI - FZ_LO); }
/* the kept clears and draws made, as the game asked for them */
static void zl_make(const char *why) {
	u32 k, occ = w_occ;
	int c;
	if (!zl.st) return;
	zl.st = 0; zl.s_made++;
	zl_off(why);
	zl_swap_in();
	for (c = 0; c < zl.nclr; c++) { memcpy(DEVR(&dev), DEVR(&zl_clr_dev[c]), FZ_HI - FZ_LO); if (npend) pend_use(0); be_clear(zl.clr[c]); }
	for (k = 0; k < zl.n; k++) { zl_state(zl.mem + zl.r[k].off, 0, zl.r[k].nvs, zl.r[k].nps); w_occ = zl.r[k].occ; draw_plain(zl.r[k].method, zl.r[k].a); }
	w_occ = occ;
	if (zl.wait) { zl.wait = 0; memcpy(DEVR(&dev), DEVR(&zl_lin_dev), FZ_HI - FZ_LO); fu_target(zl_lin_dev.rto[0], 0); draw_plain(zl.lin_method, zl.lin_a); }
	zl_swap_out();
}
static int zl_same_rt(Obj *s, Obj *t) { return s && (s == t || (s->parent && obj_of(s->parent) == t)); }
/* the stencil can reject none of its pixels (all of it always passes, so what the pre-pass's stencil part holds matters to
 * no draw of it; made after all, zl_make, they write it as the game asked) */
static int zl_st_ok(void) { return !dev.rs[52] || !zl.dst || (dev.rs[56] == 8 && (!dev.rs[185] || dev.rs[189] == 8)); }
static int zl_at(void) { return dev.rs[15] && dev.rs[25] != 8; }
static unsigned long long zl_key(int method, const u32 *a) {
	unsigned long long h = 0x9e3779b97f4a7c15ull * (u32)(method + 1);
	const u32 *q = (const u32 *)dev.vsf;
	u32 k;
#define ZH(v) (h = (h ^ (v)) * 0xff51afd7ed558ccdull, h ^= h >> 32)
	for (k = 0; k < (method == 1 ? 6u : 3u); k++) ZH(a[k]);
	ZH(dev.vs); ZH(dev.decl); if (method == 1) ZH(dev.ib);
	for (k = 0; k < 3; k++) { ZH(dev.stream[k][0]); ZH(dev.stream[k][1]); }
	ZH(dev.freq[0]);
	for (k = 0; k < 6; k++) ZH(dev.vp[k]);
	for (k = 0; k < 64; k += 2) ZH(q[k] | (unsigned long long)q[k + 1] << 32);
	return h;
#undef ZH
}
/* the linear depth, from the scene's depth buffer (the device's state: the game's linearization, or its last frame's) */
static void zl_linear(void) { /* (so_flush done: the scene's kept draws) */
	tx_over[0] = zl.dm; tx_overo[0] = zl.dmo; tx_overs = 1;
	if (!fu_draw(zl.lin_method, zl.lin_a)) draw_plain(zl.lin_method, zl.lin_a); /* (held, perhaps: vk_fuse.h) */
	tx_over[0] = 0; tx_overo[0] = 0; tx_overs = 0;
}
static struct { int on, in, made, good, rf, rs, e; Res *res; u32 w, h; unsigned long long off_until; double s_small, s_back; } zs;
static int zs_can(void);
static void zs_lin(void);
/* the scene's depth buffer about to get what the pre-pass has not: the linear depth made of it now (the kept opaque draws
 * are in it: so_flush, which calls this before those that are not the pre-pass's) */
static void zl_split(void) {
	if (zl.st != 1 || zl.early || !zl.dm || !zl.dm_ok) return;
	if (zl.wait) { zl_fin(); return; }
	zl.early = 1; zl.s_early++;
	zl_swap_in();
	zs.e = 0;
	if (zs.on > 0 && zs.good >= 8 && frame_no >= zs.off_until && zs_can()) { zs_lin(); zs.e = zs.made = 1; } /* (small) */
	else {
		memcpy(DEVR(&dev), DEVR(&zl_lin_dev), FZ_HI - FZ_LO);
		zl_linear();
		fu_target(zl_lin_dev.rto[0], 1); /* (made: its source changes next) */
	}
	zl_swap_out();
}
/* the kept draws the scene has not made (before the linear depth was): into it, the lesser value kept */
static int fu_third(const Res *b, const Res *s);
static void zl_rest(void) {
	if (xt(1)) return;
	u32 k, rt = zl_lin_dev.rt[0];
	Obj *rto = zl_lin_dev.rto[0];
	float K[4];
	memcpy(K, zl_lin_dev.psf, 16);
	for (k = 0; k < zl.n; k++) {
		Shader *s;
		Obj *pso;
		if (zl.r[k].st) continue;
		zl.s_left++; zl.s_hole += zl.r[k].hole;
		if (zl.r[k].hole && xt(4)) continue;
		if (!zl.r[k].hole && xt(8)) continue;
		zl_state(zl.mem + zl.r[k].off, 0, zl.r[k].nvs, zl.r[k].nps);
		pso = dev_ps();
		if (!pso || !shader_of(pso) || !(s = zl_patch(shader_of(pso), pso))) continue;
		if (zs.in) { dev.vp[2] = zs.w; dev.vp[3] = zs.h; }
		dev.rt[0] = rt; dev.rto[0] = rto; dev.ds = 0; dev.dso = 0;
		dev.rs[7] = dev.rs[14] = dev.rs[52] = 0;
		dev.rs[27] = 1; dev.rs[19] = dev.rs[20] = 2; dev.rs[171] = 4; dev.rs[206] = 0; /* (ONE, ONE, MIN) */
		memcpy(dev.psf + 4 * shader_of(pso)->info.max_const, K, 16);
		fu_target(rto, 0);
		ps_force = s;
		draw_plain(zl.r[k].method, zl.r[k].a);
		ps_force = 0;
	}
}
/* the linear depth (and what is left) at w x h only: can it be? (its image made) */
static int zs_can(void) {
	Obj *lt = zl_cont(zl_lin_dev.rto[0]);
	Res *full = lt ? res_of(lt) : 0;
	u32 k;
	if (!full || zl_lin_dev.vp[0] || zl_lin_dev.vp[1] || zl_lin_dev.vp[2] != full->w || zl_lin_dev.vp[3] != full->h || zl_lin_dev.rs[174] || full->up || full->upof || full->levels != 1 || full->d3dfmt != 114) return 0;
	for (k = 0; k < zl.n; k++) if (!zl.r[k].st) { /* (their viewport: all of it; no scissor) */
		zl_state(zl.mem + zl.r[k].off, 0, zl.r[k].nvs, zl.r[k].nps);
		if (dev.vp[0] || dev.vp[1] || dev.vp[2] != full->w || dev.vp[3] != full->h || dev.rs[174]) return 0;
	}
	return (zs.res = fx_image(zs.res, full, zs.w, zs.h)) != 0;
}
/* the target's image: the small one (in) or its own again */
static void zs_to(int in) {
	static Res *full;
	Obj *lt = zl_cont(zl_lin_dev.rto[0]);
	end_render();
	if (in) { full = res_of(lt); lt->host = zs.res; fix_w = full->w; fix_h = full->h; }
	else { lt->host = full; fix_w = fix_h = 0; memset(cur_rt, 0, sizeof cur_rt); cur_ds = 0; }
	zs.in = in;
}
static void zs_lin(void) {
	fu_target(zl_lin_dev.rto[0], 0);
	zs_to(1);
	memcpy(DEVR(&dev), DEVR(&zl_lin_dev), FZ_HI - FZ_LO);
	dev.vp[2] = zs.w; dev.vp[3] = zs.h;
	tx_over[0] = zl.dm; tx_overo[0] = zl.dmo; tx_overs = 1;
	draw_plain(zl.lin_method, zl.lin_a);
	tx_over[0] = 0; tx_overo[0] = 0; tx_overs = 0;
	zs_to(0);
}
static int zs_make(u32 left) {
	if (!zs_can()) return 0;
	zs_lin();
	if (left) { zs_to(1); zl_rest(); zs_to(0); }
	zs.made = 1; zs.s_small++;
	return 1;
}
/* it is wanted whole */
static void zs_back(void) {
	Obj *lt = zl_cont(zl_lin_dev.rto[0]);
	if (!zs.made) return;
	zs.made = 0; zs.good = 0; zs.off_until = frame_no + 600; zs.s_back++;
	if (!lt || !zl.lin_ok || !res_of(lt)) return;
	if (zl.st == 2 && zl.dm) {
		zl_swap_in();
		memcpy(DEVR(&dev), DEVR(&zl_lin_dev), FZ_HI - FZ_LO);
		tx_over[0] = zl.dm; tx_overo[0] = zl.dmo; tx_overs = 1;
		draw_plain(zl.lin_method, zl.lin_a);
		tx_over[0] = 0; tx_overo[0] = 0; tx_overs = 0;
		zl_rest();
		zl_swap_out();
	} else { /* (another frame's: from the small one) */
		VkImageBlit b;
		Res *full = res_of(lt);
		memset(&b, 0, sizeof b);
		b.srcSubresource.aspectMask = b.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; b.srcSubresource.layerCount = b.dstSubresource.layerCount = 1;
		b.srcOffsets[1].x = (int)zs.res->w; b.srcOffsets[1].y = (int)zs.res->h; b.dstOffsets[1].x = (int)full->w; b.dstOffsets[1].y = (int)full->h; b.srcOffsets[1].z = b.dstOffsets[1].z = 1;
		end_render();
		blit_draw(zs.res, 0, 0, full, 0, 0, &b, 0, 0, 0);
		memset(cur_rt, 0, sizeof cur_rt); cur_ds = 0;
	}
}
/* a draw about to be made: who reads the linear depth; 1 + the sampler to have the small one */
static int zs_look(void) {
	Obj *lt, *pso, *vso;
	const Shader *ps, *vs;
	u32 k, f, l;
	Res *r;
	int q = 0;
	if (zs.on <= 0) { if (zs.on < 0) return 0; zs.on = xrc_getenv("XRC_VK_LAZY_SMALL") && !atoi(xrc_getenv("XRC_VK_LAZY_SMALL")) ? -1 : 1; if (zs.on < 0) return 0; }
	if (!zl.lin_ok || !(lt = zl_cont(zl_lin_dev.rto[0]))) return 0;
	if (!(pso = dev_ps()) || !(vso = dev_vs()) || !(ps = shader_of(pso)) || !(vs = shader_of(vso))) return 0;
	if (zs.made) for (k = 0; k < 4; k++) if (dev_rt(k) && zl_cont(dev_rt(k)) == lt) { zs.rf = 1; zs_back(); }
	for (k = 0; k < 20; k++) if ((k < 16 ? ps : vs)->info.sampler[k] && dev_tex(k) == lt) {
		r = !dev.ds && !dev.rt[1] && dev_rt(0) && k < 16 ? surface_image(dev_rt(0), &f, &l) : 0;
		if (r && !q && !r->up && !r->upof && res_of(lt) && fu_third(res_of(lt), r) && dev.vp[2] == r->w && dev.vp[3] == r->h) { zs.w = r->w; zs.h = r->h; zs.rs = 1; if (zs.made && zs.res && zs.res->w == r->w && zs.res->h == r->h) q = (int)k + 1; else if (zs.made) { zs.rf = 1; zs_back(); } }
		else { zs.rf = 1; if (zs.made) zs_back(); q = 0; }
	}
	return q;
}
/* the linearization that waited: its target is wanted, or what it is made of changes */
static void so_flush(void);
static void zl_fin(void) {
	u32 k, left = 0;
	if (!zl.wait) return;
	so_flush(); /* (the scene's kept draws; one of them may come here itself: zl_split) */
	if (!zl.wait) return;
	for (k = 0; k < zl.n; k++) left += !zl.r[k].st;
	if (!zl.dm || !zl.dm_ok || left * 2 > zl.n + 8) { zl_make(!zl.dm ? "no scene depth" : !zl.dm_ok ? "the scene's depth has more" : "too few of its draws in the scene"); return; }
	zl.wait = 0;
	zl_swap_in();
	memcpy(DEVR(&dev), DEVR(&zl_lin_dev), FZ_HI - FZ_LO);
	zl_linear();
	zl_rest();
	zl_swap_out();
	if (zl.off_len && zl.off_until + 600 < frame_no) zl.off_len = 0;
	zl.st = 2;
}
static void zl_scene_z(void) { zl.dm = zl.cl; zl.dmo = zl.clo; zl.dm_ok = 1; zl.dm->zread = frame_no + 1; /* (read this frame: stored) */ }
/* w_clear: 1: kept */
static int zl_clear(const u32 *a) {
	Obj *s = dev_rt(0), *d = dev_ds();
	Res *r;
	u32 f, l;
	int full;
	if (zl.on <= 0) return 0;
	full = !a[0] && !dev.rs[174];
	if (zl.wait && ((s && zl_cont(s) == zl_cont(zl_lin_dev.rto[0])) || (d && zl.dm && zl_cont(d) == zl.dmo && (a[2] & 2)))) zl_fin();
	if (d && (a[2] & 2) && (r = surface_image(d, &f, &l)) && r->depth) {
		float zv; memcpy(&zv, &a[4], 4);
		if (full && zv == 1.0f && r->samples == 1 && !dev.vp[0] && !dev.vp[1] && dev.vp[2] == r->w && dev.vp[3] == r->h && !(zl.st && zl_cont(d) == zl.dt) && !(!zl.st && ((s && zl_cont(s) == zl.lp) || zl_cont(d) == zl.lp))) { zl.cl = r; zl.clo = zl_cont(d); zl.cl_f = frame_no; }
		else if (r == zl.cl) zl.cl = 0;
	}
	if (zl.st) {
		int p = zl_same_rt(s, zl.pt) && (a[2] & 1), z = d && zl_cont(d) == zl.dt && (a[2] & 6);
		if (!p && !z) {
			if (d && full && (a[2] & 2) && (r = surface_image(d, &f, &l)) && r->depth && r != zl.dm) {
				if (r == zl.cl && r->w == zl.pr->w && r->h == zl.pr->h && !zl.dm) zl_scene_z();
			} else if (d && (a[2] & 2) && (r = surface_image(d, &f, &l)) == zl.dm && zl.dm && zl.st == 1) { u32 k; for (k = 0; k < zl.n; k++) zl.r[k].st = 0; zl.dm_ok = full; }
			return 0;
		}
		if (!full || !zl_same_rt(s, zl.pt) || !d || zl_cont(d) != zl.dt) { zl_make("a part of it cleared"); return 0; }
		if (zl.wait) zl_fin();
		if (zl.n || zl.st == 2 || zl.nclr == 4) zl.st = 0; /* (a new frame's: what was kept is not needed any more) */
	}
	if (!zl.st) {
		if (!zl.lin_ok || zl.streak < 3 || zl.lin_frame + 2 < frame_no || frame_no < zl.off_until || !s || !d || !full || (zl_cont(s) != zl.lp && zl_cont(d) != zl.lp) || dev.rt[1] || il_enabled()) return 0;
		zl.whole = zl_cont(d) == zl.lp;
		r = surface_image(s, &f, &l);
		if (!r || f || l || r->samples != 1 || r->upof || r->up || dev.vp[0] || dev.vp[1] || dev.vp[2] != r->w || dev.vp[3] != r->h) return 0;
		if (!(a[2] & (zl.whole ? 2 : 1))) return 0; /* (what the linearization reads cleared first, or with the other) */
		zl.st = 1; zl.pt = zl_cont(s); zl.dt = zl_cont(d); zl.pr = r; { u32 f2, l2; Res *z = surface_image(d, &f2, &l2); zl.dst = !z || z->stencil; } zl.n = 0; zl.nm = 0; zl.used = 0; zl.nclr = 0; zl.dm = 0; zl.dm_ok = 0; zl.early = 0;
		if (zl.cl && zl.cl_f == frame_no && zl.cl->w == r->w && zl.cl->h == r->h) zl_scene_z(); /* (the game clears the scene's first) */
		zl.s_frames++;
	}
	memcpy(zl.clr[zl.nclr], a, 6 * 4);
	memcpy(DEVR(&zl_clr_dev[zl.nclr]), DEVR(&dev), FZ_HI - FZ_LO);
	zl.nclr++;
	return 1;
}
/* */
static int zl_keep(int method, const u32 *a, Shader *vs, Shader *ps) {
	ZlRec *r;
	if (zl.n >= ZL_MAX || method > 1) return 0;
	if (zl.used + 16384 > zl.cap) { unsigned char *m = (unsigned char *)realloc(zl.mem, zl.cap + (1u << 20)); if (!m) return 0; zl.mem = m; zl.cap += 1u << 20; }
	r = &zl.r[zl.n++];
	r->method = method; memcpy(r->a, a, (method == 1 ? 6 : 3) * 4);
	r->key = zl_key(method, a); r->occ = w_occ;
	r->nvs = vs->info.max_const < 256 ? vs->info.max_const : 256; r->nps = ps->info.max_const < 224 ? ps->info.max_const : 224;
	r->at = (u8)zl_at(); r->func = (u8)dev.rs[25]; r->ref = (u8)dev.rs[24]; r->st = r->hole = 0;
	r->o[0] = dev_ib(); r->o[1] = dev_vb(0); r->o[2] = dev_vb(1); r->o[3] = dev_vb(2); r->o[4] = dev_tex(0); r->o[5] = dev_vs(); r->o[6] = dev_ps(); r->o[7] = dev_decl();
	r->off = zl.used;
	zl.used += zl_state(zl.mem + zl.used, 1, r->nvs, r->nps);
	zl.s_kept++;
	return 1;
}
/* w_draw: 1: done here (kept, or the linear depth made) */
static int zl_draw(int method, const u32 *a) {
	Obj *pso, *vso, *s, *d;
	Shader *ps, *vs;
	u32 k;
	int kd;
	zl.late = 0;
	if (zl.on <= 0) {
		if (zl.on < 0) return 0;
		zl.on = xrc_getenv("XRC_VK_LAZY_Z") && !atoi(xrc_getenv("XRC_VK_LAZY_Z")) ? -1 : 1;
		zl.log = xrc_tool_env("XRC_VK_LAZY_LOG") != 0;
		if (zl.on < 0) return 0;
	}
	if (!(pso = dev_ps()) || !(vso = dev_vs()) || !(ps = shader_of(pso)) || !(vs = shader_of(vso))) { if (zl.st) zl_make("a draw without shaders"); return 0; }
	kd = ps->zl ? ps->zl : zl_kind(ps, pso);
	if (kd == 3 && dev_tex(0) && dev_rt(0) && !dev_ds() && !(method == 2 && vcount(a[0], a[1]) * a[3] > 4096) && method != 3 && method != 1) { /* the linearization */
		Obj *t = dev_tex(0);
		int same = zl.lp == t && zl.lin_frame + 2 >= frame_no;
		if (zl.wait) zl_fin();
		if (zl.st == 1 && zl.whole && t == zl.dt && !zl.early && zl.n && !zl.nm) { /* (the scene comes after it: wait) */
wait_:
			zl.wait = 1;
		} else if (zl.st && t == (zl.whole ? zl.dt : zl.pt)) {
			if (zl.early) {
				if (zl.lin_method != method || memcmp(zl_lin_dev.rt, dev.rt, sizeof dev.rt) || memcmp(zl_lin_dev.vp, dev.vp, sizeof dev.vp) || memcmp(zl_lin_dev.psf, dev.psf, 16)) { zl_make("the linear depth made ahead was another"); kd = 0; }
			} else if (!zl.dm || !zl.dm_ok) { zl_make(zl.dm ? "the scene's depth has more" : "no scene depth"); kd = 0; }
			if (kd) {
				u32 left = 0;
				for (k = 0; k < zl.n; k++) left += !zl.r[k].st;
				if (!zl.nm && zl.n && !zl.early && !zl.wait && zl.whole) goto wait_; /* (nothing of the scene yet) */
				if (left * 2 > zl.n + 8) { zl_make("too few of its draws in the scene"); kd = 0; }
			}
		} else kd = 0;
		/* (kept: its vertices too) */
		memcpy(DEVR(&zl_lin_dev), DEVR(&dev), FZ_HI - FZ_LO);
		memcpy(zl.lin_a, a, (method == 0 ? 3 : 4) * 4);
		zl.lin_method = method;
		if (method == 2) { if (!zl.lin_up) zl.lin_up = xrc_alloc(4096, 16); memcpy(xrc_mem + zl.lin_up, xrc_mem + a[2], vcount(a[0], a[1]) * a[3]); zl.lin_a[2] = zl.lin_up; }
		zl.lin_ok = 1; zl.streak = same ? zl.streak + (zl.lin_frame != frame_no) : 0; zl.lin_frame = frame_no; zl.lp = t;
		if (!kd) return 0;
		if (zl.wait) return 1;
		zl_swap_in();
		{
			u32 left = 0;
			for (k = 0; k < zl.n; k++) left += !zl.r[k].st;
			if (zl.early && zs.e && zs.made) { zs.e = 0; zs.s_small++; if (left) { zs_to(1); zl_rest(); zs_to(0); } } /* (made ahead, small) */
			else if ((zs.e = zs.made = 0, zl.early) || !left || zs.on <= 0 || zs.good < 8 || frame_no < zs.off_until || !zs_make(left)) { /* (nothing left: held, and joined into the pass that reads it, vk_fuse.h) */
				memcpy(DEVR(&dev), DEVR(&zl_save), FZ_HI - FZ_LO);
				if (!zl.early) zl_linear();
				zl_rest();
			}
		}
		zl_swap_out();
		if (zl.off_len && zl.off_until + 600 < frame_no) zl.off_len = 0;
		zl.st = 2;
		return 1;
	}
	s = dev_rt(0); d = dev_ds();
	if (zl.wait) { /* its target read, or drawn into? */
		Obj *lt = zl_cont(zl_lin_dev.rto[0]);
		int w = s && zl_cont(s) == lt;
		for (k = 0; k < 20 && !w; k++) w = (k < 16 ? ps : vs)->info.sampler[k] && dev_tex(k) == lt;
		if (w) zl_fin();
	}
	if (!zl.st) { if (d && zl.cl && dev.rs[7] && dev.rs[14] && zl_cont(d) == zl.clo) zl.cl = 0; return 0; }
	if (zl_same_rt(s, zl.pt)) {
		if ((kd == 2 || zl.whole) && d && zl_cont(d) == zl.dt && zl.st == 1 && !zl.early && dev.rs[7] && (dev.rs[14] ? (zl.whole || !dev.rs[27]) && dev.rs[23] == 4 : zl.whole) && zl_st_ok() && zl_keep(method, a, vs, ps)) {
			if (!dev.rs[14]) zl.r[zl.n - 1].st = 1; /* (only its color, which nothing reads: done with) */
			return 1;
		}
		if (zl.log) fprintf(stderr, "xrc: lazy z: ps %u kind %d (writes z %d) ds %d early %d z %u%u blend %u st %u (func %u two %u ccw %u fail %u/%u/%u) zf %u method %d\n", ps->serial, kd, ps->info.writes_depth, d && zl_cont(d) == zl.dt, zl.early, dev.rs[7], dev.rs[14], dev.rs[27], dev.rs[52], dev.rs[56], dev.rs[185], dev.rs[189], dev.rs[53], dev.rs[54], dev.rs[55], dev.rs[23], method);
		zl_make("another draw into it");
		return 0;
	}
	if (d && zl_cont(d) == zl.dt) { zl_make("its depth buffer used"); return 0; }
	for (k = 0; k < 20; k++) { Obj *t = dev_tex(k); if (t && (t == zl.pt || t == zl.dt) && (k < 16 ? ps : vs)->info.sampler[k]) { zl_make("read by another draw"); return 0; } }
	if (zl.st == 1 && d && dev.rs[7] && dev.rs[14] && zl.dm && !zl.early) { /* the scene's: matched */
		u32 f, l;
		Res *r = surface_image(d, &f, &l);
		if (r == zl.dm) {
			unsigned long long key = zl_key(method, a);
			ZlRec *q = 0;
			static u32 hint;
			u32 j;
			int at = zl_at(), ok = 0;
			if (method <= 1) for (j = 0; j < zl.n; j++) { k = hint + j; if (k >= zl.n) k -= zl.n; if (zl.r[k].key == key && !zl.r[k].st) { q = &zl.r[k]; hint = k + 1; if (hint >= zl.n) hint = 0; break; } }
			if (q) {
				if (!q->at && !at) ok = 1;
				else if (q->at && at && q->func == (u8)dev.rs[25] && q->ref == (u8)dev.rs[24]) ok = 1;
				else if (at && !q->at) ok = 2; /* (the scene's has holes the pre-pass's has not: drawn after, too) */
			}
			if (ok == 1) { q->st = 1; zl.nm++; } else if (ok == 2) q->hole = 1;
			if (!ok && zl.dm_ok) {
				if (zl.log > 0 && zl.s_frames < 400) { static int nl; if (nl++ < 40) fprintf(stderr, "xrc: lazy z: frame %llu: a scene draw writing depth the pre-pass lacks: vs %u ps %u n %u blend %u at %d ref %u func %u; %s at %d ref %u func %u\n", (unsigned long long)frame_no, vs->serial, ps->serial, a[method == 1 ? 5 : 2], dev.rs[27], at, dev.rs[24], dev.rs[25], q ? "its" : "not in it", q ? q->at : 0, q ? q->ref : 0, q ? q->func : 0); }
				if (zl.lin_ok && zl.lin_frame + 2 >= frame_no) zl.late = 1; /* (kept and made after the others, or zl_split now: w_draw) */
				else zl.dm_ok = 0;
			}
		}
	}
	return 0;
}
/* another use of an object (an image copied, filled, read back, locked; anything released): the kept draws made first */
static void zl_use(const Obj *o, const char *why) {
	const Obj *c;
	int rel = why[0] == 'r';
	u32 k, j;
	if (zl.on <= 0 || !o) return;
	c = o->parent ? obj_of(o->parent) : o;
	if (zs.made && c == zl_cont(zl_lin_dev.rto[0])) { if (rel) { zs.made = 0; zs.good = 0; } else zs_back(); }
	if (zl.wait && (c == zl_cont(zl_lin_dev.rto[0]) || c == zl.dmo || (rel && (o == zl_lin_dev.vso || o == zl_lin_dev.pso || o == zl_lin_dev.declo || o == zl_lin_dev.vbo[0])))) zl_fin();
	if (zl.st) {
		if (c == zl.pt || c == zl.dt) zl_make(why);
		else if (o->kind != K_SURF && (rel || o->kind == K_VB || o->kind == K_IB)) /* (a buffer written anew -- already, here: not for a while) */
			for (k = 0; k < zl.n && zl.st; k++) {
				if (zl.r[k].st && zl.st == 1 && !rel) continue;
				for (j = 0; j < 8; j++) if (zl.r[k].o[j] == o) break;
				if (j == 8) continue;
				if (zl.st == 2) zl.st = 0; /* (this frame's: done with) */
				else if (rel) zl_make("a kept draw's object released");
				else { zl_off("a kept draw's buffer written"); break; }
			}
	}
	if (rel && zl.lin_ok) {
		if (c == zl.lp || o == zl_lin_dev.rto[0] || c == zl_cont(zl_lin_dev.rto[0]) || o == zl_lin_dev.vso || o == zl_lin_dev.pso || o == zl_lin_dev.declo || o == zl_lin_dev.vbo[0]) { zl.lin_ok = 0; zl.streak = 0; }
		if (zl.st && zl.dm && o->host == zl.dm) { zl.dm = 0; zl.dm_ok = 0; }
	}
}
static void zl_reset(void) { zs.made = 0; zs.good = 0; zl.wait = 0; zl.st = 0; zl.lin_ok = 0; zl.streak = 0; }
static void zl_present(void) {
	if (zl.wait) zl_fin();
	if (zs.rf) zs.good = 0; else if (zs.rs) zs.good++;
	zs.rf = zs.rs = 0;
	if (zl.log && zl.s_frames >= 300) {
		fprintf(stderr, "xrc: lazy z: of %.0f frames: %.1f draws kept, %.1f made into the linear depth (%.1f of them with holes in the scene), %.2f made ahead, %.0f times all made; off %.0f times (%s); small %.2f, whole after all %.0f\n",
		        zl.s_frames, zl.s_kept / zl.s_frames, zl.s_left / zl.s_frames, zl.s_hole / zl.s_frames, zl.s_early / zl.s_frames, zl.s_made, zl.s_off, zl.why, zs.s_small / zl.s_frames, zs.s_back);
		zs.s_small = zs.s_back = 0;
		zl.s_frames = zl.s_kept = zl.s_left = zl.s_early = zl.s_made = zl.s_off = zl.s_hole = 0;
	}
}
