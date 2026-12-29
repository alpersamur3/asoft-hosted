// SPDX-License-Identifier: LGPL-3.0-or-later
//! What `--floor-report` says of the phone around the GPU: the CPU (LSE atomics and pointer
//! authentication, which iOS 27 asks of it), the kernel, a few Android properties and the device nodes
//! the GPU routes use. Everything here only reads: `getauxval`, `/proc/cpuinfo`, `uname`, `getprop`
//! (when there is one), `stat` and `access` on device nodes (a node is never opened).

use std::collections::BTreeMap;
#[cfg(any(target_os = "linux", target_os = "android"))]
use std::ffi::CStr;
use std::path::Path;
use std::process::Command;

/// `HWCAP_ATOMICS` (arm64 `AT_HWCAP` bit 8): the LSE atomics (ARMv8.1).
pub const HWCAP_ATOMICS: u64 = 1 << 8;
/// `HWCAP_PACA` (bit 30): address authentication (PAC) is there.
pub const HWCAP_PACA: u64 = 1 << 30;
/// `HWCAP_PACG` (bit 31): generic authentication.
pub const HWCAP_PACG: u64 = 1 << 31;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Tri {
    Yes,
    No,
    Unknown,
}

impl Tri {
    pub fn word(self) -> &'static str {
        match self {
            Tri::Yes => "yes",
            Tri::No => "no",
            Tri::Unknown => "unknown",
        }
    }
}

/// What the CPU says of itself.
#[derive(Clone, Debug, Default)]
pub struct CpuInfo {
    /// Built for (and so running on) aarch64.
    pub arm64: bool,
    /// `getauxval(AT_HWCAP)` where it is the arm64 one.
    pub hwcap: Option<u64>,
    /// The `Features` line of /proc/cpuinfo (the first core that has one).
    pub features: Vec<String>,
    /// (implementer, part) of every core listed, as the text of /proc/cpuinfo has them ("0x41", "0xd05").
    pub cores: Vec<(String, String)>,
    /// Why /proc/cpuinfo gave nothing, when it did not.
    pub cpuinfo_error: Option<String>,
}

impl CpuInfo {
    /// LSE atomics: the hwcap bit, else the `atomics` feature word; unknown where neither source answered.
    pub fn lse(&self) -> Tri {
        if !self.arm64 {
            return Tri::Unknown;
        }
        if let Some(h) = self.hwcap {
            if h & HWCAP_ATOMICS != 0 {
                return Tri::Yes;
            }
        }
        if self.features.iter().any(|f| f == "atomics") {
            return Tri::Yes;
        }
        if self.hwcap.is_some() || !self.features.is_empty() {
            Tri::No
        } else {
            Tri::Unknown
        }
    }

    /// Pointer authentication: the hwcap bit, else the `paca` feature word.
    pub fn pac(&self) -> Tri {
        if !self.arm64 {
            return Tri::Unknown;
        }
        if let Some(h) = self.hwcap {
            if h & HWCAP_PACA != 0 {
                return Tri::Yes;
            }
        }
        if self.features.iter().any(|f| f == "paca") {
            return Tri::Yes;
        }
        if self.hwcap.is_some() || !self.features.is_empty() {
            Tri::No
        } else {
            Tri::Unknown
        }
    }

    /// The summary word of `asoft: cpu:`.
    pub fn cpu_word(&self) -> &'static str {
        if !self.arm64 {
            return "not-arm64";
        }
        match self.lse() {
            Tri::Yes => "ok",
            Tri::No => "no-lse",
            Tri::Unknown => "unknown",
        }
    }
}

/// The (implementer, part) of every core and the Features words of /proc/cpuinfo (arm64 layout:
/// `key<TAB>: value`, a blank line between cores).
pub fn parse_cpuinfo(text: &str) -> (Vec<(String, String)>, Vec<String>) {
    let mut cores = Vec::new();
    let mut features: Vec<String> = Vec::new();
    let (mut imp, mut part): (Option<String>, Option<String>) = (None, None);
    let flush = |imp: &mut Option<String>, part: &mut Option<String>, cores: &mut Vec<(String, String)>| {
        if let (Some(i), Some(p)) = (imp.take(), part.take()) {
            cores.push((i, p));
        }
        *imp = None;
        *part = None;
    };
    for line in text.lines() {
        if line.trim().is_empty() {
            flush(&mut imp, &mut part, &mut cores);
            continue;
        }
        let Some((k, v)) = line.split_once(':') else { continue };
        let (k, v) = (k.trim(), v.trim());
        match k {
            "CPU implementer" => imp = Some(v.to_ascii_lowercase()),
            "CPU part" => part = Some(v.to_ascii_lowercase()),
            "Features" if features.is_empty() => features = v.split_whitespace().map(str::to_string).collect(),
            _ => {}
        }
    }
    flush(&mut imp, &mut part, &mut cores);
    (cores, features)
}

/// ARM's part numbers (implementer 0x41) as Linux prints them.
pub fn part_name(implementer: &str, part: &str) -> Option<&'static str> {
    if implementer != "0x41" {
        return None;
    }
    Some(match part {
        "0xd03" => "Cortex-A53",
        "0xd04" => "Cortex-A35",
        "0xd05" => "Cortex-A55",
        "0xd07" => "Cortex-A57",
        "0xd08" => "Cortex-A72",
        "0xd09" => "Cortex-A73",
        "0xd0a" => "Cortex-A75",
        "0xd0b" => "Cortex-A76",
        "0xd0c" => "Neoverse-N1",
        "0xd0d" => "Cortex-A77",
        "0xd40" => "Neoverse-V1",
        "0xd41" => "Cortex-A78",
        "0xd42" => "Cortex-A78AE",
        "0xd43" => "Cortex-A65AE",
        "0xd44" => "Cortex-X1",
        "0xd46" => "Cortex-A510",
        "0xd47" => "Cortex-A710",
        "0xd48" => "Cortex-X2",
        "0xd49" => "Neoverse-N2",
        "0xd4a" => "Neoverse-E1",
        "0xd4b" => "Cortex-A78C",
        "0xd4c" => "Cortex-X1C",
        "0xd4d" => "Cortex-A715",
        "0xd4e" => "Cortex-X3",
        "0xd80" => "Cortex-A520",
        "0xd81" => "Cortex-A720",
        "0xd82" => "Cortex-X4",
        "0xd84" => "Neoverse-V3",
        "0xd85" => "Cortex-X925",
        "0xd87" => "Cortex-A725",
        _ => return None,
    })
}

/// "0x41/0xd05 Cortex-A55 x4, 0x41/0xd0d Cortex-A77 x4" (counts per distinct core type, in part order).
pub fn parts_summary(cores: &[(String, String)]) -> String {
    let mut count: BTreeMap<(&str, &str), usize> = BTreeMap::new();
    for (i, p) in cores {
        *count.entry((i.as_str(), p.as_str())).or_default() += 1;
    }
    if count.is_empty() {
        return "unknown".into();
    }
    count
        .iter()
        .map(|((i, p), n)| match part_name(i, p) {
            Some(name) => format!("{i}/{p} {name} x{n}"),
            None => format!("{i}/{p} x{n}"),
        })
        .collect::<Vec<_>>()
        .join(", ")
}

#[cfg(any(target_os = "linux", target_os = "android"))]
fn read_hwcap() -> Option<u64> {
    if !cfg!(target_arch = "aarch64") {
        return None;
    }
    // SAFETY: getauxval only reads the process's auxiliary vector.
    Some(unsafe { libc::getauxval(libc::AT_HWCAP) } as u64)
}

#[cfg(not(any(target_os = "linux", target_os = "android")))]
fn read_hwcap() -> Option<u64> {
    None
}

pub fn read_cpu() -> CpuInfo {
    let mut c = CpuInfo { arm64: cfg!(target_arch = "aarch64"), hwcap: read_hwcap(), ..Default::default() };
    match std::fs::read_to_string("/proc/cpuinfo") {
        Ok(t) => {
            let (cores, features) = parse_cpuinfo(&t);
            c.cores = cores;
            c.features = features;
        }
        Err(e) => c.cpuinfo_error = Some(e.to_string()),
    }
    c
}

/// `uname -r`.
pub fn kernel_release() -> Option<String> {
    #[cfg(any(target_os = "linux", target_os = "android"))]
    {
        // SAFETY: utsname is plain bytes; uname fills it with NUL-terminated strings.
        unsafe {
            let mut u: libc::utsname = std::mem::zeroed();
            if libc::uname(&mut u) != 0 {
                return None;
            }
            Some(CStr::from_ptr(u.release.as_ptr()).to_string_lossy().into_owned())
        }
    }
    #[cfg(not(any(target_os = "linux", target_os = "android")))]
    {
        None
    }
}

/// The Android properties the report names.
pub const PROPS: &[&str] = &[
    "ro.board.platform",
    "ro.hardware",
    "ro.soc.manufacturer",
    "ro.soc.model",
    "ro.hardware.vulkan",
    "ro.product.manufacturer",
    "ro.product.model",
    "ro.build.version.release",
    "ro.build.version.sdk",
];

/// `getprop` of each of [`PROPS`]; None where there is no `getprop` at all (a plain Linux), which is
/// skipped quietly. A property that is empty is left out.
pub fn read_props() -> Option<Vec<(&'static str, String)>> {
    let mut out = Vec::new();
    for (n, key) in PROPS.iter().enumerate() {
        match Command::new("getprop").arg(key).output() {
            Ok(o) => {
                let v = String::from_utf8_lossy(&o.stdout).trim().to_string();
                if !v.is_empty() {
                    out.push((*key, v));
                }
            }
            Err(e) if e.kind() == std::io::ErrorKind::NotFound && n == 0 => return None,
            Err(_) => {}
        }
    }
    // A getprop that answers nothing at all is not Android's: skip the section quietly.
    if out.is_empty() { None } else { Some(out) }
}

pub fn prop<'a>(props: &'a Option<Vec<(&'static str, String)>>, key: &str) -> Option<&'a str> {
    props.as_ref()?.iter().find(|(k, _)| *k == key).map(|(_, v)| v.as_str())
}

/// What one device node is, for the report.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Node {
    pub path: String,
    pub state: NodeState,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum NodeState {
    Absent,
    /// stat was refused (SELinux or permissions): the node may be there.
    Denied,
    /// There, with its kind, octal mode and what this process may do with it ("rw", "r", "w", "-").
    Present { kind: &'static str, mode: u32, access: &'static str },
    Error(String),
}

impl Node {
    pub fn yes_no(&self) -> &'static str {
        match self.state {
            NodeState::Absent => "no",
            NodeState::Denied => "denied",
            NodeState::Present { .. } => "yes",
            NodeState::Error(_) => "error",
        }
    }
    pub fn describe(&self) -> String {
        match &self.state {
            NodeState::Absent => "absent".into(),
            NodeState::Denied => "stat refused (permission denied): it may be there".into(),
            NodeState::Present { kind, mode, access } => format!("present ({kind}, mode {mode:04o}, this process can: {access})"),
            NodeState::Error(e) => format!("error: {e}"),
        }
    }
}

pub fn check_node(path: &str) -> Node {
    let state = match std::fs::metadata(path) {
        Ok(m) => {
            #[cfg(unix)]
            {
                use std::os::unix::fs::{FileTypeExt, PermissionsExt};
                let t = m.file_type();
                let kind = if t.is_char_device() {
                    "char device"
                } else if t.is_block_device() {
                    "block device"
                } else if t.is_dir() {
                    "directory"
                } else if t.is_symlink() {
                    "symlink"
                } else {
                    "file"
                };
                let c = std::ffi::CString::new(path).unwrap();
                // SAFETY: access() reads the path only.
                let (r, w) = unsafe { (libc::access(c.as_ptr(), libc::R_OK) == 0, libc::access(c.as_ptr(), libc::W_OK) == 0) };
                let access = match (r, w) {
                    (true, true) => "rw",
                    (true, false) => "r",
                    (false, true) => "w",
                    (false, false) => "-",
                };
                NodeState::Present { kind, mode: m.permissions().mode() & 0o7777, access }
            }
            #[cfg(not(unix))]
            {
                let _ = m;
                NodeState::Present { kind: "file", mode: 0, access: "-" }
            }
        }
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => NodeState::Absent,
        Err(e) if e.kind() == std::io::ErrorKind::PermissionDenied => NodeState::Denied,
        Err(e) => NodeState::Error(e.to_string()),
    };
    Node { path: path.to_string(), state }
}

/// The names in a directory, sorted (empty where it is absent or unreadable).
pub fn list_dir(path: &str) -> Vec<String> {
    let mut v: Vec<String> = match std::fs::read_dir(Path::new(path)) {
        Ok(rd) => rd.filter_map(|e| e.ok()).map(|e| e.file_name().to_string_lossy().into_owned()).collect(),
        Err(_) => Vec::new(),
    };
    v.sort();
    v
}

/// The fixed nodes of the report, in order.
pub const NODES: &[&str] = &["/dev/mali0", "/dev/kgsl-3d0", "/dev/udmabuf", "/dev/dma_heap/system"];

#[derive(Clone, Debug)]
pub struct System {
    pub kernel: Option<String>,
    pub props: Option<Vec<(&'static str, String)>>,
    pub cpu: CpuInfo,
    pub nodes: Vec<Node>,
    pub dri: Vec<String>,
    pub dma_heaps: Vec<String>,
}

pub fn collect() -> System {
    System {
        kernel: kernel_release(),
        props: read_props(),
        cpu: read_cpu(),
        nodes: NODES.iter().map(|p| check_node(p)).collect(),
        dri: list_dir("/dev/dri"),
        dma_heaps: list_dir("/dev/dma_heap"),
    }
}

impl System {
    pub fn node(&self, path: &str) -> Option<&Node> {
        self.nodes.iter().find(|n| n.path == path)
    }
}

/// The section of the report.
pub fn write_section(out: &mut dyn std::io::Write, s: &System) {
    let _ = writeln!(out, "system:");
    let _ = writeln!(out, "  kernel release: {}", s.kernel.as_deref().unwrap_or("unknown"));
    match &s.props {
        None => {
            let _ = writeln!(out, "  android properties: no getprop here (not Android)");
        }
        Some(p) => {
            for k in PROPS {
                let _ = writeln!(out, "  {k}: {}", p.iter().find(|(n, _)| n == k).map(|(_, v)| v.as_str()).unwrap_or("(not set)"));
            }
        }
    }
    let c = &s.cpu;
    let _ = writeln!(out, "cpu:");
    let _ = writeln!(out, "  built for {}", if c.arm64 { "aarch64" } else { "not aarch64 (the CPU rows below do not apply)" });
    match c.hwcap {
        Some(h) => {
            let _ = writeln!(
                out,
                "  AT_HWCAP {h:#018x}: HWCAP_ATOMICS (LSE) {}, HWCAP_PACA (pointer authentication) {}, HWCAP_PACG {}",
                if h & HWCAP_ATOMICS != 0 { "set" } else { "not set" },
                if h & HWCAP_PACA != 0 { "set" } else { "not set" },
                if h & HWCAP_PACG != 0 { "set" } else { "not set" },
            );
        }
        None => {
            let _ = writeln!(out, "  AT_HWCAP: not read (not an arm64 build)");
        }
    }
    match &c.cpuinfo_error {
        Some(e) => {
            let _ = writeln!(out, "  /proc/cpuinfo: could not be read ({e})");
        }
        None => {
            let _ = writeln!(out, "  /proc/cpuinfo Features: {}", if c.features.is_empty() { "(none listed)".to_string() } else { c.features.join(" ") });
            let _ = writeln!(out, "  cores: {} ({})", c.cores.len(), parts_summary(&c.cores));
        }
    }
    let _ = writeln!(out, "  LSE atomics: {}  (iOS 27 needs them on the CPU)", c.lse().word());
    let _ = writeln!(out, "  pointer authentication (PAC): {}  (information only: our iOS 27 also runs without it)", c.pac().word());
    let _ = writeln!(out, "device nodes:");
    for n in &s.nodes {
        let _ = writeln!(out, "  {}: {}", n.path, n.describe());
    }
    let _ = writeln!(out, "  /dev/dri: {}", if s.dri.is_empty() { "nothing listed".to_string() } else { s.dri.join(" ") });
    let _ = writeln!(out, "  /dev/dma_heap: {}", if s.dma_heaps.is_empty() { "nothing listed".to_string() } else { s.dma_heaps.join(" ") });
}

#[cfg(test)]
mod tests {
    use super::*;

    const A55_A77: &str = "processor\t: 0\nBogoMIPS\t: 26.00\nFeatures\t: fp asimd evtstrm aes pmull sha1 sha2 crc32 atomics fphp asimdhp cpuid asimdrdm lrcpc dcpop asimddp\nCPU implementer\t: 0x41\nCPU architecture: 8\nCPU variant\t: 0x0\nCPU part\t: 0xd05\nCPU revision\t: 0\n\nprocessor\t: 1\nFeatures\t: fp asimd\nCPU implementer\t: 0x41\nCPU part\t: 0xd05\n\nprocessor\t: 4\nCPU implementer\t: 0x41\nCPU part\t: 0xd0d\n";

    #[test]
    fn cpuinfo_gives_cores_and_the_first_features_line() {
        let (cores, features) = parse_cpuinfo(A55_A77);
        assert_eq!(cores.len(), 3);
        assert_eq!(cores[0], ("0x41".to_string(), "0xd05".to_string()));
        assert!(features.contains(&"atomics".to_string()));
        assert_eq!(features.len(), 16);
        assert_eq!(parts_summary(&cores), "0x41/0xd05 Cortex-A55 x2, 0x41/0xd0d Cortex-A77 x1");
    }

    #[test]
    fn an_unknown_implementer_prints_numbers_only() {
        let cores = vec![("0x53".to_string(), "0x001".to_string())];
        assert_eq!(parts_summary(&cores), "0x53/0x001 x1");
        assert_eq!(parts_summary(&[]), "unknown");
    }

    fn arm(hwcap: Option<u64>, feats: &[&str]) -> CpuInfo {
        CpuInfo { arm64: true, hwcap, features: feats.iter().map(|s| s.to_string()).collect(), ..Default::default() }
    }

    #[test]
    fn lse_comes_from_the_hwcap_bit_or_the_feature_word() {
        assert_eq!(arm(Some(HWCAP_ATOMICS | 1), &[]).cpu_word(), "ok");
        assert_eq!(arm(Some(1), &["fp", "atomics"]).cpu_word(), "ok");
        assert_eq!(arm(Some(1), &["fp"]).cpu_word(), "no-lse");
        assert_eq!(arm(None, &[]).cpu_word(), "unknown");
        assert_eq!(arm(None, &["asimd"]).cpu_word(), "no-lse");
    }

    #[test]
    fn pac_comes_from_the_hwcap_bit_or_the_feature_word() {
        assert_eq!(arm(Some(HWCAP_PACA), &[]).pac(), Tri::Yes);
        assert_eq!(arm(Some(HWCAP_ATOMICS), &["paca"]).pac(), Tri::Yes);
        assert_eq!(arm(Some(HWCAP_ATOMICS), &[]).pac(), Tri::No);
    }

    #[test]
    fn a_non_arm_cpu_is_not_judged() {
        let c = CpuInfo { arm64: false, ..Default::default() };
        assert_eq!(c.cpu_word(), "not-arm64");
        assert_eq!(c.pac(), Tri::Unknown);
    }

    #[test]
    fn a_missing_node_is_absent_and_a_directory_is_present() {
        assert_eq!(check_node("/definitely/not/here").state, NodeState::Absent);
        assert_eq!(check_node("/definitely/not/here").yes_no(), "no");
        #[cfg(unix)]
        assert_eq!(check_node("/").yes_no(), "yes");
    }
}
