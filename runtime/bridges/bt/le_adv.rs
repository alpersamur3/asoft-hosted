// SPDX-License-Identifier: MIT
//! LE extended advertising random-address ordering fix for strict Bluetooth 5.x controllers (WCN785x).
//!
//! iOS 27 `bluetoothd` configures BLE advertising sets in Broadcom order: during stack init
//! (`_refreshLeAddressHelper`), it sends `LE Set Advertising Set Random Address` (`0x2035`) for
//! handle 0 *before* `LE Set Extended Advertising Parameters` (`0x2036`) has created that set,
//! caches the address in `gLastSetAdvAddr[0]`, and ignores `0x2035`'s HCI status. On a strict
//! Bluetooth 5.3 controller like the S24 Ultra's Qualcomm WCN785x, `0x2035` before `0x2036` fails
//! with `0x42` (Unknown Advertising Identifier, Core Spec Vol 4 Part E 7.8.52). When `sharingd`
//! subsequently starts advertising, `bluetoothd` creates handle 0 via `0x2036` (`Own_Address_Type=1`),
//! skips `0x2035` because `gLastSetAdvAddr[0]` already matches, and calls `LE Set Extended
//! Advertising Enable` (`0x2039`), which WCN785x rejects with `0x12` (Invalid HCI Command Parameters,
//! Core Spec 7.8.56) -> `STATUS 718` in an 18 Hz infinite loop until the ~16-minute private address
//! rotation timer fires and re-sends `0x2035`.
//!
//! This shim remembers the last `0x2035` random address per advertising handle and tracks whether
//! the controller actually accepted it (`status == 0x00`). Whenever `0x2036` (or `0x207f` v2)
//! succeeds for a handle whose cached random address has not been accepted by the controller, the
//! bridge replays `0x2035` immediately (before the guest's next command) and swallows the replayed
//! Command Complete. As a second guard, if `0x2039` enables a random-address set whose cached
//! address still has not been applied, `0x2035` is prepended directly ahead of `0x2039`.
//!
//! Packets are HCI packets without the H4 indicator; the caller holds a lock around each call.

use super::le_scan::{EventStep, Verdict};
use std::collections::{HashMap, VecDeque};
use xh_core::bytes::le;

const OP_HCI_RESET: u16 = 0x0c03;
const OP_LE_SET_ADV_SET_RANDOM_ADDR: u16 = 0x2035;
const OP_LE_SET_EXT_ADV_PARAMS: u16 = 0x2036;
const OP_LE_SET_EXT_ADV_ENABLE: u16 = 0x2039;
const OP_LE_REMOVE_ADV_SET: u16 = 0x203c;
const OP_LE_CLEAR_ADV_SETS: u16 = 0x203d;
const OP_LE_SET_EXT_ADV_PARAMS_V2: u16 = 0x207f;

#[derive(Clone, Copy, Debug, Default)]
struct AdvSet {
    random_addr: Option<[u8; 6]>,
    addr_applied: bool,
    own_addr_type: u8,
}

#[derive(Clone, Debug, Default)]
pub struct LeAdv {
    sets: HashMap<u8, AdvSet>,
    /// FIFO of in-flight 0x2035 commands: `(handle, is_bridge_replay)`.
    pending_2035: VecDeque<(u8, bool)>,
    /// FIFO of in-flight 0x2036 / 0x207f commands: `handle`.
    pending_params: VecDeque<u8>,
    /// How many times a deferred 0x2035 was replayed to the controller.
    pub replayed: u32,
}

fn build_2035(handle: u8, addr: [u8; 6]) -> Vec<u8> {
    let mut cmd = Vec::with_capacity(10);
    cmd.extend_from_slice(&[0x35, 0x20, 7, handle]);
    cmd.extend_from_slice(&addr);
    cmd
}

/// Command Complete (0x0e) or Command Status (0x0f) for `op`: its status byte.
fn answer_status(e: &[u8], op: u16) -> Option<u8> {
    let n = e.len();
    if n >= 6 && e[0] == 0x0e && e[1] as usize + 2 == n && le::u16(e, 3) == op {
        return Some(e[5]);
    }
    if n >= 6 && e[0] == 0x0f && e[1] as usize + 2 == n && le::u16(e, 4) == op {
        return Some(e[2]);
    }
    None
}

impl LeAdv {
    pub fn reset(&mut self) {
        self.sets.clear();
        self.pending_2035.clear();
        self.pending_params.clear();
    }

    fn has_in_flight_2035(&self, handle: u8) -> bool {
        self.pending_2035.iter().any(|&(h, _)| h == handle)
    }

    /// A command from the guest. Some: send these commands in order instead; None: send as-is.
    pub fn command(&mut self, c: &[u8]) -> Option<Vec<Vec<u8>>> {
        if c.len() < 3 {
            return None;
        }
        match le::u16(c, 0) {
            OP_HCI_RESET => {
                self.reset();
                None
            }
            OP_LE_CLEAR_ADV_SETS => {
                // Keep cached random_addr in case bluetoothd skips 0x2035 on re-create,
                // but mark every set unapplied on the controller.
                for s in self.sets.values_mut() {
                    s.addr_applied = false;
                }
                None
            }
            OP_LE_REMOVE_ADV_SET if c.len() == 4 && c[2] == 1 => {
                if let Some(s) = self.sets.get_mut(&c[3]) {
                    s.addr_applied = false;
                }
                None
            }
            OP_LE_SET_ADV_SET_RANDOM_ADDR if c.len() == 10 && c[2] == 7 => {
                let handle = c[3];
                let addr: [u8; 6] = c[4..10].try_into().expect("6 bytes");
                let entry = self.sets.entry(handle).or_default();
                entry.random_addr = Some(addr);
                entry.addr_applied = false;
                self.pending_2035.push_back((handle, false));
                None
            }
            OP_LE_SET_EXT_ADV_PARAMS if c.len() >= 28 && c[2] >= 25 => {
                let handle = c[3];
                let own_addr_type = c[13]; // param offset 10: Own_Address_Type
                let entry = self.sets.entry(handle).or_default();
                entry.own_addr_type = own_addr_type;
                self.pending_params.push_back(handle);
                None
            }
            OP_LE_SET_EXT_ADV_PARAMS_V2 if c.len() >= 30 && c[2] >= 27 => {
                let handle = c[3];
                let own_addr_type = c[13]; // param offset 10: Own_Address_Type
                let entry = self.sets.entry(handle).or_default();
                entry.own_addr_type = own_addr_type;
                self.pending_params.push_back(handle);
                None
            }
            OP_LE_SET_EXT_ADV_ENABLE if c.len() >= 5 && c[2] >= 2 => {
                let enable = c[3];
                let num_sets = c[4] as usize;
                if enable != 1 || num_sets == 0 || c.len() < 5 + num_sets * 4 {
                    return None;
                }
                let mut prepended = Vec::new();
                for i in 0..num_sets {
                    let handle = c[5 + i * 4];
                    if self.has_in_flight_2035(handle) {
                        continue;
                    }
                    let need = self.sets.get(&handle).and_then(|s| {
                        ((s.own_addr_type == 1 || s.own_addr_type == 3) && !s.addr_applied)
                            .then_some(s.random_addr)
                            .flatten()
                    });
                    if let Some(addr) = need {
                        prepended.push(build_2035(handle, addr));
                        self.pending_2035.push_back((handle, true));
                        self.replayed += 1;
                    }
                }
                if prepended.is_empty() {
                    None
                } else {
                    prepended.push(c.to_vec());
                    Some(prepended)
                }
            }
            _ => None,
        }
    }

    /// An event from the controller.
    pub fn event(&mut self, e: &[u8]) -> EventStep {
        let n = e.len();
        if n < 6 {
            return EventStep { to_controller: Vec::new(), verdict: Verdict::Pass, to_guest: Vec::new() };
        }
        if let Some(status) = answer_status(e, OP_LE_SET_ADV_SET_RANDOM_ADDR) {
            if let Some((handle, is_replay)) = self.pending_2035.pop_front() {
                if let Some(s) = self.sets.get_mut(&handle) {
                    s.addr_applied = status == 0x00;
                }
                if is_replay {
                    return EventStep { to_controller: Vec::new(), verdict: Verdict::Drop, to_guest: Vec::new() };
                }
            }
            return EventStep { to_controller: Vec::new(), verdict: Verdict::Pass, to_guest: Vec::new() };
        }
        let params_status =
            answer_status(e, OP_LE_SET_EXT_ADV_PARAMS).or_else(|| answer_status(e, OP_LE_SET_EXT_ADV_PARAMS_V2));
        if let Some(status) = params_status {
            if let Some(handle) = self.pending_params.pop_front() {
                if status == 0x00 && !self.has_in_flight_2035(handle) {
                    let replay = self.sets.get(&handle).and_then(|s| {
                        ((s.own_addr_type == 1 || s.own_addr_type == 3) && !s.addr_applied)
                            .then_some(s.random_addr)
                            .flatten()
                    });
                    if let Some(addr) = replay {
                        let cmd = build_2035(handle, addr);
                        self.pending_2035.push_back((handle, true));
                        self.replayed += 1;
                        return EventStep { to_controller: vec![cmd], verdict: Verdict::Pass, to_guest: Vec::new() };
                    }
                }
            }
        }
        EventStep { to_controller: Vec::new(), verdict: Verdict::Pass, to_guest: Vec::new() }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn cmd_2035(handle: u8, addr: [u8; 6]) -> Vec<u8> {
        build_2035(handle, addr)
    }

    fn cmd_2036(handle: u8, own_addr_type: u8) -> Vec<u8> {
        let mut c = vec![0x36, 0x20, 25];
        c.push(handle); // 0: handle
        c.extend_from_slice(&[0x13, 0x00]); // 1..2: legacy ADV_IND
        c.extend_from_slice(&[0xb0, 0x01, 0x00]); // 3..5: min interval 432
        c.extend_from_slice(&[0xb0, 0x01, 0x00]); // 6..8: max interval 432
        c.push(0x07); // 9: channel map
        c.push(own_addr_type); // 10: Own_Address_Type
        c.push(0x00); // 11: Peer_Address_Type
        c.extend_from_slice(&[0; 6]); // 12..17: Peer_Address
        c.push(0x00); // 18: filter policy
        c.push(0x7f); // 19: tx power
        c.push(0x01); // 20: primary PHY 1M
        c.push(0x00); // 21: secondary max skip
        c.push(0x02); // 22: secondary PHY 2M
        c.push(0x00); // 23: SID
        c.push(0x00); // 24: scan req notif
        c
    }

    fn cmd_2039_enable(handle: u8) -> Vec<u8> {
        vec![0x39, 0x20, 6, 1, 1, handle, 0, 0, 0]
    }

    fn cc(op: u16, status: u8) -> Vec<u8> {
        let [lo, hi] = op.to_le_bytes();
        vec![0x0e, 4, 1, lo, hi, status]
    }

    fn cc_2036(status: u8, tx_power: u8) -> Vec<u8> {
        vec![0x0e, 5, 1, 0x36, 0x20, status, tx_power]
    }

    #[test]
    fn replays_2035_after_2036_when_early_2035_failed_0x42() {
        let mut adv = LeAdv::default();
        let rpa = [0xd5, 0x3d, 0x61, 0x9e, 0xdf, 0x66];

        // 1. bluetoothd sends 0x2035 during init before 0x2036; WCN785x replies 0x42 (Unknown Adv ID).
        assert!(adv.command(&cmd_2035(0, rpa)).is_none());
        let step = adv.event(&cc(OP_LE_SET_ADV_SET_RANDOM_ADDR, 0x42));
        assert_eq!(step.verdict, Verdict::Pass);
        assert!(step.to_controller.is_empty());

        // 2. Later sharingd starts advertising: bluetoothd sends 0x2036 (Own_Address_Type=1).
        assert!(adv.command(&cmd_2036(0, 1)).is_none());
        let step = adv.event(&cc_2036(0x00, 20));
        // 0x2036 CC passes to guest AND bridge immediately replays 0x2035 to controller.
        assert_eq!(step.verdict, Verdict::Pass);
        assert_eq!(step.to_controller, vec![cmd_2035(0, rpa)]);
        assert_eq!(adv.replayed, 1);

        // 3. Controller accepts the replayed 0x2035 -> swallowed (guest didn't send it).
        let step = adv.event(&cc(OP_LE_SET_ADV_SET_RANDOM_ADDR, 0x00));
        assert_eq!(step.verdict, Verdict::Drop);

        // 4. bluetoothd now sends 0x2039 -> passes straight through with no extra 0x2035.
        assert!(adv.command(&cmd_2039_enable(0)).is_none());
    }

    #[test]
    fn no_replay_when_2035_already_succeeded() {
        let mut adv = LeAdv::default();
        let rpa = [0xc4, 0x37, 0x6c, 0x2e, 0x1c, 0x7c];

        // Normal order: 0x2036 then 0x2035 (succeeds) then 0x2039.
        assert!(adv.command(&cmd_2036(0, 1)).is_none());
        let step = adv.event(&cc_2036(0x00, 20));
        assert!(step.to_controller.is_empty());

        assert!(adv.command(&cmd_2035(0, rpa)).is_none());
        let step = adv.event(&cc(OP_LE_SET_ADV_SET_RANDOM_ADDR, 0x00));
        assert_eq!(step.verdict, Verdict::Pass);

        assert!(adv.command(&cmd_2039_enable(0)).is_none());
        assert_eq!(adv.replayed, 0);
    }

    #[test]
    fn prepends_2035_before_2039_if_replayed_2035_still_unapplied() {
        let mut adv = LeAdv::default();
        let rpa = [0xd5, 0x3d, 0x61, 0x9e, 0xdf, 0x66];

        // Early 0x2035 failed, 0x2036 succeeded -> replay 0x2035, suppose replay failed once (0x0c).
        assert!(adv.command(&cmd_2035(0, rpa)).is_none());
        adv.event(&cc(OP_LE_SET_ADV_SET_RANDOM_ADDR, 0x42));
        assert!(adv.command(&cmd_2036(0, 1)).is_none());
        let step = adv.event(&cc_2036(0x00, 20));
        assert_eq!(step.to_controller.len(), 1);
        let step = adv.event(&cc(OP_LE_SET_ADV_SET_RANDOM_ADDR, 0x0c));
        assert_eq!(step.verdict, Verdict::Drop);

        // When bluetoothd calls 0x2039 enable, bridge prepends 0x2035 right before 0x2039.
        let out = adv.command(&cmd_2039_enable(0)).expect("should prepend 0x2035");
        assert_eq!(out, vec![cmd_2035(0, rpa), cmd_2039_enable(0)]);
        assert_eq!(adv.replayed, 2);
    }

    #[test]
    fn public_own_address_does_not_replay_2035() {
        let mut adv = LeAdv::default();
        let rpa = [0xd5, 0x3d, 0x61, 0x9e, 0xdf, 0x66];
        assert!(adv.command(&cmd_2035(0, rpa)).is_none());
        adv.event(&cc(OP_LE_SET_ADV_SET_RANDOM_ADDR, 0x42));
        assert!(adv.command(&cmd_2036(0, 0)).is_none()); // Own_Address_Type = 0 (Public)
        let step = adv.event(&cc_2036(0x00, 20));
        assert!(step.to_controller.is_empty());
        assert_eq!(adv.replayed, 0);
    }

    #[test]
    fn reset_clears_state() {
        let mut adv = LeAdv::default();
        let rpa = [0xd5, 0x3d, 0x61, 0x9e, 0xdf, 0x66];
        adv.command(&cmd_2035(0, rpa));
        adv.event(&cc(OP_LE_SET_ADV_SET_RANDOM_ADDR, 0x42));
        adv.command(&[0x03, 0x0c, 0x00]); // HCI Reset
        adv.command(&cmd_2036(0, 1));
        let step = adv.event(&cc_2036(0x00, 20));
        assert!(step.to_controller.is_empty());
        assert_eq!(adv.replayed, 0);
    }
}
