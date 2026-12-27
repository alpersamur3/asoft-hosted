// SPDX-License-Identifier: MIT
// The vsync lock's logic (vsynclock.h). Times are CLOCK_MONOTONIC ns, passed in.
#include "vsynclock.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define US 1000ll
#define MS 1000000ll
#define SEC 1000000000ll
#define LOCK_ANCHORS 4                              // anchors before a lock, spanning at least LOCK_SPAN
#define LOCK_SPAN (250 * MS)
#define LOCK_RMS 150000.0                           // ns: a fit worse than this is not one grid
#define LOOP_GAIN 0.5                               // of the phase error taken per second
#define LOOP_FRAMES 20                              // hand-offs a second the loop needs to correct
#define MEASURED 16                                 // presents before their medians replace the defaults

static double wrap_pos(double x, double p) { double r = fmod(x, p); return r < 0 ? r + p : r; }        // [0, p)
static double wrap_sym(double x, double p) { return wrap_pos(x + p / 2, p) - p / 2; }                // [-p/2, p/2)

static int cmp_i64(const void *a, const void *b)
{
  int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
  return x < y ? -1 : x > y;
}

// The q-quantile (nearest rank) of n values (n <= XH_VL_WINDOW); 0 for none.
static int64_t quantile(const int64_t *x, unsigned n, double q)
{
  if (!n) return 0;
  int64_t tmp[XH_VL_WINDOW];
  if (n > XH_VL_WINDOW) n = XH_VL_WINDOW;
  memcpy(tmp, x, n * sizeof *x);
  qsort(tmp, n, sizeof *tmp, cmp_i64);
  unsigned k = (unsigned)ceil(q * n);
  if (k < 1) k = 1;
  if (k > n) k = n;
  return tmp[k - 1];
}

void xh_vlock_init(xh_vlock *v, const xh_vlock_cfg *cfg)
{
  memset(v, 0, sizeof *v);
  v->cfg = *cfg;
  if (v->cfg.nominal_ns <= 0) v->cfg.nominal_ns = SEC / 120;
  if (v->cfg.margin_ns <= 0) v->cfg.margin_ns = 3000 * US;
  if (v->cfg.latch_ns <= 0) v->cfg.latch_ns = 9100 * US;
  if (v->cfg.transport_ns <= 0) v->cfg.transport_ns = 400 * US;
  if (v->cfg.stale_ns <= 0) v->cfg.stale_ns = 500 * MS;
  if (v->cfg.slew_ns <= 0) v->cfg.slew_ns = 100 * US;
  if (v->cfg.render_ns <= 0) v->cfg.render_ns = 4000 * US;
  v->state = XH_VL_NONE;
  v->why = "no vsync time yet";
  v->mult = 1;
}

static void lose(xh_vlock *v, int state, const char *why)
{
  if (v->state == XH_VL_LOCKED) v->losses++;
  if (v->state != state || v->state == XH_VL_LOCKED) v->gen++;
  v->state = state;
  v->why = why;
  v->na = 0;
  v->bad = 0;
  v->placed = false;
}

// Least squares of the anchors on whole periods: t = a + b n, with n counted at pref, then once more at the fitted b.
static void fit(xh_vlock *v, double pref)
{
  if (v->na < 2) { v->period = pref; v->base = (double)v->at[v->na - 1]; v->rms = 0; return; }
  double a = 0, b = pref;
  double n[XH_VL_ANCHORS], t[XH_VL_ANCHORS];
  for (int pass = 0; pass < 2; pass++) {
    double mn = 0, mt = 0;
    for (unsigned i = 0; i < v->na; i++) {
      t[i] = (double)(v->at[i] - v->at[0]);
      n[i] = round(t[i] / b);
      mn += n[i]; mt += t[i];
    }
    mn /= v->na; mt /= v->na;
    double snn = 0, snt = 0;
    for (unsigned i = 0; i < v->na; i++) { snn += (n[i] - mn) * (n[i] - mn); snt += (n[i] - mn) * (t[i] - mt); }
    if (snn <= 0) break;
    b = snt / snn;
    a = mt - b * mn;
  }
  double ss = 0;
  for (unsigned i = 0; i < v->na; i++) { double r = t[i] - (a + b * n[i]); ss += r * r; }
  v->rms = sqrt(ss / v->na);
  v->period = b;
  v->base = (double)v->at[0] + a + b * n[v->na - 1];
}

void xh_vlock_vsync(xh_vlock *v, int64_t t, int64_t hint, int64_t now)
{
  v->anchors++;
  if (v->na && now - v->last_rx > v->cfg.stale_ns) lose(v, XH_VL_ACQUIRE, "the vsync times had stopped");
  v->last_rx = now;
  if (hint > 0) {
    if (v->hint > 0 && llabs(hint - v->hint) * 100 > v->hint) {             // more than 1 %: another refresh rate
      v->rate_changes++;
      lose(v, XH_VL_ACQUIRE, "the panel's period changed");
      v->period = 0;
    }
    v->hint = hint;
  }
  double pref = v->hint > 0 ? (double)v->hint : v->period > 0 ? v->period : (double)v->cfg.nominal_ns;
  if (v->na) {
    const int64_t last = v->at[v->na - 1];
    if ((double)(t - last) < pref / 2) { v->ignored++; return; }          // the same vsync again, or an older one
    if (v->na >= 3 && v->period > 0) {
      const double r = wrap_sym((double)t - v->base, v->period);
      if (fabs(r) > v->period / 8) {
        if (++v->bad < 3) { v->ignored++; return; }
        v->rate_changes++;
        lose(v, XH_VL_ACQUIRE, "the vsync times left the grid");
        v->period = 0;
        pref = v->hint > 0 ? (double)v->hint : (double)v->cfg.nominal_ns;
      } else v->bad = 0;
    }
  }
  if (v->na == XH_VL_ANCHORS) { memmove(&v->at[0], &v->at[1], (XH_VL_ANCHORS - 1) * sizeof v->at[0]); v->na--; }
  v->at[v->na++] = t;
  fit(v, pref);
  unsigned mult = 1;                                          // never faster than the rate the guest was told
  while (mult < 8 && v->period * mult < (double)v->cfg.nominal_ns * 0.98) mult++;
  const bool good = v->na >= LOCK_ANCHORS && v->at[v->na - 1] - v->at[0] >= LOCK_SPAN && v->rms < LOCK_RMS &&
                    (v->hint <= 0 || fabs(v->period - (double)v->hint) < 0.005 * (double)v->hint);
  if (good && v->state != XH_VL_LOCKED) {
    v->state = XH_VL_LOCKED;
    v->locks++;
    v->gen++;
    v->placed = false;
    v->mult = mult;
  } else if (good && mult != v->mult) {
    v->mult = mult;
    v->gen++;
  } else if (!good && v->state == XH_VL_LOCKED) {
    lose(v, XH_VL_ACQUIRE, "the vsync times do not fit one grid");
  } else if (!good) {
    v->state = XH_VL_ACQUIRE;
    v->why = "acquiring the panel's grid";
    v->mult = mult;
  }
}

void xh_vlock_handoff(xh_vlock *v, uint32_t seq, int64_t now, int64_t since_tick)
{
  v->handoffs++;
  if (v->nho < XH_VL_WINDOW) v->ho[v->nho++] = now;
  if (since_tick >= 0 && since_tick < 100 * MS && v->nr < XH_VL_WINDOW) v->r[v->nr++] = since_tick;
  v->hist[v->hist_next % XH_VL_HISTORY].seq = seq;
  v->hist[v->hist_next % XH_VL_HISTORY].t = now;
  v->hist_next++;
}

void xh_vlock_present(xh_vlock *v, uint32_t seq, int64_t present, int64_t latch_before, int64_t now)
{
  (void)now;
  if (present <= 0) { v->unlatched++; v->sec_unlatched++; return; }
  v->presents++;
  v->sec_presents++;
  bool found = false;
  const unsigned back = v->hist_next < XH_VL_HISTORY ? v->hist_next : XH_VL_HISTORY;
  for (unsigned k = 1; k <= back; k++) {
    const unsigned i = (v->hist_next - k) % XH_VL_HISTORY;
    if (v->hist[i].seq != seq) continue;
    const int64_t hp = present - v->hist[i].t;
    if (hp > 0 && hp < 200 * MS && v->nhp < XH_VL_WINDOW) v->hp[v->nhp++] = hp;
    found = true;
    break;
  }
  if (!found) v->unmatched++;
  v->dsamp[v->dnext++ % XH_VL_SAMPLES] = present;
  if (v->nd < XH_VL_SAMPLES) v->nd++;
  if (latch_before > 0 && latch_before < 100 * MS) {
    v->lsamp[v->lnext++ % XH_VL_SAMPLES] = latch_before;
    if (v->nl < XH_VL_SAMPLES) v->nl++;
  }
}

double xh_vlock_phase_mode(const double *x, unsigned n, double period, unsigned *near)
{
  enum { BINS = 32 };
  unsigned h[BINS] = { 0 };
  if (near) *near = 0;
  if (!n || period <= 0) return 0;
  for (unsigned i = 0; i < n; i++) h[(unsigned)(wrap_pos(x[i], period) / period * BINS) % BINS]++;
  unsigned best = 0, best_count = 0;
  for (unsigned b = 0; b < BINS; b++) {
    const unsigned c = h[(b + BINS - 1) % BINS] + h[b] + h[(b + 1) % BINS];
    if (c > best_count) { best_count = c; best = b; }
  }
  const double center = (best + 0.5) * period / BINS, half = 1.5 * period / BINS;
  double sum = 0;
  unsigned m = 0;
  for (unsigned i = 0; i < n; i++) {
    const double d = wrap_sym(x[i] - center, period);
    if (fabs(d) <= half) { sum += d; m++; }
  }
  if (near) *near = m;
  return wrap_pos(center + (m ? sum / m : 0), period);
}

double xh_vlock_latch(const xh_vlock *v)
{
  if (v->nl >= MEASURED) return (double)quantile(v->lsamp, v->nl, 0.5);
  return (double)v->cfg.latch_ns;
}

double xh_vlock_d(const xh_vlock *v)
{
  if (v->nd < MEASURED || v->state != XH_VL_LOCKED || v->period <= 0) return 0;
  double x[XH_VL_SAMPLES];
  for (unsigned i = 0; i < v->nd; i++) x[i] = wrap_pos((double)v->dsamp[i] - v->base, v->period);
  return wrap_sym(xh_vlock_phase_mode(x, v->nd, v->period, NULL), v->period);
}

double xh_vlock_target(const xh_vlock *v)
{
  const double p = v->period > 0 ? v->period : (double)v->cfg.nominal_ns;
  return wrap_pos(xh_vlock_d(v) - xh_vlock_latch(v) - (double)v->cfg.transport_ns - (double)v->cfg.margin_ns, p);
}

// Keep the phase in (-T, 0] (the same ticks), the goal beside it.
static void normalize(xh_vlock *v, double T)
{
  while (v->offset > 0) { v->offset -= T; v->goal -= T; }
  while (v->offset <= -T) { v->offset += T; v->goal += T; }
}

xh_vlock_grid xh_vlock_step(xh_vlock *v, int64_t now)
{
  xh_vlock_grid g = { 0 };
  if (v->state == XH_VL_LOCKED && now - v->last_rx > v->cfg.stale_ns) lose(v, XH_VL_NONE, "no vsync time within the stale limit (the helper stopped sending)");
  if (v->state != XH_VL_LOCKED || v->period <= 0) return g;
  const double T = v->period * v->mult;
  if (v->cfg.lead_ns > 0) {
    v->offset = v->goal = -(double)v->cfg.lead_ns;
    v->placed = true;
  } else if (!v->placed) {
    // first placement: the hand-offs' mode at the target, from the tick -> hand-off time measured so far (else the guess)
    const double render = v->nr >= 10 ? (double)quantile(v->r, v->nr, 0.5) : (double)v->cfg.render_ns;
    v->offset = v->goal = xh_vlock_target(v) - render;
    v->placed = true;
  } else {
    const double step = v->goal - v->offset, s = (double)v->cfg.slew_ns;
    v->offset += step > s ? s : step < -s ? -s : step;
  }
  normalize(v, T);
  const double first = v->base + v->offset;
  double anchor = first + floor(((double)now - first) / T) * T;
  if (anchor > (double)now) anchor -= T;
  g.locked = true;
  g.anchor_ns = (int64_t)floor(anchor);
  g.period_ns = T;
  g.valid_until_ns = v->last_rx + v->cfg.stale_ns;
  return g;
}

void xh_vlock_publish(xh_vlock *v, const xh_vlock_grid *g, struct xh_vsync_page *page, int64_t now_ns, uint64_t now_ticks, uint64_t ticks_hz)
{
  volatile struct xh_vsync_page *p = page;
  const uint32_t seq = p->seq;
  __atomic_store_n(&page->seq, seq + 1, __ATOMIC_RELAXED);
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  const double rate = (double)ticks_hz / 1e9;
  if (g->locked && g->valid_until_ns > now_ns && g->anchor_ns <= now_ns && ticks_hz) {
    const double back = (double)(now_ns - g->anchor_ns) * rate, ahead = (double)(g->valid_until_ns - now_ns) * rate;
    p->anchor = now_ticks - (uint64_t)llround(back);
    p->period_q32 = (uint64_t)llround(g->period_ns * rate * 4294967296.0);
    p->valid_until = now_ticks + (uint64_t)llround(ahead);
    p->flags = XH_VSYNC_LOCKED;
  } else {
    p->flags = 0;
  }
  p->gen = v->gen;
  p->magic = XH_VSYNC_MAGIC;
  p->version = XH_VSYNC_VERSION;
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  __atomic_store_n(&page->seq, seq + 2, __ATOMIC_RELEASE);
}

static const char *late_label(unsigned bin)
{
  static const char *const labels[XH_VSYNC_LATE_BINS] = { "<50 us", "<100 us", "<250 us", "<500 us", "<1 ms", "<2 ms", "<4 ms", ">=4 ms" };
  return labels[bin < XH_VSYNC_LATE_BINS ? bin : XH_VSYNC_LATE_BINS - 1];
}

// The bin that holds the q-quantile of a histogram.
static unsigned hist_quantile(const uint64_t *h, unsigned bins, double q)
{
  uint64_t total = 0, run = 0;
  for (unsigned i = 0; i < bins; i++) total += h[i];
  if (!total) return 0;
  const uint64_t want = (uint64_t)ceil(q * (double)total);
  for (unsigned i = 0; i < bins; i++) { run += h[i]; if (run >= want) return i; }
  return bins - 1;
}

static const char *state_name(int s) { return s == XH_VL_LOCKED ? "locked" : s == XH_VL_ACQUIRE ? "acquiring" : "free"; }

bool xh_vlock_report(xh_vlock *v, int64_t now, const struct xh_vsync_page *page, char *line, size_t size)
{
  const volatile struct xh_vsync_page *k = page;
  if (!v->report_at) {
    v->report_at = now + SEC;
    if (k) {
      v->k_ticks0 = k->k_ticks; v->k_own0 = k->k_own; v->k_skipped0 = k->k_skipped;
      for (unsigned i = 0; i < XH_VSYNC_LATE_BINS; i++) v->k_late0[i] = k->k_late[i];
    }
    v->nho = v->nr = v->nhp = 0;
    return false;
  }
  if (now < v->report_at) return false;
  const double secs = (double)(now - v->report_at + SEC) / 1e9;
  v->report_at = now + SEC;
  // the kernel's side of this second
  uint64_t ticks = 0, own = 0, skipped = 0, late[XH_VSYNC_LATE_BINS] = { 0 };
  bool kernel_took = false;
  if (k) {
    const uint64_t t1 = k->k_ticks, o1 = k->k_own, s1 = k->k_skipped;
    ticks = t1 - v->k_ticks0; own = o1 - v->k_own0; skipped = s1 - v->k_skipped0;
    v->k_ticks0 = t1; v->k_own0 = o1; v->k_skipped0 = s1;
    for (unsigned i = 0; i < XH_VSYNC_LATE_BINS; i++) { const uint64_t l = k->k_late[i]; late[i] = l - v->k_late0[i]; v->k_late0[i] = l; }
    kernel_took = k->k_version == XH_VSYNC_VERSION;
  }
  if (v->nho >= LOOP_FRAMES && !ticks && !own) v->quiet_kernel++;
  // the loop: this second's hand-offs on the grid
  unsigned near = 0;
  double mode = 0, err = 0;
  bool measured = false;
  const double P = v->period > 0 ? v->period : (double)v->cfg.nominal_ns;
  if (v->state == XH_VL_LOCKED && v->placed && v->nho >= LOOP_FRAMES) {
    double x[XH_VL_WINDOW];
    for (unsigned i = 0; i < v->nho; i++) x[i] = wrap_pos((double)v->ho[i] - v->base, P);
    mode = xh_vlock_phase_mode(x, v->nho, P, NULL);
    for (unsigned i = 0; i < v->nho; i++) near += fabs(wrap_sym(x[i] - mode, P)) <= 500000.0;
    err = wrap_sym(mode - xh_vlock_target(v), P);
    if (v->cfg.lead_ns <= 0) v->goal = v->offset - LOOP_GAIN * err;
    measured = true;
    v->have_err = true; v->last_err = err; v->last_mode = mode;
  }
  int n = 0;
#define ADD(...) do { if (n >= 0 && (size_t)n < size) n += snprintf(line + n, size - (size_t)n, __VA_ARGS__); } while (0)
  ADD("display: vsync lock: %s", state_name(v->state));
  if (v->state != XH_VL_LOCKED) ADD(" (%s)", v->why);
  if (v->period > 0)
    ADD(", panel %.4f ms (%.3f Hz%s), fit %.0f us over %u vsync times, tick every %u refresh%s", v->period / 1e6, 1e9 / v->period,
        v->hint > 0 ? ", period given" : "", v->rms / 1e3, v->na, v->mult, v->mult == 1 ? "" : "es");
  if (measured)
    ADD("; phase error %+.2f ms (hand-offs' mode %.2f ms after a vsync time, %u%% of them within 0.5 ms; target %.2f ms)", err / 1e6, mode / 1e6,
        v->nho ? 100 * near / v->nho : 0, xh_vlock_target(v) / 1e6);
  if (v->state == XH_VL_LOCKED && v->placed)
    ADD("; tick %.2f ms %s a vsync time%s", fabs(v->offset) / 1e6, v->offset <= 0 ? "before" : "after",
        v->cfg.lead_ns > 0 ? " (fixed)" : "");
  ADD("; %.0f hand-offs/s", v->nho / secs);
  if (v->nr) ADD(", tick->hand-off p50 %.1f p90 %.1f ms", quantile(v->r, v->nr, 0.5) / 1e6, quantile(v->r, v->nr, 0.9) / 1e6);
  if (k) {
    ADD("; kernel: %llu grid ticks, %llu own", (unsigned long long)ticks, (unsigned long long)own);
    if (ticks) ADD(", late p50 %s p99 %s, %llu skipped", late_label(hist_quantile(late, XH_VSYNC_LATE_BINS, 0.5)),
                   late_label(hist_quantile(late, XH_VSYNC_LATE_BINS, 0.99)), (unsigned long long)skipped);
    if (!kernel_took && v->quiet_kernel >= 3) ADD(" (this kernel does not read asoft-vsync: no lock)");
  }
  if (v->sec_presents || v->sec_unlatched) {
    ADD("; presents %llu (%llu not latched)", (unsigned long long)v->sec_presents, (unsigned long long)v->sec_unlatched);
    if (v->nhp) {
      int64_t sum = 0;
      for (unsigned i = 0; i < v->nhp; i++) sum += v->hp[i];
      ADD(", hand-off->present mean %.1f p50 %.1f p90 %.1f ms", (double)sum / v->nhp / 1e6, quantile(v->hp, v->nhp, 0.5) / 1e6,
          quantile(v->hp, v->nhp, 0.9) / 1e6);
    }
    ADD(", actual-expected %s%+.2f ms, latch %.2f ms before present%s", v->nd >= MEASURED && v->state == XH_VL_LOCKED ? "" : "(not yet) ",
        xh_vlock_d(v) / 1e6, xh_vlock_latch(v) / 1e6, v->nl >= MEASURED ? "" : " (default)");
  }
#undef ADD
  v->nho = v->nr = v->nhp = 0;
  v->sec_presents = v->sec_unlatched = 0;
  return true;
}
