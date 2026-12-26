//! `oneios-tool build kit VERSION --out DIR [--work DIR] [--sapd DIR] [--helpers DIR]`: the SAPD kit the phone
//! fetches without a PC (docs/releases.md, "The SAPD kit"), as `sapd-kit-<VERSION>.tar.zst` with its `.sha256`.
//!
//! It is the release lane's kit build, in Rust: the two builders are run as they always were (`build guest sapd
//! --component ios,inject` for the phone signer and the inject and compatibility dylibs, no host binary and no
//! Apple asset; `build helpers core` for the signed arm64e service manager), their files are staged under
//! `WORK/stage`, every staged file is checked, and the stage is packed with the runtime package's archive helper
//! and zstd. `--sapd DIR` and `--helpers DIR` take the output of an earlier build of those two instead of
//! building them again, which is how `build all` uses this command (its guest and helpers lanes already made
//! both) and how a second kit of another version reuses one build.
//!
//! What is refused: a file of Apple's in the stage (`sapd-home/...`, `CommerceKit`, `CommerceCore`, `CoreFP`,
//! `CoreFP.icxs`), a staged file that is not one of the kit's own members, and a staged file that is not a signed
//! arm64 or arm64e Mach-O for iOS (what the phone's `image sapd-patch` requires). The archive is unpacked again
//! with the phone's own reader (`sapd kit-fetch`) and its members and bytes must be the stage's.

use std::fs;
use std::os::unix::fs::PermissionsExt;
use std::path::{Path, PathBuf};
use std::process::Command;

use clap::Parser;
use oneios_common::job;
use oneios_sapd::kit::{self, Member};

use crate::build_all::child_progress;
use crate::build_progress;

type Result<T> = std::result::Result<T, String>;

/// The notice every kit carries; `{version}` is the kit's version.
const NOTICE: &str = "OneiOS SAPD kit {version}

The files the OneiOS app needs to build the storefront-signing (SAPD) service add-on on the phone, without a PC.
Nothing of Apple's is in this archive: the four files the SAP engine loads (CoreFP, CommerceKit, CommerceCore,
CoreFP.icxs) are fetched by the phone from Apple's own update package and verified against their pinned sizes
and SHA-256 (oneios-tool sapd kit-fetch).

sapd-ios                 OneiOS's tools/sapd (MIT), a Rust port of ipatool v2.7.0's SAP engine. It links
                         Unicorn 2.1.4 statically (GPL-2.0 for Unicorn's own code), so this binary is
                         distributed under GPL-2.0; that is why the kit is not part of the MIT runtime package.
lib/libhakios-mescal.dylib, lib/libhakios-store.dylib
                         built from oosexgang/hakios-xnu-kernel components/apple-id/src (MIT for hakios's own
                         work; APSL-2.0 where it extends XNU) with OneiOS's compile-time fixes.
lib/liboneios-fairplay.dylib
                         OneiOS's tools/sapd/fairplay_serve.c (MIT).
lib/liboneios-appleid.dylib, lib/liboneios-activation.dylib, lib/liboneios-location.dylib
                         OneiOS's tools/sapd/compat (BSD-2-Clause-Patent), ported from
                         brunostjohn/ios-on-switch-lmao 9f681c3358.
oneios-init, oneios-oslog
                         OneiOS's userland/helpers (MIT).
NOTICE                   this file.

Sources: https://github.com/akshaynexus/OneiOS (tools/sapd, userland/helpers) and the pinned references in
docs/references.md.
";

#[derive(Debug, Parser)]
#[command(
    name = "oneios-tool build kit",
    about = "Build, check and pack the SAPD kit release archive (sapd-kit-<VERSION>.tar.zst)",
    args_override_self = true
)]
struct Options {
    /// Kit version; the archive is sapd-kit-<VERSION>.tar.zst.
    version: String,
    /// Where sapd-kit-<VERSION>.tar.zst and its .sha256 go (default: out/kit/<VERSION>).
    #[arg(long)]
    out: Option<PathBuf>,
    /// Work directory: the builders' output, the stage, the members list and the tar (default: <out>/work).
    #[arg(long)]
    work: Option<PathBuf>,
    /// Take the sapd build from this directory instead of running `build guest sapd --component ios,inject`.
    #[arg(long)]
    sapd: Option<PathBuf>,
    /// Take the helpers build from this directory instead of running `build helpers core`.
    #[arg(long)]
    helpers: Option<PathBuf>,
    /// Jobs made available to the builders this command starts (default: every CPU, or JOBS).
    #[arg(long)]
    jobs: Option<usize>,
}

fn io<T>(result: std::io::Result<T>, path: &Path) -> Result<T> {
    result.map_err(|error| format!("{}: {error}", path.display()))
}

fn text(path: &Path) -> String {
    path.to_string_lossy().into_owned()
}

fn remove(path: &Path) -> Result<()> {
    match fs::remove_dir_all(path) {
        Ok(()) => Ok(()),
        Err(error) if error.kind() == std::io::ErrorKind::NotFound => Ok(()),
        Err(error) => match fs::remove_file(path) {
            Ok(()) => Ok(()),
            Err(_) => Err(format!("{}: {error}", path.display())),
        },
    }
}

fn set_mode(path: &Path, mode: u32) -> Result<()> {
    io(fs::set_permissions(path, fs::Permissions::from_mode(mode)), path)
}

/// The job allowance: `--jobs`, the top-level `--jobs`, `JOBS`, then every CPU.
fn resolve_jobs(local: Option<usize>) -> Result<usize> {
    if let Some(jobs) = local {
        return (jobs > 0).then_some(jobs).ok_or_else(|| "--jobs must be a positive integer".to_owned());
    }
    if job::jobs_given() {
        return Ok(job::jobs());
    }
    if let Ok(value) = std::env::var("JOBS") {
        return value
            .parse::<usize>()
            .ok()
            .filter(|jobs| *jobs > 0)
            .ok_or_else(|| "JOBS must be a positive integer".to_owned());
    }
    Ok(std::thread::available_parallelism().map_or(1, usize::from))
}

/// One of the two existing builders, as this executable: the same `--jobs` and progress mode as `build all`
/// gives its lanes, so its phase, speed and ETA records reach whoever watches this command.
fn run_builder(root: &Path, jobs: usize, what: &str, args: &[String]) -> Result<()> {
    let tool = std::env::current_exe().map_err(|error| format!("current oneios-tool executable: {error}"))?;
    let mut command = Command::new(tool);
    command.current_dir(root).env("ONEIOS_ROOT", root);
    // Above the top-level range the allowance still reaches the builders through JOBS.
    if jobs <= job::JOBS_MAX {
        command.arg("--jobs").arg(jobs.to_string());
    }
    command.arg("build").arg("--progress").arg(child_progress(build_progress::mode())).args(args);
    command
        .env("JOBS", jobs.to_string())
        .env("CARGO_BUILD_JOBS", jobs.to_string())
        .env("RAYON_NUM_THREADS", jobs.to_string());
    let status = command.status().map_err(|error| format!("{what}: could not start: {error}"))?;
    if status.success() {
        Ok(())
    } else {
        Err(format!("{what}: {status}"))
    }
}

/// The notice of a kit version.
fn notice(version: &str) -> String {
    NOTICE.replace("{version}", version)
}

/// Whether a staged path is one of Apple's (never in a kit).
fn is_apple_path(path: &str) -> bool {
    path == oneios_sapd::SAPD_ASSETS_DIR || path.starts_with("sapd-home/") || oneios_sapd::ASSET_NAMES.contains(&path)
}

/// Whether a member comes from the helpers build (the service manager and the os_log helper) or the sapd build.
fn from_helpers(member: &Member) -> bool {
    member.path == kit::SERVICE_MANAGER || member.path == kit::SERVICE_OSLOG
}

/// The directory a member is built in: the helpers build or the sapd build.
fn built_in<'a>(member: &Member, sapd: &'a Path, helpers: &'a Path) -> &'a Path {
    if from_helpers(member) {
        helpers
    } else {
        sapd
    }
}

/// Every regular file under `stage`, as a path relative to it with `/` between the parts, in byte order.
fn staged_files(stage: &Path) -> Result<Vec<String>> {
    let mut names = Vec::new();
    let mut directories = vec![stage.to_path_buf()];
    while let Some(directory) = directories.pop() {
        for entry in io(fs::read_dir(&directory), &directory)? {
            let entry = io(entry, &directory)?;
            let path = entry.path();
            let meta = io(fs::symlink_metadata(&path), &path)?;
            if meta.is_dir() {
                directories.push(path);
            } else if meta.is_file() {
                let relative = path.strip_prefix(stage).map_err(|error| format!("{}: {error}", path.display()))?;
                names.push(relative.to_string_lossy().into_owned());
            } else {
                return Err(format!("{}: not a regular file", path.display()));
            }
        }
    }
    names.sort();
    Ok(names)
}

/// The stage's files: nothing of Apple's, nothing but the kit's own members.
fn check_members(stage: &Path) -> Result<Vec<String>> {
    let members = kit::kit_members();
    let names = staged_files(stage)?;
    for name in &names {
        if is_apple_path(name) {
            return Err(format!("the kit must not carry Apple's file {name}"));
        }
        if !members.iter().any(|member| member.path == name) {
            return Err(format!("the kit carries an unexpected file {name}"));
        }
    }
    Ok(names)
}

/// Every file but the notice is a signed arm64 or arm64e Mach-O for iOS. Returns the `image tweaks cdhash`
/// lines of the files checked.
fn check_macho(stage: &Path, names: &[String]) -> Result<Vec<String>> {
    let mut lines = Vec::new();
    for name in names {
        if name == kit::KIT_NOTICE {
            continue;
        }
        let path = stage.join(name);
        let data = io(fs::read(&path), &path)?;
        let slices = oneios_tweaks::macho::describe(&data)
            .map_err(|error| format!("a kit file is not a signed Mach-O: {name}: {error}"))?;
        if slices.is_empty() {
            return Err(format!("a kit file is not a signed Mach-O: {name}"));
        }
        let mut signed_for_ios = true;
        for slice in &slices {
            let line = format!(
                "{} {} pages={} adhoc={} platform={} minos={} id={} {}",
                slice.cdhash,
                slice.arch,
                slice.page_size,
                u8::from(slice.adhoc),
                slice.platform.as_deref().unwrap_or("None"),
                slice.minos.as_deref().unwrap_or("None"),
                slice.identifier,
                path.display()
            );
            println!("{line}");
            lines.push(line);
            signed_for_ios &=
                matches!(slice.arch.as_str(), "arm64" | "arm64e") && slice.platform.as_deref() == Some("ios");
        }
        if !signed_for_ios {
            return Err(format!("a kit file is not an arm64 or arm64e Mach-O for iOS: {name}"));
        }
    }
    Ok(lines)
}

/// The commit time of HEAD, the time every member of the archive carries.
fn git_epoch(root: &Path) -> Result<String> {
    let output = Command::new("git")
        .arg("-C")
        .arg(root)
        .args(["log", "-1", "--format=%ct"])
        .output()
        .map_err(|error| format!("git log -1 --format=%ct: {error}"))?;
    if !output.status.success() {
        return Err(format!("git log -1 --format=%ct: {}", output.status));
    }
    let epoch = String::from_utf8_lossy(&output.stdout).trim().to_owned();
    if epoch.parse::<u64>().is_err() {
        return Err(format!("git log -1 --format=%ct gave no time ({epoch:?})"));
    }
    Ok(epoch)
}

fn sha256(path: &Path) -> Result<String> {
    oneios_common::sha256_file(path).map(|(_, hash)| hash).map_err(|error| format!("{error:#}"))
}

/// The archive, read again with the phone's own reader: its members are the stage's files, and each holds the
/// staged bytes.
fn verify_archive(archive: &Path, stage: &Path, names: &[String], scratch: &Path) -> Result<()> {
    remove(scratch)?;
    io(fs::create_dir_all(scratch), scratch)?;
    let reader = kit::zstd_program(archive).map_err(|error| format!("{error:#}"))?;
    let placed = kit::unpack_kit(reader, scratch).map_err(|error| format!("{error:#}"))?;
    let mut unpacked: Vec<&str> = placed.iter().map(|file| file.path.as_str()).collect();
    unpacked.sort_unstable();
    let expected: Vec<&str> = names.iter().map(String::as_str).collect();
    if unpacked != expected {
        return Err(format!(
            "the kit archive's members differ from the stage: the archive holds {unpacked:?}, the stage {expected:?}"
        ));
    }
    for file in &placed {
        let staged = sha256(&stage.join(&file.path))?;
        if staged != file.sha256 {
            return Err(format!("{} in the kit archive is not the staged file", file.path));
        }
    }
    remove(scratch)
}

fn execute(root: &Path, options: Options) -> Result<()> {
    let version = kit::check_version(&options.version)?;
    let jobs = resolve_jobs(options.jobs)?;
    let asset = kit::kit_asset(&version);
    let out = options.out.clone().unwrap_or_else(|| root.join("out/kit").join(&version));
    io(fs::create_dir_all(&out), &out)?;
    let out = io(out.canonicalize(), &out)?;
    let work = options.work.clone().unwrap_or_else(|| out.join("work"));
    io(fs::create_dir_all(&work), &work)?;
    let work = io(work.canonicalize(), &work)?;
    // What this run owns in the work directory; a build handed in with --sapd or --helpers is left alone.
    for name in ["stage", "verify", "kit.tar", "members", "cdhashes.txt"] {
        remove(&work.join(name))?;
    }
    if options.sapd.is_none() {
        remove(&work.join("sapd"))?;
    }
    if options.helpers.is_none() {
        remove(&work.join("helpers"))?;
    }

    // The phone signer and the inject and compatibility dylibs: no host binary and, above all, no Apple file
    // (the assets component is not selected, so nothing of Apple's is fetched or staged).
    job::step("kit sapd");
    let sapd = match &options.sapd {
        Some(directory) => directory.clone(),
        None => {
            let directory = work.join("sapd");
            let args = ["guest", "sapd", "--component", "ios,inject", "--out"]
                .map(str::to_owned)
                .into_iter()
                .chain([text(&directory)])
                .collect::<Vec<_>>();
            run_builder(root, jobs, "build guest sapd", &args)?;
            directory
        }
    };
    // The signed arm64e service manager, and the os_log helper beside it when it was built.
    job::step("kit helpers");
    let helpers = match &options.helpers {
        Some(directory) => directory.clone(),
        None => {
            let directory = work.join("helpers");
            run_builder(root, jobs, "build helpers", &["helpers".to_owned(), "core".to_owned(), text(&directory)])?;
            directory
        }
    };

    job::step("kit stage");
    let stage = work.join("stage");
    io(fs::create_dir_all(stage.join("lib")), &stage)?;
    let members = kit::kit_members();
    let progress = job::Progress::new("kit stage", "files", members.len() as u64);
    for member in &members {
        let target = stage.join(member.path);
        if member.path == kit::KIT_NOTICE {
            io(fs::write(&target, notice(&version)), &target)?;
            set_mode(&target, 0o644)?;
        } else {
            let source = built_in(member, &sapd, &helpers).join(member.path);
            let built = fs::metadata(&source).map(|meta| meta.is_file() && meta.len() > 0).unwrap_or(false);
            if !built {
                if member.required {
                    let which = if from_helpers(member) { "helpers" } else { "sapd" };
                    return Err(format!("the {which} build has no {}", member.path));
                }
                continue;
            }
            io(fs::copy(&source, &target), &target)?;
            set_mode(&target, if member.executable { 0o755 } else { 0o644 })?;
        }
        progress.add(1);
    }
    progress.finish();

    job::step("kit check");
    let names = check_members(&stage)?;
    let lines = check_macho(&stage, &names)?;
    let cdhashes = work.join("cdhashes.txt");
    io(fs::write(&cdhashes, lines.join("\n") + "\n"), &cdhashes)?;
    let members_file = work.join("members");
    io(fs::write(&members_file, names.iter().map(|name| format!("{name}\n")).collect::<String>()), &members_file)?;

    job::step("kit pack");
    let tar = work.join("kit.tar");
    let epoch = git_epoch(root)?;
    oneios_package::pack::archive(&stage, &members_file, &epoch, &tar).map_err(|stop| match stop {
        oneios_package::pack::Stop::Refused(refusal) => format!("package: refused: {refusal}"),
        oneios_package::pack::Stop::Failed(message) => format!("package: {message}"),
    })?;
    let archive = out.join(&asset);
    let mut zstd = Command::new("zstd");
    zstd.args(["-q", "-19", &format!("-T{jobs}"), "-f", "-o"]).arg(&archive).arg(&tar);
    let status = zstd.status().map_err(|error| {
        format!("zstd is missing ({error}): the kit's archive is zstd-compressed (scripts/setup/ios-toolchain.sh)")
    })?;
    if !status.success() {
        return Err(format!("zstd: {status}"));
    }
    let digest = sha256(&archive)?;
    let sum = out.join(format!("{asset}.sha256"));
    io(fs::write(&sum, format!("{digest}  {asset}\n")), &sum)?;
    // The checksum file says what the archive is.
    let recorded = io(fs::read_to_string(&sum), &sum)?;
    let (name, rest) = recorded.split_once("  ").ok_or_else(|| format!("{} is not a checksum line", sum.display()))?;
    if name != digest || rest.trim() != asset || sha256(&archive)? != digest {
        return Err(format!("{} does not hold the archive's SHA-256", sum.display()));
    }

    job::step("kit verify");
    verify_archive(&archive, &stage, &names, &work.join("verify"))?;
    println!("kit: {asset}, {} files, SHA-256 {digest}", names.len());
    Ok(())
}

pub fn run(root: &Path, args: &[String]) -> i32 {
    let options = match Options::try_parse_from(std::iter::once("kit").chain(args.iter().map(String::as_str))) {
        Ok(options) => options,
        Err(error) => {
            let code = error.exit_code();
            let _ = error.print();
            return code;
        }
    };
    match execute(root, options) {
        Ok(()) => 0,
        Err(error) => {
            eprintln!("build kit: {error}");
            1
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn parse(args: &[&str]) -> std::result::Result<Options, clap::Error> {
        Options::try_parse_from(std::iter::once("kit").chain(args.iter().copied()))
    }

    fn scratch(name: &str) -> PathBuf {
        let path = std::env::temp_dir().join(format!("oneios-build-kit-{name}-{}", std::process::id()));
        let _ = fs::remove_dir_all(&path);
        fs::create_dir_all(&path).unwrap();
        path
    }

    /// A stage with every kit member, as plain bytes (no Apple file, no Mach-O: the checks that need one are
    /// not the ones under test here).
    fn stand_in_stage(root: &Path) -> Vec<String> {
        let stage = root.join("stage");
        fs::create_dir_all(stage.join("lib")).unwrap();
        let members = kit::kit_members();
        for member in &members {
            let path = stage.join(member.path);
            if let Some(parent) = path.parent() {
                fs::create_dir_all(parent).unwrap();
            }
            fs::write(&path, format!("stand-in {}", member.path)).unwrap();
            set_mode(&path, if member.executable { 0o755 } else { 0o644 }).unwrap();
        }
        staged_files(&stage).unwrap()
    }

    #[test]
    fn parser_takes_the_version_and_every_option() {
        let options =
            parse(&["0.1.14", "--out", "files", "--work", "kit", "--sapd", "s", "--helpers", "h", "--jobs", "3"])
                .unwrap();
        assert_eq!(options.version, "0.1.14");
        assert_eq!(options.out.as_deref(), Some(Path::new("files")));
        assert_eq!(options.work.as_deref(), Some(Path::new("kit")));
        assert_eq!(options.sapd.as_deref(), Some(Path::new("s")));
        assert_eq!(options.helpers.as_deref(), Some(Path::new("h")));
        assert_eq!(options.jobs, Some(3));
        let options = parse(&["0.1.14"]).unwrap();
        assert!(options.out.is_none() && options.work.is_none());
        assert!(options.sapd.is_none() && options.helpers.is_none() && options.jobs.is_none());
        assert!(parse(&[]).is_err());
        assert!(parse(&["0.1.14", "--unknown"]).is_err());
    }

    #[test]
    fn the_version_is_the_kit_release_it_names() {
        assert_eq!(kit::check_version("0.1.14").unwrap(), "0.1.14");
        assert_eq!(kit::check_version("v0.1.14").unwrap(), "0.1.14");
        assert_eq!(kit::check_version("sapd-kit-0.1.14").unwrap(), "0.1.14");
        assert_eq!(kit::kit_asset("0.1.14"), "sapd-kit-0.1.14.tar.zst");
        assert!(kit::check_version("../0.1.14").is_err());
        assert!(kit::check_version("").is_err());
    }

    #[test]
    fn the_notice_names_the_version_and_no_other_kit() {
        let text = notice("0.1.14");
        assert!(text.starts_with("OneiOS SAPD kit 0.1.14\n"));
        assert!(!text.contains("{version}"));
        assert!(text.contains("oneios-tool sapd kit-fetch"));
        assert!(text.ends_with("docs/references.md.\n"));
    }

    #[test]
    fn a_staged_file_of_apple_or_an_unexpected_one_is_refused() {
        assert!(is_apple_path("sapd-home/Library/Caches/ipatool/sap/apple-assets-v2/CoreFP"));
        assert!(is_apple_path(oneios_sapd::SAPD_ASSETS_DIR));
        for name in oneios_sapd::ASSET_NAMES {
            assert!(is_apple_path(name));
        }
        assert!(!is_apple_path("sapd-ios"));
        assert!(!is_apple_path("lib/libhakios-mescal.dylib"));

        let root = scratch("members");
        let stage = root.join("stage");
        fs::create_dir_all(stage.join("lib")).unwrap();
        fs::write(stage.join("sapd-ios"), b"x").unwrap();
        assert_eq!(check_members(&stage).unwrap(), ["sapd-ios"]);
        fs::write(stage.join("CoreFP"), b"x").unwrap();
        assert_eq!(check_members(&stage).unwrap_err(), "the kit must not carry Apple's file CoreFP");
        fs::remove_file(stage.join("CoreFP")).unwrap();
        fs::write(stage.join("extra"), b"x").unwrap();
        assert_eq!(check_members(&stage).unwrap_err(), "the kit carries an unexpected file extra");
        let _ = fs::remove_dir_all(root);
    }

    #[test]
    fn the_members_are_the_staged_files_in_byte_order() {
        let root = scratch("order");
        let names = stand_in_stage(&root);
        let mut sorted = names.clone();
        sorted.sort();
        assert_eq!(names, sorted);
        let members = kit::kit_members();
        for member in members.iter().filter(|member| member.required) {
            assert!(names.contains(&member.path.to_owned()), "{} is not staged", member.path);
        }
        assert_eq!(names.len(), members.len());
        assert!(names.contains(&kit::KIT_NOTICE.to_owned()));
        let _ = fs::remove_dir_all(root);
    }

    #[test]
    fn an_unsigned_or_non_ios_file_is_refused() {
        let root = scratch("macho");
        let stage = root.join("stage");
        fs::create_dir_all(&stage).unwrap();
        fs::write(stage.join("sapd-ios"), b"not a Mach-O at all").unwrap();
        let error = check_macho(&stage, &["sapd-ios".to_owned()]).unwrap_err();
        assert!(error.starts_with("a kit file is not a signed Mach-O: sapd-ios"), "{error}");
        // The notice is the one member that is not a Mach-O.
        fs::write(stage.join(kit::KIT_NOTICE), b"text").unwrap();
        assert_eq!(check_macho(&stage, &[kit::KIT_NOTICE.to_owned()]).unwrap(), Vec::<String>::new());
        let _ = fs::remove_dir_all(root);
    }

    #[test]
    fn the_archive_holds_exactly_the_stage() {
        if Command::new("zstd").arg("--version").output().is_err() {
            eprintln!("no zstd here: the archive check is not run");
            return;
        }
        let root = scratch("archive");
        let stage = root.join("stage");
        fs::create_dir_all(&stage).unwrap();
        let names = stand_in_stage(&root);
        let members = root.join("members");
        fs::write(&members, names.iter().map(|name| format!("{name}\n")).collect::<String>()).unwrap();
        let tar = root.join("kit.tar");
        oneios_package::pack::archive(&stage, &members, "1700000000", &tar).unwrap();
        let archive = root.join(kit::kit_asset("0.1.14"));
        let status = Command::new("zstd").args(["-q", "-19", "-f", "-o"]).arg(&archive).arg(&tar).status().unwrap();
        assert!(status.success());
        verify_archive(&archive, &stage, &names, &root.join("verify")).unwrap();
        // A stage file that is not in the archive, and an archive member that is not the stage's file.
        let mut fewer = names.clone();
        fewer.pop();
        assert!(verify_archive(&archive, &stage, &fewer, &root.join("verify")).is_err());
        fs::write(stage.join(&names[0]), b"changed after packing").unwrap();
        let error = verify_archive(&archive, &stage, &names, &root.join("verify")).unwrap_err();
        assert!(error.contains("is not the staged file"), "{error}");
        let _ = fs::remove_dir_all(root);
    }
}
