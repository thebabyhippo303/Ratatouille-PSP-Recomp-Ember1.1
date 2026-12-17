/* ATRAC3/ATRAC3plus decoding via the system libavcodec (dlopen).
 * The decoder state is opaque; if libavcodec is unavailable or its ABI
 * version differs from the one this was written against, creation fails
 * gracefully and the caller falls back to silent PCM.
 */
#pragma once
#include <stdint.h>
struct HostMachine;

typedef struct AtracDecoder AtracDecoder;

/* kind: PSP codec id (0x1000 = ATRAC3, 0x1001 = ATRAC3plus).
 * channels: 1 or 2. sampleRate: from the stream (44100 typical). */
AtracDecoder* atrac_decoder_create(int kind, int channels, int sampleRate, int blockAlign);
void atrac_decoder_free(AtracDecoder* d);
void atrac_decoder_flush(AtracDecoder* d);
void atrac_decoder_set_block_align(AtracDecoder* d, int bytes);
/* Decode one packet. out is interleaved s16 with outChannels (1 or 2)
 * channels, capacity outCapFrames frames. Returns frames decoded (>0),
 * 0 = need more packets (priming), <0 = error. */
int atrac_decoder_decode(AtracDecoder* d, const uint8_t* packet, int packetSize,
                         int16_t* out, int outChannels, int outCapFrames);
int atrac_decoder_available(void);
