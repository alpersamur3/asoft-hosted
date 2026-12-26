//! Structured session telemetry extracted from a redacted `xnuhost-session.log` for app reports:
//! FPS history (`display: N s: flushes M`), temperature and battery discharge history
//! (`thermal: N s: host CPU ...; battery T C, Discharging -X mA, case C C, SoC S C`), thermal
//! level transitions (`thermal: <level> (was ...)`), and kernel/host fault counts via
//! [`crate::app_summary::summarize_text`]. Output is compact, capped (at most 60 samples per
//! series), and contains no personal or hardware identifiers.

use crate::app_summary;
use crate::parse::{self, boots, Src};
use crate::summary::{part_of, PARTS};
use serde_json::{json, Value};
use std::path::Path;

const MAX_SAMPLES: usize = 60;

#[derive(Clone, Debug, PartialEq)]
pub struct FpsPoint {
    pub t: u64,
    pub fps: f64,
}

#[derive(Clone, Debug, PartialEq)]
pub struct TempPoint {
    pub t: u64,
    pub soc_c: Option<f64>,
    pub case_c: Option<f64>,
    pub bat_c: Option<f64>,
}

#[derive(Clone, Debug, PartialEq)]
pub struct BatteryPoint {
    pub t: u64,
    pub ma: Option<i64>,
    pub state: String,
}

#[derive(Clone, Debug, Default, PartialEq)]
pub struct Telemetry {
    pub duration_s: u64,
    pub fps_samples: Vec<FpsPoint>,
    pub temp_samples: Vec<TempPoint>,
    pub battery_samples: Vec<BatteryPoint>,
    pub peak_level: Option<String>,
    pub panics: usize,
    pub kernel_faults: usize,
    pub host_faults: usize,
    pub jetsam: usize,
    pub crashes: usize,
    pub exit_reason: Option<String>,
    pub first_panic: Option<String>,
    /// Subsystems that ran with no detected error lines in the last boot.
    pub worked: Vec<String>,
    /// Subsystems that logged an error/failure line: `(subsystem, first_problem_line)`.
    pub failed: Vec<(String, String)>,
    /// PII-free allow-listed lines from `$STAGE/config/xnuhost.conf`.
    pub config: Vec<String>,
}

fn round1(v: f64) -> f64 {
    (v * 10.0).round() / 10.0
}

fn downsample<T: Clone>(items: &[T], max: usize) -> Vec<T> {
    if items.len() <= max || max == 0 {
        return items.to_vec();
    }
    let last = items.len() - 1;
    (0..max).map(|i| items[(i * last) / (max - 1)].clone()).collect()
}

fn parse_number_after(text: &str, needle: &str) -> Option<f64> {
    let idx = text.find(needle)?;
    let rest = text[idx + needle.len()..].trim_start();
    let end = rest.bytes().take_while(|b| b.is_ascii_digit() || *b == b'.' || *b == b'-' || *b == b'+').count();
    if end == 0 {
        return None;
    }
    rest[..end].parse::<f64>().ok().filter(|v| v.is_finite())
}

fn thermal_rank(level: &str) -> u8 {
    match level {
        "nominal" => 0,
        "fair" => 1,
        "serious" | "heavy" => 2,
        "critical" | "trapping" | "sleeping" => 3,
        _ => 0,
    }
}

const TRACKED_SUBSYSTEMS: &[&str] = &[
    "thermal",
    "display",
    "gpu",
    "input",
    "brightness",
    "haptics",
    "battery",
    "bluetooth",
    "wifi",
    "audio",
    "camera",
    "encoder",
    "usb",
];

fn looks_like_problem(line: &str) -> bool {
    let low = line.to_ascii_lowercase();
    if low.contains("0 failed") || low.contains("0 errors") || low.contains("refused 0") {
        return false;
    }
    ["failed", "error", "timed out", "timeout", "panic", "fault", "crash", "unavailable", "broken", "refused"]
        .iter()
        .any(|w| low.contains(w))
}

fn is_sensitive_config_key(key: &str) -> bool {
    let low = key.trim().to_ascii_lowercase();
    [
        "identity",
        "serial",
        "imei",
        "meid",
        "iccid",
        "imsi",
        "mac",
        "udid",
        "ecid",
        "mlb",
        "token",
        "secret",
        "pass",
        "key",
        "email",
        "phone",
        "account",
        "apple",
        "ssid",
        "psk",
        "wifi-pass",
    ]
    .iter()
    .any(|w| low.contains(w))
}

/// Read `$STAGE/config/xnuhost.conf`, keeping only non-sensitive settings and passing them through `engine`.
pub fn redacted_config_lines(stage: &str, engine: &mut crate::redact::Engine) -> Vec<String> {
    let path = Path::new(stage).join("config/xnuhost.conf");
    let Ok(raw) = std::fs::read_to_string(&path) else {
        return Vec::new();
    };
    let mut out = Vec::new();
    for line in raw.lines() {
        let trimmed = line.trim();
        if trimmed.is_empty() || trimmed.starts_with('#') {
            continue;
        }
        let Some((k, _)) = trimmed.split_once('=') else {
            continue;
        };
        if is_sensitive_config_key(k) {
            continue;
        }
        let (clean, _, _) = engine.redact(trimmed);
        let capped: String = clean.chars().take(120).collect();
        out.push(capped);
        if out.len() >= 64 {
            break;
        }
    }
    out
}

/// Extract structured telemetry from the last boot in a redacted `xnuhost-session.log`.
pub fn extract(text: &str) -> Telemetry {
    let log = parse::parse("xnuhost-session.log", text.as_bytes());
    let boot_list = boots(&log);
    let Some(last_boot) = boot_list.last() else {
        return Telemetry::default();
    };
    let start_t = last_boot.start_time.unwrap_or(0.0);
    let end_t = log.recs.get(last_boot.end.saturating_sub(1)).and_then(|r| r.time).unwrap_or(start_t);
    let duration_s = (end_t - start_t).max(0.0).round() as u64;

    let mut fps_samples = Vec::new();
    let mut temp_samples = Vec::new();
    let mut battery_samples = Vec::new();
    let mut peak_level: Option<String> = None;
    let mut kernel_faults = 0usize;
    let mut host_faults = 0usize;
    let mut jetsam = 0usize;
    let mut part_seen = vec![false; PARTS.len()];
    let mut part_problem: Vec<Option<String>> = vec![None; PARTS.len()];

    for r in &log.recs[last_boot.first..last_boot.end] {
        let rel_t = (r.time.unwrap_or(start_t) - start_t).max(0.0).round() as u64;
        let line = r.text.as_str();
        if let Some(pidx) = part_of(r) {
            part_seen[pidx] = true;
            if part_problem[pidx].is_none() && (matches!(r.src, Src::Host('E')) || looks_like_problem(line)) {
                part_problem[pidx] = Some(line.chars().take(160).collect());
            }
        }
        match r.src {
            Src::Host(_) => {
                if let Some(rest) = line.strip_prefix("display: ") {
                    if let (Some(secs), Some(flushes)) = (
                        rest.split(" s:").next().and_then(|s| s.trim().parse::<f64>().ok()),
                        parse_number_after(rest, ": flushes "),
                    ) {
                        if secs > 0.0 && flushes >= 0.0 {
                            fps_samples.push(FpsPoint { t: rel_t, fps: round1(flushes / secs) });
                        }
                    }
                } else if let Some(rest) = line.strip_prefix("thermal: ") {
                    if let Some(end) = rest.find(" (was ") {
                        let lvl = rest[..end].trim();
                        if !lvl.contains(' ') {
                            if peak_level.as_deref().map_or(true, |cur| thermal_rank(lvl) > thermal_rank(cur)) {
                                peak_level = Some(lvl.to_string());
                            }
                        }
                        let soc_c = parse_number_after(rest, "SoC ");
                        let case_c = parse_number_after(rest, "case ");
                        let bat_c = parse_number_after(rest, "battery ");
                        if soc_c.is_some() || case_c.is_some() || bat_c.is_some() {
                            temp_samples.push(TempPoint {
                                t: rel_t,
                                soc_c: soc_c.map(round1),
                                case_c: case_c.map(round1),
                                bat_c: bat_c.map(round1),
                            });
                        }
                    } else if rest.contains(": host CPU ") {
                        let bat_c = parse_number_after(rest, "; battery ");
                        let case_c = parse_number_after(rest, ", case ");
                        let soc_c = parse_number_after(rest, ", SoC ");
                        if soc_c.is_some() || case_c.is_some() || bat_c.is_some() {
                            temp_samples.push(TempPoint {
                                t: rel_t,
                                soc_c: soc_c.map(round1),
                                case_c: case_c.map(round1),
                                bat_c: bat_c.map(round1),
                            });
                        }
                        // Parse battery state and mA after "; battery <temp> C, "
                        if let Some(b_idx) = rest.find("; battery ") {
                            let tail = &rest[b_idx + "; battery ".len()..];
                            if let Some(c_idx) = tail.find(" C, ") {
                                let after_c = &tail[c_idx + 4..];
                                let state =
                                    after_c.split(|c: char| c == ' ' || c == ',').next().unwrap_or("").to_string();
                                let ma = parse_number_after(after_c, " ").and_then(|v| {
                                    if after_c.contains("mA") {
                                        Some(v.round() as i64)
                                    } else {
                                        None
                                    }
                                });
                                if !state.is_empty() || ma.is_some() {
                                    battery_samples.push(BatteryPoint { t: rel_t, ma, state });
                                }
                            }
                        }
                    }
                } else if line.starts_with("kernel fault with no exception upcall") {
                    kernel_faults += 1;
                } else if line.starts_with("fault inside a host call:") || line.starts_with("fault on a host thread:") {
                    host_faults += 1;
                }
            }
            Src::Guest => {
                if line.starts_with("memorystatus: killing_highwater_process")
                    || line.starts_with("memorystatus: killing_specific_process")
                    || line.contains("jetsam")
                {
                    jetsam += 1;
                }
            }
            Src::Raw => {}
        }
    }

    let app_sum = app_summary::summarize(text.lines(), true);
    let crashes = app_sum.deaths.iter().map(|d| d.count).sum();
    let mut worked = Vec::new();
    let mut failed = Vec::new();
    for (i, part) in PARTS.iter().enumerate() {
        if !TRACKED_SUBSYSTEMS.contains(&part.name) || !part_seen[i] {
            continue;
        }
        if let Some(prob) = &part_problem[i] {
            failed.push((part.name.to_string(), prob.clone()));
        } else {
            worked.push(part.name.to_string());
        }
    }

    Telemetry {
        duration_s,
        fps_samples,
        temp_samples,
        battery_samples,
        peak_level,
        panics: app_sum.panics,
        kernel_faults,
        host_faults,
        jetsam,
        crashes,
        exit_reason: Some(app_sum.end.text).filter(|s| !s.is_empty()),
        first_panic: app_sum.panic.map(|p| p.chars().take(240).collect()),
        worked,
        failed,
        config: Vec::new(),
    }
}

impl Telemetry {
    pub fn to_json(&self) -> Value {
        let fps_vals: Vec<f64> = self.fps_samples.iter().map(|p| p.fps).collect();
        let fps_avg =
            if fps_vals.is_empty() { None } else { Some(round1(fps_vals.iter().sum::<f64>() / fps_vals.len() as f64)) };
        let fps_min = fps_vals.iter().copied().reduce(f64::min).map(round1);
        let fps_max = fps_vals.iter().copied().reduce(f64::max).map(round1);
        let fps_ds: Vec<Value> =
            downsample(&self.fps_samples, MAX_SAMPLES).into_iter().map(|p| json!({"t": p.t, "v": p.fps})).collect();

        let soc_vals: Vec<f64> = self.temp_samples.iter().filter_map(|p| p.soc_c).collect();
        let case_vals: Vec<f64> = self.temp_samples.iter().filter_map(|p| p.case_c).collect();
        let bat_vals: Vec<f64> = self.temp_samples.iter().filter_map(|p| p.bat_c).collect();
        let soc_avg =
            if soc_vals.is_empty() { None } else { Some(round1(soc_vals.iter().sum::<f64>() / soc_vals.len() as f64)) };
        let soc_max = soc_vals.iter().copied().reduce(f64::max).map(round1);
        let case_max = case_vals.iter().copied().reduce(f64::max).map(round1);
        let bat_max = bat_vals.iter().copied().reduce(f64::max).map(round1);
        let temp_ds: Vec<Value> = downsample(&self.temp_samples, MAX_SAMPLES)
            .into_iter()
            .map(|p| {
                let mut m = serde_json::Map::new();
                m.insert("t".into(), json!(p.t));
                if let Some(v) = p.soc_c {
                    m.insert("soc".into(), json!(v));
                }
                if let Some(v) = p.case_c {
                    m.insert("case".into(), json!(v));
                }
                if let Some(v) = p.bat_c {
                    m.insert("bat".into(), json!(v));
                }
                Value::Object(m)
            })
            .collect();

        // Discharge current magnitude in mA (positive for discharging).
        let discharge_ma: Vec<i64> = self
            .battery_samples
            .iter()
            .filter_map(|p| {
                let ma = p.ma?;
                if p.state.eq_ignore_ascii_case("Discharging") || ma < 0 {
                    Some(ma.abs())
                } else {
                    None
                }
            })
            .collect();
        let discharge_avg = if discharge_ma.is_empty() {
            None
        } else {
            Some(discharge_ma.iter().sum::<i64>() / discharge_ma.len() as i64)
        };
        let discharge_peak = discharge_ma.iter().copied().max();
        let bat_ds: Vec<Value> = downsample(&self.battery_samples, MAX_SAMPLES)
            .into_iter()
            .map(|p| json!({"t": p.t, "ma": p.ma, "state": p.state}))
            .collect();

        json!({
            "duration_s": self.duration_s,
            "fps": {
                "avg": fps_avg,
                "min": fps_min,
                "max": fps_max,
                "samples": fps_ds,
            },
            "temp": {
                "soc_avg_c": soc_avg,
                "soc_max_c": soc_max,
                "case_max_c": case_max,
                "battery_max_c": bat_max,
                "peak_level": self.peak_level,
                "samples": temp_ds,
            },
            "battery": {
                "discharge_avg_ma": discharge_avg,
                "discharge_peak_ma": discharge_peak,
                "samples": bat_ds,
            },
            "faults": {
                "panics": self.panics,
                "kernel_faults": self.kernel_faults,
                "host_faults": self.host_faults,
                "jetsam": self.jetsam,
                "crashes": self.crashes,
                "exit_reason": self.exit_reason,
                "first_panic": self.first_panic,
            },
            "worked": self.worked,
            "failed": self.failed.iter().map(|(p, msg)| json!({"part": p, "detail": msg})).collect::<Vec<_>>(),
            "config": self.config,
        })
    }

    /// Plain-text summary block appended to `summary.txt` inside the redacted bug-report ZIP.
    pub fn summary_block(&self) -> String {
        let mut s = String::new();
        if !self.worked.is_empty() {
            s.push_str(&format!("worked: {}\n", self.worked.join(", ")));
        }
        if !self.failed.is_empty() {
            s.push_str("failed:\n");
            for (part, detail) in &self.failed {
                s.push_str(&format!("  - {part}: {detail}\n"));
            }
        }
        if !self.config.is_empty() {
            s.push_str("config (redacted, non-identity):\n");
            for line in &self.config {
                s.push_str(&format!("  {line}\n"));
            }
        }
        s
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn extracts_fps_temp_battery_and_faults() {
        let log = "\
[   0.000] xnuhost I xnuhost: starting iOS 27
[  30.000] xnuhost I display: 30 s: flushes 1800, copy mean 420 us, max 900 us
[  30.000] xnuhost I thermal: 30 s: host CPU 45% of 800% (sys 10%, user 30%, irq 5%), swap in 0 out 0 KiB/s, xnuhost 200%; battery 38.5 C, Discharging -1200 mA, case 39.2 C, SoC 72.4 C (cpu-0)
[  60.000] xnuhost I display: 30 s: flushes 3600, copy mean 380 us, max 700 us
[  60.000] xnuhost I thermal: fair (was nominal; by SoC): case 41.0 C, SoC 81.5 C (cpu-0), battery 40.1 C
[  65.000] xnuhost I kernel fault with no exception upcall
[  70.000] xnuhost I return: clean return to One UI
";
        let t = extract(log);
        assert_eq!(t.duration_s, 70);
        assert_eq!(t.fps_samples.len(), 2);
        assert_eq!(t.fps_samples[0].fps, 60.0);
        assert_eq!(t.fps_samples[1].fps, 120.0);
        assert_eq!(t.peak_level.as_deref(), Some("fair"));
        assert_eq!(t.kernel_faults, 1);
        let j = t.to_json();
        assert_eq!(j["fps"]["avg"], 90.0);
        assert_eq!(j["temp"]["soc_max_c"], 81.5);
        assert_eq!(j["battery"]["discharge_avg_ma"], 1200);
        assert_eq!(j["faults"]["kernel_faults"], 1);
    }
}
