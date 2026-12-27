// SPDX-License-Identifier: MIT
// The table (src/x1_table.h) of the island tests' one page (x1_islands_fixture.h): mkx1table OUT
#include "x1_islands_fixture.h"
#include "x1_table.h"
#include "depac_map.h"
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv)
{
  if (argc != 2) return 2;
  uint32_t page[1024];
  fx_fill(page);
  uint8_t choices[1024] = { 0 }, stream[1100];
  unsigned words = 0, island_words = 0, n = 0;
  for (unsigned i = 0; i < 1024; i++) {
    if (!x1_is_cssc(page[i])) continue;
    const bool cnt = (page[i] & 0x7ffffc00u) == 0x5ac01c00u;
    const uint8_t c = i > FX_LOOP_END ? X1_ISLAND_NONE : cnt ? (uint8_t)X1_ISLAND_V(17) : X1_ISLAND_PLAIN;
    choices[words / 2] |= (uint8_t)(c << (words % 2 * 4));
    words++;
    island_words += x1_island_emit(page[i], c, 0, 0, NULL);
  }
  stream[n++] = FX_PAGE;
  if (words * 2 + 1 < 128) stream[n++] = (uint8_t)(words * 2 + 1);
  else return 3;
  stream[n++] = (uint8_t)(island_words & 0x7f) | 0x80; stream[n++] = (uint8_t)(island_words >> 7);
  memcpy(stream + n, choices, (words + 1) / 2);
  n += (words + 1) / 2;
  const x1_table_header h = { X1_TABLE_MAGIC, X1_TABLE_VERSION, 1, words, 1, n, FX_BASE, FX_MAX_SLIDE, { 0xf1 } };
  const x1_table_region r = { FX_GAP, FX_GAP_SIZE, FX_PAGE, FX_PAGE + 1, 0 };
  const uint64_t key = X1_TABLE_KEY(xh_codemap_hash(page, sizeof page));
  FILE *f = fopen(argv[1], "wb");
  if (!f) return 1;
  fwrite(&h, sizeof h, 1, f);
  fwrite(&r, sizeof r, 1, f);
  fwrite(&key, 6, 1, f);
  fwrite(stream, n, 1, f);
  return fclose(f) ? 1 : 0;
}
