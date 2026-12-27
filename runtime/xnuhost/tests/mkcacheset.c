// SPDX-License-Identifier: MIT
// mkcacheset [--other | --fixup ID] DIR: a small image set for the asoft-cache-file tests (tests/testkernel_cache.h, make check-cachefile): systemos.img with made-up
// pages, its chunk hash list, manifest.json and the table of clean segments. Nothing of Apple's is involved.
//
// The "cache" (one file, testcache) is at page SHIFT of the image, so image and cache pages are aligned differently, as in a real one:
//   text       region pages 0..2047       file pages 0..2047      page FIX holds a TPIDRRO_EL0 read (left out), page SVC an svc #0x80 (kind s)
//   read-only  region pages 4096..14335   file pages 2048..12287  (40 MiB)
// Page p of the file: 8 bytes 0xcac4e00000000000 | p; at 0x40 code: movz w0, #p; brk #1. The same constants are in testkernel_cache.h.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "imageset.h"
#define PAGE 4096u
#define SHIFT 5u
#define TEXT 2048u
#define DATA 10240u
#define FIX 100u
#define SVC 500u
#define CHUNK (1u << 20)

static void hex(const uint8_t d[32], char out[65]) { for (int i = 0; i < 32; i++) snprintf(out + 2 * i, 3, "%02x", d[i]); }
static void sha(const void *p, size_t n, char out[65])
{
  uint8_t d[32];
  xh_sha256 s;
  xh_sha256_init(&s);
  xh_sha256_update(&s, p, n);
  xh_sha256_final(&s, d);
  hex(d, out);
}
static void put(const char *dir, const char *name, const void *p, size_t n)
{
  char path[600];
  snprintf(path, sizeof path, "%s/%s", dir, name);
  FILE *f = fopen(path, "wb");
  if (!f || fwrite(p, 1, n, f) != n || fclose(f)) { perror(path); exit(1); }
}

int main(int argc, char **argv)
{
  // --other: an image of the same size with one byte changed, and the hash list and manifest that belong to it
  const int other = argc == 3 && !strcmp(argv[1], "--other");
  // --fixup ID: the table says it was made for the text fixup of that id (xh_text_fixup_id; tools/cachefile/fixpages prints it)
  const int fixup = argc == 4 && !strcmp(argv[1], "--fixup");
  if (argc != 2 + other + 2 * fixup) { fprintf(stderr, "usage: mkcacheset [--other | --fixup ID] DIR\n"); return 2; }
  const char *dir = argv[argc - 1];
  const size_t size = (size_t)(SHIFT + TEXT + DATA + 3) * PAGE;
  uint8_t *image = calloc(1, size);
  for (uint32_t p = 0; p < TEXT + DATA; p++) {
    uint8_t *at = image + (size_t)(SHIFT + p) * PAGE;
    const uint64_t magic = 0xcac4e00000000000ull | p;
    const uint32_t code[2] = { 0x52800000u | (p & 0xffff) << 5, 0xd4200020u }, tsd = 0xd53bd063u, svc = 0xd4001001u;
    memcpy(at, &magic, 8);
    memcpy(at + 0x40, code, 8);
    if (p == FIX) memcpy(at + 0x80, &tsd, 4);
    if (p == SVC) memcpy(at + 0x80, &svc, 4);
  }
  if (other) image[size - 1] = 1;
  const uint64_t chunks = (size + CHUNK - 1) / CHUNK;
  const size_t list_size = 32 + chunks * 32;
  uint8_t *list = calloc(1, list_size);
  const uint32_t chunk = CHUNK, one = 1;
  const uint64_t size64 = size;
  memcpy(list, "OIHL1", 5);
  memcpy(list + 8, &chunk, 4); memcpy(list + 12, &one, 4); memcpy(list + 16, &size64, 8); memcpy(list + 24, &chunks, 8);
  for (uint64_t c = 0; c < chunks; c++) {
    xh_sha256 s;
    xh_sha256_init(&s);
    xh_sha256_update(&s, image + c * CHUNK, size - c * CHUNK < CHUNK ? size - c * CHUNK : CHUNK);
    xh_sha256_final(&s, list + 32 + c * 32);
  }
  char image_sha[65], list_sha[65], text[4096], own[65];
  sha(image, size, image_sha);
  sha(list, list_size, list_sha);
  put(dir, "systemos.img", image, size);
  put(dir, "systemos.img.hashes", list, list_size);
  int n = snprintf(text, sizeof text,
    "{ \"format\": 1, \"name\": \"oneios-image\", \"build\": \"TEST1\", \"files\": [\n"
    "  {\"path\": \"systemos.img\", \"size\": %zu, \"sha256\": \"%s\", \"role\": \"systemos\", \"hashes\": \"systemos.img.hashes\"},\n"
    "  {\"path\": \"systemos.img.hashes\", \"size\": %zu, \"sha256\": \"%s\", \"role\": \"hashes\"}\n] }\n", size, image_sha, list_size, list_sha);
  put(dir, "manifest.json", text, (size_t)n);
  n = snprintf(text, sizeof text,
    "asoft-cache-file 1\nbuild TEST1\nimage systemos.img\nrole systemos\nimage-bytes %zu\nimage-hashes %s\ncache-uuid 000102030405060708090a0b0c0d0e0f\n"
    "region 0x180000000 0x%x 0x20000000\n%s%s%sfile 0 testcache\nmap 0 0x180000000 0x0 0x%x 5\nmap 0 0x181000000 0x%x 0x%x 1\n"
    "seg 0 %x %x 5 -\nseg %x %x %x 5 -\nseg %x 1 %x 5 s\nseg %x %x %x 5 -\nseg 1000 %x %x 1 -\n",
    size, list_sha, (4096 + DATA) * PAGE, fixup ? "fixup " : "", fixup ? argv[2] : "", fixup ? "\n" : "", TEXT * PAGE, TEXT * PAGE, DATA * PAGE,
    FIX, SHIFT, FIX + 1, SVC - FIX - 1, SHIFT + FIX + 1, SVC, SHIFT + SVC, SVC + 1, TEXT - SVC - 1, SHIFT + SVC + 1, DATA, SHIFT + TEXT);
  sha(text, (size_t)n, own);
  n += snprintf(text + n, sizeof text - (size_t)n, "end 5 %s\n", own);
  put(dir, "kernel.kc.cachetab", text, (size_t)n);
  free(image);
  free(list);
  return 0;
}
