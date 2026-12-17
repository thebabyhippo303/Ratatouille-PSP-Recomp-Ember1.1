// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// PSP texture decoding (ADR-2). Layout facts are documented in NOTES-GE.md ("Texture formats"); the swizzle layout and the CLUT
// index rule are checked against PPSSPP-dumped textures by tests/ge_texcmp (see NOTES-GE.md for the evidence).
#include <stdlib.h>
#include <string.h>
#include "nimbus_ge_texdec.h"
#include "ge_xxh64.h"

unsigned nge_tex_bpp(unsigned psm) {
  switch (psm) { case 0: case 1: case 2: case 6: return 16; case 3: case 7: return 32; case 4: case 8: return 4; case 5: case 9: case 10: return 8; }
  return 0;
}
static int is_dxt(unsigned psm) { return psm >= 8 && psm <= 10; }
size_t nge_tex_row_bytes(unsigned psm, unsigned bufw) {
  if (is_dxt(psm)) return (size_t)((bufw + 3) / 4) * (psm == 8 ? 8u : 16u);
  return ((size_t)bufw * nge_tex_bpp(psm) + 7) / 8;
}
size_t nge_tex_level_bytes(unsigned psm, unsigned bufw, unsigned h, int swizzle) {
  if (psm > 10) return 0;
  size_t rb = nge_tex_row_bytes(psm, bufw);
  if (is_dxt(psm)) return rb * ((h + 3) / 4);
  if (swizzle) return ((rb + 15) & ~(size_t)15) * (((size_t)h + 7) & ~(size_t)7);
  return rb * h;
}
/* bytes a level really touches: like nge_tex_level_bytes, but a linear texture with bufw < w also reads the spill of its last row */
size_t nge_tex_level_bytes_w(unsigned psm, unsigned w, unsigned bufw, unsigned h, int swizzle) {
  if (psm > 10) return 0;
  if (bufw >= w || is_dxt(psm)) return nge_tex_level_bytes(psm, bufw < w && is_dxt(psm) ? w : bufw, h, swizzle);
  if (swizzle) {   /* swizzled, bufw < w (264 wide picture stored with a 272 stride in a 512 texture): block rows sit bufw/16 blocks apart, the last block of a longer row spills into the next block row */
    size_t bpr = (nge_tex_row_bytes(psm, bufw) + 15) >> 4, nb = (nge_tex_row_bytes(psm, w) + 15) >> 4, brows = ((size_t)h + 7) >> 3;
    return ((brows ? brows - 1 : 0) * bpr + nb) << 7;
  }
  return nge_tex_row_bytes(psm, bufw) * (h ? h - 1 : 0) + nge_tex_row_bytes(psm, w);
}
static inline size_t sw_off(size_t row_bytes, unsigned y, size_t xb) {
  size_t bpr = (row_bytes + 15) >> 4;
  return (((size_t)(y >> 3) * bpr + (xb >> 4)) << 7) + (size_t)(y & 7) * 16 + (xb & 15);
}
void nge_tex_swizzle(uint8_t* dst, const uint8_t* src, size_t rb, unsigned rows) {
  unsigned pr = (rows + 7) & ~7u; size_t pb = (rb + 15) & ~(size_t)15;
  memset(dst, 0, pb * pr);
  for (unsigned y = 0; y < rows; y++) for (size_t x = 0; x < rb; x++) dst[sw_off(rb, y, x)] = src[(size_t)y * rb + x];
}
void nge_tex_unswizzle(uint8_t* dst, const uint8_t* src, size_t rb, unsigned rows) {
  for (unsigned y = 0; y < rows; y++) for (size_t x = 0; x < rb; x++) dst[(size_t)y * rb + x] = src[sw_off(rb, y, x)];
}

static inline uint32_t ex5(uint32_t v) { return (v << 3) | (v >> 2); }
static inline uint32_t ex6(uint32_t v) { return (v << 2) | (v >> 4); }
uint32_t nge_tex_color(unsigned fmt, uint32_t v) {
  switch (fmt & 3) {
    case 0: return ex5(v & 31) | (ex6((v >> 5) & 63) << 8) | (ex5((v >> 11) & 31) << 16) | 0xFF000000u;
    case 1: return ex5(v & 31) | (ex5((v >> 5) & 31) << 8) | (ex5((v >> 10) & 31) << 16) | ((v & 0x8000u) ? 0xFF000000u : 0u);
    case 2: return ((v & 15) * 17u) | (((v >> 4) & 15) * 17u << 8) | (((v >> 8) & 15) * 17u << 16) | (((v >> 12) & 15) * 17u << 24);
    default: return v;
  }
}
uint32_t nge_color_to_abgr8888(unsigned fmt, uint32_t v) { return nge_tex_color(fmt, v); }

static uint32_t clut_lookup(const NgeTexDesc* d, const uint8_t* clut, size_t clut_bytes, uint32_t idx) {
  uint32_t i = ((idx >> d->clut_shift) & d->clut_mask) | ((uint32_t)d->clut_start << 4);
  size_t esz = (d->clut_psm & 3) == 3 ? 4 : 2;
  if (i >= d->clut_entries || (size_t)(i + 1) * esz > clut_bytes) return 0;
  uint32_t v; if (esz == 4) memcpy(&v, clut + (size_t)i * 4, 4); else { uint16_t s; memcpy(&s, clut + (size_t)i * 2, 2); v = s; }
  return nge_tex_color(d->clut_psm, v);
}
/* DXT endpoints are ordinary R:G:B 5:6:5 (red in the high bits), unlike the PSP 5650 texture format. Returns ABGR8888 as nge_tex_color does. */
static uint32_t dxt_rgb565(uint16_t v) {
  uint32_t r = (v >> 11) & 31u, g = (v >> 5) & 63u, b = v & 31u;
  r = (r << 3) | (r >> 2); g = (g << 2) | (g >> 4); b = (b << 3) | (b >> 2);
  return r | (g << 8) | (b << 16) | 0xFF000000u;
}
static void dxt_color_block(const uint8_t* b, uint32_t out[16], int allow_punch) {
  /* PSP block layout (verified on OutRun 2006 textures, and as in PPSSPP's DXT1Block): four index bytes, one per row, come first,
   * then the two 5:6:5 endpoint colours. PC S3TC stores the endpoints first. */
  uint16_t c0, c1; memcpy(&c0, b + 4, 2); memcpy(&c1, b + 6, 2);
  uint32_t p0 = dxt_rgb565(c0), p1 = dxt_rgb565(c1), pal[4]; pal[0] = p0; pal[1] = p1;
  uint32_t r0 = p0 & 255, g0 = (p0 >> 8) & 255, b0 = (p0 >> 16) & 255, r1 = p1 & 255, g1 = (p1 >> 8) & 255, b1 = (p1 >> 16) & 255;
  if (c0 > c1 || !allow_punch) {
    pal[2] = ((2 * r0 + r1) / 3) | (((2 * g0 + g1) / 3) << 8) | (((2 * b0 + b1) / 3) << 16) | 0xFF000000u;
    pal[3] = ((r0 + 2 * r1) / 3) | (((g0 + 2 * g1) / 3) << 8) | (((b0 + 2 * b1) / 3) << 16) | 0xFF000000u;
  } else {
    pal[2] = (((r0 + r1) / 2)) | (((g0 + g1) / 2) << 8) | (((b0 + b1) / 2) << 16) | 0xFF000000u;
    pal[3] = 0;
  }
  uint32_t bits; memcpy(&bits, b, 4);
  for (int i = 0; i < 16; i++) out[i] = pal[(bits >> (2 * i)) & 3];
}
int nge_tex_decode(uint8_t* rgba, const NgeTexDesc* d, const uint8_t* data, size_t data_bytes, const uint8_t* clut, size_t clut_bytes) {
  if (!rgba || !d || !data || d->psm > 10 || !d->w || !d->h || d->w > 1024 || d->h > 1024) return -1;
  unsigned bufw = d->bufw ? d->bufw : d->w; if (bufw < d->w && is_dxt(d->psm)) bufw = d->w;
  if (bufw > 2048) return -1;
  if (nge_tex_level_bytes_w(d->psm, d->w, bufw, d->h, d->swizzle) > data_bytes) return -1;
  size_t rb = nge_tex_row_bytes(d->psm, bufw);
  int sw = d->swizzle && !is_dxt(d->psm);
  if (is_dxt(d->psm)) {
    size_t bsz = d->psm == 8 ? 8 : 16;
    for (unsigned by = 0; by < (d->h + 3u) / 4; by++) for (unsigned bx = 0; bx < (d->w + 3u) / 4; bx++) {
      const uint8_t* b = data + (size_t)by * rb + (size_t)bx * bsz; uint32_t px[16];
      if (d->psm == 8) dxt_color_block(b, px, 1);
      else {
        dxt_color_block(b, px, 0);     /* PSP: colour block first, alpha block second (see NOTES-GE.md); the colour block layout is the PSP one above; alpha blocks are unverified here */
        const uint8_t* a = b + 8;
        if (d->psm == 9) { for (int i = 0; i < 16; i++) { uint32_t al = (a[i >> 1] >> ((i & 1) * 4)) & 15; px[i] = (px[i] & 0x00FFFFFFu) | ((al * 17u) << 24); } }
        else {
          uint32_t av[8]; av[0] = a[0]; av[1] = a[1];
          if (av[0] > av[1]) for (int k = 1; k < 7; k++) av[k + 1] = ((7 - k) * av[0] + k * av[1]) / 7;
          else { for (int k = 1; k < 5; k++) av[k + 1] = ((5 - k) * av[0] + k * av[1]) / 5; av[6] = 0; av[7] = 255; }
          uint64_t bits = 0; for (int k = 0; k < 6; k++) bits |= (uint64_t)a[2 + k] << (8 * k);
          for (int i = 0; i < 16; i++) px[i] = (px[i] & 0x00FFFFFFu) | (av[(bits >> (3 * i)) & 7] << 24);
        }
      }
      for (int i = 0; i < 16; i++) { unsigned x = bx * 4 + (i & 3), y = by * 4 + (i >> 2); if (x < d->w && y < d->h) memcpy(rgba + ((size_t)y * d->w + x) * 4, &px[i], 4); }
    }
    return 0;
  }
  for (unsigned y = 0; y < d->h; y++) for (unsigned x = 0; x < d->w; x++) {
    uint32_t v = 0, px = 0; size_t xb;
    switch (d->psm) {
      case 0: case 1: case 2: case 6: {
        xb = (size_t)x * 2; size_t o = sw ? sw_off(rb, y, xb) : (size_t)y * rb + xb; uint16_t s; memcpy(&s, data + o, 2); v = s; break; }
      case 3: case 7: { xb = (size_t)x * 4; size_t o = sw ? sw_off(rb, y, xb) : (size_t)y * rb + xb; memcpy(&v, data + o, 4); break; }
      case 5: { size_t o = sw ? sw_off(rb, y, x) : (size_t)y * rb + x; v = data[o]; break; }
      default: { xb = x >> 1; size_t o = sw ? sw_off(rb, y, xb) : (size_t)y * rb + xb; v = (data[o] >> ((x & 1) * 4)) & 15; break; }
    }
    if (d->psm <= 3) px = nge_tex_color(d->psm, v);
    else px = clut_lookup(d, clut, clut_bytes, v);
    memcpy(rgba + ((size_t)y * d->w + x) * 4, &px, 4);
  }
  return 0;
}

uint64_t nge_tex_hash_texels(unsigned psm, unsigned w, unsigned h, unsigned bufw, int swizzle, const uint8_t* data, size_t data_bytes) {
  if (psm > 10 || !w || !h || !data) return 0;
  if (bufw < w && is_dxt(psm)) bufw = w;
  if (nge_tex_level_bytes_w(psm, w, bufw, h, swizzle) > data_bytes) return 0;
  NgeXxh64 s; nge_xxh64_init(&s, 0);
  size_t rb = nge_tex_row_bytes(psm, bufw);
  if (is_dxt(psm)) {
    size_t used = (size_t)((w + 3) / 4) * (psm == 8 ? 8u : 16u);
    for (unsigned r = 0; r < (h + 3) / 4; r++) nge_xxh64_update(&s, data + r * rb, used);
  } else if (swizzle) {
    size_t wb = nge_tex_row_bytes(psm, w), nb = (wb + 15) >> 4, bpr = (rb + 15) >> 4;
    for (unsigned br = 0; br < (h + 7) / 8; br++) nge_xxh64_update(&s, data + ((size_t)br * bpr << 7), nb << 7);
  } else {
    size_t wb = nge_tex_row_bytes(psm, w);
    for (unsigned y = 0; y < h; y++) nge_xxh64_update(&s, data + (size_t)y * rb, wb);
  }
  return nge_xxh64_digest(&s);
}
uint64_t nge_tex_hash_clut(unsigned psm, unsigned clut_psm, unsigned shift, unsigned mask, unsigned start, const uint8_t* clut, size_t clut_bytes) {
  (void)shift;
  unsigned n = psm == 4 ? 16u : 256u; if (mask + 1 < n) n = mask + 1;
  size_t esz = (clut_psm & 3) == 3 ? 4 : 2;
  NgeXxh64 s; nge_xxh64_init(&s, 0);
  uint8_t z[4] = {0, 0, 0, 0};
  for (unsigned i = 0; i < n; i++) {
    size_t e = ((size_t)start << 4) + i;
    if (clut && (e + 1) * esz <= clut_bytes) nge_xxh64_update(&s, clut + e * esz, esz); else nge_xxh64_update(&s, z, esz);
  }
  return nge_xxh64_digest(&s);
}
size_t nge_tex_make_key(char out[80], const NimbusGeTexture* t, const uint8_t* level0, size_t level0_bytes, const uint8_t* clut, size_t clut_bytes) {
  uint64_t th = nge_tex_hash_texels(t->psm, t->w[0], t->h[0], t->bufw[0], t->swizzle, level0, level0_bytes);
  int hc = t->psm >= 4 && t->psm <= 7; uint64_t ch = 0;
  if (hc) ch = nge_tex_hash_clut(t->psm, t->clut_psm, t->clut_shift, t->clut_mask, t->clut_start, clut, clut_bytes);
  return nimbus_ge_texture_key(out, t->w[0], t->h[0], th, hc, ch, t->psm, t->swizzle);
}
