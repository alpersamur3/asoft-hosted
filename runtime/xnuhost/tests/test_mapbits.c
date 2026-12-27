// Host test of src/mapbits.h (unmap-skip): the bitmap's rules, and a randomized model of xh_task_map / xh_task_unmap's use of it:
// whatever the model's "host process" has mapped is always covered by a set bit, so a skipped unmap never skips a mapped page.
#include "mapbits.h"
#include <stdio.h>
#include <assert.h>

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)
#define TOP 0x7e00000000ull
#define PG 0x1000ull

int main(void)
{
  xh_mapbits b; memset(&b, 0, sizeof b);
  // never mapped: nothing may be mapped anywhere
  CHECK(!xb_any(&b, 0, PG) && !xb_any(&b, 0x180000000ull, 0x4000000ull) && !xb_any(&b, 0, TOP));
  // map then unmap
  xb_set(&b, TOP, 0x180004000ull, PG);
  CHECK(xb_any(&b, 0x180004000ull, PG));
  CHECK(!xb_any(&b, 0x180003000ull, PG) && !xb_any(&b, 0x180005000ull, PG));            // neighbours
  CHECK(xb_any(&b, 0x180000000ull, 0x10000));                                           // partial overlap of a larger range
  CHECK(xb_any(&b, 0x180000000ull, 0x4000000ull));                                      // a whole 64 MiB range around it
  xb_clear(&b, 0x180004000ull, PG);
  CHECK(!xb_any(&b, 0x180004000ull, PG));                                               // unmap after unmap is skipped
  CHECK(!xb_any(&b, 0x180000000ull, 0x4000000ull));
  // a range across a chunk boundary (32 MiB) and 64-bit word boundaries
  const uint64_t edge = 3ull << XB_CHUNK_SHIFT;
  xb_set(&b, TOP, edge - 2 * PG, 4 * PG);
  CHECK(xb_any(&b, edge - 2 * PG, PG) && xb_any(&b, edge - PG, PG) && xb_any(&b, edge, PG) && xb_any(&b, edge + PG, PG));
  CHECK(!xb_any(&b, edge - 3 * PG, PG) && !xb_any(&b, edge + 2 * PG, PG));
  xb_clear(&b, edge - PG, 2 * PG);
  CHECK(xb_any(&b, edge - 2 * PG, PG) && !xb_any(&b, edge - PG, 2 * PG) && xb_any(&b, edge + PG, PG));
  // a large map (whole words and chunks), then a range inside it
  xb_set(&b, TOP, 0x100000000ull, 0x20000000ull);                                       // 512 MiB
  CHECK(xb_any(&b, 0x100000000ull + 0x12345000ull, PG) && xb_any(&b, 0x100000000ull + 0x20000000ull - PG, PG));
  CHECK(!xb_any(&b, 0x100000000ull + 0x20000000ull, PG) && !xb_any(&b, 0x100000000ull - PG, PG));
  xb_clear(&b, 0x100000000ull, 0x20000000ull);
  CHECK(!xb_any(&b, 0x100000000ull, 0x20000000ull));
  CHECK(!b.all);
  // the conservative cases: a range too large to track, past the user range, and a range that cannot be tracked at all, all disable skipping
  xb_set(&b, TOP, 0x10000000ull, XB_MAX_SET + PG);
  CHECK(b.all && xb_any(&b, 0x50000000ull, PG) && xb_any(&b, 0, PG));
  xb_clear(&b, 0, TOP);
  CHECK(xb_any(&b, 0x50000000ull, PG));                                                 // clearing does not undo `all`
  xb_free(&b);
  CHECK(!b.all && !b.chunk && !xb_any(&b, 0x50000000ull, PG));                          // a new task starts clean
  xb_set(&b, TOP, TOP - PG, 2 * PG);
  CHECK(b.all);
  xb_free(&b);
  // randomized: the model's mapped pages are always inside the set bits; a skipped unmap never skips a mapped page
  enum { NP = 20000 };
  static uint8_t mapped[NP];                                                           // the "host process": pages of [base, base + NP pages) mapped
  const uint64_t base = (5ull << XB_CHUNK_SHIFT) - 7000 * PG;                            // crosses a chunk boundary
  uint64_t seed = 12345, skipped = 0, delivered = 0;
  for (int step = 0; step < 300000; step++) {
    seed = seed * 6364136223846793005ull + 1442695040888963407ull;
    unsigned r = (unsigned)(seed >> 33);
    uint64_t first = r % NP, len = 1 + (r >> 8) % ((r & 0x300) ? 3 : 200);
    if (first + len > NP) len = NP - first;
    uint64_t va = base + first * PG, size = len * PG;
    const unsigned kind = (r >> 20) % 10;
    if (kind < 4) { xb_set(&b, TOP, va, size); for (uint64_t i = first; i < first + len; i++) mapped[i] = 1; }   // map
    else if (kind < 9) {                                                                                        // unmap
      if (!xb_any(&b, va, size)) { skipped++; for (uint64_t i = first; i < first + len; i++) if (mapped[i]) { CHECK(!"a skipped unmap hit a mapped page"); step = 1 << 30; break; } }
      else { delivered++; xb_clear(&b, va, size); for (uint64_t i = first; i < first + len; i++) mapped[i] = 0; }
    } else { memset(mapped, 0, sizeof mapped); }                                                               // a wipe by the host (stub ENOMEM, trim): bits stay
    if (step % 997 == 0) for (uint64_t i = 0; i < NP; i++) if (mapped[i]) { CHECK(xb_any(&b, base + i * PG, PG)); if (failures) { step = 1 << 30; break; } }
  }
  CHECK(skipped > 1000 && delivered > 1000);
  printf("mapbits: %llu unmaps skipped, %llu delivered in the model\n", (unsigned long long)skipped, (unsigned long long)delivered);
  xb_free(&b);
  printf(failures ? "test_mapbits: %d FAILED\n" : "test_mapbits: all passed\n", failures);
  return failures != 0;
}
