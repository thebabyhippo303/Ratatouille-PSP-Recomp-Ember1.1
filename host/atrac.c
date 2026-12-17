/* ATRAC3plus decoding through the system libavcodec, loaded at runtime
 * with dlopen so the host still runs (silently for ATRAC streams) on
 * machines without it. Struct offsets below were measured against
 * FFmpeg 8.0 (libavcodec 62) headers on x86-64 and are guarded by a
 * runtime version check; other versions are refused gracefully.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <dlfcn.h>
#include "host.h"
#include "atrac.h"

#define AVCODEC_EXPECT_MAJOR 62
/* AVCodecContext offsets (libavcodec 62, x86-64) */
#define CTX_SAMPLE_RATE_OFF 344
#define CTX_CH_LAYOUT_OFF 352
#define CTX_BLOCK_ALIGN_OFF 380
/* AVFrame offsets (libavutil 60, x86-64) */
#define FRAME_DATA_OFF 0
#define FRAME_LINESIZE_OFF 64
#define FRAME_NB_SAMPLES_OFF 112
#define FRAME_FORMAT_OFF 116
#define AV_SAMPLE_FMT_S16 1
#define AV_SAMPLE_FMT_S16P 6
#define AV_SAMPLE_FMT_FLT 2
#define AV_SAMPLE_FMT_FLTP 8

typedef void* (*fn_codec_find_by_name)(const char*);
typedef void* (*fn_ctx_alloc)(const void*);
typedef int (*fn_ctx_open)(void*, const void*, void*);
typedef void (*fn_ctx_free)(void**);
typedef void* (*fn_packet_alloc)(void);
typedef void (*fn_packet_free)(void**);
typedef int (*fn_packet_from_data)(void*, uint8_t*, int);
typedef void (*fn_packet_unref)(void*);
typedef void* (*fn_frame_alloc)(void);
typedef void (*fn_frame_free)(void**);
typedef int (*fn_send_packet)(void*, const void*);
typedef int (*fn_receive_frame)(void*, void*);
typedef void (*fn_flush)(void*);
typedef unsigned (*fn_version)(void);
typedef void (*fn_layout_default)(void*, int);

typedef struct AtracLib {
  int tried, ok;
  void* handle;
  fn_codec_find_by_name find_by_name;
  fn_ctx_alloc ctx_alloc;
  fn_ctx_open ctx_open;
  fn_ctx_free ctx_free;
  fn_packet_alloc packet_alloc;
  fn_packet_free packet_free;
  fn_packet_from_data packet_from_data;
  fn_packet_unref packet_unref;
  fn_frame_alloc frame_alloc;
  fn_frame_free frame_free;
  fn_send_packet send_packet;
  fn_receive_frame receive_frame;
  fn_flush flush_buffers;
  fn_version version;
  fn_layout_default layout_default;
} AtracLib;

static AtracLib g_lib;

static void* sym_or_null(void* h, const char* name) { return dlsym(h, name); }

static int atrac_lib_load(HostMachine* m) {
  if (g_lib.tried) return g_lib.ok;
  g_lib.tried = 1;
  const char* names[] = { "libavcodec.so.62", "libavcodec.so", NULL };
  void* h = NULL;
  for (int i = 0; names[i]; i++) {
    h = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
    if (h) break;
  }
  if (!h) {
    void* hu = dlopen("libavutil.so.60", RTLD_NOW | RTLD_LOCAL);
    if (hu) dlopen("libavcodec.so.62", RTLD_NOW | RTLD_LOCAL | RTLD_GLOBAL);
    /* fall through: syms resolved below from global scope if loaded */
    h = RTLD_DEFAULT;
    if (!dlsym(h, "avcodec_find_decoder_by_name")) return 0;
  }
  g_lib.handle = h;
  g_lib.find_by_name = (fn_codec_find_by_name)sym_or_null(h, "avcodec_find_decoder_by_name");
  g_lib.ctx_alloc = (fn_ctx_alloc)sym_or_null(h, "avcodec_alloc_context3");
  g_lib.ctx_open = (fn_ctx_open)sym_or_null(h, "avcodec_open2");
  g_lib.ctx_free = (fn_ctx_free)sym_or_null(h, "avcodec_free_context");
  g_lib.packet_alloc = (fn_packet_alloc)sym_or_null(h, "av_packet_alloc");
  g_lib.packet_free = (fn_packet_free)sym_or_null(h, "av_packet_free");
  g_lib.packet_from_data = (fn_packet_from_data)sym_or_null(h, "av_packet_from_data");
  g_lib.packet_unref = (fn_packet_unref)sym_or_null(h, "av_packet_unref");
  g_lib.frame_alloc = (fn_frame_alloc)sym_or_null(h, "av_frame_alloc");
  if (!g_lib.frame_alloc) g_lib.frame_alloc = (fn_frame_alloc)sym_or_null(RTLD_DEFAULT, "av_frame_alloc");
  g_lib.frame_free = (fn_frame_free)sym_or_null(h, "av_frame_free");
  if (!g_lib.frame_free) g_lib.frame_free = (fn_frame_free)sym_or_null(RTLD_DEFAULT, "av_frame_free");
  g_lib.send_packet = (fn_send_packet)sym_or_null(h, "avcodec_send_packet");
  g_lib.receive_frame = (fn_receive_frame)sym_or_null(h, "avcodec_receive_frame");
  g_lib.flush_buffers = (fn_flush)sym_or_null(h, "avcodec_flush_buffers");
  g_lib.version = (fn_version)sym_or_null(h, "avcodec_version");
  if (!g_lib.find_by_name || !g_lib.ctx_alloc || !g_lib.ctx_open || !g_lib.ctx_free ||
      !g_lib.packet_alloc || !g_lib.packet_free || !g_lib.packet_from_data || !g_lib.packet_unref ||
      !g_lib.frame_alloc || !g_lib.frame_free || !g_lib.send_packet || !g_lib.receive_frame || !g_lib.version) {
    if (m) machine_log(m, "[atrac] libavcodec symbols incomplete; ATRAC decode disabled\n");
    return 0;
  }
  unsigned ver = g_lib.version();
  int major = (int)(ver >> 16) & 0xFF;
  if (major != AVCODEC_EXPECT_MAJOR) {
    if (m) machine_log(m, "[atrac] libavcodec major %d != %d; ATRAC decode disabled\n", major, AVCODEC_EXPECT_MAJOR);
    return 0;
  }
  /* channel layout helper lives in libavutil */
  void* hu = dlopen("libavutil.so.60", RTLD_NOW | RTLD_LOCAL);
  if (hu) g_lib.layout_default = (fn_layout_default)sym_or_null(hu, "av_channel_layout_default");
  if (!g_lib.layout_default) g_lib.layout_default = (fn_layout_default)sym_or_null(RTLD_DEFAULT, "av_channel_layout_default");
  g_lib.ok = 1;
  if (m) machine_log(m, "[atrac] libavcodec %u decoded available (ATRAC3plus via dlopen)\n", ver);
  return 1;
}

struct AtracDecoder {
  void* ctx;
  void* packet;
  void* frame;
  int channels;
};

int atrac_decoder_available(void) {
  return atrac_lib_load(NULL);
}

AtracDecoder* atrac_decoder_create(int kind, int channels, int sampleRate, int blockAlign) {
  if (!atrac_lib_load(NULL)) return NULL;
  /* FFmpeg's atrac3plus decoder also handles plain ATRAC3 streams and
   * needs no extradata, unlike the atrac3 decoder; prefer it. */
  const void* codec = g_lib.find_by_name("atrac3plus");
  if (!codec) codec = g_lib.find_by_name("atrac3");
  if (!codec) return NULL;
  AtracDecoder* d = calloc(1, sizeof *d);
  if (!d) return NULL;
  d->channels = channels;
  d->ctx = g_lib.ctx_alloc(codec);
  d->packet = g_lib.packet_alloc();
  d->frame = g_lib.frame_alloc();
  if (!d->ctx || !d->packet || !d->frame) { atrac_decoder_free(d); return NULL; }
  uint8_t* c = (uint8_t*)d->ctx;
  *(int*)(c + CTX_SAMPLE_RATE_OFF) = sampleRate > 0 ? sampleRate : 44100;
  if (g_lib.layout_default) {
    g_lib.layout_default(c + CTX_CH_LAYOUT_OFF, channels);
  } else {
    /* AVChannelLayout { uint64 order; int nb_channels; uint64 mask; } */
    memset(c + CTX_CH_LAYOUT_OFF, 0, 24);
    *(uint64_t*)(c + CTX_CH_LAYOUT_OFF) = 1; /* AV_CHANNEL_ORDER_NATIVE */
    *(int*)(c + CTX_CH_LAYOUT_OFF + 8) = channels;
    *(uint64_t*)(c + CTX_CH_LAYOUT_OFF + 16) = channels == 2 ? 0x3 : 0x1;
  }
  if (blockAlign > 0) *(int*)((uint8_t*)d->ctx + CTX_BLOCK_ALIGN_OFF) = blockAlign;
  if (g_lib.ctx_open(d->ctx, codec, NULL) < 0) { atrac_decoder_free(d); return NULL; }
  return d;
}

void atrac_decoder_free(AtracDecoder* d) {
  if (!d) return;
  if (g_lib.tried && g_lib.ok) {
    if (d->packet) g_lib.packet_free(&d->packet);
    if (d->frame) g_lib.frame_free(&d->frame);
    if (d->ctx) g_lib.ctx_free(&d->ctx);
  }
  free(d);
}

void atrac_decoder_flush(AtracDecoder* d) {
  if (d && d->ctx && g_lib.flush_buffers) g_lib.flush_buffers(d->ctx);
}

void atrac_decoder_set_block_align(AtracDecoder* d, int bytes) {
  if (d && d->ctx) *(int*)((uint8_t*)d->ctx + CTX_BLOCK_ALIGN_OFF) = bytes;
}

int atrac_decoder_decode(AtracDecoder* d, const uint8_t* packet, int packetSize,
                         int16_t* out, int outChannels, int outCapFrames) {
  if (!d || !packet || packetSize <= 0) return -1;
  uint8_t* pktCopy = malloc((size_t)packetSize);
  if (!pktCopy) return -1;
  memcpy(pktCopy, packet, (size_t)packetSize);
  g_lib.packet_unref(d->packet);
  if (g_lib.packet_from_data(d->packet, pktCopy, packetSize) < 0) { free(pktCopy); return -1; }
  /* av_packet_from_data takes ownership of the buffer on success */
  int sr = g_lib.send_packet(d->ctx, d->packet);
  if (sr < 0 && sr != -11 /* EAGAIN */) {
    /* try to drain one frame then resend once */
    int rr = g_lib.receive_frame(d->ctx, d->frame);
    if (rr == 0) { (void)rr; }
    sr = g_lib.send_packet(d->ctx, d->packet);
    if (sr < 0 && sr != -11) return -1;
  }
  int rr = g_lib.receive_frame(d->ctx, d->frame);
  if (rr < 0) return 0; /* priming / need more input */
  uint8_t* f = (uint8_t*)d->frame;
  uint8_t** data = (uint8_t**)f; /* AVFrame.data[8] is at offset 0 */
  int* linesize = (int*)(f + FRAME_LINESIZE_OFF);
  int nb = *(int*)(f + FRAME_NB_SAMPLES_OFF);
  int fmt = *(int*)(f + FRAME_FORMAT_OFF);
  if (nb <= 0) return 0;
  if (nb > outCapFrames) nb = outCapFrames;
  int chans = d->channels > 0 ? d->channels : outChannels;
  if (fmt == AV_SAMPLE_FMT_S16P) {
    for (int i = 0; i < nb; i++) {
      for (int cch = 0; cch < outChannels; cch++) {
        int srcCh = cch < chans ? cch : 0;
        const int16_t* plane = (const int16_t*)data[srcCh];
        out[i * outChannels + cch] = plane ? plane[i] : 0;
        (void)linesize;
      }
    }
  } else if (fmt == AV_SAMPLE_FMT_FLTP) {
    for (int i = 0; i < nb; i++) {
      for (int cch = 0; cch < outChannels; cch++) {
        int srcCh = cch < chans ? cch : 0;
        const float* plane = (const float*)data[srcCh];
        float v = plane ? plane[i] : 0.0f;
        int s = (int)(v * 32768.0f);
        if (s > 32767) s = 32767; if (s < -32768) s = -32768;
        out[i * outChannels + cch] = (int16_t)s;
      }
    }
  } else {
    /* packed s16 (or unknown: treat as packed s16) */
    const int16_t* packed = (const int16_t*)data[0];
    if (!packed) return -1;
    if (chans == outChannels) {
      memcpy(out, packed, (size_t)nb * (size_t)outChannels * sizeof(int16_t));
    } else if (chans == 1 && outChannels == 2) {
      for (int i = 0; i < nb; i++) { out[i * 2] = out[i * 2 + 1] = packed[i]; }
    } else if (chans == 2 && outChannels == 1) {
      for (int i = 0; i < nb; i++) out[i] = packed[i * 2];
    } else {
      memcpy(out, packed, (size_t)nb * sizeof(int16_t));
    }
  }
  return nb;
}
