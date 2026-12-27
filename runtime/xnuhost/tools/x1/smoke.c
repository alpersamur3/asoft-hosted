// SPDX-License-Identifier: MIT
// Smoke test of x1 on CPUs without PAuth_LR, CPA and CSSC (qemu-user 8.2: none of its CPUs has them).
//   smoke bare            run as built: must die of SIGILL
//   smoke rewrite         depac off: x1_rewrite_code over the test functions (the text fixup), the rest from SIGILL. Needs PAC.
//   smoke rewrite-depac   the same with depac on: runs without PAC
//   smoke trap            depac on: every x1 instruction emulated from SIGILL
//   smoke trap-pac        depac off, nothing rewritten: everything from SIGILL, PAuth_LR signed and checked with the keys. Needs PAC.
// Every value is compared with plain C; the exit code is 0 when all agree.
#define _GNU_SOURCE
#include "x1.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

extern char pt_start[], pt_end[];
extern uint64_t t_retaa_imm(uint64_t), t_retab_reg(uint64_t), t_auta_imm(uint64_t), t_autb_reg(uint64_t), t_171615(uint64_t, uint64_t);
extern void t_cpa(uint64_t, uint64_t, uint64_t, uint64_t *), t_cssc(uint64_t, uint64_t, uint64_t *);

static unsigned long g_emulated[X1_CLASSES];
static bool g_depac;

// the stub's signing callbacks (stub/stub.c)
static uint64_t pac_sign(bool key_b, uint64_t value, uint64_t modifier)
{
  if (key_b) __asm__ volatile(".arch_extension pauth\n pacib %0, %1" : "+r"(value) : "r"(modifier));
  else __asm__ volatile(".arch_extension pauth\n pacia %0, %1" : "+r"(value) : "r"(modifier));
  return value;
}

static bool pac_auth(bool key_b, uint64_t value, uint64_t modifier, uint64_t *out)
{
  uint64_t plain = value;
  __asm__ volatile(".arch_extension pauth\n xpaci %0" : "+r"(plain));
  if (pac_sign(key_b, plain, modifier) != value) return false;
  *out = plain;
  return true;
}

static void on_sigill(int sig, siginfo_t *info, void *vuc)
{
  (void)sig; (void)info;
  ucontext_t *uc = vuc;
  uint64_t x[32], pc = uc->uc_mcontext.pc;
  const uint32_t insn = *(uint32_t *)pc;
  memcpy(x, uc->uc_mcontext.regs, 31 * 8);
  x[31] = uc->uc_mcontext.sp;
  if (!x1_emulate(insn, g_depac, pac_sign, pac_auth, x, &pc)) {          // the callbacks are used without depac only
    dprintf(2, "SIGILL at %p insn %08x: not emulated\n", (void *)uc->uc_mcontext.pc, insn);
    _exit(3);
  }
  g_emulated[x1_classify(insn)]++;
  memcpy(uc->uc_mcontext.regs, x, 31 * 8);
  uc->uc_mcontext.sp = x[31];
  uc->uc_mcontext.pc = pc;
}

static unsigned g_values, g_bad;
static void expect(const char *what, unsigned i, uint64_t got, uint64_t want)
{
  g_values++;
  if (got != want && g_bad++ < 10) printf("BAD %s[%u]: %llx, want %llx\n", what, i, (unsigned long long)got, (unsigned long long)want);
}

#define W(v) ((uint64_t)(uint32_t)(v))
static uint64_t pop(uint64_t v) { return (uint64_t)__builtin_popcountll(v); }
static uint64_t smax64(uint64_t a, uint64_t b) { return (int64_t)a > (int64_t)b ? a : b; }
static uint64_t smin64(uint64_t a, uint64_t b) { return (int64_t)a < (int64_t)b ? a : b; }
static uint64_t smax32(uint64_t a, uint64_t b) { return W((int32_t)a > (int32_t)b ? a : b); }
static uint64_t smin32(uint64_t a, uint64_t b) { return W((int32_t)a < (int32_t)b ? a : b); }
static uint64_t umax(uint64_t a, uint64_t b) { return a > b ? a : b; }
static uint64_t umin(uint64_t a, uint64_t b) { return a < b ? a : b; }

int main(int argc, char **argv)
{
  const char *mode = argc > 1 ? argv[1] : "";
  struct sigaction sa = { .sa_sigaction = on_sigill, .sa_flags = SA_SIGINFO };
  if (strcmp(mode, "bare")) sigaction(SIGILL, &sa, NULL);
  g_depac = !strcmp(mode, "rewrite-depac") || !strcmp(mode, "trap");
  if (!strncmp(mode, "rewrite", 7)) {
    uintptr_t a = (uintptr_t)pt_start & ~4095ul, b = ((uintptr_t)pt_end + 4095) & ~4095ul;
    if (mprotect((void *)a, b - a, PROT_READ | PROT_WRITE | PROT_EXEC)) { perror("mprotect"); return 2; }
    uint64_t traps = 0;
    const uint32_t changed = x1_rewrite_code((uint32_t *)pt_start, (uint64_t)(pt_end - pt_start), g_depac, &traps);
    __builtin___clear_cache(pt_start, pt_end);
    printf("rewrite: %u words changed, %llu left for the emulator\n", changed, (unsigned long long)traps);
    if (!changed) return 2;
  }
  {                                                // PAuth_LR
    for (unsigned i = 0; i < 100; i++) {
      expect("retaasppc label", i, t_retaa_imm(i), i + 0x101);
      expect("retabsppc x5", i, t_retab_reg(i), i + 0x102);
      expect("autiasppc label", i, t_auta_imm(i), i + 0x103);
      expect("autibsppc x6", i, t_autb_reg(i), i + 0x104);
      expect("pac/aut 171615", i, t_171615(0x0000000123456780ull + i, 0xabcd), 0x0000000123456780ull + i);
    }
  }
  static const uint64_t v[] = { 0, 1, 2, 5, 0x7f, 0x80, 200, 255, 256, 0x7fffffff, 0x80000000u, 0xffffffffu, 0x100000000ull, 0x7fffffffffffffffull,
                                0x8000000000000000ull, ~0ull, (uint64_t)-3, (uint64_t)-128, (uint64_t)-129, 0x123456789abcdef0ull, 0xffffffff80000000ull };
  const unsigned nv = sizeof v / sizeof *v;
  for (unsigned i = 0; i < nv; i++) for (unsigned j = 0; j < nv; j++) {
    const uint64_t a = v[i], b = v[j], c = v[(i + j) % nv];
    uint64_t o[24] = { 0 };
    t_cpa(a, b, c, o);
    const uint64_t n = b & 0xfff;
    const uint64_t cpa[8] = { a + b, a + (b << 7), a - (b << 3), c + a * b, c - a * b, n << 4, n << 5, 64 + (n << 7) };
    for (unsigned k = 0; k < 8; k++) expect("cpa", k, o[k], cpa[k]);
    t_cssc(a, b, o);
    const uint64_t cssc[24] = {
      (int64_t)a < 0 ? 0 - a : a, W((int32_t)a < 0 ? 0 - (uint32_t)a : (uint32_t)a), pop(a), pop(W(a)),
      a ? (uint64_t)__builtin_ctzll(a) : 64, W(a) ? (uint64_t)__builtin_ctzll(W(a)) : 32, smax64(a, b), smax32(a, b),
      smin64(a, b), smin32(a, b), umax(a, b), umax(W(a), W(b)),
      umin(a, b), umin(W(a), W(b)), smax64(a, (uint64_t)-3), smin32(a, (uint64_t)-128),
      umax(a, 255), umin(W(a), 200), (int64_t)a < 0 ? 0 - a : a, smax64(a, 0) };
    for (unsigned k = 0; k < 20; k++) expect("cssc", k, o[k], cssc[k]);
  }
  printf("%s: %u values, %u wrong\n", mode, g_values, g_bad);
  printf("  emulated from SIGILL:");
  for (unsigned c = 1; c < X1_CLASSES; c++) if (g_emulated[c]) printf(" %s=%lu", x1_class_name((x1_class)c), g_emulated[c]);
  printf("\n");
  return g_bad != 0;
}
