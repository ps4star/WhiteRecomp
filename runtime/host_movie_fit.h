/* host_movie_fit.h - shared by the movie decoders (host_movie.c: FFmpeg's, Android's MediaCodec; host_movie_ios.c:
 * AVFoundation): a video of another size than the game's movie fitted into it, and BT.709 colours turned into the
 * BT.601 the game's movie shaders read. Packed 4:2:0 planes (w * h Y, then the quarter U and V planes). The same file
 * in the three games. */
#ifndef HOST_MOVIE_FIT_H
#define HOST_MOVIE_FIT_H
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#define HMF_UNUSED __attribute__((unused))
/* a video not the size of the game's movie (the PS3 import's 1920x1080 streams for 1280x736 Bink movies, 2026-12-05
 * #61: the top-left 1280x720 was shown -- zoomed in): resampled to the movie's width (its height kept in proportion:
 * the 16:9 picture in the top 720 rows, as the PC's own MP4s), not cropped. Separable: area-averaging when shrinking,
 * bilinear when enlarging; 14-bit weights, the horizontal pass kept at 6 more bits */
typedef struct { unsigned n, cap, *i0, *nt; int *w; unsigned maxt; } FitTaps;
static HMF_UNUSED void fit_taps(FitTaps *t, unsigned sn, unsigned dn) {
	unsigned o, k;
	double sc = (double)sn / dn;
	unsigned maxt = sc > 1 ? (unsigned)sc + 2 : 2;
	if (t->cap < dn * maxt) {
		free(t->i0); free(t->nt); free(t->w);
		t->i0 = (unsigned *)malloc(dn * sizeof *t->i0); t->nt = (unsigned *)malloc(dn * sizeof *t->nt); t->w = (int *)malloc((size_t)dn * maxt * sizeof *t->w);
		t->cap = t->i0 && t->nt && t->w ? dn * maxt : 0;
		if (!t->cap) return;
	}
	t->n = dn; t->maxt = maxt;
	for (o = 0; o < dn; o++) {
		int *w = t->w + (size_t)o * maxt, sum = 0;
		if (sc > 1) { /* (area: the source pixels the output pixel covers, by how much) */
			double l = o * sc, r = (o + 1) * sc;
			unsigned a = (unsigned)l, e = (unsigned)r;
			if (e >= sn) e = sn - 1;
			if (e - a + 1 > maxt) e = a + maxt - 1;
			t->i0[o] = a; t->nt[o] = e - a + 1;
			for (k = a; k <= e; k++) {
				double lo = k > l ? k : l, hi = k + 1 < r ? k + 1 : r;
				w[k - a] = hi > lo ? (int)((hi - lo) / sc * 16384 + 0.5) : 0;
				sum += w[k - a];
			}
		} else { /* (bilinear) */
			double c = (o + 0.5) * sc - 0.5;
			int a = (int)(c < 0 ? 0 : c);
			double f = c - a;
			if (a >= (int)sn - 1) { a = (int)sn - 1; f = 0; }
			t->i0[o] = (unsigned)a; t->nt[o] = a + 1 < (int)sn ? 2 : 1;
			w[0] = (int)((1 - f) * 16384 + 0.5);
			if (t->nt[o] == 2) w[1] = 16384 - w[0]; else w[0] = 16384;
			sum = 16384;
		}
		if (sum != 16384) w[t->nt[o] - 1] += 16384 - sum; /* (the rounding: the weights add up exactly) */
	}
}
typedef struct { FitTaps tx, ty; unsigned short *tmp; size_t tmp_n; } Fit;
/* one plane sw x sh (pitch sp) resampled to tw x th at column ox of a dw x dh plane; the rest filled with fill */
static HMF_UNUSED void plane_fit(Fit *ft, unsigned char *dst, unsigned dw, unsigned dh, unsigned ox, unsigned tw, unsigned th, const unsigned char *src, int sp, unsigned sw, unsigned sh, int fill) {
	unsigned x, y, k;
	if (ox + tw > dw) tw = dw - ox;
	if (th > dh) th = dh;
	if ((size_t)sh * tw > ft->tmp_n) { free(ft->tmp); ft->tmp = (unsigned short *)malloc((size_t)sh * tw * sizeof *ft->tmp); ft->tmp_n = ft->tmp ? (size_t)sh * tw : 0; }
	fit_taps(&ft->tx, sw, tw); fit_taps(&ft->ty, sh, th);
	if (!ft->tmp || !ft->tx.cap || !ft->ty.cap || !tw || !th) { memset(dst, fill, (size_t)dw * dh); return; }
	for (y = 0; y < sh; y++) { /* (horizontal: each source row to tw, x 64) */
		const unsigned char *r = src + (ptrdiff_t)y * sp;
		unsigned short *o = ft->tmp + (size_t)y * tw;
		for (x = 0; x < tw; x++) {
			const int *w = ft->tx.w + (size_t)x * ft->tx.maxt;
			const unsigned char *p = r + ft->tx.i0[x];
			int a = 0;
			for (k = 0; k < ft->tx.nt[x]; k++) a += w[k] * p[k];
			o[x] = (unsigned short)((a + (1 << 7)) >> 8);
		}
	}
	for (y = 0; y < dh; y++) { /* (vertical, into place) */
		unsigned char *o = dst + (size_t)y * dw;
		if (y >= th) { memset(o, fill, dw); continue; }
		memset(o, fill, ox);
		memset(o + ox + tw, fill, dw - ox - tw);
		{
			const int *w = ft->ty.w + (size_t)y * ft->ty.maxt;
			const unsigned short *c = ft->tmp + (size_t)ft->ty.i0[y] * tw;
			unsigned n = ft->ty.nt[y];
			for (x = 0; x < tw; x++) {
				int a = 0;
				for (k = 0; k < n; k++) a += w[k] * c[(size_t)k * tw + x];
				a = ((a >> 14) + 32) >> 6;
				o[ox + x] = (unsigned char)(a > 255 ? 255 : a);
			}
		}
	}
}
static HMF_UNUSED void fit_free(Fit *ft) { free(ft->tx.i0); free(ft->tx.nt); free(ft->tx.w); free(ft->ty.i0); free(ft->ty.nt); free(ft->ty.w); free(ft->tmp); memset(ft, 0, sizeof *ft); }
/* where a sw x sh video goes in the w x h movie: its width w and the height in proportion (fit to h if that is more),
 * centred across, at the top; 0: as it is (the PC's own size, w x <= h -- cropped / filled as before) */
static HMF_UNUSED int fit_box(unsigned w, unsigned h, unsigned sw, unsigned sh, unsigned *ox, unsigned *tw, unsigned *th) {
	if (!sw || !sh || (sw == w && sh <= h)) return 0;
	*tw = w; *th = (unsigned)(((unsigned long long)w * sh + sw / 2) / sw) & ~1u;
	if (*th > h || !*th) { *th = h & ~1u; *tw = (unsigned)(((unsigned long long)h * sw + sh / 2) / sh) & ~1u; if (*tw > w) *tw = w & ~1u; }
	*ox = ((w - *tw) / 2) & ~1u;
	return *tw > 0 && *th > 0;
}

/* a BT.709 frame (packed 4:2:0, limited range) to BT.601 in place: the game's movie shaders read BT.601 (Bink 2's and
 * tools/bink2mp4's MP4s are); the PS3's movies (the launcher's PS3 import, ps3movies.odin) are H.264 tagged BT.709, copied
 * as they are. Per 2x2 block, from its chroma: Y += 0.0993 Cb + 0.1917 Cr (the chroma's 224 steps to the luma's 219),
 * Cb' = 0.9899 Cb - 0.1107 Cr, Cr' = -0.0725 Cb + 0.9834 Cr (Q12) */
static HMF_UNUSED void yuv709_to_601(unsigned char *p, unsigned w, unsigned h) {
	unsigned char *u = p + (size_t)w * h, *v = u + (size_t)(w / 2) * (h / 2);
	unsigned x, y;
	for (y = 0; y < h / 2; y++)
		for (x = 0; x < w / 2; x++) {
			size_t c = (size_t)y * (w / 2) + x;
			int cb = u[c] - 128, cr = v[c] - 128, dy = (407 * cb + 785 * cr + (1 << 11)) >> 12, k;
			int nb = 128 + ((4054 * cb - 453 * cr + (1 << 11)) >> 12), nr = 128 + ((-297 * cb + 4028 * cr + (1 << 11)) >> 12);
			u[c] = (unsigned char)(nb < 0 ? 0 : nb > 255 ? 255 : nb);
			v[c] = (unsigned char)(nr < 0 ? 0 : nr > 255 ? 255 : nr);
			for (k = 0; k < 4; k++) {
				unsigned char *py = p + (size_t)(2 * y + (unsigned)(k >> 1)) * w + 2 * x + (unsigned)(k & 1);
				int ny = *py + dy;
				*py = (unsigned char)(ny < 0 ? 0 : ny > 255 ? 255 : ny);
			}
		}
}

/* a packed 4:2:0 frame of sw x sh (even) into the w x h movie at the place fit_box gave (ox, tw x th) */
static HMF_UNUSED void fit_frame(Fit *ft, unsigned char *dst, unsigned w, unsigned h, const unsigned char *src, unsigned sw, unsigned sh, unsigned ox, unsigned tw, unsigned th) {
	const unsigned char *su = src + (size_t)sw * sh, *sv = su + (size_t)(sw / 2) * (sh / 2);
	plane_fit(ft, dst, w, h, ox, tw, th, src, (int)sw, sw, sh, 16);
	plane_fit(ft, dst + (size_t)w * h, w / 2, h / 2, ox / 2, tw / 2, th / 2, su, (int)(sw / 2), sw / 2, sh / 2, 128);
	plane_fit(ft, dst + (size_t)w * h + (size_t)(w / 2) * (h / 2), w / 2, h / 2, ox / 2, tw / 2, th / 2, sv, (int)(sw / 2), sw / 2, sh / 2, 128);
}
#endif
