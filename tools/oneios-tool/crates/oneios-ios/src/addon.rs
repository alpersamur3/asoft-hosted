//! NGPUADD2 boot addons, including the explicitly namespaced OneiOS service addon.
//!
//! Every file is installed by the kernel below `/private/var/ngpu`. A service addon carries only
//! `oneios/services.d/NAME.conf`, `oneios/enabled/NAME`, payload below `oneios/sapd/`, and optionally the one
//! signed arm64e `oneios/bin/oneios-init`; hosted 0121 unions those four directories over their counterparts below
//! `/private/var/oneios`. It never carries or writes an Apple OS path. Metal (`addons/`) and camera (`camera/`) files
//! remain independent and may share the same sidecar.

use anyhow::{anyhow, bail, Context, Result};
use std::collections::BTreeSet;
use std::io::{Read, Write};
use std::path::{Path, PathBuf};

/// The sidecar's limit in xnuhost.
pub const ADDON_MAX: usize = 64 << 20;
const FILES_MAX: usize = 4096;
const NAME_MAX: usize = 160;
const FILE_MAX: u64 = i32::MAX as u64;

/// A file of a sidecar: its name below `/private/var/ngpu`, its mode and its bytes.
pub type AddonFile = (String, u32, Vec<u8>);

/// The executables a service addon may place under `oneios/bin/`.
pub const SERVICE_MANAGER: &str = "oneios/bin/oneios-init";
pub const SERVICE_OSLOG: &str = "oneios/bin/oneios-oslog";

/// The 3 in-tree OneiOS compatibility shim dylibs packed under `addons/` (hosted 0031).
pub const COMPAT_DYLIBS: [&str; 3] =
    ["liboneios-appleid.dylib", "liboneios-activation.dylib", "liboneios-location.dylib"];

/// The in-tree FairPlay daemon companion, not Apple's FairPlay executable.
pub const FAIRPLAY_COMPAT_DYLIB: &str = "liboneios-fairplay.dylib";

fn service_leaf(name: &str) -> bool {
    !name.is_empty()
        && name.len() < 48
        && !name.starts_with('.')
        && name.bytes().all(|b| b.is_ascii_alphanumeric() || matches!(b, b'-' | b'_' | b'.'))
}

fn payload_part(part: &str) -> bool {
    !part.is_empty()
        && !part.starts_with('.')
        && part.bytes().all(|b| b.is_ascii_alphanumeric() || matches!(b, b'-' | b'_' | b'.'))
}

/// Validate a file in the OneiOS service namespace. This mirrors hosted 0121's pre-write kernel check.
pub fn validate_service_file(name: &str, mode: u32, size: u64) -> Result<()> {
    let Some(relative) = name.strip_prefix("oneios/") else {
        bail!("{name}: not in the OneiOS service namespace");
    };
    if let Some(leaf) = relative.strip_prefix("services.d/") {
        let Some(base) = leaf.strip_suffix(".conf") else {
            bail!("{name}: a service configuration must be services.d/NAME.conf");
        };
        if !service_leaf(base) || base.contains('/') {
            bail!("{name}: not a service name accepted by oneios-init");
        }
        if mode != 0o644 || size == 0 {
            bail!("{name}: a service configuration must be non-empty, root-owned mode 0644");
        }
    } else if let Some(leaf) = relative.strip_prefix("enabled/") {
        if !service_leaf(leaf) || leaf.contains('/') {
            bail!("{name}: not a service name accepted by oneios-init");
        }
        if mode != 0o644 || size != 0 {
            bail!("{name}: an enabled marker must be empty mode 0644");
        }
    } else if relative == "bin/oneios-init" || relative == "bin/oneios-oslog" {
        if mode != 0o755 || size == 0 {
            bail!("{name}: a service binary under oneios/bin/ must be non-empty mode 0755");
        }
    } else if let Some(payload) = relative.strip_prefix("sapd/") {
        if payload.is_empty() || !payload.split('/').all(payload_part) {
            bail!("{name}: unsafe sapd payload path");
        }
        if !matches!(mode, 0o644 | 0o755) {
            bail!("{name}: sapd payload mode must be 0644 or 0755");
        }
    } else {
        bail!("{name}: only oneios/services.d, oneios/enabled, oneios/sapd, oneios/bin/oneios-init and oneios/bin/oneios-oslog are service addon paths");
    }
    Ok(())
}

/// Validate a service file's bytes as well as its path and metadata. In particular, binaries under `oneios/bin/` are
/// not arbitrary executable slots: every slice must be a signed arm64e Mach-O, whose CDHash [`cdhashes`] then emits
/// for owner trust.
pub fn validate_service_data(name: &str, mode: u32, data: &[u8]) -> Result<()> {
    validate_service_file(name, mode, data.len() as u64)?;
    if name == SERVICE_MANAGER || name == SERVICE_OSLOG {
        let slices =
            oneios_tweaks::macho::describe(data).map_err(|e| anyhow!("{name}: not a signed arm64e Mach-O: {e}"))?;
        if slices.is_empty() || slices.iter().any(|slice| slice.arch != "arm64e") {
            bail!("{name}: every Mach-O slice must be arm64e");
        }
    }
    Ok(())
}

/// The checks made before a sidecar is packed or accepted, including the service namespace's stricter rules.
pub fn validate_file(name: &str, mode: u32, size: u64) -> Result<()> {
    let bytes = name.as_bytes();
    if bytes.len() < 2 || bytes.len() >= NAME_MAX || name.starts_with('/') || name.contains("..") || bytes.contains(&0)
    {
        bail!("{name:?}: invalid addon path");
    }
    if mode & !0o777 != 0 {
        bail!("{name}: mode {mode:o} has bits outside 0777");
    }
    if size > FILE_MAX {
        bail!("{name}: {size} bytes is over the kernel's per-file limit");
    }
    if name.starts_with("oneios/") {
        validate_service_file(name, mode, size)?;
    }
    Ok(())
}

fn pad(value: &mut Vec<u8>) {
    let n = (8 - value.len() % 8) % 8;
    value.extend(std::iter::repeat_n(0u8, n));
}

/// Pack files as NGPUADD2: header, then each file's metadata, NUL-terminated name and zlib stream, each padded to 8.
pub fn pack(files: &[AddonFile]) -> Result<Vec<u8>> {
    if files.is_empty() || files.len() > FILES_MAX {
        bail!("an addon must hold 1..={FILES_MAX} files");
    }
    let mut names = BTreeSet::new();
    let mut body = Vec::new();
    for (name, mode, data) in files {
        validate_file(name, *mode, data.len() as u64)?;
        if name.starts_with("oneios/") {
            validate_service_data(name, *mode, data)?;
        }
        if !names.insert(name) {
            bail!("{name}: duplicate addon path");
        }
        let mut encoded = name.as_bytes().to_vec();
        encoded.push(0);
        let mut z = flate2::write::ZlibEncoder::new(Vec::new(), flate2::Compression::new(9));
        z.write_all(data)?;
        let mut packed = z.finish()?;
        if packed.len() as u64 > FILE_MAX {
            bail!("{name}: compressed bytes are over the kernel's per-file limit");
        }
        body.extend((encoded.len() as u32).to_le_bytes());
        body.extend(mode.to_le_bytes());
        body.extend((data.len() as u64).to_le_bytes());
        body.extend((packed.len() as u64).to_le_bytes());
        pad(&mut encoded);
        pad(&mut packed);
        body.extend(encoded);
        body.extend(packed);
    }
    let total = 24usize.checked_add(body.len()).ok_or_else(|| anyhow!("addon size overflow"))?;
    if total > ADDON_MAX {
        bail!("{total} bytes: over xnuhost's 64 MiB limit for the sidecar");
    }
    let mut blob = b"NGPUADD2".to_vec();
    blob.extend((files.len() as u32).to_le_bytes());
    blob.extend(0u32.to_le_bytes());
    blob.extend((total as u64).to_le_bytes());
    blob.extend(body);
    Ok(blob)
}

fn up8(n: usize) -> Result<usize> {
    n.checked_add(7).map(|v| v & !7).ok_or_else(|| anyhow!("addon offset overflow"))
}

/// Read and fully validate an NGPUADD2 sidecar. Unlike a staging-only magic check, this rejects truncated metadata,
/// interior NULs, bad paths and modes, trailing bytes, over-size output and a zlib stream that does not consume its record.
pub fn read(blob: &[u8]) -> Result<Vec<AddonFile>> {
    if blob.len() < 24 || blob.get(..8) != Some(b"NGPUADD2".as_slice()) {
        bail!("not NGPUADD2");
    }
    let word = |at: usize| -> Result<u32> {
        let bytes = blob
            .get(at..at.checked_add(4).ok_or_else(|| anyhow!("addon offset overflow"))?)
            .ok_or_else(|| anyhow!("cut at {at}"))?;
        Ok(u32::from_le_bytes(bytes.try_into().expect("four bytes")))
    };
    let quad = |at: usize| -> Result<u64> {
        let bytes = blob
            .get(at..at.checked_add(8).ok_or_else(|| anyhow!("addon offset overflow"))?)
            .ok_or_else(|| anyhow!("cut at {at}"))?;
        Ok(u64::from_le_bytes(bytes.try_into().expect("eight bytes")))
    };
    let count = word(8)? as usize;
    if count == 0 || count > FILES_MAX || word(12)? != 0 || quad(16)? != blob.len() as u64 {
        bail!("invalid NGPUADD2 header");
    }
    let mut at = 24usize;
    let mut out = Vec::with_capacity(count);
    let mut names = BTreeSet::new();
    for index in 0..count {
        let nlen = word(at)? as usize;
        let mode = word(at.checked_add(4).ok_or_else(|| anyhow!("addon offset overflow"))?)?;
        let size = quad(at.checked_add(8).ok_or_else(|| anyhow!("addon offset overflow"))?)?;
        let packed = quad(at.checked_add(16).ok_or_else(|| anyhow!("addon offset overflow"))?)?;
        at = at.checked_add(24).ok_or_else(|| anyhow!("addon offset overflow"))?;
        if !(2..=NAME_MAX).contains(&nlen) || packed == 0 || packed > FILE_MAX {
            bail!("file {index}: invalid name or compressed size");
        }
        let name_padded = up8(nlen)?;
        let packed_len =
            usize::try_from(packed).map_err(|_| anyhow!("file {index}: compressed size does not fit the host"))?;
        let packed_padded = up8(packed_len)?;
        let name_bytes = blob
            .get(at..at.checked_add(nlen).ok_or_else(|| anyhow!("addon offset overflow"))?)
            .ok_or_else(|| anyhow!("file {index}: cut name"))?;
        if name_bytes[nlen - 1] != 0 || name_bytes[..nlen - 1].contains(&0) {
            bail!("file {index}: name is not one NUL-terminated string");
        }
        let name = std::str::from_utf8(&name_bytes[..nlen - 1])
            .map_err(|_| anyhow!("file {index}: name is not UTF-8"))?
            .to_string();
        validate_file(&name, mode, size)?;
        if !names.insert(name.clone()) {
            bail!("{name}: duplicate addon path");
        }
        at = at.checked_add(name_padded).ok_or_else(|| anyhow!("addon offset overflow"))?;
        let compressed = blob
            .get(at..at.checked_add(packed_len).ok_or_else(|| anyhow!("addon offset overflow"))?)
            .ok_or_else(|| anyhow!("{name}: cut zlib stream"))?;
        let mut decoder = flate2::read::ZlibDecoder::new(compressed);
        let mut data = Vec::with_capacity(usize::try_from(size).unwrap_or(0).min(16 << 20));
        decoder
            .by_ref()
            .take(size + 1)
            .read_to_end(&mut data)
            .with_context(|| format!("{name}: invalid zlib stream"))?;
        if data.len() as u64 != size || decoder.total_in() != packed {
            bail!("{name}: unpacked size or compressed stream length is wrong");
        }
        if name.starts_with("oneios/") {
            validate_service_data(&name, mode, &data)?;
        }
        out.push((name, mode, data));
        at = at.checked_add(packed_padded).ok_or_else(|| anyhow!("addon offset overflow"))?;
        if at > blob.len() {
            bail!("file {index}: cut padded record");
        }
    }
    if at != blob.len() {
        bail!("{} trailing bytes after the addon's files", blob.len() - at);
    }
    Ok(out)
}

/// The CDHash list of every signed Mach-O in these files, as `ios addon`'s `OUTPUT.cdhashes` writes it.
pub fn cdhashes(files: &[AddonFile]) -> String {
    let mut out = String::new();
    for (name, _, data) in files {
        if let Ok(slices) = oneios_tweaks::macho::describe(data) {
            for slice in slices {
                out += &format!("{} {name}\n", slice.cdhash);
            }
        }
    }
    out
}

fn require_cdhash(files: &[AddonFile], ledger: &str, path: &str) -> Result<()> {
    let (_, _, data) = files.iter().find(|(name, _, _)| name == path).context("missing archive member")?;
    let slices = oneios_tweaks::macho::describe(data).map_err(|e| anyhow!("invalid signed Mach-O: {e}"))?;
    let [slice] = slices.as_slice() else {
        bail!("expected exactly one signed Mach-O slice");
    };
    let mut rows = ledger.lines().filter_map(|line| {
        let mut fields = line.split_ascii_whitespace();
        let hash = fields.next()?;
        (fields.next()? == path).then_some((hash, fields.next()))
    });
    if rows.next() != Some((slice.cdhash.as_str(), None)) || rows.next().is_some() {
        bail!("CDHash is missing, duplicated, or differs from the archive member");
    }
    Ok(())
}

fn check_patch(ledger: &serde_json::Value, path: &str, digest: &str) -> Result<()> {
    let mut patches = ledger["patches"]
        .as_array()
        .context("kernel record has no patch list")?
        .iter()
        .filter(|item| item["path"].as_str() == Some(path));
    if patches.next().and_then(|item| item["sha256"].as_str()) != Some(digest) || patches.next().is_some() {
        bail!("patch record missing, duplicated, or stale");
    }
    Ok(())
}

/// Both required release kernels, allowing either build at `kernel/` and the other at `kernel/<build>/`.
/// Read the default's provenance, but never infer the required set from the directories that happen to exist:
/// that would let an incomplete release omit a kernel and its authentication checks altogether.
fn kernel_dirs(stage: &Path) -> Result<Vec<(String, PathBuf)>> {
    use std::fs;
    let kernel = stage.join("kernel");
    let read_profile = |dir: &Path| -> Result<String> {
        let path = dir.join("xnu.macho.build.json");
        let value: serde_json::Value =
            serde_json::from_slice(&fs::read(&path).with_context(|| path.display().to_string())?)
                .with_context(|| path.display().to_string())?;
        value["profile"]
            .as_str()
            .map(str::to_string)
            .with_context(|| format!("{}: missing kernel profile", path.display()))
    };
    let profiles = [("24A446", "ios-27.0.1-24A446"), ("24B156", "ios-27.2.1-24B156")];
    let default_profile = read_profile(&kernel)?;
    if !profiles.iter().any(|(_, profile)| *profile == default_profile) {
        bail!("unsupported default kernel profile {default_profile:?}");
    }
    profiles
        .into_iter()
        .map(|(build, profile)| {
            let dir = if profile == default_profile { kernel.clone() } else { kernel.join(build) };
            if read_profile(&dir)? != profile {
                bail!("{}: expected kernel profile {profile}", dir.display());
            }
            Ok((build.to_string(), dir))
        })
        .collect()
}

/// Read-only release validation; this neither installs add-ons nor changes guest policy.
pub fn check_release(stage: &Path, source: &Path) -> Result<()> {
    use sha2::{Digest, Sha256};
    use std::fs;
    let mut failed = false;
    for (build, dir) in kernel_dirs(stage)? {
        let mut report = |name: &str, result: Result<()>| match result {
            Ok(()) => println!("auth add-on {build}: INCLUDED {name}"),
            Err(e) => {
                failed = true;
                eprintln!("auth add-on {build}: SKIPPED {name} ({e:#})");
            }
        };
        let record = (|| -> Result<serde_json::Value> {
            Ok(serde_json::from_slice(&fs::read(dir.join("xnu.macho.build.json"))?)?)
        })();
        for patch in ["0118-fairplayiokit.patch", "0124-sapd-dyld-inject.patch"] {
            let path = format!("kernel/patches/oneios-hosted/{patch}");
            let result = (|| -> Result<()> {
                let ledger = record.as_ref().map_err(|e| anyhow!("invalid kernel record: {e:#}"))?;
                let digest = format!("{:x}", Sha256::digest(fs::read(source.join(&path))?));
                check_patch(ledger, &path, &digest)
            })();
            report(&format!("kernel patch {patch}"), result);
        }
        let bundle = (|| -> Result<_> {
            let archive = fs::File::open(dir.join("gpuaddon"))?;
            let mut bytes = Vec::new();
            archive.take(ADDON_MAX as u64 + 1).read_to_end(&mut bytes)?;
            if bytes.len() > ADDON_MAX {
                bail!("boot add-on exceeds the runtime size limit");
            }
            Ok((read(&bytes)?, fs::read_to_string(dir.join("gpuaddon.cdhashes"))?))
        })();
        for name in COMPAT_DYLIBS.into_iter().chain([FAIRPLAY_COMPAT_DYLIB]) {
            let result = bundle
                .as_ref()
                .map_err(|e| anyhow!("invalid add-on pair: {e:#}"))
                .and_then(|(files, ledger)| require_cdhash(files, ledger, &format!("addons/{name}")));
            report(name, result);
        }
    }
    println!(
        "auth add-on: standalone SAPD, Apple binaries, and Apple asset caches are not part of this public package"
    );
    if failed {
        bail!("incomplete or mismatched release add-ons");
    }
    Ok(())
}

/// Write a sidecar and its `.cdhashes` companion, both through an atomic rename.
pub fn write(output: &Path, files: &[AddonFile]) -> Result<(Vec<u8>, String)> {
    let blob = pack(files)?;
    let hashes = cdhashes(files);
    oneios_common::atomic_write(output, &blob).with_context(|| output.display().to_string())?;
    let list = Path::new(&format!("{}.cdhashes", output.display())).to_path_buf();
    oneios_common::atomic_write(&list, hashes.as_bytes()).with_context(|| list.display().to_string())?;
    Ok((blob, hashes))
}

/// Merge disjoint addon file sets, retaining their order. Duplicate paths are refused rather than silently choosing
/// one payload; in particular a service addon never displaces Metal or camera files.
pub fn merge(existing: &[AddonFile], added: &[AddonFile]) -> Result<Vec<AddonFile>> {
    let mut files = existing.to_vec();
    files.extend_from_slice(added);
    let mut names = BTreeSet::new();
    for (name, _, _) in &files {
        if !names.insert(name) {
            bail!("{name}: duplicate path while merging addons");
        }
    }
    Ok(files)
}

/// `ios addon --merge ADDON --replace`: drop from `existing` every file whose path one of `added` brings, and with
/// `whole_camera` every `camera/` file (hosted 0090's folder holds only the capture plug-in, so a rebuilt plug-in
/// replaces all of it, stale names included). The names dropped, in order. Used to rebuild one component of a staged
/// addon (Boot 15, 2026-12-06: a camera fix over the Metal + camera + sapd sidecar) without assembling it again.
pub fn replace(existing: &mut Vec<AddonFile>, added: &[AddonFile], whole_camera: bool) -> Vec<String> {
    let new: BTreeSet<&str> = added.iter().map(|(name, _, _)| name.as_str()).collect();
    let mut dropped = Vec::new();
    existing.retain(|(name, _, _)| {
        let out = new.contains(name.as_str()) || (whole_camera && name.starts_with("camera/"));
        if out {
            dropped.push(name.clone());
        }
        !out
    });
    dropped
}

/// Read a service tree laid out as `TREE/oneios/{services.d,enabled,sapd,bin}` into sidecar files. Symlinks and every
/// path outside the service namespaces (including any `bin` file other than `oneios-init`) are refused.
pub fn service_tree_files(tree: &Path) -> Result<Vec<AddonFile>> {
    fn walk(dir: &Path, relative: &str, out: &mut Vec<AddonFile>) -> Result<()> {
        let mut entries: Vec<_> =
            std::fs::read_dir(dir).with_context(|| dir.display().to_string())?.collect::<std::io::Result<Vec<_>>>()?;
        entries.sort_by_key(|e| e.file_name());
        for entry in entries {
            let name = entry.file_name().to_string_lossy().into_owned();
            let rel = if relative.is_empty() { name } else { format!("{relative}/{name}") };
            let path = entry.path();
            let meta = std::fs::symlink_metadata(&path).with_context(|| path.display().to_string())?;
            if meta.file_type().is_symlink() {
                bail!("{}: symlinks are not service addon files", path.display());
            }
            if meta.is_dir() {
                walk(&path, &rel, out)?;
            } else if meta.is_file() {
                use std::os::unix::fs::PermissionsExt;
                let mode = if meta.permissions().mode() & 0o111 != 0 { 0o755 } else { 0o644 };
                let data = std::fs::read(&path).with_context(|| path.display().to_string())?;
                validate_service_data(&rel, mode, &data)?;
                out.push((rel, mode, data));
            } else {
                bail!("{}: not a regular service addon file", path.display());
            }
        }
        Ok(())
    }
    let root = tree.join("oneios");
    let root_meta = std::fs::symlink_metadata(&root).with_context(|| root.display().to_string())?;
    if !root_meta.is_dir() {
        bail!("{}: not a real service directory (or is a symlink)", root.display());
    }
    let mut files = Vec::new();
    walk(&root, "oneios", &mut files)?;
    if files.is_empty() {
        bail!("{}: no service addon files", root.display());
    }
    Ok(files)
}

/// Read the 3 OneiOS compatibility shim dylibs (`liboneios-{appleid,activation,location}.dylib`) from `dir`
/// for packing under `addons/` (hosted 0031). Every expected dylib must be present and carry a valid Mach-O
/// code signature (verified via `oneios_tweaks::macho::describe`) so a partial or unsigned build fails loudly.
/// The FairPlay companion is optional for older manual add-ons, but required for a normal release.
pub fn compat_files(dir: &Path) -> Result<Vec<AddonFile>> {
    let mut files = Vec::with_capacity(COMPAT_DYLIBS.len() + 1);
    for name in COMPAT_DYLIBS.into_iter().chain([FAIRPLAY_COMPAT_DYLIB]) {
        let path = dir.join(name);
        let data = match std::fs::read(&path) {
            Err(e) if name == FAIRPLAY_COMPAT_DYLIB && e.kind() == std::io::ErrorKind::NotFound => continue,
            result => result.with_context(|| {
                format!("{}: cannot read compat dylib (run `oneios-tool build guest compat` first)", path.display())
            })?,
        };
        let slices = oneios_tweaks::macho::describe(&data)
            .map_err(|e| anyhow!("{}: not a signed Mach-O: {e}", path.display()))?;
        if slices.is_empty() || slices.iter().any(|slice| slice.cdhash.is_empty()) {
            bail!("{}: Mach-O has no signed slices", path.display());
        }
        files.push((format!("addons/{name}"), 0o755, data));
    }
    Ok(files)
}

#[cfg(test)]
mod tests {
    use super::*;
    use sha2::Digest;

    fn file(name: &str, data: &[u8]) -> AddonFile {
        (name.into(), 0o644, data.to_vec())
    }

    /// A minimal signed Mach-O, with one SHA-256 code directory; no Apple bytes or external signing tool.
    fn signed_macho(arm64e: bool) -> Vec<u8> {
        let payload = b"oneios-init test code";
        let ident = b"org.oneios.test.oneios-init\0";
        let hash_offset = 44 + ident.len() as u32;
        let code_hash = sha2::Sha256::digest(payload).to_vec();
        let mut fields = Vec::new();
        for value in [0x20400u32, 0x2, hash_offset, 44, 0, 1, payload.len() as u32] {
            fields.extend_from_slice(&value.to_be_bytes());
        }
        fields.extend_from_slice(&[32, 2, 0, 12]);
        fields.extend_from_slice(&0u32.to_be_bytes());
        let mut directory = vec![0xFADE0C02u32.to_be_bytes().as_slice()].concat();
        directory.extend_from_slice(&((8 + fields.len() + ident.len() + code_hash.len()) as u32).to_be_bytes());
        directory.extend_from_slice(&fields);
        directory.extend_from_slice(ident);
        directory.extend_from_slice(&code_hash);
        let mut signature = Vec::new();
        for value in [0xFADE0CC0u32, 20 + directory.len() as u32, 1, 0, 20] {
            signature.extend_from_slice(&value.to_be_bytes());
        }
        signature.extend_from_slice(&directory);
        let build: Vec<u8> = [0x32u32, 24, 2, 27 << 16, 27 << 16, 0].into_iter().flat_map(u32::to_le_bytes).collect();
        let commands_size = build.len() as u32 + 16;
        let signature_offset = 32 + commands_size + payload.len() as u32;
        let subtype = if arm64e { 0x8000_0002u32 } else { 0 };
        let mut data = Vec::new();
        for value in [0xFEEDFACFu32, 0x0100000C, subtype, 2, 2, commands_size, 0, 0] {
            data.extend_from_slice(&value.to_le_bytes());
        }
        data.extend_from_slice(&build);
        for value in [0x1Du32, 16, signature_offset, signature.len() as u32] {
            data.extend_from_slice(&value.to_le_bytes());
        }
        data.extend_from_slice(payload);
        data.extend_from_slice(&signature);
        data
    }

    #[test]
    fn release_cdhash_checks_real_archive_members() {
        let path = "addons/test.dylib";
        let files = read(&pack(&[file(path, &signed_macho(true))]).unwrap()).unwrap();
        let ledger = cdhashes(&files);
        assert!(!ledger.is_empty());
        assert!(require_cdhash(&files, &ledger, path).is_ok());
        assert!(require_cdhash(&[], &ledger, path).is_err());
        assert!(require_cdhash(&[file(path, b"not Mach-O")], &ledger, path).is_err());
        assert!(require_cdhash(&files, "", path).is_err());
        assert!(require_cdhash(&files, &format!("{} {path}", "0".repeat(40)), path).is_err());
        assert!(require_cdhash(&files, &ledger.repeat(2), path).is_err());
        assert!(read(b"mock archive with a plausible hash list").is_err());
    }

    #[test]
    fn release_checks_both_archives_against_their_own_lists() {
        use std::fs;
        let root = std::env::temp_dir().join(format!("oneios-release-addon-{}", std::process::id()));
        let source = root.join("source");
        let stage = root.join("runtime");
        let kernel = stage.join("kernel");
        let secondary = kernel.join("24B156");
        let patches = source.join("kernel/patches/oneios-hosted");
        fs::create_dir_all(&patches).unwrap();
        fs::create_dir_all(&secondary).unwrap();
        let records: Vec<_> = ["0118-fairplayiokit.patch", "0124-sapd-dyld-inject.patch"]
            .into_iter()
            .map(|name| {
                fs::write(patches.join(name), name).unwrap();
                serde_json::json!({
                    "path": format!("kernel/patches/oneios-hosted/{name}"),
                    "sha256": format!("{:x}", sha2::Sha256::digest(name.as_bytes())),
                })
            })
            .collect();
        let files: Vec<_> = COMPAT_DYLIBS
            .into_iter()
            .chain([FAIRPLAY_COMPAT_DYLIB])
            .map(|name| file(&format!("addons/{name}"), &signed_macho(true)))
            .collect();
        let bytes = pack(&files).unwrap();
        let ledger = cdhashes(&files);
        for (dir, profile) in [(&kernel, "ios-27.0.1-24A446"), (&secondary, "ios-27.2.1-24B156")] {
            fs::write(
                dir.join("xnu.macho.build.json"),
                serde_json::json!({"profile":profile,"patches":records}).to_string(),
            )
            .unwrap();
            fs::write(dir.join("gpuaddon"), &bytes).unwrap();
            fs::write(dir.join("gpuaddon.cdhashes"), &ledger).unwrap();
        }
        assert!(check_release(&stage, &source).is_ok());
        // A genuine archive and an intact list from another build are not interchangeable.
        let mut other = files.clone();
        let signature_id = b"org.oneios.test.oneios-init";
        let at = other[0].2.windows(signature_id.len()).position(|s| s == signature_id).unwrap();
        other[0].2[at] = b'x';
        assert_ne!(cdhashes(&other), ledger);
        fs::write(secondary.join("gpuaddon"), pack(&other).unwrap()).unwrap();
        assert!(check_release(&stage, &source).is_err());
        fs::write(secondary.join("gpuaddon"), pack(&files[..files.len() - 1]).unwrap()).unwrap();
        assert!(check_release(&stage, &source).is_err());
        fs::write(secondary.join("gpuaddon"), b"mock").unwrap();
        assert!(check_release(&stage, &source).is_err());
        fs::write(secondary.join("gpuaddon"), &bytes).unwrap();
        fs::write(secondary.join("xnu.macho.build.json"), "{}").unwrap();
        assert!(check_release(&stage, &source).is_err());

        // Switching the default preserves both required builds, and neither can borrow the other's provenance.
        let record = |profile: &str| serde_json::json!({"profile":profile,"patches":records}).to_string();
        fs::write(secondary.join("xnu.macho.build.json"), record("ios-27.0.1-24A446")).unwrap();
        assert!(check_release(&stage, &source).is_err());
        let secondary = {
            let moved = kernel.join("24A446");
            fs::rename(&secondary, &moved).unwrap();
            moved
        };
        fs::write(kernel.join("xnu.macho.build.json"), record("ios-27.2.1-24B156")).unwrap();
        assert!(check_release(&stage, &source).is_ok());
        for bad in ["{}".to_string(), "not JSON".to_string(), record("unknown-24B156")] {
            fs::write(kernel.join("xnu.macho.build.json"), bad).unwrap();
            assert!(check_release(&stage, &source).is_err());
        }
        fs::write(kernel.join("xnu.macho.build.json"), record("ios-27.2.1-24B156")).unwrap();
        fs::remove_dir_all(&secondary).unwrap();
        assert!(check_release(&stage, &source).is_err());
        fs::remove_dir_all(&root).unwrap();
    }

    #[test]
    fn release_patch_requires_one_current_record() {
        let current = serde_json::json!({"patches":[{"path":"patch","sha256":"current"}]});
        let duplicate = serde_json::json!({"patches":[
            {"path":"patch","sha256":"current"}, {"path":"patch","sha256":"current"}
        ]});
        assert!(check_patch(&current, "patch", "current").is_ok());
        assert!(check_patch(&current, "patch", "stale").is_err());
        assert!(check_patch(&current, "different", "current").is_err());
        assert!(check_patch(&duplicate, "patch", "current").is_err());
    }

    #[test]
    fn service_paths_are_exact_and_secure() {
        for good in [
            "oneios/services.d/sapd.conf",
            "oneios/enabled/sapd",
            "oneios/sapd/sapd-ios",
            "oneios/sapd/sapd-home/Library/Caches/ipatool/sap/apple-assets-v2/CoreFP.icxs",
            "oneios/sapd/lib/libhakios-mescal.dylib",
        ] {
            let size = if good.contains("enabled/") { 0 } else { 1 };
            validate_service_file(good, 0o644, size).unwrap();
        }
        for bad in [
            "oneios/services.d/../sapd.conf",
            "oneios/services.d/sapd",
            "oneios/services.d/.conf",
            "oneios/enabled/sapd/extra",
            "oneios/sapd/../System/Library/xpc/launchd.plist",
            "oneios/sapd//sapd-ios",
            "oneios/sapd/.hidden",
            "oneios/bin/other",
            "oneios/bin/oneios-init/extra",
            "System/Library/xpc/launchd.plist",
        ] {
            assert!(validate_service_file(bad, 0o644, 1).is_err(), "accepted {bad}");
        }
        assert!(validate_service_file("oneios/enabled/sapd", 0o644, 1).is_err());
        assert!(validate_service_file("oneios/services.d/sapd.conf", 0o666, 1).is_err());
        assert!(validate_service_file("oneios/services.d/sapd.conf", 0o644, 0).is_err());
        assert!(validate_service_file("oneios/sapd/sapd-ios", 0o777, 1).is_err());
        validate_service_file(SERVICE_MANAGER, 0o755, 1).unwrap();
        assert!(validate_service_file(SERVICE_MANAGER, 0o644, 1).is_err());
        assert!(validate_service_file(SERVICE_MANAGER, 0o755, 0).is_err());
        validate_service_file(SERVICE_OSLOG, 0o755, 1).unwrap();
        assert!(validate_service_file(SERVICE_OSLOG, 0o644, 1).is_err());
        assert!(validate_service_file(SERVICE_OSLOG, 0o755, 0).is_err());
    }

    #[test]
    fn manager_is_signed_arm64e_and_emits_its_cdhash() {
        let manager = signed_macho(true);
        let files = vec![(SERVICE_MANAGER.into(), 0o755, manager.clone())];
        let blob = pack(&files).unwrap();
        assert_eq!(read(&blob).unwrap(), files);
        let expected = oneios_tweaks::macho::describe(&manager).unwrap()[0].cdhash.clone();
        assert_eq!(cdhashes(&files), format!("{expected} {SERVICE_MANAGER}\n"));
        for bad in [b"not a Mach-O".to_vec(), signed_macho(false)] {
            assert!(validate_service_data(SERVICE_MANAGER, 0o755, &bad).is_err());
            assert!(pack(&[(SERVICE_MANAGER.into(), 0o755, bad)]).is_err());
        }
        assert!(pack(&[(SERVICE_MANAGER.into(), 0o644, manager)]).is_err());
    }

    #[test]
    fn bytes_round_trip_and_merge_preserves_gpu_camera() {
        let gpu = file("addons/NativeAdrenoMetal.publish", b"1\n");
        let camera = file("camera/MediaCapture/H9ISP.mediacapture", b"camera");
        let service = file("oneios/enabled/sapd", b"");
        let files = merge(&[gpu.clone(), camera.clone()], &[service.clone()]).unwrap();
        let blob = pack(&files).unwrap();
        assert_eq!(read(&blob).unwrap(), files);
        assert!(merge(&[gpu.clone()], &[gpu]).is_err());
    }

    #[test]
    fn replace_swaps_one_component_and_keeps_the_rest() {
        let gpu = file("addons/NativeAdrenoMetal.publish", b"1\n");
        let inject = file("addons/libhakios-mescal.dylib", b"hook");
        let old_camera = file("camera/MediaCapture/H9ISP.mediacapture", b"old");
        let stale = file("camera/MediaCapture/Old.plist", b"stale");
        let service = file("oneios/enabled/sapd", b"");
        let new_camera = file("camera/MediaCapture/H9ISP.mediacapture", b"new");
        let mut files = vec![gpu.clone(), inject.clone(), old_camera, stale, service.clone()];
        // a new camera: all of camera/ goes, Metal, the inject dylib and the services stay
        let dropped = replace(&mut files, std::slice::from_ref(&new_camera), true);
        assert_eq!(dropped, ["camera/MediaCapture/H9ISP.mediacapture", "camera/MediaCapture/Old.plist"]);
        files.push(new_camera.clone());
        let files = merge(&[], &files).unwrap();
        assert_eq!(files, [gpu.clone(), inject.clone(), service.clone(), new_camera]);
        // a path-for-path replacement (no camera given) touches only the paths it brings
        let mut files = vec![gpu, inject.clone(), service];
        let new_gpu = file("addons/NativeAdrenoMetal.publish", b"2\n");
        assert_eq!(replace(&mut files, &[new_gpu], false), ["addons/NativeAdrenoMetal.publish"]);
        assert!(files.contains(&inject) && files.len() == 2);
    }

    #[test]
    fn damaged_bytes_are_refused() {
        let blob = pack(&[file("oneios/enabled/sapd", b"")]).unwrap();
        for cut in [0, 7, 23, 24, blob.len() - 1] {
            assert!(read(&blob[..cut]).is_err(), "accepted prefix {cut}");
        }
        let mut cases = Vec::new();
        let mut trailing = blob.clone();
        trailing.push(0);
        cases.push(trailing);
        let mut total = blob.clone();
        total[16..24].copy_from_slice(&0u64.to_le_bytes());
        cases.push(total);
        let mut count = blob.clone();
        count[8..12].copy_from_slice(&0u32.to_le_bytes());
        cases.push(count);
        let mut reserved = blob.clone();
        reserved[12..16].copy_from_slice(&1u32.to_le_bytes());
        cases.push(reserved);
        let mut duplicate = pack(&[file("addons/a", b"a"), file("addons/b", b"b")]).unwrap();
        let second_name = duplicate[48..49].to_vec();
        duplicate[24 + 24 + 8..24 + 24 + 8 + 1].copy_from_slice(&second_name);
        cases.push(duplicate);
        for (n, case) in cases.iter().enumerate() {
            assert!(read(case).is_err(), "accepted damaged case {n}");
        }
        let zero_name = &pack(&[file("addons/a", b"a")]).unwrap();
        let mut bad = zero_name.clone();
        bad[24..28].copy_from_slice(&0u32.to_le_bytes());
        assert!(read(&bad).is_err());
    }

    #[test]
    fn service_tree_rejects_symlinked_roots_and_entries() {
        use std::os::unix::fs::symlink;
        let dir = std::env::temp_dir().join(format!("oneios-service-tree-links-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        let outside = dir.join("outside");
        std::fs::create_dir_all(outside.join("enabled")).unwrap();
        std::fs::write(outside.join("enabled/sapd"), b"").unwrap();
        std::fs::create_dir_all(&dir).unwrap();
        symlink(&outside, dir.join("oneios")).unwrap();
        assert!(service_tree_files(&dir).is_err());
        std::fs::remove_dir_all(&dir).unwrap();
        std::fs::create_dir_all(dir.join("oneios/enabled")).unwrap();
        std::fs::write(dir.join("payload"), b"").unwrap();
        symlink(dir.join("payload"), dir.join("oneios/enabled/sapd")).unwrap();
        assert!(service_tree_files(&dir).is_err());
        std::fs::remove_dir_all(dir).unwrap();
    }

    #[test]
    fn namespace_validation_is_not_only_in_the_tree_walker() {
        let bad = file("oneios/bin/not-oneios-init", b"not our manager");
        assert!(pack(&[bad]).is_err());
        let good = pack(&[file("oneios/enabled/sapd", b"")]).unwrap();
        let mut bad = good;
        let service = 24 + 24 + "oneios/".len();
        bad[service..service + 5].copy_from_slice(b"bin/x");
        assert!(read(&bad).is_err(), "accepted mutated namespace: {:?}", read(&bad));
    }

    #[test]
    fn compat_files_pack_signed_dylibs_and_refuse_missing_or_unsigned() {
        let dir = std::env::temp_dir().join(format!("oneios-compat-files-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let dylib = signed_macho(true);
        let expected_cdhash = oneios_tweaks::macho::describe(&dylib).unwrap()[0].cdhash.clone();
        for name in COMPAT_DYLIBS {
            std::fs::write(dir.join(name), &dylib).unwrap();
        }
        let files = compat_files(&dir).unwrap();
        assert_eq!(
            files.iter().map(|(n, m, _)| (n.as_str(), *m)).collect::<Vec<_>>(),
            vec![
                ("addons/liboneios-appleid.dylib", 0o755),
                ("addons/liboneios-activation.dylib", 0o755),
                ("addons/liboneios-location.dylib", 0o755),
            ]
        );
        let hashes = cdhashes(&files);
        assert_eq!(
            hashes,
            format!(
                "{expected_cdhash} addons/liboneios-appleid.dylib\n\
                 {expected_cdhash} addons/liboneios-activation.dylib\n\
                 {expected_cdhash} addons/liboneios-location.dylib\n"
            )
        );
        let fairplay = dir.join(FAIRPLAY_COMPAT_DYLIB);
        std::fs::write(&fairplay, &dylib).unwrap();
        let files = compat_files(&dir).unwrap();
        let companion = format!("addons/{FAIRPLAY_COMPAT_DYLIB}");
        assert!(files.iter().any(|(name, mode, _)| name == &companion && *mode == 0o755));
        assert!(cdhashes(&files).contains(&format!("{expected_cdhash} {companion}\n")));
        std::fs::write(&fairplay, b"not a signed Mach-O").unwrap();
        assert!(compat_files(&dir).is_err());
        std::fs::remove_file(&fairplay).unwrap();
        // Unsigned file is refused
        std::fs::write(dir.join("liboneios-location.dylib"), b"not a signed Mach-O").unwrap();
        assert!(compat_files(&dir).is_err());
        // Missing file is refused
        std::fs::remove_file(dir.join("liboneios-location.dylib")).unwrap();
        assert!(compat_files(&dir).is_err());
        std::fs::remove_dir_all(&dir).unwrap();
    }
}
