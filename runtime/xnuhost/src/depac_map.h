// SPDX-License-Identifier: MIT
// The code map: which words of a page of executable text are code. Without it the text fixup (insn.c) rewrites every word of a
// page that looks like a pointer-authentication instruction, and an executable segment also holds data (constant tables, jump
// tables, exception tables, strings, Swift metadata): 10,330 words of the iOS 27 cache's data look like PAC instructions, and
// corecrypto's SHA-2 and ML-DSA constants were among those the first PAC-less boot damaged (PACLESS-B.md).
//
// The kernel hands the host a page of file contents, with no name and no offset, so the map is keyed by the contents: tools/depac/
// pacscan --codemap walks the Mach-O headers of the cache (or of any binary), finds the pages that hold a word the fixup would change
// outside code, and stores for each the hash of the page as the file has it and its code ranges. A page the map does not list has
// nothing to protect and is fixed whole. The map file also carries text fixups (the corecrypto seals made again for the rewritten text).
//
// The map is made for one mode of the fixup (the pages it lists and the seals in its fixups depend on it), recorded in the header's
// reserved[0]: 0 = depac (pacscan without --x1, every map made before x1); DEPAC_MAP_X1 = depac and x1 (pacscan --x1);
// DEPAC_MAP_X1 | DEPAC_MAP_NO_DEPAC = x1 with pointer authentication kept (pacscan --x1 --no-depac). main.c refuses an x1 map
// whose mode is not the running one.
//
// File (little endian): header { magic DPCM, version 1, page_sizes (mask: 16384 | 4096), count, fixups_off, fixups_len, mode, 0 } (32 bytes);
// count index entries { u64 key, u32 ranges_off, u32 nranges }, sorted by key; the ranges: nranges pairs of u16 {first word, end word}
// (end exclusive, in words of the page) at ranges_off from the start of the file; fixups_len bytes of NUL-separated
// FILE,OFFSET,ORIGINAL,REPLACEMENT text fixups at fixups_off.
#ifndef XNUHOST_DEPAC_MAP_H
#define XNUHOST_DEPAC_MAP_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DEPAC_MAP_MAGIC 0x4d435044u      // DPCM
#define DEPAC_MAP_VERSION 1u
#define DEPAC_MAP_X1 1u          // header mode bits (above)
#define DEPAC_MAP_NO_DEPAC 2u

typedef struct { uint32_t magic, version, page_size, count, fixups_off, fixups_len, reserved[2]; } depac_map_header;
typedef struct { uint64_t key; uint32_t ranges_off, nranges; } depac_map_entry;

// The key of a page (its size is part of it: the hosted kernel runs 4 KiB pages, a phone-sized one 16 KiB): a 64-bit hash of its contents (what the file holds, with the host's other text fixups undone).
uint64_t xh_codemap_hash(const void *page, uint64_t size);

// Loads a map (the buffer must stay valid and is not copied). 0 on success, -1 on a bad file (*error says why).
int xh_codemap_load(const uint8_t *data, size_t size, const char **error);
// Text fixups of this host (the NUL-separated FILE,OFFSET,ORIGINAL,REPLACEMENT list that goes to /chosen text-fixups): a page that
// holds one's REPLACEMENT is looked up as it was before (the kernel applies them after the page is validated, before the fixup).
void xh_codemap_set_fixups(const char *list, unsigned length);
// The page with those fixups undone, into copy (size bytes): false when it holds none of them.
bool xh_codemap_undo(const void *page, uint64_t size, void *copy);
// The map's own text fixups (NUL-separated entries, *length bytes), or NULL.
const char *xh_codemap_fixups(unsigned *length);
unsigned xh_codemap_count(void);
unsigned xh_codemap_mode(void);      // DEPAC_MAP_X1 | DEPAC_MAP_NO_DEPAC of the loaded map, 0 for a depac map or none
// A page the map lists: *ranges the code ranges (pairs {first, end} of words), *nranges their number (may be 0: all data).
// False for a page it does not list (or no map, or another page size): the page has no word to protect.
bool xh_codemap_lookup(const void *page, uint64_t size, const uint16_t **ranges, uint32_t *nranges);
// Statistics: lookups, hits.
void xh_codemap_stats(uint64_t *lookups, uint64_t *hits);

#endif
