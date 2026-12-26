// SPDX-License-Identifier: MIT
//! Owns the helper child independently of the virtio bridge and worker.

use onebridges::keystore::{Endpoint, Link};
use std::io;
use std::os::fd::{AsFd, AsRawFd, FromRawFd, OwnedFd};
use std::time::Duration;
use xh_core::{fd, loge, logi};

pub(super) struct Keystore {
    link: Link,
    _child: Child,
}

impl Keystore {
    pub(super) fn start(runtime: &str, alias: &str) -> io::Result<Self> {
        if !cfg!(target_os = "android") {
            return Err(io::Error::new(io::ErrorKind::Unsupported, "the KeyMint helper requires Android"));
        }
        if runtime.is_empty() {
            return Err(io::Error::new(io::ErrorKind::NotFound, "no runtime directory for bin/oneios-keystore-tee"));
        }
        let path = format!("{runtime}/bin/oneios-keystore-tee");
        let (host, peer) = fd::socket_pair(libc::SOCK_SEQPACKET | libc::SOCK_CLOEXEC)?;
        let peer = if peer.as_raw_fd() == 3 {
            // SAFETY: this duplicates the open peer above fd 3 so that the spawn dup2 clears close-on-exec.
            let copy = unsafe { libc::fcntl(peer.as_raw_fd(), libc::F_DUPFD_CLOEXEC, 4) };
            if copy < 0 {
                return Err(io::Error::last_os_error());
            }
            // SAFETY: copy is a newly owned descriptor.
            unsafe { OwnedFd::from_raw_fd(copy) }
        } else {
            peer
        };
        let child = Child(
            onecamera::spawn::spawn_with_fd3(&path, &["serve", alias], peer.as_fd())
                .map_err(io::Error::from_raw_os_error)?,
        );
        drop(peer);
        let link = Link::connect(host, Duration::from_secs(5))?;
        logi!("keystore-tee: helper ready (channel 7)");
        Ok(Self { link, _child: child })
    }

    pub(super) fn endpoint(&self) -> Endpoint {
        self.link.endpoint()
    }
}

struct Child(libc::pid_t);

impl Drop for Child {
    fn drop(&mut self) {
        // SAFETY: this guard owns our child until waitpid reaps it. SIGKILL also stops a hung Binder call.
        unsafe { libc::kill(self.0, libc::SIGKILL) };
        loop {
            // SAFETY: waits for the same child, discarding its exit status.
            if unsafe { libc::waitpid(self.0, std::ptr::null_mut(), 0) } >= 0 {
                break;
            }
            let error = io::Error::last_os_error();
            if error.kind() != io::ErrorKind::Interrupted {
                loge!("keystore-tee: helper wait failed ({error})");
                break;
            }
        }
    }
}
