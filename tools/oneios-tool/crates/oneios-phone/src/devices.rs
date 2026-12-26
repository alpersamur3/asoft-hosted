//! The supported OneiOS host phones, as `lib/devices.json` for the OneOS app's device-support check and the switch's
//! host-row warning. The source of truth is `runtime/bridges/hw/host_device.rs`; [`crate::host::TABLE`] mirrors it and
//! `table_matches_the_bridges` keeps the two in sync, so this manifest always says what this tree's xnuhost knows.
//!
//! `oneios-tool devices --json` prints the manifest; `runtime/package.sh` writes it as `lib/devices.json` in every
//! runtime package, beside `lib/switches.json`. A phone added to the host table is in the manifest with no other change.
//! The same manifest is committed at the repo root as `devices.json` (the OneOS app fetches it from
//! raw.githubusercontent.com before any runtime is staged); `the_committed_devices_json_matches_the_table` below keeps
//! that committed copy byte for byte with this tree's host table.

use std::path::PathBuf;

use clap::Parser;
use serde_json::{json, Value};

use crate::host::HostDevice;

#[derive(Parser)]
pub struct DevicesCli {
    /// print the device manifest as JSON (`lib/devices.json`), else a human table
    #[arg(long)]
    pub json: bool,
    /// a runtime folder the manifest is for; accepted for symmetry with `switches` (the table here is built-in)
    #[arg(long)]
    pub runtime: Option<PathBuf>,
}

pub fn devices_main(cli: DevicesCli) -> i32 {
    let table = crate::host::TABLE;
    if cli.json {
        println!("{}", serde_json::to_string_pretty(&manifest_json()).unwrap_or_default());
    } else {
        for e in table {
            println!("{:<22} {}", e.name, e.label);
        }
    }
    0
}

/// The complete `devices.json` / `lib/devices.json` manifest: supported host devices (with per-device
/// `tested`, `takeover`, `note`, and offered `images` build ids) plus the `images` catalog (`24A446`, `24B156`, `20F66`).
pub fn manifest_json() -> Value {
    let list: Vec<Value> = crate::host::TABLE.iter().map(device_json).collect();
    json!({
        "devices": list,
        "images": images_json(),
    })
}

/// Offered iOS image build choices, recommended/latest first (moved out of OneOS's hardcoded Kotlin `OneiosImageChoice` table).
fn images_json() -> Vec<Value> {
    vec![
        json!({
            "build": "24B156",
            "version": "27.2.1",
            "kernel_build": "24B156",
            "profile": "runtime/lib/profiles/ios-27.2.1-iPhone18-2.toml",
            "download_bytes": 11_718_249_424u64,
            "room_bytes": 36u64 << 30,
            "not_booted": false,
        }),
        json!({
            "build": "24A446",
            "version": "27.0.1",
            "kernel_build": "24A446",
            "profile": "runtime/lib/profiles/ios-27.0.1-iPhone18-2.toml",
            "download_bytes": 11_382_548_957u64,
            "room_bytes": 34u64 << 30,
            "not_booted": false,
        }),
        json!({
            "build": "20F66",
            "version": "16.5",
            "kernel_build": "24A446",
            "profile": "runtime/lib/profiles/ios-16.5-a56.toml",
            "download_bytes": 5_825_842_914u64,
            "room_bytes": 24u64 << 30,
            "not_booted": true,
        }),
    ]
}

fn device_tested(name: &str) -> bool {
    name == "galaxy-s24-ultra"
}

fn device_images(name: &str) -> &'static [&'static str] {
    match name {
        "galaxy-a56" | "galaxy-a55" => &["20F66"],
        _ => &["24B156", "24A446"],
    }
}

fn device_note(name: &str) -> Option<&'static str> {
    match name {
        "galaxy-s24-ultra" => None,
        "galaxy-s26-ultra" => Some("On the Galaxy S26 Ultra iOS ran only in another fork's root-only test, never through this switch; its watchdog hand-off and the return to One UI in place are not verified there. A return that fails restarts the phone into One UI."),
        "galaxy-s25-ultra" => Some("On the Galaxy S25 Ultra this app makes and starts iOS 27.2.1 (24B156) with OneiOS's galaxy-s25-ultra host row; another fork reports sessions and a return in place on an SM-S938B, but this switch, its watchdog hand-off and the return to One UI in place are not verified on a Galaxy S25 Ultra here. A return that fails restarts the phone into One UI."),
        "galaxy-s25-plus" => Some("On the Galaxy S25+ this app makes and starts iOS 27.2.1 (24B156) with OneiOS's galaxy-s25-plus host row (1440x3120@120 fallback); this switch, its watchdog hand-off and the return to One UI in place are not verified on a Galaxy S25+ here. A return that fails restarts the phone into One UI."),
        "galaxy-s25" => Some("On the Galaxy S25 this app makes and starts iOS 27.2.1 (24B156) with OneiOS's galaxy-s25 host row (1080x2340@120 fallback); this switch, its watchdog hand-off and the return to One UI in place are not verified on a Galaxy S25 here. A return that fails restarts the phone into One UI."),
        "galaxy-flip6" => Some("Galaxy Z Flip6 is an experimental hosted profile (1080x2640@120 main-panel fallback). An iOS boot, main-panel touch and in-place return to One UI are not verified. The cover screen and takeover are not supported."),
        "galaxy-s23" => Some("On the Galaxy S23 this app makes and starts iOS 27.2.1 (24B156) with OneiOS's galaxy-s23 host row (1080x2340@120 fallback; the SM-S911 base, dm1q, SM8550 — the S23+ and S23 Ultra have no OneiOS host row yet); this switch, its watchdog hand-off and the return to One UI in place are not verified on a Galaxy S23 here. A return that fails restarts the phone into One UI."),
        "galaxy-s22-plus" => Some("The Snapdragon Galaxy S22+ (SM-S906 / g0q / SM8450) has an experimental hosted-only profile. Boot and graphics are unverified on hardware; takeover is not supported."),
        "galaxy-s26" | "galaxy-s26-exynos" => Some("On the Galaxy S26 this app makes and starts iOS 27.2.1 (24B156) with OneiOS's galaxy-s26 / galaxy-s26-exynos host row (1080x2340@120 fallback); another fork reports a session and a return in place on the SC-51G, but this switch, its watchdog hand-off and the return to One UI in place are not verified on a Galaxy S26 here. A return that fails restarts the phone into One UI."),
        "galaxy-a56" => Some("On the Galaxy A56 this app makes and starts iOS 16.5 (20F66), not iOS 27. iOS 16.5 reached the lock screen there only in another fork (Musicalista/OneiOS-A56), and touch did not work there; this app's A56 path has not run on an A56 yet. A return that fails restarts the phone into One UI."),
        _ => None,
    }
}

/// One host device as a manifest object (the fields the app's device-support check and the switch's warning read).
fn device_json(e: &HostDevice) -> Value {
    let mut obj = json!({
        "name": e.name,
        "label": e.label,
        "models": e.models,
        "devices": e.devices,
        "socs": e.socs,
        "platforms": e.platforms,
        "takeover": e.takeover,
        "tested": device_tested(e.name),
        "images": device_images(e.name),
    });
    if let Some(note) = device_note(e.name) {
        obj["note"] = json!(note);
    }
    obj
}

#[cfg(test)]
mod tests {
    use super::*;

    /// The manifest committed at the repo root as `devices.json` (the OneOS app fetches it from
    /// raw.githubusercontent.com/akshaynexus/OneiOS/main/devices.json when no runtime is staged yet) is exactly what
    /// this tree's host table prints: byte for byte, as `oneios-tool devices --json` writes it. A host-row change
    /// without a refreshed commit fails here, with the one command that refreshes it.
    #[test]
    fn the_committed_devices_json_matches_the_table() {
        let path = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("../../../../devices.json");
        let committed = std::fs::read_to_string(&path).unwrap_or_else(|e| {
            panic!(
                "cannot read the repo's devices.json ({}): {e}; regenerate it with \
                 `cargo run --release --manifest-path tools/oneios-tool/Cargo.toml -- devices --json > devices.json` and commit it",
                path.display()
            )
        });
        let value = manifest_json();
        // `devices --json` prints the value pretty-printed with a trailing newline; the committed file is its output.
        let want = format!("{}\n", serde_json::to_string_pretty(&value).unwrap_or_default());
        assert!(
            committed == want,
            "the repo's devices.json is stale (the host table in runtime/bridges/hw/host_device.rs moved): regenerate it with \
             `cargo run --release --manifest-path tools/oneios-tool/Cargo.toml -- devices --json > devices.json` and commit it"
        );
    }

    #[test]
    fn a55_only_offers_ios_16() {
        assert_eq!(device_images("galaxy-a55"), &["20F66"]);
    }

    #[test]
    fn the_manifest_lists_every_host_row() {
        let v = manifest_json();
        let name = |i: usize| v["devices"][i]["name"].as_str().unwrap();
        // The home device first, and the S23 (issue #111) present among the host rows, matching host.rs's TABLE.
        assert_eq!(name(0), "galaxy-s24-ultra");
        assert_eq!(v["devices"][0]["tested"], true);
        assert_eq!(crate::host::TABLE.len(), v["devices"].as_array().unwrap().len());
        let devices = v["devices"].as_array().unwrap();
        let s23 =
            devices.iter().find(|d| d["name"] == "galaxy-s23").expect("the galaxy-s23 host row is in the manifest");
        assert_eq!(s23["models"][0], "SM-S911");
        assert_eq!(s23["socs"][0], "SM8550");
        assert_eq!(s23["takeover"], true);
        assert_eq!(s23["tested"], false);
        assert!(s23["note"].as_str().is_some_and(|n| n.contains("Galaxy S23")));
        assert_eq!(v["images"].as_array().unwrap().len(), 3);
    }
}
