// The guest gives free pages back to Linux: ram_discard (hostcall.h), used by the hosted kernel's free-page
// reporting (kernel patch 0058, docs/booter.md 2.2). Portable: the host tests run it on a memfd of their own.
#define _GNU_SOURCE 1   // fallocate (glibc)
#include "xnuhost.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/falloc.h>
#include <sys/mman.h>
#include <time.h>

xh_discard_stats g_discard;
uint64_t xh_busy[XH_BUSY_KINDS];

static uint64_t now_ns(void)
{
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

uint64_t xh_mono_ns(void) { return now_ns(); }

void xh_breathe(uint64_t from, uint64_t budget)
{
  if (now_ns() - from < budget) nanosleep(&(struct timespec){ 0, XH_BREATH_NS }, NULL);
}

// [phys, phys + size) of the RAM memfd `fd`, whose first byte is physical address `fd_base`. Allowed only inside the
// kernel's window [lo, lo + len) (never the boot framebuffer or the GPU's pool above it) and page-aligned (`page`, the
// host's page size), or -EINVAL. A hole is punched in the memfd: Linux frees the pages and drops them from every
// mapping (xnuhost's window, every task that maps them); the next access reads zeros, a fresh page. The size of the memfd is kept (the GPU's udmabufs
// need its shrink seal; a punch is allowed under it).
int64_t xh_ram_discard_fd(int fd, uint64_t fd_base, uint64_t lo, uint64_t len, uint64_t phys, uint64_t size, uint64_t page)
{
  if (fd < 0 || page == 0 || ((phys | size) & (page - 1)) || size == 0 || lo < fd_base || phys < lo || phys - lo > len ||
      size > len - (phys - lo)) {
    __atomic_fetch_add(&g_discard.refused, 1, __ATOMIC_RELAXED);
    return -EINVAL;
  }
  uint64_t t0 = now_ns();
  int r = fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)(phys - fd_base), (off_t)size) ? -errno : 0;
  __atomic_fetch_add(&g_discard.ns, now_ns() - t0, __ATOMIC_RELAXED);
  __atomic_fetch_add(&g_discard.calls, 1, __ATOMIC_RELAXED);
  if (r) __atomic_fetch_add(&g_discard.failed, 1, __ATOMIC_RELAXED);
  else __atomic_fetch_add(&g_discard.bytes, size, __ATOMIC_RELAXED);
  return r;
}

// The pages of [base, base + size) that are in RAM, in bytes: mincore over 8 MiB at a time, a breath between two (7 GiB:
// under 100 ms). Called from the main loop and from ramlock.c's thread, neither holding a lock that a vCPU takes.
#define RESIDENT_PIECE  (8ull << 20)
#define RESIDENT_BUDGET 200000000ull           // ns
uint64_t xh_ram_resident(const void *base, uint64_t size, uint64_t page)
{
  unsigned char vec[2048];                     // one piece of 4 KiB pages
  if (!base || !page || ((uintptr_t)base & (page - 1))) return 0;
  uint64_t each = RESIDENT_PIECE / page;       // pages in a piece
  if (each > sizeof vec) each = sizeof vec;
  if (!each) each = 1;
  uint64_t resident = 0;
  const uint64_t from = now_ns();
  xh_busy_begin(XH_BUSY_MINCORE);
  for (uint64_t at = 0; at < size; at += each * page) {
    if (at) xh_breathe(from, RESIDENT_BUDGET);
    uint64_t length = size - at < each * page ? size - at : each * page;
    if (mincore((void *)((uintptr_t)base + at), (size_t)length, vec)) continue;
    uint64_t pages = (length + page - 1) / page;
    for (uint64_t i = 0; i < pages; i++) resident += vec[i] & 1;
  }
  xh_busy_end(XH_BUSY_MINCORE);
  return resident * page;
}
