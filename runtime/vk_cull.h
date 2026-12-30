/* vk_cull.h - meshes outside the view not drawn (2026-12-25; included by vk_d3d9.c after vk_sort.h).
 *
 * The games cull their objects, not an object's parts, and their shadow maps' draws hardly at all: much of what is drawn
 * lies outside the target, its vertices shaded for nothing. A mesh whose box (vk_sort.h so_bounds) lies outside one
 * side of the view, through the draw's own worldViewProjMatrix, is left out: the GPU would clip all of it. Only shaders
 * whose position is that matrix's work and nothing else, or that and bones (cu_bones): no instances, no waving, no vertex
 * animation (by their constants' names). WhiteRecomp only: XIII-2's and LIGHTNING RETURNS' frames had nothing to leave out.
 * XRC_VK_CULL=0: off. Tools: XRC_VK_CULL_LOG=1 a line every 300 frames. */
typedef struct { const Obj *o; u32 mem; short wvp, sc, of, jt; signed char b[2]; u8 ok; } CuVs;
#define CU_NB 64
typedef struct { u32 vb, key[7], t; u8 ok, n, bone[CU_NB]; float c[CU_NB][3], x[CU_NB][3]; } CuSk; /* (a skinned mesh: a box a bone) */
static CuSk *cu_sk;
static struct { int on, log; double f, n[3], v[3], cn[3], cv[3], skn, skv, reb, rebv, ms; } cu;
static CuVs cu_vs[512];
static CuVs *cu_shader(const Obj *o) {
	CuVs *q = &cu_vs[(u32)(((uintptr_t)o >> 4) * 2654435761u) >> 23];
	const u8 *b;
	u32 n, k, t, len;
	if (q->o == o && q->mem == o->mem) return q;
	memset(q, 0, sizeof *q);
	q->o = o; q->mem = o->mem; q->wvp = q->sc = q->of = q->jt = -1; q->b[0] = q->b[1] = -1;
	b = xrc_mem + o->mem; n = o->size / 4;
	for (k = 1; k + 2 < n; k += 1 + len) {
		const u8 *ct = b + 4 * k + 8;
		u32 csz, nc, ci, j;
		memcpy(&t, b + 4 * k, 4);
		if ((t & 0xffffu) != 0xfffeu) break; /* (the comments come first) */
		len = (t >> 16) & 0x7fffu;
		if (len < 9 || memcmp(b + 4 * k + 4, "CTAB", 4) || k + 1 + len > n) continue;
		csz = (len - 1) * 4;
		memcpy(&nc, ct + 12, 4); memcpy(&ci, ct + 16, 4);
		q->ok = 1;
		for (j = 0; j < nc && ci + 20 * (j + 1) <= csz; j++) {
			u32 name; u16 set, idx; const char *nm;
			memcpy(&name, ct + ci + 20 * j, 4); memcpy(&set, ct + ci + 20 * j + 4, 2); memcpy(&idx, ct + ci + 20 * j + 6, 2);
			if (name >= csz || !memchr(ct + name, 0, csz - name)) { q->ok = 0; continue; }
			nm = (const char *)ct + name;
			if (set == 0 && idx < 16 && !strcmp(nm, "isSkining")) q->b[0] = (signed char)idx;
			else if (set == 0 && idx < 16 && !strcmp(nm, "isUseInstancing")) q->b[1] = (signed char)idx;
			else if (set == 2 && !strcmp(nm, "worldViewProjMatrix")) q->wvp = (short)idx;
			else if (set == 2 && !strcmp(nm, "jointMatrices")) q->jt = (short)idx;
			else if (set == 2 && !strcmp(nm, "ModelBBoxScale")) q->sc = (short)idx;
			else if (set == 2 && !strcmp(nm, "ModelBBoxOffSet")) q->of = (short)idx;
			else if (!strncmp(nm, "waving", 6) || !strncmp(nm, "vfx", 3) || !strncmp(nm, "heightOff", 9) || !strncmp(nm, "heiOff", 6) || !strncmp(nm, "s_aspect", 8) || !strncmp(nm, "g_vScreen", 9) || !strcmp(nm, "projMatrix")) q->ok = 0;
		}
	}
	if (q->wvp < 0 || q->wvp > 252 || q->sc < 0 || q->of < 0) q->ok = 0;
	return q;
}
static int cu_out(const float *m, const float *c, const float *x) {
	u32 s, i, k;
	for (s = 0; s < 4; s++) { /* w + x, w - x, w + y, w - y: below 0 in the whole box */
		float d, r = 0, g = s & 1 ? -1.0f : 1.0f, big;
		i = s >> 1;
		d = m[12 + 3] + g * m[12 + i]; big = fabsf(m[12 + 3]) + fabsf(m[12 + i]);
		for (k = 0; k < 3; k++) { float e = m[4 * k + 3] + g * m[4 * k + i]; d += e * c[k]; r += fabsf(e) * x[k]; big += fabsf(e * c[k]); }
		if (d + r * 1.01f + 1e-3f * big < 0) return 1;
	}
	return 0;
}
/* a skinned mesh's bones, each with the box of the vertices it moves: a vertex lies between the places its bones move it to
 * (weights of sum 1, looked at). The attributes: TEXCOORD6 the weights, TEXCOORD7 the bones, as all three games' shaders read them */
static CuSk *cu_bones(int method, const u32 *a) {
	Obj *decl = dev_decl(), *vb;
	u32 e, nel = decl && decl->size ? decl->size - 1 : 0, first = method == 1 ? a[1] + a[2] : a[1], nv = method == 1 ? a[3] : vcount(a[0], a[2]), key[7], h, k, v, st = 99, op = 0, ow = 99, oi = 99, tp = 0, tw = 0, ti = 0, stride, base;
	CuSk *q;
	u8 slot[256];
	for (e = 0; e < nel; e++) {
		u32 p = decl->mem + 8 * e, us = M8(p + 6), ix = M8(p + 7);
		if (us == 0 && ix == 0) { st = M16(p); op = M16(p + 2); tp = M8(p + 4); }
		else if (us == 5 && ix == 6) { if (M16(p) != 0) return 0; ow = M16(p + 2); tw = M8(p + 4); }
		else if (us == 5 && ix == 7) { if (M16(p) != 0) return 0; oi = M16(p + 2); ti = M8(p + 4); }
	}
	if (st != 0 || ow == 99 || oi == 99 || !(vb = dev_vb(0)) || !vb->mem || !(tp == 2 || tp == 3 || tp == 7 || tp == 10 || tp == 16) || !(tw == 8 || tw == 3 || tw == 16) || !(ti == 5 || ti == 3)) return 0;
	stride = dev.stream[0][2]; base = dev.stream[0][1] + first * stride;
	key[0] = base; key[1] = nv; key[2] = stride; key[3] = tp | tw << 8 | ti << 16; key[4] = so_gen[vb->serial & 65535]; key[5] = op | ow << 16; key[6] = oi;
	h = vb->serial * 2654435761u;
	for (k = 0; k < 4; k++) h = (h ^ key[k]) * 0x01000193u;
	if (!cu_sk && !(cu_sk = (CuSk *)calloc(512 * 4, sizeof *cu_sk))) return 0;
	q = cu_sk + ((h ^ h >> 15) & 511) * 4;
	for (k = 0; k < 4; k++) if (q[k].vb == vb->serial && !memcmp(q[k].key, key, sizeof key)) { q[k].t = ++so_clock; return q[k].ok ? &q[k] : 0; }
	for (k = 1, v = 0; k < 4; k++) if (q[k].t < q[v].t) v = k;
	q += v; q->t = ++so_clock;
	q->vb = vb->serial; memcpy(q->key, key, sizeof key); q->ok = 0; q->n = 0;
	cu.reb++; cu.rebv += nv;
	if (!nv || !stride || base + nv * stride > vb->size) return 0;
	memset(slot, 255, sizeof slot);
	for (v = 0; v < nv; v++) {
		const u8 *s = xrc_mem + vb->mem + base + v * stride;
		float p[3], w[4], sum = 0;
		u32 b[4];
		for (k = 0; k < 3; k++) {
			if (tp <= 3) memcpy(&p[k], s + op + 4 * k, 4);
			else { int16_t t; memcpy(&t, s + op + 2 * k, 2); p[k] = tp == 16 ? so_half((u16)t) : tp == 10 ? (float)t / 32767.0f : (float)t; }
		}
		for (k = 0; k < 4; k++) {
			if (tw == 8) w[k] = (float)s[ow + k] / 255.0f;
			else if (tw == 3) memcpy(&w[k], s + ow + 4 * k, 4);
			else { u16 t; memcpy(&t, s + ow + 2 * k, 2); w[k] = so_half(t); }
			if (ti == 5) b[k] = s[oi + k]; else { float t; memcpy(&t, s + oi + 4 * k, 4); b[k] = t >= 0 && t < 256 ? (u32)t : 999; }
			sum += w[k];
			if (w[k] < 0) return 0;
		}
		if (fabsf(sum - 1.0f) > 0.004f) return 0;
		for (k = 0; k < 4; k++) {
			u32 j, i;
			if (w[k] == 0) continue;
			if (b[k] > 75) return 0;
			if ((i = slot[b[k]]) == 255) {
				if (q->n == CU_NB) return 0;
				i = slot[b[k]] = q->n++; q->bone[i] = (u8)b[k];
				for (j = 0; j < 3; j++) { q->c[i][j] = 1e30f; q->x[i][j] = -1e30f; } /* (lowest, highest: below) */
			}
			for (j = 0; j < 3; j++) { if (p[j] < q->c[i][j]) q->c[i][j] = p[j]; if (p[j] > q->x[i][j]) q->x[i][j] = p[j]; }
		}
	}
	for (v = 0; v < q->n; v++) for (k = 0; k < 3; k++) { float lo = q->c[v][k], hi = q->x[v][k]; q->c[v][k] = 0.5f * (lo + hi); q->x[v][k] = 0.5f * (hi - lo); }
	q->ok = 1;
	return q;
}
/* all bones' boxes outside one same side */
static int cu_sk_out(const CuVs *s, const CuSk *q) {
	const float *m = dev.vsf + 4 * s->wvp, *sc = dev.vsf + 4 * s->sc, *of = dev.vsf + 4 * s->of;
	u32 p, b, i, k;
	for (p = 0; p < 4; p++) {
		float g = p & 1 ? -1.0f : 1.0f, e[4];
		i = p >> 1;
		for (k = 0; k < 4; k++) e[k] = m[4 * k + 3] + g * m[4 * k + i]; /* (the side's plane in the model's space) */
		for (b = 0; b < q->n; b++) {
			const float *j = dev.vsf + 4 * (s->jt + 3 * q->bone[b]);
			float d = e[3], r = 0, big = fabsf(m[15]) + fabsf(m[12 + i]);
			for (k = 0; k < 3; k++) {
				float t = e[0] * j[k] + e[1] * j[4 + k] + e[2] * j[8 + k]; /* (... in the bone's) */
				d += t * (q->c[b][k] * sc[k] + of[k]) + e[k] * j[4 * k + 3]; r += fabsf(t * q->x[b][k] * sc[k]); big += fabsf(t * (q->c[b][k] * sc[k] + of[k])) + fabsf(e[k] * j[4 * k + 3]);
			}
			if (!(d + r * 1.01f + 6e-3f * big < 0)) break;
		}
		if (b == q->n) return 1;
	}
	return 0;
}
static int cu_draw_(int method, const u32 *a) {
	Obj *vso;
	CuVs *s;
	SoBox *b;
	float c[3], x[3];
	u32 k, nv, cl;
	if (cu.on <= 0) {
		if (cu.on < 0) return 0;
		cu.on = xrc_getenv("XRC_VK_CULL") && !atoi(xrc_getenv("XRC_VK_CULL")) ? -1 : 1;
		cu.log = xrc_tool_env("XRC_VK_CULL_LOG") != 0;
		if (cu.on < 0) return 0;
	}
	if (method > 1 || !dev.ds || !dev.rs[7] || !(vso = dev_vs())) return 0;
	nv = method == 1 ? a[3] : vcount(a[0], a[2]);
	if (nv < 24) return 0; /* (not worth it) */
	cl = dev.vp[2] == dev.vp[3] ? 0 : dev.rs[27] ? 2 : 1;
	if (cu.log) { cu.n[cl]++; cu.v[cl] += nv; }
	s = cu_shader(vso);
	if (!s->ok || (s->b[1] >= 0 && dev.vsb[s->b[1]]) || (dev.freq[0] & 0xc0000000u)) return 0;
	if (s->b[0] >= 0 && dev.vsb[s->b[0]]) {
		CuSk *q = s->jt >= 0 && s->jt + 3 * 76 <= 256 && !xt(2048) ? cu_bones(method, a) : 0;
		if (!q || !q->n) { if (cu.log) { cu.skn++; cu.skv += nv; } return 0; }
		if (!cu_sk_out(s, q)) return 0;
		if (cu.log) { cu.cn[cl]++; cu.cv[cl] += nv; }
		return 1;
	}
	if (!(b = so_bounds(method, a))) return 0;
	for (k = 0; k < 3; k++) {
		float sc = dev.vsf[4 * s->sc + k], of = dev.vsf[4 * s->of + k];
		c[k] = 0.5f * (b->lo[k] + b->hi[k]) * sc + of; x[k] = 0.5f * (b->hi[k] - b->lo[k]) * fabsf(sc);
	}
	if (!cu_out(dev.vsf + 4 * s->wvp, c, x)) return 0;
	if (cu.log) { cu.cn[cl]++; cu.cv[cl] += nv; }
	return 1;
}
static int cu_draw(int method, const u32 *a) {
#ifndef XRC_NO_TOOLS
	if (cu.log) { double t = now_ms(); int r = cu_draw_(method, a); cu.ms += now_ms() - t; return r; }
#endif
	return cu_draw_(method, a);
}
static void cu_present(void) {
	if (!cu.log || ++cu.f < 300) return;
	fprintf(stderr, "xrc: cull: a frame, square targets %.1f of %.1f draws and %.1f of %.1f k vertices left out; opaque %.1f of %.1f, %.1f of %.1f k; blended %.1f of %.1f, %.1f of %.1f k; skinned, not understood: %.1f, %.1f k; %.2f bone boxes of %.1f k vertices made; %.3f ms CPU\n",
	        cu.cn[0] / cu.f, cu.n[0] / cu.f, cu.cv[0] / cu.f / 1e3, cu.v[0] / cu.f / 1e3, cu.cn[1] / cu.f, cu.n[1] / cu.f, cu.cv[1] / cu.f / 1e3, cu.v[1] / cu.f / 1e3, cu.cn[2] / cu.f, cu.n[2] / cu.f, cu.cv[2] / cu.f / 1e3, cu.v[2] / cu.f / 1e3, cu.skn / cu.f, cu.skv / cu.f / 1e3, cu.reb / cu.f, cu.rebv / cu.f / 1e3, cu.ms / cu.f);
	memset(&cu.f, 0, sizeof cu - offsetof(__typeof__(cu), f));
}
