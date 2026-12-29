// SPDX-License-Identifier: MIT
// The thermal bridge's one writer (thermal.h, README.md "Host limits"): while the case is warm a session sets the CPU
// clusters' scaling_max_freq, the GPU's KGSL thermal_pwrlevel and the battery's charging limit (siop_level), as root. Outside
// a session the vendor's own policy owns these nodes. close writes back what open found. The GPU's folder (gpu.sysfs) and the
// charging limit's node (battery.charge_limit) come from the port file; without a port they are the ones named below.
//
// Thread-safety: br_hostcap_apply runs on the thermal worker thread only, br_hostcap_close on the main thread after
// br_thermal_close joined the worker. No lock is needed.
#include "thermal.h"
#include "bridges/bridges.h"
#include "bridges/port.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define HC_POLICIES 8u
#define HC_FREQS 128u

// A sysfs node this module may write: the value found at open (written back at close), the last value written, and
// whether a failed write has been logged.
typedef struct {
  char path[256];
  bool present;
  long restore, last;
  bool failed;
} node;

typedef struct {
  node max;                                 // scaling_max_freq
  unsigned id;
  uint32_t freq[HC_FREQS];                  // scaling_available_frequencies, ascending
  unsigned nfreq;
  uint32_t top;                             // cpuinfo_max_freq
} policy;

struct br_hostcap {
  policy pol[HC_POLICIES];
  unsigned npol;
  node gpu;                                 // <gpu.sysfs>/thermal_pwrlevel
  long gpu_levels;                          // num_pwrlevels, 0 when unreadable
  node charge;                              // battery.charge_limit
};

static bool read_text(const char *path, char *out, size_t size)
{
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  ssize_t n = read(fd, out, size - 1);
  close(fd);
  if (n <= 0) return false;
  out[n] = 0;
  return true;
}

static bool read_long(const char *path, long *out)
{
  char text[64], *end;
  if (!read_text(path, text, sizeof text)) return false;
  errno = 0;
  long v = strtol(text, &end, 10);
  if (end == text || errno) return false;
  *out = v;
  return true;
}

static int by_value(const void *a, const void *b)
{
  const uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
  return x < y ? -1 : x > y;
}

static bool write_long(const char *path, long value)
{
  char text[32];
  int len = snprintf(text, sizeof text, "%ld\n", value);
  int fd = open(path, O_WRONLY | O_TRUNC | O_CLOEXEC);
  if (fd < 0) return false;
  ssize_t n = write(fd, text, (size_t)len);
  const int saved = errno;
  close(fd);
  if (n != len) { errno = n < 0 ? saved : EIO; return false; }
  return true;
}

// Writes value when it is not what this module last wrote. A failure is logged once per node and tried again at the
// next poll without a line.
static bool put(node *n, long value, const char *what)
{
  if (!n->present || n->last == value) return false;
  if (!write_long(n->path, value)) {
    if (!n->failed) br_log(0, "thermal: host limits: writing %ld to %s (%s): %s (not logged again)", value, n->path, what, strerror(errno));
    n->failed = true;
    return false;
  }
  n->last = value;
  n->failed = false;
  return true;
}

static void node_open(node *n, const char *root, const char *rel)
{
  snprintf(n->path, sizeof n->path, "%s%s", root, rel);
  n->present = read_long(n->path, &n->restore);
  n->last = n->restore;
}

static void policy_open(br_hostcap *h, const char *root, unsigned id)
{
  policy *p = &h->pol[h->npol];
  char rel[160], path[300], text[1024];
  long top = 0, lowest = 0;
  memset(p, 0, sizeof *p);
  p->id = id;
  snprintf(rel, sizeof rel, "/sys/devices/system/cpu/cpufreq/policy%u/scaling_max_freq", id);
  node_open(&p->max, root, rel);
  if (!p->max.present) return;
  snprintf(path, sizeof path, "%s/sys/devices/system/cpu/cpufreq/policy%u/scaling_available_frequencies", root, id);
  if (read_text(path, text, sizeof text)) {
    char *q = text, *end;
    while (p->nfreq < HC_FREQS) {
      unsigned long v = strtoul(q, &end, 10);
      if (end == q) break;
      p->freq[p->nfreq++] = (uint32_t)v;
      q = end;
    }
    qsort(p->freq, p->nfreq, sizeof p->freq[0], by_value);
  }
  snprintf(path, sizeof path, "%s/sys/devices/system/cpu/cpufreq/policy%u/cpuinfo_max_freq", root, id);
  if (read_long(path, &top) && top > 0) p->top = (uint32_t)top;
  if (!p->nfreq) {                          // no list: the lowest and the highest the policy can have
    snprintf(path, sizeof path, "%s/sys/devices/system/cpu/cpufreq/policy%u/cpuinfo_min_freq", root, id);
    if (read_long(path, &lowest) && lowest > 0 && p->top > (uint32_t)lowest) { p->freq[0] = (uint32_t)lowest; p->freq[1] = p->top; p->nfreq = 2; }
  }
  if (!p->top && p->nfreq) p->top = p->freq[p->nfreq - 1];
  if (!p->nfreq || !p->top) return;         // nothing to choose from: the policy is left out
  h->npol++;
}

// The policies (their frequencies and tops), the GPU level and the charging limit as found; nothing is written.
static void hc_scan(br_hostcap *h, const char *root)
{
  unsigned ids[HC_POLICIES];
  unsigned n = 0;
  char dir[200];
  snprintf(dir, sizeof dir, "%s/sys/devices/system/cpu/cpufreq", root);
  DIR *d = opendir(dir);
  if (d) {
    struct dirent *e;
    while ((e = readdir(d)) && n < HC_POLICIES) {
      char *end;
      if (strncmp(e->d_name, "policy", 6)) continue;
      unsigned long id = strtoul(e->d_name + 6, &end, 10);
      if (end == e->d_name + 6 || *end || id > 999) continue;
      ids[n++] = (unsigned)id;
    }
    closedir(d);
  }
  qsort(ids, n, sizeof ids[0], by_value);
  for (unsigned i = 0; i < n; i++) policy_open(h, root, ids[i]);
  // The GPU's folder and the charging limit's node: the port's, else the engine's own; an empty key = this phone has none.
  const char *gpu = br_port_text_or("gpu.sysfs", BR_SHAPE_CLASS_ENTRY, "/sys/class/kgsl/kgsl-3d0");
  const char *charge = br_port_text_or("battery.charge_limit", BR_SHAPE_POWER_NODE, "/sys/class/power_supply/battery/siop_level");
  if (*gpu) {
    char rel[200];
    snprintf(rel, sizeof rel, "%s/thermal_pwrlevel", gpu);
    node_open(&h->gpu, root, rel);
    if (h->gpu.present) {
      char path[256];
      snprintf(path, sizeof path, "%s%s/num_pwrlevels", root, gpu);
      if (!read_long(path, &h->gpu_levels) || h->gpu_levels < 1) h->gpu_levels = 0;
    }
  }
  if (*charge) node_open(&h->charge, root, charge);
}

br_hostcap *br_hostcap_open(const char *root)
{
  br_hostcap *h = calloc(1, sizeof *h);
  if (!h) return NULL;
  if (!root) root = "";
  hc_scan(h, root);
  char line[400];
  size_t used = 0;
  line[0] = 0;
  for (unsigned i = 0; i < h->npol && used < sizeof line; i++)
    used += (size_t)snprintf(line + used, sizeof line - used, "%spolicy%u up to %u kHz (%u steps)", used ? ", " : "", h->pol[i].id, h->pol[i].top, h->pol[i].nfreq);
  if (h->gpu.present && used < sizeof line) {
    if (h->gpu_levels) used += (size_t)snprintf(line + used, sizeof line - used, "%sGPU level %ld of %ld", used ? ", " : "", h->gpu.restore, h->gpu_levels);
    else used += (size_t)snprintf(line + used, sizeof line - used, "%sGPU level %ld", used ? ", " : "", h->gpu.restore);
  }
  if (h->charge.present && used < sizeof line) snprintf(line + used, sizeof line - used, "%scharging %ld%%", used ? ", " : "", h->charge.restore);
  if (line[0]) br_log(1, "thermal: host limits: on: %s", line);
  else br_log(1, "thermal: host limits: off: no cpufreq policy, GPU level or charging limit node can be read");
  return h;
}

// The highest frequency of the policy that is at most pct percent of its top, and never below its lowest.
static uint32_t clock_for(const policy *p, unsigned pct)
{
  const uint64_t ceiling = (uint64_t)p->top * pct / 100;
  uint32_t best = p->freq[0];
  for (unsigned i = 0; i < p->nfreq; i++) if (p->freq[i] <= ceiling) best = p->freq[i];
  return best;
}

void br_hostcap_apply(br_hostcap *h, const br_thermal_state *state)
{
  if (!h) return;
  bool wrote = false;
  uint32_t target[HC_POLICIES];
  for (unsigned i = 0; i < h->npol; i++) {
    policy *p = &h->pol[i];
    target[i] = state->clock_pct >= 100 ? (uint32_t)p->max.restore : clock_for(p, state->clock_pct);
    wrote |= put(&p->max, target[i], "scaling_max_freq");
  }
  long level = state->gpu_level;
  if (h->gpu_levels && level > h->gpu_levels - 1) level = h->gpu_levels - 1;
  wrote |= put(&h->gpu, level, "GPU level");
  long charge = state->charge_pct >= 100 || state->charge_pct > (unsigned)h->charge.restore ? h->charge.restore : (long)state->charge_pct;
  wrote |= put(&h->charge, charge, "charging limit");
  if (!wrote) return;
  char temp[16], clocks[200], gpu[32], chg[32];
  if (state->heat_temp == BR_THERMAL_UNKNOWN) snprintf(temp, sizeof temp, "-");
  else snprintf(temp, sizeof temp, "%s%d.%d C", state->heat_temp < 0 ? "-" : "", abs(state->heat_temp) / 10, abs(state->heat_temp) % 10);
  if (state->clock_pct >= 100) snprintf(clocks, sizeof clocks, "CPU clocks not limited");
  else {
    size_t used = (size_t)snprintf(clocks, sizeof clocks, "CPU clocks at most %u%% (", state->clock_pct);
    for (unsigned i = 0; i < h->npol && used < sizeof clocks; i++)
      used += (size_t)snprintf(clocks + used, sizeof clocks - used, "%spolicy%u %u", i ? ", " : "", h->pol[i].id, target[i]);
    if (used < sizeof clocks) snprintf(clocks + used, sizeof clocks - used, " kHz)");
  }
  if (level) snprintf(gpu, sizeof gpu, "GPU level %ld", level);
  else snprintf(gpu, sizeof gpu, "GPU not limited");
  if (charge < h->charge.restore) snprintf(chg, sizeof chg, "charging %ld%%", charge);
  else snprintf(chg, sizeof chg, "charging not limited");
  br_log(1, "thermal: host limits: case %s: %s, %s, %s", temp, clocks, gpu, chg);
}

// ---- the touch boost (thermal.h) ------------------------------------------------------------------
struct br_touchboost {
  struct { node min; uint32_t floor; unsigned id; } pol[HC_POLICIES];
  unsigned npol, pct, hold_ms;
  pthread_t thread;
  pthread_mutex_t lock;
  pthread_cond_t cond;
  bool running, boosted;
  int64_t last_ns, since_ns;                // the last kick, the start of the boost (CLOCK_MONOTONIC)
  br_touchboost_stats stats;
};

static int64_t tb_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec; }

static void tb_write(br_touchboost *b, bool on)
{
  for (unsigned i = 0; i < b->npol; i++) put(&b->pol[i].min, on ? (long)b->pol[i].floor : b->pol[i].min.restore, on ? "touch boost" : "touch boost end");
}

static void *tb_main(void *arg)
{
  br_touchboost *b = arg;
  pthread_mutex_lock(&b->lock);
  while (b->running) {
    if (!b->boosted) {
      if (b->last_ns <= b->since_ns) { pthread_cond_wait(&b->cond, &b->lock); continue; }
      b->boosted = true;
      b->since_ns = tb_now();
      b->stats.boosts++;
      pthread_mutex_unlock(&b->lock);
      tb_write(b, true);
      pthread_mutex_lock(&b->lock);
      continue;
    }
    const int64_t until = b->last_ns + (int64_t)b->hold_ms * 1000000, now = tb_now();
    if (now < until) {
      struct timespec when;
      clock_gettime(CLOCK_REALTIME, &when);           // pthread_cond_timedwait's clock
      int64_t at = (int64_t)when.tv_sec * 1000000000 + when.tv_nsec + (until - now);
      when.tv_sec = (time_t)(at / 1000000000);
      when.tv_nsec = (long)(at % 1000000000);
      pthread_cond_timedwait(&b->cond, &b->lock, &when);
      continue;
    }
    b->boosted = false;
    b->stats.held_ns += (uint64_t)(now - b->since_ns);
    b->since_ns = now;                                // a kick from before this moment is spent
    pthread_mutex_unlock(&b->lock);
    tb_write(b, false);
    pthread_mutex_lock(&b->lock);
  }
  pthread_mutex_unlock(&b->lock);
  return NULL;
}

br_touchboost *br_touchboost_open(const char *root, unsigned pct, unsigned hold_ms)
{
  if (!pct || pct > 100 || !hold_ms) return NULL;
  if (!root) root = "";
  br_hostcap *h = calloc(1, sizeof *h);
  if (!h) return NULL;
  hc_scan(h, root);                                  // the policies, their frequencies and tops (nothing is written)
  br_touchboost *b = calloc(1, sizeof *b);
  if (!b) { free(h); return NULL; }
  char line[300];
  size_t used = 0;
  line[0] = 0;
  for (unsigned i = 0; i < h->npol && b->npol < HC_POLICIES; i++) {
    char rel[160];
    snprintf(rel, sizeof rel, "/sys/devices/system/cpu/cpufreq/policy%u/scaling_min_freq", h->pol[i].id);
    node_open(&b->pol[b->npol].min, root, rel);
    if (!b->pol[b->npol].min.present) continue;
    b->pol[b->npol].floor = clock_for(&h->pol[i], pct);
    b->pol[b->npol].id = h->pol[i].id;
    if (used < sizeof line)
      used += (size_t)snprintf(line + used, sizeof line - used, "%spolicy%u %u kHz", used ? ", " : "", h->pol[i].id, b->pol[b->npol].floor);
    b->npol++;
  }
  free(h);
  if (!b->npol) { free(b); return NULL; }
  b->pct = pct;
  b->hold_ms = hold_ms;
  b->running = true;
  pthread_mutex_init(&b->lock, NULL);
  pthread_cond_init(&b->cond, NULL);
  if (pthread_create(&b->thread, NULL, tb_main, b)) {
    pthread_cond_destroy(&b->cond);
    pthread_mutex_destroy(&b->lock);
    free(b);
    return NULL;
  }
  br_log(1, "thermal: touch boost: on: while a finger is down and %u ms after, the clusters' lowest clock at %u%% of their top (%s)", hold_ms, pct, line);
  return b;
}

void br_touchboost_kick(br_touchboost *b)
{
  if (!b) return;
  pthread_mutex_lock(&b->lock);
  b->last_ns = tb_now();
  b->stats.kicks++;
  if (!b->boosted) pthread_cond_signal(&b->cond);
  pthread_mutex_unlock(&b->lock);
}

void br_touchboost_stats_get(br_touchboost *b, br_touchboost_stats *out)
{
  memset(out, 0, sizeof *out);
  if (!b) return;
  pthread_mutex_lock(&b->lock);
  *out = b->stats;
  if (b->boosted) out->held_ns += (uint64_t)(tb_now() - b->since_ns);
  pthread_mutex_unlock(&b->lock);
}

void br_touchboost_close(br_touchboost *b)
{
  if (!b) return;
  pthread_mutex_lock(&b->lock);
  b->running = false;
  pthread_cond_signal(&b->cond);
  pthread_mutex_unlock(&b->lock);
  pthread_join(b->thread, NULL);
  tb_write(b, false);
  br_log(1, "thermal: touch boost: off: %llu boosts for %llu touch frames, %llu ms boosted in all", (unsigned long long)b->stats.boosts,
         (unsigned long long)b->stats.kicks, (unsigned long long)(b->stats.held_ns / 1000000));
  pthread_cond_destroy(&b->cond);
  pthread_mutex_destroy(&b->lock);
  free(b);
}

void br_hostcap_close(br_hostcap *h)
{
  if (!h) return;
  bool wrote = false;
  for (unsigned i = 0; i < h->npol; i++) wrote |= put(&h->pol[i].max, h->pol[i].max.restore, "restore");
  wrote |= put(&h->gpu, h->gpu.restore, "restore");
  wrote |= put(&h->charge, h->charge.restore, "restore");
  if (wrote) br_log(1, "thermal: host limits: off: the clocks, the GPU level and the charging limit are back as they were");
  free(h);
}
