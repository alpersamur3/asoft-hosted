// SPDX-License-Identifier: MIT
// Guest RAM: one memfd. xnuhost maps all of it once (the kernel's window, at the address the
// kernel runs at); each iOS task maps the pages XNU's pmap gives it, at the addresses iOS expects,
// from the same memfd. Shared memory between tasks is therefore two mappings of one offset.
#define _GNU_SOURCE
#include "xnuhost.h"
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

xh_mem g_mem = { .fd = -1 };
#define KVA_PAGE 4096ull
static _Atomic uint64_t *kva_entry;            // the kernel's mappings, a page each (below: "the kernel's range as a TLB")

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
// (xh_kva_pin: a flush waits for the pins of the other vCPUs, a pin waits for a flush), the second maps the buffer
// first and tries again when a flush came between (xh_kva_generation).
#define KE_VALID     1ull
#define KE_PROT(e)   ((int)((e) >> 1) & 7)
#define KE_GEN(e)    ((uint32_t)((e) >> 4) & 0xffffu)
#define KE_PAGE(e)   ((e) >> 20)
#define KE_MAKE(prot, gen, page) (KE_VALID | (uint64_t)((prot) & 7) << 1 | (uint64_t)((gen) & 0xffffu) << 4 | (uint64_t)(page) << 20)
// kva_entry (declared at the top): per page of [kva, kva + kva_size); NULL: no table, nothing is ever flushed.
static _Atomic uint32_t kva_gen = 1;           // the flush generation (16 bits used, never 0)
static _Atomic uint32_t kva_flushing;
static _Atomic uint32_t kva_pins[XH_MAX_CPUS];
static _Atomic int64_t  kva_present;           // pages mapped since the last flush, about: only to decide when to count
static _Atomic uint64_t kva_flushes, kva_refills, kva_refill_races, kva_flushes_full;
static long map_limit = 65530;                 // vm.max_map_count as far as known (xh_mem_map_limit)

static inline void kva_relax(void) { __asm__ volatile("yield"); }
static inline int kva_host_prot(int p) { return (p & XH_PROT_READ ? PROT_READ : 0) | (p & XH_PROT_WRITE ? PROT_WRITE : 0) | (p & XH_PROT_EXEC ? PROT_EXEC : 0); }

uint32_t xh_kva_generation(void) { return atomic_load(&kva_gen); }

// Gives every mapping of the kernel's range back. Any thread, any context (system calls and atomics only); `full`: the
// limit was met (an mmap failed), not approached.
void xh_kva_flush(bool full)
{
  if (!kva_entry) return;
  uint32_t idle = 0;
  while (!atomic_compare_exchange_weak(&kva_flushing, &idle, 1)) { idle = 0; kva_relax(); }
  for (unsigned c = 0; c < XH_MAX_CPUS; c++) while (atomic_load(&kva_pins[c])) kva_relax();
  mmap((void *)(uintptr_t)g_mem.kva, g_mem.kva_size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
  uint32_t gen = atomic_load(&kva_gen) + 1;
  if (!(gen & 0xffffu)) gen++;
  atomic_store(&kva_gen, gen);
  atomic_store(&kva_present, 0);
  atomic_fetch_add(&kva_flushes, 1);
  if (full) atomic_fetch_add(&kva_flushes_full, 1);
  atomic_store(&kva_flushing, 0);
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
    if (mmap(page, KVA_PAGE, kva_host_prot(KE_PROT(e)), MAP_SHARED | MAP_FIXED, g_mem.fd, (off_t)(KE_PAGE(e) * KVA_PAGE)) == MAP_FAILED) return -1;
    const bool counted = KE_GEN(e) == gen;
    if (atomic_compare_exchange_strong(slot, &e, KE_MAKE(KE_PROT(e), gen, KE_PAGE(e)))) {
      if (!counted) atomic_fetch_add(&kva_present, 1);
      atomic_fetch_add(&kva_refills, 1);
      return 1;
    }
    // The kernel unmapped or mapped the page meanwhile (e is the entry now). Unmapped: its own unmap may have come
    // before our mmap, so ours goes. Mapped anew: once more, with what it says now.
    atomic_fetch_add(&kva_refill_races, 1);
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
  if (!kva_ensure((uint64_t)(uintptr_t)buffer, size)) { xh_kva_flush(true); (void)kva_ensure((uint64_t)(uintptr_t)buffer, size); }
}

// The signal handler is about to write [addr, addr + size) (a frame on the interrupted kernel stack) and cannot take
// a fault: the range is mapped and stays so until xh_kva_unpin(cpu).
void xh_kva_pin(unsigned cpu, uint64_t addr, uint64_t size)
{
  if (!kva_entry || cpu >= XH_MAX_CPUS) return;
  for (;;) {
    atomic_store(&kva_pins[cpu], 1);
    if (atomic_load(&kva_flushing)) {
      atomic_store(&kva_pins[cpu], 0);
      while (atomic_load(&kva_flushing)) kva_relax();
      continue;
    }
    if (kva_ensure(addr, size)) return;
    atomic_store(&kva_pins[cpu], 0);
    xh_kva_flush(true);
  }
}

void xh_kva_unpin(unsigned cpu) { if (cpu < XH_MAX_CPUS) atomic_store(&kva_pins[cpu], 0); }

static long count_own_maps(void)
{
  static char buf[1 << 16];                     // the main loop only
  int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return -1;
  long lines = 0;
  for (ssize_t n; (n = read(fd, buf, sizeof buf)) > 0;)
    for (ssize_t i = 0; i < n; i++) lines += buf[i] == '\n';
  close(fd);
  return lines;
}

// Once a second, from the main loop: flushes before the process comes near the limit, so that nobody else's mmap
// in this process (the allocator, a thread's stack, the GPU driver's buffers) ever meets it. The mappings are counted
// in /proc/self/maps, which is the only exact count there is and costs milliseconds: not before the pages mapped since
// the last count could have used up half of what was left then (a page is two mappings at most: itself and a gap).
void xh_kva_tick(void)
{
  static long next_at = 8192, last_count;
  static struct timespec logged;
  static uint64_t told_flushes;
  if (!kva_entry) return;
  const long reserve = map_limit / 6;           // 10,921 of 65530: what the rest of the process may still map
  const int64_t present = atomic_load(&kva_present);
  if (present < 0 || present < next_at) {
    if (present < 8192) next_at = 8192;         // after a flush
  } else {
    const long count = count_own_maps();
    last_count = count;
    if (count < 0) next_at = present + 4096;
    else if (count >= map_limit - reserve) { xh_kva_flush(false); next_at = 8192; }
    else next_at = (long)present + (map_limit - reserve - count) / 4 + 256;
  }
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  if (!logged.tv_sec) logged = now;
  const uint64_t flushes = atomic_load(&kva_flushes);
  if (now.tv_sec - logged.tv_sec >= 60 || (flushes && !told_flushes)) {
    if (flushes != told_flushes || atomic_load(&kva_refills))
      LOGI("memory: the kernel's host mappings were given back %llu times in %lld s (%llu of them at the limit itself); %llu pages mapped "
           "again at a fault (%llu met the kernel changing the page); %lld pages mapped now, %ld mappings in this process at the last "
           "count, limit %ld", (unsigned long long)(flushes - told_flushes), (long long)(now.tv_sec - logged.tv_sec),
           (unsigned long long)atomic_exchange(&kva_flushes_full, 0), (unsigned long long)atomic_exchange(&kva_refills, 0),
           (unsigned long long)atomic_exchange(&kva_refill_races, 0), (long long)atomic_load(&kva_present), last_count, map_limit);
    told_flushes = flushes;
    logged = now;
  }
}

int64_t xh_mem_kernel_map(uint64_t va, uint64_t size, uint32_t prot, uint64_t phys)
{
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
    for (uint64_t i = 0; slot && i < pages; i++) {
      const uint64_t old = atomic_exchange(&slot[i], KE_MAKE(prot, gen, first + i));
      added += !(old & KE_VALID) || KE_GEN(old) != gen;
    }
    if (added) atomic_fetch_add(&kva_present, added);
    at = mmap((void *)(uintptr_t)va, size, p, MAP_SHARED | MAP_FIXED, g_mem.fd, (off_t)(phys - g_mem.phys));
    error = errno;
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
  }
  void *at = mmap((void *)(uintptr_t)va, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
  if (at == MAP_FAILED && errno == ENOMEM && kva_entry) { xh_kva_flush(true); return 0; }   // cutting a mapping in two needed one more: all of them go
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
