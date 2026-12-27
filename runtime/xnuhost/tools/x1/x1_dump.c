// SPDX-License-Identifier: MIT
// Test driver: reads 32-bit words from a file, prints "class result-off word-off result-on word-on" (depac off, on) for each
// (checked against LLVM's disassembler by check_llvm.py).
#include "x1.h"
#include <stdio.h>
int main(int argc, char **argv)
{
  FILE *f = argc > 1 ? fopen(argv[1], "rb") : NULL;
  if (!f) return 2;
  uint32_t w;
  while (fread(&w, 4, 1, f) == 1) {
    uint32_t off = w, on = w;
    const x1_result a = x1_rewrite(w, false, &off), b = x1_rewrite(w, true, &on);
    printf("%d %d %08x %d %08x\n", (int)x1_classify(w), (int)a, off, (int)b, on);
  }
  fclose(f);
  return 0;
}
