// SPDX-License-Identifier: MIT
// Frame pacing for the display helper's buffers (asoft-pacing=1|2; off by default). The decision logic only: no clocks, no
// threads, no sockets; display.c owns those and passes the times in (CLOCK_MONOTONIC, ns), so tests/test_pacing.c can run it
// on made-up times.
//
// What it works from (the pacing study of 2026-12-12 on the iOS 27 runs of 2026-12-11, S25 Ultra): surfaceflinger presents a frame the helper
// names at s on the first panel grid point T that is at least s + lead (lead about 9 ms: its latch comes about 1.1 refreshes
// before the present), and when two frames fall on the same grid point only the later one is ever shown. The guest hands over
// 70-77 frames a second in a 120 Hz tick of its own whose period is within 0.1 % of the panel's, so its frames sit at a nearly
// constant phase against the grid for seconds and, near the latch deadline, 3-5 % of them (8-14 % in the home pages' bursts)
// share a grid point with the next frame and are never shown.
//
// The grid (anchor, period) comes from the helper, which reads the panel's expected present times off Android's Choreographer
// and sends one every 100 ms (XHDV). A frame handed over at `now` is given a slot, the index of the grid point it will be
// presented on if it is sent at once. Where that slot is the one the previous frame has, the frame is moved to the next slot and
// held until the window of that slot opens (the helper then gets it in time for exactly that present), instead of being
// replaced by it. Mode 1 does this only for a frame that came within `burst` of the one before it (a pair: it is followed by a
// gap, so the hold drains); mode 2 does it for every frame and also moves a frame that lies within `margin` of its slot's
// deadline into the next slot, at the price of keeping one refresh of delay on a steady run of frames. Not synced (no helper
// grid, or none for 2 s): every frame goes out at once, as with pacing off.
#ifndef XNUHOST_PACING_H
#define XNUHOST_PACING_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define XH_PACE_MAX 3                       // the most frames held (settings: 1..XH_PACE_MAX)
#define XH_PACE_STALE_NS 2000000000ll       // a grid older than this is not used

typedef struct {
  int64_t id;                               // the caller's (a buffer index)
  int64_t slot;                             // the grid point it is meant for
  int64_t handed;                           // when it was handed over
  int64_t send_at;                          // when it goes to the helper (never before the frame before it)
} xh_pace_item;

typedef struct {
  // settings
  int     mode;                             // 0 off, 1 pairs, 2 every shared or near-deadline frame
  int64_t lead_ns, margin_ns, burst_ns;
  unsigned depth;
  int64_t nominal_ns;                       // the panel's period as configured (1e9 / hz)
  // the grid
  int64_t anchor_ns, period_ns, anchor_seen_ns;
  int64_t epoch;                            // grid points counted since the first anchor: a slot number stays the same when the anchor moves
  unsigned anchors, resets, off_grid;
  // the frames held, oldest first, and the slot of the frame sent last, and when the latest frame was handed
  xh_pace_item q[XH_PACE_MAX];
  unsigned n;
  int64_t sent_slot, last_handed;
  // counters of the report's window
  int64_t window_start_ns;
  uint64_t handed, sent, held, dropped, shared, near_deadline, unsynced, capped;
  int64_t hold_sum_ns, hold_max_ns;
  // totals, for the end of a session
  uint64_t total_handed, total_sent, total_dropped, total_shared;
} xh_pace;

#define XH_PACE_LEAD_NS   9000000ll         // frame sent -> first grid point it can still make is this far ahead of it
#define XH_PACE_MARGIN_NS 1000000ll         // mode 2: a frame this close to its slot's deadline goes into the next slot
#define XH_PACE_BURST_NS  5000000ll         // mode 1: a frame this soon after the last one is a pair

// A zero lead/margin/burst/depth takes the default. hz 0: 120.
void xh_pace_init(xh_pace *p, int mode, unsigned hz, int64_t lead_ns, int64_t margin_ns, int64_t burst_ns, unsigned depth);
// A panel vsync (its expected present time, CLOCK_MONOTONIC ns) seen at now_ns. Anchors refine the grid: phase and period.
void xh_pace_vsync(xh_pace *p, int64_t t_ns, int64_t now_ns);
bool xh_pace_synced(const xh_pace *p, int64_t now_ns);
// A frame handed over. It is queued (held, or due at once: take it with xh_pace_take); *dropped is -1 or the id of the oldest
// held frame it replaced because the queue was full (that buffer is free again). Returns the frame's slot (0 when not synced).
int64_t xh_pace_submit(xh_pace *p, int64_t id, int64_t now_ns, int64_t *dropped);
// The oldest held frame when it is due: true with *id (and the counters), else false.
bool xh_pace_take(xh_pace *p, int64_t now_ns, int64_t *id);
// When the oldest held frame is due (ns), or -1.
int64_t xh_pace_next(const xh_pace *p);
// Empties the queue, returning each id through f (a session's end, a closed helper). The grid is kept.
unsigned xh_pace_flush(xh_pace *p, void (*f)(int64_t id, void *), void *arg);
// The window's line when it is at least 1 s old and had frames (true), and the window starts again.
bool xh_pace_report(xh_pace *p, int64_t now_ns, char *line, size_t n);
#endif
