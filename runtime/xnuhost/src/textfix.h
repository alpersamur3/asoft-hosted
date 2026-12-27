// SPDX-License-Identifier: MIT
// The per-word rewrite of the host's text fixup (insn.c: xh_text_fixup), as one inline function: the same words
// are made by xnuhost when a page of code is first mapped executable and by tools/depac/pacscan when it works out
// what the guest's page will hold (the corecrypto seal, the code map).
#ifndef XNUHOST_TEXTFIX_H
#define XNUHOST_TEXTFIX_H
#include "depac.h"
#include "x1.h"

#ifndef XH_SVC_MARK
#define XH_SVC_MARK 0x00005c80u        // udf #0x5c80: what the fixup leaves in place of `svc #0x80` without seccomp
#endif

// The word the fixup leaves in place of w. svc: turn `svc #0x80` into XH_SVC_MARK (a host with no seccomp); depac: pointer
// authentication made plain; x1: the arm64e.x1 instructions that have a one-word form (x1.h). Each word is classified by its original value, so one pass is right.
static inline uint32_t xh_textfix_word(uint32_t w, bool svc, bool depac, bool x1)
{
  if (svc && w == 0xd4001001u) return XH_SVC_MARK;
  if (x1) {
    uint32_t plain;
    if (x1_rewrite(w, depac, &plain) == X1_REWRITTEN) return plain;
  }
  if (depac) {
    uint32_t plain;
    if (depac_rewrite(w, &plain) == DEPAC_REWRITTEN) return plain;
  }
  uint32_t insn = w & 0xffffffe0u, rt = w & 31;
  if (insn == 0xd53bd060u) return 0xd53bd040u | rt;            // mrs xN, TPIDRRO_EL0 -> mrs xN, TPIDR_EL0
  if (insn == 0xd53bd040u) return 0xd2800000u | rt;            // mrs xN, TPIDR_EL0   -> mov xN, #0
  if (insn == 0xd51bd040u) return 0xd503201fu;                 // msr TPIDR_EL0, xN   -> nop
  return w;
}
#endif
