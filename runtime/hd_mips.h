/* hd_mips.h -- smaller levels for the HD textures that come with one level only (issue #103, 2026-12-29).
 *
 * The HD Fonts and GUI mod's pictures are four times the game's size and have no mip levels: at 1280x720 the menus drew
 * every fourth texel or so of them -- jagged letters and lines. Such a texture gets up to three smaller levels here: made by
 * a thread of their own (an 8192 x 8192 font sheet takes some tenths of a second: never on the main thread), handed over at
 * the end of a frame, one level a frame. Until they are there the texture is drawn as before, from level 0 alone
 * (Obj.hd_lv 1; 2: they are there -- vk_d3d9.c sampler_for).
 * Each level is the 2 x 2 mean of the one before, compressed again to the texture's format (DXT1, DXT3, DXT5; 32 bits: as it
 * is), in tiles of 64 x 64 texels, so no whole picture is ever unpacked. XRC_HD_MIPS=0: none made. */
#ifndef HD_MIPS_H
#define HD_MIPS_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#define HDM_MAX 3
#define HDM_DXT(f, n) ((f) == (0x545844u | (uint32_t)(n) << 24))

static void hdm_c565(uint32_t v, uint8_t *o) { uint32_t r = v >> 11 & 31, g = v >> 5 & 63, b = v & 31; o[0] = (uint8_t)(b << 3 | b >> 2); o[1] = (uint8_t)(g << 2 | g >> 4); o[2] = (uint8_t)(r << 3 | r >> 2); o[3] = 255; }
/* a DXT color block -> 4 x 4 texels B G R A at d (dp bytes a row); one: DXT1's three-color form allowed */
static void hdm_dec_c(const uint8_t *s, uint8_t *d, int dp, int one) {
	uint32_t a = s[0] | (uint32_t)s[1] << 8, b = s[2] | (uint32_t)s[3] << 8, ix = s[4] | (uint32_t)s[5] << 8 | (uint32_t)s[6] << 16 | (uint32_t)s[7] << 24;
	uint8_t p[4][4];
	int i, y, x;
	hdm_c565(a, p[0]); hdm_c565(b, p[1]);
	if (a > b || !one) { for (i = 0; i < 3; i++) { p[2][i] = (uint8_t)((2 * p[0][i] + p[1][i]) / 3); p[3][i] = (uint8_t)((p[0][i] + 2 * p[1][i]) / 3); } p[2][3] = p[3][3] = 255; }
	else { for (i = 0; i < 3; i++) { p[2][i] = (uint8_t)((p[0][i] + p[1][i]) / 2); p[3][i] = 0; } p[2][3] = 255; p[3][3] = 0; }
	for (y = 0; y < 4; y++) for (x = 0; x < 4; x++, ix >>= 2) memcpy(d + y * dp + x * 4, p[ix & 3], 4);
}
static void hdm_apal(uint32_t a, uint32_t b, uint8_t *p) {
	int i;
	p[0] = (uint8_t)a; p[1] = (uint8_t)b;
	if (a > b) for (i = 1; i < 7; i++) p[1 + i] = (uint8_t)(((7 - (uint32_t)i) * a + (uint32_t)i * b) / 7);
	else { for (i = 1; i < 5; i++) p[1 + i] = (uint8_t)(((5 - (uint32_t)i) * a + (uint32_t)i * b) / 5); p[6] = 0; p[7] = 255; }
}
static void hdm_dec_a(const uint8_t *s, uint8_t *d, int dp, int five) {
	int i;
	if (five) {
		uint8_t p[8];
		uint64_t ix = 0;
		hdm_apal(s[0], s[1], p);
		for (i = 0; i < 6; i++) ix |= (uint64_t)s[2 + i] << (8 * i);
		for (i = 0; i < 16; i++, ix >>= 3) d[(i >> 2) * dp + (i & 3) * 4 + 3] = p[ix & 7];
	} else for (i = 0; i < 16; i++) d[(i >> 2) * dp + (i & 3) * 4 + 3] = (uint8_t)((s[i >> 1] >> ((i & 1) * 4) & 15) * 17);
}
static uint32_t hdm_565(const float *c) {
	int b = (int)(c[0] * (31.0f / 255.0f) + 0.5f), g = (int)(c[1] * (63.0f / 255.0f) + 0.5f), r = (int)(c[2] * (31.0f / 255.0f) + 0.5f);
	b = b < 0 ? 0 : b > 31 ? 31 : b; g = g < 0 ? 0 : g > 63 ? 63 : g; r = r < 0 ? 0 : r > 31 ? 31 : r;
	return (uint32_t)(r << 11 | g << 5 | b);
}
/* the 16 texels' indexes in the palette of a, b; returns the squared error (cut: texels under 128 of alpha see-through, index 3) */
static uint32_t hdm_fit(const uint8_t *t, uint32_t a, uint32_t b, int three, uint32_t *ix) {
	uint8_t p[4][4];
	uint32_t e = 0, out = 0;
	int i, k, n = three ? 3 : 4;
	hdm_c565(a, p[0]); hdm_c565(b, p[1]);
	for (i = 0; i < 3; i++) { if (three) p[2][i] = (uint8_t)((p[0][i] + p[1][i]) / 2); else { p[2][i] = (uint8_t)((2 * p[0][i] + p[1][i]) / 3); p[3][i] = (uint8_t)((p[0][i] + 2 * p[1][i]) / 3); } }
	for (i = 0; i < 16; i++) {
		uint32_t best = ~0u, bk = 0;
		if (three && t[i * 4 + 3] < 128) { out |= 3u << (2 * i); continue; }
		for (k = 0; k < n; k++) { int x = t[i * 4] - p[k][0], y = t[i * 4 + 1] - p[k][1], z = t[i * 4 + 2] - p[k][2]; uint32_t q = (uint32_t)(x * x + y * y + z * z); if (q < best) { best = q; bk = (uint32_t)k; } }
		out |= bk << (2 * i); e += best;
	}
	*ix = out;
	return e;
}
/* 4 x 4 texels (t: 16 x B G R A) -> a color block */
static void hdm_enc_c(const uint8_t *t, uint8_t *d, int one) {
	float m[3] = {0, 0, 0}, cv[6] = {0}, v[3] = {1, 1, 1}, lo = 1e9f, hi = -1e9f, ea[3], eb[3];
	int i, k, n = 0, cut = 0;
	uint32_t a, b, ix = 0, e;
	for (i = 0; i < 16; i++) { if (one && t[i * 4 + 3] < 128) { cut = 1; continue; } for (k = 0; k < 3; k++) m[k] += t[i * 4 + k]; n++; }
	if (!n) { memset(d, 0, 4); memset(d + 4, 0xff, 4); return; } /* (all see-through) */
	for (k = 0; k < 3; k++) m[k] /= (float)n;
	for (i = 0; i < 16; i++) {
		float x = t[i * 4] - m[0], y = t[i * 4 + 1] - m[1], z = t[i * 4 + 2] - m[2];
		if (one && t[i * 4 + 3] < 128) continue;
		cv[0] += x * x; cv[1] += x * y; cv[2] += x * z; cv[3] += y * y; cv[4] += y * z; cv[5] += z * z;
	}
	/* (the colors' main axis: started at the channel that varies most, so opposite channels do not cancel) */
	if (cv[0] >= cv[3] && cv[0] >= cv[5]) v[0] = cv[0], v[1] = cv[1], v[2] = cv[2]; else if (cv[3] >= cv[5]) v[0] = cv[1], v[1] = cv[3], v[2] = cv[4]; else v[0] = cv[2], v[1] = cv[4], v[2] = cv[5];
	for (i = 0; i < 4; i++) {
		float x = cv[0] * v[0] + cv[1] * v[1] + cv[2] * v[2], y = cv[1] * v[0] + cv[3] * v[1] + cv[4] * v[2], z = cv[2] * v[0] + cv[4] * v[1] + cv[5] * v[2];
		float s = x < 0 ? -x : x, q = y < 0 ? -y : y, w = z < 0 ? -z : z;
		if (q > s) s = q;
		if (w > s) s = w;
		if (s < 1e-6f) break;
		v[0] = x / s; v[1] = y / s; v[2] = z / s;
	}
	{ float l = v[0] * v[0] + v[1] * v[1] + v[2] * v[2]; if (l < 1e-9f) { v[0] = v[1] = v[2] = 1; l = 3; }
	  for (i = 0; i < 16; i++) { float q; if (one && t[i * 4 + 3] < 128) continue; q = ((t[i * 4] - m[0]) * v[0] + (t[i * 4 + 1] - m[1]) * v[1] + (t[i * 4 + 2] - m[2]) * v[2]) / l; if (q < lo) lo = q; if (q > hi) hi = q; } }
	for (k = 0; k < 3; k++) { ea[k] = m[k] + v[k] * hi; eb[k] = m[k] + v[k] * lo; }
	a = hdm_565(ea); b = hdm_565(eb);
	if (cut) { if (a > b) { e = a; a = b; b = e; } hdm_fit(t, a, b, 1, &ix); } /* (a <= b: the three-color form) */
	else {
		if (a < b) { e = a; a = b; b = e; }
		if (a != b) {
			uint32_t e0 = hdm_fit(t, a, b, 0, &ix), a2, b2, i2;
			float in[3], ib[3]; /* (once more with the ends drawn in a sixteenth: often the smaller error) */
			for (k = 0; k < 3; k++) { in[k] = ea[k] + (eb[k] - ea[k]) / 16.0f; ib[k] = eb[k] + (ea[k] - eb[k]) / 16.0f; }
			a2 = hdm_565(in); b2 = hdm_565(ib);
			if (a2 < b2) { e = a2; a2 = b2; b2 = e; }
			if (a2 != b2 && e0 && hdm_fit(t, a2, b2, 0, &i2) < e0) { a = a2; b = b2; ix = i2; }
		} /* (one color: index 0) */
	}
	d[0] = (uint8_t)a; d[1] = (uint8_t)(a >> 8); d[2] = (uint8_t)b; d[3] = (uint8_t)(b >> 8);
	d[4] = (uint8_t)ix; d[5] = (uint8_t)(ix >> 8); d[6] = (uint8_t)(ix >> 16); d[7] = (uint8_t)(ix >> 24);
}
static uint32_t hdm_afit(const uint8_t *t, uint32_t a, uint32_t b, uint64_t *ix) {
	uint8_t p[8];
	uint32_t e = 0;
	int i, k;
	*ix = 0;
	hdm_apal(a, b, p);
	for (i = 0; i < 16; i++) { int best = 1 << 20, bk = 0; for (k = 0; k < 8; k++) { int x = t[i * 4 + 3] - p[k]; if (x * x < best) { best = x * x; bk = k; } } e += (uint32_t)best; *ix |= (uint64_t)bk << (3 * i); }
	return e;
}
static void hdm_enc_a(const uint8_t *t, uint8_t *d, int five) {
	int i;
	if (five) {
		uint32_t lo = 255, hi = 0, l2 = 255, h2 = 0, a, b;
		uint64_t ix, i2;
		for (i = 0; i < 16; i++) { uint32_t v = t[i * 4 + 3]; if (v < lo) lo = v; if (v > hi) hi = v; if (v > 0 && v < 255) { if (v < l2) l2 = v; if (v > h2) h2 = v; } }
		a = hi; b = lo;
		if (hi == lo) ix = 0;
		else {
			uint32_t e = hdm_afit(t, hi, lo, &ix);
			if (e && (lo == 0 || hi == 255) && l2 <= h2 && hdm_afit(t, l2, h2, &i2) < e) { a = l2; b = h2; ix = i2; } /* (0 and 255 exact, six between) */
		}
		d[0] = (uint8_t)a; d[1] = (uint8_t)b;
		for (i = 0; i < 6; i++) d[2 + i] = (uint8_t)(ix >> (8 * i));
	} else for (i = 0; i < 8; i++) d[i] = (uint8_t)((t[i * 8 + 3] + 8) / 17 | (t[i * 8 + 7] + 8) / 17 << 4);
}
static int hdm_levels(uint32_t w, uint32_t h) { int n = 0; while (n < HDM_MAX && (w >> (n + 1)) >= 4 && (h >> (n + 1)) >= 4) n++; return n; }
static int hdm_bb(uint32_t fmt) { return HDM_DXT(fmt, '1') ? 8 : HDM_DXT(fmt, '3') || HDM_DXT(fmt, '5') ? 16 : 0; } /* (0: 32 bits a texel) */
static size_t hdm_size(uint32_t fmt, uint32_t w, uint32_t h) { int bb = hdm_bb(fmt); return bb ? (size_t)((w + 3) / 4) * ((h + 3) / 4) * (size_t)bb : (size_t)w * h * 4; }
/* levels 1 .. n of the w x h picture src (its rows without gaps), one after the other in out (hdm_size of each level's size) */
static void hdm_make(const uint8_t *src, uint32_t fmt, uint32_t w, uint32_t h, int n, uint8_t *out) {
	int bb = hdm_bb(fmt), one = bb == 8, five = HDM_DXT(fmt, '5'), l;
	uint32_t tx, ty, x, y;
	uint8_t *lv[HDM_MAX + 1], (*T)[64 * 64 * 4] = (uint8_t (*)[64 * 64 * 4])malloc(2 * 64 * 64 * 4);
	if (!T) { size_t z = 0; for (l = 1; l <= n; l++) z += hdm_size(fmt, w >> l, h >> l); memset(out, 0, z); return; }
	for (l = 1; l <= n; l++) { lv[l] = out; out += hdm_size(fmt, w >> l, h >> l); }
	for (ty = 0; ty < h; ty += 64) for (tx = 0; tx < w; tx += 64) {
		uint32_t tw = w - tx < 64 ? w - tx : 64, th = h - ty < 64 ? h - ty : 64, S = 64;
		uint8_t *t = T[0], *u = T[1], *q;
		if (bb) {
			uint32_t bw = (w + 3) / 4;
			for (y = 0; y < th; y += 4) for (x = 0; x < tw; x += 4) {
				const uint8_t *s = src + ((size_t)((ty + y) / 4) * bw + (tx + x) / 4) * (size_t)bb;
				uint8_t *d = t + (y * 64 + x) * 4;
				hdm_dec_c(one ? s : s + 8, d, 256, one);
				if (!one) hdm_dec_a(s, d, 256, five);
			}
		} else for (y = 0; y < th; y++) memcpy(t + y * 256, src + ((size_t)(ty + y) * w + tx) * 4, (size_t)tw * 4);
		if (bb) { tw = (tw + 3) & ~3u; th = (th + 3) & ~3u; }
		for (y = 0; y < th && tw < 64; y++) for (x = tw; x < 64; x++) memcpy(t + (y * 64 + x) * 4, t + (y * 64 + tw - 1) * 4, 4); /* (past the edge: the edge's) */
		for (y = th; y < 64; y++) memcpy(t + y * 256, t + (th - 1) * 256, 256);
		for (l = 1; l <= n; l++) {
			uint32_t D = S / 2, W = w >> l, H = h >> l, ox = tx >> l, oy = ty >> l;
			for (y = 0; y < D; y++) for (x = 0; x < D; x++) { /* (64 texels a row in both) */
				const uint8_t *a = t + (y * 2 * 64 + x * 2) * 4, *b = a + 256;
				uint8_t *d = u + (y * 64 + x) * 4;
				d[0] = (uint8_t)((a[0] + a[4] + b[0] + b[4] + 2) >> 2); d[1] = (uint8_t)((a[1] + a[5] + b[1] + b[5] + 2) >> 2);
				d[2] = (uint8_t)((a[2] + a[6] + b[2] + b[6] + 2) >> 2); d[3] = (uint8_t)((a[3] + a[7] + b[3] + b[7] + 2) >> 2);
			}
			if (bb) {
				uint32_t bw = (W + 3) / 4, i;
				for (y = 0; y < D && oy + y < H; y += 4) for (x = 0; x < D && ox + x < W; x += 4) {
					uint8_t b16[64], *d = lv[l] + ((size_t)((oy + y) / 4) * bw + (ox + x) / 4) * (size_t)bb;
					for (i = 0; i < 4; i++) memcpy(b16 + i * 16, u + ((y + i) * 64 + x) * 4, 16);
					if (!one) hdm_enc_a(b16, d, five);
					hdm_enc_c(b16, one ? d : d + 8, one);
				}
			} else for (y = 0; y < D && oy + y < H; y++) if (ox < W) memcpy(lv[l] + ((size_t)(oy + y) * W + ox) * 4, u + y * 256, (size_t)(W - ox < D ? W - ox : D) * 4);
			q = t; t = u; u = q; S = D;
		}
	}
	free(T);
}
#endif
