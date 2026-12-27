// SPDX-License-Identifier: MIT
// See x1_table.h.
#include "x1_table.h"
#include "depac_map.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  uint64_t key;
  uint32_t page, choices, island;      // cache page, offset of its choices in the stream (0: all plain), first island word in the memfd
  uint16_t words, island_words;
  uint16_t first;                      // 1 + the first word of the page that became a branch (0: not fixed yet)
  bool written;                        // its islands are in the memfd
} entry_t;

static const x1_table_header *g_head;
static const x1_table_region *g_regions;
static const uint8_t *g_stream;
static entry_t *g_entries;
static uint32_t *g_index, g_mask;      // open addressing by key: entry + 1
static uint32_t *g_islands;
static uint32_t *g_frames;             // per 4 KiB frame of the guest's RAM: entry + 1
static uint64_t g_nframes, g_island_bytes;
static x1_table_stats g_stats;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;     // apply (the kernel fixes one page at a time anyway)

static bool number(const uint8_t *s, uint32_t length, uint32_t *at, uint32_t *v)
{
  *v = 0;
  for (unsigned shift = 0; shift < 32 && *at < length; shift += 7) {
    const uint8_t b = s[(*at)++];
    *v |= (uint32_t)(b & 0x7f) << shift;
    if (!(b & 0x80)) return true;
  }
  return false;
}

void x1_table_unload(void)
{
  free(g_entries); free(g_index); free(g_frames);
  g_entries = NULL; g_index = NULL; g_frames = NULL; g_islands = NULL; g_head = NULL; g_nframes = 0;
  g_stats = (x1_table_stats){ 0 };
}

int x1_table_load(const uint8_t *data, size_t size, const char **error)
{
  static const char *none;
  if (!error) error = &none;
  x1_table_unload();
  const x1_table_header *h = (const x1_table_header *)data;
  if (size < sizeof *h) { *error = "too short"; return -1; }
  if (h->magic != X1_TABLE_MAGIC) { *error = "not a table of CSSC islands"; return -1; }
  if (h->version != X1_TABLE_VERSION) { *error = "unknown version"; return -1; }
  if (!h->nregions || h->nregions > X1_TABLE_REGIONS || !h->npages) { *error = "bad counts"; return -1; }
  const uint64_t regions = sizeof *h, keys = regions + (uint64_t)h->nregions * sizeof(x1_table_region), stream = keys + 6ull * h->npages;
  if (stream + h->stream_len != size) { *error = "its size does not fit its counts"; return -1; }
  const x1_table_region *r = (const x1_table_region *)(data + regions);
  uint64_t bytes = 0;
  for (uint32_t i = 0; i < h->nregions; i++) {
    if ((r[i].va | r[i].size) & 0x3fff || !r[i].size || r[i].first_page >= r[i].end_page || (i && r[i].first_page < r[i - 1].end_page)) { *error = "bad region"; return -1; }
    bytes += r[i].size;
  }
  if (bytes > 1ull << 30) { *error = "too many islands"; return -1; }
  uint32_t slots = 1024;
  while (slots < h->npages * 2ull) slots *= 2;
  g_entries = calloc(h->npages, sizeof *g_entries);
  g_index = calloc(slots, sizeof *g_index);
  if (!g_entries || !g_index) { x1_table_unload(); *error = "no memory"; return -1; }
  g_mask = slots - 1;
  const uint8_t *s = data + stream;
  uint32_t at = 0, page = 0, region = 0;
  uint64_t start = 0, used = 0, sites = 0;         // of the region: its first byte in the memfd, island words given out
  for (uint32_t i = 0; i < h->npages; i++) {
    uint32_t step, words, island_words;
    if (!number(s, h->stream_len, &at, &step) || !number(s, h->stream_len, &at, &words) || !number(s, h->stream_len, &at, &island_words) || (i && !step)) goto bad;
    page += step;
    entry_t *e = &g_entries[i];
    while (region < h->nregions && page >= r[region].end_page) { start += r[region].size; used = 0; region++; }
    if (region == h->nregions || page < r[region].first_page) goto bad;
    if (!(words >> 1) || words >> 1 > X1_TABLE_PAGE / 4 || !island_words || island_words > X1_TABLE_PAGE / 4 * X1_ISLAND_MAX || (used + island_words) * 4 > r[region].size) goto bad;
    const uint8_t *k = data + keys + 6ull * i;
    for (int b = 5; b >= 0; b--) e->key = e->key << 8 | k[b];
    e->page = page;
    e->words = (uint16_t)(words >> 1);
    e->island_words = (uint16_t)island_words;
    e->island = (uint32_t)(start / 4 + used);
    used += island_words;
    sites += e->words;
    if (words & 1) {
      if (at + (e->words + 1u) / 2 > h->stream_len || at == 0) goto bad;
      e->choices = at;
      at += (e->words + 1u) / 2;
    }
    uint32_t slot = (uint32_t)(e->key ^ e->key >> 24) & g_mask;
    while (g_index[slot]) { if (g_entries[g_index[slot] - 1].key == e->key) goto bad; slot = (slot + 1) & g_mask; }
    g_index[slot] = i + 1;
  }
  if (at != h->stream_len || sites != h->nsites) goto bad;
  g_head = h; g_regions = r; g_stream = s; g_island_bytes = bytes;
  return 0;
bad:
  x1_table_unload();
  *error = "bad page list";
  return -1;
}

bool x1_table_loaded(void) { return g_head != NULL; }
const x1_table_header *x1_table_head(void) { return g_head; }
const x1_table_region *x1_table_regions(unsigned *count) { *count = g_head ? g_head->nregions : 0; return g_regions; }
uint64_t x1_table_island_bytes(void) { return g_head ? g_island_bytes : 0; }
x1_table_stats x1_table_counts(void)
{
  pthread_mutex_lock(&g_lock);
  const x1_table_stats s = g_stats;
  pthread_mutex_unlock(&g_lock);
  return s;
}

int x1_table_memory(uint32_t *islands, uint64_t ram_pages)
{
  g_frames = calloc(ram_pages ? ram_pages : 1, sizeof *g_frames);
  if (!g_frames) return -1;
  g_nframes = ram_pages;
  g_islands = islands;
  return 0;
}

static uint32_t lookup(uint64_t key)
{
  for (uint32_t slot = (uint32_t)(key ^ key >> 24) & g_mask; g_index[slot]; slot = (slot + 1) & g_mask)
    if (g_entries[g_index[slot] - 1].key == key) return g_index[slot];
  return 0;
}

void x1_table_find(const uint32_t *text, uint64_t size, x1_fix *fix)
{
  fix->n = 0;
  if (!g_islands || !size || size % X1_TABLE_PAGE || size / X1_TABLE_PAGE > X1_FIX_PAGES) return;
  for (; fix->n < size / X1_TABLE_PAGE; fix->n++) {
    const uint32_t *t = text + fix->n * (X1_TABLE_PAGE / 4);
    unsigned words = 0;
    for (unsigned i = 0; i < X1_TABLE_PAGE / 4; i++) words += x1_is_cssc(t[i]);
    uint32_t e = 0;
    if (words) {
      e = lookup(X1_TABLE_KEY(xh_codemap_hash(t, X1_TABLE_PAGE)));
      // the kernel's own fixups (/chosen text-fixups) are in the page already: the key was made without them
      uint32_t before[X1_TABLE_PAGE / 4];
      if (!e && xh_codemap_undo(t, X1_TABLE_PAGE, before)) e = lookup(X1_TABLE_KEY(xh_codemap_hash(before, X1_TABLE_PAGE)));
      if (!e) __atomic_fetch_add(&g_stats.unlisted, 1, __ATOMIC_RELAXED);
      else if (g_entries[e - 1].words != words) e = 0;
    }
    fix->entry[fix->n] = e;
  }
}

static const x1_table_region *region_of(uint32_t page, uint64_t *start)
{
  *start = 0;
  for (uint32_t i = 0; i < g_head->nregions; i++) {
    if (page < g_regions[i].end_page) return &g_regions[i];
    *start += g_regions[i].size;
  }
  return NULL;
}

static unsigned choice_of(const entry_t *e, unsigned word)
{
  return e->choices ? g_stream[e->choices + word / 2] >> (word % 2 * 4) & 15 : X1_ISLAND_PLAIN;
}

uint32_t x1_table_apply(uint32_t *text, const x1_fix *fix, uint64_t frame)
{
  uint32_t changed = 0;
  pthread_mutex_lock(&g_lock);
  for (unsigned p = 0; p < fix->n; p++) {
    uint32_t mark = 0;
    entry_t *e = fix->entry[p] ? &g_entries[fix->entry[p] - 1] : NULL;
    if (e) {
      uint32_t *t = text + p * (X1_TABLE_PAGE / 4);
      uint64_t start;
      const x1_table_region *r = region_of(e->page, &start);
      const uint64_t page = g_head->base + (uint64_t)e->page * X1_TABLE_PAGE, islands = r->va + (e->island * 4ull - start);
      uint32_t made[X1_TABLE_PAGE / 4];                    // the branches, put in place only when the whole page came out as the table says
      uint32_t buffer[X1_ISLAND_MAX];
      unsigned word = 0, used = 0;
      bool good = true;
      for (unsigned pass = 0; pass < 2 && good; pass++) {
        word = used = 0;
        for (unsigned i = 0; i < X1_TABLE_PAGE / 4; i++) {
          if (pass == 0) made[i] = 0;
          if (!x1_is_cssc(t[i])) continue;
          const uint64_t site = page + 4 * i;
          const unsigned n = x1_island_emit(t[i], choice_of(e, word++), site, islands + 4 * used, buffer);
          if (!n) continue;
          if (used + n > e->island_words) { good = false; break; }
          if (pass == 0) made[i] = x1_branch(site, islands + 4 * used);
          else memcpy(g_islands + e->island + used, buffer, 4 * n);
          used += n;
        }
        if (pass == 0) good = good && used == e->island_words;
        if (e->written) break;                             // read in again: the same contents, the same islands, other threads may be in them
      }
      if (good) {
        if (!e->written) {
#if defined(__aarch64__)
          __builtin___clear_cache((char *)(g_islands + e->island), (char *)(g_islands + e->island + e->island_words));
#endif
          e->written = true;
          g_stats.words += e->island_words;
        }
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        for (unsigned i = 0; i < X1_TABLE_PAGE / 4; i++)
          if (made[i]) { if (!e->first) e->first = (uint16_t)(i + 1); t[i] = made[i]; changed++; }
        g_stats.pages++;
        mark = fix->entry[p];
      }
    }
    if (frame != ~0ull && frame + p < g_nframes) __atomic_store_n(&g_frames[frame + p], mark, __ATOMIC_RELEASE);
  }
  g_stats.sites += changed;
  pthread_mutex_unlock(&g_lock);
  return changed;
}

bool x1_table_slide(uint64_t frame, const uint32_t *text, uint64_t va, uint64_t *slide)
{
  if (frame >= g_nframes) return false;
  const uint32_t mark = __atomic_load_n(&g_frames[frame], __ATOMIC_ACQUIRE);
  if (!mark) return false;
  const entry_t *e = &g_entries[mark - 1];
  const uint64_t page = g_head->base + (uint64_t)e->page * X1_TABLE_PAGE, s = va - page;
  if (va < page || s > g_head->max_slide || (s & (X1_TABLE_PAGE - 1))) return false;
  uint64_t start;
  const x1_table_region *r = region_of(e->page, &start);
  const unsigned i = e->first - 1u;
  if (text[i] != x1_branch(page + 4 * i, r->va + (e->island * 4ull - start))) return false;
  *slide = s;
  return true;
}
