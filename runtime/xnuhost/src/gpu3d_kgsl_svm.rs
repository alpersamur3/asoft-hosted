// SPDX-License-Identifier: MIT
//! Pure-Rust virtio-gpu 3D DRM native context (`msm` protocol) renderer over Linux 4.14/4.19 KGSL SVM
//! (`KGSL_MEMFLAGS_USE_CPU_MAP`).
//!
//! Enables full Metal/Turnip 3D acceleration on stock Android 4.14/4.19 Qualcomm kernels (such as Xiaomi Mi A3 /
//! SM6125 Adreno 610v1) that lack `/dev/udmabuf`, `/dev/dma_heap/system`, and `KGSL_MEMFLAGS_VBO`:
//! - Each BO is allocated with `IOCTL_KGSL_GPUMEM_ALLOC_ID(KGSL_MEMFLAGS_USE_CPU_MAP)` and `mmap`'d at the exact
//!   guest-chosen GPU virtual address inside the context's disjoint VA slice, pinning `GPU VA == CPU VA` (SVM).
//! - Guest RAM pages (`Entry` segments) and KGSL SVM mappings stay coherent via 64-byte unrolled `u64` page-diff
//!   uploads (with 64 KiB-coalesced `TO_GPU` cache flushes) before `IOCTL_KGSL_GPU_COMMAND` and page-diff downloads on
//!   the background fence waiter thread strictly BEFORE retiring the virtio-gpu fence. Transfers above 1 MiB fan out
//!   in 1 MiB chunks across a persistent 4-thread [`SyncPool`] (`kgsl-svm-sync-0..3`); `KGSL_MEMFLAGS_IOCOHERENT`
//!   skips `sync_cache` ioctls when accepted by the kernel. Non-mappable private BOs and `GEM_SET_NAME("idl")`
//!   cache-idle BOs skip host copies completely, and `MSM_BO_GPU_READONLY` / `GEM_SET_NAME("ro")` BOs skip downloads.
//! - Cross-context shared BOs (`BLOB_GUEST` display surfaces / IOSurfaces and multi-context attached BOs) flush
//!   in-flight submits before re-uploading so writers' pixels are always visible to readers across contexts.
//! - VA unmaps (`GEM_SET_IOVA(0)`, `detach`, `unref`) are deferred while submits are in-flight and flushed on demand
//!   before reusing an overlapping VA range so `MAP_FIXED_NOREPLACE` never collides.
pub mod fences;
pub mod uapi;

use std::collections::{HashMap, HashSet};
use std::os::fd::RawFd;
use std::sync::atomic::{AtomicU32, AtomicU64, AtomicUsize, Ordering};
use std::sync::{Arc, Condvar, Mutex, MutexGuard};
use std::thread::JoinHandle;

use xh_core::bytes::le;
use xh_core::thread::lock;

use crate::gpu3d::{self, Entry, Errno, Gpu3d, LogFn, Pool, Retire, POOL_GUARD};
use fences::{WaitJob, Waiter};
use uapi::*;

const PAGE_SIZE: u64 = 4096;
const HDR: usize = 16; // sizeof(struct vdrm_ccmd_req)
const PENDING_MAX: usize = 1 << 16;
const DEFAULT_SLICE_SIZE: u64 = 256 << 20;
const MIN_SLICE_SIZE: u64 = 64 << 20;
const MAX_SLICES: usize = 32;
const MAX_PRIORITIES: u32 = 1;
const IOC_OUT: u32 = 2 << 30;
const MAX_IOCTL_PAYLOAD: usize = 128;
const MAX_QUERY_LEN: usize = 4096;
const SYNC_CHUNK: usize = 4096;
const SYNC_WORKERS: usize = 4;
const CHUNK_BYTES: u64 = 1 << 20;
const COALESCE_GAP: u64 = 64 << 10;
const MSM_PREP_NOSYNC: u32 = 0x04;
/// Host `MemAvailable` kept free of SVM buffers: an allocation that would leave less is refused (`ENOMEM`) so the
/// guest's client loses its GPU device instead of the host running out of memory (`docs/gpu.md` 2.4e).
const HOST_FLOOR: u64 = 128 << 20;
/// `MemAvailable` is read again after this many bytes of SVM allocations, or after [`ROOM_RECHECK_US`].
const ROOM_RECHECK_BYTES: u64 = 32 << 20;
const ROOM_RECHECK_US: u64 = 1_000_000;

/// Minimum wire length of each `MSM_CCMD_*` request (indexed by `cmd`).
const CCMD_REQ_SIZE: [usize; 12] = [
    0,  // 0: invalid
    16, // 1: MSM_CCMD_NOP
    20, // 2: MSM_CCMD_IOCTL_SIMPLE
    40, // 3: MSM_CCMD_GEM_NEW
    32, // 4: MSM_CCMD_GEM_SET_IOVA (hdr 16 + iova 8 + res_id 4 + tail pad 4)
    24, // 5: MSM_CCMD_GEM_CPU_PREP
    24, // 6: MSM_CCMD_GEM_SET_NAME
    36, // 7: MSM_CCMD_GEM_SUBMIT
    32, // 8: MSM_CCMD_GEM_UPLOAD
    28, // 9: MSM_CCMD_SUBMITQUEUE_QUERY
    24, // 10: MSM_CCMD_WAIT_FENCE
    24, // 11: MSM_CCMD_SET_DEBUGINFO
];

const CCMD_NAMES: [&str; 12] = [
    "INVALID",
    "NOP",
    "IOCTL_SIMPLE",
    "GEM_NEW",
    "GEM_SET_IOVA",
    "GEM_CPU_PREP",
    "GEM_SET_NAME",
    "GEM_SUBMIT",
    "GEM_UPLOAD",
    "SUBMITQUEUE_QUERY",
    "WAIT_FENCE",
    "SET_DEBUGINFO",
];

fn now_us() -> u64 {
    xh_core::time::monotonic_ns() / 1000
}

fn align_up_page(size: u64) -> Option<u64> {
    Some(size.checked_add(PAGE_SIZE - 1)? & !(PAGE_SIZE - 1))
}

fn ranges_overlap(a_start: u64, a_len: u64, b_start: u64, b_len: u64) -> bool {
    if a_len == 0 || b_len == 0 {
        return false;
    }
    let a_end = a_start.saturating_add(a_len);
    let b_end = b_start.saturating_add(b_len);
    a_start < b_end && b_start < a_end
}

/// Logs renderer errors concisely: the first 64, then every 1000th.
macro_rules! err {
    ($s:expr, $($arg:tt)*) => {{
        let k = $s.errors.fetch_add(1, Ordering::Relaxed);
        if k < 64 || k % 1000 == 0 {
            ($s.log)(0, &format!($($arg)*));
        }
    }};
}

// ---- SVM mapping & guest RAM sync ------------------------------------------------------------------------------------
/// Owned KGSL SVM allocation + fixed-address CPU/GPU mapping.
///
/// Kept alive by `Arc<SvmMapping>` inside both [`CtxBo`] and in-flight [`WaitJob`] closures so KGSL never unmaps or
/// frees a BO while the GPU is still executing against it.
struct SvmMapping {
    id: u32,
    iova: u64,
    ptr: usize,
    mmapsize: u64,
    size: u64,
    use_writeback: bool,
    use_iocoherent: bool,
    dev: Arc<dyn KgslDev>,
    /// The renderer's count of KGSL bytes held (`mmapsize` of every live mapping).
    live: Arc<AtomicU64>,
    /// Per 4 KiB page: the fingerprint ([`page_hash`]) of the page as last synchronized (uploaded or written back),
    /// 0 when not known. An upload copies only pages whose guest fingerprint differs; a write-back copies only pages
    /// whose SVM fingerprint differs (the GPU wrote them).
    hashes: Box<[AtomicU64]>,
}

impl SvmMapping {
    #[inline]
    fn needs_sync_cache(&self) -> bool {
        self.use_writeback && !self.use_iocoherent
    }
}

impl Drop for SvmMapping {
    fn drop(&mut self) {
        if self.ptr != 0 && self.mmapsize > 0 {
            self.dev.munmap_svm(self.ptr as *mut u8, self.mmapsize);
        }
        if self.id != 0 {
            self.dev.free_id(self.id);
        }
        self.live.fetch_sub(self.mmapsize, Ordering::Relaxed);
    }
}

/// Immutable guest RAM mapping descriptor passed to sync workers.
#[derive(Clone, Copy)]
struct GuestRam {
    host: usize,
    phys: u64,
    size: u64,
}

/// Validates guest physical `Entry` segments against `[ram_phys, ram_phys + ram_size)` and returns their total length.
fn validate_entries(ram_phys: u64, ram_size: u64, entries: &[Entry]) -> Result<u64, Errno> {
    if entries.is_empty() {
        return Err(Errno(libc::EINVAL));
    }
    let mut total = 0u64;
    for e in entries {
        let len = u64::from(e.length);
        if len == 0
            || (e.addr | len) & (PAGE_SIZE - 1) != 0
            || e.addr < ram_phys
            || e.addr - ram_phys > ram_size
            || len > ram_size - (e.addr - ram_phys)
        {
            return Err(Errno(libc::EINVAL));
        }
        total = total.checked_add(len).ok_or(Errno(libc::EINVAL))?;
    }
    Ok(total)
}

/// A 64-bit fingerprint of `p[..len]` (never 0: 0 marks a page whose content is not known). Four independent lanes of
/// xor-multiply-rotate over the `u64` words, then a finalizer; it reads the memory once, so a page compared by its
/// fingerprint costs one read instead of the two of a byte compare against the SVM copy.
///
/// # Safety
/// `p` must be valid for reads of `len` bytes.
#[inline]
unsafe fn page_hash(p: *const u8, len: usize) -> u64 {
    const K: u64 = 0x9e37_79b9_7f4a_7c15;
    let mut h = [K, 0xc2b2_ae3d_27d4_eb4f, 0x1656_67b1_9e37_79f9, 0x27d4_eb2f_1656_67c5];
    let words = len / 8;
    let mut i = 0usize;
    while i + 4 <= words {
        for (l, lane) in h.iter_mut().enumerate() {
            // SAFETY: `(i + l) * 8 + 8 <= words * 8 <= len`.
            let w = unsafe { std::ptr::read_unaligned(p.add((i + l) * 8).cast::<u64>()) };
            *lane = (*lane ^ w).wrapping_mul(K).rotate_left(29);
        }
        i += 4;
    }
    while i < words {
        // SAFETY: `i * 8 + 8 <= words * 8 <= len`.
        let w = unsafe { std::ptr::read_unaligned(p.add(i * 8).cast::<u64>()) };
        h[0] = (h[0] ^ w).wrapping_mul(K).rotate_left(29);
        i += 1;
    }
    for j in words * 8..len {
        // SAFETY: `j < len`.
        h[1] = (h[1] ^ u64::from(unsafe { *p.add(j) })).wrapping_mul(K).rotate_left(29);
    }
    let mut x = h[0] ^ h[1].rotate_left(17) ^ h[2].rotate_left(31) ^ h[3].rotate_left(47) ^ len as u64;
    x ^= x >> 33;
    x = x.wrapping_mul(0xff51_afd7_ed55_8ccd);
    x ^= x >> 33;
    x | 1
}

/// Copies `len` bytes from `src` to `dst` while computing the exact same 64-bit fingerprint as [`page_hash`].
/// Reading each word from `src` once avoids a slow WC/uncached readback from SVM memory after the copy.
///
/// # Safety
/// `src` must be valid for reads of `len` bytes, `dst` must be valid for writes of `len` bytes, and the two ranges
/// must not overlap.
#[inline]
unsafe fn copy_and_hash(src: *const u8, dst: *mut u8, len: usize) -> u64 {
    const K: u64 = 0x9e37_79b9_7f4a_7c15;
    let mut h = [K, 0xc2b2_ae3d_27d4_eb4f, 0x1656_67b1_9e37_79f9, 0x27d4_eb2f_1656_67c5];
    let words = len / 8;
    let mut i = 0usize;
    while i + 4 <= words {
        for (l, lane) in h.iter_mut().enumerate() {
            let off = (i + l) * 8;
            // SAFETY: `off + 8 <= words * 8 <= len`; `src` and `dst` are valid and non-overlapping.
            let w = unsafe { std::ptr::read_unaligned(src.add(off).cast::<u64>()) };
            // SAFETY: as for the read: `off + 8 <= len` bytes of `dst`.
            unsafe { std::ptr::write_unaligned(dst.add(off).cast::<u64>(), w) };
            *lane = (*lane ^ w).wrapping_mul(K).rotate_left(29);
        }
        i += 4;
    }
    while i < words {
        let off = i * 8;
        // SAFETY: `off + 8 <= words * 8 <= len`; `src` and `dst` are valid and non-overlapping.
        let w = unsafe { std::ptr::read_unaligned(src.add(off).cast::<u64>()) };
        // SAFETY: as for the read: `off + 8 <= len` bytes of `dst`.
        unsafe { std::ptr::write_unaligned(dst.add(off).cast::<u64>(), w) };
        h[0] = (h[0] ^ w).wrapping_mul(K).rotate_left(29);
        i += 1;
    }
    for j in words * 8..len {
        // SAFETY: `j < len`; `src` and `dst` are valid and non-overlapping.
        let b = unsafe { *src.add(j) };
        // SAFETY: `j < len` bytes of `dst`.
        unsafe { *dst.add(j) = b };
        h[1] = (h[1] ^ u64::from(b)).wrapping_mul(K).rotate_left(29);
    }
    let mut x = h[0] ^ h[1].rotate_left(17) ^ h[2].rotate_left(31) ^ h[3].rotate_left(47) ^ len as u64;
    x ^= x >> 33;
    x = x.wrapping_mul(0xff51_afd7_ed55_8ccd);
    x ^= x >> 33;
    x | 1
}

/// The index of the fingerprint slot ([`SvmMapping::hashes`]) of the step at SVM offset `abs` of `step` bytes, when
/// that step is one whole page (or the mapping's last, shorter one); `None` for a piece of a page (entries not cut on
/// page boundaries), which takes the byte-compare path every time.
#[inline]
fn page_slot(svm: &SvmMapping, abs: u64, step: usize) -> Option<usize> {
    let whole = step as u64 == PAGE_SIZE || abs + step as u64 == svm.size;
    (abs.is_multiple_of(PAGE_SIZE) && whole).then_some((abs / PAGE_SIZE) as usize).filter(|&i| i < svm.hashes.len())
}

/// Compares `a[..len]` and `b[..len]` in 64-byte (8 x `u64`) unrolled chunks, returning the byte offset of the first
/// mismatching byte or `None` when equal.
///
/// # Safety
/// Both `a` and `b` must be valid for reads of `len` bytes.
#[inline]
unsafe fn first_diff_u64(a: *const u8, b: *const u8, len: usize) -> Option<usize> {
    let mut off = 0usize;
    while off + 64 <= len {
        // SAFETY: `off + 64 <= len`, and caller guarantees `a` and `b` are readable for `len` bytes.
        unsafe {
            let ap = a.add(off).cast::<u64>();
            let bp = b.add(off).cast::<u64>();
            let d0 = ap.read_unaligned() ^ bp.read_unaligned();
            let d1 = ap.add(1).read_unaligned() ^ bp.add(1).read_unaligned();
            let d2 = ap.add(2).read_unaligned() ^ bp.add(2).read_unaligned();
            let d3 = ap.add(3).read_unaligned() ^ bp.add(3).read_unaligned();
            let d4 = ap.add(4).read_unaligned() ^ bp.add(4).read_unaligned();
            let d5 = ap.add(5).read_unaligned() ^ bp.add(5).read_unaligned();
            let d6 = ap.add(6).read_unaligned() ^ bp.add(6).read_unaligned();
            let d7 = ap.add(7).read_unaligned() ^ bp.add(7).read_unaligned();
            if (d0 | d1 | d2 | d3 | d4 | d5 | d6 | d7) != 0 {
                let diffs = [d0, d1, d2, d3, d4, d5, d6, d7];
                for (i, d) in diffs.into_iter().enumerate() {
                    if d != 0 {
                        let byte_in_word = (d.to_le().trailing_zeros() / 8) as usize;
                        return Some(off + i * 8 + byte_in_word);
                    }
                }
            }
        }
        off += 64;
    }
    while off + 8 <= len {
        // SAFETY: `off + 8 <= len`, and caller guarantees `a` and `b` are readable for `len` bytes.
        unsafe {
            let d = a.add(off).cast::<u64>().read_unaligned() ^ b.add(off).cast::<u64>().read_unaligned();
            if d != 0 {
                let byte_in_word = (d.to_le().trailing_zeros() / 8) as usize;
                return Some(off + byte_in_word);
            }
        }
        off += 8;
    }
    while off < len {
        // SAFETY: `off < len`, and caller guarantees `a` and `b` are readable for `len` bytes.
        unsafe {
            if *a.add(off) != *b.add(off) {
                return Some(off);
            }
        }
        off += 1;
    }
    None
}

/// Copies modified 4 KiB pages from guest RAM `entries` into `svm` over `[chunk_off, chunk_off + chunk_len)`,
/// flushing dirty runs coalesced across gaps `<= COALESCE_GAP` when `svm.needs_sync_cache()`.
/// Returns `(copied_bytes, scanned_bytes)`.
fn sync_guest_to_svm_range(
    entries: &[Entry],
    ram: GuestRam,
    svm: &SvmMapping,
    force_full: bool,
    chunk: SyncSlice,
) -> (u64, u64) {
    if svm.ptr == 0 || svm.size == 0 || chunk.len == 0 || chunk.svm_off >= svm.size {
        return (0, 0);
    }
    let limit = chunk.len.min(svm.size - chunk.svm_off);
    let need_cache = svm.needs_sync_cache();
    let mut svm_off = chunk.svm_off;
    let mut rem = limit;
    let mut entry_idx = chunk.entry_idx;
    let mut entry_pos = chunk.entry_pos;
    let mut run_lo = 0u64;
    let mut run_hi = 0u64;
    let mut copied = 0u64;
    let mut scanned = 0u64;

    while rem > 0 && entry_idx < entries.len() {
        let e = entries[entry_idx];
        let e_len = u64::from(e.length);
        if entry_pos >= e_len {
            entry_idx += 1;
            entry_pos = 0;
            continue;
        }
        let seg_len = (e_len - entry_pos).min(rem);
        if e.addr < ram.phys || e.addr - ram.phys > ram.size || entry_pos + seg_len > ram.size - (e.addr - ram.phys) {
            break;
        }
        let base_off = (e.addr - ram.phys) + entry_pos;
        let mut pos = 0u64;
        while pos < seg_len {
            let step = (seg_len - pos).min(SYNC_CHUNK as u64) as usize;
            let g_ptr = (ram.host + (base_off + pos) as usize) as *const u8;
            let s_ptr = (svm.ptr + (svm_off + pos) as usize) as *mut u8;
            scanned += step as u64;

            // A whole page with a known fingerprint is compared by it: one read of the guest page, none of the SVM
            // copy. A page not known yet (0: new mapping, GEM_UPLOAD) is compared byte by byte and then fingerprinted.
            let slot = page_slot(svm, svm_off + pos, step);
            let known = slot.map_or(0, |i| svm.hashes[i].load(Ordering::Relaxed));
            let copy_off = match slot {
                _ if force_full => Some(0usize),
                Some(_) if known != 0 => {
                    // SAFETY: `g_ptr..g_ptr+step` validated within guest RAM.
                    let h = unsafe { page_hash(g_ptr, step) };
                    (known != h).then_some(0usize)
                }
                // SAFETY: `g_ptr..g_ptr+step` validated within guest RAM and `s_ptr..s_ptr+step` within `svm.size`.
                _ => unsafe { first_diff_u64(g_ptr, s_ptr, step) }.map(|d| d & !7),
            };

            if let Some(off) = copy_off {
                if off == 0 {
                    if let Some(i) = slot {
                        // Single-pass copy + fingerprint from cached guest RAM (avoids WC/uncached SVM readback).
                        // SAFETY: guest RAM and KGSL SVM occupy disjoint virtual address ranges.
                        let h = unsafe { copy_and_hash(g_ptr, s_ptr, step) };
                        svm.hashes[i].store(h, Ordering::Relaxed);
                    } else {
                        // SAFETY: guest RAM and KGSL SVM occupy disjoint virtual address ranges.
                        unsafe { std::ptr::copy_nonoverlapping(g_ptr, s_ptr, step) };
                    }
                } else {
                    // SAFETY: `off <= step`; guest RAM and KGSL SVM occupy disjoint virtual address ranges.
                    unsafe { std::ptr::copy_nonoverlapping(g_ptr.add(off), s_ptr.add(off), step - off) };
                    if let Some(i) = slot {
                        // SAFETY: `s_ptr..s_ptr+step` lies within `svm.size`.
                        svm.hashes[i].store(unsafe { page_hash(s_ptr, step) }, Ordering::Relaxed);
                    }
                }
            } else if let Some(i) = slot.filter(|_| known == 0) {
                // The fingerprint of what the GPU will see (the copy, not the guest page, which may change).
                // SAFETY: `s_ptr..s_ptr+step` lies within `svm.size`.
                svm.hashes[i].store(unsafe { page_hash(s_ptr, step) }, Ordering::Relaxed);
            }
            if let Some(off) = copy_off {
                let n = step - off;
                let lo = svm_off + pos;
                let hi = lo + step as u64;
                if run_hi == 0 {
                    run_lo = lo;
                    run_hi = hi;
                } else if lo <= run_hi.saturating_add(COALESCE_GAP) {
                    run_hi = hi;
                } else {
                    if need_cache {
                        let _ = svm.dev.sync_cache(
                            svm.id,
                            run_lo,
                            run_hi - run_lo,
                            KGSL_GPUMEM_CACHE_TO_GPU | KGSL_GPUMEM_CACHE_RANGE,
                        );
                    }
                    run_lo = lo;
                    run_hi = hi;
                }
                copied += n as u64;
            }
            pos += step as u64;
        }
        svm_off += seg_len;
        rem -= seg_len;
        entry_pos += seg_len;
        if entry_pos >= e_len {
            entry_idx += 1;
            entry_pos = 0;
        }
    }

    if need_cache && run_hi > run_lo {
        let _ = svm.dev.sync_cache(svm.id, run_lo, run_hi - run_lo, KGSL_GPUMEM_CACHE_TO_GPU | KGSL_GPUMEM_CACHE_RANGE);
    }
    (copied, scanned)
}

/// Invalidates CPU caches (when `svm.needs_sync_cache()`) and copies modified 4 KiB pages from `svm` back into guest
/// RAM `entries` over `[chunk.svm_off, chunk.svm_off + chunk.len)`.
/// Returns `(copied_bytes, scanned_bytes, inv_us, dl_us)`.
fn sync_svm_to_guest_range(
    entries: &[Entry],
    ram: GuestRam,
    svm: &SvmMapping,
    chunk: SyncSlice,
) -> (u64, u64, u64, u64) {
    if svm.ptr == 0 || svm.size == 0 || chunk.len == 0 || chunk.svm_off >= svm.size {
        return (0, 0, 0, 0);
    }
    let limit = chunk.len.min(svm.size - chunk.svm_off);
    let inv_us = if svm.needs_sync_cache() {
        let t0 = now_us();
        let _ = svm.dev.sync_cache(svm.id, chunk.svm_off, limit, KGSL_GPUMEM_CACHE_FROM_GPU | KGSL_GPUMEM_CACHE_RANGE);
        now_us().saturating_sub(t0)
    } else {
        0
    };

    let t1 = now_us();
    let mut svm_off = chunk.svm_off;
    let mut rem = limit;
    let mut entry_idx = chunk.entry_idx;
    let mut entry_pos = chunk.entry_pos;
    let mut copied = 0u64;
    let mut scanned = 0u64;

    while rem > 0 && entry_idx < entries.len() {
        let e = entries[entry_idx];
        let e_len = u64::from(e.length);
        if entry_pos >= e_len {
            entry_idx += 1;
            entry_pos = 0;
            continue;
        }
        let seg_len = (e_len - entry_pos).min(rem);
        if e.addr < ram.phys || e.addr - ram.phys > ram.size || entry_pos + seg_len > ram.size - (e.addr - ram.phys) {
            break;
        }
        let base_off = (e.addr - ram.phys) + entry_pos;
        let mut pos = 0u64;
        while pos < seg_len {
            let step = (seg_len - pos).min(SYNC_CHUNK as u64) as usize;
            let g_ptr = (ram.host + (base_off + pos) as usize) as *mut u8;
            let s_ptr = (svm.ptr + (svm_off + pos) as usize) as *const u8;
            scanned += step as u64;

            // A whole page whose fingerprint is what was uploaded was not written by the GPU: it is left alone, so the
            // guest CPU's writes to it since the upload stand (a byte compare would put the old bytes back).
            let slot = page_slot(svm, svm_off + pos, step);
            // SAFETY: `s_ptr..s_ptr+step` lies within `svm.size`.
            let now = slot.map(|i| (i, unsafe { page_hash(s_ptr, step) }));
            let gpu_wrote = now.is_none_or(|(i, h)| svm.hashes[i].load(Ordering::Relaxed) != h);
            if gpu_wrote {
                // SAFETY: `g_ptr..g_ptr+step` validated within guest RAM and `s_ptr..s_ptr+step` within `svm.size`.
                if let Some(diff_off) = unsafe { first_diff_u64(s_ptr, g_ptr, step) } {
                    let off = diff_off & !7;
                    let n = step - off;
                    // SAFETY: `off <= step`; guest RAM and KGSL SVM occupy disjoint virtual address ranges.
                    unsafe { std::ptr::copy_nonoverlapping(s_ptr.add(off), g_ptr.add(off), n) };
                    copied += n as u64;
                }
                if let Some((i, h)) = now {
                    svm.hashes[i].store(h, Ordering::Relaxed);
                }
            }
            pos += step as u64;
        }
        svm_off += seg_len;
        rem -= seg_len;
        entry_pos += seg_len;
        if entry_pos >= e_len {
            entry_idx += 1;
            entry_pos = 0;
        }
    }
    let dl_us = now_us().saturating_sub(t1);
    (copied, scanned, inv_us, dl_us)
}

// ---- Persistent 4-thread SyncPool ------------------------------------------------------------------------------------
#[derive(Clone, Copy)]
struct SyncSlice {
    svm_off: u64,
    len: u64,
    entry_idx: usize,
    entry_pos: u64,
}

struct SyncChunk {
    bo_idx: usize,
    slice: SyncSlice,
}

struct UploadBo {
    svm: Arc<SvmMapping>,
    entries: Arc<[Entry]>,
    force_full: bool,
}

struct DownloadBo {
    svm: Arc<SvmMapping>,
    entries: Arc<[Entry]>,
    /// The guest's ownership of `entries` for this BO; the write-back is skipped once it has ended.
    life: Arc<BoLife>,
}

/// Whether a context's BO still owns its guest pages. A write-back (SVM -> guest RAM) holds the read lock while it
/// copies, and [`BoLife::end`] takes the write lock, so once `end` returns no write-back of this BO runs or starts.
/// It ends when the guest unrefs the resource, detaches it, moves its GPU address, or destroys the context: after
/// an unref the guest frees those pages and reuses them (a kernel zone, a heap), and a late write-back of GPU
/// pixels into them corrupted the guest (`panic: Invalid ticket lock ... <0xff000000 ...>`, `docs/gpu.md` 2.4e).
struct BoLife(std::sync::RwLock<bool>);

impl BoLife {
    fn new() -> Arc<Self> {
        Arc::new(Self(std::sync::RwLock::new(true)))
    }

    /// Ends the ownership, waiting for a write-back that is copying now. Never called with `KgslSvm::st` held.
    fn end(&self) {
        *self.0.write().unwrap_or_else(std::sync::PoisonError::into_inner) = false;
    }
}

enum SyncOp {
    Upload(Vec<UploadBo>),
    Download(Vec<DownloadBo>),
}

#[derive(Default, Clone, Copy, Debug)]
struct SyncStats {
    copied_bytes: u64,
    scan_bytes: u64,
    total_us: u64,
    inv_us: u64,
    dl_us: u64,
    /// Write-backs skipped because the BO no longer owned its guest pages: BOs and their bytes.
    gone_bos: u64,
    gone_bytes: u64,
}

#[derive(Default)]
struct SyncTelemetry {
    scan_bytes: AtomicU64,
    upload_bytes: AtomicU64,
    download_bytes: AtomicU64,
    up_us: AtomicU64,
    inv_us: AtomicU64,
    dl_us: AtomicU64,
    /// Since the start: write-backs skipped because the BO no longer owned its guest pages ([`BoLife`]).
    gone_bos: AtomicU64,
    gone_bytes: AtomicU64,
}

impl SyncTelemetry {
    fn note_gone(&self, stats: &SyncStats) {
        if stats.gone_bos > 0 {
            self.gone_bos.fetch_add(stats.gone_bos, Ordering::Relaxed);
            self.gone_bytes.fetch_add(stats.gone_bytes, Ordering::Relaxed);
        }
    }
}

struct SyncBatch {
    op: SyncOp,
    chunks: Vec<SyncChunk>,
    ram: GuestRam,
    cursor: AtomicUsize,
    copied_bytes: AtomicU64,
    scan_bytes: AtomicU64,
    inv_us: AtomicU64,
    dl_us: AtomicU64,
}

#[derive(Default)]
struct PoolState {
    generation: u64,
    batch: Option<Arc<SyncBatch>>,
    active_workers: usize,
    stop: bool,
}

struct SyncPoolShared {
    state: Mutex<PoolState>,
    work_cv: Condvar,
    done_cv: Condvar,
}

fn wait_cv<'a, T>(cv: &Condvar, guard: MutexGuard<'a, T>) -> MutexGuard<'a, T> {
    cv.wait(guard).unwrap_or_else(std::sync::PoisonError::into_inner)
}

/// Splits one BO `[0, svm_size)` into `CHUNK_BYTES` (1 MiB) work units with precomputed `(entry_idx, entry_pos)` cursors.
fn push_bo_chunks(chunks: &mut Vec<SyncChunk>, bo_idx: usize, svm_size: u64, entries: &[Entry]) {
    let mut svm_off = 0u64;
    let mut e_idx = 0usize;
    let mut e_pos = 0u64;

    while svm_off < svm_size && e_idx < entries.len() {
        let want = (svm_size - svm_off).min(CHUNK_BYTES);
        let start_idx = e_idx;
        let start_pos = e_pos;
        let mut rem = want;
        while rem > 0 && e_idx < entries.len() {
            let avail = u64::from(entries[e_idx].length) - e_pos;
            if rem < avail {
                e_pos += rem;
                rem = 0;
            } else {
                rem -= avail;
                e_idx += 1;
                e_pos = 0;
            }
        }
        let actual = want - rem;
        if actual == 0 {
            break;
        }
        chunks.push(SyncChunk {
            bo_idx,
            slice: SyncSlice { svm_off, len: actual, entry_idx: start_idx, entry_pos: start_pos },
        });
        svm_off += actual;
        if rem > 0 {
            break;
        }
    }
}

fn run_batch_chunks(batch: &SyncBatch) {
    let mut copied = 0u64;
    let mut scanned = 0u64;
    let mut inv_us = 0u64;
    let mut dl_us = 0u64;
    loop {
        let idx = batch.cursor.fetch_add(1, Ordering::Relaxed);
        let Some(ch) = batch.chunks.get(idx) else { break };
        match &batch.op {
            SyncOp::Upload(bos) => {
                let bo = &bos[ch.bo_idx];
                let (c, s) = sync_guest_to_svm_range(&bo.entries, batch.ram, &bo.svm, bo.force_full, ch.slice);
                copied += c;
                scanned += s;
            }
            SyncOp::Download(bos) => {
                let bo = &bos[ch.bo_idx];
                let (c, s, i_us, d_us) = sync_svm_to_guest_range(&bo.entries, batch.ram, &bo.svm, ch.slice);
                copied += c;
                scanned += s;
                inv_us += i_us;
                dl_us += d_us;
            }
        }
    }
    if copied > 0 {
        batch.copied_bytes.fetch_add(copied, Ordering::Relaxed);
    }
    if scanned > 0 {
        batch.scan_bytes.fetch_add(scanned, Ordering::Relaxed);
    }
    if inv_us > 0 {
        batch.inv_us.fetch_add(inv_us, Ordering::Relaxed);
    }
    if dl_us > 0 {
        batch.dl_us.fetch_add(dl_us, Ordering::Relaxed);
    }
}

fn sync_worker_run(shared: &SyncPoolShared) {
    let mut last_gen = 0u64;
    loop {
        let batch = {
            let mut g = lock(&shared.state);
            loop {
                if g.stop {
                    return;
                }
                if g.generation != last_gen {
                    last_gen = g.generation;
                    if let Some(b) = g.batch.clone() {
                        g.active_workers += 1;
                        break b;
                    }
                }
                g = wait_cv(&shared.work_cv, g);
            }
        };

        run_batch_chunks(&batch);
        // Drop `Arc<SyncBatch>` before signalling completion so BO mappings are never held past batch return.
        drop(batch);

        let notify = {
            let mut g = lock(&shared.state);
            g.active_workers -= 1;
            g.active_workers == 0 && g.batch.is_none()
        };
        if notify {
            shared.done_cv.notify_all();
        }
    }
}

/// Persistent 4-thread non-realtime sync worker pool (`kgsl-svm-sync-0..3`) for parallel 1 MiB page-diff upload/download.
struct SyncPool {
    shared: Arc<SyncPoolShared>,
    call_lock: Mutex<()>,
    threads: Vec<JoinHandle<()>>,
}

impl SyncPool {
    fn new() -> Result<Self, String> {
        let shared = Arc::new(SyncPoolShared {
            state: Mutex::new(PoolState::default()),
            work_cv: Condvar::new(),
            done_cv: Condvar::new(),
        });
        let mut pool = Self { shared, call_lock: Mutex::new(()), threads: Vec::with_capacity(SYNC_WORKERS) };
        for i in 0..SYNC_WORKERS {
            let s = pool.shared.clone();
            let name = format!("kgsl-svm-sync-{i}");
            let handle = xh_core::thread::spawn(&name, move || sync_worker_run(&s))
                .map_err(|e| format!("{name} thread: {}", xh_core::sys::error_text(&e)))?;
            pool.threads.push(handle);
        }
        Ok(pool)
    }

    fn dispatch_batch(&self, batch: &Arc<SyncBatch>) {
        let _guard = lock(&self.call_lock);
        {
            let mut g = lock(&self.shared.state);
            g.generation = g.generation.wrapping_add(1);
            g.batch = Some(batch.clone());
        }
        self.shared.work_cv.notify_all();

        // Calling thread pulls chunks immediately so chunk 0 incurs zero wakeup latency.
        run_batch_chunks(batch);

        // Clear batch so late-waking workers skip it, then wait until every active worker has dropped `Arc<SyncBatch>`.
        let mut g = lock(&self.shared.state);
        g.batch = None;
        while g.active_workers > 0 {
            g = wait_cv(&self.shared.done_cv, g);
        }
    }

    fn upload(&self, bos: Vec<UploadBo>, ram: GuestRam) -> SyncStats {
        let total_bytes: u64 = bos.iter().filter(|b| b.svm.ptr != 0).map(|b| b.svm.size).sum();
        if total_bytes == 0 {
            return SyncStats::default();
        }
        let t_start = now_us();

        if total_bytes <= CHUNK_BYTES {
            let mut copied = 0u64;
            let mut scanned = 0u64;
            for bo in &bos {
                let slice = SyncSlice { svm_off: 0, len: bo.svm.size, entry_idx: 0, entry_pos: 0 };
                let (c, s) = sync_guest_to_svm_range(&bo.entries, ram, &bo.svm, bo.force_full, slice);
                copied += c;
                scanned += s;
            }
            return SyncStats {
                copied_bytes: copied,
                scan_bytes: scanned,
                total_us: now_us().saturating_sub(t_start),
                inv_us: 0,
                dl_us: 0,
                ..SyncStats::default()
            };
        }

        let est = (total_bytes.div_ceil(CHUNK_BYTES) as usize).saturating_add(bos.len());
        let mut chunks = Vec::with_capacity(est);
        for (bo_idx, bo) in bos.iter().enumerate() {
            if bo.svm.ptr != 0 && bo.svm.size > 0 {
                push_bo_chunks(&mut chunks, bo_idx, bo.svm.size, &bo.entries);
            }
        }
        if chunks.len() <= 1 {
            let mut copied = 0u64;
            let mut scanned = 0u64;
            for ch in &chunks {
                let bo = &bos[ch.bo_idx];
                let (c, s) = sync_guest_to_svm_range(&bo.entries, ram, &bo.svm, bo.force_full, ch.slice);
                copied += c;
                scanned += s;
            }
            return SyncStats {
                copied_bytes: copied,
                scan_bytes: scanned,
                total_us: now_us().saturating_sub(t_start),
                inv_us: 0,
                dl_us: 0,
                ..SyncStats::default()
            };
        }

        let batch = Arc::new(SyncBatch {
            op: SyncOp::Upload(bos),
            chunks,
            ram,
            cursor: AtomicUsize::new(0),
            copied_bytes: AtomicU64::new(0),
            scan_bytes: AtomicU64::new(0),
            inv_us: AtomicU64::new(0),
            dl_us: AtomicU64::new(0),
        });
        self.dispatch_batch(&batch);
        SyncStats {
            copied_bytes: batch.copied_bytes.load(Ordering::Relaxed),
            scan_bytes: batch.scan_bytes.load(Ordering::Relaxed),
            total_us: now_us().saturating_sub(t_start),
            inv_us: 0,
            dl_us: 0,
            ..SyncStats::default()
        }
    }

    /// Writes GPU results back into guest RAM for every BO that still owns its guest pages ([`BoLife`]); the others
    /// are skipped and counted (`gone_bos`, `gone_bytes`). The read locks are taken in address order (no deadlock
    /// with another write-back) and held until every copy is done.
    fn download(&self, bos: Vec<DownloadBo>, ram: GuestRam) -> SyncStats {
        let mut lives: Vec<Arc<BoLife>> = bos.iter().map(|b| b.life.clone()).collect();
        lives.sort_by_key(|l| Arc::as_ptr(l) as usize);
        lives.dedup_by(|a, b| Arc::ptr_eq(a, b));
        let guards: Vec<_> =
            lives.iter().map(|l| l.0.read().unwrap_or_else(std::sync::PoisonError::into_inner)).collect();
        if guards.iter().all(|g| **g) {
            let stats = self.download_owned(bos, ram);
            drop(guards);
            return stats;
        }
        let gone: HashSet<usize> =
            lives.iter().zip(&guards).filter(|(_, g)| !***g).map(|(l, _)| Arc::as_ptr(l) as usize).collect();
        let (live, dropped): (Vec<DownloadBo>, Vec<DownloadBo>) =
            bos.into_iter().partition(|b| !gone.contains(&(Arc::as_ptr(&b.life) as usize)));
        let mut stats = self.download_owned(live, ram);
        drop(guards);
        stats.gone_bos = dropped.len() as u64;
        stats.gone_bytes = dropped.iter().map(|b| b.svm.size).sum();
        stats
    }

    fn download_owned(&self, bos: Vec<DownloadBo>, ram: GuestRam) -> SyncStats {
        let total_bytes: u64 = bos.iter().filter(|b| b.svm.ptr != 0).map(|b| b.svm.size).sum();
        if total_bytes == 0 {
            return SyncStats::default();
        }
        let t_start = now_us();

        if total_bytes <= CHUNK_BYTES {
            let mut copied = 0u64;
            let mut scanned = 0u64;
            let mut inv_us = 0u64;
            let mut dl_us = 0u64;
            for bo in &bos {
                let slice = SyncSlice { svm_off: 0, len: bo.svm.size, entry_idx: 0, entry_pos: 0 };
                let (c, s, i_us, d_us) = sync_svm_to_guest_range(&bo.entries, ram, &bo.svm, slice);
                copied += c;
                scanned += s;
                inv_us += i_us;
                dl_us += d_us;
            }
            return SyncStats {
                copied_bytes: copied,
                scan_bytes: scanned,
                total_us: now_us().saturating_sub(t_start),
                inv_us,
                dl_us,
                ..SyncStats::default()
            };
        }

        let est = (total_bytes.div_ceil(CHUNK_BYTES) as usize).saturating_add(bos.len());
        let mut chunks = Vec::with_capacity(est);
        for (bo_idx, bo) in bos.iter().enumerate() {
            if bo.svm.ptr != 0 && bo.svm.size > 0 {
                push_bo_chunks(&mut chunks, bo_idx, bo.svm.size, &bo.entries);
            }
        }
        if chunks.len() <= 1 {
            let mut copied = 0u64;
            let mut scanned = 0u64;
            let mut inv_us = 0u64;
            let mut dl_us = 0u64;
            for ch in &chunks {
                let bo = &bos[ch.bo_idx];
                let (c, s, i_us, d_us) = sync_svm_to_guest_range(&bo.entries, ram, &bo.svm, ch.slice);
                copied += c;
                scanned += s;
                inv_us += i_us;
                dl_us += d_us;
            }
            return SyncStats {
                copied_bytes: copied,
                scan_bytes: scanned,
                total_us: now_us().saturating_sub(t_start),
                inv_us,
                dl_us,
                ..SyncStats::default()
            };
        }

        let batch = Arc::new(SyncBatch {
            op: SyncOp::Download(bos),
            chunks,
            ram,
            cursor: AtomicUsize::new(0),
            copied_bytes: AtomicU64::new(0),
            scan_bytes: AtomicU64::new(0),
            inv_us: AtomicU64::new(0),
            dl_us: AtomicU64::new(0),
        });
        self.dispatch_batch(&batch);

        let wall_us = now_us().saturating_sub(t_start);
        let sum_inv = batch.inv_us.load(Ordering::Relaxed);
        let sum_dl = batch.dl_us.load(Ordering::Relaxed);
        let sum_cpu = sum_inv.saturating_add(sum_dl);
        let (wall_inv_us, wall_dl_us) = if sum_cpu > 0 {
            let inv = ((u128::from(wall_us) * u128::from(sum_inv)) / u128::from(sum_cpu)) as u64;
            (inv, wall_us.saturating_sub(inv))
        } else {
            (0, wall_us)
        };
        SyncStats {
            copied_bytes: batch.copied_bytes.load(Ordering::Relaxed),
            scan_bytes: batch.scan_bytes.load(Ordering::Relaxed),
            total_us: wall_us,
            inv_us: wall_inv_us,
            dl_us: wall_dl_us,
            ..SyncStats::default()
        }
    }
}

impl Drop for SyncPool {
    fn drop(&mut self) {
        {
            let mut g = lock(&self.shared.state);
            g.stop = true;
        }
        self.shared.work_cv.notify_all();
        for t in self.threads.drain(..) {
            let _ = t.join();
        }
    }
}

/// Copies `data` into guest RAM `entries` starting at logical byte offset `off`.
fn write_guest_entries(entries: &[Entry], ram_host: usize, ram_phys: u64, ram_size: u64, off: u64, data: &[u8]) {
    let mut cur = 0u64;
    let mut written = 0usize;
    let total = data.len();
    for e in entries {
        if written >= total {
            break;
        }
        let seg_len = u64::from(e.length);
        let seg_end = cur.saturating_add(seg_len);
        if seg_end <= off {
            cur = seg_end;
            continue;
        }
        let in_seg = off.saturating_sub(cur);
        let avail = (seg_len - in_seg) as usize;
        let take = (total - written).min(avail);
        if e.addr >= ram_phys && e.addr - ram_phys <= ram_size && in_seg + take as u64 <= ram_size - (e.addr - ram_phys)
        {
            let dst = (ram_host + (e.addr - ram_phys + in_seg) as usize) as *mut u8;
            // SAFETY: range validated within guest RAM mapping.
            unsafe { std::ptr::copy_nonoverlapping(data.as_ptr().add(written), dst, take) };
        }
        written += take;
        cur = seg_end;
    }
}

// ---- Per-resource and per-context state ------------------------------------------------------------------------------
enum ResKind {
    Shmem { off: u64, size: u64 },
    Guest { entries: Arc<[Entry]>, mappable: bool },
}

struct Resource {
    kind: ResKind,
    size: u64,
    shared: bool,
    attach_count: u32,
}

#[derive(Clone, Copy)]
struct PendingGem {
    iova: u64,
    size: u64,
    alloc_size: u64,
    flags: u32,
}

struct CtxBo {
    size: u64,
    alloc_size: u64,
    iova: u64,
    mappable: bool,
    gpu_readonly: bool,
    cache_idle: bool,
    svm: Option<Arc<SvmMapping>>,
    uploaded_once: bool,
    /// The GPU address the guest gave this BO when the host could not back it (0: none); see [`Context::unbacked`].
    failed_iova: u64,
    /// This context's ownership of the BO's guest pages for write-backs ([`BoLife`]).
    life: Arc<BoLife>,
}

struct PendingSubmit {
    drawctxt_id: u32,
    kgsl_ts: u32,
    write_bos: Vec<DownloadBo>,
    keep_alive: Vec<Arc<SvmMapping>>,
}

struct Context {
    name: String,
    va_slice_idx: usize,
    va_slice_base: u64,
    va_slice_size: u64,
    /// Context response shmem: `(res_id, pool_offset, size)`.
    shmem: Option<(u32, u64, u64)>,
    pending_gems: HashMap<u32, PendingGem>,
    objects: HashMap<u32, CtxBo>,
    /// Submitqueue `drawctxt_id` -> virtio ring index (`1..=MAX_PRIORITIES`).
    queues: HashMap<u32, u32>,
    /// Highest KGSL timestamp retired (after `sync_svm_to_guest`) per `drawctxt_id`.
    retired_ts: HashMap<u32, u32>,
    /// Submitted to KGSL via `GEM_SUBMIT`, waiting for the matching `submit_fence`.
    pending_ring: HashMap<u32, PendingSubmit>,
    /// Number of submits currently queued/running in [`Waiter`].
    in_flight: u32,
    /// Unmapped BOs held alive until this context's in-flight submits finish.
    retired_mappings: Vec<Arc<SvmMapping>>,
    report_resets: bool,
    /// GPU ranges `(iova, len)` the guest believes hold a BO that the host failed to allocate or map. While any is
    /// left, this context's submits never reach KGSL: the GPU would read an unmapped address, and on SM6125 that
    /// translation fault is an XPU violation and a TrustZone reset of the phone. A range goes when the guest drops
    /// that BO or maps another BO over it.
    unbacked: Vec<(u64, u64)>,
    /// Submits refused for [`Context::unbacked`] or [`Context::gpu_fault`].
    refused: u64,
    /// The GPU address of a KGSL page fault taken while this context had work on the GPU ([`watch_gpu_faults`]):
    /// its submits are refused from then on (a lost device for the client) so the same shader does not fault again.
    gpu_fault: Option<u64>,
}

fn iova_in_range(base: u64, slice_size: u64, iova: u64, size: u64) -> bool {
    iova & (PAGE_SIZE - 1) == 0 && iova >= base && size <= slice_size && iova - base <= slice_size - size
}

impl Context {
    fn has_busy_work(&self) -> bool {
        self.in_flight > 0 || !self.pending_ring.is_empty()
    }

    fn iova_in_slice(&self, iova: u64, size: u64) -> bool {
        iova_in_range(self.va_slice_base, self.va_slice_size, iova, size)
    }

    fn note_retired(&mut self, drawctxt_id: u32, kgsl_ts: u32) {
        self.retired_ts
            .entry(drawctxt_id)
            .and_modify(|prev| {
                if (kgsl_ts.wrapping_sub(*prev) as i32) > 0 {
                    *prev = kgsl_ts;
                }
            })
            .or_insert(kgsl_ts);
    }

    fn ts_retired(&self, drawctxt_id: u32, kgsl_ts: u32) -> bool {
        self.retired_ts.get(&drawctxt_id).is_some_and(|&r| (r.wrapping_sub(kgsl_ts) as i32) >= 0)
    }
}

struct State {
    ctx: HashMap<u32, Context>,
    res: HashMap<u32, Resource>,
    pool: Pool,
    used_slices: u32,
    since: u64,
    retired_said: u64,
    submits_period: u64,
    context_lines: u32,
    /// Mappings of submits whose timestamps KGSL never proved retired: kept mapped for the rest of the session.
    quarantine: HashMap<u32, Arc<SvmMapping>>,
    quarantine_bytes: u64,
    /// Guard mappings: zero-filled KGSL buffers at GPU addresses the GPU was seen reading though no BO is there
    /// ([`KNOWN_FAULT_VAS`], [`watch_gpu_faults`]). A BO that needs the range takes it ([`KgslSvm::evict_guards`]).
    guards: Vec<Arc<SvmMapping>>,
    /// Guards are kept at [`KNOWN_FAULT_VAS`] (set by `open` on the real device).
    guards_on: bool,
    /// Since the start: BOs left without GPU memory, and submits refused for them.
    unbacked_total: u64,
    refused_total: u64,
}

impl State {
    /// Keeps `maps` mapped for the rest of the session: they belong to a submit whose timestamp KGSL never proved
    /// retired, so the GPU may still read them. Returns `(buffers, MiB)` kept so far.
    fn quarantine(&mut self, maps: impl IntoIterator<Item = Arc<SvmMapping>>) -> (usize, u64) {
        for m in maps {
            let (id, bytes) = (m.id, m.mmapsize);
            if self.quarantine.insert(id, m).is_none() {
                self.quarantine_bytes += bytes;
            }
        }
        (self.quarantine.len(), self.quarantine_bytes >> 20)
    }
}

/// The host-memory check before SVM allocations ([`KgslSvm::check_room`]).
#[derive(Default)]
struct Room {
    /// `MemAvailable` at the last read, bytes.
    avail: u64,
    checked_us: u64,
    /// Bytes allocated since that read.
    since: u64,
    /// Allocations refused, since the start.
    refused: u64,
}

/// Shadow buffer for a `vdrm_ccmd_rsp` response before copying into `drm-host-pool`.
struct Rsp(Vec<u8>);

impl Rsp {
    fn set_ret(&mut self, ret: i32) {
        le::put_u32(&mut self.0, 4, ret as u32);
    }
}

/// Computes `(nslices, slice_size)` covering `[va_start, va_start + va_size)`.
fn compute_slice_geometry(va_size: u64) -> Result<(usize, u64), String> {
    let aligned = va_size & !(PAGE_SIZE - 1);
    if aligned < PAGE_SIZE {
        return Err(format!("SVM VA window too small ({va_size} bytes)"));
    }
    if let Ok(raw) = std::env::var("ONEIOS_KGSL_SVM_SLICE_MB") {
        if let Ok(mb) = raw.trim().parse::<u64>() {
            if mb > 0 {
                let want = mb.saturating_mul(1 << 20).max(MIN_SLICE_SIZE).min(aligned) & !(PAGE_SIZE - 1);
                let nslices = ((aligned / want) as usize).clamp(1, MAX_SLICES);
                return Ok((nslices, want));
            }
        }
    }
    if aligned >= DEFAULT_SLICE_SIZE {
        let count = aligned / DEFAULT_SLICE_SIZE;
        if count <= MAX_SLICES as u64 {
            Ok((count as usize, DEFAULT_SLICE_SIZE))
        } else {
            let slice_size = (aligned / MAX_SLICES as u64) & !(PAGE_SIZE - 1);
            Ok((MAX_SLICES, slice_size))
        }
    } else {
        Ok((1, aligned))
    }
}

fn select_cache_mode(probe_wb: bool, probe_ioc: bool) -> (bool, bool) {
    match std::env::var("ONEIOS_KGSL_SVM_CACHE").ok().as_deref().map(str::trim) {
        Some("wc") | Some("WC") => (false, false),
        Some("wb") | Some("WB") => (true, false),
        Some("ioc") | Some("IOC") => (true, probe_ioc),
        _ => (probe_wb, probe_wb && probe_ioc),
    }
}

// ---- KgslSvm renderer ------------------------------------------------------------------------------------------------
/// Pure-Rust virtio-gpu 3D (`msm` native context) renderer backed by KGSL SVM (`KGSL_MEMFLAGS_USE_CPU_MAP`).
pub struct KgslSvm {
    dev: Arc<dyn KgslDev>,
    probe: ProbeInfo,
    use_writeback: bool,
    use_iocoherent: bool,
    capset: [u8; CAPSET_SIZE],
    nslices: usize,
    slice_size: u64,
    ram_host: usize,
    ram_phys: u64,
    ram_size: u64,
    pool_host: usize,
    pool_size: u64,
    log: LogFn,
    errors: AtomicU32,
    st: Arc<Mutex<State>>,
    waiter: Waiter,
    sync_pool: Arc<SyncPool>,
    retire: Mutex<Option<Retire>>,
    telemetry: Arc<SyncTelemetry>,
    /// KGSL bytes held by live mappings (all contexts, the quarantine too).
    live_bytes: Arc<AtomicU64>,
    room: Mutex<Room>,
    guards: Guards,
}

/// GPU addresses the Mi A3's GPU read on every boot although no BO was there (UCHE/SP read translation faults in the
/// consoles of 2026-12-01: `0x71505A900` in backboardd's slice 1 and `0x77A5A6000` in slice 7, which no client
/// used; each time the phone reset through TrustZone (`tz-xpu-uio`) seconds to minutes later). Turnip's VA layout is
/// the same on every boot, so the addresses are too. Guards are mapped there at the start ([`Guards`]).
const KNOWN_FAULT_VAS: [u64; 2] = [0x7_1505_a900, 0x7_7a5a_6000];
/// The largest guard; smaller windows (64 KiB, one page) are tried when BOs are near.
const GUARD_BYTES: u64 = 1 << 20;
/// Guards at most (each is real KGSL memory).
const GUARDS_MAX: usize = 16;

/// The chip id of the Adreno 740 (Galaxy S23, SM8550). A GPU page fault there is survived without a reset, so the
/// faulting contexts are kept alive; on every other GPU they are cut off (on SM6125 a fault has been followed by a
/// TrustZone reset).
const ADRENO_740_CHIP_ID: u64 = 0x4305_0a00;
const ADRENO_740_GUARD_VA_END: u64 = 0x80_0000_0000; // exclusive

fn cut_off_after_gpu_fault(probe: &ProbeInfo) -> bool {
    probe.chip_id != ADRENO_740_CHIP_ID
}

/// Makes guard mappings: zero-filled KGSL SVM buffers at GPU addresses the GPU reads although no BO is there, so the
/// read returns zeros instead of a translation fault (on SM6125 a fault has been followed by a TrustZone reset).
#[derive(Clone)]
struct Guards {
    dev: Arc<dyn KgslDev>,
    live: Arc<AtomicU64>,
    use_writeback: bool,
    use_iocoherent: bool,
    va_start: u64,
    va_size: u64,
    /// Guards may reach up to here when that is above the window's end (0: the window's end).
    va_limit: u64,
}

impl Guards {
    /// Maps a guard around `addr` in a window no other mapping overlaps (1 MiB, 64 KiB, or the page); returns its range.
    fn map(&self, st: &mut State, addr: u64) -> Option<(u64, u64)> {
        let va_end = self.va_start.checked_add(self.va_size)?.max(self.va_limit);
        if addr < self.va_start || addr >= va_end || st.guards.len() >= GUARDS_MAX {
            return None;
        }
        let mut used: Vec<(u64, u64)> =
            st.guards.iter().chain(st.quarantine.values()).map(|m| (m.iova, m.mmapsize)).collect();
        for c in st.ctx.values() {
            used.extend(c.objects.values().filter_map(|b| b.svm.as_ref()).map(|m| (m.iova, m.mmapsize)));
            used.extend(c.retired_mappings.iter().map(|m| (m.iova, m.mmapsize)));
        }
        let (base, len) = [GUARD_BYTES, 64 << 10, PAGE_SIZE].into_iter().find_map(|len| {
            let base = addr & !(len - 1);
            let free = base >= self.va_start
                && base + len <= va_end
                && !used.iter().any(|&(a, l)| ranges_overlap(a, l, base, len));
            free.then_some((base, len))
        })?;
        let flags = KGSL_MEMFLAGS_USE_CPU_MAP
            | if self.use_writeback { KGSL_CACHEMODE_WRITEBACK } else { KGSL_CACHEMODE_WRITECOMBINE }
            | if self.use_iocoherent { KGSL_MEMFLAGS_IOCOHERENT as u32 } else { 0 };
        let alloc = self.dev.alloc_svm(len, flags).ok()?;
        let mmapsize = alloc.mmapsize.max(len);
        let Ok(ptr) = self.dev.mmap_svm(alloc.id, base, mmapsize) else {
            self.dev.free_id(alloc.id);
            return None;
        };
        self.live.fetch_add(mmapsize, Ordering::Relaxed);
        st.guards.push(Arc::new(SvmMapping {
            id: alloc.id,
            iova: base,
            ptr: ptr as usize,
            mmapsize,
            size: len,
            use_writeback: self.use_writeback,
            use_iocoherent: self.use_iocoherent,
            dev: self.dev.clone(),
            live: self.live.clone(),
            hashes: Box::new([]),
        }));
        Some((base, len))
    }
}

/// The GPU address of a KGSL page-fault line of this process (`... GPU PAGE FAULT: addr = 71505A900 pid= N ...`).
fn parse_gpu_fault(line: &str, pid: u32) -> Option<u64> {
    let rest = line.split_once("GPU PAGE FAULT: addr = ")?.1;
    let mut words = rest.split_whitespace();
    let addr = u64::from_str_radix(words.next()?.trim_start_matches("0x"), 16).ok()?;
    // "pid= 8498": another process's fault is not ours to act on.
    let after = rest.split_once("pid=")?.1.split_whitespace().next()?;
    (after.parse::<u32>().ok()? == pid).then_some(addr)
}

/// Marks every context with work on the GPU (and the owner of `addr`'s slice) as having taken a GPU page fault at
/// `addr`, so their submits are refused; returns a description for the log line.
fn note_gpu_fault(st: &mut State, addr: u64, va_start: u64, slice_size: u64, cut_off: bool) -> String {
    let slice = addr.checked_sub(va_start).map(|o| o / slice_size);
    let mut owner = String::from("no context");
    let mut cut = Vec::new();
    for (&id, c) in st.ctx.iter_mut() {
        let owns = slice == Some(c.va_slice_idx as u64);
        if owns {
            owner = format!("context {id} ({})", c.name);
        }
        if (c.has_busy_work() || owns) && c.gpu_fault.is_none() {
            if cut_off {
                c.gpu_fault = Some(addr);
            }
            cut.push(format!("{id} ({})", c.name));
        }
    }
    cut.sort();
    format!(
        "slice {} ({owner}); {} {}",
        slice.map_or_else(|| "-".to_owned(), |s| s.to_string()),
        if cut_off { "submits refused from now on for" } else { "contexts kept alive:" },
        if cut.is_empty() { "none new".to_owned() } else { cut.join(", ") }
    )
}

/// Follows the kernel log (`/dev/kmsg`, a blocking read per record; no polling) for KGSL page faults of this process.
/// On SM6125 a GPU translation fault is not recovered cleanly and the phone has reset by TrustZone in the minutes
/// after such faults (`docs/gpu.md` 2.4e). Each fault gets one xnuhost line naming the slice's context, and the
/// contexts with GPU work at that moment lose their device (their submits are refused), so a shader that read an
/// unmapped address does not run again. A lasting tool as well: the faults land in `xnuhost.log` beside the GPU lines.
fn watch_gpu_faults(st: Arc<Mutex<State>>, log: LogFn, va_start: u64, slice_size: u64, cut_off: bool, guards: Guards) {
    use std::io::{Read, Seek, SeekFrom};
    let Ok(mut kmsg) = std::fs::File::open("/dev/kmsg") else { return };
    let _ = kmsg.seek(SeekFrom::End(0));
    let pid = std::process::id();
    let spawned = xh_core::thread::spawn("kgsl-svm-faults", move || {
        let mut buf = vec![0u8; 8192];
        loop {
            // One record per read; EPIPE (records overwritten) just continues.
            let n = match kmsg.read(&mut buf) {
                Ok(0) => return,
                Ok(n) => n,
                Err(e) if e.raw_os_error() == Some(libc::EPIPE) || e.kind() == std::io::ErrorKind::Interrupted => {
                    continue
                }
                Err(_) => return,
            };
            let line = String::from_utf8_lossy(&buf[..n]);
            let Some(addr) = parse_gpu_fault(&line, pid) else { continue };
            let (what, guard) = {
                let mut g = st.lock().unwrap_or_else(std::sync::PoisonError::into_inner);
                (note_gpu_fault(&mut g, addr, va_start, slice_size, cut_off), guards.map(&mut g, addr))
            };
            let guard =
                guard.map_or_else(|| "no guard".to_owned(), |(b, l)| format!("guard [0x{b:x}, +{} KiB)", l >> 10));
            log(0, &format!("gpu: kgsl-svm: GPU page fault at 0x{addr:x}: {what}; {guard}"));
        }
    });
    if spawned.is_err() {
        log(0, "gpu: kgsl-svm: no GPU fault watcher (thread)");
    }
}

/// Opens `/dev/kgsl-3d0` and creates a boxed [`KgslSvm`] renderer implementing [`Gpu3d`].
#[allow(clippy::too_many_arguments)]
pub fn open(
    _ram_fd: RawFd,
    ram_phys: u64,
    ram_size: u64,
    pool_host: *mut u8,
    pool_pa: u64,
    pool_size: u64,
    log: LogFn,
) -> Result<Box<dyn Gpu3d>, String> {
    let dev: Arc<dyn KgslDev> = Arc::new(RealKgsl::open()?);
    let renderer = open_with_dev(dev, ram_phys, ram_size, pool_host, pool_pa, pool_size, log)?;
    let guards = renderer.guards.clone();
    {
        let mut st = renderer.st();
        st.guards_on = true;
        let made: Vec<String> = KNOWN_FAULT_VAS
            .iter()
            .filter_map(|&a| guards.map(&mut st, a))
            .map(|(b, l)| format!("[0x{b:x}, +{} KiB)", l >> 10))
            .collect();
        log(1, &format!("gpu: kgsl-svm: guards at GPU addresses read with no BO there: {}", made.join(", ")));
    }
    let cut_off = cut_off_after_gpu_fault(&renderer.probe);
    watch_gpu_faults(renderer.st.clone(), log, renderer.probe.va_start, renderer.slice_size, cut_off, guards);
    Ok(Box::new(renderer))
}

/// Creates a [`KgslSvm`] renderer over an arbitrary [`KgslDev`] (used directly by unit tests).
#[allow(clippy::too_many_arguments)]
pub fn open_with_dev(
    dev: Arc<dyn KgslDev>,
    ram_phys: u64,
    ram_size: u64,
    pool_host: *mut u8,
    pool_pa: u64,
    pool_size: u64,
    log: LogFn,
) -> Result<KgslSvm, String> {
    if pool_host.is_null() || pool_size <= POOL_GUARD {
        return Err("the pool must be mapped and larger than 2 MiB".into());
    }
    if pool_pa < ram_phys || pool_size > ram_size || pool_pa - ram_phys > ram_size - pool_size {
        return Err("the pool must lie within guest RAM".into());
    }
    let pool_offset = usize::try_from(pool_pa - ram_phys).map_err(|_| "pool offset overflows usize".to_owned())?;
    let ram_host =
        (pool_host as usize).checked_sub(pool_offset).ok_or_else(|| "pool_host below guest RAM base".to_owned())?;

    let probe = dev.probe()?;
    let (nslices, slice_size) = compute_slice_geometry(probe.va_size)?;
    let (use_writeback, use_iocoherent) = select_cache_mode(probe.use_writeback, probe.use_iocoherent);
    let capset = probe.encode_capset(MAX_PRIORITIES);
    let sync_pool = Arc::new(SyncPool::new()?);
    let waiter = Waiter::new(dev.clone())?;

    let va_gib = probe.va_size as f64 / ((1u64 << 30) as f64);
    let cache_mode = if use_iocoherent {
        "iocoherent"
    } else if use_writeback {
        "writeback+sync"
    } else {
        "writecombine"
    };
    log(
        1,
        &format!(
            "gpu: kgsl-svm on {KGSL_DEVICE_NODE}: chip 0x{:x} (gpu id {}), SVM 0x{:x} + {:.2} GiB ({nslices} x {} MiB slices), \
             cache {cache_mode}; pool {} MiB",
            probe.chip_id,
            probe.gpu_id,
            probe.va_start,
            va_gib,
            slice_size >> 20,
            pool_size >> 20,
        ),
    );

    let live_bytes = Arc::new(AtomicU64::new(0));
    let guards = Guards {
        dev: dev.clone(),
        live: live_bytes.clone(),
        use_writeback,
        use_iocoherent,
        va_start: probe.va_start,
        va_size: probe.va_size,
        va_limit: if probe.chip_id == ADRENO_740_CHIP_ID { ADRENO_740_GUARD_VA_END } else { 0 },
    };
    Ok(KgslSvm {
        dev,
        probe,
        use_writeback,
        use_iocoherent,
        capset,
        nslices,
        slice_size,
        ram_host,
        ram_phys,
        ram_size,
        pool_host: pool_host as usize,
        pool_size,
        log,
        errors: AtomicU32::new(0),
        st: Arc::new(Mutex::new(State {
            ctx: HashMap::new(),
            res: HashMap::new(),
            pool: Pool::new(pool_size),
            used_slices: 0,
            since: 0,
            retired_said: 0,
            submits_period: 0,
            context_lines: 0,
            quarantine: HashMap::new(),
            quarantine_bytes: 0,
            guards: Vec::new(),
            guards_on: false,
            unbacked_total: 0,
            refused_total: 0,
        })),
        waiter,
        sync_pool,
        retire: Mutex::new(None),
        telemetry: Arc::new(SyncTelemetry::default()),
        guards,
        live_bytes,
        room: Mutex::new(Room::default()),
    })
}

impl KgslSvm {
    /// Probed device metadata (tests and diagnostics).
    pub fn probe_info(&self) -> ProbeInfo {
        self.probe
    }

    /// Pending fences in the background waiter (tests).
    pub fn fences_pending(&self) -> usize {
        self.waiter.pending()
    }

    fn st(&self) -> MutexGuard<'_, State> {
        self.st.lock().unwrap_or_else(std::sync::PoisonError::into_inner)
    }

    fn guest_ram(&self) -> GuestRam {
        GuestRam { host: self.ram_host, phys: self.ram_phys, size: self.ram_size }
    }

    fn retire_now(&self, ctx_id: u32, ring: u32, fence: u64) {
        let cb = self.retire.lock().unwrap_or_else(std::sync::PoisonError::into_inner).clone();
        if let Some(cb) = cb {
            cb(ctx_id, ring, fence);
        }
    }

    // ---- drm-host-pool access ----------------------------------------------------------------------------------------
    fn pool_ptr(&self, off: u64, len: usize) -> Option<*mut u8> {
        (off <= self.pool_size && (len as u64) <= self.pool_size - off)
            .then(|| (self.pool_host + off as usize) as *mut u8)
    }

    fn pool_write(&self, off: u64, bytes: &[u8]) {
        if let Some(p) = self.pool_ptr(off, bytes.len()) {
            // SAFETY: range validated within `drm-host-pool`, which lives as long as the renderer.
            unsafe { std::ptr::copy_nonoverlapping(bytes.as_ptr(), p, bytes.len()) };
        }
    }

    fn pool_zero(&self, off: u64, len: usize) {
        if let Some(p) = self.pool_ptr(off, len) {
            // SAFETY: range validated within `drm-host-pool`.
            unsafe { std::ptr::write_bytes(p, 0, len) };
        }
    }

    fn pool_read32(&self, off: u64) -> u32 {
        match self.pool_ptr(off, 4) {
            // SAFETY: inside `drm-host-pool`; single volatile read because guest may mutate shmem.
            Some(p) => unsafe { std::ptr::read_volatile(p.cast::<u32>()) },
            None => 0,
        }
    }

    fn pool_word(&self, off: u64) -> Option<&AtomicU32> {
        let p = self.pool_ptr(off, 4).filter(|p| (*p as usize) & 3 == 0)?;
        // SAFETY: aligned 32-bit word inside `drm-host-pool` shared with guest; accessed atomically here.
        Some(unsafe { &*p.cast::<AtomicU32>() })
    }

    fn bump_async_error(&self, c: &Context) {
        if let Some(w) = c.shmem.and_then(|(_, off, _)| self.pool_word(off + SHMEM_ASYNC_ERROR as u64)) {
            w.fetch_add(1, Ordering::SeqCst);
        }
    }

    fn bump_global_faults(&self, c: &Context) -> u32 {
        c.shmem
            .and_then(|(_, off, _)| self.pool_word(off + SHMEM_GLOBAL_FAULTS as u64))
            .map_or(0, |w| w.fetch_add(1, Ordering::SeqCst) + 1)
    }

    fn read_global_faults(&self, c: &Context) -> u32 {
        c.shmem
            .and_then(|(_, off, _)| self.pool_word(off + SHMEM_GLOBAL_FAULTS as u64))
            .map_or(0, |w| w.load(Ordering::SeqCst))
    }

    fn rsp(&self, c: &Context, req: &[u8], len: usize) -> Result<Rsp, Errno> {
        let Some((_, _, size)) = c.shmem else { return Err(Errno(libc::ENOMEM)) };
        let room = size.saturating_sub(SHMEM_HDR_SIZE as u64);
        let off = u64::from(le::u32(req, 12));
        if off > room || (len as u64) > room - off {
            err!(self, "gpu: kgsl-svm: response at {off} of {len} bytes outside shmem ({room} bytes)");
            return Err(Errno(libc::ENOMEM));
        }
        let mut buf = vec![0u8; len];
        le::put_u32(&mut buf, 0, len as u32);
        Ok(Rsp(buf))
    }

    fn respond(&self, c: &Context, req: &[u8], rsp: Option<Rsp>) {
        let Some((_, base, _)) = c.shmem else { return };
        if let Some(mut r) = rsp {
            let at = base + SHMEM_HDR_SIZE as u64 + u64::from(le::u32(req, 12));
            let guest_len = self.pool_read32(at) as usize;
            let n = r.0.len().min(guest_len);
            if n >= 4 {
                le::put_u32(&mut r.0, 0, n as u32);
                self.pool_write(at, &r.0[..n]);
            }
        }
        if let Some(w) = self.pool_word(base + SHMEM_SEQNO as u64) {
            w.swap(le::u32(req, 8), Ordering::SeqCst);
        }
    }

    // ---- Parked & in-flight submit flushing (NEVER called with `self.st` locked!) ------------------------------------
    /// Completes any submits that were submitted via `GEM_SUBMIT` without an intervening `submit_fence`, waiting on
    /// KGSL and downloading their modified BOs into guest RAM.
    fn finish_parked_submits(&self, parked: Vec<(u32, PendingSubmit)>) {
        if parked.is_empty() {
            return;
        }
        let ram = self.guest_ram();
        for (ctx_id, p) in parked {
            if let Err(e) = fences::wait_retired(self.dev.as_ref(), p.drawctxt_id, p.kgsl_ts) {
                // Never free what the GPU may still read: keep this submit's buffers (and the context's retired
                // ones) mapped for the session, and skip the download of a result that is not there.
                let (n, mib) = {
                    let mut st = self.st();
                    let older = st.ctx.get_mut(&ctx_id).map(|c| std::mem::take(&mut c.retired_mappings));
                    st.quarantine(p.keep_alive.into_iter().chain(older.into_iter().flatten()))
                };
                err!(
                    self,
                    "gpu: kgsl-svm: context {ctx_id}: timestamp {} of draw context {} not retired ({e}); {n} buffers ({mib} MiB) stay mapped",
                    p.kgsl_ts,
                    p.drawctxt_id
                );
                continue;
            }
            let stats = self.sync_pool.download(p.write_bos, ram);
            if stats.copied_bytes > 0 {
                self.telemetry.download_bytes.fetch_add(stats.copied_bytes, Ordering::Relaxed);
            }
            if stats.scan_bytes > 0 {
                self.telemetry.scan_bytes.fetch_add(stats.scan_bytes, Ordering::Relaxed);
            }
            if stats.inv_us > 0 {
                self.telemetry.inv_us.fetch_add(stats.inv_us, Ordering::Relaxed);
            }
            if stats.dl_us > 0 {
                self.telemetry.dl_us.fetch_add(stats.dl_us, Ordering::Relaxed);
            }
            self.telemetry.note_gone(&stats);
            let retired_drop = {
                let mut st = self.st();
                if let Some(c) = st.ctx.get_mut(&ctx_id) {
                    c.note_retired(p.drawctxt_id, p.kgsl_ts);
                    if !c.has_busy_work() {
                        std::mem::take(&mut c.retired_mappings)
                    } else {
                        Vec::new()
                    }
                } else {
                    Vec::new()
                }
            };
            drop(retired_drop);
            drop(p.keep_alive);
        }
    }

    /// Flushes all parked and queued/in-flight submits for `ctx_id`, then drains its `retired_mappings`.
    /// Must be called WITHOUT holding `self.st`.
    fn flush_ctx(&self, ctx_id: u32) {
        let parked: Vec<(u32, PendingSubmit)> = {
            let mut st = self.st();
            st.ctx
                .get_mut(&ctx_id)
                .map(|c| c.pending_ring.drain().map(|(_, p)| (ctx_id, p)).collect())
                .unwrap_or_default()
        };
        self.finish_parked_submits(parked);
        self.waiter.flush_context(ctx_id);
        let dropped = {
            let mut st = self.st();
            st.ctx
                .get_mut(&ctx_id)
                .filter(|c| !c.has_busy_work())
                .map(|c| std::mem::take(&mut c.retired_mappings))
                .unwrap_or_default()
        };
        drop(dropped);
    }

    /// Flushes all parked and queued/in-flight submits across every context, then drains retired mappings.
    /// Must be called WITHOUT holding `self.st`.
    fn flush_everything(&self) {
        let parked: Vec<(u32, PendingSubmit)> = {
            let mut st = self.st();
            let mut out = Vec::new();
            for (&cid, c) in st.ctx.iter_mut() {
                for (_, p) in c.pending_ring.drain() {
                    out.push((cid, p));
                }
            }
            out
        };
        self.finish_parked_submits(parked);
        self.waiter.flush_all();
        let dropped: Vec<Arc<SvmMapping>> = {
            let mut st = self.st();
            let mut out = Vec::new();
            for c in st.ctx.values_mut() {
                if !c.has_busy_work() {
                    out.append(&mut c.retired_mappings);
                }
            }
            out
        };
        drop(dropped);
    }

    // ---- SVM allocation + fixed-VA mapping with overlap flush --------------------------------------------------------
    /// Allocates a KGSL SVM buffer of `alloc_size` bytes and maps it at exact `iova` for context `ctx_id`.
    /// Must be called WITHOUT holding `self.st` so overlapping retired mappings can be flushed cleanly.
    fn alloc_and_map_svm(
        &self,
        ctx_id: u32,
        alloc_size: u64,
        iova: u64,
        gpu_readonly: bool,
    ) -> Result<Arc<SvmMapping>, Errno> {
        // First clear any retired mapping (or stale active mapping) overlapping `[iova, iova + alloc_size)`.
        self.clear_overlapping_va(ctx_id, iova, alloc_size);
        self.evict_guards(iova, alloc_size);

        let mut flags = KGSL_MEMFLAGS_USE_CPU_MAP
            | if self.use_writeback { KGSL_CACHEMODE_WRITEBACK } else { KGSL_CACHEMODE_WRITECOMBINE };
        if self.use_iocoherent {
            flags |= KGSL_MEMFLAGS_IOCOHERENT as u32;
        }
        if gpu_readonly {
            flags |= KGSL_MEMFLAGS_GPUREADONLY;
        }
        self.check_room(alloc_size)?;
        let alloc = self.dev.alloc_svm(alloc_size, flags)?;
        let mmapsize = alloc.mmapsize.max(alloc_size);

        // If KGSL padded `mmapsize` beyond `alloc_size` (e.g. guard page), clear any overlap for the full mmap span.
        if mmapsize > alloc_size {
            self.clear_overlapping_va(ctx_id, iova, mmapsize);
        }

        let ptr = match self.dev.mmap_svm(alloc.id, iova, mmapsize) {
            Ok(p) => p,
            Err(Errno(libc::EEXIST)) => {
                // Flush any remaining in-flight submits / retired mappings on this context and retry once.
                self.flush_ctx(ctx_id);
                match self.dev.mmap_svm(alloc.id, iova, mmapsize) {
                    Ok(p) => p,
                    Err(e) => {
                        self.dev.free_id(alloc.id);
                        return Err(e);
                    }
                }
            }
            Err(e) => {
                self.dev.free_id(alloc.id);
                return Err(e);
            }
        };

        self.live_bytes.fetch_add(mmapsize, Ordering::Relaxed);
        // The guest has put a new BO over any range it once believed backed: that BO is gone.
        if let Some(c) = self.st().ctx.get_mut(&ctx_id) {
            c.unbacked.retain(|&(a, l)| !ranges_overlap(a, l, iova, mmapsize));
        }
        Ok(Arc::new(SvmMapping {
            id: alloc.id,
            iova,
            ptr: ptr as usize,
            mmapsize,
            size: alloc_size,
            use_writeback: self.use_writeback,
            use_iocoherent: self.use_iocoherent,
            dev: self.dev.clone(),
            live: self.live_bytes.clone(),
            hashes: (0..alloc_size.div_ceil(PAGE_SIZE)).map(|_| AtomicU64::new(0)).collect(),
        }))
    }

    /// Maps a guard at each [`KNOWN_FAULT_VAS`] address that neither a guard nor a BO covers (real devices only: the
    /// guards are made by `open`, so a renderer without them never starts any).
    fn reguard_known(&self) {
        let mut st = self.st();
        if !st.guards_on {
            return;
        }
        for &a in &KNOWN_FAULT_VAS {
            let covered =
                st.guards.iter().chain(st.quarantine.values()).any(|m| ranges_overlap(m.iova, m.mmapsize, a, 1))
                    || st.ctx.values().any(|c| {
                        c.objects
                            .values()
                            .filter_map(|b| b.svm.as_ref())
                            .chain(c.retired_mappings.iter())
                            .any(|m| ranges_overlap(m.iova, m.mmapsize, a, 1))
                    });
            if !covered {
                if let Some((b, l)) = self.guards.map(&mut st, a) {
                    (self.log)(
                        1,
                        &format!("gpu: kgsl-svm: guard [0x{b:x}, +{} KiB) mapped again for 0x{a:x}", l >> 10),
                    );
                }
            }
        }
    }

    /// Gives `[iova, iova + len)` to a BO: guard mappings there are dropped (the BO backs the range from now on).
    fn evict_guards(&self, iova: u64, len: u64) {
        let gone: Vec<Arc<SvmMapping>> = {
            let mut st = self.st();
            if !st.guards.iter().any(|g| ranges_overlap(g.iova, g.mmapsize, iova, len)) {
                return;
            }
            let (gone, keep) =
                std::mem::take(&mut st.guards).into_iter().partition(|g| ranges_overlap(g.iova, g.mmapsize, iova, len));
            st.guards = keep;
            gone
        };
        for g in &gone {
            (self.log)(
                1,
                &format!(
                    "gpu: kgsl-svm: guard [0x{:x}, +{} KiB) given to a BO at 0x{iova:x}",
                    g.iova,
                    g.mmapsize >> 10
                ),
            );
        }
    }

    /// Ensures no retired (or idle) mapping in `ctx_id` overlaps `[iova, iova + len)`. Must be called WITHOUT holding `self.st`.
    fn clear_overlapping_va(&self, ctx_id: u32, iova: u64, len: u64) {
        let (need_flush, drop_now) = {
            let mut st = self.st();
            let Some(c) = st.ctx.get_mut(&ctx_id) else { return };
            let mut drop_now = Vec::new();
            if !c.has_busy_work() {
                drop_now.append(&mut c.retired_mappings);
            }
            let overlaps_retired = c.retired_mappings.iter().any(|m| ranges_overlap(m.iova, m.mmapsize, iova, len));
            (overlaps_retired, drop_now)
        };
        drop(drop_now);
        if need_flush {
            self.flush_ctx(ctx_id);
        }
    }

    /// Refuses (`ENOMEM`) an SVM allocation of `size` bytes that would leave the host under [`HOST_FLOOR`] of
    /// `MemAvailable`. Every SVM buffer is host memory beside the guest's locked RAM; past the floor the next KGSL page
    /// allocation ends in the OOM killer (or, with nothing killable, a kernel panic). `MemAvailable` is read again
    /// after [`ROOM_RECHECK_BYTES`] of allocations or [`ROOM_RECHECK_US`], and lowered by what was allocated since.
    fn check_room(&self, size: u64) -> Result<(), Errno> {
        let mut r = lock(&self.room);
        let now = now_us();
        if r.checked_us == 0
            || now.saturating_sub(r.checked_us) >= ROOM_RECHECK_US
            || r.since.saturating_add(size) >= ROOM_RECHECK_BYTES
        {
            let Some(avail) = self.dev.host_available() else { return Ok(()) };
            *r = Room { avail, checked_us: now, since: 0, refused: r.refused };
        }
        let left = r.avail.saturating_sub(r.since);
        if left < size.saturating_add(HOST_FLOOR) {
            r.refused += 1;
            let n = r.refused;
            drop(r);
            err!(
                self,
                "gpu: kgsl-svm: host MemAvailable {} MiB: a {} KiB GPU buffer refused (keeps {} MiB free; refusal {n})",
                left >> 20,
                size >> 10,
                HOST_FLOOR >> 20
            );
            return Err(Errno(libc::ENOMEM));
        }
        r.since += size;
        Ok(())
    }

    /// Records that context `ctx_id`'s guest uses `[iova, iova + len)` for a BO the host could not back; its submits
    /// are refused from now until the range goes ([`Context::unbacked`]).
    fn note_unbacked(&self, ctx_id: u32, iova: u64, len: u64, what: &str, e: Errno) {
        let mut st = self.st();
        st.unbacked_total += 1;
        let Some(c) = st.ctx.get_mut(&ctx_id) else { return };
        if iova != 0 && !c.unbacked.contains(&(iova, len)) {
            c.unbacked.push((iova, len));
        }
        self.bump_async_error(c);
        err!(
            self,
            "gpu: kgsl-svm: context {ctx_id} ({}): {what} at 0x{iova:x} + {} KiB has no GPU memory ({e}); its submits are refused until the guest drops it",
            c.name,
            len >> 10
        );
    }

    // ---- MSM CCMD handlers (called WITHOUT holding `self.st` so flushes/ioctls never deadlock) -----------------------
    fn msm_param(&self, c: &mut Context, param: u32) -> u64 {
        match param {
            MSM_PARAM_GPU_ID => u64::from(self.probe.gpu_id),
            MSM_PARAM_CHIP_ID => self.probe.chip_id,
            MSM_PARAM_GMEM_SIZE => u64::from(self.probe.gmem_size),
            MSM_PARAM_GMEM_BASE => self.probe.gmem_base,
            MSM_PARAM_VA_START => c.va_slice_base,
            MSM_PARAM_VA_SIZE => c.va_slice_size,
            MSM_PARAM_PRIORITIES => u64::from(MAX_PRIORITIES),
            MSM_PARAM_HIGHEST_BANK_BIT => u64::from(self.probe.highest_bank_bit),
            MSM_PARAM_UCHE_TRAP_BASE => self.probe.uche_trap_base,
            MSM_PARAM_FAULTS => {
                c.report_resets = true;
                u64::from(self.read_global_faults(c))
            }
            MSM_PARAM_TIMESTAMP
            | MSM_PARAM_SUSPENDS
            | MSM_PARAM_MAX_FREQ
            | MSM_PARAM_PP_PGTABLE
            | MSM_PARAM_RAYTRACING
            | MSM_PARAM_UBWC_SWIZZLE
            | MSM_PARAM_MACROTILE_MODE => 0,
            _ => 0,
        }
    }

    fn ccmd_ioctl_simple(&self, ctx_id: u32, req: &[u8], len: usize) -> Result<Option<Rsp>, Errno> {
        let ioctl_cmd = le::u32(req, 16);
        let payload_len = ((ioctl_cmd >> 16) & 0x3fff) as usize;
        let req_len = 20usize.checked_add(payload_len).ok_or(Errno(libc::EINVAL))?;
        if len != req_len || payload_len > MAX_IOCTL_PAYLOAD {
            err!(self, "gpu: kgsl-svm: context {ctx_id}: invalid IOCTL_SIMPLE len {len} != {req_len}");
            return Err(Errno(libc::EINVAL));
        }

        let has_out = (ioctl_cmd & IOC_OUT) != 0;
        let rsp_len = 8 + if has_out { payload_len } else { 0 };
        let mut payload = vec![0u8; payload_len];
        payload.copy_from_slice(&req[20..20 + payload_len]);

        let nr = ioctl_cmd & 0xff;
        let iocnr = nr.checked_sub(DRM_COMMAND_BASE);

        match iocnr {
            Some(DRM_MSM_GET_PARAM) => {
                let mut st = self.st();
                let c = st.ctx.get_mut(&ctx_id).ok_or(Errno(libc::EINVAL))?;
                let mut rsp = self.rsp(c, req, rsp_len)?;
                if payload_len < 24 {
                    rsp.set_ret(-libc::EINVAL);
                } else {
                    let param = le::u32(&payload, 4);
                    let val = self.msm_param(c, param);
                    le::put_u64(&mut payload, 8, val);
                    rsp.set_ret(0);
                    if has_out {
                        rsp.0[8..8 + payload_len].copy_from_slice(&payload);
                    }
                }
                Ok(Some(rsp))
            }
            Some(DRM_MSM_SET_PARAM) => {
                let st = self.st();
                let c = st.ctx.get(&ctx_id).ok_or(Errno(libc::EINVAL))?;
                let mut rsp = self.rsp(c, req, rsp_len)?;
                rsp.set_ret(0);
                if has_out {
                    rsp.0[8..8 + payload_len].copy_from_slice(&payload);
                }
                Ok(Some(rsp))
            }
            Some(DRM_MSM_SUBMITQUEUE_NEW) => {
                if payload_len < 12 {
                    let st = self.st();
                    let c = st.ctx.get(&ctx_id).ok_or(Errno(libc::EINVAL))?;
                    let mut rsp = self.rsp(c, req, rsp_len)?;
                    rsp.set_ret(-libc::EINVAL);
                    return Ok(Some(rsp));
                }
                let _prio = le::u32(&payload, 4);
                let flags = KGSL_CONTEXT_SAVE_GMEM
                    | KGSL_CONTEXT_NO_GMEM_ALLOC
                    | KGSL_CONTEXT_PREAMBLE
                    | KGSL_CONTEXT_USER_GENERATED_TS;
                let created = self.dev.drawctxt_create(flags);

                let mut st = self.st();
                let c = st.ctx.get_mut(&ctx_id).ok_or(Errno(libc::EINVAL))?;
                let mut rsp = self.rsp(c, req, rsp_len)?;
                match created {
                    Ok(drawctxt_id) => {
                        let ring_idx = MAX_PRIORITIES;
                        c.queues.insert(drawctxt_id, ring_idx);
                        le::put_u32(&mut payload, 8, drawctxt_id);
                        rsp.set_ret(0);
                    }
                    Err(e) => {
                        err!(self, "gpu: kgsl-svm: context {ctx_id}: DRAWCTXT_CREATE failed: {e}");
                        rsp.set_ret(-e.0);
                    }
                }
                if has_out {
                    rsp.0[8..8 + payload_len].copy_from_slice(&payload);
                }
                Ok(Some(rsp))
            }
            Some(DRM_MSM_SUBMITQUEUE_CLOSE) => {
                if payload_len < 4 {
                    let st = self.st();
                    let c = st.ctx.get(&ctx_id).ok_or(Errno(libc::EINVAL))?;
                    let mut rsp = self.rsp(c, req, rsp_len)?;
                    rsp.set_ret(-libc::EINVAL);
                    return Ok(Some(rsp));
                }
                let drawctxt_id = le::u32(&payload, 0);
                // Flush in-flight work before destroying the draw context so waiter never races destroy.
                self.flush_ctx(ctx_id);
                let removed = {
                    let mut st = self.st();
                    let c = st.ctx.get_mut(&ctx_id).ok_or(Errno(libc::EINVAL))?;
                    c.retired_ts.remove(&drawctxt_id);
                    c.queues.remove(&drawctxt_id).is_some()
                };
                if removed {
                    self.dev.drawctxt_destroy(drawctxt_id);
                }
                let st = self.st();
                let c = st.ctx.get(&ctx_id).ok_or(Errno(libc::EINVAL))?;
                let mut rsp = self.rsp(c, req, rsp_len)?;
                rsp.set_ret(0);
                if has_out {
                    rsp.0[8..8 + payload_len].copy_from_slice(&payload);
                }
                Ok(Some(rsp))
            }
            _ => {
                err!(self, "gpu: kgsl-svm: context {ctx_id}: unsupported IOCTL_SIMPLE 0x{ioctl_cmd:08x}");
                let st = self.st();
                let c = st.ctx.get(&ctx_id).ok_or(Errno(libc::EINVAL))?;
                let mut rsp = self.rsp(c, req, rsp_len)?;
                rsp.set_ret(-libc::EINVAL);
                Ok(Some(rsp))
            }
        }
    }

    fn ccmd_gem_new(&self, ctx_id: u32, req: &[u8]) -> Result<Option<Rsp>, Errno> {
        let iova = le::u64(req, 16);
        let size = le::u64(req, 24);
        let flags = le::u32(req, 32);
        let blob_id = le::u32(req, 36);

        let mut st = self.st();
        let c = st.ctx.get_mut(&ctx_id).ok_or(Errno(libc::EINVAL))?;
        let Some(alloc_size) = align_up_page(size).filter(|&s| s > 0) else {
            self.bump_async_error(c);
            return Err(Errno(libc::EINVAL));
        };
        if blob_id == 0 || c.pending_gems.contains_key(&blob_id) || c.pending_gems.len() >= PENDING_MAX {
            err!(self, "gpu: kgsl-svm: context {ctx_id}: invalid GEM_NEW blob_id={blob_id}");
            self.bump_async_error(c);
            return Err(Errno(libc::EINVAL));
        }
        c.pending_gems.insert(blob_id, PendingGem { iova, size, alloc_size, flags: flags & !MSM_BO_GUEST_ALLOC });
        Ok(None)
    }

    fn ccmd_gem_set_iova(&self, ctx_id: u32, req: &[u8]) -> Result<Option<Rsp>, Errno> {
        let iova = le::u64(req, 16);
        let res_id = le::u32(req, 24);

        // Inspect current state under lock, then drop lock before any unmap/flush/alloc/mmap.
        enum Plan {
            AlreadyMapped,
            Unmap(Option<Arc<SvmMapping>>),
            OutOfSlice(u64),
            Map { alloc_size: u64, gpu_readonly: bool, old_svm: Option<Arc<SvmMapping>> },
        }

        // The BO's old write-back ownership, ended (outside `st`) when its mapping goes or moves.
        let mut ended: Option<Arc<BoLife>> = None;
        let plan = {
            let mut st = self.st();
            let c = st.ctx.get_mut(&ctx_id).ok_or(Errno(libc::EINVAL))?;
            let busy = c.has_busy_work();
            let (slice_base, slice_size) = (c.va_slice_base, c.va_slice_size);
            let Some(bo) = c.objects.get_mut(&res_id) else {
                // Matches drm2kgsl_renderer.c: unknown res_id (e.g. 2D boot framebuffer) is ignored, not escalated.
                err!(
                    self,
                    "gpu: kgsl-svm: context {ctx_id} ({}): GEM_SET_IOVA unknown res_id={res_id} (ignored)",
                    c.name
                );
                return Ok(None);
            };
            if bo.failed_iova != 0 && bo.failed_iova != iova {
                // The guest moves or drops a BO the host never backed: its old range is no longer in use.
                let failed = std::mem::take(&mut bo.failed_iova);
                c.unbacked.retain(|&(a, _)| a != failed);
            }
            if iova == 0 {
                bo.iova = 0;
                bo.uploaded_once = false;
                let old = bo.svm.take();
                ended = Some(std::mem::replace(&mut bo.life, BoLife::new()));
                if busy {
                    if let Some(m) = old {
                        c.retired_mappings.push(m);
                    }
                    Plan::Unmap(None)
                } else {
                    Plan::Unmap(old)
                }
            } else if bo.iova == iova && bo.svm.is_some() {
                Plan::AlreadyMapped
            } else if !iova_in_range(slice_base, slice_size, iova, bo.alloc_size) {
                let alloc_size = bo.alloc_size;
                err!(
                    self,
                    "gpu: kgsl-svm: context {ctx_id}: GEM_SET_IOVA res_id={res_id} iova=0x{iova:x} size=0x{alloc_size:x} outside slice [0x{slice_base:x}, +0x{slice_size:x})"
                );
                bo.failed_iova = iova;
                Plan::OutOfSlice(alloc_size)
            } else {
                let alloc_size = bo.alloc_size;
                let gpu_readonly = bo.gpu_readonly;
                let old = bo.svm.take();
                ended = Some(std::mem::replace(&mut bo.life, BoLife::new()));
                bo.iova = 0;
                bo.uploaded_once = false;
                let drop_old = if busy {
                    if let Some(m) = old {
                        c.retired_mappings.push(m);
                    }
                    None
                } else {
                    old
                };
                Plan::Map { alloc_size, gpu_readonly, old_svm: drop_old }
            }
        };
        if let Some(life) = ended {
            life.end();
        }

        match plan {
            Plan::AlreadyMapped => Ok(None),
            Plan::OutOfSlice(alloc_size) => {
                self.note_unbacked(ctx_id, iova, alloc_size, &format!("res {res_id}"), Errno(libc::ERANGE));
                Ok(None)
            }
            Plan::Unmap(old) => {
                drop(old);
                Ok(None)
            }
            Plan::Map { alloc_size, gpu_readonly, old_svm } => {
                drop(old_svm);
                match self.alloc_and_map_svm(ctx_id, alloc_size, iova, gpu_readonly) {
                    Ok(svm) => {
                        let mut st = self.st();
                        if let Some(bo) = st.ctx.get_mut(&ctx_id).and_then(|c| c.objects.get_mut(&res_id)) {
                            bo.iova = iova;
                            bo.svm = Some(svm);
                            bo.uploaded_once = false;
                            bo.failed_iova = 0;
                        }
                        Ok(None)
                    }
                    Err(e) => {
                        err!(
                            self,
                            "gpu: kgsl-svm: context {ctx_id}: GEM_SET_IOVA res_id={res_id} iova=0x{iova:x} map failed: {e}"
                        );
                        if let Some(bo) = self.st().ctx.get_mut(&ctx_id).and_then(|c| c.objects.get_mut(&res_id)) {
                            bo.failed_iova = iova;
                        }
                        self.note_unbacked(ctx_id, iova, alloc_size, &format!("res {res_id}"), e);
                        Ok(None)
                    }
                }
            }
        }
    }

    fn ccmd_gem_cpu_prep(&self, ctx_id: u32, req: &[u8]) -> Result<Option<Rsp>, Errno> {
        let _res_id = le::u32(req, 16);
        let op = le::u32(req, 20);
        let st = self.st();
        let c = st.ctx.get(&ctx_id).ok_or(Errno(libc::EINVAL))?;
        let mut rsp = self.rsp(c, req, 8)?;
        if (op & MSM_PREP_NOSYNC) == 0 && c.has_busy_work() {
            rsp.set_ret(-libc::EBUSY);
        } else {
            rsp.set_ret(0);
        }
        Ok(Some(rsp))
    }

    fn ccmd_gem_set_name(&self, ctx_id: u32, req: &[u8], len: usize) -> Result<Option<Rsp>, Errno> {
        let res_id = le::u32(req, 16);
        let name_len = le::u32(req, 20) as usize;
        let take = name_len.min(len.saturating_sub(24));
        let mut raw = &req[24..24 + take];
        while raw.last() == Some(&0) {
            raw = &raw[..raw.len() - 1];
        }

        let mut st = self.st();
        let c = st.ctx.get_mut(&ctx_id).ok_or(Errno(libc::EINVAL))?;
        if let Some(bo) = c.objects.get_mut(&res_id) {
            match raw {
                b"map" => {
                    bo.mappable = true;
                    bo.cache_idle = false;
                }
                b"idl" => {
                    bo.cache_idle = true;
                }
                b"act" => {
                    bo.cache_idle = false;
                }
                b"ro" => {
                    bo.gpu_readonly = true;
                }
                _ => {}
            }
        }
        Ok(None)
    }

    fn ccmd_gem_upload(&self, ctx_id: u32, req: &[u8], len: usize) -> Result<Option<Rsp>, Errno> {
        let res_id = le::u32(req, 16);
        let pad = le::u32(req, 20);
        let off = u64::from(le::u32(req, 24));
        let upload_len = le::u32(req, 28) as usize;
        if pad != 0 || upload_len > len.saturating_sub(32) {
            return Err(Errno(libc::EINVAL));
        }

        let (svm, entries) = {
            let st = self.st();
            let c = st.ctx.get(&ctx_id).ok_or(Errno(libc::EINVAL))?;
            let bo = c.objects.get(&res_id).ok_or(Errno(libc::ENOENT))?;
            if off.checked_add(upload_len as u64).is_none_or(|end| end > bo.size.max(bo.alloc_size)) {
                return Err(Errno(libc::EFAULT));
            }
            let entries = match st.res.get(&res_id).map(|r| &r.kind) {
                Some(ResKind::Guest { entries, .. }) => Some(entries.clone()),
                _ => None,
            };
            (bo.svm.clone(), entries)
        };

        let payload = &req[32..32 + upload_len];
        if let Some(entries) = entries {
            write_guest_entries(&entries, self.ram_host, self.ram_phys, self.ram_size, off, payload);
        }
        if let Some(svm) = svm {
            if off + upload_len as u64 <= svm.size && svm.ptr != 0 {
                // SAFETY: `off + upload_len <= svm.size` checked above; `svm` is pinned by `Arc`.
                unsafe {
                    std::ptr::copy_nonoverlapping(payload.as_ptr(), (svm.ptr + off as usize) as *mut u8, upload_len);
                }
                // Both copies changed outside the page fingerprints: mark those pages unknown (compared byte by byte).
                if upload_len > 0 {
                    let first = (off / PAGE_SIZE) as usize;
                    let last = ((off + upload_len as u64 - 1) / PAGE_SIZE) as usize;
                    for slot in svm.hashes.iter().take(last + 1).skip(first) {
                        slot.store(0, Ordering::Relaxed);
                    }
                }
                if svm.needs_sync_cache() && upload_len > 0 {
                    let _ = self.dev.sync_cache(
                        svm.id,
                        off,
                        upload_len as u64,
                        KGSL_GPUMEM_CACHE_TO_GPU | KGSL_GPUMEM_CACHE_RANGE,
                    );
                }
            }
        }
        Ok(None)
    }

    fn ccmd_gem_submit(&self, ctx_id: u32, req: &[u8], len: usize) -> Result<Option<Rsp>, Errno> {
        let queue_id = le::u32(req, 20);
        let nr_bos = le::u32(req, 24) as usize;
        let nr_cmds = le::u32(req, 28) as usize;
        let fence = le::u32(req, 32);

        let bos_bytes = nr_bos.checked_mul(16).ok_or(Errno(libc::ENOSPC))?;
        let cmds_bytes = nr_cmds.checked_mul(32).ok_or(Errno(libc::ENOSPC))?;
        let need = 36usize.checked_add(bos_bytes).and_then(|v| v.checked_add(cmds_bytes)).ok_or(Errno(libc::ENOSPC))?;
        if need > len {
            err!(self, "gpu: kgsl-svm: context {ctx_id}: GEM_SUBMIT out of bounds (bos={nr_bos}, cmds={nr_cmds})");
            return Err(Errno(libc::ENOSPC));
        }
        if nr_cmds == 0 {
            return Ok(None);
        }

        let bos_off = 36;
        let cmds_off = 36 + bos_bytes;

        // Determine if we need to flush this context or all contexts (for cross-context shared BOs) before uploading.
        // Note: Darwin Turnip (`tu_knl_darwin_virtgpu.cc`) only lists the IB1 command-stream BO(s) in `GEM_SUBMIT.bos`
        // (relying on zero-copy guest RAM for IB2s, shaders, descriptors, and IOSurfaces), so we must consider ALL
        // mapped BOs attached to this context, not just the ones named in `GEM_SUBMIT.bos`.
        let (flush_all, flush_ctx) = {
            let st = self.st();
            let c = st.ctx.get(&ctx_id).ok_or(Errno(libc::EINVAL))?;
            let any_shared_bo = c
                .objects
                .iter()
                .any(|(res_id, bo)| bo.svm.is_some() && !bo.cache_idle && st.res.get(res_id).is_some_and(|r| r.shared));
            let other_busy = any_shared_bo && st.ctx.iter().any(|(&id, oc)| id != ctx_id && oc.has_busy_work());
            (other_busy, c.has_busy_work())
        };

        if flush_all {
            self.flush_everything();
        } else if flush_ctx {
            self.flush_ctx(ctx_id);
        }

        // Validate queue, inspect reset status, build IB list, and gather BOs to sync.
        let (ring_idx, report_resets, kcmds, uploads, write_bos, keep_alive) = {
            let mut st = self.st();
            let State { ctx, res, refused_total, .. } = &mut *st;
            let c = ctx.get_mut(&ctx_id).ok_or(Errno(libc::EINVAL))?;
            let Some(&ring_idx) = c.queues.get(&queue_id) else {
                err!(self, "gpu: kgsl-svm: context {ctx_id}: unknown submitqueue {queue_id}");
                return Err(Errno(libc::EINVAL));
            };
            if let Some((a, l)) = c.unbacked.first().copied().or(c.gpu_fault.map(|a| (a, 0))) {
                // The guest's GPU addresses include a BO the host could not back: on SM6125 the GPU's read of it is
                // a translation fault, an XPU violation and a TrustZone reset of the phone. The work never reaches
                // KGSL; the client sees a lost device (faults + async error) and its fence retires at once.
                c.refused += 1;
                let (n, ranges) = (c.refused, c.unbacked.len());
                self.bump_async_error(c);
                self.bump_global_faults(c);
                let name = c.name.clone();
                *refused_total += 1;
                drop(st);
                if n == 1 || n % 100 == 0 {
                    err!(
                        self,
                        "gpu: kgsl-svm: context {ctx_id} ({name}): submit {n} refused: {ranges} BOs without GPU memory, or a GPU page fault (first 0x{a:x} + {} KiB)",
                        l >> 10
                    );
                }
                return Ok(None);
            }

            let mut kcmds = Vec::with_capacity(nr_cmds);
            let mut cmd_bo_inline = [0u32; 8];
            let mut cmd_bo_len = 0usize;
            let mut cmd_bo_overflow: Option<HashSet<u32>> = None;
            for i in 0..nr_cmds {
                let off = cmds_off + i * 32;
                let cmd_type = le::u32(req, off);
                if cmd_type != MSM_SUBMIT_CMD_BUF && cmd_type != MSM_SUBMIT_CMD_IB_TARGET_BUF {
                    continue;
                }
                let submit_idx = le::u32(req, off + 4) as usize;
                let submit_offset = le::u32(req, off + 8);
                let cmd_size = le::u32(req, off + 12);
                if submit_idx >= nr_bos {
                    err!(self, "gpu: kgsl-svm: context {ctx_id}: submit_idx {submit_idx} >= nr_bos {nr_bos}");
                    return Err(Errno(libc::EINVAL));
                }
                let res_id = le::u32(req, bos_off + submit_idx * 16 + 4);
                let Some(bo) = c.objects.get(&res_id) else {
                    err!(self, "gpu: kgsl-svm: context {ctx_id}: cmd bo res_id={res_id} missing");
                    return Err(Errno(libc::EINVAL));
                };
                let Some(svm) = bo.svm.as_ref() else {
                    err!(self, "gpu: kgsl-svm: context {ctx_id}: cmd bo res_id={res_id} unmapped");
                    return Err(Errno(libc::EINVAL));
                };
                if u64::from(submit_offset) > bo.alloc_size
                    || u64::from(cmd_size) > bo.alloc_size - u64::from(submit_offset)
                {
                    err!(
                        self,
                        "gpu: kgsl-svm: context {ctx_id}: submit range out of bounds res_id={res_id} off=0x{submit_offset:x} sz=0x{cmd_size:x} alloc=0x{:x}",
                        bo.alloc_size
                    );
                    return Err(Errno(libc::EINVAL));
                }
                if let Some(set) = cmd_bo_overflow.as_mut() {
                    set.insert(res_id);
                } else if !cmd_bo_inline[..cmd_bo_len].contains(&res_id) {
                    if cmd_bo_len < cmd_bo_inline.len() {
                        cmd_bo_inline[cmd_bo_len] = res_id;
                        cmd_bo_len += 1;
                    } else {
                        let mut set = HashSet::with_capacity(nr_cmds);
                        set.extend(cmd_bo_inline.iter().copied());
                        set.insert(res_id);
                        cmd_bo_overflow = Some(set);
                    }
                }
                kcmds.push(CmdIb {
                    id: svm.id,
                    gpuaddr: bo.iova + u64::from(submit_offset),
                    size: u64::from(cmd_size),
                    offset: u64::from(submit_offset),
                    flags: KGSL_CMDLIST_IB,
                });
            }

            if kcmds.is_empty() {
                return Ok(None);
            }

            // Sync ALL mapped BOs in this context, not only `req.bos[0..nr_bos]`: Darwin Turnip's
            // `tu_knl_darwin_virtgpu.cc` only populates `GEM_SUBMIT.bos` with the IB1 command-stream BO(s), while
            // secondary command buffers (IB2), shaders, descriptor pools, uniforms, textures, and IOSurfaces live in
            // other mapped BOs of the same context.
            let mut uploads = Vec::with_capacity(c.objects.len());
            let mut write_bos = Vec::with_capacity(c.objects.len());
            let mut keep_alive = Vec::with_capacity(c.objects.len());

            for (&res_id, bo) in c.objects.iter_mut() {
                let Some(svm) = bo.svm.clone() else { continue };
                keep_alive.push(svm.clone());

                let is_cmd_bo = match &cmd_bo_overflow {
                    Some(set) => set.contains(&res_id),
                    None => cmd_bo_inline[..cmd_bo_len].contains(&res_id),
                };
                if is_cmd_bo {
                    bo.cache_idle = false;
                }
                if bo.cache_idle {
                    continue;
                }
                let Some(r) = res.get(&res_id) else { continue };
                let ResKind::Guest { entries, .. } = &r.kind else { continue };

                let needs_sync = bo.mappable || r.shared || is_cmd_bo;
                if needs_sync {
                    let force_full = !bo.uploaded_once && !svm.use_writeback;
                    uploads.push(UploadBo { svm: svm.clone(), entries: entries.clone(), force_full });
                    bo.uploaded_once = true;
                }
                if (bo.mappable || r.shared) && !bo.gpu_readonly {
                    write_bos.push(DownloadBo { svm, entries: entries.clone(), life: bo.life.clone() });
                }
            }

            (ring_idx, c.report_resets, kcmds, uploads, write_bos, keep_alive)
        };

        // Check for guilty GPU reset on this draw context before submitting (matches drm2kgsl_renderer.c).
        if report_resets {
            if let Ok(status) = self.dev.reset_stat(queue_id) {
                if status != KGSL_CTX_STAT_NO_ERROR && status != KGSL_CTX_STAT_INNOCENT_CONTEXT_RESET_EXT {
                    let st = self.st();
                    if let Some(c) = st.ctx.get(&ctx_id) {
                        let count = self.bump_global_faults(c);
                        let blame =
                            if status == KGSL_CTX_STAT_GUILTY_CONTEXT_RESET_EXT { "guilty" } else { "involved" };
                        err!(
                            self,
                            "gpu: kgsl-svm: queue {queue_id}: GPU reset with context {ctx_id} {blame} (fault {count})"
                        );
                    }
                }
            }
        }

        // Diff-upload modified 4 KiB pages into KGSL SVM buffers outside the state lock (parallelized for > 1 MiB).
        let up_stats = self.sync_pool.upload(uploads, self.guest_ram());
        if up_stats.copied_bytes > 0 {
            self.telemetry.upload_bytes.fetch_add(up_stats.copied_bytes, Ordering::Relaxed);
        }
        if up_stats.scan_bytes > 0 {
            self.telemetry.scan_bytes.fetch_add(up_stats.scan_bytes, Ordering::Relaxed);
        }
        if up_stats.total_us > 0 {
            self.telemetry.up_us.fetch_add(up_stats.total_us, Ordering::Relaxed);
        }

        // A known fault address whose BO went away gets its guard back before the GPU runs again.
        self.reguard_known();

        // Bias guest seqno by +1 so ts=0 (KGSL's reserved unused timestamp) is never submitted.
        let kgsl_ts = fence.wrapping_add(1);
        if let Err(e) = self.dev.gpu_command(queue_id, kgsl_ts, &kcmds) {
            err!(self, "gpu: kgsl-svm: context {ctx_id}: GPU_COMMAND failed: {e}");
            let st = self.st();
            if let Some(c) = st.ctx.get(&ctx_id) {
                self.bump_async_error(c);
            }
            return Ok(None); // async error, not a protocol error
        }

        let mut st = self.st();
        st.submits_period += 1;
        if let Some(c) = st.ctx.get_mut(&ctx_id) {
            c.pending_ring.insert(ring_idx, PendingSubmit { drawctxt_id: queue_id, kgsl_ts, write_bos, keep_alive });
        }
        Ok(None)
    }

    fn ccmd_submitqueue_query(&self, ctx_id: u32, req: &[u8]) -> Result<Option<Rsp>, Errno> {
        let _queue_id = le::u32(req, 16);
        let param = le::u32(req, 20);
        let req_len = (le::u32(req, 24) as usize).min(MAX_QUERY_LEN);

        let st = self.st();
        let c = st.ctx.get(&ctx_id).ok_or(Errno(libc::EINVAL))?;
        let mut rsp = self.rsp(c, req, 12 + req_len)?;
        rsp.set_ret(0);
        if param == MSM_SUBMITQUEUE_PARAM_FAULTS && req_len >= 4 {
            let faults = self.read_global_faults(c);
            le::put_u32(&mut rsp.0, 8, 4);
            le::put_u32(&mut rsp.0, 12, faults);
        } else {
            le::put_u32(&mut rsp.0, 8, 0);
        }
        Ok(Some(rsp))
    }

    fn ccmd_wait_fence(&self, ctx_id: u32, req: &[u8]) -> Result<Option<Rsp>, Errno> {
        let queue_id = le::u32(req, 16);
        let fence = le::u32(req, 20);
        let kgsl_ts = fence.wrapping_add(1);

        let already_retired = {
            let st = self.st();
            let c = st.ctx.get(&ctx_id).ok_or(Errno(libc::EINVAL))?;
            c.ts_retired(queue_id, kgsl_ts)
        };

        let ret = if already_retired {
            0
        } else {
            match self.dev.wait_timestamp(queue_id, kgsl_ts, 0) {
                Ok(()) => {
                    // GPU finished this timestamp: flush waiter so shadow downloads complete before guest reads RAM.
                    self.flush_ctx(ctx_id);
                    0
                }
                Err(e) => -e.0,
            }
        };

        let st = self.st();
        let c = st.ctx.get(&ctx_id).ok_or(Errno(libc::EINVAL))?;
        let mut rsp = self.rsp(c, req, 8)?;
        rsp.set_ret(ret);
        Ok(Some(rsp))
    }

    fn dispatch(&self, ctx_id: u32, cmd: u32, req: &[u8], len: usize) -> Result<Option<Rsp>, Errno> {
        match cmd {
            MSM_CCMD_NOP | MSM_CCMD_SET_DEBUGINFO => Ok(None),
            MSM_CCMD_IOCTL_SIMPLE => self.ccmd_ioctl_simple(ctx_id, req, len),
            MSM_CCMD_GEM_NEW => self.ccmd_gem_new(ctx_id, req),
            MSM_CCMD_GEM_SET_IOVA => self.ccmd_gem_set_iova(ctx_id, req),
            MSM_CCMD_GEM_CPU_PREP => self.ccmd_gem_cpu_prep(ctx_id, req),
            MSM_CCMD_GEM_SET_NAME => self.ccmd_gem_set_name(ctx_id, req, len),
            MSM_CCMD_GEM_SUBMIT => self.ccmd_gem_submit(ctx_id, req, len),
            MSM_CCMD_GEM_UPLOAD => self.ccmd_gem_upload(ctx_id, req, len),
            MSM_CCMD_SUBMITQUEUE_QUERY => self.ccmd_submitqueue_query(ctx_id, req),
            MSM_CCMD_WAIT_FENCE => self.ccmd_wait_fence(ctx_id, req),
            _ => Err(Errno(libc::EINVAL)),
        }
    }

    fn report(&self, now: u64) {
        let mut st = self.st();
        if st.since == 0 {
            st.since = now;
            return;
        }
        if now.saturating_sub(st.since) < 10_000_000 {
            return;
        }
        let secs = (now - st.since) / 1_000_000;
        let figs = self.waiter.figures();
        let retired = figs.retired.load(Ordering::Relaxed);
        let sum_us = figs.sum_us.swap(0, Ordering::Relaxed);
        let max_us = figs.max_us.swap(0, Ordering::Relaxed);
        let gpu_us = figs.gpu_us.swap(0, Ordering::Relaxed);
        let fences_n = retired.saturating_sub(st.retired_said);
        let submits = std::mem::take(&mut st.submits_period);
        let up_us = self.telemetry.up_us.swap(0, Ordering::Relaxed);
        let inv_us = self.telemetry.inv_us.swap(0, Ordering::Relaxed);
        let dl_us = self.telemetry.dl_us.swap(0, Ordering::Relaxed);
        let scan_kib = self.telemetry.scan_bytes.swap(0, Ordering::Relaxed) >> 10;
        let up_kib = self.telemetry.upload_bytes.swap(0, Ordering::Relaxed) >> 10;
        let dl_kib = self.telemetry.download_bytes.swap(0, Ordering::Relaxed) >> 10;
        st.retired_said = retired;
        st.since = now;
        let safety = format!(
            "kgsl {} MiB held; unbacked BOs {}, submits refused {}, not retired {} ({} MiB kept mapped), buffers refused for host memory {}, write-backs skipped for dropped BOs {} ({} KiB)",
            self.live_bytes.load(Ordering::Relaxed) >> 20,
            st.unbacked_total,
            st.refused_total,
            figs.not_retired.load(Ordering::Relaxed),
            st.quarantine_bytes >> 20,
            lock(&self.room).refused,
            self.telemetry.gone_bos.load(Ordering::Relaxed),
            self.telemetry.gone_bytes.load(Ordering::Relaxed) >> 10,
        );
        drop(st);

        if fences_n != 0 || submits != 0 {
            // Pages read and found unchanged (by fingerprint or byte compare), so neither copied up nor back.
            let same_kib = scan_kib.saturating_sub(up_kib + dl_kib);
            let mean_us = sum_us.checked_div(fences_n).unwrap_or(0);
            let gpu_mean = gpu_us.checked_div(fences_n).unwrap_or(0);
            let up_mean = up_us.checked_div(submits).unwrap_or(0);
            let dl_den = if fences_n != 0 { fences_n } else { submits };
            let inv_mean = inv_us.checked_div(dl_den).unwrap_or(0);
            let dl_mean = dl_us.checked_div(dl_den).unwrap_or(0);
            (self.log)(
                1,
                &format!(
                    "gpu: {secs} s host: kgsl-svm fences {fences_n}, mean {mean_us} us max {max_us} us \
                     (gpu {gpu_mean} us, up {up_mean} us, inv {inv_mean} us, dl {dl_mean} us); \
                     submits {submits}, scan {scan_kib} KiB (unchanged {same_kib} KiB), upload {up_kib} KiB, download {dl_kib} KiB; {safety}"
                ),
            );
        }
    }
}

impl Gpu3d for KgslSvm {
    fn capset_count(&self) -> u32 {
        1
    }

    fn capset_info(&self, index: u32) -> Option<(u32, u32, u32)> {
        (index == 0).then_some((gpu3d::CAPSET_DRM, 0, CAPSET_SIZE as u32))
    }

    fn capset(&self, id: u32, _version: u32, out: &mut [u8]) -> usize {
        if id != gpu3d::CAPSET_DRM || out.len() < self.capset.len() {
            return 0;
        }
        out[..self.capset.len()].copy_from_slice(&self.capset);
        self.capset.len()
    }

    fn ctx_create(&self, ctx_id: u32, capset: u32, name: &[u8]) -> Result<(), Errno> {
        if capset != gpu3d::CAPSET_DRM {
            return Err(Errno(libc::EINVAL));
        }
        let mut st = self.st();
        if st.ctx.contains_key(&ctx_id) {
            return Err(Errno(libc::EEXIST));
        }
        let slice_idx = (0..self.nslices).find(|&i| (st.used_slices & (1u32 << i)) == 0).ok_or_else(|| {
            err!(self, "gpu: kgsl-svm: context {ctx_id}: out of VA slices ({} active)", self.nslices);
            Errno(libc::ENOMEM)
        })?;
        st.used_slices |= 1u32 << slice_idx;
        let va_slice_base = self.probe.va_start + (slice_idx as u64) * self.slice_size;
        let va_slice_size = self.slice_size;

        let name = String::from_utf8_lossy(name).into_owned();
        st.context_lines += 1;
        let k = st.context_lines;
        if k <= 400 || k.is_multiple_of(100) {
            (self.log)(
                1,
                &format!(
                    "gpu: context {ctx_id} {name}: kgsl-svm slice {slice_idx} [0x{va_slice_base:x}, +{} MiB)",
                    va_slice_size >> 20
                ),
            );
        }

        st.ctx.insert(
            ctx_id,
            Context {
                name,
                va_slice_idx: slice_idx,
                va_slice_base,
                va_slice_size,
                shmem: None,
                pending_gems: HashMap::new(),
                objects: HashMap::new(),
                queues: HashMap::new(),
                retired_ts: HashMap::new(),
                pending_ring: HashMap::new(),
                in_flight: 0,
                retired_mappings: Vec::new(),
                report_resets: false,
                unbacked: Vec::new(),
                refused: 0,
                gpu_fault: None,
            },
        );
        Ok(())
    }

    fn ctx_destroy(&self, ctx_id: u32) {
        // Flush any parked or in-flight submits first so all SvmMappings drop before the VA slice is reused.
        self.flush_ctx(ctx_id);

        let (gone, queues) = {
            let mut st = self.st();
            let Some(mut c) = st.ctx.remove(&ctx_id) else { return };
            st.used_slices &= !(1u32 << c.va_slice_idx);
            for &res_id in c.objects.keys() {
                if let Some(r) = st.res.get_mut(&res_id) {
                    r.attach_count = r.attach_count.saturating_sub(1);
                }
            }
            let queues: Vec<u32> = c.queues.keys().copied().collect();
            c.queues.clear();
            (c, queues)
        };

        // Destroy draw contexts and drop all SvmMappings outside `self.st`.
        for drawctxt_id in queues {
            self.dev.drawctxt_destroy(drawctxt_id);
        }
        for bo in gone.objects.values() {
            bo.life.end();
        }
        drop(gone);
    }

    fn submit(&self, ctx_id: u32, commands: &[u8]) -> Result<(), Errno> {
        if !self.st().ctx.contains_key(&ctx_id) {
            return Err(Errno(libc::EINVAL));
        }
        let size = commands.len();
        let mut at = 0usize;
        while size - at >= HDR {
            let h = &commands[at..];
            let cmd = le::u32(h, 0);
            let len = le::u32(h, 4) as usize;
            let rsp_off = le::u32(h, 12);
            // MSM native-context wire protocol requires 4-byte alignment (drm2kgsl_renderer.c: ccmd_alignment = 4).
            if len > size - at || len < HDR || !len.is_multiple_of(4) || !rsp_off.is_multiple_of(4) {
                err!(
                    self,
                    "gpu: kgsl-svm: context {ctx_id}: invalid ccmd len {len} (rsp_off {rsp_off}) in {} left",
                    size - at
                );
                return Err(Errno(libc::EINVAL));
            }
            let Some(&need) = CCMD_REQ_SIZE.get(cmd as usize).filter(|&&n| n != 0) else {
                err!(self, "gpu: kgsl-svm: context {ctx_id}: unknown ccmd {cmd}");
                return Err(Errno(libc::EINVAL));
            };
            let mut req = vec![0u8; len.max(need)];
            req[..len].copy_from_slice(&h[..len]);

            match self.dispatch(ctx_id, cmd, &req, len) {
                Ok(rsp) => {
                    let st = self.st();
                    if let Some(c) = st.ctx.get(&ctx_id) {
                        self.respond(c, &req, rsp);
                    }
                }
                Err(e) => {
                    (self.log)(
                        2,
                        &format!("gpu: kgsl-svm: context {ctx_id}: {} failed: {e}", CCMD_NAMES[cmd as usize]),
                    );
                    return Err(e);
                }
            }
            at += len;
        }
        if at != size {
            err!(self, "gpu: kgsl-svm: context {ctx_id}: {} trailing bytes after last ccmd", size - at);
            return Err(Errno(libc::EINVAL));
        }
        self.report(now_us());
        Ok(())
    }

    fn submit_fence(&self, ctx_id: u32, ring: u32, fence: u64) -> Result<(), Errno> {
        if ring > MAX_PRIORITIES {
            return Err(Errno(libc::EINVAL));
        }
        let action = {
            let mut st = self.st();
            let c = st.ctx.get_mut(&ctx_id).ok_or(Errno(libc::EINVAL))?;
            if ring == 0 {
                None
            } else if let Some(pending) = c.pending_ring.remove(&ring) {
                c.in_flight += 1;
                Some(Some(pending))
            } else if c.in_flight > 0 {
                // Keep FIFO fence ordering behind earlier in-flight submits on this context.
                Some(None)
            } else {
                None
            }
        };

        match action {
            None => {
                self.retire_now(ctx_id, ring, fence);
                Ok(())
            }
            Some(None) => {
                self.waiter.enqueue(WaitJob {
                    ctx_id,
                    ring_idx: ring,
                    virtio_fence: fence,
                    drawctxt_id: 0,
                    kgsl_ts: 0,
                    on_done: Box::new(|_| {}),
                });
                Ok(())
            }
            Some(Some(pending)) => {
                let st = self.st.clone();
                let sync_pool = self.sync_pool.clone();
                let telemetry = self.telemetry.clone();
                let ram = self.guest_ram();
                let PendingSubmit { drawctxt_id, kgsl_ts, write_bos, keep_alive } = pending;

                let log = self.log;
                let on_done = Box::new(move |retired: bool| {
                    if !retired {
                        // KGSL never said this submit finished: keep its buffers and the context's retired ones mapped
                        // for the session (a GPU read of a freed address resets SM6125 through TrustZone).
                        let (n, mib) = {
                            let mut g = st.lock().unwrap_or_else(std::sync::PoisonError::into_inner);
                            let older = g.ctx.get_mut(&ctx_id).map(|c| {
                                c.in_flight = c.in_flight.saturating_sub(1);
                                std::mem::take(&mut c.retired_mappings)
                            });
                            g.quarantine(keep_alive.into_iter().chain(older.into_iter().flatten()))
                        };
                        log(
                            0,
                            &format!(
                                "gpu: kgsl-svm: context {ctx_id}: timestamp {kgsl_ts} of draw context {drawctxt_id} not retired; {n} buffers ({mib} MiB) stay mapped"
                            ),
                        );
                        return;
                    }
                    let stats = sync_pool.download(write_bos, ram);
                    if stats.copied_bytes > 0 {
                        telemetry.download_bytes.fetch_add(stats.copied_bytes, Ordering::Relaxed);
                    }
                    if stats.scan_bytes > 0 {
                        telemetry.scan_bytes.fetch_add(stats.scan_bytes, Ordering::Relaxed);
                    }
                    if stats.inv_us > 0 {
                        telemetry.inv_us.fetch_add(stats.inv_us, Ordering::Relaxed);
                    }
                    if stats.dl_us > 0 {
                        telemetry.dl_us.fetch_add(stats.dl_us, Ordering::Relaxed);
                    }
                    telemetry.note_gone(&stats);
                    let dropped_retired = {
                        let mut g = st.lock().unwrap_or_else(std::sync::PoisonError::into_inner);
                        if let Some(c) = g.ctx.get_mut(&ctx_id) {
                            c.note_retired(drawctxt_id, kgsl_ts);
                            c.in_flight = c.in_flight.saturating_sub(1);
                            if !c.has_busy_work() {
                                std::mem::take(&mut c.retired_mappings)
                            } else {
                                Vec::new()
                            }
                        } else {
                            Vec::new()
                        }
                    };
                    drop(dropped_retired);
                    drop(keep_alive);
                });

                self.waiter.enqueue(WaitJob {
                    ctx_id,
                    ring_idx: ring,
                    virtio_fence: fence,
                    drawctxt_id,
                    kgsl_ts,
                    on_done,
                });
                Ok(())
            }
        }
    }

    fn create_blob(
        &self,
        ctx_id: u32,
        res: u32,
        blob_mem: u32,
        flags: u32,
        blob_id: u64,
        size: u64,
        entries: &[Entry],
    ) -> Result<(), Errno> {
        if res == 0 {
            return Err(Errno(libc::EINVAL));
        }

        match blob_mem {
            gpu3d::BLOB_HOST3D => {
                let mut st = self.st();
                if st.res.contains_key(&res) {
                    return Err(Errno(libc::EINVAL));
                }
                let State { ctx, res: res_map, pool, .. } = &mut *st;
                let c = ctx.get_mut(&ctx_id).ok_or(Errno(libc::EINVAL))?;
                if blob_id != 0
                    || flags != gpu3d::BLOB_FLAG_MAPPABLE
                    || c.shmem.is_some()
                    || size < SHMEM_HDR_SIZE as u64
                    || size > u32::MAX as u64
                {
                    err!(
                        self,
                        "gpu: kgsl-svm: context {ctx_id}: shmem blob {res} refused (blob_id={blob_id}, flags=0x{flags:x}, size={size})"
                    );
                    return Err(Errno(libc::EINVAL));
                }
                let Some(off) = pool.alloc(size) else { return Err(Errno(libc::ENOMEM)) };
                self.pool_zero(off, size as usize);
                let mut hdr = [0u8; SHMEM_HDR_SIZE];
                le::put_u32(&mut hdr, SHMEM_RSP_MEM_OFFSET, SHMEM_HDR_SIZE as u32);
                self.pool_write(off, &hdr);
                c.shmem = Some((res, off, size));
                res_map
                    .insert(res, Resource { kind: ResKind::Shmem { off, size }, size, shared: false, attach_count: 1 });
                Ok(())
            }
            gpu3d::BLOB_HOST3D_GUEST => {
                if blob_id == 0 || blob_id > u32::MAX as u64 {
                    return Err(Errno(libc::EINVAL));
                }
                let total_entry_bytes = validate_entries(self.ram_phys, self.ram_size, entries)?;
                let alloc_size = align_up_page(size).ok_or(Errno(libc::EINVAL))?;
                if total_entry_bytes < alloc_size {
                    err!(
                        self,
                        "gpu: kgsl-svm: context {ctx_id}: blob {res} entries ({total_entry_bytes}) < size ({alloc_size})"
                    );
                    return Err(Errno(libc::EINVAL));
                }

                // Pop the matching pending GEM_NEW and validate VA slice bounds under lock.
                let gem = {
                    let mut st = self.st();
                    if st.res.contains_key(&res) {
                        return Err(Errno(libc::EINVAL));
                    }
                    let c = st.ctx.get_mut(&ctx_id).ok_or(Errno(libc::EINVAL))?;
                    let Some(g) = c.pending_gems.get(&(blob_id as u32)).copied() else {
                        err!(self, "gpu: kgsl-svm: context {ctx_id}: blob {res} has no GEM_NEW for blob_id={blob_id}");
                        return Err(Errno(libc::ENOENT));
                    };
                    if g.alloc_size != alloc_size {
                        err!(
                            self,
                            "gpu: kgsl-svm: context {ctx_id}: blob {res} size 0x{alloc_size:x} != GEM_NEW 0x{:x}",
                            g.alloc_size
                        );
                        return Err(Errno(libc::EINVAL));
                    }
                    if g.iova != 0 && !c.iova_in_slice(g.iova, alloc_size) {
                        err!(
                            self,
                            "gpu: kgsl-svm: context {ctx_id}: blob {res} iova 0x{:x}+0x{alloc_size:x} outside slice [0x{:x}, +0x{:x})",
                            g.iova,
                            c.va_slice_base,
                            c.va_slice_size
                        );
                        self.bump_async_error(c);
                        return Err(Errno(libc::EINVAL));
                    }
                    c.pending_gems.remove(&(blob_id as u32));
                    g
                };

                let mappable = (flags & gpu3d::BLOB_FLAG_MAPPABLE) != 0;
                let gpu_readonly = (gem.flags & MSM_BO_GPU_READONLY) != 0;

                // Allocate and map the KGSL SVM object outside `self.st` so overlapping retired VAs can flush cleanly.
                let svm = if gem.iova != 0 {
                    match self.alloc_and_map_svm(ctx_id, alloc_size, gem.iova, gpu_readonly) {
                        Ok(m) => Some(m),
                        Err(e) => {
                            // The guest chose `gem.iova` at GEM_NEW and may already name it in command streams.
                            self.note_unbacked(ctx_id, gem.iova, alloc_size, &format!("blob {res}"), e);
                            return Err(e);
                        }
                    }
                } else {
                    None
                };

                let mut st = self.st();
                if st.res.contains_key(&res) || !st.ctx.contains_key(&ctx_id) {
                    drop(st);
                    drop(svm);
                    return Err(Errno(libc::EINVAL));
                }
                let entries_arc: Arc<[Entry]> = Arc::from(entries);
                st.res.insert(
                    res,
                    Resource {
                        kind: ResKind::Guest { entries: entries_arc, mappable },
                        size: alloc_size,
                        shared: false,
                        attach_count: 1,
                    },
                );
                if let Some(c) = st.ctx.get_mut(&ctx_id) {
                    c.objects.insert(
                        res,
                        CtxBo {
                            size: gem.size,
                            alloc_size,
                            iova: gem.iova,
                            mappable,
                            gpu_readonly,
                            cache_idle: false,
                            svm,
                            uploaded_once: false,
                            failed_iova: 0,
                            life: BoLife::new(),
                        },
                    );
                }
                Ok(())
            }
            gpu3d::BLOB_GUEST => {
                let total_entry_bytes = validate_entries(self.ram_phys, self.ram_size, entries)?;
                let alloc_size = align_up_page(size.max(total_entry_bytes)).ok_or(Errno(libc::EINVAL))?;
                if total_entry_bytes < size {
                    return Err(Errno(libc::EINVAL));
                }
                let mut st = self.st();
                if st.res.contains_key(&res) {
                    return Err(Errno(libc::EINVAL));
                }
                st.res.insert(
                    res,
                    Resource {
                        kind: ResKind::Guest { entries: Arc::from(entries), mappable: true },
                        size: alloc_size,
                        shared: true,
                        attach_count: 0,
                    },
                );
                Ok(())
            }
            _ => Err(Errno(libc::EINVAL)),
        }
    }

    fn map_blob(&self, res: u32) -> Result<(u64, u32), Errno> {
        match self.st().res.get(&res).map(|r| &r.kind) {
            Some(ResKind::Shmem { off, .. }) => Ok((*off, gpu3d::MAP_CACHE_CACHED)),
            _ => Err(Errno(libc::EINVAL)),
        }
    }

    fn attach(&self, ctx_id: u32, res: u32, on: bool) -> Result<(), Errno> {
        let mut ended: Option<Arc<BoLife>> = None;
        let drop_svm = {
            let mut st = self.st();
            let State { ctx, res: res_map, .. } = &mut *st;
            let (Some(c), Some(r)) = (ctx.get_mut(&ctx_id), res_map.get_mut(&res)) else {
                return Err(Errno(libc::EINVAL));
            };
            let ResKind::Guest { mappable, .. } = r.kind else {
                return Ok(());
            };
            if !on {
                let mut drop_svm = None;
                if let Some(bo) = c.objects.remove(&res) {
                    r.attach_count = r.attach_count.saturating_sub(1);
                    ended = Some(bo.life.clone());
                    if bo.failed_iova != 0 {
                        c.unbacked.retain(|&(a, _)| a != bo.failed_iova);
                    }
                    if let Some(m) = bo.svm {
                        if c.has_busy_work() {
                            c.retired_mappings.push(m);
                        } else {
                            drop_svm = Some(m);
                        }
                    }
                }
                drop_svm
            } else {
                if c.objects.contains_key(&res) {
                    return Ok(());
                }
                r.attach_count = r.attach_count.saturating_add(1);
                if r.attach_count > 1 {
                    r.shared = true;
                }
                let alloc_size = align_up_page(r.size).ok_or(Errno(libc::EINVAL))?;
                c.objects.insert(
                    res,
                    CtxBo {
                        size: r.size,
                        alloc_size,
                        iova: 0,
                        mappable: mappable || r.shared,
                        gpu_readonly: false,
                        cache_idle: false,
                        svm: None,
                        uploaded_once: false,
                        failed_iova: 0,
                        life: BoLife::new(),
                    },
                );
                None
            }
        };
        if let Some(life) = ended {
            life.end();
        }
        drop(drop_svm);
        Ok(())
    }

    fn unref(&self, res: u32) {
        let mut ended: Vec<Arc<BoLife>> = Vec::new();
        let drop_svms = {
            let mut st = self.st();
            let Some(r) = st.res.remove(&res) else { return };
            let mut drop_svms = Vec::new();
            for c in st.ctx.values_mut() {
                if let Some(bo) = c.objects.remove(&res) {
                    ended.push(bo.life.clone());
                    if bo.failed_iova != 0 {
                        c.unbacked.retain(|&(a, _)| a != bo.failed_iova);
                    }
                    if let Some(m) = bo.svm {
                        if c.has_busy_work() {
                            c.retired_mappings.push(m);
                        } else {
                            drop_svms.push(m);
                        }
                    }
                }
                if c.shmem.is_some_and(|(s, _, _)| s == res) {
                    c.shmem = None;
                }
            }
            if let ResKind::Shmem { off, size } = r.kind {
                st.pool.release(off, size);
            }
            drop_svms
        };
        // The guest frees the pages once this returns: no write-back may reach them after it.
        for life in ended {
            life.end();
        }
        drop(drop_svms);
    }

    fn set_retire(&self, retire: Retire) {
        *self.retire.lock().unwrap_or_else(std::sync::PoisonError::into_inner) = Some(retire.clone());
        self.waiter.set_retire(retire);
    }
}

impl Drop for KgslSvm {
    fn drop(&mut self) {
        self.flush_everything();
        let (ctxs, queues): (Vec<Context>, Vec<u32>) = {
            let mut st = self.st();
            let mut ctxs = Vec::new();
            let mut queues = Vec::new();
            for (_, mut c) in st.ctx.drain() {
                queues.extend(c.queues.keys().copied());
                c.queues.clear();
                ctxs.push(c);
            }
            (ctxs, queues)
        };
        for drawctxt_id in queues {
            self.dev.drawctxt_destroy(drawctxt_id);
        }
        drop(ctxs);
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::atomic::{AtomicBool, AtomicU32 as StdAtomicU32};
    use std::sync::Condvar;
    use xh_core::ioctl::{iow, iowr};

    const TEST_RAM_PHYS: u64 = 0x8000_0000;
    const TEST_RAM_SIZE: u64 = 16 << 20;
    const TEST_POOL_OFF: u64 = 8 << 20;
    const TEST_POOL_SIZE: u64 = 4 << 20;
    const TEST_VA_START: u64 = 0x7_0000_0000;
    const TEST_VA_SIZE: u64 = 0x1_0000_0000; // 4 GiB -> 16 x 256 MiB slices

    fn silent_log(_level: u8, _line: &str) {}

    /// Heap-backed fake KGSL device simulating SVM mappings, VA collision detection, and programmable GPU writes.
    struct MockKgsl {
        probe: ProbeInfo,
        next_id: StdAtomicU32,
        next_ctxt: StdAtomicU32,
        inner: Mutex<MockInner>,
        gate: Option<Arc<(Mutex<bool>, Condvar)>>,
        /// `host_available`'s answer (bytes).
        avail: AtomicU64,
        /// Errno every `wait_timestamp` returns (0: retired).
        wait_err: std::sync::atomic::AtomicI32,
    }

    struct MockAlloc {
        data: Box<[u8]>,
        iova: Option<u64>,
        mmapsize: u64,
    }

    type SubmitHook = Box<dyn Fn(&[CmdIb], &mut HashMap<u32, MockAlloc>) + Send>;

    #[derive(Default)]
    struct MockInner {
        allocs: HashMap<u32, MockAlloc>,
        mapped_vas: Vec<(u32, u64, u64)>, // (id, iova, mmapsize)
        drawctxts: HashSet<u32>,
        sync_calls: Vec<(u32, u64, u64, u32)>,
        submits: Vec<(u32, u32, Vec<CmdIb>)>,
        /// Optional hook executed during `gpu_command`: receives `(cmds, &mut allocs)` to simulate GPU shader writes.
        on_submit: Option<SubmitHook>,
    }

    impl MockKgsl {
        fn new() -> Arc<Self> {
            Self::with_gate(None)
        }

        fn with_iocoherent(use_iocoherent: bool) -> Arc<Self> {
            let mut probe = Self::default_probe();
            probe.use_iocoherent = use_iocoherent;
            Arc::new(Self {
                probe,
                next_id: StdAtomicU32::new(1),
                next_ctxt: StdAtomicU32::new(1),
                inner: Mutex::new(MockInner::default()),
                gate: None,
                avail: AtomicU64::new(8 << 30),
                wait_err: std::sync::atomic::AtomicI32::new(0),
            })
        }

        fn adreno_740(gate: Option<Arc<(Mutex<bool>, Condvar)>>) -> Arc<Self> {
            let mut dev = Self::with_gate(gate);
            let probe = &mut Arc::get_mut(&mut dev).expect("new mock is not shared").probe;
            // Use the device's actual IDs rather than the fault policy's own constant.
            probe.chip_id = 0x4305_0a00;
            probe.raw_chip_id = 0x4305_0a00;
            probe.gpu_id = 740;
            dev
        }

        fn default_probe() -> ProbeInfo {
            ProbeInfo {
                chip_id: 0x0601_0000,
                raw_chip_id: 0x0601_0001,
                gpu_id: 610,
                gmem_size: 256 << 10,
                gmem_base: 0x0010_0000,
                highest_bank_bit: 14,
                uche_trap_base: 0x01ff_ffff_f000,
                va_start: TEST_VA_START,
                va_size: TEST_VA_SIZE,
                use_writeback: true,
                use_iocoherent: false,
            }
        }

        fn with_gate(gate: Option<Arc<(Mutex<bool>, Condvar)>>) -> Arc<Self> {
            Arc::new(Self {
                probe: Self::default_probe(),
                next_id: StdAtomicU32::new(1),
                next_ctxt: StdAtomicU32::new(1),
                inner: Mutex::new(MockInner::default()),
                gate,
                avail: AtomicU64::new(8 << 30),
                wait_err: std::sync::atomic::AtomicI32::new(0),
            })
        }

        fn set_on_submit(&self, f: impl Fn(&[CmdIb], &mut HashMap<u32, MockAlloc>) + Send + 'static) {
            self.inner.lock().unwrap().on_submit = Some(Box::new(f));
        }
    }

    impl KgslDev for MockKgsl {
        fn probe(&self) -> Result<ProbeInfo, String> {
            Ok(self.probe)
        }

        fn alloc_svm(&self, size: u64, _flags: u32) -> Result<AllocResult, Errno> {
            let id = self.next_id.fetch_add(1, Ordering::Relaxed);
            let mmapsize = align_up_page(size).ok_or(Errno(libc::EINVAL))?;
            let data = vec![0u8; mmapsize as usize].into_boxed_slice();
            self.inner.lock().unwrap().allocs.insert(id, MockAlloc { data, iova: None, mmapsize });
            Ok(AllocResult { id, mmapsize })
        }

        fn mmap_svm(&self, id: u32, iova: u64, mmapsize: u64) -> Result<*mut u8, Errno> {
            let mut g = self.inner.lock().unwrap();
            if g.mapped_vas.iter().any(|&(_, a, l)| ranges_overlap(a, l, iova, mmapsize)) {
                return Err(Errno(libc::EEXIST));
            }
            let alloc = g.allocs.get_mut(&id).ok_or(Errno(libc::ENOENT))?;
            if mmapsize > alloc.mmapsize {
                return Err(Errno(libc::EINVAL));
            }
            alloc.iova = Some(iova);
            let ptr = alloc.data.as_mut_ptr();
            g.mapped_vas.push((id, iova, mmapsize));
            Ok(ptr)
        }

        fn munmap_svm(&self, ptr: *mut u8, _mmapsize: u64) {
            let mut g = self.inner.lock().unwrap();
            let mut unmapped_id = None;
            for (&id, alloc) in &mut g.allocs {
                if alloc.data.as_mut_ptr() == ptr {
                    alloc.iova = None;
                    unmapped_id = Some(id);
                    break;
                }
            }
            if let Some(id) = unmapped_id {
                g.mapped_vas.retain(|&(mid, _, _)| mid != id);
            }
        }

        fn gpuobj_gpuaddr(&self, id: u32) -> Result<u64, Errno> {
            self.inner.lock().unwrap().allocs.get(&id).and_then(|a| a.iova).ok_or(Errno(libc::ENOENT))
        }

        fn free_id(&self, id: u32) {
            let mut g = self.inner.lock().unwrap();
            g.mapped_vas.retain(|&(mid, _, _)| mid != id);
            g.allocs.remove(&id);
        }

        fn sync_cache(&self, id: u32, offset: u64, length: u64, op: u32) -> Result<(), Errno> {
            self.inner.lock().unwrap().sync_calls.push((id, offset, length, op));
            Ok(())
        }

        fn drawctxt_create(&self, _flags: u32) -> Result<u32, Errno> {
            let id = self.next_ctxt.fetch_add(1, Ordering::Relaxed);
            self.inner.lock().unwrap().drawctxts.insert(id);
            Ok(id)
        }

        fn drawctxt_destroy(&self, drawctxt_id: u32) {
            self.inner.lock().unwrap().drawctxts.remove(&drawctxt_id);
        }

        fn gpu_command(&self, drawctxt_id: u32, timestamp: u32, cmds: &[CmdIb]) -> Result<(), Errno> {
            let mut g = self.inner.lock().unwrap();
            if !g.drawctxts.contains(&drawctxt_id) {
                return Err(Errno(libc::EINVAL));
            }
            g.submits.push((drawctxt_id, timestamp, cmds.to_vec()));
            let hook = g.on_submit.take();
            if let Some(ref f) = hook {
                f(cmds, &mut g.allocs);
            }
            g.on_submit = hook;
            Ok(())
        }

        fn wait_timestamp(&self, _drawctxt_id: u32, _timestamp: u32, timeout_ms: u32) -> Result<(), Errno> {
            let e = self.wait_err.load(Ordering::SeqCst);
            if e != 0 {
                return Err(Errno(e));
            }
            if let Some(gate) = &self.gate {
                let mut g = gate.0.lock().unwrap();
                if timeout_ms == 0 {
                    return if *g { Ok(()) } else { Err(Errno(libc::ETIMEDOUT)) };
                }
                while !*g {
                    g = gate.1.wait(g).unwrap();
                }
            }
            Ok(())
        }

        fn reset_stat(&self, _drawctxt_id: u32) -> Result<u32, Errno> {
            Ok(KGSL_CTX_STAT_NO_ERROR)
        }

        fn host_available(&self) -> Option<u64> {
            Some(self.avail.load(Ordering::SeqCst))
        }
    }

    struct Harness {
        _ram: Box<[u8]>,
        ram_ptr: *mut u8,
        dev: Arc<MockKgsl>,
        gpu: KgslSvm,
    }

    impl Harness {
        fn new(dev: Arc<MockKgsl>) -> Self {
            let mut ram = vec![0u8; TEST_RAM_SIZE as usize].into_boxed_slice();
            let ram_ptr = ram.as_mut_ptr();
            // SAFETY: `TEST_POOL_OFF + TEST_POOL_SIZE <= TEST_RAM_SIZE`.
            let pool_host = unsafe { ram_ptr.add(TEST_POOL_OFF as usize) };
            let gpu = open_with_dev(
                dev.clone(),
                TEST_RAM_PHYS,
                TEST_RAM_SIZE,
                pool_host,
                TEST_RAM_PHYS + TEST_POOL_OFF,
                TEST_POOL_SIZE,
                silent_log,
            )
            .expect("open_with_dev");
            Self { _ram: ram, ram_ptr, dev, gpu }
        }

        fn guest_slice(&self, off: u64, len: usize) -> &[u8] {
            // SAFETY: test offsets stay within `TEST_RAM_SIZE`.
            unsafe { std::slice::from_raw_parts(self.ram_ptr.add(off as usize), len) }
        }

        fn guest_slice_mut(&mut self, off: u64, len: usize) -> &mut [u8] {
            // SAFETY: test offsets stay within `TEST_RAM_SIZE`.
            unsafe { std::slice::from_raw_parts_mut(self.ram_ptr.add(off as usize), len) }
        }

        fn shmem_slice(&self, pool_off: u64, len: usize) -> &[u8] {
            self.guest_slice(TEST_POOL_OFF + pool_off, len)
        }

        fn shmem_slice_mut(&mut self, pool_off: u64, len: usize) -> &mut [u8] {
            self.guest_slice_mut(TEST_POOL_OFF + pool_off, len)
        }

        fn open_ctx(&mut self, ctx_id: u32, shmem_res: u32) -> u64 {
            self.gpu.ctx_create(ctx_id, gpu3d::CAPSET_DRM, b"test").expect("ctx_create");
            self.gpu
                .create_blob(ctx_id, shmem_res, gpu3d::BLOB_HOST3D, gpu3d::BLOB_FLAG_MAPPABLE, 0, 4096, &[])
                .expect("create shmem");
            let (pool_off, cache) = self.gpu.map_blob(shmem_res).expect("map shmem");
            assert_eq!(cache, gpu3d::MAP_CACHE_CACHED);
            assert_eq!(le::u32(self.shmem_slice(pool_off, 16), SHMEM_RSP_MEM_OFFSET), SHMEM_HDR_SIZE as u32);
            pool_off
        }

        fn get_param(&mut self, ctx_id: u32, pool_off: u64, seqno: u32, param: u32) -> u64 {
            let ioctl_cmd = iowr(b'd', (DRM_COMMAND_BASE + DRM_MSM_GET_PARAM) as u8, 24);
            let mut cmd = vec![0u8; 44];
            le::put_u32(&mut cmd, 0, MSM_CCMD_IOCTL_SIMPLE);
            le::put_u32(&mut cmd, 4, 44);
            le::put_u32(&mut cmd, 8, seqno);
            le::put_u32(&mut cmd, 12, 0);
            le::put_u32(&mut cmd, 16, ioctl_cmd);
            le::put_u32(&mut cmd, 20, 0x10); // MSM_PIPE_3D0
            le::put_u32(&mut cmd, 24, param);

            // Guest writes expected response length at `rsp_mem[0]`.
            le::put_u32(self.shmem_slice_mut(pool_off + SHMEM_HDR_SIZE as u64, 4), 0, 32);
            self.gpu.submit(ctx_id, &cmd).expect("GET_PARAM submit");

            let shmem = self.shmem_slice(pool_off, 64);
            assert_eq!(le::u32(shmem, SHMEM_SEQNO), seqno);
            assert_eq!(le::u32(shmem, SHMEM_HDR_SIZE + 4) as i32, 0);
            le::u64(shmem, SHMEM_HDR_SIZE + 8 + 8)
        }

        fn submitqueue_new(&mut self, ctx_id: u32, pool_off: u64, seqno: u32) -> u32 {
            let ioctl_cmd = iowr(b'd', (DRM_COMMAND_BASE + DRM_MSM_SUBMITQUEUE_NEW) as u8, 12);
            let mut cmd = vec![0u8; 32];
            le::put_u32(&mut cmd, 0, MSM_CCMD_IOCTL_SIMPLE);
            le::put_u32(&mut cmd, 4, 32);
            le::put_u32(&mut cmd, 8, seqno);
            le::put_u32(&mut cmd, 12, 0);
            le::put_u32(&mut cmd, 16, ioctl_cmd);

            le::put_u32(self.shmem_slice_mut(pool_off + SHMEM_HDR_SIZE as u64, 4), 0, 20);
            self.gpu.submit(ctx_id, &cmd).expect("SUBMITQUEUE_NEW");

            let shmem = self.shmem_slice(pool_off, 64);
            assert_eq!(le::u32(shmem, SHMEM_SEQNO), seqno);
            assert_eq!(le::u32(shmem, SHMEM_HDR_SIZE + 4) as i32, 0);
            le::u32(shmem, SHMEM_HDR_SIZE + 8 + 8)
        }

        fn gem_new(&self, ctx_id: u32, seqno: u32, iova: u64, size: u64, flags: u32, blob_id: u32) {
            let mut cmd = vec![0u8; 40];
            le::put_u32(&mut cmd, 0, MSM_CCMD_GEM_NEW);
            le::put_u32(&mut cmd, 4, 40);
            le::put_u32(&mut cmd, 8, seqno);
            le::put_u32(&mut cmd, 12, 0);
            le::put_u64(&mut cmd, 16, iova);
            le::put_u64(&mut cmd, 24, size);
            le::put_u32(&mut cmd, 32, flags | MSM_BO_GUEST_ALLOC);
            le::put_u32(&mut cmd, 36, blob_id);
            self.gpu.submit(ctx_id, &cmd).expect("GEM_NEW");
        }

        fn gem_set_iova(&self, ctx_id: u32, seqno: u32, res_id: u32, iova: u64) {
            let mut cmd = vec![0u8; 32];
            le::put_u32(&mut cmd, 0, MSM_CCMD_GEM_SET_IOVA);
            le::put_u32(&mut cmd, 4, 32);
            le::put_u32(&mut cmd, 8, seqno);
            le::put_u32(&mut cmd, 12, 0);
            le::put_u64(&mut cmd, 16, iova);
            le::put_u32(&mut cmd, 24, res_id);
            self.gpu.submit(ctx_id, &cmd).expect("GEM_SET_IOVA");
        }

        fn gem_set_name(&self, ctx_id: u32, seqno: u32, res_id: u32, name: &[u8]) {
            let padded = (name.len() + 3) & !3;
            let len = 24 + padded;
            let mut cmd = vec![0u8; len];
            le::put_u32(&mut cmd, 0, MSM_CCMD_GEM_SET_NAME);
            le::put_u32(&mut cmd, 4, len as u32);
            le::put_u32(&mut cmd, 8, seqno);
            le::put_u32(&mut cmd, 12, 0);
            le::put_u32(&mut cmd, 16, res_id);
            le::put_u32(&mut cmd, 20, name.len() as u32);
            cmd[24..24 + name.len()].copy_from_slice(name);
            self.gpu.submit(ctx_id, &cmd).expect("GEM_SET_NAME");
        }

        fn gem_submit(
            &self,
            ctx_id: u32,
            seqno: u32,
            queue_id: u32,
            fence: u32,
            bos: &[(u32, u32)],
            cmds: &[(u32, u32, u32)],
        ) {
            let len = 36 + bos.len() * 16 + cmds.len() * 32;
            let mut buf = vec![0u8; len];
            le::put_u32(&mut buf, 0, MSM_CCMD_GEM_SUBMIT);
            le::put_u32(&mut buf, 4, len as u32);
            le::put_u32(&mut buf, 8, seqno);
            le::put_u32(&mut buf, 12, 0);
            le::put_u32(&mut buf, 16, 0x10);
            le::put_u32(&mut buf, 20, queue_id);
            le::put_u32(&mut buf, 24, bos.len() as u32);
            le::put_u32(&mut buf, 28, cmds.len() as u32);
            le::put_u32(&mut buf, 32, fence);
            for (i, &(flags, res_id)) in bos.iter().enumerate() {
                let off = 36 + i * 16;
                le::put_u32(&mut buf, off, flags);
                le::put_u32(&mut buf, off + 4, res_id);
            }
            let cmd_base = 36 + bos.len() * 16;
            for (i, &(submit_idx, submit_off, size)) in cmds.iter().enumerate() {
                let off = cmd_base + i * 32;
                le::put_u32(&mut buf, off, MSM_SUBMIT_CMD_BUF);
                le::put_u32(&mut buf, off + 4, submit_idx);
                le::put_u32(&mut buf, off + 8, submit_off);
                le::put_u32(&mut buf, off + 12, size);
            }
            self.gpu.submit(ctx_id, &buf).expect("GEM_SUBMIT");
        }
    }

    #[test]
    fn probe_capset_and_params() {
        let dev = MockKgsl::new();
        let mut h = Harness::new(dev);

        assert_eq!(h.gpu.capset_count(), 1);
        assert_eq!(h.gpu.capset_info(0), Some((gpu3d::CAPSET_DRM, 0, CAPSET_SIZE as u32)));
        let mut cap = vec![0u8; CAPSET_SIZE];
        assert_eq!(h.gpu.capset(gpu3d::CAPSET_DRM, 0, &mut cap), CAPSET_SIZE);
        assert_eq!(le::u32(&cap, cap::CONTEXT_TYPE), VIRTGPU_DRM_CONTEXT_MSM);
        assert_eq!(le::u32(&cap, cap::HAS_CACHED_COHERENT), 1);
        assert_eq!(le::u32(&cap, cap::PRIORITIES), 1);
        assert_eq!(le::u64(&cap, cap::VA_START), TEST_VA_START);
        assert_eq!(le::u64(&cap, cap::VA_SIZE), TEST_VA_SIZE);
        assert_eq!(le::u64(&cap, cap::CHIP_ID), 0x0601_0000);
        assert_eq!(le::u32(&cap, cap::GPU_ID), 610);

        let shmem_off = h.open_ctx(1, 10);
        assert_eq!(h.get_param(1, shmem_off, 1, MSM_PARAM_VA_START), TEST_VA_START);
        assert_eq!(h.get_param(1, shmem_off, 2, MSM_PARAM_VA_SIZE), 256 << 20);
        assert_eq!(h.get_param(1, shmem_off, 3, MSM_PARAM_CHIP_ID), 0x0601_0000);
        assert_eq!(h.get_param(1, shmem_off, 4, MSM_PARAM_GPU_ID), 610);

        let q = h.submitqueue_new(1, shmem_off, 5);
        assert_eq!(q, 1);

        // Close submitqueue via IOCTL_SIMPLE.
        let close_cmd = iow(b'd', (DRM_COMMAND_BASE + DRM_MSM_SUBMITQUEUE_CLOSE) as u8, 4);
        let mut cbuf = vec![0u8; 24];
        le::put_u32(&mut cbuf, 0, MSM_CCMD_IOCTL_SIMPLE);
        le::put_u32(&mut cbuf, 4, 24);
        le::put_u32(&mut cbuf, 8, 6);
        le::put_u32(&mut cbuf, 12, 0);
        le::put_u32(&mut cbuf, 16, close_cmd);
        le::put_u32(&mut cbuf, 20, q);
        le::put_u32(h.shmem_slice_mut(shmem_off + SHMEM_HDR_SIZE as u64, 4), 0, 8);
        h.gpu.submit(1, &cbuf).expect("SUBMITQUEUE_CLOSE");
        assert!(!h.dev.inner.lock().unwrap().drawctxts.contains(&q));
    }

    #[test]
    fn gem_submit_upload_gpu_write_and_download_before_retire() {
        let dev = MockKgsl::new();
        let mut h = Harness::new(dev.clone());
        let shmem_off = h.open_ctx(1, 10);
        let va_start = h.get_param(1, shmem_off, 1, MSM_PARAM_VA_START);
        let q = h.submitqueue_new(1, shmem_off, 2);

        // Create a 2-page mappable BO backed by guest RAM at offset 0x10000.
        let bo_iova = va_start + 0x10000;
        let bo_guest_off = 0x10000u64;
        h.gem_new(1, 3, bo_iova, 8192, MSM_BO_CACHED_COHERENT, 1);
        h.gpu
            .create_blob(
                1,
                11,
                gpu3d::BLOB_HOST3D_GUEST,
                gpu3d::BLOB_FLAG_MAPPABLE,
                1,
                8192,
                &[Entry::new(TEST_RAM_PHYS + bo_guest_off, 8192)],
            )
            .expect("create BO");

        // Write a command header in page 0 of guest RAM.
        le::put_u32(h.guest_slice_mut(bo_guest_off, 4), 0, 0x7000_cafe);

        // Mock GPU verifies page 0 upload and writes result magic into page 1 of the SVM buffer.
        dev.set_on_submit(move |cmds, allocs| {
            assert_eq!(cmds.len(), 1);
            let alloc = allocs.get_mut(&cmds[0].id).expect("cmd alloc");
            assert_eq!(le::u32(&alloc.data, 0), 0x7000_cafe, "guest page 0 must be uploaded before GPU_COMMAND");
            le::put_u32(&mut alloc.data, 4096, 0xdead_beef);
        });

        // Verify guest RAM ALREADY contains 0xdead_beef inside the retire callback!
        let saw_download_in_retire = Arc::new(AtomicBool::new(false));
        let ram_addr = h.ram_ptr as usize;
        let flag = saw_download_in_retire.clone();
        h.gpu.set_retire(Arc::new(move |ctx, ring, fence| {
            assert_eq!((ctx, ring, fence), (1, 1, 42));
            // SAFETY: `bo_guest_off + 4096` lies inside the test RAM buffer, alive until after `flush_all`.
            let word = unsafe { std::ptr::read((ram_addr + bo_guest_off as usize + 4096) as *const u32) };
            if word == 0xdead_beef {
                flag.store(true, Ordering::SeqCst);
            }
        }));

        h.gem_submit(1, 4, q, 7, &[(MSM_SUBMIT_BO_READ | MSM_SUBMIT_BO_WRITE, 11)], &[(0, 0, 16)]);
        h.gpu.submit_fence(1, 1, 42).expect("submit_fence");
        h.gpu.waiter.flush_all();

        assert!(saw_download_in_retire.load(Ordering::SeqCst), "download must complete BEFORE retire fires");
        assert_eq!(le::u32(h.guest_slice(bo_guest_off + 4096, 4), 0), 0xdead_beef);
        // Verify KGSL timestamp was biased by +1 (7 -> 8).
        assert_eq!(dev.inner.lock().unwrap().submits[0].1, 8);
    }

    #[test]
    fn cross_context_blob_guest_iosurface_sharing() {
        let dev = MockKgsl::new();
        let mut h = Harness::new(dev.clone());

        // Ctx 0 creates a shared display/IOSurface BLOB_GUEST at guest RAM offset 0x40000.
        let surf_guest_off = 0x40000u64;
        h.gpu
            .create_blob(
                0,
                100,
                gpu3d::BLOB_GUEST,
                gpu3d::BLOB_FLAG_GUEST_HANDLE,
                0,
                4096,
                &[Entry::new(TEST_RAM_PHYS + surf_guest_off, 4096)],
            )
            .expect("create BLOB_GUEST");

        // Ctx 1 and Ctx 2 get disjoint VA slices.
        let sh1 = h.open_ctx(1, 10);
        let sh2 = h.open_ctx(2, 20);
        let va1 = h.get_param(1, sh1, 1, MSM_PARAM_VA_START);
        let va2 = h.get_param(2, sh2, 1, MSM_PARAM_VA_START);
        assert_ne!(va1, va2);
        let q1 = h.submitqueue_new(1, sh1, 2);
        let q2 = h.submitqueue_new(2, sh2, 2);

        // Both contexts attach res 100 and bind it inside their own VA slice.
        h.gpu.attach(1, 100, true).expect("attach ctx1");
        h.gpu.attach(2, 100, true).expect("attach ctx2");
        let surf_va1 = va1 + 0x20000;
        let surf_va2 = va2 + 0x30000;
        h.gem_set_iova(1, 3, 100, surf_va1);
        h.gem_set_iova(2, 3, 100, surf_va2);

        // Ctx 1 submits GPU work that renders pixel pattern `0xa1b2_c3d4` into res 100.
        dev.set_on_submit(move |cmds, allocs| {
            let alloc = allocs.get_mut(&cmds[0].id).expect("ctx1 surf");
            le::put_u32(&mut alloc.data, 0, 0xa1b2_c3d4);
        });
        h.gem_submit(1, 4, q1, 1, &[(MSM_SUBMIT_BO_WRITE, 100)], &[(0, 0, 16)]);
        h.gpu.submit_fence(1, 1, 1).expect("fence ctx1");

        // Immediately submit on Ctx 2 reading res 100; KgslSvm must flush ctx 1 first and upload its pixels to ctx 2!
        let ctx2_saw_pixel = Arc::new(AtomicBool::new(false));
        let flag = ctx2_saw_pixel.clone();
        dev.set_on_submit(move |cmds, allocs| {
            let alloc = allocs.get(&cmds[0].id).expect("ctx2 surf");
            if le::u32(&alloc.data, 0) == 0xa1b2_c3d4 {
                flag.store(true, Ordering::SeqCst);
            }
        });
        h.gem_submit(2, 4, q2, 1, &[(MSM_SUBMIT_BO_READ, 100)], &[(0, 0, 16)]);
        h.gpu.submit_fence(2, 1, 2).expect("fence ctx2");
        h.gpu.waiter.flush_all();

        assert!(ctx2_saw_pixel.load(Ordering::SeqCst), "ctx 2 must observe pixels written by ctx 1");
        assert_eq!(le::u32(h.guest_slice(surf_guest_off, 4), 0), 0xa1b2_c3d4);
    }

    #[test]
    fn deferred_va_unmap_reuses_same_va_without_collision() {
        let gate = Arc::new((Mutex::new(false), Condvar::new()));
        let dev = MockKgsl::with_gate(Some(gate.clone()));
        let mut h = Harness::new(dev.clone());
        let sh = h.open_ctx(1, 10);
        let va_start = h.get_param(1, sh, 1, MSM_PARAM_VA_START);
        let q = h.submitqueue_new(1, sh, 2);

        let reuse_va = va_start + 0x50000;
        h.gem_new(1, 3, reuse_va, 4096, MSM_BO_CACHED_COHERENT, 1);
        h.gpu
            .create_blob(
                1,
                11,
                gpu3d::BLOB_HOST3D_GUEST,
                gpu3d::BLOB_FLAG_MAPPABLE,
                1,
                4096,
                &[Entry::new(TEST_RAM_PHYS + 0x50000, 4096)],
            )
            .expect("create BO 1");

        // Submit BO 1 while waiter gate holds the submit in-flight.
        h.gem_submit(1, 4, q, 1, &[(MSM_SUBMIT_BO_READ, 11)], &[(0, 0, 16)]);
        h.gpu.submit_fence(1, 1, 1).expect("submit_fence");

        // Unmap BO 1 while submit is still in-flight -> must defer unmap in `retired_mappings`.
        h.gem_set_iova(1, 5, 11, 0);
        assert_eq!(h.gpu.st().ctx[&1].retired_mappings.len(), 1);

        // Release gate from a helper thread right after we ask to reuse `reuse_va` (proving `create_blob` flushes cleanly).
        let gate2 = gate.clone();
        let unblocker = std::thread::spawn(move || {
            let mut g = gate2.0.lock().unwrap();
            *g = true;
            gate2.1.notify_all();
        });

        h.gem_new(1, 6, reuse_va, 4096, MSM_BO_CACHED_COHERENT, 2);
        h.gpu
            .create_blob(
                1,
                12,
                gpu3d::BLOB_HOST3D_GUEST,
                gpu3d::BLOB_FLAG_MAPPABLE,
                2,
                4096,
                &[Entry::new(TEST_RAM_PHYS + 0x60000, 4096)],
            )
            .expect("reusing same VA after GEM_SET_IOVA(0) must succeed without EEXIST");
        unblocker.join().expect("unblocker join");

        assert!(h.gpu.st().ctx[&1].retired_mappings.is_empty());
        assert_eq!(h.gpu.st().ctx[&1].objects[&12].iova, reuse_va);
    }

    #[test]
    fn ctx_destroy_releases_slice_and_mappings_for_reuse() {
        let dev = MockKgsl::new();
        let mut h = Harness::new(dev.clone());

        let sh1 = h.open_ctx(1, 10);
        let va1 = h.get_param(1, sh1, 1, MSM_PARAM_VA_START);
        let q1 = h.submitqueue_new(1, sh1, 2);
        h.gem_new(1, 3, va1 + 0x10000, 4096, MSM_BO_CACHED_COHERENT, 1);
        h.gpu
            .create_blob(
                1,
                11,
                gpu3d::BLOB_HOST3D_GUEST,
                gpu3d::BLOB_FLAG_MAPPABLE,
                1,
                4096,
                &[Entry::new(TEST_RAM_PHYS + 0x10000, 4096)],
            )
            .expect("create BO");
        assert_eq!(dev.inner.lock().unwrap().allocs.len(), 1);
        assert!(dev.inner.lock().unwrap().drawctxts.contains(&q1));

        // Destroy context 1 -> draw context, SVM mappings, and VA slice 0 must all be freed immediately.
        h.gpu.ctx_destroy(1);
        h.gpu.unref(10);
        h.gpu.unref(11);
        assert!(dev.inner.lock().unwrap().allocs.is_empty());
        assert!(dev.inner.lock().unwrap().mapped_vas.is_empty());
        assert!(dev.inner.lock().unwrap().drawctxts.is_empty());

        // Creating a new context immediately reclaims slice 0 (same `va_start`).
        let sh2 = h.open_ctx(2, 20);
        let va2 = h.get_param(2, sh2, 1, MSM_PARAM_VA_START);
        assert_eq!(va2, va1, "destroyed context's VA slice must be immediately reusable");
    }

    #[test]
    fn non_mappable_and_gpu_readonly_skip_redundant_copies() {
        let dev = MockKgsl::new();
        let mut h = Harness::new(dev.clone());
        let sh = h.open_ctx(1, 10);
        let va_start = h.get_param(1, sh, 1, MSM_PARAM_VA_START);
        let q = h.submitqueue_new(1, sh, 2);

        // Res 11: mappable + GPU_READONLY command buffer (uploaded when dirty, NEVER downloaded).
        let cmd_va = va_start + 0x10000;
        let cmd_guest_off = 0x10000u64;
        h.gem_new(1, 3, cmd_va, 4096, MSM_BO_CACHED_COHERENT | MSM_BO_GPU_READONLY, 1);
        h.gpu
            .create_blob(
                1,
                11,
                gpu3d::BLOB_HOST3D_GUEST,
                gpu3d::BLOB_FLAG_MAPPABLE,
                1,
                4096,
                &[Entry::new(TEST_RAM_PHYS + cmd_guest_off, 4096)],
            )
            .expect("create cmd BO");
        le::put_u32(h.guest_slice_mut(cmd_guest_off, 4), 0, 0x7000_1234);

        // Res 12: non-mappable private device-local BO (NEVER uploaded or downloaded).
        let priv_va = va_start + 0x20000;
        let priv_guest_off = 0x20000u64;
        h.gem_new(1, 4, priv_va, 8192, MSM_BO_WC, 2);
        h.gpu
            .create_blob(
                1,
                12,
                gpu3d::BLOB_HOST3D_GUEST,
                0, // not MAPPABLE
                2,
                8192,
                &[Entry::new(TEST_RAM_PHYS + priv_guest_off, 8192)],
            )
            .expect("create private BO");
        le::put_u32(h.guest_slice_mut(priv_guest_off, 4), 0, 0x5555_5555);

        dev.set_on_submit(move |cmds, allocs| {
            // Mutate only the non-mappable private BO (the GPU_READONLY cmd BO is read-only to hardware).
            let cmd_id = cmds[0].id;
            for (&id, alloc) in allocs.iter_mut() {
                if id != cmd_id {
                    le::put_u32(&mut alloc.data, 64, 0x9999_9999);
                }
            }
        });

        h.gem_submit(
            1,
            5,
            q,
            1,
            &[(MSM_SUBMIT_BO_READ, 11), (MSM_SUBMIT_BO_READ | MSM_SUBMIT_BO_WRITE, 12)],
            &[(0, 0, 16)],
        );
        h.gpu.submit_fence(1, 1, 1).expect("fence 1");
        h.gpu.waiter.flush_all();

        // Only the 4 KiB dirty command buffer was uploaded; 0 bytes downloaded (private BO skipped, cmd BO is GPU_READONLY)!
        assert_eq!(h.gpu.telemetry.upload_bytes.load(Ordering::Relaxed), 4096);
        assert_eq!(h.gpu.telemetry.download_bytes.load(Ordering::Relaxed), 0);
        assert_eq!(le::u32(h.guest_slice(priv_guest_off + 64, 4), 0), 0);

        // Second submit with no guest RAM edits to cmd BO -> 0 bytes uploaded!
        h.gpu.telemetry.upload_bytes.store(0, Ordering::Relaxed);
        h.gem_submit(1, 6, q, 2, &[(MSM_SUBMIT_BO_READ, 11)], &[(0, 0, 16)]);
        h.gpu.submit_fence(1, 1, 2).expect("fence 2");
        h.gpu.waiter.flush_all();
        assert_eq!(h.gpu.telemetry.upload_bytes.load(Ordering::Relaxed), 0);

        // Also confirm a GPU_READONLY BO is never downloaded even if its backing somehow changed.
        dev.set_on_submit(move |cmds, allocs| {
            le::put_u32(&mut allocs.get_mut(&cmds[0].id).unwrap().data, 64, 0x7777_7777);
        });
        h.gem_submit(1, 7, q, 3, &[(MSM_SUBMIT_BO_READ | MSM_SUBMIT_BO_WRITE, 11)], &[(0, 0, 16)]);
        h.gpu.submit_fence(1, 1, 3).expect("fence 3");
        h.gpu.waiter.flush_all();
        assert_eq!(h.gpu.telemetry.download_bytes.load(Ordering::Relaxed), 0);
        assert_eq!(le::u32(h.guest_slice(cmd_guest_off + 64, 4), 0), 0);
    }

    #[test]
    fn ccmd_upload_wait_fence_cpu_prep_and_submitqueue_query() {
        let gate = Arc::new((Mutex::new(false), Condvar::new()));
        let dev = MockKgsl::with_gate(Some(gate.clone()));
        let mut h = Harness::new(dev.clone());
        let sh = h.open_ctx(1, 10);
        let va_start = h.get_param(1, sh, 1, MSM_PARAM_VA_START);
        let q = h.submitqueue_new(1, sh, 2);

        // NOP, GEM_SET_NAME, SET_DEBUGINFO accept cleanly.
        let mut nop = vec![0u8; 16];
        le::put_u32(&mut nop, 0, MSM_CCMD_NOP);
        le::put_u32(&mut nop, 4, 16);
        le::put_u32(&mut nop, 8, 3);
        h.gpu.submit(1, &nop).expect("NOP");

        let mut dbg = vec![0u8; 32];
        le::put_u32(&mut dbg, 0, MSM_CCMD_SET_DEBUGINFO);
        le::put_u32(&mut dbg, 4, 32);
        le::put_u32(&mut dbg, 8, 4);
        le::put_u32(&mut dbg, 16, 4);
        le::put_u32(&mut dbg, 20, 4);
        dbg[24..28].copy_from_slice(b"app\0");
        dbg[28..32].copy_from_slice(b"cmd\0");
        h.gpu.submit(1, &dbg).expect("SET_DEBUGINFO");

        // Create BO + GEM_UPLOAD into it.
        let bo_va = va_start + 0x10000;
        let bo_off = 0x10000u64;
        h.gem_new(1, 5, bo_va, 4096, MSM_BO_CACHED_COHERENT, 1);
        h.gpu
            .create_blob(
                1,
                11,
                gpu3d::BLOB_HOST3D_GUEST,
                gpu3d::BLOB_FLAG_MAPPABLE,
                1,
                4096,
                &[Entry::new(TEST_RAM_PHYS + bo_off, 4096)],
            )
            .expect("create BO");

        let mut up = vec![0u8; 36];
        le::put_u32(&mut up, 0, MSM_CCMD_GEM_UPLOAD);
        le::put_u32(&mut up, 4, 36);
        le::put_u32(&mut up, 8, 6);
        le::put_u32(&mut up, 16, 11);
        le::put_u32(&mut up, 24, 128);
        le::put_u32(&mut up, 28, 4);
        le::put_u32(&mut up, 32, 0x1357_2468);
        h.gpu.submit(1, &up).expect("GEM_UPLOAD");
        assert_eq!(le::u32(h.guest_slice(bo_off + 128, 4), 0), 0x1357_2468);

        // Submit while gate is closed -> WAIT_FENCE returns -ETIMEDOUT and CPU_PREP returns -EBUSY.
        dev.set_on_submit(move |cmds, allocs| {
            let alloc = allocs.get_mut(&cmds[0].id).expect("bo");
            le::put_u32(&mut alloc.data, 256, 0xfeed_face);
        });
        h.gem_submit(1, 7, q, 9, &[(MSM_SUBMIT_BO_READ | MSM_SUBMIT_BO_WRITE, 11)], &[(0, 0, 16)]);
        h.gpu.submit_fence(1, 1, 9).expect("fence");

        let mut wf = vec![0u8; 24];
        le::put_u32(&mut wf, 0, MSM_CCMD_WAIT_FENCE);
        le::put_u32(&mut wf, 4, 24);
        le::put_u32(&mut wf, 8, 8);
        le::put_u32(&mut wf, 16, q);
        le::put_u32(&mut wf, 20, 9);
        le::put_u32(h.shmem_slice_mut(sh + SHMEM_HDR_SIZE as u64, 4), 0, 8);
        h.gpu.submit(1, &wf).expect("WAIT_FENCE busy");
        assert_eq!(le::u32(h.shmem_slice(sh, 32), SHMEM_HDR_SIZE + 4) as i32, -libc::ETIMEDOUT);

        let mut cp = vec![0u8; 24];
        le::put_u32(&mut cp, 0, MSM_CCMD_GEM_CPU_PREP);
        le::put_u32(&mut cp, 4, 24);
        le::put_u32(&mut cp, 8, 9);
        le::put_u32(&mut cp, 16, 11);
        le::put_u32(&mut cp, 20, 0x01); // MSM_PREP_READ
        le::put_u32(h.shmem_slice_mut(sh + SHMEM_HDR_SIZE as u64, 4), 0, 8);
        h.gpu.submit(1, &cp).expect("CPU_PREP busy");
        assert_eq!(le::u32(h.shmem_slice(sh, 32), SHMEM_HDR_SIZE + 4) as i32, -libc::EBUSY);

        // Open gate -> WAIT_FENCE flushes shadow download and returns 0 with updated guest RAM!
        *gate.0.lock().unwrap() = true;
        gate.1.notify_all();
        le::put_u32(&mut wf, 8, 10);
        le::put_u32(h.shmem_slice_mut(sh + SHMEM_HDR_SIZE as u64, 4), 0, 8);
        h.gpu.submit(1, &wf).expect("WAIT_FENCE done");
        assert_eq!(le::u32(h.shmem_slice(sh, 32), SHMEM_HDR_SIZE + 4) as i32, 0);
        assert_eq!(le::u32(h.guest_slice(bo_off + 256, 4), 0), 0xfeed_face);

        // SUBMITQUEUE_QUERY returns ret=0, faults=0.
        let mut sq = vec![0u8; 28];
        le::put_u32(&mut sq, 0, MSM_CCMD_SUBMITQUEUE_QUERY);
        le::put_u32(&mut sq, 4, 28);
        le::put_u32(&mut sq, 8, 11);
        le::put_u32(&mut sq, 16, q);
        le::put_u32(&mut sq, 20, MSM_SUBMITQUEUE_PARAM_FAULTS);
        le::put_u32(&mut sq, 24, 4);
        le::put_u32(h.shmem_slice_mut(sh + SHMEM_HDR_SIZE as u64, 4), 0, 16);
        h.gpu.submit(1, &sq).expect("SUBMITQUEUE_QUERY");
        assert_eq!(le::u32(h.shmem_slice(sh, 32), SHMEM_HDR_SIZE + 4) as i32, 0);
        assert_eq!(le::u32(h.shmem_slice(sh, 32), SHMEM_HDR_SIZE + 8), 4);
        assert_eq!(le::u32(h.shmem_slice(sh, 32), SHMEM_HDR_SIZE + 12), 0);
    }

    #[test]
    fn unlisted_context_bo_syncs_for_darwin_turnip_ib2() {
        let dev = MockKgsl::new();
        let mut h = Harness::new(dev.clone());
        let sh = h.open_ctx(1, 1);
        let q = h.submitqueue_new(1, sh, 1);
        let va = h.get_param(1, sh, 2, MSM_PARAM_VA_START);

        // IB1 BO (res 10) listed in GEM_SUBMIT.bos; IB2/target BO (res 11) is mapped in the same context
        // but NOT listed in GEM_SUBMIT.bos (matches Darwin Turnip `tu_knl_darwin_virtgpu.cc`).
        let ib1_off = 0x10000u64;
        let ib2_off = 0x20000u64;
        let ib1_va = va + 0x10_0000;
        let ib2_va = va + 0x20_0000;
        h.gem_new(1, 3, ib1_va, 16 << 10, MSM_BO_CACHED_COHERENT, 1);
        h.gpu
            .create_blob(
                1,
                10,
                gpu3d::BLOB_HOST3D_GUEST,
                gpu3d::BLOB_FLAG_MAPPABLE,
                1,
                16 << 10,
                &[Entry::new(TEST_RAM_PHYS + ib1_off, 16 << 10)],
            )
            .expect("create IB1 BO");
        h.gem_new(1, 4, ib2_va, 16 << 10, MSM_BO_CACHED_COHERENT, 2);
        h.gpu
            .create_blob(
                1,
                11,
                gpu3d::BLOB_HOST3D_GUEST,
                gpu3d::BLOB_FLAG_MAPPABLE,
                2,
                16 << 10,
                &[Entry::new(TEST_RAM_PHYS + ib2_off, 16 << 10)],
            )
            .expect("create IB2 BO");
        le::put_u32(h.guest_slice_mut(ib1_off, 4), 0, 0x7000_0001);
        le::put_u32(h.guest_slice_mut(ib2_off, 4), 0, 0x1122_3344);

        let seen_ib2 = Arc::new(AtomicU32::new(0));
        let seen_ib2_c = seen_ib2.clone();
        dev.set_on_submit(move |cmds, allocs| {
            let ib1_id = cmds[0].id;
            let ib2_alloc = allocs.iter_mut().find(|(&id, _)| id != ib1_id).expect("IB2 alloc").1;
            seen_ib2_c.store(le::u32(&ib2_alloc.data, 0), Ordering::SeqCst);
            le::put_u32(&mut ib2_alloc.data, 64, 0x9988_7766);
        });

        // Submit listing ONLY res 10 (IB1) in `bos[]`!
        h.gem_submit(1, 5, q, 1, &[(MSM_SUBMIT_BO_READ | MSM_SUBMIT_BO_WRITE, 10)], &[(0, 0, 256)]);
        h.gpu.submit_fence(1, 1, 7).expect("submit_fence");
        h.gpu.waiter.flush_all();

        assert_eq!(seen_ib2.load(Ordering::SeqCst), 0x1122_3344, "unlisted IB2 BO must be uploaded before GPU_COMMAND");
        assert_eq!(
            le::u32(h.guest_slice(ib2_off + 64, 4), 0),
            0x9988_7766,
            "unlisted target BO writes must be downloaded before retire"
        );
    }

    #[test]
    fn sync_pool_parallel_upload_and_download_multi_mib_coherence() {
        let dev = MockKgsl::new();
        let mut h = Harness::new(dev.clone());
        let sh = h.open_ctx(1, 1);
        let q = h.submitqueue_new(1, sh, 1);
        let va = h.get_param(1, sh, 2, MSM_PARAM_VA_START);

        // 6 MiB BO split across 3 non-equal guest RAM segments (2.5 MiB + 1.5 MiB + 2 MiB = 6 MiB > 4 MiB),
        // exercising SyncPool 1 MiB chunk partitioning across entry boundaries on both upload and download.
        let bo_size = 6u64 << 20;
        let seg0_off = 0x0010_0000u64;
        let seg0_len = (2u64 << 20) + (512 << 10);
        let seg1_off = seg0_off + seg0_len;
        let seg1_len = (1u64 << 20) + (512 << 10);
        let seg2_off = seg1_off + seg1_len;
        let seg2_len = 2u64 << 20;
        assert_eq!(seg0_len + seg1_len + seg2_len, bo_size);

        let entries = [
            Entry::new(TEST_RAM_PHYS + seg0_off, seg0_len as u32),
            Entry::new(TEST_RAM_PHYS + seg1_off, seg1_len as u32),
            Entry::new(TEST_RAM_PHYS + seg2_off, seg2_len as u32),
        ];
        let bo_va = va + (1 << 20);
        h.gem_new(1, 3, bo_va, bo_size, MSM_BO_CACHED_COHERENT, 1);
        h.gpu
            .create_blob(1, 10, gpu3d::BLOB_HOST3D_GUEST, gpu3d::BLOB_FLAG_MAPPABLE, 1, bo_size, &entries)
            .expect("create 6 MiB BO");

        // Write unique markers into every 1 MiB chunk (including mid-page offsets so `first_diff_u64` partial copy is exercised).
        let upload_offsets: [usize; 6] = [
            0,
            (1 << 20) + 123,
            (2 << 20) + 4096 + 512,
            (3 << 20) + 2048 + 77,
            (4 << 20) + 8192 + 4088,
            (5 << 20) + 65536 + 17,
        ];
        for (i, &off) in upload_offsets.iter().enumerate() {
            le::put_u32(h.guest_slice_mut(seg0_off + off as u64, 4), 0, 0xa000_0000 | (i as u32));
        }

        // Mock GPU verifies every uploaded marker across all 6 chunks, then writes GPU output markers into each chunk.
        let download_offsets: [usize; 6] = [
            4096 + 256,
            (1 << 20) + 8192 + 19,
            (2 << 20) + 512 * 1024 - 8, // right across seg0/seg1 boundary
            (3 << 20) + 4096 + 3000,
            (4 << 20) + 16384 + 64,
            (5 << 20) + (1 << 20) - 4, // very last u32 of the 6 MiB BO
        ];
        let up_check = upload_offsets;
        let dl_write = download_offsets;
        dev.set_on_submit(move |cmds, allocs| {
            let alloc = allocs.get_mut(&cmds[0].id).expect("6 MiB alloc");
            for (i, &off) in up_check.iter().enumerate() {
                assert_eq!(
                    le::u32(&alloc.data, off),
                    0xa000_0000 | (i as u32),
                    "upload marker {i} at 0x{off:x} must match"
                );
            }
            for (i, &off) in dl_write.iter().enumerate() {
                le::put_u32(&mut alloc.data, off, 0xb000_0000 | (i as u32));
            }
        });

        h.gem_submit(1, 4, q, 1, &[(MSM_SUBMIT_BO_READ | MSM_SUBMIT_BO_WRITE, 10)], &[(0, 0, 64)]);
        h.gpu.submit_fence(1, 1, 1).expect("fence 1");
        h.gpu.waiter.flush_all();

        // Every GPU-written marker across all 6 chunks must be bit-exact in guest RAM.
        for (i, &off) in download_offsets.iter().enumerate() {
            assert_eq!(
                le::u32(h.guest_slice(seg0_off + off as u64, 4), 0),
                0xb000_0000 | (i as u32),
                "download marker {i} at 0x{off:x} must match"
            );
        }
        // Verify all 6 MiB were scanned on both upload and download (12 MiB total).
        assert_eq!(h.gpu.telemetry.scan_bytes.load(Ordering::Relaxed), 2 * bo_size);
        // Verify FROM_GPU cache invalidations were split into 6 x 1 MiB chunk calls.
        let syncs = dev.inner.lock().unwrap().sync_calls.clone();
        let from_gpu: Vec<_> = syncs
            .iter()
            .filter(|&&(_, _, _, op)| op == (KGSL_GPUMEM_CACHE_FROM_GPU | KGSL_GPUMEM_CACHE_RANGE))
            .collect();
        assert_eq!(from_gpu.len(), 6, "6 MiB BO download must split FROM_GPU invalidations into 6 x 1 MiB chunks");
        assert!(from_gpu.iter().all(|&&(_, _, len, _)| len == CHUNK_BYTES));
    }

    #[test]
    fn gem_set_name_lifecycle_map_idl_act_ro_and_unknown() {
        let dev = MockKgsl::new();
        let mut h = Harness::new(dev.clone());
        let sh = h.open_ctx(1, 1);
        let q = h.submitqueue_new(1, sh, 1);
        let va = h.get_param(1, sh, 2, MSM_PARAM_VA_START);

        // Res 10: command buffer (mappable + gpu_readonly).
        let cmd_off = 0x10000u64;
        h.gem_new(1, 3, va + 0x10000, 4096, MSM_BO_CACHED_COHERENT | MSM_BO_GPU_READONLY, 1);
        h.gpu
            .create_blob(
                1,
                10,
                gpu3d::BLOB_HOST3D_GUEST,
                gpu3d::BLOB_FLAG_MAPPABLE,
                1,
                4096,
                &[Entry::new(TEST_RAM_PHYS + cmd_off, 4096)],
            )
            .expect("create cmd BO");

        // Res 11: starts non-mappable (flag 0) -> skipped on submit until `"map"`.
        let data_off = 0x20000u64;
        h.gem_new(1, 4, va + 0x20000, 4096, MSM_BO_WC, 2);
        h.gpu
            .create_blob(1, 11, gpu3d::BLOB_HOST3D_GUEST, 0, 2, 4096, &[Entry::new(TEST_RAM_PHYS + data_off, 4096)])
            .expect("create data BO");

        // Arbitrary debug name (including trailing NULs) is ignored cleanly.
        h.gem_set_name(1, 5, 11, b"tu_buffer_debug\0\0");
        le::put_u32(h.guest_slice_mut(data_off, 4), 0, 0x1111_1111);
        let data_seen = Arc::new(AtomicU32::new(0));
        let seen_c = data_seen.clone();
        dev.set_on_submit(move |cmds, allocs| {
            let cmd_id = cmds[0].id;
            let data_alloc = allocs.iter_mut().find(|(&id, _)| id != cmd_id).unwrap().1;
            seen_c.store(le::u32(&data_alloc.data, 0), Ordering::SeqCst);
            le::put_u32(&mut data_alloc.data, 64, 0x2222_2222);
        });
        h.gem_submit(1, 6, q, 1, &[(MSM_SUBMIT_BO_READ, 10)], &[(0, 0, 16)]);
        h.gpu.submit_fence(1, 1, 1).expect("fence 1");
        h.gpu.waiter.flush_all();
        assert_eq!(data_seen.load(Ordering::SeqCst), 0, "non-mappable BO must not upload before 'map'");
        assert_eq!(le::u32(h.guest_slice(data_off + 64, 4), 0), 0, "non-mappable BO must not download before 'map'");

        // `"map"` enables mappable sync (and clears cache_idle).
        h.gem_set_name(1, 7, 11, b"map\0");
        h.gem_submit(1, 8, q, 2, &[(MSM_SUBMIT_BO_READ, 10)], &[(0, 0, 16)]);
        h.gpu.submit_fence(1, 1, 2).expect("fence 2");
        h.gpu.waiter.flush_all();
        assert_eq!(data_seen.load(Ordering::SeqCst), 0x1111_1111, "'map' must enable upload");
        assert_eq!(le::u32(h.guest_slice(data_off + 64, 4), 0), 0x2222_2222, "'map' must enable download");

        // `"idl"` parks BO idle: keeps SVM mapped, skips both upload and download.
        h.gem_set_name(1, 9, 11, b"idl");
        assert!(h.gpu.st().ctx[&1].objects[&11].svm.is_some(), "'idl' must keep SVM mapped");
        le::put_u32(h.guest_slice_mut(data_off, 4), 0, 0x3333_3333);
        let seen_c = data_seen.clone();
        dev.set_on_submit(move |cmds, allocs| {
            let cmd_id = cmds[0].id;
            let data_alloc = allocs.iter_mut().find(|(&id, _)| id != cmd_id).unwrap().1;
            seen_c.store(le::u32(&data_alloc.data, 0), Ordering::SeqCst);
            le::put_u32(&mut data_alloc.data, 64, 0x4444_4444);
        });
        h.gem_submit(1, 10, q, 3, &[(MSM_SUBMIT_BO_READ, 10)], &[(0, 0, 16)]);
        h.gpu.submit_fence(1, 1, 3).expect("fence 3");
        h.gpu.waiter.flush_all();
        assert_eq!(data_seen.load(Ordering::SeqCst), 0x1111_1111, "'idl' must skip upload");
        assert_eq!(le::u32(h.guest_slice(data_off + 64, 4), 0), 0x2222_2222, "'idl' must skip download");

        // `"act"` reactivates sync: both upload and download resume immediately.
        h.gem_set_name(1, 11, 11, b"act\0");
        h.gem_submit(1, 12, q, 4, &[(MSM_SUBMIT_BO_READ, 10)], &[(0, 0, 16)]);
        h.gpu.submit_fence(1, 1, 4).expect("fence 4");
        h.gpu.waiter.flush_all();
        assert_eq!(data_seen.load(Ordering::SeqCst), 0x3333_3333, "'act' must re-enable upload");
        assert_eq!(le::u32(h.guest_slice(data_off + 64, 4), 0), 0x4444_4444, "'act' must re-enable download");

        // `"ro"` marks GPU-readonly: uploads still work, downloads are skipped.
        h.gem_set_name(1, 13, 11, b"ro");
        le::put_u32(h.guest_slice_mut(data_off, 4), 0, 0x5555_5555);
        let seen_c = data_seen.clone();
        dev.set_on_submit(move |cmds, allocs| {
            let cmd_id = cmds[0].id;
            let data_alloc = allocs.iter_mut().find(|(&id, _)| id != cmd_id).unwrap().1;
            seen_c.store(le::u32(&data_alloc.data, 0), Ordering::SeqCst);
            le::put_u32(&mut data_alloc.data, 64, 0x6666_6666);
        });
        h.gem_submit(1, 14, q, 5, &[(MSM_SUBMIT_BO_READ, 10)], &[(0, 0, 16)]);
        h.gpu.submit_fence(1, 1, 5).expect("fence 5");
        h.gpu.waiter.flush_all();
        assert_eq!(data_seen.load(Ordering::SeqCst), 0x5555_5555, "'ro' must still upload");
        assert_eq!(le::u32(h.guest_slice(data_off + 64, 4), 0), 0x4444_4444, "'ro' must skip download");

        // Submitting an idle BO as a command buffer clears `cache_idle` and uploads it.
        h.gem_set_name(1, 15, 10, b"idl");
        le::put_u32(h.guest_slice_mut(cmd_off, 4), 0, 0x7777_7777);
        let cmd_seen = Arc::new(AtomicU32::new(0));
        let cmd_seen_c = cmd_seen.clone();
        dev.set_on_submit(move |cmds, allocs| {
            let cmd_alloc = allocs.get(&cmds[0].id).unwrap();
            cmd_seen_c.store(le::u32(&cmd_alloc.data, 0), Ordering::SeqCst);
        });
        h.gem_submit(1, 16, q, 6, &[(MSM_SUBMIT_BO_READ, 10)], &[(0, 0, 16)]);
        h.gpu.submit_fence(1, 1, 6).expect("fence 6");
        h.gpu.waiter.flush_all();
        assert_eq!(cmd_seen.load(Ordering::SeqCst), 0x7777_7777, "cmd BO must upload even if previously 'idl'");
        assert!(!h.gpu.st().ctx[&1].objects[&10].cache_idle, "cmd BO submit must clear cache_idle");
    }

    #[test]
    fn coalesced_to_gpu_sync_runs_and_iocoherent_skip() {
        // Part 1: writeback+sync coalesces runs <= 64 KiB apart and splits runs > 64 KiB apart.
        let dev = MockKgsl::new();
        let mut h = Harness::new(dev.clone());
        let sh = h.open_ctx(1, 1);
        let q = h.submitqueue_new(1, sh, 1);
        let va = h.get_param(1, sh, 2, MSM_PARAM_VA_START);

        let bo_size = 512u64 << 10;
        let bo_off = 0x10_0000u64;
        h.gem_new(1, 3, va + 0x10_0000, bo_size, MSM_BO_CACHED_COHERENT | MSM_BO_GPU_READONLY, 1);
        h.gpu
            .create_blob(
                1,
                10,
                gpu3d::BLOB_HOST3D_GUEST,
                gpu3d::BLOB_FLAG_MAPPABLE,
                1,
                bo_size,
                &[Entry::new(TEST_RAM_PHYS + bo_off, bo_size as u32)],
            )
            .expect("create 512 KiB BO");

        // Dirty pages at 0 KiB and 64 KiB (gap = 60 KiB <= 64 KiB -> coalesced into [0, 68 KiB)),
        // plus a third dirty page at 256 KiB (gap = 188 KiB > 64 KiB -> separate run [256 KiB, 260 KiB)).
        le::put_u32(h.guest_slice_mut(bo_off, 4), 0, 0x1234_0001);
        le::put_u32(h.guest_slice_mut(bo_off + (64 << 10), 4), 0, 0x1234_0002);
        le::put_u32(h.guest_slice_mut(bo_off + (256 << 10), 4), 0, 0x1234_0003);

        h.gem_submit(1, 4, q, 1, &[(MSM_SUBMIT_BO_READ, 10)], &[(0, 0, 16)]);
        h.gpu.submit_fence(1, 1, 1).expect("fence 1");
        h.gpu.waiter.flush_all();

        let to_gpu: Vec<(u64, u64)> = dev
            .inner
            .lock()
            .unwrap()
            .sync_calls
            .iter()
            .filter(|&&(_, _, _, op)| op == (KGSL_GPUMEM_CACHE_TO_GPU | KGSL_GPUMEM_CACHE_RANGE))
            .map(|&(_, off, len, _)| (off, len))
            .collect();
        assert_eq!(
            to_gpu,
            vec![(0, (64 << 10) + PAGE_SIZE), (256 << 10, PAGE_SIZE)],
            "dirty pages <= 64 KiB apart must coalesce, while > 64 KiB gaps must issue separate TO_GPU ranges"
        );

        // Part 2: use_iocoherent = true skips ALL sync_cache ioctls (upload, download, and GEM_UPLOAD).
        let ioc_dev = MockKgsl::with_iocoherent(true);
        let mut ih = Harness::new(ioc_dev.clone());
        assert!(ih.gpu.use_iocoherent);
        let ish = ih.open_ctx(1, 1);
        let iq = ih.submitqueue_new(1, ish, 1);
        let iva = ih.get_param(1, ish, 2, MSM_PARAM_VA_START);

        let ibo_off = 0x10_0000u64;
        ih.gem_new(1, 3, iva + 0x10_0000, 16 << 10, MSM_BO_CACHED_COHERENT, 1);
        ih.gpu
            .create_blob(
                1,
                10,
                gpu3d::BLOB_HOST3D_GUEST,
                gpu3d::BLOB_FLAG_MAPPABLE,
                1,
                16 << 10,
                &[Entry::new(TEST_RAM_PHYS + ibo_off, 16 << 10)],
            )
            .expect("create iocoherent BO");

        // GEM_UPLOAD + page-diff upload + GPU write + page-diff download -> ZERO sync_cache calls!
        let mut up = vec![0u8; 36];
        le::put_u32(&mut up, 0, MSM_CCMD_GEM_UPLOAD);
        le::put_u32(&mut up, 4, 36);
        le::put_u32(&mut up, 8, 4);
        le::put_u32(&mut up, 16, 10);
        le::put_u32(&mut up, 24, 0);
        le::put_u32(&mut up, 28, 4);
        le::put_u32(&mut up, 32, 0xcafe_babe);
        ih.gpu.submit(1, &up).expect("GEM_UPLOAD");

        le::put_u32(ih.guest_slice_mut(ibo_off + 4096, 4), 0, 0x1357_9bdf);
        ioc_dev.set_on_submit(move |cmds, allocs| {
            let alloc = allocs.get_mut(&cmds[0].id).unwrap();
            assert_eq!(le::u32(&alloc.data, 0), 0xcafe_babe);
            assert_eq!(le::u32(&alloc.data, 4096), 0x1357_9bdf);
            le::put_u32(&mut alloc.data, 8192, 0xdead_c0de);
        });
        ih.gem_submit(1, 5, iq, 1, &[(MSM_SUBMIT_BO_READ | MSM_SUBMIT_BO_WRITE, 10)], &[(0, 0, 16)]);
        ih.gpu.submit_fence(1, 1, 1).expect("fence");
        ih.gpu.waiter.flush_all();

        assert_eq!(le::u32(ih.guest_slice(ibo_off + 8192, 4), 0), 0xdead_c0de);
        assert!(
            ioc_dev.inner.lock().unwrap().sync_calls.is_empty(),
            "use_iocoherent=true must skip all sync_cache ioctls"
        );
    }

    /// A cmd BO mapped in context 1 at `va + 0x10000` (res 11, guest RAM 0x10000) and its queue.
    fn ctx_with_cmd_bo(h: &mut Harness) -> (u64, u64, u32) {
        let sh = h.open_ctx(1, 10);
        let va = h.get_param(1, sh, 1, MSM_PARAM_VA_START);
        let q = h.submitqueue_new(1, sh, 2);
        h.gem_new(1, 3, va + 0x10000, 4096, MSM_BO_CACHED_COHERENT, 1);
        h.gpu
            .create_blob(
                1,
                11,
                gpu3d::BLOB_HOST3D_GUEST,
                gpu3d::BLOB_FLAG_MAPPABLE,
                1,
                4096,
                &[Entry::new(TEST_RAM_PHYS + 0x10000, 4096)],
            )
            .expect("create cmd BO");
        (sh, va, q)
    }

    fn retired_log(h: &Harness) -> Arc<Mutex<Vec<u64>>> {
        let retired = Arc::new(Mutex::new(Vec::new()));
        let r = retired.clone();
        h.gpu.set_retire(Arc::new(move |_, _, fence| r.lock().unwrap().push(fence)));
        retired
    }

    #[test]
    fn a_blob_the_host_cannot_back_keeps_the_context_off_the_gpu() {
        let dev = MockKgsl::new();
        let mut h = Harness::new(dev.clone());
        let (sh, va, q) = ctx_with_cmd_bo(&mut h);
        let retired = retired_log(&h);

        // The host is short of memory: the next BO (the guest already chose its address) is refused, not allocated.
        dev.avail.store(HOST_FLOOR + 4096, Ordering::SeqCst);
        *lock(&h.gpu.room) = Room::default();
        h.gem_new(1, 4, va + 0x20000, 8192, MSM_BO_CACHED_COHERENT, 2);
        let made = h.gpu.create_blob(
            1,
            12,
            gpu3d::BLOB_HOST3D_GUEST,
            gpu3d::BLOB_FLAG_MAPPABLE,
            2,
            8192,
            &[Entry::new(TEST_RAM_PHYS + 0x20000, 8192)],
        );
        assert_eq!(made, Err(Errno(libc::ENOMEM)));
        assert_eq!(dev.inner.lock().unwrap().allocs.len(), 1, "only the cmd BO holds KGSL memory");
        assert_eq!(lock(&h.gpu.room).refused, 1);

        // A submit that may read 0x...20000 never reaches KGSL; the client sees a fault and its fence retires.
        h.gem_submit(1, 5, q, 7, &[(MSM_SUBMIT_BO_READ, 11)], &[(0, 0, 16)]);
        h.gpu.submit_fence(1, 1, 70).expect("submit_fence");
        h.gpu.waiter.flush_all();
        assert!(dev.inner.lock().unwrap().submits.is_empty(), "no GPU_COMMAND with an unbacked BO");
        assert_eq!(*retired.lock().unwrap(), vec![70]);
        assert_eq!(h.get_param(1, sh, 6, MSM_PARAM_FAULTS), 1);
        assert!(le::u32(h.shmem_slice(sh, 64), SHMEM_ASYNC_ERROR) >= 2);

        // Memory is back and the guest puts a new BO over that range: the old BO is gone, submits flow again.
        dev.avail.store(8 << 30, Ordering::SeqCst);
        *lock(&h.gpu.room) = Room::default();
        h.gem_new(1, 7, va + 0x20000, 8192, MSM_BO_CACHED_COHERENT, 3);
        h.gpu
            .create_blob(
                1,
                13,
                gpu3d::BLOB_HOST3D_GUEST,
                gpu3d::BLOB_FLAG_MAPPABLE,
                3,
                8192,
                &[Entry::new(TEST_RAM_PHYS + 0x20000, 8192)],
            )
            .expect("create BO again");
        h.gem_submit(1, 8, q, 8, &[(MSM_SUBMIT_BO_READ, 11)], &[(0, 0, 16)]);
        h.gpu.submit_fence(1, 1, 80).expect("submit_fence");
        h.gpu.waiter.flush_all();
        assert_eq!(dev.inner.lock().unwrap().submits.len(), 1);
        assert_eq!(h.gpu.live_bytes.load(Ordering::Relaxed), 4096 + 8192);
    }

    #[test]
    fn a_failed_set_iova_refuses_submits_until_the_guest_drops_the_address() {
        let dev = MockKgsl::new();
        let mut h = Harness::new(dev.clone());
        let (_sh, va, q) = ctx_with_cmd_bo(&mut h);

        // A BO created without an address, then given one the host cannot map (outside the context's slice).
        h.gem_new(1, 4, 0, 4096, MSM_BO_CACHED_COHERENT, 2);
        h.gpu
            .create_blob(
                1,
                12,
                gpu3d::BLOB_HOST3D_GUEST,
                gpu3d::BLOB_FLAG_MAPPABLE,
                2,
                4096,
                &[Entry::new(TEST_RAM_PHYS + 0x30000, 4096)],
            )
            .expect("create BO");
        h.gem_set_iova(1, 5, 12, va + TEST_VA_SIZE);
        h.gem_submit(1, 6, q, 7, &[(MSM_SUBMIT_BO_READ, 11)], &[(0, 0, 16)]);
        assert!(dev.inner.lock().unwrap().submits.is_empty());
        assert_eq!(h.gpu.st().ctx[&1].refused, 1);

        // The guest takes the address back (SET_IOVA 0): nothing unbacked is left.
        h.gem_set_iova(1, 7, 12, 0);
        h.gem_submit(1, 8, q, 8, &[(MSM_SUBMIT_BO_READ, 11)], &[(0, 0, 16)]);
        assert_eq!(dev.inner.lock().unwrap().submits.len(), 1);
        h.gpu.submit_fence(1, 1, 80).expect("submit_fence");
        h.gpu.waiter.flush_all();

        // Same for a detach of a BO whose mapping failed.
        h.gem_set_iova(1, 9, 12, va + TEST_VA_SIZE);
        assert_eq!(h.gpu.st().ctx[&1].unbacked.len(), 1);
        h.gpu.attach(1, 12, false).expect("detach");
        assert!(h.gpu.st().ctx[&1].unbacked.is_empty());
    }

    #[test]
    fn buffers_of_a_submit_that_never_retires_stay_mapped() {
        let dev = MockKgsl::new();
        let mut h = Harness::new(dev.clone());
        let (_sh, va, q) = ctx_with_cmd_bo(&mut h);
        let retired = retired_log(&h);

        // KGSL invalidated the context: the wait never says the timestamp retired.
        dev.wait_err.store(libc::EDEADLK, Ordering::SeqCst);
        h.gem_submit(1, 4, q, 7, &[(MSM_SUBMIT_BO_READ, 11)], &[(0, 0, 16)]);
        h.gpu.submit_fence(1, 1, 70).expect("submit_fence");
        h.gpu.waiter.flush_all();
        assert_eq!(*retired.lock().unwrap(), vec![70], "the guest's fence still retires");
        assert_eq!(h.gpu.waiter.figures().not_retired.load(Ordering::Relaxed), 1);

        // The guest frees the BO: its KGSL memory stays mapped (the GPU may still read it).
        h.gpu.unref(11);
        assert_eq!(dev.inner.lock().unwrap().allocs.len(), 1);
        assert_eq!(dev.inner.lock().unwrap().mapped_vas.len(), 1);
        assert_eq!(h.gpu.st().quarantine_bytes, 4096);

        // The parked path (a submit flushed before its fence arrives) keeps its buffers the same way.
        dev.wait_err.store(libc::ETIMEDOUT, Ordering::SeqCst);
        h.gem_new(1, 5, va + 0x40000, 4096, MSM_BO_CACHED_COHERENT, 2);
        h.gpu
            .create_blob(
                1,
                14,
                gpu3d::BLOB_HOST3D_GUEST,
                gpu3d::BLOB_FLAG_MAPPABLE,
                2,
                4096,
                &[Entry::new(TEST_RAM_PHYS + 0x40000, 4096)],
            )
            .expect("create cmd BO 2");
        h.gem_submit(1, 6, q, 8, &[(MSM_SUBMIT_BO_READ, 14)], &[(0, 0, 16)]);
        h.gpu.ctx_destroy(1);
        h.gpu.unref(14);
        assert_eq!(dev.inner.lock().unwrap().allocs.len(), 2);
        assert_eq!(h.gpu.st().quarantine_bytes, 8192);
    }

    #[test]
    fn no_write_back_into_guest_pages_of_a_bo_the_guest_dropped() {
        let gate = Arc::new((Mutex::new(false), Condvar::new()));
        let dev = MockKgsl::with_gate(Some(gate.clone()));
        let mut h = Harness::new(dev.clone());
        let (_sh, va, q) = ctx_with_cmd_bo(&mut h);

        // A second mappable BO (a render target) at guest RAM 0x20000, and one that stays (0x30000).
        for (seq, blob, res, off) in [(4u32, 2u32, 12u32, 0x20000u64), (5, 3, 13, 0x30000)] {
            h.gem_new(1, seq, va + off, 4096, MSM_BO_CACHED_COHERENT, blob);
            h.gpu
                .create_blob(
                    1,
                    res,
                    gpu3d::BLOB_HOST3D_GUEST,
                    gpu3d::BLOB_FLAG_MAPPABLE,
                    u64::from(blob),
                    4096,
                    &[Entry::new(TEST_RAM_PHYS + off, 4096)],
                )
                .expect("create BO");
        }
        // The GPU fills both with opaque-black pixels.
        let svm_ids: Vec<u32> = {
            let st = h.gpu.st();
            [12u32, 13].iter().map(|r| st.ctx[&1].objects[r].svm.as_ref().unwrap().id).collect()
        };
        dev.set_on_submit(move |_, allocs| {
            for id in &svm_ids {
                for px in allocs.get_mut(id).unwrap().data.chunks_mut(4) {
                    px.copy_from_slice(&0xff00_0000u32.to_le_bytes());
                }
            }
        });
        h.gem_submit(1, 6, q, 7, &[(MSM_SUBMIT_BO_READ, 11)], &[(0, 0, 16)]);
        h.gpu.submit_fence(1, 1, 70).expect("submit_fence");

        // While the submit runs, the guest drops BO 12 and its kernel reuses the pages (a zone's lock word).
        h.gpu.unref(12);
        le::put_u32(h.guest_slice_mut(0x20000, 4), 0, 0x1234_5678);

        *gate.0.lock().unwrap() = true;
        gate.1.notify_all();
        h.gpu.waiter.flush_all();

        assert_eq!(le::u32(h.guest_slice(0x20000, 4), 0), 0x1234_5678, "a dropped BO's pages are not written");
        assert_eq!(le::u32(h.guest_slice(0x30000, 4), 0), 0xff00_0000, "a live BO still gets the GPU's pixels");
        assert_eq!(h.gpu.telemetry.gone_bos.load(Ordering::Relaxed), 1);
        assert_eq!(h.gpu.telemetry.gone_bytes.load(Ordering::Relaxed), 4096);
    }

    #[test]
    fn bo_life_end_waits_for_a_write_back_in_progress() {
        let life = BoLife::new();
        let reader = life.0.read().unwrap();
        let l2 = life.clone();
        let ended = Arc::new(AtomicBool::new(false));
        let e2 = ended.clone();
        let t = std::thread::spawn(move || {
            l2.end();
            e2.store(true, Ordering::SeqCst);
        });
        // The writer cannot finish while a write-back holds the read lock.
        std::thread::yield_now();
        assert!(!ended.load(Ordering::SeqCst));
        drop(reader);
        t.join().unwrap();
        assert!(ended.load(Ordering::SeqCst));
        assert!(!*life.0.read().unwrap());
    }

    #[test]
    fn page_hash_sees_every_byte_and_is_never_zero() {
        let mut page = vec![0u8; PAGE_SIZE as usize];
        // SAFETY: `page` is readable for its length.
        let base = unsafe { page_hash(page.as_ptr(), page.len()) };
        assert_ne!(base, 0);
        for at in [0usize, 7, 8, 1000, 2048, 4095] {
            page[at] ^= 0x80;
            // SAFETY: as above.
            assert_ne!(unsafe { page_hash(page.as_ptr(), page.len()) }, base, "byte {at}");
            page[at] ^= 0x80;
        }
        // Two words swapped is another page.
        page[0] = 1;
        page[8] = 2;
        // SAFETY: as above.
        let a = unsafe { page_hash(page.as_ptr(), page.len()) };
        page.swap(0, 8);
        // SAFETY: as above.
        assert_ne!(unsafe { page_hash(page.as_ptr(), page.len()) }, a);
    }

    #[test]
    fn copy_and_hash_matches_copy_plus_page_hash() {
        for &len in &[0usize, 1, 7, 8, 15, 31, 32, 33, 63, 64, 100, PAGE_SIZE as usize] {
            let src: Vec<u8> = (0..len).map(|i| ((i as u32).wrapping_mul(131).wrapping_add(17) & 0xff) as u8).collect();
            let mut dst1 = vec![0xaau8; len];
            let mut dst2 = vec![0x55u8; len];
            // SAFETY: non-overlapping slices of length `len`.
            let h1 = unsafe { copy_and_hash(src.as_ptr(), dst1.as_mut_ptr(), len) };
            dst2.copy_from_slice(&src);
            // SAFETY: `dst2` is readable for `len` bytes.
            let h2 = unsafe { page_hash(dst2.as_ptr(), len) };
            assert_eq!(dst1, dst2, "copied bytes mismatch at len={len}");
            assert_eq!(h1, h2, "hash mismatch at len={len}");
            assert_ne!(h1, 0);
        }
    }

    /// Context 1 with a cmd BO (res 11) and a mappable 2-page BO (res 12) at guest RAM 0x20000.
    fn ctx_with_target(h: &mut Harness) -> (u64, u32, u32) {
        let (_sh, va, q) = ctx_with_cmd_bo(h);
        h.gem_new(1, 4, va + 0x20000, 8192, MSM_BO_CACHED_COHERENT, 2);
        h.gpu
            .create_blob(
                1,
                12,
                gpu3d::BLOB_HOST3D_GUEST,
                gpu3d::BLOB_FLAG_MAPPABLE,
                2,
                8192,
                &[Entry::new(TEST_RAM_PHYS + 0x20000, 8192)],
            )
            .expect("create target");
        let id = h.gpu.st().ctx[&1].objects[&12].svm.as_ref().unwrap().id;
        (va, q, id)
    }

    #[test]
    fn a_cpu_write_during_a_submit_survives_the_write_back_of_pages_the_gpu_did_not_write() {
        let gate = Arc::new((Mutex::new(false), Condvar::new()));
        let dev = MockKgsl::with_gate(Some(gate.clone()));
        let mut h = Harness::new(dev.clone());
        let (_va, q, id) = ctx_with_target(&mut h);
        le::put_u32(h.guest_slice_mut(0x20000, 4), 0, 0x0000_0001);

        // The GPU writes only page 1 of the target.
        dev.set_on_submit(move |_, allocs| le::put_u32(&mut allocs.get_mut(&id).unwrap().data, 4096, 0xff00_0000));
        h.gem_submit(1, 5, q, 7, &[(MSM_SUBMIT_BO_READ, 11)], &[(0, 0, 16)]);
        h.gpu.submit_fence(1, 1, 70).expect("submit_fence");

        // While it runs, the guest CPU writes page 0 (the next frame's vertices).
        le::put_u32(h.guest_slice_mut(0x20000, 4), 0, 0x0000_0002);
        *gate.0.lock().unwrap() = true;
        gate.1.notify_all();
        h.gpu.waiter.flush_all();

        assert_eq!(le::u32(h.guest_slice(0x20000, 4), 0), 2, "the CPU's write is not put back to the old bytes");
        assert_eq!(le::u32(h.guest_slice(0x21000, 4), 0), 0xff00_0000, "the GPU's page is written back");

        // The next submit uploads the CPU's page 0 and nothing else.
        let up0 = h.gpu.telemetry.upload_bytes.load(Ordering::Relaxed);
        h.gem_submit(1, 6, q, 8, &[(MSM_SUBMIT_BO_READ, 11)], &[(0, 0, 16)]);
        assert_eq!(h.gpu.telemetry.upload_bytes.load(Ordering::Relaxed) - up0, PAGE_SIZE);
        assert_eq!(le::u32(&dev.inner.lock().unwrap().allocs[&id].data, 0), 2);
        h.gpu.submit_fence(1, 1, 80).expect("submit_fence");
        h.gpu.waiter.flush_all();
    }

    #[test]
    fn unchanged_pages_are_neither_uploaded_nor_written_back() {
        let dev = MockKgsl::new();
        let mut h = Harness::new(dev.clone());
        let (_va, q, id) = ctx_with_target(&mut h);
        for (i, page) in [0x20000u64, 0x21000].iter().enumerate() {
            le::put_u32(h.guest_slice_mut(*page, 4), 0, 0x100 + i as u32);
        }
        let t = &h.gpu.telemetry;
        let submit = |h: &Harness, seq: u32, fence: u32| {
            h.gem_submit(1, seq, q, fence, &[(MSM_SUBMIT_BO_READ, 11)], &[(0, 0, 16)]);
            h.gpu.submit_fence(1, 1, u64::from(fence)).expect("submit_fence");
            h.gpu.waiter.flush_all();
        };
        submit(&h, 5, 7);
        let (up1, dl1) = (t.upload_bytes.load(Ordering::Relaxed), t.download_bytes.load(Ordering::Relaxed));
        assert!(up1 >= 8, "the first upload brings the guest's words");
        assert_eq!(dl1, 0, "nothing written by the GPU, nothing written back");

        // Nothing changed: the second submit copies nothing either way.
        submit(&h, 6, 8);
        assert_eq!(t.upload_bytes.load(Ordering::Relaxed), up1);
        assert_eq!(t.download_bytes.load(Ordering::Relaxed), 0);

        // The GPU changes one word: exactly its page comes back, and the next upload sends nothing.
        dev.set_on_submit(move |_, allocs| le::put_u32(&mut allocs.get_mut(&id).unwrap().data, 4100, 0xabcd));
        submit(&h, 7, 9);
        assert_eq!(le::u32(h.guest_slice(0x21004, 4), 0), 0xabcd);
        assert_eq!(t.upload_bytes.load(Ordering::Relaxed), up1);
        dev.inner.lock().unwrap().on_submit = None;
        submit(&h, 8, 10);
        assert_eq!(t.upload_bytes.load(Ordering::Relaxed), up1, "the GPU's own page is not sent back up");
    }

    #[test]
    fn kgsl_page_fault_lines_are_parsed_for_this_process_only() {
        let line = "3,4321,673394823,-;kgsl kgsl-3d0: |kgsl_iommu_fault_handler| GPU PAGE FAULT: addr = 71505A900 pid= 8498 name=xnuhost";
        assert_eq!(parse_gpu_fault(line, 8498), Some(0x7_1505_a900));
        assert_eq!(parse_gpu_fault(line, 1), None);
        assert_eq!(parse_gpu_fault("kgsl kgsl-3d0: ---- nearby memory ----", 8498), None);
    }

    #[test]
    fn a_gpu_page_fault_cuts_off_the_contexts_with_work_on_the_gpu() {
        let gate = Arc::new((Mutex::new(false), Condvar::new()));
        let dev = MockKgsl::with_gate(Some(gate.clone()));
        let mut h = Harness::new(dev.clone());
        let (_sh, _va, q) = ctx_with_cmd_bo(&mut h);
        h.gpu.ctx_create(2, gpu3d::CAPSET_DRM, b"idle").expect("ctx 2");

        // Context 1 has a submit on the GPU when the fault (outside every client's slice) is logged.
        h.gem_submit(1, 4, q, 7, &[(MSM_SUBMIT_BO_READ, 11)], &[(0, 0, 16)]);
        h.gpu.submit_fence(1, 1, 70).expect("submit_fence");
        let what = inject_gpu_fault(&h, 0x7_7a5a_6000);
        *gate.0.lock().unwrap() = true;
        gate.1.notify_all();
        h.gpu.waiter.flush_all();
        assert!(what.starts_with("slice 7 (no context)"), "{what}");
        assert!(what.contains("1 (test)") && !what.contains("idle"), "{what}");

        // Its next submit never reaches KGSL; context 2 (no work then) is untouched.
        let before = dev.inner.lock().unwrap().submits.len();
        h.gem_submit(1, 5, q, 8, &[(MSM_SUBMIT_BO_READ, 11)], &[(0, 0, 16)]);
        assert_eq!(dev.inner.lock().unwrap().submits.len(), before);
        assert!(h.gpu.st().ctx[&2].gpu_fault.is_none());
    }

    #[test]
    fn a_gpu_page_fault_keeps_the_contexts_alive_when_the_chip_survives_it() {
        let gate = Arc::new((Mutex::new(false), Condvar::new()));
        let dev = MockKgsl::adreno_740(Some(gate.clone()));
        let mut h = Harness::new(dev.clone());
        let (_sh, _va, q) = ctx_with_cmd_bo(&mut h);

        h.gem_submit(1, 4, q, 7, &[(MSM_SUBMIT_BO_READ, 11)], &[(0, 0, 16)]);
        h.gpu.submit_fence(1, 1, 70).expect("submit_fence");
        let what = inject_gpu_fault(&h, 0x4a_0000_1000);
        *gate.0.lock().unwrap() = true;
        gate.1.notify_all();
        h.gpu.waiter.flush_all();
        assert!(what.contains("contexts kept alive: 1 (test)"), "{what}");
        assert!(h.gpu.st().ctx[&1].gpu_fault.is_none());

        // Its next submit still reaches KGSL.
        let before = dev.inner.lock().unwrap().submits.len();
        h.gem_submit(1, 5, q, 8, &[(MSM_SUBMIT_BO_READ, 11)], &[(0, 0, 16)]);
        assert!(dev.inner.lock().unwrap().submits.len() > before);
    }

    fn inject_gpu_fault(h: &Harness, addr: u64) -> String {
        note_gpu_fault(
            &mut h.gpu.st(),
            addr,
            h.gpu.probe.va_start,
            h.gpu.slice_size,
            cut_off_after_gpu_fault(&h.gpu.probe),
        )
    }

    #[test]
    fn only_adreno_740_guards_above_the_svm_window_up_to_the_exclusive_limit() {
        const ABOVE_WINDOW: u64 = 0x4a_0000_1000;
        const LIMIT: u64 = 0x80_0000_0000;
        let other = Harness::new(MockKgsl::new());
        assert!(other.gpu.guards.map(&mut other.gpu.st(), ABOVE_WINDOW).is_none());
        let old_end = other.gpu.probe.va_start + other.gpu.probe.va_size;
        assert!(other.gpu.guards.map(&mut other.gpu.st(), old_end - 1).is_some());
        assert!(other.gpu.guards.map(&mut other.gpu.st(), old_end).is_none());

        let a740 = Harness::new(MockKgsl::adreno_740(None));
        let map = |addr| a740.gpu.guards.map(&mut a740.gpu.st(), addr);
        let (base, size) = map(ABOVE_WINDOW).expect("S23 fault address above the normal window");
        assert!(base <= ABOVE_WINDOW && ABOVE_WINDOW < base + size);
        let (base, size) = map(LIMIT - 1).expect("last byte below the expanded limit");
        assert_eq!(base + size, LIMIT);
        assert!(map(LIMIT).is_none());
        assert!(map(a740.gpu.probe.va_start - 1).is_none());
    }

    #[test]
    fn guards_cover_known_fault_addresses_yield_to_bos_and_come_back() {
        let dev = MockKgsl::new();
        let mut h = Harness::new(dev.clone());
        let (_sh, _va, q) = ctx_with_cmd_bo(&mut h);
        h.gpu.st().guards_on = true;
        h.gpu.reguard_known();
        let ranges = |h: &Harness| h.gpu.st().guards.iter().map(|g| (g.iova, g.mmapsize)).collect::<Vec<_>>();
        assert_eq!(ranges(&h), vec![(0x7_1500_0000, GUARD_BYTES), (0x7_7a50_0000, GUARD_BYTES)]);
        // The guard reads as zeros.
        let g = h.gpu.st().guards[1].clone();
        assert_eq!(dev.inner.lock().unwrap().allocs[&g.id].data[0x6000], 0);
        drop(g);

        // A client in slice 1 puts a BO over the first one: the BO gets the range.
        let sh2 = h.open_ctx(2, 20);
        let va2 = h.get_param(2, sh2, 1, MSM_PARAM_VA_START);
        assert_eq!(va2, 0x7_1000_0000);
        h.gem_new(2, 2, 0x7_1500_0000, 64 << 10, MSM_BO_CACHED_COHERENT, 1);
        h.gpu
            .create_blob(
                2,
                21,
                gpu3d::BLOB_HOST3D_GUEST,
                gpu3d::BLOB_FLAG_MAPPABLE,
                1,
                64 << 10,
                &[Entry::new(TEST_RAM_PHYS + 0x40000, 64 << 10)],
            )
            .expect("BO over a guard");
        assert_eq!(ranges(&h), vec![(0x7_7a50_0000, GUARD_BYTES)]);

        // The BO goes; before the GPU runs again the address is guarded again (a window beside nothing else).
        h.gpu.unref(21);
        h.gem_submit(1, 4, q, 7, &[(MSM_SUBMIT_BO_READ, 11)], &[(0, 0, 16)]);
        assert_eq!(ranges(&h), vec![(0x7_7a50_0000, GUARD_BYTES), (0x7_1500_0000, GUARD_BYTES)]);
        h.gpu.submit_fence(1, 1, 70).expect("submit_fence");
        h.gpu.waiter.flush_all();
    }

    #[test]
    fn a_fault_gets_a_guard_in_a_window_free_of_bos() {
        let dev = MockKgsl::new();
        let mut h = Harness::new(dev.clone());
        let (_sh, va, _q) = ctx_with_cmd_bo(&mut h);
        // The cmd BO sits at va + 0x10000: a fault one page above it gets a 64 KiB-or-smaller window, never the BO's.
        let guards = h.gpu.guards.clone();
        let got = guards.map(&mut h.gpu.st(), va + 0x11800).expect("guard");
        assert!(!ranges_overlap(got.0, got.1, va + 0x10000, 4096), "{got:x?}");
        assert!(ranges_overlap(got.0, got.1, va + 0x11800, 1));
        // Outside the SVM window: no guard.
        assert!(guards.map(&mut h.gpu.st(), 0x1000).is_none());
    }

    #[test]
    #[ignore]
    fn bench_sync_guest_to_svm() {
        use std::hint::black_box;
        use std::time::Instant;

        const SIZE: u64 = 4 << 20; // 4 MiB = 1,024 pages
        const ITERS: usize = 100;

        let mut guest = vec![0u8; SIZE as usize];
        for (i, b) in guest.iter_mut().enumerate() {
            *b = ((i as u32).wrapping_mul(2654435761) >> 24) as u8;
        }

        let dev = MockKgsl::new();
        let alloc = dev.alloc_svm(SIZE, 0).expect("alloc_svm");
        let svm_ptr = dev.mmap_svm(alloc.id, TEST_VA_START, alloc.mmapsize).expect("mmap_svm");
        let live = Arc::new(AtomicU64::new(alloc.mmapsize));
        let svm = SvmMapping {
            id: alloc.id,
            iova: TEST_VA_START,
            ptr: svm_ptr as usize,
            mmapsize: alloc.mmapsize,
            size: SIZE,
            use_writeback: false,
            use_iocoherent: false,
            dev: dev.clone(),
            live,
            hashes: (0..(SIZE / PAGE_SIZE)).map(|_| AtomicU64::new(0)).collect(),
        };
        let ram = GuestRam { host: guest.as_ptr() as usize, phys: TEST_RAM_PHYS, size: SIZE };
        let entries = [Entry::new(TEST_RAM_PHYS, SIZE as u32)];
        let slice = SyncSlice { svm_off: 0, len: SIZE, entry_idx: 0, entry_pos: 0 };

        // Warmup
        for _ in 0..5 {
            let res = sync_guest_to_svm_range(black_box(&entries), ram, black_box(&svm), true, slice);
            black_box(res);
        }

        let t0 = Instant::now();
        let mut copied_total = 0u64;
        let mut scanned_total = 0u64;
        for _ in 0..ITERS {
            let (c, s) = sync_guest_to_svm_range(black_box(&entries), ram, black_box(&svm), true, slice);
            copied_total += c;
            scanned_total += s;
        }
        let elapsed = t0.elapsed();
        black_box((copied_total, scanned_total));
        assert_eq!(copied_total, ITERS as u64 * SIZE);
        assert_eq!(scanned_total, ITERS as u64 * SIZE);

        let ms = elapsed.as_secs_f64() * 1e3;
        let total_gb = (ITERS as f64 * SIZE as f64) / 1e9;
        let gb_s = total_gb / elapsed.as_secs_f64();
        let ms_per_iter = ms / ITERS as f64;
        println!(
            "BENCH bench_sync_guest_to_svm: {ITERS} x 4 MiB ({:.1} MiB) in {ms:.2} ms \
             ({gb_s:.2} GB/s, {ms_per_iter:.2} ms/iter)",
            (ITERS as u64 * SIZE) as f64 / (1024.0 * 1024.0)
        );
    }
}
