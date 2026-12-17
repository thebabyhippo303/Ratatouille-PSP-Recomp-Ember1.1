/* Nimbus test port host for ULUS10247 (Disney-Pixar Ratatouille, PSP).
 * Original host runtime written for the Lifter Kit 07 + hashi-lib + Eye of Providence test task.
 * Implements the NimbusPspMachine ABI hooks the lifted core calls:
 *   nimbus_psp_budget_expired, nimbus_psp_trap, nimbus_psp_hle_call
 */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <ucontext.h>
#include <stdio.h>
#include "nimbus_psp_ctx.h"
#include "nimbus_psp_lift.h"
#include "nimbus_psp_hle.h"
#include "nimbus_ge_decoder.h"
#include "nimbus_psp_program.h"
#include <hashi/psp_io.h>
#include "gamepad.h"

#define HOST_MAX_THREADS 96
#define HOST_MAX_SEMA 128
#define HOST_MAX_EVF 128
#define HOST_MAX_MBX 32
#define HOST_MAX_CB 64
#define HOST_MAX_MEM 256
#define HOST_MAX_LWM 64
#define HOST_MAX_MUTEX 64
#define HOST_MAX_LISTS 2048

#define SLICE_BUDGET 300000

enum { TH_DEAD = 0, TH_READY = 1, TH_BLOCKED = 2 };
enum {
  W_NONE = 0, W_DELAY, W_SLEEP, W_SEMA, W_EVF, W_MBX, W_VBLANK, W_THREADEND, W_LWMUTEX, W_AUDIO
};

typedef struct HostThread {
  int used;
  int uid;
  ucontext_t uc;
  void* stack; size_t stack_size;
  void* gstack; size_t gstack_size; uint32_t gstack_addr;
  NimbusPspCtx ctx;
  int status;
  int wait_kind, wait_obj;
  uint32_t wait_bits; int wait_mode;
  uint64_t wait_until_us;
  uint32_t entry;
  int priority;
  int detached;
  uint32_t exit_code;
  uint32_t wake_evf_bits;
  int sleeps;
} HostThread;

typedef struct HostSema { int used, uid, count, max, init, attr; char name[32]; } HostSema;
typedef struct HostEvf  { int used, uid; uint32_t bits; char name[32]; } HostEvf;
typedef struct HostMbx  { int used, uid; uint32_t block_size; uint8_t msgs[32][64]; int head, tail, count; char name[32]; } HostMbx;
typedef struct HostCb   { int used, uid; uint32_t entry; uint32_t common; char name[32]; } HostCb;
typedef struct HostMem  { int used, uid; uint32_t addr, size; } HostMem;
typedef struct HostLwM  { int used; uint32_t workarea; int lock; int count; int uid; int owner; int level; int attr; char name[32]; } HostLwM;
typedef struct HostMutex { int used, uid, owner, level, attr, init; char name[32]; } HostMutex;

typedef struct HostGeList {
  int used;
  uint32_t id;
  NgeList list;
  int state;       // PspGeListState
  uint32_t cbid;
} HostGeList;

typedef struct HostMachine {
  NimbusPspMachineHead head;      // MUST be first (ABI)
  const NimbusPspProgram* prog;
  const NimbusPspNativeModule* mod;

  // memory
  uint8_t* fastmem;               // 1 GB reserved
  uint32_t heap_next;             // next free low address in user RAM
  uint32_t stack_next;            // next free high address (descending)
  HostMem memblocks[HOST_MAX_MEM];

  // io
  HashiPspDisc* disc;
  HashiPspHostFs* hostfs;
  HashiPspIo* io;
  char memstick_root[512];
  char decdir[512];

  // threads
  HostThread th[HOST_MAX_THREADS];
  int th_count;
  int next_uid;
  HostThread* current;
  HostThread* boot_thread;
  ucontext_t sched_uc;
  int stop;
  int stop_code;
  int starting;

  // sync objects
  HostSema sema[HOST_MAX_SEMA];
  HostEvf evf[HOST_MAX_EVF];
  HostMbx mbx[HOST_MAX_MBX];
  HostCb cb[HOST_MAX_CB];
  HostLwM lwm[HOST_MAX_LWM];
  HostMutex mutex[HOST_MAX_MUTEX];
  int next_obj_uid;

  // callbacks pending
  uint32_t pending_cb[HOST_MAX_CB]; int pending_cb_n;
  uint32_t pending_cb_arg[HOST_MAX_CB];

  // virtual time
  uint64_t now_us;
  uint64_t next_vblank_us;
  uint64_t fields;
  uint64_t frame_presented;
  uint32_t field_waiters_woken;

  // display / GE
  struct HostGe *ge;
  int vram_fb_dirty;      /* guest CPU-wrote VRAM (e.g. movie frames) since last present */
  uint32_t vram_fb_addr, vram_fb_size;  /* last DMAC copy range into VRAM */
  int headless;
  int no_audio;
  int volume, muted;      /* host audio volume 0..100 + mute (stem audio.c) */
  uint64_t fast_until;    /* fields before which pacing/audio are skipped */
  uint64_t pace_deadline_ns;
  int pace_headless;
  int pause_unfocused;    /* pause when window loses focus (default on) */    /* fields before which audio capture is skipped */
  int scale;
  int win_w, win_h;         // requested window size (default 960x544)
  int start_fullscreen;     // open fullscreen at start
  int start_hud;            // performance HUD on at start (default 1)
  int verbose;
  const char* shot_dir;
  uint64_t shot_frames[64]; int shot_n; int shot_taken[64];
  int max_frames; // stop after this many vblanks (0 = no limit)
  double timeout_sec; // wall clock limit (0 none)
  uint64_t start_wall_ms;
  uint64_t sched_wall0_ms;

  // input (field-based engine in host/input.c, gamepad in host/gamepad.cpp)
  uint32_t pad_buttons;           // live pad state (keyboard)
  struct OrButtons controller;    // gamepad state (SDL3, optional)
  int disable_gamepad;
  struct OrButtons sample;        // merged sample for current field
  struct RouteEntry { uint64_t start, end; uint32_t mask; int lx, ly; } *route;
  unsigned route_begin, route_n, route_cap;
  uint64_t route_end, record_first, record_length;
  FILE* record;

  // ge callback data
  uint32_t ge_signal_entry, ge_finish_entry;
  uint32_t ge_signal_arg, ge_finish_arg;
  uint32_t ge_cbid;

  // log file
  FILE* logf;
  int hle_trace;
  uint64_t hle_counts[512];
} HostMachine;

/* machine.c */
void machine_init(HostMachine* m);
int machine_load_elf(HostMachine* m, const char* path);
int machine_load_program(HostMachine* m);
void machine_open_io(HostMachine* m, const char* iso_path);
HostThread* machine_new_thread(HostMachine* m, uint32_t entry, uint32_t arglen, uint32_t argp_guest, int start, uint32_t gp, uint32_t sp);
void machine_schedule(HostMachine* m);
void machine_swap_to_sched(HostMachine* m);
void machine_yield_if_preempted(HostMachine* m);
void machine_stop(HostMachine* m, int code);
void machine_fatal(HostMachine* m, const char* fmt, ...);
void machine_log(HostMachine* m, const char* fmt, ...);
static inline uint8_t* gptr(HostMachine* m, uint32_t a) { return m->fastmem + (a & NIMBUS_PSP_ADDR_MASK); }
static inline uint32_t rd32(HostMachine* m, uint32_t a) { uint32_t v; __builtin_memcpy(&v, gptr(m, a), 4); return v; }
static inline void wr32(HostMachine* m, uint32_t a, uint32_t v) { __builtin_memcpy(gptr(m, a), &v, 4); }
static inline uint16_t rd16(HostMachine* m, uint32_t a) { uint16_t v; __builtin_memcpy(&v, gptr(m, a), 2); return v; }
static inline void wr16(HostMachine* m, uint32_t a, uint16_t v) { __builtin_memcpy(gptr(m, a), &v, 2); }
static inline uint8_t rd8(HostMachine* m, uint32_t a) { return *gptr(m, a); }
static inline void wr8(HostMachine* m, uint32_t a, uint8_t v) { *gptr(m, a) = v; }
void machine_delay_us(HostMachine* m, uint64_t us);
uint32_t machine_alloc_block(HostMachine* m, int type, uint32_t size, uint32_t addr);

/* hle.c */
int hle_call(NimbusPspCtx* c, uint32_t nid);
void hle_init(HostMachine* m);
void hle_free_gstack(HostMachine* m, uint32_t addr, uint32_t size);
void hle_invoke_callback(HostMachine* m, uint32_t cbid, uint32_t arg);
void hle_run_guest_nested(NimbusPspCtx* c, uint32_t entry, uint32_t sentinel, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3);

/* ge.c */
void ge_init(HostMachine* m);
void ge_set_framebuf(HostMachine* m, uint32_t addr, uint32_t stride, uint32_t psm);
int ge_list_sync(HostMachine* m, uint32_t id, uint32_t type);
void ge_continue(HostMachine* m);
void ge_stats(HostMachine* m, uint64_t* pictures, uint64_t* submitted, uint64_t* refused);
void ge_audio_reserve(HostMachine* m, int ch, int samples, int format);
int ge_audio_alloc_channel(HostMachine* m);
void ge_audio_release(HostMachine* m, int ch);
void ge_audio_set_len(HostMachine* m, int ch, int samples);
int ge_audio_samples(HostMachine* m, int ch);
uint64_t ge_audio_delay_us(HostMachine* m, int ch);
void ge_vblank(HostMachine* m);
int ge_list_enqueue(HostMachine* m, uint32_t list_addr, uint32_t stall_addr, uint32_t cbid);
int ge_list_update_stall(HostMachine* m, uint32_t id, uint32_t new_stall);
void ge_drawsync(HostMachine* m);
void ge_shutdown(HostMachine* m);
void ge_save_png(const char* path, const uint8_t* rgba, int w, int h);
void present_init(HostMachine* m);
void present_frame(HostMachine* m, const uint8_t* rgba, int w, int h, int field);
void present_pump(HostMachine* m);
void present_close(HostMachine* m);
uint32_t input_current(HostMachine* m);
int input_file(HostMachine* m, const char* path);
int input_spec(HostMachine* m, const char* text, int pad);
void input_sample(HostMachine* m);
void input_close(HostMachine* m);
