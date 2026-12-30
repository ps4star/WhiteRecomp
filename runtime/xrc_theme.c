/* xrc_theme.c -- the in-game options page in the game's own look: FINAL FANTASY XIII-2's Settings screen (guitaripod's
 * PR #22); the same file in WhiteRecomp (XIII) and WeissRecomp (LIGHTNING RETURNS) since 2026-12-09.
 *
 * The rows, the values and the keys are xrc_menu.c's (the launcher's Game Options, live); this file is the drawing:
 * the row bands of the game's Settings screen (a light-to-black gradient on the left, black on the right, a slanted
 * edge between them), white text with its hard shadow, the clockwork disc, a pointer at the chosen row, the pad's
 * button glyphs, the dimmed picture behind. The page is painted into RGBA8 premultiplied pixels at the surface's own
 * resolution, once per change (vk_d3d9.c caches the upload), and blended over the picture there.
 *
 * It needs no mod (2026-12-10). The text is set in a built-in face -- Noto Sans Regular (SIL Open Font License 1.1),
 * its ASCII outlines in xrc_theme_glyphs.h, rasterized here into a sheet laid out like the game's (4x the design size)
 * when the page is first needed -- and the pointer, the button glyphs and the clockwork disc are drawn. With the HD
 * Fonts and GUI pack installed (XRC_HD_DIR) the game's own pictures are used instead, each one that is there: its font
 * sheets (wfnt18 for the body, wfnt28 for the title: 4x the screen's font, wfnt18.dds is 8192x4096, the ASCII glyphs
 * in one line of it -- the glyph tables are that line's rectangles and advances, measured from the sheets; XIII's and
 * LR's line sits elsewhere than XIII-2's: THEME_DY18 / THEME_DY28 below, the glyphs' x places and shapes the same),
 * its pointing-hand cursor (cursor001), its button glyphs (button_set01) and XIII-2's clockwork disc (001). Nothing of
 * the game's files is copied or shipped: those are decoded from the player's install when the page is first drawn.
 *
 * XRC_MENU_STYLE=plain keeps the plain box (vk_d3d9.c draw_menu) instead of the page. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "xrc_rt.h"
#include "xrc_theme.h"
#if defined(__has_include)
#if __has_include("xrc_game.h")
#include "xrc_game.h"
#endif
#endif
#ifndef XRC_GAME_FF13
#define XRC_GAME_FF13 1 /* (WhiteRecomp has no xrc_game.h) */
#endif
/* the game's sheets: the ASCII line's place against XIII-2's (rows of the 4x atlas), the page's corner name, and the pad
 * glyphs the footer draws (button_set01: B, A, LB, RB, the stick up / down, left / right) */
#if defined(XRC_GAME_LR) && XRC_GAME_LR
#define THEME_DY18 5280 /* (LR's wfnt18 is 8192 x 8192: the line at 7513, XIII-2's at 2233) */
#define THEME_DY28 384
#define THEME_BRAND "WEISSRECOMP"
#define THEME_BTN {{0, 0, 96, 96}, {100, 0, 96, 96}, {208, 0, 136, 96}, {364, 0, 136, 96}, {154, 290, 40, 66}, {3, 363, 74, 34}} /* (LR's 512 x 512 sheet: no stick glyphs -- its arrows) */
#elif XRC_GAME_FF13
#define THEME_DY18 (-176)
#define THEME_DY28 (-760)
#define THEME_BRAND "WHITERECOMP"
#endif
#ifndef THEME_DY18
#define THEME_DY18 0
#define THEME_DY28 0
#define THEME_BRAND "ALBARECOMP"
#endif
#ifndef THEME_BTN
#define THEME_BTN {{0, 0, 96, 96}, {100, 0, 96, 96}, {208, 0, 136, 96}, {364, 0, 136, 96}, {300, 376, 96, 96}, {400, 376, 96, 96}}
#endif

/* ---- the glyphs of a sheet: '!' .. '~', the rectangle in the atlas, the advance, the ink above the baseline (the
 * game's sheets' ASCII line: wfnt18 at y 2200..2320, wfnt28 at 4900..5015) ---- */
typedef struct { unsigned short x; short w, h, adv, oy; } TGlyph;
#include "xrc_theme_glyphs.h"

typedef struct {
	const TGlyph *g;
	int base;          /* (the baseline's y in the atlas) */
	int size;          /* (the design size: 18, 28 -- the sheets are 4x) */
	int x0, x1;        /* (the ASCII line's y span in the atlas, decoded) */
	int y0, y1;
	unsigned *px;      /* (the decoded band: w x (y1-y0), RGBA white on black -- the black is no ink) */
	int w, ok;
	float track;       /* (the advance's share kept: the body font is set a little tighter than the sheet's own) */
	const short *lx;   /* (where each rectangle starts against the pen, atlas pixels: the built-in face's side bearings;
	                    * 0 for the game's sheets -- their rectangles are the ink) */
} TFont;

static TFont f18, f28;
static unsigned *bd_px; /* (the backdrop's cache, below) */
static int bd_opaque = -1;
static int theme_state = -1;  /* (-1: not looked for; 0: not there or failed; 1: ready) */
static int theme_said;

/* ---- DDS ---- */
static unsigned dw(const unsigned char *b, int o) { return (unsigned)b[o] | (unsigned)b[o + 1] << 8 | (unsigned)b[o + 2] << 16 | (unsigned)b[o + 3] << 24; }
static unsigned short w16(const unsigned char *b) { return (unsigned short)(b[0] | b[1] << 8); }
static void rgb565(unsigned short c, unsigned char *r, unsigned char *g, unsigned char *b) {
	*r = (unsigned char)((c >> 11) * 255 / 31);
	*g = (unsigned char)(((c >> 5) & 63) * 255 / 63);
	*b = (unsigned char)((c & 31) * 255 / 31);
}
/* one DXT1 block: 4x4 RGBA into out (stride 4*4) -- the 3-colour mode's index 3 transparent */
static void dxt1_block(const unsigned char *s, unsigned char *out) {
	unsigned short c0 = w16(s), c1 = w16(s + 2);
	unsigned v = dw(s, 4), k;
	unsigned char r[4], g[4], b[4], a[4];
	rgb565(c0, &r[0], &g[0], &b[0]); rgb565(c1, &r[1], &g[1], &b[1]);
	a[0] = a[1] = a[2] = a[3] = 255;
	if (c0 > c1) {
		r[2] = (unsigned char)((2 * r[0] + r[1]) / 3); g[2] = (unsigned char)((2 * g[0] + g[1]) / 3); b[2] = (unsigned char)((2 * b[0] + b[1]) / 3);
		r[3] = (unsigned char)((r[0] + 2 * r[1]) / 3); g[3] = (unsigned char)((g[0] + 2 * g[1]) / 3); b[3] = (unsigned char)((b[0] + 2 * b[1]) / 3);
	} else {
		r[2] = (unsigned char)((r[0] + r[1]) / 2); g[2] = (unsigned char)((g[0] + g[1]) / 2); b[2] = (unsigned char)((b[0] + b[1]) / 2);
		r[3] = g[3] = b[3] = 0; a[3] = 0;
	}
	for (k = 0; k < 16; k++) {
		unsigned i = (v >> (2 * k)) & 3;
		out[4 * k] = r[i]; out[4 * k + 1] = g[i]; out[4 * k + 2] = b[i]; out[4 * k + 3] = a[i];
	}
}
/* a 32-bit DDS's pixel (masks from the header) as RGBA */
static unsigned mask_scale(unsigned v, unsigned m) {
	unsigned t = m, sh = 0;
	if (!m) return 0;
	while (!(t & 1u)) { t >>= 1; sh++; }
	return (unsigned)(((unsigned long long)((v & m) >> sh) * 255) / t);
}
static void mask_px(const unsigned char *p, unsigned rm, unsigned gm, unsigned bm, unsigned am, unsigned char *o) {
	unsigned v = dw(p, 0);
	o[0] = (unsigned char)mask_scale(v, rm);
	o[1] = (unsigned char)mask_scale(v, gm);
	o[2] = (unsigned char)mask_scale(v, bm);
	o[3] = (unsigned char)(am ? mask_scale(v, am) : 255);
}
/* the ASCII band of a sheet, from y0 to y1 (atlas pixels), as white-on-black RGBA (the black is no ink) */
static int font_load(TFont *f, const char *path, int y0, int y1) {
	FILE *fp;
	long sz;
	unsigned char *b;
	unsigned w, h, fourcc, pff, bits, rm, gm, bm, am, by0, by1, bh, bw, x, y;
	f->ok = 0;
	if (!(fp = fopen(path, "rb"))) return 0;
	fseek(fp, 0, SEEK_END); sz = ftell(fp); fseek(fp, 0, SEEK_SET);
	if (sz < 128 || !(b = (unsigned char *)malloc((size_t)sz))) { fclose(fp); return 0; }
	if (fread(b, 1, (size_t)sz, fp) != (size_t)sz) { fclose(fp); free(b); return 0; }
	fclose(fp);
	if (dw(b, 0) != 0x20534444u || dw(b, 4) != 124) { free(b); return 0; } /* ("DDS ", sizeof DDS_HEADER) */
	h = dw(b, 12); w = dw(b, 16);
	pff = dw(b, 80); fourcc = dw(b, 84); bits = dw(b, 88);
	rm = dw(b, 92); gm = dw(b, 96); bm = dw(b, 100); am = dw(b, 104);
	if (!w || !h || w > 16384 || h > 16384 || (w & 3) || (h & 3) || y1 > (int)h) { free(b); return 0; } /* (whole 4x4 blocks: the band below is cut in them) */
	by0 = (unsigned)(y0 < 0 ? 0 : y0) & ~3u;
	by1 = ((unsigned)y1 + 3u) & ~3u;
	if (by1 > h) by1 = h;
	bh = by1 - by0; bw = w;
	if ((pff & 4) ? (size_t)sz < 128 + (size_t)(w / 4) * (h / 4) * 8 : (size_t)sz < 128 + (size_t)w * h * 4) { free(b); return 0; } /* (a truncated sheet) */
	if (!(f->px = (unsigned *)malloc((size_t)bw * bh * 4))) { free(b); return 0; }
	f->w = (int)bw; f->y0 = (int)by0; f->y1 = (int)by1;
	{
		unsigned char px[64];
		for (y = 0; y < bh; y += 4) for (x = 0; x < bw; x += 4) {
			unsigned k;
			if (pff & 4) { /* (DXT1: 8 bytes a block; the sheets, and the only compressed format the fonts use) */
				const unsigned char *s = b + 128 + ((size_t)((by0 + y) / 4) * (bw / 4) + x / 4) * 8;
				if (fourcc != 0x31545844u) { free(b); free(f->px); f->px = 0; return 0; } /* ("DXT1") */
				dxt1_block(s, px);
			} else if ((pff & 0x40) && bits == 32) { /* (an un-compressed sheet: A8R8G8B8 / X8R8G8B8) */
				for (k = 0; k < 16; k++) {
					const unsigned char *s = b + 128 + ((size_t)(by0 + y + k / 4) * bw + x + k % 4) * 4;
					mask_px(s, rm, gm, bm, am, px + 4 * k);
				}
			} else { free(b); free(f->px); f->px = 0; return 0; }
			for (k = 0; k < 16; k++) {
				unsigned cov = px[4 * k + 3] ? (px[4 * k] > px[4 * k + 1] ? px[4 * k] : px[4 * k + 1]) : 0;
				unsigned cov2 = px[4 * k + 2] > cov ? px[4 * k + 2] : cov;
				f->px[(size_t)(y + k / 4) * bw + x + k % 4] = 0x00ffffffu | (unsigned)cov2 << 24;
			}
		}
	}
	free(b);
	f->ok = 1;
	return 1;
}
/* ---- the built-in face: Noto Sans's outlines (xrc_theme_glyphs.h) rasterized into a sheet laid out as the HD pack's --
 * 4x the design size, the glyphs side by side on one baseline, white with the coverage in alpha -- so the text below
 * draws both alike. Exact area coverage (each edge adds its signed area to the pixels it crosses; a row's running sum
 * is the ink), the curves cut into short lines. ---- */
static TGlyph fb18[94], fb28[94];
static short fb18_lx[94], fb28_lx[94];
static void ras_add(float *row, int aw, int x, float v) {
	if (x < 0) x = 0;
	if (x > aw - 1) x = aw - 1;
	row[x] += v;
}
static void ras_line(float *acc, int aw, int ah, float x0, float y0, float x1, float y1) {
	float dir = 1.0f, dxdy, x;
	int y, ye;
	if (y0 == y1) return;
	if (y0 > y1) { float t = x0; x0 = x1; x1 = t; t = y0; y0 = y1; y1 = t; dir = -1.0f; }
	dxdy = (x1 - x0) / (y1 - y0);
	x = x0;
	if (y0 < 0) { x -= y0 * dxdy; y0 = 0; }
	if (y1 > (float)ah) y1 = (float)ah;
	if (y0 >= y1) return;
	ye = (int)ceilf(y1);
	for (y = (int)y0; y < ye; y++) {
		float *row = acc + (size_t)y * aw;
		float ya = (float)y > y0 ? (float)y : y0, yb = (float)(y + 1) < y1 ? (float)(y + 1) : y1, dy = yb - ya;
		float xn = x + dxdy * dy, d = dy * dir, xa = x < xn ? x : xn, xb = x < xn ? xn : x;
		float xaf = floorf(xa), xbc = ceilf(xb);
		int ia = (int)xaf, ib = (int)xbc;
		if (ib <= ia + 1) {
			float xm = 0.5f * (x + xn) - xaf;
			ras_add(row, aw, ia, d - d * xm); ras_add(row, aw, ia + 1, d * xm);
		} else {
			float s = 1.0f / (xb - xa), f0 = xa - xaf, a0 = 0.5f * s * (1.0f - f0) * (1.0f - f0), f1 = xb - xbc + 1.0f, am = 0.5f * s * f1 * f1;
			ras_add(row, aw, ia, d * a0);
			if (ib == ia + 2) ras_add(row, aw, ia + 1, d * (1.0f - a0 - am));
			else {
				float a1 = s * (1.5f - f0);
				int xi;
				ras_add(row, aw, ia + 1, d * (a1 - a0));
				for (xi = ia + 2; xi < ib - 1; xi++) ras_add(row, aw, xi, d * s);
				ras_add(row, aw, ib - 1, d * (1.0f - (a1 + (float)(ib - ia - 3) * s) - am));
			}
			ras_add(row, aw, ib, d * am);
		}
		x = xn;
	}
}
static void ras_quad(float *acc, int aw, int ah, float x0, float y0, float cx, float cy, float x1, float y1) {
	float dx = x0 - 2.0f * cx + x1, dy = y0 - 2.0f * cy + y1, dev = sqrtf(dx * dx + dy * dy) * 0.25f, px = x0, py = y0;
	int n = 1 + (int)sqrtf(dev * 6.0f), k;
	if (n > 24) n = 24;
	for (k = 1; k <= n; k++) {
		float t = (float)k / (float)n, u = 1.0f - t;
		float qx = u * u * x0 + 2.0f * u * t * cx + t * t * x1, qy = u * u * y0 + 2.0f * u * t * cy + t * t * y1;
		ras_line(acc, aw, ah, px, py, qx, qy);
		px = qx; py = qy;
	}
}
/* glyph c's outline into acc (aw x ah): font units scaled by sc, x shifted by ox, the baseline at row by */
static void ras_glyph(float *acc, int aw, int ah, int c, float sc, float ox, float by) {
	const short *o = tf_ol + tf_at[c];
	int nc = *o++, k;
	for (k = 0; k < nc; k++) {
		int np = *o++, i, start = -1, have_c = 0;
		const short *pt = o;
		float sx, sy, cx = 0, cy = 0, lx, ly;
		o += 2 * np;
		if (np < 2) continue;
		for (i = 0; i < np; i++) if (pt[2 * i] & 1) { start = i; break; }
		if (start < 0) { /* (all off-curve: start between the first two) */
			sx = ((float)(pt[0] >> 1) + (float)(pt[2] >> 1)) * 0.5f; sy = ((float)pt[1] + (float)pt[3]) * 0.5f;
			start = 0; cx = (float)(pt[0] >> 1); cy = (float)pt[1]; /* (never: Noto's contours all have on-curve points) */
		} else { sx = (float)(pt[2 * start] >> 1); sy = (float)pt[2 * start + 1]; }
		lx = sx; ly = sy;
		for (i = 1; i <= np; i++) {
			int j = (start + i) % np, on = pt[2 * j] & 1;
			float x = (float)(pt[2 * j] >> 1), y = (float)pt[2 * j + 1];
			if (on) {
				if (have_c) ras_quad(acc, aw, ah, ox + lx * sc, by - ly * sc, ox + cx * sc, by - cy * sc, ox + x * sc, by - y * sc);
				else ras_line(acc, aw, ah, ox + lx * sc, by - ly * sc, ox + x * sc, by - y * sc);
				lx = x; ly = y; have_c = 0;
			} else {
				if (have_c) { /* (two off-curve points: the on-curve one between them implied) */
					float mx = (cx + x) * 0.5f, my = (cy + y) * 0.5f;
					ras_quad(acc, aw, ah, ox + lx * sc, by - ly * sc, ox + cx * sc, by - cy * sc, ox + mx * sc, by - my * sc);
					lx = mx; ly = my;
				}
				cx = x; cy = y; have_c = 1;
			}
		}
		if (have_c) ras_quad(acc, aw, ah, ox + lx * sc, by - ly * sc, ox + cx * sc, by - cy * sc, ox + sx * sc, by - sy * sc);
	}
}
/* the sheet: capH, the capitals' height in atlas pixels (the HD sheets': 55 for wfnt18, 84 for wfnt28 -- the same size
 * on the page); bold, ink added a side in atlas pixels (a little weight: the game's faces are heavier than a Regular) */
static int font_build(TFont *f, TGlyph *gt, short *lx, float capH, float bold) {
	float sc = capH / 714.0f; /* (Noto Sans: the capitals are 714 units) */
	int c, xmin[94], top = 0, bot = 0, x = 4, pad = 2 + (int)ceilf(bold), bh, bw, awmax = 0, kd[48][2], nk = 0;
	float *acc, kw[48];
	f->ok = 0; f->px = 0;
	for (c = 0; c < 94; c++) { /* (the boxes: of the points -- the curves stay inside them) */
		const short *o = tf_ol + tf_at[c];
		int nc = *o++, k, i, a = 32767, b = -32767, d = 32767, e = -32767, x1, y0, y1;
		for (k = 0; k < nc; k++) {
			int np = *o++;
			for (i = 0; i < np; i++, o += 2) {
				int px_ = o[0] >> 1, py_ = o[1];
				if (px_ < a) a = px_;
				if (px_ > b) b = px_;
				if (py_ < d) d = py_;
				if (py_ > e) e = py_;
			}
		}
		if (a > b) a = b = d = e = 0;
		xmin[c] = (int)floorf((float)a * sc) - pad; x1 = (int)ceilf((float)b * sc) + pad;
		y0 = (int)floorf((float)d * sc) - pad; y1 = (int)ceilf((float)e * sc) + pad;
		if (y1 > top) top = y1;
		if (y0 < bot) bot = y0;
		gt[c].x = (unsigned short)x; gt[c].w = (short)(x1 - xmin[c]); lx[c] = (short)xmin[c];
		gt[c].adv = (short)((float)tf_adv[c] * sc + bold + 0.5f);
		if (gt[c].w + 2 > awmax) awmax = gt[c].w + 2;
		x += gt[c].w + 4;
	}
	bw = x; bh = top - bot;
	if (bw > 65535 || bh < 1) return 0;
	f->px = (unsigned *)calloc((size_t)bw * bh, 4);
	acc = (float *)malloc((size_t)awmax * bh * sizeof(float));
	if (!f->px || !acc) { free(f->px); f->px = 0; free(acc); return 0; }
	f->w = bw; f->y0 = 0; f->y1 = bh; f->base = top;
	{ /* (the weight's kernel: the neighbours within bold + 0.5 pixels, the outermost ones partly) */
		int r = (int)ceilf(bold), di, dj;
		for (dj = -r; dj <= r; dj++) for (di = -r; di <= r; di++) {
			float dd = sqrtf((float)(di * di + dj * dj));
			if ((!di && !dj) || dd > bold + 0.5f || nk >= 48) continue;
			kd[nk][0] = di; kd[nk][1] = dj; kw[nk] = bold + 0.5f - dd > 1.0f ? 1.0f : bold + 0.5f - dd; nk++;
		}
	}
	for (c = 0; c < 94; c++) {
		int gw = gt[c].w, aw = gw + 2, i, j;
		memset(acc, 0, (size_t)aw * bh * sizeof(float));
		ras_glyph(acc, aw, bh, c, sc, (float)-xmin[c], (float)top);
		for (j = 0; j < bh; j++) {
			float s = 0, *row = acc + (size_t)j * aw;
			for (i = 0; i < aw; i++) { s += row[i]; row[i] = fabsf(s) > 1.0f ? 1.0f : fabsf(s); }
		}
		for (j = 0; j < bh; j++) for (i = 0; i < gw; i++) {
			float v = acc[(size_t)j * aw + i];
			int q;
			for (q = 0; q < nk; q++) { /* (heavier: the most ink within `bold` pixels, nearer ones counting fuller) */
				int ii = i + kd[q][0], jj = j + kd[q][1];
				float u;
				if (ii < 0 || jj < 0 || ii >= gw || jj >= bh) continue;
				u = acc[(size_t)jj * aw + ii] * kw[q];
				if (u > v) v = u;
			}
			if (v > 0.002f) f->px[(size_t)j * bw + gt[c].x + i] = 0x00ffffffu | (unsigned)(v * 255.0f + 0.5f) << 24;
		}
		gt[c].oy = (short)top; gt[c].h = (short)bh; /* (each rectangle the band's height: from its top) */
	}
	free(acc);
	f->g = gt; f->lx = lx;
	f->ok = 1;
	return 1;
}
/* ---- pixels ---- */
static void blend(unsigned *px, int w, int h, int x, int y, unsigned r, unsigned g, unsigned b, unsigned a) {
	unsigned *d, v;
	if (x < 0 || y < 0 || x >= w || y >= h || !a) return;
	if (a > 255) a = 255;
	d = &px[(size_t)y * w + x];
	if (a == 255) { *d = (r & 255) | (g & 255) << 8 | (b & 255) << 16 | 0xff000000u; return; }
	v = *d;
	{
		unsigned dr = v & 255, dg = v >> 8 & 255, db = v >> 16 & 255, da = v >> 24;
		unsigned ia = 255 - a;
		dr = (r * a + dr * ia + 127) / 255; dg = (g * a + dg * ia + 127) / 255; db = (b * a + db * ia + 127) / 255; da = a + (da * ia + 127) / 255;
		*d = (dr & 255) | (dg & 255) << 8 | (db & 255) << 16 | (da > 255 ? 255u : da) << 24;
	}
}

/* ---- text ---- */
static const TGlyph *glyph_of(const TFont *f, int c) {
	if (c == ' ') return 0;
	if (c < '!' || c > '~') return 0;
	return &f->g[c - '!'];
}
/* the ink of a glyph rectangle averaged over a screen pixel: the sheet's 4x pixels boxed down (the HD sheets are an
 * exact 4x of the screen's font, so at 720p a pixel is a 4x4 box) */
static unsigned cov_at(const TFont *f, float sx, float sy, float sw, float sh) {
	int x0 = (int)sx, y0 = (int)sy, x1 = (int)(sx + sw + 0.999f), y1 = (int)(sy + sh + 0.999f), x, y;
	unsigned sum = 0, n = 0;
	if (x1 <= x0) x1 = x0 + 1;
	if (y1 <= y0) y1 = y0 + 1;
	for (y = y0; y < y1; y++) for (x = x0; x < x1; x++) {
		int xx = x, yy = y;
		if (xx < 0) xx = 0;
		if (yy < 0) yy = 0;
		if (xx >= f->w) xx = f->w - 1;
		if (yy >= f->y1 - f->y0) yy = f->y1 - f->y0 - 1;
		sum += f->px[(size_t)yy * f->w + xx] >> 24;
		n++;
	}
	return n ? sum / n : 0;
}
/* a line of text in a sheet: x, the baseline y (design pixels), scale s (screen px a design px), color; a hard shadow
 * one design pixel below (the game's) unless shadow is 0 */
static void text(const TFont *f, unsigned *px, int w, int h, float x, float ybase, float s, const char *str, unsigned r, unsigned g, unsigned b, int shadow) {
	float pen = x;
	for (; *str; str++) {
		const TGlyph *gl = glyph_of(f, (unsigned char)*str);
		if (!gl) { if (*str == ' ') pen += 5.5f * s; continue; }
		{
			float gw = gl->w * s / 4.0f, gh = gl->h * s / 4.0f;
			float dy = ybase - gl->oy * s / 4.0f;
			int X = (int)(pen + (f->lx ? f->lx[gl - f->g] : 0) * s / 4.0f + 0.5f), Y = (int)(dy + 0.5f);
			int gw2 = (int)(gw + 0.5f), gh2 = (int)(gh + 0.5f), i, j;
			if (gw2 < 1) gw2 = 1;
			if (gh2 < 1) gh2 = 1;
			for (j = 0; j < gh2; j++) for (i = 0; i < gw2; i++) {
				unsigned cov = cov_at(f, gl->x + i * 4.0f / s, (float)(f->base - gl->oy - f->y0) + j * 4.0f / s, 4.0f / s, 4.0f / s);
				if (!cov) continue;
				if (shadow) blend(px, w, h, X + i + (int)(0.5f * s + 0.5f), Y + j + (int)(1.0f * s + 0.5f), 0, 0, 0, cov * 200 / 255);
				blend(px, w, h, X + i, Y + j, r, g, b, cov);
			}
			pen += gl->adv * s / 4.0f * f->track;
		}
	}
}
static float text_w(const TFont *f, float s, const char *str) {
	float w = 0;
	for (; *str; str++) {
		const TGlyph *gl = glyph_of(f, (unsigned char)*str);
		w += gl ? gl->adv * s / 4.0f * f->track : 5.5f * s;
	}
	return w;
}
/* ---- the icons: a rounded tile in its section's colour, a white glyph inside (a 2x2 sample a pixel: sharp at 4K) ---- */

/* ---- the game's own pictures: the clockwork disc, the button glyphs, the pointing hand (from the HD pack, decoded
 * from the player's install like the font sheets, never shipped; each one optional -- a drawn one stands in) ---- */
typedef struct { unsigned *px; int w, h; } Tex;
static Tex t_clock, t_btn, t_hand;
static void dxt5_block(const unsigned char *s, unsigned char *out) {
	unsigned a[8], k;
	unsigned long long ab = 0;
	unsigned short c0 = w16(s + 8), c1 = w16(s + 10);
	unsigned v = dw(s, 12);
	unsigned char r[4], g[4], b[4];
	a[0] = s[0]; a[1] = s[1];
	if (a[0] > a[1]) for (k = 1; k < 7; k++) a[k + 1] = ((7 - k) * a[0] + k * a[1]) / 7;
	else { for (k = 1; k < 5; k++) a[k + 1] = ((5 - k) * a[0] + k * a[1]) / 5; a[6] = 0; a[7] = 255; }
	for (k = 0; k < 6; k++) ab |= (unsigned long long)s[2 + k] << (8 * k);
	rgb565(c0, &r[0], &g[0], &b[0]); rgb565(c1, &r[1], &g[1], &b[1]);
	r[2] = (unsigned char)((2 * r[0] + r[1]) / 3); g[2] = (unsigned char)((2 * g[0] + g[1]) / 3); b[2] = (unsigned char)((2 * b[0] + b[1]) / 3);
	r[3] = (unsigned char)((r[0] + 2 * r[1]) / 3); g[3] = (unsigned char)((g[0] + 2 * g[1]) / 3); b[3] = (unsigned char)((b[0] + 2 * b[1]) / 3);
	for (k = 0; k < 16; k++) {
		unsigned i = (v >> (2 * k)) & 3;
		out[4 * k] = r[i]; out[4 * k + 1] = g[i]; out[4 * k + 2] = b[i]; out[4 * k + 3] = (unsigned char)a[(ab >> (3 * k)) & 7];
	}
}
static void tex_free(Tex *t) { free(t->px); t->px = 0; t->w = t->h = 0; }
/* a whole DDS (DXT1, DXT5 or 32-bit) as straight-alpha RGBA */
static int tex_load(const char *path, Tex *t) {
	FILE *fp;
	long sz;
	unsigned char *b;
	unsigned w, h, pff, fourcc, bits, x, y, k;
	t->px = 0; t->w = t->h = 0;
	if (!(fp = fopen(path, "rb"))) return 0;
	fseek(fp, 0, SEEK_END); sz = ftell(fp); fseek(fp, 0, SEEK_SET);
	if (sz < 128 || !(b = (unsigned char *)malloc((size_t)sz))) { fclose(fp); return 0; }
	if (fread(b, 1, (size_t)sz, fp) != (size_t)sz) { fclose(fp); free(b); return 0; }
	fclose(fp);
	h = dw(b, 12); w = dw(b, 16); pff = dw(b, 80); fourcc = dw(b, 84); bits = dw(b, 88);
	if (dw(b, 0) != 0x20534444u || !w || !h || w > 4096 || h > 4096 || (w & 3) || (h & 3)) { free(b); return 0; }
	if (!(t->px = (unsigned *)malloc((size_t)w * h * 4))) { free(b); return 0; }
	if ((pff & 4) && (fourcc == 0x31545844u || fourcc == 0x35545844u)) {
		size_t bs = fourcc == 0x31545844u ? 8 : 16;
		if ((size_t)sz < 128 + (size_t)(w / 4) * (h / 4) * bs) { free(b); tex_free(t); return 0; }
		for (y = 0; y < h; y += 4) for (x = 0; x < w; x += 4) {
			unsigned char blk[64];
			const unsigned char *s = b + 128 + ((size_t)(y / 4) * (w / 4) + x / 4) * bs;
			if (bs == 8) dxt1_block(s, blk); else dxt5_block(s, blk);
			for (k = 0; k < 16; k++) t->px[(size_t)(y + k / 4) * w + x + k % 4] = (unsigned)blk[4 * k] | (unsigned)blk[4 * k + 1] << 8 | (unsigned)blk[4 * k + 2] << 16 | (unsigned)blk[4 * k + 3] << 24;
		}
	} else if ((pff & 0x40) && bits == 32 && (size_t)sz >= 128 + (size_t)w * h * 4) {
		unsigned rm = dw(b, 92), gm = dw(b, 96), bm = dw(b, 100), am = dw(b, 104);
		for (k = 0; k < w * h; k++) {
			unsigned char o[4];
			mask_px(b + 128 + (size_t)k * 4, rm, gm, bm, am, o);
			t->px[k] = (unsigned)o[0] | (unsigned)o[1] << 8 | (unsigned)o[2] << 16 | (unsigned)o[3] << 24;
		}
	} else { free(b); tex_free(t); return 0; }
	free(b);
	t->w = (int)w; t->h = (int)h;
	return 1;
}
/* the pointing hand: the sheet's two halves (the fist at 0..122, the fingertip at 144..256) joined, 234 x 128 -- the
 * game draws them as one hand */
static int hand_from_sheet(Tex *sheet, Tex *hand) {
	int x, y;
	hand->px = 0;
	if (!sheet->px || sheet->w != 256 || sheet->h != 256 || !(hand->px = (unsigned *)malloc(234 * 128 * 4))) return 0;
	for (y = 0; y < 128; y++) for (x = 0; x < 234; x++) hand->px[y * 234 + x] = sheet->px[y * 256 + (x < 122 ? x : x + 22)];
	hand->w = 234; hand->h = 128;
	return 1;
}
/* a texel as premultiplied floats, the source rectangle's edge clamped (a sheet's neighbours never bleed in) */
static void texel(const Tex *t, int sx, int sy, int sw, int sh, int x, int y, float *o) {
	unsigned v;
	float a;
	if (x < sx) x = sx;
	if (y < sy) y = sy;
	if (x > sx + sw - 1) x = sx + sw - 1;
	if (y > sy + sh - 1) y = sy + sh - 1;
	v = t->px[(size_t)y * t->w + x];
	a = (float)(v >> 24) / 255.0f;
	o[0] = (float)(v & 255) * a; o[1] = (float)(v >> 8 & 255) * a; o[2] = (float)(v >> 16 & 255) * a; o[3] = a;
}
/* the rectangle (sx, sy, sw, sh) of a picture into the device rectangle dx, dy, dwid x dhei: smoothed when it is made
 * smaller, interpolated when larger; tint: 0xffffffff keeps its colours, else the picture's brightness painted in that
 * colour; alpha scales it */
static void tex_blit(unsigned *px, int w, int h, const Tex *t, int sx, int sy, int sw, int sh, float dx, float dy, float dwid, float dhei, unsigned tint, float alpha) {
	int x0 = (int)floorf(dx), x1 = (int)ceilf(dx + dwid), y0 = (int)floorf(dy), y1 = (int)ceilf(dy + dhei), ix, iy;
	float fw = (float)sw / dwid, fh = (float)sh / dhei;
	if (!t->px || dwid < 1 || dhei < 1 || sx < 0 || sy < 0 || sw < 1 || sh < 1 || sx + sw > t->w || sy + sh > t->h) return;
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > w) x1 = w;
	if (y1 > h) y1 = h;
	for (iy = y0; iy < y1; iy++) for (ix = x0; ix < x1; ix++) {
		float u = ((float)ix + 0.5f - dx) * fw + (float)sx, v = ((float)iy + 0.5f - dy) * fh + (float)sy, acc[4] = {0, 0, 0, 0}, q[4], r, g, b, a;
		int k;
		if (u < (float)sx - 0.5f || v < (float)sy - 0.5f || u > (float)(sx + sw) + 0.5f || v > (float)(sy + sh) + 0.5f) continue;
		if (fw <= 1.0f && fh <= 1.0f) {
			int iu = (int)floorf(u - 0.5f), iv = (int)floorf(v - 0.5f);
			float fu = u - 0.5f - (float)iu, fv = v - 0.5f - (float)iv;
			for (k = 0; k < 4; k++) {
				float wgt = (k & 1 ? fu : 1 - fu) * (k & 2 ? fv : 1 - fv);
				int j;
				texel(t, sx, sy, sw, sh, iu + (k & 1), iv + (k >> 1), q);
				for (j = 0; j < 4; j++) acc[j] += q[j] * wgt;
			}
		} else {
			int ua = (int)floorf(u - fw * 0.5f + 0.5f), ub = (int)floorf(u + fw * 0.5f + 0.5f), va = (int)floorf(v - fh * 0.5f + 0.5f), vb = (int)floorf(v + fh * 0.5f + 0.5f), xx, yy, n = 0, j;
			if (ub <= ua) ub = ua + 1;
			if (vb <= va) vb = va + 1;
			for (yy = va; yy < vb; yy++) for (xx = ua; xx < ub; xx++) { texel(t, sx, sy, sw, sh, xx, yy, q); for (j = 0; j < 4; j++) acc[j] += q[j]; n++; }
			for (j = 0; j < 4; j++) acc[j] /= (float)n;
		}
		a = acc[3];
		if (a < 0.004f) continue;
		r = acc[0] / a; g = acc[1] / a; b = acc[2] / a;
		if (tint != 0xffffffffu) { float l = (r + g + b) / (3.0f * 255.0f); r = (float)(tint & 255) * l; g = (float)(tint >> 8 & 255) * l; b = (float)(tint >> 16 & 255) * l; }
		blend(px, w, h, ix, iy, (unsigned)(r > 255 ? 255 : r), (unsigned)(g > 255 ? 255 : g), (unsigned)(b > 255 ? 255 : b), (unsigned)(a * alpha * 255.0f + 0.5f));
	}
}
static const unsigned char sec_rgb[7][3] = {
	{62, 139, 255}, {166, 107, 255}, {47, 191, 143}, {233, 162, 59}, {34, 184, 216}, {232, 84, 84}, {154, 160, 168}
};
#define NIC 32
static const unsigned char ic_sec[NIC] = {0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 4, 4, 4, 4, 4, 5, 5, 5, 5, 5, 6, 6, 2, 2};
static unsigned gly_c[3] = {245, 245, 245}; /* (the glyph ink: white on a tile, a section's colour without) */
static int ic_tile = 1;
static void ipx(unsigned *px, int w, int h, int x, int y, unsigned r, unsigned g, unsigned b, unsigned a) {
	if (a) blend(px, w, h, x, y, r, g, b, a);
}
static float rr_sd(float x, float y, float cx, float cy, float hw, float hh, float r) {
	float dx = fabsf(x - cx) - (hw - r), dy = fabsf(y - cy) - (hh - r);
	float ax = dx > 0 ? dx : 0, ay = dy > 0 ? dy : 0, m = dx > dy ? dx : dy;
	return sqrtf(ax * ax + ay * ay) + (m < 0 ? m : 0) - r;
}
static float segd(float x, float y, float x0, float y0, float x1, float y1) {
	float dx = x1 - x0, dy = y1 - y0, l2 = dx * dx + dy * dy, t = l2 > 0 ? ((x - x0) * dx + (y - y0) * dy) / l2 : 0;
	float qx, qy;
	if (t < 0) t = 0;
	if (t > 1) t = 1;
	qx = x0 + t * dx - x; qy = y0 + t * dy - y;
	return sqrtf(qx * qx + qy * qy);
}
static void g_rect(unsigned *px, int w, int h, float cx, float cy, float sz, float x, float y, float rw, float rh) {
	float x0 = cx + (x - rw * 0.5f) * sz, x1 = cx + (x + rw * 0.5f) * sz, y0 = cy + (y - rh * 0.5f) * sz, y1 = cy + (y + rh * 0.5f) * sz;
	int X0 = (int)floorf(x0), X1 = (int)ceilf(x1), Y0 = (int)floorf(y0), Y1 = (int)ceilf(y1), ix, iy, sy, sx;
	for (iy = Y0; iy < Y1; iy++) for (ix = X0; ix < X1; ix++) {
		int c = 0;
		for (sy = 0; sy < 2; sy++) for (sx = 0; sx < 2; sx++) { float px_ = ix + 0.25f + 0.5f * sx, py_ = iy + 0.25f + 0.5f * sy; if (px_ >= x0 && px_ <= x1 && py_ >= y0 && py_ <= y1) c++; }
		if (c) ipx(px, w, h, ix, iy, gly_c[0], gly_c[1], gly_c[2], (unsigned)(c * 235 / 4));
	}
}
static void g_circle(unsigned *px, int w, int h, float cx, float cy, float sz, float x, float y, float r) {
	float Cx = cx + x * sz, Cy = cy + y * sz, R = r * sz;
	int X0 = (int)floorf(Cx - R), X1 = (int)ceilf(Cx + R), Y0 = (int)floorf(Cy - R), Y1 = (int)ceilf(Cy + R), ix, iy, sy, sx;
	for (iy = Y0; iy < Y1; iy++) for (ix = X0; ix < X1; ix++) {
		int c = 0;
		for (sy = 0; sy < 2; sy++) for (sx = 0; sx < 2; sx++) { float dx = ix + 0.25f + 0.5f * sx - Cx, dy = iy + 0.25f + 0.5f * sy - Cy; if (dx * dx + dy * dy <= R * R) c++; }
		if (c) ipx(px, w, h, ix, iy, gly_c[0], gly_c[1], gly_c[2], (unsigned)(c * 235 / 4));
	}
}
static void g_ring(unsigned *px, int w, int h, float cx, float cy, float sz, float x, float y, float r, float th) {
	float Cx = cx + x * sz, Cy = cy + y * sz, R = r * sz, T = th * sz * 0.5f;
	int X0 = (int)floorf(Cx - R - T), X1 = (int)ceilf(Cx + R + T), Y0 = (int)floorf(Cy - R - T), Y1 = (int)ceilf(Cy + R + T), ix, iy, sy, sx;
	for (iy = Y0; iy < Y1; iy++) for (ix = X0; ix < X1; ix++) {
		int c = 0;
		for (sy = 0; sy < 2; sy++) for (sx = 0; sx < 2; sx++) { float dx = ix + 0.25f + 0.5f * sx - Cx, dy = iy + 0.25f + 0.5f * sy - Cy; float d = sqrtf(dx * dx + dy * dy); if (d >= R - T && d <= R + T) c++; }
		if (c) ipx(px, w, h, ix, iy, gly_c[0], gly_c[1], gly_c[2], (unsigned)(c * 235 / 4));
	}
}
static void g_line(unsigned *px, int w, int h, float cx, float cy, float sz, float x0, float y0, float x1, float y1, float th) {
	float X0 = cx + x0 * sz, Y0 = cy + y0 * sz, X1 = cx + x1 * sz, Y1 = cy + y1 * sz, T = th * sz * 0.5f;
	int bx0 = (int)floorf((X0 < X1 ? X0 : X1) - T - 1), bx1 = (int)ceilf((X0 > X1 ? X0 : X1) + T + 1);
	int by0 = (int)floorf((Y0 < Y1 ? Y0 : Y1) - T - 1), by1 = (int)ceilf((Y0 > Y1 ? Y0 : Y1) + T + 1), ix, iy, sy, sx;
	for (iy = by0; iy < by1; iy++) for (ix = bx0; ix < bx1; ix++) {
		int c = 0;
		for (sy = 0; sy < 2; sy++) for (sx = 0; sx < 2; sx++) if (segd(ix + 0.25f + 0.5f * sx, iy + 0.25f + 0.5f * sy, X0, Y0, X1, Y1) <= T) c++;
		if (c) ipx(px, w, h, ix, iy, gly_c[0], gly_c[1], gly_c[2], (unsigned)(c * 235 / 4));
	}
}
static void g_poly(unsigned *px, int w, int h, float cx, float cy, float sz, const float *p, int n) {
	float minx = p[0], maxx = p[0], miny = p[1], maxy = p[1];
	int k, X0, X1, Y0, Y1, ix, iy, sy, sx;
	for (k = 1; k < n; k++) { if (p[2 * k] < minx) minx = p[2 * k]; if (p[2 * k] > maxx) maxx = p[2 * k]; if (p[2 * k + 1] < miny) miny = p[2 * k + 1]; if (p[2 * k + 1] > maxy) maxy = p[2 * k + 1]; }
	X0 = (int)floorf(cx + minx * sz); X1 = (int)ceilf(cx + maxx * sz); Y0 = (int)floorf(cy + miny * sz); Y1 = (int)ceilf(cy + maxy * sz);
	for (iy = Y0; iy < Y1; iy++) for (ix = X0; ix < X1; ix++) {
		int c = 0;
		for (sy = 0; sy < 2; sy++) for (sx = 0; sx < 2; sx++) {
			float qx = ix + 0.25f + 0.5f * sx, qy = iy + 0.25f + 0.5f * sy, nx = cx + p[0] * sz, ny = cy + p[1] * sz;
			int in = 0, j;
			for (j = 0, k = n - 1; j < n; k = j++) {
				float ax = cx + p[2 * k] * sz, ay = cy + p[2 * k + 1] * sz, bx = cx + p[2 * j] * sz, by = cy + p[2 * j + 1] * sz;
				if (((ay > qy) != (by > qy)) && (qx < (bx - ax) * (qy - ay) / (by - ay) + ax)) in = !in;
			}
			(void)nx; (void)ny;
			c += in;
		}
		if (c) ipx(px, w, h, ix, iy, gly_c[0], gly_c[1], gly_c[2], (unsigned)(c * 235 / 4));
	}
}
static void g_earc(unsigned *px, int w, int h, float cx, float cy, float sz, float rx, float ry, float a0, float a1, float th) {
	int k;
	for (k = 0; k < 14; k++) {
		float t0 = a0 + (a1 - a0) * (float)k / 14.0f, t1 = a0 + (a1 - a0) * (float)(k + 1) / 14.0f;
		g_line(px, w, h, cx, cy, sz, cosf(t0) * rx, sinf(t0) * ry, cosf(t1) * rx, sinf(t1) * ry, th);
	}
}
static void g_arc(unsigned *px, int w, int h, float cx, float cy, float sz, float r, float a0, float a1, float th) {
	g_earc(px, w, h, cx, cy, sz, r, r, a0, a1, th);
}
static void g_rrect_ring(unsigned *px, int w, int h, float cx, float cy, float sz, float x, float y, float rw, float rh, float r, float th) {
	float Cx = cx + x * sz, Cy = cy + y * sz, hw = rw * sz * 0.5f, hh = rh * sz * 0.5f, R = r * sz, T = th * sz * 0.5f;
	int X0 = (int)floorf(Cx - hw - 1), X1 = (int)ceilf(Cx + hw + 1), Y0 = (int)floorf(Cy - hh - 1), Y1 = (int)ceilf(Cy + hh + 1), ix, iy, sy, sx;
	for (iy = Y0; iy < Y1; iy++) for (ix = X0; ix < X1; ix++) {
		int c = 0;
		for (sy = 0; sy < 2; sy++) for (sx = 0; sx < 2; sx++) { float sd = rr_sd(ix + 0.25f + 0.5f * sx, iy + 0.25f + 0.5f * sy, Cx, Cy, hw, hh, R); if (sd >= -T && sd <= T) c++; }
		if (c) ipx(px, w, h, ix, iy, gly_c[0], gly_c[1], gly_c[2], (unsigned)(c * 235 / 4));
	}
}
static void g_half(unsigned *px, int w, int h, float cx, float cy, float sz, float r, int left) {
	float Cx = cx, Cy = cy, R = r * sz;
	int X0 = (int)floorf(Cx - R), X1 = (int)ceilf(Cx + R), Y0 = (int)floorf(Cy - R), Y1 = (int)ceilf(Cy + R), ix, iy, sy, sx;
	for (iy = Y0; iy < Y1; iy++) for (ix = X0; ix < X1; ix++) {
		int c = 0;
		for (sy = 0; sy < 2; sy++) for (sx = 0; sx < 2; sx++) { float dx = ix + 0.25f + 0.5f * sx - Cx, dy = iy + 0.25f + 0.5f * sy - Cy; if (dx * dx + dy * dy <= R * R && (left ? dx <= 0 : dx >= 0)) c++; }
		if (c) ipx(px, w, h, ix, iy, gly_c[0], gly_c[1], gly_c[2], (unsigned)(c * 235 / 4));
	}
}
static void icon_draw(unsigned *px, int w, int h, float cx, float cy, float sz, int ic) {
	static const float bolt[] = {0.04f, -0.34f, -0.22f, 0.06f, -0.03f, 0.06f, -0.07f, 0.34f, 0.22f, -0.08f, 0.03f, -0.08f};
	static const float shield[] = {-0.25f, -0.26f, 0.25f, -0.26f, 0.25f, 0.0f, 0.0f, 0.3f, -0.25f, 0.0f};
	static const float star[] = {0.0f, -0.32f, 0.09f, -0.1f, 0.3f, -0.08f, 0.14f, 0.06f, 0.19f, 0.29f, 0.0f, 0.15f, -0.19f, 0.29f, -0.14f, 0.06f, -0.3f, -0.08f, -0.09f, -0.1f};
	static const float cone[] = {-0.1f, -0.09f, -0.3f, -0.24f, -0.3f, 0.24f, -0.1f, 0.09f};
	static const float drop[] = {0.0f, -0.32f, -0.18f, 0.06f, -0.14f, 0.2f, 0.0f, 0.28f, 0.14f, 0.2f, 0.18f, 0.06f};
	int sec = ic_sec[ic < 0 || ic >= NIC ? 0 : ic];
	unsigned r = sec_rgb[sec][0], g = sec_rgb[sec][1], b = sec_rgb[sec][2];
	float hw = sz * 0.5f, rad = sz * 0.28f;
	int X0 = (int)floorf(cx - hw), X1 = (int)ceilf(cx + hw), Y0 = (int)floorf(cy - hw), Y1 = (int)ceilf(cy + hw), ix, iy, sy, sx;
	if (ic_tile) for (iy = Y0; iy < Y1; iy++) for (ix = X0; ix < X1; ix++) { /* the tile: a vertical light-to-dark gradient */
		int c = 0;
		for (sy = 0; sy < 2; sy++) for (sx = 0; sx < 2; sx++) if (rr_sd(ix + 0.25f + 0.5f * sx, iy + 0.25f + 0.5f * sy, cx, cy, hw, hw, rad) <= 0) c++;
		if (c) {
			float t = (iy + 0.5f - (cy - hw)) / sz, k = 1.18f - 0.26f * t;
			ipx(px, w, h, ix, iy, (unsigned)(r * k > 255 ? 255 : r * k), (unsigned)(g * k > 255 ? 255 : g * k), (unsigned)(b * k > 255 ? 255 : b * k), (unsigned)(c * 255 / 4));
		}
	}
	switch (ic) {
	case XRC_IC_MONITOR:
		g_rect(px, w, h, cx, cy, sz, 0, -0.22f, 0.6f, 0.055f); g_rect(px, w, h, cx, cy, sz, 0, 0.16f, 0.6f, 0.055f);
		g_rect(px, w, h, cx, cy, sz, -0.272f, -0.03f, 0.055f, 0.4f); g_rect(px, w, h, cx, cy, sz, 0.272f, -0.03f, 0.055f, 0.4f);
		g_rect(px, w, h, cx, cy, sz, 0, 0.24f, 0.06f, 0.1f); g_rect(px, w, h, cx, cy, sz, 0, 0.31f, 0.26f, 0.05f);
		break;
	case XRC_IC_EXPAND:
		g_rect(px, w, h, cx, cy, sz, -0.17f, -0.29f, 0.2f, 0.055f); g_rect(px, w, h, cx, cy, sz, -0.29f, -0.17f, 0.055f, 0.2f);
		g_rect(px, w, h, cx, cy, sz, 0.17f, -0.29f, 0.2f, 0.055f); g_rect(px, w, h, cx, cy, sz, 0.29f, -0.17f, 0.055f, 0.2f);
		g_rect(px, w, h, cx, cy, sz, -0.17f, 0.29f, 0.2f, 0.055f); g_rect(px, w, h, cx, cy, sz, -0.29f, 0.17f, 0.055f, 0.2f);
		g_rect(px, w, h, cx, cy, sz, 0.17f, 0.29f, 0.2f, 0.055f); g_rect(px, w, h, cx, cy, sz, 0.29f, 0.17f, 0.055f, 0.2f);
		break;
	case XRC_IC_LAYOUT:
		g_rect(px, w, h, cx, cy, sz, 0, -0.02f, 0.58f, 0.06f); g_rect(px, w, h, cx, cy, sz, 0, 0.22f, 0.58f, 0.06f);
		g_rect(px, w, h, cx, cy, sz, -0.26f, 0.1f, 0.06f, 0.3f); g_rect(px, w, h, cx, cy, sz, 0.26f, 0.1f, 0.06f, 0.3f);
		g_rect(px, w, h, cx, cy, sz, 0.1f, 0.14f, 0.22f, 0.14f);
		break;
	case XRC_IC_SUN: case XRC_IC_SUN_UP: case XRC_IC_SUN_DIM: case XRC_IC_BRIGHT:
		g_circle(px, w, h, cx, cy, sz, 0, 0, 0.13f);
		g_arc(px, w, h, cx, cy, sz, 0.25f, 0, 6.2832f, 0.05f);
		{ int k; for (k = 0; k < 8; k++) { float t = (float)k * 0.7854f; g_line(px, w, h, cx, cy, sz, cosf(t) * 0.19f, sinf(t) * 0.19f, cosf(t) * 0.25f, sinf(t) * 0.25f, 0.05f); } }
		if (ic == XRC_IC_SUN_UP) { g_rect(px, w, h, cx, cy, sz, 0.26f, -0.26f, 0.13f, 0.045f); g_rect(px, w, h, cx, cy, sz, 0.26f, -0.26f, 0.045f, 0.13f); }
		if (ic == XRC_IC_SUN_DIM) g_rect(px, w, h, cx, cy, sz, 0.26f, -0.26f, 0.13f, 0.045f);
		break;
	case XRC_IC_GAUGE:
		g_arc(px, w, h, cx, cy, sz, 0.27f, 3.1416f * 1.15f, 3.1416f * -0.15f, 0.06f);
		g_line(px, w, h, cx, cy, sz, 0, 0.08f, 0.15f, -0.14f, 0.06f); g_circle(px, w, h, cx, cy, sz, 0, 0.08f, 0.06f);
		break;
	case XRC_IC_EYE:
		g_earc(px, w, h, cx, cy, sz, 0.3f, 0.17f, 3.1416f * 1.12f, 3.1416f * 1.88f, 0.055f);
		g_earc(px, w, h, cx, cy, sz, 0.3f, 0.17f, 3.1416f * 0.12f, 3.1416f * 0.88f, 0.055f);
		g_circle(px, w, h, cx, cy, sz, 0, 0, 0.09f);
		break;
	case XRC_IC_SMOOTH:
		g_line(px, w, h, cx, cy, sz, -0.3f, 0.2f, -0.2f, 0.05f, 0.055f); g_line(px, w, h, cx, cy, sz, -0.2f, 0.05f, -0.1f, 0.2f, 0.055f);
		g_line(px, w, h, cx, cy, sz, -0.1f, 0.2f, 0, 0.05f, 0.055f); g_line(px, w, h, cx, cy, sz, 0, 0.05f, 0.1f, 0.2f, 0.055f);
		g_line(px, w, h, cx, cy, sz, 0.06f, -0.22f, 0.3f, 0.18f, 0.07f);
		break;
	case XRC_IC_GRID:
		g_rect(px, w, h, cx, cy, sz, -0.2f, 0, 0.045f, 0.56f); g_rect(px, w, h, cx, cy, sz, 0, 0, 0.045f, 0.56f); g_rect(px, w, h, cx, cy, sz, 0.2f, 0, 0.045f, 0.56f);
		g_rect(px, w, h, cx, cy, sz, 0, -0.2f, 0.56f, 0.045f); g_rect(px, w, h, cx, cy, sz, 0, 0, 0.56f, 0.045f); g_rect(px, w, h, cx, cy, sz, 0, 0.2f, 0.56f, 0.045f);
		break;
	case XRC_IC_HALF: case XRC_IC_CONTRAST:
		g_ring(px, w, h, cx, cy, sz, 0, 0, 0.27f, 0.07f); g_half(px, w, h, cx, cy, sz, 0.27f, 1);
		break;
	case XRC_IC_SPEAKER:
		g_rect(px, w, h, cx, cy, sz, -0.12f, 0, 0.14f, 0.2f); g_poly(px, w, h, cx, cy, sz, cone, 4);
		g_arc(px, w, h, cx, cy, sz, 0.2f, -0.7f, 0.7f, 0.045f); g_arc(px, w, h, cx, cy, sz, 0.3f, -0.6f, 0.6f, 0.045f);
		break;
	case XRC_IC_NOTE:
		g_circle(px, w, h, cx, cy, sz, -0.1f, 0.17f, 0.11f); g_rect(px, w, h, cx, cy, sz, 0.02f, -0.04f, 0.05f, 0.43f);
		{ static const float f[] = {0.03f, -0.26f, 0.24f, -0.14f, 0.24f, -0.02f, 0.03f, -0.14f}; g_poly(px, w, h, cx, cy, sz, f, 4); }
		break;
	case XRC_IC_WAVE:
		g_rect(px, w, h, cx, cy, sz, -0.22f, 0.02f, 0.08f, 0.24f); g_rect(px, w, h, cx, cy, sz, -0.07f, 0, 0.08f, 0.46f);
		g_rect(px, w, h, cx, cy, sz, 0.08f, 0, 0.08f, 0.34f); g_rect(px, w, h, cx, cy, sz, 0.23f, 0.02f, 0.08f, 0.2f);
		break;
	case XRC_IC_MIC:
		g_rect(px, w, h, cx, cy, sz, 0, -0.12f, 0.2f, 0.28f); g_circle(px, w, h, cx, cy, sz, 0, -0.26f, 0.1f); g_circle(px, w, h, cx, cy, sz, 0, 0.02f, 0.1f);
		g_arc(px, w, h, cx, cy, sz, 0.22f, 0.2f, 2.94f, 0.05f); g_rect(px, w, h, cx, cy, sz, 0, 0.28f, 0.2f, 0.05f); g_rect(px, w, h, cx, cy, sz, 0, 0.24f, 0.05f, 0.09f);
		break;
	case XRC_IC_MOUSE:
		g_rrect_ring(px, w, h, cx, cy, sz, 0, 0, 0.32f, 0.52f, 0.16f, 0.06f); g_rect(px, w, h, cx, cy, sz, 0, -0.06f, 0.06f, 0.12f);
		break;
	case XRC_IC_VIBRATE:
		g_rrect_ring(px, w, h, cx, cy, sz, 0, 0, 0.26f, 0.44f, 0.06f, 0.05f);
		g_line(px, w, h, cx, cy, sz, -0.26f, -0.1f, -0.36f, 0, 0.05f); g_line(px, w, h, cx, cy, sz, -0.36f, 0, -0.26f, 0.1f, 0.05f);
		g_line(px, w, h, cx, cy, sz, 0.26f, -0.1f, 0.36f, 0, 0.05f); g_line(px, w, h, cx, cy, sz, 0.36f, 0, 0.26f, 0.1f, 0.05f);
		break;
	case XRC_IC_PAD:
		g_rrect_ring(px, w, h, cx, cy, sz, 0, 0, 0.66f, 0.34f, 0.16f, 0.055f);
		g_rect(px, w, h, cx, cy, sz, -0.18f, 0, 0.14f, 0.045f); g_rect(px, w, h, cx, cy, sz, -0.18f, 0, 0.045f, 0.14f);
		g_circle(px, w, h, cx, cy, sz, 0.16f, -0.06f, 0.035f); g_circle(px, w, h, cx, cy, sz, 0.24f, 0.05f, 0.035f);
		break;
	case XRC_IC_FILM:
		g_rect(px, w, h, cx, cy, sz, 0, -0.02f, 0.56f, 0.05f); g_rect(px, w, h, cx, cy, sz, 0, 0.22f, 0.56f, 0.05f);
		g_rect(px, w, h, cx, cy, sz, -0.255f, 0.1f, 0.05f, 0.25f); g_rect(px, w, h, cx, cy, sz, 0.255f, 0.1f, 0.05f, 0.25f);
		g_rect(px, w, h, cx, cy, sz, -0.1f, 0.1f, 0.05f, 0.2f); g_rect(px, w, h, cx, cy, sz, 0.08f, 0.1f, 0.05f, 0.2f);
		break;
	case XRC_IC_DROP:
		g_poly(px, w, h, cx, cy, sz, drop, 6); g_circle(px, w, h, cx, cy, sz, 0, 0.1f, 0.15f);
		break;
	case XRC_IC_PALETTE:
		g_ring(px, w, h, cx, cy, sz, 0, 0, 0.27f, 0.07f); g_circle(px, w, h, cx, cy, sz, -0.1f, -0.06f, 0.045f);
		g_circle(px, w, h, cx, cy, sz, 0.08f, -0.08f, 0.045f); g_circle(px, w, h, cx, cy, sz, 0, 0.1f, 0.045f);
		break;
	case XRC_IC_BOLT: g_poly(px, w, h, cx, cy, sz, bolt, 6); break;
	case XRC_IC_SHIELD: g_poly(px, w, h, cx, cy, sz, shield, 5); break;
	case XRC_IC_COIN:
		g_ring(px, w, h, cx, cy, sz, 0, 0, 0.26f, 0.07f); g_rect(px, w, h, cx, cy, sz, 0, 0, 0.045f, 0.28f);
		break;
	case XRC_IC_SWORD:
		g_line(px, w, h, cx, cy, sz, 0.2f, -0.24f, -0.12f, 0.16f, 0.09f); g_line(px, w, h, cx, cy, sz, -0.22f, 0.02f, -0.04f, 0.24f, 0.07f);
		g_circle(px, w, h, cx, cy, sz, -0.18f, 0.2f, 0.045f);
		break;
	case XRC_IC_STAR: g_poly(px, w, h, cx, cy, sz, star, 10); break;
	case XRC_IC_X:
		g_line(px, w, h, cx, cy, sz, -0.2f, -0.2f, 0.2f, 0.2f, 0.09f); g_line(px, w, h, cx, cy, sz, -0.2f, 0.2f, 0.2f, -0.2f, 0.09f);
		break;
	case XRC_IC_POWER:
		g_arc(px, w, h, cx, cy, sz, 0.24f, 5.3f, 10.4f, 0.06f); g_rect(px, w, h, cx, cy, sz, 0, -0.2f, 0.06f, 0.26f);
		break;
	case XRC_IC_SAVE: /* (a floppy disk) */
		g_rrect_ring(px, w, h, cx, cy, sz, 0, 0, 0.54f, 0.54f, 0.07f, 0.055f);
		g_rect(px, w, h, cx, cy, sz, 0, -0.17f, 0.26f, 0.15f); g_rect(px, w, h, cx, cy, sz, 0, 0.13f, 0.32f, 0.2f);
		break;
	case XRC_IC_LOAD: /* (a tray, an arrow up out of it) */
		g_rect(px, w, h, cx, cy, sz, 0, 0.26f, 0.54f, 0.06f); g_rect(px, w, h, cx, cy, sz, -0.24f, 0.18f, 0.06f, 0.2f); g_rect(px, w, h, cx, cy, sz, 0.24f, 0.18f, 0.06f, 0.2f);
		g_rect(px, w, h, cx, cy, sz, 0, -0.06f, 0.065f, 0.36f);
		g_line(px, w, h, cx, cy, sz, 0, -0.27f, -0.14f, -0.11f, 0.065f); g_line(px, w, h, cx, cy, sz, 0, -0.27f, 0.14f, -0.11f, 0.065f);
		break;
	}
}
int xrc_theme_ready(void) {
	const char *hd = xrc_getenv("XRC_HD_DIR"), *st = xrc_getenv("XRC_MENU_STYLE");
	char p[1200];
	int sheets = 0, cjk;
	if (theme_state >= 0) return theme_state;
	theme_state = 0;
	if (st && !strcmp(st, "plain")) return 0;
	{ /* (the Chinese and Korean sheets have their letters elsewhere: cut out at the Latin sheet's places the menu was
	   * unreadable -- AlbaRecomp #31, 2026-12-25; the built-in face there) */
		const char *lg = xrc_getenv("XRC_LANGUAGE");
		cjk = lg && (strstr(lg, "chinese") || !strcmp(lg, "korean"));
	}
	if (hd && *hd && !cjk) { /* (the HD GUI pack's own font sheets, when it is installed: the game's face) */
		f18.g = g18; f18.base = BASE18 + THEME_DY18; f18.size = 18; f18.track = 0.9f; f18.lx = 0;
		f28.g = g28; f28.base = BASE28 + THEME_DY28; f28.size = 28; f28.track = 1.0f; f28.lx = 0;
		snprintf(p, sizeof p, "%s/hd_textures/gui_resident/wfnt18.dds", hd);
		if (font_load(&f18, p, 2200 + THEME_DY18, 2320 + THEME_DY18)) {
			snprintf(p, sizeof p, "%s/hd_textures/gui_resident/wfnt28.dds", hd);
			sheets = font_load(&f28, p, 4890 + THEME_DY28, 5020 + THEME_DY28);
		}
		if (!sheets) {
			free(f18.px); f18.px = 0; f18.ok = 0;
			free(f28.px); f28.px = 0; f28.ok = 0;
			if (!theme_said++) xrc_log("xrc: menu: no %s: the built-in face\n", p);
		}
	}
	if (!sheets) { /* (no HD pack: the built-in face, Noto Sans, at the same size) */
		f18.size = 18; f18.track = 1.05f;
		f28.size = 28; f28.track = 1.03f;
		if (!font_build(&f18, fb18, fb18_lx, 55.0f, 0.8f) || !font_build(&f28, fb28, fb28_lx, 84.0f, 1.2f)) {
			xrc_log("xrc: menu: the built-in face could not be made (the plain box)\n");
			xrc_theme_free();
			theme_state = 0;
			return 0;
		}
	}
	if (hd && *hd) { /* (the game's pictures from the HD pack: each one optional -- drawn ones stand in) */
		Tex sheet;
		snprintf(p, sizeof p, "%s/hd_textures/gui_resident/001.dds", hd); tex_load(p, &t_clock);
		snprintf(p, sizeof p, "%s/hd_textures/gui_resident/button_set01.dds", hd); tex_load(p, &t_btn);
		snprintf(p, sizeof p, "%s/hd_textures/gui_resident/cursor001.dds", hd);
		if (tex_load(p, &sheet)) { hand_from_sheet(&sheet, &t_hand); tex_free(&sheet); }
	}
	theme_state = 1;
	if (sheets) xrc_log("xrc: menu: the game's Settings look (%s)\n", hd);
	else xrc_log("xrc: menu: the Settings look, built-in face (Noto Sans, (c) 2022 The Noto Project Authors, SIL Open Font License 1.1)\n");
	return 1;
}
void xrc_theme_free(void) {
	free(f18.px); f18.px = 0; f18.ok = 0;
	free(f28.px); f28.px = 0; f28.ok = 0;
	free(bd_px); bd_px = 0; bd_opaque = -1;
	tex_free(&t_clock); tex_free(&t_btn); tex_free(&t_hand);
	theme_state = -1;
}
/* ---- the page: cards, one a section, three columns, the whole list in sight ---- */
typedef struct { unsigned *px; int w, h; float s, ox, oy; } Cv; /* (a design unit: s device pixels; the 1280 x 720 box at ox, oy) */
#define RGB3(r, g, b) ((unsigned)(r) | (unsigned)(g) << 8 | (unsigned)(b) << 16)
#define CR(c) ((c) & 255u)
#define CG(c) ((c) >> 8 & 255u)
#define CB(c) ((c) >> 16 & 255u)
static float clamp01(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }
static unsigned mixc(unsigned a, unsigned b, float t) {
	return RGB3((unsigned)(CR(a) + ((float)CR(b) - (float)CR(a)) * t + 0.5f), (unsigned)(CG(a) + ((float)CG(b) - (float)CG(a)) * t + 0.5f), (unsigned)(CB(a) + ((float)CB(b) - (float)CB(a)) * t + 0.5f));
}
static unsigned sec_col(int sec) { return RGB3(sec_rgb[sec][0], sec_rgb[sec][1], sec_rgb[sec][2]); }
static int sec_of_icon(int ic) { return ic_sec[ic < 0 || ic >= NIC ? 0 : ic]; }
/* a rounded rectangle, anti-aliased, its colour running from top to bottom; line > 0: only its outline of that width */
static void rrect_(const Cv *c, float x, float y, float rw, float rh, float r, unsigned top, unsigned bot, unsigned a, float line) {
	float X = c->ox + x * c->s, Y = c->oy + y * c->s, W = rw * c->s, H = rh * c->s, R = r * c->s, T = line * c->s;
	float cx = X + W * 0.5f, cy = Y + H * 0.5f;
	int x0 = (int)floorf(X) - 1, x1 = (int)ceilf(X + W) + 1, y0 = (int)floorf(Y) - 1, y1 = (int)ceilf(Y + H) + 1, ix, iy;
	if (R > W * 0.5f) R = W * 0.5f;
	if (R > H * 0.5f) R = H * 0.5f;
	if (line > 0 && T < 1.0f) T = 1.0f;
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > c->w) x1 = c->w;
	if (y1 > c->h) y1 = c->h;
	for (iy = y0; iy < y1; iy++) {
		unsigned col = mixc(top, bot, clamp01(((float)iy + 0.5f - Y) / H));
		for (ix = x0; ix < x1; ix++) {
			float sd = rr_sd((float)ix + 0.5f, (float)iy + 0.5f, cx, cy, W * 0.5f, H * 0.5f, R);
			float cov = clamp01(0.5f - sd);
			if (line > 0) cov -= clamp01(0.5f - (sd + T));
			if (cov > 0.002f) blend(c->px, c->w, c->h, ix, iy, CR(col), CG(col), CB(col), (unsigned)((float)a * cov + 0.5f));
		}
	}
}
static void rrect(const Cv *c, float x, float y, float rw, float rh, float r, unsigned col, unsigned a) { rrect_(c, x, y, rw, rh, r, col, col, a, 0); }
static void rrect_line(const Cv *c, float x, float y, float rw, float rh, float r, float line, unsigned col, unsigned a) { rrect_(c, x, y, rw, rh, r, col, col, a, line); }
static void dot(const Cv *c, float x, float y, float r, unsigned col, unsigned a) { rrect(c, x - r, y - r, 2 * r, 2 * r, r, col, a); }
static void aaline(const Cv *c, float x0, float y0, float x1, float y1, float th, unsigned col, unsigned a) {
	float X0 = c->ox + x0 * c->s, Y0 = c->oy + y0 * c->s, X1 = c->ox + x1 * c->s, Y1 = c->oy + y1 * c->s, T = th * c->s * 0.5f;
	int bx0 = (int)floorf((X0 < X1 ? X0 : X1) - T - 1), bx1 = (int)ceilf((X0 > X1 ? X0 : X1) + T + 1), by0 = (int)floorf((Y0 < Y1 ? Y0 : Y1) - T - 1), by1 = (int)ceilf((Y0 > Y1 ? Y0 : Y1) + T + 1), ix, iy;
	for (iy = by0; iy < by1; iy++) for (ix = bx0; ix < bx1; ix++) {
		float cov = clamp01(0.5f + T - segd((float)ix + 0.5f, (float)iy + 0.5f, X0, Y0, X1, Y1));
		if (cov > 0.002f) blend(c->px, c->w, c->h, ix, iy, CR(col), CG(col), CB(col), (unsigned)((float)a * cov + 0.5f));
	}
}
/* text in design units: x, the baseline y, the size (1 is the sheet's own), left / right / centre */
static float tw(const TFont *f, float sc, const char *str) { return text_w(f, sc, str); }
static void tx(const Cv *c, const TFont *f, float x, float yb, float sc, const char *str, unsigned col, int shadow) {
	text(f, c->px, c->w, c->h, c->ox + x * c->s, c->oy + yb * c->s, c->s * sc, str, CR(col), CG(col), CB(col), shadow);
}
static void tx_r(const Cv *c, const TFont *f, float xr, float yb, float sc, const char *str, unsigned col, int shadow) { tx(c, f, xr - tw(f, sc, str), yb, sc, str, col, shadow); }
/* the cap height of the sheet's body font, a design unit: a line is centred by its baseline */
#define CAPH 13.75f
static void soft_glow(const Cv *c, float gx, float gy, float rad, unsigned col, unsigned amax) {
	float X = c->ox + gx * c->s, Y = c->oy + gy * c->s, R = rad * c->s;
	int x0 = (int)(X - R), x1 = (int)(X + R) + 1, y0 = (int)(Y - R), y1 = (int)(Y + R) + 1, ix, iy;
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > c->w) x1 = c->w;
	if (y1 > c->h) y1 = c->h;
	for (iy = y0; iy < y1; iy++) for (ix = x0; ix < x1; ix++) {
		float dx = (float)ix - X, dy = (float)iy - Y, d2 = (dx * dx + dy * dy) / (R * R), t;
		if (d2 >= 1) continue;
		t = 1.0f - d2;
		blend(c->px, c->w, c->h, ix, iy, CR(col), CG(col), CB(col), (unsigned)((float)amax * t * t));
	}
}
/* ---- the page, in the game's own grammar: black, the clockwork disc, light rules, banded rows with their slanted edge,
 * the pointing hand, the pad's own button glyphs -- remade sharper, with controls and a mouse ---- */
static int bd_w, bd_h; /* (the backdrop kept: it depends only on the size and on whether the Settings screen is behind) */
/* a picture's rectangle (the picture's pixels sx, sy, sw, sh) in design units */
static void sprite(const Cv *c, const Tex *t, int sx, int sy, int sw, int sh, float x, float y, float rw, float rh, unsigned tint, float alpha) {
	tex_blit(c->px, c->w, c->h, t, sx, sy, sw, sh, c->ox + x * c->s, c->oy + y * c->s, rw * c->s, rh * c->s, tint, alpha);
}
/* a ring of radius R and width th (design units) */
static void ring(const Cv *c, float gx, float gy, float R, float th, unsigned col, unsigned a) {
	float X = c->ox + gx * c->s, Y = c->oy + gy * c->s, RR = R * c->s, T = th * c->s * 0.5f, ro = RR + T + 1.0f, ri = RR - T - 1.0f;
	int x0 = (int)floorf(X - ro), x1 = (int)ceilf(X + ro), y0 = (int)floorf(Y - ro), y1 = (int)ceilf(Y + ro), ix, iy;
	if (T < 0.5f) T = 0.5f;
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > c->w) x1 = c->w;
	if (y1 > c->h) y1 = c->h;
	for (iy = y0; iy < y1; iy++) {
		float dy = (float)iy + 0.5f - Y, dy2 = dy * dy;
		for (ix = x0; ix < x1; ix++) {
			float dx = (float)ix + 0.5f - X, d2 = dx * dx + dy2, d, cov;
			if (d2 > ro * ro || (ri > 0 && d2 < ri * ri)) continue;
			d = sqrtf(d2);
			cov = clamp01(0.5f + T - fabsf(d - RR));
			if (cov > 0.002f) blend(c->px, c->w, c->h, ix, iy, CR(col), CG(col), CB(col), (unsigned)((float)a * cov + 0.5f));
		}
	}
}
/* the clockwork disc drawn (the HD pack's 001.dds is XIII-2's only): rings, the minutes' and the hours' marks, a
 * numeral band, faint */
static void clock_disc(const Cv *c, float gx, float gy, float R, unsigned col, float k) {
	int i;
	ring(c, gx, gy, R * 0.98f, 2.0f, col, (unsigned)(46.0f * k));
	ring(c, gx, gy, R * 0.93f, 1.0f, col, (unsigned)(30.0f * k));
	ring(c, gx, gy, R * 0.74f, 1.2f, col, (unsigned)(34.0f * k));
	ring(c, gx, gy, R * 0.70f, 0.8f, col, (unsigned)(22.0f * k));
	ring(c, gx, gy, R * 0.40f, 1.6f, col, (unsigned)(30.0f * k));
	ring(c, gx, gy, R * 0.12f, 1.0f, col, (unsigned)(26.0f * k));
	for (i = 0; i < 60; i++) {
		float t = (float)i * 6.2831853f / 60.0f, cs = cosf(t), sn = sinf(t), r0 = R * (i % 5 ? 0.89f : 0.80f);
		aaline(c, gx + cs * r0, gy + sn * r0, gx + cs * R * 0.93f, gy + sn * R * 0.93f, i % 5 ? 1.0f : 2.4f, col, (unsigned)((i % 5 ? 26.0f : 44.0f) * k));
	}
	for (i = 0; i < 12; i++) { /* (spokes between the inner rings) */
		float t = (float)i * 6.2831853f / 12.0f + 0.2618f, cs = cosf(t), sn = sinf(t);
		aaline(c, gx + cs * R * 0.12f, gy + sn * R * 0.12f, gx + cs * R * 0.40f, gy + sn * R * 0.40f, 1.0f, col, (unsigned)(20.0f * k));
	}
	aaline(c, gx, gy, gx + R * 0.62f * 0.5f, gy - R * 0.62f * 0.866f, 2.4f, col, (unsigned)(30.0f * k)); /* (the hands) */
	aaline(c, gx, gy, gx + R * 0.4f, gy + R * 0.1f, 3.2f, col, (unsigned)(26.0f * k));
}
/* what is behind the page: the game's black with the clockwork disc faint in it; over the live game the picture shows
 * through, dimmed */
static void backdrop(const Cv *c, int opaque) {
	int iy, ix;
	if (bd_px && bd_w == c->w && bd_h == c->h && bd_opaque == opaque) { memcpy(c->px, bd_px, (size_t)c->w * c->h * 4); return; }
	for (iy = 0; iy < c->h; iy++) {
		float t = (float)iy / (float)c->h;
		unsigned col = mixc(RGB3(7, 9, 16), RGB3(0, 0, 2), t), a = opaque ? 255u : (unsigned)(222.0f + 22.0f * t);
		unsigned pr = CR(col) * a / 255, pg = CG(col) * a / 255, pb = CB(col) * a / 255;
		unsigned v = pr | pg << 8 | pb << 16 | a << 24;
		for (ix = 0; ix < c->w; ix++) c->px[(size_t)iy * c->w + ix] = v;
	}
	soft_glow(c, 90, 700, 520, RGB3(214, 60, 140), opaque ? 30 : 22);
	soft_glow(c, 1150, 60, 560, RGB3(70, 110, 255), opaque ? 34 : 24);
	if (t_clock.px) sprite(c, &t_clock, 0, 0, t_clock.w, t_clock.h, 560, -20, 800, 800, RGB3(176, 204, 255), opaque ? 0.5f : 0.42f);
	else clock_disc(c, 960, 380, 400, RGB3(176, 204, 255), opaque ? 1.0f : 0.84f);
	free(bd_px);
	if ((bd_px = (unsigned *)malloc((size_t)c->w * c->h * 4))) { memcpy(bd_px, c->px, (size_t)c->w * c->h * 4); bd_w = c->w; bd_h = c->h; bd_opaque = opaque; }
}
/* a horizontal rule across the whole surface, its light fading from a0 at the left to a1 at the right */
static void rule(const Cv *c, float y, float th, unsigned col, unsigned a0, unsigned a1) {
	int ix, iy, y0 = (int)floorf(c->oy + y * c->s), y1 = y0 + (int)(th * c->s + 0.5f);
	if (y1 <= y0) y1 = y0 + 1;
	for (ix = 0; ix < c->w; ix++) {
		unsigned a = (unsigned)((float)a0 + ((float)a1 - (float)a0) * (float)ix / (float)c->w);
		for (iy = y0; iy < y1; iy++) blend(c->px, c->w, c->h, ix, iy, CR(col), CG(col), CB(col), a);
	}
}
/* a row's band: a parallelogram, its edges leaning with `slant` per design unit down; xl < -1000: square at the page's left edge */
static void band(const Cv *c, float xl, float xr, float y, float rh, float slant, unsigned top, unsigned bot, unsigned a) {
	int iy, y0 = (int)floorf(c->oy + y * c->s), y1 = (int)ceilf(c->oy + (y + rh) * c->s);
	for (iy = y0; iy < y1; iy++) {
		float d = ((float)iy + 0.5f - (c->oy + y * c->s)) / c->s, t = clamp01(d / rh);
		float L = xl < -1000.0f ? c->ox : c->ox + (xl - slant * d) * c->s, R = c->ox + (xr - slant * d) * c->s;
		unsigned col = mixc(top, bot, t);
		int ix, x0 = (int)floorf(L), x1 = (int)ceilf(R);
		if (x0 < 0) x0 = 0;
		if (x1 > c->w) x1 = c->w;
		for (ix = x0; ix < x1; ix++) {
			float lo = (float)ix > L ? (float)ix : L, hi = (float)(ix + 1) < R ? (float)(ix + 1) : R, cov = hi - lo;
			if (cov > 0.004f) blend(c->px, c->w, c->h, ix, iy, CR(col), CG(col), CB(col), (unsigned)((float)a * cov + 0.5f));
		}
	}
}
/* a silver pill: the game's own metal -- a bright rim, a dark groove, and what fills it (fill 0..1, in `col`) */
static void pill(const Cv *c, float x, float y, float rw, float rh, float fill, unsigned col) {
	rrect_(c, x, y, rw, rh, rh * 0.5f, RGB3(236, 240, 246), RGB3(92, 98, 112), 255, 0);
	rrect_(c, x + 1.2f, y + 1.2f, rw - 2.4f, rh - 2.4f, (rh - 2.4f) * 0.5f, RGB3(8, 10, 16), RGB3(30, 34, 44), 255, 0);
	if (fill > 0.001f) {
		float fw = (rw - 2.4f) * fill;
		if (fw < rh - 2.4f) fw = rh - 2.4f;
		rrect_(c, x + 1.2f, y + 1.2f, fw, rh - 2.4f, (rh - 2.4f) * 0.5f, mixc(col, RGB3(255, 255, 255), 0.55f), mixc(col, RGB3(0, 0, 0), 0.25f), 255, 0);
	}
}
static void knob(const Cv *c, float x, float y, float r, int lit, unsigned col) {
	if (lit) soft_glow(c, x, y, r * 2.6f, col, 70);
	dot(c, x, y + 0.6f, r + 1.1f, RGB3(0, 0, 0), 150);
	rrect_(c, x - r, y - r, 2 * r, 2 * r, r, RGB3(255, 255, 255), RGB3(138, 146, 162), 255, 0);
}
typedef struct { float x, y, w, h; int head, first, count, sec; } Card;
/* the cards into columns, in order (a column holds consecutive cards): the cut that makes the tallest column shortest */
#define THEME_MAXCOL 4 /* (a 4th column only when 3 would squeeze the rows below ROW_MIN: every option stays on the page) */
#define ROW_MIN 17.0f
/* the sections cut into ncol runs (each at least one section, in order): the tallest column as low as it can be (ties:
 * the shortest the tallest). Any column count up to THEME_MAXCOL (12-14: was 3 at most, written out) */
static void split_rec(const Card *k, int nk, int ncol, int col, int from, int *cut, float *best, int *start) {
	int a, c, i;
	cut[col] = from;
	if (col == ncol - 1) {
		float mx = 0, mn = 1e9f, sc;
		cut[ncol] = nk;
		for (c = 0; c < ncol; c++) {
			float h = 0;
			for (i = cut[c]; i < cut[c + 1]; i++) h += 1.7f + (float)k[i].count;
			if (h > mx) mx = h;
			if (h < mn) mn = h;
		}
		if (ncol < 3) mn = 0;
		sc = mx - mn * 0.01f;
		if (sc < *best) { *best = sc; for (c = 0; c < ncol; c++) start[c] = cut[c]; }
		return;
	}
	for (a = from + 1; a <= nk - (ncol - 1 - col); a++) split_rec(k, nk, ncol, col + 1, a, cut, best, start);
}
static void split_columns(const Card *k, int nk, int ncol, int *start) {
	float best = 1e9f;
	int cut[THEME_MAXCOL + 1], c;
	if (ncol > THEME_MAXCOL) ncol = THEME_MAXCOL;
	for (c = 0; c < ncol; c++) start[c] = c < nk ? c : nk; /* (more columns than sections: the extra ones empty) */
	if (ncol <= nk) split_rec(k, nk, ncol, 0, 0, cut, &best, start);
}
#define BODY_TOP 158.0f
#define BODY_BOT 626.0f
#define HEAD_H 24.0f
#define SEC_GAP 10.0f
/* the rows' height (at most 30) with the cards in ncol columns as split_columns cuts them */
static float layout_rowh(const Card *card, int nk, int ncol, int *start) {
	float worst = 40.0f;
	int col;
	split_columns(card, nk, ncol, start);
	for (col = 0; col < ncol; col++) {
		int k0 = start[col], k1 = col + 1 < ncol ? start[col + 1] : nk, rows = 0, kk;
		float fixed;
		for (kk = k0; kk < k1; kk++) rows += card[kk].count;
		fixed = (float)(k1 - k0) * HEAD_H + (float)(k1 - k0 > 0 ? k1 - k0 - 1 : 0) * SEC_GAP;
		if (rows) { float rh = (BODY_BOT - BODY_TOP - fixed) / (float)rows; if (rh < worst) worst = rh; }
	}
	return worst > 30.0f ? 30.0f : worst;
}
/* a long section continued at the top of the next column (its heading again) when that lets every row be taller: the
 * split that does most, again while one helps (2026-12-10: XIII-2's Graphics filled a column alone) */
static void split_long_cards(Card *card, int *nk, int *ncol, int ncolmax, float *rowh, int *start) {
	int round;
	for (round = 0; round < 4 && *rowh < 30.0f && *nk < 16; round++) {
		Card t[16], best_c[16];
		float best = *rowh + 0.25f;
		int i, k, c, cuts, nc = ncolmax < 3 ? 3 : ncolmax, best_n = 0, st[THEME_MAXCOL];
		if (nc > *nk + 1) nc = *nk + 1;
		for (i = 0; i < *nk; i++) for (k = 2; k <= card[i].count - 2; k++) {
			float r;
			memcpy(t, card, (size_t)i * sizeof *t);
			t[i] = card[i]; t[i].count = k;
			t[i + 1] = card[i]; t[i + 1].first = card[i].first + k; t[i + 1].count = card[i].count - k;
			memcpy(t + i + 2, card + i + 1, (size_t)(*nk - i - 1) * sizeof *t);
			r = layout_rowh(t, *nk + 1, nc, st);
			for (cuts = 0, c = 1; c < nc; c++) if (st[c] == i + 1) cuts = 1;
			if (!cuts) continue; /* (the rest must start a column: not a second heading under the first) */
			if (r > best) { best = r; best_n = *nk + 1; memcpy(best_c, t, (size_t)best_n * sizeof *t); }
		}
		if (!best_n) break;
		memcpy(card, best_c, (size_t)best_n * sizeof *card);
		*nk = best_n; *ncol = nc;
		*rowh = layout_rowh(card, *nk, *ncol, start);
	}
}
#define PINK RGB3(236, 72, 150)
#define VIOLET RGB3(150, 104, 255)
/* a polygon in design units (n points), anti-aliased (4 x 4 samples a pixel), offset by dx, dy and scaled by k */
static void poly(const Cv *c, const float *pt, int n, float dx, float dy, float k, unsigned col, unsigned a) {
	float minx = 1e9f, maxx = -1e9f, miny = 1e9f, maxy = -1e9f, X[16], Y[16];
	int i, j, ix, iy, x0, x1, y0, y1;
	if (n > 16) n = 16;
	for (i = 0; i < n; i++) {
		X[i] = c->ox + (dx + pt[2 * i] * k) * c->s; Y[i] = c->oy + (dy + pt[2 * i + 1] * k) * c->s;
		if (X[i] < minx) minx = X[i];
		if (X[i] > maxx) maxx = X[i];
		if (Y[i] < miny) miny = Y[i];
		if (Y[i] > maxy) maxy = Y[i];
	}
	x0 = (int)floorf(minx); x1 = (int)ceilf(maxx); y0 = (int)floorf(miny); y1 = (int)ceilf(maxy);
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > c->w) x1 = c->w;
	if (y1 > c->h) y1 = c->h;
	for (iy = y0; iy < y1; iy++) for (ix = x0; ix < x1; ix++) {
		int cnt = 0, sx, sy;
		for (sy = 0; sy < 4; sy++) for (sx = 0; sx < 4; sx++) {
			float qx = (float)ix + 0.125f + 0.25f * (float)sx, qy = (float)iy + 0.125f + 0.25f * (float)sy;
			int in = 0;
			for (i = 0, j = n - 1; i < n; j = i++) if (((Y[j] > qy) != (Y[i] > qy)) && (qx < (X[i] - X[j]) * (qy - Y[j]) / (Y[i] - Y[j]) + X[j])) in = !in;
			cnt += in;
		}
		if (cnt) blend(c->px, c->w, c->h, ix, iy, CR(col), CG(col), CB(col), (unsigned)(a * (unsigned)cnt / 16u));
	}
}
/* a pad button's glyph at design x, the centre yc, height gh -- from the game's own sheet (the HD pack), else drawn: a
 * silver-rimmed disc (B, A, the stick's up / down and left / right) or a shoulder button's plate (LB, RB); returns its
 * width */
static float pad_glyph(const Cv *c, int which, float x, float yc, float gh) {
	static const int r[6][4] = THEME_BTN;
	static const char *lab[6] = {"B", "A", "LB", "RB", "", ""};
	static const float tri[] = {0.0f, -1.0f, 1.0f, 0.7f, -1.0f, 0.7f};
	float gw = gh * (float)r[which][2] / (float)r[which][3], d, bw, bh, bx, by, sc;
	if (t_btn.px) {
		sprite(c, &t_btn, r[which][0], r[which][1], r[which][2], r[which][3], x, yc - gh * 0.5f, gw, gh, 0xffffffffu, 1.0f);
		return gw;
	}
	d = gh * 0.82f;
	if (which == 2 || which == 3) { bw = gh * 1.18f; bh = gh * 0.66f; gw = gh * 1.24f; }
	else { bw = bh = d; gw = gh * 0.9f; }
	bx = x + (gw - bw) * 0.5f; by = yc - bh * 0.5f;
	rrect(c, bx + 0.6f, by + 1.2f, bw, bh, bh * (which == 2 || which == 3 ? 0.34f : 0.5f), RGB3(0, 0, 0), 120);
	rrect_(c, bx, by, bw, bh, bh * (which == 2 || which == 3 ? 0.34f : 0.5f), RGB3(236, 240, 246), RGB3(96, 102, 118), 255, 0);
	rrect_(c, bx + 1.3f, by + 1.3f, bw - 2.6f, bh - 2.6f, (bh - 2.6f) * (which == 2 || which == 3 ? 0.3f : 0.5f), RGB3(46, 52, 66), RGB3(10, 12, 18), 255, 0);
	if (lab[which][0]) {
		sc = bh * (which == 2 || which == 3 ? 0.5f : 0.46f) / CAPH;
		tx(c, &f18, bx + bw * 0.5f - tw(&f18, sc, lab[which]) * 0.5f, yc + CAPH * sc * 0.5f, sc, lab[which], RGB3(255, 255, 255), 0);
	} else { /* (the stick: two small triangles, up and down or left and right) */
		float k = d * 0.13f, o = d * 0.2f;
		if (which == 4) {
			static const float dn[] = {0.0f, 1.0f, 1.0f, -0.7f, -1.0f, -0.7f};
			poly(c, tri, 3, bx + bw * 0.5f, yc - o, k, RGB3(255, 255, 255), 255);
			poly(c, dn, 3, bx + bw * 0.5f, yc + o, k, RGB3(255, 255, 255), 255);
		} else {
			static const float lf[] = {-1.0f, 0.0f, 0.7f, -1.0f, 0.7f, 1.0f}, rt[] = {1.0f, 0.0f, -0.7f, 1.0f, -0.7f, -1.0f};
			poly(c, lf, 3, bx + bw * 0.5f - o, yc, k, RGB3(255, 255, 255), 255);
			poly(c, rt, 3, bx + bw * 0.5f + o, yc, k, RGB3(255, 255, 255), 255);
		}
	}
	return gw;
}
/* the pointing hand from the game's sheet (the HD pack) -- else a drawn pointer: the chosen row's wedge, pointing right
 * with its tip at tipx (yc its centre, h its height), or the mouse's arrow with its tip at the pointer */
static void row_pointer(const Cv *c, float tipx, float yc, float h) {
	static const float wedge[] = {1.0f, 0.0f, -0.9f, -0.62f, -0.5f, 0.0f, -0.9f, 0.62f};
	static const float hi[] = {1.0f, 0.0f, -0.9f, -0.62f, -0.5f, 0.0f};
	float k = h * 0.5f;
	poly(c, wedge, 4, tipx - k + 1.0f, yc + 1.6f, k, RGB3(0, 0, 0), 150);
	poly(c, wedge, 4, tipx - k, yc, k, RGB3(196, 204, 222), 255);
	poly(c, hi, 3, tipx - k, yc, k, RGB3(255, 255, 255), 255);
}
static void mouse_pointer(const Cv *c, float mx, float my, float h) {
	static const float arrow[] = {0.0f, 0.0f, 0.0f, 1.0f, 0.27f, 0.76f, 0.45f, 1.16f, 0.6f, 1.09f, 0.43f, 0.7f, 0.74f, 0.7f};
	float k = h, o = 0.9f;
	int i;
	for (i = 0; i < 8; i++) { /* (a dark rim: the arrow shifted round) */
		static const float d8[8][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}, {0.7f, 0.7f}, {-0.7f, 0.7f}, {0.7f, -0.7f}, {-0.7f, -0.7f}};
		poly(c, arrow, 7, mx + d8[i][0] * o, my + d8[i][1] * o, k, RGB3(0, 0, 0), 120);
	}
	poly(c, arrow, 7, mx, my, k, RGB3(255, 255, 255), 255);
}
/* the chosen row's mark under it, the game's pink running to violet and out */
static void sel_glow(const Cv *c, float x0, float x1, float y) {
	int i, n = 48;
	for (i = 0; i < n; i++) {
		float t0 = (float)i / (float)n, t1 = (float)(i + 1) / (float)n;
		aaline(c, x0 + (x1 - x0) * t0, y, x0 + (x1 - x0) * t1 + 0.6f, y, 1.8f, mixc(PINK, VIOLET, t0), (unsigned)(230.0f * (1.0f - t0 * t0)));
	}
}
static void icon_flat(const Cv *c, float cx, float cy, float sz, int ic, unsigned col) {
	ic_tile = 0; gly_c[0] = CR(col); gly_c[1] = CG(col); gly_c[2] = CB(col);
	icon_draw(c->px, c->w, c->h, c->ox + cx * c->s, c->oy + cy * c->s, sz * c->s, ic);
	ic_tile = 1; gly_c[0] = gly_c[1] = gly_c[2] = 245;
}
static void chevron(const Cv *c, float x, float cy, int dir, unsigned a) {
	aaline(c, x - 2.4f * (float)dir, cy - 4.6f, x + 2.4f * (float)dir, cy, 1.7f, RGB3(255, 255, 255), a);
	aaline(c, x + 2.4f * (float)dir, cy, x - 2.4f * (float)dir, cy + 4.6f, 1.7f, RGB3(255, 255, 255), a);
}

void xrc_theme_paint(unsigned *px, int w, int h, const XrcMenuPage *p) {
	static XrcMenuHit hit[XRC_MENU_PAGE_ROWS];
	static Card card[16];
	Cv c;
	int n = p->n, nact = 0, body, nk = 0, ncol, start[THEME_MAXCOL], i, col, nh = 0, any_pending = 0;
	float rowh = 30, ls, colw, x_first, dr = 0, dy0 = 0, dy1 = 0; /* (dr, dy0, dy1: the open list's row -- its right edge, its top and bottom) */
	if (!xrc_theme_ready() || w < 64 || h < 64) return;
	c.px = px; c.w = w; c.h = h;
	c.s = (float)w / 1280.0f < (float)h / 720.0f ? (float)w / 1280.0f : (float)h / 720.0f;
	c.ox = ((float)w - 1280.0f * c.s) * 0.5f; c.oy = ((float)h - 720.0f * c.s) * 0.5f;
	if (n > XRC_MENU_PAGE_ROWS) n = XRC_MENU_PAGE_ROWS;
	while (nact < 2 && n - nact > 0 && (p->row[n - 1 - nact].kind == XRC_MR_CLOSE || p->row[n - 1 - nact].kind == XRC_MR_QUIT)) nact++;
	body = n - nact;
	for (i = 0; i < body; i++) {
		if (p->row[i].kind == XRC_MR_HEAD) {
			if (nk < 16) { memset(&card[nk], 0, sizeof card[nk]); card[nk].head = i; card[nk].first = i + 1; card[nk].sec = sec_of_icon(p->row[i].icon); nk++; }
		} else if (nk) card[nk - 1].count++;
		if (p->row[i].pending) any_pending = 1;
	}
	for (i = body; i < n; i++) if (p->row[i].pending) any_pending = 1;
	backdrop(&c, p->opaque);

	/* the head: HELP and what the chosen option does, the double rule, the title */
	tx(&c, &f18, 72, 56, 0.76f, "HELP", RGB3(132, 142, 164), 1);
	if (p->sel >= 0 && p->help[0]) tx(&c, &f18, 72 + tw(&f18, 0.76f, "HELP") + 20, 56, 0.9f, p->help, RGB3(244, 246, 252), 1);
	rule(&c, 72, 2.0f, RGB3(255, 255, 255), 235, 50);
	rule(&c, 78, 1.0f, RGB3(255, 255, 255), 80, 14);
	tx(&c, &f28, 640 - tw(&f28, 1.0f, "Settings") * 0.5f, 126, 1.0f, "Settings", RGB3(255, 255, 255), 1);
	aaline(&c, 640 - tw(&f28, 1.0f, "Settings") * 0.5f - 16, 136, 640 + tw(&f28, 1.0f, "Settings") * 0.5f + 16, 136, 1.2f, RGB3(255, 255, 255), 200);
	tx(&c, &f18, 72, 126, 0.72f, THEME_BRAND, RGB3(128, 140, 168), 1);

	if (nk) {
		int ncolmax = nk < 3 ? nk : 3;
		for (ncol = nk < 2 ? 1 : 2; ; ncol++) {
			rowh = layout_rowh(card, nk, ncol, start);
			if (rowh >= 21.0f || ncol >= ncolmax) break;
		}
		if (ncol >= 2) split_long_cards(card, &nk, &ncol, ncolmax, &rowh, start);
		/* (still too many rows for 3 columns -- the Boosters on top of everything: a 4th rather than rows past the page) */
		if (rowh < ROW_MIN && nk >= THEME_MAXCOL) { ncol = THEME_MAXCOL; rowh = layout_rowh(card, nk, ncol, start); }
		if (rowh < 12.0f) rowh = 12.0f;
		ls = rowh / 30.0f * 0.84f;
		if (ls > 0.84f) ls = 0.84f;
		if (ls < 0.6f) ls = rowh >= ROW_MIN ? 0.6f : 0.6f * rowh / ROW_MIN;
		/* (the columns and their gaps span 1178 units at 3 and 4: the page's own width, not a column count's table) */
		colw = ncol == 1 ? 640.0f : ncol == 2 ? 548.0f : (1178.0f - (float)(ncol - 1) * 40.0f) / (float)ncol;
		x_first = (1280.0f - ((float)ncol * colw + (float)(ncol - 1) * 40.0f)) * 0.5f;
		for (col = 0; col < ncol; col++) {
			int k0 = start[col], k1 = col + 1 < ncol ? start[col + 1] : nk, kk, r;
			float y = BODY_TOP, cx = x_first + (float)col * (colw + 40.0f);
			float lab_w = colw * 0.6f, xl = col == 0 ? -2000.0f : cx - 16.0f, slant = 0.72f;
			for (kk = k0; kk < k1; kk++) {
				Card *cd = &card[kk];
				unsigned acc = sec_col(cd->sec), accp = mixc(acc, RGB3(255, 255, 255), 0.42f);
				float ry, hy = y + HEAD_H * 0.62f;
				cd->x = cx; cd->y = y; cd->w = colw; cd->h = HEAD_H + (float)cd->count * rowh;
				icon_flat(&c, cx + 24, hy - 3, 15, p->row[cd->head].icon, accp);
				tx(&c, &f18, cx + 42, hy + CAPH * 0.7f * 0.5f - 2, 0.7f, p->row[cd->head].label, accp, 1);
				aaline(&c, cx + 42 + tw(&f18, 0.7f, p->row[cd->head].label) + 12, hy - 2, cx + colw, hy - 2, 1.0f, acc, 110);
				ry = y + HEAD_H;
				for (r = 0; r < cd->count; r++, ry += rowh) {
					const XrcMenuRow *row = &p->row[cd->first + r];
					int sel = cd->first + r == p->sel;
					float cy = ry + rowh * 0.5f, re = cx + colw - 16, ctl0 = re, ctl1 = re, hm0 = 0, hm1 = 0, ha0 = 0, ha1 = 0, base = cy + CAPH * ls * 0.5f, lab_x = cx + 42;
					unsigned lc = sel ? RGB3(255, 255, 255) : RGB3(226, 230, 240);
					if (p->drop.n && cd->first + r == p->drop.row) { dr = re; dy0 = ry; dy1 = ry + rowh; }
					if (sel) {
						band(&c, xl, cx + lab_w, ry, rowh, slant, RGB3(190, 198, 216), RGB3(30, 34, 48), 255);
						band(&c, cx + lab_w - 2, cx + colw, ry, rowh, 0.0f, RGB3(255, 255, 255), RGB3(255, 255, 255), 14);
					} else band(&c, xl, cx + lab_w, ry, rowh, slant, RGB3(132, 140, 160), RGB3(8, 9, 14), 240);
					aaline(&c, xl < -1000.0f ? 0.0f : xl, ry + 0.5f, cx + colw, ry + 0.5f, 1.0f, RGB3(255, 255, 255), sel ? 255 : 150);
					if (sel) sel_glow(&c, xl < -1000.0f ? 0.0f : xl, cx + colw, ry + rowh - 0.4f);
					icon_flat(&c, cx + 24, cy, rowh * 0.62f > 17 ? 17 : rowh * 0.62f, row->icon, sel ? RGB3(255, 255, 255) : mixc(sec_col(sec_of_icon(row->icon)), RGB3(255, 255, 255), 0.5f));
					{
						float lw = tw(&f18, ls, row->label), ctlw, track = 78, vw = 0, lsl = ls, room;
						if (row->vtype == XRC_VT_TOGGLE) ctlw = 38 + 12 + tw(&f18, ls * 0.92f, row->value);
						else if (row->vtype == XRC_VT_SLIDER) { vw = tw(&f18, ls, "000%"); if (tw(&f18, ls, row->value) > vw) vw = tw(&f18, ls, row->value); ctlw = vw + 14 + track; }
						else if (row->vtype == XRC_VT_CHOICE) ctlw = tw(&f18, ls, row->value) + 30;
						else ctlw = row->value[0] ? tw(&f18, ls, row->value) : 0;
						room = re - ctlw - 14 - lab_x;
						if (row->vtype == XRC_VT_SLIDER && lw > room) { float cut = lw - room > track - 36 ? track - 36 : lw - room; track -= cut; ctlw -= cut; room += cut; }
						if (lw > room) lsl = ls * (room > 0 ? room / lw : 0.5f);
						if (lsl < ls * 0.6f) lsl = ls * 0.6f;
						tx(&c, &f18, lab_x, cy + CAPH * lsl * 0.5f, lsl, row->label, lc, 1);
						if (row->vtype == XRC_VT_TOGGLE) {
							float sw_ = 38, sh_ = 13, sx = re - sw_, kr = 5.2f;
							pill(&c, sx, cy - sh_ * 0.5f, sw_, sh_, row->on ? 1.0f : 0.0f, mixc(acc, RGB3(255, 255, 255), 0.2f));
							knob(&c, row->on ? sx + sw_ - sh_ * 0.5f : sx + sh_ * 0.5f, cy, kr, row->on, acc);
							tx_r(&c, &f18, sx - 12, base, ls * 0.92f, row->value, row->on ? RGB3(255, 255, 255) : RGB3(150, 158, 178), 1);
							ctl0 = re - ctlw; ctl1 = re;
						} else if (row->vtype == XRC_VT_SLIDER) {
							float tr = re - vw - 14, tl = tr - track, kx = tl + 3 + (track - 6) * (float)row->frac / 1000.0f;
							pill(&c, tl, cy - 4.5f, track, 9, (float)row->frac / 1000.0f, acc);
							knob(&c, kx, cy, sel ? 6.4f : 5.4f, sel, acc);
							tx_r(&c, &f18, re, base, ls, row->value, sel ? RGB3(255, 255, 255) : RGB3(228, 232, 242), 1);
							ctl0 = tl - 4; ctl1 = tr + 4; hm0 = tl + 3; hm1 = tr - 3;
						} else if (row->vtype == XRC_VT_CHOICE) {
							float pv = tw(&f18, ls, row->value), x1 = re;
							tx_r(&c, &f18, x1 - 11, base, ls, row->value, RGB3(255, 255, 255), 1);
							aaline(&c, x1 - 11 - pv, cy + CAPH * ls * 0.5f + 3.2f, x1 - 11, cy + CAPH * ls * 0.5f + 3.2f, 1.0f, sel ? mixc(PINK, RGB3(255, 255, 255), 0.35f) : RGB3(255, 255, 255), sel ? 230 : 60);
							if (sel) { chevron(&c, x1 - 11 - pv - 12, cy, -1, 235); chevron(&c, x1 - 4, cy, 1, 235); }
							ctl0 = x1 - 11 - pv - 22; ctl1 = x1 + 6; ha0 = x1 - 11 - pv - 4; ha1 = x1 - 11 + 1;
						} else if (row->value[0]) {
							tx_r(&c, &f18, re, base, ls, row->value, RGB3(232, 236, 246), 1);
							ctl0 = re - tw(&f18, ls, row->value); ctl1 = re;
						}
					}
					if (row->pending) dot(&c, ctl0 - 9, cy, 3.2f, RGB3(255, 190, 70), 255);
					if (sel && !p->mouse) {
						if (t_hand.px) sprite(&c, &t_hand, 0, 0, 234, 128, cx - 58, cy - rowh * 0.62f, rowh * 1.24f * 1.828f, rowh * 1.24f, 0xffffffffu, 1.0f);
						else row_pointer(&c, cx + 11, cy, rowh * 0.56f > 15 ? 15 : rowh * 0.56f);
					}
					if (nh < XRC_MENU_PAGE_ROWS) {
						hit[nh].x0 = (int)(c.ox + (xl < -1000.0f ? 0.0f : xl) * c.s); hit[nh].x1 = (int)(c.ox + (cx + colw) * c.s);
						hit[nh].y0 = (int)(c.oy + ry * c.s); hit[nh].y1 = (int)(c.oy + (ry + rowh) * c.s);
						hit[nh].cx0 = (int)(c.ox + ctl0 * c.s); hit[nh].cx1 = (int)(c.ox + ctl1 * c.s);
						hit[nh].m0 = (int)(c.ox + hm0 * c.s); hit[nh].m1 = (int)(c.ox + hm1 * c.s);
						hit[nh].a0 = ha1 > ha0 ? (int)(c.ox + ha0 * c.s) : 0; hit[nh].a1 = ha1 > ha0 ? (int)(c.ox + ha1 * c.s) : 0;
						if (hm1 <= hm0) hit[nh].m0 = hit[nh].m1 = 0;
						if (hit[nh].x0 < 0) hit[nh].x0 = 0;
						hit[nh].item = row->item; nh++;
					}
				}
				y += cd->h + SEC_GAP;
			}
		}
	}

	/* the foot: the rule, the pad's glyphs and their words, and the page's two buttons */
	rule(&c, 640, 1.0f, RGB3(255, 255, 255), 150, 40);
	rule(&c, 645, 1.0f, RGB3(255, 255, 255), 50, 10);
	{
		float x = 72, yc = 676, gh = 26, ty = yc + CAPH * 0.78f * 0.5f;
		x += pad_glyph(&c, 4, x, yc, gh) + 7; tx(&c, &f18, x, ty, 0.78f, "SELECT", RGB3(232, 236, 246), 1); x += tw(&f18, 0.78f, "SELECT") + 26;
		x += pad_glyph(&c, 5, x, yc, gh) + 7; tx(&c, &f18, x, ty, 0.78f, "CHANGE", RGB3(232, 236, 246), 1); x += tw(&f18, 0.78f, "CHANGE") + 26;
		x += pad_glyph(&c, 2, x, yc, gh) + 3; x += pad_glyph(&c, 3, x, yc, gh) + 7; tx(&c, &f18, x, ty, 0.78f, "SECTION", RGB3(232, 236, 246), 1); x += tw(&f18, 0.78f, "SECTION") + 26;
		if (any_pending) { dot(&c, x + 4, yc, 3.4f, RGB3(255, 190, 70), 255); tx(&c, &f18, x + 14, ty, 0.72f, "AT NEXT START", RGB3(255, 208, 128), 1); }
		x = 1208;
		for (i = n - 1; i >= body; i--) {
			const XrcMenuRow *row = &p->row[i];
			int sel = i == p->sel, quit = row->kind == XRC_MR_QUIT;
			const char *label = row->value[0] ? row->value : row->label;
			float lw = tw(&f18, 0.78f, label), iw = quit ? 18.0f : gh, bw = 14 + iw + 8 + lw + 14, bx = x - bw;
			if (sel) {
				band(&c, bx, x, yc - 16, 32, 0.4f, RGB3(236, 238, 246), RGB3(34, 38, 52), 255);
				sel_glow(&c, bx - 6, x, yc + 15.6f);
			} else band(&c, bx, x, yc - 16, 32, 0.4f, RGB3(120, 128, 148), RGB3(8, 9, 14), 200);
			if (quit) icon_flat(&c, bx + 14 + 9, yc, 22, row->icon, sel ? RGB3(255, 255, 255) : RGB3(255, 150, 150));
			else pad_glyph(&c, 0, bx + 14, yc, gh - 2);
			tx(&c, &f18, bx + 14 + iw + 8, ty, 0.78f, label, RGB3(255, 255, 255), 1);
			if (nh < XRC_MENU_PAGE_ROWS) {
				hit[nh].x0 = (int)(c.ox + bx * c.s); hit[nh].x1 = (int)(c.ox + x * c.s);
				hit[nh].y0 = (int)(c.oy + (yc - 16) * c.s); hit[nh].y1 = (int)(c.oy + (yc + 16) * c.s);
				hit[nh].cx0 = hit[nh].cx1 = hit[nh].m0 = hit[nh].m1 = hit[nh].a0 = hit[nh].a1 = 0; hit[nh].item = row->item; nh++;
			}
			x = bx - 14;
		}
	}
	if (p->drop.n && dr > 0) { /* (the list of the row's choices) */
		const XrcMenuDrop *d = &p->drop;
		int more = d->n > d->rows, k;
		float rh = 25.0f, pw = 120.0f, sc = 0.8f, ar = more ? 16.0f : 0.0f, ph = (float)d->rows * rh + 12.0f + 2.0f * ar, x0, y0, ty;
		for (k = 0; k < d->rows; k++) { float q = tw(&f18, sc, d->text[k]) + 62.0f; if (q > pw) pw = q; }
		x0 = dr + 8 - pw; y0 = dy1 + 3;
		if (y0 + ph > 634.0f) y0 = dy0 - 3 - ph >= 84.0f ? dy0 - 3 - ph : 634.0f - ph;
		if (y0 < 84.0f) y0 = 84.0f;
		if (x0 < 8.0f) x0 = 8.0f;
		rrect(&c, x0 + 3, y0 + 5, pw, ph, 6, RGB3(0, 0, 0), 150);
		rrect_(&c, x0, y0, pw, ph, 6, RGB3(34, 38, 52), RGB3(12, 13, 20), 252, 0);
		rrect_line(&c, x0, y0, pw, ph, 6, 1.2f, mixc(PINK, RGB3(255, 255, 255), 0.35f), 230);
		ty = y0 + 6 + ar;
		for (k = 0; k < d->rows; k++, ty += rh) {
			int at = d->top + k, on = at == d->cur;
			if (at == d->sel) { band(&c, x0 + 4, x0 + pw - 4, ty, rh, 0.0f, RGB3(190, 198, 216), RGB3(60, 66, 88), 235); sel_glow(&c, x0 + 4, x0 + pw - 4, ty + rh - 0.6f); }
			if (on) dot(&c, x0 + 18, ty + rh * 0.5f, 3.6f, mixc(PINK, RGB3(255, 255, 255), 0.35f), 255);
			tx(&c, &f18, x0 + 32, ty + rh * 0.5f + CAPH * sc * 0.5f, sc, d->text[k], at == d->sel || on ? RGB3(255, 255, 255) : RGB3(214, 219, 232), 1);
			if (nh < XRC_MENU_PAGE_ROWS) {
				hit[nh].x0 = (int)(c.ox + x0 * c.s); hit[nh].x1 = (int)(c.ox + (x0 + pw) * c.s);
				hit[nh].y0 = (int)(c.oy + ty * c.s); hit[nh].y1 = (int)(c.oy + (ty + rh) * c.s);
				hit[nh].cx0 = hit[nh].cx1 = hit[nh].m0 = hit[nh].m1 = hit[nh].a0 = hit[nh].a1 = 0; hit[nh].item = (short)(XRC_MENU_DROP_ITEM + at); nh++;
			}
		}
		if (more) for (k = 0; k < 2; k++) { /* (more over / under: an arrow, dim where the list ends) */
			float yc = k ? y0 + ph - 11 : y0 + 11, mx = x0 + pw * 0.5f, q = k ? 3.2f : -3.2f;
			unsigned a = (k ? d->top + d->rows < d->n : d->top > 0) ? 235 : 60;
			aaline(&c, mx - 6, yc - q, mx, yc + q, 1.7f, RGB3(255, 255, 255), a);
			aaline(&c, mx, yc + q, mx + 6, yc - q, 1.7f, RGB3(255, 255, 255), a);
			if (nh < XRC_MENU_PAGE_ROWS) {
				hit[nh].x0 = (int)(c.ox + x0 * c.s); hit[nh].x1 = (int)(c.ox + (x0 + pw) * c.s);
				hit[nh].y0 = (int)(c.oy + (yc - 10) * c.s); hit[nh].y1 = (int)(c.oy + (yc + 10) * c.s);
				hit[nh].cx0 = hit[nh].cx1 = hit[nh].m0 = hit[nh].m1 = hit[nh].a0 = hit[nh].a1 = 0; hit[nh].item = (short)(k ? XRC_MENU_DROP_DOWN : XRC_MENU_DROP_UP); nh++;
			}
		}
	}
	if (p->mouse) { /* (the game's hand at the pointer, as its own screens draw it -- or a drawn arrow) */
		float mx = ((float)p->mx - c.ox) / c.s, my = ((float)p->my - c.oy) / c.s;
		if (mx >= 0 && mx <= 1280 && my >= 0 && my <= 720) {
			float hh = 30.0f, hw = hh * 1.828f;
			if (t_hand.px) sprite(&c, &t_hand, 0, 0, 234, 128, mx - hw + 2, my - hh * 0.5f, hw, hh, 0xffffffffu, 1.0f);
			else mouse_pointer(&c, mx, my, 20.0f);
		}
	}
	xrc_menu_mouse_geom(w, h, nh, hit); /* (a mouse: which row, and where) */
}

/* ---- the achievement pop-up (xrc_ach.c, drawn by vk_d3d9.c toast_page): a panel 560 x 112 design units, the picture's
 * own size the caller's (5:1) -- a dark rounded card with a gold edge, a trophy on a gold disc, the head line, the
 * title, the description wrapped into two lines (a longer one cut with "...") ---- */
static int fit_line(const TFont *f, float sc, const char *s, float maxw, char *out, size_t n, int word) {
	/* (the most of s that fits in maxw: at a space when word, else cut with "..."; returns the characters used) */
	size_t len = strlen(s), k, best = 0;
	char b[256];
	if (tw(f, sc, s) <= maxw) { snprintf(out, n, "%s", s); return (int)len; }
	for (k = 1; k <= len && k < sizeof b - 4; k++) {
		memcpy(b, s, k); b[k] = 0;
		if (!word) { snprintf(b + k, sizeof b - k, "..."); }
		if (tw(f, sc, b) > maxw) break;
		if (!word || s[k] == ' ') best = k;
	}
	if (!best) best = k > 1 ? k - 1 : 1;
	if (best >= sizeof b - 4) best = sizeof b - 5;
	memcpy(b, s, best); b[best] = 0;
	if (!word) snprintf(b + best, sizeof b - best, "...");
	snprintf(out, n, "%s", b);
	return (int)best;
}
void xrc_theme_paint_toast(unsigned *px, int w, int h, const char *head, const char *title, const char *desc) {
	Cv c;
	char t1[128], d1[160], d2[160];
	const unsigned gold = RGB3(236, 200, 110), ink = RGB3(46, 32, 8);
	const float tx0 = 106.0f, maxw = 560.0f - tx0 - 22.0f;
	int used, two = 0;
	memset(px, 0, (size_t)w * (size_t)h * 4);
	if (!xrc_theme_ready() || w < 16 || h < 8) return;
	c.px = px; c.w = w; c.h = h; c.s = (float)h / 112.0f; c.ox = 0; c.oy = 0;
	rrect_(&c, 2, 2, 556, 108, 18, RGB3(40, 44, 62), RGB3(13, 15, 23), 240, 0);
	rrect_line(&c, 2, 2, 556, 108, 18, 1.5f, gold, 190);
	if (!head || !*head) { /* (a note of the runtime's own: a floppy disk) */
		icon_draw(px, w, h, 54 * c.s, 56 * c.s, 62 * c.s, XRC_IC_SAVE);
	} else {
	/* the trophy: a gold disc, the cup (rim, bowl, handles), its stem and foot */
	rrect_(&c, 20, 22, 68, 68, 34, RGB3(252, 220, 132), RGB3(190, 132, 36), 255, 0);
	ring(&c, 43, 46, 7.5f, 2.6f, ink, 235);
	ring(&c, 65, 46, 7.5f, 2.6f, ink, 235);
	rrect(&c, 41, 35, 26, 5, 2, ink, 240);
	rrect(&c, 42, 37, 24, 24, 11, ink, 240);
	rrect(&c, 51.5f, 58, 5, 10, 1.5f, ink, 240);
	rrect(&c, 44, 67, 20, 6, 2.5f, ink, 240);
	dot(&c, 54, 47, 3.2f, RGB3(252, 220, 132), 230);
	}
	/* the words */
	fit_line(&f28, 0.70f, title ? title : "", maxw, t1, sizeof t1, 0);
	d1[0] = d2[0] = 0;
	if (desc && *desc) {
		used = fit_line(&f18, 0.64f, desc, maxw, d1, sizeof d1, 1);
		if (desc[used]) {
			const char *rest = desc + used;
			while (*rest == ' ') rest++;
			fit_line(&f18, 0.64f, rest, maxw, d2, sizeof d2, 0);
			two = 1;
		}
	}
	tx(&c, &f18, tx0, 30, 0.6f, head ? head : "", gold, 1);
	if (!d1[0]) tx(&c, &f28, tx0, 70, 0.70f, t1, RGB3(255, 255, 255), 1);
	else {
		tx(&c, &f28, tx0, two ? 60 : 64, 0.70f, t1, RGB3(255, 255, 255), 1);
		tx(&c, &f18, tx0, two ? 82 : 90, 0.64f, d1, RGB3(196, 202, 220), 0);
		if (two) tx(&c, &f18, tx0, 100, 0.64f, d2, RGB3(196, 202, 220), 0);
	}
}
