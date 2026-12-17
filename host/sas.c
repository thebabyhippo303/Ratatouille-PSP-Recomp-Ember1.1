/* PSP SAS mixer: 32 voices, VAG (PSX ADPCM) decoding, ADSR envelopes,
 * pitch resampling with linear interpolation, dry+send mixing.
 * Behaviour follows the PSP hardware SAS as documented by public
 * reference implementations (notably PPSSPP's sceSas/SasAudio).
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "host.h"
#include "sas.h"

#define SAS_VOICES_MAX 32
#define SAS_VOL_MAX 0x1000
#define SAS_PITCH_BASE 0x1000
#define SAS_PITCH_MASK 0xFFF
#define SAS_PITCH_MAX 0x4000
#define ENV_HEIGHT_MAX 0x40000000LL

enum { VT_OFF = 0, VT_VAG, VT_NOISE, VT_PCM };
enum { CM_LINEAR_INC = 0, CM_LINEAR_DEC = 1, CM_LINEAR_BENT = 2, CM_EXP_DEC = 3, CM_EXP_INC = 4, CM_DIRECT = 5 };
enum { ST_OFF = -1, ST_KEYON = -2, ST_KEYON_STEP = -42, ST_ATTACK = 0, ST_DECAY = 1, ST_SUSTAIN = 2, ST_RELEASE = 3 };

typedef struct SasEnv {
  int attackRate, decayRate, sustainRate, sustainLevel, releaseRate;
  int attackType, decayType, sustainType, releaseType;
  int state;
  int64_t height;
} SasEnv;

typedef struct SasVoice {
  int playing, paused, on, type;
  /* VAG decoder */
  uint32_t vagAddr, vagSize;
  int16_t vagSamples[28];
  int vagCurSample;
  uint32_t vagData, vagRead;
  int vagCurBlock, vagLoopStartBlock, vagNumBlocks;
  int vagS1, vagS2;
  int vagLoopEnabled, vagLoopAtNext, vagEnd;
  /* PCM fallback (unused by ULUS10247, kept for completeness) */
  uint32_t pcmAddr; int pcmSize, pcmIndex, pcmLoopPos, loop;
  uint32_t sampleFrac;
  int pitch;
  int noiseFreq;
  int volumeLeft, volumeRight, effectLeft, effectRight;
  int16_t hist[2];
  SasEnv env;
} SasVoice;

typedef struct SasCore {
  int used;
  uint32_t coreAddr;
  int grain, maxVoices, outputMode, sampleRate;
  SasVoice voices[SAS_VOICES_MAX];
  /* reverb/effect (wet passthrough only; no DSP reverb modelling yet) */
  int revType, revDelay, revFeedback, revLeftVol, revRightVol, revDryOn, revWetOn;
} SasCore;

static SasCore g_cores[8];

static SasCore* sas_find(HostMachine* m, uint32_t coreAddr, int create) {
  SasCore* free_slot = NULL;
  for (int i = 0; i < 8; i++) {
    if (g_cores[i].used && g_cores[i].coreAddr == coreAddr) return &g_cores[i];
    if (!g_cores[i].used && !free_slot) free_slot = &g_cores[i];
  }
  if (!create || !free_slot) return NULL;
  memset(free_slot, 0, sizeof *free_slot);
  free_slot->used = 1;
  free_slot->coreAddr = coreAddr;
  free_slot->grain = 256;
  free_slot->maxVoices = SAS_VOICES_MAX;
  free_slot->outputMode = 0;
  free_slot->sampleRate = 44100;
  free_slot->revType = -1;
  free_slot->revDryOn = 1;
  for (int i = 0; i < SAS_VOICES_MAX; i++) {
    SasVoice* v = &free_slot->voices[i];
    v->pitch = SAS_PITCH_BASE;
    v->volumeLeft = v->volumeRight = SAS_VOL_MAX;
    v->effectLeft = v->effectRight = SAS_VOL_MAX;
    v->env.decayType = CM_LINEAR_DEC;
    v->env.sustainType = CM_LINEAR_DEC;
    v->env.releaseType = CM_LINEAR_DEC;
    v->env.state = ST_OFF;
    v->vagEnd = 1;
    v->vagCurSample = 28;
  }
  (void)m;
  return free_slot;
}

static int clamp16(int v) { return v < -32768 ? -32768 : (v > 32767 ? 32767 : v); }

/* ---------------- VAG decoding (16-byte blocks, 28 samples) ---------------- */
static const uint8_t vag_coef[6][2] = {
  {0,0},{60,0},{115,52},{98,55},{122,60},{143,61}
};
static void vag_start(SasVoice* v, uint32_t data, int size, int loopEnabled) {
  v->vagLoopEnabled = loopEnabled;
  v->vagLoopAtNext = 0;
  v->vagLoopStartBlock = -1;
  v->vagNumBlocks = size / 16;
  v->vagEnd = 0;
  v->vagData = data;
  v->vagRead = data;
  v->vagCurSample = 28;
  v->vagCurBlock = -1;
  v->vagS1 = 0; v->vagS2 = 0;
}
/* Decode next block from guest memory into v->vagSamples; returns 0 at end. */
static int vag_decode_block(HostMachine* m, SasVoice* v) {
  if (v->vagCurBlock == v->vagNumBlocks - 1) { v->vagEnd = 1; return 0; }
  const uint8_t* p = gptr(m, v->vagRead);
  int predict = p[0];
  int shift = predict & 0xF;
  predict >>= 4;
  int flags = p[1];
  if (flags == 7) { v->vagEnd = 1; return 0; }
  if (flags == 6) v->vagLoopStartBlock = v->vagCurBlock;
  else if (flags == 3 && v->vagLoopEnabled) v->vagLoopAtNext = 1;
  int s1 = v->vagS1, s2 = v->vagS2;
  int c1 = vag_coef[predict & 7][0];
  int c2 = -vag_coef[predict & 7][1];
  const uint8_t* d = p + 2;
  for (int i = 0; i < 28; i += 2) {
    uint8_t b = *d++;
    int sample1 = (int)(int16_t)((b & 0xF) << 12) >> shift;
    int sample2 = (int)(int16_t)((b & 0xF0) << 8) >> shift;
    s2 = clamp16(sample1 + ((s1 * c1 + s2 * c2) >> 6));
    s1 = clamp16(sample2 + ((s2 * c1 + s1 * c2) >> 6));
    v->vagSamples[i] = (int16_t)s2;
    v->vagSamples[i + 1] = (int16_t)s1;
  }
  v->vagS1 = s1; v->vagS2 = s2;
  v->vagCurSample = 0;
  v->vagCurBlock++;
  v->vagRead += 16;
  return 1;
}
static void vag_get_samples(HostMachine* m, SasVoice* v, int16_t* out, int n) {
  if (v->vagEnd) { memset(out, 0, (size_t)n * sizeof(int16_t)); return; }
  for (int i = 0; i < n; i++) {
    if (v->vagCurSample == 28) {
      if (v->vagLoopAtNext) {
        v->vagRead = v->vagData + 16 * (uint32_t)v->vagLoopStartBlock + 16;
        v->vagCurBlock = v->vagLoopStartBlock;
        v->vagLoopAtNext = 0;
      }
      if (!vag_decode_block(m, v)) { memset(out + i, 0, (size_t)(n - i) * sizeof(int16_t)); return; }
    }
    out[i] = v->vagSamples[v->vagCurSample++];
  }
}

/* ---------------- ADSR envelope ---------------- */
static void env_walk(SasEnv* e, int type, int rate) {
  switch (type) {
    case CM_LINEAR_INC: e->height += rate; break;
    case CM_LINEAR_DEC: e->height -= rate; break;
    case CM_LINEAR_BENT:
      e->height += (e->height <= ENV_HEIGHT_MAX * 3 / 4) ? rate : rate / 4;
      break;
    case CM_EXP_DEC: {
      int64_t d = e->height - ENV_HEIGHT_MAX;
      d += (-d * (int64_t)rate) >> 32;
      e->height = d + ENV_HEIGHT_MAX - (rate + 3UL) / 4UL;
      break;
    }
    case CM_EXP_INC: {
      int64_t d = e->height - ENV_HEIGHT_MAX;
      d += (-d * (int64_t)rate) >> 32;
      e->height = d + 0x4000 + ENV_HEIGHT_MAX;
      break;
    }
    case CM_DIRECT: e->height = rate; break;
    default: e->height += rate; break;
  }
}
static void env_set_state(SasEnv* e, int st) {
  if (e->height > ENV_HEIGHT_MAX) e->height = ENV_HEIGHT_MAX;
  e->state = st;
}
static void env_step(SasEnv* e) {
  switch (e->state) {
    case ST_ATTACK:
      env_walk(e, e->attackType, e->attackRate);
      if (e->height >= ENV_HEIGHT_MAX || e->height < 0) env_set_state(e, ST_DECAY);
      break;
    case ST_DECAY:
      env_walk(e, e->decayType, e->decayRate);
      if (e->height < e->sustainLevel) env_set_state(e, ST_SUSTAIN);
      break;
    case ST_SUSTAIN:
      env_walk(e, e->sustainType, e->sustainRate);
      if (e->height <= 0) { e->height = 0; env_set_state(e, ST_RELEASE); }
      break;
    case ST_RELEASE:
      env_walk(e, e->releaseType, e->releaseRate);
      if (e->height <= 0) { e->height = 0; env_set_state(e, ST_OFF); }
      break;
    case ST_KEYON:
      e->height = 0; env_set_state(e, ST_KEYON_STEP); break;
    case ST_KEYON_STEP:
      e->height++;
      if (e->height >= 31) { e->height = 0; env_set_state(e, ST_ATTACK); }
      break;
    default: break;
  }
}
static int env_height(SasEnv* e) {
  return (int)(e->height > ENV_HEIGHT_MAX ? ENV_HEIGHT_MAX : e->height);
}
static int simple_rate(int n) {
  n &= 0x7F;
  if (n == 0x7F) return 0;
  int rate = (int)(((7 - (n & 3)) << 26) >> (n >> 2));
  return rate ? rate : 1;
}
static int exponent_rate(int n) {
  n &= 0x7F;
  if (n == 0x7F) return 0;
  int rate = (int)(((7 - (n & 3)) << 24) >> (n >> 2));
  return rate ? rate : 1;
}

/* ---------------- voice sample source ---------------- */
static void voice_read_samples(HostMachine* m, SasVoice* v, int16_t* out, int n) {
  switch (v->type) {
    case VT_VAG: vag_get_samples(m, v, out, n); break;
    case VT_PCM: {
      int need = n; int16_t* o = out;
      while (need > 0) {
        int avail = v->pcmSize - v->pcmIndex;
        if (avail <= 0) break;
        int take = avail < need ? avail : need;
        memcpy(o, gptr(m, v->pcmAddr) + v->pcmIndex * 2, (size_t)take * 2);
        v->pcmIndex += take; o += take; need -= take;
        if (v->pcmIndex >= v->pcmSize) {
          if (!v->loop) break;
          v->pcmIndex = v->pcmLoopPos;
        }
      }
      if (need > 0) memset(o, 0, (size_t)need * 2);
      break;
    }
    default: memset(out, 0, (size_t)n * 2); break;
  }
}
static int voice_ended(SasVoice* v) {
  switch (v->type) {
    case VT_VAG: return v->vagEnd;
    case VT_PCM: return v->pcmIndex >= v->pcmSize;
    default: return 0;
  }
}

/* ---------------- mixing ---------------- */
static void mix_core(HostMachine* m, SasCore* c, uint32_t outAddr, uint32_t inAddr, int inL, int inR, int useIn) {
  int grain = c->grain;
  if (grain <= 0) grain = 256;
  if (grain > 2048) grain = 2048;
  int32_t* mix = calloc((size_t)grain * 2, sizeof(int32_t));
  int32_t* send = calloc((size_t)grain * 2, sizeof(int32_t));
  int16_t* temp = malloc(sizeof(int16_t) * (size_t)(grain * 4 + 4));
  if (!mix || !send || !temp) { free(mix); free(send); free(temp); return; }

  for (int vi = 0; vi < SAS_VOICES_MAX; vi++) {
    SasVoice* v = &c->voices[vi];
    if (!v->playing || v->paused) continue;
    if (v->type == VT_VAG && !v->vagAddr) continue;
    if (v->type == VT_PCM && !v->pcmAddr) continue;

    int pitch = v->pitch;
    if (pitch < 0) pitch = 0;
    if (pitch > SAS_PITCH_MAX) pitch = SAS_PITCH_MAX;
    uint32_t frac = v->sampleFrac;
    int toRead = (int)((frac + (uint32_t)(pitch * grain)) >> 12) + 2;
    if (toRead > grain * 4) toRead = grain * 4;
    temp[0] = v->hist[0]; temp[1] = v->hist[1];
    voice_read_samples(m, v, temp + 2, toRead);
    int tempPos = 2 + toRead;
    int needsInterp = (pitch != SAS_PITCH_BASE) || (frac & SAS_PITCH_MASK);
    for (int i = 0; i < grain; i++) {
      int idx = (int)(frac >> 12);
      if (idx > tempPos - 2) idx = tempPos - 2;
      int sample = temp[idx];
      if (needsInterp) {
        int f = (int)(frac & SAS_PITCH_MASK);
        sample = temp[idx] - (((temp[idx] - temp[idx + 1]) * f) >> 12);
      }
      frac += (uint32_t)pitch;
      int envVal = env_height(&v->env);
      if (envVal < 0) envVal = 0;
      env_step(&v->env);
      envVal = (envVal + (1 << 14)) >> 15;
      sample = (sample * envVal + (1 << 14)) >> 15;
      mix[i * 2] += (sample * v->volumeLeft) >> 12;
      mix[i * 2 + 1] += (sample * v->volumeRight) >> 12;
      send[i * 2] += (sample * v->effectLeft) >> 12;
      send[i * 2 + 1] += (sample * v->effectRight) >> 12;
    }
    if (tempPos >= 2) { v->hist[0] = temp[tempPos - 2]; v->hist[1] = temp[tempPos - 1]; }
    v->sampleFrac = frac - (uint32_t)(tempPos - 2) * SAS_PITCH_BASE;
    if (voice_ended(v)) { v->env.state = ST_OFF; v->env.height = 0; }
    if (v->env.state == ST_OFF) { v->playing = 0; v->on = 0; }
  }

  int16_t* outp = (int16_t*)gptr(m, outAddr);
  if (c->outputMode == 1) {
    /* RAW: four planes L, R, SendL, SendR */
    for (int i = 0; i < grain; i++) {
      outp[i] = (int16_t)clamp16(mix[i * 2]);
      outp[grain + i] = (int16_t)clamp16(mix[i * 2 + 1]);
      outp[grain * 2 + i] = (int16_t)clamp16(send[i * 2]);
      outp[grain * 3 + i] = (int16_t)clamp16(send[i * 2 + 1]);
    }
  } else {
    int wetL = c->revWetOn ? (c->revLeftVol << 3) : 0;
    int wetR = c->revWetOn ? (c->revRightVol << 3) : 0;
    const int16_t* inp = useIn ? (const int16_t*)gptr(m, inAddr) : NULL;
    /* in==out (WithMix): read all input first */
    int16_t* inCopy = NULL;
    if (inp) { inCopy = malloc((size_t)grain * 2 * 2); if (inCopy) memcpy(inCopy, inp, (size_t)grain * 4); inp = inCopy; }
    for (int i = 0; i < grain; i++) {
      int sl = 0, sr = 0;
      if (inp) { sl = (inp[i * 2] * inL) >> 12; sr = (inp[i * 2 + 1] * inR) >> 12; }
      if (c->revDryOn) { sl += mix[i * 2]; sr += mix[i * 2 + 1]; }
      if (c->revWetOn) {
        sl += (clamp16(send[i * 2]) * wetL) >> 15;
        sr += (clamp16(send[i * 2 + 1]) * wetR) >> 15;
      }
      outp[i * 2] = (int16_t)clamp16(sl);
      outp[i * 2 + 1] = (int16_t)clamp16(sr);
    }
    free(inCopy);
  }
  free(mix); free(send); free(temp);
}

/* ---------------- API ---------------- */
int sas_init(HostMachine* m, uint32_t core, int grain, int maxVoices, int outputMode, int sampleRate) {
  SasCore* c = sas_find(m, core, 1);
  if (!c) return -1;
  if (grain < 0x40 || grain > 0x800 || (grain & 0x1F)) grain = 256;
  c->grain = grain;
  c->maxVoices = SAS_VOICES_MAX;
  c->outputMode = outputMode ? 1 : 0;
  c->sampleRate = sampleRate ? sampleRate : 44100;
  for (int i = 0; i < SAS_VOICES_MAX; i++) { c->voices[i].playing = 0; c->voices[i].loop = 0; }
  machine_log(m, "[sas] Init core=%08x grain=%d mode=%d sr=%d\n", core, grain, c->outputMode, c->sampleRate);
  return 0;
}
int sas_set_grain(HostMachine* m, uint32_t core, int grain) {
  SasCore* c = sas_find(m, core, 1); if (!c) return -1;
  if (grain >= 0x40 && grain <= 0x800) c->grain = grain;
  return 0;
}
int sas_get_grain(HostMachine* m, uint32_t core) {
  SasCore* c = sas_find(m, core, 1); return c ? c->grain : 256;
}
int sas_set_output_mode(HostMachine* m, uint32_t core, int mode) {
  SasCore* c = sas_find(m, core, 1); if (!c) return -1;
  c->outputMode = mode ? 1 : 0; return 0;
}
int sas_get_output_mode(HostMachine* m, uint32_t core) {
  SasCore* c = sas_find(m, core, 1); return c ? c->outputMode : 0;
}
static SasVoice* sas_voice(HostMachine* m, uint32_t core, int vn) {
  SasCore* c = sas_find(m, core, 1);
  if (!c || vn < 0 || vn >= SAS_VOICES_MAX) return NULL;
  return &c->voices[vn];
}
int sas_set_voice(HostMachine* m, uint32_t core, int vn, uint32_t vagAddr, int size, int loop) {
  SasVoice* v = sas_voice(m, core, vn);
  if (!v) return -1;
  if (size < 0) size = 0;
  int reset = !(v->type == VT_VAG && v->vagAddr == vagAddr && v->vagSize == (uint32_t)size && v->loop == !!loop);
  v->type = VT_VAG;
  v->vagAddr = vagAddr; v->vagSize = (uint32_t)size; v->loop = loop != 0;
  if (v->on) v->playing = 1;
  if (reset) vag_start(v, vagAddr, size, loop != 0);
  return 0;
}
int sas_set_voice_pcm(HostMachine* m, uint32_t core, int vn, uint32_t pcmAddr, int size, int loopPos) {
  SasVoice* v = sas_voice(m, core, vn);
  if (!v) return -1;
  v->type = VT_PCM; v->pcmAddr = pcmAddr; v->pcmSize = size; v->pcmIndex = 0;
  v->pcmLoopPos = loopPos >= 0 ? loopPos : 0;
  v->loop = loopPos >= 0;
  v->playing = 1;
  return 0;
}
int sas_set_pitch(HostMachine* m, uint32_t core, int vn, int pitch) {
  SasVoice* v = sas_voice(m, core, vn); if (!v) return -1;
  v->pitch = pitch; return 0;
}
int sas_set_volume(HostMachine* m, uint32_t core, int vn, int l, int r, int el, int er) {
  SasVoice* v = sas_voice(m, core, vn); if (!v) return -1;
  v->volumeLeft = l; v->volumeRight = r; v->effectLeft = el; v->effectRight = er;
  return 0;
}
int sas_set_adsr(HostMachine* m, uint32_t core, int vn, int flag, int a, int d, int s, int r) {
  SasVoice* v = sas_voice(m, core, vn); if (!v) return -1;
  if (flag & 1) v->env.attackRate = a;
  if (flag & 2) v->env.decayRate = d;
  if (flag & 4) v->env.sustainRate = s;
  if (flag & 8) v->env.releaseRate = r;
  return 0;
}
int sas_set_adsr_mode(HostMachine* m, uint32_t core, int vn, int flag, int a, int d, int s, int r) {
  SasVoice* v = sas_voice(m, core, vn); if (!v) return -1;
  if (flag & 1) v->env.attackType = a & ~0x80000000;
  if (flag & 2) v->env.decayType = d & ~0x80000000;
  if (flag & 4) v->env.sustainType = s & ~0x80000000;
  if (flag & 8) v->env.releaseType = r & ~0x80000000;
  return 0;
}
int sas_set_simple_adsr(HostMachine* m, uint32_t core, int vn, uint32_t e1, uint32_t e2) {
  SasVoice* v = sas_voice(m, core, vn); if (!v) return -1;
  SasEnv* e = &v->env;
  e->attackRate = simple_rate((int)(e1 >> 8));
  e->attackType = (e1 & 0x8000) ? CM_LINEAR_BENT : CM_LINEAR_INC;
  { int n = (int)((e1 >> 4) & 0xF); e->decayRate = n ? (int)(0x80000000u >> n) : 0x7FFFFFFF; }
  e->decayType = CM_EXP_DEC;
  e->sustainType = (int)((e2 >> 14) & 3);
  e->sustainRate = (e->sustainType == CM_EXP_DEC) ? exponent_rate((int)(e2 >> 6)) : simple_rate((int)(e2 >> 6));
  e->releaseType = (e2 & 0x20) ? CM_EXP_DEC : CM_LINEAR_DEC;
  { int n = (int)(e2 & 0x1F);
    if (n == 31) e->releaseRate = 0;
    else if (e->releaseType == CM_LINEAR_DEC) e->releaseRate = (n == 30) ? 0x40000000 : (n == 29) ? 1 : (int)(0x10000000u >> n);
    else e->releaseRate = n ? (int)(0x80000000u >> n) : 0x7FFFFFFF; }
  e->sustainLevel = (int)(((e1 & 0xF) + 1) << 26);
  return 0;
}
int sas_set_sl(HostMachine* m, uint32_t core, int vn, int level) {
  SasVoice* v = sas_voice(m, core, vn); if (!v) return -1;
  v->env.sustainLevel = level; return 0;
}
int sas_get_envelope_height(HostMachine* m, uint32_t core, int vn) {
  SasVoice* v = sas_voice(m, core, vn); if (!v) return 0;
  return env_height(&v->env);
}
int sas_key_on(HostMachine* m, uint32_t core, int vn) {
  SasVoice* v = sas_voice(m, core, vn); if (!v) return -1;
  if (v->paused || v->on) return 0x80620001;
  env_set_state(&v->env, ST_KEYON);
  if (v->type == VT_VAG && v->vagAddr) vag_start(v, v->vagAddr, (int)v->vagSize, v->loop);
  v->playing = 1; v->on = 1; v->paused = 0; v->sampleFrac = 0;
  v->hist[0] = v->hist[1] = 0;
  return 0;
}
int sas_key_off(HostMachine* m, uint32_t core, int vn) {
  SasVoice* v = sas_voice(m, core, vn); if (!v) return -1;
  if (v->paused || !v->on) return 0;
  v->on = 0;
  env_set_state(&v->env, ST_RELEASE);
  return 0;
}
int sas_set_pause(HostMachine* m, uint32_t core, uint32_t voicebit, int pause) {
  SasCore* c = sas_find(m, core, 1); if (!c) return -1;
  for (int i = 0; i < SAS_VOICES_MAX && voicebit; i++, voicebit >>= 1)
    if (voicebit & 1) c->voices[i].paused = pause != 0;
  return 0;
}
uint32_t sas_get_pause_flag(HostMachine* m, uint32_t core) {
  SasCore* c = sas_find(m, core, 1); if (!c) return 0;
  uint32_t f = 0;
  for (int i = 0; i < SAS_VOICES_MAX; i++) if (c->voices[i].paused) f |= (1u << i);
  return f;
}
uint32_t sas_get_end_flag(HostMachine* m, uint32_t core) {
  SasCore* c = sas_find(m, core, 1); if (!c) return 0xFFFFFFFFu;
  uint32_t f = 0;
  for (int i = 0; i < SAS_VOICES_MAX; i++) if (!c->voices[i].playing) f |= (1u << i);
  return f;
}
int sas_set_noise(HostMachine* m, uint32_t core, int vn, int freq) {
  SasVoice* v = sas_voice(m, core, vn); if (!v) return -1;
  v->type = VT_NOISE; v->noiseFreq = freq;
  return 0;
}
int sas_rev_type(HostMachine* m, uint32_t core, int type) {
  SasCore* c = sas_find(m, core, 1); if (!c) return -1;
  c->revType = type; return 0;
}
int sas_rev_param(HostMachine* m, uint32_t core, int delay, int feedback) {
  SasCore* c = sas_find(m, core, 1); if (!c) return -1;
  c->revDelay = delay; c->revFeedback = feedback; return 0;
}
int sas_rev_evol(HostMachine* m, uint32_t core, int lv, int rv) {
  SasCore* c = sas_find(m, core, 1); if (!c) return -1;
  c->revLeftVol = lv; c->revRightVol = rv; return 0;
}
int sas_rev_von(HostMachine* m, uint32_t core, int dry, int wet) {
  SasCore* c = sas_find(m, core, 1); if (!c) return -1;
  c->revDryOn = dry != 0; c->revWetOn = wet != 0; return 0;
}
void sas_core(HostMachine* m, uint32_t core, uint32_t outAddr) {
  SasCore* c = sas_find(m, core, 1); if (!c) return;
  mix_core(m, c, outAddr, 0, 0, 0, 0);
}
void sas_core_with_mix(HostMachine* m, uint32_t core, uint32_t inoutAddr, int leftVol, int rightVol) {
  SasCore* c = sas_find(m, core, 1); if (!c) return;
  mix_core(m, c, inoutAddr, inoutAddr, leftVol, rightVol, 1);
}
