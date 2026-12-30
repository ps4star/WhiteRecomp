/* hle_xaudio2.c -- XAudio2 2.7 (the DirectX June 2010 runtime the game creates with CoCreateInstance), silent.
 *
 * The engine keeps time without making sound: a started source voice consumes its queued buffers at its sample rate
 * (times its frequency ratio), and the game's callbacks run as XAudio2 runs them -- from the engine's own thread, a
 * guest thread whose start routine is the HLE loop below, once per 10 ms pass:
 *   engine OnProcessingPassStart; per started source voice OnVoiceProcessingPassStart(bytes required),
 *   OnBufferStart / OnLoopEnd / OnBufferEnd / OnStreamEnd as its buffers play, OnVoiceProcessingPassEnd;
 *   engine OnProcessingPassEnd.
 * Streaming code that refills from OnBufferEnd or waits for BuffersQueued to drop therefore moves on. Operation sets
 * are applied at once (CommitChanges has nothing left to do). Effects (CLSID_AudioReverb objects in effect chains)
 * are accepted and do nothing.
 * The mixer (every target but the reference one, whose real XAudio2 plays): each pass, the samples a source voice
 * consumes are decoded (PCM 8 / 16 bit, float, MS-ADPCM), resampled (linear) to its destinations' rate and mixed into
 * them with its volume, channel volumes and output matrix (XAudio2's default matrices when not set); submix voices then
 * mix into theirs in processing-stage order, and the mastering voice goes to the host output (host_audio.c). Not
 * rendered: effects (reverb), filters. XRC_NO_AUDIO=1: silent (the engine still keeps time); XRC_XA2_DUMP=FILE: the
 * mix also as raw 16-bit PCM; XRC_XA2_LOG=1: the source formats and output underruns.
 *
 * Objects are {vtable, index} in guest memory; vtable slots are imports "IXAudio2::Method", "IXAudio2Voice::Method"
 * (the methods all voices share) and "IXAudio2SourceVoice::Method" (xrc_import_slot). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <math.h>
#include "xrc_rt.h"
#include "host_audio.h"

#define A(i) xrc_arg(c, (i))
#define RET(v, n) do { c->eax = (u32)(v); xrc_stdcall_ret(c, (n)); return; } while (0)
#define DLL "XAudio2_7.dll"

#define S_OK 0u
#define E_NOINTERFACE 0x80004002u
#define E_INVALIDARG 0x80070057u
#define XAUDIO2_E_INVALID_CALL 0x88960001u

static unsigned long long now_us(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (unsigned long long)ts.tv_sec * 1000000ull + (unsigned long long)ts.tv_nsec / 1000ull;
}

/* ============================================================================================ vtables */
#define I_XA2(X) X(QueryInterface, 3) X(AddRef, 1) X(Release, 1) X(GetDeviceCount, 2) X(GetDeviceDetails, 3) \
	X(Initialize, 3) X(RegisterForCallbacks, 2) X(UnregisterForCallbacks, 2) X(CreateSourceVoice, 8) \
	X(CreateSubmixVoice, 8) X(CreateMasteringVoice, 7) X(StartEngine, 1) X(StopEngine, 1) X(CommitChanges, 2) \
	X(GetPerformanceData, 2) X(SetDebugConfiguration, 3)
#define I_VOICE(X) X(GetVoiceDetails, 2) X(SetOutputVoices, 2) X(SetEffectChain, 2) X(EnableEffect, 3) \
	X(DisableEffect, 3) X(GetEffectState, 3) X(SetEffectParameters, 5) X(GetEffectParameters, 4) \
	X(SetFilterParameters, 3) X(GetFilterParameters, 2) X(SetOutputFilterParameters, 4) \
	X(GetOutputFilterParameters, 3) X(SetVolume, 3) X(GetVolume, 2) X(SetChannelVolumes, 4) \
	X(GetChannelVolumes, 3) X(SetOutputMatrix, 6) X(GetOutputMatrix, 5) X(DestroyVoice, 1)
#define I_SRC(X) X(Start, 3) X(Stop, 3) X(SubmitSourceBuffer, 3) X(FlushSourceBuffers, 1) X(Discontinuity, 1) \
	X(ExitLoop, 2) X(GetState, 2) X(SetFrequencyRatio, 3) X(GetFrequencyRatio, 2) X(SetSourceSampleRate, 2)
#define I_UNK(X) X(QueryInterface, 3) X(AddRef, 1) X(Release, 1)
#define NAME(m, a) #m,
static const char *const xa2_m[] = {I_XA2(NAME)};
static const char *const voice_m[] = {I_VOICE(NAME)};
static const char *const src_m[] = {I_SRC(NAME)};
static const char *const unk_m[] = {I_UNK(NAME)};
#define N_XA2 (int)(sizeof xa2_m / sizeof xa2_m[0])
#define N_VOICE (int)(sizeof voice_m / sizeof voice_m[0])
#define N_SRC (int)(sizeof src_m / sizeof src_m[0])
#define N_UNK (int)(sizeof unk_m / sizeof unk_m[0])

static void fill(u32 vt, int at, const char *iface, const char *const *m, int n) {
	char nm[96];
	int k;
	for (k = 0; k < n; k++) {
		snprintf(nm, sizeof nm, "%s::%s", iface, m[k]);
		M32(vt + 4u * (u32)(at + k)) = xrc_import_slot(DLL, nm);
	}
}
static u32 vt_xa2, vt_src, vt_voice, vt_reverb;
static void make_vtables(void) {
	if (vt_xa2) return;
	vt_xa2 = xrc_heap_alloc(4u * N_XA2, 1);
	fill(vt_xa2, 0, "IXAudio2", xa2_m, N_XA2);
	vt_voice = xrc_heap_alloc(4u * N_VOICE, 1); /* submix and mastering voices */
	fill(vt_voice, 0, "IXAudio2Voice", voice_m, N_VOICE);
	vt_src = xrc_heap_alloc(4u * (N_VOICE + N_SRC), 1);
	fill(vt_src, 0, "IXAudio2Voice", voice_m, N_VOICE);
	fill(vt_src, N_VOICE, "IXAudio2SourceVoice", src_m, N_SRC);
	vt_reverb = xrc_heap_alloc(4u * N_UNK, 1);
	fill(vt_reverb, 0, "XAPOReverb", unk_m, N_UNK);
}

/* ============================================================================================ state */
enum { V_SOURCE = 1, V_SUBMIX, V_MASTER };
typedef struct { u32 flags, bytes, data, play_begin, play_len, loop_begin, loop_len, loop_count, ctx; } Buf; /* XAUDIO2_BUFFER */
#define MAXQ 64 /* XAUDIO2_MAX_QUEUED_BUFFERS */
#define RH 8    /* (a submix voice's frames kept from its last pass: submix_send's taps reach 5 back at 44.1 -> 48 kHz, 8 at 4:1) */
typedef struct {
	int kind, alive, started;
	u32 obj, cb, flags, channels, rate, block, tag, spb; /* spb: samples per block (ADPCM), else 1 */
	u32 avg_bytes;
	float volume, ratio, max_ratio;
	Buf q[MAXQ];
	int qhead, qn;
	/* the buffer at the queue head: its play position (samples from its start), whether OnBufferStart ran, loops
	 * left (XAUDIO2_LOOP_INFINITE = 255) */
	double pos;
	int head_started, loops_left;
	unsigned long long played; /* SamplesPlayed */
	double played_frac;        /* (its fraction: a pass at 44.1 kHz plays 441.x samples -- truncated each pass, ~0.5 s lost per 10 minutes) */
	u32 flushed[MAXQ]; /* contexts of flushed buffers, ended (OnBufferEnd) on the next pass */
	int nflushed;
	unsigned long long removed; /* buffers taken off the queue (ended or flushed) */
	/* routing: sends (nsend -1: the default, the mastering voice), output matrices per send (has_mat), channel volumes,
	 * processing stage (submix) */
	int nsend;
	u32 send[8];
	float mat[8][64];
	u8 has_mat[8];
	float chvol[8];
	u32 stage, bits;
	/* the mixer: a source's resampling position (in its head buffer's samples) and output frame this pass; a submix /
	 * mastering voice's input for this pass (in_n frames of channels floats) */
	double acc;
	int oi, mix_cnt;
	unsigned st_passes, st_starved, st_submits; unsigned long long st_bytes, st_qn, st_played; unsigned st_flush, st_stop, st_start, st_ends, st_getstate; /* (XRC_XA2_LOG) */
	float *in;
	int in_n, in_cap;
	double in_carry;
	float hist[2][8];          /* (a submix voice: the last 2 frames of its previous pass -- the rate change to its destinations is
	                            * interpolated across passes, see mix_end; XRC_XA2_SUBMIX_RESAMPLE=0's) */
	int hist_n;
	/* a submix voice's rate change on a continuous phase (submix_send): per send, a same-rate one's whole-frame read offset
	 * (rs, rs_ok: set); the last RH frames of the previous pass (rh, the newest last); its in_carry before this pass */
	int rs[8];
	u8 rs_ok[8];
	float rh[RH][8];
	double in_carry0;
	/* a source's seams (mix_seg): its head buffer's current run of frames starts at seg_lo (its start, or the loop's after
	 * a wrap), and sprev is the stream's frame before it (sprev_ok: there is one -- the previous buffer's last, the loop's) */
	long long seg_lo;
	float sprev[8];
	int sprev_ok;
	signed char catk; /* its category (CAT_*; -1 none: catg) -- the volume read each pass, the in-game menu changes it */
	float catg; /* the launcher's volume for this voice's sound category (cat_volume: 1, or Music / Sound Effects / Voices) */
	u32 cache_key[2];          /* ADPCM: the decoded blocks (data address + block index + 1) */
	short *cache[2];
	int cache_next;
	unsigned long long dead_pass; /* (destroyed: the engine pass it was in; its slot is reused two passes later) */
} Voice;
#define MAXVOICES 4096
static Voice voices[MAXVOICES];
static int nvoices;
static u32 engine_obj, engine_refs = 1, engine_cbs[16];
static int nengine_cbs, engine_running, engine_thread;
static unsigned long long engine_passes; /* (the engine thread's passes so far) */

static Voice *voice_of(u32 obj) {
	u32 i = M32(obj + 4);
	if (i >= (u32)nvoices || voices[i].obj != obj || !voices[i].alive) xrc_fatal(0, "xaudio2: %08x is not a live voice", obj);
	return &voices[i];
}
static u32 new_voice(int kind, u32 vt) {
	u32 o = xrc_heap_alloc(16, 1), vi;
	Voice *v;
	int k, any = -1;
	/* a destroyed voice's slot again (2026-11-22: the game makes and destroys a voice for nearly every sound -- with
	 * the slots never reused, all 4096 were gone after ~10 minutes of play and the game stopped with "too many voices").
	 * Not one destroyed in this pass or the last: a pass still walking the voices may look at it. A stale handle to
	 * the old voice stays an error (voice_of: the slot's guest object differs -- objects are not freed) */
	for (k = 0; k < nvoices; k++)
		if (!voices[k].alive) {
			if (engine_passes > voices[k].dead_pass + 1) break;
			if (any < 0) any = k;
		}
	if (k == nvoices && nvoices == MAXVOICES) k = any; /* (the engine stopped: any destroyed one) */
	if (k < 0) xrc_fatal(0, "xaudio2: too many voices (%d alive)", MAXVOICES);
	vi = (u32)k;
	v = &voices[vi];
	if (vi < (u32)nvoices) { free(v->in); free(v->cache[0]); free(v->cache[1]); } /* (its old buffers) */
	else nvoices++;
	memset(v, 0, sizeof *v);
	v->kind = kind;
	v->alive = 1;
	v->obj = o;
	v->volume = 1.0f;
	v->ratio = 1.0f;
	v->catg = 1.0f;
	v->catk = -1;
	v->nsend = -1;
	{ int k; for (k = 0; k < 8; k++) v->chvol[k] = 1.0f; }
	M32(o) = vt;
	M32(o + 4) = vi;
	return o;
}

/* the samples a buffer plays once (PlayLength, else all its data) */
static u32 buf_samples(const Voice *v, const Buf *b) {
	if (b->play_len) return b->play_len;
	if (v->tag == 0x161 || v->tag == 0x166) /* xWMA: by the average byte rate */
		return v->avg_bytes ? (u32)((unsigned long long)b->bytes * v->rate / v->avg_bytes) : 0;
	return v->block ? b->bytes / v->block * v->spb : 0;
}

/* ============================================================================================ the engine thread */
static void cb_call(XCtx *c, u32 obj, int slot, int nargs, u32 a1, u32 a2) {
	u32 args[3];
	if (!obj) return;
	args[0] = obj; args[1] = a1; args[2] = a2;
	xrc_call_guest(c, M32(M32(obj) + 4u * (u32)slot), nargs, args);
}
/* ============================================================================================ the mixer */
static HostAudio *mix_out;
#ifdef XRC_NO_AUDIO
static int mix_off = 1;        /* built without audio: no mixing, no output */
#else
static int mix_off = -1;       /* 1 no output, 2 Audio Off (XRC_NO_AUDIO: opened when it comes on), 0 mixing, -1 not tried yet */
#endif
static short *mix_pcm;
static unsigned mix_target;
static unsigned lat_under, lat_drops, lat_drop_frames, lat_stalls, lat_rate; /* (XRC_XA2_LOG: the latency, each second) */
static double lat_lost;
static double lat_q_ms; /* (GetPerformanceData: the host output's queue ahead of each pass, smoothed) */
static int mix_pcm_cap;
/* 2026-11-25's mixer fixes, each with a switch to the old way (=0): XRC_XA2_SUBMIX_RESAMPLE (a submix's rate change on a
 * continuous phase), XRC_XA2_SEAMS (the cubic's taps across buffer and loop seams), XRC_XA2_EOS_RESET (SamplesPlayed from
 * 0 after an end of stream), XRC_XA2_REPORT_LATENCY (GetPerformanceData's real latency, not 480) */
#define XA2_LATENCY_DEFAULT 57
#define SWITCH(name) __extension__({ static int s_ = -1; if (s_ < 0) { const char *e_ = xrc_getenv(name); s_ = !(e_ && *e_ == '0'); } s_; })
/* the mastering voice (the default destination) */
static Voice *master_voice(void) {
	int k;
	for (k = 0; k < nvoices; k++) if (voices[k].alive && voices[k].kind == V_MASTER) return &voices[k];
	return 0;
}
static Voice *voice_at(u32 obj) {
	u32 i;
	if (!obj) return 0;
	i = M32(obj + 4);
	return i < (u32)nvoices && voices[i].obj == obj && voices[i].alive && voices[i].kind != V_SOURCE ? &voices[i] : 0;
}
/* send k's destination (0: none / gone) */
static Voice *dest_of(Voice *v, int k) { return v->nsend < 0 ? (k ? 0 : master_voice()) : k < v->nsend ? voice_at(v->send[k]) : 0; }
static int nsends(const Voice *v) { return v->nsend < 0 ? 1 : v->nsend; }
/* XAudio2's default level from source channel s to destination channel d (sc -> dc channels) */
static float default_level(u32 sc, u32 dc, u32 s, u32 d) {
	if (sc == 1) return dc == 1 || d < 2 ? 1.0f : 0.0f;          /* mono: front left and right */
	if (dc == 1) return 1.0f / (float)sc;                       /* to mono: the average */
	if (sc == 2 && dc >= 2) return s == d ? 1.0f : 0.0f;          /* stereo: left / right */
	if (sc == 6 && dc == 2) {                                   /* 5.1 to stereo: FL FR FC LFE BL BR */
		static const float m[2][6] = {{1, 0, 0.7071f, 0, 0.7071f, 0}, {0, 1, 0.7071f, 0, 0, 0.7071f}};
		return m[d][s];
	}
	return s == d ? 1.0f : 0.0f;
}
static float cat_volume(int which); /* (below) */
float xrc_vol_boost(void); /* (below: the largest category volume -- above 1 when a slider is above 100%) */
/* LIGHTNING RETURNS' share of a volume above 100% (hle_weiss.c xrc_lr_frame: its sound engine takes 0..1 only, so the loudest
 * category's gain is applied to the whole mix here and the categories are given their volume divided by it); 1 elsewhere */
float xrc_xa2_master_gain = 1.0f;
/* Volumes above 100% (2026-12-02: the sliders go to 200%, a gain up to 4): a peak limiter keeps the mix under full scale
 * instead of clipping it -- the gain drops at once to what keeps a frame's loudest channel at LIM_T, then comes back with a
 * 150 ms time constant. Used only while a volume is above 100%: the game's own mix is otherwise as before. st: {gain,
 * release step, rate}, zeros at first. */
#define LIM_T 0.97f
static void lim_frames(float *st, float *x, int frames, int ch, unsigned rate) {
	int f, k;
	if (st[0] <= 0.0f) st[0] = 1.0f;
	if (st[2] != (float)rate) { st[2] = (float)rate; st[1] = 1.0f - expf(-1.0f / (0.15f * (float)(rate ? rate : 48000u))); }
	for (f = 0; f < frames; f++) {
		float *p = x + (size_t)f * (size_t)ch, pk = 0.0f;
		for (k = 0; k < ch; k++) { float a = fabsf(p[k]); if (a > pk) pk = a; }
		if (pk * st[0] > LIM_T) st[0] = LIM_T / pk;
		for (k = 0; k < ch; k++) p[k] *= st[0];
		st[0] += (1.0f - st[0]) * st[1];
	}
}
/* 16-bit sound (hle_bink.c: a movie's MP4 track) scaled by g and limited as above */
void xrc_limit_s16(float *st, short *buf, unsigned frames, int ch, float g, unsigned rate) {
	float tmp[512];
	unsigned at = 0, per = (unsigned)(512 / (ch > 0 ? ch : 1)), i, nf, ns;
	while (at < frames) {
		nf = frames - at < per ? frames - at : per; ns = nf * (unsigned)ch;
		for (i = 0; i < ns; i++) tmp[i] = (float)buf[at * (unsigned)ch + i] * (g / 32768.0f);
		lim_frames(st, tmp, (int)nf, ch, rate);
		for (i = 0; i < ns; i++) { float x = tmp[i] * 32767.0f; buf[at * (unsigned)ch + i] = (short)(x > 32767.0f ? 32767 : x < -32768.0f ? -32768 : (int)x); }
		at += nf;
	}
}
static int xa2_muted(void);
/* Distant voices (issue #96, 2026-12-29): the game turns a character's line down with the distance to them -- about 0.6 of full
 * level nearby, 0.26 across a room, a new SetVolume as they walk. XRC_VOICE_FAR=1 (F1 > DISTANT VOICES: LOUDER; off by default:
 * the game's own mix): a line under 0.6 is brought nearer to it -- 0.26 becomes 0.45, 0.1 0.32 --, still falling with the
 * distance, 0 still silence. Only sources that go to the VOICE category's submix; not the movies' speech. */
static int voice_far(void) {
	static int on = -1;
	static unsigned g;
	if (on < 0 || XRC_ENV_CHANGED(g)) { const char *e = xrc_getenv("XRC_VOICE_FAR"); on = e && *e == '1'; }
	return on;
}
static float voice_near(float x) { return x > 0.0f && x < 0.6f ? 0.6f * powf(x / 0.6f, 0.35f) : x; }
/* the gains from v's channels to send k's destination's channels: g[d * sc + s] */
static void gains(const Voice *v, int k, const Voice *dst, float *g) {
	u32 sc = v->channels ? v->channels : 1, dc = dst->channels ? dst->channels : 1, s, d;
	float vol = v->kind == V_SOURCE && dst->kind == V_SUBMIX && dst->catk == 2 /* CAT_VOICE, below */ && voice_far() ? voice_near(v->volume) : v->volume;
	for (d = 0; d < dc && d < 8; d++)
		for (s = 0; s < sc && s < 8; s++) {
			float l = k < 8 && v->has_mat[k] ? v->mat[k][d * sc + s] : default_level(sc, dc, s, d);
			g[d * sc + s] = l * vol * v->chvol[s] * (v->catk >= 0 ? cat_volume(v->catk) : v->catg) * (xa2_muted() ? 0.0f : 1.0f);
		}
}
/* a submix / mastering voice's input for a pass of dt seconds (zeroed) */
static void mix_begin(Voice *v, double dt) {
	double f = dt * v->rate + v->in_carry;
	int n = (int)f;
	u32 ch = v->channels ? v->channels : 1;
	v->in_carry0 = v->in_carry;
	v->in_carry = f - n;
	if (n * (int)ch > v->in_cap) { v->in_cap = n * (int)ch * 2; v->in = (float *)realloc(v->in, (size_t)v->in_cap * sizeof(float)); }
	v->in_n = n;
	memset(v->in, 0, (size_t)n * ch * sizeof(float));
}
/* MS-ADPCM: block `blk` of v's data at `data` decoded (spb samples of every channel, interleaved) */
static const short *adpcm_block(Voice *v, u32 data, u32 blk) {
	static const int adapt[16] = {230, 230, 230, 230, 307, 409, 512, 614, 768, 614, 512, 409, 307, 230, 230, 230};
	static const int coef[7][2] = {{256, 0}, {512, -256}, {0, 0}, {192, 64}, {240, 0}, {460, -208}, {392, -232}};
	u32 key = data + blk * v->block + 1, ch = v->channels ? v->channels : 1, k, i;
	const u8 *p = xrc_mem + data + blk * v->block;
	int s1[2], s2[2], delta[2], c1[2], c2[2];
	short *out;
	int slot;
	for (slot = 0; slot < 2; slot++) if (v->cache[slot] && v->cache_key[slot] == key) return v->cache[slot];
	if (ch > 2) return 0;
	slot = v->cache_next; v->cache_next ^= 1;
	if (!v->cache[slot]) v->cache[slot] = (short *)malloc((size_t)v->spb * ch * sizeof(short));
	out = v->cache[slot];
	v->cache_key[slot] = key;
	for (k = 0; k < ch; k++) { int pi = p[k] < 7 ? p[k] : 0; c1[k] = coef[pi][0]; c2[k] = coef[pi][1]; }
	for (k = 0; k < ch; k++) {
		delta[k] = (short)(p[ch + 2 * k] | p[ch + 2 * k + 1] << 8);
		s1[k] = (short)(p[3 * ch + 2 * k] | p[3 * ch + 2 * k + 1] << 8);
		s2[k] = (short)(p[5 * ch + 2 * k] | p[5 * ch + 2 * k + 1] << 8);
		out[k] = (short)s2[k];          /* (sample 0 is the older one) */
		if (v->spb > 1) out[ch + k] = (short)s1[k];
	}
	p += 7 * ch;
	for (i = 2 * ch, k = 0; i < v->spb * ch; i++, k = k + 1 == ch ? 0 : k + 1) { /* (k: the channel, i % ch -- no division a sample) */
		u32 n = i - 2 * ch, k2 = k;
		int nib = (n & 1) ? p[n >> 1] & 15 : p[n >> 1] >> 4, sn = nib & 8 ? nib - 16 : nib;
		int pred = (s1[k2] * c1[k2] + s2[k2] * c2[k2]) >> 8, x = pred + sn * delta[k2];
		if (x > 32767) x = 32767; else if (x < -32768) x = -32768;
		s2[k2] = s1[k2]; s1[k2] = x;
		out[i] = (short)x;
		delta[k2] = adapt[nib] * delta[k2] >> 8;
		if (delta[k2] < 16) delta[k2] = 16;
	}
	return out;
}
/* sample frame i (from the buffer's PlayBegin) of v's buffer b, as floats in f[channels] */
static void frame_at(Voice *v, const Buf *b, long long i, float *f) {
	u32 ch = v->channels ? v->channels : 1, k;
	unsigned long long total = v->block ? (unsigned long long)b->bytes / v->block * v->spb : 0;
	long long x = (long long)b->play_begin + i;
	if (!total || v->tag == 0x161 || v->tag == 0x166) { for (k = 0; k < ch && k < 8; k++) f[k] = 0; return; } /* (xWMA: no decoder -- silence) */
	if (x < 0) x = 0;
	if ((unsigned long long)x >= total) x = (long long)total - 1;
	if (v->tag == 2) {
		const short *d = adpcm_block(v, b->data, (u32)(x / v->spb));
		for (k = 0; k < ch; k++) f[k] = d ? d[(x % v->spb) * ch + k] * (1.0f / 32768) : 0;
	} else if (v->tag == 3 || (v->tag == 0xfffe && v->bits == 32)) {
		const float *d = (const float *)(xrc_mem + b->data) + x * ch;
		for (k = 0; k < ch; k++) f[k] = d[k];
	} else if (v->bits == 8) {
		const u8 *d = xrc_mem + b->data + x * ch;
		for (k = 0; k < ch; k++) f[k] = (d[k] - 128) * (1.0f / 128);
	} else {
		const short *d = (const short *)(xrc_mem + b->data) + x * ch;
		for (k = 0; k < ch; k++) f[k] = d[k] * (1.0f / 32768);
	}
}
/* Catmull-Rom between y0 and y1 at t (0..1), ym and y2 the samples around them */
static inline float cubic(float ym, float y0, float y1, float y2, float t) {
	return y0 + 0.5f * t * (y1 - ym + t * (2.0f * ym - 5.0f * y0 + 4.0f * y1 - y2 + t * (3.0f * (y0 - y1) + y2 - ym)));
}
/* a source's run of frames (voice_pass, for mix_seg's taps): it ends at end (from PlayBegin; iend: the first frame after
 * it); the stream's frames after it are nb's from nb_at on -- the loop's start (nb: the same buffer) or the next buffer's
 * first (nb 0: none known, the last frame repeated, as before) */
typedef struct { double end; long long iend; const Buf *nb; long long nb_at; int seams; } Run;
/* frame i of b as one of the cubic's taps: past the run, the stream's next frame; just before the run (seg_lo), the frame
 * before it -- the real neighbours across a seam (2026-11-25: b's own frames, clamped to its ends -- the curve bent at
 * every buffer and loop seam of a streamed or looping sound). XRC_XA2_SEAMS=0: b's own, as before */
static void tap(Voice *v, const Buf *b, const Run *r, long long i, float *f) {
	if (r->seams) {
		if (i == v->seg_lo - 1 && v->sprev_ok) { memcpy(f, v->sprev, sizeof v->sprev); return; }
		if (i >= r->iend && r->nb) { frame_at(v, r->nb, r->nb_at + (i - r->iend), f); return; }
	}
	frame_at(v, b, i, f);
}
/* the source's samples [p0, p1) of buffer b (in its own position units) mixed into its destinations: an output frame at
 * every step (the source's rate x ratio / the destination's rate) from v->acc on. The frames are read straight from
 * the buffer (the format, its data and length looked at once, not per tap; MS-ADPCM's block found with one division) --
 * frame_at / tap only at a run's ends and a block's edges: the same values, ~1.8x faster (2026-11-25) */
static void mix_seg(Voice *v, const Buf *b, const Run *r, double p0, double p1, int last) {
	float g[8][64], f0[8], f1[8], zg[8][64];
	u8 zs[8][64], rd[8][8], rlen[8][8];
	int nrow[8];
	u32 ndc[8];
	Voice *dst[8];
	int nd = 0, k, fmt;
	u32 sc = v->channels ? v->channels : 1, s, d;
	double step;
	unsigned long long total;
	const u8 *data;
	long long pb, lo, hi;
	if (mix_off >= 1 || sc > 8) return; /* (before gains(): it writes sc entries per destination) */
	for (k = 0; k < nsends(v) && k < 8; k++) if ((dst[nd] = dest_of(v, k)) != 0 && dst[nd]->in) { gains(v, k, dst[nd], g[nd]); nd++; }
	if (!nd || sc > 8) return;
	for (k = 0; k < nd; k++) {
		u32 dc = dst[k]->channels ? dst[k]->channels : 1;
		int e = 0;
		ndc[k] = dc; nrow[k] = 0;
		for (d = 0; d < dc && d < 8; d++) {
			int n0 = e;
			for (s = 0; s < sc; s++) if (g[k][d * sc + s] != 0.0f) { zg[k][e] = g[k][d * sc + s]; zs[k][e] = (u8)s; e++; }
			if (e > n0) { rd[k][nrow[k]] = (u8)d; rlen[k][nrow[k]] = (u8)(e - n0); nrow[k]++; }
		}
	}
	step = (double)v->rate * v->ratio / (dst[0]->rate ? dst[0]->rate : 48000);
	if (step <= 0) return;
	if (v->acc < p0) v->acc = p0;
	{ /* the frames whose positions fall in [p0, p1) -- the pass's last segment: all its frames left */
		int left = dst[0]->in_n - v->oi, cnt = last ? left : v->acc >= p1 ? 0 : (int)ceil((p1 - v->acc) / step - 1e-9);
		if (cnt > left) cnt = left;
		v->mix_cnt = cnt;
	}
	/* (as frame_at reads: 0 silence -- xWMA, no data --, 1 MS-ADPCM, 2 float, 3 8-bit, 4 16-bit) */
	total = v->block ? (unsigned long long)b->bytes / v->block * v->spb : 0;
	fmt = !total || v->tag == 0x161 || v->tag == 0x166 ? 0 : v->tag == 2 ? 1 : v->tag == 3 || (v->tag == 0xfffe && v->bits == 32) ? 2 : v->bits == 8 ? 3 : 4;
	data = xrc_mem + b->data;
	pb = (long long)b->play_begin;
	/* (the frames read straight: i in [lo, hi) -- the taps i - 1 .. i + 2 all in the run and in the buffer) */
	lo = v->seg_lo + 1 > 1 - pb ? v->seg_lo + 1 : 1 - pb;
	hi = (long long)total - 2 - pb; /* (total < 2^48: bytes / block x spb) */
	if (hi > r->iend - 2) hi = r->iend - 2;
	while (v->mix_cnt-- > 0) {
		long long i = (long long)v->acc;
		float t = (float)(v->acc - (double)i);
		if (t > 0) { /* (between two samples: 4-point cubic -- linear left images and a dull top at 44.1 -> 48 kHz) */
			long long x = pb + i;
			u32 blk = 0, off = 0;
			int direct = fmt >= 2 && i >= lo && i < hi;
			if (fmt == 1 && i >= lo && i < hi && x < 0x7fffffffll) {
				blk = (u32)x / v->spb; off = (u32)x - blk * v->spb;
				direct = off >= 1 && off + 2 < v->spb; /* (all four in one block) */
			}
			if (direct) {
				if (fmt == 4) {
					const short *p = (const short *)data + x * sc, *pm = p - sc;
					for (s = 0; s < sc; s++)
						f0[s] = cubic(pm[s] * (1.0f / 32768), p[s] * (1.0f / 32768), p[sc + s] * (1.0f / 32768), p[2 * sc + s] * (1.0f / 32768), t);
				} else if (fmt == 2) {
					const float *p = (const float *)data + x * sc, *pm = p - sc;
					for (s = 0; s < sc; s++) f0[s] = cubic(pm[s], p[s], p[sc + s], p[2 * sc + s], t);
				} else if (fmt == 3) {
					const u8 *p = data + x * sc, *pm = p - sc;
					for (s = 0; s < sc; s++)
						f0[s] = cubic((pm[s] - 128) * (1.0f / 128), (p[s] - 128) * (1.0f / 128), (p[sc + s] - 128) * (1.0f / 128), (p[2 * sc + s] - 128) * (1.0f / 128), t);
				} else {
					const short *dd = adpcm_block(v, b->data, blk);
					if (!dd) for (s = 0; s < sc; s++) f0[s] = cubic(0, 0, 0, 0, t);
					else {
						const short *p = dd + off * sc, *pm = p - sc;
						for (s = 0; s < sc; s++)
							f0[s] = cubic(pm[s] * (1.0f / 32768), p[s] * (1.0f / 32768), p[sc + s] * (1.0f / 32768), p[2 * sc + s] * (1.0f / 32768), t);
					}
				}
			} else {
				float fm[8], f2[8];
				tap(v, b, r, i, f0); tap(v, b, r, i - 1, fm); tap(v, b, r, i + 1, f1); tap(v, b, r, i + 2, f2);
				for (s = 0; s < sc; s++) f0[s] = cubic(fm[s], f0[s], f1[s], f2[s], t);
			}
		} else {
			long long x = pb + i;
			if (fmt == 4 && x >= 0 && (unsigned long long)x < total && i < r->iend) { const short *p = (const short *)data + x * sc; for (s = 0; s < sc; s++) f0[s] = p[s] * (1.0f / 32768); }
			else tap(v, b, r, i, f0);
		}
		for (k = 0; k < nd; k++) {
			float *o;
			int r, e;
			if (v->oi >= dst[k]->in_n) continue;
			o = dst[k]->in + (size_t)v->oi * ndc[k];
			for (r = 0, e = 0; r < nrow[k]; r++) {
				float a = 0;
				int end = e + rlen[k][r];
				for (; e < end; e++) a += zg[k][e] * f0[zs[k][e]];
				o[rd[k][r]] += a;
			}
		}
		v->oi++;
		v->acc += step;
	}
}
/* frame q of submix v's pass (before 0: the last passes', rh; past its end: its last) */
static inline const float *sub_frame(const Voice *v, long long q, u32 sc) {
	if (q >= v->in_n) q = v->in_n - 1;
	return q >= 0 ? v->in + (size_t)q * sc : v->rh[q < -RH ? 0 : RH + q];
}
/* submix v's pass into send j's destination dst (gains g), at dst's rate, on one continuous phase (2026-11-25): frame i
 * of dst's pass is (i - c_d) / R_d after the pass's start, frame x of v's (x - c_s) / R_s (c: their in_carry before it),
 * so dst frame i reads v at x = c_s + (i - c_d) R_s / R_d - 3 -- three frames late: the cubic's taps are always frames
 * mixed already (the previous passes' last RH kept), and the phase runs on across passes. At the same rate it reads
 * whole frames, i + rs: rs (-1 or 0) moves by the difference of the two passes' frame counts -- an exact copy, one frame
 * late at most. Before (XRC_XA2_SUBMIX_RESAMPLE=0): each pass's n frames stretched over dst's dn, end on end -- the
 * rate wobbled with each pass's length (10-25 ms passes, 44.1 -> 48 kHz: tones 27 dB above the spurs at 1 kHz, 13 at
 * 5, 6 at 10), and at the same rate a voice made between passes (another carry) was stretched by a frame now and then */
static void submix_send(Voice *v, int j, Voice *dst, const float *g) {
	u32 sc = v->channels ? v->channels : 1, dc = dst->channels ? dst->channels : 1, s, d;
	int i;
	double step = (double)v->rate / (dst->rate ? dst->rate : 1), x0 = v->in_carry0 - step * dst->in_carry0 - 3.0;
	float zg[64];
	u8 zs[64], rd[8], rlen[8];
	int nrow = 0;
	{
		int e = 0;
		for (d = 0; d < dc && d < 8; d++) {
			int n0 = e;
			for (s = 0; s < sc; s++) if (g[d * sc + s] != 0.0f) { zg[e] = g[d * sc + s]; zs[e] = (u8)s; e++; }
			if (e > n0) { rd[nrow] = (u8)d; rlen[nrow] = (u8)(e - n0); nrow++; }
		}
	}
	if (v->rate == dst->rate) {
		long long rs;
		if (!v->rs_ok[j]) { v->rs[j] = v->in_carry0 - dst->in_carry0 < 0 ? -1 : 0; v->rs_ok[j] = 1; }
		rs = v->rs[j];
		for (i = 0; i < dst->in_n; i++) {
			const float *f = sub_frame(v, i + rs, sc);
			int r, e;
			for (r = 0, e = 0; r < nrow; r++) {
				float a = 0;
				int end = e + rlen[r];
				for (; e < end; e++) a += zg[e] * f[zs[e]];
				dst->in[(size_t)i * dc + rd[r]] += a;
			}
		}
		rs += dst->in_n - v->in_n;
		v->rs[j] = rs > 0 ? 0 : rs < -1 ? -1 : (int)rs; /* (only rounding could take it out: a frame repeated or dropped) */
		return;
	}
	v->rs_ok[j] = 0;
	for (i = 0; i < dst->in_n; i++) {
		double p = x0 + step * i;
		long long i0 = (long long)floor(p);
		float t = (float)(p - (double)i0), fr[8];
		const float *ym = sub_frame(v, i0 - 1, sc), *y0 = sub_frame(v, i0, sc), *y1 = sub_frame(v, i0 + 1, sc), *y2 = sub_frame(v, i0 + 2, sc);
		int r, e;
		for (s = 0; s < sc; s++) fr[s] = cubic(ym[s], y0[s], y1[s], y2[s], t);
		for (r = 0, e = 0; r < nrow; r++) {
			float a = 0;
			int end = e + rlen[r];
			for (; e < end; e++) a += zg[e] * fr[zs[e]];
			dst->in[(size_t)i * dc + rd[r]] += a;
		}
	}
}
/* the submix voices (by processing stage), then the mastering voice to the host output */
static void mix_end(void) {
	Voice *m = master_voice();
	int k, n, cont = SWITCH("XRC_XA2_SUBMIX_RESAMPLE"), first = 1;
	u32 st = 0;
	/* the submixes stage by stage, in ascending ProcessingStage order -- any u32 (XIII-2's and LIGHTNING RETURNS' top
	 * submix is stage 255: a loop over 0..63 never mixed it, and all their sound -- not Bink2's, which goes to the
	 * master -- was silent) */
	for (;;) {
		u32 nx = 0;
		int have = 0;
		for (k = 0; k < nvoices; k++) {
			const Voice *v = &voices[k];
			if (!v->alive || v->kind != V_SUBMIX || !v->in || (!first && v->stage <= st)) continue;
			if (!have || v->stage < nx) { nx = v->stage; have = 1; }
		}
		if (!have) break;
		st = nx; first = 0;
		for (k = 0; k < nvoices; k++) {
			Voice *v = &voices[k];
			int j;
			if (!v->alive || v->kind != V_SUBMIX || v->stage != st || !v->in) continue;
			for (j = 0; j < nsends(v) && j < 8; j++) {
				Voice *dst = dest_of(v, j);
				float g[64];
				u32 sc = v->channels ? v->channels : 1, dc, s, d;
				int i;
				if (!dst || !dst->in || dst == v || sc > 8) continue;
				dc = dst->channels ? dst->channels : 1;
				gains(v, j, dst, g);
				if (cont) { submix_send(v, j, dst, g); continue; }
				for (i = 0; i < dst->in_n; i++) {
					/* the rates: frame i of the destination at (i + 1) * n / dn - 1 of this pass's n frames (the last at the
					 * last), cubic between them, the previous pass's last two before frame 0 -- it was the nearest frame
					 * (44.1 kHz submixes into the 48 kHz master: every 12th sample doubled, a gritty, distorted top) */
					float fr[8];
					const float *f;
					if (dst->in_n == v->in_n) f = v->in + (size_t)i * sc;
					else {
						double p = (double)(i + 1) * v->in_n / (dst->in_n ? dst->in_n : 1) - 1.0;
						int i0 = (int)floor(p), q;
						float t = (float)(p - i0), y[4];
						for (s = 0; s < sc; s++) {
							for (q = 0; q < 4; q++) {
								int x = i0 - 1 + q;
								if (x >= v->in_n) x = v->in_n - 1;
								y[q] = x >= 0 ? v->in[(size_t)x * sc + s] : x >= -2 && v->hist_n ? v->hist[x + 2][s] : v->in_n ? v->in[s] : 0;
							}
							fr[s] = cubic(y[0], y[1], y[2], y[3], t);
						}
						f = fr;
					}
					for (d = 0; d < dc && d < 8; d++) {
						float a = 0;
						for (s = 0; s < sc; s++) a += g[d * sc + s] * f[s];
						dst->in[(size_t)i * dc + d] += a;
					}
				}
			}
			{ /* (this pass's last two frames: the next pass's history; and its last RH, submix_send's) */
				u32 sc = v->channels ? v->channels : 1, s;
				int q, n = v->in_n;
				if (sc <= 8 && n > 0) {
					for (q = 0; q < 2; q++) {
						int x = n - 2 + q < 0 ? 0 : n - 2 + q;
						for (s = 0; s < sc; s++) v->hist[q][s] = v->in[(size_t)x * sc + s];
					}
					v->hist_n = 2;
					if (n < RH) memmove(v->rh[0], v->rh[n], (size_t)(RH - n) * sizeof v->rh[0]);
					for (q = n < RH ? RH - n : 0; q < RH; q++) memcpy(v->rh[q], v->in + (size_t)(n - RH + q) * sc, sc * sizeof(float));
				}
			}
		}
	}
	if (!m || !m->in) return;
	static unsigned off_gen;
	if (mix_off == 1) { /* (no output when it was opened: tried again once a sound device has come -- 2026-12-24) */
		if (host_audio_devices() == off_gen) return;
		mix_off = -1;
	}
	if (mix_off < 0) {
		off_gen = host_audio_devices();
		mix_out = host_audio_open(m->rate, m->channels ? m->channels : 2);
		mix_off = mix_out ? 0 : xa2_muted() ? 2 : 1; /* (2: Audio Off -- tried again once it is on) */
		if (mix_out) xrc_log("xrc: xaudio2: mixing to the host output (%u Hz, %u channels)\n", m->rate, m->channels);
		else xrc_log("xrc: xaudio2: no host output for %u Hz, %u channels: the game's sound (and Bink2 movie sound) is silent\n", m->rate, m->channels);
		if (mix_off) return;
	}
	{ /* the latency: XRC_XA2_LATENCY_MS (default 57 everywhere, Android too as in v18 -- issue #31: XA2_LATENCY_DEFAULT: 40 + one 60 fps frame, 16.7 ms, since 2026-11-23 -- the sound cut out
	   * for a moment at times with 40) queued ahead at the host output -- the engine thread's passes wait for
	   * the guest lock, and 99.7% of them came within 25 ms of the last (2026-11-22 trace, walking in the field). An
	   * underrun adds silence back up to it and raises it by 20 ms (to 200); 10 s without one lowers it by 10 ms again
	   * (more queued than it allows, by 30 ms: a pass dropped). Before: 100 ms, raised by 40 to 400 and never lowered --
	   * with SDL's buffer, ~200 ms from a voice's Start to the speakers (native XAudio2 ~50): footsteps heard late */
		static unsigned base, target, underruns;
		static unsigned long long calm_since;
		static short *sil;
		u32 ch = m->channels ? m->channels : 2;
		unsigned q = host_audio_queued_ms(mix_out);
		unsigned long long now = now_us();
		lat_q_ms = lat_q_ms > 0 ? lat_q_ms + 0.05 * ((double)q - lat_q_ms) : (double)q; /* (GetPerformanceData's, over ~20 passes) */
		if (!base) {
			const char *e = xrc_getenv("XRC_XA2_LATENCY_MS");
			base = e && atoi(e) >= 10 && atoi(e) <= 400 ? (unsigned)atoi(e) : XA2_LATENCY_DEFAULT;
			target = base;
			calm_since = now;
		}
		if (q < 10) {
			unsigned ms;
			lat_under++;
			calm_since = now;
			if (underruns++ && target < 200) target = target + 20 > 200 ? 200 : target + 20;
			if (underruns > 1 && xrc_tool_env("XRC_XA2_LOG")) fprintf(stderr, "xrc: xaudio2: an underrun (%u): %u ms ahead now\n", underruns - 1, target);
			ms = target - q;
			if (ms > 400) ms = 400; /* (the silence buffer's length: more read past its end) */
			if (!sil) sil = (short *)calloc((size_t)m->rate / 1000 * 400 * ch, 2);
			host_audio_try_write(mix_out, sil, m->rate / 1000 * ms * ch * 2u, 1000);
		} else if (target > base && now - calm_since > 10000000ull) {
			target = target - 10 < base ? base : target - 10;
			calm_since = now;
		}
		mix_target = target;
	}
	n = m->in_n * (int)(m->channels ? m->channels : 2);
	if (n > mix_pcm_cap) {
		short *np = (short *)realloc(mix_pcm, (size_t)n * 2 * sizeof(short));
		if (!np) return;
		mix_pcm = np; mix_pcm_cap = n * 2;
	}
	if (xrc_vol_boost() > 1.0f) { /* (a volume above 100%: limited, not clipped -- lim_frames; LR's gain here: xrc_xa2_master_gain) */
		static float *fx, lim[3];
		static int fx_cap;
		int nc = (int)(m->channels ? m->channels : 2);
		float mg = xrc_xa2_master_gain;
		if (n > fx_cap) { fx_cap = n * 2; fx = (float *)realloc(fx, (size_t)fx_cap * sizeof(float)); }
		for (k = 0; k < n; k++) fx[k] = m->in[k] * m->volume * m->chvol[k % nc & 7] * mg;
		lim_frames(lim, fx, n / nc, nc, m->rate);
		for (k = 0; k < n; k++) { float x = fx[k] * 32767.0f; mix_pcm[k] = (short)(x > 32767.0f ? 32767 : x < -32768.0f ? -32768 : (int)x); }
	} else
	for (k = 0; k < n; k++) {
		/* (the mix to 16 bits: a soft knee above 92% of full scale, not a hard clip -- the game's own mix goes past full
		 * scale now and then (XIII-2's opening battle: 9 samples hard-clipped in 4 min, 2026-12-06). Below the knee the
		 * samples are as before) */
		float x = m->in[k] * m->volume * m->chvol[k % (int)(m->channels ? m->channels : 2) & 7] * 32767.0f, a = x < 0 ? -x : x;
		if (a > 30146.0f) { a = 30146.0f + 2621.0f * tanhf((a - 30146.0f) / 2621.0f); x = x < 0 ? -a : a; }
		mix_pcm[k] = (short)(int)x;
	}
	if (!host_audio_try_write(mix_out, mix_pcm, (u32)n * 2u, mix_target + 30)) { lat_drops++; lat_drop_frames += (unsigned)m->in_n; } lat_rate = m->rate; /* (more queued: dropped, catching up) */
	{ /* XRC_XA2_DUMP=FILE: the mix as raw 16-bit PCM (the master's rate and channels) */
		static FILE *dump;
		static int tried;
		if (!tried) { tried = 1; if (xrc_tool_env("XRC_XA2_DUMP")) dump = fopen(xrc_tool_env("XRC_XA2_DUMP"), "wb"); }
		if (dump) fwrite(mix_pcm, 2, (size_t)n, dump);
	}
}

/* one pass of a source voice: advances it by n samples, running its callbacks; at most `ends` buffers end (the
 * reference target's real voice decides when: a buffer it still plays waits at its end) */
static void add_played(Voice *v, double n) {
	double w;
	if (n <= 0) return;
	v->played_frac += n;
	w = floor(v->played_frac);
	v->played += (unsigned long long)w;
	v->played_frac -= w;
}
static void voice_pass(XCtx *c, int vi, double n, long long ends) {
	Voice *v = &voices[vi];
	u32 need, queued = 0;
	int k, seams = SWITCH("XRC_XA2_SEAMS");
	for (k = 0; k < v->qn; k++) queued += v->q[(v->qhead + k) % MAXQ].bytes;
	if (v->qn && v->head_started) { /* (less what the head buffer has played) */
		u32 done = (u32)(v->pos / v->spb) * v->block;
		queued = done < queued ? queued - done : 0;
	}
	need = (u32)(n / v->spb + 1) * v->block;
	cb_call(c, v->cb, 0, 2, queued >= need ? 0 : need - queued, 0); /* OnVoiceProcessingPassStart */
	v = &voices[vi];
	if (v->started && v->st_submits) { v->st_passes++; if (!v->qn) v->st_starved++; }
	int guard = 0;
	while (n > 0 && v->alive && v->started && v->qn) {
		Buf *b = &v->q[v->qhead];
		u32 len = buf_samples(v, b);
		double end = len;
		Run r;
		/* (a bound: each round plays samples, loops or ends a buffer -- a degenerate loop region must not spin the engine
		 * thread, which holds the GIL, forever) */
		if (++guard > 4 * MAXQ + 64) break;
		if (!v->head_started) {
			v->head_started = 1;
			v->pos = 0;
			v->seg_lo = 0;
			v->loops_left = b->loop_count;
			xrc_ev('M', (u32)vi);
			cb_call(c, v->cb, 3, 2, b->ctx, 0); /* OnBufferStart */
			if (!v->alive || !v->qn) break;
			b = &v->q[v->qhead];
		}
		/* (the loop's end, from PlayBegin -- signed: XAudio2 allows LoopBegin < PlayBegin) */
		if (v->loops_left && b->loop_len) end = (double)b->loop_begin + b->loop_len - (double)b->play_begin;
		else if (v->loops_left && b->loop_count) end = len; /* whole-buffer loop */
		if (end <= v->pos) { /* (a loop region that ends before the position: no more looping, the buffer to its end) */
			v->loops_left = 0;
			end = len > v->pos ? len : v->pos;
		}
		/* (what follows the run: the loop's start, the next buffer -- not across an end of stream -- or nothing known) */
		r.end = end;
		r.iend = (long long)ceil(end);
		r.seams = seams;
		r.nb = v->loops_left ? b : v->qn > 1 && !(b->flags & 0x40) ? &v->q[(v->qhead + 1) % MAXQ] : 0;
		r.nb_at = v->loops_left && b->loop_len ? (long long)b->loop_begin - (long long)b->play_begin : 0;
		mix_seg(v, b, &r, v->pos, v->pos + n < end ? v->pos + n : end, v->pos + n < end);
		if (v->pos + n < end) { v->pos += n; add_played(v, n); break; }
		n -= end - v->pos;
		add_played(v, end - v->pos);
		if (!v->loops_left && ends <= 0) { v->pos = end; break; }
		if (seams && v->channels <= 8 && r.iend > v->seg_lo && (v->loops_left || !(b->flags & 0x40))) { frame_at(v, b, r.iend - 1, v->sprev); v->sprev_ok = 1; } /* (the run's last: the frame before the next) */
		if (v->loops_left) {
			if (v->loops_left != 255) v->loops_left--;
			v->pos = b->loop_len ? (double)b->loop_begin - (double)b->play_begin : 0;
			v->seg_lo = r.nb_at;
			v->acc += v->pos - end; /* (the resampling position, in the loop's start's terms) */
			cb_call(c, v->cb, 5, 2, b->ctx, 0); /* OnLoopEnd */
			if (b->loop_len == 0 && len == 0) break;
			continue;
		}
		{
			u32 ctx = b->ctx, eos = b->flags & 0x40;
			if (eos) {
				v->sprev_ok = 0; /* (a new stream follows) */
				/* SamplesPlayed counts from 0 again after an end of stream, as in XAudio2 (2026-11-25: it ran on -- what
				 * the game played next on the voice looked that far along). XRC_XA2_EOS_RESET=0: it runs on */
				if (SWITCH("XRC_XA2_EOS_RESET")) { v->played = 0; v->played_frac = 0; v->st_played = 0; }
			}
			v->qhead = (v->qhead + 1) % MAXQ;
			v->qn--;
			v->removed++;
			ends--;
			v->st_ends++;
			v->head_started = 0;
			v->acc -= end; /* (in the next buffer's terms) */
			v->pos = 0;
			cb_call(c, v->cb, 4, 2, ctx, 0); /* OnBufferEnd */
			if (eos && voices[vi].alive) cb_call(c, v->cb, 2, 1, 0, 0); /* OnStreamEnd (not for a voice OnBufferEnd destroyed) */
		}
	}
	if (vi < nvoices && voices[vi].alive && !voices[vi].qn) { voices[vi].acc = 0; voices[vi].sprev_ok = 0; } /* (starved: the next buffer from its start, after silence) */
	if (vi < nvoices && voices[vi].alive) cb_call(c, voices[vi].cb, 1, 1, 0, 0); /* OnVoiceProcessingPassEnd */
}
static void hle_xa2_engine_thread(XCtx *c) {
	unsigned long long last = now_us();
#ifdef __ANDROID__
	{ extern void xrc_android_nice(int, const char *); xrc_android_nice(-16, "the XAudio2 engine thread"); }
#endif
	/* XRC_XA2_PASS_MS: the engine's pass period (default 10 ms, as XAudio2's; the browser 30 -- each pass takes the GIL
	 * from the game, and a hand-over there waits for a worker's wake-up: 2026-12-21, Brave, Archylte Steppe field 53.0 ->
	 * 54.6 fps; the output still 37-57 ms ahead (its timed waits end on a 15.6 ms tick: a pass each ~43 ms), no underruns) */
#ifdef __EMSCRIPTEN__
	enum { PASS_MS_DEFAULT = 30 };
#else
	enum { PASS_MS_DEFAULT = 10 };
#endif
	int pass_ms = xrc_getenv("XRC_XA2_PASS_MS") && atoi(xrc_getenv("XRC_XA2_PASS_MS")) > 0 ? atoi(xrc_getenv("XRC_XA2_PASS_MS")) : PASS_MS_DEFAULT;
	for (;;) {
		unsigned long long t;
		double dt;
		int k;
		xrc_sleep(pass_ms);
		t = now_us();
		dt = (double)(t - last) / 1e6;
		last = t;
		if (dt > 0.1) { lat_stalls++; lat_lost += dt - 0.1; dt = 0.1; } /* a stall does not run seconds of audio at once */
		if (!engine_running) continue;
		xrc_ev('E', 0);
		engine_passes++;
		if (xrc_tool_env("XRC_XA2_LOG")) { /* each second: the voices that starved (passes with nothing queued) */
			static unsigned long long next;
			static unsigned passes, slow;
			passes++; if (dt > 0.015) slow++;
			if (!next) next = t + 1000000;
			if (t >= next) {
				next = t + 1000000;
				fprintf(stderr, "xrc: xaudio2: %u passes, %u late\n", passes, slow);
				{ /* where the sound waits: the host output's queue, and the longest of the source voices' */
					double worst = 0;
					int wk = -1, playing = 0;
					for (k = 0; k < nvoices; k++) {
						Voice *v = &voices[k];
						double qs = 0;
						int j;
						if (!v->alive || v->kind != V_SOURCE || !v->started || !v->qn || !v->rate) continue;
						playing++;
						for (j = 0; j < v->qn; j++) qs += buf_samples(v, &v->q[(v->qhead + j) % MAXQ]);
						if (v->head_started) qs -= v->pos;
						qs /= v->rate;
						if (qs > worst) { worst = qs; wk = k; }
					}
					fprintf(stderr, "xrc: xaudio2: latency: %u ms queued at the output (target %u), %u underruns, %u passes dropped (%u ms), %u stalls (%.0f ms not played); AAudio underruns %u, GIL hand-offs %llu; "
					        "%d voices playing, the longest queue %.0f ms (voice %d, %u buffers)\n",
					        mix_out ? host_audio_queued_ms(mix_out) : 0, mix_target, lat_under, lat_drops,
					        lat_rate ? (unsigned)((unsigned long long)lat_drop_frames * 1000u / lat_rate) : 0u, lat_stalls, lat_lost * 1000.0, mix_out ? host_audio_xruns(mix_out) : 0u, xrc_gil_audio_handoffs, playing, worst * 1000.0, wk, wk >= 0 ? (unsigned)voices[wk].qn : 0);
					lat_under = lat_drops = lat_drop_frames = lat_stalls = 0;
					lat_lost = 0;
				}
				passes = slow = 0;
				for (k = 0; k < nvoices; k++) {
					Voice *v = &voices[k];
					if (v->alive && v->st_starved)
						fprintf(stderr, "xrc: xaudio2:   voice %d (%04x %u ch %u Hz block %u ratio %.3f -> %d): starved %u of %u passes; %u submits of %llu bytes avg (play %u+%u), %.1f queued before; %llu samples played; %u ended, %u flushes, %u stops, %u starts, %u GetState\n",
						        k, v->tag, v->channels, v->rate, v->block, v->ratio, v->nsend >= 0 && v->nsend ? (int)M32(v->send[0] + 4) : -1,
						        v->st_starved, v->st_passes, v->st_submits, v->st_submits ? v->st_bytes / v->st_submits : 0,
						        v->q[v->qhead].play_begin, v->q[v->qhead].play_len,
						        v->st_submits ? (double)v->st_qn / v->st_submits : 0, v->played - v->st_played,
						        v->st_ends, v->st_flush, v->st_stop, v->st_start, v->st_getstate);
					v->st_ends = v->st_flush = v->st_stop = v->st_start = v->st_getstate = 0;
					v->st_played = v->played;
					v->st_starved = v->st_passes = 0; v->st_submits = v->st_submits ? 1 : 0; v->st_bytes = v->st_qn = 0;
				}
			}
		}
		for (k = 0; k < nengine_cbs; k++) cb_call(c, engine_cbs[k], 0, 1, 0, 0); /* OnProcessingPassStart */
		if (mix_off == 2 && !xa2_muted()) mix_off = -1; /* (started with Audio Off, now on: the output opened -- mix_end) */
		if (mix_off <= 0) {
			for (k = 0; k < nvoices; k++) {
				if (voices[k].alive && voices[k].kind != V_SOURCE) mix_begin(&voices[k], dt);
				voices[k].oi = 0;
			}
		}
		for (k = 0; k < nvoices; k++)
			while (voices[k].alive && voices[k].nflushed) { /* (a callback may flush more) */
				u32 ctx = voices[k].flushed[0];
				memmove(voices[k].flushed, voices[k].flushed + 1, 4u * (u32)--voices[k].nflushed);
				cb_call(c, voices[k].cb, 4, 2, ctx, 0); /* OnBufferEnd */
			}
		for (k = 0; k < nvoices; k++)
			if (voices[k].alive && voices[k].kind == V_SOURCE && voices[k].started) {
				double n = dt * voices[k].rate * voices[k].ratio;
				long long ends = 1ll << 40;
				if (mix_off <= 0) { /* the samples its output frames this pass take (no gap or skip between passes) */
					Voice *d0 = 0;
					int j;
					for (j = 0; j < nsends(&voices[k]) && j < 8 && !d0; j++) d0 = dest_of(&voices[k], j);
					if (d0 && d0->in && d0->rate) n = (double)d0->in_n * voices[k].rate * voices[k].ratio / d0->rate;
					voices[k].acc = voices[k].pos;
				}
				voice_pass(c, k, n, ends);
			}
		if (mix_off <= 0) mix_end();
		for (k = 0; k < nengine_cbs; k++) cb_call(c, engine_cbs[k], 1, 1, 0, 0); /* OnProcessingPassEnd */
	}
}

/* ============================================================================================ IXAudio2 */
/* (the engine is XAudio2 2.7's: asked for a later version's IXAudio2 -- 2.8 {60d8dac8-5aa1-4e8e-b597-2f5e2883d484}, 2.9
 * {2b02e3cf-2e0b-4ec3-be45-1b2a3fe7210d} -- it says no, as the real 2.7 does. LIGHTNING RETURNS' bink2w32.dll asks so (any Bink2 build may)
 * (10026650) to pick its XAudio2 2.8 path, whose vtable slots then did not fit: a call through a null pointer, 2026-12-04) */
static void xa_QueryInterface(XCtx *c) {
	static const u8 v28[16] = {0xc8, 0xda, 0xd8, 0x60, 0xa1, 0x5a, 0x8e, 0x4e, 0xb5, 0x97, 0x2f, 0x5e, 0x28, 0x83, 0xd4, 0x84};
	static const u8 v29[16] = {0xcf, 0xe3, 0x02, 0x2b, 0x0b, 0x2e, 0xc3, 0x4e, 0xbe, 0x45, 0x1b, 0x2a, 0x3f, 0xe7, 0x21, 0x0d};
	if (A(1) && (!memcmp(xrc_mem + A(1), v28, 16) || !memcmp(xrc_mem + A(1), v29, 16))) {
		if (A(2)) M32(A(2)) = 0;
		RET(0x80004002u, 3); /* E_NOINTERFACE */
	}
	engine_refs++; M32(A(2)) = A(0); RET(S_OK, 3);
}
static void xa_AddRef(XCtx *c) { RET(++engine_refs, 1); }
static void xa_Release(XCtx *c) {
	if (engine_refs > 1) engine_refs--;
	else engine_running = 0; /* the last reference: the engine stops (the object stays for a later create) */
	RET(engine_refs - (engine_running ? 0 : 1), 1);
}
static void xa_GetDeviceCount(XCtx *c) { M32(A(1)) = 1; RET(S_OK, 2); }
static void put_w(u32 p, const char *s) { u32 k; for (k = 0; s[k]; k++) M16(p + 2 * k) = (u8)s[k]; M16(p + 2 * k) = 0; }
/* XAUDIO2_DEVICE_DETAILS: DeviceID[256] DisplayName[256] (WCHAR) Role WAVEFORMATEXTENSIBLE.
 * A 5.1 device, whatever the host has: the game makes its mastering voice 6 channels, and the host output (SDL) folds
 * that down to the real speakers. Bink2 (XRC_MOVIES=bink) routes the movies' tracks by this mask: told stereo, it gave
 * the centre (the dialogue), LFE and surround tracks an all-zero matrix -- the voices quiet and echoey (2026-11-22) */
static void put_mix_format(u32 f) {
	M16(f) = 0xfffe; M16(f + 2) = 6; M32(f + 4) = 48000; M32(f + 8) = 48000 * 24; M16(f + 12) = 24; M16(f + 14) = 32;
	M16(f + 16) = 22; M16(f + 18) = 32; M32(f + 20) = 0x3f; /* FL FR FC LFE BL BR (SPEAKER_5POINT1) */
	M32(f + 24) = 3; M16(f + 28) = 0; M16(f + 30) = 0x10; /* KSDATAFORMAT_SUBTYPE_IEEE_FLOAT */
	M8(f + 32) = 0x80; M8(f + 33) = 0; M8(f + 34) = 0; M8(f + 35) = 0xaa; M8(f + 36) = 0; M8(f + 37) = 0x38; M8(f + 38) = 0x9b; M8(f + 39) = 0x71;
}
static void xa_GetDeviceDetails(XCtx *c) {
	u32 p = A(2);
	if (A(1) != 0) RET(E_INVALIDARG, 3);
	memset(xrc_mem + p, 0, 1068);
	put_w(p, "{0.0.0.00000000}.{xrc-speakers}");
	put_w(p + 512, "Speakers");
	M32(p + 1024) = 0xf; /* GlobalDefaultDevice */
	put_mix_format(p + 1028);
	RET(S_OK, 3);
}
static void xa_Initialize(XCtx *c) {
	if (!engine_thread) {
		u32 start = xrc_import_addr(DLL, "xrc_xa2_engine_thread");
		if (!xrc_thread_create(start, 0, 0x40000, 0)) xrc_fatal(c, "xaudio2: no engine thread");
		engine_thread = 1;
	}
	engine_running = 1;
	RET(S_OK, 3);
}
static void xa_RegisterForCallbacks(XCtx *c) {
	int k;
	for (k = 0; k < nengine_cbs; k++) if (engine_cbs[k] == A(1)) RET(S_OK, 2);
	if (nengine_cbs < 16) engine_cbs[nengine_cbs++] = A(1);
	RET(S_OK, 2);
}
static void xa_UnregisterForCallbacks(XCtx *c) {
	int k;
	for (k = 0; k < nengine_cbs; k++)
		if (engine_cbs[k] == A(1)) { engine_cbs[k] = engine_cbs[--nengine_cbs]; break; }
	RET(0, 2);
}
/* Sound categories (2026-11-25): the launcher's Music / Sound Effects / Voices volumes -- XRC_VOL_MUSIC, XRC_VOL_SFX,
 * XRC_VOL_VOICE = 0..200 (percent; default 100, the game's own mix; above 100 louder, limited: lim_frames), as a loudness curve (amplitude (p/100)^2: 50 about
 * -12 dB). FF13's sound engine mixes each of its categories into a 6-channel submix voice of its own, made in category
 * order by 00d0cfd4 at start: 1 MUSIC, 2 SE, 3 VOICE, 4 SYSTEM, 5 ENV, 6 FOOT_STEP, 7 MENU (the names and numbers: its
 * debug shell's "snd busvol" table at 008b099d; XRC_XA2_GRAPH shows the sources sending to them). A category submix's
 * volume scales all of its sounds: MUSIC Music, VOICE Voices, the rest Sound Effects. Movies (Bink2: its own voices,
 * to the mastering voice): the mono track is the speech (a language's), the stereo one the music and effects. */
enum { CAT_MUSIC, CAT_SFX, CAT_VOICE };
_Static_assert(CAT_VOICE == 2, "gains()");
static float cat_volume(int which) {
	static float vol[3] = {-1.0f, -1.0f, -1.0f};
	static const char *const nm[3] = {"XRC_VOL_MUSIC", "XRC_VOL_SFX", "XRC_VOL_VOICE"};
	static unsigned g;
	if (XRC_ENV_CHANGED(g)) vol[0] = vol[1] = vol[2] = -1.0f;
	if (vol[which] < 0.0f) {
		const char *e = xrc_getenv(nm[which]);
		int p = e && *e ? atoi(e) : 100;
		if (p < 0) p = 0;
		if (p > 200) p = 200; /* (above 100 since 2026-12-02: up to 200, +12 dB -- the mix then kept under full scale: lim_frames) */
		vol[which] = (float)(p * p) / 10000.0f;
		if (p != 100) xrc_log("xrc: xaudio2: %s volume %d%%\n", which == CAT_MUSIC ? "music" : which == CAT_VOICE ? "voice" : "sound effects", p);
	}
	return vol[which];
}
/* a movie's MP4 track (hle_bink.c: music and speech mixed in one): the louder of Music and Voices, so that turning one
 * down does not silence the cutscenes' other half */
/* Audio Off (XRC_NO_AUDIO=1, the launcher's or the in-game menu's): every voice silent -- the mixer still runs, so it can
 * come back on at once */
static int xa2_muted(void) {
	static int m = -1;
	static unsigned g;
	if (m < 0 || XRC_ENV_CHANGED(g)) { const char *e = xrc_getenv("XRC_NO_AUDIO"); m = e && *e && *e != '0'; }
	return m;
}
float xrc_vol_boost(void) { float a = cat_volume(CAT_MUSIC), b = cat_volume(CAT_SFX), d = cat_volume(CAT_VOICE); a = a > b ? a : b; return a > d ? a : d; }
float xrc_movie_volume(void) { float m = cat_volume(CAT_MUSIC), v = cat_volume(CAT_VOICE); if (xa2_muted()) return 0.0f; return m > v ? m : v; }
static int ncat_submix; /* (the category submixes made so far: the next one's category - 1) */
/* XRC_XA2_GRAPH=1 (tools): each voice made, its sends and the game code that made it (the first 4 code addresses on the
 * guest stack) -- the game's voice graph (2026-11-25: per-category volume, which voices are music / effects / speech) */
static void graph_log(XCtx *c, const char *what, u32 o, const Voice *v) {
	static int on = -1;
	u32 a[4] = {0, 0, 0, 0}, p;
	int k = 0;
	char s[96] = "";
	if (on < 0) on = xrc_tool_env("XRC_XA2_GRAPH") != 0;
	if (!on) return;
	for (p = c->esp; k < 4 && p < c->esp + 0x400; p += 4) { u32 x = M32(p); if (x >= 0x00401000u && x < 0x01100000u) a[k++] = x; }
	if (v->nsend < 0) snprintf(s, sizeof s, "master");
	else for (k = 0; k < v->nsend && strlen(s) < 80; k++) snprintf(s + strlen(s), sizeof s - strlen(s), "%s%08x", k ? " " : "", v->send[k]);
	fprintf(stderr, "xrc: xa2 graph: %s %08x: fmt %04x %uch %u Hz stage %u flags %x; sends %s; by %08x %08x %08x %08x\n", what, o, v->tag, v->channels, v->rate, v->stage, v->flags, s, a[0], a[1], a[2], a[3]);
}
/* XAUDIO2_VOICE_SENDS {count, {flags, voice} *} (0: the default, the mastering voice) */
static void set_sends(Voice *v, u32 p) {
	u32 n, k;
	v->nsend = -1;
	memset(v->has_mat, 0, sizeof v->has_mat);
	memset(v->rs_ok, 0, sizeof v->rs_ok); /* (submix_send: placed again) */
	if (!p) return;
	n = M32(p);
	v->nsend = n > 8 ? 8 : (int)n;
	for (k = 0; k < (u32)v->nsend; k++) v->send[k] = M32(M32(p + 4) + 8 * k + 4);
}
/* CreateSourceVoice(this, **voice, WAVEFORMATEX *, flags, max ratio, callback, sends, effects) */
static void xa_CreateSourceVoice(XCtx *c) {
	u32 f = A(2), o;
	Voice *v;
	if (!A(1) || !f) RET(E_INVALIDARG, 8);
	o = new_voice(V_SOURCE, vt_src);
	v = voice_of(o);
	v->tag = M16(f); v->channels = M16(f + 2); v->rate = M32(f + 4); v->avg_bytes = M32(f + 8); v->block = M16(f + 12);
	v->spb = 1;
	if (v->tag == 2 && M16(f + 16) >= 2) v->spb = M16(f + 18); /* ADPCMWAVEFORMAT.wSamplesPerBlock */
	if (!v->spb) v->spb = 1; /* (a format saying 0: a division by it later) */
	if (!v->block) v->block = 1;
	v->bits = M16(f + 14);
	if (v->tag == 0xfffe && M16(f + 16) >= 22 && M32(f + 24) == 1) v->tag = 1; /* (extensible PCM) */
	else if (v->tag == 0xfffe && M16(f + 16) >= 22 && M32(f + 24) == 3) v->tag = 3; /* (extensible float) */
	set_sends(v, A(6));
	v->flags = A(3);
	v->max_ratio = f32_of(A(4));
	v->cb = A(5);
	{ /* Bink2's own voices (the movie sound, XRC_MOVIES=bink): always logged */
		extern u32 xrc_bink_base;
		u32 ra = M32(c->esp);
		if (xrc_bink_base && ra >= xrc_bink_base && ra < xrc_bink_base + 0x01000000u) v->catg = cat_volume(v->catk = v->channels == 1 ? CAT_VOICE : CAT_MUSIC); /* (cat_volume) */
		if (xrc_bink_base && ra >= xrc_bink_base && ra < xrc_bink_base + 0x01000000u)
			xrc_log("xrc: xaudio2: Bink2 made a source voice %08x: format %04x, %u channels, %u Hz, %u bits; sends %08x, callback %08x\n", o, v->tag, v->channels,
			        v->rate, v->bits, A(6), v->cb);
	}
	if (xrc_tool_env("XRC_XA2_LOG")) { /* each format once */
		static u32 seen[64][3];
		static int nseen;
		int k;
		for (k = 0; k < nseen && !(seen[k][0] == v->tag && seen[k][1] == v->channels && seen[k][2] == v->rate); k++) {}
		if (k == nseen && nseen < 64) {
			seen[nseen][0] = v->tag; seen[nseen][1] = v->channels; seen[nseen][2] = v->rate; nseen++;
			fprintf(stderr, "xrc: xaudio2: a source voice: format %04x, %u channels, %u Hz, block %u, %u samples/block, %u bits\n",
			        v->tag, v->channels, v->rate, v->block, v->spb, M16(f + 14));
		}
	}
	graph_log(c, "source", o, v);
	M32(A(1)) = o;
	xrc_ev('C', (u32)(v - voices)); xrc_ev('F', (u32)v->tag << 24 | (u32)v->channels << 20 | (v->rate & 0xfffffu));
	RET(S_OK, 8);
}
/* CreateSubmixVoice(this, **voice, channels, rate, flags, stage, sends, effects) */
static void xa_CreateSubmixVoice(XCtx *c) {
	u32 o = new_voice(V_SUBMIX, vt_voice);
	Voice *v = voice_of(o);
	v->channels = A(2); v->rate = A(3); v->flags = A(4); v->stage = A(5);
	set_sends(v, A(6));
	if (M32(c->esp) == 0x00d0cfd4u && v->channels == 6 && ncat_submix < 7) { /* (a category submix: see cat_volume) */
		int cat = ++ncat_submix;
		v->catg = cat_volume(v->catk = cat == 1 ? CAT_MUSIC : cat == 3 ? CAT_VOICE : CAT_SFX);
	}
	graph_log(c, "submix", o, v);
	M32(A(1)) = o;
	RET(S_OK, 8);
}
/* CreateMasteringVoice(this, **voice, channels, rate, flags, device, effects): XAUDIO2_DEFAULT_* (0) -> the device's */
static void xa_CreateMasteringVoice(XCtx *c) {
	u32 o = new_voice(V_MASTER, vt_voice);
	Voice *v = voice_of(o);
	v->channels = A(2) ? A(2) : 6; v->rate = A(3) ? A(3) : 48000; v->flags = A(4); /* (the default: the 5.1 device, put_mix_format) */
	M32(A(1)) = o;
	RET(S_OK, 7);
}
static void xa_StartEngine(XCtx *c) { engine_running = 1; RET(S_OK, 1); }
static void xa_StopEngine(XCtx *c) { engine_running = 0; RET(0, 1); }
static void xa_CommitChanges(XCtx *c) { RET(S_OK, 2); }
static int from_bink(XCtx *c); /* (below) */
static void xa_GetPerformanceData(XCtx *c) {
	u32 p = A(1), act = 0, tot = 0, sub = 0, lat = 480;
	int k;
	Voice *m = master_voice();
	for (k = 0; k < nvoices; k++)
		if (voices[k].alive) {
			if (voices[k].kind == V_SOURCE) { tot++; act += voices[k].started != 0; }
			else if (voices[k].kind == V_SUBMIX) sub++;
		}
	/* CurrentLatencyInSamples, at the mastering voice's rate: a pass (10 ms) + what waits at the host output ahead of a
	 * pass (smoothed, mix_end) + the device's own buffer (2026-11-25; before, 480 -- 10 ms, the pass alone, where ~70 ms
	 * is real: XRC_XA2_REPORT_LATENCY=0 for 480) */
	if (SWITCH("XRC_XA2_REPORT_LATENCY") && mix_out && mix_off == 0 && m && m->rate)
		lat = m->rate / 100u + (u32)(lat_q_ms * m->rate / 1000.0 + (double)host_audio_device_us(mix_out) * m->rate / 1e6 + 0.5);
	{
		static int said[2];
		int fb = from_bink(c);
		if (!said[fb]) { said[fb] = 1; xrc_log("xrc: xaudio2: GetPerformanceData (from %s): %u samples of latency%s\n", fb ? "Bink2" : "the game", lat, mix_off == 0 ? "" : " (no host output open yet)"); } /* (once each) */
	}
	memset(xrc_mem + p, 0, 64);
	M32(p + 28) = lat; /* CurrentLatencyInSamples */
	M32(p + 36) = act; M32(p + 40) = tot; M32(p + 44) = sub;
	RET(0, 2);
}
static void xa_SetDebugConfiguration(XCtx *c) { RET(0, 3); }

/* ============================================================================================ voices */
/* XAUDIO2_VOICE_DETAILS: CreationFlags InputChannels InputSampleRate */
static void vo_GetVoiceDetails(XCtx *c) {
	Voice *v = voice_of(A(0));
	M32(A(1)) = v->flags; M32(A(1) + 4) = v->channels; M32(A(1) + 8) = v->rate;
	RET(0, 2);
}
static void vo_GetEffectState(XCtx *c) { M32(A(2)) = 1; RET(0, 3); }
static void vo_GetEffectParameters(XCtx *c) { memset(xrc_mem + A(2), 0, A(3)); RET(S_OK, 4); }
/* XAUDIO2_FILTER_PARAMETERS: Type (LowPassFilter) Frequency OneOverQ -- the "no filter" default */
static void vo_GetFilterParameters(XCtx *c) {
	u32 p = A(1);
	M32(p) = 0; M32(p + 4) = u32_of(1.0f); M32(p + 8) = u32_of(1.0f);
	RET(0, 2);
}
static void vo_GetOutputFilterParameters(XCtx *c) {
	u32 p = A(2);
	M32(p) = 0; M32(p + 4) = u32_of(1.0f); M32(p + 8) = u32_of(1.0f);
	RET(0, 3);
}
/* a call from Bink2's code (the translated bink2w32.dll): its voice settings are logged (the first few, every build) */
static int from_bink(XCtx *c) {
	extern u32 xrc_bink_base;
	u32 ra = M32(c->esp);
	return xrc_bink_base && ra >= xrc_bink_base && ra < xrc_bink_base + 0x01000000u;
}
static int bink_logs;
static void vo_SetVolume(XCtx *c) {
	if (from_bink(c) && bink_logs < 48) { bink_logs++; xrc_log("xrc: xaudio2: Bink2 SetVolume(%08x, %.3f)\n", A(0), (double)f32_of(A(1))); }
	voice_of(A(0))->volume = f32_of(A(1));
	RET(S_OK, 3);
}
static void vo_GetVolume(XCtx *c) { M32(A(1)) = u32_of(voice_of(A(0))->volume); RET(0, 2); }
static void vo_GetChannelVolumes(XCtx *c) {
	Voice *v = voice_of(A(0));
	u32 k;
	for (k = 0; k < A(1); k++) M32(A(2) + 4 * k) = u32_of(k < 8 ? v->chvol[k] : 1.0f);
	RET(0, 3);
}
/* SetChannelVolumes(this, channels, volumes, operation set) */
static void vo_SetChannelVolumes(XCtx *c) {
	Voice *v = voice_of(A(0));
	u32 k;
	if (from_bink(c) && bink_logs < 48) {
		bink_logs++;
		xrc_log("xrc: xaudio2: Bink2 SetChannelVolumes(%08x, %u:", A(0), A(1));
		for (k = 0; k < A(1) && k < 8; k++) xrc_log(" %.3f", (double)f32_of(M32(A(2) + 4 * k)));
		xrc_log(")\n");
	}
	for (k = 0; k < A(1) && k < 8; k++) v->chvol[k] = f32_of(M32(A(2) + 4 * k));
	RET(S_OK, 4);
}
/* SetOutputVoices(this, sends) */
static void vo_SetOutputVoices(XCtx *c) { set_sends(voice_of(A(0)), A(1)); graph_log(c, "resend", A(0), voice_of(A(0))); RET(S_OK, 2); }
/* the send that goes to dest (0: the only one) */
static int send_index(Voice *v, u32 dest) {
	int k;
	if (!dest) return 0;
	if (v->nsend < 0) return 0;
	for (k = 0; k < v->nsend; k++) if (v->send[k] == dest) return k;
	return -1;
}
/* SetOutputMatrix(this, dest, source channels, dest channels, levels[dest][source], operation set) */
static void vo_SetOutputMatrix(XCtx *c) {
	Voice *v = voice_of(A(0));
	u32 sc = A(2), dc = A(3), k;
	int i = send_index(v, A(1));
	if (from_bink(c) && bink_logs < 48) {
		bink_logs++;
		xrc_log("xrc: xaudio2: Bink2 SetOutputMatrix(%08x -> %08x, %u -> %u channels:", A(0), A(1), sc, dc);
		for (k = 0; k < sc * dc && k < 64; k++) xrc_log(" %.3f", (double)f32_of(M32(A(4) + 4 * k)));
		xrc_log(")\n");
	}
	if (i < 0 || i >= 8 || sc * dc > 64) RET(S_OK, 6);
	for (k = 0; k < sc * dc; k++) v->mat[i][k] = f32_of(M32(A(4) + 4 * k));
	v->has_mat[i] = 1;
#ifndef XRC_NO_TOOLS
	{ /* (tools, XRC_XA2_VOICE_LOG=1: the levels the game gives each voice that is mixed into the VOICE category -- issue #96: speech far away) */
		static int on = -1;
		const Voice *dst = dest_of(v, i);
		if (on < 0) on = xrc_tool_env("XRC_XA2_VOICE_LOG") != 0;
		if (on && dst && dst->catk == CAT_VOICE) {
			float e = 0, mx = 0;
			float g[64] = {0}, gm = 0;
			for (k = 0; k < sc * dc; k++) { float l = v->mat[i][k]; e += l * l; if (l > mx) mx = l; }
			gains(v, i, dst, g); /* (what the mixer really uses: XRC_VOICE_FAR) */
			for (k = 0; k < 64; k++) if (g[k] > gm) gm = g[k];
			xrc_log("xrc: voice: %08x %u -> %u channels: power %.4f, largest %.4f, its volume %.4f, started %d, mixed at %.4f\n", A(0), sc, dc, (double)e, (double)mx, (double)v->volume, (int)v->started, (double)gm);
		}
	}
#endif
	RET(S_OK, 6);
}
/* GetOutputMatrix(this, dest, src channels, dest channels, levels[dest][src]) */
static void vo_GetOutputMatrix(XCtx *c) {
	Voice *v = voice_of(A(0));
	u32 s = A(2), d = A(3), i, j;
	int k = send_index(v, A(1));
	for (i = 0; i < d; i++)
		for (j = 0; j < s; j++)
			M32(A(4) + 4 * (i * s + j)) = u32_of(k >= 0 && k < 8 && v->has_mat[k] && s * d <= 64 ? v->mat[k][i * s + j] : i % s == j ? 1.0f : 0.0f);
	RET(0, 5);
}
static void vo_DestroyVoice(XCtx *c) {
	Voice *v = voice_of(A(0));
	v->alive = 0;
	v->started = 0;
	v->dead_pass = engine_passes;
	RET(0, 1);
}
static void vo_set_generic(XCtx *c) {
	/* the setters all voices accept: arguments from the method list */
	static const char *const n[] = {"SetOutputVoices", "SetEffectChain", "EnableEffect", "DisableEffect", "SetEffectParameters",
	                                "SetFilterParameters", "SetOutputFilterParameters", "SetChannelVolumes", "SetOutputMatrix"};
	static const int a[] = {2, 2, 3, 3, 5, 3, 4, 4, 6};
	const char *m = strstr(xrc_cur_import, "::");
	unsigned k;
	for (k = 0; m && k < sizeof a / sizeof a[0]; k++)
		if (!strcmp(m + 2, n[k])) RET(S_OK, a[k]);
	xrc_fatal(c, "xaudio2: %s is not implemented yet", xrc_cur_import);
}

static void sv_Start(XCtx *c) { Voice *v = voice_of(A(0)); v->started = 1; v->st_start++; xrc_ev('P', (u32)(v - voices)); RET(S_OK, 3); } /* (XRC_SYNC_TRACE: P a voice started, U a buffer submitted, M a buffer's first mix, C+F a voice made (F: its format tag << 24 | channels << 20 | rate), E a mixing pass) */
static void sv_Stop(XCtx *c) {
	Voice *v = voice_of(A(0));
	v->started = 0;
	v->st_stop++;
	RET(S_OK, 3);
}
static void sv_SubmitSourceBuffer(XCtx *c) {
	xrc_ev('U', (u32)(voice_of(A(0)) - voices));
	Voice *v = voice_of(A(0));
	u32 p = A(1);
	Buf *b;
	if (v->qn == MAXQ) RET(XAUDIO2_E_INVALID_CALL, 3);
	b = &v->q[(v->qhead + v->qn) % MAXQ];
	b->flags = M32(p); b->bytes = M32(p + 4); b->data = M32(p + 8); b->play_begin = M32(p + 12); b->play_len = M32(p + 16);
	b->loop_begin = M32(p + 20); b->loop_len = M32(p + 24); b->loop_count = M32(p + 28); b->ctx = M32(p + 32);
	v->st_submits++; v->st_bytes += b->bytes; v->st_qn += (unsigned)v->qn;
	v->cache_key[0] = v->cache_key[1] = 0; /* (decoded blocks: keyed by address -- the game may have rewritten it) */
	v->qn++;
	RET(S_OK, 3);
}
/* FlushSourceBuffers: the queued buffers but the one playing (of a started voice) are removed; as in XAudio2 their
 * OnBufferEnd runs from the engine thread, on its next pass. All removed (a stopped voice's): the next buffer plays from
 * its start (2026-11-25: the old one's position stayed -- the engine's resampling position took it at the next pass, and
 * that many of the next buffer's samples were skipped: a sound cut short or, past its length, silent) */
static void sv_FlushSourceBuffers(XCtx *c) {
	Voice *v = voice_of(A(0));
	int keep = v->head_started && v->started ? 1 : 0, k;
	v->st_flush++;
	for (k = keep; k < v->qn && v->nflushed < MAXQ; k++) v->flushed[v->nflushed++] = v->q[(v->qhead + k) % MAXQ].ctx;
	v->removed += (unsigned long long)(v->qn - keep);
	v->qn = keep;
	if (!keep) { v->head_started = 0; v->pos = 0; v->acc = 0; v->sprev_ok = 0; }
	RET(S_OK, 1);
}
static void sv_Discontinuity(XCtx *c) {
	Voice *v = voice_of(A(0));
	if (v->qn) v->q[(v->qhead + v->qn - 1) % MAXQ].flags |= 0x40;
	RET(S_OK, 1);
}
static void sv_ExitLoop(XCtx *c) { voice_of(A(0))->loops_left = 0; RET(S_OK, 2); }
/* XAUDIO2_VOICE_STATE: pCurrentBufferContext BuffersQueued SamplesPlayed (u64) */
static void sv_GetState(XCtx *c) {
	Voice *v = voice_of(A(0));
	u32 p = A(1);
	v->st_getstate++;
	M32(p) = v->qn ? v->q[v->qhead].ctx : 0;
	M32(p + 4) = (u32)(v->qn + v->nflushed); /* (flushed ones too, until their OnBufferEnd on the next pass) */
	M32(p + 8) = (u32)v->played;
	M32(p + 12) = (u32)(v->played >> 32);
	RET(0, 2);
}
static void sv_SetFrequencyRatio(XCtx *c) {
	Voice *v = voice_of(A(0));
	float r = f32_of(A(1));
	if (r < 1.0f / 1024) r = 1.0f / 1024;
	if (v->max_ratio > 0 && r > v->max_ratio) r = v->max_ratio;
	v->ratio = r;
	RET(S_OK, 3);
}
static void sv_GetFrequencyRatio(XCtx *c) { M32(A(1)) = u32_of(voice_of(A(0))->ratio); RET(0, 2); }
static void sv_SetSourceSampleRate(XCtx *c) { voice_of(A(0))->rate = A(1); RET(S_OK, 2); }

/* ============================================================================================ effects */
static void rv_QueryInterface(XCtx *c) { M32(A(0) + 8)++; M32(A(2)) = A(0); RET(S_OK, 3); }
static void rv_AddRef(XCtx *c) { RET(++M32(A(0) + 8), 1); }
static void rv_Release(XCtx *c) { u32 r = M32(A(0) + 8); if (r) M32(A(0) + 8) = --r; RET(r, 1); }

/* ============================================================================================ creation */
/* CoCreateInstance for the XAudio2 2.7 classes: 0 and *out set, or REGDB_E_CLASSNOTREG (out 0: only whether the
 * class is one of them) */
u32 xrc_xaudio2_create(const char *cls, u32 out) {
	if (!strcmp(cls, "{5a508685-a254-4fba-9b82-9a24b00306af}") || !strcmp(cls, "{db05ea35-0329-4d4b-a53a-6dead03d3852}")) {
		if (!out) return S_OK;
		make_vtables(); /* CLSID_XAudio2 / CLSID_XAudio2_Debug: one engine per process */
		if (!engine_obj) {
			engine_obj = xrc_heap_alloc(16, 1);
			M32(engine_obj) = vt_xa2;
		} else engine_refs++;
		M32(out) = engine_obj;
		return S_OK;
	}
	if (!strcmp(cls, "{6a93130e-1d53-41d1-a9cf-e758800bb179}") || !strcmp(cls, "{c4f82dd4-cb4e-4ce1-8bdb-ee32d4198269}")) {
		u32 o; /* CLSID_AudioReverb (/ _Debug) */
		if (!out) return S_OK;
		o = xrc_heap_alloc(16, 1);
		make_vtables();
		M32(o) = vt_reverb;
		M32(o + 8) = 1;
		M32(out) = o;
		return S_OK;
	}
	return 0x80040154u;
}

#define M(i, n, f) {DLL, i "::" #n, f}
#define GEN_VOICE(m, a) {DLL, "IXAudio2Voice::" #m, vo_set_generic},
const XrcImport xrc_hle_xaudio2[] = {
	{DLL, "xrc_xa2_engine_thread", hle_xa2_engine_thread},
	M("IXAudio2", QueryInterface, xa_QueryInterface), M("IXAudio2", AddRef, xa_AddRef), M("IXAudio2", Release, xa_Release),
	M("IXAudio2", GetDeviceCount, xa_GetDeviceCount), M("IXAudio2", GetDeviceDetails, xa_GetDeviceDetails),
	M("IXAudio2", Initialize, xa_Initialize), M("IXAudio2", RegisterForCallbacks, xa_RegisterForCallbacks),
	M("IXAudio2", UnregisterForCallbacks, xa_UnregisterForCallbacks), M("IXAudio2", CreateSourceVoice, xa_CreateSourceVoice),
	M("IXAudio2", CreateSubmixVoice, xa_CreateSubmixVoice), M("IXAudio2", CreateMasteringVoice, xa_CreateMasteringVoice),
	M("IXAudio2", StartEngine, xa_StartEngine), M("IXAudio2", StopEngine, xa_StopEngine),
	M("IXAudio2", CommitChanges, xa_CommitChanges), M("IXAudio2", GetPerformanceData, xa_GetPerformanceData),
	M("IXAudio2", SetDebugConfiguration, xa_SetDebugConfiguration),
	M("IXAudio2Voice", GetVoiceDetails, vo_GetVoiceDetails), M("IXAudio2Voice", GetEffectState, vo_GetEffectState),
	M("IXAudio2Voice", GetEffectParameters, vo_GetEffectParameters),
	M("IXAudio2Voice", GetFilterParameters, vo_GetFilterParameters),
	M("IXAudio2Voice", GetOutputFilterParameters, vo_GetOutputFilterParameters),
	M("IXAudio2Voice", SetVolume, vo_SetVolume), M("IXAudio2Voice", GetVolume, vo_GetVolume),
	M("IXAudio2Voice", GetChannelVolumes, vo_GetChannelVolumes), M("IXAudio2Voice", GetOutputMatrix, vo_GetOutputMatrix),
	M("IXAudio2Voice", SetChannelVolumes, vo_SetChannelVolumes), M("IXAudio2Voice", SetOutputVoices, vo_SetOutputVoices),
	M("IXAudio2Voice", SetOutputMatrix, vo_SetOutputMatrix),
	M("IXAudio2Voice", DestroyVoice, vo_DestroyVoice),
	M("IXAudio2SourceVoice", Start, sv_Start), M("IXAudio2SourceVoice", Stop, sv_Stop),
	M("IXAudio2SourceVoice", SubmitSourceBuffer, sv_SubmitSourceBuffer),
	M("IXAudio2SourceVoice", FlushSourceBuffers, sv_FlushSourceBuffers),
	M("IXAudio2SourceVoice", Discontinuity, sv_Discontinuity), M("IXAudio2SourceVoice", ExitLoop, sv_ExitLoop),
	M("IXAudio2SourceVoice", GetState, sv_GetState), M("IXAudio2SourceVoice", SetFrequencyRatio, sv_SetFrequencyRatio),
	M("IXAudio2SourceVoice", GetFrequencyRatio, sv_GetFrequencyRatio),
	M("IXAudio2SourceVoice", SetSourceSampleRate, sv_SetSourceSampleRate),
	M("XAPOReverb", QueryInterface, rv_QueryInterface), M("XAPOReverb", AddRef, rv_AddRef), M("XAPOReverb", Release, rv_Release),
	I_VOICE(GEN_VOICE)
};
const unsigned xrc_hle_xaudio2_n = sizeof xrc_hle_xaudio2 / sizeof xrc_hle_xaudio2[0];
