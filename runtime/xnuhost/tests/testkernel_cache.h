// SPDX-License-Identifier: MIT
// asoft-cache-file at the host-call level (boot argument testkernel-cachefile; `make check-cachefile`): the test kernel plays XNU's part, on the
// made-up image set of tests/mkcacheset.c. It tells a task's shared region (task_cache), flushes (task_unmap_nested) and unnests (task_unmap),
// and looks at what the task's thread reads and runs, and which of its faults still come here. The level comes from the boot argument the
// engine adds (asoft-cache-file=N, none when it is off): with 0 nothing may be served. Included by testkernel.c.
#define CF_REGION 0x180000000ull
#define CF_BLOCK  0x200000ull
#define CF_TEXT   2048u                  // region pages 0..2047 = file pages 0..2047
#define CF_RO     4096u                  // region pages 4096.. = file pages 2048..12287
#define CF_RO_PAGES 10240u
#define CF_SHIFT  5u                     // image page of file page 0
#define CF_CODE   0x100000000ull
#define CF_PLAIN  0x400000000ull         // a page of RAM mapped by the kernel, to see whether it survives

static struct { int level, svc, bad; uint64_t code_pa, plain_pa, q; volatile uint32_t *r; uint8_t *data, *status; unsigned code_refills; } cf;
static void cf_check(int ok, const char *what) { if (!ok) { cf.bad++; put("CACHEFILE: FAIL "); put(what); put("\n"); } else { put("CACHEFILE: pass "); put(what); put("\n"); } }
static uint64_t cf_va(uint64_t slide, uint32_t page) { return CF_REGION + slide + (uint64_t)page * 4096; }
static uint64_t cf_value(uint32_t page) { return 0xcac4e00000000000ull | (page < CF_TEXT ? page : page - CF_RO + CF_TEXT); }

// The guest reads a sector of the image page behind a region page: that is what has its chunk checked.
static int cf_guest_reads(uint32_t page)
{
  const uint32_t file = page < CF_TEXT ? page : page - CF_RO + CF_TEXT;
  *cf.status = 0xff;
  return blk_read(cf.r, cf.q, (uint64_t)(CF_SHIFT + file) * 8, cf.data, cf.status) && *cf.status == 0 && *(uint64_t *)cf.data == cf_value(page);
}

static void cf_disk(struct xh_cpu *cpu)
{
  volatile uint32_t *r = cf.r = (volatile uint32_t *)(uintptr_t)H->io_map(cpu, 0x0a000000, 0x1000);
  r[0x70 / 4] = 0; r[0x70 / 4] = 1; r[0x70 / 4] = 3;
  r[0x24 / 4] = 0; r[0x20 / 4] = 1u << 5; r[0x24 / 4] = 1; r[0x20 / 4] = 1;
  r[0x70 / 4] = 11;
  r[0x30 / 4] = 0;
  cf.q = page_alloc();
  r[0x38 / 4] = 8;
  r[0x80 / 4] = (uint32_t)cf.q; r[0x84 / 4] = (uint32_t)(cf.q >> 32);
  r[0x90 / 4] = (uint32_t)(cf.q + 0x1000); r[0x94 / 4] = (uint32_t)((cf.q + 0x1000) >> 32);
  r[0xa0 / 4] = (uint32_t)(cf.q + 0x2000); r[0xa4 / 4] = (uint32_t)((cf.q + 0x2000) >> 32);
  r[0x44 / 4] = 1;
  r[0x70 / 4] = 15;
  cf.data = (uint8_t *)(uintptr_t)kva(page_alloc());
  cf.status = cf.data + 0x1000;
}

// The thread from pc with x1 = x: BRK (1) or a fault (0; *far). A fault on its own code page is filled as XNU would (all of the task's
// mappings may go at ENOMEM) and counted.
static int cf_run(struct xh_cpu *cpu, uint64_t task, uint64_t thread, uint64_t pc, uint64_t x, struct xh_user_state *st, struct xh_trap *trap)
{
  zero(st, sizeof *st);
  st->pc = pc;
  st->x[1] = x;
  for (;;) {
    if (H->thread_run(cpu, thread, st, trap)) return -1;
    if (trap->kind == XH_TRAP_INTERRUPT) { irq_upcall(cpu, NULL); continue; }
    if (trap->kind == XH_TRAP_FAULT && trap->far >= CF_CODE && trap->far < CF_CODE + 0x4000) {
      cf.code_refills++;
      H->task_map(cpu, task, CF_CODE, 0x4000, XH_PROT_READ | XH_PROT_EXEC, cf.code_pa);
      continue;
    }
    return trap->kind == XH_TRAP_BRK ? 1 : trap->kind == XH_TRAP_FAULT ? 0 : -1;
  }
}
static struct xh_user_state cf_st;
static struct xh_trap cf_trap;
// A load of a region page: 1 = served with the image's value, 0 = the fault came to the kernel, -1 = anything else (a wrong value).
static int cf_load(struct xh_cpu *cpu, uint64_t task, uint64_t thread, uint64_t slide, uint32_t page)
{
  const uint64_t va = cf_va(slide, page);
  const int k = cf_run(cpu, task, thread, CF_CODE + 32, va, &cf_st, &cf_trap);
  if (k == 1) return cf_st.x[0] == cf_value(page) ? 1 : -1;
  return k == 0 && cf_trap.far == va ? 0 : -1;
}

static int cf_task(struct xh_cpu *cpu, uint64_t *task, uint64_t *thread)
{
  return H->task_create(cpu, task) == 0 && H->task_map(cpu, *task, CF_CODE, 0x4000, XH_PROT_READ | XH_PROT_EXEC, cf.code_pa) == 0 &&
         H->task_map(cpu, *task, CF_PLAIN, 0x4000, XH_PROT_READ | XH_PROT_WRITE, cf.plain_pa) == 0 && H->thread_create(cpu, *task, thread) == 0;
}

static struct xh_cache_region cf_region;
static void cf_describe(uint64_t slide)
{
  zero(&cf_region, sizeof cf_region);
  cf_region.size = sizeof cf_region;
  cf_region.level = 2;
  cf_region.first = CF_REGION + slide;
  cf_region.slide = slide;
  for (unsigned i = 0; i < 16; i++) cf_region.uuid[i] = (uint8_t)i;
  for (unsigned i = 0; i < 64; i++) cf_region.nested[i] = ~0ull;
}

// Thread B on vCPU 1 loads every page of a block over and over; this vCPU unnests the block. Once task_unmap returned, B must fault there: a
// map of the image made late would let it read on for ever. Before each round the block's maps are flushed (unmap-skip=0), so B's own
// maps of it (16 of 64 KiB) are going on while the block is taken back.
static void cf_race(struct xh_cpu *cpu, uint64_t slide, unsigned tasks)
{
  unsigned rounds = 0, late = 0, wrong = 0, setup = 0, inside = 0, stale = 0;
  uint32_t delay = 1;
  volatile uint64_t *beat = (volatile uint64_t *)(uintptr_t)kva(cf.plain_pa);        // B says here how far it is
  for (unsigned t = 0; t < tasks; t++) {
    uint64_t task = 0, a = 0, b = 0;
    cf_describe(slide);
    if (!cf_task(cpu, &task, &a) || H->thread_create(cpu, task, &b) || H->task_cache(cpu, task, &cf_region)) { setup++; break; }
    const uint64_t first = (cf_va(slide, CF_RO) + CF_BLOCK - 1) & ~(CF_BLOCK - 1), end = cf_va(slide, CF_RO + CF_RO_PAGES) & ~(CF_BLOCK - 1);
    for (uint64_t block = first; block + CF_BLOCK <= end; block += CF_BLOCK) {
      H->task_unmap_nested(cpu, task, block, CF_BLOCK);
      zero(&worker_st, sizeof worker_st);
      worker_st.pc = CF_CODE + 64;
      worker_st.x[1] = worker_st.x[4] = block + 0x100000;      // its second half: the piece at its start reaches into the block before, which is taken back already
      worker_st.x[2] = block + CF_BLOCK;
      worker_st.x[3] = CF_PLAIN;
      *beat = 0;
      worker.thread = b;
      const uint32_t go = worker.go + 1;
      worker.done = worker.go;
      __atomic_store_n(&worker.armed, 1, __ATOMIC_RELEASE);
      __atomic_store_n(&worker.go, go, __ATOMIC_RELEASE);
      H->ipi(cpu, 1, 6);
      for (uint64_t at = now(); !*beat && now() - at < H->info->timebase_hz * 2;) {}
      delay = delay * 1103515245u + 12345u;
      for (uint64_t at = now(), d = (delay >> 16) * (H->info->timebase_hz / 500) / 65536; now() - at < d;) {}      // up to 2 ms: anywhere in B's pass
      if (*beat > block + 0x100000 && *beat < block + CF_BLOCK - 4096) inside++;
      H->task_unmap(cpu, task, block, CF_BLOCK);
      const uint64_t start = now();
      while (__atomic_load_n(&worker.done, __ATOMIC_ACQUIRE) != go && now() - start < H->info->timebase_hz * 5) {}
      rounds++;
      if (worker.done != go) { late++; break; }
      if (worker.kind != XH_TRAP_FAULT || worker.far < block || worker.far >= block + CF_BLOCK) wrong++;
      // and nothing of the block is there any more, nor served again: one page of every 64 KiB B could have been mapping when it was taken back
      for (uint64_t at = block + 0x5000; at < block + CF_BLOCK; at += 0x10000)
        if (cf_run(cpu, task, a, CF_CODE + 32, at, &cf_st, &cf_trap) != 0 || cf_trap.far != at) stale++;
    }
    __atomic_store_n(&worker.armed, 0, __ATOMIC_RELEASE);
    if (late) break;                             // B never comes back: its thread cannot be destroyed
    H->task_destroy(cpu, task);
  }
  put("CACHEFILE: race: "); dec(rounds); put(" blocks taken back under a reading thread, "); dec(inside); put(" in the middle of its pass, "); dec(late + stale); put(" stale, "); dec(wrong); put(" wrong\n");
  cf_check(!setup && rounds >= 15 * tasks && !late && !stale && !wrong, "a block given back is never read from the image again (two threads, two vCPUs)");
}

static void cachefile_test(struct xh_cpu *cpu)
{
  static volatile struct xh_upcalls upcalls;
  upcalls.irq = irq_upcall;
  upcalls.cpu_entry = secondary_entry;
  H->set_upcalls(cpu, (const struct xh_upcalls *)&upcalls);
  C0 = cpu;
  int cut = 0, enomem = 0;
  for (const char *c = BA->command_line; *c; c++) {
    static const char want[] = "asoft-cache-file=", w2[] = "cachefile-cut", w3[] = "cachefile-enomem";
    unsigned i = 0, j = 0, k = 0;
    while (want[i] && c[i] == want[i]) i++;
    while (w2[j] && c[j] == w2[j]) j++;
    while (w3[k] && c[k] == w3[k]) k++;
    if (!want[i]) cf.level = c[i] - '0';
    if (!w2[j]) cut = 1;
    if (!w3[k]) enomem = 1;
  }
  put("CACHEFILE: level "); dec((uint64_t)cf.level); put("\n");
  cf_check(H->size >= offsetof(struct xh_vector, task_unmap_nested) + sizeof H->task_unmap_nested, "the vector has task_cache and task_unmap_nested");
  uint32_t *code = (uint32_t *)(uintptr_t)kva(cf.code_pa = page_alloc());
  code[4] = 0xf9000020; code[5] = 0xd4200020;                                      // 16: str x0, [x1]; brk #1
  code[8] = 0xf9400020; code[9] = 0xd4200020;                                      // 32: ldr x0, [x1]; brk #1
  code[16] = 0xf9400020; code[17] = 0xf9000061; code[18] = 0x91400421; code[19] = 0xeb02003f;   // 64: ldr x0, [x1]; str x1, [x3]; add x1, x1, #1, lsl #12; cmp x1, x2
  code[20] = 0x54ffff81; code[21] = 0xaa0403e1; code[22] = 0x17fffffa;                          //     b.ne 64; mov x1, x4; b 64
  cf.plain_pa = page_alloc();
  *(volatile uint64_t *)(uintptr_t)kva(cf.plain_pa) = 0x91a19;
  cf_disk(cpu);
  const uint64_t slide = 0x354000;               // as real slides: whole pages of 16 KiB, not blocks
  uint64_t task = 0, thread = 0;
  if (!cf_task(cpu, &task, &thread)) { cf_check(0, "a task and its thread"); return; }
  const uint32_t ro = CF_RO + 700;               // a page of the read-only part, and its checked neighbours

  // 1. Nothing without the kernel's word, nor with a word about another cache.
  cf_check(cf_guest_reads(ro), "the guest reads the image through its disk");
  cf_check(cf_load(cpu, task, thread, slide, ro) == 0, "before task_cache every fault comes to the kernel");
  cf_describe(slide); cf_region.uuid[3] ^= 1;
  cf_check(H->task_cache(cpu, task, &cf_region) < 0, "task_cache of a cache with another UUID (DriverKit's) is refused");
  cf_describe(slide); cf_region.slide += 0x4000;
  cf_check(H->task_cache(cpu, task, &cf_region) < 0, "task_cache with a slide that is not the address's is refused");
  cf_describe(0x30000000);
  cf_check(H->task_cache(cpu, task, &cf_region) < 0, "task_cache with a slide past the cache's most is refused");
  cf_check(cf_load(cpu, task, thread, slide, ro) == 0, "and the task is still served by the kernel alone");
  cf_describe(slide);
  const int64_t told = H->task_cache(cpu, task, &cf_region);
  if (!cf.level) {
    cf_check(told < 0, "level 0: task_cache is refused");
    cf_check(cf_load(cpu, task, thread, slide, ro) == 0 && cf_load(cpu, task, thread, slide, 10) == 0, "level 0: nothing is served from the image");
    cf_check(H->task_unmap_nested(cpu, task, cf_va(slide, ro), 0x1000) == 0 && H->task_unmap(cpu, task, cf_va(slide, ro), 0x1000) == 0, "level 0: both unmaps work as unmaps");
    put(cf.bad ? "CACHEFILE: FAILED\n" : "CACHEFILE: ok\n");
    return;
  }
  cf_check(told == 0 && H->task_cache(cpu, task, &cf_region) < 0, "task_cache is taken, once in a task's life");

  // 2. A checked chunk is served, another is not until the guest has read it.
  cf_check(cf_load(cpu, task, thread, slide, ro) == 1, "read-only data: served from the image with the right bytes");
  if (enomem) {
    // XNUHOST_TEST_CACHE_ENOMEM=1: that first map failed as at vm.max_map_count, everything of the task went, and the map was made again.
    const unsigned refills = cf.code_refills;
    const int k = cf_run(cpu, task, thread, CF_CODE + 32, CF_PLAIN, &cf_st, &cf_trap);
    cf_check(refills == 1 && k == 0 && cf_trap.far == CF_PLAIN, "ENOMEM: all of the task's mappings went, the image's map was made, and the kernel fills the rest again");
    H->task_map(cpu, task, CF_PLAIN, 0x4000, XH_PROT_READ | XH_PROT_WRITE, cf.plain_pa);
    cf_check(cf_run(cpu, task, thread, CF_CODE + 32, CF_PLAIN, &cf_st, &cf_trap) == 1 && cf_st.x[0] == 0x91a19 && cf_load(cpu, task, thread, slide, ro) == 1,
             "ENOMEM: and both are in place after it");
  } else cf_check(cf.code_refills == 0, "no other mapping of the task was touched");
  cf_check(cf_load(cpu, task, thread, slide, ro + 1) == 1 && cf_load(cpu, task, thread, slide, ro - 30) == 1, "its neighbours in the chunk too");
  cf_check(cf_load(cpu, task, thread, slide, ro + 2000) == 0, "a chunk nobody checked yet: to the kernel");
  cf_check(cf_guest_reads(ro + 2000) && cf_load(cpu, task, thread, slide, ro + 2000) == 1, "and from the image once the guest read it");
  uint64_t back = 0;
  const int64_t read = H->task_read(cpu, task, cf_va(slide, ro), &back, 8);
  cf_check(read == -38 || (read == 8 && back == cf_value(ro)), "task_read (copyin's way in) reads the image's page");

  // 3. Text: only with level 2; never the pages that are changed in memory.
  const int text = cf.level == 2;
  cf_check(cf_guest_reads(90) && cf_guest_reads(300) && cf_guest_reads(499), "the guest reads pages of text");
  cf_check(cf_load(cpu, task, thread, slide, 90) == text, text ? "text: read from the image" : "level 1: text comes from the kernel");
  int k = cf_run(cpu, task, thread, cf_va(slide, 91) + 0x40, 0, &cf_st, &cf_trap);
  cf_check(k == text && (text ? cf_st.x[0] == 91 : cf_trap.far == cf_va(slide, 91) + 0x40), text ? "text: runs from the image" : "level 1: running text faults to the kernel");
  cf_check(cf_load(cpu, task, thread, slide, 100) == 0, "the page with a thread pointer read is the kernel's");
  cf_check(cf_load(cpu, task, thread, slide, 99) == text && cf_load(cpu, task, thread, slide, 101) == text, "the pages beside it are not");
  cf_check(cf_load(cpu, task, thread, slide, 300) == 0 && cf_load(cpu, task, thread, slide, 301) == 0, "the two pages of this run's text fixup are the kernel's");
  cf_check(cf_load(cpu, task, thread, slide, 299) == text && cf_load(cpu, task, thread, slide, 302) == text, "the pages beside them are not");
  put("CACHEFILE: the page with svc #0x80 is "); put(cf_load(cpu, task, thread, slide, 500) == 1 ? "served from the image\n" : "the kernel's\n");
  cf_check(cf_load(cpu, task, thread, slide, 2048) == 0 && cf_load(cpu, task, thread, slide, CF_RO + CF_RO_PAGES) == 0, "past the end of a mapping: the kernel's");

  // 4. Writes and wrong accesses come to the kernel.
  k = cf_run(cpu, task, thread, CF_CODE + 16, cf_va(slide, ro), &cf_st, &cf_trap);
  cf_check(k == 0 && cf_trap.far == cf_va(slide, ro), "a store to a page that is mapped from the image faults to the kernel");
  k = cf_run(cpu, task, thread, cf_va(slide, ro) + 0x40, 0, &cf_st, &cf_trap);
  cf_check(k == 0 && cf_trap.far == cf_va(slide, ro) + 0x40, "running read-only data faults to the kernel");

  // 5. A page of RAM the kernel puts over it, and the flush of the shared region (page-out) that takes that page away.
  uint64_t ram = page_alloc();
  *(volatile uint64_t *)(uintptr_t)kva(ram) = 0x5555;
  H->task_map(cpu, task, cf_va(slide, ro + 8), 0x1000, XH_PROT_READ, ram);
  k = cf_run(cpu, task, thread, CF_CODE + 32, cf_va(slide, ro + 8), &cf_st, &cf_trap);
  cf_check(k == 1 && cf_st.x[0] == 0x5555, "the kernel's own map over the image is what the task sees");
  H->task_unmap_nested(cpu, task, cf_va(slide, ro + 8), 0x1000);
  *(volatile uint64_t *)(uintptr_t)kva(ram) = 0x6666;                                // the page is another's now
  cf_check(cf_load(cpu, task, thread, slide, ro + 8) == 1 && cf_load(cpu, task, thread, slide, ro + 9) == 1,
           "after a flush of the shared region the page of RAM is gone and the image serves the page again");
  cf_check(H->task_unmap_nested(cpu, task, cf_va(slide, ro), 0x1000) == 0 && cf_load(cpu, task, thread, slide, ro) == 1, "a flush of a page only the image had: nothing changes");

  // 6. The task makes a page of a block its own (XNU unnests the block, then maps its copy).
  const uint32_t mine = ro + 2000;
  H->task_unmap(cpu, task, cf_va(slide, mine) & ~(CF_BLOCK - 1), CF_BLOCK);
  cf_check(cf_load(cpu, task, thread, slide, mine) == 0 && cf_load(cpu, task, thread, slide, mine + 1) == 0, "a changed page: its block is the kernel's from then on");
  *(volatile uint64_t *)(uintptr_t)kva(ram) = 0x7777;
  H->task_map(cpu, task, cf_va(slide, mine), 0x1000, XH_PROT_READ | XH_PROT_WRITE, ram);
  k = cf_run(cpu, task, thread, CF_CODE + 32, cf_va(slide, mine), &cf_st, &cf_trap);
  cf_check(k == 1 && cf_st.x[0] == 0x7777, "the task sees its own copy");
  H->task_unmap(cpu, task, cf_va(slide, mine), 0x1000);                              // and its copy is paged out
  cf_check(cf_load(cpu, task, thread, slide, mine) == 0, "and never the image's bytes again, also when the copy was flushed");
  cf_check(cf_load(cpu, task, thread, slide, ro) == 1, "the other blocks are served as before");

  // 6b. Kernel fills of 16 KiB (asoft-vm-16k=1) over the image, and flushes of one 4 KiB part of them.
  const uint32_t q = ro + 1000;                  // 16 KiB aligned at this slide, in a block the task still shares
  uint64_t four[4];
  int ok = (cf_va(slide, q) & 0x3fff) == 0 && cf_guest_reads(q) && cf_load(cpu, task, thread, slide, q) == 1 && cf_load(cpu, task, thread, slide, q + 4) == 1;
  four[0] = page_alloc();                       // 16 KiB: four frames in a row
  for (unsigned i = 0; i < 4; i++) { four[i] = four[0] + i * 4096; *(volatile uint64_t *)(uintptr_t)kva(four[i]) = 0x1600 + i; }
  cf_check(ok, "16 KiB: a shared group served from the image");
  H->task_map(cpu, task, cf_va(slide, q), 0x4000, XH_PROT_READ, four[0]);
  ok = 1;
  for (unsigned i = 0; i < 4; i++) ok = ok && cf_run(cpu, task, thread, CF_CODE + 32, cf_va(slide, q + i), &cf_st, &cf_trap) == 1 && cf_st.x[0] == 0x1600 + i;
  cf_check(ok, "16 KiB: a kernel fill of the whole group over the image is what the task sees in all four parts");
  H->task_unmap_nested(cpu, task, cf_va(slide, q + 1), 0x1000);
  ok = cf_load(cpu, task, thread, slide, q + 1) == 1;
  // The stub maps a window of up to 64 KiB around the fault: it may take the other three parts with it. In a real shared cache the kernel's
  // page and the image's are the same bytes there (only such pages are in the table); here they differ, to tell which one is seen.
  for (unsigned i = 0; i < 4; i += i ? 1 : 2) ok = ok && cf_run(cpu, task, thread, CF_CODE + 32, cf_va(slide, q + i), &cf_st, &cf_trap) == 1 &&
                                                       (cf_st.x[0] == 0x1600 + i || cf_st.x[0] == cf_value(q + i));
  cf_check(ok, "16 KiB: a flush of one part of the shared region: the image serves that part, the other three are mapped by the kernel or the image");
  H->task_map(cpu, task, cf_va(slide, q), 0x4000, XH_PROT_READ, four[0]);
  H->task_unmap(cpu, task, cf_va(slide, q + 1), 0x1000);
  ok = 1;
  for (unsigned i = 0; i < 5; i++) if (i != 1) {
    if (i < 4) {                                 // the other parts: the kernel's map or a fault, never the image
      const int k4 = cf_run(cpu, task, thread, CF_CODE + 32, cf_va(slide, q + i), &cf_st, &cf_trap);
      ok = ok && (k4 == 0 || cf_st.x[0] == 0x1600 + i);
    } else ok = ok && cf_load(cpu, task, thread, slide, q + i) == 0;
  }
  ok = ok && cf_load(cpu, task, thread, slide, q + 1) == 0;
  cf_check(ok, "16 KiB: a flush of one part of the task's own range gives the whole block back: nothing comes from the image again");
  H->task_map(cpu, task, cf_va(slide, q), 0x4000, XH_PROT_READ, four[0]);
  cf_check(cf_run(cpu, task, thread, CF_CODE + 32, cf_va(slide, q + 1), &cf_st, &cf_trap) == 1 && cf_st.x[0] == 0x1601 &&
           cf_load(cpu, task, thread, slide, ro) == 1, "16 KiB: the refill is the kernel's, the other blocks are served as before");

  // 7. Another task of the same region: what the first one changed is not its affair; a block the kernel did not name is the kernel's.
  uint64_t task2 = 0, thread2 = 0;
  cf_check(cf_task(cpu, &task2, &thread2), "a second task");
  const uint64_t slide2 = 0x1c8c000;             // a re-slid region
  cf_describe(slide2);
  const uint64_t gone = (cf_va(slide2, ro) - CF_REGION) / CF_BLOCK;
  cf_region.nested[gone / 64] &= ~(1ull << gone % 64);
  cf_check(H->task_cache(cpu, task2, &cf_region) == 0, "task_cache of a region with another slide");
  cf_check(cf_load(cpu, task2, thread2, slide2, mine) == 1, "each task with its own slide; the page the first task changed is the image's here");
  cf_check(cf_load(cpu, task2, thread2, slide2, ro) == 0, "a block the task does not share any more (a child of a task that changed it): to the kernel");
  cf_check(cf_load(cpu, task, thread, slide, ro) == 1, "the first task is as it was");
  cf_check(H->task_destroy(cpu, task2) == 0, "the second task ends");

  // 8. The race, then a flush of everything the first task has.
  H->cpu_start(cpu, 1, 0, 0x1000);
  if (H->info->ncpu > 1 && !enomem) {            // with enomem every task's first map also takes B's own code page: another test
    for (uint32_t p = 0; p < CF_RO_PAGES; p += 256) cf_guest_reads(CF_RO + p);
    cf_race(cpu, slide, 4);
  }
  if (cut) {
    // The harness cuts the image file short now; the page was mapped long ago, and its next load is a SIGBUS.
    cf_load(cpu, task, thread, slide, ro + 8);
    put("CACHEFILE: cut the image now\n");
    const uint64_t start = now();
    while ((k = cf_load(cpu, task, thread, slide, ro + 8)) == 1 && now() - start < H->info->timebase_hz * 30)
      for (uint64_t at = now(); now() - at < H->info->timebase_hz / 100;) {}
    cf_check(k == 0, "the image was cut short: the fault comes to the kernel, the task lives");
    cf_check(cf_load(cpu, task, thread, slide, ro + 8) == 0 && cf_load(cpu, task, thread, slide, ro + 9) == 0, "and again: that piece is not mapped any more");
    *(volatile uint64_t *)(uintptr_t)kva(ram) = 0x8888;
    H->task_map(cpu, task, cf_va(slide, ro + 8), 0x1000, XH_PROT_READ, ram);
    k = cf_run(cpu, task, thread, CF_CODE + 32, cf_va(slide, ro + 8), &cf_st, &cf_trap);
    cf_check(k == 1 && cf_st.x[0] == 0x8888, "the kernel's page serves it");
  }
  H->task_unmap(cpu, task, 0, H->info->user_va_limit);
  cf_check(cf_run(cpu, task, thread, CF_CODE + 32, cf_va(slide, ro), &cf_st, &cf_trap) == 0 && cf_trap.far == cf_va(slide, ro), "a flush of the whole task takes everything back");
  cf_check(H->task_destroy(cpu, task) == 0, "the task ends");
  put(cf.bad ? "CACHEFILE: FAILED\n" : "CACHEFILE: ok\n");
}
