/* Field-based PSP input. --input accepts the Nimbus single-player text format. */
#define _GNU_SOURCE
#include "host.h"
#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

static int number(const char* text, uint64_t* value) {
  if (!text || !*text || text[0] == '-') return 0;
  char* end = NULL;
  errno = 0;
  *value = strtoull(text, &end, !strncasecmp(text, "0x", 2) ? 16 : 10);
  return !errno && end != text && !*end;
}

static int buttons(char* text, uint32_t* result) {
  static const struct { const char* name; uint32_t mask; } map[] = {
    {"SELECT",1}, {"START",8}, {"UP",16}, {"RIGHT",32}, {"DOWN",64}, {"LEFT",128},
    {"L",256}, {"R",512}, {"TRIANGLE",0x1000}, {"CIRCLE",0x2000},
    {"CROSS",0x4000}, {"SQUARE",0x8000}, {"NORTH",1u<<16}, {"EAST",1u<<17},
    {"SOUTH",1u<<18}, {"WEST",1u<<19}
  };
  *result = 0;
  char* state = NULL;
  char* name = strtok_r(text, "+,| ", &state);
  if (!name) return 0;
  for (; name; name = strtok_r(NULL, "+,| ", &state)) {
    uint64_t raw;
    if (number(name, &raw) && raw <= 0xffff) { *result |= (uint32_t)raw; continue; }
    size_t i = 0;
    while (i < sizeof map / sizeof *map && strcasecmp(name, map[i].name)) ++i;
    if (i == sizeof map / sizeof *map) return 0;
    *result |= map[i].mask;
  }
  return 1;
}

static int add(HostMachine* m, uint64_t first, uint64_t last, char* names, int lx, int ly) {
  uint32_t mask;
  if (last < first || !names || !buttons(names,&mask) || m->route_n >= 1048576) return 0;
  if (m->route_n == m->route_cap) {
    unsigned cap = m->route_cap ? m->route_cap * 2 : 128;
    void* grown = realloc(m->route, cap * sizeof *m->route);
    if (!grown) return 0;
    m->route = grown;
    m->route_cap = cap;
  }
  m->route[m->route_n++] = (struct RouteEntry){first, last, mask, lx, ly};
  if (last > m->route_end) m->route_end = last;
  return 1;
}

int input_spec(HostMachine* m, const char* text, int pad) {
  char* copy = strdup(text);
  if (!copy) return 0;
  int ok = 1;
  char* rest = NULL;
  for (char* item = strtok_r(copy, ";", &rest); item; item = strtok_r(NULL, ";", &rest)) {
    while (*item == ' ') ++item;
    uint64_t first, end, len = 6;
    char* range = strsep(&item, ":");
    char* key = strsep(&item, ":");
    char* start = strsep(&range, "-");
    if (!number(start,&first)) { ok = 0; break; }
    end = first;
    if (pad) {
      if (range || (item && !number(item,&len)) || !len || first > UINT64_MAX-(len-1)) {
        ok = 0; break;
      }
      end = first + len - 1;
    } else if (item || (range && !number(range,&end))) {
      ok = 0; break;
    }
    if (!add(m,first,end,key,-1,-1)) { ok = 0; break; }
  }
  if (!ok) fprintf(stderr, "Invalid input event in %s\n", text);
  free(copy);
  return ok;
}

int input_file(HostMachine* m, const char* path) {
  FILE* f = fopen(path, "r");
  if (!f) { perror(path); return 0; }
  char line[1024];
  unsigned row = 0;
  uint64_t previous = 0;
  int ok = 1;
  while (fgets(line,sizeof line,f)) {
    ++row;
    if (!strchr(line,'\n') && !feof(f)) { ok = 0; break; }
    line[strcspn(line,"#")] = '\0';
    char *words[6], *rest = NULL;
    int n = 0;
    for (char* s = strtok_r(line," \t\r\n",&rest); s && n<6; s = strtok_r(NULL," \t\r\n",&rest))
      words[n++] = s;
    if (!n) continue;
    uint64_t first, len=6, lx=128, ly=128;
    if ((n != 2 && n != 3 && n != 5) || !number(words[0],&first) ||
        (n >= 3 && !number(words[2],&len)) || !len ||
        (n == 5 && (!number(words[3],&lx) || !number(words[4],&ly) || lx>255 || ly>255))) {
      ok = 0; break;
    }
    if (*words[0] == '+') {
      if (first > UINT64_MAX-previous) { ok = 0; break; }
      first += previous;
    }
    if (first > UINT64_MAX-(len-1) ||
        !add(m,first,first+len-1,words[1],n==5 ? (int)lx : -1,n==5 ? (int)ly : -1)) {
      ok = 0; break;
    }
    previous = first;
  }
  if (ferror(f)) ok = 0;
  fclose(f);
  if (!ok) fprintf(stderr, "%s:%u: expected FIELD BUTTONS [LEN [LX LY]]\n", path, row);
  return ok;
}

static void finish_record(HostMachine* m) {
  OrButtons b = m->sample;
  if (m->record && m->record_length && (b.buttons || b.lx != 128 || b.ly != 128)) {
    fprintf(m->record, "%" PRIu64 " 0x%x %" PRIu64 " %u %u\n",
            m->record_first, b.buttons, m->record_length, b.lx, b.ly);
    if (fflush(m->record)) machine_fatal(m, "Input recording write failed");
  }
  m->record_length = 0;
}

void input_sample(HostMachine* m) {
  uint32_t mask = 0;
  OrButtons b = {0,128,128};
  if (m->route_n && m->fields <= m->route_end) {
    while (m->route_begin < m->route_n && m->route[m->route_begin].end < m->fields)
      ++m->route_begin;
    for (unsigned i = m->route_begin; i < m->route_n; ++i) {
      const struct RouteEntry* e = &m->route[i];
      if (e->start > m->fields || e->end < m->fields) continue;
      mask |= e->mask;
      if (e->lx >= 0) { b.lx = e->lx; b.ly = e->ly; }
    }
  } else {
    b = m->controller;
    mask = m->pad_buttons;
  }
  b.buttons |= mask & 0xffff;
  int dx = !!(mask & (1u<<17)) - !!(mask & (1u<<19));
  int dy = !!(mask & (1u<<18)) - !!(mask & (1u<<16));
  if (dx || dy) {
    int magnitude = dx && dy ? 90 : 127;
    b.lx = 128 + dx * magnitude;
    b.ly = 128 + dy * magnitude;
  }
  if (m->record) {
    if (b.buttons != m->sample.buttons || b.lx != m->sample.lx || b.ly != m->sample.ly)
      finish_record(m);
    if (!m->record_length) m->record_first = m->fields;
    ++m->record_length;
  }
  m->sample = b;
}

void input_close(HostMachine* m) {
  finish_record(m);
  if (m->record && fclose(m->record)) machine_fatal(m, "Cannot close input recording");
  free(m->route);
}
