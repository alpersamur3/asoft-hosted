// SPDX-License-Identifier: MIT
// vsynclock.c on made-up times: the panel's grid from the helper's vsync times (lock, drift against a 120.149 Hz panel with
// jitter, a phase jump, a rate change 120 -> 60 -> 240 Hz, no period hint), the kernel's side of the page
// (vsynclock_kernel.h, the code the guest kernel runs), and whole runs of a simulated system: the kernel's tick, a guest
// that renders after each tick, surfaceflinger's latch, the helper's reports; the loop's convergence, the loss of the
// vsync times (the kernel back on its own cadence, no burst, no gap) and their return.
#include "../src/vsynclock.h"
#include "../src/vsynclock_kernel.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define US 1000ll
#define MS 1000000ll
#define SEC 1000000000ll
static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); failures++; } } while (0)

static uint64_t rng = 88172645463325252ull;
static double uniform(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return (double)(rng >> 11) / 9007199254740992.0; }

static const double S25 = 8322900.0;                          // the S25 Ultra's panel period, ns (120.149 Hz)
#define TICKS_HZ 24000000ull                                  // the guest's timebase
static uint64_t to_ticks(int64_t ns) { return (uint64_t)ns * 3u / 125u; }
static int64_t to_ns(uint64_t ticks) { return (int64_t)(ticks * 125u / 3u); }
static double wrap_sym_test(double x, double p) { double r = fmod(x + p / 2, p); if (r < 0) r += p; return r - p / 2; }

// ---- the grid ---------------------------------------------------------------------------------------------------------
static void test_acquire_and_drift(void)
{
  // anchors every 100 ms, each the expected present of a frame two refreshes ahead, +-150 us of jitter, period hint given
  xh_vlock v;
  xh_vlock_init(&v, &(xh_vlock_cfg){ .nominal_ns = SEC / 120 });
  const double phase = 3.1e6;
  int64_t now = 1000 * MS;
  int locked_at = -1;
  for (int i = 0; i < 600; i++, now += 100 * MS) {
    const double k = ceil((now - phase) / S25) + 2;
    const int64_t t = (int64_t)(phase + k * S25 + (uniform() - 0.5) * 300000.0);
    xh_vlock_vsync(&v, t, (int64_t)S25, now);
    if (v.state == XH_VL_LOCKED && locked_at < 0) locked_at = i;
  }
  CHECK(locked_at >= 3 && locked_at <= 4);                     // 4 anchors spanning 300 ms
  CHECK(fabs(v.period - S25) < 3000.0);                       // 1.6 s of anchors: under 3 us (it is ~0.5 us)
  // a grid point 0.5 s past the newest anchor (the engine publishes every 100 ms; the kernel extrapolates at most the stale
  // limit): within 150 us of the truth with this much jitter (Choreographer's predicted times have far less)
  const double p1 = v.base + round(0.5e9 / v.period) * v.period;
  CHECK(fabs(wrap_sym_test(p1 - phase, S25)) < 150000.0);
  CHECK(v.resets == 0 && v.rate_changes == 0 && v.mult == 1);
  printf("  acquire: locked after %d anchors, period %.1f ns (truth %.1f), rms %.0f us\n", locked_at + 1, v.period, S25, v.rms / 1e3);
}

static void test_phase_jump_and_rates(void)
{
  xh_vlock v;
  xh_vlock_init(&v, &(xh_vlock_cfg){ .nominal_ns = SEC / 120 });
  int64_t now = 0;
  double phase = 1.0e6, P = S25;
  for (int i = 0; i < 20; i++, now += 100 * MS) xh_vlock_vsync(&v, (int64_t)(phase + (ceil((now - phase) / P) + 1) * P), (int64_t)P, now);
  CHECK(v.state == XH_VL_LOCKED);
  // the phase jumps 3 ms: two anchors are ignored, the third starts the grid again
  phase += 3.0e6;
  for (int i = 0; i < 2; i++, now += 100 * MS) xh_vlock_vsync(&v, (int64_t)(phase + (ceil((now - phase) / P) + 1) * P), (int64_t)P, now);
  CHECK(v.state == XH_VL_LOCKED && v.ignored == 2);
  xh_vlock_vsync(&v, (int64_t)(phase + (ceil((now - phase) / P) + 1) * P), (int64_t)P, now); now += 100 * MS;
  CHECK(v.state == XH_VL_ACQUIRE && v.losses == 1);
  for (int i = 0; i < 4; i++, now += 100 * MS) xh_vlock_vsync(&v, (int64_t)(phase + (ceil((now - phase) / P) + 1) * P), (int64_t)P, now);
  CHECK(v.state == XH_VL_LOCKED);
  // 120 -> 60 Hz (the hint changes): acquired again, the tick at the panel's 60 Hz (never faster than the guest's 120)
  P = 2 * S25;
  for (int i = 0; i < 5; i++, now += 100 * MS) xh_vlock_vsync(&v, (int64_t)(phase + (ceil((now - phase) / P) + 1) * P), (int64_t)P, now);
  CHECK(v.state == XH_VL_LOCKED && v.rate_changes >= 2 && fabs(v.period - P) < 2000.0 && v.mult == 1);
  xh_vlock_grid g = xh_vlock_step(&v, now);
  CHECK(g.locked && fabs(g.period_ns - P) < 2000.0);
  // 240 Hz: the tick every second refresh
  P = S25 / 2;
  for (int i = 0; i < 5; i++, now += 100 * MS) xh_vlock_vsync(&v, (int64_t)(phase + (ceil((now - phase) / P) + 1) * P), (int64_t)P, now);
  g = xh_vlock_step(&v, now);
  CHECK(v.state == XH_VL_LOCKED && v.mult == 2 && g.locked && fabs(g.period_ns - S25) < 2000.0);
  // without a hint (an older helper): a 60 Hz panel's times also sit on a 120 Hz grid; it stays on the 8.3 ms one, half of
  // whose points are the panel's (documented: the helper of this branch sends the hint)
  xh_vlock_init(&v, &(xh_vlock_cfg){ .nominal_ns = SEC / 120 });
  P = 2 * S25;
  for (int i = 0; i < 10; i++, now += 100 * MS) xh_vlock_vsync(&v, (int64_t)(phase + (ceil((now - phase) / P) + 1) * P), 0, now);
  CHECK(v.state == XH_VL_LOCKED && fabs(v.period - S25) < 2000.0);
}

// ---- the kernel's side ------------------------------------------------------------------------------------------------
static void page_grid(struct xh_vsync_page *p, uint64_t anchor, double period_ticks, uint64_t until)
{
  memset(p, 0, sizeof *p);
  p->magic = XH_VSYNC_MAGIC; p->version = XH_VSYNC_VERSION; p->flags = XH_VSYNC_LOCKED;
  p->anchor = anchor; p->period_q32 = (uint64_t)llround(period_ticks * 4294967296.0); p->valid_until = until;
}

static void test_kernel_side(void)
{
  struct xh_vsync_page p;
  const double T = S25 * 0.024;                                // 199749.6 ticks
  page_grid(&p, 1000000, T, 1000000 + 24000000);
  uint64_t next = 0, iv = 0;
  // on time: the next grid point
  CHECK(asoft_vsync_next_due(&p, 1000000 + 5, 1000000, &next, &iv) && next == 1000000 + (uint64_t)T && iv == 199750);
  // 0.7 period late: still the next grid point (more than half a period after its due)
  const uint64_t due = 1000000 + (uint64_t)(10 * T);
  CHECK(asoft_vsync_next_due(&p, due + (uint64_t)(0.7 * T), due, &next, &iv) && llabs((int64_t)(next - (due + (uint64_t)T))) <= 1);
  // 1.3 periods late: the point after (one passed over)
  CHECK(asoft_vsync_next_due(&p, due + (uint64_t)(1.3 * T), due, &next, &iv) && llabs((int64_t)(next - (due + (uint64_t)(2 * T)))) <= 1);
  // an own-cadence tick 1 ms before a grid point: not that point (it is closer than half a period to the tick that ran)
  CHECK(asoft_vsync_next_due(&p, due - 24000 + 10, due - 24000, &next, &iv) && llabs((int64_t)(next - (due + (uint64_t)T))) <= 1);
  // the grid accumulates no error: 100 points on, exact to a tick
  CHECK(asoft_vsync_next_due(&p, 1000000 + (uint64_t)(100 * T) - 10, 0, &next, &iv) && llabs((int64_t)(next - (1000000 + (uint64_t)llround(100 * T)))) <= 1);
  // stale, not locked, torn, another layout, now before the anchor: the kernel's own cadence
  CHECK(!asoft_vsync_next_due(&p, 1000000 + 24000000, 0, &next, &iv));
  p.flags = 0; CHECK(!asoft_vsync_next_due(&p, 1000000 + 5, 0, &next, &iv)); p.flags = XH_VSYNC_LOCKED;
  p.seq = 7; CHECK(!asoft_vsync_next_due(&p, 1000000 + 5, 0, &next, &iv)); p.seq = 8;
  CHECK(asoft_vsync_next_due(&p, 1000000 + 5, 0, &next, &iv));
  p.version = 2; CHECK(!asoft_vsync_next_due(&p, 1000000 + 5, 0, &next, &iv)); p.version = XH_VSYNC_VERSION;
  CHECK(!asoft_vsync_next_due(&p, 999999, 0, &next, &iv));
  // a point past valid_until is not given: the last ones before it are
  page_grid(&p, 1000000, T, 1000000 + (uint64_t)(2.5 * T));
  CHECK(asoft_vsync_next_due(&p, 1000000 + (uint64_t)(1.2 * T), 0, &next, &iv) && next == 1000000 + (uint64_t)llround(2 * T));
  CHECK(!asoft_vsync_next_due(&p, 1000000 + (uint64_t)(2.2 * T), 0, &next, &iv));
  // the lateness bins
  memset(&p, 0, sizeof p);
  asoft_vsync_count(&p, 30000, 0); asoft_vsync_count(&p, 700000, 2); asoft_vsync_count(&p, 9000000, 0);
  CHECK(p.k_late[0] == 1 && p.k_late[4] == 1 && p.k_late[7] == 1 && p.k_skipped == 2);
}

static void test_phase_mode(void)
{
  double x[200];
  const double P = S25;
  for (int i = 0; i < 100; i++) x[i] = fmod(P + (uniform() - 0.5) * 300000.0, P);   // around 0, across the wrap
  for (int i = 100; i < 200; i++) x[i] = uniform() * P;                              // and a flat floor
  unsigned near = 0;
  const double m = xh_vlock_phase_mode(x, 200, P, &near);
  CHECK(fabs(wrap_sym_test(m, P)) < 60000.0 && near >= 100);
  for (int i = 0; i < 100; i++) x[i] = 5.0e6 + 800000.0 * -log(1.0 - uniform());   // a mode with a late tail
  const double m2 = xh_vlock_phase_mode(x, 100, P, NULL);
  CHECK(m2 > 5.0e6 && m2 < 5.6e6);
}

// ---- a whole system ---------------------------------------------------------------------------------------------------
// The panel: expected presents (the helper's vsync times) at E0 + k P; actual presents d_true later; surfaceflinger latches
// latch_true before an actual present, and a frame handed at s is on the first actual present at least transport +
// latch_true + jitter after s; of two frames on one present only the later is shown. The guest: the kernel's tick
// (vsynclock_kernel.h when the page says so, else the stock cadence: next += 1/120 s, or now + 1/120 s after a late fire),
// each tick 0..300 us late; a frame starts at a tick when the last one is done, and is handed R later. R is shaped like the
// hand-offs of the real scroll runs around their tick's phase (analysis/devhist.py): 3 ms + 60 % within +-0.25 ms, 25 %
// 0.5..2 ms late, 15 % anywhere up to 8 ms late.
static double render_time(void)
{
  const double u = uniform();
  if (u < 0.60) return 3.0e6 + (uniform() - 0.5) * 0.5e6;
  if (u < 0.85) return 3.0e6 + 0.5e6 + uniform() * 1.5e6;
  return 3.0e6 + uniform() * 8e6;
}

typedef struct {
  bool lock;                                                   // the engine's lock on (else the page is never locked)
  double P, d_true, latch_true;
  int64_t stop_feed_at, resume_feed_at, end;
  int64_t rate_change_at; double P2;
  bool hint;
  // results over [measure_from, end)
  int64_t measure_from;
  unsigned handed, shown;
  double lat_sum;
  double min_spacing, max_spacing;                             // the tick spacing seen
  bool fell_back, relocked;
} run;

static void simulate(run *r, xh_vlock *v, struct xh_vsync_page *page)
{
  xh_vlock_init(v, &(xh_vlock_cfg){ .nominal_ns = SEC / 120 });
  memset(page, 0, sizeof *page);
  const double E0 = 2.345e6;
  const int64_t own = SEC / 120;
  int64_t now = 0, next_xhdv = 50 * MS, due = 1 * MS, tick_at = due + 50 * US, handoff_at = -1, last_tick = -1;
  bool due_grid = false;
  uint32_t seq = 0;
  int64_t prev_tick = -1;
  r->min_spacing = 1e18; r->max_spacing = 0;
  r->handed = r->shown = 0; r->lat_sum = 0;
  double P = r->P;
  int64_t report_next = SEC;
  char line[1200];
  // the frames presented per actual present point: the last one handed wins
  struct { int64_t G; uint32_t seq; int64_t s; } slot[256];
  unsigned nslot = 0;
  while (now < r->end) {
    int64_t t = tick_at;
    if (next_xhdv < t) t = next_xhdv;
    if (handoff_at >= 0 && handoff_at < t) t = handoff_at;
    if (report_next < t) t = report_next;
    now = t;
    if (r->rate_change_at && now >= r->rate_change_at && P != r->P2) P = r->P2;
    const double actual0 = E0 + r->d_true;
    if (now == next_xhdv) {
      next_xhdv += 100 * MS + (int64_t)(uniform() * 4 * MS);
      const bool feed = r->lock && !(now >= r->stop_feed_at && now < r->resume_feed_at);
      if (feed) {
        const double k = ceil((now - E0) / P) + 2;
        xh_vlock_vsync(v, (int64_t)(E0 + k * P), r->hint ? (int64_t)P : 0, now);
      }
      if (r->lock) {
        xh_vlock_grid g = xh_vlock_step(v, now);
        xh_vlock_publish(v, &g, page, now, to_ticks(now), TICKS_HZ);
      }
    } else if (now == tick_at) {
      // the kernel's tick: the next due from the page, or the stock cadence
      const uint64_t tnow = to_ticks(now);
      page->k_last_tick = tnow;
      uint64_t nx, iv;
      if (asoft_vsync_next_due(page, tnow, to_ticks(due), &nx, &iv)) {
        if (due_grid) {
          const uint64_t Tk = iv, late = tnow - to_ticks(due);
          asoft_vsync_count(page, (uint64_t)to_ns(late), (nx - to_ticks(due) + Tk / 2) / Tk - 1);
        }
        page->k_ticks++;
        page->k_version = XH_VSYNC_VERSION;
        due = to_ns(nx) + 1;
        due_grid = true;
        if (now >= r->measure_from && r->stop_feed_at && now > r->resume_feed_at) r->relocked = true;
      } else {
        page->k_own++;
        if (due_grid && now > r->stop_feed_at && now < r->resume_feed_at) r->fell_back = true;
        due_grid = false;
        due += own;
        if (due <= now) due = now + own;
      }
      if (prev_tick >= 0 && now >= 2 * SEC) {
        const double sp = (double)(now - prev_tick);
        if (sp < r->min_spacing) r->min_spacing = sp;
        if (sp > r->max_spacing) r->max_spacing = sp;
      }
      prev_tick = now;
      last_tick = now;
      tick_at = due + (int64_t)(uniform() * 300 * US);
      if (handoff_at < 0 && uniform() < 0.92) {               // a frame starts (8 %: nothing changed)
        handoff_at = now + (int64_t)render_time();
      }
    } else if (now == handoff_at) {
      handoff_at = -1;
      seq++;
      if (r->lock) xh_vlock_handoff(v, seq, now, last_tick >= 0 ? now - last_tick : -1);
      // surfaceflinger: the first actual present at least transport + latch + jitter after the hand-off
      const double need = now + 400e3 + r->latch_true + (uniform() - 0.5) * 400e3;
      const double kG = ceil((need - actual0) / P);
      const int64_t G = (int64_t)(actual0 + kG * P);
      if (now >= r->measure_from) r->handed++;
      // the later of two frames on one present wins
      unsigned i;
      for (i = 0; i < nslot && slot[i].G != G; i++) {}
      if (i == nslot && nslot < 256) nslot++;
      if (i < 256) { slot[i].G = G; slot[i].seq = seq; slot[i].s = now; }
    }
    // presents that have happened: the helper's reports
    for (unsigned i = 0; i < nslot;) {
      if (slot[i].G > now) { i++; continue; }
      if (r->lock) xh_vlock_present(v, slot[i].seq, slot[i].G, (int64_t)r->latch_true, now);
      if (slot[i].s >= r->measure_from) { r->shown++; r->lat_sum += (double)(slot[i].G - slot[i].s); }
      slot[i] = slot[--nslot];
    }
    if (now == report_next) {
      report_next += SEC;
      if (r->lock && xh_vlock_report(v, now, page, line, sizeof line) && getenv("VLOCK_VERBOSE")) printf("    %.0f s %s\n", now / 1e9, line);
    }
  }
}

static void test_system(void)
{
  xh_vlock v;
  static struct xh_vsync_page page;
  // the free tick (lock off) and the locked one on the same panel and guest
  run off = { .lock = false, .P = S25, .d_true = 600e3, .latch_true = 8700e3, .end = 40 * SEC, .measure_from = 10 * SEC, .hint = true,
              .stop_feed_at = INT64_MAX, .resume_feed_at = INT64_MAX };
  run on = off;
  on.lock = true;
  rng = 1234567;
  simulate(&off, &v, &page);
  rng = 1234567;
  simulate(&on, &v, &page);
  const double off_shown = 100.0 * off.shown / off.handed, on_shown = 100.0 * on.shown / on.handed;
  printf("  system: free tick %.1f%% shown, hand-off->present %.2f ms | locked %.1f%% shown, %.2f ms; loop error %+.0f us, d %.0f us (truth 600), "
         "latch %.0f us (truth 8700), tick %.2f ms before a vsync time\n", off_shown, off.lat_sum / off.shown / 1e6, on_shown,
         on.lat_sum / on.shown / 1e6, v.last_err / 1e3, xh_vlock_d(&v) / 1e3, xh_vlock_latch(&v) / 1e3, -v.offset / 1e6);
  CHECK(v.state == XH_VL_LOCKED && v.locks == 1 && v.losses == 0);
  CHECK(v.have_err && fabs(v.last_err) < 300e3);
  CHECK(fabs(xh_vlock_d(&v) - 600e3) < 100e3);
  CHECK(fabs(xh_vlock_latch(&v) - 8700e3) < 1e3);
  // the made-up guest only: no claim about the phone (VSYNC-LOCK.md has the replay of the real runs)
  CHECK(on_shown >= off_shown - 0.5 && on.lat_sum / on.shown < off.lat_sum / off.shown - 500e3);
  CHECK(page.k_ticks > 3000 && page.k_late[5] + page.k_late[6] + page.k_late[7] == 0);   // the made-up lateness is under 300 us
  // the tick never doubles up or leaves a hole of more than one refresh on the grid (the late fires: 300 us)
  CHECK(on.min_spacing > 0.45 * S25 && on.max_spacing < 1.5 * S25 + 300e3);
  // where the hand-offs' mode is: the target, margin before the deadline
  CHECK(fabs(wrap_sym_test(v.last_mode - xh_vlock_target(&v), v.period)) < 300e3);
}

static void test_feed_loss(void)
{
  xh_vlock v;
  static struct xh_vsync_page page;
  run r = { .lock = true, .P = S25, .d_true = 0, .latch_true = 9100e3, .end = 40 * SEC, .measure_from = 5 * SEC, .hint = true,
            .stop_feed_at = 15 * SEC, .resume_feed_at = 25 * SEC };
  rng = 99;
  simulate(&r, &v, &page);
  // the kernel went back to its own cadence while the times were missing, the engine said so, and both came back
  CHECK(r.fell_back && r.relocked);
  CHECK(v.losses == 1 && v.locks == 2 && v.state == XH_VL_LOCKED);
  CHECK(page.k_own > 1000 && page.k_ticks > 2000);
  // no burst and no hole across the switches (own cadence 8.333 ms, grid 8.323 ms, fires up to 300 us late)
  CHECK(r.min_spacing > 0.45 * S25 && r.max_spacing < 1.5 * S25 + 300e3);
  printf("  feed loss: grid ticks %llu, own %llu, tick spacing %.2f..%.2f ms\n", (unsigned long long)page.k_ticks, (unsigned long long)page.k_own,
         r.min_spacing / 1e6, r.max_spacing / 1e6);
}

static void test_rate_change_system(void)
{
  xh_vlock v;
  static struct xh_vsync_page page;
  run r = { .lock = true, .P = S25, .d_true = 300e3, .latch_true = 9100e3, .end = 30 * SEC, .measure_from = 20 * SEC, .hint = true,
            .stop_feed_at = INT64_MAX, .resume_feed_at = INT64_MAX, .rate_change_at = 10 * SEC, .P2 = 2 * S25 };
  rng = 4242;
  simulate(&r, &v, &page);
  // after 120 -> 60 Hz: locked again on 16.65 ms, every frame of the guest on a refresh of its own
  CHECK(v.state == XH_VL_LOCKED && v.rate_changes >= 1 && fabs(v.period - 2 * S25) < 3000.0 && v.mult == 1);
  CHECK(100.0 * r.shown / r.handed > 90.0);         // at 60 Hz every frame that crosses the deadline meets the next one
  printf("  120 -> 60 Hz: locked %llu times, period %.4f ms, %.1f%% shown after the change\n", (unsigned long long)v.locks, v.period / 1e6,
         100.0 * r.shown / r.handed);
}

static void test_publish_and_report(void)
{
  xh_vlock v;
  struct xh_vsync_page page;
  memset(&page, 0, sizeof page);
  xh_vlock_init(&v, &(xh_vlock_cfg){ .nominal_ns = SEC / 120, .lead_ns = 5 * MS });
  int64_t now = 10 * SEC;
  xh_vlock_grid g = xh_vlock_step(&v, now);
  xh_vlock_publish(&v, &g, &page, now, to_ticks(now), TICKS_HZ);
  CHECK(!g.locked && page.flags == 0 && page.magic == XH_VSYNC_MAGIC && page.seq == 2);
  for (int i = 0; i < 6; i++, now += 100 * MS) xh_vlock_vsync(&v, (int64_t)(1e6 + (ceil((now - 1e6) / S25) + 2) * S25), (int64_t)S25, now);
  g = xh_vlock_step(&v, now);
  xh_vlock_publish(&v, &g, &page, now, to_ticks(now), TICKS_HZ);
  CHECK(g.locked && page.flags == XH_VSYNC_LOCKED && page.seq == 4 && page.anchor <= to_ticks(now));
  CHECK(llabs((int64_t)(page.period_q32 >> 32) - 199749) <= 1);
  // the fixed lead: the tick 5 ms before a vsync time
  CHECK(fabs(wrap_sym_test((double)g.anchor_ns + 5e6 - v.base, S25)) < 1000.0);
  CHECK(page.valid_until > to_ticks(now) && page.valid_until <= to_ticks(now + 500 * MS));
  // the line
  char line[1200];
  CHECK(!xh_vlock_report(&v, now, &page, line, sizeof line));
  for (int i = 0; i < 50; i++) xh_vlock_handoff(&v, (uint32_t)i, now + i * (int64_t)S25, 3 * MS);
  page.k_ticks = 120; page.k_version = XH_VSYNC_VERSION; page.k_late[1] = 100; page.k_late[3] = 20;
  CHECK(xh_vlock_report(&v, now + SEC, &page, line, sizeof line));
  CHECK(strstr(line, "display: vsync lock: locked") && strstr(line, "phase error") && strstr(line, "(fixed)") &&
        strstr(line, "kernel: 120 grid ticks, 0 own, late p50 <100 us p99 <500 us"));
  printf("  line: %s\n", line);
  // stale: free again, and the reason in the line
  g = xh_vlock_step(&v, now + 2 * SEC);
  CHECK(!g.locked && v.state == XH_VL_NONE);
  CHECK(xh_vlock_report(&v, now + 2 * SEC, &page, line, sizeof line) && strstr(line, "free (no vsync time within the stale limit"));
}

int main(void)
{
  test_acquire_and_drift();
  test_phase_jump_and_rates();
  test_kernel_side();
  test_phase_mode();
  test_publish_and_report();
  test_system();
  test_feed_loss();
  test_rate_change_system();
  if (failures) { printf("test_vsynclock: %d failures\n", failures); return 1; }
  printf("test_vsynclock: all passed\n");
  return 0;
}
