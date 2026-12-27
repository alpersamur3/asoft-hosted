// SPDX-License-Identifier: MIT
// vCPUs: one host thread per CPU of the guest, running the kernel's code natively at EL0.
// The role of ArmCpu (https://github.com/UniXNU/ArmCpu 1604083) seen from the other side: where
// ArmCpu starts cores with PSCI, takes the timer on INTID 27 and sends SGIs, this file is the PSCI
// call's effect (a thread), the timer (a POSIX timer that signals the thread) and the SGI (a
// signal or a futex wake). Interrupt delivery is in docs/booter.md, "Interrupts".
#define _GNU_SOURCE
#include "xnuhost.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

xh_vcpu g_vcpu[XH_MAX_CPUS];
unsigned g_ncpu;
struct xh_upcalls g_upcalls;
bool g_upcalls_set;
void (*xh_cpu_place)(int tid, unsigned vcpu);

// XH_HOST_TEST: the host unit tests (tests/test_xnuhost.c) take the stand-ins at the end, also on an arm64 Linux host.
#if defined(__aarch64__) && defined(__linux__) && !defined(XH_HOST_TEST)
#include <linux/futex.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <ucontext.h>

#define SIG_KICK  (SIGRTMIN + 1)      // another thread raised this CPU's interrupt line
#define SIG_TIMER (SIGRTMIN + 2)      // this CPU's timer is due
#define SIG_DUMP  (SIGRTMIN + 4)      // debugging: log where this CPU is (SIGQUIT to xnuhost)
#define SIGSTACK_BLOCK 0x100000ul     // per vCPU, aligned: [cpu pointer page][signal stack]
#define BOOT_STACK 0x40000ul
#define HOST_STACK 0x80000ul

uint64_t xh_sig_arena[2];             // [lo, hi) of the vCPU signal stacks, read by xh_sig_entry
static __thread xh_vcpu *self_vcpu;
// Diagnosis (2026-12-13, S25 run pl4-thread: xnuhost ended by SIGSEGV with no line). A fault signal that arrives while it is
// blocked is delivered with the default action: the process ends and the handler never runs. Two places had them blocked: the
// handler itself (its mask was every signal) and the KGSL import thread (started with every signal blocked). Both now take
// them, and xh_cpu_signal logs such a fault and ends the process as before.
static __thread unsigned sig_depth;          // xh_cpu_signal's nesting on this thread
static int test_handler_fault;
__thread void *xh_thread_start_fn;
static __thread bool kva_noted;              // this host thread's first remap of a given-back kernel page is logged
static __thread int sig_log_only;            // the KGSL import thread: no remap (it has no RAM descriptor), only the lines

// Whether the 4 KiB page at `va` can be written, without a fault: this runs inside the signal handler, where every
// signal is blocked and a fault ends the process. getrandom writes one byte through the kernel's user copy, which
// fails with EFAULT instead (also under qemu-user). Only called for bytes divert() is about to overwrite.
static bool page_writable(uint64_t va)
{
  int saved = errno;
  long rc = syscall(SYS_getrandom, (void *)(uintptr_t)va, 1, 1 /* GRND_NONBLOCK */);
  bool ok = !(rc < 0 && errno == EFAULT);
  errno = saved;
  return ok;
}

// Reads 16 bytes at `va` without a fault (a pipe takes them through the kernel's user copy): false when the page
// cannot be read. Only on the way to a stop.
static bool safe_read16(uint64_t va, uint64_t out[2])
{
  static int fds[2] = { -1, -1 };
  if (fds[0] < 0 && syscall(SYS_pipe2, fds, O_CLOEXEC | O_NONBLOCK)) return false;
  if (write(fds[1], (const void *)(uintptr_t)va, 16) != 16) return false;
  return read(fds[0], out, 16) == 16;
}

void xh_sig_entry(int, siginfo_t *, void *);
void xh_upcall_tramp(void);
void xh_arch_enter(struct xh_cpu *, uint64_t entry, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t sp) __attribute__((noreturn));
void xh_cpu_signal(int signo, siginfo_t *info, void *context, struct xh_cpu *cpu);

uint64_t xh_counter(void) { uint64_t v; __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v)); return v; }
uint64_t xh_counter_hz(void) { uint64_t v; __asm__("mrs %0, cntfrq_el0" : "=r"(v)); return v; }
xh_vcpu *xh_cpu_self(void) { return self_vcpu; }

static long futex(uint32_t *word, int op, uint32_t value, const struct timespec *timeout)
{
  return syscall(SYS_futex, word, op, value, timeout, NULL, 0);
}

// ---- the interrupt line -------------------------------------------------------------------------
static bool timer_due(const xh_vcpu *v)
{
  return __atomic_load_n(&v->timer_armed, __ATOMIC_ACQUIRE) && xh_counter() >= __atomic_load_n(&v->timer_deadline, __ATOMIC_ACQUIRE);
}

// For the GIC: the level of a CPU's virtual timer line (INTID 27).
bool xh_cpu_timer_due(unsigned index) { return index < g_ncpu && timer_due(&g_vcpu[index]); }

// Returns true when the caller owes the target a wake (xh_cpu_wake): the word was raised for another vCPU that is started. The
// GIC collects these under its lock and sends them after releasing it. No caller outside the GIC raises another vCPU's line
// (timer_set and the host calls pass their own, which returns false here), so none of them sends a wake.
bool xh_cpu_line(unsigned index, bool line)
{
  if (index >= g_ncpu) return false;
  xh_vcpu *v = &g_vcpu[index];
  if (!line) {
    // Only the CPU itself lowers its line, and by recomputing: a store of 0 from another thread
    // could overwrite a 1 the timer signal just set.
    if (self_vcpu == v) {
      __atomic_store_n(&v->cpu.irq_pending, 0, __ATOMIC_RELEASE);
      if (xh_gic_pending(index)) __atomic_store_n(&v->cpu.irq_pending, 1, __ATOMIC_RELEASE);
    }
    return false;
  }
  // A line that is up already was signalled, or is about to be by the thread that stored the 1 (upstream babb0983,
  // host-overhead 2026-11-15; the wake itself goes after the GIC's unlock, upstream 34c7799c). Before, a vCPU
  // with an interrupt pending while it ran masked got a signal for every GIC change on any vCPU: a tgkill here and a
  // signal delivery there that only returned.
  // Why a raise skipped here is never lost. The word is raised by any thread but lowered only by its own vCPU, and
  // that lowering is "store 0, then ask the GIC under its lock and store 1 if something is pending" (the !line branch
  // above). A GIC caller changed the GIC's state under the GIC's lock before it got here, and still holds it. If the
  // word reads 1, the vCPU has not lowered it since the raise that signalled it: either it has not acted on it yet
  // (the kernel looks at the word when it unmasks, hosted_irq_unmask; a host call when it returns; xh_cpu_idle before
  // it waits; thread_run's loop looks at it before each pass, and the wait it ends in is covered by the vCPU's signal handler,
  // which kicks the iOS thread itself, xh_run_kick) and will then ack under the GIC's lock, after this change; or it is about to lower
  // it, and its recompute takes the GIC's lock after this caller's unlock, sees this change and stores 1 again. The
  // mutex orders the two, so there is no store-buffer case. Callers outside the GIC (timer_set, host calls) only ever
  // raise their own vCPU's line, which never comes through here (self_vcpu == v).
  xh_vcpu *me = self_vcpu;
  if (me != v && __atomic_load_n(&v->cpu.irq_pending, __ATOMIC_ACQUIRE)) {
    if (me) me->perf.kicks_skipped++;
    return false;
  }
  __atomic_store_n(&v->cpu.irq_pending, 1, __ATOMIC_SEQ_CST);
  return self_vcpu != v && v->started;
}

// The wake a raise of another vCPU's line owes (xh_cpu_line returned true), sent after the GIC's lock is released: a futex wake
// if the target waits in xh_cpu_idle, else a signal that makes it look at its line. No state travels with it (see gic_unlock).
void xh_cpu_wake(unsigned index)
{
  if (index >= g_ncpu) return;
  xh_vcpu *v = &g_vcpu[index], *me = self_vcpu;
  if (me) me->perf.kicks++;
  // In a lock's wait it sleeps on another word. The line's word is up already (seq_cst, xh_cpu_line): a wait that began after this
  // look sees it before it sleeps, and one that ended before it is looked at sees it when its host call returns.
  if (__atomic_load_n(&v->kick_wait, __ATOMIC_SEQ_CST)) xh_cpu_kick(index);
  else if (__atomic_load_n(&v->idle, __ATOMIC_ACQUIRE)) futex(&v->cpu.irq_pending, FUTEX_WAKE_PRIVATE, 1, NULL);
  else syscall(SYS_tgkill, getpid(), v->tid, SIG_KICK);
}

// The test hook's work (task.c xh_test_run_window): the line goes up, as a raise on another thread leaves it, and its signal lands on this
// thread, here, between thread_run's last look at the line and its wait.
void xh_cpu_test_kick_self(xh_vcpu *v)
{
  __atomic_store_n(&v->cpu.irq_pending, 1, __ATOMIC_SEQ_CST);
  syscall(SYS_tgkill, getpid(), v->tid, SIG_KICK);
}

void xh_cpu_timer_set(xh_vcpu *v, uint64_t deadline)
{
  struct itimerspec spec = { 0 };
  v->perf.timer_sets++;
  // The same future deadline again (XNU sets it at each dispatch and idle exit, often unchanged): the host timer is armed
  // for it already, so no timer_settime (host-overhead, 2026-11-15: the PC's boot made 2,000 a second, each a host call).
  if (deadline != UINT64_MAX && __atomic_load_n(&v->timer_armed, __ATOMIC_ACQUIRE) &&
      __atomic_load_n(&v->timer_deadline, __ATOMIC_ACQUIRE) == deadline && deadline > xh_counter()) {
    xh_cpu_line(v->cpu.index, false);
    return;
  }
  v->perf.timer_calls++;
  if (deadline == UINT64_MAX) {
    __atomic_store_n(&v->timer_armed, false, __ATOMIC_RELEASE);
    timer_settime(*(timer_t *)v->timer, 0, &spec, NULL);
    xh_cpu_line(v->cpu.index, false);
    return;
  }
  __atomic_store_n(&v->timer_deadline, deadline, __ATOMIC_RELEASE);
  v->timer_acked = false;
  v->sig_state = 0;
  __atomic_store_n(&v->timer_armed, true, __ATOMIC_RELEASE);
  uint64_t now = xh_counter();
  if (deadline <= now) {
    timer_settime(*(timer_t *)v->timer, 0, &spec, NULL);
    xh_cpu_line(v->cpu.index, xh_gic_pending(v->cpu.index));
    return;
  }
  // Counter ticks to nanoseconds without overflow for any realistic deadline.
  uint64_t hz = g_info.timebase_hz, ticks = deadline - now;
  uint64_t ns = ticks / hz * 1000000000ull + ticks % hz * 1000000000ull / hz;
  spec.it_value.tv_sec = (time_t)(ns / 1000000000ull);
  spec.it_value.tv_nsec = (long)(ns % 1000000000ull) + 1;
  if (spec.it_value.tv_nsec >= 1000000000l) { spec.it_value.tv_sec++; spec.it_value.tv_nsec -= 1000000000l; }
  timer_settime(*(timer_t *)v->timer, 0, &spec, NULL);
  xh_cpu_line(v->cpu.index, false);
}

void xh_cpu_idle(xh_vcpu *v)
{
  uint64_t began = xh_counter();
  __atomic_store_n(&v->idle, 1, __ATOMIC_RELEASE);
  while (!__atomic_load_n(&v->cpu.irq_pending, __ATOMIC_ACQUIRE)) {
    if (xh_stopping()) { pause(); continue; }
    // Sleep until woken, but no longer than to the timer's deadline: inside an emulated WFI the
    // timer's signal is blocked, so the deadline is watched here.
    struct timespec step = { 1, 0 };
    if (__atomic_load_n(&v->timer_armed, __ATOMIC_ACQUIRE)) {
      uint64_t now = xh_counter(), deadline = v->timer_deadline, hz = g_info.timebase_hz;
      if (deadline <= now) {
        if (xh_gic_pending(v->cpu.index)) { __atomic_store_n(&v->cpu.irq_pending, 1, __ATOMIC_RELEASE); break; }
        // due but not enabled or masked at the GIC: nothing to deliver; sleep the step
      } else if ((deadline - now) / hz == 0) {
        step.tv_sec = 0;
        step.tv_nsec = (long)((deadline - now) * 1000000000ull / hz) + 1000;
      }
    }
    futex(&v->cpu.irq_pending, FUTEX_WAIT_PRIVATE, 0, &step);
  }
  __atomic_store_n(&v->idle, 0, __ATOMIC_RELEASE);
  uint64_t ended = xh_counter(), due = v->timer_deadline;
  if (__atomic_load_n(&v->timer_armed, __ATOMIC_ACQUIRE) && due > began && due <= ended) xh_hist_add(&v->perf.h[XP_T_IDLE], xh_ticks_ns(ended - due));
  v->perf.ticks_idle += ended - began;
}

// ---- a kernel lock's wait (hostcall.h cpu_wait_kick) ----------------------------------------------
// A waiter that spins keeps a host CPU the lock's holder, or the waiter whose turn it is, may need: the scheduler took it from
// them, and everyone behind them waits for a whole time slice (20-60 ms on the S25, one after another). Asleep here, the core is free,
// and the one whose turn it is gets woken by the unlock.
#define XH_LOCK_WAIT_NS 2000000l

void xh_cpu_kick(unsigned index)
{
  if (index >= g_ncpu) return;
  xh_vcpu *v = &g_vcpu[index];
  __atomic_store_n(&v->kick, 1, __ATOMIC_SEQ_CST);
  if (__atomic_load_n(&v->kick_wait, __ATOMIC_SEQ_CST)) futex(&v->kick, FUTEX_WAKE_PRIVATE, 1, NULL);
}

// lock-wait-ab: off and on in one run, under the same heat and memory. Off, the call returns at once and the kernel spins on.
static uint32_t lock_wait_off;

void xh_lock_wait_tick(int ab_seconds)
{
  static uint64_t since;
  const uint64_t now = xh_counter();
  if (ab_seconds <= 0) return;
  if (since && now - since < (uint64_t)ab_seconds * g_info.timebase_hz) return;
  uint64_t slept = 0, ticks = 0;
  for (unsigned i = 0; i < g_ncpu; i++) { slept += g_vcpu[i].perf.lock_waits; ticks += g_vcpu[i].perf.ticks_lock; }
  const uint32_t off = since ? !__atomic_load_n(&lock_wait_off, __ATOMIC_RELAXED) : 1;
  since = now;
  __atomic_store_n(&lock_wait_off, off, __ATOMIC_RELAXED);
  LOGI("lock-wait-ab: %s for %d s (since the start: %llu slept, %.0f ms)", off ? "off" : "on", ab_seconds, (unsigned long long)slept,
       (double)xh_ticks_ns(ticks) / 1e6);
}

void xh_cpu_wait_kick(xh_vcpu *v)
{
  if (__atomic_load_n(&lock_wait_off, __ATOMIC_RELAXED)) return;
  while (xh_stopping()) pause();
  __atomic_store_n(&v->kick_wait, 1, __ATOMIC_SEQ_CST);
  // A kick that came between the kernel's last look at the lock and here is in the word: it is never cleared on the way in.
  if (!__atomic_load_n(&v->kick, __ATOMIC_SEQ_CST) && !__atomic_load_n(&v->cpu.irq_pending, __ATOMIC_SEQ_CST)) {
    // The timer's signal can come between that look and the futex call and then ends nothing: the deadline bounds the sleep.
    struct timespec step = { 0, XH_LOCK_WAIT_NS };
    const uint64_t began = xh_counter(), hz = g_info.timebase_hz;
    if (__atomic_load_n(&v->timer_armed, __ATOMIC_ACQUIRE)) {
      const uint64_t deadline = __atomic_load_n(&v->timer_deadline, __ATOMIC_ACQUIRE);
      if (deadline > began && deadline - began < hz / 1000 * 2) step.tv_nsec = (long)((deadline - began) * 1000000000ull / hz) + 1000;
    }
    v->perf.lock_waits++;
    futex(&v->kick, FUTEX_WAIT_PRIVATE, 0, &step);
    v->perf.ticks_lock += xh_counter() - began;
    if (__atomic_load_n(&v->cpu.irq_pending, __ATOMIC_ACQUIRE)) v->perf.lock_irqs++;
    else if (!__atomic_load_n(&v->kick, __ATOMIC_ACQUIRE)) v->perf.lock_timeouts++;
  }
  __atomic_store_n(&v->kick_wait, 0, __ATOMIC_SEQ_CST);
  __atomic_store_n(&v->kick, 0, __ATOMIC_SEQ_CST);
}

// ---- signals ------------------------------------------------------------------------------------
static struct fpsimd_context *fpsimd_of(ucontext_t *uc)
{
  struct _aarch64_ctx *head = (struct _aarch64_ctx *)uc->uc_mcontext.__reserved;
  for (size_t at = 0; at + sizeof *head <= sizeof uc->uc_mcontext.__reserved;) {
    head = (struct _aarch64_ctx *)((uint8_t *)uc->uc_mcontext.__reserved + at);
    if (head->magic == FPSIMD_MAGIC) return (struct fpsimd_context *)head;
    if (head->magic == 0 || head->size < sizeof *head) break;
    at += head->size;
  }
  return NULL;
}

static uint64_t esr_of(ucontext_t *uc)
{
  struct _aarch64_ctx *head;
  for (size_t at = 0; at + sizeof *head <= sizeof uc->uc_mcontext.__reserved;) {
    head = (struct _aarch64_ctx *)((uint8_t *)uc->uc_mcontext.__reserved + at);
    if (head->magic == ESR_MAGIC) return ((struct esr_context *)head)->esr;
    if (head->magic == 0 || head->size < sizeof *head) break;
    at += head->size;
  }
  return 0;
}

// The access that failed, for xh_kva_fault: from the syndrome of a data or an instruction abort; 0 when it is none.
static int access_of(ucontext_t *uc)
{
  const uint64_t syndrome = esr_of(uc), ec = syndrome >> 26 & 0x3f;
  return ec == 0x24 || ec == 0x25 ? (syndrome & 0x40 ? XH_PROT_WRITE : XH_PROT_READ) : ec == 0x20 || ec == 0x21 ? XH_PROT_EXEC : 0;
}

// Saves the interrupted kernel context in a frame on its own stack and makes the signal return
// into the kernel's upcall instead (xh_upcall_tramp), with interrupts masked.
static void divert(xh_vcpu *v, ucontext_t *uc, uint32_t kind, void *upcall, uint64_t far, uint64_t esr, const siginfo_t *info)
{
  mcontext_t *mc = &uc->uc_mcontext;
  struct xh_frame *frame = (struct xh_frame *)(uintptr_t)xh_divert_frame_at(mc->sp, sizeof *frame);
  // The frame goes onto the interrupted kernel stack, from a handler that has every signal blocked: the pages are
  // mapped first and no flush of the kernel's range takes them until the frame is written (mem.c).
  xh_kva_pin(v->cpu.index, (uint64_t)(uintptr_t)frame, mc->sp - (uint64_t)(uintptr_t)frame);
  {
    // The least room this kernel stack has had at a divert (xh_kstack_log): one compare and no store unless it is a new low.
    uint64_t room;
    if (!xh_kstack_room(mc->sp, (uint64_t)(uintptr_t)frame, &room)) v->kstack_other++;
    else {
      if (!v->kstack_n++ || room < v->kstack_min) { v->kstack_min = room; v->kstack_pc = mc->pc; v->kstack_kind = kind; }
    }
  }
  // Every page the frame covers must be writable (asked after the pin: a page a flush had taken is back by now, so
  // one that still cannot be written is not the stack's): the page of sp itself when the kernel faulted next to its
  // own stack pointer, and any page below the one sp is in.
  const uint64_t lo = (uint64_t)(uintptr_t)frame, last = lo + sizeof *frame - 1, sp_page = mc->sp >> 12;
  const bool near_sp = info && (info->si_signo == SIGSEGV || info->si_signo == SIGBUS) && far + 0x2000 > mc->sp && far < mc->sp + 0x4000;
  bool broken = false;
  for (uint64_t page = lo >> 12; page <= (last >> 12) && !broken; page++)
    if (page != sp_page || near_sp) broken = !page_writable(page == (lo >> 12) ? lo : page << 12);
  if (broken) {
    // As on hardware, where the exception vector finds sp outside the thread's stack and panics ("Invalid kernel
    // stack pointer (probable overflow)"): there is no stack left to run the kernel's handler on.
    xh_log_signal("kernel stack overflow: cpu, sp", v->cpu.index, mc->sp);
    xh_log_signal("  pc, x30", mc->pc, mc->regs[30]);
    xh_log_signal("  fault address, signal", far, info ? (uint64_t)info->si_signo : 0);
    xh_log_signal("  frame kind, esr", kind, esr);
    xh_log_signal("  x29, kernel tpidr", mc->regs[29], v->cpu.kernel_tpidr);
    // What the table says of the page the frame needed (the lowest page of the frame when the fault was not next to sp): a stack the
    // guest has mapped has an entry here, and a page that is one is writable after the pin. The 2026-12-16/17 stops (watch 24S118)
    // were the stack's guard page: entry 0 for the page of sp, a valid one for the page above it (the stack's lowest), generation 1
    // (no flush ever ran), and sp 112 bytes under the stack's base. (They looked like 3.7-3.9 KiB free: the kernel's stack room is read
    // as sp & 0x7fff, which holds only when the stack's base is 32 KiB aligned; XNU aligns the page after the first guard, so the base is
    // 4 KiB above an aligned address.) The line for the page above is what tells an overflow from a stack page that is not there.
    uint64_t desc[4], above[4];
    xh_kva_describe(near_sp ? far : lo, desc);
    xh_kva_describe((near_sp ? far : lo) + 0x1000, above);
    xh_log_signal("  table entry (valid|prot<<1|gen<<4|page<<20), generation", desc[0], desc[1]);
    xh_log_signal("  flush running, vCPUs holding a pin", desc[2], desc[3]);
    xh_log_signal("  the page above: table entry (a mapped one here and none above is the guard page: an overflow), sp & 0xfff", above[0], mc->sp & 0xfff);
    uint64_t fp = mc->regs[29], rec[2];
    for (int i = 0; i < 40 && fp && !(fp & 7) && safe_read16(fp, rec); i++) {
      xh_log_signal("  frame: fp, lr", fp, rec[1]);
      if (rec[0] <= fp) break;
      fp = rec[0];
    }
    xh_kva_unpin(v->cpu.index);                  // nothing is written: a flush on another vCPU must not wait for this one
    xh_stop(XH_HALT_PANIC, 0, "kernel stack overflow");
    for (;;) pause();
  }
  memcpy(frame->x, mc->regs, sizeof frame->x);
  frame->sp = mc->sp;
  frame->pc = mc->pc;
  frame->pstate = mc->pstate;
  struct fpsimd_context *fp = fpsimd_of(uc);
  if (fp) { frame->fpsr = fp->fpsr; frame->fpcr = fp->fpcr; memcpy(frame->v, fp->vregs, sizeof frame->v); }
  else { frame->fpsr = frame->fpcr = 0; memset(frame->v, 0, sizeof frame->v); }
  frame->irq_masked = v->cpu.irq_masked;
  frame->kind = kind;
  frame->far = far;
  frame->esr = esr;
  frame->signo = info ? (uint32_t)info->si_signo : 0;
  frame->sigcode = info ? (uint32_t)info->si_code : 0;
  if (kind == XH_FRAME_IRQ) v->acks_mark = __atomic_load_n(&v->stat_acks, __ATOMIC_RELAXED);
  v->cpu.irq_masked = 1;
  mc->regs[0] = (uint64_t)(uintptr_t)&v->cpu;
  mc->regs[1] = (uint64_t)(uintptr_t)frame;
  mc->regs[2] = (uint64_t)(uintptr_t)upcall;
  mc->sp = (uint64_t)(uintptr_t)frame;
  mc->pc = (uint64_t)(uintptr_t)xh_upcall_tramp;
  v->stat_irqs++;
  xh_kva_unpin(v->cpu.index);
}

static void maybe_interrupt(xh_vcpu *v, ucontext_t *uc)
{
  if (v->cpu.irq_pending && !v->cpu.irq_masked && !v->cpu.in_host && g_upcalls.irq)
    divert(v, uc, XH_FRAME_IRQ, g_upcalls.irq, 0, 0, NULL);
}

// What the handler was doing, for the line of a fault inside it.
enum { STAGE_NONE, STAGE_DUMP, STAGE_KICK, STAGE_TIMER, STAGE_TIMER_WALK, STAGE_REFILL, STAGE_MMIO, STAGE_SYSREG, STAGE_DIVERT, STAGE_EXCEPTION };
static __thread unsigned sig_stage;

// One frame record {caller's record, return address} at fp, for the handler's walks, which must not fault: fp is whatever x29 held,
// and in the few instructions of a host call before and after the stack switch (arch_aarch64.S) it is a record on a kernel stack,
// whose caller's record may be on a page a flush took (mem.c): mapped (mincore says so) but PROT_NONE, and the read faults. That was
// a silent SIGSEGV up to 0.1.9.3 (the handler ran with it blocked). This vCPU's own host stack is read directly; anything else is
// copied by the kernel (process_vm_readv on ourselves), which fails instead of faulting. refill: map a flushed page again first.
static bool frame_record(const xh_vcpu *v, uint64_t fp, uint64_t rec[2], bool refill)
{
  const uint64_t stack = (uint64_t)(uintptr_t)v->host_stack;
  if (fp >= stack && fp - stack <= HOST_STACK - 16) { memcpy(rec, (const void *)(uintptr_t)fp, 16); return true; }
  struct iovec local = { rec, 16 }, remote = { (void *)(uintptr_t)fp, 16 };
  for (int again = 0; again < (refill ? 2 : 1); again++) {
    if (syscall(SYS_process_vm_readv, (long)getpid(), &local, 1L, &remote, 1L, 0L) == 16) return true;
    if (refill && !again) (void)xh_kva_fault(fp, XH_PROT_READ);
  }
  return false;
}

// The evidence for that crash: how often a timer's walk met a page a flush had taken. Logged at 1, 10, 100, ...
static void walk_met_flushed(uint64_t fp)
{
  static uint64_t met, next = 1;
  const uint64_t n = __atomic_add_fetch(&met, 1, __ATOMIC_RELAXED);
  if (n != __atomic_load_n(&next, __ATOMIC_RELAXED)) return;
  __atomic_store_n(&next, n * 10, __ATOMIC_RELAXED);
  xh_log_signal("(no fault) a timer's frame walk met a flushed kernel page: fp, times", fp, n);
}

static __attribute__((noreturn)) void host_fault(int signo, siginfo_t *info, ucontext_t *uc, const char *what)
{
  xh_log_signal(what, (uint64_t)signo, (uint64_t)(uintptr_t)info->si_addr);
  xh_log_signal("  pc, sp", uc->uc_mcontext.pc, uc->uc_mcontext.sp);
  xh_log_signal("  x30, esr", uc->uc_mcontext.regs[30], esr_of(uc));
  signal(signo, SIG_DFL);
  raise(signo);
  _exit(5);
}

static void cpu_signal(int signo, siginfo_t *info, void *context, struct xh_cpu *cpu)
{
  ucontext_t *uc = context;
  xh_vcpu *v = (xh_vcpu *)cpu;
  int saved_errno = errno;

  if (signo == SIG_DUMP) {
    if (!v) return;
    sig_stage = STAGE_DUMP;
    mcontext_t *m = &uc->uc_mcontext;
    xh_log_signal("cpu state: index, pc", v->cpu.index, m->pc);
    xh_log_signal("  x30, sp", m->regs[30], m->sp);
    xh_log_signal("  irq_masked, irq_pending", v->cpu.irq_masked, v->cpu.irq_pending);
    xh_log_signal("  in_host, kernel tpidr", v->cpu.in_host, v->cpu.kernel_tpidr);
    if (v->cpu.in_host) {
      // Inside a host call: xnuhost's own frame records (symbolize against build/android/xnuhost), which say
      // which call the vCPU is in (idle, thread_run, a task order, a device).
      uint64_t fp = m->regs[29];
      for (int i = 0; i < 12 && fp && !(fp & 7); i++) {
        uint64_t rec[2];
        if (!frame_record(v, fp, rec, true)) { fp = 0; break; }
        xh_log_signal("  host frame: fp, lr", fp, rec[1]);
        if (rec[0] <= fp) { fp = rec[0]; break; }
        fp = rec[0];
      }
      // Then the kernel's frames that made the call: HOSTCALL stores the kernel's x29/x30 on the kernel stack before
      // it moves to the host stack, so the outermost host record leads there (a vCPU asleep in cpu_idle: which wait).
      for (int i = 0; i < 16 && fp >= g_info.ram_virt && fp < 0x3c00000000ull && !(fp & 7); i++) {
        uint64_t rec[2];
        if (!frame_record(v, fp, rec, true)) break;
        xh_log_signal("  kernel frame: fp, lr", fp, rec[1]);
        if (rec[0] <= fp) break;
        fp = rec[0];
      }
    }
    if (!v->cpu.in_host) {
      // Kernel code: the argument and callee-saved registers too (a loop's counters and objects are in them).
      for (int i = 0; i < 30; i += 2) xh_log_signal(i < 10 ? "  x(even), x(odd) from x0" : "  x(even), x(odd)", m->regs[i], m->regs[i + 1]);
    }
    if (!v->cpu.in_host) {
      // The kernel's frame records, as far as they stay inside the RAM window or the kernel's mappings.
      uint64_t fp = m->regs[29];
      for (int i = 0; i < 24 && fp >= g_info.ram_virt && fp < 0x3c00000000ull && !(fp & 7); i++) {
        uint64_t rec[2];
        if (!frame_record(v, fp, rec, true)) break;
        xh_log_signal("  frame: fp, lr", fp, rec[1]);
        if (rec[0] <= fp) break;
        fp = rec[0];
      }
    }
    errno = saved_errno;
    return;
  }
  if (signo == SIG_KICK || signo == SIG_TIMER) {
    if (!v) return;
    sig_stage = signo == SIG_TIMER ? STAGE_TIMER : STAGE_KICK;
    if (signo == SIG_TIMER) {
      __atomic_store_n(&v->cpu.irq_pending, 1, __ATOMIC_RELEASE);
      uint64_t now = xh_counter(), due = v->timer_deadline;
      if (__atomic_load_n(&v->timer_armed, __ATOMIC_ACQUIRE) && now >= due) xh_hist_add(&v->perf.h[XP_T_SIGNAL], xh_ticks_ns(now - due));
      if (!(v->sig_state & 4)) {
        v->sig_state = 4 | (v->cpu.in_host ? 1 : 0) | (v->cpu.irq_masked ? 2 : 0);
        v->sig_at = now;
        v->sig_pc = uc->uc_mcontext.pc;
        memset(v->sig_lr, 0, sizeof v->sig_lr);
        v->sig_lr[0] = uc->uc_mcontext.regs[30];
        uint64_t fp = uc->uc_mcontext.regs[29];
        sig_stage = STAGE_TIMER_WALK;
        // XNUHOST_TEST_HANDLER_FAULT=1 (NULL in production): one bad read here, for the line it must leave.
        if (__atomic_load_n(&test_handler_fault, __ATOMIC_RELAXED) && __atomic_exchange_n(&test_handler_fault, 0, __ATOMIC_RELAXED))
          (void)*(volatile uint32_t *)(uintptr_t)8;
        for (int i = 1; i < 4 && v->cpu.in_host && fp && !(fp & 7); i++) {
          uint64_t rec[2];
          if (!frame_record(v, fp, rec, false)) { if (xh_kva_flushed(fp)) walk_met_flushed(fp); break; }
          v->sig_lr[i] = rec[1];
          if (rec[0] <= fp) break;
          fp = rec[0];
        }
      }
    }
    // The vCPU waits in thread_run for an iOS thread it released: a signal that lands between the loop's last look at the line and its
    // futex_wait (on another word, to_host, which this signal does not touch) would leave it asleep for the whole step. The kick goes
    // from here. (A line that was up when the signal came, SIG_TIMER's just stored.)
    if (__atomic_load_n(&v->cpu.irq_pending, __ATOMIC_ACQUIRE)) xh_run_kick(v);
    sig_stage = STAGE_DIVERT;
    maybe_interrupt(v, uc);
    errno = saved_errno;
    return;
  }
  // A page of the kernel's own range that a flush gave back (mem.c): mapped again, and the access runs again. Kernel
  // code or a host call reading a kernel buffer, any thread; the kernel never hears of it.
  if (signo == SIGSEGV || signo == SIGBUS) {
    sig_stage = STAGE_REFILL;
    if (xh_kva_fault((uint64_t)(uintptr_t)info->si_addr, access_of(uc))) {
      // A host thread (virgl's, a bridge's) that reads a kernel page: once per thread, so a host thread that
      // touches the kernel's range is seen (diagnosis for pl4-thread: before thread_wrap such a fault was blocked)
      if (!v && !kva_noted) {
        kva_noted = true;
        xh_log_signal("threads: a host thread touched a kernel page a flush gave back, mapped again: thread, address",
                      (uint64_t)syscall(SYS_gettid), (uint64_t)(uintptr_t)info->si_addr);
        xh_log_signal("  pc, start routine", uc->uc_mcontext.pc, (uint64_t)(uintptr_t)xh_thread_start_fn);
      }
      errno = saved_errno;
      return;
    }
  }
  // A synchronous trap. In host context (ours or a non-vCPU thread's) it is a bug of xnuhost.
  if (!v || v->cpu.in_host) host_fault(signo, info, uc, v ? "fault inside a host call: signal, address" : "fault on a host thread: signal, address");

  mcontext_t *mc = &uc->uc_mcontext;
  xh_regs regs;
  memcpy(regs.x, mc->regs, sizeof regs.x);
  regs.sp = mc->sp; regs.pc = mc->pc; regs.pstate = mc->pstate;
  bool handled = false;
  uint64_t far = (uint64_t)(uintptr_t)info->si_addr;
  if (signo == SIGSEGV || signo == SIGBUS) {
    uint64_t io = (uint64_t)(uintptr_t)g_mem.io_host;
    if (far >= io && far - io < g_mem.io_size && regs.pc != far) {
      v->stat_mmio++;
      sig_stage = STAGE_MMIO;
      handled = xh_mmio_emulate(&regs, *(uint32_t *)(uintptr_t)regs.pc, g_mem.io_phys + (far - io));
    }
  } else if (signo == SIGILL) {
    // in_host covers the emulation: PSCI CPU_ON and WFI call into the machine layer.
    v->cpu.in_host = 1;
    sig_stage = STAGE_SYSREG;
    handled = xh_sysreg_emulate(v, &regs, *(uint32_t *)(uintptr_t)regs.pc);
    v->cpu.in_host = 0;
  }
  if (handled) {
    memcpy(mc->regs, regs.x, sizeof regs.x);
    mc->sp = regs.sp; mc->pc = regs.pc;
    sig_stage = STAGE_DIVERT;
    maybe_interrupt(v, uc);
    errno = saved_errno;
    return;
  }
  if (g_upcalls.exception) {
    // A SIGTRAP's esr_context is never its own: Linux sends every SIGTRAP (brk, single step, watchpoint) through
    // send_user_sigtrap(), which leaves thread.fault_code alone, and fault_code is written only when a fault
    // signal is delivered. On a vCPU thread it is the last software-TLB fill's data abort, and the kernel took a
    // UBSan soft trap (brk #UBSAN_SOFT_TRAP_SIGNED_OF in tcp_input's compute_iaj_meat) for a data abort at pc:
    // "Unexpected fault in kernel physical aperture" (phone, 2026-11-12 23:15). Without a syndrome the kernel
    // reads the brk at pc (hosted_kernel_esr).
    sig_stage = STAGE_DIVERT;
    divert(v, uc, XH_FRAME_EXCEPTION, g_upcalls.exception, far, signo == SIGTRAP ? 0 : esr_of(uc), info);
    errno = saved_errno;
    return;
  }
  sig_stage = STAGE_EXCEPTION;
  xh_log_signal("kernel fault with no exception upcall: signal, address", (uint64_t)signo, far);
  xh_log_signal("  pc, sp", mc->pc, mc->sp);
  xh_log_signal("  x30, esr", mc->regs[30], esr_of(uc));
  xh_log_signal("  instruction, cpu", regs.pc >= (uint64_t)(uintptr_t)g_mem.host && regs.pc - (uint64_t)(uintptr_t)g_mem.host < g_mem.size ? *(uint32_t *)(uintptr_t)regs.pc : 0, v->cpu.index);
  xh_stop(XH_HALT_PANIC, 0, "kernel fault");
  for (;;) pause();
}

void xh_cpu_signal(int signo, siginfo_t *info, void *context, struct xh_cpu *cpu)
{
  const bool fault = signo == SIGSEGV || signo == SIGBUS || signo == SIGILL || signo == SIGTRAP || signo == SIGFPE;
  if (fault && sig_depth) {
    // A page of the kernel's range that a flush gave back is as good here as outside a handler: mapped again, the access runs again.
    const int saved_errno = errno;
    if ((signo == SIGSEGV || signo == SIGBUS) && xh_kva_fault((uint64_t)(uintptr_t)info->si_addr, access_of(context))) {
      static unsigned told;
      if (__atomic_fetch_add(&told, 1, __ATOMIC_RELAXED) < 4) {
        xh_log_signal("(healed) flushed kernel page read inside the signal handler: stage, address", sig_stage, (uint64_t)(uintptr_t)info->si_addr);
        xh_log_signal("  pc, x30", ((ucontext_t *)context)->uc_mcontext.pc, ((ucontext_t *)context)->uc_mcontext.regs[30]);
      }
      errno = saved_errno;
      return;
    }
    xh_log_signal("fault inside the signal handler: stage, thread", sig_stage, (uint64_t)syscall(SYS_gettid));
    host_fault(signo, info, context, "  the fault: signal, address");
  }
  if (fault && sig_log_only) {
    xh_log_signal("fault on the KGSL import thread: thread, cpu", (uint64_t)syscall(SYS_gettid), cpu ? 1 : 0);
    host_fault(signo, info, context, "  the fault: signal, address");
  }
  sig_depth++;
  sig_stage = STAGE_NONE;
  cpu_signal(signo, info, context, cpu);
  sig_depth--;
}

// A host thread that runs with every signal blocked (kgsl_import.c's): its fault signals opened, on a signal stack of its own.
void xh_cpu_host_thread_faults(void)
{
  const size_t size = 64 << 10;
  void *stack = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (stack != MAP_FAILED) {
    stack_t ss = { .ss_sp = stack, .ss_size = size };
    sigaltstack(&ss, NULL);
  }
  sig_log_only = 1;
  sigset_t open;
  sigemptyset(&open);
  static const int faults[] = { SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE };
  for (unsigned i = 0; i < sizeof faults / sizeof *faults; i++) sigaddset(&open, faults[i]);
  pthread_sigmask(SIG_UNBLOCK, &open, NULL);
  LOGI("gpu: kgsl import thread %d: fault signals open on a %zu KiB stack of its own%s (diagnosis)", (int)syscall(SYS_gettid),
       size >> 10, stack == MAP_FAILED ? " (no stack: mmap failed)" : "");
}

// ---- frame_resume: restore a full kernel context --------------------------------------------------
void xh_arch_sigreturn(struct xh_cpu *, void *sigframe, uint64_t tpidr, uint64_t unused, uint32_t masked) __attribute__((noreturn));
static sigset_t vcpu_mask;            // the signal mask vCPU threads run with

void xh_cpu_frame_resume(xh_vcpu *v, const struct xh_frame *frame)
{
  // Linux's own signal return restores every register at once; build the frame it expects
  // (arch/arm64/kernel/signal.c: struct rt_sigframe = siginfo, ucontext) on the host stack.
  struct { siginfo_t info; ucontext_t uc; } __attribute__((aligned(16))) sf;
  // The frame is kernel memory (its stack): what is needed of it after the signals are blocked is read now, while a
  // page of it that a flush took can still fault and come back (mem.c).
  const uint32_t frame_masked = frame->irq_masked, frame_kind = frame->kind;
  memset(&sf.info, 0, sizeof sf.info);
  memset(&sf.uc, 0, offsetof(ucontext_t, uc_mcontext));
  sf.uc.uc_stack.ss_sp = v->sig_stack + 0x10000;
  sf.uc.uc_stack.ss_size = SIGSTACK_BLOCK - 0x10000;
  sf.uc.uc_stack.ss_flags = 0;
  memcpy(&sf.uc.uc_sigmask, &vcpu_mask, sizeof vcpu_mask);
  mcontext_t *mc = &sf.uc.uc_mcontext;
  mc->fault_address = 0;
  memcpy(mc->regs, frame->x, sizeof frame->x);
  mc->sp = frame->sp;
  mc->pc = frame->pc;
  mc->pstate = frame->pstate & 0xf0000000ull;
  struct fpsimd_context *fp = (struct fpsimd_context *)mc->__reserved;
  fp->head.magic = FPSIMD_MAGIC;
  fp->head.size = sizeof *fp;
  fp->fpsr = frame->fpsr;
  fp->fpcr = frame->fpcr;
  memcpy(fp->vregs, frame->v, sizeof frame->v);
  struct _aarch64_ctx *end = (struct _aarch64_ctx *)(fp + 1);
  end->magic = 0;
  end->size = 0;
  // From here to the signal return nothing may divert this context again.
  sigset_t all;
  sigfillset(&all);
  pthread_sigmask(SIG_SETMASK, &all, NULL);
  // An exception return with the line up takes the interrupt at once. Here: a kick to ourselves,
  // which stays pending until the signal return opens the mask, and then diverts the resumed
  // context into the interrupt upcall. Not after an interrupt upcall that acknowledged nothing (a
  // kernel with no handler for this CPU yet): that would only come straight back.
  if (!frame_masked && __atomic_load_n(&v->cpu.irq_pending, __ATOMIC_ACQUIRE) &&
      (frame_kind != XH_FRAME_IRQ || __atomic_load_n(&v->stat_acks, __ATOMIC_RELAXED) != v->acks_mark)) {
    v->stat_reraised++;
    syscall(SYS_tgkill, getpid(), v->tid, SIG_KICK);
  }
  xh_arch_sigreturn(&v->cpu, &sf, v->cpu.kernel_tpidr, 0, frame_masked);
}

// ---- threads ------------------------------------------------------------------------------------
static void *vcpu_main(void *arg)
{
  xh_vcpu *v = arg;
  self_vcpu = v;
  v->tid = (int)syscall(SYS_gettid);
  uint64_t tpidr, x18;
  __asm__("mrs %0, tpidr_el0" : "=r"(tpidr));
  __asm__("mov %0, x18" : "=r"(x18));
  v->cpu.host_tpidr = tpidr;
  v->cpu.host_x18 = x18;
  v->cpu.host_sp = (uint64_t)(uintptr_t)(v->host_stack + HOST_STACK);
  v->cpu.in_host = 1;
  v->cpu.irq_masked = 1;              // as a CPU leaves reset: DAIF masked
  *(struct xh_cpu **)v->sig_stack = &v->cpu;
  stack_t ss = { .ss_sp = v->sig_stack + 0x10000, .ss_size = SIGSTACK_BLOCK - 0x10000 };
  sigaltstack(&ss, NULL);
  static timer_t timers[XH_MAX_CPUS];
  struct sigevent ev = { .sigev_notify = SIGEV_THREAD_ID, .sigev_signo = SIG_TIMER };
  ev.sigev_notify_thread_id = v->tid;
  if (timer_create(CLOCK_MONOTONIC, &ev, &timers[v->cpu.index])) { LOGE("cpu%u: timer_create: %s", v->cpu.index, strerror(errno)); xh_stop(XH_HALT_PANIC, 0, "no timer"); return NULL; }
  v->timer = &timers[v->cpu.index];
  char name[16];
  snprintf(name, sizeof name, "xnu-cpu%u", v->cpu.index);
  pthread_setname_np(pthread_self(), name);
  xh_thread_register(name, true);
  if (xh_cpu_place) xh_cpu_place(0, v->cpu.index);
  pthread_sigmask(SIG_SETMASK, &vcpu_mask, NULL);
  uint64_t entry = v->entry, a0 = v->arg0, a1 = v->arg1, a2 = v->arg2;
  if (!entry) { entry = (uint64_t)(uintptr_t)g_upcalls.cpu_entry; a1 = a0; a0 = (uint64_t)(uintptr_t)&v->cpu; }
  LOGI("cpu%u: entering the kernel at 0x%llx", v->cpu.index, (unsigned long long)entry);
  v->started = true;
  xh_arch_enter(&v->cpu, entry, a0, a1, a2, (uint64_t)(uintptr_t)(v->boot_stack + BOOT_STACK));
}

int xh_cpu_init(unsigned ncpu)
{
  if (ncpu == 0 || ncpu > XH_MAX_CPUS) return -1;
  // One arena for all signal stacks, 1 MiB aligned, so xh_sig_entry finds the CPU from sp.
  size_t arena = SIGSTACK_BLOCK * (ncpu + 1);
  uint8_t *raw = mmap(NULL, arena, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  uint8_t *stacks = mmap(NULL, (BOOT_STACK + HOST_STACK) * ncpu, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (raw == MAP_FAILED || stacks == MAP_FAILED) return -1;
  uint8_t *aligned = (uint8_t *)(((uintptr_t)raw + SIGSTACK_BLOCK - 1) & ~(SIGSTACK_BLOCK - 1));
  xh_sig_arena[0] = (uint64_t)(uintptr_t)aligned;
  xh_sig_arena[1] = (uint64_t)(uintptr_t)aligned + SIGSTACK_BLOCK * ncpu;
  for (unsigned i = 0; i < ncpu; i++) {
    memset(&g_vcpu[i], 0, sizeof g_vcpu[i]);
    g_vcpu[i].cpu.index = i;
    g_vcpu[i].sig_stack = aligned + SIGSTACK_BLOCK * i;
    g_vcpu[i].boot_stack = stacks + (BOOT_STACK + HOST_STACK) * i;
    g_vcpu[i].host_stack = g_vcpu[i].boot_stack + BOOT_STACK;
  }
  g_ncpu = ncpu;

  // vCPU threads take the two interrupt signals and the synchronous traps; everything else
  // (SIGTERM, SIGINT, ...) is the main thread's.
  { const char *t = getenv("XNUHOST_TEST_HANDLER_FAULT"); test_handler_fault = t && *t == '1'; }
  sigfillset(&vcpu_mask);
  static const int open_signals[] = { SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE, SIGSYS, SIGABRT };
  for (unsigned i = 0; i < sizeof open_signals / sizeof *open_signals; i++) sigdelset(&vcpu_mask, open_signals[i]);
  sigdelset(&vcpu_mask, SIG_KICK);
  sigdelset(&vcpu_mask, SIG_TIMER);
  sigdelset(&vcpu_mask, SIG_DUMP);
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_sigaction = xh_sig_entry;
  sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
  sigfillset(&sa.sa_mask);
  static const int handled[] = { SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE };
  // The fault signals stay open in the handler (SA_NODEFER for their own): a fault inside it was delivered blocked, so with the
  // default action and no line; now xh_cpu_signal logs it (sig_depth) and ends the process as before.
  for (unsigned i = 0; i < sizeof handled / sizeof *handled; i++) sigdelset(&sa.sa_mask, handled[i]);
  struct sigaction fault_sa = sa;
  fault_sa.sa_flags |= SA_NODEFER;
  for (unsigned i = 0; i < sizeof handled / sizeof *handled; i++) sigaction(handled[i], &fault_sa, NULL);
  sigaction(SIG_KICK, &sa, NULL);
  sigaction(SIG_TIMER, &sa, NULL);
  sigaction(SIG_DUMP, &sa, NULL);
  return 0;
}

void xh_cpu_dump_all(void)
{
  // What a vCPU's wake depends on, read without its cooperation (it may be asleep in xh_cpu_idle): its line, mask,
  // timer, and the interrupts it took; then the controller's view (xh_gic_dump). Each vCPU's own registers and frames
  // follow from its SIG_DUMP.
  uint64_t now = xh_counter(), hz = g_info.timebase_hz ? g_info.timebase_hz : 1;
  for (unsigned i = 0; i < g_ncpu; i++) {
    const xh_vcpu *v = &g_vcpu[i];
    bool armed = __atomic_load_n(&v->timer_armed, __ATOMIC_ACQUIRE);
    uint64_t due = v->timer_deadline;
    long long us = !armed ? 0 : due >= now ? (long long)((due - now) * 1000000ull / hz) : -(long long)((now - due) * 1000000ull / hz);
    LOGI("cpu%u: %s, %s; line %u, masked %u, in a host call %u; timer %s %lld us; %llu interrupts, %llu acknowledged "
         "(%llu timer, %llu IPI), %llu re-raised", i, v->started ? "started" : "not started",
         __atomic_load_n(&v->idle, __ATOMIC_ACQUIRE) ? "idle" : "running", v->cpu.irq_pending, v->cpu.irq_masked,
         v->cpu.in_host, armed ? (due >= now ? "due in" : "overdue by") : "not armed", armed ? (us < 0 ? -us : us) : 0,
         (unsigned long long)v->stat_irqs, (unsigned long long)v->stat_acks, (unsigned long long)v->stat_timer,
         (unsigned long long)v->stat_sgi, (unsigned long long)v->stat_reraised);
  }
  xh_gic_dump();
  for (unsigned i = 0; i < g_ncpu; i++) if (g_vcpu[i].started) syscall(SYS_tgkill, getpid(), g_vcpu[i].tid, SIG_DUMP);
}

void xh_cpu_stall_tick(void)
{
  static xh_stall stalls[XH_MAX_CPUS];
  static uint64_t last;
  const uint64_t now = xh_counter(), hz = g_info.timebase_hz;
  if (!hz) return;
  if (last && now - last > 2 * hz) memset(stalls, 0, sizeof stalls);      // this thread did not run either (the process was stopped)
  last = now;
  for (unsigned i = 0; i < g_ncpu; i++) {
    xh_vcpu *v = &g_vcpu[i];
    const bool up = v->started && !xh_stopping() && !__atomic_load_n(&v->idle, __ATOMIC_ACQUIRE) && __atomic_load_n(&v->cpu.irq_pending, __ATOMIC_ACQUIRE);
    const uint64_t mark = __atomic_load_n(&v->stat_traps, __ATOMIC_RELAXED) + __atomic_load_n(&v->stat_irqs, __ATOMIC_RELAXED) +
                          __atomic_load_n(&v->stat_acks, __ATOMIC_RELAXED);
    const uint64_t since = stalls[i].since;
    const int step = xh_stall_step(&stalls[i], up, mark, now, hz);
    if (step == 2) LOGI("stall: cpu%u goes on after %llu s", i, (unsigned long long)((now - since) / hz));
    if (step != 1) continue;
    LOGE("stall: cpu%u has taken no interrupt for %llu s with its line up: in a host call %u, interrupts masked %u, "
         "%llu task traps, %llu acknowledged", i, (unsigned long long)((now - since) / hz), v->cpu.in_host, v->cpu.irq_masked,
         (unsigned long long)v->stat_traps, (unsigned long long)v->stat_acks);
    xh_task_stall_report(v);
    syscall(SYS_tgkill, getpid(), v->tid, SIG_DUMP);       // its registers and frames, when it can take a signal
  }
}

int xh_cpu_start(unsigned index, uint64_t entry, uint64_t a0, uint64_t a1, uint64_t a2)
{
  static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
  if (index >= g_ncpu) return -1;
  xh_vcpu *v = &g_vcpu[index];
  pthread_mutex_lock(&lock);
  if (v->thread) { pthread_mutex_unlock(&lock); return -2; }      // already on
  if (!entry && !g_upcalls.cpu_entry) { pthread_mutex_unlock(&lock); return -1; }
  v->entry = entry; v->arg0 = a0; v->arg1 = a1; v->arg2 = a2;
  // The new thread starts with every signal blocked and opens its own mask.
  sigset_t all, old;
  sigfillset(&all);
  pthread_sigmask(SIG_SETMASK, &all, &old);
  int rc = pthread_create(&v->thread, NULL, vcpu_main, v);
  pthread_sigmask(SIG_SETMASK, &old, NULL);
  pthread_mutex_unlock(&lock);
  return rc ? -1 : 0;
}

#else   // hosts that cannot run the kernel: unit-test builds

uint64_t xh_counter(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec; }
uint64_t xh_counter_hz(void) { return 1000000000ull; }
xh_vcpu *xh_cpu_self(void) { return NULL; }
bool xh_cpu_timer_due(unsigned index) { return index < g_ncpu && g_vcpu[index].timer_armed && xh_counter() >= g_vcpu[index].timer_deadline; }
bool xh_cpu_line(unsigned index, bool line) { if (index < g_ncpu) g_vcpu[index].cpu.irq_pending = line; return false; }
void xh_cpu_wake(unsigned index) { (void)index; }
void xh_cpu_test_kick_self(xh_vcpu *v) { (void)v; }
void xh_cpu_timer_set(xh_vcpu *v, uint64_t deadline) { v->timer_armed = deadline != UINT64_MAX; v->timer_deadline = deadline; }
void xh_cpu_idle(xh_vcpu *v) { (void)v; }
void xh_cpu_wait_kick(xh_vcpu *v) { (void)v; }
void xh_cpu_kick(unsigned index) { (void)index; }
void xh_lock_wait_tick(int ab_seconds) { (void)ab_seconds; }
int xh_cpu_init(unsigned ncpu) { g_ncpu = ncpu; for (unsigned i = 0; i < ncpu; i++) g_vcpu[i].cpu.index = i; return 0; }
void xh_cpu_dump_all(void) {}
void xh_cpu_stall_tick(void) {}
int xh_cpu_start(unsigned index, uint64_t entry, uint64_t a0, uint64_t a1, uint64_t a2) { (void)entry; (void)a0; (void)a1; (void)a2; if (index >= g_ncpu) return -1; if (g_vcpu[index].started) return -2; g_vcpu[index].started = true; return 0; }

#endif

// "kstack:" the lowest room a kernel stack had when a divert put its frame on it, over every vCPU (the engine's own check that the
// stack does not run out: the 2026-12-16/17 watch stops needed 16,496 bytes of 16,384). Each vCPU's thread writes its own fields;
// this reads them without a lock, so the pc and kind of a line may be one divert off the figure at worst.
void xh_kstack_log(void)
{
  const xh_vcpu *best = NULL;
  uint64_t n = 0, other = 0;
  for (unsigned i = 0; i < g_ncpu; i++) {
    const xh_vcpu *v = &g_vcpu[i];
    n += v->kstack_n; other += v->kstack_other;
    if (v->kstack_n && (!best || v->kstack_min < best->kstack_min)) best = v;
  }
  if (!best) { LOGI("kstack: no divert on a thread kernel stack yet (%llu on another sp)", (unsigned long long)other); return; }
  LOGI("kstack: lowest headroom %llu bytes at pc 0x%llx (divert kind %llu, cpu%u), of %llu diverts on a thread kernel stack, %llu on another sp",
       (unsigned long long)best->kstack_min, (unsigned long long)best->kstack_pc, (unsigned long long)best->kstack_kind, best->cpu.index,
       (unsigned long long)n, (unsigned long long)other);
}

void xh_kstack_tick(void)
{
  static uint64_t last;
  const uint64_t now = xh_counter();
  if (!last) last = now;
  if (xh_ticks_ns(now - last) < 60ull * 1000000000ull) return;
  last = now;
  xh_kstack_log();
}
