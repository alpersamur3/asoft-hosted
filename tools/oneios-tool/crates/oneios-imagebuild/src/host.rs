//! Host-only image-build compatibility: custom roots and Hook API 1 programs, native-VM configuration, and
//! macOS APFS Data seeds. None of this is used by `serve make-image` or by the default hosted tar build.

use oneios_common::json::{self, Value};
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};

#[derive(Clone, Copy, Debug, Default, Eq, PartialEq)]
pub enum SeedFormat {
    #[default]
    Tar,
    Apfs,
}

impl SeedFormat {
    pub fn parse(text: &str) -> Result<Self, String> {
        match text {
            "tar" => Ok(Self::Tar),
            "apfs" => Ok(Self::Apfs),
            _ => Err("--seed is tar or apfs".into()),
        }
    }
}

#[derive(Clone, Copy, Debug, Default, Eq, PartialEq)]
pub enum VmBackend {
    #[default]
    Xnuhost,
    Auto,
    Kvm,
    Gunyah,
}

impl VmBackend {
    pub fn parse(text: &str) -> Result<Self, String> {
        match text {
            "xnuhost" => Ok(Self::Xnuhost),
            "auto" => Ok(Self::Auto),
            "kvm" => Ok(Self::Kvm),
            "gunyah" => Ok(Self::Gunyah),
            _ => Err(format!("invalid --vm-backend '{text}' (expected xnuhost, auto, kvm, or gunyah)")),
        }
    }

    pub fn name(self) -> &'static str {
        match self {
            Self::Xnuhost => "xnuhost",
            Self::Auto => "auto",
            Self::Kvm => "kvm",
            Self::Gunyah => "gunyah",
        }
    }
}

/// Options which need a build host. The defaults are exactly the phone builder's behavior.
#[derive(Clone, Debug, Default)]
pub struct Options {
    pub repo: Option<String>,
    pub os_root: Option<PathBuf>,
    pub systemos_root: Option<PathBuf>,
    pub app_root: Option<PathBuf>,
    /// An external Hook API 1 executable. `Args::tweaks == false` still means no hook at all.
    pub hook: Option<PathBuf>,
    pub seed: SeedFormat,
    pub vm_backend: VmBackend,
    pub allow_hosted_kernel: bool,
}

impl Options {
    pub fn preflight(&self) -> Result<(), String> {
        if let Some(hook) = &self.hook {
            use std::os::unix::fs::PermissionsExt;
            let meta = std::fs::metadata(hook)
                .map_err(|e| format!("the hook {} is not an executable file: {e}", hook.display()))?;
            if !meta.is_file() || meta.permissions().mode() & 0o111 == 0 {
                return Err(format!("the hook {} is not an executable file", hook.display()));
            }
        }
        if self.seed == SeedFormat::Apfs {
            if !cfg!(target_os = "macos") {
                return Err("--seed apfs needs macOS (newfs_apfs); on Linux build with --seed tar".into());
            }
            #[cfg(target_os = "macos")]
            {
                if unsafe { libc::geteuid() } != 0 {
                    return Err("--seed apfs must run as root (owners are written as they are in the seed)".into());
                }
                for tool in ["hdiutil", "newfs_apfs", "diskutil", "mount", "umount", "tar"] {
                    if !on_path(tool) {
                        return Err(format!("--seed apfs: missing tool {tool}"));
                    }
                }
            }
        }
        Ok(())
    }
}

fn record(path: &Path) -> Option<Value> {
    json::load(path).ok()
}

fn string(value: Option<&Value>) -> Option<&str> {
    value.and_then(Value::as_str)
}

fn truth(value: Option<&Value>) -> bool {
    match value {
        Some(Value::Bool(value)) => *value,
        Some(value) => value.as_str() == Some("true"),
        None => false,
    }
}

/// The hosted marker in a kernel build record, if it has one.
fn hosted_marker(record: &Value) -> Option<String> {
    for key in ["config", "defconfig"] {
        if string(record.get(key)) == Some("oneios_hosted_defconfig") {
            return Some(format!("{key}=oneios_hosted_defconfig"));
        }
    }
    if string(record.get("config").and_then(|v| v.get("XNU_HOSTED"))) == Some("y") {
        return Some("CONFIG_XNU_HOSTED=y".into());
    }
    if truth(record.get("hosted")) {
        return Some("hosted=true".into());
    }
    None
}

fn hosted_error(kernel: &Path, record: &Path, marker: &str, backend: VmBackend) -> String {
    format!(
        "kernel {} has hosted build record ({}: {marker}); native VM mode (--vm-backend {}) requires a native VM XNU kernel built with kernel/build-native-vm.sh (oneios_defconfig, without CONFIG_XNU_HOSTED=y) and passed via --kernel-kc FILE (or pass --allow-hosted-kernel for testing)",
        kernel.display(),
        record.display(),
        backend.name(),
    )
}

/// Reject a hosted kernel for an opt-in native-EL1 VM image. Missing or unreadable sidecar records do not prove
/// that a kernel is hosted and are ignored, as in the former shell builder.
pub fn validate_kernel(kernel: &Path, backend: VmBackend, allow_hosted: bool) -> Result<(), String> {
    if backend == VmBackend::Xnuhost || allow_hosted {
        return Ok(());
    }
    let kernel_text = kernel.to_string_lossy();
    let sibling = kernel_text.strip_suffix(".kc").map(|base| PathBuf::from(format!("{base}.build.json")));
    let appended = PathBuf::from(format!("{kernel_text}.build.json"));
    let xnu = kernel.parent().unwrap_or_else(|| Path::new(".")).join("xnu.macho.build.json");
    let mut candidates = vec![xnu.clone()];
    if let Some(sibling) = &sibling {
        candidates.push(sibling.clone());
    }
    if appended != xnu && Some(&appended) != sibling.as_ref() {
        if appended.is_file() {
            if let Some(source) = record(&appended)
                .as_ref()
                .and_then(|r| string(r.get("inputs").and_then(|v| v.get("kernel")).and_then(|v| v.get("path"))))
            {
                let source_record = PathBuf::from(format!("{source}.build.json"));
                if source_record != appended && source_record != xnu && Some(&source_record) != sibling.as_ref() {
                    candidates.push(source_record);
                }
            }
        }
        candidates.push(appended);
    }
    let mut seen = std::collections::HashSet::new();
    for candidate in candidates {
        if !seen.insert(candidate.clone()) || !candidate.is_file() {
            continue;
        }
        if let Some(marker) = record(&candidate).as_ref().and_then(hosted_marker) {
            return Err(hosted_error(kernel, &candidate, &marker, backend));
        }
    }
    Ok(())
}

fn backend_setting(line: &str) -> bool {
    let line = line.trim_start();
    ["vm-backend", "hw-backend"]
        .iter()
        .any(|key| line.strip_prefix(key).is_some_and(|rest| rest.trim_start().starts_with('=')))
}

/// Merge the native VM selection into a hook-written xnuhost.conf without losing unrelated settings or duplicate
/// keys. The hosted default never calls this and therefore leaves the image byte for byte unchanged.
pub fn write_backend_config(overlay: &Path, backend: VmBackend) -> Result<Option<PathBuf>, String> {
    if backend == VmBackend::Xnuhost {
        return Ok(None);
    }
    let path = overlay.join("userland/xnuhost.conf");
    if let Some(parent) = path.parent() {
        std::fs::create_dir_all(parent).map_err(|e| format!("{}: {e}", parent.display()))?;
    }
    let old = std::fs::read_to_string(&path).unwrap_or_default();
    let mut text = old.split_inclusive('\n').filter(|line| !backend_setting(line)).collect::<String>();
    if !text.is_empty() && !text.ends_with('\n') {
        text.push('\n');
    }
    text.push_str(&format!("vm-backend={}\nhw-backend=auto\n", backend.name()));
    std::fs::write(&path, text).map_err(|e| format!("{}: {e}", path.display()))?;
    println!(
        "vm-backend: {} (native VM kernel + Project Treble hw-backend=auto; no xnuhost required on unlocked devices)",
        backend.name()
    );
    Ok(Some(path))
}

/// Run an external Hook API 1 program. This is deliberately an explicit host option; the built-in tweaks and the
/// phone builder call `oneios_tweaks::run_hook` directly and start no program.
pub fn run_hook(hook: &Path, envs: &[(String, String)]) -> Result<(), String> {
    let status = Command::new(hook)
        .envs(envs.iter().map(|(key, value)| (key, value)))
        .status()
        .map_err(|e| format!("the userland hook {} could not start: {e}", hook.display()))?;
    if status.success() {
        Ok(())
    } else {
        Err(format!("the userland hook {} failed ({status})", hook.display()))
    }
}

#[cfg(target_os = "macos")]
fn on_path(tool: &str) -> bool {
    std::env::var_os("PATH").is_some_and(|path| std::env::split_paths(&path).any(|dir| dir.join(tool).is_file()))
}

/// Read-only mounts needed only by an external hook. The built-in hook reads raw APFS images in process.
pub struct Mounts {
    entries: Vec<PathBuf>,
}

impl Mounts {
    pub fn new() -> Self {
        Self { entries: Vec::new() }
    }

    pub fn mount(&mut self, image: &Path, at: &Path) -> Result<PathBuf, String> {
        std::fs::create_dir_all(at).map_err(|e| format!("{}: {e}", at.display()))?;
        #[cfg(target_os = "linux")]
        {
            let status =
                Command::new("apfs-fuse").arg(image).arg(at).status().map_err(|e| {
                    format!("apfs-fuse: {e}; install github.com/sgan81/apfs-fuse or pass the volume roots")
                })?;
            if !status.success() {
                return Err(format!("apfs-fuse cannot open {}", image.display()));
            }
            self.entries.push(at.to_path_buf());
            Ok(at.join("root"))
        }
        #[cfg(target_os = "macos")]
        {
            let output = Command::new("hdiutil")
                .args([
                    "attach",
                    "-readonly",
                    "-nobrowse",
                    "-noverify",
                    "-noautoopen",
                    "-owners",
                    "off",
                    "-imagekey",
                    "diskimage-class=CRawDiskImage",
                    "-mountpoint",
                ])
                .arg(at)
                .arg(image)
                .stderr(Stdio::piped())
                .output()
                .map_err(|e| format!("hdiutil: {e}"))?;
            if !output.status.success() {
                return Err(format!(
                    "hdiutil cannot attach {}: {}",
                    image.display(),
                    String::from_utf8_lossy(&output.stderr).trim()
                ));
            }
            if !at.join("System").is_dir() {
                return Err(format!("hdiutil cannot attach {}: no System folder at {}", image.display(), at.display()));
            }
            self.entries.push(at.to_path_buf());
            Ok(at.to_path_buf())
        }
        #[cfg(not(any(target_os = "linux", target_os = "macos")))]
        {
            let _ = (image, at);
            Err("external hooks without mounted volume roots need Linux or macOS".into())
        }
    }
}

impl Drop for Mounts {
    fn drop(&mut self) {
        for at in self.entries.iter().rev() {
            #[cfg(target_os = "linux")]
            {
                let ok = Command::new("fusermount3")
                    .args(["-u"])
                    .arg(at)
                    .stdout(Stdio::null())
                    .stderr(Stdio::null())
                    .status()
                    .is_ok_and(|s| s.success());
                if !ok {
                    let _ = Command::new("fusermount")
                        .args(["-u"])
                        .arg(at)
                        .stdout(Stdio::null())
                        .stderr(Stdio::null())
                        .status();
                }
            }
            #[cfg(target_os = "macos")]
            {
                let ok = Command::new("hdiutil")
                    .args(["detach", "-quiet"])
                    .arg(at)
                    .stdout(Stdio::null())
                    .stderr(Stdio::null())
                    .status()
                    .is_ok_and(|s| s.success());
                if !ok {
                    let _ = Command::new("hdiutil")
                        .args(["detach", "-quiet", "-force"])
                        .arg(at)
                        .stdout(Stdio::null())
                        .stderr(Stdio::null())
                        .status();
                }
                let _ = std::fs::remove_dir(at);
            }
        }
    }
}

#[cfg(not(target_os = "macos"))]
pub fn make_apfs_seed(_tar: &Path, _out: &Path, _uuid: &str, _name: &str) -> Result<(), String> {
    Err("an APFS Data seed needs macOS (newfs_apfs); on Linux build with --seed tar".into())
}

/// The former seed-apfs-macos.sh, in process: create a raw image, attach and format it, restore the deterministic
/// tar with numeric owners, detach it, and check the container magic. Only called after Options::preflight.
#[cfg(target_os = "macos")]
pub fn make_apfs_seed(tar: &Path, out: &Path, uuid: &str, name: &str) -> Result<(), String> {
    use std::io::{Read, Seek};
    if out.exists() {
        return Err(format!("refusing to overwrite {}", out.display()));
    }
    let bytes = tar.metadata().map_err(|e| format!("{}: {e}", tar.display()))?.len();
    let mib = match std::env::var("SEED_MIB") {
        Ok(value) => value.parse::<u64>().map_err(|_| "SEED_MIB must be a whole number of MiB".to_string())?,
        Err(_) => bytes.saturating_mul(3) / 2 / 1_048_576 + 1,
    }
    .max(256);
    let file = std::fs::File::options()
        .write(true)
        .create_new(true)
        .open(out)
        .map_err(|e| format!("{}: {e}", out.display()))?;
    file.set_len(mib * 1_048_576).map_err(|e| format!("{}: {e}", out.display()))?;
    drop(file);

    struct Attached {
        device: Option<String>,
        mount: PathBuf,
        mounted: bool,
    }
    impl Drop for Attached {
        fn drop(&mut self) {
            if self.mounted {
                let _ = Command::new("umount").arg(&self.mount).status();
            }
            if let Some(device) = &self.device {
                let _ = Command::new("hdiutil").args(["detach", "-quiet", "-force", device]).status();
            }
            let _ = std::fs::remove_dir(&self.mount);
        }
    }
    let mount = std::env::temp_dir().join(format!("oneios-seed-{}-{}", std::process::id(), uuid));
    let _ = std::fs::remove_dir(&mount);
    std::fs::create_dir(&mount).map_err(|e| format!("{}: {e}", mount.display()))?;
    let mut attached = Attached { device: None, mount: mount.clone(), mounted: false };
    let run = |program: &str, args: &[&str]| -> Result<(), String> {
        let status = Command::new(program).args(args).status().map_err(|e| format!("{program}: {e}"))?;
        if status.success() {
            Ok(())
        } else {
            Err(format!("{program} failed ({status})"))
        }
    };
    let output = Command::new("hdiutil")
        .args(["attach", "-nomount", "-imagekey", "diskimage-class=CRawDiskImage"])
        .arg(out)
        .output()
        .map_err(|e| format!("hdiutil: {e}"))?;
    if !output.status.success() {
        return Err(format!("hdiutil did not attach {}", out.display()));
    }
    let device = String::from_utf8_lossy(&output.stdout)
        .lines()
        .next()
        .and_then(|line| line.split_whitespace().next())
        .unwrap_or("")
        .to_string();
    if device.is_empty() {
        return Err(format!("hdiutil did not attach {}", out.display()));
    }
    attached.device = Some(device.clone());
    run("newfs_apfs", &["-e", "-x", "-U", uuid, "-v", name, &device])?;
    let listing = Command::new("diskutil").args(["list", &device]).output().map_err(|e| format!("diskutil: {e}"))?;
    if !listing.status.success() {
        return Err("diskutil list failed".into());
    }
    let volume = String::from_utf8_lossy(&listing.stdout)
        .lines()
        .filter(|line| line.contains(name))
        .filter_map(|line| line.split_whitespace().last())
        .last()
        .unwrap_or("")
        .to_string();
    if volume.is_empty() {
        return Err(format!("no APFS volume on {device} after newfs_apfs"));
    }
    let volume = format!("/dev/{volume}");
    run("mount", &["-t", "apfs", "-o", "owners", &volume, mount.to_str().unwrap()])?;
    attached.mounted = true;
    run("tar", &["-xpf", tar.to_str().unwrap(), "--numeric-owner", "-C", mount.to_str().unwrap()])?;
    unsafe { libc::sync() };
    run("umount", &[mount.to_str().unwrap()])?;
    attached.mounted = false;
    run("hdiutil", &["detach", "-quiet", &device])?;
    attached.device = None;
    drop(attached);

    let mut file = std::fs::File::open(out).map_err(|e| format!("{}: {e}", out.display()))?;
    file.seek(std::io::SeekFrom::Start(32)).map_err(|e| format!("{}: {e}", out.display()))?;
    let mut magic = [0u8; 4];
    file.read_exact(&mut magic).map_err(|e| format!("{}: {e}", out.display()))?;
    if &magic != b"NXSB" {
        return Err(format!("{} is not an APFS container", out.display()));
    }
    println!("APFS Data seed: {} ({mib} MiB)", out.display());
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    fn temp(name: &str) -> PathBuf {
        let path = std::env::temp_dir().join(format!("oneios-imagebuild-host-{name}-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&path);
        std::fs::create_dir_all(&path).unwrap();
        path
    }

    #[test]
    fn backend_names_and_defaults() {
        assert_eq!(VmBackend::default(), VmBackend::Xnuhost);
        for name in ["xnuhost", "auto", "kvm", "gunyah"] {
            assert_eq!(VmBackend::parse(name).unwrap().name(), name);
        }
        assert!(VmBackend::parse("bogus").unwrap_err().contains("invalid --vm-backend 'bogus'"));
        assert_eq!(SeedFormat::parse("tar").unwrap(), SeedFormat::Tar);
        assert_eq!(SeedFormat::parse("apfs").unwrap(), SeedFormat::Apfs);
        assert!(SeedFormat::parse("zip").is_err());
    }

    #[test]
    fn native_vm_refuses_every_hosted_record_shape() {
        let dir = temp("kernel-records");
        let kernel = dir.join("kernel.kc");
        std::fs::write(&kernel, b"KC").unwrap();
        let record = dir.join("xnu.macho.build.json");
        for (body, marker) in [
            (r#"{"config":"oneios_hosted_defconfig"}"#, "config=oneios_hosted_defconfig"),
            (r#"{"defconfig":"oneios_hosted_defconfig"}"#, "defconfig=oneios_hosted_defconfig"),
            (r#"{"config":{"XNU_HOSTED":"y"}}"#, "CONFIG_XNU_HOSTED=y"),
            (r#"{"hosted":true}"#, "hosted=true"),
        ] {
            std::fs::write(&record, body).unwrap();
            for backend in [VmBackend::Auto, VmBackend::Kvm, VmBackend::Gunyah] {
                let error = validate_kernel(&kernel, backend, false).unwrap_err();
                assert!(error.contains(marker), "{error}");
                assert!(error.contains("kernel/build-native-vm.sh") && error.contains("oneios_defconfig"));
            }
            validate_kernel(&kernel, VmBackend::Xnuhost, false).unwrap();
            validate_kernel(&kernel, VmBackend::Kvm, true).unwrap();
        }
        std::fs::write(&record, r#"{"config":"oneios_defconfig"}"#).unwrap();
        validate_kernel(&kernel, VmBackend::Kvm, false).unwrap();
        let _ = std::fs::remove_dir_all(dir);
    }

    #[test]
    fn native_vm_checks_sibling_and_prelinked_source_records() {
        let dir = temp("kernel-siblings");
        let kernel = dir.join("custom.kc");
        std::fs::write(&kernel, b"KC").unwrap();
        std::fs::write(dir.join("custom.build.json"), r#"{"defconfig":"oneios_hosted_defconfig"}"#).unwrap();
        assert!(validate_kernel(&kernel, VmBackend::Kvm, false).is_err());
        std::fs::write(dir.join("custom.build.json"), r#"{"config":"oneios_defconfig"}"#).unwrap();
        validate_kernel(&kernel, VmBackend::Kvm, false).unwrap();

        let source_dir = dir.join("source");
        std::fs::create_dir_all(&source_dir).unwrap();
        let source = source_dir.join("xnu.macho");
        std::fs::write(&source, b"XNU").unwrap();
        std::fs::write(source_dir.join("xnu.macho.build.json"), r#"{"config":"oneios_hosted_defconfig"}"#).unwrap();
        std::fs::write(
            dir.join("custom.kc.build.json"),
            format!(r#"{{"inputs":{{"kernel":{{"path":"{}"}}}}}}"#, source.display()),
        )
        .unwrap();
        assert!(validate_kernel(&kernel, VmBackend::Auto, false).is_err());
        let _ = std::fs::remove_dir_all(dir);
    }

    #[test]
    fn backend_config_merges_without_duplicates() {
        let dir = temp("config");
        let overlay = dir.join("overlay");
        std::fs::create_dir_all(overlay.join("userland")).unwrap();
        let path = overlay.join("userland/xnuhost.conf");
        std::fs::write(&path, "# comment\nram=auto\n hw-backend = samsung\nvm-backend=kvm\n").unwrap();
        assert_eq!(write_backend_config(&overlay, VmBackend::Xnuhost).unwrap(), None);
        assert!(std::fs::read_to_string(&path).unwrap().contains("hw-backend = samsung"));
        write_backend_config(&overlay, VmBackend::Gunyah).unwrap();
        let text = std::fs::read_to_string(&path).unwrap();
        assert!(text.contains("# comment\nram=auto\n"));
        assert_eq!(text.lines().filter(|line| line.trim_start().starts_with("vm-backend")).count(), 1);
        assert_eq!(text.lines().filter(|line| line.trim_start().starts_with("hw-backend")).count(), 1);
        assert!(text.ends_with("vm-backend=gunyah\nhw-backend=auto\n"));
        let _ = std::fs::remove_dir_all(dir);
    }

    #[cfg(not(target_os = "macos"))]
    #[test]
    fn apfs_seed_is_refused_before_work_on_linux() {
        let options = Options { seed: SeedFormat::Apfs, ..Options::default() };
        assert!(options.preflight().unwrap_err().contains("needs macOS"));
    }
}
