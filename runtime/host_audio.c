/* host_audio.c - a PCM stream to the host's audio output (16-bit interleaved, any rate / 1, 2 or 6 channels), with
 * its own play position for A/V sync: the movies' sound (hle_bink.c) and the game's, mixed by the XAudio2 HLE
 * (hle_xaudio2.c) on every target.
 *   Android: AAudio (5.1 mixed down to stereo here when the device takes only that; there is no SDL2 there).
 *   iOS: an AudioQueue (AudioToolbox), fed as Android's is.
 *   the browser (Emscripten): Web Audio, an AudioWorklet reading the ring out of the shared memory (wasm/index.html).
 *   elsewhere: SDL2's audio queue (SDL converts to the device's channels and rate). Linux / macOS load SDL2 at run
 *     time; Windows links it in (sdl_static.c; since 2026-11-22 -- before, waveOut for the movies and the real
 *     XAudio2 for the game).
 *     XRC_NO_AUDIO=1: none (host_audio_open returns 0: callers keep time without audio).
 * host_audio_write blocks until the data is queued (a feeder thread's call); the others may be called from any
 * thread. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* (dladdr) */
#endif
#include <stdio.h>
#include "xrc_env.h" /* (the environment: xrc_getenv / xrc_setenv) */
#include <stdlib.h>
#include <string.h>
#include "host_audio.h"

/* every open output (host_audio_silence_all), under a spin lock (opens and closes are rare) */
#define NREG 16
static HostAudio *reg[NREG];
static volatile int reg_busy, silenced;
static int muted; /* (host_audio_mute_all: read by the output callbacks) */
void host_audio_mute_all(int on) { __atomic_store_n(&muted, on ? 1 : 0, __ATOMIC_RELAXED); }
static void reg_lock(void) { while (__sync_lock_test_and_set(&reg_busy, 1)) {} }
static void reg_unlock(void) { __sync_lock_release(&reg_busy); }
static void reg_set(HostAudio *from, HostAudio *to) {
	int k;
	reg_lock();
	for (k = 0; k < NREG; k++) if (reg[k] == from) { reg[k] = to; break; }
	reg_unlock();
}
static void out_silence(HostAudio *a); /* (per platform: paused, aborted) */
void host_audio_silence_all(void) {
	int k;
	reg_lock();
	silenced = 1;
	for (k = 0; k < NREG; k++) if (reg[k]) out_silence(reg[k]);
	reg_unlock();
}

#if defined(__ANDROID__) /* Android: AAudio (API 26), fed through a ring its callback reads */
#include <aaudio/AAudio.h>
#include <pthread.h>
#include <time.h>
struct HostAudio {
	AAudioStream *st;
	unsigned rate, in_ch, out_ch, block; /* block: an output frame's bytes */
	unsigned char *ring;
	unsigned long long cap;              /* the ring's bytes */
	unsigned long long w, r;             /* bytes queued / played in all (atomics) */
	volatile int stop;
	volatile int dead;                   /* the stream disconnected (aa_err): opened again by aa_tend */
	int32_t burst, xr_seen;              /* AAudio's burst (frames); its underrun count last seen */
	int grow;                            /* (XRC_AAUDIO_BURSTS set: the device buffer grown a burst at each underrun) */
	unsigned xruns, reopens;             /* the device's underruns in all (host_audio_xruns); streams opened again */
	unsigned long long retry_ns;         /* (a stream not opened again: tried again from then, each second) */
	int paused;                          /* (host_audio_pause: a stream opened again meanwhile stays paused) */
	pthread_mutex_t mu;                  /* (st: opened again on the mixer's / feeder's thread while another pauses or closes it) */
	double sm_raw, sm_t, sm_step, sm_last; /* host_audio_time's smoothing: the position last seen, when, its last step, the time last given */
};
#define MAX_QUEUED_MS 200
/* How AAudio plays (2026-11-25, sound cutting out on the S24 FE): a stream with a data callback has a buffer of its own
 * on the device side -- getBufferSizeInFrames of getBufferCapacityInFrames, in bursts of getFramesPerBurst -- that a
 * thread of AAudio's refills by calling aa_cb one burst at a time; when the callback is late the device plays
 * past the buffer: an underrun, counted by getXRunCount (Google's own advice: raise setBufferSizeInFrames a burst at a
 * time when that count grows). Performance mode NONE goes through the old AudioTrack path (its callback thread an
 * ordinary "AudioTrack" one at nice -16, here on the game's busy core); LOW_LATENCY gets the fast mixer / MMAP path and
 * a SCHED_FIFO callback thread from the audio server, run the moment its burst is due -- so aa_cb (a copy from the ring,
 * never a wait) is never late. The ring (MAX_QUEUED_MS, the mixer's target: hle_xaudio2.c) holds the slack for the game's
 * side. A disconnect (headphones pulled, Bluetooth) ends a stream: aa_err marks it, aa_tend opens a new one on the
 * mixer's thread (AAudio: not from the error callback). XRC_AAUDIO_MODE=lowlatency|powersaving (default: none asked for,
 * AAudio's own -- as v18, issue #31), XRC_AAUDIO_BURSTS=N: the device buffer's first size, growing on underruns to its
 * capacity (default: the size AAudio picks, left alone -- as v18). */
void xrc_android_audio_thread(void); /* (xrc_android.c) */
static aaudio_data_callback_result_t aa_cb(AAudioStream *st, void *ud, void *data, int32_t frames) {
	HostAudio *a = (HostAudio *)ud;
	static __thread int placed; /* (this callback thread put on its cores: once) */
	if (!placed) { placed = 1; xrc_android_audio_thread(); }
	unsigned long long want = (unsigned long long)frames * a->block, r = a->r;
	unsigned long long have = __atomic_load_n(&a->w, __ATOMIC_ACQUIRE) - r, n = have < want ? have : want, k = 0;
	(void)st;
	while (k < n) { /* (the ring wraps) */
		unsigned long long at = (r + k) % a->cap, run = a->cap - at < n - k ? a->cap - at : n - k;
		memcpy((unsigned char *)data + k, a->ring + at, run);
		k += run;
	}
	if (n < want) memset((unsigned char *)data + n, 0, want - n); /* (nothing queued: silence) */
	if (__atomic_load_n(&muted, __ATOMIC_RELAXED)) memset(data, 0, want); /* (muted: host_audio_mute_all -- consumed all the same) */
	__atomic_store_n(&a->r, r + n, __ATOMIC_RELEASE);
	return AAUDIO_CALLBACK_RESULT_CONTINUE;
}
static void aa_err(AAudioStream *st, void *ud, aaudio_result_t e) {
	(void)st;
	if (e == AAUDIO_ERROR_DISCONNECTED || e != AAUDIO_OK) ((HostAudio *)ud)->dead = 1;
}
/* a stream of ch channels at a->rate: a->st, its burst, its device buffer set; 0: none */
static int aa_stream(HostAudio *a, unsigned ch, int say) {
	static const char *mode_name[] = {"none", "power saving", "low latency"};
	const char *em = xrc_getenv("XRC_AAUDIO_MODE"), *eb = xrc_getenv("XRC_AAUDIO_BURSTS");
	aaudio_performance_mode_t pm = AAUDIO_PERFORMANCE_MODE_NONE; /* (v18 / issue #31: AAudio's own default -- no mode asked for) */
	AAudioStreamBuilder *b;
	int32_t cap, bursts = eb && atoi(eb) > 0 ? atoi(eb) : 0, got, mi; /* (0: the device buffer AAudio picks, as v18) */
	if (em && !strcmp(em, "lowlatency")) pm = AAUDIO_PERFORMANCE_MODE_LOW_LATENCY;
	else if (em && !strcmp(em, "powersaving")) pm = AAUDIO_PERFORMANCE_MODE_POWER_SAVING;
	a->st = 0;
	if (AAudio_createStreamBuilder(&b) != AAUDIO_OK) return 0;
	AAudioStreamBuilder_setSampleRate(b, (int32_t)a->rate);
	AAudioStreamBuilder_setChannelCount(b, (int32_t)ch);
	AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
	AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);
	if (pm != AAUDIO_PERFORMANCE_MODE_NONE) AAudioStreamBuilder_setPerformanceMode(b, pm);
	AAudioStreamBuilder_setDataCallback(b, aa_cb, a);
	AAudioStreamBuilder_setErrorCallback(b, aa_err, a);
	if (AAudioStreamBuilder_openStream(b, &a->st) != AAUDIO_OK) a->st = 0;
	AAudioStreamBuilder_delete(b);
	if (!a->st) return 0;
	a->out_ch = ch;
	a->burst = AAudioStream_getFramesPerBurst(a->st);
	cap = AAudioStream_getBufferCapacityInFrames(a->st);
	a->grow = bursts > 0;
	if (a->burst > 0 && bursts > 0) AAudioStream_setBufferSizeInFrames(a->st, a->burst * bursts < cap || cap <= 0 ? a->burst * bursts : cap);
	a->xr_seen = AAudioStream_getXRunCount(a->st);
	got = AAudioStream_getBufferSizeInFrames(a->st);
	mi = AAudioStream_getPerformanceMode(a->st);
	if (say)
		xrc_log("xrc: audio: AAudio stream: %s mode (asked %s), %s, bursts of %d frames, buffer %d of %d frames (%.1f ms), %d Hz\n",
		        mi >= AAUDIO_PERFORMANCE_MODE_NONE && mi <= AAUDIO_PERFORMANCE_MODE_LOW_LATENCY ? mode_name[mi - AAUDIO_PERFORMANCE_MODE_NONE] : "?",
		        mode_name[pm - AAUDIO_PERFORMANCE_MODE_NONE], AAudioStream_getSharingMode(a->st) == AAUDIO_SHARING_MODE_EXCLUSIVE ? "exclusive" : "shared",
		        a->burst, got, cap, got > 0 ? got * 1000.0 / AAudioStream_getSampleRate(a->st) : 0.0, AAudioStream_getSampleRate(a->st));
	return 1;
}
/* on the mixer's thread, each write: a disconnected stream opened again; the device's underruns counted, and its buffer
 * a burst bigger after each (up to its capacity) */
static void aa_tend(HostAudio *a) {
	int32_t xr;
	if (a->dead && !a->stop) { /* (no stream meanwhile: a->st 0 -- every use of it checks) */
		struct timespec ts;
		unsigned long long now;
		pthread_mutex_lock(&a->mu);
		AAudioStream *old = a->st;
		a->st = 0;
		pthread_mutex_unlock(&a->mu);
		if (old) {
			AAudioStream_requestStop(old);
			AAudioStream_close(old);
			a->reopens++;
		}
		clock_gettime(CLOCK_MONOTONIC, &ts);
		now = (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec;
		if (a->retry_ns && now < a->retry_ns) return;
		a->dead = 0; /* (before the new stream: one that dies as it opens marks it again) */
		pthread_mutex_lock(&a->mu);
		int ok = aa_stream(a, a->out_ch, !a->retry_ns);
		if (ok && !a->paused) AAudioStream_requestStart(a->st);
		pthread_mutex_unlock(&a->mu);
		if (ok) {
			a->retry_ns = 0;
			xrc_log("xrc: audio: AAudio stream disconnected (the output changed): opened again (%u)\n", a->reopens);
		} else {
			a->dead = 1;
			if (!a->retry_ns) xrc_log("xrc: audio: AAudio stream disconnected and not opened again: silent, tried again each second\n");
			a->retry_ns = now + 1000000000ull;
		}
		return;
	}
	if (!a->st) return;
	xr = AAudioStream_getXRunCount(a->st);
	if (xr > a->xr_seen) {
		int32_t size = AAudioStream_getBufferSizeInFrames(a->st), cap = AAudioStream_getBufferCapacityInFrames(a->st);
		a->xruns += (unsigned)(xr - a->xr_seen);
		a->xr_seen = xr;
		if (a->grow && a->burst > 0 && size + a->burst <= cap) {
			AAudioStream_setBufferSizeInFrames(a->st, size + a->burst);
			if (a->xruns <= 20) xrc_log("xrc: audio: AAudio underrun (%u in all): its buffer now %d frames\n", a->xruns, AAudioStream_getBufferSizeInFrames(a->st));
		}
	}
}
HostAudio *host_audio_open(unsigned rate, unsigned channels) {
#ifdef XRC_NO_AUDIO
	(void)rate; (void)channels;
	return 0; /* built without audio (-DXRC_NO_AUDIO) */
#endif
	HostAudio *a;
	/* stereo, the 5.1 mixed down here (2026-11-22: no voices on a phone -- a 6-channel stream asked for by its count
	 * alone is not 5.1 to every device: a stereo phone played channels 0 and 1, front left / right, and dropped the
	 * centre, where FF13's dialogue is). XRC_AUDIO_SURROUND=1: the game's channels (a 5.1 receiver) */
	const char *sur = xrc_getenv("XRC_AUDIO_SURROUND");
	unsigned tries[2] = {sur && atoi(sur) ? channels : 2, 2}, k;
	if (silenced || xrc_env_on("XRC_NO_AUDIO")) return 0;
	a = (HostAudio *)calloc(1, sizeof *a);
	if (!a) return 0;
	pthread_mutex_init(&a->mu, 0);
	a->rate = rate;
	for (k = 0; k < 2 && !a->st; k++) { /* (the stream's channels; a device that has no 5.1: stereo, mixed down here) */
		if (k && tries[k] == tries[0]) break;
		aa_stream(a, tries[k], 1);
	}
	if (!a->st) { xrc_log("xrc: audio: no AAudio output (%u Hz, %u channels)\n", rate, channels); free(a); return 0; }
	xrc_log("xrc: audio: AAudio output: %u channels at %u Hz%s\n", a->out_ch, rate, a->out_ch < channels ? " (the game's 5.1 mixed down to stereo here: XRC_AUDIO_SURROUND=1 for 5.1)" : "");
	if ((unsigned)AAudioStream_getSampleRate(a->st) != rate)
		xrc_log("xrc: audio: AAudio plays at %d Hz, not %u\n", AAudioStream_getSampleRate(a->st), rate);
	a->in_ch = channels;
	a->block = a->out_ch * 2;
	a->cap = (unsigned long long)rate * a->block; /* (a second) */
	a->ring = (unsigned char *)malloc(a->cap);
	if (!a->ring) { AAudioStream_close(a->st); free(a); return 0; }
	AAudioStream_requestStart(a->st);
	reg_set(0, a);
	return a;
}
unsigned host_audio_xruns(HostAudio *a) { return a ? a->xruns : 0; }
static unsigned queued_ms(HostAudio *a) {
	unsigned long long q = __atomic_load_n(&a->w, __ATOMIC_ACQUIRE) - __atomic_load_n(&a->r, __ATOMIC_ACQUIRE);
	return (unsigned)(q * 1000ull / ((unsigned long long)a->rate * a->block));
}
/* frames of in_ch channels into the ring (5.1 mixed down to stereo when the stream has 2); space there assumed */
static void put(HostAudio *a, const short *in, unsigned frames) {
	unsigned long long w = a->w;
	unsigned f, c;
	for (f = 0; f < frames; f++) {
		short o[8];
		if (a->out_ch == a->in_ch) for (c = 0; c < a->in_ch; c++) o[c] = in[f * a->in_ch + c];
		else if (a->in_ch == 6) { /* FL FR FC LFE SL SR */
			const short *s = in + f * 6;
			float l = (s[0] + 0.707f * s[2] + 0.707f * s[4]) * 0.586f, r = (s[1] + 0.707f * s[2] + 0.707f * s[5]) * 0.586f;
			o[0] = (short)(l > 32767 ? 32767 : l < -32768 ? -32768 : l);
			o[1] = (short)(r > 32767 ? 32767 : r < -32768 ? -32768 : r);
		} else { o[0] = in[f * a->in_ch]; o[1] = a->in_ch > 1 ? in[f * a->in_ch + 1] : o[0]; }
		for (c = 0; c < a->block; c++) a->ring[(w + c) % a->cap] = ((unsigned char *)o)[c];
		w += a->block;
	}
	__atomic_store_n(&a->w, w, __ATOMIC_RELEASE);
}
static unsigned ring_free_frames(HostAudio *a) {
	return (unsigned)((a->cap - (__atomic_load_n(&a->w, __ATOMIC_ACQUIRE) - __atomic_load_n(&a->r, __ATOMIC_ACQUIRE))) / a->block);
}
int host_audio_write(HostAudio *a, const void *pcm, unsigned bytes) {
	const short *in = (const short *)pcm;
	unsigned frames = bytes / (a->in_ch * 2);
	aa_tend(a);
	while (!a->stop && queued_ms(a) > MAX_QUEUED_MS) { struct timespec ts = {0, 5000000}; nanosleep(&ts, 0); }
	while (frames && !a->stop) {
		unsigned n = ring_free_frames(a);
		if (!n) { struct timespec ts = {0, 5000000}; nanosleep(&ts, 0); continue; }
		if (n > frames) n = frames;
		put(a, in, n);
		in += n * a->in_ch;
		frames -= n;
	}
	return !a->stop;
}
int host_audio_try_write(HostAudio *a, const void *pcm, unsigned bytes, unsigned max_ms) {
	unsigned frames = bytes / (a->in_ch * 2);
	aa_tend(a);
	if (a->stop || !a->st || queued_ms(a) > max_ms) return 0;
	if (frames > ring_free_frames(a)) frames = ring_free_frames(a);
	put(a, (const short *)pcm, frames);
	return 1;
}
unsigned host_audio_queued_ms(HostAudio *a) { return queued_ms(a); }
unsigned host_audio_device_us(HostAudio *a) {
	int32_t f = 0, r = 0;
	pthread_mutex_lock(&a->mu);
	if (a->st) { f = AAudioStream_getBufferSizeInFrames(a->st); r = AAudioStream_getSampleRate(a->st); }
	pthread_mutex_unlock(&a->mu);
	return f > 0 && r > 0 ? (unsigned)((unsigned long long)f * 1000000ull / (unsigned)r) : 0;
}
void host_audio_pause(HostAudio *a, int pause) {
	pthread_mutex_lock(&a->mu);
	a->paused = pause;
	if (a->st) { if (pause) AAudioStream_requestPause(a->st); else AAudioStream_requestStart(a->st); }
	pthread_mutex_unlock(&a->mu);
}
/* the play position (a movie's clock: hle_bink.c), smoothed. The ring's read count moves only when AAudio's callback
 * takes a chunk -- in mode NONE an AudioTrack-path buffer of tens of ms, unevenly -- so a 30 fps movie timed by it
 * showed frames in bursts and held others (2026-12-03 AlbaRecomp issue #14: movies stutter on Android, Bink and MP4
 * alike, both timed here). Now the time runs on in real time from each chunk, one chunk behind it, never past the count
 * nor backwards: an even clock (paused / starved: it stops at the count). XRC_AUDIO_CLOCK_RAW=1: the count itself. */
double host_audio_time(HostAudio *a) {
	static int raw_only = -1;
	struct timespec ts;
	double raw = (double)__atomic_load_n(&a->r, __ATOMIC_ACQUIRE) / ((double)a->rate * a->block), now, t;
	if (raw_only < 0) raw_only = xrc_env_on("XRC_AUDIO_CLOCK_RAW");
	if (raw_only) return raw;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	now = (double)ts.tv_sec + ts.tv_nsec * 1e-9;
	if (raw != a->sm_raw) {
		double d = raw - a->sm_raw;
		a->sm_step = a->sm_t > 0 && d > 0 && d < 0.25 ? d : 0; /* (a chunk; a jump -- the start, a seek -- not smoothed) */
		if (raw < a->sm_raw) a->sm_last = 0; /* (a new count: from it) */
		a->sm_raw = raw;
		a->sm_t = now;
	}
	t = raw - a->sm_step + (now - a->sm_t);
	if (t > raw) t = raw;
	if (t < a->sm_last) t = a->sm_last;
	return a->sm_last = t;
}
int host_audio_idle(HostAudio *a) { return queued_ms(a) == 0 && __atomic_load_n(&a->w, __ATOMIC_ACQUIRE) == __atomic_load_n(&a->r, __ATOMIC_ACQUIRE); }
void host_audio_abort(HostAudio *a) { a->stop = 1; }
static void out_silence(HostAudio *a) { a->stop = 1; pthread_mutex_lock(&a->mu); if (a->st) AAudioStream_requestPause(a->st); pthread_mutex_unlock(&a->mu); }
/* (2026-12-24) Before Android 11 AAudioStream_close may return while the last callback still runs (Google's Oboe waits
 * around the same race): what it reads -- the ring, this struct -- is kept until three more outputs have been closed */
static void aa_bury(HostAudio *a) {
	static HostAudio *old[3];
	static unsigned at;
	HostAudio *o;
	reg_lock();
	o = old[at]; old[at] = a; at = (at + 1) % 3;
	reg_unlock();
	if (o) { pthread_mutex_destroy(&o->mu); free(o->ring); free(o); }
}
void host_audio_close(HostAudio *a) {
	if (!a) return;
	reg_set(a, 0);
	a->stop = 1;
	pthread_mutex_lock(&a->mu);
	if (a->st) { AAudioStream_requestStop(a->st); AAudioStream_close(a->st); a->st = 0; }
	pthread_mutex_unlock(&a->mu);
	aa_bury(a);
}
#elif defined(__EMSCRIPTEN__) /* the browser: Web Audio -- an AudioWorklet (wasm/index.html xrcAudioOpen) reads the ring straight out of the shared wasm memory */
/* (2026-12-17) Stereo 16-bit frames in a ring of a second; its control words beside it -- [0] frames written, [1] frames
 * the worklet has read (both counting on, mod 2^32; the ring's length a power of two), [2] the worklet's heartbeat (one
 * more each render quantum), [3] paused, [4] stopped. The page resamples to its own rate (linear). While the page's audio
 * does not run -- before the player's first click or key (the browser's autoplay rule), or the context suspended -- what
 * is written is let go at the pace it would play: the game's mixer keeps its time and never waits on a silent page. */
#include <emscripten/emscripten.h>
#include <time.h>
struct HostAudio {
	int ctl[8];          /* (first: 4-aligned for the page's Int32Array) */
	short *ring;
	unsigned rate, in_ch, cap; /* cap: the ring's frames */
	unsigned long long idle_ns; /* (not running: when r was last moved on by the clock) */
	unsigned long long beat_ns; /* (when the worklet's heartbeat last changed) */
	int beat, id;
};
#define MAX_QUEUED_MS 200
static int web_ids;
static unsigned long long web_ns(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec; }
static unsigned w_of(HostAudio *a) { return (unsigned)__atomic_load_n(&a->ctl[0], __ATOMIC_ACQUIRE); }
static unsigned r_of(HostAudio *a) { return (unsigned)__atomic_load_n(&a->ctl[1], __ATOMIC_ACQUIRE); }
/* (the page's audio not running: the frames it would have played by now let go) */
static void web_idle(HostAudio *a) {
	unsigned long long now = web_ns(), n;
	unsigned w, r;
	int beat = __atomic_load_n(&a->ctl[2], __ATOMIC_ACQUIRE);
	if (beat != a->beat) { a->beat = beat; a->beat_ns = now; }
	if (a->beat_ns && now - a->beat_ns < 250000000ull) { a->idle_ns = 0; return; } /* (the worklet reading: it moves r) */
	if (!a->idle_ns || __atomic_load_n(&a->ctl[3], __ATOMIC_RELAXED)) { a->idle_ns = now; return; }
	n = (now - a->idle_ns) * a->rate / 1000000000ull;
	if (!n) return;
	a->idle_ns += n * 1000000000ull / a->rate;
	w = w_of(a); r = r_of(a);
	if (n > (unsigned long long)(w - r)) n = w - r;
	__atomic_store_n(&a->ctl[1], (int)(r + (unsigned)n), __ATOMIC_RELEASE);
}
HostAudio *host_audio_open(unsigned rate, unsigned channels) {
#ifdef XRC_NO_AUDIO
	(void)rate; (void)channels;
	return 0; /* built without audio (-DXRC_NO_AUDIO) */
#endif
	HostAudio *a;
	if (silenced || xrc_env_on("XRC_NO_AUDIO") || !rate || !channels) return 0;
	a = (HostAudio *)calloc(1, sizeof *a);
	if (!a) return 0;
	a->rate = rate; a->in_ch = channels;
	for (a->cap = 4096; a->cap < rate; a->cap <<= 1) {} /* (a second or more; a power of two: the counters wrap at 2^32) */
	a->ring = (short *)calloc((size_t)a->cap * 2, sizeof(short));
	if (!a->ring) { free(a); return 0; }
	a->id = ++web_ids;
	MAIN_THREAD_ASYNC_EM_ASM({ if (Module.xrcAudioOpen) Module.xrcAudioOpen(wasmMemory.buffer, $0, $1, $2, $3, $4, $5); },
	                         (double)a->id, (double)(uintptr_t)a->ring, (double)a->cap, (double)(uintptr_t)a->ctl, (double)(uintptr_t)&muted, (double)rate);
	xrc_log("xrc: audio: Web Audio output %d: %u channels at %u Hz%s (it starts with the first click or key on the page)\n", a->id, channels, rate,
	        channels > 2 ? ", mixed down to stereo" : "");
	reg_set(0, a);
	return a;
}
unsigned host_audio_xruns(HostAudio *a) { (void)a; return 0; }
static unsigned queued_ms(HostAudio *a) { web_idle(a); return (unsigned)((unsigned long long)(w_of(a) - r_of(a)) * 1000ull / a->rate); }
static void put(HostAudio *a, const short *in, unsigned frames) {
	unsigned w = w_of(a), f;
	for (f = 0; f < frames; f++, in += a->in_ch) {
		short *o = a->ring + (size_t)((w + f) % a->cap) * 2;
		if (a->in_ch == 6) { /* FL FR FC LFE SL SR */
			float l = (in[0] + 0.707f * in[2] + 0.707f * in[4]) * 0.586f, r = (in[1] + 0.707f * in[2] + 0.707f * in[5]) * 0.586f;
			o[0] = (short)(l > 32767 ? 32767 : l < -32768 ? -32768 : l);
			o[1] = (short)(r > 32767 ? 32767 : r < -32768 ? -32768 : r);
		} else { o[0] = in[0]; o[1] = a->in_ch > 1 ? in[1] : in[0]; }
	}
	__atomic_store_n(&a->ctl[0], (int)(w + frames), __ATOMIC_RELEASE);
}
static unsigned ring_free(HostAudio *a) { return a->cap - (w_of(a) - r_of(a)); }
int host_audio_write(HostAudio *a, const void *pcm, unsigned bytes) {
	const short *in = (const short *)pcm;
	unsigned frames = bytes / (a->in_ch * 2);
	while (!a->ctl[4] && queued_ms(a) > MAX_QUEUED_MS) { struct timespec ts = {0, 5000000}; nanosleep(&ts, 0); }
	while (frames && !a->ctl[4]) {
		unsigned n = ring_free(a);
		if (!n) { struct timespec ts = {0, 5000000}; nanosleep(&ts, 0); web_idle(a); continue; }
		if (n > frames) n = frames;
		put(a, in, n);
		in += n * a->in_ch;
		frames -= n;
	}
	return !a->ctl[4];
}
int host_audio_try_write(HostAudio *a, const void *pcm, unsigned bytes, unsigned max_ms) {
	unsigned frames = bytes / (a->in_ch * 2);
	if (a->ctl[4] || queued_ms(a) > max_ms) return 0;
	if (frames > ring_free(a)) frames = ring_free(a);
	put(a, (const short *)pcm, frames);
	return 1;
}
unsigned host_audio_queued_ms(HostAudio *a) { return queued_ms(a); }
unsigned host_audio_device_us(HostAudio *a) { (void)a; return 20000u; } /* (a render quantum and the browser's output: about 20 ms) */
void host_audio_pause(HostAudio *a, int pause) { __atomic_store_n(&a->ctl[3], pause ? 1 : 0, __ATOMIC_RELEASE); }
double host_audio_time(HostAudio *a) { web_idle(a); return (double)r_of(a) / (double)a->rate; }
int host_audio_idle(HostAudio *a) { web_idle(a); return w_of(a) == r_of(a); }
void host_audio_abort(HostAudio *a) { __atomic_store_n(&a->ctl[4], 1, __ATOMIC_RELEASE); }
static void out_silence(HostAudio *a) { __atomic_store_n(&a->ctl[4], 1, __ATOMIC_RELEASE); }
void host_audio_close(HostAudio *a) {
	if (!a) return;
	reg_set(a, 0);
	__atomic_store_n(&a->ctl[4], 1, __ATOMIC_RELEASE);
	MAIN_THREAD_ASYNC_EM_ASM({ if (Module.xrcAudioClose) Module.xrcAudioClose($0); }, (double)a->id);
	/* (the ring and the control words kept: the worklet may read them once more before the page drops it -- a few KB a
	 * movie, freed never; outputs are opened a handful of times a session) */
}
#elif defined(XRC_IOS) /* iOS: an AudioQueue (AudioToolbox), fed through a ring its callback reads -- as Android's AAudio */
#include <AudioToolbox/AudioQueue.h>
#include <time.h>
#define AQ_BUFS 3
#define AQ_MS 10 /* (each of the queue's buffers: 10 ms -- 30 ms in the device's hands) */
struct HostAudio {
	AudioQueueRef q;
	AudioQueueBufferRef buf[AQ_BUFS];
	unsigned rate, in_ch, out_ch, block, buf_bytes; /* block: an output frame's bytes */
	unsigned char *ring;
	unsigned long long cap;              /* the ring's bytes */
	unsigned long long w, r;             /* bytes queued / played in all (atomics) */
	volatile int stop, paused;
	unsigned long long check_ns;         /* (the queue's running state looked at again from then: aq_tend) */
	unsigned restarts;
};
#define MAX_QUEUED_MS 200
/* a buffer of the queue refilled from the ring (silence for what is not there) and given back to it: the queue's own thread */
static void aq_fill(HostAudio *a, AudioQueueBufferRef b) {
	unsigned long long want = a->buf_bytes, r = a->r;
	unsigned long long have = __atomic_load_n(&a->w, __ATOMIC_ACQUIRE) - r, n = have < want ? have : want, k = 0;
	unsigned char *data = (unsigned char *)b->mAudioData;
	while (k < n) { /* (the ring wraps) */
		unsigned long long at = (r + k) % a->cap, run = a->cap - at < n - k ? a->cap - at : n - k;
		memcpy(data + k, a->ring + at, run);
		k += run;
	}
	if (n < want) memset(data + n, 0, want - n);
	if (__atomic_load_n(&muted, __ATOMIC_RELAXED)) memset(data, 0, want); /* (muted: host_audio_mute_all -- consumed all the same) */
	__atomic_store_n(&a->r, r + n, __ATOMIC_RELEASE);
	b->mAudioDataByteSize = (UInt32)want;
	AudioQueueEnqueueBuffer(a->q, b, 0, 0);
}
static void aq_cb(void *ud, AudioQueueRef q, AudioQueueBufferRef b) {
	HostAudio *a = (HostAudio *)ud;
	(void)q;
	if (a->stop) return;
	aq_fill(a, b);
}
/* on the mixer's thread: a queue the system stopped (an interruption -- a call, Siri, the app in the background) started
 * again once it may be (looked at twice a second; not while muted: the app is not in front) */
static void aq_tend(HostAudio *a) {
	struct timespec ts;
	unsigned long long now;
	UInt32 run = 1, sz = sizeof run;
	if (a->paused || a->stop || __atomic_load_n(&muted, __ATOMIC_RELAXED)) return;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	now = (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec;
	if (now < a->check_ns) return;
	a->check_ns = now + 500000000ull;
	if (AudioQueueGetProperty(a->q, kAudioQueueProperty_IsRunning, &run, &sz) == 0 && !run) {
		OSStatus e = AudioQueueStart(a->q, 0);
		if (a->restarts++ < 20) xrc_log("xrc: audio: the AudioQueue had stopped (an interruption): started again (%d)\n", (int)e);
	}
}
HostAudio *host_audio_open(unsigned rate, unsigned channels) {
#ifdef XRC_NO_AUDIO
	(void)rate; (void)channels;
	return 0; /* built without audio (-DXRC_NO_AUDIO) */
#endif
	HostAudio *a;
	AudioStreamBasicDescription f;
	const char *sur = xrc_getenv("XRC_AUDIO_SURROUND");
	unsigned k;
	OSStatus e;
	if (silenced || xrc_env_on("XRC_NO_AUDIO")) return 0;
	a = (HostAudio *)calloc(1, sizeof *a);
	if (!a) return 0;
	a->rate = rate;
	a->in_ch = channels;
	a->out_ch = sur && atoi(sur) && channels == 6 ? 6 : 2; /* (stereo, the 5.1 mixed down here -- as Android) */
	a->block = a->out_ch * 2;
	memset(&f, 0, sizeof f);
	f.mSampleRate = rate;
	f.mFormatID = kAudioFormatLinearPCM;
	f.mFormatFlags = kLinearPCMFormatFlagIsSignedInteger | kLinearPCMFormatFlagIsPacked;
	f.mBitsPerChannel = 16;
	f.mChannelsPerFrame = a->out_ch;
	f.mBytesPerFrame = a->block;
	f.mFramesPerPacket = 1;
	f.mBytesPerPacket = a->block;
	if ((e = AudioQueueNewOutput(&f, aq_cb, a, 0, 0, 0, &a->q)) != 0) { /* (the queue's own thread for the callback) */
		xrc_log("xrc: audio: no AudioQueue output (%u Hz, %u channels): %d\n", rate, a->out_ch, (int)e);
		free(a);
		return 0;
	}
	a->cap = (unsigned long long)rate * a->block; /* (a second) */
	a->ring = (unsigned char *)malloc(a->cap);
	if (!a->ring) { AudioQueueDispose(a->q, 1); free(a); return 0; }
	a->buf_bytes = (rate * AQ_MS / 1000) * a->block;
	for (k = 0; k < AQ_BUFS; k++) {
		if (AudioQueueAllocateBuffer(a->q, a->buf_bytes, &a->buf[k]) != 0) { AudioQueueDispose(a->q, 1); free(a->ring); free(a); return 0; }
		memset(a->buf[k]->mAudioData, 0, a->buf_bytes);
		a->buf[k]->mAudioDataByteSize = a->buf_bytes;
		AudioQueueEnqueueBuffer(a->q, a->buf[k], 0, 0);
	}
	e = AudioQueueStart(a->q, 0);
	xrc_log("xrc: audio: AudioQueue output: %u channels at %u Hz%s, %d buffers of %d ms (%d)\n", a->out_ch, rate,
	        a->out_ch < channels ? " (the game's 5.1 mixed down to stereo here)" : "", AQ_BUFS, AQ_MS, (int)e);
	reg_set(0, a);
	return a;
}
unsigned host_audio_xruns(HostAudio *a) { (void)a; return 0; }
static unsigned queued_ms(HostAudio *a) {
	unsigned long long q = __atomic_load_n(&a->w, __ATOMIC_ACQUIRE) - __atomic_load_n(&a->r, __ATOMIC_ACQUIRE);
	return (unsigned)(q * 1000ull / ((unsigned long long)a->rate * a->block));
}
/* frames of in_ch channels into the ring (5.1 mixed down to stereo when the queue has 2); space there assumed */
static void put(HostAudio *a, const short *in, unsigned frames) {
	unsigned long long w = a->w;
	unsigned f, c;
	for (f = 0; f < frames; f++) {
		short o[8];
		if (a->out_ch == a->in_ch) for (c = 0; c < a->in_ch; c++) o[c] = in[f * a->in_ch + c];
		else if (a->in_ch == 6) { /* FL FR FC LFE SL SR */
			const short *s = in + f * 6;
			float l = (s[0] + 0.707f * s[2] + 0.707f * s[4]) * 0.586f, r = (s[1] + 0.707f * s[2] + 0.707f * s[5]) * 0.586f;
			o[0] = (short)(l > 32767 ? 32767 : l < -32768 ? -32768 : l);
			o[1] = (short)(r > 32767 ? 32767 : r < -32768 ? -32768 : r);
		} else { o[0] = in[f * a->in_ch]; o[1] = a->in_ch > 1 ? in[f * a->in_ch + 1] : o[0]; }
		for (c = 0; c < a->block; c++) a->ring[(w + c) % a->cap] = ((unsigned char *)o)[c];
		w += a->block;
	}
	__atomic_store_n(&a->w, w, __ATOMIC_RELEASE);
}
static unsigned ring_free_frames(HostAudio *a) {
	return (unsigned)((a->cap - (__atomic_load_n(&a->w, __ATOMIC_ACQUIRE) - __atomic_load_n(&a->r, __ATOMIC_ACQUIRE))) / a->block);
}
int host_audio_write(HostAudio *a, const void *pcm, unsigned bytes) {
	const short *in = (const short *)pcm;
	unsigned frames = bytes / (a->in_ch * 2);
	aq_tend(a);
	while (!a->stop && queued_ms(a) > MAX_QUEUED_MS) { struct timespec ts = {0, 5000000}; nanosleep(&ts, 0); }
	while (frames && !a->stop) {
		unsigned n = ring_free_frames(a);
		if (!n) { struct timespec ts = {0, 5000000}; nanosleep(&ts, 0); continue; }
		if (n > frames) n = frames;
		put(a, in, n);
		in += n * a->in_ch;
		frames -= n;
	}
	return !a->stop;
}
int host_audio_try_write(HostAudio *a, const void *pcm, unsigned bytes, unsigned max_ms) {
	unsigned frames = bytes / (a->in_ch * 2);
	aq_tend(a);
	if (a->stop || queued_ms(a) > max_ms) return 0;
	if (frames > ring_free_frames(a)) frames = ring_free_frames(a);
	put(a, (const short *)pcm, frames);
	return 1;
}
unsigned host_audio_queued_ms(HostAudio *a) { return queued_ms(a); }
unsigned host_audio_device_us(HostAudio *a) { (void)a; return AQ_BUFS * AQ_MS * 1000u; }
void host_audio_pause(HostAudio *a, int pause) { a->paused = pause; if (pause) AudioQueuePause(a->q); else AudioQueueStart(a->q, 0); }
double host_audio_time(HostAudio *a) { return (double)__atomic_load_n(&a->r, __ATOMIC_ACQUIRE) / ((double)a->rate * a->block); }
int host_audio_idle(HostAudio *a) { return queued_ms(a) == 0 && __atomic_load_n(&a->w, __ATOMIC_ACQUIRE) == __atomic_load_n(&a->r, __ATOMIC_ACQUIRE); }
void host_audio_abort(HostAudio *a) { a->stop = 1; }
static void out_silence(HostAudio *a) { AudioQueuePause(a->q); a->stop = 1; }
void host_audio_close(HostAudio *a) {
	if (!a) return;
	reg_set(a, 0);
	a->stop = 1;
	AudioQueueDispose(a->q, 1); /* (at once: its thread done with the ring before it is freed) */
	free(a->ring);
	free(a);
}
#else /* elsewhere: SDL2's audio queue (Linux / macOS: loaded at run time like the window; Windows: linked in -- sdl_static.c; no headers needed) */
#ifdef _WIN32
#define RTLD_NOW 2
#define RTLD_GLOBAL 0
#else
#include <dlfcn.h>
#endif
void *xrc_dlopen_sdl2(int flags); /* (xrc_rt.c) */
void *xrc_dlsym(void *lib, const char *name);
#include <time.h>
#include <math.h>
#include <pthread.h>
typedef struct { int freq; unsigned short format; unsigned char channels, silence; unsigned short samples, padding; unsigned size; void (*callback)(void *, unsigned char *, int); void *userdata; } SdlSpec;
static int (*InitSubSystem_)(unsigned);
static unsigned (*OpenAudioDevice_)(const char *, int, const SdlSpec *, SdlSpec *, int);
static int (*QueueAudio_)(unsigned, const void *, unsigned);
static unsigned (*GetQueuedAudioSize_)(unsigned);
static void (*PauseAudioDevice_)(unsigned, int);
static void (*CloseAudioDevice_)(unsigned);
static const char *(*GetError_)(void);
static const char *(*GetCurrentAudioDriver_)(void);
const char *xrc_sdl2_loaded(void); /* (xrc_rt.c: the SDL2 file loaded; Windows: linked in) */
/* the environment variables that change how SDL's sound opens: SDL's own, the sound servers', the library paths (a
 * launcher such as Steam sets them) and whether Steam started the game */
static void env_log(void) {
#ifdef _WIN32
	char **env = _environ;
#else
	extern char **environ;
	char **env = environ;
#endif
	static const char *const pre[] = {"SDL_", "PULSE", "PIPEWIRE", "ALSA", "AUDIODEV", "LD_LIBRARY_PATH=", "LD_PRELOAD=",
	                                  "DYLD_", "SteamAppId=", "SteamGameId=", "SteamClientLaunch=", "STEAM_RUNTIME", "FLATPAK_ID=", 0};
	int k, n = 0;
	for (; env && *env; env++)
		for (k = 0; pre[k]; k++)
			if (!strncmp(*env, pre[k], strlen(pre[k]))) {
				xrc_log("xrc: audio: environment: %.400s\n", *env);
				n++;
				break;
			}
	if (!n) xrc_log("xrc: audio: environment: none of SDL's, the sound servers' or Steam's variables set\n");
}
static int sdl_audio(void) {
	static int state; /* 0 not tried, 1 ok, -1 none */
	void *h;
	if (state) return state > 0;
	if (xrc_env_on("XRC_NO_AUDIO")) { /* (not kept: the in-game menu may turn the audio on later) */
		static int said;
		if (!said++) xrc_log("xrc: audio: off (XRC_NO_AUDIO)\n");
		return 0;
	}
	state = -1;
#ifndef _WIN32
	xrc_setenv("SDL_NO_SIGNAL_HANDLERS", "1", 0); /* (SIGINT / SIGTERM stay ours: SDL would make them an event) */
#endif
	if (!(h = xrc_dlopen_sdl2(RTLD_NOW | RTLD_GLOBAL))) { xrc_log("xrc: audio: no SDL2 library found (XRC_SDL_LIB=%s): no sound\n", xrc_getenv("XRC_SDL_LIB") ? xrc_getenv("XRC_SDL_LIB") : "not set"); return 0; }
#define SYM(n) if (!(*(void **)&n##_ = xrc_dlsym(h, "SDL_" #n))) { xrc_log("xrc: audio: the SDL2 library has no SDL_" #n ": no sound\n"); return 0; }
	SYM(InitSubSystem) SYM(OpenAudioDevice) SYM(QueueAudio) SYM(GetQueuedAudioSize) SYM(PauseAudioDevice) SYM(CloseAudioDevice) SYM(GetError)
#undef SYM
	{ /* (what a player's log needs when the sound differs between launches -- 2026-11-22: added to Steam, it broke:
	   * which SDL, and the environment it was started with) */
		void (*GetVersion_)(unsigned char *) = 0;
		unsigned char ver[3] = {0, 0, 0};
		const char *file = xrc_sdl2_loaded();
#ifndef _WIN32
		Dl_info di;
		void *f = xrc_dlsym(h, "SDL_Init");
		if (f && dladdr(f, &di) && di.dli_fname) file = di.dli_fname;
#endif
		*(void **)&GetVersion_ = xrc_dlsym(h, "SDL_GetVersion");
		if (GetVersion_) GetVersion_(ver);
		xrc_log("xrc: audio: SDL %u.%u.%u (%s)\n", ver[0], ver[1], ver[2], file);
		env_log();
	}
	if (InitSubSystem_(0x10) != 0) { xrc_log("xrc: audio: no SDL audio (%s)\n", GetError_()); return 0; } /* SDL_INIT_AUDIO */
	*(void **)&GetCurrentAudioDriver_ = xrc_dlsym(h, "SDL_GetCurrentAudioDriver");
	xrc_log("xrc: audio: SDL audio, driver %s\n", GetCurrentAudioDriver_ && GetCurrentAudioDriver_() ? GetCurrentAudioDriver_() : "?");
	state = 1;
	return 1;
}
/* The game's 5.1 (XAudio2's mastering voice and Bink are 5.1 here: Bink puts movie dialogue in the centre alone) on a
 * device that is not 5.1. SDL's own downmix ((FL + FC / 2 + BL) / 2.5) put everything 8 dB down and the dialogue 14,
 * under the music -- players on stereo heard muddy sound and cutscene voices barely or (older SDL2 builds on Linux,
 * channels dropped) not at all. So the device's channels are asked first (SDL_GetDefaultAudioInfo, 2.24+; else the
 * first device's spec; unknown: stereo) and, below 6, the stream opens as stereo and is mixed down here with XAudio2's
 * own 5.1-to-stereo levels (what the game hears natively on a stereo device: FL + 0.707 FC + 0.707 BL, the LFE
 * dropped), soft-limited instead of clipped. XRC_AUDIO_SURROUND=1: always 5.1 (SDL converts), 0: always stereo. */
static unsigned surround_ok(unsigned channels) {
	static int dev_ch = -1;
	const char *e = xrc_getenv("XRC_AUDIO_SURROUND");
	if (e && *e) return atoi(e) ? channels : 2;
	if (dev_ch < 0) {
		typedef struct { int freq; unsigned short format; unsigned char channels, silence; unsigned short samples, padding; unsigned size; void *cb, *ud; } Spec;
		int (*info)(char **, Spec *, int) = 0, (*spec)(int, int, Spec *) = 0;
		void (*sfree)(void *) = 0;
		Spec s;
		char *name = 0;
		void *h = xrc_dlopen_sdl2(RTLD_NOW | RTLD_GLOBAL);
		dev_ch = 0;
		if (h) { *(void **)&info = xrc_dlsym(h, "SDL_GetDefaultAudioInfo"); *(void **)&spec = xrc_dlsym(h, "SDL_GetAudioDeviceSpec"); *(void **)&sfree = xrc_dlsym(h, "SDL_free"); }
		memset(&s, 0, sizeof s);
		if (info && info(&name, &s, 0) == 0) dev_ch = s.channels;
		else if (spec && (memset(&s, 0, sizeof s), spec(0, 0, &s) == 0)) dev_ch = s.channels;
		xrc_log("xrc: audio: the output device has %d channels%s%s%s\n", dev_ch, dev_ch ? "" : " (not known: stereo assumed)", name ? ": " : "", name ? name : "");
		if (name && sfree) sfree(name);
	}
	return dev_ch >= 6 ? channels : 2;
}
static short soft16(float x) { /* (a soft knee from 85% of full scale up: loud passages are not hard-clipped) */
	const float t = 27852.0f, r = 32767.0f - 27852.0f;
	float m = x < 0 ? -x : x;
	if (m > t) m = t + r * tanhf((m - t) / r);
	return (short)(x < 0 ? -m : m);
}
static void mix51(const short *s, unsigned ch, short *o) { /* FL FR FC LFE BL BR (ch >= 6; others: the first two) */
	if (ch >= 6) {
		o[0] = soft16(s[0] + 0.7071f * s[2] + 0.7071f * s[4]);
		o[1] = soft16(s[1] + 0.7071f * s[2] + 0.7071f * s[5]);
	} else { o[0] = s[0]; o[1] = ch > 1 ? s[1] : s[0]; }
}
struct HostAudio {
	unsigned dev, rate, block; /* (block: a frame as written to SDL -- out_ch channels) */
	unsigned in_ch, out_ch;    /* the caller's channels; SDL's (2 when the game's 5.1 is mixed down here) */
	short *conv; unsigned conv_cap;
	unsigned long long queued; /* bytes queued in all (under mu, with the queue: host_audio_time) */
	pthread_mutex_t mu;
	unsigned dev_us;           /* the device's buffer (host_audio_device_us) */
	volatile int stop;
	int paused;
	int lost;                  /* (its device unplugged: host_audio_device_event) */
	unsigned tried;            /* (the devices' count of changes when it was last opened again: sdl_tend) */
};
#define MAX_QUEUED_MS 200
/* The output devices changing under us (2026-12-24; SDL's events, from the window's event loop). SDL moves the default
 * device's stream to another device on Windows and through the sound servers, but not when none was left: headphones or a
 * monitor's sound unplugged and put back, or a game started before its sound device was there, and the game stayed silent to
 * its end. Now an output whose device is gone is opened again at the next change of the devices (sdl_tend, on the thread
 * that writes to it), and one that never opened is asked for again then (hle_xaudio2.c, host_audio_devices). */
static unsigned dev_gen; /* (the changes seen) */
unsigned host_audio_devices(void) { return __atomic_load_n(&dev_gen, __ATOMIC_ACQUIRE); }
void host_audio_device_event(int added, unsigned id) {
	int k;
	if (!added) {
		reg_lock();
		for (k = 0; k < NREG; k++) if (reg[k] && reg[k]->dev == id) __atomic_store_n(&reg[k]->lost, 1, __ATOMIC_RELEASE);
		reg_unlock();
	}
	__atomic_add_fetch(&dev_gen, 1u, __ATOMIC_RELEASE);
}
static void sdl_spec(SdlSpec *w, unsigned rate, unsigned ch) {
	memset(w, 0, sizeof *w);
	w->freq = (int)rate;
	w->format = 0x8010; /* AUDIO_S16LSB */
	w->channels = (unsigned char)ch;
	w->samples = 512; /* (~10 ms at 48 kHz: what SDL takes from the queue at a time -- 1024 added ~11 ms more) */
}
/* (on the thread that writes: one per output) its device gone, and the devices changed since: opened again */
static void sdl_tend(HostAudio *a) {
	SdlSpec want, have;
	unsigned g, dev;
	if (!__atomic_load_n(&a->lost, __ATOMIC_ACQUIRE) || a->stop || (g = host_audio_devices()) == a->tried) return;
	a->tried = g;
	sdl_spec(&want, a->rate, a->out_ch);
	/* the dead one closed first: a driver with one output at a time (ALSA's hw devices) has no other to give before. (SDL's
	 * calls on device 0: nothing. What it had not played stays counted: host_audio_time goes past it, and so a movie's picture
	 * stays with the sound that follows) */
	pthread_mutex_lock(&a->mu);
	{ unsigned old = a->dev; a->dev = 0; if (old) CloseAudioDevice_(old); }
	pthread_mutex_unlock(&a->mu);
	if (!(dev = OpenAudioDevice_(0, 0, &want, &have, 0))) { xrc_log("xrc: audio: the output device is gone and there is no other (%s): silent until one comes\n", GetError_()); return; }
	pthread_mutex_lock(&a->mu);
	a->dev = dev;
	__atomic_store_n(&a->lost, 0, __ATOMIC_RELEASE);
	PauseAudioDevice_(dev, a->paused);
	pthread_mutex_unlock(&a->mu);
	xrc_log("xrc: audio: the output device changed: opened again (output %u)\n", dev);
}
HostAudio *host_audio_open(unsigned rate, unsigned channels) {
#ifdef XRC_NO_AUDIO
	(void)rate; (void)channels;
	return 0; /* built without audio (-DXRC_NO_AUDIO) */
#endif
	SdlSpec want, have;
	HostAudio *a;
	if (silenced || !sdl_audio()) return 0;
	sdl_spec(&want, rate, channels > 2 ? surround_ok(channels) : channels);
	a = (HostAudio *)calloc(1, sizeof *a);
	if (!a) return 0;
	a->tried = host_audio_devices();
	a->dev = OpenAudioDevice_(0, 0, &want, &have, 0); /* (0: SDL converts to the device's own format and channels) */
	if (!a->dev) { xrc_log("xrc: audio: no output for %u channels at %u Hz (%s)\n", channels, rate, GetError_()); free(a); return 0; }
	xrc_log("xrc: audio: output %u opened: %u channels at %u Hz asked, the device has %d at %d Hz (format %04x, %d-sample buffer)\n", a->dev, channels, rate,
	        (int)have.channels, have.freq, (unsigned)have.format, (int)have.samples);
	a->rate = rate;
	a->in_ch = channels; a->out_ch = want.channels;
	a->block = a->out_ch * 2;
	a->dev_us = have.freq > 0 ? (unsigned)((unsigned long long)have.samples * 1000000ull / (unsigned)have.freq) : 0;
	pthread_mutex_init(&a->mu, 0);
	if (a->out_ch < channels) xrc_log("xrc: audio: the game's %u channels mixed down to stereo here (the device is not 5.1; XRC_AUDIO_SURROUND=1: 5.1 anyway)\n", channels);
	PauseAudioDevice_(a->dev, 0);
	reg_set(0, a);
	return a;
}
static unsigned queued_ms(HostAudio *a) { return __atomic_load_n(&a->lost, __ATOMIC_ACQUIRE) ? 0 : (unsigned)((unsigned long long)GetQueuedAudioSize_(a->dev) * 1000ull / ((unsigned long long)a->rate * a->block)); }
/* bytes of in_ch-channel frames to SDL: as they are, or 5.1 mixed down to stereo (mix51) */
static void queue(HostAudio *a, const void *pcm, unsigned bytes) {
	unsigned frames = bytes / (a->in_ch * 2), f;
	if (!frames) return;
	if (a->in_ch != a->out_ch) {
		const short *s = (const short *)pcm;
		if (frames * 2 > a->conv_cap) {
			short *nc = (short *)realloc(a->conv, (size_t)frames * 4 * sizeof(short));
			if (!nc) return;
			a->conv = nc; a->conv_cap = frames * 4;
		}
		for (f = 0; f < frames; f++, s += a->in_ch) mix51(s, a->in_ch, a->conv + f * 2);
		pcm = a->conv;
	}
	bytes = frames * a->block;
	pthread_mutex_lock(&a->mu); /* (with the count: host_audio_time sees both or neither) */
	if (!a->lost && QueueAudio_(a->dev, pcm, bytes) == 0) a->queued += bytes;
	pthread_mutex_unlock(&a->mu);
}
int host_audio_write(HostAudio *a, const void *pcm, unsigned bytes) {
	/* (its device gone: held here until there is another -- a movie's sound does not run on unheard; the movie goes on alone after
	 * 1 s: hle_bink.c movie_time) */
	for (;;) {
		struct timespec ts = {0, 5000000};
		sdl_tend(a);
		if (a->stop || (!__atomic_load_n(&a->lost, __ATOMIC_ACQUIRE) && queued_ms(a) <= MAX_QUEUED_MS)) break;
		nanosleep(&ts, 0);
	}
	if (a->stop) return 0;
	queue(a, pcm, bytes);
	return 1;
}
int host_audio_try_write(HostAudio *a, const void *pcm, unsigned bytes, unsigned max_ms) {
	sdl_tend(a);
	if (a->stop || queued_ms(a) > max_ms) return 0;
	queue(a, pcm, bytes);
	return 1;
}
unsigned host_audio_queued_ms(HostAudio *a) { return queued_ms(a); }
unsigned host_audio_device_us(HostAudio *a) { return a->dev_us; }
unsigned host_audio_xruns(HostAudio *a) { (void)a; return 0; } /* (SDL: not counted) */
void host_audio_pause(HostAudio *a, int pause) { pthread_mutex_lock(&a->mu); a->paused = pause; PauseAudioDevice_(a->dev, pause); pthread_mutex_unlock(&a->mu); }
/* the queue's size and the count of all queued, read together (2026-11-25: a write between the two -- the movie's feeder
 * thread -- made the time jump back by a write's length, or to 0 when the queue was read after it and the count before) */
double host_audio_time(HostAudio *a) {
	unsigned long long q, w;
	pthread_mutex_lock(&a->mu);
	q = GetQueuedAudioSize_(a->dev);
	w = a->queued;
	pthread_mutex_unlock(&a->mu);
	return q > w ? 0 : (double)(w - q) / ((double)a->rate * a->block);
}
int host_audio_idle(HostAudio *a) { return queued_ms(a) == 0 && (a->lost || GetQueuedAudioSize_(a->dev) == 0); }
void host_audio_abort(HostAudio *a) { a->stop = 1; }
static void out_silence(HostAudio *a) { PauseAudioDevice_(a->dev, 1); a->stop = 1; }
void host_audio_close(HostAudio *a) {
	if (!a) return;
	reg_set(a, 0);
	a->stop = 1;
	CloseAudioDevice_(a->dev);
	pthread_mutex_destroy(&a->mu);
	free(a->conv);
	free(a);
}
#endif
#if defined(__ANDROID__) || defined(__EMSCRIPTEN__) || defined(XRC_IOS) /* (these follow their devices by themselves, or in aa_tend / aq_tend) */
unsigned host_audio_devices(void) { return 0; }
void host_audio_device_event(int added, unsigned id) { (void)added; (void)id; }
#endif
