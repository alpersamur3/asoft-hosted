// SPDX-License-Identifier: MIT
// asoft-cache-file=0|1|2 (default 0): the clean pages of the dyld shared cache are mapped into the iOS tasks straight from the system
// image, so Linux fills them and no fault reaches the kernel. 1: the read-only data (.dyldreadonly); 2: text and stubs too.
//
// Who does what:
//   the table    <kernel>.cachetab (else beside the file a <kernel> link points to) or asoft-cache-file-table=FILE: which runs of the cache's pages are plain blocks of the image, unchanged
//                in memory too (mkcachetab.py makes it from an image set: offsets and hashes only). It names one image by the hash of its chunk
//                hash list and one cache by its UUID; with any other image or cache nothing is mapped.
//                With x1 the fixup changes most pages of text; mkcachetab.py asks the fixup itself (tools/cachefile/fixpages.c) and writes its
//                xh_text_fixup_id into the table. A table made for another fixup gives read-only data only.
//   this file    reads it, leaves out the pages this run changes (/chosen text-fixups), and writes the shared table the tasks read.
//   imageset.c   checks each 1 MiB chunk of the image before the guest gets a byte of it, as always; only then may a task map it.
//   the kernel   (asoft hosted 0190) tells the slide of each shared region and which parts of it a task still shares, and takes back what the
//                task makes its own (task.c, xh_task_cache, cache_give_back).
//   stub.c       maps, inside the task's fault handler.
// What is lost against the guest's own path: XNU's code signing never looks at a text page only a task touches (the hash of the image's
// chunk is checked instead, once a run), and Linux reads a page it dropped again without that check.
#ifndef XNUHOST_CACHEFILE_H
#define XNUHOST_CACHEFILE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "xnuhost/hostcall.h"

struct xs_cache_table;

#define XH_CACHETAB_FILES 128
#define XH_CACHETAB_MAPS  256
#define XH_CACHETAB_SEGS  16384u

typedef struct { uint32_t page, pages, file_page; uint8_t prot; bool svc; } xh_cachetab_seg;   // svc: holds `svc #0x80`
typedef struct { uint8_t file, prot; uint64_t va, offset, size; } xh_cachetab_map;
typedef struct {
  char     build[16], image[96], role[24];
  uint64_t image_bytes;
  uint8_t  hashes[32];                       // SHA-256 of the image's chunk hash list
  uint8_t  uuid[16];                         // of the cache
  uint64_t region_size, max_slide;
  uint64_t fixup;                            // xh_text_fixup_id of the text fixup its pages were tried with, 0 = the plain one
  unsigned nfiles, nmaps, nsegs, room;
  char     file[XH_CACHETAB_FILES][64];
  xh_cachetab_map map[XH_CACHETAB_MAPS];
  xh_cachetab_seg *seg;                      // malloc'ed, `room` entries
} xh_cachetab;

// The file's text. 0, or -1 with *why (nothing is kept).
int  xh_cachetab_parse(const char *text, size_t size, xh_cachetab *tab, const char **why);
void xh_cachetab_free(xh_cachetab *tab);
// Takes out the pages the kernel changes at page-in: `fixups` is /chosen text-fixups, NUL-separated FILE,OFFSET,ORIGINAL,REPLACEMENT.
// How many pages; -1 with *why for an entry of the cache's files that cannot be read.
int  xh_cachetab_cut(xh_cachetab *tab, const char *fixups, size_t length, const char **why);
// The pieces the tasks see: level 1 leaves the text out; svc_rewritten (a host with no seccomp) the text with `svc #0x80`. `chunk`: of the
// image's hash list. Writes table->piece and count, not `on`. 0, or -1 with *why.
int  xh_cachetab_pieces(const xh_cachetab *tab, int level, bool svc_rewritten, uint32_t chunk, struct xs_cache_table *table, const char **why);
// The pieces in [offset, offset + length) of the image are checked. `order`: the pieces by file_page (xh_cachetab_order).
void xh_cachetab_order(const struct xs_cache_table *table, uint16_t *order);
void xh_cachetab_checked(struct xs_cache_table *table, const uint16_t *order, uint64_t offset, uint64_t length);
// A region the kernel named: its slide, or -1 with *why when it is not this table's cache.
int  xh_cachetab_region(const xh_cachetab *tab, const struct xh_cache_region *r, uint64_t *slide, const char **why);

// ---- this run ----
struct xh_config;
// Before the task factory forks: reads the table, opens the image, makes the shared table. Logs one line when it stays off.
struct xh_verify;
void xh_cache_prepare(int level, const char *table_path, const char *kernel_path, const char *const *disks, unsigned ndisks, bool depac, bool x1, uint32_t page_size);
int  xh_cache_fd(void);                      // the image for the tasks, -1 = off
int  xh_cache_table_fd(void);
// A disk of the image set: when it is the table's image, the checks and the identity. `fd` is the disk's own descriptor.
void xh_cache_disk(const char *path, const char *role, int fd, uint64_t bytes, struct xh_verify *verify, const uint8_t hashes[32]);
// Before the kernel starts, the text fixups complete: on from here, or off with the reason. The level that is on (0 = off).
int  xh_cache_start(const char *fixups, size_t length, bool svc_rewritten);
int  xh_cache_level(void);
int  xh_cache_region(const struct xh_cache_region *r, uint64_t *slide, uint32_t *level);   // task_cache: 0, or a negative errno
void xh_cache_bus_error(int pid, uint64_t slide, uint64_t far);     // a task read a page of the image the host could not give
void xh_cache_counts(unsigned *pieces, unsigned *good, unsigned *bad);
#endif
