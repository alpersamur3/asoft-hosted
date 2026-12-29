//! The small HTTPS surface sapd needs: a plain client for the SAP setup
//! handshake and a ranged HTTP file reader for Apple's update package.
//!
//! Built directly on rustls + webpki-roots (pure Rust, cross-compiles to iOS).
//! The host's IPv6 is broken (no happy-eyeballs in a minimal client), so
//! connects prefer IPv4 addresses; the ranged reader mirrors `howett.net/
//! ranger`'s `HTTPRanger` — each read issues a `Range` request, so only the
//! bytes the SAP engine needs are downloaded.

use std::io::{Read, Seek, SeekFrom, Write};
use std::net::{SocketAddr, TcpStream};
use std::sync::Arc;
use std::time::{Duration, Instant};
use anyhow::{bail, Context};

const USER_AGENT: &str = crate::DEFAULT_USER_AGENT;
/// How much of a ranged resource to pull per request (the payload's bzip2
/// stream is read in small chunks; buffering keeps the request count low).
const READ_AHEAD: u64 = 4 << 20;
const MAX_ATTEMPTS: usize = 3;
/// Longest one socket read or write may block.
const IO_TIMEOUT: Duration = Duration::from_secs(30);
/// Longest one whole setup request (connect, TLS, send, headers, body) may take.
const REQUEST_DEADLINE: Duration = Duration::from_secs(60);
/// The same for one ranged fetch of Apple's update package (up to READ_AHEAD bytes, slow links included).
const RANGED_DEADLINE: Duration = Duration::from_secs(300);

/// Seconds with one decimal, for the log lines ("1.5").
fn secs(d: Duration) -> String {
    format!("{:.1}", d.as_secs_f64())
}

/// Host and path of a URL for the log, never the query string (it may carry device data).
fn host_path(url: &str) -> (String, String) {
    match url::Url::parse(url) {
        Ok(u) => (u.host_str().unwrap_or("?").to_string(), u.path().to_string()),
        Err(_) => ("?".to_string(), "?".to_string()),
    }
}

/// Fail once the request's deadline has passed; `bytes` is what had arrived so far.
fn check_deadline(started: Instant, deadline: Duration, bytes: usize) -> crate::Result<()> {
    let spent = started.elapsed();
    if spent >= deadline {
        bail!("deadline: {bytes} bytes in {} s", secs(spent));
    }
    Ok(())
}

/// Limit the next socket read to the shorter of the I/O timeout and what is left of the deadline.
fn arm_read_timeout(sock: &TcpStream, started: Instant, deadline: Duration) {
    let left = deadline.saturating_sub(started.elapsed());
    let t = IO_TIMEOUT.min(left).max(Duration::from_millis(1));
    let _ = sock.set_read_timeout(Some(t));
}

/// Bytes the ranged reader has transferred in this process (bodies only), for the asset fetch's report.
pub static RANGED_BYTES: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(0);

fn root_store() -> rustls::RootCertStore {
    let mut root = rustls::RootCertStore::empty();
    for ta in webpki_roots::TLS_SERVER_ROOTS.0.iter() {
        let anchor = rustls::OwnedTrustAnchor::from_subject_spki_name_constraints(
            ta.subject,
            ta.spki,
            ta.name_constraints,
        );
        root.add_server_trust_anchors(std::iter::once(anchor));
    }
    root
}

fn client_config() -> Arc<rustls::ClientConfig> {
    static CONFIG: std::sync::OnceLock<Arc<rustls::ClientConfig>> = std::sync::OnceLock::new();
    Arc::clone(CONFIG.get_or_init(|| {
        Arc::new(
            rustls::ClientConfig::builder()
                .with_safe_default_cipher_suites()
                .with_safe_default_kx_groups()
                .with_safe_default_protocol_versions()
                .expect("rustls protocol versions")
                .with_root_certificates(root_store())
                .with_no_client_auth(),
        )
    }))
}

/// Connect to `host:port`, preferring IPv4 (the host's IPv6 is unreachable and
/// a plain client has no happy-eyeballs fallback). A short per-address timeout
/// keeps a dead family from stalling the whole request.
fn connect(host: &str, port: u16, chatty: bool) -> std::io::Result<TcpStream> {
    let started = Instant::now();
    let addrs: Vec<SocketAddr> = crate::resolve::lookup(host, port)?;
    if addrs.is_empty() {
        return Err(std::io::Error::new(std::io::ErrorKind::NotFound, "no address for host"));
    }
    let mut v4: Vec<&SocketAddr> = addrs.iter().filter(|a| a.is_ipv4()).collect();
    let mut v6: Vec<&SocketAddr> = addrs.iter().filter(|a| a.is_ipv6()).collect();
    if v4.is_empty() {
        v4.append(&mut v6);
    }
    let mut last = None;
    for addr in v4 {
        match TcpStream::connect_timeout(addr, Duration::from_secs(15)) {
            Ok(s) => {
                s.set_read_timeout(Some(IO_TIMEOUT))?;
                s.set_write_timeout(Some(IO_TIMEOUT))?;
                if chatty {
                    crate::service::log(&format!("sapd: http {host}: connected to {addr} in {} s", secs(started.elapsed())));
                }
                return Ok(s);
            }
            Err(e) => last = Some(e),
        }
    }
    Err(last.unwrap_or_else(|| std::io::Error::new(std::io::ErrorKind::Other, "connect failed")))
}

struct Response {
    status: u16,
    headers: Vec<(String, String)>,
    body: Vec<u8>,
}

impl Response {
    fn header(&self, name: &str) -> Option<&str> {
        self.headers
            .iter()
            .find(|(k, _)| k.eq_ignore_ascii_case(name))
            .map(|(_, v)| v.as_str())
    }
}

/// Longest the reachability probe (resolve, connect, TLS handshake) may take.
const PROBE_DEADLINE: Duration = Duration::from_secs(30);

/// Reachability check for the host of `url`: resolve it, connect and complete the TLS handshake with
/// the same client configuration and roots as the real requests. Sends no HTTP request. A
/// TLS-intercepting firewall shows up here as the handshake's certificate error.
pub fn probe(url: &str) -> crate::Result<()> {
    let started = Instant::now();
    let parsed = url::Url::parse(url).context("parse URL")?;
    let host = parsed
        .host_str()
        .ok_or_else(|| anyhow::anyhow!("{url}: no host"))?
        .to_string();
    if parsed.scheme() != "https" {
        bail!("{url}: only https is supported");
    }
    let port = parsed.port().unwrap_or(443);
    let server_name = rustls::ServerName::try_from(host.as_str())
        .map_err(|_| anyhow::anyhow!("{url}: invalid server name"))?;
    let mut tcp = connect(&host, port, false).map_err(|e| anyhow::anyhow!("{host}: connect: {e}"))?;
    let timer = tcp.try_clone().context("clone socket")?;
    let mut conn = rustls::ClientConnection::new(client_config(), server_name)
        .map_err(|e| anyhow::anyhow!("TLS config: {e}"))?;
    while conn.is_handshaking() {
        check_deadline(started, PROBE_DEADLINE, 0)?;
        arm_read_timeout(&timer, started, PROBE_DEADLINE);
        conn.complete_io(&mut tcp)
            .map_err(|e| anyhow::anyhow!("{host}: TLS handshake: {e}"))?;
    }
    Ok(())
}

/// One HTTPS request (HTTP/1.1, `Connection: close`); returns status + body. Phase lines stay quiet.
fn request(method: &str, url: &str, extra: &[(&str, &str)], body: &[u8]) -> crate::Result<Response> {
    request_with(method, url, extra, body, false, RANGED_DEADLINE)
}

/// Like `request`; with `chatty` it logs one line per phase (connected, TLS up, headers).
/// The whole request is bounded by `deadline`.
fn request_with(
    method: &str,
    url: &str,
    extra: &[(&str, &str)],
    body: &[u8],
    chatty: bool,
    deadline: Duration,
) -> crate::Result<Response> {
    let started = Instant::now();
    let parsed = url::Url::parse(url).context("parse URL")?;
    let host = parsed
        .host_str()
        .ok_or_else(|| anyhow::anyhow!("{url}: no host"))?
        .to_string();
    let port = parsed.port().unwrap_or(443);
    if parsed.scheme() != "https" {
        bail!("{url}: only https is supported");
    }
    let path = if parsed.path().is_empty() { "/".to_string() } else { parsed.path().to_string() };
    let query = parsed.query().map(|q| format!("?{q}")).unwrap_or_default();

    let server_name = rustls::ServerName::try_from(host.as_str())
        .map_err(|_| anyhow::anyhow!("{url}: invalid server name"))?;
    let mut tcp = connect(&host, port, chatty)?;
    let timer = tcp.try_clone().context("clone socket")?;
    let mut conn = rustls::ClientConnection::new(client_config(), server_name)
        .map_err(|e| anyhow::anyhow!("TLS config: {e}"))?;
    // Finish the handshake first so its time shows on its own.
    while conn.is_handshaking() {
        check_deadline(started, deadline, 0)?;
        arm_read_timeout(&timer, started, deadline);
        conn.complete_io(&mut tcp)
            .map_err(|e| anyhow::anyhow!("TLS handshake: {e}"))?;
    }
    if chatty {
        crate::service::log(&format!("sapd: http {host}: TLS up in {} s", secs(started.elapsed())));
    }
    check_deadline(started, deadline, 0)?;
    let mut tls = rustls::Stream::new(&mut conn, &mut tcp);

    let mut head = format!(
        "{method} {path}{query} HTTP/1.1\r\nHost: {host}\r\nUser-Agent: {USER_AGENT}\r\nConnection: close\r\n"
    );
    for (k, v) in extra {
        head.push_str(&format!("{k}: {v}\r\n"));
    }
    head.push_str(&format!("Content-Length: {}\r\n\r\n", body.len()));
    tls.write_all(head.as_bytes())
        .map_err(|e| anyhow::anyhow!("send request: {e}"))?;
    if !body.is_empty() {
        tls.write_all(body).map_err(|e| anyhow::anyhow!("send body: {e}"))?;
    }
    tls.flush().ok();

    // Read the response: status line + headers, then the body per Content-Length
    // (Apple's endpoints answer with Content-Length; a chunked reply is refused).
    let mut raw = Vec::new();
    let mut buf = [0u8; 16384];
    let mut header_end: Option<usize> = None;
    while header_end.is_none() {
        check_deadline(started, deadline, raw.len())?;
        arm_read_timeout(&timer, started, deadline);
        let n = tls
            .read(&mut buf)
            .map_err(|e| anyhow::anyhow!("read response headers: {e}"))?;
        if n == 0 {
            break;
        }
        raw.extend_from_slice(&buf[..n]);
        if let Some(pos) = raw.windows(4).position(|w| w == b"\r\n\r\n") {
            header_end = Some(pos);
        }
    }
    let Some(end) = header_end else {
        bail!("no response headers from {url}");
    };
    if chatty {
        crate::service::log(&format!("sapd: http {host}: headers after {} s", secs(started.elapsed())));
    }
    let head = String::from_utf8_lossy(&raw[..end]).into_owned();
    let mut lines = head.lines();
    let status_line = lines.next().unwrap_or("");
    let status: u16 = status_line
        .split_whitespace()
        .nth(1)
        .and_then(|s| s.parse().ok())
        .ok_or_else(|| anyhow::anyhow!("{url}: bad status line {status_line:?}"))?;
    let headers: Vec<(String, String)> = lines
        .filter_map(|l| l.split_once(':').map(|(k, v)| (k.trim().to_string(), v.trim().to_string())))
        .collect();
    let mut resp = Response { status, headers, body: Vec::new() };

    if resp
        .header("transfer-encoding")
        .map(|v| v.eq_ignore_ascii_case("chunked"))
        .unwrap_or(false)
    {
        bail!("{url}: chunked responses are not supported (Apple answers with Content-Length)");
    }
    let mut body_bytes = raw[end + 4..].to_vec();
    let content_length: Option<usize> = resp.header("content-length").and_then(|v| v.trim().parse().ok());
    if let Some(len) = content_length {
        while body_bytes.len() < len {
            check_deadline(started, deadline, body_bytes.len())?;
            arm_read_timeout(&timer, started, deadline);
            let n = tls.read(&mut buf)?;
            if n == 0 {
                break;
            }
            body_bytes.extend_from_slice(&buf[..n]);
        }
        body_bytes.truncate(len);
    } else {
        // no length: read until EOF
        loop {
            check_deadline(started, deadline, body_bytes.len())?;
            arm_read_timeout(&timer, started, deadline);
            let n = tls.read(&mut buf)?;
            if n == 0 {
                break;
            }
            body_bytes.extend_from_slice(&buf[..n]);
        }
    }

    resp.body = body_bytes;
    Ok(resp)
}

/// Run `request_with` up to MAX_ATTEMPTS times, logging each attempt's outcome (host + path only).
fn attempts(method: &str, url: &str, extra: &[(&str, &str)], body: &[u8]) -> crate::Result<(u16, Vec<u8>)> {
    let (host, path) = host_path(url);
    let mut last = None;
    for attempt in 1..=MAX_ATTEMPTS {
        let t0 = Instant::now();
        match request_with(method, url, extra, body, true, REQUEST_DEADLINE) {
            Ok(resp) => {
                crate::service::log(&format!(
                    "sapd: http {method} {host} {path} -> {}, {} bytes in {} s",
                    resp.status,
                    resp.body.len(),
                    secs(t0.elapsed())
                ));
                return Ok((resp.status, resp.body));
            }
            Err(e) => {
                crate::service::log(&format!(
                    "sapd: http {method} {host} {path} failed after {} s (attempt {attempt} of {MAX_ATTEMPTS}): {e:#}",
                    secs(t0.elapsed())
                ));
                last = Some(e);
            }
        }
    }
    Err(last.unwrap_or_else(|| anyhow::anyhow!("{method} {url} failed")))
}

/// A GET with the caller's headers; returns the status and the body.
pub fn get(url: &str, extra: &[(&str, &str)]) -> crate::Result<(u16, Vec<u8>)> {
    attempts("GET", url, extra, &[])
}
/// A POST of `body` with the given content type; returns status and body.
pub fn post(url: &str, content_type: &str, body: &[u8]) -> crate::Result<(u16, Vec<u8>)> {
    attempts("POST", url, &[("Content-Type", content_type)], body)
}

/// A seekable, read-only view of a URL that fetches by byte range, buffered so
/// sequential reads coalesce into a few large requests.
pub struct RangedFile {
    url: String,
    length: u64,
    position: u64,
    /// Bytes already fetched from `buffer_start`, kept for `read`.
    buffer_start: u64,
    buffer: Vec<u8>,
}

impl RangedFile {
    /// Measure the resource (a `Range: bytes=0-0` request) and open it.
    pub fn new(url: &str) -> crate::Result<RangedFile> {
        let (host, path) = host_path(url);
        let t0 = Instant::now();
        let resp = request_with("GET", url, &[("Range", "bytes=0-0")], &[], true, REQUEST_DEADLINE).map_err(|e| {
            crate::service::log(&format!("sapd: http GET {host} {path} failed after {} s: {e:#}", secs(t0.elapsed())));
            e
        })?;
        crate::service::log(&format!(
            "sapd: http GET {host} {path} -> {}, {} bytes in {} s",
            resp.status,
            resp.body.len(),
            secs(t0.elapsed())
        ));
        let length = resp
            .header("content-range")
            .and_then(|cr| cr.rsplit('/').next())
            .and_then(|total| total.trim().parse::<u64>().ok())
            .or_else(|| resp.header("content-length").and_then(|v| v.trim().parse().ok()))
            .ok_or_else(|| anyhow::anyhow!("{url}: no content length in range probe"))?;
        Ok(RangedFile { url: url.to_string(), length, position: 0, buffer_start: 0, buffer: Vec::new() })
    }

    pub fn length(&self) -> u64 {
        self.length
    }

    fn fetch(&mut self, start: u64, end: u64) -> std::io::Result<Vec<u8>> {
        // A bound on what one process transfers by range (SAPD_FETCH_CAP_MB, default 400): the four files
        // end well before the package does, and a phone must not pull a gigabyte because an offset moved.
        let cap = std::env::var("SAPD_FETCH_CAP_MB").ok().and_then(|v| v.parse::<u64>().ok()).unwrap_or(400) << 20;
        if RANGED_BYTES.load(std::sync::atomic::Ordering::Relaxed) + (end - start + 1) > cap {
            return Err(std::io::Error::new(
                std::io::ErrorKind::Other,
                format!("ranged transfer would pass the {} MiB bound at offset {start}", cap >> 20),
            ));
        }
        let range = format!("bytes={start}-{end}");
        let t0 = Instant::now();
        let resp = request("GET", &self.url, &[("Range", &range)], &[]).map_err(|e| {
            // Fetches are numerous: only a failure gets a line.
            let (host, path) = host_path(&self.url);
            crate::service::log(&format!(
                "sapd: http GET {host} {path} failed after {} s (range {start}-{end}): {e:#}",
                secs(t0.elapsed())
            ));
            std::io::Error::new(std::io::ErrorKind::Other, format!("{e}"))
        })?;
        if resp.body.len() as u64 != end - start + 1 {
            return Err(std::io::Error::new(
                std::io::ErrorKind::UnexpectedEof,
                format!("short range fetch at {start}"),
            ));
        }
        RANGED_BYTES.fetch_add(resp.body.len() as u64, std::sync::atomic::Ordering::Relaxed);
        Ok(resp.body)
    }

    /// Make sure the buffer covers [position, position+want).
    fn fill(&mut self, want: u64) -> std::io::Result<()> {
        if self.position >= self.buffer_start
            && self.position + want <= self.buffer_start + self.buffer.len() as u64
        {
            return Ok(());
        }
        let chunk = READ_AHEAD.min(self.length.saturating_sub(self.position)).max(1);
        let end = (self.position + chunk - 1).min(self.length - 1);
        let data = self.fetch(self.position, end)?;
        self.buffer_start = self.position;
        self.buffer = data;
        Ok(())
    }
}

impl Read for RangedFile {
    fn read(&mut self, buf: &mut [u8]) -> std::io::Result<usize> {
        if self.position >= self.length {
            return Ok(0);
        }
        let want = (buf.len() as u64).min(self.length - self.position);
        self.fill(want)?;
        let off = (self.position - self.buffer_start) as usize;
        if off >= self.buffer.len() {
            return Ok(0);
        }
        let n = (self.buffer.len() - off).min(want as usize);
        buf[..n].copy_from_slice(&self.buffer[off..off + n]);
        self.position += n as u64;
        Ok(n)
    }
}

impl Seek for RangedFile {
    fn seek(&mut self, pos: SeekFrom) -> std::io::Result<u64> {
        let new = match pos {
            SeekFrom::Start(p) => p,
            SeekFrom::Current(d) => {
                if d < 0 {
                    let d = (-d) as u64;
                    if self.position < d {
                        return Err(std::io::Error::new(std::io::ErrorKind::InvalidInput, "seek before start"));
                    }
                    self.position - d
                } else {
                    self.position.saturating_add(d as u64)
                }
            }
            SeekFrom::End(d) => {
                if d < 0 {
                    let d = (-d) as u64;
                    if self.length < d {
                        return Err(std::io::Error::new(std::io::ErrorKind::InvalidInput, "seek before start"));
                    }
                    self.length - d
                } else {
                    self.length.saturating_add(d as u64)
                }
            }
        };
        self.position = new;
        Ok(new)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn secs_one_decimal() {
        assert_eq!(secs(Duration::from_millis(1540)), "1.5");
        assert_eq!(secs(Duration::from_secs(0)), "0.0");
        assert_eq!(secs(Duration::from_millis(59_960)), "60.0");
    }

    #[test]
    fn host_path_drops_query() {
        let (h, p) = host_path("https://example.com/a/b?udid=secret&x=1");
        assert_eq!(h, "example.com");
        assert_eq!(p, "/a/b");
        assert_eq!(host_path("nonsense"), ("?".to_string(), "?".to_string()));
    }

    #[test]
    fn deadline_check() {
        assert!(check_deadline(Instant::now(), REQUEST_DEADLINE, 0).is_ok());
        if let Some(old) = Instant::now().checked_sub(REQUEST_DEADLINE + Duration::from_secs(1)) {
            let e = check_deadline(old, REQUEST_DEADLINE, 42).unwrap_err().to_string();
            assert!(e.starts_with("deadline: 42 bytes in "), "{e}");
        }
    }

    #[test]
    fn probe_refused_port_fails_fast() {
        // nothing listens on port 1 of the loopback; a plain http URL is refused before any socket
        let t0 = Instant::now();
        let e = probe("https://127.0.0.1:1/").unwrap_err();
        assert!(format!("{e:#}").contains("connect"), "{e:#}");
        assert!(t0.elapsed() < Duration::from_secs(5));
        assert!(probe("http://example.com/").is_err());
        assert!(probe("not a url").is_err());
    }

    #[test]
    #[ignore = "needs the network"]
    fn probe_signer_hosts() {
        probe(crate::SAP_SETUP_URL).unwrap();
        probe(crate::SAP_CERTIFICATE_URL).unwrap();
    }

    #[test]
    fn user_agent_set() {
        assert!(!USER_AGENT.is_empty());
    }

    #[test]
    #[ignore]
    fn swcdn_range_probe() {
        let url = "https://swcdn.apple.com/content/downloads/27/34/041-98128-A_SYPWICN3KH/5dqkl4rqgbsr18yzy61yeie9g3cmjc5hiv/OSXUpd10.9.pkg";
        match request("GET", url, &[("Range", "bytes=0-0")], &[]) {
            Ok(resp) => {
                eprintln!("OK status={} cr={:?}", resp.status, resp.header("Content-Range"));
            }
            Err(e) => eprintln!("ERR: {e:#}"),
        }
    }

    #[test]
    #[ignore]
    fn bench_httpc_client_config() {
        use std::hint::black_box;
        use std::time::Instant;

        const ITERS: u64 = 100;
        let t0 = Instant::now();
        let mut acc = 0usize;
        for _ in 0..ITERS {
            let cfg = client_config();
            acc = acc.wrapping_add(Arc::strong_count(&cfg));
            black_box(&cfg);
        }
        let ms = t0.elapsed().as_secs_f64() * 1000.0;
        black_box(acc);
        println!(
            "BENCH sapd_httpc_client_config_100: {:.2} ms ({:.0} calls/s)",
            ms,
            (ITERS as f64) / (ms / 1000.0)
        );
    }
}
