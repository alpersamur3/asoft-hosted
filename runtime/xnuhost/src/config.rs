// SPDX-License-Identifier: MIT
//! Port of config.c: the command line, the environment and the image set's optional xnuhost.conf (docs/booter.md).
//!
//! [`Config::new`] holds the built-in defaults; [`Config::set`] applies one `KEY=VALUE`; [`Config::file`] a file of
//! them; [`Config::args`] the ONEIOS_* environment and argv; [`Config::finish`] merges the image set's settings (the
//! command line wins), the host phone's defaults (under both), and fills what depends on other values: the kernel, the
//! disks, the guest's RAM (ram=auto and what fits).
//!
//! What C kept as -1 ("unset") is a plain value here plus the set of keys given ([`Config::given`]); the values that
//! stay unset after the finish (the module decides) are `Option`s.

use std::collections::BTreeSet;
use std::fmt;
use std::fs;
use std::io::{BufRead, BufReader};
use std::path::Path;

/// xh_parse_size, xh_meminfo_value, xh_proc_values: xh-core's (the same rules; a size that overflows is refused).
pub use xh_core::fs::{meminfo_value, proc_values};
use xh_core::log::Level;
use xh_core::parse;
pub use xh_core::parse::size as parse_size;
use xnuloader::machine::{MemoryClass, CAMERA_MODEL};

use onebridges::hw::{self as bhw, Backend, Bridge, HostDevice, HwSettings};

/// XH_MAX_CPUS: the vCPUs of a guest at most (the phone has 8 cores).
pub const MAX_CPUS: usize = 8;
/// XH_MAX_DISKS.
pub const MAX_DISKS: usize = 6;

/// boot-args holds at most this many bytes with its NUL: the command line of a hosted kernel with patch 0130
/// (`xnuloader::boot::BOOT_LINE_LENGTH_HOSTED`, 4x Apple's 1024 since 2026-12-08). An older kernel takes
/// [`BOOT_ARGS_SIZE_OLD_KERNEL`]; [`fit_old_kernel`] makes the line fit it.
pub const BOOT_ARGS_SIZE: usize = 4096;
/// The command line of a kernel without patch 0130 (`xnuloader::boot::BOOT_LINE_LENGTH`), its NUL included.
pub const BOOT_ARGS_SIZE_OLD_KERNEL: usize = 1024;
/// The text fixups' list at most, the NULs included (`char text_fixups[1024]`).
pub const TEXT_FIXUPS_SIZE: usize = 1024;

// ---- the RAM -----------------------------------------------------------------------------------------------------
const MIB: u64 = 1 << 20;
const GIB: u64 = 1 << 30;
const STEP_256M: u64 = 256 * MIB;

/// ram-view=auto: an iPhone18,2's DRAM.
pub const RAM_VIEW_AUTO: u64 = 12 << 30;
/// ram=auto (docs/booter.md 1): min(percent % of total, total - floor), rounded down to 256 MiB, at most RAM_MAX.
pub const RAM_AUTO_PERCENT: u32 = 90;
pub const RAM_AUTO_FLOOR: u64 = 3 << 29; // 1.5 GiB
/// ram-session-reserve: the host's MemAvailable that what fits leaves at the session's peak, after the guest, its tasks
/// and the GPU took theirs (docs/booter.md 2.2, "What fits"). With the RAM locked (the default since fix-ram-locked,
/// 2026-11-15, where the lock can work: CAP_IPC_LOCK or no RLIMIT_MEMLOCK) 1536 MiB, from the phone's two sessions of
/// 2026-11-23 (18:24 and 19:04, 5632 MiB locked): the host swapped in 31-42 MB/s at MemAvailable 1077-1265 MiB (its own
/// working set: surfaceflinger, the helpers, xnuhost's code, the image's page cache) and under 0.2 MB/s from 1503 MiB
/// up. It holds the valve's level, the way back and that working set. Unlocked 256 MiB more: the host may swap the
/// guest, and zram's pool and working set for it come on top.
pub const RAM_SESSION_RESERVE: u64 = 1792 << 20;
pub const RAM_SESSION_RESERVE_LOCKED: u64 = 1536 << 20;
/// ram-unlock-below: the lock's valve.
pub const RAM_UNLOCK_BELOW: u64 = 256 << 20;
/// With the lock the valve is never lower (0 included): the way back must fit.
pub const RAM_UNLOCK_MIN: u64 = 128 << 20;
/// What fits leaves at least the valve's level and this much.
pub const RAM_VALVE_MARGIN: u64 = 256 << 20;
/// ram-gpu-reserve: KGSL's own memory and what the helpers hold outside the guest. The GPU's blobs are not in it: every
/// blob is a udmabuf over the guest's RAM memfd (docs/gpu.md 2, "No separate GPU pool"), so the guest's size bounds
/// them. The phone, 2026-11-23 19:06: host blobs 1633 MiB, KGSL imported_mem 1640 MiB (the same pages), KGSL's own
/// kernel memory 1.7 MiB; the blobs' udmabuf page arrays, sg tables and IOMMU tables are about 1 % of them [estimate].
pub const RAM_GPU_RESERVE: u64 = 256 << 20;
/// ram-pagetable-percent: page tables as a share of the guest's RAM, on top of the per-task cost. 0 since 2026-11-23:
/// the tasks' page tables follow the tasks, not the RAM (RAM_TASK_COST). Was 8 (575 MiB for 7263 MiB, 2026-11-14).
pub const RAM_PAGETABLE_PERCENT: u32 = 0;
/// ram-hold-percent: what holding the guest's RAM costs the host beyond its own bytes, % of it: MemAvailable at the
/// start less the guest's size less MemAvailable once it is held and locked. The phone, 2026-11-23: 8561 - 5632 - 2540
/// = 389 MiB (6.9 %) and 8445 - 5632 - 2480 = 333 MiB (5.9 %). Measured at one size; that it scales with the size is
/// a guess.
pub const RAM_HOLD_PERCENT: u32 = 7;
/// ram-tasks: the iOS tasks the session is sized for (each one a Linux process). The phone, 2026-11-23: most 354 at
/// 19:06 and 346 at 18:30, with 5632 MiB.
pub const RAM_TASKS: u32 = 400;
/// ram-task-cost: the host's memory for one iOS task outside the guest's RAM: its page tables over the memfd and its
/// kernel memory (its maps' VMAs, its threads' stacks and task structures). The phone, 2026-11-23: MemAvailable fell
/// 1463 MiB after the lock (2540 -> 1077) while the host swapped out 277 MiB more (zram, about 185 MiB of RAM at 3:1
/// [guess]): 1648 MiB for 353 tasks, 4.7 MiB each, of which page tables 728 MiB (60 -> 788), 2.1 MiB each; at 18:24
/// 1567 MiB for 342 tasks, 4.6 MiB each (page tables 683 MiB). Less the 256 MiB of ram-gpu-reserve (which covers the
/// non-task part): 3.9 MiB each; 4 MiB.
pub const RAM_TASK_COST: u64 = 4 << 20;
/// ram-fit-terms=old (docs/switches.md): the terms before 2026-11-23 (3b8742a): the headroom 768 MiB with the lock, 1 GiB
/// without, page tables 8 % of the guest, no per-task cost, no hold share. Each of those keys given still wins.
pub const RAM_SESSION_RESERVE_LOCKED_OLD: u64 = 768 << 20;
pub const RAM_SESSION_RESERVE_OLD: u64 = 1 << 30;
pub const RAM_PAGETABLE_PERCENT_OLD: u32 = 8;
/// gpu-blob-entries: the guest 3D driver's MaxBlobEntries, (1 MiB - 56) / 16 (virtio_gpu.rs MAX_BLOB_ENTRIES, 78c4b86).
pub const GPU_BLOB_ENTRIES: u32 = ((1 << 20) - 56) / 16;
/// ram-tasks-awake: with task-trim (task.rs, "The trim"; docs/booter.md 2.6), the tasks counted at ram-task-cost; the
/// rest of ram-tasks are trimmed (no thread released for task-trim-idle seconds: their host mappings, page tables and
/// VMAs dropped) and counted at ram-task-idle-cost. An estimate (2026-11-23): no phone log yet counts the tasks that
/// ran in 30 s; the `tasks: trim:` line counts them from the next session on, and the trim's pressure mode takes every
/// task idle TASK_TRIM_IDLE_PRESSED (10) s when host MemAvailable falls under the headroom.
pub const RAM_TASKS_AWAKE: u32 = 150;
/// ram-task-idle-cost: a trimmed task's host memory: its threads' kernel stacks and task structures, its stub region's
/// maps and tables, its mm. An estimate (2026-11-23) that also keeps room in case part of the 900 MiB no line named on
/// 2026-11-23 is not the tasks' VMAs (then the trim does not give it back): 1 MiB.
pub const RAM_TASK_IDLE_COST: u64 = 1 << 20;
/// task-trim-idle: seconds without a release before a task's host mappings are dropped (task.rs, "The trim").
pub const TASK_TRIM_IDLE: u32 = 30;
/// Under pressure (MemAvailable under ram-session-reserve plus this margin) the trim takes every task idle
/// TASK_TRIM_IDLE_PRESSED seconds. Margin is 0 and pressed idle is 10 s (2026-11-29): on v0.1.49 Galaxy S24 Ultra
/// with 5632 MiB locked, normal steady-state MemAvailable sits at 1818-2237 MiB, so the old 512 MiB margin
/// (1536 + 512 = 2048 MiB) engaged pressure mode immediately and the 2 s idle timeout caused a trim/refault storm.
pub const TRIM_PRESSURE_MARGIN: u64 = 0;
pub const TASK_TRIM_IDLE_PRESSED: u32 = 10;
/// The host's pressure line (docs/booter.md 2.2, "The host's pressure"): swap-ins at or over this many bytes a second
/// over 5 s start an event (the phone, 2026-11-23: 31-42 MB/s at the end, 0.1-2.5 MB/s before).
pub const PRESSURE_SWAP_IN: u64 = 4 << 20;
/// An event ends after this many seconds with MemAvailable at least the headroom and PRESSURE_CALM_MARGIN, and
/// swap-ins under a quarter of PRESSURE_SWAP_IN.
pub const PRESSURE_CALM_S: u64 = 30;
pub const PRESSURE_CALM_MARGIN: u64 = 128 << 20;
/// The RAM window and the kernel's own range share 0x20_0000_0000 .. 0x3c_0000_0000.
pub const RAM_MAX: u64 = 64 << 30;
/// The host swaps the guest's RAM: said once past 64 MiB, then at each further 256 MiB.
pub const SWAP_NOTE_FIRST: u64 = 64 << 20;
pub const SWAP_NOTE_STEP: u64 = 256 << 20;

// ---- the display -------------------------------------------------------------------------------------------------
/// The Galaxy S24 Ultra's panel, where the host's cannot be read.
pub const PANEL_WIDTH: u32 = 1440;
pub const PANEL_HEIGHT: u32 = 3120;
pub const PANEL_HZ: u32 = 120;
/// ready-content-wait's default: an iOS whose frames are all black is ready this many seconds after its first one
/// (ready.rs). Under the switch's dead-man timer (600 s from the start; the phone's first frame came at +133 s).
pub const READY_CONTENT_WAIT: u32 = 120;

/// A setting's value with a fixed set of names: parsed from and printed as exactly the C's texts.
macro_rules! named {
    ($(#[$m:meta])* $name:ident { $($(#[$vm:meta])* $v:ident = $text:literal),+ $(,)? }) => {
        $(#[$m])*
        #[derive(Clone, Copy, Debug, PartialEq, Eq)]
        pub enum $name { $($(#[$vm])* $v),+ }
        impl $name {
            pub const ALL: &'static [$name] = &[$($name::$v),+];
            /// The setting's text.
            pub fn as_str(self) -> &'static str { match self { $($name::$v => $text),+ } }
            /// The value a text names; None for any other.
            pub fn parse(text: &str) -> Option<Self> { Self::ALL.iter().copied().find(|v| v.as_str() == text) }
        }
        impl fmt::Display for $name {
            fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result { f.write_str(self.as_str()) }
        }
    };
}

named!(
    /// wifi-joined-scan= (docs/switches.md): cache (b704922: within 120 s of the last scan its networks answer, else a
    /// low-priority scan), low (cbf97ea: every scan the radio's, low priority), plain (no flags, as before cbf97ea).
    WifiJoinedScan { Cache = "cache", Low = "low", Plain = "plain" }
);
named!(
    /// encoder-10bit= (docs/switches.md): main10 (b3da193: P010 taken, HEVC Main10 where offered), 8bit (P010 taken,
    /// coded 8-bit), nv12 (no P010: the guest sends NV12).
    Encoder10 { Main10 = "main10", EightBit = "8bit", Nv12 = "nv12" }
);
named!(
    /// decoder= (docs/switches.md, 2026-11-24): auto (the video device decodes too: the phone's MediaCodec for iOS's
    /// paravirtualized VideoToolbox decoder; needs encoder=auto or sim, whose device and media pool it shares) | off (an
    /// encoder only: iOS decodes video in software, as before).
    Decoder { Auto = "auto", Off = "off" }
);
named!(
    /// gpu-down= (docs/switches.md): governor (3b36ff0: the level comes down when a frame fits at the governor's clock
    /// in a burst) or bottom (when it would fit at KGSL's lowest clock, as before 3b36ff0).
    GpuDown { Governor = "governor", Bottom = "bottom" }
);
named!(
    /// uclamp-rule= (docs/switches.md): work (03d85ac: xnuhost alone sets a vCPU thread's clamp from its work, 0 at
    /// idle; drm2kgsl's boost only for the frame's threads) or all (before it: the boost on every vCPU thread and every
    /// iOS thread not background; the cpufreq device sets the vCPU thread's clamp).
    UclampRule { Work = "work", All = "all" }
);
named!(
    /// stop-loop= (docs/switches.md): wait (a3077a9, fork 1d9b58f: the fork's stop loop waits on init's properties
    /// through xnuhost --prop-wait) or poll (one getprop look a second). The fork reads it; xnuhost only checks it.
    StopLoop { Wait = "wait", Poll = "poll" }
);
named!(
    /// mode=: "takeover" (the OneOS session) or "bench" (a shell, no session files).
    Mode { Takeover = "takeover", Bench = "bench" }
);
named!(
    /// session-mode=: hosted (built-in default for unknown/other phones: iOS runs beside One UI) or takeover (Android
    /// takeover, docs/booter.md 2.9d: default on S23/S24/S25/S26 Snapdragon Galaxy flagships when mode=takeover and
    /// input=1; turns the native touchscreen's grab on unless touch-exclusive= was given; explicit session-mode=hosted
    /// overrides cleanly).
    SessionMode { Hosted = "hosted", Takeover = "takeover" }
);
named!(
    /// vm-backend= (docs/gunyah.md): xnuhost (default: hosted XNU process, required on locked Galaxy S24 Ultra),
    /// auto (prefer /dev/kvm, else /dev/gunyah, else fall back to xnuhost), kvm (require /dev/kvm with crosvm and
    /// Project Treble HALs), or gunyah (opt-in Gunyah/crosvm VM runner on unlocked/permissive Snapdragon devices).
    VmBackend { Xnuhost = "xnuhost", Auto = "auto", Kvm = "kvm", Gunyah = "gunyah" }
);
named!(
    /// display=
    DisplayBackend { Shm = "shm", Drm = "drm", None = "none" }
);
named!(
    /// display-format=: the frame's pixels. bgrx (the default, XH_PIXELS_BGRX8) or rgba16f (half floats, wide colour
    /// and EDR kept; the guest is told oneios-display-wide=1).
    DisplayFormat { Bgrx8 = "bgrx", Rgba16f = "rgba16f" }
);
named!(
    /// display-resolution=: auto (default: this phone's default guest frame), balanced (1179x2556 @3x, artwork-subtype 2556),
    /// or native (full host panel resolution at @3x, bypassing any device-row downscale while keeping corner-radius).
    DisplayResolution { Auto = "auto", Balanced = "balanced", Native = "native" }
);
named!(
    /// display-hz=: auto (default: this phone's default refresh rate), 60 (cooler 60 Hz cap), or 120 (120 Hz ProMotion).
    DisplayHz { Auto = "auto", Hz60 = "60", Hz120 = "120" }
);
named!(
    /// gpu=: auto (3D when the host has KGSL, udmabuf and a dma heap; on an amdgpu host without KGSL, the amdgpu
    /// renderer when the gpuaddon carries OneiOSRadeonMetal and its self-test passes), 3d (or do not start), 2d.
    Gpu { Auto = "auto", ThreeD = "3d", TwoD = "2d" }
);
named!(
    /// gpu-level=: deadline (default: the top level only for frames that would miss), hold (every render-server frame
    /// at the top, as before 2026-11-15), governor (never asked); docs/gpu.md 2.2b.
    GpuLevel { Deadline = "deadline", Hold = "hold", Governor = "governor" }
);
named!(
    /// bluetooth=: auto (hidl when the bridges are on and the phone's HAL is registered, else virtual), virtual (no
    /// controller, transport 10), hidl (the phone's controller, transport 1, H4) or sim (a stand-in controller,
    /// bridges/bt's hci_sim, transport 1: a boot with no phone; works with the bridges off).
    Bluetooth { Auto = "auto", Virtual = "virtual", Hidl = "hidl", Sim = "sim" }
);
named!(
    /// haptics=: auto (the phone's force-feedback device when the bridges are on), off (no actuator, no Actuator audio
    /// device, no /product/haptics) or sim (a stand-in actuator that counts and logs; works with the bridges off).
    Haptics { Auto = "auto", Off = "off", Sim = "sim" }
);
named!(
    /// wifi=: auto (the phone's wlan0 for iOS's en0 when the bridges are on), off (no network device), tap (the old
    /// route: a tap and bin/oneios-net.sh's NAT), cell (a made-up joined network over that same tap, so iOS's data
    /// runs on the phone's uplink — mobile data included — with no Wi-Fi; /dev/tun and root), sim (a made-up radio
    /// with two networks; works with the bridges off).
    Wifi { Auto = "auto", Off = "off", Tap = "tap", Cell = "cell", Sim = "sim" }
);
named!(
    /// pen=: off (the default until a phone session proves it) | auto: the host's pen digitizer (pen.rs's lookup) or
    /// the script's pen as the guest's pen device /arm-io/input-1, and oneios-pen=1.
    Pen { Off = "off", Auto = "auto" }
);
named!(
    /// sensors=: off (no socket opened, as before) | auto (the default since 2026-11-25): the phone's sensor hub (SSC) over QRTR when
    /// its service 400 answers (runtime/bridges/sensors): the accelerometer, gyroscope and magnetometer as the guest's
    /// motion device /arm-io/input-N with oneios-motion=7 (15 with a magnetometer), the front light sensor for the
    /// brightness bridge with oneios-als-spu=1; else the old path (no motion device, the rear light sensor) | ssc: the same,
    /// but no rear light sensor when the hub has no light.
    Sensors { Off = "off", Auto = "auto", Ssc = "ssc" }
);
named!(
    /// pen-rotate=: the digitizer's frame turned clockwise onto the panel's; auto from the two aspects.
    PenRotate { Auto = "auto", R0 = "0", R90 = "90", R180 = "180", R270 = "270" }
);
named!(
    /// encoder=: off (the default until a phone session proves it) | auto: the video encoder bridge
    /// (runtime/bridges/encoder), /arm-io/virtio-media-0 with a media-host-pool: the phone's MediaCodec through the
    /// oneios-encoder helper in a session (the bridges on), the stand-in encoder inside xnuhost with the bridges off (a
    /// PC boot) | sim: the stand-in always.
    Encoder { Off = "off", Auto = "auto", Sim = "sim" }
);
named!(
    /// camera-vm=: hide (the default) | show: whether cameracaptured is told it runs in a VM. hide adds cameracaptured
    /// to the boot arguments' owner-hide-vmm= when the camera helper lists a camera: 24A446's CMCapture drops every
    /// back stream in a VM (FigCaptureIsRunningInVirtualization, kern.hv_vmm_present; docs/hardware.md 7). show: the VM
    /// path as before 2026-11-23.
    CameraVm { Hide = "hide", Show = "show" }
);
named!(
    /// non-pac-emu=: auto (default: active only when the host lacks hardware PAC, i.e. XH_FEATURE_PAC == 0; inactive
    /// and zero overhead on Galaxy S24 Ultra) | 0 (off even on non-PAC hosts) | 1 (force software PAC/LSE/RCpc SIGILL
    /// emulation and allow arm64e kernels on non-PAC hosts).
    NonPacEmu { Auto = "auto", Off = "0", On = "1" }
);

/// identity-production-fuses=: auto (default: enable production fuses only when the loaded boot addon carries
/// `addons/liboneios-activation.dylib`, the kernel supports hosted 0124 `oneios-appleid-compat`, and neither
/// `sheng-gpu-addon=0` nor `oneios-appleid-compat=0` disables it; otherwise stay dev-fused so `mobileactivationd`
/// hactivates natively without trapping Setup.app, issue #109) | 0 (always dev-fused) | 1 (force production fuses
/// even without the shim). Legacy boolean spellings (`no`/`false`/`off`, `yes`/`true`/`on`) are also accepted.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ProductionFusesMode {
    Auto,
    Off,
    On,
}

impl ProductionFusesMode {
    pub const ALL: &'static [ProductionFusesMode] = &[Self::Auto, Self::Off, Self::On];

    pub fn as_str(self) -> &'static str {
        match self {
            Self::Auto => "auto",
            Self::Off => "0",
            Self::On => "1",
        }
    }

    pub fn parse(text: &str) -> Option<Self> {
        match text {
            "auto" => Some(Self::Auto),
            "0" | "no" | "false" | "off" => Some(Self::Off),
            "1" | "yes" | "true" | "on" => Some(Self::On),
            _ => None,
        }
    }
}

impl fmt::Display for ProductionFusesMode {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(self.as_str())
    }
}

/// Outcome of resolving `identity-production-fuses` against the loaded boot addon, kernel image, and guest boot-args.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ProductionFusesDecision {
    pub enabled: bool,
    pub reason: &'static str,
    pub missing_shim_warning: bool,
}

/// Whether the last whitespace-delimited `<key>=<value>` token in `boot_args` sets `<key>` to `0`.
fn boot_arg_is_zero(boot_args: &str, key: &str) -> bool {
    boot_args
        .split_whitespace()
        .filter_map(|tok| tok.strip_prefix(key).and_then(|rest| rest.strip_prefix('=')))
        .next_back()
        == Some("0")
}

/// Resolve whether the device tree should advertise production fuses (`/chosen` production/security-mode keys +
/// root `region-info` and `regulatory-model-number`).
///
/// Under [`ProductionFusesMode::Auto`], production fuses activate only when all four safety gates hold:
/// 1. `sheng-gpu-addon=0` is not set (so hosted 0031 mounts the boot addon into `/System/Library/Extensions/`),
/// 2. `oneios-appleid-compat=0` is not set (so hosted 0124 injects `liboneios-activation.dylib` into `mobileactivationd`),
/// 3. the kernel collection supports hosted 0124 (`oneios-appleid-compat` present), and
/// 4. the loaded boot addon carries a non-empty `addons/liboneios-activation.dylib`.
///
/// Otherwise `Auto` stays dev-fused (`enabled = false`) so `mobileactivationd` hactivates natively without trapping
/// `Setup.app` in "Unable to Activate" (issue #109).
pub fn resolve_production_fuses(
    mode: ProductionFusesMode,
    addon_has_activation: bool,
    kernel_supports_compat: bool,
    boot_args: &str,
) -> ProductionFusesDecision {
    if mode == ProductionFusesMode::Off {
        return ProductionFusesDecision {
            enabled: false,
            reason: "identity-production-fuses=0 (dev fuses)",
            missing_shim_warning: false,
        };
    }
    let sheng_off = boot_arg_is_zero(boot_args, "sheng-gpu-addon");
    let compat_off = boot_arg_is_zero(boot_args, "oneios-appleid-compat");
    let missing_reason = if sheng_off {
        Some("sheng-gpu-addon=0 disables boot addon mount")
    } else if compat_off {
        Some("oneios-appleid-compat=0 disables liboneios-activation.dylib injection")
    } else if !kernel_supports_compat {
        Some("kernel predates 0124 oneios-appleid-compat injection")
    } else if !addon_has_activation {
        Some("addons/liboneios-activation.dylib absent from boot addon")
    } else {
        None
    };
    match mode {
        ProductionFusesMode::Off => unreachable!(),
        ProductionFusesMode::Auto => match missing_reason {
            Some(reason) => ProductionFusesDecision { enabled: false, reason, missing_shim_warning: false },
            None => ProductionFusesDecision {
                enabled: true,
                reason: "addons/liboneios-activation.dylib present in boot addon and kernel supports oneios-appleid-compat",
                missing_shim_warning: false,
            },
        },
        ProductionFusesMode::On => match missing_reason {
            Some(reason) => ProductionFusesDecision { enabled: true, reason, missing_shim_warning: true },
            None => ProductionFusesDecision {
                enabled: true,
                reason: "identity-production-fuses=1 (addons/liboneios-activation.dylib present and kernel supports oneios-appleid-compat)",
                missing_shim_warning: false,
            },
        },
    }
}

impl DisplayFormat {
    /// include/xnuhost/pixels.h's XH_PIXELS_*.
    pub fn pixels(self) -> u32 {
        match self {
            DisplayFormat::Bgrx8 => 1,
            DisplayFormat::Rgba16f => 2,
        }
    }
}

impl PenRotate {
    /// The turn in degrees; None for auto.
    pub fn degrees(self) -> Option<u32> {
        match self {
            PenRotate::Auto => None,
            PenRotate::R0 => Some(0),
            PenRotate::R90 => Some(90),
            PenRotate::R180 => Some(180),
            PenRotate::R270 => Some(270),
        }
    }
}

/// cpu-pin=: a vCPU and the iOS thread it runs share one host CPU of the vCPU's mask (On, the default); Always (2) also
/// with no CPU plan (a bench run): vCPU i on host CPU i.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum CpuPin {
    Off,
    On,
    Always,
}

/// What decided ram=auto's size (XH_RAM_BOUND_*).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum RamBound {
    Share = 1,
    Floor = 2,
    Available = 3,
}

/// One disk: disk=FILE (read-only), disk-rw=FILE[,SEED], data-store=FILE[,SEED].
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct DiskConfig {
    pub path: String,
    pub writable: bool,
    /// the "droidvm,data-store" window
    pub data_store: bool,
    /// a read-only image under a writable store ("" = none)
    pub seed: String,
}

/// A mode of the panel or of the guest's display.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PanelMode {
    pub width: u32,
    pub height: u32,
    pub hz: u32,
}

/// The host phone's table entry, compared by identity (the table is static).
#[derive(Clone, Copy)]
pub struct Host(pub &'static HostDevice);
impl PartialEq for Host {
    fn eq(&self, other: &Self) -> bool {
        std::ptr::eq(self.0, other.0)
    }
}
impl fmt::Debug for Host {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "Host({})", self.0.name)
    }
}

/// text-fixup=FILE,OFFSET,ORIGINAL,REPLACEMENT entries for /chosen text-fixups: at most TEXT_FIXUPS_SIZE bytes with
/// a NUL after each, as the kernel reads them.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct TextFixups(Vec<String>);
impl TextFixups {
    /// The bytes of the NUL-separated list.
    pub fn len_bytes(&self) -> usize {
        self.0.iter().map(|f| f.len() + 1).sum()
    }
    pub fn is_empty(&self) -> bool {
        self.0.is_empty()
    }
    pub fn entries(&self) -> &[String] {
        &self.0
    }
    /// Appends one entry when it fits in `size` bytes with the NULs; false when not.
    pub fn push_within(&mut self, entry: &str, size: usize) -> bool {
        if self.len_bytes() + entry.len() + 1 > size {
            return false;
        }
        self.0.push(entry.to_owned());
        true
    }
    /// The list as /chosen text-fixups holds it: each entry and its NUL.
    pub fn to_bytes(&self) -> Vec<u8> {
        let mut out = Vec::with_capacity(self.len_bytes());
        for f in &self.0 {
            out.extend_from_slice(f.as_bytes());
            out.push(0);
        }
        out
    }
}

/// A value [`Config::set`] does not take (xh_config_set's -1).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct BadSetting;

/// Internal distinction for [`Config::file_lenient`]: an unknown key logs a warning and is skipped so a newer or
/// mistyped key in `xnuhost.conf` never makes an image unbootable, whereas a known key with an invalid value fails.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum SetError {
    UnknownKey,
    BadValue,
}

impl From<BadSetting> for SetError {
    fn from(_: BadSetting) -> Self {
        SetError::BadValue
    }
}

/// Separate mutable user/session config file beside the read-only verified image payload: `<stage>/config/xnuhost.conf`
/// (on the phone `/data/config/xnuhost.conf`, host `/data/local/tmp/oneios/config/xnuhost.conf`).
///
/// Only resolves when `image` is in a stage layout (`.../image`, or paired with `data` under the same parent folder)
/// and never directly under `/tmp` or `/var/tmp` so standalone test directories stay isolated.
pub fn separate_config_path(image: &str, data: &str) -> Option<String> {
    let img = Path::new(image.trim_end_matches('/'));
    let parent = img.parent()?;
    if parent.as_os_str().is_empty() || parent == Path::new("/tmp") || parent == Path::new("/var/tmp") {
        return None;
    }
    let stage_by_name = img.file_name().is_some_and(|n| n == "image");
    let stage_by_data = !data.is_empty() && Path::new(data.trim_end_matches('/')).parent() == Some(parent);
    if !stage_by_name && !stage_by_data {
        return None;
    }
    Some(parent.join("config/xnuhost.conf").to_string_lossy().into_owned())
}

/// Why the command line or the finish failed: the lines xnuhost prints to stderr (each after "xnuhost: "), and
/// whether the usage text follows them.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct ConfigError {
    pub lines: Vec<String>,
    pub usage: bool,
}
impl ConfigError {
    fn new(line: impl Into<String>) -> Self {
        ConfigError { lines: vec![line.into()], usage: false }
    }
    fn silent() -> Self {
        ConfigError::default()
    }
    fn with_usage(mut self) -> Self {
        self.usage = true;
        self
    }
    /// Prints it as xnuhost did: each line after "xnuhost: ", then the usage when asked.
    pub fn print(&self) {
        for line in &self.lines {
            eprintln!("xnuhost: {line}");
        }
        if self.usage {
            eprint!("{USAGE}");
        }
    }
}
impl fmt::Display for ConfigError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(&self.lines.join("; "))
    }
}
impl std::error::Error for ConfigError {}

/// The boot arguments have no room for what is added (xh_*_boot_args' -1).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct NoRoom;

pub const USAGE: &str = "usage: xnuhost --image DIR [--kernel FILE] [--data DIR] [--session DIR] [--runtime DIR]\n\
\x20              [--session-abi 1] [--mode takeover|bench] [--cpus N] [--ram SIZE|auto]\n\
\x20              [--boot-args TEXT] [--display shm|drm|none] [--gpu auto|3d|2d] [--width W --height H]\n\
\x20              [--hz N] [--scale 2|3] [--display-format bgrx|rgba16f]\n\
\x20              [--hw-backend samsung|treble] [--hw-backend-BRIDGE samsung|treble] [--hw-backend-fallback 0|1]\n\
\x20              [--set haptics-native-impacts=0|1] (1: needs hw-backend-haptics=treble, hw-backend-fallback=0)\n\
\x20              [--host-device auto|none|NAME] [--host-props FILE] [--host-root DIR]\n\
\x20              [--no-input] [--input-script FILE] [--set touch-exclusive=1] [--no-tasks] [--config FILE] [--set KEY=VALUE] [-v]\n\
\x20              [--set session-mode=hosted|takeover]\n\
\x20      xnuhost --selftest      checks of this host (trap layer, PAC, memory), no kernel\n\
\x20      xnuhost --host-info [--host-device ...] [--host-props FILE]   this phone's row of the host table, one line\n\
docs/booter.md describes the image set's files, the session files and the exit codes.\n";

/// `field` from the image set where the command line did not give `key`.
macro_rules! take {
    ($c:expr, $image:expr, $key:literal, $field:ident) => {
        if !$c.given($key) && $image.given($key) {
            $c.$field = $image.$field.clone();
        }
    };
}

/// The keys whose being given decides a merge or a default ([`Config::given`]).
const GIVEN_KEYS: &[&str] = &[
    "gpu",
    "gpu-level",
    "gpu-priority",
    "ram",
    "ram-view",
    "ram-percent",
    "ram-host-floor",
    "host-mem-log",
    "usb-log",
    "ram-giveback",
    "ram-ondemand",
    "ram-prefault",
    "ram-lock",
    "ram-session-reserve",
    "ram-fit",
    "ram-huge",
    "ram-heap",
    "ram-gpu-reserve",
    "ram-pagetable-percent",
    "ram-hold-percent",
    "ram-tasks",
    "ram-task-cost",
    "ram-fit-terms",
    "ram-unlock-below",
    "return-graceful-ms",
    "ready-content-wait",
    "display",
    "display-format",
    "panel-fallback",
    "scale",
    "scale-fixup",
    "corner-radius",
    "artwork-subtype",
    "ios16-fixup",
    "ios16-serial",
    "display-direct",
    "touch-exclusive",
    "touch-wake-gesture",
    "session-mode",
    "takeover-stops",
    "s25-case-cpu-cap",
    "takeover-reclaim",
    "takeover-swappiness",
    "pen",
    "pen-rotate",
    "pen-mirror",
    "sensors",
    "sensors-hz",
    "s24-motion-coalesce",
    "sensors-light",
    "product-id",
    "memory-class",
    "brightness-hold-off",
    "clocks-top",
    "haptic-min-intensity",
    "vm-backend",
    "gunyah-mem-mib",
    "gunyah-vcpus",
    "gunyah-crosvm",
    "gunyah-force",
    "encoder",
    "camera-vm",
    "camera-model",
    "bridges",
    "wifi",
    "bluetooth",
    "haptics",
    "haptics-native-impacts",
    "setway-skip",
    "blk-late-flush",
    "perf-log",
    "spin-host",
    "spin-task",
    "cpu-pin",
    "cpu-fast-first",
    "cpu-pin-core-ctl",
    "wifi-cell-if-no-wifi",
    "cell-iradio",
    "native-cellular",
    "map-defer",
    "wifi-ring-wait",
    "wifi-send-wait",
    "wifi-buffers",
    "wifi-joined-scan",
    "encoder-10bit",
    "encoder-warmup",
    "keystore-tee-alias",
    "identity-serial",
    "identity-mlb",
    "identity-imei",
    "identity-ecid",
    "identity-model",
    "identity-udid-version",
    "identity-production-fuses",
    "display-resolution",
    "display-hz",
    "display-post",
    "display-present",
    "display-ack",
    "display-drm-gpu-blit",
    "decoder",
    "decoder-codecs",
    "astc",
    "gpu-blob-entries",
    "gpu-down",
    "gpu-kgsl-ui-rb",
    "gpu-off-level",
    "gpu-anim-hold-ms",
    "s26-gpu-refresh-budget",
    "s26-gpu-blob-prep",
    "gpu-frame-offload",
    "task-trim-pacing",
    "cpu-ui-hold-ms",
    "frame-gap-probe",
    "stop-loop",
    "uclamp-rule",
    "task-trim",
    "task-trim-idle",
    "timer-coalesce",
    "non-pac-emu",
    "a64-table",
    "thermal-cap",
    "thermal-cap-dwell-ms",
    "thermal-cap-uclamp-max",
    "ram-tasks-awake",
    "ram-task-idle-cost",
];

/// xnuhost's settings. Before [`Config::finish`] they are what was set; after it, what the session uses.
#[derive(Clone, Debug, PartialEq)]
pub struct Config {
    given: BTreeSet<&'static str>,
    /// mode= or display= with a name xnuhost does not have: the finish says so (as C did)
    unsupported_mode: Option<String>,
    unsupported_display: Option<String>,

    pub session_abi: i32,
    pub mode: Mode,
    pub runtime: String,
    pub image: String,
    pub data: String,
    pub session: String,
    /// default <image>/kernel.kc (or kernel.macho)
    pub kernel: String,
    /// decoded device tree of the device, default <image>/identity.adt if present ("" none)
    pub identity: String,
    pub boot_args: String,
    /// boot-args-add: boot arguments added to boot_args, whichever gave those (the command line, the image set, the
    /// default), each unless boot_args names it already; the command line's boot-args-add wins over the image set's.
    pub boot_args_add: String,
    pub ncpu: u32,
    /// ram=SIZE or ram=auto (0, the default). The finish resolves auto from ram_meminfo: ram_bytes is then the guest's
    /// size and ram_auto_total/available what was read (both 0: not auto).
    pub ram_bytes: u64,
    /// ram-view=SIZE|auto|off (off; auto = 12 GiB): the DRAM iOS is told it has (hw.memsize_physical, the per-process
    /// limits of /defaults) and the compressor's room for it, over the same locked RAM (docs/booter.md 2.2, "The memory
    /// view"). 0 = off.
    pub ram_view: u64,
    /// ram-percent=: the guest's share of MemTotal for ram=auto, 10-100 (90)
    pub ram_percent: u32,
    /// ram-host-floor=: what ram=auto always leaves the host, bytes (1.5 GiB)
    pub ram_host_floor: u64,
    /// ram-meminfo=FILE: where ram=auto reads MemTotal (tests); default /proc/meminfo
    pub ram_meminfo: String,
    pub ram_auto_total: u64,
    pub ram_auto_available: u64,
    pub ram_auto_bound: Option<RamBound>,
    /// The RAM held fixed for the session (ramfix.rs). ram-giveback=1 is 0058's way instead: nothing prefaulted or
    /// locked, free pages given back (and ram=auto as before, without the MemAvailable bound). 0 since fix-ram-locked,
    /// 2026-11-15: the RAM held fixed and locked.
    pub ram_giveback: bool,
    /// ram-ondemand=0|1 (0; option C of 2026-11-23, the owner's to choose, against the rule that iOS's RAM is
    /// fixed): the guest's RAM is not prefaulted; each page is locked as it is first touched (mlock2 MLOCK_ONFAULT, so
    /// the host never swaps it) and iOS's free pages are given back (ram-giveback=1's way). A guest larger than what
    /// fits is backed only as iOS uses it; when it fills, the valve or the host's OOM killer ends it (docs/booter.md
    /// 2.2, "On demand").
    pub ram_ondemand: bool,
    /// ram-prefault=0|1 (1)
    pub ram_prefault: bool,
    /// ram-lock=0|1 (1): mlock the prefaulted RAM where Linux allows and it fits
    pub ram_lock: bool,
    /// the lock can work here (ramfix::can_lock: CAP_IPC_LOCK, or no RLIMIT_MEMLOCK) and is asked
    pub ram_lock_expected: bool,
    /// ram-session-reserve=SIZE (1536 MiB with the lock expected, else 1792 MiB): MemAvailable that ram=auto and the
    /// lock leave the host at the session's peak
    pub ram_session_reserve: u64,
    /// ram-unlock-below=SIZE (256 MiB): the valve; with the lock at least RAM_UNLOCK_MIN
    pub ram_unlock_below: u64,
    /// What fits (2026-11-14): ram=auto and the lock take no more than ram_fit of MemAvailable at the start.
    /// ram-fit=0|1 (1); 0: ram=auto as before 2026-11-14 (share and floor only)
    pub ram_fit_on: bool,
    /// ram-huge=0|1 (1): 2 MiB host pages for the RAM where the host allows them (fix-ram-hugepages)
    pub ram_huge: bool,
    /// ram-heap=0|1 (0): the RAM is 4 MiB dma-bufs from /dev/dma_heap/system (the Galaxy A55: its amdgpu calls the
    /// dma-buf ops' get_flags on an import, which a udmabuf has not). Their pages are allocated, not prefaulted, locked
    /// or given back, and their size is fixed at the start.
    pub ram_heap: bool,
    /// ram-gpu-reserve=SIZE (256 MiB): KGSL's own memory and the GPU's host buffers
    pub ram_gpu_reserve: u64,
    /// ram-pagetable-percent=N (0): page tables, % of the guest's RAM, on top of ram-task-cost
    pub ram_pagetable_percent: u32,
    /// ram-hold-percent=N (7): what holding the guest's RAM costs the host beyond its bytes, % of it
    pub ram_hold_percent: u32,
    /// ram-tasks=N (400): the iOS tasks the session is sized for
    pub ram_tasks: u32,
    /// ram-task-cost=SIZE (4 MiB): the host's memory for one iOS task outside the guest (page tables, kernel memory)
    pub ram_task_cost: u64,
    /// ram-fit-terms=tasks|old (tasks): old is the fit of before 2026-11-23 (RAM_SESSION_RESERVE_LOCKED_OLD ...)
    pub ram_fit_terms_old: bool,
    /// ram-tasks-awake=N (150) and ram-task-idle-cost=SIZE (1 MiB): with task-trim, the tasks counted at ram-task-cost
    /// and what each of the others (trimmed) costs
    pub ram_tasks_awake: u32,
    pub ram_task_idle_cost: u64,
    /// what fits and the MemAvailable it came from (both 0: not known)
    pub ram_fit: u64,
    pub ram_fit_available: u64,
    /// The most RAM that can be held locked beside the session's needs, in 256 MiB steps: ram_fit rounded down when the
    /// lock is expected to work (ram_lock_expected), else 0. The one figure a mode that puts more behind the locked
    /// part (iOS's own compressor, fix-ios-compressor) reads; ram=auto with the lock takes min(this, share, floor).
    pub ram_lock_fit: u64,
    /// host-mem-log=SECONDS: the host's MemAvailable in the log every so often; 0 = off (30)
    pub host_mem_log: u32,
    /// usb-log=SECONDS: how often the USB gadget is read for its "usb:" line (usb.rs), which is logged at the start and
    /// on every change; 0 = off (3)
    pub usb_log: u32,
    /// return-graceful-ms: on a return (a stop signal), how long to let iOS shut itself down before the kill; 0 = the
    /// immediate kill (the default until the guest half is tested)
    pub return_graceful_ms: u32,
    /// ready-content-wait=SECONDS: session/ready comes at the guest's first frame of its own with content, or this long
    /// after its first frame of its own when all were black; 0 = at its first frame (the rule before 2026-11-15)
    pub ready_content_wait: u32,
    pub disks: Vec<DiskConfig>,
    pub display: DisplayBackend,
    pub display_format: DisplayFormat,
    pub gpu: Gpu,
    /// gpu-node=PATH: the amdgpu render node (gpu3d_amdgpu; "" = /dev/dri/renderD128)
    pub gpu_node: String,
    pub gpu_level: GpuLevel,
    /// gpu-priority=0: KGSL queue priorities as the guest asks, not by the owner's class (1)
    pub gpu_priority: bool,
    /// guest framebuffer; 0 = the panel's native (largest) mode, 1440x3120 where it cannot be read
    pub width: u32,
    pub height: u32,
    /// the guest display's refresh rate; 0 = the panel's highest at that mode, 120 where unknown
    pub hz: u32,
    /// panel-fallback=WxH[@HZ]: the mode assumed where the panel cannot be read (no helper report, no DRM panel; a
    /// bench run) instead of PANEL_*, for a phone whose panel is not the S24 Ultra's (the Galaxy S25 and A56:
    /// 1080x2340@120). None: unset; hz 0: not given.
    pub panel_fallback: Option<PanelMode>,
    /// UI scale, pixels per point: 3 (480x1040 points, the default) or 2 (720x1560)
    pub scale: u32,
    /// the QuartzCore text fixups a scale of 3 needs (scale_fixups): on by default
    pub scale_fixup: bool,
    /// corner-radius=N (0..200): /product display-corner-radius in points (0 = say nothing, the default).
    pub corner_radius: u32,
    /// artwork-subtype=N (0..10000): /product artwork-device-subtype (0 = from the panel: 2340 on 1080x2340, else 2868).
    pub artwork_subtype: u32,
    /// the iOS 16.5 (20F66) text fixups (ios16_fixups: CoreImage's OpenGL ES fallback answers no context): on by default
    pub ios16_fixup: bool,
    /// ios16-serial=: the serial number an iOS 16.5 guest shows (Settings > General > About), 8 to 20 characters of
    /// A-Z and 0-9; ONEIOS16A56 (IOS16_SERIAL) unless a host row or the configuration names another (the Galaxy A55's
    /// row: ONEIOS16A55).
    pub ios16_serial: String,
    pub text_fixups: TextFixups,
    /// read /dev/input
    pub input: bool,
    /// a helper that can copies frames from guest RAM itself (display.rs); false: xnuhost copies (true)
    pub display_direct: bool,
    /// touch-exclusive=1: EVIOCGRAB the native sec_touchscreen only (never a key device); default off. Allowed in a
    /// bench+SHM preview (bridges=0; the side keys are then not read at all) and in session-mode=takeover, which turns
    /// it on (the side keys still read, never grabbed). Whether it was given: given("touch-exclusive") (session-mode=
    /// takeover then keeps that value)
    pub touch_exclusive: bool,
    /// Forward a supported native touchscreen wake event in Takeover (default on).
    pub touch_wake_gesture: bool,
    /// session-mode=hosted (default: the session as before, byte for byte) or takeover (the opt-in Android takeover,
    /// docs/booter.md 2.9d: the host table must allow it, mode=takeover); given("session-mode"): the command line wins
    /// over the image set's
    pub session_mode: SessionMode,
    /// takeover-stops=default|none|NAME,... : the services of Android the OneOS switch stops in session-mode=takeover
    /// (docs/booter.md 2.9d, oneos/interface.md 4a). xnuhost only checks it (each name one of TAKEOVER_STOPPABLE) and
    /// names it in the takeover line; the switch reads it from the image's xnuhost.conf and does the stops. "" = not
    /// given (the switch's default list)
    pub takeover_stops: String,
    /// Opt in to the SM-S931B case-based CPU cap in the runtime switch; battery safety stays on.
    pub s25_case_cpu_cap: bool,
    /// takeover-reclaim=0|1 (1) and takeover-swappiness=N|keep (keep; N 0-200): the OneOS switch's memory steps in
    /// session-mode=takeover, after its stops and before xnuhost (docs/booter.md 2.9d, "More RAM in the takeover";
    /// oneos/interface.md 4a): the caches dropped and zram compacted; vm.swappiness for the session, put back by the
    /// return. xnuhost only checks the words and names a value other than the default in the takeover line.
    pub takeover_reclaim: bool,
    pub takeover_swappiness: Option<u32>,
    /// --host-info: print the host table's answer for this phone (host-info: device=... takeover=...) and exit
    pub host_info: bool,
    /// touch-sleep=0: the brightness bridge never puts the touch IC to sleep (ONEIOS_TSP_OFF=0)
    pub touch_sleep: bool,
    /// a file of scripted touches and keys (input_script.rs), "" = none
    pub input_script: String,
    pub pen: Pen,
    pub pen_rotate: PenRotate,
    /// pen-mirror=1: then mirrored left to right
    pub pen_mirror: bool,
    pub sensors: Sensors,
    /// sensors-hz=N (5..200, default 50): the accelerometer's and gyroscope's rate (the magnetometer's at most 25)
    pub sensors_hz: u32,
    /// Rollback for cadence-limited delivery on positively identified SM-S928B / SM-S928U.
    s24_motion_coalesce: bool,
    /// sensors-light=N: the hub's Nth ambient_light sensor; unset (auto): the first that does not say "rear"
    pub sensors_light: Option<u32>,
    /// product-id=auto|off (auto): /product product-id of an iOS 27 set without an identity tree: the iPhone18,2's
    /// ([`IOS27_PRODUCT_ID`]; MobileGestalt's MGIsDeviceOfType, CoreMotion's platform and with it the motion sensors);
    /// off: none, the tree before 2026-12-06 (every MGIsDeviceOfType false: "No accelerometer"). iOS 16.5 keeps its own
    pub product_id: bool,
    /// memory-class=off|auto|0|1|2|3|4|6|8|9|12|15|16 (off): CoreUI /product device-perf-memory-class (xnuloader)
    pub memory_class: MemoryClass,
    /// brightness-hold-off=0|1 (0): hold non-zero brightness writes while iOS's display is off (brightness bridge)
    pub brightness_hold_off: bool,
    /// clocks-top=hardware|oneui (hardware): the OneOS switch's CPU clock ceiling for the session, read only by the
    /// switch through `--host-info` (`clocks-top=oneui` there): oneui keeps One UI's scaling_max_freq and
    /// cpufreq_max_limit as they were at the switch instead of lifting them to the hardware's top (docs/s25.md, the
    /// S25 Ultra heat of 2026-12-08). xnuhost itself runs the same either way.
    pub clocks_top_oneui: bool,
    /// haptic-min-intensity=0..1000 (0): drop vibration requests weaker than N of 1000 (haptics bridge)
    pub haptic_min_intensity: u32,
    /// vm-backend=xnuhost|auto|kvm|gunyah (default xnuhost; docs/gunyah.md): opt-in native EL1 VM backend selection.
    pub vm_backend: VmBackend,
    /// gunyah-mem-mib=0..=65536 (default 0 = auto): guest RAM in MiB for the opt-in Gunyah runner.
    pub gunyah_mem_mib: u32,
    /// gunyah-vcpus=0..=8 (default 0 = auto): vCPU count for the opt-in Gunyah runner.
    pub gunyah_vcpus: u32,
    /// gunyah-crosvm=PATH (default "" = auto-discover): optional path to the crosvm binary.
    pub gunyah_crosvm: String,
    /// gunyah-force=0|1 (default 0): explicit override for experimental unlocked-kernel Gunyah testing.
    pub gunyah_force: bool,
    pub encoder: Encoder,
    pub camera_vm: CameraVm,
    /// camera-model=NAME: /product unique-model with the cameras (MobileGestalt's HWModelDescriptionForCamera;
    /// CMCapture's per-model folder is NAME less "AP"). Default xnuloader's CAMERA_MODEL "ONEIOSV54AP": in no
    /// AVGestalt table (VirtualAudio starts; the kernel, hosted 0088, links CMCapture.framework/ONEIOSV54 to V54)
    /// and parsed by CommCenter's TelephonyUtilParseHardwareModel as the working "V54AP" is (it reads the string
    /// from the end and needs a letter, digits and then the suffix; "OneiOSAP" has no digit and aborted the
    /// native radio on 24B156). V54AP: the iPhone's name, as from 2026-11-23 to the fix (AVGestalt answers V54's
    /// features, and VirtualAudio's webcam subport stops all audio). 3-15 letters and digits ending in "AP"
    pub camera_model: String,
    /// start the task factory
    pub tasks: bool,
    /// uid of iOS task processes; None = xnuhost's own
    pub task_uid: Option<u32>,
    /// log-level=N (0 errors, 1 info, 2 and more debug), -v debug
    pub log_level: Level,
    pub legacy_boot_args: bool,
    /// a trapped dc set/way ends the guest's set/way loop of its level at once (sysreg.rs): on by default
    pub setway_skip: bool,
    /// virtio_blk.rs: the Data store's flushes on a thread of their own, completed later (the guest driver asks): on
    pub blk_late_flush: bool,
    /// perf.rs: seconds between two "perf:" reports; 0 = only at the stop and on SIGQUIT; None = perf's default (30)
    pub perf_log: Option<u32>,
    /// task.rs: microseconds a vCPU (spin-host) and an iOS thread (spin-task) spin for the other side of a hand-off
    /// before they sleep in a futex; None = task's defaults
    pub spin_host: Option<u32>,
    pub spin_task: Option<u32>,
    pub cpu_pin: CpuPin,
    /// cpu-fast-first=0|1: order P vCPUs fastest host core first (None: ONEIOS_CPU_FAST_FIRST env decides).
    pub cpu_fast_first: Option<bool>,
    /// cpu-pin-core-ctl=0|1: keep 1:1 core pins even when Qualcomm core_ctl is present (None: ONEIOS_CPU_PIN_CORE_CTL env decides).
    pub cpu_pin_core_ctl: Option<bool>,
    /// wifi-cell-if-no-wifi=0|1: wifi=auto gives iOS the made-up network over mobile data (wifi=cell) when One UI had
    /// no Wi-Fi address but a mobile one at the switch (None: ONEIOS_WIFI_CELL_IF_NO_WIFI env decides; docs/cellular.md 4).
    pub wifi_cell_if_no_wifi: Option<bool>,
    /// cell-iradio=0|1: in wifi=cell, xnuhost becomes rild's IRadio client for the SIM's slot (None: ONEIOS_CELL_IRADIO).
    pub cell_iradio: Option<bool>,
    /// None selects native radio automatically on supported Takeover sessions; false keeps the legacy path.
    pub native_cellular: Option<bool>,
    /// task.rs: task_map orders ride on the next release of one of the task's threads (on)
    pub map_defer: bool,
    /// The switches of docs/switches.md (each one key, read once at the start; the defaults are main's behaviour):
    /// wifi-ring-wait, wifi-send-wait, wifi-buffers (1), wifi-joined-scan (cache): the Wi-Fi bridge
    pub wifi_ring_wait: bool,
    pub wifi_send_wait: bool,
    pub wifi_buffers: bool,
    pub wifi_joined_scan: WifiJoinedScan,
    /// encoder-10bit (main10), encoder-warmup (1): the video encoder
    pub encoder_10bit: Encoder10,
    pub encoder_warmup: bool,
    /// Existing Android KeyMint alias for the experimental keystore transport.
    pub keystore_tee_alias: Option<String>,
    /// The device-identity profile (docs/userland.md "The device identity", oneios_switches::identity; the session
    /// config via `oneios-tool phone identity`). Each None (unset or "off"): no property, the tree as before.
    /// identity-serial: the root's serial-number (MobileGestalt's SerialNumber, IOPlatformSerialNumber)
    pub identity_serial: Option<String>,
    /// identity-mlb: the root's mlb-serial-number (MobileGestalt's MLBSerialNumber)
    pub identity_mlb: Option<String>,
    /// identity-imei: /baseband device-imei (libMobileGestalt reads IODeviceTree:/baseband device-imei)
    pub identity_imei: Option<String>,
    /// identity-ecid: /chosen unique-chip-id instead of the one kept with the Data store (DATA/unique-chip-id)
    pub identity_ecid: Option<u64>,
    /// identity-model: the root's model-number (MobileGestalt's ModelNumber and RegionInfo; Settings > About "Model Number")
    pub identity_model: Option<String>,
    /// identity-udid-version: /product udid-version (2: UniqueDeviceID is CHIPID-ECID, as on the iPhone18,2)
    pub identity_udid_version: Option<u32>,
    /// identity-production-fuses=auto|0|1 (default auto): production-fused DT properties in `/chosen` and
    /// root `region-info`/`regulatory-model-number`. `auto` enables them only when `addons/liboneios-activation.dylib`
    /// is present in the loaded boot addon, the kernel supports `oneios-appleid-compat`, and neither
    /// `sheng-gpu-addon=0` nor `oneios-appleid-compat=0` disables it (issue #109).
    pub identity_production_fuses: ProductionFusesMode,
    /// astc (1): the device tree's GPU feature sets keep APPLE2 and MTL2,2, so MobileGestalt answers DeviceSupportsASTC
    /// and CoreUI and Core Animation hand ASTC images to the GPU (NativeMetal's frontend lays them out, DVMLinearTextureLayout)
    /// instead of decoding them on the CPU; 0: both dropped, as before 2026-11-25 (runtime/loader machine.rs set_featuresets)
    pub astc: bool,
    /// display-resolution (auto): preset for guest frame resolution (auto | balanced | native); explicit width/height win.
    pub display_resolution: DisplayResolution,
    /// display-hz (auto): preset for guest refresh rate (auto | 60 | 120); explicit hz= wins.
    pub display_hz: DisplayHz,
    /// display-post (apart): the display helper reads and answers each frame while it waits for a buffer and posts
    /// the last (fix/frame-path); serial: it reads no frame until the last is posted (before 2026-11-24)
    pub display_post_serial: bool,
    /// display-ack (done): when the guest's direct-path scanout flush is answered, i.e. when the compositor may draw
    /// into its surface again. done: when the helper says the frame is in its layer (2026-11-23; its copy costs the
    /// answer 1.3-3.7 ms in every logged frame). send: while at most `DIRECT_SLOTS - 1` frames are out unconfirmed,
    /// the flush is answered as soon as the frame's message is on the helper's socket and its slot is written; the
    /// helper's later answer is counted only (its copy time), never answered again. With `sheng-vsync` above 60 Hz
    /// this also puts `sheng-vsync-grid=1` on the boot args (the guest tick stays on its absolute 1/hz grid after a
    /// late fire instead of restarting its cadence from the late time). The A/B switch for the phone's 120 fps boot
    /// (out/session-logs/2026-12-03: interval p50 16.8 ms = two 8.33 ms beats while all pipe stages fit in one).
    pub display_ack_send: bool,
    /// Experimental Vulkan copy for compatible native atomic DRM Takeover sessions.
    pub display_drm_gpu_blit: bool,
    /// display-present (ahb, 2026-11-25): the helper posts its frames in write-only AHardwareBuffers on a child of the
    /// layer (oneios-display xhd::present, ported from YumikoHayamato/OneiOS cdb297bbf: no CPU cache maintenance of the
    /// whole buffer at each lock and post); window: through the layer's window, as before
    pub display_present_ahb: bool,
    /// decoder (auto), decoder-codecs (h264,hevc,vp9,av1; bits of oneencoder::proto::DECODER_CODECS): the video decoder
    pub decoder: Decoder,
    pub decoder_codecs: u32,
    /// gpu-blob-entries=N (65532, 78c4b86; 16384 before): the most entries of a guest 3D blob the device takes
    pub gpu_blob_entries: u32,
    /// gpu-down (governor): when the GPU level leaves the top
    pub gpu_down: GpuDown,
    /// gpu-kgsl-ui-rb (0): keep render server and front app out of Android's UI ringbuffer (4-7)
    pub gpu_kgsl_ui_rb: bool,
    /// gpu-off-level (1): hold KGSL at its lowest level while iOS's display is off
    pub gpu_off_level: bool,
    /// gpu-anim-hold-ms (0, off): opt-in animation-window GPU residency floor in ms (0..=10000; also
    /// `ONEIOS_GPU_ANIM_HOLD_MS`). Holds `Level::Top` and the 120 Hz 8.33 ms budget across touch gestures and new
    /// foreground app launches (`Class::Front`) so app open/close animations do not step down `Top -> Mid -> Governor`
    /// after a launch-fault stall (2026-12-03 FPS-reality audit: `addon24446` logged `up +87/down +85`, `over budget +257`).
    pub gpu_anim_hold_ms: u32,
    pub s26_gpu_refresh_budget: bool,
    pub s26_gpu_blob_prep: bool,
    /// Frame transfers outside the virtio-GPU core lock, scoped to a confirmed S25 Ultra model.
    pub gpu_frame_offload: bool,
    /// Paced task trimming under ordinary pressure, scoped to a confirmed S25 Ultra model.
    pub task_trim_pacing: bool,
    /// cpu-ui-hold-ms (0, off): keeps the clamp of the last interactive turn for this many milliseconds
    /// at idle entry under uclamp-rule=work.
    pub cpu_ui_hold_ms: u32,
    /// frame-gap-probe (0, off): reports aggregate vCPU activity between consecutive flushes.
    /// Reads each started vCPU's schedstat at every flush when enabled.
    pub frame_gap_probe: bool,
    /// stop-loop (wait): for the fork's stop loop; xnuhost checks it and names it in the switches line
    pub stop_loop: StopLoop,
    /// uclamp-rule (work): who sets the vCPU threads' clamps and where drm2kgsl's boost goes
    pub uclamp_rule: UclampRule,
    /// task.rs, "The trim": an idle task's host mappings are dropped (on)
    pub task_trim: bool,
    /// task-trim-idle=SECONDS (30): no release for this long and a task is trimmed
    pub task_trim_idle: u32,
    /// timer-coalesce (on): a later deadline or a cancel leaves the vCPU's host timer armed (cpu::TIMER_COALESCE)
    pub timer_coalesce: bool,
    /// non-pac-emu (auto): ARMv8.0 software PAC/LSE/RCpc SIGILL emulation (arm64_emu.rs); inactive when XH_FEATURE_PAC != 0
    pub non_pac_emu: NonPacEmu,
    /// a64-table=PATH ("" = auto-discover `<stage>/config/a64-patch-table.bin` or `<image>/a64-patch-table.bin` when
    /// non-pac-emu is active): runtime `A64T` v1 patch table for ARMv8.0 hosts. Ignored when non-pac-emu is inactive.
    pub a64_table: String,
    /// thermal-cap= (on by default): at the cell's critical temperature, narrow the vCPUs to fewer host cores.
    /// Set to 0 to keep every core while still reporting the thermal level to iOS (NoNameBuilder/OneiOS 23cb7469).
    pub thermal_cap: bool,
    /// thermal-cap-dwell-ms= (0, off): once the thermal step stands, a lower one applies only after this long (a
    /// raise applies at once; `ONEIOS_THERMAL_CAP_DWELL_MS`). The S24 Ultra rides its 48-50 C SLEEPING threshold
    /// under a load that does not end: the step in at 50.0 C, out under 48.0 C, in again within 30-60 s
    /// (2026-12-03: 15 in and 12 out across four sessions), each toggle re-placing every vCPU. A dwell of a few
    /// times the poll keeps the step until the case has settled; opt-in until a phone boot compares the rides.
    pub thermal_cap_dwell_ms: u32,
    /// Thermal-step uclamp.max. An explicit 0 selects affinity narrowing; None uses the environment fallback.
    pub thermal_cap_uclamp_max: Option<u32>,
    pub selftest: bool,
    /// runtime/bridges devices (network, sound, haptics, Bluetooth, CPU placement); by mode unless given
    pub bridges: bool,
    /// "EEPPPPPP": the cluster type of each vCPU, overriding the bridges' plan ("" = the plan, else all P)
    pub clusters: String,
    pub bluetooth: Bluetooth,
    pub haptics: Haptics,
    /// haptics-native-impacts: true the vibrator HAL's presets for iOS's taps, host and guest together (docs/hardware.md
    /// 5: hw-backend-haptics=treble, no fallback; oneios_native_impacts=1 added to the boot arguments); false off; None
    /// unset (ONEIOS_HAPTIC_NATIVE_IMPACTS decides, as before)
    pub haptics_native_impacts: Option<bool>,
    pub wifi: Wifi,
    /// hw-backend=samsung|treble, hw-backend-<bridge>=..., hw-backend-fallback=0|1: which form of the phone's hardware
    /// each bridge uses (onebridges::hw; docs/hardware.md, "Hardware backends")
    pub hw: HwSettings,
    /// The host phone (onebridges::hw; docs/hardware.md, "The host device"): host-device=auto|none|NAME ("" unset:
    /// auto), host-props=FILE (a getprop dump read instead of the property area), host-root=DIR (stands for / for the
    /// sysfs and proc fallbacks). The finish sets host (None: none or unknown) and host_line, the start's one line.
    pub host_device: String,
    pub host_props: String,
    pub host_root: String,
    pub host: Option<Host>,
    pub host_line: String,
    // The camera CPU-spin workaround is not safe to infer from an SM8650/board fallback.
    confirmed_s24_ultra_b: bool,
    native_touch_wake_host: bool,
    s24_motion_coalesce_host: bool,
    s25_plus_gpsd_loop_host: bool,
    /// Non-fatal warnings collected while reading `xnuhost.conf` files (unknown keys, malformed lines): logged at start
    /// instead of refusing to boot the image.
    pub conf_warnings: Vec<String>,
}

impl Default for Config {
    fn default() -> Self {
        Config::new()
    }
}

/// C's copy(): a text that would not fit the C buffer of `size` bytes is refused.
fn text(value: &str, size: usize) -> Result<String, BadSetting> {
    if value.len() >= size {
        Err(BadSetting)
    } else {
        Ok(value.to_owned())
    }
}

/// Extra validation detail for keys that report expected values on error (preserves existing error text for other keys).
fn bad_setting_message(prefix: &str, key: &str) -> String {
    match key {
        "vm-backend" => format!("{prefix} (expected one of: xnuhost, auto, kvm, gunyah)"),
        "gunyah-mem-mib" => format!("{prefix} (expected a whole number in 0..=65536 MiB)"),
        "gunyah-vcpus" => format!("{prefix} (expected a whole number in 0..={MAX_CPUS})"),
        "gunyah-crosvm" => format!("{prefix} (expected a path shorter than 512 bytes)"),
        "gunyah-force" => format!("{prefix} (expected 0, 1, no, yes, false, or true)"),
        _ => prefix.to_owned(),
    }
}

use oneios_switches::identity;
/// What the OneOS switch may stop in session-mode=takeover (takeover-stops=): One UI's zygote's restart list, which
/// every return restarts already, less what a bridge uses (docs/plan-ios-first-session.md 4, stage 2b). The first six
/// are the switch's default; netd and media only when named (a Wi-Fi join and an encode without them are not yet
/// checked on the phone). The list is the switch catalog's (oneios-switches), which oneios-tool's `conf` checks with.
pub use oneios_switches::TAKEOVER_STOPPABLE;

/// takeover-stops=: default, none, or names of TAKEOVER_STOPPABLE separated by commas, each once.
fn takeover_stops_ok(value: &str) -> bool {
    if value == "default" || value == "none" {
        return true;
    }
    let names: Vec<&str> = value.split(',').collect();
    names.iter().all(|n| TAKEOVER_STOPPABLE.contains(n))
        && names.iter().enumerate().all(|(i, n)| !names[..i].contains(n))
}

/// camera-model=: 3 to 15 letters and digits that end in "AP" (CMCapture takes the name less "AP" as a folder name;
/// the kernel, hosted 0088, makes a link of that name), so nothing else reaches the device tree or a path.
fn camera_model_ok(value: &str) -> bool {
    (3..=15).contains(&value.len()) && value.ends_with("AP") && value.bytes().all(|b| b.is_ascii_alphanumeric())
}

/// The device-identity profile's text keys (identity-serial, identity-mlb, identity-imei): "off" is unset (None, no
/// property); anything else must pass `ok` (oneios_switches::identity), so nothing else reaches the device tree.
fn identity_text(value: &str, ok: fn(&str) -> bool) -> Result<Option<String>, BadSetting> {
    if value == "off" {
        Ok(None)
    } else if ok(value) {
        Ok(Some(value.to_owned()))
    } else {
        Err(BadSetting)
    }
}

impl Config {
    /// The `identity:` line of the device-identity profile (one line each boot, kept on): what the device tree gets,
    /// the values masked to their last four characters (an IMEI is the owner's phone's). `chip` is the boot's
    /// /chosen unique-chip-id (identity-ecid= or the one kept with the Data store).
    pub fn identity_line(&self, chip: Option<xnuloader::machine::ChipId>) -> String {
        use identity::{masked, udid_v2};
        let text = |v: &Option<String>| v.as_deref().map_or("unset".to_owned(), masked);
        let ecid = match (self.identity_ecid, chip) {
            (Some(_), _) => "identity-ecid",
            (None, Some(_)) => "kept with the Data store",
            (None, None) => "none",
        };
        let udid = match (self.identity_udid_version, chip) {
            (Some(2), Some(c)) => format!("2 (UDID {})", masked(&udid_v2(c.chip, c.unique))),
            (Some(v), _) => v.to_string(),
            (None, _) => "unset (MobileGestalt's own)".to_owned(),
        };
        let model = self.identity_model.as_deref().unwrap_or("unset");
        let fuses = self.identity_production_fuses.as_str();
        format!(
            "identity: profile serial {}, mlb {}, imei {}, model {model}, ecid {ecid}, udid-version {udid}, production-fuses {fuses}",
            text(&self.identity_serial),
            text(&self.identity_mlb),
            text(&self.identity_imei)
        )
    }
}

/// One of a setting's names.
fn named<T>(parsed: Option<T>) -> Result<T, BadSetting> {
    parsed.ok_or(BadSetting)
}

/// ios16-serial=: 8 to 20 characters of A-Z and 0-9, the loader's serial_number_property rule (the plain text,
/// NUL-padded to 32 bytes).
fn ios16_serial_ok(value: &str) -> bool {
    xnuloader::machine::serial_number_property(value).is_some()
}

/// memory-class=: exact match against the catalog's choice list (off, auto, or a CoreUI class ID).
fn parse_memory_class(value: &str) -> Option<MemoryClass> {
    match value {
        "off" => Some(MemoryClass::Off),
        "auto" => Some(MemoryClass::Auto),
        "0" => Some(MemoryClass::Fixed(0)),
        "1" => Some(MemoryClass::Fixed(1)),
        "2" => Some(MemoryClass::Fixed(2)),
        "3" => Some(MemoryClass::Fixed(3)),
        "4" => Some(MemoryClass::Fixed(4)),
        "6" => Some(MemoryClass::Fixed(6)),
        "8" => Some(MemoryClass::Fixed(8)),
        "9" => Some(MemoryClass::Fixed(9)),
        "12" => Some(MemoryClass::Fixed(12)),
        "15" => Some(MemoryClass::Fixed(15)),
        "16" => Some(MemoryClass::Fixed(16)),
        _ => None,
    }
}

/// 1/yes/true, 0/no/false.
fn flag(value: &str) -> Result<bool, BadSetting> {
    match value {
        "1" | "yes" | "true" => Ok(true),
        "0" | "no" | "false" => Ok(false),
        _ => Err(BadSetting),
    }
}

/// One of two named values: `off` false, `on` true.
fn named_bool(value: &str, off: &str, on: &str) -> Result<bool, BadSetting> {
    if value == off {
        Ok(false)
    } else if value == on {
        Ok(true)
    } else {
        Err(BadSetting)
    }
}

/// A whole decimal number in [lo, hi] (strtol: leading blanks and a sign allowed, nothing after).
fn number(value: &str, lo: i64, hi: i64) -> Result<u32, BadSetting> {
    match parse::strtol(value, 10) {
        Some((v, rest)) if rest.is_empty() && (lo..=hi).contains(&v) => Ok(v as u32),
        _ => Err(BadSetting),
    }
}

/// A size below 1 TiB.
fn size_below_tib(value: &str) -> Result<u64, BadSetting> {
    match parse_size(value) {
        Some(v) if v < 1 << 40 => Ok(v),
        _ => Err(BadSetting),
    }
}

/// A RAM headroom (ram-host-floor, ram-session-reserve, ram-gpu-reserve, ram-unlock-below): 0 or 1 MiB to 1 TiB, as
/// the switches catalog says. A bare number is bytes: `ram-session-reserve=2048` was 2 KiB, which the lock's minimum
/// raised to 512 MiB, and the 2026-12-06 Boot 15 then locked 6656 MiB until the host swapped and killed xnuhost. Now
/// it is refused (a warning, and the default stays).
fn headroom_size(value: &str) -> Result<u64, BadSetting> {
    match size_below_tib(value)? {
        v if v == 0 || v >= MIB => Ok(v),
        _ => Err(BadSetting),
    }
}

fn is_c_space(b: u8) -> bool {
    matches!(b, b' ' | b'\t' | b'\n' | b'\r' | 0x0b | 0x0c)
}

/// `%Nu` of sscanf: optional blanks, an optional '+', 1..=width digits. The value and what follows.
fn scan_unsigned(text: &str, width: usize) -> Option<(u32, &str)> {
    let t = text.trim_start_matches(|c: char| c.is_ascii() && is_c_space(c as u8));
    let (t, budget) = match t.strip_prefix('+') {
        Some(rest) => (rest, width - 1),
        None => (t, width),
    };
    let n = t.bytes().take(budget).take_while(u8::is_ascii_digit).count();
    if n == 0 {
        return None;
    }
    Some((t[..n].parse().ok()?, &t[n..]))
}

/// panel-fallback's WxH or WxH@HZ.
fn panel_fallback(value: &str) -> Option<PanelMode> {
    let (width, rest) = scan_unsigned(value, 5)?;
    let rest = rest.strip_prefix('x')?;
    let (height, rest) = scan_unsigned(rest, 5)?;
    let hz = match rest.strip_prefix('@') {
        None if rest.is_empty() => 0,
        None => return None,
        Some(rest) => match scan_unsigned(rest, 3)? {
            (hz, "") if (24..=240).contains(&hz) => hz,
            _ => return None,
        },
    };
    (width > 0 && height > 0 && width <= 16384 && height <= 16384).then_some(PanelMode { width, height, hz })
}

impl Config {
    /// xh_config_defaults.
    pub fn new() -> Self {
        // One vCPU per core of the host, up to the 8 the phone has (the bridges give them its cluster types).
        let cores = std::thread::available_parallelism().map(|n| n.get()).unwrap_or(1);
        Config {
            given: BTreeSet::new(),
            unsupported_mode: None,
            unsupported_display: None,
            session_abi: 1,
            mode: Mode::Takeover,
            runtime: String::new(),
            image: String::new(),
            data: String::new(),
            session: String::new(),
            kernel: String::new(),
            identity: String::new(),
            boot_args: String::new(),
            boot_args_add: String::new(),
            ncpu: cores.clamp(1, MAX_CPUS) as u32,
            ram_bytes: 0, // ram=auto
            ram_view: 0,
            ram_percent: RAM_AUTO_PERCENT,
            ram_host_floor: RAM_AUTO_FLOOR,
            ram_meminfo: String::new(),
            ram_auto_total: 0,
            ram_auto_available: 0,
            ram_auto_bound: None,
            ram_giveback: false,
            ram_ondemand: false,
            ram_prefault: true,
            ram_lock: true,
            ram_lock_expected: false,
            ram_session_reserve: RAM_SESSION_RESERVE,
            ram_unlock_below: RAM_UNLOCK_BELOW,
            ram_fit_on: true,
            ram_huge: true,
            ram_heap: false,
            ram_gpu_reserve: RAM_GPU_RESERVE,
            ram_pagetable_percent: RAM_PAGETABLE_PERCENT,
            ram_hold_percent: RAM_HOLD_PERCENT,
            ram_tasks: RAM_TASKS,
            ram_task_cost: RAM_TASK_COST,
            ram_fit_terms_old: false,
            ram_tasks_awake: RAM_TASKS_AWAKE,
            ram_task_idle_cost: RAM_TASK_IDLE_COST,
            ram_fit: 0,
            ram_fit_available: 0,
            ram_lock_fit: 0,
            host_mem_log: 30,
            usb_log: 3,
            return_graceful_ms: 0,
            ready_content_wait: READY_CONTENT_WAIT,
            disks: Vec::new(),
            display: DisplayBackend::Shm,
            display_format: DisplayFormat::Bgrx8,
            gpu: Gpu::Auto,
            gpu_level: GpuLevel::Deadline,
            gpu_node: String::new(),
            gpu_priority: true,
            width: 0,
            height: 0,
            hz: 0,
            panel_fallback: None,
            scale: 3,
            scale_fixup: true,
            corner_radius: 0,
            artwork_subtype: 0,
            ios16_fixup: true,
            ios16_serial: IOS16_SERIAL.to_owned(),
            text_fixups: TextFixups::default(),
            input: true,
            display_direct: true,
            touch_exclusive: false, // the touchscreen grab: a bench preview, or session-mode=takeover (which turns it on)
            touch_wake_gesture: true,
            session_mode: SessionMode::Hosted, // the default session, byte for byte as before session-mode existed
            takeover_stops: String::new(),
            s25_case_cpu_cap: false,
            takeover_reclaim: true,
            takeover_swappiness: None,
            host_info: false,
            touch_sleep: true,
            input_script: String::new(),
            pen: Pen::Off,
            pen_rotate: PenRotate::Auto,
            pen_mirror: false,
            sensors: Sensors::Auto, // on by default since 2026-11-25 (the owner: every new fix on); off: no socket opened
            sensors_hz: 50,
            sensors_light: None,
            product_id: true,
            memory_class: MemoryClass::Off,
            brightness_hold_off: false,
            clocks_top_oneui: false,
            haptic_min_intensity: 0,
            vm_backend: VmBackend::Xnuhost,
            gunyah_mem_mib: 0,
            gunyah_vcpus: 0,
            gunyah_crosvm: String::new(),
            gunyah_force: false,
            encoder: Encoder::Off,
            camera_vm: CameraVm::Hide,
            camera_model: CAMERA_MODEL.to_owned(),
            tasks: true,
            task_uid: None,
            log_level: Level::Info,
            legacy_boot_args: false,
            setway_skip: true,
            blk_late_flush: true,
            perf_log: None,
            spin_host: None,
            spin_task: None,
            cpu_pin: CpuPin::On,
            cpu_fast_first: None,
            cpu_pin_core_ctl: None,
            wifi_cell_if_no_wifi: None,
            cell_iradio: None,
            native_cellular: None,
            map_defer: true,
            wifi_ring_wait: true,
            wifi_send_wait: true,
            wifi_buffers: true,
            wifi_joined_scan: WifiJoinedScan::Cache,
            encoder_10bit: Encoder10::Main10,
            encoder_warmup: true,
            keystore_tee_alias: None,
            identity_serial: None,
            identity_mlb: None,
            identity_imei: None,
            identity_ecid: None,
            identity_model: None,
            identity_udid_version: None,
            identity_production_fuses: ProductionFusesMode::Auto,
            astc: true,
            display_resolution: DisplayResolution::Auto,
            display_hz: DisplayHz::Auto,
            display_post_serial: false,
            display_present_ahb: true,
            display_ack_send: false,
            display_drm_gpu_blit: false,
            decoder: Decoder::Auto,
            decoder_codecs: oneencoder::switches::ALL_CODECS,
            gpu_blob_entries: GPU_BLOB_ENTRIES,
            gpu_down: GpuDown::Governor,
            gpu_kgsl_ui_rb: false,
            gpu_off_level: true,
            gpu_anim_hold_ms: 0,
            s26_gpu_refresh_budget: false,
            s26_gpu_blob_prep: false,
            gpu_frame_offload: false,
            task_trim_pacing: false,
            cpu_ui_hold_ms: 0,
            frame_gap_probe: false,
            stop_loop: StopLoop::Wait,
            uclamp_rule: UclampRule::Work,
            task_trim: true,
            task_trim_idle: TASK_TRIM_IDLE,
            timer_coalesce: true,
            non_pac_emu: NonPacEmu::Auto,
            a64_table: String::new(),
            thermal_cap: true,
            thermal_cap_dwell_ms: 0,
            thermal_cap_uclamp_max: None,
            selftest: false,
            bridges: true,
            clusters: String::new(),
            bluetooth: Bluetooth::Auto,
            haptics: Haptics::Auto,
            haptics_native_impacts: None,
            wifi: Wifi::Auto,
            hw: HwSettings::default(), // every bridge samsung unless hw-backend says otherwise
            host_device: String::new(),
            host_props: String::new(),
            host_root: String::new(),
            host: None,
            host_line: String::new(),
            confirmed_s24_ultra_b: false,
            native_touch_wake_host: false,
            s24_motion_coalesce_host: false,
            s24_motion_coalesce: true,
            s25_plus_gpsd_loop_host: false,
            conf_warnings: Vec::new(),
        }
    }

    /// Whether `key` was set here (the command line, or this file): what C kept as "not -1".
    pub fn given(&self, key: &str) -> bool {
        self.given.contains(key)
    }

    /// xh_config_set: one KEY=VALUE. A refused value changes nothing.
    pub fn set(&mut self, key: &str, value: &str) -> Result<(), BadSetting> {
        self.set_checked(key, value).map_err(|_| BadSetting)
    }

    /// Like [`Config::set`], distinguishing an unknown key from a known key with an invalid value.
    fn set_checked(&mut self, key: &str, value: &str) -> Result<(), SetError> {
        let mut next = self.clone();
        next.apply(key, value)?;
        if let Some(k) = GIVEN_KEYS.iter().find(|k| **k == key) {
            next.given.insert(k);
        }
        *self = next;
        Ok(())
    }

    fn apply(&mut self, key: &str, value: &str) -> Result<(), SetError> {
        let fmt_ok = |ok: bool| if ok { Ok(()) } else { Err(SetError::BadValue) };
        match key {
            "session-abi" => self.session_abi = parse::atoi(value),
            "mode" => {
                text(value, 16)?;
                match Mode::parse(value) {
                    Some(m) => {
                        self.mode = m;
                        self.unsupported_mode = None;
                    }
                    None => self.unsupported_mode = Some(value.to_owned()),
                }
            }
            "runtime" => self.runtime = text(value, 512)?,
            "image" => self.image = text(value, 512)?,
            "data" => self.data = text(value, 512)?,
            "session" => self.session = text(value, 512)?,
            "kernel" => self.kernel = text(value, 512)?,
            "identity" => self.identity = text(value, 512)?,
            "boot-args" => self.boot_args = text(value, BOOT_ARGS_SIZE)?,
            "boot-args-add" => self.boot_args_add = text(value, BOOT_ARGS_SIZE)?,
            "display" => {
                text(value, 16)?;
                match DisplayBackend::parse(value) {
                    Some(d) => {
                        self.display = d;
                        self.unsupported_display = None;
                    }
                    None => self.unsupported_display = Some(value.to_owned()),
                }
            }
            "display-format" => self.display_format = named(DisplayFormat::parse(value))?,
            "gpu" => self.gpu = named(Gpu::parse(value))?,
            "gpu-level" => self.gpu_level = named(GpuLevel::parse(value))?,
            "gpu-node" => self.gpu_node = text(value, 128)?,
            "gpu-priority" => self.gpu_priority = number(value, 0, 1)? == 1,
            "cpus" => {
                let n = i64::from(parse::atoi(value));
                fmt_ok((1..=MAX_CPUS as i64).contains(&n))?;
                self.ncpu = n as u32;
            }
            "ram" => {
                self.ram_bytes = if value == "auto" {
                    0
                } else {
                    match parse_size(value) {
                        Some(v) if v != 0 => v,
                        _ => return Err(SetError::BadValue),
                    }
                };
            }
            "ram-view" => {
                self.ram_view = match value {
                    "off" => 0,
                    "auto" => RAM_VIEW_AUTO,
                    _ => size_below_tib(value)?,
                }
            }
            "ram-percent" => self.ram_percent = number(value, 10, 100)?,
            "ram-host-floor" => self.ram_host_floor = headroom_size(value)?,
            "ram-meminfo" => self.ram_meminfo = text(value, 256)?,
            "host-mem-log" => self.host_mem_log = number(value, 0, 86400)?,
            "usb-log" => self.usb_log = number(value, 0, 3600)?,
            "ram-giveback" => self.ram_giveback = flag(value)?,
            "ram-ondemand" => self.ram_ondemand = flag(value)?,
            "ram-prefault" => self.ram_prefault = flag(value)?,
            "ram-lock" => self.ram_lock = flag(value)?,
            "ram-session-reserve" => self.ram_session_reserve = headroom_size(value)?,
            "ram-fit" => self.ram_fit_on = flag(value)?,
            "ram-huge" => self.ram_huge = flag(value)?,
            "ram-heap" => self.ram_heap = flag(value)?,
            "ram-gpu-reserve" => self.ram_gpu_reserve = headroom_size(value)?,
            "ram-pagetable-percent" => self.ram_pagetable_percent = number(value, 0, 50)?,
            "ram-hold-percent" => self.ram_hold_percent = number(value, 0, 50)?,
            "ram-tasks" => self.ram_tasks = number(value, 0, 4096)?,
            "ram-task-cost" => self.ram_task_cost = size_below_tib(value)?,
            "ram-fit-terms" => {
                self.ram_fit_terms_old = match value {
                    "tasks" => false,
                    "old" => true,
                    _ => return Err(SetError::BadValue),
                }
            }
            "ram-unlock-below" => self.ram_unlock_below = headroom_size(value)?,
            "return-graceful-ms" => self.return_graceful_ms = number(value, 0, 120000)?,
            "ready-content-wait" => self.ready_content_wait = number(value, 0, 480)?,
            "width" => self.width = parse::atoi(value) as u32,
            "height" => self.height = parse::atoi(value) as u32,
            "hz" => {
                let hz = parse::atoi(value) as u32;
                fmt_ok(hz == 0 || (24..=240).contains(&hz))?;
                self.hz = hz;
            }
            // WxH or WxH@HZ: the mode a session assumes when the panel cannot be read (panel_fallback)
            "panel-fallback" => self.panel_fallback = Some(panel_fallback(value).ok_or(BadSetting)?),
            "scale" => {
                let scale = parse::atoi(value) as u32;
                fmt_ok(scale == 2 || scale == 3)?;
                self.scale = scale;
            }
            "scale-fixup" => self.scale_fixup = flag(value)?,
            "corner-radius" => {
                let radius = parse::atoi(value) as u32;
                fmt_ok(radius <= 200)?;
                self.corner_radius = radius;
            }
            "artwork-subtype" => {
                let subtype = parse::atoi(value) as u32;
                fmt_ok(subtype <= 10000)?;
                self.artwork_subtype = subtype;
            }
            "ios16-fixup" => self.ios16_fixup = flag(value)?,
            "ios16-serial" => {
                fmt_ok(ios16_serial_ok(value))?;
                self.ios16_serial = value.to_owned();
            }
            "text-fixup" => {
                // FILE,OFFSET,ORIGINAL,REPLACEMENT in hex, as UniXNU's [payload] text_fixups (the kernel checks them again)
                let commas = value.bytes().filter(|&b| b == b',').count();
                fmt_ok(commas == 3 && value.len() < 160)?;
                fmt_ok(self.text_fixups.push_within(value, TEXT_FIXUPS_SIZE))?;
            }
            "input" => self.input = flag(value)?,
            "display-direct" => self.display_direct = flag(value)?,
            "touch-exclusive" => self.touch_exclusive = flag(value)?,
            "touch-wake-gesture" => self.touch_wake_gesture = flag(value)?,
            // hosted (the default) or takeover (docs/booter.md 2.9d): the finish checks the host table and the mode
            "session-mode" => self.session_mode = named(SessionMode::parse(value))?,
            // the switch's stop list in session-mode=takeover: checked here, done by the switch
            "takeover-stops" if takeover_stops_ok(value) => self.takeover_stops = value.to_owned(),
            "takeover-stops" => return Err(SetError::BadValue),
            "s25-case-cpu-cap" => self.s25_case_cpu_cap = flag(value)?,
            "takeover-reclaim" => self.takeover_reclaim = flag(value)?,
            "takeover-swappiness" if value == "keep" => self.takeover_swappiness = None,
            "takeover-swappiness" => self.takeover_swappiness = Some(number(value, 0, 200)?),
            "input-script" => self.input_script = text(value, 512)?,
            "tasks" => self.tasks = flag(value)?,
            "task-uid" => self.task_uid = u32::try_from(parse::atoi(value)).ok(),
            "touch-sleep" => self.touch_sleep = flag(value)?,
            "pen" => self.pen = named(Pen::parse(value))?,
            "pen-rotate" => self.pen_rotate = named(PenRotate::parse(value))?,
            "pen-mirror" => self.pen_mirror = flag(value)?,
            "sensors" => self.sensors = named(Sensors::parse(value))?,
            "sensors-hz" => self.sensors_hz = number(value, 5, 200)?,
            "s24-motion-coalesce" => self.s24_motion_coalesce = flag(value)?,
            "sensors-light" => {
                self.sensors_light = if value == "auto" { None } else { Some(number(value, 0, 7)?) };
            }
            "product-id" => {
                fmt_ok(value == "auto" || value == "off")?;
                self.product_id = value == "auto";
            }
            "memory-class" => self.memory_class = named(parse_memory_class(value))?,
            "brightness-hold-off" => self.brightness_hold_off = flag(value)?,
            "clocks-top" => self.clocks_top_oneui = named_bool(value, "hardware", "oneui")?,
            "haptic-min-intensity" => self.haptic_min_intensity = number(value, 0, 1000)?,
            "vm-backend" => self.vm_backend = named(VmBackend::parse(value))?,
            "gunyah-mem-mib" => self.gunyah_mem_mib = number(value, 0, 65536)?,
            "gunyah-vcpus" => self.gunyah_vcpus = number(value, 0, MAX_CPUS as i64)?,
            "gunyah-crosvm" => self.gunyah_crosvm = text(value, 512)?,
            "gunyah-force" => self.gunyah_force = flag(value)?,
            "encoder" => self.encoder = named(Encoder::parse(value))?,
            "camera-vm" => self.camera_vm = named(CameraVm::parse(value))?,
            "camera-model" => {
                fmt_ok(camera_model_ok(value))?;
                self.camera_model = value.to_owned();
            }
            "bridges" => self.bridges = flag(value)?,
            "clusters" => {
                fmt_ok(value.len() <= MAX_CPUS && value.bytes().all(|b| b == b'E' || b == b'P'))?;
                self.clusters = value.to_owned();
            }
            "wifi" => self.wifi = named(Wifi::parse(value))?,
            "bluetooth" => self.bluetooth = named(Bluetooth::parse(value))?,
            "haptics" => self.haptics = named(Haptics::parse(value))?,
            "haptics-native-impacts" => self.haptics_native_impacts = Some(flag(value)?),
            "legacy-boot-args" => self.legacy_boot_args = flag(value)?,
            "setway-skip" => self.setway_skip = flag(value)?,
            "blk-late-flush" => self.blk_late_flush = flag(value)?,
            "perf-log" => self.perf_log = Some(number(value, 0, 86400)?),
            "spin-host" => self.spin_host = Some(number(value, 0, 1000)?),
            "spin-task" => self.spin_task = Some(number(value, 0, 1000)?),
            "cpu-pin" => {
                self.cpu_pin = match value {
                    "2" => CpuPin::Always,
                    _ if flag(value)? => CpuPin::On,
                    _ => CpuPin::Off,
                }
            }
            "cpu-fast-first" => self.cpu_fast_first = Some(flag(value)?),
            "cpu-pin-core-ctl" => self.cpu_pin_core_ctl = Some(flag(value)?),
            "wifi-cell-if-no-wifi" => self.wifi_cell_if_no_wifi = Some(flag(value)?),
            "cell-iradio" => self.cell_iradio = Some(flag(value)?),
            "native-cellular" => self.native_cellular = Some(flag(value)?),
            "map-defer" => self.map_defer = flag(value)?,
            "wifi-ring-wait" => self.wifi_ring_wait = flag(value)?,
            "wifi-send-wait" => self.wifi_send_wait = flag(value)?,
            "wifi-buffers" => self.wifi_buffers = flag(value)?,
            "wifi-joined-scan" => self.wifi_joined_scan = named(WifiJoinedScan::parse(value))?,
            "encoder-10bit" => self.encoder_10bit = named(Encoder10::parse(value))?,
            "encoder-warmup" => self.encoder_warmup = flag(value)?,
            "keystore-tee-alias" => {
                self.keystore_tee_alias = if value == "off" {
                    None
                } else {
                    fmt_ok(onebridges::proto::keystore_alias_valid(value))?;
                    Some(value.to_owned())
                };
            }
            "identity-serial" => self.identity_serial = identity_text(value, identity::serial_ok)?,
            "identity-mlb" => self.identity_mlb = identity_text(value, identity::mlb_ok)?,
            "identity-imei" => self.identity_imei = identity_text(value, identity::imei_ok)?,
            "identity-model" => self.identity_model = identity_text(value, identity::model_ok)?,
            "identity-ecid" => {
                self.identity_ecid = if value == "off" { None } else { Some(named(identity::parse_ecid(value))?) };
            }
            "identity-udid-version" => {
                self.identity_udid_version =
                    if value == "off" { None } else { Some(named(identity::parse_udid_version(value))?) };
            }
            "identity-production-fuses" => {
                self.identity_production_fuses = named(ProductionFusesMode::parse(value))?;
            }
            "astc" => self.astc = flag(value)?,
            "display-resolution" => self.display_resolution = named(DisplayResolution::parse(value))?,
            "display-hz" => self.display_hz = named(DisplayHz::parse(value))?,
            "display-post" => {
                self.display_post_serial = named(match value {
                    "apart" => Some(false),
                    "serial" => Some(true),
                    _ => None,
                })?
            }
            "display-present" => {
                self.display_present_ahb = named(match value {
                    "ahb" => Some(true),
                    "window" => Some(false),
                    _ => None,
                })?
            }
            "display-drm-gpu-blit" => self.display_drm_gpu_blit = flag(value)?,
            "display-ack" => {
                self.display_ack_send = named(match value {
                    "send" => Some(true),
                    "done" => Some(false),
                    _ => None,
                })?
            }
            "decoder" => self.decoder = named(Decoder::parse(value))?,
            "decoder-codecs" => self.decoder_codecs = named(oneencoder::switches::parse_codecs(value))?,
            "gpu-blob-entries" => self.gpu_blob_entries = number(value, 16384, i64::from(GPU_BLOB_ENTRIES))?,
            "gpu-down" => self.gpu_down = named(GpuDown::parse(value))?,
            "gpu-kgsl-ui-rb" => self.gpu_kgsl_ui_rb = flag(value)?,
            "gpu-off-level" => self.gpu_off_level = flag(value)?,
            "gpu-anim-hold-ms" => self.gpu_anim_hold_ms = number(value, 0, 10_000)?,
            "s26-gpu-refresh-budget" => self.s26_gpu_refresh_budget = flag(value)?,
            "s26-gpu-blob-prep" => self.s26_gpu_blob_prep = flag(value)?,
            "gpu-frame-offload" => self.gpu_frame_offload = flag(value)?,
            "task-trim-pacing" => self.task_trim_pacing = flag(value)?,
            "cpu-ui-hold-ms" => self.cpu_ui_hold_ms = number(value, 0, 10_000)?,
            "frame-gap-probe" => self.frame_gap_probe = flag(value)?,
            "stop-loop" => self.stop_loop = named(StopLoop::parse(value))?,
            "uclamp-rule" => self.uclamp_rule = named(UclampRule::parse(value))?,
            "task-trim" => self.task_trim = flag(value)?,
            "task-trim-idle" => self.task_trim_idle = number(value, 1, 86400)?,
            "timer-coalesce" => self.timer_coalesce = flag(value)?,
            "non-pac-emu" => self.non_pac_emu = named(NonPacEmu::parse(value))?,
            "a64-table" => self.a64_table = text(value, 512)?,
            "thermal-cap" => self.thermal_cap = flag(value)?,
            "thermal-cap-dwell-ms" => self.thermal_cap_dwell_ms = number(value, 0, 600_000)?,
            "thermal-cap-uclamp-max" => self.thermal_cap_uclamp_max = Some(number(value, 0, 1023)?),
            "ram-tasks-awake" => self.ram_tasks_awake = number(value, 0, 4096)?,
            "ram-task-idle-cost" => self.ram_task_idle_cost = size_below_tib(value)?,
            // hw-backend, hw-backend-<bridge>, hw-backend-fallback (onebridges::hw)
            _ if key.starts_with("hw-backend") => match self.hw.setting(key, value) {
                Ok(()) => {}
                Err(bhw::HwSettingError::NotOurs) => return Err(SetError::UnknownKey),
                Err(bhw::HwSettingError::BadValue) => {
                    // hw-backend-<unknown bridge>: treat an unrecognized bridge name as an unknown key when lenient,
                    // while still failing `Config::set` / `--set` / `--config`.
                    if let Some(name) = key.strip_prefix("hw-backend-") {
                        if name != "fallback" && Bridge::from_name(name).is_none() {
                            return Err(SetError::UnknownKey);
                        }
                    }
                    return Err(SetError::BadValue);
                }
            },
            "host-device" => {
                // auto, none or a name of the host table
                let known = value.eq_ignore_ascii_case("auto")
                    || value.eq_ignore_ascii_case("none")
                    || bhw::host_find(value).is_some();
                fmt_ok(known)?;
                self.host_device = text(value, 32)?;
            }
            "host-props" => self.host_props = text(value, 256)?,
            "host-root" => self.host_root = text(value, 256)?,
            "log-level" => self.log_level = Level::from_index(parse::atoi(value).into()),
            "disk" | "disk-rw" | "data-store" => {
                // disk=FILE (read-only), disk-rw=FILE[,SEED], data-store=FILE[,SEED]
                fmt_ok(self.disks.len() < MAX_DISKS)?;
                let (path, seed) = match value.split_once(',') {
                    Some((path, seed)) => (path, Some(seed)),
                    None => (value, None),
                };
                let writable = key != "disk";
                fmt_ok(!path.is_empty() && path.len() < 512 && (seed.is_none() || writable))?;
                let seed = match seed {
                    Some(seed) => text(seed, 512)?,
                    None => String::new(),
                };
                self.disks.push(DiskConfig { path: path.to_owned(), writable, data_store: key == "data-store", seed });
            }
            _ => return Err(SetError::UnknownKey),
        }
        Ok(())
    }

    /// xh_config_file: the "key=value" lines of a file (a missing file is fine; blank lines and # comments skipped).
    /// Strict: used for explicit `--config FILE` arguments.
    pub fn file(&mut self, path: &str) -> Result<(), ConfigError> {
        let file = match fs::File::open(path) {
            Ok(f) => f,
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => return Ok(()),
            Err(_) => return Err(ConfigError::silent()),
        };
        for (index, line) in BufReader::new(file).split(b'\n').enumerate() {
            let line = line.map_err(|_| ConfigError::silent())?;
            let line = String::from_utf8_lossy(&line);
            let line = line.trim_matches(|c: char| c.is_ascii() && is_c_space(c as u8));
            if line.is_empty() || line.starts_with('#') {
                continue;
            }
            let (key, value) = line.split_once('=').ok_or_else(ConfigError::silent)?;
            if self.set(key, value).is_err() {
                return Err(ConfigError::new(bad_setting_message(
                    &format!("{path}:{}: bad setting {key}", index + 1),
                    key,
                )));
            }
        }
        Ok(())
    }

    /// Reads an optional session `xnuhost.conf` file without letting an unknown key or malformed line refuse a boot:
    /// unknown keys and malformed lines (missing `=`, empty key, or whitespace in key) record a clear warning in
    /// [`Config::conf_warnings`] and are skipped, while known keys with invalid values still fail fast.
    pub fn file_lenient(&mut self, path: &str) -> Result<(), ConfigError> {
        let file = match fs::File::open(path) {
            Ok(f) => f,
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => return Ok(()),
            Err(e) => return Err(ConfigError::new(format!("cannot read {path}: {e}"))),
        };
        for (index, line) in BufReader::new(file).split(b'\n').enumerate() {
            let line = line.map_err(|e| ConfigError::new(format!("cannot read {path}: {e}")))?;
            let line = String::from_utf8_lossy(&line);
            let line = line.trim_matches(|c: char| c.is_ascii() && is_c_space(c as u8));
            if line.is_empty() || line.starts_with('#') {
                continue;
            }
            let Some((key, value)) = line.split_once('=') else {
                self.conf_warnings
                    .push(format!("{path}:{}: ignoring malformed line (expected KEY=VALUE): {line}", index + 1));
                continue;
            };
            if key.is_empty() || key.bytes().any(is_c_space) {
                self.conf_warnings.push(format!("{path}:{}: ignoring malformed key {key:?}", index + 1));
                continue;
            }
            match self.set_checked(key, value) {
                Ok(()) => {}
                Err(SetError::UnknownKey) => {
                    self.conf_warnings.push(format!("{path}:{}: ignoring unknown key {key}", index + 1));
                }
                Err(SetError::BadValue) => {
                    return Err(ConfigError::new(bad_setting_message(
                        &format!("{path}:{}: bad setting {key}", index + 1),
                        key,
                    )));
                }
            }
        }
        Ok(())
    }

    /// xh_config_args: the ONEIOS_* environment, then argv (argv[0] is the program).
    pub fn args(&mut self, argv: &[String]) -> Result<(), ConfigError> {
        self.args_with_env(argv, |name| std::env::var(name).ok())
    }

    /// [`Config::args`] with the environment read through `env` (the tests).
    pub fn args_with_env(&mut self, argv: &[String], env: impl Fn(&str) -> Option<String>) -> Result<(), ConfigError> {
        const ENVS: &[(&str, &str)] = &[
            ("ONEIOS_SESSION_ABI", "session-abi"),
            ("ONEIOS_MODE", "mode"),
            ("ONEIOS_RUNTIME", "runtime"),
            ("ONEIOS_IMAGE", "image"),
            ("ONEIOS_DATA", "data"),
            ("ONEIOS_SESSION", "session"),
        ];
        for (name, key) in ENVS {
            if let Some(v) = env(name).filter(|v| !v.is_empty()) {
                if self.set(key, &v).is_err() {
                    return Err(ConfigError::new(format!("bad {name}")));
                }
            }
        }
        if let Some(v) = env("ONEIOS_CONFIG").filter(|v| !v.is_empty()) {
            self.file_lenient(&v)?;
        }
        let mut i = 1;
        while i < argv.len() {
            let a = argv[i].as_str();
            i += 1;
            match a {
                "-v" => self.log_level = Level::Debug,
                "--selftest" => self.selftest = true,
                "--host-info" => self.host_info = true,
                "--no-input" => self.input = false,
                "--no-tasks" => self.tasks = false,
                "-h" | "--help" => return Err(ConfigError { lines: Vec::new(), usage: true }),
                _ if !a.starts_with("--") || i >= argv.len() => {
                    return Err(ConfigError::new(format!("unknown or incomplete argument {a}")).with_usage());
                }
                _ => {
                    let v = argv[i].as_str();
                    i += 1;
                    if a == "--config" {
                        if let Err(mut e) = self.file(v) {
                            e.lines.push(format!("cannot use {v}"));
                            return Err(e);
                        }
                    } else if a == "--set" {
                        let Some((key, value)) = v.split_once('=').filter(|_| v.len() < BOOT_ARGS_SIZE + 176) else {
                            return Err(ConfigError::new("--set takes KEY=VALUE"));
                        };
                        if self.set(key, value).is_err() {
                            return Err(ConfigError::new(bad_setting_message(&format!("bad setting {key}"), key)));
                        }
                    } else if self.set(&a[2..], v).is_err() {
                        return Err(ConfigError::new(bad_setting_message(&format!("bad value for {a}"), &a[2..])));
                    }
                }
            }
        }
        Ok(())
    }

    /// xh_config_finish: merges the image set's settings and the host phone's defaults, fills what depends on other
    /// values. `can_lock`: whether a lock of the RAM can work here (a test's answer, or ramfix::can_lock).
    pub fn finish_with(&mut self, can_lock: &dyn Fn() -> bool) -> Result<(), ConfigError> {
        if self.session_abi != 1 {
            return Err(ConfigError::new(format!("session ABI {} is not supported (this build: 1)", self.session_abi)));
        }
        if let Some(mode) = &self.unsupported_mode {
            return Err(ConfigError::new(format!("mode {mode} is not supported")));
        }
        if let Some(display) = &self.unsupported_display {
            return Err(ConfigError::new(format!("display {display} is not supported")));
        }
        // The image set may carry defaults of its own, and the stage carries a separate mutable user config beside
        // `image/` (`<stage>/config/xnuhost.conf`, outside the verified image payload and `manifest.json`). Precedence
        // (lowest to highest): host device table < image/xnuhost.conf < image/overlay/userland/xnuhost.conf <
        // <stage>/config/xnuhost.conf < ONEIOS_CONFIG / CLI (--config, --set, flags). Not read for a selftest.
        let mut image = Config::new();
        if !self.selftest {
            if self.image.is_empty() {
                return Err(ConfigError::new("--image DIR is required"));
            }
            image.file_lenient(&format!("{}/xnuhost.conf", self.image))?;
            // The userland hook's defaults of this image (legacy fallback and image-specific defaults such as scale= or 20F66 fixups).
            image.file_lenient(&format!("{}/overlay/userland/xnuhost.conf", self.image))?;
            // Separate mutable user/session config outside `image/` (on the phone: `/data/config/xnuhost.conf`,
            // host `/data/local/tmp/oneios/config/xnuhost.conf`), overriding image-bundled defaults.
            if let Some(user_conf) = separate_config_path(&self.image, &self.data) {
                image.file_lenient(&user_conf)?;
            }
            self.conf_warnings.append(&mut image.conf_warnings);
        }
        // The host bridges change the phone's state (a tap, routing rules, the motor): on in a session. bridges=,
        // wifi=, bluetooth= and haptics= of the image set apply when the command line has none (until 2026-11-21 they
        // were read and then ignored, though docs/booter.md and main.c's Bluetooth line said otherwise).
        if !self.given("bridges") {
            self.bridges = if image.given("bridges") { image.bridges } else { self.mode == Mode::Takeover };
        }
        take!(self, image, "wifi", wifi);
        take!(self, image, "bluetooth", bluetooth);
        take!(self, image, "haptics", haptics);
        // pen=, pen-rotate=, pen-mirror= of the image set (its overlay/userland/xnuhost.conf on the phone). Until
        // 2026-11-22 they were read and then dropped: the phone's pen=auto never turned the pen on (no `pen:` line in
        // any session).
        take!(self, image, "pen", pen);
        take!(self, image, "pen-rotate", pen_rotate);
        take!(self, image, "pen-mirror", pen_mirror);
        // sensors=, sensors-hz=, sensors-light= of the image set: how a phone session turns the sensor hub off (sensors=off) or to ssc.
        take!(self, image, "sensors", sensors);
        take!(self, image, "sensors-hz", sensors_hz);
        take!(self, image, "s24-motion-coalesce", s24_motion_coalesce);
        take!(self, image, "sensors-light", sensors_light);
        take!(self, image, "product-id", product_id);
        take!(self, image, "memory-class", memory_class);
        take!(self, image, "brightness-hold-off", brightness_hold_off);
        take!(self, image, "clocks-top", clocks_top_oneui);
        take!(self, image, "haptic-min-intensity", haptic_min_intensity);
        take!(self, image, "vm-backend", vm_backend);
        take!(self, image, "gunyah-mem-mib", gunyah_mem_mib);
        take!(self, image, "gunyah-vcpus", gunyah_vcpus);
        take!(self, image, "gunyah-crosvm", gunyah_crosvm);
        take!(self, image, "gunyah-force", gunyah_force);
        // encoder= of the image set: the way a phone session turns the video encoder on (the OneOS app passes no --set
        // encoder=). Until 2026-11-22 it was read and then dropped, so encoder=auto in xnuhost.conf did nothing.
        take!(self, image, "encoder", encoder);
        take!(self, image, "camera-vm", camera_vm);
        take!(self, image, "camera-model", camera_model);
        // The device-identity profile (identity-*): the session config (`oneios-tool phone identity`) sets it.
        take!(self, image, "identity-serial", identity_serial);
        take!(self, image, "identity-mlb", identity_mlb);
        take!(self, image, "identity-imei", identity_imei);
        take!(self, image, "identity-model", identity_model);
        take!(self, image, "identity-ecid", identity_ecid);
        take!(self, image, "identity-udid-version", identity_udid_version);
        take!(self, image, "identity-production-fuses", identity_production_fuses);
        take!(self, image, "takeover-stops", takeover_stops);
        take!(self, image, "s25-case-cpu-cap", s25_case_cpu_cap);
        take!(self, image, "takeover-reclaim", takeover_reclaim);
        take!(self, image, "takeover-swappiness", takeover_swappiness);
        // display= of the image set (image/xnuhost.conf or overlay/userland/xnuhost.conf): until 2026-11-27 it was
        // parsed into `image` and dropped, so display=drm in takeover left xnuhost on shm while the switch stopped
        // surfaceflinger and skipped oneios-display (black panel). The command line still wins.
        if !self.given("display") && image.given("display") {
            if let Some(display) = &image.unsupported_display {
                return Err(ConfigError::new(format!("display {display} is not supported")));
            }
            self.display = image.display;
        }
        take!(self, image, "touch-exclusive", touch_exclusive);
        take!(self, image, "touch-wake-gesture", touch_wake_gesture);
        // session-mode= of the image set / session config when the command line has none.
        take!(self, image, "session-mode", session_mode);
        if self.selftest {
            if self.touch_exclusive
                && self.session_mode != SessionMode::Takeover
                && (self.mode != Mode::Bench || self.display != DisplayBackend::Shm || !self.input || self.bridges)
            {
                return Err(ConfigError::new(
                    "touch-exclusive=1 requires session-mode=takeover, or mode=bench, display=shm, input=1, bridges=0",
                ));
            }
            return Ok(());
        }
        // The host phone's defaults (onebridges::hw), under both: the command line > the image set > the table > built in.
        let (device, auto_backend) = self.host_device_layer(&image)?;
        // session-mode= of the host device table (under CLI and image/user xnuhost.conf): a device default of
        // takeover applies only in a OneOS session with input enabled (mode=takeover, input=1) so bench and
        // --no-input runs stay hosted unless session-mode=takeover was explicitly requested.
        if !self.given("session-mode")
            && !image.given("session-mode")
            && device.given("session-mode")
            && (device.session_mode != SessionMode::Takeover || (self.mode == Mode::Takeover && self.input))
        {
            self.session_mode = device.session_mode;
        }
        let takeover_mode = self.session_mode == SessionMode::Takeover;
        // The touchscreen grab, outside Android takeover, is a bounded non-takeover diagnostic only: never let
        // an input-grabbing guest take control of Android outside a SHM bench.
        if self.touch_exclusive
            && !takeover_mode
            && (self.mode != Mode::Bench || self.display != DisplayBackend::Shm || !self.input || self.bridges)
        {
            return Err(ConfigError::new(
                "touch-exclusive=1 requires session-mode=takeover, or mode=bench, display=shm, input=1, bridges=0",
            ));
        }
        // session-mode=takeover (docs/booter.md 2.9d): only in the OneOS session, only where the host table allows it (the
        // switch asked --host-info before it stopped One UI; this is the same rule, for a command line that did not), and
        // with input: it turns the native touchscreen's grab on unless touch-exclusive= was given.
        if takeover_mode {
            if self.mode != Mode::Takeover {
                return Err(ConfigError::new("session-mode=takeover needs mode=takeover (the OneOS session)"));
            }
            match self.host {
                Some(h) if h.0.takeover => {}
                _ => {
                    return Err(ConfigError::new(format!(
                        "session-mode=takeover is not supported on this phone ({}): the host table \
                         (runtime/bridges/hw/host_device.rs) does not allow it; session-mode=hosted is the session as before",
                        self.host.map_or("no row of the host table", |h| h.0.name)
                    )))
                }
            }
            if !self.input {
                return Err(ConfigError::new("session-mode=takeover needs input=1 (its touchscreen grab)"));
            }
            if !self.given("touch-exclusive") && !image.given("touch-exclusive") {
                self.touch_exclusive = true;
            }
        }
        if !self.given("gpu") {
            self.gpu = if image.given("gpu") { image.gpu } else { device.gpu };
        }
        if self.gpu_node.is_empty() {
            self.gpu_node = image.gpu_node.clone();
        }
        if self.boot_args.is_empty() {
            self.boot_args = image.boot_args.clone();
        }
        if self.input_script.is_empty() {
            self.input_script = image.input_script.clone();
        }
        if self.width == 0 {
            self.width = image.width;
        }
        take!(self, image, "setway-skip", setway_skip);
        take!(self, image, "blk-late-flush", blk_late_flush);
        take!(self, image, "perf-log", perf_log);
        take!(self, image, "spin-host", spin_host);
        take!(self, image, "gpu-level", gpu_level);
        take!(self, image, "gpu-priority", gpu_priority);
        take!(self, image, "spin-task", spin_task);
        take!(self, image, "map-defer", map_defer);
        take!(self, image, "wifi-ring-wait", wifi_ring_wait);
        take!(self, image, "wifi-send-wait", wifi_send_wait);
        take!(self, image, "wifi-buffers", wifi_buffers);
        take!(self, image, "wifi-joined-scan", wifi_joined_scan);
        take!(self, image, "encoder-10bit", encoder_10bit);
        take!(self, image, "encoder-warmup", encoder_warmup);
        take!(self, image, "keystore-tee-alias", keystore_tee_alias);
        take!(self, image, "display-post", display_post_serial);
        take!(self, image, "display-present", display_present_ahb);
        take!(self, image, "display-ack", display_ack_send);
        take!(self, image, "display-drm-gpu-blit", display_drm_gpu_blit);
        if !self.given("display-ack") && !image.given("display-ack") && device.given("display-ack") {
            self.display_ack_send = device.display_ack_send;
        }
        take!(self, image, "decoder", decoder);
        take!(self, image, "decoder-codecs", decoder_codecs);
        take!(self, image, "astc", astc);
        take!(self, image, "gpu-blob-entries", gpu_blob_entries);
        take!(self, image, "gpu-down", gpu_down);
        take!(self, image, "gpu-kgsl-ui-rb", gpu_kgsl_ui_rb);
        if takeover_mode && self.display == DisplayBackend::Drm {
            if !self.given("gpu-kgsl-ui-rb") && !image.given("gpu-kgsl-ui-rb") && device.given("gpu-kgsl-ui-rb") {
                self.gpu_kgsl_ui_rb = device.gpu_kgsl_ui_rb;
            }
            if !self.given("display-drm-gpu-blit")
                && !image.given("display-drm-gpu-blit")
                && device.given("display-drm-gpu-blit")
            {
                self.display_drm_gpu_blit = device.display_drm_gpu_blit;
            }
        }
        take!(self, image, "gpu-off-level", gpu_off_level);
        take!(self, image, "gpu-anim-hold-ms", gpu_anim_hold_ms);
        take!(self, image, "s26-gpu-refresh-budget", s26_gpu_refresh_budget);
        take!(self, image, "s26-gpu-blob-prep", s26_gpu_blob_prep);
        take!(self, image, "gpu-frame-offload", gpu_frame_offload);
        take!(self, image, "task-trim-pacing", task_trim_pacing);
        // These experiments are S25 Ultra only. A SoC/platform match (or a forced row with a different model)
        // cannot opt in another phone. Explicit zero wins, including from an existing configuration.
        self.gpu_frame_offload = device.gpu_frame_offload
            && ((!self.given("gpu-frame-offload") && !image.given("gpu-frame-offload")) || self.gpu_frame_offload);
        self.task_trim_pacing = device.task_trim_pacing
            && ((!self.given("task-trim-pacing") && !image.given("task-trim-pacing")) || self.task_trim_pacing);
        if !self.given("s26-gpu-refresh-budget") && !image.given("s26-gpu-refresh-budget") {
            self.s26_gpu_refresh_budget = device.s26_gpu_refresh_budget;
        }
        if !self.given("s26-gpu-blob-prep") && !image.given("s26-gpu-blob-prep") {
            self.s26_gpu_blob_prep = device.s26_gpu_blob_prep;
        }
        if !self.given("gpu-anim-hold-ms") && !image.given("gpu-anim-hold-ms") && device.given("gpu-anim-hold-ms") {
            self.gpu_anim_hold_ms = device.gpu_anim_hold_ms;
        }
        take!(self, image, "cpu-ui-hold-ms", cpu_ui_hold_ms);
        if !self.given("cpu-ui-hold-ms") && !image.given("cpu-ui-hold-ms") && device.given("cpu-ui-hold-ms") {
            self.cpu_ui_hold_ms = device.cpu_ui_hold_ms;
        }
        take!(self, image, "frame-gap-probe", frame_gap_probe);
        take!(self, image, "stop-loop", stop_loop);
        take!(self, image, "uclamp-rule", uclamp_rule);
        take!(self, image, "task-trim", task_trim);
        take!(self, image, "task-trim-idle", task_trim_idle);
        if !self.given("task-trim-idle") && !image.given("task-trim-idle") && device.given("task-trim-idle") {
            self.task_trim_idle = device.task_trim_idle;
        }
        if !self.given("memory-class") && !image.given("memory-class") && device.given("memory-class") {
            self.memory_class = device.memory_class;
        }
        if !self.given("brightness-hold-off")
            && !image.given("brightness-hold-off")
            && device.given("brightness-hold-off")
        {
            self.brightness_hold_off = device.brightness_hold_off;
        }
        if !self.given("clocks-top") && !image.given("clocks-top") && device.given("clocks-top") {
            self.clocks_top_oneui = device.clocks_top_oneui;
        }
        take!(self, image, "timer-coalesce", timer_coalesce);
        take!(self, image, "non-pac-emu", non_pac_emu);
        take!(self, image, "a64-table", a64_table);
        take!(self, image, "thermal-cap", thermal_cap);
        if !self.given("thermal-cap") && !image.given("thermal-cap") && device.given("thermal-cap") {
            self.thermal_cap = device.thermal_cap;
        }
        take!(self, image, "thermal-cap-dwell-ms", thermal_cap_dwell_ms);
        if !self.given("thermal-cap-dwell-ms")
            && !image.given("thermal-cap-dwell-ms")
            && device.given("thermal-cap-dwell-ms")
        {
            self.thermal_cap_dwell_ms = device.thermal_cap_dwell_ms;
        }
        take!(self, image, "thermal-cap-uclamp-max", thermal_cap_uclamp_max);
        if !self.given("thermal-cap-uclamp-max")
            && !image.given("thermal-cap-uclamp-max")
            && device.given("thermal-cap-uclamp-max")
        {
            self.thermal_cap_uclamp_max = device.thermal_cap_uclamp_max;
        }
        take!(self, image, "cpu-pin", cpu_pin);
        if !self.given("cpu-pin") && !image.given("cpu-pin") && device.given("cpu-pin") {
            self.cpu_pin = device.cpu_pin;
        }
        take!(self, image, "cpu-fast-first", cpu_fast_first);
        take!(self, image, "cpu-pin-core-ctl", cpu_pin_core_ctl);
        take!(self, image, "wifi-cell-if-no-wifi", wifi_cell_if_no_wifi);
        if !self.given("wifi-cell-if-no-wifi")
            && !image.given("wifi-cell-if-no-wifi")
            && device.given("wifi-cell-if-no-wifi")
        {
            self.wifi_cell_if_no_wifi = device.wifi_cell_if_no_wifi;
        }
        take!(self, image, "cell-iradio", cell_iradio);
        take!(self, image, "native-cellular", native_cellular);
        if !self.given("cell-iradio") && !image.given("cell-iradio") && device.given("cell-iradio") {
            self.cell_iradio = device.cell_iradio;
        }
        self.hw.merge(&image.hw); // each hw-backend setting: the command line's, else the image set's,
        self.hw.merge(&device.hw); // else the host phone's
        if self.hw.has_auto() {
            self.hw.resolve_auto(auto_backend);
        }
        // haptics-native-impacts: the command line's, else the image set's, else unset (None: ONEIOS_HAPTIC_NATIVE_IMPACTS
        // decides, as before). On only with the vibrator HAL and no fallback to evdev: the presets are the HAL's.
        take!(self, image, "haptics-native-impacts", haptics_native_impacts);
        if self.haptics_native_impacts == Some(true)
            && (!self.bridges
                || self.haptics != Haptics::Auto
                || self.hw.choose(Bridge::Haptics, Backend::Unset).0 != Backend::Treble
                || self.hw.fallback_allowed())
        {
            return Err(ConfigError::new(
                "haptics-native-impacts=1 needs bridges=1, haptics=auto, hw-backend-haptics=treble and hw-backend-fallback=0",
            ));
        }
        take!(self, image, "display-resolution", display_resolution);
        take!(self, image, "display-hz", display_hz);
        if self.height == 0 {
            self.height = image.height;
        }
        if self.hz == 0 {
            self.hz = image.hz;
        }
        if self.hz == 0 {
            self.hz = match self.display_hz {
                DisplayHz::Auto => device.hz, // the host phone's rate (S25 Ultra / A56: 60; S24 Ultra: 0 = panel 120)
                DisplayHz::Hz60 => 60,
                DisplayHz::Hz120 => 120,
            };
        }
        // panel-fallback: the command line's, else the image set's, else the host phone's
        self.panel_fallback = self.panel_fallback.or(image.panel_fallback).or(device.panel_fallback);
        take!(self, image, "display-direct", display_direct);
        take!(self, image, "display-format", display_format);
        // The KMS back end scans out 32-bit pixels: half floats only go to a display helper (shm) or nowhere.
        if self.display_format == DisplayFormat::Rgba16f && self.display == DisplayBackend::Drm {
            return Err(ConfigError::new("display-format=rgba16f needs --display shm"));
        }
        take!(self, image, "scale", scale);
        // The host phone's guest frame (width, height and its UI scale, taken as one): only where neither the command line
        // nor the image set gives a width or a height. Its scale then wins over the image set's, which is the scale of the
        // panel-sized frame roottweak made the image for, but not over the command line's. The galaxy-a56/a55 rows: 720x1560 @2x,
        // the fork's A56 frame since 2026-11-22 (Musicalista/OneiOS-A56 c83b9ca: the same 360x780 points as 1080x2340 @3x,
        // 2.25x fewer pixels for the CPU compositor; the display helper scales it to the panel).
        // return-graceful-ms: the command line's, else the image set's (finish_ram), else the host phone's (galaxy-a56/a55: 4000,
        // in which kernel 0106 sends logd SIGTERM so iOS's log reaches the Data store).
        if !self.given("return-graceful-ms") && !image.given("return-graceful-ms") && device.given("return-graceful-ms")
        {
            self.return_graceful_ms = device.return_graceful_ms;
        }
        // astc: the command line's, else the image set's (the take below), else the host phone's (galaxy-a56/a55: 0, its GPU
        // is not the Adreno this was measured on).
        if !self.given("astc") && !image.given("astc") && device.given("astc") {
            self.astc = device.astc;
        }
        // pen= and encoder=: the command line's, else the image set's (the takes above), else the host phone's (the S24
        // Ultra: auto, 2026-11-28). Until then both came only from the image set's xnuhost.conf, and an image rebuilt
        // without those lines (iOS 27.2.1 24B156, sessions of 2026-11-27) had no S Pen (no `pen:` line) and no hardware
        // video decoder (`ONEIOS CODEC: 0 virtio-media device(s)`): Safari's video was decoded in software on the CPU.
        if !self.given("pen") && !image.given("pen") && device.given("pen") {
            self.pen = device.pen;
        }
        if !self.given("encoder") && !image.given("encoder") && device.given("encoder") {
            self.encoder = device.encoder;
        }
        self.apply_device_wifi_gpu_level(&image, &device);
        // sensors-hz: the command line's, else the image set's (the take above), else the host phone's (the Xiaomi Mi A3:
        // 25, 2026-12-01). Each motion frame becomes an accelerometer, a gyroscope and a compass HID report that
        // backboardd's event system takes whether or not a client asked (`SPU channel opens 0` on the Mi A3): at 50 Hz,
        // 150 reports a second and one kevent_id wake-up each (`oneios-top: backboardd ... 375 4775` per 30 s), 60% of a
        // Cortex-A73 with the display on. Rotation needs the orientation only, which the guest computes per frame.
        if !self.given("sensors-hz") && !image.given("sensors-hz") && device.given("sensors-hz") {
            self.sensors_hz = device.sensors_hz;
        }
        match self.display_resolution {
            DisplayResolution::Auto => {
                if self.width == 0 && self.height == 0 && device.width != 0 && device.height != 0 {
                    self.width = device.width;
                    self.height = device.height;
                    if device.given("scale") && !self.given("scale") {
                        self.scale = device.scale;
                    }
                }
            }
            DisplayResolution::Balanced => {
                if self.width == 0 && self.height == 0 {
                    self.width = 1179;
                    self.height = 2556;
                    if !self.given("scale") && !image.given("scale") {
                        self.scale = 3;
                    }
                }
            }
            DisplayResolution::Native => {
                // Keep width/height at 0 (host panel's native mode) unless explicitly set; ignore device-row downscale.
            }
        }
        take!(self, image, "scale-fixup", scale_fixup);
        take!(self, image, "corner-radius", corner_radius);
        if !self.given("corner-radius") && !image.given("corner-radius") && device.given("corner-radius") {
            self.corner_radius = device.corner_radius;
        }
        take!(self, image, "artwork-subtype", artwork_subtype);
        if !self.given("artwork-subtype") && !image.given("artwork-subtype") {
            match self.display_resolution {
                DisplayResolution::Auto => {
                    if device.given("artwork-subtype") {
                        self.artwork_subtype = device.artwork_subtype;
                    }
                }
                DisplayResolution::Balanced => {
                    if self.width == 1179 && self.height == 2556 {
                        self.artwork_subtype = 2556;
                    }
                }
                DisplayResolution::Native => {}
            }
        }
        take!(self, image, "ios16-fixup", ios16_fixup);
        take!(self, image, "ios16-serial", ios16_serial);
        if !self.given("ios16-serial") && !image.given("ios16-serial") && device.given("ios16-serial") {
            self.ios16_serial.clone_from(&device.ios16_serial);
        }
        if self.text_fixups.is_empty() {
            self.text_fixups = image.text_fixups.clone();
        }
        // Neither the command line nor the image set gave any: what the hosted kernel needs to start on this machine
        // (the session's command line has no boot arguments). From Droid-VM's ipados27/board.toml kernel_args, the
        // ones about the machine: SMP and ArmCpu's IPIs, no contiguous-hint mappings (the collection's layout:
        // arm_vm_init.c:1107 asserts without it), no interrupt-masked or preemption watchdogs (a vCPU is a host
        // thread), the source storage, the GPU's 3D context, the console in the log.
        if self.boot_args.is_empty() {
            self.boot_args = DEFAULT_BOOT_ARGS.to_owned();
        }
        // The command line's or image/user xnuhost.conf's boot-args-add comes before the host table's so an explicit
        // user override wins per key; a word boot_args names already is not added again.
        if self.boot_args_add.is_empty() {
            self.boot_args_add = image.boot_args_add.clone();
        }
        let add = self.boot_args_add.clone();
        if add_boot_args(&mut self.boot_args, BOOT_ARGS_SIZE, &add).is_err() {
            return Err(ConfigError::new(format!(
                "boot-args-add does not fit beside the guest boot args ({} bytes at most)",
                BOOT_ARGS_SIZE - 1
            )));
        }
        if !device.boot_args_add.is_empty()
            && add_boot_args(&mut self.boot_args, BOOT_ARGS_SIZE, &device.boot_args_add).is_err()
        {
            return Err(ConfigError::new(format!(
                "device boot-args-add does not fit beside the guest boot args ({} bytes at most)",
                BOOT_ARGS_SIZE - 1
            )));
        }
        self.keystore_boot_arg()?;
        // Xiaomi Mi A3 (Adreno 610 / a6xx_gen1_low) lacks hardware multiview (`has_hw_multiview = false`), so Turnip
        // caps Vulkan apiVersion to 1.0 unless TU_DEBUG includes `noconform`, which NativeAdrenoMetalPlugin reads from
        // `sheng-tu-debug=`. On kgsl-svm hosts, also bound `backboardd`'s pooled block size, reserve window, and BO
        // cache (`oneios-bb-*`, read by `RtSwitches.inc`) to shrink per-submit host sync footprints without affecting
        // Galaxy S24 Ultra (`drm2kgsl`). Added after user/image boot-args and boot-args-add so any explicit override
        // wins individually.
        if self.host.is_some_and(|h| h.0.name == "xiaomi-mi-a3")
            && self.gpu != Gpu::TwoD
            && add_boot_args(
                &mut self.boot_args,
                BOOT_ARGS_SIZE,
                "sheng-tu-debug=nocb,noconform oneios-bb-block-mib=4 oneios-bb-reserve-ms=5000 oneios-bb-bo-cache-mb=16",
            )
            .is_err()
        {
            return Err(ConfigError::new(format!(
                "device boot-args-add does not fit beside the guest boot args ({} bytes at most)",
                BOOT_ARGS_SIZE - 1
            )));
        }
        // Xiaomi Mi A3, any gpu=: default-class (non-UI) and user-initiated threads start on the P cluster (the four
        // Kryo 260 Gold, A73) instead of the four Silver (A53, capacity 572 of 1024), hosted 0115. In the session of
        // 2026-11-30 lsd's first-boot LaunchServices seeding (a default-class thread) ran on the A53s for 2.3 h without
        // finishing while the A73s were 34-77% idle (`perf: qos:`). Added after the boot-args-add so an explicit one wins.
        if self.host.is_some_and(|h| h.0.name == "xiaomi-mi-a3")
            && add_boot_args(&mut self.boot_args, BOOT_ARGS_SIZE, MI_A3_CPUFREQ_CLASSES).is_err()
        {
            return Err(ConfigError::new(format!(
                "device boot-args-add does not fit beside the guest boot args ({} bytes at most)",
                BOOT_ARGS_SIZE - 1
            )));
        }
        if self.haptics_native_impacts == Some(true)
            && native_impacts_boot_arg(&mut self.boot_args, BOOT_ARGS_SIZE).is_err()
        {
            return Err(ConfigError::new(
                "haptics-native-impacts=1: the boot arguments say oneios_native_impacts= otherwise, or are too long",
            ));
        }
        if self.disks.is_empty() {
            self.disks = image.disks.clone();
        }
        if self.kernel.is_empty() {
            match exists(&self.image, "kernel.kc").or_else(|| exists(&self.image, "kernel.macho")) {
                Some(path) => self.kernel = path,
                None => return Err(ConfigError::new(format!("no kernel.kc in {} (and no --kernel)", self.image))),
            }
        }
        if self.identity.is_empty() {
            self.identity = exists(&self.image, "identity.adt").unwrap_or_default();
        }
        if self.disks.is_empty() {
            self.image_disks()?;
        }
        self.finish_ram(&image, &device, can_lock)
    }

    /// The image set's volumes (oneios-tool build image): read-only APFS containers, in this order; the Data store; the
    /// Data seed.
    fn image_disks(&mut self) -> Result<(), ConfigError> {
        for name in ["os.img", "systemos.img", "app.img"] {
            if let Some(path) = exists(&self.image, name) {
                self.disks.push(DiskConfig { path, ..DiskConfig::default() });
            }
        }
        let seed = exists(&self.image, "data.seed");
        if !self.data.is_empty() {
            let path = format!("{}/data.img", self.data);
            if path.len() >= 512 {
                return Err(ConfigError::silent());
            }
            self.disks.push(DiskConfig {
                path,
                writable: true,
                data_store: true,
                seed: seed.clone().unwrap_or_default(),
            });
        }
        // The Data seed is a tar (docs/image-format.md): Linux cannot write APFS, so the guest makes the Data volume
        // itself on the first start and unpacks the seed, which it reads as the last read-only disk. (An APFS seed
        // image is copied into the store instead: blk.rs.)
        if let Some(path) = seed {
            self.disks.push(DiskConfig { path, ..DiskConfig::default() });
        }
        Ok(())
    }

    /// The guest's RAM: the command line's ram=, else the image set's, else auto; the lock, the valve, what fits.
    fn finish_ram(&mut self, image: &Config, device: &Config, can_lock: &dyn Fn() -> bool) -> Result<(), ConfigError> {
        take!(self, image, "ram", ram_bytes);
        take!(self, image, "ram-view", ram_view); // docs/booter.md 2.2 "The memory view"
        take!(self, image, "ram-percent", ram_percent);
        take!(self, image, "ram-host-floor", ram_host_floor);
        take!(self, image, "host-mem-log", host_mem_log);
        take!(self, image, "usb-log", usb_log);
        // Default 0 (today's immediate kill): the graceful path's guest half (iOS actually powering off) is not yet
        // built or tested end to end, so it is off until the Mac/phone proves it. return-graceful-ms=N (or the image's
        // xnuhost.conf) turns it on. The host state machine itself is tested (docs/booter.md "The return").
        take!(self, image, "return-graceful-ms", return_graceful_ms);
        // session/ready at the first lit frame of the guest's own, or this many seconds after its first (black) one.
        take!(self, image, "ready-content-wait", ready_content_wait);
        if self.ram_meminfo.is_empty() {
            self.ram_meminfo =
                if image.ram_meminfo.is_empty() { "/proc/meminfo".to_owned() } else { image.ram_meminfo.clone() };
        }
        // The RAM held fixed and locked for the session (ramfix.rs): the default since fix-ram-locked (2026-11-15; the
        // owner's rule: iOS's RAM is never swapped). The phone's session of main 3233fed showed why: with ram-giveback=1
        // at a fitted 6656 MiB Linux still swapped iOS's RAM (shmem) with 1.9 GB of other page cache there, 138 -> 604
        // MiB at up to 37.9 MB/s of swap-outs, and only a lock stops that. ram-giveback=1 is 0058's way again.
        take!(self, image, "ram-giveback", ram_giveback);
        // Option C (2026-11-23, off unless asked): faulted in as used, each page locked as it comes in, free pages given
        // back: ram-giveback=1's way with a lock on fault (session/memory.rs ram_fix_start). Never prefaulted.
        take!(self, image, "ram-ondemand", ram_ondemand);
        // ram-heap: 4 MiB dma-bufs from the system dma-heap, their pages allocated at once (the Galaxy A55's amdgpu
        // cannot import a udmabuf; mem.rs says why several, not one). Nothing to prefault, lock or give back; mlock
        // cannot pin a PFNMAP mapping.
        take!(self, image, "ram-heap", ram_heap);
        if !self.given("ram-heap") && !image.given("ram-heap") && device.given("ram-heap") {
            self.ram_heap = device.ram_heap;
        }
        if self.ram_ondemand {
            self.ram_giveback = true;
        }
        if !self.given("ram-prefault") {
            self.ram_prefault = if image.given("ram-prefault") { image.ram_prefault } else { !self.ram_giveback };
        }
        if !self.given("ram-lock") {
            self.ram_lock = if image.given("ram-lock") { image.ram_lock } else { !self.ram_giveback };
        }
        if self.ram_giveback {
            // a RAM that gives pages back is neither prefaulted nor locked
            self.ram_prefault = false;
            self.ram_lock = false;
        }
        if !self.ram_prefault {
            self.ram_lock = false;
        }
        // ram-heap overrides the four above: the heap allocates its pages at once, so there is nothing to prefault,
        // lock, lock on fault or give back (mlock cannot pin a PFNMAP mapping).
        if self.ram_heap {
            self.ram_ondemand = false;
            self.ram_giveback = false;
            self.ram_prefault = false;
            self.ram_lock = false;
            self.ram_huge = false;
        }
        take!(self, image, "ram-unlock-below", ram_unlock_below);
        // A locked RAM always has its valve: under it the host may swap the guest again rather than reclaim every other
        // process's pages (the fork's watcher's, surfaceflinger's) on the way to its OOM killer. The way back must fit.
        if (self.ram_lock || self.ram_ondemand) && self.ram_unlock_below < RAM_UNLOCK_MIN {
            eprintln!(
                "xnuhost: ram-unlock-below={} MiB is under {} MiB with the RAM locked: {} MiB is used (the valve stays on)",
                self.ram_unlock_below >> 20,
                RAM_UNLOCK_MIN >> 20,
                RAM_UNLOCK_MIN >> 20
            );
            self.ram_unlock_below = RAM_UNLOCK_MIN;
        }
        // The headroom: smaller with a lock that can work (no zram pool or working set for the guest's pages), which is
        // asked here, before the size is known (ramfix::can_lock: CAP_IPC_LOCK, or no RLIMIT_MEMLOCK).
        take!(self, image, "ram-fit-terms", ram_fit_terms_old);
        // ram-ondemand locks each page as it comes in: the same headroom as a whole lock.
        self.ram_lock_expected = (self.ram_lock || self.ram_ondemand) && can_lock();
        if !self.given("ram-session-reserve") {
            self.ram_session_reserve = if image.given("ram-session-reserve") {
                image.ram_session_reserve
            } else if device.given("ram-session-reserve") && !self.ram_fit_terms_old {
                device.ram_session_reserve
            } else {
                match (self.ram_lock_expected, self.ram_fit_terms_old) {
                    (true, false) => RAM_SESSION_RESERVE_LOCKED,
                    (false, false) => RAM_SESSION_RESERVE,
                    (true, true) => RAM_SESSION_RESERVE_LOCKED_OLD,
                    (false, true) => RAM_SESSION_RESERVE_OLD,
                }
            };
        }
        // With the lock, what fits leaves at least the valve's level and a margin: else the valve would open as soon
        // as the session is up.
        if (self.ram_lock || self.ram_ondemand) && self.ram_session_reserve < self.ram_unlock_below + RAM_VALVE_MARGIN {
            self.ram_session_reserve = self.ram_unlock_below + RAM_VALVE_MARGIN;
        }
        take!(self, image, "ram-fit", ram_fit_on);
        take!(self, image, "ram-huge", ram_huge);
        if self.ram_heap {
            self.ram_huge = false;
        }
        take!(self, image, "ram-gpu-reserve", ram_gpu_reserve);
        if !self.given("ram-gpu-reserve") && !image.given("ram-gpu-reserve") && device.given("ram-gpu-reserve") {
            self.ram_gpu_reserve = device.ram_gpu_reserve;
        }
        take!(self, image, "ram-pagetable-percent", ram_pagetable_percent);
        take!(self, image, "ram-hold-percent", ram_hold_percent);
        take!(self, image, "ram-tasks", ram_tasks);
        if !self.given("ram-tasks") && !image.given("ram-tasks") && device.given("ram-tasks") {
            self.ram_tasks = device.ram_tasks;
        }
        take!(self, image, "ram-task-cost", ram_task_cost);
        if !self.given("ram-task-cost") && !image.given("ram-task-cost") && device.given("ram-task-cost") {
            self.ram_task_cost = device.ram_task_cost;
        }
        take!(self, image, "ram-tasks-awake", ram_tasks_awake);
        if !self.given("ram-tasks-awake") && !image.given("ram-tasks-awake") && device.given("ram-tasks-awake") {
            self.ram_tasks_awake = device.ram_tasks_awake;
        }
        take!(self, image, "ram-task-idle-cost", ram_task_idle_cost);
        // ram-fit-terms=old: the terms before 2026-11-23 for each one neither the command line nor the image gives.
        if self.ram_fit_terms_old {
            let unset: Vec<bool> = ["ram-pagetable-percent", "ram-hold-percent", "ram-tasks"]
                .iter()
                .map(|k| !self.given(k) && !image.given(k))
                .collect();
            if unset[0] {
                self.ram_pagetable_percent = RAM_PAGETABLE_PERCENT_OLD;
            }
            if unset[1] {
                self.ram_hold_percent = 0;
            }
            if unset[2] {
                self.ram_tasks = 0;
            }
        }
        // What the host can hold for the guest without swapping it (2026-11-14, fix-ram-fit): MemAvailable now, after
        // the fork stopped One UI's zygote and before the guest takes anything (oneos/interface.md 4), less what the
        // session needs outside the guest at its peak (2026-11-23): what holding the RAM costs (a share of it), the iOS
        // tasks' page tables and kernel memory (per task), KGSL's own memory, and the headroom the host keeps. With the RAM locked the host can neither swap nor reclaim it, so this is the bound; the page
        // cache MemAvailable counts is taken (the host reclaims cache, never the locked RAM).
        let known = meminfo(&self.ram_meminfo);
        let (total, available) = known.unwrap_or((0, 0));
        self.ram_fit = if known.is_some() { ram_fit(available, &self.fit_terms()) } else { 0 };
        self.ram_fit_available = available;
        self.ram_lock_fit = if self.ram_lock_expected { self.ram_fit & !(STEP_256M - 1) } else { 0 };
        if self.ram_bytes == 0 {
            if known.is_none() {
                // Not Linux, or no /proc: the size of the time before ram=auto.
                eprintln!("xnuhost: ram=auto: no MemTotal in {}: the guest gets 4 GiB", self.ram_meminfo);
                self.ram_bytes = 4 << 30;
            } else {
                let fit = if self.ram_fit_on { Some(self.ram_fit) } else { None };
                let (ram, bound) = ram_fit_auto(total, self.ram_percent, self.ram_host_floor, fit);
                if ram == 0 {
                    return Err(ConfigError::new(format!(
                        "ram=auto: this host has {} MiB, {} MiB of it available; {}% of it, all but {} MiB, or what fits \
                         beside the session's needs ({} MiB), is less than the guest's 1 GiB: give --ram SIZE",
                        total >> 20,
                        available >> 20,
                        self.ram_percent,
                        self.ram_host_floor >> 20,
                        self.ram_fit >> 20
                    )));
                }
                self.ram_bytes = ram;
                self.ram_auto_bound = bound;
                self.ram_auto_total = total;
                self.ram_auto_available = available;
            }
        }
        if self.ram_bytes & 0x1fffff != 0 || self.ram_bytes < STEP_256M || self.ram_bytes > RAM_MAX {
            return Err(ConfigError::new(format!(
                "--ram must be a multiple of 2 MiB, at least 256 MiB, at most {} GiB",
                RAM_MAX >> 30
            )));
        }
        Ok(())
    }

    /// Re-reads `ram_meminfo` after the display helper connects (while Android finishes stopping) and grows `ram_bytes`
    /// when `ram=auto` was used and host `MemAvailable` rose enough to fit more guest RAM (256 MiB steps).
    ///
    /// Never shrinks, never overrides an explicit `ram=SIZE`, and is a no-op when `MemAvailable` did not rise.
    /// Returns `Some((old_available, new_available, old_ram, new_ram))` when the guest's RAM grew.
    pub fn refresh_ram_auto(&mut self) -> Option<(u64, u64, u64, u64)> {
        if self.ram_auto_total == 0 {
            return None;
        }
        let (total, available) = meminfo(&self.ram_meminfo)?;
        let new_fit = ram_fit(available, &self.fit_terms());
        let fit = if self.ram_fit_on { Some(new_fit) } else { None };
        let (new_ram, new_bound) = ram_fit_auto(total, self.ram_percent, self.ram_host_floor, fit);
        if new_ram <= self.ram_bytes || new_ram & 0x1fffff != 0 || !(STEP_256M..=RAM_MAX).contains(&new_ram) {
            return None;
        }
        let old_available = self.ram_auto_available;
        let old_ram = self.ram_bytes;
        self.ram_bytes = new_ram;
        self.ram_auto_total = total;
        self.ram_auto_available = available;
        self.ram_auto_bound = new_bound;
        self.ram_fit = new_fit;
        self.ram_fit_available = available;
        self.ram_lock_fit = if self.ram_lock_expected { new_fit & !(STEP_256M - 1) } else { 0 };
        Some((old_available, available, old_ram, new_ram))
    }

    /// The host phone's layer (onebridges::hw; docs/hardware.md, "The host device"): the returned config holds the table
    /// entry's xnuhost settings over the defaults, and self.host and self.host_line say what was found and what of it
    /// is taken. Only the keys of [`device_key`] are merged as device defaults; a table entry with another key is
    /// refused here, so a new default cannot be added to the table without its merge (the tests check every entry).
    fn host_device_layer(&mut self, image: &Config) -> Result<(Config, Backend), ConfigError> {
        let mut device = Config::new();
        if self.host_device.is_empty() {
            self.host_device = if image.host_device.is_empty() { "auto".to_owned() } else { image.host_device.clone() };
        }
        if self.host_props.is_empty() {
            self.host_props = image.host_props.clone();
        }
        if self.host_root.is_empty() {
            self.host_root = image.host_root.clone();
        }
        self.host = None;
        self.confirmed_s24_ultra_b = false;
        self.native_touch_wake_host = false;
        self.s24_motion_coalesce_host = false;
        self.s25_plus_gpsd_loop_host = false;
        let (entry, facts, why) =
            bhw::host_choose(&self.host_device, &self.host_props, &self.host_root).map_err(|why| {
                ConfigError::new(format!("{why} (host-device: auto, none or one of {})", bhw::host_names()))
            })?;
        let auto_backend = bhw::treble::resolve_auto_backend(&facts, entry);
        let mut over = self.hw;
        over.merge(&image.hw);
        let Some(entry) = entry else {
            self.host_line = if self.host_device.eq_ignore_ascii_case("none") {
                "host: detection off (host-device=none): today's defaults".to_owned()
            } else {
                // Unknown Android phones lack verified native Samsung evdev FF support: default haptics to the
                // Treble IVibrator HAL (with evdev fallback) unless CLI/image already configured hw-backend(-haptics).
                let haptics_default =
                    facts.props && over.all == Backend::Unset && over.one[Bridge::Haptics as usize] == Backend::Unset;
                if haptics_default {
                    device.hw.one[Bridge::Haptics as usize] = Backend::Treble;
                    if over.fallback.is_none() {
                        device.hw.fallback = Some(true);
                    }
                }
                let defaults = if haptics_default {
                    "today's defaults, hw-backend-haptics=treble, hw-backend-fallback=1"
                } else {
                    "today's defaults"
                };
                format!(
                    "host: unknown phone (read: {}): {defaults} (host-device=NAME forces one of {})",
                    bhw::host_describe(&facts),
                    bhw::host_names()
                )
            };
            return Ok((device, auto_backend));
        };
        self.host = Some(Host(entry));
        if entry.name == "galaxy-s25-ultra"
            && facts.model.as_bytes().get(..7).is_some_and(|prefix| prefix.eq_ignore_ascii_case(b"SM-S938"))
        {
            device.gpu_frame_offload = true;
            device.task_trim_pacing = true;
        }
        self.confirmed_s24_ultra_b = entry.name == "galaxy-s24-ultra" && facts.model.eq_ignore_ascii_case("SM-S928B");
        self.native_touch_wake_host = native_touch_wake_host(entry, &facts);
        self.s24_motion_coalesce_host = entry.name == "galaxy-s24-ultra"
            && ["SM-S928B", "SM-S928U"].iter().any(|model| facts.model.eq_ignore_ascii_case(model));
        self.s25_plus_gpsd_loop_host = (entry.name == "galaxy-s25-plus"
            && facts.model.eq_ignore_ascii_case("SM-S936B"))
            || (entry.name == "galaxy-s24-ultra"
                && facts.model.get(..7).is_some_and(|m| m.eq_ignore_ascii_case("SM-S928")))
            || (entry.name == "galaxy-s25-ultra"
                && facts.model.get(..7).is_some_and(|m| m.eq_ignore_ascii_case("SM-S938")));
        let mut taken = Vec::new();
        // Only promote the new performance profile for the actual S24 Ultra
        // family, not all Snapdragon 8 Gen 3 devices sharing its SoC.
        let configured_mode = self.given("session-mode") || image.given("session-mode");
        let s24_takeover = s24_ultra_performance_host(entry, &facts)
            && self.mode == Mode::Takeover
            && self.input
            && (!configured_mode || self.session_mode == SessionMode::Takeover);
        let s24_drm = s24_takeover && self.display == DisplayBackend::Drm;
        let drm_defaults: &[&str] = if s24_drm { &["gpu-kgsl-ui-rb=1", "display-drm-gpu-blit=1"] } else { &[] };
        // Keep S24 Ultra's usage-based GPU/CPU hold defaults (`gpu-level=hold`, `gpu-anim-hold-ms=1200`,
        // `cpu-ui-hold-ms=250`) intact on Takeover so Adreno 750 ramps to 1000 MHz during active frames and
        // drops back to the governor at idle (instead of starting active frames at 80 MHz under `deadline`).
        for pair in entry.config.iter().chain(drm_defaults) {
            let bad = |what: &str| ConfigError::new(format!("host table: {}: {pair} is {what}", entry.name));
            let Some((key, value)) = pair.split_once('=').filter(|(k, _)| k.len() < 64) else {
                return Err(bad("not KEY=VALUE"));
            };
            if !device_key(key) || device.set(key, value).is_err() {
                return Err(bad("not a device default xnuhost takes"));
            }
            if self.given_above(image, &over, key, value) {
                taken.push(format!("{pair} not taken (the command line or the image set gives it)"));
            } else if key == "session-mode" && value == "takeover" && (self.mode != Mode::Takeover || !self.input) {
                taken.push(format!("{pair} not taken (needs mode=takeover and input=1)"));
            } else {
                taken.push((*pair).to_owned());
            }
        }
        let taken = taken.join(", ");
        let env = bhw::host_env_describe(entry);
        let defaults = match (taken.is_empty(), env.is_empty()) {
            (true, true) => "none (today's)".to_owned(),
            (false, false) => format!("{taken}, {env}"),
            _ => format!("{taken}{env}"),
        };
        self.host_line = format!(
            "host: {} ({}), {why}; read: {}; defaults: {defaults}",
            entry.name,
            entry.label,
            bhw::host_describe(&facts)
        );
        Ok((device, auto_backend))
    }

    /// --host-info (session::main): the host table's row for this phone, the one line (without its line break) for the
    /// OneOS switch's preflight (oneos/interface.md 4a): "host-info: device=galaxy-s24-ultra takeover=yes (matched by
    /// ro.product.model=SM-S928B)", or "host-info: device=none takeover=no (unknown phone; read: ...)". It reads what
    /// the finish's host layer reads (the properties, three sysfs and proc files; host-device=, host-props=, host-root=
    /// from the command line or a --config file) and needs no image. Err: a property file that cannot be read (a
    /// host-device= that names no row is refused when it is set).
    pub fn host_info_line(&self) -> Result<String, ConfigError> {
        let (entry, facts, why) =
            bhw::host_choose(&self.host_device, &self.host_props, &self.host_root).map_err(ConfigError::new)?;
        Ok(match entry {
            Some(e) => {
                // clocks-top (the switch reads it here): the command line or the conf files, else the row, else hardware.
                let oneui = if self.given("clocks-top") {
                    self.clocks_top_oneui
                } else {
                    e.config.contains(&"clocks-top=oneui")
                };
                // Older switch scripts ignore this token and keep their old
                // backend. Only the matching new wrapper can opt into DRM here:
                // it must arrange SurfaceFlinger/composer handoff before launch.
                let takeover_display = if s24_ultra_performance_host(e, &facts)
                    && !self.given("display")
                    && self.display_format != DisplayFormat::Rgba16f
                {
                    " takeover-display=drm"
                } else {
                    ""
                };
                format!(
                    "host-info: device={} takeover={}{}{takeover_display} ({why})",
                    e.name,
                    if e.takeover { "yes" } else { "no" },
                    if oneui { " clocks-top=oneui" } else { "" }
                )
            }
            None => format!("host-info: device=none takeover=no ({why}; read: {})", bhw::host_describe(&facts)),
        })
    }

    /// Host/session policy only; input::start must also find the native evdev KEY_WAKEUP capability.
    pub(crate) fn wants_native_touch_wake(&self) -> bool {
        self.native_touch_wake_host
            && self.touch_wake_gesture
            && self.session_mode == SessionMode::Takeover
            && self.touch_exclusive
    }

    /// Automatic candidate applies only to the SM-S928B where the orientation churn was captured.
    pub(crate) fn s24_motion_stability(&self) -> bool {
        self.confirmed_s24_ultra_b
    }

    pub(crate) fn s24_motion_coalesce(&self) -> bool {
        self.s24_motion_coalesce_host && self.s24_motion_coalesce
    }

    /// Suppress the GNSS daemon that repeatedly aborts without a guest GNSS SPI service on this S25+.
    pub fn apply_s25_plus_gpsd_workaround(&mut self, build: Option<&str>, size: usize) -> bool {
        self.s25_plus_gpsd_loop_host
            && build == Some("24B156")
            && !self.legacy_boot_args
            && disable_job_boot_arg(&mut self.boot_args, size, "com.apple.gpsd")
    }

    /// Whether the session reads the side keys: every session does; only the bench preview's grab (touch-exclusive=1
    /// with mode=bench) leaves them to the Android that runs under it (input::start's `read_keys`).
    pub fn reads_side_keys(&self) -> bool {
        !(self.touch_exclusive && self.mode == Mode::Bench)
    }

    /// What the "hw: touch: ..." line says of the grab ("off", the bench preview's, the takeover's).
    pub fn exclusive_touch_text(&self) -> &'static str {
        if !self.touch_exclusive {
            "off"
        } else if self.mode == Mode::Bench {
            "requested (bench+SHM sec_touchscreen grab)"
        } else {
            "requested (session-mode=takeover: sec_touchscreen grab, the side keys read and never grabbed)"
        }
    }

    /// The session's line in the opt-in mode only (None in session-mode=hosted: its log has no such line;
    /// docs/booter.md 2.9d).
    pub fn takeover_line(&self) -> Option<String> {
        (self.session_mode == SessionMode::Takeover).then(|| {
            // The switch's memory steps, named only when they are not the default (takeover-reclaim=1, keep).
            let mut memory = String::new();
            if !self.takeover_reclaim {
                memory.push_str("; takeover-reclaim=0 (the switch drops no cache)");
            }
            if let Some(n) = self.takeover_swappiness {
                memory.push_str(&format!("; takeover-swappiness={n} (vm.swappiness for the session, put back by the return)"));
            }
            format!(
                "session: Android takeover (session-mode=takeover; {} allows it): the native touchscreen is grabbed for iOS{}; the side keys are read, never grabbed; Android's services stopped by the switch: takeover-stops={}{}; the switch's CPU cap, its stops and the way back are the OneOS fork's",
                self.host.map_or("?", |h| h.0.name),
                if self.touch_exclusive { "" } else { " (not: touch-exclusive=0 was given)" },
                if self.takeover_stops.is_empty() { "default" } else { &self.takeover_stops },
                memory
            )
        })
    }

    /// Whether the command line or the image set (`over`, the two already merged for hw) gives the key of `key=value`.
    fn given_above(&self, image: &Config, over: &HwSettings, key: &str, value: &str) -> bool {
        match key {
            "gpu" => self.given("gpu") || image.given("gpu"),
            "panel-fallback" => self.panel_fallback.is_some() || image.panel_fallback.is_some(),
            "hz" => {
                self.hz != 0
                    || image.hz != 0
                    || self.display_hz != DisplayHz::Auto
                    || image.display_hz != DisplayHz::Auto
            }
            // the frame is taken as one (width, height, scale): not where a width/height or display-resolution override is given above
            "width" | "height" | "scale" => {
                let res_override = self.display_resolution != DisplayResolution::Auto
                    || image.display_resolution != DisplayResolution::Auto;
                res_override
                    || self.width != 0
                    || self.height != 0
                    || image.width != 0
                    || image.height != 0
                    || (key == "scale" && self.given("scale"))
            }
            "artwork-subtype" => {
                self.given(key)
                    || image.given(key)
                    || self.display_resolution != DisplayResolution::Auto
                    || image.display_resolution != DisplayResolution::Auto
            }
            "return-graceful-ms"
            | "astc"
            | "corner-radius"
            | "thermal-cap"
            | "thermal-cap-dwell-ms"
            | "thermal-cap-uclamp-max"
            | "display-ack"
            | "display-drm-gpu-blit"
            | "gpu-kgsl-ui-rb"
            | "gpu-anim-hold-ms"
            | "s26-gpu-refresh-budget"
            | "s26-gpu-blob-prep"
            | "cpu-ui-hold-ms"
            | "pen"
            | "encoder"
            | "session-mode"
            | "wifi"
            | "gpu-level"
            | "ram-gpu-reserve"
            | "ram-tasks"
            | "ram-tasks-awake"
            | "ram-task-cost"
            | "ram-session-reserve"
            | "ram-heap"
            | "ios16-serial"
            | "sensors-hz"
            | "memory-class"
            | "brightness-hold-off"
            | "clocks-top"
            | "task-trim-idle"
            | "cpu-pin"
            | "wifi-cell-if-no-wifi"
            | "cell-iradio" => self.given(key) || image.given(key),
            "boot-args-add" => false,
            _ => {
                let mut one = HwSettings::default();
                if one.setting(key, value).is_err() {
                    return false;
                }
                (one.all != Backend::Unset && over.all != Backend::Unset)
                    || (one.fallback.is_some() && over.fallback.is_some())
                    || one.one.iter().zip(over.one.iter()).any(|(a, b)| *a != Backend::Unset && *b != Backend::Unset)
            }
        }
    }

    fn keystore_boot_arg(&mut self) -> Result<(), ConfigError> {
        const ARG: &str = "oneios-keystore-tee";
        if self.boot_args.split_ascii_whitespace().any(|word| boot_arg_named(word, ARG)) {
            return Err(ConfigError::new("oneios-keystore-tee is managed by keystore-tee-alias"));
        }
        if self.keystore_tee_alias.is_some() {
            if !self.bridges || self.vm_backend != VmBackend::Xnuhost {
                return Err(ConfigError::new("keystore-tee-alias requires bridges=1 and vm-backend=xnuhost"));
            }
            if self.boot_args.split_ascii_whitespace().any(|word| {
                (boot_arg_named(word, "oneios-bridge") && word != "oneios-bridge=1")
                    || (boot_arg_named(word, "oneios-keystore") && word != "oneios-keystore=1")
            }) {
                return Err(ConfigError::new("keystore-tee-alias requires the guest bridge and keystore services"));
            }
            if self.boot_args.contains('\0')
                || append_arg(&mut self.boot_args, BOOT_ARGS_SIZE, "oneios-keystore-tee=1").is_err()
            {
                return Err(ConfigError::new("cannot add oneios-keystore-tee=1 to boot arguments"));
            }
        }
        Ok(())
    }

    /// Merges the host device's `wifi=` and `gpu-level=` defaults (command line > image set > host device > built-in).
    fn apply_device_wifi_gpu_level(&mut self, image: &Config, device: &Config) {
        // wifi=: the command line's, else the image set's (the take above), else the host phone's (galaxy-s25-ultra:
        // cell, 2026-11-30: iOS's data over the phone's uplink, mobile data included, with no password typed in iOS).
        if !self.given("wifi") && !image.given("wifi") && device.given("wifi") {
            self.wifi = device.wifi;
        }
        // gpu-level=: the command line's, else the image set's (the take above), else the host phone's (galaxy-s25-ultra:
        // hold, 2026-12-01: the deadline level's steps down missed frames there, docs/s25.md).
        if !self.given("gpu-level") && !image.given("gpu-level") && device.given("gpu-level") {
            self.gpu_level = device.gpu_level;
        }
    }

    // ---- the display's mode (docs/booter.md 2.8) --------------------------------------------------------------------

    /// xh_panel_fallback: the mode assumed where the panel cannot be read: panel-fallback= where set, else 1440x3120 at
    /// 120 Hz.
    pub fn panel_fallback(&self) -> PanelMode {
        match self.panel_fallback {
            Some(m) if m.width != 0 && m.height != 0 => PanelMode { hz: if m.hz != 0 { m.hz } else { PANEL_HZ }, ..m },
            _ => PanelMode { width: PANEL_WIDTH, height: PANEL_HEIGHT, hz: PANEL_HZ },
        }
    }

    /// xh_display_mode: the guest's mode: width, height and hz where configured (command line, then the image set's
    /// xnuhost.conf), else the mode of the panel (None: not known), else the fallback.
    pub fn display_mode(&self, panel: Option<&PanelMode>) -> PanelMode {
        let mut mode = self.panel_fallback();
        if let Some(p) = panel.filter(|p| p.width != 0 && p.height != 0) {
            mode = *p;
            if !(24..=240).contains(&mode.hz) {
                mode.hz = self.panel_fallback().hz;
            }
        }
        if self.width != 0 {
            mode.width = self.width;
        }
        if self.height != 0 {
            mode.height = self.height;
        }
        if self.hz != 0 {
            mode.hz = self.hz;
        }
        mode
    }
}

/// The boot arguments when neither the command line nor the image set gives any.
pub const DEFAULT_BOOT_ARGS: &str =
    "debug=0x14e serial=3 -v kt_fixed_zones=120 -no_slto_panic ml-timeout-lock-panic-scale=40 tlto_us=0 \
sheng-smp=1 armcpu-self-ipi=1 armcpu-spi-ipi=1 use_contiguous_hint=0 interrupt-masked-debug-mode=0 \
sched_preemption_disable_debug_mode=0 wdt=-1 native-source-storage=1 vgpu-3d=1 droidvm-gpu-metal=1";

/// The keys a host table entry may give as device defaults.
/// The Xiaomi Mi A3's DroidVMCpufreq class mask (hosted 0115, `oneios-cpufreq-classes=`): bit N is perfcontrol class N;
/// 0x3c8 = realtime (3), non-UI/default (6), UI (7), above-UI (8), user-initiated (9) on the P cluster and boosted. The
/// kernel's own mask without the argument is 0x188 (realtime, UI, above-UI).
pub const MI_A3_CPUFREQ_CLASSES: &str = "oneios-cpufreq-classes=0x3c8";

fn device_key(key: &str) -> bool {
    matches!(
        key,
        "gpu"
            | "panel-fallback"
            | "corner-radius"
            | "artwork-subtype"
            | "boot-args-add"
            | "thermal-cap"
            | "thermal-cap-dwell-ms"
            | "thermal-cap-uclamp-max"
            | "display-ack"
            | "display-drm-gpu-blit"
            | "gpu-kgsl-ui-rb"
            | "gpu-anim-hold-ms"
            | "s26-gpu-refresh-budget"
            | "s26-gpu-blob-prep"
            | "cpu-ui-hold-ms"
            | "hz"
            | "width"
            | "height"
            | "scale"
            | "return-graceful-ms"
            | "astc"
            | "ios16-serial"
            | "pen"
            | "encoder"
            | "session-mode"
            | "wifi"
            | "gpu-level"
            | "ram-gpu-reserve"
            | "ram-tasks"
            | "ram-tasks-awake"
            | "ram-task-cost"
            | "ram-session-reserve"
            | "ram-heap"
            | "sensors-hz"
            | "memory-class"
            | "brightness-hold-off"
            | "clocks-top"
            | "task-trim-idle"
            | "cpu-pin"
            | "wifi-cell-if-no-wifi"
            | "cell-iradio"
    ) || key.starts_with("hw-backend")
}

/// `<dir>/<name>` when it is a regular file.
fn exists(dir: &str, name: &str) -> Option<String> {
    let path = format!("{dir}/{name}");
    if path.len() >= 512 {
        return None;
    }
    fs::metadata(&path).ok().filter(|m| m.is_file()).map(|_| path)
}

/// The space-separated words of boot arguments.
fn words(args: &str) -> impl Iterator<Item = &str> {
    args.split(' ').filter(|w| !w.is_empty())
}

/// Appends ` word` (no space when `args` is empty) when it fits a C buffer of `size` bytes.
fn append_arg(args: &mut String, size: usize, word: &str) -> Result<(), NoRoom> {
    let gap = usize::from(!args.is_empty());
    if args.len() + gap + word.len() >= size {
        return Err(NoRoom);
    }
    if gap == 1 {
        args.push(' ');
    }
    args.push_str(word);
    Ok(())
}

/// haptics-native-impacts=1 (docs/hardware.md 5, "Native impacts"): the guest's half of the opt-in,
/// oneios_native_impacts=1, added to the boot arguments as they are (never in place of them). Err when they already
/// say oneios_native_impacts= with another value or twice, or there is no room.
fn native_impacts_boot_arg(args: &mut String, size: usize) -> Result<(), NoRoom> {
    const KEY: &str = "oneios_native_impacts=";
    let mut seen = false;
    for w in words(args).filter(|w| w.starts_with(KEY)) {
        if seen || w != "oneios_native_impacts=1" {
            return Err(NoRoom);
        }
        seen = true;
    }
    if seen {
        return Ok(());
    }
    append_arg(args, size, "oneios_native_impacts=1")
}

/// The boot arguments an iOS 16.5 (20F66) userland needs on the 24A446 kernel collection beyond the image set's own
/// (roottweak's 20F66 xnuhost.conf), from the Galaxy A56 fork's switch (Musicalista/OneiOS-A56 e8747cc, c83b9ca;
/// docs/a56.md). xnuhost adds them for an image set of build 20F66 only, so the user updates the runtime and the
/// kernel and keeps the image: oneios-hid16=1 (kernel 0103: touch events in 16.5's layout), oneios-grant=configd's
/// IONetworkStack entitlement (0104: en0 is named, Wi-Fi comes up), oneios-ls-keep=3 (0105: LaunchServices' database
/// kept), oneios-disable-jobs (0053: 0053's three defaults and the fork's eight idle jobs; 250 bytes, the kernel's list
/// holds 255).
pub const IOS16_BOOT_ARGS: &str = "oneios-hid16=1 \
oneios-grant=configd:com.apple.networking.ionetworkstack.user-client oneios-ls-keep=3 \
oneios-disable-jobs=com.apple.accessibility.axassetsd,com.apple.aonsensed,com.apple.prngseedd,com.apple.suggestd,\
com.apple.spotlightknowledged,com.apple.corespotlightservice,com.apple.siriknowledged,com.apple.tipsd,com.apple.gamed,\
com.apple.followupd,com.apple.tailspind";

/// The words of [`IOS16_BOOT_ARGS`] that `args` does not name already, added (the command line's and the image set's
/// win); the names of those added, space-separated (empty: all were named). Err when they do not fit `size` bytes.
pub fn ios16_boot_args(args: &mut String, size: usize) -> Result<String, NoRoom> {
    let mut next = args.clone();
    let mut added = Vec::new();
    for w in words(IOS16_BOOT_ARGS) {
        let name = w.split('=').next().unwrap_or(w);
        if !boot_arg_named(&next, name) {
            append_arg(&mut next, size, w)?;
            added.push(name);
        }
    }
    *args = next;
    Ok(added.join(" "))
}

/// Whether `args` has a boot argument named `name`: a word equal to it, or one that starts with it and then '='.
fn boot_arg_named(args: &str, name: &str) -> bool {
    words(args).any(|w| w.strip_prefix(name).is_some_and(|rest| rest.is_empty() || rest.starts_with('=')))
}

/// boot-args-add (ported from YumikoHayamato/OneiOS, s25-ultra-sm8750 440abb2): each of its words is added to `args`
/// unless `args` names that argument already, so what the command line or the image set wrote in boot-args wins, and a
/// profile adds one argument (oneios-disable-jobs=..., oneios-ubt=...) without repeating the defaults: a boot-args= line
/// that replaced them was the cause of logo-only stalls on the S25 Ultra (docs/s25.md). Err when the result does not fit
/// a C buffer of `size` bytes.
pub fn add_boot_args(args: &mut String, size: usize, add: &str) -> Result<(), NoRoom> {
    for w in words(add) {
        let name = w.split('=').next().unwrap_or(w);
        if !boot_arg_named(args, name) {
            append_arg(args, size, w)?;
        }
    }
    Ok(())
}

/// Append one label to the effective hosted-0125 list, without replacing a user's other labels.
fn disable_job_boot_arg(args: &mut String, size: usize, label: &str) -> bool {
    const ADD: &str = "oneios-disable-jobs-add";
    let has_label = |list: &str| list.split(',').any(|entry| entry == label);
    if args.split_ascii_whitespace().find_map(|w| w.strip_prefix("oneios-enable-jobs=")).is_some_and(has_label) {
        // 0044 re-enables the persisted launchd entry. Do not auto-disable it again in 0125.
        return false;
    }
    if let Some((start, word)) = args.match_indices(ADD).find_map(|(start, _)| {
        if start != 0 && !args.as_bytes()[start - 1].is_ascii_whitespace() {
            return None;
        }
        let word = args[start..].split_ascii_whitespace().next()?;
        boot_arg_named(word, ADD).then_some((start, word))
    }) {
        let Some((_, list)) = word.split_once('=') else { return false };
        if list == "-" || has_label(list) {
            return false;
        }
        let sep = if list.is_empty() || list.ends_with(',') { "" } else { "," };
        // hosted 0125 reads the added labels into a 512-byte C buffer (including the NUL).
        if list.len() + sep.len() + label.len() >= 512 || args.len() + sep.len() + label.len() >= size {
            return false;
        }
        let end = start + word.len();
        args.insert_str(end, &format!("{sep}{label}"));
        true
    } else {
        append_arg(args, size, &format!("{ADD}={label}")).is_ok()
    }
}

/// Whether `args` has `name=` as a word's start (at the start of the text or after a space).
fn has_switch(args: &str, name: &str) -> bool {
    args.match_indices(name).any(|(at, _)| {
        (at == 0 || args.as_bytes()[at - 1] == b' ') && args.as_bytes().get(at + name.len()) == Some(&b'=')
    })
}

/// xh_boot_args_hides_vmm_from: whether the boot arguments' owner-hide-vmm=NAME[,NAME...] (the kernel's per-process
/// vmm-present switch) names `name`. xnuhost warns for bluetoothd: 24A446's bluetoothd crashes in a loop with the
/// virtual machine hidden.
pub fn boot_args_hides_vmm_from(args: &str, name: &str) -> bool {
    const KEY: &str = "owner-hide-vmm=";
    args.match_indices(KEY).any(|(at, _)| {
        if at != 0 && args.as_bytes()[at - 1] != b' ' {
            return false;
        }
        let list = &args[at + KEY.len()..];
        let list = list.split(' ').next().unwrap_or("");
        list.split(',').any(|entry| entry == name)
    })
}

/// xh_boot_args_hide_vmm_add: adds `name` to the boot arguments' owner-hide-vmm= list, the first such word (the one
/// the kernel's PE_parse_boot_arg_str reads), or a new word when there is none. `Ok(true)`: added, `Ok(false)`: the
/// list names it already; `NoRoom`: no room in the arguments (`size` with C's NUL) or in the kernel's 127 characters
/// for the list (bsd/kern/hvg_sysctl.c).
pub fn boot_args_hide_vmm_add(args: &mut String, size: usize, name: &str) -> Result<bool, NoRoom> {
    const KEY: &str = "owner-hide-vmm=";
    const LIST_MAX: usize = 127;
    let (used, n) = (args.len(), name.len());
    let word = args.match_indices(KEY).map(|(at, _)| at).find(|&at| at == 0 || args.as_bytes()[at - 1] == b' ');
    let Some(at) = word else {
        if used + usize::from(used != 0) + KEY.len() + n + 1 > size || n > LIST_MAX {
            return Err(NoRoom);
        }
        if used != 0 {
            args.push(' ');
        }
        args.push_str(KEY);
        args.push_str(name);
        return Ok(true);
    };
    let first = args[at..].split(' ').next().unwrap_or("");
    if first.len() >= 256 {
        return Err(NoRoom); // C's char first[256]
    }
    if boot_args_hides_vmm_from(first, name) {
        return Ok(false);
    }
    let start = at + KEY.len();
    let list = first.len() - KEY.len();
    if used + 1 + n + 1 > size || list + 1 + n > LIST_MAX {
        return Err(NoRoom);
    }
    // "owner-hide-vmm=" with an empty list: no leading comma
    let add = if list == 0 { name.to_owned() } else { format!(",{name}") };
    args.insert_str(start + list, &add);
    Ok(true)
}

/// xh_boot_args_hide_vmm_take: removes every `name` entry from the boot arguments' owner-hide-vmm= lists (all such
/// words; the kernel's PE_parse_boot_arg_str reads the first). Returns how many entries were taken out; a list that
/// empties loses its word (and one separating space), so `owner-hide-vmm=audiomxd wdt=-1` becomes `wdt=-1`.
/// Used for audiomxd, which must never be hidden: it publishes com.apple.audio.hapticd (Core Haptics' server) and
/// skips its HapticServerManager start when kern.hv_vmm_present reads 0, so every Core Haptics client times out and
/// no vibration reaches the actuator (Batch 12, SM-S928B 2026-12-03; docs/hardware.md 5).
pub fn boot_args_hide_vmm_take(args: &mut String, name: &str) -> usize {
    const KEY: &str = "owner-hide-vmm=";
    // Collect (replacement, span) per owner-hide-vmm word first, then apply back to front, so earlier spans hold.
    let mut edits: Vec<(String, std::ops::Range<usize>, usize)> = Vec::new(); // text, byte span in `args`, entries taken
    for (at, _) in args.match_indices(KEY) {
        if at != 0 && args.as_bytes()[at - 1] != b' ' {
            continue;
        }
        let start = at + KEY.len();
        let end = args[start..].find(' ').map(|o| start + o).unwrap_or(args.len());
        let list = &args[start..end];
        let mut taken = 0usize;
        let kept: Vec<&str> = list
            .split(',')
            .filter(|entry| {
                let hit = *entry == name;
                taken += usize::from(hit);
                !hit
            })
            .collect();
        let (replacement, eaten) = if kept.is_empty() {
            // the word disappears wholly (and one separating space behind it, when there is one)
            (String::new(), end + usize::from(end < args.len() && args.as_bytes()[end] == b' '))
        } else {
            (format!("{KEY}{}", kept.join(",")), end)
        };
        edits.push((replacement, at..eaten, taken));
    }
    let mut removed = 0usize;
    for (text, span, taken) in edits.iter().rev() {
        if *taken == 0 {
            continue;
        }
        args.replace_range(span.clone(), text);
        removed += taken;
    }
    removed
}

/// xh_boot_args_bt_transport: the transport the boot arguments' bt-transport-override gives 24A446's bluetoothd, read
/// the way bluetoothd reads it (/usr/sbin/bluetoothd at 0x100309098): every space-separated word that contains
/// "bt-transport-override" sets the transport to strtol of what follows its '=', when under 13; the last such word
/// wins. None when they give none. xnuhost warns for any value but 10: in a VM bluetoothd powers on only with 10 (the
/// guest's driver gives it 10 and the kernel BT_HCI_TRANSPORT=H4:POSIX, docs/hardware.md 4).
pub fn boot_args_bt_transport(args: &str) -> Option<u32> {
    let mut found = None;
    for w in args.split(' ') {
        if !w.contains("bt-transport-override") {
            continue;
        }
        if let Some((_, value)) = w.split_once('=') {
            let v = parse::strtol(value, 10).map_or(0, |(v, _)| v);
            if (0..13).contains(&v) {
                found = Some(v as u32);
            }
        }
    }
    found
}

/// xh_display_boot_args: the display's switches the guest needs, unless the command line has them: its UI scale
/// (offline-legacy-unit-scale, /chosen display-scale), the panel's rate (sheng-vsync: the vsync tick and, above 60 Hz,
/// the refresh properties), one fixed rate above 60 Hz (sheng-vsync-fixed), and with a half-float frame
/// (display-format=rgba16f) oneios-display-wide=1, which tells the guest's display to hand half-float surfaces to the
/// scanout as they are instead of narrowing them to 8 bits. Err with no room in a C buffer of `size` bytes (what was
/// added before stays).
/// Apple Silicon's 24 MHz mach timebase, which iOS 27's CoreAudio (audiomxd / mediaplaybackd) and
/// libswift_Concurrency assume. Passed to XNU's `droidvm-timebase-24mhz.patch` via `droidvm-timebase-hz=24000000`
/// whenever the host counter runs at a different rate (19.2 MHz on Qualcomm SM8650).
pub const GUEST_TIMEBASE_HZ: u64 = 24_000_000;

/// Adds `droidvm-timebase-hz=24000000` when the host counter is not 24 MHz and boot-args do not already name
/// `droidvm-timebase-hz=`. Passing `droidvm-timebase-hz=0` (or the host's rate) in boot-args opts out.
pub fn timebase_boot_arg(args: &mut String, size: usize, host_hz: u64) -> Result<(), NoRoom> {
    if host_hz != 0 && host_hz != GUEST_TIMEBASE_HZ && !has_switch(args, "droidvm-timebase-hz") {
        append_arg(args, size, &format!("droidvm-timebase-hz={GUEST_TIMEBASE_HZ}"))?;
    }
    Ok(())
}

/// The active virtual timebase scale `(num, den, guest_hz)` matching `droidvm_virtual_timebase()` in
/// `pexpert/arm/pe_identify_machine.c`: reduced `target / host_hz` when `droidvm-timebase-hz=<target>` is set and
/// both reduced terms fit in `u16`, else `(1, 1, host_hz)`.
pub fn timebase_scale(args: &str, host_hz: u64) -> (u32, u32, u64) {
    if host_hz == 0 {
        return (1, 1, 0);
    }
    let mut target: Option<u64> = None;
    for w in words(args) {
        if let Some(rest) = w.strip_prefix("droidvm-timebase-hz=") {
            let parsed = if let Some(hex) = rest.strip_prefix("0x").or_else(|| rest.strip_prefix("0X")) {
                u64::from_str_radix(hex, 16).ok()
            } else {
                rest.parse::<u64>().ok()
            };
            if let Some(v) = parsed {
                target = Some(v);
            }
        }
    }
    let Some(target) = target.filter(|&t| t != 0 && t != host_hz) else {
        return (1, 1, host_hz);
    };
    let (mut a, mut b) = (target, host_hz);
    while b != 0 {
        let r = a % b;
        a = b;
        b = r;
    }
    let (num, den) = (target / a, host_hz / a);
    if num > 0xffff || den > 0xffff {
        return (1, 1, host_hz);
    }
    (num as u32, den as u32, target)
}

pub fn display_boot_args(
    args: &mut String,
    size: usize,
    scale: u32,
    hz: u32,
    format: DisplayFormat,
    ack_send: bool,
) -> Result<(), NoRoom> {
    if format == DisplayFormat::Rgba16f && !has_switch(args, "oneios-display-wide") {
        append_arg(args, size, "oneios-display-wide=1")?;
    }
    if !has_switch(args, "offline-legacy-unit-scale") {
        append_arg(args, size, &format!("offline-legacy-unit-scale={scale}"))?;
    }
    if !has_switch(args, "sheng-vsync") {
        append_arg(args, size, &format!("sheng-vsync={hz}"))?;
    }
    // Fixed 1/hz refresh range above 60 Hz by default (restored 2026-11-28): S24 Ultra A/B (v0.1.44 fixed 120..120 Hz
    // vs v0.1.46 range 60..120 Hz on the same kernel) showed 60..120 Hz regressed retired -> guest flush from 0.3 ms
    // p50 (idle) / 1.6-5.2 ms (active) to 100.7 ms p50 (1.5-4.1 s max) and touch -> next flush from 7.3-10.5 ms to
    // 100.7 ms p50 (545 ms max): NativeLegacyDisplay's vsyncTick is a fixed timer and collectCompletionReports returns
    // kIOReturnUnsupported, so CoreAnimation's VRR deadline scheduler holds finished frames 100+ ms. On Samsung command-
    // mode LTPO panels (`display=drm`), DDIC hardware LFD still drops idle refresh (1-120 Hz) automatically when iOS
    // stops submitting frames. Explicit `sheng-vsync-fixed=0` stays opt-in.
    if hz > 60 && !has_switch(args, "sheng-vsync-fixed") {
        append_arg(args, size, "sheng-vsync-fixed=1")?;
    }
    // display-ack=send keeps the guest tick on its absolute 1/hz grid (NativeLegacyDisplay's vsyncTick, opt-in there:
    // the boot argument `sheng-vsync-grid=1`): after a late fire the next beat rejoins the 1/hz grid instead of
    // restarting the cadence from the late time, so the compositor's deadlines stay a constant 1/hz apart. A value
    // given on the command line stays.
    if ack_send && !has_switch(args, "sheng-vsync-grid") {
        append_arg(args, size, "sheng-vsync-grid=1")?;
    }
    Ok(())
}

/// xh_view_boot_args, ram-view= (docs/booter.md 2.2, "The memory view"): the compressor's room for a view of `view`
/// bytes over `window` bytes of RAM, unless the command line sets it. XNU caps what the compressor holds at its pool's
/// pages times kern.compressor_pool_multiplier, and at least max_mem's pages (vm_compressor_set_size; 1 on an iOS of
/// more than 2 GiB): so at most the RAM's own size of original pages. The multiplier is the view over the RAM, rounded
/// up (2 for 12 GiB over 7 GiB). Ok(multiplier) (0: no view, nothing added), Err with no room.
pub fn view_boot_args(args: &mut String, size: usize, view: u64, window: u64) -> Result<u32, NoRoom> {
    if view == 0 || window == 0 || view <= window {
        return Ok(0);
    }
    let multiplier = view.div_ceil(window) as u32;
    if !has_switch(args, "kern.compressor_pool_multiplier") {
        append_arg(args, size, &format!("kern.compressor_pool_multiplier={multiplier}"))?;
    }
    Ok(multiplier)
}

/// The @3x fixups of -[CADisplayMode preferredScale] per iOS build (scale_fixups): the build, and its entries
/// (subcache, file offset, original bytes, new bytes). One function, the same 32 instructions in each build, only its
/// place in dyld_shared_cache_arm64e.01 differs (docs/userland.md, "The UI scale", has how each was found).
/// - 24A446: the function at 0x40b1758 (0x1844b1758), entry 11 of QuartzCore's -[CADisplayMode] method list.
/// - 24B156 (27.2.1): at 0x3f9d6f4 (0x18439d6f4), entry 11 of the same list (its 31 selectors are 24A446's), found by
///   the function's own bytes (one match in .01) and checked by its selector name; the original bytes are the same.
pub const SCALE_FIXUPS_3X: &[(&str, &[&str])] = &[
    (
        "24A446",
        &[
            "dyld_shared_cache_arm64e.01,40b17a8,49008052,69008052", // mov w9, #2 -> mov w9, #3
            "dyld_shared_cache_arm64e.01,40b17bc,280080520895889a,680080521f2003d5", // mov w8, #1; cinc x8, x8, hi -> mov w8, #3; nop
        ],
    ),
    (
        "24B156",
        &[
            "dyld_shared_cache_arm64e.01,3f9d744,49008052,69008052", // mov w9, #2 -> mov w9, #3
            "dyld_shared_cache_arm64e.01,3f9d758,280080520895889a,680080521f2003d5", // mov w8, #1; cinc x8, x8, hi -> mov w8, #3; nop
        ],
    ),
];

/// xh_scale_fixups: -[CADisplayMode preferredScale] of QuartzCore, read in 24A446's cache and 24B156's
/// (docs/userland.md, "The UI scale"): a mode with no preferred scale of its own is @2x in a virtual device (or what
/// the mode's own field says, when more), else @2x when taller than 1080 pixels and @1x otherwise. Nothing there
/// answers 3, so for a scale of 3 both answers are changed: the virtual device's floor, and the height test's result.
/// A scale of 2 is what the code gives unchanged. The entries are the image set's build's (SCALE_FIXUPS_3X; none for
/// a build not there). The kernel applies a fixup only where the original bytes match. Appends to `list` what fits.
pub fn scale_fixups(build: Option<&str>, scale: u32, list: &mut TextFixups) {
    if scale != 3 {
        return;
    }
    let Some((_, fixups)) = SCALE_FIXUPS_3X.iter().find(|(b, _)| Some(*b) == build) else {
        return;
    };
    for f in fixups.iter() {
        if !list.push_within(f, TEXT_FIXUPS_SIZE) {
            break;
        }
    }
}

/// Whether the guest's boot arguments give the Galaxy A56's processes OpenGL ES: oneios-gpu-amd-gl=1, the first
/// oneios-gpu-amd-gl= word, as the kernel's PE_parse_boot_argn reads it (docs/a56-gpu.md 4a: the accelerator then names
/// OneiOSRadeonGL as IOGLESBundleName for every process).
pub fn amd_gl_on(boot_args: &str) -> bool {
    boot_args.split(' ').find(|w| w.starts_with("oneios-gpu-amd-gl=")) == Some("oneios-gpu-amd-gl=1")
}

/// A session without 3D (gpu=2d, or gpu=auto that fell back to 2D: no udmabuf on a 4.14 kernel, KGSL refused, ...):
/// `oneios-gpu-metal=0` is added unless the boot arguments name `oneios-gpu-metal` already, and the word added is
/// returned. The default boot arguments carry `droidvm-gpu-metal=1`, which the hosted kernel reads as "publish the
/// Adreno accelerator whatever the host offers" (gpu/OneiOSAdreno.cpp `acceleratorKind`, oneios-gpu-metal first); with
/// no host renderer behind it, every Metal client gets a device whose opens and submits answer 0xe00002c7 (the Mi A3's
/// boot of 2026-11-30 15:49: `oneios-gpu: the host offers no 3D` beside `droidvm-gpu: Metal accelerator stage 5`,
/// `oneios-gpu-report: ... refusals +1 (op 1 0xe00002c7)`, `vkEnumera~ion of an object has failed`). Without the
/// accelerator CoreAnimation composites on the CPU, as the S24 Ultra's iOS 27 did before the Metal addon (docs/gpu.md
/// "How iOS finds the plug-in"). A 3D session is never touched: this is only called when no renderer was opened, so
/// the S24 Ultra's default session (3D on KGSL) is unchanged. `oneios-gpu-metal=1` in boot-args or boot-args-add keeps
/// the old behaviour (the PC's test of the accelerator without a renderer).
pub fn two_d_metal_off(args: &mut String, size: usize) -> Result<Option<&'static str>, NoRoom> {
    const WORD: &str = "oneios-gpu-metal=0";
    if boot_arg_named(args, "oneios-gpu-metal") {
        return Ok(None);
    }
    append_arg(args, size, WORD)?;
    Ok(Some(WORD))
}

/// Whether this boot has the A56's OpenGL ES driver, so that CoreImage's GL fallback needs no fixup (ios16_fixups):
/// xnuhost found OneiOSRadeonGL.bundle in the gpuaddon of the amdgpu renderer it picked (`bundle`) and the guest's
/// boot arguments turn it on. A hand-written oneios-gpu-amd-gl=1 without the bundle keeps the fixup: the kernel would
/// name a bundle that is not there, CoreImage would get no EAGLContext and die as before.
pub fn ios16_gl_driver(bundle: bool, boot_args: &str) -> bool {
    bundle && amd_gl_on(boot_args)
}

/// The text fixups an iOS 16.5 (20F66) userland needs (docs/gpu.md, "iOS 16.5 without a Metal device"). Read in
/// 20F66's dyld_shared_cache_arm64 (out/ios16-cache, `oneios-tool sym find` / `sym callers`): CoreImage's
/// -[CIContext initWithOptions:] makes a Metal context when MTLCreateSystemDefaultDevice has a device, and else falls
/// back to +[CIContext internalGLContextWithOptions:] (0x1949bd62c unslid, reached from nowhere else), an OpenGL ES
/// context through internalContextWithEAGLContext:nil. On iOS 16 there is no CPU renderer (kCIContextUseSoftwareRenderer
/// still takes GL) and CIGLIsUsable answers 1 always. With no GL driver (the Galaxy A56: no Apple GPU, no GL of ours)
/// the context has no EAGL macro context, GetMacroContext leaves its dispatch table zero, and CI::GLContext::init calls
/// glDisable(GL_DEPTH_TEST) through it: pc 0, lr CI::GLContext::init + 0xcc. SpringBoard died so 9 times in the A56's
/// boot of 2026-11-24 21:47, at each start after Bold Text was turned on (UIKit's styled images: +[CUIShapeEffectStack
/// sharedCIContext], iOSPlus10 docs/boldtext-crash.md, the same fault on 20H392); any app reaching that context can.
/// The fixup makes the GL fallback answer no context (mov x0, #0; ret): initWithOptions: then returns nil, as it does
/// when GL is not usable, and CoreUI renders into a blank bitmap through a nil context (-[CUIShapeEffectStack
/// _newFlattenedImageFromShapeCGImage:...] sends render:toBitmap: to it) instead of crashing. A Metal device (the
/// Metal plug-in, docs/a56-gpu.md) is taken before the fallback, so it keeps working. Appends to `list` what fits and
/// is not there yet; the kernel applies an entry only where its original bytes match. The number of entries added.
pub fn ios16_fixups(build: Option<&str>, list: &mut TextFixups) -> usize {
    const FIXUPS_20F66: &[&str] = &[
        // +[CIContext internalGLContextWithOptions:]: mov x3, x2; adrp x8, ... -> mov x0, #0; ret
        "dyld_shared_cache_arm64.07,a162c,e30302aa88512490,000080d2c0035fd6",
    ];
    if build != Some("20F66") {
        return 0;
    }
    let mut added = 0;
    for f in FIXUPS_20F66 {
        if list.entries().iter().any(|e| e == f) {
            continue;
        }
        if !list.push_within(f, TEXT_FIXUPS_SIZE) {
            break;
        }
        added += 1;
    }
    added
}

/// iOS 16.5's (20F66) product: the iPhone X's /product product-id (DeviceTree.d22ap of the restore file the image is
/// made from, iPhone10,3/iPhone10,6 16.5, read with `oneios-tool remotezip get`, `image im4p` and `xnuloader-inspect
/// adt`), entry 36 of 20F66 libMobileGestalt's table of 363 products (product type 0x669eebc5). MobileGestalt finds
/// the product by it; without it MGGetProductType is -1, Settings has no model name, and bluetoothd's chip factory
/// (MGIsDeviceOneOfType against lists of these ids) leaves its chip null and dies on it (status 11 every 10 s:
/// [chip + 0x260] at 0x100274cf0 of 20F66's /usr/sbin/bluetoothd). With it the factory makes the iPhone X's chip (15).
/// The root's model and target-type stay the generic machine's (docs/userland.md, "The iOS 16.5 identity").
pub const IOS16_PRODUCT_ID: [u8; 20] = [
    0xfd, 0x07, 0x9b, 0x29, 0x81, 0x44, 0xa7, 0xde, 0xb4, 0xd7, 0xc8, 0x7f, 0xef, 0x3e, 0xb4, 0x74, 0xd8, 0xf0, 0xe7,
    0xeb,
];

/// iOS 27's product (the iPhone18,2, board V54): /product product-id of 24B156's DeviceTree.v54ap (the same 20 bytes in
/// 24A446's). libMobileGestalt's MGIsDeviceOfType compares a 20-byte id with this property; with none every answer is
/// NO. CoreMotion picks its platform by a chain of those calls (24B156 CoreMotion 0x1a842e978: this id gives platform
/// 0xc0), so without it backboardd and SpringBoard logged "No accelerometer; not detecting orientation!" while the
/// kernel's AppleSPUHIDDevices sent about 1120 reports a minute (S24 Ultra Boot 15e, 2026-12-06); LightSourceSupport
/// "no deviceMotion available on this device", CMSuppressionManager unavailable. The same id is compared in 15 more
/// cache images (CoreLocation, CoreBrightness, UIKitCore, QuartzCore, SpringBoard, PowerlogCore, ...): a real
/// iPhone18,2's answers. Given only without an identity tree (an identity has its own) and with product-id=auto.
pub const IOS27_PRODUCT_ID: [u8; 20] = [
    0x19, 0x8f, 0x22, 0x78, 0x00, 0x20, 0xde, 0x24, 0xb0, 0x92, 0xbe, 0xad, 0x66, 0x16, 0xe6, 0xf8, 0x80, 0x85, 0xe3,
    0x3c,
];

/// The serial number an iOS 16.5 guest shows (Settings > General > About): OneiOS's own, made up, the same on every
/// phone; never an Apple serial.
pub const IOS16_SERIAL: &str = "ONEIOS16A56";

/// xh_panel_native: the panel's native mode among the modes of its connector: the largest, at its highest refresh
/// rate. Not the current one: One UI's resolution setting may run the panel at 1080x2340.
pub fn panel_native(modes: &[PanelMode]) -> Option<PanelMode> {
    let mut native: Option<PanelMode> = None;
    for m in modes.iter().filter(|m| m.width != 0 && m.height != 0 && m.width <= 16384 && m.height <= 16384) {
        let area = m.width as u64 * m.height as u64;
        let better = match native {
            None => true,
            Some(n) => {
                let best = n.width as u64 * n.height as u64;
                area > best || (area == best && m.width == n.width && m.hz > n.hz)
            }
        };
        if better {
            native = Some(*m);
        }
    }
    native
}

/// xh_panel_connector: whether a DRM connector of this type (DRM_MODE_CONNECTOR_*) can be the built-in panel: LVDS,
/// eDP, DSI, DPI. A phone's Virtual connectors (the writeback ones) report "connected" with modes up to 5120x2560, and
/// DisplayPort is whatever monitor is plugged in.
pub fn panel_connector(kind: u32) -> bool {
    matches!(kind, 7 | 14 | 16 | 17)
}

/// The display helper's report on display.sock: { "XHDP", width, height, hz, 0 } (u32s in the host's order).
pub const PANEL_REPORT_SIZE: usize = 20;
/// xh_panel_report: the panel a report states; None when it is not a usable one.
pub fn panel_report(message: &[u8]) -> Option<PanelMode> {
    if message.len() != PANEL_REPORT_SIZE || &message[..4] != b"XHDP" {
        return None;
    }
    let word = |i: usize| u32::from_ne_bytes(message[4 + 4 * i..8 + 4 * i].try_into().expect("4 bytes"));
    let (width, height, hz) = (word(0), word(1), word(2));
    (width != 0 && height != 0 && width <= 16384 && height <= 16384).then_some(PanelMode { width, height, hz })
}

// ---- RAM arithmetic and /proc reads (portable, unit-tested) -------------------------------------------------------

/// The share and what the floor leaves of `total`.
fn share_and_left(total: u64, percent: u32, floor: u64) -> (u64, u64) {
    let p = percent.min(100) as u64;
    (total / 100 * p + total % 100 * p / 100, total.saturating_sub(floor))
}

/// xh_ram_auto, ram=auto (docs/booter.md 1): min(percent % of total, total - floor), rounded down to 256 MiB, at most
/// RAM_MAX; 0 when that leaves the guest less than 1 GiB.
pub fn ram_auto(total: u64, percent: u32, floor: u64) -> u64 {
    let (share, left) = share_and_left(total, percent, floor);
    let ram = (share.min(left) & !(STEP_256M - 1)).min(RAM_MAX);
    if ram >= GIB {
        ram
    } else {
        0
    }
}

/// What the session needs outside the guest's RAM at its peak (ram_fit's terms, docs/booter.md 2.2, "What fits").
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct FitTerms {
    /// ram-session-reserve: MemAvailable the host keeps at the peak
    pub reserve: u64,
    /// ram-gpu-reserve: KGSL's own memory and the helpers'
    pub gpu: u64,
    /// ram-tasks and ram-task-cost: the iOS tasks' page tables and kernel memory
    pub tasks: u32,
    pub task_cost: u64,
    /// ram-tasks-awake and ram-task-idle-cost (task-trim): of the tasks, at most `awake` cost task_cost, the rest
    /// idle_cost each (trimmed); `awake` >= tasks: all of them task_cost (task-trim=0)
    pub awake: u32,
    pub idle_cost: u64,
    /// ram-hold-percent and ram-pagetable-percent: what scales with the guest's size, % of it
    pub hold_percent: u32,
    pub pagetable_percent: u32,
}

impl FitTerms {
    /// What does not scale with the guest's size: the headroom, the GPU's and the tasks' (each term < 1 TiB, at most
    /// 4096 tasks: no overflow).
    pub fn fixed(&self) -> u64 {
        self.reserve + self.gpu + self.tasks_bytes()
    }

    /// The tasks' term: `awake` of them (at most all) at task_cost, the others trimmed at idle_cost.
    pub fn tasks_bytes(&self) -> u64 {
        let awake = self.awake.min(self.tasks) as u64;
        awake * self.task_cost + (self.tasks as u64 - awake) * self.idle_cost
    }

    /// The share of the guest's size the host needs beside it, %.
    pub fn percent(&self) -> u64 {
        self.hold_percent as u64 + self.pagetable_percent as u64
    }

    /// MemAvailable left at the session's peak for a guest of `ram` from `available` at the start: available less the
    /// guest, its share, the tasks and the GPU (the headroom is what this must stay above); negative when it does not
    /// fit at all.
    pub fn left_at_peak(&self, available: u64, ram: u64) -> i64 {
        let need = ram + ram * self.percent() / 100 + self.gpu + self.tasks_bytes();
        available as i64 - need as i64
    }
}

/// On these OLED Samsung Takeover devices, the native Samsung touchscreen can
/// advertise a firmware wake event. A forced host row or a related SoC alone
/// is not sufficient. Preserve the established SM-S928B path when optional
/// hardware properties are absent, but never when they contradict its model.
fn s24_ultra_performance_host(host: &HostDevice, facts: &bhw::HostFacts) -> bool {
    host.name == "galaxy-s24-ultra"
        && facts.model.get(..7).is_some_and(|model| model.eq_ignore_ascii_case("SM-S928"))
        && (facts.soc_model.is_empty() || facts.soc_model.eq_ignore_ascii_case("SM8650"))
}

fn native_touch_wake_host(host: &HostDevice, facts: &bhw::HostFacts) -> bool {
    if !host.takeover
        || !matches!(
            host.name,
            "galaxy-s23"
                | "galaxy-s24-ultra"
                | "galaxy-s25"
                | "galaxy-s25-plus"
                | "galaxy-s25-ultra"
                | "galaxy-s26"
                | "galaxy-s26-ultra"
        )
    {
        return false;
    }
    let established = host.name == "galaxy-s24-ultra" && facts.model.eq_ignore_ascii_case("SM-S928B");
    let soc = if facts.soc_model.is_empty() { &facts.machine } else { &facts.soc_model };
    host.models
        .iter()
        .any(|prefix| facts.model.get(..prefix.len()).is_some_and(|part| part.eq_ignore_ascii_case(prefix)))
        && (host.devices.iter().any(|name| facts.device.eq_ignore_ascii_case(name))
            || established && facts.device.is_empty())
        && (host.socs.iter().any(|name| soc.eq_ignore_ascii_case(name)) || established && soc.is_empty())
}

impl Config {
    /// The value of a switch of xnuhost.conf (a catalog row with Place::Conf) as the switches line writes it; None for
    /// a name that is not one (`config::tests::the_catalog` checks every row has one).
    pub fn switch_value(&self, name: &str) -> Option<String> {
        let on = |b: bool| if b { "1" } else { "0" }.to_string();
        Some(match name {
            "session-mode" => self.session_mode.as_str().to_string(),
            "touch-wake-gesture" => on(self.touch_wake_gesture),
            "takeover-stops" if self.takeover_stops.is_empty() => "default".to_string(),
            "takeover-stops" => self.takeover_stops.clone(),
            "s25-case-cpu-cap" => on(self.s25_case_cpu_cap),
            "stop-loop" => self.stop_loop.as_str().to_string(),
            "takeover-reclaim" => on(self.takeover_reclaim),
            "takeover-swappiness" => self.takeover_swappiness.map_or("keep".to_string(), |n| n.to_string()),
            "task-trim" => on(self.task_trim),
            "timer-coalesce" => on(self.timer_coalesce),
            "non-pac-emu" => self.non_pac_emu.as_str().to_string(),
            "ram-fit-terms" => (if self.ram_fit_terms_old { "old" } else { "tasks" }).to_string(),
            "ram-ondemand" => on(self.ram_ondemand),
            "uclamp-rule" => self.uclamp_rule.as_str().to_string(),
            "gpu-down" => self.gpu_down.as_str().to_string(),
            "s26-gpu-refresh-budget" => on(self.s26_gpu_refresh_budget),
            "s26-gpu-blob-prep" => on(self.s26_gpu_blob_prep),
            "gpu-frame-offload" => on(self.gpu_frame_offload),
            "task-trim-pacing" => on(self.task_trim_pacing),
            "gpu-kgsl-ui-rb" => on(self.gpu_kgsl_ui_rb),
            "gpu-off-level" => on(self.gpu_off_level),
            "gpu-blob-entries" => self.gpu_blob_entries.to_string(),
            "wifi-ring-wait" => on(self.wifi_ring_wait),
            "wifi-send-wait" => on(self.wifi_send_wait),
            "wifi-buffers" => on(self.wifi_buffers),
            "wifi-joined-scan" => self.wifi_joined_scan.as_str().to_string(),
            "encoder-10bit" => self.encoder_10bit.as_str().to_string(),
            "encoder-warmup" => on(self.encoder_warmup),
            "display-resolution" => self.display_resolution.as_str().to_string(),
            "display-hz" => self.display_hz.as_str().to_string(),
            "display-post" => (if self.display_post_serial { "serial" } else { "apart" }).to_string(),
            "display-drm-gpu-blit" => on(self.display_drm_gpu_blit),
            "display-ack" => (if self.display_ack_send { "send" } else { "done" }).to_string(),
            "display-present" => (if self.display_present_ahb { "ahb" } else { "window" }).to_string(),
            "decoder" => self.decoder.as_str().to_string(),
            "decoder-codecs" => oneencoder::switches::codecs_text(self.decoder_codecs),
            "astc" => on(self.astc),
            // sensors-als (2026-11-25): the sensor hub; the guest switches xnuhost adds are boot-args (the catalog's)
            "sensors" => self.sensors.as_str().to_string(),
            "sensors-hz" => self.sensors_hz.to_string(),
            "sensors-light" => self.sensors_light.map_or("auto".to_string(), |n| n.to_string()),
            "product-id" => (if self.product_id { "auto" } else { "off" }).to_string(),
            "memory-class" => match self.memory_class {
                MemoryClass::Off => "off".to_string(),
                MemoryClass::Auto => "auto".to_string(),
                MemoryClass::Fixed(n) => n.to_string(),
            },
            "brightness-hold-off" => on(self.brightness_hold_off),
            "clocks-top" => (if self.clocks_top_oneui { "oneui" } else { "hardware" }).to_string(),
            "haptic-min-intensity" => self.haptic_min_intensity.to_string(),
            "cpu-ui-hold-ms" => self.cpu_ui_hold_ms.to_string(),
            "frame-gap-probe" => on(self.frame_gap_probe),
            "vm-backend" => self.vm_backend.as_str().to_string(),
            "gunyah-mem-mib" => self.gunyah_mem_mib.to_string(),
            "gunyah-vcpus" => self.gunyah_vcpus.to_string(),
            "gunyah-crosvm" => self.gunyah_crosvm.clone(),
            "gunyah-force" => on(self.gunyah_force),
            "identity-production-fuses" => self.identity_production_fuses.as_str().to_string(),
            _ => return None,
        })
    }

    /// The switches line (docs/switches.md), once at the start: every switch's value, and which are not at their
    /// default (main's behaviour). The switches, their order and their defaults are the catalog's
    /// (oneios_switches::SWITCHES, which oneios-tool's `switches` and the OneOS app's Switches screen read too). Kernel
    /// switches are boot-args: their value as boot-args gives it, else the kernel's (the catalog's default).
    pub fn switches_line(&self) -> String {
        let arg = |name: &str, default: &str| -> String {
            let key = format!("{name}=");
            self.boot_args
                .split_whitespace()
                .filter_map(|w| w.strip_prefix(key.as_str()))
                .next_back()
                .map_or(default.to_string(), str::to_string)
        };
        let all: Vec<(&str, String, &str)> = oneios_switches::SWITCHES
            .iter()
            .filter(|s| s.line)
            .map(|s| {
                let value = match s.place {
                    oneios_switches::Place::BootArg => arg(s.name, s.default),
                    oneios_switches::Place::Conf => self.switch_value(s.name).unwrap_or_else(|| "?".to_string()),
                };
                (s.name, value, s.default)
            })
            .collect();
        let changed: Vec<&str> = all.iter().filter(|(_, v, d)| v != d).map(|(k, _, _)| *k).collect();
        let words: Vec<String> = all.iter().map(|(k, v, _)| format!("{k}={v}")).collect();
        format!(
            "switches: {} (docs/switches.md); {}",
            words.join(" "),
            if changed.is_empty() {
                "all at their defaults".to_string()
            } else {
                format!("not at the default: {}", changed.join(" "))
            }
        )
    }

    /// ram_fit's terms from this configuration.
    pub fn fit_terms(&self) -> FitTerms {
        FitTerms {
            reserve: self.ram_session_reserve,
            gpu: self.ram_gpu_reserve,
            tasks: self.ram_tasks,
            task_cost: self.ram_task_cost,
            // Without the trim every task keeps its host mappings: all of them at ram-task-cost.
            awake: if self.task_trim && self.tasks { self.ram_tasks_awake } else { u32::MAX },
            idle_cost: self.ram_task_idle_cost,
            hold_percent: self.ram_hold_percent,
            pagetable_percent: self.ram_pagetable_percent,
        }
    }
}

/// xh_ram_fit: the guest's RAM that fits beside what the session needs outside it (docs/booter.md 2.2, "What fits"):
/// the largest G with G + G * (hold + pagetable percent) / 100 + tasks * task_cost + gpu + reserve <= available
/// (MemAvailable at xnuhost's start, after the fork stopped One UI). Not rounded; 0 when nothing fits.
pub fn ram_fit(available: u64, t: &FitTerms) -> u64 {
    let fixed = t.fixed();
    if available <= fixed {
        return 0;
    }
    (available - fixed) * 100 / (100 + t.percent()) // MemAvailable < 2^57: no overflow
}

// ---- the host's pressure (docs/booter.md 2.2, "The host's pressure") -------------------------------------------------
/// What the pressure watch says (Pressure::step).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum PressureNote {
    /// An event starts: MemAvailable is under the headroom (`short`), the host swaps in at PRESSURE_SWAP_IN or more
    /// (`swapping`), or both. The caller writes the line with the host's biggest users.
    Start { short: bool, swapping: bool },
    /// It is over (PRESSURE_CALM_S calm): how long it lasted, the lowest MemAvailable and the swap-ins in all, bytes.
    Over { seconds: u64, lowest: u64, swapped_in: u64 },
}

/// The pressure watch's state: one line when an event starts and one when it is over, never one per look.
#[derive(Debug, Default, Clone)]
pub struct Pressure {
    since: Option<u64>,
    calm_since: Option<u64>,
    lowest: u64,
    swapped_in: u64,
}

impl Pressure {
    /// One look at `now` (seconds): MemAvailable, the host's swap-ins in bytes a second over the last `seconds`, and
    /// the headroom (ram-session-reserve).
    pub fn step(&mut self, now: u64, available: u64, swap_in: u64, seconds: u64, reserve: u64) -> Option<PressureNote> {
        let short = available < reserve;
        let swapping = swap_in >= PRESSURE_SWAP_IN;
        let Some(start) = self.since else {
            if !short && !swapping {
                return None;
            }
            *self = Pressure { since: Some(now), calm_since: None, lowest: available, swapped_in: swap_in * seconds };
            return Some(PressureNote::Start { short, swapping });
        };
        self.lowest = self.lowest.min(available);
        self.swapped_in += swap_in * seconds;
        if available < reserve + PRESSURE_CALM_MARGIN || swap_in >= PRESSURE_SWAP_IN / 4 {
            self.calm_since = None;
            return None;
        }
        let calm = *self.calm_since.get_or_insert(now);
        if now - calm < PRESSURE_CALM_S {
            return None;
        }
        let note = PressureNote::Over { seconds: now - start, lowest: self.lowest, swapped_in: self.swapped_in };
        *self = Pressure::default();
        Some(note)
    }

    pub fn active(&self) -> bool {
        self.since.is_some()
    }
}

/// Next state of the task-trim pressure mode (docs/booter.md 2.2, "The trim"): turns on when host MemAvailable falls
/// under `reserve + TRIM_PRESSURE_MARGIN`, and stays on until MemAvailable recovers to at least `PRESSURE_CALM_MARGIN`
/// (128 MiB) above that threshold so it does not flap at the boundary.
pub fn trim_pressure_step(was_pressed: bool, available: u64, reserve: u64) -> bool {
    let near = reserve + TRIM_PRESSURE_MARGIN;
    available < if was_pressed { near + PRESSURE_CALM_MARGIN } else { near }
}

/// Log phrasing for the task-trim pressure threshold (`reserve` included when known at runtime).
pub fn trim_pressure_limit_text(reserve: Option<u64>) -> String {
    match (TRIM_PRESSURE_MARGIN, reserve) {
        (0, Some(r)) => format!("under the headroom ({} MiB)", r >> 20),
        (0, None) => "under the headroom".to_owned(),
        (m, _) => format!("under the headroom and {} MiB", m >> 20),
    }
}

/// The host's /proc/meminfo figures the pressure line splits (bytes).
#[derive(Debug, Default, Clone, Copy, PartialEq, Eq)]
pub struct HostMemory {
    pub total: u64,
    pub free: u64,
    pub cached: u64,
    pub shmem: u64,
    pub anon: u64,
    pub page_tables: u64,
    pub slab_unreclaimable: u64,
    pub slab_reclaimable: u64,
    pub kernel_stack: u64,
}

/// The keys of HostMemory, in its order, for one proc_values read (MemAvailable and the swap read beside them).
pub const HOST_MEMORY_KEYS: [&str; 12] = [
    "MemTotal",
    "MemFree",
    "Cached",
    "Shmem",
    "AnonPages",
    "PageTables",
    "SUnreclaim",
    "SReclaimable",
    "KernelStack",
    "MemAvailable",
    "SwapTotal",
    "SwapFree",
];

impl HostMemory {
    /// From HOST_MEMORY_KEYS' values (None counts 0).
    pub fn from_values(v: &[Option<u64>]) -> HostMemory {
        let g = |i: usize| v.get(i).copied().flatten().unwrap_or(0);
        HostMemory {
            total: g(0),
            free: g(1),
            cached: g(2),
            shmem: g(3),
            anon: g(4),
            page_tables: g(5),
            slab_unreclaimable: g(6),
            slab_reclaimable: g(7),
            kernel_stack: g(8),
        }
    }
}

/// The host's memory by user, largest first, none of 0 bytes: the guest's RAM in the host's RAM (`guest`), the page
/// tables, the kernel's unreclaimable slab (the iOS tasks' VMAs among it) and stacks, the processes' anonymous memory,
/// the page cache, other shmem, the reclaimable slab, zram's pool (`zram`, 0 unknown), KGSL's own (`kgsl`), and the
/// rest that /proc/meminfo does not name (drivers' pages, dma-bufs, vmalloc). The guest's RAM is shmem: it is taken out
/// of Shmem and Cached.
pub fn host_users(m: &HostMemory, guest: u64, kgsl: u64, zram: u64) -> Vec<(&'static str, u64)> {
    let other_shmem = m.shmem.saturating_sub(guest);
    let file = m.cached.saturating_sub(m.shmem);
    let mut users = vec![
        ("the guest's RAM", guest),
        ("page tables", m.page_tables),
        ("unreclaimable slab", m.slab_unreclaimable),
        ("kernel stacks", m.kernel_stack),
        ("anonymous", m.anon),
        ("page cache", file),
        ("other shmem", other_shmem),
        ("reclaimable slab", m.slab_reclaimable),
        ("zram's pool", zram),
        ("KGSL's own", kgsl),
    ];
    let named: u64 = users.iter().map(|u| u.1).sum();
    users.push(("the rest", m.total.saturating_sub(m.free).saturating_sub(named)));
    users.retain(|u| u.1 != 0);
    users.sort_by_key(|u| std::cmp::Reverse(u.1));
    users
}

/// "the guest's RAM 5632, page tables 788, ..." in MiB.
pub fn host_users_text(users: &[(&str, u64)]) -> String {
    users.iter().map(|(name, b)| format!("{name} {}", b >> 20)).collect::<Vec<_>>().join(", ")
}

/// What changed between two looks of host_users (and the free RAM, `free`), largest change first, changes of 1 MiB or
/// more, in MiB with their sign: "free -5900, the guest's RAM +5632, page cache -290, ..." (the hold line, memory.rs).
pub fn host_change_text(before: &[(&str, u64)], free_before: u64, after: &[(&str, u64)], free_after: u64) -> String {
    let get = |l: &[(&str, u64)], name: &str| l.iter().find(|u| u.0 == name).map_or(0, |u| u.1) as i64;
    let mut names: Vec<&str> = before.iter().chain(after).map(|u| u.0).collect();
    names.sort_unstable();
    names.dedup();
    let mut d: Vec<(&str, i64)> = names.into_iter().map(|n| (n, get(after, n) - get(before, n))).collect();
    d.push(("free", free_after as i64 - free_before as i64));
    d.retain(|x| x.1.unsigned_abs() >= 1 << 20);
    d.sort_by_key(|x| std::cmp::Reverse(x.1.unsigned_abs()));
    d.iter().map(|(n, b)| format!("{n} {:+}", b / (1 << 20))).collect::<Vec<_>>().join(", ")
}

/// xh_ram_fit_auto, ram=auto: ram_auto and, unless `fit` is None (ram-fit=0), no more than `fit`, in 256 MiB steps; 0
/// under 1 GiB. The bound says which of the three decided (None with 0).
pub fn ram_fit_auto(total: u64, percent: u32, floor: u64, fit: Option<u64>) -> (u64, Option<RamBound>) {
    let mut ram = ram_auto(total, percent, floor);
    let (share, left) = share_and_left(total, percent, floor);
    let mut why = if share <= left { RamBound::Share } else { RamBound::Floor };
    if let Some(fit) = fit.filter(|_| ram != 0) {
        // No more than the host can hold beside what the session needs outside the guest (ram_fit): nothing to swap.
        let fits = fit & !(STEP_256M - 1);
        if fits < ram {
            ram = fits;
            why = RamBound::Available;
        }
        if ram < GIB {
            ram = 0;
        }
    }
    (ram, (ram != 0).then_some(why))
}

/// xh_swap_note: the host swaps the guest's RAM: say so once past 64 MiB, then at each further 256 MiB. `next` (0 at
/// the start) is the level the next line waits for; true when a line is due now.
pub fn swap_note(swapped: u64, next: &mut u64) -> bool {
    if *next == 0 {
        *next = SWAP_NOTE_FIRST;
    }
    if swapped <= *next {
        return false;
    }
    // Said once over 64 MiB, then again at each further 256 MiB: the next level is the first one at or above it.
    *next = SWAP_NOTE_FIRST + (swapped - SWAP_NOTE_FIRST).div_ceil(SWAP_NOTE_STEP) * SWAP_NOTE_STEP;
    true
}

/// xh_meminfo: MemTotal and MemAvailable of a /proc/meminfo file, in bytes; None when the file has not both (or a
/// MemTotal of 0).
pub fn meminfo(path: impl AsRef<Path>) -> Option<(u64, u64)> {
    match proc_values(path, &["MemTotal", "MemAvailable"])[..] {
        [Some(total), Some(available)] if total != 0 => Some((total, available)),
        _ => None,
    }
}

/// The boot arguments for a kernel without hosted patch 0130, whose command line holds `size` bytes with its NUL
/// (1024): when `args` is too long, labels are dropped from the end of its last `oneios-disable-jobs-add=` list (the
/// part that grows: a host row's extra jobs, such as the S25 Ultra's biomed and modelcatalogd, are its last), and the
/// word itself once it is empty; the guest then runs those jobs, as it did before. Returns the labels dropped; Err when
/// the line still does not fit (the session must not boot with a cut line).
pub fn fit_old_kernel(args: &mut String, size: usize) -> Result<Vec<String>, NoRoom> {
    const ADD: &str = "oneios-disable-jobs-add=";
    let mut dropped = Vec::new();
    if args.len() < size {
        return Ok(dropped);
    }
    let mut list: Vec<String> = args.split(' ').map(str::to_string).collect();
    if let Some(at) = list.iter().rposition(|w| w.starts_with(ADD)) {
        let mut labels: Vec<String> = list[at][ADD.len()..].split(',').map(str::to_string).collect();
        let mut len = args.len();
        while len >= size {
            let Some(label) = labels.pop() else { break };
            // the label and its comma; the last one takes the word and its space with it
            len -=
                if labels.is_empty() { ADD.len() + label.len() + usize::from(list.len() > 1) } else { label.len() + 1 };
            dropped.push(label);
        }
        if labels.is_empty() {
            list.remove(at);
        } else {
            list[at] = format!("{ADD}{}", labels.join(","));
        }
        *args = list.join(" ");
    }
    dropped.reverse();
    if args.len() >= size {
        return Err(NoRoom);
    }
    Ok(dropped)
}

#[cfg(test)]
mod tests;

#[cfg(test)]
mod tests_xiaomi_mi_a3 {
    use super::*;

    #[test]
    fn xiaomi_mi_a3_turnip_noconform_boot_arg() {
        let dir = std::env::temp_dir().join(format!("xnuhost-config-{}-mia3-tu-debug", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        let image = dir.join("image");
        let root = dir.join("root");
        fs::create_dir_all(&image).unwrap();
        fs::create_dir_all(&root).unwrap();
        for f in ["kernel.kc", "os.img", "systemos.img", "data.seed"] {
            fs::write(image.join(f), "x").unwrap();
        }
        let img = image.to_string_lossy().into_owned();
        let root_arg = format!("host-root={}", root.display());

        let finish = |extra: &[&str]| -> Config {
            let mut argv: Vec<String> = vec![
                "xnuhost".into(),
                "--image".into(),
                img.clone(),
                "--ram".into(),
                "4G".into(),
                "--set".into(),
                root_arg.clone(),
            ];
            argv.extend(extra.iter().map(|s| (*s).to_owned()));
            let mut c = Config::new();
            c.args_with_env(&argv, |_| None).unwrap();
            c.finish_with(&|| false).unwrap();
            c
        };

        let mi_a3_defaults = [
            "sheng-tu-debug=nocb,noconform",
            "oneios-bb-block-mib=4",
            "oneios-bb-reserve-ms=5000",
            "oneios-bb-bo-cache-mb=16",
        ];
        let mi_a3_keys = ["sheng-tu-debug", "oneios-bb-block-mib", "oneios-bb-reserve-ms", "oneios-bb-bo-cache-mb"];

        // 1. xiaomi-mi-a3 with default gpu=auto adds all 4 Mi A3 3D boot-args.
        let c = finish(&["--host-device", "xiaomi-mi-a3"]);
        assert_eq!(c.host.map(|h| h.0.name), Some("xiaomi-mi-a3"));
        assert_eq!(c.gpu, Gpu::Auto);
        for want in mi_a3_defaults {
            assert!(words(&c.boot_args).any(|w| w == want), "missing {want} in {}", c.boot_args);
        }

        // 2. xiaomi-mi-a3 with explicit gpu=3d also adds all 4 Mi A3 3D boot-args.
        let c = finish(&["--host-device", "xiaomi-mi-a3", "--gpu", "3d"]);
        for want in mi_a3_defaults {
            assert!(words(&c.boot_args).any(|w| w == want), "missing {want} in {}", c.boot_args);
        }

        // 3. xiaomi-mi-a3 with gpu=2d adds none of the 4 Mi A3 3D boot-args.
        let c = finish(&["--host-device", "xiaomi-mi-a3", "--gpu", "2d"]);
        for key in mi_a3_keys {
            assert!(!boot_arg_named(&c.boot_args, key), "unexpected {key} in {}", c.boot_args);
        }

        // 4. Explicit overrides via --boot-args win individually (unoverridden defaults still added).
        let c = finish(&[
            "--host-device",
            "xiaomi-mi-a3",
            "--boot-args",
            "debug=0x14e sheng-tu-debug=sysmem oneios-bb-block-mib=8",
        ]);
        assert!(words(&c.boot_args).any(|w| w == "sheng-tu-debug=sysmem"), "{}", c.boot_args);
        assert!(!c.boot_args.contains("sheng-tu-debug=nocb,noconform"), "{}", c.boot_args);
        assert!(words(&c.boot_args).any(|w| w == "oneios-bb-block-mib=8"), "{}", c.boot_args);
        assert!(!c.boot_args.contains("oneios-bb-block-mib=4"), "{}", c.boot_args);
        assert!(words(&c.boot_args).any(|w| w == "oneios-bb-reserve-ms=5000"), "{}", c.boot_args);
        assert!(words(&c.boot_args).any(|w| w == "oneios-bb-bo-cache-mb=16"), "{}", c.boot_args);

        // 5. Explicit overrides via --set boot-args-add= win.
        let c = finish(&[
            "--host-device",
            "xiaomi-mi-a3",
            "--set",
            "boot-args-add=sheng-tu-debug=sysmem oneios-bb-reserve-ms=10000 oneios-bb-bo-cache-mb=32",
        ]);
        assert!(words(&c.boot_args).any(|w| w == "sheng-tu-debug=sysmem"), "{}", c.boot_args);
        assert!(!c.boot_args.contains("sheng-tu-debug=nocb,noconform"), "{}", c.boot_args);
        assert!(words(&c.boot_args).any(|w| w == "oneios-bb-block-mib=4"), "{}", c.boot_args);
        assert!(words(&c.boot_args).any(|w| w == "oneios-bb-reserve-ms=10000"), "{}", c.boot_args);
        assert!(!c.boot_args.contains("oneios-bb-reserve-ms=5000"), "{}", c.boot_args);
        assert!(words(&c.boot_args).any(|w| w == "oneios-bb-bo-cache-mb=32"), "{}", c.boot_args);
        assert!(!c.boot_args.contains("oneios-bb-bo-cache-mb=16"), "{}", c.boot_args);

        // 6. Explicit overrides via image xnuhost.conf boot-args-add= win.
        fs::write(image.join("xnuhost.conf"), "boot-args-add=sheng-tu-debug=noconform oneios-bb-bo-cache-mb=24\n")
            .unwrap();
        let c = finish(&["--host-device", "xiaomi-mi-a3"]);
        assert!(words(&c.boot_args).any(|w| w == "sheng-tu-debug=noconform"), "{}", c.boot_args);
        assert!(!c.boot_args.contains("sheng-tu-debug=nocb,noconform"), "{}", c.boot_args);
        assert!(words(&c.boot_args).any(|w| w == "oneios-bb-bo-cache-mb=24"), "{}", c.boot_args);
        assert!(!c.boot_args.contains("oneios-bb-bo-cache-mb=16"), "{}", c.boot_args);
        assert!(words(&c.boot_args).any(|w| w == "oneios-bb-block-mib=4"), "{}", c.boot_args);
        assert!(words(&c.boot_args).any(|w| w == "oneios-bb-reserve-ms=5000"), "{}", c.boot_args);
        fs::remove_file(image.join("xnuhost.conf")).unwrap();

        // 7. Galaxy S24 Ultra does not get any of the 4 Mi A3 boot-args.
        for extra in
            [&["--host-device", "galaxy-s24-ultra"][..], &["--host-device", "galaxy-s24-ultra", "--gpu", "3d"][..]]
        {
            let c = finish(extra);
            assert_eq!(c.host.map(|h| h.0.name), Some("galaxy-s24-ultra"));
            for key in mi_a3_keys {
                assert!(!boot_arg_named(&c.boot_args, key), "unexpected {key} on s24-ultra: {}", c.boot_args);
            }
        }

        let _ = fs::remove_dir_all(&dir);
    }

    /// The Mi A3's CPU class mask (hosted 0115) and motion rate: on that phone only, whatever gpu=, and an explicit
    /// value wins; the S24 Ultra's boot arguments and sensors-hz stay as they were.
    #[test]
    fn xiaomi_mi_a3_cpufreq_classes_and_sensors_hz() {
        let dir = std::env::temp_dir().join(format!("xnuhost-config-{}-mia3-cpufreq", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        let image = dir.join("image");
        let root = dir.join("root");
        fs::create_dir_all(&image).unwrap();
        fs::create_dir_all(&root).unwrap();
        for f in ["kernel.kc", "os.img", "systemos.img", "data.seed"] {
            fs::write(image.join(f), "x").unwrap();
        }
        let img = image.to_string_lossy().into_owned();
        let root_arg = format!("host-root={}", root.display());
        let finish = |extra: &[&str]| -> Config {
            let mut argv: Vec<String> = vec![
                "xnuhost".into(),
                "--image".into(),
                img.clone(),
                "--ram".into(),
                "4G".into(),
                "--set".into(),
                root_arg.clone(),
            ];
            argv.extend(extra.iter().map(|s| (*s).to_owned()));
            let mut c = Config::new();
            c.args_with_env(&argv, |_| None).unwrap();
            c.finish_with(&|| false).unwrap();
            c
        };
        let classes = |c: &Config| words(&c.boot_args).filter(|w| w.starts_with("oneios-cpufreq-classes=")).count();

        for gpu in ["auto", "2d", "3d"] {
            let c = finish(&["--host-device", "xiaomi-mi-a3", "--gpu", gpu]);
            assert!(words(&c.boot_args).any(|w| w == MI_A3_CPUFREQ_CLASSES), "gpu={gpu}: {}", c.boot_args);
            assert_eq!(classes(&c), 1, "{}", c.boot_args);
            assert_eq!(c.sensors_hz, 25, "gpu={gpu}");
            assert!(c.host_line.contains("sensors-hz=25"), "{}", c.host_line);
        }
        // an explicit mask and rate win
        let c = finish(&[
            "--host-device",
            "xiaomi-mi-a3",
            "--set",
            "boot-args-add=oneios-cpufreq-classes=0x188",
            "--set",
            "sensors-hz=50",
        ]);
        assert!(words(&c.boot_args).any(|w| w == "oneios-cpufreq-classes=0x188"), "{}", c.boot_args);
        assert_eq!(classes(&c), 1, "{}", c.boot_args);
        assert_eq!(c.sensors_hz, 50);
        assert!(c.host_line.contains("sensors-hz=25 not taken"), "{}", c.host_line);
        // the image set's sensors-hz wins over the phone's row
        fs::write(image.join("xnuhost.conf"), "sensors-hz=40\n").unwrap();
        assert_eq!(finish(&["--host-device", "xiaomi-mi-a3"]).sensors_hz, 40);
        fs::remove_file(image.join("xnuhost.conf")).unwrap();
        // the S24 Ultra: uses its own Boot 15k/15l defaults (0x3c8, sensors-hz=20), and explicit overrides still win.
        let c = finish(&["--host-device", "galaxy-s24-ultra"]);
        assert_eq!(classes(&c), 1, "{}", c.boot_args);
        assert!(words(&c.boot_args).any(|w| w == "oneios-cpufreq-classes=0x3c8"), "{}", c.boot_args);
        assert_eq!(c.sensors_hz, 20);
        let c = finish(&[
            "--host-device",
            "galaxy-s24-ultra",
            "--set",
            "boot-args-add=oneios-cpufreq-classes=0x188",
            "--set",
            "sensors-hz=50",
        ]);
        assert_eq!(classes(&c), 1, "{}", c.boot_args);
        assert!(words(&c.boot_args).any(|w| w == "oneios-cpufreq-classes=0x188"), "{}", c.boot_args);
        assert_eq!(c.sensors_hz, 50);

        let _ = fs::remove_dir_all(&dir);
    }
}
