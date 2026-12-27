// SPDX-License-Identifier: MIT
//! Host end. Keep xnuhost static; pass only buffer handles and geometry to the dynamic worker.
use std::os::fd::{AsFd, OwnedFd};
use std::path::Path;
use std::process::{Child, Command, Stdio};
use xh_core::fd;

use super::blit_wire::{self as wire, COPY, DEST, SOURCE, WORDS};

fn encode(words: [u32; WORDS]) -> [u8; wire::LEN] {
    let mut packet = [0; wire::LEN];
    for (word, out) in words.into_iter().zip(packet.chunks_mut(4)) {
        out.copy_from_slice(&word.to_le_bytes());
    }
    packet
}

pub(super) struct Worker {
    socket: OwnedFd,
    child: Option<Child>,
}

impl Worker {
    pub(super) fn open(runtime: &str) -> Result<Self, String> {
        if runtime.is_empty() {
            return Err("no runtime root for the Vulkan worker".into());
        }
        let (socket, child_socket) =
            fd::socket_pair(libc::SOCK_SEQPACKET | libc::SOCK_CLOEXEC).map_err(|e| e.to_string())?;
        let child = Command::new(Path::new(runtime).join("bin/oneios-drm-blit"))
            .stdin(Stdio::from(child_socket))
            .spawn()
            .map_err(|e| e.to_string())?;
        let worker = Self { socket, child: Some(child) };
        if !worker.reply(2000)? {
            return Err("Vulkan startup unavailable (see worker log)".into());
        }
        Ok(worker)
    }

    fn reply(&self, timeout_ms: i32) -> Result<bool, String> {
        let socket = self.socket.as_fd();
        let events = fd::poll_one(socket, libc::POLLIN, timeout_ms, false).map_err(|e| e.to_string())?;
        if events & libc::POLLIN == 0 {
            return Err("Vulkan worker closed, errored or timed out".into());
        }
        let mut packet = [0; 1];
        let got = fd::recv_with_fds(socket, &mut packet, 0, libc::MSG_DONTWAIT).map_err(|e| e.to_string())?;
        if got.truncated || got.length != 1 || packet[0] > 1 {
            return Err("invalid or missing Vulkan worker reply".into());
        }
        Ok(packet[0] == 0)
    }

    pub(super) fn import(&self, fd: OwnedFd, bytes: u64, slot: usize, source: bool) -> Result<(), String> {
        let bytes = u32::try_from(bytes).map_err(|_| "DRM blit buffer too large")?;
        if bytes > wire::MAX_BYTES {
            return Err("DRM blit buffer too large".into());
        }
        let mut words = [0; WORDS];
        words[..3].copy_from_slice(&[if source { SOURCE } else { DEST }, slot as u32, bytes]);
        wire::send(self.socket.as_fd(), &encode(words), &[fd.as_fd()]).map_err(|e| e.to_string())?;
        if self.reply(1000)? {
            Ok(())
        } else {
            Err("Vulkan import failed (see worker log)".into())
        }
    }

    pub(super) fn copy(
        &self,
        src: usize,
        dst: usize,
        rect: (u32, u32, u32, u32),
        offset: u32,
        src_pitch: u32,
        dst_pitch: u32,
    ) -> Result<(), String> {
        let (x, y, w, h) = rect;
        let words = [COPY, src as u32, dst as u32, x, y, w, h, offset, src_pitch, dst_pitch];
        wire::send(self.socket.as_fd(), &encode(words), &[]).map_err(|e| e.to_string())?;
        match self.reply(750) {
            Ok(true) => Ok(()),
            Ok(false) => Err("Vulkan copy failed (see worker log)".into()),
            Err(reason) => {
                // A successful send means the GPU may be writing. Never fall back or recycle the KMS buffer
                // after an ambiguous response. The parent exits; the worker's socket closes with it.
                xh_core::loge!("display: DRM GPU transfer completion unknown ({reason}); ending runtime");
                std::process::exit(1)
            }
        }
    }
}

impl Drop for Worker {
    fn drop(&mut self) {
        let Some(mut child) = self.child.take() else { return };
        let _ = child.kill();
        // Don't block the display on a wedged vendor driver.
        if !matches!(child.try_wait(), Ok(Some(_))) {
            let _ = xh_core::thread::spawn("xh-drm-blit-reap", move || {
                let _ = child.wait();
            });
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn import_passes_a_descriptor_and_waits_for_status() {
        let (socket, peer) = fd::socket_pair(libc::SOCK_SEQPACKET | libc::SOCK_CLOEXEC).unwrap();
        let worker = Worker { socket, child: None };
        let helper = std::thread::spawn(move || {
            let mut packet = [0; wire::LEN];
            let got = fd::recv_with_fds(peer.as_fd(), &mut packet, 1, 0).unwrap();
            assert_eq!((got.length, got.fds.len(), got.truncated), (wire::LEN, 1, false));
            assert_eq!(packet[..12], [1, 0, 0, 0, 2, 0, 0, 0, 0, 16, 0, 0]);
            assert_eq!(std::fs::File::from(got.fds.into_iter().next().unwrap()).metadata().unwrap().len(), 4096);
            wire::send(peer.as_fd(), &[0], &[]).unwrap();
        });
        let src = fd::sealed_memfd(c"blit-test", libc::MFD_CLOEXEC, 4096).unwrap();
        worker.import(src, 4096, 2, true).unwrap();
        helper.join().unwrap();
        assert!(worker.reply(0).is_err());
    }
}
