#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <errno.h>
#include "host.h"

static HostMachine* GM;
static HostThread* g_starting;
static int g_cursor;
static void fiber_entry(void);

static uint64_t wall_ms(void) {
  struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

void machine_log(HostMachine* m, const char* fmt, ...) {
  va_list ap;
  if (m->logf) { fprintf(m->logf, "[%7llu] ", (unsigned long long)(wall_ms() - m->start_wall_ms)); }
  va_start(ap, fmt);
  if (m->logf) { vfprintf(m->logf, fmt, ap); fflush(m->logf); }
  if (m->verbose && m->logf != stderr) { va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap); }
  va_end(ap);
}

void machine_fatal(HostMachine* m, const char* fmt, ...) {
  va_list ap; va_start(ap, fmt);
  fprintf(stderr, "[FATAL] "); vfprintf(stderr, fmt, ap); fprintf(stderr, "\n");
  va_end(ap);
  if (m->logf) { va_start(ap, fmt); vfprintf(m->logf, fmt, ap); fprintf(m->logf, "\n"); fflush(m->logf); va_end(ap); }
  m->stop = 1; m->stop_code = 9;
}

void machine_stop(HostMachine* m, int code) { m->stop = 1; if (!m->stop_code) m->stop_code = code; }

/* ---------------- fast memory ---------------- */
void machine_init(HostMachine* m) {
  memset(m, 0, sizeof *m);
  GM = m;
  m->fastmem = mmap(NULL, 0x40000000u, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (m->fastmem == MAP_FAILED) { perror("mmap fastmem"); exit(1); }
  m->head.mem_base = m->fastmem;
  m->head.active_overlay = 0;
  if (mprotect(m->fastmem + 0x00010000u, 0x4000u, PROT_READ | PROT_WRITE)) perror("mprotect scratch");
  if (mprotect(m->fastmem + 0x04000000u, 0x200000u, PROT_READ | PROT_WRITE)) perror("mprotect vram");
  if (mprotect(m->fastmem + 0x08000000u, 0x02000000u, PROT_READ | PROT_WRITE)) perror("mprotect ram");
  memset(m->fastmem + 0x04000000u, 0, 0x200000u);
  memset(m->fastmem + 0x08000000u, 0, 0x02000000u);
  m->heap_next = 0x08800000u;
  m->stack_next = 0x0a000000u;
  m->next_uid = 0x100;
  m->next_obj_uid = 0x2000;
  m->next_vblank_us = 16667;
  m->now_us = 0;
  m->start_wall_ms = wall_ms();
  m->scale = 1;
  m->win_w = 960; m->win_h = 544;
  m->start_hud = 1;
  m->volume = 100;
  m->pause_unfocused = 1;
  m->controller.lx = m->controller.ly = 128;
  m->sample.lx = m->sample.ly = 128;
  m->ge_cbid = 0xffffffffu;
}

int machine_load_program(HostMachine* m) {
  m->mod = nimbus_psp_get_module();
  if (!m->mod) return -1;
  m->prog = m->mod->program();
  return m->prog ? 0 : -1;
}

int machine_load_elf(HostMachine* m, const char* path) {
  FILE* f = fopen(path, "rb");
  if (!f) { machine_fatal(m, "cannot open %s", path); return -1; }
  fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
  if (sz < 52 || sz > (64L << 20)) { fclose(f); return -1; }
  uint8_t* d = malloc((size_t)sz);
  if (!d) { fclose(f); return -1; }
  if (fread(d, 1, sz, f) != (size_t)sz) { fclose(f); free(d); return -1; }
  fclose(f);
  if (memcmp(d, "\x7f" "ELF\1\1\1", 7) || d[16] != 2 || d[17] || d[18] != 8 || d[19]) { free(d); return -1; }
  uint32_t phoff = *(const uint32_t*)(d + 28);
  uint16_t phentsize = *(const uint16_t*)(d + 42);
  uint16_t phnum = *(const uint16_t*)(d + 44);
  uint32_t entry = *(const uint32_t*)(d + 24);
  if (entry != m->prog->entry_point || !phnum || phentsize < 32 || (phoff|phentsize) & 3 ||
      (uint64_t)phoff + (uint64_t)phnum * phentsize > (uint64_t)sz) { free(d); return -1; }
  unsigned loaded = 0;
  machine_log(m, "ELF %s entry=%08x phnum=%u\n", path, entry, phnum);
  for (int i = 0; i < phnum; i++) {
    const uint8_t* ph = d + phoff + i * phentsize;
    uint32_t type = *(const uint32_t*)(ph + 0);
    uint32_t off = *(const uint32_t*)(ph + 4);
    uint32_t vaddr = *(const uint32_t*)(ph + 8);
    uint32_t filesz = *(const uint32_t*)(ph + 16);
    uint32_t memsz = *(const uint32_t*)(ph + 20);
    if (type != 1) continue;
    loaded++;
    if (vaddr < 0x08000000u || vaddr >= 0x0a000000u || memsz > 0x0a000000u-vaddr) { machine_fatal(m, "segment outside RAM v=%08x m=%x", vaddr, memsz); free(d); return -1; }
    uint8_t* dst = m->fastmem + (vaddr & 0x3FFFFFFFu);
    if (off > sz || filesz > (uint64_t)sz-off || filesz > memsz) { free(d); return -1; }
    { uint32_t end = (vaddr & 0x3fffffffu) + memsz;
      if (end > m->heap_next) m->heap_next = (end + 255u) & ~255u; }
    memset(dst, 0, memsz);
    if (filesz) memcpy(dst, d + off, filesz);
    machine_log(m, "  LOAD v=%08x off=%x filesz=%x memsz=%x\n", vaddr, off, filesz, memsz);
  }
  free(d);
  return loaded ? 0 : -1;
}

/* ---------------- hashi hashi_psp_io glue ---------------- */
static uint64_t io_now_ns(void* user) { HostMachine* m = user; return m->now_us * 1000ull; }
static void io_umd_notify(void* user, uint32_t cbid, uint32_t arg2) {
  HostMachine* m = user;
  machine_log(m, "[umd] notify cbid=%u arg=%u\n", cbid, arg2);
  if (cbid && cbid != 0xffffffffu) hle_invoke_callback(m, cbid, arg2);
}
static void io_write_stdio(void* user, int fd, const void* data, size_t n) {
  HostMachine* m = user;
  if (m->logf) { fwrite("[stdio] ", 1, 8, m->logf); fwrite(data, 1, n, m->logf); fputc('\n', m->logf); }
}

void machine_open_io(HostMachine* m, const char* iso_path) {
  char err[256] = {0};
  m->disc = hashi_psp_disc_file_open(iso_path, err, sizeof err);
  if (!m->disc) machine_fatal(m, "cannot open ISO %s: %s", iso_path, err);
  char msbase[400]; snprintf(msbase, sizeof msbase, "%s", m->memstick_root[0] ? m->memstick_root : "memstick");
  snprintf(m->memstick_root, sizeof m->memstick_root, "%s/memstick", msbase);
  mkdir(msbase, 0775);
  mkdir(m->memstick_root, 0775);
  char p2[600]; snprintf(p2, sizeof p2, "%s/PSP", m->memstick_root); mkdir(p2, 0775);
  m->hostfs = hashi_psp_hostfs_create(m->memstick_root, 64ull << 20);
  if (!m->hostfs) { machine_fatal(m, "hostfs create failed"); return; }
  HashiPspIoConfig cfg; memset(&cfg, 0, sizeof cfg);
  cfg.disc = *m->disc;
  cfg.ms = hashi_psp_hostfs_iface(m->hostfs);
  cfg.host.user = m;
  cfg.host.now_ns = io_now_ns;
  cfg.host.notify_callback = io_umd_notify;
  cfg.host.write_stdio = io_write_stdio;
  cfg.timing = &hashi_psp_io_default_timing;
  m->io = hashi_psp_io_create(&cfg);
  if (!m->io) machine_fatal(m, "psp_io create failed");
  machine_log(m, "IO ready: disc=%llu bytes, memstick=%s\n", (unsigned long long)m->disc->bytes, m->memstick_root);
}

/* ---------------- memory blocks ---------------- */
uint32_t machine_alloc_block(HostMachine* m, int type, uint32_t size, uint32_t addr) {
  uint32_t aligned = (size + 0x3ffu) & ~0x3ffu;
  if (aligned == 0) aligned = 0x400;
  uint32_t base = 0;
  if (type == 2 && addr >= 0x08800000u && addr + aligned <= 0x0A000000u) { /* exact address */
    base = addr;
  } else if (type == 1 && m->heap_next + aligned <= m->stack_next) {
    /* High: emulate by allocating from the low arena too (we keep stacks at the top) */
    base = m->heap_next; m->heap_next += aligned + 0x10;
  } else {
    if (aligned > m->stack_next || m->heap_next > m->stack_next - aligned) return 0;
    base = m->heap_next; m->heap_next += aligned + 0x10;
  }
  memset(gptr(m, base), 0, aligned);
  int slot = -1;
  for (int i = 0; i < HOST_MAX_MEM; i++) if (!m->memblocks[i].used) { slot = i; break; }
  if (slot < 0) return 0;
  m->memblocks[slot].used = 1;
  m->memblocks[slot].addr = base; m->memblocks[slot].size = aligned;
  m->memblocks[slot].uid = m->next_obj_uid++;
  return m->memblocks[slot].uid;
}

/* ---------------- threads / fibers ---------------- */
static HostThread* cur(void) { return GM->current; }

static void free_slot(HostMachine* m, HostThread* t) {
  if (t->stack) { munmap(t->stack, t->stack_size); t->stack = NULL; }
  if (t->gstack) { munmap(t->gstack, t->gstack_size); t->gstack = NULL; }
}

HostThread* machine_new_thread(HostMachine* m, uint32_t entry, uint32_t arglen, uint32_t argp_guest, int start, uint32_t gp, uint32_t sp) {
  int slot = -1;
  for (int i = 0; i < HOST_MAX_THREADS; i++) if (!m->th[i].used) { slot = i; break; }
  if (slot < 0) { machine_fatal(m, "out of thread slots"); return NULL; }
  HostThread* t = &m->th[slot];
  memset(t, 0, sizeof *t);
  t->used = 1;
  t->uid = m->next_uid++;
  t->entry = entry;
  t->priority = 0x20;
  t->status = TH_READY;
  t->stack_size = 2 * 1024 * 1024;
  t->stack = mmap(NULL, t->stack_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
  if (t->stack == MAP_FAILED) { machine_fatal(m, "thread stack mmap failed"); return NULL; }
  NimbusPspCtx* c = &t->ctx;
  c->mem = m->fastmem;
  c->m = (struct NimbusPspMachine*)m;
  c->pc = entry;
  c->r[28] = gp;
  c->r[29] = sp;
  c->r[31] = NIMBUS_PSP_PC_THREAD_EXIT;
  c->r[4] = arglen;
  c->r[5] = argp_guest;
  c->budget = SLICE_BUDGET;
  c->thread_id = t->uid;
  c->ll_bit = 1;
  getcontext(&t->uc);
  t->uc.uc_stack.ss_sp = t->stack;
  t->uc.uc_stack.ss_size = t->stack_size;
  t->uc.uc_link = NULL;
  makecontext(&t->uc, fiber_entry, 0);
  m->th_count++;
  (void)start;
  return t;
}

static void fiber_entry(void) {
  HostThread* t = g_starting;
  HostMachine* m = GM;
  NimbusPspCtx* c = &t->ctx;
  for (;;) {
    if (m->stop) break;
    if (c->budget <= 0) c->budget = SLICE_BUDGET;
    nimbus_psp_game_dispatch(c);
    uint32_t pc = c->pc;
    if (pc == NIMBUS_PSP_PC_THREAD_EXIT) {
      // thread exit: v0 is exit code
      if (m->hle_trace) machine_log(m, "[thread %x] exited code=%d\n", t->uid, (int)c->r[2]);
      t->exit_code = c->r[2];
      break;
    }
    if (pc == NIMBUS_PSP_PC_CALLBACK_RETURN || pc == NIMBUS_PSP_PC_INTERRUPT_RETURN) {
      // nested callbacks are handled synchronously; reaching a sentinel at this level exits the slice loop
      break;
    }
    if (pc == NIMBUS_PSP_PC_HALT) break;
    // Slice exhausted at a function-return boundary: go through the normal
    // expiry path (vblank advance + scheduler swap) instead of silently
    // refilling here. Silent refill starves every other thread and freezes
    // virtual time when a thread spins through repeated small calls
    // (ULUS10247 main thread does exactly this while polling SAS voices).
    if (c->budget <= 0) nimbus_psp_budget_expired(c);
    // otherwise dispatch next address (e.g. indirect return target)
  }
  if (t->gstack_addr) { hle_free_gstack(m, t->gstack_addr, t->gstack_size); t->gstack_addr = 0; t->gstack_size = 0; }
  t->status = TH_DEAD;
  machine_swap_to_sched(m);
  for (;;) pause();
}

void machine_swap_to_sched(HostMachine* m) {
  swapcontext(&m->current->uc, &m->sched_uc);
}

void machine_yield_if_preempted(HostMachine* m) {
  HostThread* cur = m->current;
  if (!cur || m->stop) return;
  for (int i = 0; i < HOST_MAX_THREADS; i++) {
    HostThread* t = &m->th[i];
    if (t->used && t != cur && t->status == TH_READY && t->priority < cur->priority) {
      machine_swap_to_sched(m);
      return;
    }
  }
}

void machine_delay_us(HostMachine* m, uint64_t us) {
  HostThread* t = m->current;
  t->wait_kind = W_DELAY;
  t->wait_until_us = m->now_us + us;
  t->status = TH_BLOCKED;
  machine_swap_to_sched(m);
}

static void process_vblanks(HostMachine* m, uint64_t target_us) {
  while (m->next_vblank_us <= target_us) {
    m->now_us = m->next_vblank_us;
    m->fields++;
    ge_vblank(m);
    if ((!m->headless || m->pace_headless) && m->fields >= m->fast_until) {
      // Absolute pacing, with bounded catch-up after a slow frame.
      struct timespec now;
      clock_gettime(CLOCK_MONOTONIC, &now);
      uint64_t ns = (uint64_t)now.tv_sec * 1000000000ull + now.tv_nsec;
      if (!m->pace_deadline_ns || ns > m->pace_deadline_ns + 50000000ull)
        m->pace_deadline_ns = ns;
      if (m->pace_deadline_ns > ns) {
        struct timespec at = { (time_t)(m->pace_deadline_ns / 1000000000ull), (long)(m->pace_deadline_ns % 1000000000ull) };
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &at, NULL) == EINTR) {}
      }
      m->pace_deadline_ns += 16666667ull;
    }
    // wake vblank waiters
    for (int i = 0; i < HOST_MAX_THREADS; i++) {
      HostThread* t = &m->th[i];
      if (t->used && t->status == TH_BLOCKED && t->wait_kind == W_VBLANK) { t->status = TH_READY; t->wait_kind = W_NONE; }
    }
    m->next_vblank_us += 16667;
    if (m->max_frames && (int)m->fields >= m->max_frames) { machine_stop(m, 0); break; }
  }
  if (target_us > m->now_us) m->now_us = target_us;
}

static void wake_check(HostMachine* m) {
  for (int i = 0; i < HOST_MAX_THREADS; i++) {
    HostThread* t = &m->th[i];
    if (!t->used || t->status != TH_BLOCKED) continue;
    int wake = 0;
    switch (t->wait_kind) {
      case W_DELAY: case W_AUDIO: if (m->now_us >= t->wait_until_us) wake = 1; break;
      case W_SEMA: {
        for (int s = 0; s < HOST_MAX_SEMA; s++) if (m->sema[s].used && m->sema[s].uid == t->wait_obj && m->sema[s].count > 0) { wake = 1; break; }
        if (!wake && t->wait_until_us && m->now_us >= t->wait_until_us) wake = 1;
        break;
      }
      case W_EVF: {
        for (int s = 0; s < HOST_MAX_EVF; s++) if (m->evf[s].used && m->evf[s].uid == t->wait_obj) {
          uint32_t f = m->evf[s].bits;
          int ok = (t->wait_mode & 1) ? ((f & t->wait_bits) != 0) : ((f & t->wait_bits) == t->wait_bits);
          if (ok) wake = 1;
          break;
        }
        if (!wake && t->wait_until_us && m->now_us >= t->wait_until_us) wake = 1;
        break;
      }
      case W_MBX: {
        for (int s = 0; s < HOST_MAX_MBX; s++) if (m->mbx[s].used && m->mbx[s].uid == t->wait_obj && m->mbx[s].count > 0) { wake = 1; break; }
        if (!wake && t->wait_until_us && m->now_us >= t->wait_until_us) wake = 1;
        break;
      }
      case W_THREADEND: {
        int alive = 0;
        for (int s = 0; s < HOST_MAX_THREADS; s++) if (m->th[s].used && m->th[s].uid == (int)t->wait_obj && m->th[s].status != TH_DEAD) { alive = 1; break; }
        if (!alive) wake = 1;
        if (!wake && t->wait_until_us && m->now_us >= t->wait_until_us) wake = 1;
        break;
      }
      case W_LWMUTEX: {
        for (int s = 0; s < HOST_MAX_LWM; s++) if (m->lwm[s].used && m->lwm[s].uid == t->wait_obj) {
          HostLwM* l = &m->lwm[s];
          if (l->owner == 0 || l->owner == t->uid) wake = 1;
          break;
        }
        if (!wake) for (int s = 0; s < HOST_MAX_MUTEX; s++) if (m->mutex[s].used && m->mutex[s].uid == t->wait_obj) {
          if (m->mutex[s].owner == 0 || m->mutex[s].owner == t->uid) wake = 1;
          break;
        }
        break;
      }
      default: break;
    }
    if (wake) { t->status = TH_READY; }
  }
  // drop dead threads stacks lazily
  for (int i = 0; i < HOST_MAX_THREADS; i++) {
    HostThread* t = &m->th[i];
    if (t->used && t->status == TH_DEAD && t->stack) { free_slot(m, t); t->used = 0; }
  }
}

static uint64_t next_event_us(HostMachine* m) {
  uint64_t next = m->next_vblank_us;
  for (int i = 0; i < HOST_MAX_THREADS; i++) {
    HostThread* t = &m->th[i];
    if (!t->used || t->status != TH_BLOCKED) continue;
    if ((t->wait_kind == W_DELAY || t->wait_kind == W_AUDIO || ((t->wait_kind == W_MBX || t->wait_kind == W_SEMA || t->wait_kind == W_EVF || t->wait_kind == W_THREADEND) && t->wait_until_us)) && t->wait_until_us < next)
      next = t->wait_until_us;
  }
  return next;
}

void machine_schedule(HostMachine* m) {
  uint64_t wall0 = wall_ms();
  m->sched_wall0_ms = wall0;
  for (;;) {
    if (m->stop) break;
    if (m->timeout_sec > 0 && (wall_ms() - wall0) > (uint64_t)(m->timeout_sec * 1000)) {
      machine_log(m, "wall timeout reached\n"); machine_stop(m, 0); break;
    }
    wake_check(m);
    int alive = 0, pick = -1, best_prio = 0x7fffffff;
    for (int k = 0; k < HOST_MAX_THREADS; k++) {
      int i = (g_cursor + k) % HOST_MAX_THREADS;
      HostThread* t = &m->th[i];
      if (t->used && t->status != TH_DEAD) alive = 1;
      if (t->used && t->status == TH_READY && t->priority < best_prio) { best_prio = t->priority; pick = i; }
    }
    if (pick < 0) {
      if (!alive) break;
      uint64_t next = next_event_us(m);
      if (next <= m->now_us) {
        // ensure vblanks/time move to avoid spin
        next = m->next_vblank_us > m->now_us ? m->next_vblank_us : m->now_us + 1000;
      }
      if (next > m->now_us) process_vblanks(m, next); else { m->now_us += 1000; process_vblanks(m, m->now_us); }
      continue;
    }
    g_cursor = (pick + 1) % HOST_MAX_THREADS;
    HostThread* t = &m->th[pick];
    m->current = t;
    g_starting = t;
    t->wait_kind = W_NONE;
    swapcontext(&m->sched_uc, &t->uc);
    m->current = NULL;
    if (t->status == TH_DEAD) { free_slot(m, t); t->used = 0; }
  }
}

/* watchdog: every few seconds dump live thread states + current guest PCs */
static void watchdog_dump(HostMachine* m) {
  static uint64_t last_ms;
  static int inited;
  uint64_t now = wall_ms();
  if (!inited) { last_ms = now; inited = 1; return; }
  if (now - last_ms < 5000) return;
  last_ms = now;
  if (!m->logf) return;
  fprintf(m->logf, "[watch] fields=%llu now_us=%llu cur=%x",
          (unsigned long long)m->fields, (unsigned long long)m->now_us,
          m->current ? m->current->uid : 0);
  int n = 0;
  for (int i = 0; i < HOST_MAX_THREADS && n < 12; i++) {
    HostThread* t = &m->th[i];
    if (!t->used) continue;
    fprintf(m->logf, " | t%x p%d s%d w%d o%x pc=%08x ra=%08x",
            t->uid, t->priority, t->status, t->wait_kind, t->wait_obj, t->ctx.pc, t->ctx.r[31]);
    n++;
  }
  fprintf(m->logf, "\n");
  fflush(m->logf);
}

/* ---------------- lifted-core hooks ---------------- */
void nimbus_psp_budget_expired(NimbusPspCtx* c) {
  HostMachine* m = (HostMachine*)c->m;
  c->budget = SLICE_BUDGET;
  if (m->stop) { c->budget = 0; return; }
  watchdog_dump(m);
  process_vblanks(m, m->now_us + 1000);
  if (m->stop) { c->budget = 0; return; }
  machine_swap_to_sched(m);
  if (m->stop) c->budget = 0; else c->budget = SLICE_BUDGET;
}

void nimbus_psp_trap(NimbusPspCtx* c, uint32_t kind, uint32_t pc, uint32_t word) {
  HostMachine* m = (HostMachine*)c->m;
  HostThread* t = m->current;
  machine_log(m, "[TRAP] kind=%u pc=%08x word=%08x ra=%08x thread=%x r29=%08x r4=%08x r5=%08x\n",
              kind, pc, word, c->r[31], t ? t->uid : 0, c->r[29], c->r[4], c->r[5]);
  fprintf(stderr, "[TRAP] kind=%u pc=%08x word=%08x ra=%08x thread=%x\n", kind, pc, word, c->r[31], t ? t->uid : 0);
  machine_stop(m, 3);
}

int nimbus_psp_hle_call(NimbusPspCtx* c, uint32_t nid) {
  return hle_call(c, nid);
}

void nimbus_psp_overlay_invalidate(struct NimbusPspMachine* m, uint32_t addr, uint32_t bytes) {
  (void)m; (void)addr; (void)bytes;
}
void nimbus_psp_divert(NimbusPspCtx* c, uint32_t entry, uint32_t sentinel, const uint32_t args[4]) {
  (void)c; (void)entry; (void)sentinel; (void)args;
}
void nimbus_psp_run_guest_nested(NimbusPspCtx* c, uint32_t entry, uint32_t sentinel) {
  HostMachine* m = (HostMachine*)c->m;
  HostThread* t = m->current;
  if (!t) return;
  hle_run_guest_nested(c, entry, sentinel, 0, 0, 0, 0);
}
