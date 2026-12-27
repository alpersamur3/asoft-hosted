// SPDX-License-Identifier: MIT
// depac: the pointer-authentication instructions of arm64e, as a CPU without PAC (Armv8.0-8.2) sees them.
//
// The HINT-space ones (paciasp, autiasp, pacibsp, autibsp, xpaclri, pacia1716, ...) are NOPs there. On a CPU WITH
// pointer authentication they are not NOPs: they sign and authenticate with the real keys, so they are made NOPs
// too (DEPAC_HINT), or a paciasp would sign x30 and the plain ret that replaces retaa would return through it.
// The others are UNDEFINED on such a CPU: this file finds them (depac_classify), turns each into the plain instruction
// that does the same without signatures (depac_rewrite, one word for one word), and for the few that have no such
// word (an LDRAA offset a plain load cannot reach) emulates them from a SIGILL (depac_emulate).
//
// Meaning kept: with no signature ever made, a pointer is always its own plain value, so "sign" and "authenticate"
// and "strip" are the identity, an authenticated branch is a branch and an authenticated load is a load.
#ifndef XNUHOST_DEPAC_H
#define XNUHOST_DEPAC_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
  DEPAC_NONE = 0,    // not a PAC instruction
  DEPAC_SIGN,        // pacia pacib pacda pacdb + z forms          -> nop
  DEPAC_AUTH,        // autia autib autda autdb + z forms          -> nop
  DEPAC_STRIP,       // xpaci xpacd                                -> nop
  DEPAC_PACGA,       // pacga xd, xn, xm                           -> eor xd, xn, xm
  DEPAC_BR,          // braa brab braaz brabz                      -> br xn
  DEPAC_BLR,         // blraa blrab blraaz blrabz                  -> blr xn
  DEPAC_RET,         // retaa retab                                -> ret
  DEPAC_ERET,        // eretaa eretab                              -> eret
  DEPAC_LDR,         // ldraa ldrab (offset, pre-index)            -> ldr / ldur, or a trap
  DEPAC_HINT,        // paciasp pacibsp autiasp autibsp paciaz ... xpaclri pacia1716 ... -> nop (a NOP on a CPU without PAC, real signing on one with)
  DEPAC_LDAPR,       // ldapr[bh] (RCpc, Armv8.3, not PAC)          -> ldar[bh]: stronger ordering, same result. Armv8.2 cores lack it too
  DEPAC_CLASSES
} depac_class;

typedef enum { DEPAC_KEEP = 0, DEPAC_REWRITTEN, DEPAC_TRAP } depac_result;

depac_class depac_classify(uint32_t insn);
const char *depac_class_name(depac_class c);
const char *depac_mnemonic(uint32_t insn);   // "braa", "ldrab", ...; NULL for DEPAC_NONE

// DEPAC_KEEP: not PAC, *out untouched. DEPAC_REWRITTEN: *out is the replacement. DEPAC_TRAP: PAC instruction
// with no one-word plain equivalent: leave it, the host must emulate it from SIGILL.
depac_result depac_rewrite(uint32_t insn, uint32_t *out);

// Rewrites every PAC word of `size` bytes of code in place. counts[] (DEPAC_CLASSES entries, may be NULL) gets the
// number of words found per class; returns the number of words changed; *traps (may be NULL) the DEPAC_TRAP ones.
uint32_t depac_rewrite_code(uint32_t *text, uint64_t size, uint64_t counts[DEPAC_CLASSES], uint64_t *traps);

// Emulation for a SIGILL on an instruction depac_rewrite() could not change (or on JIT code). x[0..30] are the
// registers, x[31] the stack pointer; *pc the address of the instruction. `load` reads `size` (1, 2, 4 or 8) bytes at an address, zero-extended
// (false: the access faults; the caller turns that into the fault it would have been). On success the registers and *pc
// are those after the instruction. Returns false for anything that is not a PAC instruction.
bool depac_emulate(uint32_t insn, uint64_t x[32], uint64_t *pc, bool (*load)(uint64_t addr, unsigned size, uint64_t *value, void *ctx), void *ctx);

// corecrypto's integrity seal (depac_seal.c): HMAC-SHA256, key {0}, of a __TEXT,__text section, as fipspost_post_integrity computes it.
// After the text is rewritten the 32 bytes of __TEXT,__fips_hmacs must hold this value for the new text, or the FIPS POST panics.
void depac_sha256(const uint8_t *data, size_t n, uint8_t out[32]);
void depac_fips_hmac(const uint8_t *text, size_t n, uint8_t out[32]);

#endif
