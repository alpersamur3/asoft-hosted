// SPDX-License-Identifier: MIT
// The kernel's range given back in slices (src/mem.c) while other threads use it: refills, pins, system calls with a kernel
// buffer and the kernel's own maps and unmaps beside slices and whole flushes; the data stays what was written, and afterwards
// every entry that says "mapped" is. `test_kva_slice measure` times one whole flush against one round of slices.
#define _GNU_SOURCE
#include <signal.h>
#include <stdarg.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <ucontext.h>
#ifndef __aarch64__
__asm__(".macro yield\n  pause\n.endm");
#endif
// One thread can ask for something to happen right before or after its next mmap of a page of the RAM: the interleavings
// with a slice that threads would meet once in a million.
static __thread void (*before_map)(void), (*after_map)(void);
static void *hooked_mmap(void *at, size_t size, int prot, int flags, int fd, off_t off)
{
  void (*f)(void) = (flags & MAP_SHARED) ? before_map : NULL;
  if (f) { before_map = NULL; f(); }
  void *p = mmap(at, size, prot, flags, fd, off);
  f = (flags & MAP_SHARED) ? after_map : NULL;
  if (f) { after_map = NULL; f(); }
  return p;
}
#define mmap(...) hooked_mmap(__VA_ARGS__)
#include "../src/mem.c"

void xh_log(int level, const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  (void)level;
  vfprintf(stderr, fmt, ap);
  fputc('\n', stderr);
  va_end(ap);
}

static _Atomic int checks, fails;
#define CHECK(c) do { checks++; if (!(c)) { if (atomic_fetch_add(&fails, 1) < 20) fprintf(stderr, "FAIL line %d: %s (errno %s)\n", __LINE__, #c, strerror(errno)); } } while (0)
#define RW (XH_PROT_READ | XH_PROT_WRITE)

static __thread bool no_fault;                 // inside a pin: a fault there is what the signal handler cannot take
static _Atomic uint64_t faults, pinned_faults;
static void segv(int signo, siginfo_t *info, void *context)
{
#if defined(__x86_64__)
  const uint64_t err = (uint64_t)((ucontext_t *)context)->uc_mcontext.gregs[REG_ERR];
  const int access = err & 2 ? XH_PROT_WRITE : XH_PROT_READ;
#else
  const int access = XH_PROT_READ;
  (void)context;
#endif
  const int saved = errno;
  if (no_fault) atomic_fetch_add(&pinned_faults, 1);
  atomic_fetch_add(&faults, 1);
  if (!xh_kva_fault((uint64_t)(uintptr_t)info->si_addr, access)) {
    static const char line[] = "FAIL: a fault no refill answers\n";
    if (write(2, line, sizeof line - 1) < 0) {}
    signal(signo, SIG_DFL);
  }
  errno = saved;
}

static uint64_t now_ns(void) { return kva_now(); }
static uint64_t frames;
static uint64_t kaddr(uint64_t page) { return g_mem.kva + page * 4096; }
static uint32_t *frame_word(uint64_t frame) { return (uint32_t *)(g_mem.host + frame * 4096); }

// ---- the stress --------------------------------------------------------------------------------
// Pages [0, SHARED) are frame i, every second in a row of runs and singles; each worker adds to its own word of them.
#define SHARED   6000u
#define WORKERS  4
#define CHANGING 512u                          // pages after them that one thread maps and unmaps: frames from SHARED on
static _Atomic bool stop;
static uint64_t shared_frame(uint64_t i) { return (i / 64) & 1 ? i : (i ^ 1); }    // singles (swapped pairs) and runs of 64
static uint32_t added[WORKERS][SHARED];

static void *worker(void *arg)
{
  const unsigned w = (unsigned)(uintptr_t)arg;
  unsigned seed = w * 2654435761u + 1;
  while (!atomic_load(&stop)) {
    const unsigned i = rand_r(&seed) % SHARED;
    volatile uint32_t *p = (volatile uint32_t *)(uintptr_t)(kaddr(i) + 4 * (1 + w));
    CHECK(*p == added[w][i]);
    *p = ++added[w][i];
    CHECK(*(volatile uint32_t *)(uintptr_t)kaddr(i) == 0xc0de0000u + (uint32_t)shared_frame(i));
  }
  return NULL;
}

// The signal handler's way: pin, then write with no fault allowed.
static _Atomic uint64_t pins_done;
static void *pinner(void *arg)
{
  const unsigned cpu = (unsigned)(uintptr_t)arg;
  unsigned seed = cpu + 99;
  uint32_t n = 0;
  while (!atomic_load(&stop)) {
    const unsigned i = rand_r(&seed) % (SHARED - 4);
    xh_kva_pin(cpu, kaddr(i) + 2048, 3 * 4096);
    no_fault = true;
    n++;
    for (unsigned k = 0; k < 4; k++) *(volatile uint32_t *)(uintptr_t)(kaddr(i + k) + 4 * (32 + cpu)) = n;
    if (!(n & 63)) usleep(50);                  // a slice meets the pin
    for (unsigned k = 0; k < 4; k++) CHECK(*(volatile uint32_t *)(uintptr_t)(kaddr(i + k) + 4 * (32 + cpu)) == n);
    no_fault = false;
    xh_kva_unpin(cpu);
    atomic_fetch_add(&pins_done, 1);
  }
  return NULL;
}

// A system call with a kernel buffer (task.c's xh_task_read): EFAULT never reaches the caller.
static _Atomic uint64_t calls_done, calls_short;
static void *caller(void *arg)
{
  (void)arg;
  unsigned seed = 7;
  static char back[64];
  while (!atomic_load(&stop)) {
    const unsigned i = rand_r(&seed) % (SHARED - 3);
    void *buffer = (void *)(uintptr_t)(kaddr(i) + 3000);
    struct iovec local = { buffer, 64 }, remote = { back, 64 };
    ssize_t n;
    for (int again = 0;; again++) {
      const uint32_t gen = xh_kva_generation();
      xh_kva_touch(buffer, 64);
      n = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
      if (xh_kva_generation() == gen || again == 3) break;
    }
    if (n != 64) atomic_fetch_add(&calls_short, 1);
    atomic_fetch_add(&calls_done, 1);
    usleep(20);
  }
  return NULL;
}

// The kernel changing its page table under the slices.
static _Atomic uint64_t changes;
static void *changer(void *arg)
{
  (void)arg;
  unsigned seed = 3;
  static uint32_t mapped[CHANGING];             // 0: not mapped; else frame
  while (!atomic_load(&stop)) {
    const unsigned i = rand_r(&seed) % CHANGING;
    const uint64_t at = kaddr(SHARED + i);
    if (mapped[i] && rand_r(&seed) % 3 == 0) {
      CHECK(xh_mem_kernel_unmap(at, 4096) == 0);
      mapped[i] = 0;
      CHECK(!xh_kva_fault(at, XH_PROT_READ));   // gone for good: no refill brings it back
    } else {
      const uint32_t f = SHARED + rand_r(&seed) % CHANGING;
      CHECK(xh_mem_kernel_map(at, 4096, RW, g_mem.phys + f * 4096ull) == 0);
      mapped[i] = f;
    }
    if (mapped[i]) CHECK(*(volatile uint32_t *)(uintptr_t)at == 0xc0de0000u + mapped[i]);
    atomic_fetch_add(&changes, 1);
  }
  return NULL;
}

static _Atomic uint64_t trimmed, wholes;
static void *slicer(void *arg)
{
  (void)arg;
  for (unsigned n = 0; !atomic_load(&stop); n++) {
    if (n % 16 == 15) { CHECK(xh_kva_flush(false)); atomic_fetch_add(&wholes, 1); }
    else atomic_fetch_add(&trimmed, (uint64_t)kva_trim(n & 1 ? 1000 : 1L << 30));
    usleep(1000);
  }
  return NULL;
}

// Quiet now: whatever an entry of the current generation says is mapped, is (no refill in the way: a system call fails instead).
static uint64_t entries_that_lie(uint64_t pages)
{
  const uint32_t gen = atomic_load(&kva_gen) & 0xffffu;
  uint64_t lie = 0;
  for (uint64_t i = 0; i < pages; i++) {
    const uint64_t e = atomic_load(&kva_entry[i]);
    if (!(e & KE_VALID) || KE_GEN(e) != gen) continue;
    uint32_t v = 0;
    struct iovec local = { &v, 4 }, remote = { (void *)(uintptr_t)kaddr(i), 4 };
    if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) != 4 || v != 0xc0de0000u + (uint32_t)KE_PAGE(e)) lie++;
  }
  return lie;
}

static void stress(unsigned seconds)
{
  for (uint64_t f = 0; f < frames; f++) *frame_word(f) = 0xc0de0000u + (uint32_t)f;
  for (unsigned i = 0; i < SHARED; i++) CHECK(xh_mem_kernel_map(kaddr(i), 4096, RW, g_mem.phys + shared_frame(i) * 4096) == 0);
  pthread_t t[WORKERS + 5];
  unsigned n = 0;
  for (unsigned w = 0; w < WORKERS; w++) pthread_create(&t[n++], NULL, worker, (void *)(uintptr_t)w);
  pthread_create(&t[n++], NULL, pinner, (void *)(uintptr_t)0);
  pthread_create(&t[n++], NULL, pinner, (void *)(uintptr_t)1);
  pthread_create(&t[n++], NULL, caller, NULL);
  pthread_create(&t[n++], NULL, changer, NULL);
  pthread_create(&t[n++], NULL, slicer, NULL);
  sleep(seconds);
  atomic_store(&stop, true);
  while (n) pthread_join(t[--n], NULL);
  CHECK(entries_that_lie(SHARED + CHANGING) == 0);
  for (unsigned w = 0; w < WORKERS; w++)
    for (unsigned i = 0; i < SHARED; i++)
      if (frame_word(shared_frame(i))[1 + w] != added[w][i]) { CHECK(!"a write is where it was put"); break; }
  CHECK(pinned_faults == 0);
  CHECK(calls_short == 0);
  CHECK(trimmed > 0 && wholes > 0 && faults > 0 && pins_done > 0 && calls_done > 0 && changes > 0);
  CHECK(atomic_load(&kva_flushes_failed) == 0);
  fprintf(stderr, "test_kva_slice: %u s: %llu slices, %llu whole flushes, %llu refills (%llu met the kernel changing the page), %llu pins, "
          "%llu system calls, %llu kernel maps and unmaps; %llu faults in a pin\n", seconds, (unsigned long long)kva_slices,
          (unsigned long long)wholes, (unsigned long long)kva_refills, (unsigned long long)kva_refill_races, (unsigned long long)pins_done,
          (unsigned long long)calls_done, (unsigned long long)changes, (unsigned long long)pinned_faults);
}

// ---- a slice at each place of a refill and of a kernel map ------------------------------------
#define HOOKED 9000u                           // a page of a chunk of its own
static void slice_here(void) { CHECK(kva_give_slice(HOOKED, HOOKED + 1)); }
static bool mapped_now(uint64_t page)
{
  uint32_t v;
  struct iovec local = { &v, 4 }, remote = { (void *)(uintptr_t)kaddr(page), 4 };
  return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == 4;
}
static bool says_mapped(uint64_t page)
{
  const uint64_t e = atomic_load(&kva_entry[page]);
  return (e & KE_VALID) && KE_GEN(e) == (atomic_load(&kva_gen) & 0xffffu);
}
static void orders(void)
{
  CHECK(xh_mem_kernel_map(kaddr(HOOKED), 4096, RW, g_mem.phys) == 0);
  for (int flushed = 0; flushed < 2; flushed++)         // the page mapped, or given back by a slice before this one
    for (int after = 0; after < 2; after++) {           // the slice before the refill, or between its mmap and its stamp
      if (flushed) slice_here();
      else CHECK(xh_kva_fault(kaddr(HOOKED), XH_PROT_READ));
      CHECK(says_mapped(HOOKED) == !flushed && mapped_now(HOOKED) == !flushed);
      if (after) after_map = slice_here; else before_map = slice_here;
      CHECK(xh_kva_fault(kaddr(HOOKED), XH_PROT_READ));
      CHECK(mapped_now(HOOKED));                        // a refill ends with the page there, and no entry lies
    }
  for (int after = 0; after < 2; after++) {             // the same around the map the kernel asked for
    if (after) after_map = slice_here; else before_map = slice_here;
    CHECK(xh_mem_kernel_map(kaddr(HOOKED), 4096, RW, g_mem.phys) == 0);
    CHECK(mapped_now(HOOKED) || !says_mapped(HOOKED));
    CHECK(xh_kva_fault(kaddr(HOOKED), XH_PROT_READ) && mapped_now(HOOKED));
  }
  // Pages of a chunk nothing was ever mapped in are never part of a slice.
  CHECK(!atomic_load(&kva_used[(HOOKED + 4096) / KVA_CHUNK]));
  // A whole flush after slices, and slices after it.
  for (unsigned i = 0; i < 2048; i++) { *frame_word(2 * i) = i; CHECK(xh_mem_kernel_map(kaddr(i), 4096, RW, g_mem.phys + 2 * i * 4096ull) == 0); }
  CHECK(kva_trim(300) >= 300);
  CHECK(xh_kva_flush(true));
  for (unsigned i = 0; i < 2048; i++) CHECK(!mapped_now(i) && !says_mapped(i));
  CHECK(kva_present == 0 && kva_trim(1) == 0);
  for (unsigned i = 0; i < 2048; i++) CHECK(*(volatile uint32_t *)(uintptr_t)kaddr(i) == i);
  CHECK(kva_present == 2048);
  CHECK(kva_trim(1L << 30) >= 2048);
  CHECK(kva_present == 0);
  for (unsigned i = 0; i < 2048; i++) CHECK(!mapped_now(i) && *(volatile uint32_t *)(uintptr_t)kaddr(i) == i);
  CHECK(xh_mem_kernel_unmap(kaddr(0), 2048 * 4096) == 0);
  CHECK(xh_mem_kernel_unmap(kaddr(HOOKED), 4096) == 0);
}

// ---- the measurement ---------------------------------------------------------------------------
#define SINGLES 45000u                         // mappings of one page
#define RUNS    9000u                          // and of eight
#define ALL     (SINGLES + 8 * RUNS)
static _Atomic bool probing;
static _Atomic uint64_t probe_max, probe_n;
// Another thread's mmap: what it waits is the process's mmap lock.
static void *probe(void *arg)
{
  (void)arg;
  while (!atomic_load(&stop)) {
    const bool on = atomic_load(&probing);
    const uint64_t t0 = now_ns();
    void *p = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p != MAP_FAILED) munmap(p, 4096);
    const uint64_t ns = now_ns() - t0;
    if (on) { kva_longest(&probe_max, ns); atomic_fetch_add(&probe_n, 1); }
    usleep(100);
  }
  return NULL;
}

static void fill(void)
{
  for (uint64_t i = 0; i < SINGLES; i++) CHECK(xh_mem_kernel_map(kaddr(i), 4096, RW, g_mem.phys + ((i * 7919) % frames) * 4096) == 0);
  for (uint64_t r = 0; r < RUNS; r++)
    CHECK(xh_mem_kernel_map(kaddr(SINGLES + 8 * r), 8 * 4096, RW, g_mem.phys + ((r * 16) % (frames - 8)) * 4096) == 0);
}
static uint64_t touch_all(void)
{
  const uint64_t before = atomic_load(&faults), t0 = now_ns();
  for (uint64_t i = 0; i < ALL; i++) (void)*(volatile uint32_t *)(uintptr_t)kaddr(i);
  fprintf(stderr, "  touching all %u pages again: %llu faults, %.0f ms\n", ALL, (unsigned long long)(atomic_load(&faults) - before), (now_ns() - t0) / 1e6);
  return atomic_load(&faults) - before;
}

static void measure(void)
{
  pthread_t t;
  map_limit = 65530;
  pthread_create(&t, NULL, probe, NULL);
  fill();
  (void)touch_all();
  long had = count_own_maps();
  probe_max = 0; probe_n = 0; probing = true;
  usleep(20000);
  uint64_t t0 = now_ns();
  CHECK(xh_kva_flush(false));
  const uint64_t whole = now_ns() - t0;
  usleep(2000);
  probing = false;
  fprintf(stderr, "old, the whole range: %ld mappings -> %ld in %.1f ms; another thread waited up to %.1f ms in mmap (%llu tries)\n",
          had, count_own_maps(), whole / 1e6, probe_max / 1e6, (unsigned long long)probe_n);
  const uint64_t old_faults = touch_all();
  xh_kva_flush(false);
  fill();
  (void)touch_all();
  had = count_own_maps();
  const long act = map_limit - map_limit / 4, want = had - (act - map_limit / 8);
  probe_max = 0; probe_n = 0; kva_give_ns = 0; kva_slices = 0; probing = true;
  usleep(20000);
  t0 = now_ns();
  const long freed = kva_trim(want);
  const uint64_t round = now_ns() - t0;
  probing = false;
  usleep(2000);
  const long left = count_own_maps();
  fprintf(stderr, "new, slices: %ld mappings -> %ld (%ld asked, %ld planned) in %llu slices, %.1f ms with the pauses; the longest slice "
          "%.2f ms; another thread's mmap waited up to %.2f ms (%llu tries)\n", had, left, want, freed, (unsigned long long)kva_slices,
          round / 1e6, kva_give_ns / 1e6, probe_max / 1e6, (unsigned long long)probe_n);
  const uint64_t new_faults = touch_all();
  CHECK(left <= act - map_limit / 8 + 512);
  CHECK(new_faults * 4 < old_faults);
  CHECK(kva_give_ns * 4 < whole);
  stop = true;
  pthread_join(t, NULL);
}

int main(int argc, char **argv)
{
  CHECK(xh_mem_create(64ull << 20) == 0);
  CHECK(xh_mem_map(0) == 0);
  CHECK(xh_mem_kva() == 0);
  frames = (64ull << 20) / 4096;
  struct sigaction sa = { .sa_sigaction = segv, .sa_flags = SA_SIGINFO };
  sigfillset(&sa.sa_mask);
  sigaction(SIGSEGV, &sa, NULL);
  sigaction(SIGBUS, &sa, NULL);
  if (argc > 1 && !strcmp(argv[1], "measure")) {
    long limit = 0;
    FILE *f = fopen("/proc/sys/vm/max_map_count", "r");
    if (f) { if (fscanf(f, "%ld", &limit) != 1) limit = 0; fclose(f); }
    if (limit < 70000) fprintf(stderr, "test_kva_slice: measure skipped (vm.max_map_count %ld)\n", limit);
    else measure();
  } else orders(), stress(argc > 1 ? (unsigned)atoi(argv[1]) : 10);
  fprintf(stderr, "test_kva_slice: %d checks, %d failed\n", checks, fails);
  return fails != 0;
}
