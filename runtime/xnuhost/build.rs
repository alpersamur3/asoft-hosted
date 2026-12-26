// SPDX-License-Identifier: MIT
//! xnuhost's build script.
//!
//! - `cfg(xh_machine)`: the target can run the kernel (AArch64 Linux or Android): the vCPUs, the host-call thunks
//!   (arch.rs) and the task layer are built; elsewhere (the x86_64 PC's host tests) their stand-ins are.
//! - On such a target this script builds and validates the bare-metal task stub into OUT_DIR/stub.bin,
//!   which arch.rs embeds (`STUB`).
use std::env;
use std::fs;
use std::io;
use std::path::Path;
use std::path::PathBuf;
use std::process::Command;

/// Host builds: src/gpu3d_amdgpu/layout.c against the headers the guest's Mesa is built with (Mesa cecc0e9's
/// include/drm-uapi, drm_hw.h and amdgpu_virtio_proto.h from external/mesa-droidvm, libdrm's amdgpu.h from
/// `pkg-config libdrm_amdgpu` or /usr/include/libdrm), for the test that checks gpu3d_amdgpu/uapi.rs against them
/// (cfg `amdgpu_layout`). Without either, the test says it is skipped.
fn amdgpu_layout(here: &std::path::Path, out: &std::path::Path) {
    let src = here.join("src/gpu3d_amdgpu/layout.c");
    println!("cargo::rerun-if-changed={}", src.display());
    println!("cargo::rerun-if-env-changed=MESA");
    let mesa = std::env::var("MESA").map(PathBuf::from).unwrap_or_else(|_| here.join("../../external/mesa-droidvm"));
    let proto = mesa.join("src/amd/common/virtio/amdgpu_virtio_proto.h");
    let libdrm = Command::new("pkg-config")
        .args(["--variable=includedir", "libdrm_amdgpu"])
        .output()
        .ok()
        .filter(|o| o.status.success())
        .map(|o| PathBuf::from(String::from_utf8_lossy(&o.stdout).trim()).join("libdrm"))
        .filter(|d| d.join("amdgpu.h").is_file())
        .unwrap_or_else(|| PathBuf::from("/usr/include/libdrm"));
    if !proto.is_file() || !libdrm.join("amdgpu.h").is_file() {
        return;
    }
    let cc = std::env::var("CC").unwrap_or_else(|_| "cc".into());
    let ar = std::env::var("AR").unwrap_or_else(|_| "ar".into());
    let obj = out.join("oneios_amdgpu_layout.o");
    let lib = out.join("liboneios_amdgpu_layout.a");
    let ok = Command::new(&cc)
        .args(["-std=gnu11", "-O0", "-fPIC", "-Wall", "-Werror", "-c"])
        .arg(&src)
        .arg("-o")
        .arg(&obj)
        .arg(format!("-I{}", mesa.join("include/drm-uapi").display()))
        .arg(format!("-I{}", libdrm.display()))
        .arg(format!("-I{}", mesa.join("src/virtio/virtio-gpu").display()))
        .arg(format!("-I{}", mesa.join("src/amd/common/virtio").display()))
        .status()
        .is_ok_and(|s| s.success());
    let _ = std::fs::remove_file(&lib);
    if !ok || !Command::new(&ar).arg("rcs").arg(&lib).arg(&obj).status().is_ok_and(|s| s.success()) {
        println!("cargo::warning=gpu3d_amdgpu: layout.c did not build: the layout test is skipped");
        return;
    }
    println!("cargo::rustc-link-search=native={}", out.display());
    println!("cargo::rustc-link-lib=static=oneios_amdgpu_layout");
    println!("cargo::rustc-cfg=amdgpu_layout");
}

fn task_stub(stub: &Path, out: &Path) -> io::Result<()> {
    let ndk = ["NDK", "ANDROID_NDK_ROOT", "ANDROID_NDK_HOME"]
        .into_iter()
        .find_map(|name| env::var_os(name).filter(|value| !value.is_empty()))
        .map(PathBuf::from)
        .or_else(|| {
            env::var_os("HOME").map(|home| {
                PathBuf::from(home).join(if cfg!(target_os = "macos") {
                    "Library/Android/sdk/ndk/28.2.13676358"
                } else {
                    "Android/Sdk/ndk/28.2.13676358"
                })
            })
        })
        .ok_or_else(|| io::Error::other("set NDK to an Android NDK directory"))?;
    let tools = ndk.join("toolchains/llvm/prebuilt").join(if cfg!(target_os = "macos") {
        "darwin-x86_64/bin"
    } else {
        "linux-x86_64/bin"
    });
    let target = out.join("stub-target");
    let mut cargo = Command::new(env::var_os("CARGO").unwrap_or_else(|| "cargo".into()));
    // This crate has its own target, linker and output tree. Cargo's jobserver stays inherited.
    for var in [
        "RUSTFLAGS",
        "CARGO_ENCODED_RUSTFLAGS",
        "CARGO_BUILD_RUSTFLAGS",
        "CARGO_BUILD_TARGET",
        "CARGO_TARGET_DIR",
        "CARGO_BUILD_TARGET_DIR",
    ] {
        cargo.env_remove(var);
    }
    let status = cargo
        .args(["build", "--quiet", "--release", "--locked", "--target", "aarch64-unknown-none"])
        .arg("--manifest-path")
        .arg(stub.join("Cargo.toml"))
        .arg("--target-dir")
        .arg(&target)
        .status()?;
    if !status.success() {
        return Err(io::Error::other(format!("Cargo: {status}")));
    }
    let elf = target.join("aarch64-unknown-none/release/stub");
    let inspect = |tool: &str, args: &[&str]| -> io::Result<String> {
        let tool = tools.join(tool);
        let result = Command::new(&tool)
            .args(args)
            .arg(&elf)
            .output()
            .map_err(|error| io::Error::other(format!("{}: {error}", tool.display())))?;
        if !result.status.success() {
            return Err(io::Error::other(format!(
                "{}: {}",
                tool.display(),
                String::from_utf8_lossy(&result.stderr).trim_end()
            )));
        }
        String::from_utf8(result.stdout).map_err(io::Error::other)
    };
    let sections = inspect("llvm-readelf", &["-SW"])?;
    if [".got", ".data", ".bss"].iter().any(|name| sections.contains(name)) {
        return Err(io::Error::other("needs relocation or data"));
    }
    if inspect("llvm-nm", &[])?.to_ascii_lowercase().contains("panic") {
        return Err(io::Error::other("has a panic path"));
    }
    let header = inspect("llvm-readelf", &["-h"])?;
    let entry = header.lines().find_map(|line| line.trim().strip_prefix("Entry point address:").map(str::trim));
    if entry != Some("0x0") {
        return Err(io::Error::other(format!("entry at {}, not at offset 0", entry.unwrap_or("unknown address"))));
    }
    let tmp = out.join("stub.bin.tmp");
    let result = (|| {
        let status = Command::new(tools.join("llvm-objcopy")).args(["-O", "binary"]).arg(&elf).arg(&tmp).status()?;
        if !status.success() {
            return Err(io::Error::other(format!("llvm-objcopy: {status}")));
        }
        let size = tmp.metadata()?.len();
        if !(1..=65536).contains(&size) {
            return Err(io::Error::other(format!("{size} bytes, not 1 to XS_TEXT_MAX (65536)")));
        }
        fs::rename(&tmp, out.join("stub.bin"))
    })();
    if result.is_err() {
        let _ = fs::remove_file(&tmp);
    }
    result
}

fn main() {
    println!("cargo::rustc-check-cfg=cfg(xh_machine)");
    println!("cargo::rustc-check-cfg=cfg(amdgpu_layout)");
    let arch = std::env::var("CARGO_CFG_TARGET_ARCH").unwrap_or_default();
    let os = std::env::var("CARGO_CFG_TARGET_OS").unwrap_or_default();
    if os != "android" {
        let here = PathBuf::from(std::env::var("CARGO_MANIFEST_DIR").expect("CARGO_MANIFEST_DIR"));
        let out = PathBuf::from(std::env::var("OUT_DIR").expect("OUT_DIR"));
        amdgpu_layout(&here, &out);
    }
    if arch != "aarch64" || !(os == "linux" || os == "android") {
        return;
    }
    println!("cargo::rustc-cfg=xh_machine");
    let here = PathBuf::from(std::env::var("CARGO_MANIFEST_DIR").expect("CARGO_MANIFEST_DIR"));
    let out = PathBuf::from(std::env::var("OUT_DIR").expect("OUT_DIR"));
    let stub = here.join("stub");
    for watched in ["Cargo.toml", "Cargo.lock", "build.rs", "stub.ld", "src"] {
        println!("cargo::rerun-if-changed={}", stub.join(watched).display());
    }
    println!("cargo::rerun-if-changed=../abi/src");
    println!("cargo::rerun-if-env-changed=NDK");
    println!("cargo::rerun-if-env-changed=ANDROID_NDK_ROOT");
    println!("cargo::rerun-if-env-changed=ANDROID_NDK_HOME");
    task_stub(&stub, &out).unwrap_or_else(|error| panic!("task stub: {error}"));
}
