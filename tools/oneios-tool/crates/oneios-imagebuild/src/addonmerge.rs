//! `oneios-tool image addon-merge --stage STAGE --out DIR`: the staged runtime's boot add-on reaches an image set
//! that already has its own `kernel.kc.gpuaddon`.
//!
//! xnuhost takes the image set's own sidecar when it has one, and only falls back to the runtime's add-on
//! (`runtime/kernel/<build>/gpuaddon`, else `runtime/kernel/gpuaddon`) when the set has none (runtime/xnuhost/src/
//! addon.rs, session/board.rs). So a phone whose set carries a Metal plug-in never gets the runtime's Apple ID,
//! activation, location and FairPlay dylibs: the release's add-on stays in the package. This command makes the
//! runtime's add-on reach such a set on the phone, with no PC.
//!
//! What it does: the runtime add-on for the set's build is found the way xnuhost finds it, and checked the way
//! xnuhost checks it (every plug-in bundle's `oneios-target` must name the set's build). The set has no sidecar:
//! the runtime add-on becomes the sidecar, byte for byte. The set has one: every member the sidecar lacks is added,
//! the sidecar's own members are kept in their order, and a member both hold is taken from the sidecar only when its
//! mode and bytes are identical -- otherwise the command stops and names the member (never a silent choice). The
//! merged add-on's CDHashes are recomputed from its members and merged into the set's `overlay/userland/
//! owner-trust.json` (sorted, each once, every other key kept: the merge `oneios-tool phone addon` makes), and
//! `manifest.json` is the set's manifest with that file's entry given its new size and SHA-256 (as a56gpu.rs does
//! it; the sidecar is not a manifest file: oneios-phone `SIDECARS`).
//!
//! It writes **nothing outside `DIR`** (empty or absent): `DIR/kernel.kc.gpuaddon`, `DIR/owner-trust.json` and
//! `DIR/manifest.json`, which the app's root script moves into `image/` exactly as it does for `a56_gpu_place`.
//! The last line is the app's interface, exactly:
//!
//! ```text
//! @@ADDON placed: kernel.kc.gpuaddon SHA BYTES; owner-trust.json SHA; manifest.json SHA
//! @@ADDON none: WHY     (nothing to do: DIR left empty, exit 0)
//! @@ADDON error: WHY    (a fault: exit 1)
//! ```
//!
//! Exit: 0 placed (or `none`); 1 a refusal (a conflicting member without `--replace`, an add-on for another
//! build, a set without manifest.json, an add-on over xnuhost's 64 MiB limit, a read or write fault); 3 a wrong
//! command line.

use crate::a56gpu::trust_with;
use oneios_common::json::{self, Value};
use oneios_ios::addon::{self, AddonFile};
use std::path::{Path, PathBuf};

/// The sidecar's name in the set and the trust file it needs (a56gpu.rs's, the same three files).
pub use crate::a56gpu::{ADDON, TRUST};

/// The set's manifest, which the placing rewrites (the sidecar is not listed in it).
pub const MANIFEST: &str = "manifest.json";
/// `owner-trust.json` as it is named in `DIR` (the app's three files are flat).
pub const OUT_TRUST: &str = "owner-trust.json";

/// The files of a placing: the addon, owner-trust.json and manifest.json as they become, and what they hold.
#[derive(Debug)]
pub struct Placed {
    pub addon: Vec<u8>,
    pub trust: String,
    pub manifest: String,
    /// the addon's members, and how many of them the image set's sidecar lacked
    pub members: usize,
    pub added: usize,
    /// how many of the sidecar's members the runtime's add-on replaced (`--replace`)
    pub replaced: usize,
    /// the addon's CDHashes, and how many of them owner-trust.json did not list yet
    pub cdhashes: usize,
    pub new: usize,
}

/// The set's manifest.json. Err when the set has none or it does not read.
pub fn set_manifest(set: &Path) -> Result<Value, String> {
    let path = set.join(MANIFEST);
    json::load(&path).map_err(|e| format!("{}: {e:#}", path.display()))
}

/// The iOS build of a set (manifest.json "build"); Err when it names none.
pub fn set_build(manifest: &Value) -> Result<String, String> {
    match manifest.get("build").and_then(Value::as_str).map(str::trim).filter(|b| !b.is_empty()) {
        Some(build) => Ok(build.to_string()),
        None => Err("manifest.json names no build: the runtime's add-on cannot be chosen for this set".into()),
    }
}

/// The runtime add-on xnuhost would take for an image set of iOS build `build`
/// (`runtime/kernel/<build>/gpuaddon` when the runtime has one for that build, else `runtime/kernel/gpuaddon`;
/// a build that is not a name is not looked up as a folder): None when the runtime has neither.
pub fn runtime_addon(runtime: &Path, build: &str) -> Option<PathBuf> {
    if !build.is_empty() && build.bytes().all(|c| c.is_ascii_alphanumeric()) {
        let own = runtime.join("kernel").join(build).join("gpuaddon");
        if own.is_file() {
            return Some(own);
        }
    }
    let default = runtime.join("kernel/gpuaddon");
    default.is_file().then_some(default)
}

/// Read and validate an NGPUADD2 add-on: its bytes and its members. Refused when it is not one, when it is cut, or
/// when it is over xnuhost's limit for a sidecar.
pub fn read_addon(path: &Path) -> Result<(Vec<u8>, Vec<AddonFile>), String> {
    let blob = std::fs::read(path).map_err(|e| format!("{}: {e}", path.display()))?;
    if blob.len() > addon::ADDON_MAX {
        return Err(format!(
            "{}: {} bytes, over xnuhost's {} MiB limit for the sidecar",
            path.display(),
            blob.len(),
            addon::ADDON_MAX >> 20
        ));
    }
    let files = addon::read(&blob).map_err(|e| format!("{}: {e:#}", path.display()))?;
    Ok((blob, files))
}

/// The image set's own sidecar beside the kernel (None when it has none).
pub fn sidecar(set: &Path) -> Result<Option<Vec<u8>>, String> {
    let path = set.join(ADDON);
    match std::fs::read(&path) {
        Ok(bytes) => Ok(Some(bytes)),
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => Ok(None),
        Err(e) => Err(format!("{}: {e}", path.display())),
    }
}

/// Every plug-in bundle's `oneios-target` line in these members (`addons/<name>.bundle/oneios-target`, "MODEL
/// BUILD"), as (bundle, line): which iOS build each plug-in was linked against (xnuhost's
/// gpu3d_amdgpu::bundle_targets, which refuses a runtime add-on whose plug-ins are for another build than the set's).
pub fn targets(files: &[AddonFile]) -> Vec<(String, String)> {
    files
        .iter()
        .filter_map(|(name, _, data)| {
            let bundle = name.strip_prefix("addons/")?.strip_suffix(".bundle/oneios-target")?;
            if bundle.is_empty() || bundle.contains('/') {
                return None;
            }
            Some((bundle.to_string(), String::from_utf8_lossy(data).trim().to_string()))
        })
        .collect()
}

/// The set's sidecar members with every member of the runtime add-on it lacks, and how many were added. The
/// sidecar's own members keep their order; a member both hold must be the same file (mode and bytes), else Err
/// names it: a silent choice between two files of one path is never made.
pub fn merge_files(side: &[AddonFile], runtime: &[AddonFile]) -> Result<(Vec<AddonFile>, usize), String> {
    let mut files = side.to_vec();
    let mut added = 0;
    for (name, mode, data) in runtime {
        match side.iter().find(|(other, _, _)| other == name) {
            Some((_, side_mode, side_data)) => {
                if side_mode != mode || side_data != data {
                    return Err(format!(
                        "{name}: the image set's {ADDON} and the runtime's add-on hold different files under this \
                         name; neither was chosen (rebuild the set's sidecar, or stage a runtime without it)"
                    ));
                }
            }
            None => {
                files.push((name.clone(), *mode, data.clone()));
                added += 1;
            }
        }
    }
    Ok((files, added))
}

/// The CDHashes of every signed Mach-O in these members (`ios addon`'s list, first word of each line).
pub fn hash_list(files: &[AddonFile]) -> Result<Vec<String>, String> {
    let mut out = Vec::new();
    for line in addon::cdhashes(files).lines().map(str::trim).filter(|l| !l.is_empty() && !l.starts_with('#')) {
        let word = line.split_ascii_whitespace().next().unwrap_or("").to_ascii_lowercase();
        if word.len() != 40 || !word.bytes().all(|b| b.is_ascii_hexdigit()) {
            return Err(format!("{line:?}: not a CDHash line (40 hex digits, then the file's name)"));
        }
        out.push(word);
    }
    Ok(out)
}

/// owner-trust.json's text with `hashes` merged in and the manifest with its entry updated: the entry's
/// size and SHA-256 refreshed, or a new `role: overlay` entry appended when the set never had one; a set
/// without the trust file starts from an empty CDHash list. A placing's whole job is putting the pieces
/// into a set that lacks them, so a missing trust file or entry heals here instead of refusing (a set
/// whose sidecar came from anywhere but a placing has neither). owner-trust.json is ours -- the seed's
/// trust of our sidecars -- never Apple's. A malformed trust file or a manifest without a files list
/// still refuses.
pub fn finish_trust(set: &Path, mut manifest: Value, hashes: &[String]) -> Result<(String, Value, usize), String> {
    let tpath = set.join(TRUST);
    let text = match std::fs::read_to_string(&tpath) {
        Ok(text) => text,
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => "{\"cdhashes\": []}\n".to_string(),
        Err(e) => return Err(format!("{}: {e}", tpath.display())),
    };
    let (trust, new) = trust_with(&text, hashes)?;
    let files = manifest.get_mut("files").ok_or("manifest.json has no \"files\" list")?;
    let Value::List(list) = files else { return Err("manifest.json \"files\" is not a list".into()) };
    let sha = oneios_common::sha256_hex(trust.as_bytes());
    match list.iter_mut().find(|f| f.get("path").and_then(Value::as_str) == Some(TRUST)) {
        Some(entry) => {
            entry.set("size", trust.len() as u64);
            entry.set("sha256", sha);
        }
        None => {
            let mut entry = Value::dict();
            entry.set("path", TRUST);
            entry.set("size", trust.len() as u64);
            entry.set("sha256", sha);
            entry.set("role", "overlay");
            list.push(entry);
        }
    }
    Ok((trust, manifest, new))
}

/// The placing for a set: `manifest` with owner-trust.json's entry updated to the new trust file (its CDHashes
/// merged into the set's own, creating the file and the entry when the set has neither), and the three files
/// as they become.
pub fn finish(
    set: &Path,
    manifest: Value,
    blob: Vec<u8>,
    hashes: &[String],
    members: usize,
    added: usize,
) -> Result<Placed, String> {
    let (trust, manifest, new) = finish_trust(set, manifest, hashes)?;
    let manifest = json::dumps(&manifest, Some(2), false) + "\n";
    Ok(Placed { addon: blob, trust, manifest, members, added, replaced: 0, cdhashes: hashes.len(), new })
}

fn put(path: &Path, data: &[u8]) -> Result<(), String> {
    let mut part = path.as_os_str().to_owned();
    part.push(".part");
    let part = PathBuf::from(part);
    if let Err(e) = std::fs::write(&part, data).and_then(|()| std::fs::rename(&part, path)) {
        let _ = std::fs::remove_file(&part);
        return Err(format!("{}: {e}", path.display()));
    }
    Ok(())
}

/// `DIR` as the app's root script gives it: an empty folder, or one that is not there yet. Anything else is refused
/// before a byte is written.
pub fn check_out(out: &Path) -> Result<(), String> {
    match std::fs::symlink_metadata(out) {
        Ok(meta) if meta.is_dir() => {
            if std::fs::read_dir(out).map_err(|e| format!("{}: {e}", out.display()))?.next().is_some() {
                return Err(format!("{}: not an empty folder", out.display()));
            }
            Ok(())
        }
        Ok(_) => Err(format!("{}: there and not a folder", out.display())),
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => Ok(()),
        Err(e) => Err(format!("{}: {e}", out.display())),
    }
}

/// Write a placing's three files into `DIR` (DIR/kernel.kc.gpuaddon, DIR/owner-trust.json, DIR/manifest.json) and
/// nowhere else. A fault leaves DIR as it was: what this call wrote is removed again.
pub fn write(placed: &Placed, out: &Path) -> Result<(), String> {
    std::fs::create_dir_all(out).map_err(|e| format!("{}: {e}", out.display()))?;
    let mut done: Vec<PathBuf> = Vec::new();
    for (name, data) in
        [(ADDON, placed.addon.as_slice()), (OUT_TRUST, placed.trust.as_bytes()), (MANIFEST, placed.manifest.as_bytes())]
    {
        let path = out.join(name);
        if let Err(why) = put(&path, data) {
            for left in &done {
                let _ = std::fs::remove_file(left);
            }
            return Err(why);
        }
        done.push(path);
    }
    Ok(())
}

/// The line of a placing, the app's interface (the root script reads its words with `read`, as `a56_gpu_place`
/// does): `@@TAG placed: kernel.kc.gpuaddon SHA BYTES; owner-trust.json SHA; manifest.json SHA`. Nothing else on it.
pub fn line(tag: &str, placed: &Placed) -> String {
    format!(
        "@@{tag} placed: {ADDON} {} {}; {OUT_TRUST} {}; {MANIFEST} {}",
        oneios_common::sha256_hex(&placed.addon),
        placed.addon.len(),
        oneios_common::sha256_hex(placed.trust.as_bytes()),
        oneios_common::sha256_hex(placed.manifest.as_bytes())
    )
}

/// [`line`] with this command's tag.
pub fn placed_line(placed: &Placed) -> String {
    line("ADDON", placed)
}

/// What the placing put in owner-trust.json: the line before [`placed_line`].
pub fn counts_line(placed: &Placed) -> String {
    let mut line = format!(
        "addon-merge: {} members, {} of them new in the set's {ADDON}; the addon's {} CDHashes, {} of them new in \
         owner-trust.json",
        placed.members, placed.added, placed.cdhashes, placed.new
    );
    if placed.replaced > 0 {
        line.push_str(&format!("; {} of them replaced from the runtime's add-on (--replace)", placed.replaced));
    }
    line
}

/// The placing for one staged set and runtime (`STAGE/image`, `STAGE/runtime`): Ok(Err(why)) when there is nothing
/// to do, Ok(Ok(placed)) with the three new files, Err on a fault. With `replace`, a member both hold is taken
/// from the runtime's add-on instead of refusing: the runtime update's newer plug-ins win over the sidecar's stale
/// ones (the sidecar's own members otherwise stay). The default refuses such a member by name, never choosing.
pub fn for_set(set: &Path, runtime: &Path, replace: bool) -> Result<Result<Placed, String>, String> {
    let manifest = set_manifest(set)?;
    let build = set_build(&manifest)?;
    let Some(path) = runtime_addon(runtime, &build) else {
        return Ok(Err(format!(
            "the staged runtime carries no boot add-on for build {build} (runtime/kernel/{build}/gpuaddon, \
             runtime/kernel/gpuaddon)"
        )));
    };
    let (blob, runtime_files) = read_addon(&path)?;
    // xnuhost's rule: a plug-in is linked against one iOS build's frameworks, so an add-on whose bundles name
    // another build than the set's is refused rather than placed.
    for (bundle, target) in targets(&runtime_files) {
        if target.split_whitespace().nth(1) != Some(build.as_str()) {
            return Err(format!(
                "{}: its {bundle} plug-in is for \"{target}\", the image set is build {build}",
                path.display()
            ));
        }
    }
    let side = match sidecar(set)? {
        Some(bytes) => Some(addon::read(&bytes).map_err(|e| format!("{}: {e:#}", set.join(ADDON).display()))?),
        None => None,
    };
    let (files, added, blob, replaced) = match &side {
        // No sidecar of its own: the runtime's add-on is the set's, byte for byte (nothing to repack).
        None => {
            let added = runtime_files.len();
            (runtime_files, added, blob, 0)
        }
        Some(side) => {
            let mut side = side.clone();
            // A runtime update's newer plug-ins replace the sidecar's stale ones; anything else stays an error.
            let replaced = if replace {
                let whole_camera = runtime_files.iter().any(|(name, _, _)| name.starts_with("camera/"));
                addon::replace(&mut side, &runtime_files, whole_camera).len()
            } else {
                0
            };
            let (files, added) = merge_files(&side, &runtime_files)?;
            let blob = addon::pack(&files).map_err(|e| format!("the merged add-on: {e:#}"))?;
            (files, added, blob, replaced)
        }
    };
    let hashes = hash_list(&files)?;
    let members = files.len();
    let mut placed = finish(set, manifest, blob, &hashes, members, added)?;
    placed.replaced = replaced;
    if side.is_some() && placed.added == 0 && placed.new == 0 && placed.replaced == 0 {
        return Ok(Err(format!(
            "the image set's {ADDON} already holds every member of the runtime's add-on, and owner-trust.json \
             already lists its CDHashes"
        )));
    }
    Ok(Ok(placed))
}

const USAGE: &str = "usage: oneios-tool image addon-merge --stage STAGE --out DIR [--replace]
  the staged runtime's boot add-on (STAGE/runtime/kernel/<build>/gpuaddon, else STAGE/runtime/kernel/gpuaddon) for
  the staged image set (STAGE/image): merged into the set's own kernel.kc.gpuaddon when it has one, or placed as the
  set's sidecar when it has none; DIR/kernel.kc.gpuaddon, DIR/owner-trust.json (the set's, with the add-on's
  CDHashes) and DIR/manifest.json (owner-trust's entry updated), and the last line `@@ADDON placed: ...`;
  `@@ADDON none: WHY` (DIR left empty) when the runtime has no add-on for the set's build or the set already holds
  it; `@@ADDON error: WHY` (exit 1) for a member both hold differently (without --replace), an add-on for another
  build, a set without manifest.json or an add-on over 64 MiB. --replace takes the runtime's members over the
  sidecar's stale ones (a runtime update's newer plug-ins win); without it a member both hold differently is
  refused by name. Reads only; writes only into DIR (an empty folder, or one not there yet).";

/// `oneios-tool image addon-merge --stage STAGE --out DIR [--replace]` (the app's root script, beside `a56_gpu_place`).
pub fn place_cmd(args: &[String]) -> i32 {
    let (mut stage, mut out) = (None, None);
    let mut replace = false;
    let mut it = args.iter();
    while let Some(a) = it.next() {
        match a.as_str() {
            "--stage" => stage = it.next().cloned(),
            "--out" => out = it.next().cloned(),
            "--replace" => replace = true,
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
    let (Some(stage), Some(out)) = (stage, out) else {
        eprintln!("{USAGE}");
        return 3;
    };
    let (stage, out) = (Path::new(&stage), Path::new(&out));
    let run = || -> Result<String, String> {
        if !stage.is_dir() {
            return Err(format!("{}: not a folder (the stage: image/ and runtime/)", stage.display()));
        }
        check_out(out)?;
        match for_set(&stage.join("image"), &stage.join("runtime"), replace)? {
            Err(why) => Ok(format!("@@ADDON none: {why}")),
            Ok(placed) => {
                write(&placed, out)?;
                println!("{}", counts_line(&placed));
                Ok(placed_line(&placed))
            }
        }
    };
    match run() {
        Ok(line) => {
            println!("{line}");
            0
        }
        Err(why) => {
            println!("@@ADDON error: {why}");
            1
        }
    }
}

#[cfg(test)]
#[path = "addonmerge_tests.rs"]
mod tests;
