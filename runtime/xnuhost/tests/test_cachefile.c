// SPDX-License-Identifier: MIT
// Host tests of asoft-cache-file (src/cachefile.c, stub/stub_abi.h xs_cache_look): the table file, the pages taken out of it, the pieces, what a fault
// maps and what it must not. With ASOFT_CACHETAB=FILE also a real table (tool/mkcachetab.py): its figures, and a random walk over it.
#include "cachefile.h"
#include "imageset.h"
#include "xnuhost.h"
#include "../stub/stub_abi.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
xh_mem g_mem;                 // insn.c looks a page's place in RAM up in it (the CSSC islands); there is none here

static unsigned checks, failed;
#define CHECK(c) do { checks++; if (!(c)) { failed++; fprintf(stderr, "test_cachefile.c:%d: %s\n", __LINE__, #c); } } while (0)

static char text[8192];
static size_t seal(const char *body)              // the body and its end line
{
  unsigned segs = 0;
  for (const char *p = body; (p = strstr(p, "\nseg ")); p++) segs++;
  uint8_t d[32];
  xh_sha256 s;
  xh_sha256_init(&s);
  xh_sha256_update(&s, body, strlen(body));
  xh_sha256_final(&s, d);
  size_t n = (size_t)snprintf(text, sizeof text, "%send %u ", body, segs);
  for (int i = 0; i < 32; i++) n += (size_t)snprintf(text + n, sizeof text - n, "%02x", d[i]);
  return n + (size_t)snprintf(text + n, sizeof text - n, "\n");
}
#define HASH "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff"
#define HEAD "asoft-cache-file 1\nbuild T\nimage systemos.img\nrole systemos\nimage-bytes 268435456\nimage-hashes " HASH "\ncache-uuid 000102030405060708090a0b0c0d0e0f\n"
#define REGION "region 0x180000000 0x4000000 0x20000000\n"
#define FILES "file 0 cache\nfile 1 cache.01\nmap 0 0x180000000 0x0 0x800000 5\nmap 1 0x181000000 0x4000 0x3000000 1\n"
// text: region pages 0..2047 at image page 3; read-only: 4096..16383 at image page 5000
#define SEGS "seg 0 100 3 5 -\nseg 100 10 103 5 s\nseg 110 6f0 113 5 -\nseg 1000 3000 1388 1 -\n"

static int parse(const char *body, xh_cachetab *t, const char **why) { return xh_cachetab_parse(text, seal(body), t, why); }
static void refused(const char *body, const char *word)
{
  xh_cachetab t;
  const char *why = "";
  const int rc = parse(body, &t, &why);
  CHECK(rc == -1 && strstr(why, word) && !t.seg);
  if (rc != -1 || !strstr(why, word)) fprintf(stderr, "  wanted \"%s\", have %d \"%s\"\n", word, rc, why);
  if (!rc) xh_cachetab_free(&t);
}

static void test_table(void)
{
  xh_cachetab t;
  const char *why = "";
  CHECK(parse(HEAD REGION FILES SEGS, &t, &why) == 0 && t.nsegs == 4 && t.nfiles == 2 && t.nmaps == 2 && t.image_bytes == 268435456 && t.hashes[31] == 0xff && t.uuid[15] == 15);
  CHECK(t.seg[1].svc && !t.seg[0].svc && t.seg[3].page == 0x1000 && t.seg[3].pages == 0x3000 && t.seg[3].file_page == 0x1388 && t.seg[3].prot == XH_PROT_READ);
  xh_cachetab_free(&t);
  CHECK(parse(HEAD REGION FILES SEGS, &t, &why) == 0 && t.fixup == 0);                       // made for the plain fixup
  xh_cachetab_free(&t);
  CHECK(parse(HEAD REGION "fixup a1f9388be661a68f\n" FILES SEGS, &t, &why) == 0 && t.fixup == 0xa1f9388be661a68full && t.nsegs == 4);
  xh_cachetab_free(&t);
  refused(HEAD REGION "fixup 0\n" FILES SEGS, "not understood");
  refused(HEAD REGION "fixup x1\n" FILES SEGS, "not understood");
  refused("asoft-cache-file 2\n" REGION FILES SEGS, "format");
  refused(HEAD FILES SEGS, "segment");                                                      // no region before the segments
  refused(HEAD REGION FILES, "not complete");
  refused(HEAD REGION FILES "seg 0 100 3 5 -\nseg ff 10 200 5 -\n", "segment");              // overlapping
  refused(HEAD REGION FILES "seg 110 10 3 5 -\nseg 0 10 200 5 -\n", "segment");              // out of order
  refused(HEAD REGION FILES "seg 3ff0 20 3 5 -\n", "segment");                              // past the region
  refused(HEAD REGION FILES "seg 0 20 fff0 5 -\n", "segment");                              // past the image
  refused(HEAD REGION FILES "seg 0 0 3 5 -\n", "segment");
  refused(HEAD REGION FILES "seg 0 10 3 7 -\n", "segment");                                 // writable
  refused(HEAD REGION FILES "seg 0 10 3 5 x\n", "segment");
  refused(HEAD "region 0x190000000 0x4000000 0x20000000\n" FILES SEGS, "region");
  refused(HEAD "region 0x180000000 0x1f0000000 0x20000000\n" FILES SEGS, "region");          // past 8 GiB with its slide
  refused(HEAD REGION "file 1 cache\n" SEGS, "order");
  refused(HEAD REGION FILES SEGS "something 1\n", "not understood");
  refused(HEAD REGION "file 0 cache\nmap 0 0x181000000 0x0 0x800000 5\n" SEGS, "first mapping");
  const size_t n = seal(HEAD REGION FILES SEGS);
  CHECK(xh_cachetab_parse(text, n - 1, &t, &why) == -1);                                      // the last newline is missing
  CHECK(xh_cachetab_parse(text, n - 80, &t, &why) == -1);
  char *at = strstr(text, "seg 110");
  at[6] = '1';                                                                                // one digit changed
  CHECK(xh_cachetab_parse(text, n, &t, &why) == -1 && strstr(why, "damaged"));
  CHECK(xh_cachetab_parse("", 0, &t, &why) == -1);
  static char zeros[300];
  CHECK(xh_cachetab_parse(zeros, sizeof zeros, &t, &why) == -1);
}

static bool covered(const xh_cachetab *t, uint32_t page, uint32_t *file)
{
  for (unsigned i = 0; i < t->nsegs; i++)
    if (page >= t->seg[i].page && page - t->seg[i].page < t->seg[i].pages) { if (file) *file = t->seg[i].file_page + page - t->seg[i].page; return true; }
  return false;
}

static void test_cut(void)
{
  xh_cachetab t;
  const char *why = "";
  CHECK(parse(HEAD REGION FILES SEGS, &t, &why) == 0);
  // cache.01's file page 4 is region page 4096: its mapping starts at file offset 0x4000. Two pages at once; the first and the last page of a segment;
  // a program that is not in the cache; an offset no mapping has.
  static const char list[] = "cache,5010,aabbccdd,00000000\0cache,ffffe,aabbccdd,00000000\0cache.01,4000,11223344,55667788\0dyld,5010,00,11\0cache.01,10,00112233,44556677\0"
                             "cache,0,ff,ee";
  uint32_t file = 0;
  CHECK(xh_cachetab_cut(&t, list, sizeof list, &why) == 5);
  CHECK(!covered(&t, 5, NULL) && covered(&t, 4, &file) && file == 7 && covered(&t, 6, &file) && file == 9);
  CHECK(!covered(&t, 0xff, NULL) && !covered(&t, 0x100, NULL) && covered(&t, 0xfe, NULL) && covered(&t, 0x101, &file) && file == 0x104);
  CHECK(!covered(&t, 0x1000, NULL) && covered(&t, 0x1001, &file) && file == 0x1389 && !covered(&t, 0, NULL) && covered(&t, 1, NULL));
  CHECK(t.seg[t.nsegs - 1].page == 0x1001 && t.seg[t.nsegs - 1].pages == 0x2fff);
  CHECK(xh_cachetab_cut(&t, list, sizeof list, &why) == 0);                                   // again: nothing left to cut
  CHECK(xh_cachetab_cut(&t, "cache,zz,00,11", 15, &why) == -1);
  CHECK(xh_cachetab_cut(&t, "cache,10", 9, &why) == -1);
  CHECK(xh_cachetab_cut(&t, NULL, 0, &why) == 0);
  // a segment of one page goes whole
  xh_cachetab_free(&t);
  CHECK(parse(HEAD REGION FILES "seg 5 1 8 5 -\nseg 6 4 9 5 -\n", &t, &why) == 0);
  CHECK(xh_cachetab_cut(&t, "cache,5000,00,11", 17, &why) == 1 && t.nsegs == 1 && t.seg[0].page == 6);
  xh_cachetab_free(&t);
}

static struct xs_cache_table *table;
static uint16_t order[XS_CACHE_PIECES];
static struct xs_cache_task task;
static void grant(uint64_t slide, uint32_t level)
{
  memset(&task, 0, sizeof task);
  task.ready = 1; task.level = level; task.slide = slide;
  memset(task.granted, 0xff, sizeof task.granted);
}
static uint64_t va(uint32_t page) { return XS_CACHE_REGION + task.slide + (uint64_t)page * 4096; }
static struct xs_cache_map m;
static int look(uint32_t page, uint32_t access) { memset(&m, 0, sizeof m); return xs_cache_look(table, &task, va(page) + 0x123, access, &m); }

static void test_pieces(void)
{
  xh_cachetab t;
  const char *why = "";
  CHECK(parse(HEAD REGION FILES SEGS, &t, &why) == 0);
  memset(table, 0, XS_CACHE_BYTES);
  CHECK(xh_cachetab_pieces(&t, 1, false, 1 << 20, table, &why) == 0);
  uint32_t pages = 0, exec = 0, svc = 0;
  for (uint32_t i = 0; i < table->count; i++) { pages += table->piece[i].pages; exec += table->piece[i].prot & XH_PROT_EXEC; }
  CHECK(pages == 0x3000 && !exec);
  CHECK(xh_cachetab_pieces(&t, 2, true, 1 << 20, table, &why) == 0 && xs_cache_find(table, 0x105) < 0 && xs_cache_find(table, 0x110) >= 0);   // no seccomp: the svc page's segment is out
  CHECK(xh_cachetab_pieces(&t, 2, false, 1 << 20, table, &why) == 0 && xs_cache_find(table, 0x105) >= 0);
  CHECK(xh_cachetab_pieces(&t, 2, false, 6144, table, &why) == -1);
  CHECK(xh_cachetab_pieces(&t, 2, false, 4096, table, &why) == -1 && strstr(why, "more pieces"));      // 14,336 pages, one each
  CHECK(xh_cachetab_pieces(&t, 2, false, 1 << 20, table, &why) == 0);
  // every page of the table is in one piece with the right image page, no piece crosses a chunk, nothing else is found
  bool good = true;
  for (uint32_t p = 0; p < 0x4000; p++) {
    uint32_t file = 0;
    const int i = xs_cache_find(table, p);
    const bool in = covered(&t, p, &file);
    if (in != (i >= 0) || (in && table->piece[i].file_page + p - table->piece[i].page != file)) good = false;
  }
  for (uint32_t i = 0; i < table->count; i++) if (table->piece[i].file_page / 256 != (table->piece[i].file_page + table->piece[i].pages - 1) / 256) good = false;
  CHECK(good);
  for (uint32_t i = 0; i < table->count; i++) svc += table->piece[i].state;
  CHECK(svc == 0);
  // checked chunk by chunk
  xh_cachetab_order(table, order);
  xh_cachetab_checked(table, order, 20u << 20, 1 << 20);                                       // image pages 5120..5375 = region 0x1000 + 120 ..
  for (uint32_t i = 0; i < table->count; i++) CHECK((table->piece[i].state == XS_PIECE_GOOD) == (table->piece[i].file_page / 256 == 20));
  table->piece[0].state = XS_PIECE_BAD;
  for (uint64_t c = 0; c < 256; c++) xh_cachetab_checked(table, order, c << 20, 1 << 20);
  CHECK(table->piece[0].state == XS_PIECE_BAD && table->piece[1].state == XS_PIECE_GOOD && table->piece[table->count - 1].state == XS_PIECE_GOOD);
  table->piece[0].state = XS_PIECE_GOOD;
  xh_cachetab_free(&t);
}

static void test_look(void)
{
  // off, not told, outside
  grant(0x354000, 2);
  table->on = 0;
  CHECK(look(0x1005, 0) == XS_CACHE_OUTSIDE);
  table->on = 1;
  CHECK(xs_cache_look(table, &task, 0x100000000ull, 0, &m) == XS_CACHE_OUTSIDE && xs_cache_look(table, &task, 0x380000000ull, 0, &m) == XS_CACHE_OUTSIDE);
  task.ready = 0;
  CHECK(look(0x1005, 0) == XS_MISS_GRANT);
  task.ready = 1;
  // the slide: the same address is another page; below the slide there is nothing
  CHECK(look(0x1005, XH_PROT_READ) == XS_CACHE_HIT && m.va <= va(0x1005) && va(0x1005) < m.va + m.size && m.prot == XH_PROT_READ);
  CHECK(m.offset + (va(0x1005) - m.va) == (0x1388 + 5) * 4096ull);
  CHECK(xs_cache_look(table, &task, XS_CACHE_REGION + 0x1000, 0, &m) == XS_MISS_TABLE);
  // the whole read-only segment: 12,288 pages in at most 49 pieces, all within the reach
  CHECK(m.va == va(0x1000) && m.size == 0x3000 * 4096ull && m.last - m.first + 1 == 49);
  // text runs up to where the svc piece begins and beyond: the image goes on and so does the protection
  CHECK(look(0x50, XH_PROT_EXEC) == XS_CACHE_HIT && m.va == va(0) && m.size == 0x800 * 4096ull && m.prot == (XH_PROT_READ | XH_PROT_EXEC));
  CHECK(look(0x900, 0) == XS_MISS_TABLE && look(0x4000, 0) == XS_MISS_TABLE);
  // accesses
  CHECK(look(0x1005, XH_PROT_WRITE) == XS_MISS_ACCESS && look(0x50, XH_PROT_WRITE) == XS_MISS_ACCESS && look(0x1005, XH_PROT_EXEC) == XS_MISS_ACCESS);
  // a kernel or a task of level 1 never gets text
  task.level = 1;
  CHECK(look(0x50, XH_PROT_READ) == XS_MISS_TABLE && look(0x1005, XH_PROT_READ) == XS_CACHE_HIT);
  task.level = 2;
  // unchecked and bad pieces bound the map and are not mapped
  const int i = xs_cache_find(table, 0x1005);
  table->piece[i + 2].state = XS_PIECE_UNCHECKED;
  CHECK(look(0x1005, 0) == XS_CACHE_HIT && m.last == (uint32_t)i + 1 && look(table->piece[i + 2].page, 0) == XS_MISS_UNCHECKED);
  table->piece[i + 2].state = XS_PIECE_BAD;
  CHECK(look(table->piece[i + 2].page, 0) == XS_MISS_TABLE && look(table->piece[i + 3].page, 0) == XS_CACHE_HIT && m.first == (uint32_t)i + 3);
  table->piece[i + 2].state = XS_PIECE_GOOD;
  // a block given back: no piece that touches it, in either direction, whatever page of the piece faults
  const uint64_t block = (va(0x1800) - XS_CACHE_REGION) / XS_CACHE_BLOCK;
  task.granted[block / 64] &= ~(1ull << (block % 64));
  const uint64_t lo = XS_CACHE_REGION + block * XS_CACHE_BLOCK, hi = lo + XS_CACHE_BLOCK;
  unsigned served = 0, wrong = 0;
  for (uint32_t p = 0x1000; p < 0x4000; p++) {
    const int r = look(p, 0);
    if (r == XS_CACHE_HIT) { served++; if (m.va < hi && m.va + m.size > lo) wrong++; }
    else if (r != XS_MISS_GRANT) wrong++;
    if (va(p) >= lo && va(p) < hi && r == XS_CACHE_HIT) wrong++;
  }
  CHECK(!wrong && served > 0x3000 - 1024 && served < 0x3000 - 511);
  task.granted[block / 64] |= 1ull << (block % 64);
  // a piece already mapped: a small map around the hole, inside the piece; and its neighbours' maps stop at it
  task.mapped[i / 64] |= 1ull << (i % 64);
  CHECK(look(0x1005, 0) == XS_CACHE_HIT && m.size == 16 * 4096 && m.va == va(0x1000) && m.first == m.last);
  CHECK(look(table->piece[i].page + table->piece[i].pages - 1, 0) == XS_CACHE_HIT && m.va + m.size == va(table->piece[i].page + table->piece[i].pages) && m.size <= 16 * 4096);
  CHECK(look(table->piece[i + 1].page, 0) == XS_CACHE_HIT && m.first == (uint32_t)i + 1);
}

static void test_region(void)
{
  xh_cachetab t;
  const char *why = "";
  CHECK(parse(HEAD REGION FILES SEGS, &t, &why) == 0);
  struct xh_cache_region r = { .size = sizeof r, .level = 2, .first = XS_CACHE_REGION + 0x354000, .slide = 0x354000 };
  for (unsigned i = 0; i < 16; i++) r.uuid[i] = (uint8_t)i;
  uint64_t slide = 0;
  CHECK(xh_cachetab_region(&t, &r, &slide, &why) == 0 && slide == 0x354000);
  r.slide = 0x358000; CHECK(xh_cachetab_region(&t, &r, &slide, &why) == -1); r.slide = 0x354000;
  r.uuid[0] = 9; CHECK(xh_cachetab_region(&t, &r, &slide, &why) == -1 && strstr(why, "UUID")); r.uuid[0] = 0;
  r.size = 8; CHECK(xh_cachetab_region(&t, &r, &slide, &why) == -1); r.size = sizeof r;
  r.first = XS_CACHE_REGION - 0x4000; CHECK(xh_cachetab_region(&t, &r, &slide, &why) == -1);
  r.first = XS_CACHE_REGION + 0x20004000; r.slide = 0x20004000; CHECK(xh_cachetab_region(&t, &r, &slide, &why) == -1);
  r.first = XS_CACHE_REGION; r.slide = 0; CHECK(xh_cachetab_region(&t, &r, &slide, &why) == 0 && slide == 0);
  xh_cachetab_free(&t);
}

static void test_real(const char *path)
{
  static char big[4 << 20];
  FILE *f = fopen(path, "rb");
  const size_t n = f ? fread(big, 1, sizeof big, f) : 0;
  if (f) fclose(f);
  xh_cachetab t;
  const char *why = "";
  CHECK(xh_cachetab_parse(big, n, &t, &why) == 0);
  if (!t.seg) { fprintf(stderr, "  %s: %s\n", path, why); return; }
  // iOS 27.0.1's six fixups at @2x with the timebase (config.c), as a phone's run has them
  static const char fix[] = "dyld_shared_cache_arm64e.01,40ea868,0090621e,00d0671e\0dyld_shared_cache_arm64e.01,40ea90c,332d0035,13feff35\0"
                            "dyld_shared_cache_arm64e.40,7af8e64,00000000,00000000";
  CHECK(xh_cachetab_cut(&t, fix, sizeof fix, &why) >= 0);
  static const struct { const char *file; uint64_t offset; } gone[] = { { "dyld_shared_cache_arm64e.01", 0x40ea868 }, { "dyld_shared_cache_arm64e.40", 0x7af8e64 } };
  for (unsigned g = 0; g < 2; g++)
    for (unsigned k = 0; k < t.nmaps; k++)
      if (!strcmp(t.file[t.map[k].file], gone[g].file) && gone[g].offset >= t.map[k].offset && gone[g].offset < t.map[k].offset + t.map[k].size)
        CHECK(!covered(&t, (uint32_t)((t.map[k].va + gone[g].offset - t.map[k].offset - XS_CACHE_REGION) / 4096), NULL));
  memset(table, 0, XS_CACHE_BYTES);
  CHECK(xh_cachetab_pieces(&t, 2, false, 1 << 20, table, &why) == 0);
  xh_cachetab_order(table, order);
  for (uint64_t at = 0; at < t.image_bytes; at += 1 << 20) xh_cachetab_checked(table, order, at, t.image_bytes - at < 1 << 20 ? t.image_bytes - at : 1 << 20);
  unsigned good = 0, maps = 0, wrong = 0;
  uint64_t most = 0;
  for (uint32_t i = 0; i < table->count; i++) good += table->piece[i].state == XS_PIECE_GOOD;
  CHECK(good == table->count);
  table->on = 1;
  grant(0x6e54000, 2);
  srand(1);
  for (unsigned i = 0; i < 2000000; i++) {                                                     // faults at random pages of the cache, as if nothing were mapped at first
    const uint32_t p = (uint32_t)((((uint64_t)rand() << 20) ^ (uint64_t)rand()) % (t.region_size / 4096));
    const int k = look(p, 0), at = xs_cache_find(table, p);
    if ((k == XS_CACHE_HIT) != (at >= 0)) { wrong++; continue; }
    if (k != XS_CACHE_HIT) continue;
    if (m.va > va(p) || va(p) >= m.va + m.size || m.offset + (va(p) - m.va) != (table->piece[at].file_page + p - table->piece[at].page) * 4096ull) wrong++;
    if (!(task.mapped[at / 64] >> (at % 64) & 1)) { maps++; if (m.size > most) most = m.size; }
    for (uint32_t q = m.first; q <= m.last; q++) task.mapped[q / 64] |= 1ull << (q % 64);
  }
  CHECK(!wrong);
  printf("test_cachefile: %s: %s, %u segments, %u pieces; %u maps for the whole of it, the largest %llu MiB\n", path, t.build, t.nsegs, table->count, maps, (unsigned long long)(most >> 20));
  xh_cachetab_free(&t);
}

// The id of the fixup: 0 for the plain one, another for each mode, the same twice, and the run's own settings are as before afterwards.
static void test_fixup_id(void)
{
  xh_text_fixup_x1 = true; xh_text_fixup_svc = true;
  const uint64_t x1 = xh_text_fixup_id(false, true), depac = xh_text_fixup_id(true, false), both = xh_text_fixup_id(true, true);
  CHECK(xh_text_fixup_x1 && xh_text_fixup_svc && !xh_text_fixup_depac);
  xh_text_fixup_x1 = xh_text_fixup_svc = false;
  CHECK(xh_text_fixup_id(false, false) == 0 && x1 && depac && both && x1 != depac && x1 != both && depac != both);
  CHECK(xh_text_fixup_id(false, true) == x1 && !xh_text_fixup_x1);
}

int main(void)
{
  table = calloc(1, XS_CACHE_BYTES);
  test_table();
  test_cut();
  test_pieces();
  test_look();
  test_region();
  if (getenv("ASOFT_CACHETAB")) test_real(getenv("ASOFT_CACHETAB"));
  free(table);
  test_fixup_id();
  printf("test_cachefile: %u checks, %u failed\n", checks, failed);
  return failed != 0;
}
