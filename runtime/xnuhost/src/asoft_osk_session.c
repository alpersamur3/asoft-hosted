// SPDX-License-Identifier: MIT
// The on-screen keyboard in a session (asoft-osk=1): the one keyboard (asoft_osk.c), what it types on the keyboard device, and its
// state for the display helper on <session>/osk.sock (SOCK_SEQPACKET, one helper at a time; every message is the whole state as
// xh_osk_describe writes it, sent when it changes and when a helper connects). The input thread only marks the state stale; the
// link's own thread sends it, so a slow helper never holds a touch up. What is typed is in no log line (passwords are typed here).
#define _GNU_SOURCE
#include "xnuhost.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

enum { EV_SYN_ = 0, EV_KEY_ = 1, SYN_REPORT_ = 0 };

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static xh_osk osk;
static bool on;
static const void *holder;                 // the source whose fingers the keyboard is following
static int stale;                          // the helper's picture is old
static bool drawn;                         // a display helper is there to show the keyboard: without one it takes no touch
static int wake[2] = { -1, -1 };
static uint32_t last_mine;                 // the slots that were the keyboard's at the last frame
static unsigned touch_logged;              // lines of xh_osk_touch's log so far
#define TOUCH_LOG_MAX 400

void xh_osk_changed(void)
{
  __atomic_store_n(&stale, 1, __ATOMIC_RELEASE);
  if (wake[1] >= 0 && write(wake[1], "s", 1) < 0) { /* full: a wake is already there */ }
}

bool xh_osk_on(void) { return __atomic_load_n(&on, __ATOMIC_ACQUIRE); }

void xh_osk_start(unsigned frame_w, unsigned frame_h, bool has_mode, char style, int speed)
{
  pthread_mutex_lock(&lock);
  xh_osk_init(&osk, frame_w, frame_h, has_mode);
  osk.style = style;
  xh_osk_set_speed(&osk, speed);
  holder = NULL;
  drawn = false;
  last_mine = 0;
  touch_logged = 0;
  __atomic_store_n(&on, frame_w && frame_h, __ATOMIC_RELEASE);
  pthread_mutex_unlock(&lock);
  xh_osk_changed();
}

// The keys a call made, on the keyboard device, and what else it asked for. With `lock` held.
static void act(const xh_osk_event *ev, unsigned n, unsigned flags)
{
  for (unsigned i = 0; i < n && xh_input_keyboard; i++) {
    xh_virtio_input_event(xh_input_keyboard, EV_KEY_, ev[i].code, ev[i].down);
    xh_virtio_input_event(xh_input_keyboard, EV_SYN_, SYN_REPORT_, 0);
  }
  if (flags & XH_OSK_TOGGLE_MODE && xh_input_trackpad_switchable) xh_input_set_trackpad(!xh_input_trackpad());
  if (flags & XH_OSK_NEW_SPEED) {
    xh_input_set_trackpad_speed(osk.speed);
    LOGI("input: asoft-osk: pointer speed %d%%", osk.speed);
  }
  if (flags & XH_OSK_REDRAW) xh_osk_changed();
}

// A line when a frame changed which fingers are the keyboard's or typed something, the first TOUCH_LOG_MAX of them: how many reports went
// to the guest's keyboard and whether it has taken them, never which keys (passwords are typed here). With `lock` held.
static void log_touch(uint32_t mine, unsigned nc, const xh_osk_event *ev, unsigned n)
{
  if ((!n && mine == last_mine) || touch_logged >= TOUCH_LOG_MAX) { last_mine = mine; return; }
  unsigned down = 0;
  for (unsigned i = 0; i < n; i++) down += ev[i].down;
  const unsigned waiting = xh_input_keyboard ? xh_virtio_input_backlog(xh_input_keyboard) : 0;
  LOGI("input: asoft-osk: %u finger%s down, keyboard's slots 0x%x (before 0x%x), %u key report%s (%u down, %u up) to %s, %u waiting for the guest%s", nc, nc == 1 ? "" : "s", mine,
       last_mine, n, n == 1 ? "" : "s", down, n - down, xh_input_keyboard ? "the guest's keyboard" : "no keyboard device", waiting,
       ++touch_logged == TOUCH_LOG_MAX ? " (the last of these lines)" : "");
  last_mine = mine;
}

uint32_t xh_osk_touch(const void *source, const xh_osk_contact *c, unsigned nc, int64_t time_ns)
{
  xh_osk_event ev[XH_OSK_EVENTS];
  unsigned n = 0, flags = 0;
  uint32_t mine = 0;
  pthread_mutex_lock(&lock);
  if (on && drawn && (!holder || holder == source)) {
    const bool was_shown = osk.visible, was_top = osk.at_top;
    mine = xh_osk_frame(&osk, c, nc, time_ns, ev, &n, &flags);
    holder = nc ? source : NULL;
    act(ev, n, flags);
    log_touch(mine, nc, ev, n);
    if (osk.visible != was_shown) LOGI("input: asoft-osk: %s", osk.visible ? "shown" : "hidden");
    else if (osk.at_top != was_top) LOGI("input: asoft-osk: moved to the %s", osk.at_top ? "top" : "bottom");
  }
  pthread_mutex_unlock(&lock);
  return mine;
}

// A keyboard nobody draws must not take touches: with no helper (none yet, an old one, one that died) every touch is the
// guest's, and what was held is let go and the keyboard is hidden again.
void xh_osk_helper(bool there)
{
  xh_osk_event ev[XH_OSK_EVENTS];
  unsigned n = 0, flags = 0;
  pthread_mutex_lock(&lock);
  drawn = there;
  if (on && !there) {
    xh_osk_release_all(&osk, ev, &n, &flags);
    osk.visible = false;
    holder = NULL;
    act(ev, n, flags);
  }
  pthread_mutex_unlock(&lock);
  xh_osk_changed();
}

void xh_osk_click(void)
{
  xh_osk_event ev[XH_OSK_EVENTS];
  unsigned n = 0, flags = 0;
  pthread_mutex_lock(&lock);
  if (on) { xh_osk_clicked(&osk, ev, &n, &flags); act(ev, n, flags); }
  pthread_mutex_unlock(&lock);
}

void xh_osk_release(const void *source)
{
  xh_osk_event ev[XH_OSK_EVENTS];
  unsigned n = 0, flags = 0;
  pthread_mutex_lock(&lock);
  if (on && (!holder || holder == source)) {
    xh_osk_release_all(&osk, ev, &n, &flags);
    holder = NULL;
    act(ev, n, flags);
  }
  pthread_mutex_unlock(&lock);
}

bool xh_osk_holds(uint16_t code)
{
  pthread_mutex_lock(&lock);
  const bool held = on && xh_osk_key_down(&osk, code);
  pthread_mutex_unlock(&lock);
  return held;
}

size_t xh_osk_state(char *out, size_t size)
{
  pthread_mutex_lock(&lock);
  const size_t n = on ? xh_osk_describe(&osk, xh_input_trackpad(), out, size) : 0;
  pthread_mutex_unlock(&lock);
  return n;
}

#if defined(__linux__)
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

static pthread_t thread;
static bool started;
static int listen_fd = -1, client_fd = -1;
static char socket_path[128];

static void drop_client(void)
{
  if (client_fd < 0) return;
  close(client_fd);
  client_fd = -1;
  xh_osk_helper(false);
  LOGI("input: asoft-osk: the display helper left");
}

static void send_state(void)
{
  static char text[16384];
  __atomic_store_n(&stale, 0, __ATOMIC_RELEASE);
  const size_t n = xh_osk_state(text, sizeof text);
  if (client_fd >= 0 && n && send(client_fd, text, n, MSG_NOSIGNAL) < 0) drop_client();
}

static void *link_main(void *arg)
{
  (void)arg;
  pthread_setname_np(pthread_self(), "xnuhost-osk");
  for (;;) {
    struct pollfd p[3] = { { .fd = wake[0], .events = POLLIN }, { .fd = listen_fd, .events = POLLIN }, { .fd = client_fd, .events = POLLIN } };
    if (poll(p, 3, -1) < 0) { if (errno == EINTR) continue; break; }
    if (p[0].revents) {
      char bytes[64];
      const ssize_t n = read(wake[0], bytes, sizeof bytes);
      if (n > 0 && memchr(bytes, 'q', (size_t)n)) break;
    }
    if (p[1].revents & POLLIN) {
      const int fd = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);
      if (fd >= 0) {
        drop_client();                                      // the newer helper replaces the older one
        client_fd = fd;
        const struct timeval timeout = { .tv_sec = 1 };
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
        LOGI("input: asoft-osk: the display helper connected");
        xh_osk_helper(true);
        send_state();
        continue;
      }
    }
    if (client_fd >= 0 && (p[2].revents & (POLLIN | POLLHUP | POLLERR))) {    // it sends nothing: this is its end
      char byte;
      if (recv(client_fd, &byte, 1, MSG_DONTWAIT) <= 0) drop_client();
      continue;
    }
    if (__atomic_load_n(&stale, __ATOMIC_ACQUIRE)) send_state();
  }
  drop_client();
  return NULL;
}

// The socket alone, before the display is set up: the display helper looks for osk.sock once, when it has display.sock's
// hello, so it has to be there by then. A helper's connection waits in the backlog until xh_osk_listen serves it.
int xh_osk_bind(const char *session)
{
  if (!session || !*session) return -1;
  struct sockaddr_un addr = { .sun_family = AF_UNIX };
  const int len = snprintf(socket_path, sizeof socket_path, "%s/osk.sock", session);
  if (len < 0 || (size_t)len >= sizeof socket_path || (size_t)len >= sizeof addr.sun_path) return -1;
  strcpy(addr.sun_path, socket_path);
  unlink(socket_path);
  listen_fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  const mode_t old = umask(0177);                           // the file is created 0600
  const bool bound = listen_fd >= 0 && !bind(listen_fd, (struct sockaddr *)&addr, sizeof addr);
  umask(old);
  if (!bound || listen(listen_fd, 2)) {
    LOGE("input: asoft-osk: %s: %s", socket_path, strerror(errno));
    if (listen_fd >= 0) close(listen_fd);
    listen_fd = -1;
    return -1;
  }
  return 0;
}

int xh_osk_listen(const char *session)
{
  if (listen_fd < 0 && xh_osk_bind(session)) return -1;
  if (pipe2(wake, O_CLOEXEC | O_NONBLOCK) || pthread_create(&thread, NULL, link_main, NULL)) {
    LOGE("input: asoft-osk: %s: %s", socket_path, strerror(errno));
    if (listen_fd >= 0) close(listen_fd);
    listen_fd = -1;
    return -1;
  }
  started = true;
  LOGI("input: asoft-osk: listening on %s", socket_path);
  return 0;
}

static void link_stop(void)
{
  if (!started) {                                           // bound and never served (the boot failed)
    if (listen_fd >= 0) { close(listen_fd); unlink(socket_path); }
    listen_fd = -1;
    return;
  }
  started = false;
  if (write(wake[1], "q", 1) < 0) { /* the pipe is non-blocking; a full one still wakes */ }
  pthread_join(thread, NULL);
  close(listen_fd); close(wake[0]); close(wake[1]);
  listen_fd = wake[0] = wake[1] = -1;
  unlink(socket_path);
}
#else
int xh_osk_bind(const char *session) { (void)session; return -1; }
int xh_osk_listen(const char *session) { (void)session; return -1; }
static void link_stop(void) {}
#endif

void xh_osk_stop(void)
{
  link_stop();
  pthread_mutex_lock(&lock);
  __atomic_store_n(&on, false, __ATOMIC_RELEASE);
  holder = NULL;
  pthread_mutex_unlock(&lock);
}
