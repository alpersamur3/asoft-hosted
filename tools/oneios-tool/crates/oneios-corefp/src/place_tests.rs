//! The unit tests of `image corefp-place` (place.rs): a synthetic ARM64 shared object, a synthetic
//! staged image set, and the exact lines the app's root script reads. No Apple file, no phone.

use super::*;

const EM_AARCH64: u16 = 183;
const ET_DYN: u16 = 3;
const PT_LOAD: u32 = 1;
const PT_DYNAMIC: u32 = 2;
const DT_NEEDED: u64 = 1;
const DT_STRTAB: u64 = 5;
const DT_SYMTAB: u64 = 6;
const DT_STRSZ: u64 = 10;
const DT_SONAME: u64 = 14;
const DT_NULL: u64 = 0;

/// The program header of an ELF written by [`shared_object`].
fn ph(bytes: &mut Vec<u8>, at: usize, ptype: u32, offset: u64, vaddr: u64, filesz: u64, memsz: u64) {
    bytes[at..at + 4].copy_from_slice(&ptype.to_le_bytes());
    bytes[at + 8..at + 16].copy_from_slice(&offset.to_le_bytes());
    bytes[at + 16..at + 24].copy_from_slice(&vaddr.to_le_bytes());
    bytes[at + 32..at + 40].copy_from_slice(&filesz.to_le_bytes());
    bytes[at + 40..at + 48].copy_from_slice(&memsz.to_le_bytes());
}

fn dyn_ent(bytes: &mut Vec<u8>, at: usize, tag: u64, value: u64) {
    bytes[at..at + 8].copy_from_slice(&tag.to_le_bytes());
    bytes[at + 8..at + 16].copy_from_slice(&value.to_le_bytes());
}

/// A minimal aarch64 `ET_DYN` object that `elf::read` accepts: one LOAD segment holding a
/// symbol table (the null symbol only, so no imports), a `.dynamic` array with a SONAME and one
/// NEEDED, and the string table after the symbol table (`elf::read` ends the symbols at DT_STRTAB).
fn shared_object(soname: &str, needed: &str) -> Vec<u8> {
    let mut strs = vec![0u8];
    let soname_at = strs.len() as u64;
    strs.extend_from_slice(soname.as_bytes());
    strs.push(0);
    let needed_at = strs.len() as u64;
    strs.extend_from_slice(needed.as_bytes());
    strs.push(0);
    let strsz = strs.len() as u64;

    // The layout: 64-byte ELF header; two 56-byte program headers; then the symbol table (one null
    // symbol), the string table and the dynamic array, all at file offsets equal to their virtual
    // addresses (one LOAD at 0).
    let phoff = 64usize;
    let phnum = 2usize;
    let symtab = phoff + phnum * 56;
    let strtab = symtab + 24;
    let dynamic = (strtab + strs.len() + 7) & !7;
    let facts = [
        (DT_SONAME, soname_at),
        (DT_NEEDED, needed_at),
        (DT_SYMTAB, symtab as u64),
        (DT_STRTAB, strtab as u64),
        (DT_STRSZ, strsz),
        (DT_NULL, 0),
    ];
    let dyn_bytes = facts.len() * 16;
    let end = dynamic + dyn_bytes;
    let mut b = vec![0u8; end];

    // e_ident, e_type, e_machine, e_version, e_phoff, e_phentsize, e_phnum
    b[..4].copy_from_slice(b"\x7fELF");
    b[4] = 2; // ELFCLASS64
    b[5] = 1; // ELFDATA2LSB
    b[6] = 1; // EV_CURRENT
    b[16..18].copy_from_slice(&ET_DYN.to_le_bytes());
    b[18..20].copy_from_slice(&EM_AARCH64.to_le_bytes());
    b[20..24].copy_from_slice(&1u32.to_le_bytes());
    b[32..40].copy_from_slice(&(phoff as u64).to_le_bytes());
    b[54..56].copy_from_slice(&56u16.to_le_bytes());
    b[56..58].copy_from_slice(&(phnum as u16).to_le_bytes());
    // PT_LOAD covers the whole file; PT_DYNAMIC points at the dynamic array.
    ph(&mut b, phoff, PT_LOAD, 0, 0, end as u64, end as u64);
    ph(&mut b, phoff + 56, PT_DYNAMIC, dynamic as u64, dynamic as u64, dyn_bytes as u64, dyn_bytes as u64);

    b[strtab..strtab + strs.len()].copy_from_slice(&strs);
    for (i, (tag, val)) in facts.iter().enumerate() {
        dyn_ent(&mut b, dynamic + i * 16, *tag, *val);
    }
    b
}

fn tmp(name: &str) -> PathBuf {
    let d = std::env::temp_dir().join(format!("corefp-place-{name}-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&d);
    std::fs::create_dir_all(&d).unwrap();
    d
}

/// A one-entry stored zip (an APK stand-in): `name` with `data`, nothing else. CRC-32 is not
/// checked by the reader (no compression here), so a zero stands in for it.
fn write_zip(path: &std::path::Path, name: &str, data: &[u8]) {
    use std::io::Write;
    let mut file = std::fs::File::create(path).unwrap();
    let crc = 0u32;
    let stored = data.to_vec();
    let n = name.as_bytes();
    // Local file header (30 bytes): version(2) flags(2) method(2) time(2) date(2) crc(4) sizes(8) names(4).
    file.write_all(&0x04034b50u32.to_le_bytes()).unwrap();
    file.write_all(&20u16.to_le_bytes()).unwrap(); // version
    file.write_all(&0u16.to_le_bytes()).unwrap(); // flags
    file.write_all(&0u16.to_le_bytes()).unwrap(); // stored
    file.write_all(&0u16.to_le_bytes()).unwrap(); // time
    file.write_all(&0u16.to_le_bytes()).unwrap(); // date
    file.write_all(&crc.to_le_bytes()).unwrap();
    file.write_all(&(stored.len() as u32).to_le_bytes()).unwrap();
    file.write_all(&(stored.len() as u32).to_le_bytes()).unwrap();
    file.write_all(&(n.len() as u16).to_le_bytes()).unwrap();
    file.write_all(&0u16.to_le_bytes()).unwrap(); // extra
    file.write_all(n).unwrap();
    file.write_all(&stored).unwrap();
    let cd_at = 30 + n.len() + stored.len();
    // Central directory (46 bytes): version made(2) needed(2) flags(2) method(2) time(2) date(2) crc(4)
    // sizes(8) names(4) extra(2) comment(2) disk(2) internal(2) external(4) offset(4).
    file.write_all(&0x02014b50u32.to_le_bytes()).unwrap();
    file.write_all(&20u16.to_le_bytes()).unwrap(); // version made by
    file.write_all(&20u16.to_le_bytes()).unwrap(); // version needed
    for field in [0u16; 4] {
        file.write_all(&field.to_le_bytes()).unwrap(); // flags, method, time, date
    }
    file.write_all(&crc.to_le_bytes()).unwrap();
    file.write_all(&(stored.len() as u32).to_le_bytes()).unwrap();
    file.write_all(&(stored.len() as u32).to_le_bytes()).unwrap();
    file.write_all(&(n.len() as u16).to_le_bytes()).unwrap();
    for field in [0u16; 4] {
        file.write_all(&field.to_le_bytes()).unwrap(); // extra, comment, disk, internal
    }
    file.write_all(&0u32.to_le_bytes()).unwrap(); // external attributes
    file.write_all(&0u32.to_le_bytes()).unwrap(); // local header offset
    file.write_all(n).unwrap();
    let cd_len = 46 + name.len();
    file.write_all(&0x06054b50u32.to_le_bytes()).unwrap(); // end of central directory
    file.write_all(&[0u8; 4]).unwrap();
    file.write_all(&1u16.to_le_bytes()).unwrap();
    file.write_all(&1u16.to_le_bytes()).unwrap();
    file.write_all(&(cd_len as u32).to_le_bytes()).unwrap();
    file.write_all(&(cd_at as u32).to_le_bytes()).unwrap();
    file.write_all(&0u16.to_le_bytes()).unwrap();
}

/// A staged set: STAGE/image with a manifest that names kernel.kc and owner-trust.json.
fn staged_set(root: &std::path::Path) -> PathBuf {
    let image = root.join("image");
    std::fs::create_dir_all(image.join("overlay/userland")).unwrap();
    let kc = b"a kernel collection";
    std::fs::write(image.join("kernel.kc"), kc).unwrap();
    let trust = "{\n  \"cdhashes\": [],\n  \"files\": [],\n  \"schema\": 1\n}\n";
    std::fs::write(image.join("overlay/userland/owner-trust.json"), trust).unwrap();
    let manifest = format!(
        "{{\"name\": \"{SET_NAME}\", \"format\": 1, \"version\": \"27.0.1\", \"build\": \"24A446\", \"device\": \"iPhone18,2\", \"files\": [{{\"path\": \"kernel.kc\", \"size\": {}, \"sha256\": \"{}\"}}, {{\"path\": \"overlay/userland/owner-trust.json\", \"size\": {}, \"sha256\": \"{}\", \"role\": \"overlay\"}}]}}\n",
        kc.len(),
        sha256_hex(kc),
        trust.len(),
        sha256_hex(trust.as_bytes())
    );
    std::fs::write(image.join("manifest.json"), manifest).unwrap();
    image
}

/// An extracted set (a `--libs` DIR): lib/arm64-v8a with `files` and the record.
fn extracted(root: &std::path::Path, files: &[(&str, &[u8])]) -> PathBuf {
    let libs = root.join("libs");
    std::fs::create_dir_all(libs.join("lib/arm64-v8a")).unwrap();
    for (name, data) in files {
        std::fs::write(libs.join("lib/arm64-v8a").join(name), data).unwrap();
    }
    std::fs::write(libs.join("corefp.json"), "{\"package\": \"com.apple.android.music\"}\n").unwrap();
    libs
}

fn args(o: &Opts) -> Vec<String> {
    let mut a = vec!["--stage".to_string(), o.stage.to_string_lossy().into_owned()];
    a.extend(["--out".to_string(), o.out.to_string_lossy().into_owned()]);
    if let Some(libs) = &o.libs {
        a.extend(["--libs".to_string(), libs.to_string_lossy().into_owned()]);
    }
    for apk in &o.apks {
        a.extend(["--apk".to_string(), apk.to_string_lossy().into_owned()]);
    }
    a
}

#[test]
fn it_places_the_kit_and_the_manifest_of_a_staged_set() {
    let root = tmp("place");
    let image = staged_set(&root);
    let so = shared_object("libCoreFP.so", "libc.so");
    let libs = extracted(&root, &[("libCoreFP.so", &so), ("libCoreLSKD.so", &so)]);
    let out = root.join("out");
    std::fs::create_dir(&out).unwrap();
    let o = Opts { stage: root.clone(), out: out.clone(), apks: Vec::new(), libs: Some(libs) };
    assert_eq!(main(&args(&o)), 0, "the command ends with status 0");

    // The files, under the overlay the runtime reads, and the note.
    for name in ["libCoreFP.so", "libCoreLSKD.so"] {
        assert!(out.join(format!("overlay/userland/corefp/lib/arm64-v8a/{name}")).is_file(), "{name}");
    }
    assert!(out.join("overlay/userland/corefp/corefp.json").is_file());
    assert!(out.join("overlay/userland/corefp/STAGED.txt").is_file());

    // The manifest: the set's own two entries kept, the new ones added, sorted by path.
    let manifest = oneios_common::json::load(out.join("manifest.json")).unwrap();
    let paths: Vec<String> = manifest
        .get("files")
        .unwrap()
        .as_list()
        .unwrap()
        .iter()
        .map(|f| f.get("path").unwrap().as_str().unwrap().to_string())
        .collect();
    assert_eq!(
        paths,
        [
            "kernel.kc",
            "overlay/userland/corefp/STAGED.txt",
            "overlay/userland/corefp/corefp.json",
            "overlay/userland/corefp/lib/arm64-v8a/libCoreFP.so",
            "overlay/userland/corefp/lib/arm64-v8a/libCoreLSKD.so",
            "overlay/userland/owner-trust.json",
        ]
    );
    assert_eq!(manifest.get("build").and_then(|b| b.as_str()), Some("24A446"), "the other keys kept");
    let entry = manifest
        .get("files")
        .unwrap()
        .as_list()
        .unwrap()
        .iter()
        .find(|f| f.get("path").and_then(|p| p.as_str()) == Some("overlay/userland/corefp/corefp.json"))
        .unwrap();
    assert_eq!(entry.get("role").and_then(|r| r.as_str()), Some("overlay"));
    assert_eq!(
        entry.get("sha256").and_then(|s| s.as_str()),
        Some(sha256_hex(b"{\"package\": \"com.apple.android.music\"}\n").as_str()),
        "the record's own SHA-256"
    );
    // The image's own manifest.json on the stage is untouched: the output is a patch, not an edit.
    assert_eq!(
        std::fs::read_to_string(image.join("manifest.json")).unwrap().contains("corefp"),
        false,
        "the staged manifest is only read"
    );
    let _ = std::fs::remove_dir_all(&root);
}

#[test]
fn the_last_line_is_the_apps_wording() {
    let root = tmp("wording");
    let _ = staged_set(&root);
    let so = shared_object("libCoreFP.so", "libc.so");
    let libs = extracted(&root, &[("libCoreFP.so", &so)]);
    let out = root.join("out");
    std::fs::create_dir(&out).unwrap();
    let o = Opts { stage: root.clone(), out: out.clone(), apks: Vec::new(), libs: Some(libs) };
    let text = run(&o).unwrap();
    let words: Vec<&str> = text.strip_prefix("@@COREFP placed: ").unwrap().split_whitespace().collect();
    assert_eq!(words.len(), 7, "{text}");
    assert_eq!((words[0], words[1], words[2], words[5]), ("3", "files;", "manifest.json", "CoreFP"), "{text}");
    assert!(words[4].ends_with(';'), "{} of {text}", words[4]);
    assert!(words[3].trim_end_matches(';').len() == 64);
    for w in [words[3], words[6]] {
        assert!(w.len() == 64 && w.bytes().all(|b| b.is_ascii_hexdigit()), "{w} of {text}");
    }
    assert!(words[4].trim_end_matches(';').bytes().all(|b| b.is_ascii_digit()), "{} of {text}", words[4]);
    let _ = std::fs::remove_dir_all(&root);
}

// These synthetic APK fixtures share the process-scoped scratch directory.
static APK_FIXTURE_LOCK: std::sync::Mutex<()> = std::sync::Mutex::new(());

#[test]
fn an_apk_with_no_library_is_none_but_a_corrupt_apk_is_an_error() {
    let _fixture = APK_FIXTURE_LOCK.lock().unwrap_or_else(std::sync::PoisonError::into_inner);
    // The distinction the app needs: a readable package that is not the one -> `none` (0); a package that
    // cannot be read (a corrupt zip) -> `error` (1), so the user is told to retry, not "no library here".
    let root = tmp("apk-kinds");
    let _ = staged_set(&root);
    let out = root.join("out");
    std::fs::create_dir(&out).unwrap();
    // (a) a readable APK with no lib/ member: none.
    let plain = root.join("plain.apk");
    write_zip(&plain, "assets/note.txt", b"not the libs");
    let o = Opts { stage: root.clone(), out: out.clone(), apks: vec![plain], libs: None };
    assert_eq!(main(&args(&o)), 0, "a readable APK without the library is `none`, status 0");
    assert!(std::fs::read_dir(&out).unwrap().next().is_none(), "a `none` writes nothing");
    // (b) a corrupt file (not a zip): error, status 1.
    let broken = root.join("broken.apk");
    std::fs::write(&broken, b"this is not a zip at all").unwrap();
    let o = Opts { stage: root.clone(), out: out.clone(), apks: vec![broken], libs: None };
    assert_eq!(main(&args(&o)), 1, "a corrupt APK is an `error`, status 1");
    assert!(std::fs::read_dir(&out).unwrap().next().is_none(), "a broken import writes nothing");
    // (c) a good APK whose extraction fails on a write: a broken import too (a `--libs`-less run with an
    //     APK it can open but whose member is cut: the reader reports a read error).
    let _ = std::fs::remove_dir_all(&root);
}

#[test]
fn the_scratch_set_is_removed_after_a_successful_apk_import() {
    let _fixture = APK_FIXTURE_LOCK.lock().unwrap_or_else(std::sync::PoisonError::into_inner);
    // A successful --apk import must not leave the extracted Apple library set in /tmp: only the DIR output.
    let root = tmp("scratch");
    let _ = staged_set(&root);
    let out = root.join("out");
    std::fs::create_dir(&out).unwrap();
    let so = shared_object("libCoreFP.so", "libc.so");
    let apk = root.join("music.apk");
    write_zip(&apk, "lib/arm64-v8a/libCoreFP.so", &so);
    let scratch = std::env::temp_dir().join(format!("oneios-corefp-place-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&scratch);
    let o = Opts { stage: root.clone(), out: out.clone(), apks: vec![apk], libs: None };
    assert_eq!(main(&args(&o)), 0, "the run places the kit");
    assert!(out.join("overlay/userland/corefp/lib/arm64-v8a/libCoreFP.so").is_file());
    assert!(!scratch.exists(), "the scratch set is removed after the run: {}", scratch.display());
    let _ = std::fs::remove_dir_all(&root);
}

#[test]
fn a_libs_dir_without_the_core_is_refused() {
    let root = tmp("none");
    let _ = staged_set(&root);
    let libs = extracted(&root, &[("libCoreLSKD.so", &shared_object("libCoreLSKD.so", "libc.so"))]);
    let out = root.join("out");
    std::fs::create_dir(&out).unwrap();
    let o = Opts { stage: root.clone(), out: out.clone(), apks: Vec::new(), libs: Some(libs) };
    assert_eq!(main(&args(&o)), 1, "a --libs DIR without libCoreFP.so is refused");
    assert!(std::fs::read_dir(&out).unwrap().next().is_none(), "nothing written on a refusal");
    let _ = std::fs::remove_dir_all(&root);
}

#[test]
fn an_output_folder_that_is_not_empty_is_refused() {
    let root = tmp("notempty");
    let _ = staged_set(&root);
    let so = shared_object("libCoreFP.so", "libc.so");
    let libs = extracted(&root, &[("libCoreFP.so", &so)]);
    let out = root.join("out");
    std::fs::create_dir(&out).unwrap();
    std::fs::write(out.join("leftover"), b"x").unwrap();
    let o = Opts { stage: root.clone(), out: out.clone(), apks: Vec::new(), libs: Some(libs) };
    assert_eq!(main(&args(&o)), 1);
    let _ = std::fs::remove_dir_all(&root);
}

#[test]
fn a_set_that_is_not_oneios_is_refused() {
    let root = tmp("set");
    let image = staged_set(&root);
    std::fs::write(image.join("manifest.json"), "{\"name\": \"another\"}\n").unwrap();
    let so = shared_object("libCoreFP.so", "libc.so");
    let libs = extracted(&root, &[("libCoreFP.so", &so)]);
    let out = root.join("out");
    std::fs::create_dir(&out).unwrap();
    let o = Opts { stage: root.clone(), out, apks: Vec::new(), libs: Some(libs) };
    assert_eq!(main(&args(&o)), 1);
    let _ = std::fs::remove_dir_all(&root);
}

#[test]
fn the_kit_keeps_a_file_already_in_the_manifest() {
    // A second run over a set that already lists a corefp file: the entry is replaced with the new hash,
    // not duplicated (the app may place the same kit again after a re-download).
    let root = tmp("replace");
    let image = staged_set(&root);
    let old = "{\"name\": \"oneios-image\", \"format\": 1, \"version\": \"27.0.1\", \"build\": \"24A446\", \"device\": \"iPhone18,2\", \"files\": [{\"path\": \"overlay/userland/corefp/corefp.json\", \"size\": 1, \"sha256\": \"";
    let text = format!("{old}{}\", \"role\": \"overlay\"}}]}}\n", "0".repeat(64));
    std::fs::write(image.join("manifest.json"), text).unwrap();
    let so = shared_object("libCoreFP.so", "libc.so");
    let libs = extracted(&root, &[("libCoreFP.so", &so)]);
    let out = root.join("out");
    std::fs::create_dir(&out).unwrap();
    let o = Opts { stage: root.clone(), out: out.clone(), apks: Vec::new(), libs: Some(libs) };
    assert_eq!(main(&args(&o)), 0);
    let manifest = oneios_common::json::load(out.join("manifest.json")).unwrap();
    let n = manifest
        .get("files")
        .unwrap()
        .as_list()
        .unwrap()
        .iter()
        .filter(|f| f.get("path").and_then(|p| p.as_str()) == Some("overlay/userland/corefp/corefp.json"))
        .count();
    assert_eq!(n, 1, "one entry, not two");
    let _ = std::fs::remove_dir_all(&root);
}
