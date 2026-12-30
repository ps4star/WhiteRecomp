/* vk_atlas.h - shadow maps drawn where they are copied to (2026-12-25; included by vk_d3d9.c after vk_sort.h).
 *
 * XIII-2 and LIGHTNING RETURNS draw each shadow map (R32F, 1024 x 1024) into a target of its own and then copy it whole into
 * its place in one atlas, the texture their shaders sample: two copies a frame, 0.7 ms on the test GPU. Once a target was
 * seen copied so, once a frame to the same place, for 30 frames in a row, and read by nothing else (Res.cp_dead), its
 * clear and draws go into that place of the atlas (AtRec.on: the target, viewport and scissor moved; a depth buffer of the
 * atlas's size of our own) and the copy is not made.
 *   - its own image is then old: a draw that samples it after all is skipped once, and it is never moved again (cp_skip);
 *   - not copied by the end of the frame: the same (AtRec.ban).
 * XRC_VK_ATLAS=0: off. Tools: XRC_VK_ATLAS_LOG=1. */
#define AT_N 8
typedef struct { u32 sg, ag; Obj *so, *ao; u32 x, y, w, h; unsigned long long f; u32 streak; u8 ban, on; int z; } AtRec;
static AtRec at_r[AT_N];
static u32 at_n, at_made; static int at_act;
static struct { Obj o; Obj *ao; unsigned long long f; } at_z[4];
static struct { u32 rt, ds, vp[2], sc[4]; Obj *rto, *dso; } at_sv;
static int at_log;
static int at_on(void) {
	static int on = -1;
	if (on < 0) { on = !(xrc_getenv("XRC_VK_ATLAS") && !atoi(xrc_getenv("XRC_VK_ATLAS"))); at_log = xrc_tool_env("XRC_VK_ATLAS_LOG") != 0; }
	return on;
}
static Res *at_surf(Obj *o) { u32 f, l; Res *r = o && o->kind == K_SURF ? surface_image(o, &f, &l) : 0; return r && !f && !l ? r : 0; }
static AtRec *at_find(u32 g) { u32 k; for (k = 0; k < at_n; k++) if (at_r[k].sg == g) return &at_r[k]; return 0; }
static void at_ban(AtRec *q, const char *why) {
	q->ban = 1;
	if (q->on) { q->on = 0; at_act--; }
	if (at_log) fprintf(stderr, "xrc: atlas: frame %llu: %08x: not moved any more: %s\n", (unsigned long long)frame_no, q->sg, why);
}
static void at_in(const AtRec *q) {
	at_sv.rt = dev.rt[0]; at_sv.rto = dev.rto[0]; at_sv.ds = dev.ds; at_sv.dso = dev.dso;
	at_sv.vp[0] = dev.vp[0]; at_sv.vp[1] = dev.vp[1]; memcpy(at_sv.sc, dev.scissor, sizeof at_sv.sc);
	dev.rt[0] = q->ag; dev.rto[0] = q->ao;
	if (dev.ds) { dev.ds = at_z[q->z].o.guest; dev.dso = &at_z[q->z].o; }
	dev.vp[0] += q->x; dev.vp[1] += q->y;
	dev.scissor[0] += q->x; dev.scissor[2] += q->x; dev.scissor[1] += q->y; dev.scissor[3] += q->y;
}
static void at_out(void) {
	dev.rt[0] = at_sv.rt; dev.rto[0] = at_sv.rto; dev.ds = at_sv.ds; dev.dso = at_sv.dso;
	dev.vp[0] = at_sv.vp[0]; dev.vp[1] = at_sv.vp[1]; memcpy(dev.scissor, at_sv.sc, sizeof at_sv.sc);
}
static void at_do_clear(const AtRec *q, const u32 *a) { at_in(q); if (npend) pend_use(0); be_clear(a); at_out(); }
/* the atlas's depth buffer, like d */
static int at_depth(const AtRec *q, const Obj *d, const Res *ar) {
	int k, e = -1;
	const Obj *c = d->parent ? obj_of(d->parent) : d;
	for (k = 0; k < 4; k++) if (at_z[k].ao == q->ao && at_z[k].o.fmt == c->fmt) return k; else if (!at_z[k].ao && e < 0) e = k;
	if (e < 0) return -1;
	memset(&at_z[e], 0, sizeof at_z[e]);
	at_z[e].o.kind = K_SURF; at_z[e].o.guest = 0xa71a5000u + (u32)e; at_z[e].o.refs = 1; at_z[e].o.serial = 0xa71a5000u + (u32)e;
	at_z[e].o.w = ar->w; at_z[e].o.h = ar->h; at_z[e].o.d = at_z[e].o.levels = 1; at_z[e].o.fmt = c->fmt; at_z[e].o.usage = 2;
	at_z[e].ao = q->ao;
	return e;
}
/* w_clear: 1: made here */
static int at_clear(const u32 *a) {
	AtRec *q = at_find(dev.rt[0]);
	Res *r, *ar, *dr;
	Obj *d;
	u32 f, l, b[6], sv;
	int in;
	if (!q || q->ban) return 0;
	if (q->on) { /* (a further one: its rects are its target's: not seen) */
		if (a[0]) { at_ban(q, "cleared by rects"); return 0; }
		at_do_clear(q, a);
		return 1;
	}
	if (!(a[2] & 1) || q->streak < 30 || q->f + 1 != frame_no || dev.rt[1] || a[0] || dev.rs[174] || dev.vp[0] || dev.vp[1] || dev.vp[2] != q->w || dev.vp[3] != q->h) return 0;
	if (!(d = dev_ds()) || obj_of(q->ag) != q->ao || obj_of(q->sg) != q->so || !(r = at_surf(q->so)) || !(ar = at_surf(q->ao)) || !(dr = surface_image(d, &f, &l)) || !dr->depth) return 0;
	if (r->fz_watch == CP_WATCH) fz_write(r);
	if (r->cp_dead < 30 || r->cp_never || dr->w != r->w || dr->h != r->h || (dr->zread && frame_no <= dr->zread + 120) || r->fmt != ar->fmt || q->x + q->w > ar->w || q->y + q->h > ar->h) return 0;
	if ((q->z = at_depth(q, d, ar)) < 0) return 0;
	if (!r->fz_stale) { r->fz_stale = CP_WATCH; n_cpst++; }
	q->on = 1; at_act++; at_made++;
	if (fu_live) fu_change(fu_cont(q->ao), 0, 0);
	memcpy(b, a, sizeof b);
	in = in_render && cur_rt[0] == q->ag && cur_ds == at_z[q->z].o.guest && at_z[q->z].f == frame_no;
	if (!in) { /* (the depth: all of it cleared at once, nothing of the last frame's or another map's is needed) */
		u32 w = dev.vp[2], h = dev.vp[3];
		b[2] = a[2] & 2 ? a[2] & 6 : 2;
		if (!(a[2] & 2)) { float one = 1.0f; memcpy(&b[4], &one, 4); }
		sv = q->x; f = q->y; q->x = q->y = 0; dev.vp[2] = ar->w; dev.vp[3] = ar->h;
		at_do_clear(q, b);
		q->x = sv; q->y = f; dev.vp[2] = w; dev.vp[3] = h;
		at_z[q->z].f = frame_no;
		b[2] = 1; b[4] = a[4];
	} else b[2] = a[2];
	at_do_clear(q, b);
	return 1;
}
/* w_stretch: 1: there already */
static int at_stretch(const u32 *a) {
	Obj *so = obj_of(a[0]), *ao = obj_of(a[2]);
	Res *s = at_surf(so), *d = at_surf(ao);
	AtRec *q = at_find(a[0]);
	VkOffset3D o1[2], o2[2];
	if (!s || !d || s == d || s->depth || d->depth || s->w < 256 || !(d->w > s->w || d->h > s->h) || s->fmt != d->fmt || s->samples != 1 || d->samples != 1 || !s->can_att || !d->can_att || s->up || s->upof || d->up || d->upof) {
		if (q && q->on) at_ban(q, "copied elsewhere");
		return 0;
	}
	rect_of(a[1], s->w, s->h, o1); rect_of(a[3], d->w, d->h, o2);
	if (o1[0].x || o1[0].y || o1[1].x != (int)s->w || o1[1].y != (int)s->h || o2[0].x < 0 || o2[0].y < 0 || o2[1].x - o2[0].x != (int)s->w || o2[1].y - o2[0].y != (int)s->h) { if (q && q->on) at_ban(q, "copied in part"); return 0; }
	if (q && q->on) {
		if (q->ag == a[2] && q->x == (u32)o2[0].x && q->y == (u32)o2[0].y) { q->on = 0; at_act--; q->f = frame_no; q->streak++; return 1; }
		at_ban(q, "copied to another place");
		return 0;
	}
	if (!q) {
		u32 k;
		for (k = 0; k < at_n; k++) if (at_r[k].f + 600 < frame_no) break; /* (one not seen for long) */
		if (k == at_n) { if (at_n == AT_N) return 0; at_n++; }
		q = &at_r[k]; memset(q, 0, sizeof *q);
		q->sg = a[0]; q->so = so; q->f = ~0ull - 1;
	}
	if (q->ag != a[2] || q->ao != ao || q->so != so || q->x != (u32)o2[0].x || q->y != (u32)o2[0].y || q->w != s->w || q->h != s->h) { q->streak = 0; q->ban = 0; }
	else if (q->f + 1 == frame_no) q->streak++;
	else q->streak = 0;
	q->ag = a[2]; q->ao = ao; q->so = so; q->x = (u32)o2[0].x; q->y = (u32)o2[0].y; q->w = s->w; q->h = s->h; q->f = frame_no;
	return 0;
}
static void at_after(const u32 *a) { AtRec *q = at_find(a[0]); Res *s; if (q && !q->ban && q->f == frame_no && (s = at_surf(q->so)) && !s->fz_watch && !s->fz_stale) s->fz_watch = CP_WATCH; }
static void at_release(const Obj *o) {
	u32 k;
	for (k = 0; k < at_n; k++) if (at_r[k].so == o || at_r[k].ao == o) { if (at_r[k].on) at_act--; at_r[k] = at_r[--at_n]; k--; }
	for (k = 0; k < 4; k++) if (at_z[k].ao == o) { so_flush(); be_release(&at_z[k].o); at_z[k].ao = 0; }
}
static void at_reset(void) { u32 k; at_n = 0; at_act = 0; for (k = 0; k < 4; k++) if (at_z[k].ao) { be_release(&at_z[k].o); at_z[k].ao = 0; } }
static void at_present(void) {
	u32 k;
	static u32 n;
	for (k = 0; k < at_n && at_act; k++) if (at_r[k].on) at_ban(&at_r[k], "not copied this frame");
	if (at_log && ++n % 300 == 0) { fprintf(stderr, "xrc: atlas: %.2f maps a frame drawn in place\n", at_made / 300.0); at_made = 0; }
}
/* a draw into a map drawn in place: moved */
static AtRec *at_draw(void) {
	AtRec *q = at_find(dev.rt[0]);
	Obj *p;
	if (!q || q->ban) return 0;
	if (!q->on) { if ((q->x || q->y) && q->streak < 30 && (p = dev_ps()) && shader_of(p) && shader_of(p)->info.uses_vpos) at_ban(q, "a shader reads its pixel's position"); return 0; }
	return q;
}
