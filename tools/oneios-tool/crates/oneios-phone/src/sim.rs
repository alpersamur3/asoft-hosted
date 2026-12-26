//! `oneios-tool phone sim`: read-only SIM, eSIM, mobile data uplink, and Samsung `rild` AIDL `IRadio*` v2
//! inspection over adb (`docs/cellular.md`).
//!
//! - `phone sim` / `phone sim status`: reads `getprop`, `dumpsys telephony.registry`, `dumpsys isub`,
//!   `settings get global mobile_data`, `ip -4 route get 1.1.1.1`, and `service list` (radio HALs) as root,
//!   parses them through `onecell::Snapshot` (never keeping or printing ICCID, IMSI, EID, phone numbers, or
//!   cell identities), and prints the `cell:` summary, slot/eSIM counts, and `wifi=cell` verdict.
//!   Works both beside One UI and during an open iOS session (gracefully skipping `dumpsys` when zygote is stopped).
//! - `phone sim esim`: pre-switch eSIM/eUICC readiness report (eUICC state, slot-switch mode, active vs stored
//!   eSIM counts, LPA packages, and pre-switch checklist for One UI before switching to iOS).
//! - `phone sim probe`: runs the staged runtime's `cellctl` (or `--binary FILE`, pushed and removed afterwards)
//!   to verify Samsung `rild`'s AIDL `IRadio*` v2 services directly over `/dev/binder` (`probe` is 100% read-only
//!   and safe beside One UI; `--live` queries live SIM/reg/signal/data state inside a session).

use crate::adb::{Adb, STAGE};
use anyhow::{bail, Context, Result};
use onecell::{CellUplink, Snapshot};

/// Staged runtime `cellctl` binary path.
pub fn cellctl() -> String {
    format!("{STAGE}/runtime/bin/cellctl")
}

/// Temporary remote path for `phone sim probe --binary FILE` (always deleted after run).
pub const PUSHED_CELLCTL: &str = "/data/local/tmp/oneios-cellctl";

const SEC_GETPROP: &str = "===ONEIOS_SIM_GETPROP===";
const SEC_REGISTRY: &str = "===ONEIOS_SIM_REGISTRY===";
const SEC_ISUB: &str = "===ONEIOS_SIM_ISUB===";
const SEC_ECONTROLLER: &str = "===ONEIOS_SIM_ECONTROLLER===";
const SEC_MOBILE_DATA: &str = "===ONEIOS_SIM_MOBILE_DATA===";
const SEC_ROUTE: &str = "===ONEIOS_SIM_ROUTE===";
const SEC_SERVICES: &str = "===ONEIOS_SIM_SERVICES===";
const SEC_LPAS: &str = "===ONEIOS_SIM_LPAS===";

/// Batched read-only root shell script to collect cellular & eSIM telemetry in one adb round-trip.
/// When `session_open` is true, `dumpsys` / `settings` are skipped so we never block on stopped zygote.
pub fn collect_script(session_open: bool, include_esim_extra: bool) -> String {
    let mut s = String::new();
    s += &format!("echo '{SEC_GETPROP}'\ngetprop\n");
    s += &format!("echo '{SEC_ROUTE}'\nip -4 route get 1.1.1.1 2>&1 || true\n");
    s += &format!(
        "echo '{SEC_SERVICES}'\nservice list 2>/dev/null | grep -E 'android\\.hardware\\.radio\\.(modem|sim|network|data|config)\\.' || true\n"
    );
    if !session_open {
        s += &format!("echo '{SEC_REGISTRY}'\ndumpsys telephony.registry 2>/dev/null || true\n");
        s += &format!("echo '{SEC_ISUB}'\ndumpsys isub 2>/dev/null || true\n");
        s += &format!("echo '{SEC_MOBILE_DATA}'\nsettings get global mobile_data 2>/dev/null || true\n");
        if include_esim_extra {
            s += &format!("echo '{SEC_ECONTROLLER}'\ndumpsys econtroller 2>/dev/null || true\n");
            s += &format!("echo '{SEC_LPAS}'\nps -A -o NAME 2>/dev/null | grep -i euicc || true\n");
        }
    }
    s
}

#[derive(Default, Debug, PartialEq, Eq)]
pub struct RawSections {
    pub getprop: String,
    pub registry: String,
    pub isub: String,
    pub econtroller: String,
    pub mobile_data: String,
    pub route: String,
    pub services: String,
    pub lpas: String,
}

pub fn parse_sections(out: &str) -> RawSections {
    let mut sec = RawSections::default();
    let mut current = "";
    for line in out.lines() {
        let trimmed = line.trim();
        if matches!(
            trimmed,
            SEC_GETPROP
                | SEC_REGISTRY
                | SEC_ISUB
                | SEC_ECONTROLLER
                | SEC_MOBILE_DATA
                | SEC_ROUTE
                | SEC_SERVICES
                | SEC_LPAS
        ) {
            current = trimmed;
            continue;
        }
        let target = match current {
            SEC_GETPROP => &mut sec.getprop,
            SEC_REGISTRY => &mut sec.registry,
            SEC_ISUB => &mut sec.isub,
            SEC_ECONTROLLER => &mut sec.econtroller,
            SEC_MOBILE_DATA => &mut sec.mobile_data,
            SEC_ROUTE => &mut sec.route,
            SEC_SERVICES => &mut sec.services,
            SEC_LPAS => &mut sec.lpas,
            _ => continue,
        };
        target.push_str(line);
        target.push('\n');
    }
    sec
}

/// Extracts ONLY safe, non-identifying metadata from `service list` radio HAL lines.
pub fn parse_radio_services(text: &str) -> Vec<String> {
    let mut out = Vec::new();
    for line in text.lines() {
        // e.g. "26\tandroid.hardware.radio.sim.IRadioSim/slot1: [android.hardware.radio.sim.IRadioSim]"
        let Some(after_num) = line.split_whitespace().nth(1) else { continue };
        let name = after_num.trim_end_matches(':');
        if name.starts_with("android.hardware.radio.") {
            out.push(name.to_owned());
        }
    }
    out.sort();
    out.dedup();
    out
}

/// Privacy-safe summary of `dumpsys econtroller` (never keeps EID, ICCID, or carrier profile details).
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct EcontrollerSummary {
    pub enabled: Option<bool>,
    pub lpa_packages: Vec<String>,
}

pub fn parse_econtroller_safe(econtroller: &str, lpa_ps: &str) -> EcontrollerSummary {
    let mut out = EcontrollerSummary::default();
    for line in econtroller.lines() {
        let l = line.trim();
        if let Some(v) = l.strip_prefix("isEnabled=").or_else(|| l.strip_prefix("mEnabled=")) {
            let val = v.split_whitespace().next().unwrap_or("");
            if val == "true" || val == "false" {
                out.enabled = Some(val == "true");
            }
        }
        // Only package names like com.samsung.euicc / com.google.android.euicc — never EID/ICCID.
        for word in l.split(|c: char| !c.is_ascii_alphanumeric() && c != '.' && c != '_') {
            if (word.starts_with("com.samsung.") || word.starts_with("com.google.") || word.starts_with("com.android."))
                && word.to_ascii_lowercase().contains("euicc")
            {
                out.lpa_packages.push(word.to_owned());
            }
        }
    }
    for line in lpa_ps.lines() {
        let w = line.trim();
        if !w.is_empty()
            && w.chars().all(|c| c.is_ascii_alphanumeric() || matches!(c, '.' | '_' | ':'))
            && w.to_ascii_lowercase().contains("euicc")
        {
            out.lpa_packages.push(w.to_owned());
        }
    }
    out.lpa_packages.sort();
    out.lpa_packages.dedup();
    out
}

pub fn parse_mobile_data_setting(text: &str) -> Option<bool> {
    match text.trim() {
        "1" => Some(true),
        "0" => Some(false),
        _ => None,
    }
}

/// Formats the privacy-safe report for `oneios-tool phone sim [status]`.
pub fn format_status_report(sec: &RawSections, session_open: bool, detail: bool) -> String {
    let snap = if session_open {
        Snapshot::parse_session(&sec.getprop, &sec.route)
    } else {
        Snapshot::parse(&sec.getprop, &sec.registry, &sec.isub, &sec.route)
    };
    let mut lines = Vec::new();
    if detail {
        lines.extend(snap.detail_lines());
    } else {
        lines.push(snap.summary());
    }
    if session_open {
        lines.push("  note: iOS session is open (zygote stopped): dumpsys telephony.registry / isub skipped".into());
    } else if let Some(md) = parse_mobile_data_setting(&sec.mobile_data) {
        lines.push(format!("  One UI global mobile_data setting: {}", if md { "on (1)" } else { "off (0)" }));
    }
    let hal_svcs = parse_radio_services(&sec.services);
    if !hal_svcs.is_empty() {
        lines.push(format!("  AIDL radio HALs ({}): {}", hal_svcs.len(), hal_svcs.join(", ")));
    }
    if !matches!(snap.cell_uplink(), CellUplink::MobileData { .. }) {
        lines.push(
            "  hint: for mobile data in iOS, enable a SIM/eSIM and Mobile data in One UI, turn Wi-Fi off, and `phone conf set wifi-cell-if-no-wifi=1` (or `wifi=cell`), then switch (docs/cellular.md 4)."
                .into(),
        );
    }
    lines.join("\n") + "\n"
}

/// Formats the privacy-safe pre-switch report for `oneios-tool phone sim esim`.
pub fn format_esim_report(sec: &RawSections, session_open: bool) -> String {
    let snap = if session_open {
        Snapshot::parse_session(&sec.getprop, &sec.route)
    } else {
        Snapshot::parse(&sec.getprop, &sec.registry, &sec.isub, &sec.route)
    };
    let ec = parse_econtroller_safe(&sec.econtroller, &sec.lpas);
    let hal_svcs = parse_radio_services(&sec.services);
    let sim_hals: Vec<&str> = hal_svcs.iter().map(String::as_str).filter(|s| s.contains("IRadioSim")).collect();

    let mut lines = Vec::new();
    lines.push(snap.summary());
    let euicc_state =
        snap.subs.euicc_enabled.or(ec.enabled).map_or("unknown", |b| if b { "enabled" } else { "disabled" });
    lines.push(format!(
        "esim: eUICC {euicc_state}; slot-switch={}; {}",
        snap.props.esim_slotswitch.as_deref().unwrap_or("unknown"),
        if snap.subs.known() {
            format!(
                "active={} eSIM ({} total active); stored={} eSIM ({} total stored)",
                snap.subs.active_embedded(),
                snap.subs.active.len(),
                snap.subs.stored_embedded,
                snap.subs.stored
            )
        } else {
            snap.subs.esim_counts()
        }
    ));
    if !ec.lpa_packages.is_empty() {
        lines.push(format!("esim: LPA services: {}", ec.lpa_packages.join(", ")));
    }
    if !sim_hals.is_empty() {
        lines.push(format!("esim: IRadioSim HALs: {}", sim_hals.join(", ")));
    }
    if session_open {
        lines.push("esim: an iOS session is open; Android's EuiccManager/LPA requires One UI before switching.".into());
    } else if snap.subs.active_embedded() == 0 && snap.subs.stored_embedded > 0 {
        lines.push(format!(
            "esim: {} stored eSIM profile(s) found, none active. Enable one in One UI (Settings -> Connections -> SIM manager) before switching.",
            snap.subs.stored_embedded
        ));
    } else if snap.subs.active_embedded() > 0 {
        lines.push("esim: an eSIM profile is active and ready for `wifi=cell` mobile data.".into());
    }
    lines.join("\n") + "\n"
}

/// Builds the validated `cellctl` command line for `phone sim probe`.
pub fn cellctl_script(path: &str, pushed: bool, slot: Option<u8>, live: bool, timeout_ms: u64) -> Result<String> {
    if let Some(s) = slot {
        if s != 1 && s != 2 {
            bail!("--slot {s} is invalid (want 1 or 2)");
        }
    }
    if !(200..=15_000).contains(&timeout_ms) {
        bail!("--timeout-ms {timeout_ms} is out of range (200..=15000)");
    }
    let mut cmd = String::new();
    if pushed {
        cmd += &format!("chmod 0755 {path} && ");
    }
    cmd += path;
    if live {
        cmd += &format!(" status --timeout-ms {timeout_ms}");
    } else {
        cmd += " probe";
    }
    if let Some(s) = slot {
        cmd += &format!(" --slot {s}");
    }
    cmd.push('\n');
    Ok(cmd)
}

/// `oneios-tool phone sim [status]`
pub fn status(adb: &Adb, detail: bool, save: &Option<String>) -> Result<()> {
    adb.need_root()?;
    let session_open = adb.session_open()?;
    let r = adb.root(&collect_script(session_open, false))?;
    let sec = parse_sections(&r.out);
    let report = format_status_report(&sec, session_open, detail);
    print!("{report}");
    if let Some(p) = save {
        std::fs::write(p, &report).with_context(|| format!("cannot write {p}"))?;
        println!("saved: {p}");
    }
    Ok(())
}

/// `oneios-tool phone sim esim`
pub fn esim(adb: &Adb) -> Result<()> {
    adb.need_root()?;
    let session_open = adb.session_open()?;
    let r = adb.root(&collect_script(session_open, true))?;
    let sec = parse_sections(&r.out);
    print!("{}", format_esim_report(&sec, session_open));
    Ok(())
}

/// `oneios-tool phone sim probe`
/// Query the runtime's native transport during Takeover, not Android's subscription database.
pub fn profiles(adb: &Adb, slot: u8) -> Result<()> {
    if !(1..=2).contains(&slot) {
        bail!("eSIM profile probe requires a physical modem slot (1 or 2)");
    }
    adb.need_root()?;
    if !adb.session_open()? {
        bail!("eSIM profile probe requires an already running iOS Takeover session");
    }
    // Use a fixed runtime path and command. The helper also checks the physical host and
    // that system_server is stopped before opening a modem channel.
    let r = adb.root(&format!("timeout 35 {STAGE}/runtime/bin/bridgectl euicc-profiles {slot}",))?;
    if !r.ok() {
        let hint = match r.status {
            124 => "timed out while waiting for the eUICC",
            126 | 127 => "stage a runtime built with eSIM profile probe support",
            _ => "the eUICC query failed or the phone is not in exclusive Takeover",
        };
        bail!("eSIM profile probe: {hint}");
    }
    // Only print the bounded numerical result, never forward arbitrary adb text.
    let counts = parse_profile_counts(&r.out, slot).context("eSIM profile probe returned an invalid summary")?;
    println!("eUICC slot {slot}: {} enabled, {} disabled, {} unknown", counts[0], counts[1], counts[2]);
    Ok(())
}

fn parse_profile_counts(output: &str, slot: u8) -> Option<[u16; 3]> {
    let tail = output.trim().strip_prefix(&format!("euicc slot {slot}: "))?;
    let (enabled, rest) = tail.split_once(" enabled, ")?;
    let (disabled, unknown) = rest.split_once(" disabled, ")?;
    Some([enabled.parse().ok()?, disabled.parse().ok()?, unknown.strip_suffix(" unknown")?.parse().ok()?])
}

pub fn probe(
    adb: &Adb,
    slot: Option<u8>,
    binary: Option<&str>,
    live: bool,
    timeout_ms: u64,
    save: &Option<String>,
) -> Result<()> {
    adb.need_root()?;
    let (path, pushed) = match binary {
        Some(file) => {
            if !std::path::Path::new(file).is_file() {
                bail!("--binary {file}: no such file here. Nothing was changed");
            }
            adb.push(file, PUSHED_CELLCTL)?;
            (PUSHED_CELLCTL.to_string(), true)
        }
        None => {
            let c = cellctl();
            let r = adb.root(&format!("[ -x {c} ] && echo yes || echo no\n"))?;
            if r.out.trim() != "yes" {
                bail!(
                    "the staged runtime has no {c}: pass --binary <path-to-cellctl> or stage a runtime that includes cellctl"
                );
            }
            (c, false)
        }
    };
    let script = cellctl_script(&path, pushed, slot, live, timeout_ms)?;
    let ran = adb.root(&script);
    if pushed {
        let _ = adb.root(&format!("rm -f {PUSHED_CELLCTL}\n"));
    }
    let r = ran?;
    print!("{}", r.out);
    if !r.err.trim().is_empty() {
        eprint!("{}", r.err);
    }
    if let Some(p) = save {
        std::fs::write(p, &r.out).with_context(|| format!("cannot write {p}"))?;
        println!("saved: {p}");
    }
    let last = r.out.lines().rev().map(str::trim).find(|l| !l.is_empty()).unwrap_or("");
    if last != "ok" {
        bail!("cellctl failed on the phone (status {})", r.status);
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn profile_probe_accepts_counts_only() {
        assert_eq!(parse_profile_counts("euicc slot 2: 1 enabled, 5 disabled, 0 unknown\n", 2), Some([1, 5, 0]));
        assert_eq!(parse_profile_counts("euicc slot 1: 1 enabled, 5 disabled, 0 unknown", 2), None);
        assert_eq!(parse_profile_counts("serial=secret\neuicc slot 2: 1 enabled, 5 disabled, 0 unknown", 2), None);
    }

    #[test]
    fn parses_sections_and_strips_all_private_identifiers() {
        let raw = format!(
            "{SEC_GETPROP}\n\
             [gsm.sim.state]: [READY,ABSENT]\n\
             [gsm.network.type]: [NR,Unknown]\n\
             [persist.radio.multisim.config]: [dsds]\n\
             [persist.radio.esim.slotswitch]: [tsds2]\n\
             [ril.data.intfprefix]: [rmnet_data]\n\
             [gsm.version.baseband]: [S928BXXS6EZJ1,S928BXXS6EZJ1]\n\
             [gsm.version.ril-impl]: [Samsung RIL Preload]\n\
             {SEC_REGISTRY}\n\
             last known state:\n\
               Phone Id=0\n\
                 mCallState=0\n\
                 mCallIncomingNumber=+15551234567\n\
                 mServiceState={{mVoiceRegState=0(IN_SERVICE), mDataRegState=0(IN_SERVICE), getRilDataRadioTechnology=20(NR), mOperatorAlphaShort=ExMo}}\n\
                 mDataConnectionState=2\n\
                 mUserMobileDataState=true\n\
               mRadioPowerState=1\n\
             {SEC_ISUB}\n\
             Active modem count=2\n\
             Euicc enabled=true\n\
             Active subscriptions:\n\
             [SubscriptionInfoInternal: id=3 iccId=89012600001234567890 simSlotIndex=0 isEmbedded=1 number=+15559876543 imsi=310260000111222]\n\
             All subscriptions:\n\
             [SubscriptionInfoInternal: id=3 iccId=89012600001234567890 simSlotIndex=0 isEmbedded=1]\n\
             [SubscriptionInfoInternal: id=4 iccId=89012600009876543210 simSlotIndex=-1 isEmbedded=1]\n\
             {SEC_ECONTROLLER}\n\
             isEnabled=true\n\
             eid=89049032000001000000000123456789\n\
             LPA=com.samsung.euicc.service.EuiccServiceImpl\n\
             {SEC_LPAS}\n\
             com.google.android.euicc\n\
             {SEC_MOBILE_DATA}\n\
             1\n\
             {SEC_ROUTE}\n\
             1.1.1.1 dev rmnet_data2 table rmnet_data2 src 10.120.7.33 uid 0\n\
             {SEC_SERVICES}\n\
             20\tandroid.hardware.radio.modem.IRadioModem/slot1: [android.hardware.radio.modem.IRadioModem]\n\
             26\tandroid.hardware.radio.sim.IRadioSim/slot1: [android.hardware.radio.sim.IRadioSim]\n"
        );
        let sec = parse_sections(&raw);
        let status_rep = format_status_report(&sec, false, true);
        let esim_rep = format_esim_report(&sec, false);
        let combined = format!("{status_rep}\n{esim_rep}");

        assert!(status_rep.contains("wifi=cell: over mobile data (rmnet_data2, SIM1 NR)"), "{status_rep}");
        assert!(status_rep.contains("One UI global mobile_data setting: on (1)"), "{status_rep}");
        assert!(status_rep.contains("android.hardware.radio.sim.IRadioSim/slot1"), "{status_rep}");
        assert!(
            esim_rep.contains("eUICC enabled; slot-switch=tsds2; active=1 eSIM (1 total active); stored=2 eSIM"),
            "{esim_rep}"
        );
        assert!(esim_rep.contains("com.google.android.euicc"), "{esim_rep}");
        assert!(esim_rep.contains("com.samsung.euicc.service.EuiccServiceImpl"), "{esim_rep}");

        // Strict privacy assertion: zero identifiers may leak.
        for secret in ["8901260000", "8904903200", "+1555", "310260000111222", "iccId", "imsi"] {
            assert!(!combined.contains(secret), "leaked {secret} in:\n{combined}");
        }
    }

    #[test]
    fn session_open_mode_skips_dumpsys_cleanly() {
        let script = collect_script(true, true);
        assert!(!script.contains("dumpsys"));
        assert!(script.contains("getprop"));
        assert!(script.contains("ip -4 route get 1.1.1.1"));

        let raw = format!(
            "{SEC_GETPROP}\n[gsm.sim.state]: [ABSENT,ABSENT]\n[persist.radio.multisim.config]: [dsds]\n\
             {SEC_ROUTE}\n1.1.1.1 via 192.168.1.1 dev wlan0 table wlan0 src 192.168.1.41 uid 0\n"
        );
        let sec = parse_sections(&raw);
        let rep = format_status_report(&sec, true, false);
        assert!(rep.contains("dumpsys telephony.registry / isub skipped"));
        assert!(rep.contains("wifi=cell: over One UI's Wi-Fi (wlan0), not mobile data"));
    }

    #[test]
    fn cellctl_script_validates_args() {
        assert_eq!(cellctl_script("/x/cellctl", false, None, false, 2500).unwrap(), "/x/cellctl probe\n");
        assert_eq!(
            cellctl_script(PUSHED_CELLCTL, true, Some(2), true, 1500).unwrap(),
            format!("chmod 0755 {PUSHED_CELLCTL} && {PUSHED_CELLCTL} status --timeout-ms 1500 --slot 2\n")
        );
        assert!(cellctl_script("/x/cellctl", false, Some(3), false, 2500).is_err());
        assert!(cellctl_script("/x/cellctl", false, Some(0), false, 2500).is_err());
        assert!(cellctl_script("/x/cellctl", false, None, true, 50).is_err());
    }
}
