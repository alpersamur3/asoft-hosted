// SPDX-License-Identifier: MIT
// Frame pacing: the decision logic (pacing.h). Times are CLOCK_MONOTONIC ns, passed in.
#include "pacing.h"
#include <stdio.h>
#include <string.h>

static int64_t floor_div(int64_t a, int64_t b)
{
  int64_t q = a / b;
  return (a % b != 0 && ((a < 0) != (b < 0))) ? q - 1 : q;
}

static int64_t ceil_div(int64_t a, int64_t b) { return -floor_div(-a, b); }

void xh_pace_init(xh_pace *p, int mode, unsigned hz, int64_t lead_ns, int64_t margin_ns, int64_t burst_ns, unsigned depth)
{
  memset(p, 0, sizeof *p);
  p->mode = mode < 0 ? 0 : mode > 2 ? 2 : mode;
  p->nominal_ns = 1000000000ll / (hz ? hz : 120);
  p->period_ns = p->nominal_ns;
  p->lead_ns = lead_ns > 0 ? lead_ns : XH_PACE_LEAD_NS;
  p->margin_ns = margin_ns > 0 ? margin_ns : XH_PACE_MARGIN_NS;
  p->burst_ns = burst_ns > 0 ? burst_ns : XH_PACE_BURST_NS;
  p->depth = depth < 1 ? 1 : depth > XH_PACE_MAX ? XH_PACE_MAX : depth;
  p->sent_slot = INT64_MIN / 2;
  p->last_handed = INT64_MIN / 2;
}

// The grid is a phase-locked loop on the helper's anchors: n = the whole periods since the grid point we hold, err = how far the
// new anchor is from where that puts it; the phase takes a quarter of err, the period err / (8 n). A period more than 2 % from the
// nominal one, or three anchors in a row more than a quarter period off the grid, is a mode change or a bad stretch: start again.
void xh_pace_vsync(xh_pace *p, int64_t t_ns, int64_t now_ns)
{
  if (!p->mode) return;
  p->anchor_seen_ns = now_ns;
  if (!p->anchors) { p->anchor_ns = t_ns; p->anchors = 1; return; }
  const int64_t d = t_ns - p->anchor_ns;
  if (d <= 0) return;                                          // the same vsync again, or an old one
  const int64_t n = (d + p->period_ns / 2) / p->period_ns;
  if (n < 1) return;
  const int64_t err = t_ns - (p->anchor_ns + n * p->period_ns);
  if (err > p->period_ns / 4 || err < -p->period_ns / 4) {
    if (++p->off_grid >= 3) { p->anchor_ns = t_ns; p->period_ns = p->nominal_ns; p->anchors = 1; p->off_grid = 0; p->resets++; p->sent_slot = INT64_MIN / 2; }
    return;
  }
  p->off_grid = 0;
  p->anchor_ns += n * p->period_ns + err / 4;
  p->epoch += n;
  int64_t period = p->period_ns + err / (8 * n);
  if (period < p->nominal_ns - p->nominal_ns / 50 || period > p->nominal_ns + p->nominal_ns / 50) {
    p->anchor_ns = t_ns; p->period_ns = p->nominal_ns; p->anchors = 1; p->resets++; p->sent_slot = INT64_MIN / 2;
    return;
  }
  p->period_ns = period;
  p->anchors++;
  // keep the anchor near the present: advance it along the grid so the products stay small
  if (t_ns - p->anchor_ns > 60ll * 1000000000ll) {
    const int64_t m = floor_div(t_ns - p->anchor_ns, p->period_ns);
    p->anchor_ns += m * p->period_ns;
    p->epoch += m;
  }
}

bool xh_pace_synced(const xh_pace *p, int64_t now_ns)
{
  return p->mode && p->anchors >= 1 && now_ns - p->anchor_seen_ns <= XH_PACE_STALE_NS;
}

static int64_t slot_of(const xh_pace *p, int64_t send_ns) { return p->epoch + ceil_div(send_ns + p->lead_ns - p->anchor_ns, p->period_ns); }
// The last send time that still makes slot k.
static int64_t deadline(const xh_pace *p, int64_t k) { return p->anchor_ns + (k - p->epoch) * p->period_ns - p->lead_ns; }

int64_t xh_pace_submit(xh_pace *p, int64_t id, int64_t now_ns, int64_t *dropped)
{
  if (dropped) *dropped = -1;
  p->handed++;
  p->total_handed++;
  if (!p->window_start_ns) p->window_start_ns = now_ns;
  xh_pace_item it = { .id = id, .slot = 0, .handed = now_ns, .send_at = now_ns };
  if (!xh_pace_synced(p, now_ns)) {
    p->unsynced++;
    p->last_handed = now_ns;
    // nothing can be reordered: behind a held frame this one waits for it
    if (p->n && p->q[p->n - 1].send_at > it.send_at) it.send_at = p->q[p->n - 1].send_at;
    if (p->n >= p->depth) {
      if (dropped) *dropped = p->q[0].id;
      p->dropped++; p->total_dropped++;
      memmove(&p->q[0], &p->q[1], (p->n - 1) * sizeof p->q[0]);
      p->n--;
    }
    p->q[p->n++] = it;
    return 0;
  }
  if (p->n >= p->depth) {                                      // full: the oldest is replaced by this one
    if (dropped) *dropped = p->q[0].id;
    p->dropped++; p->total_dropped++;
    memmove(&p->q[0], &p->q[1], (p->n - 1) * sizeof p->q[0]);
    p->n--;
  }
  const int64_t last = p->n ? p->q[p->n - 1].slot : p->sent_slot;
  int64_t k = slot_of(p, now_ns);
  const bool near = p->mode == 2 && now_ns > deadline(p, k) - p->margin_ns;
  const bool shared = k <= last;
  if (shared) { p->shared++; p->total_shared++; }
  const bool move = p->mode == 2 ? (shared || near) : (shared && now_ns - p->last_handed < p->burst_ns);
  if (move) {
    if (near && !shared) p->near_deadline++;
    if (near) k++;
    if (k <= last) k = last + 1;
    it.send_at = deadline(p, k - 1) + p->margin_ns;           // the window of slot k opens at the deadline of k - 1
    if (it.send_at < now_ns) it.send_at = now_ns;
  } else if (k < last) {
    k = last;                                                  // sent at once, sharing the slot (surfaceflinger keeps the later frame)
  }
  it.slot = k;
  // A held frame never waits longer than the queue's depth plus one refresh: slot numbers of frames queued before a grid reset
  // (xh_pace_vsync starts the anchor again, so the numbering drops by the periods since the old anchor) or a sent_slot from before it
  // would otherwise push `k = last + 1` that many refreshes into the future, and the guest's display would stand while they wait.
  if (it.send_at > now_ns + (int64_t)(p->depth + 1) * p->period_ns) { it.send_at = now_ns + (int64_t)(p->depth + 1) * p->period_ns; p->capped++; }
  if (p->n && p->q[p->n - 1].send_at > it.send_at) it.send_at = p->q[p->n - 1].send_at;
  p->last_handed = now_ns;
  p->q[p->n++] = it;
  return it.slot;
}

bool xh_pace_take(xh_pace *p, int64_t now_ns, int64_t *id)
{
  if (!p->n || p->q[0].send_at > now_ns) return false;
  const xh_pace_item it = p->q[0];
  memmove(&p->q[0], &p->q[1], (p->n - 1) * sizeof p->q[0]);
  p->n--;
  *id = it.id;
  p->sent_slot = it.slot;
  const int64_t held = now_ns > it.handed ? now_ns - it.handed : 0;
  p->sent++;
  p->total_sent++;
  if (held > 500000) p->held++;                                // under 0.5 ms is the thread's own wake-up, not a hold
  p->hold_sum_ns += held;
  if (held > p->hold_max_ns) p->hold_max_ns = held;
  return true;
}

int64_t xh_pace_next(const xh_pace *p) { return p->n ? p->q[0].send_at : -1; }

unsigned xh_pace_flush(xh_pace *p, void (*f)(int64_t id, void *), void *arg)
{
  unsigned n = p->n;
  for (unsigned i = 0; i < n; i++) if (f) f(p->q[i].id, arg);
  p->n = 0;
  return n;
}

bool xh_pace_report(xh_pace *p, int64_t now_ns, char *line, size_t n)
{
  if (!p->window_start_ns || now_ns - p->window_start_ns < 1000000000ll) return false;
  if (!p->handed) { p->window_start_ns = 0; return false; }
  const double secs = (double)(now_ns - p->window_start_ns) / 1e9;
  char cap[64] = "";
  if (p->capped) snprintf(cap, sizeof cap, ", %llu held too long and cut short", (unsigned long long)p->capped);
  snprintf(line, n,
           "display: pacing %d: %.1f s: %llu frames handed, %llu sent (%llu held, mean hold %.2f ms, max %.1f ms), %llu replaced while held, "
           "%llu would have shared a refresh with the one before, %llu moved off the latch deadline, %llu sent unsynced; grid %.4f ms, %u anchors, "
           "last %.0f ms ago, %u resets%s",
           p->mode, secs, (unsigned long long)p->handed, (unsigned long long)p->sent, (unsigned long long)p->held,
           p->sent ? (double)p->hold_sum_ns / (double)p->sent / 1e6 : 0.0, (double)p->hold_max_ns / 1e6, (unsigned long long)p->dropped,
           (unsigned long long)p->shared, (unsigned long long)p->near_deadline, (unsigned long long)p->unsynced,
           (double)p->period_ns / 1e6, p->anchors, (double)(now_ns - p->anchor_seen_ns) / 1e6, p->resets, cap);
  p->window_start_ns = now_ns;
  p->handed = p->sent = p->held = p->dropped = p->shared = p->near_deadline = p->unsynced = p->capped = 0;
  p->hold_sum_ns = p->hold_max_ns = 0;
  return true;
}
