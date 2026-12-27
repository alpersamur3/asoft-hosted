// SPDX-License-Identifier: MIT
// x1islands: the table of the CSSC islands (src/x1_table.h) for one arm64e.x1 dyld shared cache. Offline, on the PC.
//
//   x1islands [-j N] [--except LIST] [--sites FILE] [--left FILE] [--islands FILE] [--out FILE] CACHE
//     CACHE: dyld_shared_cache_arm64e_x1, its subcaches and its .symbols file next to it. --out: the table; --sites: every CSSC word with its
//     choice; --except: a file of paths, one a line: the system's files outside the cache. A page of a Mach-O among them with the contents
//     of a cache page is not in the table: the engine tells pages by contents alone, and in /usr/lib/dyld, which is in the cache too, the
//     branch would leave from another address (launchd died so). --left: the ones left to SIGILL, with the reason; --islands: every island as the engine will write it (site, island, words)
//
// For every CSSC word (abs, cnt, ctz, smax, smin, umax, umin) in a code section of the cache it says whether an island of plain
// instructions may stand for it, and with which free register: what the island destroys (the flags, one general or one vector register)
// must be dead right after the word, on every path. This file proves that, or gives the word up (choice 0: it stays and is emulated
// from SIGILL as before). The rules of the proof are at `walk` below.
#define _GNU_SOURCE
#include "x1.h"
#include "x1_table.h"
#include "depac_map.h"
#include <dirent.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

// ---- the cache ----------------------------------------------------------------------------------------------------------------------
typedef struct { uint64_t addr, size; const uint8_t *p; uint32_t prot; uint64_t *code; /* a bit per word: in a code section, not data in code, not sealed */ } map_t;
static map_t g_maps[600]; static unsigned g_nmaps;
static uint64_t g_base, g_sealed_words, g_code_words;
static const uint8_t *g_main;

static map_t *map_of(uint64_t va)
{
  static __thread unsigned last;
  if (va - g_maps[last].addr < g_maps[last].size) return &g_maps[last];
  unsigned lo = 0, hi = g_nmaps;
  while (lo < hi) { unsigned m = (lo + hi) / 2; if (g_maps[m].addr + g_maps[m].size <= va) lo = m + 1; else hi = m; }
  if (lo < g_nmaps && va >= g_maps[lo].addr) { last = lo; return &g_maps[lo]; }
  return NULL;
}
static const uint8_t *at(uint64_t va, uint64_t size)
{
  map_t *m = map_of(va);
  return m && size <= m->addr + m->size - va ? m->p + (va - m->addr) : NULL;
}
static bool code_word(uint64_t va, uint32_t *w)
{
  map_t *m = map_of(va);
  if (!m || !m->code || (va & 3)) return false;
  const uint64_t i = (va - m->addr) / 4;
  if (!(m->code[i >> 6] >> (i & 63) & 1)) return false;
  memcpy(w, m->p + (va - m->addr), 4);
  return true;
}

static int cmp_map(const void *a, const void *b) { const map_t *x = a, *y = b; return x->addr < y->addr ? -1 : x->addr > y->addr; }

static int load_cache(const char *path)
{
  char dir[1024];
  const char *slash = strrchr(path, '/'), *name = slash ? slash + 1 : path;
  snprintf(dir, sizeof dir, "%.*s", slash ? (int)(slash - path) : 1, slash ? path : ".");
  DIR *d = opendir(dir);
  struct dirent *e;
  while (d && (e = readdir(d))) {
    if (strncmp(e->d_name, name, strlen(name))) continue;
    const char *ext = strrchr(e->d_name, '.');
    if (ext && (!strcmp(ext, ".symbols") || !strcmp(ext, ".atlas") || !strcmp(ext, ".map") || !strcmp(ext, ".a2s"))) continue;   // never mapped by a guest
    char p[1400];
    snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
    int fd = open(p, O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) || st.st_size < 0x300) { if (fd >= 0) close(fd); continue; }
    const uint8_t *f = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (f == MAP_FAILED || memcmp(f, "dyld_v1", 7)) continue;
    if (!strcmp(e->d_name, name)) g_main = f;
    const uint32_t off = *(const uint32_t *)(f + 0x10), n = *(const uint32_t *)(f + 0x14);
    for (uint32_t i = 0; i < n && g_nmaps < 600; i++) {
      const uint8_t *m = f + off + 32 * i;
      const uint64_t *q = (const uint64_t *)m;
      if (q[2] + q[1] > (uint64_t)st.st_size) { fprintf(stderr, "x1islands: %s: a mapping past the file's end\n", p); return -1; }
      g_maps[g_nmaps++] = (map_t){ q[0], q[1], f + q[2], *(const uint32_t *)(m + 28), NULL };
    }
  }
  if (d) closedir(d);
  if (!g_main) { fprintf(stderr, "x1islands: %s is not a dyld shared cache\n", path); return -1; }
  qsort(g_maps, g_nmaps, sizeof *g_maps, cmp_map);
  g_base = g_maps[0].addr;
  for (unsigned i = 0; i < g_nmaps; i++) if (g_maps[i].prot & 4) g_maps[i].code = calloc(g_maps[i].size / 256 + 1, 8);
  // the code sections of every image, as tools/depac/pacscan marks them
  const uint32_t io = *(const uint32_t *)(g_main + 0x1c0), ic = *(const uint32_t *)(g_main + 0x1c4);
  for (uint32_t i = 0; i < ic; i++) {
    const uint64_t header = *(const uint64_t *)(g_main + io + 32 * i);
    const uint8_t *h = at(header, 32);
    if (!h || *(const uint32_t *)h != 0xfeedfacfu) continue;
    const uint32_t ncmds = *(const uint32_t *)(h + 16);
    uint64_t text = 0, le_addr = 0, le_off = 0; uint32_t dic_off = 0, dic_size = 0;
    bool sealed = false;
    const uint8_t *lc = h + 32;
    for (uint32_t k = 0; k < ncmds; k++, lc += *(const uint32_t *)(lc + 4)) {
      const uint32_t cmd = *(const uint32_t *)lc;
      if (cmd == 0x29) { dic_off = *(const uint32_t *)(lc + 8); dic_size = *(const uint32_t *)(lc + 12); }
      if (cmd != 0x19) continue;
      if (!memcmp(lc + 8, "__TEXT\0", 7)) text = *(const uint64_t *)(lc + 24);
      if (!memcmp(lc + 8, "__LINKEDIT", 11)) { le_addr = *(const uint64_t *)(lc + 24); le_off = *(const uint64_t *)(lc + 40); }
      for (uint32_t s = 0; s < *(const uint32_t *)(lc + 64); s++) if (!memcmp(lc + 72 + 80 * s, "__fips_hmacs", 13)) sealed = true;
    }
    lc = h + 32;
    for (uint32_t k = 0; k < ncmds; k++, lc += *(const uint32_t *)(lc + 4)) {
      if (*(const uint32_t *)lc != 0x19 || !(*(const uint32_t *)(lc + 60) & 4)) continue;
      for (uint32_t s = 0; s < *(const uint32_t *)(lc + 64); s++) {
        const uint8_t *q = lc + 72 + 80 * s;
        const uint64_t a = *(const uint64_t *)(q + 32), n = *(const uint64_t *)(q + 40) / 4;
        if (!(*(const uint32_t *)(q + 64) & 0x80000400u) && strncmp((const char *)q, "__text", 16)) continue;
        // corecrypto hashes its own text and compares it with the seal the code map's fixups made for the x1 rewrite alone: no islands there
        if (sealed) { g_sealed_words += n; continue; }
        map_t *m = map_of(a);
        if (!m || !m->code) continue;
        g_code_words += n;
        for (uint64_t w = (a - m->addr) / 4, end = w + n; w < end && w < m->size / 4; w++) m->code[w >> 6] |= 1ull << (w & 63);
      }
    }
    const uint8_t *dic = dic_size && dic_off >= le_off ? at(le_addr + (dic_off - le_off), dic_size) : NULL;
    for (uint32_t k = 0; dic && k + 8 <= dic_size; k += 8) {
      const uint64_t a = text + *(const uint32_t *)(dic + k), n = *(const uint16_t *)(dic + k + 4);
      map_t *m = map_of(a);
      if (m && m->code) for (uint64_t v = a & ~3ull; v < a + n; v += 4) { const uint64_t w = (v - m->addr) / 4; m->code[w >> 6] &= ~(1ull << (w & 63)); }
    }
  }
  return 0;
}

// ---- where control goes after a word ------------------------------------------------------------------------------------------------
static int64_t sx(uint64_t v, unsigned bits) { return (int64_t)(v << (64 - bits)) >> (64 - bits); }
typedef enum { GO_NEXT, GO_JUMP, GO_EITHER, GO_CALL, GO_CALL_REG, GO_RET, GO_TAIL_REG, GO_BR, GO_DIE, GO_UNKNOWN } go_t;
static go_t flow(uint32_t w, uint64_t va, uint64_t *target)
{
  if ((w & 0xfc000000u) == 0x14000000u) { *target = va + (uint64_t)(sx(w & 0x3ffffff, 26) * 4); return GO_JUMP; }
  if ((w & 0xfc000000u) == 0x94000000u) { *target = va + (uint64_t)(sx(w & 0x3ffffff, 26) * 4); return GO_CALL; }
  if ((w & 0xff000000u) == 0x54000000u || (w & 0x7e000000u) == 0x34000000u) { *target = va + (uint64_t)(sx(w >> 5 & 0x7ffff, 19) * 4); return GO_EITHER; }
  if ((w & 0x7e000000u) == 0x36000000u) { *target = va + (uint64_t)(sx(w >> 5 & 0x3fff, 14) * 4); return GO_EITHER; }
  if ((w & 0xfe000000u) == 0xd6000000u) {                              // branches to a register: opc 24:21
    switch (w >> 21 & 15) {
      case 0: return (w >> 10 & 63) ? GO_TAIL_REG : GO_BR;             // braaz brabz : br
      case 8: return GO_TAIL_REG;                                      // braa brab: signed function pointers and stubs; a switch is a plain br
      case 1: case 9: return GO_CALL_REG;
      case 2: return GO_RET;
      default: return GO_UNKNOWN;
    }
  }
  if (x1_classify(w) == X1_RETSPPC) return GO_RET;
  if ((w & 0xffe0001fu) == 0xd4200000u) return (w >> 5 & 0xffff) == 0xf000 ? GO_NEXT : GO_DIE;   // brk (0xf000: __builtin_debugtrap goes on)
  if ((w & 0xffff0000u) == 0) return GO_DIE;                           // udf
  if ((w & 0xff000000u) == 0xd4000000u) return GO_UNKNOWN;             // svc and its like
  const unsigned op0 = w >> 25 & 15;
  if (op0 < 4) return GO_UNKNOWN;                                      // reserved, SME, SVE
  if ((w & 0x7e000000u) == 0x74000000u) return GO_UNKNOWN;             // CMPBR
  return GO_NEXT;
}

// ---- the flags ------------------------------------------------------------------------------------------------------------------------
typedef enum { F_NONE, F_WRITE, F_READ } fl_t;                         // F_READ: reads them, or may, or writes only a part
static fl_t flags_of(uint32_t w)
{
  if ((w & 0x1f800000u) == 0x11000000u) return w >> 29 & 1 ? F_WRITE : F_NONE;            // add/sub immediate
  if ((w & 0x1f800000u) == 0x12000000u) return (w >> 29 & 3) == 3 ? F_WRITE : F_NONE;     // logical immediate; opc 3 = ands
  if ((w & 0x1f000000u) == 0x0a000000u) return (w >> 29 & 3) == 3 ? F_WRITE : F_NONE;     // logical register: ands, bics
  if ((w & 0x1f000000u) == 0x0b000000u) return w >> 29 & 1 ? F_WRITE : F_NONE;            // add/sub register
  if ((w & 0x1fe00000u) == 0x1a000000u) return (w >> 13 & 7) == 1 ? F_NONE : F_READ;      // addpt/subpt : adc, sbc, rmif, setf
  if ((w & 0x1fe00000u) == 0x1a400000u || (w & 0x1fe00000u) == 0x1a800000u) return F_READ;   // ccmp, csel
  if ((w & 0x1fe00000u) == 0x1ac00000u) return w >> 29 & 1 ? ((w & 0xffe0fc00u) == 0xbac00000u ? F_WRITE : F_READ) : F_NONE;  // subps
  if ((w & 0xff20fc07u) == 0x1e202000u) return F_WRITE;                                   // fcmp, fcmpe
  if ((w & 0xff200c00u) == 0x1e200400u || (w & 0xff200c00u) == 0x1e200c00u) return F_READ;   // fccmp, fcsel
  if ((w & 0xff000000u) == 0x54000000u) return F_READ;                                    // b.cond, bc.cond
  if ((w & 0x3b200c00u) == 0x19000400u) return F_READ;                                    // cpy*, set* (MOPS)
  if ((w & 0x3f208c00u) == 0x38208000u && (w >> 12 & 7) >= 1 && (w >> 12 & 7) <= 3) return F_READ;   // rcw*
  if ((w & 0x3f200c00u) == 0x19200800u) return F_READ;                                    // rcwcas
  if ((w & 0xffc00000u) == 0xd5000000u) {                                                 // system
    if ((w & 0xffffffe0u) == 0xd51b4200u) return F_WRITE;                                 // msr nzcv
    if ((w & 0xffffffe0u) == 0xd53b4200u || (w & 0xffffffc0u) == 0xd53b2400u) return F_READ;    // mrs nzcv, rndr
    if ((w & 0xfffff0ffu) == 0xd500401fu || (w & 0xfffff0ffu) == 0xd500403fu || (w & 0xfffff0ffu) == 0xd500405fu) return F_READ;   // cfinv xaflag axflag
  }
  return F_NONE;
}


// ---- functions that do not keep to the calling convention ------------------------------------------------------------------------------
// Apple's clang outlines sequences that leave the flags for their caller (`cmp; ret`, then `bl; b.hi`) or take them from it (`cset; ret`), 327,244
// calls in 24C69's cache: LLVM's upstream outliner does not. So a call to such a function is followed into it, and a word in one is given up
// where its return is reached. Special functions: the ones the local symbols call OUTLINED_FUNCTION_*, and any other whose flags a caller
// reads after a call, or that reads the flags at its entry (hand-written assembly), found by walking every call of the cache.
static uint64_t **g_special, **g_starts;     // per mapping: a bit per word
static uint64_t **g_leaves;                  // the special functions after whose return some caller reads the flags
static uint64_t g_outlined, g_nstarts;
static bool bit_at(uint64_t **bits, uint64_t va)
{
  map_t *m = map_of(va);
  if (!m || !m->code) return false;
  const uint64_t i = (va - m->addr) / 4;
  return __atomic_load_n(&bits[m - g_maps][i >> 6], __ATOMIC_RELAXED) >> (i & 63) & 1;
}
static bool set_bit(uint64_t **bits, uint64_t va)      // true: it was not set
{
  map_t *m = map_of(va);
  if (!m || !m->code || (va & 3)) return false;
  const uint64_t i = (va - m->addr) / 4, b = 1ull << (i & 63);
  return !(__atomic_fetch_or(&bits[m - g_maps][i >> 6], b, __ATOMIC_RELAXED) & b);
}
static uint64_t function_of(uint64_t va)               // the start of the function a word is in, 0: not found
{
  map_t *m = map_of(va);
  if (!m || !m->code) return 0;
  const uint64_t *b = g_starts[m - g_maps];
  uint64_t i = (va - m->addr) / 4, w = i >> 6, v = b[w] & (~0ull >> (63 - (i & 63)));
  while (!v) { if (!w) return 0; v = b[--w]; }
  return m->addr + (w * 64 + 63 - (unsigned)__builtin_clzll(v)) * 4;
}

static int load_functions(const char *cache)
{
  g_special = calloc(g_nmaps, sizeof *g_special); g_leaves = calloc(g_nmaps, sizeof *g_leaves); g_starts = calloc(g_nmaps, sizeof *g_starts);
  for (unsigned i = 0; i < g_nmaps; i++)
    if (g_maps[i].code) { g_special[i] = calloc(g_maps[i].size / 256 + 1, 8); g_leaves[i] = calloc(g_maps[i].size / 256 + 1, 8); g_starts[i] = calloc(g_maps[i].size / 256 + 1, 8); }
  const uint32_t io = *(const uint32_t *)(g_main + 0x1c0), ic = *(const uint32_t *)(g_main + 0x1c4);
  for (uint32_t i = 0; i < ic; i++) {                  // LC_FUNCTION_STARTS: ULEB128 distances from the header
    const uint64_t header = *(const uint64_t *)(g_main + io + 32 * i);
    const uint8_t *h = at(header, 32);
    if (!h || *(const uint32_t *)h != 0xfeedfacfu) continue;
    const uint8_t *lc = h + 32;
    uint64_t le_addr = 0, le_off = 0; uint32_t off = 0, size = 0;
    for (uint32_t k = 0; k < *(const uint32_t *)(h + 16); k++, lc += *(const uint32_t *)(lc + 4)) {
      if (*(const uint32_t *)lc == 0x26) { off = *(const uint32_t *)(lc + 8); size = *(const uint32_t *)(lc + 12); }
      if (*(const uint32_t *)lc == 0x19 && !memcmp(lc + 8, "__LINKEDIT", 11)) { le_addr = *(const uint64_t *)(lc + 24); le_off = *(const uint64_t *)(lc + 40); }
    }
    const uint8_t *p = size && off >= le_off ? at(le_addr + (off - le_off), size) : NULL, *end = p + size;
    uint64_t va = header;
    while (p && p < end) {
      uint64_t d = 0; unsigned shift = 0;
      while (p < end) { d |= (uint64_t)(*p & 0x7f) << shift; shift += 7; if (!(*p++ & 0x80)) break; }
      if (!d) break;
      va += d;
      g_nstarts += set_bit(g_starts, va);
    }
  }
  char p[1400];
  snprintf(p, sizeof p, "%s.symbols", cache);
  const int fd = open(p, O_RDONLY);
  struct stat st;
  if (fd < 0 || fstat(fd, &st)) { fprintf(stderr, "x1islands: %s: needed to know the outlined functions: %s\n", p, "cannot read it"); return -1; }
  const uint8_t *f = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0);
  close(fd);
  if (f == MAP_FAILED || memcmp(f, "dyld_v1", 7)) return -1;
  const uint64_t lo = *(const uint64_t *)(f + 0x48);
  const uint32_t *info = (const uint32_t *)(f + lo);   // nlistOffset, nlistCount, stringsOffset, stringsSize
  if (lo + info[2] + info[3] > (uint64_t)st.st_size || lo + info[0] + 16ull * info[1] > (uint64_t)st.st_size) return -1;
  for (uint32_t i = 0; i < info[1]; i++) {
    const uint8_t *n = f + lo + info[0] + 16ull * i;
    const uint32_t x = *(const uint32_t *)n;
    if (x < info[3] && !strncmp((const char *)f + lo + info[2] + x, "_OUTLINED_FUNCTION_", 19)) {
      const uint64_t va = *(const uint64_t *)(n + 8);
      set_bit(g_starts, va);
      g_outlined += set_bit(g_special, va);
    }
  }
  munmap((void *)(uintptr_t)f, (size_t)st.st_size);
  return 0;
}

// ---- the proof ------------------------------------------------------------------------------------------------------------------------
typedef enum { DEAD, LIVE_READ, LIVE_BR, LIVE_UNKNOWN, LIVE_LONG, LIVE_OUT, LIVE_RETURN, WHY_N } why_t;
static const char *const why_name[WHY_N] = { "dead", "used", "br to a register", "word not understood", "path too long", "leaves the code", "outlined function returns" };

typedef struct frame { uint64_t back; const struct frame *up; } frame_t;       // a followed call: where it returns
#define PATH_MAX_WORDS 3000
#define PATH_MAX_POINTS 512

// What a word does to v16..v29 as a mask of the ones it names (any register field: read or written, it is no longer known to be free).
// Vectors are named by loads and stores with bit 26 and by the vector and floating point group; lists (ld1-ld4, tbl) by their first.
static uint32_t vectors_of(uint32_t w)
{
  const uint32_t op0 = w >> 25 & 15;
  uint32_t m = 0;
#define V(field) (1u << (w >> (field) & 31))
#define NEXT(field, k) (1u << (((w >> (field)) + (k)) & 31))
#define LIST(field) (m |= V(field) | NEXT(field, 1) | NEXT(field, 2) | NEXT(field, 3))
  if ((op0 & 5) == 4) {                                                // loads and stores
    if (!(w & (1u << 26))) return 0;
    if ((w & 0xbe000000u) == 0x0c000000u) LIST(0);                     // structures
    else { m = V(0); if ((w & 0x3a000000u) == 0x28000000u) m |= V(10); }     // pairs
    return m;
  }
  if ((op0 & 7) == 7) { m = V(0) | V(10) | V(16); LIST(5); }           // vectors: rd, ra, rm, rn (tbl's list)
#undef V
#undef NEXT
#undef LIST
  return m;
}

// Is the flags' value (want_flags), or that of the vectors in *free (which is narrowed to those that are), dead at `start`, before the word
// there runs? Every path is followed to a word that writes the flags, or to a point where no convention keeps them:
//   - a call of, or a jump to, an ordinary function (not special, above): AAPCS64 and Swift pass nothing in the flags or in v16-v31 and keep
//     neither. Calls through a register go to ordinary functions, except a thread-local's thunk (`ldr x8, [x0]; blr x8`), which keeps the vectors;
//   - a return of an ordinary function to its caller;
//   - a brk or udf that ends the process.
// A call of a special function is followed into it and back. A plain `br` may be a switch: given up, except the cache builder's stub
// `adrp x16; add x16; br x16`. So is anything else not understood, and a path longer than PATH_MAX_WORDS in all.
static why_t walk(uint64_t start, bool want_flags, uint32_t *free_v)
{
  struct { uint64_t va; const frame_t *up; } stack[PATH_MAX_POINTS], seen[PATH_MAX_POINTS];
  frame_t frames[64];
  unsigned sp = 0, nseen = 0, nframes = 0, steps = 0;
  int own = -1;                                        // is the function we started in special? asked when its return is reached
  stack[sp].va = start; stack[sp++].up = NULL;
  while (sp) {
    uint64_t va = stack[--sp].va;
    const frame_t *up = stack[sp].up;
    for (;;) {
      uint32_t w;
      if (++steps > PATH_MAX_WORDS) return LIVE_LONG;
      if (!code_word(va, &w)) return LIVE_OUT;
      if (want_flags) {
        const fl_t f = flags_of(w);
        if (f == F_READ) return LIVE_READ;
        if (f == F_WRITE) break;
      } else if (!(*free_v &= ~vectors_of(w))) return LIVE_READ;
      uint64_t to = 0;
      const go_t g = flow(w, va, &to);
      if (g == GO_NEXT) { va += 4; continue; }
      if (g == GO_DIE || g == GO_TAIL_REG) break;
      if (g == GO_UNKNOWN) return LIVE_UNKNOWN;
      if (g == GO_CALL_REG) {
        if (want_flags) break;
        bool thunk = false;
        for (unsigned k = 1; k <= 4; k++) { uint32_t b; if (code_word(va - 4 * k, &b) && (b & 0xffffffe0u) == 0xf9400000u && (b & 31) == (w >> 5 & 31)) thunk = true; }
        if (!thunk) break;
        va += 4;
        continue;
      }
      if (g == GO_BR) {
        uint32_t a, b;
        if (code_word(va - 8, &a) && code_word(va - 4, &b) && w == 0xd61f0200u && (a & 0x9f00001fu) == 0x90000010u && (b & 0xffc003ffu) == 0x91000210u) break;
        return LIVE_BR;
      }
      if (g == GO_RET) {
        if (up) { va = up->back; up = up->up; if (steps > PATH_MAX_WORDS / 2) return LIVE_LONG; continue; }
        if (own < 0) { const uint64_t f = function_of(start); own = !f || bit_at(g_special, f); }
        if (own) return LIVE_RETURN;
        break;
      }
      const bool special = bit_at(g_special, to);
      if (g == GO_CALL) {
        if (!special) break;
        if (nframes == 64) return LIVE_LONG;
        frames[nframes] = (frame_t){ va + 4, up };
        up = &frames[nframes++];
        va = to;
        continue;
      }
      if (!special && bit_at(g_starts, to)) { if (g == GO_JUMP) break; va += 4; continue; }     // a jump to an ordinary function: a tail call
      bool known = false;
      for (unsigned i = 0; i < nseen; i++) if (seen[i].va == to && seen[i].up == up) { known = true; break; }
      if (!known) {
        if (nseen == PATH_MAX_POINTS || sp == PATH_MAX_POINTS) return LIVE_LONG;
        seen[nseen].va = to; seen[nseen++].up = up;
        if (g == GO_JUMP) { va = to; continue; }
        stack[sp].va = to; stack[sp++].up = up;
      } else if (g == GO_JUMP) break;
      va += 4;
    }
  }
  return DEAD;
}

// ---- threads --------------------------------------------------------------------------------------------------------------------------
#define PART 0x100000u                                 // bytes of text a thread takes at a time
static unsigned g_jobs = 8;
typedef struct { unsigned map; uint64_t from, to; } part_t;
static part_t *g_parts; static unsigned g_nparts, g_next;
static void (*g_work)(const part_t *p, unsigned index);
static void *worker(void *arg) { (void)arg; for (unsigned i; (i = __atomic_fetch_add(&g_next, 1, __ATOMIC_RELAXED)) < g_nparts;) g_work(&g_parts[i], i); return NULL; }
static void run(void (*work)(const part_t *, unsigned))
{
  pthread_t t[64];
  g_work = work; g_next = 0;
  for (unsigned i = 0; i < g_jobs; i++) pthread_create(&t[i], NULL, worker, NULL);
  for (unsigned i = 0; i < g_jobs; i++) pthread_join(t[i], NULL);
}

static uint64_t g_new_special, g_calls, g_special_calls, g_unproven_calls;
static bool g_say_special;
static void special_part(const part_t *p, unsigned index)
{
  (void)index;
  uint64_t calls = 0, special = 0, unproven = 0;
  for (uint64_t va = p->from; va < p->to; va += 4) {
    uint32_t w;
    uint64_t to;
    if (!code_word(va, &w)) continue;
    if (bit_at(g_starts, va) && !bit_at(g_special, va) && walk(va, true, NULL) == LIVE_READ && set_bit(g_special, va)) {
      __atomic_fetch_add(&g_new_special, 1, __ATOMIC_RELAXED);
      if (g_say_special) printf("special: 0x%" PRIx64 " reads the flags at its entry\n", va);
    }
    const go_t g = flow(w, va, &to);
    // a function that leaves flags for its caller and ends in a jump to another one: that one leaves them
    if ((g == GO_JUMP || g == GO_EITHER) && bit_at(g_starts, to) && bit_at(g_leaves, function_of(va)) && set_bit(g_leaves, to)) {
      __atomic_fetch_add(&g_new_special, 1, __ATOMIC_RELAXED);
      set_bit(g_special, to);
    }
    if (g != GO_CALL) continue;
    set_bit(g_starts, to);
    calls++;
    special += bit_at(g_special, to);
    if (bit_at(g_leaves, to)) continue;
    // the flags after the call: read before they are written? (the call itself is over: walked from the word after it.) Or handed on to
    // the caller's own caller, by a function that leaves them?
    const why_t y = walk(va + 4, true, NULL);
    if (y == LIVE_UNKNOWN || y == LIVE_LONG || y == LIVE_BR) unproven++;
    if ((y == LIVE_READ || (y == LIVE_RETURN && bit_at(g_leaves, function_of(va)))) && set_bit(g_leaves, to)) {
      set_bit(g_special, to);
      __atomic_fetch_add(&g_new_special, 1, __ATOMIC_RELAXED);
      if (g_say_special) printf("special: 0x%" PRIx64 " leaves flags that 0x%" PRIx64 " reads\n", to, va + 4);
    }
  }
  __atomic_fetch_add(&g_calls, calls, __ATOMIC_RELAXED); __atomic_fetch_add(&g_special_calls, special, __ATOMIC_RELAXED); __atomic_fetch_add(&g_unproven_calls, unproven, __ATOMIC_RELAXED);
}

typedef struct { uint64_t va; uint32_t insn; uint8_t choice, why; bool code; } site_t;
typedef struct { site_t *s; unsigned n, cap; } sites_t;
static sites_t *g_part_sites;
static void sites_part(const part_t *p, unsigned index)
{
  sites_t *out = &g_part_sites[index];
  const map_t *m = &g_maps[p->map];
  for (uint64_t va = p->from; va < p->to; va += 4) {
    uint32_t w;
    memcpy(&w, m->p + (va - m->addr), 4);
    if (!x1_is_cssc(w)) continue;
    if (out->n == out->cap) { out->cap = out->cap ? out->cap * 2 : 256; out->s = realloc(out->s, out->cap * sizeof *out->s); }
    site_t *s = &out->s[out->n++];
    *s = (site_t){ .va = va, .insn = w, .code = code_word(va, &w) };
    if (!s->code) continue;
    if (x1_classify(w) == X1_CTZ) s->choice = X1_ISLAND_PLAIN;                     // needs nothing
    else if (x1_classify(w) == X1_CNT) {
      uint32_t v = 0x3fff0000u;                                                    // v16..v29
      s->why = (uint8_t)walk(va + 4, false, &v);
      if (s->why == DEAD) s->choice = (uint8_t)X1_ISLAND_V((unsigned)__builtin_ctz(v));
    } else {
      s->why = (uint8_t)walk(va + 4, true, NULL);
      if (s->why == DEAD) s->choice = X1_ISLAND_PLAIN;
    }
    if (s->choice && !x1_island_emit(w, s->choice, va, va, NULL)) { s->choice = X1_ISLAND_NONE; s->why = LIVE_UNKNOWN; }   // no island for these operands
  }
}

// ---- the table ------------------------------------------------------------------------------------------------------------------------
static void put_number(uint8_t **p, uint32_t v) { while (v > 0x7f) { *(*p)++ = (uint8_t)(v | 0x80); v >>= 7; } *(*p)++ = (uint8_t)v; }
typedef struct { uint64_t key; uint32_t page, first, n, words; bool drop; } page_t;
static int cmp_key(const void *a, const void *b) { const page_t *x = *(page_t *const *)a, *y = *(page_t *const *)b; return x->key < y->key ? -1 : x->key > y->key; }

// The keys of the pages with CSSC words in the Mach-O files that @list names (sorted), for --except. Slices are 4 KiB aligned at least.
static uint64_t *g_except; static size_t g_nexcept;
static int cmp_u64(const void *a, const void *b) { const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b; return x < y ? -1 : x > y; }
static int load_except(const char *list)
{
  FILE *f = fopen(list, "r");
  if (!f) { fprintf(stderr, "x1islands: cannot open %s\n", list); return -1; }
  char path[4096];
  size_t cap = 0, files = 0;
  while (fgets(path, sizeof path, f)) {
    path[strcspn(path, "\n")] = 0;
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    uint32_t magic = 0;
    struct stat st;
    if (fd < 0 || fstat(fd, &st)) { fprintf(stderr, "x1islands: cannot read %s\n", path); if (fd >= 0) close(fd); fclose(f); return -1; }
    if (pread(fd, &magic, 4, 0) == 4 && (magic == 0xfeedfacfu || magic == 0xbebafecau || magic == 0xbfbafecau)) {
      files++;
      static uint32_t buf[1 << 18];
      for (off_t o = 0; o < st.st_size; o += (off_t)sizeof buf) {
        const ssize_t got = pread(fd, buf, sizeof buf, o), want = st.st_size - o < (off_t)sizeof buf ? (ssize_t)(st.st_size - o) : (ssize_t)sizeof buf;
        if (got != want) { fprintf(stderr, "x1islands: cannot read %s\n", path); close(fd); fclose(f); return -1; }
        for (ssize_t q = 0; q + (ssize_t)X1_TABLE_PAGE <= got; q += X1_TABLE_PAGE) {
          const uint32_t *t = buf + q / 4;
          bool any = false;
          for (unsigned i = 0; i < X1_TABLE_PAGE / 4 && !any; i++) any = x1_is_cssc(t[i]);
          if (!any) continue;
          if (g_nexcept == cap) { cap = cap ? cap * 2 : 4096; g_except = realloc(g_except, cap * sizeof *g_except); }
          g_except[g_nexcept++] = X1_TABLE_KEY(xh_codemap_hash(t, X1_TABLE_PAGE));
        }
      }
    }
    close(fd);
  }
  fclose(f);
  if (g_nexcept) qsort(g_except, g_nexcept, sizeof *g_except, cmp_u64);
  printf("outside the cache: %zu Mach-O files, %zu pages with CSSC words\n", files, g_nexcept);
  return 0;
}

// ---- the proof on hand-made code (--self-test) ----------------------------------------------------------------------------------------
#define T 0x180000000ull
static int self_test(void)
{
  enum { NOP = 0xd503201f, RET = 0xd65f03c0, CMP = 0xeb01001f, CSET = 0x9a9f07e0, BR = 0xd61f0200, BLR = 0xd63f0100, BRK = 0xd4200020, CNTV = 0x0e205a10 /* cnt v16.8b, v16.8b */ };
  static uint32_t code[256];
  static uint64_t starts[4], special[4], *ps = starts, *pp = special;
#define B(from, to) (0x14000000u | ((uint32_t)((to) - (from)) & 0x3ffffffu))
#define BL(from, to) (0x94000000u | ((uint32_t)((to) - (from)) & 0x3ffffffu))
#define BEQ(from, to) (0x54000000u | ((uint32_t)((to) - (from)) & 0x7ffffu) << 5)
#define CBZ(from, to) (0xb4000000u | ((uint32_t)((to) - (from)) & 0x7ffffu) << 5)
  // The function under test is at word 0. Word 100: an ordinary function (cmp ; ret). 110: outlined, leaves flags (cmp ; ret). 120: outlined, reads
  // them (cset ; ret). 130: outlined, does not touch them (nop ; ret). 140: outlined, ends in a jump to 100.
  static const struct { const char *name; uint32_t w[8]; bool special; why_t flags; bool v16; } t[] = {
    { "written", { NOP, CMP, CSET, RET }, false, DEAD, true },
    { "read", { NOP, CSET, RET }, false, LIVE_READ, true },
    { "read on one path only", { CBZ(0, 3), CMP, RET, CSET, RET }, false, LIVE_READ, true },
    { "written on both paths", { CBZ(0, 3), CMP, RET, CMP, CSET, RET }, false, DEAD, true },
    { "b.eq reads", { BEQ(0, 2), RET, RET }, false, LIVE_READ, true },
    { "ccmp reads", { 0xfa410800, RET }, false, LIVE_READ, true },
    { "adc reads", { 0x9a010000, RET }, false, LIVE_READ, true },
    { "mrs nzcv reads", { 0xd53b4200, RET }, false, LIVE_READ, true },
    { "return of an ordinary function", { NOP, RET }, false, DEAD, true },
    { "return of an outlined function", { NOP, RET }, true, LIVE_RETURN, false },
    { "an outlined function that writes them first", { CMP, RET }, true, DEAD, false },
    { "call of an ordinary function, read after it", { BL(0, 100), CSET, RET }, false, DEAD, true },
    { "call of an outlined function that reads", { BL(0, 120), RET }, false, LIVE_READ, true },
    { "call of an outlined function that writes, read after it", { BL(0, 110), CSET, RET }, false, DEAD, true },
    { "call of an outlined function that leaves them, read after it", { BL(0, 130), CSET, RET }, false, LIVE_READ, true },
    { "call of an outlined function that leaves them, written after it", { BL(0, 130), CMP, RET }, false, DEAD, true },
    { "tail call of an ordinary function", { B(0, 100) }, false, DEAD, true },
    { "tail call of an outlined function that reads", { B(0, 120) }, false, LIVE_READ, true },
    { "a loop that never writes them", { NOP, B(1, 0) }, false, DEAD, true },
    { "a loop with an exit that reads", { CBZ(0, 2), B(1, 0), CSET, RET }, false, LIVE_READ, true },
    { "br", { BR }, false, LIVE_BR, false },
    { "the cache builder's stub", { 0x90000010, 0x91000210, BR }, false, DEAD, true },
    { "call through a register", { BLR, CSET, RET }, false, DEAD, true },
    { "brk", { BRK, CSET }, false, DEAD, true },
    { "sve", { 0x04a00000, CMP, RET }, false, LIVE_UNKNOWN, false },
    { "svc", { 0xd4001001, CMP, RET }, false, LIVE_UNKNOWN, false },
    { "v16 used", { CNTV, CMP, RET }, false, DEAD, false },
    { "ld1 of four from v13", { 0x0c4022ad, CMP, RET }, false, DEAD, false },
    { "ldp q15, q16", { 0xad4041ef, CMP, RET }, false, DEAD, false },
    { "str d16", { 0xfd0003f0, CMP, RET }, false, DEAD, false },
    { "tls thunk keeps the vectors", { 0xf9400008, BLR, CNTV, RET }, false, DEAD, false },
  };
  int bad = 0;
  g_maps[0] = (map_t){ .addr = T, .size = sizeof code, .p = (const uint8_t *)code };
  static uint64_t mask[4];
  memset(mask, 0xff, sizeof mask);
  g_maps[0].code = mask;
  g_nmaps = 1;
  g_starts = &ps; g_special = &pp;
  for (unsigned i = 0; i < sizeof t / sizeof *t; i++) {
    for (unsigned k = 0; k < 256; k++) code[k] = BRK;
    memcpy(code, t[i].w, sizeof t[i].w);
    code[100] = CMP; code[101] = RET; code[110] = CMP; code[111] = RET; code[120] = CSET; code[121] = RET; code[130] = NOP; code[131] = RET; code[140] = B(140, 100);
    memset(starts, 0, sizeof starts); memset(special, 0, sizeof special);
    static const unsigned at_[] = { 0, 100, 110, 120, 130, 140 };
    for (unsigned k = 0; k < 6; k++) { set_bit(g_starts, T + 4 * at_[k]); if (k > 1 || (k == 0 && t[i].special)) set_bit(g_special, T + 4 * at_[k]); }
    const why_t f = walk(T, true, NULL);
    uint32_t v = 1u << 16;
    const bool v16 = walk(T, false, &v) == DEAD;
    if (f != t[i].flags || v16 != t[i].v16) { printf("self-test: FAIL %s: flags %s, must be %s; v16 %s\n", t[i].name, why_name[f], why_name[t[i].flags], v16 ? "free" : "not free"); bad++; }
  }
  printf("self-test: %zu cases, %d failed\n", sizeof t / sizeof *t, bad);
  return bad != 0;
}

int main(int argc, char **argv)
{
  if (argc == 2 && !strcmp(argv[1], "--self-test")) return self_test();
  const char *cache = NULL, *out = NULL, *sites_file = NULL, *left_file = NULL, *islands_file = NULL;
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "-j") && i + 1 < argc) g_jobs = (unsigned)atoi(argv[++i]);
    else if (!strcmp(argv[i], "-v")) g_say_special = true;
    else if (!strcmp(argv[i], "--out") && i + 1 < argc) out = argv[++i];
    else if (!strcmp(argv[i], "--except") && i + 1 < argc) { if (load_except(argv[++i])) return 1; }
    else if (!strcmp(argv[i], "--sites") && i + 1 < argc) sites_file = argv[++i];
    else if (!strcmp(argv[i], "--left") && i + 1 < argc) left_file = argv[++i];
    else if (!strcmp(argv[i], "--islands") && i + 1 < argc) islands_file = argv[++i];
    else cache = argv[i];
  }
  if (!cache || g_jobs < 1 || g_jobs > 64) { fprintf(stderr, "usage: x1islands [-j N] [-v] [--except LIST] [--sites FILE] [--left FILE] [--islands FILE] [--out FILE] CACHE\n"); return 2; }
  if (load_cache(cache) || load_functions(cache)) return 1;
  g_parts = calloc(1u << 20, sizeof *g_parts);
  for (unsigned i = 0; i < g_nmaps; i++)
    if (g_maps[i].code) for (uint64_t o = 0; o < g_maps[i].size; o += PART)
      g_parts[g_nparts++] = (part_t){ i, g_maps[i].addr + o, g_maps[i].addr + (o + PART < g_maps[i].size ? o + PART : g_maps[i].size) };
  printf("cache: %" PRIu64 " code words, %" PRIu64 " function starts, %" PRIu64 " outlined functions; %" PRIu64 " words of sealed text left alone\n",
         g_code_words, g_nstarts, g_outlined, g_sealed_words);
  for (unsigned round = 1;; round++) {                 // a special function found makes the walks through it longer: until nothing new comes
    g_new_special = g_calls = g_special_calls = g_unproven_calls = 0;
    run(special_part);
    printf("round %u: %" PRIu64 " calls, %" PRIu64 " of special functions, %" PRIu64 " not followed to an end; %" PRIu64 " more that read or leave flags\n", round, g_calls, g_special_calls, g_unproven_calls, g_new_special);
    if (!g_new_special || round == 12) break;
  }
  g_part_sites = calloc(g_nparts, sizeof *g_part_sites);
  run(sites_part);
  unsigned n = 0;
  for (unsigned i = 0; i < g_nparts; i++) n += g_part_sites[i].n;
  site_t *s = malloc((n + 1ull) * sizeof *s);
  n = 0;
  for (unsigned i = 0; i < g_nparts; i++) { memcpy(s + n, g_part_sites[i].s, g_part_sites[i].n * sizeof *s); n += g_part_sites[i].n; }

  // the pages, their keys, and the ones whose contents come twice
  page_t *pg = calloc(n + 1ull, sizeof *pg);
  uint32_t np = 0;
  for (unsigned i = 0; i < n; i++) {
    const uint32_t page = (uint32_t)((s[i].va - g_base) / X1_TABLE_PAGE);
    if (!np || pg[np - 1].page != page) pg[np++] = (page_t){ .page = page, .first = i };
    page_t *p = &pg[np - 1];
    p->n++;
    p->words += x1_island_emit(s[i].insn, s[i].choice, s[i].va, s[i].va, NULL);
  }
  page_t **by = malloc((np + 1ull) * sizeof *by);
  for (uint32_t i = 0; i < np; i++) {
    const uint8_t *t = at(g_base + (uint64_t)pg[i].page * X1_TABLE_PAGE, X1_TABLE_PAGE);
    pg[i].drop = !t || !pg[i].words;
    if (t) pg[i].key = X1_TABLE_KEY(xh_codemap_hash(t, X1_TABLE_PAGE));
    by[i] = &pg[i];
  }
  qsort(by, np, sizeof *by, cmp_key);
  uint64_t twice_pages = 0, twice_sites = 0;
  for (uint32_t i = 0; i < np; i++)
    if ((i && by[i - 1]->key == by[i]->key) || (i + 1 < np && by[i + 1]->key == by[i]->key)) { if (!by[i]->drop) { twice_pages++; twice_sites += by[i]->n; } by[i]->drop = true; }

  uint64_t outside_pages = 0, outside_sites = 0;
  for (uint32_t i = 0; i < np && g_nexcept; i++)
    if (!pg[i].drop && bsearch(&pg[i].key, g_except, g_nexcept, sizeof *g_except, cmp_u64)) {
      pg[i].drop = true; outside_pages++; outside_sites += pg[i].n;
      if (g_say_special) printf("also outside the cache: page 0x%" PRIx64 "\n", g_base + (uint64_t)pg[i].page * X1_TABLE_PAGE);
    }

  // the gaps: per text mapping the first one after it that holds its islands and that every word of it reaches, else the last one before it
  x1_table_region regions[X1_TABLE_REGIONS];
  unsigned nr = 0;
  uint64_t taken[X1_TABLE_REGIONS];                    // end of the islands in it
  uint32_t kept = 0;
  uint64_t nsites = 0, reach_max = 0;
  FILE *fi = islands_file ? fopen(islands_file, "wb") : NULL;
  for (uint32_t i = 0; i < np;) {
    const map_t *m = map_of(g_base + (uint64_t)pg[i].page * X1_TABLE_PAGE);
    uint32_t e = i;
    uint64_t words = 0;
    while (e < np && map_of(g_base + (uint64_t)pg[e].page * X1_TABLE_PAGE) == m) { if (!pg[e].drop) words += pg[e].words; e++; }
    if (!words) { i = e; continue; }
    if (nr == X1_TABLE_REGIONS) { fprintf(stderr, "x1islands: more than %u text mappings with CSSC words\n", X1_TABLE_REGIONS); return 1; }
    const uint64_t need = (words * 4 + 0x3fff) & ~0x3fffull;
    uint64_t va = 0;
    const unsigned mi = (unsigned)(m - g_maps);
    for (int dir = 1; dir >= -1 && !va; dir -= 2)
      for (int64_t k = mi; k + dir >= 0 && k + dir < g_nmaps && !va; k += dir) {
        const map_t *lo = &g_maps[dir > 0 ? k : k - 1], *hi = &g_maps[dir > 0 ? k + 1 : k];
        // 16 KiB stay free on both sides of the islands
        uint64_t from = ((lo->addr + lo->size + 0x3fff) & ~0x3fffull) + 0x4000, to = hi->addr - 0x4000;
        for (unsigned q = 0; q < nr; q++) if (regions[q].va >= from && regions[q].va < to && taken[q] + 0x4000 > from) from = taken[q] + 0x4000;
        if (hi->addr < lo->addr + lo->size + 0x8000 || from + need > to) continue;
        const uint64_t at_va = dir > 0 ? from : to - need;
        const uint64_t far_up = at_va + need - m->addr, far_down = m->addr + m->size - at_va;
        if (dir > 0 ? far_up < 0x7fffff0 : far_down < 0x7fffff0) va = at_va;
        else break;
      }
    if (!va) { printf("no gap within reach of the text at 0x%" PRIx64 " (%" PRIu64 " island words): left to SIGILL\n", m->addr, words); for (; i < e; i++) pg[i].drop = true; continue; }
    regions[nr] = (x1_table_region){ va, (uint32_t)need, pg[i].page, pg[e - 1].page + 1, 0 };
    taken[nr++] = va + need;
    uint64_t used = 0;
    for (; i < e; i++) {
      if (pg[i].drop) continue;
      kept++;
      nsites += pg[i].n;
      for (unsigned k = pg[i].first; k < pg[i].first + pg[i].n; k++) {
        uint32_t w[X1_ISLAND_MAX];
        const uint64_t island = va + used;
        const unsigned c = x1_island_emit(s[k].insn, s[k].choice, s[k].va, island, w);
        const unsigned want = x1_island_emit(s[k].insn, s[k].choice, s[k].va, s[k].va, NULL);
        // every branch as the CPU will compute it
        const uint32_t there = x1_branch(s[k].va, island);
        if (c != want || (c && (s[k].va + (uint64_t)(sx(there & 0x3ffffff, 26) * 4) != island || island + 4 * (c - 1) + (uint64_t)(sx(w[c - 1] & 0x3ffffff, 26) * 4) != s[k].va + 4))) {
          fprintf(stderr, "x1islands: 0x%" PRIx64 ": out of reach\n", s[k].va); return 1;
        }
        const uint64_t d = island > s[k].va ? island - s[k].va : s[k].va - island;
        if (c && d > reach_max) reach_max = d;
        if (fi && c) { fwrite(&s[k].va, 8, 1, fi); fwrite(&island, 8, 1, fi); const uint32_t head[2] = { s[k].insn, c | s[k].choice << 8 }; fwrite(head, 4, 2, fi); fwrite(w, 4, X1_ISLAND_MAX, fi); }
        used += 4 * c;
      }
    }
  }
  if (fi) fclose(fi);

  // the report
  uint64_t free_n[X1_CLASSES] = { 0 }, left[X1_CLASSES][WHY_N] = { 0 }, dropped[X1_CLASSES] = { 0 }, code = 0, free_all = 0, data = 0, seal = 0, island_words = 0;
  FILE *fs = sites_file ? fopen(sites_file, "w") : NULL, *fl = left_file ? fopen(left_file, "w") : NULL;
  for (uint32_t i = 0; i < np; i++)
    for (unsigned k = pg[i].first; k < pg[i].first + pg[i].n; k++) {
      const x1_class c = x1_classify(s[k].insn);
      if (fs) fprintf(fs, "0x%" PRIx64 " %08x %s choice %u%s\n", s[k].va, s[k].insn, x1_class_name(c), pg[i].drop ? 0 : s[k].choice, s[k].code ? "" : " data");
      if (!s[k].code) { data++; continue; }
      code++;
      if (s[k].choice && !pg[i].drop) { free_n[c]++; free_all++; island_words += x1_island_emit(s[k].insn, s[k].choice, s[k].va, s[k].va, NULL); continue; }
      const char *why = s[k].choice ? "its page's contents come twice, or no gap" : why_name[s[k].why];
      if (s[k].choice) dropped[c]++; else left[c][s[k].why]++;
      if (fl) fprintf(fl, "0x%" PRIx64 " %08x %s %s\n", s[k].va, s[k].insn, x1_class_name(c), why);
    }
  if (fs) fclose(fs);
  if (fl) fclose(fl);
  (void)seal;
  printf("CSSC words in code: %" PRIu64 ", with an island: %" PRIu64 " (%.3f %%); outside code or sealed: %" PRIu64 "\n", code, free_all, code ? 100.0 * (double)free_all / (double)code : 0.0, data);
  for (int c = X1_ABS; c < X1_CLASSES; c++) {
    printf("  %-5s %8" PRIu64 " free; left:", x1_class_name((x1_class)c), free_n[c]);
    for (int y = LIVE_READ; y < WHY_N; y++) if (left[c][y]) printf(" %" PRIu64 " %s,", left[c][y], why_name[y]);
    printf(" %" PRIu64 " page twice or no gap\n", dropped[c]);
  }
  printf("pages of 4 KiB with CSSC words: %u, in the table %u, contents twice %" PRIu64 " (%" PRIu64 " words)\n", np, kept, twice_pages, twice_sites);
  printf("pages also outside the cache, left to SIGILL: %" PRIu64 " (%" PRIu64 " words)\n", outside_pages, outside_sites);
  printf("islands: %" PRIu64 " words (%.1f MiB), farthest branch %.2f MiB, %u regions:\n", island_words, (double)island_words * 4 / 1048576, (double)reach_max / 1048576, nr);
  for (unsigned i = 0; i < nr; i++) printf("  0x%" PRIx64 " +%u KiB for pages 0x%" PRIx64 "..\n", regions[i].va, regions[i].size >> 10, g_base + (uint64_t)regions[i].first_page * X1_TABLE_PAGE);
  if (!out) return 0;

  uint8_t *stream = malloc(np * 20ull + n), *p = stream, *keys = malloc(np * 6ull + 1);
  uint32_t last = 0, ki = 0;
  for (uint32_t i = 0; i < np; i++) {
    if (pg[i].drop) continue;
    for (int b = 0; b < 6; b++) keys[6 * ki + (unsigned)b] = (uint8_t)(pg[i].key >> (8 * b));
    ki++;
    bool plain = true;
    for (unsigned k = 0; k < pg[i].n; k++) plain = plain && s[pg[i].first + k].choice == X1_ISLAND_PLAIN;
    put_number(&p, pg[i].page - last);
    last = pg[i].page;
    put_number(&p, pg[i].n << 1 | !plain);
    put_number(&p, pg[i].words);
    if (!plain)
      for (unsigned k = 0; k < pg[i].n; k += 2) *p++ = (uint8_t)(s[pg[i].first + k].choice | (k + 1 < pg[i].n ? s[pg[i].first + k + 1].choice << 4 : 0));
  }
  x1_table_header h = { X1_TABLE_MAGIC, X1_TABLE_VERSION, kept, (uint32_t)nsites, nr, (uint32_t)(p - stream), g_base, *(const uint64_t *)(g_main + 0xf0), { 0 } };
  memcpy(h.uuid, g_main + 0x58, 16);
  const size_t total = sizeof h + nr * sizeof *regions + 6ull * kept + h.stream_len;
  uint8_t *file = malloc(total);
  memcpy(file, &h, sizeof h);
  memcpy(file + sizeof h, regions, nr * sizeof *regions);
  memcpy(file + sizeof h + nr * sizeof *regions, keys, 6ull * kept);
  memcpy(file + sizeof h + nr * sizeof *regions + 6ull * kept, stream, h.stream_len);
  const char *error;
  if (x1_table_load(file, total, &error)) { fprintf(stderr, "x1islands: the table it made does not load: %s\n", error); return 1; }
  FILE *f = fopen(out, "wb");
  if (!f || fwrite(file, 1, total, f) != total || fclose(f)) { fprintf(stderr, "x1islands: cannot write %s\n", out); return 1; }
  printf("wrote %s: %zu bytes\n", out, total);
  return 0;
}
