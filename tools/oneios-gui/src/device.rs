use crate::paths::RepoPaths;
use std::process::Command;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum DevicePlatform {
    /// Actively booted into zero-Android standalone Project Treble iOS (`ro.oneios.treble.standalone=1`).
    TrebleBoot,
    /// Non-Samsung Android One / Project Treble device currently running Android.
    AndroidOneTreble,
    /// Samsung Galaxy / One UI device (or device with verified `com.fahadali.oneos` installed).
    SamsungOneOs,
    /// Device currently in bootloader / Fastboot mode.
    Fastboot,
    /// Generic Android device.
    GenericAndroid,
}

impl DevicePlatform {
    pub fn label(self) -> &'static str {
        match self {
            Self::TrebleBoot => "Treble Boot (iOS)",
            Self::AndroidOneTreble => "Treble / Android One",
            Self::SamsungOneOs => "Samsung / OneOS",
            Self::Fastboot => "Fastboot Mode",
            Self::GenericAndroid => "Android Device",
        }
    }

    pub fn short_badge(self) -> &'static str {
        match self {
            Self::TrebleBoot => "Treble Boot",
            Self::AndroidOneTreble => "Treble",
            Self::SamsungOneOs => "Samsung / OneOS",
            Self::Fastboot => "Fastboot",
            Self::GenericAndroid => "Android",
        }
    }

    pub fn is_treble_family(self) -> bool {
        matches!(self, Self::TrebleBoot | Self::AndroidOneTreble)
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ConnectionKind {
    Adb,
    Fastboot,
}

impl ConnectionKind {
    pub fn label(self) -> &'static str {
        match self {
            Self::Adb => "ADB",
            Self::Fastboot => "Fastboot",
        }
    }
}

/// A real log file discovered on the connected phone under `/data/local/tmp/oneios/{session,logs}/`.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct PhoneLogFile {
    pub name: String,
    pub remote_path: String,
    pub source_dir: String,
    pub size_bytes: u64,
    pub modified_secs: u64,
}

impl PhoneLogFile {
    pub fn human_size(&self) -> String {
        crate::runner::byte_size(self.size_bytes as f64)
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ConnectedDevice {
    pub serial: String,
    pub connection: ConnectionKind,
    pub state: String,
    pub manufacturer: String,
    pub model: String,
    pub codename: String,
    pub soc: String,
    pub active_slot: String,
    pub treble_enabled: Option<bool>,
    pub treble_standalone: bool,
    pub xnuhost_running: bool,
    pub xnuhost_pids: String,
    pub has_oneos_app: bool,
    pub has_oneios_root_sh: bool,
    pub root_status: String,
    pub platform: DevicePlatform,
    pub phone_logs: Vec<PhoneLogFile>,
    pub phone_status_summary: String,
}

impl ConnectedDevice {
    pub fn display_name(&self) -> String {
        if !self.model.is_empty() && !self.codename.is_empty() {
            format!("{} ({})", self.model, self.codename)
        } else if !self.model.is_empty() {
            self.model.clone()
        } else if !self.codename.is_empty() {
            self.codename.clone()
        } else {
            self.serial.clone()
        }
    }

    pub fn is_online_adb(&self) -> bool {
        self.connection == ConnectionKind::Adb && self.state == "device"
    }

    /// Preferred live `xnuhost.log` path on the device, checking newest between `session/` and `logs/`.
    pub fn preferred_xnuhost_log(&self) -> Option<&PhoneLogFile> {
        self.phone_logs.iter().filter(|f| f.name == "xnuhost.log").max_by_key(|f| f.modified_secs)
    }

    /// Concise 1-line runtime summary for headers and cards.
    pub fn runtime_summary(&self) -> String {
        if self.connection == ConnectionKind::Fastboot {
            return "Bootloader / Fastboot ready".to_string();
        }
        if !self.is_online_adb() {
            return format!("ADB {}", self.state);
        }
        match self.platform {
            DevicePlatform::TrebleBoot => {
                if self.xnuhost_running {
                    format!("Zero-Android Treble GSI · xnuhost live (PID {})", self.xnuhost_pids)
                } else {
                    "Zero-Android Treble GSI · xnuhost idle".to_string()
                }
            }
            DevicePlatform::SamsungOneOs => {
                if self.xnuhost_running {
                    format!("OneOS side-by-side · xnuhost live (PID {})", self.xnuhost_pids)
                } else if self.has_oneos_app {
                    "OneOS app installed · ready to switch".to_string()
                } else {
                    "Samsung One UI · ready for OneOS setup".to_string()
                }
            }
            DevicePlatform::AndroidOneTreble => {
                if self.xnuhost_running {
                    format!("Treble Android · xnuhost live (PID {})", self.xnuhost_pids)
                } else {
                    "Treble Android host · ready for standalone or slot _b GSI".to_string()
                }
            }
            _ => {
                if self.xnuhost_running {
                    format!("xnuhost live (PID {})", self.xnuhost_pids)
                } else {
                    self.root_status.clone()
                }
            }
        }
    }
}

#[derive(Debug, Clone, Default)]
pub struct DeviceScanReport {
    pub devices: Vec<ConnectedDevice>,
    pub adb_available: bool,
    pub fastboot_available: bool,
    pub notes: Vec<String>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct AdbDeviceRow {
    pub serial: String,
    pub state: String,
    pub product: String,
    pub model: String,
    pub device: String,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct FastbootDeviceRow {
    pub serial: String,
    pub mode: String,
}

/// Parse `adb devices -l` output into structured rows.
pub fn parse_adb_devices(output: &str) -> Vec<AdbDeviceRow> {
    let mut rows = Vec::new();
    for raw in output.lines() {
        let line = raw.trim();
        if line.is_empty() || line.starts_with("List of devices") || line.starts_with('*') {
            continue;
        }
        let mut parts = line.split_whitespace();
        let Some(serial) = parts.next() else {
            continue;
        };
        let Some(state) = parts.next() else {
            continue;
        };
        let mut product = String::new();
        let mut model = String::new();
        let mut device = String::new();
        for tok in parts {
            if let Some(v) = tok.strip_prefix("product:") {
                product = v.to_string();
            } else if let Some(v) = tok.strip_prefix("model:") {
                model = v.replace('_', " ");
            } else if let Some(v) = tok.strip_prefix("device:") {
                device = v.to_string();
            }
        }
        rows.push(AdbDeviceRow { serial: serial.to_string(), state: state.to_string(), product, model, device });
    }
    rows
}

/// Parse `fastboot devices -l` output into structured rows.
pub fn parse_fastboot_devices(output: &str) -> Vec<FastbootDeviceRow> {
    let mut rows = Vec::new();
    for raw in output.lines() {
        let line = raw.trim();
        if line.is_empty() {
            continue;
        }
        let mut parts = line.split_whitespace();
        let Some(serial) = parts.next() else {
            continue;
        };
        let mode = parts.next().unwrap_or("fastboot").to_string();
        rows.push(FastbootDeviceRow { serial: serial.to_string(), mode });
    }
    rows
}

/// Auto-classify a connected device cleanly into Treble Boot, Samsung/OneOS, or Android One/Treble.
///
/// Priority order:
/// 1. Active standalone Treble boot (`ro.oneios.treble.standalone=1`) -> `TrebleBoot`.
/// 2. Verified OneOS package installed (`package:com.fahadali.oneos`), One UI build prop,
///    or Samsung Galaxy manufacturer/model/codename -> `SamsungOneOs`.
/// 3. Android One / Project Treble device (sprout/Mi A*/A-B slot/ro.treble.enabled) -> `AndroidOneTreble`.
/// 4. Fallback -> `GenericAndroid`.
#[allow(clippy::too_many_arguments)]
pub fn classify_device(
    manufacturer: &str,
    model: &str,
    codename: &str,
    active_slot: &str,
    treble_enabled: Option<bool>,
    treble_standalone: bool,
    has_oneos_app: bool,
    has_oneui: bool,
) -> DevicePlatform {
    if treble_standalone {
        return DevicePlatform::TrebleBoot;
    }

    let mfg = manufacturer.to_ascii_lowercase();
    let mdl = model.to_ascii_lowercase();
    let code = codename.to_ascii_lowercase();

    if has_oneos_app
        || has_oneui
        || mfg.contains("samsung")
        || mdl.starts_with("sm-")
        || mdl.contains("galaxy")
        || matches!(code.as_str(), "e3q" | "dm3q" | "pa3q" | "pa2q" | "a56x" | "e1q" | "e2q")
    {
        return DevicePlatform::SamsungOneOs;
    }

    if code.contains("sprout")
        || code == "laurel_sprout"
        || code == "jasmine_sprout"
        || code == "daisy_sprout"
        || mdl.contains("mi a3")
        || mdl.contains("mi a2")
        || mdl.contains("mi a1")
        || mdl.contains("android one")
        || mdl.contains("treble")
        || mdl.contains("gsi")
        || !active_slot.is_empty()
        || treble_enabled == Some(true)
    {
        return DevicePlatform::AndroidOneTreble;
    }

    DevicePlatform::GenericAndroid
}

/// Parse key=value lines emitted by our single-shot ADB property + log inventory probe.
#[derive(Debug, Default, Clone, PartialEq, Eq)]
pub struct AdbProbeInfo {
    pub manufacturer: String,
    pub model: String,
    pub codename: String,
    pub soc: String,
    pub active_slot: String,
    pub treble_enabled: Option<bool>,
    pub treble_standalone: bool,
    pub has_oneui: bool,
    pub xnuhost_pids: String,
    pub root_status: String,
    pub has_oneos_app: bool,
    pub has_oneios_root_sh: bool,
    pub phone_logs: Vec<PhoneLogFile>,
}

pub fn parse_adb_probe(output: &str) -> AdbProbeInfo {
    let mut info = AdbProbeInfo::default();
    let mut uid = String::new();
    let mut su_path = String::new();
    let mut platform_prop = String::new();
    let mut hw_prop = String::new();
    let mut soc_model = String::new();

    for line in output.lines() {
        let Some((k, v)) = line.split_once('=') else {
            continue;
        };
        let v = v.trim().trim_end_matches('\r');
        match k.trim() {
            "manufacturer" => info.manufacturer = v.to_string(),
            "model" => info.model = v.to_string(),
            "device" => info.codename = v.to_string(),
            "soc_model" => soc_model = v.to_string(),
            "platform" => platform_prop = v.to_string(),
            "hardware" => hw_prop = v.to_string(),
            "slot" => info.active_slot = v.to_string(),
            "treble" => {
                if v == "true" || v == "1" {
                    info.treble_enabled = Some(true);
                } else if v == "false" || v == "0" {
                    info.treble_enabled = Some(false);
                }
            }
            "treble_standalone" => {
                info.treble_standalone = v == "1" || v.eq_ignore_ascii_case("true");
            }
            "oneui" => {
                info.has_oneui = !v.is_empty();
            }
            "xnuhost_pid" => {
                info.xnuhost_pids = v.to_string();
            }
            "uid" => uid = v.to_string(),
            "su" => su_path = v.to_string(),
            // Strictly require `package:` output from `pm list packages` so errors like
            // `cmd: Can't find service: package` NEVER false-positive as OneOS installed!
            "oneos_pkg" => {
                info.has_oneos_app = v.starts_with("package:");
            }
            "has_root_sh" => {
                info.has_oneios_root_sh = v == "1";
            }
            "phone_log" => {
                if let Some(entry) = parse_phone_log_line(v) {
                    info.phone_logs.push(entry);
                }
            }
            _ => {}
        }
    }

    // Sort on-phone logs: xnuhost.log first, ioslog.log right after it, then everything else newest first.
    fn phone_log_rank(name: &str) -> u8 {
        match name {
            "xnuhost.log" => 0,
            "ioslog.log" => 1,
            _ => 2,
        }
    }
    info.phone_logs.sort_by(|a, b| {
        phone_log_rank(&a.name)
            .cmp(&phone_log_rank(&b.name))
            .then_with(|| b.modified_secs.cmp(&a.modified_secs))
            .then_with(|| a.name.cmp(&b.name))
    });

    info.soc = if !soc_model.is_empty() && !platform_prop.is_empty() && soc_model != platform_prop {
        format!("{soc_model} ({platform_prop})")
    } else if !soc_model.is_empty() {
        soc_model
    } else if !platform_prop.is_empty() {
        platform_prop
    } else {
        hw_prop
    };

    info.root_status = if uid == "0" {
        "Root (uid=0)".to_string()
    } else if !su_path.is_empty() {
        format!("Root via su ({su_path})")
    } else {
        "Unrooted / su not found".to_string()
    };

    info
}

fn parse_phone_log_line(raw: &str) -> Option<PhoneLogFile> {
    let mut parts = raw.splitn(4, '|');
    let source_dir = parts.next()?.trim();
    let size_str = parts.next()?.trim();
    let mtime_str = parts.next()?.trim();
    let remote_path = parts.next()?.trim();
    if remote_path.is_empty() || !remote_path.starts_with('/') {
        return None;
    }
    let name = remote_path.rsplit('/').next()?.to_string();
    if name.is_empty() || name.contains('*') {
        return None;
    }
    let size_bytes = size_str.parse::<u64>().unwrap_or(0);
    let modified_secs = mtime_str.parse::<u64>().unwrap_or(0);
    Some(PhoneLogFile {
        name,
        remote_path: remote_path.to_string(),
        source_dir: source_dir.to_string(),
        size_bytes,
        modified_secs,
    })
}

/// Scan connected ADB and Fastboot devices (safe to run on a background thread).
pub fn scan_devices(paths: &RepoPaths) -> DeviceScanReport {
    let mut report = DeviceScanReport::default();

    // 1. ADB scan
    match Command::new("adb").args(["devices", "-l"]).output() {
        Ok(out) => {
            report.adb_available = true;
            let stdout = String::from_utf8_lossy(&out.stdout);
            for row in parse_adb_devices(&stdout) {
                if row.state == "device" {
                    let probe = probe_adb_device(&row.serial);

                    let model = if !probe.model.is_empty() { probe.model.clone() } else { row.model.clone() };
                    let codename = if !probe.codename.is_empty() { probe.codename.clone() } else { row.device.clone() };
                    let platform = classify_device(
                        &probe.manufacturer,
                        &model,
                        &codename,
                        &probe.active_slot,
                        probe.treble_enabled,
                        probe.treble_standalone,
                        probe.has_oneos_app,
                        probe.has_oneui,
                    );

                    // Only invoke `oneios-tool phone status` when the OneOS root helper exists
                    // or on Samsung/OneOS — avoids false `oneios_root.sh: No such file` noise on Treble Boot!
                    let status_summary = if platform == DevicePlatform::SamsungOneOs || probe.has_oneios_root_sh {
                        fetch_phone_status_summary(paths, &row.serial)
                    } else {
                        String::new()
                    };

                    report.devices.push(ConnectedDevice {
                        serial: row.serial,
                        connection: ConnectionKind::Adb,
                        state: row.state,
                        manufacturer: probe.manufacturer,
                        model,
                        codename,
                        soc: probe.soc,
                        active_slot: if probe.active_slot.is_empty() {
                            "non-A/B".to_string()
                        } else {
                            probe.active_slot
                        },
                        treble_enabled: probe.treble_enabled,
                        treble_standalone: probe.treble_standalone,
                        xnuhost_running: !probe.xnuhost_pids.is_empty(),
                        xnuhost_pids: probe.xnuhost_pids,
                        has_oneos_app: probe.has_oneos_app,
                        has_oneios_root_sh: probe.has_oneios_root_sh,
                        root_status: probe.root_status,
                        platform,
                        phone_logs: probe.phone_logs,
                        phone_status_summary: status_summary,
                    });
                } else {
                    let platform = classify_device("", &row.model, &row.device, "", None, false, false, false);
                    report.devices.push(ConnectedDevice {
                        serial: row.serial,
                        connection: ConnectionKind::Adb,
                        state: row.state.clone(),
                        manufacturer: String::new(),
                        model: row.model,
                        codename: row.device,
                        soc: String::new(),
                        active_slot: String::new(),
                        treble_enabled: None,
                        treble_standalone: false,
                        xnuhost_running: false,
                        xnuhost_pids: String::new(),
                        has_oneos_app: false,
                        has_oneios_root_sh: false,
                        root_status: format!("ADB state: {}", row.state),
                        platform,
                        phone_logs: Vec::new(),
                        phone_status_summary: String::new(),
                    });
                }
            }
        }
        Err(e) => {
            report.adb_available = false;
            report.notes.push(format!("adb unavailable: {e}"));
        }
    }

    // 2. Fastboot scan
    match Command::new("fastboot").args(["devices", "-l"]).output() {
        Ok(out) => {
            report.fastboot_available = true;
            let stdout = String::from_utf8_lossy(&out.stdout);
            for row in parse_fastboot_devices(&stdout) {
                report.devices.push(ConnectedDevice {
                    serial: row.serial,
                    connection: ConnectionKind::Fastboot,
                    state: row.mode,
                    manufacturer: String::new(),
                    model: "Fastboot Device".to_string(),
                    codename: String::new(),
                    soc: String::new(),
                    active_slot: "fastboot".to_string(),
                    treble_enabled: None,
                    treble_standalone: false,
                    xnuhost_running: false,
                    xnuhost_pids: String::new(),
                    has_oneos_app: false,
                    has_oneios_root_sh: false,
                    root_status: "Bootloader / Fastboot".to_string(),
                    platform: DevicePlatform::Fastboot,
                    phone_logs: Vec::new(),
                    phone_status_summary: String::new(),
                });
            }
        }
        Err(e) => {
            report.fastboot_available = false;
            report.notes.push(format!("fastboot unavailable: {e}"));
        }
    }

    report
}

fn probe_adb_device(serial: &str) -> AdbProbeInfo {
    let probe_cmd = concat!(
        "echo manufacturer=$(getprop ro.product.manufacturer); ",
        "echo model=$(getprop ro.product.model); ",
        "echo device=$(getprop ro.product.device); ",
        "echo soc_model=$(getprop ro.soc.model); ",
        "echo platform=$(getprop ro.board.platform); ",
        "echo hardware=$(getprop ro.hardware); ",
        "echo slot=$(getprop ro.boot.slot_suffix); ",
        "echo treble=$(getprop ro.treble.enabled); ",
        "echo treble_standalone=$(getprop ro.oneios.treble.standalone); ",
        "echo oneui=$(getprop ro.build.version.oneui); ",
        "echo xnuhost_pid=$(pidof xnuhost 2>/dev/null || true); ",
        "echo uid=$(id -u); ",
        "echo su=$(which su 2>/dev/null || true); ",
        "echo has_root_sh=$(if [ -f /data/local/tmp/oneios/bin/oneios_root.sh ]; then echo 1; else echo 0; fi); ",
        "echo oneos_pkg=$(pm list packages com.fahadali.oneos 2>/dev/null | grep '^package:' | head -n 1 || true); ",
        "for dir in session logs; do ",
        "  for f in /data/local/tmp/oneios/$dir/*.log; do ",
        "    if [ -f \"$f\" ]; then ",
        "      sz=$(stat -c %s \"$f\" 2>/dev/null || wc -c < \"$f\" 2>/dev/null || echo 0); ",
        "      mt=$(stat -c %Y \"$f\" 2>/dev/null || echo 0); ",
        "      echo \"phone_log=$dir|$sz|$mt|$f\"; ",
        "    fi; ",
        "  done; ",
        "done"
    );
    match Command::new("adb").args(["-s", serial, "shell", probe_cmd]).output() {
        Ok(out) if out.status.success() => parse_adb_probe(&String::from_utf8_lossy(&out.stdout)),
        _ => AdbProbeInfo::default(),
    }
}

fn fetch_phone_status_summary(paths: &RepoPaths, serial: &str) -> String {
    if !paths.oneios_tool.is_compiled() {
        return String::new();
    }
    let (prog, mut args) = paths.oneios_tool.invocation();
    args.extend(["phone".to_string(), "-s".to_string(), serial.to_string(), "status".to_string()]);
    match Command::new(prog).args(args).current_dir(&paths.root).output() {
        Ok(out) => {
            let stdout = String::from_utf8_lossy(&out.stdout).trim().to_string();
            let stderr = String::from_utf8_lossy(&out.stderr).trim().to_string();
            if !stdout.is_empty() { stdout } else { stderr }
        }
        Err(_) => String::new(),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_adb_devices_list() {
        let sample = "\
List of devices attached
* daemon not running; starting now at tcp:5037
R5CX12345AB            device usb:1-2 product:e3qxxx model:SM_S928B device:e3q transport_id:1
514dc63dc64d           device usb:3-5 product:lineage_laurel_sprout model:Mi_A3 device:laurel_sprout transport_id:5
DEAD0001               unauthorized usb:1-4 transport_id:3
";
        let rows = parse_adb_devices(sample);
        assert_eq!(rows.len(), 3);
        assert_eq!(rows[0].serial, "R5CX12345AB");
        assert_eq!(rows[0].model, "SM S928B");
        assert_eq!(rows[0].device, "e3q");
        assert_eq!(rows[1].device, "laurel_sprout");
        assert_eq!(rows[2].state, "unauthorized");
    }

    #[test]
    fn parses_fastboot_devices_list() {
        let sample = "928374ab\tfastboot usb:1-3\n";
        let rows = parse_fastboot_devices(sample);
        assert_eq!(rows.len(), 1);
        assert_eq!(rows[0].serial, "928374ab");
        assert_eq!(rows[0].mode, "fastboot");
    }

    #[test]
    fn classifies_treble_boot_vs_treble_android_vs_samsung() {
        // Active zero-Android Treble GSI boot on Mi A3 slot _b
        assert_eq!(
            classify_device("Xiaomi", "Mi A3", "laurel_sprout", "_b", Some(true), true, false, false),
            DevicePlatform::TrebleBoot
        );
        // Mi A3 booted into Android on slot _a (NOT OneOS!)
        assert_eq!(
            classify_device("Xiaomi", "Mi A3", "laurel_sprout", "_a", Some(true), false, false, false),
            DevicePlatform::AndroidOneTreble
        );
        // Samsung S24 Ultra
        assert_eq!(
            classify_device("samsung", "SM-S928B", "e3q", "", Some(true), false, false, true),
            DevicePlatform::SamsungOneOs
        );
        // Pixel / Treble A/B
        assert_eq!(
            classify_device("Google", "Pixel 7", "panther", "_a", Some(true), false, false, false),
            DevicePlatform::AndroidOneTreble
        );
        assert_eq!(
            classify_device("Unknown", "Demo", "demo", "", Some(false), false, false, false),
            DevicePlatform::GenericAndroid
        );
    }

    #[test]
    fn parses_treble_boot_probe_and_phone_logs_without_oneos_false_positive() {
        let sample = "\
manufacturer=Xiaomi
model=Mi A3
device=laurel_sprout
soc_model=
platform=trinket
hardware=qcom
slot=_b
treble=true
treble_standalone=1
oneui=
xnuhost_pid=1273 1275
uid=0
su=
has_root_sh=0
oneos_pkg=cmd: Can't find service: package
phone_log=logs|1732835|1796069400|/data/local/tmp/oneios/logs/xnuhost.log
phone_log=logs|1714|1796067180|/data/local/tmp/oneios/logs/treble-init.log
";
        let info = parse_adb_probe(sample);
        assert_eq!(info.manufacturer, "Xiaomi");
        assert_eq!(info.codename, "laurel_sprout");
        assert_eq!(info.soc, "trinket");
        assert_eq!(info.active_slot, "_b");
        assert!(info.treble_standalone);
        assert_eq!(info.xnuhost_pids, "1273 1275");
        assert!(!info.has_oneos_app);
        assert!(!info.has_oneios_root_sh);
        assert_eq!(info.phone_logs.len(), 2);
        assert_eq!(info.phone_logs[0].name, "xnuhost.log");
        assert_eq!(info.phone_logs[0].size_bytes, 1732835);
        assert_eq!(info.phone_logs[1].name, "treble-init.log");
    }

    #[test]
    fn sorts_ioslog_right_after_xnuhost() {
        let sample = "\
phone_log=logs|4096|1796069999|/data/local/tmp/oneios/logs/treble-init.log
phone_log=session|8192|1796069500|/data/local/tmp/oneios/session/ioslog.log
phone_log=logs|2048|1796069100|/data/local/tmp/oneios/logs/ioslog.log
phone_log=session|65536|1796069200|/data/local/tmp/oneios/session/xnuhost.log
phone_log=logs|1024|1796069800|/data/local/tmp/oneios/logs/display.log
";
        let info = parse_adb_probe(sample);
        let paths: Vec<&str> = info.phone_logs.iter().map(|f| f.remote_path.as_str()).collect();
        assert_eq!(
            paths,
            vec![
                "/data/local/tmp/oneios/session/xnuhost.log",
                "/data/local/tmp/oneios/session/ioslog.log",
                "/data/local/tmp/oneios/logs/ioslog.log",
                "/data/local/tmp/oneios/logs/treble-init.log",
                "/data/local/tmp/oneios/logs/display.log",
            ]
        );
    }
}
