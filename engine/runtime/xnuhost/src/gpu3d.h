// SPDX-License-Identifier: MIT
// virtio-gpu 3D: what virtio_gpu.c asks of the renderer behind it (VirtIO 1.2 5.7 with crosvm's DRM native context).
// The real renderer is gpu3d_kgsl.c: Droid-VM's drm2kgsl (virglrenderer's msm protocol served on /dev/kgsl-3d0),
// linked into xnuhost (static; no helper process). The unit tests put a fake one here and drive the device with
// generated command streams.
#ifndef XNUHOST_GPU3D_H
#define XNUHOST_GPU3D_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct xh_virtio xh_virtio;

// A guest memory segment of a HOST3D_GUEST blob: guest physical address and length (virtio_gpu_mem_entry).
typedef struct { uint64_t addr; uint32_t length, pad; } xh_gpu_entry;

enum { XH_GPU_CAPSET_DRM = 6 };
enum { XH_GPU_BLOB_GUEST = 1, XH_GPU_BLOB_HOST3D = 2, XH_GPU_BLOB_HOST3D_GUEST = 3 };
enum { XH_GPU_BLOB_FLAG_MAPPABLE = 1, XH_GPU_BLOB_FLAG_GUEST_HANDLE = 8 };
enum { XH_GPU_MAP_CACHE_CACHED = 1, XH_GPU_MAP_CACHE_UNCACHED = 2, XH_GPU_MAP_CACHE_WC = 3 };

// The device calls this when a context's ring passes `fence` (and every earlier fence of that ring). Any thread.
typedef void (*xh_gpu3d_retire)(xh_virtio *dev, uint32_t ctx, uint32_t ring, uint64_t fence);

typedef struct xh_gpu3d xh_gpu3d;
struct xh_gpu3d {
  void *opaque;
  // Capsets: count, then each one's id, highest version and size; the bytes of one.
  unsigned (*capset_count)(xh_gpu3d *b);
  bool     (*capset_info)(xh_gpu3d *b, unsigned index, uint32_t *id, uint32_t *version, uint32_t *size);
  size_t   (*capset)(xh_gpu3d *b, uint32_t id, uint32_t version, void *out, size_t max);
  // Contexts. Returns 0 or a negative errno.
  int      (*ctx_create)(xh_gpu3d *b, uint32_t ctx, uint32_t capset, const char *name, size_t name_length);
  void     (*ctx_destroy)(xh_gpu3d *b, uint32_t ctx);
  int      (*submit)(xh_gpu3d *b, uint32_t ctx, const void *commands, size_t size);
  // A fence on `ring` of `ctx`: retired later through `retire`, or at once (from inside this call).
  int      (*submit_fence)(xh_gpu3d *b, uint32_t ctx, uint32_t ring, uint64_t fence);
  // Blobs. HOST3D_GUEST blobs (a context's BOs) come with the guest's pages; HOST3D ones (a context's shmem) are the
  // renderer's; GUEST ones (ctx 0: the display's surfaces, made with the GUEST_HANDLE flag) are only made known, so
  // that a context can attach them. All calls but `retire` come from the device's one thread.
  int      (*create_blob)(xh_gpu3d *b, uint32_t ctx, uint32_t res, uint32_t blob_mem, uint32_t flags, uint64_t blob_id,
                          uint64_t size, const xh_gpu_entry *entries, unsigned nentries);
  // Where a host blob is in the pool the guest knows (/arm-io/virtio-gpu drm-host-pool), and how to cache it.
  int      (*map_blob)(xh_gpu3d *b, uint32_t res, uint64_t *pool_offset, uint32_t *map_info);
  int      (*attach)(xh_gpu3d *b, uint32_t ctx, uint32_t res, bool attach);
  void     (*unref)(xh_gpu3d *b, uint32_t res);
  // Set by the device before the first context.
  xh_gpu3d_retire retire;
  xh_virtio *dev;
};

// The virtio-gpu device with 3D (features VIRGL, RESOURCE_BLOB, CONTEXT_INIT, CREATE_GUEST_HANDLE; capsets from `b`).
// Its control queue is served by a thread of its own: a 3D command never runs in a vCPU's trap handler, and a
// command fenced on a context's ring is returned to the guest only when its fence retires (what crosvm does, and
// what UniXNU-droidvm's DroidVMVirtioGpu3D.cpp waits for). Guest blobs can be the scanout (SET_SCANOUT_BLOB); the 2D
// commands stay. With b == NULL it is xh_virtio_gpu_create's 2D device.
xh_virtio *xh_virtio_gpu_create_3d(uint64_t base, unsigned spi, unsigned width, unsigned height, xh_gpu3d *b);
// Test hook: waits until the 3D device's thread has nothing left to do.
void xh_virtio_gpu_idle(xh_virtio *dev);
// Test hook: whether the 3D device's fast lane (the render server's) has commands to serve (the slow lane waits).
unsigned xh_virtio_gpu_fast_waiting(xh_virtio *dev);

// How guest pages reach KGSL: "udmabuf" (a dma-buf of the RAM memfd's pages, /dev/udmabuf, which an ordinary Android app
// may not open), "addr" (KGSL_USER_MEM_TYPE_ADDR: the pages' address in this process's own mapping of the RAM memfd, one
// KGSL object per run of adjacent pages) or "auto" (udmabuf when it opens and takes a page of the RAM memfd, else addr).
// Chosen before xh_gpu3d_kgsl_open() by xh_gpu3d_pages_mode(); without a call the environment variable XNUHOST_GPU_PAGES
// says, and without that it is auto. Returns false (nothing changed) for any other word.
typedef enum { XH_GPU_PAGES_AUTO, XH_GPU_PAGES_UDMABUF, XH_GPU_PAGES_ADDR } xh_gpu_pages;
bool xh_gpu3d_pages_mode(const char *mode);
xh_gpu_pages xh_gpu3d_pages_setting(void);       // the setting (a call's, else the environment's, else auto)
// What the open renderer uses: XH_GPU_PAGES_UDMABUF or XH_GPU_PAGES_ADDR (auto before it is open and after it failed).
xh_gpu_pages xh_gpu3d_pages_used(void);
const char *xh_gpu3d_pages_name(xh_gpu_pages mode);
void xh_gpu3d_pages_set_used(xh_gpu_pages mode);   // for xh_gpu3d_kgsl_open

// gpu3d_kgsl.c: drm2kgsl on /dev/kgsl-3d0. Guest pages reach KGSL by one of the two ways above, from the RAM memfd
// (`ram_fd`, guest physical `ram_phys` at offset 0, `ram_size` bytes, mapped here with the pool: the host address of
// guest physical p is pool_host + (p - pool_pa)); host blobs (the contexts' shmem) are carved
// from the pool, a range of that memfd the kernel does not use: guest physical `pool_pa`, `pool_size` bytes,
// mapped at `pool_host` here. The memfd must carry F_SEAL_SHRINK (udmabuf refuses one without) and be mapped MAP_SHARED
// (KGSL imports by address pages of a shared file mapping, its descriptor open). NULL when there is
// no KGSL, no dma heap, no way left for guest pages (the mode's; auto tries both) or no drm2kgsl in this build; `why` says.
// One per process.
typedef void (*xh_gpu3d_log)(int level, const char *line);      // 0 error, 1 info, 2 debug
xh_gpu3d *xh_gpu3d_kgsl_open(int ram_fd, uint64_t ram_phys, uint64_t ram_size, void *pool_host, uint64_t pool_pa,
                             uint64_t pool_size, xh_gpu3d_log log, const char **why);
// gpu3d.c: guest physical segments of the RAM memfd as dma-bufs (/dev/udmabuf). The kernel caps one udmabuf at
// size_limit_mb MiB and list_limit runs of pages (64 and 1024 by default, and on the Galaxy S24 Ultra), so a blob
// becomes as many udmabufs ("chunks") as it needs, in the blob's order: a chunk ends where the next page would pass
// either limit. Adjacent segments are joined. The limits used are the kernel's (/sys/module/udmabuf/parameters) but
// never more than 64 MiB and 1024, so every host splits a blob the way the phone does.
// A chunk made by xh_gpu3d_runs() has fd -1 and says where its pages are: `host`, in this process's mapping of the RAM,
// and `offset`, in the RAM memfd.
typedef struct { int fd; uint64_t size; uint64_t host, offset; } xh_gpu_chunk;
// The chunks of a blob: their count (1 or more) and `*out` (malloc'ed; the caller closes the fds and frees it), or -1
// and errno (EINVAL: a segment outside the RAM or not whole pages, or the memfd without F_SEAL_SHRINK).
int xh_gpu3d_udmabufs(int ram_fd, uint64_t ram_phys, uint64_t ram_size, const xh_gpu_entry *entries, unsigned n, xh_gpu_chunk **out);
// The same blob as "runs" for the address way: adjacent segments joined, one run per chunk (fd -1), no limit of size or count.
// `ram_host` is where guest physical `ram_phys` is in this process. Same validation, same errno (EINVAL), same free.
int xh_gpu3d_runs(void *ram_host, uint64_t ram_phys, uint64_t ram_size, const xh_gpu_entry *entries, unsigned n, xh_gpu_chunk **out);
void xh_gpu3d_chunks_free(xh_gpu_chunk *chunks, unsigned n);
// One udmabuf of segments that fit one (E2BIG when they need more).
int xh_gpu3d_udmabuf(int ram_fd, uint64_t ram_phys, uint64_t ram_size, const xh_gpu_entry *entries, unsigned n);
// The limits in use: bytes and runs per udmabuf. Setting them is for the tests (0, 0 reads the kernel's again).
void xh_gpu3d_udmabuf_limits(uint64_t *bytes, unsigned *runs);
void xh_gpu3d_udmabuf_set_limits(uint64_t bytes, unsigned runs);
// drm2kgsl's stitch totals since the start (zeros in a build without it): out = BOs stitched, runs in them, stitches that fell back to one
// object per run, then ns building views, ns in stitched imports, ns unmapping views.
void xh_gpu3d_stitch_stats(uint64_t out[6]);
// drm2kgsl, DRM2KGSL_CHUNK_KB (blobs bound from kept chunk objects): its totals since the start as 11 numbers (zeros in a build without it): BOs made that way,
// BOs that fell back while it was on, pieces bound, pieces whose chunk object had to be imported, ns in those imports, chunk objects alive now,
// bytes of the ones kept with no bind now, objects freed at once by a punch, retired by a punch while bound, evicted by the keep cap, failed unbinds.
void xh_gpu3d_chunk_stats(uint64_t out[11]);
// drm2kgsl's blob cache (patch 0010; DRM2KGSL_BLOB_CACHE_RUNS, gpu-blob-cache=): totals since the start as 16 numbers (zeros in a build without it):
// stitched creates, those whose pages equal a recently freed blob's, their runs, ns their views took, ns their imports took, kept objects handed back,
// the runs they saved, creates the cache had no object for, hits at another GPU address, objects freed for the budget, dropped because their pages were
// punched, frees not kept, objects kept; then, as of now (not totals), objects held, runs held, bytes held. The first five count with the cache off too.
void xh_gpu3d_blobcache_stats(uint64_t out[16]);
// The guest gave back RAM [off, off + size) of the RAM memfd (off = physical - the memfd's first physical address): call this right AFTER punching it and before
// the guest can use those pages again, so no kept GPU object pins the old pages (before the punch is too early: an object imported in between would pin them
// unseen). One flag test when the chunk way is off or no GPU context uses it; a no-op in a build without drm2kgsl.
void xh_gpu3d_ram_discarded(uint64_t off, uint64_t size);
// The frame line's hooks (frame_path.c, frame-line=1), called by gpu3d_kgsl.c for the render server's context: a fenced submission
// (CLOCK_MONOTONIC us) and a retired fence (took_us after its submission). Off: one branch each.
void xh_frame_submit(uint64_t now_us);
void xh_frame_retired(uint64_t now_us, uint64_t took_us);

#endif
