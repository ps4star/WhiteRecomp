/* vk_fuse.h - full-screen passes computed inside the passes that read them (2026-12-25; included by vk_d3d9.c after vk_lazy.h).
 *
 * After its scene the game draws a chain of full-screen passes, each into a target the next one samples at its own pixel:
 * scene x contact shadows -> + bloom -> color table and vignette -> the HUD's surface (which FXAA makes). Every one writes
 * and reads the whole picture again. Here such a draw is held (FuNode: the state it was made with) and its pixel shader's
 * code put into the shader of the draw that samples its target (sm3_inline: the target's 8-bit rounding kept -- the
 * same picture, bit for bit, at the same size), so the target itself is not drawn at all:
 *   - held: one full-screen quad covering its target (21 / 22 / 114: A8R8G8B8, X8R8G8B8, R32F), no depth, blending, test;
 *     shader without loops, with one texture coordinate, the target's own texel centers;
 *   - read by a draw at the same coordinates (any size: a smaller target's -- the bright pass -- reads through the first
 *     one's sources with its own filter): computed in it, its sources and constants bound there; that draw may be held itself;
 *   - read by anything else: made first, as the game asked. A source of it about to change: made first, too -- unless
 *     the target was seen 60 times in a row not read any more by then (FuKind.dead): not made at all. Read after all
 *     (its picture then an old one): never again.
 *   - the joined shader's pipeline is made by the builder threads: until it is there, the draws are the game's.
 * XRC_VK_FUSE=0: off. Tools: XRC_VK_FUSE_LOG=1. */
#define FU_N 6
#define FU_IN 24
typedef struct {
	int live, method;
	u32 a[4], up;
	Shader *ps;                /* its shader: the game's, or a joined one */
	const u32 *code; u32 ncode;
	Obj *tt; Res *rt; int fmt;
	Obj *in[FU_IN]; u32 nin;
	int kind;
	unsigned long long frame;  /* held in it */
	Res *over[16]; Obj *overo[16]; int overs;  /* (tx_over: the images these samplers read, whatever is bound, and their objects: vk_lazy.h's
	                            * scene depth; the source of a copy held back, pend[]) */
	Dev dev;                   /* ([FZ_LO, FZ_HI)) */
} FuNode;
typedef struct { unsigned long long a, b; u32 zs, fmt; Shader *s; u32 *code, n; Sm3Fuse m; u8 bad, smooth; } FuPair;
/* a shader of additions, multiplications and texture reads alone: of a filtered picture, the filtered result -- near enough
 * for a smaller target's one tap (not the bright pass: its threshold) */
static int fu_smooth(const u32 *w, u32 n) {
	u32 i = 1;
	while (i < n && (w[i] & 0xffff) != 0xffff) {
		u32 t = w[i], op = t & 0xffff;
		if (op != 0xfffe && op != 31 && op != 81 && !(op <= 6 || op == 66 || op == 88 || op == 8 || op == 9 || op == 18)) return 0;
		i += 1 + (op == 0xfffe ? (t >> 16) & 0x7fff : (t >> 24) & 0xf);
	}
	return 1;
}
typedef struct { unsigned long long h; u32 dead, held, used; u8 no, never; } FuKind;
static FuNode *fu_nd; static int fu_live, fu_on;
static FuPair fu_pr[64]; static u32 fu_npr;
static FuKind fu_kd[64]; static u32 fu_nkd;
static Dev fu_save, fu_work;
static int fu_log;
static Res *fu_wov[16]; static Obj *fu_wovo[16]; static int fu_wovs;
#ifndef XRC_NO_TOOLS
#define FU_WHY(...) do { if (fu_log) { static u32 q_[32]; static int nq_; int z_; for (z_ = 0; z_ < nq_ && q_[z_] != ps->serial; z_++) {} if (z_ == nq_ && nq_ < 32) { q_[nq_++] = ps->serial; fprintf(stderr, "xrc: fuse: frame %llu ps %u: ", (unsigned long long)frame_no, ps->serial); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } } while (0)
#else
#define FU_WHY(...) ((void)0)
#endif
static Res *fu_lr; static int fu_lrk; /* (a target made, and read by the draw that could not join it for now: its deadness learned from here) */
/* two targets' images exchanged (the grade writes where the composite's source is, joined it would read its own target) */
static int fu_same(const Obj *a, const Obj *b, const Res *x, const Res *y) { /* (their images can be exchanged) */
	return !(!x || !y || x == y || x->fmt != y->fmt || x->w != y->w || x->h != y->h || x->levels != 1 || y->levels != 1 || x->layers != 1 || y->layers != 1 || x->samples != 1 || y->samples != 1 ||
	    x->up || y->up || x->upof || y->upof || x->can_att != y->can_att || memcmp(&x->sw, &y->sw, sizeof x->sw) || x->kind != y->kind || x->d3dfmt != y->d3dfmt || x->resolved || y->resolved || a->host_owned != b->host_owned);
}
static void fu_xchg(Obj *a, Obj *b, Res *x, Res *y) {
	u8 t;
	a->host = y; b->host = x;
	t = x->cp_dead; x->cp_dead = y->cp_dead; y->cp_dead = t;
	t = x->cp_never; x->cp_never = y->cp_never; y->cp_never = t;
#ifdef RES_CREAD
	x->cread = y->cread = frame_no + 1; /* (dead_color) */
#endif
}
static int fu_swap(Obj *a, Obj *b) {
	Res *x = res_of(a), *y = res_of(b);
	if (!fu_same(a, b, x, y)) return 0;
	end_render();
	fx_pend_settle(x); fx_pend_settle(y);
	fu_xchg(a, b, x, y);
	return 1;
}
static double fu_s[6]; /* held, joined, made, dropped, waited */

static Obj *fu_cont(Obj *s) { return s && s->parent ? obj_of(s->parent) : s; }
static int fu_kind(const Shader *s) {
	u32 k;
	for (k = 0; k < fu_nkd; k++) if (fu_kd[k].h == s->h) return (int)k;
	if (fu_nkd == 64) return -1;
	memset(&fu_kd[fu_nkd], 0, sizeof fu_kd[0]); fu_kd[fu_nkd].h = s->h;
	return (int)fu_nkd++;
}
/* a target watched / stale (Res.fz_watch, fz_stale: 128 + its kind) is read, or drawn over */
static void fu_read(Res *r) {
	if (r->fz_watch >= 128) { fu_kd[r->fz_watch - 128].dead = 0; if (++fu_kd[r->fz_watch - 128].never == 200) fu_kd[r->fz_watch - 128].never = 199; r->fz_watch = 0; }
	if (r->fz_stale >= 128) {
		FuKind *k = &fu_kd[r->fz_stale - 128];
		k->no = 1; k->never = 255; r->fz_stale = 0; n_fmiss++;
		xrc_log("xrc: vulkan: a full-screen pass taken for not needed (pixel shader %016llx) was read after all: made always from here on\n", k->h);
	}
}
static void fu_write(Res *r) { if (r->fz_watch >= 128) { fu_kd[r->fz_watch - 128].dead++; r->fz_watch = 0; } if (r->fz_stale >= 128) r->fz_stale = 0; }
static void fu_run(FuNode *n) { /* (the device's state already kept by the caller) */
	memcpy(DEVR(&dev), DEVR(&n->dev), FZ_HI - FZ_LO);
	ps_force = n->ps;
	{
		Res *o[16]; int os = tx_overs;
		memcpy(o, tx_over, sizeof o); memcpy(tx_over, n->over, sizeof o); tx_overs = n->overs;
		draw_plain(n->method, n->a);
		memcpy(tx_over, o, sizeof o); tx_overs = os;
	}
	ps_force = 0;
}
static void fu_drop(FuNode *n) { n->live = 0; fu_live--; }
static void fu_make(FuNode *n, const char *why) {
	if (!n->live) return;
	fu_drop(n);
	fu_s[2]++;
	if (fu_log > 1) fprintf(stderr, "xrc: fuse: frame %llu: ps %u made: %s\n", (unsigned long long)frame_no, n->ps->serial, why);
	memcpy(DEVR(&fu_save), DEVR(&dev), FZ_HI - FZ_LO);
	fu_run(n);
	memcpy(DEVR(&dev), DEVR(&fu_save), FZ_HI - FZ_LO);
}
/* the object c (an image's container) is about to change: all of it (full) or a part */
static void fu_change(const Obj *c, int full, const FuNode *but) {
	int i; u32 j;
	if (!fu_live || !c) return;
	for (i = 0; i < FU_N; i++) {
		FuNode *n = &fu_nd[i];
		if (!n->live || n == but) continue;
		for (j = 0; j < n->nin; j++) if (n->in[j] == c) break;
		if (j < n->nin) {
			FuKind *k = &fu_kd[n->kind];
			if (n->tt != c && n->frame != frame_no && k->dead >= 60 && !k->never) { n->rt->fz_stale = (u8)(128 + n->kind); fu_drop(n); fu_s[3]++; }
			else { Res *r = n->rt; fu_make(n, "a source changes"); if (n->tt != c && n->frame != frame_no) r->fz_watch = (u8)(128 + n->kind); }
			continue;
		}
		if (n->tt == c) { if (full) { fu_kd[n->kind].dead++; fu_drop(n); fu_s[3]++; } else fu_make(n, "drawn over in part"); }
	}
}
/* c read, whole, by something not a draw; w: written */
static void fu_use(const Obj *o, int w, const char *why) {
	int i;
	const Obj *c;
	if (!fu_live || !o) return;
	c = o->parent ? obj_of(o->parent) : o;
	for (i = 0; i < FU_N; i++) if (fu_nd[i].live && fu_nd[i].tt == c) fu_make(&fu_nd[i], why);
	if (w) fu_change(c, 0, 0);
}
/* drawn into, by a draw not the game's own (vk_lazy.h) */
static void fu_target(Obj *s, int make) { if (!fu_live || !s) return; if (make) fu_use(s, 0, "wanted"); else fu_change(fu_cont(s), 0, 0); }
static Res *r_cur_ds(void) { Obj *d = dev_ds(); u32 f, l; return d ? surface_image(d, &f, &l) : 0; }
static void fu_release(const Obj *o) {
	if (fu_lr && o->host == fu_lr) fu_lr = 0;
	int i; u32 j;
	if (!fu_live) return;
	for (i = 0; i < FU_N; i++) {
		FuNode *n = &fu_nd[i];
		if (!n->live) continue;
		if (n->tt == o || n->dev.rto[0] == o) { fu_drop(n); continue; }
		for (j = 0; j < n->nin; j++) if (n->in[j] == o) break;
		if (j < n->nin || n->dev.vso == o || n->dev.pso == o || n->dev.declo == o || (n->method == 0 && (n->dev.vbo[0] == o || n->dev.vbo[1] == o))) fu_make(n, "an object of it released");
	}
}
static void fu_buf(const Obj *o) { int i; for (i = 0; fu_live && i < FU_N; i++) if (fu_nd[i].live && fu_nd[i].method == 0 && (fu_nd[i].dev.vbo[0] == o || fu_nd[i].dev.vbo[1] == o)) fu_make(&fu_nd[i], "its vertices rewritten"); }
static void fu_reset(void) { int i; fu_lr = 0; if (fu_live) for (i = 0; i < FU_N; i++) if (fu_nd[i].live) fu_drop(&fu_nd[i]); }

/* every vertex: its texture coordinate (semantic) that of its own position in a w x h target; cover: all of the target
 * covered. Both to a pixel: the games' quads are moved by half a pixel of 1280 x 720 -- downwards, the wrong way: at 1080p
 * their passes shift the picture by 1/8 of a pixel to the side and up to 7/8 down, each again, blurred by the filter on
 * the way; joined, once at most. */
static int fu_uv(const FzGeo *g, int usage, int index, u32 w, u32 h, int cover) {
	float minx = 1e30f, maxx = -1e30f, miny = 1e30f, maxy = -1e30f;
	u32 v;
	for (v = 0; v < g->nv; v++) {
		const float *p = fz_out(g, v, 0, 0), *t = fz_out(g, v, usage, index);
		if (!p || !t || !fz_near(p[3], 1.0f, 1e-6f)) return 0;
		if (!fz_near(t[0], (p[0] + 1.0f) * 0.5f + 0.5f / (float)w, 1.01f / (float)w) || !fz_near(t[1], (1.0f - p[1]) * 0.5f + 0.5f / (float)h, 1.01f / (float)h)) return 0;
		if (p[0] < minx) minx = p[0];
		if (p[0] > maxx) maxx = p[0];
		if (p[1] < miny) miny = p[1];
		if (p[1] > maxy) maxy = p[1];
	}
	return !cover || (g->nv == 4 && minx < -1.0f + 2.01f / (float)w && maxx > 1.0f - 2.01f / (float)w && maxy > 1.0f - 2.01f / (float)h && miny < -1.0f + 2.01f / (float)h);
}
/* a smaller target's texel centers those of a bigger one's texels (a third of the size, a fifth ..; to a texel at the far end) */
static int fu_third(const Res *b, const Res *s) {
	u32 k = (b->w + s->w / 2) / s->w;
	return k >= 3 && (k & 1) && b->w >= k * s->w - 1 && b->w <= k * s->w + k && b->h >= k * s->h - 1 && b->h <= k * s->h + k;
}
static FuPair *fu_pair(const FuNode *n, const Shader *b, const u32 *bc, u32 bn, u32 zs) {
	u32 k, buf[8192], m;
	char err[160] = "";
	FuPair *p;
	for (k = 0; k < fu_npr; k++) if (fu_pr[k].a == n->ps->h && fu_pr[k].b == b->h && fu_pr[k].zs == zs && fu_pr[k].fmt == (u32)n->fmt) return &fu_pr[k];
	if (fu_npr == 64) return 0;
	p = &fu_pr[fu_npr++];
	memset(p, 0, sizeof *p);
	p->a = n->ps->h; p->b = b->h; p->zs = zs; p->fmt = (u32)n->fmt;
	m = sm3_inline(n->code, n->ncode, bc, bn, zs, n->fmt, buf, 8192, &p->m, err, sizeof err);
	if (m) {
		p->s = (Shader *)calloc(1, sizeof(Shader));
		p->s->serial = p->s->inst = ++shader_serial;
		if (!shader_build(p->s, buf, m, err, sizeof err)) { shader_mods_drop(p->s); free(p->s); p->s = 0; }
		else if ((p->code = (u32 *)malloc(m * 4))) { memcpy(p->code, buf, m * 4); p->n = m; }
	}
	if (!p->s || !p->code) p->bad = 1;
	p->smooth = (u8)fu_smooth(n->code, n->ncode);
	if (fu_log || vlog) fprintf(stderr, "xrc: vulkan: full-screen pass (pixel shader %u) %s pixel shader %u's s%u%s%s\n", n->ps->serial, p->bad ? "not joined with" : "joined into", b->serial, zs, p->bad ? ": " : "", p->bad ? err : "");
	return p;
}
/* w_draw: 1: done here (held, or drawn joined) */
static Shader *fu_alt; static const u32 *fu_altc; static u32 fu_altn; /* (vk_glare.h: this draw's pixel shader, not the device's) */
static int fu_draw(int method, const u32 *a) {
	Obj *pso, *vso, *c0;
	Shader *ps, *vs, *cur;
	const u32 *code; u32 ncode, k, f, l;
	int pp = -1, i, quad, nrd = 0, rd_i[8], joined = 0, used[FU_N] = {0};
	Res *rt;
	FuNode *n;
	if (fu_on <= 0) {
		if (fu_on < 0) return 0;
		fu_on = xrc_getenv("XRC_VK_FUSE") && !atoi(xrc_getenv("XRC_VK_FUSE")) ? -1 : 1;
		fu_log = xrc_tool_env("XRC_VK_FUSE_LOG") ? atoi(xrc_tool_env("XRC_VK_FUSE_LOG")) : 0;
		if (fu_on < 0 || !(fu_nd = (FuNode *)calloc(FU_N, sizeof *fu_nd))) { fu_on = -1; return 0; }
	}
	quad = (method == 0 && a[2] == 2) || (method == 2 && a[1] == 2);
	c0 = dev_rt(0) ? fu_cont(dev_rt(0)) : 0;
	if (fu_lr) { if (!fu_lr->fz_watch && !fu_lr->fz_stale) fu_lr->fz_watch = (u8)(128 + fu_lrk); fu_lr = 0; }
	if (!fu_live && !quad) return 0;
	if (!(pso = dev_ps()) || !(vso = dev_vs()) || !(ps = fu_alt ? fu_alt : shader_of(pso)) || !(vs = shader_of(vso))) return 0;
	/* what it reads of the held ones' */
	if (fu_live) for (k = 0; k < 20; k++) {
		Obj *t = (k < 16 ? ps : vs)->info.sampler[k] ? dev_tex(k) : 0;
		if (!t) continue;
		for (i = 0; i < FU_N; i++) if (fu_nd[i].live && fu_nd[i].tt == t) {
			if (k >= 16 || nrd == 8 || used[i]) { fu_make(&fu_nd[i], "read by a vertex shader, or twice"); break; }
			used[i] = 1; rd_i[nrd++] = (int)k << 8 | i;
			break;
		}
	}
	cur = ps; code = fu_alt ? fu_altc : (const u32 *)(xrc_mem + pso->mem); ncode = fu_alt ? fu_altn : pso->size / 4;
	rt = c0 && !dev.rt[1] ? surface_image(dev_rt(0), &f, &l) : 0;
	if (rt && (f || l)) rt = 0;
	if (nrd) {
		FzGeo g;
		int ok = rt && (method == 0 || method == 2) && !ps->info.uses_vpos && vcount(a[0], method == 0 ? a[2] : a[1]) <= 6 && !il_enabled() && fz_geo(&dev, method, a, &g);
		memcpy(DEVR(&fu_work), DEVR(&dev), FZ_HI - FZ_LO);
		memcpy(fu_wov, tx_over, sizeof fu_wov); memcpy(fu_wovo, tx_overo, sizeof fu_wovo); fu_wovs = tx_overs;
		for (i = 0; ok && i < nrd; i++) {
			u32 zs = (u32)rd_i[i] >> 8, j;
			FuPair *p;
			n = &fu_nd[rd_i[i] & 0xff];
			if (dev.ss[zs][11] || n->tt == c0 || !(p = fu_pair(n, cur, code, ncode, zs)) || p->bad || p->m.tc_usage == 255) { ok = 0; FU_WHY("s%u: srgb %u, own target %d, no joined shader", zs, dev.ss[zs][11], n->tt == c0); break; }
			if (!(rt->w == n->rt->w && rt->h == n->rt->h) && !p->smooth && !(p->m.dim_c && fu_third(n->rt, rt))) { ok = 0; FU_WHY("s%u: another size, not smooth", zs); break; }
			if (rt->w == n->rt->w && rt->h == n->rt->h ? !fu_uv(&g, p->m.tc_usage, p->m.tc_index, rt->w, rt->h, 0) : 0) { ok = 0; if (fu_log) { static int nl; if (nl++ < 20) fprintf(stderr, "xrc: fuse: ps %u reads at other coordinates\n", ps->serial); } break; }
			for (j = 0; j < 16; j++) if (p->m.a_samplers >> j & 1) {
				u32 to = j + p->m.s_off;
				Res *sr = n->over[j] ? n->over[j] : n->dev.texo[j] && n->dev.texo[j]->kind == K_TEX ? res_of(n->dev.texo[j]) : 0;
				if (!n->over[j] && n->dev.texo[j] == c0) { /* (its source is this draw's target) */
					if (pp >= 0 || n->tt->kind != K_TEX || c0->kind != K_TEX || !quad || !fu_uv(&g, p->m.tc_usage, p->m.tc_index, rt->w, rt->h, 1) || dev_ds() || dev.rs[27] || dev.rs[15] || (dev.rs[168] & 0xf) != 0xf || dev.rs[174] ||
					    dev.vp[0] || dev.vp[1] || dev.vp[2] != rt->w || dev.vp[3] != rt->h || n->frame != frame_no) { ok = 0; FU_WHY("s%u: its source s%u is the target", zs, j); break; }
					pp = rd_i[i] & 0xff; sr = rt; /* (exchanged below) */
				}
				fu_work.tex[to] = n->dev.tex[j]; fu_work.texo[to] = n->dev.texo[j];
				memcpy(fu_work.ss[to], n->dev.ss[j], sizeof dev.ss[0]);
				fu_wov[to] = n->over[j]; fu_wovo[to] = n->overo[j];
				if (pp == (rd_i[i] & 0xff) && !n->over[j] && n->dev.texo[j] == c0) { fu_wov[to] = rt; fu_wovo[to] = n->tt; fu_wovs = 1; }
				else if (n->over[j]) { fu_wovs = 1; if (sr == rt || n->overo[j] == c0 || r_cur_ds() == sr) { ok = 0; FU_WHY("s%u: its source (held copy) s%u is the target", zs, j); break; } }
				if (sr && sr->w == n->rt->w && sr->h == n->rt->h && !(rt->w == n->rt->w && rt->h == n->rt->h)) { fu_work.ss[to][5] = dev.ss[zs][5]; fu_work.ss[to][6] = dev.ss[zs][6]; }
			}
			memcpy(fu_work.psf + 4 * p->m.c_off, n->dev.psf, 16 * p->m.a_consts);
			if (p->m.dim_c) { float *q = (float *)fu_work.psf + 4 * p->m.dim_c; q[0] = 1.0f / (float)n->rt->w; q[1] = 1.0f / (float)n->rt->h; q[2] = q[3] = 0; }
			fu_work.tex[zs] = 0; fu_work.texo[zs] = 0;
			cur = p->s; code = p->code; ncode = p->n;
		}
		if (!rt || ps->info.uses_vpos) FU_WHY("target %d vpos %d", rt != 0, ps->info.uses_vpos); else if (!ok) FU_WHY("(or: not a simple draw, method %d)", method);
		if (ok) { /* its pipeline there? */
			memcpy(DEVR(&fu_save), DEVR(&dev), FZ_HI - FZ_LO);
			memcpy(DEVR(&dev), DEVR(&fu_work), FZ_HI - FZ_LO);
			ps_force = cur; fu_dry = 1;
			be_draw2(method, a); /* (its textures' images: not looked at) */
			ps_force = 0;
			if (fu_dry != 2) { ok = 0; fu_s[4]++; FU_WHY("its pipeline not there"); }
			fu_dry = 0;
			memcpy(DEVR(&dev), DEVR(&fu_save), FZ_HI - FZ_LO);
		}
		if (ok && pp >= 0) {
			FuKind *k = &fu_kd[fu_nd[pp].kind];
			if (k->dead < 60 || k->never || !fu_swap(c0, fu_nd[pp].tt)) { /* (first seen that nothing else reads it) */
				Res *r = fu_nd[pp].rt;
				for (i = 0; i < nrd; i++) fu_make(&fu_nd[rd_i[i] & 0xff], "its source is the reader's target");
				fz_write(rt); fu_change(c0, 1, 0);
				ps_force = fu_alt;
				draw_plain(method, a);
				ps_force = 0;
				if (!k->never) { fu_lr = r; fu_lrk = fu_nd[pp].kind; }
				return 1;
			}
			rt = fu_nd[pp].rt; /* (c0's now; the other's holds what its source was) */
			fz_write(rt);
			fu_nd[pp].rt = res_of(fu_nd[pp].tt); fu_nd[pp].rt->fz_watch = 0; fu_nd[pp].rt->fz_stale = (u8)(128 + fu_nd[pp].kind);
			fu_drop(&fu_nd[pp]); fu_s[3]++;
		}
		if (!ok) { for (i = 0; i < nrd; i++) fu_make(&fu_nd[rd_i[i] & 0xff], "read otherwise"); cur = ps; code = fu_alt ? fu_altc : (const u32 *)(xrc_mem + pso->mem); ncode = fu_alt ? fu_altn : pso->size / 4; }
		else { joined = 1; fu_s[1]++; if (fu_log > 1) fprintf(stderr, "xrc: fuse: frame %llu: ps %u joined into (ps %u)\n", (unsigned long long)frame_no, cur->serial, ps->serial); for (i = 0; i < nrd; i++) { fu_kd[fu_nd[rd_i[i] & 0xff].kind].used++; } }
	}
	/* held? */
	n = 0;
	if (quad && rt && !dev_ds() && !dev.rs[27] && !dev.rs[15] && (dev.rs[168] & 0xf) == 0xf && !dev.rs[194] && !dev.rs[174] && !dev.rs[152] &&
	    rt->levels == 1 && rt->layers == 1 && rt->samples == 1 && (rt->d3dfmt == 21 || rt->d3dfmt == 22 || rt->d3dfmt == 114) && !rt->depth && !rt->up && !rt->upof && rt->w * rt->h >= 640u * 360u &&
	    !dev.vp[0] && !dev.vp[1] && dev.vp[2] == rt->w && dev.vp[3] == rt->h && (method == 0 || vcount(a[0], a[1]) * a[3] <= 1024) && !il_enabled() && c0->kind == K_TEX) {
		int kd = fu_kind(ps);
		FzGeo g;
		if (kd >= 0 && !fu_kd[kd].no) {
			FuKind *q = &fu_kd[kd];
			const Dev *W = &fu_work;
			if (!joined) { memcpy(DEVR(&fu_work), DEVR(&dev), FZ_HI - FZ_LO); memcpy(fu_wov, tx_over, sizeof fu_wov); memcpy(fu_wovo, tx_overo, sizeof fu_wovo); fu_wovs = tx_overs; }
			u32 nin = 0;
			int ok = !cur->info.kills && !cur->info.writes_depth && !cur->info.uses_vpos && cur->info.max_const <= 200;
			for (k = 0; ok && k < 20; k++) {
				Obj *t = (k < 16 ? cur : vs)->info.sampler[k] ? W->texo[k] : 0;
				if (k >= 16 && vs->info.sampler[k]) ok = 0;
				if (k < 16 && cur->info.sampler[k] && !t && !fu_wov[k]) ok = 0;
				if (k < 16 && fu_wov[k]) continue;
				if (t) {
					Res *tr = res_of(t);
					u32 pk;
					if (nin == FU_IN) ok = 0;
					for (pk = 0; tr && pk < (u32)npend; pk++) if (pend[pk].d == tr) { /* (a copy held back: its source read) */
						Obj *so_ = obj_of(pend[pk].a[0]);
						if (k >= 16 || !so_ || pend[pk].s == rt || pend[pk].s->samples > 1) { ok = 0; break; }
						fu_wov[k] = pend[pk].s; fu_wovo[k] = fu_cont(so_); fu_wovs = 1; fu_work.tex[k] = 0; fu_work.texo[k] = 0;
						t = 0;
						break;
					}
					if (t == c0) ok = 0;
				}
			}
			if (ok && q->held > 240 && q->used * 4 < q->held) { q->no = 1; ok = 0; LOG("xrc: vulkan: pixel shader %u: its pass not held any more (read otherwise)\n", ps->serial); }
			if (!ok) FU_WHY("not held: kills %d depth %d vpos %d consts %u, or its textures", cur->info.kills, cur->info.writes_depth, cur->info.uses_vpos, cur->info.max_const);
			if (ok && !(fz_geo(&dev, method, a, &g) && g.nv == 4)) { ok = 0; FU_WHY("not held: its vertices"); }
			if (ok) { /* (its one coordinate the target's own) */
				int uv = 0;
				u32 u;
				for (u = 0; u < 12; u++) if ((g.omask >> u & 1) && g.ou[u] == 5 && fu_uv(&g, 5, g.oi[u], rt->w, rt->h, 1)) uv = 1;
				if (fu_log) { static u32 seen_[16]; static int nl; int q_; for (q_ = 0; q_ < nl && seen_[q_] != ps->serial; q_++) {} if (q_ == nl && nl < 16 && (seen_[nl++] = ps->serial)) for (u = 0; u < 4; u++) { const float *p_ = fz_out(&g, u, 0, 0), *t_ = fz_out(&g, u, 5, 0); if (p_ && t_) fprintf(stderr, "xrc: fuse: ps %u vertex %u: %.9g %.9g %.9g uv %.9g %.9g (px %.6f %.6f)\n", ps->serial, u, p_[0], p_[1], p_[3], t_[0], t_[1], t_[0] * (float)rt->w, t_[1] * (float)rt->h); } }
				ok = uv;
				if (!ok) FU_WHY("not held: its coordinates");
			}
			if (ok) for (i = 0; i < FU_N; i++) if (!fu_nd[i].live) { n = &fu_nd[i]; break; }
			if (n) {
				memcpy(DEVR(&n->dev), DEVR(W), FZ_HI - FZ_LO);
				n->method = method; memcpy(n->a, a, (method == 0 ? 3 : 4) * 4);
				if (method == 2) { u32 sz = vcount(a[0], a[1]) * a[3]; if (!n->up) n->up = xrc_alloc(1024, 16); memcpy(xrc_mem + n->up, xrc_mem + a[2], sz); n->a[2] = n->up; }
				n->ps = cur; n->code = code; n->ncode = ncode; n->tt = c0; n->rt = rt; n->fmt = (int)rt->d3dfmt; n->kind = kd;
				n->nin = 0;
				memcpy(n->over, fu_wov, sizeof n->over); memcpy(n->overo, fu_wovo, sizeof n->overo); n->overs = fu_wovs; n->frame = frame_no;
				for (k = 0; k < 16; k++) if (cur->info.sampler[k] && (n->over[k] || W->texo[k])) n->in[n->nin++] = n->over[k] ? n->overo[k] : W->texo[k];
				q->held++; fu_s[0]++;
			}
		}
	}
	/* what it draws over: the others' targets and sources */
	{
		static u32 last_rt, last_ds; static unsigned long long last_f = ~0ull;
		if (n || quad || dev.rt[0] != last_rt || dev.ds != last_ds || frame_no != last_f || fu_live) {
			int full = 0;
			if (n) full = 1;
			else if (quad && rt && !dev.rs[27] && !dev.rs[15] && !dev_ds() && (dev.rs[168] & 0xf) == 0xf && !dev.rs[174] && !dev.vp[0] && !dev.vp[1] && dev.vp[2] == rt->w && dev.vp[3] == rt->h && !cur->info.kills) {
				FzGeo g; u32 u;
				if (fz_geo(&dev, method, a, &g) && g.nv == 4) for (u = 0; u < 12; u++) if ((g.omask >> u & 1) && g.ou[u] == 5 && fu_uv(&g, 5, g.oi[u], rt->w, rt->h, 1)) full = 1;
			}
			if (rt && (rt->fz_watch >= 128 || rt->fz_stale >= 128)) { if (full) fz_write(rt); else fz_read(rt); }
			for (k = 0; k < 4 && fu_live; k++) { Obj *s = dev_rt(k); if (s) fu_change(fu_cont(s), full && !k, n); }
			if (fu_live && dev_ds() && dev.rs[7] && dev.rs[14]) fu_change(fu_cont(dev_ds()), 0, n);
			last_rt = dev.rt[0]; last_ds = dev.ds; last_f = frame_no;
		}
	}
	if (fu_log > 1 && quad && rt && rt->w * rt->h >= 640 * 360) fprintf(stderr, "xrc: fuse: frame %llu: ps %u into %ux%u fmt %u: %s; ds %d blend %u at %u wm %x srgb %u sc %u c0 kind %d levels %u\n", (unsigned long long)frame_no, ps->serial, rt->w, rt->h, rt->d3dfmt, n ? "held" : "not held", dev_ds() != 0, dev.rs[27], dev.rs[15], dev.rs[168], dev.rs[194], dev.rs[174], c0->kind, rt->levels);
	if (n) {
		int p;
		for (p = npend - 1; p >= 0; p--) if (pend[p].d == n->rt) { alias_forget(pend[p].d); pend[p] = pend[--npend]; n_cdrop++; } /* (a copy into its target, held back: overwritten whole) */
		n->live = 1; fu_live++;
		return 1;
	}
	if (!joined) return 0;
	memcpy(DEVR(&fu_save), DEVR(&dev), FZ_HI - FZ_LO);
	memcpy(DEVR(&dev), DEVR(&fu_work), FZ_HI - FZ_LO);
	ps_force = cur;
	{
		Res *o[16]; int os = tx_overs;
		memcpy(o, tx_over, sizeof o); memcpy(tx_over, fu_wov, sizeof o); tx_overs = fu_wovs;
		draw_plain(method, a);
		memcpy(tx_over, o, sizeof o); tx_overs = os;
	}
	ps_force = 0;
	memcpy(DEVR(&dev), DEVR(&fu_save), FZ_HI - FZ_LO);
	return 1;
}
/* a held-back copy s -> d (surfaces so, dso) whose source the rendering about to begin overwrites wholly: the two images
 * exchanged instead of copied (vk_d3d9.c pend_at_render). Nothing else may know them: no held pass, no override of this draw */
static int fu_copy_swap(Obj *so, Obj *dso, Res *s, Res *d) {
	Obj *cs = fu_cont(so), *cd = fu_cont(dso);
	int i, j;
	if (!cs || !cd || cs == cd || res_of(cs) != s || res_of(cd) != d || !fu_same(cs, cd, s, d) || (s->d3dfmt != 21 && s->d3dfmt != 22)) return 0;
	if (tx_overs) for (i = 0; i < 16; i++) if (tx_over[i] == s || tx_over[i] == d) return 0;
	if (fu_live) for (i = 0; i < FU_N; i++) if (fu_nd[i].live) {
		if (fu_nd[i].rt == s || fu_nd[i].rt == d) return 0;
		for (j = 0; j < 16; j++) if (fu_nd[i].over[j] == s || fu_nd[i].over[j] == d) return 0;
	}
	fu_xchg(cs, cd, s, d);
	{ u8 t = s->fz_watch; s->fz_watch = d->fz_watch; d->fz_watch = t; t = s->fz_stale; s->fz_stale = d->fz_stale; d->fz_stale = t; }
	return 1;
}
static void fu_present(void) {
	static u32 n;
	if (fu_log && ++n % 300 == 0) { fprintf(stderr, "xrc: fuse: a frame: %.2f held, %.2f joined, %.2f made, %.2f dropped, %.2f waiting for a pipeline\n", fu_s[0] / 300, fu_s[1] / 300, fu_s[2] / 300, fu_s[3] / 300, fu_s[4] / 300); memset(fu_s, 0, sizeof fu_s); }
}
