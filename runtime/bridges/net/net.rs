// SPDX-License-Identifier: MIT
//! The network bridge (C: net/net.c): the frames of the guest's en0 (virtio-net, UniXNU-droidvm's DroidVMVirtioNet.c
//! and DroidVMVirtioEthernet.cpp in the kernel) to a tap device on One UI's kernel. One UI's Wi-Fi stays associated
//! (wpa_supplicant and the vendor Wi-Fi HAL are init services and keep running in a session); the tap is routed and
//! NATed through the phone's active network by net/oneios-net.sh.
//!
//! iOS configures en0 with DHCP. No DHCP server runs in a session (Android's is in the network stack app, which is
//! gone with zygote), so the bridge answers the guest's DHCP itself: one lease, the tap's host address as router, the
//! configured DNS servers.

use std::io;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, OnceLock};
use std::thread::JoinHandle;
use xh_core::bytes::be;
use xh_core::sys::{errno, strerror};

/// Called by the tap's receive thread once a minute, after its `net:` line (xnuhost: `oneios-net.sh follow`, which
/// routes the tap again when the phone's default network changed, Wi-Fi to mobile data or back). The first one set
/// stays. It must not block: the receive thread hands the guest its frames.
static MINUTE: OnceLock<Box<dyn Fn() + Send + Sync>> = OnceLock::new();

/// Sets the receive thread's minute call (MINUTE). False: one was set already.
pub fn on_minute(f: Box<dyn Fn() + Send + Sync>) -> bool {
    MINUTE.set(f).is_ok()
}

/// The longest frame (Ethernet, no FCS).
pub const FRAME_MAX: usize = 1514;

/// The guest's en0 as the bridge sees it.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct NetConfig {
    /// tap name, default "oneios0" (at most 15 bytes)
    pub ifname: String,
    /// en0's address
    pub guest_mac: [u8; 6],
    /// host byte order; defaults 192.168.77.1 / .2 / 255.255.255.0
    pub host_ip: u32,
    pub guest_ip: u32,
    pub netmask: u32,
    /// handed to iOS by the built-in DHCP answer (0: none)
    pub dns: [u32; 2],
    pub lease_s: u32,
    /// answer DHCP in the bridge (default true)
    pub dhcp: bool,
    /// answer the guest's DNS queries through the bridge's own socket (DnsRelay; xnuhost sets it for wifi=tap and
    /// wifi=cell): default false
    pub dns_relay: bool,
}

impl Default for NetConfig {
    fn default() -> NetConfig {
        NetConfig {
            ifname: "oneios0".to_owned(),
            guest_mac: [0; 6],
            host_ip: 0xc0a84d01,  // 192.168.77.1
            guest_ip: 0xc0a84d02, // 192.168.77.2
            netmask: 0xffffff00,
            dns: [0x08080808, 0x01010101], // public DNS: the phone's own resolver is netd's and is not read
            lease_s: 86400,
            dhcp: true,
            dns_relay: false,
        }
    }
}

/// Gets each frame for the guest (from the bridge's receive thread, or from send for a DHCP answer): true when the
/// guest took it, false when it was dropped (its receive ring stayed full: devices::virtio_net).
pub type RxFn = Arc<dyn Fn(&[u8]) -> bool + Send + Sync>;

/// A frame sink for the guest's en0: net's tap or fd backend, the phone's Wi-Fi (wifi::wlan), the stand-in radio.
/// Errors are positive errnos.
pub trait NetBackend: Send + Sync {
    /// A frame from the guest.
    fn send(&self, frame: &[u8]) -> Result<(), i32>;
}

/// Makes a backend with the device's receive function (`Net::open_tap` on the phone). None: no network.
pub type NetOpen = Box<dyn FnOnce(&NetConfig, RxFn) -> Option<Box<dyn NetBackend>> + Send>;

// ---- DHCP ---------------------------------------------------------------------------------------

fn checksum(data: &[u8]) -> u16 {
    let mut sum: u32 = data.chunks(2).map(|w| u32::from(w[0]) << 8 | u32::from(*w.get(1).unwrap_or(&0))).sum();
    while sum >> 16 != 0 {
        sum = (sum & 0xffff) + (sum >> 16);
    }
    !(sum as u16)
}

const MAGIC: [u8; 4] = [0x63, 0x82, 0x53, 0x63];
/// The bridge's own Ethernet address in its answers.
const HOST_MAC: [u8; 6] = [0x02, 0x4f, 0x69, 0x4f, 0x53, 0x01];

/// The DHCP reply to `frame` if it is a DHCPDISCOVER/REQUEST from the guest; None when the frame is not one.
pub fn dhcp_reply(c: &NetConfig, frame: &[u8]) -> Option<Vec<u8>> {
    // Ethernet 14, IPv4 (IHL from the header), UDP 8, BOOTP 236, magic cookie 4, options.
    if frame.len() < 14 + 20 + 8 + 240 || be::u16(frame, 12) != 0x0800 {
        return None;
    }
    let ip = &frame[14..];
    let ihl = usize::from(ip[0] & 15) * 4;
    if ip[0] >> 4 != 4 || ihl < 20 || ip[9] != 17 || frame.len() < 14 + ihl + 8 + 240 {
        return None;
    }
    let udp = &ip[ihl..];
    if be::u16(udp, 0) != 68 || be::u16(udp, 2) != 67 {
        return None;
    }
    let bootp = &udp[8..];
    if bootp[0] != 1 || bootp[1] != 1 || bootp[2] != 6 || bootp[236..240] != MAGIC {
        return None;
    }
    let mut kind = 0;
    let mut i = 240;
    while i < bootp.len() {
        match bootp[i] {
            255 => break,
            0 => i += 1,
            option => {
                if i + 2 > bootp.len() || i + 2 + usize::from(bootp[i + 1]) > bootp.len() {
                    return None;
                }
                if option == 53 && bootp[i + 1] == 1 {
                    kind = bootp[i + 2];
                }
                i += 2 + usize::from(bootp[i + 1]);
            }
        }
    }
    let answer = match kind {
        1 => 2,           // DISCOVER -> OFFER
        3 => 5,           // REQUEST -> ACK
        _ => return None, // RELEASE, INFORM, DECLINE: nothing to say
    };

    let mut options = vec![53, 1, answer];
    let mut put = |code: u8, value: u32| {
        options.extend([code, 4]);
        options.extend(value.to_be_bytes());
    };
    put(54, c.host_ip);
    put(51, c.lease_s);
    put(1, c.netmask);
    put(3, c.host_ip);
    let dns: Vec<u32> = c.dns.iter().copied().filter(|&d| d != 0).collect();
    if !dns.is_empty() {
        options.extend([6, 4 * dns.len() as u8]);
        dns.iter().for_each(|d| options.extend(d.to_be_bytes()));
    }
    options.push(255);
    let bootp_out = (240 + options.len()).max(300); // BOOTP's minimum, which some clients insist on
    let mut out = vec![0u8; 14 + 20 + 8 + bootp_out];
    // The client has no address yet: answer to broadcast, as a server does when the flag asks or always may.
    out[..6].fill(0xff);
    out[6..12].copy_from_slice(&HOST_MAC);
    out[12..14].copy_from_slice(&0x0800u16.to_be_bytes());
    {
        let oip = &mut out[14..34];
        oip[0] = 0x45;
        oip[2..4].copy_from_slice(&((20 + 8 + bootp_out) as u16).to_be_bytes());
        oip[8] = 64;
        oip[9] = 17;
        oip[12..16].copy_from_slice(&c.host_ip.to_be_bytes());
        oip[16..20].copy_from_slice(&[0xff; 4]);
        let sum = checksum(oip);
        oip[10..12].copy_from_slice(&sum.to_be_bytes());
    }
    let oudp = &mut out[34..42];
    oudp[0..2].copy_from_slice(&67u16.to_be_bytes());
    oudp[2..4].copy_from_slice(&68u16.to_be_bytes());
    oudp[4..6].copy_from_slice(&((8 + bootp_out) as u16).to_be_bytes()); // checksum 0: none (IPv4)
    let ob = &mut out[42..];
    ob[..3].copy_from_slice(&[2, 1, 6]);
    ob[4..8].copy_from_slice(&bootp[4..8]); // xid
    ob[10..12].copy_from_slice(&bootp[10..12]); // flags
    ob[16..20].copy_from_slice(&c.guest_ip.to_be_bytes()); // yiaddr
    ob[20..24].copy_from_slice(&c.host_ip.to_be_bytes()); // siaddr
    ob[28..44].copy_from_slice(&bootp[28..44]); // chaddr
    ob[236..240].copy_from_slice(&MAGIC);
    ob[240..240 + options.len()].copy_from_slice(&options);
    Some(out)
}

// ---- back ends ----------------------------------------------------------------------------------
/// The tap (or a descriptor that carries one frame per read/write) and its receive thread.
pub struct Net {
    config: NetConfig,
    fd: Arc<OwnedFd>,
    rx: RxFn,
    running: Arc<AtomicBool>,
    wake: OwnedFd,
    thread: Option<JoinHandle<()>>,
    counts: Arc<Counts>,
    /// The guest's DNS through the bridge's own socket (config.dns_relay), or None.
    relay: Option<DnsRelay>,
}

/// How far the guest's frames go, for the `net: 60 s:` line (the receive thread writes it; kind.rs says why). Every
/// field counts since the last line.
#[derive(Default)]
pub struct Counts {
    /// From the guest, by kind (kind::Kind's order): ARP, DHCP, DNS, TCP SYN, other IPv4, IPv6, other.
    from_guest: [AtomicU64; 7],
    /// DHCP requests the bridge answered, and the answers the guest took (its receive function said true).
    dhcp_answered: AtomicU64,
    dhcp_taken: AtomicU64,
    /// Frames written to the tap, writes that failed, and the last failure's errno.
    to_tap: AtomicU64,
    tap_errors: AtomicU64,
    tap_last_errno: AtomicU64,
    /// Frames read from the tap, and of them handed to the guest and dropped (its receive ring full).
    from_tap: AtomicU64,
    to_guest: AtomicU64,
    guest_dropped: AtomicU64,
    /// The frames from the tap by kind (BACK_NAMES), the last DNS error's RCODE, where they were addressed (en0's
    /// address as the guest's last frame gave it; broadcast or multicast; another address), and the checksums
    /// repair_checksums set right (IPv4 header, UDP or TCP).
    back: [AtomicU64; BACK_NAMES.len()],
    dns_last_rcode: AtomicU64,
    back_to: [AtomicU64; 3],
    repaired_ip: AtomicU64,
    repaired_l4: AtomicU64,
    /// en0's address: the source of the guest's last frame (48 bits, 0: none yet), and how often it changed.
    guest_mac: AtomicU64,
    guest_mac_changes: AtomicU64,
    /// The last ICMP unreachable from the tap, as text: who sent it, its code, the packet it quotes (kind.rs
    /// `unreachable`). Kept across lines (the last one seen), so a line says what the errors are about.
    last_unreachable: std::sync::Mutex<String>,
    /// DNS queries the relay took (DnsRelay), the answers it handed the guest, the sends that failed, and the
    /// servers it asks (text, kept across lines).
    dns_relayed: AtomicU64,
    dns_relay_answers: AtomicU64,
    dns_relay_failed: AtomicU64,
    dns_relay_servers: std::sync::Mutex<String>,
}

/// The `back:` part's kinds, in Counts::back's order.
const BACK_NAMES: [&str; 11] = [
    "arp",
    "dns answers",
    "dns empty",
    "dns errors",
    "icmp unreachable",
    "icmp other",
    "tcp",
    "udp",
    "ipv4 other",
    "ipv6",
    "other",
];

fn mac_value(bytes: &[u8]) -> u64 {
    bytes.iter().fold(0u64, |m, &b| m << 8 | u64::from(b))
}

fn mac_text(mac: u64) -> String {
    let b = mac.to_be_bytes();
    format!("{:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}", b[2], b[3], b[4], b[5], b[6], b[7])
}

impl Counts {
    fn take(a: &AtomicU64) -> u64 {
        a.swap(0, Ordering::Relaxed)
    }

    /// The line's text, and the counters back to zero. None: nothing happened since the last line.
    pub fn line(&self, seconds: u64) -> Option<String> {
        let g: Vec<u64> = self.from_guest.iter().map(Counts::take).collect();
        let (answered, taken) = (Counts::take(&self.dhcp_answered), Counts::take(&self.dhcp_taken));
        let (to_tap, errors) = (Counts::take(&self.to_tap), Counts::take(&self.tap_errors));
        let last = self.tap_last_errno.load(Ordering::Relaxed);
        let (from_tap, to_guest, dropped) =
            (Counts::take(&self.from_tap), Counts::take(&self.to_guest), Counts::take(&self.guest_dropped));
        let total: u64 = g.iter().sum();
        let (relayed, relay_answers, relay_failed) = (
            Counts::take(&self.dns_relayed),
            Counts::take(&self.dns_relay_answers),
            Counts::take(&self.dns_relay_failed),
        );
        if total == 0 && from_tap == 0 && answered == 0 && relay_answers == 0 {
            return None;
        }
        let back: Vec<u64> = self.back.iter().map(Counts::take).collect();
        let to: Vec<u64> = self.back_to.iter().map(Counts::take).collect();
        let (ip, l4) = (Counts::take(&self.repaired_ip), Counts::take(&self.repaired_l4));
        let mut tail = String::new();
        if from_tap > 0 {
            let kinds: Vec<String> =
                BACK_NAMES.iter().zip(&back).filter(|(_, n)| **n > 0).map(|(k, n)| format!("{k} {n}")).collect();
            let rcode = if back[3] > 0 {
                format!(" (last rcode {})", self.dns_last_rcode.load(Ordering::Relaxed))
            } else {
                String::new()
            };
            tail = format!(
                "; back: {}{rcode}; to en0's address {}, broadcast or multicast {}, elsewhere {}; checksums set right: \
                 ip {ip}, udp or tcp {l4}",
                kinds.join(", "),
                to[0],
                to[1],
                to[2]
            );
        }
        if back[4] > 0 {
            if let Ok(u) = self.last_unreachable.lock() {
                tail += &format!("; last unreachable: {u}");
            }
        }
        if relayed + relay_answers + relay_failed > 0 {
            let servers = self.dns_relay_servers.lock().map(|s| s.clone()).unwrap_or_default();
            tail += &format!(
                "; dns relay: {relayed} asked, {relay_answers} answered, {relay_failed} sends failed (servers {servers})"
            );
        }
        let mac = self.guest_mac.load(Ordering::Relaxed);
        if mac != 0 {
            tail += &format!("; en0 {} ({} changes)", mac_text(mac), self.guest_mac_changes.load(Ordering::Relaxed));
        }
        Some(
            format!(
                "net: {seconds} s: from the guest {total} (arp {}, dhcp {}, dns {}, tcp syn {}, ipv4 other {}, ipv6 {}, other \
                 {}); dhcp answered {answered}, taken {taken}; to the tap {to_tap} ({errors} failed{}); from the tap \
                 {from_tap}: to the guest {to_guest}, dropped {dropped}",
                g[0],
                g[1],
                g[2],
                g[3],
                g[4],
                g[5],
                g[6],
                if errors > 0 { format!(", last {}", strerror(last as i32)) } else { String::new() }
            ) + &tail,
        )
    }

    fn guest_frame(&self, frame: &[u8]) {
        if let Some(src) = frame.get(6..12).filter(|s| s[0] & 1 == 0) {
            let mac = mac_value(src);
            let was = self.guest_mac.swap(mac, Ordering::Relaxed);
            if was != 0 && was != mac {
                self.guest_mac_changes.fetch_add(1, Ordering::Relaxed);
            }
        }
        let i = match super::kind::classify(frame) {
            super::kind::Kind::Arp => 0,
            super::kind::Kind::Dhcp => 1,
            super::kind::Kind::Dns => 2,
            super::kind::Kind::TcpSyn => 3,
            super::kind::Kind::Ipv4 => 4,
            super::kind::Kind::Ipv6 => 5,
            super::kind::Kind::Other => 6,
        };
        self.from_guest[i].fetch_add(1, Ordering::Relaxed);
    }

    /// A frame from the tap: its kind and address counted, its checksums set right where they are wrong.
    fn back_frame(&self, frame: &mut [u8]) {
        use super::kind::Back;
        let i = match super::kind::classify_back(frame) {
            Back::Arp => 0,
            Back::Dns { rcode: 0, answers } if answers > 0 => 1,
            Back::Dns { rcode: 0, .. } => 2,
            Back::Dns { rcode, .. } => {
                self.dns_last_rcode.store(u64::from(rcode), Ordering::Relaxed);
                3
            }
            Back::Icmp { kind: 3 } => {
                if let (Some(u), Ok(mut last)) = (super::kind::unreachable(frame), self.last_unreachable.lock()) {
                    let what = match u.code {
                        0 => "net",
                        1 => "host",
                        3 => "port",
                        4 => "fragmentation needed",
                        9 | 10 | 13 => "prohibited",
                        _ => "other",
                    };
                    let protocol = match u.protocol {
                        6 => "tcp",
                        17 => "udp",
                        1 => "icmp",
                        _ => "ip",
                    };
                    *last = format!(
                        "from {}, code {} ({what}), about {protocol} to {}:{}",
                        super::kind::ip_text(u.from),
                        u.code,
                        super::kind::ip_text(u.to),
                        u.port
                    );
                }
                4
            }
            Back::Icmp { .. } => 5,
            Back::Tcp => 6,
            Back::Udp => 7,
            Back::Ipv4 => 8,
            Back::Ipv6 => 9,
            Back::Other => 10,
        };
        self.back[i].fetch_add(1, Ordering::Relaxed);
        let to = match frame.get(..6) {
            Some(d) if d[0] & 1 == 1 => 1,
            Some(d) if mac_value(d) == self.guest_mac.load(Ordering::Relaxed) => 0,
            _ => 2,
        };
        self.back_to[to].fetch_add(1, Ordering::Relaxed);
        let r = super::kind::repair_checksums(frame);
        if r.ip {
            self.repaired_ip.fetch_add(1, Ordering::Relaxed);
        }
        if r.l4 {
            self.repaired_l4.fetch_add(1, Ordering::Relaxed);
        }
    }
}

impl std::fmt::Debug for Net {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("Net").field("config", &self.config).finish_non_exhaustive()
    }
}

/// Seconds between two `net:` lines (a line only when something moved).
const COUNTS_PERIOD_S: u64 = 60;

fn receiver(fd: Arc<OwnedFd>, wake: OwnedFd, running: Arc<AtomicBool>, rx: RxFn, counts: Arc<Counts>) {
    let mut frame = [0u8; FRAME_MAX + 64];
    let mut fds = [
        libc::pollfd { fd: fd.as_raw_fd(), events: libc::POLLIN, revents: 0 },
        libc::pollfd { fd: wake.as_raw_fd(), events: libc::POLLIN, revents: 0 },
    ];
    let mut since = std::time::Instant::now();
    while running.load(Ordering::Acquire) {
        if since.elapsed().as_secs() >= COUNTS_PERIOD_S {
            if let Some(line) = counts.line(since.elapsed().as_secs()) {
                crate::br_info!("{line}");
            }
            if let Some(minute) = MINUTE.get() {
                minute();
            }
            since = std::time::Instant::now();
        }
        if xh_core::fd::poll_slice(&mut fds, (COUNTS_PERIOD_S * 1000) as i32, true).is_err() {
            break;
        }
        if fds[1].revents != 0 {
            break; // the bridge closes
        }
        if fds[0].revents & libc::POLLIN == 0 {
            if fds[0].revents != 0 {
                break;
            }
            continue;
        }
        // SAFETY: `frame` is a writable buffer of its length.
        let got = unsafe { libc::read(fd.as_raw_fd(), frame.as_mut_ptr().cast(), frame.len()) };
        if got > 0 {
            counts.from_tap.fetch_add(1, Ordering::Relaxed);
            counts.back_frame(&mut frame[..got as usize]);
            if rx(&frame[..got as usize]) {
                counts.to_guest.fetch_add(1, Ordering::Relaxed);
            } else {
                counts.guest_dropped.fetch_add(1, Ordering::Relaxed);
            }
        } else if got == 0 || !matches!(errno(), libc::EINTR | libc::EAGAIN) {
            break;
        }
    }
}

// ---- DNS relay ----------------------------------------------------------------------------------

/// The uplink's gateway, the relay's first server (xnuhost sets it from `oneios-net.sh`'s `gateway:` line at each `up`;
/// 0: none, as on mobile data's point-to-point links). A home router answers DNS for its network, also where it refuses
/// public servers.
static RELAY_GATEWAY: std::sync::atomic::AtomicU32 = std::sync::atomic::AtomicU32::new(0);

/// Sets the relay's gateway (None: there is none).
pub fn set_dns_gateway(ip: Option<[u8; 4]>) {
    RELAY_GATEWAY.store(ip.map_or(0, u32::from_be_bytes), Ordering::Relaxed);
}

/// A query the relay sent on: whom to answer and with which ID.
struct Pending {
    guest_mac: [u8; 6],
    router_mac: [u8; 6],
    guest_ip: [u8; 4],
    server: [u8; 4],
    port: u16,
    id: u16,
    at: std::time::Instant,
}

/// The guest's DNS over the bridge's own UDP socket (why: kind.rs `DnsQuery`). Each query goes to the uplink's gateway,
/// the server the guest asked (unless it is the tap's own address) and the configured public servers at once, under an
/// ID of the relay's; the first answer goes back to the guest as if from the server it asked, the later ones are
/// dropped. xnuhost's socket is a root process's on One UI's default network: no forwarding, no NAT, no rule of ours.
struct DnsRelay {
    sock: Arc<OwnedFd>,
    pending: Arc<std::sync::Mutex<std::collections::HashMap<u16, Pending>>>,
    next: std::sync::atomic::AtomicU32,
    public: Vec<[u8; 4]>,
    net: (u32, u32),
    running: Arc<AtomicBool>,
    wake: OwnedFd,
    thread: Option<JoinHandle<()>>,
}

/// A DNS answer longer than a frame holds goes back as its header with TC set (the guest asks again over TCP).
const RELAY_PAYLOAD_MAX: usize = FRAME_MAX - 14 - 20 - 8;
/// Queries older than this are forgotten (the guest asked again long before).
const RELAY_PENDING_S: u64 = 10;

fn sockaddr(ip: [u8; 4], port: u16) -> libc::sockaddr_in {
    // SAFETY: sockaddr_in is plain data; all zeroes is a valid value, its fields set below.
    let mut a: libc::sockaddr_in = unsafe { std::mem::zeroed() };
    a.sin_family = libc::AF_INET as libc::sa_family_t;
    a.sin_port = port.to_be();
    a.sin_addr.s_addr = u32::from_ne_bytes(ip);
    a
}

impl DnsRelay {
    fn open(c: &NetConfig, rx: RxFn, counts: Arc<Counts>) -> Option<DnsRelay> {
        // SAFETY: socket(2) with constant arguments; the descriptor is owned right after.
        let raw = unsafe { libc::socket(libc::AF_INET, libc::SOCK_DGRAM | libc::SOCK_CLOEXEC, 0) };
        if raw < 0 {
            crate::br_error!("net: dns relay off: socket: {}", strerror(errno()));
            return None;
        }
        // SAFETY: a descriptor socket(2) just gave and nothing else owns.
        let sock = Arc::new(unsafe { OwnedFd::from_raw_fd(raw) });
        let (wake_rx, wake_tx) = xh_core::fd::pipe(libc::O_CLOEXEC).ok()?;
        let pending = Arc::new(std::sync::Mutex::new(std::collections::HashMap::new()));
        let running = Arc::new(AtomicBool::new(true));
        let thread = {
            let (sock, pending, running) = (Arc::clone(&sock), Arc::clone(&pending), Arc::clone(&running));
            std::thread::Builder::new()
                .name("net-dns".into())
                .spawn(move || relay_receiver(sock, wake_rx, running, pending, rx, counts))
                .ok()?
        };
        // The first ID from the clock, so the relay's IDs are not 0, 1, 2 after every boot.
        let seed = std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map_or(0, |d| d.subsec_nanos());
        Some(DnsRelay {
            sock,
            pending,
            next: std::sync::atomic::AtomicU32::new(seed),
            public: c.dns.iter().filter(|&&d| d != 0).map(|d| d.to_be_bytes()).collect(),
            net: (c.host_ip, c.netmask),
            running,
            wake: wake_tx,
            thread: Some(thread),
        })
    }

    /// The servers for a query to `asked`: the gateway, `asked` (a unicast address off the tap's network), the
    /// configured ones; each once.
    fn servers(&self, asked: [u8; 4]) -> Vec<[u8; 4]> {
        let mut v: Vec<[u8; 4]> = Vec::with_capacity(4);
        let gateway = RELAY_GATEWAY.load(Ordering::Relaxed);
        if gateway != 0 {
            v.push(gateway.to_be_bytes());
        }
        let a = u32::from_be_bytes(asked);
        if a != 0 && asked[0] < 224 && a & self.net.1 != self.net.0 & self.net.1 {
            v.push(asked);
        }
        for d in &self.public {
            if !v.contains(d) {
                v.push(*d);
            }
        }
        v
    }

    /// Sends `q` on. False: not taken (the frame goes to the tap as it is).
    fn ask(&self, q: &super::kind::DnsQuery<'_>, counts: &Counts) -> bool {
        if q.guest_ip == [0; 4] || q.server[0] >= 224 {
            return false;
        }
        let servers = self.servers(q.server);
        if servers.is_empty() {
            return false;
        }
        let mut message = q.message.to_vec();
        let id = {
            let mut p = self.pending.lock().unwrap_or_else(|e| e.into_inner());
            if p.len() >= 256 {
                let now = std::time::Instant::now();
                p.retain(|_, v| now.duration_since(v.at).as_secs() < RELAY_PENDING_S);
            }
            let free = (0..64).map(|_| self.next.fetch_add(1, Ordering::Relaxed) as u16).find(|n| !p.contains_key(n));
            let Some(id) = free else { return false };
            p.insert(
                id,
                Pending {
                    guest_mac: q.guest_mac,
                    router_mac: q.router_mac,
                    guest_ip: q.guest_ip,
                    server: q.server,
                    port: q.port,
                    id: u16::from_be_bytes([message[0], message[1]]),
                    at: std::time::Instant::now(),
                },
            );
            id
        };
        message[..2].copy_from_slice(&id.to_be_bytes());
        let mut sent = 0;
        for s in &servers {
            let to = sockaddr(*s, 53);
            // SAFETY: a valid buffer of its length and a sockaddr_in of its size.
            let n = unsafe {
                libc::sendto(
                    self.sock.as_raw_fd(),
                    message.as_ptr().cast(),
                    message.len(),
                    libc::MSG_DONTWAIT,
                    std::ptr::addr_of!(to).cast(),
                    std::mem::size_of::<libc::sockaddr_in>() as libc::socklen_t,
                )
            };
            if n < 0 {
                counts.dns_relay_failed.fetch_add(1, Ordering::Relaxed);
            } else {
                sent += 1;
            }
        }
        if sent == 0 {
            self.pending.lock().unwrap_or_else(|e| e.into_inner()).remove(&id);
            return false;
        }
        counts.dns_relayed.fetch_add(1, Ordering::Relaxed);
        if let Ok(mut text) = counts.dns_relay_servers.lock() {
            let now = servers.iter().map(|s| super::kind::ip_text(*s)).collect::<Vec<_>>().join(", ");
            if *text != now {
                *text = now;
            }
        }
        true
    }
}

impl Drop for DnsRelay {
    fn drop(&mut self) {
        self.running.store(false, Ordering::Release);
        // SAFETY: one byte from a valid buffer: the thread sits in poll().
        let _ = unsafe { libc::write(self.wake.as_raw_fd(), [0u8].as_ptr().cast(), 1) };
        if let Some(t) = self.thread.take() {
            if t.thread().id() != std::thread::current().id() {
                let _ = t.join();
            }
        }
    }
}

/// The relay's answers: each one whose ID is pending goes to the guest under the guest's ID, from the server it asked.
fn relay_receiver(
    sock: Arc<OwnedFd>,
    wake: OwnedFd,
    running: Arc<AtomicBool>,
    pending: Arc<std::sync::Mutex<std::collections::HashMap<u16, Pending>>>,
    rx: RxFn,
    counts: Arc<Counts>,
) {
    let mut buf = [0u8; 4096];
    let mut fds = [
        libc::pollfd { fd: sock.as_raw_fd(), events: libc::POLLIN, revents: 0 },
        libc::pollfd { fd: wake.as_raw_fd(), events: libc::POLLIN, revents: 0 },
    ];
    while running.load(Ordering::Acquire) {
        // SAFETY: a valid array of two pollfds; no timeout: an answer or the wake ends the wait (no busy loop).
        if unsafe { libc::poll(fds.as_mut_ptr(), 2, -1) } < 0 {
            if errno() == libc::EINTR {
                continue;
            }
            break;
        }
        if fds[1].revents != 0 {
            break;
        }
        if fds[0].revents & libc::POLLIN == 0 {
            if fds[0].revents != 0 {
                break;
            }
            continue;
        }
        // SAFETY: sockaddr_in is plain data; recvfrom fills it.
        let mut from: libc::sockaddr_in = unsafe { std::mem::zeroed() };
        let mut from_len = std::mem::size_of::<libc::sockaddr_in>() as libc::socklen_t;
        // SAFETY: a writable buffer of its length and a sockaddr_in with its size.
        let got = unsafe {
            libc::recvfrom(
                sock.as_raw_fd(),
                buf.as_mut_ptr().cast(),
                buf.len(),
                libc::MSG_DONTWAIT,
                std::ptr::addr_of_mut!(from).cast(),
                &mut from_len,
            )
        };
        if got < 12 || u16::from_be(from.sin_port) != 53 {
            continue; // an error (EAGAIN, an ICMP error on the socket), not a DNS message, not from a server
        }
        let mut n = got as usize;
        let id = u16::from_be_bytes([buf[0], buf[1]]);
        let Some(p) = pending.lock().unwrap_or_else(|e| e.into_inner()).remove(&id) else {
            continue; // a later server's answer to a query already answered
        };
        buf[..2].copy_from_slice(&p.id.to_be_bytes());
        if n > RELAY_PAYLOAD_MAX {
            buf[2] |= 0x02; // TC
            buf[4..12].fill(0); // no question or records: the guest asks again over TCP
            n = 12;
        }
        let frame = super::kind::udp_frame(p.guest_mac, p.router_mac, (p.server, 53), (p.guest_ip, p.port), &buf[..n]);
        if rx(&frame) {
            counts.dns_relay_answers.fetch_add(1, Ordering::Relaxed);
        }
    }
}

impl Net {
    /// A backend over a descriptor that carries one frame per read/write (tests: a socketpair).
    pub fn open_fd(c: &NetConfig, fd: OwnedFd, rx: RxFn) -> io::Result<Net> {
        let (wake_rx, wake_tx) = xh_core::fd::pipe(libc::O_CLOEXEC)?;
        let fd = Arc::new(fd);
        let running = Arc::new(AtomicBool::new(true));
        let counts = Arc::new(Counts::default());
        let thread = {
            let (fd, running, rx, counts) =
                (Arc::clone(&fd), Arc::clone(&running), Arc::clone(&rx), Arc::clone(&counts));
            std::thread::Builder::new()
                .name("net-rx".into())
                .spawn(move || receiver(fd, wake_rx, running, rx, counts))?
        };
        let relay = if c.dns_relay { DnsRelay::open(c, Arc::clone(&rx), Arc::clone(&counts)) } else { None };
        Ok(Net { config: c.clone(), fd, rx, running, wake: wake_tx, thread: Some(thread), counts, relay })
    }

    /// Opens the tap (does not configure addresses or routes: net/oneios-net.sh does) and starts the receive thread,
    /// which calls rx for each frame for the guest. Needs root. None: the reason is logged.
    pub fn open_tap(c: &NetConfig, rx: RxFn) -> Option<Net> {
        let open = |path: &str| std::fs::OpenOptions::new().read(true).write(true).open(path).map(OwnedFd::from);
        let fd = match open("/dev/net/tun").or_else(|_| open("/dev/tun")) {
            // Android's node is /dev/tun
            Ok(fd) => fd,
            Err(e) => {
                crate::br_error!("net: off: /dev/tun: {}", xh_core::sys::error_text(&e));
                return None;
            }
        };
        const TUNSETIFF: u32 = xh_core::ioctl::iow(b'T', 202, 4); // _IOW('T', 202, int)
        const IFF_TAP: i16 = 0x0002;
        const IFF_NO_PI: i16 = 0x1000;
        #[repr(C)]
        struct IfReq {
            name: [u8; 16],
            flags: i16,
            _pad: [u8; 22],
        }
        let mut request = IfReq { name: [0; 16], flags: IFF_TAP | IFF_NO_PI, _pad: [0; 22] };
        let name = crate::log::truncate(&c.ifname, 15).as_bytes();
        request.name[..name.len()].copy_from_slice(name);
        // SAFETY: TUNSETIFF reads and writes a struct ifreq (40 bytes), which IfReq is.
        if unsafe { xh_core::ioctl::ioctl(fd.as_raw_fd(), TUNSETIFF, &mut request) }.is_err() {
            crate::br_error!("net: off: TUNSETIFF {}: {}", c.ifname, strerror(errno()));
            return None;
        }
        let n = Net::open_fd(c, fd, rx).ok()?;
        crate::br_info!(
            "net: on: tap {} (run net/oneios-net.sh up to route it){}",
            xh_core::text::nul_text(&request.name),
            if n.relay.is_some() { "; dns relay on (the gateway, then the configured servers)" } else { "" }
        );
        Some(n)
    }

    /// `open_tap` as a [`NetOpen`] for the virtio-net device.
    pub fn tap_opener() -> NetOpen {
        Box::new(|c, rx| Net::open_tap(c, rx).map(|n| Box::new(n) as Box<dyn NetBackend>))
    }
}

impl NetBackend for Net {
    /// A frame from the guest. DHCP requests are answered here when the config says dhcp.
    fn send(&self, frame: &[u8]) -> Result<(), i32> {
        if frame.len() < 14 || frame.len() > FRAME_MAX {
            return Err(libc::EINVAL);
        }
        self.counts.guest_frame(frame);
        if self.config.dhcp {
            if let Some(reply) = dhcp_reply(&self.config, frame) {
                self.counts.dhcp_answered.fetch_add(1, Ordering::Relaxed);
                if (self.rx)(&reply) {
                    self.counts.dhcp_taken.fetch_add(1, Ordering::Relaxed);
                }
                return Ok(());
            }
        }
        if let (Some(relay), Some(q)) = (self.relay.as_ref(), super::kind::dns_query(frame)) {
            if relay.ask(&q, &self.counts) {
                return Ok(());
            }
        }
        // SAFETY: `frame` is a readable buffer of its length.
        if unsafe { libc::write(self.fd.as_raw_fd(), frame.as_ptr().cast(), frame.len()) } < 0 {
            let e = errno();
            self.counts.tap_errors.fetch_add(1, Ordering::Relaxed);
            self.counts.tap_last_errno.store(e as u64, Ordering::Relaxed);
            return Err(e);
        }
        self.counts.to_tap.fetch_add(1, Ordering::Relaxed);
        Ok(())
    }
}

impl Drop for Net {
    fn drop(&mut self) {
        self.running.store(false, Ordering::Release);
        // SAFETY: one byte from a valid buffer: the thread sits in poll().
        let _ = unsafe { libc::write(self.wake.as_raw_fd(), [0u8].as_ptr().cast(), 1) };
        if let Some(t) = self.thread.take() {
            // The last owner may be a frame handed up by the receive thread itself: it ends by itself then.
            if t.thread().id() != std::thread::current().id() {
                let _ = t.join();
            }
        }
    }
}

#[cfg(test)]
mod counts_tests {
    use super::*;

    fn frame(dst: [u8; 6], src: [u8; 6], ethertype: u16) -> Vec<u8> {
        let mut f = dst.to_vec();
        f.extend_from_slice(&src);
        f.extend_from_slice(&ethertype.to_be_bytes());
        f.extend_from_slice(&[0; 28]);
        f
    }

    // The `net:` line says what came back from the tap, where it was addressed, and en0's address.
    #[test]
    fn back_line() {
        const EN0: [u8; 6] = [2, 0xd7, 0x37, 0x8a, 0x92, 0x20];
        const TAP: [u8; 6] = [0x5e, 1, 2, 3, 4, 5];
        let c = Counts::default();
        c.guest_frame(&frame([0xff; 6], EN0, 0x0806));
        let mut arp_reply = frame(EN0, TAP, 0x0806);
        c.back_frame(&mut arp_reply);
        let mut broadcast = frame([0xff; 6], TAP, 0x0806);
        c.back_frame(&mut broadcast);
        let mut elsewhere = frame([2, 0, 0, 0, 0, 9], TAP, 0x86dd);
        c.back_frame(&mut elsewhere);
        c.from_tap.fetch_add(3, Ordering::Relaxed);
        let line = c.line(60).unwrap();
        assert!(line.contains("from the guest 1 (arp 1,"), "{line}");
        let back = "; back: arp 2, ipv6 1; to en0's address 1, broadcast or multicast 1, elsewhere 1;";
        assert!(line.contains(back), "{line}");
        assert!(line.contains("checksums set right: ip 0, udp or tcp 0; en0 02:d7:37:8a:92:20 (0 changes)"), "{line}");
        // The counters start again; en0's address stays, and a new one counts as a change.
        c.guest_frame(&frame([0xff; 6], [2, 1, 1, 1, 1, 1], 0x0806));
        let line = c.line(60).unwrap();
        assert!(!line.contains("back:"), "{line}");
        assert!(line.ends_with("; en0 02:01:01:01:01:01 (1 changes)"), "{line}");
    }

    // An ICMP unreachable says who sent it and about what; the relay's counts and servers.
    #[test]
    fn unreachable_and_relay_line() {
        use crate::net::kind::udp_frame;
        let c = Counts::default();
        let quoted = udp_frame([0; 6], [0; 6], ([192, 168, 77, 2], 50000), ([8, 8, 8, 8], 53), &[0; 12]);
        let mut ip = vec![0x45, 0, 0, 0, 0, 0, 0x40, 0, 64, 1, 0, 0, 8, 8, 8, 8, 192, 168, 77, 2];
        ip.extend_from_slice(&[3, 3, 0, 0, 0, 0, 0, 0]);
        ip.extend_from_slice(&quoted[14..14 + 28]);
        let total = ip.len() as u16;
        ip[2..4].copy_from_slice(&total.to_be_bytes());
        let mut f = frame([2, 0xd7, 0, 0, 0, 1], [0x5e, 1, 2, 3, 4, 5], 0x0800);
        f.truncate(14);
        f.extend_from_slice(&ip);
        c.back_frame(&mut f);
        c.from_tap.fetch_add(1, Ordering::Relaxed);
        c.dns_relayed.fetch_add(3, Ordering::Relaxed);
        c.dns_relay_answers.fetch_add(2, Ordering::Relaxed);
        *c.dns_relay_servers.lock().unwrap() = "192.168.1.254, 8.8.8.8".to_owned();
        let line = c.line(60).unwrap();
        assert!(line.contains("; last unreachable: from 8.8.8.8, code 3 (port), about udp to 8.8.8.8:53"), "{line}");
        assert!(
            line.contains("; dns relay: 3 asked, 2 answered, 0 sends failed (servers 192.168.1.254, 8.8.8.8)"),
            "{line}"
        );
    }
}
