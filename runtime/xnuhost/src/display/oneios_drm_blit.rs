// SPDX-License-Identifier: MIT
//! Android's dynamic Vulkan loader lives here, not in the static xnuhost.
use std::io::{self, ErrorKind};
use std::os::fd::{AsFd, BorrowedFd};
use xh_core::{fd, loge};

mod blit_wire;
mod vulkan_blit;

use blit_wire::{COPY, DEST, LEN, MAX_BYTES, SLOTS, SOURCE, SOURCE_SLOTS, WORDS};

fn run(socket: BorrowedFd<'_>) -> io::Result<()> {
    let blit = match vulkan_blit::Blit::open() {
        Ok(device) => device,
        Err(reason) => {
            loge!("oneios-drm-blit: {reason}");
            return blit_wire::send(socket, &[1], &[]);
        }
    };
    // Imports must be dropped before their Vulkan device. No copy remains in flight after a reply.
    let mut src: [Option<(vulkan_blit::Buffer, u32)>; SOURCE_SLOTS] = std::array::from_fn(|_| None);
    let mut dst: [Option<(vulkan_blit::Buffer, u32)>; SLOTS] = std::array::from_fn(|_| None);
    blit_wire::send(socket, &[0], &[])?;
    loop {
        let mut packet = [0; LEN];
        let mut got = match fd::recv_with_fds(socket, &mut packet, 1, 0) {
            Err(e) if e.kind() == ErrorKind::Interrupted => continue,
            other => other?,
        };
        if got.length == 0 {
            return Ok(());
        }
        let [op, a, b, x, y, w, h, offset, src_pitch, dst_pitch]: [u32; WORDS] =
            std::array::from_fn(|i| u32::from_le_bytes(packet[i * 4..(i + 1) * 4].try_into().unwrap()));
        let result = (|| {
            if got.truncated || got.length != LEN {
                return Err("invalid GPU worker packet length".into());
            }
            match op {
                SOURCE | DEST if got.fds.len() == 1 && b != 0 && b <= MAX_BYTES => {
                    let slots: &mut [_] = if op == SOURCE { &mut src } else { &mut dst };
                    let slot = slots.get_mut(a as usize).ok_or("invalid GPU import slot")?;
                    let kind = if op == SOURCE { "source" } else { "destination" };
                    let buffer = blit
                        .import(got.fds.pop().unwrap(), u64::from(b), op == SOURCE)
                        .map_err(|reason| format!("Vulkan {kind} import, slot {a}: {reason}"))?;
                    *slot = Some((buffer, b));
                    Ok(())
                }
                COPY if got.fds.is_empty() => {
                    let (source, src_len) = src.get(a as usize).and_then(Option::as_ref).ok_or("missing source")?;
                    let (dest, dst_len) = dst.get(b as usize).and_then(Option::as_ref).ok_or("missing destination")?;
                    let regions = vulkan_blit::regions(
                        (x, y, w, h),
                        u64::from(offset),
                        src_pitch,
                        dst_pitch,
                        u64::from(*src_len),
                        u64::from(*dst_len),
                    )
                    .ok_or("invalid GPU worker rectangle")?;
                    blit.copy(source, dest, &regions)
                }
                _ => Err("invalid GPU worker operation".into()),
            }
        })();
        if let Err(reason) = &result {
            loge!("oneios-drm-blit: {reason}");
        }
        blit_wire::send(socket, &[u8::from(result.is_err())], &[])?;
    }
}

fn main() -> io::Result<()> {
    // SAFETY: prctl sets only this process's parent-death signal; getppid reads its parent.
    unsafe {
        if libc::prctl(libc::PR_SET_PDEATHSIG, libc::SIGKILL, 0, 0, 0) != 0 {
            return Err(io::Error::last_os_error());
        }
        if libc::getppid() == 1 {
            return Err(io::Error::other("xnuhost already exited"));
        }
    }
    run(io::stdin().as_fd())
}
