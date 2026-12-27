// SPDX-License-Identifier: MIT
//! What an Ethernet frame of the guest's en0 is, for the network bridge's counters (net.rs, the `net: 60 s:` line).
//!
//! Why (2026-11-30, SM-S938B, `wifi=cell`): iOS joined the made-up network (`wifi: join done (status 0, code 0)`) and
//! `oneios-net.sh` routed the tap to wlan0, yet no data reached iOS, and nothing in the log said how far its frames went:
//! whether configd asked DHCP, whether the bridge answered, whether the tap took the frames and gave any back. The line
//! these kinds feed says it at each session. Pure (no I/O): `rustc --edition=2021 --test runtime/bridges/net/kind.rs`.

/// The kinds counted. `Dhcp` is a DHCP client message (UDP 68 -> 67), `Dns` a UDP or TCP query to port 53, `TcpSyn` a
/// TCP segment with SYN and not ACK (a connection asked for).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Kind {
    Arp,
    Dhcp,
    Dns,
    TcpSyn,
    Ipv4,
    Ipv6,
    Other,
}

const ETH_HEADER: usize = 14;

fn u16_at(f: &[u8], at: usize) -> Option<u16> {
    Some(u16::from_be_bytes([*f.get(at)?, *f.get(at + 1)?]))
}

/// The kind of `frame` (an Ethernet II frame, no VLAN tag).
pub fn classify(frame: &[u8]) -> Kind {
    match u16_at(frame, 12) {
        Some(0x0806) => Kind::Arp,
        Some(0x86dd) => Kind::Ipv6,
        Some(0x0800) => ipv4(&frame[ETH_HEADER.min(frame.len())..]),
        _ => Kind::Other,
    }
}

fn ipv4(ip: &[u8]) -> Kind {
    let Some(&first) = ip.first() else { return Kind::Other };
    if first >> 4 != 4 {
        return Kind::Other;
    }
    let header = usize::from(first & 0x0f) * 4;
    if header < 20 {
        return Kind::Other;
    }
    let Some(&protocol) = ip.get(9) else { return Kind::Other };
    let l4 = &ip[header.min(ip.len())..];
    match protocol {
        17 => match (u16_at(l4, 0), u16_at(l4, 2)) {
            (Some(68), Some(67)) => Kind::Dhcp,
            (Some(_), Some(53)) => Kind::Dns,
            (Some(_), Some(_)) => Kind::Ipv4,
            _ => Kind::Other,
        },
        6 => match (u16_at(l4, 2), l4.get(13)) {
            (Some(53), Some(_)) => Kind::Dns,
            (Some(_), Some(flags)) if flags & 0x12 == 0x02 => Kind::TcpSyn,
            (Some(_), Some(_)) => Kind::Ipv4,
            _ => Kind::Other,
        },
        _ => Kind::Ipv4,
    }
}

/// What a frame from the tap (for the guest) is, for the same line's `back:` part. Why (2026-11-30 14:42, SM-S938B,
/// `wifi=cell`, 0.1.53-s25u.16): iOS sent 325 DNS queries a minute, the tap gave about as many frames back, and iOS
/// opened no TCP connection: whether those frames were answers, errors or something else was not in the log.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Back {
    Arp,
    /// A DNS answer over UDP from port 53: its RCODE and its answer count.
    Dns {
        rcode: u8,
        answers: u16,
    },
    /// ICMP: its type (3: unreachable, 11: time exceeded).
    Icmp {
        kind: u8,
    },
    Tcp,
    Udp,
    Ipv4,
    Ipv6,
    Other,
}

/// The kind of a frame from the tap (an Ethernet II frame, no VLAN tag).
pub fn classify_back(frame: &[u8]) -> Back {
    match u16_at(frame, 12) {
        Some(0x0806) => return Back::Arp,
        Some(0x86dd) => return Back::Ipv6,
        Some(0x0800) => {}
        _ => return Back::Other,
    }
    let Some((ip, header)) = ipv4_header(frame) else { return Back::Other };
    let l4 = &ip[header..];
    match ip[9] {
        1 => l4.first().map_or(Back::Other, |&kind| Back::Icmp { kind }),
        6 => Back::Tcp,
        17 => match (u16_at(l4, 0), l4.get(8 + 3), u16_at(l4, 8 + 6)) {
            (Some(53), Some(&flags), Some(answers)) => Back::Dns { rcode: flags & 0x0f, answers },
            (Some(_), _, _) => Back::Udp,
            _ => Back::Other,
        },
        _ => Back::Ipv4,
    }
}

/// The IPv4 header of `frame` and its length, when the frame holds the whole packet (its total length).
fn ipv4_header(frame: &[u8]) -> Option<(&[u8], usize)> {
    let ip = frame.get(ETH_HEADER..)?;
    let first = *ip.first()?;
    let header = usize::from(first & 0x0f) * 4;
    let total = usize::from(u16_at(ip, 2)?);
    if first >> 4 != 4 || header < 20 || total < header || total > ip.len() {
        return None;
    }
    Some((&ip[..total], header))
}

/// The ones' complement sum of `data` (RFC 1071), folded, not inverted.
fn sum16(mut sum: u32, data: &[u8]) -> u32 {
    let (chunks, rest) = data.as_chunks::<2>();
    for c in chunks {
        sum += u32::from(u16::from_be_bytes([c[0], c[1]]));
    }
    if let [last] = rest {
        sum += u32::from(*last) << 8;
    }
    while sum > 0xffff {
        sum = (sum & 0xffff) + (sum >> 16);
    }
    sum
}

/// What `repair_checksums` did to a frame.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Repaired {
    /// the IPv4 header's checksum was wrong and is now right
    pub ip: bool,
    /// the UDP or TCP checksum was wrong and is now right
    pub l4: bool,
}

/// Sets the IPv4 header checksum and the UDP or TCP checksum of `frame` right where they are wrong (an IPv4 packet that
/// the frame holds whole, not a fragment; a UDP checksum of 0, "none", is left as it is). iOS's stack checks both in
/// software (the guest's en0 offers no offload) and drops a packet whose sum is wrong without a word; a frame the tap
/// hands over with a sum left for an offload that never ran would be such a packet. Anything else is not touched.
pub fn repair_checksums(frame: &mut [u8]) -> Repaired {
    let mut done = Repaired::default();
    let Some((ip, header)) = ipv4_header(frame) else { return done };
    let (total, protocol) = (ip.len(), ip[9]);
    let fragment = u16_at(ip, 6).is_some_and(|f| f & 0x3fff != 0);
    let ip = &mut frame[ETH_HEADER..ETH_HEADER + total];
    if sum16(0, &ip[..header]) != 0xffff {
        ip[10..12].fill(0);
        let sum = !(sum16(0, &ip[..header]) as u16);
        ip[10..12].copy_from_slice(&sum.to_be_bytes());
        done.ip = true;
    }
    let at = match protocol {
        6 if !fragment && total - header >= 20 => 16,
        17 if !fragment && total - header >= 8 && (ip[header + 6], ip[header + 7]) != (0, 0) => 6,
        _ => return done,
    };
    let length = (total - header) as u32;
    let pseudo = sum16(sum16(0, &ip[12..20]) + u32::from(protocol) + length, &[]);
    if sum16(pseudo, &ip[header..]) != 0xffff {
        ip[header + at..header + at + 2].fill(0);
        let mut sum = !(sum16(pseudo, &ip[header..]) as u16);
        if protocol == 17 && sum == 0 {
            sum = 0xffff; // UDP sends a computed 0 as all ones (0 says "none")
        }
        ip[header + at..header + at + 2].copy_from_slice(&sum.to_be_bytes());
        done.l4 = true;
    }
    done
}

/// A DNS query of the guest over IPv4 UDP: the frame's addresses and the DNS message. Why the bridge answers these
/// itself (net.rs `DnsRelay`; 2026-11-30 22:14, SM-S938B, 0.1.53-s25u.19): every query iOS routed through the tap to
/// 8.8.8.8 came back as an ICMP unreachable, 87 and 203 a minute, more than Linux's rate limit lets the phone itself send
/// (about one a second to one address), so not the phone's kernel but something past it refused them [I].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct DnsQuery<'a> {
    pub guest_mac: [u8; 6],
    /// The MAC the guest sent it to (its router's): the answer comes from it.
    pub router_mac: [u8; 6],
    pub guest_ip: [u8; 4],
    /// The server the guest asked: the answer comes from it, whichever server gave it.
    pub server: [u8; 4],
    pub port: u16,
    pub message: &'a [u8],
}

/// `frame`'s DNS query: IPv4, UDP to port 53, not a fragment, the whole packet in the frame, a message of at least a
/// DNS header (12 bytes). Anything else: None (it goes to the tap as it is).
pub fn dns_query(frame: &[u8]) -> Option<DnsQuery<'_>> {
    if u16_at(frame, 12)? != 0x0800 {
        return None;
    }
    let (ip, header) = ipv4_header(frame)?;
    if ip[9] != 17 || u16_at(ip, 6)? & 0x3fff != 0 {
        return None;
    }
    let udp = &ip[header..];
    let length = usize::from(u16_at(udp, 4)?);
    if u16_at(udp, 2)? != 53 || length < 8 + 12 || length > udp.len() {
        return None;
    }
    let mut q = DnsQuery {
        guest_mac: [0; 6],
        router_mac: [0; 6],
        guest_ip: [0; 4],
        server: [0; 4],
        port: u16_at(udp, 0)?,
        message: &udp[8..length],
    };
    q.router_mac.copy_from_slice(&frame[..6]);
    q.guest_mac.copy_from_slice(&frame[6..12]);
    q.guest_ip.copy_from_slice(&ip[12..16]);
    q.server.copy_from_slice(&ip[16..20]);
    Some(q)
}

/// An Ethernet frame with an IPv4 UDP packet, both checksums set (TTL 64, no fragments).
pub fn udp_frame(
    to_mac: [u8; 6],
    from_mac: [u8; 6],
    from: ([u8; 4], u16),
    to: ([u8; 4], u16),
    payload: &[u8],
) -> Vec<u8> {
    let udp_len = 8 + payload.len();
    let mut f = Vec::with_capacity(ETH_HEADER + 20 + udp_len);
    f.extend_from_slice(&to_mac);
    f.extend_from_slice(&from_mac);
    f.extend_from_slice(&0x0800u16.to_be_bytes());
    f.extend_from_slice(&[0x45, 0]);
    f.extend_from_slice(&((20 + udp_len) as u16).to_be_bytes());
    f.extend_from_slice(&[0, 0, 0x40, 0, 64, 17, 0, 0]); // id 0, DF, TTL 64, UDP, checksum below
    f.extend_from_slice(&from.0);
    f.extend_from_slice(&to.0);
    f.extend_from_slice(&from.1.to_be_bytes());
    f.extend_from_slice(&to.1.to_be_bytes());
    f.extend_from_slice(&(udp_len as u16).to_be_bytes());
    f.extend_from_slice(&[0xff, 0xff]); // not 0 ("none"): the repair below computes it
    f.extend_from_slice(payload);
    repair_checksums(&mut f);
    f
}

/// An ICMP destination unreachable for the guest, and what it is about (the packet it quotes).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Unreachable {
    /// Who sent it (after the phone's NAT: a router past the phone shows as the address the guest wrote to).
    pub from: [u8; 4],
    /// 0 net, 1 host, 3 port, 4 fragmentation needed, 9/10/13 prohibited.
    pub code: u8,
    /// The quoted packet: its protocol, destination and destination port (0 when it quotes none).
    pub protocol: u8,
    pub to: [u8; 4],
    pub port: u16,
}

/// `frame`'s ICMP destination unreachable (type 3), or None.
pub fn unreachable(frame: &[u8]) -> Option<Unreachable> {
    if u16_at(frame, 12)? != 0x0800 {
        return None;
    }
    let (ip, header) = ipv4_header(frame)?;
    let icmp = &ip[header..];
    if ip[9] != 1 || *icmp.first()? != 3 {
        return None;
    }
    let mut u = Unreachable { from: [0; 4], code: *icmp.get(1)?, protocol: 0, to: [0; 4], port: 0 };
    u.from.copy_from_slice(&ip[12..16]);
    let quoted = icmp.get(8..).unwrap_or(&[]);
    if let (Some(&first), Some(&protocol), Some(to)) = (quoted.first(), quoted.get(9), quoted.get(16..20)) {
        u.protocol = protocol;
        u.to.copy_from_slice(to);
        u.port = u16_at(quoted, usize::from(first & 0x0f) * 4 + 2).unwrap_or(0);
    }
    Some(u)
}

/// `a.b.c.d`.
pub fn ip_text(ip: [u8; 4]) -> String {
    format!("{}.{}.{}.{}", ip[0], ip[1], ip[2], ip[3])
}

#[cfg(test)]
mod tests {
    use super::*;

    /// A DNS answer from 8.8.8.8:53 to 192.168.77.2 with the given checksums right.
    fn dns_answer(rcode: u8, answers: u16) -> Vec<u8> {
        let mut dns = vec![0x12, 0x34, 0x81, 0x80 | rcode, 0, 1, 0, 0, 0, 0, 0, 0];
        dns[6..8].copy_from_slice(&answers.to_be_bytes());
        dns.extend_from_slice(b"\x07example\x03com\x00\x00\x01\x00\x01");
        let udp_len = 8 + dns.len();
        let mut ip = vec![0x45, 0, 0, 0, 0, 0, 0x40, 0, 57, 17, 0, 0, 8, 8, 8, 8, 192, 168, 77, 2];
        ip[2..4].copy_from_slice(&((20 + udp_len) as u16).to_be_bytes());
        ip.extend_from_slice(&53u16.to_be_bytes());
        ip.extend_from_slice(&50000u16.to_be_bytes());
        ip.extend_from_slice(&(udp_len as u16).to_be_bytes());
        ip.extend_from_slice(&[0xde, 0xad]); // wrong on purpose: the repair sets it
        ip.extend_from_slice(&dns);
        let mut f = eth(0x0800, &ip);
        f[..6].copy_from_slice(&[2, 0xd7, 1, 2, 3, 4]);
        // Both sums by the repair itself, then checked against a sum written out by hand below.
        assert_eq!(repair_checksums(&mut f), Repaired { ip: true, l4: true });
        f
    }

    #[test]
    fn back_kinds() {
        assert_eq!(classify_back(&dns_answer(0, 2)), Back::Dns { rcode: 0, answers: 2 });
        assert_eq!(classify_back(&dns_answer(3, 0)), Back::Dns { rcode: 3, answers: 0 });
        assert_eq!(classify_back(&eth(0x0806, &[0; 28])), Back::Arp);
        assert_eq!(classify_back(&eth(0x86dd, &[0x60; 40])), Back::Ipv6);
        let mut unreachable = ip4(1, &[3, 3, 0, 0, 0, 0, 0, 0]);
        let total = (unreachable.len() - 14) as u16;
        unreachable[16..18].copy_from_slice(&total.to_be_bytes());
        assert_eq!(classify_back(&unreachable), Back::Icmp { kind: 3 });
        assert_eq!(classify_back(&[0; 10]), Back::Other);
        // A total length past the frame: not a whole packet.
        assert_eq!(classify_back(&ip4(1, &[3, 3, 0, 0])), Back::Other);
    }

    #[test]
    fn checksums() {
        let good = dns_answer(0, 1);
        // The IPv4 header's sum, by hand: 4500 002d? -> recomputed independently here.
        let ip = &good[14..34];
        let mut s: u32 = ip.chunks(2).map(|c| u32::from(u16::from_be_bytes([c[0], c[1]]))).sum();
        while s > 0xffff {
            s = (s & 0xffff) + (s >> 16);
        }
        assert_eq!(s, 0xffff, "the repaired header sums to all ones");
        // The UDP sum, by hand over the pseudo-header (source, destination, zero and 17, the UDP length) and the datagram.
        let udp = &good[34..];
        let mut pseudo = good[26..34].to_vec();
        pseudo.extend_from_slice(&[0, 17]);
        pseudo.extend_from_slice(&(udp.len() as u16).to_be_bytes());
        pseudo.extend_from_slice(udp);
        if pseudo.len() % 2 == 1 {
            pseudo.push(0);
        }
        let mut s: u32 = pseudo.chunks(2).map(|c| u32::from(u16::from_be_bytes([c[0], c[1]]))).sum();
        while s > 0xffff {
            s = (s & 0xffff) + (s >> 16);
        }
        assert_eq!(s, 0xffff, "the repaired UDP datagram sums to all ones");
        // A right frame is left alone.
        let mut same = good.clone();
        assert_eq!(repair_checksums(&mut same), Repaired::default());
        assert_eq!(same, good);
        // A wrong UDP sum (as an offload would leave it) is set back to the right one.
        let mut bad = good.clone();
        bad[40] ^= 0x5a;
        assert_eq!(repair_checksums(&mut bad), Repaired { ip: false, l4: true });
        assert_eq!(bad, good);
        // A wrong header sum too.
        let mut bad = good.clone();
        bad[24] ^= 0x01;
        assert_eq!(repair_checksums(&mut bad), Repaired { ip: true, l4: false });
        assert_eq!(bad, good);
        // UDP's "no sum" (0) stays.
        let mut none = good.clone();
        none[40..42].fill(0);
        let copy = none.clone();
        assert_eq!(repair_checksums(&mut none), Repaired::default());
        assert_eq!(none, copy);
        // A fragment's UDP sum covers the whole datagram: not touched.
        let mut fragment = good.clone();
        fragment[20] |= 0x20; // more fragments
        let r = repair_checksums(&mut fragment);
        assert!(r.ip && !r.l4);
        // Not IPv4, cut short: nothing.
        let mut arp = eth(0x0806, &[0; 28]);
        assert_eq!(repair_checksums(&mut arp), Repaired::default());
        let mut short = good[..30].to_vec();
        assert_eq!(repair_checksums(&mut short), Repaired::default());
    }

    #[test]
    fn tcp_checksum() {
        let mut t = tcp(443, 0x12);
        t.extend_from_slice(b"hello");
        let mut f = ip4(6, &t);
        let total = (f.len() - 14) as u16;
        f[16..18].copy_from_slice(&total.to_be_bytes());
        assert_eq!(repair_checksums(&mut f), Repaired { ip: true, l4: true });
        let good = f.clone();
        f[14 + 20 + 16] ^= 0xff;
        assert_eq!(repair_checksums(&mut f), Repaired { ip: false, l4: true });
        assert_eq!(f, good);
    }

    fn eth(ethertype: u16, payload: &[u8]) -> Vec<u8> {
        let mut f = vec![0xff; 6];
        f.extend_from_slice(&[2, 0, 0, 0, 0, 1]);
        f.extend_from_slice(&ethertype.to_be_bytes());
        f.extend_from_slice(payload);
        f
    }

    fn ip4(protocol: u8, l4: &[u8]) -> Vec<u8> {
        let mut ip = vec![0x45, 0, 0, 0, 0, 0, 0x40, 0, 64, protocol, 0, 0, 192, 168, 77, 2, 1, 1, 1, 1];
        ip.extend_from_slice(l4);
        eth(0x0800, &ip)
    }

    fn udp(src: u16, dst: u16) -> Vec<u8> {
        let mut u = src.to_be_bytes().to_vec();
        u.extend_from_slice(&dst.to_be_bytes());
        u.extend_from_slice(&[0, 8, 0, 0]);
        u
    }

    fn tcp(dst: u16, flags: u8) -> Vec<u8> {
        let mut t = vec![0xc0, 0x00];
        t.extend_from_slice(&dst.to_be_bytes());
        t.extend_from_slice(&[0; 8]);
        t.push(0x50);
        t.push(flags);
        t.extend_from_slice(&[0; 6]);
        t
    }

    #[test]
    fn dns_relay_frames() {
        // A query from the guest (192.168.77.2:50000) to 8.8.8.8:53, sent to its router's MAC.
        let message = b"\x12\x34\x01\x00\x00\x01\x00\x00\x00\x00\x00\x00\x07example\x03com\x00\x00\x01\x00\x01";
        let router = [2, 0xaa, 0, 0, 0, 1];
        let guest = [2, 0xd7, 1, 2, 3, 4];
        let query = udp_frame(router, guest, ([192, 168, 77, 2], 50000), ([8, 8, 8, 8], 53), message);
        let q = dns_query(&query).expect("a query");
        assert_eq!(
            q,
            DnsQuery {
                guest_mac: guest,
                router_mac: router,
                guest_ip: [192, 168, 77, 2],
                server: [8, 8, 8, 8],
                port: 50000,
                message: &message[..],
            }
        );
        // udp_frame's sums are right: the repair finds nothing to do, and the kind is a DNS query.
        let mut same = query.clone();
        assert_eq!(repair_checksums(&mut same), Repaired::default());
        assert_eq!(classify(&query), Kind::Dns);
        // The answer the relay builds goes back the other way and reads as a DNS answer.
        let mut answer_message = message.to_vec();
        answer_message[2] = 0x81;
        answer_message[3] = 0x80;
        answer_message[7] = 1;
        let answer = udp_frame(q.guest_mac, q.router_mac, (q.server, 53), (q.guest_ip, q.port), &answer_message);
        assert_eq!(classify_back(&answer), Back::Dns { rcode: 0, answers: 1 });
        assert_eq!(&answer[..6], &guest);
        // Not queries: another port, a fragment, a message shorter than a DNS header, TCP, a cut frame.
        assert_eq!(dns_query(&udp_frame(router, guest, ([192, 168, 77, 2], 1), ([8, 8, 8, 8], 443), message)), None);
        let mut fragment = query.clone();
        fragment[20] |= 0x20;
        assert_eq!(dns_query(&fragment), None);
        assert_eq!(dns_query(&udp_frame(router, guest, ([192, 168, 77, 2], 1), ([8, 8, 8, 8], 53), b"short")), None);
        assert_eq!(dns_query(&ip4(6, &tcp(53, 0x02))), None);
        assert_eq!(dns_query(&query[..query.len() - 1]), None);
    }

    #[test]
    fn unreachable_detail() {
        // Port unreachable from 8.8.8.8, quoting the guest's UDP query to 8.8.8.8:53.
        let quoted = udp_frame([0; 6], [0; 6], ([192, 168, 77, 2], 50000), ([8, 8, 8, 8], 53), &[0; 12]);
        let mut icmp = vec![3, 3, 0, 0, 0, 0, 0, 0];
        icmp.extend_from_slice(&quoted[14..14 + 28]);
        let mut f = ip4(1, &icmp);
        f[26..30].copy_from_slice(&[8, 8, 8, 8]);
        let total = (f.len() - 14) as u16;
        f[16..18].copy_from_slice(&total.to_be_bytes());
        assert_eq!(
            unreachable(&f),
            Some(Unreachable { from: [8, 8, 8, 8], code: 3, protocol: 17, to: [8, 8, 8, 8], port: 53 })
        );
        // One that quotes nothing; an echo reply (type 0) is no unreachable.
        let mut bare = ip4(1, &[3, 1, 0, 0, 0, 0, 0, 0]);
        let total = (bare.len() - 14) as u16;
        bare[16..18].copy_from_slice(&total.to_be_bytes());
        assert_eq!(unreachable(&bare).map(|u| (u.code, u.protocol, u.port)), Some((1, 0, 0)));
        let mut echo = ip4(1, &[0, 0, 0, 0, 0, 0, 0, 0]);
        let total = (echo.len() - 14) as u16;
        echo[16..18].copy_from_slice(&total.to_be_bytes());
        assert_eq!(unreachable(&echo), None);
        assert_eq!(ip_text([192, 168, 77, 1]), "192.168.77.1");
    }

    #[test]
    fn kinds() {
        assert_eq!(classify(&eth(0x0806, &[0; 28])), Kind::Arp);
        assert_eq!(classify(&eth(0x86dd, &[0x60; 40])), Kind::Ipv6);
        assert_eq!(classify(&ip4(17, &udp(68, 67))), Kind::Dhcp);
        assert_eq!(classify(&ip4(17, &udp(50000, 53))), Kind::Dns);
        assert_eq!(classify(&ip4(6, &tcp(53, 0x02))), Kind::Dns);
        assert_eq!(classify(&ip4(6, &tcp(443, 0x02))), Kind::TcpSyn);
        assert_eq!(classify(&ip4(6, &tcp(443, 0x12))), Kind::Ipv4); // SYN-ACK is no new connection
        assert_eq!(classify(&ip4(6, &tcp(443, 0x10))), Kind::Ipv4);
        assert_eq!(classify(&ip4(17, &udp(5353, 5353))), Kind::Ipv4);
        assert_eq!(classify(&ip4(1, &[8, 0, 0, 0])), Kind::Ipv4); // ICMP
    }

    #[test]
    fn short_and_odd_frames() {
        assert_eq!(classify(&[]), Kind::Other);
        assert_eq!(classify(&[0; 13]), Kind::Other);
        assert_eq!(classify(&eth(0x0800, &[])), Kind::Other);
        assert_eq!(classify(&eth(0x0800, &[0x45, 0, 0])), Kind::Other); // no protocol byte
        assert_eq!(classify(&eth(0x0800, &[0x41; 20])), Kind::Other); // header length under 20
        assert_eq!(classify(&eth(0x0800, &[0x65; 20])), Kind::Other); // version 6 in an IPv4 frame
        let mut ip = ip4(17, &[0, 68]); // a UDP header cut short
        ip.truncate(ip.len());
        assert_eq!(classify(&ip), Kind::Other);
        assert_eq!(classify(&eth(0x88cc, &[0; 30])), Kind::Other); // LLDP
    }
}
