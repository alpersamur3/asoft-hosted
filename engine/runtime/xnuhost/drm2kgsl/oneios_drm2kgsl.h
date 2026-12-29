// SPDX-License-Identifier: MIT
// What drm2kgsl/patches add to Droid-VM's drm2kgsl_renderer.c for xnuhost (src/gpu3d_kgsl.c). The patches are applied
// to a copy of the file at build time (Makefile); external/virglrenderer stays at its pin.
#ifndef ONEIOS_DRM2KGSL_H
#define ONEIOS_DRM2KGSL_H
#include <stdint.h>

struct virgl_context;

// set_guest_blob_fd() for a blob whose pages come as `n` dma-bufs in the blob's order, `sizes[i]` bytes each (whole
// pages): parked for the get_blob() that follows, which imports each into KGSL and binds them one after another at
// the BO's GPU address. Takes the fds, also when it fails. With n == 1 it is set_guest_blob_fd(). 0 or a negative errno.
int drm2kgsl_renderer_set_guest_blob_chunks(struct virgl_context *ctx, uint64_t blob_id, const int *fds, const uint64_t *sizes, unsigned n);
// attach_resource() for a resource made of `n` dma-bufs by another context or by the display: this context imports
// each and knows them as `res_id` (bound when the guest sends GEM_SET_IOVA). The fds stay the caller's. Nothing
// happens when the context already has the resource. 0 or a negative errno.
int drm2kgsl_renderer_attach_chunks(struct virgl_context *ctx, uint32_t res_id, const int *fds, const uint64_t *sizes, unsigned n);
// patch 0007, guest pages by address: set_guest_blob_chunks() for a blob whose pages come as `n` runs of the caller's own mapping of
// guest RAM (no /dev/udmabuf): `addrs[i]` is where run i is in that mapping, `offsets[i]` where it is in the RAM memfd (the arena's fd,
// CROSVM_DRM2KGSL_ARENA_FD; a CPU view of the BO maps that), `sizes[i]` its bytes (whole pages). Each run becomes one KGSL object
// (KGSL_USER_MEM_TYPE_ADDR) at get_blob(). Always chunked, also for n == 1. 0 or a negative errno.
int drm2kgsl_renderer_set_guest_blob_runs(struct virgl_context *ctx, uint64_t blob_id, const uint64_t *addrs, const uint64_t *offsets,
                                          const uint64_t *sizes, unsigned n);
// attach_chunks() for a resource made of `n` runs (as above): this context imports each by address. Nothing happens when it has the resource.
int drm2kgsl_renderer_attach_runs(struct virgl_context *ctx, uint32_t res_id, const uint64_t *addrs, const uint64_t *offsets,
                                  const uint64_t *sizes, unsigned n);
// Whether KGSL takes pages by address from this process: one import of `size` bytes at `addr` on `kgsl_fd`, freed again. 0 or a negative errno.
int drm2kgsl_renderer_probe_pages_by_address(int kgsl_fd, void *addr, uint64_t size);
// patch 0005: how often the render server's clock hold started, and the keep-alive submissions it made, since the start.
void drm2kgsl_renderer_hold_stats(uint64_t *holds, uint64_t *keepalives);
// patch 0007: totals since the start of the BOs of address runs imported as ONE stitched KGSL object (`blobs`, the `runs` in them),
// the stitches that failed and fell back to one object per run, and the nanoseconds spent building the views (the mmaps),
// in the stitched imports, and in the munmaps of the views.
void drm2kgsl_renderer_stitch_stats(uint64_t *blobs, uint64_t *runs, uint64_t *failures, uint64_t *view_ns, uint64_t *import_ns,
                                    uint64_t *unmap_ns);
// patch 0010, the objects of freed stitched blobs kept for the next blob of the same pages (env DRM2KGSL_BLOB_CACHE_RUNS = the budget of runs the kept objects
// may stand for, unset or 0 = off; DRM2KGSL_BLOB_CACHE_MB = the bytes of pages they may pin, default 256, 0 = no limit). Totals since the start, 16 numbers:
// [0] stitched creates, [1] those whose pages equal a recently freed blob's (the last 512 are remembered, cache on or off), [2] their runs, [3] ns their
// views took, [4] ns their imports took, [5] kept objects handed back, [6] the runs they saved, [7] creates the cache had no object for, [8] hits at another
// GPU address (rebound there), [9] objects freed for the budget, [10] dropped because their pages were punched, [11] frees not kept (a punch touched the pages
// while the blob lived, or it is larger than the budget), [12] objects kept; then, as of now: [13] objects held, [14] runs held, [15] bytes held.
void drm2kgsl_renderer_blobcache_stats(uint64_t out[16]);
// patch 0008, blobs bound from kept chunk objects (env DRM2KGSL_CHUNK_KB = the chunk size in KiB, a power of two 4..4096; unset or 0 = off, and then
// nothing changes; DRM2KGSL_CHUNK_KEEP_MB = how many MiB of chunk objects with no bind a context keeps, default 1024). Totals since the start, 11 numbers:
// [0] BOs made that way, [1] BOs that fell back to the ordinary way while it was on, [2] pieces bound, [3] pieces whose chunk object had to be imported,
// [4] ns spent in those imports, [5] chunk objects alive now, [6] bytes of the ones kept with no bind now, [7] objects freed at once because their pages
// were punched, [8] retired by a punch while a BO had pieces bound, [9] evicted by the keep cap, [10] BO frees whose unbind failed (their objects stay).
void drm2kgsl_renderer_chunk_stats(uint64_t out[11]);
// patch 0008: the guest gave back [fd_off, fd_off + size) of the RAM memfd (the caller has just punched a hole in it, and the guest cannot use those pages again
// before this returns): every chunk object over those pages, in every context, is dropped (freed now, or when its last piece is unbound). Any thread; one flag
// test when no context has chunk objects.
void drm2kgsl_renderer_ram_discarded(uint64_t fd_off, uint64_t size);
#endif
