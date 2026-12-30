/* vk_sm3_shadow.h - only the shadow cascade that counts is sampled (2026-12-25; included by vk_sm3.c).
 *
 * FINAL FANTASY XIII's scene shaders read both of their shadow maps, 4 comparisons each, then keep one by the distance
 * (`cmp r, distance - split, far, near`), and beyond the shadows' reach mix neither in (`lrp_sat r, fade, 1, shadow`, fade
 * 1). The bytecode is rewritten: if (fade < 1) { if (distance >= split) { far's code } else { near's } } -- and the rest
 * as it was. Done only when a scan proves it changes nothing: the two blocks contiguous, each value they write read by
 * nobody else, the conditions made of constants and inputs. The maps have one level: read with level 0 (texld's control 7,
 * for vk_sm3.c alone), since a branch has no derivatives. sm3_shadow_br 0 (XRC_VK_SHADOW_BRANCH=0): off. */
int sm3_shadow_br;
typedef struct { u32 at; uint16_t op; uint8_t len, ctrl; int depth; } ShIns;
#define SH_TY(t) ((((t) >> 28) & 7) | (((t) >> 8) & 0x18))
#define SH_N(t) ((t) & 0x7ff)
#define SH_MAX 700
/* (a destination's modifiers: 1 saturate, 2 partial precision -- a hint, let be --, 4 centroid) */
/* the temporaries' components an instruction writes (bit 4 * r + comp of a 128-bit set) and reads; 0: not understood */
typedef struct { uint64_t b[2]; } ShSet;
static void sh_or(ShSet *s, u32 r, u32 m) { s->b[r >> 4] |= (uint64_t)m << (4 * (r & 15)); }
static int sh_any(ShSet a, ShSet b) { return (a.b[0] & b.b[0]) || (a.b[1] & b.b[1]); }
static int sh_rw(const u32 *w, const ShIns *q, u32 flat, ShSet *rd, ShSet *wr) { /* (flat: the samplers of 2D textures) */
	const u32 *a = w + q->at + 1;
	u32 k, m, ns = q->len - 1u;
	memset(rd, 0, sizeof *rd); memset(wr, 0, sizeof *wr);
	if (q->op == 0 || q->op == 31 || q->op == 81 || q->op == 47 || q->op == 48 || q->op == 42 || q->op == 43 || q->op == 39) return 1;
	if (q->op == 40 || q->op == 41 || q->op == 65 || q->op == 38) { /* (if, ifc, texkill, rep: every component named) */
		for (k = 0; k < q->len; k++) { if (a[k] & (1u << 13)) return 0; if (SH_TY(a[k]) == 0) { if (SH_N(a[k]) > 31) return 0; sh_or(rd, SH_N(a[k]), 15); } }
		return 1;
	}
	if (!q->len || (a[0] & (1u << 13))) return 0;
	m = (a[0] >> 16) & 0xf;
	if (SH_TY(a[0]) == 0) { if (SH_N(a[0]) > 31) return 0; sh_or(wr, SH_N(a[0]), m); }
	for (k = 0; k < ns; k++) {
		u32 t = a[1 + k], c, want, r = 0;
		if (t & (1u << 13)) return 0; /* (relative) */
		if (SH_TY(t) != 0) continue;
		if (SH_N(t) > 31) return 0;
		switch (q->op) {
		case 1: case 2: case 3: case 4: case 5: case 10: case 11: case 12: case 13: case 18: case 19: case 35: case 88: want = m; break;
		case 8: case 36: want = 7; break;
		case 6: case 7: case 14: case 15: case 32: case 9: case 37: case 90: case 91: case 92: case 95: case 93: want = 15; break;
		case 66: want = !q->ctrl && ns == 2 && k == 0 && SH_N(a[2]) < 16 && (flat >> SH_N(a[2]) & 1) ? 3 : 15; break;
		default: return 0;
		}
		for (c = 0; c < 4; c++) if (want >> c & 1) r |= 1u << ((t >> (16 + 2 * c)) & 3);
		sh_or(rd, SH_N(t), r);
	}
	return 1;
}
/* something of s read from instruction i on (outside any branch or loop), before it is written anew. What a branch or a
 * loop's body writes counts inside it only: it may not run */
static int sh_live(const ShSet *rd, const ShSet *wr, const ShIns *q, u32 i, u32 n, ShSet s) {
	ShSet st[24];
	int d = 0;
	for (; i < n; i++) {
		if (sh_any(rd[i], s)) return 1;
		if (q[i].op == 40 || q[i].op == 41 || q[i].op == 38) { if (d == 24) return 1; st[d++] = s; continue; }
		if (q[i].op == 42) { if (!d) return 1; s = st[d - 1]; continue; }
		if (q[i].op == 43 || q[i].op == 39) { if (!d) return 1; s = st[--d]; continue; }
		s.b[0] &= ~wr[i].b[0]; s.b[1] &= ~wr[i].b[1];
		if (!d && !s.b[0] && !s.b[1]) return 0;
	}
	return 0;
}
static u32 sh_maps(const u32 *w, u32 nw) { /* the samplers named shadowMap.. (bits) */
	u32 k = 1, m = 0;
	while (k + 8 < nw && (w[k] & 0xffff) == 0xfffe) {
		u32 len = (w[k] >> 16) & 0x7fff, csz, nc, ci, j;
		const uint8_t *ct = (const uint8_t *)(w + k + 2);
		if (len >= 9 && k + 1 + len <= nw && !memcmp(w + k + 1, "CTAB", 4)) {
			csz = (len - 1) * 4;
			memcpy(&nc, ct + 12, 4); memcpy(&ci, ct + 16, 4);
			for (j = 0; j < nc && nc < 400 && ci + 20 * (j + 1) <= csz; j++) {
				u32 name; uint16_t set, idx;
				memcpy(&name, ct + ci + 20 * j, 4); memcpy(&set, ct + ci + 20 * j + 4, 2); memcpy(&idx, ct + ci + 20 * j + 6, 2);
				if (set == 3 && idx < 16 && name + 9 < csz && !memcmp(ct + name, "shadowMap", 9)) m |= 1u << idx;
			}
		}
		k += 1 + len;
	}
	return m;
}
static int sh_def(const ShSet *wr, u32 before, ShSet s) { while (before--) if (sh_any(wr[before], s)) return (int)before; return -1; }
static int sh_plain(const u32 *w, const ShIns *q, u32 ns) { /* its sources constants and inputs, plain or negated */
	u32 k;
	if (q->len != 1 + ns) return 0;
	for (k = 0; k < ns; k++) { u32 t = w[q->at + 2 + k], ty = SH_TY(t); if ((ty != 1 && ty != 2) || (t & (1u << 13)) || ((t >> 24) & 0xf) > 1) return 0; }
	return 1;
}
#define SH_PUT(x) do { if (o >= cap) goto no; out[o++] = (x); } while (0)
#define SH_COPY(j, lod0) do { u32 z_; for (z_ = 0; z_ <= q[j].len; z_++) SH_PUT(w[q[j].at + z_] | (z_ == 0 && (lod0) && q[j].op == 66 ? 7u << 16 : 0)); } while (0)
static u32 *sm3_shadow_branch(const u32 *w, u32 nw, u32 *on) {
	static const u32 IFC = 41 | 2u << 24;
	ShIns *q = (ShIns *)malloc(SH_MAX * sizeof *q);
	ShSet *rd = (ShSet *)malloc(2 * SH_MAX * sizeof *rd), *wr = rd + SH_MAX, used = {{0, 0}};
	u32 i, n = 0, maps = sh_maps(w, nw), taps = 0, x, end = 0, cap = nw + 64, o = 0, *out = 0, first = 0, flat = 0;
	int depth = 0;
	if (!q || !rd || !maps) goto no;
	for (i = 1; i < nw;) {
		u32 t = w[i], op = t & 0xffff, len = op == 0xfffe ? (t >> 16) & 0x7fff : (t >> 24) & 0xf;
		if (op == 0xffff) { end = i; break; }
		if (op == 0xfffe) { i += 1 + len; continue; }
		if (i + 1 + len > nw || n == SH_MAX || (t & (1u << 28)) || (op >= 25 && op <= 30) || op == 44 || op == 45) goto no;
		if (op == 43 || op == 39) depth--;
		q[n].at = i; q[n].op = (uint16_t)op; q[n].len = (uint8_t)len; q[n].ctrl = (uint8_t)((t >> 16) & 0xff); q[n].depth = depth;
		if (op == 40 || op == 41 || op == 38) depth++;
		if (op == 31 && len >= 2 && SH_TY(w[i + 2]) == 10 && SH_N(w[i + 2]) < 16 && ((w[i + 1] >> 27) & 0xf) == 2) flat |= 1u << SH_N(w[i + 2]);
		if (!sh_rw(w, &q[n], flat, &rd[n], &wr[n])) goto no;
		used.b[0] |= rd[n].b[0] | wr[n].b[0]; used.b[1] |= rd[n].b[1] | wr[n].b[1];
		if (op == 66 && len == 3 && SH_N(w[i + 3]) < 16 && (maps >> SH_N(w[i + 3]) & 1)) taps++;
		if (op == 31 || op == 81 || op == 47 || op == 48) first = n + 1;
		n++; i += 1 + len;
	}
	if (!end || taps < 6 || taps > 16) goto no;
	for (x = first; x < n; x++) {
		const u32 *a = w + q[x].at + 1;
		ShSet A = {{0, 0}}, B = {{0, 0}}, C = {{0, 0}}, D = {{0, 0}}, w1 = {{0, 0}}, w2 = {{0, 0}}, r2 = {{0, 0}};
		u32 m, s, lo, hi, k, c, t1 = 0, t2 = 0, y, tmp = 99, bad;
		int da, db, dc, dl = -1, df = -1, dx = -1, dy = -1;
		if (q[x].op != 88 || q[x].depth || q[x].len != 4 || SH_TY(a[0]) || SH_TY(a[1]) || SH_TY(a[2]) || SH_TY(a[3]) || ((a[0] >> 20) & 0xd) || ((a[1] | a[2] | a[3]) >> 24 & 0xf)) continue;
		m = (a[0] >> 16) & 0xf;
		if (!m || (m & (m - 1))) continue;
		c = m == 1 ? 0 : m == 2 ? 1 : m == 4 ? 2 : 3;
		sh_or(&D, SH_N(a[0]), m);
		sh_or(&C, SH_N(a[1]), 1u << ((a[1] >> (16 + 2 * c)) & 3)); sh_or(&A, SH_N(a[2]), 1u << ((a[2] >> (16 + 2 * c)) & 3)); sh_or(&B, SH_N(a[3]), 1u << ((a[3] >> (16 + 2 * c)) & 3));
		if (sh_any(A, B) || sh_any(A, C) || sh_any(B, C)) continue;
		da = sh_def(wr, x, A); db = sh_def(wr, x, B); dc = sh_def(wr, x, C);
		if (da < (int)first || db < (int)first || dc < (int)first || da == db) continue;
		lo = (u32)(da < db ? da : db); hi = (u32)(da < db ? db : da);
		if (q[dc].op != 2 || !sh_plain(w, &q[dc], 2) || ((w[q[dc].at + 1] >> 20) & 0xd)) continue;
		/* (each block's last instruction writes its result alone) */
		if (memcmp(&wr[lo], da < db ? &A : &B, sizeof A) || memcmp(&wr[hi], da < db ? &B : &A, sizeof A)) continue;
		for (s = first; s < lo; s++) { /* the longest first block */
			memset(&w1, 0, sizeof w1); bad = 0;
			for (k = s; k < lo; k++) { w1.b[0] |= wr[k].b[0]; w1.b[1] |= wr[k].b[1]; if (q[k].depth || !q[k].op || q[k].op == 65 || q[k].op == 40 || q[k].op == 41 || q[k].op == 42 || q[k].op == 43 || q[k].op == 38 || q[k].op == 39 || !(wr[k].b[0] | wr[k].b[1])) bad = 1; }
			w1.b[0] &= ~wr[lo].b[0]; w1.b[1] &= ~wr[lo].b[1];
			if (!bad && !sh_live(rd, wr, q, lo + 1, n, w1)) break;
		}
		if (s >= lo) continue;
		w1.b[0] |= wr[lo].b[0]; w1.b[1] |= wr[lo].b[1];
		for (bad = 0, k = lo + 1; k <= hi; k++) {
			ShSet r = rd[k];
			r.b[0] &= ~w2.b[0]; r.b[1] &= ~w2.b[1]; r2.b[0] |= r.b[0]; r2.b[1] |= r.b[1];
			if (q[k].depth || !(wr[k].b[0] | wr[k].b[1])) bad = 1;
			w2.b[0] |= wr[k].b[0]; w2.b[1] |= wr[k].b[1];
		}
		if (bad || sh_any(r2, w1) || sh_any(w2, wr[lo])) continue;
		{ ShSet d2 = w2; d2.b[0] &= ~wr[hi].b[0]; d2.b[1] &= ~wr[hi].b[1]; if (sh_live(rd, wr, q, hi + 1, n, d2)) continue; }
		/* the two results: read by the cmp alone */
		for (k = hi + 1; k < x; k++) if (sh_any(rd[k], A) || sh_any(rd[k], B)) bad = 1;
		{ ShSet r = A; r.b[0] |= B.b[0]; r.b[1] |= B.b[1]; r.b[0] &= ~wr[x].b[0]; r.b[1] &= ~wr[x].b[1]; if (bad || sh_live(rd, wr, q, x + 1, n, r)) continue; }
		for (k = s; k <= hi; k++) if (q[k].op == 66) {
			if (q[k].len != 3 || q[k].ctrl || SH_N(w[q[k].at + 3]) > 15 || !(maps >> SH_N(w[q[k].at + 3]) & 1)) bad = 1;
			else if (k <= lo) t1++; else t2++;
		} else if (q[k].op == 95 || q[k].op == 93 || q[k].op == 91 || q[k].op == 92) bad = 1;
		if (bad || t1 < 3 || t2 < 3) continue;
		/* the fade: lrp_sat d, F, 1, D ; F = mul_sat(add(plain), rcp(plain)) */
		for (y = x + 1; y < n; y++) {
			if (sh_any(rd[y], D)) { if (dl < 0 && q[y].op == 18 && q[y].len == 4 && !q[y].depth) dl = (int)y; else { dl = -1; break; } }
			if (sh_any(wr[y], D)) break;
		}
		if (dl >= 0) {
			const u32 *l = w + q[dl].at + 1;
			u32 lm = (l[0] >> 16) & 0xf, lc = lm == 1 ? 0 : lm == 2 ? 1 : lm == 4 ? 2 : 3;
			ShSet F = {{0, 0}}, X = {{0, 0}}, Y = {{0, 0}}, S = {{0, 0}};
			if ((lm & (lm - 1)) || SH_TY(l[1]) || SH_TY(l[2]) != 2 || SH_TY(l[3]) || ((l[1] | l[3]) >> 24 & 0xf)) dl = -1;
			else {
				sh_or(&F, SH_N(l[1]), 1u << ((l[1] >> (16 + 2 * lc)) & 3)); sh_or(&S, SH_N(l[3]), 1u << ((l[3] >> (16 + 2 * lc)) & 3));
				df = sh_def(wr, (u32)dl, F);
				if (memcmp(&S, &D, sizeof S) || df < (int)first || q[df].op != 5 || q[df].len != 3 || ((w[q[df].at + 1] >> 20) & 0xd) != 1) dl = -1;
				else {
					const u32 *f = w + q[df].at + 1;
					u32 fm = (f[0] >> 16) & 0xf, fc = fm == 1 ? 0 : fm == 2 ? 1 : fm == 4 ? 2 : 3;
					if ((fm & (fm - 1)) || SH_TY(f[1]) || SH_TY(f[2]) || ((f[1] | f[2]) >> 24 & 0xf)) dl = -1;
					else {
						sh_or(&X, SH_N(f[1]), 1u << ((f[1] >> (16 + 2 * fc)) & 3)); sh_or(&Y, SH_N(f[2]), 1u << ((f[2] >> (16 + 2 * fc)) & 3));
						dx = sh_def(wr, (u32)df, X); dy = sh_def(wr, (u32)df, Y);
						if (dx < (int)first || dy < (int)first || q[dx].op != 2 || q[dy].op != 6 || !sh_plain(w, &q[dx], 2) || !sh_plain(w, &q[dy], 1) || ((w[q[dx].at + 1] | w[q[dy].at + 1]) >> 20 & 0xd)) dl = -1;
						else for (k = 0; k < 2; k++) { u32 dm = (w[q[k ? dy : dx].at + 1] >> 16) & 0xf; if (dm & (dm - 1)) dl = -1; }
					}
				}
			}
		}
		for (k = 0; k < 32; k++) if (!(used.b[k >> 4] >> (4 * (k & 15)) & 15)) { tmp = k; break; }
		if (tmp > 31) dl = -1;
		/* written anew */
		if (!(out = (u32 *)malloc(cap * 4))) goto no;
		for (k = 0; k < q[first].at; k++) SH_PUT(w[k]);
		if (dl >= 0) { SH_PUT(81 | 5u << 24); SH_PUT(0xa00f0000u | 255); SH_PUT(0x3f800000u); SH_PUT(0); SH_PUT(0); SH_PUT(0); } /* (def c255, 1, 0, 0, 0: no pixel shader has that many) */
		for (k = first; k < s; k++) SH_COPY(k, 0);
		if (dl >= 0) {
			/* (a one-component source swizzle, replicated: dst .x and .y of the spare temporary) */
			u32 da0 = (w[q[dx].at + 1] >> 16) & 0xf, db0 = (w[q[dy].at + 1] >> 16) & 0xf, ca = da0 == 1 ? 0 : da0 == 2 ? 1 : da0 == 4 ? 2 : 3, cb = db0 == 1 ? 0 : db0 == 2 ? 1 : db0 == 4 ? 2 : 3;
#define SH_REP(t, c_) (((t) & ~0x00ff0000u) | ((((t) >> (16 + 2 * (c_))) & 3) * 0x55u) << 16)
			SH_PUT(w[q[dx].at]); SH_PUT(0x80010000u | tmp); SH_PUT(SH_REP(w[q[dx].at + 2], ca)); SH_PUT(SH_REP(w[q[dx].at + 3], ca));
			SH_PUT(w[q[dy].at]); SH_PUT(0x80020000u | tmp); SH_PUT(SH_REP(w[q[dy].at + 2], cb));
			SH_PUT(5 | 3u << 24); SH_PUT(0x80010000u | tmp); SH_PUT(0x80000000u | tmp); SH_PUT(0x80550000u | tmp);
			SH_PUT(IFC | 4u << 16); SH_PUT(0x80000000u | tmp); SH_PUT(0xa0000000u | 255); /* (< 1) */
		}
		{ /* C >= 0 with C = p + r: r >= -p; the far block first */
			u32 dm = (w[q[dc].at + 1] >> 16) & 0xf, sc = 0, p, r, cc, b0, b1;
			for (cc = 0; cc < 4; cc++) { ShSet one = {{0, 0}}; sh_or(&one, SH_N(a[1]), 1u << cc); if (sh_any(one, C)) sc = cc; }
			if (!(dm >> sc & 1)) goto no;
			p = SH_REP(w[q[dc].at + 2], sc); r = SH_REP(w[q[dc].at + 3], sc);
			SH_PUT(IFC | 3u << 16); SH_PUT(r); SH_PUT(p ^ (1u << 24));
			b0 = da < db ? s : lo + 1; b1 = da < db ? lo : hi;
			for (k = b0; k <= b1; k++) SH_COPY(k, 1);
			SH_PUT(42);
			b0 = da < db ? lo + 1 : s; b1 = da < db ? hi : lo;
			for (k = b0; k <= b1; k++) SH_COPY(k, 1);
			SH_PUT(43);
		}
		if (dl >= 0) {
			SH_PUT(42);
			SH_PUT(1 | 2u << 24); SH_PUT((w[q[lo].at + 1] & ~0x00f00000u)); SH_PUT(0xa0550000u | 255);
			SH_PUT(1 | 2u << 24); SH_PUT((w[q[hi].at + 1] & ~0x00f00000u)); SH_PUT(0xa0550000u | 255);
			SH_PUT(43);
		}
		for (k = q[hi].at + 1 + q[hi].len; k < nw; k++) SH_PUT(w[k]);
		*on = o;
		free(q); free(rd);
		return out;
	}
no:
	free(out); free(q); free(rd);
	return 0;
}
