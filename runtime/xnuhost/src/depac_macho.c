// SPDX-License-Identifier: MIT
// xh_depac_macho: rewrites the code of an arm64e kernel (MH_EXECUTE or a kernel collection / fileset, as read from
// the file: segment file offsets are absolute in a collection) into plain arm64 with depac.c, in memory, before the kernel
// is placed. Only the sections of executable segments that hold code are touched (S_ATTR_PURE_INSTRUCTIONS /
// SOME_INSTRUCTIONS, plus __text: the kernel's __KLD,__text has no flags). Returns the number of instructions changed;
// *traps (may be NULL) the number depac_rewrite could not change (SIGILL emulation then, sysreg.c).
// xh_image_rewrite is the same with the classes chosen: depac, and x1 (x1.h; its CSSC words count as traps).
#include "depac.h"
#include "x1.h"
#include <stddef.h>
#include <stdbool.h>
#include <string.h>

uint32_t xh_image_rewrite(uint8_t *image, size_t size, bool depac, bool x1, uint64_t *traps);   // xnuhost.h

#define MH_MAGIC_64 0xfeedfacfu
#define LC_SEGMENT_64 0x19
#define LC_FILESET_ENTRY 0x80000035u

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

// An image with corecrypto's integrity seal (depac_seal.c): its __TEXT,__text is hashed at start and compared with
// __TEXT,__fips_hmacs. Rewritten with the seal made again, if the seal was good before; an image whose seal was not good is left alone
// (its pointer-authentication instructions are emulated from SIGILL, sysreg.c).
static uint32_t rewrite_image(uint8_t *image, size_t size, uint64_t header, bool depac, bool x1, uint64_t *traps, uint32_t *sealed)
{
  uint32_t changed = 0;
  if (header + 32 > size || rd32(image + header) != MH_MAGIC_64) return 0;
  uint32_t ncmds = rd32(image + header + 16);
  uint64_t text_off = 0, text_size = 0, fips_off = 0, fips_size = 0;
  for (int pass = 0; pass < 2; pass++) {
    size_t lc = header + 32;
    for (uint32_t i = 0; i < ncmds && lc + 8 <= size; i++, lc += rd32(image + lc + 4)) {
      if (rd32(image + lc) != LC_SEGMENT_64 || !(rd32(image + lc + 60) & 4)) continue;     // initprot: executable
      uint32_t nsects = rd32(image + lc + 64);
      size_t sp = lc + 72;
      for (uint32_t k = 0; k < nsects && sp + 80 <= size; k++, sp += 80) {
        uint64_t sz = rd64(image + sp + 40), off = rd32(image + sp + 48);
        uint32_t flags = rd32(image + sp + 64);
        bool istext = !memcmp(image + sp, "__text", 7);
        if (pass == 0) {
          if (istext && !text_size && off + sz <= size) { text_off = off; text_size = sz; }
          continue;
        }
        bool code = (flags & (0x80000000u | 0x400u)) || istext;
        if (!code || (flags & 0xff) == 1 || !sz || off + sz > size || (off & 3)) continue;
        if (x1) changed += x1_rewrite_code((uint32_t *)(image + off), sz & ~3ull, depac, traps);
        if (depac) changed += depac_rewrite_code((uint32_t *)(image + off), sz & ~3ull, NULL, traps);
      }
    }
    if (pass == 0) {
      // the seal: a section __fips_hmacs of an executable segment's neighbour (__TEXT is r-x too)
      size_t lc2 = header + 32;
      for (uint32_t i = 0; i < ncmds && lc2 + 8 <= size; i++, lc2 += rd32(image + lc2 + 4)) {
        if (rd32(image + lc2) != LC_SEGMENT_64) continue;
        uint32_t nsects = rd32(image + lc2 + 64);
        size_t sp = lc2 + 72;
        for (uint32_t k = 0; k < nsects && sp + 80 <= size; k++, sp += 80)
          if (!memcmp(image + sp, "__fips_hmacs", 13)) { fips_off = rd32(image + sp + 48); fips_size = rd64(image + sp + 40); }
      }
      if (fips_size >= 32 && fips_off + 32 <= size && text_size) {
        uint8_t before[32];
        depac_fips_hmac(image + text_off, text_size, before);
        if (memcmp(before, image + fips_off, 32)) return 0;       // not sealed right to begin with: left alone
      } else {
        fips_size = 0;
      }
    }
  }
  if (fips_size >= 32) {
    depac_fips_hmac(image + text_off, text_size, image + fips_off);
    if (sealed) (*sealed)++;
  }
  return changed;
}

uint32_t xh_depac_macho(uint8_t *image, size_t size, uint64_t *traps) { return xh_image_rewrite(image, size, true, false, traps); }

uint32_t xh_image_rewrite(uint8_t *image, size_t size, bool depac, bool x1, uint64_t *traps)
{
  uint32_t sealed = 0;
  if (traps) *traps = 0;
  if (size < 32 || rd32(image) != MH_MAGIC_64) return 0;
  if (rd32(image + 12) != 0xc) return rewrite_image(image, size, 0, depac, x1, traps, &sealed);       // MH_FILESET: every member
  uint32_t changed = 0, ncmds = rd32(image + 16);
  size_t lc = 32;
  for (uint32_t i = 0; i < ncmds && lc + 8 <= size; i++, lc += rd32(image + lc + 4))
    if (rd32(image + lc) == LC_FILESET_ENTRY) changed += rewrite_image(image, size, rd64(image + lc + 16), depac, x1, traps, &sealed);
  return changed;
}
