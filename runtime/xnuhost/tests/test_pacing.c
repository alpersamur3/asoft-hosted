// SPDX-License-Identifier: MIT
// pacing.c's decisions on made-up times: the grid from the helper's anchors, a frame's slot, a pair moved to the next refresh,
// the modes' differences, a full queue, no grid (pass-through), the report line, and a long synthetic run against the model of
// surfaceflinger's latch the real data fitted (a frame presented on the first grid point at least `lead` after its send; of two
// frames on one point only the later is shown).
#include "../src/pacing.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MS 1000000ll
static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); failures++; } } while (0)

static const int64_t P = 8333333;           // nominal 120 Hz

// A pacer with a grid at 0 + k P (anchors fed on it), seen at `now`.
static void synced(xh_pace *p, int mode, int64_t now)
{
  xh_pace_init(p, mode, 120, 9 * MS, 1 * MS, 5 * MS, 1);
  for (int i = 0; i < 6; i++) xh_pace_vsync(p, (int64_t)i * 12 * P, now);
  p->anchor_seen_ns = now;
}

static void test_off_and_unsynced(void)
{
  xh_pace p;
  xh_pace_init(&p, 0, 120, 0, 0, 0, 1);
  CHECK(!xh_pace_synced(&p, 100));
  xh_pace_vsync(&p, 5, 6);                                     // mode 0: ignored
  CHECK(p.anchors == 0);
  int64_t id, dropped;
  xh_pace_submit(&p, 3, 1000, &dropped);                       // handed, due at once
  CHECK(dropped == -1 && xh_pace_take(&p, 1000, &id) && id == 3);
  xh_pace_init(&p, 1, 120, 0, 0, 0, 1);                        // on, no anchor yet
  CHECK(!xh_pace_synced(&p, 100));
  CHECK(xh_pace_submit(&p, 1, 5000, &dropped) == 0);
  CHECK(xh_pace_take(&p, 5000, &id) && id == 1 && p.unsynced == 1);
  CHECK(p.lead_ns == XH_PACE_LEAD_NS && p.margin_ns == XH_PACE_MARGIN_NS && p.burst_ns == XH_PACE_BURST_NS && p.depth == 1);
  xh_pace_init(&p, 1, 120, 0, 0, 0, 99);
  CHECK(p.depth == XH_PACE_MAX);
  // a grid that went stale is not used
  synced(&p, 1, 1000 * MS);
  CHECK(xh_pace_synced(&p, 1000 * MS + 1900 * MS / 1000));
  CHECK(!xh_pace_synced(&p, 1000 * MS + 2100 * MS));
  CHECK(xh_pace_submit(&p, 2, 1000 * MS + 3000 * MS, &dropped) == 0);
}

static void test_grid(void)
{
  // a panel whose period is 8.323 ms (the S25 Ultra's, measured), anchors every 100 ms with 150 us of jitter, nominal 120 Hz
  xh_pace p;
  xh_pace_init(&p, 1, 120, 0, 0, 0, 1);
  const double period = 8323000.0, phase = 3.3e6;
  srand(7);
  int64_t now = 0;
  for (int i = 0; i < 80; i++) {
    int64_t t = (int64_t)(phase + period * round(i * 100e6 / period)) + (rand() % 300001 - 150000);
    now = t + 1000;
    xh_pace_vsync(&p, t, now);
  }
  CHECK(llabs(p.period_ns - 8323000) < 15000);
  // where the grid puts a point near the last anchor: within 120 us of the true one
  int64_t k = (now - p.anchor_ns) / p.period_ns;
  double truth = phase + period * round((p.anchor_ns + k * p.period_ns - phase) / period);
  CHECK(fabs((double)(p.anchor_ns + k * p.period_ns) - truth) < 120000.0);
  CHECK(p.resets == 0 && xh_pace_synced(&p, now));
  // a jump of the phase (the panel's mode changed, the helper's clock source did): three anchors in a row 3.3 ms off the grid start it again
  int64_t t = now;
  for (int i = 0; i < 5; i++) { t += 100 * MS; xh_pace_vsync(&p, (int64_t)(phase + period * round((t - phase) / period)) + 3300000, t); }
  CHECK(p.resets >= 1);
}

static void test_slots_and_pair(void)
{
  xh_pace p;
  synced(&p, 1, 1000 * P);                                     // the grid has a point at every k P
  int64_t id, dropped = 0, base = 1000 * P;
  // handed at base + 1 ms: first grid point at least 9 ms later is base + 2 P (16.7 ms >= 10 ms; base + P = 8.3 < 10)
  int64_t slot = xh_pace_submit(&p, 10, base + 1 * MS, &dropped);
  CHECK(slot == 1002);
  CHECK(xh_pace_take(&p, base + 1 * MS, &id) && id == 10);     // alone: sent at once
  // a second frame 2 ms later is in the same window: a pair. It is held for the next slot and goes when that window opens
  slot = xh_pace_submit(&p, 11, base + 3 * MS, &dropped);
  CHECK(slot == 1003);
  CHECK(!xh_pace_take(&p, base + 3 * MS, &id));
  CHECK(xh_pace_next(&p) == 1002 * P - 9 * MS + 1 * MS);     // the deadline of slot 1002 (the window of 1003 opens there) + the margin
  int64_t when = xh_pace_next(&p);
  CHECK(when > base + 3 * MS && when < base + 3 * MS + P);
  CHECK(!xh_pace_take(&p, when - 1, &id));
  CHECK(xh_pace_take(&p, when, &id) && id == 11);
  CHECK(p.sent == 2 && p.held == 1 && p.shared == 1);
  // and a frame handed after it is not in its slot
  slot = xh_pace_submit(&p, 12, base + 12 * MS, &dropped);
  CHECK(slot == 1003);                                         // 9 ms after the last frame: not a pair, shares slot 1003, goes at once
}

static void test_modes(void)
{
  xh_pace p;
  int64_t id, dropped, base = 2000 * P;
  // mode 1, a shared slot 8 ms after the last frame: not a pair, sent at once (surfaceflinger keeps the later one, as without pacing)
  synced(&p, 1, base);
  int64_t s1 = xh_pace_submit(&p, 1, base + 100000, &dropped);
  CHECK(xh_pace_take(&p, base + 100000, &id));
  int64_t s2 = xh_pace_submit(&p, 2, base + 100000 + 8 * MS, &dropped);
  CHECK(s2 == s1 + 1 || s2 == s1);
  CHECK(xh_pace_take(&p, base + 100000 + 8 * MS, &id) && id == 2);
  // mode 2: every shared frame is moved, and a frame within the margin of its deadline goes into the next slot
  synced(&p, 2, base);
  // the deadline of slot 2002 is base + 2 P - 9 ms = base + 7.67 ms; handed at 7.0 ms it is within the 1 ms margin
  int64_t s = xh_pace_submit(&p, 1, base + 7 * MS, &dropped);
  CHECK(s == 2003 && p.near_deadline == 1);
  CHECK(!xh_pace_take(&p, base + 7 * MS, &id));
  CHECK(xh_pace_next(&p) > base + 7 * MS);
  // handed at 5 ms: well inside slot 2002's window: at once
  synced(&p, 2, base);
  s = xh_pace_submit(&p, 1, base + 5 * MS, &dropped);
  CHECK(s == 2002 && xh_pace_take(&p, base + 5 * MS, &id));
  // the same mode, a steady run one period apart: no frame is moved and none shares a slot
  synced(&p, 2, base);
  int64_t last = 0;
  for (int i = 0; i < 40; i++) {
    int64_t t = base + 4 * MS + i * P;
    p.anchor_seen_ns = t;
    s = xh_pace_submit(&p, i, t, &dropped);
    CHECK(xh_pace_take(&p, t, &id));
    CHECK(s > last);
    last = s;
  }
  CHECK(p.shared == 0 && p.near_deadline == 0 && p.held == 0);
}

static int64_t seen[4];
static unsigned seen_n;
static void collect(int64_t i, void *a) { (void)a; seen[seen_n++] = i; }

static void test_queue(void)
{
  xh_pace p;
  int64_t id, dropped = -2, base = 3000 * P;
  synced(&p, 2, base);
  CHECK(xh_pace_submit(&p, 1, base + 1 * MS, &dropped) == 3002 && dropped == -1);
  CHECK(xh_pace_take(&p, base + 1 * MS, &id));
  xh_pace_submit(&p, 2, base + 2 * MS, &dropped);              // shares: moved, held
  CHECK(dropped == -1 && p.n == 1);
  xh_pace_submit(&p, 3, base + 3 * MS, &dropped);              // depth 1: replaces frame 2
  CHECK(dropped == 2 && p.n == 1 && p.dropped == 1);
  CHECK(xh_pace_take(&p, base + 100 * MS, &id) && id == 3);
  // depth 2 keeps both, in order, and each goes in its own slot
  xh_pace_init(&p, 2, 120, 9 * MS, 1 * MS, 5 * MS, 2);
  for (int i = 0; i < 6; i++) xh_pace_vsync(&p, (int64_t)i * 12 * P, base);
  p.anchor_seen_ns = base;
  int64_t s1 = xh_pace_submit(&p, 1, base + 1 * MS, &dropped);
  int64_t s2 = xh_pace_submit(&p, 2, base + 1 * MS + 100, &dropped);
  CHECK(s2 == s1 + 1 && p.n == 2 && p.q[1].send_at >= p.q[0].send_at);
  // flush: every held id comes back
  seen_n = 0;
  CHECK(xh_pace_flush(&p, collect, NULL) == 2 && seen_n == 2 && seen[0] == 1 && seen[1] == 2 && p.n == 0);
}

static void test_report(void)
{
  xh_pace p;
  char line[600];
  int64_t id, dropped, base = 4000 * P;
  synced(&p, 1, base);
  xh_pace_submit(&p, 1, base + 1 * MS, &dropped);
  CHECK(!xh_pace_report(&p, base + 500 * MS, line, sizeof line));
  xh_pace_take(&p, base + 1 * MS, &id);
  CHECK(xh_pace_report(&p, base + 1100 * MS, line, sizeof line));
  CHECK(strstr(line, "display: pacing 1:") && strstr(line, "1 frames handed, 1 sent (0 held") && strstr(line, "0 would have shared"));
  CHECK(!xh_pace_report(&p, base + 1200 * MS, line, sizeof line));         // a new window, nothing in it yet
  puts(line);
}

// A run of frames shaped like the S25's (a 120 Hz tick of the guest, 8.31 ms, with its jitter; one frame in nine missing a tick or two, some
// pairs 1-3 ms apart) against the latch model. The pacer's modes must never make the frames shown fewer than without it by more than
// the model's noise, mode 2 must send every frame in a slot of its own, and no frame waits longer than two periods.
static unsigned shown_of(const int64_t *send, const int64_t *dead, unsigned n, int64_t grid_phase, int64_t lead, unsigned *dup)
{
  // present point of each sent frame; the later of two on one point wins
  static int64_t pt[20000];
  for (unsigned i = 0; i < n; i++) {
    int64_t v = send[i] + lead - grid_phase;
    pt[i] = (v + P - 1) / P;
  }
  unsigned shown = 0;
  *dup = 0;
  for (unsigned i = 0; i < n; i++) {
    bool replaced = i + 1 < n && pt[i + 1] == pt[i] && send[i + 1] >= 0;
    if (dead[i]) continue;
    if (!replaced) shown++; else (*dup)++;
  }
  return shown;
}

static void test_replay(void)
{
  const int64_t phase = 2 * MS, true_lead = 9 * MS;
  const unsigned N = 3000;
  static int64_t handed[3000], send[3000], dead[3000];
  srand(11);
  int64_t t = 1000 * P + 3 * MS;
  for (unsigned i = 0; i < N; i++) {
    int r = rand() % 100;
    int64_t gap = r < 67 ? 8300000 + rand() % 800000 - 400000 : r < 90 ? 16600000 + rand() % 1000000 - 500000 : r < 94 ? 1000000 + rand() % 2000000 : 25000000 + rand() % 40000000;
    t += gap;
    handed[i] = t;
  }
  unsigned base_dup = 0;
  memcpy(send, handed, sizeof send);
  memset(dead, 0, sizeof dead);
  unsigned base_shown = shown_of(send, dead, N, phase, true_lead, &base_dup);
  for (int mode = 1; mode <= 2; mode++) {
    xh_pace p;
    xh_pace_init(&p, mode, 120, true_lead, 1 * MS, 5 * MS, 1);
    // anchors on the true grid (phase + k P), one every 100 ms, from the start
    memset(dead, 0, sizeof dead);
    int64_t next_anchor = handed[0] - 500 * MS, id, dropped;
    int64_t sent_at[3000];
    for (unsigned i = 0; i < N; i++) sent_at[i] = -1;
    unsigned cursor = 0;
    // the loop is event driven by hand-overs; held frames are taken when due, before the next hand-over
    for (unsigned i = 0; i <= N; i++) {
      int64_t limit = i < N ? handed[i] : INT64_MAX / 2;
      for (;;) {
        int64_t due = xh_pace_next(&p);
        if (due < 0 || due > limit) break;
        if (xh_pace_take(&p, due, &id)) sent_at[id] = due;
      }
      if (i == N) break;
      while (next_anchor <= handed[i]) {
        int64_t k = (next_anchor - phase) / P + 1;
        xh_pace_vsync(&p, phase + k * P, next_anchor);
        next_anchor += 100 * MS;
      }
      if (xh_pace_submit(&p, i, handed[i], &dropped) == 0 && p.anchors == 0) { CHECK(0); }
      if (dropped >= 0) dead[dropped] = 1;
      cursor = i;
    }
    (void)cursor;
    // frames in send order
    static int64_t s2[3000], d2[3000];
    unsigned m = 0;
    for (unsigned i = 0; i < N; i++) if (sent_at[i] >= 0) { s2[m] = sent_at[i]; d2[m] = 0; m++; }
    for (unsigned i = 0; i < N; i++) if (dead[i]) CHECK(sent_at[i] < 0);
    int64_t worst = 0;
    for (unsigned i = 0; i < N; i++) if (sent_at[i] >= 0 && sent_at[i] - handed[i] > worst) worst = sent_at[i] - handed[i];
    unsigned dup = 0, shown = shown_of(s2, d2, m, phase, true_lead, &dup);
    printf("replay mode %d: handed %u, sent %u, replaced while held %llu; shown %u (unpaced %u, %u lost to a shared refresh); longest hold %.1f ms; line: ", mode, N, m,
           (unsigned long long)p.total_dropped, shown, base_shown, base_dup, (double)worst / 1e6);
    char line[600];
    if (xh_pace_report(&p, handed[N - 1] + 5000 * MS, line, sizeof line)) puts(line); else puts("-");
    CHECK(worst <= 2 * P + 2 * MS);
    CHECK(shown + 5 >= base_shown);
    if (mode == 2) {
      // no two sent frames in one slot
      int64_t prev = -1;
      unsigned same = 0;
      for (unsigned i = 0; i < m; i++) {
        int64_t pt = (s2[i] + true_lead - phase + P - 1) / P;
        if (pt == prev) same++;
        prev = pt;
      }
      printf("  mode 2: %u sent frames on the true grid share a point with the one before (model lead exact)\n", same);
      CHECK(same * 20 < m);                                    // anchors, rounding: at most a few per cent
    }
  }
}

// A frame queued with a slot from before a grid reset must not hold the next ones for many refreshes (the cap).
static void test_reset_cap(void)
{
  xh_pace p;
  int64_t dropped, base = 5000 * P;
  synced(&p, 2, base);
  xh_pace_init(&p, 2, 120, 9 * MS, 1 * MS, 5 * MS, 3);
  for (int i = 0; i < 6; i++) xh_pace_vsync(&p, (int64_t)i * 12 * P, base);
  p.anchor_seen_ns = base;
  xh_pace_submit(&p, 1, base + 1 * MS, &dropped);
  p.q[0].slot += 40;                                           // as after a reset that dropped the numbering by 40 refreshes
  xh_pace_submit(&p, 2, base + 2 * MS, &dropped);
  CHECK(p.n == 2 && p.q[1].send_at <= base + 2 * MS + 4 * P);
  CHECK(p.capped >= 1);
  char line[700];
  CHECK(xh_pace_report(&p, base + 2000 * MS, line, sizeof line) && strstr(line, "cut short"));
}

int main(void)
{
  test_off_and_unsynced();
  test_grid();
  test_slots_and_pair();
  test_modes();
  test_queue();
  test_report();
  test_replay();
  test_reset_cap();
  if (failures) { printf("test_pacing: %d failures\n", failures); return 1; }
  puts("test_pacing: ok");
  return 0;
}
