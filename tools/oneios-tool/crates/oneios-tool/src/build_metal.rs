//! OneiOS-owned Metal and metal2vulkan-rt build orchestration.
//!
//! Mesa and metal2vulkan retain their pinned third-party build systems. Source
//! staging, patch invalidation, cross-file bookkeeping, bundling and the RT
//! bridge's host/iOS entry points are implemented here instead of build.sh.
use std::ffi::{OsStr, OsString};
use std::fs;
use std::io::Write;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};

use clap::ValueEnum;
use oneios_common::job;
use oneios_ios::metal;
use rayon::prelude::*;

use super::{build_jobs, checked, output_checked, output_text, IosEnv, Result};

const RT_PIN: &str = "d3a4b927093901b5bca17b69761ff0dd866b9b36";
const PLUGIN_INCLUDES: &[(&str, &str)] = &[
    ("drivers/brightness/BacklightMode.inc", "backboardd brightness control"),
    ("userland/metal/DisplayWide.inc", "optional FP16 framebuffer"),
    ("userland/metal/ScreenRecord.inc", "optional screen-record scaler"),
    ("userland/metal/PrewarmSwitches.inc", "pipeline prewarm switches"),
    ("userland/metal/DisplayLinks.inc", "panel-rate display links"),
    ("userland/metal/KeepRoom.inc", "command-pool headroom"),
    ("userland/metal/CameraAbilities.inc", "Camera app abilities"),
    ("userland/metal/CompileDeadline.inc", "per-client compile deadline"),
    ("userland/metal/SnapshotFormat.inc", "JPEG/PNG SpringBoard snapshots"),
    ("userland/metal/CommandPoolRow.inc", "command-pool diagnostics"),
    ("userland/metal/ShaderFix.inc", "shader-fix switch"),
    ("userland/metal/BootRow.inc", "boot timing rows"),
    ("userland/metal/ShaderCacheRow.inc", "persistent shader cache switch and rows"),
];

#[derive(Clone, Copy, Debug, Eq, PartialEq, ValueEnum)]
pub enum Component {
    Stage,
    Turnip,
    Plugin,
    Finish,
    Addon,
}

#[derive(Clone, Copy, Debug, ValueEnum)]
pub enum RtAction {
    Source,
    Check,
    Test,
    Ios,
}

pub struct BuildOptions<'a> {
    pub out: &'a Path,
    pub target: &'a str,
    pub runtime: &'a str,
    pub components: &'a [Component],
    pub work: Option<PathBuf>,
    pub external: Option<PathBuf>,
}

struct MetalBuild<'a> {
    root: &'a Path,
    here: PathBuf,
    hooks: PathBuf,
    target: &'a str,
    runtime: &'a str,
    staged: PathBuf,
    external: PathBuf,
    out: &'a Path,
    ios: IosEnv,
    path: OsString,
    ar: PathBuf,
    jobs: usize,
}

impl<'a> MetalBuild<'a> {
    fn new(root: &'a Path, options: &BuildOptions<'a>) -> Result<Self> {
        if !matches!(options.runtime, "624bab3" | "rt") {
            return Err(format!("metal: runtime {}: 624bab3 or rt", options.runtime).into());
        }
        let here = root.join("userland/metal");
        let hooks = here.join(format!("hooks/{}.json", options.target.replace(' ', "-")));
        let work = options
            .work
            .clone()
            .unwrap_or_else(|| root.join(if options.runtime == "rt" { "out/metal-rt" } else { "out/metal" }));
        fs::create_dir_all(&work)?;
        let work = work.canonicalize()?;
        let staged = work.join("root");
        let ios = IosEnv::load(root)?;
        let mut paths = vec![here.join("shim")];
        paths.extend(std::env::split_paths(&std::env::var_os("PATH").unwrap_or_default()));
        let path = std::env::join_paths(paths)?;
        let ar = if ios.host == "Darwin" {
            let brew = output_text(&mut Command::new("brew").args(["--prefix", "llvm"]), "brew llvm")
                .unwrap_or_else(|_| "/opt/homebrew/opt/llvm".into());
            let candidate = PathBuf::from(brew).join("bin/llvm-ar");
            if oneios_ios::is_executable(&candidate) {
                candidate
            } else {
                PathBuf::from(output_text(
                    Command::new("/usr/bin/xcrun").args(["--sdk", "iphoneos", "--find", "ar"]),
                    "find iPhoneOS ar",
                )?)
            }
        } else {
            PathBuf::from("llvm-ar")
        };
        Ok(Self {
            root,
            here,
            hooks,
            target: options.target,
            runtime: options.runtime,
            staged,
            external: match &options.external {
                Some(path) => path.canonicalize()?,
                None => root.join("external"),
            },
            out: options.out,
            ios,
            path,
            ar,
            jobs: build_jobs(),
        })
    }

    fn command(&self, program: impl AsRef<OsStr>, jobs: usize) -> Command {
        let mut command = Command::new(program);
        command
            .current_dir(self.root)
            .env("PATH", &self.path)
            .env("ONEIOS_TOOL", std::env::current_exe().unwrap_or_default())
            .env("JOBS", jobs.to_string())
            .env("CARGO_BUILD_JOBS", jobs.to_string())
            .env("METAL_RUNTIME", self.runtime)
            .env("ONEIOS_METAL_TARGET", self.target)
            .env("METAL_OUT", self.out)
            .env("CC_arm64e_apple_ios", self.ios.dir.join("ios-clang"))
            .env("CXX_arm64e_apple_ios", self.ios.dir.join("ios-clang++"))
            .env("AR_arm64e_apple_ios", &self.ar)
            .env("CARGO_TARGET_ARM64E_APPLE_IOS_LINKER", self.ios.dir.join("ios-clang"));
        self.ios.apply(&mut command);
        if self.ios.host != "Darwin" {
            command.env("SDKROOT", &self.ios.sdk);
        }
        command
    }

    fn git(&self, tree: &Path) -> Command {
        let mut command = self.command("git", self.jobs);
        command.arg("-C").arg(tree);
        command
    }

    fn stage(&self) -> Result<()> {
        job::step("Metal stage");
        if !self.hooks.is_file() {
            return Err(format!(
                "metal: no {}: shared-cache addresses are unknown for {}",
                self.hooks.display(),
                self.target
            )
            .into());
        }
        for name in [
            "Droid-VM-UniXNU",
            "NativeMetal",
            "NativeAdreno",
            "NativeMobileDisplay",
            "AdrenoPM4",
            "metal2vulkan",
            "mesa-droidvm",
        ] {
            if !self.external.join(name).is_dir() {
                return Err(format!("metal: no external/{name} (scripts/setup/get-references.sh {name})").into());
            }
        }
        for directory in
            ["drivers", "kits", ".cache/gpu-reference", ".cache/mesa-venv/bin", ".cache/mesa-tools/bin", "build"]
        {
            fs::create_dir_all(self.staged.join(directory))?;
        }
        let base = self.external.join("Droid-VM-UniXNU");
        sync_tree(&base.join("scripts"), &self.staged.join("scripts"), false)?;
        sync_tree(&base.join("patches"), &self.staged.join("patches"), false)?;

        let own_m2v = patch_files(&self.here.join("patches/metal2vulkan"))?;
        if !own_m2v.is_empty() {
            let destination = self.staged.join("patches/metal2vulkan");
            fs::create_dir_all(&destination)?;
            for patch in &own_m2v {
                let name = patch.file_name().unwrap().to_string_lossy();
                fs::copy(patch, destination.join(format!("9{name}")))?;
            }
            say(&format!("copied {} OneiOS metal2vulkan patches", own_m2v.len()));
        }
        for name in [
            "trace-metal-vulkan-init.patch",
            "m2v-spare-command-pools.patch",
            "m2v-idle-memory.patch",
            "m2v-compile-deadline.patch",
        ] {
            copy_file(&self.here.join(name), &self.staged.join("patches/metal2vulkan").join(name))?;
        }
        copy_file(
            &self.here.join("trace-metal-surfaces.patch"),
            &self.staged.join("patches/trace-metal-surfaces.patch"),
        )?;
        for (source, destination) in [
            ("NativeMetal", "drivers/AdrenoMetal"),
            ("NativeAdreno", "drivers/Adreno740"),
            ("NativeMobileDisplay", "drivers/GopFramebuffer"),
            ("AdrenoPM4", "kits/AdrenoPM4"),
        ] {
            sync_tree(&self.external.join(source), &self.staged.join(destination), true)?;
        }
        let meson = find_tool("meson").ok_or("metal: no meson in PATH")?;
        symlink(&meson, &self.staged.join(".cache/mesa-venv/bin/meson"))?;
        if self.ios.host == "Darwin" {
            if let Ok(prefix) = output_text(&mut Command::new("brew").args(["--prefix", "bison"]), "brew bison") {
                let bison = PathBuf::from(prefix).join("bin/bison");
                if oneios_ios::is_executable(&bison) {
                    symlink(&bison, &self.staged.join(".cache/mesa-tools/bin/bison"))?;
                }
            }
        }

        let pins = self.staged.join("scripts/data/adreno-compiler-inputs.json");
        let patches = stage_mesa_patches(&self.here, &self.staged)?;
        let mut hash_input = fs::read(&pins)?;
        for patch in &patches {
            hash_input.extend(fs::read(patch)?);
        }
        let wanted = oneios_common::sha256_hex(&hash_input);
        let mesa = self.staged.join(".cache/mesa-work");
        let stamp = self.staged.join("build/mesa-patches.stamp");
        if !mesa.join(".git").exists() {
            checked(
                Command::new("git").arg("clone").arg("-q").arg(self.external.join("mesa-droidvm")).arg(&mesa),
                "clone Mesa work tree",
            )?;
            let _ = fs::remove_file(&stamp);
        } else if fs::read_to_string(&stamp).ok().as_deref().map(str::trim) != Some(&wanted) {
            checked(self.git(&mesa).args(["checkout", "-q", "--", "."]), "reset Mesa")?;
            checked(self.git(&mesa).args(["clean", "-qfd"]), "clean Mesa")?;
            let _ = fs::remove_file(&stamp);
            say("Mesa patch inputs changed: returned to the pin for a clean apply");
        }
        if !stamp.is_file() {
            for patch in &patches {
                checked(self.git(&mesa).arg("apply").arg(patch), "apply Mesa patch")?;
            }
            fs::write(&stamp, format!("{wanted}\n"))?;
            let revision = output_text(self.git(&mesa).args(["rev-parse", "--short", "HEAD"]), "Mesa revision")?;
            say(&format!("Mesa {revision} with {} patches in {}", patches.len(), mesa.display()));
        }

        let m2v = self.staged.join(".cache/gpu-reference/metal2vulkan");
        if !m2v.join(".git").exists() {
            if let Some(parent) = m2v.parent() {
                fs::create_dir_all(parent)?;
            }
            checked(
                Command::new("git").arg("clone").arg("-q").arg(self.external.join("metal2vulkan")).arg(&m2v),
                "clone metal2vulkan work tree",
            )?;
        }
        let knows = self.compiler_knows_unused_global()?;
        metal::stage_edit(&self.staged, &self.hooks, &self.jobs.to_string(), knows, self.runtime == "rt")?;

        let mut m2v_inputs = vec![self.staged.join("scripts/build-adreno-metal-bridge.py")];
        m2v_inputs.extend(patch_files(&self.staged.join("drivers/AdrenoMetal/bridge/patches"))?);
        m2v_inputs.extend(patch_files(&self.staged.join("patches/metal2vulkan"))?);
        let wanted = hash_files(&m2v_inputs)?;
        let stamp = self.staged.join("build/m2v-patches.stamp");
        let old = fs::read_to_string(&stamp).ok();
        let dirty = output_text(self.git(&m2v).args(["status", "--porcelain"]), "metal2vulkan status")?;
        if (old.is_some() && old.as_deref().map(str::trim) != Some(&wanted)) || (old.is_none() && !dirty.is_empty()) {
            checked(self.git(&m2v).args(["checkout", "-q", "--", "."]), "reset metal2vulkan")?;
            checked(self.git(&m2v).args(["clean", "-qfd"]), "clean metal2vulkan")?;
            say("metal2vulkan patch inputs changed: returned to the pin");
        }
        fs::write(stamp, format!("{wanted}\n"))?;

        let plugin = self.staged.join("drivers/AdrenoMetal/NativeAdrenoMetalPlugin.mm");
        for (include, description) in PLUGIN_INCLUDES {
            append_file(&self.root.join(include), &plugin)?;
            say(&format!("staged {include}: {description}"));
        }
        if self.runtime == "rt" {
            append_file(&self.root.join("userland/metal/rt/RtSwitches.inc"), &plugin)?;
            say("staged userland/metal/rt/RtSwitches.inc: rt bridge switches");
        }
        Ok(())
    }

    fn compiler_knows_unused_global(&self) -> Result<bool> {
        let mut child = self
            .command(self.ios.dir.join("ios-clang"), self.jobs)
            .args(["-Werror", "-Wno-error=unused-but-set-global", "-x", "c", "-c", "-", "-o", "/dev/null"])
            .stdin(Stdio::piped())
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .spawn()?;
        child.stdin.take().unwrap().write_all(b"int x;\n")?;
        Ok(child.wait()?.success())
    }

    fn turnip_cross_inputs(&self) -> Result<String> {
        let mut lines = vec![output_text(
            self.command("xcrun", self.jobs).args(["--sdk", "iphoneos", "--show-sdk-path"]),
            "Turnip SDK path",
        )?];
        for tool in ["clang", "clang++", "ar", "strip"] {
            lines.push(output_text(
                self.command("xcrun", self.jobs).args(["--sdk", "iphoneos", "--find", tool]),
                "Turnip tool path",
            )?);
        }
        lines.push(oneios_common::sha256_hex(&fs::read(self.staged.join("scripts/build-turnip-darwin.py"))?));
        Ok(lines.join("\n") + "\n")
    }

    fn turnip(&self, jobs: usize) -> Result<()> {
        job::step("Metal Turnip");
        let directory = self.staged.join("build/mesa-tu-ios27");
        let record = self.staged.join("build/mesa-tu-ios27.cross-inputs");
        let wanted = self.turnip_cross_inputs()?;
        if directory.join("build.ninja").is_file()
            && record.is_file()
            && fs::read_to_string(&record).ok().as_deref() != Some(&wanted)
        {
            say("Turnip cross-file inputs changed: configuring a fresh build directory");
            fs::remove_dir_all(&directory)?;
        }
        // stage_edit writes the total budget into the pinned script. When the
        // RT bridge compiles beside Turnip, narrow only this staged invocation
        // so the two lanes cannot oversubscribe the shared budget.
        let script = self.staged.join("scripts/build-turnip-darwin.py");
        let original = fs::read_to_string(&script)?;
        let total = format!("'-j{}'", self.jobs);
        let lane = format!("'-j{jobs}'");
        let narrowed = original.replace(&total, &lane);
        if narrowed != original {
            fs::write(&script, narrowed)?;
        }
        let result = checked(
            self.command("python3", jobs).current_dir(&self.staged).args([
                "scripts/build-turnip-darwin.py",
                "--target",
                "ios27",
            ]),
            "build Turnip",
        );
        fs::write(&script, original)?;
        result?;
        fs::write(record, wanted)?;
        Ok(())
    }

    fn plugin(&self, jobs: usize) -> Result<()> {
        job::step("Metal plugin");
        let id_file = self.staged.join("build/mesa-tu-ios27/oneios-tu-build-id.txt");
        if id_file.is_file() {
            let id = fs::read_to_string(&id_file)?.trim().to_string();
            if id.is_empty() || !id.bytes().all(|byte| byte.is_ascii_hexdigit()) {
                return Err(format!("metal: {} is not a hex id: {id}", id_file.display()).into());
            }
            fs::write(
                self.staged.join("drivers/AdrenoMetal/OneiOSTurnipBuild.h"),
                format!("#define ONEIOS_TURNIP_BUILD \"{id}\"\n"),
            )?;
            say(&format!("Turnip pipeline cache id {id}"));
        }
        checked(
            self.command("python3", jobs).current_dir(&self.staged).args([
                "scripts/build-adreno-metal-plugin.py",
                "--target",
                "ios27",
            ]),
            "build Metal plugin",
        )?;
        Ok(())
    }

    fn finish(&self) -> Result<()> {
        job::step("Metal bundle checks");
        let built = self.staged.join("build/adreno-metal-plugin27/NativeAdrenoMetal.bundle");
        let bundle = self.out.join("NativeAdrenoMetal.bundle");
        if !built.join("NativeAdrenoMetal").is_file() || !built.join("libvulkan_freedreno.dylib").is_file() {
            return Err(format!("metal: no built bundle in {}", built.display()).into());
        }
        fs::create_dir_all(self.out)?;
        if bundle.exists() {
            fs::remove_dir_all(&bundle)?;
        }
        copy_tree(&built, &bundle, false)?;
        fs::write(bundle.join("oneios-target"), format!("{}\n", self.target))?;

        let frontend = bundle.join("NativeAdrenoMetal");
        let turnip = bundle.join("libvulkan_freedreno.dylib");
        let guest_stubs = self.ios.tbd.join("usr/lib/libSystem.B.tbd").is_file();
        let tool = std::env::current_exe()?;
        let mut check = Command::new(tool);
        check.arg("ios").arg("macho-check");
        if guest_stubs {
            check.arg("--tbd").arg(&self.ios.tbd);
        } else {
            check.arg("--sdk");
            say("guest shared-cache stubs unavailable; checking SDK stubs");
        }
        check.arg("--local").arg(&turnip).arg(&frontend).arg(&turnip);
        self.ios.apply(&mut check);
        let output = output_checked(&mut check, "check Metal Mach-O files")?;
        fs::write(self.out.join("NativeAdrenoMetal.check.txt"), &output.stdout)?;
        print!("{}", String::from_utf8_lossy(&output.stdout));

        let mut record = Command::new(std::env::current_exe()?);
        record
            .arg("ios")
            .arg("metal-record")
            .arg(self.root)
            .arg(&bundle)
            .arg(self.out.join("NativeAdrenoMetal.build.json"))
            .arg(&self.hooks)
            .arg(self.target);
        self.ios.apply(&mut record);
        checked(&mut record, "record Metal build")?;
        fs::write(self.out.join("NativeAdrenoMetal.runtime"), format!("{}\n", self.runtime))?;
        say(&format!("bundle {}", bundle.display()));
        Ok(())
    }

    fn addon(&self) -> Result<()> {
        job::step("Metal addon");
        let bundle = self.out.join("NativeAdrenoMetal.bundle");
        for name in ["NativeAdrenoMetal", "libvulkan_freedreno.dylib", "oneios-target"] {
            if !bundle.join(name).is_file() {
                return Err(format!("metal: incomplete bundle in {}: run the build first", self.out.display()).into());
            }
        }
        let actual = fs::read_to_string(bundle.join("oneios-target"))?;
        if actual.trim() != self.target {
            return Err(format!("metal: bundle target {} does not match {}", actual.trim(), self.target).into());
        }
        metal::addon(&self.out.join("NativeAdrenoMetal.gpuaddon"), Some(&bundle), None, None)?;
        Ok(())
    }
}

pub fn build(root: &Path, options: &BuildOptions<'_>) -> Result<()> {
    let build = MetalBuild::new(root, options)?;
    let wants = |component| options.components.is_empty() || options.components.contains(&component);
    if wants(Component::Stage) {
        build.stage()?;
    }
    let rt_bridge = build.staged.join("build/adreno-metal-bridge/ios27/libadreno_metal_bridge.a");
    let rt_work = std::env::var_os("M2V_RT_WORK").map(PathBuf::from).unwrap_or_else(|| root.join("out/m2v-rt"));
    if wants(Component::Turnip) && wants(Component::Plugin) && build.runtime == "rt" {
        let first = (build.jobs / 2).max(1);
        let second = (build.jobs - first).max(1);
        run_pair(|| build.turnip(first), || rt_ios_at(root, &rt_work, &rt_bridge, second), build.jobs)?;
    } else {
        if wants(Component::Turnip) {
            build.turnip(build.jobs)?;
        }
        if wants(Component::Plugin) && build.runtime == "rt" {
            rt_ios_at(root, &rt_work, &rt_bridge, build.jobs)?;
        }
    }
    if wants(Component::Plugin) {
        build.plugin(build.jobs)?;
    }
    if wants(Component::Finish) {
        build.finish()?;
    }
    if wants(Component::Addon) {
        build.addon()?;
    }
    Ok(())
}

fn run_pair<A, B>(a: A, b: B, jobs: usize) -> Result<()>
where
    A: FnOnce() -> Result<()> + Send,
    B: FnOnce() -> Result<()> + Send,
{
    if jobs == 1 {
        a()?;
        return b();
    }
    std::thread::scope(|scope| {
        let left = scope.spawn(a);
        let right = b();
        let left = left.join().map_err(|_| "parallel Metal compile panicked")?;
        left.and(right)
    })
}

fn say(text: &str) {
    println!("metal: {text}");
}

fn find_tool(name: &str) -> Option<PathBuf> {
    std::env::split_paths(&std::env::var_os("PATH")?)
        .map(|directory| directory.join(name))
        .find(|path| oneios_ios::is_executable(path))
}

fn copy_file(source: &Path, destination: &Path) -> Result<()> {
    if let Some(parent) = destination.parent() {
        fs::create_dir_all(parent)?;
    }
    fs::copy(source, destination)?;
    Ok(())
}

fn append_file(source: &Path, destination: &Path) -> Result<()> {
    let mut output = fs::OpenOptions::new().append(true).open(destination)?;
    output.write_all(&fs::read(source)?)?;
    Ok(())
}

fn symlink(target: &Path, link: &Path) -> Result<()> {
    use std::os::unix::fs::symlink;
    if let Some(parent) = link.parent() {
        fs::create_dir_all(parent)?;
    }
    if fs::symlink_metadata(link).is_ok() {
        fs::remove_file(link)?;
    }
    symlink(target, link)?;
    Ok(())
}

fn copy_tree(source: &Path, destination: &Path, exclude_git: bool) -> Result<()> {
    fs::create_dir_all(destination)?;
    let mut entries: Vec<_> = fs::read_dir(source)?.collect::<std::io::Result<_>>()?;
    entries.sort_by_key(|entry| entry.file_name());
    for entry in entries {
        let name = entry.file_name();
        if exclude_git && name == ".git" {
            continue;
        }
        let from = entry.path();
        let to = destination.join(name);
        let kind = entry.file_type()?;
        if kind.is_dir() {
            copy_tree(&from, &to, exclude_git)?;
        } else if kind.is_symlink() {
            symlink(&fs::read_link(&from)?, &to)?;
        } else {
            fs::copy(&from, &to)?;
            fs::set_permissions(&to, entry.metadata()?.permissions())?;
        }
    }
    Ok(())
}

fn sync_tree(source: &Path, destination: &Path, exclude_git: bool) -> Result<()> {
    if destination.exists() {
        fs::remove_dir_all(destination)?;
    }
    copy_tree(source, destination, exclude_git)
}

fn patch_files(directory: &Path) -> Result<Vec<PathBuf>> {
    let mut files = Vec::new();
    if directory.is_dir() {
        for entry in fs::read_dir(directory)? {
            let path = entry?.path();
            if path.extension() == Some(OsStr::new("patch")) {
                files.push(path);
            }
        }
    }
    files.sort();
    Ok(files)
}

/// Set up the public-source patch inputs used by the guest stage and by the host regression test.
fn stage_mesa_patches(here: &Path, staged: &Path) -> Result<Vec<PathBuf>> {
    let pins = staged.join("scripts/data/adreno-compiler-inputs.json");
    let pin_data: serde_json::Value = serde_json::from_slice(&fs::read(pins)?)?;
    let mut patches = Vec::new();
    for patch in pin_data
        .get("patches")
        .and_then(serde_json::Value::as_array)
        .ok_or("metal: adreno-compiler-inputs.json has no patches list")?
    {
        let path = staged.join(patch.as_str().ok_or("metal: non-string Mesa patch")?);
        if !patches.contains(&path) {
            patches.push(path);
        }
    }
    for name in metal::MESA_PATCHES {
        let path = staged.join("patches/mesa").join(name);
        copy_file(&here.join(name), &path)?;
        if !patches.contains(&path) {
            patches.push(path);
        }
    }
    Ok(patches)
}

#[cfg(test)]
mod mesa_tests {
    use super::*;

    /// Applies the production patch order to a private copy at the declared commit. Requires
    /// ONLY the public source checkouts, not an iOS SDK, the front end, or a release payload.
    #[test]
    #[ignore = "requires ONEIOS_TEST_UNIXNU and ONEIOS_TEST_MESA pinned public checkouts"]
    fn turnip_patch_stack_at_pin() {
        let base = PathBuf::from(std::env::var_os("ONEIOS_TEST_UNIXNU").expect("set ONEIOS_TEST_UNIXNU"));
        let mesa = PathBuf::from(std::env::var_os("ONEIOS_TEST_MESA").expect("set ONEIOS_TEST_MESA"));
        let stage = std::env::temp_dir().join(format!("oneios-mesa-patches-{}", std::process::id()));
        fs::create_dir_all(stage.join("scripts/data")).unwrap();
        let pins = "scripts/data/adreno-compiler-inputs.json";
        fs::copy(base.join(pins), stage.join(pins)).unwrap();
        copy_tree(&base.join("patches/mesa"), &stage.join("patches/mesa"), false).unwrap();
        let data: serde_json::Value = serde_json::from_slice(&fs::read(stage.join(pins)).unwrap()).unwrap();
        let expected = data["mesa"]["commit"].as_str().unwrap();
        let tree = stage.join("mesa");
        checked(
            Command::new("git").arg("clone").args(["--quiet", "--shared", "--no-checkout"]).arg(&mesa).arg(&tree),
            "clone Mesa test tree",
        )
        .unwrap();
        checked(
            Command::new("git").arg("-C").arg(&tree).args(["checkout", "--quiet", "--detach", expected]),
            "checkout Mesa test pin",
        )
        .unwrap();
        let root = Path::new(env!("CARGO_MANIFEST_DIR")).join("../../../..");
        for patch in stage_mesa_patches(&root.join("userland/metal"), &stage).unwrap() {
            checked(
                Command::new("git").arg("-C").arg(&tree).arg("apply").arg(&patch),
                &format!("apply {}", patch.display()),
            )
            .unwrap();
        }
        let darwin = fs::read_to_string(tree.join("src/freedreno/vulkan/tu_knl_darwin.cc")).unwrap();
        assert!(darwin.contains("darwin_va_add(va, dev->va_start, dev->va_size);"));
        assert!(darwin.contains("dev->va_start = dw.info.va_start;"));
        assert!(darwin.contains("(unsigned long long)used, (unsigned long long)dev->va_size,"));
        fs::remove_dir_all(stage).unwrap();
    }
}

fn hash_files(files: &[PathBuf]) -> Result<String> {
    let mut bytes = Vec::new();
    for file in files {
        bytes.extend(fs::read(file)?);
    }
    Ok(oneios_common::sha256_hex(&bytes))
}

// --------------------------------------------------------------- metal2vulkan-rt

fn rt_paths(root: &Path, work: Option<PathBuf>) -> (PathBuf, PathBuf) {
    let work = work.unwrap_or_else(|| root.join("out/m2v-rt"));
    let source = work.join("src");
    (work, source)
}

fn rt_id(root: &Path) -> Result<String> {
    let mut bytes = RT_PIN.as_bytes().to_vec();
    for patch in patch_files(&root.join("userland/metal/rt/patches"))? {
        bytes.extend(fs::read(patch)?);
    }
    Ok(oneios_common::sha256_hex(&bytes)[..32].to_string())
}

fn rt_source_tree(root: &Path, work: &Path, source: &Path) -> Result<()> {
    job::step("Metal RT source");
    let external = root.join("external/metal2vulkan");
    if !external.join(".git").exists() {
        return Err("metal-rt: no external/metal2vulkan (scripts/setup/get-references.sh metal2vulkan)".into());
    }
    let present = Command::new("git")
        .arg("-C")
        .arg(&external)
        .args(["cat-file", "-e", &format!("{RT_PIN}^{{commit}}")])
        .stdout(Stdio::null())
        .stderr(Stdio::null())
        .status()?
        .success();
    if !present {
        checked(
            Command::new("git").arg("-C").arg(&external).args(["fetch", "-q", "origin", "development"]),
            "fetch metal2vulkan development",
        )?;
    }
    if !source.join(".git").exists() {
        fs::create_dir_all(work)?;
        checked(
            Command::new("git")
                .arg("-C")
                .arg(&external)
                .args(["worktree", "add", "-q", "--detach"])
                .arg(source)
                .arg(RT_PIN),
            "create metal2vulkan-rt worktree",
        )?;
    } else if output_text(
        Command::new("git").arg("-C").arg(source).args(["rev-parse", "HEAD"]),
        "metal2vulkan-rt revision",
    )? != RT_PIN
    {
        checked(
            Command::new("git").arg("-C").arg(source).args(["checkout", "-q", "-f", "--detach", RT_PIN]),
            "check out metal2vulkan-rt pin",
        )?;
    }
    checked(Command::new("git").arg("-C").arg(source).args(["checkout", "-q", "--", "."]), "reset metal2vulkan-rt")?;
    checked(Command::new("git").arg("-C").arg(source).args(["clean", "-qfd"]), "clean metal2vulkan-rt")?;
    for patch in patch_files(&root.join("userland/metal/rt/patches"))? {
        checked(Command::new("git").arg("-C").arg(source).arg("apply").arg(&patch), "apply metal2vulkan-rt patch")?;
        println!("metal-rt: applied {}", patch.file_name().unwrap().to_string_lossy());
    }
    fs::write(source.join(".oneios-rt-id"), format!("{}\n", rt_id(root)?))?;
    Ok(())
}

fn rt_ensure_source(root: &Path, work: &Path, source: &Path) -> Result<()> {
    let wanted = rt_id(root)?;
    let actual_id = fs::read_to_string(source.join(".oneios-rt-id")).ok();
    let actual_head =
        output_text(Command::new("git").arg("-C").arg(source).args(["rev-parse", "HEAD"]), "metal2vulkan-rt revision")
            .ok();
    if !source.join(".git").exists()
        || actual_head.as_deref() != Some(RT_PIN)
        || actual_id.as_deref().map(str::trim) != Some(&wanted)
    {
        rt_source_tree(root, work, source)?;
    }
    Ok(())
}

fn rt_manifest(root: &Path, work: &Path, source: &Path, jobs: usize) -> Result<()> {
    job::step("Metal RT fixtures");
    let bridge = work.join("bridge");
    fs::create_dir_all(&bridge)?;
    let fixtures = [
        (
            source.join("crates/metal2vulkan-validation/fixtures/public/examples/runtime_examples.ll"),
            bridge.join("runtime_examples.air"),
        ),
        (
            source.join("crates/metal2vulkan-validation/fixtures/public/kernel_function_constant_gate_fold.ll"),
            bridge.join("function_constant.air"),
        ),
        (root.join("external/NativeMetal/shaders/scanout_convert.ll"), bridge.join("scanout_convert.air")),
        (root.join("userland/metal/rt/bridge/shaders/planes_to_rgb.ll"), bridge.join("planes_to_rgb.air")),
    ];
    let progress = job::Progress::new("Metal RT fixtures", "fixtures", fixtures.len() as u64);
    rayon::ThreadPoolBuilder::new().num_threads(jobs).build()?.install(|| {
        fixtures.par_iter().try_for_each(|(input, output)| -> Result<()> {
            let mut command = Command::new("llvm-as");
            command.arg("-o").arg(output).arg(input);
            checked(&mut command, "assemble Metal RT fixture")?;
            progress.add(1);
            Ok(())
        })
    })?;
    progress.finish();
    fs::copy(source.join("rust-toolchain.toml"), bridge.join("rust-toolchain.toml"))?;
    let here = root.join("userland/metal/rt");
    let manifest = format!(
        "[package]\nname = \"adreno-metal-bridge-rt\"\nversion = \"0.2.0\"\nedition = \"2021\"\n[workspace]\n[lib]\nname = \"adreno_metal_bridge_rt\"\npath = \"{}\"\ncrate-type = [\"rlib\", \"staticlib\"]\n[[bin]]\nname = \"m2v-rt-check\"\npath = \"{}\"\n[dependencies]\nmetal2vulkan-runtime = {{ path = \"{}\" }}\nmetal2vulkan = {{ path = \"{}\", features = [\"ash\"] }}\nash = {{ version = \"0.38\", default-features = false, features = [\"std\"] }}\nlibc = \"0.2\"\n[profile.release]\npanic = \"unwind\"\ndebug = 1\nlto = \"fat\"\ncodegen-units = 1\n",
        here.join("bridge/src/lib.rs").display(),
        here.join("bridge/src/bin/m2v-rt-check.rs").display(),
        source.join("crates/metal2vulkan-runtime").display(),
        source.join("crates/metal2vulkan").display(),
    );
    fs::write(bridge.join("Cargo.toml"), manifest)?;
    Ok(())
}

fn rt_env(command: &mut Command, root: &Path, work: &Path, jobs: usize) -> Result<()> {
    let bridge = work.join("bridge");
    command
        .env("NMB_FIXTURE_AIR", bridge.join("runtime_examples.air"))
        .env("NMB_FC_AIR", bridge.join("function_constant.air"))
        .env("NMB_SCANOUT_AIR", bridge.join("scanout_convert.air"))
        .env("NMB_PLANES_AIR", bridge.join("planes_to_rgb.air"))
        .env("NMB_RUNTIME_ID", rt_id(root)?)
        .env("CARGO_BUILD_JOBS", jobs.to_string());
    Ok(())
}

fn rt_check(root: &Path, work: &Path, source: &Path, jobs: usize) -> Result<()> {
    job::step("Metal RT host check");
    rt_manifest(root, work, source, jobs)?;
    let mut cargo = Command::new("cargo");
    cargo
        .current_dir(work.join("bridge"))
        .env("CARGO_TARGET_DIR", work.join("target"))
        .args(["build", "--release", "--jobs"])
        .arg(jobs.to_string());
    rt_env(&mut cargo, root, work, jobs)?;
    checked(&mut cargo, "build metal2vulkan-rt host tools")?;
    let mut cc = Command::new("cc");
    cc.args(["-O1", "-Wall", "-I"])
        .arg(root.join("external/NativeMetal/bridge"))
        .arg("-o")
        .arg(work.join("target/release/abi_smoke"))
        .arg(root.join("userland/metal/rt/bridge/tests/abi_smoke.c"))
        .arg(work.join("target/release/libadreno_metal_bridge_rt.a"))
        .args(["-lpthread", "-ldl", "-lm"]);
    checked(&mut cc, "link metal2vulkan-rt ABI smoke")?;
    println!(
        "metal-rt: {}, {}",
        work.join("target/release/m2v-rt-check").display(),
        work.join("target/release/abi_smoke").display()
    );
    Ok(())
}

fn rt_test(work: &Path, source: &Path, jobs: usize) -> Result<()> {
    job::step("Metal RT unit tests");
    checked(
        Command::new("cargo")
            .current_dir(source)
            .env("CARGO_TARGET_DIR", work.join("target"))
            .args(["test", "-p", "metal2vulkan-runtime", "--lib", "--jobs"])
            .arg(jobs.to_string()),
        "metal2vulkan-rt unit tests",
    )?;
    job::step("Metal RT render-constant regression");
    checked(
        Command::new("cargo")
            .current_dir(source)
            .env("CARGO_TARGET_DIR", work.join("target"))
            .env("ONEIOS_REQUIRE_RENDER_TEST_TOOLS", "1")
            .args(["test", "-p", "metal2vulkan", "--test", "render_constants", "--jobs"])
            .arg(jobs.to_string()),
        "metal2vulkan-rt render-constant regression",
    )
}

fn rt_ios_at(root: &Path, work: &Path, out: &Path, jobs: usize) -> Result<()> {
    let source = work.join("src");
    rt_ensure_source(root, work, &source)?;
    rt_manifest(root, work, &source, jobs)?;
    job::step("Metal RT iOS bridge");
    let ios = IosEnv::load(root)?;
    let ar = std::env::var_os("AR").unwrap_or_else(|| OsString::from("llvm-ar"));
    let mut cargo = Command::new("cargo");
    cargo
        .current_dir(work.join("bridge"))
        .env("CARGO_TARGET_DIR", work.join("target"))
        .env("CC_arm64e_apple_ios", ios.dir.join("ios-clang"))
        .env("CXX_arm64e_apple_ios", ios.dir.join("ios-clang++"))
        .env("AR_arm64e_apple_ios", ar)
        .env("CARGO_TARGET_ARM64E_APPLE_IOS_LINKER", ios.dir.join("ios-clang"))
        .env("IPHONEOS_DEPLOYMENT_TARGET", "27.0")
        .env("RUSTC_BOOTSTRAP", "1")
        .args([
            "build",
            "--release",
            "--lib",
            "-Z",
            "build-std=std,panic_unwind",
            "--target",
            "arm64e-apple-ios",
            "--jobs",
        ])
        .arg(jobs.to_string());
    ios.apply(&mut cargo);
    if ios.host != "Darwin" {
        cargo.env("SDKROOT", &ios.sdk);
    }
    rt_env(&mut cargo, root, work, jobs)?;
    checked(&mut cargo, "build metal2vulkan-rt iOS bridge")?;
    if let Some(parent) = out.parent() {
        fs::create_dir_all(parent)?;
    }
    let built = work.join("target/arm64e-apple-ios/release/libadreno_metal_bridge_rt.a");
    fs::copy(&built, out)?;
    println!("metal-rt: {} ({} bytes; runtime id {})", out.display(), fs::metadata(out)?.len(), rt_id(root)?);
    Ok(())
}

pub fn run_rt(root: &Path, action: RtAction, work: Option<PathBuf>, out: Option<PathBuf>) -> Result<()> {
    let (work, _) = rt_paths(root, work);
    fs::create_dir_all(&work)?;
    let work = work.canonicalize()?;
    let source = work.join("src");
    let jobs = build_jobs();
    match action {
        RtAction::Source => rt_source_tree(root, &work, &source),
        RtAction::Check => {
            rt_ensure_source(root, &work, &source)?;
            rt_check(root, &work, &source, jobs)
        }
        RtAction::Test => {
            rt_ensure_source(root, &work, &source)?;
            rt_test(&work, &source, jobs)
        }
        RtAction::Ios => {
            let out = out.ok_or("build guest metal-rt ios needs --out OUT.a")?;
            rt_ios_at(root, &work, &out, jobs)
        }
    }
}
