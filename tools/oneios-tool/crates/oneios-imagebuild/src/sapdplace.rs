//! `oneios-tool image sapd-place --stage STAGE --out DIR --kit KITDIR`: the SAPD service add-on assembled on the
//! phone from a kit folder, for the app's root script to place -- the step `oneios-tool image sapd-patch --addon`
//! is for a set on a PC (docs/sapd.md).
//!
//! `KITDIR` is an `out/sapd`-shaped folder: `sapd-ios`, `sapd-home/Library/Caches/ipatool/sap/apple-assets-v2/
//! {CommerceKit,CommerceCore,CoreFP,CoreFP.icxs}`, `lib/libhakios-mescal.dylib`, `lib/libhakios-store.dylib`,
//! `lib/liboneios-fairplay.dylib`, `lib/liboneios-appleid.dylib`, `lib/liboneios-activation.dylib`,
//! `lib/liboneios-location.dylib`, and the signed arm64e service manager `oneios-init` (with `oneios-oslog` beside
//! it when the kit has one). Nothing is re-implemented here: the kit is verified by `oneios_sapd::verify_materials`,
//! and the service tree (`oneios/services.d/sapd.conf`, `oneios/enabled/sapd`, the payload under `oneios/sapd/`, the
//! manager under `oneios/bin/`) and an existing image sidecar's other members are built by
//! `oneios_sapd::service_addon_files`, the code `sapd-patch --addon [--merge]` runs.
//!
//! One thing is added to what that code packs: `addons/libhakios-store.dylib`. The Mescal library and the four
//! `liboneios-*` dylibs are already packed under `addons/`, where hosted 0031 mounts them at
//! `/System/Library/Extensions/` (Sandbox and System Policy let every daemon and app map them executable, unlike
//! `/private/var/oneios/`); the store library has to be there too for hosted 0124. An add-on that already carried
//! that path has it replaced, never doubled. Apple's four asset files stay in the service tree only: they are never
//! copied under `addons/`.
//!
//! What the service files are packed into matters as much as the files themselves: once the app places the add-on
//! as the set's `kernel.kc.gpuaddon`, that sidecar wins at boot over the runtime's add-on (runtime/xnuhost/src/
//! addon.rs, session/board.rs). So a set with a sidecar of its own is merged into that sidecar (as before), and a
//! set with none starts from the staged runtime's add-on for the set's build (`STAGE/runtime/kernel/<build>/
//! gpuaddon`, else `STAGE/runtime/kernel/gpuaddon`), which xnuhost would have taken: the placed add-on is then the
//! runtime's Metal plug-in, capture plug-in and unrelated services plus SAPD, instead of SAPD alone. A runtime
//! add-on whose plug-in bundles name another build than the set's is left out exactly as xnuhost leaves it out, and
//! the SAPD files are packed alone as before; one that cannot be read, is not a boot add-on or is over xnuhost's
//! 64 MiB limit is a fault. A path both the base and SAPD hold follows the merge's own rule: SAPD's file replaces
//! it, every other member of the base is kept as it is, and a path that would end up twice is refused rather than
//! one of the two picked.
//!
//! It writes **nothing outside `DIR`** (empty or absent): `DIR/kernel.kc.gpuaddon`, `DIR/owner-trust.json` (the
//! set's, with the add-on's CDHashes merged in) and `DIR/manifest.json` (the set's, with owner-trust.json's entry
//! updated), which the app's root script moves into `image/` as it does for `a56_gpu_place` and `addon-merge`. The
//! last line is the app's interface, exactly:
//!
//! ```text
//! @@SAPD placed: kernel.kc.gpuaddon SHA BYTES; owner-trust.json SHA; manifest.json SHA
//! @@SAPD none: WHY     (nothing to do: DIR left empty, exit 0)
//! @@SAPD error: WHY    (a fault: exit 1)
//! ```
//!
//! Exit: 0 placed (or `none`); 1 a refusal (a kit file missing, unsigned or not an iOS Mach-O; a set without
//! manifest.json or without a listed owner-trust.json; an add-on over xnuhost's 64 MiB limit; a staged runtime
//! add-on that cannot be read or is not a boot add-on; a read or write fault); 3 a wrong command line.

use crate::addonmerge;
use oneios_common::json::Value;
use oneios_ios::addon;
use std::path::Path;

/// The service manager the kit must carry (the signed arm64e `oneios-init` hosted 0121 unions over
/// `/private/var/oneios/bin`), and the live os_log streamer beside it when the kit has one.
pub const SERVICE_MANAGER: &str = "oneios-init";
pub const SERVICE_OSLOG: &str = "oneios-oslog";

/// Where the store library goes in the add-on: `/System/Library/Extensions/libhakios-store.dylib` in the guest
/// (hosted 0031's `addons/`), beside the Mescal library and the four `liboneios-*` dylibs.
pub const STORE_ADDON_PATH: &str = "addons/libhakios-store.dylib";

/// The staged runtime's boot add-on for this set, as xnuhost takes it when the set has no sidecar of its own
/// (runtime/xnuhost/src/addon.rs `runtime_addon`, session/board.rs): `runtime/kernel/<build>/gpuaddon` when the
/// runtime has one for the set's build, else `runtime/kernel/gpuaddon`. None when the runtime has neither, and None
/// too when one of its plug-in bundles is linked against another build than the set's: xnuhost leaves such an
/// add-on out, so the placing packs the SAPD files alone as it did before. Err when the add-on there cannot be read,
/// is not a boot add-on, or is over xnuhost's limit for a sidecar.
fn runtime_base(manifest: &Value, runtime: &Path) -> Result<Option<Vec<u8>>, String> {
    let build = manifest.get("build").and_then(Value::as_str).map(str::trim).filter(|b| !b.is_empty());
    let Some(path) = addonmerge::runtime_addon(runtime, build.unwrap_or_default()) else {
        return Ok(None);
    };
    let (blob, files) = addonmerge::read_addon(&path)?;
    if let Some(build) = build {
        for (_, target) in addonmerge::targets(&files) {
            if target.split_whitespace().nth(1) != Some(build) {
                return Ok(None);
            }
        }
    }
    Ok(Some(blob))
}

/// The placing for one staged set and kit: Ok(Err(why)) when there is nothing to do, Ok(Ok(placed)) with the three
/// new files, Err on a fault (the kit's own faults say which file). `runtime` is the stage's `runtime/` folder: the
/// add-on the set's own sidecar is missing is taken from there, the way xnuhost would take it.
pub fn for_set(set: &Path, runtime: &Path, kit: &Path) -> Result<Result<addonmerge::Placed, String>, String> {
    // The kit exactly as `sapd-patch` verifies it: every file present, a signed arm64 or arm64e iOS Mach-O, and the
    // four Apple asset files there and not empty.
    oneios_sapd::verify_materials(kit).map_err(|e| format!("{e:#}"))?;
    let manager = kit.join(SERVICE_MANAGER);
    if !manager.is_file() {
        return Err(format!(
            "{}: the kit has no signed arm64e {SERVICE_MANAGER} (the service manager)",
            manager.display()
        ));
    }
    let manifest = addonmerge::set_manifest(set)?;
    let side = addonmerge::sidecar(set)?;
    let existing: Vec<addon::AddonFile> = match &side {
        Some(bytes) => addon::read(bytes).map_err(|e| format!("{}: {e:#}", set.join(addonmerge::ADDON).display()))?,
        None => Vec::new(),
    };
    let before: Vec<&str> = existing.iter().map(|(name, _, _)| name.as_str()).collect();
    // What the service files are packed into: the set's own sidecar when it has one, else the staged runtime's
    // add-on for the set's build -- the add-on xnuhost takes at boot when the set has no sidecar, and the one the
    // placed sidecar would otherwise hide.
    let from_runtime = if side.is_none() { runtime_base(&manifest, runtime)? } else { None };
    let base = side.as_deref().or(from_runtime.as_deref());
    // The existing code builds the service tree, the enabled marker and the `addons/` dylibs, and keeps every member
    // of that base add-on that is not sapd's own (Metal, camera, unrelated OneiOS services).
    let mut files =
        oneios_sapd::service_addon_files(kit, Some(&manager), None, true, base).map_err(|e| format!("{e:#}"))?;
    // The store library under addons/ as well, replacing one an older add-on carried.
    let store = kit.join(oneios_sapd::STORE_DYLIB);
    let data = std::fs::read(&store).map_err(|e| format!("{}: {e}", store.display()))?;
    addon::validate_file(STORE_ADDON_PATH, 0o755, data.len() as u64)
        .map_err(|e| format!("{STORE_ADDON_PATH}: {e:#}"))?;
    let store_file: Vec<addon::AddonFile> = vec![(STORE_ADDON_PATH.to_string(), 0o755, data)];
    addon::replace(&mut files, &store_file, false);
    files.extend(store_file);
    let files = addon::merge(&[], &files).map_err(|e| format!("the SAPD add-on: {e:#}"))?;
    let hashes = addonmerge::hash_list(&files)?;
    let members = files.len();
    let added = files.iter().filter(|(name, _, _)| !before.contains(&name.as_str())).count();
    // The set's sidecar already holds exactly these members (path, mode and bytes; the order may differ, the
    // service's own files are rebuilt in the kit's order every time).
    let mut mine: Vec<&addon::AddonFile> = files.iter().collect();
    let mut theirs: Vec<&addon::AddonFile> = existing.iter().collect();
    mine.sort_by(|a, b| a.0.cmp(&b.0));
    theirs.sort_by(|a, b| a.0.cmp(&b.0));
    let same = side.is_some() && mine == theirs;
    let blob = addon::pack(&files).map_err(|e| format!("the SAPD add-on: {e:#}"))?;
    let placed = addonmerge::finish(set, manifest, blob, &hashes, members, added)?;
    if same && placed.new == 0 {
        let side_name = addonmerge::ADDON;
        return Ok(Err(format!(
            "the image set's {side_name} already holds this add-on, and owner-trust.json already lists its CDHashes"
        )));
    }
    Ok(Ok(placed))
}

/// What the placing put in the add-on: the line before the placed line.
pub fn counts_line(placed: &addonmerge::Placed) -> String {
    format!(
        "sapd-place: {} members, {} of them new in the set's {}; the add-on's {} CDHashes, {} of them new in \
         owner-trust.json",
        placed.members,
        placed.added,
        addonmerge::ADDON,
        placed.cdhashes,
        placed.new
    )
}

const USAGE: &str = "usage: oneios-tool image sapd-place --stage STAGE --out DIR --kit KITDIR
  the SAPD service add-on for the staged image set (STAGE/image), assembled from KITDIR (an out/sapd-shaped folder:
  sapd-ios, sapd-home/Library/Caches/ipatool/sap/apple-assets-v2/{CommerceKit,CommerceCore,CoreFP,CoreFP.icxs},
  lib/libhakios-{mescal,store}.dylib, lib/liboneios-{fairplay,appleid,activation,location}.dylib, and the signed
  arm64e oneios-init): merged into the set's own kernel.kc.gpuaddon when it has one, else into the staged runtime's
  add-on for the set's build (STAGE/runtime/kernel/<build>/gpuaddon, else STAGE/runtime/kernel/gpuaddon) so that the
  runtime's plug-ins keep reaching the guest; DIR/kernel.kc.gpuaddon, DIR/owner-trust.json (the set's, with the
  add-on's CDHashes) and DIR/manifest.json (owner-trust's entry updated), and the last line `@@SAPD placed: ...`;
  `@@SAPD none: WHY` (DIR left empty) when the set already holds it; `@@SAPD error: WHY` (exit 1) for a kit file that
  is missing, unsigned or not an iOS Mach-O, a set without manifest.json, a runtime add-on that cannot be read, or an
  add-on over 64 MiB. Reads only; writes only into DIR (an empty folder, or one not there yet).";

/// `oneios-tool image sapd-place --stage STAGE --out DIR --kit KITDIR` (the app's root script, beside
/// `a56_gpu_place` and `addon-merge`).
pub fn place_cmd(args: &[String]) -> i32 {
    let (mut stage, mut out, mut kit) = (None, None, None);
    let mut it = args.iter();
    while let Some(a) = it.next() {
        match a.as_str() {
            "--stage" => stage = it.next().cloned(),
            "--out" => out = it.next().cloned(),
            "--kit" => kit = it.next().cloned(),
            "-h" | "--help" => {
                println!("{USAGE}");
                return 0;
            }
            _ => {
                eprintln!("{USAGE}");
                return 3;
            }
        }
    }
    let (Some(stage), Some(out), Some(kit)) = (stage, out, kit) else {
        eprintln!("{USAGE}");
        return 3;
    };
    let (stage, out, kit) = (Path::new(&stage), Path::new(&out), Path::new(&kit));
    let run = || -> Result<String, String> {
        if !stage.is_dir() {
            return Err(format!("{}: not a folder (the stage: image/ and runtime/)", stage.display()));
        }
        if !kit.is_dir() {
            return Err(format!("{}: not a folder (the SAPD kit)", kit.display()));
        }
        addonmerge::check_out(out)?;
        match for_set(&stage.join("image"), &stage.join("runtime"), kit)? {
            Err(why) => Ok(format!("@@SAPD none: {why}")),
            Ok(placed) => {
                addonmerge::write(&placed, out)?;
                println!("{}", counts_line(&placed));
                Ok(addonmerge::line("SAPD", &placed))
            }
        }
    };
    match run() {
        Ok(line) => {
            println!("{line}");
            0
        }
        Err(why) => {
            println!("@@SAPD error: {why}");
            1
        }
    }
}

#[cfg(test)]
#[path = "sapdplace_tests.rs"]
mod tests;
