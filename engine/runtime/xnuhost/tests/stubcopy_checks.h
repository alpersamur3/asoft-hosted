// SPDX-License-Identifier: MIT
// Tests of xs_copy_state (stub/stub_abi.h), the stub's register copy, shared by test_xnuhost.c (the portable path, on the build host)
// and test_stubcopy.c (the aarch64 ldp/stp path, built for arm64 and run under qemu-aarch64). The includer provides CHECK(cond).
// Ported from upstream 06ce786f's copy_state_boundaries_and_alignments and copy_state_guard_pages.
#ifndef XNUHOST_STUBCOPY_CHECKS_H
#define XNUHOST_STUBCOPY_CHECKS_H

#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "stub_abi.h"

static const unsigned long stubcopy_sizes[] = {
  0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29,
  30, 31, 32, 33, 47, 48, 49, 63, 64, 65, 95, 96, 97, 127, 128, 129, 239, 240, 241, 247, 248, 249, 255, 256, 257,
  479, 480, 481, 511, 512, 513, 519, 520, 521,
};
#define STUBCOPY_NSIZES (sizeof stubcopy_sizes / sizeof stubcopy_sizes[0])

static void stubcopy_pattern(uint8_t *p, unsigned long n)
{
  for (unsigned long i = 0; i < n; i++) p[i] = (uint8_t)(i * 29 + i / 7);
}

// Every source offset 0..15, destination offset 0..15 and size: the whole destination is the expected image (the copied bytes in place,
// 0xa5 elsewhere) and the source is unchanged. One CHECK per offset pair; the first failing size is printed.
static void test_stubcopy_boundaries(void)
{
  static _Alignas(16) uint8_t src[640], saved[640], dst[640], want[640];
  stubcopy_pattern(src, sizeof src);
  memcpy(saved, src, sizeof src);
  for (unsigned a = 0; a < 16; a++)
    for (unsigned b = 0; b < 16; b++) {
      long bad = -1;
      for (unsigned k = 0; k < STUBCOPY_NSIZES && bad < 0; k++) {
        const unsigned long n = stubcopy_sizes[k];
        memset(dst, 0xa5, sizeof dst);
        memset(want, 0xa5, sizeof want);
        memcpy(want + b, src + a, n);
        xs_copy_state(dst + b, src + a, n);
        if (memcmp(dst, want, sizeof dst) || memcmp(src, saved, sizeof src)) bad = (long)n;
      }
      if (bad >= 0) printf("stubcopy: first failure a=%u b=%u n=%ld\n", a, b, bad);
      CHECK(bad < 0);
    }
}

// A PROT_NONE page right after (then right before) the accessible page of each of two mappings: a copy of the n bytes that end exactly at
// the guard (start exactly after it) must not touch a byte outside them, or the process takes a fault. The byte just outside the
// destination range must keep its sentinel.
static void test_stubcopy_guard_pages(void)
{
  const unsigned long page = (unsigned long)sysconf(_SC_PAGESIZE);
  CHECK(page >= 1024);
  uint8_t src[640];
  stubcopy_pattern(src, sizeof src);
  uint8_t *a = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  uint8_t *b = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  CHECK(a != MAP_FAILED && b != MAP_FAILED);
  if (a == MAP_FAILED || b == MAP_FAILED) return;
  CHECK(mprotect(a + page, page, PROT_NONE) == 0 && mprotect(b + page, page, PROT_NONE) == 0);
  long bad_end = -1, bad_sentinel_end = -1;
  for (unsigned k = 0; k < STUBCOPY_NSIZES; k++) {
    const unsigned long n = stubcopy_sizes[k];
    memcpy(a + page - n, src, n);
    memset(b, 0xa5, page);
    xs_copy_state(b + page - n, a + page - n, n);
    if (bad_end < 0 && memcmp(b + page - n, src, n)) bad_end = (long)n;
    if (bad_sentinel_end < 0 && b[page - n - 1] != 0xa5) bad_sentinel_end = (long)n;
  }
  if (bad_end >= 0) printf("stubcopy: end guard: first failure n=%ld\n", bad_end);
  CHECK(bad_end < 0);
  CHECK(bad_sentinel_end < 0);
  CHECK(mprotect(a + page, page, PROT_READ | PROT_WRITE) == 0 && mprotect(b + page, page, PROT_READ | PROT_WRITE) == 0);
  CHECK(mprotect(a, page, PROT_NONE) == 0 && mprotect(b, page, PROT_NONE) == 0);
  long bad_start = -1, bad_sentinel_start = -1;
  for (unsigned k = 0; k < STUBCOPY_NSIZES; k++) {
    const unsigned long n = stubcopy_sizes[k];
    memcpy(a + page, src, n);
    memset(b + page, 0xa5, page);
    xs_copy_state(b + page, a + page, n);
    if (bad_start < 0 && memcmp(b + page, src, n)) bad_start = (long)n;
    if (bad_sentinel_start < 0 && b[page + n] != 0xa5) bad_sentinel_start = (long)n;
  }
  if (bad_start >= 0) printf("stubcopy: start guard: first failure n=%ld\n", bad_start);
  CHECK(bad_start < 0);
  CHECK(bad_sentinel_start < 0);
  CHECK(munmap(a, 2 * page) == 0 && munmap(b, 2 * page) == 0);
}

#endif
