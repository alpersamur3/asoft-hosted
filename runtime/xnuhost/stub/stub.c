// SPDX-License-Identifier: MIT
// The stub: the only Linux code inside an iOS task process. Freestanding, position independent,
// linked into a flat blob (stub.ld) that xnuhost's task factory copies to the stub region.
// It does three things:
//   - xs_entry: turns a forked child into an empty address space with nothing but this region,
//     installs the signal handlers and the seccomp filter, and becomes the service thread;
//   - the service thread: carries out xnuhost's orders (map, unmap, protect, new thread);
//   - xs_handler: every system call, fault and forced stop of an iOS thread lands here as a signal;
//     it hands the register state to xnuhost through the thread's trap page and waits to be resumed.
// The design is gVisor's systrap platform and User-Mode Linux's skas mode; the code is new.
#include "stub_abi.h"
#define DEPAC_FREESTANDING
#include "../src/depac.c"          // depac_emulate: freestanding, no data (a pointer-authentication instruction the text fixup left)
#include "../src/x1.c"             // x1_emulate: the same
#include "../src/x1_island.c"      // x1_island_unwind: the same

// Every symbol is local to the blob: no GOT, so no absolute address that would need relocating.
#pragma GCC visibility push(hidden)

#define NR_futex 98
#define NR_exit 93
#define NR_exit_group 94
#define NR_sigaltstack 132
#define NR_rt_sigaction 134
#define NR_rt_sigreturn 139
#define NR_setresuid 147
#define NR_setresgid 149
#define NR_prctl 167
#define NR_getpid 172
#define NR_gettid 178
#define NR_munmap 215
#define NR_clone 220
#define NR_mmap 222
#define NR_mprotect 226
#define NR_seccomp 277

#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
#define PROT_RW 3
#define MAP_SHARED 1
#define MAP_PRIVATE 2
#define MAP_FIXED 0x10
#define MAP_ANONYMOUS 0x20
#define SIGILL 4
#define SIGTRAP 5
#define SIGBUS 7
#define SIGFPE 8
#define SIGSEGV 11
#define SIGSYS 31
#define SA_SIGINFO 4u
#define SA_NODEFER 0x40000000u
#define SA_RESTORER 0x04000000u
#define SA_ONSTACK 0x08000000u
#define CLONE_THREAD_FLAGS 0x00250f00u     // VM | FS | FILES | SIGHAND | THREAD | SYSVSEM | CHILD_CLEARTID
#define PR_SET_NO_NEW_PRIVS 38
#define PR_PAC_SET_ENABLED_KEYS 60
#define FPSIMD_MAGIC 0x46508001u
#define ESR_MAGIC 0x45535201u
#define SVE_MAGIC 0x53564501u

extern char __xs_start[];                  // the blob's first byte = the region's base

static inline __attribute__((always_inline)) long sys6(long nr, long a, long b, long c, long d, long e, long f)
{
  register long x8 __asm__("x8") = nr;
  register long x0 __asm__("x0") = a;
  register long x1 __asm__("x1") = b;
  register long x2 __asm__("x2") = c;
  register long x3 __asm__("x3") = d;
  register long x4 __asm__("x4") = e;
  register long x5 __asm__("x5") = f;
  __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory", "cc");
  return x0;
}
#define sys(nr, ...) sys6_(nr, ##__VA_ARGS__, 0, 0, 0, 0, 0, 0)
#define sys6_(nr, a, b, c, d, e, f, ...) sys6(nr, (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f))

static void wait_for(uint32_t *word)
{
  while (__atomic_load_n(word, __ATOMIC_ACQUIRE) == 0) sys(NR_futex, word, FUTEX_WAIT, 0, 0);
}

static void wake(uint32_t *word)
{
  __atomic_store_n(word, 1, __ATOMIC_RELEASE);
  sys(NR_futex, word, FUTEX_WAKE, 0x7fffffff);
}

static inline uint64_t counter(void) { uint64_t v; __asm__ volatile("isb\n mrs %0, cntvct_el0" : "=r"(v) : : "memory"); return v; }

// stub_abi.h, the hand-off: store `event` on the word, then wake the other side only if it said it sleeps.
static void post(uint32_t *word, uint32_t *sleeping, uint32_t event)
{
  __atomic_store_n(word, event, __ATOMIC_RELEASE);
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  if (__atomic_load_n(sleeping, __ATOMIC_RELAXED)) sys(NR_futex, word, FUTEX_WAKE, 0x7fffffff);
}

// Spins up to `ticks` for *word to become non-zero, then sleeps for it. Returns 1 if it slept.
static uint32_t await(uint32_t *word, uint32_t *sleeping, uint64_t ticks)
{
  if (__atomic_load_n(word, __ATOMIC_ACQUIRE)) return 0;
  if (ticks) {
    uint64_t began = counter();
    while (!__atomic_load_n(word, __ATOMIC_ACQUIRE)) {
      if (counter() - began > ticks) break;
      __asm__ volatile("yield");
    }
    if (__atomic_load_n(word, __ATOMIC_ACQUIRE)) return 0;
  }
  __atomic_store_n(sleeping, 1, __ATOMIC_RELAXED);
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  while (__atomic_load_n(word, __ATOMIC_ACQUIRE) == 0) sys(NR_futex, word, FUTEX_WAIT, 0, 0);
  __atomic_store_n(sleeping, 0, __ATOMIC_RELAXED);
  return 1;
}

// ---- the signal frame, as the arm64 kernel lays it out ------------------------------------------
struct k_siginfo { int signo, err, code, pad; uint64_t addr; uint32_t syscall, arch; };
struct k_sigcontext { uint64_t fault_address, regs[31], sp, pc, pstate; uint8_t reserved[4096] __attribute__((aligned(16))); };
struct k_ucontext { uint64_t flags, link; uint64_t ss_sp; int ss_flags, pad; uint64_t ss_size; uint8_t sigmask[128]; struct k_sigcontext mc; };
struct k_record { uint32_t magic, size; };

static uint8_t *find_record(struct k_sigcontext *mc, uint32_t magic)
{
  for (unsigned long at = 0; at + 8 <= sizeof mc->reserved;) {
    struct k_record *r = (struct k_record *)(mc->reserved + at);
    if (r->magic == magic) return (uint8_t *)r;
    if (r->magic == 0 || r->size < 8) break;
    at += r->size;
  }
  return 0;
}

void xs_handler(int signo, struct k_siginfo *info, struct k_ucontext *uc);
void xs_restorer(void);
static long mmap_under_limit(struct xs_config *config, unsigned long va, unsigned long size, unsigned long prot, unsigned long flags, long fd, unsigned long offset);
__asm__(".text\n.globl xs_restorer\n.type xs_restorer,%function\nxs_restorer:\n  mov x8, #139\n  svc #0\n");

// Every read of the thread's own memory from the handler goes through here. Another thread of the task, a queued unmap or map-trim
// may have taken the page since the trap, and the host's mappings are a TLB that need not have it at all; a plain load then faults
// inside the handler, which up to 0.1.9.3 had SIGSEGV masked: the whole task process died, and the kernel panicked at its next
// thread ("no task process or thread"). The handler now takes SIGSEGV and SIGBUS, and a fault at one of the four loads below goes on
// at xs_try_fail with the fault's si_code: 0 = read, else SEGV_MAPERR (1, no mapping) or another (mapped, not readable).
long xs_try_load(uint64_t addr, uint64_t *value, unsigned long size);
extern char xs_try_begin[], xs_try_end[], xs_try_fail[], __xs_end[];
__asm__(".text\n.globl xs_try_load\n.hidden xs_try_load\n.type xs_try_load,%function\n"
        "xs_try_load:\n"
        "  cmp x2, #4\n  b.eq 4f\n  cmp x2, #8\n  b.eq 8f\n  cmp x2, #2\n  b.eq 2f\n"
        ".globl xs_try_begin\n.hidden xs_try_begin\nxs_try_begin:\n"
        "  ldrb w3, [x0]\n  b 9f\n"
        "2: ldrh w3, [x0]\n  b 9f\n"
        "4: ldr w3, [x0]\n  b 9f\n"
        "8: ldr x3, [x0]\n"
        ".globl xs_try_end\n.hidden xs_try_end\nxs_try_end:\n"
        "9: str x3, [x1]\n  mov x0, #0\n"
        ".globl xs_try_fail\n.hidden xs_try_fail\nxs_try_fail:\n  ret\n");
#define XS_SEGV_MAPERR 1

struct xs_depac_fault { uint64_t far; long why; };
static bool xs_depac_load(uint64_t addr, unsigned size, uint64_t *v, void *ctx)
{
  struct xs_depac_fault *fault = ctx;
  const long why = xs_try_load(addr, v, size);
  if (why) { fault->far = addr; fault->why = why; }
  return !why;
}

// x1 without depac (x1.h): the handler runs on the guest's own thread, with its keys and their enable bits, so pacia here is
// the guest's pacia. Only called when the CPU has PAC (config->pac). No aut* that could fail is executed (FPAC would fault inside
// the handler, every signal masked): a value is authentic when stripping it and signing it again gives it back. With the key
// disabled pacia returns its input, so a plain pointer passes, as autia would let it.
static uint64_t xs_pac_sign(bool key_b, uint64_t value, uint64_t modifier)
{
  if (key_b) __asm__ volatile(".arch_extension pauth\n pacib %0, %1" : "+r"(value) : "r"(modifier));
  else __asm__ volatile(".arch_extension pauth\n pacia %0, %1" : "+r"(value) : "r"(modifier));
  return value;
}

static bool xs_pac_auth(bool key_b, uint64_t value, uint64_t modifier, uint64_t *out)
{
  uint64_t plain = value;
  __asm__ volatile(".arch_extension pauth\n xpaci %0" : "+r"(plain));
  if (xs_pac_sign(key_b, plain, modifier) != value) return false;
  *out = plain;
  return true;
}

// asoft-cache-file: a fault on a clean page of the dyld shared cache (stub_abi.h). True: the page and its neighbours are mapped from the
// image and the instruction runs again; nobody else was asked. False: the kernel's fault, as before.
// After an unmap of everything (map-trim, ENOMEM): the pieces are mapped whole again. A smaller unmap leaves the bits: what it took of a
// piece is either not granted any more or a hole that a small map fills.
static void cache_forget(struct xs_config *config)
{
  if (config->cache_fd < 0) return;
  struct xs_cache_task *c = &((struct xs_service_page *)(config->base + XS_SERVICE_OFF))->cache;
  for (unsigned i = 0; i < XS_CACHE_PIECES / 64; i++) __atomic_store_n(&c->mapped[i], 0, __ATOMIC_RELAXED);
}

static bool cache_fault(struct xs_config *config, struct k_sigcontext *mc, uint64_t far)
{
  const struct xs_cache_table *t = (const struct xs_cache_table *)(config->base + XS_CACHE_OFF);
  struct xs_cache_task *c = &((struct xs_service_page *)(config->base + XS_SERVICE_OFF))->cache;
  struct xs_cache_map m;
  uint64_t esr = 0;
  uint8_t *record = find_record(mc, ESR_MAGIC);
  if (record) xs_copy_state(&esr, record + 8, 8);
  __atomic_add_fetch(&c->busy, 1, __ATOMIC_SEQ_CST);        // before granted is read: see struct xs_cache_task
  int why = xs_cache_look(t, c, far, xs_fault_access(esr, far, mc->pc), &m);
  if (why == XS_CACHE_HIT) {
    long r = -12;
    if (__atomic_load_n(&c->test_enomem, __ATOMIC_RELAXED)) __atomic_sub_fetch(&c->test_enomem, 1, __ATOMIC_RELAXED);
    else r = sys(NR_mmap, m.va, m.size, m.prot, MAP_PRIVATE | MAP_FIXED, config->cache_fd, m.offset);
    if (r == -12) {                                          // vm.max_map_count: as mmap_under_limit
      sys(NR_munmap, 0, config->base);
      cache_forget(config);
      __atomic_add_fetch(&c->dropped, 1, __ATOMIC_RELAXED);
      r = sys(NR_mmap, m.va, m.size, m.prot, MAP_PRIVATE | MAP_FIXED, config->cache_fd, m.offset);
    }
    if (r < 0) why = XS_MISS_MMAP;
    else for (uint32_t i = m.first; i <= m.last; i++) __atomic_fetch_or(&c->mapped[i / 64], 1ull << (i % 64), __ATOMIC_RELAXED);
  }
  __atomic_sub_fetch(&c->busy, 1, __ATOMIC_SEQ_CST);
  if (why == XS_CACHE_HIT) {
    __atomic_add_fetch(&c->served, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&c->maps, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&c->map_pages, m.size / 4096, __ATOMIC_RELAXED);
    return true;
  }
  if (why != XS_CACHE_OUTSIDE) __atomic_add_fetch(&c->miss[why], 1, __ATOMIC_RELAXED);
  return false;
}

// ---- CSSC islands (src/x1_table.h) ---------------------------------------------------------------
static inline __attribute__((always_inline)) struct xs_service_page *service_page(void) { return (struct xs_service_page *)(__xs_start + XS_SERVICE_OFF); }

// The run of islands pc is in, with the slide of the task's shared cache; 0: none.
static const struct xs_island_region *island_region(const struct xs_config *config, uint64_t pc, uint64_t *slide)
{
  if (!config->nregions) return 0;
  const uint64_t s = __atomic_load_n(&service_page()->x1_slide, __ATOMIC_ACQUIRE);
  if (!(s & 1)) return 0;
  *slide = s & ~1ull;
  const uint64_t at = pc - *slide;
  for (uint32_t i = 0; i < config->nregions && i < XS_ISLAND_REGIONS; i++)
    if (at - config->regions[i].va < config->regions[i].size) return &config->regions[i];
  return 0;
}

static void island_map(struct xs_config *config, const struct xs_island_region *r, uint64_t slide)
{
  const long rc = mmap_under_limit(config, r->va + slide, r->size, 5 /* read, execute */, MAP_SHARED | MAP_FIXED, config->islands_fd, r->offset);
  if (rc < 0) sys(NR_exit_group, XS_EXIT_ISLANDS);
  service_page()->island_maps++;
}

// A thread stopped in an island goes back to its CSSC word, or to the word after it (x1_island.h): the kernel never sees an island.
static void island_leave(struct xs_config *config, struct k_sigcontext *mc)
{
  uint64_t slide;
  const struct xs_island_region *r = island_region(config, mc->pc, &slide);
  if (!r) return;
  uint32_t words[X1_ISLAND_MAX];
  unsigned n = 0;
  for (bool mapped = false; n < X1_ISLAND_MAX && mc->pc + 4 * n < r->va + slide + r->size;) {
    uint64_t w;
    if (!xs_try_load(mc->pc + 4 * n, &w, 4)) words[n++] = (uint32_t)w;
    else if (mapped) break;
    else { island_map(config, r, slide); mapped = true; }        // stopped at its first fetch, or the mapping went since
  }
  x1_island_unwind(words, n, mc->regs, &mc->pc);
}

static inline __attribute__((always_inline)) void x1_count(uint64_t pc, uint32_t word)
{
  struct xs_service_page *sp = service_page();
  sp->x1_emulated++;
  struct xs_x1_site *site = &sp->x1_sites[(pc >> 2 ^ pc >> 9) % XS_X1_SITES];
  if (site->pc == pc) site->count++;
  else if (site->count) site->count--;
  else { site->pc = pc; site->word = word; site->count = 1; }
}

void xs_handler(int signo, struct k_siginfo *info, struct k_ucontext *uc)
{
  // The handler runs on the thread's own signal stack, which is inside its area.
  struct xs_trap_page *tp = (struct xs_trap_page *)((unsigned long)__builtin_frame_address(0) & ~(XS_AREA_SIZE - 1));
  struct xs_config *config = (struct xs_config *)(__xs_start + XS_CONFIG_OFF);
  struct k_sigcontext *mc = &uc->mc;
  struct xh_user_state *st = &tp->state;
  struct xh_trap *trap = &tp->trap;

  // A fault of the handler itself, first of all (the trap page is the outer handler's, not to be touched).
  if (signo == SIGSEGV || signo == SIGBUS) {
    const uint64_t at = mc->pc;
    if (at >= (uint64_t)xs_try_begin && at < (uint64_t)xs_try_end) {
      mc->regs[0] = info->code > 0 ? (uint64_t)info->code : XS_SEGV_MAPERR;
      mc->pc = (uint64_t)xs_try_fail;
      return;
    }
    if (at >= (uint64_t)__xs_start && at < (uint64_t)__xs_end) sys(NR_exit_group, XS_EXIT_STUB_FAULT);   // a bug of the stub: said by name
    // The first branch into a run of islands, or the first since the task's mappings were dropped: mapped here, the kernel never hears of it.
    uint64_t slide;
    const struct xs_island_region *r;
    if (config->nregions && info->addr == at && (r = island_region(config, at, &slide))) { island_map(config, r, slide); return; }
  }
  tp->in_handler = (uint32_t)signo;          // for xnuhost's line when the process dies here (task.c)
  struct xs_depac_fault depac_fault = { 0 };

  if (config->cache_fd >= 0 && signo == SIGSEGV && info->code == XS_SEGV_MAPERR && tp->booted && cache_fault(config, mc, info->addr)) {
    tp->in_handler = 0;
    return;
  }
  if (signo == SIGILL && (config->depac || config->x1) && tp->booted) {
    // A pointer-authentication instruction on a CPU without PAC that the page's rewrite could not turn into a plain one (an ldraa with an
    // offset a plain load cannot reach, code a JIT wrote): done here, the thread goes on at the next instruction, the kernel never hears of it.
    // x1=on: the same for the arm64e.x1 instructions (every CSSC one comes here); without depac a PAuth_LR one signs or checks for real.
    uint64_t word = 0, pc = mc->pc;
    if (!xs_try_load(pc, &word, 4)) {
      // In the signal frame itself: sp comes right after x0-x30, and x1_emulate changes nothing when it says no.
      _Static_assert(__builtin_offsetof(struct k_sigcontext, sp) == __builtin_offsetof(struct k_sigcontext, regs) + 31 * 8, "x[31] is sp");
      uint64_t *frame = (uint64_t *)((uint8_t *)mc + __builtin_offsetof(struct k_sigcontext, regs));
      if (config->x1 && x1_emulate((uint32_t)word, config->depac, config->pac ? xs_pac_sign : 0, config->pac ? xs_pac_auth : 0, frame, &mc->pc)) {
        x1_count(pc, (uint32_t)word);
        tp->in_handler = 0;
        return;
      }
      if (config->depac) {
        uint64_t x[32];
        xs_copy_state(x, frame, sizeof x);
        if (depac_emulate((uint32_t)word, x, &pc, xs_depac_load, &depac_fault)) {
          xs_copy_state(frame, x, sizeof x);
          mc->pc = pc;
          tp->in_handler = 0;
          return;
        }
      }
    }
  }
  tp->t_enter = counter();
  if (config->nregions && signo != SIGSYS && tp->booted) island_leave(config, mc);
  xs_copy_state(st->x, mc->regs, sizeof st->x);
  st->sp = mc->sp;
  st->pc = mc->pc;
  st->pstate = mc->pstate;
  __asm__ volatile("mrs %0, tpidr_el0" : "=r"(st->tsd));
  uint8_t *fp = find_record(mc, FPSIMD_MAGIC);
  if (fp) {
    xs_copy_state(&st->fpsr, fp + 8, 4);
    xs_copy_state(&st->fpcr, fp + 12, 4);
    xs_copy_state(st->v, fp + 16, sizeof st->v);
  }
  uint8_t *esr = find_record(mc, ESR_MAGIC);
  trap->signo = (uint32_t)signo;
  trap->esr = 0;
  if (esr) xs_copy_state(&trap->esr, esr + 8, 8);
  trap->far = 0;
  trap->svc = trap->access = trap->insn = trap->exit_status = 0;

  if (!tp->booted) {
    tp->booted = 1;
    trap->kind = XH_TRAP_BOOT;
  } else if (signo == SIGSYS) {
    trap->kind = XH_TRAP_SYSCALL;
    trap->far = st->pc - 4;
    // SIGSYS is an svc's and nothing else's; if the page went since, iOS's is #0x80 (the only one its code has).
    uint64_t word = 0;
    trap->insn = xs_try_load(st->pc - 4, &word, 4) ? 0xd4001001u : (uint32_t)word;
    if ((trap->insn & 0xffe0001f) == 0xd4000001) trap->svc = (trap->insn >> 5) & 0xffff;
  } else if (signo == SIGSEGV || signo == SIGBUS) {
    trap->kind = XH_TRAP_FAULT;
    trap->far = info->addr;
    trap->access = xs_fault_access(trap->esr, info->addr, st->pc);
  } else if (signo == SIGILL && depac_fault.why) {
    // The load of an emulated pointer-authentication instruction: the fault the CPU would have taken there. The kernel
    // fills the page (or raises the exception) and the instruction runs again.
    trap->kind = XH_TRAP_FAULT;
    trap->far = depac_fault.far;
    trap->access = XH_PROT_READ;
    trap->esr = 0;
  } else if (signo == SIGILL) {
    trap->kind = XH_TRAP_ILLEGAL;
    trap->far = st->pc;
    uint64_t word = 0;
    const long why = xs_try_load(st->pc, &word, 4);
    trap->insn = why ? 0 : (uint32_t)word;
    if (why == XS_SEGV_MAPERR) {      // the page went: a fetch fault, and the instruction traps again once it is back
      trap->kind = XH_TRAP_FAULT;
      trap->access = XH_PROT_EXEC;
      trap->esr = 0;
    }
  } else if (signo == SIGTRAP) {
    trap->kind = XH_TRAP_BRK;
    trap->far = st->pc;
    // Linux's SIGTRAP carries no syndrome of its own: its esr_context is the task's last fault's (cpu.c says
    // why), which the kernel would report as that fault. The instruction gives the kernel the brk's immediate.
    trap->esr = 0;
    uint64_t word = 0;          // unreadable: 0, and the kernel reads it itself (hosted_user_brk_immediate)
    trap->insn = xs_try_load(st->pc, &word, 4) ? 0 : (uint32_t)word;
  } else if (signo == SIGFPE) {
    trap->kind = XH_TRAP_FPE;
    trap->far = st->pc;
  } else if (signo == (int)config->kick_signal) {
    trap->kind = XH_TRAP_INTERRUPT;
  } else {
    trap->kind = XH_TRAP_ILLEGAL;
  }

  __atomic_store_n(&tp->to_task, 0, __ATOMIC_RELEASE);
  tp->in_handler = 0;
  if (trap->kind == XH_TRAP_BOOT) wake(&tp->to_host);      // thread_create waits for this one in a timed futex (stores 1: XS_HOST_TRAPPED)
  else post(&tp->to_host, &tp->host_sleeping, XS_HOST_TRAPPED);
  tp->slept = await(&tp->to_task, &tp->task_sleeping, tp->spin_ticks);
  tp->t_woken = counter();
  if (tp->command == XS_EXIT) sys(NR_exit, 0);

  // Maps, and unmaps given while none of the task's threads ran, that the kernel gave for this task since its last
  // order (task.c, map-defer): carried out here, in their order, before the thread runs again, while xnuhost holds the
  // task's order lock; then XS_HOST_OPS_ACK is published on to_host, so a host FUTEX_WAIT cannot miss it.
  uint32_t nops = tp->nops;
  if (nops) {
    struct xs_op *ops = (struct xs_op *)((uint8_t *)tp + XS_OPS_OFF);
    for (uint32_t i = 0; i < nops && i < XS_THREAD_OPS; i++) {
      long r = ops[i].op == XS_OP_MAP ? mmap_under_limit(config, ops[i].va, ops[i].size, ops[i].prot & 7, MAP_SHARED | MAP_FIXED, config->ram_fd, ops[i].offset) :
               ops[i].op == XS_OP_UNMAP ? sys(NR_munmap, ops[i].va, ops[i].size) : -38;
      if (r == -12 && ops[i].op == XS_OP_UNMAP) { r = sys(NR_munmap, 0, config->base); cache_forget(config); }   // cutting a mapping in two needed one more
      else if (ops[i].op == XS_OP_UNMAP && ops[i].size >= XS_CACHE_SPAN) cache_forget(config);
      ops[i].result = r > 0 ? 0 : r;
    }
    tp->nops = 0;
    __atomic_store_n(&tp->ops_done, 1, __ATOMIC_RELEASE);
    post(&tp->to_host, &tp->host_sleeping, XS_HOST_OPS_ACK);
  }

  if (tp->pac_set) {
    tp->pac_set = 0;
    sys(NR_prctl, PR_PAC_SET_ENABLED_KEYS, 0xf, tp->pac_enabled & 0xf, 0, 0);
  }
  xs_copy_state(mc->regs, st->x, sizeof st->x);
  mc->sp = st->sp;
  mc->pc = st->pc;
  mc->pstate = st->pstate & 0xf0000000ull;        // NZCV; EL0t, interrupts unmasked
  if (fp) {
    xs_copy_state(fp + 8, &st->fpsr, 4);
    xs_copy_state(fp + 12, &st->fpcr, 4);
    xs_copy_state(fp + 16, st->v, sizeof st->v);
  }
  // A thread with live SVE state (none of iOS's code has any, but the host's may) is restored from
  // the SVE record instead: V[n] is the low 128 bits of Z[n]. Record: head, u16 vl, ..., then Z0..Z31.
  uint8_t *sve = find_record(mc, SVE_MAGIC);
  if (sve) {
    uint32_t size = ((struct k_record *)sve)->size, vl = *(uint16_t *)(sve + 8);
    if (vl >= 16 && size >= 16 + 32 * vl)
      for (unsigned n = 0; n < 32; n++) xs_copy_state(sve + 16 + n * vl, &st->v[n], 16);
  }
  __asm__ volatile("msr tpidr_el0, %0" : : "r"(st->tsd));
}

// ---- threads ------------------------------------------------------------------------------------
// A new thread starts here on its own signal stack: it registers that stack and stops with a
// breakpoint, which the handler reports as XH_TRAP_BOOT. It never comes back from the handler:
// xnuhost replaces its whole register state.
__attribute__((noreturn)) void xs_thread_start(struct xs_trap_page *tp);
void xs_thread_start(struct xs_trap_page *tp)
{
  struct { uint64_t sp; int flags, pad; uint64_t size; } stack = { (uint64_t)tp + XS_SIGSTACK_OFF, 0, 0, XS_SIGSTACK_SIZE };
  sys(NR_sigaltstack, &stack, 0);
  __atomic_store_n(&tp->tid, (uint32_t)sys(NR_gettid), __ATOMIC_RELEASE);
  __asm__ volatile("brk #0xf00");
  for (;;) sys(NR_exit, 1);
}

long xs_clone(unsigned long flags, unsigned long stack, uint32_t *tid, struct xs_trap_page *tp);
__asm__(".text\n.globl xs_clone\n.type xs_clone,%function\n"
        "xs_clone:\n"
        "  mov x9, x3\n"                  // the child's argument survives in a register
        "  mov x4, x2\n"                  // ctid (arm64 order: flags, stack, ptid, tls, ctid)
        "  mov x3, #0\n"
        "  mov x8, #220\n"
        "  svc #0\n"
        "  cbz x0, 1f\n"
        "  ret\n"
        "1:\n"
        "  mov x29, #0\n"
        "  mov x30, #0\n"
        "  mov x0, x9\n"
        "  b xs_thread_start\n");

// vm.max_map_count (65530 unless root raised it; 2026-12-10). The task's maps are single pages of the RAM memfd, a
// Linux mapping each: a task that touched 250 MB had 70,926 of them three minutes into a start, its next mmap and its
// next thread failed with ENOMEM, and the kernel panicked (A#652-#659). The mappings below the region are only a TLB of
// the kernel's page tables (task.c, map-trim): at ENOMEM all of them go, in one munmap that cuts no mapping in two and
// so needs no mapping more, and the call is made again. What the task touches next faults and the kernel fills it.
static long mmap_under_limit(struct xs_config *config, unsigned long va, unsigned long size, unsigned long prot, unsigned long flags, long fd, unsigned long offset)
{
  long r = sys(NR_mmap, va, size, prot, flags, fd, offset);
  if (r == -12) {
    sys(NR_munmap, 0, config->base);
    cache_forget(config);
    r = sys(NR_mmap, va, size, prot, flags, fd, offset);
  }
  return r;
}

static long new_thread(struct xs_config *config, uint64_t index, uint64_t offset)
{
  if (index >= XS_MAX_THREADS) return -22;
  unsigned long area = config->base + XS_THREADS_OFF + index * XS_AREA_SIZE;
  long r = mmap_under_limit(config, area, XS_SLOT_SIZE, PROT_RW, MAP_SHARED | MAP_FIXED, config->trap_fd, offset);
  if (r < 0) return r;
  r = mmap_under_limit(config, area + XS_SIGSTACK_OFF, XS_SIGSTACK_SIZE, PROT_RW, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  if (r < 0) return r;
  struct xs_trap_page *tp = (struct xs_trap_page *)area;
  r = xs_clone(CLONE_THREAD_FLAGS, area + XS_SIGSTACK_OFF + XS_SIGSTACK_SIZE, &tp->tid, tp);
  return r < 0 ? r : 0;
}

// ---- the service thread -------------------------------------------------------------------------
static __attribute__((noreturn)) void service(struct xs_config *config, struct xs_service_page *sp)
{
  for (;;) {
    wait_for(&sp->request);
    for (uint32_t i = 0; i < sp->count && i < XS_OPS_MAX; i++) {
      struct xs_op *op = &sp->ops[i];
      if (op->op == XS_OP_MAP)
        op->result = mmap_under_limit(config, op->va, op->size, op->prot & 7, MAP_SHARED | MAP_FIXED, config->ram_fd, op->offset);
      else if (op->op == XS_OP_UNMAP) {
        op->result = sys(NR_munmap, op->va, op->size);
        if (op->result == -12) { op->result = sys(NR_munmap, 0, config->base); cache_forget(config); }   // cutting a mapping in two needed one more
        else if (op->size >= XS_CACHE_SPAN) cache_forget(config);
      }
      else if (op->op == XS_OP_PROTECT) {
        op->result = sys(NR_mprotect, op->va, op->size, op->prot & 7);
        // Cutting a mapping needs one more: at the limit the old, wider access would stay. All of them go (a TLB), and
        // the next touch is filled with what the kernel's page tables say now.
        if (op->result == -12) op->result = sys(NR_munmap, 0, config->base);
      }
      else if (op->op == XS_OP_CLONE) op->result = new_thread(config, op->va, op->offset);
      else if (op->op == XS_OP_EXIT) sys(NR_exit_group, 0);
      else op->result = -38;
      if (op->op == XS_OP_MAP && op->result > 0) op->result = 0;
    }
    __atomic_store_n(&sp->request, 0, __ATOMIC_RELEASE);
    wake(&sp->done);
  }
}

__attribute__((noreturn)) void xs_main(void);
void xs_main(void)
{
  struct xs_config *config = (struct xs_config *)(__xs_start + XS_CONFIG_OFF);
  unsigned long base = config->base, end = base + XS_REGION_SIZE;

  // Everything the child inherited from the factory goes: the task's address space is XNU's to fill.
  sys(NR_munmap, 0, base);
  static const unsigned char top_bits[] = { 52, 48, 47, 42, 39, 36 };
  for (unsigned i = 0; i < sizeof top_bits; i++) {
    unsigned long top = 1ul << top_bits[i];
    if (top > end && sys(NR_munmap, end, top - end) == 0) break;
  }

  struct xs_service_page *sp = (struct xs_service_page *)(base + XS_SERVICE_OFF);
  long r = sys(NR_mmap, sp, XS_SLOT_SIZE, PROT_RW, MAP_SHARED | MAP_FIXED, config->trap_fd, (uint64_t)config->service_slot * XS_SLOT_SIZE);
  if (r < 0) sys(NR_exit_group, 70);

  struct { void (*handler)(int, struct k_siginfo *, struct k_ucontext *); unsigned long flags; void (*restorer)(void); uint64_t mask; } action;
  action.handler = xs_handler;
  action.flags = SA_SIGINFO | SA_ONSTACK | SA_RESTORER | SA_NODEFER;   // SIGSEGV's and SIGBUS's own handler too
  action.restorer = xs_restorer;
  // No nesting: a second signal waits for sigreturn. Except SIGSEGV and SIGBUS: blocked, a fault of the handler ends the process.
  action.mask = ~0ull & ~(1ull << (SIGSEGV - 1) | 1ull << (SIGBUS - 1));
  const int signals[7] = { SIGSYS, SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE, (int)config->kick_signal };
  for (unsigned i = 0; i < 7 && r >= 0; i++) r = sys(NR_rt_sigaction, signals[i], &action, 0, 8);
  if (r >= 0 && config->uid >= 0) {
    r = sys(NR_setresgid, config->uid, config->uid, config->uid);
    if (r >= 0) r = sys(NR_setresuid, config->uid, config->uid, config->uid);
  }
  if (r >= 0 && config->filter_length) {
    struct { uint16_t length; struct xs_filter_insn *filter; } program = { (uint16_t)config->filter_length, config->filter };
    r = sys(NR_prctl, PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    if (r >= 0) r = sys(NR_seccomp, 1 /* SECCOMP_SET_MODE_FILTER */, 0, &program);
  }
  sp->pid = (int32_t)sys(NR_getpid);
  sp->setup_error = r < 0 ? (int32_t)r : 0;
  wake(&sp->ready);
  if (r < 0) sys(NR_exit_group, 71);
  service(config, sp);
}

// The blob's first instruction: move to the service thread's stack and go.
__asm__(".section .text.entry,\"ax\"\n.globl xs_entry\n.type xs_entry,%function\n"
        "xs_entry:\n"
        "  adr x9, xs_entry\n"            // = the region's base
        "  mov x10, #0x30000\n"           // XS_BOOTSTACK_OFF + XS_BOOTSTACK_SIZE
        "  add sp, x9, x10\n"
        "  mov x29, #0\n"
        "  mov x30, #0\n"
        "  b xs_main\n");
