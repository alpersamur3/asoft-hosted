// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include "xhd.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static long long now_ms(void)
{
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

int xhd_check_hello(const struct xhd_message *m, size_t length, off_t memfd_size)
{
  if (length != sizeof *m || memcmp(m->magic, "XHD1", 4)) return -EPROTO;
  uint32_t width = m->a, height = m->b, stride = m->c, format = m->d;
  if (!width || !height || width > XHD_MAX_SIDE || height > XHD_MAX_SIDE) return -EINVAL;
  if (format != XHD_FORMAT_BGRX) return -EINVAL;
  if (stride < width * 4 || stride > XHD_MAX_SIDE * 8 || stride % 4) return -EINVAL;
  if (memfd_size < 0 || (uint64_t)stride * height > (uint64_t)memfd_size) return -EINVAL;
  return 0;
}

int xhd_connect(const char *path, int wait_ms, const volatile int *stop)
{
  struct sockaddr_un addr = { .sun_family = AF_UNIX };
  if (strlen(path) >= sizeof addr.sun_path) return -ENAMETOOLONG;
  strcpy(addr.sun_path, path);
  long long end = now_ms() + (wait_ms > 0 ? wait_ms : 0);
  int error = ENOENT;
  for (;;) {
    struct stat st;
    if (lstat(path, &st)) error = errno;
    else if (!S_ISSOCK(st.st_mode)) return -ENOTSOCK;       // a link or a file put there: not ours to follow
    else {
      int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
      if (fd < 0) return -errno;
      if (!connect(fd, (struct sockaddr *)&addr, sizeof addr)) return fd;
      error = errno;
      close(fd);
      if (error != ECONNREFUSED && error != ENOENT && error != EAGAIN && error != EINTR) return -error;
    }
    if ((stop && *stop) || now_ms() >= end) return -error;
    struct timespec nap = { 0, 100 * 1000000 };
    nanosleep(&nap, NULL);
  }
}

int xhd_send_panel(int fd, uint32_t width, uint32_t height, uint32_t hz)
{
  struct xhd_message m = { { 'X', 'H', 'D', 'P' }, width, height, hz, 0 };
  return send(fd, &m, sizeof m, MSG_NOSIGNAL) < 0 ? -errno : 0;
}

int xhd_send_monitor(int fd, uint32_t width, uint32_t height, uint32_t hz)
{
  struct xhd_message m = { { 'X', 'H', 'D', 'E' }, width, height, hz, 0 };
  return send(fd, &m, sizeof m, MSG_NOSIGNAL) < 0 ? -errno : 0;
}

int xhd_send_no_monitor(int fd)
{
  struct xhd_message m = { { 'X', 'H', 'D', 'U' }, 0, 0, 0, 0 };
  return send(fd, &m, sizeof m, MSG_NOSIGNAL) < 0 ? -errno : 0;
}

int xhd_recv_hello(int fd, struct xhd_frame *frame, int timeout_ms)
{
  memset(frame, 0, sizeof *frame);
  frame->memfd = -1;
  struct pollfd p = { fd, POLLIN, 0 };
  int ready;
  do ready = poll(&p, 1, timeout_ms); while (ready < 0 && errno == EINTR);
  if (ready < 0) return -errno;
  if (!ready) return -ETIMEDOUT;
  struct xhd_message hello;
  char control[CMSG_SPACE(sizeof(int) * 4)];
  struct iovec iov = { &hello, sizeof hello };
  struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof control };
  ssize_t n;
  do n = recvmsg(fd, &msg, MSG_CMSG_CLOEXEC); while (n < 0 && errno == EINTR);
  if (n < 0) return -errno;
  // Every descriptor that came is ours to close; the first is the frame.
  int memfd = -1;
  for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
    if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS) continue;
    size_t count = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
    for (size_t i = 0; i < count; i++) {
      int got;
      memcpy(&got, CMSG_DATA(cm) + i * sizeof(int), sizeof(int));
      if (memfd < 0) memfd = got; else close(got);
    }
  }
  if (n == 0) { if (memfd >= 0) close(memfd); return -ECONNRESET; }
  if (memfd < 0 || (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC))) { if (memfd >= 0) close(memfd); return -EPROTO; }
  struct stat st;
  int bad = fstat(memfd, &st) ? -errno : !S_ISREG(st.st_mode) ? -EINVAL : xhd_check_hello(&hello, (size_t)n, st.st_size);
  if (bad) { close(memfd); return bad; }
  size_t bytes = (size_t)hello.c * hello.b;
  void *map = mmap(NULL, bytes, PROT_READ, MAP_SHARED, memfd, 0);
  if (map == MAP_FAILED) { int e = errno; close(memfd); return -e; }
  frame->width = hello.a; frame->height = hello.b; frame->stride = hello.c; frame->format = hello.d;
  frame->memfd = memfd; frame->pixels = map; frame->bytes = bytes;
  return 0;
}

void xhd_frame_close(struct xhd_frame *frame)
{
  if (frame->pixels) munmap((void *)frame->pixels, frame->bytes);
  if (frame->memfd >= 0) close(frame->memfd);
  frame->pixels = NULL;
  frame->memfd = -1;
}

int xhd_send_fd(int sock, const struct xhd_message *m, int fd)
{
  char control[CMSG_SPACE(sizeof(int))];
  struct iovec iov = { (void *)m, sizeof *m };
  struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1 };
  if (fd >= 0) {
    memset(control, 0, sizeof control);
    msg.msg_control = control;
    msg.msg_controllen = sizeof control;
    struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &fd, sizeof(int));
  }
  ssize_t n;
  do n = sendmsg(sock, &msg, MSG_NOSIGNAL); while (n < 0 && errno == EINTR);
  return n < 0 ? -errno : 0;
}

int xhd_wait_kind(int sock, const char magic[4], struct xhd_message *m, int timeout_ms)
{
  long long end = now_ms() + timeout_ms;
  for (;;) {
    long long left = end - now_ms();
    if (left <= 0) return -ETIMEDOUT;
    struct pollfd p = { sock, POLLIN, 0 };
    int ready = poll(&p, 1, (int)left);
    if (ready < 0 && errno == EINTR) continue;
    if (ready < 0) return -errno;
    if (!ready) return -ETIMEDOUT;
    ssize_t n = recv(sock, m, sizeof *m, 0);
    if (n < 0 && errno == EINTR) continue;
    if (n < 0) return -errno;
    if (n == 0) return -ECONNRESET;
    if (n == (ssize_t)sizeof *m && !memcmp(m->magic, magic, 4)) return 0;
  }
}

int xhd_take_turn(int sock, int timeout_ms)
{
  // xnuhost sends the turn straight after the hello, before its first flush; an xnuhost without rotate= sends a flush
  // first. So the next message decides: a turn is taken off the socket, anything else is left there (MSG_PEEK) for the
  // run loop. A value that is no Surface.ROTATION_* counts as none.
  struct pollfd p = { sock, POLLIN, 0 };
  int ready;
  do ready = poll(&p, 1, timeout_ms); while (ready < 0 && errno == EINTR);
  if (ready <= 0) return 0;
  struct xhd_message m;
  ssize_t n;
  do n = recv(sock, &m, sizeof m, MSG_PEEK | MSG_DONTWAIT); while (n < 0 && errno == EINTR);
  if (n != (ssize_t)sizeof m || memcmp(m.magic, "XHDO", 4)) return 0;
  do n = recv(sock, &m, sizeof m, MSG_DONTWAIT); while (n < 0 && errno == EINTR);
  return m.a >= 1 && m.a <= 3 ? (int)m.a : 0;
}

int xhd_rect_clip(struct xhd_rect *r, uint32_t width, uint32_t height)
{
  if (!r->w || !r->h || r->x >= width || r->y >= height) { r->x = r->y = r->w = r->h = 0; return 0; }
  if (r->w > width - r->x) r->w = width - r->x;
  if (r->h > height - r->y) r->h = height - r->y;
  return 1;
}

void xhd_rect_union(struct xhd_rect *into, const struct xhd_rect *r)
{
  if (!r->w || !r->h) return;
  if (!into->w || !into->h) { *into = *r; return; }
  uint32_t x0 = into->x < r->x ? into->x : r->x, y0 = into->y < r->y ? into->y : r->y;
  uint64_t ax = (uint64_t)into->x + into->w, bx = (uint64_t)r->x + r->w, ay = (uint64_t)into->y + into->h, by = (uint64_t)r->y + r->h;
  uint64_t x1 = ax > bx ? ax : bx, y1 = ay > by ? ay : by;
  into->x = x0; into->y = y0; into->w = (uint32_t)(x1 - x0); into->h = (uint32_t)(y1 - y0);
}

int xhd_drain(int fd, const struct xhd_frame *frame, struct xhd_rect *damage)
{
  // A bound on one round: a guest that floods flushes must not keep the frame from being posted.
  for (int i = 0; i < 4096; i++) {
    struct xhd_message m;
    ssize_t n = recv(fd, &m, sizeof m, MSG_DONTWAIT);
    if (n < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
      fprintf(stderr, "oneios-display: reading xnuhost's socket failed: %s\n", strerror(errno));
      return XHD_DRAIN_CLOSED;
    }
    if (n == 0) { fprintf(stderr, "oneios-display: xnuhost closed the socket\n"); return XHD_DRAIN_CLOSED; }
    if (n == sizeof m && !memcmp(m.magic, "XHDX", 4)) return XHD_DRAIN_LEAVE;   // a newer helper took over; queued before the close
    if (n != sizeof m || memcmp(m.magic, "XHDF", 4)) continue;      // not a flush: ignored
    struct xhd_rect r = { m.a, m.b, m.c, m.d };
    if (xhd_rect_clip(&r, frame->width, frame->height)) xhd_rect_union(damage, &r);
  }
  return 0;
}

void xhd_fit(uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh, struct xhd_fit *fit)
{
  memset(fit, 0, sizeof *fit);
  if (!sw || !sh || !dw || !dh) return;
  uint64_t w, h;
  if ((uint64_t)sw * dh <= (uint64_t)sh * dw) {        // the source is the narrower: full height, bars left and right
    h = dh;
    w = ((uint64_t)sw * dh + sh / 2) / sh;
  } else {                                             // full width, bars above and below
    w = dw;
    h = ((uint64_t)sh * dw + sw / 2) / sw;
  }
  if (w < 1) w = 1;
  if (h < 1) h = 1;
  if (w > dw) w = dw;
  if (h > dh) h = dh;
  fit->w = (uint32_t)w; fit->h = (uint32_t)h;
  fit->x = (dw - fit->w) / 2; fit->y = (dh - fit->h) / 2;
}

void xhd_copy(uint8_t *dst, size_t dst_stride, const uint8_t *src, size_t src_stride, struct xhd_rect r, int swap)
{
  for (uint32_t row = r.y; row < r.y + r.h; row++) {
    const uint8_t *s = src + (size_t)row * src_stride + (size_t)r.x * 4;
    uint8_t *d = dst + (size_t)row * dst_stride + (size_t)r.x * 4;
    if (!swap) { memcpy(d, s, (size_t)r.w * 4); continue; }
    for (uint32_t i = 0; i < r.w; i++, s += 4, d += 4) { d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = 0xff; }
  }
}

int xhd_listen(const char *path)
{
  struct sockaddr_un addr = { .sun_family = AF_UNIX };
  if (strlen(path) >= sizeof addr.sun_path) return -ENAMETOOLONG;
  strcpy(addr.sun_path, path);
  unlink(path);
  int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  if (fd < 0) return -errno;
  if (bind(fd, (struct sockaddr *)&addr, sizeof addr) || listen(fd, 2)) { int e = errno; close(fd); return -e; }
  return fd;
}

int xhd_send_hello(int fd, uint32_t width, uint32_t height, uint32_t stride, int memfd)
{
  struct xhd_message hello = { { 'X', 'H', 'D', '1' }, width, height, stride, XHD_FORMAT_BGRX };
  char control[CMSG_SPACE(sizeof(int))];
  struct iovec iov = { &hello, sizeof hello };
  struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof control };
  memset(control, 0, sizeof control);
  struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
  cm->cmsg_level = SOL_SOCKET;
  cm->cmsg_type = SCM_RIGHTS;
  cm->cmsg_len = CMSG_LEN(sizeof(int));
  memcpy(CMSG_DATA(cm), &memfd, sizeof(int));
  return sendmsg(fd, &msg, MSG_NOSIGNAL) < 0 ? -errno : 0;
}

int xhd_send_flush(int fd, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
  struct xhd_message m = { { 'X', 'H', 'D', 'F' }, x, y, w, h };
  return send(fd, &m, sizeof m, MSG_NOSIGNAL) < 0 ? -errno : 0;
}

int xhd_memfd(const char *name, size_t bytes)
{
  int fd = (int)syscall(SYS_memfd_create, name, 1u /* MFD_CLOEXEC */);
  if (fd < 0) return -errno;
  if (ftruncate(fd, (off_t)bytes)) { int e = errno; close(fd); return -e; }
  return fd;
}
