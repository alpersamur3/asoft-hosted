// The pressure bridge (asoft, 2026-12-12): the host's memory state becomes a size the guest is asked to give up.
//
// The guest's RAM is a memfd: Linux cannot drop any page of it (XNU's file cache, its shared cache, everything is
// shmem to Linux), it can only swap them out (zram on a phone). Free-page reporting (kernel 0058, discard.c) returns
// only pages XNU has freed, and XNU frees none while it has room: its file cache fills the RAM it was given. So when
// the HOST is short, the guest must be told: xnuhost watches the host and keeps a target, the bytes it wants the guest
// to hold in a balloon (pages XNU takes off its own free queue and gives back through ram_discard: XNU's pageout
// then drops file cache, compresses, and memorystatus ends idle daemons, as under any memory pressure of its own).
// The guest's kernel (asoft hosted 0093) asks for the target once a second with the ram_target host call and reports
// what it holds and what its memorystatus still calls available; it never lets that fall under its own floor
// (asoft-balloon-floor), whatever the host asks.
//
// The target rises by asoft-pressure-step MiB per look (every 2 s) while
//   - the host's MemAvailable is under asoft-pressure-low MiB, or
//   - the host has swapped out more than asoft-pressure-swap MiB of the guest's RAM (read every 10 s with mincore:
//     a page of XNU's cache in zram is memory paid twice) and its MemAvailable is not above asoft-pressure-high,
// up to asoft-pressure-max MiB; it falls by a quarter of the step per look while MemAvailable is above
// asoft-pressure-high. In between it stays.
//
// What is swapped out does not count while the host has room (2026-12-31). Android swaps pages out early and brings them
// back only when they are touched, so the swapped part stays over its limit for the whole session on a phone with 1.5 to
// 2.7 GiB available: the target went to 776 of 1024 MiB on a Galaxy S25 (iPhone Duo) and never left 1024 MiB on a Galaxy
// Fold 8, and iOS, left with some 30 MiB free, spent its CPUs on pageout.
//
// The pressure note (kernel 0095): while the host is still short with the target at its most, the answer carries
// XH_RAM_TARGET_SHORT (only to a kernel that set it in its report: 0095) and the guest holds its memorystatus level at warning. The balloon alone left the guest's
// available memory above its warning threshold, so nothing in the guest gave back what it keeps: the render server's
// empty GPU blocks and Turnip's cache of freed BOs (wired pages the balloon cannot take), the apps' caches.
//
// Settings (xnuhost.conf, dev-args, --set; MiB; 0 = the default named here), each also as an environment variable
// (ASOFT_PRESSURE, ASOFT_PRESSURE_LOW, ...) that a --set wins over:
//   asoft-pressure=0|1        1
//   asoft-pressure-low        8 % of the host's MemTotal, at least 600
//   asoft-pressure-high       low + half of low
//   asoft-pressure-swap       256
//   asoft-pressure-max        a quarter of the guest's RAM
//   asoft-pressure-step       32
//   asoft-pressure-note=0|1   1   (0: the target alone, as a kernel without 0095 needs)
// Portable: the decision (xh_pressure_next, xh_pressure_defaults) is host-tested.
#include "xnuhost.h"
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MIB(x) ((unsigned long long)((x) >> 20))
#define LOOK_MS 2000u
#define SWAP_LOOK_MS 10000u

static struct {
  bool on;
  xh_pressure_cfg cfg;
  const char *meminfo;
  uint64_t target;                       // atomic: bytes the guest is asked to hold
  uint64_t guest_held, guest_available;  // atomic: the guest's last report
  uint64_t asks;                         // atomic: ram_target calls
  uint64_t since, swap_since, swapped, available, rises, falls, peak, notes;
  bool said, note, short_now;          // short_now: atomic
} P;

static uint64_t now_ms(void)
{
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

// What an unset (0) setting becomes: from the host's MemTotal and the guest's RAM.
void xh_pressure_defaults(xh_pressure_cfg *c, uint64_t host_total, uint64_t guest_ram)
{
  const uint64_t mib = 1ull << 20;
  if (!c->low) { c->low = host_total / 100 * 8; if (c->low < 600 * mib) c->low = 600 * mib; }
  if (!c->high || c->high < c->low) c->high = c->low + c->low / 2;
  if (!c->swap) c->swap = 256 * mib;
  if (!c->max) c->max = guest_ram / 4;
  if (c->max > guest_ram / 2) c->max = guest_ram / 2;         // never more than half of the guest, whatever was set
  if (!c->step) c->step = 32 * mib;
}

// Whether the guest is told to hold its pressure level at warning: the host is short and the target is at its most.
bool xh_pressure_short(const xh_pressure_cfg *c, uint64_t target, uint64_t available, uint64_t swapped)
{
  return (available < c->low || (swapped > c->swap && available <= c->high)) && target >= c->max;
}

// The next target from the last one, the host's MemAvailable and the guest RAM the host swapped out.
uint64_t xh_pressure_next(const xh_pressure_cfg *c, uint64_t target, uint64_t available, uint64_t swapped)
{
  if (available < c->low || (swapped > c->swap && available <= c->high)) {
    target = target + c->step;
    return target > c->max ? c->max : target;
  }
  if (available > c->high) {
    const uint64_t down = c->step / 4 ? c->step / 4 : 1;
    return target > down ? target - down : 0;
  }
  return target > c->max ? c->max : target;
}

static uint64_t setting(int from_set, const char *env)
{
  if (from_set >= 0) return (uint64_t)from_set << 20;
  const char *e = getenv(env);
  if (!e || !*e) return 0;
  char *end;
  unsigned long long v = strtoull(e, &end, 10);
  return *end || v > (1ull << 20) ? 0 : (uint64_t)v << 20;
}

void xh_pressure_init(const xh_config *c)
{
  memset(&P, 0, sizeof P);
  const char *e = getenv("ASOFT_PRESSURE");
  P.on = c->pressure >= 0 ? c->pressure != 0 : !(e && !strcmp(e, "0"));
  P.meminfo = c->ram_meminfo;
  P.cfg.low = setting(c->pressure_low, "ASOFT_PRESSURE_LOW");
  P.cfg.high = setting(c->pressure_high, "ASOFT_PRESSURE_HIGH");
  P.cfg.swap = setting(c->pressure_swap, "ASOFT_PRESSURE_SWAP");
  P.cfg.max = setting(c->pressure_max, "ASOFT_PRESSURE_MAX");
  P.cfg.step = setting(c->pressure_step, "ASOFT_PRESSURE_STEP");
  const char *n = getenv("ASOFT_PRESSURE_NOTE");
  P.note = c->pressure_note >= 0 ? c->pressure_note != 0 : !(n && !strcmp(n, "0"));
  uint64_t total = 0, available = 0;
  if (xh_meminfo(P.meminfo, &total, &available)) { P.on = false; LOGI("memory: asoft-pressure: off: no MemTotal to read"); return; }
  xh_pressure_defaults(&P.cfg, total, g_mem.ram_size);
  if (!P.on) { LOGI("memory: asoft-pressure: off (asoft-pressure=0)"); return; }
  LOGI("memory: asoft-pressure: on: the guest is asked to give up to %llu MiB back, %llu MiB a look (every %u ms), while the host's MemAvailable "
       "is under %llu MiB or more than %llu MiB of the guest's RAM is swapped out by the host; less again, whatever is swapped out, above %llu MiB; "
       "pressure note %s", MIB(P.cfg.max), MIB(P.cfg.step), LOOK_MS, MIB(P.cfg.low), MIB(P.cfg.swap), MIB(P.cfg.high), P.note ? "on" : "off");
}

// The main loop, about once a second.
void xh_pressure_tick(void)
{
  if (!P.on) return;
  const uint64_t t = now_ms();
  if (P.since && t - P.since < LOOK_MS) return;
  P.since = t;
  uint64_t total = 0, available = 0;
  if (xh_meminfo(P.meminfo, &total, &available)) return;
  P.available = available;
  if (!P.swap_since || t - P.swap_since >= SWAP_LOOK_MS) {
    P.swap_since = t;
    struct stat st;
    const uint64_t page = (uint64_t)sysconf(_SC_PAGESIZE);
    const uint64_t held = g_mem.fd >= 0 && fstat(g_mem.fd, &st) == 0 ? (uint64_t)st.st_blocks * 512 : 0;
    const uint64_t in_ram = xh_ram_resident(g_mem.host, g_mem.ram_size, page);
    P.swapped = held > in_ram ? held - in_ram : 0;
  }
  const uint64_t was = __atomic_load_n(&P.target, __ATOMIC_RELAXED), next = xh_pressure_next(&P.cfg, was, available, P.swapped);
  if (next > was) P.rises++;
  if (next < was) P.falls++;
  if (next > P.peak) P.peak = next;
  __atomic_store_n(&P.target, next, __ATOMIC_RELAXED);
  const bool sh = P.note && xh_pressure_short(&P.cfg, next, available, P.swapped);
  if (sh != __atomic_load_n(&P.short_now, __ATOMIC_RELAXED)) {
    P.notes++;
    LOGI("memory: asoft-pressure: %s: host MemAvailable %llu MiB, %llu MiB of the guest's RAM swapped out, target %llu MiB",
         sh ? "the guest is told to hold its pressure level at warning" : "the guest's pressure level is its own again",
         MIB(available), MIB(P.swapped), MIB(next));
  }
  __atomic_store_n(&P.short_now, sh, __ATOMIC_RELAXED);
  if (next && !was) LOGI("memory: asoft-pressure: begins: host MemAvailable %llu MiB (low %llu), %llu MiB of the guest's RAM swapped out (limit %llu)",
                         MIB(available), MIB(P.cfg.low), MIB(P.swapped), MIB(P.cfg.swap));
  if (!next && was) LOGI("memory: asoft-pressure: over: host MemAvailable %llu MiB, %llu MiB of the guest's RAM swapped out", MIB(available), MIB(P.swapped));
}

// The ram_target host call: the guest reports, the host answers with its target (bytes).
int64_t xh_pressure_ask(uint64_t guest_held, uint64_t guest_available)
{
  const bool reads_note = guest_held & (uint64_t)XH_RAM_TARGET_SHORT;    // kernel 0095
  guest_held &= ~(uint64_t)XH_RAM_TARGET_SHORT;
  __atomic_store_n(&P.guest_held, guest_held, __ATOMIC_RELAXED);
  __atomic_store_n(&P.guest_available, guest_available, __ATOMIC_RELAXED);
  __atomic_fetch_add(&P.asks, 1, __ATOMIC_RELAXED);
  if (!P.on) return 0;
  const int64_t target = (int64_t)__atomic_load_n(&P.target, __ATOMIC_RELAXED);
  return target && reads_note && __atomic_load_n(&P.short_now, __ATOMIC_RELAXED) ? target | XH_RAM_TARGET_SHORT : target;
}

// With the `memory:` lines (host-mem-log).
void xh_pressure_log(void)
{
  if (!P.on) return;
  const uint64_t asks = __atomic_load_n(&P.asks, __ATOMIC_RELAXED);
  if (!asks) {
    if (!P.said) LOGI("memory: asoft-pressure: the guest's kernel has not asked for the target yet (a kernel without asoft hosted 0093 never does)");
    P.said = true;
    return;
  }
  LOGI("memory: asoft-pressure: target %llu MiB (peak %llu, %llu rises, %llu falls, %llu notes%s); the guest holds %llu MiB in its balloon and calls %llu MiB "
       "available; host MemAvailable %llu MiB, %llu MiB of the guest's RAM swapped out; %llu asks",
       MIB(__atomic_load_n(&P.target, __ATOMIC_RELAXED)), MIB(P.peak), (unsigned long long)P.rises, (unsigned long long)P.falls,
       (unsigned long long)P.notes, __atomic_load_n(&P.short_now, __ATOMIC_RELAXED) ? ", warning held" : "",
       MIB(__atomic_load_n(&P.guest_held, __ATOMIC_RELAXED)), MIB(__atomic_load_n(&P.guest_available, __ATOMIC_RELAXED)), MIB(P.available),
       MIB(P.swapped), (unsigned long long)asks);
}
