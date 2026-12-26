// SPDX-License-Identifier: MIT
//! The virtio-gpu device (VirtIO 1.2, 5.7).
//!
//! 2D: the scanout the guest's display driver presents frames on (UniXNU-droidvm's DroidVMVirtioGpuDisplay.cpp under
//! IOMobileFramebufferLegacy); the first frame says the guest is up.
//!
//! 3D ([`create_3d`]): crosvm's DRM native context as UniXNU-droidvm's DroidVMVirtioGpu3D.cpp drives it -- capset 6,
//! CTX_CREATE, RESOURCE_CREATE_BLOB (HOST3D for a context's shmem, HOST3D_GUEST over guest pages), MAP_BLOB answered
//! with MAP_INFO_POOL and the offset in /arm-io/virtio-gpu drm-host-pool, SUBMIT_3D with per-ring fences (a fenced
//! command is returned when its fence retires). The renderer is behind gpu3d.rs's [`Gpu3d`] (drm2kgsl on KGSL). Its
//! control queue is served by a thread of its own: a 3D command never runs in a vCPU's trap handler, and a command
//! fenced on a context's ring is returned to the guest only when its fence retires (what crosvm does, and what
//! UniXNU-droidvm's DroidVMVirtioGpu3D.cpp waits for). Guest blobs can be the scanout (SET_SCANOUT_BLOB); the 2D
//! commands stay.
use std::collections::{HashMap, VecDeque};
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd};
use std::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, Ordering};
use std::sync::{Arc, Condvar, Mutex, OnceLock, Weak};
use xh_core::thread::lock;

use xh_core::bytes::le;
use xh_core::pixels::{self, BGRX8, LIT_LEVEL, LIT_STEP, RGBA16F, VIRTIO_GPU_FORMAT_RGBA16F};
use xh_core::virtio::{self, Viov, Virtio};
use xh_core::{logi, time};

use crate::display::Frame;
use crate::gpu3d::{self, Entry, Gpu3d};

const CMD_GET_DISPLAY_INFO: u32 = 0x100;
const CMD_RESOURCE_CREATE_2D: u32 = 0x101;
const CMD_RESOURCE_UNREF: u32 = 0x102;
const CMD_SET_SCANOUT: u32 = 0x103;
const CMD_RESOURCE_FLUSH: u32 = 0x104;
const CMD_TRANSFER_TO_HOST_2D: u32 = 0x105;
const CMD_RESOURCE_ATTACH_BACKING: u32 = 0x106;
const CMD_RESOURCE_DETACH_BACKING: u32 = 0x107;
const CMD_GET_CAPSET_INFO: u32 = 0x108;
const CMD_GET_CAPSET: u32 = 0x109;
const CMD_RESOURCE_CREATE_BLOB: u32 = 0x10c;
const CMD_SET_SCANOUT_BLOB: u32 = 0x10d;
const CMD_CTX_CREATE: u32 = 0x200;
const CMD_CTX_DESTROY: u32 = 0x201;
const CMD_CTX_ATTACH_RESOURCE: u32 = 0x202;
const CMD_CTX_DETACH_RESOURCE: u32 = 0x203;
const CMD_SUBMIT_3D: u32 = 0x207;
const CMD_RESOURCE_MAP_BLOB: u32 = 0x208;
const CMD_RESOURCE_UNMAP_BLOB: u32 = 0x209;
const RESP_OK_NODATA: u32 = 0x1100;
const RESP_OK_DISPLAY_INFO: u32 = 0x1101;
const RESP_OK_CAPSET_INFO: u32 = 0x1102;
const RESP_OK_CAPSET: u32 = 0x1103;
const RESP_OK_MAP_INFO: u32 = 0x1106;
const RESP_ERR_UNSPEC: u32 = 0x1200;
const RESP_ERR_OUT_OF_MEMORY: u32 = 0x1201;
const RESP_ERR_INVALID_SCANOUT_ID: u32 = 0x1202;
const RESP_ERR_INVALID_RESOURCE_ID: u32 = 0x1203;
const RESP_ERR_INVALID_CONTEXT_ID: u32 = 0x1204;
const RESP_ERR_INVALID_PARAMETER: u32 = 0x1205;

const FMT_BGRA: u32 = 1;
const FMT_BGRX: u32 = 2;
const FMT_ARGB: u32 = 3;
const FMT_XRGB: u32 = 4;
const FMT_RGBA: u32 = 67;
const FMT_XBGR: u32 = 68;
const FMT_ABGR: u32 = 121;
const FMT_RGBX: u32 = 134;
/// Half floats (R,G,B,A, linear extended sRGB): xnuhost's own code, include/xnuhost/pixels.h.
const FMT_RGBA16F: u32 = VIRTIO_GPU_FORMAT_RGBA16F;

const FLAG_FENCE: u32 = 1;
const FLAG_RING_IDX: u32 = 2;
const MAP_INFO_POOL: u32 = 1 << 31;
const F_VIRGL: u64 = 1 << 0;
const F_RESOURCE_BLOB: u64 = 1 << 3;
const F_CONTEXT_INIT: u64 = 1 << 4;
const F_CREATE_GUEST_HANDLE: u64 = 1 << 6;

const MAX_RES: usize = 64;
/// The guest display's MaxEntries (DroidVMVirtioGpu.h: 64 MiB in 4 KiB pages): a 2D surface of scattered 4 KiB pages
/// (1440x3120 has 4388)
const MAX_BACKING: u32 = 16384;
const MAX_CTX: usize = 128;
/// The guest's 3D blobs: DroidVMVirtioGpu3D.cpp MaxBlobEntries, (HugeRequest - sizeof(CreateBlob)) / sizeof(Entry) =
/// (1 MiB - 56) / 16, one entry a page of up to 256 MiB of scattered pages; the request is the 1 MiB `command` takes.
/// It was 16384 (the display's MaxEntries), and an 80 MiB blob of single pages (20480 entries: Unity2025Poster,
/// 2026-11-23 18:24) was refused. udmabufs() splits a blob into pieces of at most 1024 runs and 64 MiB.
const MAX_BLOB_ENTRIES: u32 = ((1 << 20) - 56) / 16;
/// gpu-blob-entries= (docs/switches.md): the most the device takes, MAX_BLOB_ENTRIES unless the config asks fewer (16384:
/// the size before 78c4b86).
static BLOB_ENTRIES: AtomicU32 = AtomicU32::new(MAX_BLOB_ENTRIES);

/// session.rs, once before the device starts.
pub fn set_blob_entries(n: u32) {
    BLOB_ENTRIES.store(n.min(MAX_BLOB_ENTRIES), Ordering::Relaxed);
}
/// The live blobs at most (C: an open-addressed table of 1 << 15 slots, three quarters full at most).
const MAX_BLOBS: usize = (1 << 15) / 4 * 3;
const WORKER_IOV: usize = 256;
const HDR: usize = 24;

fn format_known(f: u32) -> bool {
    matches!(f, FMT_BGRA | FMT_BGRX | FMT_ARGB | FMT_XRGB | FMT_RGBA | FMT_XBGR | FMT_ABGR | FMT_RGBX | FMT_RGBA16F)
}

/// Bytes a pixel of a scanout format takes in guest memory.
fn format_bpp(f: u32) -> u32 {
    if f == FMT_RGBA16F {
        8
    } else {
        4
    }
}

/// The command header (struct virtio_gpu_ctrl_hdr, 24 bytes).
#[derive(Clone, Copy, Debug, Default)]
struct Hdr {
    kind: u32,
    flags: u32,
    fence: u64,
    ctx: u32,
    ring: u8,
    pad: [u8; 3],
}

impl Hdr {
    fn decode(b: &[u8]) -> Hdr {
        Hdr {
            kind: le::u32(b, 0),
            flags: le::u32(b, 4),
            fence: le::u64(b, 8),
            ctx: le::u32(b, 16),
            ring: b[20],
            pad: [b[21], b[22], b[23]],
        }
    }

    fn encode(&self, out: &mut [u8]) {
        out[0..4].copy_from_slice(&self.kind.to_le_bytes());
        out[4..8].copy_from_slice(&self.flags.to_le_bytes());
        out[8..16].copy_from_slice(&self.fence.to_le_bytes());
        out[16..20].copy_from_slice(&self.ctx.to_le_bytes());
        out[20] = self.ring;
        out[21..24].copy_from_slice(&self.pad);
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
struct Rect {
    x: u32,
    y: u32,
    w: u32,
    h: u32,
}

impl Rect {
    fn decode(b: &[u8]) -> Rect {
        Rect { x: le::u32(b, 0), y: le::u32(b, 4), w: le::u32(b, 8), h: le::u32(b, 12) }
    }

    fn ok(&self, w: u32, h: u32) -> bool {
        self.w != 0 && self.h != 0 && self.x <= w && self.y <= h && self.w <= w - self.x && self.h <= h - self.y
    }

    /// Clipped to a display of `w` x `h`.
    fn clip(&self, w: u32, h: u32) -> (u32, u32) {
        let cw = if self.x < w { self.w.min(w - self.x) } else { 0 };
        let ch = if self.y < h { self.h.min(h - self.y) } else { 0 };
        (cw, ch)
    }
}

/// Guest memory `[pa, pa + len)` as bytes, when it is all RAM.
///
/// The guest does not change a buffer it gave the device until the device answers (virtio's contract); a guest that
/// does anyway only gets wrong pixels: no Rust invariant hangs on a byte's value.
fn guest<'a>(pa: u64, len: u64) -> Option<&'a [u8]> {
    let p = xh_core::hooks::ram(pa, len)?;
    // SAFETY: the hook says the whole range is mapped guest RAM, mapped for the process's life (see above).
    Some(unsafe { std::slice::from_raw_parts(p.as_ptr(), len as usize) })
}

/// Copies `out.len()` bytes at linear `offset` of guest segments into `out`.
fn segments_read(entries: &[Entry], mut offset: u64, out: &mut [u8]) -> bool {
    let mut at = 0;
    for e in entries {
        if at == out.len() {
            break;
        }
        let size = e.length as u64;
        if offset >= size {
            offset -= size;
            continue;
        }
        let n = (size - offset).min((out.len() - at) as u64);
        let Some(p) = guest(e.addr + offset, n) else { return false };
        out[at..at + n as usize].copy_from_slice(p);
        at += n as usize;
        offset = 0;
    }
    at == out.len()
}

/// Byte order of a format's pixel in guest memory -> B,G,R,X.
fn convert(to: &mut [u8], from: &[u8], format: u32, pixels: usize) {
    let (to, from) = (&mut to[..pixels * 4], &from[..pixels * 4]);
    match format {
        FMT_BGRA | FMT_BGRX => to.copy_from_slice(from),
        FMT_RGBA | FMT_RGBX => {
            for (t, f) in to.as_chunks_mut::<4>().0.iter_mut().zip(from.as_chunks::<4>().0) {
                t.copy_from_slice(&[f[2], f[1], f[0], f[3]]);
            }
        }
        FMT_ARGB | FMT_XRGB => {
            for (t, f) in to.as_chunks_mut::<4>().0.iter_mut().zip(from.as_chunks::<4>().0) {
                t.copy_from_slice(&[f[3], f[2], f[1], f[0]]);
            }
        }
        _ => {
            // ABGR, XBGR
            for (t, f) in to.as_chunks_mut::<4>().0.iter_mut().zip(from.as_chunks::<4>().0) {
                t.copy_from_slice(&[f[1], f[2], f[3], f[0]]);
            }
        }
    }
}

/// A row of a scanout format's pixels into the display's (`dformat`). Half floats into half floats are copied; into
/// 8 bits they are encoded to sRGB and clamped (what is outside sRGB and above white is lost, as in the guest's own CPU
/// conversion); 8-bit pixels into half floats are decoded to linear light.
fn convert_to(to: &mut [u8], dformat: u32, from: &[u8], format: u32, n: usize) {
    if format == FMT_RGBA16F {
        if dformat == RGBA16F {
            to[..n * 8].copy_from_slice(&from[..n * 8]);
        } else {
            pixels::rgba16f_to_8(&mut to[..n * 4], &from[..n * 8], false);
        }
        return;
    }
    if dformat != RGBA16F {
        convert(to, from, format, n);
        return;
    }
    if format == FMT_BGRA || format == FMT_BGRX {
        pixels::bgrx8_to_rgba16f(&mut to[..n * 8], &from[..n * 4]);
        return;
    }
    let mut row = [0u8; 4 * 256]; // another byte order: through B,G,R,X, 256 pixels at a time
    let mut done = 0;
    while done < n {
        let k = (n - done).min(256);
        convert(&mut row, &from[done * 4..], format, k);
        pixels::bgrx8_to_rgba16f(&mut to[done * 8..(done + k) * 8], &row[..k * 4]);
        done += k;
    }
}

// ---- what the device needs of the rest of xnuhost ---------------------------------------------------------------------
/// The display helper's answer to a posted frame: every frame up to this seq is in its layer (or was given up on).
pub type Done = Arc<dyn Fn(u64) + Send + Sync>;

/// What the device needs of the machine: the display's frame and helper (display.rs), the session's ready rule and
/// where the boot framebuffer is. The unit tests put a fake one here.
pub trait Board: Send + Sync {
    /// xnuhost's shadow of the visible frame (None: none yet).
    fn frame(&self) -> Option<Frame>;
    /// The rectangle changed (already copied into the frame).
    fn flush(&self, x: u32, y: u32, w: u32, h: u32);
    /// The DRM back end: `write(view, rect)` copies the frame's rectangle straight into the panel's next buffer (`view`:
    /// B,G,R,X 8-bit, the frame's size), which is then put on the panel (display.rs scanout_write). Some(whether the
    /// copy went); None: no such buffer, the caller copies into the frame and calls flush.
    fn scanout_write(&self, _damage: [u32; 4], _write: &mut dyn FnMut(&Frame, [u32; 4]) -> bool) -> Option<bool> {
        None
    }
    /// Whether a helper that copies frames from guest RAM itself is connected and has the RAM.
    fn direct(&self) -> bool;
    /// Hands the helper a frame (display.rs post); false: not posted, the caller copies it.
    #[allow(clippy::too_many_arguments)]
    fn post(
        &self,
        entries: &BlobEntries,
        offset: u64,
        stride: u32,
        width: u32,
        height: u32,
        rect: [u32; 4],
        seq: u64,
        done: &Done,
    ) -> bool;
    /// A frame of the guest's own was shown (the session's ready rule; `lit`: it has content). True once the guest is
    /// ready, after which it need not be called again.
    fn guest_frame(&self, lit: bool) -> bool;
    /// The guest's boot framebuffer (boot_args video), 0 when it has none.
    fn boot_framebuffer(&self) -> u64;
}

/// xnuhost's own: display.rs, the session, the host-call vector's boot arguments.
struct Machine;

impl Board for Machine {
    fn frame(&self) -> Option<Frame> {
        crate::display::get()
    }
    fn flush(&self, x: u32, y: u32, w: u32, h: u32) {
        crate::display::flush(x, y, w, h)
    }
    fn direct(&self) -> bool {
        crate::display::direct()
    }
    fn scanout_write(&self, damage: [u32; 4], write: &mut dyn FnMut(&Frame, [u32; 4]) -> bool) -> Option<bool> {
        let [x, y, w, h] = damage;
        crate::display::scanout_write((x, y, w, h), &mut |view, (x, y, w, h)| write(view, [x, y, w, h]))
    }
    fn post(
        &self,
        e: &BlobEntries,
        offset: u64,
        stride: u32,
        width: u32,
        height: u32,
        r: [u32; 4],
        seq: u64,
        done: &Done,
    ) -> bool {
        crate::display::post(e, offset, stride, width, height, r, seq, done)
    }
    fn guest_frame(&self, lit: bool) -> bool {
        crate::session::guest_frame(lit)
    }
    fn boot_framebuffer(&self) -> u64 {
        crate::hostcalls::info().video[0]
    }
}

// ---- the device's state -----------------------------------------------------------------------------------------------
struct Resource {
    id: u32,
    format: u32,
    width: u32,
    height: u32,
    /// host copy, in the display's pixels (dformat: B,G,R,X 8-bit or R,G,B,A half floats)
    pixels: Vec<u8>,
    dformat: u32,
    dbpp: u32,
    backing: Vec<Entry>,
}

/// An immutable guest segment table shared by the blob and queued display frames.
pub(crate) type BlobEntries = Arc<Vec<Entry>>;

/// A blob resource. Guest blobs (GUEST: the display's surfaces; HOST3D_GUEST: a context's BOs) keep the guest's
/// segments, so a blob can be a scanout; HOST3D blobs (a context's shmem) are the renderer's alone.
struct Blob {
    mem: u32,
    size: u64,
    entries: BlobEntries,
    /// True when created by or attached to a non-fast (slow-lane) context, so RESOURCE_UNREF (ctx=0) must wait behind
    /// pending slow-lane commands instead of unbinding/freeing the BO out from under a queued SUBMIT_3D.
    slow_used: bool,
}

#[derive(Clone, Copy)]
struct Ctx {
    id: u32,
    /// that context's commands are the fast lane's (the render server's: "xnu:backboardd")
    fast: bool,
}

/// The scanout when it is a blob.
#[derive(Clone, Copy, Default)]
struct Scan {
    width: u32,
    height: u32,
    format: u32,
    stride: u32,
    offset: u32,
}

/// A flush of the blob scanout handed to the display helper: set by flush_blob, posted by work() once the command's
/// reply is held as the display's (ctx 0, which no context has), and answered when the helper has the frame.
#[derive(Clone, Copy)]
struct Post {
    blob: u32,
    rect: Rect,
    seq: u64,
}

/// The copy of each scanout flush, one log line per 10 s while frames come: `display: 10 s: flushes N, copy mean X us
/// max Y us (Z MiB)` (also display.rs's DRM copy thread's, the same line), plus `display-damage:` for guest blob
/// flushes recorded via [`Self::note_damage`].
#[derive(Default)]
pub(crate) struct FlushNote {
    since: u64,
    n: u64,
    sum: u64,
    max: u64,
    total: u64,
    full: u64,
    partial: u64,
    invalid: u64,
}

impl FlushNote {
    /// One copy of `bytes` that took `took` us.
    pub(crate) fn note(&mut self, took: u64, bytes: u64) {
        let now = time::monotonic_ns() / 1000;
        self.record(now, now, took, bytes, None);
    }

    /// One guest-blob scanout copy over `[start_ns, end_ns]` (CLOCK_MONOTONIC ns), reusing those timestamps instead of
    /// reading the clock again and recording full/partial/invalid guest damage rectangles.
    pub(crate) fn note_damage(&mut self, start_ns: u64, end_ns: u64, bytes: u64, valid: bool, full: bool) {
        if start_ns == 0 || end_ns < start_ns {
            return;
        }
        let start_us = start_ns / 1000;
        let now = end_ns / 1000;
        let took = (end_ns - start_ns) / 1000;
        self.record(start_us, now, took, bytes, Some((valid, full)));
    }

    fn record(&mut self, start_us: u64, now: u64, took: u64, bytes: u64, damage: Option<(bool, bool)>) {
        if self.since == 0 {
            self.since = start_us;
        }
        self.n += 1;
        self.sum += took;
        self.total += bytes;
        self.max = self.max.max(took);
        if let Some((valid, full)) = damage {
            if !valid {
                self.invalid += 1;
            } else if full {
                self.full += 1;
            } else {
                self.partial += 1;
            }
        }
        if now >= self.since && now - self.since >= 10_000_000 {
            logi!(
                "display: {} s: flushes {}, copy mean {} us max {} us ({} MiB)",
                (now - self.since) / 1_000_000,
                self.n,
                self.sum / self.n,
                self.max,
                self.total >> 20
            );
            if damage.is_some() || self.full != 0 || self.partial != 0 || self.invalid != 0 {
                logi!(
                    "display-damage: mono_ms={} window_ms={} blob_full={} blob_partial={} blob_invalid_or_empty={}",
                    now / 1000,
                    (now - self.since) / 1000,
                    self.full,
                    self.partial,
                    self.invalid
                );
            }
            *self = FlushNote { since: now, ..FlushNote::default() };
        }
    }
}

/// Non-realtime UI utilisation clamp (`uclamp.min = 384`, matching Samsung One UI Hyper `UCLAMP_MIN_BOOST` 350-400 so
/// copy threads land on fast mid/big cores without pinning them to 3.4 GHz / 95 C; keeping `SCHED_OTHER` and existing
/// nice/cgroup/namespace). Best-effort: silently ignored on hosts without uclamp (`ENOSYS`/`EINVAL`/`EPERM`).
fn apply_ui_uclamp() {
    // SCHED_FLAG_KEEP_POLICY (0x08) | SCHED_FLAG_KEEP_PARAMS (0x10) | SCHED_FLAG_UTIL_CLAMP_MIN (0x20)
    const FLAGS: u64 = 0x08 | 0x10 | 0x20;
    const UI_UCLAMP_MIN: u32 = 384;
    while crate::task::sched_setattr_uclamp(0, FLAGS, UI_UCLAMP_MIN, 0) != 0 && xh_core::sys::errno() == libc::EINTR {}
}

/// Number of horizontal strips for large DRM scanout copies (`xh-drm-copy` + 3 persistent workers `xh-drm-cp1..3`).
const COPY_STRIPS: usize = 4;
const COPY_WORKERS: usize = COPY_STRIPS - 1;
/// Minimum rectangle dimensions to fan out across the 4-strip worker pool; smaller dirty rects stay single-threaded.
const PARALLEL_MIN_HEIGHT: u32 = 256;
const PARALLEL_MIN_PIXELS: u64 = 262_144;

/// Copies a horizontal strip `[y0..y1)` (relative to `rect.y`) of a raw-layout scanout (`FMT_BGRX`/`FMT_BGRA` ->
/// `BGRX8`, or `FMT_RGBA16F` -> `RGBA16F`) from `entries` into `strip_dst` with zero heap allocations.
///
/// `strip_dst` starts at destination row `rect.y + y0` (byte offset `(rect.y + y0) * d_stride`) and must cover at
/// least `(y1 - y0 - 1) * d_stride + (rect.x + rect.w) * bpp` bytes.
#[allow(clippy::too_many_arguments)]
fn copy_raw_strip(
    scan: &Scan,
    entries: &[Entry],
    rect: &Rect,
    y0: u32,
    y1: u32,
    d_width: u32,
    d_stride: u32,
    bpp: usize,
    strip_dst: &mut [u8],
) -> bool {
    if y0 >= y1 || rect.w == 0 {
        return true;
    }
    let strip_h = y1 - y0;
    let bpp_u64 = bpp as u64;
    let Some(row_bytes) = (rect.w as usize).checked_mul(bpp) else {
        return false;
    };
    let row_bytes_u64 = row_bytes as u64;

    // Full-width strip with matching layout and stride: copy all rows in one contiguous pass per guest segment,
    // including intermediate row padding and omitting the final row's trailing stride padding when `y1 == rect.h`
    // (which the guest blob may omit; Clysmic590/OneIOS-s25plus e5b1ccdc).
    if rect.x == 0 && rect.w == d_width && scan.stride == d_stride && (d_stride as u64) >= row_bytes_u64 {
        let Some(start) = ((rect.y as u64) + (y0 as u64))
            .checked_mul(scan.stride as u64)
            .and_then(|v| v.checked_add(scan.offset as u64))
        else {
            return false;
        };
        let bytes_opt = if y1 < rect.h {
            (strip_h as u64).checked_mul(scan.stride as u64)
        } else {
            (strip_h as u64 - 1).checked_mul(scan.stride as u64).and_then(|v| v.checked_add(row_bytes_u64))
        };
        let Some(bytes_u64) = bytes_opt else {
            return false;
        };
        let Ok(bytes) = usize::try_from(bytes_u64) else {
            return false;
        };
        let Some(dst) = strip_dst.get_mut(..bytes) else {
            return false;
        };
        return segments_read(entries, start, dst);
    }

    // General row-by-row raw path (e.g. scan.stride 5888 != d_stride 5760, or partial rect): seek `entries` once to
    // the starting segment of row `rect.y + y0`, then walk forward monotonically across rows `y0..y1`.
    let Some(first_at) = ((rect.y as u64) + (y0 as u64))
        .checked_mul(scan.stride as u64)
        .and_then(|v| v.checked_add(scan.offset as u64))
        .and_then(|v| v.checked_add(rect.x as u64 * bpp_u64))
    else {
        return false;
    };
    let mut seg = 0usize;
    let mut seg_start = 0u64;
    while seg < entries.len() {
        let Some(seg_end) = seg_start.checked_add(entries[seg].length as u64) else {
            return false;
        };
        if first_at < seg_end {
            break;
        }
        seg_start = seg_end;
        seg += 1;
    }

    let d_stride_usize = d_stride as usize;
    let Some(x_off) = (rect.x as usize).checked_mul(bpp) else {
        return false;
    };
    let scan_stride_u64 = scan.stride as u64;

    for row_idx in 0..strip_h {
        let Some(mut at) = (row_idx as u64).checked_mul(scan_stride_u64).and_then(|v| first_at.checked_add(v)) else {
            return false;
        };
        let mut left = row_bytes_u64;
        let Some(mut to) = (row_idx as usize).checked_mul(d_stride_usize).and_then(|v| v.checked_add(x_off)) else {
            return false;
        };
        if to.checked_add(row_bytes).is_none_or(|end| end > strip_dst.len()) {
            return false;
        }
        if at < seg_start {
            (seg, seg_start) = (0, 0);
        }
        while left > 0 {
            while seg < entries.len() {
                let Some(seg_end) = seg_start.checked_add(entries[seg].length as u64) else {
                    return false;
                };
                if at < seg_end {
                    break;
                }
                seg_start = seg_end;
                seg += 1;
            }
            if seg >= entries.len() {
                return false;
            }
            let inside = at - seg_start;
            let n = (entries[seg].length as u64 - inside).min(left);
            let Some(from) = guest(entries[seg].addr + inside, n) else {
                return false;
            };
            strip_dst[to..to + n as usize].copy_from_slice(from);
            to += n as usize;
            at += n;
            left -= n;
        }
    }
    true
}

#[derive(Clone, Copy)]
struct StripTask {
    entries_ptr: *const Entry,
    entries_len: usize,
    scan: Scan,
    rect: Rect,
    y0: u32,
    y1: u32,
    d_width: u32,
    d_stride: u32,
    dst_ptr: *mut u8,
    dst_len: usize,
}

// SAFETY: `StripTask` is dispatched only while the caller holds `CopyPool::call_lock` and blocks on `done_cv` until
// all workers finish; `entries_ptr..entries_len` is immutably borrowed for the entire dispatch and each strip holds a
// strictly disjoint writable slice carved from the caller's `Frame` via `split_at_mut`.
unsafe impl Send for StripTask {}

#[derive(Clone, Copy)]
struct HashStripTask {
    entries_ptr: *const Entry,
    entries_len: usize,
    offset: u64,
    stride: u32,
    width: u32,
    height: u32,
    tile: u32,
    ty0: u32,
    ty1: u32,
    out_ptr: *mut u64,
    out_len: usize,
}

// SAFETY: `HashStripTask` is dispatched only while the caller holds `CopyPool::call_lock` and blocks on `done_cv` until
// all workers finish; `entries_ptr..entries_len` is immutably borrowed for the entire dispatch and each strip holds a
// strictly disjoint writable tile-row slice carved from the caller's `out` via `split_at_mut`.
unsafe impl Send for HashStripTask {}

#[derive(Clone, Copy)]
enum PoolTask {
    Copy(StripTask),
    TileHash(HashStripTask),
}

struct PoolState {
    gen: u64,
    tasks: [Option<PoolTask>; COPY_WORKERS],
    remaining: usize,
    ok: bool,
}

struct PoolShared {
    mu: Mutex<PoolState>,
    start_cv: Condvar,
    done_cv: Condvar,
}

struct CopyPool {
    /// Serializes pool dispatches (already serialized by `d.drm_write` in production; protects concurrent unit tests).
    call_lock: Mutex<()>,
    workers: usize,
    shared: Arc<PoolShared>,
}

static COPY_POOL: OnceLock<CopyPool> = OnceLock::new();

/// Drains this CPU core's ARM64 write-combining buffer to the outer-shareable domain so non-coherent DMA consumers
/// (Qualcomm SDE DPU scanout) see every pixel written into `pgprot_writecombine` KMS dumb buffers before
/// `DRM_IOCTL_MODE_ATOMIC` flips the framebuffer.
#[inline]
pub(crate) fn wc_store_barrier() {
    #[cfg(target_arch = "aarch64")]
    // SAFETY: Pure memory barrier with no stack or flag side effects.
    unsafe {
        std::arch::asm!("dsb oshst", options(nostack, preserves_flags));
    }
}

fn copy_worker_main(shared: Arc<PoolShared>, idx: usize) {
    apply_ui_uclamp();
    let mut seen_gen = 0u64;
    loop {
        let task = {
            let mut st = lock(&shared.mu);
            while st.gen == seen_gen {
                st = shared.start_cv.wait(st).unwrap_or_else(|e| e.into_inner());
            }
            seen_gen = st.gen;
            st.tasks[idx].take()
        };
        let Some(task) = task else { continue };
        struct FinishGuard<'a> {
            shared: &'a PoolShared,
            ok: bool,
        }
        impl Drop for FinishGuard<'_> {
            fn drop(&mut self) {
                let mut st = lock(&self.shared.mu);
                if !self.ok {
                    st.ok = false;
                }
                st.remaining -= 1;
                if st.remaining == 0 {
                    self.shared.done_cv.notify_one();
                }
            }
        }
        let mut guard = FinishGuard { shared: &shared, ok: false };
        match task {
            PoolTask::Copy(task) => {
                // SAFETY: caller holds `call_lock` and blocks on `done_cv` until `remaining == 0`, keeping `entries`
                // alive and immutably borrowed for the duration of `copy_raw_strip`.
                let entries = unsafe { std::slice::from_raw_parts(task.entries_ptr, task.entries_len) };
                // SAFETY: `task.dst_ptr..task.dst_len` is a strictly disjoint writable slice carved via `split_at_mut`
                // from the caller's exclusively borrowed `Frame`, alive until `remaining` reaches 0.
                let strip_dst = unsafe { std::slice::from_raw_parts_mut(task.dst_ptr, task.dst_len) };
                guard.ok = copy_raw_strip(
                    &task.scan,
                    entries,
                    &task.rect,
                    task.y0,
                    task.y1,
                    task.d_width,
                    task.d_stride,
                    4,
                    strip_dst,
                );
                // Drain this worker core's write-combining buffer before FinishGuard signals completion to `xh-drm-copy`.
                wc_store_barrier();
            }
            PoolTask::TileHash(task) => {
                // SAFETY: caller holds `call_lock` and blocks on `done_cv` until `remaining == 0`, keeping `entries`
                // alive and immutably borrowed for the duration of `blob_tile_hashes_band`.
                let entries = unsafe { std::slice::from_raw_parts(task.entries_ptr, task.entries_len) };
                // SAFETY: `task.out_ptr..task.out_len` is a strictly disjoint writable slice of tile-row hashes carved
                // via `split_at_mut` from the caller's `out`, alive until `remaining` reaches 0.
                let strip_out = unsafe { std::slice::from_raw_parts_mut(task.out_ptr, task.out_len) };
                guard.ok = blob_tile_hashes_band(
                    entries,
                    task.offset,
                    task.stride,
                    (task.width, task.height),
                    task.tile,
                    task.ty0,
                    task.ty1,
                    strip_out,
                );
            }
        }
    }
}

fn copy_pool() -> &'static CopyPool {
    COPY_POOL.get_or_init(|| {
        let shared = Arc::new(PoolShared {
            mu: Mutex::new(PoolState { gen: 0, tasks: [None; COPY_WORKERS], remaining: 0, ok: true }),
            start_cv: Condvar::new(),
            done_cv: Condvar::new(),
        });
        let mut workers = 0usize;
        for idx in 0..COPY_WORKERS {
            let name = format!("xh-drm-cp{}", idx + 1);
            let s = shared.clone();
            if std::thread::Builder::new().name(name).spawn(move || copy_worker_main(s, idx)).is_ok() {
                workers += 1;
            } else {
                break;
            }
        }
        CopyPool { call_lock: Mutex::new(()), workers, shared }
    })
}

/// Initializes the DRM copy thread's non-realtime UI `uclamp.min` hint and spawns the persistent `xh-drm-cp1..3`
/// worker pool once before the first frame arrives.
pub(crate) fn drm_copy_init() {
    apply_ui_uclamp();
    let _ = copy_pool();
}

/// Parallel 4-strip copy for a large BGRX8 blob scanout rectangle. Returns `None` when parallel fan-out is not
/// applicable (no workers spawned or malformed narrow stride), so the caller falls back to single-threaded `rows_into`.
fn blob_rows_bgrx_parallel(scan: &Scan, entries: &[Entry], rect: &Rect, dst: &Frame) -> Option<bool> {
    let pool = copy_pool();
    if pool.workers == 0 || rect.h < (pool.workers + 1) as u32 {
        return None;
    }
    let stride = dst.stride as usize;
    let row_end_off = (rect.x as usize).checked_add(rect.w as usize)?.checked_mul(4)?;
    if stride < row_end_off {
        return None;
    }
    if entries.is_empty() {
        return Some(false);
    }

    let strips = pool.workers + 1;
    // Compute strictly disjoint row ranges and byte offsets `[start..end)` for every strip before waking workers.
    let mut bounds = [(0u32, 0u32, 0usize, 0usize); COPY_STRIPS];
    let mut prev_end = 0usize;
    for (i, slot) in bounds.iter_mut().enumerate().take(strips) {
        let y0 = (rect.h as usize * i / strips) as u32;
        let y1 = (rect.h as usize * (i + 1) / strips) as u32;
        debug_assert!(y0 < y1);
        let start_byte = (rect.y as usize).checked_add(y0 as usize)?.checked_mul(stride)?;
        let end_byte = if y1 < rect.h {
            (rect.y as usize).checked_add(y1 as usize)?.checked_mul(stride)?
        } else {
            (rect.y as usize).checked_add(y1 as usize - 1)?.checked_mul(stride)?.checked_add(row_end_off)?
        };
        assert!(start_byte >= prev_end && end_byte >= start_byte, "DRM copy strips must be strictly disjoint");
        prev_end = end_byte;
        *slot = (y0, y1, start_byte, end_byte);
    }

    // SAFETY: caller owns exclusive write access to `dst` (`d.drm_write` in production, exclusive frame in tests);
    // `split_at_mut` below partitions `px` into strictly disjoint strip slices before any worker runs.
    let px = unsafe { dst.bytes_mut() };
    if prev_end > px.len() {
        return Some(false);
    }

    let _call = lock(&pool.call_lock);

    let (y0_0, y1_0, s0, e0) = bounds[0];
    let (_, after_prefix) = px.split_at_mut(s0);
    let (strip0_dst, mut rest) = after_prefix.split_at_mut(e0 - s0);
    let mut cur_off = e0;

    let mut worker_tasks = [None; COPY_WORKERS];
    for w in 0..pool.workers {
        let (y0, y1, sb, eb) = bounds[w + 1];
        let skip = sb - cur_off;
        let (_, after_skip) = rest.split_at_mut(skip);
        let (strip_slice, tail) = after_skip.split_at_mut(eb - sb);
        rest = tail;
        cur_off = eb;
        worker_tasks[w] = Some(PoolTask::Copy(StripTask {
            entries_ptr: entries.as_ptr(),
            entries_len: entries.len(),
            scan: *scan,
            rect: *rect,
            y0,
            y1,
            d_width: dst.width,
            d_stride: dst.stride,
            dst_ptr: strip_slice.as_mut_ptr(),
            dst_len: strip_slice.len(),
        }));
    }

    {
        let mut st = lock(&pool.shared.mu);
        debug_assert_eq!(st.remaining, 0);
        st.tasks = worker_tasks;
        st.remaining = pool.workers;
        st.ok = true;
        st.gen = st.gen.wrapping_add(1);
        pool.shared.start_cv.notify_all();
    }

    // Strip 0 runs directly on `xh-drm-copy` in parallel with `xh-drm-cp1..3`.
    let my_ok = copy_raw_strip(scan, entries, rect, y0_0, y1_0, dst.width, dst.stride, 4, strip0_dst);
    // Drain strip 0's write-combining stores on this core before returning to KMS atomic commit.
    wc_store_barrier();

    let workers_ok = {
        let mut st = lock(&pool.shared.mu);
        while st.remaining > 0 {
            st = pool.shared.done_cv.wait(st).unwrap_or_else(|e| e.into_inner());
        }
        st.ok
    };

    Some(my_ok && workers_ok)
}

/// Hashes one horizontal band of tile rows `[ty0..ty1)` into `out_band` (whose length is `(ty1 - ty0) * tiles_x`).
#[allow(clippy::too_many_arguments)]
fn blob_tile_hashes_band(
    entries: &[Entry],
    offset: u64,
    stride: u32,
    (width, height): (u32, u32),
    tile: u32,
    ty0: u32,
    ty1: u32,
    out_band: &mut [u64],
) -> bool {
    let tiles_x = width.div_ceil(tile) as usize;
    let y0 = ty0.saturating_mul(tile);
    let y1 = ty1.saturating_mul(tile).min(height);
    if y0 >= y1 {
        return true;
    }
    let row_bytes = u64::from(width) * 4;
    // The segment cursor is carried across rows: rows only move forward.
    let mut seg = 0usize;
    let mut seg_start = 0u64; // the blob byte at which entries[seg] begins
    for y in y0..y1 {
        let row_start = offset + u64::from(y) * u64::from(stride);
        while seg < entries.len() && row_start >= seg_start + entries[seg].length as u64 {
            seg_start += entries[seg].length as u64;
            seg += 1;
        }
        if seg >= entries.len() {
            return false;
        }
        let row_end = row_start + row_bytes;
        let mut at = row_start;
        let mut x = 0u32;
        let mut tw = tile.min(width);
        let mut tile_end = row_start + u64::from(tw) * 4;
        let (mut sum, mut xr, mut words) = (0u64, 0u64, 0u32);
        let mut word = [0u8; 8];
        let mut have = 0usize;
        // Local to the row, so a segment search does not start over at every row.
        let (mut si, mut ss) = (seg, seg_start);
        while at < row_end {
            while si < entries.len() && at >= ss + entries[si].length as u64 {
                ss += entries[si].length as u64;
                si += 1;
            }
            if si >= entries.len() {
                return false;
            }
            let inside = at - ss;
            let take = ((ss + entries[si].length as u64).min(row_end) - at) as usize;
            let Some(from) = guest(entries[si].addr + inside, take as u64) else { return false };
            let mut off = 0usize;
            while off < take {
                let n = ((tile_end - at) as usize).min(take - off);
                feed_tile(&from[off..off + n], &mut sum, &mut xr, &mut words, &mut word, &mut have);
                off += n;
                at += n as u64;
                if at == tile_end {
                    if have > 0 {
                        word[have..].fill(0);
                        let v = u64::from_ne_bytes(word);
                        sum = sum.wrapping_add(v);
                        xr ^= v.rotate_left(words & 63);
                        words += 1;
                    }
                    let i = (y / tile - ty0) as usize * tiles_x + (x / tile) as usize;
                    out_band[i] = fold_tile_row(out_band[i], mix_tile(sum, xr, words), y);
                    x += tw;
                    if x >= width {
                        break;
                    }
                    tw = tile.min(width - x);
                    tile_end = row_start + u64::from(x + tw) * 4;
                    (sum, xr, words, have) = (0, 0, 0, 0);
                    word = [0u8; 8];
                }
            }
        }
        seg = si;
        seg_start = ss;
    }
    true
}

/// Parallel 4-strip tile hashing across [`COPY_POOL`] (`xh-drm-copy` + `xh-drm-cp1..3`). Returns `None` when the
/// frame is too small for parallel fan-out or no workers are available.
fn blob_tile_hashes_parallel(
    entries: &[Entry],
    offset: u64,
    stride: u32,
    (width, height): (u32, u32),
    tile: u32,
    out: &mut [u64],
) -> Option<bool> {
    let pool = copy_pool();
    let tiles_x = width.div_ceil(tile) as usize;
    let tiles_y = height.div_ceil(tile);
    let strips = pool.workers + 1;
    if pool.workers == 0 || tiles_y < strips as u32 || u64::from(width) * u64::from(height) < PARALLEL_MIN_PIXELS {
        return None;
    }
    let _call = lock(&pool.call_lock);
    let mut bounds = [(0u32, 0u32); COPY_STRIPS];
    for (i, slot) in bounds.iter_mut().enumerate().take(strips) {
        let ty0 = (tiles_y as usize * i / strips) as u32;
        let ty1 = (tiles_y as usize * (i + 1) / strips) as u32;
        debug_assert!(ty0 < ty1);
        *slot = (ty0, ty1);
    }
    let (ty0_0, ty1_0) = bounds[0];
    let (strip0_out, mut rest) = out.split_at_mut((ty1_0 - ty0_0) as usize * tiles_x);
    let mut worker_tasks = [None; COPY_WORKERS];
    for w in 0..pool.workers {
        let (ty0, ty1) = bounds[w + 1];
        let len = (ty1 - ty0) as usize * tiles_x;
        let (band, tail) = rest.split_at_mut(len);
        rest = tail;
        worker_tasks[w] = Some(PoolTask::TileHash(HashStripTask {
            entries_ptr: entries.as_ptr(),
            entries_len: entries.len(),
            offset,
            stride,
            width,
            height,
            tile,
            ty0,
            ty1,
            out_ptr: band.as_mut_ptr(),
            out_len: band.len(),
        }));
    }
    {
        let mut st = lock(&pool.shared.mu);
        debug_assert_eq!(st.remaining, 0);
        st.tasks = worker_tasks;
        st.remaining = pool.workers;
        st.ok = true;
        st.gen = st.gen.wrapping_add(1);
        pool.shared.start_cv.notify_all();
    }
    let my_ok = blob_tile_hashes_band(entries, offset, stride, (width, height), tile, ty0_0, ty1_0, strip0_out);
    let workers_ok = {
        let mut st = lock(&pool.shared.mu);
        while st.remaining > 0 {
            st = pool.shared.done_cv.wait(st).unwrap_or_else(|e| e.into_inner());
        }
        st.ok
    };
    Some(my_ok && workers_ok)
}

/// Hashes a BGRX blob scanout's tiles: `out` gets one u64 per `tile` x `tile` tile of the `width` x `height` frame
/// (row-major, `width.div_ceil(tile)` a row), accumulated over the tile's rows as they are read from the guest's
/// pages. Fans large frames across the 4-thread [`COPY_POOL`] (`xh-drm-copy` + `xh-drm-cp1..3`) so tile hashing never
/// runs single-threaded on the frame path. The caller zeroes `out` first; the same frame gives the same hashes however
/// the segments split it (words are assembled relative to the tile's start, across segment boundaries).
pub(crate) fn blob_tile_hashes(
    entries: &[Entry],
    offset: u64,
    stride: u32,
    (width, height): (u32, u32),
    tile: u32,
    out: &mut [u64],
) -> bool {
    if width == 0 || height == 0 || tile == 0 || u64::from(stride) < u64::from(width) * 4 {
        return false;
    }
    let tiles_x = width.div_ceil(tile);
    let tiles_y = height.div_ceil(tile);
    let needed = (tiles_x as usize).saturating_mul(tiles_y as usize);
    if out.len() < needed {
        return false;
    }
    blob_tile_hashes_parallel(entries, offset, stride, (width, height), tile, &mut out[..needed]).unwrap_or(false)
}

/// Folds one tile row's hash into the tile's. Multiplication by an odd constant (invertible) with the row index mixed
/// in: 64 identical rows (a solid tile has exactly that many) cannot cancel the way a plain rotate-and-xor does, where
/// the 64 rotations of one value xor back to zero and every solid tile then hashed to the same number.
#[inline]
fn fold_tile_row(acc: u64, row: u64, y: u32) -> u64 {
    acc.wrapping_mul(0xFF51_AFD7_ED55_8CCD).wrapping_add(row ^ u64::from(y).wrapping_mul(0x9E37_79B9_7F4A_7C15))
}

/// The mixed per-row hash of one tile row: the sum of its u64 words, their rotated xor, and the word count.
#[inline]
fn mix_tile(sum: u64, xr: u64, words: u32) -> u64 {
    let mut h = sum ^ xr.rotate_left(31) ^ u64::from(words).wrapping_mul(0x9E37_79B9_7F4A_7C15);
    h ^= h >> 33;
    h = h.wrapping_mul(0xFF51_AFD7_ED55_8CCD);
    h ^= h >> 29;
    h
}

/// Feeds one contiguous piece of a tile row into that tile's word accumulators, assembling u64 words from the
/// tile's start (a byte carry survives the piece, so a segment split does not change the hash).
#[inline]
fn feed_tile(from: &[u8], sum: &mut u64, xr: &mut u64, words: &mut u32, word: &mut [u8; 8], have: &mut usize) {
    let mut off = 0usize;
    if *have > 0 {
        let n = (8 - *have).min(from.len());
        word[*have..*have + n].copy_from_slice(&from[..n]);
        *have += n;
        off = n;
        if *have == 8 {
            let v = u64::from_ne_bytes(*word);
            *sum = sum.wrapping_add(v);
            *xr ^= v.rotate_left(*words & 63);
            *words += 1;
            *have = 0;
        }
    }
    let rest = from.len() - off;
    let whole = rest / 8;
    for j in 0..whole {
        let start = off + j * 8;
        let v = u64::from_ne_bytes(from[start..start + 8].try_into().unwrap_or_default());
        *sum = sum.wrapping_add(v);
        *xr ^= v.rotate_left(*words & 63);
        *words += 1;
    }
    let rem = rest - whole * 8;
    if rem != 0 {
        let start = off + whole * 8;
        word[*have..*have + rem].copy_from_slice(&from[start..start + rem]);
        *have += rem;
    }
}

/// A B,G,R,X/A blob scanout's rectangle `r` (x, y, w, h) from the guest's pages (`entries`; rows of `stride` bytes
/// from byte `offset`; the scanout `width` x `height`) into `dst` (B,G,R,X 8-bit) at the same coordinates, clipped to
/// both. For display.rs's DRM copy thread: fans out large rectangles across the persistent 4-strip copy pool
/// (`xh-drm-copy` + `xh-drm-cp1..3`), and stays single-threaded for small dirty rects. False: a segment is not guest
/// RAM, or the blob is shorter than the rows.
pub(crate) fn blob_rows_bgrx(
    entries: &[Entry],
    offset: u64,
    stride: u32,
    (width, height): (u32, u32),
    r: [u32; 4],
    dst: &Frame,
) -> bool {
    let Ok(offset) = u32::try_from(offset) else { return false };
    let scan = Scan { width, height, format: FMT_BGRX, stride, offset };
    let rect = Rect { x: r[0], y: r[1], w: r[2], h: r[3] };
    let (w, h) = rect.clip(width.min(dst.width), height.min(dst.height));
    if w == 0 || h == 0 {
        return true;
    }
    let clipped = Rect { x: rect.x, y: rect.y, w, h };
    if h >= PARALLEL_MIN_HEIGHT && w as u64 * h as u64 >= PARALLEL_MIN_PIXELS {
        if let Some(ok) = blob_rows_bgrx_parallel(&scan, entries, &clipped, dst) {
            return ok;
        }
    }
    Gpu::rows_into(&scan, entries, &clipped, dst, BGRX8) == RESP_OK_NODATA
}

/// What the command lanes share (C: everything `cmd` guards).
struct Core {
    res: Vec<Resource>,
    scanout_resource: u32,
    first_frame: bool,
    /// 3D: the blobs (None: the 2D device)
    blobs: Option<HashMap<u32, Blob>>,
    ctx: Vec<Ctx>,
    // The blobs the host holds (2026-11-13): bytes of the live ones, made and unref'd since the start, and the last
    // line's figures (blob_note).
    blob_bytes: u64,
    blobs_made: u64,
    blobs_unref: u64,
    blob_note_us: u64,
    noted_made: u64,
    noted_unref: u64,
    scan: Scan,
    post: Option<Post>,
    display_seq: u64,
    flush_note: FlushNote,
    /// a command's bytes (whole words: drm2kgsl reads the stream as words in place) and its response, kept
    req: Vec<u32>,
    resp: Vec<u8>,
    row: Vec<u8>,
}

/// A fenced command whose chain goes back to the guest when its context's ring passes the fence.
#[derive(Clone, Copy)]
struct Pending {
    head: u16,
    written: u32,
    ctx: u32,
    ring: u32,
    fence: u64,
    gen: u64,
}

/// The exact command used to prepare these owned dma-buf FDs, not a second guest-memory read.
struct PreparedBlob {
    request: Vec<u8>,
    chunks: Vec<gpu3d::Chunk>,
}

struct SlowJob {
    head: u16,
    gen: u64,
    iov: Vec<Viov>,
}

/// Pending submissions grouped by context and ring. Common fence completion visits only the signalled ring;
/// context teardown is rarer and preserves the original submission order across that context's rings.
#[derive(Default)]
struct PendingFences {
    contexts: HashMap<u32, ContextFences>,
}

#[derive(Default)]
struct ContextFences {
    next_order: u64,
    rings: HashMap<u32, Vec<(u64, Pending)>>,
}

/// One completion is common. Keep it inline; only a completion that retires several commands needs a Vec.
#[derive(Default)]
struct RetiredFences {
    first: Option<Pending>,
    rest: Vec<Pending>,
}

impl RetiredFences {
    fn push(&mut self, p: Pending) {
        if self.first.is_none() {
            self.first = Some(p);
        } else {
            self.rest.push(p);
        }
    }

    fn into_pending(self) -> impl Iterator<Item = Pending> {
        self.first.into_iter().chain(self.rest)
    }
}

impl PendingFences {
    fn push(&mut self, p: Pending) {
        let context = self.contexts.entry(p.ctx).or_default();
        context.rings.entry(p.ring).or_default().push((context.next_order, p));
        context.next_order = context.next_order.wrapping_add(1);
    }

    fn take_completed(&mut self, ctx: u32, ring: Option<u32>, fence: u64) -> RetiredFences {
        let mut done = RetiredFences::default();
        if let Some(ring_id) = ring {
            if let Some(queue) = self.contexts.get_mut(&ctx).and_then(|c| c.rings.get_mut(&ring_id)) {
                // Fence IDs need not arrive in numerical order. Retain preserves submission order and capacity
                // without rebuilding the queue; empty rings are reused until context teardown or reset.
                queue.retain(|&(_, p)| {
                    if p.fence > fence {
                        true
                    } else {
                        done.push(p);
                        false
                    }
                });
            }
        } else if let Some(context) = self.contexts.remove(&ctx) {
            let mut pending: Vec<_> = context.rings.into_values().flatten().collect();
            pending.sort_unstable_by_key(|(order, _)| *order);
            for (_, p) in pending {
                done.push(p);
            }
        }
        done
    }

    #[cfg(test)]
    fn is_empty(&self) -> bool {
        self.contexts.values().all(|c| c.rings.values().all(Vec::is_empty))
    }

    fn clear(&mut self) {
        self.contexts.clear();
    }
}

/// The pending fences and the lanes' bookkeeping (C: `pl`).
#[derive(Default)]
struct Lanes {
    fences: PendingFences,
    kicks: u64,
    served: u64,
    reset_requested: bool,
    fast_waiting: u32,
    /// Active fast-lane wait for a slow-lane resource (`fast_wait_res == 0` falls back to `fast_wait_before`).
    /// `slow_worker` hands `fast_waiting += 1` back atomically under `lanes` the moment the target resource is
    /// created (or `slow_done >= fast_wait_before`), preventing `slow_worker` from popping the next unrelated slow
    /// `create_blob` and grabbing `core` ahead of `worker()`.
    fast_wait_active: bool,
    fast_wait_res: u32,
    fast_wait_before: u64,
    slow: VecDeque<SlowJob>,
    slow_queued: u64,
    slow_done: u64,
}

impl Lanes {
    fn is_idle(&self) -> bool {
        self.served == self.kicks && self.slow_done == self.slow_queued
    }

    /// Return the fast lane's claim only when its resource exists or its FIFO cutoff is reached.
    fn finish_slow(&mut self, created_res: Option<u32>) -> bool {
        self.slow_done += 1;
        if !self.fast_wait_active
            || ((self.fast_wait_res == 0 || created_res != Some(self.fast_wait_res))
                && self.slow_done < self.fast_wait_before)
        {
            return false;
        }
        self.fast_wait_active = false;
        self.fast_wait_res = 0;
        self.fast_waiting += 1;
        true
    }
}

/// The virtio-gpu device.
pub struct Gpu {
    width: u32,
    height: u32,
    b: Option<Box<dyn Gpu3d>>,
    board: Arc<dyn Board>,
    prepare_blobs: bool,
    offload_frames: bool,
    // Acquired before core by the offload path. Serializes scanout changes, blob retirement, frame I/O and teardown.
    frame_io: Mutex<()>,
    core: Mutex<Core>,
    lanes: Mutex<Lanes>,
    idle: Condvar,
    // The slow worker waits for work or a turn; the fast worker waits for one slow dependency.
    slow_cv: Condvar,
    fast_cv: Condvar,
    /// bumped at every device reset, under the device's lock
    gen: AtomicU64,
    /// set by [`shutdown`] so fast/slow worker threads stop accepting commands, tear down contexts, and exit cleanly
    stopping: AtomicBool,
    /// eventfd: the control queue was kicked (written from the trap handler)
    wake: Option<OwnedFd>,
    dev: OnceLock<Weak<Virtio<Gpu>>>,
    done: OnceLock<Done>,
}

/// The board's virtio-gpu device.
pub type GpuDev = Arc<Virtio<Gpu>>;

static HALF_SAID: AtomicU32 = AtomicU32::new(0);
/// RESOURCE_CREATE_BLOBs refused as INVALID_PARAMETER (create_blob's line).
static BLOB_REFUSED: AtomicU32 = AtomicU32::new(0);

/// A view of `v`'s bytes.
fn words_as_bytes(v: &mut [u32]) -> &mut [u8] {
    // SAFETY: u32 and u8 have no invalid values; the byte view covers exactly the words' memory, borrowed mutably.
    unsafe { std::slice::from_raw_parts_mut(v.as_mut_ptr().cast(), v.len() * 4) }
}

impl Core {
    fn find(&self, id: u32) -> Option<usize> {
        if id == 0 {
            return None;
        }
        self.res.iter().position(|r| r.id == id)
    }

    fn blob(&self, id: u32) -> Option<&Blob> {
        self.blobs.as_ref()?.get(&id)
    }

    fn ctx_find(&self, id: u32) -> Option<usize> {
        if id == 0 {
            return None;
        }
        self.ctx.iter().position(|c| c.id == id)
    }

    fn blob_del(&mut self, id: u32) {
        if let Some(b) = self.blobs.as_mut().and_then(|t| t.remove(&id)) {
            self.blob_bytes -= b.size;
        }
    }

    /// The blobs the host holds, one line per 10 s while they change: `gpu: 10 s: host blobs N (M MiB), made +A unref'd
    /// +B, refused R` (R: the CREATE_BLOBs refused since the start; the first 32 each have a `virtio-gpu: blob ...
    /// refused` line naming the check). Against the guest's `oneios-gpu-memory` live count (and the sum of its own and
    /// wired MiB): the host holding more than the guest has live is blobs the guest released and the host kept; the same
    /// is the guest's own holding.
    fn blob_note(&mut self) {
        let now = time::monotonic_ns() / 1000;
        if self.blob_note_us == 0 {
            self.blob_note_us = now;
        }
        if now - self.blob_note_us < 10_000_000 {
            return;
        }
        if self.blobs_made != self.noted_made || self.blobs_unref != self.noted_unref {
            logi!(
                "gpu: {} s: host blobs {} ({} MiB), made +{} unref'd +{}, refused {}",
                (now - self.blob_note_us) / 1_000_000,
                self.blobs.as_ref().map_or(0, |t| t.len()),
                self.blob_bytes >> 20,
                self.blobs_made - self.noted_made,
                self.blobs_unref - self.noted_unref,
                BLOB_REFUSED.load(Ordering::Relaxed)
            );
        }
        self.blob_note_us = now;
        self.noted_made = self.blobs_made;
        self.noted_unref = self.blobs_unref;
    }

    /// The copy of each scanout flush, one log line per 10 s while frames come: `display: 10 s: flushes N, copy mean X
    /// us max Y us (Z MiB)` and `display-damage:` (full/partial/invalid guest damage counts). The device's one thread
    /// does it, so the guest's next commands (a frame's submissions, its blobs) wait behind it.
    fn flush_note_damage(&mut self, start_ns: u64, end_ns: u64, bytes: u64, valid: bool, full: bool) {
        self.flush_note.note_damage(start_ns, end_ns, bytes, valid, full);
    }
}

impl Gpu {
    fn dev(&self) -> Option<Arc<Virtio<Gpu>>> {
        self.dev.get()?.upgrade()
    }

    /// The display's pixels (display-format=): what a resource's host copy and a blob's flush are written in.
    fn display_format(&self) -> u32 {
        // 0: a display made before formats (B,G,R,X)
        self.board.frame().map_or(BGRX8, |d| if d.format != 0 { d.format } else { BGRX8 })
    }

    // ---- the ready rule ---------------------------------------------------------------------------------------------
    /// xh_pixels_lit of a B,G,R,X (or B,G,R,A) blob scanout read where it lies, in the guest's pages: a frame the
    /// display helper copies itself (the direct path) never reaches the display's own buffer, so that buffer cannot say
    /// whether it is lit. Before this, every session with direct frames read the stale buffer as black and
    /// session/ready waited the whole ready-content-wait (out/session-logs/2026-11-22/kbd-debug: the first frame at
    /// 4768.157 s, ready at 4888.240 s, "no frame with content in 120 s" while the helper showed iOS's frames). The same
    /// grid and level as pixels::lit.
    fn blob_lit(scan: &Scan, entries: &[Entry]) -> bool {
        let (w, h) = (scan.width, scan.height);
        let x0 = if w >= LIT_STEP { LIT_STEP / 2 } else { w / 2 };
        let y0 = if h >= LIT_STEP { LIT_STEP / 2 } else { h / 2 };
        let (mut seg, mut seg_start) = (0usize, 0u64); // the blob offset at which entries[seg] begins
        for y in (y0..h).step_by(LIT_STEP as usize) {
            for x in (x0..w).step_by(LIT_STEP as usize) {
                // rising: the segments walked once
                let at = scan.offset as u64 + y as u64 * scan.stride as u64 + x as u64 * 4;
                while seg < entries.len() && at >= seg_start + entries[seg].length as u64 {
                    seg_start += entries[seg].length as u64;
                    seg += 1;
                }
                if seg >= entries.len() {
                    return false;
                }
                if at + 4 > seg_start + entries[seg].length as u64 {
                    continue; // a pixel split between segments
                }
                if let Some(p) = guest(entries[seg].addr + (at - seg_start), 4) {
                    if p[0] > LIT_LEVEL || p[1] > LIT_LEVEL || p[2] > LIT_LEVEL {
                        return true;
                    }
                }
            }
        }
        false
    }

    /// The guest's display driver also scans out the boot framebuffer itself (DroidVMVirtioGpuDisplay.cpp's `boot`
    /// resource: the kernel console until the compositor's first frame, and later whenever a blank or CPU-copied frame
    /// was drawn there). That picture is shown like any other, but it is the console's. A frame of a surface of the
    /// guest's own goes to the session's ready rule (ready.rs) with whether the display's frame now shows anything:
    /// backboardd's first frames are black, and the guest is ready (session/ready) at the first that is not
    /// (2026-11-15). Called before the frame is posted to the display helper, so that session/ready is there when the
    /// helper sees the frame. `first_frame` stops the calls once the rule has said yes.
    fn frame_shown_check(&self, entries: &[Entry], direct_scan: Option<&Scan>) -> bool {
        let boot = self.board.boot_framebuffer();
        if !entries.is_empty() && boot != 0 && entries[0].addr == boot {
            return false;
        }
        let lit = match direct_scan {
            Some(scan) => Gpu::blob_lit(scan, entries),
            None => self.board.frame().is_some_and(|d| d.lit()),
        };
        self.board.guest_frame(lit)
    }

    fn frame_shown(&self, c: &mut Core, entries: &[Entry], direct: bool) {
        if !c.first_frame && self.frame_shown_check(entries, direct.then_some(&c.scan)) {
            c.first_frame = true;
        }
    }

    // ---- flushes ---------------------------------------------------------------------------------------------------
    /// The rows of a blob scanout's rectangle (clipped to the display) into xnuhost's frame, then the helper is told.
    /// B,G,R,X/A (the guest's display driver's format) goes straight from the guest's pages into the frame.
    fn flush_copy(&self, c: &mut Core, entries: &[Entry], rect: &Rect) -> u32 {
        let Some(d) = self.board.frame() else { return RESP_OK_NODATA };
        let same = c.scan.format == FMT_BGRX || c.scan.format == FMT_BGRA;
        // SAFETY: the device's lanes (one at a time, under `core`) are the frame's only writer.
        let px = unsafe { d.bytes_mut() };
        let mut row = std::mem::take(&mut c.row);
        row.resize(rect.w as usize * 4 + 4, 0);
        let mut status = RESP_OK_NODATA;
        for y in 0..rect.h {
            let to = (rect.y + y) as usize * d.stride as usize + rect.x as usize * 4;
            let n = rect.w as usize * 4;
            let at = c.scan.offset as u64 + (rect.y + y) as u64 * c.scan.stride as u64 + rect.x as u64 * 4;
            let into = if same { &mut px[to..to + n] } else { &mut row[..n] };
            if !segments_read(entries, at, into) {
                status = RESP_ERR_INVALID_PARAMETER;
                break;
            }
            if !same {
                convert(&mut px[to..to + n], &row, c.scan.format, rect.w as usize);
            }
        }
        c.row = row;
        if status == RESP_OK_NODATA && rect.w != 0 && rect.h != 0 {
            self.board.flush(rect.x, rect.y, rect.w, rect.h);
        }
        status
    }

    /// RESOURCE_FLUSH of a blob: when it is the scanout (SET_SCANOUT_BLOB), its rows go from the guest's pages to the
    /// display: handed to a helper that copies them itself (work() posts it), else copied here.
    fn flush_blob(&self, c: &mut Core, id: u32, rect: &Rect) -> u32 {
        let Some(d) = self.board.frame() else { return RESP_OK_NODATA };
        if id != c.scanout_resource || c.scan.width == 0 {
            return RESP_OK_NODATA;
        }
        if !rect.ok(c.scan.width, c.scan.height) {
            return RESP_ERR_INVALID_PARAMETER;
        }
        let (w, hgt) = rect.clip(d.width, d.height);
        if w == 0 || hgt == 0 {
            return RESP_OK_NODATA;
        }
        let entries = c.blob(id).unwrap().entries.clone();
        self.flush_blob_rows(c, &d, &entries, id, rect, w, hgt)
    }

    #[allow(clippy::too_many_arguments)]
    fn flush_blob_rows(
        &self,
        c: &mut Core,
        d: &Frame,
        entries: &[Entry],
        id: u32,
        rect: &Rect,
        w: u32,
        hgt: u32,
    ) -> u32 {
        let start_ns = time::monotonic_ns();
        crate::frame_path::flush(start_ns / 1000);
        let clipped = Rect { x: rect.x, y: rect.y, w, h: hgt };
        if self.b.is_some() && (c.scan.format == FMT_BGRX || c.scan.format == FMT_BGRA) && self.board.direct() {
            c.display_seq += 1;
            c.post = Some(Post { blob: id, rect: clipped, seq: c.display_seq });
            self.frame_shown(c, entries, true);
            return RESP_OK_NODATA;
        }
        let full = rect.x == 0 && rect.y == 0 && w == d.width && hgt == d.height;
        let gbpp = format_bpp(c.scan.format) as u64;
        // The DRM back end: the rows go straight into the panel's next buffer (one copy a frame, not two: until
        // 2026-11-28 into xnuhost's frame, then from it into the buffer, and the flush waited for the flip before it).
        // The rectangle copied is the damage plus what that buffer missed; clipped to the scanout.
        let scan = c.scan;
        let mut copied = 0u64;
        let mut status = RESP_OK_NODATA;
        let drm = self.board.scanout_write([rect.x, rect.y, w, hgt], &mut |view, [x, y, rw, rh]| {
            let r = Rect { x, y, w: rw, h: rh };
            let (rw, rh) = r.clip(scan.width.min(view.width), scan.height.min(view.height));
            if rw == 0 || rh == 0 {
                return true;
            }
            copied = rw as u64 * rh as u64 * gbpp;
            status = Gpu::rows_into(&scan, entries, &Rect { x, y, w: rw, h: rh }, view, BGRX8);
            status == RESP_OK_NODATA
        });
        if drm.is_some() {
            let end_ns = time::monotonic_ns();
            c.flush_note_damage(start_ns, end_ns, copied, status == RESP_OK_NODATA && w != 0 && hgt != 0, full);
            if status == RESP_OK_NODATA {
                self.frame_shown(c, entries, true); // xnuhost's frame was not written: the guest's pages say
            }
            return status;
        }
        let status = Gpu::rows_into(&c.scan, entries, &clipped, d, self.display_format());
        let end_ns = time::monotonic_ns();
        c.flush_note_damage(
            start_ns,
            end_ns,
            w as u64 * hgt as u64 * gbpp,
            status == RESP_OK_NODATA && w != 0 && hgt != 0,
            full,
        );
        if status == RESP_OK_NODATA {
            self.frame_shown(c, entries, false); // first: session/ready before the helper is told of the frame
            self.board.flush(rect.x, rect.y, w, hgt);
        }
        status
    }

    /// The rows of a blob scanout's rectangle `rect` (inside the scanout and `d`) from the guest's pages into `d`, in
    /// `dformat`, the blob's segments walked once for the whole rectangle: rows lie at rising offsets. (Each row used to
    /// be read into a buffer of its own, the segment list searched from its start for every row: 3120 rows of a
    /// 1440x3120 frame over about 1100 segments of 16 KiB pages.) A half-float scanout is 8 bytes a pixel in the guest.
    fn rows_into(scan: &Scan, entries: &[Entry], rect: &Rect, d: &Frame, dformat: u32) -> u32 {
        let (w, hgt) = (rect.w, rect.h);
        if w == 0 || hgt == 0 {
            return RESP_OK_NODATA;
        }
        let gbpp = format_bpp(scan.format) as u64;
        let dbpp = pixels::bpp(dformat) as usize;
        // SAFETY: the device serializes frame writers with `frame_io` in offload mode and otherwise with `core`. A DRM buffer's view is
        // written only by the writer display.rs gave it to.
        let px = unsafe { d.bytes_mut() };
        // The same layout in the guest and in `d` (half floats into half floats, B,G,R,X/A into B,G,R,X): a row is its
        // bytes, copied segment by segment, a pixel split between two segments too (no carry, no conversion call per
        // segment; YMGPwcca/OneiOS 8be9ec18). Every other pair goes through convert_to.
        let raw = (scan.format == FMT_RGBA16F && dformat == RGBA16F)
            || ((scan.format == FMT_BGRX || scan.format == FMT_BGRA) && dformat == BGRX8);
        if raw {
            let Some(start_byte) = (rect.y as usize).checked_mul(d.stride as usize) else {
                return RESP_ERR_INVALID_PARAMETER;
            };
            let Some(strip_dst) = px.get_mut(start_byte..) else {
                return RESP_ERR_INVALID_PARAMETER;
            };
            let ok = copy_raw_strip(scan, entries, rect, 0, hgt, d.width, d.stride, dbpp, strip_dst);
            wc_store_barrier();
            return if ok { RESP_OK_NODATA } else { RESP_ERR_INVALID_PARAMETER };
        }
        let (mut seg, mut seg_start) = (0usize, 0u64); // the blob offset at which entries[seg] begins
        for y in 0..hgt {
            let mut at = scan.offset as u64 + (rect.y + y) as u64 * scan.stride as u64 + rect.x as u64 * gbpp;
            let mut left = w as u64 * gbpp;
            let mut to = (rect.y + y) as usize * d.stride as usize + rect.x as usize * dbpp;
            let mut carry = [0u8; 8]; // a pixel split between two segments
            let mut have = 0usize;
            if at < seg_start {
                (seg, seg_start) = (0, 0); // not expected: rows only rise
            }
            while left > 0 {
                while seg < entries.len() && at >= seg_start + entries[seg].length as u64 {
                    seg_start += entries[seg].length as u64;
                    seg += 1;
                }
                if seg >= entries.len() {
                    return RESP_ERR_INVALID_PARAMETER;
                }
                let inside = at - seg_start;
                let n = (entries[seg].length as u64 - inside).min(left);
                let Some(from) = guest(entries[seg].addr + inside, n).filter(|_| n & 3 == 0) else {
                    return RESP_ERR_INVALID_PARAMETER;
                };
                let mut off = 0usize;
                if have != 0 {
                    off = (gbpp as usize - have).min(n as usize);
                    carry[have..have + off].copy_from_slice(&from[..off]);
                    have += off;
                    if have == gbpp as usize {
                        convert_to(&mut px[to..], dformat, &carry, scan.format, 1);
                        to += dbpp;
                        have = 0;
                    }
                }
                let whole = (n as usize - off) / gbpp as usize;
                let rest = n as usize - off - whole * gbpp as usize;
                convert_to(&mut px[to..], dformat, &from[off..], scan.format, whole);
                to += whole * dbpp;
                if rest != 0 {
                    let from_rest = off + whole * gbpp as usize;
                    carry[..rest].copy_from_slice(&from[from_rest..from_rest + rest]);
                    have = rest;
                }
                at += n;
                left -= n;
            }
        }
        wc_store_barrier();
        RESP_OK_NODATA
    }

    // ---- fences ----------------------------------------------------------------------------------------------------
    fn push_pending(&self, p: &Pending) {
        let Some(dev) = self.dev() else { return };
        let _g = dev.lock();
        if p.gen == self.gen.load(Ordering::Acquire) {
            dev.push(0, p.head, p.written); // a chain from before a reset is the old queue's
        }
    }

    /// Remove matching commands under the lanes lock, then notify the guest without it.
    /// A missing ring drains the whole context on teardown.
    fn retire(&self, ctx: u32, ring: Option<u32>, fence: u64) {
        let done = lock(&self.lanes).fences.take_completed(ctx, ring, fence);
        let Some(first) = done.first else { return };
        if done.rest.is_empty() {
            self.push_pending(&first);
            return;
        }

        // These fences are already complete. Return them in submission order under one device lock,
        // then notify once. The generation check remains serialized with queue reset.
        let Some(dev) = self.dev() else { return };
        let guard = dev.lock();
        let generation = self.gen.load(Ordering::Acquire);
        guard.push_batch(0, done.into_pending().filter(|p| p.gen == generation).map(|p| (p.head, p.written)));
    }

    fn hold(&self, p: Pending) {
        lock(&self.lanes).fences.push(p);
    }

    // ---- the commands ----------------------------------------------------------------------------------------------
    /// The 3D commands and the blob ones. None: not one of them (command() goes on to the 2D ones).
    fn command3d(&self, c: &mut Core, h: &Hdr, body: &[u8], resp: &mut [u8], resp_size: &mut usize) -> Option<u32> {
        let b = self.b.as_deref();
        let left = body.len();
        let resp_max = resp.len();
        let a = |i: usize| le::u32(body, i * 4);
        Some(match h.kind {
            CMD_GET_CAPSET_INFO => {
                if left < 8 || resp_max < HDR + 16 {
                    return Some(RESP_ERR_INVALID_PARAMETER);
                }
                let mut info = [0u32; 4];
                if let Some(b) = b.filter(|b| a(0) < b.capset_count()) {
                    if let Some((id, version, size)) = b.capset_info(a(0)) {
                        info[..3].copy_from_slice(&[id, version, size]);
                    }
                }
                for (i, v) in info.iter().enumerate() {
                    resp[HDR + i * 4..HDR + i * 4 + 4].copy_from_slice(&v.to_le_bytes());
                }
                *resp_size = HDR + 16;
                RESP_OK_CAPSET_INFO
            }
            CMD_GET_CAPSET => {
                if left < 8 {
                    return Some(RESP_ERR_INVALID_PARAMETER);
                }
                let n = b.map_or(0, |b| b.capset(a(0), a(1), &mut resp[HDR..]));
                if n == 0 {
                    return Some(RESP_ERR_INVALID_PARAMETER);
                }
                *resp_size = HDR + n;
                RESP_OK_CAPSET
            }
            CMD_CTX_CREATE => {
                if left < 8 {
                    return Some(RESP_ERR_INVALID_PARAMETER);
                }
                let name_len = (left - 8).min(64).min(a(0) as usize);
                let Some(b) = b.filter(|_| h.ctx != 0 && c.ctx_find(h.ctx).is_none()) else {
                    return Some(RESP_ERR_INVALID_CONTEXT_ID);
                };
                if c.ctx.len() >= MAX_CTX {
                    return Some(RESP_ERR_OUT_OF_MEMORY);
                }
                let name = &body[8..8 + name_len];
                if let Err(e) = b.ctx_create(h.ctx, a(1) & 0xff, name) {
                    return Some(if e.0 == libc::ENOMEM { RESP_ERR_OUT_OF_MEMORY } else { RESP_ERR_UNSPEC });
                }
                c.ctx.push(Ctx { id: h.ctx, fast: name.starts_with(b"xnu:backboardd") });
                // context_init's bits 8-23: the creating task's role and its thread's QoS (OneiOSAdreno.cpp
                // oneios_gpu_hint).
                b.hint(h.ctx, [(a(1) >> 8) as u8, (a(1) >> 16) as u8, 0]);
                RESP_OK_NODATA
            }
            CMD_CTX_DESTROY => {
                let Some(i) = c.ctx_find(h.ctx) else { return Some(RESP_ERR_INVALID_CONTEXT_ID) };
                if let Some(b) = b {
                    b.ctx_destroy(h.ctx);
                }
                c.ctx.remove(i);
                self.retire(h.ctx, None, 0); // its rings are gone: nothing would retire these
                RESP_OK_NODATA
            }
            CMD_SUBMIT_3D => {
                if left < 8 {
                    return Some(RESP_ERR_INVALID_PARAMETER);
                }
                if c.ctx_find(h.ctx).is_none() {
                    return Some(RESP_ERR_INVALID_CONTEXT_ID);
                }
                let size = a(0) as usize;
                if size == 0 || size > left - 8 {
                    return Some(RESP_ERR_INVALID_PARAMETER);
                }
                let b = b?;
                b.hint(h.ctx, h.pad); // the submitting task's role, QoS and frame deadline
                if b.submit(h.ctx, &body[8..8 + size]).is_err() {
                    RESP_ERR_UNSPEC
                } else {
                    RESP_OK_NODATA
                }
            }
            CMD_RESOURCE_CREATE_BLOB => return Some(self.create_blob(c, h, body, None)),
            CMD_RESOURCE_MAP_BLOB => {
                if left < 16 || resp_max < HDR + 8 {
                    return Some(RESP_ERR_INVALID_PARAMETER);
                }
                let Some(bl) = c.blob(a(0)) else { return Some(RESP_ERR_INVALID_RESOURCE_ID) };
                // Only what lies in the pool can be mapped: the guest maps pool base + offset from its own RAM.
                let mapped = b.filter(|_| bl.mem == gpu3d::BLOB_HOST3D).and_then(|b| b.map_blob(a(0)).ok());
                let Some((offset, info)) = mapped.filter(|&(o, _)| o <= u32::MAX as u64) else {
                    return Some(RESP_ERR_INVALID_PARAMETER);
                };
                resp[HDR..HDR + 4].copy_from_slice(&(info | MAP_INFO_POOL).to_le_bytes());
                resp[HDR + 4..HDR + 8].copy_from_slice(&(offset as u32).to_le_bytes());
                *resp_size = HDR + 8;
                RESP_OK_MAP_INFO
            }
            CMD_RESOURCE_UNMAP_BLOB => {
                if left < 4 {
                    return Some(RESP_ERR_INVALID_PARAMETER);
                }
                if c.blob(a(0)).is_some() {
                    RESP_OK_NODATA
                } else {
                    RESP_ERR_INVALID_RESOURCE_ID
                }
            }
            CMD_CTX_ATTACH_RESOURCE | CMD_CTX_DETACH_RESOURCE => {
                if left < 4 {
                    return Some(RESP_ERR_INVALID_PARAMETER);
                }
                let Some(ctx_idx) = c.ctx_find(h.ctx) else {
                    return Some(RESP_ERR_INVALID_CONTEXT_ID);
                };
                if c.blob(a(0)).is_none() {
                    return Some(RESP_ERR_INVALID_RESOURCE_ID);
                }
                let slow_ctx = !c.ctx[ctx_idx].fast;
                match b?.attach(h.ctx, a(0), h.kind == CMD_CTX_ATTACH_RESOURCE) {
                    Ok(()) => {
                        if slow_ctx {
                            if let Some(bl) = c.blobs.as_mut().and_then(|t| t.get_mut(&a(0))) {
                                bl.slow_used = true;
                            }
                        }
                        RESP_OK_NODATA
                    }
                    Err(_) => RESP_ERR_UNSPEC,
                }
            }
            CMD_RESOURCE_UNREF => {
                if left < 4 {
                    return Some(RESP_ERR_INVALID_PARAMETER);
                }
                let id = a(0);
                c.blob(id)?; // a 2D resource, or nothing
                if c.scanout_resource == id {
                    c.scanout_resource = 0;
                    c.scan.width = 0;
                }
                if let Some(b) = b {
                    b.unref(id);
                }
                c.blob_del(id);
                c.blobs_unref += 1;
                RESP_OK_NODATA
            }
            CMD_SET_SCANOUT_BLOB => {
                // scanout, resource, width, height, format, padding, strides[4], offsets[4]
                if left < 16 + 56 {
                    return Some(RESP_ERR_INVALID_PARAMETER);
                }
                let rect = Rect::decode(body);
                let v = |i: usize| le::u32(body, 16 + i * 4);
                if v(0) != 0 {
                    return Some(RESP_ERR_INVALID_SCANOUT_ID);
                }
                if v(1) == 0 {
                    c.scanout_resource = 0;
                    c.scan.width = 0;
                    return Some(RESP_OK_NODATA);
                }
                let Some(bl) = c.blob(v(1)).filter(|bl| !bl.entries.is_empty()) else {
                    return Some(RESP_ERR_INVALID_RESOURCE_ID);
                };
                let (w, hh, format, stride, offset) = (v(2), v(3), v(4), v(6), v(10));
                if !format_known(format) {
                    return Some(RESP_ERR_INVALID_PARAMETER);
                }
                let row = w as u64 * format_bpp(format) as u64;
                if w == 0
                    || hh == 0
                    || w > 16384
                    || hh > 16384
                    || (stride as u64) < row
                    || stride % format_bpp(format) != 0
                    || !rect.ok(w, hh)
                    || offset as u64 + (hh as u64 - 1) * stride as u64 + row > bl.size
                {
                    return Some(RESP_ERR_INVALID_PARAMETER);
                }
                if format == FMT_RGBA16F
                    && c.scan.format != FMT_RGBA16F
                    && HALF_SAID.fetch_add(1, Ordering::Relaxed) < 4
                {
                    logi!(
                        "display: the guest scans out half floats (R,G,B,A 16F, {}x{}, stride {}) onto a {} frame",
                        w,
                        hh,
                        stride,
                        pixels::name(self.display_format())
                    );
                }
                c.scanout_resource = v(1);
                c.scan = Scan { width: w, height: hh, format, stride, offset };
                RESP_OK_NODATA
            }
            _ => return None,
        })
    }

    fn prepare_blob(&self, iov: &[Viov]) -> Option<PreparedBlob> {
        if !self.prepare_blobs {
            return None;
        }
        let b = self.b.as_deref()?;
        let len = virtio::readable_len(iov);
        if !(HDR + 32..=1 << 20).contains(&len) || virtio::writable_len(iov) < HDR {
            return None;
        }
        let mut header = [0; HDR];
        if virtio::read_chain(iov, 0, &mut header) != HDR || Hdr::decode(&header).kind != CMD_RESOURCE_CREATE_BLOB {
            return None;
        }
        let mut request = vec![0; len];
        if virtio::read_chain(iov, 0, &mut request) != len {
            return None;
        }
        let entries = preflight_blob_request(&request)?;
        let start = std::time::Instant::now();
        let chunks = b.prepare_guest_blob(&entries)?;
        let elapsed = start.elapsed().as_micros();
        let n = PREPARED_BLOBS.fetch_add(1, Ordering::Relaxed);
        if n.is_multiple_of(1024) {
            logi!("virtio-gpu: prepared blob #{} outside the command lane ({} us)", n + 1, elapsed);
        }
        Some(PreparedBlob { request, chunks })
    }

    fn create_blob(&self, c: &mut Core, h: &Hdr, body: &[u8], prepared: Option<Vec<gpu3d::Chunk>>) -> u32 {
        let b = self.b.as_deref();
        let left = body.len();
        if left < 32 {
            return RESP_ERR_INVALID_PARAMETER;
        }
        let a = |i: usize| le::u32(body, i * 4);
        let (res, mem, flags, n) = (a(0), a(1), a(2), a(3)); // resource, blob_mem, blob_flags, nr_entries
        let (blob_id, size) = (le::u64(body, 16), le::u64(body, 24));
        if res == 0 || c.find(res).is_some() || c.blob(res).is_some() {
            return RESP_ERR_INVALID_RESOURCE_ID;
        }
        let guest_mem = mem == gpu3d::BLOB_GUEST || mem == gpu3d::BLOB_HOST3D_GUEST;
        let host = mem == gpu3d::BLOB_HOST3D || mem == gpu3d::BLOB_HOST3D_GUEST;
        // A refused blob is one line naming the check (the guest only logs `command 10c response 1205`; the phone's
        // 2026-11-23 13:51 session had two before the abort of drm2kgsl patch 0009, and nothing said why). Rare: the
        // first 32, then every 1024th.
        let refuse = |why: std::fmt::Arguments| {
            let k = BLOB_REFUSED.fetch_add(1, Ordering::Relaxed);
            if k < 32 || k.is_multiple_of(1024) {
                logi!(
                    "virtio-gpu: blob {} of context {} refused ({} so far): mem {} flags {:#x}, {} bytes, {} entries: {}",
                    res,
                    h.ctx,
                    k + 1,
                    mem,
                    flags,
                    size,
                    n,
                    why
                );
            }
            RESP_ERR_INVALID_PARAMETER
        };
        if !guest_mem && !host {
            return refuse(format_args!("no such blob memory"));
        }
        let max = BLOB_ENTRIES.load(Ordering::Relaxed);
        if size == 0 || n > max || (if guest_mem { n == 0 } else { n != 0 }) {
            return refuse(format_args!("size or entry count (at most {max}; guest memory needs entries)"));
        }
        if left - 32 < n as usize * 16 {
            return refuse(format_args!("the request holds {} bytes of entries, not {}", left - 32, n as usize * 16));
        }
        if host && c.ctx_find(h.ctx).is_none() {
            return RESP_ERR_INVALID_CONTEXT_ID;
        }
        let mut entries = Vec::new();
        if guest_mem {
            // The segments are guest RAM, whole host pages each (udmabuf takes nothing else), and cover the blob.
            entries.reserve_exact(n as usize);
            let mut total = 0u64;
            for i in 0..n as usize {
                let e = Entry::decode(&body[32 + i * 16..]);
                if e.length == 0 || (e.addr | e.length as u64) & 0xfff != 0 {
                    return refuse(format_args!(
                        "entry {i} at {:#x}, {} bytes, is not whole 4 KiB pages",
                        e.addr, e.length
                    ));
                }
                if xh_core::hooks::ram(e.addr, e.length as u64).is_none() {
                    return refuse(format_args!("entry {i} at {:#x}, {} bytes, is not guest RAM", e.addr, e.length));
                }
                total += e.length as u64;
                entries.push(e);
            }
            if total < size {
                return refuse(format_args!("the entries hold {total} bytes"));
            }
        }
        if c.blobs.as_ref().is_some_and(|t| t.len() >= MAX_BLOBS) {
            return RESP_ERR_OUT_OF_MEMORY;
        }
        // The renderer makes every blob of a context, and a display blob it may be asked to attach to one later.
        let made = match b {
            Some(b) if host || flags & gpu3d::BLOB_FLAG_GUEST_HANDLE != 0 => {
                if let Some(chunks) = prepared {
                    b.commit_guest_blob(h.ctx, res, mem, flags, blob_id, size, &entries, chunks)
                } else {
                    b.create_blob(if host { h.ctx } else { 0 }, res, mem, flags, blob_id, size, &entries)
                }
            }
            _ => Ok(()),
        };
        if let (Err(e), true) = (made, host) {
            return if e.0 == libc::ENOMEM { RESP_ERR_OUT_OF_MEMORY } else { RESP_ERR_UNSPEC };
        }
        let slow_used = host && c.ctx_find(h.ctx).is_some_and(|i| !c.ctx[i].fast);
        if let Some(t) = c.blobs.as_mut() {
            t.insert(res, Blob { mem, size, entries: Arc::new(entries), slow_used });
        }
        c.blob_bytes += size;
        c.blobs_made += 1;
        RESP_OK_NODATA
    }

    fn command(&self, c: &mut Core, req: &[u8], resp: &mut [u8], resp_size: &mut usize) -> u32 {
        let h = Hdr::decode(req);
        let body = &req[HDR..];
        let left = body.len();
        let resp_max = resp.len();
        *resp_size = HDR;
        if c.blobs.is_some() {
            c.blob_note();
            if let Some(status) = self.command3d(c, &h, body, resp, resp_size) {
                return status;
            }
        }
        let a = |i: usize| le::u32(body, i * 4);
        match h.kind {
            CMD_GET_DISPLAY_INFO => {
                if resp_max < HDR + 16 * 24 {
                    return RESP_ERR_UNSPEC;
                }
                resp[HDR..HDR + 16 * 24].fill(0);
                for (i, v) in [0, 0, self.width, self.height, 1, 0].iter().enumerate() {
                    resp[HDR + i * 4..HDR + i * 4 + 4].copy_from_slice(&v.to_le_bytes());
                }
                *resp_size = HDR + 16 * 24;
                RESP_OK_DISPLAY_INFO
            }
            CMD_RESOURCE_CREATE_2D => {
                if left < 16 {
                    return RESP_ERR_INVALID_PARAMETER;
                }
                let (id, format, w, hh) = (a(0), a(1), a(2), a(3));
                if id == 0 || c.find(id).is_some() || c.blob(id).is_some() {
                    return RESP_ERR_INVALID_RESOURCE_ID;
                }
                if w == 0 || hh == 0 || w > 16384 || hh > 16384 || !format_known(format) {
                    return RESP_ERR_INVALID_PARAMETER;
                }
                if c.res.len() >= MAX_RES {
                    return RESP_ERR_OUT_OF_MEMORY;
                }
                let dformat = self.display_format();
                let dbpp = pixels::bpp(dformat);
                let mut pixels = Vec::new();
                if pixels.try_reserve_exact(w as usize * hh as usize * dbpp as usize).is_err() {
                    return RESP_ERR_OUT_OF_MEMORY;
                }
                pixels.resize(w as usize * hh as usize * dbpp as usize, 0);
                c.res.push(Resource { id, format, width: w, height: hh, pixels, dformat, dbpp, backing: Vec::new() });
                RESP_OK_NODATA
            }
            CMD_RESOURCE_UNREF => {
                if left < 4 {
                    return RESP_ERR_INVALID_PARAMETER;
                }
                let Some(i) = c.find(a(0)) else { return RESP_ERR_INVALID_RESOURCE_ID };
                if c.scanout_resource == a(0) {
                    c.scanout_resource = 0;
                }
                c.res.swap_remove(i);
                RESP_OK_NODATA
            }
            CMD_RESOURCE_ATTACH_BACKING => {
                if left < 8 {
                    return RESP_ERR_INVALID_PARAMETER;
                }
                let Some(i) = c.find(a(0)) else { return RESP_ERR_INVALID_RESOURCE_ID };
                let n = a(1);
                if n == 0 || n > MAX_BACKING || left - 8 < n as usize * 16 {
                    return RESP_ERR_INVALID_PARAMETER;
                }
                c.res[i].backing = (0..n as usize).map(|k| Entry::decode(&body[8 + k * 16..])).collect();
                RESP_OK_NODATA
            }
            CMD_RESOURCE_DETACH_BACKING => {
                if left < 4 {
                    return RESP_ERR_INVALID_PARAMETER;
                }
                let Some(i) = c.find(a(0)) else { return RESP_ERR_INVALID_RESOURCE_ID };
                c.res[i].backing = Vec::new();
                RESP_OK_NODATA
            }
            CMD_SET_SCANOUT => {
                if left < 24 {
                    return RESP_ERR_INVALID_PARAMETER;
                }
                let rect = Rect::decode(body);
                let (scanout, id) = (a(4), a(5));
                if scanout != 0 {
                    return RESP_ERR_INVALID_SCANOUT_ID;
                }
                if id == 0 {
                    c.scanout_resource = 0; // scanout disabled
                    return RESP_OK_NODATA;
                }
                let Some(i) = c.find(id) else { return RESP_ERR_INVALID_RESOURCE_ID };
                if !rect.ok(c.res[i].width, c.res[i].height) {
                    return RESP_ERR_INVALID_PARAMETER;
                }
                c.scanout_resource = id;
                c.scan.width = 0;
                RESP_OK_NODATA
            }
            CMD_TRANSFER_TO_HOST_2D => {
                if left < 28 {
                    return RESP_ERR_INVALID_PARAMETER;
                }
                let rect = Rect::decode(body);
                let (offset, id) = (le::u64(body, 16), a(6));
                let Some(i) = c.find(id) else { return RESP_ERR_INVALID_RESOURCE_ID };
                let mut row = std::mem::take(&mut c.row);
                let r = &mut c.res[i];
                if !rect.ok(r.width, r.height) || r.backing.is_empty() {
                    c.row = row;
                    return RESP_ERR_INVALID_PARAMETER;
                }
                let gbpp = format_bpp(r.format) as u64;
                row.resize(rect.w as usize * gbpp as usize, 0);
                let mut status = RESP_OK_NODATA;
                for y in 0..rect.h {
                    // `offset` is where the rectangle's first pixel is in the backing; rows follow at the resource's
                    // stride.
                    if !segments_read(&r.backing, offset + y as u64 * r.width as u64 * gbpp, &mut row) {
                        status = RESP_ERR_INVALID_PARAMETER;
                        break;
                    }
                    let to = ((rect.y + y) as usize * r.width as usize + rect.x as usize) * r.dbpp as usize;
                    convert_to(&mut r.pixels[to..], r.dformat, &row, r.format, rect.w as usize);
                }
                c.row = row;
                status
            }
            CMD_RESOURCE_FLUSH => {
                if left < 20 {
                    return RESP_ERR_INVALID_PARAMETER;
                }
                let rect = Rect::decode(body);
                let id = a(4);
                if c.blob(id).is_some() {
                    return self.flush_blob(c, id, &rect);
                }
                let Some(i) = c.find(id) else { return RESP_ERR_INVALID_RESOURCE_ID };
                if !rect.ok(c.res[i].width, c.res[i].height) {
                    return RESP_ERR_INVALID_PARAMETER;
                }
                let d = self.board.frame();
                if let Some(d) =
                    d.filter(|_| id == c.scanout_resource && c.res[i].dbpp == pixels::bpp(self.display_format()))
                {
                    let (w, hgt) = rect.clip(d.width, d.height);
                    let r = &c.res[i];
                    let bpp = r.dbpp as usize;
                    // SAFETY: the device's lanes (one at a time, under `core`) are the frame's only writer.
                    let px = unsafe { d.bytes_mut() };
                    for y in 0..hgt as usize {
                        let (ry, n) = (rect.y as usize + y, w as usize * bpp);
                        let to = ry * d.stride as usize + rect.x as usize * bpp;
                        let from = (ry * r.width as usize + rect.x as usize) * bpp;
                        px[to..to + n].copy_from_slice(&r.pixels[from..from + n]);
                    }
                    wc_store_barrier();
                    let backing = std::mem::take(&mut c.res[i].backing);
                    self.frame_shown(c, &backing, false); // first: session/ready before the helper is told of the frame
                    c.res[i].backing = backing;
                    if w != 0 && hgt != 0 {
                        self.board.flush(rect.x, rect.y, w, hgt);
                    }
                }
                RESP_OK_NODATA
            }
            _ => RESP_ERR_UNSPEC,
        }
    }

    /// Runs the command of a chain on queue 0 and writes its response. Returns the response's length (0: a chain that
    /// is no command), the command's header and the status. With `core` held (C: `cmd`).
    fn serve(
        &self,
        c: &mut Core,
        iov: &[Viov],
        prepared: Option<PreparedBlob>,
        header: Option<&[u8; HDR]>,
    ) -> (u32, Hdr, u32) {
        // Gather the readable parts (the command), find the writable ones (the response).
        let (req_size, resp_max) = (virtio::readable_len(iov), virtio::writable_len(iov));
        if !(HDR..=1 << 20).contains(&req_size) || resp_max < HDR {
            return (0, Hdr::default(), 0);
        }
        let mut req = std::mem::take(&mut c.req);
        let mut resp = std::mem::take(&mut c.resp);
        let mut prepared_chunks = None;
        let prepared_request;
        let req_bytes: &[u8] = if let Some(PreparedBlob { request, chunks }) = prepared {
            prepared_request = request;
            prepared_chunks = Some(chunks);
            &prepared_request
        } else {
            req.clear();
            req.resize(req_size.div_ceil(4), 0);
            let bytes = &mut words_as_bytes(&mut req)[..req_size];
            virtio::read_chain(iov, 0, bytes);
            if let Some(header) = header {
                // Lock selection used these bytes. Never dispatch a second, different guest header.
                bytes[..HDR].copy_from_slice(header);
            }
            bytes
        };
        resp.clear();
        resp.resize(resp_max.max(4096), 0);
        let input = Hdr::decode(req_bytes);
        let mut resp_size = HDR;
        let status = if let Some(chunks) = prepared_chunks {
            c.blob_note();
            self.create_blob(c, &input, &req_bytes[HDR..], Some(chunks))
        } else {
            self.command(c, req_bytes, &mut resp[..resp_max], &mut resp_size)
        };
        let out = self.answer(&input, status);
        out.encode(&mut resp);
        let resp_size = resp_size.min(resp_max);
        virtio::write_chain(iov, 0, &resp[..resp_size]);
        c.req = req;
        c.resp = resp;
        (resp_size as u32, input, status)
    }

    /// The cursor queue's chain: accepted, not drawn.
    fn serve_cursor(&self, iov: &[Viov]) -> u32 {
        let req_size = virtio::readable_len(iov);
        if !(HDR..=1 << 20).contains(&req_size) || virtio::writable_len(iov) < HDR {
            return 0;
        }
        let mut h = [0u8; HDR];
        virtio::read_chain(iov, 0, &mut h);
        let mut resp = [0u8; HDR];
        self.answer(&Hdr::decode(&h), RESP_OK_NODATA).encode(&mut resp);
        virtio::write_chain(iov, 0, &resp);
        HDR as u32
    }

    fn answer(&self, input: &Hdr, status: u32) -> Hdr {
        let mut out = Hdr { kind: status, ..Hdr::default() };
        if input.flags & FLAG_FENCE != 0 {
            out.flags = input.flags & (FLAG_FENCE | FLAG_RING_IDX);
            out.fence = input.fence;
            out.ctx = input.ctx;
            out.ring = input.ring;
        }
        out
    }

    fn teardown(&self, c: &mut Core) {
        c.res.clear();
        c.scanout_resource = 0;
        c.scan.width = 0;
        let Some(blobs) = c.blobs.as_mut() else { return };
        // Destroy contexts first so KGSL draw contexts detach and drain any in-flight GPU work before guest blobs are
        // unbound/freed on a device reset.
        for ctx in c.ctx.drain(..) {
            if let Some(b) = self.b.as_deref() {
                b.ctx_destroy(ctx.id);
            }
        }
        if let Some(b) = self.b.as_deref() {
            for id in blobs.keys() {
                b.unref(*id);
            }
        }
        blobs.clear();
        c.blob_bytes = 0;
        lock(&self.lanes).fences.clear(); // their chains were the old queue's
    }

    // ---- the 3D device's control queue: its own threads --------------------------------------------------------------
    fn wake(&self, reset: bool) {
        {
            let mut l = lock(&self.lanes);
            l.kicks += 1;
            if reset {
                l.reset_requested = true;
            }
        }
        if let Some(fd) = &self.wake {
            let one = 1u64.to_ne_bytes();
            // SAFETY: writes 8 bytes of ours to our eventfd.
            let _ = xh_core::fd::retry(|| unsafe { libc::write(fd.as_raw_fd(), one.as_ptr().cast(), 8) });
        }
    }

    fn slow_pending(&self) -> bool {
        let l = lock(&self.lanes);
        l.slow_done != l.slow_queued
    }

    /// Complete a validated blob flush with frame_io held, but without core over display or pixel work.
    fn work_blob_flush(&self, head: u16, iov: &[Viov], gen: u64, input: Hdr, rect: Rect, id: u32) -> Option<u32> {
        let mut c = lock(&self.core);
        let blob = c.blob(id)?;
        let scan = c.scan;
        let plan = match self.board.frame() {
            Some(d) if id == c.scanout_resource && scan.width != 0 => {
                if !rect.ok(scan.width, scan.height) {
                    Err(RESP_ERR_INVALID_PARAMETER)
                } else {
                    let (w, h) = rect.clip(d.width, d.height);
                    if w == 0 || h == 0 {
                        Err(RESP_OK_NODATA)
                    } else {
                        Ok((d, Rect { w, h, ..rect }, blob.entries.clone(), !c.first_frame))
                    }
                }
            }
            _ => Err(RESP_OK_NODATA),
        };
        let direct = plan.is_ok() && matches!(scan.format, FMT_BGRX | FMT_BGRA) && self.board.direct();
        let seq = if direct {
            c.display_seq += 1;
            c.display_seq
        } else {
            0
        };
        drop(c);

        let live = || gen == self.gen.load(Ordering::Acquire) && !self.stopping.load(Ordering::Acquire);
        let p = Pending { head, written: HDR as u32, ctx: 0, ring: 0, fence: seq, gen };
        let respond = |status| {
            let Some(dev) = self.dev() else { return false };
            // Reset owns the same device lock while it replaces the queues. Do not write into a reused response slot.
            let _queue = dev.lock();
            if !live() {
                return false;
            }
            let mut bytes = [0; HDR];
            self.answer(&input, status).encode(&mut bytes);
            virtio::write_chain(iov, 0, &bytes);
            true
        };
        if !live() {
            return Some(RESP_ERR_UNSPEC);
        }
        let (d, clipped, entries, need_first_frame) = match plan {
            Ok(plan) => plan,
            Err(status) => {
                if respond(status) {
                    self.finish_frame_copy(input, status, p);
                }
                return Some(status);
            }
        };

        let start = time::monotonic_ns();
        crate::frame_path::flush(start / 1000);
        if direct {
            if need_first_frame {
                self.note_shown(&entries, Some(&scan));
            }
            if !live() {
                return Some(RESP_ERR_UNSPEC);
            }
            // The helper is allowed to acknowledge inline. Publish the response and fence before calling it.
            if !respond(RESP_OK_NODATA) {
                return Some(RESP_ERR_UNSPEC);
            }
            self.hold(p);
            let r = [clipped.x, clipped.y, clipped.w, clipped.h];
            let done = self.done.get().expect("the device's done");
            if !live()
                || !self.board.post(&entries, scan.offset as u64, scan.stride, scan.width, scan.height, r, seq, done)
            {
                if live() {
                    let format = if d.format == 0 { BGRX8 } else { d.format };
                    // Unlike normal copy, a helper refusal keeps the already-written successful command response.
                    if Gpu::rows_into(&scan, &entries, &clipped, &d, format) == RESP_OK_NODATA && live() {
                        self.board.flush(r[0], r[1], r[2], r[3]);
                    }
                }
                self.retire(0, Some(0), seq);
            }
            return Some(RESP_OK_NODATA);
        }

        let gbpp = format_bpp(scan.format) as u64;
        let mut bytes = 0;
        let mut status = RESP_OK_NODATA;
        let drm = self.board.scanout_write([clipped.x, clipped.y, clipped.w, clipped.h], &mut |view, [x, y, w, h]| {
            let r = Rect { x, y, w, h };
            let (w, h) = r.clip(scan.width.min(view.width), scan.height.min(view.height));
            if w == 0 || h == 0 {
                return true;
            }
            bytes = w as u64 * h as u64 * gbpp;
            status = Gpu::rows_into(&scan, &entries, &Rect { w, h, ..r }, view, BGRX8);
            status == RESP_OK_NODATA
        });
        if drm.is_none() && live() {
            let format = if d.format == 0 { BGRX8 } else { d.format };
            bytes = clipped.w as u64 * clipped.h as u64 * gbpp;
            status = Gpu::rows_into(&scan, &entries, &clipped, &d, format);
        }
        let end = time::monotonic_ns();
        if !live() {
            return Some(RESP_ERR_UNSPEC);
        }
        let full = clipped.x == 0 && clipped.y == 0 && clipped.w == d.width && clipped.h == d.height;
        lock(&self.core).flush_note_damage(start, end, bytes, status == RESP_OK_NODATA, full);
        if status == RESP_OK_NODATA {
            if need_first_frame {
                self.note_shown(&entries, drm.is_some().then_some(&scan));
            }
            if drm.is_none() && live() {
                self.board.flush(clipped.x, clipped.y, clipped.w, clipped.h);
            }
        }
        if respond(status) {
            self.finish_frame_copy(input, status, p);
        }
        Some(status)
    }

    fn finish_frame_copy(&self, input: Hdr, status: u32, p: Pending) {
        // Preserve context fences on copied frames, including when the renderer completes a fence inline.
        if status < RESP_ERR_UNSPEC && input.flags & (FLAG_FENCE | FLAG_RING_IDX) == (FLAG_FENCE | FLAG_RING_IDX) {
            let c = lock(&self.core);
            if c.ctx_find(input.ctx).is_some() {
                let ring = input.ring as u32;
                self.hold(Pending { ctx: input.ctx, ring, fence: input.fence, ..p });
                if self.b.as_deref().unwrap().submit_fence(input.ctx, ring, input.fence).is_err() {
                    self.retire(input.ctx, Some(ring), input.fence);
                }
                return;
            }
        }
        self.push_pending(&p);
    }

    fn note_shown(&self, entries: &[Entry], direct_scan: Option<&Scan>) {
        if self.frame_shown_check(entries, direct_scan) {
            lock(&self.core).first_frame = true;
        }
    }

    /// Serves a chain and answers it (now, or when its fence retires). With `may_wait`, a command that names a
    /// resource the slow lane may still be making is not answered: None, and the caller runs it again later.
    fn work(&self, head: u16, iov: &[Viov], gen: u64, may_wait: bool, prepared: Option<PreparedBlob>) -> Option<u32> {
        let mut raw = [0; HDR];
        let header =
            (self.offload_frames && prepared.is_none() && virtio::read_chain(iov, 0, &mut raw) == HDR).then_some(&raw);
        let input = header.map(|raw| Hdr::decode(raw));
        let _frame_io = input
            .filter(|h| {
                matches!(h.kind, CMD_RESOURCE_FLUSH | CMD_SET_SCANOUT | CMD_SET_SCANOUT_BLOB | CMD_RESOURCE_UNREF)
            })
            .map(|_| lock(&self.frame_io));
        if (prepared.is_some() || self.offload_frames)
            && (gen != self.gen.load(Ordering::Acquire) || self.stopping.load(Ordering::Acquire))
        {
            return Some(RESP_ERR_UNSPEC);
        }
        if let Some(input) = input.filter(|h| h.kind == CMD_RESOURCE_FLUSH) {
            let mut body = [0; 20];
            if virtio::readable_len(iov) <= 1 << 20
                && virtio::writable_len(iov) >= HDR
                && virtio::read_chain(iov, HDR, &mut body) == body.len()
            {
                let id = le::u32(&body, 16);
                if let Some(status) = self.work_blob_flush(head, iov, gen, input, Rect::decode(&body), id) {
                    return Some(status);
                }
            }
        }
        let mut c = lock(&self.core);
        if prepared.is_some() && (gen != self.gen.load(Ordering::Acquire) || self.stopping.load(Ordering::Acquire)) {
            return Some(RESP_ERR_UNSPEC);
        }
        let (written, input, status) = self.serve(&mut c, iov, prepared, header);
        // A command of the fast lane that names a resource the slow lane has not made yet (an app's IOSurface the render
        // server attaches, the unref of an app's blob) waits for the slow lane's commands that came before it, and runs
        // again.
        if may_wait && status == RESP_ERR_INVALID_RESOURCE_ID && self.slow_pending() {
            return None;
        }
        // A command fenced on a context's ring is returned when the ring passes the fence; any other at once (a fence
        // on the device's own ring has nothing to wait for: the 2D commands are done when they return).
        let hold = written > 0
            && status < RESP_ERR_UNSPEC
            && input.flags & FLAG_FENCE != 0
            && input.flags & FLAG_RING_IDX != 0
            && c.ctx_find(input.ctx).is_some();
        let mut p = Pending { head, written, ctx: input.ctx, ring: input.ring as u32, fence: input.fence, gen };
        if let Some(post) = c.post.take() {
            // A frame for the helper: its flush is answered when the helper has it in the layer. Held before it is
            // posted, since the answer may come first. Not posted after all (the helper went): copied here, answered
            // now.
            (p.ctx, p.ring, p.fence) = (0, 0, post.seq);
            self.hold(p);
            let entries = &c.blob(post.blob).unwrap().entries;
            let r = post.rect;
            let done = self.done.get().expect("the device's done");
            let s = c.scan;
            let posted = self.board.post(
                entries,
                s.offset as u64,
                s.stride,
                s.width,
                s.height,
                [r.x, r.y, r.w, r.h],
                post.seq,
                done,
            );
            if !posted {
                let entries = entries.clone();
                self.flush_copy(&mut c, &entries, &r);
                self.retire(0, Some(0), post.seq);
            }
            return Some(status);
        }
        if !hold {
            self.push_pending(&p);
            return Some(status);
        }
        self.hold(p);
        // May retire it before it returns. A refused fence is retired here.
        let b = self.b.as_deref().expect("a 3D device");
        if b.submit_fence(input.ctx, input.ring as u32, input.fence).is_err() {
            self.retire(input.ctx, Some(input.ring as u32), input.fence);
        }
        Some(status)
    }

    /// The fast lane's claim on `core`: from its first command to the ring's end, dropped while it waits for the slow
    /// lane. A mutex is not fair: the slow lane's thread, unlocking and locking it again on its own CPU between an
    /// app's blobs, mostly won it back, and a frame of the render server waited for several blobs, not one. And between
    /// two commands of the fast lane's thread (the lane choice of an app's next blob, then the render server's submit)
    /// the slow lane took the next blob's turn.
    fn fast_want(&self, on: bool) {
        let mut l = lock(&self.lanes);
        if on {
            l.fast_waiting += 1;
        } else {
            l.fast_waiting -= 1;
            if l.fast_waiting == 0 {
                self.slow_cv.notify_one();
            }
        }
    }

    /// Whether a command is the slow lane's: a non-render-server context's command, or a ctx-0 `CMD_RESOURCE_UNREF`
    /// while slow-lane work is pending for a resource that a slow context created, attached, or may still be creating.
    /// Routing those unrefs onto the slow lane preserves FIFO order after queued slow `SUBMIT_3D` / `DETACH` without
    /// stalling the fast lane's own blobs (`backboardd`). Context creation stays in the fast lane (it decides the lane
    /// of what follows).
    fn slow_lane(&self, h: &Hdr, chain: &[Viov]) -> bool {
        if h.kind == CMD_CTX_CREATE {
            return false;
        }
        if h.ctx == 0 {
            if h.kind != CMD_RESOURCE_UNREF || !self.slow_pending() {
                return false;
            }
            let Some(res_id) = peek_body_u32(chain) else { return false };
            let c = lock(&self.core);
            return match c.blob(res_id) {
                Some(bl) => bl.slow_used,
                None => c.find(res_id).is_none(), // not a 2D resource: may be a slow CREATE_BLOB still queued
            };
        }
        let mut c = lock(&self.core);
        let slow = c.ctx.iter().find(|x| x.id == h.ctx).is_some_and(|x| !x.fast);
        if slow && (h.kind == CMD_CTX_ATTACH_RESOURCE || h.kind == CMD_CTX_DETACH_RESOURCE) {
            if let Some(res_id) = peek_body_u32(chain) {
                if let Some(bl) = c.blobs.as_mut().and_then(|t| t.get_mut(&res_id)) {
                    bl.slow_used = true;
                }
            }
        }
        slow
    }
}

/// The header of a chain, read without taking it (None: shorter than a header).
fn peek_hdr(iov: &[Viov]) -> Option<Hdr> {
    let mut h = [0u8; HDR];
    (virtio::read_chain(iov, 0, &mut h) == HDR).then(|| Hdr::decode(&h))
}

/// First 32-bit word of a command's body (resource_id for UNREF / ATTACH / DETACH), read without taking the chain.
fn peek_body_u32(iov: &[Viov]) -> Option<u32> {
    let mut buf = [0u8; HDR + 4];
    (virtio::read_chain(iov, 0, &mut buf) == HDR + 4).then(|| le::u32(&buf, HDR))
}

/// Extracts the referenced resource ID from a control-queue command chain when it failed with
/// `RESP_ERR_INVALID_RESOURCE_ID`, so the fast lane can wake as soon as that specific resource is registered instead
/// of draining every unrelated slow-lane `create_blob` queued behind it. Returns `None` for create commands or
/// unrecognized/truncated chains (which fall back to the `slow_done >= before` bound).
fn missing_resource_id(iov: &[Viov]) -> Option<u32> {
    let mut buf = [0u8; HDR + 28];
    let n = virtio::read_chain(iov, 0, &mut buf);
    if n < HDR {
        return None;
    }
    let h = Hdr::decode(&buf[..HDR]);
    let body = &buf[HDR..n];
    let u32_at = |off: usize| (body.len() >= off + 4).then(|| le::u32(body, off));
    let id = match h.kind {
        CMD_CTX_ATTACH_RESOURCE
        | CMD_CTX_DETACH_RESOURCE
        | CMD_RESOURCE_MAP_BLOB
        | CMD_RESOURCE_UNMAP_BLOB
        | CMD_RESOURCE_UNREF
        | CMD_RESOURCE_ATTACH_BACKING
        | CMD_RESOURCE_DETACH_BACKING => u32_at(0)?,
        CMD_RESOURCE_FLUSH => u32_at(16)?,
        CMD_SET_SCANOUT | CMD_SET_SCANOUT_BLOB => u32_at(20)?,
        CMD_TRANSFER_TO_HOST_2D => u32_at(24)?,
        _ => return None,
    };
    (id != 0).then_some(id)
}

/// Extracts the created resource ID from `CMD_RESOURCE_CREATE_BLOB` or `CMD_RESOURCE_CREATE_2D` so `slow_worker` can
/// hand the `core` baton straight back to a waiting fast-lane command as soon as its target resource is registered.
fn created_resource_id(iov: &[Viov]) -> Option<u32> {
    let mut buf = [0u8; HDR + 4];
    if virtio::read_chain(iov, 0, &mut buf) < HDR + 4 {
        return None;
    }
    let kind = le::u32(&buf, 0);
    if kind == CMD_RESOURCE_CREATE_BLOB || kind == CMD_RESOURCE_CREATE_2D {
        let id = le::u32(&buf, HDR);
        (id != 0).then_some(id)
    } else {
        None
    }
}

static PREPARED_BLOBS: AtomicU64 = AtomicU64::new(0);

fn preflight_blob_request(request: &[u8]) -> Option<Vec<Entry>> {
    preflight_blob_request_with(request, |e| xh_core::hooks::ram(e.addr, u64::from(e.length)).is_some())
}

fn preflight_blob_request_with(request: &[u8], ram_contains: impl Fn(Entry) -> bool) -> Option<Vec<Entry>> {
    if !(HDR + 32..=1 << 20).contains(&request.len()) || Hdr::decode(request).kind != CMD_RESOURCE_CREATE_BLOB {
        return None;
    }
    let body = &request[HDR..];
    let (res, mem, n) = (le::u32(body, 0), le::u32(body, 4), le::u32(body, 12));
    let size = le::u64(body, 24);
    if res == 0 || mem != gpu3d::BLOB_HOST3D_GUEST || n == 0 || n > BLOB_ENTRIES.load(Ordering::Relaxed) || size == 0 {
        return None;
    }
    let bytes = body.get(32..32 + n as usize * 16)?;
    let mut entries = Vec::with_capacity(n as usize);
    let mut total = 0;
    for bytes in bytes.as_chunks::<16>().0 {
        let e = Entry::decode(bytes);
        if e.length == 0 || (e.addr | u64::from(e.length)) & 0xfff != 0 || !ram_contains(e) {
            return None;
        }
        total += u64::from(e.length);
        entries.push(e);
    }
    (total >= size).then_some(entries)
}

fn slow_worker(dev: Arc<Virtio<Gpu>>) {
    let g = dev.device();
    loop {
        let job = {
            let mut l = lock(&g.lanes);
            loop {
                if g.stopping.load(Ordering::Acquire) {
                    return;
                }
                if let Some(j) = l.slow.pop_front() {
                    break j;
                }
                l = g.slow_cv.wait(l).unwrap_or_else(|e| e.into_inner());
            }
        };
        if g.stopping.load(Ordering::Acquire) {
            return;
        }
        let current = {
            let _d = dev.lock();
            job.gen == g.gen.load(Ordering::Acquire) // a chain from before a reset is the old queue's: dropped
        };
        let mut created_res = None;
        if current {
            // The ioctl allocation may block; do it before waiting for the serialized renderer/core.
            let prepared = g.prepare_blob(&job.iov);
            let prepared_res = prepared.as_ref().map(|p| le::u32(&p.request, HDR));
            {
                let mut l = lock(&g.lanes);
                while l.fast_waiting != 0 {
                    if g.stopping.load(Ordering::Acquire) {
                        return;
                    }
                    l = g.slow_cv.wait(l).unwrap_or_else(|e| e.into_inner()); // the fast lane first
                }
            }
            if g.stopping.load(Ordering::Acquire) {
                return;
            }
            let status = g.work(job.head, &job.iov, job.gen, false, prepared);
            created_res = match prepared_res {
                Some(id) if status == Some(RESP_OK_NODATA) => Some(id),
                Some(_) => None,
                None => created_resource_id(&job.iov),
            };
        }
        let mut l = lock(&g.lanes);
        if l.finish_slow(created_res) {
            g.fast_cv.notify_one();
        }
        if l.is_idle() {
            g.idle.notify_all();
        }
    }
}

fn worker(dev: Arc<Virtio<Gpu>>) {
    let g = dev.device();
    let wake = g.wake.as_ref().expect("the 3D device's eventfd").as_raw_fd();
    let mut iov = vec![Viov::EMPTY; WORKER_IOV];
    loop {
        if g.stopping.load(Ordering::Acquire) {
            break;
        }
        let mut count = [0u8; 8];
        // SAFETY: reads 8 bytes into ours from our eventfd.
        let r = unsafe { libc::read(wake, count.as_mut_ptr().cast(), 8) };
        if r < 0 && xh_core::sys::errno() != libc::EINTR {
            break;
        }
        if g.stopping.load(Ordering::Acquire) {
            break;
        }
        let (upto, reset, batch_gen) = {
            // In offload mode, a reset while display I/O is blocked returns to teardown before popping new work.
            // Snapshot the reset bit and its generation together (reset() holds the device lock).
            let _d = g.offload_frames.then(|| dev.lock());
            let mut l = lock(&g.lanes);
            let reset = std::mem::take(&mut l.reset_requested);
            (l.kicks, reset, g.gen.load(Ordering::Acquire))
        };
        g.fast_want(true);
        if reset {
            let _frame_io = g.offload_frames.then(|| lock(&g.frame_io));
            let mut c = lock(&g.core);
            g.teardown(&mut c);
        }
        loop {
            if g.stopping.load(Ordering::Acquire) {
                break;
            }
            let (gen, popped) = {
                let _d = dev.lock();
                let gen = g.gen.load(Ordering::Acquire);
                if g.offload_frames && gen != batch_gen {
                    break;
                }
                (gen, dev.pop(0, &mut iov))
            };
            let Some((head, n)) = popped else { break };
            let chain = &iov[..n];
            if peek_hdr(chain).is_some_and(|h| g.slow_lane(&h, chain)) {
                let mut l = lock(&g.lanes);
                let was_empty = l.slow.is_empty();
                l.slow.push_back(SlowJob { head, gen, iov: chain.to_vec() });
                l.slow_queued += 1;
                if was_empty {
                    g.slow_cv.notify_one();
                }
                continue;
            }
            if g.work(head, chain, gen, true, None).is_none() {
                let wanted_res = missing_resource_id(chain);
                let mut handed_back = false;
                {
                    // Strict `core -> lanes` lock order: atomically check if `wanted_res` is already registered before
                    // yielding `fast_waiting` to `slow_worker`. Read `slow_queued` here, not before every fast command
                    // (a lock and unlock of `lanes` per command saved: YMGPwcca/OneiOS 8be9ec18).
                    let c = lock(&g.core);
                    let already = wanted_res.is_some_and(|id| c.blob(id).is_some() || c.find(id).is_some());
                    let mut l = lock(&g.lanes);
                    if already || l.slow_done >= l.slow_queued {
                        handed_back = true;
                    } else {
                        l.fast_wait_active = true;
                        l.fast_wait_res = wanted_res.unwrap_or(0);
                        l.fast_wait_before = l.slow_queued;
                        l.fast_waiting -= 1;
                        if l.fast_waiting == 0 {
                            g.slow_cv.notify_one();
                        }
                        drop(c); // drop `core` before waiting for the slow dependency
                        while l.fast_wait_active {
                            if g.stopping.load(Ordering::Acquire) {
                                break;
                            }
                            l = g.fast_cv.wait(l).unwrap_or_else(|e| e.into_inner());
                        }
                        if l.fast_wait_active {
                            l.fast_wait_active = false;
                            l.fast_wait_res = 0;
                        } else {
                            // `slow_worker` already restored `l.fast_waiting += 1` before dropping `lanes`.
                            handed_back = true;
                        }
                    }
                }
                if !handed_back {
                    g.fast_want(true);
                }
                if g.stopping.load(Ordering::Acquire) {
                    break;
                }
                g.work(head, chain, gen, false, None);
            }
        }
        g.fast_want(false);
        let mut l = lock(&g.lanes);
        l.served = upto;
        if l.is_idle() {
            g.idle.notify_all();
        }
    }
    if g.stopping.load(Ordering::Acquire) {
        let _frame_io = g.offload_frames.then(|| lock(&g.frame_io));
        let mut c = lock(&g.core);
        g.teardown(&mut c);
        drop(c);
        g.slow_cv.notify_one();
        g.fast_cv.notify_one();
        g.idle.notify_all();
    }
}

impl virtio::Device for Gpu {
    fn handle(&self, _dev: &Virtio<Self>, queue: u32, _head: u16, iov: &[Viov]) -> Option<u32> {
        Some(if queue == 0 { self.serve(&mut lock(&self.core), iov, None, None).0 } else { self.serve_cursor(iov) })
    }

    fn config_read(&self, _dev: &Virtio<Self>, offset: u32, _size: u32) -> u32 {
        // events_read, events_clear, num_scanouts = 1, num_capsets
        match offset {
            8 => 1,
            12 => self.b.as_deref().map_or(0, |b| b.capset_count()),
            _ => 0,
        }
    }

    fn reset(&self, _dev: &Virtio<Self>) {
        if self.b.is_none() {
            let mut c = lock(&self.core);
            self.teardown(&mut c);
            return;
        }
        // With the device's lock held: the queues are already gone; the worker forgets the rest before its next
        // command.
        self.gen.fetch_add(1, Ordering::AcqRel);
        self.wake(true);
    }

    fn kick(&self, _dev: &Virtio<Self>, _queue: u32) {
        if !self.stopping.load(Ordering::Acquire) {
            self.wake(false);
        }
    }
}

/// The 2D virtio-gpu device at `base` (0: not on the MMIO bus), its display `width` x `height`.
pub fn create(base: u64, spi: u32, width: u32, height: u32) -> Option<GpuDev> {
    create_with(base, spi, width, height, None, Arc::new(Machine))
}

/// The virtio-gpu device with 3D (features VIRGL, RESOURCE_BLOB, CONTEXT_INIT, CREATE_GUEST_HANDLE; capsets from
/// `b`). With `b` None it is [`create`]'s 2D device.
pub fn create_3d(base: u64, spi: u32, width: u32, height: u32, b: Option<Box<dyn Gpu3d>>) -> Option<GpuDev> {
    create_with(base, spi, width, height, b, Arc::new(Machine))
}

/// Opt in to preparing KGSL DMA-BUF resources in the slow worker outside the serialized renderer.
pub fn create_3d_preparing_blobs(
    base: u64,
    spi: u32,
    width: u32,
    height: u32,
    b: Option<Box<dyn Gpu3d>>,
) -> Option<GpuDev> {
    create_in_mode(virtio::Registry::global(), base, spi, width, height, b, Arc::new(Machine), true)
}

/// [`create_3d`] on a given board (a test's).
pub fn create_with(
    base: u64,
    spi: u32,
    width: u32,
    height: u32,
    b: Option<Box<dyn Gpu3d>>,
    board: Arc<dyn Board>,
) -> Option<GpuDev> {
    create_in(virtio::Registry::global(), base, spi, width, height, b, board)
}

/// [`create_with`] on a registry of the test's own.
pub fn create_in(
    registry: &virtio::Registry,
    base: u64,
    spi: u32,
    width: u32,
    height: u32,
    b: Option<Box<dyn Gpu3d>>,
    board: Arc<dyn Board>,
) -> Option<GpuDev> {
    create_in_mode(registry, base, spi, width, height, b, board, false)
}

#[allow(clippy::too_many_arguments)]
fn create_in_mode(
    registry: &virtio::Registry,
    base: u64,
    spi: u32,
    width: u32,
    height: u32,
    b: Option<Box<dyn Gpu3d>>,
    board: Arc<dyn Board>,
    prepare_blobs: bool,
) -> Option<GpuDev> {
    create_in_modes(registry, base, spi, width, height, b, board, prepare_blobs, false)
}

/// Offload blob scanout I/O from core with the same guest display format and sync contract.
pub fn create_3d_offloading_frames(
    base: u64,
    spi: u32,
    width: u32,
    height: u32,
    b: Option<Box<dyn Gpu3d>>,
    prepare_blobs: bool,
) -> Option<GpuDev> {
    create_in_modes(virtio::Registry::global(), base, spi, width, height, b, Arc::new(Machine), prepare_blobs, true)
}

#[allow(clippy::too_many_arguments)]
fn create_in_modes(
    registry: &virtio::Registry,
    base: u64,
    spi: u32,
    width: u32,
    height: u32,
    b: Option<Box<dyn Gpu3d>>,
    board: Arc<dyn Board>,
    prepare_blobs: bool,
    offload_frames: bool,
) -> Option<GpuDev> {
    let three_d = b.is_some();
    let wake = if three_d {
        // SAFETY: a new eventfd of ours.
        let fd = unsafe { libc::eventfd(0, libc::EFD_CLOEXEC) };
        if fd < 0 {
            return None;
        }
        // SAFETY: as above.
        Some(unsafe { OwnedFd::from_raw_fd(fd) })
    } else {
        None
    };
    let core = Core {
        res: Vec::new(),
        scanout_resource: 0,
        first_frame: false,
        blobs: three_d.then(HashMap::new),
        ctx: Vec::new(),
        blob_bytes: 0,
        blobs_made: 0,
        blobs_unref: 0,
        blob_note_us: 0,
        noted_made: 0,
        noted_unref: 0,
        scan: Scan::default(),
        post: None,
        display_seq: 0,
        flush_note: FlushNote::default(),
        req: Vec::new(),
        resp: Vec::new(),
        row: Vec::new(),
    };
    let gpu = Gpu {
        width,
        height,
        b,
        board,
        prepare_blobs,
        offload_frames: three_d && offload_frames,
        frame_io: Mutex::new(()),
        core: Mutex::new(core),
        lanes: Mutex::new(Lanes::default()),
        idle: Condvar::new(),
        slow_cv: Condvar::new(),
        fast_cv: Condvar::new(),
        gen: AtomicU64::new(0),
        stopping: AtomicBool::new(false),
        wake,
        dev: OnceLock::new(),
        done: OnceLock::new(),
    };
    let info = if three_d {
        virtio::Info {
            device_id: 16,
            features: F_VIRGL | F_RESOURCE_BLOB | F_CONTEXT_INIT | F_CREATE_GUEST_HANDLE,
            nqueues: 2,
            manual: 1,
        }
    } else {
        virtio::Info { device_id: 16, features: 0, nqueues: 2, manual: 0 }
    };
    let dev = Virtio::create_in(registry, base, spi, info, gpu, "virtio-gpu").ok()?;
    let g = dev.device();
    let _ = g.dev.set(Arc::downgrade(&dev));
    let weak = Arc::downgrade(&dev);
    // The display helper has a posted frame in its layer (or it was given up on): its flush goes back to the guest.
    let _ = g.done.set(Arc::new(move |seq| {
        if let Some(d) = weak.upgrade() {
            d.device().retire(0, Some(0), seq)
        }
    }));
    if let Some(b) = g.b.as_deref() {
        let weak = Arc::downgrade(&dev);
        b.set_retire(Arc::new(move |ctx, ring, fence| {
            if let Some(d) = weak.upgrade() {
                d.device().retire(ctx, Some(ring), fence)
            }
        }));
        let (d1, d2) = (dev.clone(), dev.clone());
        std::thread::Builder::new().spawn(move || worker(d1)).ok()?;
        std::thread::Builder::new().spawn(move || slow_worker(d2)).ok()?;
    }
    Some(dev)
}

/// Stops the 3D device's fast/slow worker threads, drops renderer power holds immediately, and tears down all open
/// GPU contexts and blobs (non-blocking if a worker is currently stuck inside a host ioctl: that worker runs the
/// idempotent `teardown()` as soon as it returns).
pub fn shutdown(dev: &GpuDev) {
    let g = dev.device();
    g.stopping.store(true, Ordering::Release);
    if let Some(b) = g.b.as_deref() {
        b.shutdown();
    }
    {
        let mut l = lock(&g.lanes);
        let dropped = l.slow.len() as u64;
        l.slow.clear();
        l.slow_done = l.slow_done.saturating_add(dropped);
    }
    g.slow_cv.notify_one();
    g.fast_cv.notify_one();
    g.idle.notify_all();
    g.wake(false);
    // Do not block shutdown on virtual display I/O. Its worker tears down after returning.
    if let Ok(_frame_io) = g.frame_io.try_lock() {
        if let Ok(mut c) = g.core.try_lock() {
            g.teardown(&mut c);
        }
    }
}

/// Test hook: waits until the 3D device's workers have drained the queues or shutdown begins.
pub fn idle(dev: &GpuDev) {
    let g = dev.device();
    if g.b.is_none() {
        return;
    }
    let mut l = lock(&g.lanes);
    while !l.is_idle() && !g.stopping.load(Ordering::Acquire) {
        l = g.idle.wait(l).unwrap_or_else(|e| e.into_inner());
    }
}

/// Test hook: whether the 3D device's fast lane (the render server's) has commands to serve (the slow lane waits).
pub fn fast_waiting(dev: &GpuDev) -> u32 {
    lock(&dev.device().lanes).fast_waiting
}

#[cfg(test)]
mod tests;
