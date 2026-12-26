//! `oneios-tool image corefp-place --stage STAGE --out DIR [--apk FILE | --libs DIR]`: the FairPlay
//! kit of an **already-staged** image set, from the Apple Music APK that is installed on the phone —
//! the step `oneios-tool image fairplay-patch` is for a set on a PC.
//!
//! fairplay-patch writes into a set folder (the PC build's `overlay/` and a writable seed tree);
//! the phone's set is root's, in `/data/local/tmp/oneios/image`, and the runtime that boots it is
//! already staged. So this command writes **nothing outside `DIR`** (an empty folder root makes):
//! `DIR/overlay/userland/corefp/...` (the .so set and the record) and `DIR/manifest.json`, the staged
//! set's manifest with one entry per new overlay file. The app's root script (`oneios_root.sh
//! corefp-place`) checks every file against the lines below, moves them into `image/`, and adds their
//! lines to `image.sha256` and `image.ids`. The last line is its interface, exactly:
//!
//! ```text
//! @@COREFP file: <path> <sha256> <bytes>        one per file under overlay/
//! @@COREFP placed: <count> files; manifest.json <sha256> <bytes>; CoreFP <sha256>
//! @@COREFP none: WHY                            (a readable package without the library; DIR left empty, exit 0)
//! @@COREFP error: WHY                           (a corrupt APK, a read/write fault; exit 1)
//! ```
//!
//! What the kit is, honestly ([docs/userland.md](../../../../../docs/userland.md) "App Store and
//! FairPlay", [docs/corefp.md](../../../../../docs/corefp.md)): the .so set is Apple Music **Android**'s
//! ARM64 ELF (`libCoreFP.so` and its siblings) importing only bionic libc — iOS's dyld cannot load it,
//! and it holds no FairPlay key code. It is the audit artifact of the selector map the staged boot
//! prints, and the input the phone-side tooling can check the extracted package against. The FairPlay
//! channel itself is the kernel's FairPlayIOKit bridge (series 0118, default on) plus the
//! `liboneios-fairplay.dylib` companion hosted 0124 injects into `fairplayd.H2`; the boot addon that
//! carries it is the runtime's (PR #208), so this command never writes a kernel or a dylib.
//!
//! Exit: 0 placed (or `none`); 1 a refusal (a file, an APK, a manifest); 3 a wrong command line.

use std::path::{Path, PathBuf};

use anyhow::{bail, Context, Result};

use crate::deps::bindable;
use crate::elf::read;
use crate::unpack;

const CORE_FP: &str = "lib/arm64-v8a/libCoreFP.so";
const SET_NAME: &str = "oneios-image";

/// The one APK failure that means "this package is simply not the one": the library is absent. Anything
/// else (a corrupt zip, a member that will not open, a write that fails) is a broken import, not a `none`.
fn absent(e: &anyhow::Error) -> bool {
    format!("{e:#}").contains(&format!("no member holds {CORE_FP}"))
}

/// A scratch folder that removes itself, on success and on every error after it is made (only ever one of
/// ours: a user's `--libs` directory is never wrapped).
struct Scratch(PathBuf);

impl Drop for Scratch {
    fn drop(&mut self) {
        let _ = std::fs::remove_dir_all(&self.0);
    }
}

struct Opts {
    stage: PathBuf,
    out: PathBuf,
    apks: Vec<PathBuf>,
    libs: Option<PathBuf>,
}

const USAGE: &str = "usage: oneios-tool image corefp-place --stage STAGE --out DIR [--apk FILE]... [--libs DIR]
  the FairPlay kit of the STAGE's image set (STAGE/image/manifest.json), extracted from the installed
  Apple Music package's APKs (its base and its split APKs, as `pm path` lists them) or an extracted DIR
  (lib/arm64-v8a/libCoreFP.so): writes DIR/overlay/userland/corefp/... and DIR/manifest.json (the set's,
  with one entry per new file), and the last lines `@@COREFP file: PATH SHA256 BYTES`, `@@COREFP placed:
  ...`; `@@COREFP none: WHY` (DIR left empty) when none of the APKs holds libCoreFP.so; `@@COREFP error:
  WHY` (exit 1). Reads only; writes only into DIR (an empty folder).";

fn parse(args: &[String]) -> Option<Opts> {
    let mut stage: Option<PathBuf> = None;
    let mut out: Option<PathBuf> = None;
    let mut apks = Vec::new();
    let mut libs = None;
    let mut it = args.iter();
    while let Some(a) = it.next() {
        match a.as_str() {
            "--help" | "-h" => return None,
            "--stage" => stage = Some(PathBuf::from(it.next()?)),
            "--out" => out = Some(PathBuf::from(it.next()?)),
            "--apk" => apks.push(PathBuf::from(it.next()?)),
            "--libs" => libs = Some(PathBuf::from(it.next()?)),
            _ => return None,
        }
    }
    Some(Opts { stage: stage?, out: out?, apks, libs })
}

fn sha256_hex(bytes: &[u8]) -> String {
    oneios_common::sha256_hex(bytes)
}

fn sha256_file(path: &Path) -> Result<String> {
    Ok(sha256_hex(&std::fs::read(path).with_context(|| format!("read {}", path.display()))?))
}

/// The extracted set: `--libs` when it already is one, else the APKs unpacked into one scratch folder —
/// the phone's install is split, so the libs may be in any of them (the base normally). Nothing is
/// downloaded, and nothing of Apple's is written outside the scratch folder, which the returned
/// [`Scratch`] removes when the run ends. `None` means every APK was readable and none carried the
/// library; an error is a broken APK or write (not a `none`).
fn materials(o: &Opts) -> Result<(PathBuf, Option<PathBuf>, Option<Scratch>)> {
    let have = |d: &Path| d.join(CORE_FP).is_file();
    if let Some(libs) = o.libs.as_deref() {
        if !have(libs) {
            bail!(
                "--libs {} is not an extracted set: it has no {} (oneios-tool corefp unpack APK DIR)",
                libs.display(),
                CORE_FP
            );
        }
        return Ok((libs.to_path_buf(), None, None));
    }
    if o.apks.is_empty() {
        bail!("--apk APK... or --libs DIR is needed (the installed package's APKs, or the extracted set)");
    }
    for apk in &o.apks {
        if !apk.is_file() {
            bail!("{} is not a file (one of the installed Apple Music package's APKs)", apk.display());
        }
    }
    let path = std::env::temp_dir().join(format!("oneios-corefp-place-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&path);
    std::fs::create_dir_all(&path).with_context(|| format!("make {}", path.display()))?;
    let scratch = Scratch(path);
    let mut absent_everywhere = true;
    let mut reasons = Vec::new();
    for apk in &o.apks {
        match unpack::main_impl(apk, &scratch.0) {
            Ok(()) => return Ok((scratch.0.clone(), Some(apk.clone()), Some(scratch))),
            Err(e) if absent(&e) => reasons.push(format!("{}: {e:#}", apk.display())),
            Err(e) => {
                // A corrupt APK, a member that will not open, a write that fails: the import is broken, not
                // "this phone has no libCoreFP.so" — the app must say so and let the user retry.
                absent_everywhere = false;
                reasons.push(format!("{}: {e:#}", apk.display()));
            }
        }
    }
    if absent_everywhere {
        Ok((scratch.0.clone(), None, Some(scratch)))
    } else {
        bail!("the Apple Music package could not be read ({})", reasons.join("; "))
    }
}

/// One staged image set's manifest (docs/image-format.md section 3): its path entries, in the file's
/// order, checked enough to add to.
fn set_manifest(stage: &Path) -> Result<(oneios_common::json::Value, PathBuf)> {
    let path = stage.join("image/manifest.json");
    let text = std::fs::read_to_string(&path).with_context(|| format!("{}: read", path.display()))?;
    let manifest = oneios_common::json::parse(&text).map_err(|e| anyhow::anyhow!("{}: {e}", path.display()))?;
    if manifest.get("name").and_then(|n| n.as_str()) != Some(SET_NAME) {
        bail!("{}: not a OneiOS image manifest (its name is not {SET_NAME})", path.display());
    }
    match manifest.get("files").and_then(|f| f.as_list()) {
        Some(files) if !files.is_empty() => {}
        _ => bail!("{}: no \"files\" list", path.display()),
    }
    Ok((manifest, path))
}

/// `manifest` with one `{"path","size","sha256","role":"overlay"}` entry per new file (an entry that
/// exists with another hash is replaced), the list sorted by path as `image manifest` writes it.
fn manifest_with(
    manifest: &oneios_common::json::Value,
    files: &[(String, u64, String)],
) -> Result<oneios_common::json::Value> {
    use oneios_common::json::Value;
    let mut manifest = manifest.clone();
    let Some(Value::List(list)) = manifest.get_mut("files") else {
        bail!("manifest.json has no \"files\" list");
    };
    for (path, size, sha) in files {
        match list.iter_mut().find(|f| f.get("path").and_then(Value::as_str) == Some(path.as_str())) {
            Some(entry) => {
                entry.set("size", Value::Int(*size as i128));
                entry.set("sha256", Value::str(sha.clone()));
            }
            None => {
                let mut entry = Value::dict();
                entry.set("path", Value::str(path.clone()));
                entry.set("size", Value::Int(*size as i128));
                entry.set("sha256", Value::str(sha.clone()));
                entry.set("role", Value::str("overlay"));
                list.push(entry);
            }
        }
    }
    let Some(Value::List(list)) = manifest.get_mut("files") else { unreachable!("checked") };
    list.sort_by(|a, b| a.get("path").and_then(Value::as_str).cmp(&b.get("path").and_then(Value::as_str)));
    Ok(manifest)
}

fn put(path: &Path, data: &[u8]) -> Result<()> {
    if let Some(parent) = path.parent() {
        std::fs::create_dir_all(parent).with_context(|| format!("make {}", parent.display()))?;
    }
    let part = path.with_extension("part");
    std::fs::write(&part, data)
        .and_then(|()| std::fs::rename(&part, path))
        .with_context(|| format!("write {}", path.display()))
}

fn epoch() -> u64 {
    std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| d.as_secs()).unwrap_or(0)
}

fn run(o: &Opts) -> Result<String> {
    if !o.stage.is_dir() {
        bail!("{} is not a folder (the stage: image/ and runtime/)", o.stage.display());
    }
    if !o.out.is_dir() || std::fs::read_dir(&o.out).with_context(|| o.out.display().to_string())?.next().is_some() {
        bail!("{}: not an empty folder", o.out.display());
    }
    let (set, manifest_path) = set_manifest(&o.stage)?;
    // `_scratch` holds the extracted set for the length of the run, then removes it.
    let (src, apk, _scratch) = materials(o)?;
    if apk.is_none() && o.libs.is_none() {
        // A readable package that simply holds no libCoreFP.so: a `none`, not a fault.
        return Ok(format!("@@COREFP none: none of the {} APKs holds {CORE_FP}", o.apks.len()));
    }
    let libdir = src.join("lib/arm64-v8a");
    let mut sos: Vec<PathBuf> = std::fs::read_dir(&libdir)
        .with_context(|| format!("read {}", libdir.display()))?
        .filter_map(|e| e.ok().map(|e| e.path()))
        .filter(|p| p.extension().map(|x| x == "so").unwrap_or(false))
        .collect();
    sos.sort();
    if sos.is_empty() {
        bail!("{} has no .so under lib/arm64-v8a", src.display());
    }
    // Every import of the one file the kit is about must have a binding in the bootstrap's table: the
    // static half of `corefp deps --check`, so the same guarantee `corefp run` gives on real cores.
    let corefp = src.join(CORE_FP);
    let dyn_ = read(&corefp).with_context(|| format!("{}", corefp.display()))?;
    let missing: Vec<String> =
        dyn_.imports.iter().filter(|s| bindable(&s.name).is_none()).map(|s| s.name.clone()).collect();
    if !missing.is_empty() {
        bail!("{} imports without a binding in the bootstrap: {}", corefp.display(), missing.join(", "));
    }
    // The files, under the overlay the runtime reads (overlay/userland/corefp), and the record.
    let mut staged: Vec<(String, u64, String)> = Vec::new();
    for so in &sos {
        let name = so.file_name().expect("a file name").to_string_lossy().into_owned();
        let data = std::fs::read(so).with_context(|| so.display().to_string())?;
        let rel = format!("overlay/userland/corefp/lib/arm64-v8a/{name}");
        put(&o.out.join(&rel), &data)?;
        staged.push((rel, data.len() as u64, sha256_hex(&data)));
    }
    if let Ok(record) = std::fs::read(src.join("corefp.json")) {
        let rel = "overlay/userland/corefp/corefp.json".to_string();
        put(&o.out.join(&rel), &record)?;
        staged.push((rel, record.len() as u64, sha256_hex(&record)));
    }
    let corefp_sha = sha256_file(&o.out.join("overlay/userland/corefp").join(CORE_FP))?;
    let source = match &apk {
        Some(apk) => format!("the installed Apple Music package {}", apk.display()),
        None => format!("the extracted set {}", src.display()),
    };
    let note = format!(
        "OneiOS FairPlay kit staged by oneios-tool image corefp-place at epoch {}.\n\
Source: {source} (local; the .so files are Apple's, git-ignored on a PC, never in a release).\n\
What this kit is: Apple Music Android's libCoreFP.so set, an ARM64 Android ELF importing only bionic\n\
libc -- the audit artifact of the FairPlayIOKit selector map the staged boot prints, not a FairPlay\n\
key library (no Apple device key, no Secure Enclave).  The FairPlay channel itself is kernel series\n\
0118 (the software FairPlayIOKit service, default on) and the liboneios-fairplay.dylib companion\n\
hosted 0124 injects into fairplayd.H2 from the runtime's boot addon.  The boot check after a staged\n\
boot: oneios-tool corefp boot LOG\n",
        epoch()
    );
    let rel = "overlay/userland/corefp/STAGED.txt".to_string();
    put(&o.out.join(&rel), note.as_bytes())?;
    staged.push((rel, note.len() as u64, sha256_hex(note.as_bytes())));
    staged.sort_by(|a, b| a.0.cmp(&b.0));
    // The set's manifest, with the new entries: the file root's `finish`/`corefp-place` moves in whole.
    let manifest = manifest_with(&set, &staged)?;
    let text = oneios_common::json::dumps(&manifest, Some(2), false) + "\n";
    put(&o.out.join("manifest.json"), text.as_bytes())?;
    let manifest_sha = sha256_hex(text.as_bytes());
    for (path, bytes, sha) in &staged {
        println!("@@COREFP file: {path} {sha} {bytes}");
    }
    println!(
        "corefp-place: {} ({}), the set's manifest {} ({} -> {})",
        src.display(),
        if apk.is_some() { "from the installed package" } else { "the extracted set" },
        manifest_path.display(),
        set.get("files").and_then(|f| f.as_list()).map(|l| l.len()).unwrap_or(0),
        staged.len()
    );
    Ok(format!(
        "@@COREFP placed: {} files; manifest.json {} {}; CoreFP {corefp_sha}",
        staged.len(),
        manifest_sha,
        text.len()
    ))
}

pub fn main(args: &[String]) -> i32 {
    let Some(o) = parse(args) else {
        eprintln!("{USAGE}");
        return 3;
    };
    match run(&o) {
        Ok(line) => {
            println!("{line}");
            0
        }
        Err(why) => {
            // A corrupt APK, a member that will not open, a write that fails: the import is broken, and the
            // app says so (`error`, status 1) so the user can retry. Only a readable package without the
            // library is a `none` (it never reaches here: `run` returns it).
            println!("@@COREFP error: {why:#}");
            1
        }
    }
}

#[cfg(test)]
#[path = "place_tests.rs"]
mod tests;
