// SPDX-License-Identifier: MIT
// The real display.c against a stand-in helper on the real socket: where the guest's mode comes from.
#define _GNU_SOURCE
#include "xnuhost.h"
#include "vsynclock.h"
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

// display.c ends input.c's touch-to-frame measurement at each shown frame; input.c is not linked here.
void xh_input_frame_shown(void) {}
uint64_t xh_counter(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
uint64_t xh_counter_hz(void) { return 1000000000ull; }

struct message { char magic[4]; uint32_t a, b, c, d; };
static struct { char path[300]; uint32_t w, h, stride, format; off_t memfd_size; int ok; } helper;

static uint32_t report_w = 1440, report_h = 3120, report_hz = 120;
static int run_fast = -1;                       // the next run's render_fast; its UI scale is then checked too
static unsigned run_scale = 3;
static int run_displays;                        // the next run's product_displays (a foldable)
static const char *run_build = "";              // and its build
static unsigned run_inner_w = XH_INNER_WIDTH, run_inner_h = XH_INNER_HEIGHT;

static void *helper_main(void *arg)
{
  (void)arg;
  struct sockaddr_un addr = { .sun_family = AF_UNIX };
  strcpy(addr.sun_path, helper.path);
  int fd = socket(AF_UNIX, SOCK_SEQPACKET, 0);
  for (int i = 0; i < 300 && connect(fd, (struct sockaddr *)&addr, sizeof addr); i++) usleep(10000);
  struct message panel = { { 'X', 'H', 'D', 'P' }, report_w, report_h, report_hz, 0 }, hello;
  send(fd, &panel, sizeof panel, MSG_NOSIGNAL);
  char control[CMSG_SPACE(sizeof(int))];
  struct iovec iov = { &hello, sizeof hello };
  struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof control };
  if (recvmsg(fd, &msg, 0) == (ssize_t)sizeof hello && !memcmp(hello.magic, "XHD1", 4)) {
    int memfd;
    memcpy(&memfd, CMSG_DATA(CMSG_FIRSTHDR(&msg)), sizeof memfd);
    struct stat st;
    fstat(memfd, &st);
    helper.w = hello.a; helper.h = hello.b; helper.stride = hello.c; helper.format = hello.d; helper.memfd_size = st.st_size;
    helper.ok = 1;
  }
  return NULL;
}

// In a child: display.c's state is once per process. 0 when the frame, the hello and the time are as expected.
static int run(const char *dir, const char *mode, unsigned cw, unsigned ch, unsigned chz, unsigned w, unsigned h, unsigned hz, double most_seconds)
{
  pid_t child = fork();
  if (child) { int status = 1; waitpid(child, &status, 0); return WIFEXITED(status) ? WEXITSTATUS(status) : 99; }
  xh_config c;
  xh_config_defaults(&c);
  strcpy(c.mode, mode);
  strcpy(c.session, dir);
  c.scale = 3; c.width = cw; c.height = ch; c.hz = chz; c.render_fast = run_fast; c.product_displays = run_displays; strcpy(c.build, run_build);
  snprintf(helper.path, sizeof helper.path, "%s/display.sock", dir);
  pthread_t thread;
  pthread_create(&thread, NULL, helper_main, NULL);
  struct timespec t0, t1;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  unsigned gw = 0, gh = 0, ghz = 0;
  if (xh_display_init(&c, &gw, &gh, &ghz)) _exit(2);
  clock_gettime(CLOCK_MONOTONIC, &t1);
  if (gw != w || gh != h || ghz != hz) { fprintf(stderr, "guest %ux%u at %u\n", gw, gh, ghz); _exit(3); }
  if (c.scale != run_scale) { fprintf(stderr, "guest @%ux\n", c.scale); _exit(8); }
  unsigned iw = 0, ih = 0;
  xh_display_inner_size(&iw, &ih);
  if (iw != run_inner_w || ih != run_inner_h) { fprintf(stderr, "inner panel %ux%u\n", iw, ih); _exit(9); }
  if ((t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9 > most_seconds) _exit(4);
  pthread_join(thread, NULL);
  if (!helper.ok || helper.w != w || helper.h != h || helper.stride != w * 4 || helper.format != 1) _exit(5);
  if (helper.memfd_size != (off_t)((size_t)w * 4 * h)) _exit(6);       // what the guest's scanout has to fit: 17.97 MB at 1440x3120
  xh_display *d = xh_display_get();
  if (!d || d->width != w || d->height != h || d->stride != w * 4) _exit(7);
  _exit(0);
}

// ---- the helper's own buffers: the protocol against the real display.c ---------------------------------------------
static int send_fd(int sock, const struct message *m, int fd)
{
  char control[CMSG_SPACE(sizeof(int))];
  struct iovec iov = { (void *)m, sizeof *m };
  struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1 };
  if (fd >= 0) {
    memset(control, 0, sizeof control);
    msg.msg_control = control; msg.msg_controllen = sizeof control;
    struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET; cm->cmsg_type = SCM_RIGHTS; cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &fd, sizeof fd);
  }
  return sendmsg(sock, &msg, MSG_NOSIGNAL) == (ssize_t)sizeof *m ? 0 : -1;
}

static int recv_kind(int sock, const char *magic, struct message *m, int timeout_ms)   // skips flushes; 0 when one came
{
  for (;;) {
    struct pollfd p = { sock, POLLIN, 0 };
    if (poll(&p, 1, timeout_ms) != 1) return -1;
    if (recv(sock, m, sizeof *m, 0) != (ssize_t)sizeof *m) return -1;
    if (!memcmp(m->magic, magic, 4)) return 0;
  }
}

static uint64_t ms_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000; }

// In a child. 0 when: three buffers are taken (a refused fourth is ignored), each frame written lands in the buffer named
// by its show, all shown means none free, a release with a signalled fence frees one at once, one with an unsignalled
// fence after the fence's wait, the console's frame goes whole into a buffer, and a closed socket ends it all.
#define RW 64
#define RH 32
#define RSTRIDE (RW * 4 + 64)
static unsigned ring_free_calls;
static void ring_free_note(void *ctx) { (void)ctx; __atomic_add_fetch(&ring_free_calls, 1, __ATOMIC_SEQ_CST); }

static int ring_case(const char *dir)
{
  pid_t child = fork();
  if (child) { int status = 1; waitpid(child, &status, 0); return WIFEXITED(status) ? WEXITSTATUS(status) : 99; }
  xh_config c;
  xh_config_defaults(&c);
  strcpy(c.mode, "takeover");
  strcpy(c.session, dir);
  c.scale = 2; c.width = RW; c.height = RH; c.hz = 60;
  unsigned gw = 0, gh = 0, ghz = 0;
  if (xh_display_init(&c, &gw, &gh, &ghz) || gw != RW || gh != RH) _exit(2);
  xh_display none;
  if (xh_display_ring_take(&none, 10) != 0) _exit(3);                    // no helper yet: xnuhost's own frame
  struct sockaddr_un addr = { .sun_family = AF_UNIX };
  snprintf(addr.sun_path, sizeof addr.sun_path, "%s/display.sock", dir);
  int sock = socket(AF_UNIX, SOCK_SEQPACKET, 0);
  if (connect(sock, (struct sockaddr *)&addr, sizeof addr)) _exit(4);
  struct message m;
  if (recv_kind(sock, "XHD1", &m, 2000)) _exit(5);
  int mem[4];
  uint8_t *map[4];
  for (unsigned i = 0; i < 4; i++) {
    mem[i] = (int)syscall(SYS_memfd_create, "ring", 0u);
    if (ftruncate(mem[i], (off_t)RSTRIDE * RH)) _exit(6);
    map[i] = mmap(NULL, (size_t)RSTRIDE * RH, PROT_READ | PROT_WRITE, MAP_SHARED, mem[i], 0);
  }
  struct message wrong = { { 'X', 'H', 'D', 'B' }, 3, RW + 1, RH, RSTRIDE };          // not the frame's size: refused
  if (send_fd(sock, &wrong, mem[3])) _exit(7);
  for (unsigned i = 0; i < 3; i++) {
    struct message b = { { 'X', 'H', 'D', 'B' }, i, RW, RH, RSTRIDE };
    if (send_fd(sock, &b, mem[i])) _exit(7);
  }
  struct message go = { { 'X', 'H', 'D', 'G' }, 3, 0, 0, 0 };
  if (send_fd(sock, &go, -1) || recv_kind(sock, "XHDA", &m, 2000) || m.a != 3) _exit(8);
  // the frame shown so far (xnuhost's own, here still black) goes into a buffer at once; given back without a fence
  if (recv_kind(sock, "XHDS", &m, 2000) || m.b != 1 || m.a >= 3 || map[m.a][0] != 0) _exit(22);
  struct message back = { { 'X', 'H', 'D', 'R' }, m.a, 1, 0, 0 };
  if (send_fd(sock, &back, -1)) _exit(23);
  // three frames: each into a free buffer, named by its show
  unsigned shown_in[3];
  for (unsigned f = 0; f < 3; f++) {
    xh_display t;
    if (xh_display_ring_take(&t, 100) != 1 || t.width != RW || t.height != RH || t.stride != RSTRIDE || !t.slot) _exit(9);
    for (unsigned y = 0; y < RH; y++) memset(t.pixels + (size_t)y * t.stride, 0x40 + (int)f, RW * 4);
    xh_display_ring_show(&t, true);
    if (recv_kind(sock, "XHDS", &m, 2000) || m.b != f + 2 || m.a >= 3) _exit(10);
    shown_in[f] = m.a;
    if (map[m.a][0] != 0x40 + f || map[m.a][(size_t)(RH - 1) * RSTRIDE + RW * 4 - 1] != 0x40 + f || map[m.a][RW * 4] != 0) _exit(11);
  }
  if (shown_in[0] == shown_in[1] || shown_in[1] == shown_in[2] || shown_in[0] == shown_in[2]) _exit(12);
  xh_display t;
  uint64_t t0 = ms_now();
  xh_display_on_ring_free(ring_free_note, NULL);
  if (xh_display_ring_take(&t, 60) != -1 || ms_now() - t0 < 50) _exit(13);   // all three still shown
  if (__atomic_load_n(&ring_free_calls, __ATOMIC_SEQ_CST)) _exit(24);        // nothing came back yet
  // the second comes back with a signalled fence: free at once
  int fence = eventfd(1, 0);
  struct message r = { { 'X', 'H', 'D', 'R' }, shown_in[1], 3, 1, 0 };
  if (send_fd(sock, &r, fence)) _exit(14);
  close(fence);
  t0 = ms_now();
  if (xh_display_ring_take(&t, 1000) != 1 || t.slot != shown_in[1] + 1 || ms_now() - t0 > 500) _exit(15);
  if (__atomic_load_n(&ring_free_calls, __ATOMIC_SEQ_CST) != 1) _exit(25);   // told once, for the take that found none
  xh_display_ring_show(&t, false);                                             // given back unshown: free again
  if (xh_display_ring_take(&t, 100) != 1 || t.slot != shown_in[1] + 1) _exit(16);
  xh_display_ring_show(&t, true);
  if (recv_kind(sock, "XHDS", &m, 2000) || m.a != shown_in[1]) _exit(17);
  // the first comes back with a fence that never signals: written after the fence's wait (100 ms), not never
  fence = eventfd(0, 0);
  r = (struct message){ { 'X', 'H', 'D', 'R' }, shown_in[0], 1, 1, 0 };
  if (send_fd(sock, &r, fence)) _exit(18);
  t0 = ms_now();
  if (xh_display_ring_take(&t, 1000) != 1 || t.slot != shown_in[0] + 1 || ms_now() - t0 < 90) _exit(19);
  close(fence);
  // the console's frame (xnuhost's own) goes whole into the buffer taken
  xh_display *own = xh_display_get();
  xh_display_ring_show(&t, false);
  for (unsigned y = 0; y < RH; y++) memset(own->pixels + (size_t)y * own->stride, 0x77, RW * 4);
  xh_display_flush(1, 1, 2, 2);
  if (recv_kind(sock, "XHDS", &m, 2000) || m.a != shown_in[0] || map[m.a][0] != 0x77 || map[m.a][(size_t)(RH - 1) * RSTRIDE + RW * 4 - 1] != 0x77) _exit(20);
  // the helper goes: its buffers with it, xnuhost's own frame is the one again
  close(sock);
  for (int i = 0; i < 100 && xh_display_ring_take(&t, 10) != 0; i++) usleep(10000);
  if (xh_display_ring_take(&t, 10) != 0) _exit(21);
  _exit(0);
}

// In a child. 0 when: with pacing on xnuhost asks the helper for vsync times after its answer (XHDW, the panel's hz in b), names frames at
// once while it has none (unsynced), and with a grid a frame that comes 1 ms after another (a pair, in the same refresh) is held until the
// next refresh's window opens, not named with it.
static int64_t ns_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000000000ll + t.tv_nsec; }
static void sleep_until(int64_t t) { struct timespec s = { .tv_sec = (time_t)(t / 1000000000ll), .tv_nsec = (long)(t % 1000000000ll) }; while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &s, NULL) == EINTR) {} }
static int pacing_case(const char *dir)
{
  pid_t child = fork();
  if (child) { int status = 1; waitpid(child, &status, 0); return WIFEXITED(status) ? WEXITSTATUS(status) : 99; }
  xh_config c;
  xh_config_defaults(&c);
  strcpy(c.mode, "takeover");
  strcpy(c.session, dir);
  c.scale = 2; c.width = RW; c.height = RH; c.hz = 60;
  c.pacing = 1;
  unsigned gw = 0, gh = 0, ghz = 0;
  if (xh_display_init(&c, &gw, &gh, &ghz) || gw != RW || gh != RH) _exit(2);
  struct sockaddr_un addr = { .sun_family = AF_UNIX };
  snprintf(addr.sun_path, sizeof addr.sun_path, "%s/display.sock", dir);
  int sock = socket(AF_UNIX, SOCK_SEQPACKET, 0);
  if (connect(sock, (struct sockaddr *)&addr, sizeof addr)) _exit(3);
  struct message m;
  if (recv_kind(sock, "XHD1", &m, 2000)) _exit(4);
  int mem[3];
  for (unsigned i = 0; i < 3; i++) {
    mem[i] = (int)syscall(SYS_memfd_create, "ring", 0u);
    if (ftruncate(mem[i], (off_t)RSTRIDE * RH)) _exit(5);
    struct message b = { { 'X', 'H', 'D', 'B' }, i, RW, RH, RSTRIDE };
    if (send_fd(sock, &b, mem[i])) _exit(6);
  }
  struct message go = { { 'X', 'H', 'D', 'G' }, 3, 0, 0, 0 };
  if (send_fd(sock, &go, -1) || recv_kind(sock, "XHDA", &m, 2000) || m.a != 3) _exit(7);
  if (recv_kind(sock, "XHDW", &m, 2000) || m.a != 100 || m.b != 60) _exit(8);
  uint32_t seq = 0;
  // the frame shown so far, and a frame handed over with no grid yet: both named at once, and given back
  if (recv_kind(sock, "XHDS", &m, 2000)) _exit(9);
  struct message back = { { 'X', 'H', 'D', 'R' }, m.a, m.b, 0, 0 };
  if (send_fd(sock, &back, -1)) _exit(10);
  xh_display t;
  if (xh_display_ring_take(&t, 100) != 1) _exit(11);
  int64_t t0 = ns_now();
  xh_display_ring_show(&t, true);
  if (recv_kind(sock, "XHDS", &m, 2000) || ns_now() - t0 > 20000000ll) _exit(12);
  back = (struct message){ { 'X', 'H', 'D', 'R' }, m.a, m.b, 0, 0 };
  if (send_fd(sock, &back, -1)) _exit(13);
  // a grid: 60 Hz, a point every P ns from g0
  const int64_t P = 16666667, lead = 9000000, g0 = ns_now() + 200000000ll;
  for (unsigned i = 0; i < 4; i++) {
    int64_t at = g0 + (int64_t)i * 6 * P;
    struct message v = { { 'X', 'H', 'D', 'V' }, (uint32_t)at, (uint32_t)((uint64_t)at >> 32), 0, 0 };
    if (send_fd(sock, &v, -1)) _exit(14);
  }
  usleep(50000);
  // a pair in the middle of a window: slot k's window is (g0 + (k - 1) P - lead, g0 + k P - lead]; the frames come 8 ms before its end
  const int64_t k = 20, a_at = g0 + k * P - lead - 8000000ll;
  sleep_until(a_at);
  if (xh_display_ring_take(&t, 100) != 1) _exit(15);
  xh_display_ring_show(&t, true);
  int64_t a_sent = 0, b_sent = 0;
  xh_display b;
  sleep_until(a_at + 1000000ll);
  if (xh_display_ring_take(&b, 100) != 1) _exit(16);
  xh_display_ring_show(&b, true);
  if (recv_kind(sock, "XHDS", &m, 2000)) _exit(17);
  a_sent = ns_now();
  uint32_t a_idx = m.a, a_seq = m.b;
  if (recv_kind(sock, "XHDS", &m, 2000)) _exit(18);
  b_sent = ns_now();
  if (m.b != a_seq + 1) _exit(19);
  // the first is named within a few ms of its hand-over; the second waits for the next window (it opens at the deadline of slot k + 1 - 1 = k, plus 1 ms)
  const int64_t opens = g0 + k * P - lead + 1000000ll;
  if (a_sent - a_at > 6000000ll) _exit(20);
  if (b_sent < opens - 1000000ll || b_sent - a_sent < 4000000ll) _exit(21);
  if (b_sent > opens + 8000000ll) _exit(22);
  (void)a_idx;
  (void)seq;
  close(sock);
  _exit(0);
}

// In a child. 0 when: with the vsync lock on (pacing off) xnuhost asks for vsync times and present reports (XHDW, flags 1 in c),
// puts the page's address on the kernel's command line, writes a locked grid of the helper's period into that page once four
// vsync times span 300 ms (in the guest's ticks of the timebase set after the display started), takes present reports, and
// frees the page (flags 0) when the times stop for longer than the stale limit.
static int vsync_case(const char *dir)
{
  pid_t child = fork();
  if (child) { int status = 1; waitpid(child, &status, 0); return WIFEXITED(status) ? WEXITSTATUS(status) : 99; }
  xh_config c;
  xh_config_defaults(&c);
  strcpy(c.mode, "takeover");
  strcpy(c.session, dir);
  c.scale = 2; c.width = RW; c.height = RH; c.hz = 60;
  c.vsync_lock = true;
  c.vsync_stale_ms = 300;
  unsigned gw = 0, gh = 0, ghz = 0;
  if (xh_display_init(&c, &gw, &gh, &ghz) || gw != RW || gh != RH) _exit(2);
  char args[256] = "-v";
  if (xh_display_vsync_boot_args(args, sizeof args)) _exit(3);
  const char *at = strstr(args, " asoft-vsync=0x");
  if (!at) _exit(4);
  volatile struct xh_vsync_page *page = (volatile struct xh_vsync_page *)(uintptr_t)strtoull(at + 15, NULL, 16);
  if (page->magic != XH_VSYNC_MAGIC || page->version != XH_VSYNC_VERSION || page->flags) _exit(5);
  struct sockaddr_un addr = { .sun_family = AF_UNIX };
  snprintf(addr.sun_path, sizeof addr.sun_path, "%s/display.sock", dir);
  int sock = socket(AF_UNIX, SOCK_SEQPACKET, 0);
  if (connect(sock, (struct sockaddr *)&addr, sizeof addr)) _exit(6);
  struct message m;
  if (recv_kind(sock, "XHD1", &m, 2000)) _exit(7);
  for (unsigned i = 0; i < 3; i++) {
    int mem = (int)syscall(SYS_memfd_create, "ring", 0u);
    if (ftruncate(mem, (off_t)RSTRIDE * RH)) _exit(8);
    struct message b = { { 'X', 'H', 'D', 'B' }, i, RW, RH, RSTRIDE };
    if (send_fd(sock, &b, mem)) _exit(8);
  }
  struct message go = { { 'X', 'H', 'D', 'G' }, 3, 0, 0, 0 };
  if (send_fd(sock, &go, -1) || recv_kind(sock, "XHDA", &m, 2000) || m.a != 3) _exit(9);
  if (recv_kind(sock, "XHDW", &m, 2000) || m.a != 100 || m.b != 60 || m.c != 1) _exit(10);
  // main sets the guest's timebase after the display has started (on the S25: 24 MHz over the 19.2 MHz counter, 5/4): from
  // here the guest's clock is the test's ns clock x 5/4, and the page must be written in those ticks (run v-l1 wrote periods
  // in the counter's ticks, a rate taken once before the switch)
  g_timebase = (xh_timebase){ 5, 4 };
  // vsync times on a 60 Hz grid with the period given, 100 ms apart: locked after four
  const int64_t P = 16666667, g0 = ns_now() + 50000000ll, PT = P / 4 * 5 + P % 4 * 5 / 4;
  for (unsigned i = 0; i < 5; i++) {
    const int64_t t = g0 + (int64_t)i * 6 * P;
    struct message v = { { 'X', 'H', 'D', 'V' }, (uint32_t)t, (uint32_t)((uint64_t)t >> 32), (uint32_t)P, 0 };
    if (send_fd(sock, &v, -1)) _exit(11);
  }
  for (int i = 0; i < 100 && !(page->flags & XH_VSYNC_LOCKED); i++) usleep(5000);
  const uint64_t now = xh_timebase_ticks(g_timebase, (uint64_t)ns_now());
  if (!(page->flags & XH_VSYNC_LOCKED) || (page->seq & 1)) _exit(12);
  if (llabs((int64_t)(page->period_q32 >> 32) - PT) > 2) _exit(13);
  if (page->anchor > now || page->valid_until <= now || page->valid_until > now + 500000000ull) _exit(14);
  // a frame and its present report
  if (recv_kind(sock, "XHDS", &m, 2000)) _exit(15);                              // the frame shown so far
  xh_display t;
  struct message back = { { 'X', 'H', 'D', 'R' }, m.a, m.b, 0, 0 };
  if (send_fd(sock, &back, -1) || xh_display_ring_take(&t, 100) != 1) _exit(16);
  xh_display_ring_show(&t, true);
  if (recv_kind(sock, "XHDS", &m, 2000)) _exit(17);
  const int64_t shown_at = ns_now() + 12000000ll;
  struct message pr = { { 'X', 'H', 'D', 'T' }, m.b, (uint32_t)shown_at, (uint32_t)((uint64_t)shown_at >> 32), 9000000 };
  back = (struct message){ { 'X', 'H', 'D', 'R' }, m.a, m.b, 0, 0 };
  if (send_fd(sock, &pr, -1) || send_fd(sock, &back, -1)) _exit(18);
  // no vsync time for longer than the stale limit: the next hand-off frees the page
  usleep(400000);
  if (xh_display_ring_take(&t, 100) != 1) _exit(19);
  xh_display_ring_show(&t, true);
  if (recv_kind(sock, "XHDS", &m, 2000)) _exit(20);
  for (int i = 0; i < 100 && (page->flags & XH_VSYNC_LOCKED); i++) usleep(5000);   // written just after the show went out
  if (page->flags & XH_VSYNC_LOCKED) _exit(21);
  close(sock);
  _exit(0);
}

// In a child. 0 when: buffers sent as R,G,B,A (XH_BUFFER_RGBX in the index) get the frames in that byte order, buffers of
// two byte orders are refused together, and an index with a bit this xnuhost does not know is refused (as an older xnuhost
// refuses XH_BUFFER_RGBX: the helper then copies from the memfd).
static int rgbx_case(const char *dir)
{
  pid_t child = fork();
  if (child) { int status = 1; waitpid(child, &status, 0); return WIFEXITED(status) ? WEXITSTATUS(status) : 99; }
  xh_config c;
  xh_config_defaults(&c);
  strcpy(c.mode, "takeover");
  strcpy(c.session, dir);
  c.scale = 2; c.width = RW; c.height = RH; c.hz = 60;
  unsigned gw = 0, gh = 0, ghz = 0;
  if (xh_display_init(&c, &gw, &gh, &ghz) || gw != RW || gh != RH) _exit(2);
  struct sockaddr_un addr = { .sun_family = AF_UNIX };
  snprintf(addr.sun_path, sizeof addr.sun_path, "%s/display.sock", dir);
  int mem[2];
  uint8_t *map[2];
  for (unsigned i = 0; i < 2; i++) {
    mem[i] = (int)syscall(SYS_memfd_create, "ring", 0u);
    if (ftruncate(mem[i], (off_t)RSTRIDE * RH)) _exit(3);
    map[i] = mmap(NULL, (size_t)RSTRIDE * RH, PROT_READ | PROT_WRITE, MAP_SHARED, mem[i], 0);
  }
  struct message m;
  // two byte orders, then an unknown bit: refused (XHDA 0), nothing taken
  for (unsigned k = 0; k < 2; k++) {
    int sock = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    if (connect(sock, (struct sockaddr *)&addr, sizeof addr) || recv_kind(sock, "XHD1", &m, 2000)) _exit(4);
    for (unsigned i = 0; i < 2; i++) {
      uint32_t index = k == 0 ? (i ? i : i | XH_BUFFER_RGBX) : (i | 1u << 17);
      struct message b = { { 'X', 'H', 'D', 'B' }, index, RW, RH, RSTRIDE };
      if (send_fd(sock, &b, mem[i])) _exit(5);
    }
    struct message go = { { 'X', 'H', 'D', 'G' }, 2, 0, 0, 0 };
    if (send_fd(sock, &go, -1) || recv_kind(sock, "XHDA", &m, 2000) || m.a != 0) _exit(6 + (int)k);
    xh_display t;
    if (xh_display_ring_take(&t, 10) != 0) _exit(8);
    close(sock);
    usleep(50000);
  }
  // both R,G,B,A: taken; the console's frame (B,G,R,X) lands swapped
  int sock = socket(AF_UNIX, SOCK_SEQPACKET, 0);
  if (connect(sock, (struct sockaddr *)&addr, sizeof addr) || recv_kind(sock, "XHD1", &m, 2000)) _exit(9);
  xh_display *own = xh_display_get();
  for (unsigned y = 0; y < RH; y++) for (unsigned x = 0; x < RW; x++) {
    uint8_t *p = own->pixels + (size_t)y * own->stride + x * 4;
    p[0] = 0x11; p[1] = 0x22; p[2] = 0x33; p[3] = 0x44;
  }
  for (unsigned i = 0; i < 2; i++) {
    struct message b = { { 'X', 'H', 'D', 'B' }, i | XH_BUFFER_RGBX, RW, RH, RSTRIDE };
    if (send_fd(sock, &b, mem[i])) _exit(10);
  }
  struct message go = { { 'X', 'H', 'D', 'G' }, 2, 0, 0, 0 };
  if (send_fd(sock, &go, -1) || recv_kind(sock, "XHDA", &m, 2000) || m.a != 2) _exit(11);
  if (recv_kind(sock, "XHDS", &m, 2000) || m.a >= 2) _exit(12);
  const uint8_t *q = map[m.a], *last = map[m.a] + (size_t)(RH - 1) * RSTRIDE + (RW - 1) * 4;
  if (q[0] != 0x33 || q[1] != 0x22 || q[2] != 0x11 || q[3] != 0x44 || last[0] != 0x33 || last[2] != 0x11 || q[RW * 4] != 0) _exit(13);
  xh_display t;
  if (xh_display_ring_take(&t, 100) != 1 || !t.rgbx) _exit(14);
  xh_display_ring_show(&t, false);
  close(sock);
  _exit(0);
}

// ---- the second display: the helper's monitor report and display2.sock against the real display.c -----------------
// A stand-in helper reports the panel, then (when monitor_w is set) a monitor behind it, takes the first display's hello, and
// connects to display2.sock for the second one. In a child: the socket and the frame of the second display are checked, a flush
// is passed on, and a monitor-less run has neither the display nor the socket.
static uint32_t monitor_w, monitor_h, monitor_hz;
static struct { uint32_t w, h, stride; off_t memfd_size; int hello, flushes, flush_ok; } second;

static void *helper2_main(void *arg)
{
  (void)arg;
  struct sockaddr_un addr = { .sun_family = AF_UNIX };
  strcpy(addr.sun_path, helper.path);
  int fd = socket(AF_UNIX, SOCK_SEQPACKET, 0);
  for (int i = 0; i < 300 && connect(fd, (struct sockaddr *)&addr, sizeof addr); i++) usleep(10000);
  struct message panel = { { 'X', 'H', 'D', 'P' }, 1440, 3120, 120, 0 }, monitor = { { 'X', 'H', 'D', 'E' }, monitor_w, monitor_h, monitor_hz, 0 }, hello;
  send(fd, &panel, sizeof panel, MSG_NOSIGNAL);
  if (monitor_w) send(fd, &monitor, sizeof monitor, MSG_NOSIGNAL);
  char control[CMSG_SPACE(sizeof(int))];
  struct iovec iov = { &hello, sizeof hello };
  struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof control };
  if (recvmsg(fd, &msg, 0) != (ssize_t)sizeof hello) return NULL;          // the first display's hello (no monitor handling here)
  if (!monitor_w) return NULL;
  // the second display's socket: a connection that comes into the backlog before the frame exists is served once it does
  struct sockaddr_un addr2 = { .sun_family = AF_UNIX };
  char *slash = strrchr(helper.path, '/');
  snprintf(addr2.sun_path, sizeof addr2.sun_path, "%.*s/display2.sock", (int)(slash - helper.path), helper.path);
  int fd2 = socket(AF_UNIX, SOCK_SEQPACKET, 0);
  for (int i = 0; i < 300 && connect(fd2, (struct sockaddr *)&addr2, sizeof addr2); i++) usleep(10000);
  struct message hello2;
  memset(&hello2, 0, sizeof hello2);
  struct iovec iov2 = { &hello2, sizeof hello2 };
  struct msghdr msg2 = { .msg_iov = &iov2, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof control };
  if (recvmsg(fd2, &msg2, 0) == (ssize_t)sizeof hello2 && !memcmp(hello2.magic, "XHD1", 4)) {
    int memfd;
    memcpy(&memfd, CMSG_DATA(CMSG_FIRSTHDR(&msg2)), sizeof memfd);
    struct stat st;
    fstat(memfd, &st);
    second.w = hello2.a; second.h = hello2.b; second.stride = hello2.c; second.memfd_size = st.st_size; second.hello = 1;
    // the full flush that follows the hello, then the one the test makes
    struct message f;
    while (second.flushes < 2 && poll(&(struct pollfd){ fd2, POLLIN, 0 }, 1, 3000) == 1 && recv(fd2, &f, sizeof f, 0) == (ssize_t)sizeof f) {
      if (memcmp(f.magic, "XHDF", 4)) continue;
      if (second.flushes == 0 && f.a == 0 && f.b == 0 && f.c == second.w && f.d == second.h) second.flush_ok |= 1;
      if (second.flushes == 1 && f.a == 3 && f.b == 4 && f.c == 5 && f.d == 6) second.flush_ok |= 2;
      second.flushes++;
    }
  }
  return NULL;
}

static int display2_case(const char *dir, const char *key, const char *value, unsigned mw, unsigned mh, unsigned mhz, unsigned expect_w, unsigned expect_h)
{
  pid_t child = fork();
  if (child) { int status = 1; waitpid(child, &status, 0); return WIFEXITED(status) ? WEXITSTATUS(status) : 99; }
  monitor_w = mw; monitor_h = mh; monitor_hz = mhz;
  xh_config c;
  xh_config_defaults(&c);
  strcpy(c.mode, "takeover");
  strcpy(c.session, dir);
  c.scale = 3;
  if (key && xh_config_set(&c, key, value)) _exit(2);
  snprintf(helper.path, sizeof helper.path, "%s/display.sock", dir);
  pthread_t thread;
  pthread_create(&thread, NULL, helper2_main, NULL);
  unsigned gw = 0, gh = 0, ghz = 0;
  if (xh_display_init(&c, &gw, &gh, &ghz)) _exit(3);
  unsigned w2 = 0, h2 = 0, hz2 = 0;
  const bool on = xh_display2_mode(&w2, &h2, &hz2);
  char sock[400];
  snprintf(sock, sizeof sock, "%s/display2.sock", dir);
  struct stat st;
  if (!expect_w) {                                          // no second display: no frame, no socket
    if (on || xh_display2_get() || !stat(sock, &st)) _exit(4);
    pthread_join(thread, NULL);
    _exit(0);
  }
  if (!on || w2 != expect_w || h2 != expect_h || !xh_display2_get()) _exit(5);
  if (mw && !xh_display2_connected()) _exit(9);             // a monitor reported at the start: connected from the start
  xh_display *d2 = xh_display2_get();
  if (d2->width != expect_w || d2->height != expect_h || d2->stride != expect_w * 4 || !d2->pixels) _exit(6);
  for (int i = 0; i < 300 && second.flushes < 1; i++) usleep(10000);      // the helper has its hello and the full flush; the test's flush next
  d2->pixels[0] = 0x5a;
  xh_display2_flush(3, 4, 5, 6);
  for (int i = 0; i < 300 && second.flushes < 2; i++) usleep(10000);
  pthread_join(thread, NULL);
  if (!second.hello || second.w != expect_w || second.h != expect_h || second.stride != expect_w * 4 ||
      second.memfd_size != (off_t)((size_t)expect_w * 4 * expect_h)) _exit(7);
  _exit(second.flush_ok == 3 ? 0 : 8);
}

// In a child. 0 when: with display2=auto and no monitor at the start the second display exists all the same, 1920x1080 at 60 Hz and
// not connected; a helper on display2.sock that reports a monitor (XHDE) connects it and the change is told once, the same report
// again and a message it does not know change nothing, and its report of none (XHDU) disconnects it.
static unsigned display2_changes;
static void display2_changed(void *arg) { (void)arg; display2_changes++; }
static int hotplug_case(const char *dir)
{
  pid_t child = fork();
  if (child) { int status = 1; waitpid(child, &status, 0); return WIFEXITED(status) ? WEXITSTATUS(status) : 99; }
  monitor_w = monitor_h = monitor_hz = 0;
  xh_config c;
  xh_config_defaults(&c);
  strcpy(c.mode, "takeover");
  strcpy(c.session, dir);
  c.scale = 3;
  snprintf(helper.path, sizeof helper.path, "%s/display.sock", dir);
  pthread_t thread;
  pthread_create(&thread, NULL, helper2_main, NULL);                    // the panel's report, no monitor
  unsigned gw = 0, gh = 0, ghz = 0, w2 = 0, h2 = 0, hz2 = 0;
  if (xh_display_init(&c, &gw, &gh, &ghz)) _exit(2);
  pthread_join(thread, NULL);
  if (!xh_display2_mode(&w2, &h2, &hz2) || w2 != 1920 || h2 != 1080 || hz2 != 60 || !xh_display2_get() || xh_display2_connected()) _exit(3);
  xh_display2_on_change(display2_changed, NULL);
  struct sockaddr_un addr = { .sun_family = AF_UNIX };
  snprintf(addr.sun_path, sizeof addr.sun_path, "%s/display2.sock", dir);
  int fd = socket(AF_UNIX, SOCK_SEQPACKET, 0);
  struct message m;
  if (connect(fd, (struct sockaddr *)&addr, sizeof addr) || recv_kind(fd, "XHD1", &m, 2000) || m.a != 1920 || m.b != 1080) _exit(4);
  struct message plug = { { 'X', 'H', 'D', 'E' }, 2560, 1440, 60, 0 }, pull = { { 'X', 'H', 'D', 'U' }, 0, 0, 0, 0 }, other = { { 'X', 'H', 'D', 'Q' }, 1, 2, 3, 4 };
  send(fd, &plug, sizeof plug, MSG_NOSIGNAL);
  for (int i = 0; i < 200 && !xh_display2_connected(); i++) usleep(10000);
  if (!xh_display2_connected() || display2_changes != 1) _exit(5);
  send(fd, &plug, sizeof plug, MSG_NOSIGNAL);
  send(fd, &other, sizeof other, MSG_NOSIGNAL);
  usleep(200000);
  if (!xh_display2_connected() || display2_changes != 1) _exit(6);
  send(fd, &pull, sizeof pull, MSG_NOSIGNAL);
  for (int i = 0; i < 200 && xh_display2_connected(); i++) usleep(10000);
  if (xh_display2_connected() || display2_changes != 2) _exit(7);
  _exit(0);
}

// In a child. 0 when: a second helper that connects makes xnuhost tell the first one to leave (XHDX, before its socket
// ends), so that the first does not connect again and put itself in front of the second.
static int leave_case(const char *dir)
{
  pid_t child = fork();
  if (child) { int status = 1; waitpid(child, &status, 0); return WIFEXITED(status) ? WEXITSTATUS(status) : 99; }
  xh_config c;
  xh_config_defaults(&c);
  strcpy(c.mode, "takeover");
  strcpy(c.session, dir);
  c.scale = 2; c.width = RW; c.height = RH; c.hz = 60;
  unsigned gw = 0, gh = 0, ghz = 0;
  if (xh_display_init(&c, &gw, &gh, &ghz) || gw != RW || gh != RH) _exit(2);
  struct sockaddr_un addr = { .sun_family = AF_UNIX };
  snprintf(addr.sun_path, sizeof addr.sun_path, "%s/display.sock", dir);
  int first = socket(AF_UNIX, SOCK_SEQPACKET, 0), second = socket(AF_UNIX, SOCK_SEQPACKET, 0);
  struct message m;
  if (connect(first, (struct sockaddr *)&addr, sizeof addr) || recv_kind(first, "XHD1", &m, 2000)) _exit(3);
  if (connect(second, (struct sockaddr *)&addr, sizeof addr) || recv_kind(second, "XHD1", &m, 2000)) _exit(4);
  if (recv_kind(first, "XHDX", &m, 2000)) _exit(5);                      // told to leave, before the socket ends
  struct pollfd p = { first, POLLIN, 0 };
  if (poll(&p, 1, 2000) != 1 || recv(first, &m, sizeof m, 0) != 0) _exit(6);   // and then it is closed
  p.fd = second;
  if (poll(&p, 1, 300) == 1 && recv(second, &m, sizeof m, MSG_DONTWAIT) == (ssize_t)sizeof m && !memcmp(m.magic, "XHDX", 4)) _exit(7);   // the newest is not told
  _exit(0);
}

// In a child. 0 when: closing the display (a stop) ends the connected helper's socket at once, so it reads EOF within 2 s and
// is not told to leave (XHDX is for a superseded helper; this one connects again after a restart in place).
static int close_case(const char *dir)
{
  pid_t child = fork();
  if (child) { int status = 1; waitpid(child, &status, 0); return WIFEXITED(status) ? WEXITSTATUS(status) : 99; }
  xh_config c;
  xh_config_defaults(&c);
  strcpy(c.mode, "takeover");
  strcpy(c.session, dir);
  c.scale = 2; c.width = RW; c.height = RH; c.hz = 60;
  unsigned gw = 0, gh = 0, ghz = 0;
  if (xh_display_init(&c, &gw, &gh, &ghz) || gw != RW || gh != RH) _exit(2);
  struct sockaddr_un addr = { .sun_family = AF_UNIX };
  snprintf(addr.sun_path, sizeof addr.sun_path, "%s/display.sock", dir);
  int sock = socket(AF_UNIX, SOCK_SEQPACKET, 0);
  struct message m;
  if (connect(sock, (struct sockaddr *)&addr, sizeof addr) || recv_kind(sock, "XHD1", &m, 2000)) _exit(3);
  if (recv_kind(sock, "XHDF", &m, 2000)) _exit(6);                       // the first flush: the helper is the active one now
  xh_display_close();
  uint64_t start = ms_now();
  for (;;) {
    struct pollfd p = { sock, POLLIN, 0 };
    if (poll(&p, 1, 2000) != 1) _exit(4);                                // no EOF within 2 s
    ssize_t n = recv(sock, &m, sizeof m, 0);
    if (n == 0) break;
    if (n != (ssize_t)sizeof m || !memcmp(m.magic, "XHDX", 4)) _exit(5);
    if (ms_now() - start > 2000) _exit(4);
  }
  _exit(0);
}

// The frame counter (display-fps): the statistics of a second, and a run that writes frames.csv.
static int fps_stats_case(void)
{
  uint64_t a[100];
  for (unsigned i = 0; i < 100; i++) a[i] = 8000 + i;                  // 8000..8099, in order
  a[0] = 30000;                                                        // one hitch (shuffled out of place on purpose)
  xh_fps_stat s;
  xh_fps_stats(a, 100, &s);                                            // sorted: 8001..8099, 30000
  uint64_t sum = 30000; for (unsigned i = 1; i < 100; i++) sum += 8000 + i;
  if (s.min != 8001 || s.max != 30000 || s.mean != (sum + 50) / 100 || s.p99 != 8099) return 1;   // p99 = the 99th of 100
  uint64_t b[3] = { 9000, 1000, 5000 };
  xh_fps_stats(b, 3, &s);
  if (s.min != 1000 || s.max != 9000 || s.mean != 5000 || s.p99 != 9000) return 2;                // ceil(2.97) = the 3rd
  uint64_t c[1] = { 8333 };
  xh_fps_stats(c, 1, &s);
  if (s.min != 8333 || s.max != 8333 || s.mean != 8333 || s.p99 != 8333) return 3;
  xh_fps_stats(c, 0, &s);
  return s.min || s.max || s.mean || s.p99 ? 4 : 0;
}

static int fps_file_case(const char *dir)
{
  pid_t child = fork();
  if (child) { int status = 1; waitpid(child, &status, 0); return WIFEXITED(status) ? WEXITSTATUS(status) : 99; }
  char path[400];
  snprintf(path, sizeof path, "%s/frames.csv", dir);
  FILE *old = fopen(path, "w");                                        // a file of an earlier session: truncated at the start
  if (!old) _exit(2);
  fputs("1,2\n3,4\n", old);
  fclose(old);
  xh_config c;
  xh_config_defaults(&c);
  strcpy(c.mode, "bench");
  strcpy(c.session, dir);
  strcpy(c.display, "shm");
  c.width = 64; c.height = 64; c.hz = 60;
  if (xh_config_set(&c, "display-fps", "1")) _exit(3);
  unsigned w, h, hz;
  if (xh_display_init(&c, &w, &h, &hz)) _exit(4);
  for (unsigned i = 0; i < 5; i++) { xh_display_flush(0, 0, 4, 4); usleep(20000); }
  sleep(3);                                                            // the counter writes a second after the frames
  FILE *f = fopen(path, "r");
  if (!f) _exit(5);
  unsigned n = 0, bad = 0;
  unsigned long long t, dt, last = 0;
  while (fscanf(f, "%llu,%llu", &t, &dt) == 2) {
    if (n == 0 ? dt != 0 : (dt < 15000 || dt > 200000 || t - last != dt)) bad++;   // 20 ms apart, give or take
    last = t; n++;
  }
  fclose(f);
  _exit(n == 5 && !bad ? 0 : 6);
}

// A foldable (fold.c, the real one): the output is the lit panel's frame. In a child, 0 when: the hello is the cover's; the
// other panel's lighting ends the socket with no leave message, and the next hello is the inner one's with a frame of its size;
// buffers are taken in the new size and no longer once the panel is dark again.
void xh_virtio_input_event(xh_virtio *dev, uint16_t type, uint16_t code, int32_t value) { (void)dev; (void)type; (void)code; (void)value; }
void xh_virtio_input_set_abs(xh_virtio *dev, unsigned axis, int32_t min, int32_t max, int32_t res) { (void)dev; (void)axis; (void)min; (void)max; (void)res; }

static int fold_hello(const char *dir, struct message *hello, off_t *bytes)
{
  struct sockaddr_un addr = { .sun_family = AF_UNIX };
  snprintf(addr.sun_path, sizeof addr.sun_path, "%s/display.sock", dir);
  int sock = socket(AF_UNIX, SOCK_SEQPACKET, 0);
  if (connect(sock, (struct sockaddr *)&addr, sizeof addr)) return -1;
  char control[CMSG_SPACE(sizeof(int))];
  struct iovec iov = { hello, sizeof *hello };
  struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof control };
  if (recvmsg(sock, &msg, 0) != (ssize_t)sizeof *hello || memcmp(hello->magic, "XHD1", 4)) return -1;
  int memfd;
  memcpy(&memfd, CMSG_DATA(CMSG_FIRSTHDR(&msg)), sizeof memfd);
  struct stat st;
  fstat(memfd, &st);
  *bytes = st.st_size;
  close(memfd);
  return sock;
}

static int fold_buffers(int sock, unsigned w, unsigned h)
{
  struct message m;
  for (unsigned i = 0; i < 3; i++) {
    int fd = memfd_create("buffer", 0);
    if (ftruncate(fd, (off_t)w * 4 * h)) return -1;
    const struct message b = { { 'X', 'H', 'D', 'B' }, i, w, h, w * 4 };
    if (send_fd(sock, &b, fd)) return -1;
    close(fd);
  }
  const struct message ready = { { 'X', 'H', 'D', 'G' }, 3, 0, 0, 0 };
  if (send_fd(sock, &ready, -1) || recv_kind(sock, "XHDA", &m, 2000)) return -1;
  return m.a == 3 ? 0 : -1;
}

static int fold_case(const char *dir)
{
  pid_t child = fork();
  if (child) { int status = 1; waitpid(child, &status, 0); return WIFEXITED(status) ? WEXITSTATUS(status) : 99; }
  xh_config c;
  xh_config_defaults(&c);
  strcpy(c.mode, "takeover");
  strcpy(c.session, dir);
  c.scale = 3; c.width = 1398; c.height = 2034; c.hz = 120; c.product_displays = 2;
  unsigned gw = 0, gh = 0, ghz = 0, w2 = 0, h2 = 0, hz2 = 0;
  xh_fold_start(0);
  if (xh_display_init(&c, &gw, &gh, &ghz) || gw != 1398 || gh != 2034) _exit(2);
  if (!xh_display2_mode(&w2, &h2, &hz2) || w2 != 2007 || h2 != 2853 || hz2 != 120 || !xh_display2_connected()) _exit(3);
  char path[600];
  snprintf(path, sizeof path, "%s/display2.sock", dir);
  if (!access(path, F_OK)) _exit(4);                              // one output
  struct message hello, m;
  off_t bytes;
  int sock = fold_hello(dir, &hello, &bytes);
  if (sock < 0 || hello.a != 1398 || hello.b != 2034 || bytes != (off_t)1398 * 4 * 2034) _exit(5);
  if (fold_buffers(sock, 1398, 2034)) _exit(6);
  xh_display t;
  usleep(100000);
  if (xh_display_ring_take(&t, 200) != 1 || t.width != 1398 || t.height != 2034) _exit(7);
  xh_fold_drawn(0);
  xh_fold_angle(18000);
  if (xh_display_get()->width != 1398) _exit(8);                  // nothing drawn on the inner panel yet
  xh_fold_drawn(1);                                               // while a buffer of the cover's is being written
  if (xh_fold_lit() != 1 || xh_display_get()->width != 2007 || xh_display_get()->height != 2853) _exit(9);
  xh_display other;
  if (xh_display_ring_take(&other, 200) != 0) _exit(10);          // the cover's buffers take nothing any more
  memset(t.pixels, 1, (size_t)t.stride * t.height);
  xh_display_ring_show(&t, true);
  if (!recv_kind(sock, "XHDX", &m, 1000)) _exit(11);              // ended, and not told to stay away
  // the helper connects again
  int next = fold_hello(dir, &hello, &bytes);
  if (next < 0 || hello.a != 2007 || hello.b != 2853 || hello.c != 2007 * 4 || bytes != (off_t)2007 * 4 * 2853) _exit(12);
  if (fold_buffers(next, 2007, 2853)) _exit(13);
  close(sock);
  usleep(100000);
  if (xh_display_ring_take(&t, 200) != 1 || t.width != 2007 || t.height != 2853) _exit(14);
  xh_display_ring_show(&t, true);
  if (recv_kind(next, "XHDS", &m, 1000)) _exit(15);
  xh_display2_flush(0, 0, 2007, 2853);                            // the inner panel's flushes go to the one output
  if (recv_kind(next, "XHDS", &m, 1000)) _exit(16);
  xh_fold_angle(0);
  if (xh_display_get()->width != 1398 || xh_display_ring_take(&t, 50) != 0) _exit(17);
  _exit(0);
}

int main(void)
{
  char dir[] = "/tmp/xnuhost-display-XXXXXX";
  if (!mkdtemp(dir)) return 2;
  xh_log_open(NULL, XH_LOG_ERROR);
  int failures = 0, r;
#define CASE(name, ...) do { r = run(dir, __VA_ARGS__); printf("%s: %s (%d)\n", name, r ? "FAILED" : "ok", r); failures += r != 0; } while (0)
  CASE("a session takes the helper's report", "takeover", 0, 0, 0, 1440, 3120, 120, 5.0);
  report_w = 1260; report_h = 2800; report_hz = 90;                      // not the default: only the report can give this
  CASE("another panel's report is the guest's mode", "takeover", 0, 0, 0, 1260, 2800, 90, 5.0);
  report_w = 1440; report_h = 3120; report_hz = 120;
  CASE("a configured mode wins, without waiting", "takeover", 1080, 2340, 60, 1080, 2340, 60, 1.0);
  CASE("a bench run assumes the S24 Ultra's, without waiting", "bench", 0, 0, 0, 1440, 3120, 120, 1.0);
  run_fast = 1; run_scale = 2;                                           // render=fast: two thirds at @2x
  CASE("render=fast draws two thirds of the helper's report at @2x", "takeover", 0, 0, 0, 960, 2080, 120, 5.0);
  CASE("render=fast takes two thirds of a configured mode too", "takeover", 1080, 2340, 60, 720, 1560, 60, 1.0);
  report_w = 1260; report_h = 2800; report_hz = 90; run_scale = 3;    // 2800 is not three thirds: as it is
  CASE("render=fast leaves a frame without thirds at @3x", "takeover", 0, 0, 0, 1260, 2800, 90, 5.0);
  run_displays = 1;                                                      // iOS knows the Duo's panels by their widths: only a build with the fixups for it
  CASE("render=fast is not for a foldable of an unknown build", "takeover", 1398, 2034, 60, 1398, 2034, 60, 1.0);
  run_build = "24A446";
  CASE("render=fast is not for a foldable of another build", "takeover", 1398, 2034, 60, 1398, 2034, 60, 1.0);
  run_build = "24C69"; run_scale = 2; run_inner_w = 1338; run_inner_h = 1902;
  CASE("render=fast draws two thirds of both of the Duo's panels at @2x", "takeover", 1398, 2034, 60, 932, 1356, 60, 1.0);
  run_fast = 0; run_scale = 3; run_inner_w = XH_INNER_WIDTH; run_inner_h = XH_INNER_HEIGHT;
  CASE("render=full keeps both of the Duo's panels whole", "takeover", 1398, 2034, 60, 1398, 2034, 60, 1.0);
  run_displays = 0; run_build = "";
  report_w = 1440; report_h = 3120; report_hz = 120; run_fast = 0;
  CASE("render=full is the panel's size at @3x", "takeover", 0, 0, 0, 1440, 3120, 120, 5.0);
  run_fast = -1;
  r = ring_case(dir);
  r = fold_case(dir);
  printf("the helper's own buffers: %s (%d)\n", r ? "FAILED" : "ok", r);
  failures += r != 0;
  r = pacing_case(dir);
  printf("frame pacing: vsync times asked for, a pair held one refresh: %s (%d)\n", r ? "FAILED" : "ok", r);
  failures += r != 0;
  r = vsync_case(dir);
  printf("vsync lock: times and presents asked for, the kernel's page locked and freed again: %s (%d)\n", r ? "FAILED" : "ok", r);
  failures += r != 0;
  r = rgbx_case(dir);
  printf("the helper's buffers in R,G,B,A: %s (%d)\n", r ? "FAILED" : "ok", r);
  failures += r != 0;
  r = hotplug_case(dir);
  printf("no monitor at the start: the second display is there, not connected, and the helper's reports plug one in and pull it: %s (%d)\n", r ? "FAILED" : "ok", r);
  failures += r != 0;
  r = display2_case(dir, "display2", "off", 0, 0, 0, 0, 0);
  printf("display2=off and no monitor: no second display and no socket for it: %s (%d)\n", r ? "FAILED" : "ok", r);
  failures += r != 0;
  r = display2_case(dir, NULL, NULL, 1920, 1080, 60, 1920, 1080);
  printf("a reported monitor is a second display: its hello, memfd and flush on display2.sock: %s (%d)\n", r ? "FAILED" : "ok", r);
  failures += r != 0;
  r = display2_case(dir, NULL, NULL, 3840, 2160, 60, 1920, 1080);
  printf("a 4K monitor is drawn at 1920x1080: %s (%d)\n", r ? "FAILED" : "ok", r);
  failures += r != 0;
  r = display2_case(dir, "display2", "off", 1920, 1080, 60, 0, 0);
  printf("display2=off: none although a monitor is reported: %s (%d)\n", r ? "FAILED" : "ok", r);
  failures += r != 0;
  r = leave_case(dir);
  printf("a superseded helper is told to leave: %s (%d)\n", r ? "FAILED" : "ok", r);
  failures += r != 0;
  r = close_case(dir);
  printf("closing the display ends the helper's socket at once: %s (%d)\n", r ? "FAILED" : "ok", r);
  failures += r != 0;
  r = fps_stats_case();
  printf("the frame counter's statistics: %s (%d)\n", r ? "FAILED" : "ok", r);
  failures += r != 0;
  r = fps_file_case(dir);
  printf("the frame counter writes frames.csv, truncated at the start: %s (%d)\n", r ? "FAILED" : "ok", r);
  failures += r != 0;
  char command[100];
  snprintf(command, sizeof command, "rm -rf %s", dir);
  if (system(command)) failures++;
  printf("display mode tests: %d failed\n", failures);
  return failures != 0;
}
