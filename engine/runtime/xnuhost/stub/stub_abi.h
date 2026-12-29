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

struct xs_config {
  uint64_t base;                       // of the region
  int32_t  ram_fd, trap_fd;
  uint32_t service_slot;               // this task's service page in the trap memfd
  uint32_t kick_signal;                // the signal xnuhost sends to force a trap
  int32_t  uid;                        // setresuid/setresgid target, -1 = keep
  uint32_t filter_length;              // 0 = no seccomp (hosts without it; svc is then not trapped)
  struct xs_filter_insn filter[XS_FILTER_MAX];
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
  uint32_t booted, reserved;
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

// One per task, shared: orders for the task's service thread (its first Linux thread).
struct xs_service_page {
  uint32_t request;                    // futex: xnuhost sets 1 when ops are ready
  uint32_t done;                       // futex: the stub sets 1 when they are done
  uint32_t ready;                      // futex: the stub sets 1 once the task process is set up
  uint32_t count;
  int32_t  pid, setup_error;
  struct xs_op ops[XS_OPS_MAX];
};

_Static_assert(sizeof(struct xs_trap_page) <= XS_OPS_OFF, "the trap page is one 4 KiB page");
_Static_assert(XS_OPS_OFF + XS_THREAD_OPS * sizeof(struct xs_op) <= XS_SLOT_SIZE, "a thread's deferred maps fit its slot");
_Static_assert(sizeof(struct xs_service_page) <= XS_SLOT_SIZE, "the service page fits a slot");
_Static_assert(sizeof(struct xs_config) <= 0x1000, "the config fits a page");

#endif
