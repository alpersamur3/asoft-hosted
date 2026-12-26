//! Repo-owned orchestration of the hosted XNU build.
//!
//! `oneios-tool build kernel` calls this module directly; `kernel/build-hosted.sh` is only a compatibility entry
//! point. Source staging, the private device repository, original/source corecrypto selection, the compiler driver,
//! hosted fixups, the second source POST seal, and the final build record are owned here. UniXNU's pinned compiler
//! driver and xnu-linux-toolchain's bootstrap remain the external build systems they are.

use std::ffi::{OsStr, OsString};
use std::io::Write;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::time::Instant;

use anyhow::{anyhow, bail, Context, Result};
use clap::{Args as ClapArgs, ValueEnum};
use sha2::{Digest, Sha256};

use crate::{build_record, gen, hosted_device, hosted_fixup, source_crypto};

const CONFIG_NAME: &str = "oneios_hosted_defconfig";
const ARCHIVES: [&str; 12] =
    ["storage", "board", "aes", "keystore", "fairplay", "net", "hid", "audio", "codec", "baseband", "gpu", "display"];

#[derive(Clone, Copy, Debug, PartialEq, Eq, ValueEnum)]
pub enum Crypto {
    Original,
    Source,
}

#[derive(ClapArgs, Debug)]
pub struct Args {
    /// OneiOS checkout
    #[arg(long)]
    pub root: PathBuf,
    /// Exact hosted work-tree name (empty is the lead's default tree)
    #[arg(long, allow_hyphen_values = true)]
    pub name: String,
    /// Full OS profile name, for example ios-27.2.1-24B156
    #[arg(long)]
    pub profile: String,
    /// Compiler and helper worker limit
    #[arg(long)]
    pub jobs: usize,
    #[arg(long, value_enum, default_value = "source")]
    pub crypto: Crypto,
    /// Copy the RELEASE fileset reference beside xnu.macho
    #[arg(long)]
    pub reference: bool,
    /// oneios-tool to expose to the pinned driver's archive recipes (default: this executable)
    #[arg(long)]
    pub tool: Option<PathBuf>,
}

pub struct Config<'a> {
    pub root: &'a Path,
    pub name: &'a str,
    pub profile: &'a str,
    pub jobs: usize,
    pub crypto: Crypto,
    pub reference: bool,
    pub tool: &'a Path,
}

fn run_command(command: &mut Command, what: &str) -> Result<()> {
    let status = command.status().with_context(|| format!("start {what}"))?;
    if !status.success() {
        bail!("{what} failed ({status})");
    }
    Ok(())
}

fn git(repo: &Path, args: &[&str]) -> Command {
    let mut command = Command::new("git");
    command.arg("-C").arg(repo).args(args);
    command
}

fn executable(path: &Path) -> bool {
    use std::os::unix::fs::PermissionsExt;
    std::fs::metadata(path).is_ok_and(|metadata| metadata.is_file() && metadata.permissions().mode() & 0o111 != 0)
}

fn newer(path: &Path, other: &Path) -> bool {
    match (std::fs::metadata(path), std::fs::metadata(other)) {
        (Ok(path), Ok(other)) => match (path.modified(), other.modified()) {
            (Ok(path), Ok(other)) => path > other,
            _ => true,
        },
        _ => true,
    }
}

fn copy_tree(source: &Path, destination: &Path) -> Result<()> {
    let metadata = std::fs::symlink_metadata(source).with_context(|| source.display().to_string())?;
    if metadata.file_type().is_symlink() {
        let target = std::fs::read_link(source).with_context(|| source.display().to_string())?;
        std::os::unix::fs::symlink(target, destination).with_context(|| destination.display().to_string())?;
        return Ok(());
    }
    if metadata.is_dir() {
        std::fs::create_dir(destination).with_context(|| destination.display().to_string())?;
        for entry in std::fs::read_dir(source).with_context(|| source.display().to_string())? {
            let entry = entry?;
            copy_tree(&entry.path(), &destination.join(entry.file_name()))?;
        }
    } else {
        std::fs::copy(source, destination)
            .with_context(|| format!("{} -> {}", source.display(), destination.display()))?;
    }
    Ok(())
}

fn stage_sources(root: &Path, profile: &str) -> Result<PathBuf> {
    run_command(Command::new(root.join("kernel/fetch.sh")).current_dir(root), "kernel source fetch")?;
    let unixnu = root.join("external/Droid-VM-UniXNU");
    for modules in [
        &["drivers/ArmCpu", "drivers/ArmDTPlatform", "kits/XnuPrelink"][..],
        &["drivers/SoftwareAES"][..],
        &["drivers/AppleKeyStoreState"][..],
    ] {
        let mut args = vec!["submodule", "--quiet", "update", "--init", "--force", "--"];
        args.extend(modules);
        run_command(&mut git(&unixnu, &args), "UniXNU submodule checkout")?;
    }
    for module in ["drivers/ArmCpu", "drivers/ArmDTPlatform", "kits/XnuPrelink"] {
        let path = unixnu.join(module);
        let nonempty = std::fs::read_dir(&path).ok().and_then(|mut entries| entries.next()).is_some();
        if !nonempty {
            bail!("stage: submodule {module} is empty");
        }
    }

    let source_profile = root.join("kernel/unixnu/profiles/os").join(profile);
    if !source_profile.is_dir() {
        bail!("stage: no OS profile kernel/unixnu/profiles/os/{profile}");
    }
    let destination_profile = unixnu.join("profiles/os").join(profile);
    if destination_profile.exists() {
        std::fs::remove_dir_all(&destination_profile).with_context(|| destination_profile.display().to_string())?;
    }
    if let Some(parent) = destination_profile.parent() {
        std::fs::create_dir_all(parent).with_context(|| parent.display().to_string())?;
    }
    copy_tree(&source_profile, &destination_profile)?;

    let mut patches: Vec<PathBuf> = std::fs::read_dir(root.join("kernel/patches/unixnu"))?
        .filter_map(|entry| entry.ok().map(|entry| entry.path()))
        .filter(|path| path.extension().is_some_and(|extension| extension == "patch"))
        .collect();
    patches.sort();
    let head = git(&unixnu, &["rev-parse", "HEAD"]).output().context("read UniXNU's pinned commit")?;
    if !head.status.success() {
        bail!("could not read UniXNU's pinned commit");
    }
    let mut signature = Sha256::new();
    signature.update(&head.stdout);
    for patch in &patches {
        signature.update(std::fs::read(patch).with_context(|| patch.display().to_string())?);
    }
    let signature = oneios_common::hex(&signature.finalize());
    let stamp = unixnu.join(".oneios-patch-set");
    if std::fs::read_to_string(&stamp).ok().as_deref() == Some(signature.as_str()) {
        return Ok(unixnu);
    }

    // A later patch can touch the same file, so an independent --reverse --check of an early patch is not a
    // reliable applied test. Normalize recognized patches in reverse series order, then apply the current set.
    // Unrelated source edits stay in place and an actual conflict still stops the build.
    for patch in patches.iter().rev() {
        let patch_text = patch.to_str().ok_or_else(|| anyhow!("patch path is not UTF-8: {}", patch.display()))?;
        let already = git(&unixnu, &["apply", "--reverse", "--check", patch_text])
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .status()
            .with_context(|| format!("reverse-check {}", patch.display()))?
            .success();
        if already {
            run_command(
                &mut git(&unixnu, &["apply", "--reverse", patch_text]),
                &format!("reverse {}", patch.display()),
            )?;
        }
    }
    for patch in &patches {
        let patch_text = patch.to_str().ok_or_else(|| anyhow!("patch path is not UTF-8: {}", patch.display()))?;
        run_command(&mut git(&unixnu, &["apply", "--check", patch_text]), &format!("check {}", patch.display()))?;
        run_command(&mut git(&unixnu, &["apply", patch_text]), &format!("apply {}", patch.display()))?;
        println!("stage: applied {} to UniXNU", gen::name(patch));
    }
    oneios_common::atomic_write(&stamp, format!("{signature}\n").as_bytes())
        .with_context(|| stamp.display().to_string())?;
    Ok(unixnu)
}

fn linux_toolchain(root: &Path, jobs: usize) -> Result<PathBuf> {
    run_command(
        Command::new(root.join("kernel/fetch.sh")).arg("Droid-VM-UniXNU").current_dir(root),
        "Droid-VM-UniXNU fetch",
    )?;
    run_command(
        Command::new(root.join("kernel/linux/setup-toolchain.sh")).current_dir(root).env("JOBS", jobs.to_string()),
        "Linux XNU toolchain setup",
    )?;
    let toolchain =
        std::env::var_os("XNU_LINUX_PREFIX").map(PathBuf::from).unwrap_or_else(|| root.join("out/toolchain"));
    let layout = toolchain.join("unixnu");
    let fresh = executable(&layout.join("CommandLineTools/usr/bin/xnu-host-cc"))
        && executable(&layout.join("CommandLineTools/usr/bin/ld"))
        && !newer(&root.join("kernel/linux/unixnu-layout.sh"), &layout)
        && !newer(&root.join("kernel/linux/clang-wrapper"), &layout);
    if !fresh {
        run_command(
            Command::new(root.join("kernel/linux/unixnu-layout.sh")).current_dir(root),
            "UniXNU Linux tool layout",
        )?;
    }
    Ok(toolchain)
}

fn mac_environment(root: &Path) -> Result<Vec<(OsString, OsString)>> {
    let output = Command::new("bash")
        .arg("-c")
        .arg(". \"$ROOT/kernel/pins.sh\"; . \"$ROOT/kernel/lib/host.sh\"; xcode_setup build-hosted >&2; env -0")
        .current_dir(root)
        .env("ROOT", root)
        .output()
        .context("start Xcode setup")?;
    if !output.status.success() {
        bail!("Xcode setup failed ({})", output.status);
    }
    let mut environment = Vec::new();
    for item in output.stdout.split(|byte| *byte == 0).filter(|item| !item.is_empty()) {
        let Some(equal) = item.iter().position(|byte| *byte == b'=') else {
            continue;
        };
        environment.push((
            OsString::from(String::from_utf8_lossy(&item[..equal]).into_owned()),
            OsString::from(String::from_utf8_lossy(&item[equal + 1..]).into_owned()),
        ));
    }
    Ok(environment)
}

fn archive_device(root: &Path, device: &Path) -> Result<()> {
    if device.exists() {
        std::fs::remove_dir_all(device).with_context(|| device.display().to_string())?;
    }
    std::fs::create_dir_all(device).with_context(|| device.display().to_string())?;
    let archive = git(root, &["archive", "HEAD", "kernel/device"]).output().context("git archive kernel/device")?;
    if !archive.status.success() {
        bail!("git archive kernel/device failed ({})", archive.status);
    }
    let mut tar = Command::new("tar")
        .args(["-x", "-C"])
        .arg(device)
        .args(["--strip-components=2"])
        .stdin(Stdio::piped())
        .spawn()
        .context("extract the hosted device repository")?;
    tar.stdin.take().expect("piped tar stdin").write_all(&archive.stdout).context("write the hosted device archive")?;
    let status = tar.wait().context("finish the hosted device archive")?;
    if !status.success() {
        bail!("extract the hosted device repository failed ({status})");
    }
    Ok(())
}

fn set_os_profile(board: &str, profile: &str) -> Result<String> {
    let replacement = format!("os_profile = \"{profile}\"");
    let mut found = false;
    let mut lines = Vec::new();
    for line in board.lines() {
        if line.starts_with("os_profile = \"") {
            lines.push(replacement.clone());
            found = true;
        } else {
            lines.push(line.to_owned());
        }
    }
    if !found {
        bail!("build-hosted: could not set os_profile in the device board.toml");
    }
    let mut text = lines.join("\n");
    if board.ends_with('\n') {
        text.push('\n');
    }
    Ok(text)
}

fn prepend_path(directory: &Path, old: Option<OsString>) -> Result<OsString> {
    let mut paths = vec![directory.to_path_buf()];
    if let Some(old) = old {
        paths.extend(std::env::split_paths(&old));
    }
    std::env::join_paths(paths).map_err(|error| anyhow!("construct build PATH: {error}"))
}

struct Driver<'a> {
    unixnu: &'a Path,
    device: &'a Path,
    out: &'a Path,
    environment: &'a [(OsString, OsString)],
}

impl Driver<'_> {
    fn command(&self, arguments: &[OsString]) -> Command {
        let mut command = Command::new("python3");
        command
            .arg("./unixnu")
            .args(arguments)
            .arg("-D")
            .arg(self.device)
            .arg("--out")
            .arg(self.out)
            .current_dir(self.unixnu)
            .envs(self.environment.iter().cloned());
        command
    }

    fn wrapped_build(&self, toolchain: &Path, arguments: &[OsString]) -> Command {
        if cfg!(target_os = "macos")
            || (executable(Path::new("/usr/bin/xcrun"))
                && executable(Path::new("/usr/bin/plutil"))
                && executable(Path::new("/usr/bin/codesign"))
                && executable(Path::new("/bin/csh")))
        {
            return self.command(arguments);
        }
        let mut command = Command::new("bwrap");
        command.args(["--dev-bind", "/", "/", "--overlay-src", "/usr/bin", "--tmp-overlay", "/usr/bin"]);
        for shim in ["xcrun", "plutil", "codesign", "csh"] {
            let target = Path::new("/usr/bin").join(shim);
            if !target.exists() {
                command.arg("--ro-bind").arg(toolchain.join("unixnu/usrbin").join(shim)).arg(target);
            }
        }
        command.arg("--").arg("python3").arg("./unixnu").args(arguments);
        command
            .arg("-D")
            .arg(self.device)
            .arg("--out")
            .arg(self.out)
            .current_dir(self.unixnu)
            .envs(self.environment.iter().cloned());
        command
    }
}

fn apply_environment(environment: &mut Vec<(OsString, OsString)>, key: &str, value: impl AsRef<OsStr>) {
    environment.push((OsString::from(key), value.as_ref().to_os_string()));
}

fn build(config: &Config<'_>) -> Result<PathBuf> {
    if config.jobs == 0 {
        bail!("hosted kernel jobs must be positive");
    }
    let started = Instant::now();
    let root = config.root.canonicalize().with_context(|| config.root.display().to_string())?;
    if !matches!(std::env::consts::OS, "linux" | "macos") {
        bail!("build-hosted: Linux or macOS only");
    }
    let suffix = if config.name.is_empty() { String::new() } else { format!("-{}", config.name) };
    let kernel_out = root.join(format!("out/kernel-hosted{suffix}"));
    let unixnu_out = kernel_out.join("unixnu");
    let toolchain;
    let mut environment = Vec::new();
    if std::env::consts::OS == "linux" {
        toolchain = linux_toolchain(&root, config.jobs)?;
    } else {
        toolchain = PathBuf::new();
        environment = mac_environment(&root)?;
    }
    let unixnu = stage_sources(&root, config.profile)?;

    let device = root.join(format!("out/hosted-device{suffix}"));
    archive_device(&root, &device)?;
    let board = device.join("board.toml");
    let board_text = std::fs::read_to_string(&board).with_context(|| board.display().to_string())?;
    std::fs::write(&board, set_os_profile(&board_text, config.profile)?)
        .with_context(|| board.display().to_string())?;
    let defconfig = device.join("configs").join(CONFIG_NAME);
    std::fs::copy(root.join("kernel/device/configs").join(CONFIG_NAME), &defconfig)
        .with_context(|| defconfig.display().to_string())?;
    let board_text = std::fs::read_to_string(&board).with_context(|| board.display().to_string())?;
    let external = format!("{}/external/", root.display());
    let board_text = board_text.replace("../../../../external/", &external);
    std::fs::write(&board, board_text).with_context(|| board.display().to_string())?;

    let entries: Vec<String> = ARCHIVES.iter().map(|name| format!("oneios-tool kernel gen {name}")).collect();
    hosted_device::archives_main(&board, &defconfig, &entries)?;
    let original = config.crypto == Crypto::Original;
    let append = original.then(|| root.join("kernel/patches/oneios-hosted/optional/original-corecrypto-only.patch"));
    let series = std::env::var_os("HOSTED_SERIES")
        .map(PathBuf::from)
        .unwrap_or_else(|| root.join("kernel/patches/oneios-hosted/series"));
    hosted_device::series_main(&board, &gen::s(&series), append.as_deref())?;
    if original {
        println!("build-hosted: original corecrypto only (the kernel collection's; no source corecrypto linked)");
    }

    std::fs::create_dir_all(&unixnu_out).with_context(|| unixnu_out.display().to_string())?;
    let feeds = unixnu_out.join("feeds");
    let old_feeds = root.join("out/kernel/unixnu/feeds");
    if !feeds.exists() && old_feeds.is_dir() {
        std::os::unix::fs::symlink(&old_feeds, &feeds).with_context(|| feeds.display().to_string())?;
    }
    let bin = kernel_out.join("bin");
    std::fs::create_dir_all(&bin).with_context(|| bin.display().to_string())?;
    let staged_tool = bin.join("oneios-tool");
    if staged_tool.exists() || staged_tool.is_symlink() {
        std::fs::remove_file(&staged_tool).with_context(|| staged_tool.display().to_string())?;
    }
    std::os::unix::fs::symlink(config.tool, &staged_tool).with_context(|| staged_tool.display().to_string())?;

    let mut path = prepend_path(&bin, std::env::var_os("PATH"))?;
    if std::env::consts::OS == "linux" {
        path = prepend_path(&toolchain.join("unixnu/hostbin"), Some(path))?;
        apply_environment(&mut environment, "UNIXNU_TOOLCHAIN", toolchain.join("unixnu"));
        apply_environment(&mut environment, "ONEIOS_IOS_VERSION", "27.0");
    }
    for (key, value) in [
        ("PATH", path),
        ("UNIXNU_DEVICE", device.as_os_str().to_os_string()),
        ("UNIXNU_OUT", unixnu_out.as_os_str().to_os_string()),
        ("UNIXNU_OUT_DIR", unixnu_out.as_os_str().to_os_string()),
        ("UNIXNU", unixnu.as_os_str().to_os_string()),
        ("DEVICE", device.as_os_str().to_os_string()),
        ("ONEIOS_REPO", root.as_os_str().to_os_string()),
        ("ONEIOS_TOOL", config.tool.as_os_str().to_os_string()),
        ("KERNEL_OUT", kernel_out.as_os_str().to_os_string()),
        ("KERNEL_DEFCONFIG", OsString::from(CONFIG_NAME)),
        ("ONEIOS_OS_PROFILE", OsString::from(config.profile)),
        ("UNIXNU_SUBMODULES", OsString::from("keep")),
        ("JOBS", OsString::from(config.jobs.to_string())),
        ("UNIXNU_SOURCE_JOBS", OsString::from(config.jobs.to_string())),
        ("ONEIOS_SKIP_SOURCE_SEAL", OsString::from(if original { "1" } else { "0" })),
        ("XNU_FILESET_REFERENCE", OsString::from(if config.reference { "1" } else { "0" })),
        ("ONEIOS_CRYPTO", OsString::from(if original { "original" } else { "source" })),
    ] {
        environment.push((OsString::from(key), value));
    }

    let driver = Driver { unixnu: &unixnu, device: &device, out: &unixnu_out, environment: &environment };
    let defconfig_args = vec![OsString::from("defconfig"), OsString::from(CONFIG_NAME)];
    run_command(&mut driver.command(&defconfig_args), "UniXNU hosted defconfig")?;
    let work = unixnu_out.join("oneios").join(config.profile).join("oneios_hosted");
    let build_args = vec![
        OsString::from("build"),
        OsString::from("kernel"),
        OsString::from("--skip-prelink"),
        OsString::from("-j"),
        OsString::from(config.jobs.to_string()),
    ];
    if let Err(error) = run_command(&mut driver.wrapped_build(&toolchain, &build_args), "UniXNU hosted kernel build") {
        eprintln!("build-hosted: FAILED. Logs: {}/logs", work.display());
        if let Ok(log) = std::fs::read_to_string(work.join("logs/kernel.log")) {
            for line in log
                .lines()
                .filter(|line| {
                    ["error:", "Undefined symbols", "symbol(s) not found", "No rule to make"]
                        .iter()
                        .any(|needle| line.contains(needle))
                })
                .take(40)
            {
                eprintln!("{line}");
            }
        }
        return Err(error);
    }

    let linked = work.join("tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped");
    let initial_report = linked.with_file_name("mach.development.bcm2837.unstripped.crypto-hmac.json");
    if !original && !initial_report.is_file() {
        bail!("build-hosted: {} was not sealed", linked.display());
    }
    let output = root.join(format!("out/kernel/current-hosted{suffix}"));
    std::fs::create_dir_all(&output).with_context(|| output.display().to_string())?;
    for name in ["xnu.macho.build.json", "series.txt", "xnu.macho.crypto-hmac.json"] {
        let path = output.join(name);
        if path.exists() {
            std::fs::remove_file(path).with_context(|| output.display().to_string())?;
        }
    }
    let kernel = output.join("xnu.macho");
    std::fs::copy(&linked, &kernel).with_context(|| kernel.display().to_string())?;
    let mut post_link = Vec::new();
    if !original {
        post_link.push("seal".to_owned());
    }
    post_link.push("hosted-fixup".to_owned());
    hosted_fixup::main(&kernel)?;
    if original {
        match build_record::original_corecrypto_symbols(&work, &kernel)? {
            Some(0) => println!("build-hosted: no symbol of the source corecrypto archive in the kernel"),
            Some(count) => {
                bail!("build-hosted: the original-corecrypto kernel holds {count} symbols of the source corecrypto")
            }
            None => eprintln!("build-hosted: the corecrypto archive is missing: the no-corecrypto check was not run"),
        }
    } else {
        source_crypto::seal_file(&kernel, "", "arm64e")?;
        post_link.push("seal".to_owned());
    }
    build_record::finish(
        &root,
        if std::env::consts::OS == "macos" { "macos" } else { "linux" },
        &work,
        CONFIG_NAME,
        build_record::Place::Hosted { kernel: &kernel, post_link: &post_link },
    )?;
    if original {
        let record = gen::read_json(&kernel.with_file_name("xnu.macho.build.json"))?;
        if record.get("releasable").and_then(|value| value.as_bool()) != Some(true) {
            bail!(
                "build-hosted: the original-corecrypto kernel's record is not releasable (restricted_sources, linked)"
            );
        }
    }

    if config.reference {
        let reference = work.join("tree/build/xnu/fileset-reference/mach.release.bcm2837.unstripped.noctf");
        if !reference.is_file() {
            bail!("build-hosted: XNU_FILESET_REFERENCE=1 left no {}", reference.display());
        }
        std::fs::copy(&reference, output.join("reference.macho")).with_context(|| reference.display().to_string())?;
        println!("build-hosted: {}/reference.macho ({} bytes)", output.display(), std::fs::metadata(&reference)?.len());
    }
    println!(
        "build-hosted: {} ({} bytes, sha256 {}...) in {} s on {}",
        kernel.display(),
        std::fs::metadata(&kernel)?.len(),
        &gen::sha256(&kernel)?[..16],
        started.elapsed().as_secs(),
        if std::env::consts::OS == "macos" { "Darwin" } else { "Linux" }
    );
    Ok(kernel)
}

pub fn run(config: &Config<'_>) -> Result<PathBuf> {
    build(config)
}

pub fn main(args: &Args) -> Result<i32> {
    let tool = match &args.tool {
        Some(tool) => tool.clone(),
        None => std::env::current_exe().context("find oneios-tool executable")?,
    };
    run(&Config {
        root: &args.root,
        name: &args.name,
        profile: &args.profile,
        jobs: args.jobs,
        crypto: args.crypto,
        reference: args.reference,
        tool: &tool,
    })?;
    Ok(0)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn profile_edit_replaces_only_the_profile_assignment() {
        let board = "# board\nos_profile = \"old\"\nname = \"oneios\"\n";
        assert_eq!(set_os_profile(board, "new").unwrap(), "# board\nos_profile = \"new\"\nname = \"oneios\"\n");
        assert!(set_os_profile("name = \"oneios\"\n", "new").is_err());
    }

    #[test]
    fn hosted_archive_order_keeps_display_last() {
        assert_eq!(ARCHIVES.first(), Some(&"storage"));
        assert_eq!(ARCHIVES.last(), Some(&"display"));
        assert!(ARCHIVES.contains(&"fairplay"));
        assert_eq!(ARCHIVES.len(), 12);
    }
}
