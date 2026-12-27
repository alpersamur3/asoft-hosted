// SPDX-License-Identifier: MIT
// Smoke test of depac on a CPU with and without pointer authentication.
//   smoke            run as built (needs PAC: the checks use pac*/aut*/braa/... directly)
//   smoke rewrite    first rewrite the test functions in place with depac_rewrite_code (what xnuhost's text fixup does)
//                    and emulate what cannot be rewritten from SIGILL: runs on a CPU without PAC
//   smoke trap       emulate every PAC instruction from SIGILL (the kernel-context path of xnuhost)
// All three print the same lines.
#define _GNU_SOURCE
#include "depac.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

extern char pt_start[], pt_end[];
extern uint64_t t_signauth(uint64_t, uint64_t), t_strip(uint64_t), t_braa(void), t_braa_both(void), t_blraa(void *), t_ldra(uint64_t *), t_ldra_far(uint64_t *), t_pacga(uint64_t, uint64_t),
    t_pacga_same(uint64_t, uint64_t), t_ldapr(void *);

static unsigned long g_emulated;
static bool loadn(uint64_t addr, unsigned size, uint64_t *v, void *ctx)
{
  (void)ctx;
  *v = size == 1 ? *(volatile uint8_t *)addr : size == 2 ? *(volatile uint16_t *)addr : size == 4 ? *(volatile uint32_t *)addr : *(volatile uint64_t *)addr;
  return true;
}

static void on_sigill(int sig, siginfo_t *info, void *vuc)
{
  (void)sig; (void)info;
  ucontext_t *uc = vuc;
  uint64_t x[32], pc = uc->uc_mcontext.pc;
  memcpy(x, uc->uc_mcontext.regs, 31 * 8);
  x[31] = uc->uc_mcontext.sp;
  if (!depac_emulate(*(uint32_t *)pc, x, &pc, loadn, NULL)) {
    dprintf(2, "SIGILL at %p insn %08x: not emulated\n", (void *)uc->uc_mcontext.pc, *(uint32_t *)uc->uc_mcontext.pc);
    _exit(3);
  }
  g_emulated++;
  memcpy(uc->uc_mcontext.regs, x, 31 * 8);
  uc->uc_mcontext.sp = x[31];
  uc->uc_mcontext.pc = pc;
}

int main(int argc, char **argv)
{
  const char *mode = argc > 1 ? argv[1] : "";
  struct sigaction sa = { .sa_sigaction = on_sigill, .sa_flags = SA_SIGINFO };
  sigaction(SIGILL, &sa, NULL);
  if (!strcmp(mode, "bare")) signal(SIGILL, SIG_DFL);
  if (!strcmp(mode, "rewrite")) {
    uintptr_t a = (uintptr_t)pt_start & ~4095ul, b = ((uintptr_t)pt_end + 4095) & ~4095ul;
    if (mprotect((void *)a, b - a, PROT_READ | PROT_WRITE | PROT_EXEC)) { perror("mprotect"); return 2; }
    uint64_t counts[DEPAC_CLASSES] = { 0 }, traps = 0;
    uint32_t changed = depac_rewrite_code((uint32_t *)pt_start, (uint64_t)(pt_end - pt_start), counts, &traps);
    __builtin___clear_cache(pt_start, pt_end);
    printf("rewrite: %u words changed, %llu left for the emulator\n", changed, (unsigned long long)traps);
    if (!changed) return 2;
  }
  uint64_t data[512];
  for (int i = 0; i < 512; i++) data[i] = 100 + i;
  printf("signauth  %llx\n", (unsigned long long)t_signauth(0x0000000123456780ull, 0xabcd));
  printf("strip     %llx\n", (unsigned long long)t_strip(0x0000000123456780ull));
  printf("braa      %llx\n", (unsigned long long)t_braa());
  printf("braa_both %llx\n", (unsigned long long)t_braa_both());
  extern uint64_t t_plain7(void);
  printf("blraa     %llx\n", (unsigned long long)t_blraa((void *)t_plain7));
  printf("ldra      %llu\n", (unsigned long long)t_ldra(data + 256));
  printf("ldra_far  %llu\n", (unsigned long long)t_ldra_far(data + 150));
  printf("pacga     %llu %llu\n", (unsigned long long)t_pacga(0x1000, 0x2000), (unsigned long long)t_pacga_same(0x1000, 0x2000));
  printf("ldapr     %llu\n", (unsigned long long)t_ldapr(data + 3));
  if (g_emulated) printf("(emulated from SIGILL: %lu)\n", g_emulated);
  return 0;
}
uint64_t t_plain7(void) { return 7; }
