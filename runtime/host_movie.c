/* host_movie.c - MP4 decoding with FFmpeg's libraries (LGPL 2.1 or later; prebuilt static libraries and their
 * provenance in third_party/ffmpeg); on Android with the system's MediaCodec instead. Used by hle_bink.c for the converted movies: H.264 4:2:0 video (already in the
 * game's YUV: BT.601 limited range, copied unchanged) and AAC 5.1 audio. */
#include <stdio.h>
#include "xrc_env.h" /* (the environment: xrc_getenv / xrc_setenv) */
#include <stdlib.h>
#include <string.h>
#ifdef XRC_NO_MOVIES
/* -DXRC_NO_MOVIES (a build without a decoder): no movie opens, the game goes on without them */
#include "host_movie.h"
#include <pthread.h>
int xrc_thread_big(pthread_t *t, void *(*fn)(void *), void *arg); /* (xrc_thread.c: a 16 MB stack) */
HostVideo *host_video_open(const char *path, unsigned w, unsigned h) {
	static int said;
	(void)w; (void)h;
	if (!said++) xrc_log("xrc: movies: this build plays none (%s skipped)\n", path);
	return 0;
}
int host_video_next(HostVideo *v, unsigned char *dst) { (void)v; (void)dst; return 0; }
void host_video_close(HostVideo *v) { (void)v; }
int host_video_info(const char *path, unsigned *frames, unsigned *w, unsigned *h, unsigned *num, unsigned *den) { (void)path; (void)frames; (void)w; (void)h; (void)num; (void)den; return 0; }
int host_video_rate(HostVideo *v, unsigned *num, unsigned *den, unsigned *frames) { (void)v; (void)num; (void)den; (void)frames; return 0; }
HostAudioSrc *host_audio_src_open(const char *path, unsigned rate, unsigned channels) { (void)path; (void)rate; (void)channels; return 0; }
unsigned host_audio_src_read(HostAudioSrc *a, short *dst, unsigned max) { (void)a; (void)dst; (void)max; return 0; }
void host_audio_src_close(HostAudioSrc *a) { (void)a; }
#elif defined(__ANDROID__)
/* Android: the system's own decoders (MediaCodec, through the NDK's libmediandk: hardware where the device has it), the
 * file read by MediaExtractor -- no FFmpeg. Video is decoded into an AImageReader's surface (YUV_420_888: its planes
 * read directly, U / V planar or interleaved), not into byte buffers: for those Android converts every frame on its
 * own thread, which on BlueStacks held the movies to 7 fps. XRC_MOVIE_BYTE_BUFFERS=1: byte buffers (A/B; also the
 * fallback when no reader can be made) -- 4:2:0 planar (I420) or semi-planar (NV12) with the codec's row stride and
 * plane height. Audio: 16-bit PCM, 5.1 asked for (the AAC decoder downmixes to stereo unless told the channel count
 * it may give). */
#include <fcntl.h>
#include <media/NdkImageReader.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaExtractor.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "host_movie.h"
#include "xrc_apkfs.h" /* (a movie in the app's APKs: a range of one) */
#include "host_movie_fit.h" /* (another size fitted into the movie; BT.709 to BT.601) */
#include <pthread.h>
int xrc_thread_big(pthread_t *t, void *(*fn)(void *), void *arg); /* (xrc_thread.c: a 16 MB stack) */
void xrc_android_bg_thread(const char *what); /* (xrc_android.c: on the background cores) */

typedef struct {
	AMediaExtractor *ex;
	AMediaCodec *codec;
	AImageReader *ir;  /* (video: decoded into its surface) */
	size_t track;      /* (the extractor's track decoded) */
	int fd, in_eos, out_eos;
	/* the output buffer being read (index >= 0) */
	ssize_t ob;
	AMediaCodecBufferInfo info;
} MDec;
static void mdec_close(MDec *d) {
	if (d->codec) { if (d->ob >= 0) AMediaCodec_releaseOutputBuffer(d->codec, (size_t)d->ob, 0); AMediaCodec_stop(d->codec); AMediaCodec_delete(d->codec); }
	if (d->ex) AMediaExtractor_delete(d->ex);
	if (d->ir) AImageReader_delete(d->ir);
	if (d->fd >= 0) close(d->fd);
	memset(d, 0, sizeof *d);
	d->fd = -1; d->ob = -1;
}
/* a movie file opened for MediaExtractor: its descriptor (the caller's to close), the data's offset and size -- a file of
 * its own, or a range of one of the app's APKs (the game's files in the app: xrc_apkfs.c) */
static int movie_fd(const char *path, long long *off, long long *size) {
	struct stat st;
	int afd, fd;
	if (xrc_apkfs_find(path, &afd, off, size)) return dup(afd);
	if ((fd = open(path, O_RDONLY)) < 0) return -1;
	if (fstat(fd, &st) != 0) { close(fd); return -1; }
	*off = 0;
	*size = (long long)st.st_size;
	return fd;
}
/* the first track of path whose type starts with kind ("video/", "audio/"), its decoder started */
static int mdec_open(MDec *d, const char *path, const char *kind) {
	long long off, size;
	size_t k, n;
	memset(d, 0, sizeof *d);
	d->fd = -1; d->ob = -1;
	if ((d->fd = movie_fd(path, &off, &size)) < 0) return 0;
	if (!(d->ex = AMediaExtractor_new()) || AMediaExtractor_setDataSourceFd(d->ex, d->fd, off, size) != AMEDIA_OK) return 0;
	n = AMediaExtractor_getTrackCount(d->ex);
	for (k = 0; k < n; k++) {
		AMediaFormat *f = AMediaExtractor_getTrackFormat(d->ex, k);
		const char *mime = 0;
		int ok = 0;
		if (f && AMediaFormat_getString(f, AMEDIAFORMAT_KEY_MIME, &mime) && mime && !strncmp(mime, kind, strlen(kind))) {
			AMediaExtractor_selectTrack(d->ex, k);
			d->track = k;
			if ((d->codec = AMediaCodec_createDecoderByType(mime))) {
				ANativeWindow *surf = 0;
				if (kind[0] == 'v') {
					int32_t w = 0, h = 0;
					const char *e = xrc_getenv("XRC_MOVIE_BYTE_BUFFERS");
					AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_WIDTH, &w); AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_HEIGHT, &h);
					/* (byte buffers by default on real devices -- the ARM ones: Samsung's Exynos decoder writes its images in a
					 * layout of its own, mostly green when read as YUV 4:2:0, with row strides 4x too big; images on the x86
					 * emulators, BlueStacks, where byte buffers cost the decoder's own thread 7 fps) */
#if defined(__x86_64__) || defined(__i386__)
					int bytes = e && atoi(e);
#else
					int bytes = !(e && !atoi(e));
#endif
					if (!bytes && w > 0 && h > 0 &&
					    AImageReader_newWithUsage(w, h, AIMAGE_FORMAT_YUV_420_888, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, 6, &d->ir) /* (VSLOTS held by the readers + the one arriving) */ == AMEDIA_OK &&
					    AImageReader_getWindow(d->ir, &surf) != AMEDIA_OK)
						surf = 0;
					if (!surf && d->ir) { AImageReader_delete(d->ir); d->ir = 0; }
					if (!surf) AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_COLOR_FORMAT, 0x7f420888); /* (COLOR_FormatYUV420Flexible) */
				} else AMediaFormat_setInt32(f, "aac-max-output-channel_count", 6);
				ok = AMediaCodec_configure(d->codec, f, surf, 0, 0) == AMEDIA_OK && AMediaCodec_start(d->codec) == AMEDIA_OK;
				if (ok && kind[0] == 'v') xrc_log("xrc: movie: video decoded %s\n", surf ? "into an image reader" : "into byte buffers");
			}
		}
		if (f) AMediaFormat_delete(f);
		if (d->codec) return ok;
	}
	return 0;
}
/* the next output buffer (d->ob; the previous one handed back first); *fmt_changed: its format changed before it.
 * 0 at the end or on an error */
static int mdec_next(MDec *d, int *fmt_changed) {
	if (d->ob >= 0) { AMediaCodec_releaseOutputBuffer(d->codec, (size_t)d->ob, 0); d->ob = -1; }
	for (;;) {
		ssize_t o;
		if (d->out_eos) return 0;
		if (!d->in_eos) { /* (feed it whatever input it has room for) */
			ssize_t ib = AMediaCodec_dequeueInputBuffer(d->codec, 2000);
			if (ib >= 0) {
				size_t cap;
				uint8_t *buf = AMediaCodec_getInputBuffer(d->codec, (size_t)ib, &cap);
				ssize_t got = buf ? AMediaExtractor_readSampleData(d->ex, buf, cap) : -1;
				if (got < 0) { AMediaCodec_queueInputBuffer(d->codec, (size_t)ib, 0, 0, 0, AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM); d->in_eos = 1; }
				else {
					AMediaCodec_queueInputBuffer(d->codec, (size_t)ib, 0, (size_t)got, (uint64_t)AMediaExtractor_getSampleTime(d->ex), 0);
					AMediaExtractor_advance(d->ex);
				}
			}
		}
		o = AMediaCodec_dequeueOutputBuffer(d->codec, &d->info, d->in_eos ? 20000 : 2000);
		if (o >= 0) {
			if (d->info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) d->out_eos = 1;
			if (d->info.size <= 0 && !d->ir) { AMediaCodec_releaseOutputBuffer(d->codec, (size_t)o, 0); continue; } /* (a surface's buffers may say 0) */
			if (d->ir && (d->info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) && d->info.size <= 0) { AMediaCodec_releaseOutputBuffer(d->codec, (size_t)o, 0); return 0; }
			d->ob = o;
			return 1;
		}
		if (o == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) { *fmt_changed = 1; continue; }
		if (o == AMEDIACODEC_INFO_TRY_AGAIN_LATER || o == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) continue;
		return 0; /* (an error) */
	}
}
static int32_t fmt_int(AMediaFormat *f, const char *key, int32_t def) { int32_t v; return f && AMediaFormat_getInt32(f, key, &v) ? v : def; }

/* ============================================================================================ video */
/* Reading an image's planes (its lock) can take longer than a frame: 36 ms for 1280x720 on BlueStacks, which copies
 * it back from the host's GPU. So images are read on worker threads (XRC_MOVIE_READERS, 2; 0: on the caller's), a few
 * frames in flight, handed out in order. */
#define VSLOTS 3
typedef struct { AImage *img; unsigned char *buf; unsigned seq; int st; } VSlot; /* st: 0 free, 1 to read, 2 reading, 3 read, 4 failed */
struct HostVideo {
	char path[1024]; /* (host_video_rate) */
	MDec d;
	unsigned w, h;
	int32_t cf, fw, fh, stride, slice, cl, ct;
	int warned, warned_layout, fit_said;
	int bt709; /* (the decoder says its frames are BT.709 -- the PS3 import's: turned into BT.601) */
	/* the planes as the decoder describes them (its output format's "image-data", a MediaImage2): mi set, Y U V at
	 * po[k] in its buffers, pc[k] bytes a pixel, pr[k] a row. Without it, a flexible format's layout is guessed from
	 * its bytes: nv 1 = U and V interleaved (NV12: Qualcomm), 0 = planar (I420: Exynos), -1 = not known yet */
	int mi, nv, said_nv;
	size_t po[3];
	int32_t pc[3], pr[3];
	/* the readers */
	int nwork, quit, eos;
	pthread_t work[4];
	pthread_mutex_t mu;
	pthread_cond_t cv;
	VSlot slot[VSLOTS];
	unsigned seq_in, seq_out;
};
static void *video_reader(void *arg);
static void video_format(HostVideo *v) {
	AMediaFormat *f = AMediaCodec_getOutputFormat(v->d.codec);
	v->cf = fmt_int(f, AMEDIAFORMAT_KEY_COLOR_FORMAT, 19);
	v->fw = fmt_int(f, AMEDIAFORMAT_KEY_WIDTH, (int32_t)v->w); v->fh = fmt_int(f, AMEDIAFORMAT_KEY_HEIGHT, (int32_t)v->h);
	v->stride = fmt_int(f, AMEDIAFORMAT_KEY_STRIDE, v->fw); v->slice = fmt_int(f, "slice-height", v->fh);
	if (v->stride < v->fw) v->stride = v->fw;
	if (v->slice < v->fh) v->slice = v->fh;
	v->cl = fmt_int(f, "crop-left", 0); v->ct = fmt_int(f, "crop-top", 0);
	if (fmt_int(f, "crop-right", -1) >= 0) v->fw = fmt_int(f, "crop-right", 0) - v->cl + 1;
	if (fmt_int(f, "crop-bottom", -1) >= 0) v->fh = fmt_int(f, "crop-bottom", 0) - v->ct + 1;
	/* (2026-11-22: phones with a Qualcomm decoder showed the movies in black and white -- COLOR_FormatYUV420Flexible
	 * in byte buffers is I420 from Samsung's Exynos decoder but NV12 from Qualcomm's, and it was read as I420. The
	 * decoder's own plane description says which: MediaImage2 -- type (1 YUV), planes, width, height, bit depth,
	 * allocated depth, then per plane offset, column step, row step, horizontal / vertical subsampling) */
	v->mi = 0; v->nv = -1;
	{
		void *p = 0;
		size_t n = 0;
		if (f && AMediaFormat_getBuffer(f, "image-data", &p, &n) && p && n >= 104) {
			const uint32_t *m = (const uint32_t *)p;
			int k, ok = m[0] == 1 && m[1] >= 3 && m[4] == 8 && m[5] == 8;
			for (k = 0; k < 3 && ok; k++) {
				const uint32_t *pl = m + 6 + 5 * k;
				unsigned sub = k ? 2 : 1;
				ok = (int32_t)pl[1] >= 1 && (int32_t)pl[1] <= 4 && (int32_t)pl[2] >= (int32_t)(((unsigned)v->fw + sub - 1) / sub) && pl[3] == sub && pl[4] == sub;
				v->po[k] = pl[0]; v->pc[k] = (int32_t)pl[1]; v->pr[k] = (int32_t)pl[2];
			}
			v->mi = ok;
			if (ok) xrc_log("xrc: movie: the decoder's planes: Y at %u (step %d, row %d), U at %u (step %d, row %d), V at %u (step %d, row %d)\n",
			                (unsigned)v->po[0], v->pc[0], v->pr[0], (unsigned)v->po[1], v->pc[1], v->pr[1], (unsigned)v->po[2], v->pc[2], v->pr[2]);
			else xrc_log("xrc: movie: the decoder's plane description is not 8-bit 4:2:0 YUV: not used\n");
		}
	}
	if (fmt_int(f, "color-standard", 0) == 1) v->bt709 = 1;
	if (f) AMediaFormat_delete(f);
	xrc_log("xrc: movie: decoding %dx%d, color format %d, stride %d, plane height %d%s\n", v->fw, v->fh, v->cf, v->stride, v->slice, v->bt709 ? ", BT.709" : "");
}
/* (host_movie.h) the video track's samples counted (MediaExtractor reads only the MP4's index for it), its size and
 * the rate from the first and last sample times */
int host_video_info(const char *path, unsigned *frames, unsigned *w, unsigned *h, unsigned *num, unsigned *den) {
	long long off = 0, size = 0;
	AMediaExtractor *ex = 0;
	int fd = movie_fd(path, &off, &size), ok = 0;
	size_t k, n;
	if (fd < 0) return 0;
	if (!(ex = AMediaExtractor_new()) || AMediaExtractor_setDataSourceFd(ex, fd, off, size) != AMEDIA_OK) goto out;
	n = AMediaExtractor_getTrackCount(ex);
	for (k = 0; k < n && !ok; k++) {
		AMediaFormat *f = AMediaExtractor_getTrackFormat(ex, k);
		const char *mime = 0;
		int32_t fw = 0, fh = 0;
		if (f && AMediaFormat_getString(f, AMEDIAFORMAT_KEY_MIME, &mime) && mime && !strncmp(mime, "video/", 6)) {
			int64_t t0 = -1, t1 = -1, t;
			unsigned c = 0;
			AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_WIDTH, &fw); AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_HEIGHT, &fh);
			AMediaExtractor_selectTrack(ex, k);
			while ((t = AMediaExtractor_getSampleTime(ex)) >= 0 && c < 1000000u) {
				if (t0 < 0 || t < t0) t0 = t;
				if (t > t1) t1 = t;
				c++;
				if (!AMediaExtractor_advance(ex)) break;
			}
			if (c > 1 && t1 > t0 && fw > 0 && fh > 0) {
				*frames = c; *w = (unsigned)fw; *h = (unsigned)fh;
				*num = (unsigned)(((unsigned long long)(c - 1) * 1000000000ull + (unsigned long long)(t1 - t0) / 2) / (unsigned long long)(t1 - t0));
				*den = 1000; /* (frames a second x 1000) */
				ok = 1;
			}
		}
		if (f) AMediaFormat_delete(f);
	}
out:
	if (ex) AMediaExtractor_delete(ex);
	close(fd);
	return ok;
}
HostVideo *host_video_open(const char *path, unsigned w, unsigned h) {
	HostVideo *v = (HostVideo *)calloc(1, sizeof *v);
	if (!v) return 0;
	v->w = w; v->h = h;
	snprintf(v->path, sizeof v->path, "%s", path);
	if (!mdec_open(&v->d, path, "video/")) {
		xrc_log("xrc: movie: cannot decode the video of %s\n", path);
		mdec_close(&v->d);
		free(v);
		return 0;
	}
	{ /* (the colour standard the MP4 gives: COLOR_STANDARD_BT709 = 1) */
		AMediaFormat *f = AMediaExtractor_getTrackFormat(v->d.ex, v->d.track);
		if (fmt_int(f, "color-standard", 0) == 1) v->bt709 = 1;
		if (f) AMediaFormat_delete(f);
	}
	if (!v->d.ir) video_format(v);
	else {
		const char *e = xrc_getenv("XRC_MOVIE_READERS");
		int n = e ? atoi(e) : 2, k;
		if (n > 4) n = 4;
		pthread_mutex_init(&v->mu, 0);
		pthread_cond_init(&v->cv, 0);
		for (k = 0; k < VSLOTS && n > 0; k++) if (!(v->slot[k].buf = (unsigned char *)malloc((size_t)w * h * 3 / 2))) n = 0;
		for (k = 0; k < n; k++) if (xrc_thread_big(&v->work[k], video_reader, v) == 0) v->nwork++;
	}
	return v;
}
/* (host_movie.h) the rate and frames from the MP4's index (host_video_info above) */
int host_video_rate(HostVideo *v, unsigned *num, unsigned *den, unsigned *frames) {
	unsigned w, h;
	return v && v->path[0] && host_video_info(v->path, frames, &w, &h, num, den);
}
/* one plane (sw x sh, at src: pitch sp, step bytes between samples) into a packed dw x dh one, cropped / filled */
/* one plane copied (sw x sh at src, sp bytes a row, step bytes a pixel) into dw x dh at dst, the rest filled; end (0: none)
 * is where the source's memory ends -- nothing at or past it is read (a real device's planes end exactly on their last
 * pixel, often at a page's end) */
static void plane_b(unsigned char *dst, unsigned dw, unsigned dh, const unsigned char *src, size_t sp, int step, unsigned sw, unsigned sh, int fill, const unsigned char *end) {
	unsigned y, x, cw = sw < dw ? sw : dw;
	for (y = 0; y < dh; y++) {
		unsigned char *o = dst + (size_t)y * dw;
		if (y < sh && cw) {
			const unsigned char *r = src + y * sp;
			size_t need = (size_t)(cw - 1) * step + 1, got = need;
			unsigned n = cw;
			if (end) { got = r < end ? (size_t)(end - r) : 0; if (got > need) got = need; n = got ? (unsigned)((got - 1) / step + 1) : 0; }
			if (step == 1) memcpy(o, r, n);
			else if (need <= 8192) { /* (the row read whole: see video_image) */
				unsigned char row[8192];
				memcpy(row, r, got);
				for (x = 0; x < n; x++) o[x] = row[(size_t)x * step];
			} else for (x = 0; x < n; x++) o[x] = r[(size_t)x * step];
			if (n < dw) memset(o + n, fill, dw - n);
		} else memset(o, fill, dw);
	}
}
static void plane(unsigned char *dst, unsigned dw, unsigned dh, const unsigned char *src, size_t sp, int step, unsigned sw, unsigned sh, int fill) {
	plane_b(dst, dw, dh, src, sp, step, sw, sh, fill, 0);
}
/* the frame in output buffer d.ob, rendered into the image reader: its image (0: none came) */
static AImage *video_acquire(HostVideo *v) {
	AImage *img = 0;
	int k;
	AMediaCodec_releaseOutputBuffer(v->d.codec, (size_t)v->d.ob, 1);
	v->d.ob = -1;
	for (k = 0; k < 500; k++) { /* (it arrives in the reader's queue a little later: up to 0.5 s) */
		media_status_t st = AImageReader_acquireNextImage(v->d.ir, &img);
		if (st == AMEDIA_OK) return img;
		if (st != AMEDIA_IMGREADER_NO_BUFFER_AVAILABLE) break;
		usleep(1000);
	}
	if (!v->warned++) xrc_log("xrc: movie: no image from the decoder\n");
	return 0;
}
/* an image's planes into dst (w * h Y, then the quarter U and V planes); the image deleted */
static int image_copy_to(HostVideo *v, AImage *img, unsigned char *dst, unsigned w, unsigned h) {
	AImageCropRect cr;
	int k, ok = 1;
	unsigned fw, fh;
	if (AImage_getCropRect(img, &cr) != AMEDIA_OK) { cr.left = cr.top = 0; AImage_getWidth(img, &cr.right); AImage_getHeight(img, &cr.bottom); }
	fw = (unsigned)(cr.right - cr.left); fh = (unsigned)(cr.bottom - cr.top);
	{ /* U and V interleaved in one plane (NV12 / NV21: pixel stride 2, one byte apart): its rows read once, whole (the
	   * image's memory can be slow to read -- uncached on BlueStacks), and split */
		uint8_t *pu = 0, *pv = 0;
		int lu, lv, rs = 0, psu = 0, psv = 0;
		if (AImage_getPlaneData(img, 1, &pu, &lu) == AMEDIA_OK && AImage_getPlaneData(img, 2, &pv, &lv) == AMEDIA_OK &&
		    AImage_getPlanePixelStride(img, 1, &psu) == AMEDIA_OK && AImage_getPlanePixelStride(img, 2, &psv) == AMEDIA_OK &&
		    AImage_getPlaneRowStride(img, 1, &rs) == AMEDIA_OK && psu == 2 && psv == 2 && (pv == pu + 1 || pu == pv + 1)) {
			unsigned cw = (fw + 1) / 2, ch = (fh + 1) / 2, dw = w / 2, dh = h / 2, yy, x, n = cw < dw ? cw : dw;
			unsigned char *ou = dst + w * h, *ov = ou + dw * dh, row[4096];
			const uint8_t *base = (pu < pv ? pu : pv) + (size_t)(cr.top >> 1) * (size_t)rs + (size_t)(cr.left & ~1);
			int vfirst = pv < pu;
			/* (the plane's end: its last row is one byte short of 2 x width -- it ends on the last V or U -- and a whole row
			 * read there runs off the mapping on real devices) */
			const uint8_t *end = pu + lu > pv + lv ? pu + lu : pv + lv;
			if (n * 2 <= sizeof row) {
				uint8_t *py = 0;
				int ly, rsy = 0;
				if (AImage_getPlaneData(img, 0, &py, &ly) != AMEDIA_OK || AImage_getPlaneRowStride(img, 0, &rsy) != AMEDIA_OK || !py) goto planes;
				{ /* (some decoders -- Samsung's Exynos on the S24 FE -- report a row stride several times too big, and lengths to
				   * match: the planes' real places decide. The luma rows must fit before the chroma plane starts; the stride is
				   * halved until they do, and the chroma's by the same factor) */
					const uint8_t *c0 = pu < pv ? pu : pv;
					int r0 = rsy;
					if (c0 > py)
						while (rsy / 2 >= (int)fw && (size_t)rsy * (fh - 1) + fw > (size_t)(c0 - py)) rsy /= 2;
					if (rsy != r0) {
						rs = (int)((long long)rs * rsy / r0);
						if (rs < (int)(cw * 2)) rs = (int)(cw * 2);
						ly = (int)(c0 - py);
						base = c0 + (size_t)(cr.top >> 1) * (size_t)rs + (size_t)(cr.left & ~1);
						{ const uint8_t *ce = base + (size_t)rs * (ch - 1) + n * 2 - 1; if (ce < end) end = ce; }
						if (!v->warned_layout) xrc_log("xrc: movie: the decoder's row stride %d is too big for where its planes are: %d used\n", r0, rsy);
					}
				}
				if (!v->warned_layout++)
					xrc_log("xrc: movie: decoder image %dx%d crop %d,%d-%d,%d; Y %p len %d stride %d; U %p len %d; V %p len %d; chroma stride %d\n",
					        (int)fw, (int)fh, cr.left, cr.top, cr.right, cr.bottom, (void *)py, ly, rsy, (void *)pu, lu, (void *)pv, lv, rs);
				plane_b(dst, w, h, py + (size_t)cr.top * (size_t)rsy + (size_t)cr.left, (size_t)rsy, 1, fw, fh, 16, py + ly);
				for (yy = 0; yy < dh; yy++) {
					unsigned char *a = ou + (size_t)yy * dw, *c = ov + (size_t)yy * dw;
					if (yy < ch) {
						const uint8_t *src = base + (size_t)yy * (size_t)rs;
						size_t got = src < end ? (size_t)(end - src) : 0;
						if (got > n * 2) got = n * 2;
						memcpy(row, src, got);
						if (got < n * 2) memset(row + got, 128, n * 2 - got);
						for (x = 0; x < n; x++) { a[x] = row[2 * x + vfirst]; c[x] = row[2 * x + !vfirst]; }
					} else x = 0;
					if (x < dw) { memset(a + x, 128, dw - x); memset(c + x, 128, dw - x); }
				}
				AImage_delete(img);
				return 1;
			}
		}
	}
planes: {
		uint8_t *data[3] = {0, 0, 0};
		int len[3], rs[3], ps[3];
		for (k = 0; k < 3 && ok; k++)
			if (AImage_getPlaneData(img, k, &data[k], &len[k]) != AMEDIA_OK || AImage_getPlaneRowStride(img, k, &rs[k]) != AMEDIA_OK ||
			    AImage_getPlanePixelStride(img, k, &ps[k]) != AMEDIA_OK || !data[k])
				ok = 0;
		for (k = 0; k < 3 && ok; k++) {
			int sub = k ? 1 : 0;
			unsigned dw = sub ? w / 2 : w, dh = sub ? h / 2 : h;
			unsigned char *o = dst + (k == 0 ? 0 : k == 1 ? w * h : w * h + (w / 2) * (h / 2));
			const uint8_t *d0 = data[k] + (size_t)(cr.top >> sub) * (size_t)rs[k] + (size_t)(cr.left >> sub) * (size_t)ps[k];
			plane_b(o, dw, dh, d0, (size_t)rs[k], ps[k], sub ? (fw + 1) / 2 : fw, sub ? (fh + 1) / 2 : fh, sub ? 128 : 16, data[k] + len[k]);
		}
	}
	AImage_delete(img);
	if (!ok && !v->warned++) xrc_log("xrc: movie: the decoder's image has no readable planes\n");
	return ok;
}
/* (the frame's size: its crop) */
static void image_size(AImage *img, unsigned *fw, unsigned *fh) {
	AImageCropRect cr;
	if (AImage_getCropRect(img, &cr) != AMEDIA_OK) { cr.left = cr.top = 0; AImage_getWidth(img, &cr.right); AImage_getHeight(img, &cr.bottom); }
	*fw = (unsigned)(cr.right - cr.left); *fh = (unsigned)(cr.bottom - cr.top);
}
/* a frame of another size than the movie's -- the PS3 import's 1920x1080 -- decoded at its own size, then fitted
 * (host_movie_fit.h: as FFmpeg's path does, not cropped to its top-left corner); BT.709 ones to BT.601 */
static int fit_out(HostVideo *v, unsigned sw, unsigned sh, unsigned char *dst, unsigned char **tmp, unsigned *tw_, unsigned *th_, unsigned *ox_, int *fit) {
	unsigned ox, tw, th;
	*fit = fit_box(v->w, v->h, sw, sh, &ox, &tw, &th) && !xrc_getenv("XRC_MOVIE_NO_FIT");
	*tmp = dst;
	if (!*fit) return 1;
	sw = (sw + 1) & ~1u; sh = (sh + 1) & ~1u;
	if (!(*tmp = (unsigned char *)malloc((size_t)sw * sh * 3 / 2))) { *fit = 0; *tmp = dst; return 1; }
	if (!v->fit_said++) xrc_log("xrc: movie: the video is %ux%u, the movie %ux%u: scaled to %ux%u\n", sw, sh, v->w, v->h, tw, th);
	*tw_ = tw; *th_ = th; *ox_ = ox;
	return 1;
}
static void fit_done(HostVideo *v, unsigned char *dst, unsigned char *tmp, unsigned sw, unsigned sh, unsigned ox, unsigned tw, unsigned th, int fit, int got) {
	if (fit) {
		if (got) {
			Fit ft;
			memset(&ft, 0, sizeof ft);
			fit_frame(&ft, dst, v->w, v->h, tmp, (sw + 1) & ~1u, (sh + 1) & ~1u, ox, tw, th);
			fit_free(&ft);
		}
		free(tmp);
	}
	if (got && v->bt709 && !xrc_getenv("XRC_MOVIE_NO_709")) yuv709_to_601(dst, v->w, v->h);
}
static int image_copy(HostVideo *v, AImage *img, unsigned char *dst) {
	unsigned sw, sh, ox = 0, tw = 0, th = 0;
	unsigned char *o;
	int fit, got;
	image_size(img, &sw, &sh);
	fit_out(v, sw, sh, dst, &o, &tw, &th, &ox, &fit);
	got = image_copy_to(v, img, o, fit ? (sw + 1) & ~1u : v->w, fit ? (sh + 1) & ~1u : v->h);
	fit_done(v, dst, o, sw, sh, ox, tw, th, fit, got);
	return got;
}
static void *video_reader(void *arg) {
	HostVideo *v = (HostVideo *)arg;
	xrc_android_bg_thread("movie reader");
	pthread_mutex_lock(&v->mu);
	for (;;) {
		VSlot *t = 0;
		int k, got;
		while (!v->quit) {
			for (k = 0; k < VSLOTS; k++) if (v->slot[k].st == 1 && (!t || v->slot[k].seq < t->seq)) t = &v->slot[k];
			if (t) break;
			pthread_cond_wait(&v->cv, &v->mu);
		}
		if (v->quit) break;
		t->st = 2;
		pthread_mutex_unlock(&v->mu);
		got = image_copy(v, t->img, t->buf);
		pthread_mutex_lock(&v->mu);
		t->img = 0;
		t->st = got ? 3 : 4;
		pthread_cond_broadcast(&v->cv);
	}
	pthread_mutex_unlock(&v->mu);
	return 0;
}
/* the next frame through the readers: the decoder kept ahead (up to VSLOTS images being read), the oldest handed out */
static int video_pipe(HostVideo *v, unsigned char *dst) {
	int k, changed, got;
	VSlot *t;
	if (!v->nwork) { /* (no readers: on this thread) */
		AImage *img;
		if (!mdec_next(&v->d, &changed) || !(img = video_acquire(v))) return 0;
		return image_copy(v, img, dst);
	}
	for (;;) {
		int busy = 0, free_k = -1;
		pthread_mutex_lock(&v->mu);
		for (k = 0; k < VSLOTS; k++) { if (v->slot[k].st) busy++; else if (free_k < 0) free_k = k; }
		pthread_mutex_unlock(&v->mu);
		if (v->eos || free_k < 0) break;
		{ /* (another frame from the decoder, while the readers work) */
			AImage *img;
			if (!mdec_next(&v->d, &changed) || !(img = video_acquire(v))) { v->eos = 1; break; }
			pthread_mutex_lock(&v->mu);
			v->slot[free_k].img = img;
			v->slot[free_k].seq = v->seq_in++;
			v->slot[free_k].st = 1;
			pthread_cond_broadcast(&v->cv);
			pthread_mutex_unlock(&v->mu);
		}
		(void)busy;
	}
	pthread_mutex_lock(&v->mu);
	for (;;) {
		t = 0;
		for (k = 0; k < VSLOTS; k++) if (v->slot[k].st && v->slot[k].seq == v->seq_out) t = &v->slot[k];
		if (!t) { pthread_mutex_unlock(&v->mu); return 0; } /* (nothing in flight: the end) */
		if (t->st >= 3) break;
		pthread_cond_wait(&v->cv, &v->mu);
	}
	pthread_mutex_unlock(&v->mu);
	got = t->st == 3;
	if (got) memcpy(dst, t->buf, (size_t)v->w * v->h * 3 / 2);
	pthread_mutex_lock(&v->mu);
	t->st = 0;
	v->seq_out++;
	pthread_mutex_unlock(&v->mu);
	return got;
}
static int bytes_copy(HostVideo *v, unsigned char *dst, unsigned w, unsigned h);
int host_video_next(HostVideo *v, unsigned char *dst) {
	int changed = 0, fit, got;
	unsigned ox = 0, tw = 0, th = 0;
	unsigned char *o;
	if (v->d.ir) return video_pipe(v, dst);
	if (!mdec_next(&v->d, &changed)) return 0;
	if (changed) video_format(v);
	fit_out(v, (unsigned)v->fw, (unsigned)v->fh, dst, &o, &tw, &th, &ox, &fit);
	got = bytes_copy(v, o, fit ? ((unsigned)v->fw + 1) & ~1u : v->w, fit ? ((unsigned)v->fh + 1) & ~1u : v->h);
	fit_done(v, dst, o, (unsigned)v->fw, (unsigned)v->fh, ox, tw, th, fit, got);
	return got;
}
/* the output buffer d.ob's frame into dst, w x h */
static int bytes_copy(HostVideo *v, unsigned char *dst, unsigned w, unsigned h) {
	size_t cap, ysz, cs;
	const unsigned char *b, *y, *u, *vv;
	unsigned cw, ch;
	b = AMediaCodec_getOutputBuffer(v->d.codec, (size_t)v->d.ob, &cap);
	if (!b) return 0;
	b += v->d.info.offset;
	cw = (unsigned)(v->fw + 1) / 2; ch = (unsigned)(v->fh + 1) / 2;
	if (v->mi && v->fw > 0 && v->fh > 0) { /* (the decoder's description, if its planes fit the buffer: Samsung's reports too big a row step) */
		const unsigned char *pp[3];
		int k, fits = 1;
		for (k = 0; k < 3 && fits; k++) {
			unsigned sub = k ? 1 : 0, pw = k ? cw : (unsigned)v->fw, ph = k ? ch : (unsigned)v->fh;
			size_t first = v->po[k] + (size_t)(v->ct >> sub) * (size_t)v->pr[k] + (size_t)(v->cl >> sub) * (size_t)v->pc[k];
			size_t last = first + (size_t)(ph - 1) * (size_t)v->pr[k] + (size_t)(pw - 1) * (size_t)v->pc[k];
			fits = last < (size_t)v->d.info.size;
			pp[k] = b + first;
		}
		if (fits) {
			plane(dst, w, h, pp[0], (size_t)v->pr[0], v->pc[0], (unsigned)v->fw, (unsigned)v->fh, 16);
			plane(dst + w * h, w / 2, h / 2, pp[1], (size_t)v->pr[1], v->pc[1], cw, ch, 128);
			plane(dst + w * h + (w / 2) * (h / 2), w / 2, h / 2, pp[2], (size_t)v->pr[2], v->pc[2], cw, ch, 128);
			return 1;
		}
		v->mi = 0;
		xrc_log("xrc: movie: the decoder's plane description does not fit its %d-byte frames: not used\n", v->d.info.size);
	}
	/* (a row stride the buffer cannot hold even at the frame's own height -- Samsung's Exynos decoder reports 4x the
	 * width in its images: halved while it does not fit) */
	while (v->stride / 2 >= v->fw && (size_t)v->stride * (size_t)v->fh * 3 / 2 > (size_t)v->d.info.size) {
		v->stride /= 2;
		if (!v->warned_layout++) xrc_log("xrc: movie: the decoder's row stride does not fit its %d-byte frames: %d used\n", v->d.info.size, v->stride);
	}
	ysz = (size_t)v->stride * (size_t)v->slice;
	/* (a plane height whose planes would not fit the buffer: the rows the frame has -- Codec2's flexible output reports
	 * 900 for a 1280x720 frame of exactly 1280 * 720 * 1.5 bytes) */
	if (ysz + ysz / 2 > (size_t)v->d.info.size && v->stride > 0) {
		size_t sl = (size_t)v->d.info.size * 2 / 3 / (size_t)v->stride;
		if (sl >= (size_t)v->fh) { v->slice = (int32_t)sl; ysz = (size_t)v->stride * sl; }
	}
	y = b + (size_t)v->ct * v->stride + v->cl;
	/* (COLOR_FormatYUV420Flexible in a byte buffer, without a plane description: I420 or NV12, told by its chroma
	 * bytes -- interleaved, each byte differs more from its neighbour (the other plane) than from the one after it) */
	if (v->cf == 0x7f420888 && v->nv < 0 && ysz + (size_t)v->stride * (size_t)(ch ? ch - 1 : 0) + 2 * (size_t)cw <= (size_t)v->d.info.size && cw >= 8) {
		unsigned long long d1 = 0, d2 = 0;
		unsigned r, x, step = ch > 64 ? ch / 64 : 1;
		for (r = 0; r < ch; r += step) {
			const unsigned char *c = b + ysz + (size_t)r * v->stride;
			for (x = 0; x + 3 < 2 * cw; x += 2) { d1 += (unsigned)abs(c[x] - c[x + 1]); d2 += (unsigned)abs(c[x] - c[x + 2]); }
		}
		/* (a flat frame -- black, a fade -- tells nothing: decided on a frame with colour) */
		if (d1 + d2 > (unsigned long long)(ch / step) * cw * 2) {
			v->nv = d1 > 2 * d2;
			xrc_log("xrc: movie: the decoder's flexible frames are %s\n", v->nv ? "NV12 (U and V interleaved)" : "I420 (U and V planes)");
		}
	}
	/* (Qualcomm's NV12 "32m": its chroma starts on a 4 KB boundary after the luma) */
	if (v->cf == 0x7fa30c04) {
		size_t a = (ysz + 4095) & ~(size_t)4095;
		if (a + (size_t)v->stride * (size_t)(v->slice / 2) <= (size_t)v->d.info.size) ysz = a;
	}
	if (v->cf == 19 || v->cf == 20 || (v->cf == 0x7f420888 && v->nv != 1)) { /* (I420: U then V, each a quarter, pitch stride / 2) */
		cs = (size_t)v->stride / 2;
		u = b + ysz + (size_t)(v->ct / 2) * cs + v->cl / 2;
		vv = b + ysz + cs * (size_t)(v->slice / 2) + (size_t)(v->ct / 2) * cs + v->cl / 2;
		if (ysz + cs * (size_t)(v->slice / 2) * 2 > (size_t)v->d.info.size) goto bad;
		plane(dst, w, h, y, (size_t)v->stride, 1, (unsigned)v->fw, (unsigned)v->fh, 16);
		plane(dst + w * h, w / 2, h / 2, u, cs, 1, cw, ch, 128);
		plane(dst + w * h + (w / 2) * (h / 2), w / 2, h / 2, vv, cs, 1, cw, ch, 128);
		return 1;
	}
	if (v->cf == 21 || v->cf == 39 || v->cf == 0x7fa30c00 || v->cf == 0x7fa30c04 || v->cf == 0x7f420888) { /* (NV12: UV interleaved, pitch stride) */
		u = b + ysz + (size_t)(v->ct / 2) * v->stride + (size_t)(v->cl & ~1);
		if (ysz + (size_t)v->stride * (size_t)(v->slice / 2) > (size_t)v->d.info.size) goto bad;
		plane(dst, w, h, y, (size_t)v->stride, 1, (unsigned)v->fw, (unsigned)v->fh, 16);
		plane(dst + w * h, w / 2, h / 2, u, (size_t)v->stride, 2, cw, ch, 128);
		plane(dst + w * h + (w / 2) * (h / 2), w / 2, h / 2, u + 1, (size_t)v->stride, 2, cw, ch, 128);
		return 1;
	}
bad:
	if (!v->warned++) xrc_log("xrc: movie: the decoder's frames (color format %d, %d bytes) are not a layout known here\n", v->cf, v->d.info.size);
	return 0;
}
void host_video_close(HostVideo *v) {
	int k;
	if (!v) return;
	if (v->d.ir) {
		pthread_mutex_lock(&v->mu);
		v->quit = 1;
		pthread_cond_broadcast(&v->cv);
		pthread_mutex_unlock(&v->mu);
		for (k = 0; k < v->nwork; k++) pthread_join(v->work[k], 0);
		for (k = 0; k < VSLOTS; k++) { if (v->slot[k].img) AImage_delete(v->slot[k].img); free(v->slot[k].buf); }
		pthread_mutex_destroy(&v->mu);
		pthread_cond_destroy(&v->cv);
	}
	mdec_close(&v->d); /* (the images first: the reader after) */
	free(v);
}

/* ============================================================================================ audio */
struct HostAudioSrc { MDec d; unsigned ch, rate; int32_t sch, srate; size_t at; int warned; };
static void audio_format(HostAudioSrc *a) {
	AMediaFormat *f = AMediaCodec_getOutputFormat(a->d.codec);
	a->sch = fmt_int(f, AMEDIAFORMAT_KEY_CHANNEL_COUNT, 2); a->srate = fmt_int(f, AMEDIAFORMAT_KEY_SAMPLE_RATE, 48000);
	if (f) AMediaFormat_delete(f);
	if (a->sch < 1) a->sch = 2;
	xrc_log("xrc: movie: audio %d channels at %d Hz (to %u at %u)\n", a->sch, a->srate, a->ch, a->rate);
}
HostAudioSrc *host_audio_src_open(const char *path, unsigned rate, unsigned channels) {
	HostAudioSrc *a = (HostAudioSrc *)calloc(1, sizeof *a);
	if (!a) return 0;
	a->ch = channels; a->rate = rate;
	if (!mdec_open(&a->d, path, "audio/")) {
		xrc_log("xrc: movie: cannot decode the audio of %s\n", path);
		mdec_close(&a->d);
		free(a);
		return 0;
	}
	audio_format(a);
	return a;
}
static short clamp16(int v) { return (short)(v < -32768 ? -32768 : v > 32767 ? 32767 : v); }
/* one sample frame of sch channels as ch (5.1 in FFmpeg's order: FL FR FC LFE BL BR) */
static void remix(short *o, unsigned ch, const short *s, int sch) {
	unsigned c;
	if ((int)ch == sch) { memcpy(o, s, ch * sizeof(short)); return; }
	if (ch == 2 && sch >= 6) { /* (as FFmpeg's -ac 2: centre and surrounds at -3 dB) */
		o[0] = clamp16((int)s[0] + (int)(s[2] * 0.7071f) + (int)(s[4] * 0.7071f));
		o[1] = clamp16((int)s[1] + (int)(s[2] * 0.7071f) + (int)(s[5] * 0.7071f));
		return;
	}
	for (c = 0; c < ch; c++) o[c] = sch == 1 ? s[0] : c < 2 ? s[c % (unsigned)sch] : 0; /* (stereo / mono into the front) */
}
unsigned host_audio_src_read(HostAudioSrc *a, short *dst, unsigned max) {
	unsigned n = 0;
	while (n < max) {
		const short *pcm;
		size_t cap, frames, k;
		if (a->d.ob < 0 || a->at >= (size_t)a->d.info.size) {
			int changed = 0;
			if (!mdec_next(&a->d, &changed)) break;
			if (changed) audio_format(a);
			a->at = 0;
		}
		pcm = (const short *)(AMediaCodec_getOutputBuffer(a->d.codec, (size_t)a->d.ob, &cap) + a->d.info.offset);
		frames = ((size_t)a->d.info.size - a->at) / (2u * (unsigned)a->sch);
		if (!frames) { a->at = (size_t)a->d.info.size; continue; }
		if (frames > max - n) frames = max - n;
		for (k = 0; k < frames; k++) remix(dst + (size_t)(n + k) * a->ch, a->ch, pcm + a->at / 2 + k * (size_t)a->sch, a->sch);
		a->at += frames * 2u * (unsigned)a->sch;
		n += (unsigned)frames;
	}
	if (a->srate != (int32_t)a->rate && !a->warned++) xrc_log("xrc: movie: audio is %d Hz, played as %u\n", a->srate, a->rate);
	return n;
}
void host_audio_src_close(HostAudioSrc *a) {
	if (!a) return;
	mdec_close(&a->d);
	free(a);
}
#elif defined(XRC_IOS)
/* iOS: AVFoundation's decoders -- host_movie_ios.c */
#else
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libswresample/swresample.h>
#include "host_movie.h"
#include "xrc_tool_env.h"

static void quiet(void) {
	static int done;
#ifdef XRC_NO_TOOLS
	if (!done) { av_log_set_level(AV_LOG_QUIET); done = 1; } /* (nothing printed: xrc_quiet.h) */
#else
	if (!done) { av_log_set_level(xrc_tool_env("XRC_AV_LOG") ? atoi(xrc_tool_env("XRC_AV_LOG")) : AV_LOG_ERROR); done = 1; }
#endif
}

/* a demuxer + the decoder of its best stream of type t */
typedef struct {
	AVFormatContext *fc;
	AVCodecContext *cc;
	AVPacket *pkt;
	AVFrame *frm;
	int st, eof;
} Dec;
static int dec_open(Dec *d, const char *path, enum AVMediaType t, int threads) {
	const AVCodec *codec = 0;
	memset(d, 0, sizeof *d);
	quiet();
	if (avformat_open_input(&d->fc, path, 0, 0) < 0) return 0;
	if (avformat_find_stream_info(d->fc, 0) < 0) return 0;
	d->st = av_find_best_stream(d->fc, t, -1, -1, &codec, 0);
	if (d->st < 0 || !codec) return 0;
	if (!(d->cc = avcodec_alloc_context3(codec))) return 0;
	if (avcodec_parameters_to_context(d->cc, d->fc->streams[d->st]->codecpar) < 0) return 0;
	d->cc->thread_count = threads;
	if (avcodec_open2(d->cc, codec, 0) < 0) return 0;
	d->pkt = av_packet_alloc();
	d->frm = av_frame_alloc();
	return d->pkt && d->frm;
}
static void dec_close(Dec *d) {
	av_frame_free(&d->frm);
	av_packet_free(&d->pkt);
	avcodec_free_context(&d->cc);
	avformat_close_input(&d->fc);
}
/* the next decoded frame in d->frm; 0 at the end */
static int dec_next(Dec *d) {
	for (;;) {
		int r = avcodec_receive_frame(d->cc, d->frm);
		if (r == 0) return 1;
		if (r != AVERROR(EAGAIN)) return 0; /* (AVERROR_EOF after the drain, or an error) */
		if (d->eof) return 0;
		r = av_read_frame(d->fc, d->pkt);
		if (r < 0) {
			d->eof = 1;
			avcodec_send_packet(d->cc, 0); /* (drain the decoder's delayed frames) */
			continue;
		}
		if (d->pkt->stream_index == d->st && avcodec_send_packet(d->cc, d->pkt) < 0) { av_packet_unref(d->pkt); return 0; }
		av_packet_unref(d->pkt);
	}
}

/* (host_movie.h) the stream's frame count (the MP4 has it; else its duration x its rate), size and rate */
int host_video_info(const char *path, unsigned *frames, unsigned *w, unsigned *h, unsigned *num, unsigned *den) {
	AVFormatContext *fc = 0;
	AVStream *s;
	AVRational r;
	long long nf;
	int si, ok = 0;
	quiet();
	if (avformat_open_input(&fc, path, 0, 0) < 0) return 0;
	if (avformat_find_stream_info(fc, 0) < 0 || (si = av_find_best_stream(fc, AVMEDIA_TYPE_VIDEO, -1, -1, 0, 0)) < 0) goto out;
	s = fc->streams[si];
	r = s->avg_frame_rate.num > 0 && s->avg_frame_rate.den > 0 ? s->avg_frame_rate : s->r_frame_rate;
	if (r.num <= 0 || r.den <= 0) goto out;
	nf = s->nb_frames;
	if (nf <= 0 && s->duration > 0) nf = (long long)(s->duration * av_q2d(s->time_base) * av_q2d(r) + 0.5);
	if (nf <= 0 || s->codecpar->width <= 0 || s->codecpar->height <= 0) goto out;
	*frames = (unsigned)nf; *w = (unsigned)s->codecpar->width; *h = (unsigned)s->codecpar->height;
	*num = (unsigned)r.num; *den = (unsigned)r.den;
	ok = 1;
out:
	avformat_close_input(&fc);
	return ok;
}

/* ============================================================================================ video */
#include "host_movie_fit.h" /* (fit_box / plane_fit: another size fitted; yuv709_to_601) */

struct HostVideo { Dec d; unsigned w, h; int warned, fit_said; Fit fit; };

HostVideo *host_video_open(const char *path, unsigned w, unsigned h) {
	HostVideo *v = (HostVideo *)calloc(1, sizeof *v);
	unsigned vw = 0, vh = 0, vf, vn, vd;
	int th = 2;
	if (!v) return 0;
	v->w = w;
	v->h = h;
	/* (decoder threads by the video's size: 2 for the PC's 1280x720 MP4s; 1080p (the PS3 import) 4; larger (a player's
	 * 4K upscale, White #64) 8 -- one 4K frame on 2 threads took longer than a 60 fps frame's time) */
	if (host_video_info(path, &vf, &vw, &vh, &vn, &vd)) th = (unsigned long long)vw * vh > 1920ull * 1088 ? 8 : (unsigned long long)vw * vh > 1280ull * 736 ? 4 : 2;
	if (!dec_open(&v->d, path, AVMEDIA_TYPE_VIDEO, th)) {
		xrc_log("xrc: movie: cannot decode the video of %s\n", path);
		dec_close(&v->d);
		free(v);
		return 0;
	}
	/* (4:2:0 8-bit planar only, what host_video_next takes: another format fails here -- BinkOpen goes on to the next
	 * player -- not at the first frame, every frame black: 2026-11-25. Not known yet (none): its first frame tells) */
	if (v->d.cc->pix_fmt != AV_PIX_FMT_NONE && v->d.cc->pix_fmt != AV_PIX_FMT_YUV420P && v->d.cc->pix_fmt != AV_PIX_FMT_YUVJ420P) {
		xrc_log("xrc: movie: the video of %s is %s, not yuv420p: not played from it\n", path, av_get_pix_fmt_name(v->d.cc->pix_fmt));
		dec_close(&v->d);
		free(v);
		return 0;
	}
	return v;
}

/* one plane of sw x sh from src (pitch sp) into a packed dw x dh one: cropped, the rest filled with fill */
static void plane(unsigned char *dst, unsigned dw, unsigned dh, const unsigned char *src, int sp, unsigned sw, unsigned sh, int fill) {
	unsigned y, cw = sw < dw ? sw : dw;
	for (y = 0; y < dh; y++) {
		unsigned char *o = dst + (size_t)y * dw;
		if (y < sh) {
			memcpy(o, src + (ptrdiff_t)y * sp, cw);
			if (cw < dw) memset(o + cw, fill, dw - cw);
		} else memset(o, fill, dw);
	}
}

int host_video_rate(HostVideo *v, unsigned *num, unsigned *den, unsigned *frames) {
	AVStream *s;
	AVRational r;
	long long nf;
	if (!v || !v->d.fc || v->d.st < 0) return 0;
	s = v->d.fc->streams[v->d.st];
	r = s->avg_frame_rate.num > 0 && s->avg_frame_rate.den > 0 ? s->avg_frame_rate : s->r_frame_rate;
	if (r.num <= 0 || r.den <= 0) return 0;
	nf = s->nb_frames;
	if (nf <= 0 && s->duration > 0) nf = (long long)(s->duration * av_q2d(s->time_base) * av_q2d(r) + 0.5);
	if (nf <= 0 && v->d.fc->duration > 0) nf = (long long)(v->d.fc->duration / (double)AV_TIME_BASE * av_q2d(r) + 0.5);
	if (nf <= 0 || nf > 10000000) return 0;
	*num = (unsigned)r.num; *den = (unsigned)r.den; *frames = (unsigned)nf;
	return 1;
}

int host_video_next(HostVideo *v, unsigned char *dst) {
	AVFrame *f;
	unsigned w = v->w, h = v->h;
	if (!dec_next(&v->d)) return 0;
	f = v->d.frm;
	/* 4:2:0 planar, 8-bit (yuvj420p is the same layout; tools/bink2mp4 writes yuv420p) */
	if (f->format != AV_PIX_FMT_YUV420P && f->format != AV_PIX_FMT_YUVJ420P) {
		if (!v->warned++) xrc_log("xrc: movie: video is %s, not yuv420p: not shown\n", av_get_pix_fmt_name((enum AVPixelFormat)f->format));
		return 0;
	}
	{
		unsigned ox, tw, th, sw = (unsigned)f->width, sh = (unsigned)f->height;
		if (fit_box(w, h, sw, sh, &ox, &tw, &th) && !xrc_getenv("XRC_MOVIE_NO_FIT")) { /* (XRC_MOVIE_NO_FIT=1: cropped, as before) */
			if (!v->fit_said++) xrc_log("xrc: movie: the video is %ux%u, the movie %ux%u: scaled to %ux%u\n", sw, sh, w, h, tw, th);
			plane_fit(&v->fit, dst, w, h, ox, tw, th, f->data[0], f->linesize[0], sw, sh, 16);
			plane_fit(&v->fit, dst + w * h, w / 2, h / 2, ox / 2, tw / 2, th / 2, f->data[1], f->linesize[1], (sw + 1) / 2, (sh + 1) / 2, 128);
			plane_fit(&v->fit, dst + w * h + (w / 2) * (h / 2), w / 2, h / 2, ox / 2, tw / 2, th / 2, f->data[2], f->linesize[2], (sw + 1) / 2, (sh + 1) / 2, 128);
		} else {
			plane(dst, w, h, f->data[0], f->linesize[0], sw, sh, 16);
			plane(dst + w * h, w / 2, h / 2, f->data[1], f->linesize[1], (sw + 1) / 2, (sh + 1) / 2, 128);
			plane(dst + w * h + (w / 2) * (h / 2), w / 2, h / 2, f->data[2], f->linesize[2], (sw + 1) / 2, (sh + 1) / 2, 128);
		}
	}
	if (f->colorspace == AVCOL_SPC_BT709 && f->format == AV_PIX_FMT_YUV420P && !xrc_getenv("XRC_MOVIE_NO_709")) yuv709_to_601(dst, w, h); /* (XRC_MOVIE_NO_709=1: as decoded) */
	av_frame_unref(f);
	return 1;
}

void host_video_close(HostVideo *v) {
	if (!v) return;
	dec_close(&v->d);
	fit_free(&v->fit);
	free(v);
}

/* ============================================================================================ audio */
struct HostAudioSrc {
	Dec d;
	SwrContext *swr;
	unsigned ch;
	short *pend;              /* converted samples not handed out yet */
	unsigned pend_n, pend_at, pend_cap;
	int flushed;
};

HostAudioSrc *host_audio_src_open(const char *path, unsigned rate, unsigned channels) {
	HostAudioSrc *a = (HostAudioSrc *)calloc(1, sizeof *a);
	AVChannelLayout out;
	if (!a) return 0;
	a->ch = channels;
	if (!dec_open(&a->d, path, AVMEDIA_TYPE_AUDIO, 1)) goto fail;
	av_channel_layout_default(&out, (int)channels); /* (as ffmpeg -ac N) */
	if (swr_alloc_set_opts2(&a->swr, &out, AV_SAMPLE_FMT_S16, (int)rate, &a->d.cc->ch_layout, a->d.cc->sample_fmt, a->d.cc->sample_rate, 0, 0) < 0 ||
	    /* (no normalising of the downmix: for 16-bit output swresample divides the 5.1 -> stereo matrix by its largest row
	     * sum -- (FL + 0.707 FC + 0.707 BL) / 2.414 -- every movie 7.7 dB quieter than the game's other sound and the
	     * dialogue (the centre channel) at 0.29. Unnormalised it is XAudio2's default downmix, as the Android path
	     * (decode_frame) mixes it; a rare peak over full scale is clipped) */
	    av_opt_set_double(a->swr, "rematrix_maxval", 1000.0, 0) < 0 || swr_init(a->swr) < 0)
		goto fail;
	av_channel_layout_uninit(&out);
	return a;
fail:
	xrc_log("xrc: movie: cannot decode the audio of %s\n", path);
	host_audio_src_close(a);
	return 0;
}

/* converts the next decoded frame (or, at the end, what the resampler still holds) into pend; 0 when nothing is left */
static int refill(HostAudioSrc *a) {
	const uint8_t **in = 0;
	int nin = 0, room, got;
	uint8_t *o;
	if (!a->flushed) {
		if (dec_next(&a->d)) { in = (const uint8_t **)a->d.frm->extended_data; nin = a->d.frm->nb_samples; }
		else a->flushed = 1; /* (the end: drain the resampler once) */
	} else return 0;
	room = swr_get_out_samples(a->swr, nin);
	if (room <= 0) room = 1024;
	if ((unsigned)room > a->pend_cap) {
		short *p = (short *)realloc(a->pend, (size_t)room * a->ch * sizeof(short));
		if (!p) return 0;
		a->pend = p;
		a->pend_cap = (unsigned)room;
	}
	o = (uint8_t *)a->pend;
	got = swr_convert(a->swr, &o, room, in, nin);
	if (in) av_frame_unref(a->d.frm);
	a->pend_n = got > 0 ? (unsigned)got : 0;
	a->pend_at = 0;
	return a->pend_n > 0 || !a->flushed;
}

unsigned host_audio_src_read(HostAudioSrc *a, short *dst, unsigned max) {
	unsigned n = 0;
	while (n < max) {
		unsigned k;
		if (a->pend_at == a->pend_n && !refill(a)) break;
		k = a->pend_n - a->pend_at;
		if (k > max - n) k = max - n;
		memcpy(dst + (size_t)n * a->ch, a->pend + (size_t)a->pend_at * a->ch, (size_t)k * a->ch * sizeof(short));
		a->pend_at += k;
		n += k;
	}
	return n;
}

void host_audio_src_close(HostAudioSrc *a) {
	if (!a) return;
	swr_free(&a->swr);
	dec_close(&a->d);
	free(a->pend);
	free(a);
}
#endif
