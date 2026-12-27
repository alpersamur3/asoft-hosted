// SPDX-License-Identifier: MIT
// Host test of oneios_camera_feed.c against a camera of this file's: opened with a stream's start and closed when its stop
// returns, one camera for two streams, black pictures while there is none, no picture after a stop.
#include "OneiOSCamera.h"
#include "oneios_camera_feed.h"
#include "oneios_camera_reader.h"
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static int failures, checks;
#define CHECK(cond) do { checks++; if (!(cond)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static void nap(int ms) { struct timespec t = { ms / 1000, ms % 1000 * 1000000L }; nanosleep(&t, NULL); }
void oneios_camera_say(const char *fmt, ...) { (void)fmt; }

// ---- the kernel's camera, as far as the feed sees it ----
static atomic_int opens, open_now, started_now, cancelled, status, selected;    // status: what a read says (0: a frame each 5 ms)
static atomic_ullong sequence;
int oneios_camera_reader_open(oneios_camera_reader *r, const char *path)
{
  (void)path;
  memset(r, 0, sizeof *r);
  if (atomic_fetch_add(&open_now, 1) > 0) { atomic_fetch_sub(&open_now, 1); return -EBUSY; }
  atomic_fetch_add(&opens, 1);
  atomic_store(&cancelled, 0);
  return 0;
}
void oneios_camera_reader_close(oneios_camera_reader *r) { (void)r; atomic_store(&started_now, 0); atomic_fetch_sub(&open_now, 1); }
void oneios_camera_reader_cancel(const oneios_camera_reader *r) { (void)r; atomic_store(&cancelled, 1); atomic_store(&started_now, 0); }
int oneios_camera_reader_select(oneios_camera_reader *r, uint32_t sensor, uint32_t w, uint32_t h, uint32_t fps)
{
  (void)r; (void)w; (void)h; (void)fps;
  atomic_store(&selected, (int)sensor);
  return 0;
}
int oneios_camera_reader_next(oneios_camera_reader *r, struct oneios_camera_frame *h, const uint8_t **picture)
{
  static const uint8_t some[24];
  (void)r;
  if (atomic_load(&cancelled)) return -ECANCELED;
  atomic_store(&started_now, 1);
  for (int waited = 0; atomic_load(&status) == -EAGAIN; waited++) {     // the kernel's wait: 1 s, ended by a cancel
    if (atomic_load(&cancelled)) return -ECANCELED;
    if (waited >= 200) return -EAGAIN;
    nap(5);
  }
  int e = atomic_load(&status);
  if (e) { atomic_store(&started_now, 0); return e; }
  nap(5);
  if (atomic_load(&cancelled)) return -ECANCELED;
  memset(h, 0, sizeof *h);
  h->width = h->height = h->stride = 4;
  h->sequence = atomic_fetch_add(&sequence, 1) + 1;
  h->time = 1000;                                 // the same each time: the feed makes them rise
  *picture = some;
  return 0;
}

struct stream { atomic_int real, black; atomic_bool stopped, late, inside, twice, back; uint64_t time; int stop_self; };
static void give(void *stream, const struct oneios_camera_frame *h, const uint8_t *picture, bool black)
{
  struct stream *s = stream;
  if (atomic_exchange(&s->inside, true)) atomic_store(&s->twice, true);
  if (atomic_load(&s->stopped)) atomic_store(&s->late, true);
  if (h->time <= s->time) atomic_store(&s->back, true);
  s->time = h->time;
  if (black && (h->width != 16 || picture[0] != 0 || picture[256] != 128)) atomic_store(&s->back, true);
  atomic_fetch_add(black ? &s->black : &s->real, 1);
  nap(1);
  atomic_store(&s->inside, false);
  if (s->stop_self) { oneios_feed_stop(s); atomic_store(&s->stopped, true); }
}
#define FINE(s) (!atomic_load(&(s).late) && !atomic_load(&(s).twice) && !atomic_load(&(s).back))
static void stop(struct stream *s) { oneios_feed_stop(s); atomic_store(&s->stopped, true); }

int main(void)
{
  // Nothing runs, nothing is open. A start opens the camera, the stop closes it before it returns.
  static struct stream a, b, c, d, e, f, g;
  CHECK(atomic_load(&opens) == 0);
  CHECK(oneios_feed_start(&a, ONEIOS_CAMERA_FRONT, 1440, 1080, give));
  nap(150);
  CHECK(atomic_load(&a.real) > 5 && atomic_load(&a.black) == 0 && atomic_load(&selected) == ONEIOS_CAMERA_FRONT && atomic_load(&opens) == 1);
  // A second stream of the same camera shares it, and the camera stays while one of them runs.
  CHECK(oneios_feed_start(&b, ONEIOS_CAMERA_FRONT, 1440, 1080, give));
  nap(100);
  CHECK(atomic_load(&b.real) > 3 && atomic_load(&opens) == 1);
  stop(&a);
  int had = atomic_load(&b.real);
  nap(100);
  CHECK(atomic_load(&b.real) > had && atomic_load(&open_now) == 1);
  // The other camera: the newer start has it, the front stream goes black.
  CHECK(oneios_feed_start(&c, ONEIOS_CAMERA_WIDE, 1920, 1080, give));
  nap(250);
  CHECK(atomic_load(&selected) == ONEIOS_CAMERA_WIDE && atomic_load(&c.real) > 3 && atomic_load(&b.black) > 1 && atomic_load(&open_now) == 1);
  stop(&c);
  had = atomic_load(&b.real);
  nap(150);
  CHECK(atomic_load(&selected) == ONEIOS_CAMERA_FRONT && atomic_load(&b.real) > had);
  stop(&b);
  CHECK(atomic_load(&open_now) == 0 && atomic_load(&started_now) == 0);

  // Refused (no permission), taken, gone: black pictures, asked for again, and frames once it works.
  atomic_store(&status, -EPERM);
  CHECK(oneios_feed_start(&d, ONEIOS_CAMERA_FRONT, 1440, 1080, give));
  nap(400);
  CHECK(atomic_load(&d.real) == 0 && atomic_load(&d.black) > 3);
  atomic_store(&status, 0);
  nap(200);
  CHECK(atomic_load(&d.real) > 3);
  // Quiet (the app is behind another one): black pictures; a stop does not wait for the kernel's second.
  atomic_store(&status, -EAGAIN);
  had = atomic_load(&d.black);
  nap(300);
  CHECK(atomic_load(&d.black) > had + 2);
  struct timespec t0, t1;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  stop(&d);
  clock_gettime(CLOCK_MONOTONIC, &t1);
  CHECK((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000 < 200 && atomic_load(&open_now) == 0);
  atomic_store(&status, 0);

  // A stop from inside the picture's handler, then a start at once: no hang, no picture of the old one.
  e.stop_self = 1;
  CHECK(oneios_feed_start(&e, ONEIOS_CAMERA_FRONT, 1440, 1080, give));
  nap(100);
  CHECK(atomic_load(&e.real) == 1);
  CHECK(oneios_feed_start(&f, ONEIOS_CAMERA_FRONT, 1440, 1080, give));
  nap(300);
  CHECK(atomic_load(&f.real) > 3);
  stop(&f);
  for (int i = 0; i < 400; i++) {             // a stop at once: before the threads the start made have run
    static struct stream q;
    atomic_store(&q.stopped, false);
    q.time = 0;
    if (!oneios_feed_start(&q, ONEIOS_CAMERA_FRONT, 1440, 1080, give)) { CHECK(!"start"); break; }
    stop(&q);
  }
  CHECK(atomic_load(&open_now) == 0);
  for (int i = 0; i < 40; i++) {              // starts and stops in a row
    atomic_store(&g.stopped, false);
    g.time = 0;                               // this file's camera has one time for all
    CHECK(oneios_feed_start(&g, i & 1 ? ONEIOS_CAMERA_WIDE : ONEIOS_CAMERA_FRONT, 1440, 1080, give));
    nap(i % 7);
    stop(&g);
    CHECK(atomic_load(&open_now) == 0);
  }
  nap(50);
  CHECK(FINE(a) && FINE(b) && FINE(c) && FINE(d) && FINE(e) && FINE(f) && FINE(g));
  printf("camera feed: %d checks, %d failures\n", checks, failures);
  return failures != 0;
}
