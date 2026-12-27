// SPDX-License-Identifier: MIT
// virtio-gpu device (VirtIO 1.2, 5.7).
// 2D: the scanout the guest's display driver presents frames on (UniXNU-droidvm's DroidVMVirtioGpuDisplay.cpp under
// IOMobileFramebufferLegacy); the first frame says the guest is up.
// 3D (xh_virtio_gpu_create_3d): crosvm's DRM native context as UniXNU-droidvm's DroidVMVirtioGpu3D.cpp drives it --
// capset 6, CTX_CREATE, RESOURCE_CREATE_BLOB (HOST3D for a context's shmem, HOST3D_GUEST over guest pages),
// MAP_BLOB answered with MAP_INFO_POOL and the offset in /arm-io/virtio-gpu drm-host-pool, SUBMIT_3D with per-ring
// fences (a fenced command is returned when its fence retires). The renderer is behind gpu3d.h (drm2kgsl on KGSL).
#define _GNU_SOURCE
#include "xnuhost.h"
#include "gpu3d.h"
#include <errno.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <sys/syscall.h>

enum {
  CMD_GET_DISPLAY_INFO = 0x100, CMD_RESOURCE_CREATE_2D, CMD_RESOURCE_UNREF, CMD_SET_SCANOUT, CMD_RESOURCE_FLUSH,
  CMD_TRANSFER_TO_HOST_2D, CMD_RESOURCE_ATTACH_BACKING, CMD_RESOURCE_DETACH_BACKING,
  CMD_GET_CAPSET_INFO = 0x108, CMD_GET_CAPSET = 0x109, CMD_RESOURCE_CREATE_BLOB = 0x10c, CMD_SET_SCANOUT_BLOB = 0x10d,
  CMD_CTX_CREATE = 0x200, CMD_CTX_DESTROY, CMD_CTX_ATTACH_RESOURCE, CMD_CTX_DETACH_RESOURCE,
  CMD_SUBMIT_3D = 0x207, CMD_RESOURCE_MAP_BLOB, CMD_RESOURCE_UNMAP_BLOB,
  RESP_OK_NODATA = 0x1100, RESP_OK_DISPLAY_INFO, RESP_OK_CAPSET_INFO, RESP_OK_CAPSET, RESP_OK_MAP_INFO = 0x1106,
  RESP_ERR_UNSPEC = 0x1200, RESP_ERR_OUT_OF_MEMORY, RESP_ERR_INVALID_SCANOUT_ID, RESP_ERR_INVALID_RESOURCE_ID,
  RESP_ERR_INVALID_CONTEXT_ID, RESP_ERR_INVALID_PARAMETER,
};
enum { FMT_BGRA = 1, FMT_BGRX = 2, FMT_ARGB = 3, FMT_XRGB = 4, FMT_RGBA = 67, FMT_XBGR = 68, FMT_ABGR = 121, FMT_RGBX = 134 };
// Half-float RGBA, 8 bytes a pixel, that the hosted kernel's display scans out as it is (DroidVMVirtioGpuDisplay.cpp staged by
// build-oneios-display: macOS's WindowServer swaps only such surfaces, which the guest used to convert on its CPU inside each
// swap). 'RGhA': values already encoded for the panel, shown clamped to [0, 1] (as macOS-DroidVM's DroidVMDisplay showed them);
// 'RGhL': linear values, encoded as sRGB here. A blob scanout only (SET_SCANOUT_BLOB).
enum { FMT_RGHA = 0x52476841, FMT_RGHL = 0x5247684c };
// 10-bit packed words, 4 bytes a pixel (R in bits 29..20, G 19..10, B 9..0), that the hosted iOS 16 and watchOS kernels' display scans out
// as they are (the guest used to convert them on its CPU inside each swap): 'w30r' (BGR10_XR: the extended-range code, 384 black and
// 894 white, shown clamped, ~2 codes a level) and 'l10r' (ARGB2101010 unorm: 1023 is white). The alpha bits are not shown.
// 'b3a8''s colour plane is the 'w30r' words with a longer stride. A blob scanout only (SET_SCANOUT_BLOB).
enum { FMT_W30R = 0x77333072, FMT_L10R = 0x6c313072 };
static unsigned fmt_bytes(uint32_t format) { return format == FMT_RGHA || format == FMT_RGHL ? 8 : 4; }

typedef struct { uint32_t type, flags; uint64_t fence; uint32_t ctx; uint8_t ring, pad[3]; } gpu_hdr;
typedef struct { uint32_t x, y, w, h; } gpu_rect;
typedef xh_gpu_entry gpu_entry;
enum { FLAG_FENCE = 1, FLAG_RING_IDX = 2, MAP_INFO_POOL = 1u << 31 };
enum { F_VIRGL = 1u << 0, F_RESOURCE_BLOB = 1u << 3, F_CONTEXT_INIT = 1u << 4, F_CREATE_GUEST_HANDLE = 1u << 6 };

#define MAX_RES 64
#define MAX_BACKING 16384              // the guest display's MaxEntries (DroidVMVirtioGpu.h: 64 MiB in 4 KiB pages): a 2D surface of scattered 4 KiB pages (1440x3120 has 4388)
typedef struct {
  uint32_t id, format, width, height;
  uint8_t *pixels;                 // host copy, always B,G,R,X byte order
  gpu_entry *backing;
  unsigned nbacking;
} resource;

#define MAX_CTX 128
// The guest's 3D blobs: DroidVMVirtioGpu3D.cpp MaxBlobEntries, (HugeRequest - sizeof(CreateBlob)) / sizeof(Entry) = (1 MiB - 56) / 16: one entry a page,
// the request at most the 1 MiB serve() takes. It was 16384 (the display's MaxEntries, above) and an 80 MiB blob of single pages (20480 entries:
// Unity2025Poster on upstream's phone, 2026-11-23) was refused. gpu3d.c cuts the udmabuf lists (1024 runs, 64 MiB) from however many entries.
#define MAX_BLOB_ENTRIES (((1u << 20) - 56) / 16)
#define BLOB_SLOTS (1u << 15)          // the blob table's first size: open addressing, linear probing, resource id -> blob
#define BLOB_SLOTS_MAX (1u << 20)      // it doubles at 3/4 full up to this many slots, then blob_add refuses (2026-11-14: a session reached 24,576 blobs
                                       // in the old fixed 32,768 slots, every create answered OUT_OF_MEMORY and backboardd exited)
#define WORKER_IOV 256

// A blob resource. Guest blobs (GUEST: the display's surfaces; HOST3D_GUEST: a context's BOs) keep the guest's
// segments, so a blob can be a scanout; HOST3D blobs (a context's shmem) are the renderer's alone.
typedef struct {
  uint32_t id, ctx, mem;
  uint64_t size;
  gpu_entry *entries;
  unsigned nentries;
  // A slow (not the render server's) context made this blob or attached or detached it (upstream c10334e6): a ctx-0 unref of it
  // then waits behind the slow lane's commands, one of which may be a submit that draws on it. Set where the lane is decided.
  bool slow_used;
} blob;

// A fenced command whose chain goes back to the guest when its context's ring passes the fence.
typedef struct pending {
  struct pending *next;
  uint16_t head;
  uint32_t written, ctx, ring;
  uint64_t fence, gen;
} pending;

// A scanout that is a blob: its geometry in the blob.
typedef struct { uint32_t width, height, format, stride, offset; } scan_t;

typedef struct {
  unsigned width, height;
  resource res[MAX_RES];
  uint32_t scanout_resource, scanout2_resource;   // scanout 0, and scanout 1 (the second display: a blob only)
  bool first_frame;
  // 3D. The worker is the only thread that changes the state above and the tables below. `pl` guards the list of
  // pending fences and the worker's bookkeeping; `gen` (bumped at every device reset) changes under the device's lock.
  xh_gpu3d *b;
  xh_virtio *dev;
  uint32_t ctx[MAX_CTX];               // live context ids
  bool ctx_fast[MAX_CTX];              // that context's commands are the fast lane's (the render server's: "xnu:backboardd")
  blob *blobs;                         // blob_slots of them; id 0 = free
  unsigned nblobs, blob_slots, blob_shift;   // blob_slots is a power of two; blob_shift = 32 - log2(blob_slots), the hash's shift
  // The blobs the host holds (2026-11-13): bytes of the live ones, made and unref'd since the start, and the last line's
  // figures (blob_note). Set where the worker changes the table.
  uint64_t blob_bytes, blobs_made, blobs_unref, blob_note_us, noted_made, noted_unref;
  scan_t scan, scan2;                  // scanout 0 and scanout 1 when they are blobs
  pthread_mutex_t pl;
  pthread_cond_t idle;
  pending *fences;
  uint64_t gen, kicks, served;
  bool reset_requested;
  int wake;                            // eventfd: the control queue was kicked (written from the trap handler)
  // A helper that gives its buffers back late (Galaxy S22, 2026-12-13: about one a second): the flush must not wait
  // for one on the thread that serves every submit and fence. After one wait that ran out, flushes do not wait for
  // RING_STALL_US; the frame they could not show is drawn when a buffer comes back (redraw, set by gpu_ring_free).
  uint64_t ring_stalled_until;         // flush_now_us; the queue's thread only (under cmd)
  bool redraw;                                       // atomic
  bool redraw_view;                                  // atomic: the app wants both panels of a foldable, their newest frames (foldview.c)
  // Two lanes. The queue's thread serves the render server's contexts and every command of no context (the display,
  // the 2D commands) at once, and hands every other context's commands, in their order, to the slow lane's thread.
  // An app that makes 100 blobs at its launch (1-30 ms each on the phone: udmabufs, KGSL's import and bind) then no
  // longer holds back the render server's next frame and the display's flush behind them. `cmd` makes the two take
  // turns at the state above and the renderer (a frame waits for one blob at most, not for all of them): the slow lane
  // starts no command while the fast lane has commands to serve (`fast_waiting`, under `pl`; fast_want).
  pthread_mutex_t cmd;
  pthread_cond_t slow_cv;
  unsigned fast_waiting;
  struct slow_job *slow_head, **slow_tail;
  uint64_t slow_queued, slow_done;
} gpu_state;

typedef struct slow_job {
  struct slow_job *next;
  uint16_t head;
  unsigned n;
  uint64_t gen;
  xh_viov iov[];
} slow_job;

static resource *find(gpu_state *g, uint32_t id)
{
  for (unsigned i = 0; id && i < MAX_RES; i++) if (g->res[i].id == id) return &g->res[i];
  return NULL;
}

static void release(resource *r)
{
  free(r->pixels);
  free(r->backing);
  memset(r, 0, sizeof *r);
}

// Byte order of a format's pixel in guest memory -> B,G,R,X, or R,G,B,X when rgbx (a helper's buffer that asked for it).
// One byte per half-float bit pattern, for 'RGhA' [0] and 'RGhL' [1]: negative values and NaNs give 0, 1.0 and above 255.
static uint8_t half_lut[2][65536];
static pthread_once_t half_once = PTHREAD_ONCE_INIT;

static void half_init(void)
{
  for (unsigned h = 0; h < 65536; h++) {
    unsigned e = (h >> 10) & 31, m = h & 1023;
    float v = e == 0 ? ldexpf((float)m, -24) : e == 31 ? 1.0f : ldexpf((float)(m | 1024), (int)e - 25);
    if ((h & 0x8000) || (e == 31 && m)) v = 0.0f;
    if (v > 1.0f) v = 1.0f;
    float srgb = v <= 0.0031308f ? v * 12.92f : 1.055f * powf(v, 1.0f / 2.4f) - 0.055f;
    half_lut[0][h] = (uint8_t)(v * 255.0f + 0.5f);
    half_lut[1][h] = (uint8_t)(srgb * 255.0f + 0.5f);
  }
}

// 4 pixels of 10-bit words to the display's 4 bytes: XR forms ('w30r'): code <= 384 -> 0, >= 894 -> 255, else (code - 384 + 1) / 2, which is
// min(255, sat(code - 383) >> 1); unorm ('l10r'): (code * 255 + 511) / 1023, which for code < 1024 is (code * 255 + 511) * 1025 >> 20.
static inline uint32_t ch10_xr(uint32_t c) { c = c > 383 ? c - 383 : 0; c >>= 1; return c > 255 ? 255 : c; }
static inline uint32_t ch10_un(uint32_t c) { return ((c * 255 + 511) * 1025) >> 20; }
static inline uint32_t px10(uint32_t w, bool xr, bool rgbx)
{
  uint32_t r = (w >> 20) & 1023, g = (w >> 10) & 1023, b = w & 1023;
  if (xr) { r = ch10_xr(r); g = ch10_xr(g); b = ch10_xr(b); } else { r = ch10_un(r); g = ch10_un(g); b = ch10_un(b); }
  return 0xff000000u | g << 8 | (rgbx ? b << 16 | r : r << 16 | b);
}

static void convert10(uint8_t *to, const uint8_t *from, size_t pixels, bool xr, bool rgbx)
{
  size_t i = 0;
#if defined(__aarch64__)
  const uint32x4_t m = vdupq_n_u32(1023), k383 = vdupq_n_u32(383), k255 = vdupq_n_u32(255), alpha = vdupq_n_u32(0xff000000u);
  for (; i + 4 <= pixels; i += 4) {
    uint32x4_t w = vreinterpretq_u32_u8(vld1q_u8(from + i * 4)), c[3] = { vshrq_n_u32(w, 20), vshrq_n_u32(w, 10), w };
    for (int j = 0; j < 3; j++) {
      c[j] = vandq_u32(c[j], m);
      if (xr) c[j] = vminq_u32(vshrq_n_u32(vqsubq_u32(c[j], k383), 1), k255);
      else c[j] = vshrq_n_u32(vmulq_n_u32(vmlaq_n_u32(vdupq_n_u32(511), c[j], 255), 1025), 20);
    }
    uint32x4_t o = vorrq_u32(vorrq_u32(alpha, vshlq_n_u32(c[1], 8)),
                             rgbx ? vorrq_u32(vshlq_n_u32(c[2], 16), c[0]) : vorrq_u32(vshlq_n_u32(c[0], 16), c[2]));
    vst1q_u8(to + i * 4, vreinterpretq_u8_u32(o));
  }
#endif
  for (; i < pixels; i++) {
    uint32_t w, o;
    memcpy(&w, from + i * 4, 4);
    o = px10(w, xr, rgbx);
    memcpy(to + i * 4, &o, 4);
  }
}

static void convert(uint8_t *to, const uint8_t *from, uint32_t format, size_t pixels, bool rgbx)
{
  if (format == FMT_W30R || format == FMT_L10R) { convert10(to, from, pixels, format == FMT_W30R, rgbx); return; }
  if (format == FMT_RGHA || format == FMT_RGHL) {
    pthread_once(&half_once, half_init);
    const uint8_t *lut = half_lut[format == FMT_RGHL];
    const unsigned red = rgbx ? 0 : 2, blue = rgbx ? 2 : 0;
    for (size_t i = 0; i < pixels; i++, to += 4, from += 8) {
      uint16_t c[3];
      memcpy(c, from, sizeof c);                     // R, G, B (A is not shown)
      to[red] = lut[c[0]]; to[1] = lut[c[1]]; to[blue] = lut[c[2]]; to[3] = 255;
    }
    return;
  }
  if (rgbx) {
    switch (format) {
    case FMT_BGRA: case FMT_BGRX: xh_swap_rb(to, from, pixels); return;
    case FMT_RGBA: case FMT_RGBX: memcpy(to, from, pixels * 4); return;
    case FMT_ARGB: case FMT_XRGB:
      for (size_t i = 0; i < pixels; i++, to += 4, from += 4) { to[0] = from[1]; to[1] = from[2]; to[2] = from[3]; to[3] = from[0]; }
      return;
    default:                       // ABGR, XBGR
      for (size_t i = 0; i < pixels; i++, to += 4, from += 4) { to[0] = from[3]; to[1] = from[2]; to[2] = from[1]; to[3] = from[0]; }
      return;
    }
  }
  switch (format) {
  case FMT_BGRA: case FMT_BGRX: memcpy(to, from, pixels * 4); break;
  case FMT_RGBA: case FMT_RGBX: xh_swap_rb(to, from, pixels); break;
  case FMT_ARGB: case FMT_XRGB:
    for (size_t i = 0; i < pixels; i++, to += 4, from += 4) { to[0] = from[3]; to[1] = from[2]; to[2] = from[1]; to[3] = from[0]; }
    break;
  default:                         // ABGR, XBGR
    for (size_t i = 0; i < pixels; i++, to += 4, from += 4) { to[0] = from[1]; to[1] = from[2]; to[2] = from[3]; to[3] = from[0]; }
  }
}

// Copies `length` bytes at linear `offset` of a resource's backing into `out`.
static bool backing_read(const resource *r, uint64_t offset, uint8_t *out, uint64_t length)
{
  for (unsigned i = 0; i < r->nbacking && length; i++) {
    uint64_t size = r->backing[i].length;
    if (offset >= size) { offset -= size; continue; }
    uint64_t n = size - offset < length ? size - offset : length;
    const uint8_t *p = xh_virtio_translate(r->backing[i].addr + offset, n);
    if (!p) return false;
    memcpy(out, p, n);
    out += n; length -= n; offset = 0;
  }
  return length == 0;
}

// The guest's display driver also scans out the boot framebuffer itself (DroidVMVirtioGpuDisplay.cpp's `boot`
// resource: the kernel console until the compositor's first frame, and later whenever a blank or CPU-copied frame was
// drawn there). That picture is shown like any other, but it is the console's: the guest is ready (session/ready)
// at the first frame of a surface of its own.
static void frame_shown(gpu_state *g, const gpu_entry *entries, unsigned n)
{
  if (g->first_frame || (n && g_info.video[0] && entries[0].addr == g_info.video[0])) return;
  g->first_frame = true;
  xh_guest_ready();
}

static bool rect_ok(const gpu_rect *r, uint32_t w, uint32_t h)
{
  return r->w && r->h && r->x <= w && r->y <= h && r->w <= w - r->x && r->h <= h - r->y;
}

// ---- 3D --------------------------------------------------------------------------------------------------------------
// The top bits of the product: the same hash as before at BLOB_SLOTS (shift 17), one more bit per doubling.
static unsigned blob_hash(unsigned shift, uint32_t id) { return (id * 2654435761u) >> shift; }

static blob *blob_find(gpu_state *g, uint32_t id)
{
  if (!id) return NULL;
  const unsigned mask = g->blob_slots - 1;
  for (unsigned i = blob_hash(g->blob_shift, id); g->blobs[i].id; i = (i + 1) & mask) if (g->blobs[i].id == id) return &g->blobs[i];
  return NULL;
}

// Twice the slots, every blob placed again. The old table stays when the new one cannot be had. Blob pointers from before
// are stale: the command that grows holds none (blob_add is the only caller, and its caller finds its blob afterwards).
static bool blob_grow(gpu_state *g)
{
  if (g->blob_slots >= BLOB_SLOTS_MAX) return false;
  const unsigned slots = g->blob_slots * 2, shift = g->blob_shift - 1, mask = slots - 1;
  blob *table = calloc(slots, sizeof *table);
  if (!table) return false;
  for (unsigned j = 0; j < g->blob_slots; j++) {
    if (!g->blobs[j].id) continue;
    unsigned i = blob_hash(shift, g->blobs[j].id);
    while (table[i].id) i = (i + 1) & mask;
    table[i] = g->blobs[j];
  }
  free(g->blobs);
  g->blobs = table;
  g->blob_slots = slots;
  g->blob_shift = shift;
  LOGI("gpu: blob table: %u slots (%u blobs live)", slots, g->nblobs);
  return true;
}

static blob *blob_add(gpu_state *g, uint32_t id)
{
  if (g->nblobs >= g->blob_slots / 4 * 3 && !blob_grow(g)) return NULL;
  const unsigned mask = g->blob_slots - 1;
  unsigned i = blob_hash(g->blob_shift, id);
  while (g->blobs[i].id) i = (i + 1) & mask;
  g->blobs[i] = (blob){ .id = id };
  g->nblobs++;
  return &g->blobs[i];
}

static void blob_del(gpu_state *g, blob *b)
{
  const unsigned mask = g->blob_slots - 1;
  unsigned i = (unsigned)(b - g->blobs), j = i;
  free(b->entries);
  g->nblobs--;
  g->blob_bytes -= b->size;
  for (;;) {                                         // backward shift: the probe chains stay whole
    g->blobs[i].id = 0;
    for (;;) {
      j = (j + 1) & mask;
      if (!g->blobs[j].id) return;
      unsigned k = blob_hash(g->blob_shift, g->blobs[j].id);
      if (i <= j ? (i < k && k <= j) : (i < k || k <= j)) continue;
      break;
    }
    g->blobs[i] = g->blobs[j];
    i = j;
  }
}

static uint32_t *ctx_find(gpu_state *g, uint32_t id)
{
  for (unsigned i = 0; id && i < MAX_CTX; i++) if (g->ctx[i] == id) return &g->ctx[i];
  return NULL;
}


// The copy of each scanout flush, one log line per 10 s while frames come: `display: 10 s: flushes N, copy mean X us
// max Y us (Z MiB)`. The device's one thread does it, so the guest's next commands (a frame's submissions, its blobs)
// wait behind it.
static uint64_t flush_now_us(void)
{
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

// ---- the frame timeline, on request --------------------------------------------------------------------------------
// While <session>/frames-trace exists (checked once a second from the commands) the device keeps, for the milliseconds
// the file names (3000 when it names none), one record per event in memory, then writes them to
// <session>/frames-trace.txt and removes the request:
//   C  a command: start and end, type, context, fence (when fenced), the lane (f the queue's thread, s the slow one,
//      r a retry), its status
//   R  a context's ring passed a fence (drm2kgsl's retire, any thread)
//   G  a held fenced command given back to the guest
//   K  the guest kicked the control queue (the vCPU's trap)
// Times are CLOCK_MONOTONIC microseconds; a line per record: `t0 kind t1 type ctx fence lane status`. It is for
// finding where a frame waits (2026-11-17: KGSL 57 % busy and no host thread near a core at 74 fps).
enum { TRACE_MAX = 32768, TRACE_US = 3000000 };
typedef struct { uint64_t t0, t1, fence; uint32_t type, ctx, status; char kind, lane; } trace_rec;
static struct {
  pthread_mutex_t lock;
  bool on;
  uint64_t until, checked;
  unsigned n, lost;
  char folder[512];
  trace_rec rec[TRACE_MAX];
} tr = { .lock = PTHREAD_MUTEX_INITIALIZER };

void xh_virtio_gpu_trace_folder(const char *folder)
{
  pthread_mutex_lock(&tr.lock);
  snprintf(tr.folder, sizeof tr.folder, "%s", folder ? folder : "");
  tr.checked = 0;
  pthread_mutex_unlock(&tr.lock);
}

static void trace_add(char kind, uint64_t t0, uint64_t t1, uint32_t type, uint32_t ctx, uint64_t fence, char lane, uint32_t status)
{
  if (!__atomic_load_n(&tr.on, __ATOMIC_RELAXED)) return;
  pthread_mutex_lock(&tr.lock);
  if (tr.on && tr.n < TRACE_MAX) tr.rec[tr.n++] = (trace_rec){ t0, t1, fence, type, ctx, status, kind, lane };
  else if (tr.on) tr.lost++;
  pthread_mutex_unlock(&tr.lock);
}

// From the commands' threads: starts a timeline when asked, writes it out when its time is up.
static void trace_poll(uint64_t now)
{
  char request[540], out[540];
  pthread_mutex_lock(&tr.lock);
  if (!tr.folder[0] || (!tr.on && now - tr.checked < 1000000u)) { pthread_mutex_unlock(&tr.lock); return; }
  snprintf(request, sizeof request, "%s/frames-trace", tr.folder);
  snprintf(out, sizeof out, "%s/frames-trace.txt", tr.folder);
  if (!tr.on) {
    tr.checked = now;
    FILE *f = fopen(request, "r");
    if (f) {
      unsigned ms = 0;                               // the request may name its length in ms (10..20000)
      if (fscanf(f, "%u", &ms) != 1 || ms < 10 || ms > 20000) ms = TRACE_US / 1000u;
      fclose(f);
      tr.n = tr.lost = 0;
      tr.until = now + (uint64_t)ms * 1000u;
      __atomic_store_n(&tr.on, true, __ATOMIC_RELAXED);
      pthread_mutex_unlock(&tr.lock);
      LOGI("gpu: frame timeline: %u ms from now into %s", ms, out);
      return;
    }
    pthread_mutex_unlock(&tr.lock);
    return;
  }
  if (now < tr.until && tr.n < TRACE_MAX) { pthread_mutex_unlock(&tr.lock); return; }
  __atomic_store_n(&tr.on, false, __ATOMIC_RELAXED);
  unsigned n = tr.n, lost = tr.lost;
  FILE *f = fopen(out, "w");
  if (f) {
    fprintf(f, "# t0 kind t1 type ctx fence lane status (CLOCK_MONOTONIC us); %u records, %u lost\n", n, lost);
    for (unsigned i = 0; i < n; i++) {
      const trace_rec *r = &tr.rec[i];
      fprintf(f, "%llu %c %llu 0x%x %u %llu %c 0x%x\n", (unsigned long long)r->t0, r->kind, (unsigned long long)r->t1, r->type, r->ctx,
              (unsigned long long)r->fence, r->lane ? r->lane : '-', r->status);
    }
    if (fclose(f)) f = NULL;
  }
  unlink(request);
  tr.checked = now;
  pthread_mutex_unlock(&tr.lock);
  if (f) LOGI("gpu: frame timeline written: %u records (%u lost) in %s", n, lost, out);
  else LOGE("gpu: frame timeline: %s: %s", out, strerror(errno));
}

static void flush_note(uint64_t took, uint64_t bytes)
{
  static uint64_t since, n, sum, max, total;
  uint64_t now = flush_now_us();
  if (!since) since = now;
  n++; sum += took; total += bytes; if (took > max) max = took;
  if (now - since >= 10000000u) {
    LOGI("display: %llu s: flushes %llu, copy mean %llu us max %llu us (%llu MiB)", (unsigned long long)((now - since) / 1000000u),
         (unsigned long long)n, (unsigned long long)(sum / n), (unsigned long long)max, (unsigned long long)(total >> 20));
    since = now; n = sum = max = total = 0;
  }
}

// Rows y0..y1 of a flushed rectangle straight from the guest's pages into the display's buffer, the blob's segments
// walked once for them: rows lie at rising offsets. (Each row used to be read into a buffer of its own, the segment list
// searched from its start for every row: 3120 rows of a 1440x3120 frame over about 1100 segments of 16 KiB pages.)
static uint32_t copy_rows(const scan_t *sc, const blob *b, const gpu_rect *rect, const xh_display *d, uint32_t w, uint32_t y0, uint32_t y1)
{
  unsigned seg = 0;
  uint64_t seg_start = 0;                            // the blob offset at which entries[seg] begins
  const unsigned bpp = fmt_bytes(sc->format);        // the guest's bytes a pixel (the display's are 4)
  for (uint32_t y = y0; y < y1 && w; y++) {
    uint64_t at = sc->offset + (uint64_t)(rect->y + y) * sc->stride + (uint64_t)rect->x * bpp, left = (uint64_t)w * bpp;
    uint8_t *to = d->pixels + (size_t)(rect->y + y) * d->stride + (size_t)rect->x * 4;
    if (at < seg_start) { seg = 0; seg_start = 0; }  // not expected: rows only rise
    while (left) {
      while (seg < b->nentries && at >= seg_start + b->entries[seg].length) seg_start += b->entries[seg++].length;
      if (seg >= b->nentries) return RESP_ERR_INVALID_PARAMETER;
      uint64_t in = at - seg_start, n = b->entries[seg].length - in < left ? b->entries[seg].length - in : left;
      const uint8_t *from = xh_virtio_translate(b->entries[seg].addr + in, n);
      if (!from || n % bpp) return RESP_ERR_INVALID_PARAMETER;
      convert(to, from, sc->format, (size_t)(n / bpp), d->rgbx);
      to += n / bpp * 4; at += n; left -= n;
    }
  }
  return RESP_OK_NODATA;
}

// The copy on several cores. A whole 1440x3120 frame is 17 MiB: 3.6 ms on one core at 68 frames a second (the 11:43
// session of 2026-11-17), all of it under the command lock, so the guest's next submissions and the slow lane waited
// behind it. Above COPY_SPLIT_BYTES the rows are cut into COPY_CHUNKS pieces that this thread and COPY_HELPERS helper
// threads claim one at a time until none is left; the helpers float (no CPU mask, like the queues' workers). Fixed
// bands of a quarter each (0.1.46) made every flush wait for its slowest helper: in the 12:41 frame timeline 28 of 374
// flushes took 8-14 ms instead of 1.8, a helper on a core busy with iOS's threads (all of xnuhost's threads ran at
// nice 0 beside them). Now a helper that wakes late finds the rows already done, and the helpers run at nice -10.
// A flush that finds the helpers busy (not expected: commands hold the lock) or not started copies alone.
#define COPY_HELPERS 3
#define COPY_CHUNKS 24
#define COPY_SPLIT_BYTES (256u << 10)
#define COPY_NICE (-10)
static struct {
  pthread_mutex_t use, lock;
  pthread_cond_t go, done;
  int state;                                         // 0 not started, 1 running, -1 could not start
  uint64_t word;                                     // the job's number << 32 | the next chunk to claim
  unsigned finished;                                 // chunks of the current job done
  uint32_t status;                                   // the first failure of the current job
  const scan_t *sc; const blob *b; const gpu_rect *rect; const xh_display *d;
  uint32_t w, hgt;
} cp = { .use = PTHREAD_MUTEX_INITIALIZER, .lock = PTHREAD_MUTEX_INITIALIZER, .go = PTHREAD_COND_INITIALIZER, .done = PTHREAD_COND_INITIALIZER };

// A chunk of job `job`, when one is left. The job's fields are written before its number is published, and a job ends
// only when all its chunks are done, so whoever claims a chunk reads its own job's fields.
static bool copy_claim(uint32_t job, unsigned *chunk)
{
  uint64_t word = __atomic_load_n(&cp.word, __ATOMIC_ACQUIRE);
  for (;;) {
    if ((uint32_t)(word >> 32) != job || (uint32_t)word >= COPY_CHUNKS) return false;
    if (__atomic_compare_exchange_n(&cp.word, &word, word + 1, true, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
      *chunk = (uint32_t)word;
      return true;
    }
  }
}

static void copy_claimed(uint32_t job)
{
  unsigned k;
  while (copy_claim(job, &k)) {
    uint32_t s = copy_rows(cp.sc, cp.b, cp.rect, cp.d, cp.w, cp.hgt * k / COPY_CHUNKS, cp.hgt * (k + 1) / COPY_CHUNKS);
    if (s != RESP_OK_NODATA) {
      uint32_t ok = RESP_OK_NODATA;
      __atomic_compare_exchange_n(&cp.status, &ok, s, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }
    if (__atomic_add_fetch(&cp.finished, 1, __ATOMIC_ACQ_REL) == COPY_CHUNKS) {
      pthread_mutex_lock(&cp.lock);
      pthread_cond_signal(&cp.done);
      pthread_mutex_unlock(&cp.lock);
    }
  }
}

// This thread before the copy's work: ahead of iOS's threads on a shared core (xnuhost runs as root).
static void copy_priority(const char *what)
{
  if (setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), COPY_NICE)) LOGI("display: %s at nice %d: %s", what, COPY_NICE, strerror(errno));
}

static void *copy_helper(void *arg)
{
  (void)arg;
  uint32_t seen = 0;
  pthread_setname_np(pthread_self(), "xnuhost-copy");
  copy_priority("a copy helper");
  xh_thread_register("xnuhost-copy", false);
  for (;;) {
    pthread_mutex_lock(&cp.lock);
    while ((uint32_t)(__atomic_load_n(&cp.word, __ATOMIC_ACQUIRE) >> 32) == seen) pthread_cond_wait(&cp.go, &cp.lock);
    seen = (uint32_t)(__atomic_load_n(&cp.word, __ATOMIC_ACQUIRE) >> 32);
    pthread_mutex_unlock(&cp.lock);
    copy_claimed(seen);
  }
  return NULL;
}

static bool helpers_ready(void)
{
  if (cp.state) return cp.state > 0;
  for (unsigned i = 0; i < COPY_HELPERS; i++) {
    pthread_t thread;
    if (pthread_create(&thread, NULL, copy_helper, NULL)) {
      LOGE("display: copy helper %u: %s; this thread copies alone", i, strerror(errno));
      cp.state = -1;                                 // the ones started wait for a job that never comes
      return false;
    }
    pthread_detach(thread);
  }
  cp.state = 1;
  return true;
}

static uint32_t copy_rect(const scan_t *sc, const blob *b, const gpu_rect *rect, const xh_display *d, uint32_t w, uint32_t hgt)
{
  if ((uint64_t)w * hgt * 4 < COPY_SPLIT_BYTES || hgt < COPY_CHUNKS || pthread_mutex_trylock(&cp.use))
    return copy_rows(sc, b, rect, d, w, 0, hgt);
  if (!helpers_ready()) { pthread_mutex_unlock(&cp.use); return copy_rows(sc, b, rect, d, w, 0, hgt); }
  cp.sc = sc; cp.b = b; cp.rect = rect; cp.d = d; cp.w = w; cp.hgt = hgt;
  __atomic_store_n(&cp.status, RESP_OK_NODATA, __ATOMIC_RELAXED);
  __atomic_store_n(&cp.finished, 0, __ATOMIC_RELAXED);
  pthread_mutex_lock(&cp.lock);
  uint32_t job = (uint32_t)(__atomic_load_n(&cp.word, __ATOMIC_RELAXED) >> 32) + 1;
  if (!job) job = 1;                                 // 0 is the helpers' "nothing seen yet"
  __atomic_store_n(&cp.word, (uint64_t)job << 32, __ATOMIC_RELEASE);
  pthread_cond_broadcast(&cp.go);
  pthread_mutex_unlock(&cp.lock);
  copy_claimed(job);
  pthread_mutex_lock(&cp.lock);
  while (__atomic_load_n(&cp.finished, __ATOMIC_ACQUIRE) < COPY_CHUNKS) pthread_cond_wait(&cp.done, &cp.lock);
  pthread_mutex_unlock(&cp.lock);
  uint32_t status = __atomic_load_n(&cp.status, __ATOMIC_ACQUIRE);
  pthread_mutex_unlock(&cp.use);
  return status;
}

// RESOURCE_FLUSH of a blob: when it is the scanout (SET_SCANOUT_BLOB), its rows go from the guest's pages to the display:
// straight into a free buffer of the display helper's when it shows its own (the whole frame: they take turns, so a buffer
// holds a frame from some flushes before), else into xnuhost's frame for the helper to copy (the flushed rectangle).
#define RING_WAIT_MS 100
#define RING_STALL_US 2000000
static uint32_t flush_blob2(gpu_state *g, const blob *b, const gpu_rect *rect);
static uint32_t flush_shown(gpu_state *g, const scan_t *sc, const blob *b, const gpu_rect *rect);
// A foldable's panel, whole, into a buffer of the app's picture of the fold (foldview.c).
static void flush_view(unsigned panel, const scan_t *sc, const blob *b)
{
  xh_display to;
  if (!xh_foldview_take(panel, &to)) return;
  const gpu_rect whole = { 0, 0, sc->width, sc->height };
  const uint32_t w = sc->width < to.width ? sc->width : to.width, hgt = sc->height < to.height ? sc->height : to.height;
  xh_foldview_give(panel, &to, copy_rect(sc, b, &whole, &to, w, hgt) == RESP_OK_NODATA);
}

static uint32_t flush_blob(gpu_state *g, const blob *b, const gpu_rect *rect)
{
  if (xh_fold_on()) {
    // A foldable: either scanout goes to the one output when its panel is lit, and costs nothing when it is not.
    const unsigned panel = g->scanout2_resource && b->id == g->scanout2_resource && g->scan2.width ? 1 : 0;
    const scan_t *sc = panel ? &g->scan2 : &g->scan;
    if (!panel && (b->id != g->scanout_resource || !sc->width)) return RESP_OK_NODATA;
    if (!rect_ok(rect, sc->width, sc->height)) return RESP_ERR_INVALID_PARAMETER;
    xh_fold_drawn(panel);
    if (xh_foldview_wanted()) flush_view(panel, sc, b);
    return panel == xh_fold_lit() ? flush_shown(g, sc, b, rect) : RESP_OK_NODATA;
  }
  uint32_t status2 = RESP_OK_NODATA;
  if (g->scanout2_resource && b->id == g->scanout2_resource && g->scan2.width) {
    status2 = flush_blob2(g, b, rect);
    if (b->id != g->scanout_resource) return status2;
  }
  if (b->id != g->scanout_resource || !g->scan.width) return status2;
  if (!rect_ok(rect, g->scan.width, g->scan.height)) return RESP_ERR_INVALID_PARAMETER;
  const uint32_t status = flush_shown(g, &g->scan, b, rect);
  return status ? status : status2;
}

// The flushed scanout onto the display's frame.
static uint32_t flush_shown(gpu_state *g, const scan_t *sc, const blob *b, const gpu_rect *rect)
{
  xh_display taken, *d = xh_display_get();
  if (!d || !d->pixels) return RESP_OK_NODATA;
  const uint64_t t0 = flush_now_us();
  const int wait = t0 < g->ring_stalled_until ? 0 : RING_WAIT_MS;
  const int took = xh_display_ring_take(&taken, wait);
  if (took < 0) {                                    // the helper's buffers are all still shown: this frame is not, for now
    if (wait) g->ring_stalled_until = flush_now_us() + RING_STALL_US;
    return RESP_OK_NODATA;
  }
  const bool ringed = took > 0;
  gpu_rect whole = { 0, 0, sc->width, sc->height };
  if (ringed) { d = &taken; rect = &whole; }
  uint32_t w = rect->x < d->width ? (rect->w < d->width - rect->x ? rect->w : d->width - rect->x) : 0;
  uint32_t hgt = rect->y < d->height ? (rect->h < d->height - rect->y ? rect->h : d->height - rect->y) : 0;
  uint32_t status = w && hgt ? copy_rect(sc, b, rect, d, w, hgt) : RESP_OK_NODATA;
  const bool shown = status == RESP_OK_NODATA && w && hgt;
  if (ringed) xh_display_ring_show(&taken, shown);
  flush_note(flush_now_us() - t0, (uint64_t)w * hgt * 4);
  if (shown) {
    if (!ringed) xh_display_flush(rect->x, rect->y, w, hgt);
    xh_frame_flush(t0);                              // frame_path.c: the flush's own time and a frame for its line (off: one branch)
    frame_shown(g, b->entries, b->nentries);
  }
  return status;
}

// RESOURCE_FLUSH of the blob that is scanout 1, the second display: its rows go into display.c's second frame, which the display
// helper's second thread shows on the monitor. No buffers of the helper's own, no fence: 1920x1080 a frame.
static uint32_t flush_blob2(gpu_state *g, const blob *b, const gpu_rect *rect)
{
  xh_display *d = xh_display2_get();
  if (!d || !d->pixels) return RESP_OK_NODATA;
  if (!rect_ok(rect, g->scan2.width, g->scan2.height)) return RESP_ERR_INVALID_PARAMETER;
  uint32_t w = rect->x < d->width ? (rect->w < d->width - rect->x ? rect->w : d->width - rect->x) : 0;
  uint32_t hgt = rect->y < d->height ? (rect->h < d->height - rect->y ? rect->h : d->height - rect->y) : 0;
  uint32_t status = w && hgt ? copy_rect(&g->scan2, b, rect, d, w, hgt) : RESP_OK_NODATA;
  if (status == RESP_OK_NODATA && w && hgt) xh_display2_flush(rect->x, rect->y, w, hgt);
  return status;
}

static void push_pending(gpu_state *g, pending *p)
{
  xh_virtio_lock(g->dev);
  if (p->gen == g->gen) xh_virtio_push(g->dev, 0, p->head, p->written);       // a chain from before a reset is the old queue's
  xh_virtio_unlock(g->dev);
  free(p);
}

// Takes the pending fences that match off the list and returns their commands. ring < 0: every ring of the context.
static void retire(gpu_state *g, uint32_t ctx, int ring, uint64_t fence)
{
  pending *done = NULL, **tail = &done;
  pthread_mutex_lock(&g->pl);
  for (pending **link = &g->fences; *link;) {
    pending *p = *link;
    if (p->ctx == ctx && (ring < 0 || (p->ring == (uint32_t)ring && p->fence <= fence))) { *link = p->next; p->next = NULL; *tail = p; tail = &p->next; }
    else link = &p->next;
  }
  pthread_mutex_unlock(&g->pl);
  if (__atomic_load_n(&tr.on, __ATOMIC_RELAXED)) {
    uint64_t now = flush_now_us();
    trace_add('R', now, 0, 0, ctx, fence, ring < 0 ? '*' : (char)('0' + (ring & 7)), 0);
    for (pending *p = done; p; p = p->next) trace_add('G', now, 0, 0, p->ctx, p->fence, (char)('0' + (p->ring & 7)), 0);
  }
  while (done) { pending *p = done; done = p->next; push_pending(g, p); }
}

static void gpu_retire(xh_virtio *dev, uint32_t ctx, uint32_t ring, uint64_t fence)
{
  retire(xh_virtio_opaque(dev), ctx, (int)ring, fence);
}

// The 3D commands and the blob ones. 0: not one of them (command() goes on to the 2D ones).
static uint32_t command3d(gpu_state *g, const gpu_hdr *h, const uint8_t *body, size_t left, uint8_t *resp, size_t resp_max, size_t *resp_size)
{
  xh_gpu3d *b = g->b;
  uint32_t a[4];
  switch (h->type) {
  case CMD_GET_CAPSET_INFO: {
    if (left < 8 || resp_max < sizeof *h + 16) return RESP_ERR_INVALID_PARAMETER;
    memcpy(a, body, 4);
    uint32_t info[4] = { 0 };
    if (b && a[0] < b->capset_count(b)) b->capset_info(b, a[0], &info[0], &info[1], &info[2]);
    memcpy(resp + sizeof *h, info, sizeof info);
    *resp_size = sizeof *h + 16;
    return RESP_OK_CAPSET_INFO;
  }
  case CMD_GET_CAPSET: {
    if (left < 8) return RESP_ERR_INVALID_PARAMETER;
    memcpy(a, body, 8);
    size_t n = b ? b->capset(b, a[0], a[1], resp + sizeof *h, resp_max - sizeof *h) : 0;
    if (!n) return RESP_ERR_INVALID_PARAMETER;
    *resp_size = sizeof *h + n;
    return RESP_OK_CAPSET;
  }
  case CMD_CTX_CREATE: {
    if (left < 8) return RESP_ERR_INVALID_PARAMETER;
    memcpy(a, body, 8);
    size_t name = left - 8 < 64 ? left - 8 : 64;
    if (a[0] < name) name = a[0];
    if (!b || !h->ctx || ctx_find(g, h->ctx)) return RESP_ERR_INVALID_CONTEXT_ID;
    uint32_t *slot = NULL;
    for (unsigned i = 0; i < MAX_CTX && !slot; i++) if (!g->ctx[i]) slot = &g->ctx[i];
    if (!slot) return RESP_ERR_OUT_OF_MEMORY;
    int r = b->ctx_create(b, h->ctx, a[1] & 0xff, (const char *)body + 8, name);
    if (r) return r == -ENOMEM ? RESP_ERR_OUT_OF_MEMORY : RESP_ERR_UNSPEC;
    *slot = h->ctx;
    g->ctx_fast[slot - g->ctx] = name >= 14 && !memcmp(body + 8, "xnu:backboardd", 14);
    return RESP_OK_NODATA;
  }
  case CMD_CTX_DESTROY: {
    uint32_t *slot = ctx_find(g, h->ctx);
    if (!slot) return RESP_ERR_INVALID_CONTEXT_ID;
    b->ctx_destroy(b, h->ctx);
    *slot = 0;
    retire(g, h->ctx, -1, 0);                        // its rings are gone: nothing would retire these
    return RESP_OK_NODATA;
  }
  case CMD_SUBMIT_3D: {
    if (left < 8) return RESP_ERR_INVALID_PARAMETER;
    memcpy(a, body, 4);
    if (!ctx_find(g, h->ctx)) return RESP_ERR_INVALID_CONTEXT_ID;
    if (!a[0] || a[0] > left - 8) return RESP_ERR_INVALID_PARAMETER;
    return b->submit(b, h->ctx, body + 8, a[0]) ? RESP_ERR_UNSPEC : RESP_OK_NODATA;
  }
  case CMD_RESOURCE_CREATE_BLOB: {
    uint64_t wide[2];
    if (left < 32) return RESP_ERR_INVALID_PARAMETER;
    memcpy(a, body, 16);                             // resource, blob_mem, blob_flags, nr_entries
    memcpy(wide, body + 16, 16);                     // blob_id, size
    if (!a[0] || find(g, a[0]) || blob_find(g, a[0])) return RESP_ERR_INVALID_RESOURCE_ID;
    bool guest = a[1] == XH_GPU_BLOB_GUEST || a[1] == XH_GPU_BLOB_HOST3D_GUEST, host = a[1] == XH_GPU_BLOB_HOST3D || a[1] == XH_GPU_BLOB_HOST3D_GUEST;
    if ((!guest && !host) || !wide[1] || a[3] > MAX_BLOB_ENTRIES || (guest ? !a[3] : a[3] != 0) || left - 32 < (size_t)a[3] * sizeof(gpu_entry)) return RESP_ERR_INVALID_PARAMETER;
    if (host && !ctx_find(g, h->ctx)) return RESP_ERR_INVALID_CONTEXT_ID;
    gpu_entry *entries = NULL;
    if (guest) {
      // The segments are guest RAM, whole host pages each (udmabuf takes nothing else), and cover the blob.
      uint64_t total = 0;
      if (!(entries = malloc(a[3] * sizeof *entries))) return RESP_ERR_OUT_OF_MEMORY;
      memcpy(entries, body + 32, a[3] * sizeof *entries);
      for (unsigned i = 0; i < a[3]; i++) {
        if (!entries[i].length || ((entries[i].addr | entries[i].length) & 0xfff) || !xh_virtio_translate(entries[i].addr, entries[i].length)) { free(entries); return RESP_ERR_INVALID_PARAMETER; }
        total += entries[i].length;
      }
      if (total < wide[1]) { free(entries); return RESP_ERR_INVALID_PARAMETER; }
    }
    blob *nb = blob_add(g, a[0]);
    if (!nb) { free(entries); return RESP_ERR_OUT_OF_MEMORY; }
    // The renderer makes every blob of a context, and a display blob it may be asked to attach to one later.
    int r = b && (host || (a[2] & XH_GPU_BLOB_FLAG_GUEST_HANDLE)) ? b->create_blob(b, host ? h->ctx : 0, a[0], a[1], a[2], wide[0], wide[1], entries, a[3]) : 0;
    if (r && host) { nb->entries = entries; blob_del(g, nb); return r == -ENOMEM ? RESP_ERR_OUT_OF_MEMORY : RESP_ERR_UNSPEC; }
    nb->ctx = host ? h->ctx : 0; nb->mem = a[1]; nb->size = wide[1]; nb->entries = entries; nb->nentries = a[3];
    // Set here, not at the lane's decision: a create of a slow context runs on the slow lane, so this is when the blob enters the
    // table. Until then slow_lane() finds the id unknown and sends an unref of it to the slow lane too (behind this create); from
    // now on it finds the flag. Both happen under `cmd`, so the two are in arrival order.
    for (unsigned i = 0; host && i < MAX_CTX; i++) if (g->ctx[i] == h->ctx) nb->slow_used = !g->ctx_fast[i];
    g->blob_bytes += wide[1];
    g->blobs_made++;
    return RESP_OK_NODATA;
  }
  case CMD_RESOURCE_MAP_BLOB: {
    if (left < 16 || resp_max < sizeof *h + 8) return RESP_ERR_INVALID_PARAMETER;
    memcpy(a, body, 4);
    blob *bl = blob_find(g, a[0]);
    if (!bl) return RESP_ERR_INVALID_RESOURCE_ID;
    uint64_t offset = 0;
    uint32_t info[2] = { 0 };
    // Only what lies in the pool can be mapped: the guest maps pool base + offset from its own RAM.
    if (!b || bl->mem != XH_GPU_BLOB_HOST3D || b->map_blob(b, a[0], &offset, &info[0]) || offset > UINT32_MAX) return RESP_ERR_INVALID_PARAMETER;
    info[0] |= MAP_INFO_POOL;
    info[1] = (uint32_t)offset;
    memcpy(resp + sizeof *h, info, sizeof info);
    *resp_size = sizeof *h + 8;
    return RESP_OK_MAP_INFO;
  }
  case CMD_RESOURCE_UNMAP_BLOB:
    if (left < 4) return RESP_ERR_INVALID_PARAMETER;
    memcpy(a, body, 4);
    return blob_find(g, a[0]) ? RESP_OK_NODATA : RESP_ERR_INVALID_RESOURCE_ID;
  case CMD_CTX_ATTACH_RESOURCE: case CMD_CTX_DETACH_RESOURCE: {
    if (left < 4) return RESP_ERR_INVALID_PARAMETER;
    memcpy(a, body, 4);
    if (!ctx_find(g, h->ctx)) return RESP_ERR_INVALID_CONTEXT_ID;
    if (!blob_find(g, a[0])) return RESP_ERR_INVALID_RESOURCE_ID;
    return b->attach(b, h->ctx, a[0], h->type == CMD_CTX_ATTACH_RESOURCE) ? RESP_ERR_UNSPEC : RESP_OK_NODATA;
  }
  case CMD_RESOURCE_UNREF: {
    if (left < 4) return RESP_ERR_INVALID_PARAMETER;
    memcpy(a, body, 4);
    blob *bl = blob_find(g, a[0]);
    if (!bl) return 0;                               // a 2D resource, or nothing
    if (g->scanout_resource == a[0]) { g->scanout_resource = 0; g->scan.width = 0; }
    if (g->scanout2_resource == a[0]) { g->scanout2_resource = 0; g->scan2.width = 0; }
    if (b) b->unref(b, a[0]);
    blob_del(g, bl);
    g->blobs_unref++;
    return RESP_OK_NODATA;
  }
  case CMD_SET_SCANOUT_BLOB: {
    gpu_rect rect;
    uint32_t v[14];                                  // scanout, resource, width, height, format, padding, strides[4], offsets[4]
    if (left < 16 + sizeof v) return RESP_ERR_INVALID_PARAMETER;
    memcpy(&rect, body, 16);
    memcpy(v, body + 16, sizeof v);
    if (v[0] > 1 || (v[0] == 1 && !xh_display2_mode(NULL, NULL, NULL))) return RESP_ERR_INVALID_SCANOUT_ID;
    uint32_t *scanout_resource = v[0] ? &g->scanout2_resource : &g->scanout_resource;
    scan_t *scan = v[0] ? &g->scan2 : &g->scan;
    if (v[1] == 0) { *scanout_resource = 0; scan->width = 0; return RESP_OK_NODATA; }
    blob *bl = blob_find(g, v[1]);
    if (!bl || !bl->entries) return RESP_ERR_INVALID_RESOURCE_ID;
    if (v[4] != FMT_BGRA && v[4] != FMT_BGRX && v[4] != FMT_ARGB && v[4] != FMT_XRGB && v[4] != FMT_RGBA && v[4] != FMT_XBGR &&
        v[4] != FMT_ABGR && v[4] != FMT_RGBX && v[4] != FMT_RGHA && v[4] != FMT_RGHL &&
        v[4] != FMT_W30R && v[4] != FMT_L10R) return RESP_ERR_INVALID_PARAMETER;
    const uint64_t bpp = fmt_bytes(v[4]);
    if (!v[2] || !v[3] || v[2] > 16384 || v[3] > 16384 || v[6] < v[2] * bpp || !rect_ok(&rect, v[2], v[3]) ||
        v[10] + (uint64_t)(v[3] - 1) * v[6] + (uint64_t)v[2] * bpp > bl->size) return RESP_ERR_INVALID_PARAMETER;
    *scanout_resource = v[1];
    scan->width = v[2]; scan->height = v[3]; scan->format = v[4]; scan->stride = v[6]; scan->offset = v[10];
    return RESP_OK_NODATA;
  }
  }
  return 0;
}

// The blobs the host holds, one line per 10 s while they change: `gpu: 10 s: host blobs N (M MiB), made +A unref'd +B`.
// Against the guest's `oneios-gpu-memory` live count (and the sum of its own and wired MiB): the host holding more than
// the guest has live is blobs the guest released and the host kept; the same is the guest's own holding.
static void blob_note(gpu_state *g)
{
  uint64_t now = flush_now_us();
  if (!g->blob_note_us) g->blob_note_us = now;
  if (now - g->blob_note_us < 10000000u) return;
  if (g->blobs_made != g->noted_made || g->blobs_unref != g->noted_unref)
    LOGI("gpu: %llu s: host blobs %u (%llu MiB), made +%llu unref'd +%llu", (unsigned long long)((now - g->blob_note_us) / 1000000u),
         g->nblobs, (unsigned long long)(g->blob_bytes >> 20), (unsigned long long)(g->blobs_made - g->noted_made),
         (unsigned long long)(g->blobs_unref - g->noted_unref));
  g->blob_note_us = now;
  g->noted_made = g->blobs_made;
  g->noted_unref = g->blobs_unref;
}

static uint32_t command(gpu_state *g, const uint8_t *req, size_t size, uint8_t *resp, size_t resp_max, size_t *resp_size)
{
  const gpu_hdr *h = (const gpu_hdr *)req;
  const uint8_t *body = req + sizeof *h;
  size_t left = size - sizeof *h;
  *resp_size = sizeof *h;
  if (g->blobs) {
    blob_note(g);
    uint32_t status = command3d(g, h, body, left, resp, resp_max, resp_size);
    if (status) return status;
  }
  switch (h->type) {
  case CMD_GET_DISPLAY_INFO: {
    if (resp_max < sizeof *h + 16 * 24) return RESP_ERR_UNSPEC;
    memset(resp + sizeof *h, 0, 16 * 24);
    uint32_t mode[6] = { 0, 0, g->width, g->height, 1, 0 };
    memcpy(resp + sizeof *h, mode, sizeof mode);
    unsigned width2, height2;
    if (xh_display2_mode(&width2, &height2, NULL)) {         // the second display: scanout 1, its frame's size; enabled while a monitor is connected
      uint32_t second[6] = { 0, 0, width2, height2, xh_display2_connected() ? 1 : 0, 0 };
      memcpy(resp + sizeof *h + sizeof mode, second, sizeof second);
    }
    *resp_size = sizeof *h + 16 * 24;
    return RESP_OK_DISPLAY_INFO;
  }
  case CMD_RESOURCE_CREATE_2D: {
    uint32_t a[4];
    if (left < 16) return RESP_ERR_INVALID_PARAMETER;
    memcpy(a, body, 16);
    if (!a[0] || find(g, a[0]) || (g->blobs && blob_find(g, a[0]))) return RESP_ERR_INVALID_RESOURCE_ID;
    if (!a[2] || !a[3] || a[2] > 16384 || a[3] > 16384) return RESP_ERR_INVALID_PARAMETER;
    // The half-float 'RGhA' / 'RGhL' too (asoft-gpu=remote: iOS 27's render server swaps them once the reims Metal device renders,
    // and this 2D device is the only scanout then): 8 bytes a pixel in the guest's backing, the resource keeps them converted.
    if (a[1] != FMT_BGRA && a[1] != FMT_BGRX && a[1] != FMT_ARGB && a[1] != FMT_XRGB && a[1] != FMT_RGBA &&
        a[1] != FMT_XBGR && a[1] != FMT_ABGR && a[1] != FMT_RGBX && a[1] != FMT_RGHA && a[1] != FMT_RGHL) return RESP_ERR_INVALID_PARAMETER;
    resource *r = NULL;
    for (unsigned i = 0; i < MAX_RES && !r; i++) if (!g->res[i].id) r = &g->res[i];
    if (!r) return RESP_ERR_OUT_OF_MEMORY;
    r->pixels = calloc((size_t)a[2] * a[3], 4);
    if (!r->pixels) return RESP_ERR_OUT_OF_MEMORY;
    r->id = a[0]; r->format = a[1]; r->width = a[2]; r->height = a[3];
    return RESP_OK_NODATA;
  }
  case CMD_RESOURCE_UNREF: {
    uint32_t id;
    if (left < 4) return RESP_ERR_INVALID_PARAMETER;
    memcpy(&id, body, 4);
    resource *r = find(g, id);
    if (!r) return RESP_ERR_INVALID_RESOURCE_ID;
    if (g->scanout_resource == id) g->scanout_resource = 0;
    if (g->scanout2_resource == id) g->scanout2_resource = 0;
    release(r);
    return RESP_OK_NODATA;
  }
  case CMD_RESOURCE_ATTACH_BACKING: {
    uint32_t a[2];
    if (left < 8) return RESP_ERR_INVALID_PARAMETER;
    memcpy(a, body, 8);
    resource *r = find(g, a[0]);
    if (!r) return RESP_ERR_INVALID_RESOURCE_ID;
    if (!a[1] || a[1] > MAX_BACKING || left - 8 < (size_t)a[1] * sizeof(gpu_entry)) return RESP_ERR_INVALID_PARAMETER;
    gpu_entry *entries = malloc(a[1] * sizeof *entries);
    if (!entries) return RESP_ERR_OUT_OF_MEMORY;
    memcpy(entries, body + 8, a[1] * sizeof *entries);
    free(r->backing);
    r->backing = entries;
    r->nbacking = a[1];
    return RESP_OK_NODATA;
  }
  case CMD_RESOURCE_DETACH_BACKING: {
    uint32_t id;
    if (left < 4) return RESP_ERR_INVALID_PARAMETER;
    memcpy(&id, body, 4);
    resource *r = find(g, id);
    if (!r) return RESP_ERR_INVALID_RESOURCE_ID;
    free(r->backing);
    r->backing = NULL;
    r->nbacking = 0;
    return RESP_OK_NODATA;
  }
  case CMD_SET_SCANOUT: {
    gpu_rect rect;
    uint32_t a[2];
    if (left < 24) return RESP_ERR_INVALID_PARAMETER;
    memcpy(&rect, body, 16);
    memcpy(a, body + 16, 8);
    if (a[0] > 1 || (a[0] == 1 && !xh_display2_mode(NULL, NULL, NULL))) return RESP_ERR_INVALID_SCANOUT_ID;
    uint32_t *scanout_resource = a[0] ? &g->scanout2_resource : &g->scanout_resource;
    scan_t *scan = a[0] ? &g->scan2 : &g->scan;
    if (a[1] == 0) { *scanout_resource = 0; return RESP_OK_NODATA; }      // scanout disabled
    resource *r = find(g, a[1]);
    if (!r) return RESP_ERR_INVALID_RESOURCE_ID;
    if (!rect_ok(&rect, r->width, r->height)) return RESP_ERR_INVALID_PARAMETER;
    *scanout_resource = a[1];
    scan->width = 0;
    return RESP_OK_NODATA;
  }
  case CMD_TRANSFER_TO_HOST_2D: {
    gpu_rect rect;
    uint64_t offset;
    uint32_t id;
    if (left < 28) return RESP_ERR_INVALID_PARAMETER;
    memcpy(&rect, body, 16);
    memcpy(&offset, body + 16, 8);
    memcpy(&id, body + 24, 4);
    resource *r = find(g, id);
    if (!r) return RESP_ERR_INVALID_RESOURCE_ID;
    if (!rect_ok(&rect, r->width, r->height) || !r->backing) return RESP_ERR_INVALID_PARAMETER;
    const uint64_t bpp = fmt_bytes(r->format);                  // the backing's bytes a pixel (the resource keeps 4)
    uint8_t *row = malloc((size_t)rect.w * bpp);
    if (!row) return RESP_ERR_OUT_OF_MEMORY;
    uint32_t status = RESP_OK_NODATA;
    for (uint32_t y = 0; y < rect.h; y++) {
      // `offset` is where the rectangle's first pixel is in the backing; rows follow at the resource's stride.
      if (!backing_read(r, offset + (uint64_t)y * r->width * bpp, row, (uint64_t)rect.w * bpp)) { status = RESP_ERR_INVALID_PARAMETER; break; }
      convert(r->pixels + ((size_t)(rect.y + y) * r->width + rect.x) * 4, row, r->format, rect.w, false);
    }
    free(row);
    return status;
  }
  case CMD_RESOURCE_FLUSH: {
    gpu_rect rect;
    uint32_t id;
    if (left < 20) return RESP_ERR_INVALID_PARAMETER;
    memcpy(&rect, body, 16);
    memcpy(&id, body + 16, 4);
    if (g->blobs && blob_find(g, id)) return flush_blob(g, blob_find(g, id), &rect);
    resource *r = find(g, id);
    if (!r) return RESP_ERR_INVALID_RESOURCE_ID;
    if (!rect_ok(&rect, r->width, r->height)) return RESP_ERR_INVALID_PARAMETER;
    xh_display *d = xh_display_get();
    if (xh_fold_on() && xh_fold_lit()) d = NULL;       // the frame is the inner panel's: scanout 1 below
    if (id == g->scanout_resource && xh_fold_on()) xh_fold_drawn(0);
    if (id == g->scanout_resource && d && d->pixels) {
      uint32_t w = rect.x < d->width ? (rect.w < d->width - rect.x ? rect.w : d->width - rect.x) : 0;
      uint32_t hgt = rect.y < d->height ? (rect.h < d->height - rect.y ? rect.h : d->height - rect.y) : 0;
      for (uint32_t y = 0; y < hgt && w; y++)
        memcpy(d->pixels + (size_t)(rect.y + y) * d->stride + (size_t)rect.x * 4,
               r->pixels + ((size_t)(rect.y + y) * r->width + rect.x) * 4, (size_t)w * 4);
      if (w && hgt) xh_display_flush(rect.x, rect.y, w, hgt);
      frame_shown(g, r->backing, r->nbacking);
    }
    xh_display *d2 = xh_display2_get();
    if (id == g->scanout2_resource && id && xh_fold_on()) { xh_fold_drawn(1); if (!xh_fold_lit()) d2 = NULL; }
    if (g->scanout2_resource && id == g->scanout2_resource && d2 && d2->pixels) {         // the second display's 2D scanout
      uint32_t w = rect.x < d2->width ? (rect.w < d2->width - rect.x ? rect.w : d2->width - rect.x) : 0;
      uint32_t hgt = rect.y < d2->height ? (rect.h < d2->height - rect.y ? rect.h : d2->height - rect.y) : 0;
      for (uint32_t y = 0; y < hgt && w; y++)
        memcpy(d2->pixels + (size_t)(rect.y + y) * d2->stride + (size_t)rect.x * 4,
               r->pixels + ((size_t)(rect.y + y) * r->width + rect.x) * 4, (size_t)w * 4);
      if (w && hgt) xh_display2_flush(rect.x, rect.y, w, hgt);
    }
    return RESP_OK_NODATA;
  }
  }
  return RESP_ERR_UNSPEC;
}

// Runs the command of a chain and writes its response. Returns the response's length (0: a chain that is no command)
// and the command's header in `in`.
static int64_t serve(gpu_state *g, unsigned queue, xh_viov *iov, unsigned n, gpu_hdr *in, uint32_t *status)
{
  // Gather the readable parts (the command), find the writable ones (the response).
  size_t req_size = 0, resp_max = 0;
  for (unsigned i = 0; i < n; i++) { if (iov[i].writable) resp_max += iov[i].length; else req_size += iov[i].length; }
  if (req_size < sizeof(gpu_hdr) || req_size > (1u << 20) || resp_max < sizeof(gpu_hdr)) return 0;
  uint8_t *req = malloc(req_size), *resp = calloc(1, resp_max < 4096 ? 4096 : resp_max);
  if (!req || !resp) { free(req); free(resp); return 0; }
  size_t at = 0;
  for (unsigned i = 0; i < n; i++) if (!iov[i].writable) { memcpy(req + at, iov[i].data, iov[i].length); at += iov[i].length; }
  size_t resp_size = sizeof(gpu_hdr);
  gpu_hdr out = { 0 };
  memcpy(in, req, sizeof *in);
  out.type = queue == 0 ? command(g, req, req_size, resp, resp_max, &resp_size) : RESP_OK_NODATA;     // cursor queue: accepted, not drawn
  if (in->flags & FLAG_FENCE) { out.flags = in->flags & (FLAG_FENCE | FLAG_RING_IDX); out.fence = in->fence; out.ctx = in->ctx; out.ring = in->ring; }
  memcpy(resp, &out, sizeof out);
  if (resp_size > resp_max) resp_size = resp_max;
  at = 0;
  for (unsigned i = 0; i < n && at < resp_size; i++) {
    if (!iov[i].writable) continue;
    size_t len = resp_size - at < iov[i].length ? resp_size - at : iov[i].length;
    memcpy(iov[i].data, resp + at, len);
    at += len;
  }
  free(req);
  free(resp);
  *status = out.type;
  return (int64_t)resp_size;
}

static int64_t gpu_handle(xh_virtio *dev, unsigned queue, uint16_t head, xh_viov *iov, unsigned n)
{
  (void)head;
  gpu_hdr in;
  uint32_t status;
  return serve(xh_virtio_opaque(dev), queue, iov, n, &in, &status);
}

// The display event (VIRTIO_GPU_EVENT_DISPLAY in events_read): a monitor was plugged into the second display or pulled. The guest
// clears it through events_clear and asks GET_DISPLAY_INFO again, whose scanout 1 is enabled while a monitor is connected.
#define EVENT_DISPLAY 1u
static _Atomic uint32_t gpu_events;

static void gpu_display_changed(void *arg)
{
  gpu_events |= EVENT_DISPLAY;
  xh_virtio_config_changed(arg);
}

static uint32_t gpu_config(xh_virtio *dev, uint32_t offset, unsigned size)
{
  (void)size;
  gpu_state *g = xh_virtio_opaque(dev);
  // events_read, events_clear, num_scanouts (2 with a second display), num_capsets
  return offset == 0 ? gpu_events : offset == 8 ? (xh_display2_mode(NULL, NULL, NULL) ? 2 : 1) : offset == 12 && g->b ? g->b->capset_count(g->b) : 0;
}

static void gpu_config_write(xh_virtio *dev, uint32_t offset, unsigned size, uint32_t value)
{
  (void)dev; (void)size;
  if (offset == 4) gpu_events &= ~value;               // events_clear
}

static void teardown(gpu_state *g)
{
  for (unsigned i = 0; i < MAX_RES; i++) if (g->res[i].id) release(&g->res[i]);
  g->scanout_resource = g->scanout2_resource = 0;
  g->scan.width = g->scan2.width = 0;
  if (!g->blobs) return;
  // The contexts go before the blobs (upstream c10334e6, 2026-11-28): a context's draw contexts detach and drain their GPU work
  // that is still in flight when it is destroyed, so the blobs they draw on are only unbound and freed after that.
  for (unsigned i = 0; i < MAX_CTX; i++) if (g->ctx[i]) { g->b->ctx_destroy(g->b, g->ctx[i]); g->ctx[i] = 0; }
  for (unsigned i = 0; i < g->blob_slots; i++) if (g->blobs[i].id) {
    if (g->b) g->b->unref(g->b, g->blobs[i].id);
    free(g->blobs[i].entries);
  }
  // A table that has grown goes back to its first size (the session's next blobs start from few again); when that cannot be
  // allocated the big one stays, cleared.
  blob *first = g->blob_slots > BLOB_SLOTS ? calloc(BLOB_SLOTS, sizeof *first) : NULL;
  if (first) {
    free(g->blobs);
    g->blobs = first;
    g->blob_slots = BLOB_SLOTS;
    g->blob_shift = 32 - 15;
  } else memset(g->blobs, 0, g->blob_slots * sizeof *g->blobs);
  g->nblobs = 0;
  g->blob_bytes = 0;
  pthread_mutex_lock(&g->pl);
  pending *list = g->fences;
  g->fences = NULL;
  pthread_mutex_unlock(&g->pl);
  while (list) { pending *p = list; list = p->next; free(p); }                // their chains were the old queue's
}

static void gpu_reset(xh_virtio *dev) { teardown(xh_virtio_opaque(dev)); }

// ---- the 3D device's control queue: its own thread -------------------------------------------------------------------
static void wake(gpu_state *g, bool reset)
{
  pthread_mutex_lock(&g->pl);
  g->kicks++;
  if (reset) g->reset_requested = true;
  pthread_mutex_unlock(&g->pl);
  uint64_t one = 1;
  while (write(g->wake, &one, 8) < 0 && errno == EINTR) {}
}

static void gpu_kick(xh_virtio *dev, unsigned queue)
{
  if (__atomic_load_n(&tr.on, __ATOMIC_RELAXED)) trace_add('K', flush_now_us(), 0, 0, 0, 0, (char)('0' + (queue & 7)), 0);
  wake(xh_virtio_opaque(dev), false);
}

// With the device's lock held (virtio.c): the queues are already gone; the worker forgets the rest before its next command.
static void gpu_reset_3d(xh_virtio *dev)
{
  gpu_state *g = xh_virtio_opaque(dev);
  g->gen++;
  wake(g, true);
}

// A command of the fast lane that names a resource the slow lane has not made yet (an app's IOSurface the render
// server attaches, the unref of an app's blob) waits for the slow lane's commands that came before it, and runs again.
static bool missing_resource(uint32_t status)
{
  return status == RESP_ERR_INVALID_RESOURCE_ID;
}

enum { RESP_PENDING_RETRY = 1 };                     // work(): not answered; run it again once the slow lane caught up

static bool slow_pending(gpu_state *g)
{
  pthread_mutex_lock(&g->pl);
  bool pending = g->slow_done != g->slow_queued;
  pthread_mutex_unlock(&g->pl);
  return pending;
}

// Serves a chain and answers it (now, or when its fence retires). With `may_wait`, a command that names a resource
// the slow lane may still be making is not answered: RESP_PENDING_RETRY, and the caller runs it again later.
static uint32_t work(gpu_state *g, uint16_t head, xh_viov *iov, unsigned n, uint64_t gen, bool may_wait)
{
  gpu_hdr in;
  uint32_t status = 0;
  uint64_t t0 = flush_now_us();
  trace_poll(t0);
  int64_t written = serve(g, 0, iov, n, &in, &status);
  if (__atomic_load_n(&tr.on, __ATOMIC_RELAXED) && written > 0)
    trace_add('C', t0, flush_now_us(), in.type, in.ctx, in.flags & FLAG_FENCE ? in.fence : 0, may_wait ? 'f' : 's', status);
  if (may_wait && missing_resource(status) && slow_pending(g)) return RESP_PENDING_RETRY;
  // A command fenced on a context's ring is returned when the ring passes the fence; any other at once (a fence on
  // the device's own ring has nothing to wait for: the 2D commands are done when they return).
  bool hold = written > 0 && status < RESP_ERR_UNSPEC && (in.flags & FLAG_FENCE) && (in.flags & FLAG_RING_IDX) && ctx_find(g, in.ctx);
  pending *p = calloc(1, sizeof *p);
  if (!p) return status;                             // the chain is lost; so is the guest's command
  *p = (pending){ .head = head, .written = (uint32_t)written, .ctx = in.ctx, .ring = in.ring, .fence = in.fence, .gen = gen };
  if (!hold) { push_pending(g, p); return status; }
  pthread_mutex_lock(&g->pl);
  p->next = g->fences;
  g->fences = p;
  pthread_mutex_unlock(&g->pl);
  // May retire it before it returns. A refused fence is retired here.
  if (g->b->submit_fence(g->b, in.ctx, in.ring, in.fence)) retire(g, in.ctx, (int)in.ring, in.fence);
  return status;
}

// The header of a chain, read without taking it (false: shorter than a header).
static bool peek_hdr(const xh_viov *iov, unsigned n, gpu_hdr *h)
{
  size_t at = 0;
  for (unsigned i = 0; i < n && at < sizeof *h; i++) {
    if (iov[i].writable) continue;
    size_t k = iov[i].length < sizeof *h - at ? iov[i].length : sizeof *h - at;
    memcpy((uint8_t *)h + at, iov[i].data, k);
    at += k;
  }
  return at == sizeof *h;
}

// The first word of a command's body (the resource id of an unref, attach or detach), read without taking the chain: the
// bytes after the header of the readable parts, joined (false: the body is shorter than that).
static bool peek_body_u32(const xh_viov *iov, unsigned n, uint32_t *word)
{
  size_t skip = sizeof(gpu_hdr), at = 0;
  uint8_t raw[4];
  for (unsigned i = 0; i < n && at < sizeof raw; i++) {
    if (iov[i].writable) continue;
    size_t len = iov[i].length;
    if (len <= skip) { skip -= len; continue; }
    size_t k = len - skip < sizeof raw - at ? len - skip : sizeof raw - at;
    memcpy(raw + at, (const uint8_t *)iov[i].data + skip, k);
    at += k;
    skip = 0;
  }
  if (at != sizeof raw) return false;
  memcpy(word, raw, sizeof raw);
  return true;
}

// Whether a command is the slow lane's: a context's, and not the render server's. Context creation stays here (it
// decides the lane of what follows). Also a ctx-0 unref, while the slow lane has commands pending, of a blob a slow context
// made, attached or detached, or of an id nobody knows yet (a slow create of it may be queued): it waits behind them in order,
// as a submit of theirs may still draw on the blob (upstream c10334e6). An unref of a fast-only blob or a 2D resource stays here.
// Called under `cmd`, in the order the commands arrive, which is also where a slow attach or detach marks its blob.
static bool slow_lane(gpu_state *g, const gpu_hdr *h, const xh_viov *iov, unsigned n)
{
  if (h->type == CMD_CTX_CREATE) return false;
  uint32_t id;
  if (!h->ctx) {
    if (h->type != CMD_RESOURCE_UNREF || !slow_pending(g) || !peek_body_u32(iov, n, &id)) return false;
    blob *bl = g->blobs ? blob_find(g, id) : NULL;
    return bl ? bl->slow_used : !find(g, id);
  }
  for (unsigned i = 0; i < MAX_CTX; i++) if (g->ctx[i] == h->ctx) {
    bool slow = !g->ctx_fast[i];
    blob *bl;
    if (slow && (h->type == CMD_CTX_ATTACH_RESOURCE || h->type == CMD_CTX_DETACH_RESOURCE) && g->blobs && peek_body_u32(iov, n, &id) && (bl = blob_find(g, id))) bl->slow_used = true;
    return slow;
  }
  return false;
}

// The fast lane's claim on `cmd`: from its first command to the ring's end, dropped while it waits for the slow lane.
// A mutex is not fair: the slow lane's thread, unlocking and locking it again on its own CPU between an app's blobs,
// mostly won it back, and a frame of the render server waited for several blobs, not one. And between two commands
// of the fast lane's thread (the lane choice of an app's next blob, then the render server's submit) the slow lane
// took the next blob's turn.
static void fast_want(gpu_state *g, bool on)
{
  pthread_mutex_lock(&g->pl);
  if (on) g->fast_waiting++;
  else if (!--g->fast_waiting) pthread_cond_broadcast(&g->slow_cv);
  pthread_mutex_unlock(&g->pl);
}

static void *slow_worker(void *arg)
{
  gpu_state *g = arg;
  pthread_setname_np(pthread_self(), "xnuhost-gpuslow");
  xh_thread_register("xnuhost-gpuslow", false);
  pthread_mutex_lock(&g->pl);
  for (;;) {
    while (!g->slow_head) pthread_cond_wait(&g->slow_cv, &g->pl);
    slow_job *j = g->slow_head;
    g->slow_head = j->next;
    if (!g->slow_head) g->slow_tail = &g->slow_head;
    pthread_mutex_unlock(&g->pl);
    xh_virtio_lock(g->dev);
    bool current = j->gen == g->gen;                 // a chain from before a reset is the old queue's: dropped
    xh_virtio_unlock(g->dev);
    if (current) {
      pthread_mutex_lock(&g->pl);
      while (g->fast_waiting) pthread_cond_wait(&g->slow_cv, &g->pl);     // the fast lane first
      pthread_mutex_unlock(&g->pl);
      pthread_mutex_lock(&g->cmd);
      work(g, j->head, j->iov, j->n, j->gen, false);
      pthread_mutex_unlock(&g->cmd);
    }
    free(j);
    pthread_mutex_lock(&g->pl);
    g->slow_done++;
    pthread_cond_broadcast(&g->slow_cv);
    pthread_cond_broadcast(&g->idle);
  }
  return NULL;
}

// The display's helper socket thread: a buffer is free after a flush found none. The queue's thread draws the scanout again.
static void gpu_ring_free(void *arg)
{
  gpu_state *g = arg;
  __atomic_store_n(&g->redraw, true, __ATOMIC_RELEASE);
  const uint64_t one = 1;
  if (write(g->wake, &one, sizeof one) != sizeof one) return;
}

// The other panel of a foldable is lit: its last frame is drawn, since a still screen flushes none.
static void gpu_panel_changed(void *arg, unsigned panel) { (void)panel; gpu_ring_free(arg); }

// The app asks for both panels (or a frame of one found no free buffer): the newest frame of each that is on.
static void gpu_view_redraw(void *arg)
{
  gpu_state *g = arg;
  __atomic_store_n(&g->redraw_view, true, __ATOMIC_RELEASE);
  const uint64_t one = 1;
  if (write(g->wake, &one, sizeof one) != sizeof one) return;
}

static void redraw_view(gpu_state *g)
{
  if (!__atomic_exchange_n(&g->redraw_view, false, __ATOMIC_ACQ_REL)) return;
  pthread_mutex_lock(&g->cmd);
  for (unsigned panel = 0; panel < 2; panel++) {
    const uint32_t id = panel ? g->scanout2_resource : g->scanout_resource;
    const scan_t *sc = panel ? &g->scan2 : &g->scan;
    const blob *b = id && xh_fold_powered(panel) ? blob_find(g, id) : NULL;    // an unlit panel's pages may be another surface's by now
    if (b && sc->width) flush_view(panel, sc, b);
  }
  pthread_mutex_unlock(&g->cmd);
}

static void redraw_scanout(gpu_state *g)
{
  if (!__atomic_exchange_n(&g->redraw, false, __ATOMIC_ACQ_REL)) return;
  pthread_mutex_lock(&g->cmd);
  const bool inner = xh_fold_on() && xh_fold_lit();
  const uint32_t id = inner ? g->scanout2_resource : g->scanout_resource;
  const scan_t *sc = inner ? &g->scan2 : &g->scan;
  const blob *b = id ? blob_find(g, id) : NULL;
  if (b && sc->width) {
    const gpu_rect whole = { 0, 0, sc->width, sc->height };
    flush_blob(g, b, &whole);
  }
  pthread_mutex_unlock(&g->cmd);
}

static void *worker(void *arg)
{
  gpu_state *g = arg;
  pthread_setname_np(pthread_self(), "xnuhost-gpu");
  copy_priority("the control queue's thread");
  xh_thread_register("xnuhost-gpu", false);       // the render server's submissions and the flushes
  static _Thread_local xh_viov iov[WORKER_IOV];
  for (;;) {
    uint64_t count;
    if (read(g->wake, &count, 8) < 0 && errno != EINTR) break;
    pthread_mutex_lock(&g->pl);
    uint64_t upto = g->kicks;
    bool reset = g->reset_requested;
    g->reset_requested = false;
    pthread_mutex_unlock(&g->pl);
    fast_want(g, true);
    if (reset) { pthread_mutex_lock(&g->cmd); teardown(g); pthread_mutex_unlock(&g->cmd); }
    for (;;) {
      uint16_t head;
      xh_virtio_lock(g->dev);
      uint64_t gen = g->gen;
      unsigned n = xh_virtio_pop(g->dev, 0, &head, iov, WORKER_IOV);
      xh_virtio_unlock(g->dev);
      if (!n) break;
      gpu_hdr h;
      pthread_mutex_lock(&g->cmd);
      bool slow = peek_hdr(iov, n, &h) && slow_lane(g, &h, iov, n);
      if (slow) {
        pthread_mutex_unlock(&g->cmd);
        slow_job *j = malloc(sizeof *j + n * sizeof *iov);
        if (!j) continue;                            // the chain is lost; so is the guest's command
        *j = (slow_job){ .head = head, .n = n, .gen = gen };
        memcpy(j->iov, iov, n * sizeof *iov);
        pthread_mutex_lock(&g->pl);
        *g->slow_tail = j;
        g->slow_tail = &j->next;
        g->slow_queued++;
        pthread_cond_broadcast(&g->slow_cv);
        pthread_mutex_unlock(&g->pl);
        continue;
      }
      pthread_mutex_lock(&g->pl);
      uint64_t before = g->slow_queued;              // the slow lane's commands that came before this one
      pthread_mutex_unlock(&g->pl);
      uint32_t status = work(g, head, iov, n, gen, true);
      pthread_mutex_unlock(&g->cmd);
      if (status == RESP_PENDING_RETRY) {
        fast_want(g, false);                         // the slow lane's turn, up to this command's place
        pthread_mutex_lock(&g->pl);
        while (g->slow_done < before) pthread_cond_wait(&g->slow_cv, &g->pl);
        pthread_mutex_unlock(&g->pl);
        fast_want(g, true);
        pthread_mutex_lock(&g->cmd);
        work(g, head, iov, n, gen, false);
        pthread_mutex_unlock(&g->cmd);
      }
    }
    redraw_scanout(g);
    redraw_view(g);
    fast_want(g, false);
    pthread_mutex_lock(&g->pl);
    g->served = upto;
    pthread_cond_broadcast(&g->idle);
    pthread_mutex_unlock(&g->pl);
  }
  return NULL;
}

void xh_virtio_gpu_idle(xh_virtio *dev)
{
  gpu_state *g = xh_virtio_opaque(dev);
  if (!g->blobs) return;
  pthread_mutex_lock(&g->pl);
  while (g->served != g->kicks || g->slow_done != g->slow_queued) pthread_cond_wait(&g->idle, &g->pl);
  pthread_mutex_unlock(&g->pl);
}

unsigned xh_virtio_gpu_fast_waiting(xh_virtio *dev)
{
  gpu_state *g = xh_virtio_opaque(dev);
  pthread_mutex_lock(&g->pl);
  unsigned n = g->fast_waiting;
  pthread_mutex_unlock(&g->pl);
  return n;
}

static const xh_virtio_ops gpu_ops = { .device_id = 16, .features = 0, .nqueues = 2, .handle = gpu_handle,
                                       .config_read = gpu_config, .config_write = gpu_config_write, .reset = gpu_reset };
static const xh_virtio_ops gpu_3d_ops = { .device_id = 16, .features = F_VIRGL | F_RESOURCE_BLOB | F_CONTEXT_INIT | F_CREATE_GUEST_HANDLE, .nqueues = 2,
                                          .handle = gpu_handle, .config_read = gpu_config, .config_write = gpu_config_write, .reset = gpu_reset_3d,
                                          .manual = 1, .kick = gpu_kick };

xh_virtio *xh_virtio_gpu_create(uint64_t base, unsigned spi, unsigned width, unsigned height)
{
  gpu_state *g = calloc(1, sizeof *g);
  if (!g) return NULL;
  g->width = width;
  g->height = height;
  xh_virtio *dev = xh_virtio_create(base, spi, &gpu_ops, g, "virtio-gpu");
  if (dev) xh_display2_on_change(gpu_display_changed, dev);
  return dev;
}

xh_virtio *xh_virtio_gpu_create_3d(uint64_t base, unsigned spi, unsigned width, unsigned height, xh_gpu3d *b)
{
  if (!b) return xh_virtio_gpu_create(base, spi, width, height);
  gpu_state *g = calloc(1, sizeof *g);
  pthread_t thread;
  if (!g) return NULL;
  g->width = width;
  g->height = height;
  g->b = b;
  g->blobs = calloc(BLOB_SLOTS, sizeof *g->blobs);
  g->blob_slots = BLOB_SLOTS;
  g->blob_shift = 32 - 15;                 // log2(BLOB_SLOTS)
  g->wake = eventfd(0, EFD_CLOEXEC);
  pthread_mutex_init(&g->pl, NULL);
  pthread_cond_init(&g->idle, NULL);
  pthread_mutex_init(&g->cmd, NULL);
  pthread_cond_init(&g->slow_cv, NULL);
  g->slow_tail = &g->slow_head;
  if (!g->blobs || g->wake < 0 || !(g->dev = xh_virtio_create(base, spi, &gpu_3d_ops, g, "virtio-gpu"))) return NULL;
  b->retire = gpu_retire;
  b->dev = g->dev;
  xh_display2_on_change(gpu_display_changed, g->dev);
  xh_display_on_ring_free(gpu_ring_free, g);
  xh_fold_on_change(gpu_panel_changed, g);
  xh_foldview_on_redraw(gpu_view_redraw, g);
  if (pthread_create(&thread, NULL, worker, g)) return NULL;
  pthread_detach(thread);
  if (pthread_create(&thread, NULL, slow_worker, g)) return NULL;
  pthread_detach(thread);
  return g->dev;
}
