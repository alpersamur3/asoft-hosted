// SPDX-License-Identifier: MIT
//! onecell-parse: the phone's cellular state from Android's own text, and what xnuhost's `wifi=cell` uplink would carry
//! (docs/cellular.md, stage 1). Four inputs, all read as root beside One UI (or `getprop` + `ip route get` inside a
//! session when zygote is stopped):
//!
//! | input | module | what is kept |
//! |---|---|---|
//! | `getprop` | [`props`] | SIM state per slot, baseband version, multi-SIM mode, data interface prefix, airplane mode |
//! | `dumpsys telephony.registry` | [`registry`] | per slot: registration, data connection, data RAT, operator short name, mobile data switch |
//! | `dumpsys isub` | [`isub`] | counts: active subscriptions (slot, eSIM or not), stored profiles, eSIM profiles, data sub ids |
//! | `ip -4 route get 1.1.1.1` | [`uplink`] | the default network's interface and table |
//!
//! No ICCID, IMSI, EID, phone number or cell identity is kept: the dumps carry them, the parsers skip them.
//! [`Snapshot::summary`] is one line (`cell: ...`) and [`Snapshot::cell_uplink`] the verdict for `wifi=cell`.

pub mod isub;
pub mod props;
pub mod registry;
pub mod uplink;

use registry::{DataState, Reg};
use uplink::{Kind, Uplink};

/// Everything read before a switch (or in-session from `getprop` + `ip route get` when zygote is stopped).
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct Snapshot {
    pub props: props::Props,
    pub registry: registry::Registry,
    pub subs: isub::Subs,
    pub uplink: Option<Uplink>,
}

/// What `wifi=cell` would give iOS with the phone as it is now.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum CellUplink {
    /// the default network is a modem data interface and a slot's data is connected: iOS's data goes over mobile data
    MobileData { dev: String, slot: u32, rat: Option<String> },
    /// the default network is One UI's Wi-Fi: iOS gets the Wi-Fi's internet through the NAT, not mobile data
    Wifi { dev: String },
    /// another default network (VPN, USB tethering)
    Other { dev: String },
    /// no default network; the reason, most basic first
    None { reason: String },
}

impl CellUplink {
    pub fn line(&self) -> String {
        match self {
            CellUplink::MobileData { dev, slot, rat } => {
                let rat = rat.as_deref().map(|r| format!(" {r}")).unwrap_or_default();
                format!("over mobile data ({dev}, SIM{}{rat})", slot + 1)
            }
            CellUplink::Wifi { dev } => format!("over One UI's Wi-Fi ({dev}), not mobile data"),
            CellUplink::Other { dev } => format!("over {dev} (neither Wi-Fi nor mobile data)"),
            CellUplink::None { reason } => format!("no uplink: {reason}"),
        }
    }
}

impl Snapshot {
    pub fn parse(getprop: &str, registry: &str, isub: &str, route_get: &str) -> Snapshot {
        let props = props::Props::from_getprop(getprop);
        let uplink = uplink::parse_route_get(route_get, props.data_prefix.as_deref());
        Snapshot { props, registry: registry::Registry::parse(registry), subs: isub::Subs::parse(isub), uplink }
    }

    /// Snapshot built inside a running iOS session where zygote/system_server is stopped (`dumpsys` unavailable):
    /// uses only `getprop` and `ip -4 route get 1.1.1.1`.
    pub fn parse_session(getprop: &str, route_get: &str) -> Snapshot {
        Self::parse(getprop, "", "", route_get)
    }

    pub fn slot_count(&self) -> usize {
        self.props.sim.len().max(self.registry.slots.len())
    }

    fn slot(&self, i: usize) -> Option<&registry::Slot> {
        self.registry.slots.iter().find(|s| s.phone_id as usize == i)
    }

    fn prop_rat(&self, i: usize) -> Option<String> {
        self.props
            .network_type
            .get(i)
            .map(|s| s.trim())
            .filter(|s| !s.is_empty() && !s.eq_ignore_ascii_case("Unknown"))
            .map(str::to_owned)
    }

    fn prop_operator(&self, i: usize) -> Option<&str> {
        self.props.operator_alpha.get(i).map(|s| s.trim()).filter(|s| !s.is_empty())
    }

    /// The slot (0-based) whose SIM carries data by `gsm.sim.state`: the first READY one, else the first with a card
    /// (PIN-locked, ...), else None. Works in a session (getprop only): xnuhost opens its IRadio client on this slot.
    pub fn data_slot(&self) -> Option<usize> {
        let sim = &self.props.sim;
        sim.iter().position(|s| matches!(s, props::SimState::Ready)).or_else(|| sim.iter().position(|s| s.present()))
    }

    /// The verdict for `wifi=cell`.
    pub fn cell_uplink(&self) -> CellUplink {
        if let Some(up) = &self.uplink {
            return match up.kind {
                Kind::Cellular => {
                    if self.registry.slots.is_empty() {
                        // In a session (zygote stopped) or without dumpsys: infer active slot and RAT from getprop.
                        let ready_slot = self.data_slot().unwrap_or(0);
                        let rat = self.prop_rat(ready_slot);
                        CellUplink::MobileData { dev: up.dev.clone(), slot: ready_slot as u32, rat }
                    } else {
                        let connected = (0..self.slot_count())
                            .filter_map(|i| self.slot(i))
                            .find(|s| s.data_state == DataState::Connected);
                        match connected {
                            Some(s) => CellUplink::MobileData {
                                dev: up.dev.clone(),
                                slot: s.phone_id,
                                rat: s.data_rat.clone(),
                            },
                            // The route is there but telephony says no slot is connected: a call being torn down.
                            None => CellUplink::None {
                                reason: format!("{} is the default route but no slot's data is connected", up.dev),
                            },
                        }
                    }
                }
                Kind::Wifi => CellUplink::Wifi { dev: up.dev.clone() },
                Kind::Other => CellUplink::Other { dev: up.dev.clone() },
            };
        }
        CellUplink::None { reason: self.why_no_data() }
    }

    /// Why no slot carries data, the most basic cause first.
    fn why_no_data(&self) -> String {
        if self.props.airplane {
            return "airplane mode is on".into();
        }
        if self.registry.radio_power == Some(0) {
            return "the radio is off".into();
        }
        let present: Vec<usize> = (0..self.props.sim.len()).filter(|&i| self.props.sim[i].present()).collect();
        if present.is_empty() {
            return "no SIM (no card and no enabled eSIM profile)".into();
        }
        if let Some(&i) = present.iter().find(|&&i| matches!(self.props.sim[i], props::SimState::Locked(_))) {
            return format!("SIM{} is {}", i + 1, self.props.sim[i].word());
        }
        if self.registry.slots.is_empty() {
            return "no default IPv4 route (mobile data may be off or not connected)".into();
        }
        let in_service: Vec<&registry::Slot> =
            present.iter().filter_map(|&i| self.slot(i)).filter(|s| s.data == Reg::InService).collect();
        if in_service.is_empty() {
            return "no SIM is registered for data".into();
        }
        if !in_service.iter().any(|s| s.user_data_on) {
            return "mobile data is switched off in One UI".into();
        }
        "mobile data is on but not connected, and there is no Wi-Fi".into()
    }

    /// One line: `cell: SIM1 ready, LTE in service (Op), data connected; SIM2 absent (dsds); radio on; ...`.
    pub fn summary(&self) -> String {
        let mut slots = Vec::new();
        for i in 0..self.slot_count() {
            let sim = self.props.sim.get(i).cloned().unwrap_or(props::SimState::NotReady);
            let mut s = format!("SIM{} {}", i + 1, sim.word());
            if sim.present() {
                if let Some(r) = self.slot(i) {
                    let rat =
                        r.data_rat.as_deref().filter(|r| *r != "Unknown").map(|r| format!("{r} ")).unwrap_or_default();
                    let op = r.operator.as_deref().map(|o| format!(" ({o})")).unwrap_or_default();
                    s += &format!(", {rat}{}{op}, data {}", r.data.word(), r.data_state.word());
                    if !r.user_data_on {
                        s += " (mobile data off)";
                    }
                    if r.in_call {
                        s += ", in a call";
                    }
                } else {
                    if let Some(rat) = self.prop_rat(i) {
                        s += &format!(", {rat}");
                    }
                    if let Some(op) = self.prop_operator(i) {
                        s += &format!(" ({op})");
                    }
                }
            }
            slots.push(s);
        }
        let mut out = format!("cell: {}", if slots.is_empty() { "no slot read".into() } else { slots.join("; ") });
        if let Some(m) = &self.props.multisim {
            out += &format!(" ({m})");
        }
        out += match self.registry.radio_power {
            Some(0) => "; radio off",
            Some(1) => "; radio on",
            Some(_) => "; radio unavailable",
            None => "",
        };
        if self.props.airplane {
            out += "; airplane mode";
        }
        if self.subs.modems.is_some()
            || !self.subs.active.is_empty()
            || self.subs.stored > 0
            || self.subs.euicc_enabled.is_some()
        {
            out += &format!(
                "; subscriptions {} active ({} eSIM), {} stored ({} eSIM profiles)",
                self.subs.active.len(),
                self.subs.active_embedded(),
                self.subs.stored,
                self.subs.stored_embedded
            );
        }
        match &self.uplink {
            Some(u) => out += &format!("; default network {}", u.dev),
            None => out += "; no default network",
        }
        out += &format!("; wifi=cell: {}", self.cell_uplink().line());
        if let Some(b) = &self.props.baseband {
            out += &format!("; baseband {b}");
        }
        out
    }

    /// Multi-line privacy-safe report for `oneios-tool phone sim`.
    pub fn detail_lines(&self) -> Vec<String> {
        let mut lines = Vec::new();
        lines.push(self.summary());
        for i in 0..self.slot_count() {
            let sim = self.props.sim.get(i).cloned().unwrap_or(props::SimState::NotReady);
            let active_esim = self.subs.active.iter().any(|a| a.slot == i as i32 && a.embedded);
            let active_phys = self.subs.active.iter().any(|a| a.slot == i as i32 && !a.embedded);
            let kind = if active_esim {
                " [active eSIM]"
            } else if active_phys {
                " [active physical SIM]"
            } else {
                ""
            };
            let mut detail = format!("  SIM{}{kind}: {}", i + 1, sim.word());
            if let Some(r) = self.slot(i) {
                let rat = r.data_rat.as_deref().unwrap_or("Unknown");
                let op = r.operator.as_deref().unwrap_or("-");
                detail += &format!(
                    ", voice {}, data {} ({rat}), conn {}, op {op}, user_data={}",
                    r.voice.word(),
                    r.data.word(),
                    r.data_state.word(),
                    if r.user_data_on { "on" } else { "off" }
                );
            } else if let Some(rat) = self.prop_rat(i) {
                detail += &format!(", rat {rat}");
            }
            lines.push(detail);
        }
        let euicc = match self.subs.euicc_enabled {
            Some(true) => "enabled",
            Some(false) => "disabled",
            None => "unknown (dumpsys isub unavailable)",
        };
        let slot_switch = self.props.esim_slotswitch.as_deref().unwrap_or("unknown");
        lines.push(format!("  eSIM/eUICC: {euicc}; slot-switch {slot_switch}; {}", self.subs.esim_counts()));
        if let Some(u) = &self.uplink {
            let tbl = u.table.as_deref().unwrap_or("-");
            lines.push(format!("  uplink: dev {} (table {tbl}, kind {:?})", u.dev, u.kind));
        } else {
            lines.push("  uplink: none".into());
        }
        lines.push(format!("  wifi=cell verdict: {}", self.cell_uplink().line()));
        if let Some(ril) = &self.props.ril_impl {
            lines.push(format!("  RIL: {ril}"));
        }
        lines
    }
}
