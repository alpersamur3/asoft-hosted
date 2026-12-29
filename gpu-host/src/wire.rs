// SPDX-License-Identifier: LGPL-3.0-or-later
//! The wire between the engine (xnuhost) and asoft-gpu-host: a SOCK_SEQPACKET socket, one message per
//! packet. This is our own and is NOT iDroid's gpu_link.h (GPL-3; nothing of it is used). Version 1
//! (G1): the handshake, the guest's MMIO to the reims device (`MmioRead` / `MmioWrite`) and the
//! device's interrupts (`Irq`). The exact numbers are in G1-CONTRACT.md, "Wire, final".
//!
//! A message is a 16-byte header, little-endian, and a payload of `len` bytes:
//!
//! ```text
//!   u32 magic    0x57475341 ("ASGW" in memory)
//!   u16 version  WIRE_VERSION
//!   u16 op       Op
//!   u32 len      payload bytes, at most MAX_PAYLOAD
//!   i32 status   0 in a request; a reply's result: 0 or a negative errno
//! ```

pub const MAGIC: u32 = 0x5747_5341;
/// 0 = the M0 skeleton; 1 = G1 (MMIO, IRQ, the 40-byte `DeviceInfo`). Any change of the messages
/// below changes it.
pub const WIRE_VERSION: u16 = 1;
pub const HEADER_LEN: usize = 16;
/// The design's calls carry structs of up to 64 KiB.
pub const MAX_PAYLOAD: usize = 64 * 1024;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u16)]
pub enum Op {
    /// Peer -> host. Payload: u32 peer wire version, u32 flags (0). Reply: the host's `Hello`.
    Hello = 1,
    /// Peer -> host. No payload. Reply: `Info`.
    Info = 2,
    /// Peer -> host. Payload echoed.
    Ping = 3,
    /// Peer -> host. No reply; the host ends cleanly.
    Bye = 4,
    /// Peer -> host, synchronous. Payload `MmioAccess` (16 bytes: u32 bar, u32 size, u64 offset).
    /// Reply: `MmioValue` (payload u64 value, little endian; status 0, or a negative errno with
    /// value 0). `bar` is the device-tree `reg` index: 0 = the register block.
    MmioRead = 0x10,
    /// Host -> peer: the answer to `MmioRead`: u64 value.
    MmioValue = 0x11,
    /// Peer -> host, no reply, carried out in the order sent. Payload: u32 bar, u32 size, u64
    /// offset, u64 value (24 bytes).
    MmioWrite = 0x12,
    /// Host -> peer, unsolicited, once: the device was made (status 0) or refused (status < 0,
    /// payload: the text). Payload of a made one: `Info`.
    Ready = 0x100,
    /// Host -> peer, unsolicited: the device raised an interrupt. Payload: u32 vector, u32 level
    /// (1 = line high; every raise is sent as a pulse: an Irq with level 1, then one with level 0).
    Irq = 0x101,
}

impl Op {
    pub fn from_u16(v: u16) -> Option<Op> {
        Some(match v {
            1 => Op::Hello,
            2 => Op::Info,
            3 => Op::Ping,
            4 => Op::Bye,
            0x10 => Op::MmioRead,
            0x11 => Op::MmioValue,
            0x12 => Op::MmioWrite,
            0x100 => Op::Ready,
            0x101 => Op::Irq,
            _ => return None,
        })
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Header {
    pub version: u16,
    pub op: u16,
    pub len: u32,
    pub status: i32,
}

#[derive(Debug, PartialEq, Eq)]
pub enum DecodeError {
    Short,
    BadMagic(u32),
    TooLong(u32),
    LengthMismatch { header: u32, packet: usize },
}

pub fn encode(op: u16, status: i32, payload: &[u8]) -> Vec<u8> {
    assert!(payload.len() <= MAX_PAYLOAD);
    let mut m = Vec::with_capacity(HEADER_LEN + payload.len());
    m.extend_from_slice(&MAGIC.to_le_bytes());
    m.extend_from_slice(&WIRE_VERSION.to_le_bytes());
    m.extend_from_slice(&op.to_le_bytes());
    m.extend_from_slice(&(payload.len() as u32).to_le_bytes());
    m.extend_from_slice(&status.to_le_bytes());
    m.extend_from_slice(payload);
    m
}

pub fn decode(packet: &[u8]) -> Result<(Header, &[u8]), DecodeError> {
    if packet.len() < HEADER_LEN {
        return Err(DecodeError::Short);
    }
    let u32_at = |o: usize| u32::from_le_bytes(packet[o..o + 4].try_into().unwrap());
    let u16_at = |o: usize| u16::from_le_bytes(packet[o..o + 2].try_into().unwrap());
    let magic = u32_at(0);
    if magic != MAGIC {
        return Err(DecodeError::BadMagic(magic));
    }
    let len = u32_at(8);
    if len as usize > MAX_PAYLOAD {
        return Err(DecodeError::TooLong(len));
    }
    if HEADER_LEN + len as usize != packet.len() {
        return Err(DecodeError::LengthMismatch { header: len, packet: packet.len() });
    }
    let h = Header {
        version: u16_at(4),
        op: u16_at(6),
        len,
        status: u32_at(12) as i32,
    };
    Ok((h, &packet[HEADER_LEN..]))
}

/// What the host says of its device: the payload of `Info` and of a made `Ready`. 40 bytes.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Default)]
pub struct DeviceInfo {
    /// RGFX_REG_MAGIC.
    pub reg_magic: u32,
    /// RGFX_REG_VERSION: the reims-graphics wire version the library speaks.
    pub reg_version: u32,
    /// RGFX_REG_FEATURES_LO | HI << 32.
    pub features: u64,
    /// The region's size (rvg_graphics_device_region).
    pub region_size: u64,
    /// Bit 0: guest RAM is mapped into the device (a memory map was given).
    /// Bit 1: the host found the region's memfd among its descriptors (design risk R2).
    pub flags: u32,
    /// The host's pid.
    pub pid: u32,
    /// The register block's size in bytes (BAR 0; the library decodes the first 0x800 of it).
    pub reg_block_size: u32,
    /// How many interrupt vectors the device raises (`Irq.vector` is below this).
    pub vectors: u32,
}

pub const INFO_LEN: usize = 40;
pub const INFO_FLAG_RAM_MAPPED: u32 = 1;
pub const INFO_FLAG_REGION_IN_MEMFD: u32 = 2;

impl DeviceInfo {
    pub fn to_bytes(&self) -> [u8; INFO_LEN] {
        let mut b = [0u8; INFO_LEN];
        b[0..4].copy_from_slice(&self.reg_magic.to_le_bytes());
        b[4..8].copy_from_slice(&self.reg_version.to_le_bytes());
        b[8..16].copy_from_slice(&self.features.to_le_bytes());
        b[16..24].copy_from_slice(&self.region_size.to_le_bytes());
        b[24..28].copy_from_slice(&self.flags.to_le_bytes());
        b[28..32].copy_from_slice(&self.pid.to_le_bytes());
        b[32..36].copy_from_slice(&self.reg_block_size.to_le_bytes());
        b[36..40].copy_from_slice(&self.vectors.to_le_bytes());
        b
    }

    pub fn from_bytes(b: &[u8]) -> Option<DeviceInfo> {
        if b.len() != INFO_LEN {
            return None;
        }
        let u32_at = |o: usize| u32::from_le_bytes(b[o..o + 4].try_into().unwrap());
        let u64_at = |o: usize| u64::from_le_bytes(b[o..o + 8].try_into().unwrap());
        Some(DeviceInfo {
            reg_magic: u32_at(0),
            reg_version: u32_at(4),
            features: u64_at(8),
            region_size: u64_at(16),
            flags: u32_at(24),
            pid: u32_at(28),
            reg_block_size: u32_at(32),
            vectors: u32_at(36),
        })
    }
}

/// What the host answers to one request, or `Ended` where the request asks it to stop. Pure, so
/// the skeleton's behaviour is tested without a device.
#[derive(Debug, PartialEq, Eq)]
pub enum Answer {
    Reply(Vec<u8>),
    /// Nothing to send (a request that has no reply).
    None,
    Ended,
}

/// An `MmioRead` / `MmioWrite` request's fields.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Mmio {
    pub bar: u32,
    pub size: u32,
    pub offset: u64,
    /// 0 for a read.
    pub value: u64,
}

impl Mmio {
    pub const READ_LEN: usize = 16;
    pub const WRITE_LEN: usize = 24;

    pub fn parse(payload: &[u8], write: bool) -> Option<Mmio> {
        let want = if write { Mmio::WRITE_LEN } else { Mmio::READ_LEN };
        if payload.len() != want {
            return None;
        }
        Some(Mmio {
            bar: u32::from_le_bytes(payload[0..4].try_into().unwrap()),
            size: u32::from_le_bytes(payload[4..8].try_into().unwrap()),
            offset: u64::from_le_bytes(payload[8..16].try_into().unwrap()),
            value: if write { u64::from_le_bytes(payload[16..24].try_into().unwrap()) } else { 0 },
        })
    }

    pub fn encode(&self, write: bool) -> Vec<u8> {
        let mut p = Vec::with_capacity(Mmio::WRITE_LEN);
        p.extend_from_slice(&self.bar.to_le_bytes());
        p.extend_from_slice(&self.size.to_le_bytes());
        p.extend_from_slice(&self.offset.to_le_bytes());
        if write {
            p.extend_from_slice(&self.value.to_le_bytes());
        }
        p
    }
}

/// The payload of an `Irq`.
pub fn irq_payload(vector: u32, level: u32) -> [u8; 8] {
    let mut p = [0u8; 8];
    p[0..4].copy_from_slice(&vector.to_le_bytes());
    p[4..8].copy_from_slice(&level.to_le_bytes());
    p
}

pub fn answer(request: &[u8], info: &DeviceInfo) -> Answer {
    const ENOSYS: i32 = -38;
    const EPROTO: i32 = -71;
    const EBADMSG: i32 = -74;
    let (h, payload) = match decode(request) {
        Ok(x) => x,
        Err(_) => return Answer::Reply(encode(0, EBADMSG, &[])),
    };
    let op = match Op::from_u16(h.op) {
        Some(op) => op,
        None => return Answer::Reply(encode(h.op, ENOSYS, &[])),
    };
    match op {
        Op::Hello => {
            if payload.len() < 8 {
                return Answer::Reply(encode(h.op, EBADMSG, &[]));
            }
            let peer = u32::from_le_bytes(payload[0..4].try_into().unwrap());
            if peer != WIRE_VERSION as u32 {
                // The reply still names the host's version, so the peer can say why.
                let mut p = (WIRE_VERSION as u32).to_le_bytes().to_vec();
                p.extend_from_slice(&0u32.to_le_bytes());
                return Answer::Reply(encode(h.op, EPROTO, &p));
            }
            let mut p = (WIRE_VERSION as u32).to_le_bytes().to_vec();
            p.extend_from_slice(&0u32.to_le_bytes());
            Answer::Reply(encode(h.op, 0, &p))
        }
        Op::Info => Answer::Reply(encode(h.op, 0, &info.to_bytes())),
        Op::Ping => Answer::Reply(encode(h.op, 0, payload)),
        Op::Bye => Answer::Ended,
        // MMIO needs the device: the serve loop answers it before it asks this function; here (no
        // device) a read says ENODEV and a write is dropped.
        Op::MmioRead => Answer::Reply(encode(Op::MmioValue as u16, -19, &0u64.to_le_bytes())),
        Op::MmioWrite => Answer::None,
        // A host-to-peer message arriving at the host.
        Op::Ready | Op::MmioValue | Op::Irq => Answer::Reply(encode(h.op, EBADMSG, &[])),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn info() -> DeviceInfo {
        DeviceInfo {
            reg_magic: 0x5247_4658,
            reg_version: 9,
            features: 0x1_0000_0003,
            region_size: 1 << 30,
            flags: INFO_FLAG_RAM_MAPPED,
            pid: 42,
            reg_block_size: 4096,
            vectors: 1,
        }
    }

    #[test]
    fn a_message_round_trips() {
        let m = encode(Op::Ping as u16, 0, b"abc");
        let (h, p) = decode(&m).unwrap();
        assert_eq!(h, Header { version: WIRE_VERSION, op: 3, len: 3, status: 0 });
        assert_eq!(p, b"abc");
        let m = encode(2, -38, &[]);
        assert_eq!(decode(&m).unwrap().0.status, -38);
    }

    #[test]
    fn the_header_is_sixteen_bytes_little_endian_with_the_magic_first() {
        let m = encode(1, 0, &[]);
        assert_eq!(m.len(), HEADER_LEN);
        assert_eq!(&m[0..4], b"ASGW");
    }

    #[test]
    fn bad_packets_are_refused() {
        assert_eq!(decode(&[0u8; 15]), Err(DecodeError::Short));
        let mut m = encode(1, 0, &[]);
        m[0] = b'X';
        assert!(matches!(decode(&m), Err(DecodeError::BadMagic(_))));
        let mut m = encode(1, 0, b"ab");
        m.pop();
        assert!(matches!(decode(&m), Err(DecodeError::LengthMismatch { .. })));
        let mut m = encode(1, 0, &[]);
        m[8..12].copy_from_slice(&((MAX_PAYLOAD as u32) + 1).to_le_bytes());
        assert!(matches!(decode(&m), Err(DecodeError::TooLong(_))));
    }

    #[test]
    fn device_info_round_trips() {
        let i = info();
        assert_eq!(DeviceInfo::from_bytes(&i.to_bytes()), Some(i));
        assert_eq!(DeviceInfo::from_bytes(&[0u8; 39]), None);
    }

    #[test]
    fn hello_info_ping_are_answered() {
        let mut hello = (WIRE_VERSION as u32).to_le_bytes().to_vec();
        hello.extend_from_slice(&0u32.to_le_bytes());
        match answer(&encode(1, 0, &hello), &info()) {
            Answer::Reply(r) => {
                let (h, p) = decode(&r).unwrap();
                assert_eq!((h.op, h.status), (1, 0));
                assert_eq!(u32::from_le_bytes(p[0..4].try_into().unwrap()), WIRE_VERSION as u32);
            }
            _ => panic!(),
        }
        match answer(&encode(2, 0, &[]), &info()) {
            Answer::Reply(r) => {
                let (h, p) = decode(&r).unwrap();
                assert_eq!(h.status, 0);
                assert_eq!(DeviceInfo::from_bytes(p), Some(info()));
            }
            _ => panic!(),
        }
        match answer(&encode(3, 0, b"xyz"), &info()) {
            Answer::Reply(r) => assert_eq!(decode(&r).unwrap().1, b"xyz"),
            _ => panic!(),
        }
    }

    #[test]
    fn a_hello_of_another_version_is_refused_and_unknown_calls_say_enosys() {
        let mut hello = 7u32.to_le_bytes().to_vec();
        hello.extend_from_slice(&0u32.to_le_bytes());
        match answer(&encode(1, 0, &hello), &info()) {
            Answer::Reply(r) => assert_eq!(decode(&r).unwrap().0.status, -71),
            _ => panic!(),
        }
        match answer(&encode(0x77, 0, &[]), &info()) {
            Answer::Reply(r) => assert_eq!(decode(&r).unwrap().0.status, -38),
            _ => panic!(),
        }
        match answer(b"junk", &info()) {
            Answer::Reply(r) => assert_eq!(decode(&r).unwrap().0.status, -74),
            _ => panic!(),
        }
    }

    #[test]
    fn mmio_requests_round_trip_and_a_wrong_length_is_refused() {
        let r = Mmio { bar: 0, size: 4, offset: 0x10, value: 0 };
        assert_eq!(Mmio::parse(&r.encode(false), false), Some(r));
        let w = Mmio { bar: 0, size: 4, offset: 0x20, value: 0xdead_beef };
        assert_eq!(Mmio::parse(&w.encode(true), true), Some(w));
        assert_eq!(Mmio::parse(&w.encode(true), false), None);
        assert_eq!(Mmio::parse(&r.encode(false), true), None);
        assert_eq!(irq_payload(0, 1), [0, 0, 0, 0, 1, 0, 0, 0]);
    }

    #[test]
    fn bye_ends_the_host() {
        assert_eq!(answer(&encode(4, 0, &[]), &info()), Answer::Ended);
    }
}
