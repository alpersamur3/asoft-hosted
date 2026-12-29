//! Links the Unicorn library that `oneios-tool build guest sapd` prepares:
//! the verified host wheel, or pinned Unicorn 2.1.4 + ipatool's iOS patch
//! (tools/sapd/patches/unicorn-ios.patch) for iOS. The path is taken from
//! `SAPD_UNICORN_LIB`; without it the default host location under
//! `out/unicorn/host/` is used. Fails clearly rather than linking silently.

use std::env;
use std::path::PathBuf;

fn main() {
    println!("cargo:rerun-if-env-changed=SAPD_UNICORN_LIB");
    println!("cargo:rerun-if-changed=build.rs");

    let lib = match env::var_os("SAPD_UNICORN_LIB") {
        Some(p) => PathBuf::from(p),
        None => {
            // Default host location prepared by the Rust guest build.
            let crate_dir = PathBuf::from(env::var("CARGO_MANIFEST_DIR").unwrap());
            crate_dir.join("../../out/unicorn/host/libunicorn.so")
        }
    };

    if !lib.is_file() {
        panic!(
            "no Unicorn library at {} — run oneios-tool build guest sapd (it prepares \
             the pinned Unicorn 2.1.4 library) or set SAPD_UNICORN_LIB to a built library",
            lib.display()
        );
    }

    let dir = lib.parent().unwrap();
    println!("cargo:rustc-link-search=native={}", dir.display());
    let name = lib.file_name().unwrap().to_string_lossy();
    if name.ends_with(".so") {
        // e.g. libunicorn.so.2 — the reference's prebuilt host library
        println!("cargo:rustc-link-lib=dylib=unicorn");
        println!("cargo:rustc-link-arg=-Wl,-rpath,{}", dir.display());
    } else {
        println!("cargo:rustc-link-lib=static=unicorn");
    }

    // Unicorn's TCG uses 16-byte atomics (cputlb.c); on Linux x86-64 those come
    // from libatomic. aarch64 targets provide them natively, so iOS needs none.
    let target = env::var("TARGET").unwrap_or_default();
    if target.contains("linux") && target.contains("x86_64") {
        println!("cargo:rustc-link-lib=dylib=atomic");
    }
}
