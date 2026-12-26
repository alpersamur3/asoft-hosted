use super::*;

/// A minimal signed arm64e Mach-O for addon validation and CDHash tests.
fn signed_manager() -> Vec<u8> {
    let payload = b"oneios-init test code";
    let ident = b"org.oneios.test.oneios-init\0";
    let hash_offset = 44 + ident.len() as u32;
    let code_hash = [0u8; 32]; // describe reads the directory's CDHash; it does not verify this test payload hash.
    let mut fields = Vec::new();
    for value in [0x20400u32, 0x2, hash_offset, 44, 0, 1, payload.len() as u32] {
        fields.extend_from_slice(&value.to_be_bytes());
    }
    fields.extend_from_slice(&[32, 2, 0, 12]);
    fields.extend_from_slice(&0u32.to_be_bytes());
    let mut directory = Vec::new();
    directory.extend_from_slice(&0xFADE0C02u32.to_be_bytes());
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
    let mut data = Vec::new();
    for value in [0xFEEDFACFu32, 0x0100000C, 0x80000002, 2, 2, commands_size, 0, 0] {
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

fn materials(name: &str) -> PathBuf {
    let dir = std::env::temp_dir().join(format!("oneios-sapd-{name}-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    let assets = dir.join(SAPD_ASSETS_DIR);
    std::fs::create_dir_all(&assets).unwrap();
    std::fs::create_dir_all(dir.join("lib")).unwrap();
    std::fs::write(dir.join(SAPD_DAEMON), signed_manager()).unwrap();
    std::fs::write(dir.join("oneios-init"), signed_manager()).unwrap();
    for asset in ASSET_NAMES {
        std::fs::write(assets.join(asset), format!("asset {asset}")).unwrap();
    }
    for dylib in [MESCAL_DYLIB, STORE_DYLIB, FAIRPLAY_DYLIB, APPLEID_DYLIB, ACTIVATION_DYLIB, LOCATION_DYLIB] {
        std::fs::write(dir.join(dylib), signed_manager()).unwrap();
    }
    dir
}

#[test]
fn phone_kit_preflight_rejects_missing_host_only_and_unsigned_components() {
    let dir = materials("preflight");
    for dylib in [MESCAL_DYLIB, STORE_DYLIB, FAIRPLAY_DYLIB, APPLEID_DYLIB, ACTIVATION_DYLIB, LOCATION_DYLIB] {
        std::fs::write(dir.join(dylib), signed_manager()).unwrap();
    }
    verify_materials(&dir).unwrap();
    std::fs::remove_file(dir.join(SAPD_DAEMON)).unwrap();
    std::fs::write(dir.join("sapd-host"), b"host executable").unwrap();
    assert!(verify_materials(&dir).unwrap_err().to_string().contains(SAPD_DAEMON));
    std::fs::write(dir.join(SAPD_DAEMON), signed_manager()).unwrap();
    std::fs::write(dir.join(FAIRPLAY_DYLIB), b"unsigned file").unwrap();
    assert!(verify_materials(&dir).unwrap_err().to_string().contains(FAIRPLAY_DYLIB));
    std::fs::write(dir.join(FAIRPLAY_DYLIB), signed_manager()).unwrap();
    std::fs::remove_file(dir.join(SAPD_ASSETS_DIR).join(ASSET_NAMES[0])).unwrap();
    assert!(verify_materials(&dir).unwrap_err().to_string().contains(ASSET_NAMES[0]));
    std::fs::remove_dir_all(dir).unwrap();
}

#[test]
fn addon_is_enabled_by_default_and_disable_leaves_payload() {
    let dir = materials("default");
    let manager = dir.join("oneios-init");
    let files = service_addon_files(&dir, Some(&manager), Some("A=1; B=two"), true, None).unwrap();
    let blob = boot_addon::pack(&files).unwrap();
    let read = boot_addon::read(&blob).unwrap();
    assert!(read.iter().any(|(n, _, _)| n == "oneios/enabled/sapd"));
    assert!(read.iter().any(|(n, _, d)| n == "oneios/sapd/store.conf" && d == b"A=1\nB=two\n"));
    assert!(read.iter().any(|(n, m, _)| n == "oneios/sapd/sapd-ios" && *m == 0o755));
    assert!(read.iter().any(|(n, m, _)| n == boot_addon::SERVICE_MANAGER && *m == 0o755));
    assert!(read.iter().all(|(n, _, _)| !n.starts_with("System/") && !n.contains("launchd.plist")));

    let disabled = service_addon_files(&dir, Some(&manager), None, false, Some(&blob)).unwrap();
    assert!(!disabled.iter().any(|(n, _, _)| n == "oneios/enabled/sapd"));
    assert!(disabled.iter().any(|(n, _, _)| n == "oneios/services.d/sapd.conf"));
    assert!(disabled.iter().any(|(n, _, _)| n == "oneios/sapd/sapd-ios"));
    std::fs::remove_dir_all(dir).unwrap();
}

#[test]
fn merging_replaces_only_sapd_and_keeps_gpu_camera_and_other_services() {
    let dir = materials("merge");
    let old = boot_addon::pack(&[
        ("addons/NativeAdrenoMetal.publish".into(), 0o644, b"1\n".to_vec()),
        ("camera/MediaCapture/H9ISP.mediacapture".into(), 0o644, b"camera".to_vec()),
        ("oneios/services.d/other.conf".into(), 0o644, b"arg=/private/var/oneios/bin/other\n".to_vec()),
        ("oneios/enabled/other".into(), 0o644, Vec::new()),
        (boot_addon::SERVICE_MANAGER.into(), 0o755, signed_manager()),
        ("oneios/enabled/sapd".into(), 0o644, Vec::new()),
        ("oneios/sapd/old".into(), 0o644, b"old".to_vec()),
    ])
    .unwrap();
    let files = service_addon_files(&dir, Some(&dir.join("oneios-init")), None, false, Some(&old)).unwrap();
    let names: Vec<&str> = files.iter().map(|(n, _, _)| n.as_str()).collect();
    for kept in [
        "addons/NativeAdrenoMetal.publish",
        "camera/MediaCapture/H9ISP.mediacapture",
        "oneios/services.d/other.conf",
        "oneios/enabled/other",
    ] {
        assert!(names.contains(&kept), "lost {kept}");
    }
    assert!(!names.contains(&"oneios/sapd/old"));
    assert!(!names.contains(&"oneios/enabled/sapd"));
    assert!(names.contains(&"oneios/sapd/sapd-ios"));
    assert_eq!(names.iter().filter(|name| **name == boot_addon::SERVICE_MANAGER).count(), 1);
    boot_addon::pack(&files).unwrap();
    std::fs::remove_dir_all(dir).unwrap();
}

#[test]
fn manager_less_store_gets_manager_sapd_and_manager_trust() {
    let dir = materials("manager-less");
    let output = dir.join("sapd.gpuaddon");
    let files = service_addon_files(&dir, Some(&dir.join("oneios-init")), None, true, None).unwrap();
    let (_, hashes) = boot_addon::write(&output, &files).unwrap();
    assert!(files.iter().any(|(n, m, _)| n == boot_addon::SERVICE_MANAGER && *m == 0o755));
    assert!(files.iter().any(|(n, _, _)| n == "oneios/enabled/sapd"));
    let manager = signed_manager();
    let hash = oneios_tweaks::macho::describe(&manager).unwrap()[0].cdhash.clone();
    assert!(hashes.contains(&format!("{hash} {}\n", boot_addon::SERVICE_MANAGER)), "{hashes}");
    assert!(std::fs::read(format!("{}.cdhashes", output.display()))
        .unwrap()
        .windows(hash.len())
        .any(|w| w == hash.as_bytes()));
    std::fs::remove_dir_all(dir).unwrap();
}

#[test]
fn existing_addon_manager_is_preserved_without_a_replacement() {
    let dir = materials("manager-kept");
    let manager = signed_manager();
    let old = boot_addon::pack(&[
        (boot_addon::SERVICE_MANAGER.into(), 0o755, manager.clone()),
        ("addons/NativeAdrenoMetal.publish".into(), 0o644, b"1\n".to_vec()),
    ])
    .unwrap();
    let files = service_addon_files(&dir, None, None, true, Some(&old)).unwrap();
    let managers: Vec<_> = files.iter().filter(|(n, _, _)| n == boot_addon::SERVICE_MANAGER).collect();
    assert_eq!(managers.len(), 1);
    assert_eq!(managers[0].2, manager);
    assert!(files.iter().any(|(n, _, _)| n == "addons/NativeAdrenoMetal.publish"));
    std::fs::remove_dir_all(dir).unwrap();
}

#[test]
fn missing_manager_fails_clearly_and_default_is_discovered() {
    let dir = materials("manager-missing");
    let output = dir.join("sapd.gpuaddon");
    let missing = dir.join("missing/oneios-init");
    let args = vec![
        "--sapd-dir".to_string(),
        dir.to_string_lossy().into_owned(),
        "--no-launchd".to_string(),
        "--addon".to_string(),
        output.to_string_lossy().into_owned(),
        "--service-manager".to_string(),
        missing.to_string_lossy().into_owned(),
    ];
    let opts = parse(&args).unwrap();
    let error = run(&opts).unwrap_err().to_string();
    assert!(error.contains("service manager") && error.contains("is missing"), "{error}");
    assert!(error.contains("--no-service-manager"), "{error}");
    assert!(!output.exists());
    let defaults = parse(&[]).unwrap();
    assert_eq!(defaults.service_manager.as_deref(), Some(Path::new(DEFAULT_SERVICE_MANAGER)));
    std::fs::remove_dir_all(dir).unwrap();
}

#[test]
fn migration_never_edits_the_launchd_cache() {
    let dir = materials("sealed");
    let cache = dir.join("os/System/Library/xpc/launchd.plist");
    std::fs::create_dir_all(cache.parent().unwrap()).unwrap();
    std::fs::write(&cache, b"sealed cache bytes").unwrap();
    let output = dir.join("sapd.gpuaddon");
    let args = vec![
        "image".to_string(),
        "sapd-patch".to_string(),
        "--sapd-dir".to_string(),
        dir.to_string_lossy().into_owned(),
        "--os-root".to_string(),
        dir.join("os").to_string_lossy().into_owned(),
        "--addon".to_string(),
        output.to_string_lossy().into_owned(),
    ];
    let opts = parse(&args).unwrap();
    let error = run(&opts).unwrap_err().to_string();
    assert!(error.contains("never edits Apple's launchd cache"), "{error}");
    assert_eq!(std::fs::read(&cache).unwrap(), b"sealed cache bytes");
    assert!(!output.exists());
    std::fs::remove_dir_all(dir).unwrap();
}

#[test]
fn seed_tree_disable_removes_only_sapds_marker() {
    let dir = materials("tree");
    let tree = dir.join("tree");
    stage_seed_tree(&tree, &dir, None, true).unwrap();
    assert!(tree.join("oneios/enabled/sapd").exists());
    stage_seed_tree(&tree, &dir, None, false).unwrap();
    assert!(!tree.join("oneios/enabled/sapd").exists());
    assert!(tree.join("oneios/services.d/sapd.conf").is_file());
    let files = boot_addon::service_tree_files(&tree).unwrap();
    assert!(files.iter().all(|(n, _, _)| n != "oneios/enabled/sapd"));
    std::fs::remove_dir_all(dir).unwrap();
}

/// The kernel exec-time hook (hosted patch 0124) adds DYLD_INSERT_LIBRARIES for exactly the daemons in
/// DEFAULT_PROCS, by their executable leaf name. Keep the two lists from drifting: every DEFAULT_PROCS
/// entry's leaf (the label's last dotted component, e.g. `com.apple.weatherd` -> `weatherd`) must be in
/// the patch, and the patch must inject the same Mescal dylib path and stay gated/opt-out.
#[test]
fn kernel_dyld_inject_patch_covers_every_default_proc() {
    let root = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("../../../..");
    let patch = root.join("kernel/patches/oneios-hosted/0124-sapd-dyld-inject.patch");
    let text = std::fs::read_to_string(&patch).expect("read 0124-sapd-dyld-inject.patch");
    for proc in DEFAULT_PROCS {
        let leaf = proc.rsplit('.').next().unwrap();
        assert!(
            text.contains(&format!("\"{leaf}\"")),
            "patch 0124 is missing the sapd daemon leaf {leaf:?} (from DEFAULT_PROCS entry {proc:?})"
        );
    }
    for leaf in ["AppStore", "Weather", "WeatherWidget", "Music", "fairplayd.H2"] {
        assert!(text.contains(&format!("\"{leaf}\"")), "patch 0124 is missing {leaf:?}");
    }
    assert!(
        text.contains(&format!("DYLD_INSERT_LIBRARIES={MESCAL_GUEST_PATH}")),
        "patch 0124 must inject the Mescal hook dylib from /System/Library/Extensions/"
    );
    assert!(
        text.contains(&format!("DYLD_INSERT_LIBRARIES={FAIRPLAY_GUEST_PATH}")),
        "patch 0124 must inject the FairPlay fast-fail stub dylib from /System/Library/Extensions/"
    );
    assert!(text.contains("\"oneios-sapd-inject\""), "patch 0124 must keep the opt-out boot-arg");
    assert!(text.contains("/private/var/oneios/enabled/sapd"), "patch 0124 must gate on the sapd enabled marker");
}

#[test]
fn service_addon_stages_dylibs_in_extensions_namespace_and_replaces_on_merge() {
    let dir = materials("ext-dylibs");
    std::fs::create_dir_all(dir.join("lib")).unwrap();
    std::fs::write(dir.join(MESCAL_DYLIB), b"mescal-v1").unwrap();
    std::fs::write(dir.join(FAIRPLAY_DYLIB), b"fairplay-v1").unwrap();
    let files = service_addon_files(&dir, None, None, true, None).unwrap();
    assert!(files.iter().any(|(n, m, d)| n == MESCAL_ADDON_PATH && *m == 0o755 && d == b"mescal-v1"));
    assert!(files.iter().any(|(n, m, d)| n == FAIRPLAY_ADDON_PATH && *m == 0o755 && d == b"fairplay-v1"));

    let existing = boot_addon::pack(&files).unwrap();
    std::fs::write(dir.join(MESCAL_DYLIB), b"mescal-v2").unwrap();
    std::fs::write(dir.join(FAIRPLAY_DYLIB), b"fairplay-v2").unwrap();
    let merged = service_addon_files(&dir, None, None, true, Some(&existing)).unwrap();
    assert_eq!(merged.iter().filter(|(n, _, _)| n == MESCAL_ADDON_PATH).count(), 1);
    assert_eq!(merged.iter().filter(|(n, _, _)| n == FAIRPLAY_ADDON_PATH).count(), 1);
    assert!(merged.iter().any(|(n, _, d)| n == MESCAL_ADDON_PATH && d == b"mescal-v2"));
    assert!(merged.iter().any(|(n, _, d)| n == FAIRPLAY_ADDON_PATH && d == b"fairplay-v2"));
    assert!(
        merged
            .iter()
            .any(|(n, _, d)| n == "oneios/services.d/sapd.conf" && String::from_utf8_lossy(d).contains("bootstrap=1")),
        "sapd.conf must wait for TASK_BOOTSTRAP_PORT so DNS works reliably"
    );
    std::fs::remove_dir_all(dir).unwrap();
}

#[test]
fn oslog_service_requires_bootstrap_port_and_stages_beside_init() {
    let dir = materials("oslog-stage");
    let helper = signed_manager();
    std::fs::write(dir.join("oneios-oslog"), &helper).unwrap();
    let files = service_addon_files(&dir, Some(&dir.join("oneios-init")), None, true, None).unwrap();
    assert!(files.iter().any(|(n, m, _)| n == "oneios/bin/oneios-oslog" && *m == 0o755));
    assert!(files.iter().any(|(n, _, _)| n == "oneios/enabled/oslog"));
    let conf = files
        .iter()
        .find(|(n, _, _)| n == "oneios/services.d/oslog.conf")
        .map(|(_, _, d)| String::from_utf8_lossy(d).into_owned())
        .expect("oslog.conf staged");
    assert!(conf.contains("bootstrap=1"), "oslog.conf must wait for TASK_BOOTSTRAP_PORT: {conf}");
    std::fs::remove_dir_all(dir).unwrap();
}

#[test]
fn compat_dylibs_stage_in_addon_extensions_and_seed_tree_and_replace_on_merge() {
    let dir = materials("compat-dylibs");
    std::fs::write(dir.join(APPLEID_DYLIB), b"appleid-v1").unwrap();
    std::fs::write(dir.join(ACTIVATION_DYLIB), b"activation-v1").unwrap();
    std::fs::write(dir.join(LOCATION_DYLIB), b"location-v1").unwrap();

    // Addon staging places all three compat dylibs under both oneios/sapd/lib/ and addons/.
    let files = service_addon_files(&dir, None, None, true, None).unwrap();
    for (addon_path, seed_path, payload) in [
        (APPLEID_ADDON_PATH, "oneios/sapd/lib/liboneios-appleid.dylib", b"appleid-v1".as_slice()),
        (ACTIVATION_ADDON_PATH, "oneios/sapd/lib/liboneios-activation.dylib", b"activation-v1".as_slice()),
        (LOCATION_ADDON_PATH, "oneios/sapd/lib/liboneios-location.dylib", b"location-v1".as_slice()),
    ] {
        assert!(
            files.iter().any(|(n, m, d)| n == addon_path && *m == 0o755 && d.as_slice() == payload),
            "missing {addon_path}"
        );
        assert!(
            files.iter().any(|(n, m, d)| n == seed_path && *m == 0o755 && d.as_slice() == payload),
            "missing {seed_path}"
        );
    }

    // Merging replaces prior compat dylibs without duplicating or dropping unrelated entries.
    let mut with_gpu = files;
    with_gpu.push(("addons/NativeAdrenoMetal.publish".into(), 0o644, b"1\n".to_vec()));
    let existing = boot_addon::pack(&with_gpu).unwrap();
    std::fs::write(dir.join(APPLEID_DYLIB), b"appleid-v2").unwrap();
    std::fs::write(dir.join(ACTIVATION_DYLIB), b"activation-v2").unwrap();
    std::fs::write(dir.join(LOCATION_DYLIB), b"location-v2").unwrap();
    let merged = service_addon_files(&dir, None, None, true, Some(&existing)).unwrap();
    for (addon_path, payload) in [
        (APPLEID_ADDON_PATH, b"appleid-v2".as_slice()),
        (ACTIVATION_ADDON_PATH, b"activation-v2".as_slice()),
        (LOCATION_ADDON_PATH, b"location-v2".as_slice()),
    ] {
        assert_eq!(merged.iter().filter(|(n, _, _)| n == addon_path).count(), 1);
        assert!(merged.iter().any(|(n, _, d)| n == addon_path && d.as_slice() == payload));
    }
    assert!(merged.iter().any(|(n, _, _)| n == "addons/NativeAdrenoMetal.publish"));

    // Seed-tree staging copies all three compat dylibs under oneios/sapd/lib/.
    let tree = dir.join("tree");
    stage_seed_tree(&tree, &dir, None, true).unwrap();
    assert_eq!(std::fs::read(tree.join("oneios/sapd/lib/liboneios-appleid.dylib")).unwrap(), b"appleid-v2");
    assert_eq!(std::fs::read(tree.join("oneios/sapd/lib/liboneios-activation.dylib")).unwrap(), b"activation-v2");
    assert_eq!(std::fs::read(tree.join("oneios/sapd/lib/liboneios-location.dylib")).unwrap(), b"location-v2");
    std::fs::remove_dir_all(dir).unwrap();
}

#[test]
fn absinthe_bag_header_has_all_eleven_valid_json_rules() {
    let root = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("../../../..");
    let header = std::fs::read_to_string(root.join("tools/sapd/compat/AbsintheBag.h"))
        .expect("read tools/sapd/compat/AbsintheBag.h");
    assert!(header.contains("SPDX-License-Identifier: BSD-2-Clause-Patent"));
    // Extract C string literal fragments from kOneiOSAbsintheRequestsJson = "..." ...;
    let body = header
        .split("kOneiOSAbsintheRequestsJson =")
        .nth(1)
        .expect("kOneiOSAbsintheRequestsJson definition")
        .split(';')
        .next()
        .expect("closing semicolon");
    let mut json_text = String::new();
    let mut chars = body.chars().peekable();
    while let Some(c) = chars.next() {
        if c == '"' {
            while let Some(sc) = chars.next() {
                if sc == '\\' {
                    if let Some(esc) = chars.next() {
                        match esc {
                            '"' => json_text.push('"'),
                            '\\' => json_text.push('\\'),
                            'n' => json_text.push('\n'),
                            other => {
                                json_text.push('\\');
                                json_text.push(other);
                            }
                        }
                    }
                } else if sc == '"' {
                    break;
                } else {
                    json_text.push(sc);
                }
            }
        }
    }
    let parsed = oneios_common::json::parse(&json_text).expect("AbsintheBag.h JSON must parse cleanly");
    let rules = match parsed {
        oneios_common::json::Value::List(items) => items,
        other => panic!("expected JSON array, got {other:?}"),
    };
    assert_eq!(rules.len(), 11, "expected all 11 upstream absinthe-requests rules");
    for (idx, rule) in rules.iter().enumerate() {
        let oneios_common::json::Value::Dict(map) = rule else {
            panic!("rule {idx} must be a JSON object");
        };
        assert!(map.iter().any(|(k, _)| k == "criteria"), "rule {idx} missing criteria");
        assert!(map.iter().any(|(k, _)| k == "body"), "rule {idx} missing body");
    }
    assert!(json_text.contains("/buyProduct"));
    assert!(json_text.contains("X-Apple-I-Client-Time"));
    assert!(json_text.contains("/v1/owl/signToken"));
    assert!(json_text.contains("/account/reengagement/token/evaluate"));
    assert!(json_text.contains("/adAttribution/reengagement/token/evaluate"));
    assert!(json_text.contains("xp_app_install"));
}

#[test]
fn compat_sources_and_patch_0124_invariants() {
    let root = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("../../../..");
    // Verify BSD-2-Clause-Patent headers and core hooks across all ported compat files.
    let appleid = std::fs::read_to_string(root.join("tools/sapd/compat/OneiOSAppleID.mm")).unwrap();
    let activation = std::fs::read_to_string(root.join("tools/sapd/compat/OneiOSActivation.mm")).unwrap();
    let location = std::fs::read_to_string(root.join("tools/sapd/compat/OneiOSLocation.mm")).unwrap();
    for (name, src) in
        [("OneiOSAppleID.mm", &appleid), ("OneiOSActivation.mm", &activation), ("OneiOSLocation.mm", &location)]
    {
        assert!(
            src.contains("SPDX-License-Identifier: BSD-2-Clause-Patent"),
            "{name} must preserve BSD-2-Clause-Patent"
        );
    }
    assert!(appleid.contains("SecItemAdd") && appleid.contains("SecItemUpdate"));
    assert!(appleid.contains("ACDKeychain") && appleid.contains("ACDKeychainManager"));
    assert!(appleid.contains("ISAMSBagShim") && appleid.contains("absinthe-requests"));
    assert!(appleid.contains("com_apple_driver_FairPlayIOKit") && appleid.contains("AvpFairPlayDriver"));
    assert!(activation.contains("MGCopyAnswer") && activation.contains("should_hactivate"));
    assert!(location.contains("CLMescalSigner") && location.contains("initInSilo:"));

    // Verify 0124 enables oneios-appleid-compat by default (with =0 opt-out) and colon-joined dylib injection.
    let patch = std::fs::read_to_string(root.join("kernel/patches/oneios-hosted/0124-sapd-dyld-inject.patch")).unwrap();
    assert!(patch.contains("TUNABLE(int, oneios_appleid_compat, \"oneios-appleid-compat\", 1)"));
    assert!(patch.contains(&format!("DYLD_INSERT_LIBRARIES={APPLEID_GUEST_PATH}")));
    assert!(patch.contains(&format!("DYLD_INSERT_LIBRARIES={MESCAL_GUEST_PATH}:{APPLEID_GUEST_PATH}")));
    assert!(patch.contains(&format!("DYLD_INSERT_LIBRARIES={ACTIVATION_GUEST_PATH}")));
    assert!(patch.contains(&format!("DYLD_INSERT_LIBRARIES={LOCATION_GUEST_PATH}")));
    for leaf in
        ["akd", "accountsd", "appstored", "itunesstored", "amsaccountsd", "AppStore", "mobileactivationd", "locationd"]
    {
        assert!(patch.contains(&format!("\"{leaf}\"")), "patch 0124 missing compat target {leaf:?}");
    }
}
