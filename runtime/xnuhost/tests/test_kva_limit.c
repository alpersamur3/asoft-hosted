// SPDX-License-Identifier: MIT
// The kernel's host mappings at vm.max_map_count itself (src/mem.c). The process is filled with mappings up to the real
// limit of the host (nothing is changed on it), then past it by the one mapping Linux lets through at the limit, which is
// where it refuses every later mmap(), a MAP_FIXED one that would free mappings included. The kernel's range must still be
// given back and mapped there, and a full process must not look like a flushed one.
#define _GNU_SOURCE
#include <stdarg.h>
#ifndef __aarch64__
__asm__(".macro yield\n  pause\n.endm");
#endif
#include <time.h>
// The tick goes by CLOCK_MONOTONIC: the test holds the clock.
static struct timespec test_now = { 1000, 0 };
static int test_clock(clockid_t c, struct timespec *t) { (void)c; *t = test_now; return 0; }
#define clock_gettime test_clock
#include "../src/mem.c"
static void pass_ms(long ms) { test_now.tv_nsec += ms * 1000000; test_now.tv_sec += test_now.tv_nsec / 1000000000; test_now.tv_nsec %= 1000000000; }

void xh_log(int level, const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  (void)level;
  vfprintf(stderr, fmt, ap);
  fputc('\n', stderr);
  va_end(ap);
}

static int checks, fails;
#define CHECK(c) do { checks++; if (!(c)) { fails++; fprintf(stderr, "FAIL line %d: %s (errno %s)\n", __LINE__, #c, strerror(errno)); } } while (0)

static long sysctl_limit(void)
{
  long v = 0;
  FILE *f = fopen("/proc/sys/vm/max_map_count", "r");
  if (f) { if (fscanf(f, "%ld", &v) != 1) v = 0; fclose(f); }
  return v;
}

#define RW (XH_PROT_READ | XH_PROT_WRITE)

// The tick: unmapping single pages out of one mapping makes mappings while the pages mapped go down. It has to see that.
static void tick_sees_unmaps(void)
{
  const uint64_t kva = g_mem.kva + (16ull << 20), phys = g_mem.phys, size = 32ull << 20;
  map_limit = count_own_maps() + 9000;           // room for some 7,500 before the tick must flush; 8,192 more come
  CHECK(xh_mem_kernel_map(kva, size, RW, phys) == 0);
  xh_kva_tick();
  const uint64_t before = atomic_load(&kva_flushes);
  for (uint64_t at = 4096; at < size; at += 8192) CHECK(xh_mem_kernel_unmap(kva + at, 4096) == 0);
  const long made = count_own_maps();
#ifdef KVA_COUNT_GAP
  xh_kva_tick();
  CHECK(kva_counts == 0 && atomic_load(&kva_flushes) == before);      // not yet: the tick comes ten times a second
  pass_ms(1100);
  xh_kva_tick();
  CHECK(kva_counts <= 1);
  pass_ms(KVA_COUNT_GAP * 1000);
#endif
  xh_kva_tick();
  fprintf(stderr, "test_kva_limit: tick after the unmaps: %ld mappings before it (limit set to %ld), %llu flush(es), %ld after\n", made, map_limit,
          (unsigned long long)(atomic_load(&kva_flushes) - before), count_own_maps());
  CHECK(atomic_load(&kva_flushes) == before + 1);
  // In slices: down to 5/8 of the limit (by the plan's estimate), not the whole range.
  const long left = count_own_maps();
  CHECK(left < made && left <= map_limit - map_limit / 4 - map_limit / 8 + 256 && left > map_limit / 4);
  CHECK(atomic_load(&kva_present) > 0);                 // not the whole range: pages are still there
}

// With root's limit nothing is sliced and nothing is given back before the reserve, as before.
static void tick_with_root(void)
{
  const long was = map_limit;
  map_limit = KVA_ROOTED;
  xh_kva_flush(false);
  xh_kva_tick();
  const uint64_t flushes = atomic_load(&kva_flushes), slices = atomic_load(&kva_slices);
  for (unsigned i = 0; i < 55000; i++) CHECK(xh_mem_kernel_map(g_mem.kva + i * 4096ull, 4096, RW, g_mem.phys + (i * 7919ull % 16000) * 4096) == 0);
  for (int i = 0; i < 700; i++) { pass_ms(100); xh_kva_tick(); }
  CHECK(count_own_maps() > 55000);
  CHECK(atomic_load(&kva_flushes) == flushes && atomic_load(&kva_slices) == slices);
  CHECK(xh_mem_kernel_unmap(g_mem.kva, 55000 * 4096ull) == 0);
  map_limit = was;
}

#ifdef KVA_COUNT_GAP
// How often the main loop's calls (every 100 ms) read /proc/self/maps: with nothing mapped once in KVA_COUNT_FAR seconds, with any
// amount of work never twice within KVA_COUNT_GAP.
static void tick_counts_by_the_clock(void)
{
  const uint64_t kva = g_mem.kva + (16ull << 20), phys = g_mem.phys;
  unsigned was = kva_counts;
  for (int i = 0; i < 6000; i++) { pass_ms(100); xh_kva_tick(); }
  CHECK(kva_counts - was == 600 / KVA_COUNT_FAR);
  // ... and once in KVA_COUNT_EVERY when more than half of the room is used, by mappings that are not the kernel's too.
  const size_t held = 32000;
  char *other = mmap(NULL, held * 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  for (size_t i = 1; i < held; i += 2) if (mprotect(other + i * 4096, 4096, PROT_READ)) { CHECK(!"mprotect"); break; }
  for (int i = 0; i < 650; i++) { pass_ms(100); xh_kva_tick(); }           // seen within a minute
  was = kva_counts;
  for (int i = 0; i < 600; i++) { pass_ms(100); xh_kva_tick(); }
  CHECK(kva_counts - was == 60 / KVA_COUNT_EVERY);
  munmap(other, held * 4096);
  was = kva_counts;
  for (int i = 0; i < 600; i++) {
    for (int k = 0; k < 2000; k++) atomic_fetch_add(&kva_churn, 1);     // 20,000 a second: far above a phone's 4,000
    if (!(i % 50)) CHECK(xh_mem_kernel_map(kva, 4096, RW, phys) == 0);
    pass_ms(100);
    xh_kva_tick();
  }
  fprintf(stderr, "test_kva_limit: %u counts in 60 s of heavy work\n", kva_counts - was);
  CHECK(kva_counts - was >= 1 && kva_counts - was <= 60 / KVA_COUNT_GAP + 1);
}

// Pages mapped and kept, `per_tick` every 100 ms, none merging with its neighbour: the tick must flush before map_limit is met.
static void tick_sees_fast_growth(unsigned per_tick)
{
  const uint64_t kva = g_mem.kva, phys = g_mem.phys, frames = (60ull << 20) / 4096;
  const uint64_t before = atomic_load(&kva_flushes);
  const unsigned was = kva_counts;
  long most = 0;
  uint64_t at = 0;
  xh_kva_flush(false);
  xh_kva_tick();
  for (int i = 0; i < 600; i++) {
    for (unsigned k = 0; k < per_tick; k++, at++)
      if (xh_mem_kernel_map(kva + (at % 120000) * 4096, 4096, RW, phys + (at * 7919 % frames) * 4096)) { CHECK(!"mapped"); return; }
    const long now = count_own_maps();
    if (now > most) most = now;
    pass_ms(100);
    xh_kva_tick();
  }
  fprintf(stderr, "test_kva_limit: %u pages a second: at most %ld mappings of %ld, %llu flushes, %u counts in 60 s\n", per_tick * 10, most, map_limit,
          (unsigned long long)(atomic_load(&kva_flushes) - before - 1), kva_counts - was);
  CHECK(most < map_limit);
  CHECK(atomic_load(&kva_flushes) - before > 1);
  // Under sustained growth the slices keep the count under the reserve, and the limit itself is never met. (Above 4,000 a
  // second the count can be a second old: there the whole flush at the reserve may still run.)
  if (per_tick <= 400) CHECK(most < map_limit - map_limit / 6);
  CHECK(atomic_load(&kva_flushes_full) == 0 && atomic_load(&kva_flushes_failed) == 0);
}
#endif

// count_own_maps reads a page at a time with pauses: the same number as one quick read, and the sleeps stop at the budget.
static long maps_quickly(void)
{
  static char buf[1 << 16];
  int fd = open("/proc/self/maps", O_RDONLY);
  long lines = 0;
  for (ssize_t n; (n = read(fd, buf, sizeof buf)) > 0;)
    for (ssize_t i = 0; i < n; i++) lines += buf[i] == '\n';
  close(fd);
  return lines;
}
static void count_is_the_same(void)
{
  const size_t held = 40000;
  char *other = mmap(NULL, held * 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  for (size_t i = 1; i < held; i += 2) if (mprotect(other + i * 4096, 4096, PROT_READ)) { CHECK(!"mprotect"); break; }
  const long quick = maps_quickly();
  uint64_t t0 = xh_mono_ns();
  const long paced = count_own_maps();
  const uint64_t slow_ns = xh_mono_ns() - t0;
  kva_count_budget = 0;
  t0 = xh_mono_ns();
  const long unpaced = count_own_maps();
  const uint64_t fast_ns = xh_mono_ns() - t0;
  kva_count_budget = KVA_COUNT_BUDGET;
  fprintf(stderr, "test_kva_limit: %ld mappings: counted %ld in %.1f ms paced, %ld in %.1f ms past the budget\n", quick, paced, slow_ns / 1e6,
          unpaced, fast_ns / 1e6);
  CHECK(quick > 40000 && paced == quick && unpaced == quick);
  CHECK(fast_ns < slow_ns);
  munmap(other, held * 4096);
}

// The slow mmaps' line: the buckets, and what ran at the time or began during it.
static void slow_mmaps_are_told(void)
{
  const uint64_t all = kva_mmaps, over = kva_mmap_over[0], over20 = kva_mmap_over[1], over50 = kva_mmap_over[2], alone = kva_mmap_alone;
  const uint64_t maps = kva_mmap_with[XH_BUSY_MAPS], core = kva_mmap_with[XH_BUSY_MINCORE], give = kva_mmap_with[XH_BUSY_GIVE];
  kva_mmap_done(kva_now(), kva_see());                                       // quick
  kva_mmap_done(kva_now() - 6000000, kva_see());                             // 6 ms, nothing ran
  xh_busy_begin(XH_BUSY_MAPS);
  kva_mmap_done(kva_now() - 30000000, kva_see());                            // 30 ms, a count running since before
  xh_busy_end(XH_BUSY_MAPS);
  kva_seen s = kva_see();
  xh_busy_begin(XH_BUSY_MINCORE); xh_busy_end(XH_BUSY_MINCORE);              // came and went during it
  xh_busy_begin(XH_BUSY_GIVE);
  kva_mmap_done(kva_now() - 60000000, s);                                    // 60 ms, both
  xh_busy_end(XH_BUSY_GIVE);
  CHECK(kva_mmaps == all + 4 && kva_mmap_over[0] == over + 3 && kva_mmap_over[1] == over20 + 2 && kva_mmap_over[2] == over50 + 1);
  CHECK(kva_mmap_alone == alone + 1 && kva_mmap_with[XH_BUSY_MAPS] == maps + 1 && kva_mmap_with[XH_BUSY_MINCORE] == core + 1 &&
        kva_mmap_with[XH_BUSY_GIVE] == give + 1);
  CHECK(kva_mmap_longest >= 60000000);
  for (int k = 0; k < XH_BUSY_KINDS; k++) CHECK(!(uint32_t)xh_busy[k]);      // every begin has its end
  xh_kva_slow_log(false);
  xh_kva_slow_log(true);
}

int main(void)
{
  const long limit = sysctl_limit();
  if (limit <= 0 || limit > 4 * 1048576L) { fprintf(stderr, "test_kva_limit: skipped (vm.max_map_count %ld)\n", limit); return 0; }
  CHECK(xh_mem_create(64ull << 20) == 0);
  CHECK(xh_mem_map(0) == 0);
  CHECK(xh_mem_kva() == 0);
  count_is_the_same();
  slow_mmaps_are_told();
  tick_sees_unmaps();
  kva_count_budget = 0;                          // the loops below count thousands of times
#ifdef KVA_COUNT_GAP
  map_limit = 65530;                             // a phone's
  tick_with_root();
  tick_counts_by_the_clock();
  tick_sees_fast_growth(150);
  tick_sees_fast_growth(400);
  tick_sees_fast_growth(1000);
#endif
  xh_kva_flush(false);
  atomic_store(&kva_flushes, 0);
  atomic_store(&kva_flushes_full, 0);
  map_limit = limit;
  const uint64_t kva = g_mem.kva, phys = g_mem.phys;
  // The kernel's mappings: every second page of RAM, so that none merges with its neighbour.
  const unsigned kpages = 512;
  for (unsigned i = 0; i < kpages; i++) CHECK(xh_mem_kernel_map(kva + i * 4096ull, 4096, RW, phys + 2 * i * 4096ull) == 0);
  for (unsigned i = 0; i < kpages; i++) *(volatile uint32_t *)(uintptr_t)(kva + i * 4096ull) = i + 1;
  // The rest of the process: fill up to the limit (a page of another protection in the middle of a reservation: two more
  // mappings), until Linux refuses the split.
  const uint64_t filler_pages = (uint64_t)limit + 4096;
  char *filler = mmap(NULL, filler_pages * 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  CHECK(filler != MAP_FAILED);
  uint64_t at = 1;
  while (at + 1 < filler_pages && mprotect(filler + at * 4096, 4096, PROT_READ) == 0) at += 2;
  CHECK(errno == ENOMEM);
  // ... and past it: mmap() itself still works AT the limit, so single pages that merge with no neighbour (protections in
  // turn) add one mapping each until it refuses everything.
  unsigned over = 0;
  while (over < 4096 && mmap(NULL, 4096, over & 1 ? PROT_READ : PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) != MAP_FAILED) over++;
  errno = 0;
  void *probe = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  const bool refuses_all = probe == MAP_FAILED && errno == ENOMEM;
  fprintf(stderr, "test_kva_limit: limit %ld, %ld mappings, %u mapped past the limit, a new mmap %s\n", limit, count_own_maps(), over,
          refuses_all ? "refused (ENOMEM)" : "still works");
  if (!refuses_all) munmap(probe, 4096);
  // The kernel maps a page: the flush at ENOMEM has to make room.
  int64_t r = xh_mem_kernel_map(kva + 4096ull * 4096, 4096, RW, phys + 4096);
  CHECK(refuses_all);
  CHECK(r == 0);
  if (r == 0) *(volatile uint32_t *)(uintptr_t)(kva + 4096ull * 4096) = 7;
  // ... and what it mapped before comes back at a touch.
  CHECK(xh_kva_fault(kva, XH_PROT_WRITE) || *(volatile uint32_t *)(uintptr_t)kva == 1);
  const long after = count_own_maps();
  fprintf(stderr, "test_kva_limit: after the kernel's map: %ld mappings, %llu flushes (%llu at the limit)\n", after,
          (unsigned long long)atomic_load(&kva_flushes), (unsigned long long)atomic_load(&kva_flushes_full));
  CHECK(after < limit);
#ifdef KVA_BALLAST
  // With nothing held back to give up (another thread's mappings took the room for good): the flush must still work.
  munmap(kva_ballast, kva_ballast_bytes);
  kva_ballast = NULL;
  while (mmap(NULL, 4096, over++ & 1 ? PROT_READ : PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) != MAP_FAILED && over < 16384) {}
  CHECK(xh_kva_flush(true));
  CHECK(xh_mem_kernel_map(kva + 4096ull * 4096, 4096, RW, phys + 4096) == 0);
  // ... and with room again the next flush takes spares anew.
  munmap(filler, filler_pages * 4096);
  CHECK(xh_kva_flush(false));
  CHECK(kva_ballast != NULL);
#endif
  munmap(filler, filler_pages * 4096);
  fprintf(stderr, "test_kva_limit: %d checks, %d failed\n", checks, fails);
  return fails != 0;
}
