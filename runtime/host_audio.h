/* host_audio.h - a PCM stream to the host's audio output (host_audio.c) */
#ifndef HOST_AUDIO_H
#define HOST_AUDIO_H
typedef struct HostAudio HostAudio;
HostAudio *host_audio_open(unsigned rate, unsigned channels); /* 16-bit interleaved; 0: no output (or this format) */
int host_audio_write(HostAudio *a, const void *pcm, unsigned bytes); /* queues, blocking while full; 0: aborted */
void host_audio_pause(HostAudio *a, int pause);
double host_audio_time(HostAudio *a); /* seconds played so far (stops while paused) */
int host_audio_idle(HostAudio *a);    /* everything queued has played */
void host_audio_abort(HostAudio *a);  /* a blocked / later host_audio_write returns 0 */
int host_audio_try_write(HostAudio *a, const void *pcm, unsigned bytes, unsigned max_ms); /* never blocks: 0 (dropped) when more than max_ms is queued */
unsigned host_audio_queued_ms(HostAudio *a);
unsigned host_audio_device_us(HostAudio *a); /* the device's own buffer, played after what is queued (SDL: its callback's samples; AAudio: its buffer) */
unsigned host_audio_xruns(HostAudio *a);     /* the device's own underruns so far (AAudio's getXRunCount; SDL: 0) */
void host_audio_close(HostAudio *a);
/* the game is ending (its window closed, ExitProcess): every open output paused and aborted at once, and no new one
 * opens -- nothing more is heard (what was queued included) */
void host_audio_silence_all(void);
/* every output muted (on 1) or heard again (0), all else going on as it does -- Android, in the background: what is queued is
 * still consumed at its rate (the game's timing unchanged), played as silence. (A no-op on the other hosts) */
void host_audio_mute_all(int on);
/* the output devices changed (SDL's events: vk_d3d9.c pump_events) -- added: one more; else output id's device is gone --, and
 * how often they have so far: a host_audio_open that failed is worth another try when the count has moved */
void host_audio_device_event(int added, unsigned id);
unsigned host_audio_devices(void);
#include "xrc_quiet.h" /* (-DXRC_NO_TOOLS: nothing printed) */
#endif
