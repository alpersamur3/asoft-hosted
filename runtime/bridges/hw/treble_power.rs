// SPDX-License-Identifier: MIT
//! Project Treble power management, cooling, and DVFS read-only discovery (`docs/treble.md`).
//!
//! Strictly read-only: NEVER writes to sysfs and NEVER opens or touches `/sys/power` (the way back to One UI must
//! always work; `AGENTS.md`). All probes accept a `root: &Path` so every parser and classifier runs in fast host
//! unit tests without a phone or QEMU.

use super::treble::{read_vintf, HalFormat, HalTransport, VintfManifest};
use std::collections::BTreeSet;
use std::fs;
use std::path::{Path, PathBuf};

/// Public alias for the VINTF manifest inventory consumed by Treble subsystem probes.
pub type VintfInventory = VintfManifest;

/// Maximum cpufreq policy indices probed by name (`policy0..policy15`).
const MAX_CPUFREQ_POLICIES: u32 = 16;
/// Maximum cooling device indices probed by name (`cooling_device0..cooling_device31`).
const MAX_COOLING_DEVICES: u32 = 32;
/// Maximum flat `/sys/class/devfreq` entries inspected to bound sysfs reads.
const MAX_DEVFREQ_ENTRIES: usize = 64;

fn under_root(root: &Path, rel: &str) -> PathBuf {
    let rel = rel.trim_start_matches('/');
    if root.as_os_str().is_empty() {
        Path::new("/").join(rel)
    } else {
        root.join(rel)
    }
}

fn read_trimmed(path: &Path, max: usize) -> Option<String> {
    let bytes = xh_core::fs::read_bytes(path, max).ok()?;
    let text = String::from_utf8_lossy(&bytes).trim().to_owned();
    (!text.is_empty()).then_some(text)
}

fn read_u64_file(path: &Path) -> Option<u64> {
    read_trimmed(path, 63)?.parse::<u64>().ok()
}

fn read_i64_file(path: &Path) -> Option<i64> {
    read_trimmed(path, 63)?.parse::<i64>().ok()
}

/// Parses a Linux CPU list or space-separated CPU list (`"0-3"`, `"0 1 2 3"`, `"4-6,7"`).
pub fn parse_cpu_list(text: &str) -> Vec<u32> {
    let mut cpus = BTreeSet::new();
    for token in text.split(|c: char| c == ',' || c.is_whitespace()).filter(|t| !t.is_empty()) {
        let mut parts = token.splitn(2, '-');
        let Some(start) = parts.next().and_then(|s| s.parse::<u32>().ok()) else { continue };
        match parts.next() {
            None => {
                cpus.insert(start);
            }
            Some(end_s) => {
                let Some(end) = end_s.parse::<u32>().ok() else { continue };
                if end >= start && end - start < 128 {
                    for id in start..=end {
                        cpus.insert(id);
                    }
                }
            }
        }
    }
    cpus.into_iter().collect()
}

/// Heterogeneous CPU cluster tier classified across SoC frequency domains.
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord)]
pub enum CpuClusterRole {
    Uniform,
    Little,
    Mid,
    Big,
    Prime,
}

impl CpuClusterRole {
    pub fn name(self) -> &'static str {
        match self {
            CpuClusterRole::Uniform => "uniform",
            CpuClusterRole::Little => "little",
            CpuClusterRole::Mid => "mid",
            CpuClusterRole::Big => "big",
            CpuClusterRole::Prime => "prime",
        }
    }
}

/// One Linux cpufreq policy discovered under `/sys/devices/system/cpu/cpufreq/policyN`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct CpuFreqPolicy {
    pub policy: u32,
    pub related_cpus: Vec<u32>,
    pub min_freq_khz: u64,
    pub max_freq_khz: u64,
    pub governor: String,
    pub available_governors: Vec<String>,
    pub role: CpuClusterRole,
}

/// One GPU `devfreq` node discovered under `/sys/class/kgsl/kgsl-3d0/devfreq` or `/sys/class/devfreq/*`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct GpuDevfreqNode {
    pub name: String,
    pub path: String,
    pub min_freq_hz: Option<u64>,
    pub max_freq_hz: Option<u64>,
    pub cur_freq_hz: Option<u64>,
    pub governor: Option<String>,
}

/// Coarse category of a Linux thermal cooling device.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum CoolingKind {
    Cpu,
    Gpu,
    Battery,
    Modem,
    Display,
    Fan,
    Other,
}

impl CoolingKind {
    pub fn name(self) -> &'static str {
        match self {
            CoolingKind::Cpu => "cpu",
            CoolingKind::Gpu => "gpu",
            CoolingKind::Battery => "battery",
            CoolingKind::Modem => "modem",
            CoolingKind::Display => "display",
            CoolingKind::Fan => "fan",
            CoolingKind::Other => "other",
        }
    }
}

/// Classifies a `/sys/class/thermal/cooling_deviceN/type` string.
pub fn classify_cooling_type(kind: &str) -> CoolingKind {
    let lower = kind.trim().to_ascii_lowercase();
    if lower.contains("cpu") || lower.contains("cpufreq") || lower.contains("cluster") {
        CoolingKind::Cpu
    } else if lower.contains("gpu")
        || lower.contains("kgsl")
        || lower.contains("mali")
        || lower.contains("g3d")
        || lower.contains("sgpu")
        || lower.contains("xclipse")
    {
        CoolingKind::Gpu
    } else if lower.contains("batt") || lower.contains("chg") || lower.contains("charger") {
        CoolingKind::Battery
    } else if lower.contains("modem") || lower.contains("pa") || lower.contains("lte") || lower.contains("nr") {
        CoolingKind::Modem
    } else if lower.contains("lcd") || lower.contains("disp") || lower.contains("panel") || lower.contains("backlight")
    {
        CoolingKind::Display
    } else if lower.contains("fan") {
        CoolingKind::Fan
    } else {
        CoolingKind::Other
    }
}

/// One Linux thermal cooling device discovered under `/sys/class/thermal/cooling_deviceN`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct CoolingDevice {
    pub index: u32,
    pub kind: String,
    pub category: CoolingKind,
    pub cur_state: Option<i64>,
    pub max_state: Option<i64>,
}

/// VINTF Power, PowerStats, Thermal HAL, and ADPF hint-session availability.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct PowerHalStatus {
    pub power_hal: HalTransport,
    pub power_aidl_version: Option<u32>,
    pub power_instances: Vec<String>,
    pub power_stats_hal: HalTransport,
    pub thermal_hal: HalTransport,
    pub thermal_hidl_versions: Vec<String>,
    pub thermal_instances: Vec<String>,
    /// True when AIDL `android.hardware.power.IPower` version >= 2 is declared (ADPF `createHintSession`).
    pub adpf_hint_session: bool,
}

impl Default for PowerHalStatus {
    fn default() -> Self {
        Self {
            power_hal: HalTransport::None,
            power_aidl_version: None,
            power_instances: Vec::new(),
            power_stats_hal: HalTransport::None,
            thermal_hal: HalTransport::None,
            thermal_hidl_versions: Vec::new(),
            thermal_instances: Vec::new(),
            adpf_hint_session: false,
        }
    }
}

/// Complete read-only Project Treble power, DVFS, cooling, and HAL profile.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct PowerProfile {
    pub cpu_policies: Vec<CpuFreqPolicy>,
    pub gpu_devfreq: Vec<GpuDevfreqNode>,
    pub cooling_devices: Vec<CoolingDevice>,
    pub hals: PowerHalStatus,
}

fn is_gpu_devfreq_name(name: &str) -> bool {
    let lower = name.to_ascii_lowercase();
    lower.contains("kgsl")
        || lower.contains("gpu")
        || lower.contains("g3d")
        || lower.contains("mali")
        || lower.contains("panfrost")
        || lower.contains("panthor")
        || lower.contains("sgpu")
        || lower.contains("xclipse")
        || lower.contains("adreno")
        || lower.contains("powervr")
        || lower.contains("pvrsrv")
        || lower.contains("rgx")
}

/// Assigns heterogeneous cluster roles (`Uniform`, `Little`, `Mid`, `Big`, `Prime`) by distinct max-frequency tiers.
pub fn classify_cpu_clusters(policies: &mut [CpuFreqPolicy]) {
    if policies.is_empty() {
        return;
    }
    let mut tiers: Vec<u64> = policies
        .iter()
        .map(|p| if p.max_freq_khz > 0 { p.max_freq_khz } else { p.min_freq_khz })
        .collect::<BTreeSet<_>>()
        .into_iter()
        .collect();
    tiers.sort_unstable();

    let n = tiers.len();
    let top_tier = *tiers.last().unwrap_or(&0);
    let top_tier_cpus: usize = policies
        .iter()
        .filter(|p| (if p.max_freq_khz > 0 { p.max_freq_khz } else { p.min_freq_khz }) == top_tier)
        .map(|p| p.related_cpus.len().max(1))
        .sum();

    for p in policies.iter_mut() {
        let key = if p.max_freq_khz > 0 { p.max_freq_khz } else { p.min_freq_khz };
        let rank = tiers.iter().position(|&t| t == key).unwrap_or(0);
        p.role = match n {
            0 | 1 => CpuClusterRole::Uniform,
            2 => {
                if rank == 0 {
                    CpuClusterRole::Little
                } else {
                    CpuClusterRole::Big
                }
            }
            3 => match rank {
                0 => CpuClusterRole::Little,
                1 => CpuClusterRole::Mid,
                _ => {
                    if top_tier_cpus == 1 {
                        CpuClusterRole::Prime
                    } else {
                        CpuClusterRole::Big
                    }
                }
            },
            _ => {
                if rank == 0 {
                    CpuClusterRole::Little
                } else if rank + 1 == n {
                    CpuClusterRole::Prime
                } else if rank + 2 == n {
                    CpuClusterRole::Big
                } else {
                    CpuClusterRole::Mid
                }
            }
        };
    }
}

fn probe_cpufreq_policies(root: &Path) -> Vec<CpuFreqPolicy> {
    let mut policies = Vec::new();
    for idx in 0..MAX_CPUFREQ_POLICIES {
        let rel = format!("sys/devices/system/cpu/cpufreq/policy{idx}");
        let dir = under_root(root, &rel);
        if !dir.exists() {
            continue;
        }
        let related_cpus = read_trimmed(&dir.join("related_cpus"), 255).map(|t| parse_cpu_list(&t)).unwrap_or_default();
        let min_freq_khz = read_u64_file(&dir.join("cpuinfo_min_freq")).unwrap_or(0);
        let max_freq_khz = read_u64_file(&dir.join("cpuinfo_max_freq")).unwrap_or(0);
        let governor = read_trimmed(&dir.join("scaling_governor"), 63).unwrap_or_default();
        let available_governors = read_trimmed(&dir.join("scaling_available_governors"), 511)
            .map(|t| t.split_whitespace().map(str::to_owned).collect())
            .unwrap_or_default();
        if related_cpus.is_empty() && min_freq_khz == 0 && max_freq_khz == 0 && governor.is_empty() {
            continue;
        }
        policies.push(CpuFreqPolicy {
            policy: idx,
            related_cpus,
            min_freq_khz,
            max_freq_khz,
            governor,
            available_governors,
            role: CpuClusterRole::Uniform,
        });
    }
    classify_cpu_clusters(&mut policies);
    policies
}

fn read_devfreq_node(dir: &Path, name: String, display_path: String) -> Option<GpuDevfreqNode> {
    let min_freq_hz = read_u64_file(&dir.join("min_freq"));
    let max_freq_hz = read_u64_file(&dir.join("max_freq"));
    let cur_freq_hz = read_u64_file(&dir.join("cur_freq"));
    let governor = read_trimmed(&dir.join("governor"), 63);
    if min_freq_hz.is_none() && max_freq_hz.is_none() && cur_freq_hz.is_none() && governor.is_none() {
        return None;
    }
    Some(GpuDevfreqNode { name, path: display_path, min_freq_hz, max_freq_hz, cur_freq_hz, governor })
}

fn probe_gpu_devfreq(root: &Path) -> Vec<GpuDevfreqNode> {
    let mut nodes = Vec::new();
    let mut seen_canon = BTreeSet::new();

    // 1. Named Qualcomm KGSL devfreq node first.
    let kgsl_dir = under_root(root, "sys/class/kgsl/kgsl-3d0/devfreq");
    if let Some(node) =
        read_devfreq_node(&kgsl_dir, "kgsl-3d0".to_owned(), "/sys/class/kgsl/kgsl-3d0/devfreq".to_owned())
    {
        if let Ok(canon) = fs::canonicalize(&kgsl_dir) {
            seen_canon.insert(canon);
        }
        nodes.push(node);
    }

    // 2. Flat `/sys/class/devfreq/*` entries whose name identifies a GPU DVFS controller.
    let devfreq_root = under_root(root, "sys/class/devfreq");
    let mut entries: Vec<String> = fs::read_dir(&devfreq_root)
        .into_iter()
        .flatten()
        .flatten()
        .filter_map(|e| e.file_name().into_string().ok())
        .filter(|n| !n.starts_with('.') && is_gpu_devfreq_name(n))
        .collect();
    entries.sort();
    for name in entries.into_iter().take(MAX_DEVFREQ_ENTRIES) {
        let dir = devfreq_root.join(&name);
        if let Ok(canon) = fs::canonicalize(&dir) {
            if !seen_canon.insert(canon) {
                continue;
            }
        }
        let display_path = format!("/sys/class/devfreq/{name}");
        if let Some(node) = read_devfreq_node(&dir, name, display_path) {
            nodes.push(node);
        }
    }
    nodes
}

fn probe_cooling_devices(root: &Path) -> Vec<CoolingDevice> {
    let mut out = Vec::new();
    for idx in 0..MAX_COOLING_DEVICES {
        let dir = under_root(root, &format!("sys/class/thermal/cooling_device{idx}"));
        let Some(kind) = read_trimmed(&dir.join("type"), 127) else { continue };
        let cur_state = read_i64_file(&dir.join("cur_state"));
        let max_state = read_i64_file(&dir.join("max_state"));
        let category = classify_cooling_type(&kind);
        out.push(CoolingDevice { index: idx, kind, category, cur_state, max_state });
    }
    out
}

fn probe_power_hals(vintf: &VintfInventory) -> PowerHalStatus {
    let power_hal = vintf.transport("android.hardware.power");
    let mut power_instances = vintf.aidl_instances("android.hardware.power");
    for (_, fq) in vintf.hidl_instances("android.hardware.power") {
        if !power_instances.contains(&fq) {
            power_instances.push(fq);
        }
    }

    let power_aidl_version = vintf
        .hals
        .iter()
        .filter(|h| h.format == HalFormat::Aidl && h.name == "android.hardware.power")
        .filter_map(|h| h.version.trim().parse::<u32>().ok())
        .max();

    // ADPF `IPower::createHintSession` is part of AIDL android.hardware.power >= v2 (Android 12+).
    let adpf_hint_session = power_aidl_version.is_some_and(|v| v >= 2);

    let power_stats_hal = vintf.transport("android.hardware.power.stats");

    let thermal_hal = vintf.transport("android.hardware.thermal");
    let mut thermal_instances = vintf.aidl_instances("android.hardware.thermal");
    let mut thermal_hidl_versions = Vec::new();
    for (ver, fq) in vintf.hidl_instances("android.hardware.thermal") {
        if !ver.is_empty() && !thermal_hidl_versions.contains(&ver) {
            thermal_hidl_versions.push(ver);
        }
        if !thermal_instances.contains(&fq) {
            thermal_instances.push(fq);
        }
    }
    for h in &vintf.hals {
        if h.format == HalFormat::Hidl
            && h.name == "android.hardware.thermal"
            && !h.version.is_empty()
            && !thermal_hidl_versions.contains(&h.version)
        {
            thermal_hidl_versions.push(h.version.clone());
        }
    }

    PowerHalStatus {
        power_hal,
        power_aidl_version,
        power_instances,
        power_stats_hal,
        thermal_hal,
        thermal_hidl_versions,
        thermal_instances,
        adpf_hint_session,
    }
}

fn format_cpus(cpus: &[u32]) -> String {
    if cpus.is_empty() {
        return "?".to_owned();
    }
    let mut ranges = Vec::new();
    let mut start = cpus[0];
    let mut prev = cpus[0];
    for &c in &cpus[1..] {
        if c == prev + 1 {
            prev = c;
        } else {
            ranges.push(if start == prev { format!("{start}") } else { format!("{start}-{prev}") });
            start = c;
            prev = c;
        }
    }
    ranges.push(if start == prev { format!("{start}") } else { format!("{start}-{prev}") });
    format!("cpu{}", ranges.join(","))
}

fn format_mhz(hz: Option<u64>) -> String {
    match hz {
        Some(v) => format!("{}MHz", v / 1_000_000),
        None => "?".to_owned(),
    }
}

impl PowerProfile {
    /// Probes cpufreq policies, GPU devfreq nodes, cooling devices, and VINTF Power/Thermal HALs under `root`
    /// (strictly read-only; never touches `/sys/power`).
    pub fn probe_in(root: &Path, vintf: &VintfInventory) -> PowerProfile {
        PowerProfile {
            cpu_policies: probe_cpufreq_policies(root),
            gpu_devfreq: probe_gpu_devfreq(root),
            cooling_devices: probe_cooling_devices(root),
            hals: probe_power_hals(vintf),
        }
    }

    /// Probes the live host filesystem (`/`) and VINTF manifests (strictly read-only).
    pub fn probe() -> PowerProfile {
        let vintf = read_vintf("");
        Self::probe_in(Path::new("/"), &vintf)
    }

    /// Concise single-line summary of power/DVFS readiness.
    pub fn summary_line(&self) -> String {
        let power_ver = self.hals.power_aidl_version.map_or_else(String::new, |v| format!(" v{v}"));
        format!(
            "policies={}, gpu_devfreq={}, cooling={}, power={}{}, power_stats={}, thermal={}, adpf={}",
            self.cpu_policies.len(),
            self.gpu_devfreq.len(),
            self.cooling_devices.len(),
            self.hals.power_hal.name(),
            power_ver,
            self.hals.power_stats_hal.name(),
            self.hals.thermal_hal.name(),
            if self.hals.adpf_hint_session { "yes" } else { "no" },
        )
    }

    /// Multi-line human-readable report for `bridgectl treble`.
    pub fn format_report(&self) -> String {
        let mut out = String::new();
        out += &format!("power/dvfs: {}\n", self.summary_line());
        for p in &self.cpu_policies {
            let gov = if p.governor.is_empty() { "?" } else { &p.governor };
            out += &format!(
                "  cpufreq policy{} ({:<7} {:<8}): {}..{} MHz gov={} ({} avail)\n",
                p.policy,
                p.role.name(),
                format_cpus(&p.related_cpus),
                p.min_freq_khz / 1000,
                p.max_freq_khz / 1000,
                gov,
                p.available_governors.len()
            );
        }
        for g in &self.gpu_devfreq {
            out += &format!(
                "  gpu devfreq {} ({}): {}..{} cur={} gov={}\n",
                g.name,
                g.path,
                format_mhz(g.min_freq_hz),
                format_mhz(g.max_freq_hz),
                format_mhz(g.cur_freq_hz),
                g.governor.as_deref().unwrap_or("?"),
            );
        }
        if !self.cooling_devices.is_empty() {
            let preview: Vec<String> = self
                .cooling_devices
                .iter()
                .take(8)
                .map(|c| {
                    let cur = c.cur_state.map_or_else(|| "?".to_owned(), |v| v.to_string());
                    let max = c.max_state.map_or_else(|| "?".to_owned(), |v| v.to_string());
                    format!("cdev{}={}({},{cur}/{max})", c.index, c.kind, c.category.name())
                })
                .collect();
            let extra = if self.cooling_devices.len() > 8 {
                format!(" (+{} more)", self.cooling_devices.len() - 8)
            } else {
                String::new()
            };
            out += &format!("  cooling: {}{extra}\n", preview.join(", "));
        }
        if !self.hals.thermal_hidl_versions.is_empty() {
            out += &format!("  thermal hidl: {}\n", self.hals.thermal_hidl_versions.join(", "));
        }
        out
    }
}
