/* sceMpeg / scePsmf movie playback for the Linux host. GPL-3.0-or-later.
 * Original implementation; the structure (guest ring buffer filled by the game's own callback, PS pack demux, AU hand-out) follows the
 * documented PSP library behaviour. Video is decoded with FFmpeg's H.264 decoder, sound with the existing ATRAC3plus helper. */
#pragma once
#include <stdint.h>
#include "host.h"

#define MPEG_ERR_NO_DATA    0x80618001u
#define MPEG_ERR_BAD_HANDLE 0x80618002u
#define MPEG_ERR_INVALID    0x806101feu
#define PSMF_ERR_INVALID_ID 0x80615025u

/* Each function reads its arguments from the guest context and returns the value for $v0. */
uint32_t mpeg_query_mem_size(void);
uint32_t mpeg_ring_query_mem_size(uint32_t packets);
uint32_t mpeg_query_stream_offset(HostMachine* m, uint32_t mpeg, uint32_t buffer, uint32_t out);
uint32_t mpeg_query_stream_size(HostMachine* m, uint32_t buffer, uint32_t out);
uint32_t mpeg_ring_construct(HostMachine* m, uint32_t ring, uint32_t packets, uint32_t data, uint32_t size, uint32_t cb, uint32_t cbarg);
uint32_t mpeg_ring_available(HostMachine* m, uint32_t ring);
uint32_t mpeg_ring_put(HostMachine* m, NimbusPspCtx* c, uint32_t ring, uint32_t want, uint32_t avail);
uint32_t mpeg_create(HostMachine* m, uint32_t hp, uint32_t data, uint32_t size, uint32_t ring, uint32_t fw);
uint32_t mpeg_delete(HostMachine* m, uint32_t hp);
uint32_t mpeg_regist_stream(HostMachine* m, uint32_t hp, uint32_t type, uint32_t num);
uint32_t mpeg_unregist_stream(HostMachine* m, uint32_t hp, uint32_t sid);
uint32_t mpeg_init_au(HostMachine* m, uint32_t hp, uint32_t esbuf, uint32_t au);
uint32_t mpeg_get_avc_au(HostMachine* m, uint32_t hp, uint32_t sid, uint32_t au, uint32_t attr);
uint32_t mpeg_get_atrac_au(HostMachine* m, uint32_t hp, uint32_t sid, uint32_t au, uint32_t attr);
uint32_t mpeg_avc_decode(HostMachine* m, uint32_t hp, uint32_t au, uint32_t fw, uint32_t bufp, uint32_t init);
uint32_t mpeg_avc_decode_mode(HostMachine* m, uint32_t hp, uint32_t mode);
uint32_t mpeg_atrac_decode(HostMachine* m, uint32_t hp, uint32_t au, uint32_t buf, uint32_t init);
uint32_t mpeg_flush_all(HostMachine* m, uint32_t hp);
uint32_t mpeg_atrac_es_size(HostMachine* m, uint32_t hp, uint32_t es, uint32_t out);

uint32_t psmf_set(HostMachine* m, uint32_t psmf, uint32_t header);
uint32_t psmf_num_streams(HostMachine* m, uint32_t psmf);
uint32_t psmf_num_specific(HostMachine* m, uint32_t psmf, uint32_t type);
uint32_t psmf_specify(HostMachine* m, uint32_t psmf, uint32_t type, uint32_t ch);
uint32_t psmf_video_info(HostMachine* m, uint32_t psmf, uint32_t out);
uint32_t psmf_audio_info(HostMachine* m, uint32_t psmf, uint32_t out);
