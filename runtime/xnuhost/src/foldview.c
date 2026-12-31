// SPDX-License-Identifier: MIT
// Both panels of a foldable at once (<session>/fold.sock), for the app's picture of the Duo while its hinge moves.
//
// display.sock carries the lit panel only, and its helper connects again when the other one is lit: right at rest, a hole in the
// middle of a fold. iOS has both panels on between about 4 degrees and flat, so while the app asks for them every flush of either
// panel is also copied into a buffer of the app's here. Nobody asking costs one load a flush, and a guest that is no foldable has none of it.
//
// One SOCK_SEQPACKET client, the newest; messages of display.sock's shape { char magic[4]; u32 a, b, c, d }:
//   out  { "XHV1", cover width, cover height, inner width, inner height }   straight after the connect
//   in   { "XHVB", panel << 8 | index, width, height, stride } + the dma-buf  a buffer: R,G,B,X bytes, the panel's whole size
//   in   { "XHVG", buffers a panel, 0, 0, 0 }   that was all of them;  out { "XHVA", the count, or 0: refused, 0, 0, 0 }
//   in   { "XHVW", 1 or 0, 0, 0, 0 }            frames wanted or not; at 1 the newest picture of each panel that is on comes at once
//   out  { "XHVP", panel, 1 or 0, 0, 0 }        the panel's power as the guest switched it, at XHVW 1 and at every change while wanted
//   out  { "XHVS", panel << 8 | index, sequence, dark, 0 }   the buffer holds the panel's newest frame, cleaned for the GPU; dark 1: it
//                                               is black all over, as iOS's first frames of a panel it has just switched on are
//   in   { "XHVR", panel << 8 | index, sequence, 0, 0 }   it may be written again
#define _GNU_SOURCE
#include "xnuhost.h"
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#if defined(__linux__) && __has_include(<linux/dma-buf.h>)
#include <linux/dma-buf.h>
#endif

#define BUFFERS 4                        // a panel, at most
enum { FREE, WRITING, WRITTEN, SHOWN };  // SHOWN: named to the client, until its release

struct message { char magic[4]; uint32_t a, b, c, d; };
typedef struct { int dmabuf; uint8_t *map; size_t bytes; unsigned stride; int state; uint32_t seq; } buffer;

static struct {
  pthread_mutex_t lock;
  pthread_cond_t changed;                // a buffer was written or a write ended
  int listen, fd;                        // fd: the client's, -1 none; its reader closes it
  unsigned width[2], height[2], count;   // count 0: no buffers taken yet
  buffer b[2][BUFFERS];
  bool missed[2];                        // a frame found no free buffer: the next release has it drawn again
  uint32_t seq;
  uint64_t frames[2], none[2], cleans[2], clean_us[2], clean_max[2];
  void (*redraw)(void *);
  void *redraw_arg;
  char path[600];
} v = { .lock = PTHREAD_MUTEX_INITIALIZER, .changed = PTHREAD_COND_INITIALIZER, .listen = -1, .fd = -1 };
static _Atomic bool wanted;

static uint64_t now_us(void)
{
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

#if !defined(__aarch64__)
static void sync_buffer(int fd, bool end)
{
#ifdef DMA_BUF_IOCTL_SYNC
  struct dma_buf_sync s = { (end ? DMA_BUF_SYNC_END : DMA_BUF_SYNC_START) | DMA_BUF_SYNC_WRITE };
  while (ioctl(fd, DMA_BUF_IOCTL_SYNC, &s) && errno == EINTR) {}      // a memfd (the tests) has none
#else
  (void)fd; (void)end;
#endif
}
#endif

static void send_locked(int fd, const char *magic, uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
  struct message m = { { magic[0], magic[1], magic[2], magic[3] }, a, b, c, d };
  if (fd >= 0 && send(fd, &m, sizeof m, MSG_NOSIGNAL | MSG_DONTWAIT) < 0 && errno != EAGAIN && errno != EPIPE && errno != ECONNRESET)
    LOGI("fold view: %.4s was not sent: %s", magic, strerror(errno));
}

bool xh_foldview_wanted(void) { return wanted; }

bool xh_foldview_take(unsigned panel, xh_display *out)
{
  if (!wanted || panel > 1) return false;
  pthread_mutex_lock(&v.lock);
  buffer *b = NULL;
  unsigned i = 0;
  // A frame written but not named yet is older than this one: it is written over rather than waited for.
  for (unsigned k = 0; wanted && k < v.count; k++) if (v.b[panel][k].state == FREE) { b = &v.b[panel][k]; i = k; break; }
  for (unsigned k = 0; wanted && !b && k < v.count; k++) if (v.b[panel][k].state == WRITTEN) { b = &v.b[panel][k]; i = k; break; }
  if (b) {
    b->state = WRITING;
    v.missed[panel] = false;
    *out = (xh_display){ .width = v.width[panel], .height = v.height[panel], .stride = b->stride, .pixels = b->map, .slot = i + 1, .rgbx = true };
  } else if (wanted && v.count) {
    v.missed[panel] = true;
    v.none[panel]++;
  }
  pthread_mutex_unlock(&v.lock);
#if !defined(__aarch64__)
  if (b) sync_buffer(b->dmabuf, false);  // its map and descriptor stay while it is WRITING
#endif
  return b != NULL;
}

void xh_foldview_give(unsigned panel, const xh_display *taken, bool written)
{
  if (panel > 1 || !taken->slot || taken->slot > BUFFERS) return;
  pthread_mutex_lock(&v.lock);
  buffer *b = &v.b[panel][taken->slot - 1];
  b->state = written ? WRITTEN : FREE;
  if (written) b->seq = ++v.seq;
  pthread_cond_broadcast(&v.changed);
  pthread_mutex_unlock(&v.lock);
}

// Black all over, by 32 x 32 of its pixels (R,G,B,X).
static bool dark(const buffer *b, unsigned width, unsigned height)
{
  for (unsigned y = 0; y < 32; y++) {
    const uint8_t *row = b->map + (size_t)((2 * y + 1) * height / 64) * b->stride;
    for (unsigned x = 0; x < 32; x++) {
      const uint8_t *p = row + (size_t)((2 * x + 1) * width / 64) * 4;
      if (p[0] > 6 || p[1] > 6 || p[2] > 6) return false;
    }
  }
  return true;
}

// The CPU's caches to memory, for the GPU. From here (DC CVAC), once: the kernel's own clean (DMA_BUF_IOCTL_SYNC) cost 13 ms a frame and up
// to 136 on the S25 (2026-12-31, a scheduler trace), where one pass over such a buffer is 3-4 ms, and the fold stood still for it. The
// probable reason: it cleans the buffer once for every import of it that is open, and the app imports it anew for each frame.
static void clean(const buffer *b, size_t bytes)
{
#if defined(__aarch64__)
  uint64_t ctr;
  __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
  const uintptr_t line = (uintptr_t)4 << ((ctr >> 16) & 15), end = (uintptr_t)b->map + bytes;
  for (uintptr_t at = (uintptr_t)b->map & ~(line - 1); at < end; at += line) __asm__ volatile("dc cvac, %0" : : "r"(at) : "memory");
  __asm__ volatile("dsb sy" : : : "memory");
#else
  (void)bytes;
  sync_buffer(b->dmabuf, true);
#endif
}

// Cleans one panel's written buffers and names them, oldest first: that stays off the GPU queue's thread, and neither panel waits for
// the other one's.
static void *cleaner(void *arg)
{
  const unsigned panel = (unsigned)(uintptr_t)arg;
  pthread_setname_np(pthread_self(), "xnuhost-fold");
  if (setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), -10)) {}
  xh_thread_register("xnuhost-fold", false);
  pthread_mutex_lock(&v.lock);
  for (;;) {
    buffer *b = NULL;
    unsigned index = 0;
    for (unsigned i = 0; i < v.count; i++)
      if (v.b[panel][i].state == WRITTEN && (!b || (int32_t)(v.b[panel][i].seq - b->seq) < 0)) { b = &v.b[panel][i]; index = i; }
    if (!b) { pthread_cond_wait(&v.changed, &v.lock); continue; }
    b->state = WRITING;                  // ours while it is cleaned
    const uint32_t seq = b->seq;
    pthread_mutex_unlock(&v.lock);
    const uint64_t from = now_us();
    const bool black = dark(b, v.width[panel], v.height[panel]);
    clean(b, (size_t)b->stride * v.height[panel]);
    const uint64_t took = now_us() - from;
    pthread_mutex_lock(&v.lock);
    v.clean_us[panel] += took;
    if (took > v.clean_max[panel]) v.clean_max[panel] = took;
    v.cleans[panel]++;
    if (v.fd >= 0 && wanted) { b->state = SHOWN; v.frames[panel]++; send_locked(v.fd, "XHVS", panel << 8 | index, seq, black, 0); }
    else b->state = FREE;
    pthread_cond_broadcast(&v.changed);
  }
  return NULL;
}

static void clear_locked(void)           // no frame may be being written: waits for it
{
  wanted = false;
  for (;;) {
    bool writing = false;
    for (unsigned p = 0; p < 2; p++) for (unsigned i = 0; i < BUFFERS; i++) writing |= v.b[p][i].state == WRITING;
    if (!writing) break;
    pthread_cond_wait(&v.changed, &v.lock);
  }
  for (unsigned p = 0; p < 2; p++)
    for (unsigned i = 0; i < BUFFERS; i++) {
      buffer *b = &v.b[p][i];
      if (b->map) { munmap(b->map, b->bytes); close(b->dmabuf); }
      *b = (buffer){ .dmabuf = -1 };
    }
  v.count = 0;
  v.missed[0] = v.missed[1] = false;
}

static bool take_buffer_locked(const struct message *m, int fd)
{
  const unsigned panel = m->a >> 8, i = m->a & 0xff;
  if (v.count || panel > 1 || i >= BUFFERS || fd < 0 || v.b[panel][i].map || m->b != v.width[panel] || m->c != v.height[panel] ||
      m->d < m->b * 4 || m->d % 4 || m->d > m->b * 4 + 65536) return false;
  const size_t bytes = (size_t)m->d * m->c;
  if (lseek(fd, 0, SEEK_END) < (off_t)bytes) return false;
  void *map = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (map == MAP_FAILED) return false;
  v.b[panel][i] = (buffer){ .dmabuf = fd, .map = map, .bytes = bytes, .stride = m->d };
  return true;
}

void xh_foldview_power(unsigned panel, bool on)
{
  if (!wanted || panel > 1) return;
  pthread_mutex_lock(&v.lock);
  if (wanted) send_locked(v.fd, "XHVP", panel, on, 0, 0);
  pthread_mutex_unlock(&v.lock);
}

static void one_message(int from, const struct message *m, int passed)
{
  bool redraw = false;
  pthread_mutex_lock(&v.lock);
  if (v.fd != from) {                    // a newer client has the place
  } else if (!memcmp(m->magic, "XHVB", 4)) {
    if (take_buffer_locked(m, passed)) passed = -1;
    else LOGI("fold view: buffer %x refused (%ux%u, stride %u)", m->a, m->b, m->c, m->d);
  } else if (!memcmp(m->magic, "XHVG", 4)) {
    bool ok = !v.count && m->a >= 2 && m->a <= BUFFERS;
    for (unsigned p = 0; ok && p < 2; p++) for (unsigned i = 0; i < m->a; i++) ok = ok && v.b[p][i].map;
    if (ok) v.count = m->a;
    send_locked(from, "XHVA", ok ? m->a : 0, 0, 0, 0);
    LOGI("fold view: %s", ok ? "the app's buffers for both panels are taken" : "the app's buffers are refused");
  } else if (!memcmp(m->magic, "XHVW", 4)) {
    const bool want = m->a && v.count;
    if (want && !wanted) {
      for (unsigned p = 0; p < 2; p++) send_locked(from, "XHVP", p, xh_fold_powered(p), 0, 0);
      redraw = true;
    } else if (!want && wanted) {
      LOGI("fold view: off; frames so far: cover %llu, inner %llu; without a free buffer %llu, %llu; cleaned in %llu, %llu us (most %llu, %llu)",
           (unsigned long long)v.frames[0], (unsigned long long)v.frames[1], (unsigned long long)v.none[0], (unsigned long long)v.none[1],
           (unsigned long long)(v.cleans[0] ? v.clean_us[0] / v.cleans[0] : 0), (unsigned long long)(v.cleans[1] ? v.clean_us[1] / v.cleans[1] : 0),
           (unsigned long long)v.clean_max[0], (unsigned long long)v.clean_max[1]);
    }
    wanted = want;
  } else if (!memcmp(m->magic, "XHVR", 4)) {
    const unsigned p = m->a >> 8, i = m->a & 0xff;
    if (p < 2 && i < v.count && v.b[p][i].state == SHOWN && v.b[p][i].seq == m->b) {
      v.b[p][i].state = FREE;
      if (v.missed[p]) { v.missed[p] = false; redraw = true; }
    }
  }
  void (*fn)(void *) = v.redraw;
  pthread_mutex_unlock(&v.lock);
  if (passed >= 0) close(passed);
  if (redraw && fn) fn(v.redraw_arg);
}

static void *reader(void *arg)
{
  const int fd = (int)(intptr_t)arg;
  for (;;) {
    struct message m;
    char control[CMSG_SPACE(sizeof(int) * 4)];
    struct iovec iov = { &m, sizeof m };
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof control };
    const ssize_t n = recvmsg(fd, &msg, MSG_CMSG_CLOEXEC);
    if (n < 0 && errno == EINTR) continue;
    int passed = -1;
    for (struct cmsghdr *cm = n >= 0 ? CMSG_FIRSTHDR(&msg) : NULL; cm; cm = CMSG_NXTHDR(&msg, cm)) {
      if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS) continue;
      for (size_t i = 0; i < (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int); i++) {
        int got;
        memcpy(&got, CMSG_DATA(cm) + i * sizeof(int), sizeof got);
        if (passed < 0) passed = got; else close(got);
      }
    }
    if (n <= 0) { if (passed >= 0) close(passed); break; }
    if (n == (ssize_t)sizeof m && !(msg.msg_flags & MSG_TRUNC)) one_message(fd, &m, passed);
    else if (passed >= 0) close(passed);
  }
  pthread_mutex_lock(&v.lock);
  if (v.fd == fd) { clear_locked(); v.fd = -1; }
  pthread_mutex_unlock(&v.lock);
  close(fd);
  return NULL;
}

static void *acceptor(void *arg)
{
  (void)arg;
  for (;;) {
    const int fd = accept4(v.listen, NULL, NULL, SOCK_CLOEXEC);
    if (fd < 0) { if (errno == EINTR || errno == ECONNABORTED) continue; return NULL; }
    pthread_mutex_lock(&v.lock);
    if (v.fd >= 0) { clear_locked(); shutdown(v.fd, SHUT_RDWR); }      // its reader closes it
    v.fd = fd;
    send_locked(fd, "XHV1", v.width[0], v.height[0], v.width[1], v.height[1]);
    pthread_mutex_unlock(&v.lock);
    pthread_t thread;
    if (pthread_create(&thread, NULL, reader, (void *)(intptr_t)fd)) {
      pthread_mutex_lock(&v.lock);
      v.fd = -1;
      pthread_mutex_unlock(&v.lock);
      close(fd);
    } else pthread_detach(thread);
  }
}

void xh_foldview_on_redraw(void (*fn)(void *arg), void *arg)
{
  pthread_mutex_lock(&v.lock);
  v.redraw = fn;
  v.redraw_arg = arg;
  pthread_mutex_unlock(&v.lock);
}

int xh_foldview_start(const char *session, unsigned width, unsigned height, unsigned inner_width, unsigned inner_height)
{
  if (!session || !*session || v.listen >= 0) return 0;
  struct sockaddr_un addr = { .sun_family = AF_UNIX };
  if (snprintf(v.path, sizeof v.path, "%s/fold.sock", session) >= (int)sizeof addr.sun_path) { LOGE("fold view: the session path is too long for a socket"); return -1; }
  strcpy(addr.sun_path, v.path);
  unlink(v.path);
  v.width[0] = width; v.height[0] = height; v.width[1] = inner_width; v.height[1] = inner_height;
  for (unsigned p = 0; p < 2; p++) for (unsigned i = 0; i < BUFFERS; i++) v.b[p][i].dmabuf = -1;
  v.listen = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  pthread_t a, c, c2;
  if (v.listen < 0 || bind(v.listen, (struct sockaddr *)&addr, sizeof addr) || listen(v.listen, 2) ||
      pthread_create(&c, NULL, cleaner, (void *)0) || (pthread_detach(c), pthread_create(&c2, NULL, cleaner, (void *)1)) ||
      (pthread_detach(c2), pthread_create(&a, NULL, acceptor, NULL))) {
    LOGE("fold view: %s: %s; the app shows the lit panel alone", v.path, strerror(errno));
    if (v.listen >= 0) close(v.listen);
    v.listen = -1;
    return -1;
  }
  pthread_detach(a);
  LOGI("fold view: both panels on %s (cover %ux%u, inner %ux%u)", v.path, width, height, inner_width, inner_height);
  return 0;
}
