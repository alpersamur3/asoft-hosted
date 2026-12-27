// SPDX-License-Identifier: MIT
// See x1_island.h. Encodings: Arm ARM (DDI 0487) C6.2 and C7.2, checked by running them (tools/x1/islandrun.c) and against llvm-objdump
// (tools/x1/check_llvm.py --islands).
#include "x1_island.h"
#include "x1.h"

uint32_t x1_branch(uint64_t at, uint64_t to)
{
  const int64_t d = (int64_t)(to - at);
  if ((d & 3) || d < -0x8000000 || d > 0x7fffffc) return 0;
  return 0x14000000u | ((uint32_t)(d >> 2) & 0x3ffffffu);
}

unsigned x1_island_emit(uint32_t insn, unsigned choice, uint64_t site, uint64_t island, uint32_t *out)
{
  const uint32_t sf = insn & 0x80000000u, rd = insn & 31, rn = insn >> 5 & 31, rm = insn >> 16 & 31;
  const x1_class c = x1_classify(insn);
  uint32_t w[X1_ISLAND_MAX];
  unsigned n = 0;
  if (choice == X1_ISLAND_NONE || rd == 31 || !x1_is_cssc(insn)) return 0;
  if ((c == X1_CNT) != (choice != X1_ISLAND_PLAIN)) return 0;
  switch (c) {
    case X1_CTZ:
      w[n++] = 0x5ac00000u | sf | rn << 5 | rd;                                      // rbit
      w[n++] = 0x5ac01000u | sf | rd << 5 | rd;                                      // clz
      break;
    case X1_CNT: {
      const uint32_t v = X1_ISLAND_VREG(choice);
      w[n++] = (sf ? 0x9e670000u : 0x1e270000u) | rn << 5 | v;                       // fmov d, x / s, w
      w[n++] = 0x0e205800u | v << 5 | v;                                             // cnt v.8b
      w[n++] = 0x0e31b800u | v << 5 | v;                                             // addv b, v.8b
      w[n++] = 0x1e260000u | v << 5 | rd;                                            // fmov w, s
      break;
    }
    case X1_ABS:
      if (rn == 31) return 0;                                                        // 31 is sp for cmp #imm
      w[n++] = 0x7100001fu | sf | rn << 5;                                           // cmp rn, #0
      w[n++] = 0x5a800400u | sf | rn << 16 | 5u << 12 | rn << 5 | rd;                // csneg rd, rn, rn, pl
      break;
    default: {
      // the condition under which the result is rn: ge, le, hs, ls
      const uint32_t cond = c == X1_SMAX ? 10 : c == X1_SMIN ? 13 : c == X1_UMAX ? 2 : 9;
      const uint32_t pick = sf | cond << 12 | rn << 5 | rd;
      if (insn & 0x08000000u) {                                                      // two registers
        w[n++] = 0x6b00001fu | sf | rm << 16 | rn << 5;                              // cmp rn, rm
        w[n++] = 0x1a800000u | rm << 16 | pick;                                      // csel
        break;
      }
      const uint32_t imm8 = insn >> 10 & 0xff;
      const bool negative = (c == X1_SMAX || c == X1_SMIN) && (imm8 & 0x80);
      const uint32_t size = negative ? 256 - imm8 : imm8;                            // |imm|
      if (rn == 31) return 0;
      w[n++] = (negative ? 0x3100001fu : 0x7100001fu) | sf | size << 10 | rn << 5;   // cmn / cmp rn, #|imm|
      if (size == 0) { w[n++] = 0x1a800000u | 31u << 16 | pick; break; }             // csel rd, rn, zr
      if (size == 1) { w[n++] = (negative ? 0x5a800000u : 0x1a800400u) | 31u << 16 | pick; break; }     // csinv / csinc rd, rn, zr
      const uint32_t mov = negative ? 0x12800000u | sf | (size - 1) << 5 | rd        // movn: ~(|imm| - 1) = -|imm|
                                    : 0x52800000u | sf | size << 5 | rd;             // movz
      if (rd != rn) { w[n++] = mov; w[n++] = 0x1a800000u | rd << 16 | pick; }
      else {
        if (!sf) w[n++] = 0x2a0003e0u | rn << 16 | rd;                               // mov wd, wd: a result that stays rn has its upper half cleared too
        w[n++] = 0x54000000u | 2u << 5 | cond;                                       // b.cond over the mov
        w[n++] = mov;
      }
      break;
    }
  }
  if (!x1_branch(site, island) || !(w[n] = x1_branch(island + 4 * n, site + 4))) return 0;
  n++;
  if (out) for (unsigned i = 0; i < n; i++) out[i] = w[i];
  return n;
}

bool x1_island_unwind(const uint32_t *words, unsigned n, uint64_t x[31], uint64_t *pc)
{
  unsigned i = 0;
  while (i < n && words[i] >> 26 != 5) i++;                                          // the branch back
  if (i == n) return false;
  const uint64_t after = *pc + 4 * i + (uint64_t)((int64_t)((uint64_t)words[i] << 38) >> 36);
  if (i && (words[0] & 0x7ffffc00u) == 0x5ac01000u) {
    // ctz after its rbit: rn may be gone (rd = rn); the clz is done here. clz reads and writes rd.
    const unsigned rd = words[0] & 31;
    const bool wide = words[0] >> 31;
    uint64_t v = wide ? x[rd] : x[rd] << 32;
    unsigned count = 0;
    while (count < (wide ? 64u : 32u) && !(v >> 63)) { v <<= 1; count++; }
    x[rd] = count;
    i = 0;
  }
  *pc = i ? after - 4 : after;
  return true;
}
