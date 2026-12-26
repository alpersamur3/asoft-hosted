// SPDX-License-Identifier: MIT
//! Where the guest's frames go. Three back ends (docs/booter.md, "Display and input"):
//! - shm: the frame lives in a memfd. A display helper connects to <session>/display.sock, receives the memfd and the
//!   geometry, and is told of every changed rectangle. In a OneOS takeover session One UI's surfaceflinger and
//!   composer keep running and hold the panel, so a root SurfaceControl layer (OneOS's boot-status helper pattern) is
//!   the only way to the glass; the helper owns that layer and copies from the memfd. This is the default. A helper
//!   that says it can ("direct", below) is given guest RAM read-only instead, and copies each frame of a blob scanout
//!   straight from the guest's pages into its layer's buffer: one copy a frame on the host, not two.
//! - drm: direct KMS scanout of a dumb buffer on /dev/dri/card0, for a session in which surfaceflinger and the
//!   composer are stopped (xnuhost is then the DRM master).
//! - none: the frame is kept in memory only (tests, headless bring-up).
//!
//! The wire format is the display helper's (oneios-display's xhd protocol, little-endian, one SOCK_SEQPACKET message
//! each):
//! ```text
//!   hello  { "XHD1", u32 width, u32 height, u32 stride, u32 format } + the memfd (SCM_RIGHTS); format 1: B,G,R,X 8-bit
//!          sRGB, 2: R,G,B,A half floats, linear extended sRGB (pixels.h, display-format=)
//!   flush  { "XHDF", u32 x, u32 y, u32 w, u32 h }
//! ```
//! and from the helper, once, straight after it connects, whatever xnuhost does with it:
//! ```text
//!   panel  { "XHDP", u32 width, u32 height, u32 hz, u32 flags }  the mode surfaceflinger runs the panel in;
//!                                                               flags bit 0: the helper copies frames directly
//! ```
//! The direct path, only to a helper that set that flag:
//! ```text
//!   memory { "XHDM", u32 RAM bytes low, high, u32 slots, u32 slot bytes } + the RAM memfd and the table memfd
//!   frame  { "XHDS", u32 slot, u32 seq low, u32 seq high, u32 sent } the frame described in that slot of the table;
//!          sent: the low 32 bits of CLOCK_MONOTONIC in us at the send (the helper logs its delay to the first read)
//!   done   { "XHDA", u32 seq low, u32 seq high, u32 flags, 0 }  (helper -> xnuhost) every frame up to seq is in the
//!          layer; flags bit 0: the last one could not be copied from guest RAM (xnuhost copies the next ones itself)
//! ```
//! A slot of the table: oneios-display's Slot, then nsegs Segs { u64 RAM memfd offset, u64 length } in the scanout's
//! order.
use std::os::fd::{AsFd, AsRawFd, BorrowedFd, OwnedFd, RawFd};
use std::ptr::NonNull;
use std::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, Ordering};
use std::sync::{Arc, Condvar, Mutex, MutexGuard, OnceLock};
use xh_core::bytes::le;

use oneios_display::sys::{self as dsys, Errno, Map};
use oneios_display::xhd::{
    Kind, Message, Seg, Slot, DONE_FAILED, OPTION_PRESENT_AHB, OPTION_SERIAL_POST, PANEL_DIRECT,
};
use xh_core::{loge, logi, pixels};

use crate::config::{self, Config, DisplayBackend, Mode, PanelMode};
use crate::gpu3d::Entry;
use crate::input::Failed;
use crate::virtio_gpu::Done;

mod blit_wire;
mod blit_worker;

// ---- the frame ---------------------------------------------------------------------------------------------------------
/// xnuhost's shadow of the visible frame: `width` x `height` pixels, rows of `stride` bytes, in `format`
/// (pixels::BGRX8, 4 bytes a pixel, or pixels::RGBA16F, 8).
#[derive(Clone, Copy, Debug)]
pub struct Frame {
    pub width: u32,
    pub height: u32,
    pub stride: u32,
    pub format: u32,
    pub bpp: u32,
    pixels: NonNull<u8>,
    len: usize,
}

// SAFETY: a frame is memory mapped (or allocated) for the process's life; who writes it is the callers' contract.
unsafe impl Send for Frame {}
// SAFETY: as above.
unsafe impl Sync for Frame {}

impl Frame {
    /// A frame over `len` bytes at `pixels`.
    ///
    /// # Safety
    /// The memory must stay mapped and writable for as long as the frame (and its copies) is used.
    pub unsafe fn new(pixels: NonNull<u8>, len: usize, width: u32, height: u32, stride: u32, format: u32) -> Frame {
        Frame { width, height, stride, format, bpp: pixels::bpp(format), pixels, len }
    }

    /// The pixels.
    pub fn as_ptr(&self) -> *mut u8 {
        self.pixels.as_ptr()
    }

    /// The pixels, to write.
    ///
    /// # Safety
    /// The caller is the frame's only writer while the slice lives (the GPU device's lanes, one at a time); the
    /// display helper only reads it.
    #[allow(clippy::mut_from_ref)]
    pub unsafe fn bytes_mut<'a>(&self) -> &'a mut [u8] {
        // SAFETY: the memory is mapped for the process's life (new's contract); one writer (this fn's contract).
        unsafe { std::slice::from_raw_parts_mut(self.pixels.as_ptr(), self.len) }
    }

    /// Whether the frame shows anything (pixels::lit).
    pub fn lit(&self) -> bool {
        // SAFETY: mapped for the process's life; a read racing the frame's writer only sees old or new pixels.
        let bytes = unsafe { std::slice::from_raw_parts(self.pixels.as_ptr(), self.len) };
        pixels::lit(bytes, self.stride as usize, self.width, self.height, self.format)
    }
}

// ---- direct frames --------------------------------------------------------------------------------------------------
// The frame's rows are the guest's own pages (the compositor's surface, which the guest scans out with
// SET_SCANOUT_BLOB and flushes whole): the helper maps guest RAM read-only and copies them into the layer's buffer. The
// guest's flush is answered when the helper says the frame is in the layer (virtio_gpu.rs holds the reply), so the
// guest does not draw into a surface the helper still reads; a helper that does not answer within DIRECT_TIMEOUT_MS is
// answered for, so that a stuck helper costs frames but never the guest.
const DIRECT_SLOTS: u32 = 4;
const DIRECT_SEGS: usize = 16384; // the guest display's MaxEntries (virtio_gpu.rs MAX_BACKING); a blob with more is copied
const DIRECT_TIMEOUT_MS: i64 = 100;
const DIRECT_SLOT_BYTES: usize = Slot::BYTES + DIRECT_SEGS * Seg::BYTES;
const OUTSTANDING: usize = 16;

#[derive(Clone)]
struct Outstanding {
    seq: u64,
    posted_us: i64,
    /// display-ack=send: the guest's flush was already answered at the send (`done(seq)` ran); this entry only
    /// tracks the helper's copy (its answer records the copy's time, never answers again).
    acked: bool,
    done: Done,
}

/// Frames taken off the list, answered once the lock is let go (at most OUTSTANDING: no allocation).
struct Taken {
    items: [Option<(u64, Done)>; OUTSTANDING],
    n: usize,
}

impl Taken {
    fn new() -> Taken {
        Taken { items: Default::default(), n: 0 }
    }

    fn answer(&mut self) {
        for item in self.items[..self.n].iter_mut() {
            if let Some((seq, done)) = item.take() {
                done(seq);
            }
        }
        self.n = 0;
    }
}

#[derive(Default)]
struct Stats {
    frames: u64,
    total_us: u64,
    max_us: u64,
    timeouts: u64,
    copies: u64,
    since_us: i64,
    /// display-ack=send: flushes answered at the send (`acks`), the helper's confirming answers afterwards
    /// (`copy_*`: the copy's own times; the frame's 10 s line's answer is the send, this the copy).
    acks: u64,
    copy_confirms: u64,
    copy_total_us: u64,
    copy_max_us: u64,
}

struct Table {
    fd: OwnedFd,
    map: Map,
}

/// What client_lock guards.
struct Client {
    fd: Option<OwnedFd>,
    gen: u64,
    direct: bool,
    memory: bool,
    ram_fd: RawFd,
    ram_phys: u64,
    ram_size: u64,
    table: Option<Table>,
    out: Vec<Outstanding>,
    stats: Stats,
}

/// One KMS dumb buffer.
struct DrmBuf {
    fb: u32,
    map: *mut u8,
    handle: u32,
    len: u64,
}

#[derive(Clone, Copy)]
struct BlitTarget {
    drm_fd: RawFd,
    fb: u32,
    handle: u32,
    len: u64,
}

/// How the DRM back end puts a written buffer on the panel. Each step down is taken once, when the one above it is
/// refused for good (never for EBUSY: a flip still in flight is waited for).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Present {
    /// Non-blocking atomic commit (`DRM_IOCTL_MODE_ATOMIC`) running unlocked on `xh-drm-flip`:
    /// - On Qualcomm `msm_drm` command-mode SDE (`E3_S6E3HAF_AMB679FN01`, `1440x3120x120xcmdHS`, `2-LM` `720+720`,
    ///   `has_src_split=1`), SM8650's max MDP `core_clk` is `514 MHz`: a single SSPP fetching `1440x3120` at 1 px/clk
    ///   takes `8.64 ms` (`> 8.32 ms` 120 Hz TE, hitting `wr_ptr_line_count [3015 / 3120]` and halving scanout to
    ///   60 Hz). Splitting the framebuffer across two independent physical SSPP planes (`0..720` + `720..1440`,
    ///   `LM_SPLIT` / `src_split`, skipping SmartDMA virtual slaves) halves per-SSPP fetch time so `wr_ptr_irq ->
    ///   ctl_done_irq` drops to `~6.65 ms` (`1.67 ms` ahead of TE #2). Combined with One UI's native
    ///   `frame_trigger_mode = default (0)` (so `sde_encoder_phys_cmd_prepare_for_kickoff` waits for prior `PP_DONE`
    ///   before updating tearcheck/QSync and firing `CTL_START`, instead of `posted_start (2)` overlapping mid-transfer)
    ///   and pipelined `DRM_MODE_ATOMIC_ALLOW_MODESET | DRM_MODE_ATOMIC_NONBLOCK` (`0x600`) + CRTC `output_fence`
    ///   (`max_inflight = 2`, matching Samsung/QTI `libsdedrm.so`), scanout sustains 120 Hz (`8.33 ms`).
    /// - On other atomic DRM drivers without Qualcomm's `has_src_split` / `output_fence` / `RETIRE_FENCE`, uses a single
    ///   primary plane with CRTC `OUT_FENCE_PTR` or `ATOMIC_NONBLOCK | PAGE_FLIP_EVENT` (`max_inflight = 1`).
    Atomic,
    /// Legacy `PAGE_FLIP` of a written buffer with `DRM_MODE_PAGE_FLIP_EVENT`; the flip thread (`drm_events_main`)
    /// reads the event and flips the buffer written meanwhile, if any.
    Flip,
    /// SETCRTC of the back buffer: a whole (blocking) commit a frame. A command-mode panel (the S24 Ultra's) is sent a
    /// frame only by a commit [I]: writes into the scanned buffer alone do not reach it.
    SetCrtc,
    /// One buffer, written in place, and DIRTYFB: drivers with neither of the above.
    Dirty,
}

/// Rectangles and their unions for the copy path (damage.rs); `Rect` is a rectangle (x, y, w, h), w or h 0: none.
use self::damage::{changed_tiles, DamageSet, Rect};

mod damage;

/// Dumb buffers the DRM back end makes: with 4 buffers, one is on the panel (`front`), up to two are pipelined in
/// flight (`MAX_INFLIGHT = 2` for Qualcomm `output_fence` / `RETIRE_FENCE`, or 1 for legacy `PAGE_FLIP`), and the
/// remaining buffer(s) hold `ready` / let `xh-drm-copy` copy the next frame with zero waits. Buffers 2 and 3 are
/// optional spares so 2-buffer and 3-buffer drivers still work.
const DRM_BUFFERS: usize = 4;
/// Maximum simultaneous asynchronous commits in flight (2 for Qualcomm `output_fence` / `RETIRE_FENCE` pipelining so
/// Commit N+1 is already queued in `msm_drm` waiting for Commit N's `ctl_done_irq` (`~6.65 ms`) and triggers `CTL_START`
/// `~1.62 ms` before the next TE; 1 for `OUT_FENCE_PTR` / legacy `Present::Flip`).
const MAX_INFLIGHT: usize = 2;

/// One asynchronous KMS commit in flight (completed by a sync_file `fence` or by `DRM_EVENT_FLIP_COMPLETE`).
#[derive(Debug)]
struct InFlight {
    buf: usize,
    seq: u64,
    since_us: i64,
    late_reported: bool,
    /// Optional `sync_file` fence (`RETIRE_FENCE` / `OUT_FENCE_PTR`), wrapped in `Arc<OwnedFd>` so `drm_events_main`
    /// can clone a strong ref before `poll(2)` without risking an fd-reuse race if another thread retires it.
    fence: Option<Arc<OwnedFd>>,
}

/// Which dumb buffer is where. Each frame is written into a buffer that is neither on the panel (`front`) nor the
/// target of any commit in `submitting`/`inflight` (preferring a 4th free buffer over replacing `ready` mid-copy).
/// When `inflight_len < max_inflight` and no `EBUSY` backoff is active, `drm_events_main` submits it immediately;
/// otherwise it waits as `ready` (a mailbox: a newer completed frame replaces an older unsubmitted `ready` buffer)
/// and the flip thread submits the freshest buffer as soon as the in-flight commit completes (or `BUSY_RETRY_MS`
/// elapses).
///
/// `stale[b]`: what of buffer b is older than the frame (the damage since b was last written), so a
/// frame copies its damage plus whatever the buffer missed while the others were written.
#[derive(Debug)]
struct Chain {
    n: usize,
    max_inflight: usize,
    front: usize,
    /// Buffer popped from `ready` by `drm_events_main` and currently inside an unlocked KMS commit ioctl (`begin()`
    /// never touches it until the ioctl returns and moves it to `inflight`, `front`, or back to `ready`).
    submitting: Option<usize>,
    /// FIFO queue of in-flight commits (`inflight[0]` is oldest, `inflight[inflight_len - 1]` is newest).
    inflight: [Option<InFlight>; MAX_INFLIGHT],
    inflight_len: usize,
    /// A newer atomic ioctl failed, but earlier accepted commits still control their slots.
    drain_before_fallback: bool,
    /// true when the most recent submit hit EBUSY and waits for either `BUSY_RETRY_MS` or an in-flight retirement.
    pending_busy: bool,
    busy_since_us: i64,
    /// monotonic sequence counter for `PageFlip.user_data` and atomic fence tracking (starts at 1 on first flip).
    flip_seq: u64,
    ready: Option<usize>,
    /// Per buffer: the rectangles that must be copied into it before it can show a frame (the damage since it was
    /// last written; see damage.rs).
    stale: [DamageSet; DRM_BUFFERS],
    /// ready frames written over before they were flipped, for the 10 s line
    replaced: u64,
    /// Frames handed to the mailbox, successful KMS commits, and confirmed completions (the fence or
    /// `DRM_EVENT_FLIP_COMPLETE` retired them). Queued is never reported as completed.
    queued: u64,
    committed: u64,
    completed: u64,
    /// Flip events for a different sequence (stale) or received with no tracked commit (unexpected).
    stale_events: u64,
    unexpected_events: u64,
}

impl Chain {
    fn new(n: usize, w: u32, h: u32) -> Chain {
        let n = n.clamp(1, DRM_BUFFERS);
        Chain {
            n,
            max_inflight: 1,
            front: 0,
            submitting: None,
            inflight: Default::default(),
            inflight_len: 0,
            drain_before_fallback: false,
            pending_busy: false,
            busy_since_us: 0,
            flip_seq: 0,
            ready: None,
            stale: std::array::from_fn(|_| DamageSet::full(w, h)),
            replaced: 0,
            queued: 0,
            committed: 0,
            completed: 0,
            stale_events: 0,
            unexpected_events: 0,
        }
    }

    fn set_max_inflight(&mut self, max: usize) {
        self.max_inflight = max.clamp(1, MAX_INFLIGHT);
    }

    /// Whether buffer `b` is currently scanned out (`front`), being submitted in an unlocked ioctl (`submitting`),
    /// or targeted by an unretired commit (`inflight`).
    fn is_busy(&self, b: usize) -> bool {
        b == self.front
            || self.submitting == Some(b)
            || self.inflight[..self.inflight_len].iter().any(|slot| slot.as_ref().is_some_and(|f| f.buf == b))
    }

    /// A frame changed `r`: every buffer misses it until it is written (the copy thread's frames come as
    /// [`DamageSet`]s: `damage_many`; the tests use this one).
    #[cfg(test)]
    fn damage(&mut self, r: Rect) {
        self.damage_many(&[r]);
    }

    /// A frame changed these rectangles: every buffer misses them until it is written.
    fn damage_many(&mut self, rects: &[Rect]) {
        for s in self.stale.iter_mut().take(self.n) {
            s.add_all(rects);
        }
    }

    /// The buffer to write the frame into and the regions to copy into it (then counted as written); None: every
    /// buffer is on the panel, being submitted, or in flight, so the flip thread's next completion frees one.
    fn begin(&mut self) -> Option<(usize, DamageSet)> {
        let b = (0..self.n)
            .filter(|&b| !self.is_busy(b))
            .find(|&b| Some(b) != self.ready)
            .or_else(|| self.ready.filter(|&b| !self.is_busy(b)))?;
        if self.ready == Some(b) {
            self.ready = None;
            self.replaced += 1;
        }
        let r = std::mem::take(&mut self.stale[b]);
        Some((b, r))
    }

    /// The copy into b failed: it holds nothing of the frame.
    fn failed(&mut self, b: usize, full: Rect) {
        self.stale[b] = DamageSet::from_rect(full);
    }

    /// Marks buffer `b` as `ready` for `drm_events_main` to submit (mailbox: replaces any older unsubmitted `ready`
    /// buffer). Returns `true` when `drm_events_main` can start submitting it immediately, `false` when it must wait
    /// for an in-flight commit or EBUSY backoff (counted as `flipped_later`).
    fn queue_ready(&mut self, b: usize) -> bool {
        if self.ready.is_some_and(|r| r != b) {
            self.replaced += 1;
        }
        self.ready = Some(b);
        self.queued += 1;
        self.can_submit()
    }

    /// Whether `drm_events_main` has a `ready` buffer and an available commit slot right now.
    fn can_submit(&self) -> bool {
        self.ready.is_some()
            && self.submitting.is_none()
            && !self.pending_busy
            && !self.drain_before_fallback
            && self.inflight_len < self.max_inflight
    }

    /// Pops the waiting `ready` buffer and reserves it as `submitting` so `drm_events_main` can drop `Mutex<Drm>`
    /// across the KMS commit ioctl without `xh-drm-copy` overwriting `b`.
    fn begin_submit(&mut self) -> Option<usize> {
        if !self.can_submit() {
            return None;
        }
        let b = self.ready.take()?;
        self.submitting = Some(b);
        Some(b)
    }

    /// Finishes a successful unlocked `ATOMIC` or `PAGE_FLIP` commit for `b`.
    fn finish_submit_ok(&mut self, b: usize, seq: u64, since_us: i64, fence: Option<Arc<OwnedFd>>) {
        debug_assert_eq!(self.submitting, Some(b));
        self.submitting = None;
        self.committed += 1;
        self.flipped_commit(b, seq, since_us, fence);
    }

    /// Finishes a successful synchronous commit (`Present::Atomic` with `flags = 0`, or `SETCRTC`): `b` has latched
    /// onto the panel (advancing `front` so the previous `front`, whose DMA finished before this kickoff, is free).
    fn finish_submit_sync(&mut self, b: usize) {
        debug_assert_eq!(self.submitting, Some(b));
        self.submitting = None;
        self.committed += 1;
        self.front = b;
        self.pending_busy = false;
        self.busy_since_us = 0;
    }

    /// Finishes an unlocked commit for `b` that returned `EBUSY`: preserves any newer frame that arrived in `ready`
    /// while unlocked (discarding older `b` as `replaced`), otherwise puts `b` back in `ready`, and arms EBUSY backoff.
    fn finish_submit_busy(&mut self, b: usize, now_us: i64) {
        debug_assert_eq!(self.submitting, Some(b));
        self.submitting = None;
        self.pending_busy = true;
        self.busy_since_us = now_us;
        if self.ready.is_some() {
            self.replaced += 1;
        } else {
            self.ready = Some(b);
        }
    }

    /// Releases `submitting` after a permanent error step-down (`Atomic -> Flip` or `Flip -> SetCrtc`), keeping any
    /// newer `ready` frame or restoring `b` so the fallback path submits immediately.
    fn finish_submit_requeue(&mut self, b: usize) {
        debug_assert_eq!(self.submitting, Some(b));
        self.submitting = None;
        if self.ready.is_some() {
            self.replaced += 1;
        } else {
            self.ready = Some(b);
        }
    }

    fn finish_submit_atomic_failed(&mut self, b: usize) {
        self.finish_submit_requeue(b);
        self.drain_before_fallback = true;
    }

    /// Do not cross from atomic to legacy while the driver still holds atomic framebuffers.
    fn take_atomic_fallback(&mut self) -> bool {
        if !self.drain_before_fallback || self.inflight_len != 0 {
            return false;
        }
        self.drain_before_fallback = false;
        self.set_max_inflight(1);
        true
    }

    /// Legacy test helper: returns `Some(b)` if submittable immediately, else parks in `ready`.
    #[cfg(test)]
    fn written(&mut self, b: usize) -> Option<usize> {
        if !self.pending_busy && self.inflight_len < self.max_inflight {
            if self.ready.take().is_some_and(|r| r != b) {
                self.replaced += 1;
            }
            return Some(b);
        }
        if self.ready.is_some_and(|r| r != b) {
            self.replaced += 1;
        }
        self.ready = Some(b);
        None
    }

    /// Next monotonic sequence number (always non-zero) for `PageFlip::user_data` and atomic fence tracking.
    fn next_flip_seq(&mut self) -> u64 {
        self.flip_seq = self.flip_seq.wrapping_add(1).max(1);
        self.flip_seq
    }

    /// A commit to `b` was queued with sequence `seq` and optional sync_file `fence`.
    fn flipped_commit(&mut self, b: usize, seq: u64, now_us: i64, fence: Option<Arc<OwnedFd>>) {
        debug_assert!(self.inflight_len < MAX_INFLIGHT);
        self.inflight[self.inflight_len] =
            Some(InFlight { buf: b, seq, since_us: now_us, late_reported: false, fence });
        self.inflight_len += 1;
        self.pending_busy = false;
        self.busy_since_us = 0;
    }

    /// Test helper: queues a flip to `b` with sequence `seq`.
    #[cfg(test)]
    fn flipped(&mut self, b: usize, seq: u64, now_us: i64) {
        self.flipped_commit(b, seq, now_us, None);
    }

    /// The commit to `b` was refused with EBUSY: `b` waits as `ready` (preserving any existing `inflight` commits),
    /// and the flip thread retries after `BUSY_RETRY_MS` (or immediately when an in-flight commit retires).
    #[cfg(test)]
    fn busy(&mut self, b: usize, now_us: i64) {
        if self.ready.is_some_and(|r| r != b) {
            self.replaced += 1;
        }
        self.pending_busy = true;
        self.busy_since_us = now_us;
        self.ready = Some(b);
    }

    /// Whether a legacy `DRM_EVENT_FLIP_COMPLETE` carrying `seq` (`user_data`) completes the current pending state.
    /// An event for another sequence is ignored so it never frees a buffer still scanning out. During EBUSY backoff with no tracked flip, any flip event indicates the blocking commit finished.
    fn accept_flip_event(&self, seq: u64) -> bool {
        if self.inflight_len > 0 {
            let oldest_seq = self.inflight[0].as_ref().map_or(0, |f| f.seq);
            seq == oldest_seq
        } else {
            self.pending_busy
        }
    }

    /// Retires the oldest in-flight commit (advancing `front` to its buffer and clearing any EBUSY backoff).
    fn retire_oldest(&mut self) -> Option<InFlight> {
        if self.inflight_len == 0 {
            return None;
        }
        let done = self.inflight[0].take();
        for i in 1..self.inflight_len {
            self.inflight[i - 1] = self.inflight[i].take();
        }
        self.inflight_len -= 1;
        if let Some(d) = &done {
            self.front = d.buf;
        }
        self.pending_busy = false;
        self.busy_since_us = 0;
        done
    }

    /// Retires the oldest commit only when the driver confirmed it (a signalled fence or its flip event), not when
    /// `FLIP_WAIT_MS` gave up on it. `completed` is the only counter a presentation FPS may use.
    fn retire_oldest_confirmed(&mut self) -> Option<InFlight> {
        let done = self.retire_oldest();
        if done.is_some() {
            self.completed += 1;
        }
        done
    }

    /// Retires the oldest in-flight commit if its sequence is `<= seq` (FIFO order on a single CRTC).
    /// A later confirmed commit on this CRTC proves earlier buffers are no longer in use,
    /// but a failed or untracked fence proves nothing about buffer ownership.
    fn retire_up_to_seq(&mut self, seq: u64, signalled_seqs: &[u64]) -> Option<InFlight> {
        if !signalled_seqs.contains(&seq)
            || !self.inflight[..self.inflight_len].iter().flatten().any(|inf| inf.seq == seq)
        {
            return None;
        }
        let oldest_seq = self.inflight[0].as_ref()?.seq;
        if oldest_seq > seq {
            return None;
        }
        if signalled_seqs.contains(&oldest_seq) {
            self.retire_oldest_confirmed()
        } else {
            self.retire_oldest()
        }
    }

    /// Drops the fence handles at shutdown, when this chain can no longer recycle buffers.
    fn clear_inflight(&mut self) {
        for slot in self.inflight.iter_mut() {
            *slot = None;
        }
        self.inflight_len = 0;
        self.drain_before_fallback = false;
        self.pending_busy = false;
        self.busy_since_us = 0;
    }

    /// Takes the waiting `ready` buffer when a commit slot is available and EBUSY backoff is not active.
    #[cfg(test)]
    fn take_ready(&mut self) -> Option<usize> {
        if !self.pending_busy && self.inflight_len < self.max_inflight {
            self.ready.take()
        } else {
            None
        }
    }

    /// Legacy single-flip helper (also used by unit tests): retires oldest in-flight commit (or clears EBUSY backoff)
    /// and returns the ready buffer to submit next, if any.
    #[cfg(test)]
    fn flip_done(&mut self) -> Option<usize> {
        if self.retire_oldest().is_none() {
            self.pending_busy = false;
            self.busy_since_us = 0;
        }
        self.take_ready()
    }

    /// Microseconds remaining until the earliest active deadline (EBUSY retry or oldest in-flight commit timeout).
    fn next_deadline_us(&self, now_us: i64) -> Option<i64> {
        let mut best: Option<i64> = None;
        if self.pending_busy {
            let left = self.busy_since_us + BUSY_RETRY_MS as i64 * 1000 - now_us;
            best = Some(left);
        }
        if let Some(left) = self.oldest_inflight_left_us(now_us) {
            best = Some(best.map_or(left, |cur| cur.min(left)));
        }
        best
    }

    /// Until the oldest in-flight commit is first counted late, or must abort the session.
    fn oldest_inflight_left_us(&self, now_us: i64) -> Option<i64> {
        let oldest = self.inflight[0].as_ref()?;
        let deadline = if oldest.late_reported { FLIP_LOST_MS } else { FLIP_WAIT_MS };
        Some(oldest.since_us + i64::from(deadline) * 1000 - now_us)
    }

    #[cfg(test)]
    fn oldest_inflight_overdue(&self, now_us: i64) -> bool {
        self.oldest_inflight_left_us(now_us).is_some_and(|left| left <= 0)
    }

    fn note_late(&mut self, now_us: i64) -> u64 {
        let mut late = 0;
        for inf in self.inflight[..self.inflight_len].iter_mut().flatten() {
            if !inf.late_reported && now_us - inf.since_us >= i64::from(FLIP_WAIT_MS) * 1000 {
                inf.late_reported = true;
                late += 1;
            }
        }
        late
    }

    fn completion_lost(&self, now_us: i64) -> bool {
        self.inflight[0].as_ref().is_some_and(|inf| now_us - inf.since_us >= i64::from(FLIP_LOST_MS) * 1000)
    }

    fn busy_overdue(&self, now_us: i64) -> bool {
        self.pending_busy && now_us - self.busy_since_us >= BUSY_RETRY_MS as i64 * 1000
    }

    #[cfg(test)]
    fn pending_deadline_ms(&self) -> i32 {
        if self.pending_busy {
            BUSY_RETRY_MS
        } else {
            FLIP_WAIT_MS
        }
    }

    #[cfg(test)]
    fn overdue(&self, now_us: i64) -> bool {
        self.oldest_inflight_overdue(now_us) || self.busy_overdue(now_us)
    }
}

/// The DRM back end's dumb buffers and mode.
struct Drm {
    fd: OwnedFd,
    crtc: u32,
    connector: u32,
    mode: kms::ModeInfo,
    bufs: Vec<DrmBuf>,
    chain: Chain,
    present: Present,
    /// Primary plane + property IDs for `Present::Atomic` (`None` when atomic is unavailable).
    atomic: Option<kms::AtomicTarget>,
    w: u32,
    h: u32,
    stride: u32,
    /// Samsung LTPO panel VRR / LFD state (read-only on unknown panels, restored on close if touched).
    panel_vrr: Option<panel_vrr::PanelVrr>,
    /// Set by `close()` before `DROP_MASTER` so background flip/copy threads never issue KMS ioctls after hand-back.
    closed: bool,
    /// Flips that were not done within FLIP_WAIT_MS, frames flipped by the flip thread at
    /// the vblank after their copy, and the frames whose copy waited for a buffer (all for the 10 s line).
    late: u64,
    flipped_later: u64,
    waited: u64,
    /// Time spent inside the unlocked KMS commit ioctl (`DRM_IOCTL_MODE_ATOMIC` / `PAGE_FLIP` / `SETCRTC`, ns).
    commit_hist: crate::perf::Hist,
    /// Submit-to-retire latency histogram (ns).
    flip_hist: crate::perf::Hist,
    /// Consecutive retirement-to-retirement interval histogram (ns, active frames <= 200 ms apart) for physical glass Hz.
    interval_hist: crate::perf::Hist,
    last_retire_us: i64,
    last_note_us: i64,
    /// Bumped whenever a writer that the copy thread's tile comparison does not follow (`drm_sync_frame`: the console,
    /// 2D, Camera) has put its own frame on the panel. The copy thread then compares nothing and copies the whole
    /// frame once: what is on the panel is no longer the frame its hashes describe.
    damage_epoch: u64,
}

impl Drm {
    fn needs_fit(&self, f: &Frame) -> bool {
        f.width > self.w || f.height > self.h
    }

    fn view_size(&self, f: &Frame) -> (u32, u32) {
        if self.needs_fit(f) {
            (self.w, self.h)
        } else {
            (f.width, f.height)
        }
    }

    /// B,G,R,X pixels, centred when a guest frame fits. For oversized guests
    /// the caller must fit the frame into this whole-panel view.
    fn view(&self, f: &Frame, b: usize) -> Option<Frame> {
        let buf = self.bufs.get(b)?;
        let (width, height) = self.view_size(f);
        if width == 0 || height == 0 || u64::from(width) * 4 > u64::from(self.stride) {
            return None;
        }
        let (ox, oy) = drm_center_offset(self.w, self.h, width, height);
        let off = oy as usize * self.stride as usize + ox as usize * 4;
        let span = (height as usize - 1).checked_mul(self.stride as usize)?.checked_add(width as usize * 4)?;
        if off.checked_add(span)? > usize::try_from(buf.len).ok()? {
            return None;
        }
        // SAFETY: off and span fit the live dumb buffer mapping.
        let p = NonNull::new(unsafe { buf.map.add(off) })?;
        // SAFETY: drm_write serializes writers and the chain assigns an available buffer.
        Some(unsafe { Frame::new(p, span, width, height, self.stride, pixels::BGRX8) })
    }

    fn full(&self, f: &Frame) -> Rect {
        let (w, h) = self.view_size(f);
        (0, 0, w, h)
    }
}

/// Offset a guest frame within the panel-sized DRM buffer. The guest frame is copied at native size, centered when
/// the panel is larger; this is shared with DIRTYFB so its damage coordinates describe the same pixels.
fn drm_center_offset(panel_w: u32, panel_h: u32, frame_w: u32, frame_h: u32) -> (u32, u32) {
    (panel_w.saturating_sub(frame_w) / 2, panel_h.saturating_sub(frame_h) / 2)
}

fn drm_dirty_clip(
    panel_w: u32,
    panel_h: u32,
    frame_w: u32,
    frame_h: u32,
    (x, y, w, h): (u32, u32, u32, u32),
) -> kms::ClipRect {
    let (ox, oy) = drm_center_offset(panel_w, panel_h, frame_w, frame_h);
    kms::ClipRect {
        x1: (x + ox).min(panel_w) as u16,
        y1: (y + oy).min(panel_h) as u16,
        x2: (x + ox + w).min(panel_w) as u16,
        y2: (y + oy + h).min(panel_h) as u16,
    }
}

// SAFETY: the dumb buffer's mapping is used under the display's drm lock only.
unsafe impl Send for Drm {}

struct Display {
    backend: DisplayBackend,
    frame: Frame,
    shm: Option<OwnedFd>,
    _shm_map: Option<Map>,
    _heap: Option<Box<[u8]>>,
    listen: Option<OwnedFd>,
    socket_path: String,
    direct_enabled: bool,
    /// display-post=serial: the helper is told to post each frame before it reads the next (docs/switches.md)
    serial_post: bool,
    /// display-present=ahb: the helper posts into write-only buffers on a child of its layer (docs/switches.md)
    present_ahb: bool,
    /// display-ack=send: direct frames are answered at the send (docs/switches.md; config.rs "display-ack")
    ack_send: bool,
    drm_gpu_blit: bool,
    drm_fit: bool,
    /// Retain row/column buffers across fitted frames; only used under drm_write.
    drm_fit_state: Mutex<FitState>,
    runtime: String,
    /// True once a connected SHM display helper disconnected (EOF/EPIPE/ECONNRESET) or `close()` ran, until another
    /// helper connects (`helper_attach`): tells `gpu3d_kgsl` not to keep boosting the GPU/vCPUs while headless.
    headless: AtomicBool,
    drm: Option<Mutex<Drm>>,
    /// signalled by the flip thread when a flip completed (a frame with two buffers waits for it)
    drm_flipped: Condvar,
    /// the frames' writers, one at a time (the GPU device's lanes, the console)
    drm_write: Mutex<()>,
    /// wakes the flip thread to arm its FLIP_WAIT_MS deadline for a commit that sends no event (EBUSY)
    drm_wake: Option<OwnedFd>,
    /// the frame posted for the DRM copy thread (drm_post), its monotonic generation, and its wake-up
    drm_job: Mutex<DrmQueue>,
    drm_job_posted: Condvar,
    client: Mutex<Client>,
}

static DISPLAY: OnceLock<Display> = OnceLock::new();

fn client(d: &Display) -> MutexGuard<'_, Client> {
    d.client.lock().unwrap_or_else(|e| e.into_inner())
}

fn now_us() -> i64 {
    (xh_core::time::monotonic_ns() / 1000) as i64
}

/// The frame, once init made it.
pub fn get() -> Option<Frame> {
    DISPLAY.get().map(|d| d.frame)
}

/// True when the SHM display backend lost its helper (disconnect/EOF or `close()`) and no replacement has connected.
/// Always false for DRM, headless-by-design (`none`), and unit tests where no SHM display helper was disconnected.
pub fn is_headless() -> bool {
    DISPLAY.get().is_some_and(|d| d.backend == DisplayBackend::Shm && d.headless.load(Ordering::Acquire))
}

impl Client {
    /// Takes the frames up to `seq` (all of them: u64::MAX; or those posted before `older_than_us`) off the list into
    /// `done`, for the caller to answer once the lock is let go. Frames already answered at the send (display-ack=send)
    /// record only the helper's confirming copy time.
    fn take_done(&mut self, seq: u64, older_than_us: i64, done: &mut Taken, timed_out: bool) {
        let now = now_us();
        let mut kept = 0;
        for i in 0..self.out.len() {
            let o = &self.out[i];
            let take = if older_than_us != 0 { o.posted_us < older_than_us } else { o.seq <= seq };
            if !take {
                self.out.swap(kept, i);
                kept += 1;
                continue;
            }
            let (o_seq, o_acked, o_done) = (o.seq, o.acked, o.done.clone());
            if o_acked {
                if !timed_out {
                    let us = (now - o.posted_us) as u64;
                    self.stats.copy_confirms += 1;
                    self.stats.copy_total_us += us;
                    self.stats.copy_max_us = self.stats.copy_max_us.max(us);
                }
            } else {
                if timed_out {
                    self.stats.timeouts += 1;
                } else {
                    let us = (now - o.posted_us) as u64;
                    crate::frame_path::answered(us);
                    self.stats.frames += 1;
                    self.stats.total_us += us;
                    self.stats.max_us = self.stats.max_us.max(us);
                }
                if done.n < OUTSTANDING {
                    done.items[done.n] = Some((o_seq, o_done));
                    done.n += 1;
                }
            }
        }
        self.out.truncate(kept);
    }

    /// The RAM and the table go to a direct helper once the RAM is known (set_ram).
    fn send_memory(&mut self, fd: BorrowedFd<'_>, direct_enabled: bool) {
        let Some(table) = self.table.as_ref() else { return };
        if !self.direct || self.memory || self.ram_fd < 0 || !direct_enabled {
            return;
        }
        let m = Message::new(
            Kind::Memory,
            self.ram_size as u32,
            (self.ram_size >> 32) as u32,
            DIRECT_SLOTS,
            DIRECT_SLOT_BYTES as u32,
        );
        // SAFETY: the RAM memfd lives for the process's life (mem.rs).
        let ram = unsafe { BorrowedFd::borrow_raw(self.ram_fd) };
        if let Err(e) = m.send(fd, &[ram, table.fd.as_fd()], 0) {
            loge!("display: guest RAM could not be handed to the helper: {}", e);
            return;
        }
        self.memory = true;
        logi!(
            "display: the helper copies the guest's frames directly (guest RAM shared read-only, {} MiB)",
            self.ram_size >> 20
        );
    }

    /// The helper is gone (or replaced): its socket closed, a new generation.
    fn drop_helper(&mut self) {
        self.fd = None;
        self.gen += 1;
        self.direct = false;
        self.memory = false;
    }
}

/// Direct frames: guest RAM is the memfd `fd`, guest physical `phys` at offset 0, `size` bytes.
pub fn set_ram(fd: RawFd, phys: u64, size: u64) {
    let Some(d) = DISPLAY.get() else { return };
    if d.drm.is_some() && d.drm_gpu_blit {
        // The DRM GPU worker needs the same process-lifetime RAM fd as the renderer, not the helper's slot table.
        let mut c = client(d);
        (c.ram_fd, c.ram_phys, c.ram_size) = (fd, phys, size);
        return;
    }
    if d.backend != DisplayBackend::Shm || !d.direct_enabled {
        return;
    }
    let bytes = DIRECT_SLOTS as usize * DIRECT_SLOT_BYTES;
    let table = dsys::memfd("xnuhost-frames", bytes)
        .and_then(|t| Map::new(t.as_fd(), bytes, true).map(|map| Table { fd: t, map }));
    let table = match table {
        Ok(t) => t,
        Err(e) => {
            loge!("display: no table for direct frames: {}", e);
            return;
        }
    };
    let mut c = client(d);
    (c.ram_fd, c.ram_phys, c.ram_size, c.table) = (fd, phys, size, Some(table));
    if let Some(fd) = c.fd.as_ref().map(|f| f.as_raw_fd()) {
        // SAFETY: the client's descriptor, held by `c`.
        c.send_memory(unsafe { BorrowedFd::borrow_raw(fd) }, d.direct_enabled);
    }
}

/// Whether a helper that copies frames from guest RAM itself is connected and has the RAM.
pub fn direct() -> bool {
    DISPLAY.get().is_some_and(|d| {
        if d.drm.is_some() {
            // Fitted DRM redraws the whole panel from the guest shadow. Bypassing
            // that shadow would let a later partial change bring back old pixels.
            return !d.drm_fit;
        }
        let c = client(d);
        d.backend == DisplayBackend::Shm && c.fd.is_some() && c.direct && c.memory
    })
}

/// Hands the helper a frame: rows of `stride` bytes from byte `offset` of the guest segments, `width` x `height`, the
/// rectangle `rect` (x, y, w, h) changed, frame number `seq`. `done(seq)` is called when the helper has it in its layer
/// (or it was given up on). false: not posted (no direct helper, a segment not RAM): the caller copies it.
#[allow(clippy::too_many_arguments)]
pub fn post(
    entries: &crate::virtio_gpu::BlobEntries,
    offset: u64,
    stride: u32,
    width: u32,
    height: u32,
    rect: [u32; 4],
    seq: u64,
    done: &Done,
) -> bool {
    let Some(d) = DISPLAY.get() else { return false };
    if d.drm.is_some() {
        let posted = drm_post(d, entries, offset, stride, (width, height), rect, seq, done);
        if posted {
            crate::input::frame_shown();
        }
        return posted;
    }
    let mut over = Taken::new();
    let mut dropped_helper = false;
    let (posted, acked_now) = post_locked(
        d,
        &mut client(d),
        entries,
        offset,
        stride,
        width,
        height,
        rect,
        seq,
        done,
        &mut over,
        &mut dropped_helper,
    );
    over.answer();
    if acked_now {
        done(seq);
    }
    if dropped_helper {
        crate::gpu3d_kgsl::quiesce();
    }
    // input.rs's touch-to-frame measurement, as flush() does for a copied frame. Without it a session with direct
    // frames (the default since the helper copies them) said "no guest frame after the touch-down" for every gesture
    // (out/session-logs/2026-11-22/kbd-debug: all 66 gestures, the helper showing 153 frames in 10 s).
    if posted {
        crate::input::frame_shown();
    }
    posted
}

#[allow(clippy::too_many_arguments)]
fn post_locked(
    d: &Display,
    c: &mut Client,
    entries: &[Entry],
    offset: u64,
    stride: u32,
    width: u32,
    height: u32,
    rect: [u32; 4],
    seq: u64,
    done: &Done,
    over: &mut Taken,
    dropped_helper: &mut bool,
) -> (bool, bool) {
    if d.backend != DisplayBackend::Shm || c.fd.is_none() || !c.direct || !c.memory {
        return (false, false);
    }
    let (ram_phys, ram_size) = (c.ram_phys, c.ram_size);
    let Some(table) = c.table.as_mut() else { return (false, false) };
    let at = (seq % DIRECT_SLOTS as u64) as usize * DIRECT_SLOT_BYTES;
    let slot_bytes = &mut table.map.bytes_mut()[at..at + DIRECT_SLOT_BYTES];
    let (head, segs) = slot_bytes.split_at_mut(Slot::BYTES);
    let mut count = 0usize;
    let mut last: Option<Seg> = None;
    for e in entries {
        let (pa, len) = (e.addr, e.length as u64);
        if pa < ram_phys || len > ram_size || pa - ram_phys > ram_size - len {
            return (false, false); // not RAM: the copy here instead
        }
        let at = pa - ram_phys;
        if let Some(l) = last.as_mut().filter(|l| l.offset + l.length == at) {
            l.length += len;
            segs[(count - 1) * Seg::BYTES..count * Seg::BYTES].copy_from_slice(&l.encode());
            continue;
        }
        if count == DIRECT_SEGS {
            return (false, false);
        }
        let s = Seg { offset: at, length: len };
        segs[count * Seg::BYTES..(count + 1) * Seg::BYTES].copy_from_slice(&s.encode());
        last = Some(s);
        count += 1;
    }
    let [x, y, w, h] = rect;
    let slot = Slot { seq: 0, offset, stride, width, height, nsegs: count as u32, x, y, w, h, format: 1 };
    head.copy_from_slice(&slot.encode());
    // SAFETY: the slot's first 8 bytes, 8-aligned (the map is page-aligned and slots are 64-byte multiples apart), are
    // the seq the helper reads with acquire: written last, with release.
    unsafe { (*(head.as_mut_ptr() as *const AtomicU64)).store(seq, Ordering::Release) };
    if c.out.len() == OUTSTANDING {
        let oldest = c.out[0].seq;
        c.take_done(oldest, 0, over, true); // the oldest, unanswered
    }
    // The send time goes with the frame: the helper logs how long after it it began to read the guest's pages.
    let sent = now_us();
    let m = Message::new(Kind::Frame, (seq % DIRECT_SLOTS as u64) as u32, seq as u32, (seq >> 32) as u32, sent as u32);
    let fd = c.fd.as_ref().unwrap();
    let mut acked = false;
    if let Err(e) = m.send(fd.as_fd(), &[], libc::MSG_DONTWAIT) {
        if matches!(e, Errno(libc::EPIPE | libc::ECONNRESET | libc::ENOTCONN)) {
            logi!("display: the helper's socket is gone ({}): closed", e);
            c.take_done(u64::MAX, 0, over, true);
            c.drop_helper();
            d.headless.store(true, Ordering::Release);
            *dropped_helper = true;
        }
        return (false, false);
    }
    // display-ack=send: while the helper is at most `DIRECT_SLOTS - 1` frames behind (the slot table's recycle
    // distance: this frame's slot is rewritten by the one `DIRECT_SLOTS` seqs later), the guest's flush is answered
    // now — the compositor may draw its next frame while the helper copies this one, and the helper's answer later
    // only records the copy's time. A frame sent with 3 or more out unconfirmed (the helper fell behind) answers the
    // old way, after the helper's answer: the slot table would be recycled over an unread frame otherwise.
    if d.ack_send && c.out.len() < DIRECT_SLOTS as usize - 1 {
        crate::frame_path::answered((now_us() - sent) as u64);
        c.stats.acks += 1;
        acked = true;
    }
    c.out.push(Outstanding { seq, posted_us: sent, acked, done: done.clone() });
    (true, acked)
}

/// One per helper: reads its messages (the late panel report that says it is direct, the frames it has shown),
/// answers for frames it took too long over, and when it goes, for all of them.
fn reader_main(fd: OwnedFd, gen: u64) {
    let d = DISPLAY.get().expect("the display");
    let mut done = Taken::new();
    loop {
        let (current, waiting) = {
            let c = client(d);
            (gen == c.gen, !c.out.is_empty())
        };
        if !current {
            break;
        }
        let ready = match dsys::poll_one(fd.as_fd(), libc::POLLIN, if waiting { 10 } else { 200 }, false) {
            Ok(r) => usize::from(r != 0),
            Err(Errno(libc::EINTR)) => 0,
            Err(_) => break,
        };
        if ready > 0 {
            let mut packet = [0u8; Message::BYTES];
            let gone = match dsys::recv_packet(fd.as_fd(), &mut packet, libc::MSG_DONTWAIT) {
                Ok(r) if r.length == 0 => true,
                Ok(r) => {
                    let m = (r.length == Message::BYTES).then(|| Message::parse(&packet)).flatten();
                    if let Some(m) = m.filter(|m| m.is(Kind::Done)) {
                        let mut c = client(d);
                        c.take_done(Message::wide(m.a, m.b), 0, &mut done, false);
                        let off = m.c & DONE_FAILED != 0 && gen == c.gen && c.direct;
                        if off {
                            c.direct = false;
                        }
                        drop(c);
                        if off {
                            loge!("display: the helper could not copy a frame from guest RAM; xnuhost copies the frames again");
                        }
                    } else if let Some(_m) = m.filter(|m| m.is(Kind::Panel) && m.d & PANEL_DIRECT != 0) {
                        let mut c = client(d);
                        if gen == c.gen && !c.direct {
                            c.direct = true;
                            c.send_memory(fd.as_fd(), d.direct_enabled);
                        }
                    }
                    false
                }
                Err(Errno(e)) => e != libc::EAGAIN && e != libc::EINTR,
            };
            if gone {
                break;
            }
        }
        done.answer();
        let now = now_us();
        let (report, frames, total, max, timeouts, copies, acks, confirms, copy_total, copy_max) = {
            let mut c = client(d);
            c.take_done(0, now - DIRECT_TIMEOUT_MS * 1000, &mut done, true);
            let report = now - c.stats.since_us >= 10_000_000;
            let s = &c.stats;
            let figures = (
                report,
                s.frames,
                s.total_us,
                s.max_us,
                s.timeouts,
                s.copies,
                s.acks,
                s.copy_confirms,
                s.copy_total_us,
                s.copy_max_us,
            );
            if report {
                c.stats = Stats { since_us: now, ..Stats::default() };
            }
            figures
        };
        crate::frame_path::report(now as u64);
        done.answer();
        if report && (frames != 0 || timeouts != 0 || copies != 0 || acks != 0) {
            let acked = if acks != 0 {
                format!(
                    "; {} answered at the send (display-ack=send), the helper's copies confirmed after: mean {:.1} ms, max {:.1} ms",
                    acks,
                    if confirms != 0 { copy_total as f64 / 1000.0 / confirms as f64 } else { 0.0 },
                    copy_max as f64 / 1000.0
                )
            } else {
                String::new()
            };
            logi!(
                "display: 10 s: {} frames copied by the helper from guest RAM (its answer: mean {:.1} ms, max {:.1} ms; since \
                 2026-11-23 the helper answers once the frame is in its snapshot, before its post), {} not answered \
                 within {} ms, {} flushes of xnuhost's own copy{}",
                frames,
                if frames != 0 { total as f64 / 1000.0 / frames as f64 } else { 0.0 },
                max as f64 / 1000.0,
                timeouts,
                DIRECT_TIMEOUT_MS,
                copies,
                acked
            );
        }
    }
    // The helper is gone or another one took over: what it was shown is answered for. (A helper that took over has had
    // the frames already: helper_attach answered for them, and later ones are its own.)
    let lost_current = {
        let mut c = client(d);
        if gen == c.gen {
            c.take_done(u64::MAX, 0, &mut done, true);
            c.drop_helper();
            d.headless.store(true, Ordering::Release);
            true
        } else {
            false
        }
    };
    done.answer();
    if lost_current {
        crate::gpu3d_kgsl::quiesce();
    }
}

fn helper_attach(d: &Display, fd: OwnedFd, flags: u32) {
    let hello = Message::new(Kind::Hello, d.frame.width, d.frame.height, d.frame.stride, d.frame.format);
    let shm = d.shm.as_ref().expect("the shm frame");
    if hello.send(fd.as_fd(), &[shm.as_fd()], 0).is_err() {
        return;
    }
    // The helper's options, right after the hello (before any frame: its poster chooses its path at the first post).
    // display-post=serial: the old timing (a helper older than 2026-11-24 ignores the message and has it anyway);
    // display-present=ahb (the default): write-only buffers on a child of the layer (a helper older than 2026-11-25
    // ignores the bit and keeps the window). Nothing is sent when neither is asked.
    let options =
        (if d.serial_post { OPTION_SERIAL_POST } else { 0 }) | (if d.present_ahb { OPTION_PRESENT_AHB } else { 0 });
    if options != 0 {
        let _ = Message::new(Kind::Options, options, 0, 0, 0).send(fd.as_fd(), &[], 0);
    }
    let mut done = Taken::new();
    let direct = {
        let mut c = client(d);
        // the newest helper wins; the last one's frames: it will not answer for them now
        c.take_done(u64::MAX, 0, &mut done, true);
        let reader = fd.try_clone();
        c.fd = Some(fd);
        c.gen += 1;
        d.headless.store(false, Ordering::Release);
        c.direct = d.direct_enabled && flags & PANEL_DIRECT != 0;
        c.memory = false;
        let raw = c.fd.as_ref().unwrap().as_raw_fd();
        // SAFETY: the client's descriptor, held by `c`.
        c.send_memory(unsafe { BorrowedFd::borrow_raw(raw) }, d.direct_enabled);
        let gen = c.gen;
        let started = reader.ok().and_then(|r| std::thread::Builder::new().spawn(move || reader_main(r, gen)).ok());
        if started.is_none() {
            c.direct = false; // nobody would read its answers
        }
        c.direct
    };
    done.answer();
    logi!("display: a helper connected{}", if direct { " (it copies frames directly)" } else { "" });
    flush(0, 0, d.frame.width, d.frame.height);
}

fn accept_main() {
    let d = DISPLAY.get().expect("the display");
    let Some(listen) = d.listen.as_ref() else { return };
    loop {
        match dsys::accept(listen.as_fd()) {
            Ok(fd) => helper_attach(d, fd, 0), // a later report says whether it is direct (reader_main)
            Err(Errno(libc::EINTR)) => continue,
            Err(_) => return,
        }
    }
}

fn wait_readable(fd: BorrowedFd<'_>, timeout_ms: i32) -> usize {
    dsys::poll_one(fd, libc::POLLIN, timeout_ms, true).map_or(0, |r| usize::from(r != 0))
}

// The mode surfaceflinger runs the panel in, from the helper the fork's switch starts beside xnuhost. Bounded: a
// session without a helper shows nothing anyway, and must still boot. A helper that connected but reports nothing keeps
// its connection and gets the hello all the same.
const HELPER_CONNECT_MS: i32 = 10000;
const HELPER_REPORT_MS: i32 = 8000; // under the 10 s a helper waits for the hello

/// The helper's report: the panel's mode and flags, and its connection (kept even without a report).
/// A well-formed hello keeps its capabilities even when the helper does not know the panel size.
fn helper_panel_packet(packet: &[u8]) -> Option<(Option<PanelMode>, u32)> {
    if packet.len() != config::PANEL_REPORT_SIZE || !packet.starts_with(b"XHDP") {
        return None;
    }
    Some((config::panel_report(packet), le::u32(packet, 16)))
}

fn helper_report(listen: Option<&OwnedFd>, first: &mut Option<OwnedFd>) -> Option<(Option<PanelMode>, u32)> {
    let listen = listen?;
    if wait_readable(listen.as_fd(), HELPER_CONNECT_MS) == 0 {
        logi!("display: no helper connected within {} s", HELPER_CONNECT_MS / 1000);
        return None;
    }
    let fd = dsys::accept(listen.as_fd()).ok()?;
    let client = first.insert(fd);
    if wait_readable(client.as_fd(), HELPER_REPORT_MS) == 0 {
        logi!("display: the helper did not report the panel's mode");
        return None;
    }
    let mut packet = [0u8; Message::BYTES];
    let report = dsys::recv_packet(client.as_fd(), &mut packet, libc::MSG_DONTWAIT)
        .ok()
        .and_then(|r| helper_panel_packet(packet.get(..r.length)?));
    match report {
        Some((panel, flags)) => Some((panel, flags)),
        None => {
            logi!("display: the helper's report of the panel's mode was not usable");
            None
        }
    }
}

// ---- drm ---------------------------------------------------------------------------------------------------------------
mod kms {
    //! The few KMS ioctls of the DRM back end (drm/drm_mode.h's structures, by hand).
    use std::os::fd::{AsRawFd, FromRawFd, OwnedFd, RawFd};
    use xh_core::ioctl::{io, ioctl};

    const fn iow(nr: u8, size: usize) -> u32 {
        xh_core::ioctl::iow(b'd', nr, size)
    }
    const fn iowr(nr: u8, size: usize) -> u32 {
        xh_core::ioctl::iowr(b'd', nr, size)
    }
    pub const SET_CLIENT_CAP: u32 = iow(0x0d, std::mem::size_of::<SetClientCap>());
    const PRIME_HANDLE_TO_FD: u32 = iowr(0x2d, std::mem::size_of::<PrimeHandle>());
    pub const SET_MASTER: u32 = io(b'd', 0x1e);
    pub const DROP_MASTER: u32 = io(b'd', 0x1f);
    pub const GETRESOURCES: u32 = iowr(0xa0, std::mem::size_of::<CardRes>());
    pub const SETCRTC: u32 = iowr(0xa2, std::mem::size_of::<Crtc>());
    pub const GETENCODER: u32 = iowr(0xa6, std::mem::size_of::<Encoder>());
    pub const GETCONNECTOR: u32 = iowr(0xa7, std::mem::size_of::<Connector>());
    pub const GETPROPERTY: u32 = iowr(0xaa, std::mem::size_of::<GetProperty>());
    pub const SETPROPERTY: u32 = iowr(0xab, std::mem::size_of::<ConnectorSetProperty>());
    pub const GETPROPBLOB: u32 = iowr(0xac, std::mem::size_of::<GetBlob>());
    pub const ADDFB: u32 = iowr(0xae, std::mem::size_of::<FbCmd>());
    pub const PAGE_FLIP: u32 = iowr(0xb0, std::mem::size_of::<PageFlip>());
    pub const DIRTYFB: u32 = iowr(0xb1, std::mem::size_of::<FbDirty>());
    pub const CREATE_DUMB: u32 = iowr(0xb2, std::mem::size_of::<CreateDumb>());
    pub const MAP_DUMB: u32 = iowr(0xb3, std::mem::size_of::<MapDumb>());
    pub const GETPLANERESOURCES: u32 = iowr(0xb5, std::mem::size_of::<PlaneRes>());
    pub const GETPLANE: u32 = iowr(0xb6, std::mem::size_of::<GetPlane>());
    pub const OBJ_GETPROPERTIES: u32 = iowr(0xb9, std::mem::size_of::<ObjGetProperties>());
    pub const ATOMIC: u32 = iowr(0xbc, std::mem::size_of::<Atomic>());
    pub const CREATEPROPBLOB: u32 = iowr(0xbd, std::mem::size_of::<CreateBlob>());
    pub const DESTROYPROPBLOB: u32 = iowr(0xbe, std::mem::size_of::<DestroyBlob>());
    pub const CLIENT_CAP_UNIVERSAL_PLANES: u64 = 2;
    pub const CLIENT_CAP_ATOMIC: u64 = 3;
    pub const OBJECT_CRTC: u32 = 0xcccc_cccc;
    pub const OBJECT_CONNECTOR: u32 = 0xc0c0_c0c0;
    pub const OBJECT_PLANE: u32 = 0xeeee_eeee;
    pub const PLANE_TYPE_OVERLAY: u64 = 0;
    pub const PLANE_TYPE_PRIMARY: u64 = 1;
    /// `DRM_FORMAT_XRGB8888` (`"XR24"`), the format created by `DRM_IOCTL_MODE_ADDFB` with `bpp = 32, depth = 24`.
    pub const DRM_FORMAT_XRGB8888: u32 = 0x3432_5258;
    pub const ATOMIC_TEST_ONLY: u32 = 0x0100;
    pub const ATOMIC_NONBLOCK: u32 = 0x0200;
    pub const ATOMIC_ALLOW_MODESET: u32 = 0x0400;
    pub const PROP_RANGE: u32 = 1 << 1;
    const PROP_IMMUTABLE: u32 = 1 << 2;
    const PROP_ENUM: u32 = 1 << 3;
    /// `DRM_MODE_PROP_BITMASK` (`1 << 5 = 0x20`; `1 << 4 = 0x10` is `DRM_MODE_PROP_BLOB`).
    pub const PROP_BITMASK: u32 = 1 << 5;
    pub const MODE_TYPE_PREFERRED: u32 = 1 << 3;
    /// drm_mode.h's DRM_MODE_PAGE_FLIP_EVENT: the flip's completion is read from the descriptor.
    pub const PAGE_FLIP_EVENT: u32 = 0x01;
    /// drm.h's DRM_EVENT_FLIP_COMPLETE.
    pub const EVENT_FLIP_COMPLETE: u32 = 0x02;

    /// Returns the highest `user_data` among `DRM_EVENT_FLIP_COMPLETE` records in `buf` (whole `struct drm_event` /
    /// `struct drm_event_vblank` records: `{ u32 type, u32 length, u64 user_data, ... }`), or `None` if there is none.
    pub fn flip_completed_seq(buf: &[u8]) -> Option<u64> {
        let mut at = 0usize;
        let mut best: Option<u64> = None;
        while at + 8 <= buf.len() {
            let kind = u32::from_ne_bytes(buf[at..at + 4].try_into().unwrap());
            let length = u32::from_ne_bytes(buf[at + 4..at + 8].try_into().unwrap()) as usize;
            if kind == EVENT_FLIP_COMPLETE {
                let seq = if length >= 16 && at + 16 <= buf.len() {
                    u64::from_ne_bytes(buf[at + 8..at + 16].try_into().unwrap())
                } else {
                    0
                };
                best = Some(best.map_or(seq, |prev| prev.max(seq)));
            }
            if length < 8 {
                break;
            }
            at = at.saturating_add(length);
        }
        best
    }

    /// Whether the events read from the descriptor hold a flip's completion.
    #[cfg(test)]
    pub fn flip_completed(buf: &[u8]) -> bool {
        flip_completed_seq(buf).is_some()
    }

    /// NUL-terminated mode name from `ModeInfo::name`.
    pub fn mode_name(m: &ModeInfo) -> &str {
        prop_name(&m.name)
    }

    /// Refresh rate of a DRM mode in Hz: `vrefresh`, else derived from `clock / (htotal * vtotal)`.
    pub fn mode_hz(m: &ModeInfo) -> u32 {
        if m.vrefresh != 0 {
            return m.vrefresh;
        }
        let total = m.htotal as u64 * m.vtotal as u64;
        (m.clock as u64 * 1000 + total / 2).checked_div(total).unwrap_or(0) as u32
    }

    /// The mode the back end sets: the largest (the panel's native size, not a lower One UI resolution of the same
    /// panel), then the fastest, then the preferred one.
    pub fn pick_mode(modes: &[ModeInfo]) -> Option<ModeInfo> {
        modes
            .iter()
            .filter(|m| m.hdisplay != 0 && m.vdisplay != 0)
            .max_by_key(|m| {
                (m.hdisplay as u32 * m.vdisplay as u32, mode_hz(m), (m.kind & MODE_TYPE_PREFERRED != 0) as u32)
            })
            .copied()
    }

    /// Picks a same-resolution (`hdisplay x vdisplay`) mode with a different refresh rate than `target` for a 2-step
    /// atomic modeset bounce (`bounce -> target`) when a panel DDIC stayed at a lower VRR rate while DRM's cached CRTC
    /// mode already matched `target`. Prefers a rate that also differs from `avoid_hz` (the stuck VRR rate) and is as
    /// fast as possible (e.g. `1440x3120x80xcmdHS` on S24 Ultra when bouncing from 30 Hz to 120 Hz).
    pub fn pick_bounce_mode(modes: &[ModeInfo], target: &ModeInfo, avoid_hz: Option<u32>) -> Option<ModeInfo> {
        let target_hz = mode_hz(target);
        modes
            .iter()
            .filter(|m| {
                m.hdisplay == target.hdisplay
                    && m.vdisplay == target.vdisplay
                    && mode_hz(m) != 0
                    && mode_hz(m) != target_hz
            })
            .max_by_key(|m| {
                let hz = mode_hz(m);
                let avoids_current = (avoid_hz != Some(hz)) as u8;
                (avoids_current, hz)
            })
            .copied()
    }

    #[repr(C)]
    #[derive(Default)]
    pub struct CardRes {
        pub fb_id_ptr: u64,
        pub crtc_id_ptr: u64,
        pub connector_id_ptr: u64,
        pub encoder_id_ptr: u64,
        pub count_fbs: u32,
        pub count_crtcs: u32,
        pub count_connectors: u32,
        pub count_encoders: u32,
        pub min_width: u32,
        pub max_width: u32,
        pub min_height: u32,
        pub max_height: u32,
    }
    #[repr(C)]
    #[derive(Clone, Copy, Default)]
    pub struct ModeInfo {
        pub clock: u32,
        pub hdisplay: u16,
        pub hsync_start: u16,
        pub hsync_end: u16,
        pub htotal: u16,
        pub hskew: u16,
        pub vdisplay: u16,
        pub vsync_start: u16,
        pub vsync_end: u16,
        pub vtotal: u16,
        pub vscan: u16,
        pub vrefresh: u32,
        pub flags: u32,
        pub kind: u32,
        pub name: [u8; 32],
    }
    #[repr(C)]
    #[derive(Default)]
    pub struct Connector {
        pub encoders_ptr: u64,
        pub modes_ptr: u64,
        pub props_ptr: u64,
        pub prop_values_ptr: u64,
        pub count_modes: u32,
        pub count_props: u32,
        pub count_encoders: u32,
        pub encoder_id: u32,
        pub connector_id: u32,
        pub connector_type: u32,
        pub connector_type_id: u32,
        pub connection: u32,
        pub mm_width: u32,
        pub mm_height: u32,
        pub subpixel: u32,
        pub pad: u32,
    }
    #[repr(C)]
    #[derive(Default)]
    pub struct Encoder {
        pub encoder_id: u32,
        pub encoder_type: u32,
        pub crtc_id: u32,
        pub possible_crtcs: u32,
        pub possible_clones: u32,
    }
    #[repr(C)]
    #[derive(Default)]
    pub struct CreateDumb {
        pub height: u32,
        pub width: u32,
        pub bpp: u32,
        pub flags: u32,
        pub handle: u32,
        pub pitch: u32,
        pub size: u64,
    }
    #[repr(C)]
    #[derive(Default)]
    pub struct FbCmd {
        pub fb_id: u32,
        pub width: u32,
        pub height: u32,
        pub pitch: u32,
        pub bpp: u32,
        pub depth: u32,
        pub handle: u32,
    }
    #[repr(C)]
    #[derive(Default)]
    pub struct MapDumb {
        pub handle: u32,
        pub pad: u32,
        pub offset: u64,
    }
    #[repr(C)]
    #[derive(Default)]
    pub struct Crtc {
        pub set_connectors_ptr: u64,
        pub count_connectors: u32,
        pub crtc_id: u32,
        pub fb_id: u32,
        pub x: u32,
        pub y: u32,
        pub gamma_size: u32,
        pub mode_valid: u32,
        pub mode: ModeInfo,
    }
    #[repr(C)]
    #[derive(Default)]
    pub struct ClipRect {
        pub x1: u16,
        pub y1: u16,
        pub x2: u16,
        pub y2: u16,
    }
    #[repr(C)]
    #[derive(Default)]
    pub struct PageFlip {
        pub crtc_id: u32,
        pub fb_id: u32,
        pub flags: u32,
        pub reserved: u32,
        pub user_data: u64,
    }
    #[repr(C)]
    #[derive(Default)]
    pub struct FbDirty {
        pub fb_id: u32,
        pub flags: u32,
        pub color: u32,
        pub num_clips: u32,
        pub clips_ptr: u64,
    }
    #[repr(C)]
    #[derive(Default)]
    pub struct GetProperty {
        pub values_ptr: u64,
        pub enum_blob_ptr: u64,
        pub prop_id: u32,
        pub flags: u32,
        pub name: [u8; 32],
        pub count_values: u32,
        pub count_enum_blobs: u32,
    }
    #[repr(C)]
    #[derive(Default)]
    pub struct ConnectorSetProperty {
        pub value: u64,
        pub prop_id: u32,
        pub connector_id: u32,
    }
    #[repr(C)]
    #[derive(Default)]
    pub struct ObjGetProperties {
        pub props_ptr: u64,
        pub prop_values_ptr: u64,
        pub count_props: u32,
        pub obj_id: u32,
        pub obj_type: u32,
    }
    #[repr(C)]
    #[derive(Default)]
    pub struct SetClientCap {
        pub capability: u64,
        pub value: u64,
    }
    #[repr(C)]
    #[derive(Default)]
    pub struct PlaneRes {
        pub plane_id_ptr: u64,
        pub count_planes: u32,
        pub pad: u32,
    }
    #[repr(C)]
    #[derive(Default)]
    pub struct GetPlane {
        pub plane_id: u32,
        pub crtc_id: u32,
        pub fb_id: u32,
        pub possible_crtcs: u32,
        pub gamma_size: u32,
        pub count_format_types: u32,
        pub format_type_ptr: u64,
    }
    #[repr(C)]
    #[derive(Default)]
    pub struct Atomic {
        pub flags: u32,
        pub count_objs: u32,
        pub objs_ptr: u64,
        pub count_props_ptr: u64,
        pub props_ptr: u64,
        pub prop_values_ptr: u64,
        pub reserved: u64,
        pub user_data: u64,
    }
    #[repr(C)]
    #[derive(Default)]
    pub struct GetBlob {
        pub blob_id: u32,
        pub length: u32,
        pub data: u64,
    }
    #[repr(C)]
    #[derive(Default)]
    pub struct CreateBlob {
        pub data: u64,
        pub length: u32,
        pub blob_id: u32,
    }
    #[repr(C)]
    #[derive(Clone, Copy, Default)]
    pub struct PropEnum {
        pub value: u64,
        pub name: [u8; 32],
    }
    #[repr(C)]
    #[derive(Default)]
    pub struct DestroyBlob {
        pub blob_id: u32,
    }
    // drm_mode.h's sizes
    const _: () = assert!(std::mem::size_of::<CardRes>() == 64 && std::mem::size_of::<ModeInfo>() == 68);
    const _: () = assert!(std::mem::size_of::<Connector>() == 80 && std::mem::size_of::<Encoder>() == 20);
    const _: () = assert!(std::mem::size_of::<CreateDumb>() == 32 && std::mem::size_of::<FbCmd>() == 28);
    const _: () = assert!(std::mem::size_of::<MapDumb>() == 16 && std::mem::size_of::<Crtc>() == 104);
    const _: () = assert!(std::mem::size_of::<PageFlip>() == 24 && std::mem::size_of::<FbDirty>() == 24);
    const _: () =
        assert!(std::mem::size_of::<GetProperty>() == 64 && std::mem::size_of::<ConnectorSetProperty>() == 16);
    const _: () = assert!(std::mem::size_of::<SetClientCap>() == 16 && std::mem::size_of::<PlaneRes>() == 16);
    const _: () = assert!(std::mem::size_of::<GetPlane>() == 32 && std::mem::size_of::<Atomic>() == 56);
    const _: () = assert!(std::mem::size_of::<GetBlob>() == 16);
    const _: () = assert!(std::mem::size_of::<CreateBlob>() == 16 && std::mem::size_of::<DestroyBlob>() == 4);
    const _: () = assert!(std::mem::size_of::<PropEnum>() == 40);
    #[cfg(target_pointer_width = "64")]
    const _: () = assert!(std::mem::size_of::<ObjGetProperties>() == 32);

    /// Completion mechanism for non-blocking `Present::Atomic` flips.
    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    pub enum AtomicFenceKind {
        /// Qualcomm `msm_drm` CRTC `output_fence` (`CRTC_PROP_OUTPUT_FENCE`, `ATOMIC_ALLOW_MODESET | ATOMIC_NONBLOCK`
        /// = `0x600`, pipelined `max_inflight = 2`). Signals at `ctl_done_irq` (`PP_DONE` / `signal_release_fence`),
        /// proving SDE SSPP has 100% finished reading the buffer into DDIC GRAM (zero tear / zero premature buffer
        /// reuse) while avoiding `RETIRE_FENCE`'s premature `wr_ptr_irq` wakeup that stalled Commit N+2 inside the
        /// kernel.
        CrtcSdeOutputFence { crtc: u32, prop: u32 },
        /// Qualcomm `msm_drm` connector `RETIRE_FENCE` (`ATOMIC_ALLOW_MODESET | ATOMIC_NONBLOCK` = `0x600`, pipelined
        /// `max_inflight = 2`, fallback if CRTC `output_fence` is absent).
        ConnRetireFence { connector: u32, prop: u32 },
        /// Standard DRM CRTC `OUT_FENCE_PTR` (`ATOMIC_NONBLOCK`, `max_inflight = 1`).
        CrtcOutFence { crtc: u32, prop: u32 },
        /// Fallback: CRTC `ACTIVE = 1` with `ATOMIC_NONBLOCK | PAGE_FLIP_EVENT` (`max_inflight = 1`).
        PageFlipEvent { crtc: u32, active_prop: u32 },
    }

    /// Primary plane (or left-half plane when `split_plane` is `Some`), optional right-half physical SSPP plane for
    /// Qualcomm `2-LM` `src_split` (`LM_SPLIT`), and completion mechanism for `Present::Atomic` flips.
    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    pub struct AtomicTarget {
        pub plane: u32,
        pub fb_prop: u32,
        /// Optional right-half physical SSPP `(plane_id, fb_id_prop)` sharing the same dumb buffer `FB_ID` on each
        /// atomic flip so left (`0..w/2`) and right (`w/2..w`) scan out in parallel across both Layer Mixers.
        pub split_plane: Option<(u32, u32)>,
        pub fence: AtomicFenceKind,
    }

    impl AtomicTarget {
        pub fn max_inflight(&self) -> usize {
            match self.fence {
                AtomicFenceKind::CrtcSdeOutputFence { .. } | AtomicFenceKind::ConnRetireFence { .. } => {
                    super::MAX_INFLIGHT
                }
                AtomicFenceKind::CrtcOutFence { .. } | AtomicFenceKind::PageFlipEvent { .. } => 1,
            }
        }

        pub fn uses_fence(&self) -> bool {
            !matches!(self.fence, AtomicFenceKind::PageFlipEvent { .. })
        }

        pub fn desc(&self) -> &'static str {
            match self.fence {
                AtomicFenceKind::CrtcSdeOutputFence { .. } => "output_fence 0x600",
                AtomicFenceKind::ConnRetireFence { .. } => "RETIRE_FENCE 0x600",
                AtomicFenceKind::CrtcOutFence { .. } => "OUT_FENCE_PTR",
                AtomicFenceKind::PageFlipEvent { .. } => "PAGE_FLIP_EVENT",
            }
        }
    }

    /// Flat stack-allocated arrays ready to pass into `DRM_IOCTL_MODE_ATOMIC` for a per-frame flip:
    /// - Single-plane (`len == 2`): `[plane, conn_or_crtc]`
    /// - Dual-SSPP `LM_SPLIT` (`len == 3`): `[left_plane, right_plane, conn_or_crtc]`
    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    pub struct FlipArrays {
        pub len: usize,
        pub objs: [u32; 3],
        pub count_props: [u32; 3],
        pub props: [u32; 3],
        pub values: [u64; 3],
    }

    /// Builds the `(objs, count_props, props, values)` arrays for a non-blocking atomic flip updating `target.plane`
    /// (and `target.split_plane` when dual-SSPP `LM_SPLIT` is active) to `fb`, and attaching `target.fence`
    /// (`output_fence` pointer, `RETIRE_FENCE` pointer, `OUT_FENCE_PTR` pointer, or CRTC `ACTIVE = 1`).
    pub fn build_flip_arrays(target: AtomicTarget, fb: u32, fence_ptr: u64) -> FlipArrays {
        let (fence_obj, fence_prop, fence_val) = match target.fence {
            AtomicFenceKind::CrtcSdeOutputFence { crtc, prop } => (crtc, prop, fence_ptr),
            AtomicFenceKind::ConnRetireFence { connector, prop } => (connector, prop, fence_ptr),
            AtomicFenceKind::CrtcOutFence { crtc, prop } => (crtc, prop, fence_ptr),
            AtomicFenceKind::PageFlipEvent { crtc, active_prop } => (crtc, active_prop, 1),
        };
        if let Some((r_plane, r_fb_prop)) = target.split_plane {
            FlipArrays {
                len: 3,
                objs: [target.plane, r_plane, fence_obj],
                count_props: [1, 1, 1],
                props: [target.fb_prop, r_fb_prop, fence_prop],
                values: [fb as u64, fb as u64, fence_val],
            }
        } else {
            FlipArrays {
                len: 2,
                objs: [target.plane, fence_obj, 0],
                count_props: [1, 1, 0],
                props: [target.fb_prop, fence_prop, 0],
                values: [fb as u64, fence_val, 0],
            }
        }
    }

    /// Property IDs (and optional Qualcomm SDE state-normalization values) for one atomic plane.
    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    pub struct PlaneProps {
        pub plane: u32,
        pub fb_id: u32,
        pub crtc_id: u32,
        pub src_x: u32,
        pub src_y: u32,
        pub src_w: u32,
        pub src_h: u32,
        pub crtc_x: u32,
        pub crtc_y: u32,
        pub crtc_w: u32,
        pub crtc_h: u32,
        /// Optional `zpos` property ID (set explicitly in dual-SSPP `LM_SPLIT` modeset).
        pub zpos: Option<u32>,
        /// Optional `(alpha_prop_id, range_max)` (normalized to opaque max in dual-SSPP modeset).
        pub alpha: Option<(u32, u64)>,
        /// Optional `(blend_op_prop_id, opaque_enum_val)` (normalized to `"opaque"` in dual-SSPP modeset).
        pub blend_op: Option<(u32, u64)>,
        /// Optional `(multirect_mode_prop_id, none_enum_val)` (normalized to `"none"` in dual-SSPP modeset).
        pub multirect_mode: Option<(u32, u64)>,
        /// Optional `(rotation_prop_id, rotate_0_val)` (normalized to `rotate-0` in dual-SSPP modeset).
        pub rotation: Option<(u32, u64)>,
    }

    /// Object and property IDs needed for a synchronous `DRM_IOCTL_MODE_ATOMIC | DRM_MODE_ATOMIC_ALLOW_MODESET`
    /// initial modeset (single-plane or dual-SSPP `LM_SPLIT`) and subsequent non-blocking `Present::Atomic` flips.
    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    pub struct AtomicModesetProps {
        pub conn_crtc_id: u32,
        /// Optional Qualcomm `frame_trigger_mode`: `(prop_id, old_value, default_value)` — normalized to `default (0)`
        /// matching One UI on S24 Ultra (never `serialize_frame_trigger (1)` or mid-transfer `posted_start (2)`).
        pub conn_frame_trigger: Option<(u32, u64, u64)>,
        pub crtc_active: u32,
        pub crtc_mode_id: u32,
        pub target: AtomicTarget,
        /// Primary plane (or left-half `0..w/2` plane when `right_plane` is `Some`).
        pub left: PlaneProps,
        /// Optional right-half (`w/2..w`) independent physical SSPP plane for Qualcomm `2-LM` `src_split`.
        pub right: Option<PlaneProps>,
        /// Optional `(left_zpos, right_zpos)` when `right` is `Some` (`(0, 0)` for same-stage `src_split`, or
        /// `(0, 1)` for distinct blend stages).
        pub split_zpos: Option<(u64, u64)>,
    }

    impl AtomicModesetProps {
        /// Returns a single-plane copy keeping `primary` (full-width `0..w`), clearing any dual-SSPP split partner.
        pub fn without_split(&self, primary: PlaneProps) -> AtomicModesetProps {
            let mut copy = *self;
            copy.left = primary;
            copy.right = None;
            copy.split_zpos = None;
            copy.target.plane = primary.plane;
            copy.target.fb_prop = primary.fb_id;
            copy.target.split_plane = None;
            copy
        }
    }

    /// Flat arrays ready to pass into `DRM_IOCTL_MODE_ATOMIC | DRM_MODE_ATOMIC_ALLOW_MODESET`.
    #[derive(Clone, Debug, PartialEq, Eq)]
    pub struct ModesetArrays {
        pub objs: Vec<u32>,
        pub count_props: Vec<u32>,
        pub props: Vec<u32>,
        pub values: Vec<u64>,
    }

    #[allow(clippy::too_many_arguments)]
    fn push_plane_modeset_props(
        props: &mut Vec<u32>,
        values: &mut Vec<u64>,
        p: &PlaneProps,
        crtc: u32,
        fb: u32,
        (sx, sy, sw, sh): (u32, u32, u32, u32),
        (dx, dw, dh): (u32, u32, u32),
        zpos_and_normalize: Option<u64>,
    ) -> u32 {
        let start = props.len();
        props.extend_from_slice(&[
            p.fb_id, p.crtc_id, p.src_x, p.src_y, p.src_w, p.src_h, p.crtc_x, p.crtc_y, p.crtc_w, p.crtc_h,
        ]);
        values.extend_from_slice(&[
            fb as u64,
            crtc as u64,
            (sx as u64) << 16,
            (sy as u64) << 16,
            (sw as u64) << 16,
            (sh as u64) << 16,
            dx as u64,
            0,
            dw as u64,
            dh as u64,
        ]);
        if let Some(z) = zpos_and_normalize {
            if let Some(id) = p.zpos {
                props.push(id);
                values.push(z);
            }
            if let Some((id, val)) = p.alpha {
                props.push(id);
                values.push(val);
            }
            if let Some((id, val)) = p.blend_op {
                props.push(id);
                values.push(val);
            }
            if let Some((id, val)) = p.multirect_mode {
                props.push(id);
                values.push(val);
            }
            if let Some((id, val)) = p.rotation {
                props.push(id);
                values.push(val);
            }
        }
        (props.len() - start) as u32
    }

    /// Builds the `(objs, count_props, props, values)` arrays for an atomic modeset binding `connector -> crtc` with
    /// optional Qualcomm `frame_trigger_mode = default (0)`, `ACTIVE = 1`, `MODE_ID = mode_blob_id`, and either:
    /// - single-plane (`p.right.is_none()`): `p.left` scanning out `fb` across `0..w x 0..h`, or
    /// - dual-SSPP `LM_SPLIT` (`p.right.is_some()`): `p.left` across `0..w/2` and `p.right` across `w/2..w`, both
    ///   pointing at `fb` with normalized `zpos`/`alpha`/`blend_op`/`multirect_mode`/`rotation`.
    #[allow(clippy::too_many_arguments)]
    pub fn build_modeset_arrays(
        connector: u32,
        crtc: u32,
        p: &AtomicModesetProps,
        mode_blob_id: u32,
        fb: u32,
        w: u32,
        h: u32,
        src: (u32, u32),
    ) -> ModesetArrays {
        let mut objs = Vec::with_capacity(4);
        let mut count_props = Vec::with_capacity(4);
        let mut props = Vec::with_capacity(34);
        let mut values = Vec::with_capacity(34);

        objs.push(connector);
        props.push(p.conn_crtc_id);
        values.push(crtc as u64);
        let mut conn_count = 1u32;
        if let Some((ft_prop, _, ft_val)) = p.conn_frame_trigger {
            props.push(ft_prop);
            values.push(ft_val);
            conn_count = 2;
        }
        count_props.push(conn_count);

        objs.push(crtc);
        props.extend_from_slice(&[p.crtc_active, p.crtc_mode_id]);
        values.extend_from_slice(&[1, mode_blob_id as u64]);
        count_props.push(2);

        let (sx, sy) = ((w - src.0) / 2, (h - src.1) / 2);
        if let Some(right) = p.right.as_ref() {
            let half = w / 2;
            let shalf = src.0 / 2;
            let (lz, rz) = p.split_zpos.unwrap_or((0, 0));
            objs.push(p.left.plane);
            let lc = push_plane_modeset_props(
                &mut props,
                &mut values,
                &p.left,
                crtc,
                fb,
                (sx, sy, shalf, src.1),
                (0, half, h),
                Some(lz),
            );
            count_props.push(lc);
            objs.push(right.plane);
            let rc = push_plane_modeset_props(
                &mut props,
                &mut values,
                right,
                crtc,
                fb,
                (sx + shalf, sy, src.0 - shalf, src.1),
                (half, w - half, h),
                Some(rz),
            );
            count_props.push(rc);
        } else {
            objs.push(p.left.plane);
            let lc = push_plane_modeset_props(
                &mut props,
                &mut values,
                &p.left,
                crtc,
                fb,
                (sx, sy, src.0, src.1),
                (0, w, h),
                None,
            );
            count_props.push(lc);
        }

        ModesetArrays { objs, count_props, props, values }
    }

    /// Parses one `key=value` entry from a Qualcomm `msm_drm` `"capabilities"` property blob.
    pub fn caps_key<'a>(caps: &'a str, key: &str) -> Option<&'a str> {
        for raw in caps.lines() {
            let line = raw.trim_matches(|c: char| c.is_ascii_whitespace() || c == '\0');
            if let Some((k, v)) = line.split_once('=') {
                if k.trim() == key {
                    return Some(v.trim());
                }
            }
        }
        None
    }

    /// Whether a CRTC `"capabilities"` blob advertises Qualcomm SDE source split (`has_src_split=1`).
    pub fn caps_has_src_split(caps: &str) -> bool {
        caps_key(caps, "has_src_split").is_some_and(|v| v != "0" && !v.is_empty())
    }

    /// Whether a plane `"capabilities"` blob identifies a SmartDMA virtual slave plane (`primary_smart_plane_id=<id>`),
    /// which shares the physical SSPP DMA engine with its master plane and therefore must NOT be paired for 2-SSPP
    /// bandwidth/pixel-rate splitting.
    pub fn caps_is_virtual_smart_plane(caps: &str) -> bool {
        caps_key(caps, "primary_smart_plane_id").is_some()
    }

    /// Parses `xin_id=<n>` from a plane `"capabilities"` blob, if present.
    pub fn caps_xin_id(caps: &str) -> Option<u32> {
        caps_key(caps, "xin_id")?.parse::<u32>().ok()
    }

    /// One discovered plane candidate for [`select_primary_plane`] and [`select_split_partners`].
    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    pub struct PlaneCandidate {
        pub plane_id: u32,
        pub crtc_id: u32,
        pub fb_id: u32,
        pub possible_crtcs: u32,
        pub plane_type: Option<u64>,
        pub fb_prop: Option<u32>,
        /// True when the plane is a Qualcomm SmartDMA virtual slave (`primary_smart_plane_id=` in `capabilities`).
        pub is_virtual_smart_plane: bool,
        /// Optional hardware SSPP `xin_id` from `capabilities` (two split planes must have distinct `xin_id`).
        pub xin_id: Option<u32>,
        /// True when the plane advertises `DRM_FORMAT_XRGB8888` (or its format list was empty/unavailable).
        pub supports_xrgb8888: bool,
    }

    /// Selects the primary plane for `crtc` (at `crtc_idx`):
    /// 1. Exact active plane bound to `(crtc, initial_fb)` when `initial_fb != 0` (matches the SSPP `SETCRTC` bound);
    /// 2. Active plane bound to `crtc` with `type == PRIMARY`;
    /// 3. Any compatible plane (`possible_crtcs & (1 << crtc_idx) != 0`) with `type == PRIMARY` (preferring a plane
    ///    dedicated solely to `crtc_idx`, then lowest `plane_id`).
    pub fn select_primary_plane(
        candidates: &[PlaneCandidate],
        crtc: u32,
        crtc_idx: usize,
        initial_fb: u32,
    ) -> Option<(u32, u32)> {
        let crtc_bit = 1u32.checked_shl(crtc_idx as u32)?;
        candidates
            .iter()
            .filter_map(|p| {
                let fb_prop = p.fb_prop?;
                if p.possible_crtcs & crtc_bit == 0 {
                    return None;
                }
                let rank = if p.crtc_id == crtc && initial_fb != 0 && p.fb_id == initial_fb {
                    3u8
                } else if p.crtc_id == crtc && p.plane_type == Some(PLANE_TYPE_PRIMARY) {
                    2u8
                } else if p.plane_type == Some(PLANE_TYPE_PRIMARY) {
                    1u8
                } else {
                    return None;
                };
                let dedicated = (p.possible_crtcs == crtc_bit) as u8;
                Some((rank, dedicated, p.plane_id, fb_prop))
            })
            .max_by_key(|&(rank, dedicated, plane_id, _)| (rank, dedicated, std::cmp::Reverse(plane_id)))
            .map(|(_, _, plane_id, fb_prop)| (plane_id, fb_prop))
    }

    /// Returns candidate independent physical SSPP partner planes for `primary_plane_id` on `crtc` (`crtc_idx`) in
    /// preference order:
    /// - excludes `primary_plane_id`, `CURSOR` planes, planes bound to another active CRTC (`crtc_id != 0 && != crtc`),
    ///   planes incompatible with `crtc_idx` or `XRGB8888`, SmartDMA virtual slave planes (`is_virtual_smart_plane`),
    ///   and any plane sharing `primary_xin_id`;
    /// - prefers `OVERLAY` over unused other-CRTC `PRIMARY`, unused (`crtc_id == 0`) over active, then lowest `plane_id`.
    pub fn select_split_partners(
        candidates: &[PlaneCandidate],
        primary_plane_id: u32,
        primary_xin_id: Option<u32>,
        crtc: u32,
        crtc_idx: usize,
    ) -> Vec<u32> {
        let Some(crtc_bit) = 1u32.checked_shl(crtc_idx as u32) else { return Vec::new() };
        let mut ranked: Vec<(u8, u8, u32)> = candidates
            .iter()
            .filter_map(|p| {
                if p.plane_id == primary_plane_id
                    || p.fb_prop.is_none()
                    || (p.possible_crtcs & crtc_bit) == 0
                    || p.is_virtual_smart_plane
                    || !p.supports_xrgb8888
                    || (p.crtc_id != 0 && p.crtc_id != crtc)
                {
                    return None;
                }
                if let (Some(px), Some(cx)) = (primary_xin_id, p.xin_id) {
                    if px == cx {
                        return None;
                    }
                }
                let type_rank = match p.plane_type {
                    Some(PLANE_TYPE_OVERLAY) => 2u8,
                    Some(PLANE_TYPE_PRIMARY) => 1u8,
                    _ => return None,
                };
                let unused = (p.crtc_id == 0) as u8;
                Some((type_rank, unused, p.plane_id))
            })
            .collect();
        ranked.sort_by_key(|&(type_rank, unused, plane_id)| {
            (std::cmp::Reverse(type_rank), std::cmp::Reverse(unused), plane_id)
        });
        ranked.into_iter().map(|(_, _, id)| id).collect()
    }

    type PropEntry = (u32, u64, String);
    type PlanePropList = Vec<(u32, Vec<PropEntry>)>;

    /// Reads `(prop_id, current_value, name)` pairs for a DRM object via `OBJ_GETPROPERTIES` + `GETPROPERTY`.
    fn object_props(raw: RawFd, obj_id: u32, obj_type: u32) -> Vec<PropEntry> {
        let mut prop_ids = vec![0u32; 64];
        let mut prop_vals = vec![0u64; 64];
        let mut obj = ObjGetProperties {
            props_ptr: prop_ids.as_mut_ptr() as u64,
            prop_values_ptr: prop_vals.as_mut_ptr() as u64,
            count_props: prop_ids.len() as u32,
            obj_id,
            obj_type,
        };
        if !call(raw, OBJ_GETPROPERTIES, &mut obj) {
            return Vec::new();
        }
        let n = obj.count_props as usize;
        if n > prop_ids.len() && n <= 256 {
            prop_ids.resize(n, 0);
            prop_vals.resize(n, 0);
            obj.props_ptr = prop_ids.as_mut_ptr() as u64;
            obj.prop_values_ptr = prop_vals.as_mut_ptr() as u64;
            obj.count_props = n as u32;
            if !call(raw, OBJ_GETPROPERTIES, &mut obj) {
                return Vec::new();
            }
        }
        let count = (obj.count_props as usize).min(prop_ids.len());
        let mut out = Vec::with_capacity(count);
        for i in 0..count {
            let mut gp = GetProperty { prop_id: prop_ids[i], ..Default::default() };
            if call(raw, GETPROPERTY, &mut gp) {
                out.push((prop_ids[i], prop_vals[i], prop_name(&gp.name).to_owned()));
            }
        }
        out
    }

    /// Reads a DRM property blob (such as Qualcomm's `"capabilities"` text blob) via `DRM_IOCTL_MODE_GETPROPBLOB`.
    fn read_prop_blob(raw: RawFd, blob_id: u32) -> Option<String> {
        if blob_id == 0 {
            return None;
        }
        let mut hdr = GetBlob { blob_id, length: 0, data: 0 };
        if !call(raw, GETPROPBLOB, &mut hdr) || hdr.length == 0 || hdr.length > 65536 {
            return None;
        }
        let mut buf = vec![0u8; hdr.length as usize];
        let mut req = GetBlob { blob_id, length: hdr.length, data: buf.as_mut_ptr() as u64 };
        if !call(raw, GETPROPBLOB, &mut req) {
            return None;
        }
        let len = (req.length as usize).min(buf.len());
        Some(String::from_utf8_lossy(&buf[..len]).into_owned())
    }

    fn find_prop(props: &[PropEntry], obj_label: &str, want: &str) -> Result<u32, String> {
        props
            .iter()
            .find(|(_, _, name)| name == want)
            .map(|&(id, _, _)| id)
            .ok_or_else(|| format!("{obj_label} has no {want} property"))
    }

    fn find_prop_opt(props: &[PropEntry], want: &str) -> Option<(u32, u64)> {
        props.iter().find(|(_, _, name)| name == want).map(|&(id, val, _)| (id, val))
    }

    fn enable_atomic_caps(raw: RawFd) -> Result<(), String> {
        let mut cap = SetClientCap { capability: CLIENT_CAP_UNIVERSAL_PLANES, value: 1 };
        if !call(raw, SET_CLIENT_CAP, &mut cap) {
            return Err(format!("SET_CLIENT_CAP(UNIVERSAL_PLANES): {}", std::io::Error::last_os_error()));
        }
        let mut cap = SetClientCap { capability: CLIENT_CAP_ATOMIC, value: 1 };
        if !call(raw, SET_CLIENT_CAP, &mut cap) {
            return Err(format!("SET_CLIENT_CAP(ATOMIC): {}", std::io::Error::last_os_error()));
        }
        Ok(())
    }

    fn plane_supports_xrgb8888(raw: RawFd, plane_id: u32, count_format_types: u32) -> bool {
        if count_format_types == 0 || count_format_types > 256 {
            return true;
        }
        let mut fmts = vec![0u32; count_format_types as usize];
        let mut gp = GetPlane {
            plane_id,
            count_format_types: fmts.len() as u32,
            format_type_ptr: fmts.as_mut_ptr() as u64,
            ..Default::default()
        };
        if !call(raw, GETPLANE, &mut gp) {
            return true;
        }
        let n = (gp.count_format_types as usize).min(fmts.len());
        fmts[..n].contains(&DRM_FORMAT_XRGB8888)
    }

    fn discover_planes(raw: RawFd, crtc_idx: usize) -> Result<(Vec<PlaneCandidate>, PlanePropList), String> {
        let mut plane_ids = vec![0u32; 64];
        let mut pres =
            PlaneRes { plane_id_ptr: plane_ids.as_mut_ptr() as u64, count_planes: plane_ids.len() as u32, pad: 0 };
        if !call(raw, GETPLANERESOURCES, &mut pres) {
            return Err(format!("GETPLANERESOURCES: {}", std::io::Error::last_os_error()));
        }
        let n_planes = pres.count_planes as usize;
        if n_planes > plane_ids.len() && n_planes <= 256 {
            plane_ids.resize(n_planes, 0);
            pres.plane_id_ptr = plane_ids.as_mut_ptr() as u64;
            pres.count_planes = n_planes as u32;
            if !call(raw, GETPLANERESOURCES, &mut pres) {
                return Err(format!("GETPLANERESOURCES(retry): {}", std::io::Error::last_os_error()));
            }
        }
        let count = (pres.count_planes as usize).min(plane_ids.len());
        let crtc_bit = 1u32.checked_shl(crtc_idx as u32).ok_or_else(|| format!("crtc_idx {crtc_idx} out of range"))?;
        let mut candidates = Vec::new();
        let mut plane_props_list = Vec::new();
        for &plane_id in &plane_ids[..count] {
            let mut gp = GetPlane { plane_id, ..Default::default() };
            if !call(raw, GETPLANE, &mut gp) || (gp.possible_crtcs & crtc_bit) == 0 {
                continue;
            }
            let props = object_props(raw, plane_id, OBJECT_PLANE);
            let fb_prop = props.iter().find(|(_, _, name)| name == "FB_ID").map(|&(id, _, _)| id);
            let plane_type = props.iter().find(|(_, _, name)| name == "type").map(|&(_, val, _)| val);
            let caps = find_prop_opt(&props, "capabilities").and_then(|(_, blob)| read_prop_blob(raw, blob as u32));
            let is_virtual_smart_plane = caps.as_deref().is_some_and(caps_is_virtual_smart_plane);
            let xin_id = caps.as_deref().and_then(caps_xin_id);
            let supports_xrgb8888 = plane_supports_xrgb8888(raw, plane_id, gp.count_format_types);
            candidates.push(PlaneCandidate {
                plane_id,
                crtc_id: gp.crtc_id,
                fb_id: gp.fb_id,
                possible_crtcs: gp.possible_crtcs,
                plane_type,
                fb_prop,
                is_virtual_smart_plane,
                xin_id,
                supports_xrgb8888,
            });
            plane_props_list.push((plane_id, props));
        }
        Ok((candidates, plane_props_list))
    }

    fn discover_primary_plane(
        raw: RawFd,
        crtc: u32,
        crtc_idx: usize,
        initial_fb: u32,
    ) -> Result<(u32, u32, Vec<PropEntry>), String> {
        let (candidates, plane_props_list) = discover_planes(raw, crtc_idx)?;
        let Some((plane, fb_prop)) = select_primary_plane(&candidates, crtc, crtc_idx, initial_fb) else {
            return Err(format!("no primary plane with FB_ID for CRTC {crtc} (idx {crtc_idx})"));
        };
        let props = plane_props_list.into_iter().find(|(id, _)| *id == plane).map(|(_, p)| p).unwrap_or_default();
        Ok((plane, fb_prop, props))
    }

    /// Converts a `PropEnum::value` returned by `DRM_IOCTL_MODE_GETPROPERTY` into the value to pass in
    /// `DRM_IOCTL_MODE_ATOMIC`: bitmask properties (`DRM_MODE_PROP_BITMASK = 0x20`, e.g. `rotation`) store bit indices
    /// (`0` for `rotate-0`) and take `1 << bit` (`1`), while ordinary enum properties (`0x08`) take `raw_val` directly.
    pub fn prop_enum_value(flags: u32, raw_val: u64) -> Option<u64> {
        if flags & PROP_BITMASK != 0 {
            1u64.checked_shl(raw_val as u32)
        } else {
            Some(raw_val)
        }
    }

    /// Looks up the numeric value for enum option `want` (e.g. `"posted_start"`) on property `prop_id`.
    /// For `DRM_MODE_PROP_BITMASK` properties (e.g. `"rotation"`), returns `1 << bit_index`.
    fn find_prop_enum(raw: RawFd, prop_id: u32, want: &str) -> Option<u64> {
        let mut gp = GetProperty { prop_id, ..Default::default() };
        if !call(raw, GETPROPERTY, &mut gp) || gp.count_enum_blobs == 0 || gp.count_enum_blobs > 64 {
            return None;
        }
        let mut enums = vec![PropEnum::default(); gp.count_enum_blobs as usize];
        let mut gp2 = GetProperty {
            prop_id,
            enum_blob_ptr: enums.as_mut_ptr() as u64,
            count_enum_blobs: enums.len() as u32,
            ..Default::default()
        };
        if !call(raw, GETPROPERTY, &mut gp2) {
            return None;
        }
        let n = (gp2.count_enum_blobs as usize).min(enums.len());
        let val = enums[..n].iter().find(|e| prop_name(&e.name) == want).map(|e| e.value)?;
        prop_enum_value(gp2.flags, val)
    }

    /// Reads the upper bound (`values[1]`) of a `DRM_MODE_PROP_RANGE` property (e.g. `alpha`: `255` on Qualcomm
    /// `msm_drm`, `65535` on standard DRM).
    fn find_prop_range_max(raw: RawFd, prop_id: u32) -> Option<u64> {
        let mut values = [0u64; 2];
        let mut gp = GetProperty {
            prop_id,
            values_ptr: values.as_mut_ptr() as u64,
            count_values: values.len() as u32,
            ..Default::default()
        };
        if call(raw, GETPROPERTY, &mut gp) && (gp.flags & PROP_RANGE != 0) && gp.count_values == 2 && values[1] > 0 {
            Some(values[1])
        } else {
            None
        }
    }

    fn resolve_plane_props(raw: RawFd, plane: u32, props: &[PropEntry]) -> Result<PlaneProps, String> {
        let label = format!("plane {plane}");
        let zpos = find_prop_opt(props, "zpos").map(|(id, _)| id);
        let alpha = find_prop_opt(props, "alpha").and_then(|(id, _)| find_prop_range_max(raw, id).map(|m| (id, m)));
        let blend_op =
            find_prop_opt(props, "blend_op").and_then(|(id, _)| find_prop_enum(raw, id, "opaque").map(|v| (id, v)));
        let multirect_mode =
            find_prop_opt(props, "multirect_mode").and_then(|(id, _)| find_prop_enum(raw, id, "none").map(|v| (id, v)));
        let rotation =
            find_prop_opt(props, "rotation").and_then(|(id, _)| find_prop_enum(raw, id, "rotate-0").map(|v| (id, v)));
        Ok(PlaneProps {
            plane,
            fb_id: find_prop(props, &label, "FB_ID")?,
            crtc_id: find_prop(props, &label, "CRTC_ID")?,
            src_x: find_prop(props, &label, "SRC_X")?,
            src_y: find_prop(props, &label, "SRC_Y")?,
            src_w: find_prop(props, &label, "SRC_W")?,
            src_h: find_prop(props, &label, "SRC_H")?,
            crtc_x: find_prop(props, &label, "CRTC_X")?,
            crtc_y: find_prop(props, &label, "CRTC_Y")?,
            crtc_w: find_prop(props, &label, "CRTC_W")?,
            crtc_h: find_prop(props, &label, "CRTC_H")?,
            zpos,
            alpha,
            blend_op,
            multirect_mode,
            rotation,
        })
    }

    /// Chooses the best atomic completion mechanism supported by `connector` and `crtc`:
    /// 1. Qualcomm `msm_drm` CRTC `output_fence` (`0x600`, pipelined `max_inflight = 2`, signals at `ctl_done_irq`);
    /// 2. Qualcomm `msm_drm` connector `RETIRE_FENCE` (`0x600`, pipelined `max_inflight = 2`);
    /// 3. Standard DRM CRTC `OUT_FENCE_PTR` (`ATOMIC_NONBLOCK`, `max_inflight = 1`);
    /// 4. Fallback CRTC `ACTIVE` with `ATOMIC_NONBLOCK | PAGE_FLIP_EVENT` (`max_inflight = 1`).
    pub fn pick_atomic_fence(
        connector: u32,
        conn_props: &[PropEntry],
        crtc: u32,
        crtc_props: &[PropEntry],
        crtc_active: u32,
    ) -> AtomicFenceKind {
        if let Some(&(prop, _, _)) = crtc_props.iter().find(|(_, _, name)| name == "output_fence") {
            return AtomicFenceKind::CrtcSdeOutputFence { crtc, prop };
        }
        if let Some(&(prop, _, _)) = conn_props.iter().find(|(_, _, name)| name == "RETIRE_FENCE") {
            return AtomicFenceKind::ConnRetireFence { connector, prop };
        }
        if let Some(&(prop, _, _)) = crtc_props.iter().find(|(_, _, name)| name == "OUT_FENCE_PTR") {
            return AtomicFenceKind::CrtcOutFence { crtc, prop };
        }
        AtomicFenceKind::PageFlipEvent { crtc, active_prop: crtc_active }
    }

    fn test_modeset_arrays(raw: RawFd, arrays: &mut ModesetArrays) -> bool {
        let mut req = Atomic {
            flags: ATOMIC_TEST_ONLY | ATOMIC_ALLOW_MODESET,
            count_objs: arrays.objs.len() as u32,
            objs_ptr: arrays.objs.as_mut_ptr() as u64,
            count_props_ptr: arrays.count_props.as_mut_ptr() as u64,
            props_ptr: arrays.props.as_mut_ptr() as u64,
            prop_values_ptr: arrays.values.as_mut_ptr() as u64,
            reserved: 0,
            user_data: 0,
        };
        call(raw, ATOMIC, &mut req)
    }

    /// Enables `UNIVERSAL_PLANES` + `ATOMIC` and resolves all connector, CRTC, and plane properties needed for an
    /// initial `DRM_MODE_ATOMIC_ALLOW_MODESET` commit (normalizing Qualcomm `frame_trigger_mode` to One UI's native
    /// `default (0)` so `prepare_for_kickoff` always waits for prior `PP_DONE` before firing `CTL_START`) and
    /// subsequent non-blocking `Present::Atomic` flips.
    ///
    /// On Qualcomm `msm_drm` displays advertising `has_src_split=1` with even width `>= 1024` (e.g. S24 Ultra
    /// `1440x3120`, `2-LM` `720+720`), also probes an independent physical SSPP partner plane (skipping SmartDMA
    /// virtual slaves) and validates the dual-SSPP split modeset with `ATOMIC_TEST_ONLY | ATOMIC_ALLOW_MODESET`.
    /// Returns `(props, primary_plane_props, split_note)` where `split_note` is `Some(reason)` only when a
    /// `has_src_split=1` wide CRTC tried dual-SSPP and fell back to single plane (for a one-line diagnostic log).
    pub fn probe_atomic_modeset(
        raw: RawFd,
        connector: u32,
        crtc: u32,
        crtc_idx: usize,
        mode: &ModeInfo,
        initial_fb: u32,
        src: (u32, u32),
    ) -> Result<(AtomicModesetProps, PlaneProps, Option<String>), String> {
        enable_atomic_caps(raw)?;
        let conn_label = format!("connector {connector}");
        let crtc_label = format!("CRTC {crtc}");
        let conn_props = object_props(raw, connector, OBJECT_CONNECTOR);
        let conn_crtc_id = find_prop(&conn_props, &conn_label, "CRTC_ID")?;
        let conn_frame_trigger = conn_props
            .iter()
            .find(|(_, _, name)| name == "frame_trigger_mode")
            .and_then(|&(id, cur, _)| find_prop_enum(raw, id, "default").map(|val| (id, cur, val)));
        let crtc_props = object_props(raw, crtc, OBJECT_CRTC);
        let crtc_active = find_prop(&crtc_props, &crtc_label, "ACTIVE")?;
        let crtc_mode_id = find_prop(&crtc_props, &crtc_label, "MODE_ID")?;
        let crtc_has_src_split = find_prop_opt(&crtc_props, "capabilities")
            .and_then(|(_, blob)| read_prop_blob(raw, blob as u32))
            .is_some_and(|s| caps_has_src_split(&s));
        let fence = pick_atomic_fence(connector, &conn_props, crtc, &crtc_props, crtc_active);

        let (candidates, plane_props_list) = discover_planes(raw, crtc_idx)?;
        let Some((primary_id, primary_fb_prop)) = select_primary_plane(&candidates, crtc, crtc_idx, 0) else {
            return Err(format!("no primary plane with FB_ID for CRTC {crtc} (idx {crtc_idx})"));
        };
        let primary_xin = candidates.iter().find(|c| c.plane_id == primary_id).and_then(|c| c.xin_id);
        let primary_raw_props =
            plane_props_list.iter().find(|(id, _)| *id == primary_id).map(|(_, p)| p.as_slice()).unwrap_or(&[]);
        let primary = resolve_plane_props(raw, primary_id, primary_raw_props)?;

        let mut base = AtomicModesetProps {
            conn_crtc_id,
            conn_frame_trigger,
            crtc_active,
            crtc_mode_id,
            target: AtomicTarget { plane: primary_id, fb_prop: primary_fb_prop, split_plane: None, fence },
            left: primary,
            right: None,
            split_zpos: None,
        };

        // On Qualcomm 2-LM panels (`has_src_split=1`, width >= 1024 and even), pair `primary` with a second physical
        // SSPP plane so each SSPP only fetches half the width (720 px on S24 Ultra -> ~4.4 ms @ 514 MHz instead of
        // 8.64 ms > 8.32 ms TE). Validated up front with `ATOMIC_TEST_ONLY | ATOMIC_ALLOW_MODESET`.
        let (w, h) = (mode.hdisplay as u32, mode.vdisplay as u32);
        let mut split_note: Option<String> = None;
        if crtc_has_src_split && w >= 1024 && w % 2 == 0 && initial_fb != 0 {
            let partners = select_split_partners(&candidates, primary_id, primary_xin, crtc, crtc_idx);
            let n_partners = partners.len();
            if partners.is_empty() {
                split_note = Some(format!(
                    "has_src_split=1 but 0 physical partner planes among {} compatible planes",
                    candidates.len()
                ));
            } else {
                let mut blob = CreateBlob {
                    data: mode as *const ModeInfo as u64,
                    length: std::mem::size_of::<ModeInfo>() as u32,
                    blob_id: 0,
                };
                if call(raw, CREATEPROPBLOB, &mut blob) && blob.blob_id != 0 {
                    let mut last_err: Option<std::io::Error> = None;
                    'search: for partner_id in partners {
                        let Some((_, partner_raw)) = plane_props_list.iter().find(|(id, _)| *id == partner_id) else {
                            continue;
                        };
                        let Ok(partner) = resolve_plane_props(raw, partner_id, partner_raw) else { continue };
                        // Order lower plane_id on Left and higher on Right for Qualcomm `src_split` pipe order; also
                        // try `(primary Left, partner Right)` with distinct zpos `(0, 1)` if same-stage is rejected.
                        let (lo, hi) =
                            if primary.plane < partner.plane { (primary, partner) } else { (partner, primary) };
                        let tries = [(lo, hi, (0u64, 0u64)), (primary, partner, (0u64, 1u64)), (lo, hi, (0u64, 1u64))];
                        for (left_p, right_p, zpos) in tries {
                            let mut cand = base;
                            cand.left = left_p;
                            cand.right = Some(right_p);
                            cand.split_zpos = Some(zpos);
                            cand.target.plane = left_p.plane;
                            cand.target.fb_prop = left_p.fb_id;
                            cand.target.split_plane = Some((right_p.plane, right_p.fb_id));
                            let mut arrays =
                                build_modeset_arrays(connector, crtc, &cand, blob.blob_id, initial_fb, w, h, src);
                            if test_modeset_arrays(raw, &mut arrays) {
                                base = cand;
                                break 'search;
                            }
                            last_err = Some(std::io::Error::last_os_error());
                        }
                    }
                    let mut destroy = DestroyBlob { blob_id: blob.blob_id };
                    let _ = call(raw, DESTROYPROPBLOB, &mut destroy);
                    if base.right.is_none() {
                        let err_s = last_err.map_or_else(|| "none".into(), |e| e.to_string());
                        split_note = Some(format!(
                            "tested {n_partners} physical partner plane(s) with ATOMIC_TEST_ONLY; last err: {err_s}"
                        ));
                    }
                } else {
                    split_note = Some(format!("CREATEPROPBLOB failed: {}", std::io::Error::last_os_error()));
                }
            }
        }
        Ok((base, primary, split_note))
    }

    /// Performs a synchronous `DRM_IOCTL_MODE_ATOMIC | DRM_MODE_ATOMIC_ALLOW_MODESET` commit binding `connector`
    /// and `p.left` (plus `p.right` when dual-SSPP `LM_SPLIT` is active) to `crtc` with a `MODE_ID` property blob for
    /// `mode`, destroying the user blob immediately afterwards (kernel retains its own refcount while attached).
    pub fn atomic_modeset(
        raw: RawFd,
        connector: u32,
        crtc: u32,
        p: &AtomicModesetProps,
        mode: &ModeInfo,
        fb: u32,
        src: (u32, u32),
    ) -> Result<(), String> {
        let mut blob = CreateBlob {
            data: mode as *const ModeInfo as u64,
            length: std::mem::size_of::<ModeInfo>() as u32,
            blob_id: 0,
        };
        if !call(raw, CREATEPROPBLOB, &mut blob) || blob.blob_id == 0 {
            return Err(format!("CREATEPROPBLOB('{}'): {}", mode_name(mode), std::io::Error::last_os_error()));
        }
        let mut arrays =
            build_modeset_arrays(connector, crtc, p, blob.blob_id, fb, mode.hdisplay as u32, mode.vdisplay as u32, src);
        let mut req = Atomic {
            flags: ATOMIC_ALLOW_MODESET,
            count_objs: arrays.objs.len() as u32,
            objs_ptr: arrays.objs.as_mut_ptr() as u64,
            count_props_ptr: arrays.count_props.as_mut_ptr() as u64,
            props_ptr: arrays.props.as_mut_ptr() as u64,
            prop_values_ptr: arrays.values.as_mut_ptr() as u64,
            reserved: 0,
            user_data: 0,
        };
        let ok = call(raw, ATOMIC, &mut req);
        let err = (!ok).then(std::io::Error::last_os_error);
        let mut destroy = DestroyBlob { blob_id: blob.blob_id };
        let _ = call(raw, DESTROYPROPBLOB, &mut destroy);
        if let Some(e) = err {
            return Err(format!("ATOMIC(ALLOW_MODESET, '{}'): {e}", mode_name(mode)));
        }
        Ok(())
    }

    /// Sanity-checks a no-op `ATOMIC_TEST_ONLY` commit on `target.plane` (and `target.split_plane`, if any) with
    /// `FB_ID = fb`. Does not pass a fence pointer since `TEST_ONLY` must not allocate sync_file descriptors.
    pub fn test_atomic_flip(raw: RawFd, target: AtomicTarget, fb: u32) -> Result<(), String> {
        let (count, mut objs, mut counts, mut props, mut vals) = match target.split_plane {
            Some((r_plane, r_fb_prop)) => {
                (2u32, [target.plane, r_plane], [1u32, 1u32], [target.fb_prop, r_fb_prop], [fb as u64, fb as u64])
            }
            None => (1u32, [target.plane, 0], [1u32, 0], [target.fb_prop, 0], [fb as u64, 0]),
        };
        let mut test = Atomic {
            flags: ATOMIC_TEST_ONLY,
            count_objs: count,
            objs_ptr: objs.as_mut_ptr() as u64,
            count_props_ptr: counts.as_mut_ptr() as u64,
            props_ptr: props.as_mut_ptr() as u64,
            prop_values_ptr: vals.as_mut_ptr() as u64,
            reserved: 0,
            user_data: 0,
        };
        if !call(raw, ATOMIC, &mut test) {
            return Err(format!("ATOMIC(TEST_ONLY) plane {}: {}", target.plane, std::io::Error::last_os_error()));
        }
        Ok(())
    }

    #[repr(C)]
    struct PrimeHandle {
        handle: u32,
        flags: u32,
        fd: i32,
    }

    pub(super) fn export_buffer(raw: RawFd, handle: u32) -> std::io::Result<OwnedFd> {
        let mut prime = PrimeHandle { handle, flags: (libc::O_CLOEXEC | libc::O_RDWR) as u32, fd: -1 };
        if !call(raw, PRIME_HANDLE_TO_FD, &mut prime) {
            return Err(std::io::Error::last_os_error());
        }
        if prime.fd < 0 {
            return Err(std::io::Error::other("DRM returned no DMA-BUF fd"));
        }
        // SAFETY: PRIME_HANDLE_TO_FD returned a new DMA-BUF descriptor.
        Ok(unsafe { OwnedFd::from_raw_fd(prime.fd) })
    }

    /// Enables `UNIVERSAL_PLANES` + `ATOMIC`, locates the active primary plane and completion fence after a legacy
    /// `SETCRTC`, and verifies a no-op `ATOMIC_TEST_ONLY` commit succeeds.
    pub fn probe_atomic(
        raw: RawFd,
        connector: u32,
        crtc: u32,
        crtc_idx: usize,
        initial_fb: u32,
    ) -> Result<AtomicTarget, String> {
        enable_atomic_caps(raw)?;
        let conn_props = object_props(raw, connector, OBJECT_CONNECTOR);
        let crtc_props = object_props(raw, crtc, OBJECT_CRTC);
        let crtc_active = find_prop(&crtc_props, &format!("CRTC {crtc}"), "ACTIVE")?;
        let fence = pick_atomic_fence(connector, &conn_props, crtc, &crtc_props, crtc_active);
        let (plane, fb_prop, _) = discover_primary_plane(raw, crtc, crtc_idx, initial_fb)?;
        let target = AtomicTarget { plane, fb_prop, split_plane: None, fence };
        test_atomic_flip(raw, target, initial_fb)?;
        Ok(target)
    }

    // Linux sync_file UAPI. POLLIN includes fences which completed with an
    // error, so only a successful status proves this scanout completed.
    #[repr(C)]
    #[derive(Default)]
    struct SyncFileInfo {
        name: [u8; 32],
        status: i32,
        flags: u32,
        num_fences: u32,
        pad: u32,
        fences_ptr: u64,
    }

    const SYNC_FILE_INFO: u32 = xh_core::ioctl::iowr(b'>', 4, std::mem::size_of::<SyncFileInfo>());
    const _: () = assert!(SYNC_FILE_INFO == 0xc038_3e04);

    pub fn fence_completed(fd: RawFd) -> bool {
        fence_completed_by(|| {
            // Zero num_fences asks only for summary status (no fence array copy).
            let mut info = SyncFileInfo::default();
            if call(fd, SYNC_FILE_INFO, &mut info) {
                Ok(info.status)
            } else {
                Err(std::io::Error::last_os_error())
            }
        })
    }

    pub(super) fn fence_completed_by(mut query: impl FnMut() -> std::io::Result<i32>) -> bool {
        loop {
            match query() {
                Ok(status) => return status == 1,
                Err(err) if err.raw_os_error() == Some(libc::EINTR) => continue,
                Err(_) => return false,
            }
        }
    }

    /// Submits a non-blocking fence-tracked atomic flip (`RETIRE_FENCE` with `ATOMIC_ALLOW_MODESET | ATOMIC_NONBLOCK`
    /// = `0x600` on Qualcomm `msm_drm`, matching `libsdedrm.so`, or `OUT_FENCE_PTR` with `ATOMIC_NONBLOCK`).
    /// Returns the kernel-created `sync_file` as an `OwnedFd`.
    pub fn atomic_flip_fence(raw: RawFd, target: AtomicTarget, fb: u32) -> Result<Option<OwnedFd>, std::io::Error> {
        // 8-byte stack slot initialized to -1: safe whether the kernel writes 32-bit `int` or 64-bit `s64`.
        let mut fence_slot: i64 = -1;
        let mut arrays = build_flip_arrays(target, fb, (&mut fence_slot as *mut i64) as u64);
        let flags = match target.fence {
            AtomicFenceKind::CrtcSdeOutputFence { .. } | AtomicFenceKind::ConnRetireFence { .. } => {
                ATOMIC_ALLOW_MODESET | ATOMIC_NONBLOCK
            }
            AtomicFenceKind::CrtcOutFence { .. } => ATOMIC_NONBLOCK,
            AtomicFenceKind::PageFlipEvent { .. } => {
                return Err(std::io::Error::new(std::io::ErrorKind::InvalidInput, "not a fence target"));
            }
        };
        let mut req = Atomic {
            flags,
            count_objs: arrays.len as u32,
            objs_ptr: arrays.objs.as_mut_ptr() as u64,
            count_props_ptr: arrays.count_props.as_mut_ptr() as u64,
            props_ptr: arrays.props.as_mut_ptr() as u64,
            prop_values_ptr: arrays.values.as_mut_ptr() as u64,
            reserved: 0,
            user_data: 0,
        };
        if !call(raw, ATOMIC, &mut req) {
            return Err(std::io::Error::last_os_error());
        }
        let fd = fence_slot as i32;
        if fd < 0 {
            // The ioctl accepted the commit despite omitting its completion fence.
            return Ok(None);
        }
        // SAFETY: `fd` is a newly created sync_file descriptor returned by `DRM_IOCTL_MODE_ATOMIC`.
        Ok(Some(unsafe { OwnedFd::from_raw_fd(fd) }))
    }

    /// Submits a non-blocking `ATOMIC_NONBLOCK | PAGE_FLIP_EVENT` flip (fallback on drivers without `RETIRE_FENCE` or
    /// `OUT_FENCE_PTR`).
    pub fn atomic_flip_event(raw: RawFd, target: AtomicTarget, fb: u32, seq: u64) -> Result<(), std::io::Error> {
        let mut arrays = build_flip_arrays(target, fb, 0);
        let mut req = Atomic {
            flags: ATOMIC_NONBLOCK | PAGE_FLIP_EVENT,
            count_objs: arrays.len as u32,
            objs_ptr: arrays.objs.as_mut_ptr() as u64,
            count_props_ptr: arrays.count_props.as_mut_ptr() as u64,
            props_ptr: arrays.props.as_mut_ptr() as u64,
            prop_values_ptr: arrays.values.as_mut_ptr() as u64,
            reserved: 0,
            user_data: seq,
        };
        if !call(raw, ATOMIC, &mut req) {
            return Err(std::io::Error::last_os_error());
        }
        Ok(())
    }

    /// NUL-terminated property name from `GetProperty::name`.
    pub fn prop_name(raw: &[u8; 32]) -> &str {
        let len = raw.iter().position(|&b| b == 0).unwrap_or(raw.len());
        std::str::from_utf8(&raw[..len]).unwrap_or("")
    }

    /// `struct drm_mode_property_enum` from the DRM UAPI.
    #[repr(C)]
    #[derive(Clone, Copy, Default)]
    pub(super) struct PropertyEnum {
        pub value: u64,
        pub name: [u8; 32],
    }

    /// A connector `lp` enum with distinct, driver-advertised ON and LP1 choices. Merely finding it does
    /// not establish OLED hardware, the guest's doze ABI, or that the panel can present frames in LP1.
    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    pub(super) struct SdePanelPower {
        property: u32,
        on: u64,
        lp1: u64,
    }

    impl SdePanelPower {
        pub fn discover(property: u32, flags: u32, values: &[PropertyEnum]) -> Option<Self> {
            if property == 0 || flags & PROP_ENUM == 0 || flags & PROP_IMMUTABLE != 0 {
                return None;
            }
            let named = |name| {
                let mut matches = values.iter().filter(|entry| prop_name(&entry.name) == name);
                let first = matches.next()?;
                (matches.next().is_none() && values.iter().filter(|entry| entry.value == first.value).count() == 1)
                    .then_some(first.value)
            };
            Some(Self { property, on: named("ON")?, lp1: named("LP1")? })
        }

        pub fn on(self) -> u64 {
            self.on
        }

        pub fn lp1(self) -> u64 {
            self.lp1
        }

        /// Check without committing first. No commit is made after an unsupported test, and a failed
        /// real commit is reported, not treated as a completed power transition.
        pub fn transition(self, current: u64, target: u64, mut atomic: impl FnMut(u32, u64, u32) -> bool) -> bool {
            if target != self.on && target != self.lp1 {
                return false;
            }
            current == target
                || (atomic(self.property, target, ATOMIC_ALLOW_MODESET | ATOMIC_TEST_ONLY)
                    && atomic(self.property, target, ATOMIC_ALLOW_MODESET))
        }
    }

    fn sde_panel_power(raw: RawFd, prop_id: u32, flags: u32, count: u32) -> Option<SdePanelPower> {
        // Reject bad counts and an unexpectedly different enum between the count and fill ioctls.
        if !(2..=16).contains(&count) || flags & PROP_ENUM == 0 || flags & PROP_IMMUTABLE != 0 {
            return None;
        }
        let mut enums = [PropertyEnum::default(); 16];
        let mut p = GetProperty {
            prop_id,
            enum_blob_ptr: enums.as_mut_ptr() as u64,
            count_enum_blobs: count,
            ..Default::default()
        };
        if !call(raw, GETPROPERTY, &mut p) || p.count_enum_blobs != count || prop_name(&p.name) != "lp" {
            return None;
        }
        SdePanelPower::discover(prop_id, p.flags, &enums[..count as usize])
    }

    fn atomic_connector_power(raw: RawFd, connector_id: u32, property: u32, value: u64, flags: u32) -> bool {
        let count = 1u32;
        let mut req = Atomic {
            flags,
            count_objs: 1,
            objs_ptr: &connector_id as *const u32 as u64,
            count_props_ptr: &count as *const u32 as u64,
            props_ptr: &property as *const u32 as u64,
            prop_values_ptr: &value as *const u64 as u64,
            reserved: 0,
            user_data: 0,
        };
        call(raw, ATOMIC, &mut req)
    }

    /// Desired value to ensure a Treble DRM connector is powered on and unblanked, or `None` if already ok/unrelated:
    /// - `"DPMS"`: `0` (`DRM_MODE_DPMS_ON`) whenever non-zero (`STANDBY`/`SUSPEND`/`OFF`)
    /// - `"lp"`: `0` (`SDE_MODE_DPMS_ON`) on Qualcomm SDE (`msm-4.14`+) whenever non-zero (`LP1`/`LP2`/`OFF`)
    /// - `"bl_scale"` / `"sv_bl_scale"`: range max whenever zeroed on Qualcomm SDE
    pub fn connector_power_fix(name: &str, value: u64, flags: u32, range_max: Option<u64>) -> Option<u64> {
        match name {
            "DPMS" | "lp" if value != 0 => Some(0),
            "bl_scale" | "sv_bl_scale" if value == 0 && (flags & PROP_RANGE != 0) => range_max.filter(|&m| m > 0),
            _ => None,
        }
    }

    /// Reads connector power properties via `OBJ_GETPROPERTIES` (never triggers `fill_modes`) and forces any off/LP
    /// power mode back to ON (`0`), returning concise `"name=val"` / `"name old->new (ok|err)"` notes for the log.
    /// `include_dpms` is false before `SETCRTC` (legacy DPMS is a no-op without a bound CRTC) and true after.
    pub fn ensure_connector_on(raw: RawFd, connector_id: u32, include_dpms: bool) -> Vec<String> {
        let mut prop_ids = vec![0u32; 64];
        let mut prop_vals = vec![0u64; 64];
        let mut obj = ObjGetProperties {
            props_ptr: prop_ids.as_mut_ptr() as u64,
            prop_values_ptr: prop_vals.as_mut_ptr() as u64,
            count_props: prop_ids.len() as u32,
            obj_id: connector_id,
            obj_type: OBJECT_CONNECTOR,
        };
        if !call(raw, OBJ_GETPROPERTIES, &mut obj) {
            return Vec::new();
        }
        let n = obj.count_props as usize;
        if n > prop_ids.len() && n <= 256 {
            prop_ids.resize(n, 0);
            prop_vals.resize(n, 0);
            obj.props_ptr = prop_ids.as_mut_ptr() as u64;
            obj.prop_values_ptr = prop_vals.as_mut_ptr() as u64;
            obj.count_props = n as u32;
            if !call(raw, OBJ_GETPROPERTIES, &mut obj) {
                return Vec::new();
            }
        }
        let count = (obj.count_props as usize).min(prop_ids.len());
        let mut notes = Vec::new();
        for i in 0..count {
            let mut values = [0u64; 2];
            let mut gp = GetProperty {
                values_ptr: values.as_mut_ptr() as u64,
                prop_id: prop_ids[i],
                count_values: values.len() as u32,
                ..Default::default()
            };
            if !call(raw, GETPROPERTY, &mut gp) {
                continue;
            }
            let name = prop_name(&gp.name);
            if !matches!(name, "DPMS" | "lp" | "bl_scale" | "sv_bl_scale") {
                continue;
            }
            let cur = prop_vals[i];
            let range_max = (gp.flags & PROP_RANGE != 0 && gp.count_values == 2).then_some(values[1]);
            let sde = (name == "lp").then(|| sde_panel_power(raw, gp.prop_id, gp.flags, gp.count_enum_blobs)).flatten();
            let want = if let Some(sde) = sde {
                notes.push(format!("lp enum ON={} LP1={}", sde.on(), sde.lp1()));
                (cur != sde.on()).then_some(sde.on())
            } else if !include_dpms && name == "DPMS" {
                None
            } else {
                connector_power_fix(name, cur, gp.flags, range_max)
            };
            if let Some(target) = want {
                // Wake an explicitly identified LP1 state on a bound connector. Before SETCRTC,
                // for other states, or if atomic is rejected, retain the legacy ON recovery.
                if include_dpms
                    && sde.is_some_and(|mode| {
                        cur == mode.lp1()
                            && mode.transition(cur, target, |property, value, flags| {
                                atomic_connector_power(raw, connector_id, property, value, flags)
                            })
                    })
                {
                    notes.push(format!("{name} {cur}->{target} (atomic ok)"));
                    continue;
                }
                let mut set = ConnectorSetProperty { value: target, prop_id: prop_ids[i], connector_id };
                if call(raw, SETPROPERTY, &mut set) {
                    notes.push(format!("{name} {cur}->{target} (ok)"));
                } else {
                    notes.push(format!("{name} {cur}->{target} ({})", std::io::Error::last_os_error()));
                }
            } else {
                notes.push(format!("{name}={cur}"));
            }
        }
        notes
    }

    /// The ioctl, true when it worked.
    pub fn call<T>(fd: RawFd, request: u32, arg: *mut T) -> bool {
        // SAFETY: each caller passes the structure its request encodes, and the arrays its pointers name.
        unsafe { ioctl(fd, request, arg) }.is_ok()
    }

    pub fn open_path(path: &str) -> Option<std::os::fd::OwnedFd> {
        let cpath = std::ffi::CString::new(path).ok()?;
        // SAFETY: cpath is a NUL-terminated path.
        let fd = unsafe { libc::open(cpath.as_ptr(), libc::O_RDWR | libc::O_CLOEXEC) };
        // SAFETY: a new descriptor of ours.
        (fd >= 0).then(|| unsafe { std::os::fd::FromRawFd::from_raw_fd(fd) })
    }

    pub fn open() -> Option<std::os::fd::OwnedFd> {
        open_path("/dev/dri/card0")
    }

    /// Opens the KMS display card: `/dev/dri/card0` on the Samsung default (unchanged); in Treble mode probes
    /// `/dev/dri/card0..card7` for a card with a connected built-in panel connector (`DSI`, `eDP`, `LVDS`, `DPI`),
    /// falling back to `/dev/dri/card0`.
    pub fn open_for_backend(treble: bool) -> Option<(std::os::fd::OwnedFd, String)> {
        if !treble {
            return open().map(|fd| (fd, "/dev/dri/card0".to_owned()));
        }
        if let Some(info) = onebridges::hw::treble::discover_drm_card("") {
            if let Some(fd) = open_path(&info.card_path) {
                return Some((fd, info.card_path));
            }
        }
        for idx in 0..8u32 {
            let path = format!("/dev/dri/card{idx}");
            let Some(fd) = open_path(&path) else { continue };
            let raw = fd.as_raw_fd();
            let mut connectors = [0u32; 16];
            let mut res = CardRes {
                connector_id_ptr: connectors.as_mut_ptr() as u64,
                count_connectors: 16,
                ..Default::default()
            };
            if !call(raw, GETRESOURCES, &mut res) || res.count_connectors == 0 {
                continue;
            }
            for &id in connectors.iter().take(res.count_connectors.min(16) as usize) {
                let mut conn = Connector { connector_id: id, ..Default::default() };
                if call(raw, GETCONNECTOR, &mut conn)
                    && conn.connection == 1
                    && crate::config::panel_connector(conn.connector_type)
                {
                    return Some((fd, path));
                }
            }
        }
        open().map(|fd| (fd, "/dev/dri/card0".to_owned()))
    }
}

/// The panel's largest mode, without taking the display: the modes of the connected built-in panel's connector are
/// read (no DRM master is needed for that, and nothing is set). Only a fallback in a session: this list need not hold
/// the mode surfaceflinger runs (the helper's report does), and the Virtual connectors have to be skipped.
fn panel_native(treble: bool) -> Option<PanelMode> {
    let (fd, _) = kms::open_for_backend(treble)?;
    let raw = fd.as_raw_fd();
    let mut connectors = [0u32; 16];
    let mut res =
        kms::CardRes { connector_id_ptr: connectors.as_mut_ptr() as u64, count_connectors: 16, ..Default::default() };
    if !kms::call(raw, kms::GETRESOURCES, &mut res) {
        return None;
    }
    let mut modes = vec![kms::ModeInfo::default(); 256]; // the kernel copies none of them if they do not all fit
    for &id in connectors.iter().take(res.count_connectors.min(16) as usize) {
        let mut conn = kms::Connector {
            connector_id: id,
            modes_ptr: modes.as_mut_ptr() as u64,
            count_modes: 256,
            ..Default::default()
        };
        if !kms::call(raw, kms::GETCONNECTOR, &mut conn)
            || conn.connection != 1
            || !config::panel_connector(conn.connector_type)
            || conn.count_modes > 256
        {
            continue;
        }
        let list: Vec<PanelMode> = modes[..conn.count_modes as usize]
            .iter()
            .map(|m| PanelMode { width: m.hdisplay as u32, height: m.vdisplay as u32, hz: kms::mode_hz(m) })
            .collect();
        if let Some(n) = config::panel_native(&list) {
            return Some(n);
        }
    }
    None
}

/// Samsung LTPO panel VRR / LFD integration (`/sys/class/lcd/panel/{vrr,vrr_lfd}`).
///
/// On Samsung Galaxy S24 Ultra (`display=drm` in `1440x3120x120xcmdHS` command mode), the DDIC runs hardware LTPO LFD
/// (`1.0hz ~ 120.0hz`) automatically whenever the host stops submitting frames while iOS runs fixed 120 Hz
/// (`sheng-vsync-fixed=1`, instant ~8 ms touch-to-frame response). On DRM init this reads and logs `vrr` and `vrr_lfd`
/// (silent no-op on non-Samsung devices). In `auto` mode (`ONEIOS_DISPLAY_VRR=auto`, the default; `off` disables
/// writes), if `client=disp` in `vrr_lfd` was left stuck capped by One UI (`fix`, `min_div`, or `max_div` non-zero),
/// it clears that cap so DDIC hardware LFD scales 1..120 Hz freely and restores the exact prior state on exit.
/// Strictly read-only on unknown formats or non-Samsung panels; never touches `/sys/power`.
mod panel_vrr {
    use std::path::{Path, PathBuf};
    use xh_core::{loge, logi};

    use crate::config::Config;

    const DEFAULT_DIR: &str = "/sys/class/lcd/panel";

    #[derive(Clone, Debug, PartialEq, Eq)]
    pub(super) struct LfdClient {
        pub scope: String,
        pub fix: u32,
        pub min_div: u32,
        pub max_div: u32,
    }

    pub(super) struct PanelVrr {
        lfd_path: PathBuf,
        restore: Option<String>,
    }

    /// Whether host-side Samsung LTPO LFD uncap is enabled (`ONEIOS_DISPLAY_VRR=auto|off`, default `auto`; also
    /// respects `display-vrr=off` or `oneios-display-vrr=0` in `boot-args`).
    pub(super) fn vrr_auto(c: &Config) -> bool {
        if let Ok(val) = std::env::var("ONEIOS_DISPLAY_VRR") {
            match val.trim().to_ascii_lowercase().as_str() {
                "off" | "0" | "false" | "no" => return false,
                "auto" | "1" | "true" | "yes" => return true,
                _ => {}
            }
        }
        for w in c.boot_args.split_whitespace() {
            if w == "display-vrr=off" || w == "oneios-display-vrr=0" {
                return false;
            }
            if w == "display-vrr=auto" || w == "oneios-display-vrr=1" {
                return true;
            }
        }
        true
    }

    /// Parses `/sys/class/lcd/panel/vrr` (e.g. `"120 1"` -> `(120, 1)`).
    pub(super) fn parse_vrr(text: &str) -> Option<(u32, u32)> {
        let mut it = text.split_whitespace();
        let hz = it.next()?.parse::<u32>().ok()?;
        let mode = it.next().and_then(|s| s.parse::<u32>().ok()).unwrap_or(0);
        (hz > 0).then_some((hz, mode))
    }

    /// Reads the panel's current VRR refresh rate in Hz from `/sys/class/lcd/panel/vrr`, or `None` on non-Samsung
    /// panels / unreadable sysfs.
    pub(super) fn read_vrr_hz() -> Option<u32> {
        read_vrr_hz_at(Path::new(DEFAULT_DIR))
    }

    pub(super) fn read_vrr_hz_at(dir: &Path) -> Option<u32> {
        let raw = std::fs::read_to_string(dir.join("vrr")).ok()?;
        parse_vrr(&raw).map(|(hz, _)| hz)
    }

    /// Whether `current_vrr_hz` (from `/sys/class/lcd/panel/vrr`) is strictly below `target_hz`, indicating the panel
    /// DDIC stayed at a lower VRR rate after an initial modeset and needs an alternate-rate bounce commit.
    pub(super) fn needs_modeset_bounce(current_vrr_hz: Option<u32>, target_hz: u32) -> bool {
        matches!(current_vrr_hz, Some(hz) if hz > 0 && target_hz > 0 && hz < target_hz)
    }

    /// Extracts the summary line (e.g. `scope=normal: LFD freq: 1.0hz ~ 120.0hz, div: 240 ~ 2`) from `vrr_lfd`.
    pub(super) fn parse_lfd_summary(text: &str) -> Option<String> {
        let line = text
            .lines()
            .map(str::trim)
            .find(|l| l.contains("LFD freq:"))
            .or_else(|| text.lines().map(str::trim).find(|l| l.starts_with("scope=normal")))
            .or_else(|| text.lines().map(str::trim).find(|l| !l.is_empty()))?;
        Some(line.to_owned())
    }

    /// Parses the `client=disp` row in Samsung `mcd_panel` `vrr_lfd` output, if present and well-formed.
    pub(super) fn parse_lfd_disp_client(text: &str) -> Option<LfdClient> {
        for raw in text.lines() {
            let line = raw.trim();
            if line.is_empty() {
                continue;
            }
            let tokens: Vec<&str> =
                line.split(|c: char| c.is_whitespace() || c == ',' || c == ':').filter(|t| !t.is_empty()).collect();
            let is_disp = tokens.contains(&"client=disp") || tokens.first() == Some(&"disp");
            if !is_disp {
                continue;
            }
            let mut scope = "normal";
            let mut fix = None;
            let mut min_div = None;
            let mut max_div = None;
            for tok in tokens {
                if let Some((k, v)) = tok.split_once('=') {
                    match k {
                        "scope" if v == "normal" || v == "all" => scope = v,
                        "fix" => fix = v.parse::<u32>().ok(),
                        "min_div" => min_div = v.parse::<u32>().ok(),
                        "max_div" => max_div = v.parse::<u32>().ok(),
                        _ => {}
                    }
                }
            }
            if let (Some(fix), Some(min_div), Some(max_div)) = (fix, min_div, max_div) {
                return Some(LfdClient { scope: scope.to_owned(), fix, min_div, max_div });
            }
        }
        None
    }

    impl PanelVrr {
        pub(super) fn init(auto: bool) -> Option<PanelVrr> {
            Self::init_at(Path::new(DEFAULT_DIR), auto)
        }

        pub(super) fn init_at(dir: &Path, auto: bool) -> Option<PanelVrr> {
            let vrr_raw = std::fs::read_to_string(dir.join("vrr")).ok();
            let lfd_path = dir.join("vrr_lfd");
            let lfd_raw = std::fs::read_to_string(&lfd_path).ok();
            if vrr_raw.is_none() && lfd_raw.is_none() {
                return None; // non-Samsung panel: silent no-op
            }
            let vrr_desc = match vrr_raw.as_deref().and_then(parse_vrr) {
                Some((hz, mode)) => format!("{} Hz (mode {})", hz, mode),
                None => vrr_raw.as_deref().map_or_else(|| "none".into(), |s| s.trim().to_owned()),
            };
            let lfd_desc = lfd_raw.as_deref().and_then(parse_lfd_summary).unwrap_or_else(|| "none".into());
            let mode_str = if auto { "auto" } else { "off" };
            let mut restore = None;
            if auto {
                if let Some(disp) = lfd_raw.as_deref().and_then(parse_lfd_disp_client) {
                    if disp.fix != 0 || disp.min_div != 0 || disp.max_div != 0 {
                        let unlock = format!("client=disp scope={} fix=0 min_div=0 max_div=0\n", disp.scope);
                        let orig = format!(
                            "client=disp scope={} fix={} min_div={} max_div={}\n",
                            disp.scope, disp.fix, disp.min_div, disp.max_div
                        );
                        match std::fs::write(&lfd_path, unlock.as_bytes()) {
                            Ok(()) => {
                                logi!(
                                    "display: panel VRR: {}; {}; display-vrr=auto (cleared client=disp cap fix={} min_div={} max_div={}; will restore on exit)",
                                    vrr_desc,
                                    lfd_desc,
                                    disp.fix,
                                    disp.min_div,
                                    disp.max_div
                                );
                                restore = Some(orig);
                            }
                            Err(e) => {
                                loge!(
                                    "display: panel VRR: {}; {}; display-vrr=auto (client=disp uncap refused: {}; read-only)",
                                    vrr_desc,
                                    lfd_desc,
                                    e
                                );
                            }
                        }
                        return Some(PanelVrr { lfd_path, restore });
                    }
                }
            }
            logi!(
                "display: panel VRR: {}; {} (display-vrr={}, hardware LTPO LFD active)",
                vrr_desc,
                lfd_desc,
                mode_str
            );
            Some(PanelVrr { lfd_path, restore })
        }

        pub(super) fn restore(&mut self) {
            if let Some(cmd) = self.restore.take() {
                if let Err(e) = std::fs::write(&self.lfd_path, cmd.as_bytes()) {
                    loge!("display: panel VRR restore failed ({}): {}", self.lfd_path.display(), e);
                } else {
                    logi!("display: panel VRR: restored {}", cmd.trim());
                }
            }
        }
    }
}

/// The optional SDE crop is centered on the same pixels as the normal copy path, so a
/// fallback to SETCRTC always shows a centered frame without changing buffer contents.
fn drm_src(wanted: bool, (fw, fh): (u32, u32), (w, h): (u32, u32)) -> (u32, u32) {
    if wanted && fw > 0 && fh > 0 && fw <= w && fh <= h && fw as u64 * h as u64 == fh as u64 * w as u64 {
        (fw, fh)
    } else {
        (w, h)
    }
}

fn drm_init(c: &Config) -> Result<Drm, ()> {
    let treble = c.hw.backend(onebridges::hw::Bridge::Display, onebridges::hw::Backend::Unset)
        == onebridges::hw::Backend::Treble;
    let Some((fd, card_path)) = kms::open_for_backend(treble) else {
        loge!("display: /dev/dri/card0: {}", std::io::Error::last_os_error());
        return Err(());
    };
    if treble && card_path != "/dev/dri/card0" {
        logi!("display: treble: selected KMS card {card_path}");
    }
    let raw = fd.as_raw_fd();
    if !kms::call::<u8>(raw, kms::SET_MASTER, std::ptr::null_mut()) {
        loge!(
            "display: not the DRM master (is surfaceflinger's composer still running?): {}",
            std::io::Error::last_os_error()
        );
        return Err(());
    }
    let (mut crtcs, mut connectors, mut encoders) = ([0u32; 16], [0u32; 16], [0u32; 16]);
    let mut res = kms::CardRes {
        crtc_id_ptr: crtcs.as_mut_ptr() as u64,
        count_crtcs: 16,
        connector_id_ptr: connectors.as_mut_ptr() as u64,
        count_connectors: 16,
        encoder_id_ptr: encoders.as_mut_ptr() as u64,
        count_encoders: 16,
        ..Default::default()
    };
    if !kms::call(raw, kms::GETRESOURCES, &mut res) {
        loge!("display: KMS resources: {}", std::io::Error::last_os_error());
        return Err(());
    }
    // The kernel copies none of a connector's modes when they do not all fit (as panel_native); 256 holds every list
    // seen. With 32, a panel of more modes came back as 32 zero modes and a 0x0 dumb buffer.
    let mut modes = vec![kms::ModeInfo::default(); 256];
    for connector in connectors.iter().take(res.count_connectors.min(16) as usize) {
        let mut conn_encoders = [0u32; 8];
        let mut conn = kms::Connector {
            connector_id: *connector,
            modes_ptr: modes.as_mut_ptr() as u64,
            count_modes: 256,
            encoders_ptr: conn_encoders.as_mut_ptr() as u64,
            count_encoders: 8,
            ..Default::default()
        };
        if !kms::call(raw, kms::GETCONNECTOR, &mut conn)
            || conn.connection != 1
            || !config::panel_connector(conn.connector_type)
            || conn.count_modes == 0
            || conn.count_modes > 256
        {
            continue;
        }
        let Some(mode) = kms::pick_mode(&modes[..conn.count_modes as usize]) else { continue };
        let mut enc = kms::Encoder {
            encoder_id: if conn.encoder_id != 0 { conn.encoder_id } else { conn_encoders[0] },
            ..Default::default()
        };
        if !kms::call(raw, kms::GETENCODER, &mut enc) {
            continue;
        }
        let mut crtc = enc.crtc_id;
        for (k, &c) in crtcs.iter().enumerate().take(res.count_crtcs.min(16) as usize) {
            if crtc == 0 && enc.possible_crtcs & (1 << k) != 0 {
                crtc = c;
            }
        }
        if crtc == 0 {
            continue;
        }
        let crtc_idx = crtcs.iter().take(res.count_crtcs.min(16) as usize).position(|&c| c == crtc).unwrap_or(0);
        let mut bufs = Vec::with_capacity(DRM_BUFFERS);
        let mut pitch = 0u32;
        for k in 0..DRM_BUFFERS {
            // Two are needed; buffers 2 and 3 are optional spares (4 enables 2-deep pipelined atomic commits with zero
            // copy waits; 3 enables non-waiting legacy flips; 2 waits for the flip in flight).
            let spare = k >= 2;
            let mut dumb = kms::CreateDumb {
                width: mode.hdisplay as u32,
                height: mode.vdisplay as u32,
                bpp: 32,
                ..Default::default()
            };
            if !kms::call(raw, kms::CREATE_DUMB, &mut dumb) {
                loge!("display: dumb buffer {}: {}", k, std::io::Error::last_os_error());
                if spare {
                    break;
                }
                return Err(());
            }
            let mut fb = kms::FbCmd {
                width: dumb.width,
                height: dumb.height,
                pitch: dumb.pitch,
                bpp: 32,
                depth: 24,
                handle: dumb.handle,
                ..Default::default()
            };
            let mut map = kms::MapDumb { handle: dumb.handle, ..Default::default() };
            if !kms::call(raw, kms::ADDFB, &mut fb) || !kms::call(raw, kms::MAP_DUMB, &mut map) {
                loge!("display: framebuffer {}: {}", k, std::io::Error::last_os_error());
                if spare {
                    break;
                }
                return Err(());
            }
            // SAFETY: maps the dumb buffer the kernel just made, at the offset it gave.
            let p = unsafe {
                libc::mmap(
                    std::ptr::null_mut(),
                    dumb.size as usize,
                    libc::PROT_READ | libc::PROT_WRITE,
                    libc::MAP_SHARED,
                    raw,
                    map.offset as libc::off_t,
                )
            };
            if p == libc::MAP_FAILED {
                if spare {
                    break;
                }
                return Err(());
            }
            // SAFETY: the mapping just made, dumb.size bytes.
            unsafe { std::ptr::write_bytes(p as *mut u8, 0, dumb.size as usize) };
            pitch = dumb.pitch;
            bufs.push(DrmBuf { fb: fb.fb_id, map: p as *mut u8, handle: dumb.handle, len: dumb.size });
        }
        let pre_power = if treble { kms::ensure_connector_on(raw, *connector, false) } else { Vec::new() };
        let avail_modes = &modes[..conn.count_modes as usize];
        let target_hz = kms::mode_hz(&mode);
        let (w, h) = (mode.hdisplay as u32, mode.vdisplay as u32);
        let guest = c.display_mode(Some(&PanelMode { width: w, height: h, hz: target_hz }));
        let mut src = drm_src(
            std::env::var_os("ONEIOS_DISPLAY_SCALE").is_some_and(|v| v == "1"),
            (guest.width, guest.height),
            (w, h),
        );
        let requested_src = src;
        if src != (w, h) {
            logi!(
                "display: trying to scale the guest's {}x{} frame to the {}x{} panel (ONEIOS_DISPLAY_SCALE=1)",
                src.0,
                src.1,
                mode.hdisplay,
                mode.vdisplay
            );
        }
        let mut used_atomic_modeset = false;
        let mut atomic_target: Option<kms::AtomicTarget> = None;
        let mut atomic_err: Option<String> = None;

        // Perform the initial modeset via `DRM_IOCTL_MODE_ATOMIC | DRM_MODE_ATOMIC_ALLOW_MODESET` (with a `MODE_ID`
        // blob) whenever atomic is available: on Qualcomm `msm_drm` + Samsung `mcd_panel` LTPO panels, legacy
        // `SETCRTC` can leave the DDIC stuck at idle One UI's 30 Hz/60 Hz VRR rate instead of switching to 120 Hz.
        // On Qualcomm 2-LM panels (`has_src_split=1`), `probe_atomic_modeset` also pairs two independent physical
        // SSPP planes (`0..w/2` + `w/2..w`) so single-SSPP 514 MHz fetch does not exceed the 8.32 ms 120 Hz TE.
        match kms::probe_atomic_modeset(raw, *connector, crtc, crtc_idx, &mode, bufs[0].fb, src) {
            Ok((mut ms_props, primary_plane, split_note)) => {
                if let Some(ref note) = split_note {
                    logi!("display: KMS dual-SSPP split skipped ({note}); using single plane {}", primary_plane.plane);
                }
                let mut modeset_res = kms::atomic_modeset(raw, *connector, crtc, &ms_props, &mode, bufs[0].fb, src);
                if let Err(ref why) = modeset_res {
                    if ms_props.right.is_some() {
                        logi!(
                            "display: KMS dual-SSPP atomic modeset failed ({why}); retrying single plane {}",
                            primary_plane.plane
                        );
                        ms_props = ms_props.without_split(primary_plane);
                        modeset_res = kms::atomic_modeset(raw, *connector, crtc, &ms_props, &mode, bufs[0].fb, src);
                    }
                }
                // The SDE may refuse to scale a smaller frame up (or a driver without the scaler): the panel keeps its
                // mode and the frame is centred in the buffer, exactly as before.
                if modeset_res.is_err() && src != (mode.hdisplay as u32, mode.vdisplay as u32) {
                    let why = modeset_res.as_ref().err().cloned().unwrap_or_default();
                    loge!(
                        "display: the SDE refused to scale {}x{} to {}x{} ({why}); the frame is centred instead",
                        src.0,
                        src.1,
                        mode.hdisplay,
                        mode.vdisplay
                    );
                    src = (w, h);
                    modeset_res = kms::atomic_modeset(raw, *connector, crtc, &ms_props, &mode, bufs[0].fb, src);
                }
                match modeset_res {
                    Ok(()) => {
                        used_atomic_modeset = true;
                        if src != (w, h) {
                            logi!("display: SDE scaler active: {}x{} guest to {w}x{h} panel", src.0, src.1);
                        }
                        if let Some((ft_prop, old_val, new_val)) = ms_props.conn_frame_trigger {
                            logi!(
                                "display: KMS connector {} frame_trigger_mode (prop {}): {} -> default ({})",
                                connector,
                                ft_prop,
                                old_val,
                                new_val
                            );
                        }
                        if let Some(right) = ms_props.right {
                            let half = mode.hdisplay as u32 / 2;
                            let (lz, rz) = ms_props.split_zpos.unwrap_or((0, 0));
                            logi!(
                                "display: KMS atomic modeset {}x{}@{} ('{}', clock {} kHz, vrefresh {}) on connector \
                                 {}, crtc {}, dual-SSPP split planes L={} (0..{}) + R={} ({}..{}, zpos {}/{})",
                                mode.hdisplay,
                                mode.vdisplay,
                                target_hz,
                                kms::mode_name(&mode),
                                mode.clock,
                                mode.vrefresh,
                                connector,
                                crtc,
                                ms_props.left.plane,
                                half,
                                right.plane,
                                half,
                                mode.hdisplay,
                                lz,
                                rz
                            );
                        } else {
                            logi!(
                                "display: KMS atomic modeset {}x{}@{} ('{}', clock {} kHz, vrefresh {}) on connector \
                                 {}, crtc {}, plane {}",
                                mode.hdisplay,
                                mode.vdisplay,
                                target_hz,
                                kms::mode_name(&mode),
                                mode.clock,
                                mode.vrefresh,
                                connector,
                                crtc,
                                ms_props.target.plane
                            );
                        }
                        // If a Samsung LTPO panel DDIC is still below `target_hz` (e.g. DRM's cached CRTC mode already
                        // matched via `drm_mode_equal()` while `mcd_panel` sat at 30 Hz), bounce through a different
                        // same-resolution mode and back to force a real `dsi_display_set_mode` transition.
                        let vrr_after = panel_vrr::read_vrr_hz();
                        if panel_vrr::needs_modeset_bounce(vrr_after, target_hz) {
                            let before_hz = vrr_after.unwrap_or(0);
                            if let Some(bounce) = kms::pick_bounce_mode(avail_modes, &mode, vrr_after) {
                                let bounce_res =
                                    kms::atomic_modeset(raw, *connector, crtc, &ms_props, &bounce, bufs[0].fb, src)
                                        .and_then(|()| {
                                            kms::atomic_modeset(
                                                raw, *connector, crtc, &ms_props, &mode, bufs[0].fb, src,
                                            )
                                        });
                                match bounce_res {
                                    Ok(()) => {
                                        let after_hz = panel_vrr::read_vrr_hz().unwrap_or(0);
                                        logi!(
                                            "display: KMS atomic modeset bounce '{}' ({} Hz) -> '{}' ({} Hz): panel VRR \
                                             {} Hz -> {} Hz",
                                            kms::mode_name(&bounce),
                                            kms::mode_hz(&bounce),
                                            kms::mode_name(&mode),
                                            target_hz,
                                            before_hz,
                                            after_hz
                                        );
                                    }
                                    Err(e) => {
                                        loge!(
                                            "display: KMS atomic modeset bounce '{}' -> '{}' failed ({}); continuing on {}",
                                            kms::mode_name(&bounce),
                                            kms::mode_name(&mode),
                                            e,
                                            kms::mode_name(&mode)
                                        );
                                    }
                                }
                            }
                        }
                        match kms::test_atomic_flip(raw, ms_props.target, bufs[0].fb) {
                            Ok(()) => atomic_target = Some(ms_props.target),
                            Err(why) => atomic_err = Some(why),
                        }
                    }
                    Err(why) => {
                        logi!("display: KMS atomic modeset failed ({why}); falling back to legacy SETCRTC");
                        atomic_err = Some(why);
                    }
                }
            }
            Err(why) => {
                atomic_err = Some(why);
            }
        }

        if !used_atomic_modeset {
            if requested_src != (w, h) {
                logi!("display: atomic modeset unavailable; using a centered guest frame");
            }
            let mut set = kms::Crtc {
                crtc_id: crtc,
                fb_id: bufs[0].fb,
                set_connectors_ptr: connector as *const u32 as u64,
                count_connectors: 1,
                mode,
                mode_valid: 1,
                ..Default::default()
            };
            if !kms::call(raw, kms::SETCRTC, &mut set) {
                loge!("display: mode set {}x{}: {}", mode.hdisplay, mode.vdisplay, std::io::Error::last_os_error());
                return Err(());
            }
            match kms::probe_atomic(raw, *connector, crtc, crtc_idx, bufs[0].fb) {
                Ok(target) => {
                    atomic_target = Some(target);
                    atomic_err = None;
                }
                Err(why) => atomic_err = Some(why),
            }
        }
        if treble {
            let post_power = kms::ensure_connector_on(raw, *connector, true);
            if !pre_power.is_empty() || !post_power.is_empty() {
                logi!(
                    "display: treble: connector {} power: pre=[{}] post=[{}]",
                    connector,
                    pre_power.join(", "),
                    post_power.join(", ")
                );
            }
        }
        let (present, atomic, max_inflight) = match atomic_target {
            Some(target) => {
                let max_inf = target.max_inflight();
                if let Some((r_plane, r_fb_prop)) = target.split_plane {
                    logi!(
                        "display: KMS atomic ready: planes {}+{} (dual-SSPP split, FB_ID props {}/{}), crtc {}, {} \
                         (max {} in-flight), {} buffers",
                        target.plane,
                        r_plane,
                        target.fb_prop,
                        r_fb_prop,
                        crtc,
                        target.desc(),
                        max_inf,
                        bufs.len()
                    );
                } else {
                    logi!(
                        "display: KMS atomic ready: primary plane {} (FB_ID prop {}), crtc {}, {} (max {} in-flight), \
                         {} buffers",
                        target.plane,
                        target.fb_prop,
                        crtc,
                        target.desc(),
                        max_inf,
                        bufs.len()
                    );
                }
                (Present::Atomic, Some(target), max_inf)
            }
            None => {
                let why = atomic_err.as_deref().unwrap_or("unknown");
                logi!("display: KMS atomic unavailable ({why}); using legacy PAGE_FLIP");
                (Present::Flip, None, 1)
            }
        };
        logi!(
            "display: KMS {}x{}@{} ('{}', clock {} kHz, vrefresh {}) on connector {}, crtc {} ({} buffers: {})",
            mode.hdisplay,
            mode.vdisplay,
            target_hz,
            kms::mode_name(&mode),
            mode.clock,
            mode.vrefresh,
            connector,
            crtc,
            bufs.len(),
            if bufs.len() >= 4 {
                "pipelined commits with zero copy waits"
            } else if bufs.len() > 2 {
                "a frame is copied while the flip before it waits for its vblank"
            } else {
                "a frame waits for the flip before it"
            }
        );
        let panel_vrr = panel_vrr::PanelVrr::init(panel_vrr::vrr_auto(c));
        let (w, h) = (mode.hdisplay as u32, mode.vdisplay as u32);
        let mut chain = Chain::new(bufs.len(), w, h);
        chain.set_max_inflight(max_inflight);
        return Ok(Drm {
            fd,
            crtc,
            connector: *connector,
            mode,
            chain,
            bufs,
            present,
            atomic,
            w,
            h,
            stride: pitch,
            panel_vrr,
            closed: false,
            late: 0,
            flipped_later: 0,
            waited: 0,
            commit_hist: crate::perf::Hist::default(),
            flip_hist: crate::perf::Hist::default(),
            interval_hist: crate::perf::Hist::default(),
            last_retire_us: 0,
            last_note_us: now_us(),
            damage_epoch: 0,
        });
    }
    loge!("display: no connected KMS connector");
    Err(())
}

/// Count a commit as late, but never infer ownership transfer from elapsed time.
const FLIP_WAIT_MS: i32 = 50;
/// Give a late completion time to arrive, then return to Android without reusing either pinned buffer.
const FLIP_LOST_MS: i32 = 1000;
/// How long an EBUSY backoff waits before retrying PAGE_FLIP (half a 120 Hz frame, instead of stalling FLIP_WAIT_MS).
const BUSY_RETRY_MS: i32 = 4;

fn lock_drm(m: &Mutex<Drm>) -> MutexGuard<'_, Drm> {
    m.lock().unwrap_or_else(|e| e.into_inner())
}

fn drm_wake_flip_thread(d: &Display) {
    if let Some(w) = d.drm_wake.as_ref() {
        let one = 1u64;
        // SAFETY: writes 8 bytes of ours to our eventfd.
        unsafe { libc::write(w.as_raw_fd(), (&one as *const u64).cast(), 8) };
    }
}

/// Parameters extracted under `Mutex<Drm>` for one unlocked KMS commit ioctl on `drm_events_main`.
#[derive(Clone, Copy)]
struct PendingCommit {
    present: Present,
    buf: usize,
    fb: u32,
    crtc: u32,
    connector: u32,
    mode: kms::ModeInfo,
    atomic: Option<kms::AtomicTarget>,
    flip_seq: u64,
}

enum CommitResult {
    AtomicFenceOk(Arc<OwnedFd>),
    AtomicMissingFence,
    FlipOk,
    SetCrtcOk,
    Busy,
    Failed(std::io::Error),
}

/// Runs one KMS commit ioctl (`DRM_IOCTL_MODE_ATOMIC`, `PAGE_FLIP`, or `SETCRTC`) **without holding `Mutex<Drm>`**
/// so `xh-drm-copy` is never blocked if `msm_drm` sleeps inside a commit ioctl.
fn drm_commit_unlocked(raw: RawFd, c: PendingCommit) -> CommitResult {
    match c.present {
        Present::Atomic => {
            let Some(target) = c.atomic else {
                return CommitResult::Failed(std::io::Error::new(
                    std::io::ErrorKind::Unsupported,
                    "missing atomic target",
                ));
            };
            if target.uses_fence() {
                match kms::atomic_flip_fence(raw, target, c.fb) {
                    Ok(Some(fd)) => CommitResult::AtomicFenceOk(Arc::new(fd)),
                    Ok(None) => CommitResult::AtomicMissingFence,
                    Err(e) if e.raw_os_error() == Some(libc::EBUSY) => CommitResult::Busy,
                    Err(e) => CommitResult::Failed(e),
                }
            } else {
                match kms::atomic_flip_event(raw, target, c.fb, c.flip_seq) {
                    Ok(()) => CommitResult::FlipOk,
                    Err(e) if e.raw_os_error() == Some(libc::EBUSY) => CommitResult::Busy,
                    Err(e) => CommitResult::Failed(e),
                }
            }
        }
        Present::Flip => {
            let mut flip = kms::PageFlip {
                crtc_id: c.crtc,
                fb_id: c.fb,
                flags: kms::PAGE_FLIP_EVENT,
                user_data: c.flip_seq,
                ..Default::default()
            };
            if kms::call(raw, kms::PAGE_FLIP, &mut flip) {
                CommitResult::FlipOk
            } else {
                let e = std::io::Error::last_os_error();
                if e.raw_os_error() == Some(libc::EBUSY) {
                    CommitResult::Busy
                } else {
                    CommitResult::Failed(e)
                }
            }
        }
        Present::SetCrtc => {
            let mut set = kms::Crtc {
                crtc_id: c.crtc,
                fb_id: c.fb,
                set_connectors_ptr: &c.connector as *const u32 as u64,
                count_connectors: 1,
                mode: c.mode,
                mode_valid: 1,
                ..Default::default()
            };
            if kms::call(raw, kms::SETCRTC, &mut set) {
                CommitResult::SetCrtcOk
            } else {
                let e = std::io::Error::last_os_error();
                if e.raw_os_error() == Some(libc::EBUSY) {
                    CommitResult::Busy
                } else {
                    CommitResult::Failed(e)
                }
            }
        }
        Present::Dirty => CommitResult::Failed(std::io::Error::new(std::io::ErrorKind::Unsupported, "DIRTYFB")),
    }
}

/// Applies the result of an unlocked KMS commit back into `Drm` under `Mutex<Drm>`, stepping down once on permanent
/// errors (`Atomic -> Flip -> SetCrtc -> Dirty`).
fn drm_apply_commit(d: &Display, drm: &mut Drm, c: PendingCommit, result: CommitResult, t0: i64, t1: i64) {
    let dt_us = (t1 - t0).max(0) as u64;
    drm.commit_hist.add(dt_us.saturating_mul(1000));
    if drm.closed {
        drm.chain.submitting = None;
        return;
    }
    match result {
        CommitResult::AtomicFenceOk(fence) => {
            drm.chain.finish_submit_ok(c.buf, c.flip_seq, t0, Some(fence));
        }
        CommitResult::AtomicMissingFence => {
            // Keep its slot pinned until close, even though we have no way to poll it.
            drm.chain.finish_submit_ok(c.buf, c.flip_seq, t0, None);
            drm_abort(drm, "KMS accepted a commit without returning its completion fence");
        }
        CommitResult::FlipOk => {
            drm.chain.finish_submit_ok(c.buf, c.flip_seq, t0, None);
        }
        CommitResult::SetCrtcOk => {
            drm.chain.finish_submit_sync(c.buf);
            drm_record_retire(drm, t0, t1);
        }
        CommitResult::Busy => {
            drm.chain.finish_submit_busy(c.buf, t1);
        }
        CommitResult::Failed(e) => match c.present {
            Present::Atomic => {
                drm.chain.finish_submit_atomic_failed(c.buf);
                loge!("display: KMS atomic commit refused ({e}): falling back to PAGE_FLIP after outstanding commits complete");
            }
            Present::Flip => {
                loge!("display: KMS page flip refused ({}): a mode set (SETCRTC) a frame from now on", e);
                drm.present = Present::SetCrtc;
                drm.chain.finish_submit_requeue(c.buf);
            }
            Present::SetCrtc => {
                loge!(
                    "display: KMS mode set a frame refused ({}): one buffer written in place with DIRTYFB from now on",
                    e
                );
                drm.chain.submitting = None;
                drm.present = Present::Dirty;
                let (front, full) = (drm.chain.front, drm.full(&d.frame));
                drm.chain.failed(front, full);
                // The copied frame was never shown: the panel still holds the frame before it, so the copy thread's
                // tile baseline (committed when its copy finished) no longer describes the panel. Invalidate it, or
                // the next flush of the same pixels would take the skip branch and the full repair copy of `front`,
                // which `failed` just marked stale, would never run.
                drm.damage_epoch = drm.damage_epoch.wrapping_add(1);
            }
            Present::Dirty => {
                drm.chain.submitting = None;
            }
        },
    }
}

/// Freeze writers before requesting the normal return path: neither a missing
/// completion nor a broken event source proves which slot the panel owns. The
/// stop request only wakes the session thread; it does not call display::close here.
fn drm_abort(drm: &mut Drm, why: &str) {
    loge!("display: {why}; returning without recycling KMS buffers");
    drm.closed = true;
    crate::session::stop(xnuhost_abi::XH_HALT_OFF, 0, why);
}

fn drm_check_deadlines(drm: &mut Drm, now: i64) {
    drm.late += drm.chain.note_late(now);
    if drm.chain.completion_lost(now) {
        drm_abort(drm, "KMS commit did not report completion within 1 second");
    }
    if drm.chain.busy_overdue(now) {
        drm.chain.pending_busy = false;
        drm.chain.busy_since_us = 0;
    }
}

/// Records one retired flip/atomic commit in the submit-to-retire (`flip_hist`) and consecutive inter-retire
/// (`interval_hist`) histograms.
fn drm_record_retire(drm: &mut Drm, since_us: i64, now: i64) {
    if since_us > 0 {
        let dt_us = (now - since_us).max(0) as u64;
        drm.flip_hist.add(dt_us.saturating_mul(1000));
    }
    if drm.last_retire_us > 0 {
        let gap_us = now - drm.last_retire_us;
        if gap_us > 0 && gap_us <= 200_000 {
            drm.interval_hist.add((gap_us as u64).saturating_mul(1000));
        }
    }
    drm.last_retire_us = now;
}

/// The rectangle clipped to the frame.
fn clip_to(f: &Frame, (x, y, w, h): Rect) -> Rect {
    let (x, y) = (x.min(f.width), y.min(f.height));
    (x, y, w.min(f.width - x), h.min(f.height - y))
}

/// Every rectangle of the set clipped to the frame (clipping can make neighbours merge).
fn clip_set(f: &Frame, set: DamageSet) -> DamageSet {
    let mut out = DamageSet::EMPTY;
    for &r in set.rects() {
        out.add(clip_to(f, r));
    }
    out
}

/// Copies every rectangle of `set` into `view` with `write(view, rect)`; false as soon as one fails. An empty set
/// still calls `write` once with an empty rectangle, as a writer that copies nothing has always been told.
fn write_set(view: &Frame, set: DamageSet, write: &mut dyn FnMut(&Frame, Rect) -> bool) -> bool {
    if set.is_empty() {
        return write(view, (0, 0, 0, 0));
    }
    for &r in set.rects() {
        if !write(view, r) {
            return false;
        }
    }
    true
}

/// Copies `damage` with `write(f, rect)`: rectangle by rectangle when the writer splits (`split`), else as one
/// clipped box; an empty set is one empty rectangle, as a writer that copies nothing has always been told.
fn copy_damage(f: &Frame, damage: DamageSet, split: bool, mut write: impl FnMut(Rect) -> bool) -> bool {
    if damage.is_empty() {
        return write((0, 0, 0, 0));
    }
    if !split || damage.rects().len() == 1 {
        return write(clip_to(f, damage.bbox()));
    }
    damage.rects().iter().all(|&rect| {
        let rect = clip_to(f, rect);
        rect.2 == 0 || rect.3 == 0 || write(rect)
    })
}

/// Copies a frame into a free dumb buffer with `write(view, rect)` and wakes `drm_events_main` to commit it once.
/// Only the async BGRX path and DIRTYFB split the copy; synchronous writers keep a single bounding rectangle.
/// Never issues `ATOMIC` / `PAGE_FLIP` / `SETCRTC` ioctls on `xh-drm-copy` and never holds `Mutex<Drm>` across a copy or
/// commit, so `xh-drm-copy` returns as soon as the 4-strip copy finishes (~2 ms). Caller holds `d.drm_write`.
fn drm_frame_locked(
    d: &Display,
    m: &Mutex<Drm>,
    _writer: &MutexGuard<'_, ()>,
    damage: DamageSet,
    split_damage: bool,
    write: &mut dyn FnMut(&Frame, Rect, Option<BlitTarget>) -> bool,
) -> bool {
    let mut drm = lock_drm(m);
    if drm.closed {
        return false;
    }
    drm.chain.damage_many(damage.rects());
    if drm.present == Present::Dirty {
        let front = drm.chain.front;
        let Some(view) = drm.view(&d.frame, front) else { return false };
        let r = clip_set(&view, std::mem::take(&mut drm.chain.stale[front]));
        let ok = write_set(&view, r, &mut |view, rect| write(view, rect, None));
        if ok {
            for &rect in r.rects() {
                drm_dirty(d, &drm, front, rect);
            }
            drm_note(&mut drm);
        } else {
            let full = drm.full(&d.frame);
            drm.chain.failed(front, full);
        }
        return ok;
    }
    drm_check_deadlines(&mut drm, now_us());
    let mut waited = false;
    let (b, r) = loop {
        if drm.closed {
            return false;
        }
        if let Some(x) = drm.chain.begin() {
            break x;
        }
        // Every buffer is currently on the panel, being submitted unlocked, or in flight; wait for a completion.
        waited = true;
        if drm.chain.inflight_len == 0 && drm.chain.submitting.is_some() {
            drm = d
                .drm_flipped
                .wait_timeout(drm, std::time::Duration::from_millis(FLIP_WAIT_MS as u64))
                .unwrap_or_else(|e| e.into_inner())
                .0;
            continue;
        }
        match drm.chain.oldest_inflight_left_us(now_us()) {
            Some(left) if left > 0 => {
                drm = d
                    .drm_flipped
                    .wait_timeout(drm, std::time::Duration::from_micros(left as u64))
                    .unwrap_or_else(|e| e.into_inner())
                    .0;
            }
            Some(_) => drm_check_deadlines(&mut drm, now_us()),
            None => {
                // Only reachable if `n == 1`; break out of wait to avoid spinning.
                return false;
            }
        }
    };
    drm.waited += waited as u64;
    let Some(view) = drm.view(&d.frame, b) else { return false };
    let slot = &drm.bufs[b];
    // Keep the conservative CPU fallback in KMS windows with late commits.
    let blit_target =
        (drm.present == Present::Atomic && drm.late == 0 && d.frame.width == drm.w && d.frame.height == drm.h)
            .then_some(BlitTarget { drm_fd: drm.fd.as_raw_fd(), fb: slot.fb, handle: slot.handle, len: slot.len });

    drop(drm);
    // The 4-strip copy runs without Mutex<Drm> (drm_write stays held): `xh-drm-flip` commits/retires in parallel.
    let ok = copy_damage(&view, r, split_damage, |rect| write(&view, rect, blit_target));
    let mut drm = lock_drm(m);
    if drm.closed {
        return false;
    }
    if !ok {
        let full = drm.full(&d.frame);
        drm.chain.failed(b, full);
        return false;
    }
    drm_check_deadlines(&mut drm, now_us());
    if drm.closed {
        return false;
    }
    let ready_now = drm.chain.queue_ready(b);
    if !ready_now {
        drm.flipped_later += 1;
    }
    drm_note(&mut drm);
    drop(drm);
    if ready_now {
        drm_wake_flip_thread(d);
    }
    true
}

/// Synchronous DRM write (`scanout_write` for half-float/Camera or `flush` for 2D/console): takes `drm_write` first,
/// supersedes any older untaken async `DrmJob` (preserving its damage rect and retiring its fence after the newer
/// frame is shown), and writes the newer frame. Prevents an older queued BGRA frame from flashing over a newer sync
/// frame (e.g. Camera / HDR / 2D transition).
fn drm_sync_frame(d: &Display, m: &Mutex<Drm>, damage: Rect, write: &mut dyn FnMut(&Frame, Rect) -> bool) -> bool {
    let writer = d.drm_write.lock().unwrap_or_else(|e| e.into_inner());
    let superseded = d.drm_job.lock().unwrap_or_else(|e| e.into_inner()).supersede();
    let mut damage = DamageSet::from_rect(damage);
    if let Some(old) = superseded.as_ref() {
        damage.add_all(old.damage.rects());
    }
    let ok = drm_frame_locked(d, m, &writer, damage, false, &mut |view, rect, _| write(view, rect));
    if ok {
        // The frame came from xnuhost's shadow (`Frame`), not from the guest's blob the copy thread hashes: what is on
        // the panel is no longer the frame its baseline describes. Bumped before `drm_write` is let go, so the copy
        // thread (which reads the epoch under it) cannot compare against the baseline this frame has replaced.
        let mut drm = lock_drm(m);
        drm.damage_epoch = drm.damage_epoch.wrapping_add(1);
    }

    drop(writer);
    if let Some(old) = superseded {
        if !old.acked {
            crate::frame_path::answered((now_us() - old.posted_us).max(0) as u64);
            (old.done)(old.seq);
        }
    }
    ok
}

/// A frame submitted to the display path; report the telemetry window when due.
fn drm_note(drm: &mut Drm) {
    let t = now_us();
    if t - drm.last_note_us >= 10_000_000 {
        let commit_ms = if drm.commit_hist.n > 0 {
            format!(
                "; commit p50/p95/max {:.1}/{:.1}/{:.1} ms",
                drm.commit_hist.quantile(0.5) as f64 / 1e6,
                drm.commit_hist.quantile(0.95) as f64 / 1e6,
                drm.commit_hist.max_ns as f64 / 1e6,
            )
        } else {
            String::new()
        };
        let flip_ms = if drm.flip_hist.n > 0 {
            let interval_ms = if drm.interval_hist.n > 0 {
                format!(
                    ", interval p50/p95/p99 {:.1}/{:.1}/{:.1} ms",
                    drm.interval_hist.quantile(0.5) as f64 / 1e6,
                    drm.interval_hist.quantile(0.95) as f64 / 1e6,
                    drm.interval_hist.quantile(0.99) as f64 / 1e6,
                )
            } else {
                String::new()
            };
            format!(
                "; flip p50/p95/max {:.1}/{:.1}/{:.1} ms ({} events){}",
                drm.flip_hist.quantile(0.5) as f64 / 1e6,
                drm.flip_hist.quantile(0.95) as f64 / 1e6,
                drm.flip_hist.max_ns as f64 / 1e6,
                drm.flip_hist.n,
                interval_ms,
            )
        } else {
            String::new()
        };
        let window_s = ((t - drm.last_note_us).max(1) as f64) / 1e6;
        logi!(
            "display: 10 s: KMS {} queued, {} committed, {} completed, {} replaced before completion, {} stale, {} \
             unexpected events, {} copies waited for a buffer, {} late (> {} ms), {} flipped later over {:.1} s; by \
             {}{}{}",
            drm.chain.queued,
            drm.chain.committed,
            drm.chain.completed,
            drm.chain.replaced,
            drm.chain.stale_events,
            drm.chain.unexpected_events,
            drm.waited,
            drm.late,
            FLIP_WAIT_MS,
            drm.flipped_later,
            window_s,
            match drm.present {
                Present::Atomic => "atomic",
                Present::Flip => "page flip",
                Present::SetCrtc => "mode set",
                Present::Dirty => "DIRTYFB",
            },
            commit_ms,
            flip_ms
        );
        (
            drm.late,
            drm.flipped_later,
            drm.waited,
            drm.chain.replaced,
            drm.chain.queued,
            drm.chain.committed,
            drm.chain.completed,
            drm.chain.stale_events,
            drm.chain.unexpected_events,
            drm.last_note_us,
        ) = (0, 0, 0, 0, 0, 0, 0, 0, 0, t);
        drm.commit_hist = crate::perf::Hist::default();
        drm.flip_hist = crate::perf::Hist::default();
        drm.interval_hist = crate::perf::Hist::default();
    }
}

fn drm_take_commit(drm: &mut Drm) -> Option<PendingCommit> {
    if drm.chain.take_atomic_fallback() {
        drm.present = Present::Flip;
        drm.atomic = None;
    }
    if drm.present == Present::Dirty {
        return None;
    }
    drm.chain.begin_submit().map(|buf| PendingCommit {
        present: drm.present,
        buf,
        fb: drm.bufs[buf].fb,
        crtc: drm.crtc,
        connector: drm.connector,
        mode: drm.mode,
        atomic: drm.atomic,
        flip_seq: if matches!(drm.present, Present::Atomic | Present::Flip) { drm.chain.next_flip_seq() } else { 0 },
    })
}

/// The flip thread: owns all KMS commit ioctls (pipelined non-blocking `ATOMIC` with Qualcomm `RETIRE_FENCE` /
/// `OUT_FENCE_PTR` / `PAGE_FLIP_EVENT`, legacy `PAGE_FLIP`, or `SETCRTC`, executed without holding `Mutex<Drm>`) and
/// polls `sync_file` fences / `DRM_EVENT_FLIP_COMPLETE` alongside `drm_wake`. Sleeps in `poll(2)` with zero timer
/// wakeups while idle.
fn drm_events_main() {
    let Some(d) = DISPLAY.get() else { return };
    let Some(m) = d.drm.as_ref() else { return };
    let drm_fd = lock_drm(m).fd.as_raw_fd();
    let wake = d.drm_wake.as_ref().map_or(-1, |w| w.as_raw_fd());
    loop {
        let (uses_drm_events, uses_fences, polled_fences, timeout) = {
            let drm = lock_drm(m);
            if drm.closed {
                d.drm_flipped.notify_all();
                return;
            }
            let now = now_us();
            let uses_fences = drm.present == Present::Atomic && drm.atomic.is_some_and(|t| t.uses_fence());
            let uses_drm_events = drm.present == Present::Flip || (drm.present == Present::Atomic && !uses_fences);
            // Clone `Arc<OwnedFd>` refs before dropping `Mutex<Drm>` so the polled sync_file fds remain open even if
            // shutdown removes the fence handles concurrently.
            let mut fences: [Option<(u64, Arc<OwnedFd>)>; MAX_INFLIGHT] = Default::default();
            if uses_fences {
                for (slot, dst) in drm.chain.inflight[..drm.chain.inflight_len].iter().zip(fences.iter_mut()) {
                    if let Some(inf) = slot.as_ref() {
                        if let Some(fd) = inf.fence.as_ref() {
                            *dst = Some((inf.seq, Arc::clone(fd)));
                        }
                    }
                }
            }
            // If a frame is ready and a commit slot is open, do a non-blocking poll(0) to reap any already-signalled
            // fence or flip event first without sleeping; otherwise wait until a fence/event, wake, or deadline (-1 idle).
            let drained_fallback = drm.chain.drain_before_fallback && drm.chain.inflight_len == 0;
            let timeout = if drm.present != Present::Dirty && (drm.chain.can_submit() || drained_fallback) {
                0
            } else if drm.present != Present::Dirty {
                drm.chain
                    .next_deadline_us(now)
                    .map_or(-1, |left| ((left + 999) / 1000).clamp(0, FLIP_LOST_MS as i64) as i32)
            } else {
                -1
            };
            (uses_drm_events, uses_fences, fences, timeout)
        };
        let mut p = [libc::pollfd { fd: -1, events: libc::POLLIN, revents: 0 }; 2 + MAX_INFLIGHT];
        p[0].fd = wake;
        if uses_drm_events {
            p[1].fd = drm_fd;
        }
        for (i, entry) in polled_fences.iter().enumerate() {
            if let Some((_, fd)) = entry {
                p[2 + i].fd = fd.as_raw_fd();
            }
        }
        // SAFETY: `p` holds valid fds owned by `d` / `Drm` / `polled_fences` (or -1).
        let n = unsafe { libc::poll(p.as_mut_ptr(), p.len() as libc::nfds_t, timeout) };
        if n < 0 {
            let e = std::io::Error::last_os_error();
            if e.raw_os_error() == Some(libc::EINTR) {
                continue;
            }
            let mut drm = lock_drm(m);
            drm_abort(&mut drm, &format!("KMS event poll failed: {e}"));
            d.drm_flipped.notify_all();
            return;
        }
        if uses_drm_events && p[1].revents & (libc::POLLERR | libc::POLLHUP | libc::POLLNVAL) != 0 {
            let mut drm = lock_drm(m);
            drm_abort(&mut drm, &format!("KMS event descriptor error ({:#x})", p[1].revents));
            d.drm_flipped.notify_all();
            return;
        }
        if p[0].revents & libc::POLLIN != 0 {
            let mut v = 0u64;
            // SAFETY: reads 8 bytes into ours from our eventfd.
            unsafe { libc::read(wake, (&mut v as *mut u64).cast(), 8) };
        }
        let mut event_seq = None;
        if uses_drm_events && p[1].revents & libc::POLLIN != 0 {
            let mut buf = [0u8; 1024];
            // SAFETY: reads into the buffer, at most its length.
            let got = unsafe { libc::read(drm_fd, buf.as_mut_ptr().cast(), buf.len()) };
            if got > 0 {
                event_seq = kms::flip_completed_seq(&buf[..got as usize]);
            }
        }
        let mut fence_seq: Option<u64> = None;
        let mut signalled_seqs = [0; MAX_INFLIGHT];
        let mut bad_fence_seq = None;
        if uses_fences {
            for (i, entry) in polled_fences.iter().enumerate() {
                if let Some((seq, fd)) = entry {
                    let revents = p[2 + i].revents;
                    if revents & (libc::POLLERR | libc::POLLHUP | libc::POLLNVAL) != 0
                        || (revents & libc::POLLIN != 0 && !kms::fence_completed(fd.as_raw_fd()))
                    {
                        bad_fence_seq = Some(bad_fence_seq.map_or(*seq, |prev: u64| prev.max(*seq)));
                    } else if revents & libc::POLLIN != 0 {
                        fence_seq = Some(fence_seq.map_or(*seq, |prev| prev.max(*seq)));
                        signalled_seqs[i] = *seq;
                    }
                }
            }
        }
        drop(polled_fences);
        let commit = {
            let mut drm = lock_drm(m);
            if drm.closed {
                d.drm_flipped.notify_all();
                return;
            }
            let now = now_us();
            let mut retired = false;
            let still_fences = drm.present == Present::Atomic && drm.atomic.is_some_and(|t| t.uses_fence());
            let still_events = drm.present == Present::Flip || (drm.present == Present::Atomic && !still_fences);
            if still_fences {
                if let Some(seq) = fence_seq {
                    while let Some(inf) = drm.chain.retire_up_to_seq(seq, &signalled_seqs) {
                        if signalled_seqs.contains(&inf.seq) {
                            drm_record_retire(&mut drm, inf.since_us, now);
                        }
                        retired = true;
                    }
                    if !retired && drm.chain.pending_busy {
                        drm.chain.pending_busy = false;
                        drm.chain.busy_since_us = 0;
                        retired = true;
                    }
                }
                if let Some(seq) = bad_fence_seq {
                    if drm.chain.inflight[..drm.chain.inflight_len].iter().flatten().any(|inf| inf.seq == seq) {
                        drm_abort(&mut drm, "KMS completion fence reports an error");
                        d.drm_flipped.notify_all();
                        return;
                    }
                }
            } else if still_events {
                let mut done = false;
                if let Some(seq) = event_seq {
                    done = drm.chain.accept_flip_event(seq);
                    let tracked = drm.chain.inflight[0].as_ref().map(|f| f.seq);
                    if let Some(oldest) = tracked {
                        if seq == oldest {
                            if let Some(inf) = drm.chain.retire_oldest_confirmed() {
                                drm_record_retire(&mut drm, inf.since_us, now);
                            }
                        } else {
                            drm.chain.stale_events += 1;
                        }
                    } else if done {
                        drm.chain.pending_busy = false;
                        drm.chain.busy_since_us = 0;
                    } else {
                        drm.chain.unexpected_events += 1;
                    }
                }
                retired = done;
            }
            drm_check_deadlines(&mut drm, now);
            if drm.closed {
                d.drm_flipped.notify_all();
                return;
            }
            if retired {
                d.drm_flipped.notify_all();
            }
            drm_take_commit(&mut drm)
        };
        if let Some(c) = commit {
            // Execute the KMS commit ioctl completely unlocked so `xh-drm-copy` never stalls behind it.
            let t0 = now_us();
            let result = drm_commit_unlocked(drm_fd, c);
            let t1 = now_us();
            let mut drm = lock_drm(m);
            drm_apply_commit(d, &mut drm, c, result, t0, t1);
            let closed = drm.closed;
            drop(drm);
            d.drm_flipped.notify_all();
            if closed {
                return;
            }
        }
    }
}

#[derive(Default)]
struct FitScratch {
    row: Vec<u8>,
    cols: Vec<usize>,
    widths: (u32, u32),
}

#[derive(Default)]
struct FitState {
    scratch: FitScratch,
    stats: FitStats,
}

#[derive(Default)]
struct FitStats {
    since_us: Option<i64>,
    writes: u64,
    bytes: u64,
    copy_us: u64,
}

impl FitStats {
    /// Count only successful writes, excluding queue wait and stride padding.
    fn record(&mut self, start_us: i64, end_us: i64, size: (u32, u32)) -> Option<Self> {
        let since = *self.since_us.get_or_insert(start_us);
        let previous = if end_us.saturating_sub(since) >= 10_000_000 {
            Some(std::mem::replace(self, Self { since_us: Some(start_us), ..Self::default() }))
        } else {
            None
        };
        self.writes += 1;
        self.bytes += u64::from(size.0) * u64::from(size.1) * 4;
        self.copy_us += end_us.saturating_sub(start_us).max(0) as u64;
        previous
    }

    fn note(&self) {
        logi!(
            "display: DRM fit: {} writes, CPU copied {} bytes in {} us, GPU copied 0 bytes",
            self.writes,
            self.bytes,
            self.copy_us,
        );
    }
}

/// Fit an oversized 8-bit frame to the panel without changing guest or panel modes.
fn fit_bgrx(
    (width, height): (u32, u32),
    dst: &Frame,
    scratch: &mut FitScratch,
    mut read_row: impl FnMut(u32, &mut [u8]) -> bool,
) -> bool {
    let (dw, dh) = (dst.width, dst.height);
    if width == 0 || height == 0 || dw == 0 || dh == 0 || dst.format != pixels::BGRX8 {
        return false;
    }
    let Some(source_row_bytes) = (width as usize).checked_mul(4).filter(|&n| n <= 32768) else { return false };
    let Some(dest_row_bytes) = (dw as usize).checked_mul(4) else { return false };
    let pitch = dst.stride as usize;
    let Some(end) = (dh as usize - 1).checked_mul(pitch).and_then(|n| n.checked_add(dest_row_bytes)) else {
        return false;
    };
    if pitch < dest_row_bytes || end > dst.len {
        return false;
    }
    let (fw, fh) = if u64::from(width) * u64::from(dh) >= u64::from(height) * u64::from(dw) {
        (dw, (u64::from(height) * u64::from(dw) / u64::from(width)).max(1) as u32)
    } else {
        ((u64::from(width) * u64::from(dh) / u64::from(height)).max(1) as u32, dh)
    };
    let (left, top) = ((dw - fw) / 2, (dh - fh) / 2);
    scratch.row.resize(source_row_bytes, 0);
    if scratch.widths != (width, fw) {
        scratch.cols.clear();
        scratch.cols.extend((0..fw).map(|x| (u64::from(x) * u64::from(width) / u64::from(fw)) as usize * 4));
        scratch.widths = (width, fw);
    }
    // SAFETY: our caller owns the assigned KMS writer slot, and all row ranges fit the view.
    let output = unsafe { dst.bytes_mut() };
    for y in 0..dh {
        let at = y as usize * pitch;
        let dest = &mut output[at..at + dest_row_bytes];
        if y < top || y >= top + fh {
            dest.fill(0);
            continue;
        }
        let sy = (u64::from(y - top) * u64::from(height) / u64::from(fh)) as u32;
        if !read_row(sy, &mut scratch.row) {
            return false;
        }
        let split = left as usize * 4;
        let (bar, right) = dest.split_at_mut(split);
        let (fit, bar_r) = right.split_at_mut(fw as usize * 4);
        bar.fill(0);
        bar_r.fill(0);
        for (pixel, sx) in fit.as_chunks_mut::<4>().0.iter_mut().zip(&scratch.cols) {
            pixel.copy_from_slice(&scratch.row[*sx..*sx + 4]);
        }
    }
    crate::virtio_gpu::wc_store_barrier();
    true
}

fn copy_fitted_shadow(src: &Frame, dst: &Frame, scratch: &mut FitScratch) -> bool {
    let Some(row_bytes) = (src.width as usize).checked_mul(src.bpp as usize) else { return false };
    let Some(last_row) = src.height.checked_sub(1) else { return false };
    let required = (last_row as usize).checked_mul(src.stride as usize).and_then(|n| n.checked_add(row_bytes));
    if row_bytes > src.stride as usize
        || required.is_none_or(|size| size > src.len)
        || (src.format != pixels::RGBA16F && src.bpp != 4)
    {
        return false;
    }
    // SAFETY: the shadow is live; flush is called by its serialized writer.
    let from = unsafe { std::slice::from_raw_parts(src.as_ptr(), src.len) };
    fit_bgrx((src.width, src.height), dst, scratch, |sy, row| {
        let Some(at) = (sy as usize).checked_mul(src.stride as usize) else { return false };
        let Some(source) = at.checked_add(row_bytes).and_then(|end| from.get(at..end)) else { return false };
        if src.format == pixels::RGBA16F {
            pixels::rgba16f_to_8(row, source, false);
        } else {
            row.copy_from_slice(source);
        }
        true
    })
}

/// Rows of the frame's rectangle `r` from `src` (xnuhost's frame: B,G,R,X 8-bit or half floats) into `dst` (a
/// buffer's view, B,G,R,X 8-bit), at the same coordinates.
fn copy_frame(src: &Frame, dst: &Frame, (x, y, w, h): Rect) -> bool {
    let (x, y, w, h) = clip_to(dst, clip_to(src, (x, y, w, h)));
    // SAFETY: both frames are mapped for the process's life; the rows below lie inside them (clipped above).
    let (from, to) = unsafe {
        (std::slice::from_raw_parts(src.as_ptr(), src.len), std::slice::from_raw_parts_mut(dst.as_ptr(), dst.len))
    };
    // Full-width packed BGRX8 span: no padding or color conversion, so a single bulk copy replaces one call per row.
    // Native 1440-wide shadows typically qualify. Crops, padded pitches and HDR retain their per-row paths.
    if x == 0 && src.format != pixels::RGBA16F && src.bpp == 4 {
        let row_bytes = u64::from(w) * 4;
        if w == src.width && w == dst.width && row_bytes == u64::from(src.stride) && src.stride == dst.stride {
            let from_offset = y as usize * src.stride as usize;
            let end = from_offset + h as usize * src.stride as usize;
            let (Some(a), Some(b)) = (from.get(from_offset..end), to.get_mut(from_offset..end)) else {
                return false;
            };
            b.copy_from_slice(a);
            return true;
        }
    }
    for row in y..y + h {
        let s = row as usize * src.stride as usize + x as usize * src.bpp as usize;
        let t = row as usize * dst.stride as usize + x as usize * 4;
        let n = w as usize;
        if src.format == pixels::RGBA16F {
            pixels::rgba16f_to_8(&mut to[t..t + n * 4], &from[s..s + n * 8], false);
        } else {
            to[t..t + n * 4].copy_from_slice(&from[s..s + n * 4]);
        }
    }
    true
}

/// drm: a frame of the guest's, written by `write(view, rect)` straight into the panel's next buffer (B,G,R,X 8-bit,
/// `view` of the guest frame's size; `rect`: what to copy, `damage` and what that buffer missed) and put on the panel.
/// Some(whether the copy went); None: not the DRM back end, or a frame that needs fitting, so the caller supplies
/// a complete source via xnuhost's shadow and flushes. One copy a frame (until 2026-11-28 two: into xnuhost's frame, then into the
/// buffer).
pub fn scanout_write(damage: Rect, write: &mut dyn FnMut(&Frame, Rect) -> bool) -> Option<bool> {
    let d = DISPLAY.get()?;
    let m = d.drm.as_ref()?;
    let drm = lock_drm(m);
    if drm.needs_fit(&d.frame) {
        // Only the shadow flush can supply the full source to the scaler.
        return None;
    }
    drm.view(&d.frame, 0)?;
    drop(drm);
    crate::input::frame_shown(); // input.rs's touch-to-frame measurement
    Some(drm_sync_frame(d, m, damage, write))
}

/// A blob scanout's frame for the DRM copy thread: the guest's segments (rows of `stride` bytes from byte `offset`, the
/// scanout `size`), the changed rectangle, and the answer that releases the guest's flush.
struct DrmJob {
    // Keep the validated segment metadata alive across the asynchronous handoff without copying it each frame.
    entries: crate::virtio_gpu::BlobEntries,
    offset: u64,
    stride: u32,
    size: (u32, u32),
    damage: DamageSet,
    seq: u64,
    posted_us: i64,
    /// `display-ack=send`: the guest's flush was already answered when queued (`drm_post` ran `done(seq)`);
    /// `drm_copy_main`, `drm_sync_frame`, and `close` never answer a second time.
    acked: bool,
    done: Done,
}

/// Single-slot mailbox with monotonic generation for `drm_post` vs synchronous DRM writers (`scanout_write`, `flush`).
/// A newer sync frame bumps `next_gen` and supersedes any untaken job; if `drm_copy_main` had already popped an older
/// job before acquiring `drm_write`, `is_current(gen)` returns false so the stale BGRA frame is never drawn over a
/// newer Camera / HDR / 2D frame.
#[derive(Default)]
struct DrmQueue {
    next_gen: u64,
    job: Option<(u64, DrmJob)>,
    closed: bool,
}

impl DrmQueue {
    /// Queues `job` and returns `(generation, acked_at_send, wake_copy_thread)`. Under `ack_send`, an empty mailbox
    /// answers at enqueue. If an unpopped frame is still waiting, fall back to `done` completion for backpressure.
    fn post(&mut self, mut job: DrmJob, ack_send: bool) -> Option<(u64, bool, bool)> {
        if self.closed {
            return None;
        }
        self.next_gen = self.next_gen.wrapping_add(1);
        let was_empty = self.job.is_none();
        let can_ack = ack_send && was_empty;
        if let Some((_, old)) = self.job.as_ref() {
            job.damage.add_all(old.damage.rects());
        }
        job.acked = can_ack;
        let gen = self.next_gen;
        self.job = Some((gen, job));
        Some((gen, can_ack, was_empty))
    }

    fn take(&mut self) -> Option<(u64, DrmJob)> {
        self.job.take()
    }

    fn supersede(&mut self) -> Option<DrmJob> {
        self.next_gen = self.next_gen.wrapping_add(1);
        self.job.take().map(|(_, j)| j)
    }

    fn close(&mut self) -> Option<DrmJob> {
        self.closed = true;
        self.supersede()
    }

    fn is_current(&self, gen: u64) -> bool {
        self.next_gen == gen
    }
}

/// drm: hands a B,G,R,X/A blob scanout's frame to the copy thread (2026-11-28), as a direct display helper is handed
/// one: the GPU device's command lane holds the flush's answer and goes on with the next commands (the render server's
/// submissions) while the thread copies the rows from the guest's pages into the panel's next buffer and answers
/// `done(seq)`. Until then the lane copied the frame itself, under the device's lock, and every command behind the
/// flush waited for it. A frame posted while the one before is not taken yet replaces it, its damage kept (the newer
/// seq answers both). False: a segment is not guest RAM, the caller copies the frame.
#[allow(clippy::too_many_arguments)]
fn drm_post(
    d: &Display,
    entries: &crate::virtio_gpu::BlobEntries,
    offset: u64,
    stride: u32,
    size: (u32, u32),
    [x, y, w, h]: [u32; 4],
    seq: u64,
    done: &Done,
) -> bool {
    // The canonical shadow is the only writer for fitted frames. Protect the
    // invariant even if a caller skips the direct() preflight.
    if d.drm_fit || entries.iter().any(|e| xh_core::hooks::ram(e.addr, e.length as u64).is_none()) {
        return false;
    }
    let sent = now_us();
    let (acked, wake) = {
        let mut q = d.drm_job.lock().unwrap_or_else(|e| e.into_inner());
        let Some((_, acked, wake)) = q.post(
            DrmJob {
                entries: entries.clone(),
                offset,
                stride,
                size,
                damage: DamageSet::from_rect((x, y, w, h)),
                seq,
                posted_us: sent,
                acked: false,
                done: done.clone(),
            },
            d.ack_send && !d.drm_gpu_blit,
        ) else {
            return false;
        };
        (acked, wake)
    };
    // The consumer only waits with an empty mailbox. Replacing an untaken job cannot make new work available.
    if wake {
        d.drm_job_posted.notify_one();
    }
    if acked {
        crate::frame_path::answered((now_us() - sent).max(0) as u64);
        done(seq);
    }
    true
}

/// Worker-local timings for the async DRM path. The interval before the write closure includes the writer mutex and
/// KMS buffer wait; only the closure body measures pixel DMA-memory copies (including parallel worker synchronization).
/// Neither a prepared buffer nor an ACK is a completed KMS flip. The KMS report separately measures presentation.
#[derive(Default)]
struct DrmCopyStages {
    mailbox: crate::perf::Hist,
    before_copy: crate::perf::Hist,
    pixel_copy: crate::perf::Hist,
    post_to_prepare: crate::perf::Hist,
}

impl DrmCopyStages {
    fn add(h: &mut crate::perf::Hist, start: i64, end: i64) {
        h.add((end.saturating_sub(start).max(0) as u64).saturating_mul(1000));
    }

    fn dequeued(&mut self, posted: i64, dequeued: i64) {
        Self::add(&mut self.mailbox, posted, dequeued);
    }

    fn prepared(&mut self, posted: i64, dequeued: i64, copy_begin: i64, copy_end: i64, prepared: i64) {
        Self::add(&mut self.before_copy, dequeued, copy_begin);
        Self::add(&mut self.pixel_copy, copy_begin, copy_end);
        Self::add(&mut self.post_to_prepare, posted, prepared);
    }

    fn note(&self) {
        let fmt = |h: &crate::perf::Hist| {
            if h.n == 0 {
                return "- (0)".to_string();
            }
            format!(
                "{:.2}/{:.2}/{:.2} ({})",
                h.quantile(0.5) as f64 / 1e6,
                h.quantile(0.95) as f64 / 1e6,
                h.max_ns as f64 / 1e6,
                h.n
            )
        };
        logi!(
            "display: DRM stages ms p50/p95/max (samples): post->dequeue {}, dequeue->copy {}, pixel copy {}, \
               post->prepared {}",
            fmt(&self.mailbox),
            fmt(&self.before_copy),
            fmt(&self.pixel_copy),
            fmt(&self.post_to_prepare)
        );
    }
}

/// One damage tile's side, in source pixels: 64 x 64 (16 KiB of B,G,R,X). A cursor or a clock covers a tile or two;
/// at the 1440 x 3120 panel that is 23 x 49 = 1127 hashes (9 KiB), at the 720 x 1560 upscale source 12 x 25 = 300
/// (2.4 KiB). A larger tile would copy 4x more per small change; a smaller one would produce more rectangles before
/// the 8-rectangle cap folds them into the whole frame.
const DAMAGE_TILE: u32 = 64;

/// Active-motion gap threshold (40 ms = >=25 Hz animation/scroll bursts) and consecutive frames to bypass tile
/// hashing once a full-frame animation is detected, avoiding a redundant full-scanout read before every parallel copy.
const MOTION_GAP_US: i64 = 40_000;
const MOTION_BYPASS_FRAMES: u8 = 24;

/// The copy thread's tile baseline: the hashes of the frame last put on the panel, and the geometry they belong to.
/// The guest's flush rectangle is only a hint (SurfaceFlinger flushes the whole scanout for a moving clock), so the
/// frame is compared tile by tile against this baseline instead (fanned across `COPY_POOL`'s 4 threads). During
/// sustained full-frame animations (`>= 50%` of pixels changing at `< 40 ms` cadence), tile hashing is bypassed for
/// up to [`MOTION_BYPASS_FRAMES`] frames so active 120 Hz frames go straight to the 4-thread parallel copy without
/// reading the scanout twice. Memory: one u64 per tile (9 KiB at the S24 Ultra's panel, 2.4 KiB at 720x1560).
struct DamageTrack {
    w: u32,
    h: u32,
    stride: u32,
    tiles_x: u32,
    tiles_y: u32,
    /// Tile hashes of the frame now on the panel; `valid` says whether they describe it.
    baseline: Vec<u64>,
    /// This frame's tile hashes (`blob_tile_hashes` accumulates into it; zeroed before every frame).
    scratch: Vec<u64>,
    /// The `Drm::damage_epoch` the baseline belongs to.
    epoch: u64,
    /// False: the frame on the panel is not the one `baseline` describes (a first frame, a resolution change, a sync
    /// frame, a bypassed motion frame, a failed hash or copy): the next frame is copied whole.
    valid: bool,
    /// Remaining consecutive active-motion frames that bypass tile hashing and go straight to parallel copy.
    motion_bypass: u8,
    /// Timestamp (`now_us()`) of the previous frame handled by this tracker (0 before first frame).
    last_frame_us: i64,
}

impl DamageTrack {
    fn new() -> DamageTrack {
        DamageTrack {
            w: 0,
            h: 0,
            stride: 0,
            tiles_x: 0,
            tiles_y: 0,
            baseline: Vec::new(),
            scratch: Vec::new(),
            epoch: 0,
            valid: false,
            motion_bypass: 0,
            last_frame_us: 0,
        }
    }

    /// Sizes the tile grid for a `w` x `h` frame of `stride` bytes. True when that is the same geometry as the
    /// baseline (which `valid` then says whether it can be compared with); any other geometry starts over, and the
    /// caller copies the whole frame.
    fn prepare(&mut self, w: u32, h: u32, stride: u32) -> bool {
        if w == 0 || h == 0 || u64::from(stride) < u64::from(w) * 4 {
            return false;
        }
        if (w, h, stride) == (self.w, self.h, self.stride) {
            return true;
        }
        self.w = w;
        self.h = h;
        self.stride = stride;
        self.tiles_x = w.div_ceil(DAMAGE_TILE);
        self.tiles_y = h.div_ceil(DAMAGE_TILE);
        let n = (self.tiles_x * self.tiles_y) as usize;
        self.baseline.clear();
        self.baseline.resize(n, 0);
        self.scratch.clear();
        self.scratch.resize(n, 0);
        self.valid = false;
        self.motion_bypass = 0;
        false
    }

    /// Decides whether this frame should run parallel tile hashing (`true`) or bypass directly to the 4-thread
    /// parallel copy (`false`) because an active full-frame animation is in progress. Returns `(should_hash, gap_us)`.
    fn begin_frame(&mut self, now_us: i64) -> (bool, i64) {
        let gap_us = if self.last_frame_us > 0 { now_us.saturating_sub(self.last_frame_us) } else { i64::MAX };
        self.last_frame_us = now_us;
        if self.motion_bypass > 0 && gap_us < MOTION_GAP_US {
            self.motion_bypass -= 1;
            return (false, gap_us);
        }
        self.motion_bypass = 0;
        (true, gap_us)
    }

    /// Updates active-motion bypass after a valid tile diff: when at least half of the frame changed during an active
    /// burst (`gap_us < MOTION_GAP_US`), bypass tile hashing for the next [`MOTION_BYPASS_FRAMES`] frames so 120 Hz
    /// animations avoid double-reading the scanout; otherwise stay in tile-diff mode for idle skipping / partial copy.
    fn note_diff(&mut self, gap_us: i64, damage: &DamageSet) {
        let total = u64::from(self.w) * u64::from(self.h);
        if total == 0 || gap_us >= MOTION_GAP_US {
            self.motion_bypass = 0;
            return;
        }
        let changed: u64 = damage.rects().iter().map(|&(_, _, w, h)| u64::from(w) * u64::from(h)).sum();
        if changed.saturating_mul(2) >= total {
            self.motion_bypass = MOTION_BYPASS_FRAMES;
        } else {
            self.motion_bypass = 0;
        }
    }

    /// The tiles that differ from the baseline, as rectangles (empty: the frame is unchanged and can be skipped).
    fn diff(&self) -> DamageSet {
        changed_tiles(&self.baseline, &self.scratch, self.tiles_x, self.tiles_y, DAMAGE_TILE, self.w, self.h)
    }

    /// A fallback can invalidate even a matching tile baseline while the copy worker hashes.
    fn damage_at_epoch(&self, epoch: u64, candidate: DamageSet, full: DamageSet) -> DamageSet {
        if self.valid && self.epoch == epoch {
            candidate
        } else {
            full
        }
    }

    /// This frame is on the panel now (or is the one its buffer will show next): it becomes the baseline.
    fn commit(&mut self, epoch: u64) {
        self.baseline.copy_from_slice(&self.scratch);
        self.epoch = epoch;
        self.valid = true;
    }

    fn invalidate(&mut self) {
        self.valid = false;
    }
}

#[derive(Default)]
enum DrmGpuBlit {
    #[default]
    Unopened,
    Ready(Box<DrmGpuImports>),
    Disabled,
}

struct DrmGpuImports {
    worker: blit_worker::Worker,
    destinations: Vec<u32>,
    sources: Vec<(crate::virtio_gpu::BlobEntries, u64, usize)>,
}

impl DrmGpuBlit {
    fn copy(&mut self, d: &Display, job: &DrmJob, view: &Frame, rect: Rect, target: BlitTarget) -> bool {
        if matches!(self, Self::Disabled) || job.size != (view.width, view.height) {
            return false;
        }
        let (ram_fd, phys, size) = {
            let c = client(d);
            (c.ram_fd, c.ram_phys, c.ram_size)
        };
        let Some((offset, src_bytes)) =
            drm_blit_layout(job.size, job.size, job.offset, job.stride, job.entries.iter().map(|e| e.length))
        else {
            return false;
        };
        if ram_fd < 0 {
            return false;
        }
        let Some(dst_bytes) = drm_frame_span(job.size, 0, view.stride, target.len) else {
            return false;
        };
        if matches!(self, Self::Unopened) {
            match blit_worker::Worker::open(&d.runtime) {
                Ok(worker) => {
                    *self =
                        Self::Ready(Box::new(DrmGpuImports { worker, destinations: Vec::new(), sources: Vec::new() }));
                }
                Err(why) => {
                    logi!("display: DRM GPU blit unavailable ({why}); using CPU copy");
                    *self = Self::Disabled;
                    return false;
                }
            }
        }
        let Self::Ready(dev) = self else { return false };
        let result = (|| {
            let dst = if let Some(i) = dev.destinations.iter().position(|fb| *fb == target.fb) {
                i
            } else {
                let i = dev.destinations.len();
                if i == blit_wire::SLOTS {
                    return Err("too many KMS buffers for Vulkan worker".into());
                }
                let fd =
                    kms::export_buffer(target.drm_fd, target.handle).map_err(|e| format!("KMS PRIME export: {e}"))?;
                dev.worker.import(fd, dst_bytes, i, false)?;
                dev.destinations.push(target.fb);
                i
            };
            let src = if let Some(i) = dev
                .sources
                .iter()
                .position(|(entries, bytes, _)| *bytes == src_bytes && Arc::ptr_eq(entries, &job.entries))
            {
                dev.sources.remove(i).2
            } else {
                let i = if dev.sources.len() == blit_wire::SOURCE_SLOTS {
                    dev.sources.remove(0).2
                } else {
                    dev.sources.len()
                };
                let fd = crate::gpu3d::udmabuf_for_scanout(ram_fd, phys, size, &job.entries)
                    .map_err(|e| format!("guest DMA-BUF: {e}"))?;
                dev.worker.import(fd, src_bytes, i, true)?;
                i
            };
            dev.worker.copy(src, dst, rect, offset, job.stride, view.stride)?;
            dev.sources.push((job.entries.clone(), src_bytes, src));
            Ok::<(), String>(())
        })();
        if let Err(why) = result {
            logi!("display: DRM GPU blit failed ({why}); using CPU copy");
            *self = Self::Disabled;
            return false;
        }
        true
    }
}

/// Last visible pixel's exclusive byte position. The Vulkan buffer needs
/// this much addressable data, not unused padding at the end of the DMA-BUF.
fn drm_frame_span((width, height): (u32, u32), offset: u32, pitch: u32, allocated: u64) -> Option<u64> {
    let row = width.checked_mul(4)?;
    if row == 0
        || height == 0
        || pitch < row
        || (offset | pitch) & 3 != 0
        || allocated > u64::from(blit_wire::MAX_BYTES)
    {
        return None;
    }
    let span =
        (u64::from(height - 1) * u64::from(pitch)).checked_add(u64::from(offset))?.checked_add(u64::from(row))?;
    (span <= allocated).then_some(span)
}

/// Admit only a native-resolution 32-bit scanout that fits in a single bounded buffer. The DRM mailbox accepts
/// only the byte layout shared by BGRX8 and BGRA8; the KMS XRGB framebuffer ignores the alpha byte.
fn drm_blit_layout(
    panel: (u32, u32),
    size: (u32, u32),
    offset: u64,
    stride: u32,
    lengths: impl IntoIterator<Item = u32>,
) -> Option<(u32, u64)> {
    if size != panel {
        return None;
    }
    let offset = u32::try_from(offset).ok()?;
    let len = lengths.into_iter().try_fold(0u64, |sum, n| sum.checked_add(u64::from(n)))?;
    Some((offset, drm_frame_span(size, offset, stride, len)?))
}

/// The DRM copy thread: takes the posted frame (asleep on drm_job_posted while there is none), copies it into the
/// panel's next buffer (fanning large rectangles across a persistent 4-strip copy pool: `xh-drm-copy` + `xh-drm-cp1..3`,
/// all non-realtime `SCHED_OTHER` with UI `uclamp.min`) and puts that on the panel (drm_frame_locked), then answers
/// the guest's flush. The copy's 10 s line is the GPU device's own
/// (`display: 10 s: flushes N, copy mean X us max Y us (Z MiB)`).
///
/// Damage tracking (`DamageTrack`, `DAMAGE_TILE`): each frame's tiles are hashed from the guest's pages and compared
/// with the frame on the panel, so a frame that changes nothing is not copied and not flipped, and one that changes a
/// clock copies the tiles of the clock, not the guest's whole-frame flush rectangle. The dirty buffers still take the
/// union of the damage since each was last written (Chain::stale), so a buffer that missed earlier frames is brought
/// up to date.
fn drm_copy_main() {
    let Some(d) = DISPLAY.get() else { return };
    let Some(m) = d.drm.as_ref() else { return };
    crate::virtio_gpu::drm_copy_init();
    let mut note = crate::virtio_gpu::FlushNote::default();
    let mut gpu = if d.drm_gpu_blit { DrmGpuBlit::default() } else { DrmGpuBlit::Disabled };
    let (mut gpu_bytes, mut gpu_us) = (0u64, 0u64);
    let mut damage_note_at = now_us();
    let mut stages = DrmCopyStages::default();
    let mut track = DamageTrack::new();
    let (output_w, output_h) = lock_drm(m).view_size(&d.frame);
    let (mut jobs, mut superseded, mut queued_bytes, mut copied_bytes, mut prepared, mut skipped, mut frame_bytes) =
        (0u64, 0u64, 0u64, 0u64, 0u64, 0u64, 0u64);
    loop {
        let (gen, job) = {
            let mut q = d.drm_job.lock().unwrap_or_else(|e| e.into_inner());
            loop {
                if q.closed {
                    return;
                }
                if let Some(j) = q.take() {
                    break j;
                }
                q = d.drm_job_posted.wait(q).unwrap_or_else(|e| e.into_inner());
            }
        };
        let t0 = now_us();
        if t0.saturating_sub(damage_note_at) >= 10_000_000 {
            if jobs != 0 {
                let pct =
                    if frame_bytes == 0 { 0.0 } else { (copied_bytes + gpu_bytes) as f64 * 100.0 / frame_bytes as f64 };
                logi!(
                    "display: drm damage: {jobs} copy jobs ({superseded} superseded after dequeue), \
                     queued damage {queued_bytes} bytes, CPU copied {copied_bytes} bytes, GPU copied {gpu_bytes} bytes \
                     in {gpu_us} us, {prepared} frames prepared, damage: {pct:.1}% copied, {skipped} frames skipped"
                );
                stages.note();
            }
            stages = DrmCopyStages::default();
            damage_note_at = t0;
            (jobs, superseded, queued_bytes, copied_bytes, prepared, skipped, frame_bytes, gpu_bytes, gpu_us) =
                (0, 0, 0, 0, 0, 0, 0, 0, 0);
        }
        jobs += 1;
        stages.dequeued(job.posted_us, t0);
        let full_bytes = u64::from(output_w) * u64::from(output_h) * 4;
        queued_bytes += job
            .damage
            .rects()
            .iter()
            .map(|&rect| {
                let (_, _, w, h) = clip_to(&d.frame, rect);
                u64::from(w) * u64::from(h) * 4
            })
            .sum::<u64>();
        let writer = d.drm_write.lock().unwrap_or_else(|e| e.into_inner());
        let current = d.drm_job.lock().unwrap_or_else(|e| e.into_inner()).is_current(gen);
        if !current {
            // A newer frame superseded this popped job before we acquired drm_write: keep its damage for subsequent
            // buffers, never draw stale pixels over the newer frame, and retire its flush cleanly.
            lock_drm(m).chain.damage_many(job.damage.rects());
            superseded += 1;
            drop(writer);
            if !job.acked {
                crate::frame_path::answered((now_us() - job.posted_us).max(0) as u64);
                (job.done)(job.seq);
            }
            continue;
        }
        let full = DamageSet::full(output_w, output_h);
        let mut candidate = full;
        let mut hashed = false;
        let trackable =
            job.size == (d.frame.width, d.frame.height) && u64::from(job.stride) >= u64::from(job.size.0) * 4;
        if trackable {
            let same_geometry = track.prepare(job.size.0, job.size.1, job.stride);
            let (do_hash, gap_us) = track.begin_frame(t0);
            if do_hash {
                track.scratch.fill(0);
                hashed = crate::virtio_gpu::blob_tile_hashes(
                    &job.entries,
                    job.offset,
                    job.stride,
                    job.size,
                    DAMAGE_TILE,
                    &mut track.scratch,
                );
                if same_geometry && track.valid && hashed {
                    candidate = track.diff();
                    track.note_diff(gap_us, &candidate);
                }
            }
        } else {
            // Not the frame the tile grid describes (another resolution, a stride that cannot hold it): copy it all
            // and start the baseline over with the next frame of this size.
            track.invalidate();
        }
        // Read the epoch after hashing: the flip thread can switch to DIRTYFB and mark the front buffer stale
        // without taking drm_write. A stale baseline must force a full repair, even for identical pixels.
        let (epoch, damage) = {
            let drm = lock_drm(m);
            (drm.damage_epoch, track.damage_at_epoch(drm.damage_epoch, candidate, full))
        };
        if damage.is_empty() {
            // Nothing on the panel changes: no copy, no KMS commit, no dma-buf framebuffer made. The guest's flush is
            // still answered, and the flush is still counted (with no bytes copied).
            skipped += 1;
            drop(writer);
            let done_us = now_us();
            note.note((done_us - t0).max(0) as u64, 0);
            if !job.acked {
                crate::frame_path::answered((done_us - job.posted_us).max(0) as u64);
                (job.done)(job.seq);
            }
            continue;
        }
        // The window's percentage is of the frames presented (a skipped one copied nothing and has no share).
        frame_bytes += full_bytes;
        let gpu_bytes_before = gpu_bytes;
        let mut bytes = 0u64;
        let mut copy_time: Option<(i64, i64)> = None;
        let ok = drm_frame_locked(d, m, &writer, damage, true, &mut |view, (x, y, w, h), target| {
            let begin = now_us();
            if let Some(target) = target {
                if gpu.copy(d, &job, view, (x, y, w, h), target) {
                    let end = now_us();
                    copy_time = Some((copy_time.map_or(begin, |(first, _)| first), end));
                    gpu_bytes += u64::from(w) * u64::from(h) * 4;
                    gpu_us += (end - begin).max(0) as u64;
                    return true;
                }
            }
            let ok =
                crate::virtio_gpu::blob_rows_bgrx(&job.entries, job.offset, job.stride, job.size, [x, y, w, h], view);
            let end = now_us();
            copy_time = Some(match copy_time {
                Some((first, _)) => (first, end),
                None => (begin, end),
            });
            if ok {
                bytes += u64::from(w) * u64::from(h) * 4;
            }
            ok
        });
        copied_bytes += bytes;
        prepared += u64::from(ok);
        if ok {
            if hashed {
                track.commit(epoch);
            } else {
                track.invalidate();
            }
        } else {
            track.invalidate();
        }
        drop(writer);
        let done_us = now_us();
        if let (true, Some((copy_begin, copy_end))) = (ok, copy_time) {
            stages.prepared(job.posted_us, t0, copy_begin, copy_end, done_us);
        }
        note.note((done_us - t0).max(0) as u64, bytes + (gpu_bytes - gpu_bytes_before));
        if !job.acked {
            crate::frame_path::answered((done_us - job.posted_us).max(0) as u64);
            (job.done)(job.seq);
        }
    }
}

/// DIRTYFB of the rectangle of buffer `target` (the frame's coordinates, centred as Drm::view places them).
fn drm_dirty(d: &Display, drm: &Drm, target: usize, (x, y, w, h): (u32, u32, u32, u32)) {
    let (width, height) = drm.view_size(&d.frame);
    let mut clip = drm_dirty_clip(drm.w, drm.h, width, height, (x, y, w, h));
    let mut dirty = kms::FbDirty {
        fb_id: drm.bufs[target].fb,
        clips_ptr: &mut clip as *mut _ as u64,
        num_clips: 1,
        ..Default::default()
    };
    kms::call(drm.fd.as_raw_fd(), kms::DIRTYFB, &mut dirty);
}

// ---- the start ---------------------------------------------------------------------------------------------------------
/// The socket first: the helper that reports the panel's mode connects to it before the frame has a size.
fn shm_listen(c: &Config) -> Result<(Option<OwnedFd>, String), ()> {
    if c.session.is_empty() {
        return Ok((None, String::new())); // no session folder: nobody to connect
    }
    let path = format!("{}/display.sock", c.session);
    if path.len() >= 108 {
        loge!("display: session path too long for a socket");
        return Err(());
    }
    match dsys::seqpacket_listen(std::path::Path::new(&path)) {
        Ok(fd) => Ok((Some(fd), path)),
        Err(e) => {
            loge!("display: {}: {}", path, e);
            Err(())
        }
    }
}

/// Opens the back end and sizes the frame: what is configured, else the mode the display helper reports
/// (surfaceflinger's, after its --takeover has asked for the native one), else the largest of the built-in panel's DRM
/// modes, else panel-fallback= (1440x3120 at 120 Hz, the Galaxy S24 Ultra's). With the KMS back end, the mode that was
/// set. Returns the guest's frame: width, height, refresh rate.
pub fn init(c: &Config) -> Result<(u32, u32, u32), Failed> {
    let backend = c.display;
    let drm = if backend == DisplayBackend::Drm { Some(drm_init(c).map_err(|_| Failed)?) } else { None };
    let (listen, socket_path) =
        if backend == DisplayBackend::Shm { shm_listen(c).map_err(|_| Failed)? } else { (None, String::new()) };
    // Only a session reads the host's panel: a bench run's host display is somebody's monitor.
    let session = c.mode == Mode::Takeover;
    let pinned = c.width != 0 && c.height != 0 && c.hz != 0;
    let mut first_client = None;
    let mut first_flags = 0;
    let (panel, reported, known) = if let Some(d) = drm.as_ref() {
        (Some(PanelMode { width: d.w, height: d.h, hz: kms::mode_hz(&d.mode) }), false, true)
    } else if session && pinned && backend == DisplayBackend::Shm {
        // The configured mode needs no panel, but the session still waits for the helper (bounded, as below): that wait
        // is the time Android takes to free what the switch stopped, and session.rs refreshes ram=auto right after
        // this. Without it the refresh came 0.5 s too early on the S25 Ultra's 832x1802 row (0.1.53-s25u.19: the
        // guest kept 3584 MiB, where every session that waited got 5376-5632 MiB) and iOS ran out of memory.
        if let Some((_, flags)) = helper_report(listen.as_ref(), &mut first_client) {
            first_flags = flags;
        }
        (None, false, false)
    } else if session && !pinned {
        let report =
            if backend == DisplayBackend::Shm { helper_report(listen.as_ref(), &mut first_client) } else { None };
        match report {
            Some((Some(p), flags)) => {
                first_flags = flags;
                (Some(p), true, true)
            }
            unknown => {
                if let Some((None, flags)) = unknown {
                    first_flags = flags;
                    logi!("display: helper did not know the panel dimensions; checking DRM");
                }
                let treble = c.hw.backend(onebridges::hw::Bridge::Display, onebridges::hw::Backend::Unset)
                    == onebridges::hw::Backend::Treble;
                let native = panel_native(treble);
                (native, false, native.is_some())
            }
        }
    } else {
        (None, false, false)
    };
    let mode = c.display_mode(if known { panel.as_ref() } else { None });
    let format = c.display_format.pixels();
    let bpp = pixels::bpp(format);
    let (width, height) = (mode.width, mode.height);
    let stride = width * bpp;
    let bytes = stride as usize * height as usize;
    let (shm, shm_map, heap, pixels) = if backend == DisplayBackend::Shm {
        let made =
            dsys::memfd("xnuhost-frame", bytes).and_then(|fd| Map::new(fd.as_fd(), bytes, true).map(|m| (fd, m)));
        match made {
            Ok((fd, map)) => {
                let p = NonNull::new(map.as_ptr() as *mut u8).ok_or(Failed)?;
                (Some(fd), Some(map), None, p)
            }
            Err(e) => {
                loge!("display: shared frame: {}", e);
                return Err(Failed);
            }
        }
    } else {
        let mut heap = vec![0u8; bytes.max(1)].into_boxed_slice();
        let p = NonNull::new(heap.as_mut_ptr()).ok_or(Failed)?;
        (None, None, Some(heap), p)
    };
    // SAFETY: the memfd's map (or the heap buffer) is kept in the Display, which lives for the process's life.
    let frame = unsafe { Frame::new(pixels, bytes, width, height, stride, format) };
    let drm_fit = drm.as_ref().is_some_and(|drm| drm.needs_fit(&frame));
    if let Some(drm) = drm.as_ref().filter(|_| drm_fit) {
        logi!(
            "display: DRM CPU fit: {}x{} guest into native {}x{} panel; transfer-only GPU blit does not scale",
            width,
            height,
            drm.w,
            drm.h
        );
    }
    let display = Display {
        backend,
        frame,
        shm,
        _shm_map: shm_map,
        _heap: heap,
        listen,
        socket_path,
        direct_enabled: c.display_direct,
        serial_post: c.display_post_serial,
        present_ahb: c.display_present_ahb,
        ack_send: c.display_ack_send,
        drm_gpu_blit: c.display_drm_gpu_blit && !drm_fit && c.session_mode == config::SessionMode::Takeover,
        drm_fit,
        drm_fit_state: Mutex::new(FitState::default()),
        runtime: c.runtime.clone(),
        headless: AtomicBool::new(false),
        drm_wake: drm.as_ref().and_then(|_| {
            // SAFETY: a new eventfd of ours, owned from here on.
            let fd = unsafe { libc::eventfd(0, libc::EFD_CLOEXEC | libc::EFD_NONBLOCK) };
            // SAFETY: fd is open and ours alone.
            (fd >= 0).then(|| unsafe { <OwnedFd as std::os::fd::FromRawFd>::from_raw_fd(fd) })
        }),
        drm: drm.map(Mutex::new),
        drm_flipped: Condvar::new(),
        drm_write: Mutex::new(()),
        drm_job: Mutex::new(DrmQueue::default()),
        drm_job_posted: Condvar::new(),
        client: Mutex::new(Client {
            fd: None,
            gen: 0,
            direct: false,
            memory: false,
            ram_fd: -1,
            ram_phys: 0,
            ram_size: 0,
            table: None,
            out: Vec::with_capacity(OUTSTANDING),
            stats: Stats::default(),
        }),
    };
    if DISPLAY.set(display).is_err() {
        loge!("display: shared frame: {}", "already made");
        return Err(Failed);
    }
    let d = DISPLAY.get().unwrap();
    if d.drm.is_some() {
        for (name, main) in [("xh-drm-flip", drm_events_main as fn()), ("xh-drm-copy", drm_copy_main)] {
            if d.drm_fit && name == "xh-drm-copy" {
                continue;
            }
            if std::thread::Builder::new().name(name.into()).spawn(main).is_err() {
                loge!("display: thread {}: {}", name, std::io::Error::last_os_error());
                return Err(Failed);
            }
        }
    }
    if backend == DisplayBackend::Shm {
        if let Some(fd) = first_client.take() {
            helper_attach(d, fd, first_flags);
        }
        if d.listen.is_some() && std::thread::Builder::new().spawn(accept_main).is_err() {
            loge!("display: shared frame: {}", std::io::Error::last_os_error());
            return Err(Failed);
        }
    }
    if pinned && session {
        logi!("display: the mode is the configured one (width, height, hz); the panel's was not asked for");
    } else if reported {
        let p = panel.unwrap();
        logi!("display: the display helper reports the panel at {}x{}, {} Hz", p.width, p.height, p.hz);
    } else if known {
        let p = panel.unwrap();
        logi!("display: the built-in panel's largest DRM mode is {}x{} at {} Hz", p.width, p.height, p.hz);
    } else {
        let fallback = c.panel_fallback();
        logi!(
            "display: the panel's modes were not read ({}): {}x{} at {} Hz assumed ({})",
            if session {
                "no helper's report and no connected built-in panel in /dev/dri/card0"
            } else {
                "a bench run"
            },
            fallback.width,
            fallback.height,
            fallback.hz,
            if c.panel_fallback.is_some_and(|m| m.width != 0) {
                "panel-fallback="
            } else {
                "the S24 Ultra's; panel-fallback= sets another phone's"
            }
        );
    }
    let points = |n: u32| n.checked_div(c.scale).unwrap_or(0);
    logi!(
        "display: {}, guest frame {}x{} at {} Hz, @{}x ({}x{} points)",
        c.display.as_str(),
        width,
        height,
        mode.hz,
        c.scale,
        points(width),
        points(height)
    );
    logi!(
        "display: the frame's pixels: {}, {} bytes a pixel, stride {} (display-format={})",
        pixels::name(format),
        bpp,
        stride,
        if format == pixels::RGBA16F { "rgba16f" } else { "bgrx" }
    );
    Ok((width, height, mode.hz))
}

static DROPPED: AtomicU32 = AtomicU32::new(0);

/// The rectangle changed (already copied into the frame).
pub fn flush(x: u32, y: u32, w: u32, h: u32) {
    crate::input::frame_shown(); // input.rs's touch-to-frame measurement
    let Some(d) = DISPLAY.get() else { return };
    if let Some(m) = d.drm.as_ref() {
        let frame = d.frame;
        let fit = {
            let drm = lock_drm(m);
            drm.needs_fit(&frame).then(|| drm.full(&frame))
        };
        if let Some(full) = fit {
            drm_sync_frame(d, m, full, &mut |view, _| {
                let mut fit = d.drm_fit_state.lock().unwrap_or_else(|e| e.into_inner());
                let start = now_us();
                let written = copy_fitted_shadow(&frame, view, &mut fit.scratch);
                if written {
                    if let Some(window) = fit.stats.record(start, now_us(), (view.width, view.height)) {
                        window.note();
                    }
                }
                written
            });
        } else {
            drm_sync_frame(d, m, (x, y, w, h), &mut |view, r| copy_frame(&frame, view, r));
        }
    }
    if d.backend != DisplayBackend::Shm {
        return;
    }
    let mut dropped_helper = false;
    {
        let mut c = client(d);
        c.stats.copies += 1;
        let Some(fd) = c.fd.as_ref() else { return };
        // Only a helper that is gone loses its socket. A full queue (EAGAIN) or a passing shortage (ENOBUFS, ENOMEM) drops
        // this flush only: the next one names the damage again. On 2026-11-12 (15:35 session) the helper's socket was
        // closed after 7 frames with no line saying why, and the panel stayed dark while iOS drew.
        let m = Message::new(Kind::Flush, x, y, w, h);
        match m.send(fd.as_fd(), &[], libc::MSG_DONTWAIT) {
            Ok(()) => {}
            Err(Errno(e)) if e == libc::EAGAIN || e == libc::EINTR => {}
            Err(e @ Errno(libc::EPIPE | libc::ECONNRESET | libc::ENOTCONN)) => {
                logi!("display: the helper's socket is gone ({}): closed", e);
                c.drop_helper(); // its reader answers for its frames
                d.headless.store(true, Ordering::Release);
                dropped_helper = true;
            }
            Err(e) => {
                let n = DROPPED.fetch_add(1, Ordering::Relaxed);
                if n.is_multiple_of(1000) {
                    logi!("display: a flush to the helper failed ({}): dropped, the socket kept ({} so far)", e, n + 1);
                }
            }
        }
    }
    if dropped_helper {
        crate::gpu3d_kgsl::quiesce();
    }
}

/// The socket removed, the active helper socket shut down, the DRM copy/flip threads woken to exit, and the DRM master
/// given back.
pub fn close() {
    let Some(d) = DISPLAY.get() else { return };
    d.headless.store(true, Ordering::Release);
    if let Some(listen) = d.listen.as_ref() {
        // SAFETY: shuts the listening socket down (the accept thread's accept returns), its descriptor kept.
        unsafe { libc::shutdown(listen.as_raw_fd(), libc::SHUT_RDWR) };
        let _ = std::fs::remove_file(&d.socket_path);
    }
    // Shut down any active SHM display helper socket so `oneios-display` receives EOF immediately (even while
    // `reader_main` still holds its cloned fd) and retire all outstanding posted frames.
    let mut done = Taken::new();
    {
        let mut c = client(d);
        if let Some(fd) = c.fd.as_ref() {
            // SAFETY: shuts the helper's socket down so both peer and reader_main wake immediately.
            unsafe { libc::shutdown(fd.as_raw_fd(), libc::SHUT_RDWR) };
        }
        c.take_done(u64::MAX, 0, &mut done, true);
        c.drop_helper();
    }
    done.answer();
    if let Some(drm) = d.drm.as_ref() {
        let pending_job = d.drm_job.lock().unwrap_or_else(|e| e.into_inner()).close();
        d.drm_job_posted.notify_all();
        if let Some(old) = pending_job {
            if !old.acked {
                (old.done)(old.seq);
            }
        }
        {
            let mut drm = drm.lock().unwrap_or_else(|e| e.into_inner());
            drm.closed = true;
            drm.chain.clear_inflight();
            let deadline = now_us() + FLIP_WAIT_MS as i64 * 1000;
            while drm.chain.submitting.is_some() {
                let left = deadline - now_us();
                if left <= 0 {
                    break;
                }
                drm = d
                    .drm_flipped
                    .wait_timeout(drm, std::time::Duration::from_micros(left as u64))
                    .unwrap_or_else(|e| e.into_inner())
                    .0;
            }
            if let Some(vrr) = drm.panel_vrr.as_mut() {
                vrr.restore();
            }
            kms::call::<u8>(drm.fd.as_raw_fd(), kms::DROP_MASTER, std::ptr::null_mut());
        }
        d.drm_flipped.notify_all();
        drm_wake_flip_thread(d);
    }
}

#[cfg(test)]
mod tests;
