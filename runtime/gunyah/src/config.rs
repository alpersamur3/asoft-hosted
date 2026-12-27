// SPDX-License-Identifier: MIT
//! CLI parsing and layered `xnuhost.conf` configuration for `oneios-gunyah` (Session ABI 1).

use onebridges::hw::gunyah::{is_safe_path, GunyahProbe, GunyahVerdict, HypervisorKind, ProbeOptions};
use std::collections::BTreeSet;
use std::fs;
use std::io::{BufRead, BufReader};
use std::path::Path;
use xh_core::parse;

/// Default host memory headroom kept for One UI and the way back (`1536 MiB`, matching `xnuhost`).
pub const DEFAULT_RAM_SESSION_RESERVE: u64 = 1536 << 20;

/// Maximum vCPU count allowed for a native EL1 iOS guest.
pub const MAX_VCPUS: u32 = 8;

/// Minimum guest memory in MiB.
pub const MIN_MEM_MIB: u64 = 512;

/// Maximum guest memory in MiB.
pub const MAX_MEM_MIB: u64 = 32768;

/// Selected VM backend setting (`vm-backend=xnuhost|auto|kvm|gunyah`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum VmBackend {
    Xnuhost,
    Auto,
    Kvm,
    Gunyah,
}

impl VmBackend {
    pub fn parse(s: &str) -> Option<Self> {
        match s {
            "xnuhost" => Some(VmBackend::Xnuhost),
            "auto" => Some(VmBackend::Auto),
            "kvm" => Some(VmBackend::Kvm),
            "gunyah" => Some(VmBackend::Gunyah),
            _ => None,
        }
    }

    pub fn as_str(self) -> &'static str {
        match self {
            VmBackend::Xnuhost => "xnuhost",
            VmBackend::Auto => "auto",
            VmBackend::Kvm => "kvm",
            VmBackend::Gunyah => "gunyah",
        }
    }
}

/// Host hardware bridge backend (`hw-backend=auto|treble|samsung`) for native EL1 XNU sessions.
///
/// Defaults to `auto` inside the native VM runner so non-Samsung devices automatically bridge to
/// Project Treble host HALs while preserving explicit `treble` or `samsung` overrides.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum HwBackend {
    #[default]
    Auto,
    Treble,
    Samsung,
}

impl HwBackend {
    pub fn parse(s: &str) -> Option<Self> {
        match s {
            "auto" => Some(HwBackend::Auto),
            "treble" => Some(HwBackend::Treble),
            "samsung" => Some(HwBackend::Samsung),
            _ => None,
        }
    }

    pub fn as_str(self) -> &'static str {
        match self {
            HwBackend::Auto => "auto",
            HwBackend::Treble => "treble",
            HwBackend::Samsung => "samsung",
        }
    }
}

/// Session mode passed via `--mode` / `ONEIOS_MODE`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum RunMode {
    Hosted,
    Takeover,
    Gunyah,
}

impl RunMode {
    pub fn parse(s: &str) -> Option<Self> {
        match s {
            "hosted" => Some(RunMode::Hosted),
            "takeover" => Some(RunMode::Takeover),
            "gunyah" => Some(RunMode::Gunyah),
            _ => None,
        }
    }

    pub fn as_str(self) -> &'static str {
        match self {
            RunMode::Hosted => "hosted",
            RunMode::Takeover => "takeover",
            RunMode::Gunyah => "gunyah",
        }
    }
}

/// GPU sharing mode (`gunyah-gpu=auto|share|none`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum GunyahGpu {
    Auto,
    Share,
    None,
}

impl GunyahGpu {
    pub fn parse(s: &str) -> Option<Self> {
        match s {
            "auto" => Some(GunyahGpu::Auto),
            "share" => Some(GunyahGpu::Share),
            "none" => Some(GunyahGpu::None),
            _ => None,
        }
    }

    pub fn as_str(self) -> &'static str {
        match self {
            GunyahGpu::Auto => "auto",
            GunyahGpu::Share => "share",
            GunyahGpu::None => "none",
        }
    }
}

/// Parsed CLI subcommand.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum Command {
    Probe { json: bool, opts: ProbeOptions },
    Check(RunnerConfig),
    Run(RunnerConfig),
    Help,
}

/// Error from CLI or configuration parsing.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ConfigError {
    pub message: String,
    pub usage: bool,
}

impl ConfigError {
    pub fn new(message: impl Into<String>) -> Self {
        ConfigError { message: message.into(), usage: false }
    }

    pub fn with_usage(mut self) -> Self {
        self.usage = true;
        self
    }
}

/// Resolved configuration for `oneios-gunyah check` or `run` (or direct Session ABI 1 invocation).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct RunnerConfig {
    pub session_abi: u32,
    pub mode: RunMode,
    pub runtime: String,
    pub image: String,
    pub data: String,
    pub session: String,
    pub vm_backend: VmBackend,
    pub hw_backend: HwBackend,
    /// `None` means `auto` (bounded by MemAvailable on KVM or 2 MiB hugepages on Gunyah, minus `ram_session_reserve`).
    pub mem_mib: Option<u64>,
    /// `None` means `auto` (online host CPUs capped at 8).
    pub vcpus: Option<u32>,
    pub crosvm: Option<String>,
    pub kernel: Option<String>,
    pub dtb: Option<String>,
    pub params: Option<String>,
    pub force: bool,
    pub dry_run: bool,
    pub gpu: GunyahGpu,
    pub ram_session_reserve: u64,
    pub host_device: String,
    pub host_props: String,
    pub host_root: String,
    pub extra_configs: Vec<String>,
    pub cli_sets: Vec<(String, String)>,
    pub given: BTreeSet<String>,
    pub warnings: Vec<String>,
}

impl Default for RunnerConfig {
    fn default() -> Self {
        RunnerConfig {
            session_abi: 1,
            mode: RunMode::Gunyah,
            runtime: String::new(),
            image: String::new(),
            data: String::new(),
            session: String::new(),
            vm_backend: VmBackend::Auto,
            hw_backend: HwBackend::Auto,
            mem_mib: None,
            vcpus: None,
            crosvm: None,
            kernel: None,
            dtb: None,
            params: None,
            force: false,
            dry_run: false,
            gpu: GunyahGpu::Auto,
            ram_session_reserve: DEFAULT_RAM_SESSION_RESERVE,
            host_device: String::new(),
            host_props: String::new(),
            host_root: String::new(),
            extra_configs: Vec::new(),
            cli_sets: Vec::new(),
            given: BTreeSet::new(),
            warnings: Vec::new(),
        }
    }
}

impl RunnerConfig {
    /// Builds [`ProbeOptions`] matching this runner configuration.
    pub fn probe_options(&self) -> ProbeOptions {
        ProbeOptions {
            host_device: self.host_device.clone(),
            host_props: self.host_props.clone(),
            host_root: self.host_root.clone(),
            runtime_dir: self.runtime.clone(),
        }
    }

    /// Resolves the effective hypervisor (`HypervisorKind::Kvm` or `HypervisorKind::Gunyah`) for this runner
    /// configuration against `probe`.
    ///
    /// - `vm-backend=xnuhost` refuses (directing caller to `xnuhost`).
    /// - `vm-backend=kvm` requires `/dev/kvm` R/W (refuses if absent).
    /// - `vm-backend=gunyah` requires `/dev/gunyah` and Gunyah preflight (refuses locked S24 Ultra unless forced).
    /// - `vm-backend=auto` prefers KVM when `/dev/kvm` is R/W, else Gunyah if ready, else refuses directing to `xnuhost`.
    pub fn resolve_hypervisor(&self, probe: &GunyahProbe) -> Result<HypervisorKind, String> {
        let kvm_rw = probe.devices.kvm.present && probe.devices.kvm.readable && probe.devices.kvm.writable;
        match self.vm_backend {
            VmBackend::Xnuhost => {
                Err("preflight refused: vm-backend=xnuhost is configured; launch xnuhost (default backend) instead"
                    .to_owned())
            }
            VmBackend::Kvm => {
                if kvm_rw || (self.force && self.dry_run) {
                    Ok(HypervisorKind::Kvm)
                } else if probe.devices.kvm.present {
                    Err(
                        "preflight refused: vm-backend=kvm requires read/write access to /dev/kvm; run as root or use xnuhost"
                            .to_owned(),
                    )
                } else {
                    Err(
                        "preflight refused: vm-backend=kvm requires /dev/kvm, which is not present on this host; use vm-backend=auto or xnuhost"
                            .to_owned(),
                    )
                }
            }
            VmBackend::Gunyah => check_gunyah_preflight(self, probe),
            VmBackend::Auto => {
                if kvm_rw {
                    Ok(HypervisorKind::Kvm)
                } else if probe.devices.gunyah.present {
                    check_gunyah_preflight(self, probe)
                } else if self.force && self.dry_run {
                    Ok(HypervisorKind::Kvm)
                } else {
                    Err(format!("preflight refused: {}; use xnuhost (default backend)", probe.reason))
                }
            }
        }
    }

    /// Applies one `KEY=VALUE` setting. When `strict_unknown` is false (reading shared `xnuhost.conf` files),
    /// non-gunyah keys are ignored cleanly while invalid values for gunyah keys fail fast.
    pub fn apply_setting(&mut self, key: &str, value: &str, strict_unknown: bool) -> Result<(), ConfigError> {
        match key {
            "session-abi" => {
                let n = parse::u64_text(value, 10)
                    .ok_or_else(|| ConfigError::new(format!("bad session-abi value {value:?}")))?;
                self.session_abi = n as u32;
            }
            "mode" => {
                self.mode = RunMode::parse(value).ok_or_else(|| {
                    ConfigError::new(format!("bad mode {value:?} (expected hosted, takeover, or gunyah)"))
                })?;
            }
            "runtime" => self.runtime = require_safe_path(key, value)?,
            "image" => self.image = require_safe_path(key, value)?,
            "data" => self.data = require_safe_path(key, value)?,
            "session" => self.session = require_safe_path(key, value)?,
            "vm-backend" => {
                self.vm_backend = VmBackend::parse(value).ok_or_else(|| {
                    ConfigError::new(format!("bad vm-backend {value:?} (expected xnuhost, auto, kvm, or gunyah)"))
                })?;
            }
            "hw-backend" => {
                self.hw_backend = HwBackend::parse(value).ok_or_else(|| {
                    ConfigError::new(format!("bad hw-backend {value:?} (expected auto, treble, or samsung)"))
                })?;
            }
            "gunyah-mem-mib" => {
                if value.eq_ignore_ascii_case("auto") || value == "0" {
                    self.mem_mib = None;
                } else {
                    let mib = parse::u64_text(value, 10)
                        .filter(|&v| (MIN_MEM_MIB..=MAX_MEM_MIB).contains(&v))
                        .ok_or_else(|| {
                            ConfigError::new(format!(
                                "bad gunyah-mem-mib {value:?} (expected auto, 0, or {MIN_MEM_MIB}..={MAX_MEM_MIB})"
                            ))
                        })?;
                    self.mem_mib = Some(mib);
                }
            }
            "gunyah-vcpus" => {
                if value.eq_ignore_ascii_case("auto") || value == "0" {
                    self.vcpus = None;
                } else {
                    let n = parse::u64_text(value, 10)
                        .filter(|&v| (1..=u64::from(MAX_VCPUS)).contains(&v))
                        .ok_or_else(|| {
                            ConfigError::new(format!(
                                "bad gunyah-vcpus {value:?} (expected auto, 0, or 1..={MAX_VCPUS})"
                            ))
                        })?;
                    self.vcpus = Some(n as u32);
                }
            }
            "gunyah-crosvm" => {
                if value.is_empty() || value.eq_ignore_ascii_case("auto") {
                    self.crosvm = None;
                } else {
                    self.crosvm = Some(require_safe_path(key, value)?);
                }
            }
            "gunyah-kernel" => {
                if value.is_empty() || value.eq_ignore_ascii_case("auto") {
                    self.kernel = None;
                } else {
                    self.kernel = Some(require_safe_path(key, value)?);
                }
            }
            "gunyah-dtb" => {
                if value.is_empty() || value.eq_ignore_ascii_case("none") {
                    self.dtb = None;
                } else {
                    self.dtb = Some(require_safe_path(key, value)?);
                }
            }
            "gunyah-params" => {
                if value.is_empty() {
                    self.params = None;
                } else if value.contains('\0') {
                    return Err(ConfigError::new("gunyah-params must not contain NUL bytes"));
                } else {
                    self.params = Some(value.to_owned());
                }
            }
            "gunyah-force" => {
                self.force = parse_bool(value)
                    .ok_or_else(|| ConfigError::new(format!("bad gunyah-force {value:?} (expected 0 or 1)")))?;
            }
            "gunyah-dry-run" => {
                self.dry_run = parse_bool(value)
                    .ok_or_else(|| ConfigError::new(format!("bad gunyah-dry-run {value:?} (expected 0 or 1)")))?;
            }
            "gunyah-gpu" => {
                self.gpu = GunyahGpu::parse(value).ok_or_else(|| {
                    ConfigError::new(format!("bad gunyah-gpu {value:?} (expected auto, share, or none)"))
                })?;
            }
            "ram-session-reserve" => {
                let bytes =
                    parse::size(value).ok_or_else(|| ConfigError::new(format!("bad ram-session-reserve {value:?}")))?;
                self.ram_session_reserve = bytes;
            }
            "host-device" => self.host_device = value.to_owned(),
            "host-props" => {
                self.host_props = if value.is_empty() { String::new() } else { require_safe_path(key, value)? };
            }
            "host-root" => {
                self.host_root = if value.is_empty() { String::new() } else { require_safe_path(key, value)? };
            }
            other => {
                if strict_unknown {
                    return Err(ConfigError::new(format!("unknown setting {other}")));
                }
                // Shared `xnuhost.conf` files legitimately carry xnuhost switches/keys; ignore known ones silently.
                if oneios_switches::switch(other).is_none() && !is_known_xnuhost_key(other) {
                    self.warnings.push(format!("ignoring unknown key {other}"));
                }
                return Ok(());
            }
        }
        self.given.insert(key.to_owned());
        Ok(())
    }

    /// Reads an optional layered `xnuhost.conf` file (missing file is `Ok(())`).
    pub fn load_conf_file(&mut self, path: &str) -> Result<(), ConfigError> {
        let file = match fs::File::open(path) {
            Ok(f) => f,
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => return Ok(()),
            Err(e) => return Err(ConfigError::new(format!("cannot read {path}: {e}"))),
        };
        for (idx, line) in BufReader::new(file).split(b'\n').enumerate() {
            let line = line.map_err(|e| ConfigError::new(format!("cannot read {path}: {e}")))?;
            let text = String::from_utf8_lossy(&line);
            let trimmed = text.trim();
            if trimmed.is_empty() || trimmed.starts_with('#') {
                continue;
            }
            let Some((key, value)) = trimmed.split_once('=') else {
                self.warnings.push(format!("{path}:{}: ignoring malformed line", idx + 1));
                continue;
            };
            let key = key.trim();
            let value = value.trim();
            if key.is_empty() || key.bytes().any(|b| b.is_ascii_whitespace()) {
                self.warnings.push(format!("{path}:{}: ignoring malformed key {key:?}", idx + 1));
                continue;
            }
            self.apply_setting(key, value, false)
                .map_err(|e| ConfigError::new(format!("{path}:{}: {}", idx + 1, e.message)))?;
        }
        Ok(())
    }

    /// Resolves layered config files in precedence order:
    /// `image/xnuhost.conf` -> `image/overlay/userland/xnuhost.conf` -> `<stage>/config/xnuhost.conf`
    /// -> `extra_configs` (`ONEIOS_CONFIG` / `--config`) -> `cli_sets` (`--set` and CLI flags).
    pub fn load_layered(&mut self) -> Result<(), ConfigError> {
        if self.session_abi != 1 {
            return Err(ConfigError::new(format!(
                "session ABI {} is not supported (this build supports session ABI 1)",
                self.session_abi
            )));
        }
        // Snapshot CLI/env-provided settings and paths, then layer config files underneath them.
        let base_image = self.image.clone();
        let base_data = self.data.clone();
        let base_runtime = self.runtime.clone();
        let base_session = self.session.clone();
        let base_mode = self.mode;
        let base_abi = self.session_abi;
        let base_host_device = self.host_device.clone();
        let base_host_props = self.host_props.clone();
        let base_host_root = self.host_root.clone();
        let base_vm_backend = self.vm_backend;
        let base_hw_backend = self.hw_backend;
        let base_force = self.force;
        let base_dry_run = self.dry_run;
        let base_given = self.given.clone();
        let extra_configs = self.extra_configs.clone();
        let cli_sets = self.cli_sets.clone();

        let mut layered = RunnerConfig::default();
        if !base_image.is_empty() {
            layered.load_conf_file(&format!("{}/xnuhost.conf", base_image.trim_end_matches('/')))?;
            layered.load_conf_file(&format!("{}/overlay/userland/xnuhost.conf", base_image.trim_end_matches('/')))?;
            if let Some(stage_conf) = separate_config_path(&base_image, &base_data) {
                layered.load_conf_file(&stage_conf)?;
            }
        }
        for path in &extra_configs {
            layered.load_conf_file(path)?;
        }

        // Re-apply explicit CLI/env values on top of config files.
        layered.session_abi = base_abi;
        if base_given.contains("mode") {
            layered.mode = base_mode;
        }
        if !base_runtime.is_empty() {
            layered.runtime = base_runtime;
        }
        if !base_image.is_empty() {
            layered.image = base_image;
        }
        if !base_data.is_empty() {
            layered.data = base_data;
        }
        if !base_session.is_empty() {
            layered.session = base_session;
        }
        if !base_host_device.is_empty() {
            layered.host_device = base_host_device;
        }
        if !base_host_props.is_empty() {
            layered.host_props = base_host_props;
        }
        if !base_host_root.is_empty() {
            layered.host_root = base_host_root;
        }
        if base_given.contains("vm-backend") {
            layered.vm_backend = base_vm_backend;
        }
        if base_given.contains("hw-backend") {
            layered.hw_backend = base_hw_backend;
        }
        if base_given.contains("gunyah-force") {
            layered.force = base_force;
        }
        if base_given.contains("gunyah-dry-run") {
            layered.dry_run = base_dry_run;
        }
        for (k, v) in &cli_sets {
            layered.apply_setting(k, v, true)?;
        }
        layered.extra_configs = extra_configs;
        layered.cli_sets = cli_sets;
        if layered.session_abi != 1 {
            return Err(ConfigError::new(format!(
                "session ABI {} is not supported (this build supports session ABI 1)",
                layered.session_abi
            )));
        }
        *self = layered;
        Ok(())
    }
}

fn check_gunyah_preflight(cfg: &RunnerConfig, probe: &GunyahProbe) -> Result<HypervisorKind, String> {
    let (verdict, reason, _) = probe.gunyah_preflight();
    match verdict {
        GunyahVerdict::Ready | GunyahVerdict::NeedsCrosvm => Ok(HypervisorKind::Gunyah),
        GunyahVerdict::BlockedLockedFirmware => {
            if cfg.force && cfg.dry_run {
                Ok(HypervisorKind::Gunyah)
            } else {
                Err(format!("preflight refused: {reason}"))
            }
        }
        GunyahVerdict::Unavailable => {
            if cfg.force {
                Ok(HypervisorKind::Gunyah)
            } else {
                Err(format!("preflight refused: {reason}; use xnuhost (default backend)"))
            }
        }
        GunyahVerdict::NeedsModules => {
            if cfg.force {
                Ok(HypervisorKind::Gunyah)
            } else {
                Err(format!("preflight refused: {reason}; load required modules or use xnuhost"))
            }
        }
        GunyahVerdict::LowHugepages => {
            if cfg.force {
                Ok(HypervisorKind::Gunyah)
            } else {
                Err(format!("preflight refused: {reason}; free 2 MiB hugepages or use xnuhost"))
            }
        }
    }
}

/// Resolves `<stage>/config/xnuhost.conf` beside `<stage>/image` (matching `xnuhost`'s stage layout rule).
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

fn is_known_xnuhost_key(key: &str) -> bool {
    oneios_switches::KEYS.iter().any(|k| k.name == key)
        || oneios_switches::KEY_PREFIXES.iter().any(|p| key.starts_with(p))
}

fn parse_bool(s: &str) -> Option<bool> {
    match s {
        "1" | "yes" | "true" | "on" => Some(true),
        "0" | "no" | "false" | "off" => Some(false),
        _ => None,
    }
}

fn require_safe_path(key: &str, value: &str) -> Result<String, ConfigError> {
    if !is_safe_path(value) {
        return Err(ConfigError::new(format!("unsafe path for {key}: {value:?}")));
    }
    Ok(value.to_owned())
}

/// Parses `oneios-gunyah` CLI arguments and `ONEIOS_*` environment variables.
pub fn parse_cli(argv: &[String], env: impl Fn(&str) -> Option<String>) -> Result<Command, ConfigError> {
    if argv.len() < 2 {
        return Ok(Command::Help);
    }
    match argv[1].as_str() {
        "-h" | "--help" | "help" => Ok(Command::Help),
        "probe" => parse_probe_cli(&argv[2..], env),
        "check" => parse_runner_cli(&argv[2..], env, true),
        "run" => parse_runner_cli(&argv[2..], env, false),
        // Direct Session ABI 1 invocation: `oneios-gunyah --session-abi 1 --mode ...`
        first if first.starts_with("--") => parse_runner_cli(&argv[1..], env, false),
        other => Err(ConfigError::new(format!("unknown subcommand {other:?}")).with_usage()),
    }
}

fn parse_probe_cli(args: &[String], env: impl Fn(&str) -> Option<String>) -> Result<Command, ConfigError> {
    let mut json = false;
    let mut opts = ProbeOptions {
        host_device: env("ONEIOS_HOST_DEVICE").unwrap_or_default(),
        host_props: env("ONEIOS_HOST_PROPS").unwrap_or_default(),
        host_root: env("ONEIOS_HOST_ROOT").unwrap_or_default(),
        runtime_dir: env("ONEIOS_RUNTIME").unwrap_or_default(),
    };
    let mut i = 0;
    while i < args.len() {
        let a = args[i].as_str();
        i += 1;
        match a {
            "--json" => json = true,
            "-h" | "--help" => return Ok(Command::Help),
            "--host-device" | "--host-props" | "--host-root" | "--runtime" => {
                let v = args.get(i).ok_or_else(|| ConfigError::new(format!("missing value for {a}")).with_usage())?;
                i += 1;
                match a {
                    "--host-device" => opts.host_device = v.clone(),
                    "--host-props" => opts.host_props = require_safe_path("host-props", v)?,
                    "--host-root" => opts.host_root = require_safe_path("host-root", v)?,
                    "--runtime" => opts.runtime_dir = require_safe_path("runtime", v)?,
                    _ => unreachable!(),
                }
            }
            _ => return Err(ConfigError::new(format!("unknown probe argument {a:?}")).with_usage()),
        }
    }
    Ok(Command::Probe { json, opts })
}

fn parse_runner_cli(
    args: &[String],
    env: impl Fn(&str) -> Option<String>,
    is_check: bool,
) -> Result<Command, ConfigError> {
    let mut cfg = RunnerConfig::default();
    for (env_name, key) in [
        ("ONEIOS_SESSION_ABI", "session-abi"),
        ("ONEIOS_MODE", "mode"),
        ("ONEIOS_RUNTIME", "runtime"),
        ("ONEIOS_IMAGE", "image"),
        ("ONEIOS_DATA", "data"),
        ("ONEIOS_SESSION", "session"),
        ("ONEIOS_VM_BACKEND", "vm-backend"),
        ("ONEIOS_HW_BACKEND", "hw-backend"),
        ("ONEIOS_HOST_DEVICE", "host-device"),
        ("ONEIOS_HOST_PROPS", "host-props"),
        ("ONEIOS_HOST_ROOT", "host-root"),
    ] {
        if let Some(val) = env(env_name).filter(|v| !v.is_empty()) {
            cfg.apply_setting(key, &val, true)
                .map_err(|e| ConfigError::new(format!("bad {env_name}: {}", e.message)))?;
        }
    }
    if let Some(path) = env("ONEIOS_CONFIG").filter(|v| !v.is_empty()) {
        cfg.extra_configs.push(require_safe_path("ONEIOS_CONFIG", &path)?);
    }

    let mut i = 0;
    while i < args.len() {
        let a = args[i].as_str();
        i += 1;
        match a {
            "-h" | "--help" => return Ok(Command::Help),
            "--dry-run" => {
                cfg.dry_run = true;
                cfg.given.insert("gunyah-dry-run".to_owned());
                cfg.cli_sets.push(("gunyah-dry-run".to_owned(), "1".to_owned()));
            }
            "--config" => {
                let v = args.get(i).ok_or_else(|| ConfigError::new("missing value for --config").with_usage())?;
                i += 1;
                cfg.extra_configs.push(require_safe_path("config", v)?);
            }
            "--set" => {
                let v = args.get(i).ok_or_else(|| ConfigError::new("missing KEY=VAL for --set").with_usage())?;
                i += 1;
                let Some((k, val)) = v.split_once('=') else {
                    return Err(ConfigError::new("--set takes KEY=VALUE").with_usage());
                };
                // Validate eagerly so bad `--set` syntax/values report immediately.
                cfg.apply_setting(k, val, true)?;
                cfg.cli_sets.push((k.to_owned(), val.to_owned()));
            }
            _ if a.starts_with("--") => {
                let key = &a[2..];
                let v = args.get(i).ok_or_else(|| ConfigError::new(format!("missing value for {a}")).with_usage())?;
                i += 1;
                cfg.apply_setting(key, v, true)?;
                if matches!(
                    key,
                    "vm-backend"
                        | "hw-backend"
                        | "gunyah-mem-mib"
                        | "gunyah-vcpus"
                        | "gunyah-crosvm"
                        | "gunyah-kernel"
                        | "gunyah-dtb"
                        | "gunyah-params"
                        | "gunyah-force"
                        | "gunyah-dry-run"
                        | "gunyah-gpu"
                        | "ram-session-reserve"
                ) {
                    cfg.cli_sets.push((key.to_owned(), v.clone()));
                }
            }
            _ => return Err(ConfigError::new(format!("unexpected argument {a:?}")).with_usage()),
        }
    }

    cfg.load_layered()?;
    if cfg.image.is_empty() {
        return Err(ConfigError::new("--image DIR is required").with_usage());
    }
    if is_check {
        Ok(Command::Check(cfg))
    } else {
        Ok(Command::Run(cfg))
    }
}

/// Usage text printed for `--help` or CLI errors.
pub fn usage() -> &'static str {
    "usage:\n  \
     oneios-gunyah probe [--json] [--host-device NAME] [--host-props FILE] [--host-root DIR] [--runtime DIR]\n  \
     oneios-gunyah check --image DIR [--runtime DIR] [--data DIR] [--session DIR] [--set KEY=VAL]...\n  \
     oneios-gunyah run --image DIR --session DIR [--runtime DIR] [--data DIR] [--dry-run] [--set KEY=VAL]...\n  \
     oneios-gunyah --session-abi 1 --mode <hosted|takeover|gunyah> --runtime DIR --image DIR --data DIR --session DIR [--set KEY=VAL]...\n"
}
