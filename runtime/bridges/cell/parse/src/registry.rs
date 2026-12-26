// SPDX-License-Identifier: MIT
//! `dumpsys telephony.registry`: the "last known state" block, one `Phone Id=N` section per slot, then the
//! device-wide lines (`mActiveDataSubId`, `mRadioPowerState`). The `local logs:` part after it is not read.
//! Kept per slot: registration, data connection, the data radio technology, the operator's short name and whether
//! the user's mobile data switch is on. Never kept: `mCallIncomingNumber`, cell identities, emergency numbers.

/// `ServiceState`'s registration states.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Reg {
    InService,
    OutOfService,
    EmergencyOnly,
    PowerOff,
    Unknown,
}

impl Reg {
    fn from_code(n: i64) -> Reg {
        match n {
            0 => Reg::InService,
            1 => Reg::OutOfService,
            2 => Reg::EmergencyOnly,
            3 => Reg::PowerOff,
            _ => Reg::Unknown,
        }
    }

    pub fn word(self) -> &'static str {
        match self {
            Reg::InService => "in service",
            Reg::OutOfService => "out of service",
            Reg::EmergencyOnly => "emergency only",
            Reg::PowerOff => "radio off",
            Reg::Unknown => "unknown",
        }
    }
}

/// `TelephonyManager.DATA_*` (`mDataConnectionState`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum DataState {
    Disconnected,
    Connecting,
    Connected,
    Suspended,
    Disconnecting,
    Handover,
    Unknown,
}

impl DataState {
    fn from_code(n: i64) -> DataState {
        match n {
            0 => DataState::Disconnected,
            1 => DataState::Connecting,
            2 => DataState::Connected,
            3 => DataState::Suspended,
            4 => DataState::Disconnecting,
            5 => DataState::Handover,
            _ => DataState::Unknown,
        }
    }

    pub fn word(self) -> &'static str {
        match self {
            DataState::Disconnected => "disconnected",
            DataState::Connecting => "connecting",
            DataState::Connected => "connected",
            DataState::Suspended => "suspended",
            DataState::Disconnecting => "disconnecting",
            DataState::Handover => "in handover",
            DataState::Unknown => "unknown",
        }
    }
}

/// One `Phone Id=N` section.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Slot {
    pub phone_id: u32,
    pub voice: Reg,
    pub data: Reg,
    pub data_state: DataState,
    /// `getRilDataRadioTechnology=14(LTE)`: the name in the brackets (`LTE`, `NR`, `Unknown`)
    pub data_rat: Option<String>,
    /// `mOperatorAlphaShort`, empty when not registered
    pub operator: Option<String>,
    /// `mUserMobileDataState`
    pub user_data_on: bool,
    /// `mCallState` != 0
    pub in_call: bool,
}

/// The whole block.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct Registry {
    pub slots: Vec<Slot>,
    /// `mActiveDataSubId` (-1: none)
    pub active_data_sub: Option<i64>,
    /// `mRadioPowerState`: 0 off, 1 on, 2 unavailable
    pub radio_power: Option<i64>,
}

/// The value after `key=` inside a `{a=1, b=2(X), ...}` line, up to the next `, ` or `}`.
fn field<'a>(line: &'a str, key: &str) -> Option<&'a str> {
    let mut from = 0;
    while let Some(at) = line[from..].find(key) {
        let start = from + at;
        let ok_before = start == 0 || matches!(line.as_bytes()[start - 1], b'{' | b' ' | b',');
        let after = start + key.len();
        if ok_before && line[after..].starts_with('=') {
            let rest = &line[after + 1..];
            let end = rest.find([',', '}']).unwrap_or(rest.len());
            return Some(rest[..end].trim());
        }
        from = after;
    }
    None
}

/// `1(OUT_OF_SERVICE)` -> 1; `14(LTE)` -> 14.
fn code(v: &str) -> Option<i64> {
    let digits = v.split('(').next()?.trim();
    digits.parse().ok()
}

/// `14(LTE)` -> `LTE`.
fn bracketed(v: &str) -> Option<String> {
    let inner = v.split_once('(')?.1;
    let inner = inner.strip_suffix(')').unwrap_or(inner);
    (!inner.is_empty()).then(|| inner.to_owned())
}

fn int_after(line: &str, key: &str) -> Option<i64> {
    line.strip_prefix(key)?.trim().parse().ok()
}

impl Registry {
    pub fn parse(text: &str) -> Registry {
        let mut reg = Registry::default();
        let mut cur: Option<Slot> = None;
        for raw in text.lines() {
            let line = raw.trim();
            if line.starts_with("local logs:") {
                break;
            }
            if let Some(id) = line.strip_prefix("Phone Id=") {
                if let Some(slot) = cur.take() {
                    reg.slots.push(slot);
                }
                cur = Some(Slot {
                    phone_id: id.trim().parse().unwrap_or(reg.slots.len() as u32),
                    voice: Reg::Unknown,
                    data: Reg::Unknown,
                    data_state: DataState::Unknown,
                    data_rat: None,
                    operator: None,
                    user_data_on: false,
                    in_call: false,
                });
                continue;
            }
            // A device-wide line (two spaces of indent, not four) ends the slot sections.
            let device_wide = raw.starts_with("  m") && !raw.starts_with("    ");
            if device_wide {
                if let Some(slot) = cur.take() {
                    reg.slots.push(slot);
                }
                if let Some(n) = int_after(line, "mActiveDataSubId=") {
                    reg.active_data_sub = Some(n);
                } else if let Some(n) = int_after(line, "mRadioPowerState=") {
                    reg.radio_power = Some(n);
                }
                continue;
            }
            let Some(slot) = cur.as_mut() else { continue };
            if let Some(n) = int_after(line, "mCallState=") {
                slot.in_call = n != 0;
            } else if let Some(n) = int_after(line, "mDataConnectionState=") {
                slot.data_state = DataState::from_code(n);
            } else if let Some(v) = line.strip_prefix("mUserMobileDataState=") {
                slot.user_data_on = v.trim() == "true";
            } else if line.starts_with("mServiceState=") {
                if let Some(n) = field(line, "mVoiceRegState").and_then(code) {
                    slot.voice = Reg::from_code(n);
                }
                if let Some(n) = field(line, "mDataRegState").and_then(code) {
                    slot.data = Reg::from_code(n);
                }
                slot.data_rat = field(line, "getRilDataRadioTechnology").and_then(bracketed);
                slot.operator = field(line, "mOperatorAlphaShort").filter(|s| !s.is_empty()).map(str::to_owned);
            }
        }
        if let Some(slot) = cur.take() {
            reg.slots.push(slot);
        }
        reg
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn field_matches_whole_keys_only() {
        let l = "mServiceState={mVoiceRegState=0(IN_SERVICE), mDataRegState=1(OUT_OF_SERVICE), mOperatorAlphaShort=Op}";
        assert_eq!(field(l, "mDataRegState"), Some("1(OUT_OF_SERVICE)"));
        assert_eq!(field(l, "mOperatorAlphaShort"), Some("Op"));
        assert_eq!(field(l, "RegState"), None);
        assert_eq!(code("14(LTE)"), Some(14));
        assert_eq!(bracketed("14(LTE)").as_deref(), Some("LTE"));
        assert_eq!(bracketed("0"), None);
    }
}
