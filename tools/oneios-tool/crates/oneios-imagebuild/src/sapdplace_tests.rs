use super::*;
use oneios_common::json::{self, Value};
use oneios_testkit::fixture::signed_macho;
use std::path::PathBuf;

const MH_DYLIB: u32 = 6;
const MH_EXECUTE: u32 = 2;
const TRUST: &str = "overlay/userland/owner-trust.json";

fn tmp(name: &str) -> PathBuf {
    let d = std::env::temp_dir().join(format!("sapdplace-{name}-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&d);
    std::fs::create_dir_all(&d).unwrap();
    d
}

fn file(name: &str, mode: u32, data: &[u8]) -> addon::AddonFile {
    (name.to_string(), mode, data.to_vec())
}

/// A staged image set of `device build`: manifest.json and the owner-trust.json it lists.
fn set(root: &Path, device: &str, build: &str, known: &[String]) -> PathBuf {
    let s = root.join("image");
    std::fs::create_dir_all(s.join("overlay/userland")).unwrap();
    let list = known.iter().map(|h| format!("\"{h}\"")).collect::<Vec<_>>().join(", ");
    let trust = format!("{{\n  \"cdhashes\": [\n    {list}\n  ],\n  \"files\": [],\n  \"schema\": 1\n}}\n");
    std::fs::write(s.join(TRUST), &trust).unwrap();
    let manifest = format!(
        "{{\"format\": 1, \"build\": \"{build}\", \"device\": \"{device}\", \"files\": [{{\"path\": \"kernel.kc\", \"size\": 1, \"sha256\": \"{}\"}}, {{\"path\": \"{TRUST}\", \"size\": {}, \"sha256\": \"{}\", \"role\": \"overlay\"}}]}}\n",
        "0".repeat(64),
        trust.len(),
        oneios_common::sha256_hex(trust.as_bytes())
    );
    std::fs::write(s.join(addonmerge::MANIFEST), manifest).unwrap();
    s
}

/// An `out/sapd`-shaped kit: the daemon, the four Apple asset files, the six dylibs and the signed arm64e manager.
/// The CDHashes of the kit's Mach-Os, sorted.
fn kit(root: &Path, with_oslog: bool) -> (PathBuf, Vec<String>) {
    let k = root.join("kit");
    let assets = k.join(oneios_sapd::SAPD_ASSETS_DIR);
    std::fs::create_dir_all(&assets).unwrap();
    std::fs::create_dir_all(k.join("lib")).unwrap();
    let mut hashes = Vec::new();
    let (daemon, hash) = signed_macho("org.oneios.sapd", MH_EXECUTE, true, b"sapd-ios");
    std::fs::write(k.join(oneios_sapd::SAPD_DAEMON), daemon).unwrap();
    hashes.push(hash);
    for name in oneios_sapd::ASSET_NAMES {
        std::fs::write(assets.join(name), format!("the {name} asset cache").as_bytes()).unwrap();
    }
    for rel in [
        oneios_sapd::MESCAL_DYLIB,
        oneios_sapd::STORE_DYLIB,
        oneios_sapd::FAIRPLAY_DYLIB,
        oneios_sapd::APPLEID_DYLIB,
        oneios_sapd::ACTIVATION_DYLIB,
        oneios_sapd::LOCATION_DYLIB,
    ] {
        let (data, hash) = signed_macho(rel, MH_DYLIB, true, rel.as_bytes());
        std::fs::write(k.join(rel), data).unwrap();
        hashes.push(hash);
    }
    let (manager, hash) = signed_macho("org.oneios.oneios-init", MH_EXECUTE, true, b"oneios-init");
    std::fs::write(k.join(SERVICE_MANAGER), manager).unwrap();
    hashes.push(hash);
    if with_oslog {
        let (oslog, hash) = signed_macho("org.oneios.oneios-oslog", MH_EXECUTE, true, b"oneios-oslog");
        std::fs::write(k.join(SERVICE_OSLOG), oslog).unwrap();
        hashes.push(hash);
    }
    hashes.sort();
    (k, hashes)
}

fn names_of(blob: &[u8]) -> Vec<String> {
    addon::read(blob).unwrap().into_iter().map(|f| f.0).collect()
}

fn listed(path: &Path) -> Vec<String> {
    json::load(path)
        .unwrap()
        .get("cdhashes")
        .unwrap()
        .as_list()
        .unwrap()
        .iter()
        .map(|v| v.as_str().unwrap().to_string())
        .collect()
}

fn out_files(out: &Path) -> Vec<String> {
    let mut names: Vec<String> =
        std::fs::read_dir(out).unwrap().map(|e| e.unwrap().file_name().to_string_lossy().into_owned()).collect();
    names.sort();
    names
}

/// Every file under `dir`, with its bytes: what a command must leave as it was.
fn snapshot(dir: &Path) -> Vec<(String, Vec<u8>)> {
    fn walk(dir: &Path, base: &Path, out: &mut Vec<(String, Vec<u8>)>) {
        let mut entries: Vec<_> = std::fs::read_dir(dir).unwrap().map(|e| e.unwrap().path()).collect();
        entries.sort();
        for path in entries {
            if path.is_dir() {
                walk(&path, base, out);
            } else {
                out.push((
                    path.strip_prefix(base).unwrap().to_string_lossy().into_owned(),
                    std::fs::read(&path).unwrap(),
                ));
            }
        }
    }
    let mut out = Vec::new();
    walk(dir, dir, &mut out);
    out
}

fn run(stage: &Path, out: &Path, kit: &Path) -> i32 {
    let args: Vec<String> =
        ["--stage", stage.to_str().unwrap(), "--out", out.to_str().unwrap(), "--kit", kit.to_str().unwrap()]
            .iter()
            .map(|s| s.to_string())
            .collect();
    place_cmd(&args)
}

/// The paths SAPD's own files own in an add-on: a file a base add-on carries under one of them is replaced by the
/// kit's file of that path (oneios_sapd's `is_sapd_entry`, the manager, the os_log streamer, the store library).
fn sapd_owned(name: &str) -> bool {
    matches!(
        name,
        "oneios/services.d/sapd.conf"
            | "oneios/enabled/sapd"
            | "oneios/services.d/oslog.conf"
            | "oneios/enabled/oslog"
            | addon::SERVICE_MANAGER
            | addon::SERVICE_OSLOG
            | STORE_ADDON_PATH
            | oneios_sapd::MESCAL_ADDON_PATH
            | oneios_sapd::FAIRPLAY_ADDON_PATH
            | oneios_sapd::APPLEID_ADDON_PATH
            | oneios_sapd::ACTIVATION_ADDON_PATH
            | oneios_sapd::LOCATION_ADDON_PATH
    ) || name.starts_with("oneios/sapd/")
}

/// A staged runtime's boot add-on, the way a release carries it: the Metal plug-in with its `oneios-target` (naming
/// `target`), the capture plug-in, an unrelated OneiOS service, the runtime's own manager and its own store library.
/// Written as `runtime/kernel/<build>/gpuaddon` (or `runtime/kernel/gpuaddon` when `build` is None) beside its
/// `.cdhashes` list; the members are returned.
fn runtime_addon(root: &Path, build: Option<&str>, target: &str) -> Vec<addon::AddonFile> {
    let (metal, _) = signed_macho("NativeAdrenoMetal", MH_DYLIB, true, format!("metal for {target}").as_bytes());
    let (capture, _) = signed_macho("H9ISP", MH_DYLIB, true, b"the runtime's capture plug-in");
    let (manager, _) = signed_macho("org.oneios.runtime.oneios-init", MH_EXECUTE, true, b"the runtime's manager");
    let (store, _) = signed_macho("libhakios-store", MH_DYLIB, true, b"the runtime's store library");
    let files = vec![
        file("addons/NativeAdrenoMetal.bundle/NativeAdrenoMetal", 0o755, &metal),
        file("addons/NativeAdrenoMetal.bundle/oneios-target", 0o644, format!("{target}\n").as_bytes()),
        file("camera/MediaCapture/H9ISP.mediacapture", 0o644, &capture),
        file("oneios/services.d/other.conf", 0o644, b"arg=/private/var/oneios/bin/other\n"),
        file(addon::SERVICE_MANAGER, 0o755, &manager),
        file(STORE_ADDON_PATH, 0o755, &store),
    ];
    let dir = match build {
        Some(build) => root.join("runtime/kernel").join(build),
        None => root.join("runtime/kernel"),
    };
    std::fs::create_dir_all(&dir).unwrap();
    std::fs::write(dir.join("gpuaddon"), addon::pack(&files).unwrap()).unwrap();
    std::fs::write(dir.join("gpuaddon.cdhashes"), addon::cdhashes(&files)).unwrap();
    files
}

/// A whole kit: the service add-on in DIR, the trust file and manifest beside it, and nothing written anywhere else.
#[test]
fn a_whole_kit_places_the_service_addon() {
    let root = tmp("place");
    let (k, hashes) = kit(&root, true);
    let s = set(&root, "iPhone18,2", "24A446", &["1".repeat(40)]);
    let before = snapshot(&root);
    let out = root.join("out");
    assert_eq!(run(&root, &out, &k), 0);
    assert_eq!(out_files(&out), ["kernel.kc.gpuaddon", "manifest.json", "owner-trust.json"]);
    let blob = std::fs::read(out.join(addonmerge::ADDON)).unwrap();
    let names = names_of(&blob);
    // the service tree, the enabled marker, the manager and its os_log streamer
    for wanted in [
        "oneios/bin/oneios-init",
        "oneios/bin/oneios-oslog",
        "oneios/services.d/sapd.conf",
        "oneios/services.d/oslog.conf",
        "oneios/enabled/sapd",
        "oneios/enabled/oslog",
        "oneios/sapd/sapd-ios",
        "oneios/sapd/lib/libhakios-mescal.dylib",
        "oneios/sapd/lib/libhakios-store.dylib",
        "oneios/sapd/lib/liboneios-fairplay.dylib",
        "oneios/sapd/lib/liboneios-appleid.dylib",
        "oneios/sapd/lib/liboneios-activation.dylib",
        "oneios/sapd/lib/liboneios-location.dylib",
    ] {
        assert!(names.contains(&wanted.to_string()), "{wanted} is missing from {names:?}");
    }
    // the four Apple asset files, in the service tree only
    for name in oneios_sapd::ASSET_NAMES {
        let in_tree = format!("oneios/sapd/{}/{name}", oneios_sapd::SAPD_ASSETS_DIR);
        assert!(names.contains(&in_tree), "{in_tree} is missing");
        assert!(
            !names.iter().any(|n| n.starts_with("addons/") && n.ends_with(name)),
            "{name} was copied under addons/"
        );
    }
    // every inject dylib under addons/ as well (hosted 0031 mounts them at /System/Library/Extensions/)
    for wanted in [
        "addons/libhakios-mescal.dylib",
        "addons/libhakios-store.dylib",
        "addons/liboneios-fairplay.dylib",
        "addons/liboneios-appleid.dylib",
        "addons/liboneios-activation.dylib",
        "addons/liboneios-location.dylib",
    ] {
        assert!(names.contains(&wanted.to_string()), "{wanted} is missing from {names:?}");
    }
    assert_eq!(names.iter().filter(|n| n.starts_with("addons/")).count(), 6);
    // the enabled marker is the existing code's: empty, mode 0644
    let marker = addon::read(&blob).unwrap().into_iter().find(|(n, _, _)| n == "oneios/enabled/sapd").unwrap();
    assert_eq!((marker.1, marker.2.len()), (0o644, 0));
    // the trust file: the set's own CDHash kept, every CDHash of the add-on added, sorted, each once
    let mut expected = hashes.clone();
    expected.push("1".repeat(40));
    expected.sort();
    expected.dedup();
    assert_eq!(listed(&out.join(addonmerge::OUT_TRUST)), expected);
    // manifest.json: owner-trust.json's entry has the new file's size and SHA-256
    let text = std::fs::read(out.join(addonmerge::OUT_TRUST)).unwrap();
    let manifest = json::load(out.join(addonmerge::MANIFEST)).unwrap();
    let entry = manifest
        .get("files")
        .unwrap()
        .as_list()
        .unwrap()
        .iter()
        .find(|f| f.get("path").and_then(Value::as_str) == Some(TRUST))
        .unwrap()
        .clone();
    assert_eq!(entry.get("sha256").and_then(Value::as_str), Some(oneios_common::sha256_hex(&text).as_str()));
    assert_eq!(entry.get("size").and_then(Value::as_u64), Some(text.len() as u64));
    // the last line names exactly the three files written
    let placed = for_set(&s, &root.join("runtime"), &k).unwrap().unwrap();
    assert_eq!(
        addonmerge::line("SAPD", &placed),
        format!(
            "@@SAPD placed: kernel.kc.gpuaddon {} {}; owner-trust.json {}; manifest.json {}",
            oneios_common::sha256_hex(&blob),
            blob.len(),
            oneios_common::sha256_hex(&text),
            oneios_common::sha256_hex(&std::fs::read(out.join(addonmerge::MANIFEST)).unwrap())
        )
    );
    // nothing outside --out: the set has no sidecar yet, and the stage and the kit are as they were
    assert!(!s.join(addonmerge::ADDON).exists());
    assert_eq!(before, snapshot(&root).into_iter().filter(|(p, _)| !p.starts_with("out/")).collect::<Vec<_>>());
    let _ = std::fs::remove_dir_all(&root);
}

/// A kit without `oneios-oslog` is whole: the streamer and its service are simply not in the add-on.
#[test]
fn a_kit_without_the_oslog_helper_is_whole() {
    let root = tmp("no-oslog");
    let (k, _) = kit(&root, false);
    let s = set(&root, "iPhone18,2", "24A446", &[]);
    let placed = for_set(&s, &root.join("runtime"), &k).unwrap().unwrap();
    let names = names_of(&placed.addon);
    assert!(names.contains(&"oneios/bin/oneios-init".to_string()));
    assert!(!names.iter().any(|n| n.contains("oslog")), "{names:?}");
    let _ = std::fs::remove_dir_all(&root);
}

/// An image sidecar of its own is kept through the merge path, and a store dylib it carried is replaced, not doubled.
#[test]
fn an_existing_sidecar_is_kept_and_the_store_dylib_replaced() {
    let root = tmp("merge");
    let (k, _) = kit(&root, false);
    let s = set(&root, "iPhone18,2", "24A446", &["1".repeat(40)]);
    let (metal, _) = signed_macho("NativeAdrenoMetal", MH_DYLIB, true, b"metal");
    let (old_store, _) = signed_macho("libhakios-store", MH_DYLIB, true, b"an older store library");
    let side = addon::pack(&[
        file("addons/NativeAdrenoMetal.bundle/NativeAdrenoMetal", 0o755, &metal),
        file("addons/libhakios-store.dylib", 0o755, &old_store),
        file("camera/MediaCapture/H9ISP.mediacapture", 0o644, b"capture"),
    ])
    .unwrap();
    std::fs::write(s.join(addonmerge::ADDON), &side).unwrap();
    let out = root.join("out");
    assert_eq!(run(&root, &out, &k), 0);
    let files = addon::read(&std::fs::read(out.join(addonmerge::ADDON)).unwrap()).unwrap();
    let names: Vec<String> = files.iter().map(|f| f.0.clone()).collect();
    // the sidecar's own members are kept
    assert!(names.contains(&"addons/NativeAdrenoMetal.bundle/NativeAdrenoMetal".to_string()), "{names:?}");
    assert!(names.contains(&"camera/MediaCapture/H9ISP.mediacapture".to_string()), "{names:?}");
    // the store dylib is there once, and it is the kit's
    let stores: Vec<&addon::AddonFile> = files.iter().filter(|(n, _, _)| n == STORE_ADDON_PATH).collect();
    assert_eq!(stores.len(), 1, "{names:?}");
    assert_eq!(stores[0].2, std::fs::read(k.join(oneios_sapd::STORE_DYLIB)).unwrap());
    // the set's own sidecar is not touched: the app moves the new one in
    assert_eq!(std::fs::read(s.join(addonmerge::ADDON)).unwrap(), side);
    let _ = std::fs::remove_dir_all(&root);
}

/// No sidecar of its own: the placed add-on starts from the staged runtime's add-on for the set's build, so the
/// runtime's Metal plug-in, capture plug-in and unrelated service keep reaching the guest (a SAPD-only sidecar wins
/// at boot over the runtime's add-on and would hide them), the SAPD service files are there as well, and every
/// CDHash of the placed add-on is in the trust file.
#[test]
fn no_sidecar_of_its_own_starts_from_the_runtimes_addon() {
    let root = tmp("runtime-base");
    let (k, _) = kit(&root, true);
    let s = set(&root, "iPhone18,2", "24A446", &["1".repeat(40)]);
    // the runtime's default add-on is for another build; the one for this set's build is the one taken
    let other = runtime_addon(&root, None, "iPhone18,2 24B156");
    let files = runtime_addon(&root, Some("24A446"), "iPhone18,2 24A446");
    let out = root.join("out");
    assert_eq!(run(&root, &out, &k), 0);
    let placed = addon::read(&std::fs::read(out.join(addonmerge::ADDON)).unwrap()).unwrap();
    let names: Vec<String> = placed.iter().map(|f| f.0.clone()).collect();
    // every CDHash of the placed add-on, as the trust file must list them
    let mut expected = addonmerge::hash_list(&placed).unwrap();
    // every member of the runtime's add-on that SAPD does not own is there, mode and bytes, and trusted
    for (name, mode, data) in &files {
        if sapd_owned(name) {
            continue;
        }
        let member =
            placed.iter().find(|(n, _, _)| n == name).unwrap_or_else(|| panic!("{name} is missing from {names:?}"));
        assert_eq!((member.1, &member.2), (*mode, data), "{name}");
        for line in addon::cdhashes(std::slice::from_ref(member)).lines() {
            let hash = line.split_ascii_whitespace().next().unwrap_or("");
            assert!(expected.iter().any(|h| h == hash), "the runtime's {name} ({hash}) is not trusted");
        }
    }
    // the add-on for the other build was not the one taken
    let metal = placed.iter().find(|(n, _, _)| n == "addons/NativeAdrenoMetal.bundle/NativeAdrenoMetal").unwrap();
    assert_ne!(metal.2, other[0].2, "the add-on for the other build was taken");
    // the SAPD service files are there as well
    for wanted in [
        addon::SERVICE_MANAGER,
        addon::SERVICE_OSLOG,
        "oneios/services.d/sapd.conf",
        "oneios/services.d/oslog.conf",
        "oneios/enabled/sapd",
        "oneios/enabled/oslog",
        "oneios/sapd/sapd-ios",
    ] {
        assert!(names.iter().any(|n| n == wanted), "{wanted} is missing from {names:?}");
    }
    // the paths both hold are SAPD's, once each: the kit's manager and the kit's store library
    let managers: Vec<&addon::AddonFile> = placed.iter().filter(|(n, _, _)| n == addon::SERVICE_MANAGER).collect();
    assert_eq!(managers.len(), 1, "{names:?}");
    assert_eq!(managers[0].2, std::fs::read(k.join(SERVICE_MANAGER)).unwrap());
    let stores: Vec<&addon::AddonFile> = placed.iter().filter(|(n, _, _)| n == STORE_ADDON_PATH).collect();
    assert_eq!(stores.len(), 1, "{names:?}");
    assert_eq!(stores[0].2, std::fs::read(k.join(oneios_sapd::STORE_DYLIB)).unwrap());
    // the trust file lists every CDHash of the placed add-on, the runtime's own included, and the set's own
    expected.push("1".repeat(40));
    expected.sort();
    expected.dedup();
    assert_eq!(listed(&out.join(addonmerge::OUT_TRUST)), expected);
    // every member is new in the set's sidecar: it has none
    let again = for_set(&s, &root.join("runtime"), &k).unwrap().unwrap();
    assert_eq!((again.members, again.added), (placed.len(), placed.len()));
    // the set has no sidecar yet, and the runtime is as it was
    assert!(!s.join(addonmerge::ADDON).exists());
    let _ = std::fs::remove_dir_all(&root);
}

/// A set with a sidecar of its own is unchanged: the runtime's add-on is not read, the sidecar's own members are
/// kept and the SAPD files are merged into it.
#[test]
fn a_sidecar_of_its_own_is_unchanged_by_the_runtimes_addon() {
    let root = tmp("sidecar-first");
    let (k, _) = kit(&root, false);
    let s = set(&root, "iPhone18,2", "24A446", &["1".repeat(40)]);
    let runtime_files = runtime_addon(&root, Some("24A446"), "iPhone18,2 24A446");
    let (own, _) = signed_macho("OwnPlugIn", MH_DYLIB, true, b"the set's own plug-in");
    let side = addon::pack(&[file("addons/Own.bundle/OwnPlugIn", 0o755, &own)]).unwrap();
    std::fs::write(s.join(addonmerge::ADDON), &side).unwrap();
    let out = root.join("out");
    assert_eq!(run(&root, &out, &k), 0);
    let placed = addon::read(&std::fs::read(out.join(addonmerge::ADDON)).unwrap()).unwrap();
    let names: Vec<String> = placed.iter().map(|f| f.0.clone()).collect();
    assert!(names.iter().any(|n| n == "addons/Own.bundle/OwnPlugIn"), "{names:?}");
    // nothing of the runtime's add-on came in
    for (name, _, data) in &runtime_files {
        assert!(!placed.iter().any(|(n, _, d)| n == name && d == data), "{name} came from the runtime's add-on");
    }
    // the set's own sidecar is not touched
    assert_eq!(std::fs::read(s.join(addonmerge::ADDON)).unwrap(), side);
    let _ = std::fs::remove_dir_all(&root);
}

/// A runtime add-on whose plug-in is linked against another build than the set's is left out, as xnuhost leaves it
/// out: the placing is the SAPD files alone, exactly as before.
#[test]
fn a_runtime_addon_for_another_build_is_left_out() {
    let root = tmp("other-build");
    let (k, _) = kit(&root, false);
    let s = set(&root, "iPhone18,2", "24A446", &["1".repeat(40)]);
    let files = runtime_addon(&root, None, "iPhone18,2 24B156");
    let placed = for_set(&s, &root.join("runtime"), &k).unwrap().unwrap();
    let names = names_of(&placed.addon);
    for (name, _, _) in &files {
        if sapd_owned(name) {
            continue;
        }
        assert!(!names.contains(name), "{name} came from an add-on for another build");
    }
    assert!(names.contains(&"oneios/sapd/sapd-ios".to_string()), "{names:?}");
    let _ = std::fs::remove_dir_all(&root);
}

/// A set whose manifest names no build: xnuhost takes the runtime's default add-on and checks no plug-in's build, so
/// that one is the base.
#[test]
fn a_set_that_names_no_build_starts_from_the_runtimes_default_addon() {
    let root = tmp("no-build");
    let (k, _) = kit(&root, false);
    let s = set(&root, "iPhone18,2", "24A446", &[]);
    let trust = std::fs::read_to_string(s.join(TRUST)).unwrap();
    let manifest = format!(
        "{{\"format\": 1, \"device\": \"iPhone18,2\", \"files\": [{{\"path\": \"{TRUST}\", \"size\": {}, \"sha256\": \"{}\", \"role\": \"overlay\"}}]}}\n",
        trust.len(),
        oneios_common::sha256_hex(trust.as_bytes())
    );
    std::fs::write(s.join(addonmerge::MANIFEST), manifest).unwrap();
    let files = runtime_addon(&root, None, "iPhone18,2 24B156");
    let placed = for_set(&s, &root.join("runtime"), &k).unwrap().unwrap();
    let names = names_of(&placed.addon);
    for (name, _, _) in &files {
        if sapd_owned(name) {
            continue;
        }
        assert!(names.contains(name), "{name} is missing from {names:?}");
    }
    let _ = std::fs::remove_dir_all(&root);
}

/// A staged runtime add-on that is not a boot add-on is a fault: nothing is written, and the file is named.
#[test]
fn a_runtime_addon_that_is_not_one_is_a_fault() {
    let root = tmp("bad-runtime");
    let (k, _) = kit(&root, false);
    let s = set(&root, "iPhone18,2", "24A446", &["1".repeat(40)]);
    let dir = root.join("runtime/kernel/24A446");
    std::fs::create_dir_all(&dir).unwrap();
    std::fs::write(dir.join("gpuaddon"), b"not a boot addon at all").unwrap();
    let out = root.join("out");
    std::fs::create_dir(&out).unwrap();
    assert_eq!(run(&root, &out, &k), 1);
    assert!(out_files(&out).is_empty(), "nothing is written for a refused runtime add-on");
    let why = for_set(&s, &root.join("runtime"), &k).unwrap_err();
    assert!(why.contains("gpuaddon"), "{why}");
    let _ = std::fs::remove_dir_all(&root);
}

/// A kit that is missing a file, or holds one that is not a signed iOS Mach-O, is refused and the file is named.
#[test]
fn an_incomplete_or_unsigned_kit_is_refused() {
    let root = tmp("bad-kit");
    let (k, _) = kit(&root, false);
    let s = set(&root, "iPhone18,2", "24A446", &["1".repeat(40)]);
    let out = root.join("out");
    std::fs::create_dir(&out).unwrap();
    // a missing dylib
    let location = k.join(oneios_sapd::LOCATION_DYLIB);
    let held = std::fs::read(&location).unwrap();
    std::fs::remove_file(&location).unwrap();
    let why = for_set(&s, &root.join("runtime"), &k).unwrap_err();
    assert!(why.contains("liboneios-location.dylib") && why.contains("missing"), "{why}");
    assert_eq!(run(&root, &out, &k), 1);
    assert!(out_files(&out).is_empty(), "nothing is written for a refused kit");
    // a file that is not a signed Mach-O
    std::fs::write(&location, b"not a Mach-O at all").unwrap();
    let why = for_set(&s, &root.join("runtime"), &k).unwrap_err();
    assert!(why.contains("liboneios-location.dylib") && why.contains("signed Mach-O"), "{why}");
    // a file that is not for iOS: the build version command's platform (the first load command, at 32) is macOS
    std::fs::write(&location, &held).unwrap();
    let mut macos = held.clone();
    macos[40..44].copy_from_slice(&1u32.to_le_bytes());
    std::fs::write(&location, &macos).unwrap();
    let why = for_set(&s, &root.join("runtime"), &k).unwrap_err();
    assert!(why.contains("liboneios-location.dylib") && why.contains("iOS"), "{why}");
    std::fs::write(&location, &held).unwrap();
    // a missing Apple asset
    let asset = k.join(oneios_sapd::SAPD_ASSETS_DIR).join("CoreFP.icxs");
    std::fs::remove_file(&asset).unwrap();
    let why = for_set(&s, &root.join("runtime"), &k).unwrap_err();
    assert!(why.contains("CoreFP.icxs"), "{why}");
    std::fs::write(&asset, b"the CoreFP.icxs asset cache").unwrap();
    // a missing service manager
    let manager = k.join(SERVICE_MANAGER);
    let held_manager = std::fs::read(&manager).unwrap();
    std::fs::remove_file(&manager).unwrap();
    let why = for_set(&s, &root.join("runtime"), &k).unwrap_err();
    assert!(why.contains("oneios-init"), "{why}");
    // a manager that is not signed arm64e
    std::fs::write(&manager, b"not a Mach-O at all").unwrap();
    let why = for_set(&s, &root.join("runtime"), &k).unwrap_err();
    assert!(why.contains("oneios-init"), "{why}");
    std::fs::write(&manager, &held_manager).unwrap();
    // the whole kit again: placed
    assert!(for_set(&s, &root.join("runtime"), &k).unwrap().is_ok());
    let _ = std::fs::remove_dir_all(&root);
}

/// A set that already holds this add-on, with its CDHashes trusted, is a `none` (exit 0) with DIR left empty.
#[test]
fn a_set_that_already_holds_the_addon_is_a_none() {
    let root = tmp("none");
    let (k, _) = kit(&root, false);
    let s = set(&root, "iPhone18,2", "24A446", &["1".repeat(40)]);
    let out = root.join("out");
    assert_eq!(run(&root, &out, &k), 0);
    // the app moves the three files in
    std::fs::copy(out.join(addonmerge::ADDON), s.join(addonmerge::ADDON)).unwrap();
    std::fs::copy(out.join(addonmerge::OUT_TRUST), s.join(TRUST)).unwrap();
    std::fs::copy(out.join(addonmerge::MANIFEST), s.join(addonmerge::MANIFEST)).unwrap();
    let second = root.join("out2");
    assert_eq!(run(&root, &second, &k), 0);
    assert!(!second.exists() || out_files(&second).is_empty(), "a none leaves DIR empty");
    let why = for_set(&s, &root.join("runtime"), &k).unwrap().unwrap_err();
    assert!(why.contains("already holds"), "{why}");
    let _ = std::fs::remove_dir_all(&root);
}

/// A wrong command line is exit 3; a set without manifest.json, and an --out that is not empty, are refusals.
#[test]
fn a_wrong_command_line_is_three_and_a_fault_is_one() {
    let root = tmp("usage");
    let (k, _) = kit(&root, false);
    let s = set(&root, "iPhone18,2", "24A446", &["1".repeat(40)]);
    assert_eq!(place_cmd(&[]), 3);
    assert_eq!(place_cmd(&["--stage".into(), root.to_string_lossy().into_owned()]), 3);
    assert_eq!(place_cmd(&["--nope".into()]), 3);
    let out = root.join("out");
    std::fs::create_dir(&out).unwrap();
    std::fs::write(out.join("x"), b"").unwrap();
    assert_eq!(run(&root, &out, &k), 1);
    assert_eq!(out_files(&out), ["x"], "a refused --out is left as it was");
    std::fs::remove_file(out.join("x")).unwrap();
    // a set without manifest.json
    std::fs::remove_file(s.join(addonmerge::MANIFEST)).unwrap();
    let why = for_set(&s, &root.join("runtime"), &k).unwrap_err();
    assert!(why.contains("manifest.json"), "{why}");
    assert_eq!(run(&root, &out, &k), 1);
    assert!(out_files(&out).is_empty());
    // a kit that is not a folder
    std::fs::write(s.join(addonmerge::MANIFEST), "{}\n").unwrap();
    assert_eq!(run(&root, &out, &s.join("manifest.json")), 1);
    let _ = std::fs::remove_dir_all(&root);
}

/// The placed line is the app's interface: exactly seven words after the tag, as `a56_gpu_place` reads them.
#[test]
fn the_placed_line_is_the_apps_seven_words() {
    let p = addonmerge::Placed {
        addon: b"NGPUADD2".to_vec(),
        trust: "{}".into(),
        manifest: "{}".into(),
        members: 20,
        added: 20,
        replaced: 0,
        cdhashes: 8,
        new: 8,
    };
    let text = addonmerge::line("SAPD", &p);
    let words: Vec<&str> = text.strip_prefix("@@SAPD placed: ").unwrap().split_whitespace().collect();
    assert_eq!(words.len(), 7, "{text}");
    assert_eq!((words[0], words[3], words[5]), ("kernel.kc.gpuaddon", "owner-trust.json", "manifest.json"));
    assert_eq!(words[2], "8;");
    assert_eq!(
        counts_line(&p),
        "sapd-place: 20 members, 20 of them new in the set's kernel.kc.gpuaddon; the add-on's 8 CDHashes, 8 of \
         them new in owner-trust.json"
    );
}
