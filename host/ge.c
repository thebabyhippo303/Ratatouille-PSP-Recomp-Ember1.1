/* GE decode + Eye of Providence presentation + X11 window + PNG snapshots.
 * Host features: clean performance HUD (F1), internal resolution selector (F2),
 * fullscreen toggle (F11 / Alt+Enter), aspect-preserving window scaling.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <math.h>
#include <png.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include "host.h"
#include "nimbus_ge_decoder.h"
#include "providence/eop.h"
#include "hud_font.h"
#include "audio.h"
#include "gamepad.h"

#define WWIN 960
#define HWIN 544
#define MAX_SCALE 8
static const int kScaleSteps[] = { 1, 2, 3, 4, 6, 8 };

typedef struct HostGe {
  NgeDecoder* dec;
  EopContext* eop;
  NgeMem mem;
  uint8_t* rgb;
  int rw, rh;
  uint8_t* last_rgb;
  int last_rw, last_rh;
  uint32_t fb_addr, fb_stride, fb_psm;
  int fb_valid;
  uint32_t pending_fb_addr, pending_fb_stride, pending_fb_psm;
  int pending_fb;
  uint32_t next_list_id;
  HostGeList lists[HOST_MAX_LISTS];
  uint64_t frame_seq;
  uint64_t submitted, refused, pictures, unsupported_total;
  uint64_t lists_run, lists_run_last_vblank;
  // X11
  Display* dpy;
  Window win;
  GC gc;
  XImage* img;
  uint32_t* xbuf;
  int has_win;
  int win_w, win_h;
  int base_w, base_h;
  int fullscreen;
  int hud;
  Atom wm_delete;
  unsigned long col_bg, col_text, col_good, col_dim;
  // performance metrics
  double fps, frame_ms, emu_ms, draw_fps;
  uint64_t draw_win_start_ms, draw_win_fields;
  uint64_t last_present_ms;
  uint64_t hud_frames;
  int scale;
  void* pad;
  int pad_connected;
  int focused, paused;
} HostGe;

/* ---- decoder memory callbacks (28-bit GE addresses) ---- */
static int ge_range_ok(uint32_t off, uint32_t n) {
  if (off >= 0x00010000u && off + n <= 0x00014000u) return 1;
  if (off >= 0x04000000u && off + n <= 0x04200000u) return 1;
  if (off >= 0x08000000u && off + n <= 0x0A000000u) return 1;
  return 0;
}
static int nge_read_cb(void* u, uint32_t addr, void* dst, uint32_t n) {
  HostMachine* m = u;
  uint32_t off = addr & 0x3FFFFFFFu;
  if (!ge_range_ok(off, n)) return -1;
  memcpy(dst, m->fastmem + off, n);
  return 0;
}
static int nge_write_cb(void* u, uint32_t addr, const void* src, uint32_t n) {
  HostMachine* m = u;
  uint32_t off = addr & 0x3FFFFFFFu;
  if (!ge_range_ok(off, n)) return -1;
  memcpy(m->fastmem + off, src, n);
  return 0;
}
static const void* nge_peek_cb(void* u, uint32_t addr, uint32_t n) {
  HostMachine* m = u;
  uint32_t off = addr & 0x3FFFFFFFu;
  if (!ge_range_ok(off, n)) return NULL;
  return m->fastmem + off;
}

/* ---- tiny PNG writer ---- */
void ge_save_png(const char* path, const uint8_t* rgba, int w, int h) {
  FILE* fp = fopen(path, "wb");
  if (!fp) { perror(path); return; }
  png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
  if (!png) { fclose(fp); return; }
  png_infop info = png_create_info_struct(png);
  if (!info || setjmp(png_jmpbuf(png))) { fclose(fp); return; }
  png_init_io(png, fp);
  png_set_IHDR(png, info, (png_uint_32)w, (png_uint_32)h, 8, PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE,
               PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
  png_write_info(png, info);
  uint8_t* row = malloc((size_t)w * 3);
  if (!row) { fclose(fp); return; }
  for (int y = 0; y < h; y++) {
    const uint8_t* s = rgba + (size_t)y * w * 4;
    for (int x = 0; x < w; x++) { row[x * 3] = s[x * 4]; row[x * 3 + 1] = s[x * 4 + 1]; row[x * 3 + 2] = s[x * 4 + 2]; }
    png_write_row(png, row);
  }
  free(row);
  png_write_end(png, NULL);
  png_destroy_write_struct(&png, &info);
  fclose(fp);
}

static uint64_t g_now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static unsigned long rgb_pixel(Display* dpy, int scr, uint8_t r, uint8_t g, uint8_t b) {
  XColor c;
  c.red = (unsigned short)r * 257; c.green = (unsigned short)g * 257; c.blue = (unsigned short)b * 257;
  c.flags = DoRed | DoGreen | DoBlue;
  if (XAllocColor(dpy, DefaultColormap(dpy, scr), &c)) return c.pixel;
  return WhitePixel(dpy, scr);
}

/* ---- X11 window ---- */
static void present_ensure_image(HostGe* g, int w, int h) {
  if (w < 1) w = 1;
  if (h < 1) h = 1;
  if (g->img && g->win_w == w && g->win_h == h) return;
  int scr = DefaultScreen(g->dpy);
  if (g->img) { g->img->data = NULL; XDestroyImage(g->img); g->img = NULL; }
  free(g->xbuf); g->xbuf = NULL;
  g->win_w = w; g->win_h = h;
  g->xbuf = calloc((size_t)w * (size_t)h, sizeof(uint32_t));
  if (!g->xbuf) { g->win_w = g->win_h = 0; return; }
  g->img = XCreateImage(g->dpy, DefaultVisual(g->dpy, scr), (unsigned)DefaultDepth(g->dpy, scr), ZPixmap, 0,
                        (char*)g->xbuf, (unsigned)w, (unsigned)h, 32, w * 4);
}

static void present_toggle_fullscreen(HostMachine* m);

void present_init(HostMachine* m) {
  HostGe* g = m->ge;
  if (!g || m->headless) return;
  g->dpy = XOpenDisplay(NULL);
  if (!g->dpy) { machine_log(m, "[present] no X display; running headless-style\n"); return; }
  int scr = DefaultScreen(g->dpy);
  g->base_w = m->win_w > 0 ? m->win_w : WWIN;
  g->base_h = m->win_h > 0 ? m->win_h : HWIN;
  g->win_w = g->base_w; g->win_h = g->base_h;
  g->win = XCreateSimpleWindow(g->dpy, RootWindow(g->dpy, scr), 0, 0, (unsigned)g->base_w, (unsigned)g->base_h, 0,
                               BlackPixel(g->dpy, scr), BlackPixel(g->dpy, scr));
  XStoreName(g->dpy, g->win, "Disney-Pixar Ratatouille - Nimbus Recomp (Kit07)");
  XSelectInput(g->dpy, g->win, KeyPressMask | KeyReleaseMask | ExposureMask | StructureNotifyMask | FocusChangeMask);
  g->wm_delete = XInternAtom(g->dpy, "WM_DELETE_WINDOW", False);
  XSetWMProtocols(g->dpy, g->win, &g->wm_delete, 1);
  g->gc = XCreateGC(g->dpy, g->win, 0, NULL);
  g->col_bg = rgb_pixel(g->dpy, scr, 12, 14, 18);
  g->col_text = rgb_pixel(g->dpy, scr, 232, 238, 244);
  g->col_good = rgb_pixel(g->dpy, scr, 120, 230, 150);
  g->col_dim = rgb_pixel(g->dpy, scr, 150, 160, 172);
  g->hud = m->start_hud ? 1 : 0;
  present_ensure_image(g, g->base_w, g->base_h);
  XMapWindow(g->dpy, g->win);
  XFlush(g->dpy);
  g->has_win = 1;
  g->focused = 1;
  if (!m->disable_gamepad) {
    g->pad = or_pad_open();
    if (!g->pad) machine_log(m, "[input] SDL3 unavailable, using keyboard\n");
  }
  if (m->start_fullscreen) present_toggle_fullscreen(m);
}

static void present_toggle_fullscreen(HostMachine* m) {
  HostGe* g = m->ge;
  if (!g || !g->has_win) return;
  g->fullscreen = !g->fullscreen;
  Atom wm_state = XInternAtom(g->dpy, "_NET_WM_STATE", False);
  Atom fs = XInternAtom(g->dpy, "_NET_WM_STATE_FULLSCREEN", False);
  XEvent e;
  memset(&e, 0, sizeof e);
  e.type = ClientMessage;
  e.xclient.window = g->win;
  e.xclient.message_type = wm_state;
  e.xclient.format = 32;
  e.xclient.data.l[0] = g->fullscreen ? 1 : 0; /* _NET_WM_STATE_ADD / _REMOVE */
  e.xclient.data.l[1] = (long)fs;
  e.xclient.data.l[2] = 0;
  XSendEvent(g->dpy, DefaultRootWindow(g->dpy), False, SubstructureRedirectMask | SubstructureNotifyMask, &e);
  if (!g->fullscreen) {
    /* restore the default windowed size */
    XMoveResizeWindow(g->dpy, g->win, 0, 0, (unsigned)g->base_w, (unsigned)g->base_h);
  }
  XFlush(g->dpy);
  machine_log(m, "[host] fullscreen %s\n", g->fullscreen ? "on" : "off");
}

static void present_cycle_scale(HostMachine* m) {
  HostGe* g = m->ge;
  if (!g) return;
  int start = g->scale > 0 ? g->scale : 1;
  for (int k = 1; k <= MAX_SCALE; k++) {
    int ns = (start - 1 + k) % MAX_SCALE + 1;
    if (g->eop) { eop_close(g->eop); g->eop = NULL; }
    g->eop = eop_open("psp", (unsigned)ns);
    if (g->eop) {
      g->scale = ns;
      m->scale = ns;
      machine_log(m, "[host] internal resolution %dx (%dx%d)\n", ns, 480 * ns, 272 * ns);
      return;
    }
  }
  machine_log(m, "[host] could not open any internal resolution\n");
}

/* Input tap shaping: a tap is held for at least 2 frames (35 ms) so the 60 Hz
 * game poll always sees it, but releases immediately after that so quick
 * double-taps (Ninja Dash: X X) produce two clean press/release edges instead
 * of merging into one long hold (which the game reads as a double jump). */
static uint64_t g_press_at[32];
static uint64_t g_rel_at[32];
static uint8_t g_rel_pending[32];
static int g_rel_n;
static int bit_index(uint32_t bit) { int i = 0; while (bit && i < 31) { bit >>= 1; i++; } return i; }
static void key_event(HostMachine* m, KeySym ks, int down) {
  uint32_t bit = 0;
  switch (ks) {
    case XK_Left: bit = 0x80; break;
    case XK_Right: bit = 0x20; break;
    case XK_Up: bit = 0x10; break;
    case XK_Down: bit = 0x40; break;
    case XK_z: case XK_Z: case XK_space: bit = 0x4000; break; // Cross
    case XK_x: case XK_X: bit = 0x2000; break;                 // Circle
    case XK_a: case XK_A: bit = 0x8000; break;                 // Square
    case XK_s: case XK_S: bit = 0x1000; break;                 // Triangle
    case XK_Return: bit = 0x008; break;                        // Start
    case XK_BackSpace: bit = 0x001; break;                     // Select
    case XK_q: case XK_Q: bit = 0x100; break;                  // L
    case XK_e: case XK_E: bit = 0x200; break;                  // R
    case XK_i: case XK_I: bit = 1u << 16; break;               // stick north
    case XK_k: case XK_K: bit = 1u << 18; break;               // stick south
    case XK_j: case XK_J: bit = 1u << 19; break;               // stick west
    case XK_l: case XK_L: bit = 1u << 17; break;               // stick east
    case XK_Escape: machine_stop(m, 0); return;
    default: return;
  }
  int idx = bit_index(bit);
  uint64_t now = g_now_ms();
  if (down) {
    m->pad_buttons |= bit;
    g_press_at[idx] = now;
    g_rel_pending[idx] = 0;
  } else {
    if (!(m->pad_buttons & bit)) return;
    if (now - g_press_at[idx] >= 35) {
      m->pad_buttons &= ~bit;
      g_rel_pending[idx] = 0;
    } else {
      g_rel_pending[idx] = 1;
      g_rel_at[idx] = g_press_at[idx] + 35;
      g_rel_n++;
    }
  }
}

void present_pump(HostMachine* m) {
  HostGe* g = m->ge;
  if (!g || !g->has_win) return;
  { uint64_t now = g_now_ms();
    for (int i = 0; i < 32; i++) {
      if (g_rel_pending[i] && now >= g_rel_at[i]) {
        m->pad_buttons &= ~(1u << i);
        g_rel_pending[i] = 0;
        if (g_rel_n > 0) g_rel_n--;
      }
    }
  }
  while (XPending(g->dpy)) {
    XEvent ev;
    XNextEvent(g->dpy, &ev);
    if (ev.type == KeyPress) {
      KeySym ks = XLookupKeysym(&ev.xkey, 0);
      int alt = (ev.xkey.state & Mod1Mask) != 0;
      if (ks == XK_m) {
        m->muted = !m->muted;
        if (m->muted) audio_reset_output();
        machine_log(m, "[host] %s\n", m->muted ? "MUTED" : "UNMUTED");
      }
      else if (ks == XK_bracketleft || ks == XK_bracketright) {
        m->muted = 0;
        m->volume += ks == XK_bracketleft ? -5 : 5;
        if (m->volume < 0) m->volume = 0;
        if (m->volume > 100) m->volume = 100;
        if (!m->volume) audio_reset_output();
        machine_log(m, "[host] VOLUME %d%%\n", m->volume);
      }
      else if (ks == XK_p || ks == XK_Pause) { g->paused = !g->paused; machine_log(m, "[host] %s\n", g->paused ? "paused" : "resumed"); }
      else if (ks == XK_F1) { g->hud = !g->hud; machine_log(m, "[host] HUD %s\n", g->hud ? "on" : "off"); }
      else if (ks == XK_F2) { present_cycle_scale(m); }
      else if (ks == XK_F11 || (ks == XK_Return && alt)) { present_toggle_fullscreen(m); }
      else key_event(m, ks, 1);
    }
    else if (ev.type == KeyRelease) key_event(m, XLookupKeysym(&ev.xkey, 0), 0);
    else if (ev.type == ConfigureNotify) {
      int nw = ev.xconfigure.width, nh = ev.xconfigure.height;
      if (nw > 0 && nh > 0 && (nw != g->win_w || nh != g->win_h)) present_ensure_image(g, nw, nh);
    }
    else if (ev.type == ClientMessage && (Atom)ev.xclient.data.l[0] == g->wm_delete) machine_stop(m, 0);
    else if (ev.type == FocusIn) g->focused = 1;
    else if (ev.type == FocusOut) g->focused = 0;
    else if (ev.type == DestroyNotify) machine_stop(m, 0);
  }
  if (g->pad) {
    m->controller = or_pad_poll(g->pad, 1);
    const char* pname = or_pad_name(g->pad);
    if (!!pname != g->pad_connected) {
      machine_log(m, "[input] gamepad %s\n", pname ? pname : "disconnected");
      g->pad_connected = !!pname;
    }
  }
  input_sample(m);
}

/* ---- software HUD, blended straight into the presented frame (single XPutImage = no flicker) ---- */
static inline void hud_blend(uint32_t* buf, int bw, int bh, int x, int y, uint32_t rgb, int alpha) {
  if (x < 0 || y < 0 || x >= bw || y >= bh) return;
  uint32_t dst = buf[(size_t)y * bw + x];
  int dr = (dst >> 16) & 255, dg = (dst >> 8) & 255, db = dst & 255;
  int sr = (rgb >> 16) & 255, sg = (rgb >> 8) & 255, sb = rgb & 255;
  int r = (sr * alpha + dr * (255 - alpha)) / 255;
  int g = (sg * alpha + dg * (255 - alpha)) / 255;
  int b = (sb * alpha + db * (255 - alpha)) / 255;
  buf[(size_t)y * bw + x] = ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}
static void hud_round_rect(uint32_t* buf, int bw, int bh, int x, int y, int w, int h, int r, uint32_t rgb, int alpha) {
  for (int j = 0; j < h; j++) {
    for (int i = 0; i < w; i++) {
      int dx = i < r ? r - i : (i >= w - r ? i - (w - r - 1) : 0);
      int dy = j < r ? r - j : (j >= h - r ? j - (h - r - 1) : 0);
      if (dx && dy && dx * dx + dy * dy > r * r) continue;
      hud_blend(buf, bw, bh, x + i, y + j, rgb, alpha);
    }
  }
}
static void hud_text(uint32_t* buf, int bw, int bh, int x, int y, int scale, uint32_t rgb, int alpha, const char* s) {
  for (; *s; s++) {
    int ch = (unsigned char)*s;
    if (ch >= 'a' && ch <= 'z') ch -= 32;
    if (ch < 32 || ch > 95) ch = '?';
    const unsigned char* glyph = kHudFont[ch - 32];
    for (int row = 0; row < 7; row++) {
      unsigned bits = glyph[row];
      for (int col = 0; col < 5; col++) {
        if (!(bits & (1u << (4 - col)))) continue;
        for (int sy = 0; sy < scale; sy++)
          for (int sx = 0; sx < scale; sx++)
            hud_blend(buf, bw, bh, x + col * scale + sx, y + row * scale + sy, rgb, alpha);
      }
    }
    x += 6 * scale;
  }
}
static void draw_hud(HostMachine* m) {
  HostGe* g = m->ge;
  if (!g || !g->xbuf || !g->img) return;
  int bw = g->win_w, bh = g->win_h;
  uint32_t* buf = g->xbuf;
  int scale = (bw >= 1400) ? 2 : (bw >= 700 ? 2 : 1);
  if (bh < 300) scale = 1;
  int cols = 52;
  int pad = 7 * scale;
  int line_h = 9 * scale + 4 * scale;
  int box_w = cols * 6 * scale + pad * 2;
  int box_h = 3 * line_h + pad * 2 - 2 * scale;
  int bx = 4 * scale, by = 4 * scale;
  if (box_w > bw - 8) box_w = bw - 8;
  if (box_h > bh - 8) box_h = bh - 8;
  /* border, body, left accent bar */
  hud_round_rect(buf, bw, bh, bx, by, box_w, box_h, 5 * scale, 0xff8a3d, 170);
  hud_round_rect(buf, bw, bh, bx + 1, by + 1, box_w - 2, box_h - 2, 5 * scale - 1, 0x0b0e14, 218);
  for (int j = 3 * scale; j < box_h - 3 * scale; j++)
    for (int i = 0; i < 3 * scale; i++)
      hud_blend(buf, bw, bh, bx + 2 * scale + i, by + j, 0xff8a3d, 235);
  int iscale = g->scale > 0 ? g->scale : m->scale;
  char l1[160], l2[160], l3[160];
  snprintf(l1, sizeof l1, "FPS %5.1f   DRAW %5.1f   FRAME %4.1f MS   EMU %4.1f MS", g->fps, g->draw_fps, g->frame_ms, g->emu_ms);
  snprintf(l2, sizeof l2, "INTERNAL %dX (%dx%d)   WINDOW %dx%d", iscale, 480 * iscale, 272 * iscale, bw, bh);
  snprintf(l3, sizeof l3, "F1 HUD   F2 RESOLUTION   F11 FULLSCREEN");
  int tx = bx + 6 * scale + pad;
  int ty = by + pad;
  hud_text(buf, bw, bh, tx, ty, scale, 0x86efac, 255, l1);
  hud_text(buf, bw, bh, tx, ty + line_h, scale, 0xf1f5f9, 245, l2);
  hud_text(buf, bw, bh, tx, ty + line_h * 2, scale, 0x94a3b8, 235, l3);
  if (g->paused) {
    const char* msg = "PAUSED - P TO RESUME";
    int tw = (int)strlen(msg) * 6 * scale;
    int mbw = tw + pad * 2, mbh = line_h + pad;
    int mbx = (bw - mbw) / 2, mby = (bh - mbh) / 2;
    if (mbx < 0) mbx = 0;
    hud_round_rect(buf, bw, bh, mbx, mby, mbw, mbh, 5 * scale, 0xff8a3d, 200);
    hud_round_rect(buf, bw, bh, mbx + 1, mby + 1, mbw - 2, mbh - 2, 5 * scale - 1, 0x0b0e14, 230);
    hud_text(buf, bw, bh, mbx + pad, mby + pad, scale, 0xf1f5f9, 255, msg);
  } else if (m->muted) {
    const char* msg = "MUTED";
    int tw = (int)strlen(msg) * 6 * scale;
    int mbx = bw - tw - pad * 2 - 4 * scale, mby = 4 * scale;
    if (mbx < 0) mbx = 0;
    hud_round_rect(buf, bw, bh, mbx, mby, tw + pad * 2, line_h, 5 * scale, 0xff8a3d, 160);
    hud_round_rect(buf, bw, bh, mbx + 1, mby + 1, tw + pad * 2 - 2, line_h - 2, 5 * scale - 1, 0x0b0e14, 210);
    hud_text(buf, bw, bh, mbx + pad, mby + (line_h - 9 * scale) / 2, scale, 0xf1f5f9, 255, msg);
  }
}

void present_frame(HostMachine* m, const uint8_t* rgba, int w, int h, int field) {
  HostGe* g = m->ge;
  (void)field;
  if (!g || !g->has_win || !rgba || w <= 0 || h <= 0) return;
  if (!g->img || !g->xbuf || g->win_w <= 0 || g->win_h <= 0) return;
  int dw = g->win_w, dh = g->win_h;
  /* aspect-preserving fit with black bars */
  double sx = (double)dw / (double)w, sy = (double)dh / (double)h;
  double s = sx < sy ? sx : sy;
  int ow = (int)(w * s + 0.5), oh = (int)(h * s + 0.5);
  if (ow > dw) ow = dw;
  if (oh > dh) oh = dh;
  int ox = (dw - ow) / 2, oy = (dh - oh) / 2;
  if (ow != dw || oh != dh) {
    for (int y = 0; y < dh; y++) memset(g->xbuf + (size_t)y * dw, 0, (size_t)dw * 4);
  }
  for (int y = 0; y < oh; y++) {
    int srcy = (int)((long long)y * h / oh);
    const uint8_t* srow = rgba + (size_t)srcy * w * 4;
    uint32_t* drow = g->xbuf + (size_t)(y + oy) * dw + ox;
    for (int x = 0; x < ow; x++) {
      int srcx = (int)((long long)x * w / ow);
      const uint8_t* p = srow + (size_t)srcx * 4;
      drow[x] = ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | (uint32_t)p[2];
    }
  }
  if (g->hud) draw_hud(m);
  XPutImage(g->dpy, g->win, g->gc, g->img, 0, 0, 0, 0, (unsigned)dw, (unsigned)dh);
  XFlush(g->dpy);
}

void present_close(HostMachine* m) {
  HostGe* g = m->ge;
  if (!g) return;
  or_pad_close(g->pad); g->pad = NULL;
  if (!g->has_win) return;
  if (g->img) { g->img->data = NULL; XDestroyImage(g->img); g->img = NULL; }
  XFreeGC(g->dpy, g->gc);
  XDestroyWindow(g->dpy, g->win);
  XCloseDisplay(g->dpy);
  g->has_win = 0;
}

uint32_t input_current(HostMachine* m) {
  // Sampling happens in present_pump (per vblank). Headless runs have no
  // pump: sample here so scripted routes still apply.
  if (m->headless && !m->ge) input_sample(m);
  else if (m->headless) input_sample(m);
  return m->sample.buttons;
}

/* ---- GE lifecycle ---- */
void ge_init(HostMachine* m) {
  HostGe* g = calloc(1, sizeof *g);
  m->ge = g;
  g->next_list_id = 1;
  g->mem.user = m;
  g->mem.read = nge_read_cb;
  g->mem.write = nge_write_cb;
  g->mem.peek = nge_peek_cb;
  NgeOptions opt; memset(&opt, 0, sizeof opt);
  opt.console = 0; opt.view = 0;
  opt.max_cmds_per_run = 1u << 20;
  opt.max_blob_bytes = 96u << 20;
  g->dec = nge_dec_create(&g->mem, &opt);
  if (!g->dec) { machine_fatal(m, "nge_dec_create failed"); return; }
  g->scale = m->scale > 0 ? m->scale : 1;
  g->eop = eop_open("psp", (unsigned)g->scale);
  if (!g->eop) { machine_log(m, "[eop] eop_open failed: %s\n", eop_last_error()); }
  else machine_log(m, "[eop] opened psp renderer scale %d api %u\n", g->scale, eop_api_version());
  present_init(m);
}

void ge_set_framebuf(HostMachine* m, uint32_t addr, uint32_t stride, uint32_t psm) {
  HostGe* g = m->ge;
  if (!g) return;
  g->pending_fb_addr = addr; g->pending_fb_stride = stride; g->pending_fb_psm = psm; g->pending_fb = 1;
}

static void ge_remember_frame(HostGe* g, const uint8_t* rgba, int w, int h) {
  if (!rgba || w <= 0 || h <= 0) return;
  if (!g->last_rgb || g->last_rw != w || g->last_rh != h) {
    free(g->last_rgb);
    g->last_rgb = malloc((size_t)w * h * 4);
    g->last_rw = w; g->last_rh = h;
    if (!g->last_rgb) { g->last_rw = g->last_rh = 0; return; }
  }
  memcpy(g->last_rgb, rgba, (size_t)w * h * 4);
}

/* Present the guest VRAM framebuffer directly (movie playback path:
 * the game DMAC-copies decoded frames into VRAM and flips with no GE
 * draws, so the EOP readback stays black). */
static int present_vram_raw(HostMachine* m) {
  HostGe* g = m->ge;
  uint32_t base = g->fb_addr & 0x3FFFFFFFu;
  int stride_px = (int)g->fb_stride;
  if (stride_px < 480) stride_px = 512;
  int psm = (int)g->fb_psm & 3;
  const uint8_t* fb = m->fastmem + base;
  if (!g->rgb || g->rw != 480 || g->rh != 272) {
    free(g->rgb); g->rw = 480; g->rh = 272; g->rgb = malloc((size_t)480 * 272 * 4);
    if (!g->rgb) return 0;
  }
  for (int y = 0; y < 272; y++) {
    uint8_t* row = g->rgb + (size_t)y * 480 * 4;
    if (psm == 3) {
      memcpy(row, fb + (size_t)y * stride_px * 4, 480 * 4);
    } else {
      const uint16_t* srow = (const uint16_t*)(fb + (size_t)y * stride_px * 2);
      for (int x = 0; x < 480; x++) {
        uint16_t v = srow[x];
        uint8_t r, gg, b;
        if (psm == 2) { r = (uint8_t)((v >> 11) << 3); gg = (uint8_t)(((v >> 5) & 63) << 2); b = (uint8_t)((v & 31) << 3); }
        else if (psm == 1) { r = (uint8_t)((v >> 10) << 3); gg = (uint8_t)(((v >> 5) & 31) << 3); b = (uint8_t)((v & 31) << 3); }
        else { r = (uint8_t)((v >> 8) << 4); gg = (uint8_t)(((v >> 4) & 15) << 4); b = (uint8_t)((v & 15) << 4); }
        row[x * 4] = r; row[x * 4 + 1] = gg; row[x * 4 + 2] = b; row[x * 4 + 3] = 255;
      }
    }
  }
  g->pictures++;
  g->hud_frames++;
  ge_remember_frame(g, g->rgb, 480, 272);
  present_frame(m, g->rgb, 480, 272, (int)m->fields);
  if (m->shot_dir) {
    for (int k = 0; k < m->shot_n; k++) {
      if (!m->shot_taken[k] && m->shot_frames[k] == m->fields) {
        char path[1024]; snprintf(path, sizeof path, "%s/frame_%06llu.png", m->shot_dir, (unsigned long long)m->fields);
        ge_save_png(path, g->rgb, 480, 272);
        m->shot_taken[k] = 1;
        machine_log(m, "[shot] %s (480x272 raw-vram)\n", path);
      }
    }
  }
  return 1;
}

void ge_vblank(HostMachine* m) {
  HostGe* g = m->ge;
  if (!g || !g->dec) return;
  uint64_t t0 = g_now_ms();
  present_pump(m);
  if (g->has_win && (g->paused || (!g->focused && m->pause_unfocused && m->fields > m->route_end))) {
    machine_log(m, "[host] paused field=%llu\n", (unsigned long long)m->fields);
    audio_reset_output();
    while (!m->stop && (g->paused || (!g->focused && m->pause_unfocused && m->fields > m->route_end))) {
      if (g->rgb) present_frame(m, g->rgb, g->rw, g->rh, (int)m->fields);
      struct timespec pause_delay = {0, 16000000};
      nanosleep(&pause_delay, NULL);
      present_pump(m);
    }
    m->pace_deadline_ns = 0;
    g->last_present_ms = 0;
    g->fps = 0; g->frame_ms = 0;
    machine_log(m, "[host] resumed field=%llu\n", (unsigned long long)m->fields);
  }
  int flipped = 0;
  if (g->pending_fb) {
    flipped = !g->fb_valid || g->pending_fb_addr != g->fb_addr;
    g->fb_addr = g->pending_fb_addr; g->fb_stride = g->pending_fb_stride; g->fb_psm = g->pending_fb_psm;
    g->fb_valid = 1; g->pending_fb = 0;
  }
  if (g->fb_valid) {
    nge_dec_display(g->dec, g->fb_addr & 0x0FFFFFFFu, g->fb_stride, g->fb_psm, m->fields);
  }
  {
    int drew = g->lists_run != g->lists_run_last_vblank;
    g->lists_run_last_vblank = g->lists_run;
    {
      uint64_t now_ms = g_now_ms();
      if (!g->draw_win_start_ms) g->draw_win_start_ms = now_ms;
      if (drew) g->draw_win_fields++;
      if (now_ms - g->draw_win_start_ms >= 1000) {
        g->draw_fps = (double)g->draw_win_fields * 1000.0 / (double)(now_ms - g->draw_win_start_ms);
        g->draw_win_fields = 0;
        g->draw_win_start_ms = now_ms;
      }
    }
    int overlap = 0;
    if (g->fb_valid && m->vram_fb_dirty) {
      int bpp = (g->fb_psm & 3) == 3 ? 4 : 2;
      uint32_t fb_base = g->fb_addr & 0x3FFFFFFFu;
      uint32_t stride_px = g->fb_stride >= 480 ? g->fb_stride : 512;
      uint32_t fb_end = fb_base + stride_px * 272u * (uint32_t)bpp;
      uint32_t d_end = m->vram_fb_addr + m->vram_fb_size;
      overlap = m->vram_fb_addr < fb_end && fb_base < d_end;
    }
    if (overlap && (flipped || !drew) && present_vram_raw(m)) {
      /* Guest DMAC-copied a full frame into the displayed page (movie
       * path): the VRAM content is authoritative for this flip. */
      m->vram_fb_dirty = 0;
      size_t b2 = 0;
      void* f2 = nge_dec_seal(g->dec, 0, m->fields, g->frame_seq++, &b2);
      free(f2);
      return;
    }
    /* keep dirty until the DMAC'd page is actually flipped to */
    if (!drew && !overlap && g->last_rgb) {
      /* Quiet vblank (e.g. between 30fps movie frames): re-present the
       * last picture instead of the EOP draw-less-target readback. */
      g->hud_frames++;
      present_frame(m, g->last_rgb, g->last_rw, g->last_rh, (int)m->fields);
      if (m->shot_dir) {
        for (int k = 0; k < m->shot_n; k++) {
          if (!m->shot_taken[k] && m->shot_frames[k] == m->fields) {
            char path[1024]; snprintf(path, sizeof path, "%s/frame_%06llu.png", m->shot_dir, (unsigned long long)m->fields);
            ge_save_png(path, g->last_rgb, g->last_rw, g->last_rh);
            m->shot_taken[k] = 1;
            machine_log(m, "[shot] %s (%ux%u repeat)\n", path, g->last_rw, g->last_rh);
          }
        }
      }
      size_t b3 = 0;
      void* f3 = nge_dec_seal(g->dec, 0, m->fields, g->frame_seq++, &b3);
      free(f3);
      return;
    }
  }
  size_t bytes = 0;
  void* frame = nge_dec_seal(g->dec, 0, m->fields, g->frame_seq++, &bytes);
  if (!frame) return;
  int ok = 0;
  if (g->eop) {
    ok = eop_submit(g->eop, frame, bytes);
    if (ok) {
      g->submitted++;
      if (eop_wait(g->eop, 500)) {
        unsigned w = 0, h = 0;
        if (eop_read_rgba8(g->eop, NULL, 0, &w, &h) && w && h) {
          if (!g->rgb || g->rw != (int)w || g->rh != (int)h) {
            free(g->rgb); g->rw = (int)w; g->rh = (int)h; g->rgb = malloc((size_t)w * h * 4);
          }
          if (g->rgb && eop_read_rgba8(g->eop, g->rgb, (size_t)w * h * 4, &w, &h)) {
            uint64_t t1 = g_now_ms();
            g->pictures++;
            g->hud_frames++;
            if (g->last_present_ms) {
              double dt = (double)(t1 - g->last_present_ms);
              if (dt > 0.0) {
                double inst_fps = 1000.0 / dt;
                g->fps = g->fps > 0.0 ? g->fps * 0.9 + inst_fps * 0.1 : inst_fps;
                g->frame_ms = g->frame_ms > 0.0 ? g->frame_ms * 0.9 + dt * 0.1 : dt;
              }
            }
            g->last_present_ms = t1;
            double emu = (double)(t1 - t0);
            g->emu_ms = g->emu_ms > 0.0 ? g->emu_ms * 0.9 + emu * 0.1 : emu;
            ge_remember_frame(g, g->rgb, (int)w, (int)h);
            present_frame(m, g->rgb, (int)w, (int)h, (int)m->fields);
            if (m->shot_dir) {
              for (int k = 0; k < m->shot_n; k++) {
                if (!m->shot_taken[k] && m->shot_frames[k] == m->fields) {
                  char path[1024]; snprintf(path, sizeof path, "%s/frame_%06llu.png", m->shot_dir, (unsigned long long)m->fields);
                  ge_save_png(path, g->rgb, (int)w, (int)h);
                  m->shot_taken[k] = 1;
                  machine_log(m, "[shot] %s (%ux%u)\n", path, w, h);
                }
              }
            }
          }
        }
      }
    } else g->refused++;
  }
  free(frame);
}

static void ge_dispatch_events(HostMachine* m, HostGeList* L) {
  HostGe* g = m->ge;
  NgeEvent evs[64];
  size_t n;
  while ((n = nge_dec_drain_events(g->dec, evs, 64)) > 0) {
    for (size_t i = 0; i < n; i++) {
      uint32_t kind = evs[i].kind;
      if (kind != NGE_SIGNAL && kind != NGE_FINISH) continue;
      if (!(m->ge_cbid != 0xffffffffu && L->cbid == m->ge_cbid)) continue;
      uint32_t func = (kind == NGE_FINISH) ? m->ge_finish_entry : m->ge_signal_entry;
      uint32_t arg = (kind == NGE_FINISH) ? m->ge_finish_arg : m->ge_signal_arg;
      if (func && m->current)
        hle_run_guest_nested(&m->current->ctx, func, NIMBUS_PSP_PC_CALLBACK_RETURN,
                             evs[i].ev.arg & 0xFFFFFFu, arg, (evs[i].ev.cmd_addr + 4u) & 0x0FFFFFFFu, 0);
    }
  }
}

static void ge_run_list(HostMachine* m, HostGeList* L) {
  HostGe* g = m->ge;
  if (!L->used) return;
  g->lists_run++;
  L->state = 1; // QUEUED
  L->state = 2; // DRAWING_DONE
  NgeRunResult r = nge_dec_run(g->dec, &L->list);
  ge_dispatch_events(m, L);
  int guard = 0;
  while (r == NGE_RUN_PAUSED && guard++ < 64) { r = nge_list_resume(g->dec, &L->list); ge_dispatch_events(m, L); }
  if (r == NGE_RUN_STALLED) {
    L->state = 3; // STALL_REACHED
  } else if (r == NGE_RUN_DONE) {
    L->state = 0; // DONE
  } else {
    machine_log(m, "[ge] list %x run result %d pc=%08x\n", L->id, (int)r, L->list.pc);
    L->state = 0;
  }
}

int ge_list_enqueue(HostMachine* m, uint32_t list_addr, uint32_t stall_addr, uint32_t cbid) {
  HostGe* g = m->ge;
  if (!g) return -1;
  int slot = -1;
  for (int i = 0; i < HOST_MAX_LISTS; i++) if (!g->lists[i].used) { slot = i; break; }
  if (slot < 0) {
    static uint32_t recycle_cursor = 0;
    for (int k = 0; k < HOST_MAX_LISTS; k++) {
      uint32_t i = (recycle_cursor + (uint32_t)k) % HOST_MAX_LISTS;
      if (g->lists[i].used && g->lists[i].state == 0) { slot = (int)i; recycle_cursor = i + 1; break; }
    }
  }
  if (slot < 0) return -1;
  HostGeList* L = &g->lists[slot];
  memset(L, 0, sizeof *L);
  L->used = 1;
  L->id = g->next_list_id++;
  L->cbid = cbid;
  L->state = 1;
  nge_list_init(&L->list, L->id, list_addr, stall_addr);
  L->list.cbid = cbid;
  ge_run_list(m, L);
  return (int)L->id;
}

int ge_list_update_stall(HostMachine* m, uint32_t id, uint32_t new_stall) {
  HostGe* g = m->ge;
  if (!g) return -1;
  for (int i = 0; i < HOST_MAX_LISTS; i++) {
    HostGeList* L = &g->lists[i];
    if (L->used && L->id == id) {
      nge_list_set_stall(&L->list, new_stall);
      if (L->state == 3 || L->state == 4) ge_run_list(m, L);
      return 0;
    }
  }
  return -1;
}

void ge_continue(HostMachine* m) {
  HostGe* g = m->ge;
  if (!g) return;
  for (int i = 0; i < HOST_MAX_LISTS; i++) {
    HostGeList* L = &g->lists[i];
    if (L->used && L->state == 4) ge_run_list(m, L);
  }
}

void ge_drawsync(HostMachine* m) { (void)m; }

int ge_list_sync(HostMachine* m, uint32_t id, uint32_t type) {
  HostGe* g = m->ge;
  (void)type;
  if (!g) return 0;
  for (int i = 0; i < HOST_MAX_LISTS; i++) {
    HostGeList* L = &g->lists[i];
    if (L->used && L->id == id) return L->state;
  }
  if (id == 0xffffffffu) return 0;
  return 0;
}

void ge_stats(HostMachine* m, uint64_t* pictures, uint64_t* submitted, uint64_t* refused) {
  HostGe* g = m->ge;
  *pictures = g ? g->pictures : 0; *submitted = g ? g->submitted : 0; *refused = g ? g->refused : 0;
  if (g && g->dec) {
    const NgeStats* st = nge_dec_stats(g->dec);
    machine_log(m, "[ge] decoder: cmds=%llu lists=%llu frames=%llu draws=%llu clears=%llu transfers=%llu textures=%llu targets=%llu unsupported=%llu mem_faults=%llu list_errors=%llu\n",
      (unsigned long long)st->cmds, (unsigned long long)st->lists, (unsigned long long)st->frames, (unsigned long long)st->draws,
      (unsigned long long)st->clears, (unsigned long long)st->transfers, (unsigned long long)st->textures, (unsigned long long)st->targets,
      (unsigned long long)st->unsupported, (unsigned long long)st->mem_faults, (unsigned long long)st->list_errors);
  }
}

void ge_shutdown(HostMachine* m) {
  HostGe* g = m->ge;
  if (!g) return;
  present_close(m);
  if (g->eop) eop_close(g->eop);
  if (g->dec) nge_dec_destroy(g->dec);
  free(g->rgb);
  free(g->xbuf);
  free(g);
  m->ge = NULL;
}

/* ---- audio timing hooks (state lives in host/audio.c) ---- */
int ge_audio_alloc_channel(HostMachine* m) { return audio_ch_alloc(m); }
void ge_audio_reserve(HostMachine* m, int ch, int samples, int format) { audio_ch_reserve(m, ch, samples, format); }
void ge_audio_release(HostMachine* m, int ch) { audio_ch_release(m, ch); }
void ge_audio_set_len(HostMachine* m, int ch, int samples) { audio_ch_set_len(m, ch, samples); }
int ge_audio_samples(HostMachine* m, int ch) { return audio_ch_samples(m, ch); }
uint64_t ge_audio_delay_us(HostMachine* m, int ch) { return audio_ch_delay_us(m, ch); }
