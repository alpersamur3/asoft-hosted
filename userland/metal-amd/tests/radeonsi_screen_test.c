/*
 * Host test of oneios_radeonsi_screen_create() over the Darwin vdrm backend and Mesa's full radeonsi
 * screen/winsys/addrlib/ACO stack on Linux, driven by a fake IOKit host serving the EXACT real Galaxy A56
 * (SM-A566E, Exynos 1580 s5e8855, Samsung Xclipse 540) hardware values from GitHub Issue #98:
 *   amdgpu 3.49.0, device 0x73a0, rev 0x00, external_rev 0x00, family 147 (0x93),
 *   VA 0x8000000-0x800000000000 (high 0xffff800000000000-0xfffffffff8000000),
 *   GB_ADDR_CONFIG 0x00000142, rings GFXx4 COMPUTEx3 (0 SDMA rings), has_vm_always_valid = 0.
 *
 * Proves:
 *   1. Real A56 Xclipse 540 (GFX 11.0, zero gl2c/mall, FW_VERSION error, AMDGPU_INFO_MEMORY fallback)
 *      creates a working radeonsi pipe_screen and pipe_context and destroys them cleanly.
 *   2. Real A56 Xclipse 540 with custom Samsung GFX IP 11.4 and 2 SEs also creates a working screen.
 *   3. Failure cases (unsupported DRM minor 3.40; unknown family 999) return NULL and report the
 *      Darwin screen failure in both the caller's why buffer and os_log.
 *
 * Built and run by userland/metal-amd/host-test.sh.
 *
 * Copyright 2026 OneiOS contributors
 * SPDX-License-Identifier: MIT
 */
#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <IOKit/IOKitLib.h>
#include <os/log.h>

#include "amdgpu.h"
#include "drm-uapi/amdgpu_drm.h"
#include "drm-uapi/drm.h"
#include "oneios_radeonsi.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#define ENABLE_DRM_AMDGPU 1
#include "virtio/vdrm/DroidVMVirtgpuABI.h"
#include "virtio/vdrm/vdrm.h"
#include "virtio/vdrm/vdrm_darwin.h"
#include "virtio/amdgpu_virtio_proto.h"
#include "virtio/virtio-gpu/drm_hw.h"

#define FAKE_SELECTOR 0
#define FAKE_RINGS 64
#define FAKE_SHMEM_RSP_OFFSET 256
#define MAX_RES 128

static int failures, checks;

static void
check(bool ok, const char *format, ...)
{
   va_list args;
   va_start(args, format);
   checks++;
   printf("%s %d - ", ok ? "ok" : "not ok", checks);
   vprintf(format, args);
   printf("\n");
   va_end(args);
   if (!ok)
      failures++;
}

/* Captured os_log output from oneios_radeonsi.c */
static char oslog_buf[4096];
static size_t oslog_len;

void
oneios_fake_os_log(int type, const char *fmt, ...)
{
   (void)type;
   /* Handle Apple's %{public}s specifier by stripping {public} before vsnprintf. */
   char clean[256];
   size_t out = 0;
   for (const char *p = fmt; *p && out + 1 < sizeof(clean);) {
      if (p[0] == '%' && strncmp(p, "%{public}", 9) == 0) {
         clean[out++] = '%';
         p += 9;
      } else {
         clean[out++] = *p++;
      }
   }
   clean[out] = '\0';

   va_list ap;
   va_start(ap, fmt);
   int n = vsnprintf(oslog_buf + oslog_len, sizeof(oslog_buf) - oslog_len, clean, ap);
   va_end(ap);
   if (n > 0) {
      size_t add = (size_t)n;
      if (oslog_len + add >= sizeof(oslog_buf) - 2)
         oslog_len = sizeof(oslog_buf) - 2;
      else
         oslog_len += add;
      oslog_buf[oslog_len++] = '\n';
      oslog_buf[oslog_len] = '\0';
   }
}

struct host_profile {
   uint32_t drm_major;
   uint32_t drm_minor;
   uint32_t device_id;
   uint32_t pci_rev;
   uint32_t external_rev;
   uint32_t family;
   uint32_t gb_addr_config;
   uint32_t gfx_major;
   uint32_t gfx_minor;
   uint32_t ip_discovery_version;
   uint32_t num_se;
   uint32_t gl2c_cache_size;
   bool fail_fw_version;
   bool fail_info_memory;
   const char *marketing_name;
};

static struct {
   struct host_profile prof;
   bool opened, closed;
   struct {
      bool used;
      uint32_t res_id;
      uint64_t size;
      void *memory;
   } res[MAX_RES];
   uint32_t next_handle, next_res;
   uint8_t *shmem;
   uint64_t fences[FAKE_RINGS];
   unsigned ctx_creates;
   unsigned va_ops;
   unsigned bo_allocs;
   unsigned fw_queries;
   unsigned mem_queries;
   unsigned vram_gtt_queries;
} k;

static void
reset_host(struct host_profile prof)
{
   for (int i = 0; i < MAX_RES; i++) {
      if (k.res[i].used && k.res[i].memory)
         free(k.res[i].memory);
   }
   memset(&k, 0, sizeof(k));
   k.prof = prof;
   k.next_handle = 1;
   k.next_res = 100;
   oslog_len = 0;
   oslog_buf[0] = '\0';
}

const mach_port_t kIOMainPortDefault = 0;
mach_port_t mach_task_self(void) { return 1; }
CFMutableDictionaryRef IOServiceMatching(const char *name) { return (CFMutableDictionaryRef)name; }

io_service_t
IOServiceGetMatchingService(mach_port_t main_port, CFDictionaryRef matching)
{
   (void)main_port;
   return strcmp((const char *)matching, "IOAcceleratorES") == 0 ? 77 : 0;
}

kern_return_t
IOServiceOpen(io_service_t service, task_port_t task, uint32_t type, io_connect_t *connect)
{
   (void)task;
   if (service != 77 || type != DROIDVM_VIRTGPU_OPEN_TYPE)
      return kIOReturnBadArgument;
   k.opened = true;
   k.closed = false;
   *connect = 99;
   return KERN_SUCCESS;
}

kern_return_t IOServiceClose(io_connect_t connect) { (void)connect; k.closed = true; return KERN_SUCCESS; }
kern_return_t IOObjectRelease(io_object_t object) { (void)object; return KERN_SUCCESS; }

static int
fake_handle(uint32_t handle)
{
   for (int i = 0; i < MAX_RES; i++)
      if (k.res[i].used && i + 1 == (int)handle)
         return i;
   return -1;
}

static void
host_ccmd(const struct vdrm_ccmd_req *req)
{
   struct vdrm_shmem *shmem = (struct vdrm_shmem *)k.shmem;
   uint8_t *rsp = k.shmem + FAKE_SHMEM_RSP_OFFSET + req->rsp_off;
   struct amdgpu_ccmd_rsp *r = (struct amdgpu_ccmd_rsp *)rsp;

   switch (req->cmd) {
   case AMDGPU_CCMD_QUERY_INFO: {
      const struct amdgpu_ccmd_query_info_req *q = (const void *)req;
      struct amdgpu_ccmd_query_info_rsp *out = (void *)rsp;
      memset(out->payload, 0, q->info.return_size);
      r->ret = 0;

      switch (q->info.query) {
      case AMDGPU_INFO_DEV_INFO: {
         struct drm_amdgpu_info_device *d = (void *)out->payload;
         d->device_id = k.prof.device_id;
         d->chip_rev = 0;
         d->external_rev = k.prof.external_rev;
         d->pci_rev = k.prof.pci_rev;
         d->family = k.prof.family;
         d->num_shader_engines = k.prof.num_se;
         d->num_shader_arrays_per_engine = 1;
         d->gpu_counter_freq = 100000;
         d->max_engine_clock = 1300000;
         d->max_memory_clock = 3200000;
         d->cu_active_number = 4 * (k.prof.num_se ? k.prof.num_se : 1);
         d->cu_ao_mask = 0xf;
         for (unsigned se = 0; se < k.prof.num_se && se < 4; se++)
            d->cu_bitmap[se][0] = 0xf;
         d->num_rb_pipes = 4;
         d->enabled_rb_pipes_mask = 0xf;
         d->num_hw_gfx_contexts = 8;
         d->ids_flags = AMDGPU_IDS_FLAGS_FUSION;
         d->virtual_address_offset = 0x8000000ull;
         d->virtual_address_max = 0x800000000000ull;
         d->virtual_address_alignment = 4096;
         d->pte_fragment_size = 2 * 1024 * 1024;
         d->gart_page_size = 4096;
         d->vram_type = AMDGPU_VRAM_TYPE_LPDDR5;
         d->vram_bit_width = 64;
         d->num_cu_per_sh = 4;
         d->num_tcc_blocks = 4;
         d->high_va_offset = 0xffff800000000000ull;
         d->high_va_max = 0xfffffffff8000000ull;
         d->gl2c_cache_size = k.prof.gl2c_cache_size;
         d->mall_size = 0;
         break;
      }
      case AMDGPU_INFO_HW_IP_INFO: {
         struct drm_amdgpu_info_hw_ip *ip = (void *)out->payload;
         if (q->info.query_hw_ip.type == AMDGPU_HW_IP_GFX) {
            ip->hw_ip_version_major = k.prof.gfx_major;
            ip->hw_ip_version_minor = k.prof.gfx_minor;
            ip->ip_discovery_version = k.prof.ip_discovery_version;
            ip->ib_start_alignment = 256;
            ip->ib_size_alignment = 4;
            ip->available_rings = 0xf; /* GFXx4 */
         } else if (q->info.query_hw_ip.type == AMDGPU_HW_IP_COMPUTE) {
            ip->hw_ip_version_major = k.prof.gfx_major;
            ip->hw_ip_version_minor = k.prof.gfx_minor;
            ip->ip_discovery_version = k.prof.ip_discovery_version;
            ip->ib_start_alignment = 256;
            ip->ib_size_alignment = 4;
            ip->available_rings = 0x7; /* COMPUTEx3 */
         } else {
            /* 0 SDMA rings and no multimedia/VPE engines, matching real SM-A566E. */
            r->ret = -EINVAL;
         }
         break;
      }
      case AMDGPU_INFO_HW_IP_COUNT: {
         uint32_t *cnt = (void *)out->payload;
         if (q->info.query_hw_ip.type == AMDGPU_HW_IP_GFX ||
             q->info.query_hw_ip.type == AMDGPU_HW_IP_COMPUTE)
            *cnt = 1;
         else
            r->ret = -EINVAL;
         break;
      }
      case AMDGPU_INFO_READ_MMR_REG: {
         if (q->info.read_mmr_reg.dword_offset == 0x263e) {
            uint32_t gb = k.prof.gb_addr_config;
            memcpy(out->payload, &gb, sizeof(gb));
         } else {
            r->ret = -EINVAL;
         }
         break;
      }
      case AMDGPU_INFO_FW_VERSION: {
         k.fw_queries++;
         if (k.prof.fail_fw_version) {
            r->ret = -EINVAL;
         } else {
            struct drm_amdgpu_info_firmware *fw = (void *)out->payload;
            fw->ver = 1;
            fw->feature = 1;
         }
         break;
      }
      case AMDGPU_INFO_MEMORY: {
         k.mem_queries++;
         if (k.prof.fail_info_memory) {
            r->ret = -EINVAL;
         } else {
            struct drm_amdgpu_memory_info *m = (void *)out->payload;
            m->vram.total_heap_size = 512ull << 20;
            m->vram.usable_heap_size = 512ull << 20;
            m->vram.max_allocation = 512ull << 20;
            m->cpu_accessible_vram.total_heap_size = 512ull << 20;
            m->cpu_accessible_vram.usable_heap_size = 512ull << 20;
            m->cpu_accessible_vram.max_allocation = 512ull << 20;
            m->gtt.total_heap_size = 4ull << 30;
            m->gtt.usable_heap_size = 4ull << 30;
            m->gtt.max_allocation = 512ull << 20;
         }
         break;
      }
      case AMDGPU_INFO_VRAM_GTT: {
         k.vram_gtt_queries++;
         struct drm_amdgpu_info_vram_gtt *vg = (void *)out->payload;
         vg->vram_size = 512ull << 20;
         vg->vram_cpu_accessible_size = 512ull << 20;
         vg->gtt_size = 4ull << 30;
         break;
      }
      default:
         r->ret = -EINVAL;
         break;
      }
      break;
   }
   case AMDGPU_CCMD_GEM_NEW:
      k.bo_allocs++;
      break;
   case AMDGPU_CCMD_BO_VA_OP:
      k.va_ops++;
      r->ret = 0;
      break;
   case AMDGPU_CCMD_CREATE_CTX: {
      const struct amdgpu_ccmd_create_ctx_req *cr = (const void *)req;
      struct amdgpu_ccmd_create_ctx_rsp *co = (void *)rsp;
      co->hdr.ret = 0;
      if (!(cr->flags & AMDGPU_CCMD_CREATE_CTX_DESTROY))
         co->ctx_id = ++k.ctx_creates;
      break;
   }
   case AMDGPU_CCMD_CS_SUBMIT:
      r->ret = 0;
      break;
   case AMDGPU_CCMD_CS_QUERY_FENCE_STATUS: {
      struct amdgpu_ccmd_cs_query_fence_status_rsp *f = (void *)rsp;
      f->hdr.ret = 0;
      f->expired = 1;
      break;
   }
   default:
      r->ret = 0;
      break;
   }
   shmem->seqno = req->seqno;
}

static void
host_commands(const uint8_t *commands, uint32_t size)
{
   for (uint32_t off = 0; off + sizeof(struct vdrm_ccmd_req) <= size;) {
      const struct vdrm_ccmd_req *req = (const void *)(commands + off);
      if (!req->len)
         break;
      host_ccmd(req);
      off += req->len;
   }
}

kern_return_t
IOConnectCallStructMethod(mach_port_t connection, uint32_t selector, const void *input, size_t input_size,
                          void *output, size_t *output_size)
{
   (void)connection;
   const uint32_t *header = input;
   if (input_size < 8 || header[0] != 0x4e544e4cu)
      return kIOReturnBadArgument;
   if (header[1] == 0xffffffffu)
      return selector == FAKE_SELECTOR ? KERN_SUCCESS : kIOReturnUnsupported;
   if (selector != FAKE_SELECTOR || header[1] < DROIDVM_VIRTGPU_METHOD || header[1] >= DROIDVM_VIRTGPU_METHOD + 16)
      return kIOReturnBadArgument;

   const uint32_t op = header[1] - DROIDVM_VIRTGPU_METHOD;
   const uint8_t *in = (const uint8_t *)input + 8;
   const size_t in_size = input_size - 8;
   const size_t out_size = output_size ? *output_size : 0;

   switch (op) {
   case DROIDVM_VIRTGPU_GETPARAM: {
      const struct droidvm_virtgpu_getparam *p = (const void *)in;
      struct droidvm_virtgpu_getparam_reply *o = output;
      if (in_size != sizeof(*p) || out_size != sizeof(*o))
         return kIOReturnBadArgument;
      o->value = p->param == DROIDVM_VIRTGPU_PARAM_ABI_VERSION ? 1 :
                 p->param == DROIDVM_VIRTGPU_PARAM_CREATE_GUEST_HANDLE ? 1 : 0;
      return KERN_SUCCESS;
   }
   case DROIDVM_VIRTGPU_GET_CAPS: {
      const struct droidvm_virtgpu_get_caps *c = (const void *)in;
      if (in_size != sizeof(*c) || c->capset_id != 6 || !out_size)
         return kIOReturnBadArgument;
      struct virgl_renderer_capset_drm caps = {0};
      caps.wire_format_version = 1;
      caps.version_major = k.prof.drm_major;
      caps.version_minor = k.prof.drm_minor;
      caps.version_patchlevel = 0;
      caps.context_type = VIRTGPU_DRM_CONTEXT_AMDGPU;
      caps.u.amdgpu.address32_hi = 0xffff8000u;
      caps.u.amdgpu.has_vm_always_valid = 0;
      caps.u.amdgpu.alignments.size_local = 2 * 1024 * 1024;
      caps.u.amdgpu.alignments.size_remote = 4096;
      caps.u.amdgpu.gpu_info.asic_id = k.prof.device_id;
      caps.u.amdgpu.gpu_info.family_id = k.prof.family;
      caps.u.amdgpu.gpu_info.chip_rev = k.prof.pci_rev;
      caps.u.amdgpu.gpu_info.chip_external_rev = k.prof.external_rev;
      caps.u.amdgpu.gpu_info.ids_flags = AMDGPU_IDS_FLAGS_FUSION;
      caps.u.amdgpu.gpu_info.gb_addr_cfg = k.prof.gb_addr_config;
      caps.u.amdgpu.gpu_info.vram_type = 5;
      caps.u.amdgpu.gpu_info.vram_bit_width = 128;
      snprintf(caps.u.amdgpu.marketing_name, sizeof(caps.u.amdgpu.marketing_name), "%s", k.prof.marketing_name);
      memcpy(output, &caps, out_size < sizeof(caps) ? out_size : sizeof(caps));
      return KERN_SUCCESS;
   }
   case DROIDVM_VIRTGPU_CONTEXT_INIT: {
      struct droidvm_virtgpu_context_init_reply *o = output;
      if (in_size != sizeof(struct droidvm_virtgpu_context_init) || out_size != sizeof(*o))
         return kIOReturnBadArgument;
      o->context_id = 16;
      return KERN_SUCCESS;
   }
   case DROIDVM_VIRTGPU_CREATE_BLOB: {
      const struct droidvm_virtgpu_create_blob *b = (const void *)in;
      if (in_size < sizeof(*b) || in_size != sizeof(*b) + b->cmd_size ||
          out_size != sizeof(struct droidvm_virtgpu_create_blob_reply))
         return kIOReturnBadArgument;
      if (b->cmd_size)
         host_commands(in + sizeof(*b), b->cmd_size);
      int i = -1;
      for (int slot = 0; slot < MAX_RES; slot++) {
         if (!k.res[slot].used) {
            i = slot;
            break;
         }
      }
      if (i < 0)
         return kIOReturnNoResources;
      k.res[i].used = true;
      k.res[i].res_id = k.next_res++;
      k.res[i].size = b->size;
      k.res[i].memory = calloc(1, b->size);
      if (!k.res[i].memory)
         return kIOReturnNoMemory;
      if (!k.shmem && b->blob_mem == DROIDVM_VIRTGPU_BLOB_MEM_HOST3D) {
         k.shmem = k.res[i].memory;
         ((struct vdrm_shmem *)k.shmem)->rsp_mem_offset = FAKE_SHMEM_RSP_OFFSET;
      }
      struct droidvm_virtgpu_create_blob_reply *o = output;
      o->handle = (uint32_t)(i + 1);
      o->resource_id = k.res[i].res_id;
      return KERN_SUCCESS;
   }
   case DROIDVM_VIRTGPU_MAP: {
      const struct droidvm_virtgpu_handle *h = (const void *)in;
      struct droidvm_virtgpu_map_reply *o = output;
      int i = in_size == sizeof(*h) ? fake_handle(h->handle) : -1;
      if (i < 0 || out_size != sizeof(*o) || !k.res[i].memory)
         return kIOReturnBadArgument;
      o->address = (uintptr_t)k.res[i].memory;
      o->size = k.res[i].size;
      return KERN_SUCCESS;
   }
   case DROIDVM_VIRTGPU_EXECBUFFER: {
      const struct droidvm_virtgpu_execbuffer *e = (const void *)in;
      struct droidvm_virtgpu_execbuffer_reply *o = output;
      if (in_size < sizeof(*e) || in_size != sizeof(*e) + e->size || out_size != sizeof(*o) || !e->size)
         return kIOReturnBadArgument;
      host_commands(in + sizeof(*e), e->size);
      o->fence = 0;
      if (e->flags & DROIDVM_VIRTGPU_EXEC_FENCE) {
         if (e->ring_idx >= FAKE_RINGS)
            return kIOReturnBadArgument;
         o->fence = ++k.fences[e->ring_idx];
      }
      return KERN_SUCCESS;
   }
   case DROIDVM_VIRTGPU_WAIT_FENCE:
      return KERN_SUCCESS;
   case DROIDVM_VIRTGPU_GEM_CLOSE: {
      const struct droidvm_virtgpu_handle *h = (const void *)in;
      int i = in_size == sizeof(*h) ? fake_handle(h->handle) : -1;
      if (i < 0 || out_size)
         return kIOReturnBadArgument;
      if (k.res[i].memory == k.shmem)
         k.shmem = NULL;
      free(k.res[i].memory);
      k.res[i].memory = NULL;
      k.res[i].used = false;
      return KERN_SUCCESS;
   }
   default:
      return kIOReturnUnsupported;
   }
}

static struct host_profile
a56_profile(void)
{
   return (struct host_profile){
      .drm_major = 3,
      .drm_minor = 49,
      .device_id = 0x73a0,
      .pci_rev = 0x00,
      .external_rev = 0x00,
      .family = 147, /* 0x93 / FAMILY_XCLIPSE */
      .gb_addr_config = 0x00000142,
      .gfx_major = 11,
      .gfx_minor = 0,
      .ip_discovery_version = 0,
      .num_se = 1,
      .gl2c_cache_size = 0,
      .fail_fw_version = true,
      .fail_info_memory = true,
      .marketing_name = "Samsung Xclipse 540 (73a0)",
   };
}

int
main(void)
{
   setvbuf(stdout, NULL, _IOLBF, 0);
   char why[256];

   /* 1. Exact Galaxy A56 SM-A566E (DRM 3.49.0, family 147, 0x73a0, rev 0, GB_ADDR_CONFIG 0x142,
    *    GFXx4 COMPUTEx3, 0 SDMA, zero gl2c/mall, FW_VERSION unsupported, INFO_MEMORY fallback). */
   reset_host(a56_profile());
   struct pipe_screen *screen = oneios_radeonsi_screen_create(why, sizeof(why));
   check(screen != NULL, "A56 Xclipse 540 (GFX 11.0, DRM 3.49.0) creates a radeonsi screen (why=\"%s\")", why);
   if (screen) {
      const char *name = screen->get_name(screen);
      check(strstr(name, "Samsung Xclipse 540") != NULL && strstr(name, "radeonsi") != NULL &&
            strstr(name, "ACO") != NULL && strstr(name, "DRM 3.49") != NULL,
            "screen name is \"%s\"", name);
      check(screen->caps.graphics && screen->caps.compute && screen->caps.uma,
            "caps: graphics=%d compute=%d uma=%d", screen->caps.graphics, screen->caps.compute, screen->caps.uma);
      check(k.fw_queries >= 3 && k.mem_queries >= 1 && k.vram_gtt_queries >= 1,
            "queries ran: fw=%u mem=%u vram_gtt_fallback=%u", k.fw_queries, k.mem_queries, k.vram_gtt_queries);
      check(k.bo_allocs >= 1, "attribute_pos_prim_ring allocated (bos=%u)", k.bo_allocs);
      struct pipe_context *ctx = screen->context_create(screen, NULL, 0);
      check(ctx != NULL, "pipe_context creates cleanly with 0 SDMA rings");
      check(k.va_ops >= 1, "buffered BO_VA_OPs reached host on flush (vas=%u)", k.va_ops);
      if (ctx)
         ctx->destroy(ctx);
      screen->destroy(screen);
      check(k.closed, "screen destroy closes the vdrm connection");
   }

   /* 2. Custom Samsung GFX IP 11.4 via ip_discovery_version (0x0b0400) and 2 SEs with mall_size=0. */
   struct host_profile p114 = a56_profile();
   p114.gfx_minor = 4;
   p114.ip_discovery_version = (11u << 16) | (4u << 8);
   p114.num_se = 2;
   p114.fail_fw_version = false;
   p114.fail_info_memory = false;
   reset_host(p114);
   screen = oneios_radeonsi_screen_create(why, sizeof(why));
   check(screen != NULL, "A56 Xclipse 540 with GFX IP 11.4 and 2 SEs creates a radeonsi screen (why=\"%s\")", why);
   if (screen) {
      screen->destroy(screen);
      check(k.closed, "GFX 11.4 screen destroy closes the vdrm connection");
   }

   /* 3. DRM 3.40.0 is rejected and the Darwin constructor reports the failure. */
   struct host_profile old_drm = a56_profile();
   old_drm.drm_minor = 40;
   reset_host(old_drm);
   screen = oneios_radeonsi_screen_create(why, sizeof(why));
   check(screen == NULL, "DRM 3.40.0 is rejected");
   check(strcmp(why, "radeonsi: screen initialization failed") == 0,
         "why reports the screen failure for old DRM: \"%s\"", why);
   check(why[0] && strstr(oslog_buf, why) != NULL,
         "os_log receives the screen failure for old DRM");

   /* 4. Unknown family 999 is rejected and the Darwin constructor reports the failure. */
   struct host_profile bad_fam = a56_profile();
   bad_fam.family = 999;
   bad_fam.external_rev = 7;
   reset_host(bad_fam);
   screen = oneios_radeonsi_screen_create(why, sizeof(why));
   check(screen == NULL, "unknown family 999 is rejected");
   check(strcmp(why, "radeonsi: screen initialization failed") == 0,
         "why reports the screen failure for unknown family: \"%s\"", why);
   check(why[0] && strstr(oslog_buf, why) != NULL,
         "os_log receives the screen failure for unknown family");

   reset_host(a56_profile());
   printf("%s: %d of %d checks failed\n", failures ? "FAIL" : "PASS", failures, checks);
   return failures;
}
