// SPDX-License-Identifier: MIT
//! Pure, host-testable `crosvm` command planner and strict preflight safety gate for native EL1 XNU
//! (generic `/dev/kvm` primary + Project Treble HAL bridging, Qualcomm `/dev/gunyah` workaround).

use crate::config::{GunyahGpu, HwBackend, RunnerConfig, MAX_VCPUS, MIN_MEM_MIB};
use crate::imageset::ValidatedImageSet;
use crate::EXIT_REFUSED;
use onebridges::hw::gunyah::{GunyahProbe, GunyahVerdict, HypervisorKind, LOCKED_FIRMWARE_MSG};
use std::fs;
use std::os::unix::fs::PermissionsExt;
use xh_core::fs as xfs;

/// Upper cap for auto-sized native VM memory (12 GiB, matching iPhone18,2 DRAM).
const AUTO_MEM_MAX_MIB: u64 = 12288;

/// Project Treble host bridge helper binaries checked under `<runtime>/bin`.
pub const TREBLE_HELPERS: &[&str] = &["oneios-display", "oneios-audio", "oneios-camera", "oneios-encoder"];

/// Resolved GPU configuration for the `crosvm` command line.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ResolvedGpu {
    /// Qualcomm Gunyah cross-domain sharing via `/dev/gunyah_share` + `/dev/udmabuf`.
    Share,
    /// Generic KVM virtio-gpu cross-domain sharing via standard `/dev/udmabuf` (no `gunyah_host_share`).
    VirtioUdmabuf,
    /// Generic KVM virtio-gpu via standard DRM/virglrenderer without `udmabuf` or `gunyah_host_share`.
    VirtioDrm,
    /// GPU acceleration disabled.
    None,
}

impl ResolvedGpu {
    pub fn as_str(self) -> &'static str {
        match self {
            ResolvedGpu::Share => "share",
            ResolvedGpu::VirtioUdmabuf => "virtio-udmabuf",
            ResolvedGpu::VirtioDrm => "virtio-drm",
            ResolvedGpu::None => "none",
        }
    }
}

/// Preflight refusal with exit code (`EXIT_REFUSED = 2`) and diagnostic message.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct PreflightError {
    pub code: i32,
    pub reason: String,
}

impl PreflightError {
    pub fn refused(reason: impl Into<String>) -> Self {
        PreflightError { code: EXIT_REFUSED, reason: reason.into() }
    }
}

/// Deterministic `crosvm run` launch plan produced by [`build_plan`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct CrosvmPlan {
    pub hypervisor: HypervisorKind,
    pub hw_backend: HwBackend,
    pub treble_helpers: Vec<String>,
    pub program: String,
    pub args: Vec<String>,
    pub env: Vec<(String, String)>,
    pub mem_mib: u64,
    pub vcpus: u32,
    pub gpu: ResolvedGpu,
    pub socket_path: String,
    pub console_log: String,
    pub warnings: Vec<String>,
}

/// Runs strict preflight checks and constructs a deterministic `crosvm run` command plan.
pub fn build_plan(
    cfg: &RunnerConfig,
    probe: &GunyahProbe,
    img: &ValidatedImageSet,
) -> Result<CrosvmPlan, PreflightError> {
    let mut warnings = cfg.warnings.clone();
    let custom_crosvm = resolve_custom_crosvm(cfg.crosvm.as_deref())?;

    // 1. Resolve effective hypervisor (`kvm` primary, `gunyah` workaround) and run preflight safety gates.
    let hypervisor = cfg.resolve_hypervisor(probe).map_err(PreflightError::refused)?;
    match hypervisor {
        HypervisorKind::Kvm => {
            let kvm_rw = probe.devices.kvm.present && probe.devices.kvm.readable && probe.devices.kvm.writable;
            if !kvm_rw && cfg.force && cfg.dry_run {
                warnings.push("forced dry-run override: /dev/kvm not R/W; planning KVM command anyway".to_owned());
            }
        }
        HypervisorKind::Gunyah => {
            let (gunyah_verdict, gunyah_reason, _) = probe.gunyah_preflight();
            match gunyah_verdict {
                GunyahVerdict::BlockedLockedFirmware => {
                    warnings.push(format!("forced dry-run override on locked firmware: {LOCKED_FIRMWARE_MSG}"));
                }
                GunyahVerdict::Unavailable => {
                    warnings.push(format!("gunyah-force=1 overriding unavailable host: {gunyah_reason}"));
                }
                GunyahVerdict::NeedsModules => {
                    warnings.push(format!("gunyah-force=1 overriding missing modules: {gunyah_reason}"));
                }
                GunyahVerdict::LowHugepages => {
                    warnings.push(format!("gunyah-force=1 overriding low hugepage pool: {gunyah_reason}"));
                }
                GunyahVerdict::Ready | GunyahVerdict::NeedsCrosvm => {}
            }
        }
        HypervisorKind::None => {
            return Err(PreflightError::refused(format!(
                "preflight refused: {}; use xnuhost (default backend)",
                probe.reason
            )));
        }
    }

    let program = if let Some(p) = custom_crosvm {
        p
    } else if let Some(p) = probe.crosvm.path.as_ref().filter(|_| probe.crosvm.executable) {
        p.clone()
    } else if cfg.force && cfg.dry_run {
        warnings.push("gunyah-force=1 dry-run: using placeholder crosvm binary path".to_owned());
        "crosvm".to_owned()
    } else {
        return Err(PreflightError::refused(format!(
            "preflight refused: no executable crosvm binary found (checked: {}); install crosvm or use xnuhost",
            probe.crosvm.checked_paths.join(", ")
        )));
    };

    // 2. Guest RAM sizing: MemAvailable - reserve on KVM (no hugepages required); 2 MiB hugepages - reserve on Gunyah.
    let mem_mib = resolve_mem_mib(cfg, probe, hypervisor, &mut warnings)?;

    // 3. vCPU count (auto from online host CPUs capped at 8).
    let vcpus = resolve_vcpus(cfg);

    // 4. GPU flags (KVM uses standard udmabuf/DRM without gunyah_host_share; Gunyah uses gunyah_share + udmabuf).
    let gpu = resolve_gpu(cfg, probe, hypervisor, &mut warnings)?;

    // 5. Discover Project Treble host bridge helpers in `<runtime>/bin`.
    let treble_helpers = discover_treble_helpers(&cfg.runtime);

    // 6. Session paths.
    let session_base = if cfg.session.is_empty() { "." } else { cfg.session.trim_end_matches('/') };
    let socket_path = format!("{session_base}/crosvm.sock");
    let console_log = format!("{session_base}/gunyah-console.log");

    // 7. Deterministic crosvm argv & Project Treble / GPU env.
    let mut args = vec![
        "run".to_owned(),
        "--hypervisor".to_owned(),
        hypervisor.name().to_owned(),
        "--mem".to_owned(),
        mem_mib.to_string(),
        "--cpus".to_owned(),
        vcpus.to_string(),
        "--socket".to_owned(),
        socket_path.clone(),
        "--serial".to_owned(),
        format!("type=file,path={console_log},hardware=virtio-console,console=true"),
        "--block".to_owned(),
        format!("path={},ro=true", img.os_img),
        "--block".to_owned(),
        format!("path={},ro=true", img.systemos_img),
        "--block".to_owned(),
        format!("path={},ro=true", img.app_img),
        "--block".to_owned(),
        format!("path={},ro=false", img.data_img),
    ];

    let mut env = vec![("ONEIOS_HW_BACKEND".to_owned(), cfg.hw_backend.as_str().to_owned())];
    match gpu {
        ResolvedGpu::Share => {
            args.push("--gpu".to_owned());
            args.push("backend=virglrenderer,context-types=cross-domain,udmabuf=true".to_owned());
            env.push(("ONEIOS_GUNYAH_SHARE".to_owned(), "/dev/gunyah_share".to_owned()));
            env.push(("ONEIOS_UDMABUF".to_owned(), "/dev/udmabuf".to_owned()));
        }
        ResolvedGpu::VirtioUdmabuf => {
            args.push("--gpu".to_owned());
            args.push("backend=virglrenderer,context-types=cross-domain,udmabuf=true".to_owned());
            env.push(("ONEIOS_UDMABUF".to_owned(), "/dev/udmabuf".to_owned()));
        }
        ResolvedGpu::VirtioDrm => {
            args.push("--gpu".to_owned());
            args.push("backend=virglrenderer,context-types=cross-domain".to_owned());
        }
        ResolvedGpu::None => {}
    }

    if let Some(dtb) = &cfg.dtb {
        args.push("--device-tree-overlay".to_owned());
        args.push(dtb.clone());
    }
    if let Some(params) = &cfg.params {
        args.push("--params".to_owned());
        args.push(params.clone());
    }

    // Kernel image positional argument last.
    args.push(img.kernel.clone());

    if let Some(seed) = &img.data_seed {
        warnings.push(format!("data.img not yet present; would seed from {seed}"));
    }

    Ok(CrosvmPlan {
        hypervisor,
        hw_backend: cfg.hw_backend,
        treble_helpers,
        program,
        args,
        env,
        mem_mib,
        vcpus,
        gpu,
        socket_path,
        console_log,
        warnings,
    })
}

fn resolve_gpu(
    cfg: &RunnerConfig,
    probe: &GunyahProbe,
    hypervisor: HypervisorKind,
    warnings: &mut Vec<String>,
) -> Result<ResolvedGpu, PreflightError> {
    match hypervisor {
        HypervisorKind::Kvm => match cfg.gpu {
            GunyahGpu::None => Ok(ResolvedGpu::None),
            GunyahGpu::Auto => {
                if probe.devices.udmabuf.present {
                    Ok(ResolvedGpu::VirtioUdmabuf)
                } else {
                    Ok(ResolvedGpu::VirtioDrm)
                }
            }
            GunyahGpu::Share => {
                if !probe.devices.udmabuf.present {
                    if !cfg.force {
                        return Err(PreflightError::refused(
                            "preflight refused: gunyah-gpu=share on KVM requires /dev/udmabuf",
                        ));
                    }
                    warnings.push("gunyah-force=1: requesting KVM udmabuf GPU share without /dev/udmabuf".to_owned());
                }
                Ok(ResolvedGpu::VirtioUdmabuf)
            }
        },
        HypervisorKind::Gunyah => {
            let share_ready = probe.devices.gunyah_share.present && probe.devices.udmabuf.present;
            match cfg.gpu {
                GunyahGpu::None => Ok(ResolvedGpu::None),
                GunyahGpu::Auto => {
                    if share_ready {
                        Ok(ResolvedGpu::Share)
                    } else {
                        Ok(ResolvedGpu::None)
                    }
                }
                GunyahGpu::Share => {
                    if !share_ready {
                        if !cfg.force {
                            return Err(PreflightError::refused(
                                "preflight refused: gunyah-gpu=share requires both /dev/gunyah_share and /dev/udmabuf",
                            ));
                        }
                        warnings.push(
                            "gunyah-force=1: requesting GPU share without /dev/gunyah_share or /dev/udmabuf".to_owned(),
                        );
                    }
                    Ok(ResolvedGpu::Share)
                }
            }
        }
        HypervisorKind::None => Ok(ResolvedGpu::None),
    }
}

/// Discovers executable Project Treble host bridge helpers in `<runtime>/bin`.
pub fn discover_treble_helpers(runtime_dir: &str) -> Vec<String> {
    if runtime_dir.is_empty() {
        return Vec::new();
    }
    let base = runtime_dir.trim_end_matches('/');
    let mut found = Vec::new();
    for name in TREBLE_HELPERS {
        let path = format!("{base}/bin/{name}");
        if let Ok(meta) = fs::metadata(&path) {
            if meta.is_file() && meta.permissions().mode() & 0o111 != 0 {
                found.push(path);
            }
        }
    }
    found
}

fn resolve_custom_crosvm(path: Option<&str>) -> Result<Option<String>, PreflightError> {
    let Some(p) = path else {
        return Ok(None);
    };
    let meta = fs::metadata(p).map_err(|e| PreflightError::refused(format!("gunyah-crosvm {p:?} not found: {e}")))?;
    if !meta.is_file() || meta.permissions().mode() & 0o111 == 0 {
        return Err(PreflightError::refused(format!("gunyah-crosvm {p:?} is not an executable file")));
    }
    Ok(Some(p.to_owned()))
}

fn resolve_mem_mib(
    cfg: &RunnerConfig,
    probe: &GunyahProbe,
    hypervisor: HypervisorKind,
    warnings: &mut Vec<String>,
) -> Result<u64, PreflightError> {
    let reserve_mib = cfg.ram_session_reserve >> 20;
    if hypervisor == HypervisorKind::Kvm {
        // KVM uses standard host pages from MemAvailable minus ram-session-reserve (no 2 MiB hugepage pool required).
        let budget = probe.memory.mem_available_mib.saturating_sub(reserve_mib) & !1;
        return match cfg.mem_mib {
            None => {
                if budget >= MIN_MEM_MIB {
                    Ok(budget.min(AUTO_MEM_MAX_MIB) & !1)
                } else if cfg.force && cfg.dry_run {
                    warnings.push(format!(
                        "forced dry-run: KVM MemAvailable budget ({budget} MiB after {reserve_mib} MiB reserve) below {MIN_MEM_MIB} MiB; using 2048 MiB placeholder"
                    ));
                    Ok(2048)
                } else {
                    Err(PreflightError::refused(format!(
                        "preflight refused: available KVM RAM budget is {budget} MiB after keeping {reserve_mib} MiB ram-session-reserve (MemAvailable={} MiB, need at least {MIN_MEM_MIB} MiB); use xnuhost",
                        probe.memory.mem_available_mib
                    )))
                }
            }
            Some(requested) => {
                let aligned = (requested & !1).max(MIN_MEM_MIB);
                if probe.memory.mem_available_mib > 0 && aligned > budget {
                    if budget >= MIN_MEM_MIB {
                        warnings.push(format!(
                            "gunyah-mem-mib={requested} capped to {budget} MiB (MemAvailable={} MiB minus ram-session-reserve={reserve_mib} MiB)",
                            probe.memory.mem_available_mib
                        ));
                        Ok(budget)
                    } else if cfg.force && cfg.dry_run {
                        warnings.push(format!(
                            "forced dry-run: keeping gunyah-mem-mib={aligned} despite KVM budget {budget} MiB"
                        ));
                        Ok(aligned)
                    } else {
                        Err(PreflightError::refused(format!(
                            "preflight refused: gunyah-mem-mib={requested} exceeds available KVM RAM budget {budget} MiB after {reserve_mib} MiB ram-session-reserve; use xnuhost"
                        )))
                    }
                } else {
                    Ok(aligned)
                }
            }
        };
    }

    let hp_budget = probe.memory.total_2m_mib.saturating_sub(reserve_mib);
    let avail_budget = if probe.memory.mem_available_mib > 0 {
        probe.memory.mem_available_mib.saturating_sub(reserve_mib)
    } else {
        hp_budget
    };
    // Gunyah maps memory in 2 MiB blocks; align budget down to a 2 MiB boundary.
    let budget = hp_budget.min(avail_budget) & !1;

    match cfg.mem_mib {
        None => {
            if budget >= MIN_MEM_MIB {
                Ok(budget.min(AUTO_MEM_MAX_MIB) & !1)
            } else if cfg.force && cfg.dry_run {
                warnings.push(format!(
                    "forced dry-run: hugepage budget ({budget} MiB after {reserve_mib} MiB reserve) below {MIN_MEM_MIB} MiB; using 2048 MiB placeholder"
                ));
                Ok(2048)
            } else {
                Err(PreflightError::refused(format!(
                    "preflight refused: available 2 MiB hugepage budget is {budget} MiB after keeping {reserve_mib} MiB ram-session-reserve (need at least {MIN_MEM_MIB} MiB); use xnuhost"
                )))
            }
        }
        Some(requested) => {
            let aligned = (requested & !1).max(MIN_MEM_MIB);
            if probe.memory.total_2m_mib > 0 && aligned > budget {
                if budget >= MIN_MEM_MIB {
                    warnings.push(format!(
                        "gunyah-mem-mib={requested} capped to {budget} MiB (total_2m={} MiB minus ram-session-reserve={reserve_mib} MiB)",
                        probe.memory.total_2m_mib
                    ));
                    Ok(budget)
                } else if cfg.force && cfg.dry_run {
                    warnings
                        .push(format!("forced dry-run: keeping gunyah-mem-mib={aligned} despite budget {budget} MiB"));
                    Ok(aligned)
                } else {
                    Err(PreflightError::refused(format!(
                        "preflight refused: gunyah-mem-mib={requested} exceeds available budget {budget} MiB after {reserve_mib} MiB ram-session-reserve; use xnuhost"
                    )))
                }
            } else {
                Ok(aligned)
            }
        }
    }
}

/// Counts online host CPUs from `<host_root>/sys/devices/system/cpu/online` (or `available_parallelism`), capped at 8.
pub fn resolve_vcpus(cfg: &RunnerConfig) -> u32 {
    if let Some(n) = cfg.vcpus {
        return n.clamp(1, MAX_VCPUS);
    }
    let online_path = if cfg.host_root.is_empty() {
        "/sys/devices/system/cpu/online".to_owned()
    } else {
        format!("{}/sys/devices/system/cpu/online", cfg.host_root.trim_end_matches('/'))
    };
    let count = xfs::read_text(&online_path)
        .and_then(|s| parse_cpu_list_count(&s))
        .unwrap_or_else(|| std::thread::available_parallelism().map_or(4, |n| n.get() as u32));
    count.clamp(1, MAX_VCPUS)
}

/// Parses a Linux cpulist string such as `"0-7"` or `"0-3,6-7"` into its CPU count.
pub fn parse_cpu_list_count(list: &str) -> Option<u32> {
    let mut total = 0u32;
    for part in list.trim().split(',') {
        let part = part.trim();
        if part.is_empty() {
            continue;
        }
        if let Some((a, b)) = part.split_once('-') {
            let start = a.trim().parse::<u32>().ok()?;
            let end = b.trim().parse::<u32>().ok()?;
            if end < start {
                return None;
            }
            total = total.saturating_add(end - start + 1);
        } else {
            let _ = part.parse::<u32>().ok()?;
            total = total.saturating_add(1);
        }
    }
    (total > 0).then_some(total)
}

impl CrosvmPlan {
    /// Formats a clean redacted command plan suitable for logs and `--dry-run`.
    pub fn format_plan(&self) -> String {
        let mut out = String::new();
        out += &format!(
            "oneios-gunyah: plan: mem={} MiB vcpus={} gpu={} hypervisor={} hw_backend={} socket={} console={}\n",
            self.mem_mib,
            self.vcpus,
            self.gpu.as_str(),
            self.hypervisor.name(),
            self.hw_backend.as_str(),
            self.socket_path,
            self.console_log
        );
        out += &format!(
            "oneios-gunyah: treble: hw_backend={} helpers={}\n",
            self.hw_backend.as_str(),
            if self.treble_helpers.is_empty() { "(none)".to_owned() } else { self.treble_helpers.join(", ") }
        );
        for w in &self.warnings {
            out += &format!("oneios-gunyah: warning: {w}\n");
        }
        for (k, v) in &self.env {
            let shown = if is_sensitive_key(k) { "<redacted>" } else { v.as_str() };
            out += &format!("oneios-gunyah: env: {k}={shown}\n");
        }
        let mut cmd = shell_quote(&self.program);
        for arg in &self.args {
            cmd.push(' ');
            cmd.push_str(&shell_quote(arg));
        }
        out += &format!("oneios-gunyah: cmd: {cmd}\n");
        out
    }
}

fn is_sensitive_key(k: &str) -> bool {
    let up = k.to_ascii_uppercase();
    up.contains("SECRET") || up.contains("TOKEN") || up.contains("PASSWORD") || up.contains("KEY")
}

fn shell_quote(s: &str) -> String {
    if !s.is_empty() && s.bytes().all(|b| b.is_ascii_alphanumeric() || b"-_./=,:+@".contains(&b)) {
        s.to_owned()
    } else {
        format!("'{}'", s.replace('\'', "'\\''"))
    }
}
