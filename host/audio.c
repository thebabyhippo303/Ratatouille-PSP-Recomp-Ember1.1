/* Host audio: ALSA playback thread fed by guest sceAudio outputs.
 * Channel state/timing lives here; ge.c's ge_audio_* hooks delegate.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <pthread.h>
#include <alsa/asoundlib.h>
#include "host.h"
#include "audio.h"

#define AUDIO_RING_FRAMES 16384
#define AUDIO_CHANNELS_MAX 16

typedef struct AudioChannel {
  int reserved;
  int samples;      /* reserved sample count (per channel) */
  int format;       /* 0 = mono, 1 = stereo */
  int dataLen;      /* samples per output */
  int volL, volR;   /* ChangeChannelVolume caps, 0x8000 = unity */
  uint64_t playStartUs;
  int playLen;      /* samples in current virtual playback, 0 = idle */
} AudioChannel;

typedef struct AudioState {
  int inited, enabled, noAudio;
  AudioChannel ch[AUDIO_CHANNELS_MAX];
  /* ring buffer of interleaved stereo s16 frames */
  int16_t* ring;
  int ringHead, ringTail, ringCount;
  pthread_mutex_t lock;
  pthread_cond_t cond;
  pthread_t thread;
  int threadRunning;
  int flush, fade;
  uint64_t queued, written, discarded, recoveries, errors;
  HostMachine* m;
} AudioState;

static AudioState g_audio;

static void* audio_thread_main(void* arg) {
  AudioState* a = (AudioState*)arg;
  HostMachine* m = a->m;
  snd_pcm_t* pcm = NULL;
  const char* dev = getenv("RAT_AUDIO_DEVICE");
  if (!dev) dev = "default";
  if (snd_pcm_open(&pcm, dev, SND_PCM_STREAM_PLAYBACK, 0) == 0 && pcm) {
    // Negotiate 44.1 kHz exactly. Let ALSA convert when the device prefers another rate.
    if (snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED,
                           2, 44100, 1, 93000) < 0) {
      snd_pcm_close(pcm);
      pcm = NULL;
    } else {
      machine_log(m, "[audio] ALSA opened device '%s' rate=44100\n", dev);
    }
  }
  if (!pcm) machine_log(m, "[audio] no ALSA playback device ('%s'), audio discarded\n", dev);
  int16_t frames[512*2];
  for (;;) {
    pthread_mutex_lock(&a->lock);
    while (!a->ringCount && !a->flush && a->threadRunning)
      pthread_cond_wait(&a->cond, &a->lock);
    if (!a->threadRunning) { pthread_mutex_unlock(&a->lock); break; }
    int flush = a->flush;
    a->flush = 0;
    int n = a->ringCount < 512 ? a->ringCount : 512;
    for (int i = 0; i < n; ++i) {
      frames[i*2] = a->ring[a->ringTail*2];
      frames[i*2+1] = a->ring[a->ringTail*2+1];
      a->ringTail = (a->ringTail + 1) % AUDIO_RING_FRAMES;
    }
    a->ringCount -= n;
    pthread_mutex_unlock(&a->lock);
    if (!pcm) continue;
    if (flush) {
      snd_pcm_drop(pcm);
      snd_pcm_prepare(pcm);
    }
    int retries = 0;
    for (int done = 0; done < n; ) {
      snd_pcm_sframes_t w = snd_pcm_writei(pcm, frames + done*2, (snd_pcm_uframes_t)(n-done));
      if (w <= 0) {
        if (w < 0 && retries++ < 2 && snd_pcm_recover(pcm, (int)w, 1) >= 0) {
          ++a->recoveries;
          continue;
        }
        ++a->errors;
        break;
      }
      done += (int)w;
      a->written += (uint64_t)w;
    }
  }
  if (pcm) { snd_pcm_drop(pcm); snd_pcm_close(pcm); }
  return NULL;
}

/* Pause and mute discard pending audio. The worker owns the device and
 * restarts it, while newly queued audio fades in over ten milliseconds. */
void audio_reset_output(void) {
  AudioState* a = &g_audio;
  if (!a->inited || !a->enabled) return;
  pthread_mutex_lock(&a->lock);
  a->discarded += a->ringCount;
  a->ringHead = a->ringTail = a->ringCount = 0;
  a->flush = 1;
  a->fade = 441;
  pthread_cond_signal(&a->cond);
  pthread_mutex_unlock(&a->lock);
}

void audio_init(HostMachine* m) {
  AudioState* a = &g_audio;
  if (a->inited) return;
  memset(a, 0, sizeof *a);
  a->m = m;
  a->inited = 1;
  a->noAudio = m->no_audio;
  if (getenv("RAT_AUDIO") && !strcmp(getenv("RAT_AUDIO"), "0")) a->noAudio = 1;
  for (int i = 0; i < AUDIO_CHANNELS_MAX; i++) {
    a->ch[i].volL = a->ch[i].volR = 0x8000;
    a->ch[i].format = 1;
  }
  if (a->noAudio) {
    machine_log(m, "[audio] muted, device disabled\n");
    return;
  }
  a->ring = calloc((size_t)AUDIO_RING_FRAMES * 2, sizeof(int16_t));
  if (!a->ring) { machine_log(m, "[audio] ring allocation failed\n"); return; }
  pthread_mutex_init(&a->lock, NULL);
  pthread_cond_init(&a->cond, NULL);
  a->threadRunning = 1;
  a->enabled = 1;
  if (pthread_create(&a->thread, NULL, audio_thread_main, a) != 0) {
    a->enabled = 0;
    a->threadRunning = 0;
  }
}

void audio_shutdown(HostMachine* m) {
  AudioState* a = &g_audio;
  if (!a->inited) return;
  if (a->threadRunning) {
    pthread_mutex_lock(&a->lock);
    a->threadRunning = 0;
    pthread_cond_broadcast(&a->cond);
    pthread_mutex_unlock(&a->lock);
    pthread_join(a->thread, NULL);
    machine_log(m, "[audio] queued=%llu written=%llu discarded=%llu pending=%d recovered=%llu errors=%llu\n",
                (unsigned long long)a->queued, (unsigned long long)a->written,
                (unsigned long long)a->discarded, a->ringCount,
                (unsigned long long)a->recoveries, (unsigned long long)a->errors);
  }
  if (a->ring) {
    pthread_mutex_destroy(&a->lock);
    pthread_cond_destroy(&a->cond);
    free(a->ring);
    a->ring = NULL;
  }
  a->inited = 0;
}

static void audio_ensure(HostMachine* m) {
  if (!g_audio.inited) audio_init(m);
}

int audio_ch_alloc(HostMachine* m) {
  (void)m;
  audio_ensure(m);
  AudioState* a = &g_audio;
  for (int i = 0; i < 8; i++) if (!a->ch[i].reserved) return i;
  for (int i = 0; i < AUDIO_CHANNELS_MAX; i++) if (!a->ch[i].reserved) return i;
  return -1;
}
void audio_ch_reserve(HostMachine* m, int ch, int samples, int format) {
  audio_ensure(m);
  if (ch < 0 || ch >= AUDIO_CHANNELS_MAX) return;
  AudioChannel* c = &g_audio.ch[ch];
  c->reserved = 1;
  c->samples = samples;
  c->dataLen = samples;
  c->format = (format & 0x10) ? 0 : 1;
  c->playLen = 0;
}
void audio_ch_release(HostMachine* m, int ch) {
  (void)m;
  if (ch < 0 || ch >= AUDIO_CHANNELS_MAX) return;
  g_audio.ch[ch].reserved = 0;
  g_audio.ch[ch].playLen = 0;
}
void audio_ch_set_len(HostMachine* m, int ch, int samples) {
  audio_ensure(m);
  if (ch < 0 || ch >= AUDIO_CHANNELS_MAX || samples <= 0) return;
  g_audio.ch[ch].dataLen = samples;
}
void audio_ch_set_volume(HostMachine* m, int ch, int volL, int volR) {
  audio_ensure(m);
  if (ch < 0 || ch >= AUDIO_CHANNELS_MAX) return;
  g_audio.ch[ch].volL = volL;
  g_audio.ch[ch].volR = volR;
}
void audio_ch_set_format(HostMachine* m, int ch, int format) {
  audio_ensure(m);
  if (ch < 0 || ch >= AUDIO_CHANNELS_MAX) return;
  g_audio.ch[ch].format = (format & 0x10) ? 0 : 1;
}
int audio_ch_samples(HostMachine* m, int ch) {
  (void)m;
  if (ch < 0 || ch >= AUDIO_CHANNELS_MAX) return 0;
  return g_audio.ch[ch].dataLen > 0 ? g_audio.ch[ch].dataLen : g_audio.ch[ch].samples;
}
uint64_t audio_ch_delay_us(HostMachine* m, int ch) {
  int s = audio_ch_samples(m, ch);
  if (s <= 0) return 0;
  uint64_t us = (uint64_t)s * 1000000ull / 44100ull;
  if (us > 60000) us = 60000;
  return us;
}
int audio_ch_rest_length(HostMachine* m, int ch) {
  (void)m;
  if (ch < 0 || ch >= AUDIO_CHANNELS_MAX) return 0;
  AudioChannel* c = &g_audio.ch[ch];
  if (!c->playLen) return 0;
  uint64_t elapsedUs = (m->now_us > c->playStartUs) ? (m->now_us - c->playStartUs) : 0;
  int played = (int)(elapsedUs * 44100ull / 1000000ull);
  int rest = c->playLen - played;
  return rest > 0 ? rest : 0;
}

uint64_t audio_ch_busy_until(HostMachine* m, int ch) {
  if (ch < 0 || ch >= AUDIO_CHANNELS_MAX) return 0;
  AudioChannel* c = &g_audio.ch[ch];
  if (!c->playLen) return 0;
  uint64_t end = c->playStartUs + (uint64_t)c->playLen * 1000000ull / 44100ull;
  return end > m->now_us ? end : 0;
}

int audio_capture_nb(HostMachine* m, int ch, uint32_t guestBuf, int volL, int volR) {
  audio_ensure(m);
  if (ch < 0 || ch >= AUDIO_CHANNELS_MAX || !guestBuf) return (int)0x8026000Bu;
  if (audio_ch_busy_until(m, ch)) return (int)0x8026000Bu; /* SCE_ERROR_AUDIO_CHANNEL_BUSY */
  audio_capture(m, ch, guestBuf, 1, volL, volR);
  return audio_ch_samples(m, ch);
}

void audio_capture(HostMachine* m, int ch, uint32_t guestBuf, int panned, int volL, int volR) {
  audio_ensure(m);
  if (ch < 0 || ch >= AUDIO_CHANNELS_MAX || !guestBuf) return;
  AudioChannel* c = &g_audio.ch[ch];
  int n = audio_ch_samples(m, ch);
  if (n <= 0) return;
  c->playStartUs = m->now_us;
  c->playLen = n;
  if (m->muted || !m->volume || g_audio.noAudio || !g_audio.enabled || !g_audio.ring || m->fields < m->fast_until) return;
  int panL = panned ? volL : 0x8000;
  int panR = panned ? volR : 0x8000;
  /* combine pan with per-channel volume caps (both 0x8000 = unity) */
  const int16_t* src = (const int16_t*)gptr(m, guestBuf);
  { static int dbgCh[16];
    static int dbgOn = -1;
    if (dbgOn < 0) dbgOn = getenv("RAT_PEAK_LOG") ? 1 : 0;
    if (dbgOn && ch >= 0 && ch < 16 && dbgCh[ch] < 100000) {
      int peak = 0;
      int lim = n * (c->format ? 2 : 1);
      for (int i = 0; i < lim; i++) { int v = src[i] < 0 ? -src[i] : src[i]; if (v > peak) peak = v; }
      if (peak > 0) { machine_log(m, "[audio] capture ch=%d n=%d fmt=%d peak=%d\n", ch, n, c->format, peak); dbgCh[ch]++; }
    } }
  pthread_mutex_lock(&g_audio.lock);
  for (int i = 0; i < n; i++) {
    int sl, sr;
    if (c->format) {
      sl = src[i * 2]; sr = src[i * 2 + 1];
    } else {
      sl = sr = src[i];
    }
    int64_t vl = ((int64_t)sl * panL * c->volL) >> 30;
    int64_t vr = ((int64_t)sr * panR * c->volR) >> 30;
    if (g_audio.fade > 0) {
      int gain = 441 - g_audio.fade--;
      vl = vl*gain/441;
      vr = vr*gain/441;
    }
    vl = vl*m->volume/100;
    vr = vr*m->volume/100;
    if (vl > 32767) vl = 32767; if (vl < -32768) vl = -32768;
    if (vr > 32767) vr = 32767; if (vr < -32768) vr = -32768;
    if (g_audio.ringCount >= AUDIO_RING_FRAMES) {
      /* ring full: drop oldest frame to stay close to realtime */
      g_audio.ringTail = (g_audio.ringTail + 1) % AUDIO_RING_FRAMES;
      g_audio.ringCount--;
      g_audio.discarded++;
    }
    int idx = g_audio.ringHead;
    g_audio.ring[idx * 2] = (int16_t)vl;
    g_audio.ring[idx * 2 + 1] = (int16_t)vr;
    g_audio.ringHead = (g_audio.ringHead + 1) % AUDIO_RING_FRAMES;
    g_audio.ringCount++;
    g_audio.queued++;
  }
  pthread_cond_broadcast(&g_audio.cond);
  pthread_mutex_unlock(&g_audio.lock);
}
