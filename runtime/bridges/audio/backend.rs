// SPDX-License-Identifier: MIT
//! Audio backends for the virtio-snd device (C: audio/backend.c): the AAudio helper process and a null one.
//!
//! Why a helper: AAudio is a shared library (libaaudio.so) and xnuhost is a static binary. The helper (bin/oneios-audio,
//! audio/aaudio_helper.rs) is a small dynamic executable that plays what it is sent through One UI's audioserver,
//! which keeps running in a session, and sends back what the microphone records.

use super::proto::{
    samples, AuHeader, AU_HEADER, AU_LATENCY, AU_MAX_FRAMES, AU_PCM, AU_PROBE, AU_START, AU_STATE, AU_STOP, AU_TOLD,
};
use crate::proto::Wire;
use std::ffi::CString;
use std::os::fd::{AsRawFd, OwnedFd};
use std::time::{Duration, Instant};
use xh_core::sys::{errno, strerror};

/// How long a START or STOP waits for room in a full helper socket (send_control) before it is logged as lost.
const CONTROL_WAIT_MS: u64 = 50;

fn control_name(h: &AuHeader) -> String {
    let what = match h.kind {
        AU_START => "START",
        AU_STOP => "STOP",
        AU_PROBE => "PROBE",
        _ => "control packet",
    };
    format!("{what} of the {}", if h.output != 0 { "speaker" } else { "microphone" })
}

/// PCM sink and source for the guest's virtio-snd card: 48 kHz S16LE, stereo out, mono in. Errors are positive errnos.
pub trait AudioBackend: Send + Sync {
    fn start(&self, output: bool, rate: u32, channels: u32) -> Result<(), i32>;
    fn stop(&self, output: bool) -> Result<(), i32>;
    /// Output: queues `pcm` (interleaved stereo); returns the frames taken.
    fn write(&self, pcm: &[i16]) -> usize;
    /// Input: fills `pcm` (mono) up to its length; returns the frames given, 0 none yet, or -errno (-EPIPE: the
    /// helper is gone).
    fn read(&self, pcm: &mut [i16]) -> i32;
    /// The speaker latency, measured before the guest boots (AU_PROBE: the stream is opened in silence and lingers):
    /// frames at 48 kHz from a guest period's arrival to the speaker. Err(ENOTSUP): not the helper; Err(ETIMEDOUT): no
    /// answer in `timeout_ms`. Blocks the caller up to `timeout_ms`.
    fn probe_latency(&self, _timeout_ms: u32) -> Result<u32, i32> {
        Err(libc::ENOTSUP)
    }
    /// Tells the helper the output latency the guest publishes (frames), for its end-to-end line. No-op otherwise.
    fn told(&self, _frames: u32) {}
}

// ---- null ---------------------------------------------------------------------------------------
/// A backend that drops output and gives silence (no helper, tests).
#[derive(Debug, Default)]
pub struct NullAudio;

impl AudioBackend for NullAudio {
    fn start(&self, _output: bool, _rate: u32, _channels: u32) -> Result<(), i32> {
        Ok(())
    }
    fn stop(&self, _output: bool) -> Result<(), i32> {
        Ok(())
    }
    fn write(&self, pcm: &[i16]) -> usize {
        pcm.len() / 2
    }
    fn read(&self, pcm: &mut [i16]) -> i32 {
        // silence in real time
        std::thread::sleep(Duration::from_micros(pcm.len() as u64 * 1_000_000 / 48000));
        pcm.fill(0);
        pcm.len() as i32
    }
}

// ---- the helper ---------------------------------------------------------------------------------
/// The AAudio helper process, fed over a socket pair.
#[derive(Debug)]
pub struct AudioHelper {
    fd: OwnedFd,
    pid: libc::pid_t,
}

/// Maximum packet size received from the helper (header + mono capture period).
const RECV_BUF: usize = AU_HEADER + AU_MAX_FRAMES as usize * 2;

impl AudioHelper {
    /// Starts the helper at `path` (`path 3`, its end of the pair as descriptor 3). None: the reason is logged.
    pub fn spawn(path: &str) -> Option<AudioHelper> {
        let (mine, theirs) = match xh_core::fd::socket_pair(libc::SOCK_SEQPACKET | libc::SOCK_CLOEXEC) {
            Ok(pair) => pair,
            Err(e) => {
                crate::br_error!("audio: off: socketpair: {}", xh_core::sys::error_text(&e));
                return None;
            }
        };
        let rc = match spawn_with_fd3(path, &theirs) {
            Ok(pid) => {
                drop(theirs);
                crate::br_info!("audio: on: helper {path} (pid {pid})");
                return Some(AudioHelper { fd: mine, pid });
            }
            Err(rc) => rc,
        };
        crate::br_error!("audio: off: {path}: {}", strerror(rc));
        None
    }

    /// A helper whose other end is `fd` (tests: a fake helper on the other end of a socket pair).
    #[cfg(test)]
    pub(crate) fn from_fd(fd: OwnedFd) -> AudioHelper {
        AudioHelper { fd, pid: 0 }
    }

    /// The helper's process id.
    pub fn pid(&self) -> libc::pid_t {
        self.pid
    }

    fn send(&self, header: AuHeader, pcm: &[i16]) -> Result<(), i32> {
        let hdr = header.to_bytes();
        let max_samples = AU_MAX_FRAMES as usize * 2;
        let samples_len = pcm.len().min(max_samples);
        let body_len = samples_len * 2;
        #[cfg(target_endian = "little")]
        {
            // SAFETY: `pcm[..samples_len]` is a live slice of little-endian `i16` samples.
            let body = unsafe { std::slice::from_raw_parts(pcm.as_ptr().cast::<u8>(), body_len) };
            let iov = [std::io::IoSlice::new(&hdr), std::io::IoSlice::new(body)];
            let iov_len = if body.is_empty() { 1 } else { 2 };
            // SAFETY: `msghdr` is plain data; `iov` and its referenced buffers live across `sendmsg`.
            let mut msg: libc::msghdr = unsafe { std::mem::zeroed() };
            msg.msg_iov = iov.as_ptr() as *mut libc::iovec;
            msg.msg_iovlen = iov_len as _;
            // Never block a vCPU on a helper that is behind: a full socket drops the period.
            // SAFETY: `self.fd` is an open socket and `msg` points at valid buffers.
            let n = unsafe { libc::sendmsg(self.fd.as_raw_fd(), &msg, libc::MSG_DONTWAIT | libc::MSG_NOSIGNAL) };
            if n < 0 {
                Err(errno())
            } else {
                Ok(())
            }
        }
        #[cfg(not(target_endian = "little"))]
        {
            let mut buf = [0u8; AU_HEADER + AU_MAX_FRAMES as usize * 4];
            buf[..AU_HEADER].copy_from_slice(&hdr);
            for (dst, s) in buf[AU_HEADER..AU_HEADER + body_len].chunks_exact_mut(2).zip(pcm.iter()) {
                dst.copy_from_slice(&s.to_le_bytes());
            }
            let len = AU_HEADER + body_len;
            // Never block a vCPU on a helper that is behind: a full socket drops the period.
            // SAFETY: a valid buffer of its length.
            let n = unsafe {
                libc::send(self.fd.as_raw_fd(), buf.as_ptr().cast(), len, libc::MSG_DONTWAIT | libc::MSG_NOSIGNAL)
            };
            if n < 0 {
                Err(errno())
            } else {
                Ok(())
            }
        }
    }

    /// A control packet (START, STOP): never dropped silently (fix-mic-open-thread, 2026-12-06). S24 Ultra Boot 15b:
    /// the helper's main loop sat 5 s in AAudio's microphone open, the speaker's periods filled the socket, and the
    /// microphone's STOP went out with MSG_DONTWAIT into the full socket and was lost: the helper kept the microphone
    /// running for 4500 s. A full socket now gets up to 50 ms for the helper to read, then a logged error.
    fn send_control(&self, header: AuHeader) -> Result<(), i32> {
        let deadline = Instant::now() + Duration::from_millis(CONTROL_WAIT_MS);
        loop {
            match self.send(header, &[]) {
                Err(libc::EAGAIN) => {}
                Err(e) => {
                    crate::br_error!("audio: helper: {} lost: {}", control_name(&header), strerror(e));
                    return Err(e);
                }
                ok => return ok,
            }
            let left = deadline.saturating_duration_since(Instant::now());
            if left.is_zero() {
                crate::br_error!(
                    "audio: helper: {} lost: its socket stayed full {CONTROL_WAIT_MS} ms (the helper is not reading)",
                    control_name(&header)
                );
                return Err(libc::EAGAIN);
            }
            let mut p = libc::pollfd { fd: self.fd.as_raw_fd(), events: libc::POLLOUT, revents: 0 };
            // SAFETY: one valid pollfd.
            unsafe { libc::poll(&mut p, 1, left.as_micros().div_ceil(1000) as i32) };
        }
    }

    /// One packet without waiting into `buf`: `Ok(Some((header, body_len)))` (body in
    /// `buf[AU_HEADER..AU_HEADER + body_len]`), `Ok(None)` when there is none, `Err(EPIPE)` when the helper closed.
    fn recv(&self, buf: &mut [u8; RECV_BUF]) -> Result<Option<(AuHeader, usize)>, i32> {
        // SAFETY: a valid buffer of its length.
        let got = unsafe { libc::recv(self.fd.as_raw_fd(), buf.as_mut_ptr().cast(), buf.len(), libc::MSG_DONTWAIT) };
        if got == 0 {
            return Err(libc::EPIPE);
        }
        if got < AU_HEADER as isize {
            return Ok(None);
        }
        let header = AuHeader::read_from(buf);
        Ok(Some((header, got as usize - AU_HEADER)))
    }

    fn wait(&self, timeout_ms: i32) -> bool {
        let mut p = libc::pollfd { fd: self.fd.as_raw_fd(), events: libc::POLLIN, revents: 0 };
        // SAFETY: one valid pollfd.
        unsafe { libc::poll(&mut p, 1, timeout_ms) > 0 }
    }

    fn state_line(h: &AuHeader) {
        crate::br_error!(
            "audio: helper: {} stream: {}",
            if h.output != 0 { "speaker" } else { "microphone" },
            strerror(h.value as i32)
        );
    }
}

/// posix_spawn of `path 3` with `fd` as the child's descriptor 3 and this process's environment.
fn spawn_with_fd3(path: &str, fd: &OwnedFd) -> Result<libc::pid_t, i32> {
    // Declared here: libc has no posix_spawn for Android (bionic has it since API 28). posix_spawn_file_actions_t is a
    // pointer in bionic and 80 bytes in glibc: 128 bytes, aligned, hold either.
    #[repr(C, align(8))]
    struct FileActions([u8; 128]);
    extern "C" {
        static environ: *const *mut libc::c_char;
        fn posix_spawn_file_actions_init(a: *mut FileActions) -> i32;
        fn posix_spawn_file_actions_adddup2(a: *mut FileActions, fd: i32, to: i32) -> i32;
        fn posix_spawn_file_actions_destroy(a: *mut FileActions) -> i32;
        fn posix_spawn(
            pid: *mut libc::pid_t,
            path: *const libc::c_char,
            actions: *const FileActions,
            attr: *const libc::c_void,
            argv: *const *mut libc::c_char,
            envp: *const *mut libc::c_char,
        ) -> i32;
    }
    let cpath = CString::new(path).map_err(|_| libc::EINVAL)?;
    let three = c"3";
    let argv = [cpath.as_ptr().cast_mut(), three.as_ptr().cast_mut(), std::ptr::null_mut()];
    let mut pid = 0;
    // A zeroed file-actions object for posix_spawn_file_actions_init to set up.
    let mut actions = FileActions([0; 128]);
    // SAFETY: init then adddup2 on our actions object; argv is NULL-terminated and lives across the call; environ is
    // the process's environment; destroy after.
    let rc = unsafe {
        posix_spawn_file_actions_init(&mut actions);
        posix_spawn_file_actions_adddup2(&mut actions, fd.as_raw_fd(), 3); // the helper's end is its fd 3
        let rc = posix_spawn(&mut pid, cpath.as_ptr(), &actions, std::ptr::null(), argv.as_ptr(), environ);
        posix_spawn_file_actions_destroy(&mut actions);
        rc
    };
    if rc != 0 {
        Err(rc)
    } else {
        Ok(pid)
    }
}

impl AudioBackend for AudioHelper {
    fn start(&self, output: bool, rate: u32, channels: u32) -> Result<(), i32> {
        if !output {
            // What the last recording left in the socket is old: drop it (still surface any error state).
            let mut buf = [0u8; RECV_BUF];
            while let Ok(Some((hdr, _))) = self.recv(&mut buf) {
                if hdr.kind == AU_STATE && hdr.value != 0 {
                    AudioHelper::state_line(&hdr);
                }
            }
        }
        let header = AuHeader {
            kind: AU_START,
            output: output.into(),
            channels: channels as u8,
            value: rate,
            ..Default::default()
        };
        self.send_control(header)
    }

    fn stop(&self, output: bool) -> Result<(), i32> {
        self.send_control(AuHeader { kind: AU_STOP, output: output.into(), ..Default::default() })
    }

    fn write(&self, pcm: &[i16]) -> usize {
        let frames = (pcm.len() / 2).min(AU_MAX_FRAMES as usize);
        let header = AuHeader { kind: AU_PCM, output: 1, channels: 2, value: frames as u32, ..Default::default() };
        if self.send(header, &pcm[..frames * 2]).is_ok() {
            frames
        } else {
            0
        }
    }

    fn read(&self, pcm: &mut [i16]) -> i32 {
        let mut buf = [0u8; RECV_BUF];
        loop {
            if !self.wait(100) {
                return 0;
            }
            let (header, body_len) = match self.recv(&mut buf) {
                Ok(Some(p)) => p,
                Ok(None) => return 0,
                Err(e) => return -e,
            };
            if header.kind == AU_STATE {
                if header.value != 0 {
                    AudioHelper::state_line(&header);
                }
                continue;
            }
            if header.kind != AU_PCM || header.output != 0 {
                continue;
            }
            let body = &buf[AU_HEADER..AU_HEADER + body_len];
            let have = (body.len() / 2).min(header.value as usize).min(pcm.len());
            for (out, s) in pcm.iter_mut().zip(samples(body)).take(have) {
                *out = s;
            }
            return have as i32;
        }
    }

    fn probe_latency(&self, timeout_ms: u32) -> Result<u32, i32> {
        self.send_control(AuHeader { kind: AU_PROBE, output: 1, ..Default::default() })?;
        let t0 = Instant::now();
        let mut buf = [0u8; RECV_BUF];
        loop {
            let spent = t0.elapsed().as_millis() as u64;
            if spent >= u64::from(timeout_ms) {
                return Err(libc::ETIMEDOUT);
            }
            if !self.wait((u64::from(timeout_ms) - spent) as i32) {
                continue;
            }
            let Some((header, _)) = self.recv(&mut buf)? else { continue };
            if header.kind == AU_STATE && header.value != 0 {
                AudioHelper::state_line(&header);
            }
            if header.kind == AU_LATENCY {
                return if header.value != 0 { Ok(header.value) } else { Err(libc::EIO) };
            }
        }
    }

    fn told(&self, frames: u32) {
        let _ = self.send(AuHeader { kind: AU_TOLD, output: 1, value: frames, ..Default::default() }, &[]);
    }
}
// Dropping the helper closes its socket: the helper exits when its socket closes.

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn helper_send_and_recv_roundtrip() {
        let (a, b) = xh_core::fd::socket_pair(libc::SOCK_SEQPACKET | libc::SOCK_CLOEXEC).unwrap();
        let tx = AudioHelper { fd: a, pid: 0 };
        let rx = AudioHelper { fd: b, pid: 0 };
        let pcm: [i16; 8] = [-32768, -1, 0, 1, 256, 12345, -12345, 32767];
        let hdr = AuHeader { kind: AU_PCM, output: 0, channels: 1, value: pcm.len() as u32, ..Default::default() };
        tx.send(hdr, &pcm).unwrap();
        let mut out = [0i16; 8];
        assert_eq!(rx.read(&mut out), 8);
        assert_eq!(out, pcm);
        // Header-only control packet (empty PCM slice).
        let stop = AuHeader { kind: AU_STOP, output: 1, ..Default::default() };
        tx.send(stop, &[]).unwrap();
        let mut buf = [0u8; RECV_BUF];
        let (got, body_len) = rx.recv(&mut buf).unwrap().unwrap();
        assert_eq!((got.kind, got.output, body_len), (AU_STOP, 1, 0));
    }

    /// fix-mic-open-thread (2026-12-06): a STOP into a full socket waits for the helper to read (Boot 15b lost it to
    /// MSG_DONTWAIT, and the microphone ran on for 4500 s); with nobody reading it fails after CONTROL_WAIT_MS, logged.
    #[test]
    fn control_packets_wait_for_room_in_a_full_socket() {
        let (a, b) = xh_core::fd::socket_pair(libc::SOCK_SEQPACKET | libc::SOCK_CLOEXEC).unwrap();
        let tx = AudioHelper { fd: a, pid: 0 };
        let rx = AudioHelper { fd: b, pid: 0 };
        let pcm = [0i16; AU_MAX_FRAMES as usize * 2];
        let mut periods = 0;
        while tx.write(&pcm) != 0 {
            periods += 1;
        }
        assert!(periods > 0);
        let t0 = Instant::now();
        assert_eq!(tx.stop(false), Err(libc::EAGAIN), "nobody reads: lost after the wait, not at once");
        assert!(t0.elapsed() >= Duration::from_millis(CONTROL_WAIT_MS));
        // The helper reads again 10 ms after the STOP goes out: the STOP gets through.
        let reader = std::thread::spawn(move || {
            std::thread::sleep(Duration::from_millis(10));
            let mut buf = [0u8; RECV_BUF];
            let mut kinds = Vec::new();
            while rx.wait(200) {
                match rx.recv(&mut buf) {
                    Ok(Some((h, _))) => kinds.push((h.kind, h.output)),
                    _ => break,
                }
            }
            kinds
        });
        assert_eq!(tx.stop(false), Ok(()));
        drop(tx);
        let kinds = reader.join().unwrap();
        assert_eq!(kinds.last(), Some(&(AU_STOP, 0)));
    }
}
