use serde::Deserialize;

/// A single active key=value entry parsed from `xnuhost.conf`.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ConfEntry {
    pub key: String,
    pub value: String,
}

/// Metadata for a switch from `oneios-tool switches --json`.
#[derive(Debug, Clone, Deserialize, PartialEq, Eq)]
pub struct SwitchSpec {
    pub name: String,
    #[serde(default)]
    pub kind: String,
    #[serde(default)]
    pub values: Option<Vec<String>>,
    #[serde(default)]
    pub default: Option<String>,
    #[serde(default)]
    pub group: String,
    #[serde(default)]
    pub title: String,
    #[serde(default)]
    pub help: String,
    #[serde(default)]
    pub phone: String,
    #[serde(default)]
    pub warning: Option<String>,
}

#[derive(Debug, Deserialize)]
struct SwitchesDoc {
    #[serde(default)]
    switches: Vec<SwitchSpec>,
}

/// Parse `oneios-tool phone conf show` output into active `key=value` entries.
pub fn parse_xnuhost_conf(text: &str) -> Vec<ConfEntry> {
    let mut entries = Vec::new();
    for raw in text.lines() {
        let line = raw.trim();
        if line.is_empty()
            || line.starts_with('#')
            || line.starts_with("===")
            || line.starts_with("(not set")
            || line.starts_with("no ")
        {
            continue;
        }
        if let Some((k, v)) = line.split_once('=') {
            let key = k.trim();
            let value = v.trim();
            if !key.is_empty() && !key.contains(char::is_whitespace) {
                entries.push(ConfEntry { key: key.to_string(), value: value.to_string() });
            }
        }
    }
    entries
}

/// Parse `oneios-tool switches --json`, falling back to curated core switches on error.
pub fn parse_switches_json(text: &str) -> Vec<SwitchSpec> {
    if let Ok(doc) = serde_json::from_str::<SwitchesDoc>(text)
        && !doc.switches.is_empty()
    {
        return doc.switches;
    }
    curated_default_switches()
}

/// Curated subset of high-impact switches used as fallback before `oneios-tool` is built.
pub fn curated_default_switches() -> Vec<SwitchSpec> {
    vec![
        SwitchSpec {
            name: "session-mode".into(),
            kind: "choice".into(),
            values: Some(vec!["hosted".into(), "takeover".into()]),
            default: Some("hosted".into()),
            group: "Session".into(),
            title: "Session mode".into(),
            help: "hosted: iOS runs beside One UI. takeover: opt-in Android takeover for more RAM.".into(),
            phone: "tested".into(),
            warning: None,
        },
        SwitchSpec {
            name: "non-pac-emu".into(),
            kind: "choice".into(),
            values: Some(vec!["auto".into(), "0".into(), "1".into()]),
            default: Some("auto".into()),
            group: "CPU".into(),
            title: "Software PAC/LSE/RCpc emulation".into(),
            help: "auto: emulate ARMv8.3 PAC/LSE/RCpc only on non-PAC hosts (zero overhead on S24 Ultra).".into(),
            phone: "not booted".into(),
            warning: None,
        },
        SwitchSpec {
            name: "wifi".into(),
            kind: "choice".into(),
            values: Some(vec!["auto".into(), "off".into(), "tap".into(), "cell".into(), "sim".into()]),
            default: Some("auto".into()),
            group: "Hardware".into(),
            title: "Wi-Fi bridge".into(),
            help: "Select Wi-Fi bridge backend.".into(),
            phone: "tested".into(),
            warning: None,
        },
        SwitchSpec {
            name: "bluetooth".into(),
            kind: "choice".into(),
            values: Some(vec!["auto".into(), "virtual".into(), "hidl".into(), "sim".into()]),
            default: Some("auto".into()),
            group: "Hardware".into(),
            title: "Bluetooth bridge".into(),
            help: "Select Bluetooth bridge backend.".into(),
            phone: "tested".into(),
            warning: None,
        },
        SwitchSpec {
            name: "haptics".into(),
            kind: "choice".into(),
            values: Some(vec!["auto".into(), "off".into(), "sim".into()]),
            default: Some("auto".into()),
            group: "Hardware".into(),
            title: "Haptics bridge".into(),
            help: "Select haptics backend.".into(),
            phone: "tested".into(),
            warning: None,
        },
        SwitchSpec {
            name: "pen".into(),
            kind: "choice".into(),
            values: Some(vec!["auto".into(), "off".into()]),
            default: Some("auto".into()),
            group: "Hardware".into(),
            title: "S Pen input".into(),
            help: "Enable or disable S Pen stylus bridge.".into(),
            phone: "tested".into(),
            warning: None,
        },
    ]
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_xnuhost_conf_lines() {
        let raw = "\
# Mutable config
session-mode=hosted
wifi = auto
non-pac-emu=1
";
        let entries = parse_xnuhost_conf(raw);
        assert_eq!(entries.len(), 3);
        assert_eq!(entries[0].key, "session-mode");
        assert_eq!(entries[0].value, "hosted");
        assert_eq!(entries[1].key, "wifi");
        assert_eq!(entries[1].value, "auto");
    }

    #[test]
    fn parses_switches_json_and_falls_back_cleanly() {
        let sample = r#"{"version":1,"switches":[{"name":"wifi","kind":"choice","values":["auto","off"],"default":"auto","group":"Hardware","title":"Wi-Fi","help":"Wi-Fi bridge","phone":"tested"}]}"#;
        let parsed = parse_switches_json(sample);
        assert_eq!(parsed.len(), 1);
        assert_eq!(parsed[0].name, "wifi");

        let fallback = parse_switches_json("not json");
        assert!(!fallback.is_empty());
    }
}
