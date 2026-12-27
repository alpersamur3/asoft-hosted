//! `corefp run`: load an ARM64 Android shared object (Apple's libCoreFP.so)
//! with the CoreFP bootstrap stub and run its init path under qemu-aarch64
//! user mode on the build host (the phone's arm64; the build laptop's x86_64).
//!
//! The stub is a statically linked aarch64 program built from this crate's
//! `stub/loader.c` with the Android NDK's clang, the same toolchain that builds
//! oneios-tool itself for the phone.  It maps the object, applies its
//! relocations, binds every import against bionic entry points, and calls
//! JNI_OnLoad.  What "works" means is decided there and printed; this command
//! only builds the stub when needed and runs it, so the very same loader binary
//! runs on any machine that has an NDK and qemu-aarch64.
//!
//! Exit status: 0 the stub loaded the object and JNI_OnLoad ran (return value
//! printed); 3 the stub refused (an import without a binding, a missing
//! JNI_OnLoad, a map failure) or qemu failed; 1 no qemu / no NDK / unusable
//! inputs; 2 a wrong command line.

use std::path::{Path, PathBuf};

use anyhow::{bail, Context, Result};

use crate::deps::bindable;
use crate::elf::read;

/// The crate's own stub source, next to this file.
fn stub_source() -> PathBuf {
    Path::new(env!("CARGO_MANIFEST_DIR")).join("stub/loader.c")
}

fn host_tag() -> String {
    if std::path::Path::new("/opt/android-sdk").exists() && std::path::Path::new("/opt/android-sdk/ndk").exists() {
        String::from("linux-x86_64")
    } else {
        match std::env::consts::OS {
            "macos" => {
                if std::env::consts::ARCH == "aarch64" {
                    String::from("darwin-arm64")
                } else {
                    String::from("darwin-x86_64")
                }
            }
            _ => String::from("linux-x86_64"),
        }
    }
}

/// The aarch64 clang of an NDK toolchain directory, or None.
fn ndk_clang(ndk: &Path) -> Option<PathBuf> {
    let tag = host_tag();
    let c = ndk.join("toolchains/llvm/prebuilt").join(tag).join("bin");
    for api in ["21", "22", "23", "24", "26", "28", "30", "31", "33", "34", "35"] {
        let clang = c.join(format!("aarch64-linux-android{api}-clang"));
        if clang.exists() {
            return Some(clang);
        }
    }
    None
}

/// Find the NDK the way the docs say: ANDROID_NDK, then the usual SDK paths.
fn find_ndk(explicit: Option<&Path>) -> Result<PathBuf> {
    let candidates: Vec<PathBuf> = {
        let mut v = Vec::new();
        if let Some(p) = explicit {
            v.push(p.to_path_buf());
        }
        if let Some(e) = std::env::var_os("ANDROID_NDK") {
            v.push(PathBuf::from(e));
        }
        for base in ["/opt/android-sdk/ndk", "/home/akshay/Android/Sdk/ndk", "/Users/akshaycm/Library/Android/sdk/ndk"]
        {
            let b = Path::new(base);
            if !b.is_dir() {
                continue;
            }
            let dir = std::fs::read_dir(b).context("read the NDK dir")?;
            for e in dir {
                if let Ok(e) = e {
                    v.push(e.path());
                }
            }
        }
        v
    };
    for c in candidates {
        if ndk_clang(&c).is_some() {
            return Ok(c);
        }
    }
    bail!(
        "no Android NDK with an aarch64 clang (try --ndk, or set ANDROID_NDK); \
the stub is built with the NDK's clang, the same one that builds oneios-tool for the phone"
    )
}

/// Build the stub loader (stub/loader.c) into `out/loader` with NDK clang.
fn build_stub(ndk: &Path, out: &Path) -> Result<PathBuf> {
    let src = stub_source();
    if !src.exists() {
        bail!("{}: missing (this build has no stub source)", src.display());
    }
    let clang = ndk_clang(ndk).context("the NDK has no aarch64 clang")?;
    std::fs::create_dir_all(out).with_context(|| format!("create {}", out.display()))?;
    let bin = out.join("corefp-bootstrap");
    let src_arg = src.to_string_lossy();
    let cmd = std::process::Command::new(&clang)
        .args(["-static", "-O2"])
        .arg(src_arg.as_ref())
        .arg("-o")
        .arg(&bin)
        .env("PATH", std::env::var("PATH").unwrap_or_default())
        .output()
        .with_context(|| format!("run {}", clang.display()))?;
    if !cmd.status.success() {
        bail!("building the bootstrap stub failed ({:?}):\n{}", cmd.status, String::from_utf8_lossy(&cmd.stderr));
    }
    Ok(bin)
}

pub fn main(so: &Path, opts: &crate::RunOpts) -> i32 {
    /* inputs */
    let dyn_ = match read(so) {
        Ok(d) => d,
        Err(e) => {
            eprintln!("oneios-tool corefp run: {e:#}");
            return 1;
        }
    };
    for s in &dyn_.imports {
        if bindable(&s.name).is_none() {
            eprintln!(
                "oneios-tool corefp run: {}: {} has no binding in the bootstrap (corefp deps --check refuses it)",
                so.display(),
                s.name
            );
            return 3;
        }
    }
    let qemu = opts.qemu.clone().unwrap_or_else(|| PathBuf::from("qemu-aarch64"));
    if std::process::Command::new(&qemu).arg("--version").output().is_err() {
        eprintln!(
            "oneios-tool corefp run: no {} (the arm64 stub runs under qemu-aarch64 user mode, as oneios-tool a64 selftest does)",
            qemu.display()
        );
        return 1;
    }
    let ndk = match find_ndk(opts.ndk.as_deref()) {
        Ok(n) => n,
        Err(e) => {
            eprintln!("oneios-tool corefp run: {e:#}");
            return 1;
        }
    };
    let stub_out = opts.stub.clone().unwrap_or_else(|| PathBuf::from("out/corefp"));
    let loader = match build_stub(&ndk, &stub_out) {
        Ok(l) => l,
        Err(e) => {
            eprintln!("oneios-tool corefp run: {e:#}");
            return 1;
        }
    };
    /* the bootstrap decides what "works" means; this command only runs it */
    let run = std::process::Command::new(&qemu).arg(&loader).arg(so).output();
    let cmd = match run {
        Ok(c) => c,
        Err(e) => {
            eprintln!("oneios-tool corefp run: run {} {}: {e}", qemu.display(), loader.display());
            return 1;
        }
    };
    print!("{}", String::from_utf8_lossy(&cmd.stdout));
    if !cmd.stderr.is_empty() {
        eprint!("{}", String::from_utf8_lossy(&cmd.stderr));
    }
    match cmd.status.code() {
        Some(0) => 0,
        Some(3) => 3,
        _ => {
            eprintln!("oneios-tool corefp run: the bootstrap failed ({:?})", cmd.status);
            3
        }
    }
}
