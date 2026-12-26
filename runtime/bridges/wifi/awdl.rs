// SPDX-License-Identifier: MIT
//! Live AWDL / AirDrop bridge over Samsung / Google Wonder 1.5 (`wonder0` / `wondertap0` PASSTHRU vdev beside
//! `wlan0`, docs/hardware.md section 4a).
//!
//! Translates between the guest kernel's `OW_AWDL_*` in-band control messages (`drivers/net/oneios_wifi_proto.h`) and
//! Wonder 1.5's nl80211 vendor commands + `AF_PACKET` raw 802.11 monitor socket:
//!   - `probe`: read-only check for a Wonder wiphy with vendor commands 1/4/5 and `wlan0` present -> `OW_AWDL_CAPS`.
//!   - `enable`: opens `wonder0`, configures country / channel / HT MCS 0 / AWDL BSSID filter, brings `wonder0` up
//!     (opening `wondertap0`), reads `GET_IF_MAC_ADDR`, binds `AF_PACKET`, and reports `OW_AWDL_STATE`.
//!   - `set_channel` / `tx`: retunes `SET_FREQUENCY` when needed and injects radiotap-prefixed raw 802.11 MPDUs.
//!   - RX path: reads radiotap frames from `wonder0`, filters to valid AWDL action & data frames (dropping bad FCS,
//!     non-AWDL frames, and our own vdev's echoed frames), and delivers `OW_AWDL_RX` to the guest.
//!   - `disable` / `Drop`: closes `AF_PACKET`, brings `wonder0` down (closing `wondertap0`), and deletes `wonder0`
//!     so One UI's Wi-Fi and Quick Share always return to a clean state.

use super::p2p::{OUI_GOOGLE, WONDER_IFNAME};
use super::proto::{self, *};
use super::wonder::{
    caps_reply, freq_ok, mac_reply, mac_tsf_reply, radiotap_rx, radiotap_tx, set_bssid_filter, set_channel_schedule,
    set_feature, set_fixed_tx_rate, set_frequency, set_regulatory, AwdlKind, ChannelScheduleReq, WonderMacTsf,
    WonderOps, WonderScheduleEntry, AWDL_BSSID, WONDER_CMD_GET_CAP, WONDER_CMD_GET_IF_MAC_ADDR, WONDER_CMD_GET_MAC_TSF,
    WONDER_CMD_SET_CHANNEL_SCHEDULE_REQ, WONDER_CMD_SET_FEATURES, WONDER_CMD_SET_FILTER, WONDER_CMD_SET_FIXED_TX_RATE,
    WONDER_CMD_SET_FREQUENCY, WONDER_CMD_SET_REGULATORY, WONDER_FEATURE_CH_HOPPING,
};
use crate::hal::binder::{last_errno, strerror};
use crate::proto::wire::Wire;
use crate::{br_error, br_info};
use std::collections::VecDeque;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd, RawFd};
use std::sync::{Arc, Mutex};
use std::thread::JoinHandle;
use std::time::{Duration, Instant};
use xh_core::thread::lock;

const CMD_QUEUE_MAX: usize = 128;

/// Parse an incoming guest Ethernet control frame header, returning `(msg_kind, payload)`.
pub fn parse_guest_control(frame: &[u8]) -> Option<(u16, &[u8])> {
    if frame.len() < 14 || u16::from_be_bytes([frame[12], frame[13]]) != OW_ETHERTYPE {
        return None;
    }
    let (hdr, payload) = proto::message(frame)?;
    Some((hdr.kind, payload))
}

/// True for guest->host message types handled by the AWDL bridge.
pub fn is_awdl_msg(kind: u16) -> bool {
    matches!(kind, OW_AWDL_ENABLE | OW_AWDL_CHANNEL | OW_AWDL_TX)
}

/// Extract the unicast AWDL data sequence token matching `switch_awdl_data_token()` in `drivers/net/awdl/awdl_data.c`:
/// 802.11 Data frame (`fc0 == 0x08`), unicast RA (`(mpdu[4] & 1) == 0`), AWDL data header magic `0x03 0x04` at
/// offsets 32..34, little-endian 16-bit sequence number at offsets 34..36.
pub fn awdl_data_token(mpdu: &[u8]) -> Option<u16> {
    if mpdu.len() < 40 || mpdu[0] != 0x08 || (mpdu[4] & 1) != 0 || mpdu[32] != 0x03 || mpdu[33] != 0x04 {
        return None;
    }
    Some(u16::from_le_bytes([mpdu[34], mpdu[35]]))
}

/// Map a Wonder TX result into an `OW_AWDL_TX_*` completion outcome for `switch_awdl_core_tx_done()`.
/// Transient queue/radio backpressure errors map to `OW_AWDL_TX_EXPIRED` so `awdl_data.c` requeues the frame cleanly.
pub fn tx_outcome(res: Result<(), i32>) -> u8 {
    match res {
        Ok(()) => OW_AWDL_TX_ACKED,
        Err(e) if e == -libc::EAGAIN || e == -libc::ENOBUFS || e == -libc::EBUSY || e == -libc::ETIMEDOUT => {
            OW_AWDL_TX_EXPIRED
        }
        Err(_) => OW_AWDL_TX_FAILED,
    }
}

fn valid_unicast_mac(mac: [u8; 6]) -> bool {
    mac != [0; 6] && (mac[0] & 1) == 0
}

#[derive(Debug)]
struct Active {
    ifindex: u32,
    handle: i32,
    up: bool,
    freq_mhz: u16,
    vdev_mac: [u8; 6],
    guest_awdl_mac: [u8; 6],
    last_tsf_us: u64,
    has_tsf: bool,
    sched_enabled: bool,
    tune_err_logged: u32,
    tx_action: u64,
    tx_data: u64,
    tx_errors: u64,
    rx_action: u64,
    rx_data: u64,
    rx_unicast_data: u64,
    rx_dropped: u64,
    retunes: u64,
    retune_errors: u64,
    last_stats_at: Instant,
    last_stats_tx_action: u64,
    last_stats_tx_data: u64,
    last_stats_rx_action: u64,
    last_stats_rx_data: u64,
    last_stats_rx_unicast_data: u64,
}

/// Pure, synchronous Wonder 1.5 AWDL session over [`WonderOps`]. Teardown is guaranteed on [`disable`] and [`Drop`].
pub struct AwdlSession<O: WonderOps> {
    ops: O,
    station: String,
    name: String,
    guest_mac: [u8; 6],
    active: Option<Active>,
}

/// Ordered fallback AWDL social channels if Wonder's `set_up(true)` refuses `requested` with `-EINVAL` (e.g.
/// Wonder 1.5 without `SET_FEATURES` in same-band STA MCC, or a regulatory domain disallowing channel 149):
///   1. `sta_freq` if it is itself an AWDL social channel (SCC: zero MCC with `wlan0`),
///   2. `2437 MHz` (ch 6, 2.4 GHz: cross-band DBS with 5 GHz `wlan0` and legal worldwide),
///   3. `5220 MHz` (ch 44: legal in EU/JP where ch 149 is disallowed),
///   4. `5745 MHz` (ch 149).
fn fallback_freqs(requested: u16, sta_freq: u32) -> Vec<u16> {
    let mut out = Vec::with_capacity(3);
    let mut push = |f: u16| {
        if f != requested && !out.contains(&f) {
            out.push(f);
        }
    };
    if freq_ok(sta_freq) {
        push(sta_freq as u16);
    }
    push(2437);
    push(5220);
    push(5745);
    out
}

impl<O: WonderOps> AwdlSession<O> {
    pub fn new(ops: O, station: impl Into<String>, guest_mac: [u8; 6]) -> Self {
        Self { ops, station: station.into(), name: WONDER_IFNAME.to_owned(), guest_mac, active: None }
    }

    pub fn ops(&self) -> &O {
        &self.ops
    }

    pub fn ops_mut(&mut self) -> &mut O {
        &mut self.ops
    }

    pub fn is_running(&self) -> bool {
        self.active.is_some()
    }

    pub fn rx_handle(&self) -> Option<i32> {
        self.active.as_ref().map(|a| a.handle)
    }

    pub fn active_freq(&self) -> u16 {
        self.active.as_ref().map_or(0, |a| a.freq_mhz)
    }

    pub fn vdev_mac(&self) -> [u8; 6] {
        self.active.as_ref().map_or([0; 6], |a| a.vdev_mac)
    }

    pub fn last_tsf_us(&self) -> u64 {
        self.active.as_ref().map_or(0, |a| a.last_tsf_us)
    }

    /// Read-only probe of Wonder 1.5 availability: never opens `wonder0` or touches `wondertap0`.
    pub fn probe(&mut self) -> OwAwdlCaps {
        let Ok(radios) = self.ops.radios() else {
            return OwAwdlCaps::default();
        };
        let Some(w) = radios.wonder() else {
            br_info!("awdl: no Wonder radio found: AWDL unavailable");
            return OwAwdlCaps::default();
        };
        if ![1, 4, 5].iter().all(|s| w.has_vendor(OUI_GOOGLE, *s)) {
            br_info!("awdl: Wonder wiphy {} lacks SET_FREQUENCY/SET_REGULATORY/GET_IF_MAC_ADDR", w.wiphy);
            return OwAwdlCaps::default();
        }
        if !radios.ifaces.iter().any(|f| f.name == self.station) {
            br_info!("awdl: station {} missing: AWDL unavailable", self.station);
            return OwAwdlCaps::default();
        }
        let caps = OwAwdlCaps {
            capable: 1,
            channels_mask: OW_AWDL_CH_6 | OW_AWDL_CH_44 | OW_AWDL_CH_149,
            max_frame: OW_AWDL_MAX_FRAME as u16,
            pad: 0,
        };
        br_info!(
            "awdl: Wonder wiphy {} ({}) available for AirDrop/AWDL (channels 6/44/149, max {} B)",
            w.wiphy,
            if w.name.is_empty() { "?" } else { &w.name },
            caps.max_frame
        );
        caps
    }

    /// Enable Wonder 1.5 (`wonder0` + `wondertap0`) on `req.freq_mhz` and return the resulting `OwAwdlState`.
    pub fn enable(&mut self, req: &OwAwdlEnable) -> OwAwdlState {
        if let Some(a) = self.active.as_mut() {
            if valid_unicast_mac(req.mac) {
                a.guest_awdl_mac = req.mac;
            }
            let freq = if freq_ok(u32::from(req.freq_mhz)) { req.freq_mhz } else { a.freq_mhz };
            let cur_freq = a.freq_mhz;
            if freq != cur_freq {
                let _ = self.set_channel(freq);
            }
            if self.last_tsf_us() == 0 {
                let _ = self.query_mac_tsf();
            }
            let a = self.active.as_ref().expect("active");
            return OwAwdlState { running: 1, error: 0, freq_mhz: a.freq_mhz, mac: a.vdev_mac, tsf_us: a.last_tsf_us };
        }

        let freq = if freq_ok(u32::from(req.freq_mhz)) { req.freq_mhz } else { 5745 };
        match self.open_wonder(freq, req.mac) {
            Ok(active) => {
                let state = OwAwdlState {
                    running: 1,
                    error: 0,
                    freq_mhz: active.freq_mhz,
                    mac: active.vdev_mac,
                    tsf_us: active.last_tsf_us,
                };
                self.active = Some(active);
                state
            }
            Err(err) => OwAwdlState { running: 0, error: err, freq_mhz: 0, mac: [0; 6], tsf_us: 0 },
        }
    }

    fn open_wonder(&mut self, freq_mhz: u16, guest_awdl_mac: [u8; 6]) -> Result<Active, i32> {
        let mut radios = self.ops.radios().inspect_err(|rc| {
            br_error!("awdl: radios not read: {}", strerror(*rc));
        })?;
        let Some(w) = radios.wonder() else {
            br_error!("awdl: Wonder radio not present");
            return Err(-libc::ENODEV);
        };
        let wiphy = w.wiphy;
        let has_filter = w.has_vendor(OUI_GOOGLE, WONDER_CMD_SET_FILTER);
        let has_rate = w.has_vendor(OUI_GOOGLE, WONDER_CMD_SET_FIXED_TX_RATE);
        let has_sched = w.has_vendor(OUI_GOOGLE, WONDER_CMD_SET_CHANNEL_SCHEDULE_REQ);
        let has_tsf = w.has_vendor(OUI_GOOGLE, WONDER_CMD_GET_MAC_TSF);
        let has_get_cap = w.has_vendor(OUI_GOOGLE, WONDER_CMD_GET_CAP);
        let has_features = w.has_vendor(OUI_GOOGLE, WONDER_CMD_SET_FEATURES);
        if ![WONDER_CMD_SET_FREQUENCY, WONDER_CMD_SET_REGULATORY, WONDER_CMD_GET_IF_MAC_ADDR]
            .iter()
            .all(|s| w.has_vendor(OUI_GOOGLE, *s))
        {
            br_error!("awdl: Wonder wiphy {wiphy} lacks required vendor commands 1/4/5");
            return Err(-libc::EOPNOTSUPP);
        }

        // Remove any stale wonder0 (or legacy wondermon0) left by an earlier crashed session.
        if let Some(old) =
            radios.ifaces.iter().find(|f| (f.name == self.name || f.name == "wondermon0") && f.wiphy == wiphy).cloned()
        {
            br_info!("awdl: removing stale {} (index {})", old.name, old.ifindex);
            let _ = self.ops.set_up(&old.name, false);
            self.ops.del_iface(old.ifindex).inspect_err(|e| {
                br_error!("awdl: failed removing stale {}: {}", old.name, strerror(*e));
            })?;
            radios = self.ops.radios()?;
            if radios.wonder().is_none() {
                return Err(-libc::ENODEV);
            }
        }
        if radios.ifaces.iter().any(|f| f.wiphy == wiphy || f.name.starts_with("wondertap")) {
            br_error!("awdl: Wonder is busy (Quick Share active?): refusing");
            return Err(-libc::EBUSY);
        }
        let Some(sta) = radios.ifaces.iter().find(|f| f.name == self.station) else {
            br_error!("awdl: {} not present", self.station);
            return Err(-libc::ENODEV);
        };
        let sta_freq = sta.freq_mhz;

        // Always use the station radio's own regulatory domain so Wonder's init never alters One UI's country.
        let cc2: [u8; 2] = self
            .ops
            .country(sta.wiphy)
            .ok()
            .and_then(|c| {
                let b = c.as_bytes();
                (b.len() >= 2 && b[0].is_ascii_uppercase() && b[1].is_ascii_uppercase()).then_some([b[0], b[1]])
            })
            .unwrap_or_else(|| {
                br_info!("awdl: station country unknown; falling back to US");
                *b"US"
            });

        let ifindex = self.ops.new_monitor(wiphy, &self.name).inspect_err(|e| {
            br_error!("awdl: new_monitor {} on wiphy {wiphy} failed: {}", self.name, strerror(*e));
        })?;
        let mut up = false;
        let mut handle = None;

        let setup = (|| -> Result<Active, i32> {
            self.ops.vendor(ifindex, 4, &set_regulatory(64, &cc2).unwrap_or_default()).inspect_err(|e| {
                br_error!("awdl: SET_REGULATORY {}{} failed: {}", cc2[0] as char, cc2[1] as char, strerror(*e));
            })?;
            self.ops.vendor(ifindex, 1, &set_frequency(64, u32::from(freq_mhz)).unwrap_or_default()).inspect_err(
                |e| {
                    br_error!("awdl: SET_FREQUENCY {freq_mhz} MHz failed: {}", strerror(*e));
                },
            )?;
            if has_rate {
                self.ops.vendor(ifindex, 3, &set_fixed_tx_rate(64).unwrap_or_default()).inspect_err(|e| {
                    br_error!("awdl: SET_FIXED_TX_RATE failed: {}", strerror(*e));
                })?;
            }
            if has_filter {
                self.ops.vendor(ifindex, 2, &set_bssid_filter(64, &AWDL_BSSID).unwrap_or_default()).inspect_err(
                    |e| {
                        br_error!("awdl: SET_FILTER failed: {}", strerror(*e));
                    },
                )?;
            }
            let mut caps = None;
            if has_get_cap {
                if let Some(c) = self.ops.vendor(ifindex, WONDER_CMD_GET_CAP, &[]).ok().and_then(|r| caps_reply(&r)) {
                    br_info!(
                        "awdl: Wonder caps: ch_hop={} ra={} amsdu={} ampdu={} nss={} max={}B sched={} tsf={}",
                        u8::from(c.ch_hopping),
                        u8::from(c.rate_adaptation),
                        u8::from(c.amsdu),
                        u8::from(c.ampdu),
                        c.nss,
                        c.max_frame,
                        u8::from(has_sched),
                        u8::from(has_tsf),
                    );
                    caps = Some(c);
                }
            }
            let mut ch_hop_enabled = caps.is_some_and(|c| c.ch_hopping);
            if has_features {
                // On Samsung One UI 8 (`qca_cld3_kiwi_v2.ko` + `wonder.ko` 1.6.4), `__wlan_hdd_start_wondertap_intf`
                // rejects same-band STA MCC (e.g. `wlan0` on 5220 MHz + Wonder on 5745 MHz) with `-EINVAL` (`-22`)
                // unless CH hopping (feature 0) is enabled before `IFF_UP`.
                match self.ops.vendor(
                    ifindex,
                    WONDER_CMD_SET_FEATURES,
                    &set_feature(64, WONDER_FEATURE_CH_HOPPING, true).unwrap_or_default(),
                ) {
                    Ok(_) => ch_hop_enabled = true,
                    Err(e) => br_info!("awdl: SET_FEATURES(CH_HOPPING=1) rejected ({}); continuing", strerror(e)),
                }
            }

            let mut active_freq = freq_mhz;
            match self.ops.set_up(&self.name, true) {
                Ok(()) => {}
                Err(e) if e == -libc::EINVAL => {
                    br_error!(
                        "awdl: Wonder {} up on {} MHz (sta {} MHz, country {}{}) failed: {}; trying fallback channels",
                        self.name,
                        freq_mhz,
                        sta_freq,
                        cc2[0] as char,
                        cc2[1] as char,
                        strerror(e)
                    );
                    let mut last_err = e;
                    let mut brought_up = false;
                    for fb in fallback_freqs(freq_mhz, sta_freq) {
                        if let Err(fe) =
                            self.ops.vendor(ifindex, 1, &set_frequency(64, u32::from(fb)).unwrap_or_default())
                        {
                            br_error!("awdl: fallback SET_FREQUENCY {fb} MHz failed: {}", strerror(fe));
                            continue;
                        }
                        match self.ops.set_up(&self.name, true) {
                            Ok(()) => {
                                active_freq = fb;
                                brought_up = true;
                                break;
                            }
                            Err(ue) => {
                                br_error!(
                                    "awdl: fallback Wonder {} up on {fb} MHz failed: {}",
                                    self.name,
                                    strerror(ue)
                                );
                                last_err = ue;
                            }
                        }
                    }
                    if !brought_up {
                        return Err(last_err);
                    }
                }
                Err(e) => {
                    br_error!(
                        "awdl: Wonder {} up on {} MHz (sta {} MHz, country {}{}) failed: {}",
                        self.name,
                        freq_mhz,
                        sta_freq,
                        cc2[0] as char,
                        cc2[1] as char,
                        strerror(e)
                    );
                    return Err(e);
                }
            }
            up = true;
            let vdev_mac = self
                .ops
                .vendor(ifindex, WONDER_CMD_GET_IF_MAC_ADDR, &[])
                .ok()
                .and_then(|r| mac_reply(&r))
                .unwrap_or([0; 6]);
            let initial_tsf_us = if has_tsf {
                self.ops
                    .vendor(ifindex, WONDER_CMD_GET_MAC_TSF, &[])
                    .ok()
                    .and_then(|r| mac_tsf_reply(&r))
                    .map_or(0, |t| t.mac_tsf_us)
            } else {
                0
            };
            let sched_enabled = has_sched && ch_hop_enabled;
            let h = self.ops.open_frames(ifindex).inspect_err(|e| {
                br_error!("awdl: AF_PACKET open on {} failed: {}", self.name, strerror(*e));
            })?;
            handle = Some(h);
            br_info!(
                "awdl: Wonder {} up on {} MHz (sta {} MHz, country {}{}, vdev {:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}, sched={}, tsf={} us)",
                self.name,
                active_freq,
                sta_freq,
                cc2[0] as char,
                cc2[1] as char,
                vdev_mac[0],
                vdev_mac[1],
                vdev_mac[2],
                vdev_mac[3],
                vdev_mac[4],
                vdev_mac[5],
                u8::from(sched_enabled),
                initial_tsf_us,
            );
            Ok(Active {
                ifindex,
                handle: h,
                up: true,
                freq_mhz: active_freq,
                vdev_mac,
                guest_awdl_mac: if valid_unicast_mac(guest_awdl_mac) { guest_awdl_mac } else { [0; 6] },
                last_tsf_us: initial_tsf_us,
                has_tsf,
                sched_enabled,
                tune_err_logged: 0,
                tx_action: 0,
                tx_data: 0,
                tx_errors: 0,
                rx_action: 0,
                rx_data: 0,
                rx_unicast_data: 0,
                rx_dropped: 0,
                retunes: 0,
                retune_errors: 0,
                last_stats_at: Instant::now(),
                last_stats_tx_action: 0,
                last_stats_tx_data: 0,
                last_stats_rx_action: 0,
                last_stats_rx_data: 0,
                last_stats_rx_unicast_data: 0,
            })
        })();

        if setup.is_err() {
            if let Some(h) = handle {
                self.ops.close_frames(h);
            }
            if up {
                let _ = self.ops.set_up(&self.name, false);
            }
            let _ = self.ops.del_iface(ifindex);
        }
        setup
    }

    /// Read Wonder 1.6+ hardware MAC TSF via `GET_MAC_TSF` (subcmd 7), updating `last_tsf_us` when non-zero.
    pub fn query_mac_tsf(&mut self) -> Option<WonderMacTsf> {
        let (ifindex, has_tsf) = self.active.as_ref().map(|a| (a.ifindex, a.has_tsf))?;
        if !has_tsf {
            return None;
        }
        let reply = self.ops.vendor(ifindex, WONDER_CMD_GET_MAC_TSF, &[]).ok()?;
        let tsf = mac_tsf_reply(&reply)?;
        if tsf.mac_tsf_us != 0 {
            if let Some(a) = self.active.as_mut() {
                a.last_tsf_us = tsf.mac_tsf_us;
            }
        }
        Some(tsf)
    }

    /// Tune Wonder to another AWDL social channel (2437, 5220, or 5745 MHz) without an explicit dwell hint.
    pub fn set_channel(&mut self, freq_mhz: u16) -> Result<(), i32> {
        self.set_channel_with_dwell(freq_mhz, 0)
    }

    /// Tune Wonder to another AWDL social channel, preferring Wonder 1.6+ `SET_CHANNEL_SCHEDULE_REQ` when channel
    /// hopping is enabled and falling back cleanly to Wonder 1.5 `SET_FREQUENCY`.
    pub fn set_channel_with_dwell(&mut self, freq_mhz: u16, dwell_us: u32) -> Result<(), i32> {
        if !freq_ok(u32::from(freq_mhz)) {
            return Err(-libc::EINVAL);
        }
        let Some((ifindex, cur_freq, sched_enabled)) =
            self.active.as_ref().map(|a| (a.ifindex, a.freq_mhz, a.sched_enabled))
        else {
            return Err(-libc::ENETDOWN);
        };
        if cur_freq == freq_mhz {
            return Ok(());
        }
        if sched_enabled {
            let dwell_time_tu = if dwell_us > 0 { dwell_us.div_ceil(1024).clamp(16, 512) } else { 64 };
            let entries = [WonderScheduleEntry::nop_20mhz(u32::from(freq_mhz))];
            let payload = set_channel_schedule(
                128,
                &ChannelScheduleReq {
                    next_idx: 0,
                    dwell_time_tu,
                    switch_time_tsf: None,
                    tsf_offset_us: Some(0),
                    entries: &entries,
                },
            )
            .unwrap_or_default();
            match self.ops.vendor(ifindex, WONDER_CMD_SET_CHANNEL_SCHEDULE_REQ, &payload) {
                Ok(_) => {
                    if let Some(a) = self.active.as_mut() {
                        a.freq_mhz = freq_mhz;
                        a.retunes += 1;
                    }
                    return Ok(());
                }
                Err(e) => {
                    if e == -libc::EOPNOTSUPP {
                        if let Some(a) = self.active.as_mut() {
                            a.sched_enabled = false;
                        }
                    }
                    br_info!(
                        "awdl: SET_CHANNEL_SCHEDULE_REQ {} MHz failed ({}); falling back to SET_FREQUENCY",
                        freq_mhz,
                        strerror(e)
                    );
                }
            }
        }
        match self.ops.vendor(
            ifindex,
            WONDER_CMD_SET_FREQUENCY,
            &set_frequency(64, u32::from(freq_mhz)).unwrap_or_default(),
        ) {
            Ok(_) => {
                if let Some(a) = self.active.as_mut() {
                    a.freq_mhz = freq_mhz;
                    a.retunes += 1;
                }
                Ok(())
            }
            Err(e) => {
                if let Some(a) = self.active.as_mut() {
                    a.retune_errors += 1;
                }
                Err(e)
            }
        }
    }

    fn maybe_log_stats(&mut self) {
        let Some(a) = self.active.as_mut() else {
            return;
        };
        if a.last_stats_at.elapsed() < Duration::from_secs(60) {
            return;
        }
        let dtx_act = a.tx_action.saturating_sub(a.last_stats_tx_action);
        let dtx_data = a.tx_data.saturating_sub(a.last_stats_tx_data);
        let drx_act = a.rx_action.saturating_sub(a.last_stats_rx_action);
        let drx_data = a.rx_data.saturating_sub(a.last_stats_rx_data);
        let drx_ucast = a.rx_unicast_data.saturating_sub(a.last_stats_rx_unicast_data);
        a.last_stats_at = Instant::now();
        a.last_stats_tx_action = a.tx_action;
        a.last_stats_tx_data = a.tx_data;
        a.last_stats_rx_action = a.rx_action;
        a.last_stats_rx_data = a.rx_data;
        a.last_stats_rx_unicast_data = a.rx_unicast_data;
        br_info!(
            "awdl: 60 s: freq {} MHz, tx act {} data {} (total {}/{}, err {}), rx act {} data {} unicast {} (total {}/{}/{}, drop {}), retunes {} (err {})",
            a.freq_mhz,
            dtx_act,
            dtx_data,
            a.tx_action,
            a.tx_data,
            a.tx_errors,
            drx_act,
            drx_data,
            drx_ucast,
            a.rx_action,
            a.rx_data,
            a.rx_unicast_data,
            a.rx_dropped,
            a.retunes,
            a.retune_errors
        );
    }

    fn log_tune_error(&mut self, what: &str, freq_mhz: u16, err: i32) {
        if let Some(a) = self.active.as_mut() {
            if a.tune_err_logged < 4 {
                a.tune_err_logged += 1;
                br_error!("awdl: {what} to {freq_mhz} MHz failed: {}", strerror(err));
            }
        }
    }

    /// Transmit one guest raw 802.11 AWDL frame over Wonder, retuning channel first if requested.
    pub fn tx(&mut self, hdr: &OwAwdlTx, mpdu: &[u8]) -> Result<(), i32> {
        if mpdu.is_empty() || mpdu.len() > OW_AWDL_MAX_FRAME {
            return Err(-libc::EMSGSIZE);
        }
        if hdr.freq_mhz != 0 && freq_ok(u32::from(hdr.freq_mhz)) {
            let need_tune = self.active.as_ref().is_some_and(|a| a.freq_mhz != hdr.freq_mhz);
            if need_tune {
                if let Err(e) = self.set_channel_with_dwell(hdr.freq_mhz, hdr.stay_us) {
                    self.log_tune_error("tx retune", hdr.freq_mhz, e);
                }
            }
        }
        let Some(a) = self.active.as_mut() else {
            return Err(-libc::ENETDOWN);
        };
        if mpdu.len() >= 22 && mpdu[16..22] == AWDL_BSSID {
            let src: [u8; 6] = mpdu[10..16].try_into().expect("6 bytes");
            if valid_unicast_mac(src) {
                a.guest_awdl_mac = src;
            }
        }
        let handle = a.handle;
        let is_data = ((mpdu[0] >> 2) & 3) == 2;
        let rt = radiotap_tx(mpdu);
        match self.ops.send_frame(handle, &rt) {
            Ok(()) => {
                if let Some(a) = self.active.as_mut() {
                    if is_data {
                        a.tx_data += 1;
                    } else {
                        a.tx_action += 1;
                    }
                }
                Ok(())
            }
            Err(e) => {
                if let Some(a) = self.active.as_mut() {
                    a.tx_errors += 1;
                }
                Err(e)
            }
        }
    }

    /// Transmit one guest AWDL MPDU and build an `OW_AWDL_TX_DONE` completion frame if `mpdu` is a unicast AWDL data
    /// frame (so `drivers/net/awdl/awdl_data.c`'s `in_flight` gate clears immediately instead of stalling for 1.2 s).
    pub fn tx_with_done(&mut self, hdr: &OwAwdlTx, mpdu: &[u8]) -> (Result<(), i32>, Option<Vec<u8>>) {
        let res = self.tx(hdr, mpdu);
        let done = awdl_data_token(mpdu).and_then(|token| {
            let msg = OwAwdlTxDone { token, outcome: tx_outcome(res), pad: 0, pad2: 0, tsf_us: self.last_tsf_us() };
            let bytes = msg.to_bytes();
            proto::frame(&self.guest_mac, &OW_ADDRESS, OW_AWDL_TX_DONE, &[&bytes])
        });
        (res, done)
    }

    /// Convert one received radiotap frame from Wonder into an `OW_AWDL_RX` Ethernet control frame for the guest,
    /// returning `None` for non-AWDL, malformed, bad-FCS, oversized, or self-echoed frames.
    pub fn filter_rx(&mut self, raw: &[u8]) -> Option<Vec<u8>> {
        let a = self.active.as_mut()?;
        let rx = radiotap_rx(raw)?;
        if rx.bad_fcs {
            a.rx_dropped += 1;
            return None;
        }
        if !matches!(rx.frame.kind, AwdlKind::Action | AwdlKind::Data) {
            return None;
        }
        if (a.vdev_mac != [0; 6] && rx.frame.source == a.vdev_mac)
            || (a.guest_awdl_mac != [0; 6] && rx.frame.source == a.guest_awdl_mac)
        {
            return None; // drop our own echoed transmissions
        }
        if rx.mpdu.len() > OW_AWDL_MAX_FRAME {
            a.rx_dropped += 1;
            return None;
        }
        if let Some(tsf) = rx.tsf_us {
            a.last_tsf_us = tsf;
        }
        let mut flags = 0u8;
        if rx.tsf_us.is_some() {
            flags |= OW_AWDL_RX_HAS_TSF;
        }
        if rx.rssi_dbm.is_some() {
            flags |= OW_AWDL_RX_HAS_RSSI;
        }
        if rx.frame.kind == AwdlKind::Data {
            flags |= OW_AWDL_RX_DATA;
        }
        let hdr = OwAwdlRx {
            tsf_us: rx.tsf_us.unwrap_or(0),
            freq_mhz: rx.freq_mhz.unwrap_or(a.freq_mhz),
            rssi_dbm: rx.rssi_dbm.unwrap_or(-60),
            flags,
            pad: 0,
        };
        let hdr_bytes = hdr.to_bytes();
        if rx.frame.kind == AwdlKind::Data {
            a.rx_data += 1;
            if rx.mpdu.len() >= 10 && (rx.mpdu[4] & 1) == 0 {
                a.rx_unicast_data += 1;
            }
        } else {
            a.rx_action += 1;
        }
        proto::frame(&self.guest_mac, &OW_ADDRESS, OW_AWDL_RX, &[&hdr_bytes, rx.mpdu])
    }

    /// Receive up to one frame from Wonder (`wait_ms = 0` for non-blocking drain) and filter it into `OW_AWDL_RX`.
    pub fn recv_once(&mut self, wait_ms: u32, buf: &mut [u8]) -> Result<Option<Vec<u8>>, i32> {
        let Some(handle) = self.rx_handle() else {
            return Ok(None);
        };
        match self.ops.receive(handle, buf, wait_ms) {
            Ok(0) => Ok(None),
            Ok(n) => Ok(self.filter_rx(&buf[..n])),
            Err(e) if e == -libc::EAGAIN || e == -libc::EINTR => Ok(None),
            Err(e) => Err(e),
        }
    }

    /// Idempotent teardown: closes `AF_PACKET`, brings `wonder0` down (closing `wondertap0`), and deletes it.
    pub fn disable(&mut self) -> OwAwdlState {
        if let Some(a) = self.active.take() {
            self.ops.close_frames(a.handle);
            if a.up {
                let _ = self.ops.set_up(&self.name, false);
            }
            let _ = self.ops.del_iface(a.ifindex);
            br_info!(
                "awdl: Wonder {} closed (tx act {} data {} err {}, rx act {} data {} unicast {} drop {}, retunes {} err {})",
                self.name,
                a.tx_action,
                a.tx_data,
                a.tx_errors,
                a.rx_action,
                a.rx_data,
                a.rx_unicast_data,
                a.rx_dropped,
                a.retunes,
                a.retune_errors
            );
        }
        OwAwdlState::default()
    }
}

impl<O: WonderOps> Drop for AwdlSession<O> {
    fn drop(&mut self) {
        let _ = self.disable();
    }
}

// ---- live asynchronous worker owned by Wlan -------------------------------------------------------------------------
enum Cmd {
    Probe,
    Guest(Vec<u8>),
    Quit,
}

/// Live Wonder 1.5 AWDL bridge worker for `Wlan`.
///
/// Sleeps on `poll([rx_fd, wake_fd], -1)` while Wonder is active (or `[wake_fd]` while idle): zero polling, instant
/// wakeup on both incoming 802.11 frames and guest `OW_AWDL_*` commands, and guaranteed teardown of `wonder0` /
/// `wondertap0` in [`AwdlBridge::close`].
type DeliverFn = Arc<dyn Fn(&[u8]) -> bool + Send + Sync>;

pub struct AwdlBridge {
    queue: Arc<Mutex<VecDeque<Cmd>>>,
    wake_tx: OwnedFd,
    worker: Mutex<Option<JoinHandle<()>>>,
}

impl AwdlBridge {
    pub fn spawn<O, F>(station: String, guest_mac: [u8; 6], deliver: DeliverFn, open_ops: F) -> Option<Self>
    where
        O: WonderOps + Send + 'static,
        F: FnOnce() -> Option<O> + Send + 'static,
    {
        let mut fds = [0 as RawFd; 2];
        // SAFETY: pipe2 writes two new file descriptors, owned below.
        if unsafe { libc::pipe2(fds.as_mut_ptr(), libc::O_CLOEXEC | libc::O_NONBLOCK) } != 0 {
            return None;
        }
        // SAFETY: two newly created fds.
        let (wake_rx, wake_tx) = unsafe { (OwnedFd::from_raw_fd(fds[0]), OwnedFd::from_raw_fd(fds[1])) };
        let queue = Arc::new(Mutex::new(VecDeque::new()));
        let q = queue.clone();
        let handle = std::thread::Builder::new()
            .name("oneios-awdl".into())
            .spawn(move || worker_loop(station, guest_mac, deliver, open_ops, q, wake_rx))
            .ok()?;
        Some(Self { queue, wake_tx, worker: Mutex::new(Some(handle)) })
    }

    fn kick(&self) {
        let b = [1u8];
        // SAFETY: writing one byte to our non-blocking wake pipe.
        let _ = unsafe { libc::write(self.wake_tx.as_raw_fd(), b.as_ptr().cast(), 1) };
    }

    fn push(&self, cmd: Cmd) {
        let mut q = lock(&self.queue);
        if matches!(cmd, Cmd::Quit) {
            q.clear();
            q.push_back(cmd);
        } else if q.len() < CMD_QUEUE_MAX {
            q.push_back(cmd);
        }
        drop(q);
        self.kick();
    }

    pub fn probe(&self) {
        self.push(Cmd::Probe);
    }

    pub fn guest_message(&self, frame: &[u8]) {
        self.push(Cmd::Guest(frame.to_vec()));
    }

    /// Stop the worker thread and synchronously tear down `wonder0` / `wondertap0`.
    pub fn close(&self) {
        self.push(Cmd::Quit);
        if let Some(h) = lock(&self.worker).take() {
            let _ = h.join();
        }
    }
}

impl Drop for AwdlBridge {
    fn drop(&mut self) {
        self.close();
    }
}

fn drain_pipe(fd: RawFd) {
    let mut tmp = [0u8; 64];
    loop {
        // SAFETY: non-blocking read from our wake pipe.
        let n = unsafe { libc::read(fd, tmp.as_mut_ptr().cast(), tmp.len()) };
        if n <= 0 {
            break;
        }
    }
}

fn send_state(deliver: &(dyn Fn(&[u8]) -> bool + Send + Sync), mac: &[u8; 6], st: &OwAwdlState) {
    let buf = st.to_bytes();
    if let Some(frame) = proto::frame(mac, &OW_ADDRESS, OW_AWDL_STATE, &[&buf]) {
        let _ = deliver(&frame);
    }
}

fn send_caps(deliver: &(dyn Fn(&[u8]) -> bool + Send + Sync), mac: &[u8; 6], caps: &OwAwdlCaps) {
    let buf = caps.to_bytes();
    if let Some(frame) = proto::frame(mac, &OW_ADDRESS, OW_AWDL_CAPS, &[&buf]) {
        let _ = deliver(&frame);
    }
}

fn worker_loop<O, F>(
    station: String,
    guest_mac: [u8; 6],
    deliver: DeliverFn,
    open_ops: F,
    queue: Arc<Mutex<VecDeque<Cmd>>>,
    wake_rx: OwnedFd,
) where
    O: WonderOps + Send + 'static,
    F: FnOnce() -> Option<O>,
{
    let mut session = open_ops().map(|ops| AwdlSession::new(ops, station, guest_mac));
    let mut rx_buf = vec![0u8; 8192];

    loop {
        // Drain all queued commands first so TX / channel / disable stay responsive.
        loop {
            let cmd = lock(&queue).pop_front();
            match cmd {
                None => break,
                Some(Cmd::Quit) => {
                    if let Some(s) = session.as_mut() {
                        let _ = s.disable();
                    }
                    return;
                }
                Some(Cmd::Probe) => {
                    let caps = session.as_mut().map_or_else(OwAwdlCaps::default, |s| s.probe());
                    send_caps(deliver.as_ref(), &guest_mac, &caps);
                }
                Some(Cmd::Guest(frame)) => {
                    let Some((msg_type, payload)) = parse_guest_control(&frame) else {
                        continue;
                    };
                    match msg_type {
                        OW_AWDL_ENABLE => {
                            let Some(en) = OwAwdlEnable::parse(payload) else {
                                continue;
                            };
                            let st = match session.as_mut() {
                                None => OwAwdlState { error: -libc::ENODEV, ..Default::default() },
                                Some(s) if en.enable != 0 => s.enable(&en),
                                Some(s) => s.disable(),
                            };
                            send_state(deliver.as_ref(), &guest_mac, &st);
                        }
                        OW_AWDL_CHANNEL => {
                            if let (Some(s), Some(ch)) = (session.as_mut(), OwAwdlChannel::parse(payload)) {
                                if let Err(e) = s.set_channel_with_dwell(ch.freq_mhz, ch.dwell_us) {
                                    s.log_tune_error("set_channel", ch.freq_mhz, e);
                                }
                            }
                        }
                        OW_AWDL_TX if payload.len() > OwAwdlTx::SIZE => {
                            if let (Some(s), Some(hdr)) =
                                (session.as_mut(), OwAwdlTx::parse(&payload[..OwAwdlTx::SIZE]))
                            {
                                let (_, done) = s.tx_with_done(&hdr, &payload[OwAwdlTx::SIZE..]);
                                if let Some(done_frame) = done {
                                    let _ = deliver(&done_frame);
                                }
                            }
                        }
                        _ => {}
                    }
                }
            }
        }

        // Wait until either a new command arrives or Wonder delivers a raw 802.11 frame.
        let rx_fd = session.as_ref().and_then(|s| s.rx_handle());
        let mut fds = [
            libc::pollfd { fd: wake_rx.as_raw_fd(), events: libc::POLLIN, revents: 0 },
            libc::pollfd { fd: rx_fd.unwrap_or(-1), events: libc::POLLIN, revents: 0 },
        ];
        let nfds: libc::nfds_t = if rx_fd.is_some() { 2 } else { 1 };
        // SAFETY: polling our own valid wake pipe and optional AF_PACKET fd.
        let rc = unsafe { libc::poll(fds.as_mut_ptr(), nfds, -1) };
        if rc < 0 {
            if last_errno() == -libc::EINTR {
                continue;
            }
            break;
        }
        if fds[0].revents & libc::POLLIN != 0 {
            drain_pipe(wake_rx.as_raw_fd());
        }
        if nfds == 2 && fds[1].revents & (libc::POLLIN | libc::POLLERR) != 0 {
            if let Some(s) = session.as_mut() {
                for _ in 0..32 {
                    match s.recv_once(0, &mut rx_buf) {
                        Ok(Some(frame)) => {
                            let _ = deliver(&frame);
                        }
                        Ok(None) => break,
                        Err(e) => {
                            br_error!("awdl: Wonder RX error ({}): disabling", strerror(e));
                            let mut st = s.disable();
                            st.error = e;
                            send_state(deliver.as_ref(), &guest_mac, &st);
                            break;
                        }
                    }
                }
            }
        }
        if let Some(s) = session.as_mut() {
            s.maybe_log_stats();
        }
    }
    if let Some(s) = session.as_mut() {
        let _ = s.disable();
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::wifi::p2p::{Caps, Iface, Radios, VendorCmd};
    use crate::wifi::station::Link;

    const T_STA: u32 = 2;
    const T_MON: u32 = 6;

    #[derive(Default)]
    struct MockWonder {
        has_wonder: bool,
        has_wonder16: bool,
        busy: bool,
        sta_freq: u32,
        reject_same_band_mcc_without_ch_hop: bool,
        ch_hop_enabled: bool,
        sched_fail: Option<i32>,
        mac_tsf_us: u64,
        last_dwell_tu: u32,
        pending_freq: u32,
        country: String,
        vdev_mac: [u8; 6],
        monitor_created: bool,
        monitor_up: bool,
        frames_open: bool,
        rx_queue: VecDeque<Vec<u8>>,
        tx_frames: Vec<Vec<u8>>,
        tx_fail: Option<i32>,
        freq_history: Vec<u32>,
        calls: Vec<String>,
    }

    impl MockWonder {
        fn with_wonder() -> Self {
            Self {
                has_wonder: true,
                sta_freq: 5180,
                country: "US".into(),
                vdev_mac: [0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee],
                ..Default::default()
            }
        }
    }

    impl WonderOps for MockWonder {
        fn radios(&mut self) -> Result<Radios, i32> {
            self.calls.push("radios".into());
            let mut r = Radios::default();
            r.wiphys.push(Caps { have_wiphy: true, wiphy: 0, name: "phy0".into(), ..Default::default() });
            r.ifaces.push(Iface {
                name: "wlan0".into(),
                ifindex: 10,
                wiphy: 0,
                iftype: T_STA,
                freq_mhz: self.sta_freq,
                mac: [0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc],
            });
            if self.has_wonder {
                let mut w = Caps { have_wiphy: true, wiphy: 1, name: "wonder".into(), ..Default::default() };
                for s in 1..=5 {
                    w.commands.push(VendorCmd { oui: OUI_GOOGLE, subcmd: s });
                }
                if self.has_wonder16 {
                    for s in [6, 7, 8, 9, 10, 11, 15] {
                        w.commands.push(VendorCmd { oui: OUI_GOOGLE, subcmd: s });
                    }
                }
                r.wiphys.push(w);
                if self.busy {
                    r.ifaces.push(Iface {
                        name: "wondertap0".into(),
                        ifindex: 51,
                        wiphy: 0,
                        iftype: T_MON,
                        freq_mhz: 5745,
                        mac: [0; 6],
                    });
                }
                if self.monitor_created {
                    r.ifaces.push(Iface {
                        name: WONDER_IFNAME.into(),
                        ifindex: 52,
                        wiphy: 1,
                        iftype: T_MON,
                        freq_mhz: 0,
                        mac: [0; 6],
                    });
                }
            }
            Ok(r)
        }

        fn country(&mut self, _wiphy: u32) -> Result<String, i32> {
            self.calls.push("country".into());
            Ok(self.country.clone())
        }

        fn new_monitor(&mut self, _wiphy: u32, name: &str) -> Result<u32, i32> {
            self.calls.push(format!("new_monitor:{name}"));
            self.monitor_created = true;
            Ok(52)
        }

        fn del_iface(&mut self, ifindex: u32) -> Result<(), i32> {
            self.calls.push(format!("del_iface:{ifindex}"));
            self.monitor_created = false;
            Ok(())
        }

        fn set_up(&mut self, name: &str, up: bool) -> Result<(), i32> {
            self.calls.push(format!("set_up:{name}:{up}"));
            if up && self.reject_same_band_mcc_without_ch_hop && !self.ch_hop_enabled {
                let same_band = (self.sta_freq >= 5000) == (self.pending_freq >= 5000);
                if self.sta_freq != 0 && self.pending_freq != self.sta_freq && same_band {
                    return Err(-libc::EINVAL);
                }
            }
            self.monitor_up = up;
            Ok(())
        }

        fn vendor(&mut self, _ifindex: u32, subcmd: u32, data: &[u8]) -> Result<Vec<u8>, i32> {
            self.calls.push(format!("vendor:{subcmd}"));
            if subcmd == 1 && data.len() >= 8 {
                let freq = u32::from_le_bytes([data[4], data[5], data[6], data[7]]);
                self.pending_freq = freq;
                self.freq_history.push(freq);
            }
            if subcmd == WONDER_CMD_SET_CHANNEL_SCHEDULE_REQ {
                if let Some(err) = self.sched_fail {
                    return Err(err);
                }
                for (k, v) in super::super::nl::attrs(data) {
                    if k == 3 && v.len() == 4 {
                        self.last_dwell_tu = u32::from_le_bytes([v[0], v[1], v[2], v[3]]);
                    } else if k == 5 {
                        if let Some((_, first)) = super::super::nl::attrs(v).next() {
                            if let Some((_, f)) =
                                super::super::nl::attrs(first).find(|(ek, ev)| *ek == 1 && ev.len() == 4)
                            {
                                let freq = u32::from_le_bytes([f[0], f[1], f[2], f[3]]);
                                self.pending_freq = freq;
                                self.freq_history.push(freq);
                            }
                        }
                    }
                }
                return Ok(Vec::new());
            }
            if subcmd == WONDER_CMD_GET_MAC_TSF {
                let mut reply = Vec::new();
                reply.extend_from_slice(&[8, 0, 1, 0]);
                reply.extend_from_slice(&(self.mac_tsf_us as u32).to_le_bytes());
                reply.extend_from_slice(&[12, 0, 2, 0]);
                reply.extend_from_slice(&1000u64.to_le_bytes());
                reply.extend_from_slice(&[12, 0, 3, 0]);
                reply.extend_from_slice(&1200u64.to_le_bytes());
                return Ok(reply);
            }
            if subcmd == 11 && data.len() >= 16 {
                // ATTR_FEATURE_ID (1, u32) = 0 (CH_HOPPING), ATTR_FEATURE_ENABLE (2, u8)
                let feat = u32::from_le_bytes([data[4], data[5], data[6], data[7]]);
                if feat == WONDER_FEATURE_CH_HOPPING {
                    self.ch_hop_enabled = data[12] != 0;
                }
            }
            if subcmd == 8 {
                // GET_CAP reply: max_frame=8000, amsdu=1, ampdu=0, ch_hop=1, tx_status=1, nss=2, ra=0
                return Ok(vec![
                    0x08, 0x00, 0x01, 0x00, 0x40, 0x1f, 0x00, 0x00, 0x05, 0x00, 0x02, 0x00, 0x01, 0x00, 0x00, 0x00,
                    0x05, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05, 0x00, 0x04, 0x00, 0x01, 0x00, 0x00, 0x00,
                    0x05, 0x00, 0x05, 0x00, 0x01, 0x00, 0x00, 0x00, 0x05, 0x00, 0x06, 0x00, 0x02, 0x00, 0x00, 0x00,
                    0x05, 0x00, 0x07, 0x00, 0x00, 0x00, 0x00, 0x00,
                ]);
            }
            if subcmd == 5 {
                let mut reply = vec![0x0a, 0x00, 0x01, 0x00];
                reply.extend_from_slice(&self.vdev_mac);
                reply.extend_from_slice(&[0, 0]);
                return Ok(reply);
            }
            Ok(Vec::new())
        }

        fn open_frames(&mut self, ifindex: u32) -> Result<i32, i32> {
            self.calls.push(format!("open_frames:{ifindex}"));
            self.frames_open = true;
            Ok(99)
        }

        fn receive(&mut self, _handle: i32, buffer: &mut [u8], _wait_ms: u32) -> Result<usize, i32> {
            let Some(pkt) = self.rx_queue.pop_front() else {
                return Ok(0);
            };
            let n = pkt.len().min(buffer.len());
            buffer[..n].copy_from_slice(&pkt[..n]);
            Ok(n)
        }

        fn send_frame(&mut self, _handle: i32, frame: &[u8]) -> Result<(), i32> {
            self.calls.push("send_frame".into());
            if let Some(err) = self.tx_fail {
                return Err(err);
            }
            self.tx_frames.push(frame.to_vec());
            Ok(())
        }

        fn close_frames(&mut self, handle: i32) {
            self.calls.push(format!("close_frames:{handle}"));
            self.frames_open = false;
        }

        fn link(&mut self, _ifname: &str) -> Result<Link, i32> {
            Ok(Link::default())
        }
        fn now_ms(&mut self) -> u64 {
            0
        }
        fn pause_ms(&mut self, _ms: u32) {}
    }

    fn make_radiotap_awdl(tsf: u64, freq: u16, rssi: i8, bad_fcs: bool, src: [u8; 6], data: bool) -> Vec<u8> {
        // Radiotap present: TSFT(0) | FLAGS(1) | CHANNEL(3) | DBM_ANTSIGNAL(5) = 0x2b
        // Layout: 8B hdr + 8B TSFT (@8) + 1B flags (@16) + 1B pad + 4B channel (@18) + 1B rssi (@22) + 1B pad = 24B
        let mut f = vec![0u8; 24];
        f[2] = 24;
        f[4..8].copy_from_slice(&0x0000_002bu32.to_le_bytes());
        f[8..16].copy_from_slice(&tsf.to_le_bytes());
        f[16] = if bad_fcs { 0x40 } else { 0x00 };
        f[18..20].copy_from_slice(&freq.to_le_bytes());
        f[22] = rssi as u8;
        if data {
            let mut mpdu = vec![0u8; 32];
            mpdu[0] = 0x08; // Data
            mpdu[10..16].copy_from_slice(&src);
            mpdu[16..22].copy_from_slice(&AWDL_BSSID);
            f.extend_from_slice(&mpdu);
        } else {
            let mut mpdu = vec![0u8; 40];
            mpdu[0] = 0xd0; // Action
            mpdu[4..10].copy_from_slice(&[0xff; 6]);
            mpdu[10..16].copy_from_slice(&src);
            mpdu[16..22].copy_from_slice(&AWDL_BSSID);
            mpdu[24] = 127; // vendor specific
            mpdu[25..28].copy_from_slice(&[0x00, 0x17, 0xf2]);
            mpdu[28] = 8; // AWDL
            mpdu[29] = 0x10;
            mpdu[30] = 0; // PSF
            f.extend_from_slice(&mpdu);
        }
        f
    }

    #[test]
    fn probe_reports_unavailable_without_wonder() {
        let mut s = AwdlSession::new(MockWonder::default(), "wlan0", [2; 6]);
        let caps = s.probe();
        assert_eq!(caps.capable, 0);
        assert_eq!(caps.channels_mask, 0);
    }

    #[test]
    fn busy_wonder_refuses_cleanly() {
        let mut mock = MockWonder::with_wonder();
        mock.busy = true;
        let mut s = AwdlSession::new(mock, "wlan0", [2; 6]);
        let st = s.enable(&OwAwdlEnable { enable: 1, freq_mhz: 5745, ..Default::default() });
        assert_eq!(st.running, 0);
        assert_eq!(st.error, -libc::EBUSY);
        assert!(!s.is_running());
    }

    #[test]
    fn full_lifecycle_tx_rx_channel_and_teardown() {
        let guest_mac = [0x02, 0x11, 0x22, 0x33, 0x44, 0x55];
        let mut s = AwdlSession::new(MockWonder::with_wonder(), "wlan0", guest_mac);

        let caps = s.probe();
        assert_eq!(caps.capable, 1);
        assert_eq!(caps.channels_mask, OW_AWDL_CH_6 | OW_AWDL_CH_44 | OW_AWDL_CH_149);
        assert_eq!(caps.max_frame as usize, OW_AWDL_MAX_FRAME);

        // Enable Wonder on ch 149 (5745 MHz)
        let st = s.enable(&OwAwdlEnable { enable: 1, freq_mhz: 5745, ..Default::default() });
        assert_eq!(st.running, 1);
        assert_eq!(st.error, 0);
        assert_eq!(st.freq_mhz, 5745);
        assert_eq!(st.mac, [0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee]);
        assert!(s.is_running());

        // Queue RX frames: bad FCS (drop), self-echo (drop), peer PSF (keep), peer Data (keep)
        let peer_mac = [0x02, 0x99, 0x88, 0x77, 0x66, 0x55];
        s.ops_mut().rx_queue.push_back(make_radiotap_awdl(100, 5745, -45, true, peer_mac, false));
        s.ops_mut().rx_queue.push_back(make_radiotap_awdl(200, 5745, -30, false, st.mac, false));
        s.ops_mut().rx_queue.push_back(make_radiotap_awdl(300, 5745, -52, false, peer_mac, false));
        s.ops_mut().rx_queue.push_back(make_radiotap_awdl(400, 5220, -48, false, peer_mac, true));

        let mut buf = [0u8; 2048];
        assert!(s.recv_once(0, &mut buf).unwrap().is_none()); // bad FCS dropped
        assert!(s.recv_once(0, &mut buf).unwrap().is_none()); // self-echo dropped

        let psf_frame = s.recv_once(0, &mut buf).unwrap().expect("PSF forwarded");
        let (msg_type, payload) = parse_guest_control(&psf_frame).expect("control frame");
        assert_eq!(msg_type, OW_AWDL_RX);
        let rx_hdr = OwAwdlRx::parse(&payload[..OwAwdlRx::SIZE]).unwrap();
        assert_eq!(rx_hdr.tsf_us, 300);
        assert_eq!(rx_hdr.freq_mhz, 5745);
        assert_eq!(rx_hdr.rssi_dbm, -52);
        assert_eq!(rx_hdr.flags, OW_AWDL_RX_HAS_TSF | OW_AWDL_RX_HAS_RSSI);
        assert_eq!(payload.len(), OwAwdlRx::SIZE + 40);

        let data_frame = s.recv_once(0, &mut buf).unwrap().expect("Data forwarded");
        let (_, payload) = parse_guest_control(&data_frame).unwrap();
        let rx_hdr = OwAwdlRx::parse(&payload[..OwAwdlRx::SIZE]).unwrap();
        assert_eq!(rx_hdr.tsf_us, 400);
        assert_eq!(rx_hdr.freq_mhz, 5220);
        assert_eq!(rx_hdr.flags, OW_AWDL_RX_HAS_TSF | OW_AWDL_RX_HAS_RSSI | OW_AWDL_RX_DATA);
        assert_eq!(payload.len(), OwAwdlRx::SIZE + 32);

        // TX on channel 44 (5220 MHz) retunes Wonder first and wraps in 8-byte radiotap header
        let mpdu = [0xd0u8; 40];
        s.tx(&OwAwdlTx { freq_mhz: 5220, flags: 1, stay_us: 16384 }, &mpdu).unwrap();
        assert_eq!(s.active_freq(), 5220);
        assert_eq!(s.ops().freq_history, vec![5745, 5220]);
        assert_eq!(s.ops().tx_frames.len(), 1);
        assert_eq!(&s.ops().tx_frames[0][..8], &[0, 0, 8, 0, 0, 0, 0, 0]);
        assert_eq!(&s.ops().tx_frames[0][8..], &mpdu);

        // Channel switch to ch 6 (2437 MHz)
        s.set_channel(2437).unwrap();
        assert_eq!(s.active_freq(), 2437);
        assert_eq!(s.ops().freq_history, vec![5745, 5220, 2437]);
        assert_eq!(s.set_channel(5180), Err(-libc::EINVAL)); // non-AWDL channel refused

        // Clean teardown closes AF_PACKET, brings wonder0 down, deletes wonder0
        let off = s.disable();
        assert_eq!(off.running, 0);
        assert!(!s.is_running());
        assert!(!s.ops().frames_open);
        assert!(!s.ops().monitor_up);
        assert!(!s.ops().monitor_created);
    }

    fn make_unicast_awdl_data(dst: [u8; 6], src: [u8; 6], token: u16, total_len: usize) -> Vec<u8> {
        let mut mpdu = vec![0u8; total_len];
        mpdu[0] = 0x08; // 802.11 Data
        mpdu[4..10].copy_from_slice(&dst);
        mpdu[10..16].copy_from_slice(&src);
        mpdu[16..22].copy_from_slice(&AWDL_BSSID);
        // Apple LLC/SNAP + AWDL data header (0x03 0x04 + le16 seq)
        mpdu[24..32].copy_from_slice(&[0xaa, 0xaa, 0x03, 0x00, 0x17, 0xf2, 0x08, 0x00]);
        mpdu[32] = 0x03;
        mpdu[33] = 0x04;
        mpdu[34..36].copy_from_slice(&token.to_le_bytes());
        mpdu
    }

    #[test]
    fn tx_done_jumbo_frames_and_guest_mac_echo_drop() {
        let guest_eth_mac = [0x02, 0x11, 0x22, 0x33, 0x44, 0x55];
        let guest_awdl_mac = [0x02, 0x66, 0x55, 0x44, 0x33, 0x22];
        let peer_mac = [0x02, 0x99, 0x88, 0x77, 0x66, 0x55];
        let mut s = AwdlSession::new(MockWonder::with_wonder(), "wlan0", guest_eth_mac);
        let st = s.enable(&OwAwdlEnable { enable: 1, freq_mhz: 5745, mac: guest_awdl_mac, pad: 0 });
        assert_eq!(st.running, 1);

        // Action frames and multicast data frames produce no OW_AWDL_TX_DONE.
        let mut action = [0u8; 48];
        action[0] = 0xd0;
        action[4..10].copy_from_slice(&[0xff; 6]);
        action[10..16].copy_from_slice(&guest_awdl_mac);
        action[16..22].copy_from_slice(&AWDL_BSSID);
        assert!(awdl_data_token(&action).is_none());
        let (rc, done) = s.tx_with_done(&OwAwdlTx { freq_mhz: 5745, flags: 1, stay_us: 0 }, &action);
        assert!(rc.is_ok() && done.is_none());
        let mcast = make_unicast_awdl_data([0x33, 0x33, 0, 0, 0, 0xfb], guest_awdl_mac, 7, 64);
        assert!(awdl_data_token(&mcast).is_none());

        // Receive one jumbo 1550 B AWDL data frame from peer -> establishes last_tsf_us and proves >1476 B RX works.
        let mut jumbo_rx = make_radiotap_awdl(987_654, 5745, -42, false, peer_mac, true);
        jumbo_rx.resize(24 + 1550, 0x5a);
        let mut buf = [0u8; 2048];
        s.ops_mut().rx_queue.push_back(jumbo_rx);
        let rx_frame = s.recv_once(0, &mut buf).unwrap().expect("jumbo 1550 B RX forwarded");
        let (kind, payload) = parse_guest_control(&rx_frame).unwrap();
        assert_eq!(kind, OW_AWDL_RX);
        assert_eq!(payload.len(), OwAwdlRx::SIZE + 1550);
        assert_eq!(s.last_tsf_us(), 987_654);

        // Self-echo with guest_awdl_mac (distinct from Wonder vdev_mac) is dropped!
        s.ops_mut().rx_queue.push_back(make_radiotap_awdl(999_000, 5745, -20, false, guest_awdl_mac, true));
        assert!(s.recv_once(0, &mut buf).unwrap().is_none());

        // Unicast jumbo 1600 B TX succeeds and emits OW_AWDL_TX_DONE(ACKED) carrying last_tsf_us.
        let ucast = make_unicast_awdl_data(peer_mac, guest_awdl_mac, 0x1234, OW_AWDL_MAX_FRAME);
        assert_eq!(awdl_data_token(&ucast), Some(0x1234));
        let (rc, done) = s.tx_with_done(&OwAwdlTx { freq_mhz: 5745, flags: 0, stay_us: 8192 }, &ucast);
        assert!(rc.is_ok());
        let done_frame = done.expect("unicast TX emits OW_AWDL_TX_DONE");
        let (dkind, dpayload) = parse_guest_control(&done_frame).unwrap();
        assert_eq!(dkind, OW_AWDL_TX_DONE);
        let parsed = OwAwdlTxDone::parse(dpayload).unwrap();
        assert_eq!((parsed.token, parsed.outcome, parsed.tsf_us), (0x1234, OW_AWDL_TX_ACKED, 987_654));

        // Backpressure (-EAGAIN) maps to OW_AWDL_TX_EXPIRED (clean requeue in awdl_data.c).
        s.ops_mut().tx_fail = Some(-libc::EAGAIN);
        let (rc, done) = s.tx_with_done(&OwAwdlTx { freq_mhz: 5745, flags: 0, stay_us: 8192 }, &ucast);
        assert_eq!(rc, Err(-libc::EAGAIN));
        let done = done.unwrap();
        let (_, dp) = parse_guest_control(&done).unwrap();
        assert_eq!(OwAwdlTxDone::parse(dp).unwrap().outcome, OW_AWDL_TX_EXPIRED);

        // Hard error (-EIO) maps to OW_AWDL_TX_FAILED.
        s.ops_mut().tx_fail = Some(-libc::EIO);
        let (rc, done) = s.tx_with_done(&OwAwdlTx { freq_mhz: 5745, flags: 0, stay_us: 8192 }, &ucast);
        assert_eq!(rc, Err(-libc::EIO));
        let done = done.unwrap();
        let (_, dp) = parse_guest_control(&done).unwrap();
        assert_eq!(OwAwdlTxDone::parse(dp).unwrap().outcome, OW_AWDL_TX_FAILED);

        // Oversized (>1600 B) MPDU is rejected with -EMSGSIZE and emits OW_AWDL_TX_FAILED.
        s.ops_mut().tx_fail = None;
        let oversized = make_unicast_awdl_data(peer_mac, guest_awdl_mac, 0x5678, OW_AWDL_MAX_FRAME + 1);
        let (rc, done) = s.tx_with_done(&OwAwdlTx { freq_mhz: 5745, flags: 0, stay_us: 0 }, &oversized);
        assert_eq!(rc, Err(-libc::EMSGSIZE));
        let done = done.unwrap();
        let (_, dp) = parse_guest_control(&done).unwrap();
        let parsed = OwAwdlTxDone::parse(dp).unwrap();
        assert_eq!((parsed.token, parsed.outcome), (0x5678, OW_AWDL_TX_FAILED));
    }

    #[test]
    fn wonder16_enables_ch_hopping_for_sta_mcc() {
        // Reproduces Galaxy S24 Ultra One UI 8 (`qca_cld3_kiwi_v2.ko` + `wonder.ko` 1.6.4):
        // wlan0 on 5220 MHz + Wonder on 5745 MHz fails with -EINVAL unless SET_FEATURES(CH_HOPPING=1) is sent before IFF_UP.
        let mut mock = MockWonder::with_wonder();
        mock.has_wonder16 = true;
        mock.sta_freq = 5220;
        mock.reject_same_band_mcc_without_ch_hop = true;
        mock.country = "IN".into();

        let mut s = AwdlSession::new(mock, "wlan0", [2; 6]);
        let st = s.enable(&OwAwdlEnable { enable: 1, freq_mhz: 5745, ..Default::default() });
        assert_eq!(st.running, 1);
        assert_eq!(st.error, 0);
        assert_eq!(st.freq_mhz, 5745);
        assert!(s.ops().ch_hop_enabled);
        assert_eq!(s.ops().freq_history, vec![5745]);
        assert!(s.ops().calls.iter().any(|c| c == "vendor:11"));
    }

    #[test]
    fn wonder15_mcc_einval_falls_back_to_scc_then_dbs() {
        // Without SET_FEATURES (Wonder 1.5), same-band STA MCC on 5745 MHz returns -EINVAL.
        // When wlan0 is on AWDL social channel 5220 MHz, fallback picks 5220 MHz (SCC) first.
        let mut mock = MockWonder::with_wonder();
        mock.sta_freq = 5220;
        mock.reject_same_band_mcc_without_ch_hop = true;
        let mut s = AwdlSession::new(mock, "wlan0", [2; 6]);
        let st = s.enable(&OwAwdlEnable { enable: 1, freq_mhz: 5745, ..Default::default() });
        assert_eq!(st.running, 1);
        assert_eq!(st.error, 0);
        assert_eq!(st.freq_mhz, 5220);
        assert_eq!(s.ops().freq_history, vec![5745, 5220]);

        // When wlan0 is on a non-AWDL 5 GHz channel (5180 MHz), fallback picks 2437 MHz (cross-band DBS).
        let mut mock2 = MockWonder::with_wonder();
        mock2.sta_freq = 5180;
        mock2.reject_same_band_mcc_without_ch_hop = true;
        let mut s2 = AwdlSession::new(mock2, "wlan0", [2; 6]);
        let st2 = s2.enable(&OwAwdlEnable { enable: 1, freq_mhz: 5745, ..Default::default() });
        assert_eq!(st2.running, 1);
        assert_eq!(st2.error, 0);
        assert_eq!(st2.freq_mhz, 2437);
        assert_eq!(s2.ops().freq_history, vec![5745, 2437]);
    }

    #[test]
    fn stats_split_action_data_and_unicast_rx() {
        let guest_eth_mac = [0x02, 0x11, 0x22, 0x33, 0x44, 0x55];
        let guest_awdl_mac = [0x02, 0x66, 0x55, 0x44, 0x33, 0x22];
        let peer_mac = [0x02, 0x99, 0x88, 0x77, 0x66, 0x55];
        let mut s = AwdlSession::new(MockWonder::with_wonder(), "wlan0", guest_eth_mac);
        let st = s.enable(&OwAwdlEnable { enable: 1, freq_mhz: 5745, mac: guest_awdl_mac, pad: 0 });
        assert_eq!(st.running, 1);

        // TX 1 action + 1 data.
        let mut action = [0u8; 48];
        action[0] = 0xd0;
        action[4..10].copy_from_slice(&[0xff; 6]);
        action[10..16].copy_from_slice(&guest_awdl_mac);
        action[16..22].copy_from_slice(&AWDL_BSSID);
        assert!(s.tx(&OwAwdlTx { freq_mhz: 5745, flags: 1, stay_us: 0 }, &action).is_ok());
        let data = make_unicast_awdl_data(peer_mac, guest_awdl_mac, 1, 64);
        assert!(s.tx(&OwAwdlTx { freq_mhz: 5745, flags: 0, stay_us: 0 }, &data).is_ok());

        // RX 1 action + 1 multicast data + 1 unicast data.
        let mut buf = [0u8; 256];
        s.ops_mut().rx_queue.push_back(make_radiotap_awdl(1000, 5745, -50, false, peer_mac, false));
        let mut mcast_rx = make_radiotap_awdl(2000, 5745, -50, false, peer_mac, true);
        mcast_rx[24 + 4..24 + 10].copy_from_slice(&[0x33, 0x33, 0x00, 0x00, 0x00, 0xfb]);
        s.ops_mut().rx_queue.push_back(mcast_rx);
        let mut ucast_rx = make_radiotap_awdl(3000, 5745, -50, false, peer_mac, true);
        ucast_rx[24 + 4..24 + 10].copy_from_slice(&st.mac);
        s.ops_mut().rx_queue.push_back(ucast_rx);

        for _ in 0..3 {
            assert!(s.recv_once(0, &mut buf).unwrap().is_some());
        }
        let a = s.active.as_ref().unwrap();
        assert_eq!((a.tx_action, a.tx_data), (1, 1));
        assert_eq!((a.rx_action, a.rx_data, a.rx_unicast_data), (1, 2, 1));
    }

    #[test]
    fn wonder16_uses_channel_schedule_and_mac_tsf() {
        let mut mock = MockWonder::with_wonder();
        mock.has_wonder16 = true;
        mock.mac_tsf_us = 0x00ab_cdef;

        let mut s = AwdlSession::new(mock, "wlan0", [2; 6]);
        let st = s.enable(&OwAwdlEnable { enable: 1, freq_mhz: 5745, ..Default::default() });
        assert_eq!(st.running, 1);
        assert_eq!(st.tsf_us, 0x00ab_cdef);
        assert_eq!(s.last_tsf_us(), 0x00ab_cdef);
        assert!(s.ops().calls.iter().any(|c| c == "vendor:7"));

        // With Wonder 1.6+ ch_hopping enabled, retune uses SET_CHANNEL_SCHEDULE_REQ (vendor:6) with dwell TUs.
        s.set_channel_with_dwell(5220, 65_536).unwrap();
        assert_eq!(s.active_freq(), 5220);
        assert_eq!(s.ops().last_dwell_tu, 64);
        assert!(s.ops().calls.iter().any(|c| c == "vendor:6"));
        assert_eq!(s.ops().freq_history, vec![5745, 5220]);

        // GET_MAC_TSF refreshes last_tsf_us on demand.
        s.ops_mut().mac_tsf_us = 0x0100_0042;
        let queried = s.query_mac_tsf().expect("GET_MAC_TSF");
        assert_eq!(queried.mac_tsf_us, 0x0100_0042);
        assert_eq!(s.last_tsf_us(), 0x0100_0042);

        // If SET_CHANNEL_SCHEDULE_REQ is unsupported (-EOPNOTSUPP), falls back cleanly to SET_FREQUENCY (vendor:1)
        // and remembers not to retry subcmd 6 on subsequent retunes.
        s.ops_mut().sched_fail = Some(-libc::EOPNOTSUPP);
        let calls_before = s.ops().calls.len();
        s.set_channel_with_dwell(2437, 32_768).unwrap();
        assert_eq!(s.active_freq(), 2437);
        assert_eq!(s.ops().freq_history, vec![5745, 5220, 2437]);
        assert_eq!(s.ops().calls[calls_before..], ["vendor:6", "vendor:1"]);

        let calls_before = s.ops().calls.len();
        s.set_channel_with_dwell(5745, 32_768).unwrap();
        assert_eq!(s.ops().calls[calls_before..], ["vendor:1"]);
    }
}
