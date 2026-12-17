/* Host audio output for the PSP port: captures PCM produced by
 * guest sceAudio outputs (which include the SAS mixer output and any
 * direct/atrac-decoded PCM the game plays) and plays it through ALSA.
 * If no audio device is available the capture is silently discarded
 * (virtual timing is unaffected). */
#pragma once
#include <stdint.h>
struct HostMachine;

void audio_init(struct HostMachine* m);
void audio_shutdown(struct HostMachine* m);
void audio_reset_output(void);
/* capture guest PCM buffer for a channel output; volL/volR are PSP pan
 * volumes (0x8000 = unity) when panned!=0, ignored otherwise. */
void audio_capture(struct HostMachine* m, int ch, uint32_t guestBuf, int panned, int volL, int volR);
/* non-blocking output: returns samples enqueued (>0) or a negative busy error */
int audio_capture_nb(struct HostMachine* m, int ch, uint32_t guestBuf, int volL, int volR);
uint64_t audio_ch_busy_until(struct HostMachine* m, int ch);
/* channel bookkeeping used by the timing hooks in ge.c */
void audio_ch_reserve(struct HostMachine* m, int ch, int samples, int format);
void audio_ch_release(struct HostMachine* m, int ch);
void audio_ch_set_len(struct HostMachine* m, int ch, int samples);
void audio_ch_set_volume(struct HostMachine* m, int ch, int volL, int volR);
void audio_ch_set_format(struct HostMachine* m, int ch, int format);
int audio_ch_samples(struct HostMachine* m, int ch);
uint64_t audio_ch_delay_us(struct HostMachine* m, int ch);
int audio_ch_rest_length(struct HostMachine* m, int ch);
int audio_ch_alloc(struct HostMachine* m);
