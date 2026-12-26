//! The stage's named log files (oneos/interface.md section 3, the boot-screen renderer, plus Treble standalone
//! logs/): one table for everything that names a log — `phone log`, `phone log --list`, `serve`'s `log`,
//! `log-summary` and `log-bundle`, on the phone and in the tools alike.

use anyhow::{bail, Result};

/// The stage's named log files: the id (`phone log --file`), its path below the stage, and what it is.
pub const FILES: [(&str, &str, &str); 10] = [
    (
        "xnuhost",
        "session/xnuhost.log",
        "this session's log, or the last one's (OneOS: session/xnuhost.log; Treble: logs/xnuhost.log)",
    ),
    (
        "ioslog",
        "session/ioslog.log",
        "live iOS os_log stream from oneios-oslog (OneOS: session/ioslog.log; Treble: logs/ioslog.log)",
    ),
    ("treble-init", "logs/treble-init.log", "standalone Project Treble GSI init script log"),
    ("switch", "switch.log", "the switch"),
    ("return", "return.log", "the return, with the watcher and the key readers"),
    ("outcome", "return.outcome", "how the last return ended"),
    (
        "display",
        "control/display.log",
        "the display helper's output (OneOS: control/display.log; Treble: logs/display.log)",
    ),
    (
        "bootui",
        "control/bootui/renderer.log",
        "the OneOS SurfaceControl boot-screen renderer (diagnostic for display=drm takeover)",
    ),
    ("watchdog", "control/watchdog_feeder.log", "the watchdog feeder"),
    ("usb", "control/usb.log", "the session's USB watcher: the gadget and adbd, its repairs"),
];

/// Alternate Treble/standalone paths checked when the primary OneOS path is missing or older.
pub fn treble_alt_rel(name: &str) -> Option<&'static str> {
    match name {
        "xnuhost" => Some("logs/xnuhost.log"),
        "ioslog" => Some("logs/ioslog.log"),
        "display" => Some("logs/display.log"),
        _ => None,
    }
}

/// Named previous-boot / Treble logs accepted explicitly under `logs/`.
pub const EXTRA_TREBLE_LOGS: [&str; 8] = [
    "logs/xnuhost.log",
    "logs/xnuhost.prev.log",
    "logs/xnuhost-prev.log",
    "logs/ioslog.log",
    "logs/ioslog.prev.log",
    "logs/display.log",
    "logs/display-prev.log",
    "logs/treble-init.log",
];

/// The file below the stage for a log's name: one of [`FILES`], a named Treble `logs/*.log`, or
/// `logs/xnuhost-<epoch>.log`. `feeder` is the watchdog feeder's other name (the app's logs verb).
pub fn rel_path_of(name: &str) -> Result<String> {
    let name = match name {
        "feeder" => "watchdog",
        other => other,
    };
    if let Some((_, path, _)) = FILES.iter().find(|(n, _, _)| *n == name) {
        return Ok(path.to_string());
    }
    if EXTRA_TREBLE_LOGS.contains(&name) {
        return Ok(name.to_string());
    }
    let earlier = name
        .strip_prefix("logs/xnuhost-")
        .and_then(|r| r.strip_suffix(".log"))
        .is_some_and(|e| !e.is_empty() && e.bytes().all(|b| b.is_ascii_digit()));
    if earlier {
        return Ok(name.to_string());
    }
    bail!("--file {name}: one of {} or logs/xnuhost-<epoch>.log (phone log --list)", FILES.map(|f| f.0).join(", "))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn names_and_paths() {
        assert_eq!(rel_path_of("xnuhost").unwrap(), "session/xnuhost.log");
        assert!(rel_path_of("session").is_err());
        assert_eq!(rel_path_of("switch").unwrap(), "switch.log");
        assert_eq!(rel_path_of("feeder").unwrap(), "control/watchdog_feeder.log");
        assert_eq!(rel_path_of("logs/xnuhost-1794000000.log").unwrap(), "logs/xnuhost-1794000000.log");
        assert!(rel_path_of("logs/xnuhost-day.log").is_err());
        assert!(rel_path_of("logs/../secret").is_err());
        assert_eq!(treble_alt_rel("display"), Some("logs/display.log"));
    }
}
