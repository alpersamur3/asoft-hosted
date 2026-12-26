// SPDX-License-Identifier: MIT
// Host builds only: patch 0013's check (drm_fence.c without virglrenderer's export table, the timeline's descriptor
// reused), for drm2kgsl-sys's test sys::tests::fence_timelines. Two contexts submit the same fence id (1) on their own
// sync-file timelines, as two guest processes do: each retires on its own timeline, when its own descriptor signals.
// The first timeline's descriptor is close-on-exec (KGSL's sync file is) and is taken as it is; the second's is not and
// is duplicated, its original closed. Returns 0, or the number of the first check that failed.
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

#include "virgl_context.h"
#include "drm_fence.h"

int oneios_fence_check(void);

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static unsigned retired; // bit ctx_id: that context's fence 1 on ring 1 retired
static unsigned others;  // any other retire (a wrong ring or id)

static void on_retire(struct virgl_context *ctx, uint32_t ring, uint64_t id)
{
  pthread_mutex_lock(&lock);
  if (ring == 1 && id == 1 && ctx->ctx_id < 32) retired |= 1u << ctx->ctx_id;
  else others++;
  pthread_cond_broadcast(&changed);
  pthread_mutex_unlock(&lock);
}

// Waits (on the condition, at most 2 s) until `want` is retired; the set retired then.
static unsigned wait_for(unsigned want)
{
  struct timespec until;
  clock_gettime(CLOCK_REALTIME, &until);
  until.tv_sec += 2;
  pthread_mutex_lock(&lock);
  while ((retired & want) != want && pthread_cond_timedwait(&changed, &lock, &until) == 0) {}
  unsigned now = retired;
  pthread_mutex_unlock(&lock);
  return now;
}

int oneios_fence_check(void)
{
  struct virgl_context first, second;
  memset(&first, 0, sizeof first);
  memset(&second, 0, sizeof second);
  first.ctx_id = 1;
  second.ctx_id = 2;
  struct drm_timeline a, b;
  memset(&a, 0, sizeof a);
  memset(&b, 0, sizeof b);
  int rc = 0;
  int a_sig = eventfd(0, EFD_CLOEXEC), b_sig = eventfd(0, EFD_CLOEXEC);
  if (a_sig < 0 || b_sig < 0) return 1;
  int a_wait = fcntl(a_sig, F_DUPFD_CLOEXEC, 0); // close-on-exec: reused
  int b_wait = dup(b_sig);                       // not: duplicated, this one closed
  if (a_wait < 0 || b_wait < 0) return 2;
  retired = others = 0;
  drm_timeline_init(&a, &first, "oneios-fence-a", 1, on_retire);
  drm_timeline_init(&b, &second, "oneios-fence-b", 1, on_retire);
  drm_timeline_set_last_fence_fd(&a, a_wait);
  drm_timeline_set_last_fence_fd(&b, b_wait);
  if (drm_timeline_submit_fence(&a, 0, 1) != 0) rc = rc ? rc : 3;
  if (drm_timeline_submit_fence(&b, 0, 1) != 0) rc = rc ? rc : 4; // the same id on another context: no collision
  if (fcntl(a_wait, F_GETFD) != FD_CLOEXEC) rc = rc ? rc : 5;        // still open: the fence holds it
  errno = 0;
  if (!(fcntl(b_wait, F_GETFD) == -1 && errno == EBADF)) rc = rc ? rc : 6; // closed after its duplicate
  if (eventfd_write(b_sig, 1) != 0) rc = rc ? rc : 7;
  if (wait_for(1u << 2) != 1u << 2) rc = rc ? rc : 8;                // only the second context's fence
  if (eventfd_write(a_sig, 1) != 0) rc = rc ? rc : 9;
  if (wait_for(1u << 1 | 1u << 2) != (1u << 1 | 1u << 2)) rc = rc ? rc : 10;
  if (others) rc = rc ? rc : 11;
  // Both fences have signaled, so the sync threads are back in their condition wait and fini returns.
  drm_timeline_fini(&a);
  drm_timeline_fini(&b);
  close(a_sig);
  close(b_sig);
  return rc;
}
