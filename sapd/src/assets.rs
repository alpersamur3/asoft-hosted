//! The four pinned Apple files the SAP engine runs: `CoreFP`, `CommerceKit`,
//! `CommerceCore` and `CoreFP.icxs`, taken by byte range from Apple's OS X 10.9
//! update package and verified by size and SHA-256.
//!
//! Port of ipatool v2.7.0 `internal/sap/assets` (MIT) and `internal/sap/cpio`
//! usage. The files are Apple's; they are never committed — they live in the
//! build's cache directory (`out/sapd/.../sapd-home/Library/Caches/ipatool/sap`,
//! git-ignored). Reading the cache is all the phone needs; the download path is
//! the build-time fetch (and the phone's fallback when the cache is missing).

use crate::cpio;
use crate::httpc;
use anyhow::{bail, Context};
use sha2::{Digest, Sha256};
use std::fs;
use std::io::{Cursor, Read};
use std::path::{Path, PathBuf};

/// Apple's OS X 10.9 update package holding the four files (the reference's
/// `updateURL`). The build fetches byte ranges from it; nothing is committed.
pub const UPDATE_URL: &str = "https://swcdn.apple.com/content/downloads/27/34/041-98128-A_SYPWICN3KH/5dqkl4rqgbsr18yzy61yeie9g3cmjc5hiv/OSXUpd10.9.pkg";
const PAYLOAD_NAME: &str = "Payload";
/// Byte offset of the bzip2 filesystem stream inside the Payload file
/// (the reference's `payloadBZOffset`).
const PAYLOAD_BZ_OFFSET: u64 = 0x352F40D5;
/// Decompressed bytes to skip before the cpio archive (the reference's `payloadCPIO`).
const PAYLOAD_CPIO: u64 = 0x3A4;

pub struct FileSpec {
    pub name: &'static str,
    pub path: &'static str,
    pub size: usize,
    pub digest: [u8; 32],
}

fn d(hex: &str) -> [u8; 32] {
    let mut out = [0u8; 32];
    hex::decode_to_slice(hex, &mut out).expect("asset digest hex");
    out
}

/// The four pinned files (name, path in the update payload, size, SHA-256) —
/// the reference `requiredFiles` table. The digests pin Apple's exact files so
/// nothing of theirs can change under the build.
pub fn required_files() -> &'static [FileSpec] {
    use std::sync::OnceLock;
    static FILES: OnceLock<Vec<FileSpec>> = OnceLock::new();
    FILES.get_or_init(|| {
        vec![
            FileSpec {
                name: "CommerceKit",
                path: "./System/Library/PrivateFrameworks/CommerceKit.framework/Versions/A/CommerceKit",
                size: 3271840,
                digest: d("b84ff12c21987856c0a17b78f1ad82b73195a6dec5f3b208a17d245555a2c8a2"),
            },
            FileSpec {
                name: "CommerceCore",
                path: "./System/Library/PrivateFrameworks/CommerceKit.framework/Versions/A/Frameworks/CommerceCore.framework/Versions/A/CommerceCore",
                size: 207744,
                digest: d("c5401e57402230f3c876409d295319ddf1e61287bc882683c5d61277be7bc1f2"),
            },
            FileSpec {
                name: "CoreFP",
                path: "./System/Library/PrivateFrameworks/CoreFP.framework/Versions/A/CoreFP",
                size: 29014912,
                digest: d("f19141336be4198d0f8991bb00017c915efc7aeaece36c345f7faa1237ea6074"),
            },
            FileSpec {
                name: "CoreFP.icxs",
                path: "./System/Library/PrivateFrameworks/CoreFP.framework/Versions/A/CoreFP.icxs",
                size: 5288352,
                digest: d("473e78af86979f5bd4f6269561caf770b3d16c098d918846eeac8cdd2fe6566a"),
            },
        ]
    })
}

/// The four loaded files, ready for the machine.
pub struct Bundle {
    pub commerce_kit: Vec<u8>,
    pub commerce_core: Vec<u8>,
    pub core_fp: Vec<u8>,
    pub core_fp_icxs: Vec<u8>,
}

/// The directory the assets live in: `$XDG_CACHE_HOME|$HOME/.cache/ipatool/sap/
/// apple-assets-v2` on the host, `$HOME/Library/Caches/ipatool/sap/
/// apple-assets-v2` on iOS/macOS — the Go `os.UserCacheDir()` convention that
/// the reference's `sapd-home` layout relies on.
pub fn cache_directory(home_override: Option<&Path>) -> PathBuf {
    let root = if let Some(h) = home_override {
        h.join("Library/Caches")
    } else if let Ok(x) = std::env::var("XDG_CACHE_HOME") {
        if !x.is_empty() {
            PathBuf::from(x)
        } else {
            home().join(".cache")
        }
    } else {
        home().join(".cache")
    };
    root.join("ipatool/sap/apple-assets-v2")
}

fn home() -> PathBuf {
    std::env::var_os("HOME").map(PathBuf::from).unwrap_or_else(|| PathBuf::from("/tmp"))
}

fn name_of(spec: &FileSpec) -> &'static str {
    spec.name
}

/// Load the bundle from the cache directory, or download it if missing.
pub fn load(home_override: Option<&Path>) -> crate::Result<Bundle> {
    let dir = cache_directory(home_override);
    match read_cache(&dir) {
        Ok(b) => Ok(b),
        Err(_) => {
            crate::service::log("sapd: Apple's files are not cached, fetching them");
            let started = std::time::Instant::now();
            let b = download()?;
            write_cache(&dir, &b)?;
            crate::service::log(&format!(
                "sapd: Apple's files fetched and cached in {} s",
                started.elapsed().as_secs()
            ));
            Ok(b)
        }
    }
}

fn read_cache(dir: &Path) -> crate::Result<Bundle> {
    let mut files = std::collections::BTreeMap::new();
    for spec in required_files() {
        let data = read_cache_file(&dir.join(spec.name), spec.size)?;
        files.insert(spec.name, data);
    }
    let bundle = bundle_from(files);
    validate(&bundle)?;
    Ok(bundle)
}

fn read_cache_file(path: &Path, expected: usize) -> crate::Result<Vec<u8>> {
    let meta = fs::metadata(path)
        .with_context(|| format!("open cached asset {}", path.display()))?;
    if meta.len() != expected as u64 {
        bail!("cached asset {} has size {}, expected {}", path.display(), meta.len(), expected);
    }
    let data = fs::read(path).with_context(|| format!("read cached asset {}", path.display()))?;
    if data.len() != expected {
        bail!("cached asset {} grew while read", path.display());
    }
    Ok(data)
}

/// Atomically write the four files into the cache directory.
pub fn write_cache(dir: &Path, bundle: &Bundle) -> crate::Result<()> {
    validate(bundle)?;
    fs::create_dir_all(dir)
        .with_context(|| format!("create SAP asset cache {}", dir.display()))?;
    for spec in required_files() {
        let data = bundle_file(bundle, name_of(spec));
        let path = dir.join(spec.name);
        let tmp = dir.join(format!(".download-{}", spec.name));
        fs::write(&tmp, data).with_context(|| format!("write {}", tmp.display()))?;
        fs::rename(&tmp, &path).with_context(|| format!("install {}", path.display()))?;
    }
    Ok(())
}

/// Download and validate the four files from Apple's update package.
pub fn download() -> crate::Result<Bundle> {    let remote = httpc::RangedFile::new(UPDATE_URL)?;
    let mut xar = crate::xar::Xar::open(remote).context("open Apple software update (XAR)")?;
    let payload = xar
        .find(PAYLOAD_NAME)
        .ok_or_else(|| anyhow::anyhow!("Apple update has no {} entry", PAYLOAD_NAME))?
        .clone();
    // The filesystem stream starts mid-payload; the reference prepends the bzip2 magic that the stream at
    // that offset lacks. The offset (0x352F40D5 bytes in) is reached with a seek, not by reading up to it.
    let seeker = xar.open_file_from(&payload, PAYLOAD_BZ_OFFSET).context("open update payload")?;
    let mut magic = [0u8; 4];
    magic.copy_from_slice(b"BZh9");
    let compressed = Cursor::new(magic.to_vec()).chain(seeker);
    // The stream at the offset is expected to be a single bzip2 stream to the
    // payload's end (bzip2-rs stops at the first stream's end; a concatenated
    // payload would need a multi-stream reader — the host test verifies this).
    let mut archive = bzip2_rs::DecoderReader::new(compressed);

    let mut skip = [0u8; 8192];
    let mut skipped = 0u64;
    while skipped < PAYLOAD_CPIO {
        let want = ((PAYLOAD_CPIO - skipped) as usize).min(skip.len());
        let n = archive
            .read(&mut skip[..want])
            .map_err(|e| anyhow::anyhow!("skip payload archive: {e}"))?;
        if n == 0 {
            break;
        }
        skipped += n as u64;
    }

    let mut found = std::collections::BTreeMap::new();
    let mut reader = cpio::Reader::new(&mut archive);
    while found.len() != required_files().len() {
        let Some((name, size)) = reader.next().map_err(|e| anyhow::anyhow!("read cpio entry: {e}"))? else {
            break;
        };
        let Some(spec) = required_files().iter().find(|s| s.path == name) else {
            reader.skip_body()?;
            continue;
        };
        let mut data = Vec::with_capacity(size);
        let mut buf = [0u8; 65536];
        loop {
            let n = reader.read_body(&mut buf)?;
            if n == 0 {
                break;
            }
            data.extend_from_slice(&buf[..n]);
        }
        if data.len() > spec.size + 1 {
            bail!("read {}: too large", spec.name);
        }
        found.insert(spec.name, data);
    }

    let bundle = bundle_from(found);
    validate(&bundle)?;
    Ok(bundle)
}

fn bundle_from(mut files: std::collections::BTreeMap<&'static str, Vec<u8>>) -> Bundle {
    Bundle {
        commerce_kit: files.remove("CommerceKit").unwrap_or_default(),
        commerce_core: files.remove("CommerceCore").unwrap_or_default(),
        core_fp: files.remove("CoreFP").unwrap_or_default(),
        core_fp_icxs: files.remove("CoreFP.icxs").unwrap_or_default(),
    }
}

fn bundle_file<'b>(bundle: &'b Bundle, name: &str) -> &'b [u8] {
    match name {
        "CommerceKit" => &bundle.commerce_kit,
        "CommerceCore" => &bundle.commerce_core,
        "CoreFP" => &bundle.core_fp,
        "CoreFP.icxs" => &bundle.core_fp_icxs,
        _ => &[],
    }
}

fn validate(bundle: &Bundle) -> crate::Result<()> {
    for spec in required_files() {
        let data = bundle_file(bundle, name_of(spec));
        if data.len() != spec.size {
            bail!(
                "apple SAP asset {} has size {}, expected {}",
                spec.name,
                data.len(),
                spec.size
            );
        }
        let mut h = Sha256::new();
        h.update(data);
        let got = h.finalize();
        if got.as_slice() != spec.digest {
            bail!("apple SAP asset {} failed integrity verification", spec.name);
        }
    }
    Ok(())
}

/// Convenience: bytes of one required file by its short name.
pub fn named<'a>(bundle: &'a Bundle, name: &str) -> &'a [u8] {
    bundle_file(bundle, name)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn pinned_digests_decode() {
        for spec in required_files() {
            assert_eq!(spec.digest.len(), 32, "{}", spec.name);
            assert_ne!(spec.digest, [0u8; 32], "{} digest not set", spec.name);
        }
    }

    #[test]
    fn cache_directory_shape() {
        let dir = cache_directory(Some(Path::new("/usr/local/sapd-home")));
        let s = dir.to_string_lossy();
        assert!(s.ends_with("Library/Caches/ipatool/sap/apple-assets-v2"), "{s}");
        assert!(s.contains("sapd-home"), "{s}");
    }

    #[test]
    fn rejects_tampered_bundle() {
        let mut b = Bundle {
            commerce_kit: vec![0u8; 3271840],
            commerce_core: vec![0u8; 207744],
            core_fp: vec![0u8; 29014912],
            core_fp_icxs: vec![0u8; 5288352],
        };
        assert!(validate(&b).is_err());
        b.commerce_kit = vec![0u8; 1];
        assert!(validate(&b).is_err());
    }
}
