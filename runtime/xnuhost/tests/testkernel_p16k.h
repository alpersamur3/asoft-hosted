// 16 KiB VM pages over 4 KiB table entries, tried in the test kernel (part of testkernel.c, which includes this file).
//   boot argument testkernel-fill16     the correctness checks and the mapping limit
//   boot argument testkernel-costs16    faults, task_maps and time of 4 KiB against 16 KiB fills
// The test kernel plays XNU's part the way the hosted pmap does (osfmk/arm64/hosted/hosted_pmap.h): a table of 4 KiB entries is the truth, a
// fault is filled from it (as_fill = hosted_user_fill), a change of entries is followed by a flush that unmaps them (as_flush =
// hosted_tlb_flush_region), and both take the address space's TLB word. How far a fill goes is xnuhost/fill_run.h, the text the kernel uses.
#include "xnuhost/fill_run.h"

#define F16_AF 8ull                              // the entry's reference bit; the protection is in bits 0..2
#define F16_RW (XH_PROT_READ | XH_PROT_WRITE)
#define F16_POISON 0xdeadbeefdeadbeefull
#ifndef F16_MUTATE
#define F16_MUTATE 0                             // 1, 2, 3: a wrong kernel, to see the checks fail (never in a delivered build)
#endif

struct as {
  uint64_t task, thread, base, n;                // n: 4 KiB entries from base
  uint64_t *pte;
  uint64_t vmpage;                               // XNU's page: 0x1000 or 0x4000
  uint64_t span;                                 // how far a fill may go: 0x1000 or 0x4000
  bool around;                                   // 0046 oneios-fault-around=4: the window's other entries, each its own task_map
  bool demand;                                   // a page with no frame gets one at its first fault (vm_fault's zero fill)
  uint32_t word;                                 // the pmap's TLB word
  uint64_t faults, maps, unmaps;
};
static uint64_t f16_pool, f16_code_pa, f16_next;
#define F16_POOL (32ull << 20)
#define F16_CODE 0x100000000ull
#define F16_DATA 0x200000000ull

// Frames are handed out scattered, as XNU's free list gives them (99.95 % of the shared cache's neighbours are not neighbours in RAM): an odd
// multiplier permutes the pool, and no two frames in a row are neighbours.
static uint64_t f16_frame(uint64_t size) { const uint64_t n = F16_POOL / size; return f16_pool + (f16_next++ * 0x9e3779b1ull & (n - 1)) * size; }
static volatile uint64_t *f16_at(uint64_t pa) { return (volatile uint64_t *)(uintptr_t)kva(pa); }

static void as_word_lock(struct as *a) { while (__atomic_exchange_n(&a->word, 1, __ATOMIC_ACQUIRE)) __asm__ volatile("yield"); }
static void as_word_unlock(struct as *a) { __atomic_store_n(&a->word, 0, __ATOMIC_RELEASE); }

static xh_fill_entry as_walk(void *ctx, uint64_t va)
{
  const struct as *a = ctx;
  const uint64_t i = (va - a->base) >> 12;
  if (va < a->base || i >= a->n) return (xh_fill_entry){ 0, 0 };
  const uint64_t e = __atomic_load_n(&a->pte[i], __ATOMIC_ACQUIRE);
  return (xh_fill_entry){ e & ~0xfffull, e & F16_AF ? (uint32_t)(e & 7) : 0 };
}

static bool as_fill(struct as *a, struct xh_cpu *cpu, uint64_t va, uint32_t access)
{
  va &= ~0xfffull;
#if F16_MUTATE != 3                                    // 3: the entries are read outside the lock the flush waits for
  as_word_lock(a);
#endif
  xh_fill_range r = xh_fill_run(as_walk, a, va, access, a->span, H->info->user_va_limit);
#if F16_MUTATE == 3
  for (uint64_t t = now(); now() - t < H->info->timebase_hz / 20000;) {}
  as_word_lock(a);
#endif
#if F16_MUTATE == 1                                    // ignores the parts' own protection and frames
  if (r.size && a->span == 0x4000) { r.pa -= r.va & 0x3fff; r.va &= ~0x3fffull; r.size = 0x4000; }
#endif
  bool ok = r.size && H->task_map(cpu, a->task, r.va, r.size, r.prot, r.pa) == 0;
  if (ok) a->maps++;
  if (ok && a->around)
    for (uint64_t at = va & ~0x3fffull; at < (va & ~0x3fffull) + 0x4000; at += 0x1000) {
      const xh_fill_entry e = as_walk(a, at);
      if (at != va && e.prot && H->task_map(cpu, a->task, at, 0x1000, e.prot, e.pa) == 0) a->maps++;
    }
  as_word_unlock(a);
  return ok;
}

static void as_flush(struct as *a, struct xh_cpu *cpu, uint64_t va, uint64_t size)
{
  as_word_lock(a);
#if F16_MUTATE == 2                                    // a flush of one entry where four changed
  size = 0x1000;
#endif
  H->task_unmap(cpu, a->task, va, size);
  a->unmaps++;
  as_word_unlock(a);
}

// XNU's write_pte_fast: one VM page's entries, one after the other (0 = none).
static void as_enter(struct as *a, uint64_t va, uint64_t size, uint64_t pa, uint64_t bits)
{
  for (uint64_t at = 0; at < size; at += 0x1000)
    __atomic_store_n(&a->pte[(va + at - a->base) >> 12], bits ? (pa + at) | bits : 0, __ATOMIC_RELEASE);
}

// The kernel's answer to a fault: true when the thread may run again.
static bool as_fault(struct as *a, struct xh_cpu *cpu, uint64_t far, uint32_t access)
{
  if (as_fill(a, cpu, far, access)) { a->faults++; return true; }
  const uint64_t va = far & ~(a->vmpage - 1);
  if (!a->demand || far < a->base || (va - a->base) >> 12 >= a->n || a->pte[(va - a->base) >> 12]) return false;
  as_enter(a, va, a->vmpage, f16_frame(a->vmpage), F16_RW | F16_AF);
  a->faults++;
  return as_fill(a, cpu, far, access);
}

// Runs the address space's thread until something the kernel does not resolve. `want`: the access the code makes (qemu-user reports none).
static int as_run(struct as *a, struct xh_cpu *cpu, struct xh_user_state *st, uint32_t want, struct xh_trap *trap, const volatile uint32_t *stop)
{
  for (;;) {
    if (H->thread_run(cpu, a->thread, st, trap)) return -1;
    if (trap->kind == XH_TRAP_INTERRUPT) { irq_upcall(cpu, NULL); if (stop && __atomic_load_n(stop, __ATOMIC_ACQUIRE)) return XH_TRAP_INTERRUPT; continue; }
    if (trap->kind != XH_TRAP_FAULT || !as_fault(a, cpu, trap->far, trap->access ? trap->access : want)) return (int)trap->kind;
  }
}

static bool as_make(struct as *a, uint64_t n, uint64_t *pte, uint64_t vmpage, uint64_t span)
{
  zero(a, sizeof *a);
  a->base = F16_DATA;
  a->n = n;
  a->pte = pte;
  a->vmpage = vmpage;
  a->span = span;
  if (pte) zero(pte, n * sizeof *pte);
  return H->task_create(C0, &a->task) == 0 && H->task_map(C0, a->task, F16_CODE, 0x4000, XH_PROT_READ | XH_PROT_EXEC, f16_code_pa) == 0 &&
         H->thread_create(C0, a->task, &a->thread) == 0;
}
static void as_end(struct as *a) { H->thread_destroy(C0, a->thread); H->task_destroy(C0, a->task); }

// One load or store at va. Returns the trap that ended it: XH_TRAP_BRK when it was carried out, XH_TRAP_FAULT when the kernel refused it.
static int as_touch(struct as *a, uint64_t va, bool store, uint64_t *value)
{
  static struct xh_user_state st;
  struct xh_trap trap;
  zero(&st, sizeof st);
  st.pc = F16_CODE + (store ? 0x48 : 0x40);
  st.x[1] = va;
  st.x[0] = *value;
  const int k = as_run(a, C0, &st, store ? XH_PROT_WRITE : XH_PROT_READ, &trap, NULL);
  if (k == XH_TRAP_FAULT && trap.far != va) return -2;
  *value = st.x[0];
  return k;
}
static bool as_reads(struct as *a, uint64_t va, uint64_t want) { uint64_t v = 0; return as_touch(a, va, false, &v) == XH_TRAP_BRK && v == want; }
static bool as_stores(struct as *a, uint64_t va, uint64_t v) { return as_touch(a, va, true, &v) == XH_TRAP_BRK; }
static bool as_refuses(struct as *a, uint64_t va, bool store) { uint64_t v = 0; return as_touch(a, va, store, &v) == XH_TRAP_FAULT; }

static void f16_code(void)
{
  static const uint32_t words[] = {
    0xf9000040, 0x8b030042, 0xf1000421, 0x54ffffa1, 0xd4001001, 0x14000000, 0, 0,   // 0x00: str x0,[x2]; add x2,x2,x3; subs x1,x1,#1; b.ne; svc
    0xf9400040, 0x8b030042, 0xf1000421, 0x54ffffa1, 0xd4001001, 0x14000000, 0, 0,   // 0x20: the same with ldr
    0xf9400020, 0xd4200020, 0xf9000020, 0xd4200020, 0, 0, 0, 0,                      // 0x40: ldr x0,[x1]; brk   0x48: str x0,[x1]; brk
    0xf9400044, 0xf9480045, 0xf9500046, 0xf9580047,                                  // 0x60: loads all four parts of a 16 KiB page at x2
    0xeb08009f, 0x54000100, 0xeb0800bf, 0x540000c0, 0xeb0800df, 0x54000080, 0xeb0800ff, 0x54000040,   // any of them x8: brk #2
    0x17fffff4, 0xd4200040,
    0xf9400044, 0xeb08009f, 0x54000040, 0x17fffffd, 0xd4200040 };                    // 0x98: the same with the one word at x2
  f16_code_pa = page_alloc();
  uint32_t *code = (uint32_t *)(uintptr_t)kva(f16_code_pa);
  for (unsigned i = 0; i < sizeof words / sizeof *words; i++) code[i] = words[i];
  H->text_fixup(C0, code, sizeof words);
  f16_pool = page_alloc();
  while (next_page < f16_pool + F16_POOL) page_alloc();
}

// ---- the race: a thread that reads the page for as long as it is allowed to, while another vCPU takes the page away ----------------------
// F16_WHOLE: the thread reads all four parts, the page gets another frame. F16_LAST: the same, but the thread reads the last part only, so a
// flush that forgets it is seen (with the first part in the loop its fault would bring the new page in time). F16_PART: one 4 KiB part gets
// a frame of its own and only that part is flushed.
enum { F16_WHOLE, F16_LAST, F16_PART };
static struct { struct as *a; int mode; uint32_t go, stop, done; int kind; } f16_race;
static void f16_entry(struct xh_cpu *cpu, uint64_t arg)
{
  (void)arg;
  H->irq_enable(cpu, 6, 1);
  static struct xh_user_state st;
  uint32_t seen = 0;
  for (;;) {
    const uint32_t go = __atomic_load_n(&f16_race.go, __ATOMIC_ACQUIRE);
    if (go == seen) { H->cpu_idle(cpu); if (cpu->irq_pending) irq_upcall(cpu, NULL); continue; }
    seen = go;
    struct xh_trap trap;
    zero(&st, sizeof st);
    st.pc = F16_CODE + (f16_race.mode == F16_LAST ? 0x98 : 0x60);
    st.x[2] = F16_DATA + (f16_race.mode == F16_LAST ? 0x3000 : 0);
    st.x[8] = F16_POISON;
    f16_race.kind = as_run(f16_race.a, cpu, &st, XH_PROT_READ, &trap, &f16_race.stop);
    __atomic_store_n(&f16_race.done, go, __ATOMIC_RELEASE);
  }
}

// After the flush the old frame is poisoned: the thread must never see it. Returns the times it did (or stopped for another reason).
static unsigned f16_race_run(uint64_t *ptes, int mode, unsigned rounds, uint64_t *faults)
{
  static struct as a;
  if (!as_make(&a, 4, ptes, 0x4000, 0x4000)) return ~0u;
  uint64_t frame[4];
  const uint64_t first = f16_frame(0x4000), second = f16_frame(0x4000);
  uint64_t spare = second;
  for (unsigned p = 0; p < 4; p++) { frame[p] = first + p * 0x1000; *f16_at(frame[p]) = 1; }
  as_enter(&a, F16_DATA, 0x4000, first, XH_PROT_READ | F16_AF);
  f16_race.a = &a;
  f16_race.mode = mode;
  unsigned bad = 0;
  uint32_t go = f16_race.go;
  bool running = false;
  uint64_t seed = 88172645463325252ull;
  for (unsigned r = 0; r < rounds; r++) {
    if (!running) {
      f16_race.stop = 0;
      __atomic_store_n(&f16_race.go, ++go, __ATOMIC_RELEASE);
      H->ipi(C0, 1, 6);
      running = true;
    }
    // The next change comes at a random moment of the next 250 us: before the thread's fault, while the other vCPU fills it, or after. (A
    // change that waits for the fill to end never meets it: the first form of this test missed a fill without the lock for that reason.)
    seed = seed * 6364136223846793005ull + 1442695040888963407ull;
    const uint64_t wait = (seed >> 33) % (H->info->timebase_hz / 4000 + 1), start = now();
    while (now() - start < wait) {}
    if (mode == F16_PART) {
      const unsigned p = r % 4;
      const uint64_t old = frame[p], fresh = spare + p * 0x1000;
      *f16_at(fresh) = 2 + r;
      as_enter(&a, F16_DATA + p * 0x1000, 0x1000, fresh, XH_PROT_READ | F16_AF);
      as_flush(&a, C0, F16_DATA + p * 0x1000, 0x1000);
      *f16_at(old) = F16_POISON;
      frame[p] = fresh;
      if (p == 3) spare = spare == first ? second : first;                  // each part swaps between the two 16 KiB frames
    } else {
      const uint64_t old = frame[0], fresh = spare;
      for (unsigned p = 0; p < 4; p++) *f16_at(fresh + p * 0x1000) = 2 + r;
      as_enter(&a, F16_DATA, 0x4000, fresh, XH_PROT_READ | F16_AF);
      as_flush(&a, C0, F16_DATA, 0x4000);
      for (unsigned p = 0; p < 4; p++) { *f16_at(old + p * 0x1000) = F16_POISON; frame[p] = fresh + p * 0x1000; }
      spare = old;
    }
    if (__atomic_load_n(&f16_race.done, __ATOMIC_ACQUIRE) == go) { bad++; running = false; }
  }
  if (running) {
    __atomic_store_n(&f16_race.stop, 1, __ATOMIC_RELEASE);
    const uint64_t start = now();
    H->ipi(C0, 1, 6);
    while (__atomic_load_n(&f16_race.done, __ATOMIC_ACQUIRE) != go && now() - start < H->info->timebase_hz * 10) __asm__ volatile("yield");
    if (f16_race.done != go || f16_race.kind != XH_TRAP_INTERRUPT) bad++;
  }
  *faults = a.faults;
  as_end(&a);
  return bad;
}

// ---- the mapping limit (vm.max_map_count: 65,530 on an unrooted phone) ---------------------------------------------------------------------
// Maps VM pages until the host refuses one more mapping and the stub drops everything it holds, then goes on. mode 0: 4 KiB pages. 1: whole
// 16 KiB pages. 2: 16 KiB pages whose second part is unmapped again, so that each is two mappings and every unmap has to cut one in two.
// A load of page va (frame pa). When the host was at its limit the stub has dropped everything, the code page too: a fault there says so
// (*dropped), the kernel maps it again, and va as well if it went with it. Returns whether the load gave `want`.
static bool f16_limit_load(struct as *a, uint64_t va, uint64_t size, uint64_t pa, uint64_t want, bool *dropped)
{
  for (unsigned tries = 0; tries < 4; tries++) {
    struct xh_trap trap;
    uint64_t got = 0;
    const int kind = load_once(C0, a->thread, F16_CODE + 0x20, va, &trap, &got);
    if (kind == XH_TRAP_BRK) return got == want;
    if (kind != XH_TRAP_FAULT) return false;
    if ((trap.far & ~0x3fffull) == F16_CODE) { *dropped = true; H->task_map(C0, a->task, F16_CODE, 0x4000, XH_PROT_READ | XH_PROT_EXEC, f16_code_pa); }
    else if (trap.far == va && *dropped) H->task_map(C0, a->task, va, size, F16_RW, pa);
    else return false;                           // a page that was mapped is gone and the code page is not: a hole nobody made
  }
  return false;
}

// Returns 1: met, all answers right. 0: a wrong answer. -1: the limit was not met, so nothing is shown.
static int f16_limit(int mode, uint64_t most)
{
  static struct as a;
  if (!as_make(&a, 0, NULL, 0x4000, 0x4000)) return 0;
  const uint64_t size = mode ? 0x4000 : 0x1000, frames = F16_POOL / size;
  uint64_t dropped = 0, bad = 0, k = 0, after = 0;
#define F16_FRAME(i) (f16_pool + (((i) * 0x9e3779b1ull) & (frames - 1)) * size)
  for (uint64_t i = 0; i < frames; i++) *f16_at(f16_pool + i * size) = 0x7000 + i;
  for (; k < most && after < 8192; k++) {
    const uint64_t va = F16_DATA + k * 0x4000;
    H->task_map(C0, a.task, va, size, F16_RW, F16_FRAME(k));
    if (mode == 2) H->task_unmap(C0, a.task, va + 0x1000, 0x1000);
    if (dropped) after++;
    if ((k & 31) == 31) {                        // the run that carries the queue; it also tells whether the limit was met
      bool now_dropped = dropped != 0;
      if (!f16_limit_load(&a, va, size, F16_FRAME(k), 0x7000 + ((k * 0x9e3779b1ull) & (frames - 1)), &now_dropped)) bad++;
      if (now_dropped && !dropped) {
        dropped = k + 1;
        if (!f16_limit_load(&a, F16_DATA, size, F16_FRAME(0), 0x7000, &now_dropped)) bad++;      // the first page of all: filled again, with its data
      }
    }
  }
  if (mode == 2 && dropped) {                    // the hole of a page mapped after the drop is a hole, its other parts are there
    struct xh_trap trap;
    uint64_t got = 0;
    const uint64_t va = F16_DATA + (k - 1) * 0x4000;
    if (load_once(C0, a.thread, F16_CODE + 0x20, va + 0x1000, &trap, &got) != XH_TRAP_FAULT || load_once(C0, a.thread, F16_CODE + 0x20, va + 0x3000, &trap, &got) != XH_TRAP_BRK) bad++;
  }
  put("FILL16 limit, "); put(mode == 0 ? "4 KiB pages" : mode == 1 ? "whole 16 KiB pages" : "16 KiB pages with a hole"); put(": ");
  if (dropped) { put("everything dropped and filled again at "); dec(dropped); put(" pages, "); dec((dropped * size) >> 20); put(" MiB mapped"); }
  else { put("not reached with "); dec(k); put(" pages"); }
  put(", wrong answers "); dec(bad); put("\n");
  as_end(&a);
  return bad ? 0 : dropped ? 1 : -1;
}

static void fill16_test(struct xh_cpu *cpu)
{
  static volatile struct xh_upcalls upcalls;
  upcalls.irq = irq_upcall;
  upcalls.cpu_entry = f16_entry;
  H->set_upcalls(cpu, (const struct xh_upcalls *)&upcalls);
  cpu->irq_masked = 1;
  H->timer_set(cpu, UINT64_MAX);
  f16_code();
  static struct as a, b;
  uint64_t *ptes = (uint64_t *)(uintptr_t)kva(page_alloc()), *ptes_b = (uint64_t *)(uintptr_t)kva(page_alloc());
  const uint64_t v = F16_DATA;

  // 1. One fault, one task_map, all four parts.
  check(as_make(&a, 16, ptes, 0x4000, 0x4000), "fill16: an address space with 16 KiB pages");
  uint64_t f = f16_frame(0x4000), g = f16_frame(0x4000);
  for (unsigned p = 0; p < 4; p++) { *f16_at(f + p * 0x1000) = 0x100 + p; *f16_at(g + p * 0x1000) = 0x200 + p; }
  as_enter(&a, v, 0x4000, f, F16_RW | F16_AF);
  as_enter(&a, v + 0x4000, 0x4000, g, F16_RW | F16_AF);
  check(as_reads(&a, v + 0x2000, 0x102) && as_reads(&a, v, 0x100) && as_reads(&a, v + 0x1000, 0x101) && as_reads(&a, v + 0x3000, 0x103) && a.faults == 1 && a.maps == 1,
        "fill16: one fault in the third part maps the whole page: four loads, one fault, one task_map");
  check(as_stores(&a, v + 0x1008, 0x55) && f16_at(f + 0x1000)[1] == 0x55 && a.faults == 1, "fill16: and it may be written without another fault");
  check(as_reads(&a, v + 0x4000, 0x200) && a.faults == 2, "fill16: the next page is not mapped along: its frame is another one");

  // 2. One part with another protection.
  as_enter(&a, v + 0x2000, 0x1000, f + 0x2000, XH_PROT_READ | F16_AF);
  as_flush(&a, cpu, v + 0x2000, 0x1000);
  a.faults = a.maps = 0;
  check(as_stores(&a, v, 1) && as_stores(&a, v + 0x3000, 2) && a.faults == 0, "fill16: one part made read-only and flushed: the others stay mapped and writable");
  check(as_refuses(&a, v + 0x2000, true) && as_reads(&a, v + 0x2000, 0x102) && a.faults == 1, "fill16: a store to the read-only part is refused, a load works");
  as_flush(&a, cpu, v, 0x4000);
  a.faults = a.maps = 0;
  check(as_stores(&a, v + 0x1000, 3) && as_stores(&a, v, 4) && as_refuses(&a, v + 0x2000, true) && as_stores(&a, v + 0x3000, 5) && as_reads(&a, v + 0x2000, 0x102) &&
        a.faults == 3 && a.maps == 3, "fill16: after a flush of all of it: a fill stops at the read-only part, from both sides");

  // 3. One part unmapped, then given another frame.
  as_enter(&a, v + 0x2000, 0x1000, 0, 0);
  as_flush(&a, cpu, v + 0x2000, 0x1000);
  a.faults = 0;
  check(as_refuses(&a, v + 0x2000, false) && as_reads(&a, v, 4) && as_reads(&a, v + 0x1000, 3) && as_reads(&a, v + 0x3000, 5) && a.faults == 0,
        "fill16: one 4 KiB part unmapped: only it faults, the other three are still mapped");
  const uint64_t own = f16_frame(0x4000) + 0x1000;
  *f16_at(own) = 0x777;
  as_enter(&a, v + 0x2000, 0x1000, own, F16_RW | F16_AF);
  as_flush(&a, cpu, v, 0x4000);
  a.maps = 0;
  check(as_reads(&a, v + 0x3000, 5) && as_reads(&a, v + 0x2000, 0x777) && as_reads(&a, v + 0x1000, 3) && a.maps == 3,
        "fill16: a part with a frame of its own ends the run: each part shows its own frame");

  // 4. A part that waits for its reference fault is not mapped along.
  as_enter(&a, v + 0x4000, 0x4000, g, F16_RW | F16_AF);
  as_enter(&a, v + 0x5000, 0x1000, g + 0x1000, F16_RW);
  as_flush(&a, cpu, v + 0x4000, 0x4000);
  check(as_reads(&a, v + 0x4000, 0x200) && as_refuses(&a, v + 0x5000, false), "fill16: a part without its reference bit is left to its own fault");

  // 5. Copy on write: two address spaces share a page read-only; one writes.
  check(as_make(&b, 16, ptes_b, 0x4000, 0x4000), "fill16: a second address space");
  f = f16_frame(0x4000);
  for (unsigned p = 0; p < 4; p++) *f16_at(f + p * 0x1000) = 0x300 + p;
  as_enter(&a, v + 0x8000, 0x4000, f, XH_PROT_READ | F16_AF);
  as_enter(&b, v + 0x8000, 0x4000, f, XH_PROT_READ | F16_AF);
  bool ok = as_reads(&a, v + 0x8000, 0x300) && as_reads(&b, v + 0x8000, 0x300) && as_refuses(&a, v + 0x9000, true);
  g = f16_frame(0x4000);                                         // vm_fault's copy: the whole 16 KiB page
  for (unsigned w = 0; w < 0x4000 / 8; w++) f16_at(g)[w] = f16_at(f)[w];
  as_enter(&a, v + 0x8000, 0x4000, g, F16_RW | F16_AF);
  as_flush(&a, cpu, v + 0x8000, 0x4000);
  a.faults = 0;
  check(ok && as_stores(&a, v + 0x9000, 0x999) && as_reads(&a, v + 0x8000, 0x300) && as_reads(&a, v + 0x9000, 0x999) && as_reads(&a, v + 0xb000, 0x303) && a.faults == 1,
        "fill16: copy on write of a 16 KiB page: the writer sees its copy after one fault");
  check(as_reads(&b, v + 0x9000, 0x301) && *f16_at(f + 0x1000) == 0x301 && as_refuses(&b, v + 0x9000, true), "fill16: the other address space still sees the shared page");
  as_flush(&b, cpu, v + 0x8000, 0x4000);                         // the same with a copy of one 4 KiB part only (a task with 4 KiB entries of its own)
  const uint64_t copy = f16_frame(0x4000) + 0x2000;
  *f16_at(copy) = 0x302;
  as_enter(&b, v + 0xa000, 0x1000, copy, F16_RW | F16_AF);
  check(as_stores(&b, v + 0xa000, 0xaaa) && as_reads(&b, v + 0xb000, 0x303) && as_reads(&b, v + 0x9000, 0x301) && *f16_at(f + 0x2000) == 0x302 && as_refuses(&b, v + 0x8000, true),
        "fill16: copy on write of one 4 KiB part: the shared frame is not written, the other parts stay read-only");
  as_end(&b);

  // 6. Code: an instruction in the last part of a 16 KiB page runs without a fault once the first part ran.
  f = f16_frame(0x4000);
  uint32_t *code = (uint32_t *)(uintptr_t)kva(f);
  code[0] = 0xd4200020;                                          // brk #1
  code[0x3000 / 4] = 0x52800b40; code[0x3000 / 4 + 1] = 0xd4200020;      // mov w0, #0x5a; brk #1
  H->text_fixup(cpu, code, 0x4000);
  as_enter(&a, v + 0xc000, 0x4000, f, XH_PROT_READ | XH_PROT_EXEC | F16_AF);
  static struct xh_user_state st;
  struct xh_trap trap;
  zero(&st, sizeof st);
  st.pc = v + 0xc000;
  a.faults = 0;
  ok = as_run(&a, cpu, &st, XH_PROT_EXEC, &trap, NULL) == XH_TRAP_BRK;
  st.pc = v + 0xf000;
  check(ok && as_run(&a, cpu, &st, XH_PROT_EXEC, &trap, NULL) == XH_TRAP_BRK && st.x[0] == 0x5a && a.faults == 1, "fill16: a code page: its last part runs after one fault in the first");
  check(as_refuses(&a, v + 0xd000, true), "fill16: and it is not writable");
  as_end(&a);

  // 7. The race.
  check(H->cpu_start(cpu, 1, 0, 0) == 0, "fill16: a second vCPU");
  const unsigned rounds = 6000;
  for (int mode = F16_WHOLE; mode <= F16_PART; mode++) {
    uint64_t faults = 0;
    const unsigned bad = f16_race_run(ptes, mode, rounds, &faults);
    put(mode == F16_WHOLE ? "  fill16 race, whole pages" : mode == F16_LAST ? "  fill16 race, whole pages, last part read" : "  fill16 race, one part");
    put(": faults "); dec(faults); put(", old data seen "); dec(bad); put("\n");
    check(!bad && faults > rounds / 8, mode == F16_WHOLE ? "fill16: 6000 times a whole page replaced under a reading thread: it never sees the old frame" :
          mode == F16_LAST ? "fill16: the same with a thread that reads only the last part" :
          "fill16: 6000 times one 4 KiB part replaced and flushed alone: a 16 KiB fill never brings its old frame back");
  }

  // 8. The host's mapping limit.
  uint64_t most = 80000;
  for (const char *c = BA->command_line; *c; c++) {              // fill16-most=N: thousands of pages, where the limit is far away (a PC)
    static const char want[] = "fill16-most=";
    unsigned i = 0;
    while (want[i] && c[i] == want[i]) i++;
    if (!want[i]) { most = 0; for (c += i; *c >= '0' && *c <= '9'; c++) most = most * 10 + (uint64_t)(*c - '0'); most *= 1000; break; }
  }
  for (int mode = 0; mode < 3; mode++) {
    const int met = f16_limit(mode, most);
    if (met < 0) put("SKIP fill16: the mapping limit was not met here (vm.max_map_count is higher): fill16-most=N maps N thousand pages\n");
    else check(met, "fill16: the mapping limit met: right data before and after everything was dropped");
  }
  put(failures ? "FILL16: FAILED\n" : "FILL16: ok\n");
}

// ---- what it costs ------------------------------------------------------------------------------------------------------------------------
static void costs16(struct xh_cpu *cpu)
{
  quiet_upcalls(cpu);
  f16_code();
  static const struct { char name[28]; uint64_t vmpage, span; bool around; } mode[] = {       // no pointers: this program has no fixups
    { "4K pages, 4K fill (today)", 0x1000, 0x1000, false }, { "4K pages, fault-around 4 ", 0x1000, 0x1000, true },
    { "16K pages, 4K fill       ", 0x4000, 0x1000, false }, { "16K pages, 16K fill      ", 0x4000, 0x4000, false } };
  const uint64_t pages = F16_POOL >> 12;
  uint64_t *ptes = (uint64_t *)(uintptr_t)kva(page_alloc());
  for (unsigned i = 1; i < (pages * 8 + 0x3fff) / 0x4000; i++) page_alloc();
  for (unsigned sparse = 0; sparse < 2; sparse++)
    for (unsigned m = 0; m < 4; m++) {
      static struct as a;
      if (!as_make(&a, pages, ptes, mode[m].vmpage, mode[m].span)) { put("COSTS16: FAIL (task)\n"); return; }
      a.around = mode[m].around;
      a.demand = true;
      f16_next = 0;
      const uint64_t stride = sparse ? 0x4000 : 0x1000, touches = pages * 0x1000 / stride;
      static const char what[4][24] = { "first touch, writes   ", "refill after a flush  ", "the kernel takes pages", "touched again, writes " };
      for (unsigned phase = 0; phase < 4; phase++) {
        a.faults = a.maps = a.unmaps = 0;
        const uint64_t start = now();
        if (phase == 1) as_flush(&a, cpu, a.base, pages << 12);
        if (phase == 2) {                                            // page-out: one VM page at a time, each with its own flush
          for (uint64_t va = a.base; va < a.base + (pages << 12); va += a.vmpage)
            if (a.pte[(va - a.base) >> 12]) { as_enter(&a, va, a.vmpage, 0, 0); as_flush(&a, cpu, va, a.vmpage); }
        } else {
          static struct xh_user_state st;
          struct xh_trap trap;
          zero(&st, sizeof st);
          st.pc = F16_CODE + (phase == 1 ? 0x20 : 0);
          st.x[1] = touches;
          st.x[2] = a.base;
          st.x[3] = stride;
          if (as_run(&a, cpu, &st, phase == 1 ? XH_PROT_READ : XH_PROT_WRITE, &trap, NULL) != XH_TRAP_SYSCALL) { put("COSTS16: FAIL (run)\n"); return; }
        }
        const uint64_t took = now() - start;
        put("COSTS16 "); put(mode[m].name); put(sparse ? " | one part of four | " : " | every 4 KiB       | "); put(what[phase]);
        put(": faults "); dec(a.faults); put(", task_map "); dec(a.maps); put(", task_unmap "); dec(a.unmaps);
        put(", us in all "); dec(took * 1000000 / H->info->timebase_hz); put("\n");
      }
      as_end(&a);
    }
  put("COSTS16: done\n");
}
