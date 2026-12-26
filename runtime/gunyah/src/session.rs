// SPDX-License-Identifier: MIT
//! Event-driven Session ABI 1 lifecycle supervisor for `oneios-gunyah`.
//!
//! Uses `poll(2)` over a signal self-pipe (`SIGTERM`, `SIGINT`, `SIGCHLD`) and an `inotify(7)` watch on
//! `<session>/return.request`. Contains zero `sleep` calls and zero busy-wait loops. Never touches side keys,
//! `/sys/power`, OOM score, or One UI framework services.

use crate::crosvm::CrosvmPlan;
use crate::{EXIT_GUEST_FAIL, EXIT_OK};
use std::ffi::CString;
use std::fs::{self, File};
use std::io::Write;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd, RawFd};
use std::path::Path;
use std::process::{Child, Command, Stdio};
use std::sync::atomic::{AtomicI32, AtomicU64, Ordering};
use std::time::{Duration, Instant};

/// Bounded grace window after `crosvm stop` before sending `SIGTERM` (ms).
const STOP_GRACE_MS: u64 = 2000;
/// Bounded grace window after `SIGTERM` before sending `SIGKILL` (ms).
const TERM_GRACE_MS: u64 = 2000;

/// Global write end of the signal self-pipe (`-1` when inactive).
static SIGNAL_PIPE_WR: AtomicI32 = AtomicI32::new(-1);

/// Why the supervisor exited its event loop.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum StopReason {
    ReturnRequest,
    Signal(i32),
    ChildExited(i32),
}

/// Summary returned by [`run_session`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SessionOutcome {
    pub stop_reason: StopReason,
    pub exit_code: i32,
    pub plan_text: String,
}

/// Async-signal-safe handler that writes one signal-number byte to the self-pipe.
extern "C" fn handle_signal(sig: libc::c_int) {
    let fd = SIGNAL_PIPE_WR.load(Ordering::Relaxed);
    if fd >= 0 {
        let byte = (sig & 0xff) as u8;
        // SAFETY: `write` on a non-blocking pipe fd with a 1-byte stack buffer is async-signal-safe per POSIX.
        let _ = unsafe { libc::write(fd, (&byte as *const u8).cast(), 1) };
    }
}

/// Self-pipe + `sigaction` RAII guard so signals wake `poll(2)` and previous handlers are restored on exit.
struct SignalPipe {
    read_fd: OwnedFd,
    _write_fd: OwnedFd,
    prev_term: libc::sigaction,
    prev_int: libc::sigaction,
    prev_chld: libc::sigaction,
}

impl SignalPipe {
    fn install() -> Result<Self, String> {
        let mut fds = [-1 as RawFd; 2];
        // SAFETY: `fds` is a valid 2-element array for `pipe2`.
        if unsafe { libc::pipe2(fds.as_mut_ptr(), libc::O_NONBLOCK | libc::O_CLOEXEC) } != 0 {
            return Err(format!("pipe2 failed: {}", std::io::Error::last_os_error()));
        }
        // SAFETY: `pipe2` returned two newly allocated descriptors owned exclusively here.
        let read_fd = unsafe { OwnedFd::from_raw_fd(fds[0]) };
        // SAFETY: as above.
        let write_fd = unsafe { OwnedFd::from_raw_fd(fds[1]) };

        SIGNAL_PIPE_WR.store(write_fd.as_raw_fd(), Ordering::Release);

        let prev_term = install_handler(libc::SIGTERM)?;
        let prev_int = install_handler(libc::SIGINT)?;
        let prev_chld = install_handler(libc::SIGCHLD)?;

        Ok(SignalPipe { read_fd, _write_fd: write_fd, prev_term, prev_int, prev_chld })
    }

    fn fd(&self) -> RawFd {
        self.read_fd.as_raw_fd()
    }

    /// Drains all pending signal bytes from the non-blocking pipe.
    fn drain(&self) -> Vec<i32> {
        let mut out = Vec::new();
        let mut buf = [0u8; 64];
        loop {
            // SAFETY: reading from our owned non-blocking pipe fd into a valid stack buffer.
            let n = unsafe { libc::read(self.read_fd.as_raw_fd(), buf.as_mut_ptr().cast(), buf.len()) };
            if n > 0 {
                for &b in &buf[..n as usize] {
                    out.push(i32::from(b));
                }
            } else {
                break;
            }
        }
        out
    }
}

impl Drop for SignalPipe {
    fn drop(&mut self) {
        SIGNAL_PIPE_WR.store(-1, Ordering::Release);
        // SAFETY: restoring previously captured `sigaction` structs for standard signals.
        unsafe {
            libc::sigaction(libc::SIGTERM, &self.prev_term, std::ptr::null_mut());
            libc::sigaction(libc::SIGINT, &self.prev_int, std::ptr::null_mut());
            libc::sigaction(libc::SIGCHLD, &self.prev_chld, std::ptr::null_mut());
        }
    }
}

fn install_handler(sig: libc::c_int) -> Result<libc::sigaction, String> {
    // SAFETY: zeroed `sigaction` is valid before setting `sa_sigaction` and `sa_flags`.
    let mut act: libc::sigaction = unsafe { std::mem::zeroed() };
    act.sa_sigaction = handle_signal as *const () as usize;
    act.sa_flags = libc::SA_RESTART;
    // SAFETY: `sigemptyset` initializes `sa_mask`.
    unsafe { libc::sigemptyset(&mut act.sa_mask) };
    // SAFETY: zeroed struct receives previous action.
    let mut prev: libc::sigaction = unsafe { std::mem::zeroed() };
    // SAFETY: `act` and `prev` are valid pointers; `sig` is a standard catchable signal.
    if unsafe { libc::sigaction(sig, &act, &mut prev) } != 0 {
        return Err(format!("sigaction({sig}) failed: {}", std::io::Error::last_os_error()));
    }
    Ok(prev)
}

/// Non-blocking `inotify(7)` watcher over `<session>` for `return.request` creation/renames.
struct SessionWatch {
    fd: OwnedFd,
}

impl SessionWatch {
    fn new(session_dir: &str) -> Result<Self, String> {
        // SAFETY: `inotify_init1` takes only flag bits and returns a new fd or -1.
        let raw = unsafe { libc::inotify_init1(libc::IN_NONBLOCK | libc::IN_CLOEXEC) };
        if raw < 0 {
            return Err(format!("inotify_init1 failed: {}", std::io::Error::last_os_error()));
        }
        // SAFETY: `raw` is a valid newly created inotify fd owned solely here.
        let fd = unsafe { OwnedFd::from_raw_fd(raw) };
        let cdir = CString::new(session_dir).map_err(|_| "session directory contains NUL byte".to_owned())?;
        let mask = libc::IN_CREATE | libc::IN_MOVED_TO | libc::IN_CLOSE_WRITE | libc::IN_ATTRIB;
        // SAFETY: `fd` is our open inotify descriptor and `cdir` is a NUL-terminated path.
        let wd = unsafe { libc::inotify_add_watch(fd.as_raw_fd(), cdir.as_ptr(), mask) };
        if wd < 0 {
            return Err(format!("inotify_add_watch({session_dir}) failed: {}", std::io::Error::last_os_error()));
        }
        Ok(SessionWatch { fd })
    }

    fn fd(&self) -> RawFd {
        self.fd.as_raw_fd()
    }

    fn drain(&self) {
        let mut buf = [0u8; 4096];
        loop {
            // SAFETY: non-blocking read from our owned inotify fd into a valid aligned buffer.
            let n = unsafe { libc::read(self.fd.as_raw_fd(), buf.as_mut_ptr().cast(), buf.len()) };
            if n <= 0 {
                break;
            }
        }
    }
}

/// Atomically writes `content` to `path` via temp file + `sync_all` + `rename`.
pub fn write_atomic(path: &Path, content: &[u8]) -> Result<(), String> {
    static SEQ: AtomicU64 = AtomicU64::new(0);
    let seq = SEQ.fetch_add(1, Ordering::Relaxed);
    let tmp = path.with_file_name(format!(
        ".{}.tmp.{}.{seq}",
        path.file_name().and_then(|n| n.to_str()).unwrap_or("file"),
        std::process::id()
    ));
    let mut f = File::create(&tmp).map_err(|e| format!("create {} failed: {e}", tmp.display()))?;
    f.write_all(content).map_err(|e| format!("write {} failed: {e}", tmp.display()))?;
    let _ = f.sync_all();
    drop(f);
    fs::rename(&tmp, path).map_err(|e| {
        let _ = fs::remove_file(&tmp);
        format!("rename {} -> {} failed: {e}", tmp.display(), path.display())
    })
}

/// Runs the Session ABI 1 supervisor for `plan` inside `session_dir`.
///
/// In `dry_run` mode, prints the full redacted plan, writes `gunyah.pid` and `ready` atomically, waits via `poll(2)`
/// for `SIGTERM`/`SIGINT` or `<session>/return.request`, and cleans up `gunyah.pid` and `crosvm.sock`.
pub fn run_session(plan: &CrosvmPlan, session_dir: &str, dry_run: bool) -> Result<SessionOutcome, String> {
    let plan_text = plan.format_plan();
    if session_dir.is_empty() {
        if dry_run {
            print!("{plan_text}");
            return Ok(SessionOutcome { stop_reason: StopReason::ReturnRequest, exit_code: EXIT_OK, plan_text });
        }
        return Err("--session DIR is required to run a Gunyah session".to_owned());
    }

    fs::create_dir_all(session_dir).map_err(|e| format!("cannot create session dir {session_dir}: {e}"))?;
    let session_path = Path::new(session_dir);
    let pid_path = session_path.join("gunyah.pid");
    let ready_path = session_path.join("ready");
    let return_path = session_path.join("return.request");

    // Install signal pipe & inotify watch BEFORE marking ready or spawning crosvm so no wakeup can be missed.
    let sig_pipe = SignalPipe::install()?;
    let watch = SessionWatch::new(session_dir)?;

    write_atomic(&pid_path, format!("{}\n", std::process::id()).as_bytes())?;

    let mut child = if dry_run {
        print!("{plan_text}");
        write_atomic(&ready_path, b"dry-run\n")?;
        None
    } else {
        let mut cmd = Command::new(&plan.program);
        cmd.args(&plan.args).stdin(Stdio::null());
        for (k, v) in &plan.env {
            cmd.env(k, v);
        }
        let spawned = cmd.spawn().map_err(|e| {
            let _ = fs::remove_file(&pid_path);
            format!("failed to spawn {}: {e}", plan.program)
        })?;
        write_atomic(&ready_path, b"ready\n")?;
        Some(spawned)
    };

    let stop_reason = wait_event_loop(&sig_pipe, &watch, &return_path, &mut child)?;

    let exit_code = match stop_reason {
        StopReason::ChildExited(code) => {
            if code == 0 {
                EXIT_OK
            } else {
                EXIT_GUEST_FAIL
            }
        }
        StopReason::ReturnRequest | StopReason::Signal(_) => {
            if let Some(ref mut ch) = child {
                teardown_child(&plan.program, &plan.socket_path, ch, &sig_pipe);
            }
            EXIT_OK
        }
    };

    let _ = fs::remove_file(&plan.socket_path);
    let _ = fs::remove_file(&pid_path);

    Ok(SessionOutcome { stop_reason, exit_code, plan_text })
}

fn wait_event_loop(
    sig_pipe: &SignalPipe,
    watch: &SessionWatch,
    return_path: &Path,
    child: &mut Option<Child>,
) -> Result<StopReason, String> {
    loop {
        if return_path.exists() {
            return Ok(StopReason::ReturnRequest);
        }
        if let Some(ch) = child.as_mut() {
            if let Some(status) = ch.try_wait().map_err(|e| format!("waitpid failed: {e}"))? {
                return Ok(StopReason::ChildExited(status.code().unwrap_or(1)));
            }
        }

        let mut pfds = [
            libc::pollfd { fd: sig_pipe.fd(), events: libc::POLLIN, revents: 0 },
            libc::pollfd { fd: watch.fd(), events: libc::POLLIN, revents: 0 },
        ];
        // SAFETY: `pfds` points to 2 valid `pollfd` entries with open fds; timeout -1 waits event-driven.
        let rc = unsafe { libc::poll(pfds.as_mut_ptr(), pfds.len() as libc::nfds_t, -1) };
        if rc < 0 {
            let err = std::io::Error::last_os_error();
            if err.kind() == std::io::ErrorKind::Interrupted {
                continue;
            }
            return Err(format!("poll failed: {err}"));
        }
        if pfds[0].revents & libc::POLLIN != 0 {
            for sig in sig_pipe.drain() {
                if sig == libc::SIGTERM || sig == libc::SIGINT {
                    return Ok(StopReason::Signal(sig));
                }
                if sig == libc::SIGCHLD {
                    if let Some(ch) = child.as_mut() {
                        if let Some(status) = ch.try_wait().map_err(|e| format!("waitpid failed: {e}"))? {
                            return Ok(StopReason::ChildExited(status.code().unwrap_or(1)));
                        }
                    }
                }
            }
        }
        if pfds[1].revents & libc::POLLIN != 0 {
            watch.drain();
            if return_path.exists() {
                return Ok(StopReason::ReturnRequest);
            }
        }
    }
}

/// Clean teardown: `crosvm stop <sock>` -> bounded `poll` on SIGCHLD -> `SIGTERM` -> bounded `poll` -> `SIGKILL`.
fn teardown_child(program: &str, socket_path: &str, child: &mut Child, sig_pipe: &SignalPipe) {
    if Path::new(socket_path).exists() {
        let _ = Command::new(program)
            .args(["stop", socket_path])
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .status();
        if wait_child_bounded(child, sig_pipe, Duration::from_millis(STOP_GRACE_MS)) {
            return;
        }
    }
    let pid = child.id() as libc::pid_t;
    // SAFETY: `pid` is the live child process spawned by this supervisor.
    unsafe { libc::kill(pid, libc::SIGTERM) };
    if wait_child_bounded(child, sig_pipe, Duration::from_millis(TERM_GRACE_MS)) {
        return;
    }
    // SAFETY: bounded grace window elapsed; force-terminate our child so the return to One UI never stalls.
    unsafe { libc::kill(pid, libc::SIGKILL) };
    let _ = child.wait();
}

/// Waits for `child` to exit up to `budget` using `poll(2)` on the `SIGCHLD` self-pipe (zero `sleep`).
fn wait_child_bounded(child: &mut Child, sig_pipe: &SignalPipe, budget: Duration) -> bool {
    let deadline = Instant::now() + budget;
    loop {
        if matches!(child.try_wait(), Ok(Some(_))) {
            return true;
        }
        let now = Instant::now();
        if now >= deadline {
            return false;
        }
        let rem_ms = (deadline - now).as_millis().min(i32::MAX as u128) as libc::c_int;
        let mut pfd = libc::pollfd { fd: sig_pipe.fd(), events: libc::POLLIN, revents: 0 };
        // SAFETY: valid single `pollfd` over our open signal self-pipe with bounded timeout.
        let rc = unsafe { libc::poll(&mut pfd, 1, rem_ms) };
        if rc > 0 && pfd.revents & libc::POLLIN != 0 {
            let _ = sig_pipe.drain();
        }
    }
}
