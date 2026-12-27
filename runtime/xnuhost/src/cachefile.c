// SPDX-License-Identifier: MIT
// asoft-cache-file: see cachefile.h. Portable C up to the last part (the host tests build it).
#define _GNU_SOURCE
#include "cachefile.h"
#include "xnuhost.h"
#include "imageset.h"
#include "../stub/stub_abi.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define PAGE 4096ull

// ---- the table file -----------------------------------------------------------------------------
static bool hex_text(const char *text, uint8_t *out, size_t n)
{
  if (strlen(text) != 2 * n) return false;
  for (size_t i = 0; i < n; i++) {
    unsigned v;
    char two[3] = { text[2 * i], text[2 * i + 1], 0 }, extra;
    if (sscanf(two, "%2x%c", &v, &extra) != 1 || strspn(two, "0123456789abcdef") != 2) return false;
    out[i] = (uint8_t)v;
  }
  return true;
}

void xh_cachetab_free(xh_cachetab *tab)
{
  free(tab->seg);
  memset(tab, 0, sizeof *tab);
}

int xh_cachetab_parse(const char *text, size_t size, xh_cachetab *tab, const char **why)
{
  memset(tab, 0, sizeof *tab);
  tab->room = XH_CACHETAB_SEGS;
  if (!(tab->seg = malloc(tab->room * sizeof *tab->seg))) { *why = "out of memory"; return -1; }
  bool head = false, end = false, uuid = false, hashes = false, region = false;
  for (size_t at = 0; at < size;) {
    const char *nl = memchr(text + at, '\n', size - at);
    char line[200], word[120], hex[80], kind;
    const size_t length = nl ? (size_t)(nl - (text + at)) : size - at;
    if (!nl || length >= sizeof line || memchr(text + at, 0, length)) { *why = "the table has a broken line"; goto bad; }
    memcpy(line, text + at, length);
    line[length] = 0;
    unsigned a, b, c, d;
    unsigned long long x, y, z;
    int used = -1;
    if (end) { *why = "the table goes on after its end"; goto bad; }
    if (!head) {
      if (strcmp(line, "asoft-cache-file 1")) { *why = "not a table of format 1"; goto bad; }
      head = true;
    } else if (sscanf(line, "seg %x %x %x %u %c%n", &a, &b, &c, &d, &kind, &used) == 5 && used == (int)length) {
      const xh_cachetab_seg *last = tab->nsegs ? &tab->seg[tab->nsegs - 1] : NULL;
      if (tab->nsegs == tab->room || !b || (d != XH_PROT_READ && d != (XH_PROT_READ | XH_PROT_EXEC)) || (kind != '-' && kind != 's') ||
          (last && a < last->page + last->pages) || !region || a > tab->region_size / PAGE || b > tab->region_size / PAGE - a ||
          c > tab->image_bytes / PAGE || b > tab->image_bytes / PAGE - c) { *why = "the table has a segment that cannot be"; goto bad; }
      tab->seg[tab->nsegs++] = (xh_cachetab_seg){ .page = a, .pages = b, .file_page = c, .prot = (uint8_t)d, .svc = kind == 's' };
    } else if (sscanf(line, "map %u %llx %llx %llx %u%n", &a, &x, &y, &z, &d, &used) == 5 && used == (int)length) {
      if (tab->nmaps == XH_CACHETAB_MAPS || a >= tab->nfiles || x < XS_CACHE_REGION || ((x | y | z) & (PAGE - 1))) { *why = "the table has a mapping that cannot be"; goto bad; }
      tab->map[tab->nmaps++] = (xh_cachetab_map){ .file = (uint8_t)a, .prot = (uint8_t)d, .va = x, .offset = y, .size = z };
    } else if (sscanf(line, "file %u %63s%n", &a, word, &used) == 2 && used == (int)length) {
      if (a != tab->nfiles || a == XH_CACHETAB_FILES) { *why = "the table's files are not in order"; goto bad; }
      memcpy(tab->file[tab->nfiles++], word, 64);
    } else if (sscanf(line, "region %llx %llx %llx%n", &x, &y, &z, &used) == 3 && used == (int)length) {
      if (x != XS_CACHE_REGION || !y || (y | z) & (PAGE - 1) || y > XS_CACHE_SPAN || z > XS_CACHE_SPAN - y) { *why = "the table's region cannot be"; goto bad; }
      tab->region_size = y;
      tab->max_slide = z;
      region = true;
    } else if (sscanf(line, "image-hashes %79s%n", hex, &used) == 1 && used == (int)length) {
      if (!hex_text(hex, tab->hashes, 32)) { *why = "the table's image hash cannot be read"; goto bad; }
      hashes = true;
    } else if (sscanf(line, "cache-uuid %79s%n", hex, &used) == 1 && used == (int)length) {
      if (!hex_text(hex, tab->uuid, 16)) { *why = "the table's cache UUID cannot be read"; goto bad; }
      uuid = true;
    } else if (sscanf(line, "image-bytes %llu%n", &x, &used) == 1 && used == (int)length) tab->image_bytes = x;
    else if (sscanf(line, "fixup %llx%n", &x, &used) == 1 && used == (int)length && x) tab->fixup = x;
    else if (sscanf(line, "build %15s%n", word, &used) == 1 && used == (int)length) memcpy(tab->build, word, sizeof tab->build);
    else if (sscanf(line, "image %95s%n", word, &used) == 1 && used == (int)length) memcpy(tab->image, word, sizeof tab->image);
    else if (sscanf(line, "role %23s%n", word, &used) == 1 && used == (int)length) memcpy(tab->role, word, sizeof tab->role);
    else if (sscanf(line, "end %u %79s%n", &a, hex, &used) == 2 && used == (int)length) {
      uint8_t want[32], have[32];
      xh_sha256 sha;
      xh_sha256_init(&sha);
      xh_sha256_update(&sha, text, at);
      xh_sha256_final(&sha, have);
      if (a != tab->nsegs || !hex_text(hex, want, 32) || memcmp(want, have, 32)) { *why = "the table is damaged (its own hash differs)"; goto bad; }
      end = true;
    } else { *why = "the table has a line that is not understood"; goto bad; }
    at += length + 1;
  }
  if (!end || !region || !uuid || !hashes || !tab->image_bytes || !*tab->image || !*tab->role || !tab->nsegs) { *why = "the table is not complete"; goto bad; }
  if (!tab->nmaps || tab->map[0].va != XS_CACHE_REGION) { *why = "the table's first mapping is not at the region's start"; goto bad; }
  return 0;
bad:
  xh_cachetab_free(tab);
  return -1;
}

static int cut_page(xh_cachetab *tab, uint32_t page)      // 1 = it was in a segment
{
  for (unsigned i = 0; i < tab->nsegs; i++) {
    xh_cachetab_seg *s = &tab->seg[i];
    if (page < s->page || page - s->page >= s->pages) continue;
    const uint32_t before = page - s->page, after = s->pages - before - 1;
    xh_cachetab_seg rest = *s;
    rest.page += before + 1; rest.file_page += before + 1; rest.pages = after;
    if (before && after) {
      if (tab->nsegs == tab->room) return -1;
      memmove(s + 2, s + 1, (tab->nsegs - i - 1) * sizeof *s);
      tab->nsegs++;
      s->pages = before;
      s[1] = rest;
    } else if (before) s->pages = before;
    else if (after) *s = rest;
    else { memmove(s, s + 1, (tab->nsegs - i - 1) * sizeof *s); tab->nsegs--; }
    return 1;
  }
  return 0;
}

int xh_cachetab_cut(xh_cachetab *tab, const char *fixups, size_t length, const char **why)
{
  int cut = 0;
  for (size_t at = 0; at < length;) {
    const char *e = fixups + at;
    const size_t n = strnlen(e, length - at);
    at += n + 1;
    const char *comma = memchr(e, ',', n);
    if (!n) continue;
    unsigned file = 0;
    if (comma) while (file < tab->nfiles && (strlen(tab->file[file]) != (size_t)(comma - e) || memcmp(tab->file[file], e, (size_t)(comma - e)))) file++;
    if (!comma || file == tab->nfiles) continue;      // a program or library outside the cache
    char *stop;
    errno = 0;
    const unsigned long long offset = strtoull(comma + 1, &stop, 16);
    const char *orig = stop + 1, *second = *stop == ',' ? memchr(orig, ',', (size_t)(e + n - orig)) : NULL;
    if (errno || stop == comma + 1 || !second || second == orig) { *why = "a text fixup of the cache cannot be read"; return -1; }
    const uint64_t bytes = (uint64_t)(second - orig + 1) / 2;
    for (unsigned m = 0; m < tab->nmaps; m++) {
      const xh_cachetab_map *map = &tab->map[m];
      if (map->file != file || offset + bytes <= map->offset || offset >= map->offset + map->size) continue;
      const uint64_t lo = offset > map->offset ? offset - map->offset : 0, hi = offset + bytes - map->offset;
      for (uint64_t va = (map->va + lo) & ~(PAGE - 1); va < map->va + hi && va < map->va + map->size; va += PAGE) {
        const int r = cut_page(tab, (uint32_t)((va - XS_CACHE_REGION) / PAGE));
        if (r < 0) { *why = "too many segments"; return -1; }
        cut += r;
      }
    }
  }
  return cut;
}

int xh_cachetab_pieces(const xh_cachetab *tab, int level, bool svc_rewritten, uint32_t chunk, struct xs_cache_table *table, const char **why)
{
  uint32_t n = 0;
  if (chunk < PAGE || chunk % PAGE) { *why = "the image's chunks are not whole pages"; return -1; }
  const uint32_t per = (uint32_t)(chunk / PAGE);
  for (unsigned i = 0; i < tab->nsegs; i++) {
    const xh_cachetab_seg *s = &tab->seg[i];
    if ((s->prot & XH_PROT_EXEC) && (level < 2 || (s->svc && svc_rewritten))) continue;
    for (uint32_t done = 0; done < s->pages;) {
      const uint32_t file = s->file_page + done, left = per - file % per, take = s->pages - done < left ? s->pages - done : left;
      if (n == XS_CACHE_PIECES) { *why = "more pieces than the tasks' table holds"; return -1; }
      table->piece[n++] = (struct xs_cache_piece){ .page = s->page + done, .pages = take, .file_page = file, .prot = s->prot, .state = XS_PIECE_UNCHECKED };
      done += take;
    }
  }
  if (!n) { *why = "nothing of the table is of use here"; return -1; }
  table->region_size = tab->region_size;
  table->count = n;
  return 0;
}

static const struct xs_cache_table *ordering;
static int by_file(const void *a, const void *b)
{
  const uint32_t x = ordering->piece[*(const uint16_t *)a].file_page, y = ordering->piece[*(const uint16_t *)b].file_page;
  return (x > y) - (x < y);
}

void xh_cachetab_order(const struct xs_cache_table *table, uint16_t *order)
{
  for (uint32_t i = 0; i < table->count; i++) order[i] = (uint16_t)i;
  ordering = table;
  qsort(order, table->count, sizeof *order, by_file);
}

void xh_cachetab_checked(struct xs_cache_table *table, const uint16_t *order, uint64_t offset, uint64_t length)
{
  // Whole pieces only: a piece lies inside one chunk, so the chunk that covers it covers all of it.
  uint32_t lo = 0, hi = table->count;
  while (lo < hi) { const uint32_t mid = lo + (hi - lo) / 2; if (table->piece[order[mid]].file_page * PAGE < offset) lo = mid + 1; else hi = mid; }
  for (; lo < table->count; lo++) {
    struct xs_cache_piece *p = &table->piece[order[lo]];
    if ((p->file_page + (uint64_t)p->pages) * PAGE > offset + length) break;
    uint8_t unchecked = XS_PIECE_UNCHECKED;           // a bad piece stays bad
    __atomic_compare_exchange_n(&p->state, &unchecked, XS_PIECE_GOOD, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
  }
}

int xh_cachetab_region(const xh_cachetab *tab, const struct xh_cache_region *r, uint64_t *slide, const char **why)
{
  if (r->size < sizeof *r) { *why = "a kernel of another version"; return -1; }
  if (memcmp(r->uuid, tab->uuid, 16)) { *why = "another cache (its UUID)"; return -1; }
  if (r->first < XS_CACHE_REGION || r->first - XS_CACHE_REGION > tab->max_slide || (r->first & (PAGE - 1))) { *why = "a slide this cache cannot have"; return -1; }
  *slide = r->first - XS_CACHE_REGION;                // the first mapping of the cache is at the region's start before the slide
  if (*slide != r->slide) { *why = "the cache's address and the kernel's slide differ"; return -1; }
  return 0;
}

// ---- this run -----------------------------------------------------------------------------------
static struct {
  int level;                                 // 0 = off
  int fd, table_fd;
  bool attached;
  xh_cachetab tab;
  struct xs_cache_table *table;              // shared with every task, which map it read-only
  uint16_t *order;
  xh_verify *verify;
  char path[512];
} K = { .fd = -1, .table_fd = -1 };

static void off(const char *why)
{
  if (K.table) __atomic_store_n(&K.table->on, 0, __ATOMIC_RELEASE);
  if (K.level) LOGE("cache-file: off: %s; every page of the dyld shared cache comes from the guest's RAM, as with asoft-cache-file=0", why);
  K.level = 0;
}

int xh_cache_fd(void) { return K.level ? K.fd : -1; }
int xh_cache_table_fd(void) { return K.level ? K.table_fd : -1; }
int xh_cache_level(void) { return K.level; }

static char *read_text(const char *path, size_t *size)
{
  struct stat st;
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  char *text = NULL;
  if (fd < 0) return NULL;
  if (!fstat(fd, &st) && st.st_size > 0 && st.st_size <= 4 << 20 && (text = malloc((size_t)st.st_size))) {
    size_t have = 0;
    while (have < (size_t)st.st_size) {
      ssize_t n = read(fd, text + have, (size_t)st.st_size - have);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) break;
      have += (size_t)n;
    }
    *size = have;
  }
  close(fd);
  return text;
}

void xh_cache_prepare(int level, const char *table_path, const char *kernel_path, const char *const *disks, unsigned ndisks, bool depac, bool x1, uint32_t page_size)
{
  static char why[700];
  const char *error = NULL;
  char path[600];
  size_t size = 0;
  if (level <= 0) return;
  K.level = level > 2 ? 2 : level;
  if (page_size != PAGE) { off("the host's pages are not 4 KiB, and the image's blocks are not aligned for larger ones"); return; }
  if (table_path && *table_path) snprintf(path, sizeof path, "%s", table_path);
  else snprintf(path, sizeof path, "%s.cachetab", kernel_path);
  char *text = read_text(path, &size);
  if (!text) {
    const int first = errno;
    // The kernel path may be a link (the app gives one): the table lies beside the file it points to.
    char *real = !(table_path && *table_path) && first == ENOENT ? realpath(kernel_path, NULL) : NULL;
    if (real && strcmp(real, kernel_path)) {
      char beside[600];
      snprintf(beside, sizeof beside, "%s.cachetab", real);
      text = read_text(beside, &size);
      if (text) { snprintf(path, sizeof path, "%s", beside); LOGI("cache-file: the kernel is a link: table %s", path); }
      else snprintf(why, sizeof why, "no table: %.250s: %s; %.250s: %s", path, strerror(first), beside, strerror(errno));
    } else snprintf(why, sizeof why, "no table: %s: %s", path, strerror(first));
    free(real);
    if (!text) { off(why); return; }
  }
  const int bad = xh_cachetab_parse(text, size, &K.tab, &error);
  free(text);
  if (bad) { snprintf(why, sizeof why, "%s: %s", path, error); off(why); return; }
  for (unsigned i = 0; i < ndisks && !*K.path; i++) {
    const char *name = strrchr(disks[i], '/');
    if (!strcmp(name ? name + 1 : disks[i], K.tab.image)) snprintf(K.path, sizeof K.path, "%s", disks[i]);
  }
  if (!*K.path) { snprintf(why, sizeof why, "this image set has no %s", K.tab.image); off(why); return; }
  K.fd = open(K.path, O_RDONLY | O_CLOEXEC);
  if (K.fd < 0) { snprintf(why, sizeof why, "%s: %s", K.path, strerror(errno)); off(why); return; }
  if (depac && K.level > 1) {
    LOGI("cache-file: this phone's pointer authentication is made plain in memory (depac), so most pages of text differ from the image: text stays with the kernel, read-only data comes from the image");
    K.level = 1;
  }
  const uint64_t fixup = K.level > 1 ? xh_text_fixup_id(depac, x1) : 0;
  if (K.level > 1 && fixup != K.tab.fixup) {
    LOGE("cache-file: %s was made for text fixup %llx, this run's is %llx%s: its text could differ from the guest's: text stays with the kernel, read-only data comes from the image",
         path, (unsigned long long)K.tab.fixup, (unsigned long long)fixup, x1 ? " (x1)" : "");
    K.level = 1;
  }
  if (K.level > 1) {
    void *probe = mmap(NULL, PAGE, PROT_READ | PROT_EXEC, MAP_PRIVATE, K.fd, 0);
    if (probe == MAP_FAILED) {
      LOGE("cache-file: this phone does not let the app run code from its image file (%s): text stays with the kernel, read-only data comes from the image", strerror(errno));
      K.level = 1;
    } else munmap(probe, PAGE);
  }
  K.table_fd = (int)syscall(SYS_memfd_create, "xnuhost-cachetab", 1u /* MFD_CLOEXEC */);
  if (K.table_fd < 0 || ftruncate(K.table_fd, (off_t)XS_CACHE_BYTES)) { snprintf(why, sizeof why, "the shared table: %s", strerror(errno)); off(why); return; }
  K.table = mmap(NULL, XS_CACHE_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, K.table_fd, 0);
  if (K.table == MAP_FAILED) { K.table = NULL; snprintf(why, sizeof why, "the shared table: %s", strerror(errno)); off(why); }
}

void xh_cache_disk(const char *path, const char *role, int fd, uint64_t bytes, struct xh_verify *verify, const uint8_t hashes[32])
{
  struct stat mine, its;
  if (!K.level || strcmp(path, K.path)) return;
  if (strcmp(role, K.tab.role) || bytes != K.tab.image_bytes || memcmp(hashes, K.tab.hashes, 32)) { off("the image is not the one the table was made from (its hash list differs)"); return; }
  if (fstat(K.fd, &mine) || fstat(fd, &its) || mine.st_dev != its.st_dev || mine.st_ino != its.st_ino) { off("the image file was replaced while it was opened"); return; }
  K.verify = verify;
  K.attached = true;
}

static void passed(void *ctx, uint64_t offset, uint64_t length)
{
  (void)ctx;
  xh_cachetab_checked(K.table, K.order, offset, length);
}

int xh_cache_start(const char *fixups, size_t length, bool svc_rewritten)
{
  const char *why = NULL;
  if (!K.level) return 0;
  if (!K.attached) { off("the image has no chunk hash list in a manifest, so nothing says it is the one the table was made from"); return 0; }
  const int cut = xh_cachetab_cut(&K.tab, fixups, length, &why);
  if (cut < 0) { off(why); return 0; }
  if (xh_cachetab_pieces(&K.tab, K.level, svc_rewritten, xh_verify_chunk(K.verify), K.table, &why)) { off(why); return 0; }
  if (!(K.order = malloc(K.table->count * sizeof *K.order))) { off("out of memory"); return 0; }
  xh_cachetab_order(K.table, K.order);
  xh_verify_watch(K.verify, passed, NULL);
  uint64_t text = 0, data = 0;
  for (uint32_t i = 0; i < K.table->count; i++) *(K.table->piece[i].prot & XH_PROT_EXEC ? &text : &data) += K.table->piece[i].pages;
  __atomic_store_n(&K.table->on, 1, __ATOMIC_RELEASE);
  LOGI("cache-file: on (asoft-cache-file=%d): %s: read-only data %llu MiB%s%llu MiB of the dyld shared cache (%s) in %u pieces, each used once its chunk of the image is checked; "
       "%d page(s) left out for this run's text fixups%s", K.level, K.path, (unsigned long long)(data >> 8), K.level > 1 ? ", text " : ", no text: ",
       (unsigned long long)(text >> 8), K.tab.build, K.table->count, cut, svc_rewritten && K.level > 1 ? "; no seccomp here: pages with svc #0x80 left out too" : "");
  return K.level;
}

int xh_cache_region(const struct xh_cache_region *r, uint64_t *slide, uint32_t *level)
{
  static uint64_t told[4];
  static unsigned regions, others;
  const char *why = "off";
  if (!K.level || !r) return -ENOTSUP;
  if (xh_cachetab_region(&K.tab, r, slide, &why)) {
    if (__atomic_fetch_add(&others, 1, __ATOMIC_RELAXED) < 4)
      LOGI("cache-file: a task's shared region at 0x%llx is not served from the image: %s", (unsigned long long)r->first, why);
    return -EINVAL;
  }
  *level = r->level < (uint32_t)K.level ? r->level : (uint32_t)K.level;
  // One line per region (a slide), the first four: a re-slid region is made after a crash that could have read the slide.
  for (unsigned i = 0; i < 4; i++) {
    const uint64_t have = __atomic_load_n(&told[i], __ATOMIC_RELAXED);
    if (have == *slide + 1) return 0;
    uint64_t none = 0;
    if (!have && __atomic_compare_exchange_n(&told[i], &none, *slide + 1, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
      LOGI("cache-file: shared region %u: slide 0x%llx, the kernel's level %u", __atomic_add_fetch(&regions, 1, __ATOMIC_RELAXED), (unsigned long long)*slide, r->level);
      return 0;
    }
  }
  return 0;
}

void xh_cache_bus_error(int pid, uint64_t slide, uint64_t far)
{
  static unsigned told;
  if (!K.table || far < XS_CACHE_REGION + slide) return;
  const int i = xs_cache_find(K.table, (uint32_t)((far - XS_CACHE_REGION - slide) / PAGE));
  if (i < 0 || __atomic_exchange_n(&K.table->piece[i].state, XS_PIECE_BAD, __ATOMIC_ACQ_REL) == XS_PIECE_BAD) return;
  struct stat st;
  const bool have = !fstat(K.fd, &st);
  if (__atomic_fetch_add(&told, 1, __ATOMIC_RELAXED) < 16)
    LOGE("cache-file: pid %d: the host could not read the image at 0x%llx (SIGBUS at 0x%llx): this piece goes back to the kernel for every task; %s is %lld bytes, %llu when it was checked",
         pid, (unsigned long long)K.table->piece[i].file_page * PAGE, (unsigned long long)far, K.path, have ? (long long)st.st_size : -1ll, (unsigned long long)K.tab.image_bytes);
}

void xh_cache_counts(unsigned *pieces, unsigned *good, unsigned *bad)
{
  *pieces = K.table ? K.table->count : 0;
  *good = *bad = 0;
  for (unsigned i = 0; i < *pieces; i++) {
    const uint8_t s = __atomic_load_n(&K.table->piece[i].state, __ATOMIC_RELAXED);
    *good += s == XS_PIECE_GOOD;
    *bad += s == XS_PIECE_BAD;
  }
}
