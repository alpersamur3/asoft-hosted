// SPDX-License-Identifier: MIT
// See depac.h. Encodings: Arm ARM (DDI 0487) C6.2 (PACIA..., AUTIA..., XPACI, PACGA, BRAA..., RETAA, ERETAA, LDRAA).
#include "depac.h"
#include <stddef.h>

#define NOP 0xd503201fu

#ifndef DEPAC_FREESTANDING          // the task stub has no data section: no tables of names there
static const char *const names1[16] = { "pacia", "pacib", "pacda", "pacdb", "autia", "autib", "autda", "autdb",
                                        "paciza", "pacizb", "pacdza", "pacdzb", "autiza", "autizb", "autdza", "autdzb" };

#endif

// opcode bits 15:10 of the data-processing (1 source) group with opcode2 = 00001 (bits 20:16), sf = 1, S = 0.
static bool is_dp1(uint32_t insn) { return (insn & 0xffff0000u) == 0xdac10000u; }

// The HINT-space PAC instructions: xpaclri (#7), pacia1716 (#8), pacib1716 (#10), autia1716 (#12), autib1716 (#14), paciaz (#24), paciasp (#25),
// pacibz (#26), pacibsp (#27), autiaz (#28), autiasp (#29), autibz (#30), autibsp (#31). On a CPU without PAC they are NOPs, on one with PAC
// they really sign and authenticate: they must be NOPs here too, or a retaa rewritten to a plain ret returns through a signed x30.
static bool is_hint_pac(uint32_t insn)
{
  if ((insn & 0xfffff01fu) != 0xd503201fu) return false;
  unsigned imm = (insn >> 5) & 0x7f;
  return imm == 7 || imm == 8 || imm == 10 || imm == 12 || imm == 14 || (imm >= 24 && imm <= 31);
}

depac_class depac_classify(uint32_t insn)
{
  if (is_hint_pac(insn)) return DEPAC_HINT;
  if (is_dp1(insn)) {
    unsigned op = (insn >> 10) & 0x3f, rn = (insn >> 5) & 31;
    if (op < 8) return op < 4 ? DEPAC_SIGN : DEPAC_AUTH;                       // Rn is the modifier
    if (op >= 8 && op < 16 && rn == 31) return op < 12 ? DEPAC_SIGN : DEPAC_AUTH;   // z forms: Rn = 31
    if ((op == 16 || op == 17) && rn == 31) return DEPAC_STRIP;                // xpaci, xpacd
    return DEPAC_NONE;
  }
  if ((insn & 0xffe0fc00u) == 0x9ac03000u) return DEPAC_PACGA;
  // branch register: opc 4 bits 24:21, op2 = 11111, op3 = 00001 A (bit 11) M (bit 10)
  if ((insn & 0xfedff800u) == 0xd61f0800u) {                                   // bit 24 = Z/not-Z, bit 21 = BL, bit 10 = key
    bool zero = !(insn & (1u << 24)), bl = insn & (1u << 21);
    if (zero && (insn & 31) != 31) return DEPAC_NONE;                          // braaz/blraaz need Rm = 31
    return bl ? DEPAC_BLR : DEPAC_BR;
  }
  if (insn == 0xd65f0bffu || insn == 0xd65f0fffu) return DEPAC_RET;
  if (insn == 0xd69f0bffu || insn == 0xd69f0fffu) return DEPAC_ERET;
  if ((insn & 0x3ffffc00u) == 0x38bfc000u) return DEPAC_LDAPR;
  if ((insn & 0xff200400u) == 0xf8200400u) return DEPAC_LDR;                   // ldraa/ldrab, V = 0 (bit 26 is in the mask)
  return DEPAC_NONE;
}

#ifndef DEPAC_FREESTANDING
const char *depac_class_name(depac_class c)
{
  static const char *const n[DEPAC_CLASSES] = { "none", "pac*", "aut*", "xpac*", "pacga", "br[ab]a[z]", "blr[ab]a[z]", "ret[ab]", "eret[ab]", "ldra[ab]", "hint pac", "ldapr[bh]" };
  return c < DEPAC_CLASSES ? n[c] : "?";
}

const char *depac_mnemonic(uint32_t insn)
{
  switch (depac_classify(insn)) {
    case DEPAC_SIGN: case DEPAC_AUTH: return names1[(insn >> 10) & 15];
    case DEPAC_HINT: switch ((insn >> 5) & 0x7f) { case 7: return "xpaclri"; case 8: return "pacia1716"; case 10: return "pacib1716"; case 12: return "autia1716"; case 14: return "autib1716"; case 24: return "paciaz"; case 25: return "paciasp"; case 26: return "pacibz"; case 27: return "pacibsp"; case 28: return "autiaz"; case 29: return "autiasp"; case 30: return "autibz"; default: return "autibsp"; }
    case DEPAC_STRIP: return insn & 0x400 ? "xpacd" : "xpaci";
    case DEPAC_PACGA: return "pacga";
    case DEPAC_BR: return (insn & (1u << 24)) ? ((insn & 0x400) ? "brab" : "braa") : ((insn & 0x400) ? "brabz" : "braaz");
    case DEPAC_BLR: return (insn & (1u << 24)) ? ((insn & 0x400) ? "blrab" : "blraa") : ((insn & 0x400) ? "blrabz" : "blraaz");
    case DEPAC_RET: return (insn & 0x400) ? "retab" : "retaa";
    case DEPAC_ERET: return (insn & 0x400) ? "eretab" : "eretaa";
    case DEPAC_LDR: return (insn & (1u << 23)) ? "ldrab" : "ldraa";
    case DEPAC_LDAPR: return (insn >> 30) == 0 ? "ldaprb" : (insn >> 30) == 1 ? "ldaprh" : "ldapr";
    default: return NULL;
  }
}

#endif

// ldraa/ldrab Xt, [Xn, #simm]{!}: simm = sext(S:imm9) * 8
static int64_t ldra_offset(uint32_t insn)
{
  int64_t v = ((insn >> 12) & 0x1ff) | (((insn >> 22) & 1) << 9);
  if (v & 0x200) v -= 0x400;
  return v * 8;
}

depac_result depac_rewrite(uint32_t insn, uint32_t *out)
{
  uint32_t rn = (insn >> 5) & 31, rd = insn & 31, rm = (insn >> 16) & 31;
  switch (depac_classify(insn)) {
    case DEPAC_NONE: return DEPAC_KEEP;
    case DEPAC_SIGN: case DEPAC_AUTH: case DEPAC_STRIP: case DEPAC_HINT: *out = NOP; return DEPAC_REWRITTEN;
    case DEPAC_PACGA: *out = 0xca000000u | (rm << 16) | (rn << 5) | rd; return DEPAC_REWRITTEN;   // eor xd, xn, xm
    case DEPAC_BR: *out = 0xd61f0000u | (rn << 5); return DEPAC_REWRITTEN;
    case DEPAC_BLR: *out = 0xd63f0000u | (rn << 5); return DEPAC_REWRITTEN;
    case DEPAC_RET: *out = 0xd65f03c0u; return DEPAC_REWRITTEN;
    case DEPAC_ERET: *out = 0xd69f03e0u; return DEPAC_REWRITTEN;
    case DEPAC_LDAPR: *out = 0x08dffc00u | (insn & 0xc0000000u) | (rn << 5) | rd; return DEPAC_REWRITTEN;   // ldar[bh]
    case DEPAC_LDR: {
      int64_t off = ldra_offset(insn);
      if (insn & (1u << 11)) {                                    // pre-index: ldr xt, [xn, #imm9]!
        if (off < -256 || off > 255) return DEPAC_TRAP;
        *out = 0xf8400c00u | (((uint32_t)off & 0x1ff) << 12) | (rn << 5) | rd;
      } else if (off >= 0) {                                      // ldr xt, [xn, #imm12 * 8]
        *out = 0xf9400000u | ((uint32_t)(off >> 3) << 10) | (rn << 5) | rd;
      } else if (off >= -256) {                                   // ldur xt, [xn, #imm9]
        *out = 0xf8400000u | (((uint32_t)off & 0x1ff) << 12) | (rn << 5) | rd;
      } else {
        return DEPAC_TRAP;
      }
      return DEPAC_REWRITTEN;
    }
    default: return DEPAC_KEEP;
  }
}

uint32_t depac_rewrite_code(uint32_t *text, uint64_t size, uint64_t counts[DEPAC_CLASSES], uint64_t *traps)
{
  uint32_t changed = 0;
  for (uint64_t i = 0; i < size / 4; i++) {
    depac_class c = depac_classify(text[i]);
    if (c == DEPAC_NONE) continue;
    if (counts) counts[c]++;
    uint32_t out;
    depac_result r = depac_rewrite(text[i], &out);
    if (r == DEPAC_REWRITTEN) { text[i] = out; changed++; }
    else if (r == DEPAC_TRAP && traps) (*traps)++;
  }
  return changed;
}

bool depac_emulate(uint32_t insn, uint64_t x[32], uint64_t *pc, bool (*load)(uint64_t, unsigned, uint64_t *, void *), void *ctx)
{
  depac_class c = depac_classify(insn);
  uint32_t rn = (insn >> 5) & 31, rd = insn & 31, rm = (insn >> 16) & 31;
  uint64_t next = *pc + 4;
  if (c == DEPAC_NONE) return false;
  switch (c) {
    case DEPAC_SIGN: case DEPAC_AUTH: case DEPAC_STRIP: case DEPAC_HINT: break;
    case DEPAC_PACGA: if (rd != 31) x[rd] = (rn == 31 ? 0 : x[rn]) ^ (rm == 31 ? 0 : x[rm]); break;   // register 31 is xzr here
    case DEPAC_BR: next = rn == 31 ? 0 : x[rn]; break;
    case DEPAC_BLR: { uint64_t t = rn == 31 ? 0 : x[rn]; x[30] = *pc + 4; next = t; break; }
    case DEPAC_RET: next = x[30]; break;
    case DEPAC_LDAPR: {                                            // not PAC: a plain load is as strong as ldapr needs
      uint64_t v;
      if (!load(rn == 31 ? x[31] : x[rn], 1u << (insn >> 30), &v, ctx)) return false;
      if (rd != 31) x[rd] = v;
      break;
    }
    case DEPAC_ERET: return false;                                 // EL1 only: the hosted kernel never executes one
    case DEPAC_LDR: {
      int64_t off = ldra_offset(insn);
      uint64_t addr = x[rn] + (uint64_t)off, v;                   // the offset is applied first in both forms
      if (!load(addr, 8, &v, ctx)) return false;
      if (insn & (1u << 11)) x[rn] = addr;                         // pre-index writeback; rt == rn there is unpredictable
      if (rd != 31) x[rd] = v;
      break;
    }
    default: return false;
  }
  *pc = next;
  return true;
}
