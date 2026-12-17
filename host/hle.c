/* HLE layer for the ULUS10247 test host: answers the lifted core's PSPSDK library imports.
 * Adapted from our UNI (ULUS10582) host; ULUS10247-only services are marked Ratatouille. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <sys/statvfs.h>
#include <dirent.h>
#include "host.h"
#include "hle_table.h"
#include "sas.h"
#include "audio.h"
#include "atrac.h"
#include "mpeg.h"

#define A0 (c->r[4])
#define A1 (c->r[5])
#define A2 (c->r[6])
#define A3 (c->r[7])
#define T0 (c->r[8])
#define T1 (c->r[9])

#define RET(v) do { c->r[2] = (uint32_t)(int32_t)(v); return NIMBUS_PSP_RUN; } while (0)
#define RET64(v) do { uint64_t _v = (uint64_t)(v); c->r[2] = (uint32_t)_v; c->r[3] = (uint32_t)(_v >> 32); return NIMBUS_PSP_RUN; } while (0)

#define KERR_NOSYS      0x80020001
#define KERR_ILLEGAL    0x800200D5
#define KERR_TIMEOUT    0x800200D3
#define KERR_SEMA_ZERO  0x800201A8
#define KERR_MBX_NOMSG  0x800201B0
#define KERR_NOTFOUND   0x80020198

enum { TH_DORMANT = 3 };

static HostMachine* hm(NimbusPspCtx* c) { return (HostMachine*)c->m; }

static int gstr(HostMachine* m, uint32_t a, char* out, size_t cap) {
  size_t i = 0;
  if (!out || !cap) return -1;
  if (a == 0) { out[0] = 0; return 0; }
  while (i + 1 < cap) {
    uint8_t ch = *gptr(m, a + (uint32_t)i);
    out[i] = (char)ch;
    if (!ch) return (int)i;
    i++;
  }
  out[cap - 1] = 0;
  return (int)i;
}

static void norm_path(char* p) {
  for (char* s = p; *s; s++) if (*s == '\\') *s = '/';
}

static void block_thread(HostMachine* m, int kind, int obj, uint32_t bits, int mode, uint64_t until) {
  HostThread* t = m->current;
  t->status = TH_BLOCKED;
  t->wait_kind = kind; t->wait_obj = obj; t->wait_bits = bits; t->wait_mode = mode; t->wait_until_us = until;
  machine_swap_to_sched(m);
}

/* ---------------- nested callbacks ---------------- */
void hle_run_guest_nested(NimbusPspCtx* c, uint32_t entry, uint32_t sentinel, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  HostMachine* m = hm(c);
  if (!entry || entry == 0xffffffffu) return;
  if (m->hle_trace) machine_log(m, "[nested] enter %08x sentinel %08x\n", entry, sentinel);
  NimbusPspCtx saved = *c;
  c->pc = entry;
  c->r[31] = sentinel;
  c->r[4] = a0; c->r[5] = a1; c->r[6] = a2; c->r[7] = a3;
  if (c->budget <= 0) c->budget = SLICE_BUDGET;
  int guard = 0;
  while (c->pc != sentinel && !m->stop && guard++ < 10000000) {
    nimbus_psp_game_dispatch(c);
    if (c->pc == sentinel) break;
    if (c->pc == NIMBUS_PSP_PC_HALT || c->pc == NIMBUS_PSP_PC_THREAD_EXIT) break;
  }
  uint32_t v0 = c->r[2], v1 = c->r[3];
  *c = saved;
  c->r[2] = v0; c->r[3] = v1;
}

void hle_invoke_callback(HostMachine* m, uint32_t cbid, uint32_t arg) {
  HostThread* t = m->current;
  HostCb* cb = NULL;
  for (int i = 0; i < HOST_MAX_CB; i++) if (m->cb[i].used && m->cb[i].uid == (int)cbid) { cb = &m->cb[i]; break; }
  if (!cb) return;
  if (!t) { if (m->pending_cb_n < HOST_MAX_CB) { m->pending_cb[m->pending_cb_n] = cbid; m->pending_cb_arg[m->pending_cb_n] = arg; m->pending_cb_n++; } return; }
  hle_run_guest_nested(&t->ctx, cb->entry, NIMBUS_PSP_PC_CALLBACK_RETURN, arg, cb->common, 0, 0);
}

static void run_pending_callbacks(HostMachine* m) {
  HostThread* t = m->current;
  if (!t) return;
  while (m->pending_cb_n > 0 && !m->stop) {
    uint32_t cbid = m->pending_cb[0];
    uint32_t arg = m->pending_cb_arg[0];
    memmove(m->pending_cb, m->pending_cb + 1, (m->pending_cb_n - 1) * 4);
    memmove(m->pending_cb_arg, m->pending_cb_arg + 1, (m->pending_cb_n - 1) * 4);
    m->pending_cb_n--;
    hle_invoke_callback(m, cbid, arg);
  }
}

void hle_init(HostMachine* m) { (void)m; }

/* ---------------- io helpers ---------------- */
/* guest stack free list (threads are created/destroyed often by the sound library) */
typedef struct GStackFree { uint32_t addr, size; } GStackFree;
static GStackFree g_gstack_free[64];
static int g_gstack_free_n;
void hle_free_gstack(HostMachine* m, uint32_t addr, uint32_t size) {
  (void)m;
  if (!addr || !size) return;
  if (g_gstack_free_n < 64) { g_gstack_free[g_gstack_free_n].addr = addr; g_gstack_free[g_gstack_free_n].size = size; g_gstack_free_n++; }
}
static int gstack_take(uint32_t size, uint32_t* addr) {
  for (int i = 0; i < g_gstack_free_n; i++) {
    if (g_gstack_free[i].size >= size) {
      *addr = g_gstack_free[i].addr;
      uint32_t sz = g_gstack_free[i].size;
      g_gstack_free[i] = g_gstack_free[--g_gstack_free_n];
      (void)sz;
      return 1;
    }
  }
  return 0;
}

/* ---------------- redirected decrypted inputs (unused by ULUS10247: plain BOOT.BIN, no INSDIR PGD) ---------------- */
#define REDIR_FD_BASE 100
typedef struct RedirFile { int used; FILE* f; uint64_t size; char path[256]; } RedirFile;
static RedirFile g_redir[16];
static const char* redir_match(const char* p) {
  if (!strstr(p, "/INSDIR/")) return NULL;
  if (strstr(p, "0012.BIN")) return "0012.dec";
  if (strstr(p, "0007.BIN")) return "0007.dec";
  return NULL;
}
static int redir_open(HostMachine* m, const char* p) {
  const char* dec = redir_match(p);
  if (!dec) return -1;
  for (int i = 0; i < 16; i++) if (!g_redir[i].used) {
    char full[800]; snprintf(full, sizeof full, "%s/%s", m->decdir, dec);
    FILE* f = fopen(full, "rb");
    if (!f) { machine_log(m, "[io] redirected open failed: %s\n", full); return -2; }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    g_redir[i].used = 1; g_redir[i].f = f; g_redir[i].size = (uint64_t)sz;
    strncpy(g_redir[i].path, p, 255);
    machine_log(m, "[io] redirected '%s' -> %s (%llu bytes) fd=%d\n", p, full, (unsigned long long)sz, REDIR_FD_BASE + i);
    return REDIR_FD_BASE + i;
  }
  return -2;
}
static RedirFile* redir_get(int fd) {
  if (fd < REDIR_FD_BASE || fd >= REDIR_FD_BASE + 16) return NULL;
  RedirFile* r = &g_redir[fd - REDIR_FD_BASE];
  return r->used ? r : NULL;
}
static void redir_close_fd(int fd) {
  RedirFile* r = redir_get(fd);
  if (r) { fclose(r->f); memset(r, 0, sizeof *r); }
}

static int32_t io_open_p(HostMachine* m, const char* p, uint32_t flags, uint32_t mode) {
  char tmp[512]; strncpy(tmp, p, sizeof tmp - 1); tmp[sizeof tmp - 1] = 0; norm_path(tmp);
  { const char* dec = redir_match(tmp); if (dec) return redir_open(m, tmp); }
  int32_t fd = hashi_psp_io_open(m->io, tmp, flags, mode, NULL);
  if (fd < 0) {
    // try uppercase path portion (ISO9660)
    char up[512]; strncpy(up, tmp, sizeof up - 1); up[sizeof up - 1] = 0;
    for (char* s = up; *s; s++) if (*s >= 'a' && *s <= 'z') *s = (char)(*s - 32);
    fd = hashi_psp_io_open(m->io, up, flags, mode, NULL);
  }
  return fd;
}

static int64_t async_res[128];
static int async_done[128];
static int async_cmd[128];
static int async_ready(int fd) { return fd >= 0 && fd < 128 && async_done[fd]; }


/* ---------------- savedata utility (memory stick store under m->memstick_root/SAVEDATA) ---------------- */
typedef struct SavState { int status, polls, updates, wait; uint32_t params, mode; } SavState;
static SavState sav_state;
static int osk_status, osk_polls, osk_updates; static uint32_t osk_params;
static void sav_mkdirs(const char* path) {
  char tmp[600]; snprintf(tmp, sizeof tmp, "%s", path);
  for (char* q = tmp + 1; *q; q++) if (*q == '/') { *q = 0; mkdir(tmp, 0775); *q = '/'; }
  mkdir(tmp, 0775);
}

/* Atomic save commit (stem lineage): finish the new file beside the target,
 * keep a same-sized previous save as <file>.bak, then rename into place. */
static int sav_write_atomic(HostMachine* m, const char* path, const uint8_t* data, size_t size) {
  char temp[768], backup[768];
  snprintf(temp, sizeof temp, "%s.pending-%ld", path, (long)getpid());
  snprintf(backup, sizeof backup, "%s.bak", path);
  FILE* f = fopen(temp, "wb");
  if (!f) return -1;
  int ok = size == 0 || (data && fwrite(data, 1, size, f) == size);
  if (ok && fflush(f) != 0) ok = 0;
  if (ok && fsync(fileno(f)) != 0) ok = 0;
  if (fclose(f) != 0) ok = 0;
  struct stat st;
  if (ok && stat(path, &st) == 0 && S_ISREG(st.st_mode) && (size_t)st.st_size == size) {
    if (link(path, backup) != 0) { FILE* bf = fopen(backup, "wb"); if (bf) { FILE* of = fopen(path, "rb"); if (of) { char buf[8192]; size_t r; while ((r = fread(buf, 1, sizeof buf, of)) > 0) fwrite(buf, 1, r, bf); fclose(of); } fclose(bf); } }
  }
  if (!ok || rename(temp, path) != 0) { unlink(temp); return -1; }
  int dfd = open(".", O_RDONLY | O_DIRECTORY);
  if (dfd >= 0) { fsync(dfd); close(dfd); }
  (void)m;
  return 0;
}
static void sav_do_operation(HostMachine* m) {
  uint32_t p = sav_state.params, mode = sav_state.mode;
  if (!p) return;
  char game[16], save[24], file[16];
  gstr(m, p + 0x3C, game, 13); gstr(m, p + 0x4C, save, 20); gstr(m, p + 0x64, file, 13);
  uint32_t dataBuf = rd32(m, p + 0x74), bufSize = rd32(m, p + 0x78), dataSize = rd32(m, p + 0x7C);
  char dir[600], path[700];
  if (mode == 11) {
    /* LIST: enumerate save folders named <game><saveName> matching the saveName pattern. */
    uint32_t il = rd32(m, p + 0x5F4);
    if (il) {
      uint32_t maxn = rd32(m, il), ents = rd32(m, il + 8);
      char pat[24]; size_t pl = 0;
      for (; save[pl] && save[pl] != '*' && save[pl] != '<' && pl < 23; pl++) pat[pl] = save[pl];
      pat[pl] = 0;
      int n = 0;
      char gdir[600]; snprintf(gdir, sizeof gdir, "%s/SAVEDATA", m->memstick_root);
      DIR* d = opendir(gdir);
      struct dirent* de;
      while (d && (de = readdir(d)) && n < (int)maxn) {
        if (de->d_name[0] == '.') continue;
        if (strncmp(de->d_name, game, strlen(game))) continue;
        const char* suffix = de->d_name + strlen(game);
        if (pl && strncmp(suffix, pat, pl)) continue;
        if (maxn && ents) {
          uint32_t eaddr = ents + (uint32_t)n * 72u;
          memset(gptr(m, eaddr), 0, 72);
          wr32(m, eaddr, 0x11FFu);
          strncpy((char*)gptr(m, eaddr + 52), suffix, 19);
        }
        n++;
      }
      if (d) closedir(d);
      wr32(m, il + 4, (uint32_t)n);
    }
    wr32(m, p + 0x1C, 0);
    machine_log(m, "[savedata] LIST game='%s' save='%s' -> done\n", game, save);
    return;
  }
  snprintf(dir, sizeof dir, "%s/SAVEDATA/%s%s", m->memstick_root, game, save);
  snprintf(path, sizeof path, "%s/%s", dir, file);
  uint32_t result = 0;
  int is_list = (mode == 4 || mode == 5 || mode == 6);
  int is_load = (mode == 0 || mode == 2);
  int is_save = (mode == 1 || mode == 3 || mode == 5);
  if (is_list && mode == 4) { /* LISTLOAD: pick first existing save from saveNameList */
    uint32_t list = rd32(m, p + 0x60);
    result = 0x80110306u;
    /* Candidate folder resolutions: entry as full folder, game+entry, or
     * the game folder itself (empty entry). First existing file wins. */
    char cand_names[4][24];
    int ncand = 0;
    if (list) {
      for (int i = 0; i < 99 && ncand < 4; i++) {
        char nm[24]; gstr(m, list + (uint32_t)i * 20u, nm, 20);
        { static int lg = 0; if (lg++ < 8) machine_log(m, "[savedata] LISTLOAD list[%d]='%s'\n", i, nm); }
        if (!nm[0]) break;
        strncpy(cand_names[ncand++], nm, 23); cand_names[ncand-1][23] = 0;
      }
    }
    if (!ncand) { cand_names[ncand][0] = 0; ncand = 1; }
    for (int ci = 0; ci < ncand && result != 0; ci++) {
      const char* nm = cand_names[ci];
      char folders[3][600];
      snprintf(folders[0], sizeof folders[0], "%s/SAVEDATA/%s%s", m->memstick_root, game, nm);
      snprintf(folders[1], sizeof folders[1], "%s/SAVEDATA/%s", m->memstick_root, nm);
      snprintf(folders[2], sizeof folders[2], "%s/SAVEDATA/%s", m->memstick_root, game);
      for (int fi = 0; fi < 3; fi++) {
        char tp[700]; snprintf(tp, sizeof tp, "%s/%s", folders[fi], file);
        FILE* tf = fopen(tp, "rb");
        { static int lg = 0; if (lg++ < 12) machine_log(m, "[savedata] LISTLOAD try nm='%s' path='%s' -> %s\n", nm, tp, tf ? "hit" : "miss"); }
        if (tf) {
          fclose(tf);
          save[0] = 0;
          if (fi == 0) strncpy(save, nm, 23);
          else if (fi == 1 && strncmp(nm, game, strlen(game)) == 0) strncpy(save, nm + strlen(game), 23);
          snprintf(dir, sizeof dir, "%s", folders[fi]);
          snprintf(path, sizeof path, "%s/%s", dir, file);
          result = 0;
          break;
        }
      }
    }
    if (result == 0) {
      /* write chosen saveName back into param */
      strncpy((char*)gptr(m, p + 0x4C), save, 19);
      mode = sav_state.mode = 2; is_save = 0; is_load = 1;
    } else { snprintf(path, sizeof path, "%s/%s", dir, file); is_load = 1; is_save = 0; }
  }
  if (is_list && mode == 5) { is_save = 1; is_load = 0; }
  if (is_list && mode == 6) { is_save = 0; is_load = 0; result = 0x80110306u; }
  if (is_load) {
    if (!file[0]) result = 0x80110308u;
    else {
      FILE* f = fopen(path, "rb");
      if (!f) result = 0x80110306u;
      else {
        fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
        uint32_t k = (uint32_t)sz; if (k > bufSize) k = bufSize;
        if (k && dataBuf) { if (fread(gptr(m, dataBuf), 1, k, f) != k) result = 0x80110308u; }
        wr32(m, p + 0x7C, k);
        fclose(f);
      }
    }
  } else if (is_save) {
    if (!file[0] || dataSize > bufSize) result = 0x80110388u;
    else {
      sav_mkdirs(dir);
      if (sav_write_atomic(m, path, dataBuf ? gptr(m, dataBuf) : NULL, dataSize) != 0) result = 0x80110385u;
      else wr32(m, p + 0x7C, dataSize);
    }
  } else if (mode == 9 || mode == 7 || mode == 10) { // AUTODELETE/DELETE
    remove(path); result = 0;
  }
  wr32(m, p + 0x1C, result);
  machine_log(m, "[savedata] op mode=%u game='%s' save='%s' file='%s' -> result=%08x size=%u\n", sav_state.mode, game, save, file, result, rd32(m, p + 0x7C));
}


/* ---------------- sceAtrac3plus high-level streaming (real decode via host/atrac.c) ---------------- */
typedef struct AtState {
  int used; int codec; uint32_t srcbuf, srcsize, filesize, dataoff, datasize, frame, spf;
  uint32_t endsample, delay, loopstart, loopend, hasloop, loopnum;
  uint32_t loaded, filepos, vdec, sample; int stream, done, ch;
  uint32_t sampleRate;
  AtracDecoder* dec;
  int16_t* decbuf;      /* one decoded packet (spf frames x ch) */
  int64_t decPkt;       /* packet index currently in decbuf, -1 = none */
} AtState;
static AtState at_st[8];
static uint32_t at_rd32(HostMachine* m, uint32_t a) { return rd32(m, a); }
static uint16_t at_rd16(HostMachine* m, uint32_t a) { return rd16(m, a); }
static int atrac_parse(HostMachine* m, AtState* st, uint32_t buf, uint32_t size) {
  if (!buf || size < 12) return 0;
  uint8_t* b = gptr(m, buf);
  uint32_t lim = size < 0x2000 ? size : 0x2000;
  if (memcmp(b, "RIFF", 4) || memcmp(b + 8, "WAVE", 4)) return 0;
  uint32_t filesize = at_rd32(m, buf + 4) + 8, p = 12, codec = 0, ch = 0, frame = 0, have = 0;
  while (p + 8 <= lim) {
    uint32_t ck = at_rd32(m, buf + p), n = at_rd32(m, buf + p + 4), d = p + 8;
    if (ck == 0x20746d66u && d + 16 <= lim) {
      uint32_t tag = at_rd16(m, buf + d); ch = at_rd16(m, buf + d + 2); frame = at_rd16(m, buf + d + 12);
      st->sampleRate = at_rd32(m, buf + d + 4);
      codec = (tag == 0x0270u) ? 0x1001u : (tag == 0xFFFEu ? 0x1000u : 0);
    } else if (ck == 0x74636166u && d + 4 <= lim) {
      st->endsample = at_rd32(m, buf + d);
      if (n >= 8 && d + 8 <= lim) st->delay = at_rd32(m, buf + d + 4);
    } else if (ck == 0x6c706d73u && d + 52 <= lim) {
      if (at_rd32(m, buf + d + 28)) { st->hasloop = 1; st->loopstart = at_rd32(m, buf + d + 44); st->loopend = at_rd32(m, buf + d + 48); }
    } else if (ck == 0x61746164u) {
      st->dataoff = d; st->datasize = n; have = 1; break;
    }
    p = d + n + (n & 1u);
  }
  if (!codec || !ch || ch > 2 || !frame || !have) return 0;
  st->codec = codec; st->ch = ch; st->frame = frame; st->filesize = filesize;
  st->spf = (codec == 0x1000u) ? 2048u : 1024u;
  return 1;
}
static int atrac_set_data(HostMachine* m, uint32_t buf, uint32_t size) {
  int id = -1;
  for (int i = 0; i < 8; i++) if (!at_st[i].used) { id = i; break; }
  if (id < 0) return 0x80630003;
  AtState st; memset(&st, 0, sizeof st);
  if (!atrac_parse(m, &st, buf, size)) {
    machine_log(m, "[atrac] parse FAIL buf=%08x size=%x head=%08x %08x %08x %08x %08x %08x %08x %08x\n", buf, size,
                rd32(m, buf), rd32(m, buf+4), rd32(m, buf+8), rd32(m, buf+12), rd32(m, buf+16), rd32(m, buf+20), rd32(m, buf+24), rd32(m, buf+28));
    return 0x80630006;
  }
  st.used = 1; st.srcbuf = buf; st.srcsize = size;
  st.loaded = size < st.filesize ? size : st.filesize;
  st.filepos = st.loaded; st.vdec = st.dataoff; st.stream = size < st.filesize;
  st.decPkt = -1;
  at_st[id] = st;
  machine_log(m, "[atrac] set id=%d codec=%x ch=%u frame=%u spf=%u filesize=%u datasize=%u stream=%d end=%u delay=%u\n",
              id, st.codec, st.ch, st.frame, st.spf, st.filesize, st.datasize, st.stream, st.endsample, st.delay);
  return id;
}
static uint32_t atrac_end_sample(HostMachine* m, AtState* st) {
  (void)m;
  if (st->endsample) return st->endsample;
  return (st->datasize / st->frame) * st->spf - st->delay;
}
static uint32_t atrac_pend(HostMachine* m, AtState* st) {
  if (st->hasloop && st->loopnum != 0) return st->loopend + 1;
  return atrac_end_sample(m, st);
}
static uint32_t atrac_loop_start_off(HostMachine* m, AtState* st) {
  uint32_t fr = (st->loopstart + st->delay) / st->spf;
  return st->dataoff + fr * st->frame;
}
static uint32_t atrac_data_end(AtState* st) { return st->dataoff + st->datasize; }
static uint32_t atrac_file_left(HostMachine* m, AtState* st) {
  uint32_t lim = (st->hasloop && st->loopnum != 0) ? (st->loopend + 1 > atrac_data_end(st) ? atrac_data_end(st) + 0 : st->dataoff + (((st->loopend + 1 + st->delay) / st->spf) * st->frame)) : atrac_data_end(st);
  uint32_t fp = st->filepos;
  if (st->hasloop && st->loopnum != 0 && fp >= lim) return lim - atrac_loop_start_off(m, st);
  return fp < lim ? lim - fp : 0;
}
static int atrac_stream_info(HostMachine* m, uint32_t id, uint32_t wptr_a, uint32_t wr_a, uint32_t ro_a) {
  if (id >= 8 || !at_st[id].used) return 0x80630005;
  AtState* st = &at_st[id];
  uint32_t wptr = st->srcbuf, wr = 0, rp = st->filesize;
  if (st->stream) {
    uint32_t used = st->loaded > st->vdec ? st->loaded - st->vdec : 0;
    uint32_t space = st->srcsize > used ? st->srcsize - used : 0;
    uint32_t at = st->loaded % (st->srcsize ? st->srcsize : 1);
    wptr = st->srcbuf + at;
    wr = space < st->srcsize - at ? space : st->srcsize - at;
    uint32_t fl = atrac_file_left(m, st); if (wr > fl) wr = fl;
    rp = st->filepos;
    if (st->hasloop && st->loopnum != 0) {
      uint32_t lim = st->dataoff + (((st->loopend + 1 + st->delay) / st->spf) * st->frame);
      if (lim > atrac_data_end(st)) lim = atrac_data_end(st);
      if (rp >= lim) rp = atrac_loop_start_off(m, st);
    }
  }
  if (wptr_a) wr32(m, wptr_a, wptr);
  if (wr_a) wr32(m, wr_a, wr);
  if (ro_a) wr32(m, ro_a, rp);
  return 0;
}
static int atrac_add_stream(HostMachine* m, uint32_t id, uint32_t n) {
  if (id >= 8 || !at_st[id].used) return 0x80630005;
  AtState* st = &at_st[id];
  if (!st->stream) return 0x80630009;
  if (n > atrac_file_left(m, st)) return 0x80630018;
  st->filepos += n;
  if (st->hasloop && st->loopnum != 0) {
    uint32_t lim = st->dataoff + (((st->loopend + 1 + st->delay) / st->spf) * st->frame);
    if (lim > atrac_data_end(st)) lim = atrac_data_end(st);
    if (st->filepos >= lim) st->filepos = atrac_loop_start_off(m, st);
  }
  st->loaded += n;
  return 0;
}
static int32_t atrac_remain(HostMachine* m, uint32_t id) {
  if (id >= 8 || !at_st[id].used) return 0;
  AtState* st = &at_st[id];
  if (!st->stream) return -1;
  if (st->done) return -2;
  uint32_t have = st->loaded, v = st->vdec;
  if (have > v) return (int32_t)((have - v) / st->frame);
  return 0;
}
/* ---- real packet decoding into st->decbuf (one packet) ---- */
static int atrac_ensure_packet(HostMachine* m, AtState* st, uint32_t pktIdx) {
  if (st->decbuf && st->decPkt == (int64_t)pktIdx) return 1;
  if (!st->dec) {
    st->dec = atrac_decoder_create(st->codec, st->ch, st->sampleRate ? (int)st->sampleRate : 44100, (int)st->frame);
    if (!st->dec) { static int lg0 = 0; if (lg0++ < 5) machine_log(m, "[atrac] decoder create FAILED (libavcodec unavailable?)\n"); return 0; }
    if (!st->decbuf) st->decbuf = malloc(sizeof(int16_t) * 2048 * 2);
    if (!st->decbuf) return 0;
    st->decPkt = -1;
  }
  int seq = (st->decPkt == (int64_t)pktIdx - 1);
  uint32_t start;
  if (seq) {
    start = pktIdx;
  } else {
    atrac_decoder_flush(st->dec);
    start = pktIdx > 1 ? pktIdx - 1 : 0;
  }
  uint8_t* pkt = malloc(st->frame ? st->frame : 2048);
  if (!pkt) return 0;
  int ok = 0;
  for (uint32_t pi = start; pi <= pktIdx; pi++) {
    uint32_t fileOff = st->dataoff + pi * st->frame;
    if (st->stream) {
      uint32_t ringOff = fileOff % (st->srcsize ? st->srcsize : 1);
      uint32_t first = st->frame < st->srcsize - ringOff ? st->frame : st->srcsize - ringOff;
      memcpy(pkt, gptr(m, st->srcbuf + ringOff), first);
      if (first < st->frame) memcpy(pkt + first, gptr(m, st->srcbuf), st->frame - first);
    } else {
      memcpy(pkt, gptr(m, st->srcbuf + fileOff), st->frame);
    }
    int got = atrac_decoder_decode(st->dec, pkt, (int)st->frame, st->decbuf, st->ch, 2048);
    if (got < 0) { ok = 0; break; }
    if (got == 0 && pi == pktIdx) memset(st->decbuf, 0, sizeof(int16_t) * 2048 * 2);
    st->decPkt = (int64_t)pi;
    ok = 1;
  }
  free(pkt);
  return ok;
}

static int atrac_decode(HostMachine* m, uint32_t id, uint32_t out, uint32_t outn, uint32_t outend, uint32_t outrem) {
  static int dec_log = 0;
  if (id >= 8 || !at_st[id].used) return 0x80630005;
  AtState* st = &at_st[id];
  if (dec_log < 60 || (st->done == 0 && st->sample + 2048 >= atrac_pend(m, st))) {
    machine_log(m, "[atrac] Decode id=%u sample=%u/%u outN=%u done=%d stream=%d vdec=%u loaded=%u ret=%08x\n", id, st->sample, atrac_pend(m, st), outn?rd32(m,outn):0, st->done, st->stream, st->vdec, st->loaded, 0);
    dec_log++;
  }
  if (st->done) {
    if (outn) wr32(m, outn, 0);
    if (outend) wr32(m, outend, 1);
    if (outrem) wr32(m, outrem, (uint32_t)-2);
    return 0x80630024;
  }
  uint32_t fr = (st->sample + st->delay) / st->spf;
  uint32_t v = st->stream ? st->vdec : (st->dataoff + fr * st->frame);
  if (st->stream && v + st->frame > st->loaded) {
    if (outn) wr32(m, outn, 0);
    if (outend) wr32(m, outend, 0);
    if (outrem) wr32(m, outrem, (uint32_t)atrac_remain(m, id));
    return 0x80630023;
  }
  uint32_t pend = atrac_pend(m, st);
  uint32_t fend = (fr + 1) * st->spf - st->delay;
  uint32_t e = fend < pend ? fend : pend;
  uint32_t n = e > st->sample ? e - st->sample : 0;
  if (n && out && n <= 4096) {
    if (atrac_ensure_packet(m, st, fr)) {
      uint32_t offInPkt = (st->sample + st->delay) - fr * st->spf;
      uint32_t canCopy = st->spf - offInPkt;
      uint32_t cpy = n < canCopy ? n : canCopy;
      memcpy(gptr(m, out), st->decbuf + (size_t)offInPkt * (size_t)st->ch, (size_t)cpy * (size_t)st->ch * 2);
      if (cpy < n) memset(gptr(m, out + cpy * (uint32_t)st->ch * 2), 0, (n - cpy) * (uint32_t)st->ch * 2);
    } else {
      memset(gptr(m, out), 0, n * (uint32_t)((st->ch > 0 ? st->ch : 1)) * 2u);
    }
  }
  st->sample += n;
  if (st->stream) st->vdec += st->frame;
  uint32_t finish = 0;
  if (st->sample >= pend) {
    if (st->hasloop && st->loopnum != 0) {
      st->sample = st->loopstart;
      if (st->stream) { st->vdec = atrac_loop_start_off(m, st); st->loaded = st->vdec; st->filepos = st->vdec; st->stream = st->srcsize < st->filesize; }
    } else { st->done = 1; finish = 1; }
  }
  if (outn) wr32(m, outn, n);
  if (outend) wr32(m, outend, finish);
  if (outrem) wr32(m, outrem, (uint32_t)atrac_remain(m, id));
  return 0;
}

/* HLE call entry */
int hle_call(NimbusPspCtx* c, uint32_t nid) {
  HostMachine* m = hm(c);
  const HleImport* imp = NULL;
  uint32_t stub = c->pc;
  for (int i = 0; i < kHleImportCount; i++) if (kHleImports[i].stub == stub) { imp = &kHleImports[i]; break; }
  if (!imp) for (int i = 0; i < kHleImportCount; i++) if (kHleImports[i].nid == nid) { imp = &kHleImports[i]; break; }
  if (!imp) { machine_log(m, "[hle] unknown nid %08x at pc %08x\n", nid, stub); c->r[2] = 0; return NIMBUS_PSP_RUN; }
  HleId id = imp->id;
  if (m->hle_trace) machine_log(m, "[hle] %s.%s(0x%08x, 0x%08x, 0x%08x, 0x%08x) pc=%08x t=%x\n",
                                imp->lib, imp->name, A0, A1, A2, A3, stub, m->current ? m->current->uid : 0);
  if (m->hle_trace && id == H_sceKernelWaitSemaCB) machine_log(m, "   WaitSemaCB caller_ra=%08x\n", c->r[31]);
  switch (id) {

  /* ======================= ThreadManForUser ======================= */
  case H_sceKernelCreateThread: {
    char name[64]; gstr(m, A0, name, sizeof name);
    uint32_t entry = A1; int prio = (int)A2; uint32_t stacksize = A3;
    if (stacksize < 0x1000) stacksize = 0x4000;
    stacksize = (stacksize + 0xfff) & ~0xfffu;
    uint32_t gsp_base;
    if (gstack_take(stacksize, &gsp_base)) { /* reused */ }
    else {
      if (stacksize > m->stack_next || m->stack_next - stacksize < m->heap_next + 0x400u) { machine_log(m, "[hle] CreateThread out of stack space (next %08x heap %08x size %x)\n", m->stack_next, m->heap_next, stacksize); RET(0x800200D9); }
      gsp_base = m->stack_next - stacksize;
      m->stack_next = gsp_base;
    }
    HostThread* t = machine_new_thread(m, entry, 0, 0, 0, m->prog->gp, gsp_base + stacksize - 0x80);
    if (!t) RET(0x800200D9);
    t->gstack_addr = gsp_base; t->gstack_size = stacksize;
    t->priority = prio; t->status = TH_DORMANT;
    machine_log(m, "[hle] CreateThread '%s' entry=%08x prio=%d stack=%x -> uid %x\n", name, entry, prio, stacksize, t->uid);
    RET(t->uid);
  }
  case H_sceKernelStartThread: {
    int uid = (int)A0; uint32_t arglen = A1, argp = A2;
    HostThread* t = NULL;
    for (int i = 0; i < HOST_MAX_THREADS; i++) if (m->th[i].used && m->th[i].uid == uid) { t = &m->th[i]; break; }
    if (!t) { machine_log(m, "[hle] StartThread bad uid %x\n", uid); RET(KERR_NOTFOUND); }
    uint32_t base = t->gstack_addr, top = base + t->gstack_size;
    memset(gptr(m, base), 0xFF, t->gstack_size);
    uint32_t k0 = top - 0x100;
    memset(gptr(m, k0), 0, 0x100);
    wr32(m, k0 + 0xc0, (uint32_t)t->uid);
    wr32(m, k0 + 0xc8, base);
    wr32(m, k0 + 0xf8, 0xffffffffu);
    wr32(m, k0 + 0xfc, 0xffffffffu);
    wr32(m, base, (uint32_t)t->uid);
    uint32_t sp = k0;
    if (argp && arglen > 0) {
      sp -= (arglen + 0xf) & ~0xfu;
      if (arglen < 0x10000 && argp) memcpy(gptr(m, sp), gptr(m, argp), arglen);
      t->ctx.r[4] = arglen; t->ctx.r[5] = sp;
    } else { t->ctx.r[4] = 0; t->ctx.r[5] = 0; }
    sp -= 64;
    t->ctx.r[26] = k0;
    t->ctx.r[28] = m->prog->gp;
    t->ctx.r[29] = sp; t->ctx.r[30] = sp;
    t->ctx.r[31] = NIMBUS_PSP_PC_THREAD_EXIT;
    t->ctx.pc = t->entry;
    t->ctx.budget = SLICE_BUDGET;
    t->status = TH_READY;
    machine_log(m, "[hle] StartThread %x arglen=%u argp=%08x sp=%08x k0=%08x prio=%d\n", uid, arglen, argp, sp, k0, t->priority);
    machine_yield_if_preempted(m);
    RET(0);
  }
  case H_sceKernelExitThread:
  case H_sceKernelExitDeleteThread: {
    HostThread* t = m->current;
    machine_log(m, "[hle] ExitThread %x code=%d\n", t->uid, (int)A0);
    t->exit_code = A0;
    if (t->gstack_addr) { hle_free_gstack(m, t->gstack_addr, t->gstack_size); t->gstack_addr = 0; t->gstack_size = 0; }
    t->status = TH_DEAD;
    machine_swap_to_sched(m);
    for (;;) pause();
  }
  case H_sceKernelDeleteThread: {
    for (int i = 0; i < HOST_MAX_THREADS; i++) if (m->th[i].used && m->th[i].uid == (int)A0) {
      if (m->th[i].status == TH_DORMANT) { m->th[i].status = TH_DEAD; }
      RET(0);
    }
    RET(KERR_NOTFOUND);
  }
  case H_sceKernelWaitThreadEnd:
  case H_sceKernelWaitThreadEndCB: {
    if (id == H_sceKernelWaitThreadEndCB) run_pending_callbacks(m);
    int uid = (int)A0; uint32_t tmo_ptr = A1;
    uint64_t start = m->now_us;
    uint64_t tmo = tmo_ptr ? rd32(m, tmo_ptr) : 0;
    for (;;) {
      int alive = 0;
      for (int i = 0; i < HOST_MAX_THREADS; i++) if (m->th[i].used && m->th[i].uid == uid && m->th[i].status != TH_DEAD) alive = 1;
      if (!alive) RET(0);
      if (tmo && m->now_us - start >= tmo) RET(KERR_TIMEOUT);
      block_thread(m, W_THREADEND, uid, 0, 0, tmo ? start + tmo : 0);
      if (m->stop) RET(0);
    }
  }
  case H_sceKernelDelayThread:
  case H_sceKernelDelayThreadCB: {
    if (id == H_sceKernelDelayThreadCB) run_pending_callbacks(m);
    uint32_t us = A0;
    if (us > 1000000u && m->hle_trace) machine_log(m, "[hle] long delay %u us\n", us);
    uint64_t until = m->now_us + us;
    while (m->now_us < until && !m->stop) {
      block_thread(m, W_DELAY, 0, 0, 0, until);
    }
    RET(0);
  }
  case H_sceKernelGetSystemTimeLow: RET((uint32_t)m->now_us);
  case H_sceKernelGetSystemTimeWide: RET64(m->now_us);
  case H_sceKernelSleepThread:
  case H_sceKernelSleepThreadCB: {
    if (id == H_sceKernelSleepThreadCB) run_pending_callbacks(m);
    HostThread* t = m->current;
    t->sleeps = 1;
    while (t->sleeps && !m->stop) block_thread(m, W_SLEEP, 0, 0, 0, 0);
    RET(0);
  }
  case H_sceKernelWakeupThread: {
    for (int i = 0; i < HOST_MAX_THREADS; i++) if (m->th[i].used && m->th[i].uid == (int)A0) {
      if (m->th[i].status == TH_BLOCKED && m->th[i].wait_kind == W_SLEEP) { m->th[i].sleeps = 0; m->th[i].status = TH_READY; machine_yield_if_preempted(m); }
      RET(0);
    }
    RET(KERR_NOTFOUND);
  }
  case H_sceKernelChangeThreadPriority: {
    for (int i = 0; i < HOST_MAX_THREADS; i++) if (m->th[i].used && m->th[i].uid == (int)A0) { m->th[i].priority = (int)A1; RET(0); }
    RET(0);
  }
  case H_sceKernelChangeCurrentThreadAttr: RET(0);
  case H_sceKernelGetThreadCurrentPriority: RET(m->current ? m->current->priority : 0x20);
  /* semaphores */
  case H_sceKernelCreateSema: {
    char name[32]; gstr(m, A0, name, sizeof name);
    int slot = -1;
    for (int i = 0; i < HOST_MAX_SEMA; i++) if (!m->sema[i].used) { slot = i; break; }
    if (slot < 0) RET(0x800200D9);
    HostSema* s = &m->sema[slot];
    s->used = 1; s->uid = m->next_obj_uid++; s->count = (int)A2; s->init = (int)A2; s->attr = A1; s->max = (int)A3; strncpy(s->name, name, 31);
    machine_log(m, "[hle] CreateSema '%s' init=%d max=%d -> %x\n", name, s->count, s->max, s->uid);
    RET(s->uid);
  }
  case H_sceKernelDeleteSema: {
    for (int i = 0; i < HOST_MAX_SEMA; i++) if (m->sema[i].used && m->sema[i].uid == (int)A0) { m->sema[i].used = 0; RET(0); }
    RET(KERR_NOTFOUND);
  }
  case H_sceKernelSignalSema: {
    for (int i = 0; i < HOST_MAX_SEMA; i++) if (m->sema[i].used && m->sema[i].uid == (int)A0) {
      HostSema* s = &m->sema[i];
      int n = (int)A1; if (n <= 0) n = 1;
      s->count += n; if (s->count > s->max) s->count = s->max;
      machine_yield_if_preempted(m);
      RET(0);
    }
    RET(KERR_NOTFOUND);
  }
  case H_sceKernelWaitSema:
  case H_sceKernelWaitSemaCB: {
    if (id == H_sceKernelWaitSemaCB) run_pending_callbacks(m);
    int uid = (int)A0; uint32_t tmo_ptr = A2;
    uint64_t tmo = tmo_ptr ? rd32(m, tmo_ptr) : 0;
    uint64_t start = m->now_us;
    HostSema* s = NULL;
    for (int i = 0; i < HOST_MAX_SEMA; i++) if (m->sema[i].used && m->sema[i].uid == uid) { s = &m->sema[i]; break; }
    if (!s) RET(KERR_NOTFOUND);
    for (;;) {
      if (s->count > 0) { s->count--; RET(0); }
      if (tmo && m->now_us - start >= tmo) RET(KERR_TIMEOUT);
      block_thread(m, W_SEMA, uid, 0, 0, tmo ? start + tmo : 0);
      if (m->stop) RET(0);
      if (tmo && m->now_us - start >= tmo) RET(KERR_TIMEOUT);
    }
  }
  case H_sceKernelPollSema: {
    for (int i = 0; i < HOST_MAX_SEMA; i++) if (m->sema[i].used && m->sema[i].uid == (int)A0) {
      if (m->sema[i].count > 0) { m->sema[i].count--; RET(0); }
      RET(KERR_SEMA_ZERO);
    }
    RET(KERR_NOTFOUND);
  }
  case H_sceKernelReferSemaStatus: {
    uint32_t out = A1;
    if (!out) RET(KERR_ILLEGAL);
    for (int i = 0; i < HOST_MAX_SEMA; i++) if (m->sema[i].used && m->sema[i].uid == (int)A0) {
      memset(gptr(m, out), 0, 56);
      wr32(m, out, 56);
      strncpy((char*)gptr(m, out + 4), m->sema[i].name, 31);
      wr32(m, out + 36, (uint32_t)m->sema[i].attr);
      wr32(m, out + 40, (uint32_t)m->sema[i].init);
      wr32(m, out + 44, (uint32_t)m->sema[i].count);
      wr32(m, out + 48, (uint32_t)m->sema[i].max);
      wr32(m, out + 52, 0);
      RET(0);
    }
    RET(KERR_NOTFOUND);
  }
  /* event flags */
  case H_sceKernelCreateEventFlag: {
    char name[32]; gstr(m, A0, name, sizeof name);
    int slot = -1;
    for (int i = 0; i < HOST_MAX_EVF; i++) if (!m->evf[i].used) { slot = i; break; }
    if (slot < 0) RET(0x800200D9);
    HostEvf* e = &m->evf[slot];
    e->used = 1; e->uid = m->next_obj_uid++; e->bits = A2; strncpy(e->name, name, 31);
    RET(e->uid);
  }
  case H_sceKernelDeleteEventFlag: {
    for (int i = 0; i < HOST_MAX_EVF; i++) if (m->evf[i].used && m->evf[i].uid == (int)A0) { m->evf[i].used = 0; RET(0); }
    RET(KERR_NOTFOUND);
  }
  case H_sceKernelSetEventFlag: {
    for (int i = 0; i < HOST_MAX_EVF; i++) if (m->evf[i].used && m->evf[i].uid == (int)A0) { m->evf[i].bits |= A1; machine_yield_if_preempted(m); RET(0); }
    RET(KERR_NOTFOUND);
  }
  case H_sceKernelClearEventFlag: {
    for (int i = 0; i < HOST_MAX_EVF; i++) if (m->evf[i].used && m->evf[i].uid == (int)A0) { m->evf[i].bits &= ~A1; RET(0); }
    RET(KERR_NOTFOUND);
  }
  case H_sceKernelPollEventFlag: {
    int uid = (int)A0; uint32_t bits = A1; int mode = (int)A2; uint32_t outbits = A3;
    HostEvf* e = NULL;
    for (int i = 0; i < HOST_MAX_EVF; i++) if (m->evf[i].used && m->evf[i].uid == uid) { e = &m->evf[i]; break; }
    if (!e) RET(KERR_NOTFOUND);
    uint32_t f = e->bits;
    int ok = (mode & 1) ? ((f & bits) != 0) : ((f & bits) == bits);
    if (!ok) RET(KERR_TIMEOUT);
    uint32_t matched = f & bits;
    if (outbits) wr32(m, outbits, matched);
    if (mode & 0x20) e->bits &= ~matched;
    RET(0);
  }
  case H_sceKernelWaitEventFlag:
  case H_sceKernelWaitEventFlagCB: {
    if (id == H_sceKernelWaitEventFlagCB) run_pending_callbacks(m);
    int uid = (int)A0; uint32_t bits = A1; int mode = (int)A2; uint32_t outbits = A3; uint32_t tmo_ptr = T0;
    uint64_t tmo = tmo_ptr ? rd32(m, tmo_ptr) : 0;
    uint64_t start = m->now_us;
    HostEvf* e = NULL;
    for (int i = 0; i < HOST_MAX_EVF; i++) if (m->evf[i].used && m->evf[i].uid == uid) { e = &m->evf[i]; break; }
    if (!e) RET(KERR_NOTFOUND);
    for (;;) {
      uint32_t f = e->bits;
      int ok = (mode & 1) ? ((f & bits) != 0) : ((f & bits) == bits);
      if (ok) {
        uint32_t matched = f & bits;
        if (outbits) wr32(m, outbits, matched);
        if (mode & 0x20) e->bits &= ~matched;
        RET(0);
      }
      if (tmo && m->now_us - start >= tmo) RET(KERR_TIMEOUT);
      block_thread(m, W_EVF, uid, bits, mode, tmo ? start + tmo : 0);
      if (m->stop) RET(0);
    }
  }
  /* mailbox */
  case H_sceKernelCreateMbx: {
    int slot = -1;
    for (int i = 0; i < HOST_MAX_MBX; i++) if (!m->mbx[i].used) { slot = i; break; }
    if (slot < 0) RET(0x800200D9);
    HostMbx* b = &m->mbx[slot];
    memset(b, 0, sizeof *b); b->used = 1; b->uid = m->next_obj_uid++;
    RET(b->uid);
  }
  case H_sceKernelDeleteMbx: {
    for (int i = 0; i < HOST_MAX_MBX; i++) if (m->mbx[i].used && m->mbx[i].uid == (int)A0) { m->mbx[i].used = 0; RET(0); }
    RET(KERR_NOTFOUND);
  }
  case H_sceKernelSendMbx: {
    for (int i = 0; i < HOST_MAX_MBX; i++) if (m->mbx[i].used && m->mbx[i].uid == (int)A0) {
      HostMbx* b = &m->mbx[i];
      if (b->count >= 32) RET(0x800201AE);
      memcpy(b->msgs[b->tail], gptr(m, A1), 64);
      b->tail = (b->tail + 1) % 32; b->count++;
      RET(0);
    }
    RET(KERR_NOTFOUND);
  }
  case H_sceKernelPollMbx: {
    for (int i = 0; i < HOST_MAX_MBX; i++) if (m->mbx[i].used && m->mbx[i].uid == (int)A0) {
      HostMbx* b = &m->mbx[i];
      if (b->count <= 0) RET(KERR_MBX_NOMSG);
      if (A1) memcpy(gptr(m, A1), b->msgs[b->head], 64);
      b->head = (b->head + 1) % 32; b->count--;
      RET(0);
    }
    RET(KERR_NOTFOUND);
  }
  /* callbacks */
  case H_sceKernelCreateCallback: {
    char name[32]; gstr(m, A0, name, sizeof name);
    int slot = -1;
    for (int i = 0; i < HOST_MAX_CB; i++) if (!m->cb[i].used) { slot = i; break; }
    if (slot < 0) RET(0x800200D9);
    HostCb* b = &m->cb[slot];
    b->used = 1; b->uid = m->next_obj_uid++; b->entry = A1; b->common = A2; strncpy(b->name, name, 31);
    machine_log(m, "[hle] CreateCallback '%s' func=%08x common=%08x -> %x\n", name, A1, A2, b->uid);
    RET(b->uid);
  }
  /* lw mutex (workarea: +0 lockLevel, +4 owner uid, +8 attr, +12 numWait, +16 uid) */
  case H_sceKernelCreateLwMutex: {
    uint32_t wa = A0; int init = (int)A3;
    char name[32]; gstr(m, A1, name, sizeof name);
    int slot = -1;
    for (int i = 0; i < HOST_MAX_LWM; i++) if (!m->lwm[i].used) { slot = i; break; }
    if (slot < 0) RET(0x800200D9);
    HostLwM* l = &m->lwm[slot];
    memset(l, 0, sizeof *l);
    l->used = 1; l->workarea = wa; l->attr = (int)A2; l->uid = m->next_obj_uid++;
    l->owner = init > 0 && m->current ? m->current->uid : 0;
    l->level = init; l->lock = init > 0 ? 1 : 0;
    strncpy(l->name, name, 31);
    if (wa) {
      wr32(m, wa + 0, (uint32_t)l->level);
      wr32(m, wa + 4, (uint32_t)l->owner);
      wr32(m, wa + 8, (uint32_t)l->attr);
      wr32(m, wa + 12, 0);
      wr32(m, wa + 16, (uint32_t)l->uid);
    }
    { static int lg = 0; if (lg++ < 16) machine_log(m, "[hle] CreateLwMutex '%s' wa=%08x attr=%x init=%d -> %x\n", name, wa, A2, init, l->uid); }
    RET(0);
  }
  case H_sceKernelDeleteLwMutex: {
    for (int i = 0; i < HOST_MAX_LWM; i++) if (m->lwm[i].used && m->lwm[i].workarea == A0) {
      int uid = m->lwm[i].uid;
      for (int k = 0; k < HOST_MAX_THREADS; k++) if (m->th[k].used && m->th[k].status == TH_BLOCKED && m->th[k].wait_kind == W_LWMUTEX && m->th[k].wait_obj == uid) { m->th[k].status = TH_READY; m->th[k].wait_kind = W_NONE; }
      m->lwm[i].used = 0;
      if (A0) { wr32(m, A0 + 12, 0); wr32(m, A0 + 16, 0xffffffffu); }
      RET(0);
    }
    RET(0x800201CA);
  }
  case H_sceKernelLockLwMutex: {
    uint32_t wa = A0; int count = (int)A1; if (count <= 0) count = 1;
    HostLwM* l = NULL;
    for (int i = 0; i < HOST_MAX_LWM; i++) if (m->lwm[i].used && m->lwm[i].workarea == wa) { l = &m->lwm[i]; break; }
    if (!l) {
      // fall back to uid stored in the workarea if the game passed a different pointer
      if (wa) {
        uint32_t uid = rd32(m, wa + 16);
        for (int i = 0; i < HOST_MAX_LWM; i++) if (m->lwm[i].used && m->lwm[i].uid == (int)uid) { l = &m->lwm[i]; break; }
      }
    }
    if (!l) { machine_log(m, "[hle] LockLwMutex wa=%08x unknown\n", wa); RET(0); }
    int self = m->current ? m->current->uid : 0;
    for (;;) {
      if (l->owner == 0) {
        l->owner = self; l->level = count; l->lock = 1;
        if (wa) { wr32(m, wa + 0, (uint32_t)l->level); wr32(m, wa + 4, (uint32_t)l->owner); }
        RET(0);
      }
      if (l->owner == self) {
        if (!(l->attr & 0x200)) { machine_log(m, "[hle] LockLwMutex wa=%08x recursive not allowed\n", wa); RET(0x800201CF); }
        l->level += count;
        if (wa) wr32(m, wa + 0, (uint32_t)l->level);
        RET(0);
      }
      block_thread(m, W_LWMUTEX, l->uid, 0, 0, 0);
      if (m->stop) RET(0);
    }
  }
  case H_sceKernelUnlockLwMutex: {
    uint32_t wa = A0; int count = (int)A1; if (count <= 0) count = 1;
    HostLwM* l = NULL;
    for (int i = 0; i < HOST_MAX_LWM; i++) if (m->lwm[i].used && m->lwm[i].workarea == wa) { l = &m->lwm[i]; break; }
    if (!l && wa) {
      uint32_t uid = rd32(m, wa + 16);
      for (int i = 0; i < HOST_MAX_LWM; i++) if (m->lwm[i].used && m->lwm[i].uid == (int)uid) { l = &m->lwm[i]; break; }
    }
    if (!l) RET(0);
    int self = m->current ? m->current->uid : 0;
    if (l->owner != self) { machine_log(m, "[hle] UnlockLwMutex wa=%08x not owner (owner %x self %x)\n", wa, l->owner, self); RET(0x800201CC); }
    l->level -= count;
    if (l->level > 0) {
      if (wa) wr32(m, wa + 0, (uint32_t)l->level);
      RET(0);
    }
    l->level = 0; l->owner = 0; l->lock = 0;
    if (wa) { wr32(m, wa + 0, 0); wr32(m, wa + 4, 0); }
    machine_yield_if_preempted(m);
    RET(0);
  }


  /* full mutexes (ThreadManForUser) + remaining thread ops used by ULUS10247 */
  case H_sceKernelCreateMutex: {
    char name[64]; gstr(m, A0, name, sizeof name);
    int slot = -1;
    for (int i = 0; i < HOST_MAX_MUTEX; i++) if (!m->mutex[i].used) { slot = i; break; }
    if (slot < 0) RET(0x800200D9);
    HostMutex* x = &m->mutex[slot];
    memset(x, 0, sizeof *x);
    x->used = 1; x->uid = m->next_obj_uid++; x->attr = (int)A1;
    x->init = (int)A2; x->level = (int)A2;
    x->owner = (A2 > 0 && m->current) ? m->current->uid : 0;
    strncpy(x->name, name, 31);
    { static int lg = 0; if (lg++ < 24) machine_log(m, "[hle] CreateMutex '%s' attr=%x init=%d -> %x\n", name, A1, (int)A2, x->uid); }
    RET(x->uid);
  }
  case H_sceKernelDeleteMutex: {
    for (int i = 0; i < HOST_MAX_MUTEX; i++) if (m->mutex[i].used && m->mutex[i].uid == (int)A0) {
      int uid = m->mutex[i].uid;
      for (int k = 0; k < HOST_MAX_THREADS; k++) if (m->th[k].used && m->th[k].status == TH_BLOCKED && m->th[k].wait_kind == W_LWMUTEX && m->th[k].wait_obj == uid) { m->th[k].status = TH_READY; m->th[k].wait_kind = W_NONE; }
      m->mutex[i].used = 0; RET(0);
    }
    RET(KERR_NOTFOUND);
  }
  case H_sceKernelLockMutexCB:
  case H_sceKernelTryLockMutex: {
    int cb = (id == H_sceKernelLockMutexCB);
    if (cb) run_pending_callbacks(m);
    int uid = (int)A0; int count = (int)A1; if (count <= 0) count = 1;
    HostMutex* x = NULL;
    for (int i = 0; i < HOST_MAX_MUTEX; i++) if (m->mutex[i].used && m->mutex[i].uid == uid) { x = &m->mutex[i]; break; }
    if (!x) RET(KERR_NOTFOUND);
    int self = m->current ? m->current->uid : 0;
    for (;;) {
      if (x->owner == 0) { x->owner = self; x->level = count; RET(0); }
      if (x->owner == self) {
        if (!(x->attr & 0x200)) RET(0x800201CF);
        x->level += count; RET(0);
      }
      if (!cb) RET(0x800201C8); /* try-lock failed */
      block_thread(m, W_LWMUTEX, uid, 0, 0, 0);
      if (m->stop) RET(0);
    }
  }
  case H_sceKernelUnlockMutex: {
    int uid = (int)A0; int count = (int)A1; if (count <= 0) count = 1;
    HostMutex* x = NULL;
    for (int i = 0; i < HOST_MAX_MUTEX; i++) if (m->mutex[i].used && m->mutex[i].uid == uid) { x = &m->mutex[i]; break; }
    if (!x) RET(KERR_NOTFOUND);
    int self = m->current ? m->current->uid : 0;
    if (x->owner != self) RET(0x800201CC);
    x->level -= count;
    if (x->level <= 0) { x->level = 0; x->owner = 0; machine_yield_if_preempted(m); }
    RET(0);
  }
  case H_sceKernelDeleteCallback: {
    for (int i = 0; i < HOST_MAX_CB; i++) if (m->cb[i].used && m->cb[i].uid == (int)A0) { m->cb[i].used = 0; RET(0); }
    RET(KERR_NOTFOUND);
  }
  case H_sceKernelCheckCallback: RET(0);
  case H_sceKernelGetThreadExitStatus: {
    if (A1) wr32(m, A1, 0);
    for (int i = 0; i < HOST_MAX_THREADS; i++) if (m->th[i].used && m->th[i].uid == (int)A0) RET(0);
    RET(KERR_NOTFOUND);
  }
  case H_sceKernelSuspendThread: RET(0);
  case H_sceKernelResumeThread: {
    for (int i = 0; i < HOST_MAX_THREADS; i++) if (m->th[i].used && m->th[i].uid == (int)A0) {
      if (m->th[i].status == TH_BLOCKED && m->th[i].wait_kind == W_SLEEP) { m->th[i].sleeps = 0; m->th[i].status = TH_READY; }
      RET(0);
    }
    RET(KERR_NOTFOUND);
  }
  case H_sceKernelTerminateThread: {
    for (int i = 0; i < HOST_MAX_THREADS; i++) if (m->th[i].used && m->th[i].uid == (int)A0) {
      machine_log(m, "[hle] TerminateThread %x (self=%d)\n", (int)A0, m->current && m->th[i].uid == m->current->uid);
      if (!(m->current && m->th[i].uid == m->current->uid)) { m->th[i].status = TH_DEAD; m->th[i].exit_code = A1; }
      RET(0);
    }
    RET(KERR_NOTFOUND);
  }

  /* ======================= Kernel_Library ======================= */
  case H_sceKernelCpuSuspendIntr: RET(1);
  case H_sceKernelCpuResumeIntr: RET(0);
  case H_sceKernelGetThreadId: RET(m->current ? m->current->uid : 0);
  case H_sceKernelMemset: {
    uint32_t dst = A0, val = A1, n = A2;
    if (n && n < 0x08000000u) memset(gptr(m, dst), (int)(val & 0xff), n);
    RET(dst);
  }
  case H_sceKernelSetCompiledSdkVersion: RET(0);
  case H_sceKernelMemcpy: {
    uint32_t dst = A0, src = A1, n = A2;
    if (n && n < 0x08000000u) memmove(gptr(m, dst), gptr(m, src), n);
    RET(dst);
  }

  /* ======================= SysMemUserForUser ======================= */
  case H_sceKernelAllocPartitionMemory: {
    uint32_t uid = machine_alloc_block(m, (int)A2, A3, T0);
    RET(uid);
  }
  case H_sceKernelFreePartitionMemory: {
    for (int i = 0; i < HOST_MAX_MEM; i++) if (m->memblocks[i].used && m->memblocks[i].uid == (int)A0) { m->memblocks[i].used = 0; RET(0); }
    RET(0);
  }
  case H_sceKernelGetBlockHeadAddr: {
    for (int i = 0; i < HOST_MAX_MEM; i++) if (m->memblocks[i].used && m->memblocks[i].uid == (int)A0) RET(m->memblocks[i].addr);
    RET(0);
  }
  case H_sceKernelPrintf: {
    char fmt[256]; gstr(m, A0, fmt, sizeof fmt);
    machine_log(m, "[guest printf] %s\n", fmt);
    RET(0);
  }
  case H_sceKernelSetCompilerVersion:
  case H_SysMemUserForUser_nid_1b4217bc: RET(0);

  /* ======================= ModuleMgr ======================= */
  case H_sceKernelLoadModule: {
    char p[256]; gstr(m, A0, p, sizeof p);
    machine_log(m, "[hle] LoadModule '%s' flags=%x\n", p, A1);
    static int modseq = 0x300;
    RET(++modseq);
  }
  case H_ModuleMgrForUser_nid_8f2df740:
  case H_sceKernelGetModuleId:
  case H_sceKernelStartModule:
  case H_sceKernelStopModule:
  case H_sceKernelUnloadModule: {
    if (id == H_sceKernelStartModule && A3) wr32(m, A3, 0);
    RET(0);
  }
  case H_sceKernelGetModuleIdByAddress: RET(0);

  /* ======================= LoadExec / Stdio ======================= */
  case H_sceKernelExitGame: machine_log(m, "[hle] sceKernelExitGame\n"); machine_stop(m, 0); RET(0);
  case H_sceKernelRegisterExitCallback: RET(0);
  case H_sceKernelStdin: RET(0);
  case H_sceKernelStdout: RET(1);
  case H_sceKernelStderr: RET(2);

  /* ======================= IoFileMgrForUser ======================= */
  case H_sceIoOpen: {
    char p[512]; gstr(m, A0, p, sizeof p);
    int32_t fd = io_open_p(m, p, A1, A2);
    machine_log(m, "[io] open '%s' flags=%x -> %d\n", p, A1, fd);
    RET(fd);
  }
  case H_sceIoClose: {
    if (redir_get((int)A0)) { redir_close_fd((int)A0); RET(0); }
    int32_t r = hashi_psp_io_close(m->io, (int)A0);
    RET(r);
  }
  case H_sceIoRead: {
    uint32_t fd = A0, buf = A1, n = A2;
    if (n > 0x04000000u) RET(0x80010016);
    RedirFile* rf = redir_get((int)fd);
    if (rf) {
      size_t got = fread(gptr(m, buf), 1, n, rf->f);
      static int rdlog = 0; if (rdlog++ < 120) machine_log(m, "[io] redirect read fd=%u buf=%08x n=%u -> %zu\n", fd, buf, n, got);
      RET((int64_t)got);
    }
    int kind = hashi_psp_io_fd_kind(m->io, (int)fd);
    int64_t r = hashi_psp_io_read(m->io, (int)fd, gptr(m, buf), n, NULL);
    { static int rdlog2 = 0; if (rdlog2++ < 12) machine_log(m, "[io] read fd=%u kind=%d buf=%08x n=%u -> %lld\n", fd, kind, buf, n, (long long)r); }
    RET(r);
  }
  case H_sceIoWrite: {
    uint32_t fd = A0, buf = A1, n = A2;
    int64_t r = hashi_psp_io_write(m->io, (int)fd, gptr(m, buf), n, NULL);
    RET(r);
  }
  case H_sceIoLseek: {
    int64_t off = (int64_t)((uint64_t)A2 | ((uint64_t)A3 << 32));
    RedirFile* rf0 = redir_get((int)A0);
    if (rf0) {
      int whence = (int)T0 == 0 ? SEEK_SET : ((int)T0 == 1 ? SEEK_CUR : SEEK_END);
      int64_t pos = off < 0 ? (int64_t)(rf0->size + off) : off;
      if (T0 == 1) pos = (int64_t)ftello(rf0->f) + off;
      fseeko(rf0->f, pos, whence == SEEK_END ? SEEK_END : SEEK_SET);
      int64_t rp = (int64_t)ftello(rf0->f);
      RET64(rp);
    }
    int64_t r = hashi_psp_io_lseek(m->io, (int)A0, off, (int)T0);
    machine_log(m, "[io] lseek ra=%08x args=%08x,%08x,%08x,%08x kind=%d off=%lld whence=%u -> %lld\n", c->r[31], A0, A1, A2, A3, hashi_psp_io_fd_kind(m->io, (int)A0), (long long)off, T0, (long long)r);
    RET64(r);
  }
  case H_sceIoGetstat: {
    char p[512]; gstr(m, A0, p, sizeof p); norm_path(p);
    uint8_t st[128]; memset(st, 0, sizeof st);
    int32_t r = hashi_psp_io_getstat(m->io, p, st);
    if (r < 0) {
      char up[512]; strncpy(up, p, sizeof up - 1); up[sizeof up - 1] = 0; for (char* s = up; *s; s++) if (*s >= 'a' && *s <= 'z') *s -= 32;
      r = hashi_psp_io_getstat(m->io, up, st);
    }
    if (r == 0 && A1) memcpy(gptr(m, A1), st, 88);
    RET(r);
  }
  case H_sceIoRename: {
    char po[512], pn[512]; gstr(m, A0, po, sizeof po); gstr(m, A1, pn, sizeof pn); norm_path(po); norm_path(pn);
    int32_t r = hashi_psp_io_rename(m->io, po, pn);
    machine_log(m, "[io] rename '%s' -> '%s' = %d\n", po, pn, r);
    RET(r);
  }
  case H_sceIoMkdir: {
    char p[512]; gstr(m, A0, p, sizeof p); norm_path(p);
    int32_t r = hashi_psp_io_mkdir(m->io, p);
    machine_log(m, "[io] mkdir '%s' mode=%x -> %d\n", p, A1, r);
    RET(r);
  }
  case H_sceIoDopen: {
    char p[512]; gstr(m, A0, p, sizeof p); norm_path(p);
    int32_t fd = hashi_psp_io_dopen(m->io, p);
    if (fd < 0) { char up[512]; strncpy(up, p, sizeof up - 1); up[sizeof up - 1] = 0; for (char* s = up; *s; s++) if (*s >= 'a' && *s <= 'z') *s -= 32; fd = hashi_psp_io_dopen(m->io, up); }
    machine_log(m, "[io] dopen '%s' -> %d\n", p, fd);
    RET(fd);
  }
  case H_sceIoDread: {
    if (!A1) RET(0x80010016);
    memset(gptr(m, A1), 0, 352);
    int32_t r = hashi_psp_io_dread(m->io, (int)A0, gptr(m, A1));
    RET(r);
  }
  case H_sceIoDclose: RET(hashi_psp_io_close(m->io, (int)A0));
  case H_sceIoChangeAsyncPriority: RET(0);
  case H_sceIoDevctl: {
    /* (device, cmd, indata, inlen, outdata, outlen). Memory-stick commands
     * answer from the host store (OutRun stem behaviour). */
    uint32_t cmd = A1, in = A2, out = T0;
    char dev[32]; gstr(m, A0, dev, sizeof dev);
    { static int lg = 0; if (lg++ < 20) machine_log(m, "[io] devctl '%s' cmd=%08x in=%08x inlen=%u out=%08x outlen=%u\n", dev, cmd, in, A3, out, c->r[9]); }
    if (cmd == 0x02425823u) { if (out) wr32(m, out, 1); RET(0); }   /* MS inserted: yes */
    if (cmd == 0x02415821u) RET(0);                                  /* register insert/eject callback */
    if (cmd == 0x02425818u) {                                        /* free space of the stick */
      uint32_t st = in ? rd32(m, in) : 0;
      struct statvfs fs; uint64_t freeb = 0;
      if (!statvfs(m->memstick_root, &fs)) freeb = (uint64_t)fs.f_bavail * fs.f_frsize;
      if (freeb > (64ull << 20)) freeb = 64ull << 20;
      const uint32_t sector = 0x200, per = 0x40;
      const uint32_t clusters = (uint32_t)((64ull << 20) / (sector * per));
      const uint32_t freec = (uint32_t)(freeb / (sector * per));
      if (st) { wr32(m, st, clusters); wr32(m, st + 4, freec); wr32(m, st + 8, clusters); wr32(m, st + 12, sector); wr32(m, st + 16, per); }
      RET(0);
    }
    RET(0);
  }
  case H_sceIoOpenAsync: {
    char p[512]; gstr(m, A0, p, sizeof p);
    int32_t fd = io_open_p(m, p, A1, A2);
    machine_log(m, "[io] open-async '%s' -> %d\n", p, fd);
    if (fd >= 0 && fd < 128) { async_done[fd] = 1; async_cmd[fd] = 1; async_res[fd] = fd; }
    RET(fd);
  }
  case H_sceIoReadAsync: {
    uint32_t fd = A0, buf = A1, n = A2;
    int64_t r;
    RedirFile* rf = redir_get((int)fd);
    if (rf) r = (int64_t)fread(gptr(m, buf), 1, n, rf->f);
    else r = hashi_psp_io_read(m->io, (int)fd, gptr(m, buf), n, NULL);
    { static int rdlog3 = 0; if (rdlog3++ < 60) machine_log(m, "[io] read-async fd=%u buf=%08x n=%u -> %lld\n", fd, buf, n, (long long)r); }
    if (fd < 128) { async_done[fd] = 1; async_cmd[fd] = 3; async_res[fd] = r; }
    RET(0);
  }
  case H_sceIoLseekAsync: {
    uint32_t fd = A0;
    int64_t off = (int64_t)((uint64_t)A2 | ((uint64_t)A3 << 32));
    RedirFile* rf1 = redir_get((int)fd);
    int64_t r;
    if (rf1) {
      int whence = (int)T0 == 0 ? SEEK_SET : ((int)T0 == 1 ? SEEK_CUR : SEEK_END);
      fseeko(rf1->f, off, whence);
      r = (int64_t)ftello(rf1->f);
    } else r = hashi_psp_io_lseek(m->io, (int)fd, off, (int)T0);
    if (m->hle_trace) machine_log(m, "[io] lseek-async fd=%u off=%lld whence=%u -> %lld\n", fd, (long long)off, T0, (long long)r);
    if (fd < 128) { async_done[fd] = 1; async_cmd[fd] = 5; async_res[fd] = r; }
    RET(0);
  }
  case H_sceIoCloseAsync: {
    uint32_t fd = A0;
    int32_t r;
    if (redir_get((int)fd)) { redir_close_fd((int)fd); r = 0; }
    else r = hashi_psp_io_close(m->io, (int)fd);
    if (fd < 128) { async_done[fd] = 1; async_cmd[fd] = 2; async_res[fd] = r; }
    RET(0);
  }
  case H_sceIoIoctlAsync: {
    uint32_t fd = A0; uint32_t cmd = A1;
    int64_t res = 0;
    machine_log(m, "[io] ioctl-async ra=%08x fd=%u cmd=%08x a2=%08x a3=%08x\n", c->r[31], fd, cmd, A2, A3);
    if (cmd == 0x04100001u) {
      // PGD DRM check: only PGD magic disc files pass; everything else returns EINVAL.
      res = 0x80010016;
      const char* p = NULL;
      if (redir_get((int)fd)) { res = 0; p = g_redir[fd - REDIR_FD_BASE].path; }
      else p = hashi_psp_io_fd_path(m->io, (int)fd);
      HashiPspDiscEntry de;
      if (p && hashi_psp_disc_resolve(m->disc, p, &de) == 0 && !de.is_dir) {
        uint8_t head[16]; int ok = 0;
        if (m->disc->read(m->disc->user, (uint64_t)de.lbn * 2048, head, 16) && head[0] == 0 && head[1] == 'P' && head[2] == 'G' && head[3] == 'D') ok = 1;
        if (ok) res = 0;
      }
      machine_log(m, "[io] ioctl 0x04100001 fd=%u path=%s indata=%08x %08x %08x %08x -> %llx\n", fd, p ? p : "?", A2?rd32(m,A2):0, A2?rd32(m,A2+4):0, A2?rd32(m,A2+8):0, A2?rd32(m,A2+12):0, (unsigned long long)res);
    }
    if (fd < 128) { async_done[fd] = 1; async_cmd[fd] = 6; async_res[fd] = res; }
    RET(0);
  }
  case H_sceIoWaitAsync:
  case H_sceIoWaitAsyncCB: {
    if (id == H_sceIoWaitAsyncCB) run_pending_callbacks(m);
    uint32_t fd = A0, resptr = A1;
    if (fd < 128 && async_done[fd]) {
      if (resptr) { uint64_t v = (uint64_t)async_res[fd]; wr32(m, resptr, (uint32_t)v); wr32(m, resptr + 4, (uint32_t)(v >> 32)); }
      async_done[fd] = 0;
    }
    RET(0);
  }
  case H_sceIoPollAsync: {
    uint32_t fd = A0, resptr = A1;
    if (fd < 128 && async_done[fd]) {
      if (resptr) { uint64_t v = (uint64_t)async_res[fd]; wr32(m, resptr, (uint32_t)v); wr32(m, resptr + 4, (uint32_t)(v >> 32)); }
      async_done[fd] = 0;
      RET(1);
    }
    RET(1);
  }

  /* ======================= UtilsForUser ======================= */
  case H_sceKernelLibcGettimeofday: {
    uint32_t tv = A0;
    if (tv) { wr32(m, tv, (uint32_t)(m->now_us / 1000000u)); wr32(m, tv + 4, (uint32_t)(m->now_us % 1000000u)); }
    if (A1) { wr32(m, A1, 0); wr32(m, A1 + 4, 0); }
    RET(0);
  }
  case H_sceKernelLibcClock: RET((uint32_t)(m->now_us / 1000u));
  case H_sceKernelLibcTime: {
    uint32_t now = 1797465600u + (uint32_t)(m->now_us / 1000000u);
    if (A0) wr32(m, A0, now);
    RET(now);
  }
  case H_sceKernelDcacheWritebackAll:
  case H_sceKernelDcacheWritebackInvalidateAll:
  case H_sceKernelDcacheInvalidateRange:
  case H_sceKernelDcacheWritebackRange: RET(0);

  /* ======================= sceSuspendForUser ======================= */
  case H_sceKernelPowerTick:
  case H_sceKernelPowerLock:
  case H_sceKernelPowerUnlock:
  case H_sceKernelVolatileMemUnlock: RET(0);
  case H_sceKernelVolatileMemTryLock: {
    /* (type, *paddr, *psize) like PPSSPP KernelVolatileMemLock */
    if (A1) wr32(m, A1, 0x08400000u);
    if (A2) wr32(m, A2, 0x00400000u);
    RET(0);
  }
  case H_sceKernelVolatileMemLock: {
    // PSP volatile memory partition: 4 MB at 0x08400000
    if (A1) wr32(m, A1, 0x08400000u);
    if (A2) wr32(m, A2, 0x00400000u);
    machine_log(m, "[hle] VolatileMemLock -> addr=08400000 size=400000\n");
    RET(0);
  }

  /* ======================= scePower ======================= */
  case H_scePowerRegisterCallback: RET(0);
  case H_scePowerUnregisterCallback: RET(0);
  case H_scePowerSetCpuClockFrequency:
  case H_scePowerSetBusClockFrequency: RET(0);
  case H_scePower_nid_469989ad: RET(100); // battery life percent
  case H_scePower_nid_34f9c463: RET(1);   // onboard/charging

  /* ======================= sceCtrl ======================= */
  case H_sceCtrlSetSamplingMode: RET(0);
  case H_sceCtrlSetIdleCancelThreshold: RET(0);
  case H_sceCtrlPeekBufferPositive:
  case H_sceCtrlReadBufferPositive: {
    uint32_t buf = A0; int n = (int)A1;
    if (!buf) RET(0);
    uint32_t btns = input_current(m);
    int lx = m->sample.lx, ly = m->sample.ly;
    if (m->hle_trace && btns) machine_log(m, "[ctrl] ReadBufferPositive buttons=%08x field=%llu\n", btns, (unsigned long long)m->fields);
    for (int i = 0; i < n && i < 4; i++) {
      wr32(m, buf + i * 16, (uint32_t)m->now_us);
      wr32(m, buf + i * 16 + 4, btns);
      wr8(m, buf + i * 16 + 8, (uint8_t)lx); wr8(m, buf + i * 16 + 9, (uint8_t)ly);
    }
    RET(n > 1 ? 1 : n);
  }

  /* ======================= sceDisplay ======================= */
  case H_sceDisplaySetMode: RET(0);
  case H_sceDisplaySetFrameBuf: {
    uint32_t addr = A0, stride = A1, psm = A2;
    ge_set_framebuf(m, addr, stride, psm);
    RET(0);
  }
  case H_sceDisplayGetFramePerSec: {
    union { float f; uint32_t u; } v; v.f = 59.94005f; RET(v.u);
  }
  case H_sceDisplayWaitVblank:
  case H_sceDisplayWaitVblankStart:
  case H_sceDisplayWaitVblankStartCB: {
    if (id == H_sceDisplayWaitVblankStartCB) run_pending_callbacks(m);
    uint64_t f0 = m->fields;
    while (m->fields == f0 && !m->stop) block_thread(m, W_VBLANK, 0, 0, 0, 0);
    RET(0);
  }

  /* ======================= sceGe_user ======================= */
  case H_sceGeEdramGetAddr: RET(0x04000000u);
  case H_sceGeEdramGetSize: RET(0x00200000u);
  case H_sceGeSetCallback: {
    uint32_t p = A0;
    if (p) {
      m->ge_signal_entry = rd32(m, p);
      m->ge_signal_arg = rd32(m, p + 4);
      m->ge_finish_entry = rd32(m, p + 8);
      m->ge_finish_arg = rd32(m, p + 12);
    }
    m->ge_cbid = 0x5000;
    machine_log(m, "[ge] SetCallback sig=%08x(%08x) fin=%08x(%08x)\n", m->ge_signal_entry, m->ge_signal_arg, m->ge_finish_entry, m->ge_finish_arg);
    RET(m->ge_cbid);
  }
  case H_sceGeUnsetCallback: m->ge_cbid = 0xffffffffu; RET(0);
  case H_sceGeListEnQueue:
  case H_sceGeListEnQueueHead: {
    int q = ge_list_enqueue(m, A0, A1, A2);
    if (m->hle_trace || q < 0) machine_log(m, "[ge] Enqueue list=%08x stall=%08x cbid=%x -> q=%d\n", A0, A1, A2, q);
    RET(q);
  }
  case H_sceGeListUpdateStallAddr: {
    int r = ge_list_update_stall(m, A0, A1);
    RET(r);
  }
  case H_sceGeListSync: RET(ge_list_sync(m, A0, A1));
  case H_sceGeDrawSync: ge_drawsync(m); RET(ge_list_sync(m, A0, A1));
  case H_sceGeContinue: ge_continue(m); RET(0);
  case H_sceGeBreak: RET(0);
  case H_sceGeSaveContext: {
    if (A0) { memset(gptr(m, A0), 0, 256); wr32(m, A0, 0x47544358u); }
    RET(0);
  }
  case H_sceGeRestoreContext: RET(0);
  case H_sceGeEdramSetAddrTranslation: RET(0);
  case H_sceGeGetCmd: {
    if (A1) wr32(m, A1, 0);
    RET(0);
  }

  /* ======================= sceAudio ======================= */
  case H_sceAudioChReserve: {
    int ch = (int)A0;
    if (ch < 0) { ch = ge_audio_alloc_channel(m); if (ch < 0) RET(0x80268006); }
    ge_audio_reserve(m, ch, (int)A1, (int)A2);
    machine_log(m, "[audio] ChReserve -> ch=%d samples=%u fmt=%u\n", ch, A1, A2);
    RET(ch);
  }
  case H_sceAudioChRelease: { ge_audio_release(m, (int)A0); RET(0); }
  case H_sceAudioOutputBlocking:
  case H_sceAudioOutputPannedBlocking: {
    int ch = (int)A0;
    /* wait for any previous buffer on this channel to finish (virtual time) */
    for (;;) {
      uint64_t busy = audio_ch_busy_until(m, ch);
      if (!busy || m->stop) break;
      block_thread(m, W_AUDIO, 0, 0, 0, busy);
    }
    if (id == H_sceAudioOutputBlocking) audio_capture(m, ch, A2, 1, (int)A1, (int)A1);
    else audio_capture(m, ch, A3, 1, (int)A1, (int)A2);
    uint64_t us = ge_audio_delay_us(m, ch);
    { static int lg=0; if (lg++<20) machine_log(m, "[audio] OutputBlocking ch=%d samples_used=%d delay_us=%llu\n", ch, ge_audio_samples(m,ch), (unsigned long long)us); }
    if (us) { uint64_t until = m->now_us + us; while (m->now_us < until && !m->stop) block_thread(m, W_AUDIO, 0, 0, 0, until); }
    RET(0);
  }
  case H_sceAudioOutputPanned: {
    int r = audio_capture_nb(m, (int)A0, A3, (int)A1, (int)A2);
    RET(r);
  }
  case H_sceAudioChangeChannelConfig:
    audio_ch_set_format(m, (int)A0, (int)A1);
    RET(0);
  case H_sceAudioChangeChannelVolume:
    audio_ch_set_volume(m, (int)A0, (int)A1, (int)A2);
    RET(0);
  case H_sceAudioGetChannelRestLength: RET(audio_ch_rest_length(m, (int)A0));
  case H_sceAudioSetChannelDataLen: {
    ge_audio_set_len(m, (int)A0, (int)A1);
    { static int lg = 0; if (lg++ < 8) machine_log(m, "[audio] SetChannelDataLen ch=%u len=%u\n", A0, A1); }
    RET(0);
  }

  /* ======================= sceSasCore (real mixer in host/sas.c) ======================= */
  case H___sceSasInit: RET(sas_init(m, A0, (int)A1, (int)A2, (int)A3, (int)T0));
  case H___sceSasCore: sas_core(m, A0, A1); RET(0);
  case H___sceSasCoreWithMix: sas_core_with_mix(m, A0, A1, (int)A2, (int)A3); RET(0);
  case H___sceSasSetVoice: {
    int r = sas_set_voice(m, A0, (int)A1, A2, (int)A3, (int)T0);
    { static int lg = 0; if (lg++ < 40) machine_log(m, "[sas] SetVoice v=%u vag=%08x size=%u loop=%u -> %d\n", A1, A2, A3, T0, r); }
    RET(r);
  }
  case H___sceSasSetVoicePCM: RET(sas_set_voice_pcm(m, A0, (int)A1, A2, (int)A3, (int)T0));
  case H___sceSasSetPitch: RET(sas_set_pitch(m, A0, (int)A1, (int)A2));
  case H___sceSasSetVolume: RET(sas_set_volume(m, A0, (int)A1, (int)A2, (int)A3, (int)T0, (int)T1));
  case H___sceSasSetADSR: RET(sas_set_adsr(m, A0, (int)A1, (int)A2, (int)A3, (int)T0, (int)T1, (int)c->r[12]));
  case H___sceSasSetADSRmode: RET(sas_set_adsr_mode(m, A0, (int)A1, (int)A2, (int)A3, (int)T0, (int)T1, (int)c->r[12]));
  case H___sceSasSetSimpleADSR: RET(sas_set_simple_adsr(m, A0, (int)A1, A2, A3));
  case H___sceSasSetKeyOn: {
    int r = sas_key_on(m, A0, (int)A1);
    { static int lg = 0; if (lg++ < 40) machine_log(m, "[sas] KeyOn v=%u -> %08x\n", A1, (uint32_t)r); }
    RET(r);
  }
  case H___sceSasSetKeyOff: RET(sas_key_off(m, A0, (int)A1));
  case H___sceSasSetNoise: RET(sas_set_noise(m, A0, (int)A1, (int)A2));
  case H___sceSasSetSL: RET(sas_set_sl(m, A0, (int)A1, (int)A2));
  case H___sceSasSetPause: RET(sas_set_pause(m, A0, A1, (int)A2));
  case H___sceSasSetGrain: RET(sas_set_grain(m, A0, (int)A1));
  case H___sceSasSetOutputmode: RET(sas_set_output_mode(m, A0, (int)A1));
  case H___sceSasRevType: RET(sas_rev_type(m, A0, (int)A1));
  case H___sceSasRevParam: RET(sas_rev_param(m, A0, (int)A1, (int)A2));
  case H___sceSasRevVON: RET(sas_rev_von(m, A0, (int)A1, (int)A2));
  case H___sceSasRevEVOL: RET(sas_rev_evol(m, A0, (int)A1, (int)A2));
  case H___sceSasGetGrain: RET(sas_get_grain(m, A0));
  case H___sceSasGetOutputmode: RET(sas_get_output_mode(m, A0));
  case H___sceSasGetEnvelopeHeight: RET(sas_get_envelope_height(m, A0, (int)A1));
  case H___sceSasGetAllEnvelopeHeights: {
    for (int i = 0; i < 32; i++) wr32(m, A1 + (uint32_t)i * 4, (uint32_t)sas_get_envelope_height(m, A0, i));
    RET(0);
  }
  case H___sceSasGetPauseFlag: RET(sas_get_pause_flag(m, A0));
  case H___sceSasGetEndFlag: RET(sas_get_end_flag(m, A0));

  /* ======================= sceUmdUser ======================= */
  case H_sceUmdCheckMedium: RET(1);
  case H_sceUmdGetDriveStat: RET(0x32);
  case H_sceUmdWaitDriveStat:
  case H_sceUmdWaitDriveStatCB: RET(0x32);
  case H_sceUmdGetErrorStat: RET(0);
  case H_sceUmdDeactivate: RET(0);
  case H_sceUmdUnRegisterUMDCallBack: RET(0);
  case H_sceUmdActivate: RET(0);
  case H_sceUmdRegisterUMDCallBack: {
    machine_log(m, "[hle] UmdRegisterUMDCallBack %x\n", A0);
    if (m->io) hashi_psp_io_set_umd_cb(m->io, A0);
    RET(0);
  }

  /* ======================= sceAtrac3plus ======================= */
  case H_sceAtracSetDataAndGetID: { RET(atrac_set_data(m, A0, A1)); }
  case H_sceAtracGetStreamDataInfo: { RET(atrac_stream_info(m, A0, A1, A2, A3)); }
  case H_sceAtracAddStreamData: { RET(atrac_add_stream(m, A0, A1)); }
  case H_sceAtracDecodeData: { RET(atrac_decode(m, A0, A1, A2, A3, T0)); }
  case H_sceAtracGetRemainFrame: { int32_t rv=(int32_t)atrac_remain(m, A0); if (A1) wr32(m, A1, (uint32_t)rv); { static int lg=0; if (lg++<30) machine_log(m, "[atrac] GetRemainFrame id=%u -> %d\n", A0, rv); } RET(0); }
  case H_sceAtracGetSecondBufferInfo: { if (A1) wr32(m, A1, 0); if (A2) wr32(m, A2, 0); RET(0); }
  case H_sceAtracSetSecondBuffer: RET(0);
  case H_sceAtracSetLoopNum: {
    if (A0 < 8 && at_st[A0].used) { if (!at_st[A0].hasloop) { machine_log(m, "[atrac] SetLoopNum id=%u -> NO_LOOP\n", A0); RET(0x80630021); } at_st[A0].loopnum = A1; RET(0); }
    RET(0x80630005);
  }
  case H_sceAtracGetLoopStatus: {
    if (A0 < 8 && at_st[A0].used) { if (A1) wr32(m, A1, at_st[A0].loopnum); if (A2) wr32(m, A2, at_st[A0].hasloop); { static int lg=0; if (lg++<20) machine_log(m, "[atrac] GetLoopStatus id=%u loopnum=%u hasloop=%u\n", A0, at_st[A0].loopnum, at_st[A0].hasloop); } RET(0); }
    RET(0x80630005);
  }
  case H_sceAtracReleaseAtracID: {
    if (A0 < 8) {
      if (at_st[A0].dec) atrac_decoder_free(at_st[A0].dec);
      free(at_st[A0].decbuf);
      memset(&at_st[A0], 0, sizeof at_st[A0]);
    }
    RET(0);
  }
  case H_sceAtrac3plus_nid_eca32a99: { static int lg=0; if (lg++<30) machine_log(m, "[atrac] IsSecondBufferNeeded id=%u -> 0\n", A0); RET(0); }
  case H_sceAtracGetBufferInfoForResetting: {
    if (A0 >= 8 || !at_st[A0].used) RET(0x80630005);
    AtState* st = &at_st[A0];
    if (A1) { wr32(m, A1, st->srcbuf); wr32(m, A1 + 4, st->vdec); }
    RET(0);
  }
  case H_sceAtracResetPlayPosition: {
    if (A0 >= 8 || !at_st[A0].used) RET(0x80630005);
    AtState* st = &at_st[A0];
    uint32_t sample = A1;
    st->sample = sample; st->done = 0;
    uint32_t fr = (sample + st->delay) / (st->spf ? st->spf : 1);
    st->vdec = st->dataoff + fr * st->frame;
    if (st->stream) { st->loaded = st->vdec; st->filepos = st->vdec; }
    { static int lg = 0; if (lg++ < 20) machine_log(m, "[atrac] ResetPlayPosition id=%u sample=%u vdec=%u\n", A0, sample, st->vdec); }
    RET(0);
  }
  case H_sceAtracGetNextDecodePosition: {
    if (A0 >= 8 || !at_st[A0].used) RET(0x80630005);
    if (A1) wr32(m, A1, at_st[A0].vdec);
    RET(0);
  }
  case H_sceAtracGetInternalErrorInfo: {
    if (A1) { memset(gptr(m, A1), 0, 16); wr32(m, A1, 0xffffffffu); }
    RET(0);
  }

  /* ======================= sceMpeg (real demux/decode in host/mpeg.c, from our Outrun stem) ======================= */
  case H_sceMpegInit: RET(0);
  case H_sceMpegFinish: RET(0);
  case H_sceMpegQueryMemSize: RET(mpeg_query_mem_size());
  case H_sceMpegRingbufferQueryMemSize: RET(mpeg_ring_query_mem_size(A0));
  case H_sceMpegRingbufferConstruct: RET(mpeg_ring_construct(m, A0, A1, A2, A3, T0, c->r[9]));
  case H_sceMpegRingbufferDestruct: RET(0);
  case H_sceMpegRingbufferPut: RET(mpeg_ring_put(m, c, A0, A1, A2));
  case H_sceMpegRingbufferAvailableSize: RET(mpeg_ring_available(m, A0));
  case H_sceMpegCreate: RET(mpeg_create(m, A0, A1, A2, A3, T0));
  case H_sceMpegDelete: RET(mpeg_delete(m, A0));
  case H_sceMpegRegistStream: RET(mpeg_regist_stream(m, A0, A1, A2));
  case H_sceMpegUnRegistStream: RET(mpeg_unregist_stream(m, A0, A1));
  case H_sceMpegFlushAllStream: RET(mpeg_flush_all(m, A0));
  case H_sceMpegMallocAvcEsBuf: RET(1);
  case H_sceMpegFreeAvcEsBuf: RET(0);
  case H_sceMpegQueryStreamSize: RET(mpeg_query_stream_size(m, A0, A1));
  case H_sceMpegQueryStreamOffset: RET(mpeg_query_stream_offset(m, A0, A1, A2));
  case H_sceMpegQueryAtracEsSize: RET(mpeg_atrac_es_size(m, A0, A1, A2));
  case H_sceMpegInitAu: RET(mpeg_init_au(m, A0, A1, A2));
  case H_sceMpegGetAvcAu: RET(mpeg_get_avc_au(m, A0, A1, A2, A3));
  case H_sceMpegGetAtracAu: RET(mpeg_get_atrac_au(m, A0, A1, A2, A3));
  case H_sceMpegAvcDecode: RET(mpeg_avc_decode(m, A0, A1, A2, A3, T0));
  case H_sceMpegAvcDecodeMode: RET(mpeg_avc_decode_mode(m, A0, A1));
  case H_sceMpegAvcDecodeStop: { if (A3) wr32(m, A3, 0); RET(0); }
  case H_sceMpegAtracDecode: RET(mpeg_atrac_decode(m, A0, A1, A2, A3));

  /* ======================= sceUtility ======================= */
  case H_sceUtilityLoadModule:
  case H_sceUtilityUnloadModule: RET(0);
  case H_sceUtilityGetSystemParamInt: {
    uint32_t out = A1; int val = 0;
    if (A0 == 1) val = 0;        // adhoc channel
    else if (A0 == 3) val = 1;   // date format MMDDYYYY
    else if (A0 == 8) val = 1;   // language: English
    else if (A0 == 9) val = 1;   // button confirm: cross
    if (out) wr32(m, out, (uint32_t)val);
    RET(0);
  }
  case H_sceUtilityGetSystemParamString: {
    const char* s = (A0 == 1) ? "Nimbus" : "en";
    if (A1 && A2) { strncpy((char*)gptr(m, A1), s, A2 - 1); ((char*)gptr(m, A1))[A2 - 1] = 0; }
    RET(0);
  }
  case H_sceUtilitySavedataInitStart: {
    char game[16], save[24], file[16];
    uint32_t p = A0;
    sav_state.status = 1; sav_state.polls = 0; sav_state.updates = 0; sav_state.wait = 0; sav_state.params = p;
    sav_state.mode = rd32(m, p + 0x30);
    gstr(m, p + 0x3C, game, 13); gstr(m, p + 0x4C, save, 20); gstr(m, p + 0x64, file, 13);
    machine_log(m, "[savedata] InitStart mode=%u game='%s' save='%s' file='%s' dataBuf=%08x bufSize=%x dataSize=%x\n",
                sav_state.mode, game, save, file, rd32(m, p + 0x74), rd32(m, p + 0x78), rd32(m, p + 0x7C));
    RET(0);
  }
  case H_sceUtilitySavedataGetStatus: {
    if (sav_state.status == 1) { sav_state.polls++; if (sav_state.polls >= 2) { sav_state.status = 2; sav_state.polls = 0; } }
    else if (sav_state.status == 4) { sav_state.polls++; if (sav_state.polls >= 2) { sav_state.status = 0; sav_state.polls = 0; } }
    RET(sav_state.status);
  }
  case H_sceUtilitySavedataUpdate: {
    if (sav_state.status == 2) {
      sav_state.updates++;
      if (sav_state.updates >= 2) {
        if (sav_state.mode == 4) {
          /* LISTLOAD: the guest shows its own slot dialog during VISIBLE
           * and confirms with CROSS; only then resolve + read. Fall back
           * to auto-resolve after ~20 s so a guest that never confirms
           * cannot deadlock. */
          uint32_t btns = input_current(m);
          sav_state.wait++;
          if ((btns & 0x4000u) || sav_state.wait > 1200) {
            sav_do_operation(m);
            sav_state.status = 3;
          }
        } else {
          sav_do_operation(m);
          sav_state.status = 3;
        }
      }
    }
    RET(0);
  }
  case H_sceUtilitySavedataShutdownStart: {
    if (sav_state.status == 3 || sav_state.status == 0) { sav_state.status = 4; sav_state.polls = 0; }
    RET(0);
  }
  case H_sceUtilityOskInitStart: {
    osk_status = 1; osk_polls = 0; osk_updates = 0; osk_params = A0;
    uint32_t cnt = A0 ? rd32(m, A0 + 0x30) : 0, dat = A0 ? rd32(m, A0 + 0x34) : 0;
    machine_log(m, "[osk] InitStart params=%08x size=%x count=%u data=%08x\n", A0, A0 ? rd32(m, A0) : 0, cnt, dat);
    for (uint32_t i = 0; i < cnt && i < 4; i++) {
      uint32_t e = dat + i * 0x34;
      machine_log(m, "[osk] field %u lang=%08x type=%08x lines=%u desc=%08x in=%08x outlen=%u out=%08x limit=%u result=%u\n", i,
        rd32(m,e+8), rd32(m,e+0x10), rd32(m,e+0x14), rd32(m,e+0x1c), rd32(m,e+0x20), rd32(m,e+0x24), rd32(m,e+0x28), rd32(m,e+0x30), rd32(m,e+0x2c));
    }
    RET(0);
  }
  case H_sceUtilityOskGetStatus: {
    if (osk_status == 1) { osk_polls++; if (osk_polls >= 2) { osk_status = 2; osk_polls = 0; } }
    else if (osk_status == 4) { osk_polls++; if (osk_polls >= 2) { osk_status = 0; osk_polls = 0; } }
    { static int lg=0; if (lg++<20) machine_log(m, "[osk] GetStatus -> %d\n", osk_status); }
    RET(osk_status);
  }
  case H_sceUtilityOskUpdate: {
    if (osk_status == 2) {
      osk_updates++;
      if (osk_updates >= 2) {
        uint32_t cnt = rd32(m, osk_params + 0x30), dat = rd32(m, osk_params + 0x34);
        const char* name = "Nimbus";
        uint32_t n = (uint32_t)strlen(name);
        for (uint32_t i = 0; i < cnt && i < 16; i++) {
          uint32_t e = dat + i * 0x34;
          uint32_t outlen = rd32(m, e + 0x24), out = rd32(m, e + 0x28), limit = rd32(m, e + 0x30);
          uint32_t maxc = outlen ? outlen : limit;
          if (maxc > 128) maxc = 128;
          if (out && maxc > 0) {
            uint32_t k = n; if (k > maxc - 1) k = maxc - 1;
            for (uint32_t j = 0; j <= k; j++) { uint16_t ch = j < k ? (uint16_t)(uint8_t)name[j] : 0; wr16(m, out + j * 2, ch); }
            wr32(m, e + 0x24, k);
          }
          wr32(m, e + 0x2c, 2); // RESULT_CHANGED
        }
        wr32(m, osk_params + 0x1c, 0);
        machine_log(m, "[osk] completed with name '%s'\n", name);
        osk_status = 3;
      }
    }
    RET(0);
  }
  case H_sceUtilityOskShutdownStart: {
    machine_log(m, "[osk] ShutdownStart (status %d)\n", osk_status);
    if (osk_status == 3 || osk_status == 0) { osk_status = 4; osk_polls = 0; }
    RET(0);
  }
  case H_sceUtilityMsgDialogInitStart:
  case H_sceUtilityMsgDialogUpdate:
  case H_sceUtilityMsgDialogGetStatus:
  case H_sceUtilityMsgDialogShutdownStart:
  case H_sceUtilityNetconfInitStart:
  case H_sceUtilityNetconfUpdate:
  case H_sceUtilityNetconfGetStatus:
  case H_sceUtilityNetconfShutdownStart:
  case H_sceUtility_nid_0251b134:
  case H_sceUtility_nid_24ac31eb:
  case H_sceUtility_nid_32e32dcb:
  case H_sceUtility_nid_4aecd179:
  case H_sceUtility_nid_86a03a27:
  case H_sceUtility_nid_ab083ea9:
  case H_sceUtility_nid_b57e95d9:
  case H_sceUtility_nid_d81957b7:
  case H_sceUtility_nid_f9e0008c: RET(0);

  /* ======================= misc services ======================= */
  case H_sceRtcGetCurrentClockLocalTime: {
    uint32_t p = A0;
    if (p) {
      wr16(m, p, 2026); wr16(m, p + 2, 12); wr16(m, p + 4, 17);
      wr16(m, p + 6, 1); wr16(m, p + 8, 30); wr16(m, p + 10, 0);
      wr32(m, p + 12, 0);
    }
    RET(0);
  }
  case H_sceRtcGetTime_t: {
    uint32_t now = 1797465600u + (uint32_t)(m->now_us / 1000000u);
    if (A0) wr32(m, A0, now);
    RET(now);
  }
  case H_sceRtcGetCurrentTick: {
    uint64_t tick = (uint64_t)62135596800000000ull / 1000ull + m->now_us;
    if (A0) { wr32(m, A0, (uint32_t)tick); wr32(m, A0 + 4, (uint32_t)(tick >> 32)); }
    RET(0);
  }
  case H_sceImposeSetLanguageMode: RET(0);
  case H_sceNetInit:
  case H_sceNetTerm:
  case H_sceNetAdhocInit:
  case H_sceNetAdhocTerm:
  case H_sceNetAdhocPdpCreate:
  case H_sceNetAdhocPdpDelete:
  case H_sceNetAdhocPdpSend:
  case H_sceNetAdhocPdpRecv:
  case H_sceNetAdhocctlInit:
  case H_sceNetAdhocctlTerm:
  case H_sceNetAdhocctlAddHandler:
  case H_sceNetAdhocctlDisconnect:
  case H_sceNetAdhocctlGetState:
  case H_sceNetAdhocctlGetParameter:
  case H_sceNetAdhocMatchingInit:
  case H_sceNetAdhocMatchingTerm:
  case H_sceNetAdhocMatchingCreate:
  case H_sceNetAdhocMatchingDelete:
  case H_sceNetAdhocMatchingStart:
  case H_sceNetAdhocMatchingStop:
  case H_sceNetAdhocMatchingSelectTarget:
  case H_sceNetAdhocMatchingCancelTargetWithOpt:
  case H_sceNetAdhocMatchingSetHelloOpt:
  case H_sceNetAdhocMatchingSendData:
  case H_sceNetAdhocctlScan:
  case H_sceNetAdhocctlConnect:
  case H_sceNetAdhocctlJoin:
  case H_sceNetAdhocctlCreate:
  case H_sceNetAdhocctlDelHandler:
  case H_sceNetAdhocctlGetScanInfo:
  case H_sceNetAdhocMatching_nid_ea3c6108: RET(0);
  case H_sceNetAdhocPollSocket: {
    if (A1) wr32(m, A1, 0);
    if (A2) wr32(m, A2, 0);
    if (A3) wr32(m, A3, 0);
    RET(0);
  }
  case H_sceWlanGetSwitchState: {
    if (A0) wr32(m, A0, 1);
    RET(0);
  }
  case H_sceNetGetLocalEtherAddr:
  case H_sceWlanGetEtherAddr: {
    if (A0) { uint8_t mac[6] = {0x02, 0x4e, 0x49, 0x4d, 0x42, 0x55}; memcpy(gptr(m, A0), mac, 6); }
    RET(0);
  }
  case H_sceNetEtherNtostr: {
    if (A1) snprintf((char*)gptr(m, A1), 32, "02:4e:49:4d:42:55");
    RET(0);
  }
  case H_sceNetAdhocctlGetPeerList:
  case H_sceNetAdhocctlGetPeerInfo:
  case H_sceNetAdhocctlGetNameByAddr: RET(0);

  /* sceLibFont stubs */
  case H_sceFontNewLib: RET(0x09ff0000u);
  case H_sceFontDoneLib:
  case H_sceFontClose: RET(0);
  case H_sceFontOpenUserMemory: RET(0x09ff1000u);
  case H_sceFontOpen: RET(0x09ff1000u);
  case H_sceFontGetNumFontList: RET(1);
  case H_sceFontGetFontList: RET(0);
  case H_sceFontGetFontInfo: RET(0);
  case H_sceFontGetCharGlyphImage_Clip:
  case H_sceFontGetCharGlyphImage: RET(0);
  case H_sceFontSetAltCharacterCode: RET(0);
  case H_sceFontGetCharInfo: RET(0);

  case H_sceDmacMemcpy: {
    uint32_t dst = A0, src = A1, n = A2;
    if (n && n < 0x08000000u) memmove(gptr(m, dst), gptr(m, src), n);
    if (n && (dst & 0x3FFFFFFFu) >= 0x04000000u && (dst & 0x3FFFFFFFu) < 0x04200000u) {
      m->vram_fb_dirty = 1;
      m->vram_fb_addr = dst & 0x3FFFFFFFu;
      m->vram_fb_size = n;
    }
    RET(0);
  }
  case H_scePspNpDrm_user_nid_08d98894:
  case H_scePspNpDrm_user_nid_a1336091: RET(0);

  default:
    machine_log(m, "[hle] UNHANDLED %s.%s nid=%08x args=%08x,%08x,%08x,%08x\n", imp->lib, imp->name, nid, A0, A1, A2, A3);
    RET(0);
  }
}
