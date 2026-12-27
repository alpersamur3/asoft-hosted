// SPDX-License-Identifier: MIT
// Guest RAM: one memfd. xnuhost maps all of it once (the kernel's window, at the address the
// kernel runs at); each iOS task maps the pages XNU's pmap gives it, at the addresses iOS expects,
// from the same memfd. Shared memory between tasks is therefore two mappings of one offset.
#define _GNU_SOURCE
#include "xnuhost.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

xh_mem g_mem = { .fd = -1 };
#define KVA_PAGE 4096ull
static _Atomic uint64_t *kva_entry;            // the kernel's mappings, a page each (below: "the kernel's range as a TLB")
static void kva_ballast_make(void);
#define KVA_CHUNK       512ull                 // pages (2 MiB): what kva_used says of, and what the density is judged by
static _Atomic uint8_t *kva_used;              // per chunk: the kernel has mapped something there; NULL: no slices

// Where the window goes in xnuhost's address space. Below every address a 39-bit kernel hands out
// by itself (libraries and stacks sit near the top), above the iOS shared region's addresses so a
// kernel pointer never looks like a user one.
#define RAM_HINT 0x2000000000ull     // 128 GiB
#define IO_HINT  0x1f00000000ull

int xh_mem_create(uint64_t size)
{
  // Inherited by the task factory through fork, which keeps every descriptor (nothing of xnuhost execs the factory); CLOEXEC, so that
  // a program xnuhost starts (the audio helper, the camera helper, `sh` for the tap) never holds the guest's RAM: the RAM would stay
  // pinned until such a helper exits after xnuhost died. Sealable, and sealed against shrinking once it has its size: udmabuf,
  // which turns the guest's pages into the dma-bufs the GPU imports (gpu3d.c), takes no other memfd.
  int fd = (int)syscall(SYS_memfd_create, "xnuhost-ram", 3u /* MFD_CLOEXEC | MFD_ALLOW_SEALING */);
  if (fd < 0) { LOGE("memfd_create: %s", strerror(errno)); return -1; }
  if (ftruncate(fd, (off_t)size)) { LOGE("RAM of %llu MiB: %s", (unsigned long long)(size >> 20), strerror(errno)); close(fd); return -1; }
  if (fcntl(fd, 1033 /* F_ADD_SEALS */, 2 /* F_SEAL_SHRINK */)) LOGE("RAM: no shrink seal (%s): the GPU cannot import guest pages", strerror(errno));
  g_mem.fd = fd;
  g_mem.size = size;
  g_mem.ram_size = size;
  return 0;
}

// The window's physical address IS its address in xnuhost: one number names a byte of RAM for
// the kernel's pointers, its "physical" addresses (page tables it may still write, DMA addresses in
// virtqueues, boot_args.physBase) and the offsets tasks map (address - base). Code that runs before
// the kernel's MMU switch and computes physical addresses therefore still touches the right bytes.
int xh_mem_map(uint64_t low21)
{
  uint64_t want = RAM_HINT + (low21 & 0x1fffff);
  void *p = MAP_FAILED;
  for (int attempt = 0; attempt < 16 && p == MAP_FAILED; attempt++, want += 0x400000000ull) {
    p = mmap((void *)(uintptr_t)want, g_mem.size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_SHARED | MAP_FIXED_NOREPLACE, g_mem.fd, 0);
    if (p != MAP_FAILED && (uint64_t)(uintptr_t)p != want) { munmap(p, g_mem.size); p = MAP_FAILED; }
  }
  if (p == MAP_FAILED) { LOGE("cannot map %llu MiB of RAM executable: %s", (unsigned long long)(g_mem.size >> 20), strerror(errno)); return -1; }
  g_mem.host = p;
  g_mem.phys = (uint64_t)(uintptr_t)p;
  madvise(p, g_mem.size, MADV_DONTDUMP);
  return 0;
}

// The board's device windows: reserved, inaccessible pages. At their physical addresses when those
// are free in this process (so a device's physical address is also its pointer), else elsewhere;
// the io_map host call and xh_info.io_virt say where.
int xh_mem_io(uint64_t phys, uint64_t size)
{
  void *p = mmap((void *)(uintptr_t)phys, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
  if (p != MAP_FAILED && (uint64_t)(uintptr_t)p != phys) { munmap(p, size); p = MAP_FAILED; }
  if (p == MAP_FAILED) p = mmap((void *)(uintptr_t)IO_HINT, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (p == MAP_FAILED) { LOGE("cannot reserve the I/O aperture: %s", strerror(errno)); return -1; }
  g_mem.io_host = p;
  g_mem.io_phys = phys;
  g_mem.io_size = size;
  return 0;
}

// The kernel's own address space outside the window (hostcall.h, kernel_map): reserved, no access.
int xh_mem_kva(void)
{
  const uint64_t top = 0x3c00000000ull;
  uint64_t base = ((uint64_t)(uintptr_t)g_mem.host + g_mem.size + 0x3fffffffull) & ~0x3fffffffull;
  if (base >= top) { LOGE("no room for the kernel's address space below 0x%llx", (unsigned long long)top); return -1; }
  void *p = mmap((void *)(uintptr_t)base, top - base, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
  if (p == MAP_FAILED || (uint64_t)(uintptr_t)p != base) {
    if (p != MAP_FAILED) munmap(p, top - base);
    LOGE("cannot reserve the kernel's address space at 0x%llx: %s", (unsigned long long)base, strerror(errno));
    return -1;
  }
  g_mem.kva = base;
  g_mem.kva_size = top - base;
  // One entry a page of the range (kva_entry below): address space only, Linux gives a page of it where the kernel maps.
  void *e = mmap(NULL, (top - base) / KVA_PAGE * sizeof *kva_entry, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (e == MAP_FAILED) LOGE("memory: no table for the kernel's mappings (%s): they are kept as they come and may run out", strerror(errno));
  else { kva_entry = e; madvise(e, (top - base) / KVA_PAGE * sizeof *kva_entry, MADV_DONTDUMP); }
  void *u = mmap(NULL, (top - base) / KVA_PAGE / KVA_CHUNK + 1, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (u != MAP_FAILED) kva_used = u;
  kva_ballast_make();
  return 0;
}

// ---- the kernel's range as a TLB with a size (2026-12-10) ----------------------------------------------------------
// The kernel's own mappings are single pages of the RAM memfd at offsets that do not follow one another: one Linux
// mapping (VMA) each. Linux allows a process vm.max_map_count of them, 65530 unless root raised it, and an app cannot
// raise it. Without root xnuhost reached the limit 1.5-10 minutes into a first start: 58,473 mappings after 3 minutes
// (Galaxy S25 Ultra with the limit put back to 65530), then mmap and clone failed with ENOMEM and the kernel panicked
// ("hosted: no task process or thread for thread"; reports A#652-#659 of 0.1.8).
//
// So xnuhost remembers what the kernel mapped (kva_entry: valid, access, RAM page) and treats its own mappings of that
// range as a cache of it, as the kernel already treats them as a cache of its page tables: a flush gives the whole range
// back to the reservation (one mmap), and a fault on a page the table knows maps it again, in the signal handler, with
// no call into the kernel. The kernel never sees a flush: the page that was there is there again when it touches it.
//
// An entry carries the flush generation it was mapped in; one of an older generation is not mapped now. A flush first
// unmaps and then raises the generation, and a mapper reads the generation before it maps: an entry of the current
// generation is therefore mapped once the flush is over (the other way round, mapped with an old stamp, only costs a
// second mmap). While a flush runs that does not hold: its mmap is done and the generation is still the old one. So a
// fault does not go by the stamp but by the access: one the entry allows (a read of a readable page, a write to a
// writable one) can only have failed because the page is not there, whatever the stamp says (a flush between its two
// steps, or another thread's mmap of the same page, which takes the old mapping away for a moment), and is answered by
// mapping the page; one the entry does not allow is the kernel's. Neither the fault status nor si_code tells the two
// apart: a write to a read-only page Linux has not populated yet is a translation fault, and the reservation is a
// mapping too. The first build went by the stamp and died of the flush: "fault inside a host call" at a memcpy from a
// kernel address in xh_thread_run, 5 minutes into a start in the app; the second went by the fault status and mapped
// one read-only page 28 million times a minute, the kernel's write to it never reaching the kernel.
//
// Two places cannot take a fault: the signal handler that writes a kernel frame onto the interrupted kernel stack runs
// with every signal blocked, and a system call given a kernel buffer returns EFAULT instead. The first pins the range
// (xh_kva_pin: a flush waits for the pins of the other vCPUs on what it gives back, a pin waits for a flush of its range),
// the second maps the buffer first and tries again when a flush came between (xh_kva_generation).
//
// Slices (2026-12-23). One mmap over the whole range takes the process's mmap lock for writing while Linux removes every
// mapping: 230-310 ms for 55,000 on a Galaxy S25, and every page fault and mmap of every thread waits for it (visionOS:
// all vCPUs' timers that late four times in 15 minutes, the sound stalled), then 100,000-278,000 faults to map again what
// was in use. So without root the main loop starts earlier (3/4 of the limit) and gives back only as much as brings the
// count to 5/8, a slice of the range at a time: one mmap over at most KVA_SLICE_MAPS host mappings, with a pause after it.
// The slices go round the range (what went longest ago goes next), and the first round leaves alone the chunks whose pages
// lie in long runs (few mappings, many faults to bring back). The whole flush stays for the limit itself.
//
// A slice moves no generation. After its mmap it stamps every valid entry under it "generation 0" (never a current one)
// with its own serial number. A refill is not held up: one that read the entry before the slice's mmap and stamps it after
// finds the value changed (the serial: a second slice over a page already given back changes it too) and maps again; one
// that stamps before is overwritten. So once a slice is over an entry of the current generation is mapped, as after a
// whole flush. While it runs that does not hold, so whoever trusts the stamp (pin, touch) waits for a slice of its range.
#define KE_VALID     1ull
#define KE_PROT(e)   ((int)((e) >> 1) & 7)
#define KE_GEN(e)    ((uint32_t)((e) >> 4) & 0xffffu)
#define KE_PAGE(e)   ((e) >> 20 & 0xfffffffull)
#define KE_STAMP(e, gen)    (((e) & ~(0xffffull << 4)) | (uint64_t)((gen) & 0xffffu) << 4)             // mapped in gen
#define KE_SLICED(e, serial) (((e) & 0x0000fffffff0000full) | (uint64_t)((serial) & 0xffffu) << 48)   // given back by a slice
#define KE_MAKE(prot, gen, page) (KE_VALID | (uint64_t)((prot) & 7) << 1 | (uint64_t)((gen) & 0xffffu) << 4 | (uint64_t)(page) << 20)
// kva_entry (declared at the top): per page of [kva, kva + kva_size); NULL: no table, nothing is ever flushed.
static _Atomic uint32_t kva_gen = 1;           // the flush generation (16 bits used, never 0)
static _Atomic uint32_t kva_flushing;
static _Atomic uint32_t kva_pins[XH_MAX_CPUS];
static _Atomic int64_t  kva_present;           // pages mapped since the last flush, about: only to decide when to count
static _Atomic uint64_t kva_flushes, kva_refills, kva_refill_races, kva_flushes_full, kva_flushes_failed;
static _Atomic uint64_t kva_churn;             // pages mapped or unmapped since the last flush: each can cost two mappings (xh_kva_tick)
static long map_limit = 65530;                 // vm.max_map_count as far as known (xh_mem_map_limit)

static inline void kva_relax(void) { __asm__ volatile("yield"); }

#define KVA_SLICE_MAPS  256                    // host mappings one slice removes, about: 1-2 ms of the mmap lock on a phone
#define KVA_SLICE_SPAN  (64 * KVA_CHUNK)       // pages: the longest slice, for the entries it has to stamp
#define KVA_SLICE_PAUSE 300000                 // ns between two slices: who waited for the lock gets its turn
#define KVA_DENSE       4                      // pages a mapping: above this a chunk is left for the second round
#define KVA_ROOTED      1048576                // the limit root gets (xh_mem_map_limit): no slices there
static _Atomic uint64_t kva_busy_lo, kva_busy_hi;      // the addresses being given back now (hi 0: none)
static _Atomic uint64_t kva_pin_lo[XH_MAX_CPUS], kva_pin_hi[XH_MAX_CPUS];
static _Atomic uint32_t kva_moves;             // every flush and every slice (xh_kva_generation)
static _Atomic uint64_t kva_slices, kva_give_ns, kva_wait_ns;  // since the last log line: slices, longest give-back and vCPU wait

static uint64_t kva_now(void)
{
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
static void kva_longest(_Atomic uint64_t *max, uint64_t ns)
{
  uint64_t was = atomic_load(max);
  while (ns > was && !atomic_compare_exchange_weak(max, &was, ns)) {}
}
// A thread's mmap of the kernel's range: how long it took counts as a wait when a flush was running or came meanwhile.
typedef struct { uint64_t at; uint32_t moves; bool busy; } kva_clock;
static kva_clock kva_wait_start(void) { return (kva_clock){ kva_now(), atomic_load(&kva_moves), atomic_load(&kva_flushing) != 0 }; }
static void kva_wait_end(kva_clock c)
{
  if (c.busy || atomic_load(&kva_flushing) || atomic_load(&kva_moves) != c.moves) kva_longest(&kva_wait_ns, kva_now() - c.at);
}

// Every mmap of the kernel's map and unmap, since the start: how many, the longest, those over 5, 20 and 50 ms, and for those
// over 5 ms what ran when it began or began during it (xh_busy; more than one kind may). Relaxed: a diagnosis.
static _Atomic uint64_t kva_mmaps, kva_mmap_longest, kva_mmap_over[3], kva_mmap_with[XH_BUSY_KINDS], kva_mmap_alone;
typedef struct { uint64_t busy[XH_BUSY_KINDS]; } kva_seen;
static inline kva_seen kva_see(void)
{
  kva_seen s;
  for (int k = 0; k < XH_BUSY_KINDS; k++) s.busy[k] = __atomic_load_n(&xh_busy[k], __ATOMIC_RELAXED);
  return s;
}
static void kva_mmap_done(uint64_t from, kva_seen before)
{
  const uint64_t ns = kva_now() - from;       // the vDSO's clock
  atomic_fetch_add_explicit(&kva_mmaps, 1, memory_order_relaxed);
  uint64_t was = atomic_load_explicit(&kva_mmap_longest, memory_order_relaxed);
  while (ns > was && !atomic_compare_exchange_weak_explicit(&kva_mmap_longest, &was, ns, memory_order_relaxed, memory_order_relaxed)) {}
  if (ns <= 5000000) return;
  atomic_fetch_add_explicit(&kva_mmap_over[0], 1, memory_order_relaxed);
  if (ns > 20000000) atomic_fetch_add_explicit(&kva_mmap_over[1], 1, memory_order_relaxed);
  if (ns > 50000000) atomic_fetch_add_explicit(&kva_mmap_over[2], 1, memory_order_relaxed);
  bool any = false;
  for (int k = 0; k < XH_BUSY_KINDS; k++) {
    const uint64_t now = __atomic_load_n(&xh_busy[k], __ATOMIC_RELAXED);
    if (!(uint32_t)before.busy[k] && now >> 32 == before.busy[k] >> 32) continue;
    atomic_fetch_add_explicit(&kva_mmap_with[k], 1, memory_order_relaxed);
    any = true;
  }
  if (!any) atomic_fetch_add_explicit(&kva_mmap_alone, 1, memory_order_relaxed);
}

void xh_kva_slow_log(bool last)
{
  static uint64_t told;                        // the main loop only
  const uint64_t all = atomic_load(&kva_mmaps), slow = atomic_load(&kva_mmap_over[0]);
  if (last ? !all : slow == told) return;
  told = slow;
  LOGI("memory: the kernel's mmaps since the start: %llu, the longest %llu us; over 5 ms %llu (over 20 ms %llu, over 50 ms %llu); "
       "of those over 5 ms, at the time: a count of the maps %llu, a mincore pass %llu, a give-back %llu, none of these %llu",
       (unsigned long long)all, (unsigned long long)(atomic_load(&kva_mmap_longest) / 1000), (unsigned long long)slow,
       (unsigned long long)atomic_load(&kva_mmap_over[1]), (unsigned long long)atomic_load(&kva_mmap_over[2]),
       (unsigned long long)atomic_load(&kva_mmap_with[XH_BUSY_MAPS]), (unsigned long long)atomic_load(&kva_mmap_with[XH_BUSY_MINCORE]),
       (unsigned long long)atomic_load(&kva_mmap_with[XH_BUSY_GIVE]), (unsigned long long)atomic_load(&kva_mmap_alone));
}

// Is any of [addr, end) being given back? The two loads need not be a pair: whoever reads an old one stored its pin (or
// read the generation) before the flusher stored the new ones, and the flusher sees that.
static inline bool kva_busy(uint64_t addr, uint64_t end)
{
  const uint64_t lo = atomic_load(&kva_busy_lo), hi = atomic_load(&kva_busy_hi);
  return addr < hi && lo < end;
}
static void kva_wait_free(uint64_t addr, uint64_t end)
{
  if (!kva_busy(addr, end)) return;
  const uint64_t t0 = kva_now();
  for (unsigned spins = 0; kva_busy(addr, end); spins++)
    if (spins < 256) kva_relax();
    else sched_yield();
  kva_longest(&kva_wait_ns, kva_now() - t0);
}

static inline int kva_host_prot(int p) { return (p & XH_PROT_READ ? PROT_READ : 0) | (p & XH_PROT_WRITE ? PROT_WRITE : 0) | (p & XH_PROT_EXEC ? PROT_EXEC : 0); }

uint32_t xh_kva_generation(void) { return atomic_load(&kva_moves); }

// The kernel has the page of `addr` mapped and a flush has taken the host's mapping since: a read of it faults until refilled.
bool xh_kva_flushed(uint64_t addr)
{
  if (!kva_entry || addr < g_mem.kva || addr - g_mem.kva >= g_mem.kva_size) return false;
  const uint64_t e = atomic_load(&kva_entry[(addr - g_mem.kva) / KVA_PAGE]);
  return (e & KE_VALID) && KE_GEN(e) != (atomic_load(&kva_gen) & 0xffffu);
}

// For the line of a stack page the signal handler could not write: the entry the table holds for the page of `addr` (0: none or outside
// the range), the current generation, whether a flush is running, and how many vCPUs hold a pin. Reads only; any context.
void xh_kva_describe(uint64_t addr, uint64_t out[4])
{
  out[0] = out[1] = out[2] = out[3] = 0;
  if (!kva_entry || addr < g_mem.kva || addr - g_mem.kva >= g_mem.kva_size) return;
  out[0] = atomic_load(&kva_entry[(addr - g_mem.kva) / KVA_PAGE]);
  out[1] = atomic_load(&kva_gen);
  out[2] = atomic_load(&kva_flushing);
  for (unsigned c = 0; c < XH_MAX_CPUS; c++) out[3] += atomic_load(&kva_pins[c]) != 0;
}

// The vCPU this thread has pinned (+1): a fault inside the signal handler's pinned write may flush from this thread itself.
static __thread unsigned kva_own_pin;

// Linux lets an mmap() through at the limit, which leaves the process one mapping OVER it, and from then on refuses every
// mmap(), a MAP_FIXED one that would free thousands included: the flush failed without a sign, the kernel's next maps and
// every refill failed, and the kernel died of a data abort after tens of thousands of such "flushes" (2026-12-22, S25 with
// the limit at 65530; tests/test_kva_limit.c). Unmapping whole mappings is always allowed, so xnuhost holds a few of its
// own to give up: with them gone the process is under the limit again and the flush goes through.
#define KVA_BALLAST 64                         // pages of another protection in a reservation of their own: two mappings each
static unsigned kva_counts;                    // the counts so far (the main loop only)
static void *kva_ballast;                      // under kva_flushing (and made before any other thread runs)
static size_t kva_ballast_bytes;               // in pages of the host's size: a 16 KiB host refuses to protect 4 KiB

static void kva_ballast_make(void)
{
  const size_t page = (size_t)sysconf(_SC_PAGESIZE);
  kva_ballast_bytes = 2 * KVA_BALLAST * page;
  char *p = mmap(NULL, kva_ballast_bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (p == MAP_FAILED) return;
  for (unsigned i = 0; i < KVA_BALLAST; i++)
    if (mprotect(p + (2 * i + 1) * page, page, PROT_READ)) { munmap(p, kva_ballast_bytes); return; }   // no room for spares: held, they would keep the process over the limit
  kva_ballast = p;
}

static bool kva_give_back(void)
{
  for (int attempt = 0; attempt < 64; attempt++) {
    if (mmap((void *)(uintptr_t)g_mem.kva, g_mem.kva_size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) != MAP_FAILED) {
      if (!kva_ballast) kva_ballast_make();
      return true;
    }
    if (errno != ENOMEM) break;
    if (kva_ballast) { munmap(kva_ballast, kva_ballast_bytes); kva_ballast = NULL; }
    else sched_yield();                        // another thread took the room
  }
  // Nothing left to give up and still no room: a failure here would be for good (no later flush has anything to give up
  // either). Unmapping the whole range needs no mapping more; the reservation is made again at once. The range is far
  // from where Linux places a mapping by itself, so nothing else lands in it in between.
  if (errno != ENOMEM || munmap((void *)(uintptr_t)g_mem.kva, g_mem.kva_size)) return false;
  for (int attempt = 0; attempt < 64; attempt++, sched_yield())
    if (mmap((void *)(uintptr_t)g_mem.kva, g_mem.kva_size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) != MAP_FAILED) {
      kva_ballast_make();
      return true;
    }
  return false;
}

// One flusher at a time, over [lo, hi): said first, then the pins of the other vCPUs on it are waited for.
static void kva_lock(uint64_t lo, uint64_t hi)
{
  uint32_t idle = 0;
  while (!atomic_compare_exchange_weak(&kva_flushing, &idle, 1)) { idle = 0; kva_relax(); }
  atomic_store(&kva_busy_lo, lo);
  atomic_store(&kva_busy_hi, hi);
  atomic_fetch_add(&kva_moves, 1);
  for (unsigned c = 0; c < XH_MAX_CPUS; c++)
    while (c + 1 != kva_own_pin && atomic_load(&kva_pins[c]) && atomic_load(&kva_pin_lo[c]) < hi && lo < atomic_load(&kva_pin_hi[c])) kva_relax();
}

static void kva_unlock(void)
{
  atomic_store(&kva_busy_hi, 0);
  atomic_store(&kva_flushing, 0);
}

// Gives every mapping of the kernel's range back. Any thread, any context (system calls and atomics only); `full`: the
// limit was met (an mmap failed), not approached. False: the host refused, and the mappings are what they were.
bool xh_kva_flush(bool full)
{
  if (!kva_entry) return false;
  const uint64_t t0 = kva_now();
  kva_lock(g_mem.kva, g_mem.kva + g_mem.kva_size);
  const uint64_t t1 = kva_now();
  xh_busy_begin(XH_BUSY_GIVE);
  const bool given = kva_give_back();
  xh_busy_end(XH_BUSY_GIVE);
  if (given) {
    uint32_t gen = atomic_load(&kva_gen) + 1;
    if (!(gen & 0xffffu)) gen++;
    atomic_store(&kva_gen, gen);
    atomic_store(&kva_present, 0);
    atomic_store(&kva_churn, 0);
    atomic_fetch_add(&kva_flushes, 1);
    if (full) atomic_fetch_add(&kva_flushes_full, 1);
  } else atomic_fetch_add(&kva_flushes_failed, 1);
  kva_unlock();
  const uint64_t t2 = kva_now();
  kva_longest(&kva_give_ns, t2 - t1);
  if (full) kva_longest(&kva_wait_ns, t2 - t0);
  return given;
}

// Gives back the pages [first, end) of the range (table indexes, on host page boundaries, all in chunks in use).
static bool kva_give_slice(uint64_t first, uint64_t end)
{
  static uint32_t serial;                      // under kva_flushing
  const uint64_t lo = g_mem.kva + first * KVA_PAGE, size = (end - first) * KVA_PAGE;
  kva_lock(lo, lo + size);
  const uint64_t t0 = kva_now();
  xh_busy_begin(XH_BUSY_GIVE);
  const bool given = mmap((void *)(uintptr_t)lo, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) != MAP_FAILED;
  xh_busy_end(XH_BUSY_GIVE);
  kva_longest(&kva_give_ns, kva_now() - t0);
  // Stamped even when the host refused: an mmap that fails may have unmapped already, and an entry that wrongly says
  // "not mapped" only costs a refill.
  if (!(++serial & 0xffffu)) serial++;
  const uint32_t gen = atomic_load(&kva_gen) & 0xffffu;
  int64_t gone = 0;
  for (uint64_t i = first; i < end; i++) {
    uint64_t e = atomic_load(&kva_entry[i]);
    while (e & KE_VALID)                       // the kernel's map or unmap in between: what it wrote is stamped, or stays 0
      if (atomic_compare_exchange_weak(&kva_entry[i], &e, KE_SLICED(e, serial))) { gone += KE_GEN(e) == gen; break; }
  }
  if (gone) atomic_fetch_sub(&kva_present, gone);
  atomic_fetch_add(given ? &kva_slices : &kva_flushes_failed, 1);
  kva_unlock();
  return given;
}

// Whether the pages [i, end) of one chunk are worth giving back in this round: something is mapped there, and in the
// first round in pieces.
static bool kva_worth(uint64_t i, uint64_t end, uint32_t gen, bool any)
{
  uint64_t pages = 0, maps = 0, next = 0;
  for (; i < end; i++) {
    const uint64_t e = atomic_load_explicit(&kva_entry[i], memory_order_relaxed);
    if (!(e & KE_VALID) || KE_GEN(e) != gen) { next = 0; continue; }
    pages++;
    maps += !next || KE_PAGE(e) != KE_PAGE(next) + 1 || KE_PROT(e) != KE_PROT(next);
    next = e;
  }
  return pages && (any || pages <= KVA_DENSE * maps);
}

// The next slice from *hand on, at most *left pages further: [*first, *end) with about KVA_SLICE_MAPS host mappings (the
// kernel's and the gaps between them, which merge into one). Their number; 0: nothing more in this round.
static long kva_plan(uint64_t *hand, uint64_t *left, bool any, uint64_t *first, uint64_t *end)
{
  const uint64_t pages = g_mem.kva_size / KVA_PAGE, unit = (uint64_t)sysconf(_SC_PAGESIZE) / KVA_PAGE;
  const uint32_t gen = atomic_load(&kva_gen) & 0xffffu;
  uint64_t start = 0, last = 0, next = 0;
  long maps = 0;
  while (*left) {
    if (*hand >= pages) *hand = 0;
    const uint64_t at = *hand, chunk = at / KVA_CHUNK;
    const uint64_t stop = (chunk + 1) * KVA_CHUNK < pages ? (chunk + 1) * KVA_CHUNK : pages;
    const bool take = atomic_load(&kva_used[chunk]) && kva_worth(at, stop, gen, any);
    if (!take && maps) break;                  // a slice never crosses a chunk it does not take
    uint64_t i = take ? at : stop;
    for (; i < stop; i++) {
      const uint64_t e = atomic_load_explicit(&kva_entry[i], memory_order_relaxed);
      const bool here = (e & KE_VALID) && KE_GEN(e) == gen;
      if (here) {
        if (!maps) { start = i - i % unit; maps = 1; }
        else maps += !next || KE_PAGE(e) != KE_PAGE(next) + 1 || KE_PROT(e) != KE_PROT(next);
        last = i;
        next = e;
      } else {
        maps += next != 0;
        next = 0;
      }
      if (maps >= KVA_SLICE_MAPS && !((i + 1) % unit)) { i++; break; }
    }
    *left -= i - at < *left ? i - at : *left;
    *hand = i;
    if (maps && (maps >= KVA_SLICE_MAPS || i >= pages || i - start >= KVA_SLICE_SPAN)) break;
  }
  if (!maps) return 0;
  *first = start;
  *end = last + unit - last % unit;
  return maps;
}

// Gives back about `want` host mappings of the range in slices. Returns about how many it did. Not in a signal handler.
static long kva_trim(long want)
{
  static atomic_flag trimming = ATOMIC_FLAG_INIT;      // the hand is one (the test hook's thread beside the main loop)
  static uint64_t hand;
  if (!kva_used || atomic_flag_test_and_set(&trimming)) return 0;
  long freed = 0;
  bool refused = false;
  for (int any = 0; any < 2 && !refused; any++) {
    uint64_t left = g_mem.kva_size / KVA_PAGE, first, end;
    while (freed < want && !refused) {
      const long maps = kva_plan(&hand, &left, any, &first, &end);
      if (!maps) break;
      if (!kva_give_slice(first, end)) refused = true;
      else freed += maps;
      nanosleep(&(struct timespec){ 0, KVA_SLICE_PAUSE }, NULL);
    }
  }
  if (freed) atomic_fetch_add(&kva_flushes, 1);
  atomic_flag_clear(&trimming);
  return freed;
}

// Maps the page of `addr` again if the kernel has it mapped and a flush took it. 1: mapped (run the access again),
// 0: not a page a flush took (no entry, or mapped as the entry says: the fault is the kernel's), -1: mmap failed.
static int kva_refill_page(uint64_t addr, int access)
{
  if (!kva_entry || addr < g_mem.kva || addr - g_mem.kva >= g_mem.kva_size) return 0;
  _Atomic uint64_t *slot = &kva_entry[(addr - g_mem.kva) / KVA_PAGE];
  void *page = (void *)(uintptr_t)(addr & ~(KVA_PAGE - 1));
  for (int tries = 0; tries < 8; tries++) {
    const uint32_t gen = atomic_load(&kva_gen) & 0xffffu;
    uint64_t e = atomic_load(slot);
    if (!(e & KE_VALID) || !KE_PROT(e)) return 0;
    if (access ? (KE_PROT(e) & access) != access : KE_GEN(e) == gen) return 0;
    const kva_clock wait = kva_wait_start();
    void *at = mmap(page, KVA_PAGE, kva_host_prot(KE_PROT(e)), MAP_SHARED | MAP_FIXED, g_mem.fd, (off_t)(KE_PAGE(e) * KVA_PAGE));
    kva_wait_end(wait);
    if (at == MAP_FAILED) return -1;
    const bool counted = KE_GEN(e) == gen;
    const uint64_t was = e;
    if (atomic_compare_exchange_strong(slot, &e, KE_STAMP(e, gen))) {
      if (!counted) atomic_fetch_add(&kva_present, 1);
      atomic_fetch_add(&kva_churn, 1);
      atomic_fetch_add(&kva_refills, 1);
      return 1;
    }
    // The kernel unmapped or mapped the page meanwhile, or a slice took it (e is the entry now). Unmapped: its own unmap
    // may have come before our mmap, so ours goes. Mapped anew or sliced: once more, with what it says now.
    if (!(e & KE_VALID) || KE_PAGE(e) != KE_PAGE(was) || KE_PROT(e) != KE_PROT(was)) atomic_fetch_add(&kva_refill_races, 1);
    if (!(e & KE_VALID)) {
      mmap(page, KVA_PAGE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
      return 1;
    }
  }
  return 1;
}

// From the fault handler, before anything else looks at a SIGSEGV: true when the access can simply run again.
bool xh_kva_fault(uint64_t addr, int access)
{
  int r = kva_refill_page(addr, access);
  if (r < 0) {                                  // the limit, met here: everything goes, then the page fits
    xh_kva_flush(true);
    r = kva_refill_page(addr, access);
  }
  return r > 0;
}

// Maps what a flush took of [addr, addr + size). False: an mmap failed (the limit).
static bool kva_ensure(uint64_t addr, uint64_t size)
{
  if (!kva_entry || !size) return true;
  uint64_t end = addr + size - 1;
  if (end < addr || end < g_mem.kva || addr >= g_mem.kva + g_mem.kva_size) return true;
  for (uint64_t at = addr & ~(KVA_PAGE - 1); at <= end; at += KVA_PAGE) {
    if (at < g_mem.kva || at - g_mem.kva >= g_mem.kva_size) continue;
    if (kva_refill_page(at, 0) < 0) return false;
  }
  return true;
}

// A kernel buffer about to be given to a system call: mapped now. The caller reads xh_kva_generation() before and
// tries again when the call failed with EFAULT and the generation moved.
void xh_kva_touch(const void *buffer, uint64_t size)
{
  kva_wait_free((uint64_t)(uintptr_t)buffer, (uint64_t)(uintptr_t)buffer + size);   // under a slice the stamps do not hold
  if (!kva_ensure((uint64_t)(uintptr_t)buffer, size)) { xh_kva_flush(true); (void)kva_ensure((uint64_t)(uintptr_t)buffer, size); }
}

// The signal handler is about to write [addr, addr + size) (a frame on the interrupted kernel stack) and cannot take
// a fault: the range is mapped and stays so until xh_kva_unpin(cpu).
void xh_kva_pin(unsigned cpu, uint64_t addr, uint64_t size)
{
  if (!kva_entry || cpu >= XH_MAX_CPUS) return;
  atomic_store(&kva_pin_lo[cpu], addr);
  atomic_store(&kva_pin_hi[cpu], addr + size);
  for (;;) {
    atomic_store(&kva_pins[cpu], 1);
    if (kva_busy(addr, addr + size)) {
      atomic_store(&kva_pins[cpu], 0);
      kva_wait_free(addr, addr + size);
      continue;
    }
    kva_own_pin = cpu + 1;
    if (kva_ensure(addr, size)) return;
    kva_own_pin = 0;
    atomic_store(&kva_pins[cpu], 0);
    xh_kva_flush(true);
  }
}

void xh_kva_unpin(unsigned cpu) { if (cpu < XH_MAX_CPUS) { kva_own_pin = 0; atomic_store(&kva_pins[cpu], 0); } }

// The kernel holds the mmap lock while it writes one read's lines: a page a read, and a breath after each, so that the mmaps
// that wait get in (back to back they waited milliseconds). 100,000 mappings on the PC: 170 ms (26 ms without the breaths).
#define KVA_COUNT_BUDGET 400000000ull          // ns; past it the rest is read without breathing
static uint64_t kva_count_budget = KVA_COUNT_BUDGET;   // the host tests that count at every step set 0
static long count_own_maps(void)
{
  static char buf[4096];                        // the main loop only
  int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return -1;
  long lines = 0;
  const uint64_t from = xh_mono_ns();      // discard.c's clock: the host tests hold this file's
  xh_busy_begin(XH_BUSY_MAPS);
  for (ssize_t n; (n = read(fd, buf, sizeof buf)) > 0; xh_breathe(from, kva_count_budget))
    for (ssize_t i = 0; i < n; i++) lines += buf[i] == '\n';
  xh_busy_end(XH_BUSY_MAPS);
  close(fd);
  return lines;
}

// From the main loop: flushes before the process comes near the limit, so that nobody else's mmap
// in this process (the allocator, a thread's stack, the GPU driver's buffers) ever meets it. The mappings are counted
// in /proc/self/maps, which is the only exact count there is and costs milliseconds: not before the kernel's maps and
// unmaps since the last count could have used up what was left then (each is two mappings at most; an unmap out of the
// middle of a mapping adds two while the pages mapped go DOWN, so they are what is counted, not the pages mapped), and
// every tenth second whatever they say, for the mappings that are not the kernel's (once a minute while less than half of
// the room is used: with root the limit is 1,048,576 and the list may be hundreds of thousands long). One count of 40,000-50,000 mappings
// took 55-70 ms on a Galaxy S25 (2026-12-22) read without a pause; with the pauses it takes about twice that or more
// (count_own_maps). The main loop comes by ten times a second: so by the clock. What is mapped while it counts is a few
// hundred mappings at a phone's rates, against a reserve of thousands. Pages mapped
// and unmapped in turn say little about how many mappings there are: for them not twice within KVA_COUNT_GAP. Pages mapped
// and still there do: when they alone could have used up what was left (two mappings each), it counts after a second. A
// process that grows past the limit inside that second is answered by xh_kva_flush(true).
// Without root it gives back in slices from 3/4 of the limit down to 5/8 (kva_trim), and the whole range only when that
// leaves less than the reserve (map_limit / 6) free; with root (KVA_ROOTED) only the whole range, at the reserve.
#define KVA_COUNT_GAP   4                      // seconds
#define KVA_COUNT_EVERY 10
#define KVA_COUNT_FAR   60
void xh_kva_tick(void)
{
  static uint64_t counted, allow = 8192, seen_flushes;
  static time_t counted_at;                    // CLOCK_MONOTONIC, seconds; 0: not yet
  static int64_t present_then;                 // the pages mapped at the last count (0 after a flush)
  static long last_count;
  static struct timespec logged;
  static uint64_t told_flushes;
  struct timespec now;
  if (!kva_entry) return;
  clock_gettime(CLOCK_MONOTONIC, &now);
  if (!counted_at) counted_at = now.tv_sec;
  const long reserve = map_limit / 6;           // 10,921 of 65530: what the rest of the process may still map
  const bool sliced = kva_used && map_limit < KVA_ROOTED;
  const long act = sliced ? map_limit - map_limit / 4 : map_limit - reserve;    // 49,148 of 65530
  const uint64_t churn = atomic_load(&kva_churn);
  const uint64_t done = atomic_load(&kva_flushes);
  if (done != seen_flushes) { seen_flushes = done; counted = 0; allow = 8192; present_then = 0; }   // flushed since
  const time_t since = now.tv_sec - counted_at;
  const int64_t grown = atomic_load(&kva_present) - present_then;
  if (since >= (last_count > (map_limit - reserve) / 2 ? KVA_COUNT_EVERY : KVA_COUNT_FAR) || (since >= KVA_COUNT_GAP && churn - counted >= allow) || (since >= 1 && grown >= (int64_t)allow)) {
    const long count = count_own_maps();
    last_count = count;
    counted_at = now.tv_sec;
    kva_counts++;
    counted = churn;
    present_then += grown;
    if (count < 0) allow = 4096;
    else if (count >= act) {
      const long left = count - (sliced ? kva_trim(count - (act - map_limit / 8)) : 0);
      if (left >= map_limit - reserve) { xh_kva_flush(false); counted = 0; allow = 8192; present_then = 0; }
      else {                                    // what was given back in slices
        last_count = left;
        counted = atomic_load(&kva_churn);
        present_then = atomic_load(&kva_present);
        allow = (uint64_t)(act > left ? act - left : 0) / 2 + 256;
        seen_flushes = atomic_load(&kva_flushes);
      }
    } else allow = (uint64_t)(act - count) / 2 + 256;
  }
  if (!logged.tv_sec) logged = now;
  const uint64_t flushes = atomic_load(&kva_flushes);
  if (now.tv_sec - logged.tv_sec >= 60 || (flushes && !told_flushes)) {
    if (flushes != told_flushes || atomic_load(&kva_refills))
      LOGI("memory: the kernel's host mappings were given back %llu times in %lld s (%llu of them at the limit itself); %llu pages mapped "
           "again at a fault (%llu met the kernel changing the page); %lld pages mapped now, %ld mappings in this process at the last "
           "count (%u counts), limit %ld; %llu slices, the longest give-back %llu us, the longest vCPU wait %llu us%s", (unsigned long long)(flushes - told_flushes), (long long)(now.tv_sec - logged.tv_sec),
           (unsigned long long)atomic_exchange(&kva_flushes_full, 0), (unsigned long long)atomic_exchange(&kva_refills, 0),
           (unsigned long long)atomic_exchange(&kva_refill_races, 0), (long long)atomic_load(&kva_present), last_count, kva_counts, map_limit,
           (unsigned long long)atomic_exchange(&kva_slices, 0), (unsigned long long)atomic_exchange(&kva_give_ns, 0) / 1000,
           (unsigned long long)atomic_exchange(&kva_wait_ns, 0) / 1000,
           atomic_load(&kva_flushes_failed) ? " (and the host refused to take them back at least once)" : "");
    xh_kva_slow_log(false);
    told_flushes = flushes;
    logged = now;
  }
}

// The test hook XNUHOST_TEST_KVA_FLUSH=<us> (NULL in production): a thread that gives the kernel's range back that often, from the
// kernel's first mapping on (make kvaflush-arm64).
static void *kva_test_flusher(void *arg)
{
  const useconds_t us = (useconds_t)(uintptr_t)arg;
  for (;;) { usleep(us); xh_kva_flush(false); }
  return NULL;
}

// The test hook XNUHOST_TEST_KVA_SLICE=<us> (NULL in production): a thread that gives everything mapped back in slices that often.
static void *kva_test_slicer(void *arg)
{
  const useconds_t us = (useconds_t)(uintptr_t)arg;
  for (;;) { usleep(us); (void)kva_trim(1L << 30); }
  return NULL;
}

// The test hook XNUHOST_TEST_MAP_FULL=<room> (NULL in production): at the kernel's first mapping the process is filled with
// mappings up to the host's own limit; room < 0 then takes it one over, else <room> mappings are left free. map_limit is
// lowered to what /proc/self/maps counts then, so that the tick flushes as close to the limit as it ever can.
static long count_own_maps(void);
static void kva_test_fill(long room)
{
  const uint64_t pages = 4ull << 20;
  char *filler = mmap(NULL, pages * 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (filler == MAP_FAILED) { LOGE("memory: TEST: no filler: %s", strerror(errno)); return; }
  uint64_t at = 1;
  while (at + 1 < pages && mprotect(filler + at * 4096, 4096, PROT_READ) == 0) at += 2;
  if (room < 0) for (unsigned over = 0; over < 4096 && mmap(NULL, 4096, over & 1 ? PROT_READ : PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) != MAP_FAILED; over++) {}
  else for (long freed = 0; freed < room && at > 2; freed += 2) { at -= 2; munmap(filler + at * 4096, 2 * 4096); }
  map_limit = count_own_maps() + (room > 0 ? room : 0);
  const bool refused = mmap(NULL, 4096, PROT_READ, MAP_SHARED | MAP_ANONYMOUS, -1, 0) == MAP_FAILED;
  LOGI("memory: TEST: filled to the limit (%llu filler mappings, room %ld): a new mmap %s", (unsigned long long)at, room, refused ? "is refused" : "works");
}

static void kva_test_start(void)
{
  static atomic_flag once = ATOMIC_FLAG_INIT;
  if (atomic_flag_test_and_set(&once)) return;
  const char *full = getenv("XNUHOST_TEST_MAP_FULL");
  if (full) kva_test_fill(strtol(full, NULL, 10));
  const char *v = getenv("XNUHOST_TEST_KVA_FLUSH");
  const long us = v ? strtol(v, NULL, 10) : 0;
  pthread_t thread;
  if (us > 0 && !pthread_create(&thread, NULL, kva_test_flusher, (void *)(uintptr_t)us)) LOGI("memory: TEST: the kernel's range is flushed every %ld us", us);
  const char *s = getenv("XNUHOST_TEST_KVA_SLICE");
  const long each = s ? strtol(s, NULL, 10) : 0;
  if (each > 0 && !pthread_create(&thread, NULL, kva_test_slicer, (void *)(uintptr_t)each)) LOGI("memory: TEST: the kernel's range is given back in slices every %ld us", each);
}

int64_t xh_mem_kernel_map(uint64_t va, uint64_t size, uint32_t prot, uint64_t phys)
{
  kva_test_start();
  uint64_t page = (uint64_t)sysconf(_SC_PAGESIZE) - 1;
  if (!size || ((va | size | phys) & page) || va < g_mem.kva || va - g_mem.kva > g_mem.kva_size || size > g_mem.kva_size - (va - g_mem.kva) ||
      !xh_ram(phys, size)) return -EINVAL;
  int p = (prot & XH_PROT_READ ? PROT_READ : 0) | (prot & XH_PROT_WRITE ? PROT_WRITE : 0) | (prot & XH_PROT_EXEC ? PROT_EXEC : 0);
  _Atomic uint64_t *slot = kva_entry ? &kva_entry[(va - g_mem.kva) / KVA_PAGE] : NULL;
  const uint64_t pages = size / KVA_PAGE, first = (phys - g_mem.phys) / KVA_PAGE;
  void *at = MAP_FAILED;
  int error = 0;
  for (int attempt = 0; attempt < 2 && at == MAP_FAILED; attempt++) {
    // The entries before the mmap, with the generation read before both (the rule above kva_entry).
    const uint32_t gen = atomic_load(&kva_gen) & 0xffffu;
    int64_t added = 0;
    // The chunks first: a slice only goes where this says, and stamps what it finds there.
    for (uint64_t c = (va - g_mem.kva) / KVA_PAGE / KVA_CHUNK; slot && kva_used && c <= (va + size - 1 - g_mem.kva) / KVA_PAGE / KVA_CHUNK; c++)
      if (!atomic_load(&kva_used[c])) atomic_store(&kva_used[c], 1);
    for (uint64_t i = 0; slot && i < pages; i++) {
      const uint64_t old = atomic_exchange(&slot[i], KE_MAKE(prot, gen, first + i));
      added += !(old & KE_VALID) || KE_GEN(old) != gen;
    }
    if (added) atomic_fetch_add(&kva_present, added);
    atomic_fetch_add(&kva_churn, pages);
    const kva_seen seen = kva_see();
    const kva_clock wait = kva_wait_start();
    at = mmap((void *)(uintptr_t)va, size, p, MAP_SHARED | MAP_FIXED, g_mem.fd, (off_t)(phys - g_mem.phys));
    error = errno;
    kva_wait_end(wait);
    kva_mmap_done(wait.at, seen);
    if (at == MAP_FAILED && error == ENOMEM && slot && attempt == 0) xh_kva_flush(true);   // the limit: everything goes, then this fits
    else break;
  }
  if (at == MAP_FAILED) {
    for (uint64_t i = 0; slot && i < pages; i++) atomic_store(&slot[i], 0);
    return -error;
  }
  return 0;
}

int64_t xh_mem_kernel_unmap(uint64_t va, uint64_t size)
{
  uint64_t page = (uint64_t)sysconf(_SC_PAGESIZE) - 1;
  if (!size || ((va | size) & page) || va < g_mem.kva || va - g_mem.kva > g_mem.kva_size || size > g_mem.kva_size - (va - g_mem.kva)) return -EINVAL;
  // The entries first: a fault handler that maps one of these pages again from an entry read before this finds the
  // entry changed afterwards and takes its mapping back (kva_refill_page).
  if (kva_entry) {
    const uint32_t gen = atomic_load(&kva_gen) & 0xffffu;
    _Atomic uint64_t *slot = &kva_entry[(va - g_mem.kva) / KVA_PAGE];
    int64_t gone = 0;
    for (uint64_t i = 0; i < size / KVA_PAGE; i++) {
      const uint64_t old = atomic_exchange(&slot[i], 0);
      gone += (old & KE_VALID) && KE_GEN(old) == gen;
    }
    if (gone) atomic_fetch_sub(&kva_present, gone);
    atomic_fetch_add(&kva_churn, size / KVA_PAGE);
  }
  const kva_seen seen = kva_see();
  const kva_clock wait = kva_wait_start();
  void *at = mmap((void *)(uintptr_t)va, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
  const int error = errno;
  kva_wait_end(wait);
  kva_mmap_done(wait.at, seen);
  errno = error;
  if (at == MAP_FAILED && errno == ENOMEM && kva_entry) return xh_kva_flush(true) ? 0 : -ENOMEM;   // cutting a mapping in two needed one more: all of them go
  return at == MAP_FAILED ? -errno : 0;
}

// The kernel's heap and every task's map are page-granular mappings of one memfd: far more areas
// than Linux's default limit of 65530 per process. Root may raise it; without root (an app cannot even read it)
// the mappings are kept under it: xh_kva_tick for this process, the stub's flush at ENOMEM for a task.
void xh_mem_map_limit(void)
{
  const long want = 1048576;
  long have = 0;
  FILE *f = fopen("/proc/sys/vm/max_map_count", "r");
  if (f) { if (fscanf(f, "%ld", &have) != 1) have = 0; fclose(f); }
  if (have < want && (f = fopen("/proc/sys/vm/max_map_count", "w"))) {
    fprintf(f, "%ld\n", want);
    if (fclose(f) == 0) { map_limit = want; LOGI("memory: vm.max_map_count raised from %ld to %ld", have, want); return; }
  }
  if (have >= 4096) map_limit = have;            // else not readable: Linux's default
  if (have < want) LOGI("memory: vm.max_map_count is %s and could not be raised to %ld (not root): xnuhost keeps its mappings under %ld "
                        "(a task under its own limit) by giving them back and mapping again what is touched", have ? "low" : "not readable",
                        want, map_limit);
  else LOGI("memory: vm.max_map_count is %ld", have);
}

void *xh_ram(uint64_t pa, uint64_t len)
{
  if (!g_mem.host || pa < g_mem.phys || pa - g_mem.phys > g_mem.size || len > g_mem.size - (pa - g_mem.phys)) return NULL;
  return g_mem.host + (pa - g_mem.phys);
}
