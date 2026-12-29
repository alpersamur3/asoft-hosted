// SPDX-License-Identifier: MIT
// view-bench's round against a small stand-in memfd: three variants, a parsable line, no failed mmap.
#define _GNU_SOURCE
#include "../src/viewbench.h"
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

int main(void)
{
  uint64_t size = 128ull << 20;
  int ram = memfd_create("test-ram", 0), priv = xh_viewbench_memfd();
  if (ram < 0 || priv < 0 || ftruncate(ram, (off_t)size)) { puts("FAIL: no memfd"); return 1; }
  char line[400];
  for (unsigned round = 0; round < 3; round++) {
    int failed = xh_viewbench_round(ram, size, priv, round, line, sizeof line);
    puts(line);
    unsigned long long v[13];
    int n = sscanf(line, "viewbench: 4096 x 16 KiB: ram map %llu/%llu us unmap %llu/%llu us; file map %llu/%llu us unmap %llu/%llu us; anon map %llu/%llu us unmap %llu/%llu us; failed %llu",
                   &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8], &v[9], &v[10], &v[11], &v[12]);
    if (failed != 0 || n != 13 || v[12] != 0) { puts("FAIL: line or failures"); return 1; }
    if (!v[0] || !v[4] || !v[8]) { puts("FAIL: a variant reports no map time"); return 1; }
  }
  puts("test_viewbench: ok");
  return 0;
}
