// SPDX-License-Identifier: MIT
// virtio-gpu 3D: guest pages as dma-bufs. /dev/udmabuf makes one from ranges of a memfd; guest RAM is one memfd
// (mem.c), so a blob's guest segments become dma-bufs KGSL imports, with no copy and no pinning by address: one
// where the blob fits udmabuf's limits (size_limit_mb, list_limit), several in a row where it does not.
#include "gpu3d.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/udmabuf.h>

#define MAX_BYTES (64ull << 20)       // the kernel's defaults; a host that allows more is not given more
#define MAX_RUNS  1024u
static uint64_t limit_bytes;
static unsigned limit_runs;
// The /dev/udmabuf device descriptor, opened by the first blob and kept for the process (-1 = not opened yet): a blob
// used to open and close it, one more pair of syscalls for each of the many blobs an app makes at its launch. Read and
// written with atomics, no lock: two blobs that open it at once keep one descriptor and the other closes its own.
// O_CLOEXEC: xnuhost executes itself again on a guest restart, and the node must not leak into the new image.
static int udmabuf_fd = -1;

// ---- how guest pages reach KGSL (gpu3d.h) ----
static int pages_setting = -1;                   // set by xh_gpu3d_pages_mode(); -1 = not (the environment says)
static xh_gpu_pages pages_in_use = XH_GPU_PAGES_AUTO;

static bool pages_parse(const char *mode, xh_gpu_pages *out)
{
  if (!mode) return false;
  if (!strcmp(mode, "auto")) *out = XH_GPU_PAGES_AUTO;
  else if (!strcmp(mode, "udmabuf")) *out = XH_GPU_PAGES_UDMABUF;
  else if (!strcmp(mode, "addr")) *out = XH_GPU_PAGES_ADDR;
  else return false;
  return true;
}

bool xh_gpu3d_pages_mode(const char *mode)
{
  xh_gpu_pages m;
  if (!pages_parse(mode, &m)) return false;
  pages_setting = (int)m;
  return true;
}

xh_gpu_pages xh_gpu3d_pages_setting(void)
{
  xh_gpu_pages m;
  if (pages_setting >= 0) return (xh_gpu_pages)pages_setting;
  return pages_parse(getenv("XNUHOST_GPU_PAGES"), &m) ? m : XH_GPU_PAGES_AUTO;
}

xh_gpu_pages xh_gpu3d_pages_used(void) { return pages_in_use; }
void xh_gpu3d_pages_set_used(xh_gpu_pages mode) { pages_in_use = mode; }

const char *xh_gpu3d_pages_name(xh_gpu_pages mode)
{
  return mode == XH_GPU_PAGES_UDMABUF ? "udmabuf" : mode == XH_GPU_PAGES_ADDR ? "addr" : "auto";
}

static long parameter(const char *name)
{
  char path[96], text[32] = "";
  snprintf(path, sizeof path, "/sys/module/udmabuf/parameters/%s", name);
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return -1;
  ssize_t got = read(fd, text, sizeof text - 1);
  close(fd);
  return got > 0 ? strtol(text, NULL, 10) : -1;
}

void xh_gpu3d_udmabuf_set_limits(uint64_t bytes, unsigned runs)
{
  limit_bytes = bytes & ~0xfffull;
  limit_runs = runs;
}

void xh_gpu3d_udmabuf_limits(uint64_t *bytes, unsigned *runs)
{
  if (!limit_bytes || !limit_runs) {
    // Not readable (another SELinux domain) or absurd: the defaults.
    long mb = parameter("size_limit_mb"), list = parameter("list_limit");
    limit_bytes = mb > 0 && (uint64_t)mb < (MAX_BYTES >> 20) ? (uint64_t)mb << 20 : MAX_BYTES;
    limit_runs = list > 0 && (unsigned long)list < MAX_RUNS ? (unsigned)list : MAX_RUNS;
  }
  if (bytes) *bytes = limit_bytes;
  if (runs) *runs = limit_runs;
}

void xh_gpu3d_chunks_free(xh_gpu_chunk *chunks, unsigned n)
{
  for (unsigned i = 0; chunks && i < n; i++) if (chunks[i].fd >= 0) close(chunks[i].fd);
  free(chunks);
}

// Whole pages inside the RAM, at least one segment: what both ways of giving pages to KGSL need.
static bool entries_valid(uint64_t ram_phys, uint64_t ram_size, const xh_gpu_entry *entries, unsigned n)
{
  if (!n) return false;
  for (unsigned i = 0; i < n; i++) {
    uint64_t addr = entries[i].addr, length = entries[i].length;
    if (!length || ((addr | length) & 0xfff) || addr < ram_phys || addr - ram_phys > ram_size || length > ram_size - (addr - ram_phys)) return false;
  }
  return true;
}

// The device descriptor, opened on first use; -1 with errno set when the node cannot be opened (not remembered: the next
// blob tries again).
static int udmabuf_dev(void)
{
  int fd = __atomic_load_n(&udmabuf_fd, __ATOMIC_ACQUIRE);
  if (fd >= 0) return fd;
  fd = open("/dev/udmabuf", O_RDWR | O_CLOEXEC);
  if (fd < 0) return -1;
  int none = -1;
  if (__atomic_compare_exchange_n(&udmabuf_fd, &none, fd, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return fd;
  close(fd);                                     // another blob was first: use its descriptor
  return none;
}

int xh_gpu3d_udmabufs(int ram_fd, uint64_t ram_phys, uint64_t ram_size, const xh_gpu_entry *entries, unsigned n, xh_gpu_chunk **out)
{
  uint64_t max_bytes;
  unsigned max_runs;
  xh_gpu3d_udmabuf_limits(&max_bytes, &max_runs);
  *out = NULL;
  if (!entries_valid(ram_phys, ram_size, entries, n)) { errno = EINVAL; return -1; }
  // One run per input entry at most in any chunk (an entry cut by the byte limit adds one run to each chunk it spans, and
  // a joined entry adds none), so the list never holds more than n runs, nor more than max_runs (n is at least 1 here).
  const unsigned list_runs = n < max_runs ? n : max_runs;
  struct udmabuf_create_list *list = calloc(1, sizeof *list + list_runs * sizeof(struct udmabuf_create_item));
  xh_gpu_chunk *chunks = NULL;
  unsigned nchunks = 0, room = 0, count = 0;
  uint64_t bytes = 0;
  int dev, error = ENOMEM;
  if (!list) goto fail;
  if ((dev = udmabuf_dev()) < 0) { error = errno; goto fail; }
  for (unsigned i = 0; i <= n; i++) {
    uint64_t offset = i < n ? entries[i].addr - ram_phys : 0, left = i < n ? entries[i].length : 0;
    do {
      struct udmabuf_create_item *last = count ? &list->list[count - 1] : NULL;
      bool joins = last && left && last->offset + last->size == offset;
      // The chunk is done: the blob is, or it is full, or this piece would be one run too many.
      if (count && (i == n || bytes == max_bytes || (!joins && count == max_runs))) {
        if (nchunks == room) {
          xh_gpu_chunk *more = realloc(chunks, (room = room ? room * 2 : 4) * sizeof *chunks);
          if (!more) { error = ENOMEM; goto fail; }
          chunks = more;
        }
        list->flags = UDMABUF_FLAGS_CLOEXEC;
        list->count = count;
        int fd = ioctl(dev, UDMABUF_CREATE_LIST, list);
        if (fd < 0) { error = errno; goto fail; }
        chunks[nchunks++] = (xh_gpu_chunk){ .fd = fd, .size = bytes };
        bytes = 0; count = 0;
        continue;
      }
      if (!left) break;
      uint64_t take = left < max_bytes - bytes ? left : max_bytes - bytes;
      if (joins) last->size += take;
      else list->list[count++] = (struct udmabuf_create_item){ .memfd = (uint32_t)ram_fd, .offset = offset, .size = take };
      bytes += take; offset += take; left -= take;
    } while (left || i == n);
  }
  free(list);
  *out = chunks;
  return (int)nchunks;
fail:
  free(list);
  xh_gpu3d_chunks_free(chunks, nchunks);
  errno = error;
  return -1;
}

// The blob as runs of the process's own mapping of the RAM, for KGSL_USER_MEM_TYPE_ADDR: one object per run, so adjacent
// segments are joined (the same rule as the udmabuf list) and nothing else splits a run.
int xh_gpu3d_runs(void *ram_host, uint64_t ram_phys, uint64_t ram_size, const xh_gpu_entry *entries, unsigned n, xh_gpu_chunk **out)
{
  *out = NULL;
  if (!ram_host || !entries_valid(ram_phys, ram_size, entries, n)) { errno = EINVAL; return -1; }
  xh_gpu_chunk *runs = malloc(n * sizeof *runs);
  if (!runs) { errno = ENOMEM; return -1; }
  unsigned count = 0;
  for (unsigned i = 0; i < n; i++) {
    uint64_t offset = entries[i].addr - ram_phys, length = entries[i].length;
    if (count && runs[count - 1].offset + runs[count - 1].size == offset) { runs[count - 1].size += length; continue; }
    runs[count++] = (xh_gpu_chunk){ .fd = -1, .size = length, .host = (uint64_t)(uintptr_t)ram_host + offset, .offset = offset };
  }
  *out = runs;
  return (int)count;
}

int xh_gpu3d_udmabuf(int ram_fd, uint64_t ram_phys, uint64_t ram_size, const xh_gpu_entry *entries, unsigned n)
{
  xh_gpu_chunk *chunks;
  int count = xh_gpu3d_udmabufs(ram_fd, ram_phys, ram_size, entries, n, &chunks);
  if (count < 0) return -1;
  int fd = count == 1 ? chunks[0].fd : -1;
  if (count == 1) chunks[0].fd = -1;
  xh_gpu3d_chunks_free(chunks, (unsigned)count);
  if (fd < 0) errno = E2BIG;
  return fd;
}

#ifndef XH_DRM2KGSL
xh_gpu3d *xh_gpu3d_kgsl_open(int ram_fd, uint64_t ram_phys, uint64_t ram_size, void *pool_host, uint64_t pool_pa,
                             uint64_t pool_size, xh_gpu3d_log log, const char **why)
{
  (void)ram_fd; (void)ram_phys; (void)ram_size; (void)pool_host; (void)pool_pa; (void)pool_size; (void)log;
  *why = "this build has no drm2kgsl (external/virglrenderer was absent: scripts/setup/get-references.sh virglrenderer)";
  return NULL;
}
void xh_gpu3d_stitch_stats(uint64_t out[6]) { for (unsigned i = 0; i < 6; i++) out[i] = 0; }
void xh_gpu3d_chunk_stats(uint64_t out[11]) { for (unsigned i = 0; i < 11; i++) out[i] = 0; }
void xh_gpu3d_blobcache_stats(uint64_t out[16]) { for (unsigned i = 0; i < 16; i++) out[i] = 0; }
void xh_gpu3d_ram_discarded(uint64_t off, uint64_t size) { (void)off; (void)size; }
#endif
