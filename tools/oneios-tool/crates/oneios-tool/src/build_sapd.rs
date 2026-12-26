//! sapd's host/iOS signer, verified Apple-asset cache, Unicorn dependency and
//! optional hakios injection libraries. Apple inputs stay under out/ and are
//! never staged by this build command.
use std::collections::BTreeSet;
use std::fs;
use std::os::unix::fs::PermissionsExt;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};

use clap::{Args, ValueEnum};
use oneios_common::job;
use rayon::prelude::*;

use super::{build_jobs, checked, output_checked, IosEnv, Result};

const UNICORN_SHA: &str = "ea8863f095a0136388694e5a6063afd9bb7650e30243dd6251af59c5ce5601f4";
const UNICORN_HOST_SHA: &str = "ddb196ec82b52e502c18e4a34478bf7b9f61c83c2ebaa95c74d8ded45a95da9c";
const UNICORN_HOST_WHEEL_SHA: &str = "9d6e6dea140560de4ebd8446661f7ef84a357d428c14a3ef09dacd306ec8c239";
const UNICORN_WHEEL_URL: &str = "https://files.pythonhosted.org/packages/e7/df/ded5e3684c2d7600b30cc8a7530277b8cb36644a1a9d34cade7ebb45604c/unicorn-2.1.4-cp37-abi3-manylinux_2_17_x86_64.manylinux2014_x86_64.whl";
const UNICORN_TAR_URL: &str = "https://github.com/unicorn-engine/unicorn/archive/refs/tags/2.1.4.tar.gz";

#[derive(Clone, Copy, Debug, Eq, Ord, PartialEq, PartialOrd, ValueEnum)]
pub enum Component {
    /// Host sapd used by tests and the verified asset fetch.
    Host,
    /// aarch64-apple-ios sapd-ios, signed when ldid is available.
    Ios,
    /// The four pinned CoreFP assets, verified by sapd itself.
    Assets,
    /// Optional hakios Mescal/store injection dylibs (requires ldid).
    Inject,
}

#[derive(Args)]
pub struct Options {
    /// Output kit directory (default: out/sapd; OUT is also accepted).
    #[arg(long)]
    out: Option<PathBuf>,
    /// Components to build (repeat or comma-separate). Default: host,assets.
    #[arg(long, value_enum, value_delimiter = ',')]
    component: Vec<Component>,
    /// Build the host binary (selected by default).
    #[arg(long)]
    host: bool,
    /// Do not build/copy the host binary (assets still compile a temporary one).
    #[arg(long)]
    no_host: bool,
    /// Also build the iOS signer.
    #[arg(long)]
    ios: bool,
    /// Also build the optional injection dylibs.
    #[arg(long)]
    inject: bool,
    /// Do not fetch assets (the default sapd build otherwise includes them).
    #[arg(long)]
    no_assets: bool,
    /// Local Unicorn 2.1.4 source tarball (SHA-256 is still enforced).
    #[arg(long)]
    unicorn_tarball: Option<PathBuf>,
    /// Unicorn source extraction directory (default: out/unicorn-src).
    #[arg(long)]
    unicorn_src: Option<PathBuf>,
    /// Pinned hakios injection source revision.
    #[arg(long, default_value = "507298ae")]
    hakios_inject_commit: String,
}

#[derive(Clone)]
struct SapdBuild<'a> {
    root: &'a Path,
    out: PathBuf,
    unicorn_src: PathBuf,
    unicorn_tarball: Option<PathBuf>,
    inject_commit: &'a str,
}

impl<'a> SapdBuild<'a> {
    fn host_unicorn(&self) -> Result<PathBuf> {
        job::step("sapd Unicorn host");
        let directory = self.root.join("out/unicorn/host");
        fs::create_dir_all(&directory)?;
        let library = directory.join("libunicorn.so.2");
        if !library.is_file() {
            let wheel = self.root.join("out/unicorn-host.whl");
            download(UNICORN_WHEEL_URL, &wheel)?;
            verify_sha(&wheel, UNICORN_HOST_WHEEL_SHA)?;
            let extracted = self.root.join("out/unicorn-host-x");
            if extracted.exists() {
                fs::remove_dir_all(&extracted)?;
            }
            fs::create_dir_all(&extracted)?;
            checked(
                Command::new("unzip").arg("-q").arg(&wheel).arg("-d").arg(&extracted),
                "extract Unicorn host wheel",
            )?;
            fs::copy(extracted.join("unicorn/lib/libunicorn.so.2"), &library)?;
            symlink_relative("libunicorn.so.2", &directory.join("libunicorn.so"))?;
            fs::remove_dir_all(extracted)?;
            fs::remove_file(wheel)?;
        }
        verify_sha(&library, UNICORN_HOST_SHA)?;
        symlink_relative("libunicorn.so.2", &directory.join("libunicorn.so"))?;
        println!("sapd-build: Unicorn host library: {}", library.display());
        Ok(directory.join("libunicorn.so"))
    }

    fn ios_unicorn(&self, jobs: usize) -> Result<PathBuf> {
        job::step("sapd Unicorn iOS");
        let ios = IosEnv::load(self.root)?;
        for tool in ["cmake", "ninja", "patch", "tar"] {
            require_tool(tool)?;
        }
        let tarball = self.root.join("out/unicorn.tar.gz");
        if let Some(source) = &self.unicorn_tarball {
            fs::copy(source, &tarball)?;
        } else if !tarball.is_file() {
            download(UNICORN_TAR_URL, &tarball)?;
        }
        verify_sha(&tarball, UNICORN_SHA)?;
        if self.unicorn_src.exists() {
            fs::remove_dir_all(&self.unicorn_src)?;
        }
        fs::create_dir_all(&self.unicorn_src)?;
        checked(
            Command::new("tar").arg("-xzf").arg(&tarball).arg("-C").arg(&self.unicorn_src),
            "extract Unicorn source",
        )?;
        let source = self.unicorn_src.join("unicorn-2.1.4");
        let patch = fs::File::open(self.root.join("tools/sapd/patches/unicorn-ios.patch"))?;
        checked(
            Command::new("patch").arg("-d").arg(&source).arg("-p1").stdin(Stdio::from(patch)),
            "patch Unicorn for iOS",
        )?;

        let wrappers = self.root.join("out/unicorn/ios-bin");
        fs::create_dir_all(&wrappers)?;
        let minimum = std::env::var("UNICORN_IOS_MIN").unwrap_or_else(|_| "16.5".into());
        for compiler in ["clang", "clang++"] {
            let path = wrappers.join(compiler);
            fs::write(
                &path,
                format!(
                    "#!/bin/sh\nexec /usr/bin/{compiler} -target arm64-apple-ios{minimum} -isysroot \"$IOS_SDK\" -Qunused-arguments --ld-path=\"$IOS_LD\" \"$@\"\n"
                ),
            )?;
            let mut permissions = fs::metadata(&path)?.permissions();
            permissions.set_mode(0o755);
            fs::set_permissions(path, permissions)?;
        }
        let build = self.root.join("out/unicorn/ios");
        let mut configure = Command::new("cmake");
        configure
            .arg("-S")
            .arg(&source)
            .arg("-B")
            .arg(&build)
            .args([
                "-G",
                "Ninja",
                "-DCMAKE_AR=/usr/bin/llvm-ar",
                "-DCMAKE_RANLIB=/usr/bin/llvm-ranlib",
                "-DCMAKE_INSTALL_NAME_TOOL=/usr/bin/llvm-install-name-tool",
                "-DCMAKE_BUILD_TYPE=Release",
                "-DBUILD_SHARED_LIBS=OFF",
                "-DUNICORN_ARCH=x86",
                "-DUNICORN_BUILD_TESTS=OFF",
                "-DUNICORN_INSTALL=OFF",
                "-DCMAKE_SYSTEM_NAME=Darwin",
                "-DCMAKE_SYSTEM_PROCESSOR=arm64",
                "-DCMAKE_OSX_ARCHITECTURES=arm64",
            ])
            .arg(format!("-DCMAKE_OSX_SYSROOT={}", ios.sdk.display()))
            .arg(format!("-DCMAKE_OSX_DEPLOYMENT_TARGET={minimum}"))
            .arg(format!("-DCMAKE_C_COMPILER={}", wrappers.join("clang").display()))
            .arg(format!("-DCMAKE_CXX_COMPILER={}", wrappers.join("clang++").display()));
        ios.apply(&mut configure);
        checked(&mut configure, "configure Unicorn for iOS")?;
        checked(
            Command::new("cmake").arg("--build").arg(&build).arg("--parallel").arg(jobs.to_string()),
            "compile Unicorn for iOS",
        )?;
        let library = build.join("libunicorn.a");
        if !library.is_file() {
            return Err("sapd-build: Unicorn built without libunicorn.a".into());
        }
        println!("sapd-build: Unicorn iOS library: {}", library.display());
        Ok(library)
    }

    fn host_binary(&self, copy: bool, jobs: usize) -> Result<PathBuf> {
        job::step("sapd host compile");
        require_tool("cargo")?;
        let unicorn = self.host_unicorn()?;
        let built = self.root.join("tools/sapd/target/release/sapd");
        let mut cargo = Command::new("cargo");
        cargo
            .current_dir(self.root.join("tools/sapd"))
            .env("SAPD_UNICORN_LIB", unicorn)
            .env("CARGO_BUILD_JOBS", jobs.to_string())
            .args(["build", "--release", "--jobs"])
            .arg(jobs.to_string());
        checked(&mut cargo, "build host sapd")?;
        if copy {
            let output = self.out.join("sapd-host");
            copy_artifact(&built, &output)?;
            println!("sapd-build: host sapd: {}", output.display());
            Ok(output)
        } else {
            Ok(built)
        }
    }

    fn ios_binary(&self, jobs: usize) -> Result<PathBuf> {
        job::step("sapd iOS compile");
        let ios = IosEnv::load(self.root)?;
        let unicorn = self.ios_unicorn(jobs)?;
        let installed = output_checked(
            Command::new("rustup").args(["target", "list", "--installed"]),
            "list installed Rust targets",
        )?;
        if !String::from_utf8_lossy(&installed.stdout).lines().any(|line| line.trim() == "aarch64-apple-ios") {
            checked(
                Command::new("rustup").args(["target", "add", "aarch64-apple-ios"]),
                "install aarch64-apple-ios Rust target",
            )?;
        }
        let wrappers = self.root.join("out/unicorn/ios-bin");
        let mut cargo = Command::new("cargo");
        cargo
            .current_dir(self.root)
            .env("CC_aarch64_apple_ios", wrappers.join("clang"))
            .env("CARGO_TARGET_AARCH64_APPLE_IOS_LINKER", wrappers.join("clang"))
            .env("SAPD_UNICORN_LIB", unicorn)
            .env("CARGO_BUILD_JOBS", jobs.to_string())
            .args(["build", "--release", "--target", "aarch64-apple-ios", "--manifest-path"])
            .arg(self.root.join("tools/sapd/Cargo.toml"))
            .arg("--jobs")
            .arg(jobs.to_string());
        ios.apply(&mut cargo);
        if ios.host != "Darwin" {
            cargo
                .env("SDKROOT", &ios.sdk)
                .env("IPHONEOS_DEPLOYMENT_TARGET", std::env::var("UNICORN_IOS_MIN").unwrap_or_else(|_| "16.5".into()));
        }
        checked(&mut cargo, "build iOS sapd")?;
        let built = self.root.join("tools/sapd/target/aarch64-apple-ios/release/sapd");
        if let Some(ldid) = find_ldid(&ios) {
            checked(
                Command::new(ldid)
                    .arg(format!("-S{}", self.root.join("tools/sapd/sapd-ent.plist").display()))
                    .arg(&built),
                "sign iOS sapd",
            )?;
            println!("sapd-build: sapd-ios signed with tools/sapd/sapd-ent.plist");
        } else {
            eprintln!("sapd-build: warning: ldid missing — sapd-ios left unsigned");
        }
        let output = self.out.join("sapd-ios");
        copy_artifact(&built, &output)?;
        println!("sapd-build: sapd-ios: {}", output.display());
        Ok(output)
    }

    fn assets(&self, binary: &Path) -> Result<PathBuf> {
        job::step("sapd verified assets");
        let home = self.out.join("sapd-home");
        checked(Command::new(binary).arg("assets").arg("fetch").arg(&home), "fetch and verify sapd Apple assets")?;
        let cache = home.join("Library/Caches/ipatool/sap/apple-assets-v2");
        for name in ["CoreFP", "CommerceKit", "CommerceCore", "CoreFP.icxs"] {
            if !cache.join(name).is_file() {
                return Err(format!("sapd-build: verified asset cache lacks {} ({})", name, cache.display()).into());
            }
        }
        println!("sapd-build: verified assets: {}", cache.display());
        Ok(cache)
    }

    fn inject(&self, jobs: usize) -> Result<()> {
        job::step("sapd optional injection");
        let ios = IosEnv::load(self.root)?;
        require_tool("curl")?;
        let ldid = find_ldid(&ios).ok_or(
            "sapd-build: ldid missing: the default inject dylibs must be signed; install it in PATH or the iOS cctools directory, or select components without inject",
        )?;
        let work = self.out.join("inject-src");
        if work.exists() {
            fs::remove_dir_all(&work)?;
        }
        fs::create_dir_all(&work)?;
        fs::create_dir_all(self.out.join("lib"))?;
        let base = format!(
            "https://raw.githubusercontent.com/oosexgang/hakios-xnu-kernel/{}/components/apple-id/src",
            self.inject_commit
        );
        let pool = rayon::ThreadPoolBuilder::new().num_threads(jobs).build()?;
        let required = ["inject_mescal.m", "inject_store.c"];
        pool.install(|| {
            required
                .par_iter()
                .try_for_each(|name| -> Result<()> { download(&format!("{base}/{name}"), &work.join(name)) })
        })?;
        let optional = work.join("absinthe_bag.h");
        let _ = Command::new("curl")
            .args(["-fsSL", "--retry", "3"])
            .arg(format!("{base}/absinthe_bag.h"))
            .arg("-o")
            .arg(&optional)
            .status();

        let mescal_src = work.join("inject_mescal.m");
        stage_mescal_source(&mescal_src)?;

        let mescal = work.join("libhakios-mescal.dylib");
        let store = work.join("libhakios-store.dylib");

        struct DylibSpec<'b> {
            source: PathBuf,
            output: &'b Path,
            objc_arc: bool,
            frameworks: &'b [&'b str],
        }
        let compile = [
            DylibSpec { source: mescal_src, output: &mescal, objc_arc: true, frameworks: &["Foundation"] },
            DylibSpec {
                source: work.join("inject_store.c"),
                output: &store,
                objc_arc: false,
                frameworks: &["Foundation", "CoreFoundation"],
            },
        ];
        pool.install(|| {
            compile.par_iter().try_for_each(|spec| -> Result<()> {
                let mut clang = Command::new(self.root.join("scripts/ios/ios-clang"));
                clang.arg("-dynamiclib");
                if spec.objc_arc {
                    clang.arg("-fobjc-arc");
                }
                for fw in spec.frameworks {
                    clang.arg("-framework").arg(fw);
                }
                clang.arg(&spec.source).arg("-o").arg(spec.output);
                ios.apply(&mut clang);
                checked(&mut clang, "compile sapd injection dylib")
            })
        })?;
        for library in [&mescal, &store] {
            checked(Command::new(&ldid).arg("-S").arg(library), "sign sapd injection dylib")?;
            copy_artifact(library, &self.out.join("lib").join(library.file_name().unwrap()))?;
        }
        let compat_dir = build_compat_with_jobs(self.root, Some(work.join("compat")), jobs)?;
        for name in oneios_ios::addon::COMPAT_DYLIBS.into_iter().chain([oneios_ios::addon::FAIRPLAY_COMPAT_DYLIB]) {
            copy_artifact(&compat_dir.join(name), &self.out.join("lib").join(name))?;
        }
        println!(
            "sapd-build: inject dylibs (hakios {} + fairplay_serve.c + compat shims): {}",
            self.inject_commit,
            self.out.join("lib").display()
        );
        Ok(())
    }
}

struct CompatSpec {
    source: &'static str,
    dylib: &'static str,
    identifier: &'static str,
    frameworks: &'static [&'static str],
    /// Extra `-l` libraries (e.g. `z` for the libmescal-ported download path's raw-deflate inflate).
    libraries: &'static [&'static str],
    needs_mobile_gestalt: bool,
}

const COMPAT_SPECS: [CompatSpec; 4] = [
    CompatSpec {
        source: "OneiOSAppleID.mm",
        dylib: "liboneios-appleid.dylib",
        identifier: "org.oneios.compat.appleid",
        frameworks: &["CoreFoundation", "Foundation", "Security"],
        libraries: &["z"],
        needs_mobile_gestalt: false,
    },
    CompatSpec {
        source: "OneiOSActivation.mm",
        dylib: "liboneios-activation.dylib",
        identifier: "org.oneios.compat.activation",
        frameworks: &["CoreFoundation", "Foundation"],
        libraries: &[],
        needs_mobile_gestalt: true,
    },
    CompatSpec {
        source: "OneiOSLocation.mm",
        dylib: "liboneios-location.dylib",
        identifier: "org.oneios.compat.location",
        frameworks: &["Foundation"],
        libraries: &[],
        needs_mobile_gestalt: false,
    },
    CompatSpec {
        source: "../fairplay_serve.c",
        dylib: oneios_ios::addon::FAIRPLAY_COMPAT_DYLIB,
        identifier: "org.oneios.compat.fairplay",
        frameworks: &["CoreFoundation", "IOKit"],
        libraries: &[],
        needs_mobile_gestalt: false,
    },
];

/// Compile and sign the three in-tree compatibility shims and FairPlay companion into `out`
/// (default: `out/compat`). Uses OneiOS's built-in Rust signer (`oneios_ios::sign::sign`,
/// falling back to `ldid -S` only if `codesign_allocate` is absent) and verifies every output
/// via `oneios_tweaks::macho::describe`.
pub fn build_compat(root: &Path, out: Option<PathBuf>) -> Result<PathBuf> {
    build_compat_with_jobs(root, out, build_jobs())
}

fn build_compat_with_jobs(root: &Path, out: Option<PathBuf>, jobs: usize) -> Result<PathBuf> {
    job::step("compat compile and sign");
    let ios = IosEnv::load(root)?;
    let expected_arch = if ios.target.starts_with("arm64e-") {
        "arm64e"
    } else if ios.target.starts_with("arm64-") {
        "arm64"
    } else {
        return Err(format!("compat: {}: not an arm64 or arm64e iOS target", ios.target).into());
    };
    let out = out.unwrap_or_else(|| root.join("out/compat"));
    fs::create_dir_all(&out)?;
    let out = out.canonicalize()?;

    let compat_dir = root.join("tools/sapd/compat");
    for spec in COMPAT_SPECS {
        let src = compat_dir.join(spec.source);
        if !src.is_file() {
            return Err(format!("compat: missing {}", src.display()).into());
        }
    }

    // If neither out/ios27-tbd nor the SDK carries libMobileGestalt.tbd, emit a minimal TBD v4
    // stub for /usr/lib/libMobileGestalt.dylib so OneiOSActivation.mm links with a proper
    // two-level namespace binding (never -undefined dynamic_lookup).
    let mg_stub_dir = if ios.tbd.join("usr/lib/libMobileGestalt.tbd").is_file()
        || ios.sdk.join("usr/lib/libMobileGestalt.tbd").is_file()
    {
        None
    } else {
        let stub_dir = out.join(format!(".tbd-stubs-{}", std::process::id()));
        fs::create_dir_all(&stub_dir)?;
        fs::write(stub_dir.join("libMobileGestalt.tbd"), MOBILE_GESTALT_TBD)?;
        Some(stub_dir)
    };
    let _cleanup = mg_stub_dir.as_ref().map(|d| job::temp(d.clone()));

    let pool = rayon::ThreadPoolBuilder::new().num_threads(jobs.max(1)).build()?;
    pool.install(|| {
        COMPAT_SPECS.par_iter().try_for_each(|spec| -> Result<()> {
            let output = out.join(spec.dylib);
            let objc = spec.source.ends_with(".mm");
            let mut clang =
                Command::new(root.join(if objc { "scripts/ios/ios-clang++" } else { "scripts/ios/ios-clang" }));
            clang.args(["-dynamiclib", "-O2", "-Wl,-not_for_dyld_shared_cache"]);
            if objc {
                clang.args(["-Wall", "-Wextra", "-Werror", "-fobjc-arc"]);
            }
            clang
                .arg("-install_name")
                .arg(format!("/System/Library/Extensions/{}", spec.dylib))
                .arg("-I")
                .arg(&compat_dir);
            for fw in spec.frameworks {
                clang.arg("-framework").arg(fw);
            }
            for lib in spec.libraries {
                clang.arg("-l").arg(lib);
            }
            if spec.needs_mobile_gestalt {
                if let Some(lib_dir) = mg_stub_dir.as_deref() {
                    clang.arg("-L").arg(lib_dir);
                }
                clang.arg("-lMobileGestalt");
            }
            clang.arg(compat_dir.join(spec.source)).arg("-o").arg(&output);
            ios.apply(&mut clang);
            checked(&mut clang, &format!("compile {}", spec.dylib))
        })
    })?;

    let allocator = find_codesign_allocate(root, &ios);
    let mut cdhash_lines = Vec::with_capacity(COMPAT_SPECS.len());
    for spec in COMPAT_SPECS {
        let output = out.join(spec.dylib);
        let data = fs::read(&output)?;
        let macho = oneios_ios::macho::MachO::parse(&data)?;
        if macho.arch() != expected_arch {
            return Err(format!(
                "compat: {} did not produce an {expected_arch} dylib (got {})",
                spec.dylib,
                macho.arch()
            )
            .into());
        }
        if let Some(alloc) = allocator.as_deref() {
            let path_str = output
                .to_str()
                .ok_or_else(|| format!("compat: output path is not valid UTF-8: {}", output.display()))?;
            let signed = oneios_ios::sign::sign(path_str, spec.identifier, None, alloc)?;
            let line = signed.line();
            if !line.contains(&format!("{expected_arch} pages=4096")) {
                return Err(format!(
                    "compat: {} is not {expected_arch} with 4 KiB signature pages: {line}",
                    spec.dylib
                )
                .into());
            }
            println!("{line}");
            cdhash_lines.push(line);
        } else if let Some(ldid) = find_ldid(&ios) {
            checked(Command::new(&ldid).arg("-S").arg(&output), &format!("sign {} with ldid", spec.dylib))?;
        } else {
            return Err(
                "compat: neither codesign_allocate nor ldid found (run scripts/setup/ios-toolchain.sh --ld)".into()
            );
        }

        let signed_bytes = fs::read(&output)?;
        let slices = oneios_tweaks::macho::describe(&signed_bytes)
            .map_err(|e| format!("compat: {} failed Mach-O signature verification: {e}", output.display()))?;
        if slices.is_empty()
            || slices.iter().any(|slice| {
                slice.arch != expected_arch
                    || slice.cdhash.len() != 40
                    || (allocator.is_some() && slice.page_size != 4096)
            })
        {
            return Err(format!(
                "compat: {} must be a signed {expected_arch} Mach-O with a valid CDHash",
                output.display()
            )
            .into());
        }
        if allocator.is_none() {
            let s = &slices[0];
            let line = format!("{} {} pages={} {} {}", s.cdhash, s.arch, s.page_size, s.identifier, output.display());
            println!("{line}");
            cdhash_lines.push(line);
        }
    }
    fs::write(out.join("cdhashes.txt"), format!("{}\n", cdhash_lines.join("\n")))?;
    println!("compat: built {} signed shims and companions in {}", COMPAT_SPECS.len(), out.display());
    Ok(out)
}

fn find_codesign_allocate(root: &Path, ios: &IosEnv) -> Option<PathBuf> {
    if let Ok(path) = oneios_ios::sign::allocator(root) {
        return Some(path);
    }
    let from_cctools = ios.cctools.join("codesign_allocate");
    if oneios_ios::is_executable(&from_cctools) {
        return Some(from_cctools);
    }
    if let Some(ld) = std::env::var_os("IOS_LD").filter(|value| !value.is_empty()) {
        let from_ld = PathBuf::from(ld).with_file_name("codesign_allocate");
        if oneios_ios::is_executable(&from_ld) {
            return Some(from_ld);
        }
    }
    if cfg!(target_os = "macos") {
        if let Ok(result) = Command::new("xcrun").args(["--sdk", "iphoneos", "--find", "codesign_allocate"]).output() {
            if result.status.success() {
                let candidate = PathBuf::from(String::from_utf8_lossy(&result.stdout).trim());
                if oneios_ios::is_executable(&candidate) {
                    return Some(candidate);
                }
            }
        }
    }
    None
}

/// Minimal TBD v4 stub for `/usr/lib/libMobileGestalt.dylib` used only when neither `out/ios27-tbd`
/// nor the iPhoneOS SDK provides `usr/lib/libMobileGestalt.tbd`.
const MOBILE_GESTALT_TBD: &str = "\
--- !tapi-tbd
tbd-version:     4
targets:         [ arm64-ios, arm64e-ios ]
install-name:    '/usr/lib/libMobileGestalt.dylib'
exports:
  - targets:         [ arm64-ios, arm64e-ios ]
    symbols:         [ _MGCopyAnswer ]
...
";

/// Stage OneiOS compile-time fixes onto the fetched hakios `inject_mescal.m`:
/// 1. Mirror `say()` to `os_log` and cache `/dev/console` `EPERM`/`EACCES` so sandboxed apps
///    (Weather, App Store, Music) record `hakios: mescal:` in `ioslog.txt` without spamming
///    kernel sandbox denials on `/dev/console`.
/// 2. Use a dedicated ephemeral loopback `NSURLSession` (no proxy, no shared-session pool
///    contention or cookies) and make the promise-returning Mescal hooks
///    (`+[AMSMescal signaturePromiseFromData:type:bag:]` and `-[AMSMescalSession signData:bag:]`)
///    truly asynchronous via `AMSMutablePromise` (0 ms caller-thread blocking, eliminating
///    Weather's `runningboardd` `0x2182BAD2` watchdog kills and the 3x 60 s fallback cascade).
/// 3. Keep synchronous hooks (`signData:bag:error:`, `AMSMescalFairPlay signData:error:`) on
///    `pthread_mutex_t` + `pthread_cond_timedwait` (no Mach trap 38, denied by `Autobox` in
///    `com.apple.weatherkit.authservice`) with a bounded 20 s timeout and direct error return
///    instead of cascading into broken in-process FairPlay SAP crypto.
/// 4. Fix `new_fp_initType` / `old_fp_initType` (`-[AMSMescalFairPlay initWithMescalType:logKey:error:]`):
///    `mescalType` is an `NSInteger` (typically 1), not `id`, and `-init...` under `-fobjc-arc`
///    requires `ns_consumed` + `ns_returns_retained`.
/// 5. Hook `AppleMediaServices` from `pat_image_added` too if a process loads AMS after the constructor.
fn stage_mescal_source(path: &Path) -> Result<()> {
    let mut text = fs::read_to_string(path)?;
    let include_target = "#include <unistd.h>";
    if !text.contains(include_target) {
        return Err("sapd-build: inject_mescal.m missing #include <unistd.h>".into());
    }
    text = text.replacen(
        include_target,
        "#include <errno.h>\n#include <os/log.h>\n#include <pthread.h>\n#include <sys/time.h>\n#include <unistd.h>",
        1,
    );
    let say_old = concat!(
        "\tfd = open(\"/dev/console\", O_WRONLY);\n",
        "\tif (fd >= 0) {\n",
        "\t\twrite(fd, line, (size_t)n);\n",
        "\t\tclose(fd);\n",
        "\t}\n",
        "\twrite(2, line, (size_t)n);\n",
        "}",
    );
    if !text.contains(say_old) {
        return Err("sapd-build: inject_mescal.m missing expected say() body".into());
    }
    let say_new = concat!(
        "\tstatic bool console_denied;\n",
        "\tif (!__atomic_load_n(&console_denied, __ATOMIC_RELAXED)) {\n",
        "\t\tfd = open(\"/dev/console\", O_WRONLY | O_NOCTTY);\n",
        "\t\tif (fd >= 0) {\n",
        "\t\t\twrite(fd, line, (size_t)n);\n",
        "\t\t\tclose(fd);\n",
        "\t\t} else if (errno == EPERM || errno == EACCES) {\n",
        "\t\t\t__atomic_store_n(&console_denied, true, __ATOMIC_RELAXED);\n",
        "\t\t}\n",
        "\t}\n",
        "\tos_log_with_type(OS_LOG_DEFAULT, OS_LOG_TYPE_DEFAULT, \"%{public}s\", line);\n",
        "\twrite(2, line, (size_t)n);\n",
        "}",
    );
    text = text.replacen(say_old, say_new, 1);

    // Replace synchronous shared-session sapd_sign() with a dedicated ephemeral loopback
    // NSURLSession, a truly async AMSMutablePromise helper for promise-returning AMS hooks,
    // and a bounded pthread_cond_timedwait (no Mach trap 38) helper for synchronous hooks.
    let sapd_sign_old = concat!(
        "static NSData *\n",
        "sapd_sign(NSData *data)\n",
        "{\n",
        "\tNSMutableURLRequest *request = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:@SAPD_URL]];\n",
        "\t__block NSData *signature = nil;\n",
        "\tdispatch_semaphore_t done = dispatch_semaphore_create(0);\n",
        "\n",
        "\trequest.HTTPMethod = @\"POST\";\n",
        "\trequest.HTTPBody = data;\n",
        "\t[request setValue:@\"application/octet-stream\" forHTTPHeaderField:@\"Content-Type\"];\n",
        "\t[[[NSURLSession sharedSession] dataTaskWithRequest:request\n",
        "\t    completionHandler:^(NSData *body, NSURLResponse *response, NSError *error) {\n",
        "\t\t    long status = [response isKindOfClass:[NSHTTPURLResponse class]] ? ((NSHTTPURLResponse *)response).statusCode : 0;\n",
        "\n",
        "\t\t    if (status == 200 && body.length > 0) {\n",
        "\t\t\t    signature = body;\n",
        "\t\t    }\n",
        "\t\t    dispatch_semaphore_signal(done);\n",
        "\t    }] resume];\n",
        "\tdispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC));\n",
        "\treturn signature;\n",
        "}",
    );
    if !text.contains(sapd_sign_old) {
        return Err("sapd-build: inject_mescal.m missing expected sapd_sign() body".into());
    }
    let sapd_sign_new = concat!(
        "@protocol OneiOSAMSPromise <NSObject>\n",
        "- (BOOL)finishWithResult:(id)result;\n",
        "- (BOOL)finishWithError:(NSError *)error;\n",
        "@end\n\n",
        "static NSURLSession *\n",
        "oneios_sapd_session(void)\n",
        "{\n",
        "\tstatic NSURLSession *session;\n",
        "\tstatic dispatch_once_t once;\n",
        "\tdispatch_once(&once, ^{\n",
        "\t\tNSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];\n",
        "\t\tcfg.connectionProxyDictionary = @{};\n",
        "\t\tcfg.URLCache = nil;\n",
        "\t\tcfg.HTTPCookieStorage = nil;\n",
        "\t\tcfg.HTTPMaximumConnectionsPerHost = 16;\n",
        "\t\tcfg.timeoutIntervalForRequest = 120.0;\n",
        "\t\tcfg.timeoutIntervalForResource = 120.0;\n",
        "\t\tsession = [NSURLSession sessionWithConfiguration:cfg];\n",
        "\t});\n",
        "\treturn session;\n",
        "}\n\n",
        "static NSError *\n",
        "oneios_sapd_error(long code, NSString *desc)\n",
        "{\n",
        "\treturn [NSError errorWithDomain:@\"OneiOSSapdErrorDomain\" code:code userInfo:@{\n",
        "\t\tNSLocalizedDescriptionKey: desc != nil ? desc : @\"sapd signing unavailable\"\n",
        "\t}];\n",
        "}\n\n",
        "static void\n",
        "sapd_sign_async(NSData *data, NSTimeInterval timeout, void (^completion)(NSData *sig, NSError *err))\n",
        "{\n",
        "\tNSMutableURLRequest *request = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:@SAPD_URL]];\n",
        "\trequest.HTTPMethod = @\"POST\";\n",
        "\trequest.timeoutInterval = timeout;\n",
        "\trequest.HTTPBody = [data copy];\n",
        "\t[request setValue:@\"application/octet-stream\" forHTTPHeaderField:@\"Content-Type\"];\n",
        "\t[[oneios_sapd_session() dataTaskWithRequest:request\n",
        "\t    completionHandler:^(NSData *body, NSURLResponse *response, NSError *error) {\n",
        "\t\t    long status = [response isKindOfClass:[NSHTTPURLResponse class]] ? ((NSHTTPURLResponse *)response).statusCode : 0;\n",
        "\t\t    if (status == 200 && body.length > 0) {\n",
        "\t\t\t    completion([body copy], nil);\n",
        "\t\t    } else {\n",
        "\t\t\t    NSError *err = error != nil ? error : oneios_sapd_error(status > 0 ? status : -1, @\"sapd returned no signature\");\n",
        "\t\t\t    completion(nil, err);\n",
        "\t\t    }\n",
        "\t    }] resume];\n",
        "}\n\n",
        "static id\n",
        "oneios_sapd_promise(NSData *data, const char *label)\n",
        "{\n",
        "\tClass cls = objc_getClass(\"AMSMutablePromise\");\n",
        "\tif (cls == Nil) {\n",
        "\t\tcls = objc_getClass(\"AMSPromise\");\n",
        "\t}\n",
        "\tif (cls == Nil) {\n",
        "\t\treturn nil;\n",
        "\t}\n",
        "\tid promise = [[cls alloc] init];\n",
        "\tif (promise == nil ||\n",
        "\t    ![promise respondsToSelector:@selector(finishWithResult:)] ||\n",
        "\t    ![promise respondsToSelector:@selector(finishWithError:)]) {\n",
        "\t\treturn nil;\n",
        "\t}\n",
        "\tNSUInteger len = data.length;\n",
        "\tsapd_sign_async(data, 120.0, ^(NSData *sig, NSError *err) {\n",
        "\t\tif (sig.length > 0) {\n",
        "\t\t\tsay(\"hakios: mescal: %s %lu bytes -> sapd %lu bytes, finished promise (async)\\n\",\n",
        "\t\t\t    label, (unsigned long)len, (unsigned long)sig.length);\n",
        "\t\t\t[(id<OneiOSAMSPromise>)promise finishWithResult:sig];\n",
        "\t\t} else {\n",
        "\t\t\tsay(\"hakios: mescal: %s %lu bytes -> sapd unavailable (code %ld), finished promise with error\\n\",\n",
        "\t\t\t    label, (unsigned long)len, (long)err.code);\n",
        "\t\t\t[(id<OneiOSAMSPromise>)promise finishWithError:err];\n",
        "\t\t}\n",
        "\t});\n",
        "\treturn promise;\n",
        "}\n\n",
        "typedef struct {\n",
        "\tpthread_mutex_t mu;\n",
        "\tpthread_cond_t cv;\n",
        "\tbool done;\n",
        "\tint refs;\n",
        "} oneios_sapd_wait_t;\n\n",
        "static void\n",
        "oneios_sapd_wait_release(oneios_sapd_wait_t *w)\n",
        "{\n",
        "\tbool destroy = false;\n",
        "\tpthread_mutex_lock(&w->mu);\n",
        "\tif (--w->refs == 0) {\n",
        "\t\tdestroy = true;\n",
        "\t}\n",
        "\tpthread_mutex_unlock(&w->mu);\n",
        "\tif (destroy) {\n",
        "\t\tpthread_cond_destroy(&w->cv);\n",
        "\t\tpthread_mutex_destroy(&w->mu);\n",
        "\t\tfree(w);\n",
        "\t}\n",
        "}\n\n",
        "static NSData *\n",
        "sapd_sign(NSData *data)\n",
        "{\n",
        "\t__block NSData *signature = nil;\n",
        "\toneios_sapd_wait_t *w = (oneios_sapd_wait_t *)calloc(1, sizeof(*w));\n",
        "\tif (w == NULL) {\n",
        "\t\treturn nil;\n",
        "\t}\n",
        "\tpthread_mutex_init(&w->mu, NULL);\n",
        "\tpthread_cond_init(&w->cv, NULL);\n",
        "\tw->refs = 2;\n",
        "\n",
        "\tsapd_sign_async(data, 20.0, ^(NSData *sig, NSError *err) {\n",
        "\t\t(void)err;\n",
        "\t\tpthread_mutex_lock(&w->mu);\n",
        "\t\tif (sig.length > 0) {\n",
        "\t\t\tsignature = sig;\n",
        "\t\t}\n",
        "\t\tw->done = true;\n",
        "\t\tpthread_cond_signal(&w->cv);\n",
        "\t\tpthread_mutex_unlock(&w->mu);\n",
        "\t\toneios_sapd_wait_release(w);\n",
        "\t});\n",
        "\tstruct timeval tv;\n",
        "\tgettimeofday(&tv, NULL);\n",
        "\tstruct timespec ts = { tv.tv_sec + 20, tv.tv_usec * 1000 };\n",
        "\tpthread_mutex_lock(&w->mu);\n",
        "\twhile (!w->done) {\n",
        "\t\tif (pthread_cond_timedwait(&w->cv, &w->mu, &ts) != 0) {\n",
        "\t\t\tbreak;\n",
        "\t\t}\n",
        "\t}\n",
        "\tNSData *out = signature;\n",
        "\tpthread_mutex_unlock(&w->mu);\n",
        "\toneios_sapd_wait_release(w);\n",
        "\treturn out;\n",
        "}",
    );
    text = text.replacen(sapd_sign_old, sapd_sign_new, 1);

    // Stop synchronous hooks from falling back into broken FairPlay SAP crypto (-42605)
    // and causing cascading timeouts when sapd is warming or offline.
    let sign_data_fallback_old = concat!(
        "\tsay(\"hakios: mescal: signData %lu bytes -> sapd gave nothing, falling back to the device\\n\",\n",
        "\t    (unsigned long)[data length]);\n",
        "\treturn old_signData(self, _cmd, data, bag, error);",
    );
    if !text.contains(sign_data_fallback_old) {
        return Err("sapd-build: inject_mescal.m missing new_signData fallback".into());
    }
    let sign_data_fallback_new = concat!(
        "\tif (![data isKindOfClass:[NSData class]] || [(NSData *)data length] == 0) {\n",
        "\t\treturn old_signData(self, _cmd, data, bag, error);\n",
        "\t}\n",
        "\tsay(\"hakios: mescal: signData %lu bytes -> sapd unavailable, returning error\\n\",\n",
        "\t    (unsigned long)[data length]);\n",
        "\tif (error != NULL) {\n",
        "\t\t*error = oneios_sapd_error(503, @\"sapd signing unavailable\");\n",
        "\t}\n",
        "\treturn nil;",
    );
    text = text.replacen(sign_data_fallback_old, sign_data_fallback_new, 1);

    let sig_from_data_old = concat!(
        "static id\n",
        "new_sig_from_data(id self, SEL _cmd, id data, NSInteger type, id bag)\n",
        "{\n",
        "\tNSData *signature = [data isKindOfClass:[NSData class]] ? sapd_sign(data) : nil;\n",
        "\tClass promiseCls = objc_getClass(\"AMSPromise\");\n",
        "\n",
        "\tif (signature.length > 0 && promiseCls != Nil) {\n",
        "\t\tid promise = ((id (*)(id, SEL, id))objc_msgSend)((id)promiseCls,\n",
        "\t\t    sel_registerName(\"promiseWithResult:\"), signature);\n",
        "\n",
        "\t\tsay(\"hakios: mescal: signaturePromiseFromData %lu bytes -> sapd %lu bytes, finished promise (no FairPlay)\\n\",\n",
        "\t\t    (unsigned long)[data length], (unsigned long)signature.length);\n",
        "\t\tif (promise != nil) {\n",
        "\t\t\treturn promise;\n",
        "\t\t}\n",
        "\t}\n",
        "\tsay(\"hakios: mescal: signaturePromiseFromData %lu bytes -> sapd gave nothing (or no AMSPromise), falling back\\n\",\n",
        "\t    (unsigned long)[data length]);\n",
        "\treturn old_sig_from_data(self, _cmd, data, type, bag);\n",
        "}",
    );
    if !text.contains(sig_from_data_old) {
        return Err("sapd-build: inject_mescal.m missing expected new_sig_from_data body".into());
    }
    let sig_from_data_new = concat!(
        "static id\n",
        "new_sig_from_data(id self, SEL _cmd, id data, NSInteger type, id bag)\n",
        "{\n",
        "\tif ([data isKindOfClass:[NSData class]] && [(NSData *)data length] > 0) {\n",
        "\t\tid promise = oneios_sapd_promise((NSData *)data, \"signaturePromiseFromData\");\n",
        "\t\tif (promise != nil) {\n",
        "\t\t\treturn promise;\n",
        "\t\t}\n",
        "\t}\n",
        "\tsay(\"hakios: mescal: signaturePromiseFromData %lu bytes -> fallback (no data or AMSMutablePromise)\\n\",\n",
        "\t    [data isKindOfClass:[NSData class]] ? (unsigned long)[(NSData *)data length] : 0UL);\n",
        "\treturn old_sig_from_data(self, _cmd, data, type, bag);\n",
        "}",
    );
    text = text.replacen(sig_from_data_old, sig_from_data_new, 1);

    let fp_sign_fallback_old = concat!(
        "\tsay(\"hakios: mescal: AMSMescalFairPlay signData %lu bytes -> sapd gave nothing, falling back to FairPlay\\n\",\n",
        "\t    (unsigned long)[data length]);\n",
        "\treturn old_fp_signData(self, _cmd, data, error);",
    );
    if !text.contains(fp_sign_fallback_old) {
        return Err("sapd-build: inject_mescal.m missing new_fp_signData fallback".into());
    }
    let fp_sign_fallback_new = concat!(
        "\tif (![data isKindOfClass:[NSData class]] || [(NSData *)data length] == 0) {\n",
        "\t\treturn old_fp_signData(self, _cmd, data, error);\n",
        "\t}\n",
        "\tsay(\"hakios: mescal: AMSMescalFairPlay signData %lu bytes -> sapd unavailable, returning error\\n\",\n",
        "\t    (unsigned long)[data length]);\n",
        "\tif (error != NULL) {\n",
        "\t\t*error = oneios_sapd_error(503, @\"sapd signing unavailable\");\n",
        "\t}\n",
        "\treturn nil;",
    );
    text = text.replacen(fp_sign_fallback_old, fp_sign_fallback_new, 1);

    let session_sign_old = concat!(
        "static id\n",
        "new_session_signData(id self, SEL _cmd, id data, id bag)\n",
        "{\n",
        "\tNSData *signature = [data isKindOfClass:[NSData class]] ? sapd_sign(data) : nil;\n",
        "\tClass promiseCls = objc_getClass(\"AMSPromise\");\n",
        "\n",
        "\tif (signature.length > 0 && promiseCls != Nil) {\n",
        "\t\t/* signData:bag: is async: it returns a Promise<Data>, and the caller sends it -thenWithBlock:.\n",
        "\t\t * Hand back a finished AMSPromise holding sapd's signature, not the raw bytes (that crashed with\n",
        "\t\t * -[OS_dispatch_data thenWithBlock:] unrecognized selector). */\n",
        "\t\tid promise = ((id (*)(id, SEL, id))objc_msgSend)((id)promiseCls,\n",
        "\t\t    sel_registerName(\"promiseWithResult:\"), signature);\n",
        "\n",
        "\t\tsay(\"hakios: mescal: -[AMSMescalSession signData:bag:] %lu bytes -> sapd %lu bytes, finished promise\\n\",\n",
        "\t\t    (unsigned long)[data length], (unsigned long)signature.length);\n",
        "\t\tif (promise != nil) {\n",
        "\t\t\treturn promise;\n",
        "\t\t}\n",
        "\t}\n",
        "\tsay(\"hakios: mescal: -[AMSMescalSession signData:bag:] %lu bytes -> sapd gave nothing, falling back\\n\",\n",
        "\t    (unsigned long)[data length]);\n",
        "\treturn old_session_signData(self, _cmd, data, bag);\n",
        "}",
    );
    if !text.contains(session_sign_old) {
        return Err("sapd-build: inject_mescal.m missing expected new_session_signData body".into());
    }
    let session_sign_new = concat!(
        "static id\n",
        "new_session_signData(id self, SEL _cmd, id data, id bag)\n",
        "{\n",
        "\tif ([data isKindOfClass:[NSData class]] && [(NSData *)data length] > 0) {\n",
        "\t\tid promise = oneios_sapd_promise((NSData *)data, \"-[AMSMescalSession signData:bag:]\");\n",
        "\t\tif (promise != nil) {\n",
        "\t\t\treturn promise;\n",
        "\t\t}\n",
        "\t}\n",
        "\tsay(\"hakios: mescal: -[AMSMescalSession signData:bag:] %lu bytes -> fallback (no data or AMSMutablePromise)\\n\",\n",
        "\t    [data isKindOfClass:[NSData class]] ? (unsigned long)[(NSData *)data length] : 0UL);\n",
        "\treturn old_session_signData(self, _cmd, data, bag);\n",
        "}",
    );
    text = text.replacen(session_sign_old, session_sign_new, 1);
    // Fix ARC in -[AMSMescalFairPlay initWithMescalType:logKey:error:]:
    // 1. Upstream declared `id type` instead of `NSInteger type` (retaining 0x1 -> SIGSEGV at 0x1).
    // 2. As a plain C function implementing an `-init...` method under ARC, it must carry
    //    `ns_consumed` on `self` and `ns_returns_retained` on the return value; otherwise ARC
    //    autoreleases the returned AMSMescalFairPlay (leaving Swift's caller with a dangling pointer
    //    that SIGSEGVs on `exchangeData:error:`) and double-releases `self`.
    let fp_init_decl_old = concat!(
        "static id (*old_fp_initType)(id, SEL, id, id, NSError **);\n\n",
        "static id\n",
        "new_fp_initType(id self, SEL _cmd, id type, id logKey, NSError **error)",
    );
    if !text.contains(fp_init_decl_old) {
        return Err("sapd-build: inject_mescal.m missing expected new_fp_initType signature".into());
    }
    let fp_init_decl_new = concat!(
        "typedef id (*oneios_fp_init_fn_t)(__attribute__((ns_consumed)) id, SEL, NSInteger, id, NSError **) __attribute__((ns_returns_retained));\n",
        "static oneios_fp_init_fn_t old_fp_initType;\n\n",
        "static id __attribute__((ns_returns_retained))\n",
        "new_fp_initType(__attribute__((ns_consumed)) id self, SEL _cmd, NSInteger type, id logKey, NSError **error)",
    );
    text = text.replacen(fp_init_decl_old, fp_init_decl_new, 1);
    let fp_init_cast_old = "old_fp_initType = (id (*)(id, SEL, id, id, NSError **))method_getImplementation(im);";
    if !text.contains(fp_init_cast_old) {
        return Err("sapd-build: inject_mescal.m missing expected old_fp_initType cast".into());
    }
    text = text.replacen(fp_init_cast_old, "old_fp_initType = (oneios_fp_init_fn_t)method_getImplementation(im);", 1);
    let pat_decl = "static void\npat_image_added(";
    if !text.contains(pat_decl) {
        return Err("sapd-build: inject_mescal.m missing pat_image_added".into());
    }
    text = text.replacen(pat_decl, "static void hakios_mescal_init(void);\n\nstatic void\npat_image_added(", 1);
    let pat_guard = "\tif (pat_hooked || header == NULL || header->magic != MH_MAGIC_64) {";
    if !text.contains(pat_guard) {
        return Err("sapd-build: inject_mescal.m missing pat_image_added guard".into());
    }
    text =
        text.replacen(pat_guard, "\tif ((pat_hooked && ours) || header == NULL || header->magic != MH_MAGIC_64) {", 1);
    let pat_check =
        "\tif (base != NULL && strcmp(base + 1, \"NetworkServiceProxy\") == 0) {\n\t\thook_pat_fetcher();\n\t}";
    if !text.contains(pat_check) {
        return Err("sapd-build: inject_mescal.m missing NetworkServiceProxy check".into());
    }
    text = text.replacen(
        pat_check,
        "\tif (!pat_hooked && base != NULL && strcmp(base + 1, \"NetworkServiceProxy\") == 0) {\n\t\thook_pat_fetcher();\n\t}\n\tif (!ours && base != NULL && strcmp(base + 1, \"AppleMediaServices\") == 0) {\n\t\thakios_mescal_init();\n\t}",
        1,
    );
    let end_register = "\t_dyld_register_func_for_add_image(pat_image_added);";
    if !text.contains(end_register) {
        return Err("sapd-build: inject_mescal.m missing pat_image_added registration".into());
    }
    text = text.replacen(
        end_register,
        "\tif (!image_cb_registered) {\n\t\timage_cb_registered = true;\n\t\t_dyld_register_func_for_add_image(pat_image_added);\n\t}",
        1,
    );
    let early_return = "\tif (!ours) {\n\t\treturn;\n\t}";
    if !text.contains(early_return) {
        return Err("sapd-build: inject_mescal.m missing early !ours return".into());
    }
    text = text.replacen(
        early_return,
        "\tstatic bool image_cb_registered;\n\tif (!ours) {\n\t\tif (!image_cb_registered) {\n\t\t\timage_cb_registered = true;\n\t\t\t_dyld_register_func_for_add_image(pat_image_added);\n\t\t}\n\t\treturn;\n\t}",
        1,
    );
    fs::write(path, text)?;
    Ok(())
}

/// The complete kit required by `build guest all`: host test/fetch binary, the
/// phone signer, verified assets, and injection + compat dylibs. Tests are not run.
pub fn full_kit(root: &Path, out: Option<PathBuf>) -> Result<PathBuf> {
    let options = Options {
        out,
        component: vec![Component::Host, Component::Ios, Component::Assets, Component::Inject],
        host: false,
        no_host: false,
        ios: false,
        inject: false,
        no_assets: false,
        unicorn_tarball: std::env::var_os("UNICORN_TARBALL").map(PathBuf::from),
        unicorn_src: std::env::var_os("UNICORN_SRC").map(PathBuf::from),
        hakios_inject_commit: std::env::var("HAKIOS_INJECT_COMMIT").unwrap_or_else(|_| "507298ae".into()),
    };
    build(root, &options)
}

pub fn build(root: &Path, options: &Options) -> Result<PathBuf> {
    let mut selected: BTreeSet<Component> = options.component.iter().copied().collect();
    if options.component.is_empty() {
        if !options.no_host {
            selected.insert(Component::Host);
        }
        if !options.no_assets {
            selected.insert(Component::Assets);
        }
    }
    if options.host {
        selected.insert(Component::Host);
    }
    if options.ios {
        selected.insert(Component::Ios);
    }
    if options.inject {
        selected.insert(Component::Inject);
    }
    if selected.is_empty() {
        return Err("sapd: select at least one of host, ios, assets or inject".into());
    }
    if options.no_host && options.host {
        return Err("sapd: --host and --no-host are mutually exclusive".into());
    }
    let out = options
        .out
        .clone()
        .or_else(|| std::env::var_os("OUT").map(PathBuf::from))
        .unwrap_or_else(|| root.join("out/sapd"));
    fs::create_dir_all(&out)?;
    let out = out.canonicalize()?;
    let build = SapdBuild {
        root,
        out,
        unicorn_src: options
            .unicorn_src
            .clone()
            .or_else(|| std::env::var_os("UNICORN_SRC").map(PathBuf::from))
            .unwrap_or_else(|| root.join("out/unicorn-src")),
        unicorn_tarball: options
            .unicorn_tarball
            .clone()
            .or_else(|| std::env::var_os("UNICORN_TARBALL").map(PathBuf::from)),
        inject_commit: &options.hakios_inject_commit,
    };
    let host_lane = selected.contains(&Component::Host) || selected.contains(&Component::Assets);
    let ios_lane = selected.contains(&Component::Ios);
    let inject_lane = selected.contains(&Component::Inject);
    let lanes = usize::from(host_lane) + usize::from(ios_lane) + usize::from(inject_lane);
    let total_jobs = build_jobs();
    eprintln!(
        "sapd-build: OUT={} JOBS={} host={} ios={} assets={} inject={}",
        build.out.display(),
        total_jobs,
        selected.contains(&Component::Host),
        ios_lane,
        selected.contains(&Component::Assets),
        inject_lane
    );
    let lane_jobs = |lane: usize| {
        let start = total_jobs * lane / lanes;
        let end = total_jobs * (lane + 1) / lanes;
        (end - start).max(1)
    };

    let host = || -> Result<Option<PathBuf>> {
        let jobs = lane_jobs(0);
        let binary = build.host_binary(selected.contains(&Component::Host), jobs)?;
        if selected.contains(&Component::Assets) {
            build.assets(&binary)?;
        }
        Ok(selected.contains(&Component::Host).then_some(binary))
    };
    let ios = || -> Result<()> {
        build.ios_binary(lane_jobs(usize::from(host_lane)))?;
        Ok(())
    };
    let inject = || -> Result<()> { build.inject(lane_jobs(usize::from(host_lane) + usize::from(ios_lane))) };

    match (host_lane, ios_lane, inject_lane) {
        (true, false, false) => {
            host()?;
        }
        (false, true, false) => ios()?,
        (false, false, true) => inject()?,
        (true, true, false) => run_lanes(|| host().map(|_| ()), ios)?,
        (true, false, true) => run_lanes(|| host().map(|_| ()), inject)?,
        (false, true, true) => run_lanes(ios, inject)?,
        (true, true, true) => {
            if total_jobs == 1 {
                host()?;
                ios()?;
                inject()?;
            } else {
                std::thread::scope(|scope| -> Result<()> {
                    let host_thread = scope.spawn(host);
                    let ios_thread = scope.spawn(ios);
                    let injected = inject();
                    let host_result = host_thread.join().map_err(|_| "sapd host lane panicked")?;
                    let ios_result = ios_thread.join().map_err(|_| "sapd iOS lane panicked")?;
                    host_result?;
                    ios_result?;
                    injected
                })?;
            }
        }
        (false, false, false) => unreachable!(),
    }

    println!("sapd-build: done.");
    if selected.contains(&Component::Host) {
        println!("  sapd-host      {}", build.out.join("sapd-host").display());
    }
    if selected.contains(&Component::Ios) {
        println!("  sapd-ios       {} (stage with 'image sapd-patch')", build.out.join("sapd-ios").display());
    }
    if selected.contains(&Component::Assets) {
        println!(
            "  assets         {}",
            build.out.join("sapd-home/Library/Caches/ipatool/sap/apple-assets-v2").display()
        );
    }
    if selected.contains(&Component::Inject) {
        println!("  inject         {}", build.out.join("lib").display());
    }
    println!("  FairPlay note: sapd signs storefront actions; it does not replace the FairPlayIOKit bridge.");
    Ok(build.out)
}

fn run_lanes<A, B>(a: A, b: B) -> Result<()>
where
    A: FnOnce() -> Result<()> + Send,
    B: FnOnce() -> Result<()> + Send,
{
    if build_jobs() == 1 {
        a()?;
        return b();
    }
    std::thread::scope(|scope| {
        let left = scope.spawn(a);
        let right = b();
        let left = left.join().map_err(|_| "parallel sapd compile panicked")?;
        left.and(right)
    })
}

fn require_tool(name: &str) -> Result<PathBuf> {
    find_tool(name).ok_or_else(|| format!("sapd-build: no {name} in PATH").into())
}

fn find_tool(name: &str) -> Option<PathBuf> {
    std::env::split_paths(&std::env::var_os("PATH")?)
        .map(|directory| directory.join(name))
        .find(|path| oneios_ios::is_executable(path))
}

fn find_ldid(ios: &IosEnv) -> Option<PathBuf> {
    find_tool("ldid").or_else(|| {
        let bundled = ios.cctools.join("ldid");
        oneios_ios::is_executable(&bundled).then_some(bundled)
    })
}

fn download(url: &str, output: &Path) -> Result<()> {
    require_tool("curl")?;
    if let Some(parent) = output.parent() {
        fs::create_dir_all(parent)?;
    }
    job::step("sapd download");
    checked(Command::new("curl").args(["-fL", "--retry", "3", url, "-o"]).arg(output), "download pinned sapd input")
}

fn verify_sha(path: &Path, expected: &str) -> Result<()> {
    let actual = oneios_common::sha256_hex(&fs::read(path)?);
    if actual != expected {
        return Err(
            format!("sapd-build: {} failed its SHA-256: expected {expected}, got {actual}", path.display()).into()
        );
    }
    Ok(())
}

fn symlink_relative(target: &str, link: &Path) -> Result<()> {
    use std::os::unix::fs::symlink;
    if fs::symlink_metadata(link).is_ok() {
        fs::remove_file(link)?;
    }
    symlink(target, link)?;
    Ok(())
}

fn copy_artifact(source: &Path, destination: &Path) -> Result<()> {
    if let Some(parent) = destination.parent() {
        fs::create_dir_all(parent)?;
    }
    fs::copy(source, destination)?;
    fs::set_permissions(destination, fs::metadata(source)?.permissions())?;
    Ok(())
}
