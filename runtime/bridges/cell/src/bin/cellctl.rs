// SPDX-License-Identifier: MIT
//! cellctl: static diagnostic and probe tool for Samsung S24 Ultra `rild` AIDL `IRadio*` v2 HALs
//! and `wifi=cell` uplink readiness (`docs/cellular.md`). Run as root on the phone:
//!
//!   cellctl probe [--slot 1|2]         read only, safe beside One UI: checks /dev/binder lookup,
//!                                      descriptor, version, and S24 Ultra v2 hash for IRadio* HALs
//!                                      (never calls setResponseFunctions).
//!   cellctl snapshot [--dumpsys]       reads getprop + ip -4 route get 1.1.1.1 (and dumpsys with
//!                                      --dumpsys beside One UI) and prints privacy-safe `cell:` summary.
//!   cellctl status [--slot 1|2] [--timeout-ms N] [--force]
//!                                      session-only live AIDL query (refuses while com.android.phone
//!                                      is running unless --force): binds callbacks, reads baseband,
//!                                      SIM/eUICC CardStatus, operator, data reg, signal strength and
//!                                      active data calls, then detaches with setResponseFunctions(null, null).
//!
//! Each command ends with `ok` or `failed`. Never prints ICCID, IMSI, EID, phone numbers, or cell IDs.

use onecell::client::{probe_config, probe_slot, RadioClient};
use onecell::iradio::RadioSlot;
use onecell::Snapshot;
use std::process::{Command, ExitCode};
use std::time::Duration;

fn run_cmd(prog: &str, args: &[&str]) -> String {
    Command::new(prog).args(args).output().map(|o| String::from_utf8_lossy(&o.stdout).into_owned()).unwrap_or_default()
}

fn phone_process_running() -> bool {
    let out = run_cmd("pidof", &["com.android.phone"]);
    !out.trim().is_empty()
}

fn parse_slots(args: &[String]) -> Result<Vec<RadioSlot>, String> {
    let mut i = 0;
    while i < args.len() {
        if args[i] == "--slot" {
            let val = args.get(i + 1).ok_or("--slot needs 1 or 2")?;
            let n: u8 = val.parse().map_err(|_| format!("invalid --slot {val} (want 1 or 2)"))?;
            let slot = RadioSlot::from_number(n).ok_or_else(|| format!("invalid --slot {val} (want 1 or 2)"))?;
            return Ok(vec![slot]);
        }
        i += 1;
    }
    Ok(RadioSlot::ALL.to_vec())
}

fn cmd_probe(args: &[String]) -> bool {
    let slots = match parse_slots(args) {
        Ok(s) => s,
        Err(e) => {
            eprintln!("cellctl: {e}");
            return false;
        }
    };
    let mut any_ok = false;
    match probe_config(None) {
        Ok(c) => {
            println!(
                "cellctl: {} v{} hash={} ({})",
                c.instance,
                c.version,
                c.hash,
                if c.hash_matches_s24u { "S24U v2 match" } else { "different hash" }
            );
            any_ok = true;
        }
        Err(e) => println!("cellctl: config: {e}"),
    }
    for slot in slots {
        match probe_slot(None, slot) {
            Ok(p) => {
                for s in &p.services {
                    println!(
                        "cellctl: {} v{} hash={} ({})",
                        s.instance,
                        s.version,
                        s.hash,
                        if s.hash_matches_s24u { "S24U v2 match" } else { "different hash" }
                    );
                    any_ok = true;
                }
                for (inst, err) in &p.missing {
                    println!("cellctl: missing {inst}: {err}");
                }
            }
            Err(e) => {
                eprintln!("cellctl: slot{}: {e}", slot.number());
                return false;
            }
        }
    }
    any_ok
}

fn cmd_snapshot(args: &[String]) -> bool {
    let with_dumpsys = args.iter().any(|a| a == "--dumpsys");
    let getprop = run_cmd("getprop", &[]);
    let route = run_cmd("ip", &["-4", "route", "get", "1.1.1.1"]);
    let (reg, isub) = if with_dumpsys {
        (run_cmd("dumpsys", &["telephony.registry"]), run_cmd("dumpsys", &["isub"]))
    } else {
        (String::new(), String::new())
    };
    let snap = Snapshot::parse(&getprop, &reg, &isub, &route);
    for line in snap.detail_lines() {
        println!("{line}");
    }
    true
}

fn cmd_status(args: &[String]) -> bool {
    let force = args.iter().any(|a| a == "--force");
    let mut timeout_ms: u64 = 2500;
    let mut i = 0;
    while i < args.len() {
        if args[i] == "--timeout-ms" {
            if let Some(v) = args.get(i + 1).and_then(|s| s.parse::<u64>().ok()) {
                timeout_ms = v.clamp(200, 15_000);
            }
        }
        i += 1;
    }
    if !force && phone_process_running() {
        eprintln!(
            "cellctl: refused: com.android.phone is running (One UI active). \
             Use `cellctl probe` beside One UI, or run `cellctl status` inside a session \
             (or pass --force only if you accept re-registering rild callbacks)."
        );
        return false;
    }
    let slots = match parse_slots(args) {
        Ok(s) => s,
        Err(e) => {
            eprintln!("cellctl: {e}");
            return false;
        }
    };
    let timeout = Duration::from_millis(timeout_ms);
    let mut any_ok = false;
    for slot in slots {
        match RadioClient::open(None, slot) {
            Ok(client) => {
                let state = client.refresh_all(timeout);
                println!("{}", state.summary_line());
                client.close();
                any_ok = true;
            }
            Err(e) => {
                eprintln!("cellctl: slot{}: {e}", slot.number());
            }
        }
    }
    any_ok
}

fn usage() {
    eprintln!(
        "usage: cellctl probe [--slot 1|2] | snapshot [--dumpsys] | status [--slot 1|2] [--timeout-ms N] [--force]"
    );
}

fn main() -> ExitCode {
    let args: Vec<String> = std::env::args().collect();
    let ok = match args.get(1).map(String::as_str) {
        Some("probe") => cmd_probe(&args[2..]),
        Some("snapshot") => cmd_snapshot(&args[2..]),
        Some("status") => cmd_status(&args[2..]),
        _ => {
            usage();
            return ExitCode::from(2);
        }
    };
    println!("{}", if ok { "ok" } else { "failed" });
    if ok {
        ExitCode::SUCCESS
    } else {
        ExitCode::FAILURE
    }
}
