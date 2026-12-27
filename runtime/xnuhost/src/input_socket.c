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
// EV_KEY for BTN_TOUCH and the side keys (114, 115, 116), EV_SYN / SYN_REPORT. With keyboard=1, EV_KEY of any other
// Linux key code 1..255 (value 1 down, 0 up) is a keyboard's key (the app sends a hardware keyboard's scan codes).
// With mouse=1, a mouse: EV_ABS ABS_X (0) / ABS_Y (1) its position in the frame's pixels, EV_KEY BTN_LEFT (0x110),
// BTN_RIGHT, BTN_MIDDLE, and EV_REL REL_WHEEL (8). EV_KEY 0x2e7 (XH_CROWN_CODE) turns visionOS's Digital Crown by `value`
// steps (signed), with or without mouse=1. With asoft-trackpad=, EV_MSC (4) code 0x40 (XH_MSC_TRACKPAD) switches the
// touches between direct touch (value 0) and a trackpad's (1), from the next gesture. Coordinates are the guest frame's pixels
// (the device's axes are set to the frame's size at the start). A message whose length is not exactly 12 + 8 * count, or
// with another magic or count, is dropped whole and counted. A frame that does not end in SYN_REPORT gets one: events reach
// the guest at a frame's end. The events go through input.c's filter (xh_input_feed), as the script's and the panel's do,
// timed with the moment the message was read.
//
// A foldable guest (product-displays=both, fold.c) has two more, both ways on this socket:
//   app -> xnuhost   struct { char magic[4] = "XHF1"; uint32_t count = 1; int32_t centidegrees; uint32_t flags = 0; }
//                    the hinge's angle, 0 closed to 18000 flat open; steps as a hinge moves, at most 60 a second
//   xnuhost -> app   struct { char magic[4] = "XHD1"; uint32_t panel; uint32_t width; uint32_t height; }
//                    the lit panel (0 the cover, 1 the inner one) and the size of its frame, at the connect and at each change
// Touch positions are the lit panel's pixels and go to that panel's touchscreen; a finger down when the panel changes is lifted
// on the old one, and its next records are the new panel's only from its next touch-down. Without a foldable an XHF1 is a bad
// message like any other and no XHD1 is ever sent.
//
// The same socket carries the phone's orientation (a head pose, about 100 a second), 24 bytes, little-endian:
//
//   struct { char magic[4] = "XHP1"; int32_t w, x, y, z; uint32_t flags = 0; }
//
// a quaternion in 16.16 fixed point, head to world (right-handed, y up, -z forward). It goes to the same device as four EV_KEY
// events (xh_virtio_input_pose), past input.c's filter: no touch frame. Another length, flags, or a quaternion whose length is
// not within 0.9..1.1 is a bad message. A pose is dropped (and counted) while the guest is behind with more than
// XH_POSE_BACKLOG_MAX events.
//
// A head pose with a position (the walking mode), 36 bytes, little-endian:
//
//   struct { char magic[4] = "XHP2"; int32_t w, x, y, z; int32_t px, py, pz; uint32_t flags = 0; }
//
// the quaternion as in XHP1, then the head's position in the same world in 1/65536 metre (0.015 mm), x right, y up, -z ahead,
// 0 where the walk began; each within +-100 m. Seven EV_KEY events (xh_virtio_input_pose6), the position first; everything else is
// as for XHP1. An XHP1 pose means the position 0: the guest keeps none of an earlier XHP2.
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

bool xh_input_socket_parse_fold(const void *msg, size_t len, int32_t *centidegrees)
{
  const uint8_t *p = msg;
  if (!p || len != 16 || memcmp(p, "XHF1", 4) || le32(p + 4) != 1 || le32(p + 12)) return false;
  const int32_t v = (int32_t)le32(p + 8);
  *centidegrees = v < 0 ? 0 : v > XH_FOLD_OPEN ? XH_FOLD_OPEN : v;
  return true;
}

#define POSE_LEN 24u
#define POSE_COMPONENT_MAX 72089                      // 1.1 in 16.16, rounded down
#define POSE_NORM_MIN 3478923510ull                   // (0.9 * 65536)^2, rounded up
#define POSE_NORM_MAX 5196910428ull                   // (1.1 * 65536)^2, rounded down

#define POSE6_LEN 36u
#define POSITION_MAX (100 * 65536)

// The quaternion at p, four int32; 0, or -1: its length is not within 0.9..1.1.
static int parse_quaternion(const uint8_t *p, int32_t q[4])
{
  uint64_t norm = 0;
  for (unsigned i = 0; i < 4; i++) {
    q[i] = (int32_t)le32(p + 4 * i);
    if (q[i] > POSE_COMPONENT_MAX || q[i] < -POSE_COMPONENT_MAX) return -1;     // (and the squares cannot overflow)
    norm += (uint64_t)((int64_t)q[i] * q[i]);
  }
  return norm < POSE_NORM_MIN || norm > POSE_NORM_MAX ? -1 : 0;
}

int xh_input_socket_parse_pose(const void *msg, size_t len, int32_t q[4])
{
  const uint8_t *p = msg;
  if (!p || len != POSE_LEN || memcmp(p, "XHP1", 4) || le32(p + 20)) return -1;
  return parse_quaternion(p + 4, q);
}

int xh_input_socket_parse_pose6(const void *msg, size_t len, int32_t v[7])
{
  const uint8_t *p = msg;
  if (!p || len != POSE6_LEN || memcmp(p, "XHP2", 4) || le32(p + 32)) return -1;
  for (unsigned i = 0; i < 3; i++) {
    v[4 + i] = (int32_t)le32(p + 20 + 4 * i);
    if (v[4 + i] > POSITION_MAX || v[4 + i] < -POSITION_MAX) return -1;
  }
  return parse_quaternion(p + 4, v);
}

#if defined(__linux__)
static const uint16_t side_keys[3] = { 114, 115, 116 };    // the bits of xh_input_source.sent_keys

static xh_input_source source;
// A foldable's inner panel: its touchscreen, the panel touches go to now, and the slots whose finger went down on the other one.
static xh_input_source inner;
static struct { unsigned width, height; } size[2];
static unsigned panel, slot;
static uint32_t stale;
static pthread_t thread;
static bool started;
static int listen_fd = -1, client_fd = -1, wake[2] = { -1, -1 };
static char socket_path[128];
static unsigned frames, bad_total, poses, poses_dropped, positions;      // positions: the poses that had one

static int64_t monotonic_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec; }

static void feed_to(xh_input_source *to, const xh_input_ev *ev, unsigned n)
{
  xh_input_feed(to, ev, n, monotonic_ns(), xh_timebase_ticks(g_timebase, xh_counter()), xh_timebase_ticks(g_timebase, g_info.timebase_hz));
}

static bool touch_record(const xh_input_ev *e)
{
  return (e->type == EV_ABS_ && e->code >= ABS_MT_SLOT_ && e->code <= 0x3d) || (e->type == EV_KEY_ && e->code == BTN_TOUCH_);
}

// One frame of the client's. A foldable's: the touch records to the lit panel's touchscreen, the rest (keys, a mouse) to the
// first device as ever.
static void feed(const xh_input_ev *ev, unsigned n)
{
  if (!inner.dev) { feed_to(&source, ev, n); return; }
  xh_input_ev touch[MAX_RECORDS + 2], other[MAX_RECORDS + 1];
  unsigned nt = 0, no = 0;
  for (unsigned i = 0; i < n; i++) {
    if (touch_record(&ev[i])) {
      if (ev[i].type == EV_ABS_) {
        if (ev[i].code == ABS_MT_SLOT_) slot = (uint32_t)ev[i].value < XH_INPUT_SLOTS ? (unsigned)ev[i].value : XH_INPUT_SLOTS;
        else if (slot < XH_INPUT_SLOTS && stale & 1u << slot) {
          if (ev[i].code != ABS_MT_TRACKING_ID_) continue;             // that finger's touch ended with its panel
          stale &= ~(1u << slot);
          if (ev[i].value < 0) continue;                               // lifted there already
        }
      }
      // each panel's device keeps its own current slot, the client only one: every frame says it
      if (!nt && ev[i].code != ABS_MT_SLOT_ && slot < XH_INPUT_SLOTS) touch[nt++] = (xh_input_ev){ ev[i].time_ns, EV_ABS_, ABS_MT_SLOT_, (int32_t)slot };
      touch[nt++] = ev[i];
    } else if (ev[i].type == EV_SYN_ && ev[i].code == SYN_REPORT_) {
      if (nt) { touch[nt++] = ev[i]; feed_to(panel ? &inner : &source, touch, nt); nt = 0; }
      if (no) { other[no++] = ev[i]; feed_to(&source, other, no); no = 0; }
    } else other[no++] = ev[i];
  }
}

// The client is gone, or the panel dark: what is down on `source` is lifted, in a frame of its own.
static void lift_all(xh_input_source *s, bool keys)
{
  xh_input_ev ev[3 * XH_INPUT_SLOTS + 8];
  unsigned n = 0;
  const int64_t now = monotonic_ns();
  bool down = false;
  for (unsigned i = 0; i < XH_INPUT_SLOTS; i++) {
    if (s->sent_id[i] < 0 && s->tp_id[i] < 0) continue;       // (the screen keyboard's fingers were never sent)
    ev[n++] = (xh_input_ev){ now, EV_ABS_, ABS_MT_SLOT_, (int32_t)i };
    ev[n++] = (xh_input_ev){ now, EV_ABS_, ABS_MT_TRACKING_ID_, -1 };
    down = true;
  }
  if (keys && xh_input_keys_up(s)) LOGI("input socket: keys or mouse buttons left down by the client were released");
  if (down) ev[n++] = (xh_input_ev){ now, EV_KEY_, BTN_TOUCH_, 0 };
  for (unsigned k = 0; k < 3 && keys; k++)
    if (s->sent_keys & 1u << k) { ev[n++] = (xh_input_ev){ now, EV_KEY_, side_keys[k], 0 }; down = true; }
  if (!down) return;
  ev[n++] = (xh_input_ev){ now, EV_SYN_, SYN_REPORT_, 0 };
  feed_to(s, ev, n);
}

// fold.c lit the other panel: the socket's thread does the rest, in its order with the client's messages.
static void panel_changed(void *arg, unsigned p) { (void)arg; (void)p; if (write(wake[1], "p", 1) < 0) { /* one byte waiting is enough */ } }

static void tell_panel(void)
{
  if (client_fd < 0 || !inner.dev) return;
  struct { char magic[4]; uint32_t panel, width, height; } m = { { 'X', 'H', 'D', '1' }, panel, size[panel].width, size[panel].height };
  if (send(client_fd, &m, sizeof m, MSG_NOSIGNAL | MSG_DONTWAIT) != (ssize_t)sizeof m) LOGE("input socket: the lit panel not told: %s", strerror(errno));
}

static void take_panel(void)
{
  const unsigned now = xh_fold_lit();
  if (now == panel) return;
  xh_input_source *old = panel ? &inner : &source;
  for (unsigned i = 0; i < XH_INPUT_SLOTS; i++) if (old->sent_id[i] >= 0) stale |= 1u << i;
  lift_all(old, false);
  panel = now;
  LOGI("input socket: touches go to the %s panel", panel ? "inner" : "cover");
  tell_panel();
}

static void drop_client(void)
{
  if (client_fd < 0) return;
  close(client_fd);
  client_fd = -1;
  lift_all(&source, true);
  if (inner.dev) lift_all(&inner, false);
  stale = 0;
  slot = 0;
  LOGI("input socket: the client went away after %u frames (%u bad messages)", frames, bad_total);
  if (poses || poses_dropped) LOGI("input socket: %u head poses passed on (%u with a position), %u dropped (the guest was behind)", poses, positions, poses_dropped);
  frames = poses = poses_dropped = positions = 0;
}

static void bad_message(size_t real_len)
{
  if (++bad_total <= 3) LOGE("input socket: a bad message (%zu bytes) dropped", real_len);
}

static void handle_message(const uint8_t *msg, size_t len, size_t real_len)
{
  int32_t angle;
  if (inner.dev && real_len == len && xh_input_socket_parse_fold(msg, len, &angle)) {
    xh_fold_angle(angle);
    take_panel();                                         // before the touches that may follow it
    return;
  }
  if (len >= 4 && !memcmp(msg, "XHP1", 4)) {
    int32_t q[4];
    if (real_len != len || xh_input_socket_parse_pose(msg, len, q)) bad_message(real_len);
    else if (!xh_virtio_input_pose(source.dev, q)) poses_dropped++;
    else if (!poses++) LOGI("input socket: head poses arrive");
    return;
  }
  if (len >= 4 && !memcmp(msg, "XHP2", 4)) {
    int32_t v[7];
    if (real_len != len || xh_input_socket_parse_pose6(msg, len, v)) bad_message(real_len);
    else if (!xh_virtio_input_pose6(source.dev, v)) poses_dropped++;
    else {
      poses++;
      if (!positions++) LOGI("input socket: head poses with a position arrive");
    }
    return;
  }
  xh_input_ev ev[MAX_RECORDS + 1];
  int n = real_len == len ? xh_input_socket_parse(msg, len, ev, MAX_RECORDS + 1, monotonic_ns()) : -1;
  if (n < 0) { bad_message(real_len); return; }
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
    if (p[0].revents) {
      char why[16];
      const ssize_t n = read(wake[0], why, sizeof why);
      if (n <= 0 || memchr(why, 'x', (size_t)n)) break;
      take_panel();
      continue;
    }
    if (p[1].revents & POLLIN) {
      int fd = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);
      if (fd >= 0) {
        drop_client();                                    // the newer connection replaces the older one
        client_fd = fd;
        bad_total = 0;
        LOGI("input socket: a client connected");
        take_panel();
        tell_panel();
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

static void touch_axes(xh_virtio *dev, unsigned width, unsigned height)
{
  xh_virtio_input_set_abs(dev, ABS_MT_SLOT_, 0, 9, 0);
  xh_virtio_input_set_abs(dev, ABS_MT_TRACKING_ID_, 0, 65535, 0);
  xh_virtio_input_set_abs(dev, ABS_MT_POSITION_X_, 0, (int32_t)width - 1, 10);
  xh_virtio_input_set_abs(dev, ABS_MT_POSITION_Y_, 0, (int32_t)height - 1, 10);
}

void xh_input_socket_inner(xh_virtio *dev, unsigned width, unsigned height)
{
  touch_axes(dev, width, height);
  xh_input_source_init(&inner, dev, "inner", true);
  size[1].width = width;
  size[1].height = height;
}

int xh_input_socket_start(xh_virtio *dev, const char *session, unsigned width, unsigned height)
{
  if (!width || !height) return -1;
  // The touch axes first, before the guest starts (the guest's driver takes the device as a touch screen only with
  // ABS_MT_POSITION_X/Y); a script's own `abs` lines come after and win.
  touch_axes(dev, width, height);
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
  source.keyboard = true;       // the app sends a hardware keyboard's keys here too
  xh_input_source_pointer(&source, width, height);    // and a mouse's, in the frame's pixels
  xh_input_source_pad(&source, 0, (int32_t)width - 1, 0, (int32_t)height - 1, width, height);    // touches the trackpad can take
  source.control = xh_input_trackpad_switchable;          // the app switches between them (XH_MSC_TRACKPAD)
  frames = bad_total = poses = poses_dropped = positions = 0;
  size[0].width = width;
  size[0].height = height;
  panel = slot = 0;
  stale = 0;
  if (inner.dev) xh_fold_on_change(panel_changed, NULL);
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
void xh_input_socket_inner(xh_virtio *dev, unsigned width, unsigned height) { (void)dev; (void)width; (void)height; }
void xh_input_socket_stop(void) {}
#endif
