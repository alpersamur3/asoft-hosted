// SPDX-License-Identifier: MIT

use std::env;
use std::ffi::OsString;
use std::fs;
use std::io;
use std::os::unix::fs::PermissionsExt;
use std::path::{Path, PathBuf};
use std::process::Command;

const TARGET: &str = "aarch64-linux-android";
const NDK_REVISION: &str = "28.2.13676358";
const STATIC: &[&str] =
    &["xnuhost", "gpuctl", "bridgectl", "wifictl", "brightctl", "batteryctl", "thermalctl", "sensorctl"];
const DYNAMIC: &[&str] = &["oneios-audio", "oneios-camera", "camctl", "oneios-encoder", "encctl", "oneios-drm-blit"];
const USAGE: &str = "usage: oneios-tool build runtime [--with-gunyah] STAGE | display OUT | gunyah [OUT] | --test";

#[derive(Clone, Copy, Eq, PartialEq)]
enum Component {
    All,
    Display,
    Gunyah,
}

fn jobs() -> usize {
    if oneios_common::job::jobs_given() {
        oneios_common::job::jobs()
    } else {
        std::thread::available_parallelism().map_or(1, usize::from)
    }
}

fn setting(name: &str) -> Option<OsString> {
    env::var_os(name).filter(|v| !v.is_empty())
}

fn checked(command: &mut Command) -> io::Result<()> {
    let status = command.status().map_err(|err| {
        io::Error::new(err.kind(), format!("could not start {}: {err}", command.get_program().to_string_lossy()))
    })?;
    if status.success() {
        Ok(())
    } else {
        Err(io::Error::other(format!("{}: {status}", command.get_program().to_string_lossy())))
    }
}

struct Scratch(PathBuf);

impl Drop for Scratch {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

impl Scratch {
    fn new(target: &Path) -> io::Result<Self> {
        fs::create_dir_all(target)?;
        let output = Command::new("mktemp").arg("-d").arg(target.join("display-stage.XXXXXX")).output()?;
        if !output.status.success() {
            return Err(io::Error::other(format!("mktemp: {}", String::from_utf8_lossy(&output.stderr).trim_end())));
        }
        use std::os::unix::ffi::OsStringExt;
        let mut path = output.stdout;
        if path.last() == Some(&b'\n') {
            path.pop();
        }
        Ok(Self(PathBuf::from(OsString::from_vec(path))))
    }
}

struct Build {
    runtime: PathBuf,
    ndk: PathBuf,
    tools: PathBuf,
    path: OsString,
    virgl: Option<PathBuf>,
}

impl Build {
    fn command(&self, program: impl AsRef<std::ffi::OsStr>) -> Command {
        let mut command = Command::new(program);
        command.current_dir(&self.runtime).env("NDK", &self.ndk).env("PATH", &self.path);
        if let Some(virgl) = &self.virgl {
            command.env("VIRGL", virgl);
        }
        command
    }

    fn cargo(&self, target_dir: &Path, jobs: usize, static_link: bool, args: &[&str]) -> io::Result<()> {
        let mut command = self.command("cargo");
        command.env("CARGO_TARGET_DIR", target_dir).args(["build", "--release", "--locked", "--target", TARGET]);
        command.arg("--jobs").arg(jobs.to_string());
        if static_link {
            command.args(["--config", &format!(r#"target.{TARGET}.rustflags=["-C","target-feature=+crt-static"]"#)]);
        }
        checked(command.args(args))
    }

    fn display_library(&self, target: &Path, jobs: usize) -> io::Result<()> {
        checked(self.command("cargo").env("CARGO_TARGET_DIR", target).args([
            "rustc",
            "--release",
            "--locked",
            "--target",
            TARGET,
            "--jobs",
            &jobs.to_string(),
            "-p",
            "oneios-display",
            "--lib",
            "--features",
            "jni",
            "--crate-type",
            "cdylib",
            "--",
            "-C",
            "link-arg=-Wl,-z,defs",
            "-C",
            "link-arg=-Wl,-soname,liboneios-display.so",
        ]))
    }

    fn display_dex(&self, work: &Path) -> io::Result<()> {
        let sdk = ["ANDROID_SDK_ROOT", "ANDROID_HOME"]
            .into_iter()
            .find_map(setting)
            .map(PathBuf::from)
            .unwrap_or_else(|| self.ndk.join("../.."));
        let sdk = std::path::absolute(sdk)?;
        let d8 = fs::read_dir(sdk.join("build-tools"))
            .into_iter()
            .flatten()
            .filter_map(Result::ok)
            .map(|entry| entry.path().join("d8"))
            .filter(|path| executable(path))
            .max()
            .or_else(|| env::split_paths(&self.path).map(|p| p.join("d8")).find(|p| executable(p)))
            .ok_or_else(|| io::Error::other(format!("no d8 (Android SDK build-tools) under {}", sdk.display())))?;
        let classes = work.join("classes");
        let dex = work.join("dex");
        fs::create_dir_all(&classes)?;
        fs::create_dir_all(&dex)?;
        // No android.jar: the Java class reaches Android through reflection.
        let javac = setting("JDK")
            .map(|jdk| std::path::absolute(jdk).map(|jdk| jdk.join("bin/javac")))
            .transpose()?
            .unwrap_or_else(|| PathBuf::from("javac"));
        checked(
            self.command(javac)
                .args(["--release", "11", "-Xlint:all", "-Werror", "-d"])
                .arg(&classes)
                .arg(self.runtime.join("display/java/OneiOSDisplay.java")),
        )?;
        let mut d8 = self.command(d8);
        if let Some(jdk) = setting("JDK") {
            let jdk = std::path::absolute(jdk)?;
            let path = env::join_paths(std::iter::once(jdk.join("bin")).chain(env::split_paths(&self.path)))
                .map_err(io::Error::other)?;
            d8.env("JAVA_HOME", jdk).env("PATH", path);
        }
        // Keep the whole output of javac: nested helper types belong in the
        // same D8 invocation for nestmate and lambda desugaring.
        let mut inputs = Vec::new();
        for entry in fs::read_dir(&classes)? {
            let entry = entry?;
            if entry.file_type()?.is_file() && entry.path().extension() == Some(std::ffi::OsStr::new("class")) {
                inputs.push(entry.path());
            }
        }
        inputs.sort();
        if !inputs.iter().any(|path| path == &classes.join("OneiOSDisplay.class")) {
            return Err(io::Error::other("javac produced no OneiOSDisplay.class"));
        }
        checked(d8.args(["--release", "--min-api", "30", "--output"]).arg(dex).args(inputs))
    }

    fn strip(&self, src: &Path, dest: &Path) -> io::Result<()> {
        checked(self.command(self.tools.join("llvm-strip")).arg("-o").arg(dest).arg(src))?;
        mode(dest, 0o755)
    }

    fn stage(&self, target_dir: &Path, stage: &Path, names: &[&str]) -> io::Result<()> {
        let build_dir = target_dir.join(TARGET).join("release");
        for name in names {
            self.strip(&build_dir.join(name), &stage.join("bin").join(name))?;
        }
        Ok(())
    }
}

fn mode(path: &Path, bits: u32) -> io::Result<()> {
    fs::set_permissions(path, fs::Permissions::from_mode(bits))
}

fn executable(path: &Path) -> bool {
    path.metadata().is_ok_and(|m| m.is_file() && m.permissions().mode() & 0o111 != 0)
}

fn runtime(stage: &Path, component: Component, require_gunyah: bool) -> io::Result<()> {
    oneios_common::job::step("Android runtime");
    let root = std::path::absolute(oneios_phone::cycle::repo_root().map_err(io::Error::other)?)?;
    let stage = std::path::absolute(stage)?;
    let runtime = root.join("runtime");
    let home = setting("HOME").map(PathBuf::from);
    let darwin = cfg!(target_os = "macos");
    let ndk = ["NDK", "ANDROID_NDK_ROOT", "ANDROID_NDK_HOME"]
        .into_iter()
        .find_map(setting)
        .map(PathBuf::from)
        .or_else(|| {
            home.as_ref().map(|h| {
                h.join(if darwin { "Library/Android/sdk" } else { "Android/Sdk" }).join("ndk").join(NDK_REVISION)
            })
        })
        .ok_or_else(|| io::Error::other("set NDK to an Android NDK directory"))?;
    let ndk = std::path::absolute(ndk)?;
    let host = if darwin { "darwin-x86_64" } else { "linux-x86_64" };
    let tools = ndk.join("toolchains/llvm/prebuilt").join(host).join("bin");
    let clang = tools.join("aarch64-linux-android30-clang");
    if !executable(&clang) {
        return Err(io::Error::other(format!("no NDK compiler at {}", clang.display())));
    }
    let cargo_bin = home.map(|h| h.join(".cargo/bin")).filter(|p| p.is_dir());
    let path = setting("PATH").unwrap_or_default();
    let path = env::join_paths(cargo_bin.into_iter().chain(env::split_paths(&path))).map_err(io::Error::other)?;
    let gunyah = runtime.join("gunyah/Cargo.toml");
    if require_gunyah && !gunyah.is_file() {
        return Err(io::Error::other(format!("Gunyah requested but {} is missing", gunyah.display())));
    }
    let virgl = if component != Component::All {
        None
    } else {
        let dir = std::path::absolute(
            setting("VIRGL").map(PathBuf::from).unwrap_or_else(|| root.join("external/virglrenderer")),
        )?;
        if !dir.join("src/drm/drm2kgsl/drm2kgsl_renderer.c").is_file()
            && setting("XNUHOST_2D_ONLY").as_deref() != Some(std::ffi::OsStr::new("1"))
        {
            return Err(io::Error::other(format!(
                "no GPU renderer under {}. Fetch it with scripts/setup/get-references.sh virglrenderer, or set XNUHOST_2D_ONLY=1 for a 2D-only stage",
                dir.display()
            )));
        }
        // Pass the resolved path even when VIRGL was unset. Cargo tracks this
        // variable and will regenerate an earlier 2D-only renderer build.
        Some(dir)
    };
    let build = Build { runtime, ndk, tools, path, virgl };
    let target = build.runtime.join("target");
    let (static_dir, dynamic_dir) = if component == Component::Display {
        let dynamic_dir =
            setting("CARGO_TARGET_DIR").map(|dir| build.runtime.join(dir)).unwrap_or_else(|| target.join("display"));
        let mut static_dir = dynamic_dir.clone().into_os_string();
        static_dir.push("-static");
        (PathBuf::from(static_dir), dynamic_dir)
    } else {
        (target.join("android-static"), target.join("android"))
    };
    let gunyah = component != Component::Display && (require_gunyah || gunyah.is_file());
    let display = (component != Component::Gunyah).then(|| Scratch::new(&dynamic_dir)).transpose()?;
    let compile_static = |jobs| {
        if component == Component::All {
            build.cargo(&static_dir, jobs, true, &["-p", "xnuhost", "--bin", "xnuhost", "--bin", "gpuctl"])?;
            let mut args = vec!["-p", "onebridges"];
            for name in &STATIC[2..] {
                args.extend(["--bin", name]);
            }
            build.cargo(&static_dir, jobs, true, &args)?;
        }
        if gunyah {
            build.cargo(&static_dir, jobs, true, &["-p", "oneios-gunyah", "--bin", "oneios-gunyah"])?;
        }
        if display.is_some() {
            build.cargo(&static_dir, jobs, true, &["-p", "oneios-display", "--bins"])?;
        }
        Ok::<_, io::Error>(())
    };
    let compile_dynamic = |jobs| {
        if component == Component::All {
            build.cargo(&dynamic_dir, jobs, false, &["-p", "onebridges", "--bin", "oneios-audio"])?;
            build.cargo(&dynamic_dir, jobs, false, &["-p", "onecamera", "--bins"])?;
            build.cargo(&dynamic_dir, jobs, false, &["-p", "oneencoder", "--bins"])?;
            build.cargo(&dynamic_dir, jobs, false, &["-p", "xnuhost", "--bin", "oneios-drm-blit"])?;
        }
        build.display_library(&dynamic_dir, jobs)
    };
    let jobs = jobs();
    if let Some(display) = &display {
        if jobs == 1 {
            compile_static(1)?;
            compile_dynamic(1)?;
            build.display_dex(&display.0)?;
        } else {
            // Separate Cargo output trees keep static and dynamic compiles off each other's lock.
            // Leave a slot for javac and d8 when three or more workers are available.
            let rust_jobs = if jobs > 2 { jobs - 1 } else { jobs };
            let dynamic_jobs = rust_jobs / 2;
            std::thread::scope(|scope| {
                let static_build = scope.spawn(|| compile_static(rust_jobs - dynamic_jobs));
                let dex = (jobs > 2).then(|| scope.spawn(|| build.display_dex(&display.0)));
                let dynamic_result = compile_dynamic(dynamic_jobs);
                let static_result =
                    static_build.join().map_err(|_| io::Error::other("static build worker panicked"))?;
                let dex_result = match dex {
                    Some(dex) => dex.join().map_err(|_| io::Error::other("display Dex worker panicked"))?,
                    None if static_result.is_ok() && dynamic_result.is_ok() => build.display_dex(&display.0),
                    None => Ok(()),
                };
                static_result.and(dynamic_result).and(dex_result)
            })?;
        }
    } else {
        compile_static(jobs)?;
    }

    fs::create_dir_all(stage.join("bin"))?;
    if component == Component::All {
        build.stage(&static_dir, &stage, STATIC)?;
        build.stage(&dynamic_dir, &stage, DYNAMIC)?;
        let net = stage.join("bin/oneios-net.sh");
        fs::copy(build.runtime.join("bridges/net/oneios-net.sh"), &net)?;
        mode(&net, 0o755)?;
    }
    if gunyah {
        build.stage(&static_dir, &stage, &["oneios-gunyah"])?;
    }
    if let Some(display) = &display {
        fs::create_dir_all(stage.join("lib"))?;
        let static_release = static_dir.join(TARGET).join("release");
        let dynamic_release = dynamic_dir.join(TARGET).join("release");
        for (source, dest) in [
            (static_release.join("oneios-display"), "oneios-display"),
            (static_release.join("displayctl"), "displayctl"),
            (dynamic_release.join("liboneios_display.so"), "liboneios-display.so"),
        ] {
            let dest = stage.join("bin").join(dest);
            if component == Component::Display {
                fs::copy(source, &dest)?;
                mode(&dest, 0o755)?;
            } else {
                build.strip(&source, &dest)?;
            }
        }
        let dex = stage.join("lib/oneios-display.dex");
        fs::copy(display.0.join("dex/classes.dex"), &dex)?;
        mode(&dex, 0o644)?;
    }

    let output = stage.join(match component {
        Component::Gunyah => "bin/oneios-gunyah",
        Component::Display => "bin/oneios-display",
        Component::All => "bin/xnuhost",
    });
    let check = if component == Component::Gunyah { &output } else { &stage };
    checked(build.command(build.runtime.join("package/elf-check.sh")).arg(check))?;
    println!("build: {} ({} bytes)", output.display(), output.metadata()?.len());
    Ok(())
}

pub fn run(args: &[String]) -> i32 {
    let mut with_gunyah = setting("WITH_GUNYAH").as_deref() == Some(std::ffi::OsStr::new("1"));
    let mut literal = false;
    let mut paths = Vec::new();
    for arg in args {
        match arg.as_str() {
            "-h" | "--help" if !literal => {
                println!("{USAGE}");
                return 0;
            }
            "--test" if !literal => {
                let result = oneios_phone::cycle::repo_root()
                    .map_err(io::Error::other)
                    .and_then(|root| Command::new(root.join("runtime/host-tests.sh")).status());
                return match result {
                    Ok(status) => status.code().unwrap_or(1),
                    Err(err) => {
                        eprintln!("build runtime: {err}");
                        1
                    }
                };
            }
            "--with-gunyah" if !literal => with_gunyah = true,
            "--" if !literal => literal = true,
            option if !literal && option.starts_with('-') => {
                eprintln!("{USAGE}");
                return 2;
            }
            _ => paths.push(arg.as_str()),
        }
    }
    let result = match paths.as_slice() {
        ["gunyah"] => {
            let path = setting("GUNYAH_STAGE").map(PathBuf::from).map(Ok).unwrap_or_else(|| {
                oneios_phone::cycle::repo_root().map(|root| root.join("out/gunyah")).map_err(io::Error::other)
            });
            path.and_then(|path| runtime(&path, Component::Gunyah, true))
        }
        ["gunyah", stage] => runtime(Path::new(stage), Component::Gunyah, true),
        ["display", stage] if !with_gunyah => runtime(Path::new(stage), Component::Display, false),
        [stage] if !stage.is_empty() => runtime(Path::new(stage), Component::All, with_gunyah),
        _ => {
            eprintln!("{USAGE}");
            return 2;
        }
    };
    match result {
        Ok(()) => 0,
        Err(err) => {
            eprintln!("build runtime: {err}");
            1
        }
    }
}
