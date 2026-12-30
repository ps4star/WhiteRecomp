/* host_movie_ios.c - iOS / iPadOS: the MP4 cutscenes (Convert Movies', the PS3 import's) decoded by the system --
 * AVFoundation's AVAssetReader (the hardware H.264 decoder, Apple's AAC decoder) -- for hle_bink.c, as host_movie.c
 * does with FFmpeg elsewhere and MediaCodec on Android (host_movie.h). Plain C over the Objective-C runtime, as
 * xrc_ios.c: objc_msgSend cast to each method's exact type. Video as '420v' (4:2:0, Y then CbCr interleaved, the
 * MP4's own limited range: what the game's movie shaders take), copied into packed planes, fitted when the video is
 * another size (host_movie_fit.h), BT.709 ones turned into BT.601. Audio as 16-bit interleaved PCM at the rate and
 * channel count asked for (5.1 in FFmpeg's order -- L R C LFE Ls Rs -- or stereo: AVFoundation downmixes and
 * resamples). Each source has its own asset and reader, used by one thread at a time. 2026-12-21; the same file in the
 * three games. */
#if defined(XRC_IOS) && !defined(XRC_NO_MOVIES)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <objc/runtime.h>
#include <objc/message.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <CoreAudioTypes/CoreAudioTypes.h>
#include "host_movie.h"
#include "host_movie_fit.h"

HostAudioSrc *host_audio_src_open_nth(const char *path, unsigned rate, unsigned channels, int nth);
void *objc_autoreleasePoolPush(void);
void objc_autoreleasePoolPop(void *pool);

/* AVFoundation's keys (NSString constants) */
extern id AVMediaTypeVideo, AVMediaTypeAudio;
extern id AVFormatIDKey, AVSampleRateKey, AVNumberOfChannelsKey, AVChannelLayoutKey;
extern id AVLinearPCMBitDepthKey, AVLinearPCMIsFloatKey, AVLinearPCMIsBigEndianKey, AVLinearPCMIsNonInterleaved;

#define CLS(name) ((id)objc_getClass(name))
#define SELN(name) ({ static SEL s_; if (!s_) s_ = sel_registerName(name); s_; })
#define SEND(R, ARGS, o, name, ...) ({ id o_ = (id)(o); SEL s_ = SELN(name); ((R(*) ARGS)(void *)objc_msgSend)(o_, s_, __VA_ARGS__); })
#define SEND0(R, ARGS, o, name) ({ id o_ = (id)(o); SEL s_ = SELN(name); ((R(*) ARGS)(void *)objc_msgSend)(o_, s_); })

static id nsstr(const char *s) { return SEND(id, (id, SEL, const char *), CLS("NSString"), "stringWithUTF8String:", s); }
static id num_u(unsigned v) { return SEND(id, (id, SEL, unsigned int), CLS("NSNumber"), "numberWithUnsignedInt:", v); }
static id num_d(double v) { return SEND(id, (id, SEL, double), CLS("NSNumber"), "numberWithDouble:", v); }
static id num_b(int v) { return SEND(id, (id, SEL, BOOL), CLS("NSNumber"), "numberWithBool:", (BOOL)(v != 0)); }
static id dict(const id *keys, const id *vals, unsigned long n) {
	return SEND(id, (id, SEL, const id *, const id *, unsigned long), CLS("NSDictionary"), "dictionaryWithObjects:forKeys:count:", vals, keys, n);
}
static void retain(id o) { if (o) SEND0(id, (id, SEL), o, "retain"); }
static void release(id o) { if (o) SEND0(void, (id, SEL), o, "release"); }
/* an NSError's text, for the log */
static const char *err_text(id e) {
	id d = e ? SEND0(id, (id, SEL), e, "localizedDescription") : 0;
	const char *s = d ? SEND0(const char *, (id, SEL), d, "UTF8String") : 0;
	return s ? s : "no reason given";
}

/* the asset of path (retained: the caller releases it), 0 if there is no such file */
static id asset_of(const char *path) {
	id url, a;
	FILE *f = fopen(path, "rb");
	if (!f) return 0;
	fclose(f);
	url = SEND(id, (id, SEL, id), CLS("NSURL"), "fileURLWithPath:", nsstr(path));
	a = url ? SEND(id, (id, SEL, id, id), CLS("AVURLAsset"), "URLAssetWithURL:options:", url, (id)0) : 0;
	retain(a);
	return a;
}
/* the nth track of the kind (the first if it has fewer), 0: none */
static id track_of(id asset, id kind, int nth) {
	id ts = SEND(id, (id, SEL, id), asset, "tracksWithMediaType:", kind);
	unsigned long n = ts ? SEND0(unsigned long, (id, SEL), ts, "count") : 0;
	if (!n) return 0;
	if (nth < 0 || (unsigned long)nth >= n) nth = 0;
	return SEND(id, (id, SEL, unsigned long), ts, "objectAtIndex:", (unsigned long)nth);
}
/* a reader of the track with those output settings, reading (retained), 0 if it cannot be */
static id reader_of(id asset, id track, id settings, id *out_r, const char *path) {
	id err = 0, r, out;
	r = SEND(id, (id, SEL, id, id *), CLS("AVAssetReader"), "assetReaderWithAsset:error:", asset, &err);
	if (!r) { xrc_log("xrc: movie: %s: no reader (%s)\n", path, err_text(err)); return 0; }
	out = SEND(id, (id, SEL, id, id), CLS("AVAssetReaderTrackOutput"), "assetReaderTrackOutputWithTrack:outputSettings:", track, settings);
	if (!out || !SEND(BOOL, (id, SEL, id), r, "canAddOutput:", out)) { xrc_log("xrc: movie: %s: the system cannot give the track as asked\n", path); return 0; }
	SEND(void, (id, SEL, BOOL), out, "setAlwaysCopiesSampleData:", (BOOL)0);
	SEND(void, (id, SEL, id), r, "addOutput:", out);
	if (!SEND0(BOOL, (id, SEL), r, "startReading")) {
		xrc_log("xrc: movie: %s: cannot be read (%s)\n", path, err_text(SEND0(id, (id, SEL), r, "error")));
		return 0;
	}
	retain(r);
	retain(out);
	*out_r = out;
	return r;
}
/* the video track's rate (x 1000) and frames, from its nominal rate and its length */
static int track_info(id track, unsigned *frames, unsigned *w, unsigned *h, unsigned *num, unsigned *den) {
	float fps = SEND0(float, (id, SEL), track, "nominalFrameRate");
	CMTimeRange tr = SEND0(CMTimeRange, (id, SEL), track, "timeRange");
	CGSize sz = SEND0(CGSize, (id, SEL), track, "naturalSize");
	double secs = CMTimeGetSeconds(tr.duration), nf = secs * fps;
	if (!(fps > 0.5f) || !(secs > 0) || nf < 1 || nf > 10000000 || sz.width < 2 || sz.height < 2) return 0;
	*frames = (unsigned)(nf + 0.5);
	if (w) *w = (unsigned)(sz.width + 0.5);
	if (h) *h = (unsigned)(sz.height + 0.5);
	*num = (unsigned)(fps * 1000.0f + 0.5f);
	*den = 1000;
	return 1;
}

/* ============================================================================================ video */
struct HostVideo {
	id asset, reader, out;
	unsigned w, h;
	unsigned frames, num, den;
	int have_rate, said, warned, fit_said;
	unsigned char *tmp; /* (a frame of the video's own size, to be fitted) */
	size_t tmp_n;
	Fit fit;
};

int host_video_info(const char *path, unsigned *frames, unsigned *w, unsigned *h, unsigned *num, unsigned *den) {
	void *pool = objc_autoreleasePoolPush();
	id a = asset_of(path), t = a ? track_of(a, AVMediaTypeVideo, 0) : 0;
	int ok = t && track_info(t, frames, w, h, num, den);
	release(a);
	objc_autoreleasePoolPop(pool);
	return ok;
}

HostVideo *host_video_open(const char *path, unsigned w, unsigned h) {
	void *pool = objc_autoreleasePoolPush();
	HostVideo *v = (HostVideo *)calloc(1, sizeof *v);
	id t = 0;
	if (!v) goto fail;
	v->w = w; v->h = h;
	if (!(v->asset = asset_of(path)) || !(t = track_of(v->asset, AVMediaTypeVideo, 0))) {
		xrc_log("xrc: movie: %s has no video the system can read\n", path);
		goto fail;
	}
	v->have_rate = track_info(t, &v->frames, 0, 0, &v->num, &v->den);
	{
		id k[1] = {(id)kCVPixelBufferPixelFormatTypeKey}, val[1] = {num_u(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)};
		if (!(v->reader = reader_of(v->asset, t, dict(k, val, 1), &v->out, path))) goto fail;
	}
	objc_autoreleasePoolPop(pool);
	return v;
fail:
	if (v) { release(v->asset); free(v); }
	xrc_log("xrc: movie: cannot decode the video of %s\n", path);
	objc_autoreleasePoolPop(pool);
	return 0;
}

int host_video_rate(HostVideo *v, unsigned *num, unsigned *den, unsigned *frames) {
	if (!v || !v->have_rate) return 0;
	*num = v->num; *den = v->den; *frames = v->frames;
	return 1;
}

/* a plane of sw x sh (pitch sp, step bytes a sample, from src) into a packed dw x dh one: cropped, the rest filled */
static void plane(unsigned char *dst, unsigned dw, unsigned dh, const unsigned char *src, size_t sp, int step, unsigned sw, unsigned sh, int fill) {
	unsigned y, x, cw = sw < dw ? sw : dw;
	for (y = 0; y < dh; y++) {
		unsigned char *o = dst + (size_t)y * dw;
		if (y < sh) {
			const unsigned char *r = src + (size_t)y * sp;
			if (step == 1) memcpy(o, r, cw);
			else for (x = 0; x < cw; x++) o[x] = r[(size_t)x * step];
			if (cw < dw) memset(o + cw, fill, dw - cw);
		} else memset(o, fill, dw);
	}
}

int host_video_next(HostVideo *v, unsigned char *dst) {
	void *pool = objc_autoreleasePoolPush();
	int got = 0;
	for (;;) {
		CMSampleBufferRef sb = SEND0(CMSampleBufferRef, (id, SEL), v->out, "copyNextSampleBuffer");
		CVPixelBufferRef pb;
		if (!sb) {
			long st = SEND0(long, (id, SEL), v->reader, "status"); /* (2: completed, 3: failed) */
			if (st == 3) xrc_log("xrc: movie: the video stopped decoding (%s)\n", err_text(SEND0(id, (id, SEL), v->reader, "error")));
			break;
		}
		pb = CMSampleBufferGetImageBuffer(sb); /* (0: a sample with no picture -- skipped) */
		if (pb && CVPixelBufferGetPlaneCount(pb) >= 2 && CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess) {
			unsigned sw = (unsigned)CVPixelBufferGetWidthOfPlane(pb, 0), sh = (unsigned)CVPixelBufferGetHeightOfPlane(pb, 0);
			unsigned cw = (unsigned)CVPixelBufferGetWidthOfPlane(pb, 1), ch = (unsigned)CVPixelBufferGetHeightOfPlane(pb, 1);
			const unsigned char *py = (const unsigned char *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
			const unsigned char *pc = (const unsigned char *)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
			size_t ry = CVPixelBufferGetBytesPerRowOfPlane(pb, 0), rc = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
			unsigned w = v->w, h = v->h, ox, tw, th, ew = (sw + 1) & ~1u, eh = (sh + 1) & ~1u;
			unsigned char *o = dst;
			int fit = fit_box(w, h, sw, sh, &ox, &tw, &th);
			if (!v->said++) xrc_log("xrc: movie: video decoded by the system (AVFoundation), %ux%u\n", sw, sh);
			if (fit) { /* (another size: its own size first, then fitted) */
				size_t need = (size_t)ew * eh * 3 / 2;
				if (need > v->tmp_n) { free(v->tmp); v->tmp = (unsigned char *)malloc(need); v->tmp_n = v->tmp ? need : 0; }
				if (!v->tmp) fit = 0;
				else { o = v->tmp; w = ew; h = eh; }
				if (fit && !v->fit_said++) xrc_log("xrc: movie: the video is %ux%u, the movie %ux%u: scaled to %ux%u\n", sw, sh, v->w, v->h, tw, th);
			}
			if (py && pc) {
				plane(o, w, h, py, ry, 1, sw, sh, 16);
				plane(o + (size_t)w * h, w / 2, h / 2, pc, rc, 2, cw, ch, 128);
				plane(o + (size_t)w * h + (size_t)(w / 2) * (h / 2), w / 2, h / 2, pc + 1, rc, 2, cw, ch, 128);
				if (fit) fit_frame(&v->fit, dst, v->w, v->h, o, w, h, ox, tw, th);
				got = 1;
			}
			{ /* (the PS3 import's BT.709 frames: to the BT.601 the shaders read) */
				CFTypeRef m = CVBufferCopyAttachment(pb, kCVImageBufferYCbCrMatrixKey, 0);
				if (got && m && CFGetTypeID(m) == CFStringGetTypeID() && CFStringCompare((CFStringRef)m, kCVImageBufferYCbCrMatrix_ITU_R_709_2, 0) == kCFCompareEqualTo)
					yuv709_to_601(dst, v->w, v->h);
				if (m) CFRelease(m);
			}
			CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
		} else if (pb && !v->warned++) xrc_log("xrc: movie: a decoded picture that cannot be read (%u planes)\n", (unsigned)CVPixelBufferGetPlaneCount(pb));
		CFRelease(sb);
		if (got || (pb && v->warned)) break;
	}
	objc_autoreleasePoolPop(pool);
	return got;
}

void host_video_close(HostVideo *v) {
	void *pool;
	if (!v) return;
	pool = objc_autoreleasePoolPush();
	if (v->reader) SEND0(void, (id, SEL), v->reader, "cancelReading");
	release(v->out);
	release(v->reader);
	release(v->asset);
	objc_autoreleasePoolPop(pool);
	fit_free(&v->fit);
	free(v->tmp);
	free(v);
}

/* ============================================================================================ audio */
struct HostAudioSrc {
	id asset, reader, out;
	unsigned ch;
	unsigned char *pend; /* (the PCM of the last sample buffer not handed out yet) */
	size_t pend_n, pend_at, pend_cap;
};

HostAudioSrc *host_audio_src_open(const char *path, unsigned rate, unsigned channels) { return host_audio_src_open_nth(path, rate, channels, 0); }
HostAudioSrc *host_audio_src_open_nth(const char *path, unsigned rate, unsigned channels, int nth) {
	void *pool = objc_autoreleasePoolPush();
	HostAudioSrc *a = (HostAudioSrc *)calloc(1, sizeof *a);
	id t = 0;
	if (!a || !channels) goto fail;
	a->ch = channels;
	if (!(a->asset = asset_of(path)) || !(t = track_of(a->asset, AVMediaTypeAudio, nth))) goto fail;
	{
		AudioChannelLayout cl;
		id k[8], val[8];
		unsigned long n = 0;
		memset(&cl, 0, sizeof cl);
		cl.mChannelLayoutTag = channels == 6 ? kAudioChannelLayoutTag_MPEG_5_1_A : channels == 1 ? kAudioChannelLayoutTag_Mono : kAudioChannelLayoutTag_Stereo;
		k[n] = AVFormatIDKey; val[n++] = num_u(kAudioFormatLinearPCM);
		k[n] = AVSampleRateKey; val[n++] = num_d((double)rate);
		k[n] = AVNumberOfChannelsKey; val[n++] = num_u(channels);
		k[n] = AVLinearPCMBitDepthKey; val[n++] = num_u(16);
		k[n] = AVLinearPCMIsFloatKey; val[n++] = num_b(0);
		k[n] = AVLinearPCMIsBigEndianKey; val[n++] = num_b(0);
		k[n] = AVLinearPCMIsNonInterleaved; val[n++] = num_b(0);
		k[n] = AVChannelLayoutKey; val[n++] = SEND(id, (id, SEL, const void *, unsigned long), CLS("NSData"), "dataWithBytes:length:", &cl, (unsigned long)sizeof cl);
		if (!(a->reader = reader_of(a->asset, t, dict(k, val, n), &a->out, path))) goto fail;
	}
	objc_autoreleasePoolPop(pool);
	return a;
fail:
	if (a) { release(a->asset); free(a); }
	xrc_log("xrc: movie: cannot decode the audio of %s\n", path);
	objc_autoreleasePoolPop(pool);
	return 0;
}

/* the next sample buffer's PCM into pend; 0 at the end */
static int refill(HostAudioSrc *a) {
	void *pool = objc_autoreleasePoolPush();
	int ok = 0;
	for (;;) {
		CMSampleBufferRef sb = SEND0(CMSampleBufferRef, (id, SEL), a->out, "copyNextSampleBuffer");
		CMBlockBufferRef bb;
		size_t n;
		if (!sb) {
			if (SEND0(long, (id, SEL), a->reader, "status") == 3) xrc_log("xrc: movie: the audio stopped decoding (%s)\n", err_text(SEND0(id, (id, SEL), a->reader, "error")));
			break;
		}
		bb = CMSampleBufferGetDataBuffer(sb);
		n = bb ? CMBlockBufferGetDataLength(bb) : 0;
		if (n > a->pend_cap) {
			unsigned char *p = (unsigned char *)realloc(a->pend, n);
			if (!p) { CFRelease(sb); break; }
			a->pend = p;
			a->pend_cap = n;
		}
		if (n && CMBlockBufferCopyDataBytes(bb, 0, n, a->pend) == kCMBlockBufferNoErr) {
			a->pend_n = n - n % (2u * a->ch);
			a->pend_at = 0;
			ok = a->pend_n > 0;
		}
		CFRelease(sb);
		if (ok) break;
	}
	objc_autoreleasePoolPop(pool);
	return ok;
}

unsigned host_audio_src_read(HostAudioSrc *a, short *dst, unsigned max) {
	unsigned n = 0;
	size_t fb = 2u * a->ch; /* (bytes a sample frame) */
	while (n < max) {
		size_t k;
		if (a->pend_at >= a->pend_n && !refill(a)) break;
		k = (a->pend_n - a->pend_at) / fb;
		if (k > max - n) k = max - n;
		memcpy((unsigned char *)dst + (size_t)n * fb, a->pend + a->pend_at, k * fb);
		a->pend_at += k * fb;
		n += (unsigned)k;
	}
	return n;
}

void host_audio_src_close(HostAudioSrc *a) {
	void *pool;
	if (!a) return;
	pool = objc_autoreleasePoolPush();
	if (a->reader) SEND0(void, (id, SEL), a->reader, "cancelReading");
	release(a->out);
	release(a->reader);
	release(a->asset);
	objc_autoreleasePoolPop(pool);
	free(a->pend);
	free(a);
}
#endif
