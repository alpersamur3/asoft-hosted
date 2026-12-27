// SPDX-License-Identifier: MIT
// One 4 KiB page of a made-up shared cache with CSSC words, for the island tests: the test kernel runs it in a task (testkernel-x1-islands),
// mkx1table.c makes its table. Freestanding.
#ifndef X1_ISLANDS_FIXTURE_H
#define X1_ISLANDS_FIXTURE_H
#include <stdint.h>

#define FX_BASE 0x180000000ull
#define FX_PAGE 0x10u                  // of the cache
#define FX_GAP 0x187800000ull          // 120 MiB away: near the reach of a branch
#define FX_GAP_SIZE 0x4000u
#define FX_MAX_SLIDE 0x20000000ull
#define FX_SLIDE 0x1234c000ull         // where the test kernel puts it
#define FX_ROUNDS 3000000ull           // about 90 million CSSC words
#define FX_ROUNDS_TRAPPED 20000ull     // the same without islands, each a SIGILL
#define FX_MUL 0x5851f42d4c957f2dull
#define FX_ADD 0x14057b7ef767814full

#define FX_R(op, sf, d, n, m) ((op) | (uint32_t)(sf) << 31 | (uint32_t)(m) << 16 | (n) << 5 | (d))
#define FX_CTZ(sf, d, n) FX_R(0x5ac01800u, sf, d, n, 0)
#define FX_CNT(sf, d, n) FX_R(0x5ac01c00u, sf, d, n, 0)
#define FX_ABS(sf, d, n) FX_R(0x5ac02000u, sf, d, n, 0)
#define FX_SMAX(sf, d, n, m) FX_R(0x1ac06000u, sf, d, n, m)
#define FX_UMAX(sf, d, n, m) FX_R(0x1ac06400u, sf, d, n, m)
#define FX_SMIN(sf, d, n, m) FX_R(0x1ac06800u, sf, d, n, m)
#define FX_UMIN(sf, d, n, m) FX_R(0x1ac06c00u, sf, d, n, m)
#define FX_I(op, sf, d, n, i) ((op) | (uint32_t)(sf) << 31 | ((uint32_t)(i) & 0xff) << 10 | (n) << 5 | (d))
#define FX_SMAXI(sf, d, n, i) FX_I(0x11c00000u, sf, d, n, i)
#define FX_UMAXI(sf, d, n, i) FX_I(0x11c40000u, sf, d, n, i)
#define FX_SMINI(sf, d, n, i) FX_I(0x11c80000u, sf, d, n, i)
#define FX_UMINI(sf, d, n, i) FX_I(0x11cc0000u, sf, d, n, i)
#define FX_MIX (0xca000000u | 3 << 16 | 10 << 5 | 10), 0x8b0a094au       // eor x10, x10, x3 ; add x10, x10, x10, lsl #2

// x0: state, x1: rounds, x10: result, x11, x12: the generator's constants. Every CSSC result goes to x3 and into x10.
static const uint32_t fx_code[] = {
  0x9b0b3000u,                                                  // madd x0, x0, x11, x12
  FX_CTZ(1, 3, 0), FX_MIX, FX_CTZ(0, 3, 0), FX_MIX,
  0xd34dfc03u, FX_CTZ(1, 3, 3), FX_MIX,                         // lsr x3, x0, #13: rd = rn
  0x531b6803u, FX_CTZ(0, 3, 3), FX_MIX,                         // lsl w3, w0, #5
  FX_ABS(1, 3, 0), FX_MIX, FX_ABS(0, 3, 0), FX_MIX,
  0xaa0003e3u, FX_ABS(1, 3, 3), FX_MIX,                         // mov x3, x0
  FX_SMAX(1, 3, 0, 10), FX_MIX, FX_SMIN(1, 3, 0, 10), FX_MIX, FX_UMAX(1, 3, 0, 10), FX_MIX, FX_UMIN(1, 3, 0, 10), FX_MIX,
  FX_SMAX(0, 3, 0, 10), FX_MIX, FX_SMIN(0, 3, 0, 10), FX_MIX, FX_UMAX(0, 3, 0, 10), FX_MIX, FX_UMIN(0, 3, 0, 10), FX_MIX,
  0xaa0003e3u, FX_UMIN(1, 3, 3, 10), FX_MIX, 0xaa0003e3u, FX_SMAX(1, 3, 10, 3), FX_MIX,
  0x9378fc03u,                                                  // asr x3, x0, #56: a small signed number
  FX_SMAXI(1, 3, 3, -7), FX_MIX,
  0x13001c03u, FX_SMINI(0, 3, 3, 16), FX_MIX,                   // sxtb w3, w0
  0x53001c03u, FX_UMAXI(0, 3, 3, 77), FX_MIX,                   // uxtb w3, w0
  0x53001c03u, FX_UMINI(1, 3, 3, 200), FX_MIX,
  FX_SMAXI(1, 3, 0, 0), FX_MIX, FX_SMINI(1, 3, 0, 0), FX_MIX, FX_UMAXI(1, 3, 0, 1), FX_MIX, FX_SMINI(1, 3, 0, 1), FX_MIX,
  FX_SMAXI(0, 3, 0, -1), FX_MIX, FX_SMINI(0, 3, 0, -128), FX_MIX, FX_UMINI(0, 3, 0, 255), FX_MIX,
  FX_CNT(1, 3, 0), FX_MIX, FX_CNT(0, 3, 0), FX_MIX,
  0xd1000421u,                                                  // sub x1, x1, #1
  0,                                                            // cbnz x1, the first word (fx_fill)
  FX_CNT(1, 4, 10),                                             // the one left to SIGILL (the table says so)
  0xd4200020u,                                                  // brk #1
};
#define FX_WORDS (sizeof fx_code / sizeof *fx_code)
#define FX_LOOP_END (FX_WORDS - 3)

static inline void fx_fill(uint32_t *page)
{
  for (unsigned i = 0; i < 1024; i++) page[i] = 0xd503201fu;
  for (unsigned i = 0; i < FX_WORDS; i++) page[i] = fx_code[i];
  page[FX_LOOP_END] = 0xb5000001u | ((uint32_t)-(int32_t)FX_LOOP_END & 0x7ffffu) << 5;
  page[1000] = FX_CTZ(1, 9, 9);        // data that looks like one: choice 0
}

static inline uint64_t fx_ctz(uint64_t v, unsigned bits) { unsigned n = 0; while (n < bits && !(v & 1)) { v >>= 1; n++; } return n; }
static inline uint64_t fx_cnt(uint64_t v) { uint64_t n = 0; for (; v; v &= v - 1) n++; return n; }
// What the program leaves in x10 (and x4: the number of ones in it).
static inline uint64_t fx_expected(uint64_t state, uint64_t rounds)
{
  uint64_t r = 0;
#define MIX(v) do { r ^= (uint64_t)(v); r += r << 2; } while (0)
#define PICK(a, op, b) ((a) op (b) ? (a) : (b))
  while (rounds--) {
    state = state * FX_MUL + FX_ADD;
    const int64_t s = (int64_t)state;
    const uint32_t w = (uint32_t)state;
    const int32_t sw = (int32_t)w;
    MIX(fx_ctz(state, 64)); MIX(fx_ctz(w, 32)); MIX(fx_ctz(state >> 13, 64)); MIX(fx_ctz(w << 5, 32));
    MIX(s < 0 ? -state : state); MIX(sw < 0 ? (uint32_t)-w : w); MIX(s < 0 ? -state : state);
    MIX(PICK(s, >, (int64_t)r)); MIX(PICK(s, <, (int64_t)r)); MIX(PICK(state, >, r)); MIX(PICK(state, <, r));
    MIX((uint32_t)PICK(sw, >, (int32_t)r)); MIX((uint32_t)PICK(sw, <, (int32_t)r)); MIX(PICK(w, >, (uint32_t)r)); MIX(PICK(w, <, (uint32_t)r));
    MIX(PICK(state, <, r)); MIX(PICK((int64_t)r, >, s));
    const int64_t small = s >> 56;
    MIX(PICK(small, >, -7)); MIX((uint32_t)PICK((int32_t)(int8_t)w, <, 16)); MIX(PICK(w & 0xff, >, 77u)); MIX(PICK(w & 0xff, <, 200u));
    MIX(PICK(s, >, 0)); MIX(PICK(s, <, 0)); MIX(PICK(state, >, 1u)); MIX(PICK(s, <, 1));
    MIX((uint32_t)PICK(sw, >, -1)); MIX((uint32_t)PICK(sw, <, -128)); MIX(PICK(w, <, 255u));
    MIX(fx_cnt(state)); MIX(fx_cnt(w));
  }
#undef MIX
#undef PICK
  return r;
}
#endif
