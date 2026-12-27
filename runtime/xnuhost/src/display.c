// SPDX-License-Identifier: MIT
// Where the guest's frames go. Three back ends (docs/booter.md, "Display and input"):
//   shm   The frame lives in a memfd. A display helper connects to <session>/display.sock, receives
//         the memfd and the geometry, and is told of every changed rectangle. In a OneOS takeover
//         session One UI's surfaceflinger and composer keep running and hold the panel, so a root
//         SurfaceControl layer (OneOS's boot-status helper pattern) is the only way to the glass;
//         the helper owns that layer and copies from the memfd. This is the default.
//   drm   Direct KMS scanout of a dumb buffer on /dev/dri/card0, for a session in which
//         surfaceflinger and the composer are stopped (xnuhost is then the DRM master).
//   none  The frame is kept in memory only (tests, headless bring-up).
#define _GNU_SOURCE
#include "xnuhost.h"
#include "pacing.h"
#include "vsynclock.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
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

static xh_display display, display2;
// The second display ("the second display" below)
static int shm2_fd = -1, listen2_fd = -1, client2_fd = -1;
static pthread_mutex_t client2_lock = PTHREAD_MUTEX_INITIALIZER;
static char socket2_path[600];
static xh_panel_mode monitor_report, display2_mode;
static bool monitor_reported, display2_on;
static _Atomic bool display2_connected;              // a monitor is on the second display now (the helper says so on display2.sock)
static void (*display2_changed)(void *);
static void *display2_changed_arg;
static void shm2_listen(const xh_config *c);
// The frame on display.sock: the display's, or a foldable's lit panel (fold.c). The two frames themselves never change once
// made, so whoever holds one while the other is lit still has valid memory.
static xh_display *_Atomic lit = &display;
static enum { BACK_NONE, BACK_SHM, BACK_DRM } backend;

xh_display *xh_display_get(void) { xh_display *frame = lit; return frame->pixels ? frame : NULL; }

// ---- shm ----------------------------------------------------------------------------------------
// Wire format, little-endian, one SOCK_SEQPACKET message each:
//   hello  { "XHD1", u32 width, u32 height, u32 stride, u32 format = 1 (B,G,R,X bytes) } + the memfd (SCM_RIGHTS)
//   flush  { "XHDF", u32 x, u32 y, u32 w, u32 h }
//   turn   { "XHDO", u32 rotation (Surface.ROTATION_*: 1 = 90, 2 = 180, 3 = 270), 0, 0, 0 }   straight after the hello, only
//          with rotate= set: the frame lies across the panel and the helper turns the display's projection by that much
//          (a helper without it ignores the message, as any it does not know, and shows the frame letterboxed)
//   leave  { "XHDX", 0, 0, 0, 0 }   a newer helper connected: this one's socket is closed next, and it must not connect again
// and from the helper, once, straight after it connects, whatever xnuhost does with it:
//   panel  { "XHDP", u32 width, u32 height, u32 hz, u32 0 }   the mode surfaceflinger runs the panel in
//   monitor { "XHDE", u32 width, u32 height, u32 hz, u32 0 }  only with a monitor on the phone's USB-C port, straight after the panel report:
//          the mode it runs in. The second display (virtio-gpu scanout 1) then has that mode and starts connected: see "the second display" below
struct shm_message { char magic[4]; uint32_t a, b, c, d; };
static int shm_fd = -1, listen_fd = -1, client_fd = -1, first_client = -1;
static unsigned display_rotation;                    // rotate= / 90
static pthread_mutex_t client_lock = PTHREAD_MUTEX_INITIALIZER;
static char socket_path[600];

// ---- the helper's buffers -----------------------------------------------------------------------
// A helper that shows Android buffers itself, with no copy of its own (2026-11-17: the memfd's frame was copied twice, here
// from the guest's pages and in the helper into its layer's buffer), sends after the hello:
//   buffer  { "XHDB", u32 index, u32 width, u32 height, u32 stride (bytes) } + the buffer's dma-buf (SCM_RIGHTS), up to XH_RING
//           index | XH_BUFFER_RGBX: the buffer is R,G,B,A in memory, and frames are written into it in that order (an
//           xnuhost from before this refuses such an index: the helper then copies from the memfd, as with any refusal)
//   ready   { "XHDG", u32 count, 0, 0, 0 }   every buffer in one byte order
// and is answered { "XHDA", u32 count (0: refused), 0, 0, 0 }. From then on a frame is written whole into a free buffer
// (virtio_gpu.c's flush, or the console's frame copied from the memfd) and named instead of a flush:
//   show    { "XHDS", u32 index, u32 sequence, 0, 0 }
// and the helper gives each buffer back when surfaceflinger no longer reads it:
//   release { "XHDR", u32 index, u32 sequence, u32 1 when its release fence comes with it, 0 } + that fence (SCM_RIGHTS)
// With asoft-pacing or asoft-vsync-lock on, xnuhost asks the helper for the panel's vsync times after its answer, and the helper sends them:
//   want    { "XHDW", u32 interval ms (100), u32 hz of the panel (the helper may vote that rate for its layer), u32 flags, 0 }
//           flags 1 (asoft-vsync-lock): also report every frame's present time (XHDT)
//   vsync   { "XHDV", u32 low, u32 high of a panel present time (CLOCK_MONOTONIC ns, from Choreographer's frame timeline), u32 period ns hint, u32 0 }
//   present { "XHDT", u32 sequence (of its XHDS), u32 low, u32 high of the time it was presented (CLOCK_MONOTONIC ns, the present
//           fence's signal time; 0: not latched, replaced before surfaceflinger took it), u32 ns between surfaceflinger's latch and
//           that present (0xffffffff: not known) }
// A helper that does not know XHDW ignores it and sends none: xnuhost then names every frame at once (and the vsync lock stays free).
// A buffer is written again only after its fence has signalled. The buffers belong to the helper's socket: when it closes
// (the helper ended, or a newer one connected) they are unmapped once no frame is being written into them.
#define XH_RING 4
#define RING_FENCE_MS 100                           // a release fence that never signals: write anyway (a torn frame, not none)
static struct {
  pthread_mutex_t lock;
  pthread_cond_t freed;                             // a buffer came back, or a write ended
  bool on;
  int fd;                                           // the socket the buffers came on
  const xh_display *frame;                          // the frame they were made for (a foldable's lit panel at that moment)
  unsigned count;
  uint32_t seq;
  struct { int dmabuf, fence; uint8_t *map; size_t bytes; unsigned stride; bool busy, writing, rgbx; uint64_t back, written; } b[XH_RING];
  uint64_t shown, released, waited_us, late_fences, none_free, finish_us;
  // A frame found no free buffer (`missed`): the next release tells the owner of on_free, so that the newest frame is not
  // lost. How long the helper (surfaceflinger behind it) keeps a buffer after the next frame was named (`lag`): a buffer
  // on an idle screen is rightly held for as long as nothing replaces it, so the time since its own show says nothing.
  bool missed;
  uint64_t sent_us[8], lag_n, lag_sum, lag_max, none_said_us;
  void (*on_free)(void *);
  void *on_free_ctx;
} ring = { .lock = PTHREAD_MUTEX_INITIALIZER, .freed = PTHREAD_COND_INITIALIZER, .fd = -1,
            .b = { [0 ... XH_RING - 1] = { .dmabuf = -1, .fence = -1 } } };

// ---- frame pacing (asoft-pacing; pacing.h) ---------------------------------------------------------------------------------
// A frame that has been written and cleaned is not named to the helper at once but handed to the pacer (under ring.lock), which
// says when to send it; a thread of its own sends the held ones when they are due. Off: finish_show names the frame itself.
static struct {
  bool on;                                          // set once at the start
  xh_pace p;                                        // under ring.lock
  pthread_cond_t cv;                                // CLOCK_MONOTONIC: the pacer thread's wait for the next due frame
  unsigned hz;
  uint64_t vsyncs;                                  // the helper's anchors received
  bool noted_silent;
} pacing;

// ---- the guest's tick on the panel's vsync (asoft-vsync-lock; vsynclock.h) --------------------------------------------------
// The helper's vsync times and present reports, and the hand-off of each frame (present_locked), go to the lock's logic under
// ring.lock; after each vsync time the grid is written into the page the guest kernel reads at every tick. The page's address
// is on the kernel's command line (xh_display_vsync_boot_args); a kernel without the asoft-vsync patch never reads it.
static struct {
  bool on;                                          // set once at the start
  xh_vlock v;                                       // under ring.lock
  uint64_t ticks_hz;                                // the guest's mach_absolute_time rate
  uint64_t vsyncs, presents;
  bool noted_first;
} vsync;
static struct xh_vsync_page vsync_page __attribute__((aligned(256)));

#ifndef DMA_BUF_IOCTL_SYNC
struct dma_buf_sync { uint64_t flags; };
#define DMA_BUF_SYNC_WRITE (2 << 0)
#define DMA_BUF_SYNC_START (0 << 2)
#define DMA_BUF_SYNC_END (1 << 2)
#define DMA_BUF_IOCTL_SYNC _IOW('b', 0, struct dma_buf_sync)
#endif

static uint64_t now_us(void)
{
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

static int64_t now_ns64(void)
{
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (int64_t)t.tv_sec * 1000000000ll + t.tv_nsec;
}

// ---- the frame counter, on request (display-fps) ----------------------------------------------------------------------
// With display-fps=1 in xnuhost.conf (or XNUHOST_DISPLAY_FPS=1 in the environment) every frame handed over to be shown is
// timed: the guest frame's hand-over is the end of virtio_gpu.c's flush copy (xh_display_ring_show with shown true, or
// xh_display_flush on the other paths), one per guest frame. A thread of its own wakes once a second, prints
//   display: fps: N frames in 1 s; frame time min A / mean B / p99 C / max D us
// for each second in which a frame came (and once for the first second after the last one: 0 frames) and appends the
// frames of that second to <session>/frames.csv as `t_us,dt_us` (CLOCK_MONOTONIC; dt 0 for the first frame ever). The
// display thread does one clock read and a locked store a frame; the file is the counter thread's. Off: one branch.
#define FPS_WINDOW 8192u                            // frames kept per second (more are counted, not recorded)
#define FPS_CSV_MAX 2000000u                        // lines in frames.csv
typedef struct { uint64_t t, dt; } fps_rec;
static struct {
  bool on, started;
  pthread_mutex_t lock;
  fps_rec rec[2][FPS_WINDOW];                       // the second being filled, and the one being written out
  unsigned cur, n;                                  // the filled one; its records
  uint64_t count, last, first;                      // frames this second; the last frame's time; the first frame's
  FILE *csv;
  unsigned lines;
} fps = { .lock = PTHREAD_MUTEX_INITIALIZER };

static int fps_cmp(const void *a, const void *b)
{
  uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
  return x < y ? -1 : x > y;
}

// min, mean (rounded), p99 (nearest rank: the ceil(0.99 n)-th of the sorted intervals) and max of n intervals, in us; dt is
// sorted in place. No intervals: all zero.
void xh_fps_stats(uint64_t *dt, unsigned n, xh_fps_stat *out)
{
  *out = (xh_fps_stat){ 0 };
  if (!n) return;
  qsort(dt, n, sizeof *dt, fps_cmp);
  uint64_t sum = 0;
  for (unsigned i = 0; i < n; i++) sum += dt[i];
  out->min = dt[0];
  out->max = dt[n - 1];
  out->mean = (sum + n / 2) / n;
  out->p99 = dt[((uint64_t)n * 99 + 99) / 100 - 1];
}

static void fps_frame(void)
{
  if (!__atomic_load_n(&fps.on, __ATOMIC_RELAXED)) return;
  uint64_t t = now_us();
  pthread_mutex_lock(&fps.lock);
  uint64_t dt = fps.last ? t - fps.last : 0;
  if (!fps.first) fps.first = t;
  fps.last = t;
  fps.count++;
  if (fps.n < FPS_WINDOW) fps.rec[fps.cur][fps.n++] = (fps_rec){ t, dt };
  pthread_mutex_unlock(&fps.lock);
}

static void *fps_main(void *arg)
{
  (void)arg;
  static uint64_t dts[FPS_WINDOW];
  struct timespec next;
  clock_gettime(CLOCK_MONOTONIC, &next);
  bool before = false;                              // frames came in the second before
  for (;;) {
    next.tv_sec++;
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL) == EINTR) {}
    pthread_mutex_lock(&fps.lock);
    const unsigned done = fps.cur, n = fps.n;
    const uint64_t frames = fps.count, first = fps.first;
    fps.cur ^= 1;
    fps.n = 0;
    fps.count = 0;
    pthread_mutex_unlock(&fps.lock);
    if (!frames && !before) continue;
    unsigned k = 0;
    for (unsigned i = 0; i < n; i++) if (fps.rec[done][i].t != first) dts[k++] = fps.rec[done][i].dt;   // the first frame has no interval
    xh_fps_stat s;
    xh_fps_stats(dts, k, &s);
    LOGI("display: fps: %llu frames in 1 s; frame time min %llu / mean %llu / p99 %llu / max %llu us", (unsigned long long)frames,
         (unsigned long long)s.min, (unsigned long long)s.mean, (unsigned long long)s.p99, (unsigned long long)s.max);
    before = frames > 0;
    if (fps.csv) {
      for (unsigned i = 0; i < n && fps.csv; i++) {
        fprintf(fps.csv, "%llu,%llu\n", (unsigned long long)fps.rec[done][i].t, (unsigned long long)fps.rec[done][i].dt);
        if (++fps.lines >= FPS_CSV_MAX) {
          fclose(fps.csv);
          fps.csv = NULL;
          LOGI("display: fps: frames.csv holds %u lines: no more frames are recorded", FPS_CSV_MAX);
        }
      }
      if (fps.csv) fflush(fps.csv);
    }
  }
  return NULL;
}

static void fps_start(const xh_config *c)
{
  const char *e = getenv("XNUHOST_DISPLAY_FPS");
  if (fps.started || !(c->display_fps || (e && !strcmp(e, "1")))) return;
  fps.started = true;
  char path[600] = "";
  if (*c->session && snprintf(path, sizeof path, "%s/frames.csv", c->session) < (int)sizeof path) {
    fps.csv = fopen(path, "w");                     // truncated: this session's frames only
    if (!fps.csv) LOGE("display: fps: %s: %s", path, strerror(errno));
  }
  pthread_t thread;
  int err = pthread_create(&thread, NULL, fps_main, NULL);
  if (err) {
    LOGE("display: fps: no thread: %s", strerror(err));
    if (fps.csv) fclose(fps.csv);
    fps.csv = NULL;
    return;
  }
  pthread_detach(thread);
  __atomic_store_n(&fps.on, true, __ATOMIC_RELAXED);
  LOGI("display: fps: counting frames, one line a second; per-frame times %s%s", fps.csv ? "in " : "not recorded", fps.csv ? path : "");
}

// The CPU's writes and the display's reads of a cached buffer: the exporter's cache maintenance around them. A memfd
// (the tests) has none.
static void dmabuf_sync(int fd, uint64_t flags)
{
  struct dma_buf_sync s = { flags };
  while (ioctl(fd, DMA_BUF_IOCTL_SYNC, &s) && errno == EINTR) {}
}

// The display reads memory; the CPU's writes into a cached buffer sit in its caches until they are cleaned. That is done
// after the frame is written and off the writer's path (the writer holds the GPU's command lock): the finishers clean the
// buffer and then name it to the helper, frames in the order they were written. The kernel's clean (DMA_BUF_IOCTL_SYNC,
// one thread, 3.5 ms for an 18 MB buffer on the S25 Ultra) in a finisher of its own was the best of three on the phone
// (2026-11-17, 120 frames a second written by four threads): the write 1.8 ms and 7 ms of CPU a frame, against 2.2 ms and
// 10 ms with DC CVAC from EL0 cut between two finishers (XNUHOST_RING_CLEAN=lines, an A/B switch), and 3.2 ms with the four
// writers cleaning their own rows. The helper's own copy that this replaces cost 6 ms of CPU a frame.
#define FINISHERS 2
#if defined(__aarch64__)
static size_t line_bytes(void)
{
  static size_t line;
  if (!line) { uint64_t ctr; __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr)); line = (size_t)4 << ((ctr >> 16) & 15); }
  return line;
}
static void clean_lines(const uint8_t *p, size_t n)
{
  const size_t line = line_bytes();
  for (uintptr_t a = (uintptr_t)p & ~(uintptr_t)(line - 1), end = (uintptr_t)p + n; a < end; a += line) __asm__ volatile("dc cvac, %0" : : "r"(a) : "memory");
  __asm__ volatile("dsb sy" : : : "memory");
}
static bool user_clean(void)
{
  static int on = -1;
  if (on < 0) { const char *e = getenv("XNUHOST_RING_CLEAN"); on = e && !strcmp(e, "lines"); }
  return on;
}
#else
static void clean_lines(const uint8_t *p, size_t n) { (void)p; (void)n; }
static bool user_clean(void) { return false; }
#endif

static void ring_clear_locked(void)                 // with ring.lock held and no buffer being written
{
  for (unsigned i = 0; i < XH_RING; i++) {
    if (ring.b[i].map) munmap(ring.b[i].map, ring.b[i].bytes);
    if (ring.b[i].dmabuf >= 0) close(ring.b[i].dmabuf);
    if (ring.b[i].fence >= 0) close(ring.b[i].fence);
    ring.b[i] = (typeof(ring.b[i])){ .dmabuf = -1, .fence = -1 };
  }
  ring.on = false;
  ring.fd = -1;
  ring.count = 0;
  if (pacing.on) xh_pace_flush(&pacing.p, NULL, NULL);       // the buffers it held are gone with the others
}

static int ring_send4_locked(int fd, const char magic[4], uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
  struct shm_message m = { { magic[0], magic[1], magic[2], magic[3] }, a, b, c, d };
  return send(fd, &m, sizeof m, MSG_NOSIGNAL | MSG_DONTWAIT) < 0 ? -errno : 0;
}

static int ring_send_locked(int fd, const char magic[4], uint32_t a, uint32_t b) { return ring_send4_locked(fd, magic, a, b, 0, 0); }

// One moment on CLOCK_MONOTONIC and on the guest's clock (its mach_absolute_time: the counter scaled as the kernel scales it),
// and the guest clock's rate. Both from the scale in force now: the display starts before main sets g_timebase (24 MHz over
// a 19.2 MHz counter is 5/4, set after the vsync times have begun), so a rate taken once at the start stays the counter's
// and every period written would be 4/5 of the guest's (S25, run v-l1: "guest clock 19200000 ticks/s" with
// droidvm-timebase-hz=24000000 on the command line). A grid written before the switch has its end in the counter's ticks,
// which the guest's clock has passed: the kernel refuses it, and the next vsync time writes it again in the guest's.
static void vsync_clock(int64_t *ns, uint64_t *ticks)
{
  const xh_timebase scale = g_timebase;
  const uint64_t c0 = xh_counter();
  *ns = now_ns64();
  const uint64_t c1 = xh_counter();
  *ticks = xh_timebase_ticks(scale, c0 + (c1 - c0) / 2);
  vsync.ticks_hz = xh_timebase_ticks(scale, xh_counter_hz());
}

// With ring.lock held: the once-a-second line.
static void vsync_report_locked(int64_t now)
{
  char line[1200];
  if (xh_vlock_report(&vsync.v, now, &vsync_page, line, sizeof line))
    LOGI("%s; vsync times %llu, presents %llu in total; guest clock %llu ticks/s", line, (unsigned long long)vsync.vsyncs,
         (unsigned long long)vsync.presents, (unsigned long long)vsync.ticks_hz);
}

// With ring.lock held: a vsync time from the helper; the grid into the page.
static void vsync_time_locked(int64_t t, int64_t hint)
{
  int64_t now;
  uint64_t ticks;
  vsync_clock(&now, &ticks);
  vsync.vsyncs++;
  xh_vlock_vsync(&vsync.v, t, hint, now);
  const xh_vlock_grid g = xh_vlock_step(&vsync.v, now);
  xh_vlock_publish(&vsync.v, &g, &vsync_page, now, ticks, vsync.ticks_hz);
  if (!vsync.noted_first) {
    vsync.noted_first = true;
    LOGI("display: vsync lock: the first vsync time came: %lld ns (CLOCK_MONOTONIC; now %lld, %s); guest clock %llu ticks/s at this moment",
         (long long)t, (long long)now, hint > 0 ? "with the panel's period" : "no period hint (an older helper)", (unsigned long long)vsync.ticks_hz);
  }
  vsync_report_locked(now);
}

// With ring.lock held: frame seq was named to the helper just now.
static void vsync_handoff_locked(uint32_t seq)
{
  int64_t now;
  uint64_t ticks;
  vsync_clock(&now, &ticks);
  const uint64_t last = __atomic_load_n(&vsync_page.k_last_tick, __ATOMIC_RELAXED);
  int64_t since = -1;
  if (last && ticks >= last && vsync.ticks_hz) since = (int64_t)((double)(ticks - last) * 1e9 / (double)vsync.ticks_hz);
  xh_vlock_handoff(&vsync.v, seq, now, since);
  // the grid is renewed by the vsync times; between them only the stale check runs here (the page's valid_until ends a grid
  // that is not renewed in any case; this says so in the page and the line at once)
  if (vsync.v.state == XH_VL_LOCKED && now - vsync.v.last_rx > vsync.v.cfg.stale_ns) {
    const xh_vlock_grid g = xh_vlock_step(&vsync.v, now);
    xh_vlock_publish(&vsync.v, &g, &vsync_page, now, ticks, vsync.ticks_hz);
  }
  vsync_report_locked(now);
}

// One message from the helper with the descriptor that came with it (or -1; extra ones are closed).
static void ring_message(int fd, const struct shm_message *m, int passed)
{
  pthread_mutex_lock(&ring.lock);
  if (!memcmp(m->magic, "XHDB", 4)) {
    unsigned i = m->a & ~XH_BUFFER_RGBX;
    // The other panel's buffers of the socket this helper had before: its reader lets go of them any moment now.
    for (unsigned tries = 0; tries < 50 && ring.on && ring.fd != fd && ring.frame != lit; tries++) {
      struct timespec until;
      clock_gettime(CLOCK_REALTIME, &until);
      if ((until.tv_nsec += 10000000) >= 1000000000) { until.tv_nsec -= 1000000000; until.tv_sec++; }
      pthread_cond_timedwait(&ring.freed, &ring.lock, &until);
    }
    if (ring.fd != fd && !ring.on) ring.frame = lit;       // a helper's first buffer: all are for the frame its hello named
    const xh_display *frame = ring.frame;
    const bool rgbx = m->a & XH_BUFFER_RGBX;
    size_t bytes = (size_t)m->d * frame->height;
    off_t size = passed >= 0 ? lseek(passed, 0, SEEK_END) : -1;
    void *map = MAP_FAILED;
    if (!ring.on && ring.fd >= 0 && ring.fd != fd) ring_clear_locked();     // an older helper's buffers, never taken
    if (ring.on && ring.fd != fd) { LOGI("display: a buffer from a second helper ignored"); }
    else if (ring.on) LOGI("display: a buffer after the ready message ignored");
    else if (i >= XH_RING || m->b != frame->width || m->c != frame->height || m->d < frame->width * 4 || m->d % 4 || m->d > frame->width * 4 + 65536 ||
             passed < 0 || size < (off_t)bytes)
      LOGI("display: the helper's buffer %u refused (%ux%u, stride %u, %lld bytes; the frame is %ux%u)", i, m->b, m->c, m->d, (long long)size,
           frame->width, frame->height);
    else if ((map = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, passed, 0)) == MAP_FAILED)
      LOGI("display: the helper's buffer %u cannot be mapped: %s", i, strerror(errno));
    else {
      if (ring.b[i].map) munmap(ring.b[i].map, ring.b[i].bytes);
      if (ring.b[i].dmabuf >= 0) close(ring.b[i].dmabuf);
      ring.b[i] = (typeof(ring.b[i])){ .dmabuf = passed, .fence = -1, .map = map, .bytes = bytes, .stride = m->d, .rgbx = rgbx };
      ring.fd = fd;
      passed = -1;
    }
  } else if (!memcmp(m->magic, "XHDG", 4)) {
    unsigned n = m->a, have = 0;
    for (unsigned i = 0; i < n && i < XH_RING; i++) have += ring.b[i].map != NULL && ring.b[i].rgbx == ring.b[0].rgbx;
    bool ok = !ring.on && ring.fd == fd && n >= 2 && n <= XH_RING && have == n;
    if (ok) { ring.on = true; ring.count = n; ring.seq = 0; }
    else if (!ring.on && ring.fd == fd) ring_clear_locked();
    ring_send_locked(fd, "XHDA", ok ? n : 0, 0);
    if (ok) LOGI("display: the helper shows its own %u buffers: frames are written into them (no memfd copy in the helper), as %s bytes", n,
                 ring.b[0].rgbx ? "R,G,B,X" : "B,G,R,X");
    if (ok && (pacing.on || vsync.on)) {
      ring_send4_locked(fd, "XHDW", 100, pacing.on ? pacing.hz : (unsigned)(1000000000ll / vsync.v.cfg.nominal_ns), vsync.on ? 1 : 0, 0);
      if (pacing.on) LOGI("display: pacing %d: asked the helper for the panel's vsync times every 100 ms", pacing.p.mode);
      if (vsync.on) LOGI("display: vsync lock: asked the helper for the panel's vsync times every 100 ms and every frame's present time");
    }
    if (!ok) LOGI("display: the helper's %u buffers refused (%u usable): it copies from the memfd", n, have);
    if (ok) {
      // The frame shown so far is xnuhost's own (the memfd's): it goes into the first buffer, or the panel would wait for the
      // guest's next flush (a still screen sends none). A guest flush racing it may be shown first and then this older one,
      // for one frame.
      pthread_mutex_unlock(&ring.lock);
      if (passed >= 0) close(passed);
      const xh_display *frame = lit;
      xh_display_flush(0, 0, frame->width, frame->height);
      return;
    }
  } else if (!memcmp(m->magic, "XHDV", 4)) {
    if (pacing.on && ring.on && ring.fd == fd) {
      xh_pace_vsync(&pacing.p, (int64_t)((uint64_t)m->a | (uint64_t)m->b << 32), now_ns64());
      pacing.vsyncs++;
    }
    if (vsync.on && ring.on && ring.fd == fd) vsync_time_locked((int64_t)((uint64_t)m->a | (uint64_t)m->b << 32), (int64_t)m->c);
  } else if (!memcmp(m->magic, "XHDT", 4)) {
    if (vsync.on && ring.on && ring.fd == fd) {
      vsync.presents++;
      xh_vlock_present(&vsync.v, m->a, (int64_t)((uint64_t)m->b | (uint64_t)m->c << 32), m->d == 0xffffffffu ? -1 : (int64_t)m->d, now_ns64());
    }
  } else if (!memcmp(m->magic, "XHDR", 4)) {
    unsigned i = m->a;
    if (ring.on && ring.fd == fd && i < ring.count && ring.b[i].busy) {
      if (ring.b[i].fence >= 0) close(ring.b[i].fence);
      ring.b[i].fence = m->c ? passed : -1;
      if (m->c) passed = -1;
      ring.b[i].busy = false;
      ring.b[i].back = now_us();
      ring.released++;
      if (ring.seq > m->b && ring.seq - m->b < 8) {
        const uint64_t lag = now_us() - ring.sent_us[(m->b + 1) % 8];
        ring.lag_n++;
        ring.lag_sum += lag;
        if (lag > ring.lag_max) ring.lag_max = lag;
      }
      pthread_cond_broadcast(&ring.freed);
      if (ring.missed && ring.on_free) { ring.missed = false; ring.on_free(ring.on_free_ctx); }
    }
  }
  pthread_mutex_unlock(&ring.lock);
  if (passed >= 0) close(passed);
}

// Each helper's socket is read by its own thread, which alone closes it (a newer helper, or a gone one, only shuts it down).
static void *helper_reader(void *arg)
{
  int fd = (int)(intptr_t)arg;
  for (;;) {
    struct shm_message m;
    char control[CMSG_SPACE(sizeof(int) * 4)];
    struct iovec iov = { &m, sizeof m };
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof control };
    ssize_t n = recvmsg(fd, &msg, MSG_CMSG_CLOEXEC);
    if (n < 0 && errno == EINTR) continue;
    int passed = -1;
    for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); n >= 0 && cm; cm = CMSG_NXTHDR(&msg, cm)) {
      if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS) continue;
      for (size_t i = 0; i < (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int); i++) {
        int got;
        memcpy(&got, CMSG_DATA(cm) + i * sizeof(int), sizeof got);
        if (passed < 0) passed = got; else close(got);
      }
    }
    if (n <= 0) { if (passed >= 0) close(passed); break; }
    if (n == (ssize_t)sizeof m && !(msg.msg_flags & MSG_TRUNC)) ring_message(fd, &m, passed);
    else if (passed >= 0) close(passed);
  }
  pthread_mutex_lock(&ring.lock);
  if (ring.fd == fd) {
    if (ring.on) LOGI("display: the helper's socket closed: its buffers let go (%llu frames shown in them)", (unsigned long long)ring.shown);
    for (;;) {                                      // a frame being written keeps the buffers mapped until it is done
      bool writing = false;
      for (unsigned i = 0; i < XH_RING; i++) writing |= ring.b[i].writing;
      if (!writing) break;
      pthread_cond_wait(&ring.freed, &ring.lock);
    }
    ring_clear_locked();
    pthread_cond_broadcast(&ring.freed);             // the next helper may be waiting to give its own
  }
  pthread_mutex_unlock(&ring.lock);
  pthread_mutex_lock(&client_lock);
  if (client_fd == fd) client_fd = -1;
  pthread_mutex_unlock(&client_lock);
  close(fd);
  return NULL;
}

// ---- the finishers: clean a written buffer, then show it ------------------------------------------------------------
static struct {
  pthread_mutex_t lock;
  pthread_cond_t go;
  unsigned queue[XH_RING], head, count;             // buffers written, to be finished in this order
  int index;                                        // the buffer being finished, -1 none
  uint32_t job;                                     // its number: changes for every buffer
  unsigned parts_done;
  int state;                                        // 0 not started, 1 running, -1 could not start (ring_show finishes itself)
} fin = { .lock = PTHREAD_MUTEX_INITIALIZER, .go = PTHREAD_COND_INITIALIZER, .index = -1 };

static void finish_show(unsigned i);

static void start_next_locked(void)                 // with fin.lock held
{
  if (fin.index >= 0 || !fin.count) return;
  fin.index = (int)fin.queue[fin.head];
  fin.head = (fin.head + 1) % XH_RING;
  fin.count--;
  fin.job++;
  fin.parts_done = 0;
  pthread_cond_broadcast(&fin.go);
}

// Part k of buffer i. The buffer's map, size and dma-buf stay as they are while it is being written (writing), which it is
// until finish_show.
static void clean_part(unsigned i, unsigned k, unsigned parts)
{
  const size_t bytes = ring.b[i].bytes, lo = bytes / parts * k, hi = k + 1 == parts ? bytes : bytes / parts * (k + 1);
  if (user_clean()) clean_lines(ring.b[i].map + lo, hi - lo);
  else if (k == 0) dmabuf_sync(ring.b[i].dmabuf, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
}

static void *finisher(void *arg)
{
  const unsigned k = (unsigned)(uintptr_t)arg;
  uint32_t seen = 0;
  pthread_setname_np(pthread_self(), "xnuhost-show");
  if (setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), -10)) {}  // as the copy's threads (virtio_gpu.c): ahead of iOS's
  xh_thread_register("xnuhost-show", false);
  pthread_mutex_lock(&fin.lock);
  for (;;) {
    while (fin.index < 0 || fin.job == seen) pthread_cond_wait(&fin.go, &fin.lock);
    seen = fin.job;
    const unsigned i = (unsigned)fin.index;
    pthread_mutex_unlock(&fin.lock);
    clean_part(i, k, FINISHERS);
    pthread_mutex_lock(&fin.lock);
    if (++fin.parts_done == FINISHERS) {
      finish_show(i);
      fin.index = -1;
      start_next_locked();
    }
  }
  return NULL;
}

static bool finishers_ready(void)                   // with fin.lock held
{
  if (fin.state) return fin.state > 0;
  for (unsigned k = 0; k < FINISHERS; k++) {
    pthread_t thread;
    if (pthread_create(&thread, NULL, finisher, (void *)(uintptr_t)k)) {
      LOGE("display: finisher %u: %s; frames are finished by their writer", k, strerror(errno));
      fin.state = -1;                               // the ones started wait for a job that never comes
      return false;
    }
    pthread_detach(thread);
  }
  fin.state = 1;
  return true;
}

void xh_display_on_ring_free(void (*fn)(void *), void *ctx)
{
  pthread_mutex_lock(&ring.lock);
  ring.on_free = fn;
  ring.on_free_ctx = ctx;
  pthread_mutex_unlock(&ring.lock);
}

int xh_display_ring_take(xh_display *out, int timeout_ms)
{
  pthread_mutex_lock(&ring.lock);
  if (!ring.on || ring.frame != lit) { pthread_mutex_unlock(&ring.lock); return 0; }
  const uint64_t start = now_us(), deadline = start + (uint64_t)(timeout_ms > 0 ? timeout_ms : 0) * 1000u;
  int pick = -1;
  for (;;) {
    pick = -1;                                      // the free buffer that came back first: its fence is the likeliest done
    for (unsigned i = 0; i < ring.count; i++)
      if (!ring.b[i].busy && !ring.b[i].writing && (pick < 0 || ring.b[i].back < ring.b[pick].back)) pick = (int)i;
    if (ring.frame != lit) pick = -1;               // the other panel is lit now
    if (pick >= 0 || !ring.on || ring.frame != lit) break;
    uint64_t now = now_us();
    if (now >= deadline) break;
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    uint64_t ns = (uint64_t)until.tv_nsec + (deadline - now) * 1000u;
    until.tv_sec += (time_t)(ns / 1000000000u);
    until.tv_nsec = (long)(ns % 1000000000u);
    pthread_cond_timedwait(&ring.freed, &ring.lock, &until);
  }
  if (pick < 0) {
    const bool usable = ring.on && ring.frame == lit;
    if (usable) {
      ring.none_free++;
      ring.missed = true;
      const uint64_t t = now_us();
      if (!ring.none_said_us || t - ring.none_said_us >= 10000000u) {
        unsigned held = 0, writing = 0;
        for (unsigned i = 0; i < ring.count; i++) { writing += ring.b[i].writing; held += ring.b[i].busy && !ring.b[i].writing; }
        ring.none_said_us = t;
        LOGI("display: none of the helper's buffers free (waited %d ms): a frame not shown at once (%llu so far); %u held by the helper, %u being "
             "written; given back %llu us mean, %llu us max after the next frame", timeout_ms, (unsigned long long)ring.none_free, held, writing,
             (unsigned long long)(ring.lag_n ? ring.lag_sum / ring.lag_n : 0), (unsigned long long)ring.lag_max);
      }
    }
    int r = usable ? -1 : 0;
    pthread_mutex_unlock(&ring.lock);
    return r;
  }
  ring.b[pick].writing = true;
  ring.missed = false;                              // this frame is newer than the one that found none
  int fence = ring.b[pick].fence, dmabuf = ring.b[pick].dmabuf;
  ring.b[pick].fence = -1;
  *out = (xh_display){ .width = ring.frame->width, .height = ring.frame->height, .stride = ring.b[pick].stride, .pixels = ring.b[pick].map,
                       .slot = (unsigned)pick + 1, .rgbx = ring.b[pick].rgbx };
  pthread_mutex_unlock(&ring.lock);
  if (fence >= 0) {
    struct pollfd p = { fence, POLLIN, 0 };
    int ready;
    do ready = poll(&p, 1, RING_FENCE_MS); while (ready < 0 && errno == EINTR);
    if (ready <= 0) { pthread_mutex_lock(&ring.lock); ring.late_fences++; pthread_mutex_unlock(&ring.lock); }
    close(fence);
  }
  dmabuf_sync(dmabuf, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
  uint64_t waited = now_us() - start;
  pthread_mutex_lock(&ring.lock);
  ring.waited_us += waited;
  pthread_mutex_unlock(&ring.lock);
  return 1;
}

// With ring.lock held: buffer i goes to the helper now (it is free again at once when that fails).
static void present_locked(unsigned i)
{
  if (!ring.on) { ring.b[i].busy = false; return; }
  uint32_t seq = ++ring.seq;
  ring.sent_us[seq % 8] = now_us();
  if (ring_send_locked(ring.fd, "XHDS", i, seq)) { ring.b[i].busy = false; ring.b[i].back = now_us(); }   // not sent: free again at once
  else {
    ring.b[i].busy = true; ring.shown++; ring.finish_us += now_us() - ring.b[i].written;
    if (vsync.on) vsync_handoff_locked(seq);
  }
}

// With ring.lock held: every held frame that is due goes to the helper, and the window's line when it is time.
static void pace_drain_locked(void)
{
  const int64_t now = now_ns64();
  int64_t id;
  while (xh_pace_take(&pacing.p, now, &id)) present_locked((unsigned)id);
  char line[500];
  if (xh_pace_report(&pacing.p, now, line, sizeof line)) {
    LOGI("%s; vsync times received %llu in total", line, (unsigned long long)pacing.vsyncs);
    if (!pacing.vsyncs && !pacing.noted_silent) {
      pacing.noted_silent = true;
      LOGI("display: pacing: the helper has sent no vsync time (an older helper): every frame goes to it at once");
    }
  }
  if (xh_pace_next(&pacing.p) >= 0) pthread_cond_broadcast(&pacing.cv);
}

// Buffer i written and cleaned: named to the helper (with fin.lock held, or by its writer when no finisher runs); with pacing, handed
// to the pacer, which may hold it for a refresh.
static void finish_show(unsigned i)
{
  pthread_mutex_lock(&ring.lock);
  ring.b[i].writing = false;
  if (ring.on && pacing.on) {
    ring.b[i].busy = true;                          // reserved: not written again while the pacer holds it
    int64_t dropped = -1;
    xh_pace_submit(&pacing.p, (int64_t)i, now_ns64(), &dropped);
    if (dropped >= 0) { ring.b[dropped].busy = false; ring.b[dropped].back = now_us(); }   // replaced by a newer frame: never shown
    pace_drain_locked();
  } else if (ring.on) {
    present_locked(i);
  }
  pthread_cond_broadcast(&ring.freed);
  // One line per 10 s while frames go into the helper's buffers: `display: 10 s: helper's buffers: shown N, back M, ...`.
  static uint64_t since, shown0, back0, waited0, late0, none0, finish0;
  uint64_t now = now_us();
  if (!since) { since = now; shown0 = ring.shown; back0 = ring.released; waited0 = ring.waited_us; late0 = ring.late_fences; none0 = ring.none_free; finish0 = ring.finish_us; }
  else if (now - since >= 10000000u) {
    uint64_t n = ring.shown - shown0;
    LOGI("display: %llu s: helper's buffers: shown %llu, back %llu, wait for a free one mean %llu us, written to shown mean %llu us, "
         "fences late %llu, none free %llu, given back mean %llu us max %llu us after the next frame", (unsigned long long)((now - since) / 1000000u), (unsigned long long)n,
         (unsigned long long)(ring.released - back0), (unsigned long long)(n ? (ring.waited_us - waited0) / n : 0),
         (unsigned long long)(n ? (ring.finish_us - finish0) / n : 0), (unsigned long long)(ring.late_fences - late0),
         (unsigned long long)(ring.none_free - none0), (unsigned long long)(ring.lag_n ? ring.lag_sum / ring.lag_n : 0),
         (unsigned long long)ring.lag_max);
    ring.lag_n = ring.lag_sum = ring.lag_max = 0;
    since = now; shown0 = ring.shown; back0 = ring.released; waited0 = ring.waited_us; late0 = ring.late_fences; none0 = ring.none_free; finish0 = ring.finish_us;
  }
  pthread_mutex_unlock(&ring.lock);
}

// A written buffer: to the finishers (cleaned, then shown, in this order); shown false: free again at once.
static void ring_show(const xh_display *t, bool shown)
{
  if (!t->slot || t->slot > XH_RING) return;
  const unsigned i = t->slot - 1;
  if (!shown) {
    pthread_mutex_lock(&ring.lock);
    ring.b[i].writing = false;
    pthread_cond_broadcast(&ring.freed);
    pthread_mutex_unlock(&ring.lock);
    return;
  }
  pthread_mutex_lock(&fin.lock);
  ring.b[i].written = now_us();                     // under fin.lock: the finisher that shows it reads it under fin.lock too
  if (finishers_ready()) {
    fin.queue[(fin.head + fin.count) % XH_RING] = i;
    fin.count++;
    start_next_locked();
  } else {
    clean_part(i, 0, 1);
    finish_show(i);
  }
  pthread_mutex_unlock(&fin.lock);
}

void xh_display_ring_show(const xh_display *taken, bool shown)
{
  ring_show(taken, shown);
  if (shown) { fps_frame(); xh_input_frame_shown(); }
}

static void *pacer_main(void *arg)
{
  (void)arg;
  pthread_setname_np(pthread_self(), "xnuhost-pace");
  if (setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), -10)) {}   // as the finishers: a late wake is a late frame
  xh_thread_register("xnuhost-pace", false);
  pthread_mutex_lock(&ring.lock);
  for (;;) {
    const int64_t next = xh_pace_next(&pacing.p);
    if (next < 0) pthread_cond_wait(&pacing.cv, &ring.lock);
    else {
      struct timespec until = { .tv_sec = (time_t)(next / 1000000000ll), .tv_nsec = (long)(next % 1000000000ll) };
      pthread_cond_timedwait(&pacing.cv, &ring.lock, &until);
    }
    pace_drain_locked();
  }
  return NULL;
}

static void pacing_start(const xh_config *c, unsigned hz)
{
  if (pacing.on || c->pacing <= 0 || c->pacing > 2) return;
  pthread_condattr_t attr;
  pthread_condattr_init(&attr);
  pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
  pthread_cond_init(&pacing.cv, &attr);
  pthread_condattr_destroy(&attr);
  pacing.hz = hz ? hz : 120;
  xh_pace_init(&pacing.p, c->pacing, pacing.hz, (int64_t)c->pacing_lead_us * 1000, (int64_t)c->pacing_margin_us * 1000,
               (int64_t)c->pacing_burst_us * 1000, (unsigned)c->pacing_depth);
  pthread_t thread;
  if (pthread_create(&thread, NULL, pacer_main, NULL)) { LOGE("display: pacing: the pacer thread: %s; off", strerror(errno)); return; }
  pthread_detach(thread);
  pacing.on = true;
  LOGI("display: pacing %d is on (%s): lead %.1f ms, %s %.1f ms, up to %u frame%s held; frames are named to the helper %s",
       c->pacing, c->pacing == 1 ? "a frame soon after the one before it that would share its refresh waits for the next one" :
       "every frame that would share a refresh, or is near the latch deadline, waits for the right one",
       (double)pacing.p.lead_ns / 1e6, c->pacing == 1 ? "pair" : "margin", (double)(c->pacing == 1 ? pacing.p.burst_ns : pacing.p.margin_ns) / 1e6,
       pacing.p.depth, pacing.p.depth == 1 ? "" : "s", "once it has sent the panel's vsync times (else at once)");
}

static void vsync_start(const xh_config *c, unsigned hz)
{
  if (vsync.on || !c->vsync_lock) return;
  const xh_vlock_cfg cfg = {
    .nominal_ns = 1000000000ll / (hz ? hz : 120),
    .margin_ns = (int64_t)c->vsync_margin_us * 1000, .latch_ns = (int64_t)c->vsync_latch_us * 1000,
    .stale_ns = (int64_t)c->vsync_stale_ms * 1000000, .lead_ns = (int64_t)c->vsync_lead_us * 1000,
  };
  pthread_mutex_lock(&ring.lock);
  xh_vlock_init(&vsync.v, &cfg);
  int64_t now;
  uint64_t ticks;
  vsync_clock(&now, &ticks);
  const xh_vlock_grid none = { 0 };
  xh_vlock_publish(&vsync.v, &none, &vsync_page, now, ticks, vsync.ticks_hz);   // magic and version, not locked
  vsync.on = true;
  pthread_mutex_unlock(&ring.lock);
  LOGI("display: vsync lock is on: the guest's tick follows the panel's vsync times once the helper sends them (page %p; the guest "
       "clock's rate is in each status line, the counter's until the timebase is set); "
       "the hand-offs' mode %.1f ms before the latch deadline, latch %.1f ms before a present until measured, %s; free again %lld ms after the last vsync time",
       (void *)&vsync_page, (double)vsync.v.cfg.margin_ns / 1e6, (double)vsync.v.cfg.latch_ns / 1e6,
       vsync.v.cfg.lead_ns > 0 ? "a fixed tick phase (asoft-vsync-lock-lead-us)" : "the tick's phase from the hand-offs (a loop)",
       (long long)(vsync.v.cfg.stale_ns / 1000000));
}

int xh_display_vsync_boot_args(char *args, size_t size)
{
  if (!vsync.on) return 0;
  char add[64];
  snprintf(add, sizeof add, "%sasoft-vsync=0x%llx", *args ? " " : "", (unsigned long long)(uintptr_t)&vsync_page);
  if (strlen(args) + strlen(add) >= size) return -1;
  strcat(args, add);
  return 0;
}

static void helper_attach(int fd)
{
  const xh_display *frame = lit;
  struct shm_message hello = { { 'X', 'H', 'D', '1' }, frame->width, frame->height, frame->stride, 1 };
  char control[CMSG_SPACE(sizeof(int))];
  struct iovec iov = { &hello, sizeof hello };
  struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof control };
  memset(control, 0, sizeof control);
  struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
  cm->cmsg_level = SOL_SOCKET;
  cm->cmsg_type = SCM_RIGHTS;
  cm->cmsg_len = CMSG_LEN(sizeof(int));
  memcpy(CMSG_DATA(cm), frame == &display ? &shm_fd : &shm2_fd, sizeof(int));
  if (sendmsg(fd, &msg, MSG_NOSIGNAL) < 0) { close(fd); return; }
  if (display_rotation) {
    struct shm_message turn = { { 'X', 'H', 'D', 'O' }, display_rotation, 0, 0, 0 };
    if (send(fd, &turn, sizeof turn, MSG_NOSIGNAL) < 0) { close(fd); return; }
  }
  pthread_t reader;
  if (pthread_create(&reader, NULL, helper_reader, (void *)(intptr_t)fd)) { close(fd); return; }
  pthread_detach(reader);
  pthread_mutex_lock(&client_lock);
  if (client_fd >= 0) {
    // The newest helper wins; the old one's reader closes it. It is told first, so that it leaves instead of connecting
    // again (which would put it in front and shut the other one down in turn). A helper that does not know XHDX ignores it.
    struct shm_message leave = { { 'X', 'H', 'D', 'X' }, 0, 0, 0, 0 };
    if (send(client_fd, &leave, sizeof leave, MSG_NOSIGNAL | MSG_DONTWAIT) < 0) { }
    shutdown(client_fd, SHUT_RDWR);
  }
  client_fd = fd;
  // The other panel was lit since the hello: its frame has another size. The helper connects again and gets the right one.
  if (frame != lit) { shutdown(client_fd, SHUT_RDWR); client_fd = -1; }
  pthread_mutex_unlock(&client_lock);
  LOGI("display: a helper connected");
  xh_display_flush(0, 0, frame->width, frame->height);
}

// A foldable's other panel is lit: the output is its frame now. The size goes with the hello, so the helper's socket is closed
// (with no XHDX, which would tell it to stay away) and the helper connects again; its old buffers go when its reader ends.
static void lit_changed(void *arg, unsigned panel)
{
  (void)arg;
  pthread_mutex_lock(&client_lock);
  lit = panel ? &display2 : &display;
  if (client_fd >= 0) shutdown(client_fd, SHUT_RDWR);
  client_fd = -1;
  pthread_mutex_unlock(&client_lock);
  pthread_mutex_lock(&ring.lock);
  pthread_cond_broadcast(&ring.freed);          // a take waiting for a buffer of the other panel's gives up
  pthread_mutex_unlock(&ring.lock);
  LOGI("display: the output is the %s panel's frame now, %ux%u", panel ? "inner" : "cover", lit->width, lit->height);
}

static void *accept_main(void *arg)
{
  (void)arg;
  for (;;) {
    int fd = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);
    if (fd < 0) { if (errno == EINTR) continue; return NULL; }
    helper_attach(fd);
  }
}

static int wait_readable(int fd, int timeout_ms)
{
  struct pollfd p = { fd, POLLIN, 0 };
  int ready;
  do ready = poll(&p, 1, timeout_ms); while (ready < 0 && errno == EINTR);
  return ready;
}

// The socket first: the helper that reports the panel's mode connects to it before the frame has a size.
static int shm_listen(const xh_config *c)
{
  if (!*c->session) return 0;                       // no session folder: nobody to connect
  struct sockaddr_un addr = { .sun_family = AF_UNIX };
  snprintf(socket_path, sizeof socket_path, "%s/display.sock", c->session);
  if (strlen(socket_path) >= sizeof addr.sun_path) { LOGE("display: session path too long for a socket"); return -1; }
  strcpy(addr.sun_path, socket_path);
  unlink(socket_path);
  listen_fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  if (listen_fd < 0 || bind(listen_fd, (struct sockaddr *)&addr, sizeof addr) || listen(listen_fd, 2)) {
    LOGE("display: %s: %s", socket_path, strerror(errno));
    return -1;
  }
  shm2_listen(c);
  return 0;
}

// The mode surfaceflinger runs the panel in, from the helper the fork's switch starts beside xnuhost. Bounded: a
// session without a helper shows nothing anyway, and must still boot. A helper that connected but reports nothing
// keeps its connection and gets the hello all the same.
#define HELPER_CONNECT_MS 10000
#define HELPER_REPORT_MS  8000                      // under the 10 s a helper waits for the hello
static bool helper_report(xh_panel_mode *panel)
{
  if (listen_fd < 0) return false;
  if (wait_readable(listen_fd, HELPER_CONNECT_MS) <= 0) { LOGI("display: no helper connected within %d s", HELPER_CONNECT_MS / 1000); return false; }
  first_client = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);
  if (first_client < 0) return false;
  if (wait_readable(first_client, HELPER_REPORT_MS) <= 0) { LOGI("display: the helper did not report the panel's mode"); return false; }
  struct shm_message m;
  ssize_t n = recv(first_client, &m, sizeof m, MSG_DONTWAIT);
  if (n >= 0 && xh_panel_report(&m, (size_t)n, panel)) {
    // A helper with a monitor on the USB-C port sends its report right behind the panel's (display2 below); it is there or nearly.
    if (wait_readable(first_client, 300) > 0) {
      struct shm_message e;
      ssize_t k = recv(first_client, &e, sizeof e, MSG_DONTWAIT);
      if (k >= 0 && xh_monitor_report(&e, (size_t)k, &monitor_report)) monitor_reported = true;
    }
    return true;
  }
  LOGI("display: the helper's report of the panel's mode was not usable");
  return false;
}

static int shm_frame(void)
{
  size_t bytes = (size_t)display.stride * display.height;
  shm_fd = (int)syscall(SYS_memfd_create, "xnuhost-frame", 1u /* MFD_CLOEXEC */);
  if (shm_fd < 0 || ftruncate(shm_fd, (off_t)bytes)) return -1;
  display.pixels = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
  if (display.pixels == MAP_FAILED) { display.pixels = NULL; return -1; }
  if (first_client >= 0) { helper_attach(first_client); first_client = -1; }
  if (listen_fd < 0) return 0;
  pthread_t thread;
  return pthread_create(&thread, NULL, accept_main, NULL) ? -1 : 0;
}

// ---- the second display -------------------------------------------------------------------------
// A monitor on the phone's USB-C port is a display of its own for the guest (virtio-gpu scanout 1; macOS lists two displays and
// extends the desktop onto it), not a copy of the panel. The helper says it is there ({ "XHDE", width, height, hz, 0 } after
// its panel report), or display2=WxH says so with no helper. The frame lives in a memfd of its own and is served on
// <session>/display2.sock in display.sock's hello and flush messages ("XHD1", "XHDF"), to the helper's second thread: no rotation, no ring.
bool xh_display2_mode(unsigned *width, unsigned *height, unsigned *hz)
{
  if (!display2_on) return false;
  if (width) *width = display2.width;
  if (height) *height = display2.height;
  if (hz) *hz = display2_mode.hz;
  return true;
}

xh_display *xh_display2_get(void) { return display2_on && display2.pixels ? &display2 : NULL; }

bool xh_display2_connected(void) { return display2_on && display2_connected; }

void xh_display2_on_change(void (*changed)(void *arg), void *arg) { display2_changed_arg = arg; display2_changed = changed; }

// A monitor was plugged in or pulled (the helper's report on display2.sock): the guest is told by its display event (virtio_gpu.c), and
// macOS adds the display or takes it away, as a Mac does when a cable is plugged into its port.
static void display2_set_connected(bool connected, const xh_panel_mode *mode)
{
  if (!display2_on || display2_connected == connected) return;
  display2_connected = connected;
  if (connected) LOGI("display: a monitor is connected to the second display (%ux%u at %u Hz; the guest's frame is %ux%u)", mode->width, mode->height, mode->hz,
                      display2.width, display2.height);
  else LOGI("display: the monitor of the second display is gone");
  if (display2_changed) display2_changed(display2_changed_arg);
}

void xh_display2_flush(unsigned x, unsigned y, unsigned w, unsigned h)
{
  static bool lost;                                   // a flush was dropped: the next one is the whole frame (under client2_lock)
  if (!display2_on) return;
  if (xh_fold_on()) { xh_display_flush(x, y, w, h); return; }        // the inner panel, lit: the one output
  pthread_mutex_lock(&client2_lock);
  if (client2_fd >= 0) {
    struct shm_message m = { { 'X', 'H', 'D', 'F' }, x, y, w, h };
    if (lost) m = (struct shm_message){ { 'X', 'H', 'D', 'F' }, 0, 0, display2.width, display2.height };
    if (send(client2_fd, &m, sizeof m, MSG_NOSIGNAL | MSG_DONTWAIT) < 0) {
      if (errno == EPIPE || errno == ECONNRESET || errno == ENOTCONN) {
        LOGI("display: the second display's helper socket is gone (%s): closed", strerror(errno));
        shutdown(client2_fd, SHUT_RDWR); client2_fd = -1;       // its reader closes it
      } else {
        static unsigned dropped;
        lost = true;
        if (dropped++ % 1000 == 0) LOGI("display: a flush to the second display's helper failed (%s): dropped (%u so far), the next one is the whole frame", strerror(errno), dropped);
      }
    } else lost = false;
  } else lost = true;                                 // nobody to show it: whoever connects gets the whole frame anyway (helper2_attach)
  pthread_mutex_unlock(&client2_lock);
}

// The second display's helper says whether a monitor is there, straight after the hello and again whenever one is plugged in or pulled:
//   monitor { "XHDE", u32 width, u32 height, u32 hz, u32 0 }   connected, in that mode (the frame keeps its size: the helper scales it)
//   none    { "XHDU", 0, 0, 0, 0 }                             no monitor
// A helper that sends nothing (an older one) leaves the state as the start made it. Its socket closing changes nothing either.
static void *helper2_reader(void *arg)
{
  int fd = (int)(intptr_t)arg;
  for (;;) {
    struct shm_message m;
    ssize_t n = recv(fd, &m, sizeof m, 0);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    xh_panel_mode mode;
    if (xh_monitor_report(&m, (size_t)n, &mode)) display2_set_connected(true, &mode);
    else if (n == (ssize_t)sizeof m && !memcmp(m.magic, "XHDU", 4)) display2_set_connected(false, NULL);
  }
  pthread_mutex_lock(&client2_lock);
  if (client2_fd == fd) client2_fd = -1;
  pthread_mutex_unlock(&client2_lock);
  close(fd);
  return NULL;
}

static void helper2_attach(int fd)
{
  struct shm_message hello = { { 'X', 'H', 'D', '1' }, display2.width, display2.height, display2.stride, 1 };
  char control[CMSG_SPACE(sizeof(int))];
  struct iovec iov = { &hello, sizeof hello };
  struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof control };
  memset(control, 0, sizeof control);
  struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
  cm->cmsg_level = SOL_SOCKET;
  cm->cmsg_type = SCM_RIGHTS;
  cm->cmsg_len = CMSG_LEN(sizeof(int));
  memcpy(CMSG_DATA(cm), &shm2_fd, sizeof(int));
  if (sendmsg(fd, &msg, MSG_NOSIGNAL) < 0) { close(fd); return; }
  pthread_t reader;
  if (pthread_create(&reader, NULL, helper2_reader, (void *)(intptr_t)fd)) { close(fd); return; }
  pthread_detach(reader);
  pthread_mutex_lock(&client2_lock);
  if (client2_fd >= 0) shutdown(client2_fd, SHUT_RDWR);        // the newest helper wins
  client2_fd = fd;
  pthread_mutex_unlock(&client2_lock);
  LOGI("display: a helper connected for the second display (%ux%u)", display2.width, display2.height);
  xh_display2_flush(0, 0, display2.width, display2.height);
}

static void *accept2_main(void *arg)
{
  (void)arg;
  for (;;) {
    int fd = accept4(listen2_fd, NULL, NULL, SOCK_CLOEXEC);
    if (fd < 0) { if (errno == EINTR) continue; return NULL; }
    helper2_attach(fd);
  }
}

// The socket first, with the other one: a helper that reported a monitor connects to it before the frame exists.
static void shm2_listen(const xh_config *c)
{
  if (!*c->session) return;
  struct sockaddr_un addr = { .sun_family = AF_UNIX };
  snprintf(socket2_path, sizeof socket2_path, "%s/display2.sock", c->session);
  if (strlen(socket2_path) >= sizeof addr.sun_path) { LOGE("display: session path too long for the second display's socket"); socket2_path[0] = 0; return; }
  strcpy(addr.sun_path, socket2_path);
  unlink(socket2_path);                               // an earlier session's, whatever this one does
  if (!strcmp(c->display2, "off") || xh_fold_on()) return;       // a foldable's inner panel is shown on display.sock
  listen2_fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  if (listen2_fd < 0 || bind(listen2_fd, (struct sockaddr *)&addr, sizeof addr) || listen(listen2_fd, 2)) {
    LOGE("display: %s: %s", socket2_path, strerror(errno));
    if (listen2_fd >= 0) close(listen2_fd);
    listen2_fd = -1;
  }
}

// The size of a foldable's inner panel for the guest (xh_display_init: smaller with render=fast).
static unsigned inner_width = XH_INNER_WIDTH, inner_height = XH_INNER_HEIGHT;
void xh_display_inner_size(unsigned *width, unsigned *height) { *width = inner_width; *height = inner_height; }

// The second display's frame, once the mode is chosen (after the helper's reports): its memfd, and the thread that serves it.
static void shm2_setup(const xh_config *c, unsigned hz)
{
  xh_panel_mode mode = { inner_width, inner_height, hz };
  if (backend != BACK_SHM || (!xh_fold_on() && !xh_display2_choose(c, monitor_reported ? &monitor_report : NULL, &mode))) {
    if (listen2_fd >= 0) { close(listen2_fd); unlink(socket2_path); listen2_fd = -1; }
    return;
  }
  display2.width = mode.width;
  display2.height = mode.height;
  display2.stride = mode.width * 4;
  const size_t bytes = (size_t)display2.stride * display2.height;
  shm2_fd = (int)syscall(SYS_memfd_create, "xnuhost-frame2", 1u /* MFD_CLOEXEC */);
  if (shm2_fd < 0 || ftruncate(shm2_fd, (off_t)bytes) ||
      (display2.pixels = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, shm2_fd, 0)) == MAP_FAILED) {
    LOGE("display: the second display's frame: %s", strerror(errno));
    display2.pixels = NULL;
    if (shm2_fd >= 0) close(shm2_fd);
    shm2_fd = -1;
    return;
  }
  display2_mode = mode;
  display2_on = true;
  // Connected from the start: a monitor the helper reported, or display2=WxH. auto with none: not connected until the helper says one came.
  if (xh_fold_on()) {
    display2_connected = true;                         // built in
    xh_fold_on_change(lit_changed, NULL);
    LOGI("display: a foldable's inner panel %ux%u at %u Hz: the guest has two scanouts, the output is the lit panel's", mode.width, mode.height, mode.hz);
    return;
  }
  display2_connected = monitor_reported || strcmp(c->display2, "auto");
  if (listen2_fd >= 0) {
    pthread_t thread;
    if (pthread_create(&thread, NULL, accept2_main, NULL)) LOGE("display: the second display's accept thread: %s", strerror(errno));
    else pthread_detach(thread);
  }
  LOGI("display: second display %ux%u at %u Hz (%s): the guest has two scanouts%s", mode.width, mode.height, mode.hz,
       monitor_reported ? "the helper reported a monitor" : strcmp(c->display2, "auto") ? "display2=" : "no monitor yet: not connected until one is plugged in",
       listen2_fd >= 0 ? "" : "; no session folder, nobody to show it");
}

// ---- drm ----------------------------------------------------------------------------------------
#if defined(__linux__) && __has_include(<drm/drm.h>)
#include <drm/drm.h>
#include <drm/drm_mode.h>
static int drm_fd = -1;
static uint32_t drm_fb;
static uint8_t *drm_map;
static unsigned drm_w, drm_h, drm_stride;

// The panel's largest mode, without taking the display: the modes of the connected built-in panel's connector are
// read (no DRM master is needed for that, and nothing is set). Only a fallback in a session: this list need not
// hold the mode surfaceflinger runs (the helper's report does), and the Virtual connectors have to be skipped.
static bool panel_native(xh_panel_mode *native)
{
  int fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
  if (fd < 0) return false;
  bool found = false;
  uint32_t connectors[16];
  struct drm_mode_card_res res = { .connector_id_ptr = (uintptr_t)connectors, .count_connectors = 16 };
  if (!ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res))
    for (uint32_t i = 0; !found && i < res.count_connectors && i < 16; i++) {
      static struct drm_mode_modeinfo modes[256];      // the kernel copies none of them if they do not all fit
      struct drm_mode_get_connector conn = { .connector_id = connectors[i], .modes_ptr = (uintptr_t)modes, .count_modes = 256 };
      if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn) || conn.connection != 1 || !xh_panel_connector(conn.connector_type) || conn.count_modes > 256) continue;
      xh_panel_mode list[256];
      unsigned n = 0;
      for (uint32_t m = 0; m < conn.count_modes; m++) {
        unsigned hz = modes[m].vrefresh;
        if (!hz && modes[m].htotal && modes[m].vtotal) hz = (unsigned)(((uint64_t)modes[m].clock * 1000 + (uint64_t)modes[m].htotal * modes[m].vtotal / 2) / ((uint64_t)modes[m].htotal * modes[m].vtotal));
        list[n++] = (xh_panel_mode){ modes[m].hdisplay, modes[m].vdisplay, hz };
      }
      found = xh_panel_native(list, n, native);
    }
  close(fd);
  return found;
}

static int drm_init(void)
{
  drm_fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
  if (drm_fd < 0) { LOGE("display: /dev/dri/card0: %s", strerror(errno)); return -1; }
  if (ioctl(drm_fd, DRM_IOCTL_SET_MASTER, 0)) { LOGE("display: not the DRM master (is surfaceflinger's composer still running?): %s", strerror(errno)); return -1; }
  uint32_t crtcs[16], connectors[16], encoders[16];
  struct drm_mode_card_res res = { .crtc_id_ptr = (uintptr_t)crtcs, .count_crtcs = 16, .connector_id_ptr = (uintptr_t)connectors,
                                   .count_connectors = 16, .encoder_id_ptr = (uintptr_t)encoders, .count_encoders = 16 };
  if (ioctl(drm_fd, DRM_IOCTL_MODE_GETRESOURCES, &res)) { LOGE("display: KMS resources: %s", strerror(errno)); return -1; }
  for (uint32_t i = 0; i < res.count_connectors && i < 16; i++) {
    struct drm_mode_modeinfo modes[32];
    uint32_t conn_encoders[8];
    struct drm_mode_get_connector conn = { .connector_id = connectors[i], .modes_ptr = (uintptr_t)modes, .count_modes = 32,
                                           .encoders_ptr = (uintptr_t)conn_encoders, .count_encoders = 8 };
    if (ioctl(drm_fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn) || conn.connection != 1 || conn.count_modes == 0) continue;
    struct drm_mode_modeinfo mode = modes[0];
    for (uint32_t m = 0; m < conn.count_modes && m < 32; m++) if (modes[m].type & DRM_MODE_TYPE_PREFERRED) { mode = modes[m]; break; }
    struct drm_mode_get_encoder enc = { .encoder_id = conn.encoder_id ? conn.encoder_id : conn_encoders[0] };
    if (ioctl(drm_fd, DRM_IOCTL_MODE_GETENCODER, &enc)) continue;
    uint32_t crtc = enc.crtc_id;
    for (uint32_t k = 0; !crtc && k < res.count_crtcs && k < 16; k++) if (enc.possible_crtcs & (1u << k)) crtc = crtcs[k];
    if (!crtc) continue;
    struct drm_mode_create_dumb dumb = { .width = mode.hdisplay, .height = mode.vdisplay, .bpp = 32 };
    if (ioctl(drm_fd, DRM_IOCTL_MODE_CREATE_DUMB, &dumb)) { LOGE("display: dumb buffer: %s", strerror(errno)); return -1; }
    struct drm_mode_fb_cmd fb = { .width = dumb.width, .height = dumb.height, .pitch = dumb.pitch, .bpp = 32, .depth = 24, .handle = dumb.handle };
    struct drm_mode_map_dumb map = { .handle = dumb.handle };
    if (ioctl(drm_fd, DRM_IOCTL_MODE_ADDFB, &fb) || ioctl(drm_fd, DRM_IOCTL_MODE_MAP_DUMB, &map)) { LOGE("display: framebuffer: %s", strerror(errno)); return -1; }
    drm_map = mmap(NULL, dumb.size, PROT_READ | PROT_WRITE, MAP_SHARED, drm_fd, (off_t)map.offset);
    if (drm_map == MAP_FAILED) return -1;
    memset(drm_map, 0, dumb.size);
    struct drm_mode_crtc set = { .crtc_id = crtc, .fb_id = fb.fb_id, .set_connectors_ptr = (uintptr_t)&connectors[i], .count_connectors = 1,
                                 .mode = mode, .mode_valid = 1 };
    if (ioctl(drm_fd, DRM_IOCTL_MODE_SETCRTC, &set)) { LOGE("display: mode set %ux%u: %s", mode.hdisplay, mode.vdisplay, strerror(errno)); return -1; }
    drm_fb = fb.fb_id; drm_w = dumb.width; drm_h = dumb.height; drm_stride = dumb.pitch;
    LOGI("display: KMS %ux%u on connector %u, crtc %u", drm_w, drm_h, connectors[i], crtc);
    return 0;
  }
  LOGE("display: no connected KMS connector");
  return -1;
}

static void drm_flush(unsigned x, unsigned y, unsigned w, unsigned h)
{
  // The guest frame is copied to the panel's buffer, centred if their sizes differ.
  unsigned ox = drm_w > display.width ? (drm_w - display.width) / 2 : 0, oy = drm_h > display.height ? (drm_h - display.height) / 2 : 0;
  for (unsigned row = y; row < y + h && row + oy < drm_h; row++) {
    unsigned width = x + w + ox <= drm_w ? w : (x + ox < drm_w ? drm_w - x - ox : 0);
    memcpy(drm_map + (size_t)(row + oy) * drm_stride + (size_t)(x + ox) * 4, display.pixels + (size_t)row * display.stride + (size_t)x * 4, (size_t)width * 4);
  }
  struct drm_clip_rect clip = { (unsigned short)(x + ox), (unsigned short)(y + oy), (unsigned short)(x + ox + w), (unsigned short)(y + oy + h) };
  struct drm_mode_fb_dirty_cmd dirty = { .fb_id = drm_fb, .clips_ptr = (uintptr_t)&clip, .num_clips = 1 };
  ioctl(drm_fd, DRM_IOCTL_MODE_DIRTYFB, &dirty);    // command-mode panels need it; others ignore it
}
#else
static int drm_init(void) { LOGE("display: built without KMS support"); return -1; }
static void drm_flush(unsigned x, unsigned y, unsigned w, unsigned h) { (void)x; (void)y; (void)w; (void)h; }
static unsigned drm_w, drm_h;
static bool panel_native(xh_panel_mode *native) { (void)native; return false; }
#endif

int xh_display_init(xh_config *c, unsigned *width, unsigned *height, unsigned *hz)
{
  backend = !strcmp(c->display, "drm") ? BACK_DRM : !strcmp(c->display, "shm") ? BACK_SHM : BACK_NONE;
  display_rotation = c->rotate > 0 ? (unsigned)c->rotate / 90 % 4 : 0;
  if (backend == BACK_DRM && drm_init()) return -1;
  if (backend == BACK_SHM && shm_listen(c)) return -1;
  // The guest's frame: what is configured, else the mode the display helper reports (surfaceflinger's, after its
  // --takeover has asked for the native one), else the largest of the built-in panel's DRM modes, else 1440x3120
  // at 120 Hz, the Galaxy S24 Ultra's. With the KMS back end, the mode that was set.
  xh_panel_mode panel = { 0, 0, 0 };
  // Only a session reads the host's panel: a bench run's host display is somebody's monitor.
  bool session = !strcmp(c->mode, "takeover"), pinned = c->width && c->height && c->hz;
  bool reported = false, known = false;
  if (backend == BACK_DRM) { panel = (xh_panel_mode){ drm_w, drm_h, 0 }; known = true; }
  else if (session && !pinned) {
    reported = backend == BACK_SHM && helper_report(&panel);
    known = reported || panel_native(&panel);
  }
  xh_panel_mode mode = xh_display_mode(c, known ? &panel : NULL);
  const unsigned full_width = mode.width, full_height = mode.height;
  // render=fast changes the UI scale too (3 -> 2): here, before the boot arguments and the device tree read it.
  // A foldable: iOS picks the Duo's own status bar by the panel's width in pixels (1398 and 2007), and the one it falls back to at
  // another width takes the home screen's taps, so only with the fixups that tell it the smaller widths (xh_scale_fixups).
  // Both panels or none: there is one UI scale.
  const bool foldable = c->product_displays > 0, able = !foldable || (c->scale_fixup && xh_render_fast_foldable(c->build));
  xh_panel_mode inner = { XH_INNER_WIDTH, XH_INNER_HEIGHT, mode.hz };
  unsigned inner_scale = c->scale;
  const bool fast = c->render_fast > 0 && able && xh_render_fast(&mode, &c->scale);
  if (fast && foldable && xh_render_fast(&inner, &inner_scale)) { inner_width = inner.width; inner_height = inner.height; }
  if (c->render_fast > 0 && !able)
    LOGI("display: render=fast: a foldable of build %s has no fixups for it: drawn at its full size, %ux%u at @%ux", *c->build ? c->build : "unknown", mode.width, mode.height, c->scale);
  else if (c->render_fast > 0 && !fast)
    LOGI("display: render=fast: %ux%u at @%ux has no two-thirds @2x frame: drawn at its full size", mode.width, mode.height, c->scale);
  display.width = mode.width;
  display.height = mode.height;
  *hz = mode.hz;
  display.stride = display.width * 4;
  if (backend == BACK_SHM) {
    if (shm_frame()) { LOGE("display: shared frame: %s", strerror(errno)); return -1; }
  } else {
    display.pixels = calloc((size_t)display.stride, display.height);
    if (!display.pixels) return -1;
  }
  *width = display.width;
  *height = display.height;
  if (pinned && session) LOGI("display: the mode is the configured one (width, height, hz); the panel's was not asked for");
  else if (reported) LOGI("display: the display helper reports the panel at %ux%u, %u Hz", panel.width, panel.height, panel.hz);
  else if (known) LOGI("display: the built-in panel's largest DRM mode is %ux%u at %u Hz", panel.width, panel.height, panel.hz);
  else {
    const xh_panel_mode fixed = xh_panel_fallback(c);
    LOGI("display: the panel's modes were not read (%s): %ux%u at %u Hz assumed%s", session ? "no helper's report and no connected built-in panel in /dev/dri/card0" : "a bench run",
         fixed.width, fixed.height, fixed.hz, c->port_width || c->port_height || c->port_hz ? " (the port file's panel)" : "");
  }
  if (fast) LOGI("display: render=fast: the guest draws %ux%u @2x instead of %ux%u @3x; the helper's layer scales it to the panel",
                 display.width, display.height, full_width, full_height);
  LOGI("display: %s, guest frame %ux%u at %u Hz, @%ux (%ux%u points)", c->display, display.width, display.height, mode.hz, c->scale,
       c->scale ? display.width / c->scale : 0, c->scale ? display.height / c->scale : 0);
  if (display_rotation)
    LOGI("display: rotate=%d: the frame lies across the panel; the helper turns the display by %u degrees and the touchscreen's axes are turned with it",
         c->rotate, display_rotation * 90);
  shm2_setup(c, mode.hz);
  fps_start(c);
  if (backend == BACK_SHM) pacing_start(c, mode.hz);
  if (backend == BACK_SHM) vsync_start(c, mode.hz);
  return 0;
}

void xh_display_flush(unsigned x, unsigned y, unsigned w, unsigned h)
{
  xh_input_frame_shown();                        // input.c's touch-to-frame measurement
  if (backend == BACK_DRM) drm_flush(x, y, w, h);
  if (backend != BACK_SHM) { if (backend == BACK_DRM) fps_frame(); return; }
  xh_display t;
  int took = xh_display_ring_take(&t, RING_FENCE_MS);
  if (took < 0) return;                          // the helper's buffers are all still shown
  fps_frame();                                   // a frame handed over: into a buffer of the helper's, or named to it
  if (took > 0) {
    // The helper shows its own buffers: the memfd's frame (the console's) goes whole into one of them.
    const xh_display *frame = lit;                // a panel lit since the take: these buffers are never shown again
    for (unsigned row = 0; row < t.height && row < frame->height; row++) {
      uint8_t *to = t.pixels + (size_t)row * t.stride;
      const uint8_t *from = frame->pixels + (size_t)row * frame->stride;
      const unsigned n = t.width < frame->width ? t.width : frame->width;
      if (t.rgbx) xh_swap_rb(to, from, n); else memcpy(to, from, (size_t)n * 4);
    }
    ring_show(&t, true);
    return;
  }
  pthread_mutex_lock(&client_lock);
  if (client_fd >= 0) {
    struct shm_message m = { { 'X', 'H', 'D', 'F' }, x, y, w, h };
    // Only a helper that is gone loses its socket. A full queue (EAGAIN) or a passing shortage (ENOBUFS, ENOMEM)
    // drops this flush only: the next one names the damage again. On 2026-11-12 (15:35 session) the helper's socket
    // was closed after 7 frames with no line saying why, and the panel stayed dark while iOS drew.
    if (send(client_fd, &m, sizeof m, MSG_NOSIGNAL | MSG_DONTWAIT) < 0 && errno != EAGAIN && errno != EINTR) {
      if (errno == EPIPE || errno == ECONNRESET || errno == ENOTCONN) {
        LOGI("display: the helper's socket is gone (%s): closed", strerror(errno));
        shutdown(client_fd, SHUT_RDWR); client_fd = -1;          // its reader closes it
      } else {
        static unsigned dropped;
        if (dropped++ % 1000 == 0) LOGI("display: a flush to the helper failed (%s): dropped, the socket kept (%u so far)", strerror(errno), dropped);
      }
    }
  }
  pthread_mutex_unlock(&client_lock);
}

void xh_display_close(void)
{
  if (listen_fd >= 0) { close(listen_fd); unlink(socket_path); }
  if (listen2_fd >= 0) { close(listen2_fd); unlink(socket2_path); }
  // The active helper's socket ends now, not when the process does (after the closes, sync() and the rest of the stop): it
  // sees EOF at once, and its layers go. No XHDX: that is for a superseded helper, which must not connect again. This one
  // does, as when a guest restart in place re-execs xnuhost; the socket is unlinked above, so it waits for the next one
  // (a stop ends it by the return's kill or its --wait). The helper's reader thread alone closes the socket.
  pthread_mutex_lock(&client_lock);
  if (client_fd >= 0) shutdown(client_fd, SHUT_RDWR);
  pthread_mutex_unlock(&client_lock);
#if defined(__linux__) && __has_include(<drm/drm.h>)
  if (drm_fd >= 0) { ioctl(drm_fd, DRM_IOCTL_DROP_MASTER, 0); close(drm_fd); }
#endif
}
