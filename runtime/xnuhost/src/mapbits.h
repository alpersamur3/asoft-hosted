// unmap-skip: which 4 KiB pages of a task's user range the engine may have asked its host process to map (task.c).
// A set bit = "may be mapped"; a clear bit = the engine never asked for a mapping of the page since the last unmap it
// delivered, so the task's host process cannot have one there (the stub starts with nothing below its region, and every
// mapping comes from an XS_OP_MAP the engine queued or ordered through xh_task_map, which sets the bits first).
// Two levels, chunks allocated when a map first touches them: one chunk covers 32 MiB of VA (8192 bits = 1 KiB).
// All of it under the task's qlock (the caller's rule); no locking here. Any failure to track (allocation, a range too
// large to be worth tracking) sets `all`: from then on every range "may be mapped" and nothing is skipped.
#ifndef XH_MAPBITS_H
#define XH_MAPBITS_H
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define XB_PAGE_SHIFT 12
#define XB_CHUNK_SHIFT 25                                    // 32 MiB of VA a chunk
#define XB_CHUNK_BITS (1u << (XB_CHUNK_SHIFT - XB_PAGE_SHIFT))
#define XB_CHUNK_WORDS (XB_CHUNK_BITS / 64)
#define XB_MAX_SET (1ull << 30)                              // a map larger than this is not tracked page by page: `all`

typedef struct {
  uint64_t **chunk;                                          // nchunks pointers, allocated at the first map
  uint64_t nchunks;
  bool all;                                                  // untracked: every range may be mapped
} xh_mapbits;

// What is left of [va, va + size) in chunk `c`, as bit numbers [*lo, *hi) of that chunk.
static inline void xb_span(uint64_t va, uint64_t size, uint64_t c, uint64_t *lo, uint64_t *hi)
{
  const uint64_t first = va >> XB_PAGE_SHIFT, last = (va + size + ((1ull << XB_PAGE_SHIFT) - 1)) >> XB_PAGE_SHIFT;   // pages [first, last)
  const uint64_t cfirst = c * XB_CHUNK_BITS, clast = cfirst + XB_CHUNK_BITS;
  *lo = (first > cfirst ? first : cfirst) - cfirst;
  *hi = (last < clast ? last : clast) - cfirst;
}

static inline void xb_free(xh_mapbits *b)
{
  if (b->chunk) {
    for (uint64_t i = 0; i < b->nchunks; i++) free(b->chunk[i]);
    free(b->chunk);
  }
  memset(b, 0, sizeof *b);
}

// Marks [va, va + size) as possibly mapped. `top`: the end of the task's user range (a range past it is not tracked).
static inline void xb_set(xh_mapbits *b, uint64_t top, uint64_t va, uint64_t size)
{
  if (b->all || !size) return;
  if (size > XB_MAX_SET || va >= top || size > top - va) { b->all = true; return; }
  if (!b->chunk) {
    b->nchunks = ((top - 1) >> XB_CHUNK_SHIFT) + 1;
    b->chunk = calloc(b->nchunks, sizeof *b->chunk);
    if (!b->chunk) { b->nchunks = 0; b->all = true; return; }
  }
  for (uint64_t c = va >> XB_CHUNK_SHIFT; c <= (va + size - 1) >> XB_CHUNK_SHIFT; c++) {
    if (c >= b->nchunks) { b->all = true; return; }
    if (!b->chunk[c]) {
      b->chunk[c] = calloc(XB_CHUNK_WORDS, sizeof(uint64_t));
      if (!b->chunk[c]) { b->all = true; return; }
    }
    uint64_t lo, hi;
    xb_span(va, size, c, &lo, &hi);
    for (uint64_t i = lo; i < hi;) {
      if ((i & 63) == 0 && hi - i >= 64) { b->chunk[c][i >> 6] = ~0ull; i += 64; }
      else { b->chunk[c][i >> 6] |= 1ull << (i & 63); i++; }
    }
  }
}

// True when any page of [va, va + size) may be mapped.
static inline bool xb_any(const xh_mapbits *b, uint64_t va, uint64_t size)
{
  if (b->all) return true;
  if (!size || !b->chunk) return false;
  for (uint64_t c = va >> XB_CHUNK_SHIFT; c <= (va + size - 1) >> XB_CHUNK_SHIFT; c++) {
    if (c >= b->nchunks) return true;                        // past what is tracked: do not guess
    if (!b->chunk[c]) continue;
    uint64_t lo, hi;
    xb_span(va, size, c, &lo, &hi);
    for (uint64_t i = lo; i < hi;) {
      const uint64_t w = b->chunk[c][i >> 6];
      if ((i & 63) == 0 && hi - i >= 64) { if (w) return true; i += 64; }
      else { if (w & (1ull << (i & 63))) return true; i++; }
    }
  }
  return false;
}

// Clears [va, va + size): the caller delivers (queues or orders) an unmap of exactly that range.
static inline void xb_clear(xh_mapbits *b, uint64_t va, uint64_t size)
{
  if (!size || !b->chunk) return;
  for (uint64_t c = va >> XB_CHUNK_SHIFT; c <= (va + size - 1) >> XB_CHUNK_SHIFT && c < b->nchunks; c++) {
    if (!b->chunk[c]) continue;
    uint64_t lo, hi;
    xb_span(va, size, c, &lo, &hi);
    for (uint64_t i = lo; i < hi;) {
      if ((i & 63) == 0 && hi - i >= 64) { b->chunk[c][i >> 6] = 0; i += 64; }
      else { b->chunk[c][i >> 6] &= ~(1ull << (i & 63)); i++; }
    }
  }
}
#endif
