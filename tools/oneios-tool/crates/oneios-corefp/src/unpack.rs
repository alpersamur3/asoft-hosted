//! `corefp unpack`: take the arm64 native libs out of an Apple Music APK (or
//! the XAPK bundle that holds it) into a runtime dir, exactly as they sit on a
//! device: `DIR/lib/arm64-v8a/*.so`.  The record `DIR/corefp.json` names the
//! source, the package when the XAPK's manifest has it, and libCoreFP.so's
//! SHA-256 (the file itself stays out of git: the tool writes into `inputs/`
//! or `out/`).  Uses the same zip reader the phone tools use.

use std::path::Path;

use anyhow::{bail, Context, Result};
use apk_info_zip::ZipEntry;

pub const CORE_FP: &str = "lib/arm64-v8a/libCoreFP.so";

fn sha256_hex(bytes: &[u8]) -> String {
    oneios_common::sha256_hex(bytes)
}

fn compression_name(c: &apk_info_zip::FileCompressionType) -> String {
    match c {
        apk_info_zip::FileCompressionType::Stored => "stored",
        apk_info_zip::FileCompressionType::Deflated => "deflated",
        apk_info_zip::FileCompressionType::StoredTampered => "stored (tampered marker)",
        apk_info_zip::FileCompressionType::DeflatedTampered => "deflated (tampered marker)",
    }
    .to_string()
}

/// Find the zip (the APK or one of the XAPK's members) that holds
/// `lib/arm64-v8a/libCoreFP.so`; the member's name ("") is the top zip, the
/// manifest is the XAPK's when it has one.
pub fn find_corefp(path: &Path) -> Result<(ZipEntry, String, Option<Vec<u8>>)> {
    let top = ZipEntry::open(path)
        .map_err(|e| anyhow::Error::new(e))
        .with_context(|| format!("{}: not a zip", path.display()))?;
    if top.contains(CORE_FP) {
        return Ok((top, String::new(), None));
    }
    /* an XAPK: a bundle of member APKs (its manifest.json may name the package) */
    let manifest = if top.contains("manifest.json") {
        match top.read("manifest.json") {
            Ok((bytes, _)) => Some(bytes),
            Err(_) => None,
        }
    } else {
        None
    };
    let names = top.namelist().collect::<Vec<_>>();
    for name in names {
        if !name.ends_with(".apk") {
            continue;
        }
        let nested = top
            .open_nested(name)
            .map_err(|e| anyhow::Error::new(e))
            .with_context(|| format!("{}: member {} is not a zip", path.display(), name))?;
        if nested.contains(CORE_FP) {
            return Ok((nested, name.to_string(), manifest));
        }
    }
    bail!("{}: no member holds {}", path.display(), CORE_FP);
}

pub fn main_impl(apk: &Path, dir: &Path) -> Result<()> {
    let (zip, member, manifest) = find_corefp(apk)?;
    let libdir = dir.join("lib/arm64-v8a");
    std::fs::create_dir_all(&libdir).with_context(|| format!("create {}", libdir.display()))?;
    let mut files: Vec<String> = Vec::new();
    let mut fp_bytes: Option<Vec<u8>> = None;
    for name in zip.namelist() {
        if !name.starts_with("lib/arm64-v8a/") || name.ends_with('/') {
            continue; /* only the files; a zip may list its directories */
        }
        let (bytes, compression) =
            zip.read(name).map_err(|e| anyhow::Error::new(e)).with_context(|| format!("read {}", name))?;
        if name == CORE_FP {
            fp_bytes = Some(bytes.clone());
        }
        let file_name = name.rsplit('/').next().unwrap_or(name);
        std::fs::write(libdir.join(file_name), bytes)
            .with_context(|| format!("write {}", libdir.join(file_name).display()))?;
        files.push(name.to_string());
        if compression != apk_info_zip::FileCompressionType::Stored {
            println!("corefp: note: {} is {} in the zip", name, compression_name(&compression));
        }
    }
    if fp_bytes.is_none() {
        bail!("{}: found {} but could not read it", apk.display(), CORE_FP);
    }
    /* the record: the source, the package (from the XAPK manifest), the hashes */
    let mut rec = oneios_common::json::Value::dict();
    rec.set("source", oneios_common::json::Value::str(apk.to_string_lossy()));
    if !member.is_empty() {
        rec.set("member", oneios_common::json::Value::str(member));
    }
    if let Some(m) = manifest {
        let text = String::from_utf8_lossy(&m);
        if let Some(pkg) = json_get(&text, "package_name") {
            rec.set("package", oneios_common::json::Value::str(pkg));
        }
        if let Some(vn) = json_get(&text, "version_name") {
            rec.set("version_name", oneios_common::json::Value::str(vn));
        }
        if let Some(vc) = json_get(&text, "version_code") {
            rec.set("version_code", oneios_common::json::Value::str(vc));
        }
    }
    rec.set("libCoreFP", oneios_common::json::Value::str(sha256_hex(&fp_bytes.unwrap())));
    let mut list = oneios_common::json::Value::list();
    for f in &files {
        list.push(oneios_common::json::Value::str(f.clone()));
    }
    rec.set("files", list);
    let record = dir.join("corefp.json");
    std::fs::write(&record, oneios_common::json::dumps(&rec, Some(2), false))
        .with_context(|| format!("write {}", record.display()))?;
    println!(
        "corefp: unpacked {} into {}/lib/arm64-v8a ({} files, record {})",
        apk.display(),
        dir.display(),
        files.len(),
        record.display()
    );
    Ok(())
}

/// Pull `"key": "value"` out of a small JSON text (the XAPK manifest), without
/// a full JSON parse.
fn json_get(text: &str, key: &str) -> Option<String> {
    let needle = format!("\"{key}\":");
    let i = text.find(&needle).map(|i| i + needle.len()).unwrap_or(0);
    if i == 0 {
        return None;
    }
    let rest = text[i..].trim_start();
    if rest.starts_with('"') {
        let inner = &rest[1..];
        let end = inner.find('"').unwrap_or(inner.len());
        Some(inner[..end].to_string())
    } else {
        let end = rest.find(&[',', '}']).unwrap_or(rest.len());
        Some(rest[..end].trim().to_string())
    }
}

pub fn main(apk: &Path, dir: &Path) -> i32 {
    match main_impl(apk, dir) {
        Ok(()) => 0,
        Err(e) => {
            eprintln!("oneios-tool corefp unpack: {e:#}");
            1
        }
    }
}
