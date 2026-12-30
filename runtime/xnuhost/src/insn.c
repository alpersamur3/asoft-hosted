// SPDX-License-Identifier: MIT
// AArch64 instruction decoding for the two things xnuhost emulates in kernel context: integer
// loads and stores that hit a trapped device page, and system-register accesses that are
// undefined at EL0. Encodings: Arm ARM (DDI 0487), C4.1 "A64 instruction set encoding".
#include "xnuhost.h"
#include "depac.h"
#include "depac_map.h"
#include "x1_table.h"
#include "textfix.h"
#include "x1.h"

bool xh_decode_mem(uint32_t insn, xh_mem_insn *m)
{
  *m = (xh_mem_insn){ 0 };
  m->rt = insn & 31;
  m->rn = (insn >> 5) & 31;
  if (insn & (1u << 26)) return false;                        // SIMD&FP register
  unsigned size = insn >> 30, opc = (insn >> 22) & 3;

  if ((insn & 0x3b000000) == 0x39000000 ||                   // register, unsigned immediate
      (insn & 0x3b200000) == 0x38000000 ||                   // register, imm9 (unscaled, pre, post)
      (insn & 0x3b200c00) == 0x38200800) {                   // register, register offset
    bool imm9 = (insn & 0x3b200000) == 0x38000000;
    unsigned type = (insn >> 10) & 3;
    if (imm9 && type == 2) return false;                     // unprivileged (ldtr/sttr)
    if (size == 3 && opc == 2) return false;                 // prfm
    if (size == 3 && opc == 3) return false;
    m->size = 1u << size;
    m->load = opc != 0;
    m->sign_extend = opc >= 2;
    m->to64 = opc == 2 || (opc == 1 && size == 3);
    if (opc == 3 && size == 2) return false;
    if (imm9 && (type == 1 || type == 3)) {
      m->writeback = true;
      m->offset = (int64_t)((insn >> 12) & 0x1ff);
      if (m->offset & 0x100) m->offset -= 0x200;
    }
    return true;
  }
  if ((insn & 0x3a000000) == 0x28000000) {                   // pair: stp/ldp/ldpsw
    unsigned popc = insn >> 30, type = (insn >> 23) & 3;
    bool load = insn & (1u << 22);
    if (popc == 3 || (popc == 1 && !load)) return false;
    m->pair = true;
    m->rt2 = (insn >> 10) & 31;
    m->size = popc == 2 ? 8 : 4;
    m->load = load;
    m->sign_extend = popc == 1;
    m->to64 = popc != 0;
    if (type == 1 || type == 3) {
      m->writeback = true;
      int64_t imm7 = (insn >> 15) & 0x7f;
      if (imm7 & 0x40) imm7 -= 0x80;
      m->offset = imm7 * (int64_t)m->size;
    }
    return true;
  }
  return false;
}

bool xh_decode_sys(uint32_t insn, xh_sys_insn *s)
{
  if ((insn & 0xffd00000) != 0xd5100000) return false;      // mrs/msr with op0 = 2 or 3
  s->read = insn & (1u << 21);
  s->op0 = 2 + ((insn >> 19) & 1);
  s->op1 = (insn >> 16) & 7;
  s->crn = (insn >> 12) & 15;
  s->crm = (insn >> 8) & 15;
  s->op2 = (insn >> 5) & 7;
  s->rt = insn & 31;
  return true;
}

// iOS user code reads its thread-specific data base with `mrs xN, TPIDRRO_EL0` (0xd53bd060 | N).
// Linux leaves that register 0 and user space cannot write it, so the host keeps the base in
// TPIDR_EL0 (`mrs xN, TPIDR_EL0` is 0xd53bd040 | N) and rewrites the reads when the kernel maps a
// page executable. The risk is a data word in text that happens to equal the encoding.
//
// iOS itself uses TPIDR_EL0 for something else: XNU keeps the CPU number in its low 12 bits and
// _os_cpu_number() reads it to pick a per-CPU slot (libmalloc's magazines, libdispatch). With the TSD
// base there the slot index would be garbage, so those reads become `mov xN, #0`: every thread
// says CPU 0, which is always a valid slot (the number is only a hint: a thread can be moved right
// after reading it). A write of TPIDR_EL0 would destroy the TSD base and becomes a nop.
// Each word is classified by its original value, so one pass is right; a second pass over the same
// page is not (it would zero the TSD reads): the kernel fixes a page once, when it is first entered
// executable, and only pages of code (the patterns are also plain data words in a data page).
// A host with no seccomp (qemu-user) cannot trap a task's `svc`: Linux, or qemu, would run it as its
// own system call. There, text_fixup also turns iOS's `svc #0x80` into an undefined instruction
// (XH_SVC_MARK), and xh_thread_run reports that trap as the system call it stands for.
bool xh_text_fixup_svc;
bool xh_text_fixup_depac;     // main.c: depac mode: the pointer-authentication instructions of the page become plain ones (depac.c)
bool xh_text_fixup_x1;        // main.c: x1=on: the arm64e.x1 instructions with a one-word form are rewritten (x1.c)

// text_fixup of a page: the words the code map (depac_map.c) calls code, or every word when the map does not know the page. What the
// map does not call code (a constant table, a jump table, a string, the Mach-O header) is data and stays as it is, even where a word of
// it looks like an instruction this function changes.
static uint32_t text_fixup_words(uint32_t *text, uint64_t first, uint64_t end, bool depac, bool x1)
{
  uint32_t count = 0;
  for (uint64_t i = first; i < end; i++) {
    uint32_t fixed = xh_textfix_word(text[i], xh_text_fixup_svc, depac, x1);
    if (fixed != text[i]) { text[i] = fixed; count++; }
  }
  return count;
}

// The first page of a Mach-O file (its header, then the first instructions) is validated again at every exec by a path that hashes the page
// as it is in memory, not as hosted_text_original() gives it back (found 2026-12-13: "CODE SIGNING: mount[11]: invalid initial page at
// offset 0", posix_spawn 85, the second time /sbin/mount was run, once a paciasp in that page was a nop). A page that starts with a
// Mach-O magic keeps its PAC words: they run as they are (a CPU without PAC: the SIGILL emulator does them, one trap each; a
// CPU with PAC and depac forced: they sign and authenticate together, which they only fail to do for a function that straddles the page end).
// Everything else of such a page is fixed as on a phone with PAC: a read of TPIDRRO_EL0 left there gives 0 on Linux and does not trap. It was left
// too until 2026-12-30, unseen while a page was 4 KiB; with asoft-vm-16k=1 the page is a program's first 16 KiB, and logd's code there wrote
// to 0 + 0x3d0: iOS 27 ended on every phone without PAC ("logd exited", app issues 1490, 1498, 1502).
// x1 without depac: in the same pages (a Mach-O header page, a listed page with no code range) the x1 words are left to the SIGILL
// emulator, which signs and checks with the thread's keys as the rewrite would have; svc and TPIDR are fixed there as always.
uint64_t xh_text_fixup_headers;     // pages left alone for that reason (main.c logs the count)
bool xh_text_fixup_keep_headers;    // set by main.c when the host's PAC keys are off: only then are they left alone (what is not made plain cannot sign or check)

static uint32_t text_fixup_page(uint32_t *text, uint64_t size, bool *x1_code)
{
  // (a dylib of the dyld shared cache starts with a Mach-O header too, at the start of a page, flag MH_DYLIB_IN_CACHE: its first instructions are
  // in that page and no exec hashes it: those pages are fixed like all others)
  const bool header = size >= 28 && (text[0] == 0xfeedfacfu || text[0] == 0xfeedfaceu) && !(text[6] & 0x80000000u);
  if (header && xh_text_fixup_depac && xh_text_fixup_keep_headers) {
    __atomic_fetch_add(&xh_text_fixup_headers, 1, __ATOMIC_RELAXED);
    return text_fixup_words(text, 0, size / 4, false, false);
  }
  const uint16_t *ranges;
  uint32_t nranges;
  // a listed page with no code range at all is a header page of a Mach-O (pacscan): left alone only where that is safe (xh_text_fixup_keep_headers)
  const bool listed = xh_codemap_lookup(text, size, &ranges, &nranges);
  const bool x1 = xh_text_fixup_x1 && (xh_text_fixup_depac || !(header || (listed && nranges == 0)));
  *x1_code = x1;
  if (listed && (nranges > 0 || xh_text_fixup_keep_headers)) {
    if (nranges == 0) return text_fixup_words(text, 0, size / 4, false, false);
    uint32_t count = 0;
    for (uint32_t r = 0; r < nranges; r++) count += text_fixup_words(text, ranges[2 * r], ranges[2 * r + 1], xh_text_fixup_depac, x1);
    return count;
  }
  return text_fixup_words(text, 0, size / 4, xh_text_fixup_depac, x1);
}

int xh_x1_islands_fd = -1;      // main.c: the islands' memfd when x1=on has a table of them (x1_table.h)

// Which words the fixup changes, as one number: the same number means the same words. A cache table (cachefile.h) lists the pages that stay
// as the file has them; it is made on a PC by this same code (tools/cachefile/fixpages.c) and is only good for a fixup that changes nothing more.
// Not a proof: every top half of an instruction with every bits 15:10 is tried, with four values of bits 9:0 that the fixed words of x1.c and textfix.h have.
uint64_t xh_text_fixup_id(bool depac, bool x1)
{
  static const uint32_t low[4] = { 0x3fe, 0x3ff, 0x01f, 0x060 };
  static uint32_t page[1024], was[1024];
  const bool old_depac = xh_text_fixup_depac, old_x1 = xh_text_fixup_x1, old_svc = xh_text_fixup_svc;
  uint64_t h = 0xcbf29ce484222325ull;
  const int islands = xh_x1_islands_fd;     // the pages below are made up: no page of a cache is among them
  if (!depac && !x1) return 0;              // the plain fixup: what every table without an id was made for
  xh_text_fixup_depac = depac; xh_text_fixup_x1 = x1; xh_text_fixup_svc = false; xh_x1_islands_fd = -1;
  for (uint32_t top = 0; top < 0x10000; top += 4) {
    for (uint32_t i = 0; i < 1024; i++) page[i] = was[i] = (top + (i >> 8)) << 16 | ((i >> 2) & 63) << 10 | low[i & 3];
    if (!xh_text_fixup(page, sizeof page)) continue;
    for (uint32_t i = 0; i < 1024; i++) if (page[i] != was[i]) h = (h ^ was[i]) * 0x100000001b3ull;
  }
  xh_text_fixup_depac = old_depac; xh_text_fixup_x1 = old_x1; xh_text_fixup_svc = old_svc; xh_x1_islands_fd = islands;
  return h ? h : 1;
}

uint32_t xh_text_fixup(uint32_t *text, uint64_t size)
{
  bool x1 = false;
  if (xh_x1_islands_fd < 0) return text_fixup_page(text, size, &x1);
  // The CSSC words of the page get their islands: looked up by the page as Apple wrote it, put in place last.
  x1_fix fix;
  x1_table_find(text, size, &fix);
  const uint32_t count = text_fixup_page(text, size, &x1);
  if (!x1) memset(fix.entry, 0, sizeof fix.entry);
  const uint64_t at = (uint64_t)((const uint8_t *)text - g_mem.host);
  return count + x1_table_apply(text, &fix, at < g_mem.size && !(at % X1_TABLE_PAGE) ? at / X1_TABLE_PAGE : ~0ull);
}
