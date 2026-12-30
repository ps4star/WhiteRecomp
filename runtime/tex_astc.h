/* DXT (BC1 / BC2 / BC3) blocks repacked as ASTC 4x4 blocks, for the GPUs that have ASTC but no BC -- Android's: the
 * phones' GPUs sample ASTC natively, so the textures stay compressed (a quarter of RGBA8's size and upload, an
 * eighth for DXT1's) instead of decoded on the CPU to RGBA8. No encoder search: a DXT block is two end colours and
 * per-texel steps between them, which an ASTC block with one partition holds directly.
 *   - DXT1, four colours (c0 > c1): colour endpoints 8-bit exact, weights 0 1/3 2/3 1 as ASTC's 4-step weights
 *     (0 21 43 64 of 64: within one level of DXT's thirds).
 *   - DXT1, three colours + transparent (c0 <= c1): RGBA endpoints at 7 bits, two weight planes of 3 steps (the
 *     midpoint exact; alpha 255 or 0).
 *   - DXT2/3 (4-bit alpha) and DXT4/5 (8-step alpha): RGBA endpoints from 48 levels, per block the nearer of colour
 *     as DXT's four steps with alpha in its own plane of 4 (DXT5 has 8: the real loss), or one plane of 16 steps for
 *     all four (flat colour with an alpha ramp -- the usual alpha texture -- better than DXT5's own 8).
 * Self-contained: checked against an independent ASTC decoder written from the spec (DXT1 within 2 levels). */
#ifndef TEX_ASTC_H
#define TEX_ASTC_H
#include <string.h>

typedef unsigned char ta_u8;
typedef unsigned int ta_u32;

static unsigned short ta_trit_enc[243];
static ta_u8 ta_q48_val[48];   /* QUANT_48 code (trit * 16 + 4 bits) -> 8-bit value */
static ta_u8 ta_q48_near[256]; /* 8-bit value -> nearest QUANT_48 code */
static ta_u8 ta_q128_near[256];
static ta_u8 ta_q192_val[192], ta_q192_near[256]; /* QUANT_192 (trit * 64 + 6 bits), as the two above */
static ta_u8 ta_rev8[256];
static int ta_ready;

static void ta_trit_dec(ta_u32 T, ta_u32 t[5]) { /* (the spec's integer sequence decoding of 5 trits from 8 bits) */
	ta_u32 C;
	if (((T >> 2) & 7) == 7) { C = ((T >> 5) & 7) << 2 | (T & 3); t[4] = 2; t[3] = 2; }
	else {
		C = T & 31;
		if (((T >> 5) & 3) == 3) { t[4] = 2; t[3] = (T >> 7) & 1; }
		else { t[4] = (T >> 7) & 1; t[3] = (T >> 5) & 3; }
	}
	if ((C & 3) == 3) { t[2] = 2; t[1] = (C >> 4) & 1; t[0] = ((C >> 3) & 1) << 1 | ((C >> 2) & 1 & ~(C >> 3) & 1); }
	else if (((C >> 2) & 3) == 3) { t[2] = 2; t[1] = 2; t[0] = C & 3; }
	else { t[2] = (C >> 4) & 1; t[1] = (C >> 2) & 3; t[0] = ((C >> 1) & 1) << 1 | (C & 1 & ~(C >> 1) & 1); }
}
static ta_u32 ta_q48_unq(ta_u32 code) { /* colour endpoint unquantization, 48 levels: a trit and 4 bits dcba */
	ta_u32 D = code >> 4, m = code & 15, a = m & 1, b = (m >> 1) & 1, c = (m >> 2) & 1, d = (m >> 3) & 1;
	ta_u32 A = a ? 0x1ff : 0, B = d << 8 | c << 7 | b << 6 | d << 2 | c << 1 | b, T = D * 22 + B;
	T ^= A;
	return (A & 0x80) | (T >> 2);
}
static ta_u32 ta_q192_unq(ta_u32 code) { /* 192 levels: a trit and 6 bits fedcba; B = fedcb000f, C = 5 */
	ta_u32 D = code >> 6, m = code & 63, h = m >> 1, A = m & 1 ? 0x1ff : 0, T = (D * 5 + (h << 4 | h >> 4)) ^ A;
	return (A & 0x80) | (T >> 2);
}
static void ta_init(void) {
	ta_u32 T, t[5], i, v;
	if (ta_ready) return;
	for (i = 0; i < 243; i++) ta_trit_enc[i] = 0xffff;
	for (T = 0; T < 256; T++) {
		ta_trit_dec(T, t);
		i = t[0] + 3 * t[1] + 9 * t[2] + 27 * t[3] + 81 * t[4];
		if (ta_trit_enc[i] == 0xffff) ta_trit_enc[i] = (unsigned short)T;
	}
	for (i = 0; i < 48; i++) ta_q48_val[i] = (ta_u8)ta_q48_unq(i);
	for (i = 0; i < 192; i++) ta_q192_val[i] = (ta_u8)ta_q192_unq(i);
	for (i = 0; i < 256; i++) { ta_u32 b, x = 0; for (b = 0; b < 8; b++) if (i >> b & 1) x |= 0x80u >> b; ta_rev8[i] = (ta_u8)x; }
	for (v = 0; v < 256; v++) {
		ta_u32 best = 0, be = 999, e;
		for (i = 0; i < 48; i++) { e = ta_q48_val[i] > v ? ta_q48_val[i] - v : v - ta_q48_val[i]; if (e < be) { be = e; best = i; } }
		ta_q48_near[v] = (ta_u8)best;
		best = 0; be = 999;
		for (i = 0; i < 192; i++) { e = ta_q192_val[i] > v ? ta_q192_val[i] - v : v - ta_q192_val[i]; if (e < be) { be = e; best = i; } }
		ta_q192_near[v] = (ta_u8)best;
		best = 0; be = 999;
		for (i = 0; i < 128; i++) { ta_u32 u = i << 1 | i >> 6; e = u > v ? u - v : v - u; if (e < be) { be = e; best = i; } }
		ta_q128_near[v] = (ta_u8)best;
	}
	ta_ready = 1;
}
static void ta_put(ta_u8 *buf, ta_u32 *pos, ta_u32 v, ta_u32 n) { /* (n bits of v at bit *pos, a byte's worth at a time) */
	while (n) {
		ta_u32 sh = *pos & 7, take = 8 - sh < n ? 8 - sh : n;
		buf[*pos >> 3] |= (ta_u8)((v & ((1u << take) - 1)) << sh);
		v >>= take; *pos += take; n -= take;
	}
}
/* n values, each a trit t[i] and b low bits m[i], in the spec's order: groups of five, the 8 trit bits spread between
 * the values' bits (2 2 1 2 1), a last short group cut after its last value */
static void ta_put_trits(ta_u8 *buf, ta_u32 *pos, const ta_u8 *t, const ta_u8 *m, ta_u32 b, ta_u32 n) {
	static const ta_u32 tb[5] = {2, 2, 1, 2, 1}, ts[5] = {0, 2, 4, 5, 7};
	ta_u32 g, k;
	for (g = 0; g < n; g += 5) {
		ta_u32 tt[5] = {0, 0, 0, 0, 0}, T;
		for (k = 0; k < 5 && g + k < n; k++) tt[k] = t[g + k];
		T = ta_trit_enc[tt[0] + 3 * tt[1] + 9 * tt[2] + 27 * tt[3] + 81 * tt[4]];
		for (k = 0; k < 5 && g + k < n; k++) {
			ta_put(buf, pos, m[g + k], b);
			ta_put(buf, pos, (T >> ts[k]) & ((1u << tb[k]) - 1), tb[k]);
		}
	}
}
/* the block: mode, one partition, endpoint mode, endpoints from bit 17, colour component selector (dual plane:
 * alpha's) under the weights, the weights from the top bit down */
static void ta_block(ta_u8 out[16], ta_u32 mode, ta_u32 cem, const ta_u8 *wbits_buf, ta_u32 wbits, int dual, void (*ep)(ta_u8 *, ta_u32 *, const void *), const void *epd) {
	ta_u32 pos = 0, i;
	memset(out, 0, 16);
	ta_put(out, &pos, mode, 11);
	ta_put(out, &pos, 0, 2);
	ta_put(out, &pos, cem, 4);
	ep(out, &pos, epd);
	if (dual) { pos = 128 - wbits - 2; ta_put(out, &pos, 3, 2); }
	for (i = 0; i < (wbits + 7) / 8; i++) out[15 - i] |= ta_rev8[wbits_buf[i]]; /* (bit i -> bit 127 - i) */
}
static void ta_ep7(ta_u8 *o, ta_u32 *p, const void *d) { ta_u32 k; for (k = 0; k < 8; k++) ta_put(o, p, ((const ta_u8 *)d)[k], 7); }
static void ta_ep48(ta_u8 *o, ta_u32 *p, const void *d) {
	ta_u8 t[8], m[8];
	ta_u32 k;
	for (k = 0; k < 8; k++) { t[k] = ((const ta_u8 *)d)[k] >> 4; m[k] = ((const ta_u8 *)d)[k] & 15; }
	ta_put_trits(o, p, t, m, 4, 8);
}

static void ta_ep8(ta_u8 *o, ta_u32 *p, const void *d) { ta_u32 k; for (k = 0; k < 8; k++) ta_put(o, p, ((const ta_u8 *)d)[k], 8); }
static void ta_ep8x6(ta_u8 *o, ta_u32 *p, const void *d) { ta_u32 k; for (k = 0; k < 6; k++) ta_put(o, p, ((const ta_u8 *)d)[k], 8); }
static void ta_ep192(ta_u8 *o, ta_u32 *p, const void *d) {
	ta_u8 t[8], m[8];
	ta_u32 k;
	for (k = 0; k < 8; k++) { t[k] = ((const ta_u8 *)d)[k] >> 6; m[k] = ((const ta_u8 *)d)[k] & 63; }
	ta_put_trits(o, p, t, m, 6, 8);
}

static void ta_565(ta_u32 v, ta_u32 c[3]) {
	ta_u32 r5 = v >> 11, g6 = (v >> 5) & 63, b5 = v & 31;
	c[0] = r5 << 3 | r5 >> 2; c[1] = g6 << 2 | g6 >> 4; c[2] = b5 << 3 | b5 >> 2;
}
/* (2026-12-27, a Mali phone's skin) Smooth blocks under an alpha that varies. From 48 levels a colour can only be up to 2.7 of
 * 255 off, a whole block the same way: ambient light cube maps (DXT5, dark, 64 x 64) got steps at their blocks' edges, seen as
 * hard lines of light on faces and necks, and a flat normal map would get a tilt where there is none. Two more kinds, each one
 * plane, one of the two parts exact and the other a line fitted to it by least squares (so the block's mean is kept):
 *   - colour as DXT's own four steps, 8-bit end points; alpha follows (alpha of few levels: the ambient cubes);
 *   - alpha as DXT5's own eight steps, end points from 192 levels (0.7 off at most); colour follows (nearly one colour).
 * Returned: the squared error, the mean's counted four times; -1: neither. */
#define TA_ERR(sum, sq) ((sq) + 3 * (sum) * (sum) / 16)
static int ta_fine(ta_u32 idx, const ta_u8 a[16], ta_u32 pal[4][3], ta_u32 lo, ta_u32 hi, ta_u8 out[16]) {
	static const ta_u32 W8[8] = {0, 9, 18, 27, 37, 46, 55, 64}, w4[4] = {0, 64, 21, 43}; /* (w4: by DXT's index) */
	static const ta_u8 S4[4] = {0, 3, 1, 2};
	ta_u32 i, k, q[8], s0, s1, swap, wt[16];
	int ea = 1 << 30, ec = 1 << 30, a0 = 0, a1 = 0, n[4] = {0, 0, 0, 0}, as[4] = {0, 0, 0, 0};
	ta_u8 wb[16], o[8];
	for (i = 0; i < 16; i++) { ta_u32 d = (idx >> (2 * i)) & 3; n[d]++; as[d] += a[i]; }
	if (hi - lo <= 24) { /* (alpha along the colour's steps) */
		int sw = 0, sww = 0, sa = 0, swa = 0, det, sum = 0, sq = 0, l[4];
		for (k = 0; k < 4; k++) { int w = (int)w4[k]; sw += n[k] * w; sww += n[k] * w * w; sa += as[k]; swa += w * as[k]; }
		det = 16 * sww - sw * sw;
		{ float b = det > 0 ? (float)(16 * swa - sw * sa) / (float)det : 0, c = ((float)sa - b * (float)sw) / 16.0f, x = c + 0.5f, y = c + 64.0f * b + 0.5f;
		  a0 = x <= 0 ? 0 : x >= 255 ? 255 : (int)x; a1 = y <= 0 ? 0 : y >= 255 ? 255 : (int)y; }
		for (k = 0; k < 4; k++) l[k] = (a0 * (64 - (int)w4[k]) + a1 * (int)w4[k] + 32) >> 6;
		for (i = 0; i < 16; i++) { int e = l[(idx >> (2 * i)) & 3] - (int)a[i]; sum += e; sq += e * e; }
		ea = TA_ERR(sum, sq);
	}
	if (ea > 32) { /* (the colour along alpha's steps) */
		ta_u32 rng = 0;
		for (k = 0; k < 3; k++) {
			ta_u32 mn = 255, mx = 0;
			for (i = 0; i < 4; i++) if (n[i]) { if (pal[i][k] < mn) mn = pal[i][k]; if (pal[i][k] > mx) mx = pal[i][k]; }
			if (mx - mn > rng) rng = mx - mn;
		}
		if (rng <= 24) {
			int sw = 0, sww = 0, sc[3] = {0, 0, 0}, swc[3] = {0, 0, 0}, det, dw[4] = {0, 0, 0, 0};
			for (i = 0; i < 16; i++) {
				ta_u32 w = ((a[i] - lo) * 14 + (hi - lo)) / (2 * (hi - lo));
				wt[i] = w; sw += (int)W8[w]; sww += (int)(W8[w] * W8[w]); dw[(idx >> (2 * i)) & 3] += (int)W8[w];
			}
			det = 16 * sww - sw * sw;
			if (det > 0) {
				ec = 0;
				for (k = 0; k < 3; k++) {
					float b, c, x, y;
					int sum = 0, sq = 0;
					for (i = 0; i < 4; i++) { sc[k] += n[i] * (int)pal[i][k]; swc[k] += dw[i] * (int)pal[i][k]; }
					b = (float)(16 * swc[k] - sw * sc[k]) / (float)det; c = ((float)sc[k] - b * (float)sw) / 16.0f; x = c + 0.5f; y = c + 64.0f * b + 0.5f;
					q[2 * k] = ta_q192_near[x <= 0 ? 0 : x >= 255 ? 255 : (int)x]; q[2 * k + 1] = ta_q192_near[y <= 0 ? 0 : y >= 255 ? 255 : (int)y];
					for (i = 0; i < 16; i++) {
						int e = (int)((ta_q192_val[q[2 * k]] * (64 - W8[wt[i]]) + ta_q192_val[q[2 * k + 1]] * W8[wt[i]] + 32) >> 6) - (int)pal[(idx >> (2 * i)) & 3][k];
						sum += e; sq += e * e;
					}
					ec += TA_ERR(sum, sq);
				}
			}
		}
	}
	if (ea == 1 << 30 && ec == 1 << 30) return -1;
	memset(wb, 0, sizeof wb);
	if (ea <= ec) {
		ta_u32 wv = 0;
		s0 = pal[0][0] + pal[0][1] + pal[0][2]; s1 = pal[1][0] + pal[1][1] + pal[1][2];
		swap = s1 < s0;
		for (k = 0; k < 3; k++) { o[2 * k] = (ta_u8)pal[swap ? 1 : 0][k]; o[2 * k + 1] = (ta_u8)pal[swap ? 0 : 1][k]; }
		o[6] = (ta_u8)(swap ? a1 : a0); o[7] = (ta_u8)(swap ? a0 : a1);
		for (i = 0; i < 16; i++) { ta_u32 w = S4[(idx >> (2 * i)) & 3]; wv |= (swap ? 3 - w : w) << (2 * i); }
		for (i = 0; i < 4; i++) wb[i] = (ta_u8)(wv >> (8 * i));
		ta_block(out, 66, 12, wb, 32, 0, ta_ep8, o);
		return ea;
	}
	q[6] = ta_q192_near[lo]; q[7] = ta_q192_near[hi];
	s0 = ta_q192_val[q[0]] + ta_q192_val[q[2]] + ta_q192_val[q[4]]; s1 = ta_q192_val[q[1]] + ta_q192_val[q[3]] + ta_q192_val[q[5]];
	swap = s1 < s0;
	for (k = 0; k < 4; k++) { o[2 * k] = (ta_u8)(swap ? q[2 * k + 1] : q[2 * k]); o[2 * k + 1] = (ta_u8)(swap ? q[2 * k] : q[2 * k + 1]); }
	{
		unsigned long long wv = 0;
		for (i = 0; i < 16; i++) wv |= (unsigned long long)(swap ? 7 - wt[i] : wt[i]) << (3 * i);
		for (i = 0; i < 6; i++) wb[i] = (ta_u8)(wv >> (8 * i));
	}
	ta_block(out, 83, 12, wb, 48, 0, ta_ep192, o);
	return ec;
}
/* one DXT block (8 bytes DXT1, 16 the others: alpha first) -> one ASTC 4x4 block. fourcc_alpha: 0 DXT1, 3 DXT2/3,
 * 5 DXT4/5 */
static void ta_from_dxt(const ta_u8 *b, int kind, ta_u8 out[16]) {
	static const ta_u8 map4[4] = {0, 3, 1, 2}; /* DXT index -> ASTC 4-step weight from endpoint 0 to 1 */
	const ta_u8 *cb = kind ? b + 8 : b;
	ta_u32 c0 = cb[0] | (ta_u32)cb[1] << 8, c1 = cb[2] | (ta_u32)cb[3] << 8;
	ta_u32 idx = cb[4] | (ta_u32)cb[5] << 8 | (ta_u32)cb[6] << 16 | (ta_u32)cb[7] << 24;
	ta_u32 e0[3], e1[3], i, k;
	ta_u8 wb[16];
	ta_565(c0, e0); ta_565(c1, e1);
	memset(wb, 0, sizeof wb);
	if (!kind && c0 > c1) { /* DXT1, four colours: 8-bit endpoints, one plane -- the whole block in two 64-bit words */
		ta_u32 swap = e1[0] + e1[1] + e1[2] < e0[0] + e0[1] + e0[2];
		/* (DXT's 2-bit steps 0 1 2 3 = ASTC's 0 3 1 2: low bit lo^hi, high bit lo; inverted for a swap) */
		ta_u32 L = idx & 0x55555555u, H = (idx >> 1) & 0x55555555u, wv = (L ^ H) | (L << 1), wr;
		unsigned long long ep = 0, lo, hi;
		if (swap) wv = ~wv;
		for (k = 0; k < 3; k++) ep |= (unsigned long long)(swap ? e1[k] : e0[k]) << (16 * k) | (unsigned long long)(swap ? e0[k] : e1[k]) << (16 * k + 8);
		wr = (ta_u32)ta_rev8[wv & 255] << 24 | (ta_u32)ta_rev8[(wv >> 8) & 255] << 16 | (ta_u32)ta_rev8[(wv >> 16) & 255] << 8 | ta_rev8[wv >> 24];
		lo = 66ull | 8ull << 13 | ep << 17;
		hi = ep >> 47 | (unsigned long long)wr << 32;
		for (k = 0; k < 8; k++) { out[k] = (ta_u8)(lo >> (8 * k)); out[8 + k] = (ta_u8)(hi >> (8 * k)); }
		return;
	}
	if (!kind && !(idx & (idx >> 1) & 0x55555555u)) { /* DXT1, three colours and no transparent texel (2026-12-27: flat parts of normal maps
	   * are written so, the middle of two colours being the exact half; from 7-bit endpoints they were all a level too low):
	   * 8-bit endpoints, one plane of 3 steps */
		static const ta_u8 m3[4] = {0, 2, 1, 0};
		ta_u32 swap = e1[0] + e1[1] + e1[2] < e0[0] + e0[1] + e0[2], pos = 0;
		ta_u8 v[6], t[16], m[16];
		for (k = 0; k < 3; k++) { v[2 * k] = (ta_u8)(swap ? e1[k] : e0[k]); v[2 * k + 1] = (ta_u8)(swap ? e0[k] : e1[k]); }
		for (i = 0; i < 16; i++) { ta_u8 w = m3[(idx >> (2 * i)) & 3]; t[i] = (ta_u8)(swap ? 2 - w : w); m[i] = 0; }
		ta_put_trits(wb, &pos, t, m, 0, 16);
		ta_block(out, 81, 8, wb, 26, 0, ta_ep8x6, v);
		return;
	}
	if (!kind) { /* DXT1, three colours + transparent: RGBA endpoints at 7 bits, two planes of 3 steps */
		static const ta_u8 mapc[4] = {0, 2, 1, 0}, mapa[4] = {0, 0, 0, 2};
		ta_u8 v[8], t[32], m[32];
		ta_u32 q0[3], q1[3], s0 = 0, s1 = 0, pos = 0, swap;
		for (k = 0; k < 3; k++) {
			q0[k] = ta_q128_near[e0[k]]; q1[k] = ta_q128_near[e1[k]];
			s0 += q0[k] << 1 | q0[k] >> 6; s1 += q1[k] << 1 | q1[k] >> 6;
		}
		swap = s1 < s0;
		for (k = 0; k < 3; k++) { v[2 * k] = (ta_u8)(swap ? q1[k] : q0[k]); v[2 * k + 1] = (ta_u8)(swap ? q0[k] : q1[k]); }
		v[6] = swap ? 0 : 127; v[7] = swap ? 127 : 0; /* (alpha: 255 at endpoint 0, 0 at endpoint 1, before a swap) */
		for (i = 0; i < 16; i++) {
			ta_u32 d = (idx >> (2 * i)) & 3;
			t[2 * i] = mapc[d]; t[2 * i + 1] = mapa[d];
			if (swap) { t[2 * i] = (ta_u8)(2 - t[2 * i]); t[2 * i + 1] = (ta_u8)(2 - t[2 * i + 1]); }
			m[2 * i] = m[2 * i + 1] = 0;
		}
		ta_put_trits(wb, &pos, t, m, 0, 32);
		ta_block(out, 1105, 12, wb, 52, 1, ta_ep7, v);
		return;
	}
	{ /* DXT2-5: RGBA endpoints from 48 levels, either two planes of 4 steps (colour as DXT's own, alpha in 4 steps
	   * between the block's alpha extremes) or one plane of 16 steps for all four (a flat colour with an alpha ramp:
	   * more alpha steps than DXT5's 8) -- whichever is nearer the DXT block */
		static const ta_u32 W4[4] = {0, 21, 43, 64};
		ta_u8 a[16], v[8];
		ta_u32 lo = 255, hi = 0, q[8], u[8], pal[4][3], s0, s1, pos = 0, swap;
		ta_u32 wa[16], wc[16], wb16[16], errA = 0, errB = ~0u, pairB = 0;
		int errF;
		if (kind == 3) for (i = 0; i < 16; i++) a[i] = (ta_u8)(((b[i / 2] >> (4 * (i & 1))) & 15) * 17);
		else {
			ta_u32 a0 = b[0], a1 = b[1], ap[8];
			unsigned long long bits = 0;
			for (k = 0; k < 6; k++) bits |= (unsigned long long)b[2 + k] << (8 * k);
			ap[0] = a0; ap[1] = a1;
			if (a0 > a1) for (k = 1; k < 7; k++) ap[k + 1] = ((7 - k) * a0 + k * a1 + 3) / 7;
			else { for (k = 1; k < 5; k++) ap[k + 1] = ((5 - k) * a0 + k * a1 + 2) / 5; ap[6] = 0; ap[7] = 255; }
			for (i = 0; i < 16; i++) a[i] = (ta_u8)ap[(bits >> (3 * i)) & 7];
		}
		for (k = 0; k < 3; k++) { /* (DXT's four colours: the target) */
			pal[0][k] = e0[k]; pal[1][k] = e1[k];
			pal[2][k] = (2 * e0[k] + e1[k] + 1) / 3; pal[3][k] = (e0[k] + 2 * e1[k] + 1) / 3;
		}
		for (i = 0; i < 16; i++) { if (a[i] < lo) lo = a[i]; if (a[i] > hi) hi = a[i]; }
		if (lo == hi) { /* one alpha (opaque, mostly): RGBA endpoints 8-bit exact, one plane of DXT's own colour steps -- as
		                 * DXT1's four-colour blocks, whole in two 64-bit words */
			ta_u32 sw = e1[0] + e1[1] + e1[2] < e0[0] + e0[1] + e0[2];
			ta_u32 L = idx & 0x55555555u, H = (idx >> 1) & 0x55555555u, wv = (L ^ H) | (L << 1), wr;
			unsigned long long ep = 0, lo64, hi64;
			if (sw) wv = ~wv;
			for (k = 0; k < 3; k++) ep |= (unsigned long long)(sw ? e1[k] : e0[k]) << (16 * k) | (unsigned long long)(sw ? e0[k] : e1[k]) << (16 * k + 8);
			ep |= (unsigned long long)lo << 48 | (unsigned long long)lo << 56;
			wr = (ta_u32)ta_rev8[wv & 255] << 24 | (ta_u32)ta_rev8[(wv >> 8) & 255] << 16 | (ta_u32)ta_rev8[(wv >> 16) & 255] << 8 | ta_rev8[wv >> 24];
			lo64 = 66ull | 12ull << 13 | ep << 17;
			hi64 = ep >> 47 | (unsigned long long)wr << 32;
			for (k = 0; k < 8; k++) { out[k] = (ta_u8)(lo64 >> (8 * k)); out[8 + k] = (ta_u8)(hi64 >> (8 * k)); }
			return;
		}
		errF = ta_fine(idx, a, pal, lo, hi, out); /* (2026-12-27: the smooth blocks) */
		if (errF >= 0 && errF <= 48) return;
		for (k = 0; k < 3; k++) { q[2 * k] = ta_q48_near[e0[k]]; q[2 * k + 1] = ta_q48_near[e1[k]]; }
		q[6] = ta_q48_near[lo]; q[7] = ta_q48_near[hi];
		for (k = 0; k < 8; k++) u[k] = ta_q48_val[q[k]];
#define TA_LERP(x, y, w) (((x) * (64 - (w)) + (y) * (w) + 32) >> 6)
#define TA_SQ(x) ((ta_u32)((int)(x) * (int)(x)))
		{ /* A: DXT's colour steps, alpha's nearest of 4 (by the midpoints between the 4 levels) */
			ta_u32 L[4], m01, m12, m23, errAa = 0;
			int corr = 0;
			for (k = 0; k < 4; k++) L[k] = TA_LERP(u[6], u[7], W4[k]);
			m01 = L[0] + L[1]; m12 = L[1] + L[2]; m23 = L[2] + L[3]; /* (twice the midpoints: L rises from u[6] = lo) */
			for (i = 0; i < 16; i++) {
				ta_u32 d = (idx >> (2 * i)) & 3, a2 = 2u * a[i];
				wc[i] = map4[d];
				wa[i] = a2 < m01 ? 0 : a2 < m12 ? 1 : a2 < m23 ? 2 : 3;
				errAa += TA_SQ((int)L[wa[i]] - a[i]);
			}
			/* B only where A lost alpha (rms over 3 levels: an alpha ramp -- opaque and two-level blocks are exact in A),
			 * its alpha extremes paired with the colours the way alpha runs along them */
			if (errAa > 16 * 9) {
				for (i = 0; i < 16; i++) {
					ta_u32 d = (idx >> (2 * i)) & 3;
					for (k = 0; k < 3; k++) errA += TA_SQ((int)TA_LERP(u[2 * k], u[2 * k + 1], W4[wc[i]]) - (int)pal[d][k]);
					corr += ((int)wc[i] * 2 - 3) * ((int)a[i] * 2 - (int)(lo + hi)); /* (alpha rising with the colour step, or falling) */
				}
				errA += errAa;
			}
			if (errAa > 16 * 9) {
				ta_u32 e0a = corr < 0 ? u[7] : u[6], e1a = corr < 0 ? u[6] : u[7], err = 0, wt[16];
				int D[4] = {(int)u[1] - (int)u[0], (int)u[3] - (int)u[2], (int)u[5] - (int)u[4], (int)e1a - (int)e0a};
				int dd = D[0] * D[0] + D[1] * D[1] + D[2] * D[2] + D[3] * D[3];
				float inv = dd ? 15.0f / (float)dd : 0;
				for (i = 0; i < 16 && err < errA; i++) {
					ta_u32 d = (idx >> (2 * i)) & 3, be = ~0u, ww, e, w0 = 0, w1 = 0;
					if (dd) { /* (the texel projected onto the line: the two nearest of the 16 steps) */
						int dot = ((int)pal[d][0] - (int)u[0]) * D[0] + ((int)pal[d][1] - (int)u[2]) * D[1] + ((int)pal[d][2] - (int)u[4]) * D[2] + ((int)a[i] - (int)e0a) * D[3];
						float t = (float)dot * inv;
						w0 = t <= 0 ? 0 : t >= 15 ? 15 : (ta_u32)t; w1 = w0 < 15 ? w0 + 1 : 15;
					}
					for (ww = w0; ww <= w1; ww++) {
						ta_u32 W = ww << 2 | ww >> 2;
						if (W > 32) W++;
						e = TA_SQ((int)TA_LERP(e0a, e1a, W) - a[i]);
						for (k = 0; k < 3; k++) e += TA_SQ((int)TA_LERP(u[2 * k], u[2 * k + 1], W) - (int)pal[d][k]);
						if (e < be) { be = e; wt[i] = ww; }
					}
					err += be;
				}
				if (i == 16 && err < errA) { errB = err; pairB = corr < 0; memcpy(wb16, wt, sizeof wt); }
			}
		}
		if (errF >= 0) { /* (against the finer kinds: the mean's error counted as they count it) */
			int m[4] = {0, 0, 0, 0}, sq = 0, B = errB < errA, e;
			for (i = 0; i < 16; i++) {
				ta_u32 d = (idx >> (2 * i)) & 3, W = B ? (wb16[i] << 2 | wb16[i] >> 2) + ((wb16[i] << 2 | wb16[i] >> 2) > 32) : W4[wc[i]];
				for (k = 0; k < 3; k++) { e = (int)TA_LERP(u[2 * k], u[2 * k + 1], W) - (int)pal[d][k]; m[k] += e; sq += e * e; }
				e = (int)(B ? TA_LERP(pairB ? u[7] : u[6], pairB ? u[6] : u[7], W) : TA_LERP(u[6], u[7], W4[wa[i]])) - (int)a[i]; m[3] += e; sq += e * e;
			}
			if (errF <= sq + 3 * (m[0] * m[0] + m[1] * m[1] + m[2] * m[2] + m[3] * m[3]) / 16) return;
		}
#undef TA_LERP
#undef TA_SQ
		if (errB < errA) { /* (alpha's endpoints as paired) */
			if (pairB) { ta_u32 t = q[6]; q[6] = q[7]; q[7] = t; }
		}
		s0 = ta_q48_val[q[0]] + ta_q48_val[q[2]] + ta_q48_val[q[4]];
		s1 = ta_q48_val[q[1]] + ta_q48_val[q[3]] + ta_q48_val[q[5]];
		swap = s1 < s0;
		for (k = 0; k < 4; k++) { v[2 * k] = (ta_u8)(swap ? q[2 * k + 1] : q[2 * k]); v[2 * k + 1] = (ta_u8)(swap ? q[2 * k] : q[2 * k + 1]); }
		{
			unsigned long long wv = 0;
			if (errB < errA) for (i = 0; i < 16; i++) wv |= (unsigned long long)wb16[i] << (4 * i);
			else for (i = 0; i < 16; i++) wv |= (unsigned long long)(wc[i] | wa[i] << 2) << (4 * i);
			if (swap) wv = ~wv; /* (15 - w, 3 - w: the bits inverted) */
			for (i = 0; i < 8; i++) wb[i] = (ta_u8)(wv >> (8 * i));
			(void)pos;
			ta_block(out, errB < errA ? 578 : 1090, 12, wb, 64, errB >= errA, ta_ep48, v);
		}
	}
}
/* a level: w x h texels of DXT blocks (rows spitch bytes apart) -> ASTC blocks, rows packed */
static void tex_astc_from_dxt(int kind, const ta_u8 *src, ta_u32 spitch, ta_u32 w, ta_u32 h, ta_u8 *dst) {
	ta_u32 bx, by, bw = (w + 3) / 4, bh = (h + 3) / 4, bs = kind ? 16 : 8;
	ta_init();
	for (by = 0; by < bh; by++)
		for (bx = 0; bx < bw; bx++) ta_from_dxt(src + (size_t)by * spitch + (size_t)bx * bs, kind, dst + ((size_t)by * bw + bx) * 16);
}
#endif
