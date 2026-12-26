//! `oneios-tool image sapd-patch`: stage the opt-in storefront-signing service
//! (`sapd`, tools/sapd) into an already-built OneiOS image set, so that on the
//! iOS boot the App Store / Weather chain can put a real `X-Apple-ActionSignature`
//! on its requests (docs/sapd.md). Local materials only — the built sapd
//! (scripts/sapd/build.sh) lives in out/sapd; nothing of Apple's is committed.
//!
//! What it does (the OneiOS-native mapping of the hakios STOREFRONT wiring):
//! - `oneios-init` service files under the Data seed tree (`/private/var/oneios`):
//!   `services.d/sapd.conf` + `enabled/sapd` start `sapd-ios` at boot in the
//!   guest, outside launchd (the repo's own service manager, docs/userland.md);
//! - the sapd binary, its SAP asset cache (`sapd-home/Library/Caches/ipatool/sap`),
//!   and hakios's inject dylibs under the seed tree, so the store daemons load
//!   the Mescal signing library and sapd finds its assets read-only on flash;
//! - `store.conf` (the hakios STORE_CONF switches) for the store library;
//! - optionally the launchd compiled-cache edit (--os-root) that adds
//!   `EnvironmentVariables: DYLD_INSERT_LIBRARIES` to the store/AMS daemons;
//! - with `--addon OUT`, the same service plus the signed arm64e `oneios-init` manager as an NGPUADD2 boot addon for
//!   an existing Data store (hosted 0121). The manager defaults to `out/userland/helpers/oneios-init`;
//!   `--no-service-manager` is only for a store that already has one. `--merge EXISTING` replaces prior sapd entries
//!   and keeps Metal/camera and unrelated service files.
//!
//! A staged service is enabled by default. `--disable-sapd` stages its payload and configuration without
//! `enabled/sapd`; the addon boot path has the independent `oneios-service-addon=0` opt-out. The default image
//! without the sapd patch is unchanged, and no S24 Ultra hardware default is flipped.

use std::path::{Path, PathBuf};

use anyhow::{bail, Context, Result};
use oneios_ios::addon as boot_addon;

/// Files shipped under `out/sapd` by scripts/sapd/build.sh.
pub const SAPD_DAEMON: &str = "sapd-ios";
pub const SAPD_ASSETS_DIR: &str = "sapd-home/Library/Caches/ipatool/sap/apple-assets-v2";
pub const MESCAL_DYLIB: &str = "lib/libhakios-mescal.dylib";
pub const STORE_DYLIB: &str = "lib/libhakios-store.dylib";
pub const FAIRPLAY_DYLIB: &str = "lib/liboneios-fairplay.dylib";
pub const APPLEID_DYLIB: &str = "lib/liboneios-appleid.dylib";
pub const ACTIVATION_DYLIB: &str = "lib/liboneios-activation.dylib";
pub const LOCATION_DYLIB: &str = "lib/liboneios-location.dylib";
/// Addon paths mounted at `/System/Library/Extensions/` via hosted 0031 so Apple's Sandbox and System Policy
/// allow every sandboxed daemon and app to read and `file-map-executable` them (unlike `/private/var/oneios/`).
pub const MESCAL_ADDON_PATH: &str = "addons/libhakios-mescal.dylib";
pub const FAIRPLAY_ADDON_PATH: &str = "addons/liboneios-fairplay.dylib";
pub const APPLEID_ADDON_PATH: &str = "addons/liboneios-appleid.dylib";
pub const ACTIVATION_ADDON_PATH: &str = "addons/liboneios-activation.dylib";
pub const LOCATION_ADDON_PATH: &str = "addons/liboneios-location.dylib";
pub const MESCAL_GUEST_PATH: &str = "/System/Library/Extensions/libhakios-mescal.dylib";
pub const FAIRPLAY_GUEST_PATH: &str = "/System/Library/Extensions/liboneios-fairplay.dylib";
pub const APPLEID_GUEST_PATH: &str = "/System/Library/Extensions/liboneios-appleid.dylib";
pub const ACTIVATION_GUEST_PATH: &str = "/System/Library/Extensions/liboneios-activation.dylib";
pub const LOCATION_GUEST_PATH: &str = "/System/Library/Extensions/liboneios-location.dylib";
/// The four pinned Apple files the cache directory must hold (validated by the
/// build; the stage only checks presence + non-zero size).
pub const ASSET_NAMES: [&str; 4] = ["CommerceKit", "CommerceCore", "CoreFP", "CoreFP.icxs"];

/// The store/AMS daemons whose launchd job gets the Mescal library, when the
/// launchd-cache edit is enabled (the hakios STORE_PROCS default, plus the
/// daemons the Today/Weather/catalog chain uses).
pub const DEFAULT_PROCS: [&str; 8] = [
    "appstored",
    "amsaccountsd",
    "accountsd",
    "itunesstored",
    "itunescloudd",
    "jetpackassetd",
    "com.apple.weatherd",
    "weatherservicesd",
];

const DEFAULT_SET: &str = "out/image/24B156";
const DEFAULT_SAPD_DIR: &str = "out/sapd";
const DEFAULT_SERVICE_MANAGER: &str = "out/userland/helpers/oneios-init";
const SAPD_SERVICE_CONF: &[u8] = b"# sapd: the App Store / Weather action-signature service (docs/sapd.md)\n\
arg=/private/var/oneios/sapd/sapd-ios\n\
keepalive=1\n\
throttle=5\n\
bootstrap=1\n";
const OSLOG_SERVICE_CONF: &[u8] =
    b"# oneios-oslog: live iOS os_log streamer over /dev/oneios-oslog -> session/ioslog.log\n\
arg=/private/var/oneios/bin/oneios-oslog\n\
keepalive=1\n\
throttle=5\n\
bootstrap=1\n";

struct Opts {
    set: PathBuf,
    sapd_dir: PathBuf,
    seed_tree: Option<PathBuf>,
    overlay: Option<PathBuf>,
    os_root: Option<PathBuf>,
    procs: Vec<String>,
    store_conf: Option<String>,
    no_launchd: bool,
    /// Write a boot addon for an existing Data store (hosted 0121), without replacing data.seed.
    addon: Option<PathBuf>,
    /// Keep the Metal/camera and unrelated service files of this existing addon.
    merge: Option<PathBuf>,
    /// The signed arm64e manager to union over oneios/bin, or None for a store that already has one.
    service_manager: Option<PathBuf>,
    /// Stage the payload but no enabled/sapd marker (the service is enabled by default otherwise).
    disable_sapd: bool,
}

fn usage() {
    eprintln!(
        "usage: oneios-tool image sapd-patch [SET|--set SET] [--sapd-dir DIR] [--seed-tree D]\n\
                [--overlay O] [--os-root R] [--procs \"a b c\"] [--store-conf \"K=V;K=V\"] [--no-launchd]\n\
                [--addon OUT [--merge EXISTING] [--service-manager FILE|--no-service-manager]] [--disable-sapd]"
    );
}

fn parse(args: &[String]) -> Option<Opts> {
    let mut o = Opts {
        set: PathBuf::from(DEFAULT_SET),
        sapd_dir: PathBuf::from(DEFAULT_SAPD_DIR),
        seed_tree: None,
        overlay: None,
        os_root: None,
        procs: DEFAULT_PROCS.iter().map(|s| s.to_string()).collect(),
        store_conf: None,
        no_launchd: false,
        addon: None,
        merge: None,
        service_manager: Some(PathBuf::from(DEFAULT_SERVICE_MANAGER)),
        disable_sapd: false,
    };
    let mut i = 0;
    while i < args.len() {
        match args[i].as_str() {
            "--help" | "-h" => return None,
            "--set" => {
                o.set = PathBuf::from(args.get(i + 1)?);
                i += 2;
            }
            "--sapd-dir" => {
                o.sapd_dir = PathBuf::from(args.get(i + 1)?);
                i += 2;
            }
            "--seed-tree" => {
                o.seed_tree = Some(PathBuf::from(args.get(i + 1)?));
                i += 2;
            }
            "--overlay" => {
                o.overlay = Some(PathBuf::from(args.get(i + 1)?));
                i += 2;
            }
            "--os-root" => {
                o.os_root = Some(PathBuf::from(args.get(i + 1)?));
                i += 2;
            }
            "--procs" => {
                o.procs = args.get(i + 1)?.split_whitespace().map(|s| s.to_string()).collect();
                i += 2;
            }
            "--store-conf" => {
                o.store_conf = Some(args.get(i + 1)?.to_string());
                i += 2;
            }
            "--no-launchd" => {
                o.no_launchd = true;
                i += 1;
            }
            "--addon" => {
                o.addon = Some(PathBuf::from(args.get(i + 1)?));
                i += 2;
            }
            "--merge" => {
                o.merge = Some(PathBuf::from(args.get(i + 1)?));
                i += 2;
            }
            "--service-manager" => {
                o.service_manager = Some(PathBuf::from(args.get(i + 1)?));
                i += 2;
            }
            "--no-service-manager" => {
                o.service_manager = None;
                i += 1;
            }
            "--disable-sapd" => {
                o.disable_sapd = true;
                i += 1;
            }
            a if a.starts_with('-') => return None,
            _ => {
                o.set = PathBuf::from(args[i].clone());
                i += 1;
            }
        }
    }
    Some(o)
}

fn copy_file(src: &Path, dest: &Path) -> Result<()> {
    if let Some(parent) = dest.parent() {
        std::fs::create_dir_all(parent).with_context(|| format!("{}", parent.display()))?;
    }
    std::fs::copy(src, dest).with_context(|| format!("copy {} -> {}", src.display(), dest.display()))?;
    Ok(())
}

fn write_bytes(dest: &Path, data: &[u8]) -> Result<()> {
    if let Some(parent) = dest.parent() {
        std::fs::create_dir_all(parent).with_context(|| format!("{}", parent.display()))?;
    }
    std::fs::write(dest, data).with_context(|| format!("write {}", dest.display()))?;
    Ok(())
}

/// Reject a partial phone kit before modifying the guest image. The asset builder verifies the
/// pinned hashes; this preflight checks that each cache file is present and nonempty.
pub fn verify_materials(sapd_dir: &Path) -> Result<()> {
    for name in
        [SAPD_DAEMON, MESCAL_DYLIB, STORE_DYLIB, FAIRPLAY_DYLIB, APPLEID_DYLIB, ACTIVATION_DYLIB, LOCATION_DYLIB]
    {
        let path = sapd_dir.join(name);
        let bytes = std::fs::read(&path).with_context(|| format!("SAPD required file missing: {}", path.display()))?;
        let slices = oneios_tweaks::macho::describe(&bytes)
            .map_err(|e| anyhow::anyhow!("SAPD file is not a signed Mach-O: {}: {e}", path.display()))?;
        if slices.is_empty()
            || slices
                .iter()
                .any(|s| !matches!(s.arch.as_str(), "arm64" | "arm64e") || s.platform.as_deref() != Some("ios"))
        {
            bail!("SAPD file must be signed for arm64 or arm64e iOS: {}", path.display());
        }
    }

    let assets = sapd_dir.join(SAPD_ASSETS_DIR);
    for name in ASSET_NAMES {
        let f = assets.join(name);
        let meta = std::fs::metadata(&f).with_context(|| format!("missing Apple asset {} at {}", name, f.display()))?;
        if !meta.is_file() || meta.len() == 0 {
            bail!("SAPD asset is empty or is not a file: {}", f.display());
        }
    }
    eprintln!("oneios-tool sapd-patch: verified required iOS kit files are present");
    Ok(())
}

/// Stage the sapd files into a Data seed tree (the guest's /private/var/oneios).
fn stage_seed_tree(tree: &Path, sapd_dir: &Path, store_conf: Option<&str>, enabled: bool) -> Result<()> {
    // Phone binary (never the host executable) and cache.
    let daemon_src = sapd_dir.join(SAPD_DAEMON);
    copy_file(&daemon_src, &tree.join("oneios/sapd/sapd-ios"))?;
    for name in ASSET_NAMES {
        copy_file(
            &sapd_dir.join(SAPD_ASSETS_DIR).join(name),
            &tree.join("oneios/sapd").join(SAPD_ASSETS_DIR).join(name),
        )?;
    }
    // inject dylibs (optional: the build needs the iOS SDK + ldid)
    for (src, dest) in [
        (&sapd_dir.join(MESCAL_DYLIB), "oneios/sapd/lib/libhakios-mescal.dylib"),
        (&sapd_dir.join(STORE_DYLIB), "oneios/sapd/lib/libhakios-store.dylib"),
        (&sapd_dir.join(FAIRPLAY_DYLIB), "oneios/sapd/lib/liboneios-fairplay.dylib"),
        (&sapd_dir.join(APPLEID_DYLIB), "oneios/sapd/lib/liboneios-appleid.dylib"),
        (&sapd_dir.join(ACTIVATION_DYLIB), "oneios/sapd/lib/liboneios-activation.dylib"),
        (&sapd_dir.join(LOCATION_DYLIB), "oneios/sapd/lib/liboneios-location.dylib"),
    ] {
        if src.is_file() {
            copy_file(src, &tree.join(dest))?;
        }
    }
    // the oneios-init service
    write_bytes(&tree.join("oneios/services.d/sapd.conf"), SAPD_SERVICE_CONF)?;
    if enabled {
        write_bytes(&tree.join("oneios/enabled/sapd"), b"")?;
    } else {
        let marker = tree.join("oneios/enabled/sapd");
        if marker.exists() {
            std::fs::remove_file(&marker).with_context(|| format!("remove {}", marker.display()))?;
        }
    }
    // the store library's switches (hakios STORE_CONF)
    if let Some(conf) = store_conf {
        let mut text = String::new();
        for kv in conf.split(';') {
            if !kv.trim().is_empty() {
                text.push_str(kv.trim());
                text.push('\n');
            }
        }
        write_bytes(&tree.join("oneios/sapd/store.conf"), text.as_bytes())?;
    }
    Ok(())
}

/// The service addon's files in memory. Paths are exactly the seed layout, so 0121 can show them over the four
/// OneiOS-owned directories without changing the service configuration or any Apple file.
fn service_files(
    sapd_dir: &Path,
    service_manager: Option<&Path>,
    store_conf: Option<&str>,
    enabled: bool,
) -> Result<Vec<boot_addon::AddonFile>> {
    fn push(files: &mut Vec<boot_addon::AddonFile>, source: &Path, name: String, mode: u32) -> Result<()> {
        let data = std::fs::read(source).with_context(|| source.display().to_string())?;
        boot_addon::validate_service_data(&name, mode, &data)?;
        files.push((name, mode, data));
        Ok(())
    }
    let mut files = Vec::new();
    if let Some(manager) = service_manager {
        if !manager.is_file() {
            bail!(
                "service manager {} is missing; build it with `oneios-tool build helpers core out/userland/helpers`, or pass --no-service-manager only when the Data store already has /private/var/oneios/bin/oneios-init",
                manager.display()
            );
        }
        push(&mut files, manager, boot_addon::SERVICE_MANAGER.into(), 0o755)
            .with_context(|| format!("service manager {}", manager.display()))?;
        let oslog_bin = manager.with_file_name("oneios-oslog");
        if oslog_bin.is_file() {
            push(&mut files, &oslog_bin, boot_addon::SERVICE_OSLOG.into(), 0o755)
                .with_context(|| format!("live oslog helper {}", oslog_bin.display()))?;
            files.push(("oneios/services.d/oslog.conf".into(), 0o644, OSLOG_SERVICE_CONF.to_vec()));
            files.push(("oneios/enabled/oslog".into(), 0o644, Vec::new()));
        }
    }
    let daemon = sapd_dir.join(SAPD_DAEMON);
    push(&mut files, &daemon, "oneios/sapd/sapd-ios".into(), 0o755)?;
    for name in ASSET_NAMES {
        push(
            &mut files,
            &sapd_dir.join(SAPD_ASSETS_DIR).join(name),
            format!("oneios/sapd/{SAPD_ASSETS_DIR}/{name}"),
            0o644,
        )?;
    }
    for (source, dest) in [
        (sapd_dir.join(MESCAL_DYLIB), "oneios/sapd/lib/libhakios-mescal.dylib"),
        (sapd_dir.join(STORE_DYLIB), "oneios/sapd/lib/libhakios-store.dylib"),
        (sapd_dir.join(FAIRPLAY_DYLIB), "oneios/sapd/lib/liboneios-fairplay.dylib"),
        (sapd_dir.join(APPLEID_DYLIB), "oneios/sapd/lib/liboneios-appleid.dylib"),
        (sapd_dir.join(ACTIVATION_DYLIB), "oneios/sapd/lib/liboneios-activation.dylib"),
        (sapd_dir.join(LOCATION_DYLIB), "oneios/sapd/lib/liboneios-location.dylib"),
    ] {
        if source.is_file() {
            push(&mut files, &source, dest.into(), 0o755)?;
        }
    }
    // Also place the active inject dylibs under addons/ so hosted 0031 union-mounts them at
    // /System/Library/Extensions/ (allowed by Sandbox + System Policy file-map-executable for all apps/daemons).
    for (source, dest) in [
        (sapd_dir.join(MESCAL_DYLIB), MESCAL_ADDON_PATH),
        (sapd_dir.join(FAIRPLAY_DYLIB), FAIRPLAY_ADDON_PATH),
        (sapd_dir.join(APPLEID_DYLIB), APPLEID_ADDON_PATH),
        (sapd_dir.join(ACTIVATION_DYLIB), ACTIVATION_ADDON_PATH),
        (sapd_dir.join(LOCATION_DYLIB), LOCATION_ADDON_PATH),
    ] {
        if source.is_file() {
            let data = std::fs::read(&source).with_context(|| source.display().to_string())?;
            boot_addon::validate_file(dest, 0o755, data.len() as u64)?;
            files.push((dest.into(), 0o755, data));
        }
    }
    files.push(("oneios/services.d/sapd.conf".into(), 0o644, SAPD_SERVICE_CONF.to_vec()));
    if enabled {
        files.push(("oneios/enabled/sapd".into(), 0o644, Vec::new()));
    }
    if let Some(conf) = store_conf {
        let mut text = String::new();
        for kv in conf.split(';') {
            if !kv.trim().is_empty() {
                text.push_str(kv.trim());
                text.push('\n');
            }
        }
        files.push(("oneios/sapd/store.conf".into(), 0o644, text.into_bytes()));
    }
    Ok(files)
}

fn is_sapd_entry(name: &str) -> bool {
    matches!(
        name,
        "oneios/services.d/sapd.conf"
            | "oneios/enabled/sapd"
            | MESCAL_ADDON_PATH
            | FAIRPLAY_ADDON_PATH
            | APPLEID_ADDON_PATH
            | ACTIVATION_ADDON_PATH
            | LOCATION_ADDON_PATH
    ) || name.starts_with("oneios/sapd/")
}

/// Build a service addon, optionally retaining every non-sapd file of an existing sidecar. Replacing only sapd's own
/// namespace makes updates safe for Metal, camera and unrelated OneiOS services. A newly supplied manager replaces an
/// older addon's manager; with no manager supplied, an existing addon manager is retained. `enabled = false` is the
/// explicit opt-out: the payload and configuration remain, but no enabled/sapd marker is emitted.
pub fn service_addon_files(
    sapd_dir: &Path,
    service_manager: Option<&Path>,
    store_conf: Option<&str>,
    enabled: bool,
    existing: Option<&[u8]>,
) -> Result<Vec<boot_addon::AddonFile>> {
    let replace_manager = service_manager.is_some();
    let replace_oslog = service_manager.is_some_and(|m| m.with_file_name("oneios-oslog").is_file());
    let mut files = if let Some(bytes) = existing {
        let old = boot_addon::read(bytes).context("existing boot addon")?;
        old.into_iter()
            .filter(|(name, _, _)| {
                !is_sapd_entry(name)
                    && !(replace_manager && name == boot_addon::SERVICE_MANAGER)
                    && !(replace_oslog
                        && matches!(
                            name.as_str(),
                            boot_addon::SERVICE_OSLOG | "oneios/services.d/oslog.conf" | "oneios/enabled/oslog"
                        ))
            })
            .collect()
    } else {
        Vec::new()
    };
    files.extend(service_files(sapd_dir, service_manager, store_conf, enabled)?);
    boot_addon::merge(&[], &files)
}

/// Edit the OS-volume launchd compiled cache so the store/AMS daemons load the
/// Mescal library (EnvironmentVariables: DYLD_INSERT_LIBRARIES). Skipped when
/// --no-launchd, or when the cache has no such labels.
fn edit_launchd_cache(os_root: &Path, procs: &[String]) -> Result<()> {
    let cache_path = os_root.join("System/Library/xpc/launchd.plist");
    let data = std::fs::read(&cache_path).with_context(|| format!("read {}", cache_path.display()))?;
    let mut cache = oneios_tweaks::plist::loads(&data).map_err(|e| anyhow::anyhow!("cache: {e}"))?;
    let lib = MESCAL_GUEST_PATH.to_string();

    let job_paths: Vec<String> = {
        let mut out = Vec::new();
        if let Some(daemons) = cache.get("LaunchDaemons") {
            for (path, job) in daemons.items() {
                if let Some(oneios_tweaks::plist::P::Str(label)) = job.get("Label") {
                    if procs.iter().any(|p| p == label || path.contains(&format!("/{p}.plist"))) {
                        out.push(path.clone());
                    }
                }
            }
        }
        out
    };

    if job_paths.is_empty() {
        eprintln!(
            "oneios-tool sapd-patch: launchd cache has none of --procs ({}) — env injection skipped",
            procs.join(" ")
        );
        return Ok(());
    }

    let mut changed = Vec::new();
    for path in &job_paths {
        let Some(job) = cache.get_mut("LaunchDaemons").and_then(|d| d.get_mut(path)) else { continue };
        let mut env = job.get("EnvironmentVariables").cloned().unwrap_or_else(oneios_tweaks::plist::P::dict);
        env.set("DYLD_INSERT_LIBRARIES", oneios_tweaks::plist::P::Str(lib.clone()));
        job.set("EnvironmentVariables", env);
        changed.push(path.clone());
    }
    if changed.is_empty() {
        return Ok(());
    }
    let out = oneios_tweaks::plist::dumps_binary(&cache).map_err(|e| anyhow::anyhow!("encode cache: {e}"))?;
    std::fs::write(&cache_path, &out).with_context(|| format!("write {}", cache_path.display()))?;
    eprintln!(
        "oneios-tool sapd-patch: added DYLD_INSERT_LIBRARIES to {} daemon jobs in the launchd cache",
        changed.len()
    );
    Ok(())
}

/// `oneios-tool image sapd-patch ARGS...`; returns the exit status.
pub fn main(args: &[String]) -> i32 {
    let Some(o) = parse(args) else {
        usage();
        return 2;
    };
    match run(&o) {
        Ok(()) => {
            println!("oneios-tool image sapd-patch: staged. When enabled, oneios-init starts sapd; see docs/sapd.md for the evidence lines.");
            0
        }
        Err(e) => {
            eprintln!("oneios-tool image sapd-patch: {e:#}");
            1
        }
    }
}

fn run(o: &Opts) -> Result<()> {
    let _ = &o.set; // the set folder is where build.sh's seed/overlay get written
    verify_materials(&o.sapd_dir)?;
    if o.merge.is_some() && o.addon.is_none() {
        bail!("--merge needs --addon OUT");
    }
    if o.addon.is_some() && o.os_root.is_some() && !o.no_launchd {
        bail!("the existing-Data addon path never edits Apple's launchd cache; pass --no-launchd (not --os-root)");
    }
    if let Some(output) = &o.addon {
        let existing =
            o.merge.as_ref().map(|path| std::fs::read(path).with_context(|| path.display().to_string())).transpose()?;
        let files = service_addon_files(
            &o.sapd_dir,
            o.service_manager.as_deref(),
            o.store_conf.as_deref(),
            !o.disable_sapd,
            existing.as_deref(),
        )?;
        let (blob, hashes) = boot_addon::write(output, &files)?;
        println!(
            "sapd addon: {}: {} files, {} bytes, {} CDHashes; enabled={}; service-manager={}; Metal/camera and unrelated service files kept={}",
            output.display(),
            files.len(),
            blob.len(),
            hashes.lines().count(),
            !o.disable_sapd,
            o.service_manager.is_some(),
            o.merge.is_some()
        );
        println!("sapd addon: stage it and its trust with: oneios-tool phone addon {}", output.display());
    }

    if let Some(tree) = &o.seed_tree {
        stage_seed_tree(tree, &o.sapd_dir, o.store_conf.as_deref(), !o.disable_sapd)
            .with_context(|| format!("stage into seed tree {}", tree.display()))?;
        eprintln!("oneios-tool sapd-patch: seed tree: /private/var/oneios staged (oneios-init service + sapd + cache + dylibs)");
    }
    if let Some(overlay) = &o.overlay {
        // A second copy under overlay/userland/sapd for the runtime to hand the
        // guest (fairplay's pattern); the seed tree is authoritative for oneios-init.
        let seed = overlay.join("userland/sapd");
        stage_seed_tree(&seed, &o.sapd_dir, o.store_conf.as_deref(), !o.disable_sapd)
            .with_context(|| format!("stage into overlay {}", overlay.display()))?;
        eprintln!("oneios-tool sapd-patch: overlay: overlay/userland/sapd staged");
    }
    if !o.no_launchd {
        if let Some(os_root) = &o.os_root {
            edit_launchd_cache(os_root, &o.procs)?;
        } else {
            eprintln!("oneios-tool sapd-patch: no --os-root: launchd env injection skipped (pass --os-root OR --no-launchd to silence)");
        }
    }
    Ok(())
}

#[cfg(test)]
mod tests;

/// `oneios-tool sapd kit-fetch`: the SAPD kit and Apple's four pinned SAP files into an empty folder on the phone
/// (docs/releases.md, "The SAPD kit").
pub mod kit;
#[cfg(test)]
mod kit_tests;
/// The phone's network and zstd for `kit`: oneios-image's transfer and the `ruzstd` decoder.
pub mod kit_transfer;
