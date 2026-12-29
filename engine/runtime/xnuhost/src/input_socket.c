// SPDX-License-Identifier: MIT
// A touch source from a socket, for xnuhost inside an ordinary Android app: no /dev/input there, so the app sends the
// user's touches. Setting: input-socket=1 (--set input-socket=1); it runs beside the evdev reader or alone with --no-input.
//
// The socket is <session>/input.sock (SOCK_SEQPACKET), one client at a time: a newer connection replaces the older one.
// One message is one touch frame, little-endian:
//
//   struct { char magic[4] = "XHI1"; uint32_t count; uint32_t flags = 0; }     then `count` (1..64) records
//   struct { uint16_t type; uint16_t code; int32_t value; }                    evdev's type, code, value
//
// The records are what a touch screen writes: EV_ABS multitouch protocol B (slot 0x2f, tracking id 0x39, x 0x35, y 0x36),
// EV_KEY for BTN_TOUCH and the side keys (114, 115, 116), EV_SYN / SYN_REPORT. Coordinates are the guest frame's pixels
// (the device's axes are set to the frame's size at the start). A message whose length is not exactly 12 + 8 * count, or
// with another magic or count, is dropped whole and counted. A frame that does not end in SYN_REPORT gets one: events reach
// the guest at a frame's end. The events go through input.c's filter (xh_input_feed), as the script's and the panel's do,
// timed with the moment the message was read.
//
// A client that goes away with fingers down (the app was killed) must not leave them down in the guest: every slot still
// down is lifted, and the side keys released, in a frame of its own.
#define _GNU_SOURCE
#include "xnuhost.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

enum { EV_SYN_ = 0, EV_KEY_ = 1, EV_ABS_ = 3, SYN_REPORT_ = 0, BTN_TOUCH_ = 0x14a,
       ABS_MT_SLOT_ = 0x2f, ABS_MT_POSITION_X_ = 0x35, ABS_MT_POSITION_Y_ = 0x36, ABS_MT_TRACKING_ID_ = 0x39 };
#define HEADER 12u
#define MAX_RECORDS 64u

static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

int xh_input_socket_parse(const void *msg, size_t len, xh_input_ev *out, unsigned max, int64_t time_ns)
{
  const uint8_t *p = msg;
  if (!p || len < HEADER || memcmp(p, "XHI1", 4)) return -1;
  uint32_t count = le32(p + 4);
  if (count < 1 || count > MAX_RECORDS || len != HEADER + 8u * count || max < count + 1) return -1;
  for (uint32_t i = 0; i < count; i++) {
    const uint8_t *r = p + HEADER + 8u * i;
    out[i] = (xh_input_ev){ time_ns, (uint16_t)(r[0] | r[1] << 8), (uint16_t)(r[2] | r[3] << 8), (int32_t)le32(r + 4) };
  }
  unsigned n = count;
  if (out[n - 1].type != EV_SYN_ || out[n - 1].code != SYN_REPORT_) out[n++] = (xh_input_ev){ time_ns, EV_SYN_, SYN_REPORT_, 0 };
  return (int)n;
}

#if defined(__linux__)
static const uint16_t side_keys[3] = { 114, 115, 116 };    // the bits of xh_input_source.sent_keys

static xh_input_source source;
static pthread_t thread;
static bool started;
static int listen_fd = -1, client_fd = -1, wake[2] = { -1, -1 };
static char socket_path[128];
static unsigned frames, bad_total;

static int64_t monotonic_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec; }

static void feed(const xh_input_ev *ev, unsigned n)
{
  xh_input_feed(&source, ev, n, monotonic_ns(), xh_timebase_ticks(g_timebase, xh_counter()), xh_timebase_ticks(g_timebase, g_info.timebase_hz));
}

// The client is gone: what it left down is lifted, in a frame of its own.
static void lift_all(void)
{
  xh_input_ev ev[3 * XH_INPUT_SLOTS + 8];
  unsigned n = 0;
  const int64_t now = monotonic_ns();
  bool down = false;
  for (unsigned i = 0; i < XH_INPUT_SLOTS; i++) {
    if (source.sent_id[i] < 0) continue;
    ev[n++] = (xh_input_ev){ now, EV_ABS_, ABS_MT_SLOT_, (int32_t)i };
    ev[n++] = (xh_input_ev){ now, EV_ABS_, ABS_MT_TRACKING_ID_, -1 };
    down = true;
  }
  if (down) ev[n++] = (xh_input_ev){ now, EV_KEY_, BTN_TOUCH_, 0 };
  for (unsigned k = 0; k < 3; k++)
    if (source.sent_keys & 1u << k) { ev[n++] = (xh_input_ev){ now, EV_KEY_, side_keys[k], 0 }; down = true; }
  if (!down) return;
  ev[n++] = (xh_input_ev){ now, EV_SYN_, SYN_REPORT_, 0 };
  feed(ev, n);
}

static void drop_client(void)
{
  if (client_fd < 0) return;
  close(client_fd);
  client_fd = -1;
  lift_all();
  LOGI("input socket: the client went away after %u frames (%u bad messages)", frames, bad_total);
  frames = 0;
}

static void handle_message(const uint8_t *msg, size_t len, size_t real_len)
{
  xh_input_ev ev[MAX_RECORDS + 1];
  int n = real_len == len ? xh_input_socket_parse(msg, len, ev, MAX_RECORDS + 1, monotonic_ns()) : -1;
  if (n < 0) {
    if (++bad_total <= 3) LOGE("input socket: a bad message (%zu bytes) dropped", real_len);
    return;
  }
  frames++;
  feed(ev, (unsigned)n);
}

static void *socket_main(void *arg)
{
  (void)arg;
  pthread_setname_np(pthread_self(), "xnuhost-insock");
  for (;;) {
    struct pollfd p[3] = { { .fd = wake[0], .events = POLLIN }, { .fd = listen_fd, .events = POLLIN }, { .fd = client_fd, .events = POLLIN } };
    if (poll(p, 3, -1) < 0) { if (errno == EINTR) continue; break; }
    if (p[0].revents) break;
    if (p[1].revents & POLLIN) {
      int fd = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);
      if (fd >= 0) {
        drop_client();                                    // the newer connection replaces the older one
        client_fd = fd;
        bad_total = 0;
        LOGI("input socket: a client connected");
        continue;
      }
    }
    if (client_fd >= 0 && (p[2].revents & (POLLIN | POLLHUP | POLLERR))) {
      uint8_t buf[2048];
      ssize_t n = recv(client_fd, buf, sizeof buf, MSG_TRUNC | MSG_DONTWAIT);
      if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
      if (n <= 0) { drop_client(); continue; }
      handle_message(buf, (size_t)n < sizeof buf ? (size_t)n : sizeof buf, (size_t)n);
    }
  }
  drop_client();
  return NULL;
}

int xh_input_socket_start(xh_virtio *dev, const char *session, unsigned width, unsigned height)
{
  if (!width || !height) return -1;
  // The touch axes first, before the guest starts (the guest's driver takes the device as a touch screen only with
  // ABS_MT_POSITION_X/Y); a script's own `abs` lines come after and win.
  xh_virtio_input_set_abs(dev, ABS_MT_SLOT_, 0, 9, 0);
  xh_virtio_input_set_abs(dev, ABS_MT_TRACKING_ID_, 0, 65535, 0);
  xh_virtio_input_set_abs(dev, ABS_MT_POSITION_X_, 0, (int32_t)width - 1, 10);
  xh_virtio_input_set_abs(dev, ABS_MT_POSITION_Y_, 0, (int32_t)height - 1, 10);
  if (!session || !*session) { LOGI("input socket: no session folder; running without the socket"); return 0; }
  struct sockaddr_un addr = { .sun_family = AF_UNIX };
  int len = snprintf(socket_path, sizeof socket_path, "%s/input.sock", session);
  if (len < 0 || (size_t)len >= sizeof socket_path || (size_t)len >= sizeof addr.sun_path) { LOGE("input socket: session path too long for a socket"); return -1; }
  strcpy(addr.sun_path, socket_path);
  unlink(socket_path);
  listen_fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  mode_t old = umask(0177);                               // the file is created 0600
  int bound = listen_fd >= 0 && !bind(listen_fd, (struct sockaddr *)&addr, sizeof addr);
  umask(old);
  if (!bound || listen(listen_fd, 2) || pipe2(wake, O_CLOEXEC | O_NONBLOCK)) {
    LOGE("input socket: %s: %s", socket_path, strerror(errno));
    if (listen_fd >= 0) close(listen_fd);
    listen_fd = -1;
    return -1;
  }
  xh_input_source_init(&source, dev, "socket", true);
  frames = bad_total = 0;
  if (pthread_create(&thread, NULL, socket_main, NULL)) {
    LOGE("input socket: no thread");
    close(listen_fd); close(wake[0]); close(wake[1]);
    listen_fd = wake[0] = wake[1] = -1;
    unlink(socket_path);
    return -1;
  }
  started = true;
  LOGI("input socket: listening on %s (axes %ux%u)", socket_path, width, height);
  return 0;
}

void xh_input_socket_stop(void)
{
  if (!started) return;
  started = false;
  if (write(wake[1], "x", 1) < 0) { /* the pipe is non-blocking and one byte is enough */ }
  pthread_join(thread, NULL);
  close(listen_fd); close(wake[0]); close(wake[1]);
  listen_fd = wake[0] = wake[1] = -1;
  unlink(socket_path);
}
#else
int xh_input_socket_start(xh_virtio *dev, const char *session, unsigned width, unsigned height) { (void)dev; (void)session; (void)width; (void)height; return 0; }
void xh_input_socket_stop(void) {}
#endif
