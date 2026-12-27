// SPDX-License-Identifier: MIT
// input_socket.c on the build host: the message parser with good and bad messages, then the real listener in a temporary
// folder with a client over SOCK_SEQPACKET. input.c's filter is the real one; the virtio-input device is a stand-in that
// records what it is given (the events and the axes), as the guest's queue would get them.
#define _GNU_SOURCE
#include "xnuhost.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static int failures, checks;
#define CHECK(cond) do { checks++; if (!(cond)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

// ---- what the rest of xnuhost provides: the device as a recorder ------------------------------------
struct xh_info g_info;
xh_timebase g_timebase = { 1, 1 };
uint64_t xh_counter(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }

typedef struct { uint16_t type, code; int32_t value; } rec;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static rec got[512];
static xh_virtio *got_dev[512];
static unsigned ngot;
static struct { int32_t min, max, res; bool set; } axis[0x40];

void xh_virtio_input_event(xh_virtio *dev, uint16_t type, uint16_t code, int32_t value)
{
  pthread_mutex_lock(&lock);
  if (ngot < sizeof got / sizeof *got) { got_dev[ngot] = dev; got[ngot++] = (rec){ type, code, value }; }
  pthread_mutex_unlock(&lock);
}
void xh_virtio_input_set_abs(xh_virtio *dev, unsigned a, int32_t min, int32_t max, int32_t res)
{
  (void)dev;
  if (a < 0x40) axis[a] = (typeof(axis[0])){ min, max, res, true };
}
unsigned xh_virtio_input_backlog(xh_virtio *dev) { (void)dev; return 0; }
static bool pose_refused;                           // the device says it is behind
static unsigned pose_calls;
bool xh_virtio_input_pose(xh_virtio *dev, const int32_t q[4])
{
  const bool taken = !__atomic_load_n(&pose_refused, __ATOMIC_ACQUIRE);
  if (taken) for (unsigned i = 0; i < 4; i++) xh_virtio_input_event(dev, 1, (uint16_t)(XH_POSE_CODE + i), q[i]);
  __atomic_add_fetch(&pose_calls, 1, __ATOMIC_RELEASE);
  return taken;
}

bool xh_virtio_input_pose6(xh_virtio *dev, const int32_t v[7])
{
  const bool taken = !__atomic_load_n(&pose_refused, __ATOMIC_ACQUIRE);
  if (taken) for (unsigned i = 0; i < 7; i++) xh_virtio_input_event(dev, 1, (uint16_t)(i < 3 ? XH_POSITION_CODE + i : XH_POSE_CODE + i - 3), v[(i + 4) % 7]);
  __atomic_add_fetch(&pose_calls, 1, __ATOMIC_RELEASE);
  return taken;
}

static unsigned count(void) { pthread_mutex_lock(&lock); unsigned n = ngot; pthread_mutex_unlock(&lock); return n; }
// Waits for `n` events in all (up to 3 s), then a moment more: nothing beyond them may arrive.
static bool wait_events(unsigned n)
{
  for (int i = 0; i < 300 && count() < n; i++) usleep(10000);
  usleep(80000);
  return count() == n;
}

// ---- messages -----------------------------------------------------------------------------------
static size_t message(uint8_t *out, const char *magic, uint32_t n, uint32_t extra_bytes, const rec *r)
{
  memcpy(out, magic, 4);
  memcpy(out + 4, &n, 4);                           // the host is little-endian, as the wire is
  memset(out + 8, 0, 4);
  for (uint32_t i = 0; i < n && r; i++) memcpy(out + 12 + 8 * i, &r[i], 8);
  if (!r) memset(out + 12, 0, 8 * n);
  return 12 + 8 * (size_t)n + extra_bytes;
}

static void test_parse(void)
{
  uint8_t m[1200];
  xh_input_ev ev[65];
  const rec frame[] = { { 3, 0x2f, 0 }, { 3, 0x39, 7 }, { 3, 0x35, 640 }, { 3, 0x36, 900 }, { 1, 0x14a, 1 } };
  const rec ended[] = { { 3, 0x39, -1 }, { 1, 0x14a, 0 }, { 0, 0, 0 } };
  size_t len = message(m, "XHI1", 5, 0, frame);
  CHECK(xh_input_socket_parse(m, len, ev, 65, 1234) == 6);                         // no SYN: one is appended
  CHECK(ev[0].time_ns == 1234 && ev[0].type == 3 && ev[0].code == 0x2f && ev[1].value == 7 && ev[3].value == 900 && ev[4].type == 1 &&
        ev[5].type == 0 && ev[5].code == 0 && ev[5].value == 0 && ev[5].time_ns == 1234);
  len = message(m, "XHI1", 3, 0, ended);
  CHECK(xh_input_socket_parse(m, len, ev, 65, 5) == 3 && ev[0].value == -1 && ev[2].type == 0);   // with SYN: kept, none added
  const rec syn_drop[] = { { 0, 3, 0 } };                                           // an SYN that is not SYN_REPORT is no end of frame
  len = message(m, "XHI1", 1, 0, syn_drop);
  CHECK(xh_input_socket_parse(m, len, ev, 65, 5) == 2 && ev[1].code == 0);
  const rec neg[] = { { 0xffff, 0xfffe, -2147483647 - 1 } };
  len = message(m, "XHI1", 1, 0, neg);
  CHECK(xh_input_socket_parse(m, len, ev, 65, 5) == 2 && ev[0].type == 0xffff && ev[0].code == 0xfffe && ev[0].value == INT32_MIN);
  rec many[64];
  for (unsigned i = 0; i < 64; i++) many[i] = (rec){ 3, 0x35, (int32_t)i };
  len = message(m, "XHI1", 64, 0, many);
  CHECK(xh_input_socket_parse(m, len, ev, 65, 5) == 65 && ev[63].value == 63 && ev[64].type == 0);   // 64 records, none a SYN: 65 events
  len = message(m, "XHI1", 64, 0, NULL);
  CHECK(xh_input_socket_parse(m, len, ev, 65, 5) == 64);                           // the last of 64 is a SYN: kept, none added
  len = message(m, "XHI2", 3, 0, ended);
  CHECK(xh_input_socket_parse(m, len, ev, 65, 5) == -1);                           // wrong magic
  len = message(m, "XHI1", 0, 0, NULL);
  CHECK(xh_input_socket_parse(m, len, ev, 65, 5) == -1);                           // count 0
  len = message(m, "XHI1", 65, 0, NULL);
  CHECK(xh_input_socket_parse(m, len, ev, 65, 5) == -1);                           // count 65
  len = message(m, "XHI1", 3, 0, ended);
  CHECK(xh_input_socket_parse(m, len - 1, ev, 65, 5) == -1);                       // short
  CHECK(xh_input_socket_parse(m, len - 8, ev, 65, 5) == -1);                       // a record short
  len = message(m, "XHI1", 3, 1, ended);
  CHECK(xh_input_socket_parse(m, len, ev, 65, 5) == -1);                           // long
  CHECK(xh_input_socket_parse(m, 11, ev, 65, 5) == -1 && xh_input_socket_parse(m, 0, ev, 65, 5) == -1 && xh_input_socket_parse(NULL, 20, ev, 65, 5) == -1);
  len = message(m, "XHI1", 3, 0, ended);
  CHECK(xh_input_socket_parse(m, len, ev, 3, 5) == -1);                            // an `out` too small for the frame and its SYN
}

// ---- the listener -------------------------------------------------------------------------------
static int connect_client(const char *path)
{
  int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  struct sockaddr_un a = { .sun_family = AF_UNIX };
  strcpy(a.sun_path, path);
  if (fd >= 0 && connect(fd, (struct sockaddr *)&a, sizeof a)) { close(fd); return -1; }
  return fd;
}
static bool send_frame(int fd, uint32_t n, const rec *r)
{
  uint8_t m[600];
  size_t len = message(m, "XHI1", n, 0, r);
  return send(fd, m, len, 0) == (ssize_t)len;
}
static bool rec_is(unsigned i, uint16_t type, uint16_t code, int32_t value)
{
  pthread_mutex_lock(&lock);
  bool ok = i < ngot && got[i].type == type && got[i].code == code && got[i].value == value;
  pthread_mutex_unlock(&lock);
  return ok;
}

static void test_socket(const char *dir)
{
  char path[256];
  snprintf(path, sizeof path, "%s/input.sock", dir);
  xh_virtio *dev = (xh_virtio *)(uintptr_t)0x1000;                                 // never dereferenced: the stand-in ignores it
  CHECK(xh_input_socket_start(dev, dir, 1080, 2340) == 0);
  CHECK(axis[0x2f].set && axis[0x2f].min == 0 && axis[0x2f].max == 9 && axis[0x39].set && axis[0x39].max == 65535 &&
        axis[0x35].set && axis[0x35].max == 1079 && axis[0x35].res == 10 && axis[0x36].set && axis[0x36].max == 2339 && axis[0x36].res == 10);
  struct stat st;
  CHECK(!stat(path, &st) && S_ISSOCK(st.st_mode) && (st.st_mode & 0777) == 0600);

  int c = connect_client(path);
  CHECK(c >= 0);
  // A finger down at (100, 200): the frame, then its scan time (EV_MSC / MSC_TIMESTAMP), then the end of the frame.
  const rec down[] = { { 3, 0x2f, 0 }, { 3, 0x39, 5 }, { 3, 0x35, 100 }, { 3, 0x36, 200 }, { 1, 0x14a, 1 }, { 0, 0, 0 } };
  CHECK(send_frame(c, 6, down));
  CHECK(wait_events(7));
  CHECK(rec_is(0, 3, 0x2f, 0) && rec_is(1, 3, 0x39, 5) && rec_is(2, 3, 0x35, 100) && rec_is(3, 3, 0x36, 200) && rec_is(4, 1, 0x14a, 1) &&
        got[5].type == 4 && got[5].code == 5 && rec_is(6, 0, 0, 0));
  // Bad messages are dropped whole (wrong magic, count 65, short, long); nothing of them reaches the device.
  uint8_t m[3000];
  size_t len = message(m, "NOPE", 1, 0, NULL);
  CHECK(send(c, m, len, 0) == (ssize_t)len);
  len = message(m, "XHI1", 65, 0, NULL);
  CHECK(send(c, m, len, 0) == (ssize_t)len);
  len = message(m, "XHI1", 2, 0, NULL);
  CHECK(send(c, m, len - 3, 0) == (ssize_t)(len - 3));
  len = message(m, "XHI1", 1, 2500, NULL);                                         // longer than the reader's buffer too
  CHECK(send(c, m, len, 0) == (ssize_t)len);
  CHECK(wait_events(7));
  // A frame without SYN gets one; a move.
  const rec move[] = { { 3, 0x35, 110 } };
  const unsigned before = count();
  CHECK(send_frame(c, 1, move));
  CHECK(wait_events(before + 3));
  CHECK(rec_is(before, 3, 0x35, 110) && got[before + 1].type == 4 && rec_is(before + 2, 0, 0, 0));
  // The lift.
  const rec up[] = { { 3, 0x39, -1 }, { 1, 0x14a, 0 }, { 0, 0, 0 } };
  CHECK(send_frame(c, 3, up));
  CHECK(wait_events(before + 3 + 4));
  CHECK(rec_is(before + 3, 3, 0x39, -1) && rec_is(before + 4, 1, 0x14a, 0));
  // A finger down in slot 1, then the client closes: the finger is lifted in a frame of its own, and the power key too.
  const rec two[] = { { 3, 0x2f, 1 }, { 3, 0x39, 6 }, { 3, 0x35, 300 }, { 3, 0x36, 400 }, { 1, 0x14a, 1 }, { 1, 116, 1 }, { 0, 0, 0 } };
  CHECK(send_frame(c, 7, two));
  unsigned at = before + 7 + 8;
  CHECK(wait_events(at));
  close(c);
  CHECK(wait_events(at + 6));
  CHECK(rec_is(at, 3, 0x2f, 1) && rec_is(at + 1, 3, 0x39, -1) && rec_is(at + 2, 1, 0x14a, 0) && rec_is(at + 3, 1, 116, 0) &&
        got[at + 4].type == 4 && rec_is(at + 5, 0, 0, 0) && count() == at + 6);
  // A client with nothing down that goes away sends nothing more.
  c = connect_client(path);
  CHECK(c >= 0 && send_frame(c, 3, up));
  const unsigned idle = at + 6 + 4;
  CHECK(wait_events(idle));
  close(c);
  CHECK(wait_events(idle));
  // A newer connection replaces the older one: the older one's finger is lifted.
  c = connect_client(path);
  CHECK(c >= 0 && send_frame(c, 6, down));
  CHECK(wait_events(idle + 7));
  int c2 = connect_client(path);
  CHECK(c2 >= 0);
  CHECK(wait_events(idle + 7 + 5));
  CHECK(rec_is(idle + 7, 3, 0x2f, 0) && rec_is(idle + 8, 3, 0x39, -1) && rec_is(idle + 9, 1, 0x14a, 0));
  CHECK(send_frame(c2, 3, up));                                                    // the new client works (nothing down: only the frame's end)
  CHECK(wait_events(idle + 7 + 5 + 4));
  close(c);
  // The stop is prompt, even with a client connected, and removes the socket.
  struct timespec a, b;
  clock_gettime(CLOCK_MONOTONIC, &a);
  xh_input_socket_stop();
  clock_gettime(CLOCK_MONOTONIC, &b);
  CHECK((b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000 < 500);
  CHECK(stat(path, &st) != 0);
  close(c2);
  // No session folder: the axes are set, nothing is listened on, and that is no error.
  memset(axis, 0, sizeof axis);
  CHECK(xh_input_socket_start(dev, "", 720, 1560) == 0 && axis[0x35].set && axis[0x35].max == 719 && axis[0x36].max == 1559);
  xh_input_socket_stop();
}

// A foldable: XHF1 in, XHD1 out, and the touches to the lit panel's touchscreen.
static void test_socket_fold(const char *dir)
{
  int32_t v = -1;
  struct { char magic[4]; uint32_t count; int32_t angle; uint32_t flags; } f = { { 'X', 'H', 'F', '1' }, 1, 9000, 0 };
  CHECK(xh_input_socket_parse_fold(&f, 16, &v) && v == 9000);
  f.angle = -5; CHECK(xh_input_socket_parse_fold(&f, 16, &v) && v == 0);
  f.angle = 20000; CHECK(xh_input_socket_parse_fold(&f, 16, &v) && v == 18000);
  CHECK(!xh_input_socket_parse_fold(&f, 15, &v) && !xh_input_socket_parse_fold(&f, 17, &v) && !xh_input_socket_parse_fold(NULL, 16, &v));
  f.count = 2; CHECK(!xh_input_socket_parse_fold(&f, 16, &v)); f.count = 1;
  f.flags = 1; CHECK(!xh_input_socket_parse_fold(&f, 16, &v)); f.flags = 0;
  f.magic[3] = '2'; CHECK(!xh_input_socket_parse_fold(&f, 16, &v)); f.magic[3] = '1';

  char path[256];
  snprintf(path, sizeof path, "%s/input.sock", dir);
  xh_virtio *cover = (xh_virtio *)(uintptr_t)0x1000, *in = (xh_virtio *)(uintptr_t)0x3000;
  xh_input_trackpad_switchable = false;
  xh_input_mouse = NULL;
  ngot = 0;
  xh_fold_start(0);
  xh_input_socket_inner(in, XH_INNER_WIDTH, XH_INNER_HEIGHT);
  CHECK(axis[0x35].max == 2006 && axis[0x36].max == 2852);
  xh_fold_hinge(in);
  CHECK(axis[0x28].set && axis[0x28].max == 18000 && count() == 2 && rec_is(0, 3, 0x28, 0) && rec_is(1, 0, 0, 0) && got_dev[0] == in);
  CHECK(xh_input_socket_start(cover, dir, 1398, 2034) == 0 && axis[0x35].max == 1397);
  int c = connect_client(path);
  struct { char magic[4]; uint32_t panel, width, height; } lit;
  CHECK(recv(c, &lit, sizeof lit, 0) == 16 && !memcmp(lit.magic, "XHD1", 4) && lit.panel == 0 && lit.width == 1398 && lit.height == 2034);
  const rec down[] = { { 3, 0x2f, 0 }, { 3, 0x39, 5 }, { 3, 0x35, 100 }, { 3, 0x36, 200 }, { 1, 0x14a, 1 }, { 0, 0, 0 } };
  const rec move[] = { { 3, 0x35, 120 }, { 1, 116, 1 }, { 0, 0, 0 } };
  const rec up[] = { { 3, 0x39, -1 }, { 1, 0x14a, 0 }, { 0, 0, 0 } };
  CHECK(send_frame(c, 6, down) && wait_events(2 + 7) && got_dev[2] == cover);
  xh_fold_drawn(0);
  xh_fold_drawn(1);
  CHECK(xh_fold_lit() == 0);
  // the hinge opens: the angle reaches the guest, the inner panel is lit, the finger is lifted on the cover
  f.angle = 12000;
  unsigned at = count();
  CHECK(send(c, &f, 16, 0) == 16 && recv(c, &lit, sizeof lit, 0) == 16 && lit.panel == 1 && lit.width == 2007 && lit.height == 2853);
  CHECK(wait_events(at + 2 + 5) && rec_is(at, 3, 0x28, 12000) && got_dev[at] == in && rec_is(at + 3, 3, 0x39, -1) && got_dev[at + 3] == cover);
  // that finger's further moves are nobody's; the power key is the first device's as ever
  at = count();
  CHECK(send_frame(c, 3, move) && wait_events(at + 3) && rec_is(at, 1, 116, 1) && got_dev[at] == cover);
  CHECK(send_frame(c, 3, up));
  usleep(50000);
  at = count();
  CHECK(send_frame(c, 6, down) && wait_events(at + 7) && rec_is(at + 1, 3, 0x39, 5) && got_dev[at + 1] == in);
  // closed: the cover at once, whatever is on
  f.angle = 0;
  CHECK(send(c, &f, 16, 0) == 16 && recv(c, &lit, sizeof lit, 0) == 16 && lit.panel == 0 && lit.width == 1398);
  // iOS switched the panels itself, in the middle: told by the listener's wake
  f.angle = 9000;
  CHECK(send(c, &f, 16, 0) == 16);
  usleep(50000);
  CHECK(xh_fold_lit() == 0);
  xh_fold_power(0, false);
  CHECK(recv(c, &lit, sizeof lit, 0) == 16 && lit.panel == 1);
  // a client that connects later is told the panel that is lit then
  close(c);
  c = connect_client(path);
  CHECK(recv(c, &lit, sizeof lit, 0) == 16 && lit.panel == 1);
  close(c);
  xh_input_socket_stop();
}

// ---- head poses ---------------------------------------------------------------------------------
static void pose_message(uint8_t out[32], const char *magic, int32_t w, int32_t x, int32_t y, int32_t z, uint32_t flags)
{
  const int32_t q[4] = { w, x, y, z };
  memset(out, 0, 32);
  memcpy(out, magic, 4);
  memcpy(out + 4, q, 16);
  memcpy(out + 20, &flags, 4);
}

static void test_parse_pose(void)
{
  uint8_t m[32];
  int32_t q[4];
  pose_message(m, "XHP1", 65536, 0, 0, 0, 0);
  CHECK(xh_input_socket_parse_pose(m, 24, q) == 0 && q[0] == 65536 && !q[1] && !q[2] && !q[3]);
  pose_message(m, "XHP1", 46341, -46341, 1, -2, 0);                                // order w, x, y, z and signs
  CHECK(xh_input_socket_parse_pose(m, 24, q) == 0 && q[0] == 46341 && q[1] == -46341 && q[2] == 1 && q[3] == -2);
  CHECK(xh_input_socket_parse_pose(m, 23, q) == -1 && xh_input_socket_parse_pose(m, 25, q) == -1 && xh_input_socket_parse_pose(m, 0, q) == -1);
  CHECK(xh_input_socket_parse_pose(NULL, 24, q) == -1);
  pose_message(m, "XHP2", 65536, 0, 0, 0, 0);
  CHECK(xh_input_socket_parse_pose(m, 24, q) == -1);
  pose_message(m, "XHP1", 65536, 0, 0, 0, 1);
  CHECK(xh_input_socket_parse_pose(m, 24, q) == -1);                               // flags
  // Length 0.9..1.1: 58982.4 .. 72089.6 in 16.16.
  const struct { int32_t w; int ok; } edge[] = { { 58982, -1 }, { 58983, 0 }, { -58983, 0 }, { 72089, 0 }, { -72089, 0 }, { 72090, -1 },
                                                 { 0, -1 }, { INT32_MAX, -1 }, { INT32_MIN, -1 } };
  for (unsigned i = 0; i < sizeof edge / sizeof *edge; i++) {
    pose_message(m, "XHP1", 0, 0, edge[i].w, 0, 0);
    CHECK(xh_input_socket_parse_pose(m, 24, q) == edge[i].ok);
  }
  pose_message(m, "XHP1", 50000, 50000, 0, 0, 0);                                  // each in range, the length (1.08) too
  CHECK(xh_input_socket_parse_pose(m, 24, q) == 0);
  pose_message(m, "XHP1", 60000, 60000, 0, 0, 0);                                  // each in range, the length (1.29) not
  CHECK(xh_input_socket_parse_pose(m, 24, q) == -1);
  pose_message(m, "XHP1", INT32_MIN, INT32_MIN, INT32_MIN, INT32_MIN, 0);          // the squares' sum would wrap to 0
  CHECK(xh_input_socket_parse_pose(m, 24, q) == -1);
}

static void pose6_message(uint8_t out[40], const char *magic, const int32_t v[7], uint32_t flags)
{
  memset(out, 0, 40);
  memcpy(out, magic, 4);
  memcpy(out + 4, v, 28);
  memcpy(out + 32, &flags, 4);
}

static void test_parse_pose6(void)
{
  uint8_t m[40];
  int32_t v[7];
  const int32_t a[7] = { 46341, -46341, 1, -2, 65536, -98304, 1 };                 // 1 m right, 1.5 m down, 1/65536 m back
  pose6_message(m, "XHP2", a, 0);
  CHECK(xh_input_socket_parse_pose6(m, 36, v) == 0 && !memcmp(v, a, sizeof a));
  CHECK(xh_input_socket_parse_pose6(m, 35, v) == -1 && xh_input_socket_parse_pose6(m, 37, v) == -1 && xh_input_socket_parse_pose6(m, 24, v) == -1 &&
        xh_input_socket_parse_pose6(m, 0, v) == -1 && xh_input_socket_parse_pose6(NULL, 36, v) == -1);
  CHECK(xh_input_socket_parse_pose(m, 36, v) == -1 && xh_input_socket_parse_pose(m, 24, v) == -1);      // no XHP1
  pose6_message(m, "XHP1", a, 0);
  CHECK(xh_input_socket_parse_pose6(m, 36, v) == -1);
  for (unsigned bit = 0; bit < 32; bit++) {
    pose6_message(m, "XHP2", a, 1u << bit);
    CHECK(xh_input_socket_parse_pose6(m, 36, v) == -1);                            // no flag is known
  }
  // Each axis: up to 100 m both ways, not a step more.
  const struct { int32_t p; int ok; } edge[] = { { 6553600, 0 }, { -6553600, 0 }, { 6553601, -1 }, { -6553601, -1 }, { INT32_MAX, -1 }, { INT32_MIN, -1 }, { 0, 0 } };
  for (unsigned axis = 0; axis < 3; axis++)
    for (unsigned i = 0; i < sizeof edge / sizeof *edge; i++) {
      int32_t b[7] = { 65536 };
      b[4 + axis] = edge[i].p;
      pose6_message(m, "XHP2", b, 0);
      CHECK(xh_input_socket_parse_pose6(m, 36, v) == edge[i].ok && (edge[i].ok || v[4 + axis] == edge[i].p));
    }
  // The quaternion's checks are XHP1's.
  const struct { int32_t w; int ok; } norm[] = { { 58982, -1 }, { 58983, 0 }, { 72089, 0 }, { 72090, -1 }, { 0, -1 }, { INT32_MIN, -1 } };
  for (unsigned i = 0; i < sizeof norm / sizeof *norm; i++) {
    const int32_t b[7] = { 0, 0, 0, norm[i].w };
    pose6_message(m, "XHP2", b, 0);
    CHECK(xh_input_socket_parse_pose6(m, 36, v) == norm[i].ok);
  }
}

static bool wait_poses(unsigned n)
{
  for (int i = 0; i < 300 && __atomic_load_n(&pose_calls, __ATOMIC_ACQUIRE) < n; i++) usleep(10000);
  return __atomic_load_n(&pose_calls, __ATOMIC_ACQUIRE) == n;
}

static void test_socket_pose(const char *dir)
{
  char path[256];
  snprintf(path, sizeof path, "%s/input.sock", dir);
  xh_virtio *dev = (xh_virtio *)(uintptr_t)0x1000;
  ngot = 0;
  CHECK(xh_input_socket_start(dev, dir, 1080, 2340) == 0);
  int c = connect_client(path);
  CHECK(c >= 0);
  const rec down[] = { { 3, 0x2f, 0 }, { 3, 0x39, 5 }, { 3, 0x35, 100 }, { 3, 0x36, 200 }, { 1, 0x14a, 1 }, { 0, 0, 0 } };
  const rec move[] = { { 3, 0x35, 110 }, { 0, 0, 0 } };
  uint8_t m[32];
  CHECK(send_frame(c, 6, down));
  pose_message(m, "XHP1", 46341, 0, 46341, 0, 0);
  CHECK(send(c, m, 24, 0) == 24);
  CHECK(wait_events(7 + 4) && wait_poses(1));
  for (unsigned i = 0; i < 4; i++) CHECK(rec_is(7 + i, 1, (uint16_t)(0x2e0 + i), i == 0 || i == 2 ? 46341 : 0) && got_dev[7 + i] == dev);
  // Bad ones reach nothing: short, long, flags, a bad length, longer than the reader's buffer.
  CHECK(send(c, m, 23, 0) == 23);
  CHECK(send(c, m, 25, 0) == 25);
  pose_message(m, "XHP1", 65536, 0, 0, 0, 2);
  CHECK(send(c, m, 24, 0) == 24);
  pose_message(m, "XHP1", 1, 0, 0, 0, 0);
  CHECK(send(c, m, 24, 0) == 24);
  static uint8_t big[3000];
  memcpy(big, "XHP1", 4);
  CHECK(send(c, big, sizeof big, 0) == (ssize_t)sizeof big);
  CHECK(wait_events(11) && wait_poses(1));
  // A pose the device refuses is only counted.
  pose_message(m, "XHP1", 65536, 0, 0, 0, 0);
  __atomic_store_n(&pose_refused, true, __ATOMIC_RELEASE);
  CHECK(send(c, m, 24, 0) == 24 && wait_poses(2) && wait_events(11));
  __atomic_store_n(&pose_refused, false, __ATOMIC_RELEASE);
  // The touch frame after it is as before.
  CHECK(send_frame(c, 2, move) && wait_events(14));
  CHECK(rec_is(11, 3, 0x35, 110) && got[12].type == 4 && got[12].code == 5 && rec_is(13, 0, 0, 0));
  // The client goes with the finger down: lifted as without poses.
  close(c);
  CHECK(wait_events(14 + 5));
  CHECK(rec_is(14, 3, 0x2f, 0) && rec_is(15, 3, 0x39, -1) && rec_is(16, 1, 0x14a, 0) && got[17].type == 4 && rec_is(18, 0, 0, 0));
  xh_input_socket_stop();
}

// XHP2 between XHP1 poses and touch frames, and the bad ones.
static void test_socket_pose6(const char *dir)
{
  char path[256];
  snprintf(path, sizeof path, "%s/input.sock", dir);
  xh_virtio *dev = (xh_virtio *)(uintptr_t)0x1000;
  ngot = 0;
  __atomic_store_n(&pose_calls, 0, __ATOMIC_RELEASE);
  CHECK(xh_input_socket_start(dev, dir, 1080, 2340) == 0);
  int c = connect_client(path);
  CHECK(c >= 0);
  const int32_t v[7] = { 46341, 0, -46341, 0, 32768, -65536, 131072 };
  uint8_t m[40], one[32];
  pose_message(one, "XHP1", 65536, 0, 0, 0, 0);
  pose6_message(m, "XHP2", v, 0);
  CHECK(send(c, one, 24, 0) == 24 && send(c, m, 36, 0) == 36 && send(c, one, 24, 0) == 24);
  CHECK(wait_events(4 + 7 + 4) && wait_poses(3));
  for (unsigned i = 0; i < 4; i++) CHECK(rec_is(i, 1, (uint16_t)(0x2e0 + i), i ? 0 : 65536) && rec_is(11 + i, 1, (uint16_t)(0x2e0 + i), i ? 0 : 65536));
  for (unsigned i = 0; i < 3; i++) CHECK(rec_is(4 + i, 1, (uint16_t)(0x2e4 + i), v[4 + i]));
  for (unsigned i = 0; i < 4; i++) CHECK(rec_is(7 + i, 1, (uint16_t)(0x2e0 + i), v[i]) && got_dev[7 + i] == dev);
  // Short, as long as an XHP1, long, a flag, too far: nothing arrives.
  CHECK(send(c, m, 35, 0) == 35 && send(c, m, 24, 0) == 24 && send(c, m, 37, 0) == 37);
  pose6_message(m, "XHP2", v, 1);
  CHECK(send(c, m, 36, 0) == 36);
  const int32_t far[7] = { 65536, 0, 0, 0, 0, 0, 6553601 };
  pose6_message(m, "XHP2", far, 0);
  CHECK(send(c, m, 36, 0) == 36);
  // Refused by the device: counted only.
  __atomic_store_n(&pose_refused, true, __ATOMIC_RELEASE);
  pose6_message(m, "XHP2", v, 0);
  CHECK(send(c, m, 36, 0) == 36 && wait_poses(4) && wait_events(15));
  __atomic_store_n(&pose_refused, false, __ATOMIC_RELEASE);
  close(c);
  CHECK(wait_events(15));                                                          // no finger was down: nothing to lift
  xh_input_socket_stop();
}

// asoft-trackpad=: the app switches the panel to a trackpad; a client that goes with a button held has it released.
static void test_socket_trackpad(const char *dir)
{
  char path[256];
  snprintf(path, sizeof path, "%s/input.sock", dir);
  xh_virtio *dev = (xh_virtio *)(uintptr_t)0x1000, *mouse = (xh_virtio *)(uintptr_t)0x2000;
  xh_input_mouse = mouse;
  xh_input_mouse_relative = true;
  xh_input_trackpad_switchable = true;
  ngot = 0;
  CHECK(xh_input_socket_start(dev, dir, 1080, 2340) == 0);
  int c = connect_client(path);
  CHECK(c >= 0);
  const rec mode[] = { { 4, XH_MSC_TRACKPAD, 1 }, { 0, 0, 0 } };
  const rec down[] = { { 3, 0x2f, 0 }, { 3, 0x39, 5 }, { 3, 0x35, 100 }, { 3, 0x36, 200 }, { 1, 0x14a, 1 }, { 0, 0, 0 } };
  const rec move[] = { { 3, 0x35, 400 }, { 0, 0, 0 } };
  const rec up[] = { { 3, 0x39, -1 }, { 1, 0x14a, 0 }, { 0, 0, 0 } };
  CHECK(send_frame(c, 2, mode) && send_frame(c, 6, down) && send_frame(c, 2, move));
  CHECK(wait_events(2));                                                            // the motion and its report, to the mouse
  CHECK(xh_input_trackpad() && rec_is(0, 2, 0, 326) && rec_is(1, 0, 0, 0) && got_dev[0] == mouse && got_dev[1] == mouse);
  CHECK(send_frame(c, 3, up) && wait_events(2));                                    // it moved: no click
  usleep(400000);
  CHECK(send_frame(c, 6, down) && send_frame(c, 3, up) && wait_events(6));          // a tap
  CHECK(rec_is(2, 1, 0x110, 1) && rec_is(4, 1, 0x110, 0));
  CHECK(send_frame(c, 6, down));                                                    // touched again, held, moved: a drag
  usleep(250000);
  CHECK(send_frame(c, 2, move) && wait_events(10));
  CHECK(rec_is(6, 1, 0x110, 1) && got[8].type == 2);
  close(c);                                                                         // the app is gone: the button is let go
  CHECK(wait_events(12) && rec_is(10, 1, 0x110, 0) && rec_is(11, 0, 0, 0) && got_dev[10] == mouse);
  xh_input_socket_stop();
  xh_input_set_trackpad(false);
  xh_input_trackpad_switchable = false;
  xh_input_mouse = NULL;
  xh_input_mouse_relative = false;
}

// A folding phone's two touchscreens: the one of the screen's shape is taken; one touchscreen is never chosen among.
static void test_touch_choice(void)
{
  unsigned xs[] = { 1812, 904 }, ys[] = { 2176, 2316 };          // the Z Fold4's inner and cover panels
  CHECK(xh_input_touch_choice(xs, ys, 2, 1812, 2176) == 0);
  CHECK(xh_input_touch_choice(xs, ys, 2, 904, 2316) == 1);
  CHECK(xh_input_touch_choice(xs, ys, 2, 2316, 904) == 1);       // the picture turned on the cover screen
  CHECK(xh_input_touch_choice(xs, ys, 2, 2176, 1812) == 0);
  CHECK(xh_input_touch_choice(xs, ys, 2, 906, 1088) == 0);       // a smaller render of the inner screen
  unsigned xr[] = { 4096, 4096 }, yr[] = { 4918, 10493 };        // ranges that are not pixels but keep the shape
  CHECK(xh_input_touch_choice(xr, yr, 2, 904, 2316) == 1);
  CHECK(xh_input_touch_choice(xs, ys, 1, 1440, 3120) == -1);     // one touchscreen: the caller's first, as before
  CHECK(xh_input_touch_choice(xs, ys, 2, 0, 0) == -1);
  unsigned same_x[] = { 1440, 1440 }, same_y[] = { 3120, 3120 };
  CHECK(xh_input_touch_choice(same_x, same_y, 2, 1440, 3120) == 0);   // a tie keeps the first
}

int main(void)
{
  char dir[] = "/tmp/xnuhost-insock-XXXXXX";
  if (!mkdtemp(dir)) return 2;
  xh_log_open(NULL, XH_LOG_ERROR);
  g_info.timebase_hz = 1000000000;
  test_parse();
  test_parse_pose();
  test_parse_pose6();
  test_touch_choice();
  test_socket(dir);
  test_socket_trackpad(dir);
  test_socket_pose(dir);
  test_socket_pose6(dir);
  test_socket_fold(dir);
  rmdir(dir);
  printf("test_input_socket: %d checks, %d failed\n", checks, failures);
  return failures != 0;
}
