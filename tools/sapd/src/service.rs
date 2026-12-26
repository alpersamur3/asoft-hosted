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
use std::sync::{Arc, Condvar, Mutex};
use std::time::Duration;

pub const LISTEN_ADDR: &str = "127.0.0.1:8099";
const MAX_BODY: usize = 1 << 20;
const WARM_WAIT_TIMEOUT: Duration = Duration::from_secs(95);

struct SignerState {
    signer: Option<Signer>,
    warming: bool,
}

enum SignError {
    Warming,
    Unavailable(anyhow::Error),
    Sign(anyhow::Error),
}

struct WarmingGuard<'a> {
    service: &'a Service,
    armed: bool,
}

impl<'a> WarmingGuard<'a> {
    fn new(service: &'a Service) -> Self {
        Self { service, armed: true }
    }

    fn disarm(&mut self) {
        self.armed = false;
    }
}

impl Drop for WarmingGuard<'_> {
    fn drop(&mut self) {
        if self.armed {
            if let Ok(mut guard) = self.service.state.lock() {
                guard.warming = false;
                self.service.ready.notify_all();
            }
        }
    }
}

pub struct Service {
    config: Config,
    home_override: Option<std::path::PathBuf>,
    state: Mutex<SignerState>,
    ready: Condvar,
}

impl Service {
    pub fn new(config: Config, home_override: Option<std::path::PathBuf>) -> Service {
        Service {
            config,
            home_override,
            state: Mutex::new(SignerState { signer: None, warming: false }),
            ready: Condvar::new(),
        }
    }

    fn is_ready(&self) -> bool {
        self.state.lock().map(|g| g.signer.is_some()).unwrap_or(false)
    }

    /// Ensure the signer is built without holding the state mutex across the
    /// slow Unicorn/network SAP setup handshake. Concurrent callers coalesce
    /// onto `ready` instead of spawning duplicate Unicorn instances or stalling
    /// `/healthz`.
    fn ensure_signer_warm(&self, wait_timeout: Duration) -> Result<(), SignError> {
        {
            let guard =
                self.state.lock().map_err(|_| SignError::Unavailable(anyhow::anyhow!("signer lock poisoned")))?;
            if guard.signer.is_some() {
                return Ok(());
            }
            if guard.warming {
                let (guard, timed_out) = self
                    .ready
                    .wait_timeout_while(guard, wait_timeout, |s| s.signer.is_none() && s.warming)
                    .map_err(|_| SignError::Unavailable(anyhow::anyhow!("signer lock poisoned")))?;
                if guard.signer.is_some() {
                    return Ok(());
                }
                if timed_out.timed_out() || guard.warming {
                    return Err(SignError::Warming);
                }
                return Err(SignError::Unavailable(anyhow::anyhow!("signer warm-up did not complete")));
            }
            // No other thread is warming; claim the warm slot and release the lock before
            // running Signer::new().
            let mut guard = guard;
            guard.warming = true;
        }

        let mut warm_guard = WarmingGuard::new(self);
        let built = Signer::new(&self.config, self.home_override.clone());
        let mut guard =
            self.state.lock().map_err(|_| SignError::Unavailable(anyhow::anyhow!("signer lock poisoned")))?;
        guard.warming = false;
        warm_guard.disarm();
        match built {
            Ok(signer) => {
                guard.signer = Some(signer);
                self.ready.notify_all();
                Ok(())
            }
            Err(e) => {
                self.ready.notify_all();
                Err(SignError::Unavailable(e))
            }
        }
    }

    /// Sign `body`. If a previously ready signer fails to sign (e.g. wedged
    /// emulator session), drop and rebuild it once; if the initial warm-up
    /// itself failed or is still in progress, fail fast with 503 without
    /// running a second back-to-back `Signer::new()`.
    fn sign(&self, body: &[u8]) -> Result<Vec<u8>, SignError> {
        self.ensure_signer_warm(WARM_WAIT_TIMEOUT)?;
        match self.sign_with_ready(body) {
            Ok(sig) => Ok(sig),
            Err(SignError::Sign(first)) => {
                if let Ok(mut guard) = self.state.lock() {
                    guard.signer = None;
                }
                self.ensure_signer_warm(WARM_WAIT_TIMEOUT)?;
                self.sign_with_ready(body).map_err(|_| SignError::Sign(first))
            }
            Err(other) => Err(other),
        }
    }

    fn sign_with_ready(&self, body: &[u8]) -> Result<Vec<u8>, SignError> {
        let mut guard =
            self.state.lock().map_err(|_| SignError::Unavailable(anyhow::anyhow!("signer lock poisoned")))?;
        let Some(signer) = guard.signer.as_mut() else {
            return Err(SignError::Warming);
        };
        signer.sign(body).map_err(SignError::Sign)
    }

    /// On iOS, `getaddrinfo()` blocks for 60 s inside `dnssd_clientstub` if called
    /// before `mDNSResponder` is accepting connections, stalling `guard.warming`
    /// even after Wi-Fi comes up. Wait briefly for `/var/run/mDNSResponder` to
    /// accept a socket connection before starting the first warm-up attempt.
    #[cfg(target_os = "ios")]
    fn wait_for_dns_ready() {
        use std::os::unix::net::UnixStream;
        for _ in 0..45 {
            if UnixStream::connect("/var/run/mDNSResponder").is_ok() {
                return;
            }
            std::thread::sleep(Duration::from_secs(1));
        }
    }

    #[cfg(not(target_os = "ios"))]
    fn wait_for_dns_ready() {}

    /// The warm-up: build the signer in the background so the first real
    /// request is fast. sapd starts early, often before Wi-Fi/DNS is up, so
    /// wait for mDNSResponder and retry with short backoff until Wi-Fi is ready
    /// and the SAP setup handshake succeeds.
    fn warm(service: Arc<Self>) {
        std::thread::spawn(move || {
            Self::wait_for_dns_ready();
            for attempt in 1..=90u32 {
                match service.ensure_signer_warm(WARM_WAIT_TIMEOUT) {
                    Ok(()) => {
                        log("sapd: signer ready");
                        return;
                    }
                    Err(SignError::Warming) => {
                        std::thread::sleep(Duration::from_secs(1));
                    }
                    Err(SignError::Unavailable(e)) | Err(SignError::Sign(e)) => {
                        if attempt == 1 || attempt % 10 == 0 {
                            log(&format!("warning: signer warm-up attempt {attempt} failed (will retry): {e:#}"));
                        }
                        std::thread::sleep(Duration::from_secs(3));
                    }
                }
            }
            log("warning: signer warm-up exhausted retries (will retry on first request)");
        });
    }

    /// Serve until the process is stopped. The listener is bound to the
    /// loopback address; each accepted connection runs on its own thread so
    /// `/healthz` and concurrent `/sign` clients do not stall behind one
    /// connection's read/handshake.
    pub fn serve(self) -> crate::Result<()> {
        let listener = TcpListener::bind(LISTEN_ADDR).context("bind 127.0.0.1:8099")?;
        log(&format!("sapd: listening on {LISTEN_ADDR}"));
        let service = Arc::new(self);
        Self::warm(Arc::clone(&service));
        for stream in listener.incoming() {
            match stream {
                Ok(stream) => {
                    let svc = Arc::clone(&service);
                    std::thread::spawn(move || {
                        let _ = svc.handle(stream);
                    });
                }
                Err(e) => log(&format!("sapd: accept error: {e}")),
            }
        }
        Ok(())
    }

    fn handle(&self, mut stream: TcpStream) -> crate::Result<()> {
        stream.set_read_timeout(Some(std::time::Duration::from_secs(60)))?;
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

        match (method.as_str(), path.as_str()) {
            ("POST", "/sign") => match self.sign(body) {
                Ok(sig) => {
                    log(&format!("sign({} bytes) -> signature {} bytes", body.len(), sig.len()));
                    self.respond_bytes(&mut stream, 200, "application/octet-stream", &sig)
                }
                Err(SignError::Warming) => {
                    log(&format!("sign({} bytes) deferred: signer warming up", body.len()));
                    self.respond(&mut stream, 503, b"signer warming up\n")
                }
                Err(SignError::Unavailable(e)) => {
                    log(&format!("sign({} bytes) unavailable: {e:#}", body.len()));
                    self.respond(&mut stream, 503, format!("{e:#}").as_bytes())
                }
                Err(SignError::Sign(e)) => {
                    log(&format!("sign({} bytes) failed: {e:#}", body.len()));
                    self.respond(&mut stream, 500, format!("{e:#}").as_bytes())
                }
            },
            ("GET", "/healthz") => self.respond(&mut stream, 200, b"ok\n"),
            ("GET", "/readyz") => {
                if self.is_ready() {
                    self.respond(&mut stream, 200, b"ok\n")
                } else {
                    self.respond(&mut stream, 503, b"warming\n")
                }
            }
            _ => self.respond(&mut stream, 404, b"not found"),
        }
    }

    fn respond(&self, stream: &mut TcpStream, status: u16, body: &[u8]) -> crate::Result<()> {
        self.respond_bytes(stream, status, "text/plain", body)
    }

    fn respond_bytes(&self, stream: &mut TcpStream, status: u16, content_type: &str, body: &[u8]) -> crate::Result<()> {
        let reason = status_reason(status);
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

fn status_reason(status: u16) -> &'static str {
    match status {
        200 => "OK",
        404 => "Not Found",
        413 => "Payload Too Large",
        431 => "Request Header Fields Too Large",
        500 => "Internal Server Error",
        503 => "Service Unavailable",
        _ => "Error",
    }
}

fn find_header_end(request: &[u8]) -> Option<usize> {
    request.windows(4).position(|w| w == b"\r\n\r\n")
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
    fn loopback_constant() {
        assert!(LISTEN_ADDR.starts_with("127.0.0.1:"));
    }

    #[test]
    fn status_reasons_cover_503() {
        assert_eq!(status_reason(200), "OK");
        assert_eq!(status_reason(503), "Service Unavailable");
        assert_eq!(status_reason(500), "Internal Server Error");
    }

    #[test]
    fn warming_waiters_time_out_and_wake_without_blocking_readiness() {
        let invalid = Config { version: 210, ..Config::oneios() };
        let svc = Arc::new(Service::new(invalid, None));
        assert!(!svc.is_ready());
        {
            let mut g = svc.state.lock().unwrap();
            g.warming = true;
        }
        // State lock is NOT held while warming, so readiness checks return immediately.
        assert!(!svc.is_ready());

        // While warming continues past the wait deadline, callers get Warming (HTTP 503).
        assert!(matches!(svc.ensure_signer_warm(Duration::from_millis(20)), Err(SignError::Warming)));

        // When warming completes with failure, waiting callers wake and receive Unavailable.
        let svc_waker = Arc::clone(&svc);
        let waker = std::thread::spawn(move || {
            std::thread::sleep(Duration::from_millis(25));
            let mut g = svc_waker.state.lock().unwrap();
            g.warming = false;
            svc_waker.ready.notify_all();
        });
        let res = svc.ensure_signer_warm(Duration::from_secs(2));
        waker.join().unwrap();
        assert!(matches!(res, Err(SignError::Unavailable(_))));
    }
}
