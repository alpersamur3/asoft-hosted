// SPDX-License-Identifier: MIT
// Test driver: reads 32-bit words from a file, prints "class rewrite-result new-word" for each (checked against
// LLVM's disassembler by check_llvm.py).
#include "depac.h"
#include <stdio.h>
int main(int argc, char **argv)
{
  FILE *f = fopen(argv[1], "rb");
  uint32_t w;
  while (fread(&w, 4, 1, f) == 1) {
    uint32_t out = 0;
    depac_result r = depac_rewrite(w, &out);
    printf("%d %d %08x\n", (int)depac_classify(w), (int)r, r == DEPAC_REWRITTEN ? out : w);
  }
  return 0;
}
