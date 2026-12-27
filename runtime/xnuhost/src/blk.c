// SPDX-License-Identifier: MIT
// Disks backed by the image set's files. The role of UniXNU's RamBlock and VirtioMmioBlock back ends
// (https://github.com/UniXNU/RamBlock 60a54ce, https://github.com/UniXNU/VirtioMmioBlock 4e1013e):
// there the guest keeps a seed in RAM and changed pages in a store window; here Linux's page cache
// and a sparse file do both, so the store is simply a raw image the size of the Data disk.
//   read-only: os.img, systemos.img, app.img (raw APFS containers), opened O_RDONLY.
//   writable:  <data>/data.img, created sparse on the first start. A seed that is itself a disk image
//              (not a tar) is copied in, holes kept; a tar seed is the userland's to unpack.
//              What the guest frees comes back to the host: its unmap (virtio-blk discard) punches a hole.
#define _GNU_SOURCE
#include "xnuhost.h"
#include "imageset.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <ucontext.h>
#include <unistd.h>

struct xh_blk { int fd; uint64_t bytes; bool writable; xh_verify *verify; uint64_t discarded, discards, freed; bool no_holes; };

#define HOLE_BLOCK 4096ull                    // the host file system's block and the guest's (APFS)

#define DATA_DEFAULT_BYTES (32ull << 30)      // sparse: costs what the guest writes

static bool is_tar(int fd)
{
  char magic[6] = { 0 };
  return pread(fd, magic, 5, 257) == 5 && !memcmp(magic, "ustar", 5);
}

// Copies a seed image into a new store, skipping blocks of zeros so the store stays sparse.
static int copy_seed(int from, int to, uint64_t bytes)
{
  enum { CHUNK = 1 << 20 };
  static const char zeros[4096];
  char *buffer = malloc(CHUNK);
  if (!buffer) return -1;
  int rc = 0;
  for (uint64_t at = 0; at < bytes && !rc;) {
    ssize_t n = pread(from, buffer, CHUNK, (off_t)at);
    if (n <= 0) { rc = -1; break; }
    for (ssize_t b = 0; b < n; b += 4096) {
      size_t len = (size_t)(n - b < 4096 ? n - b : 4096);
      if (!memcmp(buffer + b, zeros, len)) continue;
      if (pwrite(to, buffer + b, len, (off_t)(at + (uint64_t)b)) != (ssize_t)len) { rc = -1; break; }
    }
    at += (uint64_t)n;
  }
  free(buffer);
  return rc;
}

xh_blk *xh_blk_open(const xh_disk_config *config, const char **error)
{
  struct stat st;
  xh_blk *b = calloc(1, sizeof *b);
  if (!b) { *error = "out of memory"; return NULL; }
  b->fd = -1;
  b->writable = config->writable;
  if (!config->writable) {
    b->fd = open(config->path, O_RDONLY | O_CLOEXEC);
    if (b->fd < 0 || fstat(b->fd, &st)) { *error = "cannot open the image"; goto bad; }
  } else {
    b->fd = open(config->path, O_RDWR | O_CLOEXEC);
    if (b->fd < 0 && errno == ENOENT) {
      // First start: a new store, written under a temporary name so a crash leaves no half store.
      char temporary[600];
      snprintf(temporary, sizeof temporary, "%s.new", config->path);
      int fd = open(temporary, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
      if (fd < 0) { *error = "cannot create the Data store"; goto bad; }
      uint64_t bytes = DATA_DEFAULT_BYTES;
      int seed = *config->seed ? open(config->seed, O_RDONLY | O_CLOEXEC) : -1;
      bool image = seed >= 0 && !is_tar(seed) && fstat(seed, &st) == 0 && st.st_size >= 4096;
      if (image && (uint64_t)st.st_size > bytes) bytes = (uint64_t)st.st_size;
      int rc = ftruncate(fd, (off_t)bytes);
      if (!rc && image) rc = copy_seed(seed, fd, (uint64_t)st.st_size);
      if (!rc) rc = fsync(fd);
      if (seed >= 0) close(seed);
      if (rc || rename(temporary, config->path)) { close(fd); unlink(temporary); *error = "cannot fill the new Data store"; goto bad; }
      b->fd = fd;
    }
    if (b->fd < 0 || fstat(b->fd, &st)) { *error = "cannot open the Data store"; goto bad; }
  }
  b->bytes = (uint64_t)st.st_size & ~511ull;
  if (b->bytes == 0) { *error = "the image is empty"; goto bad; }
  return b;
bad:
  if (b->fd >= 0) close(b->fd);
  free(b);
  return NULL;
}

// A blank Data store (no APFS container superblock, the kernel's own test) gets the empty container of the image set, for an
// OS volume that has no newfs_apfs (iOS 7). The file: for each block its number (u64) and its 4096 bytes, block 0 last. The
// store is emptied first: an erased one may still hold checkpoints. Block 0 goes in after the others are on the disk, so a
// store that was cut short is still blank. 1 = written, 0 = the store has a container, -1 = error.
int xh_blk_make_container(xh_blk *b, const char *path, const char **error)
{
  enum { BLOCK = 4096, RECORD = 8 + BLOCK };
  unsigned char record[RECORD], first[BLOCK];
  struct stat st;
  if (!b->writable || b->bytes < BLOCK || xh_blk_read(b, 0, first, BLOCK)) { *error = "the Data store cannot be read"; return -1; }
  if (!memcmp(first + 32, "NXSB", 4)) return 0;
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0 || fstat(fd, &st)) { *error = "cannot open the empty container"; goto bad; }
  *error = "the empty container is not one, or not for a store of this size";
  if (st.st_size < RECORD || st.st_size % RECORD) goto bad;
  uint64_t last = (uint64_t)st.st_size - RECORD, number, blocks;
  if (pread(fd, record, RECORD, (off_t)last) != RECORD) goto bad;
  memcpy(&number, record, 8);
  memcpy(&blocks, record + 8 + 40, 8);
  if (number || memcmp(record + 8 + 32, "NXSB", 4) || blocks > b->bytes / BLOCK) goto bad;
  if (ftruncate(b->fd, 0) || ftruncate(b->fd, (off_t)b->bytes)) { *error = "the Data store cannot be emptied"; goto bad; }
  for (uint64_t at = 0; at <= last; at += RECORD) {
    if (pread(fd, record, RECORD, (off_t)at) != RECORD) goto bad;
    memcpy(&number, record, 8);
    if (number >= blocks || (!number && at != last)) goto bad;
    if (at == last && fdatasync(b->fd)) { *error = "the Data store cannot be written"; goto bad; }
    if (xh_blk_write(b, number * BLOCK, record + 8, BLOCK)) { *error = "the Data store cannot be written"; goto bad; }
  }
  if (fdatasync(b->fd)) { *error = "the Data store cannot be written"; goto bad; }
  close(fd);
  return 1;
bad:
  if (fd >= 0) close(fd);
  return -1;
}

uint64_t xh_blk_bytes(const xh_blk *b) { return b->bytes; }
int xh_blk_fd(const xh_blk *b) { return b->fd; }
bool xh_blk_writable(const xh_blk *b) { return b->writable; }

// A read-only image whose chunks are checked against the image set's hash list before the guest
// gets them (imageset.c). A chunk that differs is a read error.
void xh_blk_set_verify(xh_blk *b, xh_verify *verify) { if (!b->writable) b->verify = verify; }

int xh_blk_read(xh_blk *b, uint64_t offset, void *buffer, uint64_t length)
{
  if (offset > b->bytes || length > b->bytes - offset) return -1;
  if (b->verify && xh_verify_range(b->verify, b->fd, offset, length)) return -1;
  for (uint64_t done = 0; done < length;) {
    ssize_t n = pread(b->fd, (char *)buffer + done, length - done, (off_t)(offset + done));
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return -1;
    done += (uint64_t)n;
  }
  return 0;
}

// preadv2 by its number: bionic has no wrapper before API 33.
#define NOWAIT_FLAG 0x00000008                // RWF_NOWAIT
static long raw_preadv2(int fd, void *buffer, uint64_t length, uint64_t offset, int flags)
{
  struct iovec v = { buffer, (size_t)length };
  return syscall(SYS_preadv2, fd, &v, 1, (unsigned long)offset, 0ul, flags);
}
long (*xh_blk_preadv2)(int, void *, uint64_t, uint64_t, int) = raw_preadv2;

// Android's seccomp filter for apps answers a call it does not list (preadv2 before Android 13) with SIGSYS, not with an
// error: for the one probe, the signal turns into ENOSYS.
static void refused(int signal, siginfo_t *info, void *context)
{
  (void)signal; (void)info;
  ucontext_t *u = context;
#if defined __aarch64__
  u->uc_mcontext.regs[0] = (uint64_t)-ENOSYS;
#elif defined __x86_64__
  u->uc_mcontext.gregs[REG_RAX] = -ENOSYS;
#else
  (void)u;
#endif
}

bool xh_blk_nowait(xh_blk *b)
{
  struct sigaction probe, old;
  memset(&probe, 0, sizeof probe);
  probe.sa_sigaction = refused;
  probe.sa_flags = SA_SIGINFO;
  sigemptyset(&probe.sa_mask);
  sigset_t sys, mask;
  sigemptyset(&sys);
  sigaddset(&sys, SIGSYS);
  if (sigaction(SIGSYS, &probe, &old)) return false;
  pthread_sigmask(SIG_UNBLOCK, &sys, &mask);
  char byte;
  const long n = xh_blk_preadv2(b->fd, &byte, 1, 0, NOWAIT_FLAG);
  const bool taken = n >= 0 || errno == EAGAIN;       // ENOSYS, EPERM, EOPNOTSUPP: the kernel, the filter or the file system
  pthread_sigmask(SIG_SETMASK, &mask, NULL);
  sigaction(SIGSYS, &old, NULL);
  return taken;
}

int xh_blk_read_nowait(xh_blk *b, uint64_t offset, void *buffer, uint64_t length)
{
  if (offset > b->bytes || length > b->bytes - offset) return 1;
  if (b->verify && !xh_verify_done(b->verify, offset, length)) return 1;
  for (uint64_t done = 0; done < length;) {
    const long n = xh_blk_preadv2(b->fd, (char *)buffer + done, length - done, offset + done, NOWAIT_FLAG);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return 1;                     // a part may be in the cache: what is missing fails with EAGAIN next
    done += (uint64_t)n;
  }
  return 0;
}

int xh_blk_write(xh_blk *b, uint64_t offset, const void *buffer, uint64_t length)
{
  if (!b->writable || offset > b->bytes || length > b->bytes - offset) return -1;
  for (uint64_t done = 0; done < length;) {
    ssize_t n = pwrite(b->fd, (const char *)buffer + done, length - done, (off_t)(offset + done));
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return -1;
    done += (uint64_t)n;
  }
  return 0;
}

int xh_blk_flush(xh_blk *b) { return b->writable ? fdatasync(b->fd) : 0; }

// The guest no longer needs this range (its unmap). The whole blocks inside it become a hole of the sparse file, so
// the host gets the space back; they read as zeros afterwards. Bytes of a block that is only partly in the range
// are not touched: a discard is a hint, and nothing outside the range may change. A file system that makes no
// holes is told once and the hint is dropped (the store then only grows, as before this existed).
int xh_blk_discard(xh_blk *b, uint64_t offset, uint64_t length)
{
  if (!b->writable || offset > b->bytes || length > b->bytes - offset) return -1;
  uint64_t from = (offset + HOLE_BLOCK - 1) & ~(HOLE_BLOCK - 1), to = (offset + length) & ~(HOLE_BLOCK - 1);
  if (to <= from || b->no_holes) return 0;
  // What the host gets back is what the file held of the range, which may be nothing (blocks never written): the
  // file's allocated size before and after says how much it was.
  struct stat before, after;
  bool measured = fstat(b->fd, &before) == 0;
  for (;;) {
    if (!fallocate(b->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)from, (off_t)(to - from))) break;
    if (errno == EINTR) continue;
    if (errno == EOPNOTSUPP || errno == ENOSYS) {
      b->no_holes = true;
      LOGI("data store: the file system makes no holes (%s): what the guest frees stays allocated", strerror(errno));
      return 0;
    }
    return -1;
  }
  if (measured && fstat(b->fd, &after) == 0 && after.st_blocks < before.st_blocks)
    __atomic_fetch_add(&b->freed, (uint64_t)(before.st_blocks - after.st_blocks) * 512, __ATOMIC_RELAXED);
  __atomic_fetch_add(&b->discarded, to - from, __ATOMIC_RELAXED);
  if (!__atomic_fetch_add(&b->discards, 1, __ATOMIC_RELAXED))
    LOGI("data store: the guest sends discards (its file system's unmap): what it frees comes back to the host");
  return 0;
}

uint64_t xh_blk_discarded(const xh_blk *b) { return b->discarded; }
uint64_t xh_blk_freed(const xh_blk *b) { return b->freed; }

// One line for the log, when the guest sent any: what it freed, and how much of that the host had and got back.
void xh_blk_report(const xh_blk *b)
{
  if (!b || !b->discards) return;
  LOGI("data store: %llu discards: the guest freed %llu MiB, %llu MiB of it was held on the host and came back",
       (unsigned long long)b->discards, (unsigned long long)(b->discarded >> 20), (unsigned long long)(b->freed >> 20));
}

void xh_blk_close(xh_blk *b)
{
  if (!b) return;
  xh_blk_report(b);
  if (b->writable) fsync(b->fd);
  close(b->fd);
  free(b);
}
