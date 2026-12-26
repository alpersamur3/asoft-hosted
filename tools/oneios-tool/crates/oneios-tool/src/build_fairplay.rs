//! Local-only FairPlay/CoreFP kit preparation. Kernel and image wiring stay in
//! their own commands; this validates the guest's pinned materials and emits a
//! manifest that those commands can consume without downloading anything.
use std::fs;
use std::path::{Path, PathBuf};

use clap::Args;
use oneios_common::job;
use oneios_corefp::{elf, unpack};
use serde_json::json;

use super::Result;

const CORE_FP: &str = "lib/arm64-v8a/libCoreFP.so";

#[derive(Args)]
pub struct Options {
    /// Extracted CoreFP directory or pinned APK/XAPK (default: COREFP_SRC,
    /// inputs/corefp, then out/corefp).
    #[arg(long)]
    pub(super) source: Option<PathBuf>,
    /// Manifest destination (default: out/fairplay-kit.json).
    #[arg(long)]
    pub(super) out: Option<PathBuf>,
}

pub fn prepare(root: &Path, source: Option<&Path>, manifest: Option<&Path>) -> Result<PathBuf> {
    job::step("FairPlay local kit");
    let explicit = source.map(Path::to_path_buf).or_else(|| std::env::var_os("COREFP_SRC").map(PathBuf::from));
    let candidates: Vec<PathBuf> = match explicit {
        Some(path) => vec![path],
        None => vec![root.join("inputs/corefp"), root.join("out/corefp")],
    };
    let mut missing = Vec::new();
    let mut kit = None;
    for candidate in candidates {
        if candidate.is_dir() && candidate.join(CORE_FP).is_file() {
            kit = Some(candidate);
            break;
        }
        let archive = if candidate.is_file() {
            Some(candidate.clone())
        } else if candidate.is_dir() {
            let mut archives: Vec<PathBuf> = fs::read_dir(&candidate)?
                .filter_map(|entry| entry.ok().map(|entry| entry.path()))
                .filter(|path| {
                    path.is_file()
                        && path.extension().is_some_and(|extension| {
                            matches!(extension.to_string_lossy().as_ref(), "apk" | "apkm" | "xapk")
                        })
                })
                .collect();
            archives.sort();
            match archives.len() {
                0 => None,
                1 => archives.pop(),
                _ => {
                    return Err(format!(
                        "FairPlay kit: {} has multiple APK/XAPK files; select one with --fairplay-source",
                        candidate.display()
                    )
                    .into());
                }
            }
        } else {
            None
        };
        if let Some(archive) = archive {
            let destination = root.join("out/corefp");
            unpack::main_impl(&archive, &destination)?;
            kit = Some(destination);
            break;
        }
        missing.push(candidate.display().to_string());
    }
    let kit = kit.ok_or_else(|| {
        format!(
            "FairPlay kit is required by default: no local CoreFP materials at {}; use --no-fairplay to omit it explicitly, or extract a pinned APK with oneios-tool corefp unpack APK inputs/corefp",
            missing.join(", ")
        )
    })?;
    let kit = kit.canonicalize()?;
    let corefp = kit.join(CORE_FP);
    let bytes = fs::read(&corefp)?;
    if bytes.is_empty() {
        return Err(format!("FairPlay kit: {} is empty", corefp.display()).into());
    }
    elf::read(&corefp)?;
    let mut libraries: Vec<String> = fs::read_dir(kit.join("lib/arm64-v8a"))?
        .filter_map(|entry| entry.ok())
        .map(|entry| entry.path())
        .filter(|path| path.extension().is_some_and(|extension| extension == "so"))
        .map(|path| path.file_name().unwrap().to_string_lossy().into_owned())
        .collect();
    libraries.sort();
    let manifest = manifest.map(Path::to_path_buf).unwrap_or_else(|| root.join("out/fairplay-kit.json"));
    if let Some(parent) = manifest.parent() {
        fs::create_dir_all(parent)?;
    }
    let record = json!({
        "source": kit,
        "corefp": corefp,
        "sha256": oneios_common::sha256_hex(&bytes),
        "bytes": bytes.len(),
        "libraries": libraries,
        "network": false,
        "kernel_wiring": "oneios-tool kernel gen fairplay / image fairplay-patch (owned by the kernel/image build)",
    });
    let mut encoded = serde_json::to_vec_pretty(&record)?;
    encoded.push(b'\n');
    fs::write(&manifest, encoded)?;
    println!(
        "fairplay: local kit verified ({} libraries, CoreFP SHA-256 {}); manifest {}",
        record["libraries"].as_array().unwrap().len(),
        record["sha256"].as_str().unwrap(),
        manifest.display()
    );
    Ok(manifest)
}
