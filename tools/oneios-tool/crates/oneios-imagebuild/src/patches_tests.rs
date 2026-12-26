use super::*;
use oneios_testkit::fixture::signed_macho;

const MH_EXECUTE: u32 = 2;
const MH_DYLIB: u32 = 6;

fn tmp(name: &str) -> PathBuf {
    let d = std::env::temp_dir().join(format!("patches-{name}-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&d);
    std::fs::create_dir_all(&d).unwrap();
    d
}

fn dylib(name: &str) -> Vec<u8> {
    signed_macho(name, MH_DYLIB, true, name.as_bytes()).0
}

/// Every member a staged add-on can carry: the four shims and the two inject libraries under `addons/`, the sapd
/// service, its binary and the four Apple asset files.
fn full_files() -> Vec<AddonFile> {
    let mut files: Vec<AddonFile> = Vec::new();
    for name in [
        "liboneios-appleid.dylib",
        "liboneios-activation.dylib",
        "liboneios-location.dylib",
        "liboneios-fairplay.dylib",
        "libhakios-mescal.dylib",
        "libhakios-store.dylib",
    ] {
        files.push((format!("addons/{name}"), 0o755, dylib(name)));
    }
    files.push(("oneios/services.d/sapd.conf".into(), 0o644, b"arg=/private/var/oneios/sapd/sapd-ios\n".to_vec()));
    files.push(("oneios/enabled/sapd".into(), 0o644, Vec::new()));
    let manager = signed_macho("org.oneios.test.oneios-init", MH_EXECUTE, true, b"oneios-init").0;
    files.push((addon::SERVICE_MANAGER.into(), 0o755, manager));
    files.push(("oneios/sapd/sapd-ios".into(), 0o755, b"sapd-ios binary".to_vec()));
    for name in oneios_sapd::ASSET_NAMES {
        files.push((
            format!("oneios/sapd/{}/{name}", oneios_sapd::SAPD_ASSETS_DIR),
            0o644,
            format!("{name} asset bytes").into_bytes(),
        ));
    }
    files
}

/// The CDHashes of `files`, as owner-trust.json lists them.
fn hashes_of(files: &[AddonFile]) -> Vec<String> {
    addon::cdhashes(files).lines().filter_map(|l| l.split_ascii_whitespace().next()).map(str::to_string).collect()
}

fn write_trust(root: &Path, hashes: &[String]) {
    let dir = root.join("image/overlay/userland");
    std::fs::create_dir_all(&dir).unwrap();
    let list = hashes.iter().map(|h| format!("\"{h}\"")).collect::<Vec<_>>().join(", ");
    std::fs::write(dir.join("owner-trust.json"), format!("{{\"cdhashes\": [{list}], \"files\": [], \"schema\": 1}}\n"))
        .unwrap();
}

/// A stage with the image set's kernel (naming the four boot args), its manifest (one corefp entry, staged) and its
/// own sidecar; `trust` lists the CDHashes owner-trust.json has.
fn image_stage(name: &str, files: &[AddonFile], trust: &[String]) -> PathBuf {
    let root = tmp(name);
    let image = root.join("image");
    std::fs::create_dir_all(&image).unwrap();
    let kernel: Vec<u8> = KERNEL_ARGS.iter().flat_map(|(_, arg)| arg.as_bytes().to_vec()).collect();
    std::fs::write(image.join("kernel.kc"), &kernel).unwrap();
    std::fs::write(image.join("kernel.kc.gpuaddon"), addon::pack(files).unwrap()).unwrap();
    let kit = image.join("overlay/userland/corefp/lib/arm64-v8a");
    std::fs::create_dir_all(&kit).unwrap();
    std::fs::write(kit.join("libCoreFP.so"), b"an Android ELF").unwrap();
    std::fs::write(
        image.join("manifest.json"),
        "{\"name\": \"oneios-image\", \"format\": 1, \"build\": \"24A446\", \"device\": \"iPhone18,2\", \"files\": [\
         {\"path\": \"kernel.kc\", \"size\": 1, \"sha256\": \"0\"}, \
         {\"path\": \"overlay/userland/corefp/lib/arm64-v8a/libCoreFP.so\", \"size\": 14, \"sha256\": \"0\", \"role\": \"overlay\"}]}\n",
    )
    .unwrap();
    write_trust(&root, trust);
    root
}

fn state_of(items: &[Item], id: &str) -> State {
    items.iter().find(|i| i.id == id).unwrap_or_else(|| panic!("no item {id}")).state
}

fn detail_of(items: &[Item], id: &str) -> String {
    items.iter().find(|i| i.id == id).unwrap_or_else(|| panic!("no item {id}")).detail.clone()
}

/// One `xnuhost.conf` of a staged set, by its path under the stage.
fn conf(root: &Path, rel: &str, text: &str) {
    let path = root.join(rel);
    std::fs::create_dir_all(path.parent().unwrap()).unwrap();
    std::fs::write(path, text).unwrap();
}

/// A stage with nothing in it: the kernel and the add-on are missing, everything that needs one of them is unknown,
/// and nothing disables a piece.
#[test]
fn a_stage_with_nothing() {
    let root = tmp("nothing");
    let items = scan(&root).unwrap();
    let states: Vec<(&str, State)> = items.iter().map(|i| (i.id, i.state)).collect();
    assert_eq!(
        states,
        vec![
            ("kernel", State::Missing),
            ("kernel-fairplay", State::Unknown),
            ("kernel-service-addon", State::Unknown),
            ("kernel-sapd-inject", State::Unknown),
            ("kernel-appleid-compat", State::Unknown),
            ("addon", State::Missing),
            ("shim-appleid", State::Unknown),
            ("shim-activation", State::Unknown),
            ("shim-location", State::Unknown),
            ("shim-fairplay", State::Unknown),
            ("sapd-service", State::Unknown),
            ("sapd-mescal", State::Unknown),
            ("sapd-assets", State::Unknown),
            ("corefp-kit", State::Unknown),
            ("conf", State::Applied),
            ("boot", State::Unknown),
        ]
    );
    assert!(detail_of(&items, "kernel").contains("image/kernel.kc"), "the detail names what is absent");
    assert_eq!(lines(&items).last().unwrap(), "@@PATCHES done: 16 items, 1 applied, 2 missing, 13 unknown");
    let _ = std::fs::remove_dir_all(&root);
}

/// The image set's own sidecar with every member and every CDHash trusted: every piece applied but the boot, which
/// has no session log to read.
#[test]
fn a_stage_with_an_image_sidecar_addon() {
    let files = full_files();
    let root = image_stage("image", &files, &hashes_of(&files));
    let items = scan(&root).unwrap();
    for id in &IDS[..15] {
        assert_eq!(state_of(&items, id), State::Applied, "{id}: {}", detail_of(&items, id));
    }
    assert_eq!(state_of(&items, "boot"), State::Unknown);
    let addon = detail_of(&items, "addon");
    assert!(addon.starts_with("image/kernel.kc.gpuaddon, "), "{addon}");
    assert!(
        addon.contains(&format!("{} bytes", std::fs::metadata(root.join("image/kernel.kc.gpuaddon")).unwrap().len()))
    );
    assert!(detail_of(&items, "sapd-service").contains("four sapd service files"));
    assert!(detail_of(&items, "sapd-mescal").contains("addons/libhakios-store.dylib"));
    assert!(detail_of(&items, "sapd-assets").contains("four Apple asset files"));
    assert_eq!(lines(&items).last().unwrap(), "@@PATCHES done: 16 items, 15 applied, 0 missing, 1 unknown");
    let _ = std::fs::remove_dir_all(&root);
}

/// Only the staged runtime's add-on: it is in play with its own CDHash list, and the shims are applied by being
/// members (the image set's owner trust has nothing to say about the runtime's add-on).
#[test]
fn a_stage_with_only_the_runtime_addon() {
    let files = full_files();
    let root = tmp("runtime");
    let dir = root.join("runtime/kernel");
    std::fs::create_dir_all(&dir).unwrap();
    std::fs::write(dir.join("gpuaddon"), addon::pack(&files).unwrap()).unwrap();
    std::fs::write(dir.join("gpuaddon.cdhashes"), addon::cdhashes(&files)).unwrap();
    let items = scan(&root).unwrap();
    let addon = detail_of(&items, "addon");
    assert_eq!(state_of(&items, "addon"), State::Applied, "{addon}");
    assert!(addon.starts_with("runtime/kernel/gpuaddon, "), "{addon}");
    for id in [
        "shim-appleid",
        "shim-activation",
        "shim-location",
        "shim-fairplay",
        "sapd-service",
        "sapd-mescal",
        "sapd-assets",
    ] {
        assert_eq!(state_of(&items, id), State::Applied, "{id}: {}", detail_of(&items, id));
    }
    assert!(detail_of(&items, "shim-appleid").contains("the runtime's own CDHash list"));
    assert_eq!(state_of(&items, "kernel"), State::Missing);
    assert_eq!(state_of(&items, "corefp-kit"), State::Unknown);
    // the runtime's add-on without its CDHash list is refused by xnuhost: no add-on is in play
    std::fs::remove_file(dir.join("gpuaddon.cdhashes")).unwrap();
    let items = scan(&root).unwrap();
    assert_eq!(state_of(&items, "addon"), State::Missing);
    assert!(detail_of(&items, "addon").contains(".cdhashes"));
    assert_eq!(state_of(&items, "shim-appleid"), State::Unknown);
    let _ = std::fs::remove_dir_all(&root);
}

/// The runtime's add-on for another build than the image set's is left out (xnuhost's `oneios-target` rule).
#[test]
fn a_runtime_addon_for_another_build_is_not_in_play() {
    let mut files = full_files();
    files.push(("addons/OneiOSRadeonMetal.bundle/oneios-target".into(), 0o644, b"iPhone10,3 20F66\n".to_vec()));
    let root = tmp("other-build");
    let dir = root.join("runtime/kernel");
    std::fs::create_dir_all(&dir).unwrap();
    std::fs::create_dir_all(root.join("image")).unwrap();
    std::fs::write(root.join("image/manifest.json"), "{\"build\": \"24A446\", \"files\": []}\n").unwrap();
    std::fs::write(dir.join("gpuaddon"), addon::pack(&files).unwrap()).unwrap();
    std::fs::write(dir.join("gpuaddon.cdhashes"), addon::cdhashes(&files)).unwrap();
    let items = scan(&root).unwrap();
    assert_eq!(state_of(&items, "addon"), State::Missing);
    assert!(detail_of(&items, "addon").contains("20F66"), "{}", detail_of(&items, "addon"));
    assert_eq!(state_of(&items, "sapd-service"), State::Unknown);
    // the same add-on in the image set's own build folder is taken for that build
    std::fs::create_dir_all(dir.join("24A446")).unwrap();
    std::fs::write(dir.join("24A446/gpuaddon"), addon::pack(&full_files()).unwrap()).unwrap();
    std::fs::write(dir.join("24A446/gpuaddon.cdhashes"), addon::cdhashes(&full_files())).unwrap();
    let items = scan(&root).unwrap();
    assert!(
        detail_of(&items, "addon").starts_with("runtime/kernel/24A446/gpuaddon, "),
        "{}",
        detail_of(&items, "addon")
    );
    let _ = std::fs::remove_dir_all(&root);
}

/// A shim that is a member of the image sidecar but whose CDHash owner-trust.json does not list is not applied.
#[test]
fn a_member_whose_cdhash_is_not_trusted() {
    let files = full_files();
    let appleid = oneios_tweaks::macho::describe(&files[0].2).unwrap()[0].cdhash.clone();
    let mut trust = hashes_of(&files);
    trust.retain(|h| *h != appleid);
    let root = image_stage("untrusted", &files, &trust);
    let items = scan(&root).unwrap();
    assert_eq!(state_of(&items, "shim-appleid"), State::Missing);
    let detail = detail_of(&items, "shim-appleid");
    assert!(detail.contains("image/kernel.kc.gpuaddon") && detail.contains("owner-trust.json"), "{detail}");
    assert!(detail.contains(&appleid), "{detail}");
    for id in ["shim-activation", "shim-location", "shim-fairplay"] {
        assert_eq!(state_of(&items, id), State::Applied, "{id}");
    }
    // without any owner-trust.json at all nothing of the sidecar's code is trusted
    std::fs::remove_file(root.join("image/overlay/userland/owner-trust.json")).unwrap();
    let items = scan(&root).unwrap();
    assert_eq!(state_of(&items, "shim-location"), State::Missing);
    assert!(detail_of(&items, "shim-location").contains("owner-trust.json is not there"));
    let _ = std::fs::remove_dir_all(&root);
}

/// A kill-switch in the session config (a boot-arg word of boot-args-add= or boot-args=) turns its piece off.
#[test]
fn a_kill_switch_in_the_config() {
    let root = tmp("conf");
    std::fs::create_dir_all(root.join("config")).unwrap();
    std::fs::write(
        root.join("config/xnuhost.conf"),
        "# the session config\nboot-args-add=oneios-ubt=akd oneios-fairplay=0\n",
    )
    .unwrap();
    let items = scan(&root).unwrap();
    assert_eq!(state_of(&items, "conf"), State::Missing);
    let detail = detail_of(&items, "conf");
    assert!(detail.contains("oneios-fairplay=0") && detail.contains("config/xnuhost.conf"), "{detail}");
    // a boot-arg switch written as a key of its own is ignored by xnuhost: not a kill-switch
    std::fs::write(root.join("config/xnuhost.conf"), "oneios-fairplay=0\n").unwrap();
    let items = scan(&root).unwrap();
    assert_eq!(state_of(&items, "conf"), State::Applied);
    // the image set's legacy conf, when the session config names no boot arguments
    std::fs::remove_file(root.join("config/xnuhost.conf")).unwrap();
    std::fs::create_dir_all(root.join("image/overlay/userland")).unwrap();
    std::fs::write(root.join("image/overlay/userland/xnuhost.conf"), "boot-args=oneios-appleid-compat=0\n").unwrap();
    let items = scan(&root).unwrap();
    assert_eq!(state_of(&items, "conf"), State::Missing);
    assert!(detail_of(&items, "conf").contains("oneios-appleid-compat=0"), "{}", detail_of(&items, "conf"));
    assert!(detail_of(&items, "conf").contains("image/overlay/userland/xnuhost.conf"));
    // the session config wins over the legacy one
    std::fs::create_dir_all(root.join("config")).unwrap();
    std::fs::write(root.join("config/xnuhost.conf"), "boot-args=oneios-appleid-compat=1\n").unwrap();
    let items = scan(&root).unwrap();
    assert_eq!(state_of(&items, "conf"), State::Applied);
    let _ = std::fs::remove_dir_all(&root);
}

/// A kill-switch in the image set's own `image/xnuhost.conf`, which xnuhost reads as well, is reported with its file.
#[test]
fn a_kill_switch_in_the_image_sets_own_conf() {
    let root = tmp("image-conf");
    conf(&root, "image/xnuhost.conf", "# the image set's own\nboot-args-add=oneios-fairplay=0\n");
    let items = scan(&root).unwrap();
    assert_eq!(state_of(&items, "conf"), State::Missing);
    assert_eq!(detail_of(&items, "conf"), "kill-switch: oneios-fairplay=0 in image/xnuhost.conf");
    // the other three are not named
    for other in ["oneios-service-addon", "oneios-sapd-inject", "oneios-appleid-compat"] {
        assert!(!detail_of(&items, "conf").contains(other), "{}", detail_of(&items, "conf"));
    }
    let _ = std::fs::remove_dir_all(&root);
}

/// Kill-switches in two files at once: xnuhost's order (`image/xnuhost.conf`, the legacy overlay conf, then the
/// session config, a later file's line replacing an earlier one's), its boot-args over boot-args-add rule, and the
/// file each kill-switch comes from.
#[test]
fn kill_switches_of_two_files_follow_xnuhosts_order() {
    let root = tmp("two-confs");
    // two files, two switches: each named with the file it comes from
    conf(&root, "image/xnuhost.conf", "boot-args=oneios-fairplay=0\n");
    conf(&root, "config/xnuhost.conf", "boot-args-add=oneios-service-addon=0\n");
    let items = scan(&root).unwrap();
    assert_eq!(state_of(&items, "conf"), State::Missing);
    assert_eq!(
        detail_of(&items, "conf"),
        "kill-switch: oneios-fairplay=0 in image/xnuhost.conf, oneios-service-addon=0 in config/xnuhost.conf"
    );
    // the same switch in both: the session config's boot-args line replaces the set's own
    conf(&root, "config/xnuhost.conf", "boot-args=oneios-fairplay=1\n");
    let items = scan(&root).unwrap();
    assert_eq!(state_of(&items, "conf"), State::Applied);
    assert!(detail_of(&items, "conf").contains("2 xnuhost.conf file(s)"), "{}", detail_of(&items, "conf"));
    // boot-args wins over boot-args-add, whichever file each is in
    conf(&root, "image/xnuhost.conf", "boot-args-add=oneios-fairplay=0\n");
    conf(&root, "config/xnuhost.conf", "boot-args=oneios-fairplay=1\n");
    assert_eq!(state_of(&scan(&root).unwrap(), "conf"), State::Applied);
    // of a word given twice, the last one of boot-args counts and the first one of boot-args-add
    conf(&root, "image/xnuhost.conf", "boot-args-add=oneios-sapd-inject=0 oneios-sapd-inject=1\n");
    conf(&root, "config/xnuhost.conf", "boot-args=oneios-appleid-compat=0 oneios-appleid-compat=1\n");
    let items = scan(&root).unwrap();
    assert_eq!(state_of(&items, "conf"), State::Missing);
    assert_eq!(detail_of(&items, "conf"), "kill-switch: oneios-sapd-inject=0 in image/xnuhost.conf");
    // the legacy conf is read between them: its boot-args line replaces the set's own
    conf(&root, "image/xnuhost.conf", "boot-args=oneios-fairplay=0\n");
    conf(&root, "image/overlay/userland/xnuhost.conf", "boot-args=oneios-service-addon=0\n");
    conf(&root, "config/xnuhost.conf", "boot-args-add=oneios-sapd-inject=0\n");
    let items = scan(&root).unwrap();
    assert_eq!(state_of(&items, "conf"), State::Missing);
    assert_eq!(
        detail_of(&items, "conf"),
        "kill-switch: oneios-service-addon=0 in image/overlay/userland/xnuhost.conf, oneios-sapd-inject=0 in \
         config/xnuhost.conf"
    );
    let _ = std::fs::remove_dir_all(&root);
}

/// The boot's evidence: the newest session log's `oneios-fairplay:`, `oneios-service-addon:` and
/// `OneiOS sapd-inject:` lines.
#[test]
fn the_boot_evidence_of_the_newest_session_log() {
    let root = tmp("boot");
    let session = root.join("session");
    std::fs::create_dir_all(&session).unwrap();
    std::fs::write(session.join("xnuhost.log"), "kernel: 24A446\noneios-service-addon: 4 service files\n").unwrap();
    let items = scan(&root).unwrap();
    assert_eq!(state_of(&items, "boot"), State::Missing);
    assert!(detail_of(&items, "boot").contains("service-addon"), "{}", detail_of(&items, "boot"));
    std::fs::write(session.join("xnuhost.log"), "oneios-fairplay: FairPlayIOKit started in software\n").unwrap();
    let items = scan(&root).unwrap();
    assert_eq!(state_of(&items, "boot"), State::Applied);
    assert!(detail_of(&items, "boot").contains("session/xnuhost.log"));
    assert!(detail_of(&items, "boot").contains("fairplay"));
    // a log without any of the three lines
    std::fs::write(session.join("xnuhost.log"), "kernel: 24A446\nlaunchd: started\n").unwrap();
    let items = scan(&root).unwrap();
    assert_eq!(state_of(&items, "boot"), State::Missing);
    assert!(detail_of(&items, "boot").contains("none of the three lines"));
    let _ = std::fs::remove_dir_all(&root);
}

/// The app's interface: the ids in their order, the states, one line each, then the summary.
#[test]
fn the_output_lines_are_the_apps_format() {
    let files = full_files();
    let root = image_stage("format", &files, &hashes_of(&files));
    let out = lines(&scan(&root).unwrap());
    assert_eq!(out.len(), IDS.len() + 1);
    for (line, id) in out.iter().zip(IDS) {
        let words: Vec<&str> = line.split(' ').collect();
        assert!(words.len() >= 3, "{line}");
        assert_eq!((words[0], words[1]), ("@@PATCH", id), "{line}");
        assert!(matches!(words[2], "applied" | "missing" | "unknown"), "{line}");
        if id != "boot" {
            assert_eq!(words[2], "applied", "{line}");
        }
    }
    assert_eq!(out[IDS.len()], "@@PATCHES done: 16 items, 15 applied, 0 missing, 1 unknown");
    // every state word is one of the three, and a detail never breaks the line or starts a new tag
    let made = vec![
        Item::new("kernel", State::Missing, "a\nb @@PATCH fake"),
        Item::new("addon", State::Unknown, ""),
        Item::new("conf", State::Applied, "x".repeat(400)),
    ];
    let out = lines(&made);
    assert_eq!(out[0], "@@PATCH kernel missing a b @ @PATCH fake");
    assert_eq!(out[1], "@@PATCH addon unknown");
    assert!(made[2].detail.len() <= 200 && out[2].len() <= 230, "{}", out[2]);
    assert_eq!(out[3], "@@PATCHES done: 3 items, 1 applied, 1 missing, 1 unknown");
    for line in &out {
        assert!(!line.contains('\n') && !line.contains('\r'));
    }
    let _ = std::fs::remove_dir_all(&root);
}

/// A wrong command line is exit 3, a stage that cannot be read is exit 1.
#[test]
fn usage_and_an_unreadable_stage() {
    assert_eq!(patches_cmd(&["--nope".to_string()]), 3);
    assert_eq!(patches_cmd(&["--stage".to_string()]), 3);
    assert_eq!(patches_cmd(&["--stage=".to_string()]), 3);
    let root = tmp("unreadable");
    let file = root.join("not-a-folder");
    std::fs::write(&file, b"x").unwrap();
    assert!(scan(&file).is_err());
    assert_eq!(patches_cmd(&["--stage".to_string(), file.to_string_lossy().into_owned()]), 1);
    assert_eq!(patches_cmd(&["--stage".to_string(), root.to_string_lossy().into_owned()]), 0);
    assert_eq!(patches_cmd(&[format!("--stage={}", root.display())]), 0);
    let _ = std::fs::remove_dir_all(&root);
}
