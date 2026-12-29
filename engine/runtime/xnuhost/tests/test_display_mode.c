// SPDX-License-Identifier: MIT
// The real display.c against a stand-in helper on the real socket: where the guest's mode comes from.
#define _GNU_SOURCE
#include "xnuhost.h"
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

struct message { char magic[4]; uint32_t a, b, c, d; };
static struct { char path[300]; uint32_t w, h, stride, format; off_t memfd_size; int ok; } helper;

static uint32_t report_w = 1440, report_h = 3120, report_hz = 120;
static int run_fast = -1;                       // the next run's render_fast; its UI scale is then checked too
static unsigned run_scale = 3;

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
  c.scale = 3; c.width = cw; c.height = ch; c.hz = chz; c.render_fast = run_fast;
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
  if (xh_display_ring_take(&t, 60) != -1 || ms_now() - t0 < 50) _exit(13);   // all three still shown
  // the second comes back with a signalled fence: free at once
  int fence = eventfd(1, 0);
  struct message r = { { 'X', 'H', 'D', 'R' }, shown_in[1], 3, 1, 0 };
  if (send_fd(sock, &r, fence)) _exit(14);
  close(fence);
  t0 = ms_now();
  if (xh_display_ring_take(&t, 1000) != 1 || t.slot != shown_in[1] + 1 || ms_now() - t0 > 500) _exit(15);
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
  report_w = 1440; report_h = 3120; report_hz = 120; run_fast = 0;
  CASE("render=full is the panel's size at @3x", "takeover", 0, 0, 0, 1440, 3120, 120, 5.0);
  run_fast = -1;
  r = ring_case(dir);
  printf("the helper's own buffers: %s (%d)\n", r ? "FAILED" : "ok", r);
  failures += r != 0;
  r = rgbx_case(dir);
  printf("the helper's buffers in R,G,B,A: %s (%d)\n", r ? "FAILED" : "ok", r);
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
