// SPDX-License-Identifier: MIT
//! One fixed-length request per packet on a private socketpair. Only imports carry a DMA-BUF fd.
use std::io::{self, IoSlice};
use std::os::fd::BorrowedFd;
use xh_core::fd;

pub const WORDS: usize = 10;
pub const LEN: usize = WORDS * 4;
pub const SOURCE: u32 = 1;
pub const DEST: u32 = 2;
pub const COPY: u32 = 3;
pub const SLOTS: usize = 8;
pub const SOURCE_SLOTS: usize = 3;
pub const MAX_BYTES: u32 = 64 * 1024 * 1024;

/// Atomic send without SIGPIPE. A returned error means the packet was not delivered.
pub fn send(socket: BorrowedFd<'_>, bytes: &[u8], fds: &[BorrowedFd<'_>]) -> io::Result<()> {
    loop {
        match fd::send_with_fds(socket, &[IoSlice::new(bytes)], fds, libc::MSG_DONTWAIT | libc::MSG_NOSIGNAL) {
            Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
            Ok(n) if n == bytes.len() => return Ok(()),
            Ok(_) => return Err(io::Error::other("short DRM blit packet")),
            Err(e) => return Err(e),
        }
    }
}
