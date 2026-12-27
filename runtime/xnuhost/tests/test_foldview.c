// SPDX-License-Identifier: MIT
// foldview.c over a real socket pair of its own: the handshake, buffers refused, frames of both panels, a buffer's way there and back,
// the redraw asked for, a client that leaves in the middle of a frame and one that takes another's place.
#define _GNU_SOURCE
#include "xnuhost.h"
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

void xh_thread_register(const char *name, bool vcpu) { (void)name; (void)vcpu; }
static bool power[2] = { true, true };
bool xh_fold_powered(unsigned panel) { return power[panel]; }

static int checks, failed;
#define CHECK(x) do { checks++; if (!(x)) { failed++; printf("test_foldview.c:%d: %s\n", __LINE__, #x); } } while (0)

struct msg { char magic[4]; uint32_t a, b, c, d; };
static _Atomic int redraws;
static void redraw(void *arg) { (void)arg; redraws++; }
static char dir[] = "/tmp/foldviewXXXXXX";

static int client(void)
{
  struct sockaddr_un addr = { .sun_family = AF_UNIX };
  snprintf(addr.sun_path, sizeof addr.sun_path, "%s/fold.sock", dir);
  int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  return connect(fd, (struct sockaddr *)&addr, sizeof addr) ? -1 : fd;
}
static int put(int fd, const char *magic, uint32_t a, uint32_t b, uint32_t c, uint32_t d, int pass)
{
  struct msg m = { { magic[0], magic[1], magic[2], magic[3] }, a, b, c, d };
  char control[CMSG_SPACE(sizeof(int))] = { 0 };
  struct iovec iov = { &m, sizeof m };
  struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1 };
  if (pass >= 0) {
    msg.msg_control = control; msg.msg_controllen = sizeof control;
    struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET; cm->cmsg_type = SCM_RIGHTS; cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &pass, sizeof pass);
  }
  return sendmsg(fd, &msg, MSG_NOSIGNAL) == (ssize_t)sizeof m;
}
static bool get(int fd, struct msg *m, int ms)
{
  struct pollfd p = { fd, POLLIN, 0 };
  return poll(&p, 1, ms) == 1 && recv(fd, m, sizeof *m, 0) == (ssize_t)sizeof *m;
}
static bool is(int fd, const char *magic, uint32_t a, struct msg *out)
{
  struct msg m = { 0 };
  bool ok = get(fd, &m, 2000) && !memcmp(m.magic, magic, 4) && m.a == a;
  if (!ok) printf("  wanted %s %x, got %.4s %x\n", magic, a, m.magic[0] ? m.magic : "none", m.a);
  if (out) *out = m;
  return ok;
}
static int mem(size_t n, uint8_t **map)
{
  int fd = (int)syscall(SYS_memfd_create, "b", 1u);
  if (ftruncate(fd, (off_t)n)) return -1;
  *map = mmap(NULL, n, PROT_READ, MAP_SHARED, fd, 0);
  return fd;
}
#define N 3
static uint8_t *maps[2][N];
static const unsigned W[2] = { 40, 60 }, H[2] = { 50, 80 };
static int give_all(int fd)
{
  int ok = 1;
  for (unsigned p = 0; p < 2; p++) for (unsigned i = 0; i < N; i++) {
    int m = mem((size_t)(W[p] * 4 + 16) * H[p], &maps[p][i]);
    ok &= put(fd, "XHVB", p << 8 | i, W[p], H[p], W[p] * 4 + 16, m);
    close(m);
  }
  return ok & put(fd, "XHVG", N, 0, 0, 0, -1);
}
static bool frame(unsigned p, uint8_t value)
{
  xh_display d;
  if (!xh_foldview_take(p, &d)) return false;
  CHECK(d.width == W[p] && d.height == H[p] && d.stride == W[p] * 4 + 16 && d.rgbx);
  memset(d.pixels, value, (size_t)d.stride * d.height);
  xh_foldview_give(p, &d, true);
  return true;
}

int main(void)
{
  CHECK(mkdtemp(dir));
  xh_display d;
  CHECK(!xh_foldview_wanted() && !xh_foldview_take(0, &d));
  CHECK(!xh_foldview_start("", 1, 1, 1, 1));
  CHECK(!xh_foldview_start(dir, W[0], H[0], W[1], H[1]));
  xh_foldview_on_redraw(redraw, NULL);
  struct msg m;
  int c = client();
  CHECK(is(c, "XHV1", W[0], &m) && m.b == H[0] && m.c == W[1] && m.d == H[1]);
  // no buffers: nothing is wanted; a wrong size and a missing one are refused
  put(c, "XHVW", 1, 0, 0, 0, -1);
  uint8_t *x; int f = mem(100, &x);
  put(c, "XHVB", 0, W[0], H[0], W[0] * 4, f);
  put(c, "XHVB", 0x500, W[0], H[0], W[0] * 4, f);
  put(c, "XHVB", 0, W[0], H[0], W[0] * 4, -1);
  close(f);
  put(c, "XHVG", 3, 0, 0, 0, -1);
  CHECK(is(c, "XHVA", 0, NULL));
  CHECK(!xh_foldview_wanted());
  CHECK(give_all(c));
  CHECK(is(c, "XHVA", N, NULL));
  CHECK(!xh_foldview_take(0, &d) && !redraws);
  power[0] = false;
  put(c, "XHVW", 1, 0, 0, 0, -1);
  CHECK(is(c, "XHVP", 0, &m) && m.b == 0);
  CHECK(is(c, "XHVP", 1, &m) && m.b == 1);
  usleep(50000);
  CHECK(xh_foldview_wanted() && redraws == 1);
  // both panels' frames, each in a buffer of its own
  CHECK(frame(0, 7) && is(c, "XHVS", 0x000, &m) && maps[0][0][5] == 7 && !m.c);
  const uint32_t first = m.b;
  CHECK(frame(1, 8) && is(c, "XHVS", 0x100, NULL) && maps[1][0][5] == 8);
  xh_foldview_power(0, true);
  CHECK(is(c, "XHVP", 0, &m) && m.b == 1);
  CHECK(frame(0, 9) && is(c, "XHVS", 0x001, NULL));
  CHECK(frame(0, 10) && is(c, "XHVS", 0x002, NULL));
  CHECK(!frame(0, 11));                                    // all three shown: missed, and the release asks for a redraw
  put(c, "XHVR", 0, first + 100, 0, 0, -1);                // another sequence: not this one
  usleep(50000);
  CHECK(redraws == 1 && !xh_foldview_take(0, &d));
  put(c, "XHVR", 0, first, 0, 0, -1);
  put(c, "XHVR", 0x909, first, 0, 0, -1);
  usleep(50000);
  CHECK(redraws == 2 && maps[0][0][5] == 7);
  CHECK(frame(0, 12) && is(c, "XHVS", 0x000, NULL) && maps[0][0][5] == 12);
  // a black one says so
  CHECK(frame(1, 0) && is(c, "XHVS", 0x101, &m) && m.c == 1);
  // a frame given back unwritten shows nothing
  CHECK(xh_foldview_take(1, &d));
  xh_foldview_give(1, &d, false);
  put(c, "XHVW", 0, 0, 0, 0, -1);
  usleep(50000);
  CHECK(!xh_foldview_wanted() && !xh_foldview_take(1, &d) && !get(c, &m, 50));
  // wanted again, and the client goes while a frame is being written: its memory stays until the frame is given back
  put(c, "XHVW", 1, 0, 0, 0, -1);
  CHECK(is(c, "XHVP", 0, NULL) && is(c, "XHVP", 1, NULL));
  CHECK(xh_foldview_take(1, &d));
  close(c);
  usleep(50000);
  memset(d.pixels, 1, (size_t)d.stride * d.height);
  xh_foldview_give(1, &d, true);
  usleep(50000);
  CHECK(!xh_foldview_wanted());
  // a newer client takes the place of one that has buffers
  c = client();
  CHECK(is(c, "XHV1", W[0], NULL) && give_all(c) && is(c, "XHVA", N, NULL));
  int c2 = client();
  CHECK(is(c2, "XHV1", W[0], NULL));
  CHECK(!get(c, &m, 2000));                                // closed
  CHECK(give_all(c2) && is(c2, "XHVA", N, NULL));
  power[0] = true;
  put(c2, "XHVW", 1, 0, 0, 0, -1);
  CHECK(is(c2, "XHVP", 0, NULL) && is(c2, "XHVP", 1, NULL) && frame(1, 3) && is(c2, "XHVS", 0x100, NULL) && maps[1][0][9] == 3);
  char path[300]; snprintf(path, sizeof path, "%s/fold.sock", dir); unlink(path); rmdir(dir);
  printf("test_foldview: %d checks, %d failed\n", checks, failed);
  fflush(stdout);
  _exit(failed != 0);
}
