// SPDX-License-Identifier: MIT
// gpuhost.c: the separate GPU process (asoft-gpu-host --serve) behind asoft-gpu=remote. M0: start it, say when it is there and when it
// is gone, end it with the engine. G1 (part D): the guest's register block (the reims device's BAR0) is forwarded over the wire
// (MMIO_READ answered by MMIO_VALUE, MMIO_WRITE in order), and the host's IRQ messages raise and lower SPIs.
#ifndef XNUHOST_GPUHOST_H
#define XNUHOST_GPUHOST_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct xh_gpuhost xh_gpuhost;

// asoft-gpu= : "kgsl" (the default, today's path) or "remote".
bool xh_gpuhost_mode_valid(const char *value);
bool xh_gpuhost_mode_remote(const char *value);

// The wire's header (the host's wire.rs: 16 bytes, little-endian) and the one message the engine reads.
#define XH_GPUHOST_MAGIC     0x57475341u
#define XH_GPUHOST_HEADER    16
#define XH_GPUHOST_OP_BYE    4
#define XH_GPUHOST_OP_READY  0x100
// G1 additions. PROVISIONAL op numbers: part A owns the wire ("Wire, final" of G1-CONTRACT.md); these are D's until A writes it down.
// Wire version 1 in the header. Payloads little-endian: MMIO_READ {u32 bar; u32 size; u64 off}, MMIO_VALUE {u64 value} (status 0, or
// a negative errno: the value is then all ones), MMIO_WRITE {u32 bar; u32 size; u64 off; u64 value} (no reply), IRQ {u32 vector; u32 level}
// (host -> engine, unsolicited).
#define XH_GPUHOST_WIRE_VERSION 1
#define XH_GPUHOST_OP_MMIO_READ  0x10
#define XH_GPUHOST_OP_MMIO_VALUE 0x11
#define XH_GPUHOST_OP_MMIO_WRITE 0x12
#define XH_GPUHOST_OP_IRQ        0x101

// The guest-visible numbers D chose (G1-D.md). The node /arm-io/reims-gpu must exist before the host has answered, so these are fixed.
#define XH_REIMS_REG_PA      0x0a100000ull   // inside the trapped I/O aperture (0x08000000 + 0x03000000), above the 16 virtio windows (0x0a000000..0x0a010000)
#define XH_REIMS_REG_SIZE    0x10000ull      // 64 KiB: the upstream BAR0 is smaller; the pages beyond what the host decodes read as zero from the host
#define XH_REIMS_SPI_BASE    64u             // INTIDs 64..67: virtio windows use 32..47, IPIs 1008+
#define XH_REIMS_VECTORS     4u              // upstream reims uses one MSI-X vector (vector 0); 4 are reserved
#define XH_REIMS_REGION_MB       1024u           // the library's region is exactly 1 GiB; the device and READY refuse any other size

// The file to start: CONFIGURED when given, else, in the folder of EXE (the engine's own file), libasoftgpuhost.so (how the app ships it:
// Android runs files only from its native library folder) when it exists there, else asoft-gpu-host. false: it does not fit OUT.
bool xh_gpuhost_resolve(const char *configured, const char *exe, char *out, size_t size);

// Starts PATH --serve <wire fd> <ram fd> --ram-base HEX --ram-size N [extra...] (extra: NULL-terminated or NULL). The child gets the
// two descriptors under their own numbers, dies with the engine (PR_SET_PDEATHSIG, so the caller must be a thread that lives as long
// as the process: the main thread), and is watched by a thread that logs "gpu-host: there" at its READY and "gpu-host: gone" once.
// NULL: the process could not be made (logged).
xh_gpuhost *xh_gpuhost_start(const char *path, int ram_fd, uint64_t ram_base, uint64_t ram_size, const char *const *extra);
// Sends BYE, waits up to grace_ms for the host to end, then SIGTERM, then SIGKILL; joins the watcher; frees. Safe with NULL.
void xh_gpuhost_stop(xh_gpuhost *h, unsigned grace_ms);
// The register block, as an xh_mmio_region's callbacks (opaque = the xh_gpuhost). Reads are answered by the host, synchronously: one at a time,
// from any vCPU thread; writes are sent in the order they arrive (the same lock). A host that is gone, hangs or closes the wire: reads
// give all ones and writes are dropped, with one log line.
uint64_t xh_gpuhost_mmio_read(void *host, uint64_t off, unsigned size);
void     xh_gpuhost_mmio_write(void *host, uint64_t off, unsigned size, uint64_t value);
// Where the host's IRQ messages go: vector v (< nvec) to sink(base + v, level). The interrupt is an EDGE (the host sends a pulse, level 1 then
// level 0, and the device has no ack register): every level 1 is delivered to the sink at once (the sink makes the SPI pending) and
// one that arrives before the sink is set is kept and delivered when it is set; level 0 is passed on too (a sink may ignore it).
typedef void (*xh_gpuhost_irq_fn)(unsigned intid, bool level);
void xh_gpuhost_set_irq(xh_gpuhost *h, unsigned base, unsigned nvec, xh_gpuhost_irq_fn sink);
// Test and status hooks.
int  xh_gpuhost_pid(const xh_gpuhost *h);
bool xh_gpuhost_is_there(const xh_gpuhost *h);   // READY seen and not gone
bool xh_gpuhost_is_gone(const xh_gpuhost *h);
#endif
