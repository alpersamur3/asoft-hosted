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
static unsigned ngot;
static struct { int32_t min, max, res; bool set; } axis[0x40];

void xh_virtio_input_event(xh_virtio *dev, uint16_t type, uint16_t code, int32_t value)
{
  (void)dev;
  pthread_mutex_lock(&lock);
  if (ngot < sizeof got / sizeof *got) got[ngot++] = (rec){ type, code, value };
  pthread_mutex_unlock(&lock);
}
void xh_virtio_input_set_abs(xh_virtio *dev, unsigned a, int32_t min, int32_t max, int32_t res)
{
  (void)dev;
  if (a < 0x40) axis[a] = (typeof(axis[0])){ min, max, res, true };
}
unsigned xh_virtio_input_backlog(xh_virtio *dev) { (void)dev; return 0; }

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

int main(void)
{
  char dir[] = "/tmp/xnuhost-insock-XXXXXX";
  if (!mkdtemp(dir)) return 2;
  xh_log_open(NULL, XH_LOG_ERROR);
  g_info.timebase_hz = 1000000000;
  test_parse();
  test_socket(dir);
  rmdir(dir);
  printf("test_input_socket: %d checks, %d failed\n", checks, failures);
  return failures != 0;
}
