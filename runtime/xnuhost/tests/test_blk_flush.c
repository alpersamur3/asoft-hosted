// SPDX-License-Identifier: MIT
// The writable disk's flush on its own thread (src/virtio_blk.c), with fdatasync held back and made to fail
// (-Wl,--wrap=fdatasync): the doorbell returns, other requests are served meanwhile, a flush is answered only by an
// fdatasync that began after it, errors, resets and the engine's stop. Then late I/O (F_LATE_IO) on a slow disk: pread,
// pwrite and fallocate held back the same way, and preadv2 made to miss or to be refused.
#define _GNU_SOURCE
#include "xnuhost.h"
#include "imageset.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int checks, failures;
#define CHECK(cond) do { checks++; if (!(cond)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

void xh_virtio_blk_stop(void) __attribute__((weak));

// ---- what the device needs of the engine --------------------------------------------------------
#define BASE 0x80000000ull
#define RAM_SIZE (1u << 20)
static _Alignas(4096) uint8_t ram[RAM_SIZE];
void *xh_ram(uint64_t pa, uint64_t len) { return pa >= BASE && len <= RAM_SIZE && pa - BASE <= RAM_SIZE - len ? ram + (pa - BASE) : NULL; }
static int line[1024];
void xh_gic_set_spi(unsigned intid, bool level) { __atomic_store_n(&line[intid % 1024], level, __ATOMIC_SEQ_CST); }
int xh_mmio_add(const xh_mmio_region *region) { (void)region; return 0; }
static int unchecked, verified_off_thread;     // the image's chunks are not checked yet; checks run on a disk's thread
static pthread_t main_thread;
int xh_verify_range(xh_verify *v, int fd, uint64_t offset, uint64_t length)
{
  (void)v; (void)fd; (void)offset; (void)length;
  if (!pthread_equal(pthread_self(), main_thread)) __atomic_fetch_add(&verified_off_thread, 1, __ATOMIC_SEQ_CST);
  return 0;
}
bool xh_verify_done(xh_verify *v, uint64_t offset, uint64_t length) { (void)v; (void)offset; (void)length; return !__atomic_load_n(&unchecked, __ATOMIC_SEQ_CST); }

// ---- fdatasync, held back -----------------------------------------------------------------------
static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gate_cond = PTHREAD_COND_INITIALIZER;
static bool closed;
static int permits, entered, finished, fail_next, gave_up, delay_us;
static int io_writes, writes_at_flush;          // pwrites done; how many when the newest fdatasync began
static uint64_t seq, covered;                 // covered: the start of the newest fdatasync that succeeded and is over

int __real_fdatasync(int fd);
int __wrap_fdatasync(int fd);
int __wrap_fdatasync(int fd)
{
  pthread_mutex_lock(&gate);
  entered++;
  writes_at_flush = io_writes;
  const uint64_t started = ++seq;
  struct timespec until;
  clock_gettime(CLOCK_REALTIME, &until);
  until.tv_sec += 3;                           // never for good: a flush inside the doorbell must fail, not hang
  while (closed && !permits) if (pthread_cond_timedwait(&gate_cond, &gate, &until) == ETIMEDOUT) { gave_up++; break; }
  if (closed && permits) permits--;
  const bool fail = fail_next > 0;
  if (fail) fail_next--;
  const int us = delay_us;
  pthread_mutex_unlock(&gate);
  if (us) usleep((useconds_t)us);
  const int rc = fail ? -1 : __real_fdatasync(fd);
  pthread_mutex_lock(&gate);
  finished++;
  if (!rc && started > covered) covered = started;
  pthread_mutex_unlock(&gate);
  if (fail) errno = EIO;
  return rc;
}

// ---- the slow disk: pread, pwrite and fallocate held back ---------------------------------------
static bool io_closed;
static int fail_pwrite, fail_pread, fail_punch;
static int miss, refuse;                       // preadv2: nothing is in the page cache; the call is not there
static void io_wait(void)                      // under gate
{
  struct timespec until;
  clock_gettime(CLOCK_REALTIME, &until);
  until.tv_sec += 3;
  while (io_closed) if (pthread_cond_timedwait(&gate_cond, &gate, &until) == ETIMEDOUT) { gave_up++; break; }
}
static bool io_fails(int *count)
{
  pthread_mutex_lock(&gate);
  io_wait();
  const bool fail = *count > 0;
  if (fail) (*count)--;
  pthread_mutex_unlock(&gate);
  if (fail) errno = EIO;
  return fail;
}
ssize_t __real_pread(int fd, void *p, size_t n, off_t at);
ssize_t __wrap_pread(int fd, void *p, size_t n, off_t at);
ssize_t __wrap_pread(int fd, void *p, size_t n, off_t at) { return io_fails(&fail_pread) ? -1 : __real_pread(fd, p, n, at); }
ssize_t __real_pwrite(int fd, const void *p, size_t n, off_t at);
ssize_t __wrap_pwrite(int fd, const void *p, size_t n, off_t at);
ssize_t __wrap_pwrite(int fd, const void *p, size_t n, off_t at)
{
  if (io_fails(&fail_pwrite)) return -1;
  const ssize_t got = __real_pwrite(fd, p, n, at);
  pthread_mutex_lock(&gate);
  io_writes++;
  pthread_mutex_unlock(&gate);
  return got;
}
int __real_fallocate(int fd, int mode, off_t at, off_t n);
int __wrap_fallocate(int fd, int mode, off_t at, off_t n);
int __wrap_fallocate(int fd, int mode, off_t at, off_t n) { return io_fails(&fail_punch) ? -1 : __real_fallocate(fd, mode, at, n); }
static long (*real_preadv2)(int, void *, uint64_t, uint64_t, int);
static long test_preadv2(int fd, void *p, uint64_t n, uint64_t at, int flags)
{
  if (__atomic_load_n(&refuse, __ATOMIC_SEQ_CST)) { errno = ENOSYS; return -1; }
  if (__atomic_load_n(&miss, __ATOMIC_SEQ_CST)) { errno = EAGAIN; return -1; }
  return real_preadv2(fd, p, n, at, flags);
}
static void io_gate(bool close_it) { pthread_mutex_lock(&gate); io_closed = close_it; pthread_cond_broadcast(&gate_cond); pthread_mutex_unlock(&gate); }
static void set(int *x, int v) { __atomic_store_n(x, v, __ATOMIC_SEQ_CST); }

#define GATE_GET(x) ({ pthread_mutex_lock(&gate); __typeof__(x) v_ = (x); pthread_mutex_unlock(&gate); v_; })
static void gate_close(void) { pthread_mutex_lock(&gate); closed = true; permits = 0; entered = finished = 0; pthread_mutex_unlock(&gate); }
static void gate_open(void) { pthread_mutex_lock(&gate); closed = false; pthread_cond_broadcast(&gate_cond); pthread_mutex_unlock(&gate); }
static void gate_permit(void) { pthread_mutex_lock(&gate); permits++; pthread_cond_broadcast(&gate_cond); pthread_mutex_unlock(&gate); }
static bool reaches(const int *counter, int want)
{
  for (int i = 0; i < 5000; i++, usleep(1000)) if (GATE_GET(*counter) >= want) return true;
  return false;
}

// ---- a guest driver: 64 descriptors, chain `slot` at descriptor 4 * slot ------------------------
#define QSIZE 64
#define SLOTS 8
enum { T_IN = 0, T_OUT = 1, T_FLUSH = 4, T_DISCARD = 11 };
typedef struct { xh_virtio *dev; unsigned spi; uint64_t q; uint16_t avail, seen; bool done[SLOTS]; pthread_mutex_t lock; } driver;
struct vdesc { uint64_t addr; uint32_t len; uint16_t flags, next; };
#define R(d, off) xh_virtio_mmio_read((d)->dev, off, 4)
#define W(d, off, v) xh_virtio_mmio_write((d)->dev, off, 4, v)

static uint64_t slot_pa(const driver *d, unsigned slot) { return d->q + 0x4000 + slot * 0x1000; }
static uint8_t *data_of(const driver *d, unsigned slot) { return xh_ram(slot_pa(d, slot) + 0x100, 512); }
static uint8_t *status_of(const driver *d, unsigned slot) { return xh_ram(slot_pa(d, slot) + 0x800, 1); }
static uint16_t *used_of(const driver *d) { return xh_ram(d->q + 0x2000, 0x1000); }
static uint16_t used_index(const driver *d) { return __atomic_load_n(&used_of(d)[1], __ATOMIC_ACQUIRE); }
static uint32_t used_slot(const driver *d, unsigned i) { return ((uint32_t *)(used_of(d) + 2))[2 * (i % QSIZE)] / 4; }

static bool old_driver;                       // does not take the late flush
static bool late_io;                          // takes F_LATE_IO
static void driver_init(driver *d)
{
  memset(xh_ram(d->q, 0x4000), 0, 0x4000);
  d->avail = d->seen = 0;
  W(d, 0x70, 0); W(d, 0x70, 1); W(d, 0x70, 3);
  W(d, 0x14, 0);
  const uint32_t late = R(d, 0x10) & (1u << 23);                          // offered by the writable disks
  CHECK(!late == !!(R(d, 0x10) & (1u << 5)));
  CHECK(R(d, 0x10) & (1u << 22));                                          // every disk offers late I/O
  W(d, 0x24, 0); W(d, 0x20, (1u << 9) | (old_driver ? 0 : late) | (late_io ? 1u << 22 : 0)); W(d, 0x24, 1); W(d, 0x20, 1);
  W(d, 0x70, 11);
  CHECK(R(d, 0x70) & 8);
  W(d, 0x30, 0); W(d, 0x38, QSIZE);
  W(d, 0x80, (uint32_t)d->q); W(d, 0x84, 0);
  W(d, 0x90, (uint32_t)d->q + 0x1000); W(d, 0x94, 0);
  W(d, 0xa0, (uint32_t)d->q + 0x2000); W(d, 0xa4, 0);
  W(d, 0x44, 1);
  W(d, 0x70, 15);
}

static void post(driver *d, unsigned slot, uint32_t type, uint64_t sector)
{
  struct { uint32_t type, reserved; uint64_t sector; } *req = xh_ram(slot_pa(d, slot), 16);
  req->type = type; req->reserved = 0; req->sector = sector;
  *status_of(d, slot) = 0xff;
  struct vdesc *desc = (struct vdesc *)xh_ram(d->q, 0x1000) + 4 * slot;
  unsigned i = 0;
  desc[i++] = (struct vdesc){ slot_pa(d, slot), 16, 1, (uint16_t)(4 * slot + 1) };
  if (type != T_FLUSH) { desc[i] = (struct vdesc){ slot_pa(d, slot) + 0x100, type == T_DISCARD ? 16 : 512, (uint16_t)(1 | (type == T_IN ? 2 : 0)), (uint16_t)(4 * slot + i + 1) }; i++; }
  desc[i] = (struct vdesc){ slot_pa(d, slot) + 0x800, 1, 2, 0 };
  uint16_t *avail = xh_ram(d->q + 0x1000, 0x1000);
  avail[2 + d->avail % QSIZE] = (uint16_t)(4 * slot);
  __atomic_store_n(&avail[1], ++d->avail, __ATOMIC_RELEASE);
  W(d, 0x50, 0);
}

static bool used_reaches(const driver *d, uint16_t want)
{
  for (int i = 0; i < 5000; i++, usleep(1000)) if (used_index(d) == want) return true;
  return false;
}

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + 1e-9 * (double)t.tv_nsec; }

// ---- the tests ----------------------------------------------------------------------------------
static void test_pending(driver *d)
{
  driver_init(d);
  gate_close();
  const double t = now();
  post(d, 0, T_FLUSH, 0);
  CHECK(now() - t < 1.0);                                                 // the doorbell is back with the flush under way
  CHECK(used_index(d) == 0 && *status_of(d, 0) == 0xff);
  CHECK(R(d, 0x60) == 0 && !__atomic_load_n(&line[d->spi], __ATOMIC_SEQ_CST));
  CHECK(reaches(&entered, 1) && GATE_GET(finished) == 0);
  memset(data_of(d, 1), 0x5c, 512);
  post(d, 1, T_OUT, 9);                                                   // served meanwhile, ahead of the flush
  CHECK(used_index(d) == 1 && used_slot(d, 0) == 1 && *status_of(d, 1) == 0);
  memset(data_of(d, 2), 0, 512);
  post(d, 2, T_IN, 9);
  CHECK(used_index(d) == 2 && used_slot(d, 1) == 2 && *status_of(d, 2) == 0 && data_of(d, 2)[0] == 0x5c && data_of(d, 2)[511] == 0x5c);
  CHECK(*status_of(d, 0) == 0xff);
  W(d, 0x64, 1);
  gate_open();
  CHECK(used_reaches(d, 3) && used_slot(d, 2) == 0 && *status_of(d, 0) == 0);
  CHECK(R(d, 0x60) == 1 && __atomic_load_n(&line[d->spi], __ATOMIC_SEQ_CST));
  W(d, 0x64, 1);
}

// A driver without the feature gives the disk up 5 s after the doorbell returned: its flush is over by then.
static void *open_after(void *arg) { (void)arg; usleep(300 * 1000); gate_open(); return NULL; }
static void test_old_driver(driver *d)
{
  old_driver = true;
  driver_init(d);
  gate_close();
  pthread_t opener;
  pthread_create(&opener, NULL, open_after, NULL);
  const double t = now();
  post(d, 0, T_FLUSH, 0);
  CHECK(now() - t > 0.2 && used_index(d) == 1 && *status_of(d, 0) == 0 && GATE_GET(finished) == 1);
  pthread_join(opener, NULL);
  old_driver = false;
}

static void test_order(driver *d)
{
  driver_init(d);
  gate_close();
  post(d, 0, T_FLUSH, 0);
  CHECK(reaches(&entered, 1));
  memset(data_of(d, 1), 1, 512);
  post(d, 1, T_OUT, 3);
  post(d, 2, T_FLUSH, 0);                                                 // after that write: the running fdatasync is too early
  post(d, 3, T_FLUSH, 0);
  CHECK(used_index(d) == 1);
  gate_permit();
  CHECK(used_reaches(d, 2) && used_slot(d, 1) == 0);
  CHECK(reaches(&entered, 2));
  usleep(50 * 1000);
  CHECK(used_index(d) == 2 && *status_of(d, 2) == 0xff && *status_of(d, 3) == 0xff);
  gate_permit();
  CHECK(used_reaches(d, 4) && *status_of(d, 2) == 0 && *status_of(d, 3) == 0);
  CHECK(GATE_GET(entered) == 2);                                          // the two shared one
  gate_open();
}

static void test_error(driver *d)
{
  driver_init(d);
  gate_close();
  pthread_mutex_lock(&gate); fail_next = 1; pthread_mutex_unlock(&gate);
  post(d, 0, T_FLUSH, 0);
  CHECK(reaches(&entered, 1));
  post(d, 1, T_FLUSH, 0);                                                 // queued during the call that fails
  gate_open();
  CHECK(used_reaches(d, 2) && *status_of(d, 0) == 1 && *status_of(d, 1) == 1);
  post(d, 2, T_FLUSH, 0);
  CHECK(used_reaches(d, 3) && *status_of(d, 2) == 0);
}

// After a reset nothing of the old queue is written: the status bytes and the used ring keep what the guest put there.
static void test_reset(driver *d, bool queue_only)
{
  driver_init(d);
  gate_close();
  post(d, 0, T_FLUSH, 0);
  CHECK(reaches(&entered, 1));
  post(d, 1, T_FLUSH, 0);
  if (queue_only) { W(d, 0x30, 0); W(d, 0x44, 0); } else W(d, 0x70, 0);
  W(d, 0x64, 3);
  *status_of(d, 0) = *status_of(d, 1) = 0xaa;
  memset(used_of(d), 0x5a, 4 + 8 * QSIZE);
  gate_open();
  CHECK(reaches(&finished, 1));
  usleep(100 * 1000);
  uint8_t want[4 + 8 * QSIZE];
  memset(want, 0x5a, sizeof want);
  CHECK(*status_of(d, 0) == 0xaa && *status_of(d, 1) == 0xaa && !memcmp(used_of(d), want, sizeof want) && R(d, 0x60) == 0);
  driver_init(d);                                                          // and the device goes on
  post(d, 0, T_FLUSH, 0);
  CHECK(used_reaches(d, 1) && *status_of(d, 0) == 0);
}

// Several guest threads on one queue, each writing and flushing: each flush is answered after an fdatasync that began
// after it was posted.
#define THREADS 4
#define ROUNDS 100
typedef struct { driver *d; unsigned slot; int bad; } flusher;

static void reap(driver *d)                    // under d->lock
{
  const uint16_t idx = used_index(d);
  for (; d->seen != idx; d->seen++) d->done[used_slot(d, d->seen)] = true;
}

static uint8_t request(driver *d, unsigned slot, uint32_t type, uint64_t sector, uint64_t *posted)
{
  pthread_mutex_lock(&d->lock);
  d->done[slot] = false;
  if (posted) { pthread_mutex_lock(&gate); *posted = ++seq; pthread_mutex_unlock(&gate); }
  post(d, slot, type, sector);
  for (int i = 0; i < 50000; i++) {
    reap(d);
    if (d->done[slot]) break;
    pthread_mutex_unlock(&d->lock);
    usleep(100);
    pthread_mutex_lock(&d->lock);
  }
  const uint8_t status = d->done[slot] ? *status_of(d, slot) : 0xff;
  pthread_mutex_unlock(&d->lock);
  return status;
}

static void *flush_many(void *arg)
{
  flusher *f = arg;
  for (int i = 0; i < ROUNDS; i++) {
    memset(data_of(f->d, f->slot), i, 512);
    if (request(f->d, f->slot, T_OUT, f->slot, NULL) != 0) f->bad++;
    uint64_t posted;
    if (request(f->d, f->slot, T_FLUSH, 0, &posted) != 0) f->bad++;
    else if (GATE_GET(covered) <= posted) f->bad++;
  }
  return NULL;
}

static void test_threads(driver *d)
{
  driver_init(d);
  pthread_mutex_lock(&gate); delay_us = 1000; entered = 0; pthread_mutex_unlock(&gate);
  pthread_t t[THREADS];
  flusher f[THREADS];
  for (unsigned i = 0; i < THREADS; i++) { f[i] = (flusher){ d, i, 0 }; pthread_create(&t[i], NULL, flush_many, &f[i]); }
  for (unsigned i = 0; i < THREADS; i++) { pthread_join(t[i], NULL); CHECK(f[i].bad == 0); }
  CHECK(used_index(d) == 2 * THREADS * ROUNDS);
  printf("test_blk_flush: %d flushes, %d fdatasync calls\n", THREADS * ROUNDS, GATE_GET(entered));
  pthread_mutex_lock(&gate); delay_us = 0; pthread_mutex_unlock(&gate);
}

static void *open_later(void *arg) { (void)arg; usleep(200 * 1000); gate_open(); return NULL; }

// The stop: what is queued on one disk is answered before it returns; what was reset on another is not written.
static void test_stop(driver *d, driver *other)
{
  driver_init(d);
  driver_init(other);
  gate_close();
  post(d, 0, T_FLUSH, 0);
  CHECK(reaches(&entered, 1));
  post(d, 1, T_FLUSH, 0);
  post(other, 0, T_FLUSH, 0);
  CHECK(reaches(&entered, 2));
  W(other, 0x70, 0);
  *status_of(other, 0) = 0xaa;
  pthread_t opener;
  pthread_create(&opener, NULL, open_later, NULL);
  CHECK(xh_virtio_blk_stop != NULL);
  if (xh_virtio_blk_stop) xh_virtio_blk_stop();
  CHECK(used_index(d) == 2 && *status_of(d, 0) == 0 && *status_of(d, 1) == 0);
  CHECK(GATE_GET(finished) == 3 && *status_of(other, 0) == 0xaa && used_index(other) == 0);
  pthread_join(opener, NULL);
  post(d, 2, T_FLUSH, 0);                                                 // after the stop: in the doorbell
  CHECK(used_index(d) == 3 && *status_of(d, 2) == 0);
  if (xh_virtio_blk_stop) xh_virtio_blk_stop();                            // again: nothing
}

// ---- late I/O on a slow disk --------------------------------------------------------------------
static const char *path_a, *path_ro;
static uint8_t on_disk(const char *path, unsigned sector)
{
  uint8_t byte = 0xee;
  const int fd = open(path, O_RDONLY);
  if (__real_pread(fd, &byte, 1, (off_t)sector * 512) != 1) byte = 0xee;
  close(fd);
  return byte;
}
static void fill(driver *d, unsigned slot, int byte) { memset(data_of(d, slot), byte, 512); }
static uint8_t at_once(driver *d, unsigned slot, uint32_t type, uint64_t sector)   // the request's status after its doorbell
{
  const double t = now();
  post(d, slot, type, sector);
  CHECK(now() - t < 1.0);
  return *status_of(d, slot);
}
static uint8_t done(driver *d, unsigned slot)           // waits for every posted request
{
  CHECK(used_reaches(d, d->avail));
  return *status_of(d, slot);
}
static void range_of(driver *d, unsigned slot, uint64_t sector, uint32_t sectors)
{
  struct { uint64_t sector; uint32_t sectors, flags; } r = { sector, sectors, 0 };
  memcpy(data_of(d, slot), &r, sizeof r);
}
static bool quiet_line(const driver *d) { return R(d, 0x60) == 0 && !__atomic_load_n(&line[d->spi], __ATOMIC_SEQ_CST); }

static void test_io_doorbell(driver *d)
{
  driver_init(d);
  fill(d, 0, 0x11);
  CHECK(at_once(d, 0, T_OUT, 5) == 0 && quiet_line(d));
  CHECK(done(d, 0) == 0);
  usleep(50 * 1000);
  fill(d, 1, 0);
  CHECK(at_once(d, 1, T_IN, 5) == 0 && data_of(d, 1)[511] == 0x11 && quiet_line(d));   // a hit: in the doorbell, no interrupt

  io_gate(true);
  fill(d, 0, 0x22);
  CHECK(at_once(d, 0, T_OUT, 6) == 0 && used_index(d) == 3 && quiet_line(d));  // answered, the file not yet written
  CHECK(on_disk(path_a, 6) != 0x22);
  memset(data_of(d, 0), 0x99, 512);                                           // the buffer is the guest's again
  fill(d, 1, 0);
  CHECK(at_once(d, 1, T_IN, 5) == 0 && data_of(d, 1)[0] == 0x11);             // another place: still from the cache
  CHECK(at_once(d, 2, T_IN, 6) == 0xff);                                      // over the queued write: waits its turn
  set(&miss, 1);
  CHECK(at_once(d, 3, T_IN, 5) == 0xff);                                      // not in the cache: the thread's
  set(&miss, 0);
  CHECK(at_once(d, 4, T_FLUSH, 0) == 0xff && GATE_GET(entered) >= 0);
  range_of(d, 5, 16, 8);
  CHECK(at_once(d, 5, T_DISCARD, 0) == 0xff);
  CHECK(used_index(d) == 4 && quiet_line(d));
  io_gate(false);
  CHECK(done(d, 2) == 0 && data_of(d, 2)[0] == 0x22 && data_of(d, 2)[511] == 0x22);
  CHECK(*status_of(d, 3) == 0 && data_of(d, 3)[0] == 0x11 && *status_of(d, 4) == 0 && *status_of(d, 5) == 0);
  CHECK(used_slot(d, 4) == 2 && used_slot(d, 5) == 3 && used_slot(d, 6) == 4 && used_slot(d, 7) == 5);   // in order
  CHECK(on_disk(path_a, 6) == 0x22 && !quiet_line(d));
  W(d, 0x64, 3);
}

// A flush covers the writes answered before it: its fdatasync begins after their pwrite.
static void test_io_flush_covers(driver *d)
{
  driver_init(d);
  gate_close();
  gate_open();
  pthread_mutex_lock(&gate); io_writes = 0; pthread_mutex_unlock(&gate);
  io_gate(true);
  for (unsigned i = 0; i < 3; i++) { fill(d, i, 0x30 + i); CHECK(at_once(d, i, T_OUT, 10 + i) == 0); }
  post(d, 3, T_FLUSH, 0);
  usleep(50 * 1000);
  CHECK(GATE_GET(entered) == 0 && *status_of(d, 3) == 0xff);
  io_gate(false);
  CHECK(done(d, 3) == 0 && GATE_GET(entered) == 1 && GATE_GET(writes_at_flush) == 3);
  // A discard and then a write of the same place: the write stays.
  io_gate(true);
  range_of(d, 0, 24, 8);
  post(d, 0, T_DISCARD, 0);
  fill(d, 1, 0x44);
  CHECK(at_once(d, 1, T_OUT, 24) == 0);
  io_gate(false);
  CHECK(done(d, 0) == 0 && on_disk(path_a, 24) == 0x44 && on_disk(path_a, 25) == 0);
}

static void test_io_limit(driver *d)
{
  driver_init(d);
  xh_blk_write_behind = 1024;
  io_gate(true);
  CHECK(at_once(d, 0, T_OUT, 1) == 0);
  CHECK(at_once(d, 1, T_OUT, 2) == 0);
  CHECK(at_once(d, 2, T_OUT, 3) == 0xff);                                     // over the limit: answered after its pwrite
  io_gate(false);
  CHECK(done(d, 2) == 0);
  usleep(20 * 1000);
  CHECK(at_once(d, 3, T_OUT, 4) == 0);                                        // and room again
  CHECK(done(d, 3) == 0);
  xh_blk_write_behind = 8u << 20;
}

static void test_io_errors(driver *d)
{
  driver_init(d);
  set(&miss, 1);
  set(&fail_pread, 1);
  post(d, 0, T_IN, 1);
  CHECK(done(d, 0) == 1);
  set(&miss, 0);
  set(&fail_punch, 1);
  range_of(d, 1, 32, 8);
  post(d, 1, T_DISCARD, 0);
  CHECK(done(d, 1) == 1);
  set(&fail_pwrite, 1);
  io_gate(true);
  CHECK(at_once(d, 2, T_OUT, 1) == 0);                                        // answered before it fails
  io_gate(false);
  usleep(50 * 1000);
  io_gate(true);
  CHECK(at_once(d, 3, T_OUT, 1) == 0xff);                                     // no write-back after that
  io_gate(false);
  CHECK(done(d, 3) == 0);
  post(d, 4, T_FLUSH, 0);
  CHECK(done(d, 4) == 1);                                                     // the flush says so
  post(d, 5, T_FLUSH, 0);
  CHECK(done(d, 5) == 0);                                                     // once
  set(&fail_pwrite, 1);
  post(d, 6, T_OUT, 1);
  CHECK(done(d, 6) == 1);                                                     // and a late write says it itself
  CHECK(at_once(d, 7, T_IN, 1 << 20) == 1);                                   // outside the disk: at once
}

// After a reset no byte of the guest's is written; the writes it was answered are in the file.
static void test_io_reset(driver *d, bool queue_only)
{
  driver_init(d);
  io_gate(true);
  fill(d, 0, 0x55);
  CHECK(at_once(d, 0, T_OUT, 40) == 0);
  post(d, 1, T_IN, 40);
  post(d, 2, T_FLUSH, 0);
  usleep(20 * 1000);
  set(&miss, 1);
  post(d, 3, T_IN, 2);                                                        // queued behind: dropped with the queue
  set(&miss, 0);
  if (queue_only) { W(d, 0x30, 0); W(d, 0x44, 0); } else W(d, 0x70, 0);
  W(d, 0x64, 3);
  for (unsigned i = 0; i < 4; i++) { *status_of(d, i) = 0xaa; fill(d, i, 0xbb); }
  memset(used_of(d), 0x5a, 4 + 8 * QSIZE);
  io_gate(false);
  usleep(100 * 1000);
  for (unsigned i = 0; i < 4; i++) CHECK(*status_of(d, i) == 0xaa && data_of(d, i)[0] == 0xbb && data_of(d, i)[511] == 0xbb);
  CHECK(used_of(d)[1] == 0x5a5a && R(d, 0x60) == 0 && on_disk(path_a, 40) == 0x55);
  driver_init(d);
  post(d, 0, T_IN, 40);
  CHECK(done(d, 0) == 0 && data_of(d, 0)[0] == 0x55);
}

// A driver without the bit, after one with it: its read comes after the queued write. Alone, everything is as before.
static void *io_open_after(void *arg) { (void)arg; usleep(300 * 1000); io_gate(false); return NULL; }
static void test_io_old_driver(driver *d)
{
  driver_init(d);
  io_gate(true);
  fill(d, 0, 0x66);
  CHECK(at_once(d, 0, T_OUT, 41) == 0);
  late_io = false;
  driver_init(d);
  pthread_t opener;
  pthread_create(&opener, NULL, io_open_after, NULL);
  double t = now();
  post(d, 0, T_IN, 41);
  CHECK(now() - t > 0.2 && used_index(d) == 1 && data_of(d, 0)[0] == 0x66 && !quiet_line(d));
  pthread_join(opener, NULL);
  W(d, 0x64, 3);
  io_gate(true);
  pthread_create(&opener, NULL, io_open_after, NULL);
  t = now();
  post(d, 1, T_OUT, 42);                                                      // in the doorbell, with its interrupt
  CHECK(now() - t > 0.2 && used_index(d) == 2 && *status_of(d, 1) == 0 && !quiet_line(d));
  pthread_join(opener, NULL);
  W(d, 0x64, 3);
  late_io = true;
}

// A read-only image: a chunk not checked yet is checked, and read, on the disk's thread.
static void test_io_read_only(driver *ro)
{
  driver_init(ro);
  set(&unchecked, 1);
  io_gate(true);
  CHECK(at_once(ro, 0, T_IN, 1) == 0xff);
  io_gate(false);
  set(&verified_off_thread, 0);
  CHECK(done(ro, 0) == 0);
  set(&unchecked, 0);
  fill(ro, 1, 0x77);
  CHECK(at_once(ro, 1, T_OUT, 1) == 1 && at_once(ro, 2, T_FLUSH, 0) == 0);
}

// Guest threads writing and reading their own sector, with misses, flushing: every read sees the write before it.
static void *io_many(void *arg)
{
  flusher *f = arg;
  for (int i = 0; i < 4 * ROUNDS; i++) {
    fill(f->d, f->slot, i);
    if (request(f->d, f->slot, T_OUT, f->slot, NULL) != 0) f->bad++;
    memset(data_of(f->d, f->slot), 0xff, 512);
    if (request(f->d, f->slot, T_IN, f->slot, NULL) != 0 || data_of(f->d, f->slot)[0] != (uint8_t)i || data_of(f->d, f->slot)[511] != (uint8_t)i) f->bad++;
    if (i % 3 == 0) set(&miss, i & 1);
    if (i % 17 == 0 && request(f->d, f->slot, T_FLUSH, 0, NULL) != 0) f->bad++;
  }
  return NULL;
}
static void test_io_threads(driver *d)
{
  driver_init(d);
  xh_blk_write_behind = 1536;
  pthread_t t[THREADS];
  flusher f[THREADS];
  for (unsigned i = 0; i < THREADS; i++) { f[i] = (flusher){ d, i, 0 }; pthread_create(&t[i], NULL, io_many, &f[i]); }
  for (unsigned i = 0; i < THREADS; i++) { pthread_join(t[i], NULL); CHECK(f[i].bad == 0); }
  set(&miss, 0);
  xh_blk_write_behind = 8u << 20;
}

// The stop: what is queued is in the file and answered when it returns.
static void test_io_stop(driver *d, const char *path)
{
  driver_init(d);
  io_gate(true);
  fill(d, 0, 0x5d);
  CHECK(at_once(d, 0, T_OUT, 50) == 0);
  post(d, 1, T_IN, 50);
  post(d, 2, T_FLUSH, 0);
  // more writes than may be answered ahead, behind the flush: the stop writes every one of them, answered or not
  xh_blk_write_behind = 1024;
  for (unsigned i = 0; i < 3; i++) { fill(d, 5 + i, 0x61 + (int)i); post(d, 5 + i, T_OUT, 60 + i); }
  pthread_t opener;
  pthread_create(&opener, NULL, io_open_after, NULL);
  xh_virtio_blk_stop();
  xh_blk_write_behind = 8u << 20;
  CHECK(on_disk(path, 50) == 0x5d && used_index(d) == 6 && data_of(d, 1)[0] == 0x5d && *status_of(d, 2) == 0);
  for (unsigned i = 0; i < 3; i++) CHECK(on_disk(path, 60 + i) == 0x61 + i && *status_of(d, 5 + i) == 0);
  pthread_join(opener, NULL);
  fill(d, 3, 0x5e);
  post(d, 3, T_OUT, 51);                                                      // no thread: in the doorbell
  CHECK(used_index(d) == 7 && on_disk(path, 51) == 0x5e);
  post(d, 4, T_IN, 51);
  CHECK(used_index(d) == 8 && data_of(d, 4)[0] == 0x5e);
}

// A seccomp filter that traps preadv2, as Android's does for a call it does not list: the probe says no and goes on.
static void test_seccomp(const char *path)
{
  const pid_t child = fork();
  if (child == 0) {
    struct sock_filter filter[] = {
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_preadv2, 0, 1),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog prog = { sizeof filter / sizeof *filter, filter };
    xh_disk_config c = { .writable = true };
    snprintf(c.path, sizeof c.path, "%s", path);
    const char *error = NULL;
    xh_blk *disk = xh_blk_open(&c, &error);
    if (!disk || !xh_blk_nowait(disk)) _exit(2);                              // without the filter this host takes it
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) || prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog)) _exit(3);
    _exit(xh_blk_nowait(disk) ? 4 : 0);
  }
  int status = 0;
  CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static xh_virtio *disk_of(const char *path, bool writable, unsigned spi)
{
  FILE *f = fopen(path, "wb");
  static const uint8_t zeros[64 * 512];
  fwrite(zeros, 1, sizeof zeros, f);
  fclose(f);
  xh_disk_config c = { .writable = writable };
  snprintf(c.path, sizeof c.path, "%s", path);
  const char *error = NULL;
  xh_blk *disk = xh_blk_open(&c, &error);
  if (!disk) { printf("cannot open %s: %s\n", path, error); exit(1); }
  if (!writable) xh_blk_set_verify(disk, (xh_verify *)&unchecked);          // the stubs above answer for it
  return xh_virtio_blk_create(0, spi, disk);
}

int main(void)
{
  main_thread = pthread_self();
  real_preadv2 = xh_blk_preadv2;
  xh_blk_preadv2 = test_preadv2;
  char dir[] = "/tmp/blkflush.XXXXXX", a[64], b[64], c[64], e[64];
  if (!mkdtemp(dir)) return 1;
  snprintf(a, sizeof a, "%s/a.img", dir);
  snprintf(b, sizeof b, "%s/b.img", dir);
  snprintf(c, sizeof c, "%s/ro.img", dir);
  snprintf(e, sizeof e, "%s/e.img", dir);
  path_a = a;
  path_ro = c;
  { FILE *f = fopen(e, "wb"); static const uint8_t z[64 * 512]; fwrite(z, 1, sizeof z, f); fclose(f); }
  xh_blk_preadv2 = real_preadv2;
  test_seccomp(e);                                                          // before there are threads
  xh_blk_preadv2 = test_preadv2;
  static driver d, other, ro, old_host;
  d = (driver){ .dev = disk_of(a, true, 40), .spi = 40, .q = BASE + 0x10000, .lock = PTHREAD_MUTEX_INITIALIZER };
  other = (driver){ .dev = disk_of(b, true, 41), .spi = 41, .q = BASE + 0x30000, .lock = PTHREAD_MUTEX_INITIALIZER };
  ro = (driver){ .dev = disk_of(c, false, 42), .spi = 42, .q = BASE + 0x50000, .lock = PTHREAD_MUTEX_INITIALIZER };

  test_pending(&d);
  test_old_driver(&d);
  test_order(&d);
  test_error(&d);
  test_reset(&d, false);
  test_reset(&d, true);
  driver_init(&ro);
  gate_close();
  post(&ro, 0, T_FLUSH, 0);                                                // a read-only disk answers at once
  CHECK(used_index(&ro) == 1 && *status_of(&ro, 0) == 0 && GATE_GET(entered) == 0);
  gate_open();
  test_threads(&d);
  test_stop(&d, &other);
  CHECK(GATE_GET(gave_up) == 0);
  printf("test_blk_flush: late flush only: %d checks, %d failed\n", checks, failures);

  // Late I/O, on disks made anew (the stop ended the others' threads).
  late_io = true;
  d = (driver){ .dev = disk_of(a, true, 43), .spi = 43, .q = BASE + 0x70000, .lock = PTHREAD_MUTEX_INITIALIZER };
  ro = (driver){ .dev = disk_of(c, false, 44), .spi = 44, .q = BASE + 0x90000, .lock = PTHREAD_MUTEX_INITIALIZER };
  set(&refuse, 1);                                                          // a host that does not take preadv2
  old_host = (driver){ .dev = disk_of(e, true, 45), .spi = 45, .q = BASE + 0xb0000, .lock = PTHREAD_MUTEX_INITIALIZER };
  set(&refuse, 0);
  driver_init(&old_host);
  post(&old_host, 0, T_IN, 0);
  CHECK(done(&old_host, 0) == 0 && !quiet_line(&old_host));                 // every read is the thread's there
  test_io_doorbell(&d);
  test_io_flush_covers(&d);
  test_io_limit(&d);
  test_io_reset(&d, false);
  test_io_reset(&d, true);
  test_io_old_driver(&d);
  test_io_read_only(&ro);
  test_io_threads(&d);
  test_io_errors(&d);                                                       // last but one: write-back stays off after it
  test_io_stop(&old_host, e);
  CHECK(GATE_GET(gave_up) == 0);

  unlink(a); unlink(b); unlink(c); unlink(e); rmdir(dir);
  printf("test_blk_flush: %d checks, %d failed\n", checks, failures);
  return failures != 0;
}
