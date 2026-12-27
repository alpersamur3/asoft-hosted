// SPDX-License-Identifier: MIT
// The CSSC islands of one arm64e.x1 dyld shared cache (x1_island.h): the table tools/x1/x1islands makes on the PC, and what the engine
// does with it.
//
// The table names no Apple bytes: per 4 KiB page of the cache that holds CSSC words, the page's key (a hash of its contents: the kernel
// hands the text fixup a page with no name and no offset, as with the code map, depac_map.h), its place in the cache, and a choice for
// each CSSC-looking word in it, in order. When such a page is fixed (insn.c), the engine writes the islands of its words into a memfd,
// from the words themselves, and puts branches in place of the words. The words change as every other fixup's do, so the kernel's record
// of the page (hosted_text.c) gives the original back when a signature is checked.
//
// The memfd is laid out as the gaps of the cache's text are used: one run per gap. A task gets a run when one of its threads first
// branches into it: the stub's SIGSEGV handler maps it (stub.c), at the gap's address plus the slide of the task's cache. Whatever takes the mapping
// away again (a flush of the whole range, map-trim, the mapping limit, a dead shared region) costs one more such fault and nothing else.
// The kernel is not told; in the gap it has no mapping, and a thread stopped in an island is put back to its word first.
//
// The slide comes from the pages: the engine knows which cache page is in which frame of the guest's RAM (it fixed it), so the first
// executable map of such a frame in a task says where that task has the cache.
//
// File (little endian): header; nregions regions; npages keys of 6 bytes (the low 48 bits of xh_codemap_hash of the page's 4096
// bytes), in page order; the stream: per page, three numbers in LEB128: pages since the last one (the first: since the cache's base),
// 2 * words + (1 when choices follow), island words; then the choices, 4 bits a word, low nibble first. Without choices every word
// is X1_ISLAND_PLAIN. Two pages of the same contents cannot be told apart and are not in the table.
#ifndef XNUHOST_X1_TABLE_H
#define XNUHOST_X1_TABLE_H
#include "x1_island.h"
#include <stddef.h>

#define X1_TABLE_MAGIC 0x4c534958u      // XISL
#define X1_TABLE_VERSION 1u
#define X1_TABLE_PAGE 4096u
#define X1_TABLE_REGIONS 64u
#define X1_TABLE_KEY(hash) ((hash) & 0xffffffffffffull)

typedef struct { uint32_t magic, version, npages, nsites, nregions, stream_len; uint64_t base, max_slide; uint8_t uuid[16]; } x1_table_header;
// The islands of the pages [first_page, end_page) are at `va` (unslid), `size` bytes (a multiple of 16 KiB).
typedef struct { uint64_t va; uint32_t size, first_page, end_page, reserved; } x1_table_region;

// Loads a table (the buffer must stay). 0, or -1 with *error. The islands' memory must be given next (x1_table_memory).
int x1_table_load(const uint8_t *data, size_t size, const char **error);
void x1_table_unload(void);
bool x1_table_loaded(void);
const x1_table_header *x1_table_head(void);
const x1_table_region *x1_table_regions(unsigned *count);
uint64_t x1_table_island_bytes(void);        // of all regions, in their order: the memfd's size
// islands: x1_table_island_bytes() of zeroed memory, writable, the memfd that tasks map. ram_pages: 4 KiB frames of the guest's RAM. -1: no memory.
int x1_table_memory(uint32_t *islands, uint64_t ram_pages);

// One text fixup. find: before any word is changed (the keys are of the original contents). apply: after the other rewrites, which leave CSSC
// words alone; frame: the page's first 4 KiB frame in the guest's RAM, ~0 when it is not in it. Returns the number of words changed.
#define X1_FIX_PAGES 16u
typedef struct { uint32_t entry[X1_FIX_PAGES]; unsigned n; } x1_fix;
void x1_table_find(const uint32_t *text, uint64_t size, x1_fix *fix);
uint32_t x1_table_apply(uint32_t *text, const x1_fix *fix, uint64_t frame);

// The slide of the cache where the 4 KiB frame `frame` (its bytes at `text`) is mapped at `va`: true when the frame holds a page of the table
// (checked against its bytes: the kernel may have moved another page there) and the slide is one the cache can have.
bool x1_table_slide(uint64_t frame, const uint32_t *text, uint64_t va, uint64_t *slide);

typedef struct { uint64_t pages, sites, words, unlisted; } x1_table_stats;      // fixed: pages with islands, words branched, island words written; pages with CSSC words not in the table
x1_table_stats x1_table_counts(void);

#endif
