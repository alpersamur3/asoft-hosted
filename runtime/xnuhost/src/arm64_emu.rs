// SPDX-License-Identifier: MIT
//! ARMv8.0 software `SIGILL` emulation for non-PAC hosts (ARMv8.3 Pointer Authentication in software-no-PAC mode,
//! ARMv8.1 LSE atomics, and ARMv8.3 RCpc `LDAPR`).
//!
//! Inactive (`is_active() == false`) on hosts that provide hardware Pointer Authentication (`XH_FEATURE_PAC`, e.g.
//! Galaxy S24 Ultra / SM8650) under the default `non-pac-emu=auto`, adding zero overhead to the hot path.
//!
//! Instruction encodings follow the Arm Architecture Reference Manual for A-profile (C4.1, C6.2) and the MIT-licensed
//! decoders/semantics in `external/iOSPlus10` (`tools/op10tool/src/a64.rs` and `2960-laurel-lse-emulation.patch`):
//! - PAC stripping uses a canonical 48-bit VA layout (bit 55 = 0 zero-extends bits 63:48; bit 55 = 1 sign-extends
//!   bits 63:48).
//! - EL0 LSE and `LDAPR` apply TBI0 (top-byte ignore, bits 63:56 cleared while preserving bit 55 so upper-half
//!   addresses remain out of bounds), check natural alignment before accessing memory, and leave all registers and PC
//!   untouched on fault.

#[path = "arm64_emu_a13.rs"]
pub mod a13;
#[path = "arm64_emu_table.rs"]
pub mod table;

use crate::config::NonPacEmu;
use std::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, AtomicUsize, Ordering};

static ACTIVE: AtomicBool = AtomicBool::new(false);
static PAC_COUNT: AtomicU64 = AtomicU64::new(0);
static LSE_COUNT: AtomicU64 = AtomicU64::new(0);
static RCPC_COUNT: AtomicU64 = AtomicU64::new(0);
static FAULT_COUNT: AtomicU64 = AtomicU64::new(0);
/// User `XH_TRAP_ILLEGAL` words neither the stub nor [`emulate_user`] knows: iOS gets them as an undefined instruction
/// (the process dies of `EXC_BAD_INSTRUCTION` with no line of ours otherwise). A lasting tool: the 60 s line counts them
/// and each new word is named once ([`note_unhandled`]).
static UNHANDLED_COUNT: AtomicU64 = AtomicU64::new(0);
/// Standalone Mach-O header pages that kept Apple's PAC/LSE/RCpc words (`insn::is_macho_header_page` without
/// `MH_DYLIB_IN_CACHE`: exec hashes that page again from RAM and refuses the binary with `EBADEXEC` if a word changed).
static HEADER_PAGES_KEPT: AtomicU64 = AtomicU64::new(0);
/// Dyld shared-cache dylib header pages (`MH_DYLIB_IN_CACHE`) whose executable words past `32 + sizeofcmds` were
/// lowered in `user_text_fixup` (e.g. `libobjc.A.dylib`/`libobjcMsgSend*.dylib` `objc_msgSend`, `libsystem_kernel`).
static DSC_HEADER_PAGES_LOWERED: AtomicU64 = AtomicU64::new(0);
/// Banked in-stub `SIGILL` fast-path hits from exited threads (summed with live threads on the 60 s `non-pac-emu:` line).
static STUB_PAC_BANKED: AtomicU64 = AtomicU64::new(0);
static STUB_LSE_BANKED: AtomicU64 = AtomicU64::new(0);
static STUB_RCPC_BANKED: AtomicU64 = AtomicU64::new(0);
static STUB_FP16_BANKED: AtomicU64 = AtomicU64::new(0);
static STUB_SAMPLE_PC: AtomicU64 = AtomicU64::new(0);
static STUB_SAMPLE_INSN: AtomicU32 = AtomicU32::new(0);
/// In-stub traps split by where the trapping thread last trapped (`StubFastStats::by_pc`, [`StubPcRegion`]).
static STUB_BY_PC: [AtomicU64; 4] = [const { AtomicU64::new(0) }; 4];
/// Pages after a Mach-O header page, inside the header's signed range (`insn::macho_signed_header_bytes`: the load
/// commands and the rest of their 16 KiB signing page), given Apple's words back when mapped and kept unrewritten from
/// then on: exec hashes that range from RAM at every exec (2026-11-30, the Mi A3: usermanagerd and keybagd refused after
/// their first run). A lasting count on the 60 s line.
static SIGNED_RUN_PAGES: AtomicU64 = AtomicU64::new(0);
/// User FEAT_FP16 scalar/AdvSIMD words emulated (`emulate_fp16` and `a13::emulate`).
static FP16_COUNT: AtomicU64 = AtomicU64::new(0);
/// User ARMv8.1–v8.4 (A13) extended words emulated (`a13::emulate`: JSCVT, FCMA, FHM, DotProd, RDM, SHA3/512, RCpc2/LOR, DIT/SB).
static A13_EXT_COUNT: AtomicU64 = AtomicU64::new(0);
/// User code pages lowered via the runtime `A64T` patch table (`user_text_fixup`).
static TABLE_PAGES_LOWERED: AtomicU64 = AtomicU64::new(0);
/// Zero-slack trampoline pages filled via the runtime `A64T` patch table (`on_user_task_map`).
static TABLE_ZERO_PAGES: AtomicU64 = AtomicU64::new(0);
/// Total 32-bit instruction words written from the runtime `A64T` patch table (hash edits + zero-slack words).
static TABLE_WORDS_LOWERED: AtomicU64 = AtomicU64::new(0);

/// Fast-path atomic guard so hot paths pay zero lock overhead when no runtime `A64T` table is loaded.
static HAS_PATCH_TABLE: AtomicBool = AtomicBool::new(false);
static PATCH_TABLE: std::sync::RwLock<Option<std::sync::Arc<table::PatchTable>>> = std::sync::RwLock::new(None);
/// Detected dyld shared cache slide (`u64::MAX` while unknown).
static DSC_SLIDE: AtomicU64 = AtomicU64::new(u64::MAX);
/// Fast-path guard indicating `UserFipsState::pa_to_unslid` holds candidate pages awaiting slide detection.
static PA_TO_UNSLID_NONEMPTY: AtomicBool = AtomicBool::new(false);
/// Serializes rare first-fault population of zero-slack trampoline pages.
static ZERO_PAGE_LOCK: std::sync::Mutex<()> = std::sync::Mutex::new(());
static ZERO_WARNED: AtomicBool = AtomicBool::new(false);
const MAX_PA_TO_UNSLID: usize = 8192;
/// At most this many header pages are remembered (by their address in a task); the table starts again when full.
const MAX_SIGNED_HEADS: usize = 8192;
/// The distinct unhandled words named so far (a word is named once; at most this many are named).
const MAX_UNHANDLED_NAMED: usize = 64;
static UNHANDLED_NAMED: std::sync::Mutex<Vec<u32>> = std::sync::Mutex::new(Vec::new());
static PATCHED_ONE_WORD: AtomicU64 = AtomicU64::new(0);
static PATCHED_LSE_STUBS: AtomicU64 = AtomicU64::new(0);
/// Adjacent RWX stub pool for in-place kernel LSE `B stub` patching (`±128 MiB` from guest RAM).
/// Zero-initialized (disabled) on hardware-PAC hosts such as Galaxy S24 Ultra.
const KERNEL_STUB_POOL_SIZE: u64 = 4 * 1024 * 1024;
static STUB_POOL_BASE: AtomicU64 = AtomicU64::new(0);
static STUB_POOL_END: AtomicU64 = AtomicU64::new(0);
static STUB_POOL_CURSOR: AtomicU64 = AtomicU64::new(0);
static STUB_PATCH_LOCK: std::sync::Mutex<()> = std::sync::Mutex::new(());
/// Up to 4 `[lo, hi)` host VA ranges inside guest RAM that must not be modified in-place by kernel SIGILL patching
/// (e.g. `com.apple.kec.corecrypto`'s `__TEXT_EXEC`, which verifies its own bytes via FIPS HMAC during boot POST).
const MAX_PATCH_EXCLUDES: usize = 4;
static PATCH_EXCL_LO: [AtomicU64; MAX_PATCH_EXCLUDES] = [const { AtomicU64::new(0) }; MAX_PATCH_EXCLUDES];
static PATCH_EXCL_HI: [AtomicU64; MAX_PATCH_EXCLUDES] = [const { AtomicU64::new(0) }; MAX_PATCH_EXCLUDES];

// ---- Userland FIPS __TEXT preservation (libcorecrypto.dylib) ------------------------------------------------------
// On non-PAC hosts, `text_fixup` rewrites userland PAC/LDAPR instructions 1:1 in-place for speed. Apple's boot task
// `cc_fips_test` computes an HMAC-SHA256 over `libcorecrypto.dylib`'s `__TEXT,__text` section (verified against
// `__TEXT,__fips_hmacs`) and panics with exit -2074 if any byte changed. We detect any Mach-O header containing
// `__TEXT,__fips_hmacs` on `task_map`, record its slid `[lo, hi)` range, restore any already-patched words on those
// physical pages back to Apple's exact original bytes (also preserving XNU's `0025-text-fixup-once` CS validation),
// and keep those pages unpatched so `cc_fips_test` passes while 99.9% of the shared cache stays 1:1 patched.
const MAX_USER_FIPS: usize = 8;
const MAX_EARLY_MAPPED: usize = 16384;
/// Cap on `UserFipsState::non_pac_originals` (matching `MAX_SIGNED_HEADS` / `MAX_PA_TO_UNSLID`) so long non-PAC
/// sessions cannot grow unboundedly.
const MAX_NON_PAC_ORIGINALS: usize = 8192;
static USER_FIPS_COUNT: AtomicU64 = AtomicU64::new(0);
/// Atomic mirror of `UserFipsState::early_mapped.len()` so `on_user_task_map` skips `USER_FIPS` once capped.
static EARLY_MAPPED_LEN: AtomicUsize = AtomicUsize::new(0);
static USER_FIPS_LO: [AtomicU64; MAX_USER_FIPS] = [const { AtomicU64::new(0) }; MAX_USER_FIPS];
static USER_FIPS_HI: [AtomicU64; MAX_USER_FIPS] = [const { AtomicU64::new(0) }; MAX_USER_FIPS];

#[inline]
fn va_in_user_fips(va: u64) -> bool {
    let n = (USER_FIPS_COUNT.load(Ordering::Acquire) as usize).min(MAX_USER_FIPS);
    for i in 0..n {
        let lo = USER_FIPS_LO[i].load(Ordering::Relaxed);
        let hi = USER_FIPS_HI[i].load(Ordering::Relaxed);
        if va >= lo && va < hi {
            return true;
        }
    }
    false
}

#[derive(Default)]
struct UserFipsState {
    /// Physical page address -> list of `(word_index, original_word)` changed by `non_pac_one_word` or table edits.
    non_pac_originals: std::collections::HashMap<u64, Vec<(u16, u32)>>,
    /// Insertion order for bounded FIFO eviction of `non_pac_originals` at [`MAX_NON_PAC_ORIGINALS`].
    non_pac_originals_order: std::collections::VecDeque<u64>,
    /// Pages mapped before the FIPS Mach-O header was seen: `(page_va, page_pa)` for modified pages only.
    early_mapped: Vec<(u64, u64)>,
    /// Physical pages belonging to FIPS `__TEXT,__text` or a standalone executable's signed header run that must stay
    /// unpatched by `non_pac_one_word` / `A64T`. Maps `aligned_pa -> page_fingerprint(original_words)` so that if XNU
    /// frees and recycles a physical page frame for a different page (e.g. a dyld shared-cache trampoline page),
    /// `user_text_fixup` detects the content mismatch and automatically evicts the stale protection.
    protected_pas: std::collections::HashMap<u64, u64>,
    /// Mach-O header pages seen mapped: `(task_handle, header_va)` -> end of its signed header range
    /// (`insn::macho_signed_header_bytes`). Keyed per task so one process's ASLR header address never poisons another
    /// process's mappings at the same VA.
    signed_heads: std::collections::HashMap<(u64, u64), u64>,
    /// Every standalone Mach-O header seen mapped, `(task_handle, header_va)` -> end of its hashed range, also when
    /// that range is page 0 alone. Telemetry only: [`stub_pc_region`] names a trapping `pc` in a kept header range.
    exec_heads: std::collections::HashMap<(u64, u64), u64>,
    /// Physical page address -> unique dyld shared cache unslid VA (from `FLAG_UNIQUE_DSC_VA` table matches), used as
    /// Method 2 fallback for DSC slide detection and cleared once `DSC_SLIDE` is found.
    pa_to_unslid: std::collections::HashMap<u64, u64>,
}

impl UserFipsState {
    /// Inserts or replaces saved original words for `aligned_pa`, evicting the oldest entries FIFO when the table
    /// reaches [`MAX_NON_PAC_ORIGINALS`] so long non-PAC sessions cannot leak memory unboundedly.
    fn insert_non_pac_original(&mut self, aligned_pa: u64, saved: Vec<(u16, u32)>) {
        if !self.non_pac_originals.contains_key(&aligned_pa) {
            while self.non_pac_originals.len() >= MAX_NON_PAC_ORIGINALS {
                let Some(oldest) = self.non_pac_originals_order.pop_front() else { break };
                self.non_pac_originals.remove(&oldest);
            }
            if self.non_pac_originals_order.len() > MAX_NON_PAC_ORIGINALS * 2 {
                self.non_pac_originals_order.retain(|pa| self.non_pac_originals.contains_key(pa));
            }
            self.non_pac_originals_order.push_back(aligned_pa);
        }
        self.non_pac_originals.insert(aligned_pa, saved);
    }
}

static USER_FIPS: std::sync::OnceLock<std::sync::Mutex<UserFipsState>> = std::sync::OnceLock::new();

fn user_fips_state() -> &'static std::sync::Mutex<UserFipsState> {
    USER_FIPS.get_or_init(|| std::sync::Mutex::new(UserFipsState::default()))
}

/// Loads an `A64T` v1 runtime patch table from `path` via read-only `mmap` and installs it for `user_text_fixup` and
/// `on_user_task_map`. Only called when [`is_active`] is true.
pub fn load_patch_table(path: impl AsRef<std::path::Path>) -> Result<table::TableSummary, String> {
    let tbl = table::PatchTable::open(path)?;
    Ok(install_patch_table(tbl))
}

/// Installs a pre-validated [`table::PatchTable`] globally (also used by host unit tests).
pub fn install_patch_table(tbl: table::PatchTable) -> table::TableSummary {
    let summary = tbl.summary();
    DSC_SLIDE.store(u64::MAX, Ordering::Release);
    ZERO_WARNED.store(false, Ordering::Relaxed);
    {
        let mut st = user_fips_state().lock().unwrap_or_else(|e| e.into_inner());
        st.pa_to_unslid.clear();
    }
    PA_TO_UNSLID_NONEMPTY.store(false, Ordering::Release);
    {
        let mut slot = PATCH_TABLE.write().unwrap_or_else(|e| e.into_inner());
        *slot = Some(std::sync::Arc::new(tbl));
    }
    HAS_PATCH_TABLE.store(true, Ordering::Release);
    summary
}

/// Removes any installed runtime patch table and resets DSC slide detection state (unit tests).
#[cfg(test)]
pub(crate) fn clear_patch_table() {
    HAS_PATCH_TABLE.store(false, Ordering::Release);
    {
        let mut slot = PATCH_TABLE.write().unwrap_or_else(|e| e.into_inner());
        *slot = None;
    }
    DSC_SLIDE.store(u64::MAX, Ordering::Release);
    ZERO_WARNED.store(false, Ordering::Relaxed);
    {
        let mut st = user_fips_state().lock().unwrap_or_else(|e| e.into_inner());
        st.pa_to_unslid.clear();
    }
    PA_TO_UNSLID_NONEMPTY.store(false, Ordering::Release);
}

#[inline]
fn current_patch_table() -> Option<std::sync::Arc<table::PatchTable>> {
    if !HAS_PATCH_TABLE.load(Ordering::Acquire) {
        return None;
    }
    PATCH_TABLE.read().unwrap_or_else(|e| e.into_inner()).clone()
}

/// Returns the detected dyld shared cache slide, or `None` if not yet observed.
pub fn dsc_slide() -> Option<u64> {
    let slide = DSC_SLIDE.load(Ordering::Acquire);
    (slide != u64::MAX).then_some(slide)
}

/// Parses a 64-bit Mach-O header page (4 KiB) and returns `(text_sect_offset_from_hdr, text_sect_size)` if the
/// `__TEXT` segment contains both `__text` and a 32-byte `__fips_hmacs` section (i.e. `libcorecrypto.dylib`).
pub fn find_macho_fips_text(page: &[u8]) -> Option<(u64, u64)> {
    if page.len() < 32 {
        return None;
    }
    if u32::from_le_bytes(page[0..4].try_into().ok()?) != 0xfeed_facf {
        return None;
    }
    let ncmds = u32::from_le_bytes(page[16..20].try_into().ok()?) as usize;
    let sizeofcmds = u32::from_le_bytes(page[20..24].try_into().ok()?) as usize;
    let limit = page.len().min(32usize.saturating_add(sizeofcmds));
    let mut at = 32usize;
    let mut text_seg: Option<(u64, u64)> = None;
    let mut text_sect: Option<(u64, u64)> = None;
    let mut has_fips_hmacs = false;

    for _ in 0..ncmds {
        if at + 8 > limit {
            break;
        }
        let cmd = u32::from_le_bytes(page[at..at + 4].try_into().ok()?);
        let cmdsize = u32::from_le_bytes(page[at + 4..at + 8].try_into().ok()?) as usize;
        if cmdsize < 8 || at + cmdsize > limit {
            break;
        }
        if cmd == 0x19 && cmdsize >= 72 {
            let segname = &page[at + 8..at + 24];
            if segname.starts_with(b"__TEXT") {
                let seg_vmaddr = u64::from_le_bytes(page[at + 24..at + 32].try_into().ok()?);
                let seg_vmsize = u64::from_le_bytes(page[at + 32..at + 40].try_into().ok()?);
                if text_seg.is_none() {
                    text_seg = Some((seg_vmaddr, seg_vmsize));
                }
                let nsects = u32::from_le_bytes(page[at + 64..at + 68].try_into().ok()?) as usize;
                let max_sects = (cmdsize - 72) / 80;
                for k in 0..nsects.min(max_sects) {
                    let s = at + 72 + k * 80;
                    let sectname = &page[s..s + 16];
                    let s_segname = &page[s + 16..s + 32];
                    let addr = u64::from_le_bytes(page[s + 32..s + 40].try_into().ok()?);
                    let size = u64::from_le_bytes(page[s + 40..s + 48].try_into().ok()?);
                    let is_text_seg = s_segname.starts_with(b"__TEXT\0") || s_segname.starts_with(b"__TEXT_EXEC\0");
                    if sectname.starts_with(b"__text\0") && is_text_seg {
                        text_sect = Some((addr, size));
                    } else if sectname.starts_with(b"__fips_hmacs\0")
                        && s_segname.starts_with(b"__TEXT\0")
                        && size == 32
                    {
                        has_fips_hmacs = true;
                    }
                }
            }
        }
        at += cmdsize;
    }
    if has_fips_hmacs {
        let (seg_vm, seg_size) = text_seg?;
        let (sect_vm, sect_size) = text_sect?;
        let rel = sect_vm.checked_sub(seg_vm)?;
        // Protect the entire __TEXT segment (both __text and __const crypto/KAT tables) when its size is sane.
        if seg_size >= rel.saturating_add(sect_size) && seg_size <= 32 * 1024 * 1024 {
            return Some((0, seg_size));
        }
        if sect_size > 0 && sect_size <= 32 * 1024 * 1024 {
            return Some((rel, sect_size));
        }
    }
    None
}

#[inline]
fn page_fingerprint(words: &[u32]) -> u64 {
    let mut h = 0xcbf2_9ce4_8422_2325u64;
    for &w in words {
        h ^= u64::from(w);
        h = h.wrapping_mul(0x0000_0100_0000_01b3);
    }
    h
}

fn restore_fips_page_locked(st: &mut UserFipsState, pa: u64, fallback_words: Option<&[u32]>) -> bool {
    let page_pa = pa & !0xfff;
    let orig = st.non_pac_originals.remove(&page_pa);
    let mem = KernelMem::current();
    if mem.in_ram(page_pa, 4096) {
        // SAFETY: `page_pa` is a 4 KiB-aligned page verified inside the mapped RWX guest RAM window.
        let words = unsafe { std::slice::from_raw_parts_mut(page_pa as usize as *mut u32, 1024) };
        let restored = if let Some(orig) = orig {
            for (idx, w) in orig {
                if (idx as usize) < words.len() {
                    words[idx as usize] = w;
                }
            }
            flush_icache_range(page_pa, 4096);
            true
        } else {
            false
        };
        st.protected_pas.insert(page_pa, page_fingerprint(words));
        return restored;
    }
    if let Some(words) = fallback_words {
        st.protected_pas.insert(page_pa, page_fingerprint(words));
    }
    false
}

#[inline]
const fn imm19_signed(w: u32) -> i32 {
    (((w >> 5) & 0x7_ffff) as i32) << 13 >> 13
}

/// Fallback P0-3 detector for `libobjc.A.dylib`'s `objc_msgSend` bucket-race sequence when not already covered by an
/// `A64T` table edit: `b.ne next; eor x10, x10, x1; eor x10, x10, x16; brab/autib x17, x10` with `next: cbz x9, miss`.
/// On hardware PAC a zero bucket IMP fails `autib`/`brab` and jumps to miss; without PAC `br x17` would jump to PC 0.
/// Rewrites `eor; eor` to `cbz x17, miss; nop` (exact match to `oneios-a64`'s `objc_bucket_race`).
/// Scans only words at or above `min_word_idx` so Mach-O header and load-command bytes are never matched.
fn find_objc_bucket_race_edits(
    orig_words: &[u32],
    covered_mask: &[u64; 16],
    min_word_idx: usize,
) -> Vec<(usize, u32, u32)> {
    let mut out = Vec::new();
    let len = orig_words.len();
    if len < 4 {
        return out;
    }
    let start = min_word_idx.max(1);
    if start + 2 >= len {
        return out;
    }
    for i in start..len - 2 {
        if orig_words[i] != 0xca01_014a || orig_words[i + 1] != 0xca10_014a {
            continue;
        }
        if orig_words[i + 2] != 0xd71f_0e2a && orig_words[i + 2] != 0xdac1_1551 {
            continue;
        }
        if i < 1024 && (covered_mask[i >> 6] & (1u64 << (i & 63))) != 0 {
            continue;
        }
        if i + 1 < 1024 && (covered_mask[(i + 1) >> 6] & (1u64 << ((i + 1) & 63))) != 0 {
            continue;
        }
        let bne = orig_words[i - 1];
        if (bne & 0xff00_001f) != 0x5400_0001 {
            continue;
        }
        let next = (i - 1) as i64 + i64::from(imm19_signed(bne));
        if next < 0 || next as usize >= len {
            continue;
        }
        let cbz = orig_words[next as usize];
        if (cbz & 0xff00_001f) != 0xb400_0009 {
            continue;
        }
        let off = next + i64::from(imm19_signed(cbz)) - i as i64;
        if !(-(1i64 << 18)..(1i64 << 18)).contains(&off) {
            continue;
        }
        let cbz_x17 = 0xb400_0000u32 | (((off as u32) & 0x7_ffff) << 5) | 17;
        out.push((i, cbz_x17, 0xd503_201f));
    }
    out
}

/// Applies `xh_core::insn::text_fixup` (plus any matching `A64T` runtime patch table edits and the `objc_msgSend`
/// bucket-race rewrite) on a user text page while recording non-TSD/non-svc edits so any page belonging to
/// `libcorecrypto.dylib`'s FIPS `__TEXT,__text` or a signed Mach-O header run can be restored cleanly.
pub fn user_text_fixup(page_pa: u64, words: &mut [u32]) -> u32 {
    let aligned_pa = page_pa & !0xfff;
    let cur_fp = page_fingerprint(words);
    let is_protected = {
        let mut st = user_fips_state().lock().unwrap_or_else(|e| e.into_inner());
        match st.protected_pas.get(&aligned_pa).copied() {
            Some(fp) if fp == cur_fp => true,
            Some(_) => {
                // Physical frame was freed and recycled by XNU for a different page: drop stale protection.
                st.protected_pas.remove(&aligned_pa);
                st.non_pac_originals.remove(&aligned_pa);
                false
            }
            None => false,
        }
    };
    let svc = xh_core::insn::TEXT_FIXUP_SVC.load(Ordering::Relaxed);
    let dsc_dylib_start = xh_core::insn::dsc_dylib_header_end_word(words);
    let standalone_header = xh_core::insn::is_macho_header_page(words) && dsc_dylib_start.is_none();
    // Dyld shared-cache header pages (`dyld_v1  arm64e\0`, etc.) are compared byte-for-byte against
    // `pread` during dyld's preflight `mmap` check and hold no executable code; never modify them.
    let dsc_header =
        words.len() >= 4 && words[0] == u32::from_le_bytes(*b"dyld") && words[1] == u32::from_le_bytes(*b"_v1 ");
    if dsc_header {
        return 0;
    }
    if is_protected || standalone_header {
        // FIPS-protected pages and standalone Mach-O header pages keep their original non-PAC words (any traps on them
        // are emulated by the stub); TSD (and svc) fixups still apply.
        if standalone_header && !is_protected {
            HEADER_PAGES_KEPT.fetch_add(1, Ordering::Relaxed);
        }
        return xh_core::insn::text_fixup_with(words, false);
    }
    // Dyld shared-cache dylib header pages (`MH_DYLIB_IN_CACHE`) are never re-hashed by `exec`, and hot code such as
    // `objc_msgSend` (`libobjc.A.dylib` / `libobjcMsgSend*.dylib` at +0x800) and `libsystem_kernel` syscall stubs
    // reside on page 0 right after `32 + sizeofcmds`. Preserve the Mach-O header + load commands (`0..min_word_idx`)
    // verbatim, skip FIPS dylibs (`libcorecrypto.dylib`), and lower executable code at `min_word_idx..`.
    let min_word_idx = if let Some(code_start) = dsc_dylib_start {
        // SAFETY: `words` is a valid slice of `u32`s on little-endian.
        let hdr_bytes = unsafe { std::slice::from_raw_parts(words.as_ptr() as *const u8, words.len() * 4) };
        if find_macho_fips_text(hdr_bytes).is_some() {
            HEADER_PAGES_KEPT.fetch_add(1, Ordering::Relaxed);
            return xh_core::insn::text_fixup_with(words, false);
        }
        if code_start >= words.len() {
            return 0;
        }
        code_start
    } else {
        0
    };

    // Lookup the original unmodified 4 KiB page in the runtime A64T patch table (if loaded).
    let tbl_arc = if words.len() == 1024 { current_patch_table() } else { None };
    let mut edit_mask = [0u64; 16];
    let mut table_edits: &[table::WordEdit] = &[];
    if let Some(tbl) = tbl_arc.as_deref() {
        // SAFETY: `words` is a valid slice of 1024 `u32`s (4096 bytes) on little-endian.
        let page_bytes = unsafe { std::slice::from_raw_parts(words.as_ptr() as *const u8, 4096) };
        let hash = table::sha256(page_bytes);
        if let Some((meta, edits)) = tbl.lookup_hash(&hash) {
            // Verify EVERY expected_old and header boundary before applying any table edit so a mismatch never
            // partially corrupts a page or touches Mach-O header/load-command metadata.
            let all_match = edits.iter().all(|e| {
                let idx = e.word_idx as usize;
                idx >= min_word_idx && idx < words.len() && words[idx] == e.expected_old
            });
            if all_match {
                if (meta.page_flags & table::FLAG_UNIQUE_DSC_VA) != 0
                    && meta.unslid_va != 0
                    && DSC_SLIDE.load(Ordering::Acquire) == u64::MAX
                {
                    let mut st = user_fips_state().lock().unwrap_or_else(|e| e.into_inner());
                    if st.pa_to_unslid.len() < MAX_PA_TO_UNSLID {
                        st.pa_to_unslid.insert(aligned_pa, meta.unslid_va);
                        PA_TO_UNSLID_NONEMPTY.store(true, Ordering::Release);
                    }
                }
                for e in edits {
                    let idx = e.word_idx as usize;
                    edit_mask[idx >> 6] |= 1u64 << (idx & 63);
                }
                table_edits = edits;
            }
        }
    }

    // Detect the 4-word objc_msgSend bucket-race sequence against the original words (before fixup_word rewrites
    // brab/autib), skipping any indices already covered by table_edits or inside Mach-O load commands.
    let bucket_race_edits = find_objc_bucket_race_edits(words, &edit_mask, min_word_idx);

    let mut n = 0u32;
    let mut saved: Vec<(u16, u32)> = Vec::new();
    for (i, w) in words.iter_mut().enumerate() {
        if i < min_word_idx {
            continue;
        }
        if i < 1024 && (edit_mask[i >> 6] & (1u64 << (i & 63))) != 0 {
            continue;
        }
        let v = *w;
        let Some(r) = xh_core::insn::fixup_word(v, svc, true) else { continue };
        if i < 1024 && xh_core::insn::fixup_word(v, svc, false).is_none() {
            saved.push((i as u16, v));
        }
        *w = r;
        n += 1;
    }

    let mut table_edits_applied = 0u64;
    for e in table_edits {
        let idx = e.word_idx as usize;
        let orig = words[idx];
        if e.new_word != orig {
            if xh_core::insn::fixup_word(orig, svc, false).is_none() {
                saved.push((e.word_idx, orig));
            }
            words[idx] = e.new_word;
            n += 1;
            table_edits_applied += 1;
        }
    }

    for (idx, cbz_x17, nop) in bucket_race_edits {
        if idx < 1024 {
            saved.push((idx as u16, words[idx]));
        }
        if idx + 1 < 1024 {
            saved.push(((idx + 1) as u16, words[idx + 1]));
        }
        words[idx] = cbz_x17;
        words[idx + 1] = nop;
        n += 2;
    }

    if !saved.is_empty() && words.len() == 1024 {
        let mut st = user_fips_state().lock().unwrap_or_else(|e| e.into_inner());
        if st.protected_pas.get(&aligned_pa).copied() == Some(cur_fp) {
            for (idx, orig) in saved {
                words[idx as usize] = orig;
            }
            return 0;
        }
        st.insert_non_pac_original(aligned_pa, saved);
    }
    if table_edits_applied > 0 {
        TABLE_PAGES_LOWERED.fetch_add(1, Ordering::Relaxed);
        TABLE_WORDS_LOWERED.fetch_add(table_edits_applied, Ordering::Relaxed);
    }
    if dsc_dylib_start.is_some() && n > 0 {
        DSC_HEADER_PAGES_LOWERED.fetch_add(1, Ordering::Relaxed);
    }
    n
}

fn publish_dsc_slide(slide: u64, p_va: u64, unslid: u64) -> bool {
    if DSC_SLIDE.compare_exchange(u64::MAX, slide, Ordering::AcqRel, Ordering::Acquire).is_ok() {
        {
            let mut st = user_fips_state().lock().unwrap_or_else(|e| e.into_inner());
            st.pa_to_unslid.clear();
            st.pa_to_unslid.shrink_to_fit();
        }
        PA_TO_UNSLID_NONEMPTY.store(false, Ordering::Release);
        xh_core::logi!("non-pac-emu: dyld shared cache slide {:#x} (va {:#x} -> unslid {:#x})", slide, p_va, unslid);
        return true;
    }
    false
}

/// Attempts to determine the dyld shared cache ASLR slide from a mapped 4 KiB page using:
/// 1. The `dyld_v1  arm64e\0` shared-cache header's first mapping `address` (unslid VA), or
/// 2. A previously recorded unique DSC page physical address (`FLAG_UNIQUE_DSC_VA` in `user_text_fixup`).
fn try_detect_dsc_slide(tbl: &table::PatchTable, p_va: u64, p_pa: u64, page: &[u8]) -> Option<u64> {
    if DSC_SLIDE.load(Ordering::Acquire) != u64::MAX {
        return Some(DSC_SLIDE.load(Ordering::Acquire));
    }
    let max_slide = tbl.max_slide().max(0x4000_0000);
    // Method 1: dyld shared cache header page.
    if page.len() == 4096 && page.starts_with(b"dyld_v1  arm64e\0") {
        let map_off = u32::from_le_bytes([page[0x10], page[0x11], page[0x12], page[0x13]]) as usize;
        if map_off >= 0x40 && map_off + 8 <= 4096 {
            let unslid = u64::from_le_bytes([
                page[map_off],
                page[map_off + 1],
                page[map_off + 2],
                page[map_off + 3],
                page[map_off + 4],
                page[map_off + 5],
                page[map_off + 6],
                page[map_off + 7],
            ]);
            let sr_start = tbl.shared_region_start();
            let sr_end = sr_start.saturating_add(tbl.shared_region_size());
            if unslid >= sr_start && unslid < sr_end && p_va >= unslid {
                let slide = p_va - unslid;
                if (slide & 0xfff) == 0 && slide <= max_slide {
                    let _ = publish_dsc_slide(slide, p_va, unslid);
                    return dsc_slide();
                }
            }
        }
    }
    // Method 2: fallback via unique DSC page physical address captured in `user_text_fixup`.
    if PA_TO_UNSLID_NONEMPTY.load(Ordering::Acquire) {
        let maybe_unslid = {
            let st = user_fips_state().lock().unwrap_or_else(|e| e.into_inner());
            st.pa_to_unslid.get(&(p_pa & !0xfff)).copied()
        };
        if let Some(unslid) = maybe_unslid {
            let slide = p_va.wrapping_sub(unslid);
            if (slide & 0xfff) == 0 && slide <= max_slide {
                let _ = publish_dsc_slide(slide, p_va, unslid);
                return dsc_slide();
            }
        }
    }
    None
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum ZeroPageOutcome {
    Patched(usize),
    AlreadyPatched,
    NotZero,
}

/// Writes `zero_words` into a 4 KiB page if it is all-zero, returning `AlreadyPatched` if all target words already
/// hold their expected instructions, or `NotZero` without mutating the page if unexpected non-zero bytes are present.
fn apply_zero_page_words(words: &mut [u32], zero_words: &[table::ZeroWord]) -> ZeroPageOutcome {
    if words.len() != 1024 || zero_words.is_empty() {
        return ZeroPageOutcome::NotZero;
    }
    if zero_words.iter().all(|w| words[w.word_idx as usize] == w.new_word) {
        return ZeroPageOutcome::AlreadyPatched;
    }
    if !words.iter().all(|&w| w == 0) {
        return ZeroPageOutcome::NotZero;
    }
    for w in zero_words {
        words[w.word_idx as usize] = w.new_word;
    }
    ZeroPageOutcome::Patched(zero_words.len())
}

/// Called from `task::map` when `arm64_emu::is_active()`: detects `libcorecrypto.dylib`'s Mach-O header
/// (`__TEXT,__fips_hmacs`) and restores/protects all pages in its `__TEXT,__text` range.
/// The signed header range of a Mach-O (`insn::macho_signed_header_bytes`) is hashed from RAM at every exec, but only
/// its first 4 KiB page is recognisable when the kernel asks for the page's fixup (`user_text_fixup`). So: a header page
/// mapped at `va` is remembered with the end of its range; a page mapped later inside that range (the second to fourth
/// 4 KiB pages of a small daemon, where its `__text` begins) gets Apple's words back from the originals
/// `user_text_fixup` kept, and its physical page is kept unrewritten from then on (`protected_pas`; its PAC/LSE words
/// trap and the stub emulates them). Pure bookkeeping for a page outside such a range.
fn note_signed_header_run(task_handle: u64, va: u64, pa: u64, page: &[u8], exec_map: bool, in_dsc: bool) {
    if in_dsc {
        return;
    }
    // SAFETY: `page` is 4096 bytes of guest RAM, 4-aligned (a page).
    let words = unsafe { std::slice::from_raw_parts(page.as_ptr() as *const u32, page.len() / 4) };
    if let Some(bytes) = xh_core::insn::macho_signed_header_bytes(words) {
        // Dyld shared-cache dylibs (`MH_DYLIB_IN_CACHE` = 0x8000_0000 in `mach_header_64.flags`, `words[6]`) are never
        // re-hashed by `exec`, and trailing zero slack after their load commands can host `A64T` trampolines.
        if words.len() >= 7 && (words[6] & 0x8000_0000) != 0 {
            return;
        }
        let mut st = user_fips_state().lock().unwrap_or_else(|e| e.into_inner());
        if bytes > 4096 {
            if st.signed_heads.len() >= MAX_SIGNED_HEADS {
                st.signed_heads.clear();
            }
            st.signed_heads.insert((task_handle, va), va.wrapping_add(bytes));
        }
        // Telemetry only (`stub_pc_region`): where every standalone header's kept range is.
        if st.exec_heads.len() >= MAX_SIGNED_HEADS {
            st.exec_heads.clear();
        }
        st.exec_heads.insert((task_handle, va), va.wrapping_add(bytes));
        return;
    }
    if !exec_map {
        return;
    }
    let mut st = user_fips_state().lock().unwrap_or_else(|e| e.into_inner());
    if st.signed_heads.is_empty() {
        return;
    }
    let in_run = (1..xh_core::insn::MAX_SIGNED_HEADER_PAGES).any(|k| {
        va.checked_sub(k * 4096).and_then(|head| st.signed_heads.get(&(task_handle, head))).is_some_and(|&end| va < end)
    });
    if in_run && !st.protected_pas.contains_key(&(pa & !0xfff)) {
        restore_fips_page_locked(&mut st, pa, Some(words));
        SIGNED_RUN_PAGES.fetch_add(1, Ordering::Relaxed);
    }
}

/// A task handle is given to a new iOS process (`task::create`): forget the header ranges the handle's previous process
/// left in `signed_heads`. Task handles are slot indices and are reused; a stale `(handle, header_va)` range would make
/// [`note_signed_header_run`] give Apple's words back to (and protect for every process, `protected_pas` is keyed by
/// physical page) ordinary code pages the new process maps at those addresses, which then trap on every PAC/LSE word
/// forever. Only called when [`is_active`].
pub fn forget_task(task_handle: u64) {
    let mut st = user_fips_state().lock().unwrap_or_else(|e| e.into_inner());
    if !st.signed_heads.is_empty() {
        st.signed_heads.retain(|&(t, _), _| t != task_handle);
    }
    if !st.exec_heads.is_empty() {
        st.exec_heads.retain(|&(t, _), _| t != task_handle);
    }
}

/// Where a `pc` the task stub answered a trap at lies, for the 60 s line's `by last pc` split (index into
/// [`StubFastStats::by_pc`]): what is kept unrewritten on purpose (libcorecrypto's FIPS `__TEXT`, a standalone image's
/// header range that exec hashes) or what should have been lowered (the shared cache, other image code).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum StubPcRegion {
    /// libcorecrypto's FIPS `__TEXT` (kept for `cc_fips_test`'s HMAC).
    Fips = 0,
    /// The dyld shared cache, past its FIPS range.
    SharedCache = 1,
    /// A standalone image's header range that exec hashes (`insn::macho_signed_header_bytes`), kept unrewritten.
    ExecHeader = 2,
    /// Any other code: a standalone image past its header range, JIT, or the shared cache before its slide is known.
    Other = 3,
}

/// Names the region of a trapping user `pc` in task `task_handle` (see [`StubPcRegion`]). Takes the FIPS state lock;
/// called once a minute per live thread.
pub fn stub_pc_region(task_handle: u64, pc: u64) -> StubPcRegion {
    let pc = strip_pac(pc);
    if va_in_user_fips(pc) {
        return StubPcRegion::Fips;
    }
    if let (Some(tbl), Some(slide)) = (current_patch_table(), dsc_slide()) {
        let lo = tbl.shared_region_start().wrapping_add(slide);
        if pc >= lo && pc < lo.saturating_add(tbl.shared_region_size()) {
            return StubPcRegion::SharedCache;
        }
    }
    let page = pc & !0xfff;
    let st = user_fips_state().lock().unwrap_or_else(|e| e.into_inner());
    let kept = (0..xh_core::insn::MAX_SIGNED_HEADER_PAGES).any(|k| {
        page.checked_sub(k * 4096).and_then(|head| st.exec_heads.get(&(task_handle, head))).is_some_and(|&end| pc < end)
    });
    if kept {
        StubPcRegion::ExecHeader
    } else {
        StubPcRegion::Other
    }
}

/// Adds `hits` in-stub traps of one thread, last seen at `pc` in task `task_handle`, to the `by last pc` split.
pub fn note_stub_hits_at(task_handle: u64, pc: u64, hits: u64) {
    if hits == 0 || pc == 0 {
        return;
    }
    STUB_BY_PC[stub_pc_region(task_handle, pc) as usize].fetch_add(hits, Ordering::Relaxed);
}

pub fn on_user_task_map(task_handle: u64, va: u64, phys: u64, size: u64, prot: u32) {
    let mem = KernelMem::current();
    let tbl_arc = current_patch_table();
    let exec_map = (prot & xnuhost_abi::XH_PROT_EXEC) != 0;
    let mut off = 0u64;
    while off + 4096 <= size {
        let p_va = va.wrapping_add(off);
        let p_pa = phys.wrapping_add(off);
        off += 4096;
        if !mem.in_ram(p_pa, 4096) {
            continue;
        }
        let in_dsc = tbl_arc.as_deref().is_some_and(|tbl| {
            let slide = DSC_SLIDE.load(Ordering::Acquire);
            if slide == u64::MAX {
                return false;
            }
            let sr_lo = tbl.shared_region_start().wrapping_add(slide);
            let sr_hi = sr_lo.saturating_add(tbl.shared_region_size());
            p_va >= sr_lo && p_va < sr_hi
        });
        // Read-only page inspection scope (kept separate from mutable zero-slack patching below).
        {
            // SAFETY: `p_pa` is verified inside the mapped guest RAM window (4096 bytes).
            let page = unsafe { std::slice::from_raw_parts(p_pa as usize as *const u8, 4096) };
            note_signed_header_run(task_handle, p_va, p_pa, page, exec_map, in_dsc);
            // Fast check: 4-byte Mach-O 64-bit magic check (only inspect pages starting with MH_MAGIC_64).
            if u32::from_le_bytes([page[0], page[1], page[2], page[3]]) == 0xfeed_facf {
                if let Some((rel, text_size)) = find_macho_fips_text(page) {
                    let lo = p_va.wrapping_add(rel) & !0xfff;
                    let hi = p_va.wrapping_add(rel).wrapping_add(text_size).wrapping_add(0xfff) & !0xfff;
                    let mut st = user_fips_state().lock().unwrap_or_else(|e| e.into_inner());
                    let cur_n = (USER_FIPS_COUNT.load(Ordering::Relaxed) as usize).min(MAX_USER_FIPS);
                    let mut exists = false;
                    for i in 0..cur_n {
                        if USER_FIPS_LO[i].load(Ordering::Relaxed) == lo
                            && USER_FIPS_HI[i].load(Ordering::Relaxed) == hi
                        {
                            exists = true;
                            break;
                        }
                    }
                    if !exists && cur_n < MAX_USER_FIPS {
                        USER_FIPS_LO[cur_n].store(lo, Ordering::Relaxed);
                        USER_FIPS_HI[cur_n].store(hi, Ordering::Relaxed);
                        USER_FIPS_COUNT.store((cur_n + 1) as u64, Ordering::Release);
                        let mut restored = 0u32;
                        let mut kept = Vec::new();
                        for (eva, epa) in std::mem::take(&mut st.early_mapped) {
                            if eva >= lo && eva < hi {
                                if restore_fips_page_locked(&mut st, epa, None) {
                                    restored += 1;
                                }
                            } else {
                                kept.push((eva, epa));
                            }
                        }
                        st.early_mapped = kept;
                        EARLY_MAPPED_LEN.store(st.early_mapped.len(), Ordering::Relaxed);
                        if p_va >= lo && p_va < hi && restore_fips_page_locked(&mut st, p_pa, None) {
                            restored += 1;
                        }
                        xh_core::logi!(
                            "non-pac-emu: preserving userland FIPS __TEXT {:#x}..{:#x} ({} pages, {} restored)",
                            lo,
                            hi,
                            (hi - lo) >> 12,
                            restored
                        );
                    }
                }
            }
            if let Some(tbl) = tbl_arc.as_deref() {
                if DSC_SLIDE.load(Ordering::Acquire) == u64::MAX {
                    let _ = try_detect_dsc_slide(tbl, p_va, p_pa, page);
                }
            }
        }
        if va_in_user_fips(p_va) {
            let mut st = user_fips_state().lock().unwrap_or_else(|e| e.into_inner());
            restore_fips_page_locked(&mut st, p_pa, None);
        } else {
            if exec_map
                && EARLY_MAPPED_LEN.load(Ordering::Relaxed) < MAX_EARLY_MAPPED
                && USER_FIPS_COUNT.load(Ordering::Acquire) < MAX_USER_FIPS as u64
            {
                let mut st = user_fips_state().lock().unwrap_or_else(|e| e.into_inner());
                if st.non_pac_originals.contains_key(&(p_pa & !0xfff)) && st.early_mapped.len() < MAX_EARLY_MAPPED {
                    st.early_mapped.push((p_va, p_pa));
                    EARLY_MAPPED_LEN.store(st.early_mapped.len(), Ordering::Relaxed);
                }
            }
            // Zero-slack trampoline page population for executable shared-cache mappings.
            if exec_map {
                if let Some(tbl) = tbl_arc.as_deref() {
                    let slide = DSC_SLIDE.load(Ordering::Acquire);
                    if slide != u64::MAX {
                        let unslid_va = p_va.wrapping_sub(slide);
                        if let Some(zero_words) = tbl.lookup_zero(unslid_va) {
                            if !zero_words.is_empty() {
                                let _guard = ZERO_PAGE_LOCK.lock().unwrap_or_else(|e| e.into_inner());
                                // SAFETY: `p_pa` is a 4 KiB-aligned page verified inside the mapped RWX guest RAM
                                // window, with no overlapping borrows and serialized under `ZERO_PAGE_LOCK`.
                                let words = unsafe { std::slice::from_raw_parts_mut(p_pa as usize as *mut u32, 1024) };
                                match apply_zero_page_words(words, zero_words) {
                                    ZeroPageOutcome::Patched(written) => {
                                        flush_icache_range(p_pa, 4096);
                                        TABLE_ZERO_PAGES.fetch_add(1, Ordering::Relaxed);
                                        TABLE_WORDS_LOWERED.fetch_add(written as u64, Ordering::Relaxed);
                                    }
                                    ZeroPageOutcome::AlreadyPatched => {}
                                    ZeroPageOutcome::NotZero => {
                                        if !ZERO_WARNED.swap(true, Ordering::Relaxed) {
                                            xh_core::loge!(
                                                "non-pac-emu: refusing to overwrite non-zero trampoline page at va \
                                                 {:#x} (unslid {:#x})",
                                                p_va,
                                                unslid_va
                                            );
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}

/// Registers up to 4 `[lo, hi)` host VA ranges inside guest RAM to leave unpatched (still emulated cleanly).
pub fn set_kernel_patch_excludes(ranges: &[(u64, u64)]) {
    for i in 0..MAX_PATCH_EXCLUDES {
        let (lo, hi) = ranges.get(i).copied().unwrap_or((0, 0));
        PATCH_EXCL_LO[i].store(lo, Ordering::Relaxed);
        PATCH_EXCL_HI[i].store(hi, Ordering::Release);
    }
}

#[inline]
fn is_kernel_patch_excluded(pc: u64) -> bool {
    for i in 0..MAX_PATCH_EXCLUDES {
        let hi = PATCH_EXCL_HI[i].load(Ordering::Acquire);
        if hi != 0 {
            let lo = PATCH_EXCL_LO[i].load(Ordering::Relaxed);
            if pc >= lo && pc < hi {
                return true;
            }
        }
    }
    false
}

/// Returns whether non-PAC ARMv8.0 software `SIGILL` emulation is active for this session.
#[inline]
pub fn is_active() -> bool {
    ACTIVE.load(Ordering::Relaxed)
}

/// Sets whether non-PAC ARMv8.0 software `SIGILL` emulation is active.
pub fn set_active(active: bool) {
    ACTIVE.store(active, Ordering::Relaxed);
}

/// Resolves whether software emulation should be active given the `non-pac-emu` switch and hardware PAC support.
#[inline]
pub const fn resolve_active(mode: NonPacEmu, has_hw_pac: bool) -> bool {
    match mode {
        NonPacEmu::Auto => !has_hw_pac,
        NonPacEmu::Off => false,
        NonPacEmu::On => true,
    }
}

/// Per-thread or aggregate counts of user `SIGILL` traps handled directly inside the task stub's `xs_handler` fast
/// path (`emulate_in_stub`), plus one recent `(pc, insn)` sample for rapid root-cause diagnosis if a hot site stops
/// getting lowered.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct StubFastStats {
    pub pac: u64,
    pub lse: u64,
    pub rcpc: u64,
    pub fp16: u64,
    pub sample_pc: u64,
    pub sample_insn: u32,
    /// In-stub traps by the region of the trapping thread's last `pc` ([`StubPcRegion`]: fips, shared cache, exec header,
    /// other), cumulative; filled once a minute from the live threads' per-minute counts (`note_stub_hits_at`).
    pub by_pc: [u64; 4],
}

impl StubFastStats {
    pub const ZERO: StubFastStats =
        StubFastStats { pac: 0, lse: 0, rcpc: 0, fp16: 0, sample_pc: 0, sample_insn: 0, by_pc: [0; 4] };

    #[inline]
    pub const fn total(self) -> u64 {
        self.pac.saturating_add(self.lse).saturating_add(self.rcpc).saturating_add(self.fp16)
    }
}

/// Banks an exiting thread's in-stub `SIGILL` fast-path counters into the session totals before its trap slot is reused.
pub fn bank_stub_stats(s: StubFastStats) {
    if s.pac != 0 {
        STUB_PAC_BANKED.fetch_add(s.pac, Ordering::Relaxed);
    }
    if s.lse != 0 {
        STUB_LSE_BANKED.fetch_add(s.lse, Ordering::Relaxed);
    }
    if s.rcpc != 0 {
        STUB_RCPC_BANKED.fetch_add(s.rcpc, Ordering::Relaxed);
    }
    if s.fp16 != 0 {
        STUB_FP16_BANKED.fetch_add(s.fp16, Ordering::Relaxed);
    }
    if s.sample_pc != 0 {
        STUB_SAMPLE_PC.store(s.sample_pc, Ordering::Relaxed);
        STUB_SAMPLE_INSN.store(s.sample_insn, Ordering::Relaxed);
    }
}

/// Cumulative counts of emulated traps and emulation-side memory faults.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Stats {
    pub pac: u64,
    pub lse: u64,
    pub rcpc: u64,
    pub faults: u64,
    /// User words not emulated: sent to iOS as an undefined instruction.
    pub unhandled: u64,
    /// Standalone Mach-O header pages that kept Apple's words (no non-PAC rewrite).
    pub header_pages: u64,
    /// Dyld shared-cache dylib header pages (`MH_DYLIB_IN_CACHE`) lowered past `32 + sizeofcmds`.
    pub dsc_header_pages: u64,
    /// Pages inside a header's signed range given Apple's words back (`note_signed_header_run`).
    pub signed_pages: u64,
    /// User FEAT_FP16 scalar/AdvSIMD words emulated.
    pub fp16: u64,
    /// User ARMv8.1–v8.4 (A13) extended words emulated (`a13::emulate`).
    pub a13_ext: u64,
    /// User code pages lowered via the runtime `A64T` patch table (`user_text_fixup`).
    pub table_pages: u64,
    /// Zero-slack trampoline pages filled via the runtime `A64T` patch table (`on_user_task_map`).
    pub table_zero_pages: u64,
    /// Total 32-bit instruction words written from the runtime `A64T` patch table (hash edits + zero-slack words).
    pub table_words: u64,
    /// User `SIGILL` traps handled directly inside the task stub fast path (banked + live threads).
    pub stub_fast: StubFastStats,
}

impl Stats {
    /// All zero (a `const` for statics).
    pub const ZERO: Stats = Stats {
        pac: 0,
        lse: 0,
        rcpc: 0,
        faults: 0,
        unhandled: 0,
        header_pages: 0,
        dsc_header_pages: 0,
        signed_pages: 0,
        fp16: 0,
        a13_ext: 0,
        table_pages: 0,
        table_zero_pages: 0,
        table_words: 0,
        stub_fast: StubFastStats::ZERO,
    };

    #[inline]
    pub const fn total_emulated(self) -> u64 {
        self.pac + self.lse + self.rcpc
    }

    #[inline]
    pub const fn any(self) -> bool {
        self.pac != 0
            || self.lse != 0
            || self.rcpc != 0
            || self.faults != 0
            || self.unhandled != 0
            || self.dsc_header_pages != 0
            || self.fp16 != 0
            || self.a13_ext != 0
            || self.table_pages != 0
            || self.table_zero_pages != 0
            || self.table_words != 0
            || self.stub_fast.total() != 0
    }
}

/// Reads the current cumulative emulation counters (banked stub counters plus `live_stub` from active task threads).
pub fn stats_with_live_stub(live_stub: StubFastStats) -> Stats {
    let sample_pc = if live_stub.sample_pc != 0 { live_stub.sample_pc } else { STUB_SAMPLE_PC.load(Ordering::Relaxed) };
    let sample_insn =
        if live_stub.sample_pc != 0 { live_stub.sample_insn } else { STUB_SAMPLE_INSN.load(Ordering::Relaxed) };
    Stats {
        pac: PAC_COUNT.load(Ordering::Relaxed),
        lse: LSE_COUNT.load(Ordering::Relaxed),
        rcpc: RCPC_COUNT.load(Ordering::Relaxed),
        faults: FAULT_COUNT.load(Ordering::Relaxed),
        unhandled: UNHANDLED_COUNT.load(Ordering::Relaxed),
        header_pages: HEADER_PAGES_KEPT.load(Ordering::Relaxed),
        dsc_header_pages: DSC_HEADER_PAGES_LOWERED.load(Ordering::Relaxed),
        signed_pages: SIGNED_RUN_PAGES.load(Ordering::Relaxed),
        fp16: FP16_COUNT.load(Ordering::Relaxed),
        a13_ext: A13_EXT_COUNT.load(Ordering::Relaxed),
        table_pages: TABLE_PAGES_LOWERED.load(Ordering::Relaxed),
        table_zero_pages: TABLE_ZERO_PAGES.load(Ordering::Relaxed),
        table_words: TABLE_WORDS_LOWERED.load(Ordering::Relaxed),
        stub_fast: StubFastStats {
            pac: STUB_PAC_BANKED.load(Ordering::Relaxed).saturating_add(live_stub.pac),
            lse: STUB_LSE_BANKED.load(Ordering::Relaxed).saturating_add(live_stub.lse),
            rcpc: STUB_RCPC_BANKED.load(Ordering::Relaxed).saturating_add(live_stub.rcpc),
            fp16: STUB_FP16_BANKED.load(Ordering::Relaxed).saturating_add(live_stub.fp16),
            sample_pc,
            sample_insn,
            by_pc: [0, 1, 2, 3].map(|i| STUB_BY_PC[i].load(Ordering::Relaxed)),
        },
    }
}

/// Reads the current cumulative emulation counters.
pub fn stats() -> Stats {
    stats_with_live_stub(StubFastStats::ZERO)
}

/// The tail of the lines below for the counts that are not zero: fp16, A13 extensions, runtime patch table stats,
/// in-stub fast-path `SIGILL` counts, what iOS got as undefined, and header pages kept/lowered.
#[allow(clippy::too_many_arguments)]
fn extra_counts(
    unhandled: u64,
    header_pages: u64,
    dsc_header_pages: u64,
    signed_pages: u64,
    fp16: u64,
    a13_ext: u64,
    table_pages: u64,
    table_words: u64,
    table_zero_pages: u64,
    stub_fast: StubFastStats,
    sign: &str,
) -> String {
    let mut s = String::new();
    let stub_total = stub_fast.total();
    if stub_total != 0 {
        s.push_str(&format!(
            ", {sign}{stub_total} stub-fast ({sign}{} pac, {sign}{} lse, {sign}{} rcpc, {sign}{} fp16",
            stub_fast.pac, stub_fast.lse, stub_fast.rcpc, stub_fast.fp16
        ));
        if stub_fast.sample_pc != 0 {
            s.push_str(&format!("; sample pc {:#x} insn {:#010x}", stub_fast.sample_pc, stub_fast.sample_insn));
        }
        let [fips, dsc, exec_header, other] = stub_fast.by_pc;
        if fips | dsc | exec_header | other != 0 {
            s.push_str(&format!(
                "; by last pc {sign}{fips} fips, {sign}{dsc} dsc, {sign}{exec_header} exec header, {sign}{other} other"
            ));
        }
        s.push(')');
    }
    if fp16 != 0 {
        s.push_str(&format!(", {sign}{fp16} fp16"));
    }
    if a13_ext != 0 {
        s.push_str(&format!(", {sign}{a13_ext} a13-ext"));
    }
    if table_pages != 0 || table_words != 0 || table_zero_pages != 0 {
        s.push_str(&format!(
            ", {sign}{table_pages} pages lowered from table ({sign}{table_words} words, {sign}{table_zero_pages} zero-slack pages)"
        ));
    }
    if dsc_header_pages != 0 {
        s.push_str(&format!(", {sign}{dsc_header_pages} dsc-header pages lowered"));
    }
    if unhandled != 0 {
        s.push_str(&format!(", {sign}{unhandled} not emulated (iOS got an undefined instruction)"));
    }
    if header_pages != 0 {
        s.push_str(&format!(", {sign}{header_pages} Mach-O header pages kept as signed"));
    }
    if signed_pages != 0 {
        s.push_str(&format!(", {sign}{signed_pages} pages of signed headers given Apple's words back"));
    }
    s
}

/// Formats a concise lasting summary line for `s`, or `None` when nothing has been emulated or faulted.
pub fn format_summary_for(s: Stats) -> Option<String> {
    if !s.any() {
        return None;
    }
    Some(format!(
        "non-pac-emu: emulated {} traps (pac {}, lse {}, rcpc {}, faults {}){}",
        s.total_emulated(),
        s.pac,
        s.lse,
        s.rcpc,
        s.faults,
        extra_counts(
            s.unhandled,
            s.header_pages,
            s.dsc_header_pages,
            s.signed_pages,
            s.fp16,
            s.a13_ext,
            s.table_pages,
            s.table_words,
            s.table_zero_pages,
            s.stub_fast,
            ""
        )
    ))
}

/// Formats the cumulative summary line from the global atomic counters, or `None` when no trap was emulated.
pub fn format_summary() -> Option<String> {
    format_summary_for(stats())
}

/// Formats a periodic delta summary line over `seconds`, or `None` if no counter moved.
pub fn format_delta(now: Stats, before: Stats, seconds: u64) -> Option<String> {
    let pac = now.pac.saturating_sub(before.pac);
    let lse = now.lse.saturating_sub(before.lse);
    let rcpc = now.rcpc.saturating_sub(before.rcpc);
    let faults = now.faults.saturating_sub(before.faults);
    let unhandled = now.unhandled.saturating_sub(before.unhandled);
    let header_pages = now.header_pages.saturating_sub(before.header_pages);
    let dsc_header_pages = now.dsc_header_pages.saturating_sub(before.dsc_header_pages);
    let signed_pages = now.signed_pages.saturating_sub(before.signed_pages);
    let fp16 = now.fp16.saturating_sub(before.fp16);
    let a13_ext = now.a13_ext.saturating_sub(before.a13_ext);
    let table_pages = now.table_pages.saturating_sub(before.table_pages);
    let table_zero_pages = now.table_zero_pages.saturating_sub(before.table_zero_pages);
    let table_words = now.table_words.saturating_sub(before.table_words);
    let stub_fast = StubFastStats {
        pac: now.stub_fast.pac.saturating_sub(before.stub_fast.pac),
        lse: now.stub_fast.lse.saturating_sub(before.stub_fast.lse),
        rcpc: now.stub_fast.rcpc.saturating_sub(before.stub_fast.rcpc),
        fp16: now.stub_fast.fp16.saturating_sub(before.stub_fast.fp16),
        sample_pc: now.stub_fast.sample_pc,
        sample_insn: now.stub_fast.sample_insn,
        by_pc: [0, 1, 2, 3].map(|i| now.stub_fast.by_pc[i].saturating_sub(before.stub_fast.by_pc[i])),
    };
    if pac == 0
        && lse == 0
        && rcpc == 0
        && faults == 0
        && unhandled == 0
        && header_pages == 0
        && dsc_header_pages == 0
        && signed_pages == 0
        && fp16 == 0
        && a13_ext == 0
        && table_pages == 0
        && table_zero_pages == 0
        && table_words == 0
        && stub_fast.total() == 0
    {
        return None;
    }
    Some(format!(
        "non-pac-emu: {seconds} s: +{} emulated (+{pac} pac, +{lse} lse, +{rcpc} rcpc, +{faults} faults; total {}){}",
        pac + lse + rcpc,
        now.total_emulated(),
        extra_counts(
            unhandled,
            header_pages,
            dsc_header_pages,
            signed_pages,
            fp16,
            a13_ext,
            table_pages,
            table_words,
            table_zero_pages,
            stub_fast,
            "+"
        )
    ))
}

/// Counts a user word nothing emulates and names it once (pid, pc, the word), at most [`MAX_UNHANDLED_NAMED`] words:
/// the feature it needs (FP16 arithmetic, DotProd, JSCVT, ...) is the next thing to emulate.
fn note_unhandled(pid: i32, pc: u64, insn: u32) {
    UNHANDLED_COUNT.fetch_add(1, Ordering::Relaxed);
    let mut named = UNHANDLED_NAMED.lock().unwrap_or_else(|e| e.into_inner());
    if named.len() >= MAX_UNHANDLED_NAMED || named.contains(&insn) {
        return;
    }
    named.push(insn);
    xh_core::loge!(
        "non-pac-emu: word {:#010x} at pc {:#x} (task process {}) is not emulated: iOS gets an undefined instruction \
         ({} of at most {} words named)",
        insn,
        pc,
        pid,
        named.len(),
        MAX_UNHANDLED_NAMED
    );
}

/// Register view shared by kernel (`xh_core::regs::Regs`) and user (`xnuhost_abi::XhUserState`) trap frames.
pub struct TrapRegs<'a> {
    pub x: &'a mut [u64; 31],
    pub sp: &'a mut u64,
    pub pc: &'a mut u64,
}

impl<'a> TrapRegs<'a> {
    #[inline]
    pub fn from_kernel(r: &'a mut xh_core::regs::Regs) -> Self {
        Self { x: &mut r.x, sp: &mut r.sp, pc: &mut r.pc }
    }

    #[inline]
    pub fn from_user(s: &'a mut xnuhost_abi::XhUserState) -> Self {
        Self { x: &mut s.x, sp: &mut s.sp, pc: &mut s.pc }
    }

    /// Register `n` where 31 is `XZR` (reads 0).
    #[inline]
    pub fn get_zr(&self, n: u32) -> u64 {
        self.x.get(n as usize).copied().unwrap_or(0)
    }

    /// Sets register `n` where 31 is `XZR` (writes are ignored).
    #[inline]
    pub fn set_zr(&mut self, n: u32, val: u64) {
        if let Some(slot) = self.x.get_mut(n as usize) {
            *slot = val;
        }
    }

    /// Register `n` where 31 is `SP`.
    #[inline]
    pub fn get_sp(&self, n: u32) -> u64 {
        if n == 31 {
            *self.sp
        } else {
            self.x.get(n as usize).copied().unwrap_or(0)
        }
    }

    /// Sets register `n` where 31 is `SP`.
    #[inline]
    pub fn set_sp(&mut self, n: u32, val: u64) {
        if n == 31 {
            *self.sp = val;
        } else if let Some(slot) = self.x.get_mut(n as usize) {
            *slot = val;
        }
    }
}

/// Why an emulated memory access failed.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum MemFaultKind {
    /// Address did not satisfy natural alignment for LSE / `LDAPR`.
    Align,
    /// Address was unmapped, unwritable, or outside the allowed address space.
    Fault,
}

/// Fault returned by [`MemoryOps`] or pre-access checks; all guest registers and PC remain unmodified.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct MemFault {
    pub kind: MemFaultKind,
    pub va: u64,
    /// True for LSE read-modify-write / compare-and-swap instructions (require writable mapping in XNU `vm_fault`);
    /// false for pure loads (`LDRAA`/`LDRAB`, `LDAPR`).
    pub write: bool,
}

/// Instruction family handled by [`emulate_insn`] or [`a13::emulate`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum EmuClass {
    Pac,
    Lse,
    Rcpc,
    /// FEAT_FP16 scalar/AdvSIMD (`emulate_fp16` / `a13::emulate`): user traps only, counted in `FP16_COUNT`.
    Fp16,
    /// ARMv8.1–v8.4 A13 extended user traps (`a13::emulate`): JSCVT, FCMA, FHM, DotProd, RDM, SHA3/512, RCpc2/LOR, DIT/SB.
    A13Ext,
}

/// Outcome of emulating a single AArch64 instruction.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum EmuResult {
    Handled(EmuClass),
    Fault(MemFault),
    Unhandled,
}

/// Address-space rules for TBI0 and bounds checking.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum AddrMode {
    /// Kernel context inside `xnuhost`.
    Kernel,
    /// User iOS task process (`va_limit` = stub region base; 0 disables upper bound check in unit tests).
    User { va_limit: u64 },
}

/// Memory abstraction allowing 100% of instruction decode and execution to be unit-tested on the host.
pub trait MemoryOps {
    fn read_u8(&mut self, addr: u64) -> Result<u8, MemFault>;
    fn read_u16(&mut self, addr: u64) -> Result<u16, MemFault>;
    fn read_u32(&mut self, addr: u64) -> Result<u32, MemFault>;
    fn read_u64(&mut self, addr: u64) -> Result<u64, MemFault>;
    fn write_u8(&mut self, addr: u64, val: u8) -> Result<(), MemFault>;
    fn write_u16(&mut self, addr: u64, val: u16) -> Result<(), MemFault>;
    fn write_u32(&mut self, addr: u64, val: u32) -> Result<(), MemFault>;
    fn write_u64(&mut self, addr: u64, val: u64) -> Result<(), MemFault>;

    fn cas_u8(&mut self, addr: u64, expected: u8, new: u8) -> Result<u8, MemFault> {
        let old = self.read_u8(addr)?;
        if old == expected {
            self.write_u8(addr, new)?;
        }
        Ok(old)
    }

    fn cas_u16(&mut self, addr: u64, expected: u16, new: u16) -> Result<u16, MemFault> {
        let old = self.read_u16(addr)?;
        if old == expected {
            self.write_u16(addr, new)?;
        }
        Ok(old)
    }

    fn cas_u32(&mut self, addr: u64, expected: u32, new: u32) -> Result<u32, MemFault> {
        let old = self.read_u32(addr)?;
        if old == expected {
            self.write_u32(addr, new)?;
        }
        Ok(old)
    }

    fn cas_u64(&mut self, addr: u64, expected: u64, new: u64) -> Result<u64, MemFault> {
        let old = self.read_u64(addr)?;
        if old == expected {
            self.write_u64(addr, new)?;
        }
        Ok(old)
    }

    fn cas_u128(&mut self, addr: u64, exp0: u64, exp1: u64, new0: u64, new1: u64) -> Result<(u64, u64), MemFault> {
        let old0 = self.read_u64(addr)?;
        let old1 = self.read_u64(addr + 8)?;
        if old0 == exp0 && old1 == exp1 {
            self.write_u64(addr, new0)?;
            self.write_u64(addr + 8, new1)?;
        }
        Ok((old0, old1))
    }

    fn rmw_u8(&mut self, addr: u64, op: impl Fn(u8) -> u8) -> Result<u8, MemFault> {
        loop {
            let old = self.read_u8(addr)?;
            let new = op(old);
            if self.cas_u8(addr, old, new)? == old {
                return Ok(old);
            }
        }
    }

    fn rmw_u16(&mut self, addr: u64, op: impl Fn(u16) -> u16) -> Result<u16, MemFault> {
        loop {
            let old = self.read_u16(addr)?;
            let new = op(old);
            if self.cas_u16(addr, old, new)? == old {
                return Ok(old);
            }
        }
    }

    fn rmw_u32(&mut self, addr: u64, op: impl Fn(u32) -> u32) -> Result<u32, MemFault> {
        loop {
            let old = self.read_u32(addr)?;
            let new = op(old);
            if self.cas_u32(addr, old, new)? == old {
                return Ok(old);
            }
        }
    }

    fn rmw_u64(&mut self, addr: u64, op: impl Fn(u64) -> u64) -> Result<u64, MemFault> {
        loop {
            let old = self.read_u64(addr)?;
            let new = op(old);
            if self.cas_u64(addr, old, new)? == old {
                return Ok(old);
            }
        }
    }
}

/// Strips ARMv8.3 PAC signature bits using canonical 48-bit VA extension from bit 55:
/// bit 55 == 0 (lower/user VA) clears bits 63:48; bit 55 == 1 (upper/kernel VA) sets bits 63:48.
#[inline]
pub const fn strip_pac(va: u64) -> u64 {
    if (va & (1u64 << 55)) != 0 {
        va | 0xffff_0000_0000_0000
    } else {
        va & 0x0000_ffff_ffff_ffff
    }
}

/// Applies ARMv8.0 EL0 TBI0 (top-byte ignore): clears bits 63:56 while leaving bit 55 intact so upper-half addresses
/// stay out of bounds for EL0.
#[inline]
pub const fn strip_tbi0(va: u64) -> u64 {
    va & 0x00ff_ffff_ffff_ffff
}

/// Resolves an effective address for a memory access of `bytes` width.
/// If `require_align` is true, natural alignment is checked BEFORE any bounds check or memory access.
fn prepare_addr(va: u64, bytes: u64, require_align: bool, write: bool, mode: AddrMode) -> Result<u64, MemFault> {
    let addr = match mode {
        AddrMode::User { .. } => strip_tbi0(va),
        AddrMode::Kernel => va,
    };
    if require_align && (addr & (bytes - 1)) != 0 {
        return Err(MemFault { kind: MemFaultKind::Align, va, write });
    }
    if let AddrMode::User { va_limit } = mode {
        if (addr & (1u64 << 55)) != 0 {
            return Err(MemFault { kind: MemFaultKind::Fault, va, write });
        }
        if va_limit != 0 && (addr >= va_limit || addr.checked_add(bytes).is_none_or(|end| end > va_limit)) {
            return Err(MemFault { kind: MemFaultKind::Fault, va, write });
        }
    }
    Ok(addr)
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum AtomicAluOp {
    Add,
    Clr,
    Eor,
    Set,
    Smax,
    Smin,
    Umax,
    Umin,
    Swp,
}

#[inline]
fn alu_u8(op: AtomicAluOp, old: u8, arg: u8) -> u8 {
    match op {
        AtomicAluOp::Add => old.wrapping_add(arg),
        AtomicAluOp::Clr => old & !arg,
        AtomicAluOp::Eor => old ^ arg,
        AtomicAluOp::Set => old | arg,
        AtomicAluOp::Smax => (old as i8).max(arg as i8) as u8,
        AtomicAluOp::Smin => (old as i8).min(arg as i8) as u8,
        AtomicAluOp::Umax => old.max(arg),
        AtomicAluOp::Umin => old.min(arg),
        AtomicAluOp::Swp => arg,
    }
}

#[inline]
fn alu_u16(op: AtomicAluOp, old: u16, arg: u16) -> u16 {
    match op {
        AtomicAluOp::Add => old.wrapping_add(arg),
        AtomicAluOp::Clr => old & !arg,
        AtomicAluOp::Eor => old ^ arg,
        AtomicAluOp::Set => old | arg,
        AtomicAluOp::Smax => (old as i16).max(arg as i16) as u16,
        AtomicAluOp::Smin => (old as i16).min(arg as i16) as u16,
        AtomicAluOp::Umax => old.max(arg),
        AtomicAluOp::Umin => old.min(arg),
        AtomicAluOp::Swp => arg,
    }
}

#[inline]
fn alu_u32(op: AtomicAluOp, old: u32, arg: u32) -> u32 {
    match op {
        AtomicAluOp::Add => old.wrapping_add(arg),
        AtomicAluOp::Clr => old & !arg,
        AtomicAluOp::Eor => old ^ arg,
        AtomicAluOp::Set => old | arg,
        AtomicAluOp::Smax => (old as i32).max(arg as i32) as u32,
        AtomicAluOp::Smin => (old as i32).min(arg as i32) as u32,
        AtomicAluOp::Umax => old.max(arg),
        AtomicAluOp::Umin => old.min(arg),
        AtomicAluOp::Swp => arg,
    }
}

#[inline]
fn alu_u64(op: AtomicAluOp, old: u64, arg: u64) -> u64 {
    match op {
        AtomicAluOp::Add => old.wrapping_add(arg),
        AtomicAluOp::Clr => old & !arg,
        AtomicAluOp::Eor => old ^ arg,
        AtomicAluOp::Set => old | arg,
        AtomicAluOp::Smax => (old as i64).max(arg as i64) as u64,
        AtomicAluOp::Smin => (old as i64).min(arg as i64) as u64,
        AtomicAluOp::Umax => old.max(arg),
        AtomicAluOp::Umin => old.min(arg),
        AtomicAluOp::Swp => arg,
    }
}

/// Pure decoder and executor for ARMv8.3 PAC, ARMv8.1 LSE atomics, and ARMv8.3 RCpc `LDAPR`.
/// Does not modify global counters; call [`emulate_and_record`] from runtime paths.
pub fn emulate_insn(regs: &mut TrapRegs<'_>, mem: &mut impl MemoryOps, mode: AddrMode, insn: u32) -> EmuResult {
    // 1. Hint-space PAC instructions: 11010101 00000011 0010 imm7 11111
    if insn & 0xffff_f01f == 0xd503_201f {
        let imm = (insn >> 5) & 0x7f;
        match imm {
            // pacia1716, pacib1716, paciaz, paciasp, pacibz, pacibsp: software no-PAC mode leaves value clean
            8 | 10 | 24 | 25 | 26 | 27 => {
                *regs.pc = regs.pc.wrapping_add(4);
                return EmuResult::Handled(EmuClass::Pac);
            }
            // xpaclri, autiaz, autiasp, autibz, autibsp: strip PAC bits from x30
            7 | 28 | 29 | 30 | 31 => {
                regs.x[30] = strip_pac(regs.x[30]);
                *regs.pc = regs.pc.wrapping_add(4);
                return EmuResult::Handled(EmuClass::Pac);
            }
            // autia1716, autib1716: strip PAC bits from x17
            12 | 14 => {
                regs.x[17] = strip_pac(regs.x[17]);
                *regs.pc = regs.pc.wrapping_add(4);
                return EmuResult::Handled(EmuClass::Pac);
            }
            _ => return EmuResult::Unhandled,
        }
    }

    // 2. Data-processing (1 source) PAC instructions: 0xdac1_0000
    //    opcode 0..=7:  pacia, pacib, pacda, pacdb, autia, autib, autda, autdb
    //    opcode 8..=17: paciza, pacizb, pacdza, pacdzb, autiza, autizb, autdza, autdzb, xpaci, xpacd (Rn == 31)
    if insn & 0xffff_0000 == 0xdac1_0000 {
        let opcode = (insn >> 10) & 0x3f;
        let rn = (insn >> 5) & 31;
        let rd = insn & 31;
        if opcode <= 17 && (opcode < 8 || rn == 31) {
            let stripped = strip_pac(regs.get_zr(rd));
            regs.set_zr(rd, stripped);
            *regs.pc = regs.pc.wrapping_add(4);
            return EmuResult::Handled(EmuClass::Pac);
        }
        return EmuResult::Unhandled;
    }

    // 3. PACGA Xd, Xn, Xm: 10011010 110 Rm 001100 Rn Rd -> Xd = 0
    if insn & 0xffe0_fc00 == 0x9ac0_3000 {
        let rd = insn & 31;
        regs.set_zr(rd, 0);
        *regs.pc = regs.pc.wrapping_add(4);
        return EmuResult::Handled(EmuClass::Pac);
    }

    // 4. Authenticated branches & returns:
    //    retaa (0xd65f_0bff), retab (0xd65f_0fff)
    //    braaz (0xd61f_081f), brabz (0xd61f_0c1f), blraaz (0xd63f_081f), blrabz (0xd63f_0c1f)
    //    braa  (0xd71f_0800), brab  (0xd71f_0c00), blraa  (0xd73f_0800), blrab  (0xd73f_0c00)
    if insn == 0xd65f_0bff || insn == 0xd65f_0fff {
        *regs.pc = strip_pac(regs.x[30]);
        return EmuResult::Handled(EmuClass::Pac);
    }
    if insn & 0xffff_f81f == 0xd61f_081f || insn & 0xffff_f800 == 0xd71f_0800 {
        let rn = (insn >> 5) & 31;
        *regs.pc = strip_pac(regs.get_zr(rn));
        return EmuResult::Handled(EmuClass::Pac);
    }
    if insn & 0xffff_f81f == 0xd63f_081f || insn & 0xffff_f800 == 0xd73f_0800 {
        let rn = (insn >> 5) & 31;
        let target = strip_pac(regs.get_zr(rn));
        regs.x[30] = regs.pc.wrapping_add(4);
        *regs.pc = target;
        return EmuResult::Handled(EmuClass::Pac);
    }

    // 5. Authenticated loads: LDRAA / LDRAB Xt, [Xn, #simm]!
    //    11111000 M S 1 imm9 W 1 Rn Rt  (mask 0xff20_0400 == 0xf820_0400)
    if insn & 0xff20_0400 == 0xf820_0400 {
        let s = (insn >> 22) & 1;
        let imm9 = (insn >> 12) & 0x1ff;
        let raw10 = (s << 9) | imm9;
        let simm10 = ((raw10 as i32) << 22) >> 22;
        let offset = (simm10 as i64) * 8;
        let writeback = (insn & (1 << 11)) != 0;
        let rn = (insn >> 5) & 31;
        let rt = insn & 31;
        let base = strip_pac(regs.get_sp(rn));
        let eff_va = base.wrapping_add(offset as u64);
        let addr = match prepare_addr(eff_va, 8, false, false, mode) {
            Ok(a) => a,
            Err(f) => return EmuResult::Fault(f),
        };
        let val = match mem.read_u64(addr) {
            Ok(v) => v,
            Err(mut f) => {
                f.va = eff_va;
                f.write = false;
                return EmuResult::Fault(f);
            }
        };
        if writeback {
            regs.set_sp(rn, eff_va);
        }
        regs.set_zr(rt, val);
        *regs.pc = regs.pc.wrapping_add(4);
        return EmuResult::Handled(EmuClass::Pac);
    }

    // 6. ARMv8.1 LSE Compare-and-Swap: CASB / CASH / CAS (and A/L/AL variants)
    //    size 001000 1 L 1 Rs o0 11111 Rn Rt  (mask 0x3fa0_7c00 == 0x08a0_7c00)
    if insn & 0x3fa0_7c00 == 0x08a0_7c00 {
        let size = (insn >> 30) & 3;
        let rs = (insn >> 16) & 31;
        let rn = (insn >> 5) & 31;
        let rt = insn & 31;
        let va = regs.get_sp(rn);
        let bytes = 1u64 << size;
        let addr = match prepare_addr(va, bytes, true, true, mode) {
            Ok(a) => a,
            Err(f) => return EmuResult::Fault(f),
        };
        let cmp = regs.get_zr(rs);
        let new = regs.get_zr(rt);
        let old = match size {
            0 => mem.cas_u8(addr, cmp as u8, new as u8).map(u64::from),
            1 => mem.cas_u16(addr, cmp as u16, new as u16).map(u64::from),
            2 => mem.cas_u32(addr, cmp as u32, new as u32).map(u64::from),
            _ => mem.cas_u64(addr, cmp, new),
        };
        let old = match old {
            Ok(v) => v,
            Err(mut f) => {
                f.va = va;
                f.write = true;
                return EmuResult::Fault(f);
            }
        };
        regs.set_zr(rs, old);
        *regs.pc = regs.pc.wrapping_add(4);
        return EmuResult::Handled(EmuClass::Lse);
    }

    // 7. ARMv8.1 LSE Compare-and-Swap Pair: CASP / CASPA / CASPL / CASPAL
    //    0 sz 001000 0 L 1 Rs o0 11111 Rn Rt  (mask 0xbfa0_7c00 == 0x0820_7c00; Rs and Rt even)
    if insn & 0xbfa0_7c00 == 0x0820_7c00 {
        let is_64 = (insn & (1 << 30)) != 0;
        let rs = (insn >> 16) & 31;
        let rn = (insn >> 5) & 31;
        let rt = insn & 31;
        if (rs & 1) != 0 || (rt & 1) != 0 {
            return EmuResult::Unhandled;
        }
        let va = regs.get_sp(rn);
        let bytes = if is_64 { 16u64 } else { 8u64 };
        let addr = match prepare_addr(va, bytes, true, true, mode) {
            Ok(a) => a,
            Err(f) => return EmuResult::Fault(f),
        };
        if !is_64 {
            let cmp = u64::from(regs.get_zr(rs) as u32) | (u64::from(regs.get_zr(rs + 1) as u32) << 32);
            let new = u64::from(regs.get_zr(rt) as u32) | (u64::from(regs.get_zr(rt + 1) as u32) << 32);
            let old = match mem.cas_u64(addr, cmp, new) {
                Ok(v) => v,
                Err(mut f) => {
                    f.va = va;
                    f.write = true;
                    return EmuResult::Fault(f);
                }
            };
            regs.set_zr(rs, u64::from(old as u32));
            regs.set_zr(rs + 1, u64::from((old >> 32) as u32));
        } else {
            let cmp0 = regs.get_zr(rs);
            let cmp1 = regs.get_zr(rs + 1);
            let new0 = regs.get_zr(rt);
            let new1 = regs.get_zr(rt + 1);
            let (old0, old1) = match mem.cas_u128(addr, cmp0, cmp1, new0, new1) {
                Ok(v) => v,
                Err(mut f) => {
                    f.va = va;
                    f.write = true;
                    return EmuResult::Fault(f);
                }
            };
            regs.set_zr(rs, old0);
            regs.set_zr(rs + 1, old1);
        }
        *regs.pc = regs.pc.wrapping_add(4);
        return EmuResult::Handled(EmuClass::Lse);
    }

    // 8. ARMv8.3 RCpc Load-Acquire: LDAPR / LDAPRB / LDAPRH
    //    size 111000 1 0 1 11111 1 100 00 Rn Rt (opc == 4, o3 == 1, Rs == 31, (A, R) == (1, 0))
    if insn & 0x3fff_fc00 == 0x38bf_c000 {
        let size = (insn >> 30) & 3;
        let rn = (insn >> 5) & 31;
        let rt = insn & 31;
        let va = regs.get_sp(rn);
        let bytes = 1u64 << size;
        let addr = match prepare_addr(va, bytes, true, false, mode) {
            Ok(a) => a,
            Err(f) => return EmuResult::Fault(f),
        };
        let val = match size {
            0 => mem.read_u8(addr).map(u64::from),
            1 => mem.read_u16(addr).map(u64::from),
            2 => mem.read_u32(addr).map(u64::from),
            _ => mem.read_u64(addr),
        };
        let val = match val {
            Ok(v) => v,
            Err(mut f) => {
                f.va = va;
                f.write = false;
                return EmuResult::Fault(f);
            }
        };
        regs.set_zr(rt, val);
        *regs.pc = regs.pc.wrapping_add(4);
        return EmuResult::Handled(EmuClass::Rcpc);
    }

    // 9. ARMv8.1 LSE Atomic Memory Operations: LDADD/LDCLR/LDEOR/LDSET/LDSMAX/LDSMIN/LDUMAX/LDUMIN/SWP
    //    size 111000 A R 1 Rs o3 opc 00 Rn Rt  (mask 0x3f20_0c00 == 0x3820_0000)
    if insn & 0x3f20_0c00 == 0x3820_0000 {
        let op = match (insn >> 12) & 0xf {
            0 => AtomicAluOp::Add,
            1 => AtomicAluOp::Clr,
            2 => AtomicAluOp::Eor,
            3 => AtomicAluOp::Set,
            4 => AtomicAluOp::Smax,
            5 => AtomicAluOp::Smin,
            6 => AtomicAluOp::Umax,
            7 => AtomicAluOp::Umin,
            8 => AtomicAluOp::Swp,
            _ => return EmuResult::Unhandled,
        };
        let size = (insn >> 30) & 3;
        let rs = (insn >> 16) & 31;
        let rn = (insn >> 5) & 31;
        let rt = insn & 31;
        let va = regs.get_sp(rn);
        let bytes = 1u64 << size;
        let addr = match prepare_addr(va, bytes, true, true, mode) {
            Ok(a) => a,
            Err(f) => return EmuResult::Fault(f),
        };
        let arg = regs.get_zr(rs);
        let old = match size {
            0 => mem.rmw_u8(addr, |old| alu_u8(op, old, arg as u8)).map(u64::from),
            1 => mem.rmw_u16(addr, |old| alu_u16(op, old, arg as u16)).map(u64::from),
            2 => mem.rmw_u32(addr, |old| alu_u32(op, old, arg as u32)).map(u64::from),
            _ => mem.rmw_u64(addr, |old| alu_u64(op, old, arg)),
        };
        let old = match old {
            Ok(v) => v,
            Err(mut f) => {
                f.va = va;
                f.write = true;
                return EmuResult::Fault(f);
            }
        };
        regs.set_zr(rt, old);
        *regs.pc = regs.pc.wrapping_add(4);
        return EmuResult::Handled(EmuClass::Lse);
    }

    EmuResult::Unhandled
}

/// Emulates `insn` and updates the global atomic telemetry counters.
pub fn emulate_and_record(regs: &mut TrapRegs<'_>, mem: &mut impl MemoryOps, mode: AddrMode, insn: u32) -> EmuResult {
    let res = emulate_insn(regs, mem, mode, insn);
    match res {
        EmuResult::Handled(EmuClass::Pac) => {
            PAC_COUNT.fetch_add(1, Ordering::Relaxed);
        }
        EmuResult::Handled(EmuClass::Lse) => {
            LSE_COUNT.fetch_add(1, Ordering::Relaxed);
        }
        EmuResult::Handled(EmuClass::Rcpc) => {
            RCPC_COUNT.fetch_add(1, Ordering::Relaxed);
        }
        EmuResult::Handled(EmuClass::Fp16 | EmuClass::A13Ext) => {}
        EmuResult::Fault(_) => {
            FAULT_COUNT.fetch_add(1, Ordering::Relaxed);
        }
        EmuResult::Unhandled => {}
    }
    res
}

// ---- Concrete runtime MemoryOps backends (kernel RAM/KVA + remote user task process) -------------------------------

fn process_vm_read_exact(pid: i32, addr: u64, buf: &mut [u8]) -> Result<(), MemFault> {
    if pid <= 0 {
        return Err(MemFault { kind: MemFaultKind::Fault, va: addr, write: false });
    }
    let local = libc::iovec { iov_base: buf.as_mut_ptr() as *mut libc::c_void, iov_len: buf.len() };
    let remote = libc::iovec { iov_base: addr as usize as *mut libc::c_void, iov_len: buf.len() };
    // SAFETY: local is a valid writable slice of buf.len() bytes; the Linux kernel validates remote safely (EFAULT).
    let n = unsafe { libc::process_vm_readv(pid, &local, 1, &remote, 1, 0) };
    if n == buf.len() as isize {
        Ok(())
    } else {
        Err(MemFault { kind: MemFaultKind::Fault, va: addr, write: false })
    }
}

fn process_vm_write_exact(pid: i32, addr: u64, buf: &[u8]) -> Result<(), MemFault> {
    if pid <= 0 {
        return Err(MemFault { kind: MemFaultKind::Fault, va: addr, write: false });
    }
    let local = libc::iovec { iov_base: buf.as_ptr() as *mut libc::c_void, iov_len: buf.len() };
    let remote = libc::iovec { iov_base: addr as usize as *mut libc::c_void, iov_len: buf.len() };
    // SAFETY: local is a valid readable slice of buf.len() bytes; the Linux kernel validates remote safely (EFAULT).
    let n = unsafe { libc::process_vm_writev(pid, &local, 1, &remote, 1, 0) };
    if n == buf.len() as isize {
        Ok(())
    } else {
        Err(MemFault { kind: MemFaultKind::Fault, va: addr, write: false })
    }
}

/// Kernel-mode memory backend: uses direct hardware atomics (ARMv8.0 LL/SC via Rust `AtomicU*` / `ldaxp`+`stlxp`)
/// across BOTH the guest RAM window (`[ram_lo, ram_hi)`) AND XNU's KVA region (`[kva_lo, kva_hi)` where zones,
/// threads, `hwlock`, `lck_spin`, and `lck_mtx` live), rejects the `PROT_NONE` I/O aperture, and falls back to
/// crash-safe `process_vm_readv`/`process_vm_writev` outside guest RAM/KVA.
struct KernelMem {
    ram_lo: u64,
    ram_hi: u64,
    kva_lo: u64,
    kva_hi: u64,
    io_lo: u64,
    io_hi: u64,
    pid: i32,
}

impl KernelMem {
    fn current() -> Self {
        let m = crate::mem::state();
        let ram_lo = m.host as u64;
        let ram_hi = if ram_lo != 0 { ram_lo.saturating_add(m.size) } else { 0 };
        let kva_lo = m.kva;
        let kva_hi = if kva_lo != 0 { kva_lo.saturating_add(m.kva_size) } else { 0 };
        let io_lo = m.io_host as u64;
        let io_hi = if io_lo != 0 { io_lo.saturating_add(m.io_size) } else { 0 };
        // SAFETY: getpid has no preconditions.
        let pid = unsafe { libc::getpid() };
        Self { ram_lo, ram_hi, kva_lo, kva_hi, io_lo, io_hi, pid }
    }

    #[inline]
    fn in_ram(&self, addr: u64, len: u64) -> bool {
        self.ram_lo != 0 && addr >= self.ram_lo && addr.checked_add(len).is_some_and(|end| end <= self.ram_hi)
    }

    #[inline]
    fn in_kva(&self, addr: u64, len: u64) -> bool {
        self.kva_lo != 0 && addr >= self.kva_lo && addr.checked_add(len).is_some_and(|end| end <= self.kva_hi)
    }

    #[inline]
    fn in_direct(&self, addr: u64, len: u64) -> bool {
        self.in_ram(addr, len) || self.in_kva(addr, len)
    }

    #[inline]
    fn in_io(&self, addr: u64, len: u64) -> bool {
        self.io_lo != 0 && addr < self.io_hi && addr.checked_add(len).is_some_and(|end| end > self.io_lo)
    }
}

impl MemoryOps for KernelMem {
    fn read_u8(&mut self, addr: u64) -> Result<u8, MemFault> {
        if self.in_direct(addr, 1) {
            // SAFETY: address lies within the mapped guest RAM or KVA window.
            let a = unsafe { &*(addr as usize as *const std::sync::atomic::AtomicU8) };
            return Ok(a.load(Ordering::Acquire));
        }
        if self.in_io(addr, 1) {
            return Err(MemFault { kind: MemFaultKind::Fault, va: addr, write: false });
        }
        let mut b = [0u8; 1];
        process_vm_read_exact(self.pid, addr, &mut b)?;
        Ok(b[0])
    }

    fn read_u16(&mut self, addr: u64) -> Result<u16, MemFault> {
        if self.in_direct(addr, 2) {
            if addr & 1 == 0 {
                // SAFETY: aligned address within the mapped guest RAM or KVA window.
                let a = unsafe { &*(addr as usize as *const std::sync::atomic::AtomicU16) };
                return Ok(a.load(Ordering::Acquire));
            }
            // SAFETY: unaligned address within the mapped guest RAM or KVA window.
            return Ok(unsafe { (addr as usize as *const u16).read_unaligned() });
        }
        if self.in_io(addr, 2) {
            return Err(MemFault { kind: MemFaultKind::Fault, va: addr, write: false });
        }
        let mut b = [0u8; 2];
        process_vm_read_exact(self.pid, addr, &mut b)?;
        Ok(u16::from_ne_bytes(b))
    }

    fn read_u32(&mut self, addr: u64) -> Result<u32, MemFault> {
        if self.in_direct(addr, 4) {
            if addr & 3 == 0 {
                // SAFETY: aligned address within the mapped guest RAM or KVA window.
                let a = unsafe { &*(addr as usize as *const std::sync::atomic::AtomicU32) };
                return Ok(a.load(Ordering::Acquire));
            }
            // SAFETY: unaligned address within the mapped guest RAM or KVA window.
            return Ok(unsafe { (addr as usize as *const u32).read_unaligned() });
        }
        if self.in_io(addr, 4) {
            return Err(MemFault { kind: MemFaultKind::Fault, va: addr, write: false });
        }
        let mut b = [0u8; 4];
        process_vm_read_exact(self.pid, addr, &mut b)?;
        Ok(u32::from_ne_bytes(b))
    }

    fn read_u64(&mut self, addr: u64) -> Result<u64, MemFault> {
        if self.in_direct(addr, 8) {
            if addr & 7 == 0 {
                // SAFETY: aligned address within the mapped guest RAM or KVA window.
                let a = unsafe { &*(addr as usize as *const AtomicU64) };
                return Ok(a.load(Ordering::Acquire));
            }
            // SAFETY: unaligned address within the mapped guest RAM or KVA window.
            return Ok(unsafe { (addr as usize as *const u64).read_unaligned() });
        }
        if self.in_io(addr, 8) {
            return Err(MemFault { kind: MemFaultKind::Fault, va: addr, write: false });
        }
        let mut b = [0u8; 8];
        process_vm_read_exact(self.pid, addr, &mut b)?;
        Ok(u64::from_ne_bytes(b))
    }

    fn write_u8(&mut self, addr: u64, val: u8) -> Result<(), MemFault> {
        if self.in_direct(addr, 1) {
            // SAFETY: address lies within the mapped guest RAM or KVA window.
            let a = unsafe { &*(addr as usize as *const std::sync::atomic::AtomicU8) };
            a.store(val, Ordering::Release);
            return Ok(());
        }
        if self.in_io(addr, 1) {
            return Err(MemFault { kind: MemFaultKind::Fault, va: addr, write: false });
        }
        process_vm_write_exact(self.pid, addr, &[val])
    }

    fn write_u16(&mut self, addr: u64, val: u16) -> Result<(), MemFault> {
        if self.in_direct(addr, 2) && (addr & 1) == 0 {
            // SAFETY: aligned address within the mapped guest RAM or KVA window.
            let a = unsafe { &*(addr as usize as *const std::sync::atomic::AtomicU16) };
            a.store(val, Ordering::Release);
            return Ok(());
        }
        if self.in_io(addr, 2) {
            return Err(MemFault { kind: MemFaultKind::Fault, va: addr, write: false });
        }
        process_vm_write_exact(self.pid, addr, &val.to_ne_bytes())
    }

    fn write_u32(&mut self, addr: u64, val: u32) -> Result<(), MemFault> {
        if self.in_direct(addr, 4) && (addr & 3) == 0 {
            // SAFETY: aligned address within the mapped guest RAM or KVA window.
            let a = unsafe { &*(addr as usize as *const std::sync::atomic::AtomicU32) };
            a.store(val, Ordering::Release);
            return Ok(());
        }
        if self.in_io(addr, 4) {
            return Err(MemFault { kind: MemFaultKind::Fault, va: addr, write: false });
        }
        process_vm_write_exact(self.pid, addr, &val.to_ne_bytes())
    }

    fn write_u64(&mut self, addr: u64, val: u64) -> Result<(), MemFault> {
        if self.in_direct(addr, 8) && (addr & 7) == 0 {
            // SAFETY: aligned address within the mapped guest RAM or KVA window.
            let a = unsafe { &*(addr as usize as *const AtomicU64) };
            a.store(val, Ordering::Release);
            return Ok(());
        }
        if self.in_io(addr, 8) {
            return Err(MemFault { kind: MemFaultKind::Fault, va: addr, write: false });
        }
        process_vm_write_exact(self.pid, addr, &val.to_ne_bytes())
    }

    fn cas_u8(&mut self, addr: u64, expected: u8, new: u8) -> Result<u8, MemFault> {
        if self.in_direct(addr, 1) {
            // SAFETY: address lies within the mapped guest RAM or KVA window.
            let a = unsafe { &*(addr as usize as *const std::sync::atomic::AtomicU8) };
            return Ok(match a.compare_exchange(expected, new, Ordering::SeqCst, Ordering::Acquire) {
                Ok(v) | Err(v) => v,
            });
        }
        if self.in_io(addr, 1) {
            return Err(MemFault { kind: MemFaultKind::Fault, va: addr, write: false });
        }
        let old = self.read_u8(addr)?;
        if old == expected {
            self.write_u8(addr, new)?;
        }
        Ok(old)
    }

    fn cas_u16(&mut self, addr: u64, expected: u16, new: u16) -> Result<u16, MemFault> {
        if self.in_direct(addr, 2) && (addr & 1) == 0 {
            // SAFETY: aligned address within the mapped guest RAM or KVA window.
            let a = unsafe { &*(addr as usize as *const std::sync::atomic::AtomicU16) };
            return Ok(match a.compare_exchange(expected, new, Ordering::SeqCst, Ordering::Acquire) {
                Ok(v) | Err(v) => v,
            });
        }
        if self.in_io(addr, 2) {
            return Err(MemFault { kind: MemFaultKind::Fault, va: addr, write: false });
        }
        let old = self.read_u16(addr)?;
        if old == expected {
            self.write_u16(addr, new)?;
        }
        Ok(old)
    }

    fn cas_u32(&mut self, addr: u64, expected: u32, new: u32) -> Result<u32, MemFault> {
        if self.in_direct(addr, 4) && (addr & 3) == 0 {
            // SAFETY: aligned address within the mapped guest RAM or KVA window.
            let a = unsafe { &*(addr as usize as *const std::sync::atomic::AtomicU32) };
            return Ok(match a.compare_exchange(expected, new, Ordering::SeqCst, Ordering::Acquire) {
                Ok(v) | Err(v) => v,
            });
        }
        if self.in_io(addr, 4) {
            return Err(MemFault { kind: MemFaultKind::Fault, va: addr, write: false });
        }
        let old = self.read_u32(addr)?;
        if old == expected {
            self.write_u32(addr, new)?;
        }
        Ok(old)
    }

    fn cas_u64(&mut self, addr: u64, expected: u64, new: u64) -> Result<u64, MemFault> {
        if self.in_direct(addr, 8) && (addr & 7) == 0 {
            // SAFETY: aligned address within the mapped guest RAM or KVA window.
            let a = unsafe { &*(addr as usize as *const AtomicU64) };
            return Ok(match a.compare_exchange(expected, new, Ordering::SeqCst, Ordering::Acquire) {
                Ok(v) | Err(v) => v,
            });
        }
        if self.in_io(addr, 8) {
            return Err(MemFault { kind: MemFaultKind::Fault, va: addr, write: false });
        }
        let old = self.read_u64(addr)?;
        if old == expected {
            self.write_u64(addr, new)?;
        }
        Ok(old)
    }

    fn cas_u128(&mut self, addr: u64, exp0: u64, exp1: u64, new0: u64, new1: u64) -> Result<(u64, u64), MemFault> {
        if self.in_io(addr, 16) {
            return Err(MemFault { kind: MemFaultKind::Fault, va: addr, write: false });
        }
        #[cfg(target_arch = "aarch64")]
        if self.in_direct(addr, 16) && (addr & 15) == 0 {
            let mut old0: u64;
            let mut old1: u64;
            let mut status: u32;
            // SAFETY: 16-byte aligned address within the mapped guest RAM or KVA window; ARMv8.0 ldaxp/stlxp + dmb ish.
            unsafe {
                std::arch::asm!(
                    "1:",
                    "ldaxp {o0}, {o1}, [{ptr}]",
                    "cmp {o0}, {e0}",
                    "ccmp {o1}, {e1}, #0, eq",
                    "b.ne 2f",
                    "stlxp {st:w}, {n0}, {n1}, [{ptr}]",
                    "cbnz {st:w}, 1b",
                    "dmb ish",
                    "b 3f",
                    "2:",
                    "clrex",
                    "3:",
                    ptr = in(reg) addr,
                    e0 = in(reg) exp0,
                    e1 = in(reg) exp1,
                    n0 = in(reg) new0,
                    n1 = in(reg) new1,
                    o0 = out(reg) old0,
                    o1 = out(reg) old1,
                    st = out(reg) status,
                    options(nostack),
                );
            }
            let _ = status;
            return Ok((old0, old1));
        }
        let old0 = self.read_u64(addr)?;
        let old1 = self.read_u64(addr + 8)?;
        if old0 == exp0 && old1 == exp1 {
            self.write_u64(addr, new0)?;
            self.write_u64(addr + 8, new1)?;
        }
        Ok((old0, old1))
    }
}

/// Striped locks serializing emulated userland LSE RMW/CAS operations across vCPU threads on the same address.
static USER_LSE_LOCKS: [std::sync::Mutex<()>; 64] = [const { std::sync::Mutex::new(()) }; 64];

#[inline]
fn user_lse_lock(pid: i32, addr: u64) -> std::sync::MutexGuard<'static, ()> {
    let idx = (((pid as u64).wrapping_mul(0x9e37_79b9)) ^ (addr >> 3)) as usize & 63;
    USER_LSE_LOCKS[idx].lock().unwrap_or_else(|e| e.into_inner())
}

/// User-mode iOS task memory backend using `process_vm_readv`/`process_vm_writev` (same idiom as `task.rs`).
struct UserMem {
    pid: i32,
}

impl MemoryOps for UserMem {
    fn read_u8(&mut self, addr: u64) -> Result<u8, MemFault> {
        let mut b = [0u8; 1];
        process_vm_read_exact(self.pid, addr, &mut b)?;
        Ok(b[0])
    }

    fn read_u16(&mut self, addr: u64) -> Result<u16, MemFault> {
        let mut b = [0u8; 2];
        process_vm_read_exact(self.pid, addr, &mut b)?;
        Ok(u16::from_ne_bytes(b))
    }

    fn read_u32(&mut self, addr: u64) -> Result<u32, MemFault> {
        let mut b = [0u8; 4];
        process_vm_read_exact(self.pid, addr, &mut b)?;
        Ok(u32::from_ne_bytes(b))
    }

    fn read_u64(&mut self, addr: u64) -> Result<u64, MemFault> {
        let mut b = [0u8; 8];
        process_vm_read_exact(self.pid, addr, &mut b)?;
        Ok(u64::from_ne_bytes(b))
    }

    fn write_u8(&mut self, addr: u64, val: u8) -> Result<(), MemFault> {
        process_vm_write_exact(self.pid, addr, &[val])
    }

    fn write_u16(&mut self, addr: u64, val: u16) -> Result<(), MemFault> {
        process_vm_write_exact(self.pid, addr, &val.to_ne_bytes())
    }

    fn write_u32(&mut self, addr: u64, val: u32) -> Result<(), MemFault> {
        process_vm_write_exact(self.pid, addr, &val.to_ne_bytes())
    }

    fn write_u64(&mut self, addr: u64, val: u64) -> Result<(), MemFault> {
        process_vm_write_exact(self.pid, addr, &val.to_ne_bytes())
    }

    fn cas_u8(&mut self, addr: u64, expected: u8, new: u8) -> Result<u8, MemFault> {
        let _g = user_lse_lock(self.pid, addr);
        let old = self.read_u8(addr)?;
        if old == expected {
            self.write_u8(addr, new)?;
        }
        Ok(old)
    }

    fn cas_u16(&mut self, addr: u64, expected: u16, new: u16) -> Result<u16, MemFault> {
        let _g = user_lse_lock(self.pid, addr);
        let old = self.read_u16(addr)?;
        if old == expected {
            self.write_u16(addr, new)?;
        }
        Ok(old)
    }

    fn cas_u32(&mut self, addr: u64, expected: u32, new: u32) -> Result<u32, MemFault> {
        let _g = user_lse_lock(self.pid, addr);
        let old = self.read_u32(addr)?;
        if old == expected {
            self.write_u32(addr, new)?;
        }
        Ok(old)
    }

    fn cas_u64(&mut self, addr: u64, expected: u64, new: u64) -> Result<u64, MemFault> {
        let _g = user_lse_lock(self.pid, addr);
        let old = self.read_u64(addr)?;
        if old == expected {
            self.write_u64(addr, new)?;
        }
        Ok(old)
    }

    fn cas_u128(&mut self, addr: u64, exp0: u64, exp1: u64, new0: u64, new1: u64) -> Result<(u64, u64), MemFault> {
        let _g = user_lse_lock(self.pid, addr);
        let old0 = self.read_u64(addr)?;
        let old1 = self.read_u64(addr + 8)?;
        if old0 == exp0 && old1 == exp1 {
            self.write_u64(addr, new0)?;
            self.write_u64(addr + 8, new1)?;
        }
        Ok((old0, old1))
    }

    fn rmw_u8(&mut self, addr: u64, op: impl Fn(u8) -> u8) -> Result<u8, MemFault> {
        let _g = user_lse_lock(self.pid, addr);
        let old = self.read_u8(addr)?;
        self.write_u8(addr, op(old))?;
        Ok(old)
    }

    fn rmw_u16(&mut self, addr: u64, op: impl Fn(u16) -> u16) -> Result<u16, MemFault> {
        let _g = user_lse_lock(self.pid, addr);
        let old = self.read_u16(addr)?;
        self.write_u16(addr, op(old))?;
        Ok(old)
    }

    fn rmw_u32(&mut self, addr: u64, op: impl Fn(u32) -> u32) -> Result<u32, MemFault> {
        let _g = user_lse_lock(self.pid, addr);
        let old = self.read_u32(addr)?;
        self.write_u32(addr, op(old))?;
        Ok(old)
    }

    fn rmw_u64(&mut self, addr: u64, op: impl Fn(u64) -> u64) -> Result<u64, MemFault> {
        let _g = user_lse_lock(self.pid, addr);
        let old = self.read_u64(addr)?;
        self.write_u64(addr, op(old))?;
        Ok(old)
    }
}

/// Reserves an adjacent RWX stub pool below guest RAM (`fd_phys - 4 MiB`) so kernel ARMv8.1 LSE atomics
/// (`CAS`, `CASP`, `LDADD`/`LDCLR`/`LDEOR`/`LDSET`/`LDSMAX`/`LDSMIN`/`LDUMAX`/`LDUMIN`, `SWP`) can be
/// dynamically patched on first trap to `B stub` -> ARMv8.0 LL/SC loop -> `B site+4`, eliminating millions
/// of kernel `SIGILL` traps per boot. Only called when [`is_active`] is true.
pub fn init_kernel_stub_pool(ram_fd_phys: u64) -> Option<(u64, u64)> {
    if ram_fd_phys < KERNEL_STUB_POOL_SIZE + 0x100_0000 {
        return None;
    }
    let mut want = ram_fd_phys - KERNEL_STUB_POOL_SIZE;
    let floor = ram_fd_phys.saturating_sub(64 * 1024 * 1024);
    while want >= floor {
        // SAFETY: private anonymous RWX reservation outside guest RAM with MAP_FIXED_NOREPLACE.
        let p = unsafe {
            libc::mmap(
                want as usize as *mut libc::c_void,
                KERNEL_STUB_POOL_SIZE as usize,
                libc::PROT_READ | libc::PROT_WRITE | libc::PROT_EXEC,
                libc::MAP_PRIVATE | libc::MAP_ANONYMOUS | crate::mem::MAP_FIXED_NOREPLACE,
                -1,
                0,
            )
        };
        if p != libc::MAP_FAILED && p as u64 == want {
            let end = want + KERNEL_STUB_POOL_SIZE;
            STUB_POOL_BASE.store(want, Ordering::Relaxed);
            STUB_POOL_CURSOR.store(want, Ordering::Relaxed);
            STUB_POOL_END.store(end, Ordering::Release);
            return Some((want, end));
        }
        if p != libc::MAP_FAILED {
            // SAFETY: unmapping a wrong-address mapping returned by an older kernel ignoring MAP_FIXED_NOREPLACE.
            unsafe { libc::munmap(p, KERNEL_STUB_POOL_SIZE as usize) };
        }
        want = want.saturating_sub(KERNEL_STUB_POOL_SIZE);
    }
    None
}

/// Returns `(one_word_patches, lse_stub_patches)` applied to guest kernel code so far.
pub fn kernel_patch_counts() -> (u64, u64) {
    (PATCHED_ONE_WORD.load(Ordering::Relaxed), PATCHED_LSE_STUBS.load(Ordering::Relaxed))
}

#[inline]
fn flush_icache_range(start: u64, len: usize) {
    #[cfg(target_arch = "aarch64")]
    // SAFETY: Architectural cache maintenance for self-modifying code over mapped RWX memory.
    unsafe {
        let mut a = start & !63u64;
        let end = start.wrapping_add(len as u64);
        while a < end {
            std::arch::asm!("dc cvau, {addr}", addr = in(reg) a, options(nostack, preserves_flags));
            a = a.wrapping_add(64);
        }
        std::arch::asm!("dsb ish", options(nostack, preserves_flags));
        let mut a = start & !63u64;
        while a < end {
            std::arch::asm!("ic ivau, {addr}", addr = in(reg) a, options(nostack, preserves_flags));
            a = a.wrapping_add(64);
        }
        std::arch::asm!("dsb ish", "isb", options(nostack, preserves_flags));
    }
    #[cfg(not(target_arch = "aarch64"))]
    let _ = (start, len);
}

// ---- ARMv8.0 LL/SC stub emitter for kernel ARMv8.1 LSE atomics (adapted from Switch a64x_rewrite.c) ----------------

const A64_CLREX: u32 = 0xd503_305f;
const A64_DMB_ISH: u32 = 0xd503_3bbf;
const A64_LOG_BIC: u32 = 0x0a20_0000;
const A64_LOG_ORR: u32 = 0x2a00_0000;
const A64_LOG_EOR: u32 = 0x4a00_0000;
const A64_COND_GT: u32 = 0xc;
const A64_COND_LT: u32 = 0xb;
const A64_COND_HI: u32 = 0x8;
const A64_COND_LO: u32 = 0x3;
/// Preserve Darwin's 128-byte leaf red zone below SP before spilling scratch registers.
const STUB_REDZONE: u32 = 128;

#[inline]
fn enc_b_checked(from: u64, to: u64) -> Option<u32> {
    if (from & 3) != 0 || (to & 3) != 0 {
        return None;
    }
    let delta = (to as i64).checked_sub(from as i64)?;
    if !(-(1i64 << 27)..(1i64 << 27)).contains(&delta) {
        return None;
    }
    Some(0x1400_0000u32 | (((delta >> 2) as u32) & 0x03ff_ffff))
}

#[inline]
const fn enc_cbnz(x: bool, rt: u32, delta_bytes: i64) -> u32 {
    (if x { 0xb500_0000u32 } else { 0x3500_0000u32 }) | ((((delta_bytes >> 2) as u32) & 0x7_ffff) << 5) | rt
}

#[inline]
const fn enc_mov_reg(x: bool, rd: u32, rm: u32) -> u32 {
    (if x { 0xaa00_03e0u32 } else { 0x2a00_03e0u32 }) | (rm << 16) | rd
}

#[inline]
const fn enc_addi(x: bool, rd: u32, rn: u32, imm12: u32) -> u32 {
    (if x { 0x9100_0000u32 } else { 0x1100_0000u32 }) | (imm12 << 10) | (rn << 5) | rd
}

#[inline]
const fn enc_log_reg(x: bool, opc_n: u32, rd: u32, rn: u32, rm: u32) -> u32 {
    (if x { 0x8000_0000u32 } else { 0 }) | opc_n | (rm << 16) | (rn << 5) | rd
}

#[inline]
const fn enc_add_reg(x: bool, rd: u32, rn: u32, rm: u32) -> u32 {
    (if x { 0x8b00_0000u32 } else { 0x0b00_0000u32 }) | (rm << 16) | (rn << 5) | rd
}

#[inline]
const fn enc_cmp_reg(x: bool, rn: u32, rm: u32) -> u32 {
    (if x { 0xeb00_001fu32 } else { 0x6b00_001fu32 }) | (rm << 16) | (rn << 5)
}

#[inline]
const fn enc_csel(x: bool, rd: u32, rn: u32, rm: u32, cond: u32) -> u32 {
    (if x { 0x9a80_0000u32 } else { 0x1a80_0000u32 }) | (rm << 16) | (cond << 12) | (rn << 5) | rd
}

#[inline]
const fn enc_sxt(size: u32, rd: u32, rn: u32) -> u32 {
    0x1300_0000u32 | ((if size != 0 { 15u32 } else { 7u32 }) << 10) | (rn << 5) | rd
}

#[inline]
const fn enc_uxt(size: u32, rd: u32, rn: u32) -> u32 {
    0x5300_0000u32 | ((if size != 0 { 15u32 } else { 7u32 }) << 10) | (rn << 5) | rd
}

#[inline]
const fn enc_and_mask(size: u32, rd: u32, rn: u32) -> u32 {
    0x1200_0000u32 | ((if size != 0 { 15u32 } else { 7u32 }) << 10) | (rn << 5) | rd
}

#[inline]
const fn enc_ldxr(size: u32, acq: bool, rt: u32, rn: u32) -> u32 {
    (size << 30) | 0x085f_7c00u32 | (if acq { 1u32 << 15 } else { 0 }) | (rn << 5) | rt
}

#[inline]
const fn enc_stxr(size: u32, rel: bool, rs: u32, rt: u32, rn: u32) -> u32 {
    (size << 30) | 0x0800_7c00u32 | (if rel { 1u32 << 15 } else { 0 }) | (rs << 16) | (rn << 5) | rt
}

#[inline]
const fn enc_ldxp(x: bool, acq: bool, rt: u32, rt2: u32, rn: u32) -> u32 {
    (if x { 0xc87f_0000u32 } else { 0x887f_0000u32 })
        | (if acq { 1u32 << 15 } else { 0 })
        | (rt2 << 10)
        | (rn << 5)
        | rt
}

#[inline]
const fn enc_stxp(x: bool, rel: bool, rs: u32, rt: u32, rt2: u32, rn: u32) -> u32 {
    (if x { 0xc820_0000u32 } else { 0x8820_0000u32 })
        | (if rel { 1u32 << 15 } else { 0 })
        | (rs << 16)
        | (rt2 << 10)
        | (rn << 5)
        | rt
}

#[inline]
const fn enc_mrs_nzcv(rt: u32) -> u32 {
    0xd53b_4200u32 | rt
}

#[inline]
const fn enc_msr_nzcv(rt: u32) -> u32 {
    0xd51b_4200u32 | rt
}

#[inline]
const fn enc_stp_sp(t1: u32, t2: u32, off: u32) -> u32 {
    0xa900_0000u32 | (((off / 8) & 0x7f) << 15) | (t2 << 10) | (31u32 << 5) | t1
}

#[inline]
const fn enc_ldp_sp(t1: u32, t2: u32, off: u32) -> u32 {
    0xa940_0000u32 | (((off / 8) & 0x7f) << 15) | (t2 << 10) | (31u32 << 5) | t1
}

#[inline]
const fn enc_str_sp(t: u32, off: u32) -> u32 {
    0xf900_0000u32 | ((off / 8) << 10) | (31u32 << 5) | t
}

#[inline]
const fn enc_ldr_sp(t: u32, off: u32) -> u32 {
    0xf940_0000u32 | ((off / 8) << 10) | (31u32 << 5) | t
}

#[inline]
const fn reg_mask(r: u32) -> u32 {
    if r < 31 {
        1u32 << r
    } else {
        0
    }
}

fn pick_stub_regs(avoid: u32, need: usize, base_sp: bool) -> Option<([u32; 6], u32, u32)> {
    const PREF: [u32; 28] =
        [16, 17, 9, 10, 11, 12, 13, 14, 15, 8, 7, 6, 5, 4, 3, 2, 1, 0, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28];
    let mut sc = [0u32; 6];
    let mut k = 0usize;
    let mut used = avoid;
    let mut spill = 0u32;
    for &r in &PREF {
        if k >= need {
            break;
        }
        if (used & (1u32 << r)) == 0 {
            sc[k] = r;
            k += 1;
            used |= 1u32 << r;
            spill |= 1u32 << r;
        }
    }
    if k != need {
        return None;
    }
    let mut adr = 31u32;
    if base_sp && spill != 0 {
        let mut found = false;
        for &r in &PREF {
            if (used & (1u32 << r)) == 0 {
                adr = r;
                spill |= 1u32 << r;
                found = true;
                break;
            }
        }
        if !found {
            return None;
        }
    }
    Some((sc, adr, spill))
}

#[inline]
const fn stub_frame_bytes(spill_mask: u32) -> u32 {
    let n = spill_mask.count_ones();
    if n == 0 {
        0
    } else {
        STUB_REDZONE + ((n + 1) & !1) * 8
    }
}

struct StubBuf {
    words: [u32; 32],
    len: usize,
    pc0: u64,
    overflow: bool,
}

impl StubBuf {
    fn new(pc0: u64) -> Self {
        Self { words: [0; 32], len: 0, pc0, overflow: false }
    }

    #[inline]
    fn here(&self) -> u64 {
        self.pc0 + (self.len as u64) * 4
    }

    #[inline]
    fn push(&mut self, w: u32) {
        if self.len < self.words.len() {
            self.words[self.len] = w;
            self.len += 1;
        } else {
            self.overflow = true;
        }
    }

    fn emit_spill(&mut self, spill_mask: u32, save: bool) {
        let frame = stub_frame_bytes(spill_mask);
        if frame == 0 {
            return;
        }
        let mut regs = [0u32; 8];
        let mut n = 0usize;
        for r in 0..31u32 {
            if (spill_mask & (1u32 << r)) != 0 {
                regs[n] = r;
                n += 1;
            }
        }
        if save {
            if n >= 2 {
                let imm7 = ((-(frame as i32) / 8) as u32) & 0x7f;
                self.push(0xa980_0000u32 | (imm7 << 15) | (regs[1] << 10) | (31u32 << 5) | regs[0]);
            } else {
                let imm9 = (-(frame as i32) as u32) & 0x1ff;
                self.push(0xf800_0c00u32 | (imm9 << 12) | (31u32 << 5) | regs[0]);
            }
            let mut i = 2usize;
            while i < n {
                if i + 1 < n {
                    self.push(enc_stp_sp(regs[i], regs[i + 1], (i as u32) * 8));
                } else {
                    self.push(enc_str_sp(regs[i], (i as u32) * 8));
                }
                i += 2;
            }
        } else {
            let mut i = 2usize;
            while i < n {
                if i + 1 < n {
                    self.push(enc_ldp_sp(regs[i], regs[i + 1], (i as u32) * 8));
                } else {
                    self.push(enc_ldr_sp(regs[i], (i as u32) * 8));
                }
                i += 2;
            }
            if n >= 2 {
                let imm7 = ((frame / 8) & 0x7f) << 15;
                self.push(0xa8c0_0000u32 | imm7 | (regs[1] << 10) | (31u32 << 5) | regs[0]);
            } else {
                let imm9 = (frame & 0x1ff) << 12;
                self.push(0xf840_0400u32 | imm9 | (31u32 << 5) | regs[0]);
            }
        }
    }

    fn emit_base(&mut self, rn: u32, frame: u32, adr: u32) -> u32 {
        if rn != 31 || frame == 0 {
            return rn;
        }
        self.push(enc_addi(true, adr, 31, frame));
        adr
    }

    fn emit_ret(&mut self, ret_pc: u64) -> bool {
        let Some(b) = enc_b_checked(self.here(), ret_pc) else {
            return false;
        };
        self.push(b);
        true
    }
}

/// Emits a self-contained ARMv8.0 LL/SC trampoline stub at `stub_pc` returning to `ret_pc` for any ARMv8.1 LSE
/// atomic instruction (`CAS`, `CASP`, `LDADD`/`LDCLR`/`LDEOR`/`LDSET`/`LDSMAX`/`LDSMIN`/`LDUMAX`/`LDUMIN`, `SWP`).
/// Preserves all guest GPRs (`X0..X30`), `SP`, Darwin's 128-byte red zone, and `NZCV`, and appends `DMB ISH` after
/// successful store-exclusives on acquire+release (`*AL`) forms.
pub fn emit_lse_stub(insn: u32, stub_pc: u64, ret_pc: u64) -> Option<([u32; 32], usize)> {
    // 1. LSE CAS / CASB / CASH
    if insn & 0x3fa0_7c00 == 0x08a0_7c00 {
        let size = (insn >> 30) & 3;
        let x = size == 3;
        let acq = ((insn >> 22) & 1) != 0;
        let rel = ((insn >> 15) & 1) != 0;
        let rs = (insn >> 16) & 31;
        let rn = (insn >> 5) & 31;
        let rt = insn & 31;
        let avoid = reg_mask(rs) | reg_mask(rn) | reg_mask(rt) | reg_mask(18) | reg_mask(29) | reg_mask(30);
        let (sc, adr, spill) = pick_stub_regs(avoid, 2, rn == 31)?;
        let (old, tmp) = (sc[0], sc[1]);
        let frame = stub_frame_bytes(spill);
        let mut e = StubBuf::new(stub_pc);
        e.emit_spill(spill, true);
        let base = e.emit_base(rn, frame, adr);
        let loop_pc = e.here();
        e.push(enc_ldxr(size, acq, old, base));
        e.push(enc_log_reg(x, A64_LOG_EOR, tmp, old, rs));
        if size < 2 {
            e.push(enc_and_mask(size, tmp, tmp));
        }
        let fail_br = e.len;
        e.push(0);
        e.push(enc_stxr(size, rel, tmp, rt, base));
        e.push(enc_cbnz(false, tmp, (loop_pc as i64) - (e.here() as i64)));
        if acq && rel {
            e.push(A64_DMB_ISH);
        }
        if !x && rs != 31 {
            e.push(enc_mov_reg(false, rs, old));
        }
        e.emit_spill(spill, false);
        if !e.emit_ret(ret_pc) {
            return None;
        }
        let fail_pc = e.here();
        e.words[fail_br] = enc_cbnz(x, tmp, (fail_pc as i64) - ((stub_pc + (fail_br as u64) * 4) as i64));
        e.push(A64_CLREX);
        if rs != 31 {
            e.push(enc_mov_reg(x, rs, old));
        }
        e.emit_spill(spill, false);
        if !e.emit_ret(ret_pc) || e.overflow {
            return None;
        }
        return Some((e.words, e.len));
    }

    // 2. LSE CASP
    if insn & 0xbfa0_7c00 == 0x0820_7c00 {
        let x = ((insn >> 30) & 1) != 0;
        let acq = ((insn >> 22) & 1) != 0;
        let rel = ((insn >> 15) & 1) != 0;
        let rs = (insn >> 16) & 31;
        let rn = (insn >> 5) & 31;
        let rt = insn & 31;
        if (rs & 1) != 0 || (rt & 1) != 0 || rs >= 30 || rt >= 30 {
            return None;
        }
        let avoid = reg_mask(rs)
            | reg_mask(rs + 1)
            | reg_mask(rn)
            | reg_mask(rt)
            | reg_mask(rt + 1)
            | reg_mask(18)
            | reg_mask(29)
            | reg_mask(30);
        let (sc, adr, spill) = pick_stub_regs(avoid, 3, rn == 31)?;
        let (o1, o2, t1) = (sc[0], sc[1], sc[2]);
        let frame = stub_frame_bytes(spill);
        let mut e = StubBuf::new(stub_pc);
        e.emit_spill(spill, true);
        let base = e.emit_base(rn, frame, adr);
        let loop_pc = e.here();
        e.push(enc_ldxp(x, acq, o1, o2, base));
        e.push(enc_log_reg(x, A64_LOG_EOR, t1, o1, rs));
        let fail_br1 = e.len;
        e.push(0);
        e.push(enc_log_reg(x, A64_LOG_EOR, t1, o2, rs + 1));
        let fail_br2 = e.len;
        e.push(0);
        e.push(enc_stxp(x, rel, t1, rt, rt + 1, base));
        e.push(enc_cbnz(false, t1, (loop_pc as i64) - (e.here() as i64)));
        if acq && rel {
            e.push(A64_DMB_ISH);
        }
        if !x {
            e.push(enc_mov_reg(false, rs, o1));
            e.push(enc_mov_reg(false, rs + 1, o2));
        }
        e.emit_spill(spill, false);
        if !e.emit_ret(ret_pc) {
            return None;
        }
        let fail_pc = e.here();
        e.words[fail_br1] = enc_cbnz(x, t1, (fail_pc as i64) - ((stub_pc + (fail_br1 as u64) * 4) as i64));
        e.words[fail_br2] = enc_cbnz(x, t1, (fail_pc as i64) - ((stub_pc + (fail_br2 as u64) * 4) as i64));
        // Store back unchanged pair so the 128-bit load is guaranteed atomic (non-torn).
        e.push(enc_stxp(x, rel, t1, o1, o2, base));
        e.push(enc_cbnz(false, t1, (loop_pc as i64) - (e.here() as i64)));
        e.push(enc_mov_reg(x, rs, o1));
        e.push(enc_mov_reg(x, rs + 1, o2));
        e.emit_spill(spill, false);
        if !e.emit_ret(ret_pc) || e.overflow {
            return None;
        }
        return Some((e.words, e.len));
    }

    // 3. LSE LD<op> / ST<op> / SWP (exclude LDAPR which has op4 == 12)
    if insn & 0x3f20_0c00 == 0x3820_0000 {
        let op4 = (insn >> 12) & 0xf;
        if op4 > 8 {
            return None;
        }
        let swp = op4 == 8;
        let opc = op4 & 7;
        let size = (insn >> 30) & 3;
        let x = size == 3;
        let acq = ((insn >> 23) & 1) != 0;
        let rel = ((insn >> 22) & 1) != 0;
        let rs = (insn >> 16) & 31;
        let rn = (insn >> 5) & 31;
        let rt = insn & 31;
        let minmax = !swp && opc >= 4;
        let narrow_minmax = minmax && size < 2;
        let direct = rt != 31 && rt != rs && rt != rn;
        let reuse_old = rt == 31 && !narrow_minmax;
        let need = 1
            + usize::from(!swp)
            + usize::from(!(direct || reuse_old))
            + usize::from(minmax)
            + usize::from(narrow_minmax);
        let avoid = reg_mask(rs) | reg_mask(rn) | reg_mask(rt) | reg_mask(18) | reg_mask(29) | reg_mask(30);
        let (sc, adr, spill) = pick_stub_regs(avoid, need, rn == 31)?;
        let mut k = 0usize;
        let st = sc[k];
        k += 1;
        let nw = if swp {
            rs
        } else {
            let r = sc[k];
            k += 1;
            r
        };
        let old = if direct {
            rt
        } else if reuse_old {
            if swp {
                st
            } else {
                nw
            }
        } else {
            let r = sc[k];
            k += 1;
            r
        };
        let nz = if minmax {
            let r = sc[k];
            k += 1;
            r
        } else {
            0
        };
        let xs = if narrow_minmax { sc[k] } else { rs };
        let frame = stub_frame_bytes(spill);
        let mut e = StubBuf::new(stub_pc);
        e.emit_spill(spill, true);
        let base = e.emit_base(rn, frame, adr);
        if minmax {
            e.push(enc_mrs_nzcv(nz));
        }
        if narrow_minmax {
            let signed = opc == 4 || opc == 5;
            e.push(if signed { enc_sxt(size, xs, rs) } else { enc_uxt(size, xs, rs) });
        }
        let loop_pc = e.here();
        e.push(enc_ldxr(size, acq, old, base));
        if !swp {
            match opc {
                0 => e.push(enc_add_reg(x, nw, old, rs)),
                1 => e.push(enc_log_reg(x, A64_LOG_BIC, nw, old, rs)),
                2 => e.push(enc_log_reg(x, A64_LOG_EOR, nw, old, rs)),
                3 => e.push(enc_log_reg(x, A64_LOG_ORR, nw, old, rs)),
                _ => {
                    let cmpv = if size < 2 && (opc == 4 || opc == 5) {
                        e.push(enc_sxt(size, nw, old));
                        nw
                    } else {
                        old
                    };
                    e.push(enc_cmp_reg(x, cmpv, xs));
                    let cond = match opc {
                        4 => A64_COND_GT,
                        5 => A64_COND_LT,
                        6 => A64_COND_HI,
                        _ => A64_COND_LO,
                    };
                    e.push(enc_csel(x, nw, old, xs, cond));
                }
            }
        }
        e.push(enc_stxr(size, rel, st, nw, base));
        e.push(enc_cbnz(false, st, (loop_pc as i64) - (e.here() as i64)));
        if acq && rel {
            e.push(A64_DMB_ISH);
        }
        if minmax {
            e.push(enc_msr_nzcv(nz));
        }
        if !direct && rt != 31 {
            e.push(enc_mov_reg(x, rt, old));
        }
        e.emit_spill(spill, false);
        if !e.emit_ret(ret_pc) || e.overflow {
            return None;
        }
        return Some((e.words, e.len));
    }

    None
}

/// Returns `true` if `insn` at `pc` is already one of our valid ARMv8.0 patched replacements (either a `B` targeting
/// the kernel LSE stub pool or a 1-word ARMv8.0 instruction emitted by `non_pac_one_word`). Used to absorb the benign
/// SMP I-cache race where another vCPU traps on an instruction microseconds after a sibling vCPU patched it.
pub fn is_patched_v80_insn(pc: u64, insn: u32) -> bool {
    // Unconditional B targeting our kernel LSE stub pool
    if (insn & 0xfc00_0000) == 0x1400_0000 {
        let base = STUB_POOL_BASE.load(Ordering::Relaxed);
        let end = STUB_POOL_END.load(Ordering::Acquire);
        if base != 0 && end > base {
            let imm26 = (((insn & 0x03ff_ffff) as i32) << 6) >> 6;
            let target = pc.wrapping_add((imm26 as i64 * 4) as u64);
            if target >= base && target < end {
                return true;
            }
        }
    }
    // 1-word ARMv8.0 replacements produced by xh_core::insn::non_pac_one_word:
    // NOP, RET, BR/BLR, MOVZ Xd,#0, LDAR/LDARB/LDARH, STLR/STLRB/STLRH, DC CVAC, LDR/LDUR (64-bit)
    insn == 0xd503_201f
        || insn == 0xd65f_03c0
        || (insn & 0xffff_fc1f) == 0xd61f_0000
        || (insn & 0xffff_fc1f) == 0xd63f_0000
        || (insn & 0xffff_ffe0) == 0xd280_0000
        || (insn & 0x3fff_fc00) == 0x08df_fc00
        || (insn & 0x3fff_fc00) == 0x089f_fc00
        || (insn & 0xffff_ffe0) == 0xd50b_7a20
        || (insn & 0xffc0_0000) == 0xf940_0000
        || (insn & 0xffe0_0c00) == 0xf840_0000
        || (insn & 0xffe0_0c00) == 0xf840_0c00
}

/// Atomically replaces a 1-word ARMv8.1-v8.3 instruction at `pc` inside the RWX guest RAM window with its exact
/// ARMv8.0 equivalent (`xh_core::insn::non_pac_one_word`) and synchronizes the instruction cache so subsequent
/// executions of that kernel site run natively without trapping again.
fn patch_kernel_insn(mem: &KernelMem, pc: u64, expected: u32, replacement: u32) -> bool {
    if pc & 3 != 0 || !mem.in_ram(pc, 4) || is_kernel_patch_excluded(pc) {
        return false;
    }
    // SAFETY: `pc` is 4-byte aligned and verified inside the permanently mapped RWX guest RAM window.
    let slot = unsafe { &*(pc as usize as *const std::sync::atomic::AtomicU32) };
    if slot.compare_exchange(expected, replacement, Ordering::Release, Ordering::Relaxed).is_err() {
        return false;
    }
    flush_icache_range(pc, 4);
    PATCHED_ONE_WORD.fetch_add(1, Ordering::Relaxed);
    true
}

/// Allocates an ARMv8.0 LL/SC stub from the kernel stub pool and atomically patches the LSE instruction at `pc`
/// to `B stub`, flushing the stub's I-cache BEFORE publishing the branch so sibling vCPUs never see a half-written stub.
fn patch_kernel_lse_stub(mem: &KernelMem, pc: u64, expected: u32) -> bool {
    if pc & 3 != 0 || !mem.in_ram(pc, 4) || is_kernel_patch_excluded(pc) {
        return false;
    }
    let pool_end = STUB_POOL_END.load(Ordering::Acquire);
    if pool_end == 0 {
        return false;
    }
    let _guard = STUB_PATCH_LOCK.lock().unwrap_or_else(|e| e.into_inner());
    // SAFETY: `pc` is 4-byte aligned and verified inside the permanently mapped RWX guest RAM window.
    let slot = unsafe { &*(pc as usize as *const std::sync::atomic::AtomicU32) };
    if slot.load(Ordering::Acquire) != expected {
        return false;
    }
    let stub_pc = STUB_POOL_CURSOR.load(Ordering::Relaxed);
    let Some((words, n)) = emit_lse_stub(expected, stub_pc, pc.wrapping_add(4)) else {
        return false;
    };
    let bytes = (n as u64) * 4;
    if stub_pc.checked_add(bytes).is_none_or(|end| end > pool_end) {
        return false;
    }
    let Some(branch) = enc_b_checked(pc, stub_pc) else {
        return false;
    };
    // SAFETY: `[stub_pc, stub_pc + bytes)` lies inside the mapped RWX stub pool and is exclusively held under STUB_PATCH_LOCK.
    unsafe {
        std::ptr::copy_nonoverlapping(words.as_ptr(), stub_pc as usize as *mut u32, n);
    }
    flush_icache_range(stub_pc, bytes as usize);
    STUB_POOL_CURSOR.store(stub_pc + bytes, Ordering::Release);
    if slot.compare_exchange(expected, branch, Ordering::Release, Ordering::Relaxed).is_err() {
        return false;
    }
    flush_icache_range(pc, 4);
    PATCHED_LSE_STUBS.fetch_add(1, Ordering::Relaxed);
    true
}

/// Emulates a kernel-mode `SIGILL` instruction when `sysreg::emulate` did not handle it.
/// Returns `true` if handled (registers and PC updated); `false` on unhandled or memory fault.
/// When the instruction has a 1-for-1 ARMv8.0 replacement (PAC/RCpc/LOR/DPB/DIT) or is an ARMv8.1 LSE atomic,
/// patches it in-place inside guest RAM (via 1-word rewrite or `B stub` to the adjacent LL/SC stub pool) so the
/// site never traps again.
pub fn emulate_kernel(regs: &mut xh_core::regs::Regs, insn: u32) -> bool {
    let pc = regs.pc;
    let mut view = TrapRegs::from_kernel(regs);
    let mut mem = KernelMem::current();
    match emulate_and_record(&mut view, &mut mem, AddrMode::Kernel, insn) {
        EmuResult::Handled(class) => {
            if let Some(repl) = xh_core::insn::non_pac_one_word(insn) {
                patch_kernel_insn(&mem, pc, insn, repl);
            } else if class == EmuClass::Lse {
                patch_kernel_lse_stub(&mem, pc, insn);
            }
            true
        }
        EmuResult::Unhandled if mem.in_ram(pc, 4) && is_patched_v80_insn(pc, insn) => {
            // Benign SMP I-cache race: another vCPU patched `pc` to valid ARMv8.0 code while this vCPU was
            // entering SIGILL. Leave `regs.pc` at `pc` so rt_sigreturn executes the patched instruction natively.
            #[cfg(target_arch = "aarch64")]
            // SAFETY: `isb` only synchronizes this CPU's instruction stream; no memory, stack or flags are touched.
            unsafe {
                std::arch::asm!("isb", options(nostack, preserves_flags));
            }
            true
        }
        _ => false,
    }
}

/// Emulates a user-mode `XH_TRAP_ILLEGAL` instruction from iOS task `pid` (bounded below `va_limit`).
/// On [`EmuResult::Handled`], `state` has updated registers and PC; on fault or unhandled, `state` is untouched.
pub fn emulate_user(pid: i32, va_limit: u64, state: &mut xnuhost_abi::XhUserState, insn: u32) -> EmuResult {
    let pc = state.pc;
    let mode = AddrMode::User { va_limit };
    let mut mem = UserMem { pid };
    let res = {
        let mut view = TrapRegs::from_user(state);
        emulate_and_record(&mut view, &mut mem, mode, insn)
    };
    if res != EmuResult::Unhandled {
        return res;
    }
    match a13::emulate(state, &mut mem, mode, insn) {
        EmuResult::Handled(EmuClass::Fp16) => {
            FP16_COUNT.fetch_add(1, Ordering::Relaxed);
            EmuResult::Handled(EmuClass::Fp16)
        }
        EmuResult::Handled(EmuClass::A13Ext) => {
            A13_EXT_COUNT.fetch_add(1, Ordering::Relaxed);
            EmuResult::Handled(EmuClass::A13Ext)
        }
        EmuResult::Handled(other) => EmuResult::Handled(other),
        EmuResult::Fault(f) => {
            FAULT_COUNT.fetch_add(1, Ordering::Relaxed);
            EmuResult::Fault(f)
        }
        EmuResult::Unhandled => {
            note_unhandled(pid, pc, insn);
            EmuResult::Unhandled
        }
    }
}

/// Emulates any scalar or AdvSIMD `FEAT_FP16` word on `state` (without advancing `state.pc`), delegating to the
/// spec-exact pure-integer engine in [`a13::emulate_fp16`] (honouring `FPCR` rounding/DN/FZ16 and updating `FPSR`
/// exception flags). Returns `false` for any non-FP16 or unallocated encoding.
pub fn emulate_fp16(state: &mut xnuhost_abi::XhUserState, insn: u32) -> bool {
    a13::emulate_fp16(state, insn)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::collections::BTreeMap;

    /// Sparse byte-addressed mock memory with optional read-only ranges for fault testing.
    struct MockMem {
        pages: BTreeMap<u64, [u8; 4096]>,
        ro_pages: Vec<u64>,
    }

    impl MockMem {
        fn new() -> Self {
            Self { pages: BTreeMap::new(), ro_pages: Vec::new() }
        }

        fn map_page(&mut self, base: u64) {
            self.pages.entry(base & !0xfff).or_insert([0u8; 4096]);
        }

        fn map_ro_page(&mut self, base: u64) {
            let page = base & !0xfff;
            self.map_page(page);
            self.ro_pages.push(page);
        }

        fn put_bytes(&mut self, addr: u64, data: &[u8]) {
            for (i, &b) in data.iter().enumerate() {
                let a = addr + i as u64;
                let page = self.pages.entry(a & !0xfff).or_insert([0u8; 4096]);
                page[(a & 0xfff) as usize] = b;
            }
        }

        fn read_bytes(&self, addr: u64, out: &mut [u8]) -> Result<(), MemFault> {
            for (i, slot) in out.iter_mut().enumerate() {
                let a = addr + i as u64;
                let Some(page) = self.pages.get(&(a & !0xfff)) else {
                    return Err(MemFault { kind: MemFaultKind::Fault, va: addr, write: false });
                };
                *slot = page[(a & 0xfff) as usize];
            }
            Ok(())
        }

        fn write_bytes(&mut self, addr: u64, data: &[u8]) -> Result<(), MemFault> {
            for i in 0..data.len() {
                let p = (addr + i as u64) & !0xfff;
                if !self.pages.contains_key(&p) || self.ro_pages.contains(&p) {
                    return Err(MemFault { kind: MemFaultKind::Fault, va: addr, write: false });
                }
            }
            for (i, &b) in data.iter().enumerate() {
                let a = addr + i as u64;
                let page = self.pages.get_mut(&(a & !0xfff)).unwrap();
                page[(a & 0xfff) as usize] = b;
            }
            Ok(())
        }
    }

    impl MemoryOps for MockMem {
        fn read_u8(&mut self, addr: u64) -> Result<u8, MemFault> {
            let mut b = [0u8; 1];
            self.read_bytes(addr, &mut b)?;
            Ok(b[0])
        }
        fn read_u16(&mut self, addr: u64) -> Result<u16, MemFault> {
            let mut b = [0u8; 2];
            self.read_bytes(addr, &mut b)?;
            Ok(u16::from_le_bytes(b))
        }
        fn read_u32(&mut self, addr: u64) -> Result<u32, MemFault> {
            let mut b = [0u8; 4];
            self.read_bytes(addr, &mut b)?;
            Ok(u32::from_le_bytes(b))
        }
        fn read_u64(&mut self, addr: u64) -> Result<u64, MemFault> {
            let mut b = [0u8; 8];
            self.read_bytes(addr, &mut b)?;
            Ok(u64::from_le_bytes(b))
        }
        fn write_u8(&mut self, addr: u64, val: u8) -> Result<(), MemFault> {
            self.write_bytes(addr, &[val])
        }
        fn write_u16(&mut self, addr: u64, val: u16) -> Result<(), MemFault> {
            self.write_bytes(addr, &val.to_le_bytes())
        }
        fn write_u32(&mut self, addr: u64, val: u32) -> Result<(), MemFault> {
            self.write_bytes(addr, &val.to_le_bytes())
        }
        fn write_u64(&mut self, addr: u64, val: u64) -> Result<(), MemFault> {
            self.write_bytes(addr, &val.to_le_bytes())
        }
    }

    fn enc_cas(size: u32, acq: bool, rel: bool, rs: u32, rn: u32, rt: u32) -> u32 {
        (size << 30) | 0x08a0_7c00 | ((acq as u32) << 22) | (rs << 16) | ((rel as u32) << 15) | (rn << 5) | rt
    }

    fn enc_casp(is_64: bool, acq: bool, rel: bool, rs: u32, rn: u32, rt: u32) -> u32 {
        ((is_64 as u32) << 30) | 0x0820_7c00 | ((acq as u32) << 22) | (rs << 16) | ((rel as u32) << 15) | (rn << 5) | rt
    }

    fn enc_lse(size: u32, acq: bool, rel: bool, op4: u32, rs: u32, rn: u32, rt: u32) -> u32 {
        (size << 30)
            | 0x3820_0000
            | ((acq as u32) << 23)
            | ((rel as u32) << 22)
            | (rs << 16)
            | (op4 << 12)
            | (rn << 5)
            | rt
    }

    fn enc_ldapr(size: u32, rn: u32, rt: u32) -> u32 {
        (size << 30) | 0x38bf_c000 | (rn << 5) | rt
    }

    fn enc_ldra(key_b: bool, writeback: bool, simm10_words: i32, rn: u32, rt: u32) -> u32 {
        let raw = (simm10_words as u32) & 0x3ff;
        let s = (raw >> 9) & 1;
        let imm9 = raw & 0x1ff;
        0xf820_0400 | ((key_b as u32) << 23) | (s << 22) | (imm9 << 12) | ((writeback as u32) << 11) | (rn << 5) | rt
    }

    #[test]
    fn strip_pac_and_tbi0_canonical_va() {
        // User VA (bit 55 = 0): PAC bits in 63:48 cleared.
        assert_eq!(strip_pac(0x5a3f_0001_8040_1234), 0x0000_0001_8040_1234);
        assert_eq!(strip_pac(0x0000_7fff_1234_5678), 0x0000_7fff_1234_5678);
        // Kernel VA (bit 55 = 1): sign-extended to 0xffff_....
        assert_eq!(strip_pac(0x2a80_8000_1234_5678), 0xffff_8000_1234_5678);
        assert_eq!(strip_pac(0xffff_fe00_0700_4000), 0xffff_fe00_0700_4000);
        // TBI0 strips bits 63:56 only; bit 55 stays so upper-half VA remains invalid at EL0.
        assert_eq!(strip_tbi0(0xab00_0001_2345_6789), 0x0000_0001_2345_6789);
        assert_eq!(strip_tbi0(0xff80_0001_2345_6789), 0x0080_0001_2345_6789);
    }

    #[test]
    fn pac_hints_dp1_pacga_and_branches() {
        let mut mem = MockMem::new();
        let mode = AddrMode::User { va_limit: 0x7e_0000_0000 };

        // Hint-space PAC instructions
        let mut r = xh_core::regs::Regs { pc: 0x1000, ..Default::default() };
        r.x[30] = 0x5a3f_0001_0000_2000;
        r.x[17] = 0x7105_0001_0000_3000;
        for insn in [0xd503_233f, 0xd503_237f, 0xd503_231f, 0xd503_235f, 0xd503_211f, 0xd503_215f] {
            let before_pc = r.pc;
            assert_eq!(
                emulate_insn(&mut TrapRegs::from_kernel(&mut r), &mut mem, mode, insn),
                EmuResult::Handled(EmuClass::Pac)
            );
            assert_eq!(r.pc, before_pc + 4);
        }
        // autiasp / autibsp / autiaz / autibz / xpaclri strip x30; autia1716 / autib1716 strip x17
        for insn in [0xd503_20ff, 0xd503_239f, 0xd503_23bf, 0xd503_23df, 0xd503_23ff] {
            r.x[30] = 0x4211_0001_0000_2000;
            assert_eq!(
                emulate_insn(&mut TrapRegs::from_kernel(&mut r), &mut mem, mode, insn),
                EmuResult::Handled(EmuClass::Pac)
            );
            assert_eq!(r.x[30], 0x0000_0001_0000_2000);
        }
        for insn in [0xd503_219f, 0xd503_21df] {
            r.x[17] = 0x4211_0001_0000_3000;
            assert_eq!(
                emulate_insn(&mut TrapRegs::from_kernel(&mut r), &mut mem, mode, insn),
                EmuResult::Handled(EmuClass::Pac)
            );
            assert_eq!(r.x[17], 0x0000_0001_0000_3000);
        }
        // Regular NOP (hint #0) is NOT handled as PAC
        assert_eq!(emulate_insn(&mut TrapRegs::from_kernel(&mut r), &mut mem, mode, 0xd503_201f), EmuResult::Unhandled);

        // DP1 PAC: all 18 valid opcodes (pacia..xpacd)
        for opcode in 0..=17u32 {
            let rn = if opcode >= 8 { 31 } else { 5 };
            let insn = 0xdac1_0000 | (opcode << 10) | (rn << 5) | 3;
            r.x[3] = 0x7a21_0001_8000_0040;
            let pc0 = r.pc;
            assert_eq!(
                emulate_insn(&mut TrapRegs::from_kernel(&mut r), &mut mem, mode, insn),
                EmuResult::Handled(EmuClass::Pac)
            );
            assert_eq!(r.x[3], 0x0000_0001_8000_0040);
            assert_eq!(r.pc, pc0 + 4);
        }
        // Unallocated DP1 (opcode >= 8 with rn != 31, or opcode == 18)
        assert_eq!(
            emulate_insn(&mut TrapRegs::from_kernel(&mut r), &mut mem, mode, 0xdac1_0000 | (16 << 10) | (1 << 5) | 3),
            EmuResult::Unhandled
        );
        assert_eq!(
            emulate_insn(&mut TrapRegs::from_kernel(&mut r), &mut mem, mode, 0xdac1_0000 | (18 << 10) | (31 << 5) | 3),
            EmuResult::Unhandled
        );

        // PACGA x4, x5, x6 -> x4 = 0
        r.x[4] = 0xdead_beef;
        let pc0 = r.pc;
        let pacga = 0x9ac0_3000 | (6 << 16) | (5 << 5) | 4;
        assert_eq!(
            emulate_insn(&mut TrapRegs::from_kernel(&mut r), &mut mem, mode, pacga),
            EmuResult::Handled(EmuClass::Pac)
        );
        assert_eq!(r.x[4], 0);
        assert_eq!(r.pc, pc0 + 4);

        // RETAA / RETAB
        for ret in [0xd65f_0bff, 0xd65f_0fff] {
            r.pc = 0x2000;
            r.x[30] = 0x3b12_0001_8000_4444;
            assert_eq!(
                emulate_insn(&mut TrapRegs::from_kernel(&mut r), &mut mem, mode, ret),
                EmuResult::Handled(EmuClass::Pac)
            );
            assert_eq!(r.pc, 0x0000_0001_8000_4444);
        }
        // ERETAA / ERETAB stay unhandled
        assert_eq!(emulate_insn(&mut TrapRegs::from_kernel(&mut r), &mut mem, mode, 0xd69f_0bff), EmuResult::Unhandled);
        assert_eq!(emulate_insn(&mut TrapRegs::from_kernel(&mut r), &mut mem, mode, 0xd69f_0fff), EmuResult::Unhandled);

        // BRAAZ / BRABZ / BRAA / BRAB
        for insn in
            [0xd61f_081f | (9 << 5), 0xd61f_0c1f | (9 << 5), 0xd71f_0800 | (9 << 5) | 10, 0xd71f_0c00 | (9 << 5) | 10]
        {
            r.pc = 0x3000;
            r.x[9] = 0x197f_0001_9000_0080;
            assert_eq!(
                emulate_insn(&mut TrapRegs::from_kernel(&mut r), &mut mem, mode, insn),
                EmuResult::Handled(EmuClass::Pac)
            );
            assert_eq!(r.pc, 0x0000_0001_9000_0080);
        }

        // BLRAAZ / BLRABZ / BLRAA / BLRAB (including rn == 30 so target is read before x30 = pc + 4!)
        for insn in [
            0xd63f_081f | (30 << 5),
            0xd63f_0c1f | (30 << 5),
            0xd73f_0800 | (30 << 5) | 16,
            0xd73f_0c00 | (30 << 5) | 16,
        ] {
            r.pc = 0x4000;
            r.x[30] = 0x6c20_0001_a000_0100;
            assert_eq!(
                emulate_insn(&mut TrapRegs::from_kernel(&mut r), &mut mem, mode, insn),
                EmuResult::Handled(EmuClass::Pac)
            );
            assert_eq!(r.pc, 0x0000_0001_a000_0100);
            assert_eq!(r.x[30], 0x4004);
        }
    }

    #[test]
    fn pac_ldraa_ldrab_offsets_writeback_and_fault() {
        let mut mem = MockMem::new();
        mem.map_page(0x1_0000_4000);
        mem.put_bytes(0x1_0000_4020, &0x1122_3344_5566_7788u64.to_le_bytes());
        mem.put_bytes(0x1_0000_4008, &0xaabb_ccdd_eeff_0011u64.to_le_bytes());
        let mode = AddrMode::User { va_limit: 0x7e_0000_0000 };

        // ldraa x2, [x1, #16]! (positive offset + writeback, signed base pointer)
        let mut r = xh_core::regs::Regs { pc: 0x5000, ..Default::default() };
        r.x[1] = 0x5a00_0001_0000_4010;
        let insn = enc_ldra(false, true, 2, 1, 2); // +2 * 8 = +16
        assert_eq!(
            emulate_insn(&mut TrapRegs::from_kernel(&mut r), &mut mem, mode, insn),
            EmuResult::Handled(EmuClass::Pac)
        );
        assert_eq!(r.x[2], 0x1122_3344_5566_7788);
        assert_eq!(r.x[1], 0x0000_0001_0000_4020);
        assert_eq!(r.pc, 0x5004);

        // ldrab x3, [x1, #-24] (negative offset, no writeback)
        r.x[1] = 0x7100_0001_0000_4020;
        let insn = enc_ldra(true, false, -3, 1, 3); // -3 * 8 = -24 -> 0x4008
        assert_eq!(
            emulate_insn(&mut TrapRegs::from_kernel(&mut r), &mut mem, mode, insn),
            EmuResult::Handled(EmuClass::Pac)
        );
        assert_eq!(r.x[3], 0xaabb_ccdd_eeff_0011);
        assert_eq!(r.x[1], 0x7100_0001_0000_4020); // unchanged
        assert_eq!(r.pc, 0x5008);

        // ldrab x4, [sp, #-8]! with SP base and writeback
        r.sp = 0x3300_0001_0000_4010;
        let insn = enc_ldra(true, true, -1, 31, 4);
        assert_eq!(
            emulate_insn(&mut TrapRegs::from_kernel(&mut r), &mut mem, mode, insn),
            EmuResult::Handled(EmuClass::Pac)
        );
        assert_eq!(r.x[4], 0xaabb_ccdd_eeff_0011);
        assert_eq!(r.sp, 0x0000_0001_0000_4008);

        // Unmapped fault on writeback LDRAA leaves base, dest, and PC completely untouched!
        let mut r = xh_core::regs::Regs { pc: 0x6000, ..Default::default() };
        r.x[1] = 0x5a00_0002_0000_0000;
        r.x[2] = 0xfeed_face;
        let insn = enc_ldra(false, true, 4, 1, 2);
        let res = emulate_insn(&mut TrapRegs::from_kernel(&mut r), &mut mem, mode, insn);
        assert_eq!(res, EmuResult::Fault(MemFault { kind: MemFaultKind::Fault, va: 0x2_0000_0020, write: false }));
        assert_eq!(r.x[1], 0x5a00_0002_0000_0000);
        assert_eq!(r.x[2], 0xfeed_face);
        assert_eq!(r.pc, 0x6000);
    }

    #[test]
    fn lse_cas_casp_swp_and_all_alu_ops_all_sizes() {
        let mut mem = MockMem::new();
        let base = 0x1_0000_8000u64;
        mem.map_page(base);
        let mode = AddrMode::User { va_limit: 0x7e_0000_0000 };

        // CAS across 8/16/32/64-bit: match updates memory, mismatch preserves memory and returns old in Rs
        for size in 0..=3u32 {
            let mask = if size == 3 { u64::MAX } else { (1u64 << (8 << size)) - 1 };
            let init = 0x1234_5678_9abc_def0u64 & mask;
            let want = 0xfedc_ba98_7654_3210u64 & mask;
            let addr = base + u64::from(size) * 16;
            mem.put_bytes(addr, &init.to_le_bytes()[..(1 << size)]);

            // Mismatch (with TBI0 top byte set on Rn!)
            let mut r = xh_core::regs::Regs { pc: 0x100, ..Default::default() };
            r.x[0] = (init ^ 1) | !mask; // upper bits ignored for sub-64
            r.x[1] = want;
            r.x[2] = 0xaa00_0000_0000_0000 | addr;
            let insn = enc_cas(size, true, true, 0, 2, 1);
            assert_eq!(
                emulate_insn(&mut TrapRegs::from_kernel(&mut r), &mut mem, mode, insn),
                EmuResult::Handled(EmuClass::Lse)
            );
            assert_eq!(r.x[0], init, "CAS mismatch returns zero-extended old (size {size})");
            assert_eq!(r.pc, 0x104);

            // Match (r.x[0] now holds `init`)
            assert_eq!(
                emulate_insn(&mut TrapRegs::from_kernel(&mut r), &mut mem, mode, insn),
                EmuResult::Handled(EmuClass::Lse)
            );
            assert_eq!(r.x[0], init);
            let stored = match size {
                0 => u64::from(mem.read_u8(addr).unwrap()),
                1 => u64::from(mem.read_u16(addr).unwrap()),
                2 => u64::from(mem.read_u32(addr).unwrap()),
                _ => mem.read_u64(addr).unwrap(),
            };
            assert_eq!(stored, want, "CAS match wrote new value (size {size})");
        }

        // CASP 32-bit pair and 64-bit pair
        mem.put_bytes(base + 0x100, &0x0000_0002_0000_0001u64.to_le_bytes());
        let mut r = xh_core::regs::Regs { pc: 0x200, ..Default::default() };
        (r.x[0], r.x[1], r.x[2], r.x[3], r.x[4]) = (1, 2, 10, 20, base + 0x100);
        assert_eq!(
            emulate_insn(&mut TrapRegs::from_kernel(&mut r), &mut mem, mode, enc_casp(false, true, true, 0, 4, 2)),
            EmuResult::Handled(EmuClass::Lse)
        );
        assert_eq!((r.x[0], r.x[1]), (1, 2));
        assert_eq!(mem.read_u64(base + 0x100).unwrap(), 0x0000_0014_0000_000a);

        mem.put_bytes(base + 0x120, &0x1111u64.to_le_bytes());
        mem.put_bytes(base + 0x128, &0x2222u64.to_le_bytes());
        (r.x[0], r.x[1], r.x[2], r.x[3], r.x[4]) = (0x1111, 0x2222, 0x3333, 0x4444, base + 0x120);
        assert_eq!(
            emulate_insn(&mut TrapRegs::from_kernel(&mut r), &mut mem, mode, enc_casp(true, false, false, 0, 4, 2)),
            EmuResult::Handled(EmuClass::Lse)
        );
        assert_eq!((mem.read_u64(base + 0x120).unwrap(), mem.read_u64(base + 0x128).unwrap()), (0x3333, 0x4444));
        // Odd Rs in CASP is unallocated
        assert_eq!(
            emulate_insn(&mut TrapRegs::from_kernel(&mut r), &mut mem, mode, enc_casp(true, false, false, 1, 4, 2)),
            EmuResult::Unhandled
        );

        // SWP + LDADD / LDCLR / LDEOR / LDSET / LDSMAX / LDSMIN / LDUMAX / LDUMIN across 8/16/32/64-bit
        // Including the exact LDUMIN edge case from laurel 2960 (mem < arg must keep mem, NOT always store arg!).
        let cases: &[(u32, u64, u64, u64, u64, u64, u64)] = &[
            // (op4, init, arg, exp8, exp16, exp32, exp64)
            (0, 0x0000_0000_0000_00fe, 5, 0x03, 0x0103, 0x0103, 0x0103), // LDADD
            (1, 0x00ff_00ff_00ff_00ff, 0x0f, 0xf0, 0x00f0, 0x00ff_00f0, 0x00ff_00ff_00ff_00f0), // LDCLR
            (2, 0x55aa_55aa_55aa_55aa, 0xff, 0x55, 0x5555, 0x55aa_5555, 0x55aa_55aa_55aa_5555), // LDEOR
            (3, 0x0000_0000_0000_0010, 0x05, 0x15, 0x0015, 0x0015, 0x0015), // LDSET
            // LDSMAX: init = -1 (0xff..ff), arg = 1 -> signed max is 1
            (4, u64::MAX, 1, 1, 1, 1, 1),
            // LDSMIN: init = -1 (0xff..ff), arg = 1 -> signed min is -1 (0xff / 0xffff / 0xffff_ffff / u64::MAX)
            (5, u64::MAX, 1, 0xff, 0xffff, 0xffff_ffff, u64::MAX),
            // LDUMAX: init = 2, arg = 0xff..ff -> unsigned max is 0xff..ff
            (6, 2, u64::MAX, 0xff, 0xffff, 0xffff_ffff, u64::MAX),
            // LDUMIN (laurel 2960 regression): init = 2 < arg = 10 -> MUST keep 2 (not store 10)!
            (7, 2, 10, 2, 2, 2, 2),
            // LDUMIN: init = 10 > arg = 2 -> stores 2
            (7, 10, 2, 2, 2, 2, 2),
            // SWP
            (8, 0x1122_3344_5566_7788, 0x99aa_bbcc_ddee_ff00, 0x00, 0xff00, 0xddee_ff00, 0x99aa_bbcc_ddee_ff00),
        ];
        for &(op4, init, arg, e8, e16, e32, e64) in cases {
            for (size, expected) in [(0u32, e8), (1, e16), (2, e32), (3, e64)] {
                let addr = base + 0x200;
                let bytes = 1usize << size;
                let mask = if size == 3 { u64::MAX } else { (1u64 << (8 << size)) - 1 };
                mem.put_bytes(addr, &init.to_le_bytes()[..bytes]);
                let mut r = xh_core::regs::Regs { pc: 0x300, ..Default::default() };
                r.x[1] = arg;
                r.x[2] = 0x5500_0000_0000_0000 | addr; // TBI0 tag in top byte
                r.x[3] = 0xdead_beef_dead_beef;
                let insn = enc_lse(size, true, true, op4, 1, 2, 3);
                assert_eq!(
                    emulate_insn(&mut TrapRegs::from_kernel(&mut r), &mut mem, mode, insn),
                    EmuResult::Handled(EmuClass::Lse),
                    "op4={op4} size={size}"
                );
                assert_eq!(r.x[3], init & mask, "old value returned zero-extended (op4={op4} size={size})");
                assert_eq!(r.pc, 0x304);
                let got = match size {
                    0 => u64::from(mem.read_u8(addr).unwrap()),
                    1 => u64::from(mem.read_u16(addr).unwrap()),
                    2 => u64::from(mem.read_u32(addr).unwrap()),
                    _ => mem.read_u64(addr).unwrap(),
                };
                assert_eq!(got, expected, "stored value (op4={op4} size={size})");
            }
        }

        // STADD (LDADD with Rt == 31) discards old value and updates memory
        mem.put_bytes(base + 0x300, &40u64.to_le_bytes());
        let mut r = xh_core::regs::Regs { pc: 0x400, ..Default::default() };
        r.x[1] = 2;
        r.sp = base + 0x300; // also test Rn == 31 (SP)!
        let stadd = enc_lse(3, false, true, 0, 1, 31, 31);
        assert_eq!(
            emulate_insn(&mut TrapRegs::from_kernel(&mut r), &mut mem, mode, stadd),
            EmuResult::Handled(EmuClass::Lse)
        );
        assert_eq!(mem.read_u64(base + 0x300).unwrap(), 42);
        assert_eq!(r.pc, 0x404);
    }

    #[test]
    fn rcpc_ldapr_valid_and_invalid_encodings() {
        let mut mem = MockMem::new();
        let base = 0x1_0000_9000u64;
        mem.map_page(base);
        mem.put_bytes(base, &0x0123_4567_89ab_cdefu64.to_le_bytes());
        let mode = AddrMode::User { va_limit: 0x7e_0000_0000 };

        for (size, expect) in [(0u32, 0xefu64), (1, 0xcdef), (2, 0x89ab_cdef), (3, 0x0123_4567_89ab_cdef)] {
            let mut r = xh_core::regs::Regs { pc: 0x700, ..Default::default() };
            r.x[1] = 0x9900_0000_0000_0000 | base; // TBI0 top byte ignored
            r.x[0] = u64::MAX;
            let insn = enc_ldapr(size, 1, 0);
            assert_eq!(
                emulate_insn(&mut TrapRegs::from_kernel(&mut r), &mut mem, mode, insn),
                EmuResult::Handled(EmuClass::Rcpc)
            );
            assert_eq!(r.x[0], expect);
            assert_eq!(r.pc, 0x704);
        }

        // Invalid (A, R) combinations (0,0), (0,1), (1,1) and Rs != 31 must stay Unhandled!
        let mut r = xh_core::regs::Regs { pc: 0x700, ..Default::default() };
        r.x[1] = base;
        for bad in [
            0xb83f_c020u32, // (A,R) = (0,0)
            0xb87f_c020,    // (A,R) = (0,1)
            0xb8ff_c020,    // (A,R) = (1,1)
            0xb8be_c020,    // Rs = 30 != 31
        ] {
            assert_eq!(
                emulate_insn(&mut TrapRegs::from_kernel(&mut r), &mut mem, mode, bad),
                EmuResult::Unhandled,
                "{bad:#x}"
            );
            assert_eq!(r.pc, 0x700);
        }
    }

    #[test]
    fn alignment_bounds_and_unmapped_faults_leave_state_untouched() {
        let mut mem = MockMem::new();
        let base = 0x1_0000_a000u64;
        mem.map_ro_page(base);
        let mode = AddrMode::User { va_limit: 0x7e_0000_0000 };

        // 1. Unaligned 64-bit LDADD: Align fault BEFORE memory access (even on unmapped address!)
        let mut r = xh_core::regs::Regs { pc: 0x800, ..Default::default() };
        r.x[1] = 1;
        r.x[2] = 0xab00_0000_dead_beef; // unaligned & unmapped, TBI0 tag set
        r.x[3] = 0x5555;
        let ldadd_x = enc_lse(3, false, false, 0, 1, 2, 3);
        assert_eq!(
            emulate_insn(&mut TrapRegs::from_kernel(&mut r), &mut mem, mode, ldadd_x),
            EmuResult::Fault(MemFault { kind: MemFaultKind::Align, va: 0xab00_0000_dead_beef, write: true })
        );
        assert_eq!((r.pc, r.x[3]), (0x800, 0x5555));

        // 2. Unaligned 32-bit LDAPR: Align fault
        r.x[2] = base + 2;
        assert_eq!(
            emulate_insn(&mut TrapRegs::from_kernel(&mut r), &mut mem, mode, enc_ldapr(2, 2, 3)),
            EmuResult::Fault(MemFault { kind: MemFaultKind::Align, va: base + 2, write: false })
        );
        assert_eq!((r.pc, r.x[3]), (0x800, 0x5555));

        // 3. Upper-half address (bit 55 set) in EL0: Fault (never reaches memory)
        r.x[2] = 0xffff_8000_0000_0000;
        assert_eq!(
            emulate_insn(&mut TrapRegs::from_kernel(&mut r), &mut mem, mode, enc_ldapr(3, 2, 3)),
            EmuResult::Fault(MemFault { kind: MemFaultKind::Fault, va: 0xffff_8000_0000_0000, write: false })
        );
        assert_eq!((r.pc, r.x[3]), (0x800, 0x5555));

        // 4. Address past va_limit (stub region) in EL0: Fault
        r.x[2] = 0x7e_0000_0000;
        assert_eq!(
            emulate_insn(&mut TrapRegs::from_kernel(&mut r), &mut mem, mode, enc_ldapr(3, 2, 3)),
            EmuResult::Fault(MemFault { kind: MemFaultKind::Fault, va: 0x7e_0000_0000, write: false })
        );

        // 5. Write to read-only page via LDADD: Fault, registers & PC untouched
        r.x[2] = base;
        assert_eq!(
            emulate_insn(&mut TrapRegs::from_kernel(&mut r), &mut mem, mode, ldadd_x),
            EmuResult::Fault(MemFault { kind: MemFaultKind::Fault, va: base, write: true })
        );
        assert_eq!((r.pc, r.x[3]), (0x800, 0x5555));

        // 6. Read of unmapped page via LDAPR: Fault, registers & PC untouched
        r.x[2] = base + 0x4000;
        assert_eq!(
            emulate_insn(&mut TrapRegs::from_kernel(&mut r), &mut mem, mode, enc_ldapr(3, 2, 3)),
            EmuResult::Fault(MemFault { kind: MemFaultKind::Fault, va: base + 0x4000, write: false })
        );
        assert_eq!((r.pc, r.x[3]), (0x800, 0x5555));
    }

    #[test]
    fn resolve_active_and_summary_formatting() {
        // S24 Ultra (has_hw_pac = true): Auto is OFF (zero overhead), On forces ON, Off is OFF.
        assert!(!resolve_active(NonPacEmu::Auto, true));
        assert!(!resolve_active(NonPacEmu::Off, true));
        assert!(resolve_active(NonPacEmu::On, true));
        // Non-PAC host (has_hw_pac = false): Auto is ON, On is ON, Off is OFF.
        assert!(resolve_active(NonPacEmu::Auto, false));
        assert!(!resolve_active(NonPacEmu::Off, false));
        assert!(resolve_active(NonPacEmu::On, false));

        assert_eq!(format_summary_for(Stats::default()), None);
        let s = Stats { pac: 12, lse: 34, rcpc: 5, faults: 1, ..Stats::ZERO };
        assert_eq!(
            format_summary_for(s).as_deref(),
            Some("non-pac-emu: emulated 51 traps (pac 12, lse 34, rcpc 5, faults 1)")
        );
        assert_eq!(format_delta(s, s, 60), None);
        let s2 = Stats { pac: 15, lse: 40, rcpc: 5, faults: 2, ..Stats::ZERO };
        assert_eq!(
            format_delta(s2, s, 60).as_deref(),
            Some("non-pac-emu: 60 s: +9 emulated (+3 pac, +6 lse, +0 rcpc, +1 faults; total 60)")
        );
        let s3 = Stats { unhandled: 2, header_pages: 7, ..s2 };
        assert_eq!(
            format_delta(s3, s2, 60).as_deref(),
            Some(
                "non-pac-emu: 60 s: +0 emulated (+0 pac, +0 lse, +0 rcpc, +0 faults; total 60), +2 not emulated (iOS got \
                 an undefined instruction), +7 Mach-O header pages kept as signed"
            )
        );
    }

    #[test]
    fn lse_stub_emitter_covers_cas_casp_ldop_swp_and_barriers() {
        let stub_pc = 0x1f_ffc0_0000u64;
        let site_pc = 0x20_03bd_8da8u64;
        let ret_pc = site_pc + 4;

        // 1. CASAL W8, W1, [X2] (acquire+release -> must contain DMB ISH and end with B ret_pc on both paths)
        let casal = enc_cas(2, true, true, 8, 2, 1);
        let (words, len) = emit_lse_stub(casal, stub_pc, ret_pc).expect("CASAL stub");
        assert!((12..=28).contains(&len), "unexpected CASAL stub len {len}");
        assert!(words[..len].contains(&A64_DMB_ISH), "CASAL must emit DMB ISH");
        assert!(words[..len].contains(&A64_CLREX), "CASAL fail path must emit CLREX");
        let last_b = enc_b_checked(stub_pc + ((len - 1) as u64) * 4, ret_pc).unwrap();
        assert_eq!(words[len - 1], last_b);

        // 2. CASP X4, X5, X4, X5, [X1] (0x48247c24, actual hot kernel instruction!)
        let casp = 0x4824_7c24u32;
        let (words, len) = emit_lse_stub(casp, stub_pc, ret_pc).expect("CASP stub");
        assert!((14..=28).contains(&len), "unexpected CASP stub len {len}");
        assert!(!words[..len].contains(&A64_DMB_ISH), "relaxed CASP must not emit DMB ISH");
        // Acquire+release CASPAL must emit DMB ISH
        let caspal = enc_casp(true, true, true, 4, 1, 6);
        let (words_al, len_al) = emit_lse_stub(caspal, stub_pc, ret_pc).expect("CASPAL stub");
        assert!(words_al[..len_al].contains(&A64_DMB_ISH), "CASPAL must emit DMB ISH");
        // Odd register pair is rejected
        assert!(emit_lse_stub(enc_casp(true, false, false, 3, 1, 4), stub_pc, ret_pc).is_none());

        // 3. All LD<op>/ST<op>/SWP forms across 8/16/32/64-bit, including Rn=SP, Rt=XZR, Rt==Rs, Rt==Rn
        for size in 0..=3u32 {
            for op4 in 0..=8u32 {
                for &(rs, rn, rt) in &[(1, 2, 3), (1, 31, 3), (1, 2, 31), (1, 2, 1), (1, 2, 2)] {
                    let insn = enc_lse(size, true, true, op4, rs, rn, rt);
                    let (words, len) = emit_lse_stub(insn, stub_pc, ret_pc)
                        .unwrap_or_else(|| panic!("stub failed for size={size} op4={op4} rs={rs} rn={rn} rt={rt}"));
                    assert!((7..=32).contains(&len), "unexpected stub len {len}");
                    assert!(words[..len].contains(&A64_DMB_ISH), "AL form must emit DMB ISH");
                    let expect_b = enc_b_checked(stub_pc + ((len - 1) as u64) * 4, ret_pc).unwrap();
                    assert_eq!(words[len - 1], expect_b);
                    if (4..=7).contains(&op4) {
                        // Min/max must save and restore NZCV
                        assert!(words[..len].iter().any(|&w| (w & 0xffff_ffe0) == 0xd53b_4200));
                        assert!(words[..len].iter().any(|&w| (w & 0xffff_ffe0) == 0xd51b_4200));
                    }
                }
            }
        }

        // 4. Non-LSE (e.g. LDAPR, NOP) returns None, out-of-range branch returns None
        assert!(emit_lse_stub(enc_ldapr(3, 2, 3), stub_pc, ret_pc).is_none());
        assert!(emit_lse_stub(0xd503_201f, stub_pc, ret_pc).is_none());
        assert!(emit_lse_stub(casal, stub_pc, stub_pc + 0x1000_0000).is_none());

        // 5. Patched ARMv8.0 detector recognizes 1-word replacements and ignores arbitrary illegal encodings
        assert!(is_patched_v80_insn(site_pc, 0xd503_201f)); // NOP
        assert!(is_patched_v80_insn(site_pc, 0xd65f_03c0)); // RET
        assert!(!is_patched_v80_insn(site_pc, casal));
        assert!(!is_patched_v80_insn(site_pc, 0x0000_0000));
    }

    #[test]
    fn find_macho_fips_text_detects_corecrypto_header() {
        let mut page = [0u8; 4096];
        // Synthetic 64-bit Mach-O header with 1 LC_SEGMENT_64 ("__TEXT") holding 2 sections ("__text", "__fips_hmacs")
        page[0..4].copy_from_slice(&0xfeed_facfu32.to_le_bytes());
        page[16..20].copy_from_slice(&1u32.to_le_bytes()); // ncmds
        let cmdsize = (72 + 2 * 80) as u32;
        page[20..24].copy_from_slice(&cmdsize.to_le_bytes()); // sizeofcmds
        let seg = 32usize;
        page[seg..seg + 4].copy_from_slice(&0x19u32.to_le_bytes()); // LC_SEGMENT_64
        page[seg + 4..seg + 8].copy_from_slice(&cmdsize.to_le_bytes());
        page[seg + 8..seg + 14].copy_from_slice(b"__TEXT");
        page[seg + 24..seg + 32].copy_from_slice(&0x1_8000_0000u64.to_le_bytes()); // vmaddr
        page[seg + 64..seg + 68].copy_from_slice(&2u32.to_le_bytes()); // nsects
                                                                       // Section 0: __text in __TEXT at +0x1000, size 0x42000
        let s0 = seg + 72;
        page[s0..s0 + 6].copy_from_slice(b"__text");
        page[s0 + 16..s0 + 22].copy_from_slice(b"__TEXT");
        page[s0 + 32..s0 + 40].copy_from_slice(&0x1_8000_1000u64.to_le_bytes());
        page[s0 + 40..s0 + 48].copy_from_slice(&0x42000u64.to_le_bytes());
        // Section 1: __fips_hmacs in __TEXT, size 32
        let s1 = s0 + 80;
        page[s1..s1 + 12].copy_from_slice(b"__fips_hmacs");
        page[s1 + 16..s1 + 22].copy_from_slice(b"__TEXT");
        page[s1 + 40..s1 + 48].copy_from_slice(&32u64.to_le_bytes());

        assert_eq!(find_macho_fips_text(&page), Some((0x1000, 0x42000)));
        // Without __fips_hmacs (e.g. regular dylib), returns None
        page[s1..s1 + 12].copy_from_slice(b"__const\0\0\0\0\0");
        assert_eq!(find_macho_fips_text(&page), None);
    }

    // FEAT_FP16 scalar: the word backboardd died of on the Mi A3 (fmov h1, #1.0 = 0x1eee1001), other immediates,
    // and fcmp/fcmpe of halves (ordered, equal, against #0.0, NaNs with FPSR.IOC).
    #[test]
    fn fp16_fmov_immediate_and_compare() {
        let mut s = xnuhost_abi::XhUserState::default();
        s.v[1] = xnuhost_abi::XhVreg { lo: u64::MAX, hi: u64::MAX };
        assert!(emulate_fp16(&mut s, 0x1eee_1001)); // fmov h1, #1.0
        assert_eq!((s.v[1].lo, s.v[1].hi), (0x3c00, 0));
        let fmov = |imm8: u32, rd: u32| 0x1ee0_1000 | (imm8 << 13) | rd;
        for (imm8, half) in
            [(0x00u32, 0x4000u64), (0x60, 0x3800), (0x80, 0xc000), (0x70, 0x3c00), (0x08, 0x4200), (0x7f, 0x3fc0)]
        {
            assert!(emulate_fp16(&mut s, fmov(imm8, 2)));
            assert_eq!(s.v[2].lo, half, "imm8 {imm8:#x}");
        }
        let fcmp = |rn: u32, rm: u32| 0x1ee0_2000 | (rm << 16) | (rn << 5);
        let nzcv = |s: &xnuhost_abi::XhUserState| (s.pstate >> 28) & 0xf;
        s.v[0].lo = 0x3c00; // 1.0
        s.v[1].lo = 0x4000; // 2.0
        assert!(emulate_fp16(&mut s, fcmp(0, 1)));
        assert_eq!(nzcv(&s), 0b1000); // less
        assert!(emulate_fp16(&mut s, fcmp(1, 0)));
        assert_eq!(nzcv(&s), 0b0010); // greater
        s.v[1].lo = 0x3c00;
        assert!(emulate_fp16(&mut s, fcmp(0, 1)));
        assert_eq!(nzcv(&s), 0b0110); // equal
        s.v[3].lo = 0x8000; // -0.0 against #0.0: equal
        assert!(emulate_fp16(&mut s, fcmp(3, 0) | 0x8));
        assert_eq!(nzcv(&s), 0b0110);
        s.v[4].lo = 0x0001; // the smallest subnormal is greater than #0.0
        assert!(emulate_fp16(&mut s, fcmp(4, 0) | 0x8));
        assert_eq!(nzcv(&s), 0b0010);
        s.v[5].lo = 0x7e00; // quiet NaN: unordered; fcmp leaves IOC, fcmpe sets it
        s.fpsr = 0;
        assert!(emulate_fp16(&mut s, fcmp(5, 0)));
        assert_eq!((nzcv(&s), s.fpsr & 1), (0b0011, 0));
        assert!(emulate_fp16(&mut s, fcmp(5, 0) | 0x10));
        assert_eq!((nzcv(&s), s.fpsr & 1), (0b0011, 1));
        s.fpsr = 0;
        s.v[6].lo = 0x7d00; // signalling NaN: IOC even for fcmp
        assert!(emulate_fp16(&mut s, fcmp(6, 0)));
        assert_eq!(s.fpsr & 1, 1);
        // The rest of the family: the word backboardd met next (fmov w8, h9 = 0x1ee60128) and its siblings.
        s.v[9].lo = 0x3c00;
        s.x[8] = u64::MAX;
        assert!(emulate_fp16(&mut s, 0x1ee6_0128));
        assert_eq!(s.x[8], 0x3c00);
        s.x[3] = 0x1234_c000; // fmov h4, w3: low 16 bits
        assert!(emulate_fp16(&mut s, 0x1ee7_0064));
        assert_eq!((s.v[4].lo, s.v[4].hi), (0xc000, 0));
        let two = |op: u32, rn: u32, rm: u32| 0x1ee0_0800 | (rm << 16) | (op << 12) | (rn << 5) | 7;
        s.v[0].lo = 0x3c00; // 1.0
        s.v[1].lo = 0x4200; // 3.0
        for (op, want) in
            [(0u32, 0x4200u64), (1, 0x3555), (2, 0x4400), (3, 0xc000), (4, 0x4200), (5, 0x3c00), (8, 0xc200)]
        {
            assert!(emulate_fp16(&mut s, two(op, 0, 1)));
            assert_eq!(s.v[7].lo, want, "2-source op {op}");
        }
        s.v[5].lo = 0x7e00; // fmaxnm with a quiet NaN gives the number; fadd gives the NaN
        assert!(emulate_fp16(&mut s, two(6, 5, 1)));
        assert_eq!(s.v[7].lo, 0x4200);
        assert!(emulate_fp16(&mut s, two(2, 1, 5)));
        assert_eq!(s.v[7].lo, 0x7e00);
        s.v[2].lo = 0x7bff; // 65504 + 65504 overflows to infinity
        assert!(emulate_fp16(&mut s, two(2, 2, 2)));
        assert_eq!(s.v[7].lo, 0x7c00);
        s.v[3].lo = 0xc400; // fabs, fneg, fsqrt(4.0)
        assert!(emulate_fp16(&mut s, 0x1ee0_c000 | (3 << 5) | 6));
        assert_eq!(s.v[6].lo, 0x4400);
        assert!(emulate_fp16(&mut s, 0x1ee1_4000 | (3 << 5) | 6));
        assert_eq!(s.v[6].lo, 0x4400);
        s.v[3].lo = 0x4400;
        assert!(emulate_fp16(&mut s, 0x1ee1_c000 | (3 << 5) | 6));
        assert_eq!(s.v[6].lo, 0x4000);
        s.pstate = 0b0110 << 28; // fcsel h7, h0, h1, eq: Z set -> h0
        assert!(emulate_fp16(&mut s, 0x1ee0_0c00 | (1 << 16) | (5 << 5) | 7)); // cond 0 (eq), Rn 5
        assert_eq!(s.v[7].lo, 0x7e00);
        s.v[5].lo = 0x3c00;
        assert!(emulate_fp16(&mut s, 0x1ee0_1c00 | (1 << 16) | (5 << 5) | 7)); // cond 1 (ne): Z set -> h1
        assert_eq!(s.v[7].lo, 0x4200);
        // fmadd h7, h0, h1, h1 = 1*3 + 3 = 6; fnmsub (o1, o0) = 1*3 - 3 = 0
        assert!(emulate_fp16(&mut s, 0x1fc0_0000 | (1 << 16) | (1 << 10) | 7));
        assert_eq!(s.v[7].lo, 0x4600);
        assert!(emulate_fp16(&mut s, 0x1fe0_8000 | (1 << 16) | (1 << 10) | 7));
        assert_eq!(s.v[7].lo & 0x7fff, 0);
        // scvtf h7, w3 (-2); fcvtzs w8, h1 (3.0); fcvtzu x8 of -1.0 saturates to 0
        s.x[3] = (-2i32) as u32 as u64;
        assert!(emulate_fp16(&mut s, 0x1ee2_0000 | (3 << 5) | 7));
        assert_eq!(s.v[7].lo, 0xc000);
        assert!(emulate_fp16(&mut s, 0x1ef8_0000 | (1 << 5) | 8));
        assert_eq!(s.x[8], 3);
        s.v[1].lo = 0xbc00;
        assert!(emulate_fp16(&mut s, 0x9ef9_0000 | (1 << 5) | 8));
        assert_eq!(s.x[8], 0);
        // rounding: 1 + 2^-11 is a tie: to even (1.0); 1 + 3*2^-11 rounds up to 0x3c02; subnormals and 65519
        s.v[0].lo = 0x3c00; // 1.0
        s.v[1].lo = 0x1000; // 2^-11
        assert!(emulate_fp16(&mut s, two(2, 0, 1)));
        assert_eq!(s.v[7].lo, 0x3c00);
        s.v[1].lo = 0x1600; // 3 * 2^-11 (1.5 * 2^-10)
        assert!(emulate_fp16(&mut s, two(2, 0, 1)));
        assert_eq!(s.v[7].lo, 0x3c02);
        s.v[0].lo = 0x0c00; // 2^-12
        assert!(emulate_fp16(&mut s, two(0, 0, 0))); // 2^-24 = smallest subnormal
        assert_eq!(s.v[7].lo, 0x0001);
        s.v[0].lo = 0x0800; // 2^-13
        assert!(emulate_fp16(&mut s, two(0, 0, 0))); // 2^-26 underflows to +0.0
        assert_eq!(s.v[7].lo, 0x0000);
        s.x[3] = 65519; // scvtf h7, w3 -> 65504 (max normal, tie-to-even is 65520 -> inf)
        assert!(emulate_fp16(&mut s, 0x1ee2_0000 | (3 << 5) | 7));
        assert_eq!(s.v[7].lo, 0x7bff);
        // Not FP16 (a single-precision fmov #imm, a plain add, unallocated fcmp #0.0 with Rm!=0): left alone.
        assert!(!emulate_fp16(&mut s, 0x1e2e_1000));
        assert!(!emulate_fp16(&mut s, 0x8b02_0020));
        assert!(!emulate_fp16(&mut s, 0x1ee1_2008));
    }

    // A header page with 4416 bytes of load commands (24A446's usermanagerd): exec hashes round_page(4448) = 8 KiB on
    // the 4 KiB kernel, so the next 4 KiB page mapped after it is kept unrewritten (protected), the pages after that
    // are not (2026-12-01: they were, to 16 KiB); a page that only looks like it (another task's address with no
    // header) is not either.
    #[test]
    fn pages_of_a_signed_header_range_keep_apples_words() {
        let mut head = vec![0u8; 4096];
        for (i, w) in [0xfeed_facfu32, 0x0100_000c, 0x8000_0002, 2, 31, 4416].iter().enumerate() {
            head[i * 4..i * 4 + 4].copy_from_slice(&w.to_le_bytes());
        }
        let mut code_words = [0xd503_201fu32; 1024];
        code_words[0] = 0xd65f_0bff; // retaa
        code_words[1] = 0xd53b_d060; // mrs x0, tpidrro_el0
        let code: Vec<u8> = code_words.iter().flat_map(|w| w.to_le_bytes()).collect();
        let va = 0x7_7700_0000u64; // an address no other test uses
        let pa = 0x7_7000_0000u64;
        let task1 = 0x1111u64;
        let task2 = 0x2222u64;
        note_signed_header_run(task1, va, pa, &head, true, false);
        for k in 1..4u64 {
            note_signed_header_run(task1, va + k * 4096, pa + k * 0x10_000, &code, true, false);
        }
        note_signed_header_run(task1, va + 4 * 4096, pa + 4 * 0x10_000, &code, true, false);
        note_signed_header_run(task1, 0x7_7800_1000, pa + 5 * 0x10_000, &code, true, false);
        // A non-exec (heap/data) page in the same task or an exec page in a DIFFERENT task must NOT poison protected_pas.
        note_signed_header_run(task1, va + 4096, pa + 6 * 0x10_000, &code, false, false);
        note_signed_header_run(task2, va + 4096, pa + 7 * 0x10_000, &code, true, false);
        let st = user_fips_state().lock().unwrap();
        assert!(st.protected_pas.contains_key(&(pa + 0x10_000)), "page 1 holds load commands: hashed at exec");
        for k in 2..4u64 {
            assert!(!st.protected_pas.contains_key(&(pa + k * 0x10_000)), "page {k} is past the hashed range");
        }
        assert!(!st.protected_pas.contains_key(&(pa + 4 * 0x10_000)));
        assert!(!st.protected_pas.contains_key(&(pa + 5 * 0x10_000)));
        assert!(!st.protected_pas.contains_key(&(pa + 6 * 0x10_000)), "non-exec mapping must not protect PA");
        assert!(!st.protected_pas.contains_key(&(pa + 7 * 0x10_000)), "other task VA collision must not protect PA");
        assert!(!st.protected_pas.contains_key(&pa), "the header page itself is kept by is_macho_header_page");
        drop(st);
        // A protected page with matching content gets only the TSD fixup from then on.
        let mut same_words = code_words;
        let n = user_text_fixup(pa + 0x10_000, &mut same_words);
        assert_eq!((n, same_words[0], same_words[1]), (1, 0xd65f_0bff, 0xd53b_d040));

        // If XNU frees and recycles that same physical frame for a different page (different content),
        // stale protection is evicted and non-PAC lowering applies normally.
        let mut recycled_words = [0xd503_201fu32; 1024];
        recycled_words[0] = 0xd65f_0bff; // retaa -> ret
        recycled_words[1] = 0xd53b_d060; // TSD
        recycled_words[2] = 0xaa00_03e0; // distinguishes content fingerprint from `code_words`
        let n_recycled = user_text_fixup(pa + 0x10_000, &mut recycled_words);
        assert_eq!((n_recycled, recycled_words[0], recycled_words[1]), (2, 0xd65f_03c0, 0xd53b_d040));
        assert!(!user_fips_state().lock().unwrap().protected_pas.contains_key(&(pa + 0x10_000)));

        // A dyld shared-cache dylib (`MH_DYLIB_IN_CACHE` = 0x8000_0000 in `words[6]`) is never re-hashed by exec and
        // must NOT register a signed header run that would roll back A64T trampolines on following pages.
        let mut dsc_dylib = vec![0u8; 4096];
        for (i, w) in [0xfeed_facfu32, 0x0100_000c, 0x8000_0002, 6, 21, 5192, 0x8200_0085].iter().enumerate() {
            dsc_dylib[i * 4..i * 4 + 4].copy_from_slice(&w.to_le_bytes());
        }
        let dsc_va = 0x7_7900_0000u64;
        let dsc_pa = 0x7_7100_0000u64;
        note_signed_header_run(task1, dsc_va, dsc_pa, &dsc_dylib, true, false);
        note_signed_header_run(task1, dsc_va + 4096, dsc_pa + 0x10_000, &code, true, false);
        assert!(!user_fips_state().lock().unwrap().protected_pas.contains_key(&(dsc_pa + 0x10_000)));

        // A dyld shared-cache header page (`dyld_v1  arm64e\0`) is left completely untouched by `user_text_fixup`.
        let mut dsc_hdr = [0u32; 16];
        dsc_hdr[0] = u32::from_le_bytes(*b"dyld");
        dsc_hdr[1] = u32::from_le_bytes(*b"_v1 ");
        dsc_hdr[2] = u32::from_le_bytes(*b" arm");
        dsc_hdr[3] = u32::from_le_bytes(*b"64e\0");
        dsc_hdr[4] = 0xd65f_0bff;
        let orig_hdr = dsc_hdr;
        assert_eq!(user_text_fixup(0x7_7200_0000, &mut dsc_hdr), 0);
        assert_eq!(dsc_hdr, orig_hdr);
    }

    // The Mi A3, 2026-12-01: an executable whose load commands fit in page 0 (most of them) had pages 1..3 of its
    // `__text` given Apple's words back (the 16 KiB rounding): its `__auth_stubs` `braa x16, x17` and `retab`s trapped
    // to the stub on every call, 2-3.7 M traps a minute (`sample pc 0x102b02828 insn 0xd71f0a11`, `+353 pages of signed
    // headers given Apple's words back`). Exec hashes only page 0 of such a file: pages 1..3 are lowered.
    #[test]
    fn code_past_a_one_page_header_is_lowered_and_named_in_the_stub_split() {
        let mut head = vec![0u8; 4096];
        for (i, w) in [0xfeed_facfu32, 0x0100_000c, 0x8000_0002, 2, 18, 2000].iter().enumerate() {
            head[i * 4..i * 4 + 4].copy_from_slice(&w.to_le_bytes());
        }
        let mut stub_words = [0xd503_201fu32; 1024];
        stub_words[0] = 0xd71f_0a11; // braa x16, x17 (an __auth_stubs entry)
        stub_words[1] = 0xd65f_0fff; // retab
        let stubs: Vec<u8> = stub_words.iter().flat_map(|w| w.to_le_bytes()).collect();
        let (task, va, pa) = (0x4444u64, 0x7_7b00_0000u64, 0x7_7400_0000u64); // addresses no other test uses
        note_signed_header_run(task, va, pa, &head, true, false);
        for k in 1..4u64 {
            note_signed_header_run(task, va + k * 4096, pa + k * 0x10_000, &stubs, true, false);
        }
        {
            let st = user_fips_state().lock().unwrap();
            for k in 1..4u64 {
                assert!(!st.protected_pas.contains_key(&(pa + k * 0x10_000)), "page {k} must be lowered");
            }
            assert!(!st.signed_heads.contains_key(&(task, va)), "a one-page range needs no give-back record");
        }
        let mut words = stub_words;
        let n = user_text_fixup(pa + 0x2_0000, &mut words);
        assert_eq!((n, words[0], words[1]), (2, 0xd61f_0200, 0xd65f_03c0)); // br x16; ret

        // The 60 s line's split: page 0 is the kept header range, page 1 is ordinary code.
        assert_eq!(stub_pc_region(task, va + 0xff0), StubPcRegion::ExecHeader);
        assert_eq!(stub_pc_region(task, va + 0x1000), StubPcRegion::Other);
        assert_eq!(stub_pc_region(0x5555, va + 0xff0), StubPcRegion::Other, "another task's address");
        let before = STUB_BY_PC[StubPcRegion::ExecHeader as usize].load(Ordering::Relaxed);
        note_stub_hits_at(task, va + 0x800, 9);
        assert!(STUB_BY_PC[StubPcRegion::ExecHeader as usize].load(Ordering::Relaxed) >= before + 9);
        forget_task(task);
        assert_eq!(stub_pc_region(task, va + 0xff0), StubPcRegion::Other);
    }

    #[test]
    fn a_reused_task_handle_forgets_the_previous_processes_header_ranges() {
        let mut head = vec![0u8; 4096];
        for (i, w) in [0xfeed_facfu32, 0x0100_000c, 0x8000_0002, 2, 31, 4416].iter().enumerate() {
            head[i * 4..i * 4 + 4].copy_from_slice(&w.to_le_bytes());
        }
        let code: Vec<u8> = [0xd65f_0bffu32; 1024].iter().flat_map(|w| w.to_le_bytes()).collect();
        let (task, va, pa) = (0x3333u64, 0x7_7a00_0000u64, 0x7_7300_0000u64); // addresses no other test uses
        note_signed_header_run(task, va, pa, &head, true, false);
        // The process exits; a new one gets the same handle and maps ordinary code where the old header range was.
        forget_task(task);
        note_signed_header_run(task, va + 4096, pa + 0x10_000, &code, true, false);
        let st = user_fips_state().lock().unwrap();
        assert!(!st.signed_heads.keys().any(|&(t, _)| t == task));
        assert!(!st.protected_pas.contains_key(&(pa + 0x10_000)), "a stale range must not keep a page's PAC words");
    }

    static TABLE_TEST_LOCK: std::sync::Mutex<()> = std::sync::Mutex::new(());

    #[test]
    fn telemetry_formats_table_and_a13_ext_counts() {
        let base = Stats { pac: 1, ..Stats::ZERO };
        let after =
            Stats { pac: 1, a13_ext: 17, table_pages: 42, table_words: 310, table_zero_pages: 3, ..Stats::ZERO };
        assert_eq!(
            format_delta(after, base, 60).as_deref(),
            Some(
                "non-pac-emu: 60 s: +0 emulated (+0 pac, +0 lse, +0 rcpc, +0 faults; total 1), +17 a13-ext, \
                 +42 pages lowered from table (+310 words, +3 zero-slack pages)"
            )
        );
        let only_table = Stats { table_pages: 5, table_words: 20, table_zero_pages: 1, ..Stats::ZERO };
        assert!(only_table.any());
        assert_eq!(
            format_summary_for(only_table).as_deref(),
            Some(
                "non-pac-emu: emulated 0 traps (pac 0, lse 0, rcpc 0, faults 0), \
                 5 pages lowered from table (20 words, 1 zero-slack pages)"
            )
        );
    }

    #[test]
    fn user_text_fixup_applies_table_edits_with_fixup_word_and_aborts_on_mismatch() {
        let _guard = TABLE_TEST_LOCK.lock().unwrap_or_else(|e| e.into_inner());
        clear_patch_table();

        // Build a synthetic 4 KiB page containing:
        // - word 0: TSD `mrs x0, tpidrro_el0` (0xd53b_d060) -> rewritten by fixup_word to 0xd53b_d040
        // - word 1: `retaa` (0xd65f_0bff) -> rewritten by fixup_word to `ret` (0xd65f_03c0)
        // - word 10: ARMv8.1 LSE `ldaddal w1, w2, [x3]` (0xb8e1_0062) -> patched by table to `b +0x200` (0x1400_0080)
        // - word 11: `fjcvtzs w0, d1` (0x1e7e_0020) -> patched by table to `b +0x300` (0x1400_00c0)
        let mut page = [0xd503_201fu32; 1024]; // NOP fill
        page[0] = 0xd53b_d060;
        page[1] = 0xd65f_0bff;
        page[10] = 0xb8e1_0062;
        page[11] = 0x1e7e_0020;
        let orig_bytes: Vec<u8> = page.iter().flat_map(|w| w.to_le_bytes()).collect();
        let hash = table::sha256(&orig_bytes);

        // Also build a second page whose table entry intentionally has a mismatched expected_old on edit #2.
        let mut bad_page = [0xd503_201fu32; 1024];
        bad_page[2] = 0xd65f_0bff; // retaa
        bad_page[20] = 0xb8e1_0062;
        bad_page[21] = 0x1e7e_0020;
        let bad_bytes: Vec<u8> = bad_page.iter().flat_map(|w| w.to_le_bytes()).collect();
        let bad_hash = table::sha256(&bad_bytes);

        let edits_ok = [
            table::WordEdit { word_idx: 10, reserved: 0, expected_old: 0xb8e1_0062, new_word: 0x1400_0080 },
            table::WordEdit { word_idx: 11, reserved: 0, expected_old: 0x1e7e_0020, new_word: 0x1400_00c0 },
        ];
        let edits_bad = [
            table::WordEdit { word_idx: 20, reserved: 0, expected_old: 0xb8e1_0062, new_word: 0x1400_0080 },
            table::WordEdit { word_idx: 21, reserved: 0, expected_old: 0xdead_beef, new_word: 0x1400_00c0 },
        ];
        let unslid_va = 0x1_8123_4000u64;
        let bytes = table::encode_test_table(
            0x1_8000_0000,
            0x1_0000_0000,
            0x4000_0000,
            &[
                (hash, unslid_va, table::FLAG_UNIQUE_DSC_VA | table::FLAG_HAS_TRAMPOLINE, &edits_ok),
                (bad_hash, 0x1_8123_5000, 0, &edits_bad),
            ],
            &[],
        );
        let tbl = table::PatchTable::from_bytes(bytes).unwrap();
        install_patch_table(tbl);

        let before = stats();
        let pa = 0x8_8100_0000u64;
        let changed = user_text_fixup(pa, &mut page);
        assert_eq!(changed, 4);
        assert_eq!(page[0], 0xd53b_d040); // TSD fixup applied
        assert_eq!(page[1], 0xd65f_03c0); // non-table PAC word lowered by fixup_word
        assert_eq!(page[10], 0x1400_0080); // table edit 0 applied
        assert_eq!(page[11], 0x1400_00c0); // table edit 1 applied

        let after = stats();
        assert_eq!(after.table_pages - before.table_pages, 1);
        assert_eq!(after.table_words - before.table_words, 2);

        // Unique DSC VA was recorded for Method 2 slide detection, and non-TSD originals were saved for FIPS restore.
        {
            let st = user_fips_state().lock().unwrap();
            assert_eq!(st.pa_to_unslid.get(&pa), Some(&unslid_va));
            let origs = st.non_pac_originals.get(&pa).expect("originals saved");
            assert!(origs.contains(&(1, 0xd65f_0bff)));
            assert!(origs.contains(&(10, 0xb8e1_0062)));
            assert!(origs.contains(&(11, 0x1e7e_0020)));
            assert!(!origs.iter().any(|&(idx, _)| idx == 0), "TSD fixup stays across FIPS restore");
        }

        // Mismatched expected_old aborts ALL table edits on bad_page without partial corruption,
        // while still applying normal fixup_word on word 2!
        let before2 = stats();
        let changed2 = user_text_fixup(0x8_8200_0000, &mut bad_page);
        assert_eq!(changed2, 1);
        assert_eq!(bad_page[2], 0xd65f_03c0);
        assert_eq!(bad_page[20], 0xb8e1_0062, "first edit must NOT be partially applied on second-edit mismatch");
        assert_eq!(bad_page[21], 0x1e7e_0020);
        let after2 = stats();
        assert_eq!(after2.table_pages, before2.table_pages);
        assert_eq!(after2.table_words, before2.table_words);

        clear_patch_table();
    }

    #[test]
    fn non_pac_originals_is_bounded_fifo() {
        let mut st = UserFipsState::default();
        for i in 0..(MAX_NON_PAC_ORIGINALS as u64 + 64) {
            st.insert_non_pac_original(i << 12, vec![(0, i as u32)]);
        }
        assert_eq!(st.non_pac_originals.len(), MAX_NON_PAC_ORIGINALS);
        // Oldest 64 evicted, newest retained.
        assert!(!st.non_pac_originals.contains_key(&0));
        assert!(!st.non_pac_originals.contains_key(&(63 << 12)));
        assert!(st.non_pac_originals.contains_key(&(64 << 12)));
        assert!(st.non_pac_originals.contains_key(&((MAX_NON_PAC_ORIGINALS as u64 + 63) << 12)));
    }

    #[test]
    fn objc_msgsend_bucket_race_fallback_rewrites_without_table() {
        let _guard = TABLE_TEST_LOCK.lock().unwrap_or_else(|e| e.into_inner());
        clear_patch_table();

        // Construct exact 4-word objc_msgSend bucket-race sequence:
        // [4]: b.ne [10]    (+6 words)
        // [5]: eor x10, x10, x1   (0xca01_014a)
        // [6]: eor x10, x10, x16  (0xca10_014a)
        // [7]: brab x17, x10      (0xd71f_0e2a)
        // [10]: cbz x9, [30]      (+20 words -> miss at word 30)
        let mut page = [0xd503_201fu32; 1024];
        page[4] = 0x5400_0001 | (6u32 << 5); // b.ne +6
        page[5] = 0xca01_014a;
        page[6] = 0xca10_014a;
        page[7] = 0xd71f_0e2a; // brab x17, x10
        page[10] = 0xb400_0009 | (20u32 << 5); // cbz x9, +20 (miss = 30)

        let changed = user_text_fixup(0x8_8300_0000, &mut page);
        assert_eq!(changed, 3); // brab -> br + two bucket-race words
                                // miss = 30, site = 5 -> offset = +25 words -> cbz x17, +25
        assert_eq!(page[5], 0xb400_0000 | (25u32 << 5) | 17);
        assert_eq!(page[6], 0xd503_201f); // nop
        assert_eq!(page[7], 0xd61f_0220); // br x17
    }

    #[test]
    fn dsc_slide_detection_both_methods_and_zero_slack_patching() {
        let _guard = TABLE_TEST_LOCK.lock().unwrap_or_else(|e| e.into_inner());
        clear_patch_table();

        let sr_start = 0x1_8000_0000u64;
        let sr_size = 0x1_0000_0000u64;
        let zero_unslid = 0x1_8050_0000u64;
        let zero_words = vec![
            table::ZeroWord { word_idx: 0, reserved: 0, new_word: 0xc85f_7c20 }, // ldxr x0, [x1]
            table::ZeroWord { word_idx: 1, reserved: 0, new_word: 0x1400_0004 }, // b +16
        ];
        let bytes =
            table::encode_test_table(sr_start, sr_size, 0x4000_0000, &[], &[(zero_unslid, zero_words.as_slice())]);
        let tbl = table::PatchTable::from_bytes(bytes).unwrap();
        install_patch_table(tbl);
        assert_eq!(dsc_slide(), None);

        // Method 1: dyld_v1  arm64e\0 header page with mappingOffset = 0x200, first mapping address = sr_start.
        let mut hdr = [0u8; 4096];
        hdr[0..16].copy_from_slice(b"dyld_v1  arm64e\0");
        hdr[0x10..0x14].copy_from_slice(&0x200u32.to_le_bytes());
        hdr[0x200..0x208].copy_from_slice(&sr_start.to_le_bytes());
        let expected_slide = 0x0840_0000u64;
        {
            let tbl_ref = current_patch_table().unwrap();
            assert_eq!(
                try_detect_dsc_slide(&tbl_ref, sr_start + expected_slide, 0x9_0000_0000, &hdr),
                Some(expected_slide)
            );
            assert_eq!(dsc_slide(), Some(expected_slide));
        }

        // Method 2: reset slide and detect from pa_to_unslid recorded by FLAG_UNIQUE_DSC_VA.
        DSC_SLIDE.store(u64::MAX, Ordering::Release);
        let unique_pa = 0x9_1234_0000u64;
        let unique_unslid = 0x1_8090_0000u64;
        {
            let mut st = user_fips_state().lock().unwrap();
            st.pa_to_unslid.insert(unique_pa, unique_unslid);
            PA_TO_UNSLID_NONEMPTY.store(true, Ordering::Release);
        }
        {
            let tbl_ref = current_patch_table().unwrap();
            let blank = [0u8; 4096];
            let slide2 = 0x0c00_0000u64;
            assert_eq!(try_detect_dsc_slide(&tbl_ref, unique_unslid + slide2, unique_pa, &blank), Some(slide2));
            assert_eq!(dsc_slide(), Some(slide2));
            assert!(!PA_TO_UNSLID_NONEMPTY.load(Ordering::Acquire));
            assert!(user_fips_state().lock().unwrap().pa_to_unslid.is_empty());
        }

        // Zero-slack trampoline patching: first map patches, second is idempotent, non-zero page refuses cleanly.
        let mut zpage = [0u32; 1024];
        assert_eq!(apply_zero_page_words(&mut zpage, &zero_words), ZeroPageOutcome::Patched(2));
        assert_eq!((zpage[0], zpage[1], zpage[2]), (0xc85f_7c20, 0x1400_0004, 0));
        assert_eq!(apply_zero_page_words(&mut zpage, &zero_words), ZeroPageOutcome::AlreadyPatched);

        let mut dirty = [0u32; 1024];
        dirty[512] = 0xdead_beef;
        assert_eq!(apply_zero_page_words(&mut dirty, &zero_words), ZeroPageOutcome::NotZero);
        assert_eq!((dirty[0], dirty[1], dirty[512]), (0, 0, 0xdead_beef));

        clear_patch_table();
    }

    #[test]
    fn emulate_user_dispatches_to_a13_fallback_and_updates_counters() {
        let before = stats();
        let mut s = xnuhost_abi::XhUserState { pc: 0x4000, ..Default::default() };
        s.v[1].lo = (-7.0f64).to_bits();
        // FJCVTZS W0, D1 -> A13Ext
        let res = emulate_user(0, 0x7e_0000_0000, &mut s, 0x1e7e_0020);
        assert_eq!(res, EmuResult::Handled(EmuClass::A13Ext));
        assert_eq!(s.x[0], u64::from((-7i32) as u32));
        assert_eq!(s.pc, 0x4004);
        assert_eq!((s.pstate >> 28) & 0xf, 0b0100);

        // AdvSIMD FP16 FADD V0.4H, V1.4H, V2.4H (0x0e42_1420) -> Fp16 via a13 fallback
        s.v[1] = xnuhost_abi::XhVreg { lo: 0x3c00_3c00_3c00_3c00, hi: 0 }; // 4 x 1.0h
        s.v[2] = xnuhost_abi::XhVreg { lo: 0x4000_4000_4000_4000, hi: 0 }; // 4 x 2.0h
        let res2 = emulate_user(0, 0x7e_0000_0000, &mut s, 0x0e42_1420);
        assert_eq!(res2, EmuResult::Handled(EmuClass::Fp16));
        assert_eq!(s.v[0].lo, 0x4200_4200_4200_4200); // 4 x 3.0h
        assert_eq!(s.pc, 0x4008);

        let after = stats();
        assert!(after.a13_ext > before.a13_ext);
        assert!(after.fp16 > before.fp16);
    }

    #[test]
    fn user_text_fixup_lowers_dsc_dylib_header_page_past_load_commands_and_preserves_fips_and_exec() {
        let _guard = TABLE_TEST_LOCK.lock().unwrap_or_else(|e| e.into_inner());
        clear_patch_table();

        // 1. Model libobjc.A.dylib / libobjcMsgSend page 0 (MH_DYLIB + MH_DYLIB_IN_CACHE, sizeofcmds = 0x630 ->
        //    header + load commands occupy bytes 0..0x650 = words 0..404; objc_msgSend starts at +0x800 = word 512).
        let mut page = [0xd503_201fu32; 1024];
        page[0] = 0xfeed_facf; // MH_MAGIC_64
        page[1] = 0x0100_000c; // CPU_TYPE_ARM64
        page[2] = 0x8000_0002; // arm64e
        page[3] = 6; // MH_DYLIB
        page[4] = 17; // ncmds
        page[5] = 0x630; // sizeofcmds -> end = 0x650 = word 404
        page[6] = 0x8210_0085; // MH_DYLIB_IN_CACHE
        page[7] = 0;
        // Put PAC/TSD-looking words INSIDE load commands (words 8..404): must stay bit-exact!
        page[100] = 0xdac1_1950; // autda x16, x10
        page[101] = 0xd53b_d060; // mrs x0, tpidrro_el0

        // Put live objc_msgSend words at +0x818 (word 518) and +0x844..+0x854 (words 529..533), plus retab at 600:
        page[518] = 0xdac1_1950; // autda x16, x10 -> nop
        page[529] = 0x5400_0081; // b.ne +4 (to word 533)
        page[530] = 0xca01_014a; // eor x10, x10, x1 -> cbz x17, miss
        page[531] = 0xca10_014a; // eor x10, x10, x16 -> nop
        page[532] = 0xd71f_0e2a; // brab x17, x10 -> br x17
        page[533] = 0xb400_0049; // cbz x9, +2 (miss = word 535)
        page[600] = 0xd65f_0fff; // retab -> ret
        page[601] = 0xb8e1_0062; // LSE ldaddal w1, w2, [x3] -> lowered via A64T table

        let orig_bytes: Vec<u8> = page.iter().flat_map(|w| w.to_le_bytes()).collect();
        let hash = table::sha256(&orig_bytes);
        let edits = [table::WordEdit { word_idx: 601, reserved: 0, expected_old: 0xb8e1_0062, new_word: 0x1400_0080 }];
        let tbl_bytes = table::encode_test_table(
            0x1_8000_0000,
            0x1_0000_0000,
            0x4000_0000,
            &[(hash, 0x1_8800_0000, table::FLAG_UNIQUE_DSC_VA, &edits)],
            &[],
        );
        install_patch_table(table::PatchTable::from_bytes(tbl_bytes).unwrap());

        let before = stats();
        let changed = user_text_fixup(0x8_8400_0000, &mut page);
        assert_eq!(changed, 6); // autda + brab + retab + 2 bucket-race + 1 table LSE edit
        assert_eq!(page[100], 0xdac1_1950, "load command bytes must never be rewritten");
        assert_eq!(page[101], 0xd53b_d060, "load command bytes must never be rewritten");
        assert_eq!(page[518], 0xd503_201f); // nop
        assert_eq!(page[530], 0xb400_0000 | (5u32 << 5) | 17); // cbz x17, +5 (530 -> 535)
        assert_eq!(page[531], 0xd503_201f); // nop
        assert_eq!(page[532], 0xd61f_0220); // br x17
        assert_eq!(page[600], 0xd65f_03c0); // ret
        assert_eq!(page[601], 0x1400_0080); // table edit applied
        let after = stats();
        assert_eq!(after.dsc_header_pages - before.dsc_header_pages, 1);
        assert_eq!(after.header_pages, before.header_pages);

        // 2. A table edit targeting inside 0..min_word_idx is rejected cleanly (defense-in-depth).
        let mut guarded = [0xd503_201fu32; 1024];
        guarded[0] = 0xfeed_facf;
        guarded[1] = 0x0100_000c;
        guarded[2] = 0x8000_0002;
        guarded[3] = 6;
        guarded[4] = 1;
        guarded[5] = 0x100; // end = 0x120 = word 72
        guarded[6] = 0x8000_0000;
        guarded[20] = 0xb8e1_0062;
        guarded[80] = 0xd65f_0fff;
        let g_hash = table::sha256(&guarded.iter().flat_map(|w| w.to_le_bytes()).collect::<Vec<_>>());
        let bad_edits =
            [table::WordEdit { word_idx: 20, reserved: 0, expected_old: 0xb8e1_0062, new_word: 0x1400_0080 }];
        let tbl2 = table::encode_test_table(
            0x1_8000_0000,
            0x1_0000_0000,
            0x4000_0000,
            &[(g_hash, 0x1_8800_1000, 0, &bad_edits)],
            &[],
        );
        install_patch_table(table::PatchTable::from_bytes(tbl2).unwrap());
        let n2 = user_text_fixup(0x8_8410_0000, &mut guarded);
        assert_eq!(n2, 1);
        assert_eq!(guarded[20], 0xb8e1_0062, "table edit inside load commands must be rejected");
        assert_eq!(guarded[80], 0xd65f_03c0);

        // 3. A FIPS MH_DYLIB_IN_CACHE header page (__TEXT,__fips_hmacs, like libcorecrypto.dylib) stays unpatched!
        let mut fips_bytes = vec![0u8; 4096];
        fips_bytes[0..4].copy_from_slice(&0xfeed_facfu32.to_le_bytes());
        fips_bytes[4..8].copy_from_slice(&0x0100_000cu32.to_le_bytes());
        fips_bytes[8..12].copy_from_slice(&0x8000_0002u32.to_le_bytes());
        fips_bytes[12..16].copy_from_slice(&6u32.to_le_bytes()); // MH_DYLIB
        fips_bytes[16..20].copy_from_slice(&1u32.to_le_bytes()); // ncmds = 1
        let cmdsize = 72u32 + 2 * 80;
        fips_bytes[20..24].copy_from_slice(&cmdsize.to_le_bytes());
        fips_bytes[24..28].copy_from_slice(&0x8000_0000u32.to_le_bytes()); // MH_DYLIB_IN_CACHE

        // LC_SEGMENT_64 __TEXT with __text + __fips_hmacs (32 bytes)
        let seg = 32usize;
        fips_bytes[seg..seg + 4].copy_from_slice(&0x19u32.to_le_bytes());
        fips_bytes[seg + 4..seg + 8].copy_from_slice(&cmdsize.to_le_bytes());
        fips_bytes[seg + 8..seg + 14].copy_from_slice(b"__TEXT");
        fips_bytes[seg + 24..seg + 32].copy_from_slice(&0x1_8000_0000u64.to_le_bytes());
        fips_bytes[seg + 32..seg + 40].copy_from_slice(&0x4000u64.to_le_bytes());
        fips_bytes[seg + 64..seg + 68].copy_from_slice(&2u32.to_le_bytes());
        let s0 = seg + 72;
        fips_bytes[s0..s0 + 6].copy_from_slice(b"__text");
        fips_bytes[s0 + 16..s0 + 22].copy_from_slice(b"__TEXT");
        fips_bytes[s0 + 32..s0 + 40].copy_from_slice(&0x1_8000_0800u64.to_le_bytes());
        fips_bytes[s0 + 40..s0 + 48].copy_from_slice(&0x1000u64.to_le_bytes());
        let s1 = s0 + 80;
        fips_bytes[s1..s1 + 12].copy_from_slice(b"__fips_hmacs");
        fips_bytes[s1 + 16..s1 + 22].copy_from_slice(b"__TEXT");
        fips_bytes[s1 + 32..s1 + 40].copy_from_slice(&0x1_8000_1800u64.to_le_bytes());
        fips_bytes[s1 + 40..s1 + 48].copy_from_slice(&32u64.to_le_bytes());
        let mut fips_words = [0u32; 1024];
        for i in 0..1024 {
            fips_words[i] = u32::from_le_bytes(fips_bytes[i * 4..i * 4 + 4].try_into().unwrap());
        }
        fips_words[512] = 0xd65f_0fff; // retab inside FIPS __text: must stay untouched!
        let n_fips = user_text_fixup(0x8_8420_0000, &mut fips_words);
        assert_eq!(n_fips, 0);
        assert_eq!(fips_words[512], 0xd65f_0fff, "FIPS dylib page 0 must keep Apple's original words");

        // 4. Standalone executable header page (no MH_DYLIB_IN_CACHE) keeps Apple's words and bumps header_pages.
        let mut exec_page = [0xd503_201fu32; 1024];
        exec_page[0] = 0xfeed_facf;
        exec_page[1] = 0x0100_000c;
        exec_page[2] = 0x8000_0002;
        exec_page[3] = 2; // MH_EXECUTE
        exec_page[5] = 0x200;
        exec_page[6] = 0x0020_0085;
        exec_page[512] = 0xd65f_0bff; // retaa
        let before_exec = stats();
        assert_eq!(user_text_fixup(0x8_8430_0000, &mut exec_page), 0);
        assert_eq!(exec_page[512], 0xd65f_0bff);
        assert_eq!(stats().header_pages - before_exec.header_pages, 1);

        clear_patch_table();
    }

    #[test]
    fn telemetry_formats_stub_fast_and_dsc_header_counts() {
        let base = Stats::ZERO;
        let after = Stats {
            dsc_header_pages: 412,
            stub_fast: StubFastStats {
                pac: 12,
                lse: 34,
                rcpc: 0,
                fp16: 5,
                sample_pc: 0x1_a165_0818,
                sample_insn: 0xdac1_1950,
                by_pc: [0; 4],
            },
            ..Stats::ZERO
        };
        assert_eq!(
            format_delta(after, base, 60).as_deref(),
            Some(
                "non-pac-emu: 60 s: +0 emulated (+0 pac, +0 lse, +0 rcpc, +0 faults; total 0), \
                 +51 stub-fast (+12 pac, +34 lse, +0 rcpc, +5 fp16; sample pc 0x1a1650818 insn 0xdac11950), \
                 +412 dsc-header pages lowered"
            )
        );
        // The `by last pc` split, as deltas, inside the stub-fast group.
        let earlier = Stats { stub_fast: StubFastStats { by_pc: [7, 30, 9, 5], ..StubFastStats::ZERO }, ..Stats::ZERO };
        let later = Stats { stub_fast: StubFastStats { by_pc: [8, 70, 9, 6], ..after.stub_fast }, ..after };
        assert_eq!(
            format_delta(later, earlier, 60).as_deref(),
            Some(
                "non-pac-emu: 60 s: +0 emulated (+0 pac, +0 lse, +0 rcpc, +0 faults; total 0), \
                 +51 stub-fast (+12 pac, +34 lse, +0 rcpc, +5 fp16; sample pc 0x1a1650818 insn 0xdac11950; by last pc \
                 +1 fips, +40 dsc, +0 exec header, +1 other), +412 dsc-header pages lowered"
            )
        );
    }
}
