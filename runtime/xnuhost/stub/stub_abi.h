// SPDX-License-Identifier: MIT
// What xnuhost and the stub inside every iOS task process share: the layout of the stub's region
// of the task's address space and the pages both sides read and write.
#ifndef XNUHOST_STUB_ABI_H
#define XNUHOST_STUB_ABI_H

#include <stdbool.h>
#include <stdint.h>
#include "xnuhost/hostcall.h"

// The region: 1 GiB at the top of what iOS may not use (xh_info.user_va_limit is its base).
#define XS_REGION_SIZE    0x40000000ull
#define XS_TEXT_MAX       0x10000ull     // the stub's code, read + execute
#define XS_CONFIG_OFF     0x10000ull     // struct xs_config, private
#define XS_BOOTSTACK_OFF  0x20000ull     // the service thread's stack
#define XS_BOOTSTACK_SIZE 0x10000ull
#define XS_SERVICE_OFF    0x100000ull    // struct xs_service_page (a slot of the trap memfd)
#define XS_THREADS_OFF    0x200000ull    // thread areas
#define XS_AREA_SIZE      0x40000ull     // per thread: trap page, guard, signal stack, guard
#define XS_SLOT_SIZE      0x4000ull      // a slot of the trap memfd
#define XS_SIGSTACK_OFF   0x8000ull
#define XS_SIGSTACK_SIZE  0x34000ull
#define XS_MAX_THREADS    ((XS_REGION_SIZE - XS_THREADS_OFF) / XS_AREA_SIZE)

// The access a task's fault was (XH_PROT_*), from Linux's ESR (the signal frame's esr_context), read the way XNU's sleh
// reads a data abort: a cache maintenance instruction (ISS.CM, bit 8) reports WnR = 1 whatever it needs, and is a read
// unless the mapping was there and refused it (a permission fault: dc ivac needs write access). The host's page tables
// are only a TLB, so WebKit's JIT doing `ic ivau` on its read-execute alias usually meets a page the host has not mapped
// yet; taken as a write, the kernel found no write permission in that region and killed every web content process
// (EXC_BAD_ACCESS at the ic ivau, about one a second while Safari was open; 2026-11-18). 0: not known (no ESR).
static inline uint32_t xs_fault_access(uint64_t esr, uint64_t addr, uint64_t pc)
{
  const unsigned ec = (unsigned)(esr >> 26) & 0x3f;
  if (ec == 0x20 || ec == 0x21) return XH_PROT_EXEC;
  if (ec == 0x24 || ec == 0x25) {
    const int wnr = (int)(esr >> 6) & 1, cm = (int)(esr >> 8) & 1, permission = (esr & 0x3c) == 0x0c;
    return wnr && (!cm || permission) ? XH_PROT_WRITE : XH_PROT_READ;
  }
  if (addr == pc) return XH_PROT_EXEC;
  return 0;
}

// Copies n bytes from `from` to `to` the way the stub needs it: freestanding, exact and in words. The stub's signal handler moves
// the interrupted thread's registers (x0-x30: 248 bytes, V0-V31: 512 bytes) between the Linux signal frame and the trap page on every
// system call, fault and interrupt, and a byte loop there cost upstream some 9000 instructions per trap. No memcpy call and no NEON:
// the blob has no libc, and the V registers hold the guest's state while the handler runs, so every access goes through a volatile
// pointer of its own width (or the scalar ldp/stp of the 32-byte block) and the compiler may not turn the loops back into a memcpy
// call or vector moves. It never reads or writes a byte outside [0, n). The ranges must not overlap. Words are used only where both
// pointers are aligned for them (the frame's fpsimd record and the trap page are 8-byte aligned; an SVE record's Z registers need not be).
// Upstream 8c56fa5a (words), 06ce786f (ldp/stp blocks).
static inline void xs_copy_state(void *to, const void *from, unsigned long n)
{
  volatile unsigned char *d = (volatile unsigned char *)to;
  const volatile unsigned char *s = (const volatile unsigned char *)from;
  if ((((uintptr_t)d | (uintptr_t)s) & 7) == 0) {
    while (n >= 32) {
#if defined(__aarch64__)
      uint64_t a, b, c, e;
      __asm__ volatile("ldp %0, %1, [%4]\n\t"
                       "ldp %2, %3, [%4, #16]\n\t"
                       "stp %0, %1, [%5]\n\t"
                       "stp %2, %3, [%5, #16]"
                       : "=&r"(a), "=&r"(b), "=&r"(c), "=&r"(e)
                       : "r"(s), "r"(d)
                       : "memory");
#else
      for (int i = 0; i < 4; i++) ((volatile uint64_t *)d)[i] = ((const volatile uint64_t *)s)[i];
#endif
      d += 32; s += 32; n -= 32;
    }
    while (n >= 8) {
      *(volatile uint64_t *)d = *(const volatile uint64_t *)s;
      d += 8; s += 8; n -= 8;
    }
  }
  if ((((uintptr_t)d | (uintptr_t)s) & 3) == 0) {
    while (n >= 4) {
      *(volatile uint32_t *)d = *(const volatile uint32_t *)s;
      d += 4; s += 4; n -= 4;
    }
  }
  while (n) { *d++ = *s++; n--; }
}

#define XS_FILTER_MAX 64
struct xs_filter_insn { uint16_t code; uint8_t jt, jf; uint32_t k; };
#define XS_ISLAND_REGIONS 64

struct xs_config {
  uint64_t base;                       // of the region
  int32_t  ram_fd, trap_fd;
  uint32_t service_slot;               // this task's service page in the trap memfd
  uint32_t kick_signal;                // the signal xnuhost sends to force a trap
  int32_t  uid;                        // setresuid/setresgid target, -1 = keep
  uint32_t filter_length;              // 0 = no seccomp (hosts without it; svc is then not trapped)
  uint32_t depac;                      // 1: the host has no pointer authentication: an instruction depac.c could not rewrite is emulated here, from its SIGILL
  uint32_t x1;                         // 1: x1=on: the arm64e.x1 instructions left in code (CSSC) are emulated here, from their SIGILL (x1.c)
  uint32_t pac;                        // 1: the CPU has pointer authentication (HWCAP_PACA): x1 without depac may sign in the handler
  int32_t  cache_fd;                   // asoft-cache-file: the system image, read-only; -1 = off (then nothing at XS_CACHE_OFF is mapped)
  int32_t  islands_fd;                 // the CSSC islands (src/x1_table.h), -1: none
  uint32_t nregions;                   // 0: none
  struct xs_filter_insn filter[XS_FILTER_MAX];
  struct xs_island_region { uint64_t va; uint32_t size, offset; } regions[XS_ISLAND_REGIONS];    // unslid address, bytes, offset in islands_fd; by address
};

struct xs_op {
  uint32_t op, prot;
  uint64_t va, size, offset;
  int64_t  result;                     // 0 or a negative errno
};

// One per iOS thread, shared (trap memfd slot): the first page of the thread's area in the task.
// The hand-off each way (docs/booter.md 2.6a): the side that waits spins on its word for a while (xnuhost: spin-host;
// the stub: spin_ticks, which xnuhost sets), then says it sleeps (host_sleeping, task_sleeping) and waits in a futex;
// the side that posts stores the word, then issues FUTEX_WAKE only if the other says it sleeps. Both use a full
// barrier between their store and their load (store word / load flag; store flag / load word), so one of them
// always sees the other's store.
struct xs_trap_page {
  uint32_t to_task;                    // futex: xnuhost sets 1 to release the thread
  uint32_t to_host;                    // futex: the stub sets XS_HOST_OPS_ACK when deferred maps finish, XS_HOST_TRAPPED when the thread has trapped
  uint32_t tid;                        // Linux thread id; the kernel zeroes it when the thread exits
  uint32_t command;                    // XS_RUN or XS_EXIT, read by the stub when released
  uint32_t pac_set, pac_enabled;       // apply PR_PAC_SET_ENABLED_KEYS before running
  uint32_t booted;
  uint32_t in_handler;                 // the stub: the signal whose trap it has not handed over yet, else 0
  uint32_t host_sleeping;              // xnuhost waits for to_host in a futex (else it spins or is not waiting)
  uint32_t task_sleeping;              // the stub waits for to_task in a futex
  uint32_t slept;                      // the stub: its last wait for a release ended in a futex sleep
  uint32_t nops;                       // xnuhost: maps the released thread carries out before it runs (XS_OPS_OFF)
  uint32_t ops_done;                   // the stub: set when they are done (results in each op), then XS_HOST_OPS_ACK is posted on to_host
  uint32_t reserved2;
  uint64_t spin_ticks;                 // xnuhost: counter ticks the stub spins for its release before it sleeps
  uint64_t t_enter, t_woken;           // the stub: CNTVCT_EL0 when its handler began, when it saw its release
  struct xh_trap trap;
  struct xh_user_state state;
};
#define XS_RUN  0u
#define XS_EXIT_STUB_FAULT 73      // the task process's exit code: a fault in the stub's own code
#define XS_EXIT_ISLANDS 74         // the CSSC islands could not be mapped (x1_table.h)
#define XS_EXIT 1u
// The values of struct xs_trap_page's to_host. The acknowledgement of the deferred maps is published on the futex word
// itself, so a FUTEX_WAIT(to_host, the value the host read) returns EAGAIN when it came in between that read and the
// wait. (Before, the stub stored ops_done = 1 and woke to_host while to_host was still 0: a wake that found no waiter
// yet, and the host then slept on 0 until the thread's next trap or the 200 ms step, holding the task's order lock.
// OneiOS 1700e0ef, from YMGPwcca/OneiOS 9e5a9933.) The host stores XS_HOST_PENDING before it releases the thread;
// wait_for, wake and await in the stub and wait_word in task.c wait for "not 0", and the boot stop stores 1.
#define XS_HOST_PENDING 0u
#define XS_HOST_TRAPPED 1u
#define XS_HOST_OPS_ACK 2u
// True when to_host shows that the released thread has finished its deferred maps (acknowledged, or already trapped).
static inline bool xs_host_event_has_ack(uint32_t event) { return event == XS_HOST_OPS_ACK || event == XS_HOST_TRAPPED; }
// Deferred maps and unmaps (XS_OP_MAP, XS_OP_UNMAP) after the trap page, in the same slot.
#define XS_OPS_OFF      0x1000ull
#define XS_THREAD_OPS   256u
#define XS_OP_MAP      1u              // mmap(va, size, prot, MAP_SHARED|MAP_FIXED, ram_fd, offset)
#define XS_OP_UNMAP    2u
#define XS_OP_PROTECT  3u
#define XS_OP_CLONE    4u              // new thread: area index in va, trap memfd offset in offset
#define XS_OP_EXIT     5u              // exit_group
#define XS_OPS_MAX     320             // the task's deferred maps and unmaps (up to 256) and the order itself

// The deferred queue (task.c, map-defer, map-join=1) joins `op` to `last`, the entry before it, where one host call does
// what the two did, in the same order (host-overhead, 2026-11-15; the map rules as upstream extended them 2026-11-29).
// Returns 1 and rewrites `last` when they join, else 0:
//   map + map     the same range again: the later map (MAP_FIXED replaces); a part of last's range with the same protection
//                 and the file offset that part has in last: nothing to do, last stays; the next range after it in the VA and
//                 in the file with the same protection: one longer map; the range just before it, the same way: one longer
//                 map that starts at op's address (the tests run in this order);
//   unmap + unmap adjacent or overlapping ranges: one unmap of both;
//   unmap + map   of the same range: the map alone (MAP_FIXED replaces the old mapping in one step);
//   map + unmap   of the same range: the unmap alone (nothing ran between them that could use the map).
// Anything else (a protect, a clone, ranges that only overlap) stays as two entries.
static inline int xs_queue_join(struct xs_op *last, const struct xs_op *op)
{
  const uint64_t end = last->va + last->size, op_end = op->va + op->size;
  const int same = last->va == op->va && last->size == op->size;
  if (op->op == XS_OP_MAP && last->op == XS_OP_MAP) {
    uint64_t sum, off;
    if (same) { *last = *op; return 1; }
    if (last->prot == op->prot && op->va >= last->va) {
      const uint64_t delta = op->va - last->va;
      if (delta <= last->size && op->size <= last->size - delta && !__builtin_add_overflow(last->offset, delta, &off) && off == op->offset) return 1;
    }
    if (last->prot == op->prot && !__builtin_add_overflow(last->va, last->size, &sum) && sum == op->va &&
        !__builtin_add_overflow(last->offset, last->size, &sum) && sum == op->offset && !__builtin_add_overflow(last->size, op->size, &sum)) {
      last->size = sum;
      return 1;
    }
    if (last->prot == op->prot && !__builtin_add_overflow(op->va, op->size, &sum) && sum == last->va &&
        !__builtin_add_overflow(op->offset, op->size, &sum) && sum == last->offset && !__builtin_add_overflow(last->size, op->size, &sum)) {
      last->va = op->va;
      last->offset = op->offset;
      last->size = sum;
      return 1;
    }
    return 0;
  }
  if (op->op == XS_OP_UNMAP && last->op == XS_OP_UNMAP) {
    if (op->va > end || op_end < last->va) return 0;
    const uint64_t lo = op->va < last->va ? op->va : last->va, hi = op_end > end ? op_end : end;
    last->va = lo;
    last->size = hi - lo;
    return 1;
  }
  if (same && ((op->op == XS_OP_MAP && last->op == XS_OP_UNMAP) || (op->op == XS_OP_UNMAP && last->op == XS_OP_MAP))) {
    *last = *op;
    return 1;
  }
  return 0;
}

// ---- asoft-cache-file (src/cachefile.c): clean pages of the dyld shared cache from the image file ---------------------------------
// The table: shared memory xnuhost alone writes and every task maps read-only at XS_CACHE_OFF. A piece is a run of pages of the cache
// that is the same bytes in the image, inside one chunk of the image's hash list and with one protection. It is used once xnuhost has
// checked that chunk (state), and only by a task the kernel has told the slide and which 2 MiB blocks of its shared region are still
// the shared ones (struct xs_cache_task).
#define XS_CACHE_OFF      0x40000ull
#define XS_CACHE_PIECES   8192u
#define XS_CACHE_REGION   0x180000000ull      // the arm64 shared region's first address
#define XS_CACHE_SPAN     0x200000000ull      // what `granted` covers of it: 8 GiB
#define XS_CACHE_BLOCK    0x200000ull         // XNU nests and unnests a shared region in these (pmap_shared_region_size_min, 4 KiB pages)
enum { XS_PIECE_UNCHECKED, XS_PIECE_GOOD, XS_PIECE_BAD };
struct xs_cache_piece {
  uint32_t page, pages;                // in the region, from XS_CACHE_REGION, before the slide
  uint32_t file_page;                  // in the image
  uint8_t  prot;                       // XH_PROT_READ, or with XH_PROT_EXEC
  uint8_t  state;                      // XS_PIECE_*
  uint16_t reserved;
};
struct xs_cache_table {
  uint32_t on, count;                  // on: set last, once the table is complete; 0 = nobody maps anything
  uint64_t region_size;                // of the cache, from its first to its last byte, before the slide
  uint64_t reserved[6];
  struct xs_cache_piece piece[];       // sorted by page, not overlapping
};
#define XS_CACHE_BYTES ((sizeof(struct xs_cache_table) + XS_CACHE_PIECES * sizeof(struct xs_cache_piece) + 0x3fff) & ~0x3fffull)

// Why a fault in the shared region goes to the kernel as before; XS_CACHE_HIT: it does not. XS_CACHE_OUTSIDE is not counted.
enum { XS_CACHE_HIT, XS_CACHE_OUTSIDE, XS_MISS_GRANT, XS_MISS_TABLE, XS_MISS_UNCHECKED, XS_MISS_ACCESS, XS_MISS_MMAP, XS_MISS_KINDS };

// One per task, in its service page. The kernel's order gives slide and granted (task_cache) and takes blocks back (task_unmap of the
// task's own range). Giving back is an unmap that must hold when it returns, and the stub maps without asking xnuhost, so:
//   the stub      adds 1 to busy, then reads granted, then maps, then takes 1 from busy;
//   xnuhost       clears the bits in granted, then waits until busy is 0, then has the range unmapped (task.c, cache_give_back).
// All of them sequentially consistent: either xnuhost sees the thread in busy and its unmap comes after that thread's mmap, or the
// thread sees the cleared bit and maps nothing.
struct xs_cache_task {
  uint32_t ready;                      // slide, level and granted are set
  uint32_t busy;
  uint32_t level;                      // 1 = read-only data, 2 = text too
  uint32_t test_enomem;                // tests: so many maps fail as at vm.max_map_count
  uint64_t slide;
  uint64_t granted[64];                // by block of the task's own (slid) addresses, from XS_CACHE_REGION
  uint64_t mapped[XS_CACHE_PIECES / 64];   // pieces mapped here since the last whole unmap: a hole in one is filled with a small map
  uint64_t served, maps, map_pages, dropped;   // faults served, mmap calls, pages in them, times all mappings went at ENOMEM
  uint64_t miss[XS_MISS_KINDS];
};

static inline int xs_cache_find(const struct xs_cache_table *t, uint32_t page)      // the piece that holds the page, or -1
{
  uint32_t lo = 0, hi = t->count;
  while (lo < hi) {
    const uint32_t mid = lo + (hi - lo) / 2;
    if (t->piece[mid].page + t->piece[mid].pages <= page) lo = mid + 1;
    else hi = mid;
  }
  return lo < t->count && t->piece[lo].page <= page ? (int)lo : -1;
}

// Whether every block that [from, end) touches is granted (offsets of slid addresses from XS_CACHE_REGION).
static inline bool xs_cache_granted(const struct xs_cache_task *c, uint64_t from, uint64_t end)
{
  if (end > XS_CACHE_SPAN) return false;
  for (uint64_t b = from / XS_CACHE_BLOCK; b <= (end - 1) / XS_CACHE_BLOCK; b++)
    if (!(__atomic_load_n(&c->granted[b / 64], __ATOMIC_SEQ_CST) >> (b % 64) & 1)) return false;
  return true;
}

static inline bool xs_cache_usable(const struct xs_cache_table *t, const struct xs_cache_task *c, uint32_t i, uint64_t slide, int *why)
{
  const struct xs_cache_piece *p = &t->piece[i];
  if ((p->prot & XH_PROT_EXEC) && c->level < 2) { *why = XS_MISS_TABLE; return false; }
  const uint32_t state = __atomic_load_n(&p->state, __ATOMIC_ACQUIRE);
  if (state != XS_PIECE_GOOD) { *why = state == XS_PIECE_BAD ? XS_MISS_TABLE : XS_MISS_UNCHECKED; return false; }
  const uint64_t at = slide + (uint64_t)p->page * 4096;
  if (!xs_cache_granted(c, at, at + (uint64_t)p->pages * 4096)) { *why = XS_MISS_GRANT; return false; }
  return true;
}

struct xs_cache_map { uint64_t va, size, offset; uint32_t prot, first, last; };
#define XS_CACHE_REACH 64u             // pieces (1 MiB each at most) one map takes on either side of the fault

// What to map for a fault at `far` (nothing was mapped there), or why not. `access`: XH_PROT_* or 0, as xs_fault_access gives it.
// The map covers the piece and its neighbours as long as they continue it in memory and in the image, may be used, and are not mapped
// already; in a piece that is, only the 64 KiB around the fault (the kernel's flush of a page it had put there left a hole).
static inline int xs_cache_look(const struct xs_cache_table *t, const struct xs_cache_task *c, uint64_t far, uint32_t access, struct xs_cache_map *m)
{
  if (far < XS_CACHE_REGION || far - XS_CACHE_REGION >= XS_CACHE_SPAN || !__atomic_load_n(&t->on, __ATOMIC_ACQUIRE)) return XS_CACHE_OUTSIDE;
  if (!__atomic_load_n(&c->ready, __ATOMIC_ACQUIRE)) return XS_MISS_GRANT;
  const uint64_t slide = c->slide, at = far - XS_CACHE_REGION;
  if (at < slide) return XS_MISS_TABLE;
  const uint32_t page = (uint32_t)((at - slide) / 4096);
  const int i = xs_cache_find(t, page);
  if (i < 0) return XS_MISS_TABLE;
  int why = XS_CACHE_HIT;
  if (!xs_cache_usable(t, c, (uint32_t)i, slide, &why)) return why;
  const struct xs_cache_piece *p = &t->piece[i];
  if ((access & XH_PROT_WRITE) || ((access & XH_PROT_EXEC) && !(p->prot & XH_PROT_EXEC))) return XS_MISS_ACCESS;
  uint32_t first = (uint32_t)i, last = first, from = p->page, end = p->page + p->pages;
#define XS_CACHE_IS_MAPPED(k) (__atomic_load_n(&c->mapped[(k) / 64], __ATOMIC_RELAXED) >> ((k) % 64) & 1)
  if (XS_CACHE_IS_MAPPED(first)) {
    const uint32_t lo = page & ~15u;
    if (lo > from) from = lo;
    if (lo + 16 < end) end = lo + 16;
  } else {
    int no;
    while (first > 0 && (uint32_t)i - first < XS_CACHE_REACH) {
      const struct xs_cache_piece *q = &t->piece[first - 1];
      if (q->page + q->pages != from || q->file_page + q->pages != t->piece[first].file_page || q->prot != p->prot ||
          XS_CACHE_IS_MAPPED(first - 1) || !xs_cache_usable(t, c, first - 1, slide, &no)) break;
      from = q->page;
      first--;
    }
    while (last + 1 < t->count && last - (uint32_t)i < XS_CACHE_REACH) {
      const struct xs_cache_piece *q = &t->piece[last + 1], *l = &t->piece[last];
      if (q->page != end || q->file_page != l->file_page + l->pages || q->prot != p->prot ||
          XS_CACHE_IS_MAPPED(last + 1) || !xs_cache_usable(t, c, last + 1, slide, &no)) break;
      end = q->page + q->pages;
      last++;
    }
  }
#undef XS_CACHE_IS_MAPPED
  m->va = XS_CACHE_REGION + slide + (uint64_t)from * 4096;
  m->size = (uint64_t)(end - from) * 4096;
  m->offset = ((uint64_t)t->piece[first].file_page + (from - t->piece[first].page)) * 4096;
  m->prot = p->prot;
  m->first = first;
  m->last = last;
  return XS_CACHE_HIT;
}

#define XS_X1_SITES 32u
// One per task, shared: orders for the task's service thread (its first Linux thread).
struct xs_service_page {
  uint32_t request;                    // futex: xnuhost sets 1 when ops are ready
  uint32_t done;                       // futex: the stub sets 1 when they are done
  uint32_t ready;                      // futex: the stub sets 1 once the task process is set up
  uint32_t count;
  int32_t  pid, setup_error;
  // x1 (x1.h, x1_table.h). xnuhost: the slide of the task's dyld shared cache | 1, 0 while not known (written before the first page that
  // branches to an island is mapped). The stub: x1 instructions it emulated and island runs it mapped (both since the task's start, not
  // atomic: a lost count is no harm), and the sites it emulated most, one per bucket: a site that comes more often than all others of its bucket stays.
  uint64_t x1_slide;
  uint64_t x1_emulated, island_maps;
  struct xs_x1_site { uint64_t pc; uint32_t word, count; } x1_sites[XS_X1_SITES];
  struct xs_op ops[XS_OPS_MAX];
  struct xs_cache_task cache;          // asoft-cache-file
};

_Static_assert(XS_CACHE_OFF + XS_CACHE_BYTES <= XS_SERVICE_OFF, "the cache table fits between the stack and the service page");
_Static_assert(sizeof(struct xs_trap_page) <= XS_OPS_OFF, "the trap page is one 4 KiB page");
_Static_assert(XS_OPS_OFF + XS_THREAD_OPS * sizeof(struct xs_op) <= XS_SLOT_SIZE, "a thread's deferred maps fit its slot");
_Static_assert(sizeof(struct xs_service_page) <= XS_SLOT_SIZE, "the service page fits a slot");
_Static_assert(sizeof(struct xs_config) <= 0x1000, "the config fits a page");

#endif
