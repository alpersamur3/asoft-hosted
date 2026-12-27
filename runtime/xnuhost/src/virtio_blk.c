// SPDX-License-Identifier: MIT
// virtio-blk device (VirtIO 1.2, 5.2) over blk.c. A read-only disk offers VIRTIO_BLK_F_RO, which
// NativeVirtioBlock requires of the verified images. The writable disk offers VIRTIO_BLK_F_DISCARD: a guest driver
// that takes it sends the ranges the file system freed, and blk.c gives their blocks back to the host.
//
// Where the guest's driver can wait for a late answer, nothing that may wait for the phone's storage stays on the vCPU
// (the doorbell runs there, the guest's interrupts masked). Each disk has a thread with one queue, served in order.
//
// F_LATE_FLUSH (writable disks): a flush (fdatasync, a second and more on a phone's flash) is queued and the chain is
// completed (status byte, used ring, interrupt) when the fdatasync is over. Everything else is served in the doorbell,
// so a chain may be completed ahead of an earlier flush.
//
// F_LATE_IO (every disk) as well:
//   read     in the doorbell if preadv2(RWF_NOWAIT) has all of it from the page cache, its chunks are checked already and
//            no queued write or discard overlaps it; else queued, read into a buffer of the host's and copied to the guest
//            when done. Where the host refuses the call, every read is queued.
//   write    Linux has no RWF_NOWAIT for a buffered write on f2fs or ext4, so whether pwrite(2) would wait cannot be
//            known. The bytes are copied, queued and the request answered at once: the write-back cache that F_FLUSH
//            already announces. With WB_BYTES queued, the request is answered after its pwrite instead. A write that
//            fails after its answer fails the next flush, and from then on every write is answered after its pwrite.
//   discard  checked, queued, answered after.
//   flush    queued behind what is there, so it covers every write answered before it.
// The guest's memory is touched by the thread only under the device's lock and only when the queue has not been reset.
// Queued writes and discards are applied even then: they may have been answered. The order on the disk is the order of
// the requests, so a process that is killed leaves a prefix of them, as a power cut under a write-back cache.
//
// A flush is answered by an fdatasync that began after it was queued; adjacent ones share one. Lock order: the device's
// lock, then the disk's `lock`; no lock is held during fdatasync, pread, pwrite or fallocate.
#define _GNU_SOURCE
#include "xnuhost.h"
#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define F_RO (1ull << 5)
#define F_BLK_SIZE (1ull << 6)
#define F_FLUSH (1ull << 9)
#define F_DISCARD (1ull << 13)
// Ours (the guest's OneiOSHostedDisk.cpp, featureLateFlush): a flush is completed later, by a thread of the host's. A driver
// that takes it waits asleep and for a minute. One without it polls, and 5 s after the doorbell returned it resets the
// disk and takes it offline: such a driver's flush is over when the doorbell returns, however long it takes.
#define F_LATE_FLUSH (1ull << 23)
// Ours (featureLateIo): every request may be completed later, and a chain completed in the doorbell raises no interrupt.
// A driver that takes it waits asleep for the interrupt, for a minute.
#define F_LATE_IO (1ull << 22)
#define WB_BYTES (8ull << 20)                 // written but not yet in the file, per disk, before a write waits
uint64_t xh_blk_write_behind = WB_BYTES;      // the tests make it small
#define DISCARD_MAX_SECTORS (1u << 21)        // 1 GiB a range; a longer one is the guest's to cut
#define DISCARD_MAX_SEG 64u                   // ranges in one request
#define DISCARD_ALIGN_SECTORS 8u              // 4096 bytes: what a hole is made of
enum { T_IN = 0, T_OUT = 1, T_FLUSH = 4, T_GET_ID = 8, T_DISCARD = 11 };
enum { S_OK = 0, S_IOERR = 1, S_UNSUPP = 2 };

#define SLOW_MS 100u
#define SLOW_LINES 8u
#define STOP_WAIT_S 10                        // main.c's stop has 20 s altogether (the life line)

// One queued request.
typedef struct item {
  struct item *next;
  uint32_t type, generation;
  uint16_t head;
  bool answered;                              // a write answered in its doorbell: nothing is left to tell the guest
  uint8_t *status;
  uint64_t from, to;                          // the bytes of the disk it touches
  uint64_t queued_us;
  uint8_t *copy;                              // a write's bytes; a discard's ranges (two uint64_t each)
  unsigned count;                             // a read's parts; a discard's ranges
  xh_viov part[];                             // a read: the guest's buffers
} item;

typedef struct blkdev {
  xh_blk *disk;
  xh_virtio *dev;
  pthread_mutex_t lock;                       // the queue, the counts and the flags below
  pthread_cond_t work, gone;
  item *head, **tail;                         // queued
  item *busy;                                 // the one the thread is at
  unsigned changes;                           // writes and discards in `head` or `busy`
  uint64_t behind;                            // bytes of answered writes there
  bool async, quit, exited;                   // async: the thread takes requests
  bool write_back;                            // off for good after a write failed behind its answer
  bool lost;                                  // that failure, until a flush has told the guest
  bool nowait;
  // the thread's own
  uint8_t *buffer;
  uint64_t buffer_bytes;
  unsigned slow_lines, error_lines;
  uint64_t handed, handed_us, longest_us;
  // the doorbell's (under the device's lock)
  uint64_t read_here, read_later, wrote_behind, wrote_late;
  pthread_t thread;
  struct blkdev *next;
} blkdev;

static blkdev *disks;                         // added at the board's setup only (one thread)

static uint64_t now_us(void)
{
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

static const char *name_of(const blkdev *b) { return xh_blk_writable(b->disk) ? "data store" : "disk image"; }
static bool changes_disk(const item *r) { return r->type == T_OUT || r->type == T_DISCARD; }
static void drop(item *r) { if (r) { free(r->copy); free(r); } }

// Answers a chain, if its queue is still the one it came from.
static void complete(blkdev *b, const item *r, uint8_t status, uint32_t written)
{
  xh_virtio_lock(b->dev);
  if (r->generation == xh_virtio_generation(b->dev, 0)) {
    *r->status = status;
    xh_virtio_push(b->dev, 0, r->head, written);
  }
  xh_virtio_unlock(b->dev);
}

static void failed(blkdev *b, const char *what, int error)
{
  if (b->error_lines < SLOW_LINES && ++b->error_lines) LOGE("%s: a %s failed (%s)", name_of(b), what, strerror(error));
}

static void do_read(blkdev *b, const item *r)
{
  const uint64_t bytes = r->to - r->from;
  int rc = 0;
  if (bytes > b->buffer_bytes) {
    uint8_t *larger = realloc(b->buffer, bytes);
    if (larger) { b->buffer = larger; b->buffer_bytes = bytes; } else rc = -1;
  }
  if (!rc && xh_blk_read(b->disk, r->from, b->buffer, bytes)) { rc = -1; failed(b, "read", errno); }
  xh_virtio_lock(b->dev);
  if (r->generation == xh_virtio_generation(b->dev, 0)) {
    for (uint64_t i = 0, at = 0; !rc && i < r->count; at += r->part[i].length, i++) memcpy(r->part[i].data, b->buffer + at, r->part[i].length);
    complete(b, r, rc ? S_IOERR : S_OK, rc ? 1 : (uint32_t)bytes + 1);
  }
  xh_virtio_unlock(b->dev);
}

static void do_write(blkdev *b, const item *r)
{
  const int rc = xh_blk_write(b->disk, r->from, r->copy, r->to - r->from), error = rc ? errno : 0;
  if (rc) failed(b, r->answered ? "write that was answered already (the next flush fails)" : "write", error);
  if (rc && r->answered) {
    pthread_mutex_lock(&b->lock);
    b->lost = true;
    b->write_back = false;
    pthread_mutex_unlock(&b->lock);
  }
  if (!r->answered) complete(b, r, rc ? S_IOERR : S_OK, 1);
}

static void do_discard(blkdev *b, const item *r)
{
  const uint64_t *range = (const uint64_t *)r->copy;
  int rc = 0;
  for (unsigned i = 0; i < r->count && !rc; i++) if ((rc = xh_blk_discard(b->disk, range[2 * i], range[2 * i + 1]))) failed(b, "discard", errno);
  complete(b, r, rc ? S_IOERR : S_OK, 1);
}

// `batch`: flushes that were adjacent in the queue. Returns how many requests the one fdatasync answered.
static unsigned do_flush(blkdev *b, item *batch)
{
  item *end = batch;
  while (end->next) end = end->next;
  const uint64_t from = now_us();
  const int rc = xh_blk_flush(b->disk), error = rc ? errno : 0;
  const uint64_t ms = (now_us() - from) / 1000;
  pthread_mutex_lock(&b->lock);
  const bool lost = b->lost;
  b->lost = false;
  if (rc) {
    // The host reports a lost write once. What was queued during this call may cover that write: it fails too.
    item **at = &b->head;
    while (*at) {
      if ((*at)->type != T_FLUSH) { at = &(*at)->next; continue; }
      end->next = *at;
      end = *at;
      *at = end->next;
      end->next = NULL;
    }
    b->tail = at;
  }
  pthread_mutex_unlock(&b->lock);

  unsigned count = 0;
  xh_virtio_lock(b->dev);
  for (item *r = batch; r; r = r->next, count++) complete(b, r, rc || lost ? S_IOERR : S_OK, 1);
  xh_virtio_unlock(b->dev);

  if (rc && b->error_lines < SLOW_LINES && ++b->error_lines)
    LOGE("%s: a flush failed (%s): %u requests answered with an I/O error", name_of(b), strerror(error), count);
  if (ms > SLOW_MS && b->slow_lines < SLOW_LINES && ++b->slow_lines)
    LOGI("%s: a flush took %llu ms on its own thread (%u requests waited for it), the guest's CPUs went on", name_of(b),
         (unsigned long long)ms, count);
  return count;
}

static void *disk_thread(void *arg)
{
  blkdev *b = arg;
  const char *name = xh_blk_writable(b->disk) ? "xnuhost-flush" : "xnuhost-disk";
  pthread_setname_np(pthread_self(), name);
  xh_thread_register(name, false);
  pthread_mutex_lock(&b->lock);
  for (;;) {
    while (!b->head && !b->quit) pthread_cond_wait(&b->work, &b->lock);
    if (!b->head) break;
    item *r = b->head, *last = r;
    if (r->type == T_FLUSH) while (last->next && last->next->type == T_FLUSH) last = last->next;
    b->head = last->next;
    if (!b->head) b->tail = &b->head;
    last->next = NULL;
    b->busy = r;
    pthread_mutex_unlock(&b->lock);

    switch (r->type) {
    case T_IN: do_read(b, r); break;
    case T_OUT: do_write(b, r); break;
    case T_DISCARD: do_discard(b, r); break;
    default: do_flush(b, r);
    }
    const uint64_t us = now_us() - r->queued_us;
    if (r->type != T_FLUSH) {
      if (!r->answered) { b->handed++; b->handed_us += us; }
      if (us > b->longest_us) b->longest_us = us;
      if (us > SLOW_MS * 1000u && b->slow_lines < SLOW_LINES && ++b->slow_lines)
        LOGI("%s: a %s took %llu ms from its doorbell on its own thread, the guest's CPUs went on", name_of(b),
             r->type == T_IN ? "read" : r->type == T_OUT ? "write" : "discard", (unsigned long long)(us / 1000));
    }

    pthread_mutex_lock(&b->lock);
    b->busy = NULL;
    if (changes_disk(r)) {
      if (r->answered) b->behind -= r->to - r->from;
      b->changes--;
    }
    while (r) { item *next = r->next; drop(r); r = next; }
  }
  b->async = false;
  b->exited = true;
  pthread_cond_broadcast(&b->gone);
  pthread_mutex_unlock(&b->lock);
  return NULL;
}

// Queues `r` (and owns it from then on). False: there is no thread (stopped, or it could not start). `behind`: a write
// that may be answered now; r->answered says whether it was taken so.
static bool queue(blkdev *b, item *r, bool behind, bool *answered)
{
  r->generation = xh_virtio_generation(b->dev, 0);
  r->queued_us = now_us();
  pthread_mutex_lock(&b->lock);
  const bool taken = b->async;
  if (taken) {
    r->answered = behind && b->write_back && b->behind + (r->to - r->from) <= xh_blk_write_behind;
    if (answered) *answered = r->answered;
    if (changes_disk(r)) b->changes++;
    if (r->answered) b->behind += r->to - r->from;
    *b->tail = r;
    b->tail = &r->next;
    pthread_cond_signal(&b->work);
  }
  pthread_mutex_unlock(&b->lock);
  if (!taken) drop(r);
  return taken;
}

static item *item_new(uint32_t type, uint16_t head, uint8_t *status, unsigned parts)
{
  item *r = calloc(1, sizeof *r + parts * sizeof r->part[0]);
  if (r) { r->type = type; r->head = head; r->status = status; }
  return r;
}

// Whether a queued write or discard touches [from, to).
static bool overlaps(blkdev *b, uint64_t from, uint64_t to)
{
  bool hit = false;
  pthread_mutex_lock(&b->lock);
  if (b->changes) {
    if (b->busy && changes_disk(b->busy) && b->busy->from < to && from < b->busy->to) hit = true;
    for (const item *r = b->head; r && !hit; r = r->next) hit = changes_disk(r) && r->from < to && from < r->to;
  }
  pthread_mutex_unlock(&b->lock);
  return hit;
}

// Until the answered writes are in the file: for a driver without F_LATE_IO after one with it, whose requests are served
// in the doorbell. The device's lock (held once here, by the kick) is let go meanwhile: the thread takes it to answer what
// else is queued.
static void drain(blkdev *b)
{
  for (;;) {
    pthread_mutex_lock(&b->lock);
    const bool pending = b->behind != 0;
    pthread_mutex_unlock(&b->lock);
    if (!pending) return;
    xh_virtio_unlock(b->dev);
    usleep(1000);
    xh_virtio_lock(b->dev);
  }
}

static void disk_start(blkdev *b)
{
  // As the other helper threads start: every signal blocked (the vCPUs' timer and kick are theirs); the fault signals
  // stay open, for guest memory that the kernel's flush of its mappings has taken back.
  static const int faults[] = { SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE };
  sigset_t all, old;
  sigfillset(&all);
  for (unsigned i = 0; i < sizeof faults / sizeof *faults; i++) sigdelset(&all, faults[i]);
  pthread_sigmask(SIG_SETMASK, &all, &old);
  b->async = true;
  const int error = pthread_create(&b->thread, NULL, disk_thread, b);
  pthread_sigmask(SIG_SETMASK, &old, NULL);
  if (error) {
    b->async = false;
    b->exited = true;
    LOGE("%s: no thread of its own (%s): its requests hold up the guest's CPU", name_of(b), strerror(error));
    return;
  }
  b->next = disks;
  disks = b;
}

void xh_virtio_blk_stop(void)
{
  struct timespec until;
  clock_gettime(CLOCK_REALTIME, &until);
  until.tv_sec += STOP_WAIT_S;                // for all of them together
  for (blkdev *b = disks; b; b = b->next) {
    pthread_mutex_lock(&b->lock);
    b->quit = true;
    pthread_cond_signal(&b->work);
    while (!b->exited && pthread_cond_timedwait(&b->gone, &b->lock, &until) != ETIMEDOUT) {}
    const bool exited = b->exited;
    pthread_mutex_unlock(&b->lock);
    if (!exited) { LOGE("%s: its queue is still not done after %d s: not waited for", name_of(b), STOP_WAIT_S); continue; }
    pthread_join(b->thread, NULL);
    free(b->buffer);
    b->buffer = NULL;
    b->buffer_bytes = 0;
    if (b->read_here + b->read_later + b->wrote_behind + b->wrote_late)
      LOGI("%s: late I/O: %llu reads from the cache in the doorbell, %llu on the thread; %llu writes answered at once, %llu "
           "after their pwrite; %llu requests waited for an answer, %llu us on average; the longest on the thread %llu ms",
           name_of(b), (unsigned long long)b->read_here, (unsigned long long)b->read_later, (unsigned long long)b->wrote_behind,
           (unsigned long long)b->wrote_late, (unsigned long long)b->handed,
           (unsigned long long)(b->handed ? b->handed_us / b->handed : 0), (unsigned long long)(b->longest_us / 1000));
  }
  disks = NULL;
}

// A reset of the device (under its lock): the old queue's chains are not answered. Writes and discards stay queued (they
// may have been answered); reads and flushes go.
static void blk_reset(xh_virtio *dev)
{
  blkdev *b = xh_virtio_opaque(dev);
  pthread_mutex_lock(&b->lock);
  item **at = &b->head;
  while (*at) {
    item *r = *at;
    if (changes_disk(r)) { at = &r->next; continue; }
    *at = r->next;
    drop(r);
  }
  b->tail = at;
  pthread_mutex_unlock(&b->lock);
}

#define IN_DOORBELL (-2)

// A read, write or discard of a driver that took F_LATE_IO. -1: queued; >= 0: answered now, that many bytes written to
// the guest; IN_DOORBELL: there is no thread, or it is not a request of these: blk_handle serves it.
static int64_t blk_later(blkdev *b, uint32_t type, uint64_t sector, uint16_t head, xh_viov *iov, unsigned n)
{
  if (type != T_IN && type != T_OUT && type != T_DISCARD) return IN_DOORBELL;
  xh_blk *disk = b->disk;
  uint8_t *status = iov[n - 1].data;
  xh_viov *part = iov + 1;
  const unsigned parts = n - 2;
  const uint64_t size = xh_blk_bytes(disk);
  uint64_t bytes = 0;
  uint8_t error = S_OK;
  for (unsigned i = 0; i < parts; i++) {
    if (part[i].writable != (type == T_IN)) error = S_IOERR;
    bytes += part[i].length;
  }
  if (type != T_DISCARD && (sector > size / 512 || bytes > size - sector * 512)) error = S_IOERR;
  if (type != T_IN && !xh_blk_writable(disk)) error = type == T_DISCARD ? S_UNSUPP : S_IOERR;
  if (error != S_OK) { *status = error; return 1; }
  const uint64_t from = sector * 512;

  if (type == T_IN) {
    if (b->nowait && !overlaps(b, from, from + bytes)) {
      uint64_t at = from;
      unsigned i = 0;
      while (i < parts && !xh_blk_read_nowait(disk, at, part[i].data, part[i].length)) at += part[i++].length;
      if (i == parts) { b->read_here++; *status = S_OK; return (int64_t)bytes + 1; }
    }
    item *r = item_new(type, head, status, parts);
    if (!r) { *status = S_IOERR; return 1; }
    r->from = from;
    r->to = from + bytes;
    r->count = parts;
    memcpy(r->part, part, parts * sizeof *part);
    if (!queue(b, r, false, NULL)) return IN_DOORBELL;
    b->read_later++;
    return -1;
  }

  if (type == T_OUT) {
    item *r = item_new(type, head, status, 0);
    uint8_t *copy = r ? malloc(bytes ? bytes : 1) : NULL;
    if (!copy) { free(r); *status = S_IOERR; return 1; }
    for (uint64_t i = 0, at = 0; i < parts; at += part[i].length, i++) memcpy(copy + at, part[i].data, part[i].length);
    r->copy = copy;
    r->from = from;
    r->to = from + bytes;
    bool answered = false;
    if (!queue(b, r, true, &answered)) return IN_DOORBELL;
    if (!answered) { b->wrote_late++; return -1; }
    b->wrote_behind++;
    *status = S_OK;
    return 1;
  }

  uint64_t *range = malloc(DISCARD_MAX_SEG * 2 * sizeof *range), lowest = size, highest = 0;
  unsigned ranges = 0;
  if (!range) { *status = S_IOERR; return 1; }
  for (unsigned i = 0; i < parts && error == S_OK; i++) {
    struct { uint64_t sector; uint32_t sectors, flags; } d;
    if (!part[i].length || part[i].length % sizeof d) { error = S_IOERR; break; }
    for (uint32_t at = 0; at < part[i].length && error == S_OK; at += sizeof d) {
      memcpy(&d, part[i].data + at, sizeof d);
      if (d.flags) error = S_UNSUPP;
      else if (ranges >= DISCARD_MAX_SEG || d.sectors > DISCARD_MAX_SECTORS || d.sector > size / 512
               || d.sectors > size / 512 - d.sector) error = S_IOERR;
      else {
        range[2 * ranges] = d.sector * 512;
        range[2 * ranges + 1] = (uint64_t)d.sectors * 512;
        if (d.sector * 512 < lowest) lowest = d.sector * 512;
        if ((d.sector + d.sectors) * 512 > highest) highest = (d.sector + d.sectors) * 512;
        ranges++;
      }
    }
  }
  if (error == S_OK && !ranges) error = S_IOERR;
  item *r = error == S_OK ? item_new(type, head, status, 0) : NULL;
  if (!r) { free(range); *status = error != S_OK ? error : S_IOERR; return 1; }
  r->copy = (uint8_t *)range;
  r->count = ranges;
  r->from = lowest;
  r->to = highest;
  return queue(b, r, false, NULL) ? -1 : IN_DOORBELL;
}

static int64_t blk_handle(xh_virtio *dev, unsigned queue_index, uint16_t head, xh_viov *iov, unsigned n)
{
  (void)queue_index;                            // one queue
  blkdev *b = xh_virtio_opaque(dev);
  xh_blk *disk = b->disk;
  struct { uint32_t type, reserved; uint64_t sector; } req;
  // header (readable, 16 bytes), data parts, status (writable, 1 byte, last)
  if (n < 2 || iov[0].writable || iov[0].length != sizeof req || !iov[n - 1].writable || iov[n - 1].length < 1) return 0;
  memcpy(&req, iov[0].data, sizeof req);
  const uint64_t accepted = xh_virtio_accepted(dev);
  static int trace = -1;                        // XNUHOST_BLKLOG=1 logs every request (which disk, what, where, how it ended)
  if (trace < 0) trace = getenv("XNUHOST_BLKLOG") != NULL;
  if (!(accepted & F_LATE_IO)) drain(b);
  else if (req.sector <= UINT64_MAX / 512) {
    const int64_t answer = blk_later(b, req.type, req.sector, head, iov, n);
    if (answer != IN_DOORBELL) {
      if (trace) LOGI("blk %p: type %u sector %llu, %u parts, %s", (void *)disk, req.type, (unsigned long long)req.sector, n - 2,
                      answer < 0 ? "queued" : "answered");
      return answer;
    }
  }
  uint8_t status = S_OK;
  uint64_t offset = req.sector * 512, written = 0;
  unsigned ranges = 0;
  if (req.sector > UINT64_MAX / 512) status = S_IOERR;
  for (unsigned i = 1; i + 1 < n && status == S_OK; i++) {
    switch (req.type) {
    case T_IN:
      if (!iov[i].writable || xh_blk_read(disk, offset, iov[i].data, iov[i].length)) status = S_IOERR;
      else written += iov[i].length;
      break;
    case T_OUT:
      if (iov[i].writable || xh_blk_write(disk, offset, iov[i].data, iov[i].length)) status = S_IOERR;
      break;
    case T_GET_ID:
      if (iov[i].writable && iov[i].length >= 20) { memset(iov[i].data, 0, 20); memcpy(iov[i].data, "oneios-xnuhost", 14); written += 20; }
      break;
    case T_DISCARD: {
      // The data is ranges of 16 bytes: sector, sectors, flags (5.2.6). Only a writable disk offered the feature;
      // a flag (unmap is write-zeroes' own) is "unsupported", a range outside the disk or over the limits an error.
      struct { uint64_t sector; uint32_t sectors, flags; } range;
      if (!xh_blk_writable(disk)) { status = S_UNSUPP; break; }
      if (iov[i].writable || !iov[i].length || iov[i].length % sizeof range) { status = S_IOERR; break; }
      for (uint32_t at = 0; at < iov[i].length && status == S_OK; at += sizeof range) {
        memcpy(&range, iov[i].data + at, sizeof range);
        if (range.flags) status = S_UNSUPP;
        else if (++ranges > DISCARD_MAX_SEG || range.sectors > DISCARD_MAX_SECTORS || range.sector > UINT64_MAX / 512
                 || xh_blk_discard(disk, range.sector * 512, (uint64_t)range.sectors * 512)) status = S_IOERR;
      }
      break;
    }
    default: status = S_UNSUPP;
    }
    offset += iov[i].length;
  }
  if (req.type == T_FLUSH && xh_blk_writable(disk) && (accepted & (F_LATE_FLUSH | F_LATE_IO))) {
    item *r = item_new(T_FLUSH, head, iov[n - 1].data, 0);
    if (r && queue(b, r, false, NULL)) {
      if (trace) LOGI("blk %p: flush queued", (void *)disk);
      return -1;
    }
  }
  if (req.type == T_FLUSH) status = xh_blk_flush(disk) ? S_IOERR : S_OK;       // a read-only disk: nothing to do
  else if (req.type == T_DISCARD) { if (status == S_OK && !ranges) status = xh_blk_writable(disk) ? S_IOERR : S_UNSUPP; }
  else if (req.type != T_IN && req.type != T_OUT && req.type != T_GET_ID) status = S_UNSUPP;
  if (trace) LOGI("blk %p: type %u sector %llu, %u parts, %llu bytes, status %u", (void *)disk, req.type, (unsigned long long)req.sector, n - 2, (unsigned long long)(offset - req.sector * 512), status);
  iov[n - 1].data[0] = status;
  return (int64_t)written + 1;
}

static uint32_t blk_config(xh_virtio *dev, uint32_t offset, unsigned size)
{
  // 5.2.4: capacity 0, size_max 8, seg_max 12, geometry 16, blk_size 20, topology 24, writeback 32, num_queues 34,
  // max_discard_sectors 36, max_discard_seg 40, discard_sector_alignment 44, then write-zeroes (not offered).
  struct { uint64_t capacity; uint32_t size_max, seg_max; uint8_t geometry[4]; uint32_t blk_size; uint8_t topology[8];
           uint8_t writeback, unused0; uint16_t num_queues; uint32_t max_discard_sectors, max_discard_seg, discard_sector_alignment;
           uint8_t rest[16]; } c;
  _Static_assert(sizeof c == 64 && __builtin_offsetof(__typeof__(c), max_discard_sectors) == 36, "virtio-blk config layout");
  memset(&c, 0, sizeof c);
  xh_blk *disk = ((blkdev *)xh_virtio_opaque(dev))->disk;
  c.capacity = xh_blk_bytes(disk) / 512;
  c.seg_max = 62;
  c.blk_size = 512;
  if (xh_blk_writable(disk)) {
    c.max_discard_sectors = DISCARD_MAX_SECTORS;
    c.max_discard_seg = DISCARD_MAX_SEG;
    c.discard_sector_alignment = DISCARD_ALIGN_SECTORS;
  }
  uint32_t v = 0;
  if (offset < sizeof c && size <= sizeof c - offset) memcpy(&v, (uint8_t *)&c + offset, size < 4 ? size : 4);
  return v;
}

static const xh_virtio_ops blk_ro = { .device_id = 2, .features = F_RO | F_BLK_SIZE | F_FLUSH | F_LATE_IO, .quiet = F_LATE_IO, .nqueues = 1, .handle = blk_handle, .config_read = blk_config, .reset = blk_reset };
static const xh_virtio_ops blk_rw = { .device_id = 2, .features = F_BLK_SIZE | F_FLUSH | F_DISCARD | F_LATE_FLUSH | F_LATE_IO, .quiet = F_LATE_IO, .nqueues = 1, .handle = blk_handle, .config_read = blk_config, .reset = blk_reset };

xh_virtio *xh_virtio_blk_create(uint64_t base, unsigned spi, xh_blk *disk)
{
  blkdev *b = calloc(1, sizeof *b);
  if (!b) return NULL;
  b->disk = disk;
  b->tail = &b->head;
  pthread_mutex_init(&b->lock, NULL);
  pthread_cond_init(&b->work, NULL);
  pthread_cond_init(&b->gone, NULL);
  b->write_back = true;
  b->nowait = xh_blk_nowait(disk);
  b->dev = xh_virtio_create(base, spi, xh_blk_writable(disk) ? &blk_rw : &blk_ro, b, "virtio-blk");
  if (!b->dev) { free(b); return NULL; }
  disk_start(b);
  if (!b->nowait) LOGI("%s: no preadv2(RWF_NOWAIT) here: a driver that takes late I/O gets every read from the disk's thread", name_of(b));
  return b->dev;
}
