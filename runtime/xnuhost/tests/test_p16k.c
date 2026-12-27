// Host test of include/xnuhost/fill_run.h (how far one fault may map).
#include <stdio.h>
#include "xnuhost/fill_run.h"

static unsigned checks, failed;
#define CHECK(x) do { checks++; if (!(x)) { failed++; printf("test_p16k.c:%d: %s\n", __LINE__, #x); } } while (0)
#define R 1u
#define W 2u
#define X 4u
#define END 0x7e00000000ull

static xh_fill_entry table[16];                 // the entries of [0x100000000, +64 KiB)
static xh_fill_entry walk(void *ctx, uint64_t va) { (void)ctx; const uint64_t i = (va - 0x100000000ull) >> 12; return i < 16 ? table[i] : (xh_fill_entry){ 0, 0 }; }
static xh_fill_range run(unsigned page, uint32_t access, uint64_t span) { return xh_fill_run(walk, NULL, 0x100000000ull + page * 0x1000ull + 0x123, access, span, END); }
static int is(xh_fill_range r, unsigned page, unsigned pages, uint64_t pa, uint32_t prot)
{ return r.va == 0x100000000ull + page * 0x1000ull && r.size == pages * 0x1000ull && r.pa == pa && r.prot == prot; }

// The rule by definition: no larger range around the fault, inside its window, satisfies it, and every page of the range does.
static void check_against_definition(unsigned page, uint32_t access, uint64_t span)
{
  const xh_fill_range r = run(page, access, span);
  const xh_fill_entry e = table[page];
  if (!e.prot || (access & ~e.prot)) { CHECK(r.size == 0); return; }
  const unsigned n = (unsigned)(span >> 12), base = page & ~(n - 1);
  unsigned lo = page, hi = page + 1;
  while (lo > base && table[lo - 1].prot == e.prot && table[lo - 1].pa == e.pa - (page - lo + 1) * 0x1000ull) lo--;
  while (hi < base + n && table[hi].prot == e.prot && table[hi].pa == e.pa + (hi - page) * 0x1000ull) hi++;
  CHECK(is(r, lo, hi - lo, table[lo].pa, e.prot));
}

static uint32_t seed = 12345;
static uint32_t next(void) { seed = seed * 1103515245u + 12345u; return seed >> 16; }

static void test_fill(void)
{
  for (unsigned i = 0; i < 16; i++) table[i] = (xh_fill_entry){ 0x900000 + (i / 4) * 0x40000ull + (i % 4) * 0x1000ull, R | W };
  for (unsigned i = 0; i < 4; i++) CHECK(is(run(4 + i, R, 0x4000), 4, 4, 0x940000, R | W));          // any part gives the whole VM page
  CHECK(is(run(5, R, 0x1000), 5, 1, 0x941000, R | W) && is(run(5, R, 0), 5, 1, 0x941000, R | W) && is(run(5, R, 0x3000), 5, 1, 0x941000, R | W));   // off
  CHECK(is(run(5, R, 0x8000), 4, 4, 0x940000, R | W));                                               // the next VM page's frame does not follow
  CHECK(run(5, X, 0x4000).size == 0);                                                                // the entry does not allow the access
  table[6].prot = R;                                                                                 // one part read-only
  CHECK(is(run(4, W, 0x4000), 4, 2, 0x940000, R | W) && is(run(6, R, 0x4000), 6, 1, 0x942000, R) && is(run(7, W, 0x4000), 7, 1, 0x943000, R | W));
  CHECK(run(6, W, 0x4000).size == 0);
  table[6].prot = 0;                                                                                 // one part gone, or waiting for its reference fault
  CHECK(is(run(5, R, 0x4000), 4, 2, 0x940000, R | W) && run(6, R, 0x4000).size == 0);
  table[6] = (xh_fill_entry){ 0x7000, R | W };                                                       // one part with a frame of its own
  CHECK(is(run(5, R, 0x4000), 4, 2, 0x940000, R | W) && is(run(6, R, 0x4000), 6, 1, 0x7000, R | W));
  table[4] = (xh_fill_entry){ 0x942000, R | W }; table[5] = (xh_fill_entry){ 0x941000, R | W };      // frames in a row downwards: not a run
  CHECK(is(run(5, R, 0x4000), 5, 1, 0x941000, R | W));
  CHECK(xh_fill_run(walk, NULL, 0x100000000ull, R, 0x4000, 0x100000000ull).size == 0);               // at the end of what a task may use
  CHECK(xh_fill_run(walk, NULL, 0x100000000ull, R, 0x4000, 0x100002000ull).size == 0x2000);
  for (unsigned round = 0; round < 20000; round++) {
    uint64_t pa = 0x100000;
    for (unsigned i = 0; i < 16; i++) {
      pa = next() % 4 ? pa + 0x1000 : 0x100000 + (next() % 64) * 0x1000ull;
      table[i] = (xh_fill_entry){ pa, next() % 5 ? R | W : (next() % 4 == 0 ? 0 : next() % 2 ? R : R | X) };
    }
    const unsigned page = next() % 16;
    const uint32_t access = next() % 2 ? R : W;
    check_against_definition(page, access, next() % 2 ? 0x4000 : 0x10000);
  }
}

int main(void)
{
  test_fill();
  printf("test_p16k: %u checks, %u failed\n", checks, failed);
  return failed != 0;
}
