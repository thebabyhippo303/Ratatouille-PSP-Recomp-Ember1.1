/* sceMpeg / scePsmf movie playback. See mpeg.h. GPL-3.0-or-later. */
#include "mpeg.h"
#include "atrac.h"
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <stdlib.h>
#include <string.h>

#define PKT 2048u
#define VQ_N 512u
#define AQ_N 1024u
#define ISSUED 16u

typedef struct Au { uint32_t pts, dts, pkt, size, seq; uint8_t* data; } Au;
typedef struct Player {
  int used; uint32_t handle, data, ring, fw;
  uint32_t vsid, asid;
  /* video demux */
  uint8_t* cur; uint32_t cur_len, cur_cap, cur_pts, cur_dts, cur_pkt; int cur_valid;
  uint32_t window; int pes_valid; uint32_t pes_pts, pes_dts; int vhave;
  Au vq[VQ_N]; uint32_t vh, vt;
  Au vissued[ISSUED];
  /* audio demux */
  uint8_t* apend; uint32_t apend_len, apend_cap, frame_bytes, a_emitted, a_pkt; int a_have_pts; uint32_t a_pts0;
  Au aq[AQ_N]; uint32_t ah, at;
  Au aissued[ISSUED];
  uint32_t seq;
  /* decoders */
  AVCodecContext* vdec; AVFrame* vframe; AVPacket* vpkt;
  AtracDecoder* adec; uint32_t adec_cfg;
  uint32_t pixel_mode, vframes; int eof, have_pic;
  uint32_t lastput;
} Player;
static Player P[4];

static int gok(uint32_t a) { a &= 0x3fffffffu; return a >= 0x08000000u && a < 0x0A000000u - 16u; }
static uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint16_t be16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }

static Player* by_handle_ptr(HostMachine* m, uint32_t hp) {
  uint32_t h = hp ? rd32(m, hp) : 0;
  for (int i = 0; i < 4; i++) if (P[i].used && P[i].handle == h) return &P[i];
  return NULL;
}

/* ---------------- queries ---------------- */
uint32_t mpeg_query_mem_size(void) { return 0x10000u; }
uint32_t mpeg_ring_query_mem_size(uint32_t packets) { return packets * (104u + PKT); }
uint32_t mpeg_query_stream_offset(HostMachine* m, uint32_t mpeg, uint32_t buffer, uint32_t out) {
  (void)mpeg;
  const uint8_t* b = gptr(m, buffer);
  if (memcmp(b, "PSMF", 4)) { wr32(m, out, 0); return MPEG_ERR_INVALID; }
  wr32(m, out, be32(b + 8)); return 0;
}
uint32_t mpeg_query_stream_size(HostMachine* m, uint32_t buffer, uint32_t out) {
  const uint8_t* b = gptr(m, buffer);
  if (memcmp(b, "PSMF", 4)) { wr32(m, out, 0); return MPEG_ERR_INVALID; }
  uint32_t sz = be32(b + 12);
  if (sz & 0x7ff) { wr32(m, out, 0); return MPEG_ERR_INVALID; }
  wr32(m, out, sz); return 0;
}

/* ---------------- ring buffer ----------------
 * struct { packets, packetsRead, packetsWritten, packetsFree, packetSize, data, callback, callbackData, dataUpperBound, semaphore, mpeg } */
enum { R_PACKETS = 0, R_READ = 4, R_WRITTEN = 8, R_FREE = 12, R_PSIZE = 16, R_DATA = 20, R_CB = 24, R_CBARG = 28, R_UPPER = 32, R_SEMA = 36, R_MPEG = 40 };
uint32_t mpeg_ring_construct(HostMachine* m, uint32_t ring, uint32_t packets, uint32_t data, uint32_t size, uint32_t cb, uint32_t cbarg) {
  if (!ring || size < packets * PKT) return MPEG_ERR_INVALID;
  uint32_t v[11] = { packets, 0, 0, packets, PKT, data, cb, cbarg, data + packets * PKT, 0, 0 };
  for (int i = 0; i < 11; i++) wr32(m, ring + 4u * (uint32_t)i, v[i]);
  return 0;
}
uint32_t mpeg_ring_available(HostMachine* m, uint32_t ring) { return ring ? rd32(m, ring + R_FREE) : 0; }

/* ---------------- demux ---------------- */
static void au_push_v(Player* p, uint32_t pts, uint32_t dts, uint32_t pkt, const uint8_t* d, uint32_t n) {
  if (p->vt - p->vh >= VQ_N) { /* queue full: drop the oldest, the game is not consuming */
    free(p->vq[p->vh % VQ_N].data); p->vh++; }
  Au* a = &p->vq[p->vt % VQ_N]; a->pts = pts; a->dts = dts; a->pkt = pkt; a->size = n; a->data = malloc(n ? n : 1);
  if (a->data) memcpy(a->data, d, n); p->vt++;
}
static void au_push_a(Player* p, uint32_t pts, uint32_t pkt, const uint8_t* d, uint32_t n) {
  if (p->at - p->ah >= AQ_N) { free(p->aq[p->ah % AQ_N].data); p->ah++; }
  Au* a = &p->aq[p->at % AQ_N]; a->pts = pts; a->dts = pts; a->pkt = pkt; a->size = n; a->data = malloc(n);
  if (a->data) memcpy(a->data, d, n); p->at++;
}
static uint32_t pes_ts(const uint8_t* p) {
  uint64_t v = ((uint64_t)(p[0] >> 1) & 7u) << 30 | (uint64_t)p[1] << 22 | (uint64_t)(p[2] >> 1) << 15 | (uint64_t)p[3] << 7 | (uint64_t)(p[4] >> 1);
  return (uint32_t)v;
}
static void cur_append(Player* p, const uint8_t* s, uint32_t n) {
  if (p->cur_len + n > p->cur_cap) { uint32_t nc = p->cur_cap ? p->cur_cap : 1u << 16; while (nc < p->cur_len + n) nc *= 2; p->cur = realloc(p->cur, nc); p->cur_cap = nc; }
  memcpy(p->cur + p->cur_len, s, n); p->cur_len += n;
}
static void video_bytes(Player* p, const uint8_t* s, uint32_t n, uint32_t pkt) {
  for (uint32_t i = 0; i < n; i++) {
    cur_append(p, s + i, 1);
    p->window = p->window << 8 | s[i];
    if ((p->window & 0xFFFFFF1Fu) != 0x00000109u || p->cur_len < 4) continue;
    /* an access unit delimiter 00 00 01 09 ends the AU being collected and starts the next one */
    uint32_t pts, dts;
    if (p->pes_valid) { pts = p->pes_pts; dts = p->pes_dts; p->pes_valid = 0; }
    else if (p->vhave) { pts = p->cur_pts + 3003u; dts = p->cur_dts + 3003u; }
    else pts = dts = 0;
    if (p->cur_valid && p->cur_len > 4) au_push_v(p, p->cur_pts, p->cur_dts, p->cur_pkt, p->cur, p->cur_len - 4);
    uint8_t tail[4]; memcpy(tail, p->cur + p->cur_len - 4, 4); p->cur_len = 0; cur_append(p, tail, 4);
    p->cur_valid = 1; p->vhave = 1; p->cur_pts = pts; p->cur_dts = dts; p->cur_pkt = pkt;
  }
}
static void audio_bytes(Player* p, const uint8_t* s, uint32_t n, uint32_t pkt) {
  if (p->apend_len + n > p->apend_cap) { uint32_t nc = p->apend_cap ? p->apend_cap : 1u << 14; while (nc < p->apend_len + n) nc *= 2; p->apend = realloc(p->apend, nc); p->apend_cap = nc; }
  memcpy(p->apend + p->apend_len, s, n); p->apend_len += n;
  if (!p->frame_bytes) {
    uint32_t k = 0; while (k + 4 <= p->apend_len && !(p->apend[k] == 0x0F && p->apend[k + 1] == 0xD0)) k++;
    if (k + 4 > p->apend_len) { if (k) { memmove(p->apend, p->apend + k, p->apend_len - k); p->apend_len -= k; } return; }
    if (k) { memmove(p->apend, p->apend + k, p->apend_len - k); p->apend_len -= k; }
    p->frame_bytes = (((uint32_t)p->apend[2] & 3u) << 8 | p->apend[3]) * 8u + 8u + 8u;
  }
  while (p->frame_bytes && p->apend_len >= p->frame_bytes) {
    uint32_t apts = p->a_pts0 + (uint32_t)(((uint64_t)p->a_emitted * 2048u * 90000u) / 44100u);
    au_push_a(p, apts, p->a_pkt, p->apend, p->frame_bytes); p->a_emitted++;
    p->apend_len -= p->frame_bytes; memmove(p->apend, p->apend + p->frame_bytes, p->apend_len);
  }
  p->a_pkt = pkt;
}
static void demux_packet(Player* p, const uint8_t* b, uint32_t pk) {
  uint32_t i = 0;
  while (i + 6 <= PKT) {
    if (b[i] || b[i + 1] || b[i + 2] != 1) break;
    uint32_t sid = b[i + 3];
    if (sid == 0xBA) { if (i + 14 > PKT) break; i += 14 + (b[i + 13] & 7u); continue; }
    if (sid == 0xB9) break;
    uint32_t len = (uint32_t)b[i + 4] << 8 | b[i + 5], body = i + 6, end = body + len;
    if (end > PKT) end = PKT;
    if ((sid == 0xE0 || sid == 0xBD) && body + 3 <= end) {
      uint32_t flags = b[body + 1], hl = b[body + 2], pay = body + 3 + hl;
      int has_pts = (flags & 0x80) && body + 8 <= end;
      uint32_t pts = has_pts ? pes_ts(b + body + 3) : 0, dts = ((flags & 0xC0) == 0xC0 && body + 13 <= end) ? pes_ts(b + body + 8) : pts;
      if (pay > end) pay = end;
      if (sid == 0xE0) {
        if (p->vsid) {
          if (has_pts) { p->pes_valid = 1; p->pes_pts = pts; p->pes_dts = dts; }
          if (pay < end) video_bytes(p, b + pay, end - pay, pk);
        }
      } else if (p->asid) {
        if (pay + 4 > end) { i = end; continue; }
        pay += 4;
        if (has_pts && !p->a_have_pts) { p->a_pts0 = pts; p->a_have_pts = 1; }
        if (end > pay) audio_bytes(p, b + pay, end - pay, pk);
      }
    }
    i = end;
  }
}
/* the ring packets still needed: everything from the oldest unconsumed access unit */
static void release(HostMachine* m, Player* p) {
  uint32_t r = p->ring; if (!r) return;
  uint32_t written = rd32(m, r + R_WRITTEN), keep = written;
  if (p->vsid) {
    if (p->vh != p->vt) { uint32_t k = p->vq[p->vh % VQ_N].pkt; if (k < keep) keep = k; }
    else if (p->cur_valid && p->cur_pkt < keep) keep = p->cur_pkt;
  }
  if (p->asid && p->ah != p->at) { uint32_t k = p->aq[p->ah % AQ_N].pkt; if (k < keep) keep = k; }
  uint32_t rd = rd32(m, r + R_READ); if (keep < rd) keep = rd;
  wr32(m, r + R_READ, keep);
  wr32(m, r + R_FREE, rd32(m, r + R_PACKETS) - (written - keep));
}

uint32_t mpeg_ring_put(HostMachine* m, NimbusPspCtx* c, uint32_t ring, uint32_t want, uint32_t avail) {
  Player* p = NULL;
  for (int i = 0; i < 4; i++) if (P[i].used && P[i].ring == ring) p = &P[i];
  if (!p) return MPEG_ERR_BAD_HANDLE;
  uint32_t n = rd32(m, ring + R_PACKETS), cb = rd32(m, ring + R_CB), cbarg = rd32(m, ring + R_CBARG), data = rd32(m, ring + R_DATA);
  if (want > avail) want = avail;
  uint32_t freep = rd32(m, ring + R_FREE); if (want > freep) want = freep;
  uint32_t done = 0;
  while (done < want && cb) {
    uint32_t written = rd32(m, ring + R_WRITTEN), wpos = written % n, chunk = want - done;
    if (chunk > n - wpos) chunk = n - wpos;
    hle_run_guest_nested(c, cb, NIMBUS_PSP_PC_CALLBACK_RETURN, data + wpos * PKT, chunk, cbarg, 0);
    int32_t got = (int32_t)c->r[2];
    if (got <= 0) { p->eof = 1; break; }
    if ((uint32_t)got > chunk) got = (int32_t)chunk;
    for (int32_t k = 0; k < got; k++) demux_packet(p, gptr(m, data + ((wpos + (uint32_t)k) % n) * PKT), written + (uint32_t)k);
    wr32(m, ring + R_WRITTEN, written + (uint32_t)got);
    done += (uint32_t)got;
    if ((uint32_t)got < chunk) { p->eof = 1; break; }
    release(m, p);
  }
  release(m, p);
  return done;
}

/* ---------------- player ---------------- */
static void drop_au(Au* a) { free(a->data); a->data = NULL; }
static void clear_queues(Player* p) {
  for (uint32_t i = p->vh; i != p->vt; i++) drop_au(&p->vq[i % VQ_N]);
  for (uint32_t i = p->ah; i != p->at; i++) drop_au(&p->aq[i % AQ_N]);
  p->vh = p->vt = p->ah = p->at = 0; p->cur_len = 0; p->cur_valid = 0; p->window = 0; p->pes_valid = 0; p->vhave = 0;
  p->apend_len = 0; p->frame_bytes = 0; p->a_emitted = 0; p->a_have_pts = 0; p->eof = 0;
}
uint32_t mpeg_create(HostMachine* m, uint32_t hp, uint32_t data, uint32_t size, uint32_t ring, uint32_t fw) {
  (void)size;
  Player* p = NULL;
  for (int i = 0; i < 4; i++) if (!P[i].used) { p = &P[i]; break; }
  if (!p) return 0x80610022u;
  memset(p, 0, sizeof *p);
  p->used = 1; p->data = data; p->ring = ring; p->fw = fw ? fw : 512; p->pixel_mode = 3; p->handle = data + 0x30;
  memcpy(gptr(m, data + 0x30), "LIBMPEG\0001\0\0\0", 12);
  wr32(m, hp, p->handle);
  if (ring) wr32(m, ring + R_MPEG, hp);
  machine_log(m, "[mpeg] create handle=%08x ring=%08x fw=%u\n", p->handle, ring, p->fw);
  return 0;
}
uint32_t mpeg_delete(HostMachine* m, uint32_t hp) {
  Player* p = by_handle_ptr(m, hp); if (!p) return MPEG_ERR_BAD_HANDLE;
  clear_queues(p);
  for (unsigned i = 0; i < ISSUED; i++) { drop_au(&p->vissued[i]); drop_au(&p->aissued[i]); }
  free(p->cur); free(p->apend);
  if (p->vdec) avcodec_free_context(&p->vdec);
  av_frame_free(&p->vframe); av_packet_free(&p->vpkt);
  atrac_decoder_free(p->adec);
  memset(p, 0, sizeof *p);
  return 0;
}
uint32_t mpeg_regist_stream(HostMachine* m, uint32_t hp, uint32_t type, uint32_t num) {
  Player* p = by_handle_ptr(m, hp); if (!p) return 0;
  uint32_t sid = 0x4e530000u | (type & 0xffu) << 8 | (num & 0xffu);
  if (type == 0) p->vsid = sid; else if (type == 1) p->asid = sid;
  else machine_log(m, "[mpeg] RegistStream unsupported type %u\n", type);
  return sid;
}
uint32_t mpeg_unregist_stream(HostMachine* m, uint32_t hp, uint32_t sid) {
  Player* p = by_handle_ptr(m, hp); if (!p) return MPEG_ERR_BAD_HANDLE;
  if (p->vsid == sid) p->vsid = 0; if (p->asid == sid) p->asid = 0;
  release(m, p);
  return 0;
}
uint32_t mpeg_flush_all(HostMachine* m, uint32_t hp) {
  Player* p = by_handle_ptr(m, hp); if (!p) return MPEG_ERR_BAD_HANDLE;
  clear_queues(p);
  if (p->vdec) avcodec_flush_buffers(p->vdec);
  if (p->ring) { wr32(m, p->ring + R_READ, 0); wr32(m, p->ring + R_WRITTEN, 0); wr32(m, p->ring + R_FREE, rd32(m, p->ring + R_PACKETS)); }
  return 0;
}
uint32_t mpeg_init_au(HostMachine* m, uint32_t hp, uint32_t esbuf, uint32_t au) {
  (void)hp;
  if (!au) return MPEG_ERR_INVALID;
  wr32(m, au, 0xFFFFFFFFu); wr32(m, au + 4, 0xFFFFFFFFu); wr32(m, au + 8, 0xFFFFFFFFu); wr32(m, au + 12, 0xFFFFFFFFu);
  wr32(m, au + 16, esbuf); wr32(m, au + 20, 0);
  return 0;
}
static void au_write(HostMachine* m, uint32_t au, const Au* a) {
  wr32(m, au, 0); wr32(m, au + 4, a->pts); wr32(m, au + 8, 0); wr32(m, au + 12, a->dts); wr32(m, au + 16, a->seq); wr32(m, au + 20, a->size);
}
uint32_t mpeg_get_avc_au(HostMachine* m, uint32_t hp, uint32_t sid, uint32_t au, uint32_t attr) {
  (void)sid;
  Player* p = by_handle_ptr(m, hp); if (!p) return MPEG_ERR_BAD_HANDLE;
  if (p->vh == p->vt && p->cur_valid && p->eof && p->cur_len > 4) {   /* stream ended: flush the last access unit */
    au_push_v(p, p->cur_pts, p->cur_dts, p->cur_pkt, p->cur, p->cur_len); p->cur_valid = 0; p->cur_len = 0;
  }
  if (p->vh == p->vt) { release(m, p); return MPEG_ERR_NO_DATA; }
  Au a = p->vq[p->vh % VQ_N]; p->vq[p->vh % VQ_N].data = NULL; p->vh++;
  a.seq = ++p->seq;
  Au* slot = &p->vissued[a.seq % ISSUED]; drop_au(slot); *slot = a;
  if (gok(au)) au_write(m, au, &a);
  release(m, p);
  if (gok(attr)) wr32(m, attr, 1);
  return 0;
}
uint32_t mpeg_get_atrac_au(HostMachine* m, uint32_t hp, uint32_t sid, uint32_t au, uint32_t attr) {
  (void)sid;
  Player* p = by_handle_ptr(m, hp); if (!p) return MPEG_ERR_BAD_HANDLE;
  if (p->ah == p->at) { release(m, p); return MPEG_ERR_NO_DATA; }
  Au a = p->aq[p->ah % AQ_N]; p->aq[p->ah % AQ_N].data = NULL; p->ah++;
  a.seq = ++p->seq;
  Au* slot = &p->aissued[a.seq % ISSUED]; drop_au(slot); *slot = a;
  if (gok(au)) au_write(m, au, &a);
  release(m, p);
  if (gok(attr)) wr32(m, attr, 0);
  return 0;
}

/* ---------------- video decode ---------------- */
static uint8_t clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v; }
static void convert(HostMachine* m, Player* p, const AVFrame* f, uint32_t dst, uint32_t fw) {
  int w = f->width < 480 ? f->width : 480, h = f->height < 272 ? f->height : 272;
  uint32_t bpp = p->pixel_mode == 3 ? 4 : 2;
  int full = f->format == AV_PIX_FMT_YUVJ420P || f->color_range == AVCOL_RANGE_JPEG;
  if (fw < (uint32_t)w) fw = (uint32_t)w;
  uint8_t* out = gptr(m, dst);
  for (int y = 0; y < h; y++) {
    const uint8_t* Y = f->data[0] + (size_t)y * f->linesize[0];
    const uint8_t* U = f->data[1] + (size_t)(y >> 1) * f->linesize[1];
    const uint8_t* V = f->data[2] + (size_t)(y >> 1) * f->linesize[2];
    for (int x = 0; x < w; x++) {
      int d = (int)U[x >> 1] - 128, e = (int)V[x >> 1] - 128, r, g, b;
      if (full) { int c = (int)Y[x] << 8; r = clamp8((c + 359 * e + 128) >> 8); g = clamp8((c - 88 * d - 183 * e + 128) >> 8); b = clamp8((c + 454 * d + 128) >> 8); }
      else { int c = ((int)Y[x] - 16) * 298; r = clamp8((c + 409 * e + 128) >> 8); g = clamp8((c - 100 * d - 208 * e + 128) >> 8); b = clamp8((c + 516 * d + 128) >> 8); }
      uint8_t* o = out + ((size_t)y * fw + (size_t)x) * bpp;
      if (p->pixel_mode == 3) { o[0] = r; o[1] = g; o[2] = b; o[3] = 0xff; }
      else {
        uint16_t v;
        if (p->pixel_mode == 0) v = (uint16_t)((r >> 3) | (g >> 2) << 5 | (b >> 3) << 11);
        else if (p->pixel_mode == 1) v = (uint16_t)((r >> 3) | (g >> 3) << 5 | (b >> 3) << 10 | 0x8000);
        else v = (uint16_t)((r >> 4) | (g >> 4) << 4 | (b >> 4) << 8 | 0xf000);
        memcpy(o, &v, 2);
      }
    }
  }
}
uint32_t mpeg_avc_decode_mode(HostMachine* m, uint32_t hp, uint32_t mode) {
  Player* p = by_handle_ptr(m, hp); if (!p) return MPEG_ERR_BAD_HANDLE;
  { static int lg; if (lg++ < 8) machine_log(m, "[mpeg] AvcDecodeMode mode=%08x w0=%08x w1=%u\n", mode, mode ? rd32(m, mode) : 0, mode ? rd32(m, mode + 4) : 0); }
  if (!mode || rd32(m, mode) != 0xffffffffu || rd32(m, mode + 4) > 3) return MPEG_ERR_INVALID;
  p->pixel_mode = rd32(m, mode + 4);
  return 0;
}
uint32_t mpeg_avc_decode(HostMachine* m, uint32_t hp, uint32_t au, uint32_t fw, uint32_t bufp, uint32_t init) {
  Player* p = by_handle_ptr(m, hp); if (!p) return MPEG_ERR_BAD_HANDLE;
  if (!fw) fw = p->fw;
  uint32_t seq = gok(au) ? rd32(m, au + 16) : 0, buf = gok(bufp) ? rd32(m, bufp) : 0;
  Au* a = &p->vissued[seq % ISSUED];
  if (!p->vdec) {
    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    if (codec) p->vdec = avcodec_alloc_context3(codec);
    if (p->vdec) { p->vdec->thread_count = 1; p->vdec->flags |= AV_CODEC_FLAG_LOW_DELAY; p->vdec->flags2 |= AV_CODEC_FLAG2_SHOW_ALL;
      if (avcodec_open2(p->vdec, codec, NULL) < 0) avcodec_free_context(&p->vdec); }
    p->vframe = av_frame_alloc(); p->vpkt = av_packet_alloc();
    if (!p->vdec) machine_log(m, "[mpeg] no H.264 decoder\n");
  }
  int fed = 0;
  { static int lg; if (lg++ < 12) machine_log(m, "[mpeg] AvcDecode au=%08x seq=%u slot.seq=%u data=%p size=%u vdec=%p\n", au, seq, a->seq, (void*)a->data, a->size, (void*)p->vdec); }
  if (p->vdec && a->data && a->seq == seq) {
    if (av_new_packet(p->vpkt, (int)a->size) >= 0) {
      memcpy(p->vpkt->data, a->data, a->size);
      int sr = avcodec_send_packet(p->vdec, p->vpkt);
      if (sr >= 0) {
        av_frame_unref(p->vframe);
        int rr = avcodec_receive_frame(p->vdec, p->vframe);
        { static int lg2; if (lg2++ < 12) machine_log(m, "[mpeg] decode send=%d recv=%d fmt=%d %dx%d\n", sr, rr, p->vframe->format, p->vframe->width, p->vframe->height); }
        if (rr >= 0 && (p->vframe->format == AV_PIX_FMT_YUV420P || p->vframe->format == AV_PIX_FMT_YUVJ420P)) { fed = 1; p->have_pic = 1; }
      } else { static int lg3; if (lg3++ < 12) machine_log(m, "[mpeg] send_packet failed %d\n", sr); }
      av_packet_unref(p->vpkt);
    }
  }
  if (gok(buf) && (fed || !p->have_pic)) {
    uint32_t bpp = p->pixel_mode == 3 ? 4 : 2;
    if (fed) convert(m, p, p->vframe, buf, fw);
    else memset(gptr(m, buf), 0, (size_t)fw * 272 * bpp);
  }
  { const char* dd = getenv("RAT_MOVIEDUMP");
    if (dd && fed && (p->vframes % 60) == 0 && p->vframes < 600) {
      char path[512]; snprintf(path, sizeof path, "%s/movie_%04u.ppm", dd, p->vframes); FILE* f = fopen(path, "wb");
      if (f) { fprintf(f, "P6 %d %d 255\n", p->vframe->width, p->vframe->height);
        for (int y = 0; y < p->vframe->height; y++) for (int x = 0; x < p->vframe->width; x++) {
          int Y = p->vframe->data[0][y * p->vframe->linesize[0] + x], U = p->vframe->data[1][(y >> 1) * p->vframe->linesize[1] + (x >> 1)], V = p->vframe->data[2][(y >> 1) * p->vframe->linesize[2] + (x >> 1)];
          int c = (Y - 16) * 298, d = U - 128, e = V - 128; uint8_t rgb[3] = { clamp8((c + 409 * e + 128) >> 8), clamp8((c - 100 * d - 208 * e + 128) >> 8), clamp8((c + 516 * d + 128) >> 8) };
          fwrite(rgb, 1, 3, f); }
        fclose(f); }
      machine_log(m, "[mpeg] frame %u au=%08x size=%u fw=%u buf=%08x %dx%d\n", p->vframes, au, a->size, fw, buf, p->vframe->width, p->vframe->height);
    } }
  p->vframes++;
  if (gok(init)) wr32(m, init, 1);
  return 0;
}

/* ---------------- audio decode ---------------- */
uint32_t mpeg_atrac_es_size(HostMachine* m, uint32_t hp, uint32_t es, uint32_t out) {
  if (!by_handle_ptr(m, hp)) return MPEG_ERR_BAD_HANDLE;
  if (es) wr32(m, es, 2112); if (out) wr32(m, out, 8192);
  return 0;
}
uint32_t mpeg_atrac_decode(HostMachine* m, uint32_t hp, uint32_t au, uint32_t buf, uint32_t init) {
  Player* p = by_handle_ptr(m, hp); if (!p) return MPEG_ERR_BAD_HANDLE;
  static int16_t pcm[2 * 2048 * 2];
  memset(pcm, 0, 2 * 2048 * 2);
  uint32_t seq = gok(au) ? rd32(m, au + 16) : 0;
  Au* a = &p->aissued[seq % ISSUED];
  if (a->data && a->seq == seq && a->size > 8 && a->data[0] == 0x0F && a->data[1] == 0xD0) {
    uint32_t cfg = (uint32_t)a->data[2] << 8 | a->data[3];
    int ch = (int)((cfg >> 10) & 7u) + 1; if (ch > 2) ch = 2;
    if (!p->adec || p->adec_cfg != cfg) {
      atrac_decoder_free(p->adec);
      p->adec = atrac_decoder_create(0x1000, ch, 44100, (int)a->size - 8);
      p->adec_cfg = cfg;
      machine_log(m, "[mpeg] atrac3plus cfg=%04x ch=%d frame=%u %s\n", cfg, ch, a->size - 8, p->adec ? "ok" : "decoder FAILED");
    }
    if (p->adec) {
      int n = atrac_decoder_decode(p->adec, a->data + 8, (int)a->size - 8, pcm, 2, 2048);
      if (n < 0) memset(pcm, 0, sizeof pcm);
    }
  }
  (void)init;   /* an int flag, not a pointer */
  if (gok(buf)) memcpy(gptr(m, buf), pcm, 8192);
  return 0;
}

/* ---------------- scePsmf: header probe ---------------- */
typedef struct Psmf { uint32_t addr; int used; int n; uint8_t type[32], id[32]; uint32_t w, h, ach, arate; int sel_v, sel_a; } Psmf;
static Psmf PS[8];
static Psmf* psmf_find(uint32_t a) { for (int i = 0; i < 8; i++) if (PS[i].used && PS[i].addr == a) return &PS[i]; return NULL; }
uint32_t psmf_set(HostMachine* m, uint32_t psmf, uint32_t header) {
  const uint8_t* b = gptr(m, header);
  if (memcmp(b, "PSMF", 4)) return 0x80615001u;
  Psmf* s = psmf_find(psmf);
  if (!s) for (int i = 0; i < 8; i++) if (!PS[i].used) { s = &PS[i]; break; }
  if (!s) s = &PS[0];
  memset(s, 0, sizeof *s); s->used = 1; s->addr = psmf;
  int n = be16(b + 0x80); if (n > 32) n = 32; s->n = n;
  for (int i = 0; i < n; i++) {
    const uint8_t* e = b + 0x82 + 16 * i;
    s->type[i] = e[0]; s->id[i] = e[1];
    if (e[0] == 0xE0) { s->w = (uint32_t)e[12] * 16u; s->h = (uint32_t)e[13] * 16u; }
    else if (e[0] == 0xBD) { s->ach = e[14]; s->arate = 44100; }
  }
  s->sel_v = s->sel_a = -1;
  for (int i = 0; i < n; i++) { if (s->type[i] == 0xE0 && s->sel_v < 0) s->sel_v = i; if (s->type[i] == 0xBD && s->sel_a < 0) s->sel_a = i; }
  machine_log(m, "[psmf] set %08x streams=%d video=%ux%u audio ch=%u\n", psmf, n, s->w, s->h, s->ach);
  return 0;
}
uint32_t psmf_num_streams(HostMachine* m, uint32_t psmf) { (void)m; Psmf* s = psmf_find(psmf); return s ? (uint32_t)s->n : PSMF_ERR_INVALID_ID; }
uint32_t psmf_num_specific(HostMachine* m, uint32_t psmf, uint32_t type) {
  (void)m; Psmf* s = psmf_find(psmf); if (!s) return PSMF_ERR_INVALID_ID;
  uint32_t k = 0; for (int i = 0; i < s->n; i++) if ((type == 0 && s->type[i] == 0xE0) || (type == 1 && s->type[i] == 0xBD) || type == 15 && s->type[i] == 0xBD) k++;
  return k;
}
uint32_t psmf_specify(HostMachine* m, uint32_t psmf, uint32_t type, uint32_t ch) {
  (void)m; Psmf* s = psmf_find(psmf); if (!s) return PSMF_ERR_INVALID_ID;
  uint32_t k = 0;
  for (int i = 0; i < s->n; i++) if ((type == 0 && s->type[i] == 0xE0) || ((type == 1 || type == 15) && s->type[i] == 0xBD)) {
    if (k++ == ch) { if (type == 0) s->sel_v = i; else s->sel_a = i; return 0; }
  }
  return PSMF_ERR_INVALID_ID;
}
uint32_t psmf_video_info(HostMachine* m, uint32_t psmf, uint32_t out) {
  Psmf* s = psmf_find(psmf); if (!s) return PSMF_ERR_INVALID_ID;
  wr32(m, out, s->w); wr32(m, out + 4, s->h); return 0;
}
uint32_t psmf_audio_info(HostMachine* m, uint32_t psmf, uint32_t out) {
  Psmf* s = psmf_find(psmf); if (!s) return PSMF_ERR_INVALID_ID;
  wr32(m, out, s->ach ? s->ach : 2); wr32(m, out + 4, s->arate ? s->arate : 44100); return 0;
}
