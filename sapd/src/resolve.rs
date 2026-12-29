//! A minimal DNS resolver: one A-record lookup over UDP, std only.
//!
//! The own resolver is off by default: the system resolver is used. Setting
//! `SAPD_DNS` to a comma-separated list of IPv4 addresses (each optionally
//! followed by `:port`) makes sapd ask those servers directly first and fall
//! back to the system resolver when they yield nothing. Unset or empty means
//! no own resolver.

use std::io::{Error, ErrorKind};
use std::net::{IpAddr, Ipv4Addr, SocketAddr, SocketAddrV4, ToSocketAddrs, UdpSocket};
use std::sync::atomic::{AtomicBool, AtomicU16, Ordering};
use std::time::{Duration, Instant};

const RECV_TIMEOUT: Duration = Duration::from_secs(3);
const TRIES_PER_SERVER: usize = 2;
/// Upper bound on compression pointers followed while reading one name.
const MAX_POINTER_HOPS: usize = 16;

static LOGGED: AtomicBool = AtomicBool::new(false);
static ID_COUNTER: AtomicU16 = AtomicU16::new(0);

/// Resolve `host` to socket addresses with `port`. An IP literal returns at
/// once; otherwise the own resolver is tried over the server list in order,
/// then the system resolver.
pub fn lookup(host: &str, port: u16) -> std::io::Result<Vec<SocketAddr>> {
    if let Ok(ip) = host.parse::<IpAddr>() {
        return Ok(vec![SocketAddr::new(ip, port)]);
    }
    let setting = std::env::var("SAPD_DNS").ok();
    let servers = parse_servers(setting.as_deref());
    let mut last_err = String::new();
    for server in &servers {
        for _ in 0..TRIES_PER_SERVER {
            match query_server(*server, host, RECV_TIMEOUT) {
                Ok(ips) if !ips.is_empty() => {
                    log_once(host, Some(server));
                    return Ok(ips.into_iter().map(|ip| SocketAddr::new(IpAddr::V4(ip), port)).collect());
                }
                Ok(_) => last_err = "no addresses".to_string(),
                Err(e) => last_err = e.to_string(),
            }
        }
    }
    // With no own resolver the error is just the system resolver's.
    let own = if servers.is_empty() {
        String::new()
    } else {
        let list: Vec<String> = servers.iter().map(|s| s.ip().to_string()).collect();
        format!("own resolver ({}): {}; ", list.join(", "), last_err)
    };
    match (host, port).to_socket_addrs() {
        Ok(iter) => {
            let addrs: Vec<SocketAddr> = iter.collect();
            if addrs.is_empty() {
                Err(Error::new(ErrorKind::NotFound, format!("{own}system resolver: no addresses")))
            } else {
                log_once(host, None);
                Ok(addrs)
            }
        }
        Err(e) => Err(Error::new(e.kind(), format!("{own}system resolver: {e}"))),
    }
}

/// Log which resolver answered, for the first successful lookup only.
fn log_once(host: &str, server: Option<&SocketAddr>) {
    if LOGGED.swap(true, Ordering::Relaxed) {
        return;
    }
    match server {
        Some(s) => crate::service::log(&format!("sapd: resolved {host} through {} (own resolver)", s.ip())),
        None => crate::service::log(&format!("sapd: resolved {host} through the system resolver")),
    }
}

/// Parse the `SAPD_DNS` value. `None` (unset) or an empty string gives no
/// servers. Entries that are not an IPv4 address with an optional port are
/// skipped.
pub(crate) fn parse_servers(setting: Option<&str>) -> Vec<SocketAddr> {
    let text = setting.unwrap_or("");
    let mut out = Vec::new();
    for item in text.split(',') {
        let item = item.trim();
        if item.is_empty() {
            continue;
        }
        if let Ok(sa) = item.parse::<SocketAddrV4>() {
            out.push(SocketAddr::V4(sa));
        } else if let Ok(ip) = item.parse::<Ipv4Addr>() {
            out.push(SocketAddr::new(IpAddr::V4(ip), 53));
        }
    }
    out
}

/// Encode a standard recursive A/IN query for `host` with the given id.
pub(crate) fn build_query(id: u16, host: &str) -> std::io::Result<Vec<u8>> {
    let bad = |m: &str| Error::new(ErrorKind::InvalidInput, m.to_string());
    let name = host.strip_suffix('.').unwrap_or(host);
    if name.is_empty() || name.len() > 253 {
        return Err(bad("invalid host name length"));
    }
    let mut q = Vec::with_capacity(18 + name.len());
    q.extend_from_slice(&id.to_be_bytes());
    q.extend_from_slice(&0x0100u16.to_be_bytes()); // RD
    q.extend_from_slice(&1u16.to_be_bytes()); // QDCOUNT
    q.extend_from_slice(&[0; 6]); // AN, NS, AR
    for label in name.split('.') {
        if label.is_empty() || label.len() > 63 || !label.is_ascii() {
            return Err(bad("invalid host name label"));
        }
        q.push(label.len() as u8);
        q.extend_from_slice(label.as_bytes());
    }
    q.push(0);
    q.extend_from_slice(&1u16.to_be_bytes()); // QTYPE A
    q.extend_from_slice(&1u16.to_be_bytes()); // QCLASS IN
    Ok(q)
}

fn be16(buf: &[u8], pos: usize) -> Option<u16> {
    let b = buf.get(pos..pos.checked_add(2)?)?;
    Some(u16::from_be_bytes([b[0], b[1]]))
}

/// Read a (possibly compressed) name starting at `pos`. Returns the dotted
/// name and the offset just after the name as it appears at `pos` (a pointer
/// ends the in-place name). Pointer chains are bounded, so a loop is an error.
fn read_name(buf: &[u8], pos: usize) -> Option<(String, usize)> {
    let mut name = String::new();
    let mut cur = pos;
    let mut end: Option<usize> = None;
    let mut hops = 0;
    loop {
        let len = *buf.get(cur)? as usize;
        match len & 0xC0 {
            0x00 => {
                if len == 0 {
                    return Some((name, end.unwrap_or(cur + 1)));
                }
                let label = buf.get(cur + 1..cur + 1 + len)?;
                if !name.is_empty() {
                    name.push('.');
                }
                name.push_str(&String::from_utf8_lossy(label));
                if name.len() > 255 {
                    return None;
                }
                cur += 1 + len;
            }
            0xC0 => {
                let target = (be16(buf, cur)? & 0x3FFF) as usize;
                if end.is_none() {
                    end = Some(cur + 2);
                }
                hops += 1;
                if hops > MAX_POINTER_HOPS || target >= buf.len() {
                    return None;
                }
                cur = target;
            }
            _ => return None, // reserved label types
        }
    }
}

/// Check the header: our id, and the QR (response) bit set.
fn is_reply_to(buf: &[u8], id: u16) -> bool {
    matches!((be16(buf, 0), be16(buf, 2)), (Some(i), Some(f)) if i == id && f & 0x8000 != 0)
}

/// Parse a DNS response and return every A record in the answer section
/// (CNAME records are skipped over; the chain's A records sit in the same
/// section). Never panics on malformed input.
pub(crate) fn parse_response(buf: &[u8], id: u16) -> Result<Vec<Ipv4Addr>, String> {
    let short = || "truncated or malformed DNS packet".to_string();
    if buf.len() < 12 {
        return Err(short());
    }
    if !is_reply_to(buf, id) {
        return Err("reply does not match the query".to_string());
    }
    let flags = be16(buf, 2).ok_or_else(short)?;
    let rcode = flags & 0x000F;
    if rcode != 0 {
        let what = match rcode {
            1 => "format error",
            2 => "server failure",
            3 => "NXDOMAIN (no such host)",
            4 => "not implemented",
            5 => "refused",
            _ => "error",
        };
        return Err(format!("DNS rcode {rcode}: {what}"));
    }
    let qd = be16(buf, 4).ok_or_else(short)? as usize;
    let an = be16(buf, 6).ok_or_else(short)? as usize;
    let mut pos = 12;
    for _ in 0..qd {
        let (_, next) = read_name(buf, pos).ok_or_else(short)?;
        pos = next.checked_add(4).ok_or_else(short)?;
        if pos > buf.len() {
            return Err(short());
        }
    }
    let mut ips = Vec::new();
    for _ in 0..an {
        let (_, next) = read_name(buf, pos).ok_or_else(short)?;
        let rtype = be16(buf, next).ok_or_else(short)?;
        let rdlen = be16(buf, next + 8).ok_or_else(short)? as usize;
        let rd = next + 10;
        let rd_end = rd.checked_add(rdlen).ok_or_else(short)?;
        let data = buf.get(rd..rd_end).ok_or_else(short)?;
        match rtype {
            1 if rdlen == 4 => ips.push(Ipv4Addr::new(data[0], data[1], data[2], data[3])),
            5 => {
                // CNAME: make sure its target name is well formed.
                read_name(buf, rd).ok_or_else(short)?;
            }
            _ => {}
        }
        pos = rd_end;
    }
    if ips.is_empty() {
        return Err("no A records in the answer".to_string());
    }
    Ok(ips)
}

fn next_id() -> u16 {
    let nanos = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.subsec_nanos())
        .unwrap_or(0);
    let mix = nanos ^ (nanos >> 16) ^ std::process::id().wrapping_mul(2654435761);
    (mix as u16).wrapping_add(ID_COUNTER.fetch_add(0x9E37, Ordering::Relaxed))
}

/// One query to one server, waiting up to `timeout` for the reply.
pub(crate) fn query_server(server: SocketAddr, host: &str, timeout: Duration) -> std::io::Result<Vec<Ipv4Addr>> {
    let id = next_id();
    let query = build_query(id, host)?;
    let bind = if server.is_ipv4() { "0.0.0.0:0" } else { "[::]:0" };
    let sock = UdpSocket::bind(bind)?;
    sock.connect(server)?;
    sock.send(&query)?;
    let deadline = Instant::now() + timeout;
    let mut buf = [0u8; 1500];
    loop {
        let left = deadline.saturating_duration_since(Instant::now());
        if left.is_zero() {
            return Err(Error::new(ErrorKind::TimedOut, "timed out"));
        }
        sock.set_read_timeout(Some(left))?;
        let n = match sock.recv(&mut buf) {
            Ok(n) => n,
            Err(e) if matches!(e.kind(), ErrorKind::WouldBlock | ErrorKind::TimedOut) => {
                return Err(Error::new(ErrorKind::TimedOut, "timed out"));
            }
            Err(e) => return Err(e),
        };
        if !is_reply_to(&buf[..n], id) {
            continue; // stray packet, keep waiting
        }
        return parse_response(&buf[..n], id).map_err(|m| Error::new(ErrorKind::Other, m));
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// A response for `www.example.com` with a compressed CNAME and two A records.
    fn sample_response(id: u16) -> Vec<u8> {
        let mut p = Vec::new();
        p.extend_from_slice(&id.to_be_bytes());
        p.extend_from_slice(&0x8180u16.to_be_bytes());
        p.extend_from_slice(&[0, 1, 0, 3, 0, 0, 0, 0]);
        // question at offset 12: www.example.com A IN
        p.extend_from_slice(b"\x03www\x07example\x03com\x00");
        p.extend_from_slice(&[0, 1, 0, 1]);
        // CNAME: owner = pointer to offset 12, rdata = "edge" + pointer to "example.com" (offset 16)
        let cname_rd = [0x04, b'e', b'd', b'g', b'e', 0xC0, 0x10];
        p.extend_from_slice(&[0xC0, 0x0C, 0, 5, 0, 1, 0, 0, 0, 60, 0, cname_rd.len() as u8]);
        let rd_off = p.len();
        p.extend_from_slice(&cname_rd);
        // two A records owned by the CNAME target (pointer into the CNAME rdata)
        for ip in [[192, 0, 2, 1], [192, 0, 2, 2]] {
            p.extend_from_slice(&[0xC0, rd_off as u8, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4]);
            p.extend_from_slice(&ip);
        }
        p
    }

    #[test]
    fn query_encoding() {
        let q = build_query(0xABCD, "www.example.com.").unwrap();
        let mut want = vec![0xAB, 0xCD, 0x01, 0x00, 0, 1, 0, 0, 0, 0, 0, 0];
        want.extend_from_slice(b"\x03www\x07example\x03com\x00");
        want.extend_from_slice(&[0, 1, 0, 1]);
        assert_eq!(q, want);
        assert!(build_query(1, "").is_err());
        assert!(build_query(1, "a..b").is_err());
        assert!(build_query(1, &"a".repeat(64)).is_err());
    }

    #[test]
    fn parses_cname_and_a_records() {
        let ips = parse_response(&sample_response(7), 7).unwrap();
        assert_eq!(ips, vec![Ipv4Addr::new(192, 0, 2, 1), Ipv4Addr::new(192, 0, 2, 2)]);
    }

    #[test]
    fn wrong_id_or_not_a_response_is_rejected() {
        assert!(parse_response(&sample_response(7), 8).is_err());
        let mut p = sample_response(7);
        p[2] = 0x01; // QR cleared
        assert!(parse_response(&p, 7).is_err());
    }

    #[test]
    fn truncated_packets_are_errors_not_panics() {
        let full = sample_response(7);
        for cut in 0..full.len() {
            assert!(parse_response(&full[..cut], 7).is_err(), "cut at {cut}");
        }
        assert!(parse_response(&[], 7).is_err());
    }

    #[test]
    fn corrupted_packets_never_panic() {
        let full = sample_response(7);
        for i in 0..full.len() {
            for v in [0x00u8, 0x3F, 0x40, 0x80, 0xC0, 0xFF] {
                let mut p = full.clone();
                p[i] = v;
                let _ = parse_response(&p, 7);
            }
        }
    }

    #[test]
    fn compression_loop_is_an_error() {
        let mut p = Vec::new();
        p.extend_from_slice(&7u16.to_be_bytes());
        p.extend_from_slice(&0x8180u16.to_be_bytes());
        p.extend_from_slice(&[0, 1, 0, 0, 0, 0, 0, 0]);
        p.extend_from_slice(&[0xC0, 0x0C, 0, 1, 0, 1]); // question name points at itself
        assert!(parse_response(&p, 7).is_err());
        // two pointers pointing at each other
        let mut q = p[..12].to_vec();
        q.extend_from_slice(&[0xC0, 0x0E, 0xC0, 0x0C, 0, 1, 0, 1]);
        assert!(parse_response(&q, 7).is_err());
    }

    #[test]
    fn nxdomain_is_an_error() {
        let mut p = sample_response(7);
        p[3] = 0x83; // RCODE 3
        let e = parse_response(&p, 7).unwrap_err();
        assert!(e.contains("NXDOMAIN"), "{e}");
    }

    #[test]
    fn answer_without_a_records_is_an_error() {
        let mut p = sample_response(7);
        p[7] = 1; // ANCOUNT 1: only the CNAME is read
        assert!(parse_response(&p, 7).is_err());
    }

    #[test]
    fn server_list_parsing() {
        assert!(parse_servers(None).is_empty());
        assert!(parse_servers(Some("")).is_empty());
        assert!(parse_servers(Some(" , ")).is_empty());
        let l = parse_servers(Some("1.1.1.1, 8.8.8.8:5353,bogus,::1,"));
        assert_eq!(
            l,
            vec![
                SocketAddr::new(IpAddr::V4(Ipv4Addr::new(1, 1, 1, 1)), 53),
                SocketAddr::new(IpAddr::V4(Ipv4Addr::new(8, 8, 8, 8)), 5353),
            ]
        );
    }

    #[test]
    fn ip_literal_returns_at_once() {
        let r = lookup("127.0.0.1", 8099).unwrap();
        assert_eq!(r, vec!["127.0.0.1:8099".parse::<SocketAddr>().unwrap()]);
    }

    #[test]
    fn loopback_fake_dns_server() {
        let fake = UdpSocket::bind("127.0.0.1:0").unwrap();
        let addr = fake.local_addr().unwrap();
        let t = std::thread::spawn(move || {
            let mut buf = [0u8; 512];
            let (n, from) = fake.recv_from(&mut buf).unwrap();
            let id = u16::from_be_bytes([buf[0], buf[1]]);
            assert!(n > 12);
            // a stray packet with the wrong id first: the client must ignore it
            fake.send_to(&sample_response(id.wrapping_add(1)), from).unwrap();
            fake.send_to(&sample_response(id), from).unwrap();
        });
        let ips = query_server(addr, "www.example.com", Duration::from_secs(5)).unwrap();
        t.join().unwrap();
        assert_eq!(ips, vec![Ipv4Addr::new(192, 0, 2, 1), Ipv4Addr::new(192, 0, 2, 2)]);
    }

    #[test]
    fn query_times_out_when_nobody_answers() {
        let silent = UdpSocket::bind("127.0.0.1:0").unwrap();
        let e = query_server(silent.local_addr().unwrap(), "example.com", Duration::from_millis(200)).unwrap_err();
        assert_eq!(e.kind(), ErrorKind::TimedOut);
    }
}
