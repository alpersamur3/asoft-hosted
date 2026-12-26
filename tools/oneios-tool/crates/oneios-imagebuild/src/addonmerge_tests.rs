use super::*;
use oneios_testkit::fixture::signed_macho;

const MH_DYLIB: u32 = 6;
const MH_EXECUTE: u32 = 2;

fn tmp(name: &str) -> PathBuf {
    let d = std::env::temp_dir().join(format!("addonmerge-{name}-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&d);
    std::fs::create_dir_all(&d).unwrap();
    d
}

fn file(name: &str, mode: u32, data: &[u8]) -> AddonFile {
    (name.to_string(), mode, data.to_vec())
}

/// A signed arm64e dylib and its CDHash.
fn dylib(id: &str, payload: &[u8]) -> (Vec<u8>, String) {
    signed_macho(id, MH_DYLIB, true, payload)
}

/// An add-on of these members, packed the way `ios addon` packs one.
fn packed(files: &[AddonFile]) -> Vec<u8> {
    addon::pack(files).unwrap()
}

/// A staged image set of `device build`: manifest.json and the owner-trust.json it lists, with `known` in it.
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
    std::fs::write(s.join(MANIFEST), manifest).unwrap();
    s
}

/// The staged runtime's add-on: `runtime/kernel/gpuaddon`, or `runtime/kernel/<build>/gpuaddon` with `at`.
fn runtime(root: &Path, at: Option<&str>, blob: &[u8]) -> PathBuf {
    let dir = match at {
        Some(build) => root.join("runtime/kernel").join(build),
        None => root.join("runtime/kernel"),
    };
    std::fs::create_dir_all(&dir).unwrap();
    std::fs::write(dir.join("gpuaddon"), blob).unwrap();
    root.join("runtime")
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

fn out_files(out: &Path) -> Vec<String> {
    let mut names: Vec<String> =
        std::fs::read_dir(out).unwrap().map(|e| e.unwrap().file_name().to_string_lossy().into_owned()).collect();
    names.sort();
    names
}

fn run(stage: &Path, out: &Path) -> i32 {
    let args: Vec<String> =
        ["--stage", stage.to_str().unwrap(), "--out", out.to_str().unwrap()].iter().map(|s| s.to_string()).collect();
    place_cmd(&args)
}

/// No sidecar of its own: the runtime's add-on becomes the set's, byte for byte, with its CDHashes in the trust file
/// and owner-trust.json's manifest entry updated. The stage is not touched.
#[test]
fn a_set_without_a_sidecar_gets_the_runtimes_addon() {
    let root = tmp("place");
    let (appleid, appleid_hash) = dylib("liboneios-appleid", b"appleid");
    let (activation, activation_hash) = dylib("liboneios-activation", b"activation");
    let blob = packed(&[
        file("addons/liboneios-appleid.dylib", 0o755, &appleid),
        file("addons/liboneios-activation.dylib", 0o755, &activation),
        file("addons/NativeAdrenoMetal.bundle/oneios-target", 0o644, b"iPhone18,2 24A446\n"),
    ]);
    let rt = runtime(&root, None, &blob);
    let s = set(&root, "iPhone18,2", "24A446", &["1".repeat(40)]);
    let before = snapshot(&root);
    let out = root.join("out");
    assert_eq!(run(&root, &out), 0);
    assert_eq!(out_files(&out), ["kernel.kc.gpuaddon", "manifest.json", "owner-trust.json"]);
    // the sidecar is the runtime's add-on itself, not a repacked one
    assert_eq!(std::fs::read(out.join(ADDON)).unwrap(), blob);
    assert_eq!(names_of(&blob), names_of(&std::fs::read(out.join(ADDON)).unwrap()));
    // the trust file: the set's own CDHash kept, the add-on's two added, sorted, each once, the other keys kept
    let mut expected = vec!["1".repeat(40), appleid_hash, activation_hash];
    expected.sort();
    assert_eq!(listed(&out.join(OUT_TRUST)), expected);
    assert!(json::load(out.join(OUT_TRUST)).unwrap().get("schema").is_some());
    // manifest.json: owner-trust.json's entry has the new file's size and SHA-256, the rest as it was
    let text = std::fs::read(out.join(OUT_TRUST)).unwrap();
    let manifest = json::load(out.join(MANIFEST)).unwrap();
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
    assert_eq!(entry.get("role").and_then(Value::as_str), Some("overlay"));
    assert_eq!(manifest.get("build").and_then(Value::as_str), Some("24A446"));
    // the placed line names exactly what was written
    let addon_bytes = std::fs::read(out.join(ADDON)).unwrap();
    let line = placed_line(&Placed {
        addon: addon_bytes.clone(),
        trust: String::from_utf8(text.clone()).unwrap(),
        manifest: std::fs::read_to_string(out.join(MANIFEST)).unwrap(),
        members: 3,
        added: 3,
        replaced: 0,
        cdhashes: 2,
        new: 2,
    });
    assert_eq!(
        line,
        format!(
            "@@ADDON placed: {ADDON} {} {}; {OUT_TRUST} {}; {MANIFEST} {}",
            oneios_common::sha256_hex(&addon_bytes),
            addon_bytes.len(),
            oneios_common::sha256_hex(&text),
            oneios_common::sha256_hex(&std::fs::read(out.join(MANIFEST)).unwrap())
        )
    );
    // nothing outside --out: the stage is as it was, and the set has no sidecar yet (the app moves the files in)
    assert!(!s.join(ADDON).exists());
    assert_eq!(before, snapshot(&root).into_iter().filter(|(p, _)| !p.starts_with("out/")).collect::<Vec<_>>());
    assert!(rt.join("kernel/gpuaddon").is_file());
    let _ = std::fs::remove_dir_all(&root);
}

/// A set with a sidecar: both are kept, the sidecar's members first and in their order, a member both hold once.
#[test]
fn a_set_with_a_sidecar_keeps_both_addons() {
    let root = tmp("merge");
    let (metal, metal_hash) = dylib("NativeAdrenoMetal", b"metal");
    let (appleid, appleid_hash) = dylib("liboneios-appleid", b"appleid");
    let (activation, activation_hash) = dylib("liboneios-activation", b"activation");
    let side = packed(&[
        file("addons/NativeAdrenoMetal.bundle/NativeAdrenoMetal", 0o755, &metal),
        file("addons/liboneios-activation.dylib", 0o755, &activation),
        file("camera/MediaCapture/H9ISP.mediacapture", 0o644, b"capture"),
    ]);
    let s = set(&root, "iPhone18,2", "24A446", &["1".repeat(40)]);
    std::fs::write(s.join(ADDON), &side).unwrap();
    let blob = packed(&[
        file("addons/liboneios-activation.dylib", 0o755, &activation),
        file("addons/liboneios-appleid.dylib", 0o755, &appleid),
        file("addons/NativeAdrenoMetal.bundle/oneios-target", 0o644, b"iPhone18,2 24A446\n"),
    ]);
    runtime(&root, None, &blob);
    let before = snapshot(&root);
    let out = root.join("out");
    assert_eq!(run(&root, &out), 0);
    let merged = std::fs::read(out.join(ADDON)).unwrap();
    assert_eq!(
        names_of(&merged),
        [
            "addons/NativeAdrenoMetal.bundle/NativeAdrenoMetal",
            "addons/liboneios-activation.dylib",
            "camera/MediaCapture/H9ISP.mediacapture",
            "addons/liboneios-appleid.dylib",
            "addons/NativeAdrenoMetal.bundle/oneios-target",
        ],
        "the sidecar's members first, in their order, then the members only the runtime's add-on has"
    );
    let files = addon::read(&merged).unwrap();
    assert_eq!(files.iter().filter(|(n, _, _)| n == "addons/liboneios-activation.dylib").count(), 1);
    assert_eq!(files[1].2, activation, "the member both hold is the sidecar's, which is the same file");
    // every CDHash of the merged add-on is in the trust file
    let mut expected = vec!["1".repeat(40), metal_hash, appleid_hash, activation_hash];
    expected.sort();
    assert_eq!(listed(&out.join(OUT_TRUST)), expected);
    // the set's own sidecar is not touched: the app moves the merged one in
    assert_eq!(std::fs::read(s.join(ADDON)).unwrap(), side);
    assert_eq!(before, snapshot(&root).into_iter().filter(|(p, _)| !p.starts_with("out/")).collect::<Vec<_>>());
    let _ = std::fs::remove_dir_all(&root);
}

/// A set whose sidecar came from anywhere but a placing -- no owner-trust.json and no manifest entry for
/// it -- gets both from the placing instead of an error: the missing shims' whole complaint. The new entry
/// is `role: overlay`, like a set whose seed carried the trust file.
#[test]
fn a_set_without_owner_trust_gets_it_created() {
    let root = tmp("notrust");
    let s = root.join("image");
    std::fs::create_dir_all(&s).unwrap();
    let (metal, metal_hash) = dylib("NativeAdrenoMetal", b"metal");
    let (appleid, appleid_hash) = dylib("liboneios-appleid", b"appleid");
    let side = packed(&[file("addons/NativeAdrenoMetal.bundle/NativeAdrenoMetal", 0o755, &metal)]);
    std::fs::write(s.join(ADDON), &side).unwrap();
    let manifest = format!(
        "{{\"format\": 1, \"build\": \"24A446\", \"device\": \"iPhone18,2\", \"files\": [{{\"path\": \"kernel.kc\", \"size\": 1, \"sha256\": \"{}\"}}]}}\n",
        "0".repeat(64),
    );
    std::fs::write(s.join(MANIFEST), manifest).unwrap();
    let blob = packed(&[
        file("addons/NativeAdrenoMetal.bundle/NativeAdrenoMetal", 0o755, &metal),
        file("addons/liboneios-appleid.dylib", 0o755, &appleid),
        file("addons/NativeAdrenoMetal.bundle/oneios-target", 0o644, b"iPhone18,2 24A446\n"),
    ]);
    runtime(&root, None, &blob);
    let out = root.join("out");
    assert_eq!(run(&root, &out), 0);
    let merged = std::fs::read(out.join(ADDON)).unwrap();
    assert_eq!(
        names_of(&merged),
        [
            "addons/NativeAdrenoMetal.bundle/NativeAdrenoMetal",
            "addons/liboneios-appleid.dylib",
            "addons/NativeAdrenoMetal.bundle/oneios-target",
        ]
    );
    let mut expected = vec![metal_hash, appleid_hash];
    expected.sort();
    assert_eq!(listed(&out.join(OUT_TRUST)), expected, "the trust file starts from an empty list");
    let manifest = json::load(out.join(MANIFEST)).unwrap();
    let entry = manifest
        .get("files")
        .and_then(Value::as_list)
        .unwrap()
        .iter()
        .find(|f| f.get("path").and_then(Value::as_str) == Some(TRUST))
        .expect("the manifest gains the trust entry");
    assert_eq!(entry.get("role").and_then(Value::as_str), Some("overlay"));
    let text = std::fs::read(out.join(OUT_TRUST)).unwrap();
    assert_eq!(entry.get("size").and_then(Value::as_int), Some(text.len() as i128));
    assert_eq!(entry.get("sha256").and_then(Value::as_str), Some(oneios_common::sha256_hex(&text).as_str()));
    let _ = std::fs::remove_dir_all(&root);
}

/// The trust file exists but the manifest does not list it: the entry is added, the file's own CDHashes kept.
#[test]
fn a_manifest_without_the_trust_entry_gains_it() {
    let root = tmp("noentry");
    let s = set(&root, "iPhone18,2", "24A446", &["1".repeat(40)]);
    let manifest = format!(
        "{{\"format\": 1, \"build\": \"24A446\", \"device\": \"iPhone18,2\", \"files\": [{{\"path\": \"kernel.kc\", \"size\": 1, \"sha256\": \"{}\"}}]}}\n",
        "0".repeat(64),
    );
    std::fs::write(s.join(MANIFEST), manifest).unwrap();
    let (appleid, appleid_hash) = dylib("liboneios-appleid", b"appleid");
    runtime(&root, None, &packed(&[file("addons/liboneios-appleid.dylib", 0o755, &appleid)]));
    let out = root.join("out");
    assert_eq!(run(&root, &out), 0);
    let mut expected = vec!["1".repeat(40), appleid_hash];
    expected.sort();
    assert_eq!(listed(&out.join(OUT_TRUST)), expected);
    let manifest = json::load(out.join(MANIFEST)).unwrap();
    let entry = manifest
        .get("files")
        .and_then(Value::as_list)
        .unwrap()
        .iter()
        .find(|f| f.get("path").and_then(Value::as_str) == Some(TRUST))
        .expect("the manifest gains the trust entry");
    assert_eq!(entry.get("role").and_then(Value::as_str), Some("overlay"));
    let _ = std::fs::remove_dir_all(&root);
}

/// A member both hold differently is never silently chosen: the command stops and names it, and writes nothing.
#[test]
fn a_member_both_hold_differently_is_an_error() {
    let root = tmp("conflict");
    let (appleid, _) = dylib("liboneios-appleid", b"the runtime's");
    let (other, _) = dylib("liboneios-appleid", b"the set's");
    let s = set(&root, "iPhone18,2", "24A446", &["1".repeat(40)]);
    let side = packed(&[file("addons/liboneios-appleid.dylib", 0o755, &other)]);
    std::fs::write(s.join(ADDON), &side).unwrap();
    runtime(&root, None, &packed(&[file("addons/liboneios-appleid.dylib", 0o755, &appleid)]));
    let before = snapshot(&root);
    let why = for_set(&s, &root.join("runtime"), false).unwrap_err();
    assert!(why.contains("addons/liboneios-appleid.dylib"), "{why}");
    assert!(why.contains("neither was chosen"), "{why}");
    let out = root.join("out");
    std::fs::create_dir(&out).unwrap();
    assert_eq!(run(&root, &out), 1);
    assert!(out_files(&out).is_empty(), "nothing is written for a refused placing");
    assert_eq!(before, snapshot(&root).into_iter().filter(|(p, _)| !p.starts_with("out/")).collect::<Vec<_>>());
    // the same path with another mode is a conflict too
    let (same, _) = dylib("liboneios-appleid", b"the set's");
    std::fs::write(s.join(ADDON), packed(&[file("addons/liboneios-appleid.dylib", 0o644, &same)])).unwrap();
    assert!(for_set(&s, &root.join("runtime"), false).unwrap_err().contains("addons/liboneios-appleid.dylib"));
    let _ = std::fs::remove_dir_all(&root);
}

/// With --replace the runtime update's newer members win over the sidecar's stale ones: the conflict above
/// places, the runtime's bytes in the merged add-on, the sidecar's own members kept.
#[test]
fn replace_takes_the_runtimes_members_over_stale_ones() {
    let root = tmp("replace");
    let (new_metal, new_metal_hash) = dylib("NativeAdrenoMetal", b"the runtime's metal");
    let (old_metal, _) = dylib("NativeAdrenoMetal", b"the set's metal");
    let (appleid, appleid_hash) = dylib("liboneios-appleid", b"appleid");
    let s = set(&root, "iPhone18,2", "24A446", &["1".repeat(40)]);
    let side = packed(&[
        file("addons/NativeAdrenoMetal.bundle/NativeAdrenoMetal", 0o755, &old_metal),
        file("addons/liboneios-activation.dylib", 0o755, &appleid),
    ]);
    std::fs::write(s.join(ADDON), &side).unwrap();
    let blob = packed(&[
        file("addons/NativeAdrenoMetal.bundle/NativeAdrenoMetal", 0o755, &new_metal),
        file("addons/NativeAdrenoMetal.bundle/oneios-target", 0o644, b"iPhone18,2 24A446\n"),
    ]);
    runtime(&root, None, &blob);
    // without --replace the stale member is refused by name
    assert!(for_set(&s, &root.join("runtime"), false).unwrap_err().contains("NativeAdrenoMetal"));
    let placed = for_set(&s, &root.join("runtime"), true).unwrap().unwrap();
    assert_eq!(placed.replaced, 1, "the stale metal member");
    assert_eq!(placed.added, 2, "the metal and oneios-target members the sidecar lacked");
    let files = addon::read(&placed.addon).unwrap();
    let metal = files.iter().find(|(n, _, _)| n == "addons/NativeAdrenoMetal.bundle/NativeAdrenoMetal").unwrap();
    assert_eq!(metal.2, new_metal, "the runtime update's newer plug-in wins");
    assert!(files.iter().any(|(n, _, _)| n == "addons/liboneios-activation.dylib"), "sidecar-only kept");
    let mut expected = vec!["1".repeat(40), new_metal_hash, appleid_hash];
    expected.sort();
    let listed: Vec<String> = json::parse(&placed.trust)
        .unwrap()
        .get("cdhashes")
        .unwrap()
        .as_list()
        .unwrap()
        .iter()
        .map(|v| v.as_str().unwrap().to_string())
        .collect();
    assert_eq!(listed, expected);
    let _ = std::fs::remove_dir_all(&root);
}

/// An add-on for another build than the set's is refused (xnuhost's oneios-target rule), and a set without
/// manifest.json is refused before anything is read from the runtime.
#[test]
fn another_builds_addon_and_a_set_without_a_manifest_are_refused() {
    let root = tmp("target");
    let (appleid, _) = dylib("liboneios-appleid", b"appleid");
    let files = [
        file("addons/liboneios-appleid.dylib", 0o755, &appleid),
        file("addons/NativeAdrenoMetal.bundle/oneios-target", 0o644, b"iPhone18,2 24B156\n"),
    ];
    runtime(&root, None, &packed(&files));
    let s = set(&root, "iPhone18,2", "24A446", &["1".repeat(40)]);
    let why = for_set(&s, &root.join("runtime"), false).unwrap_err();
    assert!(why.contains("24B156") && why.contains("24A446"), "{why}");
    // the build's own folder is taken for that build only
    let (other, _) = dylib("liboneios-activation", b"activation");
    let own = packed(&[
        file("addons/liboneios-activation.dylib", 0o755, &other),
        file("addons/NativeAdrenoMetal.bundle/oneios-target", 0o644, b"iPhone18,2 24A446\n"),
    ]);
    runtime(&root, Some("24A446"), &own);
    let placed = for_set(&s, &root.join("runtime"), false).unwrap().unwrap();
    assert_eq!(
        names_of(&placed.addon),
        ["addons/liboneios-activation.dylib", "addons/NativeAdrenoMetal.bundle/oneios-target"]
    );
    // a build that is not a name is not looked up as a folder
    assert_eq!(runtime_addon(&root.join("runtime"), "../24A446"), Some(root.join("runtime/kernel/gpuaddon")));
    // no manifest.json at all
    std::fs::remove_file(s.join(MANIFEST)).unwrap();
    let why = for_set(&s, &root.join("runtime"), false).unwrap_err();
    assert!(why.contains("manifest.json"), "{why}");
    let out = root.join("out");
    assert_eq!(run(&root, &out), 1);
    assert!(!out.exists(), "nothing is written, not even the folder, for a refused placing");
    let _ = std::fs::remove_dir_all(&root);
}

/// Nothing to do: a runtime without an add-on for the set's build, and a set that already holds the whole add-on
/// with its CDHashes trusted. Both are `none` (exit 0) with DIR left empty.
#[test]
fn nothing_to_do_is_a_none_and_leaves_dir_empty() {
    let root = tmp("none");
    set(&root, "iPhone18,2", "24A446", &["1".repeat(40)]);
    std::fs::create_dir_all(root.join("runtime/kernel")).unwrap();
    let out = root.join("out");
    std::fs::create_dir(&out).unwrap();
    assert_eq!(run(&root, &out), 0);
    assert!(out_files(&out).is_empty());
    let why = for_set(&root.join("image"), &root.join("runtime"), false).unwrap().unwrap_err();
    assert!(why.contains("carries no boot add-on for build 24A446"), "{why}");

    // a runtime whose add-on is only for another build's folder
    let (appleid, appleid_hash) = dylib("liboneios-appleid", b"appleid");
    let blob = packed(&[file("addons/liboneios-appleid.dylib", 0o755, &appleid)]);
    runtime(&root, Some("24B156"), &blob);
    assert!(for_set(&root.join("image"), &root.join("runtime"), false)
        .unwrap()
        .unwrap_err()
        .contains("no boot add-on"));

    // a set that already holds it: the sidecar is the same add-on and the trust file already lists its CDHash
    let s = set(&root, "iPhone18,2", "24A446", &[appleid_hash.clone()]);
    std::fs::write(s.join(ADDON), &blob).unwrap();
    runtime(&root, Some("24A446"), &blob);
    let why = for_set(&s, &root.join("runtime"), false).unwrap().unwrap_err();
    assert!(why.contains("already holds"), "{why}");
    assert_eq!(run(&root, &out), 0);
    assert!(out_files(&out).is_empty());
    // ... and with the CDHash not yet trusted it is placed (the trust file is what changes)
    let s = set(&root, "iPhone18,2", "24A446", &["1".repeat(40)]);
    std::fs::write(s.join(ADDON), &blob).unwrap();
    let placed = for_set(&s, &root.join("runtime"), false).unwrap().unwrap();
    assert_eq!(placed.added, 0);
    assert_eq!(placed.new, 1);
    let _ = std::fs::remove_dir_all(&root);
}

/// A wrong command line is exit 3; an --out that is not empty or is a file is a refusal (exit 1) that writes nothing.
#[test]
fn a_wrong_command_line_is_three_and_a_used_out_is_refused() {
    let root = tmp("usage");
    set(&root, "iPhone18,2", "24A446", &["1".repeat(40)]);
    assert_eq!(place_cmd(&[]), 3);
    assert_eq!(place_cmd(&["--stage".into()]), 3);
    assert_eq!(place_cmd(&["--nope".into()]), 3);
    assert_eq!(place_cmd(&["--stage".into(), root.to_string_lossy().into_owned()]), 3);
    let out = root.join("out");
    std::fs::create_dir(&out).unwrap();
    std::fs::write(out.join("x"), b"").unwrap();
    assert_eq!(run(&root, &out), 1);
    assert_eq!(out_files(&out), ["x"], "a refused --out is left as it was");
    let file = root.join("afile");
    std::fs::write(&file, b"").unwrap();
    assert_eq!(run(&root, &file), 1);
    // a stage that is not a folder
    assert_eq!(run(&file, &root.join("out2")), 1);
    let _ = std::fs::remove_dir_all(&root);
}

/// The placed line is the app's interface (the root script reads its words with `read`, as a56_gpu_place does):
/// exactly `@@ADDON placed: kernel.kc.gpuaddon SHA BYTES; owner-trust.json SHA; manifest.json SHA`, seven words.
#[test]
fn the_placed_line_is_the_apps_seven_words() {
    let p = Placed {
        addon: b"NGPUADD2".to_vec(),
        trust: "{}".into(),
        manifest: "{}".into(),
        members: 5,
        added: 2,
        replaced: 0,
        cdhashes: 3,
        new: 2,
    };
    let placed_text = placed_line(&p);
    let words: Vec<&str> = placed_text.strip_prefix("@@ADDON placed: ").unwrap().split_whitespace().collect();
    assert_eq!(words.len(), 7, "{placed_text}");
    assert_eq!((words[0], words[3], words[5]), ("kernel.kc.gpuaddon", "owner-trust.json", "manifest.json"));
    assert_eq!(words[2], "8;");
    for w in [words[1], words[4].trim_end_matches(';'), words[6]] {
        assert!(w.len() == 64 && w.bytes().all(|b| b.is_ascii_hexdigit()), "{w}");
    }
    assert_eq!(line("SAPD", &p), placed_text.replace("@@ADDON", "@@SAPD"));
    assert_eq!(
        counts_line(&p),
        "addon-merge: 5 members, 2 of them new in the set's kernel.kc.gpuaddon; the addon's 3 CDHashes, 2 of them \
         new in owner-trust.json"
    );
}

/// The merge itself: both sides' members, the sidecar's first; a member both hold the same file is kept once.
#[test]
fn the_merge_keeps_both_sides_and_refuses_a_duplicate_path() {
    let a = file("addons/a", 0o644, b"a");
    let b = file("camera/b", 0o644, b"b");
    let c = file("addons/c", 0o755, b"c");
    let (files, added) = merge_files(&[a.clone(), b.clone()], &[a.clone(), c.clone()]).unwrap();
    assert_eq!(files, [a.clone(), b, c]);
    assert_eq!(added, 1);
    let mut other = a.clone();
    other.2 = b"a different file".to_vec();
    assert!(merge_files(&[a.clone()], &[other]).unwrap_err().contains("addons/a"));
    let mut other_mode = a.clone();
    other_mode.1 = 0o755;
    assert!(merge_files(&[a], &[other_mode]).is_err());
}

/// A sidecar over xnuhost's limit, and one that is not an add-on, are refused before anything is written.
#[test]
fn an_addon_over_the_limit_or_not_an_addon_is_refused() {
    let root = tmp("limit");
    let s = set(&root, "iPhone18,2", "24A446", &["1".repeat(40)]);
    let rt = root.join("runtime");
    std::fs::create_dir_all(rt.join("kernel")).unwrap();
    std::fs::write(rt.join("kernel/gpuaddon"), b"not an addon at all").unwrap();
    let why = for_set(&s, &rt, false).unwrap_err();
    assert!(why.contains("not NGPUADD2"), "{why}");
    // a cut one: the header says more than the file holds
    let (appleid, _) = dylib("liboneios-appleid", b"appleid");
    let blob = packed(&[file("addons/liboneios-appleid.dylib", 0o755, &appleid)]);
    std::fs::write(rt.join("kernel/gpuaddon"), &blob[..blob.len() - 4]).unwrap();
    assert!(for_set(&s, &rt, false).is_err());
    // over the limit
    std::fs::write(rt.join("kernel/gpuaddon"), vec![0u8; addon::ADDON_MAX + 1]).unwrap();
    let why = for_set(&s, &rt, false).unwrap_err();
    assert!(why.contains("limit for the sidecar"), "{why}");
    let _ = std::fs::remove_dir_all(&root);
}

/// A placing's CDHashes are those of its signed members, and a list line that is not a CDHash is refused.
#[test]
fn the_cdhash_list_is_the_signed_members() {
    let (appleid, appleid_hash) = dylib("liboneios-appleid", b"appleid");
    let (init, init_hash) = signed_macho("org.oneios.oneios-init", MH_EXECUTE, true, b"init");
    let files = [
        file("addons/liboneios-appleid.dylib", 0o755, &appleid),
        file("oneios/bin/oneios-init", 0o755, &init),
        file("oneios/enabled/sapd", 0o644, b""),
    ];
    let mut expected = vec![appleid_hash, init_hash];
    expected.sort();
    assert_eq!(hash_list(&files).unwrap(), expected);
    assert!(hash_list(&[]).unwrap().is_empty());
}
