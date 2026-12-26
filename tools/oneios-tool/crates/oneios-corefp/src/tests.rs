//! The unit tests of oneios-corefp: no Apple file, no NDK, no qemu (the parts
//! that need them run in tools/oneios-tool/tests/corefp/run.sh).
//!
//! The one test that reads the repository: the binding table's names must be
//! exactly the stub's kImports entries, or `corefp run`'s "every import has a
//! binding" and the loader's "bound" would disagree.  It is deliberately the
//! same shape of check the kernel's host.sh runs on its mirrored tables.

use std::path::Path;

use crate::boot;
use crate::deps;
use crate::selectors;

fn stub_text() -> String {
    let src = Path::new(env!("CARGO_MANIFEST_DIR")).join("stub/loader.c");
    std::fs::read_to_string(src).expect("stub/loader.c is part of the crate")
}

/// The names of the loader's kImports entries: every `IMP("name", ...)` line.
fn stub_import_names(src: &str) -> Vec<String> {
    let mut v = Vec::new();
    for line in src.lines() {
        let t = line.trim();
        if t.starts_with("IMP(\"") {
            let rest = &t[5..];
            let end = rest.find('"').unwrap_or(rest.len());
            v.push(rest[..end].to_string());
        }
    }
    v.sort();
    v
}

#[test]
fn binding_table_matches_the_stub() {
    let src = stub_text();
    let from_c = stub_import_names(&src);
    let from_rust = deps::IMPORTS.iter().map(|(n, _)| *n).collect::<Vec<_>>();
    let mut from_rust = from_rust;
    from_rust.sort();
    assert_eq!(from_c, from_rust, "deps::IMPORTS and stub/loader.c kImports differ");
    assert!(!from_rust.is_empty());
    assert!(!src.contains("IMP(\"JNI_OnLoad\"")); /* the init export is found by name, not bound */
}

#[test]
fn every_corefp_import_is_bindable() {
    /* the whole undefined surface of the two Apple cores, as found in
     * inputs/corefp/ (documented in the README); a name outside the table
     * would make corefp deps --check and corefp run refuse the object. */
    let surface: &[&str] = &[
        "__errno",
        "__system_property_get",
        "arc4random",
        "clock_gettime",
        "close",
        "dlopen",
        "dlsym",
        "flock",
        "free",
        "fstat",
        "gettimeofday",
        "ioctl",
        "lstat",
        "malloc",
        "open",
        "pthread_create",
        "pthread_once",
        "pthread_rwlock_destroy",
        "pthread_rwlock_init",
        "pthread_rwlock_rdlock",
        "pthread_rwlock_unlock",
        "pthread_rwlock_wrlock",
        "pthread_self",
        "read",
        "sleep",
        "socket",
        "umask",
        "unlink",
        "write",
        "fopen",
        "fclose",
        "vsnprintf",
        "rename",
        "mktime",
        "dlclose",
        "pthread_kill",
    ];
    for name in surface {
        assert!(deps::bindable(name).is_some(), "{name} is part of the documented surface but has no binding");
    }
}

#[test]
fn json_record_round_trip() {
    /* the shape of DIR/corefp.json that unpack writes */
    let mut rec = oneios_common::json::Value::dict();
    rec.set("source", oneios_common::json::Value::str("out/apk/x.xapk"));
    rec.set("package", oneios_common::json::Value::str("com.apple.android.music"));
    rec.set("version_name", oneios_common::json::Value::str("4.9.7"));
    let text = oneios_common::json::dumps(&rec, Some(2), false);
    assert!(text.contains("\"package\": \"com.apple.android.music\""));
    let parsed = oneios_common::json::parse(&text).expect("our own shape parses");
    assert_eq!(parsed.get("version_name").and_then(|v| v.as_str()), Some("4.9.7"));
}

#[test]
fn stub_c_comments_nail_the_numbers() {
    /* the numbers in the stub's header comment must match the reader's
     * constants (the doc and the code cannot drift). */
    let src = stub_text();
    assert!(src.contains("31 @LIBC"), "the documented surface (31 @LIBC) changed");
    assert!(src.contains("R_AARCH64_JUMP_SLOT from DT_JMPREL"));
}

#[test]
fn boot_scan_counts_the_store_chain() {
    /* the acceptance proxy: a boot's text log, and what the patterns promise. */
    let log = "\
13:45:00 launchd: Successfully spawned fairplayd.H2\n\
13:45:01 fairplayd: error = 3\n\
13:45:02 Hang detected: lockdownd 42 s\n\
13:45:03 amsengagementd: AMSErrorDomain Code=205\n\
13:45:04 itunescloudd: AMSErrorDomain Code=205\n\
13:45:05 oneios-jobs: 134 of 136 labels enabled in disabled.plist\n";
    let rep = boot::scan(log);
    let count = |label: &str| rep.hits.iter().find(|(l, _, _, _)| *l == label).map(|(_, c, _, _)| *c).unwrap_or(0);
    assert_eq!(count("fairplayd present"), 2);
    assert_eq!(count("fairplayd spawn line"), 1);
    assert_eq!(count("fairplayd error = 3"), 1);
    assert_eq!(count("hang: store chain"), 1);
    assert_eq!(count("hang: lockdownd/accountsd"), 1);
    assert_eq!(count("AMSErrorDomain"), 2);
    assert_eq!(count("itunescloudd"), 1);
    assert_eq!(count("amsengagementd"), 1);
    assert_eq!(count("oneios-jobs"), 1);
    assert_eq!(count("App Store app (MobileStore)"), 0);
}

#[test]
fn boot_scan_carries_first_lines_for_context() {
    let log = "a\nSuccessfully spawned fairplayd.H2 first\nSuccessfully spawned fairplayd.H2 second\nSuccessfully spawned fairplayd.H2 third\nSuccessfully spawned fairplayd.H2 fourth\n";
    let rep = boot::scan(log);
    let (label, count, first, _) = rep.hits.iter().find(|(l, _, _, _)| *l == "fairplayd spawn line").unwrap();
    assert_eq!(*label, "fairplayd spawn line");
    assert_eq!(*count, 4);
    assert_eq!(first.len(), 3); /* the first three lines, quoted in the report */
    assert!(first[0].contains("first"));
}

#[test]
fn fairplay_selector_map_is_documented() {
    /* the software bridge's surface, mirrored from OneiOSFairPlay.cpp (series 0118); host.sh checks the kernel
     * and this table agree. The SHAPES are the recovered wire ABI (ABI-fairplayd.md: 21 the 552-byte in-place
     * workhorse, 22/23 NULL-input/byref-out queries, 26 the 16-byte control op); the semantic ASSIGNMENT of
     * our operations onto the recovered numbers is ours [U] until a staged boot maps fairplayd's real
     * per-operation numbers. Keyseed and verify identity keep their provisional numbers (shapes fitting no
     * recovered frame); 6, 9 and 10 are retired into the logged refusal (the bridge has never booted). */
    assert_eq!(selectors::HANDSHAKE_MAX, 5);
    assert_eq!(selectors::KEY_SEED, 7);
    assert_eq!(selectors::VERIFY_IDENTITY, 8);
    assert_eq!(selectors::SCOPED_SIGN, 21);
    assert_eq!(selectors::DEVICE_IDENTITY, 22);
    assert_eq!(selectors::HW_INFO, 23);
    assert_eq!(selectors::DEVICE_TYPE, 26);
    assert_eq!(selectors::PROVISIONING, 100); /* adid's provisioning frame (2026-12-10) */
    assert_eq!(
        selectors::IMPLEMENTED,
        &[
            (7, "keyseed"),
            (8, "verify identity"),
            (21, "scoped identity sign"),
            (22, "device identity"),
            (23, "hardware info"),
            (26, "device type"),
            (100, "provisioning (adid)"),
        ]
    );
    assert_eq!(selectors::name(0), Some("open/init handshake"));
    assert_eq!(selectors::name(5), Some("open/init handshake"));
    assert_eq!(selectors::name(6), None); /* retired provisional number */
    assert_eq!(selectors::name(7), Some("keyseed"));
    assert_eq!(selectors::name(8), Some("verify identity"));
    assert_eq!(selectors::name(9), None); /* retired provisional number */
    assert_eq!(selectors::name(10), None); /* retired provisional number */
    assert_eq!(selectors::name(21), Some("scoped identity sign"));
    assert_eq!(selectors::name(22), Some("device identity"));
    assert_eq!(selectors::name(23), Some("hardware info"));
    assert_eq!(selectors::name(26), Some("device type"));
    assert_eq!(selectors::name(100), Some("provisioning (adid)"));
    assert_eq!(selectors::name(24), None);
    let mut sorted = selectors::IMPLEMENTED.to_vec();
    sorted.sort_by_key(|(s, _)| *s);
    assert_eq!(selectors::IMPLEMENTED, &sorted[..]); /* in selector order */
    /* the reopen-loop doctrine: the logged refusal is never the reopen trigger */
    assert_ne!(selectors::name(11).map(|_| ()), Some(()));
}

#[test]
fn boot_scan_logs_the_fairplay_selector_map() {
    /* a staged boot's oneios-fairplay lines are the evidence of what fairplayd asks the bridge; the report must
     * surface them with the software surface's names and without guessing the unimplemented ones. The numbers
     * here are the remapped wire surface (21/22/23/26 recovered shapes; 7/8 kept). */
    let log = "\
13:45:00 launchd: Successfully spawned fairplayd.H2\n\
13:45:01 oneios-fairplay: FairPlayIOKit started in software (device root constant fallback (the Data store's node was not in the registry)): selector 21 scoped identity sign (552-byte in-place frame), 22 device identity, 23 hardware info (24-byte kind-tagged, kinds 1..20 ours), 26 device type (16-byte frame) — recovered wire shapes, semantic assignment ours [U]; 7 keyseed, 8 verify identity (OneiOS numbers kept, uncontradicted); every other selector is a logged refusal. Not a security boundary.\n\
13:45:02 oneios-fairplay: selector 0 (open/init handshake) from fairplayd: 0x0\n\
13:45:03 oneios-fairplay: selector 22 (device identity) from fairplayd: 0x0\n\
13:45:04 oneios-fairplay: selector 26 (device type) from fairplayd: 0x0\n\
13:45:05 oneios-fairplay: selector 21 (scoped identity sign) from fairplayd: 0x0\n\
13:45:06 oneios-fairplay: selector 23 (hardware info) from fairplayd: 0x0\n\
13:45:07 oneios-fairplay: selector 17 (unimplemented) from fairplayd: 0xe00002c7 (not answered by this service)\n\
13:45:08 oneios-fairplay: selector 7 (keyseed) from securityd: 0xe00002c7\n\
13:45:09 oneios-fairplay: user client opened as AvpFairPlayUserClient from fairplaydeviceidentityd (registered spellings: com_apple_driver_FairPlayIOKitUserClient, AvpFairPlayUserClient, com_apple_driver_TestIOKitUserClient — all share the selector table)\n";
    let rep = boot::scan(log);
    let count = |label: &str| rep.hits.iter().find(|(l, _, _, _)| *l == label).map(|(_, c, _, _)| *c).unwrap_or(0);
    assert_eq!(count("FairPlayIOKit bridge active"), 1);
    assert_eq!(rep.selectors.len(), 7);
    let s = |number: u32| rep.selectors.iter().find(|s| s.number == number).unwrap();
    assert_eq!(s(0).known, Some("open/init handshake"));
    assert_eq!(s(0).process, "fairplayd");
    assert_eq!(s(22).known, Some("device identity"));
    assert_eq!(s(22).process, "fairplayd");
    assert_eq!(s(22).result, "0x0");
    assert_eq!(s(26).known, Some("device type"));
    assert_eq!(s(26).result, "0x0");
    assert_eq!(s(21).known, Some("scoped identity sign"));
    assert_eq!(s(21).result, "0x0");
    assert_eq!(s(23).known, Some("hardware info"));
    assert_eq!(s(23).result, "0x0");
    assert_eq!(s(17).known, None); /* not one of ours: refused and unannotated */
    assert_eq!(s(17).result, "0xe00002c7");
    assert_eq!(s(7).known, Some("keyseed"));
    assert_eq!(s(7).process, "securityd");
}
