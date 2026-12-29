// SPDX-License-Identifier: MIT
// One frame of the render server end to end, as the host sees it (frame-line=1; off by default; a hand port of upstream
// OneiOS's runtime/xnuhost/src/frame_path.rs, d64e4bbc, with its one stage that has no counterpart here renamed). A line
// every 10 s while the guest draws, its stages as p50/p95/max in milliseconds:
//
//   frame: 10 s: 137 guest frames (13.7/s), 120 of them under 0.5 s apart; ms p50/p95/max: interval 8.4/33.0/120.0; flush ->
//   the next frame's first GPU submission (the render server's CPU and its waits) 5.0/20.0/60.0; first submission -> flush
//   3.0/9.0/20.0, of it GPU (submission -> retired, 119 fences) 2.0/6.0/18.0 and retired -> the guest's flush 1.0/4.0/10.0;
//   the flush itself (buffer wait and copy) 1.0/2.0/6.0; touch -> next flush 20.0/60.0/90.0 (45 touches); 3 flushes with no
//   GPU work before them
//
// The events, each from where it happens: a fenced submission of the render server's context and its retirement
// (gpu3d_kgsl.c), the guest's flush of its scanout (virtio_gpu.c flush_blob: the point where display.c counts a frame
// too) and each touch frame sent to the guest (input.c). A frame is the span between two flushes: "flush -> first
// submission" is what the render server did before its GPU work (its commit, layout and encoding, and its waits for vsync,
// a Mach reply or a CPU), "first submission -> flush" its GPU work and the guest's way back to the swap. The interval is
// their sum; only intervals under BURST_US count in it (a frame after a pause is no frame rate). Upstream's stage "the
// helper's answer" is the flush itself here: xnuhost copies the frame into one of the display helper's buffers (or names it
// to the helper) inside the flush and answers the guest after that, so the stage is the flush command's own duration, the
// wait for a free buffer plus the copy.
//
// frame-gap-probe=1 (also off by default, alone or with frame-line; port of upstream's f050f883 and edd62b73) adds a `frame-gap:`
// line saying where the vCPUs' time went between two flushes less than 0.5 s apart: at each flush every started vCPU's wall,
// iOS-turn ticks (perf.ticks_user), guest-idle ticks (perf.ticks_idle) and host runqueue wait (the second field of
// /proc/self/task/<tid>/schedstat, kept open per vCPU) are read, and the deltas since the last flush summed over the vCPUs. A
// category (iOS turns, other vCPU time, guest idle, host runqueue wait) is counted for a gap when it holds over a third of
// the summed wall. The perf counters are written by their vCPU's own thread without a lock, as perf.c's report reads them:
// the flush thread reads them as relaxed atomic loads of an aligned u64, so a sample can miss a span in progress (the
// counters are credited when a span ends) and is approximate. The runqueue wait can overlap the other three.
//
// The histograms are xh_hist (perf.c): four buckets per power of two, so a quantile is good to about 19 %. Cost with the
// switch off: one branch on a bool set once at the start, no lock, no clock read. On: a lock and a few stores per event
// (about 2000 a second at most). The lock is a leaf: nothing is called with it held, the line is logged after it is released.
#include "xnuhost.h"
#include "gpu3d.h"
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define BURST_US 500000u                  // two flushes further apart than this are a pause, not a frame interval
#define PERIOD_US 10000000u               // the report's period

typedef struct {
  uint64_t since, last_flush;
  uint64_t first_submit;                  // the render server's first fenced submission since the last flush (0: none)
  uint64_t last_retire;                   // its latest retirement
  uint64_t touch;                         // the first touch frame sent since the last flush (0: none)
  uint64_t flushes, burst, no_gpu, touches;
  xh_hist interval, before_gpu, to_flush, gpu, retired_to_flush, flush_copy, touch_to_flush;
  // frame-gap-probe: the gaps, their lengths, and per category the lengths of the gaps it holds over a third of; the waited share
  uint64_t gaps;
  xh_hist gap_ms, gap_busy, gap_kernel, gap_idle, gap_wait, waited_pct;
} fp_state;

static struct {
  bool on;                                // set once at the start, before any event
  bool probe;                             // frame-gap-probe, the same
  pthread_mutex_t lock;
  fp_state s;
} fp = { .lock = PTHREAD_MUTEX_INITIALIZER };

static bool is_on(void) { return __atomic_load_n(&fp.on, __ATOMIC_RELAXED); }
static bool probe_on(void) { return __atomic_load_n(&fp.probe, __ATOMIC_RELAXED); }

static void add(xh_hist *h, uint64_t us) { xh_hist_add(h, us > UINT64_MAX / 1000u ? UINT64_MAX : us * 1000u); }

// p50/p95/max in ms, "-" with no sample.
static void three(char *out, size_t n, const xh_hist *h)
{
  if (!h->n) { snprintf(out, n, "-"); return; }
  snprintf(out, n, "%.1f/%.1f/%.1f", (double)xh_hist_quantile(h, 0.5) / 1e6, (double)xh_hist_quantile(h, 0.95) / 1e6, (double)h->max_ns / 1e6);
}

static void flush_counts(fp_state *s, uint64_t now, uint64_t took_us)
{
  s->flushes++;
  if (!s->since) s->since = now;
  if (s->last_flush && now >= s->last_flush && now - s->last_flush < BURST_US) {
    s->burst++;
    add(&s->interval, now - s->last_flush);
  }
  if (s->first_submit && now >= s->first_submit) {
    if (s->last_flush && s->first_submit >= s->last_flush && s->first_submit - s->last_flush < BURST_US)
      add(&s->before_gpu, s->first_submit - s->last_flush);
    add(&s->to_flush, now - s->first_submit);
    if (s->last_retire >= s->first_submit && now >= s->last_retire) add(&s->retired_to_flush, now - s->last_retire);
  } else {
    s->no_gpu++;
  }
  add(&s->flush_copy, took_us);
  if (s->touch && now >= s->touch) {
    s->touches++;
    add(&s->touch_to_flush, now - s->touch);
  }
  s->touch = 0;
  s->first_submit = 0;
  s->last_flush = now;
}

static void format_line(const fp_state *s, double secs, char *line, size_t n)
{
  char interval[40], before[40], to_flush[40], gpu[40], retired[40], copy[40], touch[40], touches[96] = "";
  three(interval, sizeof interval, &s->interval);
  three(before, sizeof before, &s->before_gpu);
  three(to_flush, sizeof to_flush, &s->to_flush);
  three(gpu, sizeof gpu, &s->gpu);
  three(retired, sizeof retired, &s->retired_to_flush);
  three(copy, sizeof copy, &s->flush_copy);
  if (s->touches) {
    three(touch, sizeof touch, &s->touch_to_flush);
    snprintf(touches, sizeof touches, "; touch -> next flush %s (%llu touches)", touch, (unsigned long long)s->touches);
  }
  snprintf(line, n,
           "frame: %.0f s: %llu guest frames (%.1f/s), %llu of them under 0.5 s apart; ms p50/p95/max: interval %s; flush -> the next frame's first GPU "
           "submission (the render server's CPU and its waits) %s; first submission -> flush %s, of it GPU (submission -> retired, %llu fences) %s and "
           "retired -> the guest's flush %s; the flush itself (buffer wait and copy) %s%s; %llu flushes with no GPU work before them",
           secs, (unsigned long long)s->flushes, (double)s->flushes / (secs > 0.001 ? secs : 0.001), (unsigned long long)s->burst, interval, before,
           to_flush, (unsigned long long)s->gpu.n, gpu, retired, copy, touches, (unsigned long long)s->no_gpu);
}

// The gap line: how many gaps, their length, how many each category holds over a third of, the waited share.
static void format_gap_line(const fp_state *s, double secs, char *line, size_t n)
{
  char gap[40], busy[40], kernel[40], idle[40], wait[40], waited[40];
  three(gap, sizeof gap, &s->gap_ms);
  three(busy, sizeof busy, &s->gap_busy);
  three(kernel, sizeof kernel, &s->gap_kernel);
  three(idle, sizeof idle, &s->gap_idle);
  three(wait, sizeof wait, &s->gap_wait);
  three(waited, sizeof waited, &s->waited_pct);
  snprintf(line, n, "frame-gap: %.0f s: %llu gaps (ms p50/p95/max %s) between flushes: iOS turns %s, other vCPU time %s, guest idle %s, host runqueue wait %s; "
           "waited for a host CPU, %% of wall p50/p95/max %s", secs, (unsigned long long)s->gaps, gap, busy, kernel, idle, wait, waited);
}

// The lines once 10 s have passed since the period's first flush (bit 0: the frame line, with frame-line on and a flush in the
// period; bit 1: the gap line, with the probe on and a gap in it), and a new period that keeps what spans two (the last flush, a
// submission or touch not flushed yet, the last retirement). Lock held.
static unsigned take_locked(uint64_t now, char *line, size_t n, char *gap, size_t gn)
{
  fp_state *s = &fp.s;
  if (!s->since || now < s->since + PERIOD_US) return 0;
  const double secs = (double)(now - s->since) / 1e6;
  unsigned have = 0;
  if (is_on() && s->flushes) { format_line(s, secs, line, n); have |= 1; }
  if (probe_on() && s->gaps) { format_gap_line(s, secs, gap, gn); have |= 2; }
  const uint64_t last_flush = s->last_flush, first_submit = s->first_submit, last_retire = s->last_retire, touch = s->touch;
  memset(s, 0, sizeof *s);
  s->last_flush = last_flush;
  s->first_submit = first_submit;
  s->last_retire = last_retire;
  s->touch = touch;
  return have;
}

// ---- frame-gap-probe: where the vCPUs' time between two flushes went ----------------------------------------------------
// One vCPU's counter ticks since the previous sample: busy = an iOS thread's turn (perf.ticks_user), idle = asleep in the guest's
// idle, kernel = the rest of the wall (the host's work for its traps), wait = runnable but not running on the host (schedstat,
// as ticks; it can overlap the others).
static uint64_t sat_sub(uint64_t a, uint64_t b) { return a > b ? a - b : 0; }

xh_gap_part xh_gap_delta(xh_gap_mark *m, uint64_t now, uint64_t busy, uint64_t idle, uint64_t wait_ns, uint64_t hz)
{
  const xh_gap_mark prev = *m;
  *m = (xh_gap_mark){ now, busy, idle, wait_ns };
  if (!prev.wall) return (xh_gap_part){ 0 };                   // the first sample is a baseline
  const uint64_t wall = sat_sub(now, prev.wall);
  const uint64_t b = sat_sub(busy, prev.busy) < wall ? sat_sub(busy, prev.busy) : wall;
  const uint64_t i = sat_sub(idle, prev.idle) < wall - b ? sat_sub(idle, prev.idle) : wall - b;
  const uint64_t w = (uint64_t)((unsigned __int128)sat_sub(wait_ns, prev.wait_ns) * hz / 1000000000u);
  return (xh_gap_part){ b, i, wall - b - i, w < wall ? w : wall };
}

static struct {
  pthread_mutex_t lock;                   // the sampling's state is the flush thread's; the lock keeps a second caller (a test) honest
  xh_gap_mark mark[XH_MAX_CPUS];
  int fd[XH_MAX_CPUS], tid[XH_MAX_CPUS];  // schedstat of the vCPU's thread, opened when first needed (and again if its tid changed)
  uint64_t samples;
} gp = { .lock = PTHREAD_MUTEX_INITIALIZER };

// The thread's time spent runnable on a host runqueue, ns (the second field of schedstat); false when it cannot be read.
static bool wait_ns_of(unsigned i, int tid, uint64_t *out)
{
  if (gp.tid[i] != tid) {
    if (gp.fd[i] > 0) close(gp.fd[i]);
    char path[64];
    snprintf(path, sizeof path, "/proc/self/task/%d/schedstat", tid);
    gp.fd[i] = open(path, O_RDONLY | O_CLOEXEC);
    gp.tid[i] = tid;
  }
  char buf[96];
  unsigned long long run, wait;
  ssize_t got = gp.fd[i] > 0 ? pread(gp.fd[i], buf, sizeof buf - 1, 0) : -1;
  if (got <= 0) return false;
  buf[got] = 0;
  if (sscanf(buf, "%llu %llu", &run, &wait) != 2) return false;
  *out = wait;
  return true;
}

void xh_gap_sample_now(xh_gap_sample *out)
{
  memset(out, 0, sizeof *out);
  const uint64_t now = xh_counter(), hz = xh_counter_hz() ? xh_counter_hz() : 1;
  pthread_mutex_lock(&gp.lock);
  gp.samples++;
  for (unsigned i = 0; i < g_ncpu && i < XH_MAX_CPUS; i++) {
    const xh_vcpu *v = &g_vcpu[i];
    if (!__atomic_load_n(&v->started, __ATOMIC_ACQUIRE)) continue;
    uint64_t wait = gp.mark[i].wait_ns;                          // unreadable: no change, so no wait share
    wait_ns_of(i, __atomic_load_n(&v->tid, __ATOMIC_RELAXED), &wait);
    out->part[i] = xh_gap_delta(&gp.mark[i], now, __atomic_load_n(&v->perf.ticks_user, __ATOMIC_RELAXED),
                                __atomic_load_n(&v->perf.ticks_idle, __ATOMIC_RELAXED), wait, hz);
  }
  pthread_mutex_unlock(&gp.lock);
}

// The attribution of the gap before a flush at now (last: the flush before it, 0 for the first): gaps under BURST_US only; a category
// owns the gap when it holds over a third of the summed wall of the started vCPUs.
static void gap_attribute(fp_state *s, uint64_t last, uint64_t now, const xh_gap_sample *g)
{
  if (!last || now <= last || now - last >= BURST_US) return;       // a pause is no frame gap
  uint64_t wall = 0, busy = 0, kernel = 0, idle = 0, wait = 0;
  for (unsigned i = 0; i < XH_MAX_CPUS; i++) {
    const xh_gap_part *p = &g->part[i];
    wall += p->busy + p->idle + p->kernel;
    busy += p->busy;
    kernel += p->kernel;
    idle += p->idle;
    wait += p->wait;
  }
  if (!wall) return;
  s->gaps++;
  add(&s->gap_ms, now - last);
  xh_hist_add(&s->waited_pct, (uint64_t)((unsigned __int128)wait * 100000000u / wall));    // 1 % is shown as 1.0 (ms)
  if (busy * 3 > wall) add(&s->gap_busy, now - last);
  if (kernel * 3 > wall) add(&s->gap_kernel, now - last);
  if (idle * 3 > wall) add(&s->gap_idle, now - last);
  if (wait * 3 > wall) add(&s->gap_wait, now - last);
}

void xh_frame_path_start(const xh_config *c)
{
  if (c->frame_line) {
    __atomic_store_n(&fp.on, true, __ATOMIC_RELAXED);
    LOGI("frame: frame-line is on: one line every 10 s with the stages of a frame (render server, GPU, flush)");
  }
  if (c->frame_gap_probe) {
    __atomic_store_n(&fp.probe, true, __ATOMIC_RELAXED);
    LOGI("frame: frame-gap-probe is on: one frame-gap line every 10 s with where the vCPUs' time between two flushes went");
  }
}

// A fenced submission of the render server's context (CLOCK_MONOTONIC us).
void xh_frame_submit(uint64_t now_us)
{
  if (!is_on()) return;
  pthread_mutex_lock(&fp.lock);
  if (!fp.s.first_submit) fp.s.first_submit = now_us;
  pthread_mutex_unlock(&fp.lock);
}

// A fence of the render server retired, took_us after its submission.
void xh_frame_retired(uint64_t now_us, uint64_t took_us)
{
  if (!is_on()) return;
  pthread_mutex_lock(&fp.lock);
  fp.s.last_retire = now_us;
  add(&fp.s.gpu, took_us);
  pthread_mutex_unlock(&fp.lock);
}

// A touch frame went to the guest (its scan time, CLOCK_MONOTONIC us).
void xh_frame_touch(uint64_t scan_us)
{
  if (!is_on()) return;
  pthread_mutex_lock(&fp.lock);
  if (!fp.s.touch) fp.s.touch = scan_us ? scan_us : 1;
  pthread_mutex_unlock(&fp.lock);
}

// The guest flushed its scanout and a frame was shown, flush_took_us after the flush command began. The lines are logged
// here, after the lock is released. gap: the vCPUs' deltas for the frame-gap probe (NULL: none).
void xh_frame_flush_gap_at(uint64_t now_us, uint64_t flush_took_us, const xh_gap_sample *gap)
{
  char line[1400], gap_line[600];
  pthread_mutex_lock(&fp.lock);
  const uint64_t last = fp.s.last_flush;
  flush_counts(&fp.s, now_us, flush_took_us);
  if (gap) gap_attribute(&fp.s, last, now_us, gap);
  const unsigned have = take_locked(now_us, line, sizeof line, gap_line, sizeof gap_line);
  pthread_mutex_unlock(&fp.lock);
  if (have & 1) LOGI("%s", line);
  if (have & 2) LOGI("%s", gap_line);
}

void xh_frame_flush_at(uint64_t now_us, uint64_t flush_took_us)
{
  if (!is_on() && !probe_on()) return;
  xh_gap_sample g;
  if (probe_on()) xh_gap_sample_now(&g);
  xh_frame_flush_gap_at(now_us, flush_took_us, probe_on() ? &g : NULL);
}

// virtio_gpu.c: the flush that began at began_us (its own clock) has copied its frame. The clock is read here, so the
// flush path reads none with the switch off.
void xh_frame_flush(uint64_t began_us)
{
  if (!is_on() && !probe_on()) return;
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  const uint64_t now = (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
  xh_frame_flush_at(now, now > began_us ? now - began_us : 0);
}

// Tests only: the state emptied and the switch set; the period's line made now into line (false: none yet); a number that
// is 0 only while nothing was recorded.
void xh_frame_path_test_reset(bool on)
{
  pthread_mutex_lock(&fp.lock);
  memset(&fp.s, 0, sizeof fp.s);
  pthread_mutex_unlock(&fp.lock);
  pthread_mutex_lock(&gp.lock);
  memset(gp.mark, 0, sizeof gp.mark);
  gp.samples = 0;
  pthread_mutex_unlock(&gp.lock);
  __atomic_store_n(&fp.on, on, __ATOMIC_RELAXED);
  __atomic_store_n(&fp.probe, false, __ATOMIC_RELAXED);
}

void xh_frame_path_test_probe(bool on) { __atomic_store_n(&fp.probe, on, __ATOMIC_RELAXED); }

uint64_t xh_frame_path_test_samples(void) { return gp.samples; }

// The gap line of the period (false: none).
bool xh_frame_path_test_take_gap(uint64_t now_us, char *gap, size_t gn)
{
  char line[1400];
  pthread_mutex_lock(&fp.lock);
  const unsigned have = take_locked(now_us, line, sizeof line, gap, gn);
  pthread_mutex_unlock(&fp.lock);
  return have & 2;
}

bool xh_frame_path_test_take(uint64_t now_us, char *line, size_t n)
{
  pthread_mutex_lock(&fp.lock);
  char gap[600];
  const unsigned have = take_locked(now_us, line, n, gap, sizeof gap);
  pthread_mutex_unlock(&fp.lock);
  return have & 1;
}

uint64_t xh_frame_path_test_events(void)
{
  pthread_mutex_lock(&fp.lock);
  const fp_state *s = &fp.s;
  uint64_t sum = s->since + s->last_flush + s->first_submit + s->last_retire + s->touch + s->flushes + s->burst + s->no_gpu + s->touches + s->gpu.n + s->gaps;
  pthread_mutex_unlock(&fp.lock);
  return sum;
}
