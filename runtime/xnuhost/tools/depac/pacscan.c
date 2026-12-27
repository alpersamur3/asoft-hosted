// SPDX-License-Identifier: MIT
// pacscan: how much of an arm64e Mach-O, kernel collection or dyld shared cache a CPU without pointer
// authentication cannot run, and (with --rewrite) a copy of it with every such instruction replaced by its plain
// equivalent (depac.c). Offline tool for the study in PACLESS-IOS27.md; the same depac.c goes into xnuhost.
//
//   pacscan [-v] [--top N] [--x1 [--no-depac]] [--rewrite DIR] [--codemap OUT] FILE      FILE: a Mach-O (fat or thin), a kernel collection / fileset
//                                                    kernel, or the main file of a dyld shared cache (its
//                                                    subcaches next to it are read too)
//
// Only the code sections of each image are looked at (S_ATTR_PURE_INSTRUCTIONS / SOME_INSTRUCTIONS), minus
// LC_DATA_IN_CODE ranges. As a measure of what a pattern match over a whole executable page (what the host's
// text_fixup sees) would get wrong, every word of the other sections of executable segments is classified too:
// "stray" in the report.
//
// --x1: the arm64e.x1 instructions (x1.h) too: counted per class, rewritten by --rewrite, and in the code map the pages whose data
// looks like one that the fixup would change. Without it the output and the map are as before.
// --no-depac (with --x1): for x1=on with depac off: only the x1 words are rewritten, pointer authentication stays; the map, its
// protected pages and the corecrypto seals are those of that mode (the report still counts the PAC words). The map's header says
// which mode it was made for.
// arm64e is cpusubtype 2, or 12 (arm64e.x1). A fat file's slices of either are looked at; an arm64 file or slice of another subtype
// than 0, 2 and 12 is not, and is printed (with --x1: every subtype seen, with its count).
#define _GNU_SOURCE
#include "depac.h"
#include "depac_map.h"
#include "textfix.h"
#include <dirent.h>
#include <errno.h>
#include <ftw.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define MH_MAGIC_64 0xfeedfacfu
#define FAT_MAGIC 0xcafebabeu
#define LC_SEGMENT_64 0x19
#define LC_DATA_IN_CODE 0x29
#define LC_FILESET_ENTRY 0x80000035u
#define S_ATTR_PURE 0x80000000u
#define S_ATTR_SOME 0x00000400u
#define VM_PROT_EXECUTE 4

typedef struct { uint8_t *p; size_t len; int fd; char path[1024]; } file_t;
enum { X_LDAPR, X_LDAPUR, X_FJCVTZS, X_FCMLA, X_FCADD, X_FLAGM, X_N };
static const char *const x_names[X_N] = { "ldapr[bh] (RCpc, v8.3)", "ldapur/stlur (RCpc2, v8.4)", "fjcvtzs (JSCVT, v8.3)", "fcmla (FCMA, v8.3)", "fcadd (FCMA, v8.3)", "cfinv/rmif/setf/xaflag/axflag (FlagM, v8.4)" };
typedef struct { uint64_t counts[DEPAC_CLASSES], traps, words, hint_pac, data_in_code_hits, extra[X_N], x1[X1_CLASSES], x1_traps, x1_in_dic; } stats_t;
static bool g_x1, g_no_depac;
static unsigned g_map_mode;
// arm64 slices, thin files and cache images seen, by cpusubtype
static struct { uint32_t sub; uint64_t count; } g_subs[32]; static unsigned g_nsubs;
static void note_subtype(uint32_t sub)
{
  unsigned i = 0;
  while (i < g_nsubs && g_subs[i].sub != sub) i++;
  if (i == g_nsubs) { if (g_nsubs == 32) return; g_subs[g_nsubs++].sub = sub; }
  g_subs[i].count++;
}
static bool arm64e_subtype(uint32_t sub) { return (sub & 0xffffff) == 2 || (sub & 0xffffff) == 12; }
static bool known_subtype(uint32_t sub) { return arm64e_subtype(sub) || (sub & 0xffffff) == 0; }
static void report_subtypes(void)
{
  if (g_x1) {
    printf("  arm64 cpusubtypes seen:");
    for (unsigned i = 0; i < g_nsubs; i++) printf(" 0x%08x x%" PRIu64, g_subs[i].sub, g_subs[i].count);
    printf("\n");
  }
  for (unsigned i = 0; i < g_nsubs; i++)
    if (!known_subtype(g_subs[i].sub)) printf("  unknown arm64 cpusubtype 0x%08x: %" PRIu64 " not looked at\n", g_subs[i].sub, g_subs[i].count);
}
// Armv8.3/8.4 instructions that are not PAC but that a core without PAC (an Armv8.2 one) lacks as well.
static int extra_class(uint32_t w)
{
  if ((w & 0x3ffffc00u) == 0x38bfc000u) return X_LDAPR;
  if ((w & 0x3f200c00u) == 0x19000000u) return X_LDAPUR;
  if ((w & 0xfffffc00u) == 0x1e7e0000u) return X_FJCVTZS;
  if ((w & 0xbf20e400u) == 0x2e00c400u || (w & 0xbf009400u) == 0x2f001000u) return X_FCMLA;
  if ((w & 0xbf20ec00u) == 0x2e00e400u) return X_FCADD;
  if (w == 0xd500401fu || w == 0xd500403fu || w == 0xd500405fu || (w & 0xffe07c10u) == 0xba000400u || (w & 0xffffbc1fu) == 0x3a00080du) return X_FLAGM;
  return -1;
}
typedef struct { char name[160]; uint64_t pac, words; } img_t;

static stats_t g_code, g_stray;
static uint64_t g_stray_words, g_images, g_sections;
static img_t *g_imgs; static size_t g_nimgs, g_capimgs;
static const char *g_rewrite_dir;
static int g_verbose;
static uint64_t g_sealed, g_unsealed;
static file_t g_dfiles[128]; static int g_ndfiles;
static const char *g_file_of(const uint8_t *p, uint64_t *off);   // which file (and where in it) a byte of a mapped file is
static struct { char name[40]; uint64_t words, pac; } g_strays[64]; static int g_nstrays;
static void note_stray(const char *seg, const char *sect, uint64_t words, uint64_t pac)
{
  char nm[40]; snprintf(nm, sizeof nm, "%s,%s", seg, sect);
  int i;
  for (i = 0; i < g_nstrays; i++) if (!strcmp(g_strays[i].name, nm)) break;
  if (i == g_nstrays) { if (g_nstrays == 64) return; strcpy(g_strays[g_nstrays++].name, nm); }
  g_strays[i].words += words; g_strays[i].pac += pac;
}

static int map_file(const char *path, file_t *f, bool writable)
{
  struct stat st;
  f->fd = open(path, O_RDONLY);
  if (f->fd < 0 || fstat(f->fd, &st)) return -1;
  f->len = (size_t)st.st_size;
  f->p = mmap(NULL, f->len, PROT_READ | (writable ? PROT_WRITE : 0), writable ? MAP_PRIVATE : MAP_SHARED, f->fd, 0);
  snprintf(f->path, sizeof f->path, "%s", path);
  return f->p == MAP_FAILED ? -1 : 0;
}

static bool is_hint_pac(uint32_t w)       // hint #8..#29 and #7: pac*/aut*/xpaclri in the HINT space: NOPs on a plain CPU
{ return (w & 0xfffff01fu) == 0xd503201fu && (((w >> 5) & 0x7f) >= 7 && ((w >> 5) & 0x7f) <= 31 && ((w >> 5) & 0x7f) != 0x10 && ((w >> 5) & 0x7f) != 0x11 && ((w >> 5) & 0x7f) != 0x12 && ((w >> 5) & 0x7f) != 0x13 && ((w >> 5) & 0x7f) != 0x14 && ((w >> 5) & 0x7f) != 0x15 && ((w >> 5) & 0x7f) != 0x16 && ((w >> 5) & 0x7f) != 0x17); }

// patch collection: rewritten sections are written back into a private copy of the file
typedef struct { file_t f; bool dirty; } wfile_t;

static void scan_words(uint32_t *w, uint64_t n, stats_t *s, bool rewrite, const uint8_t *dic, uint64_t dic_n_bytes_base, uint64_t sect_fileoff, img_t *img, uint64_t *changed)
{
  (void)dic_n_bytes_base;
  for (uint64_t i = 0; i < n; i++) {
    uint32_t insn = w[i];
    s->words++;
    if (is_hint_pac(insn)) s->hint_pac++;
    depac_class c = depac_classify(insn);
    x1_class k = g_x1 ? x1_classify(insn) : X1_NONE;
    if (k != X1_NONE) {                                      // depac_classify claims none of these
      if (dic && dic[(sect_fileoff + i * 4) >> 2 >> 3] & (1u << (((sect_fileoff + i * 4) >> 2) & 7))) { s->x1_in_dic++; continue; }
      s->x1[k]++;
      uint32_t plain;
      x1_result r = x1_rewrite(insn, !g_no_depac, &plain);
      if (r == X1_TRAP) s->x1_traps++;
      else if (r == X1_REWRITTEN && rewrite) { w[i] = plain; (*changed)++; }
      continue;
    }
    if (c == DEPAC_NONE) { int x = extra_class(insn); if (x >= 0) s->extra[x]++; continue; }
    if (dic && dic[(sect_fileoff + i * 4) >> 2 >> 3] & (1u << (((sect_fileoff + i * 4) >> 2) & 7))) { s->data_in_code_hits++; continue; }
    s->counts[c]++;
    if (img) img->pac++;
    uint32_t out;
    depac_result r = depac_rewrite(insn, &out);
    if (r == DEPAC_TRAP) s->traps++;
    else if (r == DEPAC_REWRITTEN && rewrite && !g_no_depac) { w[i] = out; (*changed)++; }
  }
}

typedef struct { uint8_t *base; size_t len; uint64_t addr_base; } view_t;   // a file seen at the offsets the load commands use

static img_t *new_img(const char *name)
{
  if (g_nimgs == g_capimgs) { g_capimgs = g_capimgs ? g_capimgs * 2 : 1024; g_imgs = realloc(g_imgs, g_capimgs * sizeof *g_imgs); }
  img_t *i = &g_imgs[g_nimgs++];
  memset(i, 0, sizeof *i);
  snprintf(i->name, sizeof i->name, "%s", name);
  return i;
}

typedef struct { uint64_t addr, size; uint32_t off, flags; char sect[17], seg[17]; } sect_t;

// resolve(): file offset of a section's bytes, via the image's own view
typedef uint8_t *(*resolve_fn)(void *ctx, const sect_t *s, size_t *avail);
static const uint8_t *g_flat_base;

// ---- the code map (--codemap): pages of executable segments with a word the host's text fixup would change outside code ----------
#define MAP_PAGE 16384u         // the biggest page; the map has entries for every size in g_sizes (the guest runs 4 KiB pages; 16 KiB ones are the iOS device size)
static const unsigned g_sizes[] = { 16384, 4096 };
typedef struct { uint64_t key; uint16_t *ranges; uint32_t nranges; } mapent_t;
static mapent_t *g_mapents; static size_t g_nmapents, g_capmapents;
static const char *g_codemap_out;
static uint64_t g_dic_images, g_dic_ranges, g_dic_words, g_map_pac_data, g_map_words_noncode, g_map_pages_scanned, g_map_pages_unaligned, g_map_words_data, g_map_dup, g_map_conflicts;
static char g_map_fixups[8192]; static unsigned g_map_fixups_len;

// Which words of each mapped file are code (a bit per word), and the executable segments' byte ranges. A 16 KiB page of the file is not one
// image's: segments are not page aligned in the cache, so a page can hold the end of one image and the header of the next. The pages are
// looked at when every image has been, with all the bits in.
typedef struct { const uint8_t *base; size_t len; uint64_t *bits; } cfile_t;
static cfile_t g_cfiles[130]; static int g_ncfiles;
static const uint8_t *g_flat_view; static size_t g_flat_len;
typedef struct { const uint8_t *p; uint64_t size; } xseg_t;
static xseg_t *g_xsegs; static size_t g_nxsegs, g_capxsegs;

static cfile_t *cfile_of(const uint8_t *p)
{
  for (int i = 0; i < g_ncfiles; i++) if (p >= g_cfiles[i].base && p < g_cfiles[i].base + g_cfiles[i].len) return &g_cfiles[i];
  const uint8_t *base = NULL; size_t len = 0;
  for (int i = 0; i < g_ndfiles; i++) if (p >= g_dfiles[i].p && p < g_dfiles[i].p + g_dfiles[i].len) { base = g_dfiles[i].p; len = g_dfiles[i].len; }
  if (!base && g_flat_view && p >= g_flat_view && p < g_flat_view + g_flat_len) { base = g_flat_view; len = g_flat_len; }
  if (!base || g_ncfiles == 130) return NULL;
  cfile_t *c = &g_cfiles[g_ncfiles++];
  c->base = base; c->len = len; c->bits = calloc((len / 4 + 63) / 64, 8);
  return c;
}

static void mark_code(const uint8_t *p, uint64_t nwords, const uint8_t *dicmask)
{
  if (!g_codemap_out) return;
  cfile_t *c = cfile_of(p);
  if (!c || ((uintptr_t)(p - c->base) & 3)) return;
  uint64_t w0 = (uint64_t)(p - c->base) / 4;
  for (uint64_t i = 0; i < nwords && (w0 + i) * 4 < c->len; i++)
    if (!dicmask || !(dicmask[i >> 3] & (1u << (i & 7)))) c->bits[(w0 + i) >> 6] |= 1ull << ((w0 + i) & 63);
}

static void note_xseg(const uint8_t *p, uint64_t size)
{
  if (!g_codemap_out) return;
  if (g_nxsegs == g_capxsegs) { g_capxsegs = g_capxsegs ? g_capxsegs * 2 : 8192; g_xsegs = realloc(g_xsegs, g_capxsegs * sizeof *g_xsegs); }
  g_xsegs[g_nxsegs++] = (xseg_t){ p, size };
}

static void map_page(const uint8_t *page, const cfile_t *c, unsigned psz)
{
  const uint32_t *w = (const uint32_t *)page;
  uint64_t w0 = (uint64_t)(page - c->base) / 4;
  uint8_t code[MAP_PAGE / 4];
  bool ambiguous = false;
  g_map_pages_scanned++;
  for (unsigned i = 0; i < psz / 4; i++) {
    code[i] = (c->bits[(w0 + i) >> 6] >> ((w0 + i) & 63)) & 1;
    if (!code[i]) { g_map_words_noncode++; depac_class k = depac_classify(w[i]); if (k != DEPAC_NONE && k != DEPAC_LDAPR) g_map_pac_data++; }
    if (!code[i] && xh_textfix_word(w[i], true, !g_no_depac, g_x1) != w[i]) { ambiguous = true; g_map_words_data++; }
  }
  if (!ambiguous) return;
  uint16_t *r = malloc(sizeof(uint16_t) * 2 * (psz / 8 + 1));
  uint32_t n = 0;
  for (unsigned i = 0; i < psz / 4;) {
    if (!code[i]) { i++; continue; }
    unsigned j = i;
    while (j < psz / 4 && code[j]) j++;
    r[2 * n] = (uint16_t)i; r[2 * n + 1] = (uint16_t)j; n++;
    i = j;
  }
  if (g_nmapents == g_capmapents) { g_capmapents = g_capmapents ? g_capmapents * 2 : 4096; g_mapents = realloc(g_mapents, g_capmapents * sizeof *g_mapents); }
  g_mapents[g_nmapents++] = (mapent_t){ xh_codemap_hash(page, psz), r, n };
}

static void map_pages(void)
{
  if (!g_codemap_out) return;
  for (size_t i = 0; i < g_nxsegs; i++) {
    cfile_t *c = cfile_of(g_xsegs[i].p);
    if (!c) continue;
    uint64_t off = (uint64_t)(g_xsegs[i].p - c->base), end = off + g_xsegs[i].size;
    for (uint64_t pg = off & ~(uint64_t)(MAP_PAGE - 1); pg < end; pg += MAP_PAGE) {
      if (pg + MAP_PAGE > c->len) { g_map_pages_unaligned++; continue; }      // a last partial page of a file
      for (unsigned k = 0; k < sizeof g_sizes / sizeof *g_sizes; k++)
        for (unsigned sub = 0; sub < MAP_PAGE; sub += g_sizes[k]) map_page(c->base + pg + sub, c, g_sizes[k]);
    }
  }
}

static int cmp_mapent(const void *a, const void *b) { const mapent_t *x = a, *y = b; return x->key < y->key ? -1 : x->key > y->key ? 1 : 0; }

static int write_codemap(void)
{
  if (!g_codemap_out) return 0;
  map_pages();
  qsort(g_mapents, g_nmapents, sizeof *g_mapents, cmp_mapent);
  // the same contents twice (identical pages in two images): the code is what both agree is code
  size_t n = 0;
  for (size_t i = 0; i < g_nmapents; i++) {
    if (n && g_mapents[n - 1].key == g_mapents[i].key) {
      g_map_dup++;
      mapent_t *a = &g_mapents[n - 1], *b = &g_mapents[i];
      bool same = a->nranges == b->nranges && !memcmp(a->ranges, b->ranges, a->nranges * 4);
      if (!same) {
        g_map_conflicts++;
        uint8_t *fa = calloc(MAP_PAGE / 4, 1), *fb = calloc(MAP_PAGE / 4, 1);
        for (uint32_t k = 0; k < a->nranges; k++) memset(fa + a->ranges[2 * k], 1, a->ranges[2 * k + 1] - a->ranges[2 * k]);
        for (uint32_t k = 0; k < b->nranges; k++) memset(fb + b->ranges[2 * k], 1, b->ranges[2 * k + 1] - b->ranges[2 * k]);
        uint32_t m = 0;
        for (unsigned x = 0; x < MAP_PAGE / 4;) {
          if (!(fa[x] && fb[x])) { x++; continue; }
          unsigned y = x;
          while (y < MAP_PAGE / 4 && fa[y] && fb[y]) y++;
          a->ranges[2 * m] = (uint16_t)x; a->ranges[2 * m + 1] = (uint16_t)y; m++;
          x = y;
        }
        a->nranges = m;
        free(fa); free(fb);
      }
      free(b->ranges);
      continue;
    }
    g_mapents[n++] = g_mapents[i];
  }
  g_nmapents = n;
  size_t ranges_total = 0;
  for (size_t i = 0; i < n; i++) ranges_total += g_mapents[i].nranges;
  size_t index_off = sizeof(depac_map_header), ranges_off = index_off + n * sizeof(depac_map_entry), fixups_off = (ranges_off + ranges_total * 4 + 3) & ~3ull;
  size_t total = fixups_off + g_map_fixups_len;
  uint8_t *out = calloc(1, total);
  depac_map_header *h = (depac_map_header *)out;
  *h = (depac_map_header){ DEPAC_MAP_MAGIC, DEPAC_MAP_VERSION, 16384u | 4096u, (uint32_t)n, (uint32_t)fixups_off, g_map_fixups_len, { g_map_mode, 0 } };
  depac_map_entry *idx = (depac_map_entry *)(out + index_off);
  size_t at = ranges_off;
  for (size_t i = 0; i < n; i++) {
    idx[i] = (depac_map_entry){ g_mapents[i].key, (uint32_t)at, g_mapents[i].nranges };
    memcpy(out + at, g_mapents[i].ranges, g_mapents[i].nranges * 4);
    at += g_mapents[i].nranges * 4;
  }
  memcpy(out + fixups_off, g_map_fixups, g_map_fixups_len);
  const char *err;
  if (xh_codemap_load(out, total, &err)) { fprintf(stderr, "pacscan: the map it made does not load: %s\n", err); return -1; }
  FILE *f = fopen(g_codemap_out, "wb");
  if (!f || fwrite(out, 1, total, f) != total) { fprintf(stderr, "pacscan: cannot write %s\n", g_codemap_out); return -1; }
  fclose(f);
  fprintf(stderr, "pacscan: map pages looked at: %" PRIu64 " non-code words, %" PRIu64 " of them PAC-looking (non-LDAPR)\n", g_map_words_noncode, g_map_pac_data);
  fprintf(stderr, "pacscan: wrote %s: %zu pages (of %" PRIu64 " executable pages looked at; %" PRIu64 " unaligned), %zu ranges, %u bytes of text fixups, %zu bytes; %" PRIu64 " words of data that a whole-page fixup would change; %" PRIu64 " identical-content pages merged, %" PRIu64 " of them with other ranges\n",
          g_codemap_out, n, g_map_pages_scanned, g_map_pages_unaligned, ranges_total, g_map_fixups_len, total, g_map_words_data, g_map_dup, g_map_conflicts);
  return 0;
}

typedef struct { uint64_t addr, len; } dic_t;

static uint64_t scan_image(const uint8_t *hdr, const char *name, resolve_fn resolve, void *ctx, bool rewrite, bool use_dic, const uint8_t *dic_base, size_t dic_len, bool *dirty)
{
  (void)use_dic; (void)dic_base; (void)dic_len;
  uint32_t ncmds = *(const uint32_t *)(hdr + 16);
  const uint8_t *lc = hdr + 32;
  img_t *img = new_img(name);
  uint64_t changed = 0;
  uint8_t *text_p = NULL, *fips_p = NULL, *text_mask = NULL;
  uint64_t text_sz = 0;
  uint8_t orig_text_hmac[32];
  bool text_hashed = false;
  g_images++;
  // The image's own address (its header: __TEXT's), its LINKEDIT, and the data in code ranges (their offsets are from the header).
  uint64_t base_addr = 0, le_addr = 0, le_off = 0, dic_off = 0, dic_size = 0;
  bool have_text = false;
  for (const uint8_t *q = lc, *qe = lc; qe; qe = NULL) {
    q = lc;
    for (uint32_t i = 0; i < ncmds; i++, q += *(const uint32_t *)(q + 4)) {
      uint32_t cmd = *(const uint32_t *)q;
      if (cmd == LC_SEGMENT_64) {
        if (!memcmp(q + 8, "__TEXT", 7) && !have_text) { base_addr = *(const uint64_t *)(q + 24); have_text = true; }
        if (!memcmp(q + 8, "__LINKEDIT", 11)) { le_addr = *(const uint64_t *)(q + 24); le_off = *(const uint64_t *)(q + 40); }
      } else if (cmd == LC_DATA_IN_CODE) { dic_off = *(const uint32_t *)(q + 8); dic_size = *(const uint32_t *)(q + 12); }
    }
  }
  dic_t *dic = NULL; unsigned ndic = 0;
  if (dic_size >= 8 && le_addr) {
    sect_t ls = { .addr = le_addr + (dic_off - le_off), .size = dic_size, .off = (uint32_t)dic_off };
    size_t av = 0;
    const uint8_t *dp = dic_off >= le_off ? resolve(ctx, &ls, &av) : NULL;
    if (dp && av >= dic_size) {
      dic = malloc((dic_size / 8) * sizeof *dic);
      for (uint32_t k = 0; k + 8 <= dic_size; k += 8) {
        uint32_t o = *(const uint32_t *)(dp + k); uint16_t l = *(const uint16_t *)(dp + k + 4);
        dic[ndic++] = (dic_t){ base_addr + o, l };
        g_dic_words += l / 4;
      }
      g_dic_images++; g_dic_ranges += ndic;
    }
  }
  for (uint32_t i = 0; i < ncmds; i++, lc += *(const uint32_t *)(lc + 4)) {
    if (*(const uint32_t *)lc != LC_SEGMENT_64) continue;
    uint32_t initprot = *(const uint32_t *)(lc + 60), nsects = *(const uint32_t *)(lc + 64);
    if (!(initprot & VM_PROT_EXECUTE)) {                       // a kext's __TEXT is not executable, but holds the integrity seal
      const uint8_t *q = lc + 72;
      for (uint32_t k = 0; k < nsects; k++, q += 80)
        if (!memcmp(q, "__fips_hmacs", 13)) {
          sect_t fs = { .addr = *(const uint64_t *)(q + 32), .size = *(const uint64_t *)(q + 40), .off = *(const uint32_t *)(q + 48) };
          size_t av = 0;
          uint8_t *fp = resolve(ctx, &fs, &av);
          if (fp && av >= 32 && fs.size >= 32) fips_p = fp;
        }
      continue;
    }
    uint64_t seg_addr = *(const uint64_t *)(lc + 24), seg_fileoff = *(const uint64_t *)(lc + 40), seg_filesize = *(const uint64_t *)(lc + 48);
    if (g_codemap_out && seg_filesize) {
      sect_t ss = { .addr = seg_addr, .size = seg_filesize, .off = (uint32_t)seg_fileoff };
      size_t av = 0;
      const uint8_t *seg_p = resolve(ctx, &ss, &av);
      if (seg_p && av >= seg_filesize) note_xseg(seg_p, seg_filesize);
    }
    const uint8_t *sp = lc + 72;
    for (uint32_t k = 0; k < nsects; k++, sp += 80) {
      sect_t s = { 0 };
      memcpy(s.sect, sp, 16); memcpy(s.seg, sp + 16, 16);
      s.addr = *(const uint64_t *)(sp + 32); s.size = *(const uint64_t *)(sp + 40);
      s.off = *(const uint32_t *)(sp + 48); s.flags = *(const uint32_t *)(sp + 64);
      if (!s.size || (s.flags & 0xff) == 1 /* S_ZEROFILL */) continue;
      size_t avail = 0;
      uint8_t *p = resolve(ctx, &s, &avail);
      if (!p || avail < s.size) continue;
      if (!strcmp(s.sect, "__text") && !text_p) { text_p = p; text_sz = s.size; depac_fips_hmac(p, s.size, orig_text_hmac); text_hashed = true; }
      if (!strcmp(s.sect, "__fips_hmacs") && s.size >= 32) fips_p = p;
      bool code = (s.flags & (S_ATTR_PURE | S_ATTR_SOME)) || !strcmp(s.sect, "__text") || !strcmp(s.sect, "__bootcode");   // __KLD,__text has no flags
      uint64_t n = s.size / 4;
      g_sections++;
      if (code) {
        // data-in-code ranges: mask them as a bitmap over this section
        uint8_t *mask = NULL;
        if (ndic) {
          mask = calloc((n + 7) / 8 + 1, 1);
          for (unsigned d = 0; d < ndic; d++)
            for (uint64_t o = dic[d].addr & ~3ull; o < dic[d].addr + dic[d].len; o += 4)
              if (o >= s.addr && o < s.addr + s.size) { uint64_t wi = (o - s.addr) / 4; mask[wi >> 3] |= 1u << (wi & 7); }
        }
        mark_code(p, n, mask);
        uint64_t before = changed;
        scan_words((uint32_t *)p, n, &g_code, rewrite, mask, 0, 0, img, &changed);
        img->words += n;
        if (changed != before && dirty) *dirty = true;
        if (p == text_p && !text_mask) text_mask = mask; else free(mask);
      } else {
        uint64_t b4 = 0, a4 = 0;
        for (int c = 1; c < DEPAC_LDAPR; c++) b4 += g_stray.counts[c];
        scan_words((uint32_t *)p, n, &g_stray, false, NULL, 0, 0, NULL, &changed);
        for (int c = 1; c < DEPAC_LDAPR; c++) a4 += g_stray.counts[c];
        g_stray_words += n;
        note_stray(s.seg, s.sect, n, a4 - b4);
      }
    }
  }
  if (fips_p && text_hashed) {
    // corecrypto's integrity seal: does the stored value match the text as it was, and what is it for the text as the guest will have it?
    // (the fixup as xnuhost makes it, on the code words only: not the data in code, which it leaves alone)
    uint8_t now[32];
    uint8_t *copy = malloc(text_sz);
    memcpy(copy, text_p, text_sz);
    if (!rewrite) {
      uint32_t *cw = (uint32_t *)copy;
      for (uint64_t wi = 0; wi < text_sz / 4; wi++)
        if (!text_mask || !(text_mask[wi >> 3] & (1u << (wi & 7)))) cw[wi] = xh_textfix_word(cw[wi], false, !g_no_depac, g_x1);
    }
    depac_fips_hmac(copy, text_sz, now);
    free(copy);
    uint8_t stored_orig[32];
    memcpy(stored_orig, fips_p, 32);
    bool good = !memcmp(orig_text_hmac, fips_p, 32);
    uint64_t off; const char *file = g_file_of(fips_p, &off);
    if (good) {
      g_sealed++;
      // The kernel takes a fixup of at most 16 bytes (cs_text_fixup_parse): the 32-byte seal goes in as two.
      printf("seal %s: __fips_hmacs of the original text is right; for the text as the guest will have it:\n", name);
      for (int half = 0; half < 2; half++) {
        if (!memcmp(stored_orig + 16 * half, now + 16 * half, 16)) continue;
        char line[400];
        int ln = snprintf(line, sizeof line, "%s,%" PRIx64 ",", file ? file : "?", off + 16 * half);
        for (int i = 0; i < 16; i++) ln += snprintf(line + ln, sizeof line - ln, "%02x", stored_orig[16 * half + i]);
        ln += snprintf(line + ln, sizeof line - ln, ",");
        for (int i = 0; i < 16; i++) ln += snprintf(line + ln, sizeof line - ln, "%02x", now[16 * half + i]);
        printf("  text-fixup %s\n", line);
        if (g_map_fixups_len + ln + 1 <= sizeof g_map_fixups) { memcpy(g_map_fixups + g_map_fixups_len, line, ln + 1); g_map_fixups_len += ln + 1; }
      }
      if (rewrite) memcpy(fips_p, now, 32);
    } else {
      g_unsealed++;
    }
  }
  free(text_mask);
  free(dic);
  return changed;
}

// ---- thin Mach-O / fileset (kernel collection) -------------------------------------------------------------------
typedef struct { uint8_t *base; size_t len; } flat_t;
static uint8_t *resolve_flat(void *ctx, const sect_t *s, size_t *avail)
{
  flat_t *f = ctx;
  if (s->off >= f->len) return NULL;
  *avail = f->len - s->off;
  return f->base + s->off;
}

static int scan_macho(uint8_t *base, size_t len, const char *label, bool rewrite, bool *dirty, uint64_t *changed)
{
  if (len < 32 || *(uint32_t *)base != MH_MAGIC_64) return -1;
  flat_t f = { base, len };
  g_flat_base = base; g_flat_view = base; g_flat_len = len;
  uint32_t filetype = *(uint32_t *)(base + 12), ncmds = *(uint32_t *)(base + 16);
  if (filetype == 0xc) {                                    // MH_FILESET: the images are the entries
    const uint8_t *lc = base + 32;
    for (uint32_t i = 0; i < ncmds; i++, lc += *(const uint32_t *)(lc + 4))
      if (*(const uint32_t *)lc == LC_FILESET_ENTRY) {
        uint64_t fileoff = *(const uint64_t *)(lc + 16);
        uint32_t nameoff = *(const uint32_t *)(lc + 24);
        if (fileoff < len) *changed += scan_image(base + fileoff, (const char *)lc + nameoff, resolve_flat, &f, rewrite, false, NULL, 0, dirty);
      }
  } else {
    *changed += scan_image(base, label, resolve_flat, &f, rewrite, true, base, len, dirty);
  }
  return 0;
}

// ---- dyld shared cache ---------------------------------------------------------------------------------------------
typedef struct { uint64_t addr, size, fileoff; int file; } dmap_t;
static dmap_t *g_maps; static size_t g_nmaps;

static const char *g_file_of(const uint8_t *p, uint64_t *off)
{
  for (int i = 0; i < g_ndfiles; i++)
    if (p >= g_dfiles[i].p && p < g_dfiles[i].p + g_dfiles[i].len) { *off = (uint64_t)(p - g_dfiles[i].p); const char *sl = strrchr(g_dfiles[i].path, '/'); return sl ? sl + 1 : g_dfiles[i].path; }
  if (g_flat_base) { *off = (uint64_t)(p - g_flat_base); return "(file)"; }
  *off = 0;
  return NULL;
}

static uint8_t *resolve_dsc(void *ctx, const sect_t *s, size_t *avail)
{
  (void)ctx;
  for (size_t i = 0; i < g_nmaps; i++)
    if (s->addr >= g_maps[i].addr && s->addr < g_maps[i].addr + g_maps[i].size) {
      uint64_t o = g_maps[i].fileoff + (s->addr - g_maps[i].addr);
      *avail = g_maps[i].addr + g_maps[i].size - s->addr;
      return g_dfiles[g_maps[i].file].p + o;
    }
  return NULL;
}

static int scan_dsc(const char *main_path, bool rewrite)
{
  char dir[1024], pre[256];
  const char *slash = strrchr(main_path, '/');
  snprintf(dir, sizeof dir, "%.*s", slash ? (int)(slash - main_path) : 1, slash ? main_path : ".");
  snprintf(pre, sizeof pre, "%s", slash ? slash + 1 : main_path);
  DIR *d = opendir(dir);
  struct dirent *e;
  char names[128][300]; int nn = 0;
  while (d && (e = readdir(d)))
    if (!strncmp(e->d_name, pre, strlen(pre)) && nn < 128) snprintf(names[nn++], sizeof names[0], "%s/%s", dir, e->d_name);
  if (d) closedir(d);
  g_maps = calloc(512, sizeof *g_maps);
  int main_idx = -1;
  for (int i = 0; i < nn; i++) {
    file_t f;
    if (map_file(names[i], &f, rewrite)) continue;
    if (f.len < 0x300 || memcmp(f.p, "dyld_v1", 7)) { munmap(f.p, f.len); close(f.fd); continue; }
    g_dfiles[g_ndfiles] = f;
    uint32_t mo = *(uint32_t *)(f.p + 0x10), mc = *(uint32_t *)(f.p + 0x14);
    for (uint32_t k = 0; k < mc && g_nmaps < 512; k++) {
      const uint64_t *m = (const uint64_t *)(f.p + mo + k * 32);
      g_maps[g_nmaps++] = (dmap_t){ m[0], m[1], m[2], g_ndfiles };
    }
    if (!strcmp(names[i], main_path)) main_idx = g_ndfiles;
    g_ndfiles++;
  }
  if (main_idx < 0) { fprintf(stderr, "pacscan: %s is not a dyld shared cache\n", main_path); return -1; }
  fprintf(stderr, "pacscan: dyld shared cache, %d files, %zu executable mappings\n", g_ndfiles, g_nmaps);
  file_t *mf = &g_dfiles[main_idx];
  uint32_t io = *(uint32_t *)(mf->p + 0x1c0), ic = *(uint32_t *)(mf->p + 0x1c4);
  bool dirty_file[128] = { 0 };
  uint64_t changed = 0;
  for (uint32_t i = 0; i < ic; i++) {
    const uint64_t *im = (const uint64_t *)(mf->p + io + i * 32);
    uint32_t pathoff = *(uint32_t *)(mf->p + io + i * 32 + 24);
    sect_t fake = { .addr = im[0], .size = 32 };
    size_t av;
    uint8_t *hdr = resolve_dsc(NULL, &fake, &av);
    if (!hdr || *(uint32_t *)hdr != MH_MAGIC_64) continue;
    bool dirty = false;
    note_subtype(*(uint32_t *)(hdr + 8));
    if (!known_subtype(*(uint32_t *)(hdr + 8))) continue;
    changed += scan_image(hdr, (const char *)mf->p + pathoff, resolve_dsc, NULL, rewrite, false, NULL, 0, &dirty);
    if (dirty) for (size_t m = 0; m < g_nmaps; m++) if (im[0] >= g_maps[m].addr && im[0] < g_maps[m].addr + g_maps[m].size) dirty_file[g_maps[m].file] = true;
  }
  if (rewrite) {
    // The scan changed private copies of the subcaches that hold code. Write each one out whole.
    for (int i = 0; i < g_ndfiles; i++) {
      if (!dirty_file[i]) continue;
      char out[1100];
      snprintf(out, sizeof out, "%s/%s", g_rewrite_dir, strrchr(g_dfiles[i].path, '/') + 1);
      FILE *o = fopen(out, "wb");
      if (!o || fwrite(g_dfiles[i].p, 1, g_dfiles[i].len, o) != g_dfiles[i].len) { fprintf(stderr, "pacscan: cannot write %s\n", out); return -1; }
      fclose(o);
      fprintf(stderr, "pacscan: wrote %s (%zu MB)\n", out, g_dfiles[i].len >> 20);
    }
  }
  (void)changed;
  return 0;
}


// ---- a directory tree (a mounted root file system): every arm64e Mach-O in it, each looked at on its own ------------------------------
static uint64_t g_tree_files, g_tree_macho, g_tree_skipped;
// The pages of a Mach-O file that exec reads (header and load commands): the kernel hashes them again from memory after that read, so a page
// of them that was fixed fails its hash ("CODE SIGNING: invalid initial page", posix_spawn 85, a respawn loop of usermanagerd). They go into
// the map with no code range: the page fixup leaves them alone.
static uint64_t g_hdr_pages;
static void header_pages(const uint8_t *base, size_t len)
{
  uint32_t sizeofcmds = *(const uint32_t *)(base + 20);
  uint64_t end = 32 + (uint64_t)sizeofcmds;
  static const unsigned sizes[2] = { 4096, 16384 };
  for (int z = 0; z < 2; z++) {
    for (uint64_t off = 0; off < end && off + sizes[z] <= len; off += sizes[z]) {
      if (g_nmapents == g_capmapents) { g_capmapents = g_capmapents ? g_capmapents * 2 : 4096; g_mapents = realloc(g_mapents, g_capmapents * sizeof *g_mapents); }
      g_mapents[g_nmapents++] = (mapent_t){ xh_codemap_hash(base + off, sizes[z]), malloc(4), 0 };
      g_hdr_pages++;
    }
  }
}

static int tree_visit(const char *path, const struct stat *st, int type, struct FTW *ftw)
{
  (void)ftw;
  if (type != FTW_F || !S_ISREG(st->st_mode) || st->st_size < 4096) return 0;
  if (strstr(path, "dyld_shared_cache")) return 0;
  g_tree_files++;
  file_t f;
  if (map_file(path, &f, false)) { g_tree_skipped++; return 0; }
  uint8_t *base = f.p; size_t len = f.len;
  uint32_t magic = *(uint32_t *)f.p;
  struct { uint8_t *base; size_t len; } slices[8];
  unsigned nslices = 0;
  if (__builtin_bswap32(magic) == FAT_MAGIC) {
    uint32_t n = __builtin_bswap32(*(uint32_t *)(f.p + 4));
    base = NULL;
    for (uint32_t i = 0; i < n && i < 8; i++) {
      const uint8_t *a = f.p + 8 + i * 20;
      uint32_t cpu = __builtin_bswap32(*(uint32_t *)a), sub = __builtin_bswap32(*(uint32_t *)(a + 4));
      uint32_t off = __builtin_bswap32(*(uint32_t *)(a + 8)), sz = __builtin_bswap32(*(uint32_t *)(a + 12));
      if (cpu != 0x0100000c) continue;
      note_subtype(sub);
      if (arm64e_subtype(sub) && (uint64_t)off + sz <= f.len) { slices[nslices].base = f.p + off; slices[nslices++].len = sz; }
    }
  } else {
    const bool thin64 = magic == MH_MAGIC_64 && *(uint32_t *)(f.p + 4) == 0x0100000c;
    if (thin64) note_subtype(*(uint32_t *)(f.p + 8));
    if (!thin64 || known_subtype(*(uint32_t *)(f.p + 8))) { slices[0].base = base; slices[0].len = len; nslices = 1; }
  }
  for (unsigned s = 0; s < nslices; s++) {
    base = slices[s].base; len = slices[s].len;
    if (len >= 32 && *(uint32_t *)base == MH_MAGIC_64 && *(uint32_t *)(base + 4) == 0x0100000c && *(uint32_t *)(base + 12) != 0xc) {
      uint64_t changed = 0; bool dirty = false;
      g_ndfiles = 0;
      scan_macho(base, len, path, false, &dirty, &changed);
      g_tree_macho++;
      header_pages(base, len);
      map_pages();
      for (int i = 0; i < g_ncfiles; i++) free(g_cfiles[i].bits);
      g_ncfiles = 0; g_nxsegs = 0; g_flat_view = NULL;
    }
  }
  munmap(f.p, f.len); close(f.fd);
  return 0;
}

static int cmp_img(const void *a, const void *b) { const img_t *x = a, *y = b; return y->pac > x->pac ? 1 : y->pac < x->pac ? -1 : 0; }

static void report(const char *what, int top)
{
  uint64_t total = 0;
  for (int c = 1; c < DEPAC_LDAPR; c++) total += g_code.counts[c];
  printf("%s\n", what);
  printf("  images: %" PRIu64 "   code sections: %" PRIu64 "   code words: %" PRIu64 " (%.1f MB)\n", g_images, g_sections, g_code.words, g_code.words * 4 / 1048576.0);
  printf("  HINT-space PAC words (NOPs on a plain CPU; made NOPs on a CPU with PAC too, counted as hint pac below): %" PRIu64 "\n", g_code.hint_pac);
  printf("  words a plain CPU cannot run: %" PRIu64 "  (%.3f%% of code words)\n", total, g_code.words ? 100.0 * total / g_code.words : 0.0);
  for (int c = 1; c < DEPAC_CLASSES; c++) printf("    %-12s %12" PRIu64 "%s\n", depac_class_name(c), g_code.counts[c], c == DEPAC_LDAPR ? "   (not PAC: Armv8.3 RCpc, rewritten to ldar[bh])" : "");
  printf("  other Armv8.3/8.4 words (not PAC; a core without PAC lacks them too):\n");
  for (int x = 0; x < X_N; x++) printf("    %-46s %12" PRIu64 "\n", x_names[x], g_code.extra[x]);
  printf("  of which no one-word rewrite (needs a SIGILL emulator): %" PRIu64 "\n", g_code.traps);
  printf("  words in LC_DATA_IN_CODE ranges that look like PAC (left alone): %" PRIu64 " (%" PRIu64 " images have such ranges: %" PRIu64 " ranges, %" PRIu64 " words)\n", g_code.data_in_code_hits, g_dic_images, g_dic_ranges, g_dic_words);
  uint64_t stray = 0;
  for (int c = 1; c < DEPAC_LDAPR; c++) stray += g_stray.counts[c];
  printf("  executable-segment words outside code sections: %" PRIu64 " (%.1f MB), of which look like PAC: %" PRIu64 "  (a pattern match over whole pages would change these)\n",
         g_stray_words, g_stray_words * 4 / 1048576.0, stray);
  if (g_nstrays) {
    printf("  non-code sections of executable segments (words, PAC-looking words):\n");
    for (int i = 0; i < g_nstrays; i++) printf("    %-34s %12" PRIu64 " %8" PRIu64 "\n", g_strays[i].name, g_strays[i].words, g_strays[i].pac);
  }
  if (g_x1) {
    uint64_t in_code = 0, in_stray = 0;
    for (int k = 1; k < X1_CLASSES; k++) { in_code += g_code.x1[k]; in_stray += g_stray.x1[k]; }
    printf("  arm64e.x1 words in code (x1.h): %" PRIu64 "; of them no one-word rewrite (SIGILL emulator): %" PRIu64 "; in LC_DATA_IN_CODE (left alone): %" PRIu64 "; outside code sections: %" PRIu64 "\n",
           in_code, g_code.x1_traps, g_code.x1_in_dic, in_stray);
    printf("    %-12s %12s %12s\n", "class", "code", "outside");
    for (int k = 1; k < X1_CLASSES; k++) printf("    %-12s %12" PRIu64 " %12" PRIu64 "\n", x1_class_name(k), g_code.x1[k], g_stray.x1[k]);
  }
  printf("  corecrypto integrity seals (__TEXT,__fips_hmacs): %" PRIu64 " good before the rewrite and re-made, %" PRIu64 " not good (image left to the emulator)\n", g_sealed, g_unsealed);
  if (top > 0 && g_nimgs > 1) {
    qsort(g_imgs, g_nimgs, sizeof *g_imgs, cmp_img);
    printf("  top images by non-HINT PAC words:\n");
    for (int i = 0; i < top && (size_t)i < g_nimgs; i++) printf("    %9" PRIu64 " of %10" PRIu64 " words  %s\n", g_imgs[i].pac, g_imgs[i].words, g_imgs[i].name);
  }
}


// pacscan --merge OUT IN...: the entries and fixups of several maps in one (the cache, a root file system)
static int merge_maps(int argc, char **argv)
{
  for (int i = 0; i < argc; i++) {
    file_t f;
    if (map_file(argv[i], &f, false) || f.len < sizeof(depac_map_header)) { fprintf(stderr, "pacscan: cannot read map %s\n", argv[i]); return 1; }
    const depac_map_header *h = (const depac_map_header *)f.p;
    if (h->magic != DEPAC_MAP_MAGIC) { fprintf(stderr, "pacscan: %s is not a map\n", argv[i]); return 1; }
    if (i && h->reserved[0] != g_map_mode) { fprintf(stderr, "pacscan: %s was made for another mode (%u, the first one %u)\n", argv[i], h->reserved[0], g_map_mode); return 1; }
    g_map_mode = h->reserved[0];
    const depac_map_entry *e = (const depac_map_entry *)(f.p + sizeof *h);
    for (uint32_t k = 0; k < h->count; k++) {
      if (g_nmapents == g_capmapents) { g_capmapents = g_capmapents ? g_capmapents * 2 : 4096; g_mapents = realloc(g_mapents, g_capmapents * sizeof *g_mapents); }
      uint16_t *r = malloc(e[k].nranges * 4 + 4);
      memcpy(r, f.p + e[k].ranges_off, e[k].nranges * 4);
      g_mapents[g_nmapents++] = (mapent_t){ e[k].key, r, e[k].nranges };
    }
    for (uint32_t at = 0; at < h->fixups_len;) {
      const char *line = (const char *)f.p + h->fixups_off + at;
      size_t n = strlen(line);
      bool have = false;
      for (unsigned q = 0; q < g_map_fixups_len; q += (unsigned)strlen(g_map_fixups + q) + 1) if (!strcmp(g_map_fixups + q, line)) have = true;
      if (!have && g_map_fixups_len + n + 1 <= sizeof g_map_fixups) { memcpy(g_map_fixups + g_map_fixups_len, line, n + 1); g_map_fixups_len += (unsigned)n + 1; }
      at += (unsigned)n + 1;
    }
  }
  return write_codemap() ? 1 : 0;
}

int main(int argc, char **argv)
{
  if (argc > 3 && !strcmp(argv[1], "--merge")) { g_codemap_out = argv[2]; return merge_maps(argc - 3, argv + 3); }
  const char *path = NULL;
  int top = 12;
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "-v")) g_verbose = 1;
    else if (!strcmp(argv[i], "--top") && i + 1 < argc) top = atoi(argv[++i]);
    else if (!strcmp(argv[i], "--x1")) g_x1 = true;
    else if (!strcmp(argv[i], "--no-depac")) g_no_depac = true;
    else if (!strcmp(argv[i], "--rewrite") && i + 1 < argc) g_rewrite_dir = argv[++i];
    else if (!strcmp(argv[i], "--codemap") && i + 1 < argc) g_codemap_out = argv[++i];
    else path = argv[i];
  }
  if (!path) { fprintf(stderr, "usage: pacscan [--top N] [--x1 [--no-depac]] [--rewrite DIR] [--codemap OUT] FILE\n"); return 2; }
  (void)g_verbose;
  if (g_no_depac && !g_x1) { fprintf(stderr, "pacscan: --no-depac is a mode of --x1\n"); return 2; }
  g_map_mode = g_x1 ? DEPAC_MAP_X1 | (g_no_depac ? DEPAC_MAP_NO_DEPAC : 0) : 0;
  bool rewrite = g_rewrite_dir != NULL;
  if (rewrite) mkdir(g_rewrite_dir, 0755);
  struct stat pst;
  if (!stat(path, &pst) && S_ISDIR(pst.st_mode)) {
    if (rewrite) { fprintf(stderr, "pacscan: --rewrite takes a file, not a tree\n"); return 2; }
    nftw(path, tree_visit, 32, FTW_PHYS);
    fprintf(stderr, "pacscan: %" PRIu64 " header/load-command pages left out of the fixup\n", g_hdr_pages);
    fprintf(stderr, "pacscan: %s: %" PRIu64 " files looked at, %" PRIu64 " arm64e Mach-O, %" PRIu64 " unreadable\n", path, g_tree_files, g_tree_macho, g_tree_skipped);
    report(path, top);
    report_subtypes();
    return write_codemap() ? 1 : 0;
  }
  file_t f;
  if (map_file(path, &f, rewrite)) { perror(path); return 1; }
  uint32_t magic = *(uint32_t *)f.p;
  uint64_t changed = 0;
  bool dirty = false;
  if (!memcmp(f.p, "dyld_v1", 7)) {
    if (scan_dsc(path, rewrite)) return 1;
  } else {
    uint8_t *base = f.p; size_t len = f.len;
    unsigned scanned = 0;
    if (__builtin_bswap32(magic) == FAT_MAGIC) {
      uint32_t n = __builtin_bswap32(*(uint32_t *)(f.p + 4));
      for (uint32_t i = 0; i < n; i++) {
        const uint8_t *a = f.p + 8 + i * 20;
        uint32_t cpu = __builtin_bswap32(*(uint32_t *)a), sub = __builtin_bswap32(*(uint32_t *)(a + 4));
        if (cpu != 0x0100000c) continue;
        note_subtype(sub);
        if (!arm64e_subtype(sub)) continue;
        base = f.p + __builtin_bswap32(*(uint32_t *)(a + 8)); len = __builtin_bswap32(*(uint32_t *)(a + 12));
        if (!scan_macho(base, len, path, rewrite, &dirty, &changed)) scanned++;                  // every arm64e slice
      }
      if (!scanned) { report_subtypes(); fprintf(stderr, "pacscan: %s: no arm64e slice (cpusubtype 2 or 12)\n", path); return 1; }
    } else if (len >= 32 && magic == MH_MAGIC_64 && *(uint32_t *)(f.p + 4) == 0x0100000c) {
      note_subtype(*(uint32_t *)(f.p + 8));
      if (!known_subtype(*(uint32_t *)(f.p + 8))) { report_subtypes(); fprintf(stderr, "pacscan: %s: not looked at\n", path); return 1; }
    }
    if (!scanned && scan_macho(base, len, path, rewrite, &dirty, &changed)) { fprintf(stderr, "pacscan: %s: not an arm64 Mach-O\n", path); return 1; }
    if (rewrite && dirty) {
      char out[1100];
      snprintf(out, sizeof out, "%s/%s", g_rewrite_dir, strrchr(path, '/') ? strrchr(path, '/') + 1 : path);
      FILE *o = fopen(out, "wb");
      if (!o || fwrite(f.p, 1, f.len, o) != f.len) { fprintf(stderr, "pacscan: cannot write %s\n", out); return 1; }
      fclose(o);
      fprintf(stderr, "pacscan: wrote %s\n", out);
    }
  }
  report(path, top);
  report_subtypes();
  return write_codemap() ? 1 : 0;
}
