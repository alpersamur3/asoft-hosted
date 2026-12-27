// SPDX-License-Identifier: MIT
// The guest's display tick on the panel's vsync (asoft-vsync-lock=1, ASOFT_VSYNC_LOCK; off by default). The decision logic
// only: no clocks, no threads, no sockets; display.c feeds it and tests/test_vsynclock.c drives it on made-up times.
//
// Why: the guest kernel's NativeLegacyDisplay ticks CoreAnimation from a work-loop timer at sheng-vsync=HZ, 1/HZ s apart on
// its own clock and at the phase of the first vsync client's registration (NativeLegacyDisplay.cpp armVsync/vsyncTick),
// unrelated to the panel's refresh (120.149 Hz on the S25 against the tick's 120.000). The guest's frames therefore reach
// surfaceflinger at a phase that walks through the refresh about every 7 s: near the latch deadline two frames share a
// refresh (one is never shown) or wait a whole refresh.
//
// How: the helper sends the panel's vsync times (XHDV: Choreographer's expected present times, about every 100 ms) and,
// for every frame it showed, the present time and how long before it surfaceflinger latched the frame (XHDT). From them:
//   1. the panel's grid: least squares over the last anchors (period and phase), re-acquired on a period change (120/60 Hz);
//   2. the tick's period: the panel's, or a whole multiple of it when the panel is faster than the guest's rate (the
//      guest is never ticked faster than sheng-vsync told it);
//   3. the tick's phase: a closed loop on the guest's own hand-offs (the moment a frame is named to the helper): their mode
//      is put `margin` before the latch deadline, which is `latch` (measured: present - latch time, + transport) before
//      the actual present, which is `d` (measured: actual - expected present) after the vsync times' grid. The phase moves
//      at most `slew` per update, so a correction is never a jump of the tick;
//   4. a page the guest kernel reads at every tick (struct xh_vsync_page, its address on the kernel's command line as
//      asoft-vsync=0x...): the next tick is the first grid point after the tick that ran. While the page is not locked or
//      its grid is older than `stale` (the helper went away, the app is not in front), the kernel keeps its own cadence.
#ifndef XNUHOST_VSYNCLOCK_H
#define XNUHOST_VSYNCLOCK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// ---- the page shared with the guest kernel (asoft-hosted kernel/hosted-patches/display/OneiOSDisplay.cpp) ----------------
// Host memory the kernel reads directly (a hosted kernel runs in xnuhost's address space). xnuhost writes the first block
// under a sequence count (odd while it writes; the kernel's read is good when seq was even and the same before and after),
// the kernel writes only the k_ fields, one writer each. Times are the guest's mach_absolute_time (guest ticks).
#define XH_VSYNC_MAGIC   0x4c535641u               // "AVSL"
#define XH_VSYNC_VERSION 1u
#define XH_VSYNC_LOCKED  1u                        // flags: the grid below is the panel's; else the kernel's own cadence
#define XH_VSYNC_LATE_BINS 8
struct xh_vsync_page {
  uint32_t magic, version;                         // 0x00
  uint32_t seq, flags;                             // 0x08
  uint64_t anchor;                                 // 0x10 a tick's due time; the ticks are anchor + k * period (k >= 0)
  uint64_t period_q32;                             // 0x18 the tick's period in guest ticks << 32
  uint64_t valid_until;                            // 0x20 no tick on this grid at or after it: the kernel's own cadence then
  uint64_t gen;                                    // 0x28 counts the grids published (a new lock, a new period)
  uint64_t host_reserved[2];                       // 0x30
  // written by the kernel only
  uint64_t k_ticks;                                // 0x40 ticks it put on the grid
  uint64_t k_own;                                  // 0x48 ticks on its own cadence (page not locked, stale, or torn)
  uint64_t k_last_tick;                            // 0x50 when the last tick ran (its mach_absolute_time)
  uint64_t k_last_due;                             // 0x58 the due time of the next tick it armed on the grid
  uint64_t k_late[XH_VSYNC_LATE_BINS];             // 0x60 grid ticks by how late they ran: <50 us, <100, <250, <500, <1 ms, <2, <4, more
  uint64_t k_skipped;                              // 0xa0 grid points passed over (a tick that ran more than half a period late)
  uint64_t k_version;                              // 0xa8 the kernel's side: XH_VSYNC_VERSION once it took the page
  uint64_t kernel_reserved[2];                     // 0xb0
};                                                 // 0xc0
_Static_assert(sizeof(struct xh_vsync_page) == 0xc0, "the kernel has its own copy of this layout");
_Static_assert(offsetof(struct xh_vsync_page, k_ticks) == 0x40, "the kernel has its own copy of this layout");
_Static_assert(offsetof(struct xh_vsync_page, k_late) == 0x60, "the kernel has its own copy of this layout");

// ---- the controller ------------------------------------------------------------------------------------------------------
typedef struct {
  int64_t nominal_ns;                              // the guest's tick as the kernel was told (1e9 / sheng-vsync)
  int64_t margin_ns;                               // the hand-offs' mode this long before the latch deadline (0: 3000 us)
  int64_t latch_ns;                                // the latch deadline's distance before an actual present until measured (0: 9100 us)
  int64_t transport_ns;                            // hand-off -> the transaction at surfaceflinger (0: 400 us)
  int64_t stale_ns;                                // the grid is given up this long after the last vsync time (0: 500 ms)
  int64_t slew_ns;                                 // the most the tick's phase moves per published update (0: 100 us)
  int64_t lead_ns;                                 // > 0: a fixed tick phase, this long before a vsync time; 0: the loop
  int64_t render_ns;                               // the tick -> hand-off guess until measured (0: 4000 us)
} xh_vlock_cfg;

#define XH_VL_ANCHORS 16                           // ~1.6 s of vsync times at the helper's 100 ms
#define XH_VL_WINDOW 512                           // hand-offs (and their tick -> hand-off times) of one second
#define XH_VL_SAMPLES 128                          // presents kept for the medians
#define XH_VL_HISTORY 256                          // hand-off times by sequence, for the presents
enum { XH_VL_NONE, XH_VL_ACQUIRE, XH_VL_LOCKED };

typedef struct {
  xh_vlock_cfg cfg;
  int state;
  const char *why;                                 // the last reason it is not locked (a static string)
  // the panel's grid, CLOCK_MONOTONIC ns
  int64_t at[XH_VL_ANCHORS];
  unsigned na, bad;
  double period;                                   // fitted panel period (0: none yet)
  double base;                                     // a grid point: the newest anchor's fitted time
  double rms;                                      // the fit's residual
  int64_t hint;                                    // the helper's period hint (0: none)
  int64_t last_rx;                                 // when the newest anchor came
  uint64_t anchors, ignored, resets, rate_changes, locks, losses;
  // the tick
  unsigned mult;                                   // ticks are mult panel periods apart
  double offset, goal;                             // tick due = grid point + offset (ns); goal: where the loop wants it
  bool placed;                                     // offset has been set for this lock
  uint64_t gen;
  // this second's hand-offs (absolute ns) and tick -> hand-off times (ns)
  int64_t ho[XH_VL_WINDOW];
  unsigned nho;
  int64_t r[XH_VL_WINDOW];
  unsigned nr;
  uint64_t handoffs;
  struct { uint32_t seq; int64_t t; } hist[XH_VL_HISTORY];
  unsigned hist_next;
  // presents (XHDT): medians over the last XH_VL_SAMPLES
  int64_t dsamp[XH_VL_SAMPLES], lsamp[XH_VL_SAMPLES];
  unsigned nd, nl, dnext, lnext;
  int64_t hp[XH_VL_WINDOW];                        // this second's hand-off -> present times
  unsigned nhp;
  uint64_t presents, unlatched, unmatched;
  uint64_t sec_presents, sec_unlatched;
  // the once-a-second line
  int64_t report_at;
  uint64_t k_ticks0, k_own0, k_late0[XH_VSYNC_LATE_BINS], k_skipped0;
  unsigned quiet_kernel;                           // seconds with frames and no tick seen by the kernel's side
  double last_err, last_mode;
  bool have_err;
} xh_vlock;

typedef struct {
  bool locked;
  int64_t anchor_ns;                               // a tick's due time, at or before now
  double period_ns;                                // the tick's period
  int64_t valid_until_ns;
} xh_vlock_grid;

void xh_vlock_init(xh_vlock *v, const xh_vlock_cfg *cfg);
// A vsync time t (an expected present time of the panel) that came at now; hint: the panel's period the helper saw, 0 = none.
void xh_vlock_vsync(xh_vlock *v, int64_t t, int64_t hint, int64_t now);
// A frame named to the helper at now with sequence seq; since_tick: now minus the guest's last tick, < 0 = not known.
void xh_vlock_handoff(xh_vlock *v, uint32_t seq, int64_t now, int64_t since_tick);
// The helper's report for frame seq: shown at present (CLOCK_MONOTONIC ns), latched latch_before ns before it (< 0: not
// known); present <= 0: the frame was not latched (replaced before surfaceflinger took it).
void xh_vlock_present(xh_vlock *v, uint32_t seq, int64_t present, int64_t latch_before, int64_t now);
// The tick's grid at now (locked false: the kernel's own cadence). Moves the phase one slew step toward the loop's goal.
xh_vlock_grid xh_vlock_step(xh_vlock *v, int64_t now);
// The grid into the page, in guest ticks: now_ns and now_ticks are one moment on both clocks, ticks_hz the guest's rate.
void xh_vlock_publish(xh_vlock *v, const xh_vlock_grid *g, struct xh_vsync_page *page, int64_t now_ns, uint64_t now_ticks, uint64_t ticks_hz);
// Once a second (true, with the line): the loop's correction from this second's hand-offs, and the state.
bool xh_vlock_report(xh_vlock *v, int64_t now, const struct xh_vsync_page *page, char *line, size_t size);

// Pieces the tests check by themselves.
double xh_vlock_phase_mode(const double *x, unsigned n, double period, unsigned *near);   // the mode of phases in [0, period)
double xh_vlock_target(const xh_vlock *v);       // the hand-offs' wanted phase on the vsync times' grid, in [0, period)
double xh_vlock_latch(const xh_vlock *v);        // the latch deadline's distance before an actual present (measured or cfg)
double xh_vlock_d(const xh_vlock *v);            // actual - expected present (measured, else 0)

#endif
