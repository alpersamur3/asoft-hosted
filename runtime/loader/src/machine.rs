// SPDX-License-Identifier: BSD-2-Clause-Patent
//! The device tree of the machine xnuhost presents to XNU (machine.c).
//!
//! Ported from UniXNU-droidvm (https://github.com/Droid-VM/UniXNU-droidvm, commit f9121cd,
//! ipados27/scripts/make-droidvm-adt.py), BSD-2-Clause-Patent: the same nodes ArmDTPlatform and ArmCpu consume
//! (/chosen with a CHRP NVRAM proxy, /cpus, /psci, /defaults, /options, /product, /arm-io with the GICv3 and the
//! virtio-mmio windows). Changes: no Python; the hardware values come from xnuhost's own board instead of a crosvm
//! FDT; the identity is an iPhone's, not an iPad's; a /chosen/xnuhost node tells a hosted kernel where the host-call
//! vector is. The comments on single properties are the reasons that script records for them.

use crate::adt::{Node, Prop};
use crate::Error;

/// ArmCpu starts at most eight cores.
pub const MAX_CPUS: usize = 8;
pub const MAX_DEVICES: usize = 16;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum DeviceKind {
    /// "virtio,mmio": read-only image, NativeVirtioBlock
    Block,
    /// "droidvm,data-store": the writable Data store disk
    DataStore,
    /// "droidvm,virtio-input"
    Input,
    /// "droidvm,net"
    Net,
    /// "droidvm,virtio-gpu"
    Gpu,
    /// "droidvm,virtio-snd"
    Snd,
    /// "oneios,bridge": the message channel of runtime/bridges (haptics, Bluetooth HCI)
    Bridge,
    /// "oneios,camera": camera frames from runtime/bridges/camera (drivers/camera)
    Camera,
    /// "droidvm,virtio-media": the video encoder (runtime/bridges/encoder), with a media-host-pool
    Media,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Device {
    pub kind: DeviceKind,
    pub base: u64,
    pub size: u64,
}

/// A CPU's cluster type: every cpu node carries one (an AMP kernel panics on a CPU of none).
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub enum Cluster {
    #[default]
    P,
    E,
}

/// The PSCI conduit of /psci.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Psci {
    Hvc,
    Smc,
}

impl Psci {
    pub const fn name(self) -> &'static str {
        match self {
            Psci::Hvc => "hvc",
            Psci::Smc => "smc",
        }
    }
}

/// /chosen unique-chip-id and chip-id.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct ChipId {
    pub unique: u64,
    pub chip: u32,
}

/// Which of the guest's stable addresses ([`Machine::mac`]).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Mac {
    Bluetooth = 0,
    Wifi = 1,
    Ethernet = 2,
}

/// a back camera (the bridge's wide, ultra-wide or a telephoto)
pub const CAMERA_REAR: u32 = 1;
/// the front camera
pub const CAMERA_FRONT: u32 = 2;
/// The default /product unique-model with the cameras (`XL_CAMERA_MODEL`). Two readers go by it, and they want
/// opposite things:
///
/// - CMCapture's folder and AVFCapture's AVGestalt look the name up in their tables of 41 iPhone models (the
///   upper-cased value less a trailing "AP"). A name in neither table makes AVGestalt answer as with no name, so
///   VirtualAudio builds no webcam subport and audio starts; the iPhone18,2's own "V54AP" is in both and stops
///   all audio (2026-11-23).
/// - CommCenter parses the same string with `TelephonyUtilParseHardwareModel` (24B156's
///   libTelephonyUtilDynamic), which reads it **from the end**: everything before the last
///   `<one letter><digits>` run is dropped, at least one digit is required, and the trailing letters decide the
///   release type (`AP` = 2). "OneiOSAP" has no digit at all, so on 24B156 CommCenter aborted
///   (`stripLongPrefix: received string parameter with no suffix (non-numeric) characters` ->
///   `unrecognized machine/model` -> `NoBBRadioModule`) and the native radio never came up (2026-12-10).
///
/// "ONEIOSV54AP" satisfies both: CommCenter parses it to exactly what the working `V54AP` boot gave (prefix `V`,
/// number 54, suffix `AP`, release type 2), while the name the two tables look up is `ONEIOSV54`, which is in
/// neither. All upper case, so `FigCaptureGetModelSpecificName`'s `uppercaseString` is a no-op and the folder
/// hosted 0088 links (`CMCapture.framework/ONEIOSV54`) is the folder CMCapture opens.
pub const CAMERA_MODEL: &str = "ONEIOSV54AP";

// The board xnuhost emulates: where its windows are (physical addresses inside /arm-io).
pub const BOARD_ARMIO_BASE: u64 = 0x1000;
pub const BOARD_ARMIO_SIZE: u64 = 0x4000_0000 - BOARD_ARMIO_BASE;
pub const BOARD_UART: u64 = 0x0000_6000;
pub const BOARD_UART_SIZE: u64 = 0x1000;
pub const BOARD_GIC_DIST: u64 = 0x0800_0000;
pub const BOARD_GIC_DIST_SIZE: u64 = 0x10000;
pub const BOARD_GIC_REDIST: u64 = 0x080a_0000;
pub const BOARD_GIC_STRIDE: u64 = 0x20000;
/// + cpu * 0x1000
pub const BOARD_CPUFREQ: u64 = 0x0900_0000;
pub const BOARD_VIRTIO: u64 = 0x0a00_0000;
/// one page per device, so each is its own trapped page
pub const BOARD_VIRTIO_SIZE: u64 = 0x1000;
pub const BOARD_IO_BASE: u64 = BOARD_GIC_DIST;
pub const BOARD_IO_SIZE: u64 = 0x0300_0000;
/// first SPI INTID of the virtio windows, one each
pub const BOARD_VIRTIO_SPI: u32 = 32;
/// not wired by default
pub const BOARD_UART_SPI: u32 = 31;

/// The machine to describe.
#[derive(Debug, Clone)]
pub struct Machine {
    pub ncpu: u32,
    /// MPIDR affinity of each CPU
    pub cpu_reg: [u32; MAX_CPUS],
    pub cpu_cluster: [Cluster; MAX_CPUS],
    /// CNTFRQ_EL0 of the host
    pub timebase_hz: u32,
    /// the kernel's memory window (physical)
    pub dram_base: u64,
    pub dram_size: u64,
    /// xnuhost's ram-view= (0 = off): the DRAM size the device is said to have. /defaults then carries the
    /// per-process memory limits of an iPhone18,2 (its own device tree's kern.*_task_pmem, scaled by view_size / 12
    /// GiB); without it only kern.max_task_pmem, the iPhone's 3376 MB.
    pub view_size: u64,
    /// must not start at 0 (pexpert takes it as the SoC base)
    pub armio_base: u64,
    pub armio_size: u64,
    pub gic_dist: u64,
    pub gic_dist_size: u64,
    pub gic_redist: u64,
    pub gic_redist_size: u64,
    pub gic_redist_stride: u64,
    /// PL011, node "uart0"; size 0 for none
    pub uart_base: u64,
    pub uart_size: u64,
    pub psci_method: Option<Psci>,
    /// at most MAX_DEVICES
    pub devices: Vec<Device>,
    /// /arm-io/cpufreq: one 4 KiB window per CPU; size 0 for none
    pub cpufreq_base: u64,
    pub cpufreq_size: u64,
    /// /arm-io/virtio-gpu drm-host-pool: physical base and size of the memory, outside the kernel's window, in which
    /// the host's 3D renderer keeps what the guest maps (UniXNU-droidvm DroidVMVirtioGpu3D.cpp); size 0 for no 3D.
    pub gpu_pool_base: u64,
    pub gpu_pool_size: u64,
    /// /arm-io/virtio-media media-host-pool: physical base and size of the memory, outside the kernel's window, in
    /// which the video encoder's MMAP'd V4L2 buffers live (runtime/bridges/encoder); the guest maps it as the
    /// codec's OUTPUT/CAPTURE buffers (UniXNU-droidvm DroidVMVirtioMedia.c). Size 0 for no encoder.
    pub media_pool_base: u64,
    pub media_pool_size: u64,
    /// /bluetooth: transport-encoding 10 (the virtual transport, no controller) when bt_transport is 0; else that
    /// encoding (xnuhost: 1, H4, the phone's controller behind the bridge) with bt_speed and bt_mac.
    pub bt_transport: u32,
    pub bt_speed: u32,
    pub bt_mac: [u8; 6],
    /// /pram; size 0 for none
    pub panic_base: u64,
    pub panic_size: u64,
    /// xnu-12377 takes 4 x 64 seed bytes
    pub random_seed: [u8; 256],
    pub chip_id: Option<ChipId>,
    /// /chosen root-matching by APFS volume UUID
    pub root_volume_uuid: Option<String>,
    // memory-map placeholders the loader fills (BootRequest::place)
    pub ramdisk: bool,
    pub packed_ramdisk: bool,
    pub trust_cache: bool,
    pub gpu_addon: bool,
    pub root_policies: bool,
    /// Also publish the ramdisk as RAMDisk1: iOS 16 userlands look for it under that name as well as RAMDisk
    /// (port-a56, docs/a56.md). Off by default: a 27 kernel never sees the node, so its tree is unchanged.
    pub ramdisk1: bool,
    /// The device's own decoded device tree (the IPSW's DeviceTree payload), from which model, target-type, the
    /// board name and /product are taken; None gives a generic machine with model/product names from the strings
    /// below.
    pub identity: Option<Node>,
    /// "iPhone18,2"
    pub model: Option<String>,
    /// the root's target-type without an identity tree ("V54"; None: none)
    pub target_type: Option<String>,
    /// /product artwork-display-gamut, default "P3" (with an identity) or "sRGB"
    pub display_gamut: Option<String>,
    /// /product graphics-featureset-fallbacks keeps APPLE2 and MTL2,2 (false: both dropped, set_featuresets): MobileGestalt
    /// then answers DeviceSupportsASTC, and CoreUI and Core Animation hand ASTC images to the GPU instead of decoding
    /// them on the CPU. xnuhost's astc= (default 1) sets it; false here, the tree of the loader's own tests.
    pub astc: bool,
    /// The guest's display (0 = say nothing): the mode in pixels, the UI scale (pixels per point, 2 or 3: /chosen
    /// display-scale, which MobileGestalt answers main-screen-scale from, and /product artwork-scale-factor) and the
    /// panel's refresh rate. /chosen/xnuhost carries all four for the hosted kernel's display driver.
    pub display_width: u32,
    pub display_height: u32,
    pub display_scale: u32,
    pub display_hz: u32,
    /// The panel's rounded corners in points (0 = say nothing): /product display-corner-radius, two little-endian
    /// u32s, the radius and 1 (24A446's V54 tree has 62 and 1 on the 62-point Pro Max). iOS insets the status bar and
    /// masks the screen by it; without it the guest lays out for square corners and the phone's own corner cut clips
    /// the picture (the Galaxy S25's is 34: its stock ROM's framework overlay says rounded_corner_radius_top and
    /// _bottom = 34 dp, 102 px at the UI scale of 3).
    pub corner_radius: u32,
    /// /product artwork-device-subtype (0 = from the panel): 2340 on a 1080x2340 panel (at @3x that is the iPhone
    /// 12/13 mini's 360x780-point grid), else 2868 (the iPhone18,2's Pro Max set).
    pub artwork_subtype: u32,
    /// The cameras iOS is told about (CAMERA_*; 0 = none), used only with an "oneios,camera" device: /arm-io/isp
    /// camera-rear and camera-front (MobileGestalt's rear-facing-camera, front-facing-camera and still-camera, which
    /// SpringBoard shows Camera.app by), an empty /product/camera (video-camera), and /product unique-model
    /// (MobileGestalt's HWModelDescriptionForCamera: CMCapture reads its per-model tables from
    /// CMCapture.framework/<it less "AP">). docs/hardware.md section 7.
    pub cameras: u32,
    /// /product product-id when there is no identity tree: the 20 bytes iOS 16's MobileGestalt finds its product by
    /// (libMobileGestalt 20F66 copies IODeviceTree:/product product-id and looks it up in its table of 363 products; with
    /// none, MGGetProductType is -1, every MGIsDeviceOneOfType is false and bluetoothd's chip factory finds no chip).
    /// xnuhost gives the iPhone X's for an iOS 16.5 image set (docs/userland.md, "The iOS 16.5 identity") and, since
    /// 2026-12-06, the iPhone18,2's for iOS 27 (its MGIsDeviceOfType compares it too: CoreMotion's platform, the motion
    /// sensors; xnuhost's product-id=). With it, /product product-description is product-name too. None: no property.
    pub product_id: Option<[u8; 20]>,
    /// The root's serial-number, as text: 32 bytes, the serial NUL-padded, as Apple's `syscfg/SrNm/0x20` fills it. On
    /// ARM XNU's IOPlatformExpertDevice::configureDefaults (pe_init.c's ConfigureIOKit, before any platform expert)
    /// publishes it as IOPlatformSerialNumber, which MobileGestalt answers SerialNumber from (Settings > General >
    /// About). 8 to 20 characters of A-Z and 0-9 ([`serial_number_property`]). None: no property, as before.
    pub serial_number: Option<String>,
    /// The root's mlb-serial-number (the main logic board's serial; libMobileGestalt reads it, MLBSerialNumber): 32
    /// bytes, NUL-padded, as `syscfg/MLB#/0x20`. 12 to 20 characters of A-Z and 0-9. None: no property, as before.
    pub mlb_serial_number: Option<String>,
    /// /baseband device-imei: the IMEI's 15 digits, NUL-padded to 32 bytes (24A446 DeviceTree.v54ap has a 32-byte
    /// device-imei in /baseband; libMobileGestalt names both `IODeviceTree:/baseband` and `device-imei`). The node
    /// holds only this property (no compatible: nothing matches it). None: no /baseband, as before.
    pub imei: Option<String>,
    pub native_cellular: bool,
    /// /product udid-version (24A446 V54's is 2: MobileGestalt's UniqueDeviceID is then CHIPID-ECID; without it adid
    /// and MobileGestaltHelper log `missing value for property udid-version`). None: no property, as before.
    pub udid_version: Option<u32>,
    /// The root's model-number (the part number, e.g. `MXYZ3HN/A`): MobileGestalt answers ModelNumber and the region
    /// of RegionInfo from it, and Settings > General > About shows it as "Model Number". 6 to 15 of A-Z, 0-9 and `/`
    /// ([`model_number_property`]). None: no property, as before. (xnuhost's identity-model=.)
    pub model_number: Option<String>,
    /// Production-fused device-tree identity (`identity-production-fuses=1`, default false):
    /// sets `/chosen` `certificate-production-status`, `effective-production-status-ap`, `certificate-security-mode`,
    /// `effective-security-mode-ap`, and `effective-security-mode-sep` to `1`, and populates root `region-info`
    /// (`LL/A` unless `region_info` is set) and `regulatory-model-number` (public model code unless
    /// `regulatory_model_number` is set). Opt-in only: requires `liboneios-activation.dylib` staged in
    /// `/System/Library/Extensions/` so `mobileactivationd` still hactivates; keeping default `false` (dev-fused)
    /// lets `mobileactivationd` hactivate natively and skips `Setup.app` cleanly on release runtimes (issue #109).
    pub production_fuses: bool,
    /// Optional override for root `region-info` (e.g. `LL/A`, NUL-padded to 32 bytes). Default None (emits `LL/A`
    /// only when `production_fuses` is true).
    pub region_info: Option<String>,
    /// Optional override for root `regulatory-model-number` (e.g. `A3257`, NUL-padded to 32 bytes). Default None
    /// (emits the model's public regulatory code only when `production_fuses` is true).
    pub regulatory_model_number: Option<String>,
    /// /product unique-model with the cameras (xnuhost's camera-model=): None gives an identity tree's own, else
    /// [`CAMERA_MODEL`]. A name that AVFCapture's AVGestalt knows ("V54AP") makes VirtualAudio build a webcam subport
    /// it has no DSP chain for, and audio never starts (2026-11-23); [`CAMERA_MODEL`] is in no such table, and the
    /// hosted kernel (0088) shows CMCapture.framework/ONEIOSV54 (the name less AP) as a link to V54.
    pub unique_model: Option<String>,
    /// NUL-separated list for /chosen text-fixups (None or empty: no property)
    pub text_fixups: Option<Vec<u8>>,
    /// xnuhost: where a hosted kernel finds the host (0 = not hosted, node omitted): the virtual address of the
    /// xh_vector
    pub host_vector: u64,
    /// physical range of the trapped MMIO aperture
    pub host_io_base: u64,
    pub host_io_size: u64,
    /// first address iOS tasks may not use
    pub user_va_limit: u64,
    pub host_page_size: u32,
    /// /product device-perf-memory-class (CoreUI's memory performance class, [`MemoryClass`]): off unless
    /// ONEIOS_MEMORY_CLASS is set in the environment ([`MemoryClass::from_env`], read by [`Machine::default`]), so an
    /// S24 Ultra boot keeps the /product (and the identity hash) it had until a phone boot compares the two.
    pub memory_class: MemoryClass,
}

impl Default for Machine {
    fn default() -> Self {
        Machine {
            ncpu: 0,
            cpu_reg: [0; MAX_CPUS],
            cpu_cluster: [Cluster::P; MAX_CPUS],
            timebase_hz: 0,
            dram_base: 0,
            dram_size: 0,
            view_size: 0,
            armio_base: 0,
            armio_size: 0,
            gic_dist: 0,
            gic_dist_size: 0,
            gic_redist: 0,
            gic_redist_size: 0,
            gic_redist_stride: 0,
            uart_base: 0,
            uart_size: 0,
            psci_method: None,
            devices: Vec::new(),
            cpufreq_base: 0,
            cpufreq_size: 0,
            gpu_pool_base: 0,
            gpu_pool_size: 0,
            media_pool_base: 0,
            media_pool_size: 0,
            bt_transport: 0,
            bt_speed: 0,
            bt_mac: [0; 6],
            panic_base: 0,
            panic_size: 0,
            random_seed: [0; 256],
            chip_id: None,
            root_volume_uuid: None,
            ramdisk: false,
            packed_ramdisk: false,
            trust_cache: false,
            gpu_addon: false,
            root_policies: false,
            ramdisk1: false,
            identity: None,
            model: None,
            target_type: None,
            display_gamut: None,
            astc: false,
            display_width: 0,
            display_height: 0,
            display_scale: 0,
            display_hz: 0,
            corner_radius: 0,
            artwork_subtype: 0,
            cameras: 0,
            unique_model: None,
            product_id: None,
            serial_number: None,
            mlb_serial_number: None,
            imei: None,
            native_cellular: false,
            udid_version: None,
            model_number: None,
            production_fuses: false,
            region_info: None,
            regulatory_model_number: None,
            text_fixups: None,
            host_vector: 0,
            host_io_base: 0,
            host_io_size: 0,
            user_va_limit: 0,
            host_page_size: 0,
            memory_class: MemoryClass::from_env(),
        }
    }
}

// ---- CoreUI's memory class (/product device-perf-memory-class) ------------------------------------------------------
// Ported from YumikoHayamato/OneiOS take23 (d851adef; take19's whole-GiB rule was 01a98305): CoreUI's own table,
// _gThemeMemoryPerformanceClasses, read in 24A446's shared cache (value, size): 0 512MB, 1 1GB, 15 1.5GB, 2 2GB, 4 3GB,
// 3 4GB, 6 6GB, 8 8GB, 9 9GB, 12 12GB, 16 16GB. The value is NOT the GiB: 3 is the 4 GB class and 4 the 3 GB one, and
// there is no 5, 7, 10 or 11 (take19 wrote the whole GiB: 4 for 4608 MiB, which CoreUI reads as its 3 GB class).

/// CoreUI's memory performance classes, the largest first: (the value, its size in MiB).
pub const MEMORY_CLASSES: [(u32, u32); 11] = [
    (16, 16384),
    (12, 12288),
    (9, 9216),
    (8, 8192),
    (6, 6144),
    (3, 4096),
    (4, 3072),
    (2, 2048),
    (15, 1536),
    (1, 1024),
    (0, 512),
];

/// The iPhone18,2's own class (its device tree's /product device-perf-memory-class, docs/userland.md): the bound when
/// the machine has no identity tree that says otherwise.
pub const IPHONE_MEMORY_CLASS: u32 = 12;

/// The environment variable that turns the memory class on (xnuhost's environment): `auto` or a class of
/// [`MEMORY_CLASSES`]; unset, empty or `off`: no property (the tree as before).
pub const MEMORY_CLASS_ENV: &str = "ONEIOS_MEMORY_CLASS";

/// The size in MiB of the class `value`; None for a value CoreUI's table does not hold (5, 7, 10, ...).
pub fn memory_class_mib(value: u32) -> Option<u32> {
    MEMORY_CLASSES.iter().find(|(v, _)| *v == value).map(|(_, mib)| *mib)
}

/// The class of a machine with `ram_mib` of RAM: the largest of CoreUI's classes whose size the RAM holds and that is no
/// larger than Apple's own class `most` (a bound by size, not by number; a `most` the table does not hold bounds
/// nothing). Under 1 GiB: 0, the 512 MB class.
pub fn memory_class_of(ram_mib: u64, most: u32) -> u32 {
    let most_mib = memory_class_mib(most).unwrap_or(u32::MAX);
    MEMORY_CLASSES
        .iter()
        .find(|(v, mib)| (*v == 0 || u64::from(*mib) <= ram_mib) && *mib <= most_mib)
        .map_or(0, |(v, _)| *v)
}

/// /product device-perf-memory-class: off (the default: no property, an identity tree's own value kept), auto (the
/// class of the RAM the device is said to have, [`memory_class_of`]), or one of CoreUI's classes (at most Apple's own
/// by size: a larger one is written as Apple's).
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub enum MemoryClass {
    #[default]
    Off,
    Auto,
    Fixed(u32),
}

impl MemoryClass {
    /// `off` (or ""), `auto`, or a value of [`MEMORY_CLASSES`]; Err for any other text.
    pub fn parse(text: &str) -> Result<MemoryClass, Error> {
        match text.trim() {
            "" | "off" => Ok(MemoryClass::Off),
            "auto" => Ok(MemoryClass::Auto),
            n => match n.parse::<u32>() {
                Ok(v) if memory_class_mib(v).is_some() => Ok(MemoryClass::Fixed(v)),
                _ => Err(Error("ONEIOS_MEMORY_CLASS: off, auto or one of CoreUI's classes 0 1 15 2 4 3 6 8 9 12 16")),
            },
        }
    }

    /// [`MEMORY_CLASS_ENV`] of this process; off when unset or not one of [`MemoryClass::parse`]'s words (a typing
    /// mistake changes nothing: the tree stays as it was).
    pub fn from_env() -> MemoryClass {
        std::env::var(MEMORY_CLASS_ENV).ok().and_then(|v| MemoryClass::parse(&v).ok()).unwrap_or_default()
    }
}

/// The identity tree's own /product device-perf-memory-class: (its value, its width in bytes) when it is a
/// little-endian integer of 1 to 8 bytes and 1 to 65535.
fn identity_memory_class(id_product: Option<&Node>) -> Option<(u32, usize)> {
    let p = id_product?.get("device-perf-memory-class")?;
    if p.value.is_empty() || p.value.len() > 8 {
        return None;
    }
    let mut b = [0u8; 8];
    b[..p.value.len()].copy_from_slice(&p.value);
    let v = u64::from_le_bytes(b);
    (1..=65535).contains(&v).then_some((v as u32, p.value.len()))
}

fn adler32(p: &[u8]) -> u32 {
    let (mut a, mut b) = (1u32, 0u32);
    for &byte in p {
        a = (a + byte as u32) % 65521;
        b = (b + a) % 65521;
    }
    b << 16 | a
}

fn chrp_header(at: &mut [u8], name: &str, size: usize) {
    at[..16].fill(0);
    at[0] = 0x70;
    at[2] = (size / 16) as u8;
    at[3] = ((size / 16) >> 8) as u8;
    at[4..4 + name.len()].copy_from_slice(name.as_bytes());
    let mut sum: u32 = at[..16].iter().map(|b| *b as u32).sum();
    while sum > 255 {
        sum = (sum & 255) + (sum >> 8);
    }
    at[1] = sum as u8;
}

/// A fresh volatile CHRP NVRAM bank for IODTNVRAM.
pub fn nvram_proxy() -> [u8; 8192] {
    let mut image = [0u8; 8192];
    chrp_header(&mut image, "nvram", 32);
    chrp_header(&mut image[32..], "common", 16 + 2048);
    let free_at = 32 + 16 + 2048;
    chrp_header(&mut image[free_at..], "free", 8192 - free_at);
    let sum = adler32(&image[20..]);
    image[16..20].copy_from_slice(&sum.to_le_bytes());
    image
}

/// The /product properties of the identity tree a hosted machine does not have: the exclaves of Apple's SoCs, and
/// the panel's gamut, which display_gamut sets.
fn product_dropped(name: &[u8]) -> bool {
    const DROPPED: [&str; 5] = ["name", "AAPL,phandle", "exclaves-enabled", "has-exclaves", "artwork-display-gamut"];
    DROPPED.iter().any(|d| d.as_bytes() == name)
}

/// graphics-featureset-fallbacks (a NUL-terminated, colon-separated list), without APPLE2 and MTL2,2 unless `astc`: with
/// them MobileGestalt answers DeviceSupportsASTC. They were dropped because SplashBoard wrote app snapshots in the AGX
/// GPU's own ASTC layout, which no other GPU decodes; NativeMetal's frontend now answers the layout itself (its
/// DVMLinearTextureLayout, whose watermark refuses data laid out for another GPU), and with ASTC on UniXNU-zizhan
/// measured 46.9 -> 88.6 moving fps (CA uploads ASTC images instead of ImageIO decoding them). xnuhost's astc=.
fn set_featuresets(product: &mut Node, name: &[u8], value: &[u8], astc: bool) {
    const OUT: usize = 512; // the C buffer: an entry that would not fit is left out
    let mut length = value.len();
    while length > 0 && value[length - 1] == 0 {
        length -= 1;
    }
    let mut out = Vec::with_capacity(OUT);
    if length > 0 {
        for item in value[..length].split(|b| *b == b':') {
            let drop = !astc && (item == b"APPLE2" || item == b"MTL2,2");
            if !drop && out.len() + item.len() + 2 < OUT {
                if !out.is_empty() {
                    out.push(b':');
                }
                out.extend_from_slice(item);
            }
        }
    }
    out.push(0);
    product.set(name, out).expect("an identity property name fits");
}

/// Sets a property of a fixed, short name (cannot fail).
trait Put {
    fn put(&mut self, name: &str, value: impl AsRef<[u8]>);
    fn put_u32(&mut self, name: &str, value: u32);
    fn put_u64(&mut self, name: &str, value: u64);
    fn put_str(&mut self, name: &str, value: &str);
}

impl Put for Node {
    fn put(&mut self, name: &str, value: impl AsRef<[u8]>) {
        self.set(name, value).expect("a fixed property name fits");
    }
    fn put_u32(&mut self, name: &str, value: u32) {
        self.put(name, value.to_le_bytes());
    }
    fn put_u64(&mut self, name: &str, value: u64) {
        self.put(name, value.to_le_bytes());
    }
    fn put_str(&mut self, name: &str, value: &str) {
        self.set_str(name, value).expect("a fixed property name fits");
    }
}

/// The root's serial-number for `serial`, 8 to 20 characters of A-Z and 0-9 (None for any other text): the text,
/// NUL-padded to 32 bytes, as Apple's `syscfg/SrNm/0x20` fills the iPhone's. On ARM, XNU's
/// IOPlatformExpertDevice::configureDefaults (iokit/Kernel/IOPlatformExpert.cpp, called by pexpert/arm/pe_init.c's
/// ConfigureIOKit before any platform expert starts) publishes IOPlatformSerialNumber as this C string, and
/// IOPlatformExpert::publishPlatformUUIDAndSerial keeps a key that is already there. (Until 2026-12-05 the loader
/// wrote the Mac layout IODTPlatformExpert::createSystemSerialNumberString reads, bytes 13..21 then 0..3: on ARM that
/// published the serial's last three characters only, "A56" for ONEIOS16A56.)
pub fn serial_number_property(serial: &str) -> Option<[u8; 32]> {
    text_field(serial, 8)
}

/// The root's mlb-serial-number for `mlb`, 12 to 20 characters of A-Z and 0-9, NUL-padded to 32 bytes (None for any
/// other text).
pub fn mlb_property(mlb: &str) -> Option<[u8; 32]> {
    text_field(mlb, 12)
}

/// The root's model-number for `model`, 6 to 15 of A-Z, 0-9 and `/`, starting `M` and ending `/A`, NUL-padded to 32
/// bytes (None for any other text). MobileGestalt reads ModelNumber and the RegionInfo region from it.
pub fn model_number_property(model: &str) -> Option<[u8; 32]> {
    let s = model.as_bytes();
    if !(6..=15).contains(&s.len())
        || !model.starts_with('M')
        || !model.ends_with("/A")
        || !s.iter().all(|c| c.is_ascii_uppercase() || c.is_ascii_digit() || *c == b'/')
        || s.iter().filter(|c| **c == b'/').count() != 1
    {
        return None;
    }
    let mut p = [0u8; 32];
    p[..s.len()].copy_from_slice(s);
    Some(p)
}

/// NUL-pads an ASCII string of 1..=31 bytes to 32 bytes (Apple's `syscfg` root DT property layout).
pub fn padded32(text: &str) -> Option<[u8; 32]> {
    let s = text.as_bytes();
    if s.is_empty() || s.len() >= 32 || !s.iter().all(|b| b.is_ascii() && *b != 0) {
        return None;
    }
    let mut p = [0u8; 32];
    p[..s.len()].copy_from_slice(s);
    Some(p)
}

/// The root's `region-info` (e.g. `LL/A`), 3..=15 of A-Z, 0-9 and `/`, containing one `/`, NUL-padded to 32 bytes.
pub fn region_info_property(region: &str) -> Option<[u8; 32]> {
    let s = region.as_bytes();
    if !(3..=15).contains(&s.len())
        || !s.iter().all(|c| c.is_ascii_uppercase() || c.is_ascii_digit() || *c == b'/')
        || s.iter().filter(|c| **c == b'/').count() != 1
        || s[0] == b'/'
        || *s.last().unwrap() == b'/'
    {
        return None;
    }
    padded32(region)
}

/// The root's `regulatory-model-number` (e.g. `A3257`), 4..=12 of A-Z and 0-9 starting with `A`, NUL-padded to 32 bytes.
pub fn regulatory_model_property(reg: &str) -> Option<[u8; 32]> {
    let s = reg.as_bytes();
    if !(4..=12).contains(&s.len())
        || !reg.starts_with('A')
        || !s.iter().all(|c| c.is_ascii_uppercase() || c.is_ascii_digit())
    {
        return None;
    }
    padded32(reg)
}

/// Public Apple regulatory model identifier for a guest `model` string (no personal serial or IMEI).
pub fn default_regulatory_model(model: &str) -> &'static str {
    match model {
        "iPhone18,2" => "A3257",
        "iPhone10,6" => "A1865",
        _ => "A3257",
    }
}

/// /baseband device-imei for `imei`, 15 digits, NUL-padded to 32 bytes (None for any other text; the Luhn digit is
/// xnuhost's config check, oneios_switches::identity).
pub fn imei_property(imei: &str) -> Option<[u8; 32]> {
    let s = imei.as_bytes();
    if s.len() != 15 || !s.iter().all(u8::is_ascii_digit) {
        return None;
    }
    let mut p = [0u8; 32];
    p[..15].copy_from_slice(s);
    Some(p)
}

/// A text of `min` to 20 characters of A-Z and 0-9, NUL-padded to 32 bytes.
fn text_field(text: &str, min: usize) -> Option<[u8; 32]> {
    let s = text.as_bytes();
    if !(min..=20).contains(&s.len()) || !s.iter().all(|c| c.is_ascii_uppercase() || c.is_ascii_digit()) {
        return None;
    }
    let mut p = [0u8; 32];
    p[..s.len()].copy_from_slice(s);
    Some(p)
}

fn pair(a: u64, b: u64) -> [u8; 16] {
    let mut v = [0u8; 16];
    v[..8].copy_from_slice(&a.to_le_bytes());
    v[8..].copy_from_slice(&b.to_le_bytes());
    v
}

fn words(values: &[u64]) -> Vec<u8> {
    values.iter().flat_map(|v| v.to_le_bytes()).collect()
}

impl Machine {
    /// Fills the windows for `ncpu` CPUs and the given devices from the BOARD_* layout.
    pub fn board(&mut self, ncpu: u32, kinds: &[DeviceKind]) {
        self.ncpu = ncpu;
        // Affinity0, as crosvm numbers its vCPUs
        for (i, reg) in self.cpu_reg.iter_mut().enumerate().take(ncpu as usize) {
            *reg = i as u32;
        }
        self.armio_base = BOARD_ARMIO_BASE;
        self.armio_size = BOARD_ARMIO_SIZE;
        self.gic_dist = BOARD_GIC_DIST;
        self.gic_dist_size = BOARD_GIC_DIST_SIZE;
        self.gic_redist = BOARD_GIC_REDIST;
        self.gic_redist_stride = BOARD_GIC_STRIDE;
        self.gic_redist_size = BOARD_GIC_STRIDE * u64::from(ncpu.max(1));
        self.uart_base = BOARD_UART;
        self.uart_size = BOARD_UART_SIZE;
        self.psci_method = Some(Psci::Hvc);
        self.devices = kinds
            .iter()
            .take(MAX_DEVICES)
            .enumerate()
            .map(|(i, &kind)| Device {
                kind,
                base: BOARD_VIRTIO + i as u64 * BOARD_VIRTIO_SIZE,
                size: BOARD_VIRTIO_SIZE,
            })
            .collect();
        self.host_io_base = BOARD_IO_BASE;
        self.host_io_size = BOARD_IO_SIZE;
    }

    /// The guest's stable addresses, from its unique chip ID.
    pub fn mac(&self, which: Mac) -> [u8; 6] {
        const SALT: [u8; 3] = [0, 0x5a, 0x69];
        let seed = match self.chip_id {
            Some(c) if c.unique != 0 => c.unique,
            _ => 0x4f6e_6569,
        };
        // 02:d7 locally administered
        [0x02, 0xd7, (seed >> 24) as u8 ^ SALT[which as usize], (seed >> 16) as u8, (seed >> 8) as u8, seed as u8]
    }

    fn check(&self) -> Result<(), Error> {
        if self.serial_number.as_deref().is_some_and(|s| serial_number_property(s).is_none()) {
            return Err(Error("the serial number must be 8 to 20 characters of A-Z and 0-9"));
        }
        if self.mlb_serial_number.as_deref().is_some_and(|s| mlb_property(s).is_none()) {
            return Err(Error("the MLB serial must be 12 to 20 characters of A-Z and 0-9"));
        }
        if self.imei.as_deref().is_some_and(|s| imei_property(s).is_none()) {
            return Err(Error("the IMEI must be 15 digits"));
        }
        if self.region_info.as_deref().is_some_and(|s| region_info_property(s).is_none()) {
            return Err(Error("region-info must be 3 to 15 of A-Z, 0-9 and one '/'"));
        }
        if self.regulatory_model_number.as_deref().is_some_and(|s| regulatory_model_property(s).is_none()) {
            return Err(Error("regulatory-model-number must be 4 to 12 of A-Z and 0-9 starting with 'A'"));
        }
        if self.ncpu == 0 || self.ncpu as usize > MAX_CPUS {
            return Err(Error("1 to 8 CPUs"));
        }
        if self.timebase_hz == 0 {
            return Err(Error("the timebase frequency is missing"));
        }
        if (self.dram_base | self.dram_size) & 0x3fff != 0 {
            return Err(Error("the RAM base and size must be 16 KiB aligned"));
        }
        if self.armio_base == 0 {
            return Err(Error("the arm-io base must not be 0"));
        }
        if self.ncpu > 1 && self.psci_method.is_none() {
            return Err(Error("more than one CPU needs a PSCI conduit"));
        }
        if self.gic_redist_size < self.gic_redist_stride * u64::from(self.ncpu) {
            return Err(Error("the redistributor window is smaller than one frame per CPU"));
        }
        let armio_end = self.armio_base + self.armio_size;
        let outside = |base: u64, size: u64| base < self.armio_base || base + size > armio_end;
        if outside(self.gic_dist, self.gic_dist_size) || outside(self.gic_redist, self.gic_redist_size) {
            return Err(Error("a GIC window lies outside the arm-io window"));
        }
        if self.devices.iter().any(|d| outside(d.base, d.size)) {
            return Err(Error("a device window lies outside the arm-io window"));
        }
        if self.panic_size != 0 && (self.panic_base | self.panic_size) & 0x3fff != 0 {
            return Err(Error("the panic region must be 16 KiB aligned"));
        }
        Ok(())
    }

    /// Builds the tree; fails for a machine that cannot be described.
    pub fn tree(&self) -> Result<Node, Error> {
        self.check()?;
        let id = self.identity.as_ref();
        let id_product = id.and_then(|i| i.child("product"));
        if let Some(i) = id {
            if id_product.is_none() || i.get("model").is_none() || i.get("target-type").is_none() {
                return Err(Error("the identity tree has no model, target-type or /product"));
            }
        }

        let mut root = Node::new("device-tree");
        let mut compatible = Vec::new();
        if let Some(i) = id {
            root.put("model", &i.get("model").unwrap().value);
            root.put("target-type", &i.get("target-type").unwrap().value);
            // The device's board name first: libMobileGestalt reads the first entry as the hardware model, and
            // CoreMotion, the audio server and MediaExperience key their per-board tables on it.
            if let Some(p) = i.get("compatible") {
                let n = xh_core::text::until_nul(&p.value).len();
                if n != 0 && n + 1 < 160 - 32 {
                    compatible.extend_from_slice(&p.value[..n]);
                    compatible.push(0);
                }
            }
        } else {
            root.put_str("model", self.model.as_deref().unwrap_or("oneios-xnuhost"));
            // The board (24A446's DeviceTree: target-type "V54" for the iPhone18,2). iOS names its jetsam properties
            // by it: without it runningboardd logs "Can't find jetsamproperties
            // ('/System/Library/LaunchDaemons/com.apple.jetsamproperties' | '' | 'plist')" (a PC boot, 2026-11-15)
            // and has none of com.apple.jetsamproperties.V54.plist's bands and limits.
            if let Some(t) = &self.target_type {
                root.put_str("target-type", t);
            }
        }
        compatible.extend_from_slice(b"oneios,xnuhost\0");
        root.put("compatible", compatible);
        // The serial number Settings shows (xnuhost: an iOS 16.5 image set's, or identity-serial=; a made-up value, never
        // an Apple serial in the repo).
        if let Some(p) = self.serial_number.as_deref().and_then(serial_number_property) {
            root.put("serial-number", p);
        }
        // The device-identity profile (xnuhost's identity-mlb=; docs/userland.md "The device identity").
        if let Some(p) = self.mlb_serial_number.as_deref().and_then(mlb_property) {
            root.put("mlb-serial-number", p);
        }
        // identity-model=: the root's model-number (MobileGestalt ModelNumber/RegionInfo, About "Model Number").
        if let Some(p) = self.model_number.as_deref().and_then(model_number_property) {
            root.put("model-number", p);
        }
        // Opt-in production-fused root identity metadata (identity-production-fuses=1; ported from
        // brunostjohn/ios-on-switch-lmao 9f681c3358): region-info (LL/A) and public regulatory-model-number.
        let effective_model = id
            .and_then(|i| i.get("model"))
            .and_then(|p| std::str::from_utf8(xh_core::text::until_nul(&p.value)).ok())
            .or(self.model.as_deref())
            .unwrap_or("oneios-xnuhost");
        if let Some(p) = self
            .region_info
            .as_deref()
            .and_then(region_info_property)
            .or_else(|| self.production_fuses.then(|| padded32("LL/A").unwrap()))
        {
            root.put("region-info", p);
        }
        if let Some(p) = self
            .regulatory_model_number
            .as_deref()
            .and_then(regulatory_model_property)
            .or_else(|| self.production_fuses.then(|| padded32(default_regulatory_model(effective_model)).unwrap()))
        {
            root.put("regulatory-model-number", p);
        }
        root.put_u32("#address-cells", 2);
        root.put_u32("#size-cells", 2);

        self.chosen(root.add("chosen"))?;
        let cpus = root.add("cpus");
        for i in 0..self.ncpu as usize {
            let cpu = cpus.add(&format!("cpu{i}"));
            cpu.put_str("state", if i == 0 { "running" } else { "waiting" });
            cpu.put_u32("reg", self.cpu_reg[i]);
            cpu.put_str("device_type", "cpu");
            cpu.put_str("compatible", "arm,armv8");
            cpu.put_u32("timebase-frequency", self.timebase_hz);
            // An AMP kernel panics on a CPU of no cluster type, so every cpu node carries one.
            cpu.put_str("cluster-type", if self.cpu_cluster[i] == Cluster::E { "E" } else { "P" });
        }
        if self.ncpu > 1 {
            let psci = root.add("psci");
            psci.put_str("compatible", "arm,psci-1.0");
            psci.put_str("method", self.psci_method.unwrap().name());
        }
        if self.panic_size != 0 {
            root.add("pram").put("reg", pair(self.panic_base, self.panic_size));
        }
        self.defaults(root.add("defaults"));
        root.add("options");

        // bluetoothd finds its controller by name; transport-encoding 10 is the virtual transport.
        let bt = root.add("bluetooth");
        bt.put_str("device_type", "bluetooth");
        bt.put_u32("transport-encoding", 10);
        let bt_mac = if self.bt_transport != 0 {
            bt.put_u32("transport-encoding", self.bt_transport);
            if self.bt_speed != 0 {
                bt.put_u32("transport-speed", self.bt_speed);
            }
            self.bt_mac
        } else {
            self.mac(Mac::Bluetooth)
        };
        bt.put("local-mac-address", bt_mac);
        // The three addresses the userland's boot contract requires, each stable for one unique chip ID.
        let chosen = root.add("chosen");
        chosen.put("mac-address-bluetooth0", bt_mac);
        chosen.put("mac-address-wifi0", self.mac(Mac::Wifi));
        chosen.put("mac-address-ethernet0", self.mac(Mac::Ethernet));

        let buttons = root.add("buttons");
        buttons.put_str("compatible", "buttons");
        buttons.put_str("device_type", "buttons");
        buttons.put("button-names", b"hold\0voldown\0volup\0");
        buttons.put_u32("home-button-type", 2);

        let cameras = if self.devices.iter().any(|d| d.kind == DeviceKind::Camera) {
            self.cameras & (CAMERA_REAR | CAMERA_FRONT)
        } else {
            0
        };
        self.product(root.add("product"), id_product, cameras);
        // xnuhost's identity-imei=: /baseband device-imei only (the node an iPhone keeps its IMEI in).
        if self.native_cellular {
            let bb = root.add("baseband");
            bb.put_str("compatible", "baseband,n41");
            bb.put_str("device_type", "baseband");
            bb.put_u32("class", 3);
            bb.put_u32("imeisv", 13);
        }
        if let Some(p) = self.imei.as_deref().and_then(imei_property) {
            root.add("baseband").put("device-imei", p);
        }
        self.arm_io(root.add("arm-io"), cameras)?;
        Ok(root)
    }

    fn chosen(&self, chosen: &mut Node) -> Result<(), Error> {
        chosen.put("random-seed", self.random_seed);
        if let Some(c) = self.chip_id {
            chosen.put_u64("unique-chip-id", c.unique);
            chosen.put_u32("chip-id", c.chip);
        }
        chosen.put_str("osenvironment", "main");
        // Default (production_fuses == false): dev-fused (0) so mobileactivationd hactivates natively without shims.
        // Opt-in (identity-production-fuses=1): report production-fused globally (all 5 keys = 1); requires
        // liboneios-activation.dylib staged alongside oneios-appleid-compat=1 so mobileactivationd stays activated.
        let prod = u32::from(self.production_fuses);
        chosen.put_u32("certificate-production-status", prod);
        chosen.put_u32("effective-production-status-ap", prod);
        chosen.put_u32("certificate-security-mode", 1);
        if self.production_fuses {
            chosen.put_u32("effective-security-mode-ap", 1);
        }
        chosen.put_u32("effective-security-mode-sep", 1);
        let any_ramdisk = self.ramdisk || self.packed_ramdisk;
        if any_ramdisk {
            chosen.put_u32("ephemeral-storage", 1);
        }
        chosen.put_u64("dram-base", self.dram_base);
        chosen.put_u64("dram-size", self.dram_size);
        chosen.put_str("crypto-hash-method", "sha2-384");
        if let Some(uuid) = &self.root_volume_uuid {
            let uuid = uuid.split('\0').next().unwrap_or("");
            if uuid.len() > 39 {
                return Err(Error("root volume UUID too long"));
            }
            let upper: String =
                uuid.chars().map(|c| if ('a'..='f').contains(&c) { c.to_ascii_uppercase() } else { c }).collect();
            let matching = format!(
                "<dict><key>IOProviderClass</key><string>IOMedia</string><key>IOPropertyMatch</key>\
                 <dict><key>UUID</key><string>{upper}</string></dict></dict>"
            );
            chosen.put_str("root-matching", &matching);
        }
        chosen.put_u32("amfi-only-platform-code", 1);
        // What iBoot writes: 0 = nothing locks the kernel's text (no CTRR under a host or a hypervisor). xnu-12377
        // asserts that it was given before DTrace's SDT probes ask ml_unsafe_kernel_text (bsd_init -> sdt_init).
        chosen.put_u32("kernel-ctrr-to-be-enabled", 0);
        if self.panic_size != 0 {
            chosen.put_u32("embedded-panic-log-size", self.panic_size as u32);
        }
        if let Some(fixups) = self.text_fixups.as_ref().filter(|f| !f.is_empty()) {
            chosen.put("text-fixups", fixups);
        }
        let image = nvram_proxy();
        chosen.put_u32("nvram-bank-size", image.len() as u32);
        chosen.put_u32("nvram-bank-count", 1);
        chosen.put_u32("nvram-current-bank", 0);
        chosen.put("nvram-proxy-data", image);
        let map = chosen.add("memory-map");
        if any_ramdisk {
            map.put(if self.packed_ramdisk { "PackedRAMDisk" } else { "RAMDisk" }, [0u8; 16]);
        }
        // iOS 16's kernel reads the ramdisk's address from RAMDisk1 (port-a56, docs/a56.md); 27's never sees this
        // node.
        if self.ramdisk1 && any_ramdisk {
            map.put("RAMDisk1", [0u8; 16]);
        }
        for (wanted, name) in
            [(self.trust_cache, "TrustCache"), (self.gpu_addon, "GpuAddon"), (self.root_policies, "RootPolicies")]
        {
            if wanted {
                map.put(name, [0u8; 16]);
            }
        }
        chosen.add("manifest-properties");
        if self.display_scale != 0 {
            // The UI scale: MobileGestalt's main-screen-scale. The display driver publishes the same two words and
            // refuses to start its scale policy on a value that differs (LegacyDisplayProbe.cpp publishOrMatchWord).
            chosen.put_u32("display-scale", self.display_scale);
            chosen.put_u32("display-rotation", 0);
        }
        if self.host_vector != 0 {
            let host = chosen.add("xnuhost");
            host.put_u32("abi", xnuhost_abi::XH_ABI_VERSION);
            host.put_u64("vector", self.host_vector);
            host.put("io-aperture", pair(self.host_io_base, self.host_io_size));
            host.put_u64("user-va-limit", self.user_va_limit);
            host.put_u32("host-page-size", self.host_page_size);
            if self.display_width != 0 && self.display_height != 0 {
                host.put_u32("display-width", self.display_width);
                host.put_u32("display-height", self.display_height);
                host.put_u32("display-scale", self.display_scale);
                host.put_u32("display-hz", self.display_hz);
            }
        }
        Ok(())
    }

    fn defaults(&self, defaults: &mut Node) {
        defaults.put_u32("sleep-disabled", 1);
        // XNU publishes this as kern.hv_vmm_present; 24A446's bluetoothd then skips chip initialisation, and its
        // power init succeeds only with transport 10, its own simulated controller (docs/hardware.md 4, "The virtual
        // transport").
        defaults.put_u32("vmm-present", 1);
        // The vnode limit XNU sizes from memory, (bytes / 64 KiB) + 1024: without it the BCM2837 configuration clips
        // it to 1024 and the vnode jetsam kills every idle process.
        defaults.put_u32("kern.maxvnodes", (self.dram_size / 0x10000 + 1024) as u32);
        // The I/O throttle an iPhone18,2 has (XNU throttle_init_throttle_window/_period read these before any disk
        // opens). The hosted disks answer DKIOCISSOLIDSTATE 0 (`spec_open : ... isssd is (0)`), so XNU took its
        // rotating-disk table: a utility (tier 2) I/O slept 85 ms and a background (tier 3) I/O 200 ms, within 500 ms
        // of any foreground I/O on the same disk, while the iPhone's NAND gets the SSD table (5, 15, 25 ms) and its
        // DeviceTree /defaults (24A446) sets kern.io_throttle_period_tier3 20 and kern.io_throttle_window_tier3 100.
        // These are the iPhone's effective values, whatever the disk answers; the tier 1 and tier 2 windows (25, 100
        // ms) are XNU's on both.
        defaults.put_u32("kern.io_throttle_period_tier1", 5);
        defaults.put_u32("kern.io_throttle_period_tier2", 15);
        defaults.put_u32("kern.io_throttle_period_tier3", 20);
        defaults.put_u32("kern.io_throttle_window_tier3", 100);
        // ram-view= (xnuhost): the per-process memory limits an iPhone18,2 has, from its own device tree (24A446's
        // DeviceTree /defaults: kern.max_task_pmem 3376, kern.entitled_max_task_pmem 6144,
        // kern.entitled_dev_max_task_pmem 6656 MB, for its 12 GiB), scaled by the view. XNU reads them in task_init
        // (max_task_footprint) and memorystatus_init (the entitled raise of apps with
        // com.apple.developer.kernel.increased-memory-limit). A footprint counts the task's compressed pages too
        // (phys_footprint), so these are limits on what the compressor holds as well. Without the view: the
        // iPhone18,2's own default task limit (kern.max_task_pmem 3376 MB; before 2026-11-15 the tree had none, so a
        // task with no limit of its own from launchd or RunningBoard had none at all) and no entitled raise, as
        // before.
        if self.view_size == 0 {
            defaults.put_u32("kern.max_task_pmem", 3376);
        } else {
            const LIMITS: [(&str, u64); 3] = [
                ("kern.max_task_pmem", 3376),
                ("kern.entitled_max_task_pmem", 6144),
                ("kern.entitled_dev_max_task_pmem", 6656),
            ];
            for (name, mb) in LIMITS {
                defaults.put_u32(name, (mb * (self.view_size >> 20) / (12 << 10)) as u32);
            }
        }
    }

    /// What [`Machine::memory_class`] writes as /product device-perf-memory-class: (the class, its width in bytes), None
    /// when off. Auto: the class of the RAM the device is said to have (view_size, xnuhost's ram-view=, else the
    /// kernel's window dram_size: the RAM less the frame, the GPU and the media pools), at most Apple's own class (the
    /// identity tree's, else [`IPHONE_MEMORY_CLASS`]) by size; a fixed class likewise at most Apple's.
    pub fn memory_class_value(&self, id_product: Option<&Node>) -> Option<(u32, usize)> {
        let own = identity_memory_class(id_product);
        let most = own.map_or(IPHONE_MEMORY_CLASS, |(v, _)| v);
        let width = own.map_or(4, |(_, w)| w);
        let ram_mib = if self.view_size != 0 { self.view_size } else { self.dram_size } >> 20;
        let value = match self.memory_class {
            MemoryClass::Off => return None,
            MemoryClass::Auto => memory_class_of(ram_mib, most),
            MemoryClass::Fixed(v) => memory_class_of(memory_class_mib(v).map_or(0, u64::from), most),
        };
        Some((value, width))
    }

    fn product(&self, product: &mut Node, id_product: Option<&Node>, cameras: u32) {
        if let Some(idp) = id_product {
            for p in idp.props.iter().filter(|p| !product_dropped(&p.name)) {
                if p.name == b"graphics-featureset-fallbacks" {
                    set_featuresets(product, &p.name, &p.value, self.astc);
                } else {
                    product.set(&p.name, &p.value).expect("a parsed property name fits");
                }
            }
            product.put_str("artwork-display-gamut", self.display_gamut.as_deref().unwrap_or("P3"));
            let audio = product.add("audio");
            audio.put_u32("wireless-splitter", 1);
            if let Some(acoustic) = idp.child("audio").and_then(|a| a.get("acoustic-id")) {
                audio.put("acoustic-id", &acoustic.value);
            }
        } else {
            product.put_str("product-name", "OneiOS guest");
            // The product (xnuhost: the iPhone X's for an iOS 16.5 image set, the iPhone18,2's for iOS 27): MobileGestalt
            // finds it by product-id (MGIsDeviceOfType compares it) and reads the marketing name and the description from
            // /product (product-name, product-description).
            if let Some(id) = &self.product_id {
                product.put("product-id", id);
                product.put_str("product-description", "OneiOS guest");
            }
            // No identity tree (the phone's image set has none): the iPhone18,2 answers that CoreUI asks
            // MobileGestalt for (kMGArtworkDeviceIdiom, kMGArtworkDisplayGamut, kMGArtworkGraphicsFeatureSetClass, the
            // subtype). Without them every app logged `CUICatalog: couldn't get 'kMGArtworkDeviceIdiom' from
            // MGCopyAnswer got '{ArtworkDeviceScaleFactor = 3}'`, its asset catalogs chose no image, and UIKit probed
            // loose files for each image on every redraw (_UIImageCollectImagePathsForPath: about 6000 faccessat a
            // second in Spotlight, Notes and WebSheet, 105% of a core, keys waiting for the main thread; the phone,
            // 2026-11-22). The values are 24A446's V54 device tree's /product, with this host's choices: the gamut is
            // the display's (sRGB unless display_gamut says so: the helper tags the frames sRGB), and the GPU
            // fallbacks lose APPLE2 and MTL2,2 as with an identity unless astc (set_featuresets).
            product.put_str("artwork-device-idiom", "phone");
            // The subtype names the artwork and the layout metrics: the panel's own (2340 for a 1080x2340 panel, the
            // iPhone 12/13 mini's grid) unless the host says otherwise; 2868 (the iPhone18,2's Pro Max) for every
            // other panel, as before.
            let subtype = if self.artwork_subtype != 0 {
                self.artwork_subtype
            } else if (self.display_width, self.display_height) == (1080, 2340) {
                2340
            } else {
                2868
            };
            product.put_u32("artwork-device-subtype", subtype);
            product.put_str("artwork-display-gamut", self.display_gamut.as_deref().unwrap_or("sRGB"));
            product.put_str("artwork-dynamic-displaymode", "0");
            product.put_str("graphics-featureset-class", "APPLE10");
            set_featuresets(
                product,
                b"graphics-featureset-fallbacks",
                b"APPLE9:APPLE8:APPLE7:APPLE6:APPLE5:APPLE4:APPLE3:APPLE3v1:APPLE2:APPLE1:GLES2,0\0",
                self.astc,
            );
        }
        // The artwork scale follows the UI scale (the identity tree's is the iPhone panel's 3). The artwork subtype is
        // the identity's own, or (no identity) the panel's: 2340 on a 1080x2340 panel (the iPhone 12/13 mini's grid),
        // else 2868 (the iPhone18,2's). docs/userland.md, "The artwork answers".
        if self.display_scale != 0 {
            product.put_u32("artwork-scale-factor", self.display_scale);
        }
        // The panel's corners, in points: two little-endian u32s (the radius, then 1, as the V54 tree has 62 and 1 on
        // the Pro Max). iOS insets the status bar and masks the screen by it; an identity tree's own value stays
        // unless corner-radius= was given (xnuhost's config.corner_radius, the host phone's row).
        if self.corner_radius != 0 {
            let mut v = [0u8; 8];
            v[..4].copy_from_slice(&self.corner_radius.to_le_bytes());
            v[4..].copy_from_slice(&1u32.to_le_bytes());
            product.put("display-corner-radius", v);
        }

        // /product island-notch-location (24A446 V54's is the u32 144): a non-zero value tells the userland's
        // s25u-ui addon (`liboneios-s25u-ui.dylib`, its `dt_has_island`: a CFData of 4 bytes, the first u32
        // read little-endian and compared to zero) that the guest has a Dynamic Island, so it hooks
        // SpringBoard's SBSystemAperture instead of drawing its static fallback pill. An identity tree's own
        // value stays.
        if product.get("island-notch-location").is_none() {
            product.put_u32("island-notch-location", 144);
        }
        // CoreUI's memory class (ONEIOS_MEMORY_CLASS, off by default: an identity tree's own value stays, a tree without
        // one has none). CoreUI sizes its caches by it; Apple's 12 is the 12 GB iPhone's, not a VM's. Written in the
        // width the identity's property has (4 bytes without one).
        if let Some((value, width)) = self.memory_class_value(id_product) {
            product.put("device-perf-memory-class", &u64::from(value).to_le_bytes()[..width]);
        }
        // /product udid-version (xnuhost's identity-udid-version=): 2 as on the iPhone18,2, so MobileGestalt's
        // UniqueDeviceID is CHIPID-ECID. An identity tree's own value stays unless it is given.
        if let Some(v) = self.udid_version {
            product.put_u32("udid-version", v);
        }
        product.put_str("model", "oneios,xnuhost");
        // The cameras (with the camera device only, so a host without one keeps the tree it had). 24A446's
        // libMobileGestalt answers video-camera from /product/camera being there (no property of it is needed;
        // iOSPlus10 adds it empty), and HWModelDescriptionForCamera (= ...ForAnalytics, ...ForAudio, ...ForPowerPerf,
        // ...ForAutomatedTesting) from /product unique-model. CMCapture's FigCaptureGetModelSpecificName takes that
        // answer less "AP" as the folder of its per-model tables (CMCapture.framework/V54/AVCaptureSession.plist,
        // CameraSetup.plist, ...); without it the name was NULL and every built-in source failed (iOS's log,
        // 2026-11-22: Fig assert "modelSpecificAVCaptureSessionPlist" at FigCaptureSourceBackingsProvider.m:2316, err
        // -12780, "Created 0 in-memory built-in backings").
        // The name is not the iPhone18,2's own "V54AP" by default: AVFCapture's AVGestalt (in audiomxd too) finds V54 in
        // its table of 41 iPhone models and answers its webcam key true, VirtualAudio's RoutingSettings_N71 then builds
        // a webcam subport whose DSP list exists only with input processing on (here it is off), its precondition
        // fails, and VirtualAudio never starts: no speaker, no volume, no haptics (iOS's log, v0.1.16, 2026-11-23: "Need
        // valid DSPConfig for webcam recording", VA Init Status: 1). CAMERA_MODEL ("ONEIOSV54AP") is in no such table,
        // so AVGestalt answers as with no name, and the hosted kernel (0088) shows CMCapture.framework/ONEIOSV54 as a
        // link to the sealed V54 folder. self.unique_model (xnuhost's camera-model=) wins; without it an identity
        // tree's /product keeps its own.
        if cameras != 0 {
            let cam = product.add("camera");
            if cameras & CAMERA_REAR != 0 {
                cam.put_u32("flash", 1);
            }
            if self.unique_model.is_some() || product.get("unique-model").is_none() {
                product.put_str("unique-model", self.unique_model.as_deref().unwrap_or(CAMERA_MODEL));
            }
        }
    }

    fn arm_io(&self, io: &mut Node, cameras: u32) -> Result<(), Error> {
        let reg = |n: &mut Node, base: u64, size: u64| n.put("reg", pair(base - self.armio_base, size));
        io.put_str("device_type", "arm-io");
        io.put_u32("#address-cells", 2);
        io.put_u32("#size-cells", 2);
        io.put("ranges", words(&[0, self.armio_base, self.armio_size]));
        let intc = io.add("intc");
        intc.put_str("compatible", "arm,gic-v3");
        intc.put(
            "reg",
            words(&[
                self.gic_dist - self.armio_base,
                self.gic_dist_size,
                self.gic_redist - self.armio_base,
                self.gic_redist_size,
            ]),
        );
        intc.put_u64("redistributor-stride", self.gic_redist_stride);
        // launchd loads wifid only where the tree has a node named wlan; no driver matches it.
        io.add("wlan").put_str("device_type", "wlan");
        // MobileGestalt answers rear-facing-camera from IODeviceTree:/arm-io/isp camera-rear, front-facing-camera from
        // its camera-front, and still-camera (Camera.app's SBAppTags: SpringBoard shows the app only with it) from
        // either. The iPhone18,2's values are 1 (u32). No compatible and no device_type: no driver matches the node
        // (the camera's driver is drivers/camera on /arm-io/camera, and CMCapture finds it by the AppleH9CamIn class,
        // not by this node).
        if cameras != 0 {
            let isp = io.add("isp");
            if cameras & CAMERA_REAR != 0 {
                isp.put_u32("camera-rear", 1);
            }
            if cameras & CAMERA_FRONT != 0 {
                isp.put_u32("camera-front", 1);
            }
        }

        let (mut blocks, mut inputs) = (0, 0);
        for (i, d) in self.devices.iter().enumerate() {
            let (name, compat) = match d.kind {
                DeviceKind::Block => {
                    blocks += 1;
                    (format!("virtio-mmio-{}", blocks - 1), "virtio,mmio")
                }
                DeviceKind::DataStore => ("data-store".into(), "droidvm,data-store"),
                DeviceKind::Input => {
                    inputs += 1;
                    (format!("input-{}", inputs - 1), "droidvm,virtio-input")
                }
                DeviceKind::Net => ("net".into(), "droidvm,net"),
                DeviceKind::Gpu => ("virtio-gpu".into(), "droidvm,virtio-gpu"),
                DeviceKind::Snd => ("virtio-snd".into(), "droidvm,virtio-snd"),
                DeviceKind::Bridge => ("bridge".into(), "oneios,bridge"),
                DeviceKind::Camera => ("camera".into(), "oneios,camera"),
                DeviceKind::Media => ("virtio-media-0".into(), "droidvm,virtio-media"),
            };
            if io.child(&name).is_some() {
                return Err(Error("two devices of a kind that has one node"));
            }
            let n = io.add(&name);
            n.put_str("compatible", compat);
            reg(n, d.base, d.size);
            n.put("dma-coherent", b"");
            // The line of the window on the board's GIC: SPI INTID 32 + its index, under the name UniXNU-droidvm's
            // transports read. Not "interrupts": the tree has no interrupt-controller node (ArmCpu owns the GIC), and
            // IOKit's IODTMapOneInterrupt walks the parents of a node with "interrupts" forever looking for one.
            n.put_u32("droidvm,intid", BOARD_VIRTIO_SPI + i as u32);
            if d.kind == DeviceKind::Gpu && self.gpu_pool_size != 0 {
                n.put("drm-host-pool", pair(self.gpu_pool_base, self.gpu_pool_size));
            }
            if d.kind == DeviceKind::Media && self.media_pool_size != 0 {
                n.put("media-host-pool", pair(self.media_pool_base, self.media_pool_size));
            }
        }
        if self.cpufreq_size != 0 {
            let freq = io.add("cpufreq");
            freq.put_str("compatible", "oneios,cpufreq");
            reg(freq, self.cpufreq_base, self.cpufreq_size);
        }
        // XNU's PL011 console finds the node named "uart0" at soc_base + reg.
        if self.uart_size != 0 {
            let uart = io.add("uart0");
            uart.put_str("compatible", "arm,pl011");
            reg(uart, self.uart_base, self.uart_size);
        }
        Ok(())
    }
}

const FNV_PRIME: u64 = 0x100_0000_01b3;
const FNV_OFFSET: u64 = 0xcbf2_9ce4_8422_2325;

fn fnv(mut h: u64, data: &[u8]) -> u64 {
    for &b in data {
        h ^= b as u64;
        h = h.wrapping_mul(FNV_PRIME);
    }
    h
}

/// What changes from boot to boot, or with the RAM xnuhost got this time: never part of the identity.
fn boot_to_boot(name: &[u8]) -> bool {
    const NAMES: [&str; 6] =
        ["random-seed", "dram-base", "dram-size", "drm-host-pool", "media-host-pool", "oneios-identity"];
    NAMES.iter().any(|n| n.as_bytes() == name)
}

/// A node's properties (less boot_to_boot and, with `prefix`, only those that start with it) and, with `deep`, its
/// children's, in the tree's order.
fn hash_node(mut h: u64, n: &Node, deep: bool, prefix: Option<&str>) -> u64 {
    let hashed = |p: &&Prop| !boot_to_boot(&p.name) && prefix.is_none_or(|x| p.name.starts_with(x.as_bytes()));
    for p in n.props.iter().filter(hashed) {
        h = fnv(h, &p.name);
        h = fnv(h, &(p.value.len() as u32).to_ne_bytes());
        h = fnv(h, &p.value);
    }
    if deep {
        h = fnv(h, &(n.children.len() as u32).to_ne_bytes());
        for c in &n.children {
            h = hash_node(h, c, true, None);
        }
    }
    h
}

/// The identity MobileGestalt answers from and keeps in its cache, as one number: FNV-1a 64 (names, lengths and
/// values, in the tree's order) of the root's own properties, the /product, /arm-io, /buttons and /bluetooth subtrees,
/// /chosen's own properties and /chosen/xnuhost's display-* ones. Nothing that changes from boot to boot is in it: not
/// random-seed, dram-base, dram-size, the GPU and media pools, /chosen's memory map, xnuhost's vector, /defaults (its
/// limits follow the RAM), nor oneios-identity itself. Call it on the finished tree (after a shipped tree's nodes are
/// merged).
pub fn identity_hash(tree: &Node) -> u64 {
    let mut h = hash_node(FNV_OFFSET, tree, false, None); // the root's own properties
                                                          // Each part with a marker byte first, so that a missing node and an empty one differ.
    for part in ["product", "arm-io", "buttons", "bluetooth"] {
        let n = tree.child(part);
        h = fnv(h, if n.is_some() { b"+" } else { b"-" });
        if let Some(n) = n {
            h = hash_node(h, n, true, None);
        }
    }
    // /chosen's own properties (the chip ID, the MAC addresses, display-scale, the root's volume, ...) and the display
    // mode of /chosen/xnuhost; not its memory map (addresses of this boot) nor the host vector (xnuhost's own ASLR).
    // /baseband (identity-imei=) only when present: a tree without one keeps the number it had.
    if let Some(n) = tree.child("baseband") {
        h = fnv(h, b"+baseband");
        h = hash_node(h, n, true, None);
    }
    let chosen = tree.child("chosen");
    let host = chosen.and_then(|c| c.child("xnuhost"));
    h = fnv(h, if chosen.is_some() { b"+" } else { b"-" });
    if let Some(c) = chosen {
        h = hash_node(h, c, false, None);
    }
    h = fnv(h, if host.is_some() { b"+" } else { b"-" });
    if let Some(x) = host {
        h = hash_node(h, x, false, Some("display-"));
    }
    h
}

/// [`identity_hash`], also written as /chosen oneios-identity (8 bytes): hosted 0084 removes MobileGestalt's cache
/// only when it changed.
pub fn identity(tree: &mut Node) -> u64 {
    let h = identity_hash(tree);
    tree.add("chosen").put_u64("oneios-identity", h);
    h
}

#[cfg(test)]
mod memory_class_tests {
    use super::*;

    const MIB: u64 = 1 << 20;

    fn machine(class: MemoryClass, dram_mib: u64) -> Machine {
        let mut m = Machine { memory_class: class, ..Machine::default() };
        m.board(2, &[DeviceKind::Block, DeviceKind::Input]);
        m.timebase_hz = 19_200_000;
        m.dram_base = 0x8_0000_4000;
        m.dram_size = dram_mib * MIB;
        m.model = Some("iPhone18,2".into());
        m.host_vector = 0x20_0010_0000;
        m.user_va_limit = 0x7e_0000_0000;
        m.host_page_size = 4096;
        m
    }

    fn class_in(t: &Node) -> Option<Vec<u8>> {
        t.child("product").and_then(|p| p.get("device-perf-memory-class")).map(|p| p.value.clone())
    }

    /// An identity tree (the iPhone's own decoded DeviceTree) whose /product has `class` in `width` bytes.
    fn identity(class: u64, width: usize) -> Node {
        let mut id = Node::new("device-tree");
        id.put_str("model", "iPhone18,2");
        id.put_str("target-type", "V54");
        id.add("product").put("device-perf-memory-class", &class.to_le_bytes()[..width]);
        id
    }

    /// Every tier of CoreUI's table (_gThemeMemoryPerformanceClasses), and the RAM between them: the largest class the
    /// RAM holds, at most Apple's 12 (YumikoHayamato/OneiOS take23's sizes).
    #[test]
    fn every_tier() {
        let want = [
            (0, 0),
            (512, 0),
            (1023, 0),
            (1024, 1),
            (1535, 1),
            (1536, 15),
            (2047, 15),
            (2048, 2),
            (3071, 2),
            (3072, 4),
            (4095, 4),
            (4096, 3),
            (4352, 3),
            (4608, 3),
            (5120, 3),
            (5632, 3),
            (6143, 3),
            (6144, 6),
            (6656, 6),
            (7168, 6),
            (8191, 6),
            (8192, 8),
            (9215, 8),
            (9216, 9),
            (12287, 9),
            (12288, 12),
            (16384, 12),
            (65536, 12),
        ];
        for (ram, class) in want {
            assert_eq!(memory_class_of(ram, IPHONE_MEMORY_CLASS), class, "{ram} MiB");
        }
        // Unbounded (Apple's 16, or a bound the table does not hold): the 16 GB class is reachable.
        assert_eq!(memory_class_of(16384, 16), 16);
        assert_eq!(memory_class_of(16384, 7), 16);
        // A smaller Apple class bounds by size: 6 (6 GB) keeps 8 GiB at 6, and 4 (3 GB) keeps 4 GiB at 4, not 3.
        assert_eq!(memory_class_of(8192, 6), 6);
        assert_eq!(memory_class_of(4096, 4), 4);
        assert_eq!(memory_class_of(4096, 3), 3);
        // The sizes: the value is not the GiB.
        let sizes = [(0, 512), (1, 1024), (15, 1536), (2, 2048), (4, 3072), (3, 4096), (6, 6144), (8, 8192), (9, 9216)];
        for (v, mib) in sizes.into_iter().chain([(12, 12288), (16, 16384)]) {
            assert_eq!(memory_class_mib(v), Some(mib), "class {v}");
        }
        for v in [5, 7, 10, 11, 13, 14, 17] {
            assert_eq!(memory_class_mib(v), None, "class {v}");
        }
    }

    #[test]
    fn parse_and_env() {
        assert_eq!(MemoryClass::parse(""), Ok(MemoryClass::Off));
        assert_eq!(MemoryClass::parse("off"), Ok(MemoryClass::Off));
        assert_eq!(MemoryClass::parse("auto"), Ok(MemoryClass::Auto));
        assert_eq!(MemoryClass::parse(" 6 "), Ok(MemoryClass::Fixed(6)));
        for (v, _) in MEMORY_CLASSES {
            assert_eq!(MemoryClass::parse(&v.to_string()), Ok(MemoryClass::Fixed(v)));
        }
        for bad in ["5", "7", "10", "-1", "Auto", "6GB", "4096"] {
            assert!(MemoryClass::parse(bad).is_err(), "{bad}");
        }
        // The default is off (no test of this crate sets the variable).
        assert!(std::env::var_os(MEMORY_CLASS_ENV).is_none());
        assert_eq!(Machine::default().memory_class, MemoryClass::Off);
    }

    /// Off (the default): no property and the same tree, so the S24 Ultra's /product and identity hash stay as they
    /// were. Auto and a fixed class: the property, 4 bytes without an identity tree.
    #[test]
    fn tree_without_identity() {
        let off = machine(MemoryClass::Off, 6144).tree().unwrap();
        assert_eq!(class_in(&off), None);
        assert_eq!(identity_hash(&off), identity_hash(&machine(MemoryClass::default(), 6144).tree().unwrap()));
        let auto = machine(MemoryClass::Auto, 6144).tree().unwrap();
        assert_eq!(class_in(&auto), Some(6u32.to_le_bytes().to_vec()));
        assert_ne!(identity_hash(&auto), identity_hash(&off));
        // The kernel's window a little under 8 GiB is the 6 GB class; ram-view= (the RAM the device is said to have) wins.
        let mut m = machine(MemoryClass::Auto, 8000);
        assert_eq!(m.memory_class_value(None), Some((6, 4)));
        m.view_size = 8192 * MIB;
        assert_eq!(m.memory_class_value(None), Some((8, 4)));
        // At most the iPhone's 12, by size.
        assert_eq!(machine(MemoryClass::Auto, 20480).memory_class_value(None), Some((12, 4)));
        assert_eq!(machine(MemoryClass::Fixed(16), 6144).memory_class_value(None), Some((12, 4)));
        let fixed = machine(MemoryClass::Fixed(4), 6144).tree().unwrap();
        assert_eq!(class_in(&fixed), Some(4u32.to_le_bytes().to_vec()));
        assert_eq!(machine(MemoryClass::Fixed(0), 6144).memory_class_value(None), Some((0, 4)));
    }

    /// With an identity tree: off keeps its own value; auto writes the VM's class in the identity's width, at most its own.
    #[test]
    fn tree_with_identity() {
        let mut m = machine(MemoryClass::Off, 4608);
        m.identity = Some(identity(12, 4));
        assert_eq!(class_in(&m.tree().unwrap()), Some(vec![12, 0, 0, 0]));
        m.memory_class = MemoryClass::Auto;
        assert_eq!(class_in(&m.tree().unwrap()), Some(vec![3, 0, 0, 0])); // 4608 MiB: the 4 GB class
        m.identity = Some(identity(6, 1));
        m.dram_size = 9216 * MIB;
        assert_eq!(class_in(&m.tree().unwrap()), Some(vec![6])); // at most the identity's own 6 GB class, its 1 byte
        m.identity = Some(identity(0, 4)); // not a class it can be bounded by: the iPhone's 12, 4 bytes
        assert_eq!(m.memory_class_value(m.identity.as_ref().and_then(|i| i.child("product"))), Some((9, 4)));
    }
}

#[cfg(test)]
mod production_fuses_tests {
    use super::*;

    const MIB: u64 = 1 << 20;

    fn base_machine() -> Machine {
        let mut m = Machine::default();
        m.board(2, &[DeviceKind::Block, DeviceKind::Input]);
        m.timebase_hz = 19_200_000;
        m.dram_base = 0x8_0000_4000;
        m.dram_size = 4096 * MIB;
        m.model = Some("iPhone18,2".into());
        m.host_vector = 0x20_0010_0000;
        m.user_va_limit = 0x7e_0000_0000;
        m.host_page_size = 4096;
        m
    }

    fn u32_prop(node: &Node, name: &str) -> Option<u32> {
        let p = node.get(name)?;
        let bytes: [u8; 4] = p.value.as_slice().try_into().ok()?;
        Some(u32::from_le_bytes(bytes))
    }

    #[test]
    fn default_dev_fuses_keeps_no_extra_root_properties() {
        let m = base_machine();
        assert!(!m.production_fuses);
        let t = m.tree().unwrap();
        let chosen = t.child("chosen").unwrap();
        assert_eq!(u32_prop(chosen, "certificate-production-status"), Some(0));
        assert_eq!(u32_prop(chosen, "effective-production-status-ap"), Some(0));
        assert_eq!(u32_prop(chosen, "certificate-security-mode"), Some(1));
        assert_eq!(u32_prop(chosen, "effective-security-mode-ap"), None);
        assert_eq!(u32_prop(chosen, "effective-security-mode-sep"), Some(1));
        assert!(t.get("region-info").is_none());
        assert!(t.get("regulatory-model-number").is_none());
        assert!(t.get("serial-number").is_none());
        assert!(t.get("mlb-serial-number").is_none());
    }

    #[test]
    fn opt_in_production_fuses_sets_all_five_chosen_keys_and_root_metadata() {
        let off = base_machine();
        let off_tree = off.tree().unwrap();
        let mut m = base_machine();
        assert!(!m.production_fuses);
        m.production_fuses = true;
        let t = m.tree().unwrap();
        let chosen = t.child("chosen").unwrap();
        for key in [
            "certificate-production-status",
            "effective-production-status-ap",
            "certificate-security-mode",
            "effective-security-mode-ap",
            "effective-security-mode-sep",
        ] {
            assert_eq!(u32_prop(chosen, key), Some(1), "chosen/{key}");
        }
        assert_eq!(t.get("region-info").unwrap().value, padded32("LL/A").unwrap());
        assert_eq!(t.get("regulatory-model-number").unwrap().value, padded32("A3257").unwrap());
        // Never fabricates personal serial or IMEI.
        assert!(t.get("serial-number").is_none());
        assert!(t.get("mlb-serial-number").is_none());
        assert!(t.child("baseband").is_none());
        // Flipping production_fuses changes identity_hash so hosted 0084 refreshes MobileGestalt cache once.
        assert_ne!(identity_hash(&t), identity_hash(&off_tree));

        // iPhone10,6 maps to its own public regulatory model number; explicit overrides also work.
        m.model = Some("iPhone10,6".into());
        let t16 = m.tree().unwrap();
        assert_eq!(t16.get("regulatory-model-number").unwrap().value, padded32("A1865").unwrap());

        m.region_info = Some("HN/A".into());
        m.regulatory_model_number = Some("A3296".into());
        let custom = m.tree().unwrap();
        assert_eq!(custom.get("region-info").unwrap().value, padded32("HN/A").unwrap());
        assert_eq!(custom.get("regulatory-model-number").unwrap().value, padded32("A3296").unwrap());
    }

    #[test]
    fn validates_region_and_regulatory_overrides() {
        assert_eq!(padded32("LL/A").unwrap().len(), 32);
        assert!(padded32("").is_none());
        assert!(padded32(&"A".repeat(32)).is_none());
        assert!(region_info_property("LL/A").is_some());
        assert!(region_info_property("HN/A").is_some());
        assert!(region_info_property("LL").is_none());
        assert!(region_info_property("/A").is_none());
        assert!(region_info_property("ll/a").is_none());
        assert!(regulatory_model_property("A3257").is_some());
        assert!(regulatory_model_property("B3257").is_none());
        assert!(regulatory_model_property("A12").is_none());

        let mut bad_region = base_machine();
        bad_region.region_info = Some("bad".into());
        assert!(bad_region.tree().is_err());

        let mut bad_reg = base_machine();
        bad_reg.regulatory_model_number = Some("Z9999".into());
        assert!(bad_reg.tree().is_err());
    }
}
