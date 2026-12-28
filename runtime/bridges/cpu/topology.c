// SPDX-License-Identifier: MIT
// CPU bridge: the host's cores from /sys/devices/system/cpu, the vCPU plan XNU's topology is made
// from (P = the big and prime cores, E = the little ones), and the placement of host threads.
// On the Galaxy S24 Ultra (SM8650): cpu0-1 Cortex-A520 (capacity-dmips-mhz 1024), cpu2-6 Cortex-A720
// (1792), cpu7 Cortex-X4 (1894); docs/hardware.md has the sources. Linux keeps clock control: the
// only frequency input from the guest is a utilisation clamp.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "bridges/bridges.h"
#include <errno.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

static void default_sink(int level, const char *line) { fprintf(stderr, "%s%s\n", level == 0 ? "bridges: error: " : "bridges: ", line); }
void (*br_log_sink)(int level, const char *line) = default_sink;

void br_log(int level, const char *fmt, ...)
{
  char line[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  if (br_log_sink) br_log_sink(level, line);
}

static bool read_text(const char *root, const char *rel, unsigned cpu, char *out, size_t size)
{
  char path[512];
  snprintf(path, sizeof path, rel, root, cpu);
  FILE *f = fopen(path, "r");
  if (!f) return false;
  size_t n = fread(out, 1, size - 1, f);
  fclose(f);
  out[n] = 0;
  while (n && (out[n - 1] == '\n' || out[n - 1] == ' ')) out[--n] = 0;
  return n > 0;
}

static bool read_number(const char *root, const char *rel, unsigned cpu, unsigned long long *out)
{
  char text[64];
  if (!read_text(root, rel, cpu, text, sizeof text)) return false;
  char *end;
  *out = strtoull(text, &end, 0);
  return end != text;
}

// "64K", "2048K", "12M" or bytes.
static uint32_t cache_bytes(const char *text)
{
  char *end;
  unsigned long long v = strtoull(text, &end, 10);
  if (*end == 'K') v <<= 10; else if (*end == 'M') v <<= 20;
  return v > 0xffffffffull ? 0 : (uint32_t)v;
}

static void read_caches(const char *root, unsigned cpu, br_host_cpu *c)
{
  for (unsigned i = 0; i < 6; i++) {
    char rel[128], level[16], type[32], size[32];
    snprintf(rel, sizeof rel, "%%s/devices/system/cpu/cpu%%u/cache/index%u/level", i);
    if (!read_text(root, rel, cpu, level, sizeof level)) continue;
    snprintf(rel, sizeof rel, "%%s/devices/system/cpu/cpu%%u/cache/index%u/type", i);
    if (!read_text(root, rel, cpu, type, sizeof type)) continue;
    snprintf(rel, sizeof rel, "%%s/devices/system/cpu/cpu%%u/cache/index%u/size", i);
    if (!read_text(root, rel, cpu, size, sizeof size)) continue;
    uint32_t bytes = cache_bytes(size);
    if (level[0] == '1' && type[0] == 'D') c->l1d_bytes = bytes;
    else if (level[0] == '1' && type[0] == 'I') c->l1i_bytes = bytes;
    else if (level[0] == '2') c->l2_bytes = bytes;
    else if (level[0] == '3') c->l3_bytes = bytes;
  }
}

static int compare_u32(const void *a, const void *b)
{
  uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
  return x < y ? -1 : x > y;
}

int br_cpu_read(const char *root, br_cpu_topology *t)
{
  memset(t, 0, sizeof *t);
  unsigned low = ~0u, high = 0;
  for (unsigned i = 0; i < BR_MAX_CPUS; i++) {
    br_host_cpu *c = &t->cpu[i];
    unsigned long long v;
    char text[1024];
    bool have_capacity = read_number(root, "%s/devices/system/cpu/cpu%u/cpu_capacity", i, &v);
    if (have_capacity) c->capacity = (unsigned)v;
    bool have_freq = read_number(root, "%s/devices/system/cpu/cpu%u/cpufreq/cpuinfo_max_freq", i, &v);
    if (have_freq) c->max_khz = (uint32_t)v;
    if (!have_capacity && !have_freq && !read_text(root, "%s/devices/system/cpu/cpu%u/topology/core_id", i, text, sizeof text)) continue;
    c->present = true;
    t->ncpu = i + 1;
    if (read_number(root, "%s/devices/system/cpu/cpu%u/cpufreq/cpuinfo_min_freq", i, &v)) c->min_khz = (uint32_t)v;
    c->policy = i;
    if (read_text(root, "%s/devices/system/cpu/cpu%u/cpufreq/related_cpus", i, text, sizeof text)) c->policy = (unsigned)strtoul(text, NULL, 10);
    if (read_text(root, "%s/devices/system/cpu/cpu%u/cpufreq/scaling_available_frequencies", i, text, sizeof text)) {
      for (char *p = strtok(text, " \t\n"); p && c->nfreq < BR_MAX_FREQS; p = strtok(NULL, " \t\n")) {
        uint32_t khz = (uint32_t)strtoul(p, NULL, 10);
        if (khz) c->freq_khz[c->nfreq++] = khz;
      }
      qsort(c->freq_khz, c->nfreq, sizeof c->freq_khz[0], compare_u32);
    }
    if (!c->nfreq && c->max_khz) {                      // no table: the two ends
      if (c->min_khz && c->min_khz < c->max_khz) c->freq_khz[c->nfreq++] = c->min_khz;
      c->freq_khz[c->nfreq++] = c->max_khz;
    }
    if (read_number(root, "%s/devices/system/cpu/cpu%u/regs/identification/midr_el1", i, &v)) c->part = (unsigned)(v >> 4) & 0xfff;
    read_caches(root, i, c);
    // Without cpu_capacity (a kernel without the arch topology driver) the top frequency orders the cores.
    unsigned rank = c->capacity ? c->capacity : c->max_khz / 1000;
    if (rank < low) low = rank;
    if (rank > high) high = rank;
  }
  if (!t->ncpu) return -1;
  for (unsigned i = 0; i < t->ncpu; i++) {
    br_host_cpu *c = &t->cpu[i];
    if (!c->present) continue;
    unsigned rank = c->capacity ? c->capacity : c->max_khz / 1000;
    c->type = (low != high && rank == low) ? 'E' : 'P';
    if (c->type == 'E') t->n_e++; else t->n_p++;
  }
  return 0;
}

// Fills a vCPU from the host CPUs in `mask`: the fastest one gives the frequencies and caches.
static void vcpu_from(const br_cpu_topology *t, uint64_t mask, char type, br_vcpu *v)
{
  const br_host_cpu *best = NULL;
  for (unsigned i = 0; i < t->ncpu; i++) {
    const br_host_cpu *c = &t->cpu[i];
    if (!(mask >> i & 1)) continue;
    if (!best || c->capacity > best->capacity || (c->capacity == best->capacity && c->max_khz > best->max_khz)) best = c;
  }
  memset(v, 0, sizeof *v);
  v->type = type;
  v->cluster_id = type == 'P';
  v->affinity = mask;
  if (!best) return;
  v->capacity = best->capacity ? best->capacity : 1024;
  v->min_khz = best->min_khz;
  v->max_khz = best->max_khz;
  v->nfreq = best->nfreq;
  memcpy(v->freq_khz, best->freq_khz, sizeof v->freq_khz);
  v->l1d_bytes = best->l1d_bytes; v->l1i_bytes = best->l1i_bytes; v->l2_bytes = best->l2_bytes; v->l3_bytes = best->l3_bytes;
}

int br_cpu_plan_make(const br_cpu_topology *t, unsigned nvcpu, bool pin, br_cpu_plan *plan)
{
  memset(plan, 0, sizeof *plan);
  if (!nvcpu || nvcpu > BR_MAX_VCPUS || !t->ncpu || !t->n_p) return -1;
  uint64_t e_mask = 0, p_mask = 0;
  unsigned e_list[BR_MAX_CPUS], p_list[BR_MAX_CPUS], ne = 0, np = 0;
  for (unsigned i = 0; i < t->ncpu; i++) {
    if (!t->cpu[i].present) continue;
    if (t->cpu[i].type == 'E') { e_mask |= 1ull << i; e_list[ne++] = i; }
    else { p_mask |= 1ull << i; p_list[np++] = i; }
  }
  // The P list fastest first, so that with fewer vCPUs than cores the prime core is used.
  for (unsigned i = 0; i < np; i++)
    for (unsigned j = i + 1; j < np; j++)
      if (t->cpu[p_list[j]].capacity > t->cpu[p_list[i]].capacity ||
          (t->cpu[p_list[j]].capacity == t->cpu[p_list[i]].capacity && p_list[j] < p_list[i])) { unsigned x = p_list[i]; p_list[i] = p_list[j]; p_list[j] = x; }
  // How many E vCPUs: all the host's when every core gets a vCPU; otherwise one in four, at least
  // one (the boot CPU of an iPhone is an E core and XNU's AMP scheduler wants both kinds), none when
  // the host has no little cores or there is one vCPU.
  unsigned total = ne + np, n_e;
  if (!ne || nvcpu == 1) n_e = 0;
  else if (nvcpu >= total) n_e = ne;
  else { n_e = nvcpu / 4; if (!n_e) n_e = 1; if (n_e > ne) n_e = ne; }
  unsigned n_p = nvcpu - n_e;
  bool one_to_one = pin && n_e <= ne && n_p <= np;
  for (unsigned i = 0; i < n_e; i++) vcpu_from(t, one_to_one ? 1ull << e_list[i] : e_mask, 'E', &plan->v[i]);
  for (unsigned i = 0; i < n_p; i++) vcpu_from(t, one_to_one ? 1ull << p_list[i] : p_mask, 'P', &plan->v[n_e + i]);
  plan->nvcpu = nvcpu; plan->n_e = n_e; plan->n_p = n_p;
  return 0;
}

static uint64_t mask_of(const br_cpu_topology *t, char type)
{
  uint64_t m = 0;
  for (unsigned i = 0; i < t->ncpu; i++) if (t->cpu[i].present && t->cpu[i].type == type) m |= 1ull << i;
  return m;
}

static unsigned rank_of(const br_host_cpu *c) { return c->capacity ? c->capacity : c->max_khz / 1000; }

bool br_cpu_weak_little(const br_cpu_topology *t)
{
  unsigned little = 0, best = 0;
  for (unsigned i = 0; i < t->ncpu; i++) {
    const br_host_cpu *c = &t->cpu[i];
    if (!c->present) continue;
    if (c->type == 'E' && rank_of(c) > little) little = rank_of(c);
    if (rank_of(c) > best) best = rank_of(c);
  }
  return little && little * 2 < best;
}

void br_cpu_plan_widen_e(br_cpu_plan *plan, const br_cpu_topology *t)
{
  const uint64_t all = mask_of(t, 'E') | mask_of(t, 'P');
  for (unsigned i = 0; i < plan->n_e; i++) plan->v[i].affinity = all;
}

// The CPUs of the frequency domain with the highest (top = true) or lowest top clock among `mask`.
static uint64_t domain_by_clock(const br_cpu_topology *t, uint64_t mask, bool top)
{
  uint32_t best = 0;
  unsigned policy = ~0u;
  for (unsigned i = 0; i < t->ncpu; i++) {
    if (!(mask >> i & 1)) continue;
    uint32_t khz = t->cpu[i].max_khz;
    if (policy == ~0u || (top ? khz > best : khz < best)) { best = khz; policy = t->cpu[i].policy; }
  }
  uint64_t out = 0;
  for (unsigned i = 0; i < t->ncpu; i++) if (mask >> i & 1 && t->cpu[i].policy == policy) out |= 1ull << i;
  return out;
}

uint64_t br_cpu_thermal_mask(const br_cpu_topology *t, char type, unsigned cap)
{
  uint64_t e = 0, p = 0;
  for (unsigned i = 0; i < t->ncpu; i++) {
    if (!t->cpu[i].present) continue;
    if (t->cpu[i].type == 'E') e |= 1ull << i; else p |= 1ull << i;
  }
  if (type == 'E' && e) return e;                       // the E cores are the floor of every step
  uint64_t m = p;
  // Step 1 leaves the fastest domain; when the P cores are one domain (the S25's two 4.47 GHz cores) nothing of P is left,
  // and the step moves the P vCPUs to the E cores instead of doing nothing.
  if (cap >= 1) { const uint64_t rest = p & ~domain_by_clock(t, p, true); m = rest ? rest : e ? e : p; }
  if (cap >= 2) m = (m & p ? domain_by_clock(t, m & p, false) : 0) | e;
  if (cap >= 3 && e) m = e;
  return m;
}

void br_cpu_plan_cap(br_cpu_plan *plan, const br_cpu_plan *base, const br_cpu_topology *t, unsigned cap)
{
  uint64_t e = 0;
  for (unsigned i = 0; i < t->ncpu; i++) if (t->cpu[i].present && t->cpu[i].type == 'E') e |= 1ull << i;
  for (unsigned i = 0; i < base->nvcpu && i < BR_MAX_VCPUS; i++) {
    uint64_t want = base->v[i].affinity, allowed = br_cpu_thermal_mask(t, base->v[i].type, cap);
    // A widened E vCPU (br_cpu_plan_widen_e): the whole mask at cap 0, at a step the little cores and what a P vCPU keeps.
    if (base->v[i].type == 'E' && (want & ~e)) allowed = cap ? br_cpu_thermal_mask(t, 'P', cap) | e : want;
    uint64_t mask = want & allowed ? want & allowed : allowed ? allowed : want;
    // The cores a step adds of the other kind (step 2's E cores for a P vCPU) are the vCPU's too: intersected with its
    // own kind's mask they were lost, and the phone's six P vCPUs ran on two cores at "trapping" (0x60, 2026-11-13)
    // where the step means four (0x63).
    const uint64_t kind = base->v[i].type == 'E' ? e : ~e;
    if (want & allowed) mask |= allowed & ~kind;
    __atomic_store_n(&plan->v[i].affinity, mask, __ATOMIC_RELEASE);
  }
}

uint64_t br_cpu_pin_mask(const br_cpu_plan *plan, const br_cpu_plan *base, unsigned vcpu)
{
  if (vcpu >= plan->nvcpu || vcpu >= BR_MAX_VCPUS) return 0;
  const uint64_t mask = __atomic_load_n(&plan->v[vcpu].affinity, __ATOMIC_ACQUIRE);   // the thermal step may change it
  if (!mask) return mask;
  // A mask with none of the cores of the vCPU's own kind (the S25's P vCPUs on the E cores at step 1) has no rank to take:
  // by rank the two P vCPUs stacked on cpu0 and cpu1 with E vCPUs 0 and 1 while cpu2-5 had one vCPU each. Linux spreads them.
  uint64_t own = 0;
  for (unsigned j = 0; j < base->nvcpu && j < BR_MAX_VCPUS; j++) if (base->v[j].type == base->v[vcpu].type) own |= base->v[j].affinity;
  if (!(mask & own)) return mask;
  // A widened E vCPU is not pinned: by rank it would sit on a little core again.
  if (base->v[vcpu].type == 'E') {
    uint64_t p = 0;
    for (unsigned j = 0; j < base->nvcpu && j < BR_MAX_VCPUS; j++) if (base->v[j].type == 'P') p |= base->v[j].affinity;
    if (mask & p) return mask;
  }
  unsigned rank = 0, same = 0;
  for (unsigned j = 0; j < base->nvcpu && j < BR_MAX_VCPUS; j++) {
    if (base->v[j].type != base->v[vcpu].type) continue;
    if (j < vcpu) rank++;
    same++;
  }
  // One core each only while there are enough: with more vCPUs of a kind than cores in the mask (a thermal step), a
  // pinned vCPU waits behind the others on its core while another core of the mask idles, and a vCPU preempted while
  // it holds a kernel lock holds up every vCPU spinning on that lock (phone, 2026-11-13: three P vCPUs on each of two
  // cores at "trapping"; interrupts up to 953 ms, system calls up to 639 ms). Then the whole mask: Linux spreads them.
  if (same > (unsigned)__builtin_popcountll(mask)) return mask;
  for (unsigned i = 0; i < 64; i++) if (mask >> i & 1 && rank-- == 0) return 1ull << i;
  return mask;
}

bool br_cpu_plan_even(br_cpu_plan *plan, unsigned ncpu, uint64_t allowed)
{
  if (ncpu > BR_MAX_VCPUS) ncpu = BR_MAX_VCPUS;
  const uint64_t first = ncpu >= 64 ? ~0ull : (1ull << ncpu) - 1;
  const bool pinned = (first & ~allowed) == 0;
  plan->nvcpu = ncpu;
  for (unsigned i = 0; i < ncpu; i++) __atomic_store_n(&plan->v[i].affinity, pinned ? 1ull << i : allowed, __ATOMIC_RELEASE);
  return pinned;
}

int br_cpu_place(int tid, const br_cpu_plan *plan, unsigned index)
{
  if (index >= plan->nvcpu) return -EINVAL;
  cpu_set_t set;
  CPU_ZERO(&set);
  const uint64_t mask = __atomic_load_n(&plan->v[index].affinity, __ATOMIC_ACQUIRE);   // br_cpu_plan_cap may change it
  for (unsigned i = 0; i < 64 && i < CPU_SETSIZE; i++) if (mask >> i & 1) CPU_SET(i, &set);
  return sched_setaffinity(tid, sizeof set, &set) ? -errno : 0;
}

unsigned br_cpu_util_for(const br_cpu_plan *plan, unsigned index, uint32_t khz)
{
  if (index >= plan->nvcpu || !khz) return 0;
  const br_vcpu *v = &plan->v[index];
  if (!v->max_khz || khz >= v->max_khz) return v->capacity > 1024 ? 1024 : v->capacity;
  return (unsigned)((uint64_t)v->capacity * khz / v->max_khz);
}

// struct sched_attr of sched_setattr(2), as far as the utilisation clamps (Linux 5.3).
struct br_sched_attr {
  uint32_t size, sched_policy;
  uint64_t sched_flags;
  int32_t  sched_nice;
  uint32_t sched_priority;
  uint64_t sched_runtime, sched_deadline, sched_period;
  uint32_t sched_util_min, sched_util_max;
};
#define BR_SCHED_FLAG_KEEP_ALL       0x18u       // KEEP_POLICY | KEEP_PARAMS
#define BR_SCHED_FLAG_UTIL_CLAMP_MIN 0x20u
#define BR_SCHED_FLAG_UTIL_CLAMP_MAX 0x40u

#if defined(__linux__) && defined(SYS_sched_setattr) && defined(SYS_sched_getattr)
// The thread's current clamps; false when Linux does not say (no sched_getattr, or an attr without the clamps).
static bool util_clamps(int tid, uint32_t *min, uint32_t *max)
{
  struct br_sched_attr attr;
  memset(&attr, 0, sizeof attr);
  if (syscall(SYS_sched_getattr, tid, &attr, sizeof attr, 0) || attr.size < sizeof attr) return false;
  *min = attr.sched_util_min; *max = attr.sched_util_max;
  return true;
}
#endif

int br_cpu_request(int tid, const br_cpu_plan *plan, unsigned index, uint32_t khz)
{
  if (index >= plan->nvcpu) return -EINVAL;
#if defined(__linux__) && defined(SYS_sched_setattr)
  struct br_sched_attr attr = { .size = sizeof attr, .sched_flags = BR_SCHED_FLAG_KEEP_ALL | BR_SCHED_FLAG_UTIL_CLAMP_MIN,
                                .sched_util_min = br_cpu_util_for(plan, index, khz) };
#ifdef SYS_sched_getattr
  // Linux refuses a floor above the thread's ceiling (EINVAL): under a thermal ceiling the hint is lowered to it.
  uint32_t cur_min, cur_max;
  if (util_clamps(tid, &cur_min, &cur_max) && cur_max > 0 && attr.sched_util_min > cur_max) attr.sched_util_min = cur_max;
#endif
  return syscall(SYS_sched_setattr, tid, &attr, 0) ? -errno : 0;
#else
  (void)tid; (void)khz;
  return -ENOSYS;
#endif
}

unsigned br_cpu_util_ceiling(const br_cpu_topology *t, uint64_t mask, unsigned pct)
{
  if (pct >= 100 || !mask) return 1024;
  unsigned best = 0;
  for (unsigned i = 0; i < t->ncpu && i < 64; i++) {
    if (!(mask >> i & 1)) continue;
    const unsigned c = t->cpu[i].capacity ? t->cpu[i].capacity : 1024;
    if (c > best) best = c;
  }
  if (!best) return 1024;
  return (best > 1024 ? 1024 : best) * pct / 100;
}

int br_cpu_util_max(int tid, unsigned util)
{
#if defined(__linux__) && defined(SYS_sched_setattr) && defined(SYS_sched_getattr)
  if (util > 1024) util = 1024;
  uint32_t cur_min = 0, cur_max;
  if (!util_clamps(tid, &cur_min, &cur_max)) cur_min = 0;
  struct br_sched_attr attr = { .size = sizeof attr,
                                .sched_flags = BR_SCHED_FLAG_KEEP_ALL | BR_SCHED_FLAG_UTIL_CLAMP_MIN | BR_SCHED_FLAG_UTIL_CLAMP_MAX,
                                .sched_util_min = cur_min < util ? cur_min : util, .sched_util_max = util };
  return syscall(SYS_sched_setattr, tid, &attr, 0) ? -errno : 0;
#else
  (void)tid; (void)util;
  return -ENOSYS;
#endif
}

// ---- the virtual cpufreq device -----------------------------------------------------------------
// Register layout of Linux's virtual-cpufreq driver, which UniXNU-droidvm's DroidVMCpufreq.c uses
// (https://github.com/Droid-VM/UniXNU-droidvm f9121cd, package/DroidVMCpufreq.c): per vCPU window
// 0x00 current kHz, 0x04 set kHz (write), 0x08 table length, 0x0c table select, 0x10 table read,
// 0x14 performance domain.
struct br_cpufreq {
  br_cpu_plan plan;
  int (*tid_of)(unsigned vcpu);
  uint32_t select[BR_MAX_VCPUS], requested[BR_MAX_VCPUS];
};

br_cpufreq *br_cpufreq_create(const br_cpu_plan *plan, int (*tid_of)(unsigned vcpu))
{
  br_cpufreq *d = calloc(1, sizeof *d);
  if (!d) return NULL;
  d->plan = *plan;
  d->tid_of = tid_of;
  return d;
}

void br_cpufreq_destroy(br_cpufreq *d) { free(d); }

uint64_t br_cpufreq_read(br_cpufreq *d, uint64_t offset, unsigned size)
{
  unsigned cpu = (unsigned)(offset / BR_CPUFREQ_WINDOW), reg = (unsigned)(offset % BR_CPUFREQ_WINDOW);
  (void)size;
  if (cpu >= d->plan.nvcpu) return 0;
  const br_vcpu *v = &d->plan.v[cpu];
  switch (reg) {
  case 0x00: return d->requested[cpu] ? d->requested[cpu] : v->max_khz;
  case 0x08: return v->nfreq;
  case 0x0c: return d->select[cpu];
  case 0x10: return d->select[cpu] < v->nfreq ? v->freq_khz[d->select[cpu]] : 0;
  case 0x14: return v->cluster_id;
  }
  return 0;
}

void br_cpufreq_write(br_cpufreq *d, uint64_t offset, unsigned size, uint64_t value)
{
  unsigned cpu = (unsigned)(offset / BR_CPUFREQ_WINDOW), reg = (unsigned)(offset % BR_CPUFREQ_WINDOW);
  (void)size;
  if (cpu >= d->plan.nvcpu) return;
  if (reg == 0x0c) d->select[cpu] = (uint32_t)value;
  else if (reg == 0x04) {
    uint32_t khz = (uint32_t)value;
    // The lowest table entry is "no request": the governor is left alone.
    if (khz <= d->plan.v[cpu].min_khz || (d->plan.v[cpu].nfreq && khz <= d->plan.v[cpu].freq_khz[0])) khz = 0;
    if (__atomic_exchange_n(&d->requested[cpu], khz, __ATOMIC_ACQ_REL) == khz) return;
    int rc = br_cpu_request(d->tid_of ? d->tid_of(cpu) : 0, &d->plan, cpu, khz);
    if (rc && rc != -ENOSYS) br_log(2, "cpufreq: vCPU %u: uclamp for %u kHz: %s", cpu, khz, strerror(-rc));
  }
}

uint32_t br_cpufreq_requested(const br_cpufreq *d, unsigned vcpu)
{
  return vcpu < d->plan.nvcpu ? __atomic_load_n(&d->requested[vcpu], __ATOMIC_ACQUIRE) : 0;
}
