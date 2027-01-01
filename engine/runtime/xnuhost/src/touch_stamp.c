// SPDX-License-Identifier: MIT
// The touch-to-frame stamp (touch-lat), for touches from input.sock. It changes nothing the guest sees: it only reads
// clocks and logs. Each accepted socket message is a touch: it is stamped on CLOCK_MONOTONIC (µs) when it is read. The
// next frame the display shows answers the touches waiting for one: it logs one pair, for the oldest of them,
//   touch-lat in=<µs> frame=<µs> dt=<µs>
// (in: the touch read, frame: the frame shown, dt: frame - in). A touch that waits a whole second with no frame is given
// up and counted; once a second the count of the second goes out, as
//   touch-lat: <N> touches in 1 s with no guest frame
// (only when N > 0). The main loop calls xh_touch_stamp_tick once a second, so the count is printed even when no frame
// comes at all. Counters are kept under one lock: touches come from the socket thread, frames from the display thread.
#include "xnuhost.h"
#include <pthread.h>
#include <stdio.h>
#include <time.h>

#define WINDOW_US 1000000ull

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t pending_in;            // the oldest touch not yet answered (µs); valid while pending_n > 0
static unsigned pending_n;             // touches read since the last frame (the next frame answers them all)
static uint64_t window_start;          // the current second's start (µs), 0 = none yet
static unsigned window_noframe;        // touches given up in the current second
static uint64_t total_pairs, total_noframe, last_dt;

uint64_t xh_touch_stamp_now(void)
{
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000000ull + (uint64_t)t.tv_nsec / 1000u;
}

// With the lock held. A touch that has waited a second with no frame is given up.
static void expire(uint64_t now)
{
  if (pending_n && now >= pending_in && now - pending_in >= WINDOW_US) {
    window_noframe += pending_n;
    total_noframe += pending_n;
    pending_n = 0;
  }
}

// With the lock held. The second's count goes out when the second is over.
static void close_window(uint64_t now)
{
  if (!window_start) { window_start = now; return; }
  if (now < window_start || now - window_start < WINDOW_US) return;
  if (window_noframe) LOGI("touch-lat: %u touch%s in 1 s with no guest frame", window_noframe, window_noframe == 1 ? "" : "es");
  window_noframe = 0;
  window_start = now;
}

void xh_touch_stamp_touch(uint64_t now_us)
{
  pthread_mutex_lock(&lock);
  expire(now_us);
  close_window(now_us);
  if (!pending_n) pending_in = now_us;
  pending_n++;
  pthread_mutex_unlock(&lock);
}

void xh_touch_stamp_frame(uint64_t now_us)
{
  pthread_mutex_lock(&lock);
  expire(now_us);
  close_window(now_us);
  if (pending_n && now_us >= pending_in) {
    uint64_t dt = now_us - pending_in;
    LOGI("touch-lat in=%llu frame=%llu dt=%llu", (unsigned long long)pending_in, (unsigned long long)now_us, (unsigned long long)dt);
    total_pairs++;
    last_dt = dt;
    pending_n = 0;
  }
  pthread_mutex_unlock(&lock);
}

void xh_touch_stamp_tick(uint64_t now_us)
{
  pthread_mutex_lock(&lock);
  expire(now_us);
  close_window(now_us);
  pthread_mutex_unlock(&lock);
}

void xh_touch_stamp_stats(uint64_t *pairs, uint64_t *noframe, uint64_t *dt)
{
  pthread_mutex_lock(&lock);
  if (pairs) *pairs = total_pairs;
  if (noframe) *noframe = total_noframe;
  if (dt) *dt = last_dt;
  pthread_mutex_unlock(&lock);
}
