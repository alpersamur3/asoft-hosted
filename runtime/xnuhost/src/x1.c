// SPDX-License-Identifier: MIT
// See x1.h. Encodings: Arm ARM (DDI 0487) C6.2, checked against llvm-mc / llvm-objdump (tools/x1/check_llvm.py).
// Freestanding and without data: the task stub includes this file.
#include "x1.h"
#include <stddef.h>

#define X1_NOP 0xd503201fu
#define X1_RET 0xd65f03c0u

x1_class x1_classify(uint32_t insn)
{
  // PAuth_LR: the fixed words (Rd = 30, Rn = 31)
  if ((insn & 0xffff0000u) == 0xdac10000u) {
    if (insn == 0xdac1a3feu || insn == 0xdac183feu || insn == 0xdac1a7feu || insn == 0xdac187feu) return X1_SIGN;
    if (insn == 0xdac18bfeu || insn == 0xdac18ffeu) return X1_PAC171615;
    if (insn == 0xdac1bbfeu || insn == 0xdac1bffeu) return X1_AUT171615;
    if ((insn & 0xfffffc1fu) == 0xdac1901eu || (insn & 0xfffffc1fu) == 0xdac1941eu) return X1_AUTSPPC;     // autiasppc xn
    return X1_NONE;
  }
  if ((insn & 0xffc0001fu) == 0xf380001fu) return X1_AUTSPPC;                    // autiasppc/autibsppc label (bit 21 = key)
  if ((insn & 0xffc0001fu) == 0x5500001fu) return X1_RETSPPC;                    // retaasppc/retabsppc label
  if ((insn & 0xfffffbe0u) == 0xd65f0be0u) return (insn & 31) != 31 ? X1_RETSPPC : X1_NONE;   // retaasppc xm; Rm = 31 is retaa/retab
  // CPA
  if ((insn & 0xffe0e000u) == 0x9a002000u) return X1_ADDPT;
  if ((insn & 0xffe0e000u) == 0xda002000u) return X1_SUBPT;
  if ((insn & 0xffe08000u) == 0x9b600000u) return X1_MADDPT;
  if ((insn & 0xffe08000u) == 0x9b608000u) return X1_MSUBPT;
  // CSSC, one source (bit 31 = sf)
  if ((insn & 0x7ffffc00u) == 0x5ac02000u) return X1_ABS;
  if ((insn & 0x7ffffc00u) == 0x5ac01c00u) return X1_CNT;
  if ((insn & 0x7ffffc00u) == 0x5ac01800u) return X1_CTZ;
  // CSSC, two registers (bits 11:10) and register with imm8 (bits 19:18): smax, umax, smin, umin
  unsigned op;
  if ((insn & 0x7fe0f000u) == 0x1ac06000u) op = (insn >> 10) & 3;
  else if ((insn & 0x7ff00000u) == 0x11c00000u) op = (insn >> 18) & 3;
  else return X1_NONE;
  return op == 0 ? X1_SMAX : op == 1 ? X1_UMAX : op == 2 ? X1_SMIN : X1_UMIN;
}

#ifndef DEPAC_FREESTANDING          // the task stub has no data section: no tables of names there
const char *x1_class_name(x1_class c)
{
  static const char *const n[X1_CLASSES] = { "none", "pac*sppc", "pac*171615", "aut*171615", "aut*sppc", "ret*sppc",
                                             "addpt", "subpt", "maddpt", "msubpt", "abs", "cnt", "ctz", "smax", "smin", "umax", "umin" };
  return c < X1_CLASSES ? n[c] : "?";
}
#endif

// The B key of a PAuth_LR instruction: bit 21 in the label forms (bits 31:24 = 0xf3 autia/autib, 0x55 reta/retb), else bit 10.
static bool x1_key_b(uint32_t insn) { return (insn >> 24) == 0xf3 || (insn >> 24) == 0x55 ? insn & (1u << 21) : insn & 0x400; }

x1_result x1_rewrite(uint32_t insn, bool depac, uint32_t *out)
{
  const uint32_t rd = insn & 31, rn = (insn >> 5) & 31, rm = (insn >> 16) & 31;
  const x1_class c = x1_classify(insn);
  switch (c) {
    case X1_NONE: return X1_KEEP;
    case X1_SIGN: *out = depac ? X1_NOP : x1_key_b(insn) ? 0xd503237fu : 0xd503233fu; return X1_REWRITTEN;         // pacibsp : paciasp
    case X1_PAC171615: *out = depac ? X1_NOP : x1_key_b(insn) ? 0xd503215fu : 0xd503211fu; return X1_REWRITTEN;    // pacib1716 : pacia1716
    case X1_AUT171615: *out = depac ? X1_NOP : x1_key_b(insn) ? 0xd50321dfu : 0xd503219fu; return X1_REWRITTEN;    // autib1716 : autia1716
    case X1_AUTSPPC: *out = depac ? X1_NOP : x1_key_b(insn) ? 0xd50323ffu : 0xd50323bfu; return X1_REWRITTEN;      // autibsp : autiasp
    case X1_RETSPPC: *out = depac ? X1_RET : x1_key_b(insn) ? 0xd65f0fffu : 0xd65f0bffu; return X1_REWRITTEN;      // retab : retaa
    case X1_ADDPT: case X1_SUBPT: {
      const uint32_t shift = (insn >> 10) & 7, sub = c == X1_SUBPT ? 0x40000000u : 0;
      const uint32_t regs = (rm << 16) | (shift << 10) | (rn << 5) | rd;
      if (rd != 31 && rn != 31) *out = 0x8b000000u | sub | regs;                  // shifted register
      else if (shift <= 4) *out = 0x8b206000u | sub | regs;                       // extended register, uxtx: SP as rd or rn
      else return X1_TRAP;
      return X1_REWRITTEN;
    }
    case X1_MADDPT: case X1_MSUBPT: *out = 0x9b000000u | (insn & 0x001fffffu); return X1_REWRITTEN;              // bit 15 = subtract
    default: return X1_TRAP;
  }
}

uint32_t x1_rewrite_code(uint32_t *text, uint64_t size, bool depac, uint64_t *traps)
{
  uint32_t changed = 0;
  for (uint64_t i = 0; i < size / 4; i++) {
    uint32_t out;
    const x1_result r = x1_rewrite(text[i], depac, &out);
    if (r == X1_REWRITTEN) { text[i] = out; changed++; }
    else if (r == X1_TRAP && traps) (*traps)++;
  }
  return changed;
}

// cnt without the builtin: the stub is built for general registers only and links no libgcc.
static uint64_t x1_popcount(uint64_t v)
{
  v -= (v >> 1) & 0x5555555555555555ull;
  v = (v & 0x3333333333333333ull) + ((v >> 2) & 0x3333333333333333ull);
  v = (v + (v >> 4)) & 0x0f0f0f0f0f0f0f0full;
  return (v * 0x0101010101010101ull) >> 56;
}

bool x1_emulate(uint32_t insn, bool depac, x1_sign_fn sign, x1_auth_fn auth, uint64_t x[32], uint64_t *pc)
{
  const uint32_t rd = insn & 31, rn = (insn >> 5) & 31, rm = (insn >> 16) & 31;
  const x1_class c = x1_classify(insn);
  uint64_t next = *pc + 4;
  if (c == X1_NONE) return false;
  switch (c) {
    case X1_SIGN: case X1_PAC171615: case X1_AUT171615: case X1_AUTSPPC: case X1_RETSPPC: {
      if (depac) { if (c == X1_RETSPPC) next = x[30]; break; }            // nothing is signed: a nop, or a plain ret
      if (!sign || !auth) return false;
      const bool b = x1_key_b(insn);
      uint64_t plain;
      if (c == X1_SIGN) x[30] = sign(b, x[30], x[31]);
      else if (c == X1_PAC171615) x[17] = sign(b, x[17], x[16]);
      else if (c == X1_AUT171615) { if (!auth(b, x[17], x[16], &plain)) return false; x[17] = plain; }
      else {
        if (!auth(b, x[30], x[31], &plain)) return false;
        if (c == X1_RETSPPC) next = plain;                                // as retaa: x30 itself is not written
        else x[30] = plain;
      }
      break;
    }
    case X1_ADDPT: case X1_SUBPT: {                                       // rd and rn: 31 is SP; rm: 31 is xzr
      const uint64_t b = (rm == 31 ? 0 : x[rm]) << ((insn >> 10) & 7);
      x[rd] = c == X1_ADDPT ? x[rn] + b : x[rn] - b;
      break;
    }
    case X1_MADDPT: case X1_MSUBPT: {                                     // every register: 31 is xzr
      const uint32_t ra = (insn >> 10) & 31;
      const uint64_t a = ra == 31 ? 0 : x[ra], p = (rn == 31 ? 0 : x[rn]) * (rm == 31 ? 0 : x[rm]);
      if (rd != 31) x[rd] = c == X1_MADDPT ? a + p : a - p;
      break;
    }
    default: {                                                            // CSSC; every register: 31 is zr
      const bool wide = insn >> 31;
      const uint64_t mask = wide ? ~0ull : 0xffffffffull, sign = wide ? 1ull << 63 : 1ull << 31;
      const uint64_t a = (rn == 31 ? 0 : x[rn]) & mask;
      uint64_t r;
      if (c == X1_ABS) r = a & sign ? 0 - a : a;
      else if (c == X1_CNT) r = x1_popcount(a);
      else if (c == X1_CTZ) r = a ? x1_popcount((a & (0 - a)) - 1) : wide ? 64 : 32;
      else {
        const bool is_signed = c == X1_SMAX || c == X1_SMIN, is_max = c == X1_SMAX || c == X1_UMAX;
        uint64_t b;
        if (insn & 0x08000000u) b = rm == 31 ? 0 : x[rm];                 // two registers
        else {                                                            // imm8, signed for smax and smin
          b = (insn >> 10) & 0xff;
          if (is_signed && (b & 0x80)) b |= ~0xffull;
        }
        b &= mask;
        const uint64_t bias = is_signed ? sign : 0;                       // flipping the sign bit orders signed values as unsigned
        r = ((a ^ bias) > (b ^ bias)) == is_max ? a : b;
      }
      if (rd != 31) x[rd] = r & mask;                                     // a W result zero-extends
      break;
    }
  }
  *pc = next;
  return true;
}
