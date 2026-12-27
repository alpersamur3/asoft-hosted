// SPDX-License-Identifier: BSD-2-Clause-Patent
// The device tree of the machine xnuhost presents to XNU.
// Ported from UniXNU-droidvm (https://github.com/Droid-VM/UniXNU-droidvm, commit f9121cd,
// ipados27/scripts/make-droidvm-adt.py), BSD-2-Clause-Patent: the same nodes ArmDTPlatform and ArmCpu
// consume (/chosen with a CHRP NVRAM proxy, /cpus, /psci, /defaults, /options, /product, /arm-io with
// the GICv3 and the virtio-mmio windows). Changes: C instead of Python; the hardware values come from
// xnuhost's own board instead of a crosvm FDT; the identity is an iPhone's, not an iPad's; a
// /chosen/xnuhost node tells a hosted kernel where the host-call vector is.
#ifndef XNULOADER_MACHINE_H
#define XNULOADER_MACHINE_H

#include <stdbool.h>
#include <stdint.h>
#include "xnuloader/adt.h"

// The name an Apple virtual Mac identity tree's /product product-name ("Apple Virtual Machine 1") is replaced by.
#define XL_MAC_PRODUCT_NAME "ASoftware MacBook"

#define XL_MAX_CPUS    8        // ArmCpu starts at most eight cores
#define XL_MAX_DEVICES 16

typedef enum {
  XL_DEV_BLOCK,       // "virtio,mmio": read-only image, NativeVirtioBlock
  XL_DEV_DATA_STORE,  // "droidvm,data-store": the writable Data store disk
  XL_DEV_INPUT,       // "droidvm,virtio-input"
  XL_DEV_INNER_INPUT, // the same device as a foldable's inner touchscreen: /arm-io/asoft-inner-input-0
  XL_DEV_NET,         // "droidvm,net"
  XL_DEV_GPU,         // "droidvm,virtio-gpu"
  XL_DEV_SND,         // "droidvm,virtio-snd"
  XL_DEV_BRIDGE,      // "oneios,bridge": the message channel of runtime/bridges (haptics, Bluetooth HCI)
  XL_DEV_CAMERA,      // "oneios,camera": camera frames from runtime/bridges/camera (drivers/camera)
} xl_device_kind;

typedef struct { xl_device_kind kind; uint64_t base, size; } xl_device;

typedef struct {
  unsigned    ncpu;
  uint32_t    cpu_reg[XL_MAX_CPUS];       // MPIDR affinity of each CPU
  char        cpu_cluster[XL_MAX_CPUS];   // 'P' or 'E'
  uint32_t    timebase_hz;                // CNTFRQ_EL0 of the host
  uint64_t    dram_base, dram_size;       // the kernel's memory window (physical)
  uint64_t    armio_base, armio_size;     // must not start at 0 (pexpert takes it as the SoC base)
  uint64_t    gic_dist, gic_dist_size, gic_redist, gic_redist_size, gic_redist_stride;
  uint64_t    uart_base, uart_size;       // PL011, node "uart0"; size 0 for none
  const char *psci_method;                // "hvc" or "smc"
  xl_device   dev[XL_MAX_DEVICES];
  unsigned    ndev;
  uint64_t    cpufreq_base, cpufreq_size; // /arm-io/cpufreq: one 4 KiB window per CPU; size 0 for none
  // /arm-io/virtio-gpu drm-host-pool: physical base and size of the memory, outside the kernel's window, in which
  // the host's 3D renderer keeps what the guest maps (UniXNU-droidvm DroidVMVirtioGpu3D.cpp); size 0 for no 3D.
  uint64_t    gpu_pool_base, gpu_pool_size;
  // /arm-io/reims-gpu (asoft-gpu=remote, G1): the register block (reg index 0) and the region of guest RAM (reg index 1) of the
  // reims GPU device that asoft-gpu-host serves, and `reims_nvec` SPIs from INTID `reims_intid_base`. reims_reg_size 0: no node.
  uint64_t    reims_reg_base, reims_reg_size, reims_region_pa, reims_region_size;
  uint32_t    reims_intid_base, reims_nvec;
  // /bluetooth: transport-encoding 10 (the virtual transport, no controller) when bt_transport is 0;
  // else that encoding (xnuhost: 1, H4, the phone's controller behind the bridge) with bt_speed and bt_mac.
  uint32_t    bt_transport, bt_speed;
  uint8_t     bt_mac[6];
  // /baseband: the node CommCenter's launchd job is gated on (_LimitLoadToDeviceTree baseband). With it, CommCenter and the
  // baseband daemons start; without it launchd loads CommCenter-noncellular. Its properties are copied from the identity tree
  // (Apple's own /baseband node, never committed here); with no identity tree it only gets compatible "baseband,n41".
  bool        baseband;
  uint64_t    panic_base, panic_size;     // /pram; size 0 for none
  uint8_t     random_seed[256];           // xnu-12377 takes 4 x 64 seed bytes
  bool        have_chip_id;
  uint64_t    unique_chip_id;
  uint32_t    chip_id;
  const char *root_volume_uuid;           // /chosen root-matching by APFS volume UUID, or NULL
  // memory-map placeholders the loader fills (xl_boot_place)
  bool        ramdisk, packed_ramdisk, trust_cache, gpu_addon, root_policies;
  bool        ramdisk1;                   // also publish the ramdisk as RAMDisk1 (iOS 16 userlands look for it under that name too); off: unchanged
  // Identity. `identity` is the device's own decoded device tree (the IPSW's DeviceTree payload), from
  // which model, target-type, the board name and /product are taken; NULL gives a generic machine
  // with model/product names from the strings below (which may be NULL).
  const xl_adt_node *identity;
  // A foldable's panels (0 = say nothing, as without it): 1 copies the identity tree's /product/display0, 2 display0 and
  // display1, and with either the root's target-sub-type. MobileGestalt counts the displays by these nodes' surface-type,
  // which only 2 keeps: a cover without its inner panel is a phone's only screen.
  uint32_t    product_displays;
  // The cameras iOS is told about (XL_CAMERA_*; 0 = none), used only with an "oneios,camera" device: /arm-io/isp camera-rear and
  // camera-front (MobileGestalt's still-camera, rear- and front-facing-camera: SpringBoard hides Camera.app and restricts the
  // lock screen's button without them), an empty /product/camera (video-camera), and /product unique-model where the identity
  // has none (CMCapture's per-model tables).
  uint32_t    cameras;
  const char *model;                      // "iPhone18,2"
  const char *board;                      // without an identity tree: the board name ("V54AP") as the root's
                                          // `target-sub-type`, which libMobileGestalt reads as the hardware model; NULL: none
  const char *serial;                     // root serial-number property (diagnostic), or NULL
  uint8_t     product_id[32];             // /product product-id (diagnostic), raw bytes; length 0: none. An identity
  uint32_t    product_id_length;          // tree's own product-id stays: this only fills a missing one
  const char *model_override;             // the root's model instead of the identity tree's (asoft-mac-model=); NULL: the identity's
  const char *soc_name;                   // /product product-soc-name: machdep.cpu.brand_string, About This Mac's Chip; NULL: none
  const char *display_gamut;              // /product artwork-display-gamut, default "P3"
  // The guest's display (0 = say nothing): the mode in pixels, the UI scale (pixels per point, 2 or 3: /chosen
  // display-scale, which MobileGestalt answers main-screen-scale from, and /product artwork-scale-factor) and the
  // panel's refresh rate. /chosen/xnuhost carries all four for the hosted kernel's display driver.
  uint32_t    display_width, display_height, display_scale, display_hz;
  // The panel's density in pixels per inch (the display driver's IOMobileFramebuffer dot pitch; 326 for a 352x430 watch panel), 0 = not
  // stated: nothing is written then. Stated, /chosen/xnuhost carries it as display-ppi (with the four above).
  uint32_t    display_ppi;
  const char *text_fixups;                // NUL-separated list for /chosen text-fixups, with its length
  uint32_t    text_fixups_length;
  // xnuhost: where a hosted kernel finds the host (0 = not hosted, node omitted)
  uint64_t    host_vector;                // virtual address of struct xh_vector
  uint64_t    host_io_base, host_io_size; // physical range of the trapped MMIO aperture
  uint64_t    user_va_limit;              // first address iOS tasks may not use
  uint32_t    host_page_size;
} xl_machine;

// The board xnuhost emulates: where its windows are (physical addresses inside /arm-io).
#define XL_BOARD_ARMIO_BASE     0x1000ull
#define XL_BOARD_ARMIO_SIZE     (0x40000000ull - XL_BOARD_ARMIO_BASE)
#define XL_BOARD_UART           0x00006000ull
#define XL_BOARD_UART_SIZE      0x1000ull
#define XL_BOARD_GIC_DIST       0x08000000ull
#define XL_BOARD_GIC_DIST_SIZE  0x10000ull
#define XL_BOARD_GIC_REDIST     0x080a0000ull
#define XL_BOARD_GIC_STRIDE     0x20000ull
#define XL_BOARD_CPUFREQ        0x09000000ull   // + cpu * 0x1000
#define XL_BOARD_VIRTIO         0x0a000000ull
#define XL_BOARD_VIRTIO_SIZE    0x1000ull   // one page per device, so each is its own trapped page
#define XL_BOARD_IO_BASE        XL_BOARD_GIC_DIST
#define XL_BOARD_IO_SIZE        0x03000000ull
#define XL_BOARD_VIRTIO_SPI     32u         // first SPI INTID of the virtio windows, one each
#define XL_BOARD_UART_SPI       31u         // not wired by default

// Fills the windows of *m for `ncpu` CPUs and the given devices from the XL_BOARD_* layout.
void xl_machine_board(xl_machine *m, unsigned ncpu, const xl_device_kind *kinds, unsigned ndev);

// The guest's stable addresses, from its unique chip ID: which = 0 Bluetooth, 1 Wi-Fi (en0), 2 Ethernet.
void xl_machine_mac(const xl_machine *m, unsigned which, uint8_t mac[6]);

#define XL_CAMERA_REAR  1u
#define XL_CAMERA_FRONT 2u

// Builds the tree. NULL with *error set for a machine that cannot be described.
xl_adt_node *xl_machine_tree(const xl_machine *m, const char **error);

// A fresh volatile CHRP NVRAM bank for IODTNVRAM (8192 bytes written to `image`).
void xl_nvram_proxy(uint8_t image[8192]);

#endif
