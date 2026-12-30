/* hle_bink.c - bink2w32.dll for the portable runtime: FF13's movies played from MP4s.
 *
 * The movies (white_data/movie/<name>.wmp: a 16-byte "WMP" header + a Bink 2 stream) are converted once per install by
 * tools/bink2mp4 to <name>.mp4 beside them (H.264 1280x720 + AAC 5.1). Here the MP4 is decoded in-process (host_movie.c:
 * FFmpeg's libraries, statically linked) to 4:2:0 frames, read ahead by a host thread, and written into the game's own
 * frame buffers. Without its MP4, or when FFmpeg cannot decode it, BinkOpen fails, as the original runtime's stub
 * did: the game skips the movie. The MP4s are made by
 * the launcher's Convert Movies. With XRC_SKIP_MOVIES (a developer's test switch: xrc_skip_movies) every movie is blank (the game skips every movie);
 * -DXRC_NO_AUDIO: no movie audio.
 *
 * How FF13 drives Bink (its player: FUN_010081b0 open, FUN_0100a100 per tick):
 *   - BinkSetIO(its reader) + BinkOpen("LMV", 0x3204400): the name means nothing; the reader's open (the BINKIO open
 *     proc, called here with a scratch BINKIO) opens the movie's .wmp through CreateFileA, which tells which movie it is
 *     (xrc_last_open_path). The reader is closed again (BINKIO slot 5); the MP4 replaces it.
 *   - It reads the BINK struct's Width +0, Height +4, Frames +8, FrameNum +0xc, FrameRate +0x14, FrameRateDiv +0x18,
 *     and from BinkGetRealtime ReadBufferSize / ReadBufferUsed (dwords 11 / 12: equal = preloaded, it may start).
 *   - BinkGetFrameBuffersInfo(BINKFRAMEBUFFERS at player+0x60): TotalFrames, YABufferWidth / Height, cRcBBufferWidth /
 *     Height, FrameNum (+0x14: the buffer index decoded last, the one it shows; -1 = none yet), then per buffer (+0x18, 0x30 bytes)
 *     four planes {Allocate, Buffer, BufferPitch}: Y, cR, cB, A. It creates L8 textures of those sizes, locks them and
 *     puts the pointers / pitches in, then BinkRegisterFrameBuffers.
 *   - BinkDoFrameAsync decodes frame FrameNum into the other buffer; BinkDoFrameAsyncWait completes it (FrameNum of
 *     the frame buffers = that buffer); it unlocks and shows it; BinkNextFrame advances. BinkWait paces (0 = the next
 *     frame is due), BinkShouldSkip says it is a frame behind. FrameNum == Frames ends the movie.
 *   - Its YUV -> RGB is BT.601 limited range (def c0..c2 of its two movie pixel shaders: hle_d3d9.c movie_shader_colors),
 *     though the videos are full range. The MP4s hold Bink's own (full-range) RGB encoded limited BT.601, so the
 *     shader as is shows Bink's colors; Cutscene Colors: Original (XRC_MOVIE_COLORS=original) gives the retail look.
 * Audio: a second decoder (its own host thread) decodes the MP4's AAC 5.1 (or a stereo downmix, if the output takes no 5.1) to PCM,
 * a host thread feeds it to host_audio (the host's output); while it plays, its play position is the movie's clock
 * (the video frames are due by it, so they cannot drift apart); without audio, or after it ends, the wall clock. It
 * starts with the playback (the first unpause after the game's preroll) and pauses with BinkPause. The game's speaker
 * volumes (BinkSetSpeakerVolumes) are not applied. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* (pthread_setname_np) */
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#include "xrc_rt.h"
#include "host_audio.h"
#include "host_movie.h"
#include "host_movie_convert.h"

#define A(i) xrc_arg(c, (i))
#define RET(v, n) do { c->eax = (u32)(v); xrc_stdcall_ret(c, (n)); return; } while (0)
#define RETV(n) do { xrc_stdcall_ret(c, (n)); return; } while (0)
#define S(a) ((char *)(xrc_mem + (u32)(a)))

static double now_s(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + ts.tv_nsec * 1e-9;
}

/* ============================================================================================ the decoder threads */
#define RING 4
typedef struct Movie {
	u32 g;                         /* the guest BINK struct (0: a free slot) */
	unsigned w, h, frames, num, den;
	u32 fb;                        /* the registered BINKFRAMEBUFFERS */
	int cur, pending;              /* buffer index decoded last / being decoded (-1: none) */
	int paused;
	int blank;                     /* a movie not played (BinkOpen: skipped): one black frame, no decoder, no audio */
	double t0, paused_at;          /* wall clock: when frame 1 is (was) due */
	/* audio: a host thread opening the output and the decoder, feeding the decoded PCM, and closing them (AJob) */
	struct AJob *aj;
	int a_started, a_done, a_run;  /* a_run: the playback started while the audio was still being opened */
	double a_run_t;
	/* the decoder: a host thread decoding into the ring */
	HostVideo *vsrc;
	pthread_t th;
	int have_thread;
	pthread_mutex_t m;
	pthread_cond_t cv;
	unsigned char *ring[RING];
	unsigned ring_frame[RING];     /* the frame number (1-based) in each slot */
	int rhead, rcount, eof, stop;
	unsigned produced;             /* frames read so far */
	int expand;                    /* the reader expands the frames to Bink2's full range (conv_planes) */
	int warned;
	/* XRC_BINK_STATS: per 300 frames shown */
	unsigned st_shown, st_skips, st_late;
	double st_wait, st_wait_max, st_copy, st_gap_max, st_last;
	/* the movie's log (always on: a few lines per movie, and a summary at BinkClose) */
	char name[96];                 /* the MP4's file name */
	double t_open;
	unsigned n_do, n_ok, n_black, n_next, n_skip, n_pause, n_wait_busy;
	int said_fb, said_first, said_run, said_au;
	unsigned last_put;
	double last_call;              /* the game's last call on this movie (BinkOpen: the oldest is taken back when all are in use) */
	double a_last_t, a_last_wall;  /* the audio clock's last value, and when it last moved (movie_time: a stalled output) */
} Movie;
static int stats = -1;
/* FF13 has one movie player (0100a100: one BINK at +0x5c), but its open (010081b0) does not close a movie still open
 * there: retail Bink keeps such a handle forever at no cost. Here each held a slot for good, and once both were taken
 * every BinkOpen failed -- a cutscene timed by its movie (the cinema's movie clips, 00b00f40: the position stays 0)
 * then waited forever: the Chapter 4 Gestalt finish (2026-12-02 report: softlock with MP4 cutscenes). Now more
 * slots, and when all are in use the one the game left alone longest is taken back (BinkOpen) */
#ifndef NMOV
#define NMOV 8
#endif
static Movie movs[NMOV];

static unsigned fsize(const Movie *m) { return m->w * m->h * 3 / 2; }

static u8 lut[2][2][256]; /* [expand][chroma] */
static void luts(void) {
	static int done;
	int v;
	if (done) return;
	for (v = 0; v < 256; v++) {
		double r[2][2] = {{16 + v * 219.0 / 255.0, (v - 128) * 224.0 / 255.0 + 128.0}, {(v - 16) * 255.0 / 219.0, (v - 128) * 255.0 / 224.0 + 128.0}};
		int e, ch;
		for (e = 0; e < 2; e++)
			for (ch = 0; ch < 2; ch++) lut[e][ch][v] = (u8)(r[e][ch] < 0 ? 0 : r[e][ch] > 255 ? 255 : r[e][ch] + 0.5);
	}
	done = 1;
}
/* an MP4 frame (w x h 4:2:0, the planes packed) expanded from its limited range (16-235, 16-240) to Bink2's full one, in
 * place: the movie shader is set for Bink2 (the DLL loaded: xrc_movie_shader_bink, fixed for the run). On the reader
 * thread as each frame is decoded (2026-11-25: on the game's main thread, in the frame buffers after the copy, every
 * frame -- 1.4 MB of table lookups at 1280x720). luts() runs first, at start_decoder */
static void conv_planes(unsigned char *f, unsigned w, unsigned h) {
	const u8 *ty = lut[1][0], *tc = lut[1][1];
	size_t k, ny = (size_t)w * h, nc = (size_t)(w / 2) * (h / 2) * 2;
	for (k = 0; k < ny; k++) f[k] = ty[f[k]];
	for (k = ny; k < ny + nc; k++) f[k] = tc[f[k]];
}
static void *reader(void *p) {
#if !defined(_WIN32) && !defined(XRC_NO_TOOLS)
	xrc_thread_name("bink-read");
#endif
	Movie *m = (Movie *)p;
	unsigned n = fsize(m);
	unsigned char *tmp = (unsigned char *)malloc(n);
	for (;;) {
		int got = tmp && host_video_next(m->vsrc, tmp);
		if (got && m->expand) conv_planes(tmp, m->w, m->h); /* (before the lock: the main thread is not held up) */
		pthread_mutex_lock(&m->m);
		if (!got && !m->stop) xrc_log("xrc: Bink: %s: the decoder ended after %u of %u frames%s\n", m->name, m->produced, m->frames,
		                                 m->produced < m->frames ? " (fewer than the movie has: the rest are black)" : "");
		if (!got || m->stop) {
			m->eof = 1;
			pthread_cond_broadcast(&m->cv);
			pthread_mutex_unlock(&m->m);
			break;
		}
		while (m->rcount == RING && !m->stop) pthread_cond_wait(&m->cv, &m->m);
		if (m->stop) { m->eof = 1; pthread_cond_broadcast(&m->cv); pthread_mutex_unlock(&m->m); break; }
		{
			int s = (m->rhead + m->rcount) % RING;
			memcpy(m->ring[s], tmp, n);
			m->ring_frame[s] = ++m->produced;
			m->rcount++;
		}
		pthread_cond_broadcast(&m->cv);
		pthread_mutex_unlock(&m->m);
	}
	free(tmp);
	return 0;
}

/* The movie audio, all on its own thread (opening the waveOut device and FFmpeg's decoder, and closing them, take
 * milliseconds: not on the game's main thread): the thread opens both (ready 1, or -1 when there is no audio), feeds
 * the PCM until the end or a stop, then waits for the stop (the main thread asks the output for its play position
 * until then) and closes them. Freed by the last of the two holders (refs). */
typedef struct AJob {
	HostAudio *au;
	HostAudioSrc *asrc;
	unsigned ch;
	volatile int ready, eof, stop, refs;
	pthread_mutex_t mu;
	pthread_cond_t cv;
	char *mp4;
} AJob;
static void aj_release(AJob *j) {
	if (__atomic_sub_fetch(&j->refs, 1, __ATOMIC_ACQ_REL)) return;
	pthread_mutex_destroy(&j->mu);
	pthread_cond_destroy(&j->cv);
	free(j->mp4);
	free(j);
}
/* a path's file name (the log's) */
static const char *base_of(const char *p) {
	const char *s = strrchr(p, '/'), *b = strrchr(p, '\\');
	if (b && (!s || b > s)) s = b;
	return s ? s + 1 : p;
}
static void *audio_thread(void *p) {
#if !defined(_WIN32) && !defined(XRC_NO_TOOLS)
	xrc_thread_name("bink-audio");
#endif
	AJob *j = (AJob *)p;
	unsigned n = 48000 / 25; /* (40 ms) */
	unsigned long long fed = 0;
	short *buf = 0;
	j->ch = 6;
	j->au = host_audio_open(48000, 6);
	if (!j->au) { j->ch = 2; j->au = host_audio_open(48000, 2); }
	if (j->au) {
		host_audio_pause(j->au, 1); /* (until the playback starts) */
		j->asrc = host_audio_src_open(j->mp4, 48000, j->ch);
	}
	if (!j->au) xrc_log("xrc: Bink audio: %s: no audio output (host_audio, above, says why): the movie plays silent, on the wall clock\n", base_of(j->mp4));
	else if (!j->asrc) xrc_log("xrc: Bink audio: %s: its audio does not decode: the movie plays silent, on the wall clock\n", base_of(j->mp4));
	else xrc_log("xrc: Bink audio: %s: output open, %u channels at 48000 Hz; waiting for the playback to start\n", base_of(j->mp4), j->ch);
	if (!j->au || !j->asrc) { /* (no output or no audio track: the wall clock) */
		if (j->asrc) host_audio_src_close(j->asrc);
		if (j->au) host_audio_close(j->au);
		j->au = 0; j->asrc = 0;
		__atomic_store_n(&j->ready, -1, __ATOMIC_RELEASE);
		aj_release(j);
		return 0;
	}
	__atomic_store_n(&j->ready, 1, __ATOMIC_SEQ_CST); /* (then stop read: seq_cst, against stop_audio's store of stop, then read of ready) */
	buf = (short *)malloc((size_t)n * j->ch * sizeof(short));
	while (!__atomic_load_n(&j->stop, __ATOMIC_SEQ_CST)) {
		unsigned got = buf ? host_audio_src_read(j->asrc, buf, n) : 0;
		{ /* (the launcher's Music / Voices volumes: hle_xaudio2.c xrc_movie_volume) */
			extern float xrc_movie_volume(void);
			float g = xrc_movie_volume();
			unsigned i;
			static float lim[3]; /* (a volume above 100%: limited -- hle_xaudio2.c xrc_limit_s16; one movie plays at a time) */
			extern void xrc_limit_s16(float *st, short *buf, unsigned frames, int ch, float g, unsigned rate);
			if (g > 1.0f) xrc_limit_s16(lim, buf, got, j->ch, g, 48000u);
			else if (g != 1.0f) for (i = 0; i < got * j->ch; i++) buf[i] = (short)((float)buf[i] * g);
		}
		if (!got || !host_audio_write(j->au, buf, got * j->ch * 2u)) break;
		fed += got;
	}
	xrc_log("xrc: Bink audio: %s: %s after %.1f s of sound\n", base_of(j->mp4), __atomic_load_n(&j->stop, __ATOMIC_ACQUIRE) ? "stopped" : "all decoded",
	        (double)fed / 48000.0);
	free(buf);
	__atomic_store_n(&j->eof, 1, __ATOMIC_RELEASE);
	pthread_mutex_lock(&j->mu);
	while (!j->stop) pthread_cond_wait(&j->cv, &j->mu);
	pthread_mutex_unlock(&j->mu);
	host_audio_src_close(j->asrc);
	host_audio_close(j->au);
	aj_release(j);
	return 0;
}
static void start_audio(Movie *m, const char *mp4) {
	AJob *j;
	pthread_t t;
	m->aj = 0;
#ifdef XRC_NO_AUDIO
	(void)mp4;
	return; /* built without audio: the movie on the wall clock, no audio thread */
#endif
	if (xrc_getenv("XRC_BINK_NO_AUDIO") || xrc_env_on("XRC_NO_AUDIO")) return; /* (XRC_NO_AUDIO: the launcher's Audio Off) */
	j = (AJob *)calloc(1, sizeof *j);
	j->mp4 = strdup(mp4);
	if (!j->mp4) { free(j); return; }
	pthread_mutex_init(&j->mu, 0);
	pthread_cond_init(&j->cv, 0);
	j->refs = 2;
	if (xrc_thread_big(&t, audio_thread, j) != 0) { j->refs = 1; aj_release(j); return; }
	pthread_detach(t);
	m->aj = j;
}
static void stop_audio(Movie *m) {
	AJob *j = m->aj;
	if (!j) return;
	m->aj = 0;
	/* stop first, then ready, both seq_cst -- the thread stores ready, then reads stop: one of the two sees the other's.
	 * The thread is told to stop before its first write, or its output is aborted (a write waiting on it returns).
	 * 2026-11-25: ready was read first -- the thread could store it and begin writing after that read, into an output
	 * still paused (until the playback starts): the write waited forever, the thread and its device never closed. All
	 * under mu: the thread closes the output only after it has seen stop there (its last wait) -- not under the abort */
	pthread_mutex_lock(&j->mu);
	__atomic_store_n(&j->stop, 1, __ATOMIC_SEQ_CST);
	if (__atomic_load_n(&j->ready, __ATOMIC_SEQ_CST) == 1) host_audio_abort(j->au);
	pthread_cond_signal(&j->cv);
	pthread_mutex_unlock(&j->mu);
	aj_release(j);
}
/* the audio output once open (0 while it is being opened, or without audio) */
static HostAudio *movie_au(Movie *m) {
	int r;
	if (!m->aj) return 0;
	r = __atomic_load_n(&m->aj->ready, __ATOMIC_ACQUIRE);
	if (r < 0) { stop_audio(m); return 0; } /* (none: the wall clock) */
	return r ? m->aj->au : 0;
}

/* 0: the MP4's video does not decode (nothing started) */
static int start_decoder(Movie *m, const char *mp4) {
	int k;
	m->vsrc = host_video_open(mp4, m->w, m->h); /* (the MP4 is in the game's own YUV: no conversion) */
	if (!m->vsrc) return 0;
	pthread_mutex_init(&m->m, 0);
	pthread_cond_init(&m->cv, 0);
	for (k = 0; k < RING; k++) m->ring[k] = (unsigned char *)malloc(fsize(m));
	m->rhead = m->rcount = m->eof = m->stop = 0;
	m->produced = 0;
	m->expand = xrc_movie_shader_bink(); /* (the shader is set for Bink2: the frames to its full range) */
	luts(); /* (here, before the reader: it only reads the tables) */
	m->have_thread = xrc_thread_big(&m->th, reader, m) == 0;
	if (!m->have_thread) m->eof = 1;
	return 1;
}
/* the decoder's first frame: 1 there (or still being decoded after 2 s -- slow, not broken), 0 none: the decoder ended
 * first -- an MP4 that opens but gives no frames (another pixel format; Android's decoder, a layout not known here) goes
 * to the next player, as one that does not open (2026-11-25: every frame black, the movie silent or not). The wait is
 * the one the first BinkDoFrame had (put_frame); without the GIL, the other guest threads (the sound) go on */
static int first_frame(Movie *m) {
	struct timespec ts;
	int ok, g = xrc_gil_held();
	if (g) xrc_gil_release();
	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_sec += 2;
	pthread_mutex_lock(&m->m);
	while (!m->rcount && !m->eof)
		if (pthread_cond_timedwait(&m->cv, &m->m, &ts) != 0) break;
	ok = m->rcount > 0 || !m->eof;
	pthread_mutex_unlock(&m->m);
	if (g) xrc_gil_acquire();
	return ok;
}

static void stop_decoder(Movie *m) {
	int k;
	if (m->blank) return; /* (none started) */
	if (m->have_thread) {
		pthread_mutex_lock(&m->m);
		m->stop = 1;
		pthread_cond_broadcast(&m->cv);
		pthread_mutex_unlock(&m->m);
		pthread_join(m->th, 0);
		m->have_thread = 0;
	}
	host_video_close(m->vsrc);
	m->vsrc = 0;
	for (k = 0; k < RING; k++) { free(m->ring[k]); m->ring[k] = 0; }
	pthread_mutex_destroy(&m->m);
	pthread_cond_destroy(&m->cv);
}

/* frame f (1-based) of the movie into the game's frame buffer idx (black if the decoder has none) */
static unsigned buf_w(const Movie *m) { return (m->w + 31u) & ~31u; }
static unsigned buf_h(const Movie *m) { return (m->h + 31u) & ~31u; }
/* the padding rows below the picture (buf_h): its last row repeated (nothing dark bleeds in where it is filtered) */
static void pad_rows(Movie *m, u32 yb, u32 yp, u32 ub, u32 up, u32 vb, u32 vp) {
	unsigned w = m->w, h = m->h, y;
	for (y = h; y < buf_h(m); y++) memcpy(xrc_mem + yb + y * yp, xrc_mem + yb + (h - 1) * yp, w);
	for (y = h / 2; y < buf_h(m) / 2; y++) {
		memcpy(xrc_mem + ub + y * up, xrc_mem + ub + (h / 2 - 1) * up, w / 2);
		memcpy(xrc_mem + vb + y * vp, xrc_mem + vb + (h / 2 - 1) * vp, w / 2);
	}
}
static void put_frame(Movie *m, unsigned f, int idx) {
	u32 fr = m->fb + 0x18 + 0x30 * (u32)idx;
	u32 yb = M32(fr + 0x04), yp = M32(fr + 0x08); /* Y */
	u32 vb = M32(fr + 0x10), vp = M32(fr + 0x14); /* cR */
	u32 ub = M32(fr + 0x1c), up = M32(fr + 0x20); /* cB */
	unsigned w = m->w, h = m->h, y;
	const unsigned char *src = 0;
	int slot = -1;
	if (!yb || !ub || !vb || yp < w || up < w / 2 || vp < w / 2) {
		if (!m->warned++) xrc_log("xrc: Bink: frame buffer %d is not set up (%08x/%u %08x/%u %08x/%u)\n", idx, yb, yp, ub, up, vb, vp);
		return;
	}
	if (m->blank) { /* (a skipped movie: black) */
		m->n_black++;
		m->last_put = f;
		for (y = 0; y < h; y++) memset(xrc_mem + yb + y * yp, xrc_movie_shader_bink() ? 0 : 16, w); /* (black in the range the shader reads) */
		for (y = 0; y < h / 2; y++) { memset(xrc_mem + ub + y * up, 128, w / 2); memset(xrc_mem + vb + y * vp, 128, w / 2); }
		pad_rows(m, yb, yp, ub, up, vb, vp);
		return;
	}
	double t0 = now_s(), t1;
	pthread_mutex_lock(&m->m);
	for (;;) {
		/* (frames before f: skipped) */
		while (m->rcount && m->ring_frame[m->rhead] < f) {
			m->rhead = (m->rhead + 1) % RING;
			m->rcount--;
			pthread_cond_broadcast(&m->cv);
		}
		if (m->rcount || m->eof) break;
		pthread_cond_wait(&m->cv, &m->m);
	}
	if (m->rcount && m->ring_frame[m->rhead] == f) { slot = m->rhead; src = m->ring[slot]; }
	pthread_mutex_unlock(&m->m);
	t1 = now_s();
	m->st_wait += t1 - t0;
	if (t1 - t0 > m->st_wait_max) m->st_wait_max = t1 - t0;
	if (src) m->n_ok++; else m->n_black++;
	m->last_put = f;
	if (!m->said_first++) xrc_log("xrc: Bink: %s: first frame (%u) into buffer %d, %s, %.2f s after BinkOpen\n", m->name, f, idx,
	                              src ? "decoded" : "BLACK: the decoder had none", now_s() - m->t_open);
	if (src) {
		const unsigned char *u = src + w * h, *v = u + (w / 2) * (h / 2);
		for (y = 0; y < h; y++) memcpy(xrc_mem + yb + y * yp, src + y * w, w);
		for (y = 0; y < h / 2; y++) {
			memcpy(xrc_mem + ub + y * up, u + y * (w / 2), w / 2);
			memcpy(xrc_mem + vb + y * vp, v + y * (w / 2), w / 2);
		}
		pad_rows(m, yb, yp, ub, up, vb, vp);
		m->st_copy += now_s() - t1;
		pthread_mutex_lock(&m->m);
		m->rhead = (m->rhead + 1) % RING; /* (the slot is still the head: only this thread consumes) */
		m->rcount--;
		pthread_cond_broadcast(&m->cv);
		pthread_mutex_unlock(&m->m);
		/* XRC_BINK_DUMP=N: frame N as the game's buffers hold it -> bink_frameN.yuv (yuv420p w x h) */
		if (xrc_tool_env("XRC_BINK_DUMP") && (unsigned)atoi(xrc_tool_env("XRC_BINK_DUMP")) == f) {
			char nm[64];
			FILE *o;
			snprintf(nm, sizeof nm, "bink_frame%u.yuv", f);
			o = fopen(nm, "wb");
			if (o) {
				for (y = 0; y < h; y++) fwrite(xrc_mem + yb + y * yp, 1, w, o);
				for (y = 0; y < h / 2; y++) fwrite(xrc_mem + ub + y * up, 1, w / 2, o);
				for (y = 0; y < h / 2; y++) fwrite(xrc_mem + vb + y * vp, 1, w / 2, o);
				fclose(o);
				xrc_log("xrc: Bink: frame %u -> %s (%ux%u yuv420p)\n", f, nm, w, h);
			}
		}
	} else {
		if (!m->warned++) xrc_log("xrc: Bink: no decoded frame %u: black\n", f);
		for (y = 0; y < h; y++) memset(xrc_mem + yb + y * yp, xrc_movie_shader_bink() ? 0 : 16, w); /* (black in the range the shader reads) */
		for (y = 0; y < h / 2; y++) { memset(xrc_mem + ub + y * up, 128, w / 2); memset(xrc_mem + vb + y * vp, 128, w / 2); }
		pad_rows(m, yb, yp, ub, up, vb, vp);
	}
}

/* ============================================================================================ the API */
static u32 io_open; /* BinkSetIO: the game's BINKIO open proc */

static Movie *mov_of(u32 g) {
	int k;
	for (k = 0; k < NMOV; k++) if (g && movs[k].g == g) { movs[k].last_call = now_s(); return &movs[k]; }
	return 0;
}
#define FRAMENUM(m) M32((m)->g + 0x0c)
static double period(const Movie *m) { return (double)m->den / m->num; }
static double due(const Movie *m, unsigned f) { return (f ? f - 1 : 0) * period(m); }
/* the movie's clock: seconds since frame 1 was due. The audio's play position while it plays; the wall clock before,
 * without audio, and after it has played out (continuing from where it ended) */
static double movie_time(Movie *m) {
	HostAudio *au = movie_au(m);
	if (m->a_run && !m->a_started && !m->paused) { /* the playback began while the audio was being opened */
		if (au) { m->a_started = 1; host_audio_pause(au, 0); }
		else if (m->aj && now_s() - m->a_run_t < 0.5) { /* (held at the waiting frame until the audio can start with it) */
			m->t0 = now_s() - due(m, FRAMENUM(m));
			return due(m, FRAMENUM(m));
		} else {
			if (m->aj) xrc_log("xrc: Bink: %s: the audio was not ready 0.5 s after the playback started: the movie goes on silent\n", m->name);
			stop_audio(m); m->a_run = 0;
		} /* (too slow, or no audio: the wall clock) */
	}
	if (au && m->a_started && !m->a_done) {
		double t = host_audio_time(au), w = now_s();
		if (t != m->a_last_t || m->paused || !m->a_last_wall) { m->a_last_t = t; m->a_last_wall = w; }
		else if (w - m->a_last_wall > 1.0) { /* (the output stopped playing: a device lost or stuck -- the movie must not stop with it) */
			xrc_log("xrc: Bink: %s: the audio output stopped at %.2f s for over 1 s: the movie goes on silent, on the wall clock\n", m->name, t);
			m->t0 = w - t;
			stop_audio(m);
			m->a_done = 1;
			return t;
		}
		if (!(__atomic_load_n(&m->aj->eof, __ATOMIC_ACQUIRE) && host_audio_idle(au))) return t;
		m->a_done = 1; /* (the audio is over: the wall clock from here) */
		m->t0 = now_s() - t;
		if (m->paused) m->paused_at = now_s();
	}
	return (m->paused ? m->paused_at : now_s()) - m->t0;
}
/* the playback starts (or resumes) */
static void run_clock(Movie *m) {
	HostAudio *au = movie_au(m);
	if (!m->said_run++)
		xrc_log("xrc: Bink: %s: playback started at frame %u, %.2f s after BinkOpen; audio %s\n", m->name, FRAMENUM(m), now_s() - m->t_open,
		        au ? "playing" : m->aj ? "still being opened (it starts when ready)" : "none");
	if (m->a_done || !m->aj) return;
	if (au) { m->a_started = 1; host_audio_pause(au, 0); }
	else if (!m->a_started) { m->a_run = 1; m->a_run_t = now_s(); } /* (still being opened: started by movie_time) */
}
static void sync_head(Movie *m) {
	M32(m->g + 0x00) = m->w;
	M32(m->g + 0x04) = m->h;
	M32(m->g + 0x08) = m->frames;
	M32(m->g + 0x14) = m->num;
	M32(m->g + 0x18) = m->den;
}

/* Two players, chosen per movie. The exe's Bink imports always come here; with the game's bink2w32.dll translated and
 * loaded (xrc_bink_dll.c: whenever it is there and the same DLL), BinkOpen tries the first choice (xrc_bink_prefer:
 * Bink2 or MP4, from Cutscene Files and what the movie folder has), then the other one, then a blank movie (below).
 * A movie the DLL opened keeps going to the DLL: each call on its handle is forwarded (fwd: the DLL's function on this
 * very call, its own ret pops the arguments). The setup calls go to both: the DLL keeps its state (memory, IO, sound
 * system, async threads) ready for any movie that falls back to it. The movie shader is set once for the first choice
, * (hle_d3d9.c movie_shader_colors): for Bink2's full range whenever the DLL is loaded, so MP4 frames (limited 16-235) are
 * expanded to it as they are decoded (conv_planes). Bink2's own buffers are never touched: they are its reference frames. */
#define NDLL 16
static u32 dll_h[NDLL]; /* the movies open in the DLL (when full the first is forgotten here: one the game opened over and never closed stays open in the DLL, as in retail) */
static int dll_slot(u32 h) {
	int k;
	for (k = 0; h && k < NDLL; k++) if (dll_h[k] == h) return k;
	return -1;
}
static int fwd(XCtx *c) {
	u32 t = xrc_bink_base ? xrc_bink_target(xrc_cur_import) : 0;
	if (!t) return 0;
	xrc_dispatch(c, t);
	return 1;
}
#define FWD_ALL() do { if (fwd(c)) return; } while (0)                       /* (setup: the DLL keeps it) */
#define FWD_DLL() do { if (dll_slot(A(0)) >= 0 && fwd(c)) return; } while (0) /* (a movie the DLL opened) */

static void hle_BinkSetMemory(XCtx *c) { FWD_ALL(); RET(0, 2); }
static void hle_BinkSetSoundSystem(XCtx *c) { FWD_ALL(); RET(0, 2); }
static void hle_BinkOpenXAudio2(XCtx *c) { FWD_ALL(); RET(0, 1); } /* (the DLL calls it through the pointer the game passed) */
static void hle_BinkSetSoundTrack(XCtx *c) { FWD_ALL(); RETV(2); }
static void hle_BinkSetIO(XCtx *c) { io_open = A(0); FWD_ALL(); RETV(1); }
static void hle_BinkSetIOSize(XCtx *c) { FWD_ALL(); RETV(1); }
static void hle_RADTimerRead(XCtx *c) { RET((u32)(unsigned long long)(now_s() * 1000.0), 0); }
static int decorated_nargs(const char *n) { const char *at = strrchr(n, '@'); return at ? atoi(at + 1) / 4 : 0; }
static void hle_BinkAsyncThread(XCtx *c) { FWD_ALL(); RET(1, decorated_nargs(xrc_cur_import)); } /* (per thread, not per movie) */

/* XRC_MOVIE_FAIL=mp4|bink|both (tools builds): that player fails every movie -- to test the fallbacks */
static int fail_test(const char *who) {
	const char *e = xrc_tool_env("XRC_MOVIE_FAIL");
	return e && (xrc_ieq(e, who) || xrc_ieq(e, "both"));
}
/* the DLL's BinkOpen on the game's arguments: its handle, or 0 */
static u32 dll_open(XCtx *c, u32 name, u32 flags, const char *wmp) {
	u32 t = xrc_bink_base ? xrc_bink_target("_BinkOpen@8") : 0, a[2] = {name, flags}, sp = c->esp, h;
	int k;
	if (!t) return 0;
	if (fail_test("bink")) { xrc_log("xrc: BinkOpen: Bink2 made to fail (XRC_MOVIE_FAIL)\n"); return 0; }
	for (k = 0; k < NDLL && dll_h[k]; k++) {}
	if (k == NDLL) { /* (full: the oldest is forgotten here -- the DLL keeps it -- so new movies still open) */
		memmove(dll_h, dll_h + 1, (NDLL - 1) * sizeof dll_h[0]);
		k = NDLL - 1;
		dll_h[k] = 0;
	}
	if (wmp[0] && xrc_host_size(wmp) <= (1 << 20)) { /* (cut down: Discard Movies -- not a movie Bink can play) */
		xrc_log("xrc: BinkOpen: %s is cut down (Discard Movies): not for Bink2\n", wmp);
		return 0;
	}
	c->esp = (c->esp - 0x40u) & ~15u;
	h = xrc_call_guest(c, t, 2, a) ? c->eax : 0;
	c->esp = sp;
	if (!h) return 0;
	dll_h[k] = h;
	return h;
}

/* BinkOpen(name, flags): which movie, from the file the game's reader opens */
static void hle_BinkOpen(XCtx *c) {
	u32 name = A(0), flags = A(1), sp = c->esp, k, h;
	char wmp[1024], mp4[1060];
	HostMovieStream st[64];
	unsigned long long off = 16;
	int ns = 0, si = 0, hdr = 0, bink_first = xrc_bink_prefer();
	size_t n;
	const char *skip = 0; /* (why the MP4 player does not play it) */
	Movie *m = 0;
	wmp[0] = mp4[0] = 0;
	if (!io_open) xrc_log("xrc: BinkOpen without BinkSetIO\n");
	else { /* the game's BINKIO open on a scratch BINKIO (0x120 bytes) below the stack, then its Close (slot 5) */
		u32 bio, a[3];
		xrc_last_open_path[0] = 0;
		c->esp = (c->esp - 0x200u) & ~15u;
		bio = c->esp;
		memset(xrc_mem + bio, 0, 0x120);
		c->esp -= 0x40;
		a[0] = bio; a[1] = name; a[2] = flags;
		if (xrc_call_guest(c, io_open, 3, a)) { a[0] = bio; xrc_call_guest(c, M32(bio + 20), 1, a); }
		c->esp = sp;
		snprintf(wmp, sizeof wmp, "%s", xrc_last_open_path);
	}
	n = strlen(wmp);
	if (n < 4 || !xrc_ieq(wmp + n - 4, ".wmp")) {
		xrc_log("xrc: BinkOpen(\"%s\"): the game's reader opened no .wmp (%s)\n", S(name), wmp[0] ? wmp : "nothing");
		skip = "no .wmp";
	} else {
		off = xrc_last_open_seek > 16 ? (unsigned long long)xrc_last_open_seek : 16; /* (the stream: where the reader seeked) */
		host_movie_stream_mp4(wmp, off, mp4, sizeof mp4);
		/* the stream's own header: frames and rate (the MP4 has its frames, cropped 736 -> 720 like tools/bink2mp4) */
		ns = host_movie_streams(wmp, st, (int)(sizeof st / sizeof st[0]));
		for (si = 0; si < ns && st[si].off != off; si++) {}
		if (si < ns) hdr = 1;
		else if (!ns) { xrc_log("xrc: BinkOpen: %s is no Bink 2 movie (cut down by Discard Movies, or damaged)\n", wmp); skip = "no header"; }
		else { xrc_log("xrc: BinkOpen: %s has no stream at %llu\n", wmp, off); skip = "no stream there"; }
	}
	/* a movie no player plays is still opened -- a blank movie of one frame, which ends at once: the game takes the
	 * movie's own end, as when one plays out. (BinkOpen failing made it skip the movie its own way, which after z016 --
	 * the opening -- left a black screen for its 2-3 minutes) */
	if (xrc_skip_movies()) { /* (XRC_SKIP_MOVIES: a developer's test switch, xrc_rt.c) */
		skip = "every cutscene skipped (XRC_SKIP_MOVIES)";
		bink_first = 0;
	} else {
		if (bink_first) { /* 1. Bink2 first */
			if ((h = dll_open(c, name, flags, wmp))) { xrc_log("xrc: BinkOpen: %s: Bink2 (the game's bink2w32.dll)\n", wmp[0] ? wmp : S(name)); RET(h, 2); }
			xrc_log("xrc: BinkOpen: %s: Bink2 did not open it: the MP4 player\n", wmp[0] ? wmp : S(name));
		}
		if (!skip) {
			FILE *f = fopen(mp4, "rb");
			if (!f) skip = "no MP4 (not converted)";
			else fclose(f);
		}
	}
	for (k = 0; k < NMOV; k++) if (!movs[k].g) { m = &movs[k]; break; }
	{
		static u32 slots[NMOV];
		int i, fresh = 0;
		if (!m) { /* (all in use: the movie the game left alone longest -- one it opened over and never closed, above) */
			m = &movs[0];
			for (k = 1; k < NMOV; k++) if (movs[k].last_call < m->last_call) m = &movs[k];
			xrc_log("xrc: BinkOpen: all %d movie slots in use: %s (no call for %.1f s, never closed) is closed for it\n", NMOV, m->name,
			        now_s() - m->last_call);
			stop_audio(m);
			stop_decoder(m);
			fresh = 1; /* (a new BINK struct: the old handle must never match this movie) */
		}
		i = (int)(m - movs);
		if (!slots[i] || fresh) slots[i] = xrc_alloc(0x400, 16); /* (BINK structs: kept for the run) */
		memset(m, 0, sizeof *m);
		m->g = slots[i];
	}
	m->last_call = now_s();
	if (hdr) {
		m->frames = st[si].frames;
		m->w = st[si].w;
		m->h = st[si].h;
		m->num = st[si].num;
		m->den = st[si].den;
		if (m->h == 736) m->h = 720;
	}
	if (!m->num || !m->den || !m->frames || !m->w || !m->h || m->w > 4096 || m->h > 4096) {
		if (hdr) { xrc_log("xrc: BinkOpen: %s: bad header\n", wmp); if (!skip) skip = "bad header"; }
		m->w = 1280; m->h = 720; m->num = 30; m->den = 1; m->frames = 1; /* (for the blank movie) */
	}
	snprintf(m->name, sizeof m->name, "%s", mp4[0] ? base_of(mp4) : wmp[0] ? base_of(wmp) : "(no file)");
	m->t_open = now_s();
	m->cur = -1; /* (no buffer decoded yet) */
	m->pending = -1;
	m->t0 = now_s();
	memset(xrc_mem + m->g, 0, 0x400);
	sync_head(m);
	FRAMENUM(m) = 1;
	if (!skip && fail_test("mp4")) skip = "made to fail (XRC_MOVIE_FAIL)";
	if (!skip && !start_decoder(m, mp4)) skip = "the MP4 does not decode";
	if (!skip && !first_frame(m)) { stop_decoder(m); skip = "the MP4's video gives no frames"; }
	if (!skip) { /* (an MP4 of another frame rate than its Bink movie -- a player's 60 fps upscale, White #64: its frames at
	              * the MP4's own rate and count, not the .wmp's: the game times the movie by FrameNum / FrameRate, +0xc
	              * +0x14 +0x18 to microseconds, 0x100a100, so its subtitles and its end keep their times) */
		unsigned vn, vd, vf;
		if (host_video_rate(m->vsrc, &vn, &vd, &vf)) {
			double rb = (double)m->num / m->den, rv = (double)vn / vd;
			if (rv > rb * 1.01 || rv < rb * 0.99) {
				xrc_log("xrc: BinkOpen: %s: the MP4 is %.3f fps (%u frames), the Bink movie %.3f fps (%u frames): played at the MP4's\n", base_of(mp4), rv, vf, rb, m->frames);
				m->num = vn; m->den = vd; m->frames = vf;
				sync_head(m);
			}
		}
	}
	if (skip && !bink_first && !xrc_skip_movies()) { /* 2. the MP4 player first, failed: Bink2 */
		if ((h = dll_open(c, name, flags, wmp))) {
			m->g = 0;
			xrc_log("xrc: BinkOpen: %s: not from its MP4 (%s): Bink2 (the game's bink2w32.dll)\n", wmp[0] ? wmp : S(name), skip);
			RET(h, 2);
		}
	}
	if (skip) {
		m->blank = 1;
		if (!hdr || m->frames < 1) m->frames = 1; /* (its header's length when known: the next frame jumps to the end, hle_BinkNextFrame) */
		sync_head(m);
		xrc_log("xrc: BinkOpen: %s: skipped (%s%s): a blank movie, at its end at once\n", wmp[0] ? wmp : S(name), skip,
		        xrc_bink_base ? "; Bink2 did not open it either" : "");
		RET(m->g, 2);
	}
	start_audio(m, mp4);
	if (ns > 1) xrc_log("xrc: BinkOpen: %s: stream %d of %d (at %llu)\n", wmp, si + 1, ns, off);
	xrc_log("xrc: BinkOpen: %s (the game opened %s at %llu), %ux%u, %u frames at %.3f fps, audio %s\n", mp4, wmp, off, m->w, m->h, m->frames, (double)m->num / m->den,
	        m->aj ? "opening (a thread)" : "none");
	RET(m->g, 2);
}

static void hle_BinkClose(XCtx *c) {
	xrc_movie_mark(0);
	{ int s = dll_slot(A(0)); if (s >= 0) { dll_h[s] = 0; if (fwd(c)) return; } }
	Movie *m = mov_of(A(0));
	if (m) {
		HostAudio *au = movie_au(m);
		xrc_log("xrc: Bink: %s closed after %.1f s: at frame %u of %u; %u decode calls (%u frames decoded, %u black), %u next-frame calls, "
		                "%u skipped, %u pause calls, playback %s; frame buffers %s; audio %s\n",
		        m->name, now_s() - m->t_open, FRAMENUM(m), m->frames, m->n_do, m->n_ok, m->n_black, m->n_next, m->n_skip, m->n_pause,
		        m->said_run ? "started" : "NEVER STARTED (no BinkPause(0))", m->fb ? "registered" : "NEVER REGISTERED",
		        au && m->a_started ? "played" : m->a_done ? "played out" : m->aj ? "opened, never started" : "none");
	}
	if (m && xrc_tool_env("XRC_MOVIE_LEAK_TEST")) { m->last_call = 0; RETV(1); } /* (test: the slot kept, as a movie opened over and never closed) */
	if (m) { stop_audio(m); stop_decoder(m); m->g = 0; }
	RETV(1);
}

/* BinkGetRealtime(bink, BINKREALTIME *rt, flags) */
static void hle_BinkGetRealtime(XCtx *c) {
	FWD_DLL();
	Movie *m = mov_of(A(0));
	u32 rt = A(1);
	if (m && rt) {
		memset(xrc_mem + rt, 0, 0x38); /* BINKREALTIME: 14 dwords (FF13's is on its stack: not a byte more) */
		M32(rt + 0x00) = FRAMENUM(m);
		M32(rt + 0x04) = m->num;
		M32(rt + 0x08) = m->den;
		M32(rt + 0x0c) = 1;
		M32(rt + 0x2c) = 0x600000; /* ReadBufferSize */
		M32(rt + 0x30) = 0x600000; /* ReadBufferUsed: full */
	}
	RETV(3);
}

static void hle_BinkGetFrameBuffersInfo(XCtx *c) {
	FWD_DLL();
	Movie *m = mov_of(A(0));
	u32 fb = A(1);
	if (m && fb) {
		memset(xrc_mem + fb, 0, 0x18 + 2 * 0x30);
		M32(fb + 0x00) = 2;          /* TotalFrames */
		/* YABufferWidth / Height, cRcBBufferWidth / Height: the movie's size padded to 32 as Bink's own buffers are
		 * (the movies are 1280x736 Bink files, 1280x720 pictures: buffers of 1280x736). Not 1280x720: the game
		 * takes a 1280x720 surface for a full-screen one and makes it the screen's size (0xeb4090 / 0xec1e90) -- at
		 * another resolution (-Width= / -Height=) the movie's Y texture became e.g. 1920x1080 with the 1280x720
		 * picture in its corner, the cR / cB ones not */
		M32(fb + 0x04) = buf_w(m);
		M32(fb + 0x08) = buf_h(m);
		M32(fb + 0x0c) = buf_w(m) / 2;
		M32(fb + 0x10) = buf_h(m) / 2;
		M32(fb + 0x14) = 0xffffffffu; /* FrameNum: the buffer shown; none until a frame is decoded (the game draws
		                               * nothing while it is negative: 0x1008aa3 / 0x1008d1b. 0 drew buffer 0 before
		                               * anything was in it: a green flash) */
	}
	RETV(2);
}
static void hle_BinkRegisterFrameBuffers(XCtx *c) {
	FWD_DLL();
	Movie *m = mov_of(A(0));
	if (m) m->fb = A(1);
	if (m && m->fb && !m->said_fb++) {
		u32 fb = m->fb, k;
		xrc_log("xrc: Bink: %s: frame buffers at %08x: %u buffers, Y %ux%u, cR/cB %ux%u\n", m->name, fb, M32(fb), M32(fb + 4), M32(fb + 8), M32(fb + 12), M32(fb + 16));
		for (k = 0; k < 2 && k < M32(fb); k++) {
			u32 fr = fb + 0x18 + 0x30 * k;
			xrc_log("xrc: Bink:   buffer %u: Y %08x pitch %u, cR %08x pitch %u, cB %08x pitch %u%s\n", k, M32(fr + 4), M32(fr + 8), M32(fr + 0x10),
			        M32(fr + 0x14), M32(fr + 0x1c), M32(fr + 0x20), M32(fr + 4) && M32(fr + 0x10) && M32(fr + 0x1c) ? "" : " (NOT SET: nothing can be shown)");
		}
	}
	RETV(2);
}
/* BinkDoFrameAsync(bink, thread, second thread): decoded at once (the frame is read ahead) */
static void hle_BinkDoFrameAsync(XCtx *c) {
	xrc_movie_mark(1); /* (a movie plays: its letterbox, hle_d3d9.c) */
	FWD_DLL();
	Movie *m = mov_of(A(0));
	if (m) m->n_do++;
	if (m && !m->fb && m->n_do == 1) xrc_log("xrc: Bink: %s: a decode call before the frame buffers are registered: nothing decoded\n", m->name);
	if (m && m->fb) {
		int total = (int)M32(m->fb);
		m->pending = m->cur < 0 ? 0 : (m->cur + 1) % (total > 0 ? total : 1);
		put_frame(m, FRAMENUM(m), m->pending);
	}
	RET(1, 3);
}
static void hle_BinkDoFrameAsyncWait(XCtx *c) {
	FWD_DLL();
	Movie *m = mov_of(A(0));
	if (m && m->pending >= 0) {
		m->cur = m->pending;
		m->pending = -1;
		if (m->fb) M32(m->fb + 0x14) = (u32)m->cur;
	}
	RET(1, 2);
}
static void hle_BinkNextFrame(XCtx *c) {
	xrc_movie_mark(1); /* (a movie plays: its letterbox, hle_d3d9.c) */
	FWD_DLL();
	Movie *m = mov_of(A(0));
	if (stats < 0) stats = xrc_tool_env("XRC_BINK_STATS") != 0;
	if (m && stats && !m->paused) {
		double t = now_s();
		if (m->st_last > 0 && t - m->st_last > m->st_gap_max) m->st_gap_max = t - m->st_last;
		if (movie_time(m) > due(m, FRAMENUM(m)) + period(m) * 0.5) m->st_late++;
		m->st_last = t;
		if (++m->st_shown % 300 == 0) {
			xrc_log("xrc: Bink frame %u: 300 shown, %u skipped, %u over half a frame late; decoder wait %.1f ms (max %.1f), copy %.1f ms; longest gap %.1f ms; clock %.3f s (frame due %.3f, audio %.3f, wall %.3f)\n",
			        FRAMENUM(m), m->st_skips, m->st_late, m->st_wait * 1e3, m->st_wait_max * 1e3, m->st_copy * 1e3, m->st_gap_max * 1e3,
			        movie_time(m), due(m, FRAMENUM(m)), movie_au(m) ? host_audio_time(movie_au(m)) : -1.0, now_s() - m->t0);
			m->st_skips = m->st_late = 0;
			m->st_wait = m->st_wait_max = m->st_copy = m->st_gap_max = 0;
		}
	}
	if (m) m->n_next++;
	if (m && m->blank) FRAMENUM(m) = m->frames; /* (a blank movie: at its last frame at once -- the game waits for the frame count its header gives, the opening z016 among them: a one-frame movie it never took as ended) */
	else
	if (m && FRAMENUM(m) < m->frames) FRAMENUM(m)++;
	RETV(1);
}
static void hle_BinkPause(XCtx *c) {
	FWD_DLL();
	Movie *m = mov_of(A(0));
	u32 p = A(1);
	if (m) {
		double t = now_s();
		m->n_pause++;
		if (p && !m->paused) {
			m->paused = 1;
			m->paused_at = t;
			if (movie_au(m) && m->a_started && !m->a_done) host_audio_pause(movie_au(m), 1);
		} else if (!p && m->paused) {
			m->paused = 0;
			m->a_last_wall = 0; /* (the time spent paused is not a stalled output: the stall check starts again -- #63) */
			/* wall clock: the frame waiting to be shown is due now (with audio: where the audio is) */
			m->t0 = t - due(m, FRAMENUM(m));
			run_clock(m);
		}
	}
	RET(p, 2);
}
/* 0: the next frame (FrameNum) is due */
static void hle_BinkWait(XCtx *c) {
	xrc_movie_mark(1); /* (a movie plays: its letterbox, hle_d3d9.c) */
	FWD_DLL();
	Movie *m = mov_of(A(0));
	if (!m) RET(0, 1);
	RET(m->paused || movie_time(m) < due(m, FRAMENUM(m)), 1);
}
static void hle_BinkShouldSkip(XCtx *c) {
	FWD_DLL();
	Movie *m = mov_of(A(0));
	if (!m || m->paused) RET(0, 1);
	if (movie_time(m) > due(m, FRAMENUM(m)) + period(m)) { m->st_skips++; m->n_skip++; RET(1, 1); }
	RET(0, 1);
}
static void hle_BinkSetSpeakerVolumes(XCtx *c) { FWD_DLL(); RETV(5); }

#define E(n, a) {"bink2w32.dll", "_" #n "@" #a, hle_##n}
const XrcImport xrc_hle_bink[] = {
	E(BinkSetMemory, 8), E(BinkSetSoundSystem, 8), E(BinkOpenXAudio2, 4), E(BinkSetSoundTrack, 8), E(BinkSetIO, 4),
	E(BinkSetIOSize, 4), E(BinkOpen, 8), E(BinkClose, 4), E(RADTimerRead, 0), E(BinkGetRealtime, 12),
	E(BinkGetFrameBuffersInfo, 8), E(BinkRegisterFrameBuffers, 8), E(BinkDoFrameAsync, 12), E(BinkDoFrameAsyncWait, 8),
	E(BinkNextFrame, 4), E(BinkPause, 8), E(BinkWait, 4), E(BinkShouldSkip, 4), E(BinkSetSpeakerVolumes, 20),
	{"bink2w32.dll", "_BinkStartAsyncThread@8", hle_BinkAsyncThread},
	{"bink2w32.dll", "_BinkRequestStopAsyncThread@4", hle_BinkAsyncThread},
	{"bink2w32.dll", "_BinkWaitStopAsyncThread@4", hle_BinkAsyncThread},
};
const unsigned xrc_hle_bink_n = sizeof xrc_hle_bink / sizeof xrc_hle_bink[0];
