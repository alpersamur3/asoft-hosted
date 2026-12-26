// SPDX-License-Identifier: MIT
//! Frozen Android Stable AIDL v2 wire protocol for Samsung S24 Ultra `rild` (`docs/cellular.md`):
//! - `android.hardware.radio.modem.IRadioModem` / `IRadioModemResponse` / `IRadioModemIndication`
//! - `android.hardware.radio.sim.IRadioSim` / `IRadioSimResponse` / `IRadioSimIndication`
//! - `android.hardware.radio.network.IRadioNetwork` / `IRadioNetworkResponse` / `IRadioNetworkIndication`
//! - `android.hardware.radio.data.IRadioData` / `IRadioDataResponse` / `IRadioDataIndication`
//!
//! Transaction codes and parcelable field layouts match AOSP's frozen `aidl_api/.../2/` snapshots,
//! whose SHA-1 hashes were verified directly against SM-S928B (`S928BXXS6EZJ1`, Android 17 / vendor SDK 34)
//! `rild` via `GET_VERSION` (2) and `GET_HASH`.
//!
//! Privacy invariant: ICCID, EID, ATR, SIM AID/labels, and `CellIdentity` (MCC/MNC/CI/TAC/PCI/LAC)
//! are never stored in decoded structs; they are skipped or reduced to presence booleans (`has_iccid`,
//! `has_eid`) during parcel decoding.

use onebridges::hal::aidl::{Parcel, Reader};

/// Frozen AIDL version served by Samsung `rild` on SM-S928B (vendor SDK 34).
pub const RADIO_AIDL_VERSION: i32 = 2;

// ---- Service descriptors & verified S24 Ultra v2 hashes -----------------------------------------------------------
pub const RADIO_MODEM: &str = "android.hardware.radio.modem.IRadioModem";
pub const RADIO_MODEM_RESPONSE: &str = "android.hardware.radio.modem.IRadioModemResponse";
pub const RADIO_MODEM_INDICATION: &str = "android.hardware.radio.modem.IRadioModemIndication";
pub const RADIO_MODEM_HASH: &str = "09927560afccc75a063944fbbab3af48099261ca";

pub const RADIO_SIM: &str = "android.hardware.radio.sim.IRadioSim";
pub const RADIO_SIM_RESPONSE: &str = "android.hardware.radio.sim.IRadioSimResponse";
pub const RADIO_SIM_INDICATION: &str = "android.hardware.radio.sim.IRadioSimIndication";
pub const RADIO_SIM_HASH: &str = "4f348cc7aca716cc41c09ea95895c4b261231035";

pub const RADIO_NETWORK: &str = "android.hardware.radio.network.IRadioNetwork";
pub const RADIO_NETWORK_RESPONSE: &str = "android.hardware.radio.network.IRadioNetworkResponse";
pub const RADIO_NETWORK_INDICATION: &str = "android.hardware.radio.network.IRadioNetworkIndication";
pub const RADIO_NETWORK_HASH: &str = "1b6608f238bd0b1c642df315621a7b605eafc883";

pub const RADIO_DATA: &str = "android.hardware.radio.data.IRadioData";
pub const RADIO_DATA_RESPONSE: &str = "android.hardware.radio.data.IRadioDataResponse";
pub const RADIO_DATA_INDICATION: &str = "android.hardware.radio.data.IRadioDataIndication";
pub const RADIO_DATA_HASH: &str = "cb458326b02e0e87143f24118543e8cc7d6a9e8e";

pub const RADIO_CONFIG: &str = "android.hardware.radio.config.IRadioConfig";
pub const RADIO_CONFIG_INSTANCE: &str = "android.hardware.radio.config.IRadioConfig/default";
pub const RADIO_CONFIG_HASH: &str = "0be135cf3de9586d6aab5b8cb6af0ba425431743";

// ---- Frozen v2 transaction codes (1-based method order in AOSP aidl_api/.../2/*.aidl) -----------------------------

// IRadioModem
pub const MODEM_GET_BASEBAND_VERSION: u32 = 2;
pub const MODEM_GET_MODEM_STACK_STATUS: u32 = 6;
pub const MODEM_RESPONSE_ACK: u32 = 13;
pub const MODEM_SET_RESPONSE_FUNCTIONS: u32 = 17;
// IRadioModemResponse
pub const MODEM_RESP_ACK_REQUEST: u32 = 1;
pub const MODEM_RESP_GET_BASEBAND_VERSION: u32 = 3;
pub const MODEM_RESP_GET_MODEM_STACK_STATUS: u32 = 7;
// IRadioModemIndication
pub const MODEM_IND_MODEM_RESET: u32 = 2;
pub const MODEM_IND_RADIO_STATE_CHANGED: u32 = 4;
pub const MODEM_IND_RIL_CONNECTED: u32 = 5;

// IRadioSim
pub const SIM_GET_ICC_CARD_STATUS: u32 = 9;
pub const SIM_RESPONSE_ACK: u32 = 20;
pub const SIM_SET_RESPONSE_FUNCTIONS: u32 = 28;
// IRadioSimResponse
pub const SIM_RESP_ACK_REQUEST: u32 = 1;
pub const SIM_RESP_GET_ICC_CARD_STATUS: u32 = 10;
// IRadioSimIndication
pub const SIM_IND_SIM_STATUS_CHANGED: u32 = 6;

// IRadioNetwork
pub const NET_GET_DATA_REG_STATE: u32 = 7;
pub const NET_GET_OPERATOR: u32 = 10;
pub const NET_GET_SIGNAL_STRENGTH: u32 = 11;
pub const NET_RESPONSE_ACK: u32 = 16;
pub const NET_SET_RESPONSE_FUNCTIONS: u32 = 28;
// IRadioNetworkResponse
pub const NET_RESP_ACK_REQUEST: u32 = 1;
pub const NET_RESP_GET_DATA_REG_STATE: u32 = 8;
pub const NET_RESP_GET_OPERATOR: u32 = 11;
pub const NET_RESP_GET_SIGNAL_STRENGTH: u32 = 12;
// IRadioNetworkIndication
pub const NET_IND_CURRENT_SIGNAL_STRENGTH: u32 = 6;
pub const NET_IND_NETWORK_STATE_CHANGED: u32 = 9;
pub const NET_IND_VOICE_RADIO_TECH_CHANGED: u32 = 14;

// IRadioData
pub const DATA_DEACTIVATE_DATA_CALL: u32 = 3;
pub const DATA_GET_DATA_CALL_LIST: u32 = 4;
pub const DATA_RESPONSE_ACK: u32 = 7;
pub const DATA_SET_RESPONSE_FUNCTIONS: u32 = 12;
pub const DATA_SETUP_DATA_CALL: u32 = 13;
// IRadioDataResponse
pub const DATA_RESP_ACK_REQUEST: u32 = 1;
pub const DATA_RESP_DEACTIVATE_DATA_CALL: u32 = 4;
pub const DATA_RESP_GET_DATA_CALL_LIST: u32 = 5;
pub const DATA_RESP_SETUP_DATA_CALL: u32 = 12;
// IRadioDataIndication
pub const DATA_IND_DATA_CALL_LIST_CHANGED: u32 = 1;

/// Dual-SIM logical radio slot served by Samsung `rild` (`slot1` / `slot2`).
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum RadioSlot {
    Slot1,
    Slot2,
}

impl RadioSlot {
    pub const ALL: [RadioSlot; 2] = [RadioSlot::Slot1, RadioSlot::Slot2];

    pub fn from_number(n: u8) -> Option<RadioSlot> {
        match n {
            1 => Some(RadioSlot::Slot1),
            2 => Some(RadioSlot::Slot2),
            _ => None,
        }
    }

    pub fn number(self) -> u8 {
        match self {
            RadioSlot::Slot1 => 1,
            RadioSlot::Slot2 => 2,
        }
    }

    pub fn suffix(self) -> &'static str {
        match self {
            RadioSlot::Slot1 => "slot1",
            RadioSlot::Slot2 => "slot2",
        }
    }

    pub fn instance(self, descriptor: &str) -> String {
        format!("{descriptor}/{}", self.suffix())
    }
}

// ---- Core enums ---------------------------------------------------------------------------------------------------

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(i32)]
pub enum RadioResponseType {
    #[default]
    Solicited = 0,
    SolicitedAck = 1,
    SolicitedAckExp = 2,
}

impl RadioResponseType {
    pub fn from_i32(v: i32) -> RadioResponseType {
        match v {
            1 => RadioResponseType::SolicitedAck,
            2 => RadioResponseType::SolicitedAckExp,
            _ => RadioResponseType::Solicited,
        }
    }

    pub fn needs_ack(self) -> bool {
        self == RadioResponseType::SolicitedAckExp
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(i32)]
pub enum RadioIndicationType {
    #[default]
    Unsolicited = 0,
    UnsolicitedAckExp = 1,
}

impl RadioIndicationType {
    pub fn from_i32(v: i32) -> RadioIndicationType {
        if v == 1 {
            RadioIndicationType::UnsolicitedAckExp
        } else {
            RadioIndicationType::Unsolicited
        }
    }

    pub fn needs_ack(self) -> bool {
        self == RadioIndicationType::UnsolicitedAckExp
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum RadioState {
    Off,
    #[default]
    Unavailable,
    On,
    Unknown(i32),
}

impl RadioState {
    pub fn from_i32(v: i32) -> RadioState {
        match v {
            0 => RadioState::Off,
            1 => RadioState::Unavailable,
            10 => RadioState::On,
            other => RadioState::Unknown(other),
        }
    }

    pub fn to_i32(self) -> i32 {
        match self {
            RadioState::Off => 0,
            RadioState::Unavailable => 1,
            RadioState::On => 10,
            RadioState::Unknown(v) => v,
        }
    }

    pub fn word(self) -> &'static str {
        match self {
            RadioState::Off => "off",
            RadioState::Unavailable => "unavailable",
            RadioState::On => "on",
            RadioState::Unknown(_) => "unknown",
        }
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct RadioResponseInfo {
    pub response_type: RadioResponseType,
    pub serial: i32,
    pub error: i32,
}

impl RadioResponseInfo {
    pub fn encode(&self, p: &mut Parcel) {
        p.put_parcelable(|p| {
            p.put_i32(self.response_type as i32);
            p.put_i32(self.serial);
            p.put_i32(self.error);
        });
    }

    pub fn decode(r: &mut Reader<'_>) -> Result<RadioResponseInfo, i32> {
        let end = r.parcelable().ok_or(-libc::EPROTO)?;
        let response_type = RadioResponseType::from_i32(r.i32());
        let serial = r.i32();
        let error = r.i32();
        if r.is_bad() || r.position() > end {
            return Err(-libc::EPROTO);
        }
        r.set_position(end);
        Ok(RadioResponseInfo { response_type, serial, error })
    }
}

// ---- IRadioSim: CardStatus & AppStatus ----------------------------------------------------------------------------

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum CardState {
    #[default]
    Absent,
    Present,
    Error,
    Restricted,
    Unknown(i32),
}

impl CardState {
    pub fn from_i32(v: i32) -> CardState {
        match v {
            0 => CardState::Absent,
            1 => CardState::Present,
            2 => CardState::Error,
            3 => CardState::Restricted,
            other => CardState::Unknown(other),
        }
    }

    pub fn to_i32(self) -> i32 {
        match self {
            CardState::Absent => 0,
            CardState::Present => 1,
            CardState::Error => 2,
            CardState::Restricted => 3,
            CardState::Unknown(v) => v,
        }
    }

    pub fn word(self) -> &'static str {
        match self {
            CardState::Absent => "absent",
            CardState::Present => "present",
            CardState::Error => "error",
            CardState::Restricted => "restricted",
            CardState::Unknown(_) => "unknown",
        }
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum PinState {
    #[default]
    Unknown,
    EnabledNotVerified,
    EnabledVerified,
    Disabled,
    EnabledBlocked,
    EnabledPermBlocked,
}

impl PinState {
    pub fn from_i32(v: i32) -> PinState {
        match v {
            1 => PinState::EnabledNotVerified,
            2 => PinState::EnabledVerified,
            3 => PinState::Disabled,
            4 => PinState::EnabledBlocked,
            5 => PinState::EnabledPermBlocked,
            _ => PinState::Unknown,
        }
    }

    pub fn to_i32(self) -> i32 {
        match self {
            PinState::Unknown => 0,
            PinState::EnabledNotVerified => 1,
            PinState::EnabledVerified => 2,
            PinState::Disabled => 3,
            PinState::EnabledBlocked => 4,
            PinState::EnabledPermBlocked => 5,
        }
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum AppType {
    #[default]
    Unknown,
    Sim,
    Usim,
    Ruim,
    Csim,
    Isim,
}

impl AppType {
    pub fn from_i32(v: i32) -> AppType {
        match v {
            1 => AppType::Sim,
            2 => AppType::Usim,
            3 => AppType::Ruim,
            4 => AppType::Csim,
            5 => AppType::Isim,
            _ => AppType::Unknown,
        }
    }

    pub fn to_i32(self) -> i32 {
        match self {
            AppType::Unknown => 0,
            AppType::Sim => 1,
            AppType::Usim => 2,
            AppType::Ruim => 3,
            AppType::Csim => 4,
            AppType::Isim => 5,
        }
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum AppState {
    #[default]
    Unknown,
    Detected,
    Pin,
    Puk,
    SubscriptionPerso,
    Ready,
}

impl AppState {
    pub fn from_i32(v: i32) -> AppState {
        match v {
            1 => AppState::Detected,
            2 => AppState::Pin,
            3 => AppState::Puk,
            4 => AppState::SubscriptionPerso,
            5 => AppState::Ready,
            _ => AppState::Unknown,
        }
    }

    pub fn to_i32(self) -> i32 {
        match self {
            AppState::Unknown => 0,
            AppState::Detected => 1,
            AppState::Pin => 2,
            AppState::Puk => 3,
            AppState::SubscriptionPerso => 4,
            AppState::Ready => 5,
        }
    }

    pub fn word(self) -> &'static str {
        match self {
            AppState::Unknown => "unknown",
            AppState::Detected => "detected",
            AppState::Pin => "pin locked",
            AppState::Puk => "puk locked",
            AppState::SubscriptionPerso => "network locked",
            AppState::Ready => "ready",
        }
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct AppStatus {
    pub app_type: AppType,
    pub app_state: AppState,
    pub perso_substate: i32,
    pub pin1_replaced: bool,
    pub pin1: PinState,
    pub pin2: PinState,
}

impl AppStatus {
    pub fn encode(&self, p: &mut Parcel) {
        p.put_parcelable(|p| {
            p.put_i32(self.app_type.to_i32());
            p.put_i32(self.app_state.to_i32());
            p.put_i32(self.perso_substate);
            p.put_str(""); // aidPtr (never stored)
            p.put_str(""); // appLabelPtr (never stored)
            p.put_i32(self.pin1_replaced as i32);
            p.put_i32(self.pin1.to_i32());
            p.put_i32(self.pin2.to_i32());
        });
    }

    pub fn decode(r: &mut Reader<'_>) -> Result<AppStatus, i32> {
        let end = r.parcelable().ok_or(-libc::EPROTO)?;
        let app_type = AppType::from_i32(r.i32());
        let app_state = AppState::from_i32(r.i32());
        let perso_substate = r.i32();
        let _aid = r.string(128).ok_or(-libc::EPROTO)?;
        let _label = r.string(128).ok_or(-libc::EPROTO)?;
        let pin1_replaced = r.i32() != 0;
        let pin1 = PinState::from_i32(r.i32());
        let pin2 = PinState::from_i32(r.i32());
        if r.is_bad() || r.position() > end {
            return Err(-libc::EPROTO);
        }
        r.set_position(end);
        Ok(AppStatus { app_type, app_state, perso_substate, pin1_replaced, pin1, pin2 })
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct SlotPortMapping {
    pub physical_slot_id: i32,
    pub port_id: i32,
}

impl SlotPortMapping {
    pub fn encode(&self, p: &mut Parcel) {
        p.put_parcelable(|p| {
            p.put_i32(self.physical_slot_id);
            p.put_i32(self.port_id);
        });
    }

    pub fn decode(r: &mut Reader<'_>) -> Result<SlotPortMapping, i32> {
        let end = r.parcelable().ok_or(-libc::EPROTO)?;
        let physical_slot_id = r.i32();
        let port_id = r.i32();
        if r.is_bad() || r.position() > end {
            return Err(-libc::EPROTO);
        }
        r.set_position(end);
        Ok(SlotPortMapping { physical_slot_id, port_id })
    }
}

/// Decoded `CardStatus` without any private card identifier (ICCID and EID are reduced to presence booleans).
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct CardStatus {
    pub card_state: CardState,
    pub universal_pin_state: PinState,
    pub gsm_umts_app_index: i32,
    pub cdma_app_index: i32,
    pub ims_app_index: i32,
    pub applications: Vec<AppStatus>,
    /// True if `iccid` was non-empty on the wire (value discarded immediately).
    pub has_iccid: bool,
    /// True if `eid` was non-empty on the wire (indicates an eUICC / eSIM slot; value discarded immediately).
    pub has_eid: bool,
    pub slot_map: SlotPortMapping,
    /// `MultipleEnabledProfilesMode` (0=NONE, 1=MEP_A1, 2=MEP_A2, 3=MEP_B).
    pub supported_mep_mode: i32,
}

impl CardStatus {
    /// Active GSM/UMTS/USIM application, if indexed.
    pub fn primary_app(&self) -> Option<&AppStatus> {
        usize::try_from(self.gsm_umts_app_index).ok().and_then(|i| self.applications.get(i))
    }

    pub fn encode_for_test(&self, p: &mut Parcel, iccid: &str, eid: &str) {
        p.put_parcelable(|p| {
            p.put_i32(self.card_state.to_i32());
            p.put_i32(self.universal_pin_state.to_i32());
            p.put_i32(self.gsm_umts_app_index);
            p.put_i32(self.cdma_app_index);
            p.put_i32(self.ims_app_index);
            p.put_i32(self.applications.len() as i32);
            for app in &self.applications {
                app.encode(p);
            }
            p.put_str(""); // atr
            p.put_str(iccid);
            p.put_str(eid);
            self.slot_map.encode(p);
            p.put_i32(self.supported_mep_mode);
        });
    }

    pub fn decode(r: &mut Reader<'_>) -> Result<CardStatus, i32> {
        let end = r.parcelable().ok_or(-libc::EPROTO)?;
        let card_state = CardState::from_i32(r.i32());
        let universal_pin_state = PinState::from_i32(r.i32());
        let gsm_umts_app_index = r.i32();
        let cdma_app_index = r.i32();
        let ims_app_index = r.i32();
        let app_count = r.i32();
        if r.is_bad() || !(-1..=64).contains(&app_count) {
            return Err(-libc::EPROTO);
        }
        let mut applications = Vec::new();
        for _ in 0..app_count.max(0) {
            applications.push(AppStatus::decode(r)?);
        }
        let _atr = r.string(256).ok_or(-libc::EPROTO)?;
        let has_iccid = !r.string(64).ok_or(-libc::EPROTO)?.is_empty();
        let has_eid = !r.string(64).ok_or(-libc::EPROTO)?.is_empty();
        let slot_map = if r.position() + 4 <= end { SlotPortMapping::decode(r)? } else { SlotPortMapping::default() };
        let supported_mep_mode = if r.position() + 4 <= end { r.i32() } else { 0 };
        if r.is_bad() || r.position() > end {
            return Err(-libc::EPROTO);
        }
        r.set_position(end);
        Ok(CardStatus {
            card_state,
            universal_pin_state,
            gsm_umts_app_index,
            cdma_app_index,
            ims_app_index,
            applications,
            has_iccid,
            has_eid,
            slot_map,
            supported_mep_mode,
        })
    }
}

// ---- IRadioNetwork: Operator, RegStateResult, SignalStrength ------------------------------------------------------

#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct OperatorInfo {
    pub long_name: String,
    pub short_name: String,
    pub plmn: String,
}

impl OperatorInfo {
    pub fn display_name(&self) -> Option<&str> {
        if !self.short_name.is_empty() {
            Some(&self.short_name)
        } else if !self.long_name.is_empty() {
            Some(&self.long_name)
        } else if !self.plmn.is_empty() {
            Some(&self.plmn)
        } else {
            None
        }
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum RegState {
    #[default]
    NotRegNotSearching,
    RegHome,
    NotRegSearching,
    RegDenied,
    Unknown,
    RegRoaming,
    EmergencyOnly,
}

impl RegState {
    pub fn from_i32(v: i32) -> RegState {
        match v {
            0 => RegState::NotRegNotSearching,
            1 => RegState::RegHome,
            2 => RegState::NotRegSearching,
            3 => RegState::RegDenied,
            5 => RegState::RegRoaming,
            10 | 12 | 13 | 14 | 20 => RegState::EmergencyOnly,
            _ => RegState::Unknown,
        }
    }

    pub fn to_i32(self) -> i32 {
        match self {
            RegState::NotRegNotSearching => 0,
            RegState::RegHome => 1,
            RegState::NotRegSearching => 2,
            RegState::RegDenied => 3,
            RegState::Unknown => 4,
            RegState::RegRoaming => 5,
            RegState::EmergencyOnly => 10,
        }
    }

    pub fn is_registered(self) -> bool {
        matches!(self, RegState::RegHome | RegState::RegRoaming)
    }

    pub fn word(self) -> &'static str {
        match self {
            RegState::RegHome => "home",
            RegState::RegRoaming => "roaming",
            RegState::NotRegSearching => "searching",
            RegState::NotRegNotSearching => "not registered",
            RegState::RegDenied => "denied",
            RegState::EmergencyOnly => "emergency only",
            RegState::Unknown => "unknown",
        }
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum RadioTech {
    #[default]
    Unknown,
    Gprs,
    Edge,
    Umts,
    Hsdpa,
    Hsupa,
    Hspa,
    Lte,
    Hspap,
    Gsm,
    TdScdma,
    Iwlan,
    LteCa,
    Nr,
    Other(i32),
}

impl RadioTech {
    pub fn from_i32(v: i32) -> RadioTech {
        match v {
            0 => RadioTech::Unknown,
            1 => RadioTech::Gprs,
            2 => RadioTech::Edge,
            3 => RadioTech::Umts,
            9 => RadioTech::Hsdpa,
            10 => RadioTech::Hsupa,
            11 => RadioTech::Hspa,
            14 => RadioTech::Lte,
            15 => RadioTech::Hspap,
            16 => RadioTech::Gsm,
            17 => RadioTech::TdScdma,
            18 => RadioTech::Iwlan,
            19 => RadioTech::LteCa,
            20 => RadioTech::Nr,
            other => RadioTech::Other(other),
        }
    }

    pub fn to_i32(self) -> i32 {
        match self {
            RadioTech::Unknown => 0,
            RadioTech::Gprs => 1,
            RadioTech::Edge => 2,
            RadioTech::Umts => 3,
            RadioTech::Hsdpa => 9,
            RadioTech::Hsupa => 10,
            RadioTech::Hspa => 11,
            RadioTech::Lte => 14,
            RadioTech::Hspap => 15,
            RadioTech::Gsm => 16,
            RadioTech::TdScdma => 17,
            RadioTech::Iwlan => 18,
            RadioTech::LteCa => 19,
            RadioTech::Nr => 20,
            RadioTech::Other(v) => v,
        }
    }

    pub fn name(self) -> &'static str {
        match self {
            RadioTech::Unknown => "Unknown",
            RadioTech::Gprs => "GPRS",
            RadioTech::Edge => "EDGE",
            RadioTech::Umts => "UMTS",
            RadioTech::Hsdpa => "HSDPA",
            RadioTech::Hsupa => "HSUPA",
            RadioTech::Hspa => "HSPA",
            RadioTech::Lte => "LTE",
            RadioTech::Hspap => "HSPA+",
            RadioTech::Gsm => "GSM",
            RadioTech::TdScdma => "TD-SCDMA",
            RadioTech::Iwlan => "IWLAN",
            RadioTech::LteCa => "LTE-CA",
            RadioTech::Nr => "5G NR",
            RadioTech::Other(_) => "Other",
        }
    }
}

/// Skips an AIDL `CellIdentity` union (`non-null` marker, `tag`, then either `bool noinit` for tag 0 or a nested
/// `CellIdentity*` parcelable for tags 1..=6) without keeping any cell tower identifier.
fn skip_cell_identity_union(r: &mut Reader<'_>) -> Result<(), i32> {
    let present = r.i32();
    if r.is_bad() {
        return Err(-libc::EPROTO);
    }
    if present == 0 {
        return Ok(());
    }
    if present != 1 {
        r.mark_bad();
        return Err(-libc::EPROTO);
    }
    let tag = r.i32();
    if r.is_bad() {
        return Err(-libc::EPROTO);
    }
    match tag {
        0 => {
            let _noinit = r.i32();
            if r.is_bad() {
                return Err(-libc::EPROTO);
            }
            Ok(())
        }
        1..=6 => {
            let end = r.parcelable().ok_or(-libc::EPROTO)?;
            r.set_position(end);
            Ok(())
        }
        _ => {
            r.mark_bad();
            Err(-libc::EPROTO)
        }
    }
}

#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct RegStateResult {
    pub reg_state: RegState,
    pub rat: RadioTech,
    pub reason_for_denial: i32,
    pub registered_plmn: String,
}

impl RegStateResult {
    pub fn encode(&self, p: &mut Parcel) {
        p.put_parcelable(|p| {
            p.put_i32(self.reg_state.to_i32());
            p.put_i32(self.rat.to_i32());
            p.put_i32(self.reason_for_denial);
            // CellIdentity union: non-null, tag 0 (noinit = true)
            p.put_i32(1);
            p.put_i32(0);
            p.put_i32(1);
            p.put_str(&self.registered_plmn);
            // AccessTechnologySpecificInfo union: non-null, tag 0 (noinit = true)
            p.put_i32(1);
            p.put_i32(0);
            p.put_i32(1);
        });
    }

    pub fn decode(r: &mut Reader<'_>) -> Result<RegStateResult, i32> {
        let end = r.parcelable().ok_or(-libc::EPROTO)?;
        let reg_state = RegState::from_i32(r.i32());
        let rat = RadioTech::from_i32(r.i32());
        let reason_for_denial = r.i32();
        skip_cell_identity_union(r)?;
        let registered_plmn = if r.position() + 4 <= end { r.string(16).ok_or(-libc::EPROTO)? } else { String::new() };
        if r.is_bad() || r.position() > end {
            return Err(-libc::EPROTO);
        }
        r.set_position(end);
        Ok(RegStateResult { reg_state, rat, reason_for_denial, registered_plmn })
    }
}

/// Invalid / unavailable sentinel in Android `SignalStrength` parcelables.
pub const SIGNAL_INVALID: i32 = i32::MAX;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct LteSignalStrength {
    pub signal_strength: i32,
    pub rsrp: i32,
    pub rsrq: i32,
    pub rssnr: i32,
    pub cqi: i32,
    pub timing_advance: i32,
    pub cqi_table_index: i32,
}

impl Default for LteSignalStrength {
    fn default() -> Self {
        Self {
            signal_strength: 99,
            rsrp: SIGNAL_INVALID,
            rsrq: SIGNAL_INVALID,
            rssnr: SIGNAL_INVALID,
            cqi: SIGNAL_INVALID,
            timing_advance: SIGNAL_INVALID,
            cqi_table_index: SIGNAL_INVALID,
        }
    }
}

impl LteSignalStrength {
    pub fn encode(&self, p: &mut Parcel) {
        p.put_parcelable(|p| {
            p.put_i32(self.signal_strength);
            p.put_i32(self.rsrp);
            p.put_i32(self.rsrq);
            p.put_i32(self.rssnr);
            p.put_i32(self.cqi);
            p.put_i32(self.timing_advance);
            p.put_i32(self.cqi_table_index);
        });
    }

    pub fn decode(r: &mut Reader<'_>) -> Result<LteSignalStrength, i32> {
        let end = r.parcelable().ok_or(-libc::EPROTO)?;
        let mut s = LteSignalStrength {
            signal_strength: r.i32(),
            rsrp: r.i32(),
            rsrq: r.i32(),
            rssnr: r.i32(),
            cqi: r.i32(),
            timing_advance: r.i32(),
            cqi_table_index: SIGNAL_INVALID,
        };
        if r.position() + 4 <= end {
            s.cqi_table_index = r.i32();
        }
        if r.is_bad() || r.position() > end {
            return Err(-libc::EPROTO);
        }
        r.set_position(end);
        Ok(s)
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct NrSignalStrength {
    pub ss_rsrp: i32,
    pub ss_rsrq: i32,
    pub ss_sinr: i32,
    pub csi_rsrp: i32,
    pub csi_rsrq: i32,
    pub csi_sinr: i32,
    pub csi_cqi_table_index: i32,
    pub timing_advance: i32,
}

impl Default for NrSignalStrength {
    fn default() -> Self {
        Self {
            ss_rsrp: SIGNAL_INVALID,
            ss_rsrq: SIGNAL_INVALID,
            ss_sinr: SIGNAL_INVALID,
            csi_rsrp: SIGNAL_INVALID,
            csi_rsrq: SIGNAL_INVALID,
            csi_sinr: SIGNAL_INVALID,
            csi_cqi_table_index: SIGNAL_INVALID,
            timing_advance: SIGNAL_INVALID,
        }
    }
}

impl NrSignalStrength {
    pub fn encode(&self, p: &mut Parcel) {
        p.put_parcelable(|p| {
            p.put_i32(self.ss_rsrp);
            p.put_i32(self.ss_rsrq);
            p.put_i32(self.ss_sinr);
            p.put_i32(self.csi_rsrp);
            p.put_i32(self.csi_rsrq);
            p.put_i32(self.csi_sinr);
            p.put_i32(self.csi_cqi_table_index);
            p.put_bytes(&[]); // csiCqiReport
            p.put_i32(self.timing_advance);
        });
    }

    pub fn decode(r: &mut Reader<'_>) -> Result<NrSignalStrength, i32> {
        let end = r.parcelable().ok_or(-libc::EPROTO)?;
        let mut s = NrSignalStrength {
            ss_rsrp: r.i32(),
            ss_rsrq: r.i32(),
            ss_sinr: r.i32(),
            csi_rsrp: r.i32(),
            csi_rsrq: r.i32(),
            csi_sinr: r.i32(),
            csi_cqi_table_index: SIGNAL_INVALID,
            timing_advance: SIGNAL_INVALID,
        };
        if r.position() + 4 <= end {
            s.csi_cqi_table_index = r.i32();
        }
        if r.position() + 4 <= end {
            let _report = r.bytes().ok_or(-libc::EPROTO)?;
        }
        if r.position() + 4 <= end {
            s.timing_advance = r.i32();
        }
        if r.is_bad() || r.position() > end {
            return Err(-libc::EPROTO);
        }
        r.set_position(end);
        Ok(s)
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct SignalStrength {
    pub gsm_rssi: Option<i32>,
    pub wcdma_rscp: Option<i32>,
    pub lte: LteSignalStrength,
    pub nr: NrSignalStrength,
}

fn rsrp_to_dbm(v: i32) -> Option<i32> {
    if (44..=140).contains(&v) {
        Some(-v)
    } else if (-140..=-44).contains(&v) {
        Some(v)
    } else {
        None
    }
}

fn skip_nested_parcelable(r: &mut Reader<'_>) -> Result<(), i32> {
    let end = r.parcelable().ok_or(-libc::EPROTO)?;
    r.set_position(end);
    Ok(())
}

impl SignalStrength {
    /// Best available dBm reading (prefers 5G NR SS-RSRP, then LTE RSRP, then WCDMA RSCP, then GSM RSSI).
    pub fn best_dbm(&self) -> Option<i32> {
        rsrp_to_dbm(self.nr.ss_rsrp).or_else(|| rsrp_to_dbm(self.lte.rsrp)).or(self.wcdma_rscp).or(self.gsm_rssi)
    }

    /// Standard 0..=4 bar mapping from best dBm (AOSP LTE/NR RSRP thresholds).
    pub fn bars(&self) -> u8 {
        match self.best_dbm() {
            Some(dbm) if dbm >= -85 => 4,
            Some(dbm) if dbm >= -95 => 3,
            Some(dbm) if dbm >= -105 => 2,
            Some(dbm) if dbm >= -115 => 1,
            _ => 0,
        }
    }

    pub fn encode(&self, p: &mut Parcel) {
        p.put_parcelable(|p| {
            // gsm: signalStrength, bitErrorRate, timingAdvance
            p.put_parcelable(|p| {
                p.put_i32(self.gsm_rssi.map_or(99, |dbm| ((dbm + 113) / 2).clamp(0, 31)));
                p.put_i32(99);
                p.put_i32(SIGNAL_INVALID);
            });
            // cdma: dbm, ecio
            p.put_parcelable(|p| {
                p.put_i32(SIGNAL_INVALID);
                p.put_i32(SIGNAL_INVALID);
            });
            // evdo: dbm, ecio, signalNoiseRatio
            p.put_parcelable(|p| {
                p.put_i32(SIGNAL_INVALID);
                p.put_i32(SIGNAL_INVALID);
                p.put_i32(SIGNAL_INVALID);
            });
            // lte
            self.lte.encode(p);
            // tdscdma: signalStrength, bitErrorRate, rscp
            p.put_parcelable(|p| {
                p.put_i32(SIGNAL_INVALID);
                p.put_i32(SIGNAL_INVALID);
                p.put_i32(SIGNAL_INVALID);
            });
            // wcdma: signalStrength, bitErrorRate, rscp, ecno
            p.put_parcelable(|p| {
                p.put_i32(99);
                p.put_i32(99);
                p.put_i32(self.wcdma_rscp.map_or(255, |dbm| (dbm + 120).clamp(0, 96)));
                p.put_i32(255);
            });
            // nr
            self.nr.encode(p);
        });
    }

    pub fn decode(r: &mut Reader<'_>) -> Result<SignalStrength, i32> {
        let end = r.parcelable().ok_or(-libc::EPROTO)?;
        // 1. gsm
        let gsm_end = r.parcelable().ok_or(-libc::EPROTO)?;
        let gsm_asu = r.i32();
        r.set_position(gsm_end);
        let gsm_rssi = if (0..=31).contains(&gsm_asu) { Some(-113 + 2 * gsm_asu) } else { None };
        // 2. cdma, 3. evdo
        skip_nested_parcelable(r)?;
        skip_nested_parcelable(r)?;
        // 4. lte
        let lte = LteSignalStrength::decode(r)?;
        // 5. tdscdma
        skip_nested_parcelable(r)?;
        // 6. wcdma
        let wcdma_end = r.parcelable().ok_or(-libc::EPROTO)?;
        let _w_ss = r.i32();
        let _w_ber = r.i32();
        let w_rscp = if r.position() + 4 <= wcdma_end { r.i32() } else { 255 };
        r.set_position(wcdma_end);
        let wcdma_rscp = if (0..=96).contains(&w_rscp) { Some(-120 + w_rscp) } else { None };
        // 7. nr
        let nr = NrSignalStrength::decode(r)?;
        if r.is_bad() || r.position() > end {
            return Err(-libc::EPROTO);
        }
        r.set_position(end);
        Ok(SignalStrength { gsm_rssi, wcdma_rscp, lte, nr })
    }
}

// ---- IRadioData: DataProfileInfo, LinkAddress, SetupDataCallResult ------------------------------------------------

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(i32)]
pub enum AccessNetwork {
    #[default]
    Unknown = 0,
    Geran = 1,
    Utran = 2,
    Eutran = 3,
    Cdma2000 = 4,
    Iwlan = 5,
    Ngran = 6,
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(i32)]
pub enum PdpProtocolType {
    Unknown = -1,
    Ip = 0,
    Ipv6 = 1,
    #[default]
    Ipv4v6 = 2,
    Ppp = 3,
    NonIp = 4,
    Unstructured = 5,
}

impl PdpProtocolType {
    pub fn from_i32(v: i32) -> PdpProtocolType {
        match v {
            0 => PdpProtocolType::Ip,
            1 => PdpProtocolType::Ipv6,
            2 => PdpProtocolType::Ipv4v6,
            3 => PdpProtocolType::Ppp,
            4 => PdpProtocolType::NonIp,
            5 => PdpProtocolType::Unstructured,
            _ => PdpProtocolType::Unknown,
        }
    }

    pub fn name(self) -> &'static str {
        match self {
            PdpProtocolType::Ip => "IP",
            PdpProtocolType::Ipv6 => "IPV6",
            PdpProtocolType::Ipv4v6 => "IPV4V6",
            PdpProtocolType::Ppp => "PPP",
            PdpProtocolType::NonIp => "NON_IP",
            PdpProtocolType::Unstructured => "UNSTRUCTURED",
            PdpProtocolType::Unknown => "UNKNOWN",
        }
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(i32)]
pub enum ApnAuthType {
    #[default]
    NoPapNoChap = 0,
    PapNoChap = 1,
    NoPapChap = 2,
    PapChap = 3,
}

impl ApnAuthType {
    pub fn from_i32(v: i32) -> ApnAuthType {
        match v {
            1 => ApnAuthType::PapNoChap,
            2 => ApnAuthType::NoPapChap,
            3 => ApnAuthType::PapChap,
            _ => ApnAuthType::NoPapNoChap,
        }
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(i32)]
pub enum DataRequestReason {
    #[default]
    Normal = 1,
    Shutdown = 2,
    Handover = 3,
}

impl DataRequestReason {
    pub fn from_i32(v: i32) -> DataRequestReason {
        match v {
            2 => DataRequestReason::Shutdown,
            3 => DataRequestReason::Handover,
            _ => DataRequestReason::Normal,
        }
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum DataCallActive {
    #[default]
    Inactive,
    Dormant,
    Active,
    Unknown(i32),
}

impl DataCallActive {
    pub fn from_i32(v: i32) -> DataCallActive {
        match v {
            0 => DataCallActive::Inactive,
            1 => DataCallActive::Dormant,
            2 => DataCallActive::Active,
            other => DataCallActive::Unknown(other),
        }
    }

    pub fn to_i32(self) -> i32 {
        match self {
            DataCallActive::Inactive => 0,
            DataCallActive::Dormant => 1,
            DataCallActive::Active => 2,
            DataCallActive::Unknown(v) => v,
        }
    }

    pub fn word(self) -> &'static str {
        match self {
            DataCallActive::Inactive => "inactive",
            DataCallActive::Dormant => "dormant",
            DataCallActive::Active => "active",
            DataCallActive::Unknown(_) => "unknown",
        }
    }
}

/// `android.hardware.radio.data.DataProfileInfo` (frozen v2).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct DataProfileInfo {
    pub profile_id: i32,
    pub apn: String,
    pub protocol: PdpProtocolType,
    pub roaming_protocol: PdpProtocolType,
    pub auth_type: ApnAuthType,
    pub user: String,
    pub password: String,
    pub profile_type: i32,
    pub max_conns_time: i32,
    pub max_conns: i32,
    pub wait_time: i32,
    pub enabled: bool,
    /// `ApnTypes.DEFAULT` = 17 (`0x11`).
    pub supported_apn_types_bitmap: i32,
    pub bearer_bitmap: i32,
    pub mtu_v4: i32,
    pub mtu_v6: i32,
    pub preferred: bool,
    pub persistent: bool,
    pub always_on: bool,
}

impl DataProfileInfo {
    /// Default internet APN profile (`ID_DEFAULT`, `TYPE_3GPP`, `IPV4V6`, `ApnTypes.DEFAULT = 17`).
    pub fn internet(apn: &str) -> DataProfileInfo {
        DataProfileInfo {
            profile_id: 0,
            apn: apn.to_owned(),
            protocol: PdpProtocolType::Ipv4v6,
            roaming_protocol: PdpProtocolType::Ipv4v6,
            auth_type: ApnAuthType::NoPapNoChap,
            user: String::new(),
            password: String::new(),
            profile_type: 1, // TYPE_3GPP
            max_conns_time: 0,
            max_conns: 0,
            wait_time: 0,
            enabled: true,
            supported_apn_types_bitmap: 17, // ApnTypes::DEFAULT
            bearer_bitmap: 0,
            mtu_v4: 0,
            mtu_v6: 0,
            preferred: true,
            persistent: false,
            always_on: false,
        }
    }

    pub fn encode(&self, p: &mut Parcel) {
        p.put_parcelable(|p| {
            p.put_i32(self.profile_id);
            p.put_str(&self.apn);
            p.put_i32(self.protocol as i32);
            p.put_i32(self.roaming_protocol as i32);
            p.put_i32(self.auth_type as i32);
            p.put_str(&self.user);
            p.put_str(&self.password);
            p.put_i32(self.profile_type);
            p.put_i32(self.max_conns_time);
            p.put_i32(self.max_conns);
            p.put_i32(self.wait_time);
            p.put_i32(self.enabled as i32);
            p.put_i32(self.supported_apn_types_bitmap);
            p.put_i32(self.bearer_bitmap);
            p.put_i32(self.mtu_v4);
            p.put_i32(self.mtu_v6);
            p.put_i32(self.preferred as i32);
            p.put_i32(self.persistent as i32);
            p.put_i32(self.always_on as i32);
            // TrafficDescriptor (non-null parcelable with dnn = apn, osAppId = null)
            p.put_parcelable(|p| {
                p.put_string(if self.apn.is_empty() { None } else { Some(&self.apn) });
                p.put_i32(0); // null OsAppId
            });
        });
    }

    pub fn decode(r: &mut Reader<'_>) -> Result<DataProfileInfo, i32> {
        let end = r.parcelable().ok_or(-libc::EPROTO)?;
        let profile_id = r.i32();
        let apn = r.string(128).ok_or(-libc::EPROTO)?;
        let protocol = PdpProtocolType::from_i32(r.i32());
        let roaming_protocol = PdpProtocolType::from_i32(r.i32());
        let auth_type = ApnAuthType::from_i32(r.i32());
        let user = r.string(128).ok_or(-libc::EPROTO)?;
        let password = r.string(128).ok_or(-libc::EPROTO)?;
        let profile_type = r.i32();
        let max_conns_time = r.i32();
        let max_conns = r.i32();
        let wait_time = r.i32();
        let enabled = r.i32() != 0;
        let supported_apn_types_bitmap = r.i32();
        let bearer_bitmap = r.i32();
        let mtu_v4 = r.i32();
        let mtu_v6 = r.i32();
        let preferred = r.i32() != 0;
        let persistent = r.i32() != 0;
        let always_on = r.i32() != 0;
        if r.is_bad() || r.position() > end {
            return Err(-libc::EPROTO);
        }
        r.set_position(end);
        Ok(DataProfileInfo {
            profile_id,
            apn,
            protocol,
            roaming_protocol,
            auth_type,
            user,
            password,
            profile_type,
            max_conns_time,
            max_conns,
            wait_time,
            enabled,
            supported_apn_types_bitmap,
            bearer_bitmap,
            mtu_v4,
            mtu_v6,
            preferred,
            persistent,
            always_on,
        })
    }
}

#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct LinkAddress {
    pub address: String,
    pub properties: i32,
    pub deprecation_time: i64,
    pub expiration_time: i64,
}

impl LinkAddress {
    pub fn encode(&self, p: &mut Parcel) {
        p.put_parcelable(|p| {
            p.put_str(&self.address);
            p.put_i32(self.properties);
            p.put_i64(self.deprecation_time);
            p.put_i64(self.expiration_time);
        });
    }

    pub fn decode(r: &mut Reader<'_>) -> Result<LinkAddress, i32> {
        let end = r.parcelable().ok_or(-libc::EPROTO)?;
        let address = r.string(128).ok_or(-libc::EPROTO)?;
        let properties = r.i32();
        let deprecation_time = r.i64();
        let expiration_time = r.i64();
        if r.is_bad() || r.position() > end {
            return Err(-libc::EPROTO);
        }
        r.set_position(end);
        Ok(LinkAddress { address, properties, deprecation_time, expiration_time })
    }
}

fn put_strings(p: &mut Parcel, items: &[String]) {
    p.put_i32(items.len() as i32);
    for s in items {
        p.put_str(s);
    }
}

fn read_strings(r: &mut Reader<'_>, max_count: usize, max_len: usize) -> Result<Vec<String>, i32> {
    let count = r.i32();
    if r.is_bad() || count < -1 || count as usize > max_count {
        return Err(-libc::EPROTO);
    }
    if count <= 0 {
        return Ok(Vec::new());
    }
    let mut out = Vec::with_capacity(count as usize);
    for _ in 0..count {
        out.push(r.string(max_len).ok_or(-libc::EPROTO)?);
    }
    Ok(out)
}

#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct SetupDataCallResult {
    pub cause: i32,
    pub suggested_retry_time: i64,
    pub cid: i32,
    pub active: DataCallActive,
    pub protocol: PdpProtocolType,
    pub ifname: String,
    pub addresses: Vec<LinkAddress>,
    pub dnses: Vec<String>,
    pub gateways: Vec<String>,
    pub pcscf: Vec<String>,
    pub mtu_v4: i32,
    pub mtu_v6: i32,
}

impl SetupDataCallResult {
    pub fn encode(&self, p: &mut Parcel) {
        p.put_parcelable(|p| {
            p.put_i32(self.cause);
            p.put_i64(self.suggested_retry_time);
            p.put_i32(self.cid);
            p.put_i32(self.active.to_i32());
            p.put_i32(self.protocol as i32);
            p.put_str(&self.ifname);
            p.put_i32(self.addresses.len() as i32);
            for a in &self.addresses {
                a.encode(p);
            }
            put_strings(p, &self.dnses);
            put_strings(p, &self.gateways);
            put_strings(p, &self.pcscf);
            p.put_i32(self.mtu_v4);
            p.put_i32(self.mtu_v6);
            // defaultQos union: non-null, tag 0 (noinit = true)
            p.put_i32(1);
            p.put_i32(0);
            p.put_i32(1);
            // qosSessions: empty array
            p.put_i32(0);
            // handoverFailureMode (byte as i32)
            p.put_i32(0);
            // pduSessionId
            p.put_i32(0);
            // sliceInfo: null
            p.put_i32(0);
            // trafficDescriptors: empty array
            p.put_i32(0);
        });
    }

    pub fn decode(r: &mut Reader<'_>) -> Result<SetupDataCallResult, i32> {
        let end = r.parcelable().ok_or(-libc::EPROTO)?;
        let cause = r.i32();
        let suggested_retry_time = r.i64();
        let cid = r.i32();
        let active = DataCallActive::from_i32(r.i32());
        let protocol = PdpProtocolType::from_i32(r.i32());
        let ifname = r.string(64).ok_or(-libc::EPROTO)?;
        let addr_count = r.i32();
        if r.is_bad() || !(-1..=64).contains(&addr_count) {
            return Err(-libc::EPROTO);
        }
        let mut addresses = Vec::new();
        for _ in 0..addr_count.max(0) {
            addresses.push(LinkAddress::decode(r)?);
        }
        let dnses = read_strings(r, 32, 128)?;
        let gateways = read_strings(r, 32, 128)?;
        let pcscf = read_strings(r, 32, 128)?;
        let mtu_v4 = if r.position() + 4 <= end { r.i32() } else { 0 };
        let mtu_v6 = if r.position() + 4 <= end { r.i32() } else { 0 };
        if r.is_bad() || r.position() > end {
            return Err(-libc::EPROTO);
        }
        r.set_position(end);
        Ok(SetupDataCallResult {
            cause,
            suggested_retry_time,
            cid,
            active,
            protocol,
            ifname,
            addresses,
            dnses,
            gateways,
            pcscf,
            mtu_v4,
            mtu_v6,
        })
    }

    pub fn decode_list(r: &mut Reader<'_>) -> Result<Vec<SetupDataCallResult>, i32> {
        let count = r.i32();
        if r.is_bad() || !(-1..=64).contains(&count) {
            return Err(-libc::EPROTO);
        }
        let mut out = Vec::new();
        for _ in 0..count.max(0) {
            out.push(SetupDataCallResult::decode(r)?);
        }
        Ok(out)
    }

    pub fn encode_list(p: &mut Parcel, list: &[SetupDataCallResult]) {
        p.put_i32(list.len() as i32);
        for item in list {
            item.encode(p);
        }
    }
}

// ---- Outgoing request parcel builders -----------------------------------------------------------------------------

/// Encodes `setResponseFunctions(response, indication)` for any `IRadio*` interface.
/// Pass `None` to send null binders on clean shutdown so `rild` detaches our callbacks cleanly.
pub fn encode_set_response_functions(
    descriptor: &str,
    response_obj: Option<u64>,
    indication_obj: Option<u64>,
) -> Parcel {
    let mut p = Parcel::with_token(descriptor);
    match response_obj {
        Some(id) => p.put_local(id),
        None => p.put_null_binder(),
    }
    match indication_obj {
        Some(id) => p.put_local(id),
        None => p.put_null_binder(),
    }
    p
}

/// Encodes a single-`serial` `IRadio*` request (`getBasebandVersion`, `getIccCardStatus`, `getOperator`,
/// `getDataRegistrationState`, `getSignalStrength`, `getDataCallList`).
pub fn encode_serial_request(descriptor: &str, serial: i32) -> Parcel {
    let mut p = Parcel::with_token(descriptor);
    p.put_i32(serial);
    p
}

/// Encodes `responseAcknowledgement()` (releases `rild` wakelocks after `*_ACK_EXP` callbacks).
pub fn encode_response_ack(descriptor: &str) -> Parcel {
    Parcel::with_token(descriptor)
}

/// Encodes `IRadioData.setupDataCall` (frozen v2 signature: 10 parameters, no separate `trafficDescriptor`).
#[allow(clippy::too_many_arguments)]
pub fn encode_setup_data_call(
    serial: i32,
    access_network: AccessNetwork,
    profile: &DataProfileInfo,
    roaming_allowed: bool,
    reason: DataRequestReason,
    addresses: &[LinkAddress],
    dnses: &[String],
    pdu_session_id: i32,
    match_all_rule_allowed: bool,
) -> Parcel {
    let mut p = Parcel::with_token(RADIO_DATA);
    p.put_i32(serial);
    p.put_i32(access_network as i32);
    profile.encode(&mut p);
    p.put_i32(roaming_allowed as i32);
    p.put_i32(reason as i32);
    p.put_i32(addresses.len() as i32);
    for a in addresses {
        a.encode(&mut p);
    }
    put_strings(&mut p, dnses);
    p.put_i32(pdu_session_id);
    p.put_i32(0); // @nullable SliceInfo = null
    p.put_i32(match_all_rule_allowed as i32);
    p
}

/// Encodes `IRadioData.deactivateDataCall(serial, cid, reason)`.
pub fn encode_deactivate_data_call(serial: i32, cid: i32, reason: DataRequestReason) -> Parcel {
    let mut p = Parcel::with_token(RADIO_DATA);
    p.put_i32(serial);
    p.put_i32(cid);
    p.put_i32(reason as i32);
    p
}
