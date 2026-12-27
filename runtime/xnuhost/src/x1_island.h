// SPDX-License-Identifier: MIT
// CSSC islands: a CSSC word (x1.h: abs, cnt, ctz, smax, smin, umax, umin) has no one-word form, so up to now every execution was
// a SIGILL. With an island the word becomes a `b` to a few plain instructions that do the same and branch back to the word after it:
//
//   ctz            rbit rd, rn ; clz rd, rd
//   abs            cmp rn, #0 ; csneg rd, rn, rn, pl
//   min/max        cmp rn, rm ; csel rd, rn, rm, cond
//   min/max #imm   cmp (cmn) rn, #imm ; csel, csinc or csinv with xzr for 0, 1, -1 ; else mov rd, #imm ; csel rd, rn, rd, cond, and with
//                  rd = rn, which leaves no free register: cmp ; (mov wd, wd ;) b.cond past the mov ; mov rd, #imm
//   cnt            fmov dV, xn ; cnt vV.8b, vV.8b ; addv bV, vV.8b ; fmov wd, sV
//
// Abs, min and max destroy the flags, cnt a vector register: whether they are free at the word is what tools/x1/x1islands proves,
// offline, over the whole dyld shared cache; its answer is the word's `choice` (below) in the table (x1_table.h). The islands lie in the
// gaps the cache's layout leaves between its text chunks, so both branches are relative and do not depend on the cache's slide.
//
// The guest never sees an island. A thread stopped inside one (an interrupt) is put back to the word, or to the word after it, before its
// state is handed over (x1_island_unwind): restartable ranges (objc_msgSend, os_unfair_lock's and malloc's), backtraces and crash
// reports see the code Apple wrote. That needs every island to keep what the word reads until its last instruction (the mov wd, wd clears
// bits a 32-bit word does not read, in a register it writes); only ctz with rd = rn does not, and is finished by hand.
//
// Freestanding, no data: the task stub includes x1_island.c.
#ifndef XNUHOST_X1_ISLAND_H
#define XNUHOST_X1_ISLAND_H
#include <stdbool.h>
#include <stdint.h>

// A CSSC word's choice, 4 bits in the table.
#define X1_ISLAND_NONE 0u           // stays: emulated from SIGILL
#define X1_ISLAND_PLAIN 1u          // the flags are free (ctz: nothing is needed)
#define X1_ISLAND_V(v) ((v) - 14u)  // cnt: 2..15 = v16..v29 is free
#define X1_ISLAND_VREG(c) ((c) + 14u)
#define X1_ISLAND_MAX 6             // words of the longest island (cnt is 5)

static inline bool x1_is_cssc(uint32_t w)
{
  return (w & 0x7ffffc00u) == 0x5ac02000u || (w & 0x7ffff800u) == 0x5ac01800u ||         // abs : ctz, cnt
         (w & 0x7fe0f000u) == 0x1ac06000u || (w & 0x7ff00000u) == 0x11c00000u;           // two registers : imm8
}

// The island of the CSSC word `insn` at `site`, to stand at `island`: writes at most X1_ISLAND_MAX words, the branch back last, and
// returns their number; 0 when this word cannot have one with this choice (a result thrown away, xzr as the source of an immediate form,
// a branch out of reach). out may be NULL: only the number.
unsigned x1_island_emit(uint32_t insn, unsigned choice, uint64_t site, uint64_t island, uint32_t *out);
// `b to` for the word at `at`; 0 when out of reach (+-128 MiB).
uint32_t x1_branch(uint64_t at, uint64_t to);

// The thread stopped at *pc, which is inside an island whose words from there on are at `words` (n of them, at least up to the branch back):
// x[] and *pc become what they are before the original word, or after it. False (nothing changed) when no branch back is among them.
bool x1_island_unwind(const uint32_t *words, unsigned n, uint64_t x[31], uint64_t *pc);

#endif
