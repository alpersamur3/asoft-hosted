// SPDX-License-Identifier: MIT
//! `getprop`'s output (`[key]: [value]` lines): the per-slot SIM states and the radio facts telephony publishes.
//! Multi-SIM properties hold one value per slot separated by commas (`gsm.sim.state` = `ABSENT,ABSENT`).

use std::collections::BTreeMap;

/// A SIM slot's state, as `gsm.sim.state` names it (IccCardConstants' strings).
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum SimState {
    Absent,
    /// PIN_REQUIRED, PUK_REQUIRED, NETWORK_LOCKED
    Locked(String),
    /// READY, LOADED
    Ready,
    /// NOT_READY, UNKNOWN, empty
    NotReady,
    /// PERM_DISABLED, CARD_IO_ERROR, CARD_RESTRICTED
    Error(String),
    Other(String),
}

impl SimState {
    pub fn parse(s: &str) -> SimState {
        match s.trim() {
            "ABSENT" => SimState::Absent,
            "READY" | "LOADED" => SimState::Ready,
            "" | "NOT_READY" | "UNKNOWN" => SimState::NotReady,
            s @ ("PIN_REQUIRED" | "PUK_REQUIRED" | "NETWORK_LOCKED") => SimState::Locked(s.to_owned()),
            s @ ("PERM_DISABLED" | "CARD_IO_ERROR" | "CARD_RESTRICTED") => SimState::Error(s.to_owned()),
            s => SimState::Other(s.to_owned()),
        }
    }

    /// A card is in the slot (any state but absent or not read yet).
    pub fn present(&self) -> bool {
        !matches!(self, SimState::Absent | SimState::NotReady)
    }

    pub fn word(&self) -> String {
        match self {
            SimState::Absent => "absent".into(),
            SimState::Ready => "ready".into(),
            SimState::NotReady => "not ready".into(),
            SimState::Locked(s) | SimState::Error(s) | SimState::Other(s) => s.to_ascii_lowercase().replace('_', " "),
        }
    }
}

/// The properties the summary uses.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct Props {
    /// `gsm.sim.state`, one per slot
    pub sim: Vec<SimState>,
    /// `gsm.version.baseband` (first slot's): the modem firmware
    pub baseband: Option<String>,
    /// `persist.radio.multisim.config`: `dsds`, `dsda`, `ssss`
    pub multisim: Option<String>,
    /// `ril.data.intfprefix`: the data interfaces' prefix (`rmnet_data` on the S24 Ultra)
    pub data_prefix: Option<String>,
    /// `gsm.network.type`, one per slot (`LTE`, `NR`, `Unknown`)
    pub network_type: Vec<String>,
    /// `gsm.operator.alpha`, one per slot (short carrier label; empty when unregistered)
    pub operator_alpha: Vec<String>,
    /// `persist.radio.esim.slotswitch`: eSIM slot-switching mode (`tsds2` on S24 Ultra)
    pub esim_slotswitch: Option<String>,
    /// `gsm.version.ril-impl`: e.g. `Samsung RIL Preload`
    pub ril_impl: Option<String>,
    /// `persist.radio.airplane_mode_on` = 1
    pub airplane: bool,
}

/// Every `[key]: [value]` line of `getprop`; other lines are skipped. A value that spans lines is cut at the first.
pub fn parse_getprop(text: &str) -> BTreeMap<String, String> {
    let mut map = BTreeMap::new();
    for line in text.lines() {
        let line = line.trim();
        let Some(rest) = line.strip_prefix('[') else { continue };
        let Some((key, rest)) = rest.split_once("]: [") else { continue };
        let value = rest.strip_suffix(']').unwrap_or(rest);
        map.insert(key.to_owned(), value.to_owned());
    }
    map
}

fn split_slots(v: &str) -> Vec<String> {
    v.split(',').map(|s| s.trim().to_owned()).collect()
}

fn non_empty(v: Option<&String>) -> Option<String> {
    v.map(|s| s.trim().to_owned()).filter(|s| !s.is_empty())
}

impl Props {
    pub fn from_getprop(text: &str) -> Props {
        let map = parse_getprop(text);
        let sim = map.get("gsm.sim.state").map(|v| split_slots(v).iter().map(|s| SimState::parse(s)).collect());
        Props {
            sim: sim.unwrap_or_default(),
            baseband: map.get("gsm.version.baseband").and_then(|v| non_empty(split_slots(v).first())),
            multisim: non_empty(map.get("persist.radio.multisim.config")),
            data_prefix: non_empty(map.get("ril.data.intfprefix")),
            network_type: map.get("gsm.network.type").map(|v| split_slots(v)).unwrap_or_default(),
            operator_alpha: map.get("gsm.operator.alpha").map(|v| split_slots(v)).unwrap_or_default(),
            esim_slotswitch: non_empty(map.get("persist.radio.esim.slotswitch")),
            ril_impl: non_empty(map.get("gsm.version.ril-impl")),
            airplane: map.get("persist.radio.airplane_mode_on").map(|v| v.trim() == "1").unwrap_or(false),
        }
    }
}
