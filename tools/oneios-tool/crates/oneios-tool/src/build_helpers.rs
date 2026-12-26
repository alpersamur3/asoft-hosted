//! Build the small guest helpers and optionally the pinned debug-shell programs.
//!
//! The repo-owned C and Objective-C helpers are compiled and signed here. zsh and dropbear retain their
//! pinned upstream configure/make entry points; this module only selects them, supplies the
//! current tool and bounded job count, and can run the independent builds together.
use std::env;
use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;

use oneios_common::job;
use oneios_ios::sign;

const USAGE: &str = "usage: oneios-tool build helpers [core|all|zsh|dropbear|host] [OUT_DIR]\n       oneios-tool build helpers --host [OUT_DIR]";
const CORE: &[&str] = &["oneios-init", "oneios-bootstat", "oneios-seed", "oneios-mg", "oneios-thermal", "oneios-oslog"];
const HOST: &[&str] = &["oneios-init", "oneios-bootstat", "oneios-seed", "oneios-thermal"];
const ENTITLEMENTS: &str = r#"<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict><key>com.apple.private.security.no-container</key><true/></dict></plist>
"#;

type Result<T> = std::result::Result<T, String>;

#[derive(Clone, Copy, Eq, PartialEq)]
enum Component {
    Core,
    All,
    Zsh,
    Dropbear,
    Host,
}

fn workers() -> usize {
    if job::jobs_given() {
        job::jobs()
    } else {
        std::thread::available_parallelism().map_or(1, usize::from)
    }
}

fn checked(command: &mut Command, what: &str) -> Result<()> {
    let status = command
        .status()
        .map_err(|error| format!("{what}: could not start {}: {error}", command.get_program().to_string_lossy()))?;
    if status.success() {
        Ok(())
    } else {
        Err(format!("{what}: {status}"))
    }
}

fn compile_host(root: &Path, out: &Path, jobs: usize) -> Result<()> {
    job::step("host helpers");
    fs::create_dir_all(out).map_err(|error| format!("{}: {error}", out.display()))?;
    let compiler = env::var_os("CC").filter(|value| !value.is_empty()).unwrap_or_else(|| "cc".into());
    let progress = job::Progress::new("host helper compile", "helpers", HOST.len() as u64);
    let build = || -> Result<()> {
        let compile = |name: &str| -> Result<()> {
            let mut command = Command::new(&compiler);
            command.args(["-std=c99", "-D_DEFAULT_SOURCE", "-D_POSIX_C_SOURCE=200809L", "-DONEIOS_HOST_TEST"]);
            if cfg!(target_os = "macos") {
                command.arg("-D_DARWIN_C_SOURCE");
            }
            command.args(["-O2", "-Wall", "-Wextra", "-Werror"]);
            command.arg(root.join("userland/helpers").join(format!("{name}.c")));
            command.arg("-o").arg(out.join(name));
            checked(&mut command, name)?;
            progress.add(1);
            Ok(())
        };
        if jobs == 1 {
            for name in HOST {
                compile(name)?;
            }
            return Ok(());
        }
        std::thread::scope(|scope| {
            let mut tasks = Vec::new();
            for name in HOST {
                tasks.push(scope.spawn(|| compile(name)));
            }
            let mut result = Ok(());
            for task in tasks {
                match task.join() {
                    Ok(Ok(())) => {}
                    Ok(Err(error)) if result.is_ok() => result = Err(error),
                    Err(_) if result.is_ok() => result = Err("host compiler worker panicked".to_owned()),
                    _ => {}
                }
            }
            result
        })
    }();
    if build.is_ok() {
        progress.finish();
    }
    build?;
    println!("host build in {} (not for the guest)", out.display());
    Ok(())
}

fn allocator(root: &Path) -> Result<PathBuf> {
    sign::allocator(root).or_else(|error| {
        if let Some(ld) = env::var_os("IOS_LD").filter(|value| !value.is_empty()) {
            let candidate = PathBuf::from(ld).with_file_name("codesign_allocate");
            if oneios_ios::is_executable(&candidate) {
                return Ok(candidate);
            }
        }
        if cfg!(target_os = "macos") {
            let output = Command::new("xcrun")
                .args(["--sdk", "iphoneos", "--find", "codesign_allocate"])
                .output()
                .map_err(|e| e.to_string())?;
            if output.status.success() {
                return Ok(PathBuf::from(String::from_utf8_lossy(&output.stdout).trim()));
            }
        }
        Err(error.to_string())
    })
}

struct RemoveFile(PathBuf);

impl Drop for RemoveFile {
    fn drop(&mut self) {
        let _ = fs::remove_file(&self.0);
    }
}

fn compile_core(root: &Path, out: &Path, jobs: usize) -> Result<()> {
    job::step("guest helper compile");
    fs::create_dir_all(out).map_err(|error| format!("{}: {error}", out.display()))?;
    let clang = root.join("scripts/ios/ios-clang");
    let target = env::var("ONEIOS_IOS_TARGET").unwrap_or_else(|_| "arm64e-apple-ios27.0".to_owned());
    let progress = job::Progress::new("guest helper compile", "helpers", CORE.len() as u64);
    let compile_one = |name: &str| -> Result<()> {
        let mut command = Command::new(&clang);
        command.current_dir(root).args(["-target", &target, "-O2", "-Wall", "-Wextra", "-Werror"]);
        let source = if name == "oneios-oslog" {
            root.join("userland/helpers").join(format!("{name}.m"))
        } else {
            root.join("userland/helpers").join(format!("{name}.c"))
        };
        command.arg(source);
        match name {
            "oneios-mg" => {
                command.args(["-framework", "CoreFoundation"]);
            }
            "oneios-thermal" => {
                command.args(["-framework", "IOKit", "-framework", "CoreFoundation"]);
            }
            "oneios-oslog" => {
                command.args(["-fobjc-arc", "-framework", "Foundation"]);
            }
            _ => {}
        }
        command.arg("-o").arg(out.join(name));
        checked(&mut command, name)?;
        progress.add(1);
        Ok(())
    };
    let compiled = if jobs == 1 {
        CORE.iter().try_for_each(|name| compile_one(name))
    } else {
        std::thread::scope(|scope| {
            let mut tasks = Vec::new();
            for name in CORE {
                tasks.push(scope.spawn(|| compile_one(name)));
            }
            let mut result = Ok(());
            for task in tasks {
                match task.join() {
                    Ok(Ok(())) => {}
                    Ok(Err(error)) if result.is_ok() => result = Err(error),
                    Err(_) if result.is_ok() => result = Err("guest compiler worker panicked".to_owned()),
                    _ => {}
                }
            }
            result
        })
    };
    if compiled.is_ok() {
        progress.finish();
    }
    compiled?;

    job::step("guest helper sign");
    let entitlements = out.join("entitlements.plist");
    fs::write(&entitlements, ENTITLEMENTS).map_err(|error| format!("{}: {error}", entitlements.display()))?;
    let _remove = RemoveFile(entitlements.clone());
    let allocate = allocator(root)?;
    let mut lines = Vec::new();
    for name in CORE {
        let path = out.join(name);
        let text = path.to_str().ok_or_else(|| format!("{}: path is not UTF-8", path.display()))?;
        let custom_entitlements = if *name == "oneios-oslog" {
            let ent_path = root.join("userland/helpers/oneios-oslog.entitlements");
            Some(fs::read(&ent_path).map_err(|error| format!("{}: {error}", ent_path.display()))?)
        } else {
            None
        };
        let ent_bytes = custom_entitlements.as_deref().unwrap_or(ENTITLEMENTS.as_bytes());
        let signed = sign::sign(text, &format!("com.oneios.{name}"), Some(ent_bytes), &allocate)
            .map_err(|error| format!("{text}: {error:#}"))?;
        let line = signed.line();
        if !line.contains("arm64e pages=4096") {
            return Err(format!("{name} is not arm64e with 4 KiB signature pages: {line}"));
        }
        println!("{line}");
        lines.push(line);
    }
    fs::write(out.join("cdhashes.txt"), lines.join("\n") + "\n")
        .map_err(|error| format!("write cdhashes.txt: {error}"))?;
    Ok(())
}

fn pinned(root: &Path, out: &Path, component: Component, jobs: usize) -> Result<()> {
    let (script, label) = match component {
        Component::Zsh => ("build-zsh.sh", "zsh"),
        Component::Dropbear => ("build-dropbear.sh", "dropbear"),
        _ => return Ok(()),
    };
    job::step(label);
    let tool = env::current_exe().map_err(|error| format!("current oneios-tool: {error}"))?;
    checked(
        Command::new(root.join("userland/helpers").join(script))
            .current_dir(root)
            .arg(out)
            .env("ONEIOS_TOOL", tool)
            .env("JOBS", jobs.max(1).to_string())
            .env("CARGO_BUILD_JOBS", jobs.max(1).to_string()),
        label,
    )
}

fn execute(root: &Path, component: Component, out: &Path) -> Result<()> {
    let jobs = workers();
    match component {
        Component::Host => compile_host(root, out, jobs),
        Component::Core => compile_core(root, out, jobs),
        Component::Zsh | Component::Dropbear => pinned(root, out, component, jobs),
        Component::All if jobs == 1 => {
            compile_core(root, out, 1)?;
            pinned(root, out, Component::Zsh, 1)?;
            pinned(root, out, Component::Dropbear, 1)
        }
        Component::All => {
            let optional_jobs = (jobs / 3).max(1);
            let core_jobs = (jobs - 2 * optional_jobs).max(1);
            std::thread::scope(|scope| {
                let zsh = scope.spawn(|| pinned(root, out, Component::Zsh, optional_jobs));
                let dropbear = scope.spawn(|| pinned(root, out, Component::Dropbear, optional_jobs));
                let core = compile_core(root, out, core_jobs);
                let mut result = core;
                for (label, task) in [("zsh", zsh), ("dropbear", dropbear)] {
                    match task.join() {
                        Ok(Ok(())) => {}
                        Ok(Err(error)) if result.is_ok() => result = Err(error),
                        Err(_) if result.is_ok() => result = Err(format!("{label} worker panicked")),
                        _ => {}
                    }
                }
                result
            })
        }
    }
}

pub fn run(root: &Path, args: &[String]) -> i32 {
    let mut literal = false;
    let mut host = false;
    let mut words = Vec::new();
    for arg in args {
        match arg.as_str() {
            "-h" | "--help" if !literal => {
                println!("{USAGE}");
                return 0;
            }
            "--host" if !literal => host = true,
            "--" if !literal => literal = true,
            option if !literal && option.starts_with('-') => {
                eprintln!("{USAGE}");
                return 2;
            }
            _ => words.push(arg.as_str()),
        }
    }
    let default_out = root.join("out/userland/helpers");
    let default_out = default_out.to_string_lossy().into_owned();
    let (component, out) = match words.as_slice() {
        [] if host => (Component::Host, default_out.as_str()),
        [] => (Component::Core, default_out.as_str()),
        [out] if host => (Component::Host, *out),
        [component] => match *component {
            "core" => (Component::Core, default_out.as_str()),
            "all" => (Component::All, default_out.as_str()),
            "zsh" => (Component::Zsh, default_out.as_str()),
            "dropbear" => (Component::Dropbear, default_out.as_str()),
            "host" => (Component::Host, default_out.as_str()),
            _ => {
                eprintln!("{USAGE}");
                return 2;
            }
        },
        [component, out] if !host => match *component {
            "core" => (Component::Core, *out),
            "all" => (Component::All, *out),
            "zsh" => (Component::Zsh, *out),
            "dropbear" => (Component::Dropbear, *out),
            "host" => (Component::Host, *out),
            _ => {
                eprintln!("{USAGE}");
                return 2;
            }
        },
        _ => {
            eprintln!("{USAGE}");
            return 2;
        }
    };
    match execute(root, component, Path::new(out)) {
        Ok(()) => 0,
        Err(error) => {
            eprintln!("build helpers: {error}");
            1
        }
    }
}
