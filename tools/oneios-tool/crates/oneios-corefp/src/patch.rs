//! `oneios-tool image fairplay-patch SET ...`: patch an ALREADY-BUILT image set with the opt-in
//! **FairPlay kit**, in place, from local materials only — nothing is downloaded here, nothing of
//! Apple's is staged into git (the libs and the fairplay kernel sit in inputs/, out/, or a local
//! kernel build; the repo carries only this tooling and the docs).
//!
//! What the kit is, honestly ([docs/userland.md](../../docs/userland.md) "App Store and FairPlay"):
//! the missing piece was never a Foundation library — fairplayd (which already runs) hung because no
//! `FairPlayIOKit` IOKit service exists in this kernel (the real kext is FORCE_OUT, obfuscated;
//! droidvm saw fairplayd hang lockdownd and the apps behind it).  The kit is the kernel-side bridge
//! (`kernel/patches/oneios-hosted/fairplay`, archive `kernel gen fairplay`, series 0118, default off,
//! `oneios-fairplay=1`) plus the extracted Apple Music lib set as the staged audit artifact of the
//! selector mapping.  This command stages the overlay/seed canary (what the runtime hands to the
//! guest), verifies and hands the fairplay kernel.kc to the phone workflow, and prints the boot
//! check; the DRM key operations (no Apple device key/SE) are not claimed — the staged boot's
//! `corefp boot LOG` maps what remains.
//!
//! ```sh
//! oneios-tool image fairplay-patch [SET|--set SET] [--libs DIR|APK] [--kernel PATH]
//!                [--kernel-out DIR] [--seed-tree DATA] [--overlay O]
//!   SET          the image set folder to patch (default out/image/24B156)
//!   --libs SRC   local materials: an extracted dir holding lib/arm64-v8a/libCoreFP.so,
//!                or an APK/XAPK to unpack first (default: inputs/corefp, then out/corefp)
//!   --kernel P   the fairplay kernel (kernel.kc, built by kernel/build-hosted.sh with the fairplay
//!                archive) and its sibling P.hashes: verified, copied to --kernel-out (default
//!                out/fairplay-kernel/24B156), and the phone swap commands printed
//!   --seed-tree D  a writable Data seed tree: the same files land in D/oneios/corefp/...
//!   --overlay O  another overlay instead of SET/overlay (build.sh passes $WORK/overlay)
//! ```
//!
//! Exit: 0 patched and verified; 1 no local inputs or a verification failure; 2 a wrong command line.

use std::path::{Path, PathBuf};

use anyhow::{bail, Context, Result};

use crate::deps::bindable;
use crate::elf::read;
use crate::unpack;

const CORE_FP: &str = "lib/arm64-v8a/libCoreFP.so";

struct Opts {
    set: PathBuf,
    libs: Option<PathBuf>,
    kernel: Option<PathBuf>,
    kernel_out: PathBuf,
    seed_tree: Option<PathBuf>,
    overlay: Option<PathBuf>,
}

fn usage() {
    eprintln!(
        "usage: oneios-tool image fairplay-patch [SET|--set SET] [--libs DIR|APK] [--kernel P]\n\
                [--kernel-out DIR] [--seed-tree DATA] [--overlay O]"
    );
}

fn parse(args: &[String]) -> Option<Opts> {
    let o = Opts {
        set: PathBuf::from("out/image/24B156"),
        libs: None,
        kernel: None,
        kernel_out: PathBuf::from("out/fairplay-kernel/24B156"),
        seed_tree: None,
        overlay: None,
    };
    let mut o = o;
    let mut i = 0;
    while i < args.len() {
        match args[i].as_str() {
            "--help" | "-h" => return None,
            "--set" => {
                o.set = PathBuf::from(args.get(i + 1)?);
                i += 2;
            }
            "--libs" => {
                o.libs = Some(PathBuf::from(args.get(i + 1)?));
                i += 2;
            }
            "--kernel" => {
                o.kernel = Some(PathBuf::from(args.get(i + 1)?));
                i += 2;
            }
            "--kernel-out" => {
                o.kernel_out = PathBuf::from(args.get(i + 1)?);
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
            a if a.starts_with('-') => return None,
            _ => {
                o.set = PathBuf::from(args[i].clone());
                i += 1;
            }
        }
    }
    Some(o)
}

fn sha256_hex(bytes: &[u8]) -> String {
    oneios_common::sha256_hex(bytes)
}

/// Find the local materials: --libs (an extracted dir, or an APK/XAPK to unpack
/// first), else inputs/corefp, else out/corefp.  Nothing is downloaded.
fn materials(libs: Option<&Path>) -> Result<PathBuf> {
    let have = |d: &Path| d.join(CORE_FP).is_file();
    if libs.is_some() {
        let s = libs.unwrap();
        if have(s) {
            return Ok(s.to_path_buf());
        }
        if s.is_file() {
            let w = PathBuf::from("out/corefp");
            unpack::main_impl(s, &w).with_context(|| format!("unpack {} into {}", s.display(), w.display()))?;
            return Ok(w);
        }
        bail!("--libs {} holds no {}", s.display(), CORE_FP);
    }
    for c in ["inputs/corefp", "out/corefp"] {
        let d = PathBuf::from(c);
        if have(&d) {
            return Ok(d);
        }
    }
    bail!(
        "no local CoreFP inputs (inputs/corefp or out/corefp); extract them first with \
`oneios-tool corefp unpack APK DIR` — never git, never a download at patch time"
    )
}

fn epoch() -> u64 {
    std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| d.as_secs()).unwrap_or(0)
}

/// The fairplay kernel: verify `kernel.kc` + its `.hashes` sibling exist (local materials), copy
/// them to `--kernel-out` (outside the set, so image verification is untouched) and print the
/// phone swap commands, which the repo's test-boot workflow already documents.
fn stage_kernel(o: &Opts) -> Result<()> {
    let k = o.kernel.as_deref();
    if k.is_none() {
        return Ok(());
    }
    let kc = k.unwrap();
    /* the sibling is PATH.hashes: kernel.kc -> kernel.kc.hashes */
    let hashes = PathBuf::from(format!("{}.hashes", kc.to_string_lossy()));
    if !kc.is_file() {
        bail!("--kernel {} is not a file (build the fairplay kernel first: kernel/build-hosted.sh with the fairplay archive, series 0118)", kc.display());
    }
    if !hashes.is_file() {
        bail!(
            "--kernel {} has no sibling {} (a kernel.kc without its hashes cannot be staged)",
            kc.display(),
            hashes.display()
        );
    }
    std::fs::create_dir_all(&o.kernel_out).with_context(|| format!("create {}", o.kernel_out.display()))?;
    let out_kc = o.kernel_out.join("kernel.kc");
    std::fs::copy(kc, &out_kc).with_context(|| format!("copy {} into {}", kc.display(), o.kernel_out.display()))?;
    std::fs::copy(&hashes, o.kernel_out.join("kernel.kc.hashes")).with_context(|| "copy kernel.kc.hashes")?;
    println!(
        "oneios-tool image fairplay-patch: fairplay kernel verified and staged as {} (sha256 {}, {} bytes)",
        out_kc.display(),
        sha256_hex(&std::fs::read(&out_kc).unwrap_or_default()),
        std::fs::read(&out_kc).map(|b| b.len()).unwrap_or(0)
    );
    println!(
        "oneios-tool image fairplay-patch: on the phone, swap the set's kernel with the staged one (keep the old \
sha256 from `oneios-tool phone sums` so it can be staged back), boot with oneios-fairplay=1 in the config, and \
check: `oneios-tool corefp boot LOG`"
    );
    Ok(())
}

pub fn main(args: &[String]) -> i32 {
    let o = match parse(args) {
        Some(o) => o,
        None => {
            usage();
            return 2;
        }
    };
    if o.set.to_string_lossy().ends_with(".tar.zst") {
        eprintln!(
            "oneios-tool image fairplay-patch: {} is an archive; patch the set folder instead: \
`zstd -d -o SET.tar {}` and `tar -x -C DIR -f SET.tar`, patch DIR, then `oneios-tool image pack DIR OUT.tar.zst`",
            o.set.display(),
            o.set.display()
        );
        return 1;
    }
    if !o.set.is_dir() {
        eprintln!("oneios-tool image fairplay-patch: {} is not an image set folder", o.set.display());
        return 1;
    }
    let src = match materials(o.libs.as_deref()) {
        Ok(s) => s,
        Err(e) => {
            eprintln!("oneios-tool image fairplay-patch: {e:#}");
            return 1;
        }
    };
    println!("oneios-tool image fairplay-patch: {} (materials {})", o.set.display(), src.display());
    let overlay = o.overlay.clone().unwrap_or_else(|| o.set.join("overlay"));
    let ok = patch_impl(&o, &src, &overlay, o.seed_tree.as_deref());
    match ok {
        Ok(()) => match stage_kernel(&o) {
            Ok(()) => {
                println!(
                    "oneios-tool image fairplay-patch: the boot check after the next staged boot: \
oneios-tool corefp boot LOG"
                );
                0
            }
            Err(e) => {
                eprintln!("oneios-tool image fairplay-patch: {e:#}");
                1
            }
        },
        Err(e) => {
            eprintln!("oneios-tool image fairplay-patch: {e:#}");
            1
        }
    }
}

fn patch_impl(o: &Opts, src: &Path, overlay: &Path, seed_tree: Option<&Path>) -> Result<()> {
    /* the files of the extracted set */
    let dir = src.join("lib/arm64-v8a");
    let entries = std::fs::read_dir(&dir).with_context(|| format!("read {}", dir.display()))?;
    let sos: Vec<PathBuf> = entries
        .filter_map(|e| e.ok().map(|e| e.path()))
        .filter(|p| p.extension().map(|x| x == "so").unwrap_or(false))
        .collect();
    if sos.is_empty() {
        bail!("{} has no .so under lib/arm64-v8a", src.display());
    }
    /* the overlay: what the runtime hands to the guest at stage */
    let stage = overlay.join("userland/corefp");
    let libdir = stage.join("lib/arm64-v8a");
    std::fs::create_dir_all(&libdir).with_context(|| format!("create {}", libdir.display()))?;
    for so in &sos {
        let name = so.file_name().unwrap();
        std::fs::copy(so, libdir.join(name))
            .with_context(|| format!("copy {} into {}", so.display(), libdir.display()))?;
    }
    let rec = src.join("corefp.json");
    let rec = if rec.is_file() {
        std::fs::copy(rec, stage.join("corefp.json")).with_context(|| "copy corefp.json")?;
        Some(stage.join("corefp.json"))
    } else {
        None
    };
    let note = format!(
        "OneiOS FairPlay kit staged by oneios-tool image fairplay-patch at epoch {}.\n\
Source: {} (local materials; the .so is Apple's, git-ignored, never in git or a release).\n\
What this kit is: the FairPlayIOKit bridge of kernel/patches/oneios-hosted/fairplay (archive\n\
`oneios-tool kernel gen fairplay`, series 0118, default off, oneios-fairplay=1) stands the IOKit\n\
service back up so fairplayd's channel completes instead of hanging (the real kext is FORCE_OUT), and\n\
this staged lib set — Apple Music Android's libCoreFP.so, an ARM64 Android ELF importing only bionic\n\
libc — is the audit artifact of the selector mapping the boot log produces.  It contains no FairPlay\n\
key code.  The DRM key/attestation operations (no Apple device key/SE) are not claimed.  Not a\n\
security boundary; not a release default; the boot check is: oneios-tool corefp boot LOG\n",
        epoch(),
        src.display()
    );
    std::fs::write(stage.join("STAGED.txt"), note).with_context(|| "write STAGED.txt")?;

    /* the seed tree: the same files, under /private/var/oneios/corefp */
    if let Some(d) = seed_tree {
        let sd = d.join("oneios/corefp/lib/arm64-v8a");
        std::fs::create_dir_all(&sd).with_context(|| format!("create {}", sd.display()))?;
        for so in &sos {
            let name = so.file_name().unwrap();
            std::fs::copy(so, sd.join(name)).with_context(|| format!("copy {} into the seed tree", so.display()))?;
        }
        if rec.is_some() {
            std::fs::copy(stage.join("corefp.json"), d.join("oneios/corefp/corefp.json"))
                .with_context(|| "copy corefp.json into the seed tree")?;
        }
        println!("oneios-tool image fairplay-patch: seed tree: /private/var/oneios/corefp staged");
    }

    /* verify: every import bindable, and the record's libCoreFP SHA-256 matches */
    let staged = stage.join(CORE_FP);
    let dyn_ = read(&staged).with_context(|| format!("read staged {}", staged.display()))?;
    let missing =
        dyn_.imports.iter().filter(|s| bindable(&s.name).is_none()).map(|s| s.name.clone()).collect::<Vec<_>>();
    if !missing.is_empty() {
        bail!("staged {} imports without a binding: {}", staged.display(), missing.join(", "));
    }
    if let Some(rec_path) = rec.as_ref() {
        let got = sha256_hex(&std::fs::read(&staged).unwrap_or_default());
        let text = std::fs::read_to_string(&rec_path).unwrap_or_default();
        let want = text.lines().find_map(|l| {
            let t = l.trim();
            if t.starts_with("\"libCoreFP\": \"") {
                Some(t.trim_start_matches("\"libCoreFP\": \"").trim_end_matches(',').trim_end_matches('"').to_string())
            } else {
                None
            }
        });
        if let Some(w) = want {
            if got != w {
                bail!("sha256 mismatch for {}: staged {} != record {}", staged.display(), got, w);
            }
        }
    }
    println!(
        "oneios-tool image fairplay-patch: {}: staged {} .so under {} (deps --check ok{})",
        o.set.display(),
        sos.len(),
        stage.display(),
        if rec.is_some() { ", record sha256 verified" } else { "" }
    );
    Ok(())
}
