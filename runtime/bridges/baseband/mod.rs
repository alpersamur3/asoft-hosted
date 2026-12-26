// SPDX-License-Identifier: MIT
//! Building blocks for the experimental rooted Samsung baseband bridge.

#[cfg(any(target_os = "android", target_os = "linux"))]
pub mod backend;
#[cfg(not(any(target_os = "android", target_os = "linux")))]
#[path = "unsupported.rs"]
pub mod backend;
pub mod call_audio;
#[cfg(any(target_os = "android", target_os = "linux"))]
pub mod euicc;

use crate::proto::*;

pub type Callback = Box<dyn Fn(u64, u16, &[u8]) + Send + Sync>;
const PREFIX: usize = ObBbIf::SIZE;
const MAX_PAYLOAD: usize = OB_MAX_PAYLOAD as usize;

/// Only the validated operating channels reach a transport. Firmware, DIAG and raw AT
/// interfaces are not forwarded by OneiOS. IP payload parsing is deliberately separate
/// from modem control; an IP packet cannot be interpreted as a QMUX request.
#[derive(Debug, PartialEq, Eq)]
pub enum Request<'a> {
    LinkState,
    Open(u32),
    Close(u32),
    Qmux { interface: u32, bytes: &'a [u8] },
    Packet { unit: u32, ip: &'a [u8] },
}

impl<'a> Request<'a> {
    pub fn parse(kind: u16, payload: &'a [u8]) -> Option<Self> {
        if kind == OB_BB_QUERY && payload.is_empty() {
            return Some(Self::LinkState);
        }
        if payload.len() > MAX_PAYLOAD {
            return None;
        }
        let (header, bytes) = payload.split_at_checked(PREFIX)?;
        let n = ObBbIf::read_from(header).iface;
        let qmux = matches!(n, OB_BB_IF_QMUX1 | OB_BB_IF_QMUX2);
        Some(match kind {
            // CommCenter opens additional interfaces; a session can acknowledge those locally,
            // without handing the requests to a real modem. They are not live transports here.
            OB_BB_OPEN if qmux && bytes.is_empty() => Self::Open(n),
            OB_BB_CLOSE if qmux && bytes.is_empty() => Self::Close(n),
            OB_BB_DATA if qmux && !bytes.is_empty() => Self::Qmux { interface: n, bytes },
            OB_BB_PACKET if n < OB_BB_DATA_UNITS && valid_ip(bytes) => Self::Packet { unit: n, ip: bytes },
            _ => return None,
        })
    }
}

fn valid_ip(ip: &[u8]) -> bool {
    match ip.first().map(|&first| first >> 4) {
        Some(4) if ip.len() >= 20 => {
            let ihl = usize::from(ip[0] & 15) * 4;
            ihl >= 20 && ihl <= ip.len() && usize::from(u16::from_be_bytes([ip[2], ip[3]])) == ip.len()
        }
        Some(6) if ip.len() >= 40 => 40 + usize::from(u16::from_be_bytes([ip[4], ip[5]])) == ip.len(),
        _ => false,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn only_operating_channels_can_reach_qmux() {
        for n in 0..=22 {
            let mut p = ObBbIf { iface: n }.to_bytes();
            let expected = match n {
                OB_BB_IF_QMUX1 | OB_BB_IF_QMUX2 => Some(Request::Open(n)),
                _ => None,
            };
            assert_eq!(Request::parse(OB_BB_OPEN, &p), expected);
            p.push(1);
            assert_eq!(Request::parse(OB_BB_OPEN, &p), None);
            assert_eq!(Request::parse(OB_BB_DATA, &p), expected.map(|_| Request::Qmux { interface: n, bytes: &[1] }));
        }
        assert_eq!(Request::parse(OB_BB_QUERY, &[]), Some(Request::LinkState));
        assert_eq!(Request::parse(OB_BB_QUERY, &[0]), None);
        assert_eq!(Request::parse(OB_BB_OPEN, &[4, 0, 0]), None);
        assert_eq!(Request::parse(OB_BB_STATE, &[]), None);
    }

    #[test]
    fn ip_length_and_unit_are_bounded_separately_from_qmux() {
        for (version, len) in [(4, 20), (6, 40)] {
            let mut ip = vec![0; len];
            ip[0] = (version << 4) | if version == 4 { 5 } else { 0 };
            if version == 4 {
                ip[3] = 20;
            }
            let mut payload = ObBbPacket { unit: 0 }.to_bytes();
            payload.extend_from_slice(&ip);
            assert_eq!(Request::parse(OB_BB_PACKET, &payload), Some(Request::Packet { unit: 0, ip: &ip }));
            assert_eq!(Request::parse(OB_BB_PACKET, &payload[..payload.len() - 1]), None);
            payload[0] = u8::try_from(OB_BB_DATA_UNITS).unwrap();
            assert_eq!(Request::parse(OB_BB_PACKET, &payload), None);
        }
        let mut large = vec![1; MAX_PAYLOAD + 1];
        large[..PREFIX].copy_from_slice(&OB_BB_IF_QMUX1.to_le_bytes());
        assert_eq!(Request::parse(OB_BB_DATA, &large), None);
    }
}
