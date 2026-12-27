// SPDX-License-Identifier: MIT
// Runs the CSSC islands (src/x1_island.c) on an AArch64 CPU (qemu-user or a real one; CSSC itself is not needed) and compares all of x0-x30 and
// sp with x1_emulate, the emulator they replace: every register combination, every immediate, edge values, every free vector register.
// Then the same with the thread stopped before each word of the island and put back by x1_island_unwind: the original word, run then (or
// not, when the island had finished), must give the same. Exit code 0 when all agree.
#include "x1.h"
#include "x1_island.h"
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#define SLOT 32                                   // words per site and its island
#define SLOTS 1024
static uint32_t *g_code;                          // [entry code][exit code] then slots
typedef struct { uint64_t x[32], host_sp; } state;

// run(state, entry): the state is the stack pointer while the test runs, so that all of x0-x30 are free. Tests that name sp do not exist (31 is xzr).
void run(state *s, void *site);
__asm__(".text\n.globl run\nrun:\n  stp x29, x30, [sp, #-96]!\n  stp x19, x20, [sp, #16]\n  stp x21, x22, [sp, #32]\n  stp x23, x24, [sp, #48]\n"
        "  stp x25, x26, [sp, #64]\n  stp x27, x28, [sp, #80]\n  mov x2, sp\n  str x2, [x0, #256]\n  mov sp, x0\n  ret x1\n");

static unsigned long g_islands, g_runs, g_unwinds;
static uint64_t rnd_state = 88172645463325252ull;
static uint64_t rnd(void) { rnd_state ^= rnd_state << 13; rnd_state ^= rnd_state >> 7; rnd_state ^= rnd_state << 17; return rnd_state; }
static const uint64_t edge[] = { 0, 1, 2, ~0ull, ~1ull, 0x7f, 0x80, 0xff, 0x100, ~0x7full, ~0x80ull, 0x7fffffff, 0x80000000, 0xffffffff, 0x100000000ull, 0xffffffff80000000ull,
                                 0x7fffffffffffffffull, 0x8000000000000000ull, 0x5555555555555555ull, 0x00ff00000000ff00ull };
#define EDGES (sizeof edge / sizeof *edge)

// Per slot: 16 words that load x0-x30 from [sp] (ldp ... ; the last two), then the site, the word after it (a branch to the common exit), the island.
static bool one(uint32_t insn, unsigned choice, unsigned pairs)
{
  static unsigned slot;
  uint32_t *c = g_code + 64 + (slot++ % SLOTS) * SLOT;
  unsigned n = 0;
  for (unsigned r = 0; r < 30; r += 2) c[n++] = 0xa9400000u | (r / 2 * 2) << 15 | (r + 1) << 10 | 31 << 5 | r;   // ldp xr, xr+1, [sp, #8r]
  c[n++] = 0xf94003feu | 30 << 10;                                                                              // ldr x30, [sp, #240]
  uint32_t *site = c + n;
  uint32_t *island = site + 2;
  site[0] = x1_branch((uint64_t)site, (uint64_t)island);
  site[1] = x1_branch((uint64_t)(site + 1), (uint64_t)g_code);
  uint32_t words[X1_ISLAND_MAX];
  const unsigned k = x1_island_emit(insn, choice, (uint64_t)site, (uint64_t)island, words);
  if (!k || k != x1_island_emit(insn, choice, 0, 0, NULL)) { printf("no island for %08x choice %u\n", insn, choice); return false; }
  g_islands++;
  const unsigned rd = insn & 31, rn = insn >> 5 & 31, rm = insn >> 16 & 31;
  // stop = k: the whole island; else stopped before its word `stop`
  for (unsigned stop = k + 1; stop-- > 0;) {
    for (unsigned i = 0; i < k; i++) island[i] = i == stop ? x1_branch((uint64_t)(island + i), (uint64_t)g_code) : words[i];
    __builtin___clear_cache((char *)c, (char *)(c + SLOT));
    for (unsigned p = 0; p < (stop == k ? pairs : pairs > 40 ? 40 : 4); p++) {
      state s, want;
      for (unsigned r = 0; r < 31; r++) s.x[r] = rnd();
      const uint64_t a = p < EDGES * EDGES && pairs > 40 ? p / EDGES : rnd() % (EDGES + 2), b = p < EDGES * EDGES && pairs > 40 ? p % EDGES : rnd() % (EDGES + 2);
      if (rn < 31 && a < EDGES) s.x[rn] = edge[a];
      if (rm < 31 && !(insn & 0x08000000u) && b < EDGES) s.x[rm] = edge[b];
      if (p % 7 == 3 && rm < 31 && rn < 31) s.x[rm] = s.x[rn];
      want = s;
      uint64_t sp = (uint64_t)&s, pc = (uint64_t)site;
      want.x[31] = sp;
      if (!x1_emulate(insn, true, NULL, NULL, want.x, &pc) || pc != (uint64_t)(site + 1)) { printf("not emulated: %08x\n", insn); return false; }
      const uint32_t before = insn;
      run(&s, c);
      g_runs++;
      s.x[31] = sp;
      if (stop < k) {
        uint64_t at = (uint64_t)(island + stop);
        // (unwound from the island's own words, as the stub reads them)
        uint32_t rest[X1_ISLAND_MAX];
        memcpy(rest, words + stop, (k - stop) * 4);
        if (!x1_island_unwind(rest, k - stop, s.x, &at)) { printf("%08x stopped at word %u: not unwound\n", insn, stop); return false; }
        if (at == (uint64_t)site) x1_emulate(before, true, NULL, NULL, s.x, &at);
        if (at != (uint64_t)(site + 1)) { printf("%08x stopped at word %u: pc is not the site's\n", insn, stop); return false; }
        g_unwinds++;
      }
      if (memcmp(s.x, want.x, sizeof s.x)) {
        printf("%08x %s choice %u stop %u/%u: x%u is %016" PRIx64 ", must be %016" PRIx64 "\n", insn, x1_class_name(x1_classify(insn)), choice, stop, k, rd, s.x[rd % 31], want.x[rd % 31]);
        return false;
      }
    }
  }
  return true;
}

int main(void)
{
  g_code = mmap(NULL, (64 + SLOTS * SLOT) * 4, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (g_code == MAP_FAILED) return 2;
  unsigned n = 0;                                 // the exit: x0-x30 to [sp], back to run()'s caller
  for (unsigned r = 0; r < 30; r += 2) g_code[n++] = 0xa9000000u | r << 15 | (r + 1) << 10 | 31 << 5 | r;
  static const uint32_t leave[] = { 0xf90003feu | 30 << 10, 0xf94083e0u, 0x9100001fu,                             // str x30, [sp, #240]; ldr x0, [sp, #256]; mov sp, x0
                                    0xa9414ff3u | 1 << 10, 0xa9425bf5u, 0xa94363f7u, 0xa9446bf9u, 0xa94573fbu, 0xa8c67bfdu, 0xd65f03c0u };
  memcpy(g_code + n, leave, sizeof leave);
  g_code[n + 3] = 0xa94153f3u;                                                                                    // ldp x19, x20, [sp, #16]
  __builtin___clear_cache((char *)g_code, (char *)(g_code + 64));

  bool ok = true;
  static const uint32_t two[] = { 0x1ac06000u, 0x1ac06400u, 0x1ac06800u, 0x1ac06c00u }, imm[] = { 0x11c00000u, 0x11c40000u, 0x11c80000u, 0x11cc0000u };
  for (uint32_t sf = 0; ok && sf < 2; sf++) {
    const uint32_t s = sf << 31;
    for (unsigned c = 0; ok && c < 4; c++) {
      for (uint32_t d = 0; ok && d < 31; d++) for (uint32_t a = 0; ok && a < 32; a++) for (uint32_t m = 0; ok && m < 32; m++) ok = one(two[c] | s | m << 16 | a << 5 | d, X1_ISLAND_PLAIN, 6);
      static const uint32_t shapes[][3] = { { 3, 4, 5 }, { 3, 3, 5 }, { 3, 4, 3 }, { 3, 3, 3 }, { 3, 4, 4 }, { 3, 31, 4 }, { 3, 4, 31 } };
      for (unsigned k = 0; ok && k < 7; k++) ok = one(two[c] | s | shapes[k][2] << 16 | shapes[k][1] << 5 | shapes[k][0], X1_ISLAND_PLAIN, 600);
      for (uint32_t i = 0; ok && i < 256; i++) { ok = one(imm[c] | s | i << 10 | 4 << 5 | 3, X1_ISLAND_PLAIN, 60); if (ok) ok = one(imm[c] | s | i << 10 | 3 << 5 | 3, X1_ISLAND_PLAIN, 60); }
      static const uint32_t some[] = { 0, 1, 255, 16, 0x90 };
      for (uint32_t d = 0; ok && d < 31; d++) for (uint32_t a = 0; ok && a < 31; a++) for (unsigned i = 0; ok && i < 5; i++) ok = one(imm[c] | s | some[i] << 10 | a << 5 | d, X1_ISLAND_PLAIN, 8);
    }
    for (uint32_t d = 0; ok && d < 31; d++) for (uint32_t a = 0; ok && a < 32; a++) {
      ok = one(0x5ac01800u | s | a << 5 | d, X1_ISLAND_PLAIN, 60) && (a == 31 || one(0x5ac02000u | s | a << 5 | d, X1_ISLAND_PLAIN, 60));
      for (unsigned v = 2; ok && v < 16; v++) ok = one(0x5ac01c00u | s | a << 5 | d, v, v == 2 ? 60 : 4);
    }
  }
  // what cannot have one
  ok = ok && !x1_island_emit(0x1ac0601fu, X1_ISLAND_PLAIN, 0, 0, NULL) && !x1_island_emit(0x11c043e3u, X1_ISLAND_PLAIN, 0, 0, NULL) && !x1_island_emit(0x5ac01c20u, X1_ISLAND_PLAIN, 0, 0, NULL) &&
       !x1_island_emit(0x5ac01820u, 5, 0, 0, NULL) && !x1_island_emit(0x5ac01820u, X1_ISLAND_NONE, 0, 0, NULL) && !x1_island_emit(0xd503201fu, X1_ISLAND_PLAIN, 0, 0, NULL) &&
       !x1_island_emit(0x5ac01820u, X1_ISLAND_PLAIN, 0x10000000, 0x20000000, NULL);
  printf("islandrun: %s: %lu islands, %lu runs, %lu of them stopped inside and put back\n", ok ? "all agree with x1_emulate" : "FAILED", g_islands, g_runs, g_unwinds);
  return ok ? 0 : 1;
}
