//! Build every host-side artifact of one hosted iOS configuration.
//!
//! The IPSW is fetched at most once. The kernel, guest kit, core helpers, and
//! runtime package are separate invocations of this executable so their existing caches and
//! error handling remain authoritative. Packaging owns its Android runtime
//! build; `--no-package` substitutes one standalone runtime build instead.

use std::fs;
use std::io::{self, BufRead, BufReader, Read, Write};
use std::path::{Path, PathBuf};
use std::process::{Command, ExitStatus, Stdio};
use std::thread;

use clap::{Parser, ValueEnum};
use oneios_common::job;
use serde_json::Value;
use sha2::{Digest, Sha256};

use crate::build_progress::{self, Mode, PREFIX as PROGRESS};

const DEFAULT_VERSION: &str = "0.0.0-dev";

#[derive(Clone, Copy, Debug, Eq, PartialEq, ValueEnum)]
enum Profile {
    #[value(name = "24B156")]
    B156,
    #[value(name = "24A446")]
    A446,
}

impl Profile {
    fn build(self) -> &'static str {
        match self {
            Self::B156 => "24B156",
            Self::A446 => "24A446",
        }
    }

    fn file(self) -> &'static str {
        match self {
            Self::B156 => "ios-27.2.1-iPhone18,2.toml",
            Self::A446 => "ios-27.0.1-iPhone18,2.toml",
        }
    }
}

fn positive_jobs(value: &str) -> Result<usize, String> {
    value.parse::<usize>().ok().filter(|jobs| *jobs > 0).ok_or_else(|| "jobs must be a positive integer".to_owned())
}

#[derive(Debug, Parser)]
#[command(
    name = "oneios-tool build all",
    about = "Build the hosted kernel, guest kit, Android runtime, and iOS image",
    args_override_self = true
)]
struct Options {
    /// iOS build to target.
    #[arg(long, value_enum, default_value = "24B156")]
    profile: Profile,
    /// Hosted kernel work-tree name (the collection uses <build>-<name>).
    #[arg(long, default_value = "cli")]
    kernel_out: String,
    /// Local runtime package version.
    #[arg(long, alias = "version", default_value = DEFAULT_VERSION)]
    package_version: String,
    /// Image set destination (default: out/image/<build>).
    #[arg(long, alias = "out")]
    image_out: Option<PathBuf>,
    /// Total jobs made available to each independent build lane.
    #[arg(long, value_parser = positive_jobs)]
    jobs: Option<usize>,
    /// Do not fetch the IPSW members first.
    #[arg(long)]
    no_fetch: bool,
    /// Build the Android runtime once without assembling a runtime package.
    #[arg(long)]
    no_package: bool,
    /// Do not assemble or pack the iOS image.
    #[arg(long)]
    no_image: bool,
    /// Do not pack the image archive.
    #[arg(long)]
    no_pack: bool,
    /// Build the experimental iOS 16.5 Radeon kit as an additional guest lane.
    #[arg(long)]
    with_radeon: bool,
    /// Omit the camera plugin from the guest kit and image.
    #[arg(long)]
    no_camera: bool,
    /// Omit the sapd kit and image service.
    #[arg(long)]
    no_sapd: bool,
    /// Do not assemble the SAPD kit release archive (sapd-kit-<version>.tar.zst).
    #[arg(long)]
    no_kit: bool,
    /// Omit the local FairPlay/CoreFP kit and image patch.
    #[arg(long)]
    no_fairplay: bool,
    /// Explicitly use the legacy 624bab3 Metal bridge instead of metal2vulkan-rt.
    #[arg(long)]
    no_metal_rt: bool,
}

struct Plan {
    options: Options,
    profile: PathBuf,
    inputs: PathBuf,
    hosted_kernel: PathBuf,
    kernel_kc: PathBuf,
    guest: PathBuf,
    helpers: PathBuf,
    sapd: PathBuf,
    kit: PathBuf,
    radeon: PathBuf,
    image_out: PathBuf,
    runtime_stage: PathBuf,
}

impl Plan {
    fn new(root: &Path, options: Options) -> Self {
        let build = options.profile.build();
        let suffix = if options.no_metal_rt { "-legacy" } else { "" };
        let image_out = options.image_out.clone().unwrap_or_else(|| root.join("out/image").join(build));
        let runtime_stage = root.join("out/runtime").join(&options.package_version);
        Self {
            profile: root.join("profiles").join(options.profile.file()),
            inputs: root.join("inputs").join(build),
            hosted_kernel: root.join("out/kernel").join(format!("current-hosted-{}-{build}", options.kernel_out)),
            kernel_kc: root.join("out/kernel").join(format!("{build}-{}", options.kernel_out)).join("kernel.kc"),
            guest: root.join("out").join(format!("guest-{build}{suffix}")),
            helpers: root.join("out/userland/helpers"),
            // `build guest all` builds the sapd kit here (its default, no --sapd-out is passed).
            sapd: root.join("out/sapd"),
            kit: root.join("out/kit").join(&options.package_version),
            radeon: root.join("out/metal-amd"),
            image_out,
            runtime_stage,
            options,
        }
    }

    fn image_args(&self, root: &Path) -> Vec<String> {
        let text = |path: &Path| path.to_string_lossy().into_owned();
        let mut args = vec![
            text(&self.profile),
            "--repo".into(),
            text(root),
            "--indir".into(),
            text(&self.inputs),
            "--out".into(),
            text(&self.image_out),
            // The one fetch above is the only IPSW fetch in this workflow.
            "--no-fetch".into(),
            "--kernel-kc".into(),
            text(&self.kernel_kc),
            "--metal-plugin".into(),
            text(&self.guest.join("NativeAdrenoMetal.bundle")),
            "--helpers".into(),
            text(&self.helpers),
        ];
        if self.options.no_camera {
            args.push("--no-camera".into());
        } else {
            args.extend(["--camera-plugin".into(), text(&self.guest.join("camera"))]);
        }
        args.push(if self.options.no_sapd { "--no-sapd" } else { "--patch-sapd" }.into());
        args.push(if self.options.no_fairplay { "--no-fairplay" } else { "--patch-fairplay" }.into());
        args.push(if self.options.no_pack { "--no-pack" } else { "--pack" }.into());
        args
    }
}

#[derive(Debug)]
struct Lane {
    name: &'static str,
    jobs: usize,
    args: Vec<String>,
    env: Vec<(&'static str, String)>,
    remove_env: Vec<&'static str>,
}

impl Lane {
    fn new(name: &'static str, jobs: usize, args: Vec<String>) -> Self {
        Self { name, jobs, args, env: Vec::new(), remove_env: Vec::new() }
    }

    fn env(mut self, name: &'static str, value: impl Into<String>) -> Self {
        self.env.push((name, value.into()));
        self
    }
}

fn text(path: &Path) -> String {
    path.to_string_lossy().into_owned()
}

fn fetch_lane(plan: &Plan, jobs: usize) -> Lane {
    Lane::new("fetch", jobs, vec!["fetch".into(), text(&plan.profile), "--indir".into(), text(&plan.inputs)])
}

fn build_lanes(plan: &Plan, jobs: usize) -> Vec<Lane> {
    let build = plan.options.profile.build();
    let kernel = Lane::new(
        "kernel",
        jobs,
        vec!["kernel".into(), "--profile".into(), build.into(), "--out".into(), plan.options.kernel_out.clone()],
    );

    let mut guest_args =
        vec!["guest".into(), "all".into(), "--build".into(), build.into(), "--out".into(), text(&plan.guest)];
    if plan.options.no_camera {
        guest_args.push("--no-camera".into());
    }
    if plan.options.no_sapd {
        guest_args.push("--no-sapd".into());
    }
    if plan.options.no_fairplay {
        guest_args.push("--no-fairplay".into());
    }
    if plan.options.no_metal_rt {
        guest_args.push("--no-metal-rt".into());
    }
    let guest = Lane::new("guest", jobs, guest_args);
    let helpers = Lane::new("helpers", jobs, vec!["helpers".into(), "core".into(), text(&plan.helpers)]);

    let runtime_or_package = if plan.options.no_package {
        Lane::new("runtime", jobs, vec!["runtime".into(), text(&plan.runtime_stage)])
    } else {
        let mut package =
            Lane::new("package", jobs, vec!["package".into(), "all".into(), plan.options.package_version.clone()])
                .env("KERNEL_DIR", text(&plan.hosted_kernel))
                .env("METAL_DIR", text(&plan.guest))
                .env("ONEIOS_GPUADDON", text(&plan.guest.join("kernel.kc.gpuaddon")))
                .env("REQUIRE_KERNEL", "1")
                .env("REQUIRE_METAL", "1");
        if plan.options.no_camera {
            // An inherited CAMERA_DIR must not undo an explicit opt-out.
            package.remove_env.push("CAMERA_DIR");
        } else {
            package = package.env("CAMERA_DIR", text(&plan.guest.join("camera")));
        }
        if plan.options.with_radeon {
            package = package.env("METAL_AMD_DIR", text(&plan.radeon)).env("REQUIRE_METAL_AMD", "1");
        }
        package
    };
    let mut lanes = vec![kernel, guest, helpers];
    if plan.options.with_radeon {
        lanes.push(Lane::new(
            "radeon",
            jobs,
            vec!["guest".into(), "radeon".into(), "--out".into(), text(&plan.radeon)],
        ));
    }
    lanes.push(runtime_or_package);
    if !plan.options.no_kit && !plan.options.no_sapd {
        // The SAPD kit release archive (docs/releases.md, "The SAPD kit"): the guest lane already built the sapd
        // kit into out/sapd and the helpers lane the service manager, so this lane packs what they made and
        // builds nothing again. --no-sapd leaves out the kit too: there is nothing to pack.
        lanes.push(Lane::new(
            "kit",
            jobs,
            vec![
                "kit".into(),
                plan.options.package_version.clone(),
                "--out".into(),
                text(&plan.kit),
                "--sapd".into(),
                text(&plan.sapd),
                "--helpers".into(),
                text(&plan.helpers),
            ],
        ));
    }
    lanes
}

/// Resolve the command's job allowance. The top-level `--jobs` has already
/// called `job::set_jobs`; the local option is useful to direct module callers.
fn resolve_jobs(
    local: Option<usize>,
    top_level: Option<usize>,
    environment: Option<&str>,
    available: usize,
) -> Result<usize, String> {
    if let Some(jobs) = local.or(top_level) {
        return (jobs > 0).then_some(jobs).ok_or_else(|| "--jobs must be a positive integer".to_owned());
    }
    if let Some(value) = environment {
        return value
            .parse::<usize>()
            .ok()
            .filter(|jobs| *jobs > 0)
            .ok_or_else(|| "JOBS must be a positive integer".to_owned());
    }
    Ok(available.max(1))
}

fn status_text(status: ExitStatus) -> String {
    status.code().map_or_else(|| "terminated by signal".to_owned(), |code| format!("exit status {code}"))
}

/// The progress mode a child lane is given: the parent renders the bars, so a child of a `bars` parent emits
/// the records and a child of a `text` parent keeps its own lines.
pub(crate) fn child_progress(mode: Mode) -> &'static str {
    match mode {
        Mode::Text => "text",
        Mode::Json | Mode::Bars => "json",
        Mode::Off => "off",
    }
}

fn command(tool: &Path, root: &Path, inputs: &Path, lane: &Lane, mode: Mode) -> Command {
    let mut command = Command::new(tool);
    command
        .current_dir(root)
        .env("ONEIOS_ROOT", root)
        .env("INPUTS", inputs)
        .env("JOBS", lane.jobs.to_string())
        .env("CARGO_BUILD_JOBS", lane.jobs.to_string())
        .env("RAYON_NUM_THREADS", lane.jobs.to_string())
        .stdin(Stdio::null())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped());
    // main's historical top-level range is 1..=JOBS_MAX. Above it, JOBS still
    // reaches builders that support a larger allowance; their own caps apply.
    if lane.jobs <= job::JOBS_MAX {
        command.arg("--jobs").arg(lane.jobs.to_string());
    }
    command.arg("build").arg("--progress").arg(child_progress(mode)).args(&lane.args);
    for name in &lane.remove_env {
        command.env_remove(name);
    }
    for (name, value) in &lane.env {
        command.env(name, value);
    }
    command
}

/// Add the lane to a child's JSON phase without changing any other field.
fn transformed_progress(lane: &str, line: &str) -> Option<Value> {
    let mut value: Value = serde_json::from_str(line.strip_prefix(PROGRESS)?).ok()?;
    let object = value.as_object_mut()?;
    let phase = object.get("phase").and_then(Value::as_str).filter(|phase| !phase.is_empty()).unwrap_or("working");
    object.insert("phase".into(), Value::String(format!("{lane}: {phase}")));
    Some(value)
}

fn text_progress(value: &Value) -> String {
    let rec = build_progress::Record::parse("", value);
    let mut line = rec.phase;
    if let Some(done) = rec.done {
        line.push_str(&format!("  {done}"));
        if let Some(total) = rec.total {
            line.push_str(&format!(" / {total}"));
        }
        if let Some(unit) = rec.unit.as_deref() {
            line.push(' ');
            line.push_str(unit);
        }
    }
    if let Some(eta) = rec.eta_secs {
        line.push_str(&format!("  ETA {}", build_progress::format_duration(eta)));
    }
    line
}

fn emit_line(lane: &str, mode: Mode, stderr: bool, line: &str) {
    if let Some(value) = transformed_progress(lane, line) {
        match mode {
            Mode::Json => {
                let _ = writeln!(io::stderr().lock(), "{PROGRESS}{value}");
            }
            Mode::Text => {
                let _ = writeln!(io::stderr().lock(), "[{lane}] {}", text_progress(&value));
            }
            Mode::Bars => crate::build_bars::shared().progress(lane, &value),
            Mode::Off => {}
        }
        return;
    }
    if matches!(mode, Mode::Bars) {
        crate::build_bars::shared().line(lane, stderr, line);
        return;
    }
    if stderr {
        let _ = writeln!(io::stderr().lock(), "[{lane}] {line}");
    } else {
        let _ = writeln!(io::stdout().lock(), "[{lane}] {line}");
    }
    let _ = if stderr { io::stderr().lock().flush() } else { io::stdout().lock().flush() };
}

fn stream_output<R: Read>(reader: R, lane: &'static str, mode: Mode, stderr: bool) {
    let mut reader = BufReader::new(reader);
    let mut bytes = Vec::new();
    loop {
        bytes.clear();
        match reader.read_until(b'\n', &mut bytes) {
            Ok(0) => break,
            Ok(_) => {
                while matches!(bytes.last(), Some(b'\n' | b'\r')) {
                    bytes.pop();
                }
                emit_line(lane, mode, stderr, &String::from_utf8_lossy(&bytes));
            }
            Err(error) => {
                let _ = writeln!(io::stderr().lock(), "[{lane}] could not read child output: {error}");
                break;
            }
        }
    }
}

fn run_lane(tool: &Path, root: &Path, inputs: &Path, lane: Lane, mode: Mode) -> Result<(), String> {
    println!("build all: starting {} ({} jobs)", lane.name, lane.jobs);
    let mut child =
        command(tool, root, inputs, &lane, mode).spawn().map_err(|error| format!("could not start: {error}"))?;
    let stdout = child.stdout.take().expect("piped child stdout");
    let stderr = child.stderr.take().expect("piped child stderr");
    let name = lane.name;
    let out = thread::spawn(move || stream_output(stdout, name, mode, false));
    let err = thread::spawn(move || stream_output(stderr, name, mode, true));
    let status = child.wait().map_err(|error| format!("wait: {error}"))?;
    if out.join().is_err() || err.join().is_err() {
        return Err("an output reader panicked".into());
    }
    if matches!(mode, Mode::Bars) {
        crate::build_bars::shared().finish(name);
    }
    if status.success() {
        Ok(())
    } else {
        Err(status_text(status))
    }
}

fn report_failures(failures: &[(&'static str, String)]) {
    for (lane, error) in failures {
        eprintln!("build all: {lane} failed: {error}");
    }
    eprintln!(
        "build all: {} failed; the image was not built",
        if failures.len() == 1 { "one lane".to_owned() } else { format!("{} lanes", failures.len()) }
    );
}

fn wait_for_lanes(
    tool: &Path,
    root: &Path,
    inputs: &Path,
    lanes: Vec<Lane>,
    mode: Mode,
) -> Vec<(&'static str, String)> {
    thread::scope(|scope| {
        let mut tasks = Vec::new();
        for lane in lanes {
            let name = lane.name;
            tasks.push((name, scope.spawn(move || run_lane(tool, root, inputs, lane, mode))));
        }
        let mut failures = Vec::new();
        for (name, task) in tasks {
            match task.join() {
                Ok(Ok(())) => {}
                Ok(Err(error)) => failures.push((name, error)),
                Err(_) => failures.push((name, "worker panicked".to_owned())),
            }
        }
        failures
    })
}

fn run_build_lanes(tool: &Path, root: &Path, inputs: &Path, lanes: Vec<Lane>, mode: Mode) -> i32 {
    // Package and the SAPD kit read the kernel, guest and helper outputs. They start once the input lanes are
    // done, and run beside each other.
    let mut input_lanes = lanes;
    let mut dependents = Vec::new();
    while input_lanes.last().is_some_and(|lane| matches!(lane.name, "package" | "kit")) {
        dependents.insert(0, input_lanes.pop().expect("the last lane was just there"));
    }
    let mut failures = wait_for_lanes(tool, root, inputs, input_lanes, mode);
    if !failures.is_empty() {
        if !dependents.is_empty() {
            let names = dependents.iter().map(|lane| lane.name).collect::<Vec<_>>().join(", ");
            eprintln!("build all: {names} not started because an input lane failed");
        }
        report_failures(&failures);
        return 1;
    }
    if !dependents.is_empty() {
        failures = wait_for_lanes(tool, root, inputs, dependents, mode);
    }
    if failures.is_empty() {
        0
    } else {
        report_failures(&failures);
        1
    }
}

fn archive_filename(profile: &Path) -> Result<String, String> {
    let shell = oneios_image::profile_text(&text(profile), "shell").map_err(|e| e.to_string())?;
    shell
        .lines()
        .find_map(|line| line.strip_prefix("P_ARCHIVE="))
        .filter(|name| !name.is_empty() && Path::new(name).file_name().and_then(|n| n.to_str()) == Some(name))
        .map(str::to_owned)
        .ok_or_else(|| format!("{} has no valid image archive name", profile.display()))
}

fn input_stamp(plan: &Plan) -> PathBuf {
    let parent = plan.image_out.parent().unwrap_or_else(|| Path::new("."));
    let name = plan.image_out.file_name().and_then(|name| name.to_str()).unwrap_or("image");
    parent.join(format!(".{name}.oneios-inputs"))
}

fn input_fingerprint(plan: &Plan, root: &Path) -> Result<String, String> {
    let files = [
        plan.kernel_kc.clone(),
        plan.guest.join("NativeAdrenoMetal.build.json"),
        plan.guest.join("camera/H9ISP.mediacapture"),
        plan.guest.join("fairplay-kit.json"),
        plan.helpers.join("oneios-init"),
        Path::new("out/sapd/sapd-ios").to_path_buf(),
        Path::new("out/sapd/lib/libhakios-mescal.dylib").to_path_buf(),
        Path::new("out/sapd/lib/libhakios-store.dylib").to_path_buf(),
        Path::new("out/sapd/lib/liboneios-fairplay.dylib").to_path_buf(),
        plan.profile.clone(),
    ];
    let mut hash = Sha256::new();
    let mut buf = vec![0u8; 256 * 1024];
    for path in files {
        let path = if path.is_absolute() { path } else { root.join(path) };
        hash.update(path.to_string_lossy().as_bytes());
        let mut file =
            fs::File::open(&path).map_err(|error| format!("fingerprint input {}: {error}", path.display()))?;
        loop {
            let n = file.read(&mut buf).map_err(|error| format!("fingerprint input {}: {error}", path.display()))?;
            if n == 0 {
                break;
            }
            hash.update(&buf[..n]);
        }
    }
    Ok(oneios_common::hex(&hash.finalize()))
}

fn pack_existing(plan: &Plan) -> Result<(), String> {
    let archive = plan.image_out.parent().unwrap_or_else(|| Path::new(".")).join(archive_filename(&plan.profile)?);
    let archive_text = text(&archive);
    if archive.is_file() {
        match oneios_image::check_archive(&archive_text) {
            Ok(()) => {
                println!("build all: using verified archive {}", archive.display());
                return Ok(());
            }
            Err(error) => {
                eprintln!("build all: refreshing archive {} after verification failed: {error}", archive.display())
            }
        }
    }
    job::step("pack");
    oneios_image::pack_archive(&text(&plan.image_out), &archive_text).map_err(|error| error.to_string())?;
    job::step("verify-archive");
    oneios_image::check_archive(&archive_text).map_err(|error| error.to_string())?;
    println!("archive: {archive_text} (+ .sha256)");
    Ok(())
}

/// Reuse only a complete set for the selected build and the exact component inputs.
/// Never clear an existing output to make imagebuild's empty-directory precondition true.
fn reuse_image(plan: &Plan, root: &Path) -> Result<bool, String> {
    let stamp = input_stamp(plan);
    if fs::read_to_string(&stamp).ok().as_deref() != Some(input_fingerprint(plan, root)?.as_str()) {
        return Ok(false);
    }
    let manifest = plan.image_out.join("manifest.json");
    if !manifest.is_file() {
        return Ok(false);
    }
    let recorded: Value =
        serde_json::from_slice(&fs::read(&manifest).map_err(|error| format!("{}: {error}", manifest.display()))?)
            .map_err(|error| format!("{}: {error}", manifest.display()))?;
    let expected = plan.options.profile.build();
    if recorded.get("build").and_then(Value::as_str) != Some(expected) {
        return Err(format!("{} is not an image of {expected}; choose another --image-out", plan.image_out.display()));
    }
    let verified = oneios_image::verify_set(&text(&plan.image_out), false)
        .map_err(|error| format!("existing image is not reusable: {error}"))?;
    println!("build all: using verified image {}: {verified}", plan.image_out.display());
    if !plan.options.no_pack {
        pack_existing(plan)?;
    }
    Ok(true)
}

fn image(plan: &Plan, root: &Path, tool: &Path) -> i32 {
    let result = (|| -> Result<i32, String> {
        if reuse_image(plan, root)? {
            return Ok(0);
        }
        let parent = plan.image_out.parent().unwrap_or_else(|| Path::new("."));
        let name =
            plan.image_out.file_name().and_then(|name| name.to_str()).ok_or("image output needs a named folder")?;
        let candidate = parent.join(format!(".{name}.candidate"));
        let target = if plan.image_out.exists() { candidate } else { plan.image_out.clone() };
        if target.exists() {
            fs::remove_dir_all(&target).map_err(|error| format!("{}: {error}", target.display()))?;
        }
        let mut args = plan.image_args(root);
        let out_index =
            args.iter().position(|arg| arg == "--out").ok_or("internal image output argument is missing")? + 1;
        args[out_index] = text(&target);
        let mode = crate::build_progress::mode();
        let lane_args = std::iter::once("image".to_owned()).chain(args).collect();
        let lane = Lane::new("image", thread::available_parallelism().map_or(1, usize::from), lane_args);
        run_lane(tool, root, &plan.inputs, lane, mode)?;
        if target != plan.image_out {
            let previous = parent.join(format!(".{name}.previous-{}", std::process::id()));
            fs::rename(&plan.image_out, &previous)
                .map_err(|error| format!("preserve previous image {}: {error}", previous.display()))?;
            fs::rename(&target, &plan.image_out)
                .map_err(|error| format!("publish image {}: {error}", plan.image_out.display()))?;
            println!("build all: previous image retained at {}", previous.display());
        }
        oneios_common::atomic_write(input_stamp(plan), input_fingerprint(plan, root)?.as_bytes())
            .map_err(|error| format!("record image inputs: {error}"))?;
        Ok(0)
    })();
    match result {
        Ok(code) => code,
        Err(error) => {
            eprintln!("build all: image: {error}");
            1
        }
    }
}

pub struct StableTool(PathBuf);

impl Drop for StableTool {
    fn drop(&mut self) {
        let _ = fs::remove_file(&self.0);
    }
}

fn stable_tool(root: &Path) -> Result<StableTool, String> {
    let current = std::env::current_exe().map_err(|error| format!("current oneios-tool executable: {error}"))?;
    let dir = root.join("out/.oneios-build-all");
    fs::create_dir_all(&dir).map_err(|error| format!("{}: {error}", dir.display()))?;
    let path = dir.join(format!("oneios-tool-{}", std::process::id()));
    if fs::hard_link(&current, &path).is_err() {
        fs::copy(&current, &path).map_err(|error| format!("{}: {error}", path.display()))?;
    }
    Ok(StableTool(path))
}

pub fn run(root: &Path, args: &[String]) -> i32 {
    let options = match Options::try_parse_from(std::iter::once("all").chain(args.iter().map(String::as_str))) {
        Ok(options) => options,
        Err(error) => {
            let code = error.exit_code();
            let _ = error.print();
            return code;
        }
    };
    if options.kernel_out.is_empty()
        || !options.kernel_out.bytes().all(|c| c.is_ascii_alphanumeric() || b"-_".contains(&c))
    {
        eprintln!("build all: --kernel-out must contain only ASCII letters, digits, hyphens, or underscores");
        return 2;
    }
    if options.package_version.is_empty() {
        eprintln!("build all: --package-version must not be empty");
        return 2;
    }
    let top_level = job::jobs_given().then(job::jobs);
    let jobs = match resolve_jobs(
        options.jobs,
        top_level,
        std::env::var("JOBS").ok().as_deref(),
        thread::available_parallelism().map_or(1, usize::from),
    ) {
        Ok(jobs) => jobs,
        Err(error) => {
            eprintln!("build all: {error}");
            return 2;
        }
    };
    let root = match root.canonicalize() {
        Ok(root) => root,
        Err(error) => {
            eprintln!("build all: {}: {error}", root.display());
            return 1;
        }
    };
    let plan = Plan::new(&root, options);
    let tool = match stable_tool(&root) {
        Ok(tool) => tool,
        Err(error) => {
            eprintln!("build all: {error}");
            return 1;
        }
    };
    let tool = tool.0.clone();
    let mode = crate::build_progress::mode();

    if !plan.options.no_fetch {
        let lane = fetch_lane(&plan, jobs);
        if let Err(error) = run_lane(&tool, &root, &plan.inputs, lane, mode) {
            report_failures(&[("fetch", error)]);
            return 1;
        }
    }
    let code = run_build_lanes(&tool, &root, &plan.inputs, build_lanes(&plan, jobs), mode);
    if code != 0 {
        return code;
    }
    if plan.options.no_image {
        println!("build all: components finished (image disabled)");
        0
    } else {
        image(&plan, &root, &tool)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn parse(args: &[&str]) -> Result<Options, clap::Error> {
        Options::try_parse_from(std::iter::once("all").chain(args.iter().copied()))
    }

    #[test]
    fn parser_defaults_to_the_complete_local_workflow() {
        let options = parse(&[]).unwrap();
        assert_eq!(options.profile, Profile::B156);
        assert_eq!(options.kernel_out, "cli");
        assert_eq!(options.package_version, DEFAULT_VERSION);
        assert!(options.image_out.is_none());
        assert!(options.jobs.is_none());
        assert!(!options.no_fetch);
        assert!(!options.no_package);
        assert!(!options.no_image);
        assert!(!options.no_pack);
        assert!(!options.no_camera);
        assert!(!options.no_sapd);
        assert!(!options.no_kit);
        assert!(!options.no_fairplay);
        assert!(!options.no_metal_rt);
    }

    #[test]
    fn parser_accepts_both_profiles_and_every_opt_out() {
        for (word, profile) in [("24B156", Profile::B156), ("24A446", Profile::A446)] {
            let options = parse(&[
                "--profile",
                word,
                "--kernel-out",
                "test_1",
                "--package-version",
                "1.2.3-local",
                "--image-out",
                "set",
                "--jobs",
                "3",
                "--no-fetch",
                "--no-package",
                "--no-image",
                "--no-pack",
                "--no-camera",
                "--no-sapd",
                "--no-kit",
                "--no-fairplay",
                "--no-metal-rt",
            ])
            .unwrap();
            assert_eq!(options.profile, profile);
            assert_eq!(options.kernel_out, "test_1");
            assert_eq!(options.package_version, "1.2.3-local");
            assert_eq!(options.image_out.as_deref(), Some(Path::new("set")));
            assert_eq!(options.jobs, Some(3));
            assert!(options.no_fetch && options.no_package && options.no_image);
            assert!(options.no_pack && options.no_camera && options.no_sapd);
            assert!(options.no_kit && options.no_fairplay && options.no_metal_rt);
        }
        assert!(parse(&["--profile", "24C999"]).is_err());
        assert!(parse(&["--jobs", "0"]).is_err());
        assert!(parse(&["--unknown"]).is_err());
    }

    #[test]
    fn jobs_come_from_cli_top_level_environment_then_nproc() {
        assert_eq!(resolve_jobs(Some(7), Some(3), Some("5"), 20).unwrap(), 7);
        assert_eq!(resolve_jobs(None, Some(3), Some("5"), 20).unwrap(), 3);
        assert_eq!(resolve_jobs(None, None, Some("5"), 20).unwrap(), 5);
        assert_eq!(resolve_jobs(None, None, None, 20).unwrap(), 20);
        assert_eq!(resolve_jobs(None, None, None, 0).unwrap(), 1);
        assert!(resolve_jobs(None, None, Some("0"), 20).is_err());
        assert!(resolve_jobs(None, None, Some("many"), 20).is_err());
    }

    #[test]
    fn every_independent_lane_receives_the_full_job_allowance() {
        for jobs in [1, 2, 3, 8, 20, 64] {
            let options = parse(&[]).unwrap();
            let plan = Plan::new(Path::new("/repo"), options);
            let lanes = build_lanes(&plan, jobs);
            assert_eq!(lanes.len(), 5);
            assert!(lanes.iter().all(|lane| lane.jobs == jobs));
            assert_eq!(lanes[2].name, "helpers");
            assert_eq!(lanes[2].args, ["helpers", "core", "/repo/out/userland/helpers"]);
            assert_eq!(lanes[3].name, "package");
            assert_eq!(lanes[4].name, "kit");
            assert!(!lanes.iter().any(|lane| lane.name == "runtime"));
            assert_eq!(fetch_lane(&plan, jobs).jobs, jobs);
        }
    }

    #[test]
    fn the_kit_lane_packs_the_guest_and_helpers_builds_without_building_them_again() {
        let plan = Plan::new(Path::new("/repo"), parse(&["--package-version", "1.2.3"]).unwrap());
        let lanes = build_lanes(&plan, 4);
        let kit = lanes.last().unwrap();
        assert_eq!(kit.name, "kit");
        assert_eq!(
            kit.args,
            [
                "kit",
                "1.2.3",
                "--out",
                "/repo/out/kit/1.2.3",
                "--sapd",
                "/repo/out/sapd",
                "--helpers",
                "/repo/out/userland/helpers"
            ]
        );
        assert_eq!(plan.sapd, Path::new("/repo/out/sapd"));
        assert_eq!(plan.kit, Path::new("/repo/out/kit/1.2.3"));
    }

    #[test]
    fn no_kit_and_no_sapd_leave_the_kit_lane_out() {
        for args in [vec!["--no-kit"], vec!["--no-sapd"], vec!["--no-kit", "--no-sapd"]] {
            let plan = Plan::new(Path::new("/repo"), parse(&args).unwrap());
            let lanes = build_lanes(&plan, 4);
            assert!(!lanes.iter().any(|lane| lane.name == "kit"), "{args:?} still has a kit lane");
            assert_eq!(lanes.len(), 4);
        }
        // The other lanes are untouched by the opt-out.
        let plan = Plan::new(Path::new("/repo"), parse(&["--no-kit"]).unwrap());
        let lanes = build_lanes(&plan, 4);
        assert!(lanes[1].args.contains(&"all".to_owned()));
        assert_eq!(lanes[3].name, "package");
    }

    #[test]
    fn child_commands_carry_the_full_allowance_and_progress_mode() {
        for jobs in [1, 8, 20] {
            let lane = Lane::new("kernel", jobs, vec!["kernel".into()]);
            let command =
                command(Path::new("/tool"), Path::new("/repo"), Path::new("/repo/inputs/24B156"), &lane, Mode::Json);
            let args = command.get_args().collect::<Vec<_>>();
            if jobs <= job::JOBS_MAX {
                assert_eq!(args[0], "--jobs");
                assert_eq!(args[1], jobs.to_string().as_str());
            } else {
                assert!(!args.iter().any(|arg| *arg == "--jobs"));
            }
            assert!(args.windows(3).any(|args| args == ["build", "--progress", "json"]));
            assert!(command
                .get_envs()
                .any(|(name, value)| name == "JOBS" && value.unwrap() == jobs.to_string().as_str()));
            assert!(command
                .get_envs()
                .any(|(name, value)| name == "CARGO_BUILD_JOBS" && value.unwrap() == jobs.to_string().as_str()));
        }
    }

    #[test]
    fn no_package_substitutes_exactly_one_runtime_lane() {
        let options = parse(&["--no-package"]).unwrap();
        let plan = Plan::new(Path::new("/repo"), options);
        let lanes = build_lanes(&plan, 12);
        assert_eq!(
            lanes.iter().map(|lane| lane.name).collect::<Vec<_>>(),
            ["kernel", "guest", "helpers", "runtime", "kit"]
        );
        assert_eq!(lanes.iter().filter(|lane| lane.name == "runtime").count(), 1);
        assert!(!lanes.iter().any(|lane| lane.name == "package"));
        assert_eq!(lanes[3].args, ["runtime", "/repo/out/runtime/0.0.0-dev"]);
    }

    #[test]
    fn package_and_image_use_the_kernel_and_guest_outputs() {
        let options = parse(&["--profile", "24A446"]).unwrap();
        let plan = Plan::new(Path::new("/repo"), options);
        assert_eq!(plan.hosted_kernel, Path::new("/repo/out/kernel/current-hosted-cli-24A446"));
        assert_eq!(plan.kernel_kc, Path::new("/repo/out/kernel/24A446-cli/kernel.kc"));
        let lanes = build_lanes(&plan, 4);
        let package = &lanes[3];
        assert!(package.env.contains(&("KERNEL_DIR", "/repo/out/kernel/current-hosted-cli-24A446".into())));
        assert!(package.env.contains(&("METAL_DIR", "/repo/out/guest-24A446".into())));
        assert!(package.env.contains(&("CAMERA_DIR", "/repo/out/guest-24A446/camera".into())));
        let image = plan.image_args(Path::new("/repo"));
        assert!(image.windows(2).any(|args| args == ["--kernel-kc", "/repo/out/kernel/24A446-cli/kernel.kc"]));
        assert!(image
            .windows(2)
            .any(|args| args == ["--metal-plugin", "/repo/out/guest-24A446/NativeAdrenoMetal.bundle"]));
        assert!(image.windows(2).any(|args| args == ["--camera-plugin", "/repo/out/guest-24A446/camera"]));
        assert!(image.windows(2).any(|args| args == ["--helpers", "/repo/out/userland/helpers"]));
        assert!(image.contains(&"--patch-sapd".into()));
        assert!(image.contains(&"--patch-fairplay".into()));
        assert!(image.contains(&"--pack".into()));
        assert_eq!(image.iter().filter(|arg| *arg == "--no-fetch").count(), 1);
    }

    #[test]
    fn component_opt_outs_reach_guest_package_and_image() {
        let options = parse(&["--no-camera", "--no-sapd", "--no-fairplay", "--no-metal-rt", "--no-pack"]).unwrap();
        let plan = Plan::new(Path::new("/repo"), options);
        assert_eq!(plan.guest, Path::new("/repo/out/guest-24B156-legacy"));
        let lanes = build_lanes(&plan, 4);
        for flag in ["--no-camera", "--no-sapd", "--no-fairplay", "--no-metal-rt"] {
            assert!(lanes[1].args.contains(&flag.into()));
        }
        assert!(lanes[3].remove_env.contains(&"CAMERA_DIR"));
        // --no-sapd leaves out the kit as well: there is nothing to pack.
        assert!(!lanes.iter().any(|lane| lane.name == "kit"));
        let image = plan.image_args(Path::new("/repo"));
        for flag in ["--no-camera", "--no-sapd", "--no-fairplay", "--no-pack"] {
            assert!(image.contains(&flag.into()));
        }
        assert!(image
            .windows(2)
            .any(|args| args == ["--metal-plugin", "/repo/out/guest-24B156-legacy/NativeAdrenoMetal.bundle"]));
        assert!(!image.iter().any(|arg| arg == "--camera-plugin"));
    }

    #[test]
    fn image_input_fingerprint_tracks_every_component() {
        let root = std::env::temp_dir().join(format!("oneios-build-all-fingerprint-{}", std::process::id()));
        let _ = fs::remove_dir_all(&root);
        let plan = Plan::new(&root, parse(&[]).unwrap());
        let files = [
            plan.kernel_kc.clone(),
            plan.guest.join("NativeAdrenoMetal.build.json"),
            plan.guest.join("camera/H9ISP.mediacapture"),
            plan.guest.join("fairplay-kit.json"),
            plan.helpers.join("oneios-init"),
            root.join("out/sapd/sapd-ios"),
            root.join("out/sapd/lib/libhakios-mescal.dylib"),
            root.join("out/sapd/lib/libhakios-store.dylib"),
            root.join("out/sapd/lib/liboneios-fairplay.dylib"),
            plan.profile.clone(),
        ];
        for path in &files {
            fs::create_dir_all(path.parent().unwrap()).unwrap();
            fs::write(path, b"same".to_vec()).unwrap();
        }
        let first = input_fingerprint(&plan, &root).unwrap();
        assert_eq!(input_fingerprint(&plan, &root).unwrap(), first);
        assert_eq!(input_stamp(&plan), root.join("out/image/.24B156.oneios-inputs"));
        fs::write(&plan.kernel_kc, b"changed".to_vec()).unwrap();
        assert_ne!(input_fingerprint(&plan, &root).unwrap(), first);
        fs::write(&plan.kernel_kc, b"same".to_vec()).unwrap();
        assert_eq!(input_fingerprint(&plan, &root).unwrap(), first);
        let _ = fs::remove_dir_all(root);
    }

    fn fake_lanes(root: &Path, log: &Path, fail_inputs: bool) -> (PathBuf, Vec<Lane>) {
        use std::os::unix::fs::PermissionsExt;

        let tool = root.join("fake-tool.sh");
        let script = if fail_inputs {
            "#!/bin/sh\nprintf '%s\\n' \"$*\" >> \"$ONEIOS_TEST_LOG\"\ncase \"$*\" in *kernel*) exit 4;; *guest*) exit 5;; esac\n"
        } else {
            "#!/bin/sh\nprintf '%s\\n' \"$*\" >> \"$ONEIOS_TEST_LOG\"\n"
        };
        fs::write(&tool, script).unwrap();
        let mut permissions = fs::metadata(&tool).unwrap().permissions();
        permissions.set_mode(0o755);
        fs::set_permissions(&tool, permissions).unwrap();
        let lane = |name| Lane::new(name, 2, vec![name.into()]).env("ONEIOS_TEST_LOG", text(log));
        (tool, vec![lane("kernel"), lane("guest"), lane("helpers"), lane("package"), lane("kit")])
    }

    #[test]
    fn package_and_kit_wait_for_all_of_their_input_lanes() {
        let root = std::env::temp_dir().join(format!("oneios-build-all-order-{}", std::process::id()));
        let _ = fs::remove_dir_all(&root);
        fs::create_dir_all(&root).unwrap();
        let log = root.join("calls");
        let (tool, lanes) = fake_lanes(&root, &log, false);
        assert_eq!(run_build_lanes(&tool, &root, &root, lanes, Mode::Off), 0);
        let calls = fs::read_to_string(&log).unwrap();
        let lines = calls.lines().collect::<Vec<_>>();
        assert_eq!(lines.len(), 5);
        // The input lanes are done before the two that read them start; those two run beside each other.
        for name in ["kernel", "guest", "helpers"] {
            assert!(lines[..3].iter().any(|line| line.ends_with(&format!(" {name}"))));
        }
        for name in ["package", "kit"] {
            assert!(lines[3..].iter().any(|line| line.ends_with(&format!(" {name}"))));
        }
        let _ = fs::remove_dir_all(root);
    }

    #[test]
    fn failed_inputs_all_run_and_no_dependent_lane_is_started() {
        let root = std::env::temp_dir().join(format!("oneios-build-all-failure-{}", std::process::id()));
        let _ = fs::remove_dir_all(&root);
        fs::create_dir_all(&root).unwrap();
        let log = root.join("calls");
        let (tool, lanes) = fake_lanes(&root, &log, true);
        assert_eq!(run_build_lanes(&tool, &root, &root, lanes, Mode::Off), 1);
        let calls = fs::read_to_string(&log).unwrap();
        for name in ["kernel", "guest", "helpers"] {
            assert!(calls.lines().any(|line| line.ends_with(&format!(" {name}"))));
        }
        for name in ["package", "kit"] {
            assert!(!calls.lines().any(|line| line.ends_with(&format!(" {name}"))));
        }
        let _ = fs::remove_dir_all(root);
    }

    #[test]
    fn progress_changes_only_the_phase_and_adds_its_lane() {
        let line = concat!(
            "@@BUILD_PROGRESS ",
            "{\"phase\":\"hosted kernel compile\",\"done\":2,\"total\":8,",
            "\"unit\":\"files\",\"rate\":1.5,\"eta_secs\":4,\"elapsed_secs\":9}"
        );
        let value = transformed_progress("kernel", line).unwrap();
        assert_eq!(value["phase"], "kernel: hosted kernel compile");
        assert_eq!(value["done"], 2);
        assert_eq!(value["total"], 8);
        assert_eq!(value["unit"], "files");
        assert_eq!(value["rate"], 1.5);
        assert_eq!(value["eta_secs"], 4);
        assert_eq!(value["elapsed_secs"], 9);
        assert_eq!(text_progress(&value), "kernel: hosted kernel compile  2 / 8 files  ETA 4s");
        assert!(transformed_progress("guest", "ordinary output").is_none());
        assert!(transformed_progress("guest", "@@BUILD_PROGRESS not-json").is_none());
    }

    #[test]
    fn progress_without_a_phase_still_identifies_its_lane() {
        let value = transformed_progress("package", "@@BUILD_PROGRESS {\"done\":1}").unwrap();
        assert_eq!(value["phase"], "package: working");
        assert_eq!(value["done"], 1);
    }

    #[test]
    fn archive_name_comes_from_the_profile_shell_form() {
        let shell = "P_BUILD=24B156\nP_ARCHIVE=OneiOS_test.tar.zst\n";
        let name = shell.lines().find_map(|line| line.strip_prefix("P_ARCHIVE=")).unwrap();
        assert_eq!(name, "OneiOS_test.tar.zst");
    }
}
