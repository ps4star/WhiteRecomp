/* host_movie_convert.c - the streams of a movie file and their MP4s' names (host_movie_convert.h), for playing them
 * (hle_bink.c). The movies are converted to MP4 by the launcher's Convert Movies (tools/bink2mp4); the game no longer
 * converts any in the background while it runs.
 * The names are matched case-insensitively (xrc_host_ci): the .wmp's own name is the host's (hle_kernel32_io.c
 * host_path), but a copy of the game folder to a case-sensitive file system (a phone's microSD card, a Linux disk) may
 * have changed the case of the MP4s and .heads files made beside it. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "xrc_rt.h"
#include "host_movie.h"
#include "host_movie_convert.h"

/* ======================================================================== the streams of a .wmp (host_movie_convert.h) */
static int seek64(FILE *f, unsigned long long off) {
#ifdef _WIN32
	return _fseeki64(f, (long long)off, SEEK_SET);
#else
	return fseeko(f, (off_t)off, SEEK_SET);
#endif
}
/* wmp without its extension (any case): its length */
static size_t stem_len(const char *wmp) {
	size_t k = strlen(wmp);
	return k > 4 && xrc_ieq(wmp + k - 4, ".wmp") ? k - 4 : k;
}
/* the MP4s beside wmp: the offsets of the streams they are of (<name>.mp4: 16, <name>_N.mp4: N), in order */
typedef struct { size_t bl; unsigned long long *off; int n, max; } Mp4Scan;
static void mp4_one(void *ud, const char *name) {
	Mp4Scan *s = (Mp4Scan *)ud;
	const char *r = name + s->bl;
	unsigned long long o;
	char *end;
	int k;
	if (xrc_ieq(r, ".mp4")) o = 16;
	else if (r[0] == '_' && r[1] >= '0' && r[1] <= '9') {
		o = strtoull(r + 1, &end, 10);
		if (!xrc_ieq(end, ".mp4") || o <= 16) return;
	} else return;
	if (s->n == s->max) return;
	for (k = s->n; k > 0 && s->off[k - 1] > o; k--) s->off[k] = s->off[k - 1];
	s->off[k] = o;
	s->n++;
}
int host_movie_mp4s(const char *wmp, unsigned long long *off, int max) {
	char dir[1024], base[256];
	const char *sl = strrchr(wmp, '/');
	size_t sl_at, bl;
	Mp4Scan s;
	if (!sl) return 0;
	sl_at = (size_t)(sl - wmp);
	bl = stem_len(wmp) - (sl_at + 1);
	if (sl_at >= sizeof dir || bl == 0 || bl >= sizeof base) return 0;
	memcpy(dir, wmp, sl_at); dir[sl_at] = 0;
	memcpy(base, sl + 1, bl); base[bl] = 0;
	s.bl = bl; s.off = off; s.n = 0; s.max = max;
	xrc_host_dir_each(sl_at ? dir : "/", base, ".mp4", mp4_one, &s);
	return s.n;
}
#define H32(b, o) ((unsigned)(b)[o] | (unsigned)(b)[(o) + 1] << 8 | (unsigned)(b)[(o) + 2] << 16 | (unsigned)(b)[(o) + 3] << 24)
int host_movie_streams(const char *wmp, HostMovieStream *s, int max) {
	unsigned char b[0x30];
	unsigned long long off = 16;
	int n = 0;
	char p[1100], line[256];
	FILE *f = fopen(wmp, "rb");
	if (f) {
		if (fread(b, 1, 16, f) == 16 && !memcmp(b, "WMP", 3))
			while (n < max && seek64(f, off) == 0 && fread(b, 1, sizeof b, f) == sizeof b && !memcmp(b, "KB2", 3)) {
				unsigned len = H32(b, 4);
				s[n].off = off;
				s[n].frames = H32(b, 8); s[n].w = H32(b, 20); s[n].h = H32(b, 24); s[n].num = H32(b, 28); s[n].den = H32(b, 32);
				n++;
				if (!len) break;
				off += (unsigned long long)len + 8;
			}
		fclose(f);
	}
	{ /* cut down by the launcher (only the first stream's header left): the headers it kept */
		int m = 0;
		snprintf(p, sizeof p, "%s.heads", wmp);
		xrc_host_ci(p, p, sizeof p);
		if ((f = fopen(p, "r")) != 0) {
			while (m < max && fgets(line, sizeof line, f))
				if (sscanf(line, "%llu %u %u %u %u %u", &s[m].off, &s[m].frames, &s[m].w, &s[m].h, &s[m].num, &s[m].den) == 6) m++;
			fclose(f);
			if (m > n) return m;
		}
	}
	if (n) return n;
	{ /* no .wmp (or not a movie) and no .heads: the MP4s beside where it would be -- each stream's frames and rate from
	   * its MP4 (a copy of the game folder without its large .wmp files, the MP4s kept) */
		unsigned long long offs[64];
		int k, no = host_movie_mp4s(wmp, offs, max < 64 ? max : 64);
		for (k = 0; k < no; k++) {
			char mp4[1100];
			HostMovieStream *t = &s[n];
			host_movie_stream_mp4(wmp, offs[k], mp4, sizeof mp4);
			if (!host_video_info(mp4, &t->frames, &t->w, &t->h, &t->num, &t->den)) {
				xrc_log("xrc: movie: %s: no frames or rate read from it\n", mp4);
				continue;
			}
			t->off = offs[k];
			n++;
		}
		if (n) xrc_log("xrc: movie: %s is not there: %d stream%s from the MP4%s beside it\n", wmp, n, n > 1 ? "s" : "", n > 1 ? "s" : "");
	}
	return n;
}
#undef H32
void host_movie_stream_mp4(const char *wmp, unsigned long long off, char *out, unsigned long n) {
	size_t k = stem_len(wmp);
	char p[1100];
	if (off == 16) snprintf(p, sizeof p, "%.*s.mp4", (int)k, wmp);
	else snprintf(p, sizeof p, "%.*s_%llu.mp4", (int)k, wmp, off);
	xrc_host_ci(p, out, n); /* (its real name if its case differs; else as made) */
}
