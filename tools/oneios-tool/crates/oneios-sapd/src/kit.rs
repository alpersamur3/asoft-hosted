//! `oneios-tool sapd kit-fetch --out DIR [--release TAG]`: the SAPD kit on the phone, without a PC.
//!
//! The kit is a separate release asset of `akshaynexus/OneiOS` (`sapd-kit-<VERSION>.tar.zst` on the release
//! `sapd-kit-<VERSION>`, docs/releases.md, "The SAPD kit"): `sapd-ios`, the inject and compatibility dylibs under
//! `lib/`, the signed arm64e `oneios-init` (and `oneios-oslog` when the build made one) and a `NOTICE`. It carries
//! nothing of Apple's: the four pinned files the SAP engine loads (`CoreFP`, `CommerceKit`, `CommerceCore`,
//! `CoreFP.icxs`) are fetched here, by the phone, from Apple's own update package, and verified by size and
//! SHA-256 against the pins of `tools/sapd/src/assets.rs`.
//!
//! What this command does, in order:
//!
//! 1. `--out DIR` must be absent or an empty directory; nothing outside it is ever written (the archive and every
//!    temporary file live inside it, and a failure removes what was written);
//! 2. the release is `--release TAG` (`sapd-kit-<VERSION>` or `<VERSION>`) or, without it, the newest
//!    `sapd-kit-*` release the repository has; none is `@@KIT none: ...` (exit 0, nothing written);
//! 3. the archive and its `.sha256` are downloaded, and the digest is checked **before** anything is unpacked;
//! 4. the archive is unpacked: only the kit's own files, each a regular file of the expected set, never a path of
//!    Apple's (`sapd-home/...`) and never a link or a path that leaves `DIR`;
//! 5. Apple's four files are extracted from `OSXUpd10.9.pkg` (XAR table of contents, the payload's bzip2 stream,
//!    its cpio archive) into `DIR/sapd-home/Library/Caches/ipatool/sap/apple-assets-v2/` and each is checked
//!    against its pinned size and SHA-256;
//! 6. one `@@KIT file: PATH SHA256 BYTES` line per file written (`PATH` relative to `DIR`), then
//!    `@@KIT placed: N files`.
//!
//! Exit status: 0 (placed, or nothing to do), 1 (`@@KIT error: WHY`), 3 (a wrong command line).
//!
//! **What this module needs from its caller.** It has no HTTP or zstd library of its own (the crate's
//! dependencies are the staging crate's), so the two things that need a network stack and a zstd decoder come
//! through the [`KitIo`] trait: the phone's `oneios-tool` implements it over `oneios_image::transfer` (the path
//! every other download of the tool uses) and the `zstd` program (`oneios_image::archive` does the same). The
//! crate's `kit_transfer` module (built with the `kit-transfer` feature, which adds the optional `oneios-image`
//! dependency) is that implementation, and its `main` is the command.

use std::fs;
use std::io::{self, Read, Write};
use std::os::unix::fs::PermissionsExt;
use std::path::{Path, PathBuf};

use anyhow::{anyhow, bail, Context, Result};

use crate::{
    ACTIVATION_DYLIB, APPLEID_DYLIB, ASSET_NAMES, FAIRPLAY_DYLIB, LOCATION_DYLIB, MESCAL_DYLIB, SAPD_ASSETS_DIR,
    SAPD_DAEMON, STORE_DYLIB,
};

/// The repository the kit is published on.
pub const REPO: &str = "akshaynexus/OneiOS";
/// The tag prefix of a kit release: `sapd-kit-<VERSION>`.
pub const KIT_TAG_PREFIX: &str = "sapd-kit-";
/// The service manager the kit carries (the addon path's `--service-manager`).
pub const SERVICE_MANAGER: &str = "oneios-init";
/// The live os_log helper beside it; the kit carries it when the build made one.
pub const SERVICE_OSLOG: &str = "oneios-oslog";
/// The licence notice every kit carries.
pub const KIT_NOTICE: &str = "NOTICE";
/// Apple's update package the four pinned files are taken from (the reference's `updateURL`).
pub const UPDATE_URL: &str = "https://swcdn.apple.com/content/downloads/27/34/041-98128-A_SYPWICN3KH/5dqkl4rqgbsr18yzy61yeie9g3cmjc5hiv/OSXUpd10.9.pkg";
/// The XAR entry the four files are in.
const PAYLOAD_NAME: &str = "Payload";
/// Byte offset of the bzip2 filesystem stream inside the Payload file (the reference's `payloadBZOffset`).
const PAYLOAD_BZ_OFFSET: u64 = 0x352F40D5;
/// Decompressed bytes to skip before the cpio archive (the reference's `payloadCPIO`).
const PAYLOAD_CPIO: u64 = 0x3A4;
/// How many bytes of a ranged file one request asks for (the stream is read once, front to back).
const READ_AHEAD: u64 = 4 << 20;
/// The most bytes a kit member may have, and the most members a kit may hold: a runaway archive stops here.
const MEMBER_MAX: u64 = 256 << 20;
const MEMBERS_MAX: usize = 16;

// ------------------------------------------------------------------------------------------------ the pins

/// One of the four pinned Apple files: its name in the cache, its path in the update payload, its size and its
/// SHA-256. The same table as `tools/sapd/src/assets.rs` (`required_files`); `kit_tests.rs` keeps the two equal.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct Asset {
    pub name: &'static str,
    pub path: &'static str,
    pub size: u64,
    pub sha256: &'static str,
}

/// The four pinned files, in the order the update payload lists them.
pub const ASSETS: [Asset; 4] = [
    Asset {
        name: "CommerceKit",
        path: "./System/Library/PrivateFrameworks/CommerceKit.framework/Versions/A/CommerceKit",
        size: 3271840,
        sha256: "b84ff12c21987856c0a17b78f1ad82b73195a6dec5f3b208a17d245555a2c8a2",
    },
    Asset {
        name: "CommerceCore",
        path: "./System/Library/PrivateFrameworks/CommerceKit.framework/Versions/A/Frameworks/CommerceCore.framework/Versions/A/CommerceCore",
        size: 207744,
        sha256: "c5401e57402230f3c876409d295319ddf1e61287bc882683c5d61277be7bc1f2",
    },
    Asset {
        name: "CoreFP",
        path: "./System/Library/PrivateFrameworks/CoreFP.framework/Versions/A/CoreFP",
        size: 29014912,
        sha256: "f19141336be4198d0f8991bb00017c915efc7aeaece36c345f7faa1237ea6074",
    },
    Asset {
        name: "CoreFP.icxs",
        path: "./System/Library/PrivateFrameworks/CoreFP.framework/Versions/A/CoreFP.icxs",
        size: 5288352,
        sha256: "473e78af86979f5bd4f6269561caf770b3d16c098d918846eeac8cdd2fe6566a",
    },
];

// ----------------------------------------------------------------------------------------- what a kit holds

/// One file a kit archive may carry: its path in the archive, whether it must be there, and whether it is a
/// program (an archive that holds one without an execute bit is refused).
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct Member {
    pub path: &'static str,
    pub required: bool,
    pub executable: bool,
}

/// The kit's files, in the order the release writes them. Exactly what `verify_materials` needs to build the
/// service addon on the phone, plus the service manager and the notice; nothing of Apple's.
pub fn kit_members() -> Vec<Member> {
    let mut members = vec![Member { path: SAPD_DAEMON, required: true, executable: true }];
    for dylib in [MESCAL_DYLIB, STORE_DYLIB, FAIRPLAY_DYLIB, APPLEID_DYLIB, ACTIVATION_DYLIB, LOCATION_DYLIB] {
        members.push(Member { path: dylib, required: true, executable: true });
    }
    members.push(Member { path: SERVICE_MANAGER, required: true, executable: true });
    members.push(Member { path: SERVICE_OSLOG, required: false, executable: true });
    members.push(Member { path: KIT_NOTICE, required: true, executable: false });
    members
}

/// Why a member is not one of the kit's own files (a refusal's text).
fn refuse_member(path: &str) -> String {
    if path == SAPD_ASSETS_DIR || path.starts_with("sapd-home/") || ASSET_NAMES.contains(&path) {
        format!("the kit must not carry Apple's file {path}")
    } else {
        format!("the kit carries an unexpected file {path}")
    }
}

// ------------------------------------------------------------------------------------------- the two edges

/// Random access to one file (an https URL or a local file), as `oneios_image::transfer::Source` gives it.
pub trait KitSource {
    /// The file's size in bytes.
    fn size(&self) -> u64;
    /// The bytes `start..=end` (both inclusive, as `Source::read`).
    fn read(&self, start: u64, end: u64) -> Result<Vec<u8>>;
}

/// What the command needs from the phone: the network and a zstd decoder. Everything else is in this module.
pub trait KitIo {
    /// A random-access source of `url`.
    fn open(&self, url: &str) -> Result<Box<dyn KitSource>>;
    /// The whole file at `url` into `dest` (its parent exists; `dest` is overwritten).
    fn download(&self, url: &str, dest: &Path) -> Result<()>;
    /// A reader of the zstd stream stored at `path`.
    fn zstd(&self, path: &Path) -> Result<Box<dyn Read>>;
    /// The whole file at `url` (a small text: a checksum line, a JSON list), read in one piece.
    fn get(&self, url: &str) -> Result<Vec<u8>> {
        let source = self.open(url)?;
        if source.size() == 0 {
            return Ok(Vec::new());
        }
        source.read(0, source.size() - 1)
    }
}

// ------------------------------------------------------------------------------------------ the command line

/// The command's options.
#[derive(Clone, Debug, Eq, PartialEq)]
pub struct Opts {
    /// The directory the kit is placed in; absent or empty when the command starts.
    pub out: PathBuf,
    /// The release to take the kit from (`sapd-kit-<VERSION>` or `<VERSION>`); the newest kit release without it.
    pub release: Option<String>,
}

/// The command line, as `--help` and a wrong command line print it.
pub fn usage() -> &'static str {
    "usage: oneios-tool sapd kit-fetch --out DIR [--release TAG]\n\
     \x20 DIR     the directory the kit is placed in (absent or empty; nothing outside it is written)\n\
     \x20 TAG     the release to take the kit from: sapd-kit-<VERSION> or <VERSION>\n\
     \x20         (without it: the newest sapd-kit-* release of akshaynexus/OneiOS)"
}

/// `--out DIR [--release TAG]`. `Err` is a wrong command line (the caller prints [`usage`] and exits 3).
pub fn parse(args: &[String]) -> std::result::Result<Opts, String> {
    let mut out: Option<PathBuf> = None;
    let mut release: Option<String> = None;
    let mut i = 0;
    while i < args.len() {
        match args[i].as_str() {
            "--out" => {
                let value = args.get(i + 1).ok_or("--out needs a directory")?;
                if value.is_empty() {
                    return Err("--out needs a directory".to_string());
                }
                out = Some(PathBuf::from(value));
                i += 2;
            }
            "--release" => {
                let value = args.get(i + 1).ok_or("--release needs a tag")?;
                release = Some(check_version(value)?);
                i += 2;
            }
            other => return Err(format!("unknown argument {other}")),
        }
    }
    let out = out.ok_or("--out DIR is required")?;
    Ok(Opts { out, release })
}

/// The version a `--release` names: `sapd-kit-<VERSION>`, `<VERSION>` or `v<VERSION>`; `Err` when it is not one
/// (a tag goes into a URL, so it is checked here).
pub fn check_version(tag: &str) -> std::result::Result<String, String> {
    let version = tag.strip_prefix(KIT_TAG_PREFIX).unwrap_or(tag);
    let version = version.strip_prefix('v').unwrap_or(version);
    let ok = !version.is_empty()
        && version.len() <= 64
        && !version.starts_with('-')
        && version.chars().all(|c| c.is_ascii_alphanumeric() || c == '.' || c == '-');
    if ok {
        Ok(version.to_string())
    } else {
        Err(format!("{tag} is not a kit release (sapd-kit-<VERSION> or <VERSION>)"))
    }
}

/// The release tag of a kit version.
pub fn kit_tag(version: &str) -> String {
    format!("{KIT_TAG_PREFIX}{version}")
}

/// The asset name of a kit version.
pub fn kit_asset(version: &str) -> String {
    format!("sapd-kit-{version}.tar.zst")
}

/// The download URL of an asset of a release.
pub fn asset_url(tag: &str, name: &str) -> String {
    format!("https://github.com/{REPO}/releases/download/{tag}/{name}")
}

/// The GitHub API's list of the repository's releases (newest first).
pub fn releases_url() -> String {
    format!("https://api.github.com/repos/{REPO}/releases?per_page=100")
}

// --------------------------------------------------------------------------------------------- what happened

/// One file written into `DIR`.
#[derive(Clone, Debug, Eq, PartialEq)]
pub struct Placed {
    /// The path relative to `DIR`, with `/` between the parts.
    pub path: String,
    /// The file's SHA-256, lower-case hex.
    pub sha256: String,
    /// The file's size in bytes.
    pub bytes: u64,
}

/// What a run did.
#[derive(Clone, Debug, Eq, PartialEq)]
pub enum Outcome {
    /// The files written, kit members first (in the archive's order), then Apple's four.
    Placed(Vec<Placed>),
    /// Nothing to do, and nothing was written; the text says why.
    Nothing(String),
}

impl Placed {
    /// The `@@KIT file: PATH SHA256 BYTES` line of this file.
    pub fn line(&self) -> String {
        format!("@@KIT file: {} {} {}", self.path, self.sha256, self.bytes)
    }
}

// ------------------------------------------------------------------------------------------------- the run

/// The whole command: the kit into `opts.out`, Apple's four files beside it. `DIR` is left empty when this fails.
pub fn run(io: &dyn KitIo, opts: &Opts) -> Result<Outcome> {
    run_with_apple(io, opts, &ASSETS, &APPLE_SOURCE)
}

/// [`run`] with the assets and the package they are taken from given (the tests' own pins).
pub fn run_with_apple(io: &dyn KitIo, opts: &Opts, assets: &[Asset], source: &AppleSource) -> Result<Outcome> {
    let dir = &opts.out;
    let existed = match fs::metadata(dir) {
        Ok(meta) => {
            if !meta.is_dir() {
                bail!("{} is not a directory", dir.display());
            }
            let mut entries = fs::read_dir(dir).with_context(|| format!("read {}", dir.display()))?;
            if entries.next().is_some() {
                bail!("{} is not empty: the kit goes into an absent or empty directory", dir.display());
            }
            true
        }
        Err(e) if e.kind() == io::ErrorKind::NotFound => {
            fs::create_dir_all(dir).with_context(|| format!("create {}", dir.display()))?;
            false
        }
        Err(e) => return Err(anyhow!("{}: {e}", dir.display())),
    };

    let done = place(io, opts, dir, assets, source);
    let outcome = match done {
        Ok(outcome) => outcome,
        Err(error) => {
            // Nothing of a failed run stays: the directory was empty (or absent) when the command began.
            let _ = fs::remove_dir_all(dir);
            if existed {
                let _ = fs::create_dir_all(dir);
            }
            return Err(error);
        }
    };
    if let Outcome::Nothing(_) = outcome {
        let _ = fs::remove_dir_all(dir);
        if existed {
            let _ = fs::create_dir_all(dir);
        }
    }
    Ok(outcome)
}

/// The steps of a run, once `DIR` is known to be empty.
fn place(io: &dyn KitIo, opts: &Opts, dir: &Path, assets: &[Asset], source: &AppleSource) -> Result<Outcome> {
    let version = match &opts.release {
        Some(version) => version.clone(),
        None => match newest_kit_tag(io)? {
            Some(version) => version,
            None => return Ok(Outcome::Nothing(format!("no {KIT_TAG_PREFIX}* release of {REPO} is published"))),
        },
    };
    let tag = kit_tag(&version);
    let asset = kit_asset(&version);

    // The archive and its checksum; the digest is checked before a single byte is unpacked.
    let sum = io
        .get(&asset_url(&tag, &format!("{asset}.sha256")))
        .with_context(|| format!("download {asset}.sha256 from the release {tag}"))?;
    let expected = parse_sha256_line(&sum).with_context(|| format!("{asset}.sha256 of the release {tag}"))?;
    let archive = dir.join(format!(".{asset}"));
    io.download(&asset_url(&tag, &asset), &archive)
        .with_context(|| format!("download {asset} from the release {tag}"))?;
    let (bytes, digest) =
        oneios_common::sha256_file(&archive).with_context(|| format!("hash {}", archive.display()))?;
    if digest != expected {
        let _ = fs::remove_file(&archive);
        bail!("{asset} of the release {tag} has SHA-256 {digest}, the release says {expected}: not unpacked");
    }

    let mut placed = {
        let reader = io.zstd(&archive).context("read the kit's zstd stream")?;
        unpack_kit(reader, dir).with_context(|| format!("unpack {asset} ({bytes} bytes)"))?
    };
    let _ = fs::remove_file(&archive);

    placed.extend(fetch_assets(io, dir, assets, source).context("fetch Apple's four pinned SAP files")?);
    Ok(Outcome::Placed(placed))
}

/// The first field of a `sha256sum` line (`<64 hex>  <name>`), lower-case.
pub fn parse_sha256_line(text: &[u8]) -> Result<String> {
    let text = String::from_utf8_lossy(text);
    let first = text.split_whitespace().next().ok_or_else(|| anyhow!("the checksum line is empty"))?;
    if first.len() != 64 || !first.chars().all(|c| c.is_ascii_hexdigit()) {
        bail!("the checksum line does not start with a SHA-256: {:?}", text.trim());
    }
    Ok(first.to_ascii_lowercase())
}

/// The newest `sapd-kit-*` release of the repository, as its version; `None` when there is none.
pub fn newest_kit_tag(io: &dyn KitIo) -> Result<Option<String>> {
    let body = io.get(&releases_url()).context("list the repository's releases (GitHub API)")?;
    let text = String::from_utf8_lossy(&body);
    let value = oneios_common::json::parse(&text).map_err(|e| anyhow!("the GitHub API's answer is not JSON: {e}"))?;
    let Some(list) = value.as_list() else { bail!("the GitHub API's answer is not a list of releases") };
    for release in list {
        let Some(tag) = release.get("tag_name").and_then(|v| v.as_str()) else { continue };
        if let Some(version) = tag.strip_prefix(KIT_TAG_PREFIX) {
            if let Ok(version) = check_version(version) {
                return Ok(Some(version));
            }
        }
    }
    Ok(None)
}

// ------------------------------------------------------------------------------------------- the kit archive

/// Unpack the kit's tar stream into `dir`: only the kit's own files, each a regular file of [`kit_members`],
/// never a path that leaves `dir`. Returns the files written, in the archive's order.
pub fn unpack_kit(reader: impl Read, dir: &Path) -> Result<Vec<Placed>> {
    let members = kit_members();
    let mut placed: Vec<Placed> = Vec::new();
    let mut reader = TarReader::new(reader);
    while let Some(entry) = reader.next()? {
        let path = entry.path.clone();
        let Some(member) = members.iter().find(|m| m.path == path) else {
            bail!("{}", refuse_member(&path));
        };
        if placed.iter().any(|p| p.path == path) {
            bail!("the kit carries {path} twice");
        }
        if placed.len() >= MEMBERS_MAX {
            bail!("the kit carries more than {MEMBERS_MAX} files");
        }
        if entry.size > MEMBER_MAX {
            bail!("{path} is {} bytes, more than a kit member may be", entry.size);
        }
        if member.executable && entry.mode & 0o111 == 0 {
            bail!("{path} is a program and the kit's entry has no execute bit (mode {:o})", entry.mode);
        }
        let file = dir.join(&path);
        if let Some(parent) = file.parent() {
            fs::create_dir_all(parent).with_context(|| format!("create {}", parent.display()))?;
        }
        let mut out = fs::File::create(&file).with_context(|| format!("create {}", file.display()))?;
        let written = reader.copy_body(&mut out)?;
        drop(out);
        fs::set_permissions(&file, fs::Permissions::from_mode(entry.mode & 0o777))
            .with_context(|| format!("mode of {}", file.display()))?;
        let (bytes, sha256) = oneios_common::sha256_file(&file).with_context(|| format!("hash {}", file.display()))?;
        if bytes != written {
            bail!("{path} changed while it was written");
        }
        placed.push(Placed { path, sha256, bytes });
    }
    for member in members.iter().filter(|m| m.required) {
        if !placed.iter().any(|p| p.path == member.path) {
            bail!("the kit has no {}", member.path);
        }
    }
    Ok(placed)
}

/// One tar entry's header, as far as the kit is concerned.
struct TarEntry {
    path: String,
    size: u64,
    mode: u32,
}

/// A reader of a ustar stream: regular files only, no links, no path that leaves the directory.
struct TarReader<R: Read> {
    source: R,
    left: u64,
    /// The padding after the entry's body, to read before the next header.
    pad: u64,
}

impl<R: Read> TarReader<R> {
    fn new(source: R) -> Self {
        TarReader { source, left: 0, pad: 0 }
    }

    /// The next regular file's header; `None` at the end of the stream.
    fn next(&mut self) -> Result<Option<TarEntry>> {
        self.skip(self.left + self.pad)?;
        self.left = 0;
        self.pad = 0;
        let mut header = [0u8; 512];
        match self.source.read_exact(&mut header) {
            Ok(()) => {}
            Err(e) if e.kind() == io::ErrorKind::UnexpectedEof => return Ok(None),
            Err(e) => return Err(e.into()),
        }
        if header.iter().all(|b| *b == 0) {
            return Ok(None);
        }
        let name = field(&header[0..100]);
        let prefix = if &header[257..262] == b"ustar" { field(&header[345..500]) } else { String::new() };
        let path = if prefix.is_empty() { name } else { format!("{prefix}/{name}") };
        let kind = header[156];
        let size = number(&header[124..136]).with_context(|| format!("the size of {path}"))?;
        let mode = number(&header[100..108]).with_context(|| format!("the mode of {path}"))? as u32;
        if !matches!(kind, b'0' | 0) {
            bail!("the kit's entry {path} is not a regular file (type {})", kind as char);
        }
        check_relative(&path)?;
        self.left = size;
        self.pad = (512 - size % 512) % 512;
        Ok(Some(TarEntry { path, size, mode }))
    }

    /// The current entry's body, written to `out`; the number of bytes written.
    fn copy_body(&mut self, out: &mut impl Write) -> Result<u64> {
        let mut left = self.left;
        let mut buf = vec![0u8; 1 << 16];
        let mut written = 0u64;
        while left > 0 {
            let want = buf.len().min(left as usize);
            let got = self.source.read(&mut buf[..want])?;
            if got == 0 {
                bail!("the kit's archive ends inside an entry's body");
            }
            out.write_all(&buf[..got])?;
            left -= got as u64;
            written += got as u64;
        }
        self.left = 0;
        Ok(written)
    }

    fn skip(&mut self, mut bytes: u64) -> Result<()> {
        let mut buf = vec![0u8; 1 << 16];
        while bytes > 0 {
            let want = buf.len().min(bytes as usize);
            let got = self.source.read(&mut buf[..want])?;
            if got == 0 {
                if bytes > 512 {
                    bail!("the kit's archive ends inside an entry");
                }
                return Ok(());
            }
            bytes -= got as u64;
        }
        Ok(())
    }
}

/// A tar header field: its bytes up to the first NUL.
fn field(bytes: &[u8]) -> String {
    let end = bytes.iter().position(|b| *b == 0).unwrap_or(bytes.len());
    String::from_utf8_lossy(&bytes[..end]).trim_end().to_string()
}

/// A tar header number: octal, or base-256 when the top bit of the first byte is set.
fn number(bytes: &[u8]) -> Result<u64> {
    if bytes[0] & 0x80 != 0 {
        let mut value = 0u64;
        for b in &bytes[1..] {
            value = value
                .checked_mul(256)
                .and_then(|v| v.checked_add(*b as u64))
                .ok_or_else(|| anyhow!("a tar number is too large"))?;
        }
        return Ok(value);
    }
    let text = field(bytes);
    let text = text.trim();
    if text.is_empty() {
        return Ok(0);
    }
    u64::from_str_radix(text, 8).map_err(|_| anyhow!("{text:?} is not an octal tar field"))
}

/// A kit path is relative, has no `.` or `..` part, no empty part and no backslash: it stays inside `DIR`.
fn check_relative(path: &str) -> Result<()> {
    let ok = !path.is_empty()
        && !path.starts_with('/')
        && !path.contains('\\')
        && !path.contains('\0')
        && path.split('/').all(|part| !part.is_empty() && part != "." && part != "..");
    if ok {
        Ok(())
    } else {
        bail!("the kit's entry {path:?} is not a path inside the directory")
    }
}

// ---------------------------------------------------------------------------------------- Apple's four files

/// Where Apple's four files are in the update package: the package, the byte offset of the bzip2 filesystem
/// stream inside its `Payload`, and the decompressed bytes before the cpio archive.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct AppleSource {
    pub url: &'static str,
    pub bz_offset: u64,
    pub cpio_skip: u64,
}

/// The pinned package and offsets (`tools/sapd/src/assets.rs`).
pub const APPLE_SOURCE: AppleSource =
    AppleSource { url: UPDATE_URL, bz_offset: PAYLOAD_BZ_OFFSET, cpio_skip: PAYLOAD_CPIO };

/// Apple's four pinned files into `dir/sapd-home/Library/Caches/ipatool/sap/apple-assets-v2`, each checked
/// against its size and SHA-256 before it gets its name. Nothing of Apple's is written anywhere else.
pub fn fetch_apple_assets(io: &dyn KitIo, dir: &Path) -> Result<Vec<Placed>> {
    fetch_assets(io, dir, &ASSETS, &APPLE_SOURCE)
}

/// An asset's size and SHA-256 against its pin.
pub fn check_asset(asset: &Asset, bytes: u64, digest: &str) -> Result<()> {
    if bytes != asset.size {
        bail!("Apple's {} has {bytes} bytes, the pin says {}", asset.name, asset.size);
    }
    if digest != asset.sha256 {
        bail!("Apple's {} failed integrity verification (SHA-256 {digest})", asset.name);
    }
    Ok(())
}

/// The four files of `assets` out of `source`'s package, into `dir`'s cache directory.
pub fn fetch_assets(io: &dyn KitIo, dir: &Path, assets: &[Asset], source: &AppleSource) -> Result<Vec<Placed>> {
    let cache = dir.join(SAPD_ASSETS_DIR);
    fs::create_dir_all(&cache).with_context(|| format!("create {}", cache.display()))?;
    let package = io.open(source.url).context("open Apple's update package")?;
    let (heap, files) = xar_files(package.as_ref())?;
    let payload = files
        .iter()
        .find(|f| f.name == PAYLOAD_NAME)
        .ok_or_else(|| anyhow!("Apple's update package has no {PAYLOAD_NAME} entry"))?;
    if payload.length <= source.bz_offset {
        bail!("Apple's {PAYLOAD_NAME} is {} bytes, shorter than its bzip2 stream's offset", payload.length);
    }
    let start = heap + payload.offset + source.bz_offset;
    let end = heap + payload.offset + payload.length;
    let ranged = RangedReader::new(io, source.url, start, end);

    // The filesystem stream starts mid-payload; the reference prepends the bzip2 magic the stream lacks there.
    let magic = io::Cursor::new(b"BZh9".to_vec()).chain(ranged);
    let mut decoder = BzDecoder::new(magic).context("read Apple's payload stream (bzip2)")?;
    skip(&mut decoder, source.cpio_skip).context("skip to the payload's cpio archive")?;

    let mut placed = Vec::new();
    let mut reader = CpioReader::new(&mut decoder);
    while placed.len() != assets.len() {
        let Some((name, size)) = reader.next()? else {
            bail!("Apple's payload ends before all {} pinned files are read ({} of them)", assets.len(), placed.len());
        };
        let Some(asset) = assets.iter().find(|a| a.path == name) else {
            reader.skip_body()?;
            continue;
        };
        if size as u64 != asset.size {
            bail!("Apple's {} is {size} bytes in the payload, the pin says {}", asset.name, asset.size);
        }
        let temp = cache.join(format!(".download-{}", asset.name));
        let mut out = fs::File::create(&temp).with_context(|| format!("create {}", temp.display()))?;
        let mut left = size;
        let mut buf = vec![0u8; 1 << 16];
        while left > 0 {
            let got = reader.read_body(&mut buf)?;
            if got == 0 {
                bail!("Apple's {} ends inside its body", asset.name);
            }
            out.write_all(&buf[..got])?;
            left -= got;
        }
        drop(out);
        let (bytes, digest) = oneios_common::sha256_file(&temp).with_context(|| format!("hash {}", temp.display()))?;
        if let Err(error) = check_asset(asset, bytes, &digest) {
            let _ = fs::remove_file(&temp);
            return Err(error);
        }
        let file = cache.join(asset.name);
        fs::rename(&temp, &file).with_context(|| format!("install {}", file.display()))?;
        placed.push(Placed { path: format!("{SAPD_ASSETS_DIR}/{}", asset.name), sha256: digest, bytes });
    }
    Ok(placed)
}

/// Skip `bytes` of a stream.
fn skip(reader: &mut impl Read, mut bytes: u64) -> Result<()> {
    let mut buf = vec![0u8; 1 << 16];
    while bytes > 0 {
        let want = buf.len().min(bytes as usize);
        let got = reader.read(&mut buf[..want])?;
        if got == 0 {
            bail!("the stream ends {bytes} bytes early");
        }
        bytes -= got as u64;
    }
    Ok(())
}

/// A file of a URL read front to back in `READ_AHEAD` pieces: one ranged request per piece, nothing kept but
/// the piece being read.
struct RangedReader<'a> {
    io: &'a dyn KitIo,
    url: &'a str,
    source: Option<Box<dyn KitSource>>,
    pos: u64,
    end: u64,
    buf: Vec<u8>,
    buf_at: u64,
}

impl<'a> RangedReader<'a> {
    fn new(io: &'a dyn KitIo, url: &'a str, start: u64, end: u64) -> Self {
        RangedReader { io, url, source: None, pos: start, end, buf: Vec::new(), buf_at: start }
    }

    fn fill(&mut self) -> io::Result<()> {
        if self.source.is_none() {
            let source = self.io.open(self.url).map_err(|e| io::Error::other(e.to_string()))?;
            self.source = Some(source);
        }
        let source = self.source.as_ref().expect("opened above");
        let stop = self.end.min(source.size());
        if self.pos >= stop {
            self.buf.clear();
            return Ok(());
        }
        let last = (self.pos + READ_AHEAD).min(stop) - 1;
        self.buf = source.read(self.pos, last).map_err(|e| io::Error::other(e.to_string()))?;
        self.buf_at = self.pos;
        Ok(())
    }
}

impl Read for RangedReader<'_> {
    fn read(&mut self, out: &mut [u8]) -> io::Result<usize> {
        if out.is_empty() {
            return Ok(0);
        }
        if self.buf.is_empty() || self.pos < self.buf_at || self.pos >= self.buf_at + self.buf.len() as u64 {
            self.fill()?;
            if self.buf.is_empty() {
                return Ok(0);
            }
        }
        let at = (self.pos - self.buf_at) as usize;
        let n = out.len().min(self.buf.len() - at);
        out[..n].copy_from_slice(&self.buf[at..at + n]);
        self.pos += n as u64;
        Ok(n)
    }
}

// --------------------------------------------------------------------------------------------------- XAR

/// One file entry of a XAR table of contents.
#[derive(Clone, Debug, Eq, PartialEq)]
pub struct XarFile {
    pub name: String,
    /// Offset relative to the heap start.
    pub offset: u64,
    /// Length in bytes inside the heap.
    pub length: u64,
}

/// The heap start of a XAR container and its file entries: the 28-byte header, the zlib table of contents and
/// its `<file><name>…</name><data><offset>…</offset><length>…</length></data></file>` entries.
pub fn xar_files(source: &dyn KitSource) -> Result<(u64, Vec<XarFile>)> {
    if source.size() < 28 {
        bail!("Apple's update package is {} bytes: not a XAR container", source.size());
    }
    let header = source.read(0, 27).context("read the XAR header")?;
    if &header[0..4] != b"xar!" {
        bail!("Apple's update package is not a XAR container");
    }
    let header_size = u16::from_be_bytes([header[4], header[5]]) as u64;
    let toc_size = u64::from_be_bytes(header[8..16].try_into().expect("8 bytes"));
    let toc_plain = u64::from_be_bytes(header[16..24].try_into().expect("8 bytes"));
    if header_size < 28 {
        bail!("the XAR header is {header_size} bytes");
    }
    if toc_size == 0 || toc_size > 64 << 20 {
        bail!("the XAR table of contents is {toc_size} bytes");
    }
    if source.size() < header_size + toc_size {
        bail!("the XAR container ends inside its table of contents");
    }
    let toc = source.read(header_size, header_size + toc_size - 1).context("read the XAR table of contents")?;
    let xml = inflate_zlib(&toc, (toc_plain as usize).clamp(1 << 16, 64 << 20))?;
    Ok((header_size + toc_size, parse_xar_toc(&xml)?))
}

/// The `<file>` entries of a XAR table of contents, with their `<name>`, `<offset>` and `<length>`. The same
/// subset `tools/sapd/src/xar.rs` reads (a port of go-macho's XAR reader, BSD-3-Clause, through ipatool).
pub fn parse_xar_toc(xml: &[u8]) -> Result<Vec<XarFile>> {
    let text = String::from_utf8_lossy(xml);
    let bytes = text.as_bytes();
    let mut files: Vec<XarFile> = Vec::new();
    // The open `<file>` elements, outermost first, and the open tags above the innermost one.
    let mut open: Vec<(String, u64, u64)> = Vec::new();
    let mut tags: Vec<String> = Vec::new();
    let mut i = 0;
    while i < bytes.len() {
        if bytes[i] != b'<' {
            let end = text[i..].find('<').map(|at| i + at).unwrap_or(bytes.len());
            let value = unescape(text[i..end].trim());
            if let (Some(tag), Some(file)) = (tags.last(), open.last_mut()) {
                match tag.as_str() {
                    "name" => file.0 = value,
                    "offset" => file.1 = value.trim().parse().context("a XAR offset is not a number")?,
                    "length" => file.2 = value.trim().parse().context("a XAR length is not a number")?,
                    _ => {}
                }
            }
            i = end;
            continue;
        }
        if text[i..].starts_with("<!--") {
            i = text[i..].find("-->").map(|at| i + at + 3).unwrap_or(bytes.len());
            continue;
        }
        let Some(at) = text[i..].find('>') else { break };
        let tag = &text[i + 1..i + at];
        i += at + 1;
        if tag.starts_with('?') || tag.starts_with('!') {
            continue;
        }
        if let Some(name) = tag.strip_prefix('/') {
            let name = name.trim().to_string();
            if tags.last().map(String::as_str) == Some(name.as_str()) {
                tags.pop();
            }
            if name == "file" {
                if let Some((name, offset, length)) = open.pop() {
                    if !name.is_empty() {
                        files.push(XarFile { name, offset, length });
                    }
                }
            }
            continue;
        }
        let name = tag.split_whitespace().next().unwrap_or("").to_string();
        if tag.ends_with('/') {
            // `<file .../>`: an entry without data, closed by itself.
            continue;
        }
        if name == "file" {
            open.push((String::new(), 0, 0));
        }
        tags.push(name);
    }
    Ok(files)
}

/// The five XML entities and a numeric reference, as far as a XAR table of contents uses them.
fn unescape(text: &str) -> String {
    if !text.contains('&') {
        return text.to_string();
    }
    let mut out = String::with_capacity(text.len());
    let mut rest = text;
    while let Some(at) = rest.find('&') {
        out.push_str(&rest[..at]);
        rest = &rest[at..];
        let Some(end) = rest.find(';') else {
            out.push_str(rest);
            return out;
        };
        let entity = &rest[1..end];
        match entity {
            "amp" => out.push('&'),
            "lt" => out.push('<'),
            "gt" => out.push('>'),
            "quot" => out.push('"'),
            "apos" => out.push('\''),
            other => {
                let code = other.strip_prefix('#').and_then(|n| {
                    n.strip_prefix('x').and_then(|h| u32::from_str_radix(h, 16).ok()).or_else(|| n.parse().ok())
                });
                match code.and_then(char::from_u32) {
                    Some(c) => out.push(c),
                    None => out.push_str(&rest[..=end]),
                }
            }
        }
        rest = &rest[end + 1..];
    }
    out.push_str(rest);
    out
}

// -------------------------------------------------------------------------------------------------- zlib

/// A zlib stream (`0x78 …`, RFC 1950) inflated into memory, at most `max` bytes.
pub fn inflate_zlib(data: &[u8], max: usize) -> Result<Vec<u8>> {
    if data.len() < 2 {
        bail!("a zlib stream is shorter than its header");
    }
    let cmf = data[0];
    let flg = data[1];
    if cmf & 0x0f != 8 || (u16::from(cmf) * 256 + u16::from(flg)) % 31 != 0 {
        bail!("not a zlib stream (header {cmf:02x} {flg:02x})");
    }
    if flg & 0x20 != 0 {
        bail!("a zlib stream with a preset dictionary is not read");
    }
    let mut bits = Bits::new(&data[2..]);
    let out = inflate(&mut bits, max)?;
    // The Adler-32 of the plain bytes follows the deflate stream, big-endian.
    let mut trailer = [0u8; 4];
    bits.align();
    for byte in trailer.iter_mut() {
        *byte = bits.byte()?;
    }
    if adler32(&out) != u32::from_be_bytes(trailer) {
        bail!("the zlib stream's Adler-32 does not match its bytes");
    }
    Ok(out)
}

/// A deflate stream (RFC 1951) inflated into memory, at most `max` bytes.
pub fn inflate_raw(data: &[u8], max: usize) -> Result<Vec<u8>> {
    inflate(&mut Bits::new(data), max)
}

/// A deflate stream (RFC 1951) inflated into memory, at most `max` bytes.
fn inflate(bits: &mut Bits<'_>, max: usize) -> Result<Vec<u8>> {
    let mut out: Vec<u8> = Vec::new();
    loop {
        let last = bits.take(1)?;
        match bits.take(2)? {
            0 => {
                bits.align();
                let len = bits.take(16)? as usize;
                let nlen = bits.take(16)? as usize;
                if len != (!nlen & 0xffff) {
                    bail!("a stored deflate block's length check failed");
                }
                for _ in 0..len {
                    let byte = bits.byte()?;
                    if out.len() >= max {
                        bail!("the deflate stream is larger than {max} bytes");
                    }
                    out.push(byte);
                }
            }
            1 => {
                let mut lengths = [0u8; 288];
                for (symbol, length) in lengths.iter_mut().enumerate() {
                    *length = match symbol {
                        0..=143 => 8,
                        144..=255 => 9,
                        256..=279 => 7,
                        _ => 8,
                    };
                }
                let literal = Huffman::new(&lengths)?;
                let distance = Huffman::new(&[5u8; 30])?;
                inflate_block(bits, &literal, &distance, &mut out, max)?;
            }
            2 => {
                let hlit = bits.take(5)? as usize + 257;
                let hdist = bits.take(5)? as usize + 1;
                let hclen = bits.take(4)? as usize + 4;
                const ORDER: [usize; 19] = [16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15];
                let mut code_lengths = [0u8; 19];
                for index in ORDER.iter().take(hclen) {
                    code_lengths[*index] = bits.take(3)? as u8;
                }
                let code = Huffman::new(&code_lengths)?;
                let mut lengths = vec![0u8; hlit + hdist];
                let mut at = 0;
                while at < lengths.len() {
                    let symbol = code.decode(bits)?;
                    match symbol {
                        0..=15 => {
                            lengths[at] = symbol as u8;
                            at += 1;
                        }
                        16 => {
                            if at == 0 {
                                bail!("a deflate repeat code with nothing before it");
                            }
                            let before = lengths[at - 1];
                            let repeat = 3 + bits.take(2)? as usize;
                            for _ in 0..repeat {
                                if at >= lengths.len() {
                                    bail!("a deflate repeat code runs past the code lengths");
                                }
                                lengths[at] = before;
                                at += 1;
                            }
                        }
                        17 | 18 => {
                            let repeat =
                                if symbol == 17 { 3 + bits.take(3)? as usize } else { 11 + bits.take(7)? as usize };
                            if at + repeat > lengths.len() {
                                bail!("a deflate zero repeat runs past the code lengths");
                            }
                            at += repeat;
                        }
                        _ => bail!("a deflate code length symbol {symbol} does not exist"),
                    }
                }
                let literal = Huffman::new(&lengths[..hlit])?;
                let distance = Huffman::new(&lengths[hlit..])?;
                inflate_block(bits, &literal, &distance, &mut out, max)?;
            }
            _ => bail!("a deflate block type 3 does not exist"),
        }
        if last == 1 {
            return Ok(out);
        }
    }
}

const LENGTH_BASE: [u16; 29] =
    [3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258];
const LENGTH_EXTRA: [u8; 29] = [0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0];
const DISTANCE_BASE: [u16; 30] = [
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
    8193, 12289, 16385, 24577,
];
const DISTANCE_EXTRA: [u8; 30] =
    [0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13];

/// One Huffman-coded deflate block into `out`.
fn inflate_block(
    bits: &mut Bits<'_>,
    literal: &Huffman,
    distance: &Huffman,
    out: &mut Vec<u8>,
    max: usize,
) -> Result<()> {
    loop {
        let symbol = literal.decode(bits)?;
        match symbol {
            0..=255 => {
                if out.len() >= max {
                    bail!("the deflate stream is larger than {max} bytes");
                }
                out.push(symbol as u8);
            }
            256 => return Ok(()),
            257..=285 => {
                let index = symbol as usize - 257;
                let length = LENGTH_BASE[index] as usize + bits.take(LENGTH_EXTRA[index] as u32)? as usize;
                let symbol = distance.decode(bits)? as usize;
                if symbol >= 30 {
                    bail!("a deflate distance symbol {symbol} does not exist");
                }
                let back = DISTANCE_BASE[symbol] as usize + bits.take(DISTANCE_EXTRA[symbol] as u32)? as usize;
                if back > out.len() {
                    bail!("a deflate copy reaches {back} bytes back, before the start");
                }
                if out.len() + length > max {
                    bail!("the deflate stream is larger than {max} bytes");
                }
                let from = out.len() - back;
                for at in from..from + length {
                    let byte = out[at];
                    out.push(byte);
                }
            }
            _ => bail!("a deflate literal symbol {symbol} does not exist"),
        }
    }
}

/// A canonical Huffman code: how many codes of each length, and the symbols in code order (puff's tables).
struct Huffman {
    count: [u16; 16],
    symbol: Vec<u16>,
}

impl Huffman {
    fn new(lengths: &[u8]) -> Result<Huffman> {
        let mut count = [0u16; 16];
        for length in lengths {
            if *length > 15 {
                bail!("a deflate code length {length} is too long");
            }
            count[*length as usize] += 1;
        }
        if count[0] as usize == lengths.len() {
            // No code at all: a block that uses one is broken, and a distance tree may legitimately be empty.
            return Ok(Huffman { count, symbol: Vec::new() });
        }
        let mut left = 1i32;
        for length in 1..16 {
            left = (left << 1) - count[length] as i32;
            if left < 0 {
                bail!("a deflate code is over-subscribed");
            }
        }
        let mut offsets = [0u16; 16];
        for length in 1..15 {
            offsets[length + 1] = offsets[length] + count[length];
        }
        let mut symbol = vec![0u16; lengths.len()];
        for (index, length) in lengths.iter().enumerate() {
            if *length != 0 {
                symbol[offsets[*length as usize] as usize] = index as u16;
                offsets[*length as usize] += 1;
            }
        }
        Ok(Huffman { count, symbol })
    }

    fn decode(&self, bits: &mut Bits<'_>) -> Result<u16> {
        let mut code = 0i32;
        let mut first = 0i32;
        let mut index = 0i32;
        for length in 1..16 {
            code |= bits.take(1)? as i32;
            let count = self.count[length] as i32;
            if code - count < first {
                let at = (index + (code - first)) as usize;
                return self.symbol.get(at).copied().ok_or_else(|| anyhow!("a deflate symbol is out of range"));
            }
            index += count;
            first = (first + count) << 1;
            code <<= 1;
        }
        bail!("a deflate code is not in the table")
    }
}

/// A deflate bit reader (least significant bit first); the position is a bit count into the data.
struct Bits<'a> {
    data: &'a [u8],
    at: usize,
}

impl<'a> Bits<'a> {
    fn new(data: &'a [u8]) -> Self {
        Bits { data, at: 0 }
    }

    fn take(&mut self, want: u32) -> Result<u32> {
        let mut value = 0u32;
        for index in 0..want as usize {
            let bit = self.at + index;
            let byte = *self.data.get(bit / 8).ok_or_else(|| anyhow!("a deflate stream ends early"))?;
            value |= (((byte >> (bit % 8)) & 1) as u32) << index;
        }
        self.at += want as usize;
        Ok(value)
    }

    fn byte(&mut self) -> Result<u8> {
        let byte = *self.data.get(self.at / 8).ok_or_else(|| anyhow!("a deflate stream ends early"))?;
        self.at += 8;
        Ok(byte)
    }

    /// Drop the bits of the current byte (a stored block and the trailer start at a byte).
    fn align(&mut self) {
        self.at = self.at.div_ceil(8) * 8;
    }
}

/// Adler-32 of bytes (RFC 1950).
pub fn adler32(data: &[u8]) -> u32 {
    let (mut a, mut b) = (1u32, 0u32);
    for chunk in data.chunks(5552) {
        for byte in chunk {
            a += *byte as u32;
            b += a;
        }
        a %= 65521;
        b %= 65521;
    }
    (b << 16) | a
}

// ------------------------------------------------------------------------------------------------- bzip2

/// A streaming bzip2 decoder (one block in memory at a time). The payload's filesystem stream is bzip2; the
/// reference reads it with `bzip2-rs`, and this is the same format read here, because the crate the kit is
/// fetched with has no bzip2 library. Every block's CRC-32 and the stream's are checked.
pub struct BzDecoder<R: Read> {
    source: R,
    /// Bits read but not used yet, most significant first.
    held: u64,
    count: u32,
    /// The plain bytes of the block being read, and how many are left.
    block: Vec<u8>,
    at: usize,
    stream_crc: u32,
    done: bool,
    /// False until the stream header is read.
    started: bool,
    /// The most bytes one block may hold (the stream header's level).
    max_block: usize,
    /// The coding table the symbols being read come from.
    table: usize,
}

impl<R: Read> BzDecoder<R> {
    /// A decoder of the bzip2 stream in `source`.
    pub fn new(source: R) -> Result<Self> {
        Ok(BzDecoder {
            source,
            held: 0,
            count: 0,
            block: Vec::new(),
            at: 0,
            stream_crc: 0,
            done: false,
            started: false,
            max_block: 900_000,
            table: 0,
        })
    }

    fn byte(&mut self) -> Result<u8> {
        let mut byte = [0u8; 1];
        self.source.read_exact(&mut byte).map_err(|e| anyhow!("the bzip2 stream ends early: {e}"))?;
        Ok(byte[0])
    }

    fn take(&mut self, want: u32) -> Result<u32> {
        while self.count < want {
            let byte = self.byte()?;
            self.held = (self.held << 8) | byte as u64;
            self.count += 8;
        }
        let shift = self.count - want;
        let value = ((self.held >> shift) & ((1u64 << want) - 1)) as u32;
        self.count -= want;
        self.held &= (1u64 << self.count) - 1;
        Ok(value)
    }

    fn bit(&mut self) -> Result<u32> {
        self.take(1)
    }

    /// Read the next block into `self.block`; false at the end of the stream.
    fn fill(&mut self) -> Result<bool> {
        if !self.started {
            let magic = self.take(24)?;
            if magic != 0x425A68 {
                bail!("not a bzip2 stream (header {magic:06x})");
            }
            let level = self.take(8)?;
            if !(b'1' as u32..=b'9' as u32).contains(&level) {
                bail!("a bzip2 block size {level} does not exist");
            }
            self.max_block = (level - b'0' as u32) as usize * 100_000;
            self.started = true;
        }
        let magic = ((self.take(24)? as u64) << 24) | self.take(24)? as u64;
        if magic == 0x177245385090 {
            let stored = self.take(32)?;
            if stored != self.stream_crc {
                bail!("the bzip2 stream's CRC does not match its blocks");
            }
            self.done = true;
            return Ok(false);
        }
        if magic != 0x314159265359 {
            bail!("a bzip2 block magic {magic:012x} does not exist");
        }
        let stored_crc = self.take(32)?;
        if self.bit()? != 0 {
            bail!("a randomised bzip2 block is not read");
        }
        let orig_ptr = self.take(24)? as usize;

        // The symbols in use: 16 groups of 16 bits.
        let groups = self.take(16)?;
        let mut in_use: Vec<u8> = Vec::new();
        for index in 0..16 {
            if groups & (1 << (15 - index)) == 0 {
                continue;
            }
            let bits = self.take(16)?;
            for bit in 0..16 {
                if bits & (1 << (15 - bit)) != 0 {
                    in_use.push((index * 16 + bit) as u8);
                }
            }
        }
        if in_use.is_empty() {
            bail!("a bzip2 block uses no symbol");
        }
        let alpha = in_use.len() + 2;

        let groups = self.take(3)? as usize;
        if !(2..=6).contains(&groups) {
            bail!("a bzip2 block has {groups} coding tables");
        }
        let selectors = self.take(15)? as usize;
        if selectors == 0 {
            bail!("a bzip2 block has no selector");
        }
        // The selectors, move-to-front coded over the tables.
        let mut order: Vec<u8> = (0..groups as u8).collect();
        let mut chosen: Vec<u8> = Vec::with_capacity(selectors);
        for _ in 0..selectors {
            let mut at = 0usize;
            while self.bit()? == 1 {
                at += 1;
                if at >= groups {
                    bail!("a bzip2 selector names a table that does not exist");
                }
            }
            let table = order.remove(at);
            order.insert(0, table);
            chosen.push(table);
        }

        // The code lengths of each table, delta coded from a 5-bit start.
        let mut tables: Vec<BzTable> = Vec::with_capacity(groups);
        for _ in 0..groups {
            let mut lengths = vec![0u8; alpha];
            let mut current = self.take(5)? as i32;
            for length in lengths.iter_mut() {
                while self.bit()? == 1 {
                    if self.bit()? == 0 {
                        current += 1;
                    } else {
                        current -= 1;
                    }
                    if !(1..=20).contains(&current) {
                        bail!("a bzip2 code length {current} is out of range");
                    }
                }
                *length = current as u8;
            }
            tables.push(BzTable::new(&lengths)?);
        }

        // The block's symbols: runs of the front byte and move-to-front values.
        let mut counts = [0u32; 256];
        let mut data: Vec<u32> = Vec::new();
        let mut front: Vec<u8> = in_use.clone();
        let mut selector = 0usize;
        let mut left_in_group = 0usize;
        let mut run = 0u64;
        let mut run_bit = 0u32;
        let mut next = self.symbol(&tables, &chosen, &mut selector, &mut left_in_group)?;
        loop {
            if next == 0 || next == 1 {
                // RUNA / RUNB: the length of a run of the front byte, in bijective base 2.
                loop {
                    run += ((next as u64) + 1) << run_bit;
                    run_bit += 1;
                    if run > (1 << 40) {
                        bail!("a bzip2 run is too long");
                    }
                    next = self.symbol(&tables, &chosen, &mut selector, &mut left_in_group)?;
                    if next > 1 {
                        break;
                    }
                }
                let byte = front[0];
                counts[byte as usize] += run as u32;
                if data.len() as u64 + run > self.max_block as u64 {
                    bail!("a bzip2 block is larger than its block size");
                }
                data.extend(std::iter::repeat_n(byte as u32, run as usize));
                run = 0;
                run_bit = 0;
                continue;
            }
            if next as usize == alpha - 1 {
                break;
            }
            let at = next as usize - 1;
            if at >= front.len() {
                bail!("a bzip2 move-to-front index {at} is out of range");
            }
            let byte = front.remove(at);
            front.insert(0, byte);
            counts[byte as usize] += 1;
            if data.len() >= self.max_block {
                bail!("a bzip2 block is larger than its block size");
            }
            data.push(byte as u32);
            next = self.symbol(&tables, &chosen, &mut selector, &mut left_in_group)?;
        }

        let n = data.len();
        if n == 0 || orig_ptr >= n {
            bail!("a bzip2 block's pointer {orig_ptr} is not inside its {n} bytes");
        }

        // The inverse Burrows-Wheeler transform: `data` holds the last column.
        let mut starts = [0u32; 256];
        let mut total = 0u32;
        for symbol in 0..256 {
            starts[symbol] = total;
            total += counts[symbol];
        }
        for index in 0..n {
            let symbol = (data[index] & 0xff) as usize;
            let at = starts[symbol] as usize;
            starts[symbol] += 1;
            data[at] |= (index as u32) << 8;
        }
        let mut at = (data[orig_ptr] >> 8) as usize;

        // The bytes are run-length coded (four equal bytes and a count): undo that, and check the block's CRC.
        // The count ends a run: the next four equal bytes start a new one (bzip2's own state machine).
        let mut plain: Vec<u8> = Vec::with_capacity(n);
        let mut run_byte = 0u8;
        let mut run_len = 0usize;
        let mut index = 0usize;
        while index < n {
            let entry = data[at];
            at = (entry >> 8) as usize;
            let byte = (entry & 0xff) as u8;
            index += 1;
            plain.push(byte);
            if run_len > 0 && byte == run_byte {
                run_len += 1;
            } else {
                run_byte = byte;
                run_len = 1;
            }
            if run_len == 4 {
                if index >= n {
                    bail!("a bzip2 run ends without its count");
                }
                let entry = data[at];
                at = (entry >> 8) as usize;
                let repeat = (entry & 0xff) as usize;
                index += 1;
                plain.extend(std::iter::repeat_n(byte, repeat));
                run_len = 0;
            }
        }
        let crc = bz_crc32(&plain);
        if crc != stored_crc {
            bail!("a bzip2 block's CRC does not match its bytes");
        }
        self.stream_crc = (self.stream_crc << 1) | (self.stream_crc >> 31);
        self.stream_crc ^= crc;
        self.block = plain;
        self.at = 0;
        Ok(true)
    }

    /// The next symbol of the block: a table is chosen for every 50 symbols.
    fn symbol(
        &mut self,
        tables: &[BzTable],
        chosen: &[u8],
        selector: &mut usize,
        left_in_group: &mut usize,
    ) -> Result<u16> {
        if *left_in_group == 0 {
            let table = *chosen.get(*selector).ok_or_else(|| anyhow!("a bzip2 block runs out of selectors"))? as usize;
            *selector += 1;
            *left_in_group = 50;
            self.table = table;
        }
        *left_in_group -= 1;
        let table = tables.get(self.table).ok_or_else(|| anyhow!("a bzip2 selector names no table"))?;
        let mut length = table.min;
        let mut value = self.take(length as u32)? as i32;
        while length <= table.max && value > table.limit[length] {
            length += 1;
            value = (value << 1) | self.bit()? as i32;
        }
        if length > table.max {
            bail!("a bzip2 code is not in its table");
        }
        let index = value - table.base[length];
        if index < 0 || index as usize >= table.perm.len() {
            bail!("a bzip2 symbol is out of range");
        }
        Ok(table.perm[index as usize])
    }
}

/// One bzip2 coding table: the canonical code as `limit`, `base` and `perm` (bzip2's own decode tables).
struct BzTable {
    min: usize,
    max: usize,
    limit: [i32; 25],
    base: [i32; 25],
    perm: Vec<u16>,
}

impl BzTable {
    fn new(lengths: &[u8]) -> Result<BzTable> {
        let min = *lengths.iter().min().unwrap_or(&1) as usize;
        let max = *lengths.iter().max().unwrap_or(&1) as usize;
        if min == 0 || max > 20 {
            bail!("a bzip2 code length is out of range ({min}..{max})");
        }
        let mut perm = vec![0u16; lengths.len()];
        let mut at = 0;
        for length in min..=max {
            for (symbol, value) in lengths.iter().enumerate() {
                if *value as usize == length {
                    perm[at] = symbol as u16;
                    at += 1;
                }
            }
        }
        let mut base = [0i32; 25];
        for length in lengths {
            base[*length as usize + 1] += 1;
        }
        for index in 1..25 {
            base[index] += base[index - 1];
        }
        let mut limit = [0i32; 25];
        let mut value = 0i32;
        for length in min..=max {
            value += base[length + 1] - base[length];
            limit[length] = value - 1;
            value <<= 1;
        }
        for length in (min + 1)..=max {
            base[length] = ((limit[length - 1] + 1) << 1) - base[length];
        }
        Ok(BzTable { min, max, limit, base, perm })
    }
}

impl<R: Read> Read for BzDecoder<R> {
    fn read(&mut self, out: &mut [u8]) -> io::Result<usize> {
        if out.is_empty() {
            return Ok(0);
        }
        while self.at >= self.block.len() {
            if self.done {
                return Ok(0);
            }
            let more = self.fill().map_err(|e| io::Error::other(e.to_string()))?;
            if !more {
                return Ok(0);
            }
        }
        let n = out.len().min(self.block.len() - self.at);
        out[..n].copy_from_slice(&self.block[self.at..self.at + n]);
        self.at += n;
        Ok(n)
    }
}

/// bzip2's CRC-32 (polynomial 0x04C11DB7, most significant bit first, no reflection).
pub fn bz_crc32(data: &[u8]) -> u32 {
    let mut crc = 0xffff_ffffu32;
    for byte in data {
        crc ^= (*byte as u32) << 24;
        for _ in 0..8 {
            crc = if crc & 0x8000_0000 != 0 { (crc << 1) ^ 0x04C1_1DB7 } else { crc << 1 };
        }
    }
    !crc
}

// -------------------------------------------------------------------------------------------------- cpio

/// A streaming reader of the old portable ASCII cpio format Apple's software-update payload uses (the same
/// reader as `tools/sapd/src/cpio.rs`, a port of ipatool v2.7.0 `internal/sap/cpio`, MIT).
pub struct CpioReader<R: Read> {
    source: R,
    /// Bytes of the current entry's body not read yet.
    left: usize,
}

impl<R: Read> CpioReader<R> {
    pub fn new(source: R) -> Self {
        CpioReader { source, left: 0 }
    }

    /// The next entry's name and size; `None` at the trailer. The body must be read or skipped first.
    pub fn next(&mut self) -> Result<Option<(String, usize)>> {
        if self.left != 0 {
            bail!("a cpio entry's body was not read");
        }
        let mut header = [0u8; 76];
        self.source.read_exact(&mut header).map_err(|e| anyhow!("read a cpio header: {e}"))?;
        if &header[..6] != b"070707" {
            bail!("not a cpio header ({:?})", &header[..6]);
        }
        let name_size = octal(&header[59..65])?;
        let file_size = octal(&header[65..76])?;
        if name_size == 0 {
            bail!("a cpio entry has no name");
        }
        let mut name = vec![0u8; name_size];
        self.source.read_exact(&mut name).map_err(|e| anyhow!("read a cpio name: {e}"))?;
        if name.last() != Some(&0) {
            bail!("a cpio name is not NUL-terminated");
        }
        name.pop();
        if name == b"TRAILER!!!" {
            return Ok(None);
        }
        self.left = file_size;
        Ok(Some((String::from_utf8_lossy(&name).into_owned(), file_size)))
    }

    /// Read up to `buf.len()` bytes of the current entry's body.
    pub fn read_body(&mut self, buf: &mut [u8]) -> Result<usize> {
        if self.left == 0 {
            return Ok(0);
        }
        let want = buf.len().min(self.left);
        let got = self.source.read(&mut buf[..want])?;
        self.left -= got;
        Ok(got)
    }

    /// Skip the rest of the current entry's body.
    pub fn skip_body(&mut self) -> Result<()> {
        let mut scratch = [0u8; 8192];
        while self.read_body(&mut scratch)? != 0 {}
        Ok(())
    }
}

fn octal(bytes: &[u8]) -> Result<usize> {
    let text = std::str::from_utf8(bytes).map_err(|_| anyhow!("a cpio field is not ASCII"))?;
    usize::from_str_radix(text.trim(), 8).map_err(|_| anyhow!("{text:?} is not an octal cpio field"))
}

// ------------------------------------------------------------------------------------- the phone's edges

/// The zstd stream at `path`, read with the `zstd` program (`oneios_image::archive` does the same: the tool
/// has no zstd library of its own).
pub fn zstd_program(path: &Path) -> Result<Box<dyn Read>> {
    let mut child = std::process::Command::new("zstd")
        .args(["-dc"])
        .arg(path)
        .stdin(std::process::Stdio::null())
        .stdout(std::process::Stdio::piped())
        .stderr(std::process::Stdio::null())
        .spawn()
        .map_err(|e| anyhow!("zstd is missing ({e}): the kit's archive is zstd-compressed"))?;
    let out = child.stdout.take().ok_or_else(|| anyhow!("zstd gave no output"))?;
    Ok(Box::new(ChildReader { child: Some(child), out }))
}

/// The standard output of a program, reaped when the reader is dropped.
struct ChildReader {
    child: Option<std::process::Child>,
    out: std::process::ChildStdout,
}

impl Read for ChildReader {
    fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
        self.out.read(buf)
    }
}

impl Drop for ChildReader {
    fn drop(&mut self) {
        if let Some(mut child) = self.child.take() {
            let _ = child.wait();
        }
    }
}

// ------------------------------------------------------------------------------------------------- the CLI

/// `oneios-tool sapd kit-fetch ARGS...` with `io` as its network and zstd; returns the exit status.
pub fn main_with(io: &dyn KitIo, args: &[String]) -> i32 {
    if args.iter().any(|a| a == "--help" || a == "-h") {
        println!("{}", usage());
        return 0;
    }
    let opts = match parse(args) {
        Ok(opts) => opts,
        Err(text) => {
            eprintln!("oneios-tool sapd kit-fetch: {text}");
            eprintln!("{}", usage());
            return 3;
        }
    };
    match run(io, &opts) {
        Ok(Outcome::Placed(files)) => {
            for file in &files {
                println!("{}", file.line());
            }
            println!("@@KIT placed: {} files", files.len());
            0
        }
        Ok(Outcome::Nothing(why)) => {
            println!("@@KIT none: {why}");
            0
        }
        Err(error) => {
            println!("@@KIT error: {error:#}");
            1
        }
    }
}
