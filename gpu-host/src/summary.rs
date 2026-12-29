// SPDX-License-Identifier: LGPL-3.0-or-later
//! The end of `--floor-report`: the verdict of each floor and the `asoft: key: value` block a script
//! can read. The keys and their words are stable (a new key may be added; a word is not renamed):
//!
//! ```text
//! asoft: report: 1
//! asoft: tool: asoft-gpu-host 0.1.0
//! asoft: kernel: <uname -r | unknown>
//! asoft: board-platform: <ro.board.platform | unknown>      (unknown also on plain Linux)
//! asoft: hardware: <ro.hardware | unknown>
//! asoft: soc-model: <ro.soc.model | unknown>
//! asoft: cpu: ok | no-lse | unknown | not-arm64
//! asoft: cpu-pac: yes | no | unknown
//! asoft: cpu-parts: <implementer/part name xN, ...>
//! asoft: node-mali0: yes | no | denied | error        (also node-kgsl, node-udmabuf, node-dma-heap-system)
//! asoft: node-dri: <names or none>
//! asoft: gpu-count: N
//! asoft: gpu: <name>                                   (the device the verdicts below are about)
//! asoft: gpu-driver: id=<ARM_PROPRIETARY|MESA_PANVK|...> name=<..> version=<..>
//! asoft: gpu-type: INTEGRATED_GPU | DISCRETE_GPU | CPU | ...
//! asoft: gpu-ids: vendor=0x13b5 device=0x...             (0x13b5 is ARM)
//! asoft: gpu-driver-info: <the driver's own info string | none>
//! asoft: gpu-api: <major.minor.patch>
//! asoft: gpu-full: pass | refused (<missing names>)
//! asoft: gpu-small: pass | refused (<missing names>) | unknown (<why>)
//! asoft: gpu-floor: full | small | refused (<missing names>)
//! asoft: draw: gpu-candidate | small-floor-only | cpu-only
//! asoft: exit: 0 | 1 | 2 | 3
//! ```
//!
//! `gpu-floor` is the best answer for the best device: `full` (metal2vulkan's floor, what the iOS 27
//! GPU route asks), else `small` (the small floor: M2V_SMALL_FLOOR, a watch-class guest), else
//! `refused`, with what the small floor lacks (what the full floor lacks, where the small floor could
//! not be decided).

use crate::sysinfo::{self, System};

/// The report's line format version (`asoft: report:`).
pub const REPORT_VERSION: u32 = 1;

/// The small floor's answer for one device.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum Small {
    Pass,
    Refused(Vec<String>),
    /// The small floor was not decided (the probe could not run); why.
    Unknown(String),
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Tier {
    Full,
    Small,
    Refused,
}

/// What the report learned of one physical device.
#[derive(Clone, Debug)]
pub struct GpuResult {
    pub index: usize,
    pub name: String,
    pub vendor_id: u32,
    pub device_id: u32,
    pub device_type: String,
    pub api: String,
    /// `ARM_PROPRIETARY`, `MESA_PANVK`, ... (Vulkan's VkDriverId, as ash prints it).
    pub driver_id: String,
    pub driver_name: String,
    pub driver_info: String,
    pub driver_version: u32,
    /// The runtime's refusal under the full floor (empty: it passes, and the device opened).
    pub full_missing: Vec<String>,
    pub small: Small,
}

impl GpuResult {
    pub fn tier(&self) -> Tier {
        if self.full_missing.is_empty() {
            Tier::Full
        } else if self.small == Small::Pass {
            Tier::Small
        } else {
            Tier::Refused
        }
    }
}

/// The device the summary is about: the first at the highest tier.
pub fn best(results: &[GpuResult]) -> Option<&GpuResult> {
    let rank = |t: Tier| match t {
        Tier::Full => 2,
        Tier::Small => 1,
        Tier::Refused => 0,
    };
    let mut pick: Option<&GpuResult> = None;
    for r in results {
        if pick.map_or(true, |p| rank(r.tier()) > rank(p.tier())) {
            pick = Some(r);
        }
    }
    pick
}

/// 0 the full floor passes, 3 only the small floor passes, 1 refused by both (a device was found),
/// 2 no loader, no instance or no device (decided by the caller, which has no result to give).
pub fn exit_code(results: &[GpuResult]) -> i32 {
    match best(results).map(GpuResult::tier) {
        Some(Tier::Full) => 0,
        Some(Tier::Small) => 3,
        Some(Tier::Refused) => 1,
        None => 2,
    }
}

fn clean(s: &str) -> String {
    s.chars().map(|c| if c.is_control() { ' ' } else { c }).collect::<String>().trim().to_string()
}

fn list(items: &[String]) -> String {
    if items.is_empty() {
        "nothing".to_string()
    } else {
        items.iter().map(|s| clean(s)).collect::<Vec<_>>().join(", ")
    }
}

/// `gpu-full` / `gpu-small` words.
pub fn full_word(r: &GpuResult) -> String {
    if r.full_missing.is_empty() {
        "pass".into()
    } else {
        format!("refused ({})", list(&r.full_missing))
    }
}

pub fn small_word(r: &GpuResult) -> String {
    match &r.small {
        Small::Pass => "pass".into(),
        Small::Refused(m) => format!("refused ({})", list(m)),
        Small::Unknown(why) => format!("unknown ({})", clean(why)),
    }
}

/// `gpu-floor` word.
pub fn floor_word(r: &GpuResult) -> String {
    match r.tier() {
        Tier::Full => "full".into(),
        Tier::Small => "small".into(),
        Tier::Refused => match &r.small {
            Small::Refused(m) => format!("refused ({})", list(m)),
            _ => format!("refused ({})", list(&r.full_missing)),
        },
    }
}

pub fn draw_word(tier: Option<Tier>) -> &'static str {
    match tier {
        Some(Tier::Full) => "gpu-candidate",
        Some(Tier::Small) => "small-floor-only",
        _ => "cpu-only",
    }
}

fn or_unknown(v: Option<&str>) -> String {
    v.map(clean).filter(|s| !s.is_empty()).unwrap_or_else(|| "unknown".into())
}

/// The block. `gpu_failure` is why there is no device to judge (no loader, no instance, no device).
pub fn lines(tool: &str, sys: &System, results: &[GpuResult], gpu_failure: Option<&str>) -> Vec<String> {
    let mut v: Vec<String> = Vec::new();
    let mut p = |k: &str, val: String| v.push(format!("asoft: {k}: {val}"));
    p("report", REPORT_VERSION.to_string());
    p("tool", tool.to_string());
    p("kernel", or_unknown(sys.kernel.as_deref()));
    p("board-platform", or_unknown(sysinfo::prop(&sys.props, "ro.board.platform")));
    p("hardware", or_unknown(sysinfo::prop(&sys.props, "ro.hardware")));
    p("soc-model", or_unknown(sysinfo::prop(&sys.props, "ro.soc.model")));
    p("cpu", sys.cpu.cpu_word().to_string());
    p("cpu-pac", sys.cpu.pac().word().to_string());
    p("cpu-parts", sysinfo::parts_summary(&sys.cpu.cores));
    for (key, path) in [
        ("node-mali0", "/dev/mali0"),
        ("node-kgsl", "/dev/kgsl-3d0"),
        ("node-udmabuf", "/dev/udmabuf"),
        ("node-dma-heap-system", "/dev/dma_heap/system"),
    ] {
        p(key, sys.node(path).map(|n| n.yes_no()).unwrap_or("unknown").to_string());
    }
    p("node-dri", if sys.dri.is_empty() { "none".to_string() } else { sys.dri.join(" ") });
    p("gpu-count", results.len().to_string());
    let tier = match best(results) {
        Some(r) => {
            p("gpu", clean(&r.name));
            p(
                "gpu-driver",
                format!("id={} name={} version={:#010x}", clean(&r.driver_id), if r.driver_name.is_empty() { "unknown".into() } else { clean(&r.driver_name) }, r.driver_version),
            );
            p("gpu-type", clean(&r.device_type));
            p("gpu-ids", format!("vendor={:#06x} device={:#06x}", r.vendor_id, r.device_id));
            p("gpu-driver-info", if r.driver_info.is_empty() { "none".into() } else { clean(&r.driver_info) });
            p("gpu-api", r.api.clone());
            p("gpu-full", full_word(r));
            p("gpu-small", small_word(r));
            p("gpu-floor", floor_word(r));
            Some(r.tier())
        }
        None => {
            let why = clean(gpu_failure.unwrap_or("no Vulkan physical device"));
            p("gpu", "none".into());
            p("gpu-full", format!("refused ({why})"));
            p("gpu-small", format!("refused ({why})"));
            p("gpu-floor", format!("refused ({why})"));
            None
        }
    };
    p("draw", draw_word(tier).to_string());
    p("exit", exit_code(results).to_string());
    v
}

#[cfg(test)]
mod tests {
    use super::*;

    fn gpu(full_missing: &[&str], small: Small) -> GpuResult {
        GpuResult {
            index: 0,
            name: "Mali-G78".into(),
            vendor_id: 0x13b5,
            device_id: 0,
            device_type: "INTEGRATED_GPU".into(),
            api: "1.1.0".into(),
            driver_id: "ARM_PROPRIETARY".into(),
            driver_name: "ARM proprietary".into(),
            driver_info: String::new(),
            driver_version: 0x1234,
            full_missing: full_missing.iter().map(|s| s.to_string()).collect(),
            small,
        }
    }

    fn sys() -> System {
        System {
            kernel: Some("5.10.1".into()),
            props: Some(vec![("ro.board.platform", "gs101".into()), ("ro.hardware", "oriole".into())]),
            cpu: sysinfo::CpuInfo { arm64: true, hwcap: Some(sysinfo::HWCAP_ATOMICS), ..Default::default() },
            nodes: vec![sysinfo::check_node("/definitely/not/here")],
            dri: vec![],
            dma_heaps: vec![],
        }
    }

    #[test]
    fn tiers_and_exit_codes() {
        let full = gpu(&[], Small::Pass);
        let small = gpu(&["a"], Small::Pass);
        let none = gpu(&["a"], Small::Refused(vec!["b".into()]));
        let unk = gpu(&["a"], Small::Unknown("probe died".into()));
        assert_eq!((full.tier(), small.tier(), none.tier(), unk.tier()), (Tier::Full, Tier::Small, Tier::Refused, Tier::Refused));
        assert_eq!(exit_code(&[full.clone()]), 0);
        assert_eq!(exit_code(&[small.clone()]), 3);
        assert_eq!(exit_code(&[none.clone()]), 1);
        assert_eq!(exit_code(&[]), 2);
        // The best device decides.
        assert_eq!(exit_code(&[none.clone(), small.clone()]), 3);
        assert_eq!(exit_code(&[none, small, full]), 0);
    }

    #[test]
    fn the_floor_word_names_what_the_small_floor_lacks() {
        let r = gpu(&["Vulkan 1.1.0, below 1.3", "shaderInt64"], Small::Refused(vec!["Vulkan 1.1.0, below 1.3".into()]));
        assert_eq!(floor_word(&r), "refused (Vulkan 1.1.0, below 1.3)");
        assert_eq!(full_word(&r), "refused (Vulkan 1.1.0, below 1.3, shaderInt64)");
        let u = gpu(&["x"], Small::Unknown("no probe".into()));
        assert_eq!(floor_word(&u), "refused (x)");
        assert_eq!(small_word(&u), "unknown (no probe)");
        assert_eq!(floor_word(&gpu(&["x"], Small::Pass)), "small");
    }

    #[test]
    fn the_block_has_stable_keys_in_order() {
        let l = lines("asoft-gpu-host 0.1.0", &sys(), &[gpu(&["x"], Small::Pass)], None);
        let keys: Vec<&str> = l.iter().map(|s| s.split(": ").nth(1).unwrap()).collect();
        assert_eq!(
            keys,
            vec![
                "report", "tool", "kernel", "board-platform", "hardware", "soc-model", "cpu", "cpu-pac", "cpu-parts", "node-mali0", "node-kgsl",
                "node-udmabuf", "node-dma-heap-system", "node-dri", "gpu-count", "gpu", "gpu-driver", "gpu-type", "gpu-ids", "gpu-driver-info", "gpu-api", "gpu-full", "gpu-small", "gpu-floor",
                "draw", "exit"
            ]
        );
        assert!(l.iter().all(|s| s.starts_with("asoft: ")));
        assert!(l.contains(&"asoft: cpu: ok".to_string()));
        assert!(l.contains(&"asoft: soc-model: unknown".to_string()));
        assert!(l.contains(&"asoft: gpu-floor: small".to_string()));
        assert!(l.contains(&"asoft: draw: small-floor-only".to_string()));
        assert!(l.contains(&"asoft: exit: 3".to_string()));
        assert!(l.contains(&"asoft: gpu-driver: id=ARM_PROPRIETARY name=ARM proprietary version=0x00001234".to_string()));
    }

    #[test]
    fn no_device_is_cpu_only_and_exit_2() {
        let l = lines("t", &sys(), &[], Some("no Vulkan loader"));
        assert!(l.contains(&"asoft: gpu-floor: refused (no Vulkan loader)".to_string()));
        assert!(l.contains(&"asoft: draw: cpu-only".to_string()));
        assert!(l.contains(&"asoft: exit: 2".to_string()));
        assert!(l.contains(&"asoft: gpu-count: 0".to_string()));
    }

    #[test]
    fn a_full_pass_is_a_gpu_candidate() {
        let l = lines("t", &sys(), &[gpu(&[], Small::Pass)], None);
        assert!(l.contains(&"asoft: gpu-full: pass".to_string()));
        assert!(l.contains(&"asoft: draw: gpu-candidate".to_string()));
    }
}
