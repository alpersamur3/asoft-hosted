// SPDX-License-Identifier: MIT
// The guest kernel's side of the vsync page (vsynclock.h), as asoft-hosted's kernel/hosted-patches/display/OneiOSDisplay.cpp
// has it: the text between the BEGIN and END lines is copied there unchanged (C and C++ alike), so that the host tests
// (tests/test_vsynclock.c) run the arithmetic the kernel runs. Times are guest ticks (mach_absolute_time).
#ifndef XNUHOST_VSYNCLOCK_KERNEL_H
#define XNUHOST_VSYNCLOCK_KERNEL_H
#include "vsynclock.h"

// ---- BEGIN asoft-vsync kernel side ----
// The page as it is now, or false (not locked, torn four times in a row, another layout).
static inline bool asoft_vsync_read(const volatile struct xh_vsync_page *p, uint64_t *anchor, uint64_t *period_q32, uint64_t *until)
{
  for (int tries = 0; tries < 4; tries++) {
    const uint32_t s1 = __atomic_load_n(&p->seq, __ATOMIC_ACQUIRE);
    if (s1 & 1) continue;
    const uint32_t flags = p->flags;
    *anchor = p->anchor;
    *period_q32 = p->period_q32;
    *until = p->valid_until;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    const uint32_t s2 = __atomic_load_n(&p->seq, __ATOMIC_RELAXED);
    if (s1 != s2) continue;
    return p->magic == XH_VSYNC_MAGIC && p->version == XH_VSYNC_VERSION && (flags & XH_VSYNC_LOCKED);
  }
  return false;
}

// The tick that ran at now had been due at due (0: not known). The next tick's due time on the page's grid: the first grid
// point after now that is also more than half a period after due (so that one grid point never gets two ticks), with the
// grid's period in whole ticks for the clients' interval; false: the kernel's own cadence (not locked, stale, odd values).
static inline bool asoft_vsync_next_due(const volatile struct xh_vsync_page *p, uint64_t now, uint64_t due, uint64_t *next, uint64_t *interval)
{
  uint64_t anchor, period, until;
  if (!asoft_vsync_read(p, &anchor, &period, &until)) return false;
  const uint64_t T = (period + (1ull << 31)) >> 32;
  if (T < 1000 || T > (1ull << 28) || now < anchor || now >= until) return false;   // 1000 ticks: 42 us at 24 MHz
  uint64_t from = now + 1;
  if (due && due < now + T && due + T / 2 > from) from = due + T / 2;
  if (from - anchor >= (1ull << 31)) return false;                                     // a grid far in the past: stale
  const uint64_t k = (((from - anchor) << 32) + period - 1) / period;                  // ceil((from - anchor) / T exact)
  const uint64_t at = anchor + ((k * period) >> 32);
  if (at >= until) return false;
  *next = at;
  *interval = T;
  return true;
}

// The bookkeeping of a grid tick that ran late_ns after its due time; skipped: grid points passed over.
static inline void asoft_vsync_count(volatile struct xh_vsync_page *p, uint64_t late_ns, uint64_t skipped)
{
  static const uint64_t edges[XH_VSYNC_LATE_BINS - 1] = { 50000, 100000, 250000, 500000, 1000000, 2000000, 4000000 };
  unsigned bin = 0;
  while (bin < XH_VSYNC_LATE_BINS - 1 && late_ns >= edges[bin]) bin++;
  p->k_late[bin] = p->k_late[bin] + 1;
  if (skipped) p->k_skipped = p->k_skipped + skipped;
}
// ---- END asoft-vsync kernel side ----

#endif
