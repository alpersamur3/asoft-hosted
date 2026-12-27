// SPDX-License-Identifier: MIT
// The thermal bridge's one writer (thermal.h, README.md "Host limits"): while the case is warm a session sets the CPU
// clusters' scaling_max_freq, the GPU's KGSL thermal_pwrlevel and Samsung's battery siop_level, as root. Outside a session
// One UI's SSRM owns these nodes. close writes back what open found.
//
// Thread-safety: br_hostcap_apply runs on the thermal worker thread only, br_hostcap_close on the main thread after
// br_thermal_close joined the worker. No lock is needed.
#include "thermal.h"
#include "bridges/bridges.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
  node gpu;                                 // kgsl-3d0/thermal_pwrlevel
  long gpu_levels;                          // num_pwrlevels, 0 when unreadable
  node charge;                              // power_supply/battery/siop_level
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

br_hostcap *br_hostcap_open(const char *root)
{
  br_hostcap *h = calloc(1, sizeof *h);
  if (!h) return NULL;
  if (!root) root = "";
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
  node_open(&h->gpu, root, "/sys/class/kgsl/kgsl-3d0/thermal_pwrlevel");
  if (h->gpu.present) {
    char path[256];
    snprintf(path, sizeof path, "%s/sys/class/kgsl/kgsl-3d0/num_pwrlevels", root);
    if (!read_long(path, &h->gpu_levels) || h->gpu_levels < 1) h->gpu_levels = 0;
  }
  node_open(&h->charge, root, "/sys/class/power_supply/battery/siop_level");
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
  else br_log(1, "thermal: host limits: off: no cpufreq policy, KGSL level or siop_level node can be read");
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
  wrote |= put(&h->gpu, level, "thermal_pwrlevel");
  long charge = state->charge_pct >= 100 || state->charge_pct > (unsigned)h->charge.restore ? h->charge.restore : (long)state->charge_pct;
  wrote |= put(&h->charge, charge, "siop_level");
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
