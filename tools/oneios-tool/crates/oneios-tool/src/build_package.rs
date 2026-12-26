//! Assemble the release runtime without routing repo-owned orchestration through a shell.
//!
//! `oneios_package` remains the single implementation of the Apple-file rules, manifest and
//! ustar writer. This module builds or collects the inputs, checks the staged Android binaries,
//! and writes the reproducible zstd release assets.
use std::env;
use std::ffi::{OsStr, OsString};
use std::fs;
use std::io::{self, Write};
use std::os::unix::fs::{symlink, PermissionsExt};
use std::path::{Path, PathBuf};
use std::process::{Command, Output};

use oneios_common::job;
use oneios_package::pack;
use serde_json::Value;

const NDK_REVISION: &str = "28.2.13676358";
const TARGET: &str = "aarch64-linux-android";
const IOSPLUS10_PIN: &str = "146e889430bab755329dde7104cc0fa002f44bfb";
const ENT_NB: &str = "NativeAdrenoMetal";
const USAGE: &str = "usage: oneios-tool build package [--with-gunyah] [all] VERSION\n       oneios-tool build package runtime [--with-gunyah] STAGE\n       oneios-tool build package phone-tool VERSION STAGE\n       oneios-tool build package catalogs STAGE";

type Result<T> = std::result::Result<T, Failure>;

#[derive(Debug)]
struct Failure {
    message: String,
    code: i32,
}

impl Failure {
    fn new(message: impl Into<String>) -> Self {
        Self { message: message.into(), code: 1 }
    }

    fn refused(message: impl Into<String>) -> Self {
        Self { message: message.into(), code: 3 }
    }
}

impl From<io::Error> for Failure {
    fn from(error: io::Error) -> Self {
        Self::new(error.to_string())
    }
}

fn fail<T>(message: impl Into<String>) -> Result<T> {
    Err(Failure::new(message))
}

fn setting(name: &str) -> Option<OsString> {
    env::var_os(name).filter(|value| !value.is_empty())
}

fn path_setting(name: &str) -> Option<PathBuf> {
    setting(name).map(PathBuf::from)
}

fn enabled(name: &str) -> bool {
    setting(name).as_deref() == Some(OsStr::new("1"))
}

fn jobs() -> usize {
    if job::jobs_given() {
        job::jobs()
    } else {
        std::thread::available_parallelism().map_or(1, usize::from)
    }
}

fn executable(path: &Path) -> bool {
    path.metadata().is_ok_and(|meta| meta.is_file() && meta.permissions().mode() & 0o111 != 0)
}

fn mode(path: &Path, bits: u32) -> Result<()> {
    fs::set_permissions(path, fs::Permissions::from_mode(bits))?;
    Ok(())
}

fn tool() -> Result<PathBuf> {
    env::current_exe().map_err(|error| Failure::new(format!("current oneios-tool: {error}")))
}

fn checked(command: &mut Command, what: &str) -> Result<()> {
    let status = command.status().map_err(|error| {
        Failure::new(format!("{what}: could not start {}: {error}", command.get_program().to_string_lossy()))
    })?;
    if status.success() {
        Ok(())
    } else {
        fail(format!("{what}: {status}"))
    }
}

fn output(command: &mut Command, what: &str) -> Result<Output> {
    let output = command.output().map_err(|error| {
        Failure::new(format!("{what}: could not start {}: {error}", command.get_program().to_string_lossy()))
    })?;
    if !output.status.success() {
        let stderr = String::from_utf8_lossy(&output.stderr);
        return fail(format!(
            "{what}: {}{}",
            output.status,
            if stderr.trim().is_empty() { String::new() } else { format!(": {}", stderr.trim()) }
        ));
    }
    Ok(output)
}

fn stdout(command: &mut Command, what: &str) -> Result<String> {
    let output = output(command, what)?;
    String::from_utf8(output.stdout).map_err(|_| Failure::new(format!("{what}: output is not UTF-8")))
}

fn require_program(name: &str) -> Result<()> {
    let path = setting("PATH").unwrap_or_default();
    if env::split_paths(&path).any(|dir| executable(&dir.join(name))) {
        Ok(())
    } else {
        fail(format!("missing host tool {name}"))
    }
}

fn valid_version(version: &str) -> bool {
    let (core, suffix) = version.split_once('-').map_or((version, None), |(a, b)| (a, Some(b)));
    let numbers: Vec<_> = core.split('.').collect();
    let core_ok =
        numbers.len() == 3 && numbers.iter().all(|part| !part.is_empty() && part.bytes().all(|b| b.is_ascii_digit()));
    let suffix_ok = suffix.is_none_or(|s| {
        let mut bytes = s.bytes();
        bytes.next().is_some_and(|b| b.is_ascii_alphanumeric()) && bytes.all(|b| b.is_ascii_alphanumeric() || b == b'.')
    });
    core_ok && suffix_ok
}

struct Scratch(PathBuf);

impl Drop for Scratch {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

struct Ndk {
    root: PathBuf,
    bin: PathBuf,
}

fn ndk() -> Result<Ndk> {
    let home = path_setting("HOME");
    let sdk_default = home
        .as_ref()
        .map(|home| home.join(if cfg!(target_os = "macos") { "Library/Android/sdk" } else { "Android/Sdk" }));
    let root = path_setting("ANDROID_NDK_ROOT")
        .or_else(|| path_setting("NDK"))
        .or_else(|| path_setting("ANDROID_SDK_ROOT").map(|sdk| sdk.join("ndk").join(NDK_REVISION)))
        .or_else(|| sdk_default.map(|sdk| sdk.join("ndk").join(NDK_REVISION)))
        .ok_or_else(|| Failure::new("set ANDROID_NDK_ROOT to the pinned Android NDK"))?;
    let properties = root.join("source.properties");
    let found = fs::read_to_string(&properties).unwrap_or_default().lines().find_map(|line| {
        line.strip_prefix("Pkg.Revision")
            .and_then(|rest| rest.split_once('=').map(|(_, value)| value.trim().to_owned()))
    });
    if found.as_deref() != Some(NDK_REVISION) {
        return fail(format!(
            "NDK {NDK_REVISION} needed at {} (found '{}')",
            root.display(),
            found.as_deref().unwrap_or("none")
        ));
    }
    let prebuilt = root.join("toolchains/llvm/prebuilt");
    let mut bins: Vec<PathBuf> = fs::read_dir(&prebuilt)
        .map_err(|error| Failure::new(format!("{}: {error}", prebuilt.display())))?
        .filter_map(std::result::Result::ok)
        .map(|entry| entry.path().join("bin"))
        .filter(|path| executable(&path.join("llvm-strip")))
        .collect();
    bins.sort();
    let bin = bins.pop().ok_or_else(|| Failure::new(format!("no LLVM tools under {prebuilt:?}")))?;
    let clang = bin.join("aarch64-linux-android30-clang");
    if !executable(&clang) {
        return fail(format!("no {}", clang.display()));
    }
    Ok(Ndk { root, bin })
}

fn copy_file(source: &Path, dest: &Path) -> Result<()> {
    if let Some(parent) = dest.parent() {
        fs::create_dir_all(parent)?;
    }
    fs::copy(source, dest)
        .map_err(|error| Failure::new(format!("copy {} to {}: {error}", source.display(), dest.display())))?;
    let permissions = fs::metadata(source)?.permissions();
    fs::set_permissions(dest, permissions)?;
    Ok(())
}

fn copy_tree(source: &Path, dest: &Path) -> Result<()> {
    let meta = fs::symlink_metadata(source)?;
    if meta.file_type().is_symlink() {
        if let Some(parent) = dest.parent() {
            fs::create_dir_all(parent)?;
        }
        let target = fs::read_link(source)?;
        symlink(target, dest)?;
        return Ok(());
    }
    if meta.is_dir() {
        fs::create_dir_all(dest)?;
        let mut entries: Vec<_> = fs::read_dir(source)?.collect::<std::result::Result<_, _>>()?;
        entries.sort_by_key(|entry| entry.file_name());
        for entry in entries {
            copy_tree(&entry.path(), &dest.join(entry.file_name()))?;
        }
    } else if meta.is_file() {
        copy_file(source, dest)?;
    } else {
        return fail(format!("{}: not a regular file, directory or symbolic link", source.display()));
    }
    Ok(())
}

fn copy_tree_contents(source: &Path, dest: &Path) -> Result<()> {
    let mut entries: Vec<_> = fs::read_dir(source)
        .map_err(|error| Failure::new(format!("{}: {error}", source.display())))?
        .collect::<std::result::Result<_, _>>()?;
    entries.sort_by_key(|entry| entry.file_name());
    for entry in entries {
        copy_tree(&entry.path(), &dest.join(entry.file_name()))?;
    }
    Ok(())
}

fn runtime_stage(root: &Path, stage: &Path, with_gunyah: bool, workers: usize) -> Result<bool> {
    job::step("Android runtime");
    let tool = tool()?;
    if root.join("runtime/build.sh").is_file() || root.join("runtime/Cargo.toml").is_file() {
        println!("package: build runtime");
        let mut command = Command::new(tool);
        command.args(["build", "--progress", "off", "runtime"]);
        command.env("JOBS", workers.max(1).to_string());
        if with_gunyah && setting("GUNYAH_BIN").is_none() && root.join("runtime/gunyah/Cargo.toml").is_file() {
            command.arg("--with-gunyah");
        }
        command.arg(stage).env("ONEIOS_ROOT", root).env("SOURCE_DATE_EPOCH", source_epoch(root)?);
        if let Some(ndk) = path_setting("NDK") {
            command.env("NDK", ndk);
        }
        checked(&mut command, "runtime build")?;
        if !stage.join("bin/xnuhost").is_file() {
            return fail("runtime build left no bin/xnuhost");
        }
        Ok(false)
    } else {
        println!("package: no runtime builder yet: placeholder xnuhost");
        let ndk = ndk()?;
        fs::create_dir_all(stage.join("bin"))?;
        let api = setting("ANDROID_API").unwrap_or_else(|| OsString::from("35"));
        let clang = ndk.bin.join(format!("aarch64-linux-android{}-clang", api.to_string_lossy()));
        if !executable(&clang) {
            return fail(format!("no {}", clang.display()));
        }
        checked(
            Command::new("rustc")
                .args([
                    "--edition",
                    "2021",
                    "--target",
                    TARGET,
                    "-C",
                    "opt-level=s",
                    "-C",
                    "panic=abort",
                    "-C",
                    "relocation-model=static",
                    "-C",
                ])
                .arg(format!("linker={}", clang.display()))
                .args([
                    "-C",
                    "link-arg=-nostdlib",
                    "-C",
                    "link-arg=-static",
                    "-C",
                    "link-arg=-Wl,-e,_start",
                    "-C",
                    "link-arg=-Wl,--build-id=none",
                    "-C",
                    "strip=symbols",
                    "-A",
                    "linker_messages",
                    "-o",
                ])
                .arg(stage.join("bin/xnuhost"))
                .arg(root.join("runtime/package/placeholder-xnuhost.rs")),
            "placeholder xnuhost",
        )?;
        Ok(true)
    }
}

fn phone_tool(root: &Path, stage: &Path, version: &str, ndk: &Ndk, workers: usize) -> Result<()> {
    job::step("phone oneios-tool");
    let source = if let Some(source) = path_setting("ONEIOS_TOOL_ANDROID") {
        if !source.is_file() {
            return fail(format!("ONEIOS_TOOL_ANDROID={} is not a file", source.display()));
        }
        source
    } else {
        println!("package: oneios-tool for {TARGET} (cargo build --release --target {TARGET})");
        let cargo = setting("HOME")
            .map(PathBuf::from)
            .map(|home| home.join(".cargo/bin/cargo"))
            .filter(|path| executable(path))
            .unwrap_or_else(|| PathBuf::from("cargo"));
        let clang = ndk.bin.join("aarch64-linux-android30-clang");
        let mut command = Command::new(&cargo);
        command
            .env("ONEIOS_VERSION", version)
            .env("SOURCE_DATE_EPOCH", source_epoch(root)?)
            .env("CC_aarch64_linux_android", &clang)
            .env("AR_aarch64_linux_android", ndk.bin.join("llvm-ar"))
            .env("CARGO_TARGET_AARCH64_LINUX_ANDROID_LINKER", &clang)
            .args(["build", "--release", "--locked", "--target", TARGET, "--jobs"])
            .arg(workers.max(1).to_string())
            .args(["-p", "oneios-tool", "--manifest-path"])
            .arg(root.join("tools/oneios-tool/Cargo.toml"));
        checked(&mut command, "oneios-tool Android build")
            .map_err(|error| Failure::new(format!("{} (rustup target add {TARGET}?)", error.message)))?;
        let target = path_setting("CARGO_TARGET_DIR").unwrap_or_else(|| root.join("tools/oneios-tool/target"));
        let target = std::path::absolute(target)?;
        let binary = target.join(TARGET).join("release/oneios-tool");
        if !binary.is_file() {
            return fail(format!("no {} after the build", binary.display()));
        }
        binary
    };
    fs::create_dir_all(stage.join("bin"))?;
    let dest = stage.join("bin/oneios-tool");
    checked(
        Command::new(ndk.bin.join("llvm-strip")).args(["--strip-all", "-o"]).arg(&dest).arg(&source),
        "strip phone oneios-tool",
    )?;
    let headers = stdout(
        Command::new(ndk.bin.join("llvm-readelf")).args(["-h", "-l", "-S"]).arg(&dest),
        "read phone oneios-tool",
    )?;
    if !headers.lines().any(|line| line.contains("Type:") && line.split_whitespace().any(|word| word == "DYN")) {
        return fail("bin/oneios-tool is not a position-independent arm64 executable");
    }
    if !headers.contains("/system/bin/linker64") {
        return fail("bin/oneios-tool does not name /system/bin/linker64");
    }
    for section in [
        ".symtab",
        ".debug_info",
        ".debug_line",
        ".debug_abbrev",
        ".debug_str",
        ".debug_ranges",
        ".debug_rnglists",
        ".debug_loclists",
        ".debug_aranges",
    ] {
        if headers.lines().any(|line| line.split_whitespace().any(|word| word == section)) {
            return fail("bin/oneios-tool still has a symbol table or debug sections");
        }
    }
    mode(&dest, 0o755)?;
    Ok(())
}

fn catalogs(root: &Path, stage: &Path) -> Result<()> {
    job::step("runtime catalogs");
    let tool = tool()?;
    let lib = stage.join("lib");
    let profiles = lib.join("profiles");
    fs::create_dir_all(&profiles)?;
    let mut entries: Vec<_> = fs::read_dir(root.join("profiles"))?.collect::<std::result::Result<_, _>>()?;
    entries.sort_by_key(|entry| entry.file_name());
    for entry in entries {
        let name = entry.file_name();
        if entry.path().extension() == Some(OsStr::new("toml")) {
            let name = name.to_string_lossy().replace(',', "-");
            let dest = profiles.join(name);
            copy_file(&entry.path(), &dest)?;
            mode(&dest, 0o644)?;
        }
    }
    let switches = lib.join("switches.json");
    let data = output(Command::new(&tool).args(["switches", "--json"]), "oneios-tool switches --json")?;
    fs::write(&switches, data.stdout)?;
    output(Command::new(&tool).args(["switches", "--json", "--runtime"]).arg(stage), "read back lib/switches.json")?;
    mode(&switches, 0o644)?;
    let devices = lib.join("devices.json");
    let data = output(Command::new(&tool).args(["devices", "--json"]), "oneios-tool devices --json")?;
    fs::write(&devices, data.stdout)?;
    mode(&devices, 0o644)?;
    let checks = lib.join("checks.json");
    let data = output(Command::new(&tool).args(["checks", "--json"]), "oneios-tool checks --json")?;
    fs::write(&checks, data.stdout)?;
    mode(&checks, 0o644)?;
    for build in oneios_phone::kb::BUILDS {
        let kb_dir = lib.join("kb").join(build);
        oneios_phone::kb::stage_to(root, &kb_dir, build)
            .map_err(|error| Failure::new(format!("stage lib/kb/{build}: {error:#}")))?;
        for relative in walk_files(&kb_dir)? {
            mode(&kb_dir.join(relative), 0o644)?;
        }
    }
    Ok(())
}

fn scripts(root: &Path, stage: &Path) -> Result<()> {
    let source = root.join("runtime/scripts");
    if source.is_dir() && fs::read_dir(&source)?.next().is_some() {
        copy_tree_contents(&source, &stage.join("scripts"))?;
        for relative in walk_files(&stage.join("scripts"))? {
            let path = stage.join("scripts").join(&relative);
            let script = fs::read(&path)?.starts_with(b"#!");
            mode(&path, if script { 0o755 } else { 0o644 })?;
        }
    }
    Ok(())
}

fn walk_files(root: &Path) -> Result<Vec<String>> {
    fn walk(base: &Path, dir: &Path, out: &mut Vec<String>) -> Result<()> {
        let mut entries: Vec<_> = fs::read_dir(dir)?.collect::<std::result::Result<_, _>>()?;
        entries.sort_by_key(|entry| entry.file_name());
        for entry in entries {
            let path = entry.path();
            let meta = fs::symlink_metadata(&path)?;
            if meta.is_dir() {
                walk(base, &path, out)?;
            } else {
                let relative = path.strip_prefix(base).map_err(|error| Failure::new(error.to_string()))?;
                out.push(
                    relative
                        .to_str()
                        .ok_or_else(|| Failure::new(format!("{}: path is not UTF-8", relative.display())))?
                        .to_owned(),
                );
            }
        }
        Ok(())
    }
    let mut out = Vec::new();
    if root.exists() {
        walk(root, root, &mut out)?;
    }
    out.sort();
    Ok(out)
}

fn read_json(path: &Path) -> Result<Value> {
    let data = fs::read(path).map_err(|error| Failure::new(format!("{}: {error}", path.display())))?;
    serde_json::from_slice(&data).map_err(|error| Failure::new(format!("{}: {error}", path.display())))
}

fn json_string<'a>(value: &'a Value, key: &str) -> Option<&'a str> {
    value.get(key).and_then(Value::as_str)
}

fn build_id(record: &Path) -> Result<String> {
    let json = read_json(record)?;
    Ok(json_string(&json, "build_id").unwrap_or_default().to_owned())
}

fn kernel(root: &Path, stage: &Path) -> Result<bool> {
    job::step("kernels");
    let dir = path_setting("KERNEL_DIR").unwrap_or_else(|| root.join("out/kernel/current"));
    let kernel = dir.join("xnu.macho");
    let record = dir.join("xnu.macho.build.json");
    let releasable_false = kernel.is_file()
        && read_json(&record).ok().and_then(|value| value.get("releasable").and_then(Value::as_bool)) == Some(false);
    let have = if releasable_false && !enabled("REQUIRE_KERNEL") {
        println!("package: the kernel at {} is not releasable (see its build record): runtime only", dir.display());
        false
    } else if kernel.is_file() {
        copy_file(&kernel, &stage.join("kernel/xnu.macho"))?;
        copy_file(&record, &stage.join("kernel/xnu.macho.build.json"))?;
        mode(&stage.join("kernel/xnu.macho"), 0o644)?;
        mode(&stage.join("kernel/xnu.macho.build.json"), 0o644)?;
        println!("package: kernel {}", build_id(&record)?);
        true
    } else {
        println!("package: no kernel at {} (runtime only)", dir.display());
        false
    };
    for dir in split_dirs("KERNEL_MORE_DIRS") {
        if !have {
            return fail("KERNEL_MORE_DIRS without a default kernel: runtime.json \"kernel\" names kernel/xnu.macho");
        }
        let kernel = dir.join("xnu.macho");
        let record = dir.join("xnu.macho.build.json");
        if !kernel.is_file() || !record.is_file() {
            return fail(format!("KERNEL_MORE_DIRS: {} holds no xnu.macho with its build record", dir.display()));
        }
        let value = read_json(&record)?;
        if value.get("releasable").and_then(Value::as_bool) != Some(true) {
            return fail(format!(
                "KERNEL_MORE_DIRS: the kernel at {} is not releasable (see its build record)",
                dir.display()
            ));
        }
        let profile = json_string(&value, "profile").unwrap_or_default();
        let build = profile.rsplit('-').next().unwrap_or_default();
        if build.is_empty() || !build.bytes().all(|b| b.is_ascii_alphanumeric()) {
            return fail(format!("KERNEL_MORE_DIRS: {}'s record names profile '{profile}'", dir.display()));
        }
        let dest = stage.join("kernel").join(build);
        if dest.exists() {
            return fail(format!("KERNEL_MORE_DIRS: a second kernel for build {build} ({})", dir.display()));
        }
        copy_file(&kernel, &dest.join("xnu.macho"))?;
        copy_file(&record, &dest.join("xnu.macho.build.json"))?;
        mode(&dest.join("xnu.macho"), 0o644)?;
        mode(&dest.join("xnu.macho.build.json"), 0o644)?;
        println!("package: kernel for {build} {} (kernel/{build}/)", build_id(&record)?);
    }
    Ok(have)
}

fn split_dirs(name: &str) -> Vec<PathBuf> {
    setting(name).unwrap_or_default().to_string_lossy().split_whitespace().map(PathBuf::from).collect()
}

fn pack_addon(stage: &Path, have_kernel: bool, addon: &Path, dest: &str) -> Result<()> {
    if !have_kernel {
        return fail(format!("{dest} needs a kernel in the package (the boot addon is its sidecar)"));
    }
    let hashes = PathBuf::from(format!("{}.cdhashes", addon.display()));
    if !addon.is_file() || !hashes.is_file() {
        return fail(format!(
            "{} and {} (the pair oneios-tool ios addon writes) are needed",
            addon.display(),
            hashes.display()
        ));
    }
    let data = fs::read(addon)?;
    if data.get(..8) != Some(b"NGPUADD2") {
        return fail(format!(
            "{} is not a boot addon (NGPUADD2): make one with oneios-tool ios addon",
            addon.display()
        ));
    }
    if data.len() > 64 << 20 {
        return fail(format!(
            "{} is {} bytes, over xnuhost's 64 MiB limit for the boot addon",
            addon.display(),
            data.len()
        ));
    }
    let text = fs::read_to_string(&hashes)?;
    let mut count = 0;
    for line in text.lines() {
        if line.is_empty() || line.starts_with('#') {
            continue;
        }
        let word = line.split_whitespace().next().unwrap_or_default();
        if word.len() != 40 || !word.bytes().all(|b| b.is_ascii_hexdigit()) {
            return fail(format!(
                "{}: {} is not a 40-digit CDHash",
                hashes.display(),
                line.split(' ').next().unwrap_or_default()
            ));
        }
        count += 1;
    }
    if count == 0 {
        return fail(format!("{} lists no CDHash: the plug-in's code would not be trusted", hashes.display()));
    }
    let dest_path = stage.join(dest);
    if dest_path.exists() {
        return fail(format!("a second boot addon for {dest} ({})", addon.display()));
    }
    copy_file(addon, &dest_path)?;
    copy_file(&hashes, &PathBuf::from(format!("{}.cdhashes", dest_path.display())))?;
    mode(&dest_path, 0o644)?;
    mode(&PathBuf::from(format!("{}.cdhashes", dest_path.display())), 0o644)?;
    println!("package: boot addon {} bytes, {count} CDHashes ({dest})", data.len());
    Ok(())
}

fn source_pin(record: &Path, name: &str, default: &str) -> Result<String> {
    if record.as_os_str().is_empty() {
        return Ok(default.to_owned());
    }
    let json = read_json(record)?;
    Ok(json.get("sources").and_then(|sources| sources.get(name)).and_then(Value::as_str).unwrap_or(default).to_owned())
}

fn reference(root: &Path, name: &str, kernel_pins: bool) -> (String, String) {
    let mut files = vec![root.join("scripts/setup/get-references.sh")];
    if kernel_pins {
        files.push(root.join("kernel/pins.sh"));
    }
    for file in files {
        let Ok(text) = fs::read_to_string(file) else {
            continue;
        };
        for line in text.lines() {
            let words: Vec<_> = line.split_whitespace().collect();
            if words.len() >= 3 && words[0] == name && words[1].starts_with("https:") {
                return (words[1].to_owned(), words[2].to_owned());
            }
        }
    }
    (String::new(), String::new())
}

const METAL_SOURCES: &[&str] = &[
    "NativeMetal",
    "metal2vulkan",
    "mesa-droidvm",
    "Droid-VM-UniXNU",
    "NativeAdreno",
    "AdrenoPM4",
    "NativeMobileDisplay",
];
const METAL_LICENSES: &[&str] = &[
    "NativeMetal/LICENSE",
    "metal2vulkan/LICENSE",
    "metal2vulkan/LICENSE-GPL-2.0",
    "metal2vulkan/LICENSE-GPL-3.0",
    "metal2vulkan/LICENSE-LGPL-3.0",
    "mesa-droidvm/LICENSING.md",
    "mesa-droidvm/licenses",
    "Droid-VM-UniXNU/LICENSE",
    "NativeAdreno/LICENSE",
    "AdrenoPM4/LICENSE",
    "NativeMobileDisplay/LICENSE",
];

fn append_license_files(out: &mut String, base: &Path, relative: &str, label_base: &Path) -> Result<()> {
    let path = base.join(relative);
    if !path.exists() {
        return fail(format!(
            "no {}: the plug-in's licence texts come from the pinned source checkouts",
            path.display()
        ));
    }
    let mut files =
        if path.is_dir() { walk_files(&path)?.into_iter().map(|name| path.join(name)).collect() } else { vec![path] };
    files.sort();
    for file in files {
        let label = file.strip_prefix(label_base).unwrap_or(&file).to_string_lossy();
        out.push_str(&format!("\n==== {label}\n\n"));
        out.push_str(&fs::read_to_string(&file).map_err(|error| Failure::new(format!("{}: {error}", file.display())))?);
    }
    Ok(())
}

fn metal_notice(root: &Path, guest: &Path, metal: &Path) -> Result<()> {
    let licenses = path_setting("METAL_LICENSES_DIR").unwrap_or_else(|| root.join("external"));
    let record = metal.join("NativeAdrenoMetal.build.json");
    let mut out = String::from(
        "lib/guest/: OneiOS's iOS plug-ins, run by the guest (iOS), never on Android. NativeAdrenoMetal.bundle is built\nfrom these sources (NativeAdrenoMetal.build.json \"sources\"; this repository's userland/metal/ has the patches\napplied to them, at the commit runtime.json names), linked against stubs of the SDK, with no Apple code in it:\n\n",
    );
    for name in METAL_SOURCES {
        let (url, fallback) = reference(root, name, true);
        let pin = source_pin(&record, name, &fallback)?;
        out.push_str(&format!("  {name} {url} {pin}\n"));
    }
    out.push_str("\nmetal2vulkan is GPL-2.0-or-later or LGPL-3.0-or-later; Mesa (Turnip) MIT and the licences of its LICENSING.md;\nNativeMetal, NativeAdreno and AdrenoPM4 MIT; Droid-VM-UniXNU and NativeMobileDisplay BSD-2-Clause-Patent.\nThe corresponding source is at the URLs and commits above. Their licence texts follow.\n");
    for relative in METAL_LICENSES {
        append_license_files(&mut out, &licenses, relative, &licenses)?;
    }
    fs::write(guest.join("NOTICE"), out)?;
    Ok(())
}

fn validate_metal_dir(dir: &Path, prefix: &str) -> Result<(PathBuf, PathBuf)> {
    let bundle = dir.join("NativeAdrenoMetal.bundle");
    let record = dir.join("NativeAdrenoMetal.build.json");
    if !bundle.join(ENT_NB).is_file() || !bundle.join("oneios-target").is_file() || !record.is_file() {
        return fail(format!("{prefix}{} holds no whole NativeAdrenoMetal.bundle (NativeAdrenoMetal, oneios-target) with NativeAdrenoMetal.build.json beside it (userland/metal/build.sh)", dir.display()));
    }
    Ok((bundle, record))
}

fn guests(root: &Path, stage: &Path, have_kernel: bool) -> Result<bool> {
    job::step("guest plug-ins");
    let guest = stage.join("lib/guest");
    let metal = path_setting("METAL_DIR");
    let have_metal = if let Some(metal) = &metal {
        let (bundle, _) = validate_metal_dir(metal, "METAL_DIR=")?;
        copy_tree(&bundle, &guest.join("NativeAdrenoMetal.bundle"))?;
        copy_file(&metal.join("NativeAdrenoMetal.build.json"), &guest.join("NativeAdrenoMetal.build.json"))?;
        metal_notice(root, &guest, metal)?;
        let target = fs::read_to_string(bundle.join("oneios-target"))?;
        println!("package: Metal plug-in for {} from {}", target.trim_end(), metal.display());
        true
    } else if enabled("REQUIRE_METAL") {
        return fail("REQUIRE_METAL=1 and no METAL_DIR (userland/metal/build.sh's output folder)");
    } else {
        println!("package: no METAL_DIR: no Metal plug-in (an image made on the phone with this runtime composites on the CPU)");
        false
    };
    if let Some(camera) = path_setting("CAMERA_DIR") {
        if !have_metal {
            return fail("CAMERA_DIR without METAL_DIR: the bundle's oneios-target says which iOS both are for");
        }
        let plugin = camera.join("H9ISP.mediacapture");
        if !plugin.is_file() {
            return fail(format!(
                "CAMERA_DIR={} has no H9ISP.mediacapture (userland/camera/build.sh)",
                camera.display()
            ));
        }
        copy_file(&plugin, &guest.join("camera/H9ISP.mediacapture"))?;
        println!("package: capture plug-in from {}", camera.display());
    }
    if let Some(addon) = path_setting("ONEIOS_GPUADDON") {
        pack_addon(stage, have_kernel, &addon, "kernel/gpuaddon")?;
    }
    let more = split_dirs("METAL_MORE_DIRS");
    for dir in &more {
        if !have_metal {
            return fail("METAL_MORE_DIRS without METAL_DIR: runtime.json \"metal\" names the default target's bundle");
        }
        let (bundle, record) = validate_metal_dir(dir, "METAL_MORE_DIRS: ")?;
        let target = fs::read_to_string(bundle.join("oneios-target"))?;
        let target = target.trim_end_matches('\n');
        let Some((device, build)) = target.split_once(' ') else {
            return fail(format!("{}/oneios-target says '{target}', not '<device> <build>'", bundle.display()));
        };
        if device.is_empty() || build.is_empty() || !build.bytes().all(|b| b.is_ascii_alphanumeric()) {
            return fail(format!("{}/oneios-target says '{target}', not '<device> <build>'", bundle.display()));
        }
        let dest = guest.join(build);
        if dest.exists() {
            return fail(format!("METAL_MORE_DIRS: a second bundle for build {build} ({})", dir.display()));
        }
        let default_record = metal.as_ref().unwrap().join("NativeAdrenoMetal.build.json");
        for name in METAL_SOURCES {
            if source_pin(&record, name, "none")? != source_pin(&default_record, name, "none")? {
                return fail(format!("{} is built from another {name} than {} (lib/guest/NOTICE lists the default's sources): build both from one checkout", dir.display(), metal.as_ref().unwrap().display()));
            }
        }
        copy_tree(&bundle, &dest.join("NativeAdrenoMetal.bundle"))?;
        copy_file(&record, &dest.join("NativeAdrenoMetal.build.json"))?;
        println!("package: Metal plug-in for {target} from {} (lib/guest/{build}/)", dir.display());
        let camera = dir.join("camera/H9ISP.mediacapture");
        if camera.is_file() {
            copy_file(&camera, &dest.join("camera/H9ISP.mediacapture"))?;
            println!("package: capture plug-in for {target} from {}/camera", dir.display());
        }
    }
    if enabled("METAL_BOOT_ADDON") {
        let Some(metal) = &metal else {
            return fail("METAL_BOOT_ADDON=1 without METAL_DIR");
        };
        if !stage.join("kernel/gpuaddon").exists() {
            pack_addon(stage, have_kernel, &metal.join("NativeAdrenoMetal.gpuaddon"), "kernel/gpuaddon")?;
        }
        for dir in &more {
            let target = fs::read_to_string(dir.join("NativeAdrenoMetal.bundle/oneios-target"))?;
            let build = target.trim_end().split_once(' ').map(|(_, build)| build).unwrap_or_default();
            pack_addon(
                stage,
                have_kernel,
                &dir.join("NativeAdrenoMetal.gpuaddon"),
                &format!("kernel/{build}/gpuaddon"),
            )?;
        }
    }
    metal_a56(root, &guest)?;
    Ok(have_metal)
}

fn metal_a56(root: &Path, guest: &Path) -> Result<()> {
    let Some(dir) = path_setting("METAL_AMD_DIR") else {
        if enabled("REQUIRE_METAL_AMD") {
            return fail("REQUIRE_METAL_AMD=1 and no METAL_AMD_DIR (userland/metal-amd's output folder)");
        }
        return Ok(());
    };
    let metal = dir.join("OneiOSRadeonMetal.bundle");
    let gl = dir.join("gl/OneiOSRadeonGL.bundle");
    if !metal.join("OneiOSRadeonMetal").is_file()
        || !metal.join("libOneiOSRadeonAir.dylib").is_file()
        || !metal.join("oneios-target").is_file()
    {
        return fail(format!(
            "METAL_AMD_DIR={} holds no whole OneiOSRadeonMetal.bundle (userland/metal-amd/air/build.sh plugin)",
            dir.display()
        ));
    }
    if !gl.join("OneiOSRadeonGL").is_file() || !gl.join("oneios-target").is_file() {
        return fail(format!(
            "METAL_AMD_DIR={} holds no whole gl/OneiOSRadeonGL.bundle (userland/metal-amd/build.sh all)",
            dir.display()
        ));
    }
    let target = fs::read_to_string(metal.join("oneios-target"))?.trim_end().to_owned();
    let gl_target = fs::read_to_string(gl.join("oneios-target"))?.trim_end().to_owned();
    if target != gl_target {
        return fail(format!("OneiOSRadeonGL.bundle is for {gl_target}, OneiOSRadeonMetal.bundle for {target}"));
    }
    copy_tree(&metal, &guest.join("OneiOSRadeonMetal.bundle"))?;
    copy_tree(&gl, &guest.join("OneiOSRadeonGL.bundle"))?;
    oneios_ios::metal::bundle_record(
        root,
        &guest.join("OneiOSRadeonMetal.bundle"),
        &guest.join("OneiOSRadeonMetal.build.json"),
        &target,
        &["mesa-droidvm".to_owned(), "Jesvi-iOS".to_owned()],
    )
    .map_err(|error| Failure::new(error.to_string()))?;
    oneios_ios::metal::bundle_record(
        root,
        &guest.join("OneiOSRadeonGL.bundle"),
        &guest.join("OneiOSRadeonGL.build.json"),
        &target,
        &["mesa-droidvm".to_owned(), format!("iOSPlus10={IOSPLUS10_PIN}")],
    )
    .map_err(|error| Failure::new(error.to_string()))?;
    println!("package: the A56's GPU plug-ins (Metal, OpenGL ES) for {target} from {}", dir.display());
    let libdrm = dir.join("libdrm-2.4.133/amdgpu/amdgpu_bo.c");
    if !libdrm.is_file() {
        return fail(format!(
            "no {}: libdrm's notice comes from the A56 Mesa build (userland/metal-amd/build.sh)",
            libdrm.display()
        ));
    }
    let mut out = fs::read_to_string(guest.join("NOTICE")).unwrap_or_default();
    if !out.is_empty() {
        out.push('\n');
    }
    out.push_str(&format!("lib/guest/OneiOSRadeonMetal.bundle and lib/guest/OneiOSRadeonGL.bundle: the Galaxy A56's GPU plug-ins for iOS 16.5\n({target}), run by the guest (iOS), never on Android, built from these sources (their .build.json \"sources\";\nthis repository's userland/metal-amd/ has the patches and the ported code, at the commit runtime.json names),\nlinked against stubs of the SDK, with no Apple code in them:\n\n"));
    for name in ["mesa-droidvm", "Jesvi-iOS"] {
        let (url, pin) = reference(root, name, false);
        out.push_str(&format!("  {name} {url} {pin}\n"));
    }
    out.push_str(&format!("  iOSPlus10 https://github.com/akshaynexus/iOSPlus10.git {IOSPLUS10_PIN} (NegroniGL, userland/negronigl)\n  libdrm https://dri.freedesktop.org/libdrm/libdrm-2.4.133.tar.xz (2.4.133, Mesa's subprojects/libdrm.wrap)\n\nMesa (radeonsi, ACO, the amdgpu virtio context, Gallium) is MIT and the licences of its LICENSING.md; Jesvi-iOS's\nAIR frontend and Metal device (outside its xnu/) MIT; iOSPlus10's NegroniGL MIT; libdrm MIT. The corresponding\nsource is at the URLs and commits above. Their licence texts follow.\n"));
    let external = root.join("external");
    for relative in ["mesa-droidvm/LICENSING.md", "mesa-droidvm/licenses", "Jesvi-iOS/LICENSE", "Jesvi-iOS/NOTICE"] {
        append_license_files(&mut out, &external, relative, &external)?;
    }
    for relative in ["userland/metal-amd/NOTICE", "userland/metal-amd/gl/NOTICE"] {
        append_license_files(&mut out, root, relative, root)?;
    }
    out.push_str("\n==== libdrm 2.4.133 (amdgpu/amdgpu_bo.c, its notice)\n\n");
    for line in fs::read_to_string(&libdrm)?.lines() {
        out.push_str(line);
        out.push('\n');
        if line.contains("*/") {
            break;
        }
    }
    fs::write(guest.join("NOTICE"), out)?;
    Ok(())
}

fn notices(root: &Path, stage: &Path, version: &str, have_metal: bool, have_kernel: bool) -> Result<()> {
    let mut notice = format!("OneiOS runtime {version} (https://github.com/akshaynexus/OneiOS)\n\nThis package holds OneiOS's own code and builds only. It holds no Apple firmware: the iOS image set is\nbuilt by its owner from Apple's restore files and is never part of a release.\n");
    if have_metal {
        notice.push_str("\nlib/guest/ holds OneiOS's iOS plug-ins (the Metal plug-in, the capture plug-in), built from source: their\nlicences and sources are in lib/guest/NOTICE.\n");
    }
    if have_kernel {
        notice.push_str(&fs::read_to_string(root.join("kernel/NOTICE.kernel"))?);
    }
    fs::write(stage.join("NOTICE"), notice)?;
    let license = root.join("LICENSE");
    if license.is_file() {
        copy_file(&license, &stage.join("LICENSE"))?;
    }
    if let Some(extra) = path_setting("PACKAGE_EXTRA_DIR") {
        copy_tree_contents(&extra, stage)?;
    }
    Ok(())
}

fn binary_kind(path: &Path) -> Result<bool> {
    let data = fs::read(path)?;
    let elf = data.get(..4) == Some(b"\x7fELF")
        && data.get(4) == Some(&2)
        && data.get(5) == Some(&1)
        && data.get(18..20) == Some(&[0xb7, 0]);
    Ok(elf || data.starts_with(b"#!"))
}

fn validate_binaries(stage: &Path) -> Result<()> {
    for entry in fs::read_dir(stage.join("bin"))? {
        let entry = entry?;
        if entry.file_type()?.is_file() {
            mode(&entry.path(), 0o755)?;
            if !binary_kind(&entry.path())? {
                return fail(format!("{} is not an arm64 ELF or a script", entry.path().display()));
            }
        }
    }
    if stage.join("bin/oneios-display").exists() {
        let dex = stage.join("lib/oneios-display.dex");
        if !stage.join("bin/liboneios-display.so").is_file()
            || fs::read(&dex).ok().as_deref().map(|data| data.get(..4)) != Some(Some(b"dex\n"))
        {
            return fail("bin/oneios-display without bin/liboneios-display.so or lib/oneios-display.dex");
        }
    }
    Ok(())
}

fn validate_gunyah(stage: &Path, with_gunyah: bool) -> Result<()> {
    if with_gunyah && !executable(&stage.join("bin/oneios-gunyah")) {
        return fail(
            "--with-gunyah requires bin/oneios-gunyah to be staged (missing runtime/gunyah/Cargo.toml or GUNYAH_BIN)",
        );
    }
    Ok(())
}

fn elf_check(root: &Path, stage: &Path, ndk: &Ndk) -> Result<()> {
    job::step("package ELF checks");
    let mut command = Command::new(root.join("runtime/package/elf-check.sh"));
    command.arg(stage).env("NDK", &ndk.root);
    let status = command.status()?;
    match status.code() {
        Some(0) => Ok(()),
        Some(1) => Err(Failure::refused("Android cannot load a file of the package (the lines above; runtime/package/elf-check.sh, docs/releases.md)")),
        code => fail(format!("runtime/package/elf-check.sh could not run (exit {})", code.map_or_else(|| "signal".to_owned(), |code| code.to_string()))),
    }
}

fn pack_error(error: pack::Stop) -> Failure {
    match error {
        pack::Stop::Refused(message) => Failure::refused(message),
        pack::Stop::Failed(message) => Failure::new(message),
    }
}

fn sha256(path: &Path) -> Result<String> {
    oneios_common::sha256_file(path).map(|(_, hash)| hash).map_err(|error| Failure::new(format!("{error:#}")))
}

fn write_sum(out: &Path, name: &str) -> Result<String> {
    let hash = sha256(&out.join(name))?;
    fs::write(out.join(format!("{name}.sha256")), format!("{hash}  {name}\n"))?;
    Ok(hash)
}

fn source_epoch(root: &Path) -> Result<String> {
    if let Some(epoch) = setting("SOURCE_DATE_EPOCH") {
        return Ok(epoch.to_string_lossy().into_owned());
    }
    Ok(stdout(Command::new("git").arg("-C").arg(root).args(["log", "-1", "--format=%ct"]), "git commit time")?
        .trim()
        .to_owned())
}

fn package(root: &Path, version: &str, with_gunyah: bool) -> Result<()> {
    if !valid_version(version) {
        return Err(Failure { message: format!("usage: expected N.N.N or N.N.N-suffix; got '{version}'"), code: 2 });
    }
    require_program("zstd")?;
    require_program("git")?;
    let ndk = ndk()?;
    let root = std::path::absolute(root)?;
    let out = path_setting("OUT_DIR").unwrap_or_else(|| root.join("out/release"));
    fs::create_dir_all(&out)?;
    let out = out.canonicalize()?;
    let name = format!("oneios-runtime-{version}-arm64");
    let work = out.join(format!(".work-{version}"));
    let _ = fs::remove_dir_all(&work);
    let stage = work.join("stage");
    fs::create_dir_all(stage.join("bin"))?;
    let scratch = Scratch(work.clone());
    let epoch = source_epoch(&root)?;

    let workers = jobs();
    let placeholder = if workers > 1 && setting("ONEIOS_TOOL_ANDROID").is_none() {
        let runtime_workers = workers - workers / 2;
        let tool_workers = workers / 2;
        std::thread::scope(|scope| {
            let phone = scope.spawn(|| phone_tool(&root, &stage, version, &ndk, tool_workers));
            let runtime = runtime_stage(&root, &stage, with_gunyah, runtime_workers);
            let phone = phone.join().map_err(|_| Failure::new("phone tool worker panicked"))?;
            phone?;
            runtime
        })?
    } else {
        let placeholder = runtime_stage(&root, &stage, with_gunyah, workers)?;
        phone_tool(&root, &stage, version, &ndk, workers)?;
        placeholder
    };
    if let Some(gunyah) = path_setting("GUNYAH_BIN") {
        if !gunyah.is_file() {
            return fail(format!("GUNYAH_BIN={} is not a file", gunyah.display()));
        }
        copy_file(&gunyah, &stage.join("bin/oneios-gunyah"))?;
        mode(&stage.join("bin/oneios-gunyah"), 0o755)?;
    }
    validate_binaries(&stage)?;
    catalogs(&root, &stage)?;
    scripts(&root, &stage)?;
    let have_kernel = kernel(&root, &stage)?;
    let have_metal = guests(&root, &stage, have_kernel)?;
    notices(&root, &stage, version, have_metal, have_kernel)?;
    validate_gunyah(&stage, with_gunyah)?;
    elf_check(&root, &stage, &ndk)?;
    job::step("runtime manifest");
    let commit =
        stdout(Command::new("git").arg("-C").arg(&root).args(["rev-parse", "HEAD"]), "git commit")?.trim().to_owned();
    let dirty = stdout(
        Command::new("git").arg("-C").arg(&root).args([
            "status",
            "--porcelain",
            "--untracked-files=no",
            "--",
            "runtime",
            "kernel",
        ]),
        "git status",
    )?;
    let min_fork =
        fs::read_to_string(root.join("runtime/package/min-oneos-fork"))?.split_whitespace().collect::<String>();
    pack::manifest(
        &stage,
        version,
        &commit,
        if dirty.trim().is_empty() { "0" } else { "1" },
        &min_fork,
        if placeholder { "1" } else { "0" },
    )
    .map_err(pack_error)?;
    job::step("runtime archive");
    let mut members = vec!["runtime.json".to_owned()];
    members.extend(walk_files(&stage)?.into_iter().filter(|path| path != "runtime.json"));
    let list = work.join("members");
    fs::write(&list, members.join("\n") + "\n")?;
    let tar = work.join(format!("{name}.tar"));
    pack::archive(&stage, &list, &epoch, &tar).map_err(pack_error)?;
    let archive = out.join(format!("{name}.tar.zst"));
    checked(
        Command::new("zstd").args(["-q", "-19", &format!("-T{workers}"), "-f", "-o"]).arg(&archive).arg(&tar),
        "zstd runtime package",
    )?;
    let archive_hash = write_sum(&out, &format!("{name}.tar.zst"))?;
    copy_file(&stage.join("runtime.json"), &out.join(format!("{name}.runtime.json")))?;
    let tool_name = format!("oneios-tool-{version}-android-arm64");
    copy_file(&stage.join("bin/oneios-tool"), &out.join(&tool_name))?;
    mode(&out.join(&tool_name), 0o755)?;
    let tool_hash = write_sum(&out, &tool_name)?;
    fs::remove_dir_all(&scratch.0)?;
    println!("package: {} ({} bytes)", archive.display(), archive.metadata()?.len());
    println!("{archive_hash}  {name}.tar.zst");
    println!("package: {} ({} bytes)", out.join(&tool_name).display(), out.join(&tool_name).metadata()?.len());
    println!("{tool_hash}  {tool_name}");
    io::stdout().flush()?;
    Ok(())
}

fn standalone_phone_tool(root: &Path, version: &str, stage: &Path) -> Result<()> {
    if !valid_version(version) {
        return Err(Failure { message: format!("invalid version '{version}'"), code: 2 });
    }
    let ndk = ndk()?;
    fs::create_dir_all(stage.join("bin"))?;
    phone_tool(root, stage, version, &ndk, jobs())?;
    if !binary_kind(&stage.join("bin/oneios-tool"))? {
        return fail("bin/oneios-tool is not an arm64 ELF");
    }
    println!("package: {}", stage.join("bin/oneios-tool").display());
    Ok(())
}

pub fn run(root: &Path, args: &[String]) -> i32 {
    let mut with_gunyah = enabled("WITH_GUNYAH");
    let mut literal = false;
    let mut words = Vec::new();
    for arg in args {
        match arg.as_str() {
            "-h" | "--help" if !literal => {
                println!("{USAGE}");
                return 0;
            }
            "--with-gunyah" if !literal => with_gunyah = true,
            "--" if !literal => literal = true,
            option if !literal && option.starts_with('-') => {
                eprintln!("{USAGE}");
                return 2;
            }
            _ => words.push(arg.as_str()),
        }
    }
    let result = match words.as_slice() {
        ["runtime", stage] => runtime_stage(root, Path::new(stage), with_gunyah, jobs()).map(|_| ()),
        ["phone-tool", version, stage] if !with_gunyah => standalone_phone_tool(root, version, Path::new(stage)),
        ["catalogs", stage] if !with_gunyah => catalogs(root, Path::new(stage)),
        [version] => package(root, version, with_gunyah),
        ["all", version] => package(root, version, with_gunyah),
        _ => {
            eprintln!("{USAGE}");
            return 2;
        }
    };
    match result {
        Ok(()) => 0,
        Err(error) => {
            if error.code == 3 {
                eprintln!("package: refused: {}", error.message);
            } else {
                eprintln!("package: {}", error.message);
            }
            error.code
        }
    }
}

#[cfg(test)]
mod tests {
    use super::valid_version;

    #[test]
    fn versions_match_the_release_rule() {
        for good in ["0.1.0", "10.20.30-dev", "0.1.0-rc.1"] {
            assert!(valid_version(good), "{good}");
        }
        for bad in ["", "v0.1.0", "1.2", "1.2.3.4", "1.2.3-", "1.2.3-rc_1", "1.2.3-.rc1"] {
            assert!(!valid_version(bad), "{bad}");
        }
    }
}
