//! The tests of `kit.rs`: the digest check, the unpack, the asset pins, the output lines, and that a tampered
//! archive or a tampered Apple file is refused. Nothing here needs the network: the kit and Apple's package are
//! made in the test (the bzip2 and gzip streams with the host's programs, skipped when they are missing).

use std::collections::HashMap;
use std::io::{self, Read, Write};
use std::path::{Path, PathBuf};

use crate::kit::*;

fn root() -> PathBuf {
    Path::new(env!("CARGO_MANIFEST_DIR")).join("../../../..")
}

fn temp(name: &str) -> PathBuf {
    let dir = std::env::temp_dir().join(format!("oneios-sapd-kit-{name}-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();
    dir
}

/// A file's bytes, as a source over memory.
struct MemSource(Vec<u8>);

impl KitSource for MemSource {
    fn size(&self) -> u64 {
        self.0.len() as u64
    }

    fn read(&self, start: u64, end: u64) -> anyhow::Result<Vec<u8>> {
        if end < start || end >= self.0.len() as u64 {
            anyhow::bail!("range {start}-{end} is outside the {} bytes", self.0.len());
        }
        Ok(self.0[start as usize..=end as usize].to_vec())
    }
}

/// The kit's server: the files of each URL, and the GitHub API's answer. `zstd` is the identity here (the tests'
/// archives are plain tar streams); `zstd_program` is tried by its own test.
struct FakeIo {
    files: HashMap<String, Vec<u8>>,
    opened: std::cell::RefCell<Vec<String>>,
}

impl FakeIo {
    fn new() -> Self {
        FakeIo { files: HashMap::new(), opened: std::cell::RefCell::new(Vec::new()) }
    }

    fn with(mut self, url: &str, body: &[u8]) -> Self {
        self.files.insert(url.to_string(), body.to_vec());
        self
    }
}

impl KitIo for FakeIo {
    fn open(&self, url: &str) -> anyhow::Result<Box<dyn KitSource>> {
        self.opened.borrow_mut().push(url.to_string());
        match self.files.get(url) {
            Some(body) => Ok(Box::new(MemSource(body.clone()))),
            None => anyhow::bail!("no such URL {url}"),
        }
    }

    fn download(&self, url: &str, dest: &Path) -> anyhow::Result<()> {
        let body = self.files.get(url).ok_or_else(|| anyhow::anyhow!("no such URL {url}"))?;
        std::fs::write(dest, body)?;
        Ok(())
    }

    fn zstd(&self, path: &Path) -> anyhow::Result<Box<dyn Read>> {
        Ok(Box::new(std::fs::File::open(path)?))
    }
}

// ------------------------------------------------------------------------------------------- tar and cpio

fn write_octal(field: &mut [u8], value: u64, width: usize) {
    let text = format!("{value:0width$o}", width = width);
    field[..width].copy_from_slice(text.as_bytes());
    if field.len() > width {
        field[width] = 0;
    }
}

/// One ustar entry of a test archive.
fn tar_entry(out: &mut Vec<u8>, name: &str, mode: u32, kind: u8, body: &[u8]) {
    let mut header = [0u8; 512];
    header[..name.len()].copy_from_slice(name.as_bytes());
    write_octal(&mut header[100..108], mode as u64, 7);
    write_octal(&mut header[108..116], 0, 7);
    write_octal(&mut header[116..124], 0, 7);
    write_octal(&mut header[124..136], body.len() as u64, 11);
    write_octal(&mut header[136..148], 0, 11);
    header[156] = kind;
    header[257..262].copy_from_slice(b"ustar");
    header[263..265].copy_from_slice(b"00");
    header[148..156].fill(b' ');
    let sum: u32 = header.iter().map(|b| *b as u32).sum();
    write_octal(&mut header[148..156], sum as u64, 6);
    header[154] = 0;
    header[155] = b' ';
    out.extend_from_slice(&header);
    out.extend_from_slice(body);
    out.extend(std::iter::repeat_n(0u8, (512 - body.len() % 512) % 512));
}

/// A ustar archive of `(name, mode, body)` regular files, ended by the two zero blocks.
fn tar(entries: &[(&str, u32, &[u8])]) -> Vec<u8> {
    let mut out = Vec::new();
    for (name, mode, body) in entries {
        tar_entry(&mut out, name, *mode, b'0', body);
    }
    out.extend(std::iter::repeat_n(0u8, 1024));
    out
}

/// The members a kit must carry, as a test archive.
fn kit_tar() -> Vec<u8> {
    let mut entries: Vec<(&str, u32, &[u8])> = Vec::new();
    for member in kit_members() {
        let body: &[u8] = if member.path == KIT_NOTICE { b"licences" } else { b"mach-o" };
        let mode = if member.executable { 0o755 } else { 0o644 };
        entries.push((member.path, mode, body));
    }
    tar(&entries)
}

/// An old ASCII cpio archive of `(name, body)` entries and its trailer.
fn cpio(entries: &[(&str, &[u8])]) -> Vec<u8> {
    let mut out = Vec::new();
    let mut push = |name: &str, body: &[u8]| {
        let mut header = [0u8; 76];
        header[..6].copy_from_slice(b"070707");
        for slot in header[6..48].chunks_mut(6) {
            slot.copy_from_slice(b"000000");
        }
        header[48..59].copy_from_slice(b"00000000000");
        write_octal(&mut header[59..65], (name.len() + 1) as u64, 6);
        write_octal(&mut header[65..76], body.len() as u64, 11);
        out.extend_from_slice(&header);
        out.extend_from_slice(name.as_bytes());
        out.push(0);
        out.extend_from_slice(body);
    };
    for (name, body) in entries {
        push(name, body);
    }
    push("TRAILER!!!", b"");
    out
}

/// A zlib stream of stored deflate blocks (the XAR table of contents of a test package).
fn zlib_stored(data: &[u8]) -> Vec<u8> {
    let mut out = vec![0x78, 0x01];
    if data.is_empty() {
        out.extend_from_slice(&[1, 0, 0, 0xff, 0xff]);
    }
    let chunks: Vec<&[u8]> = if data.is_empty() { vec![] } else { data.chunks(65535).collect() };
    for (index, chunk) in chunks.iter().enumerate() {
        let last = index + 1 == chunks.len();
        out.push(if last { 1 } else { 0 });
        out.extend_from_slice(&(chunk.len() as u16).to_le_bytes());
        out.extend_from_slice(&(!(chunk.len() as u16)).to_le_bytes());
        out.extend_from_slice(chunk);
    }
    out.extend_from_slice(&adler32(data).to_be_bytes());
    out
}

/// A XAR container whose `Payload` entry holds `payload` at `offset` of the heap.
fn xar(payload: &[u8], offset: u64) -> Vec<u8> {
    let toc_xml = format!(
        "<?xml version=\"1.0\"?><xar><toc><file id=\"1\"><name>Distribution</name><type>directory</type><file id=\"2\">\
         <name>Payload</name><type>file</type><data><offset>{offset}</offset><length>{}</length><size>{}</size>\
         <encoding style=\"application/octet-stream\"/></data></file></file></toc></xar>",
        payload.len(),
        payload.len()
    );
    let toc = zlib_stored(toc_xml.as_bytes());
    let mut out = Vec::new();
    out.extend_from_slice(b"xar!");
    out.extend_from_slice(&28u16.to_be_bytes());
    out.extend_from_slice(&1u16.to_be_bytes());
    out.extend_from_slice(&(toc.len() as u64).to_be_bytes());
    out.extend_from_slice(&(toc_xml.len() as u64).to_be_bytes());
    out.extend_from_slice(&0u32.to_be_bytes());
    out.extend_from_slice(&toc);
    out.extend(std::iter::repeat_n(0u8, offset as usize));
    out.extend_from_slice(payload);
    out
}

/// The host's `bzip2` of `data`, without its four header bytes (the kit's reader prepends them, as the
/// reference does for the payload's stream, which starts mid-entry). `None` when the program is missing.
fn bzip2_body(data: &[u8]) -> Option<Vec<u8>> {
    let mut child = std::process::Command::new("bzip2")
        .arg("-c")
        .stdin(std::process::Stdio::piped())
        .stdout(std::process::Stdio::piped())
        .stderr(std::process::Stdio::null())
        .spawn()
        .ok()?;
    child.stdin.take().unwrap().write_all(data).ok()?;
    let out = child.wait_with_output().ok()?;
    if !out.status.success() || out.stdout.len() < 4 {
        return None;
    }
    Some(out.stdout[4..].to_vec())
}

/// The host's `gzip -n` of `data`, as a raw deflate stream. `None` when the program is missing.
fn gzip_deflate(data: &[u8]) -> Option<Vec<u8>> {
    let mut child = std::process::Command::new("gzip")
        .args(["-n", "-c"])
        .stdin(std::process::Stdio::piped())
        .stdout(std::process::Stdio::piped())
        .stderr(std::process::Stdio::null())
        .spawn()
        .ok()?;
    child.stdin.take().unwrap().write_all(data).ok()?;
    let out = child.wait_with_output().ok()?;
    if !out.status.success() || out.stdout.len() < 18 {
        return None;
    }
    Some(out.stdout[10..out.stdout.len() - 8].to_vec())
}

/// Four small assets with their pins, and the package they are in (its bzip2 stream, XAR and cpio).
fn apple_package(tamper: bool) -> Option<(Vec<Asset>, AppleSource, Vec<u8>)> {
    let bodies: [(&str, &str, Vec<u8>); 4] = [
        ("CommerceKit", "./System/Library/PrivateFrameworks/CommerceKit.framework/Versions/A/CommerceKit", vec![7u8; 3000]),
        (
            "CommerceCore",
            "./System/Library/PrivateFrameworks/CommerceKit.framework/Versions/A/Frameworks/CommerceCore.framework/Versions/A/CommerceCore",
            vec![9u8; 1200],
        ),
        ("CoreFP", "./System/Library/PrivateFrameworks/CoreFP.framework/Versions/A/CoreFP", vec![3u8; 90_000]),
        ("CoreFP.icxs", "./System/Library/PrivateFrameworks/CoreFP.framework/Versions/A/CoreFP.icxs", vec![5u8; 4096]),
    ];
    let mut entries: Vec<(&str, &[u8])> = Vec::new();
    let mut assets: Vec<Asset> = Vec::new();
    // The cpio archive is written first, so the borrowed names and bodies outlive it.
    let mut archive = Vec::new();
    for (_, path, body) in bodies.iter() {
        entries.push((*path, body.as_slice()));
    }
    archive.extend_from_slice(&cpio(&entries));
    for (name, path, body) in bodies.iter() {
        let mut digest = oneios_common::sha256_hex(body);
        if tamper && *name == "CoreFP" {
            digest = "0".repeat(64);
        }
        assets.push(Asset {
            name: *name,
            path: *path,
            size: body.len() as u64,
            sha256: Box::leak(digest.into_boxed_str()),
        });
    }
    // The cpio archive follows `cpio_skip` bytes of the decompressed stream.
    let source = AppleSource { url: "https://example.invalid/OSXUpd.pkg", bz_offset: 16, cpio_skip: 0x3A4 };
    let mut plain = vec![0u8; source.cpio_skip as usize];
    plain.extend_from_slice(&archive);
    let stream = bzip2_body(&plain)?;
    let mut payload = vec![0u8; source.bz_offset as usize];
    payload.extend_from_slice(&stream);
    Some((assets, source, xar(&payload, 24)))
}

// ------------------------------------------------------------------------------------------ the kit's files

#[test]
fn pins_are_the_sapd_crates() {
    let text = std::fs::read_to_string(root().join("tools/sapd/src/assets.rs")).expect("tools/sapd/src/assets.rs");
    assert!(text.contains(UPDATE_URL), "the update package's URL differs from tools/sapd/src/assets.rs");
    for asset in ASSETS {
        assert!(
            text.contains(&format!("name: \"{}\"", asset.name)),
            "{} is not in tools/sapd/src/assets.rs",
            asset.name
        );
        assert!(
            text.contains(&format!("size: {}", asset.size)),
            "{}'s size differs from tools/sapd/src/assets.rs",
            asset.name
        );
        assert!(
            text.contains(&format!("d(\"{}\")", asset.sha256)),
            "{}'s SHA-256 differs from tools/sapd/src/assets.rs",
            asset.name
        );
    }
    assert_eq!(ASSETS.map(|a| a.name), crate::ASSET_NAMES, "the kit and the staging read the same four names");
}

#[test]
fn a_kit_holds_what_verify_materials_needs_and_nothing_of_apples() {
    let members = kit_members();
    for required in [
        crate::SAPD_DAEMON,
        crate::MESCAL_DYLIB,
        crate::STORE_DYLIB,
        crate::FAIRPLAY_DYLIB,
        crate::APPLEID_DYLIB,
        crate::ACTIVATION_DYLIB,
        crate::LOCATION_DYLIB,
        SERVICE_MANAGER,
        KIT_NOTICE,
    ] {
        let member = members.iter().find(|m| m.path == required).unwrap_or_else(|| panic!("the kit has no {required}"));
        assert!(member.required, "{required} must be in every kit");
    }
    assert!(!members.iter().any(|m| m.path == SERVICE_OSLOG && m.required), "oneios-oslog goes only when it was built");
    for member in &members {
        assert!(!member.path.starts_with('/') && !member.path.contains(".."), "{}", member.path);
        assert!(!member.path.starts_with("sapd-home/"), "the kit must not carry Apple's files");
    }
    assert!(!members.iter().any(|m| crate::ASSET_NAMES.contains(&m.path)));
}

#[test]
fn the_checksum_line_is_read_and_a_wrong_one_is_refused() {
    let good = format!("{}  sapd-kit-1.2.3.tar.zst\n", "A".repeat(64));
    assert_eq!(parse_sha256_line(good.as_bytes()).unwrap(), "a".repeat(64));
    assert!(parse_sha256_line(b"").is_err());
    assert!(parse_sha256_line(b"not a checksum\n").is_err());
    assert!(parse_sha256_line(format!("{}\n", "z".repeat(64)).as_bytes()).is_err());
}

#[test]
fn the_command_line_is_out_release_and_nothing_else() {
    let args = ["--out".to_string(), "/tmp/kit".to_string(), "--release".to_string(), "sapd-kit-1.2.3".to_string()];
    assert_eq!(parse(&args[..]).unwrap(), Opts { out: PathBuf::from("/tmp/kit"), release: Some("1.2.3".to_string()) });
    assert_eq!(parse(&["--out".to_string(), "d".to_string()][..]).unwrap().release, None);
    assert_eq!(check_version("v1.2.3").unwrap(), "1.2.3");
    assert!(check_version("sapd-kit-1.2.3-rc1").is_ok());
    assert!(check_version("../../etc").is_err());
    assert!(check_version("").is_err());
    for wrong in [vec![], vec!["--out".to_string()], vec!["--nope".to_string(), "x".to_string()]] {
        assert!(parse(&wrong).is_err(), "{wrong:?}");
    }
    // A wrong command line ends with 3, --help with 0.
    let io = FakeIo::new();
    assert_eq!(main_with(&io, &["--out".to_string()]), 3);
    assert_eq!(main_with(&io, &["--help".to_string()]), 0);
}

#[test]
fn the_kit_is_unpacked_file_by_file_with_its_modes() {
    let dir = temp("unpack");
    let placed = unpack_kit(&kit_tar()[..], &dir).unwrap();
    let paths: Vec<&str> = placed.iter().map(|p| p.path.as_str()).collect();
    assert_eq!(paths, kit_members().iter().map(|m| m.path).collect::<Vec<_>>());
    for file in &placed {
        let on_disk = dir.join(&file.path);
        let (bytes, sha256) = oneios_common::sha256_file(&on_disk).unwrap();
        assert_eq!((bytes, sha256), (file.bytes, file.sha256.clone()));
        let mode = std::os::unix::fs::PermissionsExt::mode(&std::fs::metadata(&on_disk).unwrap().permissions());
        let member = kit_members().into_iter().find(|m| m.path == file.path).unwrap();
        assert_eq!(mode & 0o777, if member.executable { 0o755 } else { 0o644 }, "{}", file.path);
        // One line per file: the path relative to DIR, the SHA-256, the size.
        assert_eq!(file.line(), format!("@@KIT file: {} {} {}", file.path, file.sha256, file.bytes));
    }
    assert_eq!(placed.len(), kit_members().len());
    std::fs::remove_dir_all(dir).unwrap();
}

#[test]
fn an_unpack_refuses_apples_files_strange_paths_and_short_kits() {
    let dir = temp("unpack-refuse");
    let members = kit_members();

    // An Apple file in the archive.
    let mut apple = Vec::new();
    tar_entry(&mut apple, "sapd-home/Library/Caches/ipatool/sap/apple-assets-v2/CoreFP", 0o644, b'0', b"apple");
    apple.extend(std::iter::repeat_n(0u8, 1024));
    let error = unpack_kit(&apple[..], &dir).unwrap_err().to_string();
    assert!(error.contains("must not carry Apple's file"), "{error}");

    // A path that leaves the directory, a link, a member that is not the kit's, a program without its bit.
    for (name, mode, kind, body, expected) in [
        ("../outside", 0o644, b'0', &b"x"[..], "not a path inside"),
        ("/etc/passwd", 0o644, b'0', &b"x"[..], "not a path inside"),
        ("lib/link", 0o755, b'2', &b"x"[..], "is not a regular file"),
        ("README", 0o644, b'0', &b"x"[..], "unexpected file"),
    ] {
        let mut archive = Vec::new();
        tar_entry(&mut archive, name, mode, kind, body);
        archive.extend(std::iter::repeat_n(0u8, 1024));
        let error = unpack_kit(&archive[..], &dir).unwrap_err().to_string();
        assert!(error.contains(expected), "{name}: {error}");
    }

    let mut without_bit = Vec::new();
    tar_entry(&mut without_bit, members[0].path, 0o644, b'0', b"mach-o");
    without_bit.extend(std::iter::repeat_n(0u8, 1024));
    let error = unpack_kit(&without_bit[..], &dir).unwrap_err().to_string();
    assert!(error.contains("no execute bit"), "{error}");

    // A kit that leaves a required file out, and one that carries a file twice.
    let short: Vec<(&str, u32, &[u8])> =
        members.iter().filter(|m| m.path != SERVICE_MANAGER).map(|m| (m.path, 0o755, &b"x"[..])).collect();
    let error = unpack_kit(&tar(&short)[..], &dir).unwrap_err().to_string();
    assert!(error.contains(SERVICE_MANAGER), "{error}");

    let mut twice: Vec<(&str, u32, &[u8])> = members.iter().map(|m| (m.path, 0o755, &b"x"[..])).collect();
    twice.push((members[0].path, 0o755, &b"x"[..]));
    let error = unpack_kit(&tar(&twice)[..], &dir).unwrap_err().to_string();
    assert!(error.contains("twice"), "{error}");

    std::fs::remove_dir_all(dir).unwrap();
}

// ---------------------------------------------------------------------------------------------- the run

/// A fake server with a kit of `version` and the `.sha256` its bytes really have (or another digest).
fn server(version: &str, archive: &[u8], digest: Option<&str>) -> FakeIo {
    let tag = kit_tag(version);
    let asset = kit_asset(version);
    let digest = digest.map(str::to_string).unwrap_or_else(|| oneios_common::sha256_hex(archive));
    FakeIo::new()
        .with(&asset_url(&tag, &format!("{asset}.sha256")), format!("{digest}  {asset}\n").as_bytes())
        .with(&asset_url(&tag, &asset), archive)
}

#[test]
fn a_tampered_archive_is_not_unpacked_and_nothing_is_left() {
    let dir = temp("tampered");
    let out = dir.join("kit");
    let archive = kit_tar();
    let io = server("1.2.3", &archive, Some(&"0".repeat(64)));
    let opts = Opts { out: out.clone(), release: Some("1.2.3".to_string()) };
    let error = run(&io, &opts).unwrap_err().to_string();
    assert!(error.contains("not unpacked"), "{error}");
    assert!(!out.exists(), "a refused kit leaves no directory behind");
    // The download is not even asked for the second time: nothing was unpacked from the first.
    assert!(!io.opened.borrow().iter().any(|url| url.contains("apple.com")), "Apple's package was not fetched");
    std::fs::remove_dir_all(dir).unwrap();
}

#[test]
fn a_directory_that_is_not_empty_is_refused_and_left_alone() {
    let dir = temp("not-empty");
    let out = dir.join("kit");
    std::fs::create_dir_all(&out).unwrap();
    std::fs::write(out.join("mine"), b"mine").unwrap();
    let io = server("1.2.3", &kit_tar(), None);
    let error = run(&io, &Opts { out: out.clone(), release: Some("1.2.3".to_string()) }).unwrap_err().to_string();
    assert!(error.contains("is not empty"), "{error}");
    assert_eq!(std::fs::read(out.join("mine")).unwrap(), b"mine");
    assert_eq!(std::fs::read_dir(&out).unwrap().count(), 1);
    std::fs::remove_dir_all(dir).unwrap();
}

#[test]
fn nothing_to_do_when_no_kit_release_is_published() {
    let dir = temp("none");
    let out = dir.join("kit");
    let io = FakeIo::new().with(&releases_url(), b"[{\"tag_name\": \"v1.2.3\"}]");
    let outcome = run(&io, &Opts { out: out.clone(), release: None }).unwrap();
    assert_eq!(outcome, Outcome::Nothing(format!("no {KIT_TAG_PREFIX}* release of {REPO} is published")));
    assert!(!out.exists(), "nothing to do writes nothing");
    std::fs::remove_dir_all(dir).unwrap();
}

#[test]
fn the_newest_kit_release_is_the_one_without_a_tag() {
    let io = FakeIo::new().with(
        &releases_url(),
        b"[{\"tag_name\": \"v1.2.4\"}, {\"tag_name\": \"sapd-kit-1.2.3\"}, {\"tag_name\": \"sapd-kit-1.0.0\"}]",
    );
    assert_eq!(newest_kit_tag(&io).unwrap(), Some("1.2.3".to_string()));
    let io = FakeIo::new().with(&releases_url(), b"[{\"tag_name\": \"v1.2.4\"}]");
    assert_eq!(newest_kit_tag(&io).unwrap(), None);
}

#[test]
fn a_kit_and_apples_files_are_placed_and_reported() {
    let Some((assets, source, package)) = apple_package(false) else {
        eprintln!("skipped: no bzip2 program");
        return;
    };
    let dir = temp("placed");
    let out = dir.join("kit");
    let io = server("1.2.3", &kit_tar(), None).with(source.url, &package);
    let outcome =
        run_with_apple(&io, &Opts { out: out.clone(), release: Some("1.2.3".to_string()) }, &assets, &source).unwrap();
    let Outcome::Placed(files) = outcome else { panic!("the kit was not placed") };
    // The kit's own files first, then Apple's four, each with its path, digest and size.
    let members = kit_members();
    let paths: Vec<&str> = files.iter().map(|f| f.path.as_str()).collect();
    assert_eq!(&paths[..members.len()], members.iter().map(|m| m.path).collect::<Vec<_>>().as_slice());
    for asset in &assets {
        let path = format!("{}/{}", crate::SAPD_ASSETS_DIR, asset.name);
        let file = files.iter().find(|f| f.path == path).unwrap_or_else(|| panic!("{path} was not placed"));
        let on_disk = out.join(&path);
        let (bytes, sha256) = oneios_common::sha256_file(&on_disk).unwrap();
        assert_eq!((bytes, sha256.as_str()), (asset.size, asset.sha256));
        assert_eq!(file.line(), format!("@@KIT file: {path} {} {}", asset.sha256, asset.size));
    }
    assert_eq!(files.len(), members.len() + assets.len());
    // Nothing outside DIR, and no temporary file inside it.
    assert_eq!(std::fs::read_dir(&dir).unwrap().count(), 1, "something was written outside DIR");
    let leftovers: Vec<String> = walk(&out)
        .into_iter()
        .filter(|p| p.file_name().and_then(|n| n.to_str()).is_some_and(|n| n.starts_with('.')))
        .map(|p| p.display().to_string())
        .collect();
    assert!(leftovers.is_empty(), "temporary files left behind: {leftovers:?}");
    std::fs::remove_dir_all(dir).unwrap();
}

#[test]
fn a_tampered_apple_file_is_refused_and_nothing_of_apples_is_left_outside_the_cache() {
    let Some((assets, source, package)) = apple_package(true) else {
        eprintln!("skipped: no bzip2 program");
        return;
    };
    let dir = temp("tampered-apple");
    let out = dir.join("kit");
    let io = server("1.2.3", &kit_tar(), None).with(source.url, &package);
    let error = run_with_apple(&io, &Opts { out: out.clone(), release: Some("1.2.3".to_string()) }, &assets, &source)
        .unwrap_err();
    let error = format!("{error:#}");
    assert!(error.contains("integrity verification"), "{error}");
    assert!(!out.exists(), "a refused kit leaves no directory behind");
    assert_eq!(std::fs::read_dir(&dir).unwrap().count(), 0, "something was written outside DIR");
    std::fs::remove_dir_all(dir).unwrap();
}

#[test]
fn the_pins_refuse_a_wrong_size_and_a_wrong_digest() {
    let asset = &ASSETS[0];
    check_asset(asset, asset.size, asset.sha256).unwrap();
    let error = check_asset(asset, asset.size + 1, asset.sha256).unwrap_err().to_string();
    assert!(error.contains("bytes"), "{error}");
    let error = check_asset(asset, asset.size, &"0".repeat(64)).unwrap_err().to_string();
    assert!(error.contains("integrity verification"), "{error}");
}

// ------------------------------------------------------------------------------------------ the readers

fn walk(dir: &Path) -> Vec<PathBuf> {
    let mut out = Vec::new();
    let Ok(entries) = std::fs::read_dir(dir) else { return out };
    for entry in entries.flatten() {
        let path = entry.path();
        if path.is_dir() {
            out.extend(walk(&path));
        } else {
            out.push(path);
        }
    }
    out
}

#[test]
fn the_xar_table_of_contents_is_read() {
    let xml = br#"<?xml version="1.0" encoding="UTF-8"?>
<xar><toc>
  <file id="1"><name>Distribution</name><type>directory</type>
    <file id="2"><name>Payload</name><type>file</type>
      <data><offset>4175029</offset><length>890552021</length><size>1</size></data>
    </file>
  </file>
  <file id="3"><name>empty &amp; closed</name><type>file</type></file>
</toc></xar>"#;
    let files = parse_xar_toc(xml).unwrap();
    let payload = files.iter().find(|f| f.name == "Payload").expect("Payload in the table of contents");
    assert_eq!(*payload, XarFile { name: "Payload".to_string(), offset: 4175029, length: 890552021 });
    // A directory keeps its name and has no data; a closed entry is one too.
    assert!(files.iter().any(|f| f.name == "Distribution" && f.length == 0), "{files:?}");
    assert!(files.iter().any(|f| f.name == "empty & closed"), "{files:?}");
}

#[test]
fn a_zlib_stream_of_stored_blocks_is_inflated() {
    let plain = b"the quick brown fox jumps over the lazy dog".repeat(2000);
    let stream = zlib_stored(&plain);
    assert_eq!(inflate_zlib(&stream, 1 << 20).unwrap(), plain);
    // A broken stream is refused, not read to its end.
    let mut broken = stream.clone();
    let last = broken.len() - 1;
    broken[last] ^= 0xff;
    assert!(inflate_zlib(&broken, 1 << 20).is_err());
    assert!(inflate_zlib(b"not zlib", 1 << 20).is_err());
}

#[test]
fn a_huffman_deflate_stream_is_inflated() {
    let plain: Vec<u8> = (0..200_000u32).map(|i| (i % 251) as u8).collect();
    let Some(deflate) = gzip_deflate(&plain) else {
        eprintln!("skipped: no gzip program");
        return;
    };
    assert_eq!(inflate_raw(&deflate, 1 << 20).unwrap(), plain);
    assert!(inflate_raw(&deflate[..deflate.len() / 2], 1 << 20).is_err(), "a truncated stream is refused");
}

#[test]
fn the_bzip2_decoder_reads_what_the_program_writes() {
    let plain: Vec<u8> = (0..400_000u32).map(|i| ((i / 7) % 253) as u8).collect();
    let Some(body) = bzip2_body(&plain) else {
        eprintln!("skipped: no bzip2 program");
        return;
    };
    // The kit's reader is given the stream without its four header bytes and prepends `BZh9`, as it does for
    // Apple's payload, whose stream starts mid-entry.
    let mut stream = b"BZh9".to_vec();
    stream.extend_from_slice(&body);
    let mut decoder = BzDecoder::new(io::Cursor::new(stream.clone())).unwrap();
    let mut out = Vec::new();
    decoder.read_to_end(&mut out).unwrap();
    assert_eq!(out, plain);
    // A stream that breaks off is refused by its block CRC or by its end.
    let mut broken = stream.clone();
    broken.truncate(stream.len() - 40);
    let mut decoder = BzDecoder::new(io::Cursor::new(broken)).unwrap();
    let mut out = Vec::new();
    assert!(decoder.read_to_end(&mut out).is_err());
}

#[test]
fn the_bzip2_decoder_reads_long_runs_and_small_blocks() {
    // The payload's stream starts with a long run of one byte (what is skipped before the cpio archive).
    let mut plain = vec![0u8; 0x3A4];
    plain.extend_from_slice(&cpio(&[("./a", &[7u8; 3000]), ("./b", &[9u8; 1200])]));
    let Some(body) = bzip2_body(&plain) else {
        eprintln!("skipped: no bzip2 program");
        return;
    };
    let mut stream = b"BZh9".to_vec();
    stream.extend_from_slice(&body);
    let mut decoder = BzDecoder::new(io::Cursor::new(stream)).unwrap();
    let mut out = Vec::new();
    decoder.read_to_end(&mut out).unwrap();
    assert_eq!(out, plain);
}

#[test]
fn the_cpio_reader_walks_the_entries_and_the_trailer() {
    let archive = cpio(&[("a", b"hello"), ("b", b"world!")]);
    let mut reader = CpioReader::new(&archive[..]);
    let (name, size) = reader.next().unwrap().unwrap();
    assert_eq!((name.as_str(), size), ("a", 5));
    let mut body = Vec::new();
    let mut buf = [0u8; 4];
    loop {
        let got = reader.read_body(&mut buf).unwrap();
        if got == 0 {
            break;
        }
        body.extend_from_slice(&buf[..got]);
    }
    assert_eq!(body, b"hello");
    let (name, _) = reader.next().unwrap().unwrap();
    assert_eq!(name, "b");
    reader.skip_body().unwrap();
    assert!(reader.next().unwrap().is_none());
    assert!(CpioReader::new(&[0u8; 64][..]).next().is_err());
}

#[test]
fn the_zstd_program_reads_a_kit_archive_when_it_is_there() {
    let dir = temp("zstd");
    let plain = dir.join("kit.tar");
    std::fs::write(&plain, kit_tar()).unwrap();
    let packed = dir.join("kit.tar.zst");
    let status = std::process::Command::new("zstd").args(["-q", "-19", "-f", "-o"]).arg(&packed).arg(&plain).status();
    match status {
        Ok(status) if status.success() => {
            let mut reader = zstd_program(&packed).unwrap();
            let mut tar = Vec::new();
            reader.read_to_end(&mut tar).unwrap();
            assert_eq!(tar, kit_tar());
            let placed = unpack_kit(&tar[..], &dir.join("unpacked")).unwrap();
            assert_eq!(placed.len(), kit_members().len());
        }
        _ => eprintln!("skipped: no zstd program"),
    }
    std::fs::remove_dir_all(dir).unwrap();
}

#[test]
fn the_tar_reader_reads_a_long_name_and_base_256_sizes() {
    // A ustar name split into prefix and name, and a size in the base-256 form.
    let dir = temp("tar-shapes");
    let mut archive = Vec::new();
    let mut header = [0u8; 512];
    header[..6].copy_from_slice(b"oneios");
    header[345..348].copy_from_slice(b"lib");
    header[100..108].copy_from_slice(b"0000755\0");
    header[124] = 0x80;
    header[135] = 3; // three bytes, base 256
    header[156] = b'0';
    header[257..262].copy_from_slice(b"ustar");
    archive.extend_from_slice(&header);
    archive.extend_from_slice(b"abc");
    archive.extend(std::iter::repeat_n(0u8, 512 - 3));
    archive.extend(std::iter::repeat_n(0u8, 1024));
    let error = unpack_kit(&archive[..], &dir).unwrap_err().to_string();
    // The name is refused as not the kit's, which proves it was read whole (prefix and name).
    assert!(error.contains("lib/oneios"), "{error}");
    std::fs::remove_dir_all(dir).unwrap();
}
