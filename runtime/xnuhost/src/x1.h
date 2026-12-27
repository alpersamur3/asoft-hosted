// SPDX-License-Identifier: MIT
// x1: the instructions an arm64e.x1 userland (FEAT_PAuth_LR, FEAT_CPA, FEAT_CSSC) adds that our CPUs lack. They have ordinary
// pointer authentication, so x1 is switched on and off by itself: with depac on or off.
//
// PAuth_LR (paciasppc, autiasppc, retaasppc, ...: a PC as a second diversifier) becomes the plain PAC form, and with depac on
// a nop or a plain ret, so nothing signs or authenticates. CPA scalar (addpt, subpt, maddpt, msubpt: pointer arithmetic, checked
// only where the OS turns CPTA on) becomes add, sub, madd, msub. Both are one word for one word (x1_rewrite), except addpt/subpt
// with SP and a shift above 4, which no add or sub can hold. CSSC (abs, cnt, ctz, smax, smin, umax, umin) has no one-word
// form: it stays and is emulated from SIGILL (x1_emulate).
//
// No instruction here is claimed by depac_classify as well (tests/test_xnuhost.c checks), so the order of the two does not matter.
#ifndef XNUHOST_X1_H
#define XNUHOST_X1_H
#include <stdbool.h>
#include <stdint.h>

typedef enum {
  X1_NONE = 0,
  X1_SIGN,           // paciasppc pacnbiasppc pacibsppc pacnbibsppc  -> paciasp pacibsp (depac: nop)
  X1_PAC171615,      // pacia171615 pacib171615                      -> pacia1716 pacib1716 (depac: nop)
  X1_AUT171615,      // autia171615 autib171615                      -> autia1716 autib1716 (depac: nop)
  X1_AUTSPPC,        // autiasppc autibsppc (immediate, register)    -> autiasp autibsp (depac: nop)
  X1_RETSPPC,        // retaasppc retabsppc (immediate, register)    -> retaa retab (depac: ret)
  X1_ADDPT,          // addpt                                        -> add
  X1_SUBPT,          // subpt                                        -> sub
  X1_MADDPT,         // maddpt                                       -> madd
  X1_MSUBPT,         // msubpt                                       -> msub
  X1_ABS,            // the CSSC ones: emulated
  X1_CNT,
  X1_CTZ,
  X1_SMAX,           // register and immediate forms, 32 and 64 bit
  X1_SMIN,
  X1_UMAX,
  X1_UMIN,
  X1_CLASSES
} x1_class;

typedef enum { X1_KEEP = 0, X1_REWRITTEN, X1_TRAP } x1_result;

x1_class x1_classify(uint32_t insn);
const char *x1_class_name(x1_class c);       // host tools only (not in the stub)

// X1_KEEP: not an x1 instruction, *out untouched. X1_REWRITTEN: *out is the replacement. X1_TRAP: an x1 instruction with no
// one-word equivalent (CSSC, addpt/subpt with SP and lsl > 4): leave it, it is emulated from SIGILL. depac: as depac mode.
x1_result x1_rewrite(uint32_t insn, bool depac, uint32_t *out);

// Rewrites every x1 word of `size` bytes of code in place that has a one-word form. Returns the number of words changed;
// *traps (may be NULL) is increased by the number of X1_TRAP ones.
uint32_t x1_rewrite_code(uint32_t *text, uint64_t size, bool depac, uint64_t *traps);

// Emulation from SIGILL, of the trapped ones and of rewritable ones the page rewrite did not reach. x[0..30] are the
// registers, x[31] the stack pointer; *pc the address of the instruction. None of these reads or writes memory or NZCV.
// Without depac a PAuth_LR instruction does what its one-word rewrite does, with the thread's own keys, through `sign`
// (pacia, or pacib when key_b) and `auth` (autia / autib that returns false instead of faulting): x30 with SP, x17 with x16.
// So a function may have its prologue rewritten and its epilogue emulated, or the other way round.
// Returns false, with nothing changed, for anything that is not an x1 instruction, for a PAuth_LR one without depac when
// sign or auth is NULL, and when auth says no: the caller lets the fault through as the illegal instruction it is.
typedef uint64_t (*x1_sign_fn)(bool key_b, uint64_t value, uint64_t modifier);
typedef bool (*x1_auth_fn)(bool key_b, uint64_t value, uint64_t modifier, uint64_t *out);
bool x1_emulate(uint32_t insn, bool depac, x1_sign_fn sign, x1_auth_fn auth, uint64_t x[32], uint64_t *pc);

#endif
