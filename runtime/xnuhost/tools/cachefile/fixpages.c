// SPDX-License-Identifier: MIT
// fixpages IMAGE MAP|- x1|depac|x1+depac|plain : which pages of code the engine's text fixup changes, asked of the fixup itself (src/insn.c, xh_text_fixup,
// with the code map the run will have), so that a table made from the answer follows the fixup whatever it comes to rewrite.
// mkcachetab.py runs it. Standard input: lines "OFFSET LENGTH" (hex, multiples of 4096) of the image. Standard output: first the line
// "id HEX" (xh_text_fixup_id, 0 for plain; the engine refuses a table whose id is not its own), then one byte for each 4 KiB page, in order:
// '.' stays as it is, 's' too but it holds `svc #0x80` (rewritten on a host with no seccomp), 'x' is changed. 'c' (x1 only): the fixup asked here
// leaves it, but it holds a CSSC word, which has no one-word form: an engine that puts branches in place of those must get the page too.
// A page is asked about alone and as part of its 16 KiB page (asoft-vm-16k: the code map is looked up by the content of the whole VM page), when the
// line starts on a 16 KiB page of its file (then "OFFSET LENGTH 16"): changed in one of the two is changed.
#include "xnuhost.h"
#include "depac_map.h"
#include "x1.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
xh_mem g_mem;                 // insn.c looks a page's place in RAM up in it (the CSSC islands); there is none here

static const uint8_t *map_whole(const char *path, size_t *size)
{
  struct stat st;
  const int fd = open(path, O_RDONLY);
  if (fd < 0 || fstat(fd, &st)) { fprintf(stderr, "fixpages: %s: %s\n", path, strerror(errno)); exit(1); }
  const uint8_t *p = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0);
  if (p == MAP_FAILED) { perror("fixpages: mmap"); exit(1); }
  close(fd);
  *size = (size_t)st.st_size;
  return p;
}

static void look(const uint8_t *from, uint32_t size, char *mark)
{
  static uint32_t page[4096];
  memcpy(page, from, size);
  if (!xh_text_fixup(page, size)) return;
  for (uint32_t at = 0; at < size; at += 4096)
    if (memcmp((uint8_t *)page + at, from + at, 4096)) mark[at / 4096] = 'x';
}

int main(int argc, char **argv)
{
  if (argc != 4) { fprintf(stderr, "fixpages IMAGE MAP|- x1|depac|x1+depac|plain\n"); return 2; }
  const bool x1 = strstr(argv[3], "x1"), depac = strstr(argv[3], "depac");
  if (!x1 && !depac && strcmp(argv[3], "plain")) return 2;
  size_t size, map_size;
  const char *error = NULL;
  printf("id %016llx\n", (unsigned long long)xh_text_fixup_id(depac, x1));       // before the map is loaded: the id is of the rewrite alone
  if (strcmp(argv[2], "-") && xh_codemap_load(map_whole(argv[2], &map_size), map_size, &error)) { fprintf(stderr, "fixpages: %s: %s\n", argv[2], error); return 1; }
  if (strcmp(argv[2], "-") && (xh_codemap_mode() & DEPAC_MAP_X1) && xh_codemap_mode() != ((x1 ? DEPAC_MAP_X1 : 0) | (depac ? 0 : DEPAC_MAP_NO_DEPAC))) { fprintf(stderr, "fixpages: %s was made for another mode\n", argv[2]); return 1; }
  const uint8_t *image = map_whole(argv[1], &size);
  xh_text_fixup_x1 = x1;
  xh_text_fixup_depac = depac;
  char line[100];
  while (fgets(line, sizeof line, stdin)) {
    unsigned long long offset, length;
    unsigned whole = 0;
    if (sscanf(line, "%llx %llx %u", &offset, &length, &whole) < 2 || (offset | length) & 4095 || offset > size || length > size - offset) { fprintf(stderr, "fixpages: bad line %s", line); return 1; }
    char *mark = malloc(length / 4096 + 1);
    if (!mark) return 1;
    memset(mark, '.', length / 4096);
    for (uint64_t at = 0; at < length; at += 4096) {
      const uint32_t *w = (const uint32_t *)(image + offset + at);
      for (unsigned i = 0; i < 1024; i++) if (w[i] == 0xd4001001u) { mark[at / 4096] = 's'; break; }
      for (unsigned i = 0; x1 && i < 1024; i++) { const x1_class c = x1_classify(w[i]); if (c >= X1_ABS && c <= X1_UMIN) { mark[at / 4096] = 'c'; break; } }
      look(image + offset + at, 4096, mark + at / 4096);
      if (whole == 16 && !(at & 16383) && at + 16384 <= length) look(image + offset + at, 16384, mark + at / 4096);
    }
    fwrite(mark, 1, length / 4096, stdout);
    free(mark);
  }
  return ferror(stdout) || fflush(stdout) ? 1 : 0;
}
