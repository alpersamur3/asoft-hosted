//! The HTTP surface: `POST /sign` answers the AMS Mescal signing requests from
//! the store daemons with the SAP signature; `GET /healthz` is the heartbeat
//! the boot evidence can check. Listens on the loopback address only
//! (`127.0.0.1:8099`) — sapd is meant to be reached from the phone's own
//! processes, never from another machine.
//!
//! The signer is built lazily behind a lock (the first `/sign` may have to do
//! the SAP setup handshake if the warm-up before Wi-Fi failed). A failed sign
//! drops the signer so the next request rebuilds it — the reference `signer.go`
//! `get`/`drop` behaviour.

use crate::signer::{Config, Signer};
use anyhow::Context;
use std::io::{Read, Write};
use std::net::{TcpListener, TcpStream};
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Mutex, MutexGuard};

pub const LISTEN_ADDR: &str = "127.0.0.1:8099";
/// Most connection handler threads at once; more get a 503 right away.
const MAX_HANDLERS: usize = 16;
const MAX_BODY: usize = 1 << 20;

pub struct Service {
    config: Config,
    home_override: Option<std::path::PathBuf>,
    signer: Mutex<Option<Signer>>,
}

impl Service {
    pub fn new(config: Config, home_override: Option<std::path::PathBuf>) -> Service {
        Service { config, home_override, signer: Mutex::new(None) }
    }

    /// Build the signer if absent (the SAP setup handshake talks to Apple).
    fn get_signer(&self) -> crate::Result<MutexGuard<'_, Option<Signer>>> {
        let mut guard = self
            .signer
            .lock()
            .map_err(|_| anyhow::anyhow!("signer lock poisoned"))?;
        if guard.is_none() {
            let signer = Signer::new(&self.config, self.home_override.clone())?;
            *guard = Some(signer);
        }
        Ok(guard)
    }

    fn drop_signer(&self) {
        if let Ok(mut guard) = self.signer.lock() {
            *guard = None;
        }
    }

    /// Sign `body`, dropping and rebuilding the signer once if a sign fails
    /// (the emulator may be wedged after a bad handshake).
    fn sign(&self, body: &[u8]) -> crate::Result<Vec<u8>> {
        match self.try_sign(body) {
            Ok(sig) => Ok(sig),
            Err(first) => {
                self.drop_signer();
                self.try_sign(body).map_err(|_| first)
            }
        }
    }

    fn try_sign(&self, body: &[u8]) -> crate::Result<Vec<u8>> {
        let mut guard = self.get_signer()?;
        let signer = guard
            .as_mut()
            .ok_or_else(|| anyhow::anyhow!("signer unavailable"))?;
        signer.sign(body)
    }

    /// The warm-up: build the signer in the background so the first real
    /// request is fast, retrying until it works (the network may come up well
    /// after sapd starts). The lock is only held while a build is running,
    /// never while sleeping between tries. A `/sign` that arrives meanwhile
    /// still builds the signer lazily.
    fn warm(service: Arc<Self>) {
        std::thread::spawn(move || {
            let mut tries: u32 = 0;
            loop {
                tries += 1;
                if tries <= 6 || tries % 10 == 0 {
                    log(&format!("sapd: signer setup try {tries} starts"));
                }
                // The guard is dropped right here, before any sleep.
                let result = service.get_signer().map(|_| ());
                match result {
                    Ok(()) => {
                        log("sapd: signer ready");
                        if tries > 1 {
                            log(&format!("sapd: signer setup took {tries} tries"));
                        }
                        return;
                    }
                    Err(e) => {
                        let delay = retry_delay_secs(tries);
                        if tries <= 6 || tries % 10 == 0 {
                            log(&format!("sapd: signer setup failed (try {tries}, next in {delay} s): {e:#}"));
                        }
                        std::thread::sleep(std::time::Duration::from_secs(delay));
                    }
                }
            }
        });
    }

    /// Serve until the process is stopped. The listener is bound to the
    /// loopback address; every connection is handled on its own thread so a
    /// `/sign` waiting for the signer cannot block other requests.
    pub fn serve(self) -> crate::Result<()> {
        let listener = TcpListener::bind(LISTEN_ADDR).context("bind 127.0.0.1:8099")?;
        log(&format!("sapd: listening on {LISTEN_ADDR}"));
        let service = Arc::new(self);
        Self::warm(Arc::clone(&service));
        for stream in listener.incoming() {
            match stream {
                Ok(stream) => {
                    if ACTIVE_HANDLERS.fetch_add(1, Ordering::SeqCst) >= MAX_HANDLERS {
                        ACTIVE_HANDLERS.fetch_sub(1, Ordering::SeqCst);
                        let mut stream = stream;
                        let _ = stream.set_write_timeout(Some(std::time::Duration::from_secs(2)));
                        let _ = service.respond(&mut stream, 503, b"busy");
                        continue;
                    }
                    let svc = Arc::clone(&service);
                    let spawned = std::thread::Builder::new().name("sapd-conn".into()).spawn(move || {
                        let _slot = HandlerSlot;
                        let _ = svc.handle(stream);
                    });
                    if let Err(e) = spawned {
                        // The closure (and the slot guard in it) never ran.
                        ACTIVE_HANDLERS.fetch_sub(1, Ordering::SeqCst);
                        log(&format!("sapd: cannot start a handler thread: {e}"));
                    }
                }
                Err(e) => log(&format!("sapd: accept error: {e}")),
            }
        }
        Ok(())
    }

    fn handle(&self, mut stream: TcpStream) -> crate::Result<()> {
        stream.set_read_timeout(Some(std::time::Duration::from_secs(35)))?;
        let mut request = Vec::new();
        let mut buf = [0u8; 4096];
        // Read until the headers end; then the Content-Length body.
        let header_end = loop {
            let n = stream.read(&mut buf)?;
            if n == 0 {
                return Ok(());
            }
            request.extend_from_slice(&buf[..n]);
            if let Some(pos) = find_header_end(&request) {
                break pos;
            }
            if request.len() > 1 << 20 {
                return self.respond(&mut stream, 431, b"Request too large");
            }
        };

        let head = String::from_utf8_lossy(&request[..header_end]).into_owned();
        let mut lines = head.lines();
        let request_line = lines.next().unwrap_or("").to_string();
        let mut content_length = 0usize;
        for line in lines {
            if let Some((k, v)) = line.split_once(':') {
                if k.eq_ignore_ascii_case("content-length") {
                    content_length = v.trim().parse().unwrap_or(0);
                }
            }
        }
        if content_length > MAX_BODY {
            return self.respond(&mut stream, 413, b"Body too large");
        }
        // Read the body (headers are followed by \r\n\r\n).
        let body_start = header_end + 4;
        while request.len() < body_start + content_length {
            let n = stream.read(&mut buf)?;
            if n == 0 {
                break;
            }
            request.extend_from_slice(&buf[..n]);
        }
        let body = &request[body_start..(body_start + content_length).min(request.len())];

        let mut parts = request_line.split_whitespace();
        let method = parts.next().unwrap_or("").to_string();
        let path = parts.next().unwrap_or("").to_string();

        let (route, query) = split_target(&path);
        match (method.as_str(), route) {
            ("POST", "/sign") => match self.sign(body) {
                Ok(sig) => {
                    log(&format!("sign({} bytes) -> signature {} bytes", body.len(), sig.len()));
                    self.respond_bytes(&mut stream, 200, "application/octet-stream", &sig)
                }
                Err(e) => {
                    log(&format!("sign({} bytes) failed: {e:#}", body.len()));
                    self.respond(&mut stream, 500, format!("{e:#}").as_bytes())
                }
            },
            ("GET", "/healthz") => self.respond(&mut stream, 200, b"ok\n"),
            ("POST", "/hooklog") => {
                for line in hooklog_lines(query, body) {
                    log(&line);
                }
                self.respond(&mut stream, 200, b"ok\n")
            }
            ("GET", "/hello") => {
                // The store daemons are sandboxed and may not reach the
                // console; sapd is not, so it prints the line for them.
                log(&hello_line(query));
                self.respond(&mut stream, 200, b"ok\n")
            }
            _ => self.respond(&mut stream, 404, b"not found"),
        }
    }

    fn respond(&self, stream: &mut TcpStream, status: u16, body: &[u8]) -> crate::Result<()> {
        self.respond_bytes(stream, status, "text/plain", body)
    }

    fn respond_bytes(&self, stream: &mut TcpStream, status: u16, content_type: &str, body: &[u8]) -> crate::Result<()> {
        let reason = match status {
            200 => "OK",
            404 => "Not Found",
            413 => "Payload Too Large",
            431 => "Request Header Fields Too Large",
            500 => "Internal Server Error",
            503 => "Service Unavailable",
            _ => "Error",
        };
        let head = format!(
            "HTTP/1.1 {status} {reason}\r\nContent-Type: {content_type}\r\nContent-Length: {}\r\nConnection: close\r\n\r\n",
            body.len()
        );
        stream.write_all(head.as_bytes())?;
        stream.write_all(body)?;
        stream.flush()?;
        Ok(())
    }
}

fn find_header_end(request: &[u8]) -> Option<usize> {
    request.windows(4).position(|w| w == b"\r\n\r\n")
}

/// Delay before the next signer setup try: 5, 10, 20, 30 s, then 30 s for ever.
fn retry_delay_secs(tries: u32) -> u64 {
    match tries {
        0 | 1 => 5,
        2 => 10,
        3 => 20,
        _ => 30,
    }
}

/// Count of connection handler threads running; capped at `MAX_HANDLERS`.
static ACTIVE_HANDLERS: AtomicUsize = AtomicUsize::new(0);

/// Releases one handler slot when the handler thread ends (also on a panic).
struct HandlerSlot;

impl Drop for HandlerSlot {
    fn drop(&mut self) {
        ACTIVE_HANDLERS.fetch_sub(1, Ordering::SeqCst);
    }
}

/// Split a request target into the path and the query string (without `?`).
fn split_target(target: &str) -> (&str, &str) {
    target.split_once('?').unwrap_or((target, ""))
}

/// The value of `key` in a query string, if present (no percent-decoding).
fn query_param<'a>(query: &'a str, key: &str) -> Option<&'a str> {
    query.split('&').find_map(|kv| {
        let (k, v) = kv.split_once('=')?;
        (k == key).then_some(v)
    })
}

/// A hook name for the log: at most 64 characters of `[A-Za-z0-9._-]`, the
/// rest replaced by `_`; `?` when missing.
fn sanitize_name(raw: Option<&str>) -> String {
    let s: String = raw
        .unwrap_or("")
        .chars()
        .take(64)
        .map(|c| if c.is_ascii_alphanumeric() || matches!(c, '.' | '_' | '-') { c } else { '_' })
        .collect();
    if s.is_empty() { "?".to_string() } else { s }
}

/// A pid for the log: digits only, at most 10; `?` when missing.
fn sanitize_pid(raw: Option<&str>) -> String {
    let s: String = raw.unwrap_or("").chars().filter(|c| c.is_ascii_digit()).take(10).collect();
    if s.is_empty() { "?".to_string() } else { s }
}

/// Most body bytes of `POST /hooklog` that are used, and the line limits.
const HOOKLOG_MAX_BYTES: usize = 4096;
const HOOKLOG_MAX_LINES: usize = 32;
const HOOKLOG_MAX_CHARS: usize = 300;

/// The log lines for `POST /hooklog?name=NAME&pid=PID`: the first 4096 body
/// bytes split on `\n`, at most 32 non-empty lines, each at most 300 characters
/// with everything outside printable ASCII replaced by `?` (a trailing `\r` is
/// dropped). Formatted as `hook NAME[PID]: LINE`.
fn hooklog_lines(query: &str, body: &[u8]) -> Vec<String> {
    let name = sanitize_name(query_param(query, "name"));
    let pid = sanitize_pid(query_param(query, "pid"));
    let body = &body[..body.len().min(HOOKLOG_MAX_BYTES)];
    let mut out = Vec::new();
    for raw in body.split(|&b| b == b'\n') {
        let raw = raw.strip_suffix(b"\r").unwrap_or(raw);
        if raw.is_empty() {
            continue;
        }
        let text: String = raw
            .iter()
            .take(HOOKLOG_MAX_CHARS)
            .map(|&b| if (0x20..=0x7e).contains(&b) { b as char } else { '?' })
            .collect();
        out.push(format!("hook {name}[{pid}]: {text}"));
        if out.len() >= HOOKLOG_MAX_LINES {
            break;
        }
    }
    out
}

/// The log line for `GET /hello?name=NAME&pid=PID`.
fn hello_line(query: &str) -> String {
    format!(
        "sapd: hook loaded in {} (pid {})",
        sanitize_name(query_param(query, "name")),
        sanitize_pid(query_param(query, "pid"))
    )
}

/// The one log line format the boot evidence greps for.
///
/// `eprintln!` reaches the service manager's per-service file
/// (`/private/var/oneios/log/sapd.log`), which no `oneios-tool phone` command can read. On the phone
/// the line is also mirrored to the kernel console (`/dev/console`), so it surfaces in
/// `oneios-tool phone log` / `xnuhost.log` as a `guest ...` line (the same path the guest's own serial
/// output takes). Best-effort: a missing or unwritable console never blocks a sign. The console handle
/// is opened once and cached. See docs/sapd.md, "Reading sapd's output".
pub fn log(line: &str) {
    eprintln!("{line}");
    #[cfg(target_os = "ios")]
    console_mirror(line);
}

/// Append one line to the kernel console, best-effort. iOS only; the host build logs to stderr alone.
#[cfg(target_os = "ios")]
fn console_mirror(line: &str) {
    use std::fs::OpenOptions;
    use std::io::Write;
    use std::sync::{Mutex, OnceLock};
    static CONSOLE: OnceLock<Option<Mutex<std::fs::File>>> = OnceLock::new();
    let console = CONSOLE.get_or_init(|| OpenOptions::new().write(true).open("/dev/console").ok().map(Mutex::new));
    if let Some(console) = console {
        if let Ok(mut file) = console.lock() {
            let _ = writeln!(file, "{line}");
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn header_end_found() {
        let req = b"POST /sign HTTP/1.1\r\nContent-Length: 3\r\n\r\nabc";
        assert_eq!(find_header_end(req), Some(38));
        assert_eq!(find_header_end(b"no end here"), None);
    }

    #[test]
    fn target_split_tolerates_query() {
        assert_eq!(split_target("/hello?name=a&pid=1"), ("/hello", "name=a&pid=1"));
        assert_eq!(split_target("/healthz"), ("/healthz", ""));
        assert_eq!(split_target("/sign?x"), ("/sign", "x"));
    }

    #[test]
    fn hello_sanitizer() {
        assert_eq!(hello_line("name=storedownloadd&pid=412"), "sapd: hook loaded in storedownloadd (pid 412)");
        assert_eq!(hello_line(""), "sapd: hook loaded in ? (pid ?)");
        assert_eq!(hello_line("name=&pid=abc"), "sapd: hook loaded in ? (pid ?)");
        assert_eq!(hello_line("name=a b/c%0d%0a.d-e_f&pid=1x2"), "sapd: hook loaded in a_b_c_0d_0a.d-e_f (pid 12)");
        let long = format!("name={}&pid={}", "n".repeat(100), "9".repeat(20));
        assert_eq!(hello_line(&long), format!("sapd: hook loaded in {} (pid {})", "n".repeat(64), "9".repeat(10)));
        assert_eq!(sanitize_name(Some("\u{e9}\u{e9}")), "__");
    }

    #[test]
    fn hooklog_formatting() {
        let l = hooklog_lines("name=appstored&pid=77", b"one\r\n\r\ntwo\n\nthree");
        assert_eq!(l, vec!["hook appstored[77]: one", "hook appstored[77]: two", "hook appstored[77]: three"]);
        // control and non-ASCII bytes become '?'
        let l = hooklog_lines("name=x&pid=1", b"a\tb\x1b[0m\xc3\xa9\x7f\n");
        assert_eq!(l, vec!["hook x[1]: a?b?[0m???"]);
        // missing parts
        assert_eq!(hooklog_lines("", b"hi"), vec!["hook ?[?]: hi"]);
        // line length limit
        let long = vec![b'x'; 500];
        let l = hooklog_lines("name=x&pid=1", &long);
        assert_eq!(l[0].len(), "hook x[1]: ".len() + 300);
        // at most 32 lines
        let many: Vec<u8> = (0..50).flat_map(|i| format!("l{i}\n").into_bytes()).collect();
        let l = hooklog_lines("name=x&pid=1", &many);
        assert_eq!(l.len(), 32);
        assert_eq!(l[31], "hook x[1]: l31");
        // only the first 4096 bytes are used
        let mut big = vec![b'a'; 4096];
        big.extend_from_slice(b"\nnever seen\n");
        let l = hooklog_lines("name=x&pid=1", &big);
        assert_eq!(l.len(), 1);
        assert_eq!(l[0].len(), "hook x[1]: ".len() + 300);
        assert!(hooklog_lines("name=x&pid=1", b"").is_empty());
    }

    #[test]
    fn retry_delays() {
        let d: Vec<u64> = (1..=7).map(retry_delay_secs).collect();
        assert_eq!(d, vec![5, 10, 20, 30, 30, 30, 30]);
    }

    #[test]
    fn loopback_constant() {
        assert!(LISTEN_ADDR.starts_with("127.0.0.1:"));
    }
}
