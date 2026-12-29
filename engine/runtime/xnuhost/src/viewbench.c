// SPDX-License-Identifier: MIT
// view-bench: what does one mmap of a piece of the guest's RAM cost inside a running xnuhost? The GPU path builds a view per blob (a fresh span with
// each run of the RAM memfd mapped into it, then unmapped), and there one mmap takes 10-12 us against 1.4-2 us in a quiet process. Three variants
// tell the causes apart: the RAM memfd (shared with every guest process), a private memfd nobody else maps (any file in this address space), and
// anonymous memory (this address space alone). Pages are never touched: the mappings are made and removed, nothing else.
#define _GNU_SOURCE
#include "viewbench.h"
#include "xnuhost.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define RUNS 4096u
#define PIECE (16u * 1024u)
#define PRIV_SIZE ((uint64_t)RUNS * 4 * PIECE)   // 256 MiB

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 1u
#endif

enum { V_RAM, V_FILE, V_ANON, V_N };
static const char *const names[V_N] = { "ram", "file", "anon" };

typedef struct { uint64_t map_w, map_c, unmap_w, unmap_c; unsigned failed; } result;

static uint64_t clock_us(clockid_t id)
{
  struct timespec t;
  clock_gettime(id, &t);
  return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

// One variant: reserve, RUNS mmaps back to back (timed), one munmap (timed). fd < 0 = anonymous. False when the reservation fails.
static bool one(int fd, uint64_t size, result *r)
{
  const size_t total = (size_t)RUNS * PIECE;
  uint8_t *span = mmap(NULL, total, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (span == MAP_FAILED) return false;
  const uint64_t slots = fd >= 0 ? size / (4 * (uint64_t)PIECE) : 0;
  uint64_t prev = UINT64_MAX;
  uint64_t w0 = clock_us(CLOCK_MONOTONIC), c0 = clock_us(CLOCK_THREAD_CPUTIME_ID);
  for (unsigned i = 0; i < RUNS; i++) {
    void *want = span + (size_t)i * PIECE, *got;
    if (fd >= 0) {
      // Scattered, page-aligned offsets, no two neighbours adjacent in the file, so the kernel merges nothing.
      uint64_t off = ((uint64_t)i * 2654435761u % slots) * (4 * (uint64_t)PIECE);
      if (prev != UINT64_MAX && off == prev + PIECE) off = (off + 2 * (uint64_t)PIECE) % (slots * 4 * (uint64_t)PIECE);
      prev = off;
      got = mmap(want, PIECE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, (off_t)off);
    } else {
      // Alternate the protection so neighbours stay separate mappings.
      got = mmap(want, PIECE, (i & 1) ? PROT_READ : PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
    }
    if (got == MAP_FAILED) r->failed++;
  }
  uint64_t w1 = clock_us(CLOCK_MONOTONIC), c1 = clock_us(CLOCK_THREAD_CPUTIME_ID);
  munmap(span, total);
  uint64_t w2 = clock_us(CLOCK_MONOTONIC), c2 = clock_us(CLOCK_THREAD_CPUTIME_ID);
  r->map_w = w1 - w0; r->map_c = c1 - c0; r->unmap_w = w2 - w1; r->unmap_c = c2 - c1;
  return true;
}

int xh_viewbench_round(int ram_fd, uint64_t ram_size, int priv_fd, unsigned round, char *line, size_t cap)
{
  result res[V_N];
  memset(res, 0, sizeof res);
  unsigned failed = 0;
  for (unsigned k = 0; k < V_N; k++) {
    unsigned v = (round + k) % V_N;     // rotate, so no variant always goes first
    bool ok = v == V_RAM ? one(ram_fd, ram_size, &res[v]) : v == V_FILE ? one(priv_fd, PRIV_SIZE, &res[v]) : one(-1, 0, &res[v]);
    if (!ok) { snprintf(line, cap, "viewbench: no span: %s", strerror(errno)); return -1; }
    failed += res[v].failed;
  }
  int n = snprintf(line, cap, "viewbench: %u x %u KiB: ", RUNS, PIECE / 1024u);
  for (unsigned v = 0; v < V_N && n > 0 && (size_t)n < cap; v++)
    n += snprintf(line + n, cap - (size_t)n, "%s map %llu/%llu us unmap %llu/%llu us; ", names[v], (unsigned long long)res[v].map_w,
                  (unsigned long long)res[v].map_c, (unsigned long long)res[v].unmap_w, (unsigned long long)res[v].unmap_c);
  if (n > 0 && (size_t)n < cap) snprintf(line + n, cap - (size_t)n, "failed %u", failed);
  return (int)failed;
}

int xh_viewbench_memfd(void)
{
  int fd = memfd_create("xnuhost-vbench", MFD_CLOEXEC);
  if (fd < 0) return -1;
  if (ftruncate(fd, (off_t)PRIV_SIZE)) { close(fd); return -1; }
  return fd;
}

typedef struct { int ram_fd; uint64_t ram_size; unsigned secs; } args;

static void *bench_thread(void *p)
{
  args a = *(args *)p;
  int priv = xh_viewbench_memfd();
  if (priv < 0) { LOGI("viewbench: no private memfd: %s", strerror(errno)); return NULL; }
  for (unsigned round = 0;; round++) {
    struct timespec t = { (time_t)a.secs, 0 };
    nanosleep(&t, NULL);
    char line[400];
    xh_viewbench_round(a.ram_fd, a.ram_size, priv, round, line, sizeof line);
    LOGI("%s", line);
  }
  return NULL;
}

void xh_viewbench_start(int ram_fd, uint64_t ram_size, unsigned secs)
{
  static args a;                       // lives for the process: the thread outlives this call
  if (!secs) return;
  a = (args){ ram_fd, ram_size, secs };
  pthread_t th;
  if (pthread_create(&th, NULL, bench_thread, &a)) { LOGI("viewbench: no thread: %s", strerror(errno)); return; }
  pthread_setname_np(th, "xnuhost-vbench");
  pthread_detach(th);
}
