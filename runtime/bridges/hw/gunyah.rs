// SPDX-License-Identifier: MIT
//! Read-only Gunyah / hypervisor readiness probe (clean-room MIT).
//!
//! Inspects named host paths under an optional `host_root` (for deterministic host testing), never writes to any
//! device node or sysfs file, uses zero `unsafe`, and enforces the locked-bootloader / Samsung SM8650 guardrail so
//! Galaxy S24 Ultra sessions stay on `xnuhost` instead of failing with `VM_AUTH_IMAGE` error 6.

use super::host_device::{host_choose, host_describe, HostDevice, HostFacts};
use std::fs::{self, OpenOptions};
use std::io::{BufRead, BufReader};
use std::os::unix::fs::PermissionsExt;
use std::path::Path;
use xh_core::fs as xfs;
use xh_core::parse;

/// Minimum contiguous 2 MiB hugepage pool (in MiB) required to launch a Gunyah iOS guest.
pub const MIN_HUGEPAGE_MIB: u64 = 2048;

/// Clear refusal explanation for locked-bootloader Samsung/Qualcomm firmware.
pub const LOCKED_FIRMWARE_MSG: &str =
    "Locked-bootloader Samsung/Qualcomm firmware refuses unsigned QTVM images with VM_AUTH_IMAGE error 6; use xnuhost";

/// Options controlling what host paths and properties the probe reads.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct ProbeOptions {
    /// `ONEIOS_HOST_DEVICE` (`auto`, `none`, or a known host-table name).
    pub host_device: String,
    /// `ONEIOS_HOST_PROPS` (optional `getprop` or `build.prop` dump file).
    pub host_props: String,
    /// `ONEIOS_HOST_ROOT` (`""` for `/`, or a synthetic root directory for tests).
    pub host_root: String,
    /// Optional runtime directory checked first for `<runtime>/bin/crosvm`.
    pub runtime_dir: String,
}

impl ProbeOptions {
    /// Builds options from the standard `ONEIOS_*` environment variables.
    pub fn from_env() -> Self {
        let var = |name: &str| std::env::var(name).unwrap_or_default();
        ProbeOptions {
            host_device: var("ONEIOS_HOST_DEVICE"),
            host_props: var("ONEIOS_HOST_PROPS"),
            host_root: var("ONEIOS_HOST_ROOT"),
            runtime_dir: var("ONEIOS_RUNTIME"),
        }
    }
}

/// Overall host readiness classification for opt-in native EL1 (`crosvm`) execution.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum GunyahVerdict {
    Ready,
    BlockedLockedFirmware,
    NeedsModules,
    NeedsCrosvm,
    LowHugepages,
    Unavailable,
}

impl GunyahVerdict {
    pub fn as_str(self) -> &'static str {
        match self {
            GunyahVerdict::Ready => "ready",
            GunyahVerdict::BlockedLockedFirmware => "blocked_locked_firmware",
            GunyahVerdict::NeedsModules => "needs_modules",
            GunyahVerdict::NeedsCrosvm => "needs_crosvm",
            GunyahVerdict::LowHugepages => "low_hugepages",
            GunyahVerdict::Unavailable => "unavailable",
        }
    }
}

/// Selected hypervisor backend for native EL1 XNU execution.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum HypervisorKind {
    /// Generic Linux/Android KVM (`/dev/kvm`) — primary path for unlocked Android (Pixel/Tensor, Exynos, MediaTek) and mainline Linux.
    Kvm,
    /// Qualcomm/Samsung Snapdragon Gunyah (`/dev/gunyah`) — workaround when `/dev/kvm` is absent.
    Gunyah,
    /// No usable hardware hypervisor present; fall back to hosted `xnuhost`.
    #[default]
    None,
}

impl HypervisorKind {
    pub fn name(self) -> &'static str {
        match self {
            HypervisorKind::Kvm => "kvm",
            HypervisorKind::Gunyah => "gunyah",
            HypervisorKind::None => "none",
        }
    }
}

/// Gunyah kernel driver family inferred from `/proc/version`.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum GunyahDriverFamily {
    /// Downstream Qualcomm `gh_*` drivers (GKI 6.1 and older, requiring `gunyah_kvcalloc` on 6.1).
    DownstreamGh,
    /// Upstreamed `gunyah_*` driver family (GKI 6.6, 6.12+).
    UpstreamGunyah,
    /// Kernel version could not be parsed.
    #[default]
    Unknown,
}

impl GunyahDriverFamily {
    pub fn as_str(self) -> &'static str {
        match self {
            GunyahDriverFamily::DownstreamGh => "downstream_gh",
            GunyahDriverFamily::UpstreamGunyah => "upstream_gunyah",
            GunyahDriverFamily::Unknown => "unknown",
        }
    }
}

/// Read-only presence and open-mode status of one named device node.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct DeviceNode {
    pub path: String,
    pub present: bool,
    pub readable: bool,
    pub writable: bool,
}

/// Hypervisor and memory-sharing device nodes probed under `/dev`.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct DeviceNodes {
    pub gunyah: DeviceNode,
    pub gunyah_share: DeviceNode,
    pub gh_unmovable: DeviceNode,
    pub udmabuf: DeviceNode,
    pub kvm: DeviceNode,
}

/// Read-only `/sys/module/udmabuf/parameters/*` limits.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct UdmabufParams {
    pub size_limit_mb: Option<u64>,
    pub list_limit: Option<u64>,
}

/// Kernel version and GKI driver family parsed from `/proc/version`.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct KernelInfo {
    pub raw: String,
    pub major: Option<u32>,
    pub minor: Option<u32>,
    pub patch: Option<u32>,
    pub driver_family: GunyahDriverFamily,
}

/// Presence of Gunyah-related kernel modules parsed from `/proc/modules`.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct ModuleStatus {
    pub proc_modules_readable: bool,
    pub gunyah_loader: bool,
    pub gh_rm_drv: bool,
    pub gunyah_host_share: bool,
    pub gunyah_kvcalloc: bool,
    pub gh_unmovable: bool,
    pub udmabuf: bool,
    pub msm_kgsl: bool,
}

/// Contiguous 2 MiB hugepage availability from `/proc/buddyinfo` and `/proc/meminfo`.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct MemoryInfo {
    pub buddyinfo_readable: bool,
    pub meminfo_readable: bool,
    /// Free order-9 blocks (2 MiB each) across all zones.
    pub order9_blocks: u64,
    /// Free order-10 blocks (4 MiB = 2 x 2 MiB each) across all zones.
    pub order10_blocks: u64,
    /// Total 2 MiB-equivalent contiguous blocks from `/proc/buddyinfo` (order 9, order 10, and higher).
    pub buddy_2m_pages: u64,
    /// `MemTotal` in MiB from `/proc/meminfo`.
    pub mem_total_mib: u64,
    /// `MemAvailable` in MiB from `/proc/meminfo`.
    pub mem_available_mib: u64,
    /// `HugePages_Free` count from `/proc/meminfo`.
    pub hugepages_free: u64,
    /// `Hugepagesize` in KiB from `/proc/meminfo` (2048 when unspecified).
    pub hugepagesize_kib: u64,
    /// Total usable 2 MiB-equivalent hugepage capacity in MiB (`buddy_2m_pages` + `HugePages_Free`).
    pub total_2m_mib: u64,
}

/// `crosvm` discovery across the named candidate paths.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct CrosvmInfo {
    pub path: Option<String>,
    pub executable: bool,
    pub checked_paths: Vec<String>,
}

/// Bootloader lock and hardware chip properties read for the S24 Ultra / locked-firmware guardrail.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct BootProps {
    pub verified_boot_state: String,
    pub flash_locked: String,
    pub hardware_chipname: String,
}

/// Complete read-only hypervisor readiness probe result (KVM primary, Gunyah fallback).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct GunyahProbe {
    pub verdict: GunyahVerdict,
    pub selected_hypervisor: HypervisorKind,
    pub reason: String,
    pub host_name: Option<String>,
    pub host_why: String,
    pub host_facts: HostFacts,
    pub boot_props: BootProps,
    pub locked_bootloader: bool,
    pub samsung_sm8650: bool,
    pub kernel: KernelInfo,
    pub devices: DeviceNodes,
    pub udmabuf: UdmabufParams,
    pub modules: ModuleStatus,
    pub missing_modules: Vec<String>,
    pub memory: MemoryInfo,
    pub crosvm: CrosvmInfo,
}

/// Joins a logical root-anchored path (like `/dev/gunyah`) onto `host_root` (`""` -> `/dev/gunyah`).
fn rooted(host_root: &str, logical: &str) -> String {
    if host_root.is_empty() {
        logical.to_owned()
    } else {
        format!("{}{}", host_root.trim_end_matches('/'), logical)
    }
}

/// Probes a single named device node strictly read-only (never creates or truncates).
fn probe_device(host_root: &str, logical: &str) -> DeviceNode {
    let full = rooted(host_root, logical);
    if fs::metadata(&full).is_err() {
        return DeviceNode { path: logical.to_owned(), present: false, readable: false, writable: false };
    }
    let readable = OpenOptions::new().read(true).open(&full).is_ok();
    let writable = OpenOptions::new().write(true).open(&full).is_ok();
    DeviceNode { path: logical.to_owned(), present: true, readable, writable }
}

/// Parses `/proc/version` for `Linux version X.Y[.Z]` and classifies the GKI Gunyah driver family.
pub fn parse_kernel_version(raw: &str) -> KernelInfo {
    let trimmed = raw.trim().to_owned();
    let version_token =
        trimmed.strip_prefix("Linux version ").and_then(|rest| rest.split_whitespace().next()).unwrap_or_default();
    let mut parts = version_token.split('.');
    let major = parts.next().and_then(|s| parse::leading_u64(s, 10)).map(|(v, _)| v as u32);
    let minor = parts.next().and_then(|s| parse::leading_u64(s, 10)).map(|(v, _)| v as u32);
    let patch = parts.next().and_then(|s| parse::leading_u64(s, 10)).map(|(v, _)| v as u32);
    let driver_family = match (major, minor) {
        (Some(maj), Some(min)) if maj > 6 || (maj == 6 && min >= 6) => GunyahDriverFamily::UpstreamGunyah,
        (Some(_), Some(_)) => GunyahDriverFamily::DownstreamGh,
        _ => GunyahDriverFamily::Unknown,
    };
    KernelInfo { raw: trimmed, major, minor, patch, driver_family }
}

/// Parses `/proc/modules` lines (first whitespace-separated column is the module name).
pub fn parse_proc_modules(text: &str) -> ModuleStatus {
    let mut st = ModuleStatus { proc_modules_readable: true, ..ModuleStatus::default() };
    for line in text.lines() {
        let Some(name) = line.split_whitespace().next() else {
            continue;
        };
        match name {
            "gunyah_loader" => st.gunyah_loader = true,
            "gh_rm_drv" => st.gh_rm_drv = true,
            "gunyah_host_share" => st.gunyah_host_share = true,
            "gunyah_kvcalloc" => st.gunyah_kvcalloc = true,
            "gh_unmovable" => st.gh_unmovable = true,
            "udmabuf" => st.udmabuf = true,
            "msm_kgsl" => st.msm_kgsl = true,
            _ => {}
        }
    }
    st
}

/// Parses `/proc/buddyinfo` for order-9 (2 MiB) and order-10 (4 MiB = 2 x 2 MiB) contiguous blocks across zones.
pub fn parse_buddyinfo(text: &str) -> (u64, u64, u64) {
    let (mut order9, mut order10, mut total_2m) = (0u64, 0u64, 0u64);
    for line in text.lines() {
        let Some((_, after_zone)) = line.split_once("zone") else {
            continue;
        };
        let mut tokens = after_zone.split_whitespace();
        // First token after `zone` is the zone name (e.g. DMA, DMA32, Normal, Movable).
        if tokens.next().is_none() {
            continue;
        }
        for (order, tok) in tokens.enumerate() {
            let Ok(count) = tok.parse::<u64>() else {
                continue;
            };
            if order == 9 {
                order9 = order9.saturating_add(count);
                total_2m = total_2m.saturating_add(count);
            } else if order == 10 {
                order10 = order10.saturating_add(count);
                total_2m = total_2m.saturating_add(count.saturating_mul(2));
            } else if order > 10 && order < 24 {
                let mult = 1u64 << (order - 9);
                total_2m = total_2m.saturating_add(count.saturating_mul(mult));
            }
        }
    }
    (order9, order10, total_2m)
}

fn read_memory_info(host_root: &str) -> MemoryInfo {
    let mut mem = MemoryInfo { hugepagesize_kib: 2048, ..MemoryInfo::default() };
    if let Ok(bytes) = xfs::read_bytes(rooted(host_root, "/proc/buddyinfo"), 1 << 20) {
        let text = String::from_utf8_lossy(&bytes);
        let (o9, o10, pages_2m) = parse_buddyinfo(&text);
        mem.buddyinfo_readable = true;
        mem.order9_blocks = o9;
        mem.order10_blocks = o10;
        mem.buddy_2m_pages = pages_2m;
    }
    let meminfo_path = rooted(host_root, "/proc/meminfo");
    if let Ok(bytes) = xfs::read_bytes(&meminfo_path, 1 << 20) {
        let text = String::from_utf8_lossy(&bytes);
        let mut vals = [None; 4];
        xfs::proc_values_in(&text, &["MemTotal", "MemAvailable", "HugePages_Free", "Hugepagesize"], &mut vals);
        mem.meminfo_readable = true;
        mem.mem_total_mib = vals[0].unwrap_or(0) >> 20;
        mem.mem_available_mib = vals[1].unwrap_or(0) >> 20;
        mem.hugepages_free = vals[2].unwrap_or(0);
        if let Some(hp_bytes) = vals[3] {
            let kib = hp_bytes >> 10;
            if kib > 0 {
                mem.hugepagesize_kib = kib;
            }
        }
    }
    let hp_mib = mem.hugepages_free.saturating_mul(mem.hugepagesize_kib) / 1024;
    mem.total_2m_mib = mem.buddy_2m_pages.saturating_mul(2).saturating_add(hp_mib);
    mem
}

fn read_boot_props_from_file(props: &mut BootProps, path: &str) -> std::io::Result<()> {
    let file = fs::File::open(path)?;
    for line in BufReader::new(file).split(b'\n') {
        let line = String::from_utf8_lossy(&line?).into_owned();
        let pair = if let Some(rest) = line.strip_prefix('[') {
            rest.find(']').and_then(|end| {
                let key = &rest[..end];
                let after = &rest[end + 1..];
                let open = after.find('[')?;
                let close = after[open..].rfind(']')?;
                Some((key, &after[open + 1..open + close]))
            })
        } else if !line.starts_with('#') {
            line.split_once('=').map(|(k, v)| (k, v.split(['\r', '\n']).next().unwrap_or("")))
        } else {
            None
        };
        let Some((key, val)) = pair else { continue };
        let val = val.trim();
        match key {
            "ro.boot.verifiedbootstate" => props.verified_boot_state = val.to_owned(),
            "ro.boot.flash.locked" => props.flash_locked = val.to_owned(),
            "ro.hardware.chipname" => props.hardware_chipname = val.to_owned(),
            _ => {}
        }
    }
    Ok(())
}

fn fill_boot_props_from_cmdline(props: &mut BootProps, host_root: &str) {
    let Some(cmdline) = xfs::read_line(rooted(host_root, "/proc/cmdline")) else {
        return;
    };
    for tok in cmdline.split_whitespace() {
        let Some((key, val)) = tok.split_once('=') else {
            continue;
        };
        match key {
            "androidboot.verifiedbootstate" if props.verified_boot_state.is_empty() => {
                props.verified_boot_state = val.to_owned();
            }
            "androidboot.flash.locked" if props.flash_locked.is_empty() => {
                props.flash_locked = val.to_owned();
            }
            "androidboot.hardware.chipname" if props.hardware_chipname.is_empty() => {
                props.hardware_chipname = val.to_owned();
            }
            _ => {}
        }
    }
}

#[cfg(target_os = "android")]
fn read_android_getprop(name: &str) -> Option<String> {
    let out = std::process::Command::new("/system/bin/getprop").arg(name).output().ok()?;
    if !out.status.success() {
        return None;
    }
    let val = String::from_utf8_lossy(&out.stdout).trim().to_owned();
    (!val.is_empty()).then_some(val)
}

fn read_boot_props(opts: &ProbeOptions) -> BootProps {
    let mut props = BootProps::default();
    if !opts.host_props.is_empty() {
        let _ = read_boot_props_from_file(&mut props, &opts.host_props);
    }
    fill_boot_props_from_cmdline(&mut props, &opts.host_root);
    #[cfg(target_os = "android")]
    if opts.host_props.is_empty() && opts.host_root.is_empty() {
        if props.verified_boot_state.is_empty() {
            if let Some(v) = read_android_getprop("ro.boot.verifiedbootstate") {
                props.verified_boot_state = v;
            }
        }
        if props.flash_locked.is_empty() {
            if let Some(v) = read_android_getprop("ro.boot.flash.locked") {
                props.flash_locked = v;
            }
        }
        if props.hardware_chipname.is_empty() {
            if let Some(v) = read_android_getprop("ro.hardware.chipname") {
                props.hardware_chipname = v;
            }
        }
    }
    props
}

fn probe_crosvm(opts: &ProbeOptions) -> CrosvmInfo {
    let mut candidates: Vec<(String, String)> = Vec::new();
    if !opts.runtime_dir.is_empty() {
        let p = format!("{}/bin/crosvm", opts.runtime_dir.trim_end_matches('/'));
        candidates.push((p.clone(), p));
    }
    for logical in ["/data/local/tmp/crosvm_out/crosvm", "/apex/com.android.virt/bin/crosvm"] {
        candidates.push((logical.to_owned(), rooted(&opts.host_root, logical)));
    }
    let mut info = CrosvmInfo {
        path: None,
        executable: false,
        checked_paths: candidates.iter().map(|(label, _)| label.clone()).collect(),
    };
    for (label, full) in &candidates {
        let Ok(meta) = fs::metadata(full) else {
            continue;
        };
        if !meta.is_file() {
            continue;
        }
        let exec = meta.permissions().mode() & 0o111 != 0;
        if exec {
            info.path = Some(if opts.host_root.is_empty() { label.clone() } else { full.clone() });
            info.executable = true;
            break;
        }
        if info.path.is_none() {
            info.path = Some(if opts.host_root.is_empty() { label.clone() } else { full.clone() });
            info.executable = false;
        }
    }
    info
}

fn is_samsung_sm8650(facts: &HostFacts, boot: &BootProps, matched: Option<&HostDevice>) -> bool {
    let s24_model =
        facts.model.starts_with("SM-S928") || facts.model.starts_with("SM-S926") || facts.model.starts_with("SM-S921");
    if s24_model {
        return true;
    }
    let sm8650 = facts.soc_model.eq_ignore_ascii_case("SM8650")
        || facts.machine.eq_ignore_ascii_case("SM8650")
        || boot.hardware_chipname.eq_ignore_ascii_case("SM8650")
        || facts.platform.eq_ignore_ascii_case("pineapple");
    sm8650 && (facts.model.starts_with("SM-") || matched.is_some_and(|d| d.name == "galaxy-s24-ultra"))
}

fn missing_modules_for(kernel: &KernelInfo, modules: &ModuleStatus, devices: &DeviceNodes) -> Vec<String> {
    let mut missing = Vec::new();
    // GKI 6.1 requires the `gunyah_kvcalloc` kprobe workaround for contiguous allocation.
    if kernel.major == Some(6) && kernel.minor == Some(1) && !modules.gunyah_kvcalloc {
        missing.push("gunyah_kvcalloc".to_owned());
    }
    if !modules.gunyah_host_share && !devices.gunyah_share.present {
        missing.push("gunyah_host_share".to_owned());
    }
    if !modules.udmabuf && !devices.udmabuf.present {
        missing.push("udmabuf".to_owned());
    }
    missing
}

fn evaluate_gunyah(
    blocked_firmware: bool,
    kernel: &KernelInfo,
    devices: &DeviceNodes,
    missing_modules: &[String],
    memory: &MemoryInfo,
    crosvm: &CrosvmInfo,
) -> (GunyahVerdict, String) {
    if blocked_firmware {
        (GunyahVerdict::BlockedLockedFirmware, LOCKED_FIRMWARE_MSG.to_owned())
    } else if !devices.gunyah.present {
        (GunyahVerdict::Unavailable, "/dev/gunyah is not present on this host; use xnuhost".to_owned())
    } else if !(devices.gunyah.readable && devices.gunyah.writable) {
        (
            GunyahVerdict::Unavailable,
            "/dev/gunyah is present but lacks read/write permission; run as root or use xnuhost".to_owned(),
        )
    } else if !missing_modules.is_empty() {
        (
            GunyahVerdict::NeedsModules,
            format!(
                "missing required Gunyah kernel module(s) for {}: {}",
                kernel.driver_family.as_str(),
                missing_modules.join(", ")
            ),
        )
    } else if crosvm.path.is_none() || !crosvm.executable {
        (
            GunyahVerdict::NeedsCrosvm,
            format!("no executable crosvm binary found (checked: {})", crosvm.checked_paths.join(", ")),
        )
    } else if memory.total_2m_mib < MIN_HUGEPAGE_MIB {
        (
            GunyahVerdict::LowHugepages,
            format!(
                "contiguous 2 MiB hugepage pool is {} MiB (minimum {} MiB required)",
                memory.total_2m_mib, MIN_HUGEPAGE_MIB
            ),
        )
    } else {
        (
            GunyahVerdict::Ready,
            format!(
                "Gunyah hypervisor ready ({}, {} MiB contiguous 2 MiB memory, crosvm at {})",
                kernel.driver_family.as_str(),
                memory.total_2m_mib,
                crosvm.path.as_deref().unwrap_or("crosvm")
            ),
        )
    }
}

/// Runs the full read-only hypervisor readiness probe (KVM primary, Qualcomm Gunyah fallback).
pub fn probe(opts: &ProbeOptions) -> Result<GunyahProbe, String> {
    let (matched, host_facts, host_why) = host_choose(&opts.host_device, &opts.host_props, &opts.host_root)?;
    let boot_props = read_boot_props(opts);

    let devices = DeviceNodes {
        gunyah: probe_device(&opts.host_root, "/dev/gunyah"),
        gunyah_share: probe_device(&opts.host_root, "/dev/gunyah_share"),
        gh_unmovable: probe_device(&opts.host_root, "/dev/gh_unmovable"),
        udmabuf: probe_device(&opts.host_root, "/dev/udmabuf"),
        kvm: probe_device(&opts.host_root, "/dev/kvm"),
    };
    let udmabuf = UdmabufParams {
        size_limit_mb: xfs::read_u64(rooted(&opts.host_root, "/sys/module/udmabuf/parameters/size_limit_mb"), 10),
        list_limit: xfs::read_u64(rooted(&opts.host_root, "/sys/module/udmabuf/parameters/list_limit"), 10),
    };
    let kernel =
        xfs::read_line(rooted(&opts.host_root, "/proc/version")).map(|s| parse_kernel_version(&s)).unwrap_or_default();
    let modules = xfs::read_bytes(rooted(&opts.host_root, "/proc/modules"), 1 << 20)
        .ok()
        .map(|b| parse_proc_modules(&String::from_utf8_lossy(&b)))
        .unwrap_or_default();
    let memory = read_memory_info(&opts.host_root);
    let crosvm = probe_crosvm(opts);

    let locked_bootloader =
        boot_props.flash_locked == "1" || boot_props.verified_boot_state.eq_ignore_ascii_case("green");
    let samsung_sm8650 = is_samsung_sm8650(&host_facts, &boot_props, matched);

    // Selection priority:
    // 1. `/dev/kvm` R/W -> generic KVM (no Gunyah modules or 2 MiB hugepage pool required).
    // 2. `/dev/gunyah` present -> Qualcomm/Samsung Gunyah workaround (enforces locked-firmware guardrail, GKI modules, hugepages).
    // 3. Neither -> Unavailable (directs to `xnuhost`).
    let kvm_rw = devices.kvm.present && devices.kvm.readable && devices.kvm.writable;
    let (selected_hypervisor, missing_modules, verdict, reason) = if kvm_rw {
        if crosvm.path.is_none() || !crosvm.executable {
            (
                HypervisorKind::Kvm,
                Vec::new(),
                GunyahVerdict::NeedsCrosvm,
                format!(
                    "KVM (/dev/kvm) available, but no executable crosvm binary found (checked: {})",
                    crosvm.checked_paths.join(", ")
                ),
            )
        } else {
            (
                HypervisorKind::Kvm,
                Vec::new(),
                GunyahVerdict::Ready,
                format!(
                    "KVM generic native XNU acceleration ready ({} MiB available RAM, crosvm at {}, bridging to Project Treble HALs)",
                    memory.mem_available_mib,
                    crosvm.path.as_deref().unwrap_or("crosvm")
                ),
            )
        }
    } else if devices.gunyah.present {
        let missing = missing_modules_for(&kernel, &modules, &devices);
        let blocked = locked_bootloader || (samsung_sm8650 && !modules.gunyah_host_share);
        let (v, r) = evaluate_gunyah(blocked, &kernel, &devices, &missing, &memory, &crosvm);
        (HypervisorKind::Gunyah, missing, v, r)
    } else if devices.kvm.present {
        (
            HypervisorKind::None,
            Vec::new(),
            GunyahVerdict::Unavailable,
            "/dev/kvm is present but lacks read/write permission, and /dev/gunyah is absent; run as root or use xnuhost"
                .to_owned(),
        )
    } else {
        (
            HypervisorKind::None,
            Vec::new(),
            GunyahVerdict::Unavailable,
            "neither /dev/kvm (rw) nor /dev/gunyah is available on this host; use xnuhost".to_owned(),
        )
    };

    Ok(GunyahProbe {
        verdict,
        selected_hypervisor,
        reason,
        host_name: matched.map(|d| d.name.to_owned()),
        host_why,
        host_facts,
        boot_props,
        locked_bootloader,
        samsung_sm8650,
        kernel,
        devices,
        udmabuf,
        modules,
        missing_modules,
        memory,
        crosvm,
    })
}

/// Convenience wrapper probing the current environment (`ONEIOS_*` variables).
pub fn probe_env() -> Result<GunyahProbe, String> {
    probe(&ProbeOptions::from_env())
}

impl GunyahProbe {
    /// Evaluates Qualcomm Gunyah readiness specifically (even when `/dev/kvm` took priority in `selected_hypervisor`).
    pub fn gunyah_preflight(&self) -> (GunyahVerdict, String, Vec<String>) {
        let missing = missing_modules_for(&self.kernel, &self.modules, &self.devices);
        let blocked = self.locked_bootloader || (self.samsung_sm8650 && !self.modules.gunyah_host_share);
        let (verdict, reason) =
            evaluate_gunyah(blocked, &self.kernel, &self.devices, &missing, &self.memory, &self.crosvm);
        (verdict, reason, missing)
    }

    /// Human-readable multi-line diagnostic report.
    pub fn format_report(&self) -> String {
        let mut out = String::new();
        out += &format!(
            "gunyah: verdict={} selected_hypervisor={} ({})\n",
            self.verdict.as_str(),
            self.selected_hypervisor.name(),
            self.reason
        );
        out += &format!(
            "host: {} ({}); {}\n",
            self.host_name.as_deref().unwrap_or("unknown"),
            self.host_why,
            host_describe(&self.host_facts)
        );
        out += &format!(
            "firmware: verifiedbootstate={} flash.locked={} chipname={} locked={} samsung_sm8650={}\n",
            or_none(&self.boot_props.verified_boot_state),
            or_none(&self.boot_props.flash_locked),
            or_none(&self.boot_props.hardware_chipname),
            self.locked_bootloader,
            self.samsung_sm8650
        );
        let kver = match (self.kernel.major, self.kernel.minor, self.kernel.patch) {
            (Some(a), Some(b), Some(c)) => format!("{a}.{b}.{c}"),
            (Some(a), Some(b), None) => format!("{a}.{b}"),
            _ => "(unknown)".to_owned(),
        };
        out += &format!("kernel: {kver} family={}\n", self.kernel.driver_family.as_str());
        for dev in [
            &self.devices.gunyah,
            &self.devices.gunyah_share,
            &self.devices.gh_unmovable,
            &self.devices.udmabuf,
            &self.devices.kvm,
        ] {
            let state = if !dev.present {
                "absent"
            } else if dev.readable && dev.writable {
                "rw"
            } else if dev.readable {
                "ro"
            } else if dev.writable {
                "wo"
            } else {
                "no-access"
            };
            out += &format!("device: {}={state}\n", dev.path);
        }
        out += &format!(
            "udmabuf: size_limit_mb={} list_limit={}\n",
            opt_u64(self.udmabuf.size_limit_mb),
            opt_u64(self.udmabuf.list_limit)
        );
        out += &format!(
            "modules: readable={} gunyah_loader={} gh_rm_drv={} gunyah_host_share={} gunyah_kvcalloc={} \
             gh_unmovable={} udmabuf={} msm_kgsl={}\n",
            self.modules.proc_modules_readable,
            self.modules.gunyah_loader,
            self.modules.gh_rm_drv,
            self.modules.gunyah_host_share,
            self.modules.gunyah_kvcalloc,
            self.modules.gh_unmovable,
            self.modules.udmabuf,
            self.modules.msm_kgsl
        );
        if !self.missing_modules.is_empty() {
            out += &format!("missing_modules: {}\n", self.missing_modules.join(", "));
        }
        out += &format!(
            "memory: total={} MiB avail={} MiB buddy_order9={} buddy_order10={} buddy_2m_pages={} \
             hugepages_free={} (size={} KiB) total_2m={} MiB\n",
            self.memory.mem_total_mib,
            self.memory.mem_available_mib,
            self.memory.order9_blocks,
            self.memory.order10_blocks,
            self.memory.buddy_2m_pages,
            self.memory.hugepages_free,
            self.memory.hugepagesize_kib,
            self.memory.total_2m_mib
        );
        out += &format!(
            "crosvm: path={} executable={}\n",
            self.crosvm.path.as_deref().unwrap_or("(none)"),
            self.crosvm.executable
        );
        out
    }

    /// Machine-readable JSON report (clean-room serializer, zero external dependencies).
    pub fn format_json(&self) -> String {
        let mut s = String::from("{\n");
        s += &format!("  \"verdict\": {},\n", json_str(self.verdict.as_str()));
        s += &format!("  \"selected_hypervisor\": {},\n", json_str(self.selected_hypervisor.name()));
        s += &format!("  \"ready\": {},\n", self.verdict == GunyahVerdict::Ready);
        s += &format!("  \"reason\": {},\n", json_str(&self.reason));
        s += "  \"host\": {\n";
        s += &format!("    \"name\": {},\n", json_opt_str(self.host_name.as_deref()));
        s += &format!("    \"match\": {},\n", json_str(&self.host_why));
        s += &format!("    \"model\": {},\n", json_str(&self.host_facts.model));
        s += &format!("    \"device\": {},\n", json_str(&self.host_facts.device));
        s += &format!("    \"platform\": {},\n", json_str(&self.host_facts.platform));
        s += &format!("    \"soc_model\": {},\n", json_str(&self.host_facts.soc_model));
        s += &format!("    \"verifiedbootstate\": {},\n", json_str(&self.boot_props.verified_boot_state));
        s += &format!("    \"flash_locked\": {},\n", json_str(&self.boot_props.flash_locked));
        s += &format!("    \"hardware_chipname\": {},\n", json_str(&self.boot_props.hardware_chipname));
        s += &format!("    \"locked_bootloader\": {},\n", self.locked_bootloader);
        s += &format!("    \"samsung_sm8650\": {}\n", self.samsung_sm8650);
        s += "  },\n";
        s += "  \"kernel\": {\n";
        s += &format!("    \"raw\": {},\n", json_str(&self.kernel.raw));
        s += &format!("    \"major\": {},\n", json_opt_u64(self.kernel.major.map(u64::from)));
        s += &format!("    \"minor\": {},\n", json_opt_u64(self.kernel.minor.map(u64::from)));
        s += &format!("    \"patch\": {},\n", json_opt_u64(self.kernel.patch.map(u64::from)));
        s += &format!("    \"driver_family\": {}\n", json_str(self.kernel.driver_family.as_str()));
        s += "  },\n";
        s += "  \"devices\": {\n";
        s += &format!("    \"gunyah\": {},\n", json_device(&self.devices.gunyah));
        s += &format!("    \"gunyah_share\": {},\n", json_device(&self.devices.gunyah_share));
        s += &format!("    \"gh_unmovable\": {},\n", json_device(&self.devices.gh_unmovable));
        s += &format!("    \"udmabuf\": {},\n", json_device(&self.devices.udmabuf));
        s += &format!("    \"kvm\": {}\n", json_device(&self.devices.kvm));
        s += "  },\n";
        s += "  \"udmabuf\": {\n";
        s += &format!("    \"size_limit_mb\": {},\n", json_opt_u64(self.udmabuf.size_limit_mb));
        s += &format!("    \"list_limit\": {}\n", json_opt_u64(self.udmabuf.list_limit));
        s += "  },\n";
        s += "  \"modules\": {\n";
        s += &format!("    \"readable\": {},\n", self.modules.proc_modules_readable);
        s += &format!("    \"gunyah_loader\": {},\n", self.modules.gunyah_loader);
        s += &format!("    \"gh_rm_drv\": {},\n", self.modules.gh_rm_drv);
        s += &format!("    \"gunyah_host_share\": {},\n", self.modules.gunyah_host_share);
        s += &format!("    \"gunyah_kvcalloc\": {},\n", self.modules.gunyah_kvcalloc);
        s += &format!("    \"gh_unmovable\": {},\n", self.modules.gh_unmovable);
        s += &format!("    \"udmabuf\": {},\n", self.modules.udmabuf);
        s += &format!("    \"msm_kgsl\": {}\n", self.modules.msm_kgsl);
        s += "  },\n";
        s += &format!("  \"missing_modules\": {},\n", json_str_list(&self.missing_modules));
        s += "  \"memory\": {\n";
        s += &format!("    \"buddyinfo_readable\": {},\n", self.memory.buddyinfo_readable);
        s += &format!("    \"meminfo_readable\": {},\n", self.memory.meminfo_readable);
        s += &format!("    \"mem_total_mib\": {},\n", self.memory.mem_total_mib);
        s += &format!("    \"mem_available_mib\": {},\n", self.memory.mem_available_mib);
        s += &format!("    \"order9_blocks\": {},\n", self.memory.order9_blocks);
        s += &format!("    \"order10_blocks\": {},\n", self.memory.order10_blocks);
        s += &format!("    \"buddy_2m_pages\": {},\n", self.memory.buddy_2m_pages);
        s += &format!("    \"hugepages_free\": {},\n", self.memory.hugepages_free);
        s += &format!("    \"hugepagesize_kib\": {},\n", self.memory.hugepagesize_kib);
        s += &format!("    \"total_2m_mib\": {}\n", self.memory.total_2m_mib);
        s += "  },\n";
        s += "  \"crosvm\": {\n";
        s += &format!("    \"path\": {},\n", json_opt_str(self.crosvm.path.as_deref()));
        s += &format!("    \"executable\": {},\n", self.crosvm.executable);
        s += &format!("    \"checked_paths\": {}\n", json_str_list(&self.crosvm.checked_paths));
        s += "  }\n";
        s += "}";
        s
    }
}

/// Checks whether a candidate path is safe for named path lookup (no NUL bytes or parent traversal).
pub fn is_safe_path(p: &str) -> bool {
    !p.is_empty() && !p.contains('\0') && !Path::new(p).components().any(|c| c == std::path::Component::ParentDir)
}

fn or_none(s: &str) -> &str {
    if s.is_empty() {
        "(none)"
    } else {
        s
    }
}

fn opt_u64(v: Option<u64>) -> String {
    v.map_or_else(|| "(none)".to_owned(), |n| n.to_string())
}

fn json_str(s: &str) -> String {
    let mut out = String::with_capacity(s.len() + 2);
    out.push('"');
    for ch in s.chars() {
        match ch {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c if (c as u32) < 0x20 => out.push_str(&format!("\\u{:04x}", c as u32)),
            c => out.push(c),
        }
    }
    out.push('"');
    out
}

fn json_opt_str(s: Option<&str>) -> String {
    s.map_or_else(|| "null".to_owned(), json_str)
}

fn json_opt_u64(v: Option<u64>) -> String {
    v.map_or_else(|| "null".to_owned(), |n| n.to_string())
}

fn json_str_list(items: &[String]) -> String {
    let inner: Vec<String> = items.iter().map(|i| json_str(i)).collect();
    format!("[{}]", inner.join(", "))
}

fn json_device(d: &DeviceNode) -> String {
    format!(
        "{{\"path\": {}, \"present\": {}, \"readable\": {}, \"writable\": {}}}",
        json_str(&d.path),
        d.present,
        d.readable,
        d.writable
    )
}
