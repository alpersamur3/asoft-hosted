// SPDX-License-Identifier: MIT
// virtio_input.c on the build host, the real backlog and drain: the virtio transport is a stand-in that gives out as many event
// buffers as the test posts and records what is written into them (a push is where virtio.c raises the interrupt).
#include "xnuhost.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures, checks;
#define CHECK(cond) do { checks++; if (!(cond)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

typedef struct { uint16_t type, code; int32_t value; } rec;
struct xh_virtio { const xh_virtio_ops *ops; void *opaque; int locked; };

static unsigned posted, ngot, pushes;              // buffers the guest has posted; events written into them
static rec got[4096];
static rec buffer;

xh_virtio *xh_virtio_create(uint64_t base, unsigned spi, const xh_virtio_ops *ops, void *opaque, const char *name)
{
  (void)base; (void)spi; (void)name;
  xh_virtio *d = calloc(1, sizeof *d);
  d->ops = ops;
  d->opaque = opaque;
  return d;
}
void *xh_virtio_opaque(xh_virtio *d) { return d->opaque; }
void xh_virtio_lock(xh_virtio *d) { d->locked++; }
void xh_virtio_unlock(xh_virtio *d) { d->locked--; }
unsigned xh_virtio_pop(xh_virtio *d, unsigned qi, uint16_t *head, xh_viov *iov, unsigned max)
{
  (void)d; (void)qi; (void)max;
  if (!posted) return 0;
  posted--;
  *head = 0;
  iov[0] = (xh_viov){ .data = (uint8_t *)&buffer, .length = sizeof buffer, .writable = true };
  return 1;
}
void xh_virtio_push(xh_virtio *d, unsigned qi, uint16_t head, uint32_t written)
{
  (void)d; (void)qi; (void)head;
  pushes++;
  if (written == sizeof buffer && ngot < sizeof got / sizeof *got) got[ngot++] = buffer;
}

static void reset_record(unsigned buffers) { posted = buffers; ngot = pushes = 0; }
static bool is(unsigned i, uint16_t type, uint16_t code, int32_t value)
{
  return i < ngot && got[i].type == type && got[i].code == code && got[i].value == value;
}
static bool is_pose(unsigned at, const int32_t q[4])
{
  for (unsigned i = 0; i < 4; i++) if (!is(at + i, 1, (uint16_t)(0x2e0 + i), q[i])) return false;
  return true;
}
static bool is_pose6(unsigned at, const int32_t v[7])
{
  for (unsigned i = 0; i < 3; i++) if (!is(at + i, 1, (uint16_t)(0x2e4 + i), v[4 + i])) return false;
  return is_pose(at + 3, v);
}
static const rec frame[] = { { 3, 0x2f, 0 }, { 3, 0x39, 5 }, { 3, 0x35, 100 }, { 3, 0x36, 200 }, { 1, 0x14a, 1 }, { 4, 5, 99 }, { 0, 0, 0 } };
#define FRAME (sizeof frame / sizeof *frame)
static void send_frame(xh_virtio *d) { for (unsigned i = 0; i < FRAME; i++) xh_virtio_input_event(d, frame[i].type, frame[i].code, frame[i].value); }
static bool is_frame(unsigned at)
{
  for (unsigned i = 0; i < FRAME; i++) if (!is(at + i, frame[i].type, frame[i].code, frame[i].value)) return false;
  return true;
}

int main(void)
{
  xh_virtio *d = xh_virtio_input_create(0, 0);
  const int32_t a[4] = { 65536, 0, 0, 0 }, b[4] = { -46341, 1, 46341, INT32_MIN };

  // A pose alone: its four events in order, handed over at once, no EV_MSC and no SYN_REPORT.
  reset_record(64);
  CHECK(xh_virtio_input_pose(d, a));
  CHECK(ngot == 4 && pushes == 4 && is_pose(0, a) && !xh_virtio_input_backlog(d) && !d->locked);

  // Touch frames with poses in between: the frames are unchanged.
  reset_record(64);
  send_frame(d);
  CHECK(xh_virtio_input_pose(d, a));
  send_frame(d);
  CHECK(xh_virtio_input_pose(d, b));
  send_frame(d);
  CHECK(ngot == 3 * FRAME + 8 && is_frame(0) && is_pose(FRAME, a) && is_frame(FRAME + 4) && is_pose(2 * FRAME + 4, b) && is_frame(2 * FRAME + 8));

  // No buffers: the pose waits, and the guest's next post (kick) hands it over although no SYN_REPORT ends it.
  reset_record(0);
  CHECK(xh_virtio_input_pose(d, b));
  CHECK(!ngot && xh_virtio_input_backlog(d) == 4);
  posted = 2;
  d->ops->kick(d, 0);
  CHECK(ngot == 2 && xh_virtio_input_backlog(d) == 2);
  posted = 64;
  d->ops->kick(d, 0);
  CHECK(ngot == 4 && is_pose(0, b) && !xh_virtio_input_backlog(d));
  // Half a touch frame still waits for its end.
  reset_record(64);
  xh_virtio_input_event(d, 3, 0x2f, 0);
  d->ops->kick(d, 0);
  CHECK(!ngot);
  xh_virtio_input_event(d, 0, 0, 0);
  CHECK(ngot == 2);

  // Behind: with more than 64 events waiting a pose is dropped; touches are still queued.
  reset_record(0);
  for (unsigned i = 0; i < 63; i++) xh_virtio_input_event(d, 3, 0x35, (int32_t)i);
  xh_virtio_input_event(d, 0, 0, 0);
  CHECK(xh_virtio_input_backlog(d) == 64);
  CHECK(xh_virtio_input_pose(d, a) && xh_virtio_input_backlog(d) == 68);          // 64: not more than 64 yet
  CHECK(!xh_virtio_input_pose(d, b) && xh_virtio_input_backlog(d) == 68);
  send_frame(d);
  CHECK(xh_virtio_input_backlog(d) == 68 + FRAME && !ngot);
  posted = 4096;
  d->ops->kick(d, 0);
  CHECK(ngot == 68 + FRAME && is(0, 3, 0x35, 0) && is(63, 0, 0, 0) && is_pose(64, a) && is_frame(68));
  reset_record(0);
  for (unsigned i = 0; i < 64; i++) xh_virtio_input_event(d, 3, 0x35, (int32_t)i);
  xh_virtio_input_event(d, 0, 0, 0);
  CHECK(!xh_virtio_input_pose(d, a) && xh_virtio_input_backlog(d) == 65);          // 65: more than 64

  // Poses alone to a guest that takes nothing stop at 68 events.
  posted = 4096;
  d->ops->kick(d, 0);
  reset_record(0);
  unsigned taken = 0;
  for (unsigned i = 0; i < 1000; i++) taken += xh_virtio_input_pose(d, a);
  CHECK(taken == 17 && xh_virtio_input_backlog(d) == 68 && !d->locked);

  // With a position: seven events, the position first, at once and between touch frames and plain poses.
  const int32_t p[7] = { 65536, 1, -2, 3, 65536, -98304, INT32_MIN };
  posted = 4096;
  d->ops->kick(d, 0);
  reset_record(64);
  CHECK(xh_virtio_input_pose6(d, p) && ngot == 7 && pushes == 7 && is_pose6(0, p) && !xh_virtio_input_backlog(d) && !d->locked);
  reset_record(64);
  CHECK(xh_virtio_input_pose(d, a));
  send_frame(d);
  CHECK(xh_virtio_input_pose6(d, p));
  send_frame(d);
  CHECK(xh_virtio_input_pose(d, b));
  CHECK(ngot == 15 + 2 * FRAME && is_pose(0, a) && is_frame(4) && is_pose6(4 + FRAME, p) && is_frame(11 + FRAME) && is_pose(11 + 2 * FRAME, b));
  // No buffers: it waits whole, and the guest's posts hand it over in pieces, in order.
  reset_record(0);
  CHECK(xh_virtio_input_pose6(d, p) && !ngot && xh_virtio_input_backlog(d) == 7);
  posted = 5;
  d->ops->kick(d, 0);
  CHECK(ngot == 5 && xh_virtio_input_backlog(d) == 2);
  posted = 64;
  d->ops->kick(d, 0);
  CHECK(ngot == 7 && is_pose6(0, p) && !xh_virtio_input_backlog(d));
  // The same limit: nothing more once over 64 events wait (10 poses are 70), and none of a refused pose is queued.
  reset_record(0);
  taken = 0;
  for (unsigned i = 0; i < 1000; i++) taken += xh_virtio_input_pose6(d, p);
  CHECK(taken == 10 && xh_virtio_input_backlog(d) == 70 && !xh_virtio_input_pose(d, a) && xh_virtio_input_backlog(d) == 70 && !d->locked);
  posted = 4096;
  d->ops->kick(d, 0);
  CHECK(ngot == 70 && is_pose6(0, p) && is_pose6(63, p));

  free(d->opaque);
  free(d);
  printf("test_virtio_input: %d checks, %d failed\n", checks, failures);
  return failures != 0;
}
