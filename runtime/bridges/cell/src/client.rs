// SPDX-License-Identifier: MIT
//! Direct static Android AIDL `IRadio*` v2 host client for Samsung S24 Ultra `rild` (`docs/cellular.md`).
//!
//! Uses `onebridges::hal::aidl` + `onebridges::hal::binder` directly with zero Android shared libraries.
//! Supports:
//! - Read-only HAL discovery (`probe_slot`, `probe_all_slots`): safe beside One UI (never calls `setResponseFunctions`).
//! - Active session client (`RadioClient`): binds `IRadio{Modem,Sim,Network,Data}/slot{1,2}`, registers
//!   `IRadio*Response` & `IRadio*Indication` callbacks on the binder looper, handles `*_ACK_EXP` wakelock
//!   acknowledgements, queries SIM/eUICC, operator, registration, signal strength and data calls, supports
//!   `setupDataCall` / `deactivateDataCall`, and cleanly detaches (`setResponseFunctions(null, null)`) on drop
//!   so One UI's `com.android.phone` recovers cleanly at session return.

use crate::iradio::*;
use onebridges::hal::aidl::{self, Connection, Parcel, Reader};
use onebridges::hal::{self, SERVICE_MANAGER, SM_GET_SERVICE};
use std::collections::{BTreeMap, BTreeSet};
use std::sync::atomic::{AtomicBool, AtomicI32, Ordering};
use std::sync::{Arc, Condvar, Mutex, PoisonError};
use std::time::{Duration, Instant};

// Local binder object cookies for each callback interface (slot offset added so slot1 & slot2 stay distinct).
const OBJ_BASE: u64 = 0x4f43_454c_0000; // "OCEL"
pub const OBJ_MODEM_RESP: u64 = OBJ_BASE | 0x01;
pub const OBJ_MODEM_IND: u64 = OBJ_BASE | 0x02;
pub const OBJ_SIM_RESP: u64 = OBJ_BASE | 0x03;
pub const OBJ_SIM_IND: u64 = OBJ_BASE | 0x04;
pub const OBJ_NET_RESP: u64 = OBJ_BASE | 0x05;
pub const OBJ_NET_IND: u64 = OBJ_BASE | 0x06;
pub const OBJ_DATA_RESP: u64 = OBJ_BASE | 0x07;
pub const OBJ_DATA_IND: u64 = OBJ_BASE | 0x08;

fn slot_obj(slot: RadioSlot, base: u64) -> u64 {
    base | ((slot.number() as u64) << 8)
}

/// Which `IRadio*` service needs a `responseAcknowledgement()` after an `*_ACK_EXP` callback.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum RadioDomain {
    Modem,
    Sim,
    Network,
    Data,
}

impl RadioDomain {
    pub fn descriptor(self) -> &'static str {
        match self {
            RadioDomain::Modem => RADIO_MODEM,
            RadioDomain::Sim => RADIO_SIM,
            RadioDomain::Network => RADIO_NETWORK,
            RadioDomain::Data => RADIO_DATA,
        }
    }

    pub fn ack_code(self) -> u32 {
        match self {
            RadioDomain::Modem => MODEM_RESPONSE_ACK,
            RadioDomain::Sim => SIM_RESPONSE_ACK,
            RadioDomain::Network => NET_RESPONSE_ACK,
            RadioDomain::Data => DATA_RESPONSE_ACK,
        }
    }

    pub fn set_response_code(self) -> u32 {
        match self {
            RadioDomain::Modem => MODEM_SET_RESPONSE_FUNCTIONS,
            RadioDomain::Sim => SIM_SET_RESPONSE_FUNCTIONS,
            RadioDomain::Network => NET_SET_RESPONSE_FUNCTIONS,
            RadioDomain::Data => DATA_SET_RESPONSE_FUNCTIONS,
        }
    }
}

/// Result of a read-only probe of one AIDL radio service instance.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ServiceProbe {
    pub instance: String,
    pub descriptor: String,
    pub version: i32,
    pub hash: String,
    pub hash_matches_s24u: bool,
}

/// Read-only probe results for one slot (`slot1` or `slot2`).
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct SlotProbe {
    pub slot: Option<RadioSlot>,
    pub services: Vec<ServiceProbe>,
    pub missing: Vec<(String, String)>,
}

/// Read-only probe of one service on `/dev/binder` (or `ONEIOS_BINDER`). Never calls `setResponseFunctions`.
pub fn probe_service(
    conn: &Connection,
    instance: &str,
    expected_descriptor: &str,
    expected_hash: &str,
) -> Result<ServiceProbe, String> {
    let mut p = hal::parcel(SERVICE_MANAGER);
    p.put_str(instance);
    let handle = conn
        .call(0, SM_GET_SERVICE, &p, |r| aidl::take_handle(conn, r))
        .map_err(|e| format!("{instance}: {}", hal::error_text(e.rc)))?;
    let result = (|| {
        let descriptor = conn
            .call(handle, aidl::INTERFACE, &Parcel::new(), |r| r.string(127).ok_or(-libc::EPROTO))
            .map_err(|e| format!("{instance}: descriptor: {}", hal::error_text(e.rc)))?;
        if descriptor != expected_descriptor {
            return Err(format!("{instance}: unexpected descriptor {descriptor} (want {expected_descriptor})"));
        }
        let version = conn.call(handle, aidl::GET_VERSION, &hal::parcel(&descriptor), aidl::take_i32).unwrap_or(0);
        let hash = conn
            .call(handle, aidl::GET_HASH, &hal::parcel(&descriptor), |r| r.string(64).ok_or(-libc::EPROTO))
            .unwrap_or_default();
        Ok(ServiceProbe {
            instance: instance.to_owned(),
            descriptor,
            version,
            hash_matches_s24u: hash == expected_hash,
            hash,
        })
    })();
    conn.release(handle);
    result
}

/// Read-only probe of `IRadio{Modem,Sim,Network,Data}/slotN` (safe beside One UI).
pub fn probe_slot(device: Option<&str>, slot: RadioSlot) -> Result<SlotProbe, String> {
    let conn = Connection::open(device, None, None).map_err(|e| {
        let path = device.map_or_else(aidl::default_device, str::to_owned);
        format!("cannot open binder {path}: {}", onebridges::hal::binder::strerror(e.errno()))
    })?;
    let mut out = SlotProbe { slot: Some(slot), ..Default::default() };
    for (desc, hash) in [
        (RADIO_MODEM, RADIO_MODEM_HASH),
        (RADIO_SIM, RADIO_SIM_HASH),
        (RADIO_NETWORK, RADIO_NETWORK_HASH),
        (RADIO_DATA, RADIO_DATA_HASH),
    ] {
        let inst = slot.instance(desc);
        match probe_service(&conn, &inst, desc, hash) {
            Ok(p) => out.services.push(p),
            Err(e) => out.missing.push((inst, e)),
        }
    }
    Ok(out)
}

/// Read-only probe of `IRadioConfig/default` (safe beside One UI).
pub fn probe_config(device: Option<&str>) -> Result<ServiceProbe, String> {
    let conn = Connection::open(device, None, None).map_err(|e| {
        let path = device.map_or_else(aidl::default_device, str::to_owned);
        format!("cannot open binder {path}: {}", onebridges::hal::binder::strerror(e.errno()))
    })?;
    probe_service(&conn, RADIO_CONFIG_INSTANCE, RADIO_CONFIG, RADIO_CONFIG_HASH)
}

// ---- Solicited response payloads & live slot state ----------------------------------------------------------------

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum ResponsePayload {
    Void,
    BasebandVersion(String),
    ModemStackStatus(bool),
    CardStatus(CardStatus),
    Operator(OperatorInfo),
    DataRegState(RegStateResult),
    SignalStrength(SignalStrength),
    DataCallList(Vec<SetupDataCallResult>),
    SetupDataCall(SetupDataCallResult),
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SolicitedReply {
    pub info: RadioResponseInfo,
    pub payload: ResponsePayload,
}

/// Live, privacy-safe cellular state for one slot updated by solicited responses and unsolicited indications.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct RadioSlotState {
    pub slot: Option<RadioSlot>,
    pub ril_connected: bool,
    pub radio_state: RadioState,
    pub baseband_version: Option<String>,
    pub card: Option<CardStatus>,
    pub operator: Option<OperatorInfo>,
    pub data_reg: Option<RegStateResult>,
    pub signal: Option<SignalStrength>,
    pub data_calls: Vec<SetupDataCallResult>,
    pub sim_status_changes: u32,
    pub network_state_changes: u32,
    pub modem_resets: u32,
    pub hal_died: bool,
}

impl RadioSlotState {
    /// One-line privacy-safe summary suitable for `xnuhost.log` or `cellctl status`.
    pub fn summary_line(&self) -> String {
        let slot_label = self.slot.map_or_else(|| "slot?".into(), |s| format!("SIM{}", s.number()));
        let card_part = match &self.card {
            Some(c) => {
                let app = c.primary_app().map(|a| format!(", {}", a.app_state.word())).unwrap_or_default();
                let esim = if c.has_eid { " (eUICC)" } else { "" };
                format!("{}{esim}{app}", c.card_state.word())
            }
            None => "unread".into(),
        };
        let reg_part = match &self.data_reg {
            Some(r) => format!("{}, {}", r.reg_state.word(), r.rat.name()),
            None => "reg unread".into(),
        };
        let op_part =
            self.operator.as_ref().and_then(|o| o.display_name()).map(|n| format!(" ({n})")).unwrap_or_default();
        let sig_part = match &self.signal {
            Some(s) => match s.best_dbm() {
                Some(dbm) => format!("; signal {dbm} dBm ({}/4 bars)", s.bars()),
                None => "; signal none".into(),
            },
            None => String::new(),
        };
        let data_part = if let Some(dc) = self.data_calls.iter().find(|d| d.active == DataCallActive::Active) {
            let addr = dc.addresses.first().map(|a| a.address.as_str()).unwrap_or("-");
            format!("; data active cid={} {} ({}, {})", dc.cid, dc.ifname, dc.protocol.name(), addr)
        } else {
            format!("; data calls {}", self.data_calls.len())
        };
        let bb_part = self.baseband_version.as_deref().map(|b| format!("; baseband {b}")).unwrap_or_default();
        format!(
            "cell: iradio {slot_label}: radio {}; card {card_part}; data {reg_part}{op_part}{sig_part}{data_part}{bb_part}",
            self.radio_state.word()
        )
    }
}

/// Callback dispatcher and state store shared between the binder looper thread and client callers.
pub struct RadioDispatcher {
    slot: RadioSlot,
    inner: Mutex<DispatcherInner>,
    wake: Condvar,
}

struct DispatcherInner {
    state: RadioSlotState,
    replies: BTreeMap<i32, SolicitedReply>,
    acks_sent: u64,
}

impl RadioDispatcher {
    pub fn new(slot: RadioSlot) -> Arc<RadioDispatcher> {
        Arc::new(RadioDispatcher {
            slot,
            inner: Mutex::new(DispatcherInner {
                state: RadioSlotState { slot: Some(slot), ..Default::default() },
                replies: BTreeMap::new(),
                acks_sent: 0,
            }),
            wake: Condvar::new(),
        })
    }

    pub fn snapshot(&self) -> RadioSlotState {
        self.inner.lock().unwrap_or_else(PoisonError::into_inner).state.clone()
    }

    pub fn acks_recorded(&self) -> u64 {
        self.inner.lock().unwrap_or_else(PoisonError::into_inner).acks_sent
    }

    pub fn record_ack_sent(&self) {
        self.inner.lock().unwrap_or_else(PoisonError::into_inner).acks_sent += 1;
    }

    pub fn on_hal_death(&self) {
        let mut g = self.inner.lock().unwrap_or_else(PoisonError::into_inner);
        g.state.hal_died = true;
        self.wake.notify_all();
    }

    /// Waits on `Condvar` (zero polling!) until a solicited reply with `serial` arrives or `timeout` elapses.
    pub fn wait_reply(&self, serial: i32, timeout: Duration) -> Result<SolicitedReply, RadioClientError> {
        let deadline = Instant::now() + timeout;
        let mut g = self.inner.lock().unwrap_or_else(PoisonError::into_inner);
        loop {
            if let Some(reply) = g.replies.remove(&serial) {
                return Ok(reply);
            }
            if g.state.hal_died {
                return Err(RadioClientError::HalDied);
            }
            let Some(rem) = deadline.checked_duration_since(Instant::now()) else {
                return Err(RadioClientError::Timeout);
            };
            let (guard, wait_res) = self.wake.wait_timeout(g, rem).unwrap_or_else(PoisonError::into_inner);
            g = guard;
            if let Some(reply) = g.replies.remove(&serial) {
                return Ok(reply);
            }
            if wait_res.timed_out() {
                return Err(RadioClientError::Timeout);
            }
        }
    }

    /// Handles one incoming binder transaction to any of our 8 callback objects for this slot.
    /// Returns `Ok((reply_parcel, optional_ack_domain))` or `Err(status_t)`.
    pub fn dispatch(&self, object: u64, code: u32, r: &mut Reader<'_>) -> Result<(Parcel, Option<RadioDomain>), i32> {
        let obj_modem_resp = slot_obj(self.slot, OBJ_MODEM_RESP);
        let obj_modem_ind = slot_obj(self.slot, OBJ_MODEM_IND);
        let obj_sim_resp = slot_obj(self.slot, OBJ_SIM_RESP);
        let obj_sim_ind = slot_obj(self.slot, OBJ_SIM_IND);
        let obj_net_resp = slot_obj(self.slot, OBJ_NET_RESP);
        let obj_net_ind = slot_obj(self.slot, OBJ_NET_IND);
        let obj_data_resp = slot_obj(self.slot, OBJ_DATA_RESP);
        let obj_data_ind = slot_obj(self.slot, OBJ_DATA_IND);

        let (desc, hash) = if object == obj_modem_resp {
            (RADIO_MODEM_RESPONSE, RADIO_MODEM_HASH)
        } else if object == obj_modem_ind {
            (RADIO_MODEM_INDICATION, RADIO_MODEM_HASH)
        } else if object == obj_sim_resp {
            (RADIO_SIM_RESPONSE, RADIO_SIM_HASH)
        } else if object == obj_sim_ind {
            (RADIO_SIM_INDICATION, RADIO_SIM_HASH)
        } else if object == obj_net_resp {
            (RADIO_NETWORK_RESPONSE, RADIO_NETWORK_HASH)
        } else if object == obj_net_ind {
            (RADIO_NETWORK_INDICATION, RADIO_NETWORK_HASH)
        } else if object == obj_data_resp {
            (RADIO_DATA_RESPONSE, RADIO_DATA_HASH)
        } else if object == obj_data_ind {
            (RADIO_DATA_INDICATION, RADIO_DATA_HASH)
        } else {
            return Err(aidl::UNKNOWN_TRANSACTION);
        };

        if let Some(std_reply) = aidl::standard(code, desc, RADIO_AIDL_VERSION, hash) {
            return Ok((std_reply, None));
        }

        if !r.token(desc) {
            return Err(aidl::BAD_TYPE);
        }

        let mut ack_domain = None;

        if object == obj_modem_resp {
            match code {
                MODEM_RESP_ACK_REQUEST => {
                    let _serial = r.i32();
                }
                MODEM_RESP_GET_BASEBAND_VERSION => {
                    let info = RadioResponseInfo::decode(r)?;
                    let ver = r.string(128).ok_or(aidl::BAD_TYPE)?;
                    if info.response_type.needs_ack() {
                        ack_domain = Some(RadioDomain::Modem);
                    }
                    let mut g = self.inner.lock().unwrap_or_else(PoisonError::into_inner);
                    if info.error == 0 && !ver.is_empty() {
                        g.state.baseband_version = Some(ver.clone());
                    }
                    g.replies
                        .insert(info.serial, SolicitedReply { info, payload: ResponsePayload::BasebandVersion(ver) });
                    self.wake.notify_all();
                }
                MODEM_RESP_GET_MODEM_STACK_STATUS => {
                    let info = RadioResponseInfo::decode(r)?;
                    let enabled = r.i32() != 0;
                    if info.response_type.needs_ack() {
                        ack_domain = Some(RadioDomain::Modem);
                    }
                    let mut g = self.inner.lock().unwrap_or_else(PoisonError::into_inner);
                    g.replies.insert(
                        info.serial,
                        SolicitedReply { info, payload: ResponsePayload::ModemStackStatus(enabled) },
                    );
                    self.wake.notify_all();
                }
                _ => return Err(aidl::UNKNOWN_TRANSACTION),
            }
        } else if object == obj_modem_ind {
            let ind_type = RadioIndicationType::from_i32(r.i32());
            if r.is_bad() {
                return Err(aidl::BAD_TYPE);
            }
            if ind_type.needs_ack() {
                ack_domain = Some(RadioDomain::Modem);
            }
            match code {
                MODEM_IND_RIL_CONNECTED => {
                    self.inner.lock().unwrap_or_else(PoisonError::into_inner).state.ril_connected = true;
                }
                MODEM_IND_RADIO_STATE_CHANGED => {
                    let st = RadioState::from_i32(r.i32());
                    if r.is_bad() {
                        return Err(aidl::BAD_TYPE);
                    }
                    self.inner.lock().unwrap_or_else(PoisonError::into_inner).state.radio_state = st;
                }
                MODEM_IND_MODEM_RESET => {
                    let _reason = r.string(128);
                    self.inner.lock().unwrap_or_else(PoisonError::into_inner).state.modem_resets += 1;
                }
                _ => {} // ignore other modem indications while still honouring ACK_EXP
            }
        } else if object == obj_sim_resp {
            match code {
                SIM_RESP_ACK_REQUEST => {
                    let _serial = r.i32();
                }
                SIM_RESP_GET_ICC_CARD_STATUS => {
                    let info = RadioResponseInfo::decode(r)?;
                    let card = CardStatus::decode(r)?;
                    if info.response_type.needs_ack() {
                        ack_domain = Some(RadioDomain::Sim);
                    }
                    let mut g = self.inner.lock().unwrap_or_else(PoisonError::into_inner);
                    if info.error == 0 {
                        g.state.card = Some(card.clone());
                    }
                    g.replies.insert(info.serial, SolicitedReply { info, payload: ResponsePayload::CardStatus(card) });
                    self.wake.notify_all();
                }
                _ => return Err(aidl::UNKNOWN_TRANSACTION),
            }
        } else if object == obj_sim_ind {
            let ind_type = RadioIndicationType::from_i32(r.i32());
            if r.is_bad() {
                return Err(aidl::BAD_TYPE);
            }
            if ind_type.needs_ack() {
                ack_domain = Some(RadioDomain::Sim);
            }
            if code == SIM_IND_SIM_STATUS_CHANGED {
                self.inner.lock().unwrap_or_else(PoisonError::into_inner).state.sim_status_changes += 1;
            }
        } else if object == obj_net_resp {
            match code {
                NET_RESP_ACK_REQUEST => {
                    let _serial = r.i32();
                }
                NET_RESP_GET_DATA_REG_STATE => {
                    let info = RadioResponseInfo::decode(r)?;
                    let reg = RegStateResult::decode(r)?;
                    if info.response_type.needs_ack() {
                        ack_domain = Some(RadioDomain::Network);
                    }
                    let mut g = self.inner.lock().unwrap_or_else(PoisonError::into_inner);
                    if info.error == 0 {
                        g.state.data_reg = Some(reg.clone());
                    }
                    g.replies.insert(info.serial, SolicitedReply { info, payload: ResponsePayload::DataRegState(reg) });
                    self.wake.notify_all();
                }
                NET_RESP_GET_OPERATOR => {
                    let info = RadioResponseInfo::decode(r)?;
                    let long_name = r.string(64).ok_or(aidl::BAD_TYPE)?;
                    let short_name = r.string(64).ok_or(aidl::BAD_TYPE)?;
                    let plmn = r.string(16).ok_or(aidl::BAD_TYPE)?;
                    if info.response_type.needs_ack() {
                        ack_domain = Some(RadioDomain::Network);
                    }
                    let op = OperatorInfo { long_name, short_name, plmn };
                    let mut g = self.inner.lock().unwrap_or_else(PoisonError::into_inner);
                    if info.error == 0 {
                        g.state.operator = Some(op.clone());
                    }
                    g.replies.insert(info.serial, SolicitedReply { info, payload: ResponsePayload::Operator(op) });
                    self.wake.notify_all();
                }
                NET_RESP_GET_SIGNAL_STRENGTH => {
                    let info = RadioResponseInfo::decode(r)?;
                    let sig = SignalStrength::decode(r)?;
                    if info.response_type.needs_ack() {
                        ack_domain = Some(RadioDomain::Network);
                    }
                    let mut g = self.inner.lock().unwrap_or_else(PoisonError::into_inner);
                    if info.error == 0 {
                        g.state.signal = Some(sig);
                    }
                    g.replies
                        .insert(info.serial, SolicitedReply { info, payload: ResponsePayload::SignalStrength(sig) });
                    self.wake.notify_all();
                }
                _ => return Err(aidl::UNKNOWN_TRANSACTION),
            }
        } else if object == obj_net_ind {
            let ind_type = RadioIndicationType::from_i32(r.i32());
            if r.is_bad() {
                return Err(aidl::BAD_TYPE);
            }
            if ind_type.needs_ack() {
                ack_domain = Some(RadioDomain::Network);
            }
            match code {
                NET_IND_CURRENT_SIGNAL_STRENGTH => {
                    let sig = SignalStrength::decode(r)?;
                    self.inner.lock().unwrap_or_else(PoisonError::into_inner).state.signal = Some(sig);
                }
                NET_IND_NETWORK_STATE_CHANGED => {
                    self.inner.lock().unwrap_or_else(PoisonError::into_inner).state.network_state_changes += 1;
                }
                _ => {}
            }
        } else if object == obj_data_resp {
            match code {
                DATA_RESP_ACK_REQUEST => {
                    let _serial = r.i32();
                }
                DATA_RESP_DEACTIVATE_DATA_CALL => {
                    let info = RadioResponseInfo::decode(r)?;
                    if info.response_type.needs_ack() {
                        ack_domain = Some(RadioDomain::Data);
                    }
                    let mut g = self.inner.lock().unwrap_or_else(PoisonError::into_inner);
                    g.replies.insert(info.serial, SolicitedReply { info, payload: ResponsePayload::Void });
                    self.wake.notify_all();
                }
                DATA_RESP_GET_DATA_CALL_LIST => {
                    let info = RadioResponseInfo::decode(r)?;
                    let list = SetupDataCallResult::decode_list(r)?;
                    if info.response_type.needs_ack() {
                        ack_domain = Some(RadioDomain::Data);
                    }
                    let mut g = self.inner.lock().unwrap_or_else(PoisonError::into_inner);
                    if info.error == 0 {
                        g.state.data_calls = list.clone();
                    }
                    g.replies
                        .insert(info.serial, SolicitedReply { info, payload: ResponsePayload::DataCallList(list) });
                    self.wake.notify_all();
                }
                DATA_RESP_SETUP_DATA_CALL => {
                    let info = RadioResponseInfo::decode(r)?;
                    let dc = SetupDataCallResult::decode(r)?;
                    if info.response_type.needs_ack() {
                        ack_domain = Some(RadioDomain::Data);
                    }
                    let mut g = self.inner.lock().unwrap_or_else(PoisonError::into_inner);
                    if info.error == 0 && dc.cause == 0 {
                        g.state.data_calls.retain(|c| c.cid != dc.cid);
                        g.state.data_calls.push(dc.clone());
                    }
                    g.replies.insert(info.serial, SolicitedReply { info, payload: ResponsePayload::SetupDataCall(dc) });
                    self.wake.notify_all();
                }
                _ => return Err(aidl::UNKNOWN_TRANSACTION),
            }
        } else if object == obj_data_ind {
            let ind_type = RadioIndicationType::from_i32(r.i32());
            if r.is_bad() {
                return Err(aidl::BAD_TYPE);
            }
            if ind_type.needs_ack() {
                ack_domain = Some(RadioDomain::Data);
            }
            if code == DATA_IND_DATA_CALL_LIST_CHANGED {
                let list = SetupDataCallResult::decode_list(r)?;
                self.inner.lock().unwrap_or_else(PoisonError::into_inner).state.data_calls = list;
            }
        }

        let mut reply = Parcel::new();
        reply.put_ok();
        Ok((reply, ack_domain))
    }
}

// ---- Live Binder Client -------------------------------------------------------------------------------------------

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum RadioClientError {
    BinderOpen(String),
    ServiceMissing(String),
    BinderCall(i32),
    RadioError(i32),
    Timeout,
    HalDied,
    UnexpectedPayload,
}

impl std::fmt::Display for RadioClientError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            RadioClientError::BinderOpen(s) => write!(f, "binder open failed: {s}"),
            RadioClientError::ServiceMissing(s) => write!(f, "radio service missing: {s}"),
            RadioClientError::BinderCall(rc) => write!(f, "binder call failed: {}", hal::error_text(*rc)),
            RadioClientError::RadioError(e) => write!(f, "rild returned RadioError {e}"),
            RadioClientError::Timeout => write!(f, "timed out waiting for rild callback"),
            RadioClientError::HalDied => write!(f, "rild binder died"),
            RadioClientError::UnexpectedPayload => write!(f, "unexpected response payload for serial"),
        }
    }
}

#[derive(Default)]
struct Handles {
    modem: Option<u32>,
    sim: Option<u32>,
    network: Option<u32>,
    data: Option<u32>,
}

impl Handles {
    fn get(&self, domain: RadioDomain) -> Option<u32> {
        match domain {
            RadioDomain::Modem => self.modem,
            RadioDomain::Sim => self.sim,
            RadioDomain::Network => self.network,
            RadioDomain::Data => self.data,
        }
    }
}

/// Active AIDL `IRadio*` v2 client for one logical slot (`slot1` or `slot2`).
///
/// Only open inside a session (when `com.android.phone` is stopped) or against a fake binder HAL in tests:
/// calling `setResponseFunctions` steals `rild` callbacks from any existing client until that client re-registers.
pub struct RadioClient {
    slot: RadioSlot,
    conn: Arc<Connection>,
    handles: Arc<Mutex<Handles>>,
    dispatcher: Arc<RadioDispatcher>,
    serial: AtomicI32,
    owned_cids: Mutex<BTreeSet<i32>>,
    closed: AtomicBool,
}

impl RadioClient {
    pub fn open(device: Option<&str>, slot: RadioSlot) -> Result<RadioClient, RadioClientError> {
        let dispatcher = RadioDispatcher::new(slot);
        let handles: Arc<Mutex<Handles>> = Arc::default();
        let conn_slot: Arc<Mutex<Option<Arc<Connection>>>> = Arc::default();

        let disp_cb = Arc::clone(&dispatcher);
        let handles_cb = Arc::clone(&handles);
        let conn_cb = Arc::clone(&conn_slot);
        let disp_death = Arc::clone(&dispatcher);

        let conn = Connection::open(
            device,
            Some(Box::new(move |obj, code, _one_way, r| {
                let (reply, ack_domain) = disp_cb.dispatch(obj, code, r)?;
                if let Some(domain) = ack_domain {
                    let h = handles_cb.lock().unwrap_or_else(PoisonError::into_inner).get(domain);
                    let c = conn_cb.lock().unwrap_or_else(PoisonError::into_inner).clone();
                    if let (Some(handle), Some(conn)) = (h, c) {
                        let _ = conn.oneway(handle, domain.ack_code(), &encode_response_ack(domain.descriptor()));
                        disp_cb.record_ack_sent();
                    }
                }
                Ok(reply)
            })),
            Some(Box::new(move |_cookie| {
                disp_death.on_hal_death();
            })),
        )
        .map_err(|e| {
            let path = device.map_or_else(aidl::default_device, str::to_owned);
            RadioClientError::BinderOpen(format!("{path}: {}", onebridges::hal::binder::strerror(e.errno())))
        })?;
        let conn = Arc::new(conn);
        *conn_slot.lock().unwrap_or_else(PoisonError::into_inner) = Some(Arc::clone(&conn));

        let bind_one = |domain: RadioDomain, resp_base: u64, ind_base: u64| -> Option<u32> {
            let desc = domain.descriptor();
            let inst = slot.instance(desc);
            let mut p = hal::parcel(SERVICE_MANAGER);
            p.put_str(&inst);
            let handle = conn.call(0, SM_GET_SERVICE, &p, |r| aidl::take_handle(&conn, r)).ok()?;
            let ok_desc = conn
                .call(handle, aidl::INTERFACE, &Parcel::new(), |r| r.string(127).ok_or(-libc::EPROTO))
                .ok()
                .is_some_and(|d| d == desc);
            if !ok_desc {
                conn.release(handle);
                return None;
            }
            let _ = conn.watch(handle, slot_obj(slot, resp_base));
            let set_p =
                encode_set_response_functions(desc, Some(slot_obj(slot, resp_base)), Some(slot_obj(slot, ind_base)));
            if conn.oneway(handle, domain.set_response_code(), &set_p).is_err() {
                conn.release(handle);
                return None;
            }
            Some(handle)
        };

        let bound = Handles {
            modem: bind_one(RadioDomain::Modem, OBJ_MODEM_RESP, OBJ_MODEM_IND),
            sim: bind_one(RadioDomain::Sim, OBJ_SIM_RESP, OBJ_SIM_IND),
            network: bind_one(RadioDomain::Network, OBJ_NET_RESP, OBJ_NET_IND),
            data: bind_one(RadioDomain::Data, OBJ_DATA_RESP, OBJ_DATA_IND),
        };
        if bound.modem.is_none() && bound.sim.is_none() && bound.network.is_none() && bound.data.is_none() {
            return Err(RadioClientError::ServiceMissing(format!(
                "no android.hardware.radio.*/{} AIDL service registered",
                slot.suffix()
            )));
        }
        *handles.lock().unwrap_or_else(PoisonError::into_inner) = bound;

        Ok(RadioClient {
            slot,
            conn,
            handles,
            dispatcher,
            serial: AtomicI32::new(1),
            owned_cids: Mutex::new(BTreeSet::new()),
            closed: AtomicBool::new(false),
        })
    }

    pub fn slot(&self) -> RadioSlot {
        self.slot
    }

    pub fn state(&self) -> RadioSlotState {
        self.dispatcher.snapshot()
    }

    fn next_serial(&self) -> i32 {
        self.serial.fetch_add(1, Ordering::Relaxed)
    }

    fn handle(&self, domain: RadioDomain) -> Result<u32, RadioClientError> {
        self.handles
            .lock()
            .unwrap_or_else(PoisonError::into_inner)
            .get(domain)
            .ok_or_else(|| RadioClientError::ServiceMissing(self.slot.instance(domain.descriptor())))
    }

    fn request(
        &self,
        domain: RadioDomain,
        code: u32,
        parcel: &Parcel,
        serial: i32,
        timeout: Duration,
    ) -> Result<ResponsePayload, RadioClientError> {
        let handle = self.handle(domain)?;
        self.conn.oneway(handle, code, parcel).map_err(RadioClientError::BinderCall)?;
        let reply = self.dispatcher.wait_reply(serial, timeout)?;
        if reply.info.error != 0 {
            return Err(RadioClientError::RadioError(reply.info.error));
        }
        Ok(reply.payload)
    }

    pub fn get_baseband_version(&self, timeout: Duration) -> Result<String, RadioClientError> {
        let s = self.next_serial();
        let p = encode_serial_request(RADIO_MODEM, s);
        match self.request(RadioDomain::Modem, MODEM_GET_BASEBAND_VERSION, &p, s, timeout)? {
            ResponsePayload::BasebandVersion(v) => Ok(v),
            _ => Err(RadioClientError::UnexpectedPayload),
        }
    }

    pub fn get_icc_card_status(&self, timeout: Duration) -> Result<CardStatus, RadioClientError> {
        let s = self.next_serial();
        let p = encode_serial_request(RADIO_SIM, s);
        match self.request(RadioDomain::Sim, SIM_GET_ICC_CARD_STATUS, &p, s, timeout)? {
            ResponsePayload::CardStatus(c) => Ok(c),
            _ => Err(RadioClientError::UnexpectedPayload),
        }
    }

    pub fn get_operator(&self, timeout: Duration) -> Result<OperatorInfo, RadioClientError> {
        let s = self.next_serial();
        let p = encode_serial_request(RADIO_NETWORK, s);
        match self.request(RadioDomain::Network, NET_GET_OPERATOR, &p, s, timeout)? {
            ResponsePayload::Operator(o) => Ok(o),
            _ => Err(RadioClientError::UnexpectedPayload),
        }
    }

    pub fn get_data_registration_state(&self, timeout: Duration) -> Result<RegStateResult, RadioClientError> {
        let s = self.next_serial();
        let p = encode_serial_request(RADIO_NETWORK, s);
        match self.request(RadioDomain::Network, NET_GET_DATA_REG_STATE, &p, s, timeout)? {
            ResponsePayload::DataRegState(r) => Ok(r),
            _ => Err(RadioClientError::UnexpectedPayload),
        }
    }

    pub fn get_signal_strength(&self, timeout: Duration) -> Result<SignalStrength, RadioClientError> {
        let s = self.next_serial();
        let p = encode_serial_request(RADIO_NETWORK, s);
        match self.request(RadioDomain::Network, NET_GET_SIGNAL_STRENGTH, &p, s, timeout)? {
            ResponsePayload::SignalStrength(sig) => Ok(sig),
            _ => Err(RadioClientError::UnexpectedPayload),
        }
    }

    pub fn get_data_call_list(&self, timeout: Duration) -> Result<Vec<SetupDataCallResult>, RadioClientError> {
        let s = self.next_serial();
        let p = encode_serial_request(RADIO_DATA, s);
        match self.request(RadioDomain::Data, DATA_GET_DATA_CALL_LIST, &p, s, timeout)? {
            ResponsePayload::DataCallList(list) => Ok(list),
            _ => Err(RadioClientError::UnexpectedPayload),
        }
    }

    pub fn setup_data_call(
        &self,
        access_network: AccessNetwork,
        profile: &DataProfileInfo,
        roaming_allowed: bool,
        reason: DataRequestReason,
        timeout: Duration,
    ) -> Result<SetupDataCallResult, RadioClientError> {
        let s = self.next_serial();
        let p = encode_setup_data_call(s, access_network, profile, roaming_allowed, reason, &[], &[], 0, true);
        match self.request(RadioDomain::Data, DATA_SETUP_DATA_CALL, &p, s, timeout)? {
            ResponsePayload::SetupDataCall(dc) => {
                if dc.cause == 0 && dc.cid >= 0 {
                    self.owned_cids.lock().unwrap_or_else(PoisonError::into_inner).insert(dc.cid);
                }
                Ok(dc)
            }
            _ => Err(RadioClientError::UnexpectedPayload),
        }
    }

    pub fn deactivate_data_call(
        &self,
        cid: i32,
        reason: DataRequestReason,
        timeout: Duration,
    ) -> Result<(), RadioClientError> {
        let s = self.next_serial();
        let p = encode_deactivate_data_call(s, cid, reason);
        let res = self.request(RadioDomain::Data, DATA_DEACTIVATE_DATA_CALL, &p, s, timeout);
        self.owned_cids.lock().unwrap_or_else(PoisonError::into_inner).remove(&cid);
        res.map(|_| ())
    }

    /// Queries all read-only slot state (`baseband`, `card`, `operator`, `data_reg`, `signal`, `data_calls`).
    pub fn refresh_all(&self, timeout: Duration) -> RadioSlotState {
        let _ = self.get_baseband_version(timeout);
        let _ = self.get_icc_card_status(timeout);
        let _ = self.get_operator(timeout);
        let _ = self.get_data_registration_state(timeout);
        let _ = self.get_signal_strength(timeout);
        let _ = self.get_data_call_list(timeout);
        self.state()
    }

    /// Cleanly deactivates any session-created data calls, detaches all `IRadio*` callbacks with
    /// `setResponseFunctions(null, null)`, and releases all binder handles so One UI's `com.android.phone`
    /// recovers cleanly at session return.
    pub fn close(&self) {
        if self.closed.swap(true, Ordering::AcqRel) {
            return;
        }
        // 1. Deactivate only data calls opened by this client.
        let cids: Vec<i32> = self.owned_cids.lock().unwrap_or_else(PoisonError::into_inner).iter().copied().collect();
        if let Ok(data_handle) = self.handle(RadioDomain::Data) {
            for cid in cids {
                let s = self.next_serial();
                let p = encode_deactivate_data_call(s, cid, DataRequestReason::Shutdown);
                let _ = self.conn.oneway(data_handle, DATA_DEACTIVATE_DATA_CALL, &p);
            }
        }
        self.owned_cids.lock().unwrap_or_else(PoisonError::into_inner).clear();

        // 2. Detach callbacks on every bound domain and release remote handles.
        let mut h = self.handles.lock().unwrap_or_else(PoisonError::into_inner);
        for (domain, slot_handle) in [
            (RadioDomain::Modem, h.modem.take()),
            (RadioDomain::Sim, h.sim.take()),
            (RadioDomain::Network, h.network.take()),
            (RadioDomain::Data, h.data.take()),
        ] {
            if let Some(handle) = slot_handle {
                let clear = encode_set_response_functions(domain.descriptor(), None, None);
                let _ = self.conn.oneway(handle, domain.set_response_code(), &clear);
                self.conn.release(handle);
            }
        }
    }
}

impl Drop for RadioClient {
    fn drop(&mut self) {
        self.close();
    }
}
