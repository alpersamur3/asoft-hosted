// SPDX-License-Identifier: MIT
// See depac_map.h.
#include "depac_map.h"
#include <stdlib.h>
#include <string.h>

static const depac_map_header *g_hdr;
static const depac_map_entry *g_index;
static const uint8_t *g_base;
static size_t g_size;
static const char *g_fixups;
static unsigned g_fixups_length;
static uint64_t g_lookups, g_hits;

#define MAX_FIXUPS 32
static struct { unsigned off, len; uint8_t original[16], replacement[16]; } g_undo[MAX_FIXUPS];
static unsigned g_nundo;

uint64_t xh_codemap_hash(const void *page, uint64_t size)
{
  const uint8_t *p = page;
  uint64_t h = 0x9e3779b97f4a7c15ull ^ size;
  uint64_t i = 0;
  for (; i + 8 <= size; i += 8) {
    uint64_t w;
    memcpy(&w, p + i, 8);
    h ^= w;
    h *= 0x9fb21c651e98df25ull;
    h ^= h >> 29;
  }
  for (; i < size; i++) { h ^= p[i]; h *= 0x100000001b3ull; }
  h ^= h >> 32;
  h *= 0xd6e8feb86659fd93ull;
  h ^= h >> 32;
  return h;
}

int xh_codemap_load(const uint8_t *data, size_t size, const char **error)
{
  static const char *none;
  if (!error) error = &none;
  if (size < sizeof(depac_map_header)) { *error = "too short"; return -1; }
  const depac_map_header *h = (const depac_map_header *)data;
  if (h->magic != DEPAC_MAP_MAGIC) { *error = "not a depac map"; return -1; }
  if (h->version != DEPAC_MAP_VERSION) { *error = "unknown version"; return -1; }
  if (!h->page_size || (h->page_size & 0xfff)) { *error = "bad page sizes"; return -1; }
  if (h->reserved[0] != 0 && h->reserved[0] != DEPAC_MAP_X1 && h->reserved[0] != (DEPAC_MAP_X1 | DEPAC_MAP_NO_DEPAC)) { *error = "unknown mode"; return -1; }
  if ((uint64_t)h->count * sizeof(depac_map_entry) + sizeof *h > size) { *error = "index runs past the file"; return -1; }
  if ((uint64_t)h->fixups_off + h->fixups_len > size) { *error = "fixups run past the file"; return -1; }
  const depac_map_entry *idx = (const depac_map_entry *)(data + sizeof *h);
  for (uint32_t i = 0; i < h->count; i++) {
    if ((uint64_t)idx[i].ranges_off + (uint64_t)idx[i].nranges * 4 > size) { *error = "ranges run past the file"; return -1; }
    if (i && idx[i - 1].key >= idx[i].key) { *error = "index not sorted"; return -1; }
  }
  g_hdr = h; g_index = idx; g_base = data; g_size = size;
  g_fixups = h->fixups_len ? (const char *)data + h->fixups_off : NULL;
  g_fixups_length = h->fixups_len;
  return 0;
}

unsigned xh_codemap_count(void) { return g_hdr ? g_hdr->count : 0; }
unsigned xh_codemap_mode(void) { return g_hdr ? g_hdr->reserved[0] : 0; }
const char *xh_codemap_fixups(unsigned *length) { if (length) *length = g_fixups_length; return g_fixups; }
void xh_codemap_stats(uint64_t *lookups, uint64_t *hits) { *lookups = __atomic_load_n(&g_lookups, __ATOMIC_RELAXED); *hits = __atomic_load_n(&g_hits, __ATOMIC_RELAXED); }

static int hexv(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }

void xh_codemap_set_fixups(const char *list, unsigned length)
{
  g_nundo = 0;
  for (unsigned at = 0; at < length && list[at] && g_nundo < MAX_FIXUPS;) {
    const char *e = list + at;
    size_t n = strnlen(e, length - at);
    at += (unsigned)n + 1;
    // FILE,OFFSET,ORIGINAL,REPLACEMENT
    const char *c1 = memchr(e, ',', n);
    if (!c1) continue;
    const char *p = c1 + 1, *end = e + n;
    uint64_t off = 0;
    for (; p < end && *p != ','; p++) { int v = hexv(*p); if (v < 0) { off = ~0ull; break; } off = off << 4 | (uint64_t)v; }
    if (off == ~0ull || p >= end) continue;
    uint8_t orig[16], repl[16];
    unsigned no = 0, nr = 0;
    for (p++; p + 1 < end + 1 && p < end && *p != ',' && no < 16; p += 2) { int a = hexv(p[0]), b = p + 1 < end ? hexv(p[1]) : -1; if (a < 0 || b < 0) { no = 99; break; } orig[no++] = (uint8_t)(a << 4 | b); }
    if (no == 0 || no > 16 || p >= end || *p != ',') continue;
    for (p++; p < end && nr < 16; p += 2) { int a = hexv(p[0]), b = p + 1 < end ? hexv(p[1]) : -1; if (a < 0 || b < 0) { nr = 99; break; } repl[nr++] = (uint8_t)(a << 4 | b); }
    if (nr != no || memcmp(orig, repl, no) == 0) continue;
    g_undo[g_nundo].off = (unsigned)(off & 0xffffffffu);      // reduced to the page when used (the page size is the map's)
    g_undo[g_nundo].len = no;
    memcpy(g_undo[g_nundo].original, orig, no);
    memcpy(g_undo[g_nundo].replacement, repl, no);
    g_nundo++;
  }
}

static const depac_map_entry *find(uint64_t key)
{
  uint32_t lo = 0, hi = g_hdr->count;
  while (lo < hi) {
    uint32_t mid = lo + (hi - lo) / 2;
    if (g_index[mid].key < key) lo = mid + 1; else hi = mid;
  }
  return lo < g_hdr->count && g_index[lo].key == key ? &g_index[lo] : NULL;
}

bool xh_codemap_undo(const void *page, uint64_t size, void *copy)
{
  bool any = false;
  for (unsigned i = 0; i < g_nundo; i++) {
    unsigned at = g_undo[i].off & (unsigned)(size - 1);
    if (at + g_undo[i].len > size || memcmp((const uint8_t *)(any ? copy : page) + at, g_undo[i].replacement, g_undo[i].len)) continue;
    if (!any) memcpy(copy, page, size);
    memcpy((uint8_t *)copy + at, g_undo[i].original, g_undo[i].len);
    any = true;
  }
  return any;
}

bool xh_codemap_lookup(const void *page, uint64_t size, const uint16_t **ranges, uint32_t *nranges)
{
  if (!g_hdr || size == 0 || (size & (size - 1)) || !(g_hdr->page_size & size)) return false;
  __atomic_fetch_add(&g_lookups, 1, __ATOMIC_RELAXED);
  const depac_map_entry *e = find(xh_codemap_hash(page, size));
  // A fixup the kernel applied to this page (after validating it) changed bytes the map's key was made without: put them back and look again.
  if (!e) {
    uint8_t copy[65536];
    if (size <= sizeof copy && xh_codemap_undo(page, size, copy)) e = find(xh_codemap_hash(copy, size));
  }
  if (!e) return false;
  __atomic_fetch_add(&g_hits, 1, __ATOMIC_RELAXED);
  *ranges = (const uint16_t *)(g_base + e->ranges_off);
  *nranges = e->nranges;
  return true;
}
