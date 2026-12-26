// SPDX-License-Identifier: MIT
//! Project Treble / GSI hardware discovery and vendor-neutral capability probing (`docs/treble.md`).
//!
//! Strictly read-only: never writes to sysfs, never touches `/sys/power`, never grabs input devices, and never walks
//! arbitrary `/sys` or `/proc` trees (sysfs/dev lookups use named paths or a single flat class folder for thermal
//! zones and power supplies when explicitly requested).
//!
//! All filesystem probes accept a `root` prefix (`""` for `/` on the phone; a temporary directory in host tests), so
//! every parser and classifier runs in fast host unit tests without a phone or QEMU.

use super::host_device::{HostDevice, HostFacts};
use super::hw_backend::Backend;
use std::collections::BTreeSet;
use std::fs;
use std::path::{Path, PathBuf};

/// Maximum XML manifest size read from `/vendor/etc/vintf` or `/odm/etc/vintf` (512 KiB).
const MAX_VINTF_BYTES: usize = 512 * 1024;
/// Maximum number of manifest fragment files read per directory.
const MAX_VINTF_FRAGMENTS: usize = 128;
/// Maximum number of charger power supplies returned by [`discover_power_supplies`].
const MAX_CHARGER_SUPPLIES: usize = 8;

// ---- VINTF manifest parser ------------------------------------------------------------------------------------------

/// HAL transport format declared in a Project Treble VINTF manifest (`<hal format="...">`).
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord)]
pub enum HalFormat {
    Aidl,
    Hidl,
}

impl HalFormat {
    pub fn name(self) -> &'static str {
        match self {
            HalFormat::Aidl => "aidl",
            HalFormat::Hidl => "hidl",
        }
    }
}

/// Summary transport availability for one Treble HAL package.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum HalTransport {
    None,
    Aidl,
    Hidl,
    Both,
}

impl HalTransport {
    pub fn name(self) -> &'static str {
        match self {
            HalTransport::None => "none",
            HalTransport::Aidl => "aidl",
            HalTransport::Hidl => "hidl",
            HalTransport::Both => "aidl+hidl",
        }
    }
}

/// One `<hal>` declaration parsed from a VINTF manifest or fragment.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct HalEntry {
    /// Package name (e.g. `android.hardware.thermal`, `android.hardware.camera.provider`).
    pub name: String,
    pub format: HalFormat,
    /// Declared `<version>` (e.g. `"2"`, `"1.1"`, `"2.7"`), or extracted from `@ver::...` if omitted.
    pub version: String,
    /// Normalized service instance names:
    /// - AIDL: `android.hardware.thermal.IThermal/default`
    /// - HIDL: `android.hardware.camera.provider@2.7::ICameraProvider/legacy/0`
    pub instances: Vec<String>,
}

/// Combined Project Treble VINTF manifest parsed from `/vendor/etc/vintf` and `/odm/etc/vintf`.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct VintfManifest {
    pub sources: Vec<String>,
    pub hals: Vec<HalEntry>,
}

/// Strips XML `<!-- ... -->` comments (non-greedy).
fn strip_xml_comments(input: &str) -> String {
    let mut out = String::with_capacity(input.len());
    let mut rest = input;
    while let Some(start) = rest.find("<!--") {
        out.push_str(&rest[..start]);
        let after = &rest[start + 4..];
        match after.find("-->") {
            Some(end) => rest = &after[end + 3..],
            None => return out,
        }
    }
    out.push_str(rest);
    out
}

/// Reads an attribute value (`attr="val"` or `attr='val'`) from an XML open-tag header.
fn xml_attr<'a>(tag_attrs: &'a str, attr: &str) -> Option<&'a str> {
    let bytes = tag_attrs.as_bytes();
    let needle = attr.as_bytes();
    let mut i = 0;
    while i + needle.len() < bytes.len() {
        let before_ok = i == 0 || bytes[i - 1].is_ascii_whitespace();
        if before_ok && &bytes[i..i + needle.len()] == needle {
            let mut j = i + needle.len();
            while j < bytes.len() && bytes[j].is_ascii_whitespace() {
                j += 1;
            }
            if bytes.get(j) == Some(&b'=') {
                j += 1;
                while j < bytes.len() && bytes[j].is_ascii_whitespace() {
                    j += 1;
                }
                let quote = *bytes.get(j)?;
                if quote == b'"' || quote == b'\'' {
                    let start = j + 1;
                    let end = tag_attrs[start..].find(quote as char)?;
                    return Some(&tag_attrs[start..start + end]);
                }
            }
        }
        i += 1;
    }
    None
}

/// Extracts every `<tag ...>body</tag>` body from `xml` (non-nested for the same tag name).
fn xml_elements<'a>(xml: &'a str, tag: &str) -> Vec<(&'a str, &'a str)> {
    let mut out = Vec::new();
    let open = format!("<{tag}");
    let close = format!("</{tag}>");
    let mut rest = xml;
    while let Some(pos) = rest.find(&open) {
        let after_name = &rest[pos + open.len()..];
        // Ensure we matched the full tag name (whitespace, '>' or '/').
        let Some(first) = after_name.as_bytes().first().copied() else { break };
        if !first.is_ascii_whitespace() && first != b'>' && first != b'/' {
            rest = after_name;
            continue;
        }
        let Some(gt) = after_name.find('>') else { break };
        let attrs = &after_name[..gt];
        if attrs.trim_end().ends_with('/') {
            rest = &after_name[gt + 1..];
            continue;
        }
        let body_start = &after_name[gt + 1..];
        let Some(end) = body_start.find(&close) else { break };
        out.push((attrs, &body_start[..end]));
        rest = &body_start[end + close.len()..];
    }
    out
}

/// Removes all `<interface>...</interface>` sections so direct `<name>` of `<hal>` is not confused with interface `<name>`.
fn strip_interface_blocks(hal_body: &str) -> String {
    let mut out = String::with_capacity(hal_body.len());
    let mut rest = hal_body;
    while let Some(start) = rest.find("<interface") {
        out.push_str(&rest[..start]);
        let after = &rest[start + 10..];
        match after.find("</interface>") {
            Some(end) => rest = &after[end + 12..],
            None => return out,
        }
    }
    out.push_str(rest);
    out
}

fn push_unique(list: &mut Vec<String>, item: String) {
    if !item.is_empty() && !list.iter().any(|existing| existing == &item) {
        list.push(item);
    }
}

/// Parses one VINTF XML document into [`HalEntry`] records. Malformed fragments are skipped safely without panicking.
pub fn parse_vintf_xml(xml: &str) -> Vec<HalEntry> {
    let clean = strip_xml_comments(xml);
    let mut entries = Vec::new();
    for (attrs, body) in xml_elements(&clean, "hal") {
        let format = match xml_attr(attrs, "format") {
            Some(f) if f.eq_ignore_ascii_case("aidl") => HalFormat::Aidl,
            _ => HalFormat::Hidl, // libvintf defaults omitted format to hidl
        };
        let outer = strip_interface_blocks(body);
        let Some(name) = xml_elements(&outer, "name").into_iter().map(|(_, t)| t.trim()).find(|t| !t.is_empty()) else {
            continue;
        };
        let mut version = xml_elements(&outer, "version")
            .into_iter()
            .map(|(_, t)| t.trim().to_owned())
            .find(|t| !t.is_empty())
            .unwrap_or_default();
        let mut instances = Vec::new();

        for (_, fq_raw) in xml_elements(&outer, "fqname") {
            let fq = fq_raw.trim();
            if fq.is_empty() {
                continue;
            }
            match format {
                HalFormat::Aidl => {
                    let full = if fq.starts_with(&format!("{name}.")) { fq.to_owned() } else { format!("{name}.{fq}") };
                    push_unique(&mut instances, full);
                }
                HalFormat::Hidl => {
                    if let Some(after_at) = fq.strip_prefix('@') {
                        if version.is_empty() {
                            if let Some((ver, _)) = after_at.split_once("::") {
                                version = ver.to_owned();
                            }
                        }
                        push_unique(&mut instances, format!("{name}{fq}"));
                    } else if !version.is_empty() {
                        push_unique(&mut instances, format!("{name}@{version}::{fq}"));
                    } else {
                        push_unique(&mut instances, format!("{name}::{fq}"));
                    }
                }
            }
        }

        for (_, iface_body) in xml_elements(body, "interface") {
            let Some(iface) =
                xml_elements(iface_body, "name").into_iter().map(|(_, t)| t.trim()).find(|t| !t.is_empty())
            else {
                continue;
            };
            for (_, inst_raw) in xml_elements(iface_body, "instance") {
                let inst = inst_raw.trim();
                if inst.is_empty() {
                    continue;
                }
                let full = match format {
                    HalFormat::Aidl => format!("{name}.{iface}/{inst}"),
                    HalFormat::Hidl if !version.is_empty() => format!("{name}@{version}::{iface}/{inst}"),
                    HalFormat::Hidl => format!("{name}::{iface}/{inst}"),
                };
                push_unique(&mut instances, full);
            }
        }

        entries.push(HalEntry { name: name.to_owned(), format, version, instances });
    }
    entries
}

fn read_vintf_file(path: &Path, into: &mut VintfManifest) {
    let Ok(bytes) = xh_core::fs::read_bytes(path, MAX_VINTF_BYTES) else { return };
    if bytes.is_empty() {
        return;
    }
    let text = String::from_utf8_lossy(&bytes);
    let parsed = parse_vintf_xml(&text);
    if !parsed.is_empty() {
        into.sources.push(path.display().to_string());
        into.hals.extend(parsed);
    }
}

/// Reads standard Project Treble VINTF manifests from `/vendor/etc/vintf/` and `/odm/etc/vintf/` under `root`.
pub fn read_vintf(root: &str) -> VintfManifest {
    let mut manifest = VintfManifest::default();
    for base in ["/vendor/etc/vintf", "/odm/etc/vintf"] {
        let main_xml = PathBuf::from(format!("{root}{base}/manifest.xml"));
        read_vintf_file(&main_xml, &mut manifest);

        let frag_dir = PathBuf::from(format!("{root}{base}/manifest"));
        let Ok(entries) = fs::read_dir(&frag_dir) else { continue };
        let mut paths: Vec<PathBuf> = entries
            .flatten()
            .map(|e| e.path())
            .filter(|p| p.extension().is_some_and(|e| e.eq_ignore_ascii_case("xml")))
            .collect();
        paths.sort();
        for p in paths.into_iter().take(MAX_VINTF_FRAGMENTS) {
            read_vintf_file(&p, &mut manifest);
        }
    }
    manifest
}

impl VintfManifest {
    /// All AIDL service instances matching `package` (e.g. `android.hardware.thermal`).
    pub fn aidl_instances(&self, package: &str) -> Vec<String> {
        let mut out = Vec::new();
        for h in &self.hals {
            if h.format == HalFormat::Aidl && h.name == package {
                for inst in &h.instances {
                    push_unique(&mut out, inst.clone());
                }
            }
        }
        out
    }

    /// All HIDL `(version, fqname)` instances matching `package`.
    pub fn hidl_instances(&self, package: &str) -> Vec<(String, String)> {
        let mut out = Vec::new();
        for h in &self.hals {
            if h.format == HalFormat::Hidl && h.name == package {
                for inst in &h.instances {
                    let pair = (h.version.clone(), inst.clone());
                    if !out.contains(&pair) {
                        out.push(pair);
                    }
                }
            }
        }
        out
    }

    pub fn has_aidl(&self, package: &str) -> bool {
        self.hals.iter().any(|h| h.format == HalFormat::Aidl && h.name == package)
    }

    pub fn has_hidl(&self, package: &str) -> bool {
        self.hals.iter().any(|h| h.format == HalFormat::Hidl && h.name == package)
    }

    pub fn transport(&self, package: &str) -> HalTransport {
        match (self.has_aidl(package), self.has_hidl(package)) {
            (true, true) => HalTransport::Both,
            (true, false) => HalTransport::Aidl,
            (false, true) => HalTransport::Hidl,
            (false, false) => HalTransport::None,
        }
    }

    /// Ordered AIDL `ICameraProvider` service names from VINTF: `internal/0` first if declared, then `legacy/0`,
    /// `default`, other `internal/*`, and remaining instances (e.g. `external/*`).
    pub fn camera_provider_aidl_instances(&self) -> Vec<String> {
        const PREFIX: &str = "android.hardware.camera.provider.ICameraProvider/";
        let mut raw = self.aidl_instances("android.hardware.camera.provider");
        raw.retain(|s| s.starts_with(PREFIX));
        let rank = |s: &str| -> u8 {
            let suffix = s.strip_prefix(PREFIX).unwrap_or(s);
            if suffix == "internal/0" {
                0
            } else if suffix == "legacy/0" {
                1
            } else if suffix == "default" {
                2
            } else if suffix.starts_with("internal/") {
                3
            } else if suffix.starts_with("legacy/") {
                4
            } else if suffix.starts_with("external/") {
                6
            } else {
                5
            }
        };
        raw.sort_by_key(|s| (rank(s), s.clone()));
        raw
    }

    pub fn camera_provider_hidl_instances(&self) -> Vec<(String, String)> {
        self.hidl_instances("android.hardware.camera.provider")
    }

    /// Summary of key Treble HALs relevant to OneiOS bridges.
    pub fn subsystem_summary(&self) -> Vec<(&'static str, HalTransport, Vec<String>)> {
        const SUBSYSTEMS: [(&str, &[&str]); 12] = [
            ("health", &["android.hardware.health"]),
            ("thermal", &["android.hardware.thermal"]),
            ("power", &["android.hardware.power"]),
            ("vibrator", &["android.hardware.vibrator"]),
            ("camera", &["android.hardware.camera.provider"]),
            ("bluetooth", &["android.hardware.bluetooth"]),
            ("wifi-supplicant", &["android.hardware.wifi.supplicant"]),
            ("sensors", &["android.hardware.sensors"]),
            ("composer", &["android.hardware.graphics.composer3", "android.hardware.graphics.composer"]),
            ("allocator", &["android.hardware.graphics.allocator"]),
            ("codec2", &["android.hardware.media.c2"]),
            ("audio", &["android.hardware.audio.core", "android.hardware.audio"]),
        ];
        SUBSYSTEMS
            .iter()
            .map(|(label, pkgs)| {
                let mut has_a = false;
                let mut has_h = false;
                let mut instances = Vec::new();
                for pkg in *pkgs {
                    if self.has_aidl(pkg) {
                        has_a = true;
                        for i in self.aidl_instances(pkg) {
                            push_unique(&mut instances, i);
                        }
                    }
                    if self.has_hidl(pkg) {
                        has_h = true;
                        for (_, i) in self.hidl_instances(pkg) {
                            push_unique(&mut instances, i);
                        }
                    }
                }
                let transport = match (has_a, has_h) {
                    (true, true) => HalTransport::Both,
                    (true, false) => HalTransport::Aidl,
                    (false, true) => HalTransport::Hidl,
                    (false, false) => HalTransport::None,
                };
                (*label, transport, instances)
            })
            .collect()
    }
}

// ---- Multi-SoC thermal zone classifier ------------------------------------------------------------------------------

/// Generic Treble thermal zone class across Qualcomm, Samsung Exynos, Google Tensor, MediaTek, and AOSP/Linux kernels.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum ThermalClass {
    Cpu,
    Gpu,
    Ddr,
    Soc,
    Skin,
    Battery,
    Xo,
}

impl ThermalClass {
    pub fn name(self) -> &'static str {
        match self {
            ThermalClass::Cpu => "cpu",
            ThermalClass::Gpu => "gpu",
            ThermalClass::Ddr => "ddr",
            ThermalClass::Soc => "soc",
            ThermalClass::Skin => "skin",
            ThermalClass::Battery => "battery",
            ThermalClass::Xo => "xo",
        }
    }

    /// Whether this class represents a SoC die sensor whose kernel trip points guide the SoC rule.
    pub fn is_soc_die(self) -> bool {
        matches!(self, ThermalClass::Cpu | ThermalClass::Gpu | ThermalClass::Ddr | ThermalClass::Soc)
    }
}

/// Classifies a Linux `/sys/class/thermal/thermal_zone*/type` string into a [`ThermalClass`].
///
/// Explicitly excludes hardware trip / virtual-trip / BCL / limit pseudo-zones (such as SM8850's `cpu-hw-trip-*`
/// that report fixed trip temperatures instead of live sensor readings).
pub fn classify_thermal_zone(kind: &str) -> Option<ThermalClass> {
    let lower = kind.trim().to_ascii_lowercase();
    if lower.is_empty() {
        return None;
    }
    // Exclude non-live hardware trip, BCL, emulator, or limit pseudo-zones first.
    if lower.starts_with("cpu-hw-trip-")
        || lower.contains("-trip-")
        || lower.ends_with("-trip")
        || lower.contains("_trip")
        || lower.contains("virtual-trip")
        || lower.contains("-emul")
        || lower.starts_with("bcl")
        || lower.contains("_lvl")
        || lower.contains("-lvl")
    {
        return None;
    }

    // Crystal / XO thermistor
    if lower == "xo-therm" || lower == "xo_therm" || lower.starts_with("xo-therm-") || lower.starts_with("xo_therm_") {
        return Some(ThermalClass::Xo);
    }

    // Skin / case / board / quiet thermistors (checked before generic prefixes like "disp" or "ap")
    if lower == "skin"
        || lower.starts_with("skin-")
        || lower.starts_with("skin_")
        || lower.starts_with("virtual-skin")
        || lower.starts_with("virtual_skin")
        || lower.starts_with("quiet-therm")
        || lower.starts_with("quiet_therm")
        || lower.starts_with("neutral-therm")
        || lower.starts_with("neutral_therm")
        || lower.starts_with("shell_front")
        || lower.starts_with("shell_back")
        || lower.starts_with("shell_frame")
        || lower.starts_with("case-therm")
        || lower.starts_with("case_therm")
        || lower.starts_with("board-therm")
        || lower.starts_with("board_therm")
        || lower.starts_with("sys-therm")
        || lower.starts_with("sys_therm")
        || lower.starts_with("mtkts_skin")
        || lower.starts_with("mtkts_bts")
        || lower == "disp_therm"
        || lower == "disp-therm"
    {
        return Some(ThermalClass::Skin);
    }

    // Battery / fuel gauge zones
    if lower == "battery"
        || lower == "bms"
        || lower.starts_with("battery-")
        || lower.starts_with("battery_")
        || lower.starts_with("batt-therm")
        || lower.starts_with("batt_therm")
        || lower.starts_with("mtktsbattery")
    {
        return Some(ThermalClass::Battery);
    }

    // GPU zones (Qualcomm gpuss, Tensor/Exynos G3D/sgpu/xclipse, MediaTek/ARM mali/gpufreq, generic gpu*)
    if lower == "gpu"
        || lower == "g3d"
        || lower.starts_with("gpuss-")
        || lower.starts_with("gpu-")
        || lower.starts_with("gpu_")
        || lower.starts_with("g3d-")
        || lower.starts_with("g3d_")
        || lower.starts_with("mtkts_gpu")
        || lower.starts_with("gpufreq")
        || lower.starts_with("mali")
        || lower.starts_with("adreno")
        || lower.starts_with("kgsl")
        || lower.starts_with("xclipse")
        || lower.starts_with("sgpu")
        || (lower.starts_with("gpu") && lower[3..].bytes().all(|b| b.is_ascii_digit()))
    {
        return Some(ThermalClass::Gpu);
    }

    // DDR / memory interface zones
    if lower == "ddr"
        || lower == "mif"
        || lower.starts_with("ddr-")
        || lower.starts_with("ddr_")
        || lower.starts_with("mif-")
        || lower.starts_with("mif_")
        || lower.starts_with("lpddr")
        || lower.starts_with("dram")
    {
        return Some(ThermalClass::Ddr);
    }

    // CPU zones (Qualcomm cpu-*/cpuss-*, Tensor/Exynos BIG/MID/LITTLE, MediaTek mtkts_cpu*/mtkts_ap*, generic cpu*)
    if lower == "cpu"
        || lower == "big"
        || lower == "mid"
        || lower == "little"
        || lower.starts_with("cpu-")
        || lower.starts_with("cpuss-")
        || lower.starts_with("cpu_")
        || lower.starts_with("big-")
        || lower.starts_with("big_")
        || lower.starts_with("mid-")
        || lower.starts_with("mid_")
        || lower.starts_with("little-")
        || lower.starts_with("little_")
        || lower.starts_with("mtkts_cpu")
        || lower.starts_with("mtkts_ap")
        || lower.starts_with("soc_cpu")
        || lower.starts_with("arm-cpu")
        || lower.starts_with("cluster0")
        || lower.starts_with("cluster1")
        || lower.starts_with("cluster2")
        || (lower.starts_with("cpu") && lower[3..].bytes().all(|b| b.is_ascii_digit()))
    {
        return Some(ThermalClass::Cpu);
    }

    // Generic SoC / AP die zones
    if lower == "soc"
        || lower == "soc_max"
        || lower.starts_with("soc-")
        || lower.starts_with("soc_")
        || lower.starts_with("mtkts_soc")
        || lower.starts_with("ap-therm")
        || lower.starts_with("ap_therm")
        || lower.starts_with("exynos-therm")
    {
        return Some(ThermalClass::Soc);
    }

    None
}

// ---- Generic Treble power_supply discovery --------------------------------------------------------------------------

/// Battery and charger nodes discovered under `/sys/class/power_supply`.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct PowerSupplies {
    pub battery: Option<String>,
    pub chargers: Vec<String>,
}

fn read_trimmed(path: &Path, max: usize) -> Option<String> {
    let bytes = xh_core::fs::read_bytes(path, max).ok()?;
    let text = String::from_utf8_lossy(&bytes).trim().to_owned();
    (!text.is_empty()).then_some(text)
}

fn has_valid_int(path: &Path) -> bool {
    read_trimmed(path, 39).is_some_and(|t| matches!(xh_core::parse::leading_i64(&t, 0), Some((_, ""))))
}

fn is_excluded_charger_name(name: &str) -> bool {
    let lower = name.to_ascii_lowercase();
    lower == "battery"
        || lower == "bms"
        || lower == "dc"
        || lower.starts_with("otg")
        || lower.contains("reverse")
        || lower.contains("boost")
        || lower.contains("battery")
}

fn is_charger_supply_type(kind: &str) -> bool {
    matches!(
        kind.to_ascii_uppercase().as_str(),
        "USB"
            | "MAINS"
            | "WIRELESS"
            | "USB_DCP"
            | "USB_CDP"
            | "USB_ACA"
            | "USB_C"
            | "USB_PD"
            | "USB_PD_DRP"
            | "USB_HVDCP"
            | "USB_HVDCP_3"
            | "USB_HVDCP_3P5"
            | "WIRELESS_FAST"
    )
}

/// Discovers the primary battery node and charger `online` supplies under `power_supply_dir`.
///
/// Prefers standard `"battery"` if readable, then checks named generic/vendor fuel-gauge nodes and flat class entries
/// whose `type` is `"Battery"` with a readable integer `capacity`. Chargers are matched by `type` (or standard names
/// when `type` is absent) while excluding OTG, reverse-charge, direct-charger bypass (`dc`), and battery nodes.
pub fn discover_power_supplies(power_supply_dir: &Path) -> PowerSupplies {
    let mut out = PowerSupplies::default();

    // 1. Primary battery: named standard candidates first.
    const BATTERY_CANDIDATES: [&str; 8] =
        ["battery", "Battery", "bms", "mtk-gauge", "max1720x_battery", "cw2015-battery", "sbs-battery", "BAT0"];
    for cand in BATTERY_CANDIDATES {
        if has_valid_int(&power_supply_dir.join(cand).join("capacity")) {
            out.battery = Some(cand.to_owned());
            break;
        }
    }

    // Collect flat directory entries sorted for deterministic order across filesystems.
    let mut entries: Vec<String> = fs::read_dir(power_supply_dir)
        .into_iter()
        .flatten()
        .flatten()
        .filter_map(|e| e.file_name().into_string().ok())
        .filter(|n| !n.starts_with('.'))
        .collect();
    entries.sort();

    // If none of the named candidates matched, look for any entry whose `type` is Battery with readable capacity.
    if out.battery.is_none() {
        for name in &entries {
            let d = power_supply_dir.join(name);
            let is_bat = read_trimmed(&d.join("type"), 31).is_some_and(|t| t.eq_ignore_ascii_case("Battery"));
            if is_bat && has_valid_int(&d.join("capacity")) {
                out.battery = Some(name.clone());
                break;
            }
        }
    }

    // 2. Chargers: by sysfs `type` attribute first (excluding OTG / reverse / battery / dc).
    for name in &entries {
        if out.chargers.len() >= MAX_CHARGER_SUPPLIES {
            break;
        }
        if out.battery.as_deref() == Some(name.as_str()) || is_excluded_charger_name(name) {
            continue;
        }
        let d = power_supply_dir.join(name);
        if !has_valid_int(&d.join("online")) {
            continue;
        }
        if read_trimmed(&d.join("type"), 31).is_some_and(|t| is_charger_supply_type(&t)) {
            out.chargers.push(name.clone());
        }
    }

    // 3. Fallback when kernel nodes omit `type` (or minimal fixtures): standard named charger supplies.
    if out.chargers.is_empty() {
        const CHARGER_CANDIDATES: [&str; 10] =
            ["usb", "ac", "mains", "Mains", "wireless", "Wireless", "wls", "pogo", "USB", "AC"];
        for cand in CHARGER_CANDIDATES {
            if out.chargers.len() >= MAX_CHARGER_SUPPLIES {
                break;
            }
            if has_valid_int(&power_supply_dir.join(cand).join("online")) {
                push_unique(&mut out.chargers, cand.to_owned());
            }
        }
    }

    out
}

// ---- Generic Treble backlight discovery (named paths only, no sysfs walk) -------------------------------------------

/// Extra standard/SoC Treble backlight class device names checked after `brightness::TREBLE_NAMES` (named paths only).
pub const TREBLE_BACKLIGHT_EXTRA: [&str; 5] =
    ["mt6370_pmu_bled", "sprd_backlight", "qcom-wled", "soc:qcom,dsi-display-primary", "amdgpu_bl0"];

/// Standard AOSP Lights HAL LED backlight node relative to `/sys/class` (MediaTek, Pixel, Xiaomi, OnePlus, GSI).
pub const TREBLE_LED_BACKLIGHT_REL: &str = "leds/lcd-backlight";

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum BacklightSource {
    BacklightClass,
    LedsClass,
}

impl BacklightSource {
    pub fn name(self) -> &'static str {
        match self {
            BacklightSource::BacklightClass => "backlight",
            BacklightSource::LedsClass => "leds",
        }
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct BacklightNode {
    pub brightness_path: PathBuf,
    pub max_brightness: u32,
    pub source: BacklightSource,
}

fn check_backlight_dir(dir: &Path, source: BacklightSource) -> Option<BacklightNode> {
    let text = read_trimmed(&dir.join("max_brightness"), 31)?;
    let (max, _) = xh_core::parse::strtoul(&text, 10)?;
    let max = u32::try_from(max).ok().filter(|&m| m > 0)?;
    Some(BacklightNode { brightness_path: dir.join("brightness"), max_brightness: max, source })
}

/// Discovers a Treble panel backlight node under `root` using named paths only (zero sysfs directory listing).
pub fn discover_backlight(root: &str) -> Option<BacklightNode> {
    const PRIMARY: [&str; 5] = ["panel0-backlight", "panel1-backlight", "backlight", "lcd-backlight", "panel"];
    let bl_root = PathBuf::from(format!("{root}/sys/class/backlight"));
    for name in PRIMARY.iter().chain(TREBLE_BACKLIGHT_EXTRA.iter()) {
        if let Some(node) = check_backlight_dir(&bl_root.join(name), BacklightSource::BacklightClass) {
            return Some(node);
        }
    }
    let led_dir = PathBuf::from(format!("{root}/sys/class/{TREBLE_LED_BACKLIGHT_REL}"));
    check_backlight_dir(&led_dir, BacklightSource::LedsClass)
}

// ---- Generic Treble GPU & DRM display discovery (named paths only) --------------------------------------------------

/// Classified host GPU acceleration stack.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum GpuAccel {
    /// Qualcomm Adreno KGSL (`/dev/kgsl-3d0`): 3D via `drm2kgsl` + Turnip.
    KgslAdreno,
    /// AMD / Samsung Xclipse DRM render node (`amdgpu`/`sgpu`): 3D via `gpu3d_amdgpu` (needs Radeon Metal gpuaddon).
    DrmAmdgpu { render_node: String, driver: String },
    /// Mainline Qualcomm Freedreno DRM render node (`msm`): 2D today (no DRM-msm native context wired yet).
    DrmMsm { render_node: String },
    /// Mainline ARM Mali DRM render node (`panfrost` / `panthor`): 2D today.
    DrmMali { render_node: String, driver: String },
    /// Proprietary ARM Mali kernel driver (`/dev/mali0`): 2D today (MediaTek, Pixel Tensor G1-G4, older Exynos).
    MaliProp,
    /// Imagination PowerVR (`/dev/pvrsrvkm` / `/dev/pvr_sync` or `powervr` DRM): 2D today (e.g. Tensor G5).
    PowerVr { node: String },
    /// Other DRM render node (`virtio_gpu`, etc.): 2D today.
    GenericDrm { render_node: String, driver: String },
    /// No GPU device node detected: 2D scanout only.
    Software2d,
}

impl GpuAccel {
    pub fn name(&self) -> &'static str {
        match self {
            GpuAccel::KgslAdreno => "kgsl-adreno",
            GpuAccel::DrmAmdgpu { .. } => "drm-amdgpu",
            GpuAccel::DrmMsm { .. } => "drm-msm",
            GpuAccel::DrmMali { .. } => "drm-mali",
            GpuAccel::MaliProp => "mali-proprietary",
            GpuAccel::PowerVr { .. } => "powervr",
            GpuAccel::GenericDrm { .. } => "drm-generic",
            GpuAccel::Software2d => "software-2d",
        }
    }

    /// Recommended `xnuhost` `gpu=` setting for this detected hardware.
    pub fn recommended_gpu_mode(&self) -> &'static str {
        match self {
            GpuAccel::KgslAdreno | GpuAccel::DrmAmdgpu { .. } => "auto",
            _ => "2d",
        }
    }

    /// Whether OneiOS currently ships a 3D native-context backend for this GPU family.
    pub fn has_3d_backend(&self) -> bool {
        matches!(self, GpuAccel::KgslAdreno | GpuAccel::DrmAmdgpu { .. })
    }
}

/// One discovered `/dev/dri/renderD*` node and its sysfs driver name (if readable).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct DrmRenderNode {
    pub path: String,
    pub driver: String,
}

/// Complete read-only GPU & buffer-sharing capability snapshot for a Treble host.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct GpuProbe {
    pub accel: GpuAccel,
    pub kgsl: bool,
    pub mali0: bool,
    pub powervr: bool,
    pub render_nodes: Vec<DrmRenderNode>,
    pub udmabuf: bool,
    pub udmabuf_size_limit_mb: Option<u64>,
    pub dma_heaps: Vec<String>,
    pub vulkan_icds: Vec<String>,
    pub composer_hal: HalTransport,
    pub allocator_hal: HalTransport,
}

impl GpuProbe {
    /// One concise diagnostic line suitable for `xnuhost.log` or `bridgectl treble`.
    pub fn summary_line(&self) -> String {
        let heaps = if self.dma_heaps.is_empty() { "none".to_owned() } else { self.dma_heaps.join(",") };
        let udmabuf = match (self.udmabuf, self.udmabuf_size_limit_mb) {
            (true, Some(mb)) => format!("yes ({mb} MiB limit)"),
            (true, None) => "yes".to_owned(),
            (false, _) => "no".to_owned(),
        };
        let routing = match &self.accel {
            GpuAccel::KgslAdreno if self.udmabuf => "3D via drm2kgsl + Turnip".to_owned(),
            GpuAccel::KgslAdreno => {
                "no /dev/udmabuf (4.14 kernel?): falls back to 2D until udmabuf is available".to_owned()
            }
            GpuAccel::DrmAmdgpu { render_node, driver } => {
                format!("3D via gpu3d_amdgpu on {render_node} ({driver}) when Radeon Metal gpuaddon is present")
            }
            GpuAccel::DrmMsm { render_node } => {
                format!("2D only ({render_node} uses mainline msm DRM; KGSL not present)")
            }
            GpuAccel::DrmMali { render_node, driver } => {
                format!("2D only ({render_node} uses {driver}; no Mali Metal translator yet)")
            }
            GpuAccel::MaliProp => {
                "2D only (/dev/mali0 proprietary Mali driver; no Mali Metal translator yet)".to_owned()
            }
            GpuAccel::PowerVr { node } => {
                format!("2D only ({node} Imagination PowerVR; no PowerVR Metal translator yet)")
            }
            GpuAccel::GenericDrm { render_node, driver } => {
                format!("2D only ({render_node} driver {driver}; unsupported for 3D)")
            }
            GpuAccel::Software2d => "2D only (no KGSL or DRM render node found)".to_owned(),
        };
        format!(
            "{} (udmabuf={udmabuf}, dma_heap={heaps}, composer={}, allocator={}) -> {routing}",
            self.accel.name(),
            self.composer_hal.name(),
            self.allocator_hal.name()
        )
    }
}

fn read_driver_from_uevent(path: &Path) -> String {
    let Ok(bytes) = xh_core::fs::read_bytes(path, 2048) else { return String::new() };
    let text = String::from_utf8_lossy(&bytes);
    for line in text.lines() {
        if let Some(drv) = line.strip_prefix("DRIVER=") {
            return drv.trim().to_owned();
        }
    }
    // Fallback: OF_COMPATIBLE_0 often hints driver family (e.g. "arm,mali-valhall", "samsung,sgpu", "qcom,adreno").
    for line in text.lines() {
        if let Some(compat) = line.strip_prefix("OF_COMPATIBLE_0=") {
            return compat.trim().to_owned();
        }
    }
    String::new()
}

/// Probes GPU device nodes, DRM render nodes, `udmabuf`, `dma_heap`, and Vulkan ICDs using named paths only.
pub fn probe_gpu(root: &str, vintf: &VintfManifest) -> GpuProbe {
    let exists = |rel: &str| Path::new(&format!("{root}{rel}")).exists();
    let kgsl = exists("/dev/kgsl-3d0");
    let mali0 = exists("/dev/mali0");
    let pvrsrvkm = exists("/dev/pvrsrvkm");
    let pvr_sync = exists("/dev/pvr_sync");
    let powervr = pvrsrvkm || pvr_sync;

    let mut render_nodes = Vec::new();
    for idx in 128..136u32 {
        let dev_rel = format!("/dev/dri/renderD{idx}");
        if !exists(&dev_rel) {
            continue;
        }
        let uevent = PathBuf::from(format!("{root}/sys/class/drm/renderD{idx}/device/uevent"));
        let driver = read_driver_from_uevent(&uevent);
        render_nodes.push(DrmRenderNode { path: dev_rel, driver });
    }

    let udmabuf = exists("/dev/udmabuf");
    let udmabuf_size_limit_mb =
        read_trimmed(Path::new(&format!("{root}/sys/module/udmabuf/parameters/size_limit_mb")), 31)
            .and_then(|t| t.parse::<u64>().ok());

    const DMA_HEAPS: [&str; 5] = ["system", "qcom,system", "mtk_mm", "system-uncached", "reserved"];
    let mut dma_heaps = Vec::new();
    for heap in DMA_HEAPS {
        if exists(&format!("/dev/dma_heap/{heap}")) {
            dma_heaps.push(heap.to_owned());
        }
    }

    const VULKAN_ICDS: [&str; 10] = [
        "vulkan.adreno.so",
        "vulkan.mali.so",
        "vulkan.samsung.so",
        "vulkan.exynos.so",
        "vulkan.mtk.so",
        "vulkan.mediatek.so",
        "vulkan.powervr.so",
        "vulkan.pastel.so",
        "vulkan.ranchu.so",
        "vulkan.default.so",
    ];
    let mut vulkan_icds = Vec::new();
    for icd in VULKAN_ICDS {
        if exists(&format!("/vendor/lib64/hw/{icd}")) {
            vulkan_icds.push(icd.to_owned());
        }
    }

    let composer_hal = {
        let c3 = vintf.transport("android.hardware.graphics.composer3");
        if c3 != HalTransport::None {
            c3
        } else {
            vintf.transport("android.hardware.graphics.composer")
        }
    };
    let allocator_hal = vintf.transport("android.hardware.graphics.allocator");

    let accel = classify_gpu(kgsl, mali0, pvrsrvkm, pvr_sync, &render_nodes);

    GpuProbe {
        accel,
        kgsl,
        mali0,
        powervr,
        render_nodes,
        udmabuf,
        udmabuf_size_limit_mb,
        dma_heaps,
        vulkan_icds,
        composer_hal,
        allocator_hal,
    }
}

fn classify_gpu(kgsl: bool, mali0: bool, pvrsrvkm: bool, pvr_sync: bool, render_nodes: &[DrmRenderNode]) -> GpuAccel {
    if kgsl {
        return GpuAccel::KgslAdreno;
    }
    for rn in render_nodes {
        let d = rn.driver.to_ascii_lowercase();
        if d.contains("amdgpu") || d.contains("sgpu") || d.contains("xclipse") {
            return GpuAccel::DrmAmdgpu { render_node: rn.path.clone(), driver: rn.driver.clone() };
        }
    }
    for rn in render_nodes {
        let d = rn.driver.to_ascii_lowercase();
        if d == "msm" || d.contains("freedreno") || d.contains("adreno") {
            return GpuAccel::DrmMsm { render_node: rn.path.clone() };
        }
    }
    for rn in render_nodes {
        let d = rn.driver.to_ascii_lowercase();
        if d.contains("panfrost") || d.contains("panthor") || d.contains("mali") {
            return GpuAccel::DrmMali { render_node: rn.path.clone(), driver: rn.driver.clone() };
        }
    }
    if mali0 {
        return GpuAccel::MaliProp;
    }
    if pvrsrvkm {
        return GpuAccel::PowerVr { node: "/dev/pvrsrvkm".to_owned() };
    }
    if pvr_sync {
        return GpuAccel::PowerVr { node: "/dev/pvr_sync".to_owned() };
    }
    for rn in render_nodes {
        let d = rn.driver.to_ascii_lowercase();
        if d.contains("powervr") || d.contains("pvrsrv") {
            return GpuAccel::PowerVr { node: rn.path.clone() };
        }
    }
    if let Some(rn) = render_nodes.first() {
        return GpuAccel::GenericDrm {
            render_node: rn.path.clone(),
            driver: if rn.driver.is_empty() { "unknown".to_owned() } else { rn.driver.clone() },
        };
    }
    GpuAccel::Software2d
}

// ---- Generic Treble DRM KMS card discovery (named paths only) -------------------------------------------------------

/// A DRM KMS display card with a connected built-in panel connector.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct DrmCardInfo {
    /// Device node path (e.g. `"/dev/dri/card0"` or `"/dev/dri/card1"`).
    pub card_path: String,
    /// Sysfs connector name (e.g. `"card0-DSI-1"`).
    pub connector: String,
    /// First listed mode (e.g. `"1440x3120"`), empty if unreadable.
    pub mode: String,
}

/// Probes `/dev/dri/card0..card7` and named built-in panel connectors (`DSI-1`, `DSI-2`, `eDP-1`, `LVDS-1`, `DPI-1`)
/// under `root` without walking sysfs. Returns the first card whose built-in connector status is `"connected"`.
pub fn discover_drm_card(root: &str) -> Option<DrmCardInfo> {
    const CONNECTORS: [&str; 5] = ["DSI-1", "DSI-2", "eDP-1", "LVDS-1", "DPI-1"];
    for idx in 0..8u32 {
        let card_rel = format!("/dev/dri/card{idx}");
        if !Path::new(&format!("{root}{card_rel}")).exists() {
            continue;
        }
        for conn in CONNECTORS {
            let conn_name = format!("card{idx}-{conn}");
            let base = PathBuf::from(format!("{root}/sys/class/drm/{conn_name}"));
            let Some(status) = read_trimmed(&base.join("status"), 31) else { continue };
            if status.eq_ignore_ascii_case("connected") {
                let mode = read_trimmed(&base.join("modes"), 256)
                    .and_then(|m| m.lines().next().map(|l| l.trim().to_owned()))
                    .unwrap_or_default();
                return Some(DrmCardInfo { card_path: card_rel, connector: conn_name, mode });
            }
        }
    }
    None
}

// ---- Generic Treble Wi-Fi STA interface discovery (named paths only) ------------------------------------------------

/// Standard Linux/Android primary Wi-Fi STA interface names probed in order (never P2P/AP/AWDL).
pub const TREBLE_WIFI_IFACES: [&str; 5] = ["wlan0", "swlan0", "mlan0", "wifi0", "wlp1s0"];

/// Discovers the primary Wi-Fi STA interface under `root/sys/class/net/<name>` using named paths only.
pub fn discover_wifi_iface(root: &str) -> Option<String> {
    for name in TREBLE_WIFI_IFACES {
        let base = PathBuf::from(format!("{root}/sys/class/net/{name}"));
        if base.join("phy80211").exists() || base.join("wireless").exists() {
            return Some(name.to_owned());
        }
    }
    None
}

// ---- CPU ISA / ARMv8.3 PAC probe (read-only /proc/cpuinfo) ----------------------------------------------------------

/// Read-only ARM64 CPU ISA capability summary parsed from `/proc/cpuinfo`'s `Features` line.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct CpuIsaInfo {
    /// Hardware Pointer Authentication (`paca` or `pacg`, ARMv8.3+). Required by stock `arm64e` iOS 27.
    pub pac: bool,
    /// Large System Extensions (`atomics`, ARMv8.1+).
    pub lse: bool,
    /// Load-Acquire RCpc (`lrcpc` / `ilrcpc`, ARMv8.3+).
    pub rcpc: bool,
    /// True when `/proc/cpuinfo` was readable and contained an ARM64 `Features` line.
    pub readable: bool,
}

impl CpuIsaInfo {
    /// Concise diagnostic line for `bridgectl treble` (`cpu isa: ...`).
    pub fn summary_line(&self) -> String {
        if !self.readable {
            return "unknown (/proc/cpuinfo has no arm64 Features)".to_owned();
        }
        let yn = |b: bool| if b { "yes" } else { "no" };
        if self.pac {
            format!(
                "armv8.3+ (pac={}, lse={}, rcpc={}) -> arm64e iOS 27 capable",
                yn(self.pac),
                yn(self.lse),
                yn(self.rcpc)
            )
        } else {
            let arch = if self.lse || self.rcpc { "armv8.1/8.2" } else { "armv8.0" };
            format!(
                "{arch} (pac={}, lse={}, rcpc={}) -> no hardware PAC; needs arm64 iOS (e.g. iOS 16.5 20F66) or PAC-lowered userland",
                yn(self.pac),
                yn(self.lse),
                yn(self.rcpc)
            )
        }
    }
}

/// Parses `{root}/proc/cpuinfo` (strictly read-only, zero `unsafe`) for ARM64 `Features` flags.
///
/// When multiple `Features` lines appear across cores, intersects them so every reported feature is available across
/// all CPUs. On x86_64 host PCs (`flags : ...`, no `Features` line) or missing files, returns `readable: false`.
pub fn probe_cpu_isa(root: &str) -> CpuIsaInfo {
    const MAX_CPUINFO_BYTES: usize = 64 * 1024;
    let path = PathBuf::from(format!("{root}/proc/cpuinfo"));
    let Ok(bytes) = xh_core::fs::read_bytes(&path, MAX_CPUINFO_BYTES) else {
        return CpuIsaInfo::default();
    };
    let text = String::from_utf8_lossy(&bytes);
    let mut info = CpuIsaInfo::default();
    for line in text.lines() {
        let Some((key, val)) = line.split_once(':') else { continue };
        if !key.trim().eq_ignore_ascii_case("Features") {
            continue;
        }
        let mut line_pac = false;
        let mut line_lse = false;
        let mut line_rcpc = false;
        for tok in val.split_whitespace() {
            if tok.eq_ignore_ascii_case("paca") || tok.eq_ignore_ascii_case("pacg") {
                line_pac = true;
            } else if tok.eq_ignore_ascii_case("atomics") {
                line_lse = true;
            } else if tok.eq_ignore_ascii_case("lrcpc") || tok.eq_ignore_ascii_case("ilrcpc") {
                line_rcpc = true;
            }
        }
        if !info.readable {
            info.readable = true;
            info.pac = line_pac;
            info.lse = line_lse;
            info.rcpc = line_rcpc;
        } else {
            info.pac &= line_pac;
            info.lse &= line_lse;
            info.rcpc &= line_rcpc;
        }
    }
    info
}

// ---- Auto-backend selection -----------------------------------------------------------------------------------------

/// Resolves `hw-backend=auto` cleanly without altering any Samsung phone's defaults:
/// - Known host-table entry that declares `hw-backend=treble` or is not a `galaxy-*` row -> [`Backend::Treble`].
/// - Known `galaxy-*` host-table entry -> [`Backend::Samsung`] (its table row may still override individual bridges).
/// - Unlisted Samsung device (`SM-*`, `SC-*`, `SCG*`, or `ro.soc.manufacturer=Samsung`) -> [`Backend::Samsung`].
/// - Any other Android device with properties (`facts.props`) -> [`Backend::Treble`].
/// - No Android properties (e.g., host PC bench without `host-props`) -> [`Backend::Samsung`].
pub fn resolve_auto_backend(facts: &HostFacts, matched: Option<&HostDevice>) -> Backend {
    if let Some(dev) = matched {
        if dev.config.contains(&"hw-backend=treble") || !dev.name.starts_with("galaxy-") {
            return Backend::Treble;
        }
        return Backend::Samsung;
    }
    let is_samsung = facts.model.starts_with("SM-")
        || facts.model.starts_with("SC-")
        || facts.model.starts_with("SCG")
        || facts.soc_manufacturer.eq_ignore_ascii_case("Samsung");
    if is_samsung {
        return Backend::Samsung;
    }
    if facts.props {
        Backend::Treble
    } else {
        Backend::Samsung
    }
}

// ---- Unified read-only Treble profile (for `bridgectl treble` and startup diagnostics) ------------------------------

/// Summary of thermal zones discovered by [`TrebleProfile::probe`].
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct ThermalInventory {
    pub total_zones: usize,
    pub cpu: usize,
    pub gpu: usize,
    pub ddr: usize,
    pub soc: usize,
    pub skin: usize,
    pub battery: usize,
    pub xo: usize,
    pub sample_names: Vec<String>,
}

/// Scans flat `/sys/class/thermal/thermal_zone*` under `root` and summarizes classified zones.
pub fn probe_thermal_zones(root: &str) -> ThermalInventory {
    let dir = format!("{root}/sys/class/thermal");
    let mut inv = ThermalInventory::default();
    let mut seen_names = BTreeSet::new();
    for entry in fs::read_dir(&dir).into_iter().flatten().flatten() {
        let Ok(name) = entry.file_name().into_string() else { continue };
        if !name.strip_prefix("thermal_zone").is_some_and(|n| n.starts_with(|c: char| c.is_ascii_digit())) {
            continue;
        }
        inv.total_zones += 1;
        let Some(kind) = read_trimmed(&PathBuf::from(format!("{dir}/{name}/type")), 63) else { continue };
        let Some(class) = classify_thermal_zone(&kind) else { continue };
        match class {
            ThermalClass::Cpu => inv.cpu += 1,
            ThermalClass::Gpu => inv.gpu += 1,
            ThermalClass::Ddr => inv.ddr += 1,
            ThermalClass::Soc => inv.soc += 1,
            ThermalClass::Skin => inv.skin += 1,
            ThermalClass::Battery => inv.battery += 1,
            ThermalClass::Xo => inv.xo += 1,
        }
        if seen_names.len() < 8 {
            seen_names.insert(format!("{kind}({})", class.name()));
        }
    }
    inv.sample_names = seen_names.into_iter().collect();
    inv
}

/// Complete read-only Project Treble readiness profile of a host phone (or synthetic test root).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct TrebleProfile {
    pub facts: HostFacts,
    pub recommended_backend: Backend,
    pub cpu_isa: CpuIsaInfo,
    pub vintf: VintfManifest,
    pub thermal: ThermalInventory,
    pub power_supplies: PowerSupplies,
    pub backlight: Option<BacklightNode>,
    pub camera_providers_aidl: Vec<String>,
    pub camera_providers_hidl: Vec<(String, String)>,
    pub gpu: GpuProbe,
    pub drm_card: Option<DrmCardInfo>,
    pub wifi_iface: Option<String>,
}

impl TrebleProfile {
    /// Probes all read-only Treble interfaces under `root` (`""` on the phone) with `facts`.
    pub fn probe(root: &str, facts: &HostFacts, matched: Option<&HostDevice>) -> TrebleProfile {
        let cpu_isa = probe_cpu_isa(root);
        let vintf = read_vintf(root);
        let thermal = probe_thermal_zones(root);
        let power_supplies = discover_power_supplies(&PathBuf::from(format!("{root}/sys/class/power_supply")));
        let backlight = discover_backlight(root);
        let camera_providers_aidl = vintf.camera_provider_aidl_instances();
        let camera_providers_hidl = vintf.camera_provider_hidl_instances();
        let gpu = probe_gpu(root, &vintf);
        let drm_card = discover_drm_card(root);
        let wifi_iface = discover_wifi_iface(root);
        let recommended_backend = resolve_auto_backend(facts, matched);

        TrebleProfile {
            facts: facts.clone(),
            recommended_backend,
            cpu_isa,
            vintf,
            thermal,
            power_supplies,
            backlight,
            camera_providers_aidl,
            camera_providers_hidl,
            gpu,
            drm_card,
            wifi_iface,
        }
    }

    /// Formats a multi-line human-readable report for `bridgectl treble`.
    pub fn format_report(&self) -> String {
        let mut out = String::new();
        out += &format!(
            "treble: recommended hw-backend={} (gpu={})\n",
            self.recommended_backend.name(),
            self.gpu.accel.recommended_gpu_mode()
        );
        out += &format!("cpu isa: {}\n", self.cpu_isa.summary_line());
        out += &format!(
            "vintf: {} manifest file(s), {} HAL declaration(s)\n",
            self.vintf.sources.len(),
            self.vintf.hals.len()
        );
        for (name, transport, instances) in self.vintf.subsystem_summary() {
            let inst_str = if instances.is_empty() {
                "-".to_owned()
            } else {
                instances.iter().take(3).cloned().collect::<Vec<_>>().join(", ")
            };
            out += &format!("  hal {:<16} {:<10} {}\n", name, transport.name(), inst_str);
        }
        out += &format!(
            "thermal: {} zone(s) total (cpu={}, gpu={}, ddr={}, soc={}, skin={}, battery={}, xo={})\n",
            self.thermal.total_zones,
            self.thermal.cpu,
            self.thermal.gpu,
            self.thermal.ddr,
            self.thermal.soc,
            self.thermal.skin,
            self.thermal.battery,
            self.thermal.xo
        );
        out += &format!(
            "power_supply: battery={}, chargers=[{}]\n",
            self.power_supplies.battery.as_deref().unwrap_or("none"),
            self.power_supplies.chargers.join(", ")
        );
        match &self.backlight {
            Some(bl) => {
                out += &format!(
                    "backlight: {} (max_brightness={}, class={})\n",
                    bl.brightness_path.display(),
                    bl.max_brightness,
                    bl.source.name()
                );
            }
            None => out += "backlight: none found under standard named Treble paths\n",
        }
        let cam_aidl = if self.camera_providers_aidl.is_empty() {
            "none".to_owned()
        } else {
            self.camera_providers_aidl.join(", ")
        };
        let cam_hidl = if self.camera_providers_hidl.is_empty() {
            "none".to_owned()
        } else {
            self.camera_providers_hidl.iter().map(|(_, fq)| fq.as_str()).collect::<Vec<_>>().join(", ")
        };
        out += &format!("camera: aidl=[{cam_aidl}], hidl=[{cam_hidl}]\n");
        out += &format!("gpu: {}\n", self.gpu.summary_line());
        if !self.gpu.vulkan_icds.is_empty() {
            out += &format!("vulkan icds: {}\n", self.gpu.vulkan_icds.join(", "));
        }
        match &self.drm_card {
            Some(c) => out += &format!("display drm: {} ({}, mode {})\n", c.card_path, c.connector, c.mode),
            None => out += "display drm: no connected built-in panel on /dev/dri/card0..7 (use display=shm)\n",
        }
        out += &format!("wifi: {}\n", self.wifi_iface.as_deref().unwrap_or("none"));
        out
    }
}
