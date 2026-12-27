// SPDX-License-Identifier: MIT
// The renderer (src/gpu3d_kgsl.c with the patched drm2kgsl) on the build host against a stand-in for KGSL: the memory
// half only (objects, their GPU addresses, VBO binds), which is where the Galaxy S24 Ultra's kernel differs from what
// drm2kgsl assumed. `ioctl` and `open` are wrapped at link time: requests of KGSL's ioctl type go to the stand-in, the
// rest (the real /dev/udmabuf of this host) to the kernel. The stand-in keeps what Samsung's graphics-kernel keeps:
//   - GPU addresses for a 64-bit process's objects come from 0x4000000000..0x8000000000 (KGSL_IOMMU_VA_BASE64/END64),
//     first fit; a VBO takes its whole size there, and every imported or allocated object takes its own size there too
//     (kgsl_mem_entry_attach_to_process -> kgsl_mmu_get_gpuaddr), ENOMEM when nothing is left;
//   - a VBO may be as large as the range (gpumem_max_va_size), not larger (EINVAL);
//   - BIND_RANGES takes children of the same process, whole pages, inside the child and inside the VBO.
// Each scenario runs in a process of its own (the renderer is one per process). The udmabuf scenarios are skipped without
// /dev/udmabuf; the by-address ones (guest pages imported with KGSL_USER_MEM_TYPE_ADDR, which the stand-in takes if the address
// is whole pages of the test's own RAM mapping) need nothing of the kind and run everywhere.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "gpu3d.h"
#include "bridges/port.h"
#include "kgsl_import.h"
#include <linux/udmabuf.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <linux/types.h>
#define __user
#include "drm2kgsl/msm_kgsl.h"

// ---- the stand-in -----------------------------------------------------------------------------------------------------
#define VA_BASE 0x4000000000ull
#define RAM_SIZE (128ull << 20)       // RAM_BYTES below
#define VA_END  0x8000000000ull
static uint8_t *ram;                                   // the test's RAM: the one mapping KGSL takes addresses of
typedef struct { uint32_t id; uint64_t base, size; bool vbo; uint64_t addr; } object;     // addr: where an address import came from
static object objects[4096];
static unsigned nobjects, next_id = 1, imports, dmabuf_imports, addr_imports, frees;
typedef struct { uint32_t vbo, child, op; uint64_t target, length, child_offset; unsigned call; } bound;
static bound binds[4096];
static unsigned nbinds, bind_calls;
// What the VBO holds now, as KGSL keeps it (kgsl_vbo.c): a bind removes or splits the ranges it covers, an unbind cuts the ranges of the child it names.
typedef struct { uint32_t child; uint64_t lo, hi; } range;
static range live[8192];
static unsigned nlive, bind_ioctls, unbind_calls, unbind_entries;
static bool fail_unbind;                         // the next BIND_RANGES that unbinds fails (EINVAL), once
static unsigned freed_bound;                     // GPUOBJ_FREE of an object that still had a range bound: KGSL accepts it (the range can then no longer be unbound by id), our code must never do it with a chunk object

// ONEIOS (patch 0007): a blob of address runs may reach KGSL as ONE import of a fresh "stitched view" (each run of the RAM memfd mapped
// in order). The stand-in takes an address that is not inside the test's RAM mapping when its bytes are, in order, the bytes of the runs of
// a blob the test made (compared live, at the import: that proves the order and the identity of the runs). The RAM holds a different
// 64-bit word everywhere, so equal bytes mean the same pages.
typedef struct { uint64_t off, size; } erun;
typedef struct { erun run[2048]; unsigned n; uint64_t total; } expectation;
static expectation expected[64];
static unsigned nexpected, stitch_imports;
static bool fail_stitch;                         // the next stitched import is refused (EINVAL), once

static void expect_entries(const xh_gpu_entry *e, unsigned n)     // the runs xnuhost makes of these segments: adjacent ones join
{
  if (nexpected == 64) return;
  expectation *x = &expected[nexpected++];
  x->n = 0; x->total = 0;
  for (unsigned i = 0; i < n; i++) {
    uint64_t off = e[i].addr - 0x800000000ull;
    if (x->n && x->run[x->n - 1].off + x->run[x->n - 1].size == off) x->run[x->n - 1].size += e[i].length;
    else if (x->n < 2048) x->run[x->n++] = (erun){ off, e[i].length };
    x->total += e[i].length;
  }
}

static bool view_matches(uint64_t at, uint64_t size)
{
  for (unsigned k = 0; k < nexpected; k++) {
    uint64_t done = 0;
    bool same = expected[k].total == size;
    for (unsigned i = 0; same && i < expected[k].n; i++) {
      same = !memcmp((void *)(uintptr_t)(at + done), ram + expected[k].run[i].off, expected[k].run[i].size);
      done += expected[k].run[i].size;
    }
    if (same) return true;
  }
  return false;
}

static void cut(uint64_t lo, uint64_t hi, uint32_t child)      // child 0: whatever is there
{
  for (unsigned i = 0; i < nlive;) {
    range r = live[i];
    if ((child && r.child != child) || r.hi <= lo || r.lo >= hi) { i++; continue; }
    live[i] = live[--nlive];
    if (r.lo < lo) live[nlive++] = (range){ r.child, r.lo, lo };
    if (r.hi > hi) live[nlive++] = (range){ r.child, hi, r.hi };
  }
}
static unsigned live_ranges(uint32_t child) { unsigned n = 0; for (unsigned i = 0; i < nlive; i++) n += live[i].child == child; return n; }
static uint64_t live_bytes(uint32_t child) { uint64_t n = 0; for (unsigned i = 0; i < nlive; i++) if (live[i].child == child) n += live[i].hi - live[i].lo; return n; }

static object *object_find(uint32_t id)
{
  for (unsigned i = 0; i < nobjects; i++) if (objects[i].id == id) return &objects[i];
  return NULL;
}

static int object_new(uint64_t size, bool vbo, uint32_t *id)
{
  uint64_t at = VA_BASE;
  for (bool moved = true; moved;) {                    // first fit
    moved = false;
    for (unsigned i = 0; i < nobjects; i++)
      if (at < objects[i].base + objects[i].size && objects[i].base < at + size) { at = objects[i].base + objects[i].size; moved = true; }
  }
  if (!size || at + size > VA_END || nobjects == 4096) { errno = ENOMEM; return -1; }
  objects[nobjects++] = (object){ .id = *id = next_id++, .base = at, .size = size, .vbo = vbo };
  return 0;
}

// msm-5.4 and older (kgsl_setup_dmabuf_useraddr): a pointer into a file-backed mapping is looked up among the CALLING thread's descriptors, and
// one that is found is taken for a dma-buf (EINVAL for a memfd). Here: any memfd descriptor in the calling thread's table.
static bool old_kgsl;
static unsigned old_refusals;
static bool memfd_in_this_threads_table(void)
{
  DIR *d = opendir("/proc/thread-self/fd");
  bool found = false;
  for (struct dirent *e; d && (e = readdir(d));) {
    char link[300], target[256];
    snprintf(link, sizeof link, "/proc/thread-self/fd/%s", e->d_name);
    ssize_t n = readlink(link, target, sizeof target - 1);
    if (n > 0) { target[n] = 0; found |= !strncmp(target, "/memfd:", 7); }
  }
  if (d) closedir(d);
  return found;
}

// The mapping the engine's own probe made (kgsl_import.c): not the test's RAM and no stitched view, but whole pages of a memfd mapping all the same.
static bool is_probe_mapping(uint64_t at, uint64_t size)
{
  FILE *f = fopen("/proc/self/maps", "r");
  char line[512];
  bool yes = false;
  while (f && fgets(line, sizeof line, f)) {
    unsigned long lo, hi;
    if (sscanf(line, "%lx-%lx", &lo, &hi) == 2 && at >= lo && at + size <= hi && strstr(line, "xnuhost-kgsl-probe")) yes = true;
  }
  if (f) fclose(f);
  return yes;
}

static int fake_kgsl(unsigned long request, void *arg)
{
  switch (request) {
  case IOCTL_KGSL_DEVICE_GETPROPERTY: {
    struct kgsl_device_getproperty *p = arg;
    if (p->type != KGSL_PROP_DEVICE_INFO || p->sizebytes < sizeof(struct kgsl_devinfo)) { errno = EINVAL; return -1; }
    struct kgsl_devinfo info = { .device_id = 1, .chip_id = 0x43051400, .mmu_enabled = 1, .gpu_id = 6770, .gmem_sizebytes = 3072u << 10 };
    memcpy(p->value, &info, sizeof info);
    return 0;
  }
  case IOCTL_KGSL_GPUOBJ_ALLOC: {
    struct kgsl_gpuobj_alloc *a = arg;
    if ((a->flags & KGSL_MEMFLAGS_VBO) && a->size > VA_END - VA_BASE) { errno = EINVAL; return -1; }
    return object_new(a->size, a->flags & KGSL_MEMFLAGS_VBO, &a->id);
  }
  case IOCTL_KGSL_GPUOBJ_INFO: {
    struct kgsl_gpuobj_info *i = arg;
    object *o = object_find(i->id);
    if (!o) { errno = ENOENT; return -1; }
    i->gpuaddr = o->base; i->size = o->size;
    return 0;
  }
  case IOCTL_KGSL_GPUOBJ_IMPORT: {
    struct kgsl_gpuobj_import *i = arg;
    if (i->flags & KGSL_MEMFLAGS_VBO) { errno = EINVAL; return -1; }
    if (i->type == KGSL_USER_MEM_TYPE_ADDR) {
      if (old_kgsl && memfd_in_this_threads_table()) { old_refusals++; errno = EINVAL; return -1; }
      // KGSL pins the pages of a VMA: whole pages, inside a mapping of the process (here the RAM's)
      struct kgsl_gpuobj_import_useraddr *u = (void *)(uintptr_t)i->priv;
      uint64_t at = u->virtaddr, size = i->priv_len;
      const bool inside = at >= (uintptr_t)ram && at - (uintptr_t)ram <= RAM_SIZE && size <= RAM_SIZE - (at - (uintptr_t)ram);
      if (!size || ((at | size) & 0xfff)) { errno = EINVAL; return -1; }
      if (!inside && is_probe_mapping(at, size)) { /* the selftest's probe */ }
      else if (!inside) {                       // a stitched view: gone after this call, KGSL keeps the pages
        if (fail_stitch) { fail_stitch = false; errno = EINVAL; return -1; }
        if (!view_matches(at, size)) { errno = EINVAL; return -1; }
      }
      if (object_new(size, false, &i->id)) return -1;
      object_find(i->id)->addr = at;
      imports++; addr_imports++; stitch_imports += !inside;
      return 0;
    }
    struct kgsl_gpuobj_import_dma_buf *d = (void *)(uintptr_t)i->priv;
    off_t size = i->type == KGSL_USER_MEM_TYPE_DMABUF ? lseek(d->fd, 0, SEEK_END) : -1;
    if (size <= 0) { errno = EINVAL; return -1; }
    if (object_new((uint64_t)size, false, &i->id)) return -1;
    imports++; dmabuf_imports++;
    return 0;
  }
  case IOCTL_KGSL_GPUOBJ_FREE: {
    struct kgsl_gpuobj_free *f = arg;
    object *o = object_find(f->id);
    if (!o) { errno = ENOENT; return -1; }
    if (live_ranges(f->id)) freed_bound++;
    *o = objects[--nobjects];
    frees++;
    return 0;
  }
  case IOCTL_KGSL_GPUMEM_BIND_RANGES: {
    struct kgsl_gpumem_bind_ranges *r = arg;
    struct kgsl_gpumem_bind_range *ranges = (void *)(uintptr_t)r->ranges;
    object *vbo = object_find(r->id);
    bind_ioctls++;
    bool unbinds = false;
    for (unsigned i = 0; i < r->ranges_nents; i++) unbinds |= ranges[i].op == KGSL_GPUMEM_RANGE_OP_UNBIND;
    if (unbinds && fail_unbind) { fail_unbind = false; errno = EINVAL; return -1; }
    if (!vbo || !vbo->vbo || r->ranges_size != sizeof *ranges) { errno = EINVAL; return -1; }
    for (unsigned i = 0; i < r->ranges_nents; i++) {
      object *child = ranges[i].child_id ? object_find(ranges[i].child_id) : NULL;
      bool bind = ranges[i].op == KGSL_GPUMEM_RANGE_OP_BIND;
      if (((ranges[i].target_offset | ranges[i].length | ranges[i].child_offset) & 0xfff) || !ranges[i].length ||
          ranges[i].target_offset + ranges[i].length > vbo->size || (bind && (!child || child->vbo || ranges[i].child_offset + ranges[i].length > child->size))) { errno = EINVAL; return -1; }
      // as the real driver: an UNBIND entry takes child_offset 0, and a child that is gone cannot be unbound by id
      if (!bind && ranges[i].child_offset) { errno = EINVAL; return -1; }
      if (!bind && ranges[i].child_id && !child) { errno = ENOENT; return -1; }
    }
    for (unsigned i = 0; i < r->ranges_nents && nbinds < 4096; i++)
      binds[nbinds++] = (bound){ .vbo = r->id, .child = ranges[i].child_id, .op = ranges[i].op, .target = ranges[i].target_offset, .length = ranges[i].length,
                                 .child_offset = ranges[i].child_offset, .call = bind_calls };
    bind_calls++;
    if (unbinds) unbind_calls++;
    for (unsigned i = 0; i < r->ranges_nents; i++) {
      uint64_t lo = ranges[i].target_offset, hi = lo + ranges[i].length;
      if (ranges[i].op == KGSL_GPUMEM_RANGE_OP_UNBIND) { unbind_entries++; cut(lo, hi, ranges[i].child_id); }
      else { cut(lo, hi, 0); if (nlive < 8192) live[nlive++] = (range){ ranges[i].child_id, lo, hi }; }
    }
    return 0;
  }
  case IOCTL_KGSL_SETPROPERTY: return 0;
  default: errno = ENOTTY; return -1;
  }
}

// A stand-in /dev/udmabuf for the fallback scenario (a build host without the module): the "dma-buf" is a memfd of the list's size.
static bool fake_udmabuf;

int __real_ioctl(int fd, unsigned long request, ...);
int __wrap_ioctl(int fd, unsigned long request, ...);
int __wrap_ioctl(int fd, unsigned long request, ...)
{
  va_list ap;
  va_start(ap, request);
  void *arg = va_arg(ap, void *);
  va_end(ap);
  if (fake_udmabuf && request == UDMABUF_CREATE_LIST) {
    const struct udmabuf_create_list *l = arg;
    off_t size = 0;
    for (unsigned i = 0; i < l->count; i++) size += (off_t)l->list[i].size;
    int made = (int)syscall(SYS_memfd_create, "fake-udmabuf", 1u);
    if (made >= 0 && ftruncate(made, size)) { close(made); return -1; }
    return made;
  }
  return _IOC_TYPE(request) == KGSL_IOC_TYPE ? fake_kgsl(request, arg) : __real_ioctl(fd, request, arg);
}

int __real_open(const char *path, int flags, ...);
int __wrap_open(const char *path, int flags, ...);
int __wrap_open(const char *path, int flags, ...)
{
  va_list ap;
  va_start(ap, flags);
  int mode = va_arg(ap, int);
  va_end(ap);
  if (fake_udmabuf && !strcmp(path, "/dev/udmabuf")) return __real_open("/dev/null", O_RDWR | O_CLOEXEC);
  if (!strcmp(path, "/dev/kgsl-3d0") || !strcmp(path, "/dev/kgsl-test") || !strcmp(path, "/dev/dma_heap/system")) return __real_open("/dev/null", O_RDWR | O_CLOEXEC);
  return __real_open(path, flags, mode);
}

// ---- a guest context, as tools/gpuctl.c drives one --------------------------------------------------------------------
#define RAM_PHYS  0x800000000ull
#define RAM_BYTES (128ull << 20)
#define POOL_BYTES (8ull << 20)
typedef struct { uint32_t cmd, len, seqno, rsp_off; } ccmd_req;
typedef struct { uint32_t seqno, rsp_mem_offset, async_error, global_faults; } msm_shmem;
static unsigned checks, failed;
#define CHECK(x) do { checks++; if (!(x)) { failed++; printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)
static char last_error[512], start_line[512];
static const char *open_why = "";
static unsigned unknown_queue0;   // lines "unknown submitqueue: 0" (the lines after it replace last_error)
static char va_line[512];   // the last "asoft-va:" line (patch 0019)
static void log_line(int level, const char *line) { if (strstr(line, "asoft-va:")) snprintf(va_line, sizeof va_line, "%s", line); if (level == 0) snprintf(last_error, sizeof last_error, "%s", line); if (strstr(line, "unknown submitqueue: 0")) unknown_queue0++; if (strstr(line, "drm2kgsl on")) snprintf(start_line, sizeof start_line, "%s", line); if (getenv("TEST_VERBOSE")) printf("  %d %s\n", level, line); }

static xh_gpu3d *gpu;
static uint64_t va_start, va_size;

static bool renderer(void)
{
  int fd = (int)syscall(SYS_memfd_create, "test-ram", 2u);
  if (fd < 0 || ftruncate(fd, RAM_BYTES) || fcntl(fd, 1033, 2)) return false;
  ram = mmap(NULL, RAM_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  for (uint64_t w = 0; w < (RAM_BYTES - POOL_BYTES) / 8; w++) ((uint64_t *)ram)[w] = (w + 1) * 0x9e3779b97f4a7c15ull;   // a different word everywhere
  const char *why = "";
  uint64_t pool = RAM_BYTES - POOL_BYTES;
  gpu = xh_gpu3d_kgsl_open(fd, RAM_PHYS, RAM_BYTES, ram + pool, RAM_PHYS + pool, POOL_BYTES, log_line, &why);
  open_why = why;
  if (!gpu) { printf("  the renderer: %s\n", why); return false; }
  struct { uint32_t wire_format, major, minor, patch, context_type, pad, has_cached_coherent, priorities; uint64_t start, size; } caps;
  static uint8_t bytes[4096];
  if (gpu->capset(gpu, XH_GPU_CAPSET_DRM, 0, bytes, sizeof bytes) < sizeof caps) return false;
  memcpy(&caps, bytes, sizeof caps);
  va_start = caps.start; va_size = caps.size;
  return true;
}

typedef struct { uint32_t id; msm_shmem *shmem; uint32_t seqno; uint64_t slice; } context;

static int ccmd(context *c, void *request, uint32_t size)
{
  ccmd_req *hdr = request;
  hdr->len = size; hdr->seqno = ++c->seqno; hdr->rsp_off = 0;
  int r = gpu->submit(gpu, c->id, request, size);
  return r ? r : c->shmem->seqno != c->seqno ? -EIO : 0;
}

static bool context_open(context *c, uint32_t id, uint32_t shmem_res)
{
  uint64_t offset = 0;
  uint32_t info = 0;
  *c = (context){ .id = id };
  if (gpu->ctx_create(gpu, id, XH_GPU_CAPSET_DRM, "test", 4)) return false;
  if (gpu->create_blob(gpu, id, shmem_res, XH_GPU_BLOB_HOST3D, XH_GPU_BLOB_FLAG_MAPPABLE, 0, 16384, NULL, 0) || gpu->map_blob(gpu, shmem_res, &offset, &info)) return false;
  c->shmem = (msm_shmem *)(ram + RAM_BYTES - POOL_BYTES + offset);
  // GET_PARAM(VA_START): this context's slice of the VBO
  struct { ccmd_req hdr; uint32_t cmd; struct { uint32_t pipe, param; uint64_t value; uint32_t len, pad; } __attribute__((packed)) p; } __attribute__((packed, aligned(4))) req = { .hdr.cmd = 2, .cmd = 0xc0186440u, .p = { .pipe = 0x10, .param = 0x0e } };
  uint32_t want = 8 + sizeof req.p;
  memcpy((uint8_t *)c->shmem + c->shmem->rsp_mem_offset, &want, 4);
  if (ccmd(c, &req, sizeof req)) return false;
  memcpy(&c->slice, (uint8_t *)c->shmem + c->shmem->rsp_mem_offset + 8 + 8, 8);
  return c->slice >= va_start && c->slice < va_start + va_size;
}

// A context made under the guest's process name (`xnu:<process>`), and the size of its GPU address room
// (GET_PARAM VA_SIZE, 0x0f), which turnip takes as the process's whole budget.
static bool context_named(context *c, uint32_t id, uint32_t shmem_res, const char *name, uint64_t *room)
{
  uint64_t offset = 0;
  uint32_t info = 0;
  *c = (context){ .id = id };
  if (gpu->ctx_create(gpu, id, XH_GPU_CAPSET_DRM, name, (uint32_t)strlen(name))) return false;
  if (gpu->create_blob(gpu, id, shmem_res, XH_GPU_BLOB_HOST3D, XH_GPU_BLOB_FLAG_MAPPABLE, 0, 16384, NULL, 0) || gpu->map_blob(gpu, shmem_res, &offset, &info)) return false;
  c->shmem = (msm_shmem *)(ram + RAM_BYTES - POOL_BYTES + offset);
  uint64_t value[2] = { 0, 0 };
  for (unsigned k = 0; k < 2; k++) {
    struct { ccmd_req hdr; uint32_t cmd; struct { uint32_t pipe, param; uint64_t value; uint32_t len, pad; } __attribute__((packed)) p; } __attribute__((packed, aligned(4))) req = { .hdr.cmd = 2, .cmd = 0xc0186440u, .p = { .pipe = 0x10, .param = 0x0e + k } };
    uint32_t want = 8 + sizeof req.p;
    memcpy((uint8_t *)c->shmem + c->shmem->rsp_mem_offset, &want, 4);
    if (ccmd(c, &req, sizeof req)) return false;
    memcpy(&value[k], (uint8_t *)c->shmem + c->shmem->rsp_mem_offset + 8 + 8, 8);
  }
  c->slice = value[0];
  *room = value[1];
  return c->slice >= va_start && c->slice + value[1] <= va_start + va_size;
}

static int guest_buffer(context *c, uint32_t res, uint32_t blob, uint64_t iova, uint64_t bytes, const xh_gpu_entry *pages, unsigned n)
{
  struct { ccmd_req hdr; uint64_t iova, size; uint32_t flags, blob_id; } __attribute__((packed, aligned(4))) gem =
    { .hdr.cmd = 3, .iova = iova, .size = bytes, .flags = 0x00020000u | 0x80000000u, .blob_id = blob };
  int r = ccmd(c, &gem, sizeof gem);
  if (r || c->shmem->async_error) return r ? r : -EPROTO;
  expect_entries(pages, n);
  return gpu->create_blob(gpu, c->id, res, XH_GPU_BLOB_HOST3D_GUEST, XH_GPU_BLOB_FLAG_GUEST_HANDLE, blob, bytes, pages, n);
}

// ---- the scenarios ----------------------------------------------------------------------------------------------------
// What the phone did with runtime 0.1.3: the VBO takes the whole range, and the first import finds no address.
static int whole_range(void)
{
  setenv("DRM2KGSL_VBO_HEADROOM_GB", "0", 1);          // as drm2kgsl was
  xh_gpu3d_pages_mode("udmabuf");
  CHECK(renderer() && va_start == VA_BASE && va_size == (256ull << 30));
  context c;
  CHECK(context_open(&c, 1, 1));
  xh_gpu_entry pages = { .addr = RAM_PHYS + (1u << 20), .length = 0x4000 };
  int r = guest_buffer(&c, 2, 1, c.slice + (16u << 20), 0x4000, &pages, 1);
  CHECK(r == -ENOMEM && strstr(last_error, "GPUOBJ_IMPORT failed: Cannot allocate memory"));
  return 0;
}

static unsigned binds_of(uint32_t op) { unsigned n = 0; for (unsigned i = 0; i < nbinds; i++) n += binds[i].op == op; return n; }

static int with_room(void)
{
  xh_gpu3d_pages_mode("udmabuf");
  CHECK(renderer() && va_start == VA_BASE && va_size == (192ull << 30));      // the next rung: 64 GiB of addresses left
  CHECK(nobjects == 1 && objects[0].vbo);                                      // the room check's reservation is gone
  context c, d;
  CHECK(context_open(&c, 1, 1));
  uint32_t vbo = objects[0].id;
  // a small buffer: one udmabuf, one object, one range
  xh_gpu_entry pages = { .addr = RAM_PHYS + (1u << 20), .length = 0x4000 };
  uint64_t iova = c.slice + (16u << 20);
  unsigned before = imports, base = nbinds;
  CHECK(guest_buffer(&c, 2, 1, iova, 0x4000, &pages, 1) == 0);
  CHECK(imports == before + 1 && nbinds == base + 1 && binds[base].vbo == vbo && binds[base].op == KGSL_GPUMEM_RANGE_OP_BIND &&
        binds[base].target == iova - va_start && binds[base].length == 0x4000 && binds[base].child_offset == 0);
  // 72 MiB in one run: two udmabufs (64 + 8 MiB), two objects, bound in a row by one call
  xh_gpu_entry big = { .addr = RAM_PHYS + (8u << 20), .length = 72u << 20 };
  uint64_t big_iova = c.slice + (256u << 20);
  before = imports; base = nbinds;
  unsigned calls = bind_calls;
  CHECK(guest_buffer(&c, 3, 2, big_iova, 72ull << 20, &big, 1) == 0);
  CHECK(imports == before + 2 && nbinds == base + 2 && bind_calls == calls + 1);
  CHECK(binds[base].target == big_iova - va_start && binds[base].length == (64u << 20) && binds[base + 1].target == big_iova - va_start + (64u << 20) &&
        binds[base + 1].length == (8u << 20) && binds[base].child != binds[base + 1].child && binds[base].child_offset == 0 && binds[base + 1].child_offset == 0);
  object *first = object_find(binds[base].child), *second = object_find(binds[base + 1].child);
  CHECK(first && second && first->size == (64u << 20) && second->size == (8u << 20));
  const uint32_t first_id = binds[base].child, second_id = binds[base + 1].child;
  // 1100 separate pages: two udmabufs (1024 + 76 pages)
  static xh_gpu_entry many[1100];
  for (unsigned i = 0; i < 1100; i++) many[i] = (xh_gpu_entry){ .addr = RAM_PHYS + (88u << 20) + (uint64_t)i * 0x2000, .length = 0x1000 };
  uint64_t many_iova = c.slice + (512u << 20);
  before = imports; base = nbinds;
  CHECK(guest_buffer(&c, 4, 3, many_iova, 1100 * 0x1000, many, 1100) == 0);
  CHECK(imports == before + 2 && nbinds == base + 2 && binds[base].length == 1024 * 0x1000 && binds[base + 1].target == many_iova - va_start + 1024 * 0x1000 &&
        binds[base + 1].length == 76 * 0x1000);
  // segments that hold more than the blob: only the blob's bytes are bound (the last chunk's range is cut)
  xh_gpu_entry more = { .addr = RAM_PHYS + (100u << 20), .length = 0x6000 };
  xh_gpu3d_udmabuf_set_limits(0x4000, 4);
  base = nbinds;
  CHECK(guest_buffer(&c, 5, 4, c.slice + (768u << 20), 0x5000, &more, 1) == 0);
  CHECK(nbinds == base + 2 && binds[base].length == 0x4000 && binds[base + 1].length == 0x1000);
  // segments that hold less than the blob: refused, and nothing stays imported
  unsigned live = nobjects;
  CHECK(guest_buffer(&c, 6, 5, c.slice + (800u << 20), 0x9000, &more, 1) != 0 && nobjects == live);
  xh_gpu3d_udmabuf_set_limits(0, 0);

  // a second context attaches the 72 MiB resource: it imports both chunks again and binds them at its own address
  CHECK(context_open(&d, 2, 11) && d.slice != c.slice);
  before = imports; base = nbinds;
  CHECK(gpu->attach(gpu, 2, 3, true) == 0 && imports == before + 2 && nbinds == base);
  CHECK(gpu->attach(gpu, 2, 3, true) == 0 && imports == before + 2);            // once
  struct { ccmd_req hdr; uint64_t iova; uint32_t res_id, pad; } __attribute__((packed, aligned(4))) set = { .hdr.cmd = 4, .iova = d.slice + (64u << 20), .res_id = 3 };
  CHECK(ccmd(&d, &set, sizeof set) == 0 && d.shmem->async_error == 0);
  CHECK(nbinds == base + 2 && binds[base].target == d.slice + (64u << 20) - va_start && binds[base].length == (64u << 20) &&
        binds[base + 1].target == binds[base].target + (64u << 20) && binds[base + 1].length == (8u << 20));
  // the small one too, by the resource's one fd as before
  before = imports;
  CHECK(gpu->attach(gpu, 2, 2, true) == 0 && imports == before + 1);

  // gone: every chunk of the creating context is unbound from its slice and freed, the second context's copies are freed
  live = nobjects; base = nbinds;
  unsigned freed = frees;
  gpu->unref(gpu, 3);
  CHECK(frees == freed + 4 && nobjects == live - 4 && binds_of(KGSL_GPUMEM_RANGE_OP_UNBIND) >= 2);
  unsigned unbound = 0;
  for (unsigned i = base; i < nbinds; i++) unbound += binds[i].op == KGSL_GPUMEM_RANGE_OP_UNBIND && (binds[i].child == first_id || binds[i].child == second_id);
  CHECK(unbound == 2);
  gpu->unref(gpu, 4); gpu->unref(gpu, 5); gpu->unref(gpu, 2);
  gpu->unref(gpu, 1); gpu->unref(gpu, 11);
  gpu->ctx_destroy(gpu, 1);
  gpu->ctx_destroy(gpu, 2);
  for (unsigned i = 0; i < nobjects; i++) if (!objects[i].vbo && getenv("TEST_VERBOSE")) printf("  left: id %u size 0x%llx\n", objects[i].id, (unsigned long long)objects[i].size);
  CHECK(nobjects == 1 && objects[0].vbo);                                      // only the VBO is left
  return 0;
}

// udmabuf mode, a udmabuf refused (kernel 6.12's ENOMEM): that blob goes by address, the others stay; a second context gets
// both kinds; the frees leave nothing.
static int udmabuf_fallback(void)
{
  setenv("ASOFT_UDMABUF_FAIL_EVERY", "2", 1);
  fake_udmabuf = true;
  xh_gpu3d_pages_mode("udmabuf");
  CHECK(renderer() && xh_gpu3d_pages_used() == XH_GPU_PAGES_UDMABUF);
  context c, d;
  CHECK(context_open(&c, 1, 1));
  xh_gpu_entry one = { .addr = RAM_PHYS + (1u << 20), .length = 0x4000 };
  xh_gpu_entry two[2] = { { .addr = RAM_PHYS + (2u << 20), .length = 0x1000 }, { .addr = RAM_PHYS + (3u << 20), .length = 0x3000 } };
  unsigned addr = addr_imports, dma = dmabuf_imports;
  CHECK(guest_buffer(&c, 2, 1, c.slice + (16u << 20), 0x4000, &one, 1) == 0);
  CHECK(dmabuf_imports == dma + 1 && addr_imports == addr);
  CHECK(guest_buffer(&c, 3, 2, c.slice + (32u << 20), 0x4000, two, 2) == 0);
  CHECK(dmabuf_imports == dma + 1 && addr_imports > addr);
  CHECK(context_open(&d, 2, 11));
  addr = addr_imports; dma = dmabuf_imports;
  CHECK(gpu->attach(gpu, 2, 2, true) == 0 && dmabuf_imports == dma + 1 && addr_imports == addr);
  CHECK(gpu->attach(gpu, 2, 3, true) == 0 && dmabuf_imports == dma + 1 && addr_imports > addr);
  gpu->unref(gpu, 2); gpu->unref(gpu, 3); gpu->unref(gpu, 1); gpu->unref(gpu, 11);
  gpu->ctx_destroy(gpu, 1); gpu->ctx_destroy(gpu, 2);
  CHECK(nobjects == 1 && objects[0].vbo);
  return 0;
}

// ---- guest pages by address ---------------------------------------------------------------------------------------------
// What an app that may not open /dev/udmabuf gets: every blob is runs of the RAM mapping, one KGSL object each (joined where the
// guest's segments are adjacent), one BIND_RANGES for the lot; a second context imports the runs again; nothing is a dma-buf.
static int upload(context *c, uint32_t res, uint32_t off, const void *bytes, uint32_t len)
{
  struct { ccmd_req hdr; uint32_t res_id, pad, off, len; uint8_t payload[64]; } __attribute__((packed, aligned(4))) req = { .hdr.cmd = 8, .res_id = res, .off = off, .len = len };
  memcpy(req.payload, bytes, len);
  return ccmd(c, &req, (uint32_t)(offsetof(__typeof__(req), payload) + len + 3) & ~3u);
}

static int by_address(void)
{
  setenv("DRM2KGSL_STITCH_MIN_RUNS", "0", 1);          // one KGSL object per run: what this scenario counts
  CHECK(xh_gpu3d_pages_mode("addr") && !xh_gpu3d_pages_mode("nonsense"));
  CHECK(renderer() && va_start == VA_BASE && va_size == (192ull << 30));
  CHECK(xh_gpu3d_pages_used() == XH_GPU_PAGES_ADDR && strstr(start_line, "guest pages by address (KGSL_USER_MEM_TYPE_ADDR), one object per run of pages") && !strstr(start_line, "udmabufs of"));
  CHECK(nobjects == 1 && objects[0].vbo && addr_imports == 1);          // the start probe: one page by address, freed again
  context c, d;
  CHECK(context_open(&c, 1, 1));
  const uint32_t vbo = objects[0].id;
  const uint64_t ram_at = (uintptr_t)ram;
  addr_imports = 0;

  // scattered segments: 1 MiB (8 KiB) + the 4 KiB behind it join; 4 MiB (12 KiB); 512 KiB (4 KiB), before the first: three runs
  xh_gpu_entry seg[4] = { { .addr = RAM_PHYS + (1u << 20), .length = 0x2000 }, { .addr = RAM_PHYS + (1u << 20) + 0x2000, .length = 0x1000 },
                          { .addr = RAM_PHYS + (4u << 20), .length = 0x3000 }, { .addr = RAM_PHYS + (1u << 19), .length = 0x1000 } };
  const uint64_t want_at[3] = { ram_at + (1u << 20), ram_at + (4u << 20), ram_at + (1u << 19) }, want_size[3] = { 0x3000, 0x3000, 0x1000 }, want_target[3] = { 0, 0x3000, 0x6000 };
  uint64_t iova = c.slice + (16u << 20);
  unsigned before = imports, base = nbinds, calls = bind_calls;
  CHECK(guest_buffer(&c, 2, 1, iova, 0x7000, seg, 4) == 0);
  CHECK(imports == before + 3 && addr_imports == 3 && dmabuf_imports == 0 && nbinds == base + 3 && bind_calls == calls + 1);
  uint32_t scattered[3] = { 0 };
  for (unsigned i = 0; i < 3 && base + i < nbinds; i++) {
    object *o = object_find(binds[base + i].child);
    scattered[i] = binds[base + i].child;
    CHECK(o && o->addr == want_at[i] && o->size == want_size[i]);
    CHECK(binds[base + i].vbo == vbo && binds[base + i].op == KGSL_GPUMEM_RANGE_OP_BIND && binds[base + i].target == iova - va_start + want_target[i] &&
          binds[base + i].length == want_size[i] && binds[base + i].child_offset == 0);
  }
  // the CPU view of that BO is the RAM memfd at the runs' offsets (KGSL maps an address-imported object through no fd of its own):
  // an upload across the end of the first run and the start of the second lands in the right guest pages
  uint8_t pattern[32];
  for (unsigned i = 0; i < sizeof pattern; i++) pattern[i] = (uint8_t)(0xa0 + i);
  CHECK(upload(&c, 2, 0x2ff0, pattern, sizeof pattern) == 0 && c.shmem->async_error == 0);
  CHECK(!memcmp(ram + (1u << 20) + 0x2ff0, pattern, 16) && !memcmp(ram + (4u << 20), pattern + 16, 16));

  // one run is chunked too (there is no one dma-buf to hand to the context)
  xh_gpu_entry one = { .addr = RAM_PHYS + (2u << 20), .length = 0x4000 };
  uint64_t one_iova = c.slice + (32u << 20);
  before = imports; base = nbinds; calls = bind_calls;
  CHECK(guest_buffer(&c, 3, 2, one_iova, 0x4000, &one, 1) == 0);
  CHECK(imports == before + 1 && nbinds == base + 1 && bind_calls == calls + 1 && binds[base].target == one_iova - va_start && binds[base].length == 0x4000);
  object *o = object_find(binds[base].child);
  CHECK(o && o->addr == ram_at + (2u << 20) && o->size == 0x4000);
  const uint32_t one_id = binds[base].child;
  // 72 MiB in one run: one object, no limit of a udmabuf's kind
  xh_gpu_entry big = { .addr = RAM_PHYS + (8u << 20), .length = 72u << 20 };
  uint64_t big_iova = c.slice + (256u << 20);
  before = imports; base = nbinds; calls = bind_calls;
  CHECK(guest_buffer(&c, 4, 3, big_iova, 72ull << 20, &big, 1) == 0);
  CHECK(imports == before + 1 && nbinds == base + 1 && bind_calls == calls + 1 && binds[base].length == (72u << 20) && binds[base].target == big_iova - va_start);
  o = object_find(binds[base].child);
  CHECK(o && o->size == (72u << 20) && o->addr == ram_at + (8u << 20));
  // 1100 separate pages: 1100 objects, still one bind call
  static xh_gpu_entry many[1100];
  for (unsigned i = 0; i < 1100; i++) many[i] = (xh_gpu_entry){ .addr = RAM_PHYS + (88u << 20) + (uint64_t)i * 0x2000, .length = 0x1000 };
  uint64_t many_iova = c.slice + (512u << 20);
  before = imports; base = nbinds; calls = bind_calls;
  CHECK(guest_buffer(&c, 5, 4, many_iova, 1100 * 0x1000, many, 1100) == 0);
  CHECK(imports == before + 1100 && nbinds == base + 1100 && bind_calls == calls + 1);
  CHECK(binds[base + 1099].target == many_iova - va_start + 1099 * 0x1000 && binds[base + 1099].length == 0x1000 && object_find(binds[base + 1099].child)->addr == ram_at + (88u << 20) + 1099 * 0x2000ull);
  // segments that hold more than the blob: the run is imported whole, only the blob's bytes are bound
  xh_gpu_entry more = { .addr = RAM_PHYS + (100u << 20), .length = 0x6000 };
  before = imports; base = nbinds;
  CHECK(guest_buffer(&c, 6, 5, c.slice + (768u << 20), 0x5000, &more, 1) == 0);
  CHECK(imports == before + 1 && nbinds == base + 1 && binds[base].length == 0x5000 && object_find(binds[base].child)->size == 0x6000);
  // segments that hold less than the blob: refused, and nothing stays imported
  unsigned live = nobjects;
  CHECK(guest_buffer(&c, 7, 6, c.slice + (800u << 20), 0x9000, &more, 1) != 0 && nobjects == live);
  // a segment outside the RAM is refused before KGSL hears of it
  xh_gpu_entry outside = { .addr = RAM_PHYS + RAM_BYTES, .length = 0x1000 };
  before = imports;
  CHECK(guest_buffer(&c, 8, 7, c.slice + (816u << 20), 0x1000, &outside, 1) != 0 && imports == before && nobjects == live);

  // a second context attaches the scattered resource and the single-run one: it imports their runs again, and binds them at its own address
  CHECK(context_open(&d, 2, 11) && d.slice != c.slice);
  before = imports; base = nbinds;
  CHECK(gpu->attach(gpu, 2, 2, true) == 0 && imports == before + 3 && nbinds == base);
  CHECK(gpu->attach(gpu, 2, 2, true) == 0 && imports == before + 3);              // once
  CHECK(gpu->attach(gpu, 2, 3, true) == 0 && imports == before + 4);              // a single run takes the runs' way too, not a dma-buf import
  struct { ccmd_req hdr; uint64_t iova; uint32_t res_id, pad; } __attribute__((packed, aligned(4))) set = { .hdr.cmd = 4, .iova = d.slice + (64u << 20), .res_id = 2 };
  calls = bind_calls;
  CHECK(ccmd(&d, &set, sizeof set) == 0 && d.shmem->async_error == 0);
  CHECK(nbinds == base + 3 && bind_calls == calls + 1);
  for (unsigned i = 0; i < 3 && base + i < nbinds; i++)
    CHECK(binds[base + i].vbo == vbo && binds[base + i].op == KGSL_GPUMEM_RANGE_OP_BIND && binds[base + i].target == d.slice + (64u << 20) - va_start + want_target[i] &&
          binds[base + i].length == want_size[i] && object_find(binds[base + i].child)->addr == want_at[i] && binds[base + i].child != scattered[i]);
  // the second context's CPU view: the same pages
  pattern[0] = 0x5a;
  CHECK(upload(&d, 2, 0x10, pattern, 1) == 0 && ram[(1u << 20) + 0x10] == 0x5a);
  CHECK(dmabuf_imports == 0);                                                    // nothing was ever imported as a dma-buf

  // gone: the creating context unbinds every run from its slice and frees it; the second context's copies are freed
  live = nobjects; base = nbinds;
  unsigned freed = frees;
  gpu->unref(gpu, 2);
  CHECK(frees == freed + 6 && nobjects == live - 6);
  unsigned unbound = 0;
  for (unsigned i = base; i < nbinds; i++) unbound += binds[i].op == KGSL_GPUMEM_RANGE_OP_UNBIND && (binds[i].child == scattered[0] || binds[i].child == scattered[1] || binds[i].child == scattered[2]);
  CHECK(unbound == 3);
  freed = frees; live = nobjects;
  gpu->unref(gpu, 3);
  CHECK(frees == freed + 2 && nobjects == live - 2 && !object_find(one_id));
  freed = frees;
  gpu->unref(gpu, 4); gpu->unref(gpu, 5);
  CHECK(frees == freed + 1 + 1100);
  gpu->unref(gpu, 6); gpu->unref(gpu, 1); gpu->unref(gpu, 11);
  gpu->ctx_destroy(gpu, 1);
  gpu->ctx_destroy(gpu, 2);
  for (unsigned i = 0; i < nobjects; i++) if (!objects[i].vbo && getenv("TEST_VERBOSE")) printf("  left: id %u size 0x%llx\n", objects[i].id, (unsigned long long)objects[i].size);
  CHECK(nobjects == 1 && objects[0].vbo);                                      // only the VBO is left
  return 0;
}

// ---- the free of a BO of address chunks ---------------------------------------------------------------------------------
// One BIND_RANGES, one entry per (place the BO was bound at, run), naming the children: a BO bound since over part of the place keeps its
// own ranges; a BO moved with GEM_SET_IOVA has both places unbound; nothing is unbound for a bind that never happened; a failed targeted
// unbind falls back to the per-chunk whole-slice way; DRM2KGSL_UNBIND_BY_SLICE=1 is that old way (one ioctl per run).
static int free_targeted(void)
{
  setenv("DRM2KGSL_STITCH_MIN_RUNS", "0", 1);
  CHECK(xh_gpu3d_pages_mode("addr") && renderer());
  context c;
  CHECK(context_open(&c, 1, 1));
  // A: three runs. B: one run bound over the middle of A's place (A's ranges there are cut, as KGSL does).
  xh_gpu_entry a_seg[3] = { { .addr = RAM_PHYS + (1u << 20), .length = 0x3000 }, { .addr = RAM_PHYS + (4u << 20), .length = 0x3000 }, { .addr = RAM_PHYS + (6u << 20), .length = 0x1000 } };
  uint64_t a_iova = c.slice + (16u << 20);
  unsigned base = nbinds;
  CHECK(guest_buffer(&c, 2, 1, a_iova, 0x7000, a_seg, 3) == 0);
  uint32_t a_child[3] = { binds[base].child, binds[base + 1].child, binds[base + 2].child };
  xh_gpu_entry b_seg = { .addr = RAM_PHYS + (8u << 20), .length = 0x4000 };
  base = nbinds;
  CHECK(guest_buffer(&c, 3, 2, a_iova + 0x1000, 0x4000, &b_seg, 1) == 0);
  const uint32_t b_child = binds[base].child;
  CHECK(live_bytes(a_child[0]) + live_bytes(a_child[1]) + live_bytes(a_child[2]) == 0x7000 - 0x4000 && live_bytes(b_child) == 0x4000);
  unsigned ioctls = bind_ioctls, calls = unbind_calls, entries = unbind_entries;
  gpu->unref(gpu, 2);
  CHECK(bind_ioctls == ioctls + 1 && unbind_calls == calls + 1 && unbind_entries == entries + 3);        // one ioctl, one entry per (place, run)
  CHECK(live_ranges(a_child[0]) + live_ranges(a_child[1]) + live_ranges(a_child[2]) == 0);               // none of A's is left
  CHECK(live_ranges(b_child) == 1 && live_bytes(b_child) == 0x4000);                                      // B kept its own

  // C: two runs, moved with GEM_SET_IOVA to a second place: both places go
  xh_gpu_entry c_seg[2] = { { .addr = RAM_PHYS + (10u << 20), .length = 0x2000 }, { .addr = RAM_PHYS + (12u << 20), .length = 0x2000 } };
  base = nbinds;
  CHECK(guest_buffer(&c, 4, 3, c.slice + (32u << 20), 0x4000, c_seg, 2) == 0);
  uint32_t c_child[2] = { binds[base].child, binds[base + 1].child };
  struct { ccmd_req hdr; uint64_t iova; uint32_t res_id, pad; } __attribute__((packed, aligned(4))) set = { .hdr.cmd = 4, .iova = c.slice + (48u << 20), .res_id = 4 };
  CHECK(ccmd(&c, &set, sizeof set) == 0 && c.shmem->async_error == 0);
  CHECK(live_bytes(c_child[0]) == 0x4000 && live_bytes(c_child[1]) == 0x4000);                            // 2 places x 2 runs
  set.iova = 0;                                                                                            // SET_IOVA 0 clears the iova only
  CHECK(ccmd(&c, &set, sizeof set) == 0);
  ioctls = bind_ioctls; calls = unbind_calls; entries = unbind_entries;
  gpu->unref(gpu, 4);
  CHECK(bind_ioctls == ioctls + 1 && unbind_calls == calls + 1 && unbind_entries == entries + 4);
  CHECK(live_ranges(c_child[0]) + live_ranges(c_child[1]) == 0);

  // a bind that never happened (iova outside the slice): nothing is unbound at the free that follows the failure
  unsigned objs = nobjects;
  ioctls = bind_ioctls;
  CHECK(guest_buffer(&c, 5, 4, 0x1000, 0x4000, &b_seg, 1) != 0 && nobjects == objs && bind_ioctls == ioctls);

  // the targeted unbind fails: the per-chunk whole-slice unbind runs after it, and nothing stays bound
  xh_gpu_entry d_seg[3] = { { .addr = RAM_PHYS + (14u << 20), .length = 0x1000 }, { .addr = RAM_PHYS + (15u << 20), .length = 0x1000 }, { .addr = RAM_PHYS + (16u << 20), .length = 0x1000 } };
  base = nbinds;
  CHECK(guest_buffer(&c, 6, 5, c.slice + (64u << 20), 0x3000, d_seg, 3) == 0);
  uint32_t d_child[3] = { binds[base].child, binds[base + 1].child, binds[base + 2].child };
  ioctls = bind_ioctls;
  fail_unbind = true;
  last_error[0] = 0;
  gpu->unref(gpu, 6);
  CHECK(bind_ioctls == ioctls + 1 + 3 && strstr(last_error, "targeted unbind") && live_ranges(d_child[0]) + live_ranges(d_child[1]) + live_ranges(d_child[2]) == 0);

  gpu->unref(gpu, 3);
  gpu->unref(gpu, 1);
  gpu->ctx_destroy(gpu, 1);
  CHECK(live_ranges(b_child) == 0 && nobjects == 1 && objects[0].vbo);
  return 0;
}

static int free_by_slice(void)
{
  setenv("DRM2KGSL_STITCH_MIN_RUNS", "0", 1);
  setenv("DRM2KGSL_UNBIND_BY_SLICE", "1", 1);
  CHECK(xh_gpu3d_pages_mode("addr") && renderer());
  context c;
  CHECK(context_open(&c, 1, 1));
  xh_gpu_entry a_seg[3] = { { .addr = RAM_PHYS + (1u << 20), .length = 0x3000 }, { .addr = RAM_PHYS + (4u << 20), .length = 0x3000 }, { .addr = RAM_PHYS + (6u << 20), .length = 0x1000 } };
  unsigned base = nbinds;
  CHECK(guest_buffer(&c, 2, 1, c.slice + (16u << 20), 0x7000, a_seg, 3) == 0);
  uint32_t child[3] = { binds[base].child, binds[base + 1].child, binds[base + 2].child };
  unsigned ioctls = bind_ioctls, entries = unbind_entries;
  base = nbinds;
  gpu->unref(gpu, 2);
  CHECK(bind_ioctls == ioctls + 3 && unbind_entries == entries + 3);                // the old count: one ioctl per run
  for (unsigned i = base; i < nbinds; i++) CHECK(binds[i].op == KGSL_GPUMEM_RANGE_OP_UNBIND && binds[i].length > (1u << 20));   // each over the whole slice
  CHECK(live_ranges(child[0]) + live_ranges(child[1]) + live_ranges(child[2]) == 0);
  gpu->unref(gpu, 1);
  gpu->ctx_destroy(gpu, 1);
  CHECK(nobjects == 1 && objects[0].vbo);
  return 0;
}


// ---- a BO of address runs as ONE KGSL object (patch 0007) ---------------------------------------------------------------
// The mappings of the RAM memfd: a stitched view is one per run (plus the PROT_NONE span around them), so a view left behind shows here.
// (All of /proc/self/maps is no count for this: the address sanitizer's allocator maps and splits regions of its own all the time.)
static unsigned count_maps(void)
{
  unsigned n = 0;
  char line[512];
  FILE *f = fopen("/proc/self/maps", "r");
  while (fgets(line, sizeof line, f)) n += strstr(line, "test-ram") != NULL;
  fclose(f);
  return n;
}

static int stitched(void)
{
  unsetenv("DRM2KGSL_STITCH_MIN_RUNS");                                    // the default: from 2 runs
  CHECK(xh_gpu3d_pages_mode("addr") && renderer());
  context c, d;
  CHECK(context_open(&c, 1, 1));
  const uint32_t vbo = objects[0].id;
  addr_imports = 0;
  uint64_t s[6];
  xh_gpu3d_stitch_stats(s);
  CHECK(s[0] == 0 && s[1] == 0 && s[2] == 0);

  // three runs (as the by-address scenario): one import of the total, one bind entry, the view unmapped again
  xh_gpu_entry seg[4] = { { .addr = RAM_PHYS + (1u << 20), .length = 0x2000 }, { .addr = RAM_PHYS + (1u << 20) + 0x2000, .length = 0x1000 },
                          { .addr = RAM_PHYS + (4u << 20), .length = 0x3000 }, { .addr = RAM_PHYS + (1u << 19), .length = 0x1000 } };
  uint64_t iova = c.slice + (16u << 20);
  unsigned before = imports, base = nbinds, calls = bind_calls, maps = count_maps(), si = stitch_imports;
  CHECK(guest_buffer(&c, 2, 1, iova, 0x7000, seg, 4) == 0);
  CHECK(imports == before + 1 && addr_imports == 1 && stitch_imports == si + 1 && dmabuf_imports == 0);
  CHECK(nbinds == base + 1 && bind_calls == calls + 1 && binds[base].vbo == vbo && binds[base].op == KGSL_GPUMEM_RANGE_OP_BIND &&
        binds[base].target == iova - va_start && binds[base].length == 0x7000 && binds[base].child_offset == 0);
  const uint32_t one = binds[base].child;
  object *o = object_find(one);
  CHECK(o && o->size == 0x7000);
  CHECK(count_maps() == maps);                                              // the view is unmapped again
  xh_gpu3d_stitch_stats(s);
  CHECK(s[0] == 1 && s[1] == 3 && s[2] == 0 && s[3] + s[4] + s[5] > 0);

  // the CPU view still maps the RAM memfd at the runs: an upload across the end of the first run and the start of the second
  uint8_t pattern[32];
  for (unsigned i = 0; i < sizeof pattern; i++) pattern[i] = (uint8_t)(0xa0 + i);
  CHECK(upload(&c, 2, 0x2ff0, pattern, sizeof pattern) == 0 && c.shmem->async_error == 0);
  CHECK(!memcmp(ram + (1u << 20) + 0x2ff0, pattern, 16) && !memcmp(ram + (4u << 20), pattern + 16, 16));
  // a single run is not stitched (below the threshold of 2)
  xh_gpu_entry single = { .addr = RAM_PHYS + (2u << 20), .length = 0x4000 };
  before = imports; si = stitch_imports;
  CHECK(guest_buffer(&c, 3, 2, c.slice + (32u << 20), 0x4000, &single, 1) == 0 && imports == before + 1 && stitch_imports == si);

  // a second context attaches: one more import of its own (its view is gone after it), bound as one range
  CHECK(context_open(&d, 2, 11) && d.slice != c.slice);
  before = imports; base = nbinds; si = stitch_imports; maps = count_maps();
  CHECK(gpu->attach(gpu, 2, 2, true) == 0 && imports == before + 1 && stitch_imports == si + 1 && nbinds == base && count_maps() == maps);
  CHECK(gpu->attach(gpu, 2, 2, true) == 0 && imports == before + 1);          // once
  struct { ccmd_req hdr; uint64_t iova; uint32_t res_id, pad; } __attribute__((packed, aligned(4))) set = { .hdr.cmd = 4, .iova = d.slice + (64u << 20), .res_id = 2 };
  calls = bind_calls;
  CHECK(ccmd(&d, &set, sizeof set) == 0 && d.shmem->async_error == 0);
  CHECK(nbinds == base + 1 && bind_calls == calls + 1 && binds[base].target == d.slice + (64u << 20) - va_start && binds[base].length == 0x7000 && binds[base].child != one);
  pattern[0] = 0x5a;
  CHECK(upload(&d, 2, 0x10, pattern, 1) == 0 && ram[(1u << 20) + 0x10] == 0x5a);
  CHECK(dmabuf_imports == 0);

  // a bind that fails (iova outside the slice) after a stitched import: the one object is freed once, nothing stays
  unsigned live = nobjects, freed = frees;
  maps = count_maps();
  xh_gpu_entry bad[2] = { { .addr = RAM_PHYS + (20u << 20), .length = 0x1000 }, { .addr = RAM_PHYS + (22u << 20), .length = 0x1000 } };
  CHECK(guest_buffer(&c, 9, 8, 0x1000, 0x2000, bad, 2) != 0 && nobjects == live && frees == freed + 1 && count_maps() == maps);
  // segments that hold less than the blob: refused before any import
  before = imports;
  CHECK(guest_buffer(&c, 10, 9, c.slice + (800u << 20), 0x9000, bad, 2) != 0 && imports == before && nobjects == live);

  // the free: ONE BIND_RANGES with one UNBIND entry naming the one object (exactly the bound range), then one GPUOBJ_FREE (the second context's copy too)
  live = nobjects; base = nbinds;
  freed = frees;
  unsigned ioctls = bind_ioctls, entries = unbind_entries;
  gpu->unref(gpu, 2);
  CHECK(frees == freed + 2 && nobjects == live - 2 && bind_ioctls == ioctls + 1 && unbind_entries == entries + 1);
  unsigned unbound = 0;
  for (unsigned i = base; i < nbinds; i++) if (binds[i].op == KGSL_GPUMEM_RANGE_OP_UNBIND) { unbound++; CHECK(binds[i].child == one && binds[i].length == 0x7000 && binds[i].target == iova - va_start); }
  CHECK(unbound == 1 && live_ranges(one) == 0 && !object_find(one));

  // a BO moved with GEM_SET_IOVA to a second place: both places are unbound, in one call
  xh_gpu_entry c_seg[2] = { { .addr = RAM_PHYS + (10u << 20), .length = 0x2000 }, { .addr = RAM_PHYS + (12u << 20), .length = 0x2000 } };
  base = nbinds;
  CHECK(guest_buffer(&c, 4, 3, c.slice + (32u << 20) + (16u << 20), 0x4000, c_seg, 2) == 0);
  const uint32_t moved = binds[base].child;
  CHECK(nbinds == base + 1 && binds[base].length == 0x4000);
  set = (__typeof__(set)){ .hdr.cmd = 4, .iova = c.slice + (48u << 20) + (16u << 20), .res_id = 4 };
  CHECK(ccmd(&c, &set, sizeof set) == 0 && c.shmem->async_error == 0);
  CHECK(live_ranges(moved) == 2 && live_bytes(moved) == 0x8000);
  ioctls = bind_ioctls; entries = unbind_entries; freed = frees;
  gpu->unref(gpu, 4);
  CHECK(bind_ioctls == ioctls + 1 && unbind_entries == entries + 2 && frees == freed + 1 && live_ranges(moved) == 0);

  // the targeted unbind fails: the whole-slice unbind of the one object follows it, and nothing stays bound
  xh_gpu_entry d_seg[3] = { { .addr = RAM_PHYS + (14u << 20), .length = 0x1000 }, { .addr = RAM_PHYS + (15u << 20), .length = 0x1000 }, { .addr = RAM_PHYS + (16u << 20), .length = 0x1000 } };
  base = nbinds;
  CHECK(guest_buffer(&c, 6, 5, c.slice + (64u << 20), 0x3000, d_seg, 3) == 0);
  const uint32_t failing = binds[base].child;
  ioctls = bind_ioctls; freed = frees;
  fail_unbind = true;
  last_error[0] = 0;
  gpu->unref(gpu, 6);
  CHECK(bind_ioctls == ioctls + 2 && strstr(last_error, "targeted unbind") && live_ranges(failing) == 0 && frees == freed + 1);

  xh_gpu3d_stitch_stats(s);
  CHECK(s[0] == 5 && s[1] == 3 + 3 + 2 + 3 + 2 && s[2] == 0);                // the first, its copy in ctx 2, the refused-bind one, the moved one, the failing one
  gpu->unref(gpu, 3); gpu->unref(gpu, 1); gpu->unref(gpu, 11);
  gpu->ctx_destroy(gpu, 1);
  gpu->ctx_destroy(gpu, 2);
  CHECK(nobjects == 1 && objects[0].vbo);
  return 0;
}

static int stitched_threshold(void)
{
  setenv("DRM2KGSL_STITCH_MIN_RUNS", "4", 1);
  CHECK(xh_gpu3d_pages_mode("addr") && renderer());
  context c;
  CHECK(context_open(&c, 1, 1));
  uint64_t s[6];
  // three runs: below 4, one object per run
  xh_gpu_entry three[3] = { { .addr = RAM_PHYS + (1u << 20), .length = 0x1000 }, { .addr = RAM_PHYS + (3u << 20), .length = 0x1000 }, { .addr = RAM_PHYS + (5u << 20), .length = 0x1000 } };
  unsigned before = imports, base = nbinds, si = stitch_imports, live = nobjects, freed = frees, entries = unbind_entries;
  CHECK(guest_buffer(&c, 2, 1, c.slice + (16u << 20), 0x3000, three, 3) == 0);
  CHECK(imports == before + 3 && nbinds == base + 3 && stitch_imports == si);
  gpu->unref(gpu, 2);
  CHECK(frees == freed + 3 && unbind_entries == entries + 3 && nobjects == live);
  // four runs: stitched
  xh_gpu_entry four[4] = { { .addr = RAM_PHYS + (1u << 20), .length = 0x1000 }, { .addr = RAM_PHYS + (3u << 20), .length = 0x1000 },
                           { .addr = RAM_PHYS + (5u << 20), .length = 0x1000 }, { .addr = RAM_PHYS + (7u << 20), .length = 0x1000 } };
  before = imports; base = nbinds; freed = frees; entries = unbind_entries;
  CHECK(guest_buffer(&c, 3, 2, c.slice + (16u << 20), 0x4000, four, 4) == 0);
  CHECK(imports == before + 1 && nbinds == base + 1 && stitch_imports == si + 1);
  gpu->unref(gpu, 3);
  CHECK(frees == freed + 1 && unbind_entries == entries + 1 && nobjects == live);
  xh_gpu3d_stitch_stats(s);
  CHECK(s[0] == 1 && s[1] == 4 && s[2] == 0);
  gpu->unref(gpu, 1);
  gpu->ctx_destroy(gpu, 1);
  CHECK(nobjects == 1 && objects[0].vbo);
  return 0;
}

// The stitched import is refused (the mapping limit, a kernel that will not): the runs go one by one, nothing leaks, the failure is counted and logged once.
static int stitched_failure(void)
{
  unsetenv("DRM2KGSL_STITCH_MIN_RUNS");
  CHECK(xh_gpu3d_pages_mode("addr") && renderer());
  context c;
  CHECK(context_open(&c, 1, 1));
  uint64_t s[6];
  xh_gpu_entry three[3] = { { .addr = RAM_PHYS + (1u << 20), .length = 0x1000 }, { .addr = RAM_PHYS + (3u << 20), .length = 0x1000 }, { .addr = RAM_PHYS + (5u << 20), .length = 0x1000 } };
  unsigned before = imports, base = nbinds, live = nobjects, freed = frees, maps = count_maps();
  fail_stitch = true;
  last_error[0] = 0;
  CHECK(guest_buffer(&c, 2, 1, c.slice + (16u << 20), 0x3000, three, 3) == 0);
  CHECK(imports == before + 3 && nbinds == base + 3 && stitch_imports == 0 && strstr(last_error, "stitched import of 3 runs failed") && count_maps() == maps);
  xh_gpu3d_stitch_stats(s);
  CHECK(s[0] == 0 && s[2] == 1);
  gpu->unref(gpu, 2);
  CHECK(frees == freed + 3 && nobjects == live);
  // a second failure counts again and does not log again
  fail_stitch = true;
  last_error[0] = 0;
  CHECK(guest_buffer(&c, 3, 2, c.slice + (16u << 20), 0x3000, three, 3) == 0 && !last_error[0]);
  xh_gpu3d_stitch_stats(s);
  CHECK(s[0] == 0 && s[2] == 2);
  gpu->unref(gpu, 3);
  CHECK(nobjects == live);
  // and the next one stitches
  CHECK(guest_buffer(&c, 4, 3, c.slice + (16u << 20), 0x3000, three, 3) == 0 && stitch_imports == 1);
  xh_gpu3d_stitch_stats(s);
  CHECK(s[0] == 1 && s[1] == 3 && s[2] == 2);
  gpu->unref(gpu, 4);
  gpu->unref(gpu, 1);
  gpu->ctx_destroy(gpu, 1);
  CHECK(nobjects == 1 && objects[0].vbo);
  return 0;
}

// DRM2KGSL_UNBIND_BY_SLICE=1 with a stitched BO: one whole-slice unbind of the one object.
static int stitched_by_slice(void)
{
  unsetenv("DRM2KGSL_STITCH_MIN_RUNS");
  setenv("DRM2KGSL_UNBIND_BY_SLICE", "1", 1);
  CHECK(xh_gpu3d_pages_mode("addr") && renderer());
  context c;
  CHECK(context_open(&c, 1, 1));
  xh_gpu_entry a_seg[3] = { { .addr = RAM_PHYS + (1u << 20), .length = 0x3000 }, { .addr = RAM_PHYS + (4u << 20), .length = 0x3000 }, { .addr = RAM_PHYS + (6u << 20), .length = 0x1000 } };
  unsigned base = nbinds;
  CHECK(guest_buffer(&c, 2, 1, c.slice + (16u << 20), 0x7000, a_seg, 3) == 0 && stitch_imports == 1);
  const uint32_t one = binds[base].child;
  unsigned ioctls = bind_ioctls, entries = unbind_entries, freed = frees;
  base = nbinds;
  gpu->unref(gpu, 2);
  CHECK(bind_ioctls == ioctls + 1 && unbind_entries == entries + 1 && frees == freed + 1);
  CHECK(nbinds == base + 1 && binds[base].op == KGSL_GPUMEM_RANGE_OP_UNBIND && binds[base].child == one && binds[base].length > (1u << 20));
  CHECK(live_ranges(one) == 0);
  gpu->unref(gpu, 1);
  gpu->ctx_destroy(gpu, 1);
  CHECK(nobjects == 1 && objects[0].vbo);
  return 0;
}

// ---- the objects of freed stitched blobs kept for the next blob of the same pages (patch 0010, DRM2KGSL_BLOB_CACHE_RUNS) -------------------------
// A freed BO's object is unbound and kept; a blob made of the same runs gets it back, bound wherever it lives now, with nothing mapped or imported.
// A punch over its pages (xh_gpu3d_ram_discarded: offsets of the RAM memfd) drops it; a punch while the blob lived keeps it from being kept; the budget
// evicts the oldest; a context's end frees its objects.
static int blob_cache(void)
{
  unsetenv("DRM2KGSL_STITCH_MIN_RUNS");
  setenv("DRM2KGSL_BLOB_CACHE_RUNS", "7", 1);
  CHECK(xh_gpu3d_pages_mode("addr") && renderer());
  context c, d;
  CHECK(context_open(&c, 1, 1));
  uint64_t s[16];
  xh_gpu3d_blobcache_stats(s);
  CHECK(s[0] == 0 && s[12] == 0 && s[13] == 0);
  xh_gpu_entry a_seg[3] = { { .addr = RAM_PHYS + (1u << 20), .length = 0x3000 }, { .addr = RAM_PHYS + (4u << 20), .length = 0x3000 }, { .addr = RAM_PHYS + (6u << 20), .length = 0x1000 } };
  xh_gpu_entry b_seg[3] = { { .addr = RAM_PHYS + (8u << 20), .length = 0x1000 }, { .addr = RAM_PHYS + (10u << 20), .length = 0x2000 }, { .addr = RAM_PHYS + (12u << 20), .length = 0x1000 } };
  const uint64_t first = c.slice + (16u << 20), second = c.slice + (32u << 20);

  // made, freed: the object is unbound and kept, not freed
  unsigned base = nbinds;
  CHECK(guest_buffer(&c, 2, 1, first, 0x7000, a_seg, 3) == 0);
  const uint32_t one = binds[base].child;
  unsigned live = nobjects, freed = frees, before = imports, entries = unbind_entries;
  gpu->unref(gpu, 2);
  CHECK(unbind_entries == entries + 1 && live_ranges(one) == 0 && frees == freed && nobjects == live && object_find(one));
  xh_gpu3d_blobcache_stats(s);
  CHECK(s[0] == 1 && s[12] == 1 && s[13] == 1 && s[14] == 3 && s[15] == 0x7000);

  // the same pages again, at another GPU address: the kept object, bound there; nothing imported, nothing mapped
  unsigned maps = count_maps();
  base = nbinds;
  CHECK(guest_buffer(&c, 3, 2, second, 0x7000, a_seg, 3) == 0);
  CHECK(imports == before && nobjects == live && nbinds == base + 1 && binds[base].child == one && binds[base].op == KGSL_GPUMEM_RANGE_OP_BIND);
  CHECK(binds[base].target == second - va_start && binds[base].length == 0x7000 && live_ranges(one) == 1 && count_maps() == maps);
  xh_gpu3d_blobcache_stats(s);
  CHECK(s[0] == 2 && s[1] == 1 && s[2] == 3 && s[5] == 1 && s[6] == 3 && s[7] == 1 && s[8] == 1 && s[13] == 0 && s[14] == 0);
  uint8_t pattern[32];                       // the CPU view is the same pages: an upload across the first two runs lands in the RAM
  for (unsigned i = 0; i < sizeof pattern; i++) pattern[i] = (uint8_t)(0x30 + i);
  CHECK(upload(&c, 3, 0x2ff0, pattern, sizeof pattern) == 0 && c.shmem->async_error == 0);
  CHECK(!memcmp(ram + (1u << 20) + 0x2ff0, pattern, 16) && !memcmp(ram + (4u << 20), pattern + 16, 16));

  // freed again, then the guest gives a page of the second run back: the kept object goes at once
  gpu->unref(gpu, 3);
  xh_gpu3d_blobcache_stats(s);
  CHECK(s[12] == 2 && s[13] == 1 && object_find(one));
  freed = frees;
  xh_gpu3d_ram_discarded((4u << 20) + 0x1000, 0x1000);
  CHECK(frees == freed + 1 && nobjects == live - 1 && !object_find(one));
  xh_gpu3d_blobcache_stats(s);
  CHECK(s[10] == 1 && s[13] == 0 && s[14] == 0 && s[15] == 0);

  // the next blob over those pages imports a fresh object (and is kept again); a punch elsewhere leaves it
  before = imports; base = nbinds;
  CHECK(guest_buffer(&c, 4, 3, first, 0x7000, a_seg, 3) == 0 && imports == before + 1);
  const uint32_t two = binds[base].child;
  gpu->unref(gpu, 4);
  xh_gpu3d_ram_discarded(9u << 20, 0x4000);
  xh_gpu3d_ram_discarded((4u << 20) + 0x3000, 0x1000);                       // just past the second run
  xh_gpu3d_ram_discarded((1u << 20) - 0x1000, 0x1000);                       // just before the first
  xh_gpu3d_blobcache_stats(s);
  CHECK(s[10] == 1 && s[13] == 1 && object_find(two));

  // a punch while the blob lives (the guest gave the pages back before the unref was seen): its object pins old pages, so it is not kept
  base = nbinds; before = imports;
  CHECK(guest_buffer(&c, 5, 4, second, 0x7000, a_seg, 3) == 0 && imports == before && binds[base].child == two);
  xh_gpu3d_ram_discarded((1u << 20) + 0x2000, 0x1000);
  freed = frees; live = nobjects;
  gpu->unref(gpu, 5);
  CHECK(frees == freed + 1 && nobjects == live - 1 && !object_find(two));
  xh_gpu3d_blobcache_stats(s);
  CHECK(s[11] == 1 && s[13] == 0 && s[5] == 2);

  // another context never gets this context's objects (a KGSL object belongs to one fd)
  CHECK(context_open(&d, 2, 11));
  before = imports; live = nobjects;
  CHECK(guest_buffer(&d, 6, 5, d.slice + (16u << 20), 0x7000, a_seg, 3) == 0 && imports == before + 1);
  gpu->unref(gpu, 6);                                                         // kept: d's
  CHECK(guest_buffer(&c, 7, 6, first, 0x7000, a_seg, 3) == 0 && imports == before + 2);
  gpu->unref(gpu, 7);                                                         // kept: c's
  xh_gpu3d_blobcache_stats(s);
  CHECK(s[13] == 2 && s[14] == 6 && s[5] == 2 && s[7] == 4);

  // over the budget (7 runs): the oldest kept object goes, through its own context's fd
  freed = frees; live = nobjects;
  CHECK(guest_buffer(&c, 8, 7, second, 0x4000, b_seg, 3) == 0);
  gpu->unref(gpu, 8);
  xh_gpu3d_blobcache_stats(s);
  CHECK(s[9] == 1 && frees == freed + 1 && nobjects == live && s[13] == 2 && s[14] == 6);

  // a context's end frees what it kept
  freed = frees;
  gpu->ctx_destroy(gpu, 2);
  CHECK(frees == freed);                                                      // d's object was the one evicted
  gpu->ctx_destroy(gpu, 1);
  CHECK(frees == freed + 2 && nobjects == 1 && objects[0].vbo);
  xh_gpu3d_blobcache_stats(s);
  CHECK(s[13] == 0 && s[14] == 0 && s[15] == 0);
  return 0;
}

// Off (the default): nothing is kept, and a create over the pages of a blob freed just before is only counted.
static int blob_cache_off(void)
{
  unsetenv("DRM2KGSL_STITCH_MIN_RUNS");
  unsetenv("DRM2KGSL_BLOB_CACHE_RUNS");
  CHECK(xh_gpu3d_pages_mode("addr") && renderer());
  context c;
  CHECK(context_open(&c, 1, 1));
  xh_gpu_entry a_seg[3] = { { .addr = RAM_PHYS + (1u << 20), .length = 0x3000 }, { .addr = RAM_PHYS + (4u << 20), .length = 0x3000 }, { .addr = RAM_PHYS + (6u << 20), .length = 0x1000 } };
  uint64_t s[16];
  CHECK(guest_buffer(&c, 2, 1, c.slice + (16u << 20), 0x7000, a_seg, 3) == 0);
  unsigned live = nobjects, freed = frees, before = imports;
  gpu->unref(gpu, 2);
  CHECK(frees == freed + 1 && nobjects == live - 1);
  CHECK(guest_buffer(&c, 3, 2, c.slice + (16u << 20), 0x7000, a_seg, 3) == 0 && imports == before + 1);
  xh_gpu3d_blobcache_stats(s);
  CHECK(s[0] == 2 && s[1] == 1 && s[2] == 3 && s[3] + s[4] > 0 && s[5] == 0 && s[7] == 0 && s[12] == 0 && s[13] == 0);
  xh_gpu3d_ram_discarded(1u << 20, 0x1000);                                  // nothing to drop, nothing recorded
  gpu->unref(gpu, 3);
  CHECK(frees == freed + 2);
  gpu->ctx_destroy(gpu, 1);
  CHECK(nobjects == 1 && objects[0].vbo);
  return 0;
}

// An object whose unbind did not happen is not kept: the targeted unbind failing (the whole-slice one follows), and DRM2KGSL_UNBIND_BY_SLICE=1.
static int blob_cache_unbound_only(void)
{
  unsetenv("DRM2KGSL_STITCH_MIN_RUNS");
  setenv("DRM2KGSL_BLOB_CACHE_RUNS", "100", 1);
  CHECK(xh_gpu3d_pages_mode("addr") && renderer());
  context c;
  CHECK(context_open(&c, 1, 1));
  xh_gpu_entry a_seg[3] = { { .addr = RAM_PHYS + (1u << 20), .length = 0x3000 }, { .addr = RAM_PHYS + (4u << 20), .length = 0x3000 }, { .addr = RAM_PHYS + (6u << 20), .length = 0x1000 } };
  uint64_t s[16];
  unsigned base = nbinds;
  CHECK(guest_buffer(&c, 2, 1, c.slice + (16u << 20), 0x7000, a_seg, 3) == 0);
  const uint32_t one = binds[base].child;
  unsigned freed = frees, ioctls = bind_ioctls, before;
  fail_unbind = true;
  last_error[0] = 0;
  gpu->unref(gpu, 2);
  CHECK(bind_ioctls == ioctls + 2 && strstr(last_error, "targeted unbind") && live_ranges(one) == 0 && frees == freed + 1);
  xh_gpu3d_blobcache_stats(s);
  CHECK(s[12] == 0 && s[13] == 0 && s[11] == 0);                              // not offered for keeping at all
  // a bind that fails (iova outside the slice): the object was never bound, so it goes to the cache, and the next blob of those pages gets it
  unsigned live = nobjects;
  before = imports;
  CHECK(guest_buffer(&c, 3, 2, 0x1000, 0x7000, a_seg, 3) != 0 && imports == before + 1 && nobjects == live + 1);
  xh_gpu3d_blobcache_stats(s);
  CHECK(s[12] == 1 && s[13] == 1);
  CHECK(guest_buffer(&c, 4, 3, c.slice + (16u << 20), 0x7000, a_seg, 3) == 0 && imports == before + 1 && nobjects == live + 1);
  gpu->unref(gpu, 4);
  gpu->ctx_destroy(gpu, 1);
  CHECK(nobjects == 1 && objects[0].vbo);
  return 0;
}

// ---- blobs bound from kept chunk objects (patch 0008, DRM2KGSL_CHUNK_KB) ---------------------------------------------------------
// The RAM memfd is cut into chunks of U bytes, each ONE KGSL object imported by address; a blob binds pieces of them (child_offset) in one
// call and unbinds them in one call (child_offset 0, naming the child), and the objects stay for the next blob over the same pages. A punch of
// the RAM (xh_gpu3d_ram_discarded) drops the objects over it: freed now, or retired while bound and freed by the last unbind.
#define MIB (1ull << 20)
static void chunk_env(unsigned kb, int keep_mb)
{
  char n[16];
  snprintf(n, sizeof n, "%u", kb);
  setenv("DRM2KGSL_CHUNK_KB", n, 1);
  if (keep_mb >= 0) { snprintf(n, sizeof n, "%d", keep_mb); setenv("DRM2KGSL_CHUNK_KEEP_MB", n, 1); }
}

// `n` separate pages, `stride` bytes apart from RAM offset `at`, `shift` bytes further
static void scatter(xh_gpu_entry *seg, unsigned n, uint64_t at, uint64_t stride, uint64_t shift)
{
  for (unsigned i = 0; i < n; i++) seg[i] = (xh_gpu_entry){ .addr = RAM_PHYS + at + i * stride + shift, .length = 4096 };
}

static unsigned distinct_chunks(const xh_gpu_entry *seg, unsigned n, uint64_t chunk)      // of ascending pages
{
  unsigned k = 0;
  uint64_t last = ~0ull;
  for (unsigned i = 0; i < n; i++) { uint64_t c = (seg[i].addr - RAM_PHYS) / chunk; k += c != last; last = c; }
  return k;
}

// Every page of the BO that the entries since `base` bound at `iova` made, once, is where it should be: the chunk object's RAM address + child_offset
// is the RAM address of that page of the BO (the arithmetic of the run table, not a trust in the bookkeeping).
static bool bound_right(unsigned base, uint64_t iova, const xh_gpu_entry *seg, unsigned nseg, uint64_t bytes)
{
  const unsigned pages = (unsigned)(bytes / 4096);
  uint64_t *want = calloc(pages, sizeof *want);
  unsigned *seen = calloc(pages, sizeof *seen);
  bool ok = want && seen;
  for (unsigned k = 0, i = 0; ok && i < nseg; i++)
    for (uint64_t off = 0; off < seg[i].length && k < pages; off += 4096) want[k++] = seg[i].addr - RAM_PHYS + off;
  for (unsigned i = base; ok && i < nbinds; i++) {
    if (binds[i].op != KGSL_GPUMEM_RANGE_OP_BIND) continue;
    object *o = object_find(binds[i].child);
    ok = o && o->addr && !((binds[i].target | binds[i].length | binds[i].child_offset) & 0xfff);
    for (uint64_t off = 0; ok && off < binds[i].length; off += 4096) {
      uint64_t k = (binds[i].target - (iova - va_start) + off) / 4096;
      ok = k < pages && !seen[k]++ && o->addr + binds[i].child_offset + off == (uintptr_t)ram + want[k];
    }
  }
  for (unsigned k = 0; ok && k < pages; k++) ok = seen[k] == 1;
  free(want);
  free(seen);
  return ok;
}

static uint64_t total_live_bytes(void) { uint64_t n = 0; for (unsigned i = 0; i < nobjects; i++) n += live_bytes(objects[i].id); return n; }
static object *object_at(uint64_t addr) { for (unsigned i = 0; i < nobjects; i++) if (objects[i].addr == addr) return &objects[i]; return NULL; }

static int chunk_ways(uint64_t U)
{
  chunk_env((unsigned)(U >> 10), -1);
  CHECK(xh_gpu3d_pages_mode("addr") && renderer());
  CHECK(strstr(start_line, "blobs bound from kept objects of"));
  context c, d;
  CHECK(context_open(&c, 1, 1));
  const uint64_t AREG = 16 * MIB, bytes = 40 * 4096;
  static xh_gpu_entry A[40];
  scatter(A, 40, AREG, 8192, 0);
  const unsigned nA = distinct_chunks(A, 40, U);
  const uint64_t iova_a = c.slice + (16u << 20), iova_b = c.slice + (32u << 20), iova_c = c.slice + (48u << 20);
  uint64_t s[11];
  xh_gpu3d_chunk_stats(s);
  CHECK(!s[0] && !s[1] && !s[2] && !s[3] && !s[5]);

  // a scattered blob: 40 pieces, the chunks it touches imported once each, one BIND_RANGES; every page where it should be
  unsigned before = imports, base = nbinds, calls = bind_calls;
  CHECK(guest_buffer(&c, 2, 1, iova_a, bytes, A, 40) == 0);
  CHECK(imports == before + nA && nbinds == base + 40 && bind_calls == calls + 1 && stitch_imports == 0 && dmabuf_imports == 0);
  CHECK(bound_right(base, iova_a, A, 40, bytes));
  uint32_t a_child[40];
  for (unsigned i = 0; i < 40 && base + i < nbinds; i++) {
    a_child[i] = binds[base + i].child;
    object *o = object_find(a_child[i]);
    CHECK(o && o->size == U && (o->addr - (uintptr_t)ram) % U == 0);
  }
  xh_gpu3d_chunk_stats(s);
  CHECK(s[0] == 1 && s[1] == 0 && s[2] == 40 && s[3] == nA && s[4] > 0 && s[5] == nA && s[6] == 0);

  // its free: ONE call of UNBIND entries (child_offset 0, the child, the range the bind made), no GPUOBJ_FREE: the objects are kept
  unsigned ioctls = bind_ioctls, entries = unbind_entries, freed = frees, live = nobjects;
  base = nbinds;
  gpu->unref(gpu, 2);
  CHECK(bind_ioctls == ioctls + 1 && unbind_entries == entries + 40 && frees == freed && nobjects == live && freed_bound == 0 && nbinds == base + 40);
  for (unsigned i = 0; i < 40 && base + i < nbinds; i++)
    CHECK(binds[base + i].op == KGSL_GPUMEM_RANGE_OP_UNBIND && binds[base + i].child == a_child[i] && binds[base + i].child_offset == 0 &&
          binds[base + i].length == 4096 && binds[base + i].target == iova_a - va_start + i * 4096ull);
  CHECK(total_live_bytes() == 0);
  xh_gpu3d_chunk_stats(s);
  CHECK(s[5] == nA && s[6] == nA * U);

  // the same pages again: no import at all (and the kept bytes are bound again)
  before = imports; base = nbinds;
  CHECK(guest_buffer(&c, 3, 2, iova_b, bytes, A, 40) == 0 && imports == before && bound_right(base, iova_b, A, 40, bytes));
  const uint32_t b_first = binds[base].child;
  xh_gpu3d_chunk_stats(s);
  CHECK(s[0] == 2 && s[3] == nA && s[6] == 0);
  // two live blobs sharing chunks (C: the pages between A's): the first unref leaves the second's pieces bound
  static xh_gpu_entry C[40];
  scatter(C, 40, AREG, 8192, 4096);
  base = nbinds;
  CHECK(guest_buffer(&c, 4, 3, iova_c, bytes, C, 40) == 0 && imports == before && bound_right(base, iova_c, C, 40, bytes));
  freed = frees; entries = unbind_entries;
  gpu->unref(gpu, 3);
  CHECK(unbind_entries == entries + 40 && frees == freed && total_live_bytes() == bytes && freed_bound == 0);
  gpu->unref(gpu, 4);
  CHECK(total_live_bytes() == 0 && frees == freed);
  xh_gpu3d_chunk_stats(s);
  CHECK(s[6] == nA * U);

  // the guest gives back a page nothing is bound over: its chunk object is freed at once, and the next blob imports it again
  freed = frees; live = nobjects;
  xh_gpu3d_ram_discarded(AREG, 4096);
  CHECK(frees == freed + 1 && nobjects == live - 1);
  xh_gpu3d_chunk_stats(s);
  CHECK(s[7] == 1 && s[8] == 0 && s[5] == nA - 1 && s[6] == (nA - 1) * U);
  before = imports; base = nbinds;
  CHECK(guest_buffer(&c, 5, 4, iova_b, bytes, A, 40) == 0 && imports == before + 1 && bound_right(base, iova_b, A, 40, bytes));

  // ... and one a blob is bound over (blob 5 is live): nothing is freed, the object is retired; a new blob over that chunk gets a fresh object
  freed = frees;
  xh_gpu3d_ram_discarded(AREG + 8192, 4096);
  CHECK(frees == freed && freed_bound == 0);
  xh_gpu3d_chunk_stats(s);
  CHECK(s[7] == 1 && s[8] == 1);
  before = imports; base = nbinds;
  CHECK(guest_buffer(&c, 6, 5, iova_c, bytes, A, 40) == 0 && imports == before + 1 && bound_right(base, iova_c, A, 40, bytes));
  const uint32_t e_first = binds[base].child;
  CHECK(e_first != b_first);                                    // page 0 and page 1 share a chunk: B's object for it was retired, E has a fresh one
  object *oe = object_find(e_first);
  CHECK(oe && oe->addr == (uintptr_t)ram + (AREG / U) * U);

  // a second context attaches blob 6: its own chunk objects (its own table), bound where it says
  CHECK(context_open(&d, 2, 11) && d.slice != c.slice);
  before = imports; base = nbinds;
  CHECK(gpu->attach(gpu, 2, 6, true) == 0 && imports == before + nA && nbinds == base);
  CHECK(gpu->attach(gpu, 2, 6, true) == 0 && imports == before + nA);              // once
  struct { ccmd_req hdr; uint64_t iova; uint32_t res_id, pad; } __attribute__((packed, aligned(4))) set = { .hdr.cmd = 4, .iova = d.slice + (64u << 20), .res_id = 6 };
  CHECK(ccmd(&d, &set, sizeof set) == 0 && d.shmem->async_error == 0);
  CHECK(bound_right(base, d.slice + (64u << 20), A, 40, bytes));
  for (unsigned i = base; i < nbinds; i++) CHECK(binds[i].op != KGSL_GPUMEM_RANGE_OP_BIND || binds[i].child != e_first);
  // the retired object goes with the unref of the blob that was still bound over it
  freed = frees; entries = unbind_entries; live = nobjects;
  gpu->unref(gpu, 5);
  CHECK(unbind_entries == entries + 40 && frees == freed + 1 && nobjects == live - 1 && freed_bound == 0);
  xh_gpu3d_chunk_stats(s);
  CHECK(s[8] == 1);
  // the unref of the attached one unbinds both contexts' pieces and frees nothing
  freed = frees; entries = unbind_entries;
  gpu->unref(gpu, 6);
  CHECK(unbind_entries == entries + 80 && frees == freed && total_live_bytes() == 0 && freed_bound == 0);

  // gone with the contexts: every chunk object, and nothing left bound
  gpu->unref(gpu, 1); gpu->unref(gpu, 11);
  gpu->ctx_destroy(gpu, 1);
  gpu->ctx_destroy(gpu, 2);
  xh_gpu3d_chunk_stats(s);
  CHECK(s[5] == 0 && s[6] == 0 && freed_bound == 0 && total_live_bytes() == 0);
  CHECK(nobjects == 1 && objects[0].vbo);
  return 0;
}
static int chunk_ways_64k(void) { return chunk_ways(64u << 10); }
static int chunk_ways_16k(void) { return chunk_ways(16u << 10); }
static int chunk_ways_2m(void) { return chunk_ways(2048u << 10); }

// The keep cap (4 MiB of 2 MiB objects): the oldest unbound object goes first.
static int chunk_keep_cap(void)
{
  chunk_env(2048, 4);
  CHECK(xh_gpu3d_pages_mode("addr") && renderer());
  context c;
  CHECK(context_open(&c, 1, 1));
  static xh_gpu_entry W[4][8];
  const uint64_t U = 2 * MIB;
  uint64_t s[11];
  for (unsigned j = 0; j < 4; j++) {
    scatter(W[j], 8, (8 + 2 * j) * MIB, 8192, 0);                     // chunks 4..7
    CHECK(guest_buffer(&c, 2 + j, 1 + j, c.slice + (16u << 20) + j * MIB, 8 * 4096, W[j], 8) == 0);
  }
  unsigned freed = frees;
  gpu->unref(gpu, 2);
  gpu->unref(gpu, 3);
  CHECK(frees == freed);                                              // 4 MiB kept: not over the cap yet
  gpu->unref(gpu, 4);
  CHECK(frees == freed + 1 && !object_at((uintptr_t)ram + 8 * MIB));  // the oldest went
  gpu->unref(gpu, 5);
  CHECK(frees == freed + 2 && !object_at((uintptr_t)ram + 10 * MIB) && object_at((uintptr_t)ram + 12 * MIB) && object_at((uintptr_t)ram + 14 * MIB));
  xh_gpu3d_chunk_stats(s);
  CHECK(s[9] == 2 && s[5] == 2 && s[6] == 2 * U && freed_bound == 0);
  unsigned before = imports;
  CHECK(guest_buffer(&c, 10, 10, c.slice + (64u << 20), 8 * 4096, W[2], 8) == 0 && imports == before);          // kept: no import
  CHECK(guest_buffer(&c, 11, 11, c.slice + (80u << 20), 8 * 4096, W[0], 8) == 0 && imports == before + 1);      // evicted: imported again
  gpu->unref(gpu, 10); gpu->unref(gpu, 11); gpu->unref(gpu, 1);
  gpu->ctx_destroy(gpu, 1);
  CHECK(nobjects == 1 && objects[0].vbo && freed_bound == 0);
  return 0;
}

// An unbind that fails: no ref is dropped, nothing is freed (a chunk object must not go while a piece of it may be bound), it is counted and logged once;
// the objects are found again by the next blob, and the context's end frees them.
static int chunk_failed_unbind(void)
{
  chunk_env(64, -1);
  CHECK(xh_gpu3d_pages_mode("addr") && renderer());
  context c;
  CHECK(context_open(&c, 1, 1));
  static xh_gpu_entry F[16];
  scatter(F, 16, 16 * MIB, 8192, 0);
  const unsigned nF = distinct_chunks(F, 16, 64u << 10);
  const uint64_t iova = c.slice + (16u << 20);
  uint64_t s[11];
  CHECK(guest_buffer(&c, 2, 1, iova, 16 * 4096, F, 16) == 0);
  unsigned ioctls = bind_ioctls, freed = frees, live = nobjects;
  fail_unbind = true;
  last_error[0] = 0;
  gpu->unref(gpu, 2);
  CHECK(bind_ioctls == ioctls + 1 && frees == freed && nobjects == live && strstr(last_error, "not unbound"));
  xh_gpu3d_chunk_stats(s);
  CHECK(s[10] == 1 && s[5] == nF && s[6] == 0);
  unsigned before = imports, base = nbinds;
  CHECK(guest_buffer(&c, 3, 2, iova + (1u << 20), 16 * 4096, F, 16) == 0 && imports == before && bound_right(base, iova + (1u << 20), F, 16, 16 * 4096));
  gpu->unref(gpu, 3);
  xh_gpu3d_chunk_stats(s);
  CHECK(s[10] == 1 && s[6] == 0 && frees == freed);
  gpu->unref(gpu, 1);
  gpu->ctx_destroy(gpu, 1);
  xh_gpu3d_chunk_stats(s);
  CHECK(s[5] == 0 && nobjects == 1 && objects[0].vbo && freed_bound == 0);
  return 0;
}

// A blob of one long run goes the ordinary way (one import is cheaper than 1152 pieces), and is counted; an invalid size leaves the chunk way off.
static int chunk_fallback(void)
{
  chunk_env(64, -1);
  CHECK(xh_gpu3d_pages_mode("addr") && renderer());
  context c;
  CHECK(context_open(&c, 1, 1));
  uint64_t s[11];
  xh_gpu_entry big = { .addr = RAM_PHYS + 48 * MIB, .length = (uint32_t)(72 * MIB) };
  unsigned before = imports, base = nbinds, live = nobjects;
  CHECK(guest_buffer(&c, 2, 1, c.slice + (256u << 20), 72 * MIB, &big, 1) == 0);
  CHECK(imports == before + 1 && nbinds == base + 1 && binds[base].length == 72 * MIB && object_find(binds[base].child)->size == 72 * MIB);
  xh_gpu3d_chunk_stats(s);
  CHECK(s[0] == 0 && s[1] == 1 && s[2] == 0 && s[5] == 0);
  unsigned freed = frees, entries = unbind_entries;
  gpu->unref(gpu, 2);
  CHECK(frees == freed + 1 && unbind_entries == entries + 1 && nobjects == live);
  gpu->unref(gpu, 1);
  gpu->ctx_destroy(gpu, 1);
  CHECK(nobjects == 1 && objects[0].vbo);
  return 0;
}

static int chunk_invalid(void)
{
  setenv("DRM2KGSL_CHUNK_KB", "3", 1);
  CHECK(xh_gpu3d_pages_mode("addr") && renderer());
  context c;
  CHECK(context_open(&c, 1, 1));
  static xh_gpu_entry A[8];
  scatter(A, 8, 16 * MIB, 8192, 0);
  unsigned before = imports;
  last_error[0] = 0;
  CHECK(guest_buffer(&c, 2, 1, c.slice + (16u << 20), 8 * 4096, A, 8) == 0 && imports == before + 1);        // one stitched object
  uint64_t s[11];
  xh_gpu3d_chunk_stats(s);
  CHECK(s[0] == 0 && s[1] == 0 && s[5] == 0 && strstr(last_error, "DRM2KGSL_CHUNK_KB=3"));
  gpu->unref(gpu, 2); gpu->unref(gpu, 1);
  gpu->ctx_destroy(gpu, 1);
  CHECK(nobjects == 1 && objects[0].vbo);
  return 0;
}

// The setting: a call wins over the environment, the environment over auto; auto is udmabuf where this host opens it and takes a page of
// the RAM memfd, else by address; a forced udmabuf says why when it cannot.
static bool have_udmabuf;
static int pages_from_environment(void)
{
  setenv("XNUHOST_GPU_PAGES", "addr", 1);
  CHECK(xh_gpu3d_pages_setting() == XH_GPU_PAGES_ADDR);
  CHECK(renderer() && xh_gpu3d_pages_used() == XH_GPU_PAGES_ADDR);
  return 0;
}

static int pages_auto(void)
{
  unsetenv("XNUHOST_GPU_PAGES");
  CHECK(xh_gpu3d_pages_setting() == XH_GPU_PAGES_AUTO && xh_gpu3d_pages_mode("auto"));
  CHECK(renderer());
  CHECK(xh_gpu3d_pages_used() == (have_udmabuf ? XH_GPU_PAGES_UDMABUF : XH_GPU_PAGES_ADDR));
  CHECK(strstr(start_line, have_udmabuf ? "guest pages in udmabufs of up to" : "guest pages by address"));
  CHECK(have_udmabuf || strstr(start_line, "udmabuf not usable: /dev/udmabuf:"));
  return 0;
}

static int pages_udmabuf_forced(void)
{
  CHECK(xh_gpu3d_pages_mode("udmabuf"));
  CHECK(!renderer() && !strncmp(open_why, "/dev/udmabuf:", 13));
  return 0;
}

// The GPU's device node by the port file (gpu.dev): the golden file's is the renderer's own, another is opened (the renderer's hold
// reads it from ASOFT_KGSL_NODE), an empty one is "no 3D on this phone", a bad one is the renderer's own.
static void port_text(const char *text)
{
  char why[160];
  if (br_port_load_text(text, strlen(text), why, sizeof why)) { printf("port text refused: %s\n", why); exit(2); }
}

static int port_node_default(void)
{
  CHECK(renderer() && strstr(start_line, "drm2kgsl on /dev/kgsl-3d0:") && !strcmp(getenv("ASOFT_KGSL_NODE"), "/dev/kgsl-3d0"));
  return 0;
}

static int port_node_golden(void)
{
  char why[160];
  const char *golden = "../bridges/tests/golden-s25.port.conf";
  if (access(golden, R_OK)) golden = "bridges/tests/golden-s25.port.conf";
  CHECK(br_port_load(golden, why, sizeof why) == 0);
  CHECK(renderer() && strstr(start_line, "drm2kgsl on /dev/kgsl-3d0:") && !strcmp(getenv("ASOFT_KGSL_NODE"), "/dev/kgsl-3d0"));
  return 0;
}

static int port_node_other(void)
{
  port_text("gpu.dev=/dev/kgsl-test\n");
  CHECK(renderer() && strstr(start_line, "drm2kgsl on /dev/kgsl-test:") && !strcmp(getenv("ASOFT_KGSL_NODE"), "/dev/kgsl-test"));
  return 0;
}

static int port_node_empty(void)
{
  port_text("gpu.dev=\n");
  CHECK(!renderer() && strstr(open_why, "gpu.dev is empty") && !start_line[0]);
  return 0;
}

static int port_node_bad(void)
{
  port_text("gpu.dev=/dev/KGSL-3D0\n");
  CHECK(renderer() && strstr(start_line, "drm2kgsl on /dev/kgsl-3d0:"));
  return 0;
}

// ---- an old KGSL (msm-5.4 and older): the pointer into the RAM memfd is refused while a descriptor of it is open in the calling thread ----
// The same scenarios as on a new kernel, now through kgsl_import.c's thread: every check of them must still hold, and the start line says where
// the imports go.
static int old_kgsl_by_address(void)
{
  old_kgsl = true;
  unsetenv("ASOFT_KGSL_IMPORT");
  int r = by_address();
  CHECK(old_refusals == 1);                            // auto: one refusal in place, then everything from the thread
  CHECK(!strcmp(xh_kgsl_import_route(), "thread") && strstr(start_line, "address imports thread (ASOFT_KGSL_IMPORT=auto)"));
  return r;
}
static int old_kgsl_stitched(void) { old_kgsl = true; unsetenv("ASOFT_KGSL_IMPORT"); int r = stitched(); CHECK(!strcmp(xh_kgsl_import_route(), "thread")); return r; }
static int old_kgsl_chunks(void) { old_kgsl = true; unsetenv("ASOFT_KGSL_IMPORT"); int r = chunk_ways(64u << 10); CHECK(!strcmp(xh_kgsl_import_route(), "thread")); return r; }
static int old_kgsl_forced_thread(void) { old_kgsl = true; setenv("ASOFT_KGSL_IMPORT", "thread", 1); int r = by_address(); CHECK(old_refusals == 0 && strstr(start_line, "address imports thread (ASOFT_KGSL_IMPORT=thread)")); return r; }
static int old_kgsl_direct_refused(void)
{
  // ASOFT_KGSL_IMPORT=direct on an old KGSL: what the engine did before. The renderer says so at the start and does not open.
  old_kgsl = true;
  setenv("ASOFT_KGSL_IMPORT", "direct", 1);
  CHECK(xh_gpu3d_pages_mode("addr") && !renderer() && strstr(open_why, "KGSL takes no guest pages by address") && strstr(open_why, strerror(EINVAL)));
  return 0;
}
// A new KGSL, the thread forced (ASOFT_KGSL_IMPORT=thread) or reached by the fallback never: the same scenario must pass and the stand-in sees no refusal.
static int new_kgsl_forced_thread(void)
{
  setenv("ASOFT_KGSL_IMPORT", "thread", 1);
  int r = by_address();
  CHECK(!strcmp(xh_kgsl_import_route(), "thread") && strstr(start_line, "address imports thread (ASOFT_KGSL_IMPORT=thread)"));
  return r;
}
static int new_kgsl_auto_stays_direct(void)
{
  unsetenv("ASOFT_KGSL_IMPORT");
  int r = by_address();
  CHECK(!strcmp(xh_kgsl_import_route(), "direct") && strstr(start_line, "address imports direct (ASOFT_KGSL_IMPORT=auto)"));
  return r;
}
// The probe the engine's --selftest runs: the variant that worked, as one parseable line.
static int probe_variants(void)
{
  char out[300];
  old_kgsl = false;
  CHECK(xh_kgsl_import_probe("/dev/kgsl-test", out, sizeof out) == 0 && !strncmp(out, "variant=direct direct=ok thread=ok node=/dev/kgsl-test", 54));
  old_kgsl = true;
  CHECK(xh_kgsl_import_probe("/dev/kgsl-test", out, sizeof out) == 0 && !strncmp(out, "variant=thread direct=EINVAL thread=ok node=/dev/kgsl-test", 59));
  CHECK(nobjects == 0);                               // the probe freed both objects
  CHECK(xh_kgsl_import_probe("/dev/nonexistent-kgsl", out, sizeof out) == 2 && !strncmp(out, "variant=absent node=/dev/nonexistent-kgsl error=", 48));
  return 0;
}

// The render server's room (drm2kgsl/patches/0004, 0018): the process that maps every client's surfaces gets
// DRM2KGSL_VA_RENDER_GB (12) of GPU addresses, every other process 2. On iOS that is backboardd, on macOS WindowServer:
// in a 2 GiB slice macOS's WindowServer reached ~2 GB of GPU memory with a panel and a monitor, its next texture found no
// addresses and SkyLight aborted, which ended the session (the S25, hp3 and hp11 runs, 2026-12-10).
static int render_room(void)
{
  xh_gpu3d_pages_mode("addr");
  CHECK(renderer() && va_start == VA_BASE && va_size == (192ull << 30));
  context ws, ws2, bb, finder;
  uint64_t r_ws = 0, r_ws2 = 0, r_bb = 0, r_finder = 0;
  CHECK(context_named(&ws, 1, 1, "xnu:WindowServer", &r_ws) && r_ws == (12ull << 30));
  CHECK(context_named(&ws2, 2, 2, "xnu:WindowServer", &r_ws2) && r_ws2 == (12ull << 30));   // its second context: the same room
  CHECK(context_named(&bb, 3, 3, "xnu:backboardd", &r_bb) && r_bb == (12ull << 30));
  CHECK(context_named(&finder, 4, 4, "xnu:Finder", &r_finder) && r_finder == (2ull << 30));
  // a name that only starts like the render server's is a client
  context near;
  uint64_t r_near = 0;
  CHECK(context_named(&near, 5, 5, "xnu:WindowServerX", &r_near) && r_near == (2ull << 30));
  // the rooms do not overlap
  const uint64_t at[5] = { ws.slice, ws2.slice, bb.slice, finder.slice, near.slice }, size[5] = { r_ws, r_ws2, r_bb, r_finder, r_near };
  for (unsigned i = 0; i < 5; i++)
    for (unsigned j = i + 1; j < 5; j++)
      CHECK(at[i] + size[i] <= at[j] || at[j] + size[j] <= at[i]);
  // patch 0019: how far a context's BOs reach into its room, logged from 1 GiB on, at each new 256 MiB
  xh_gpu_entry pages = { .addr = RAM_PHYS + (1u << 20), .length = 0x4000 };
  CHECK(guest_buffer(&ws, 10, 1, ws.slice + (512u << 20), 0x4000, &pages, 1) == 0 && !va_line[0]);     // below 1 GiB: quiet
  CHECK(guest_buffer(&ws, 11, 2, ws.slice + (2560ull << 20) - 0x4000, 0x4000, &pages, 1) == 0);
  CHECK(strstr(va_line, "asoft-va: context xnu:WindowServer: its BOs reach 2560 MiB of its 12288 MiB of GPU addresses") != NULL);
  va_line[0] = 0;
  CHECK(guest_buffer(&ws, 12, 3, ws.slice + (2600ull << 20), 0x4000, &pages, 1) == 0 && !va_line[0]);  // the same 256 MiB step
  CHECK(guest_buffer(&ws, 13, 4, ws.slice + (1200ull << 20), 0x4000, &pages, 1) == 0 && !va_line[0]);  // lower: no new reach
  return 0;
}

// DRM2KGSL_VA_RENDER_NAMES set by the start replaces the list: then WindowServer is a client again.
static int render_room_names_env(void)
{
  setenv("DRM2KGSL_VA_RENDER_NAMES", "xnu:backboardd", 1);
  xh_gpu3d_pages_mode("addr");
  CHECK(renderer());
  context ws;
  uint64_t r_ws = 0;
  CHECK(context_named(&ws, 1, 1, "xnu:WindowServer", &r_ws) && r_ws == (2ull << 30));
  return 0;
}

static bool scenario(const char *name, int (*run)(void))
{
  fflush(stdout);
  pid_t pid = fork();
  if (pid == 0) { run(); printf("drm2kgsl on a stand-in KGSL: %s: %u checks, %u failed\n", name, checks, failed); fflush(stdout); _exit(failed ? 1 : 0); }
  int status = 0;
  return pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

// A BO the guest made (GEM_NEW: in the blob table only, res_id 0) and never turned into a resource, still there when its
// context ends (an app that crashed): the teardown frees it without looking 0 up in the resource table, whose u32 keys
// reserve 0 (mesa's hash_table asserted and took xnuhost down: the S25, 2026-11-17 10:32, and three sessions before).
// drm2kgsl/patches/drm_context/0001. No renderer and no udmabuf needed.
#include "drm_context.h"
static unsigned bo_frees;
static void bo_free(struct drm_context *dctx, struct drm_object *dobj) { (void)dctx; bo_frees++; free(dobj); }
static int bo_without_resource(void)
{
  struct drm_context dctx;
  memset(&dctx, 0, sizeof dctx);
  CHECK(drm_context_init(&dctx, __real_open("/dev/null", O_RDWR | O_CLOEXEC), NULL, 0));
  dctx.free_object = bo_free;
  struct drm_object *made = calloc(1, sizeof *made), *res = calloc(1, sizeof *res);
  CHECK(drm_context_blob_id_valid(&dctx, 7) && !drm_context_blob_id_valid(&dctx, 0));
  drm_context_object_set_blob_id(&dctx, made, 7);                  // GEM_NEW's object: res_id 0
  drm_context_object_set_res_id(&dctx, res, 9);                    // a resource's
  CHECK(drm_context_get_object_from_res_id(&dctx, 0) == NULL && drm_context_get_object_from_res_id(&dctx, 9) == res);
  CHECK(drm_context_retrieve_object_from_blob_id(&dctx, 0) == NULL);
  CHECK(drm_context_retrieve_object_from_blob_id(&dctx, 1ull << 32) == NULL && drm_context_retrieve_object_from_blob_id(&dctx, 7ull << 32 | 7) == NULL);   // a guest's 64-bit word: no object (it asserted; drm_context/0002)
  CHECK(!drm_context_res_id_unused(&dctx, 0) && !drm_context_res_id_unused(&dctx, 9) && drm_context_res_id_unused(&dctx, 10));
  drm_context_deinit(&dctx);                                       // asserted here before the patch
  CHECK(bo_frees == 2);
  return 0;
}

// drm_fence/0001: sync-file fences without virglrenderer's export table (virgl_fence.c is not built, and no table is made: the old code would
// have dereferenced NULL here). Two contexts' timelines with the same fence id both retire, each on its own timeline (the table refused the second
// with EBUSY and an error line); a close-on-exec descriptor (KGSL's sync file is one) is the fence's own, neither duplicated nor closed at the submit;
// a descriptor without FD_CLOEXEC is duplicated and the original closed. Descriptors come back to where they were. No renderer needed.
#include "virgl_context.h"
#include "drm_fence.h"
#include <poll.h>
#include <sys/eventfd.h>
static unsigned retired[4];
static void fence_retire(struct virgl_context *vctx, uint32_t ring_idx, uint64_t fence_id)
{
  (void)vctx; (void)fence_id;
  __atomic_add_fetch(&retired[ring_idx & 3], 1, __ATOMIC_SEQ_CST);
}
static unsigned retired_now(unsigned ring) { return __atomic_load_n(&retired[ring & 3], __ATOMIC_SEQ_CST); }
static bool fd_open(int fd) { return fcntl(fd, F_GETFD) >= 0; }
static unsigned fd_count(void)
{
  unsigned n = 0;
  for (int fd = 0; fd < 1024; fd++) n += fd_open(fd);
  return n;
}
// Waits (up to 2 s) for `done` to hold: the timeline's thread retires a fence a moment after its descriptor is written.
#define WAIT_FOR(done) for (unsigned spin = 0; spin < 2000 && !(done); spin++) usleep(1000)
static int fence_timelines(void)
{
  const unsigned fds_before = fd_count();
  struct drm_timeline a, b;
  drm_timeline_init(&a, NULL, "test-a", 1, fence_retire);
  drm_timeline_init(&b, NULL, "test-b", 2, fence_retire);
  const uint64_t one = 1;
  int ea = eventfd(0, EFD_CLOEXEC), eb = eventfd(0, EFD_CLOEXEC);
  CHECK(ea >= 0 && eb >= 0);
  drm_timeline_set_last_fence_fd(&a, ea);
  drm_timeline_set_last_fence_fd(&b, eb);
  CHECK(drm_timeline_submit_fence(&a, 0, 1) == 0 && drm_timeline_submit_fence(&b, 0, 1) == 0);   // the same fence id on both
  CHECK(a.last_fence_fd == -1 && b.last_fence_fd == -1 && !drm_timeline_has_pending(&a));
  CHECK(fd_open(ea) && fd_open(eb));                                  // the fence's own descriptors: not duplicated, not closed
  usleep(30000);
  CHECK(retired_now(1) == 0 && retired_now(2) == 0);
  CHECK(write(eb, &one, 8) == 8);
  WAIT_FOR(retired_now(2) == 1);
  CHECK(retired_now(1) == 0 && retired_now(2) == 1);                  // b's fence only
  WAIT_FOR(!fd_open(eb));
  CHECK(!fd_open(eb) && fd_open(ea));                                 // retired: closed with it
  CHECK(write(ea, &one, 8) == 8);
  WAIT_FOR(retired_now(1) == 1);
  CHECK(retired_now(1) == 1 && retired_now(2) == 1);
  WAIT_FOR(!fd_open(ea));
  CHECK(!fd_open(ea));
  // a descriptor that is not close-on-exec: duplicated (close-on-exec), the original closed at the submit
  int plain = eventfd(0, 0), signaller = dup(plain);
  CHECK(plain >= 0 && signaller >= 0 && !(fcntl(plain, F_GETFD) & FD_CLOEXEC));
  drm_timeline_set_last_fence_fd(&a, plain);
  CHECK(drm_timeline_submit_fence(&a, 0, 2) == 0 && !fd_open(plain));
  CHECK(write(signaller, &one, 8) == 8);
  WAIT_FOR(retired_now(1) == 2);
  CHECK(retired_now(1) == 2);
  close(signaller);
  // (drm_timeline_fini waits for its thread, which polls a pending fence's descriptor with no timeout: every fence is signalled before it.)
  int last = eventfd(0, EFD_CLOEXEC);
  drm_timeline_set_last_fence_fd(&b, last);
  CHECK(drm_timeline_submit_fence(&b, 0, 3) == 0 && fd_open(last));
  CHECK(write(last, &one, 8) == 8);
  WAIT_FOR(retired_now(2) == 2);
  CHECK(retired_now(2) == 2);
  drm_timeline_fini(&a);
  drm_timeline_fini(&b);
  CHECK(!fd_open(last) && fd_count() == fds_before);
  return 0;
}

// Queue 0 (KGSL makes no context 0; the queue table's u32 keys reserve it, and mesa's hash_table asserts on a search or a remove for it): the guest
// closes it (SUBMITQUEUE_CLOSE, as a BO's destroy sends res_id 0) or submits on it; drm2kgsl/patches/0011. Upstream's phone ended at that assertion
// with res_id 0 (their 0009); here the queue's two sites. A submit with one command of a type the host skips gets to the queue's lookup with no BO.
static int queue_zero(void)
{
  CHECK(xh_gpu3d_pages_mode("addr") && renderer());
  context c;
  CHECK(context_open(&c, 1, 1));
  uint8_t *rsp = (uint8_t *)c.shmem + c.shmem->rsp_mem_offset;
  uint32_t want = 8;                                   // the response: its header and ret
  int32_t ret = 0;
  struct { ccmd_req hdr; uint32_t cmd, id; } __attribute__((packed, aligned(4))) close0 = { .hdr.cmd = 2, .cmd = 0x4004644bu /* DRM_IOCTL_MSM_SUBMITQUEUE_CLOSE */, .id = 0 };
  memcpy(rsp, &want, 4);
  CHECK(ccmd(&c, &close0, sizeof close0) == 0);
  memcpy(&ret, rsp + 4, 4);
  CHECK(ret == -EINVAL);
  struct { ccmd_req hdr; uint32_t flags, queue_id, nr_bos, nr_cmds, fence; struct { uint32_t type, submit_idx, submit_offset, size, pad, nr_relocs; uint64_t relocs; } __attribute__((packed)) cmd; } __attribute__((packed, aligned(4))) sub =
    { .hdr.cmd = 7 /* GEM_SUBMIT */, .queue_id = 0, .nr_cmds = 1, .fence = 1, .cmd.type = 3 /* CTX_RESTORE_BUF */ };
  CHECK(ccmd(&c, &sub, sizeof sub) != 0 && unknown_queue0 == 1);       // refused, with its line, and the host still here
  CHECK(ccmd(&c, &close0, sizeof close0) == 0);       // the context still answers
  return 0;
}

int main(void)
{
  bool context_ok = scenario("a BO with no resource at its context's end (no renderer)", bo_without_resource);
  context_ok = scenario("queue 0: no CLOSE of it, no submit on it", queue_zero) && context_ok;
  context_ok = scenario("fences without the export table: two timelines, one fence id, descriptors reused or duplicated, all back", fence_timelines) && context_ok;
  // The renderer's scenarios by address, which need no /dev/udmabuf (setenv before them: the scenarios are forked, so it holds for none of the others).
  bool ok = scenario("guest pages by address, one object per run (DRM2KGSL_STITCH_MIN_RUNS=0): runs, one bind, a second context, the CPU view", by_address) && context_ok;
  ok = scenario("new KGSL, ASOFT_KGSL_IMPORT=auto: imports stay in place", new_kgsl_auto_stays_direct) && ok;
  ok = scenario("new KGSL, ASOFT_KGSL_IMPORT=thread: the same scenario through the import thread", new_kgsl_forced_thread) && ok;
  ok = scenario("old KGSL (a memfd descriptor in the table = EINVAL): auto moves the imports to the thread after one refusal", old_kgsl_by_address) && ok;
  ok = scenario("old KGSL, stitched BOs through the thread", old_kgsl_stitched) && ok;
  ok = scenario("old KGSL, chunk objects through the thread", old_kgsl_chunks) && ok;
  ok = scenario("old KGSL, ASOFT_KGSL_IMPORT=thread: no refusal at all", old_kgsl_forced_thread) && ok;
  ok = scenario("old KGSL, ASOFT_KGSL_IMPORT=direct: refused at the start, with the reason", old_kgsl_direct_refused) && ok;
  ok = scenario("the selftest's KGSL probe: direct on a new KGSL, thread on an old one, absent without the node", probe_variants) && ok;
  ok = scenario("the free of address chunks: one targeted unbind, places, fallback", free_targeted) && ok;
  ok = scenario("the free of address chunks with DRM2KGSL_UNBIND_BY_SLICE=1", free_by_slice) && ok;
  ok = scenario("a BO of address runs as ONE KGSL object: bind, views, a second context, free, a moved BO", stitched) && ok;
  ok = scenario("stitching from 4 runs: a blob of 3 goes per run", stitched_threshold) && ok;
  ok = scenario("a refused stitched import falls back to one object per run", stitched_failure) && ok;
  ok = scenario("a stitched BO's free with DRM2KGSL_UNBIND_BY_SLICE=1", stitched_by_slice) && ok;
  ok = scenario("the objects of freed stitched blobs kept (DRM2KGSL_BLOB_CACHE_RUNS): hit at another address, punches, budget, a context's end", blob_cache) && ok;
  ok = scenario("the blob cache off: nothing kept, a create over a freed blob's pages only counted", blob_cache_off) && ok;
  ok = scenario("the blob cache: a free whose unbind failed is not kept, a failed bind's object is", blob_cache_unbound_only) && ok;
  ok = scenario("chunk objects of 64 KiB: scattered blob, one bind, one unbind, kept, shared, punched (unbound and bound), a second context, the contexts' end", chunk_ways_64k) && ok;
  ok = scenario("chunk objects of 16 KiB: the same", chunk_ways_16k) && ok;
  ok = scenario("chunk objects of 2048 KiB: the same", chunk_ways_2m) && ok;
  ok = scenario("chunk objects: the keep cap evicts the oldest first", chunk_keep_cap) && ok;
  ok = scenario("chunk objects: an unbind that fails keeps every object", chunk_failed_unbind) && ok;
  ok = scenario("chunk objects: a mostly contiguous blob falls back", chunk_fallback) && ok;
  ok = scenario("chunk objects: an invalid size leaves them off", chunk_invalid) && ok;
  ok = scenario("the render server's room: WindowServer (macOS) and backboardd (iOS) 12 GiB, a client 2", render_room) && ok;
  ok = scenario("the render server's room: DRM2KGSL_VA_RENDER_NAMES replaces the list", render_room_names_env) && ok;
  ok = scenario("the pages' way from the environment (XNUHOST_GPU_PAGES)", pages_from_environment) && ok;
  ok = scenario("the GPU's node with no port: the renderer's own", port_node_default) && ok;
  ok = scenario("the GPU's node by the golden port file", port_node_golden) && ok;
  ok = scenario("the GPU's node by a port's gpu.dev", port_node_other) && ok;
  ok = scenario("an empty gpu.dev: no 3D", port_node_empty) && ok;
  ok = scenario("a bad gpu.dev: the renderer's own", port_node_bad) && ok;
  ok = scenario("a refused udmabuf: that blob goes by address", udmabuf_fallback) && ok;
  int node = __real_open("/dev/udmabuf", O_RDWR | O_CLOEXEC);
  have_udmabuf = node >= 0;
  if (node >= 0) close(node);
  ok = scenario("the pages' way auto", pages_auto) && ok;
  if (!have_udmabuf) ok = scenario("a forced udmabuf without /dev/udmabuf", pages_udmabuf_forced) && ok;
  if (!have_udmabuf) { printf("drm2kgsl on a stand-in KGSL: no /dev/udmabuf here (%s): the udmabuf scenarios skipped\n", strerror(errno)); return ok ? 0 : 1; }
  ok = scenario("a VBO over the whole address range (the phone, runtime 0.1.3)", whole_range) && ok;
  ok = scenario("a VBO that leaves room; buffers past udmabuf's limits", with_room) && ok;
  return ok ? 0 : 1;
}
