// SPDX-License-Identifier: MIT
//! Compact, deterministic binary runtime page-patch sidecar table (`A64T` v1) for `xnuhost` on ARMv8.0 hosts without
//! hardware PAC/LSE/RCpc/FP16.
//!
//! `xnuhost` loads this table once at boot and patches executable pages in RAM after XNU's code-signature check,
//! keeping Apple's sealed APFS disk images (`os.img`/`systemos.img`) and AMFI/trust-cache verification untouched.
//!
//! ## Exact binary format (`A64T` v1, little-endian throughout)
//!
//! ### Header (64 bytes, offset `0x00..0x40`)
//! - `0x00..0x04`: `magic = *b"A64T"`
//! - `0x04..0x08`: `version = 1u32`
//! - `0x08..0x0c`: `flags = 0u32`
//! - `0x0c..0x10`: `page_size = 4096u32`
//! - `0x10..0x18`: `shared_region_start: u64` (from `Cache.shared_region_start`, or `0`)
//! - `0x18..0x20`: `shared_region_size: u64` (from `Cache.shared_region_size`, or `0`)
//! - `0x20..0x28`: `max_slide: u64` (from `Cache.max_slide`, or `0`)
//! - `0x28..0x2c`: `hash_page_count: u32`
//! - `0x2c..0x30`: `zero_page_count: u32`
//! - `0x30..0x34`: `total_edits: u32`
//! - `0x34..0x38`: `total_zero_words: u32`
//! - `0x38..0x40`: `payload_offset: u64` (`64 + hash_page_count * 48 + zero_page_count * 16`)
//!
//! ### Section 1: `HashPageEntry` array (`0x40`, `hash_page_count * 48` bytes)
//! Sorted strictly ascending by `sha256`, no duplicate `sha256` keys:
//! - `0x00..0x20`: `sha256: [u8; 32]` (SHA-256 of the original 4096-byte Apple page)
//! - `0x20..0x28`: `unslid_va: u64` (4 KiB-aligned unslid VA in dyld shared cache, or `0` if deduplicated/standalone Mach-O)
//! - `0x28..0x2c`: `edit_offset: u32` (index into `WordEdit` array in units of 12-byte `WordEdit`s)
//! - `0x2c..0x2e`: `edit_count: u16` (`1..=1024`)
//! - `0x2e..0x30`: `page_flags: u16` (bit 0 = `FLAG_UNIQUE_DSC_VA`, bit 1 = `FLAG_HAS_TRAMPOLINE`)
//!
//! ### Section 2: `ZeroPageEntry` array (`0x40 + hash_page_count * 48`, `zero_page_count * 16` bytes)
//! Sorted strictly ascending by `unslid_va`:
//! - `0x00..0x08`: `unslid_va: u64` (4 KiB-aligned unslid VA of an all-zero 4096-byte slack page in dyld shared cache)
//! - `0x08..0x0c`: `word_offset: u32` (index into `ZeroWord` array in units of 8-byte `ZeroWord`s)
//! - `0x0c..0x0e`: `word_count: u16` (`1..=1024`)
//! - `0x0e..0x10`: `reserved: u16` (`0`)
//!
//! ### Section 3: Payload (`payload_offset`)
//! - **Hash Edit Array** (`total_edits * 12` bytes):
//!   `word_idx: u16` (`0..1024`, sorted strictly ascending within each page), `reserved: u16` (`0`),
//!   `expected_old: u32`, `new_word: u32`
//! - **Zero Word Array** (`total_zero_words * 8` bytes, at `payload_offset + total_edits * 12`):
//!   `word_idx: u16` (`0..1024`, sorted strictly ascending within each page), `reserved: u16` (`0`),
//!   `new_word: u32` (`expected_old` is implicitly `0`)

use crate::a64::{NOP, RET};
use anyhow::{anyhow, bail, Context, Result};
use sha2::{Digest, Sha256};
use std::collections::{BTreeMap, HashMap};
use std::fs::{self, File};
use std::io::{BufWriter, Write};
use std::path::Path;

pub const MAGIC: [u8; 4] = *b"A64T";
pub const VERSION: u32 = 1;
pub const PAGE_SIZE: u32 = 4096;
pub const WORDS_PER_PAGE: usize = (PAGE_SIZE as usize) / 4;

pub const HEADER_SIZE: usize = 64;
pub const HASH_PAGE_ENTRY_SIZE: usize = 48;
pub const ZERO_PAGE_ENTRY_SIZE: usize = 16;
pub const WORD_EDIT_SIZE: usize = 12;
pub const ZERO_WORD_SIZE: usize = 8;

/// `unslid_va` is a unique dyld shared cache page VA valid for runtime slide detection.
pub const FLAG_UNIQUE_DSC_VA: u16 = 1 << 0;
/// Page contains zero-slack trampoline or stub code words.
pub const FLAG_HAS_TRAMPOLINE: u16 = 1 << 1;
const KNOWN_PAGE_FLAGS: u16 = FLAG_UNIQUE_DSC_VA | FLAG_HAS_TRAMPOLINE;

/// `MH_MAGIC_64` and `CPU_TYPE_ARM64`: first two words of an arm64/arm64e Mach-O header.
pub const MH_MAGIC_64: u32 = 0xfeed_facf;
pub const CPU_TYPE_ARM64: u32 = 0x0100_000c;
/// `MH_DYLIB` (`mach_header_64.filetype`, bytes 12..16).
pub const MH_DYLIB: u32 = 6;
/// `MH_DYLIB_IN_CACHE` (bit 31 of `mach_header_64.flags`, bytes 24..28).
pub const MH_DYLIB_IN_CACHE: u32 = 0x8000_0000;
/// iOS code-signing page size (16 KiB).
pub const CS_PAGE_BYTES: u64 = 16 << 10;

/// Exact mirror of `xh_core::insn::non_pac_one_word_page_safe` (`runtime/core/src/insn.rs:221-273`).
///
/// `xnuhost`'s `user_text_fixup` already applies these high-specificity (>=20 fixed bits) 1-word rewrites on every
/// non-protected, non-header executable page.
#[inline]
pub fn non_pac_one_word_page_safe(w: u32) -> Option<u32> {
    // 1. ARMv8.3 PAC 1-source data-processing (pacia..xpacd): identity -> NOP.
    if w & 0xffff_0000 == 0xdac1_0000 {
        let opcode = (w >> 10) & 0x3f;
        let rn = (w >> 5) & 31;
        if opcode < 18 && (opcode < 8 || rn == 31) {
            return Some(NOP);
        }
        return None;
    }
    // 2. RETAA / RETAB -> RET.
    if w == 0xd65f_0bff || w == 0xd65f_0fff {
        return Some(RET);
    }
    // 3. BRAAZ / BRABZ / BLRAAZ / BLRABZ / BRAA / BRAB / BLRAA / BLRAB -> BR / BLR Xn.
    if (w & 0xffff_fc1f) == 0xd61f_081f
        || (w & 0xffff_fc1f) == 0xd61f_0c1f
        || (w & 0xffff_fc00) == 0xd71f_0800
        || (w & 0xffff_fc00) == 0xd71f_0c00
    {
        let rn = (w >> 5) & 31;
        return (rn != 31).then_some(0xd61f_0000 | (rn << 5));
    }
    if (w & 0xffff_fc1f) == 0xd63f_081f
        || (w & 0xffff_fc1f) == 0xd63f_0c1f
        || (w & 0xffff_fc00) == 0xd73f_0800
        || (w & 0xffff_fc00) == 0xd73f_0c00
    {
        let rn = (w >> 5) & 31;
        return (rn != 31).then_some(0xd63f_0000 | (rn << 5));
    }
    // 4. ARMv8.3 RCpc LDAPR{B,H} -> ARMv8.0 RCsc LDAR{B,H}.
    if w & 0x3fff_fc00 == 0x38bf_c000 {
        return Some((w & 0xc000_03ff) | 0x08df_fc00);
    }
    // 5. ARMv8.1 LORegion LDLAR{B,H} / STLLR{B,H} -> LDAR / STLR (set bit 15).
    if (w & 0x3fff_fc00) == 0x08df_7c00 || (w & 0x3fff_fc00) == 0x089f_7c00 {
        return Some(w | (1 << 15));
    }
    // 6. ARMv8.2 DPB DC CVAP -> DC CVAC.
    if w & 0xffff_ffe0 == 0xd50b_7c20 {
        return Some(0xd50b_7a20 | (w & 31));
    }
    // 7. ARMv8.4 DIT: msr DIT, #imm / msr DIT, xN -> NOP; mrs xN, DIT -> mov xN, #0 (or NOP for xzr).
    if w == 0xd503_415f || w == 0xd503_405f || (w & 0xffff_ffe0) == 0xd51b_42a0 {
        return Some(NOP);
    }
    if w & 0xffff_ffe0 == 0xd53b_42a0 {
        let rt = w & 31;
        return Some(if rt == 31 { NOP } else { 0xd280_0000 | rt });
    }
    None
}

/// Returns `true` iff `xnuhost`'s `non_pac_one_word_page_safe(old)` already produces `Some(new)`.
///
/// Such edits are omitted from the `A64T` runtime table to keep it compact (~20-30 MiB instead of ~300 MiB).
#[inline]
pub fn is_page_safe_one_word(old: u32, new: u32) -> bool {
    non_pac_one_word_page_safe(old) == Some(new)
}

/// Returns `true` iff `page` starts with an arm64/arm64e 64-bit Mach-O header (`MH_MAGIC_64`, `CPU_TYPE_ARM64`).
#[inline]
pub fn is_macho_header_page(page: &[u8]) -> bool {
    page.len() >= 8
        && u32::from_le_bytes(page[0..4].try_into().unwrap()) == MH_MAGIC_64
        && u32::from_le_bytes(page[4..8].try_into().unwrap()) == CPU_TYPE_ARM64
}

/// Returns `true` iff `page` begins with a dyld shared-cache dylib header (`MH_DYLIB` + `MH_DYLIB_IN_CACHE`),
/// mirroring `xh_core::insn::is_dsc_dylib_header_page`.
#[inline]
pub fn is_dsc_dylib_header_page(page: &[u8]) -> bool {
    is_macho_header_page(page)
        && page.len() >= 28
        && u32::from_le_bytes(page[12..16].try_into().unwrap()) == MH_DYLIB
        && (u32::from_le_bytes(page[24..28].try_into().unwrap()) & MH_DYLIB_IN_CACHE) != 0
}

/// For a dyld shared-cache dylib header page ([`is_dsc_dylib_header_page`]), returns the first 32-bit word index
/// past `mach_header_64` and its load commands (`(32 + sizeofcmds).div_ceil(4)`, clamped to `page.len() / 4`).
/// Mirrors `xh_core::insn::dsc_dylib_header_end_word`.
#[inline]
pub fn dsc_dylib_header_end_word(page: &[u8]) -> Option<usize> {
    if !is_dsc_dylib_header_page(page) {
        return None;
    }
    let sizeofcmds = u64::from(u32::from_le_bytes(page[20..24].try_into().unwrap()));
    let end_bytes = 32u64.saturating_add(sizeofcmds);
    let max_words = (page.len() / 4) as u64;
    Some(end_bytes.div_ceil(4).min(max_words) as usize)
}

/// Signed header byte range of a standalone arm64/arm64e Mach-O: `(32 + sizeofcmds).div_ceil(16384) * 16384`.
/// Mirrors `xh_core::insn::macho_signed_header_bytes`.
#[inline]
pub fn macho_signed_header_bytes(head: &[u8]) -> Option<u64> {
    if !is_macho_header_page(head) || head.len() < 24 {
        return None;
    }
    let sizeofcmds = u64::from(u32::from_le_bytes(head[20..24].try_into().unwrap()));
    let end = 32u64.checked_add(sizeofcmds)?;
    Some(end.div_ceil(CS_PAGE_BYTES) * CS_PAGE_BYTES)
}

/// Returns `true` iff every byte in `page` is `0`.
#[inline]
pub fn is_all_zero(page: &[u8]) -> bool {
    let (chunks, tail) = page.as_chunks::<8>();
    chunks.iter().all(|c| u64::from_ne_bytes(*c) == 0) && tail.iter().all(|&b| b == 0)
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct WordEdit {
    pub word_idx: u16,
    pub expected_old: u32,
    pub new_word: u32,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ZeroWord {
    pub word_idx: u16,
    pub new_word: u32,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct HashPage {
    pub sha256: [u8; 32],
    pub unslid_va: u64,
    pub page_flags: u16,
    pub edits: Vec<WordEdit>,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ZeroPage {
    pub unslid_va: u64,
    pub words: Vec<ZeroWord>,
}

#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct RuntimeTable {
    pub shared_region_start: u64,
    pub shared_region_size: u64,
    pub max_slide: u64,
    pub hash_pages: Vec<HashPage>,
    pub zero_pages: Vec<ZeroPage>,
}

#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct BuildStats {
    pub hash_pages: u64,
    pub zero_pages: u64,
    pub total_edits: u64,
    pub total_zero_words: u64,
    pub filtered_page_safe_edits: u64,
    pub fips_pages_excluded: u64,
    pub header_pages_excluded: u64,
    pub dedup_hash_pages: u64,
    pub skipped_hash_collisions: u64,
    pub dropped_trampoline_pages: u64,
    pub output_bytes: u64,
}

enum HashSlot {
    Active { page: HashPage, count: u32 },
    Collision { count: u32 },
}

/// Incremental builder that deduplicates identical non-zero pages, drops conflicting SHA-256 collisions,
/// validates per-page word-index invariants, and produces a canonical sorted [`RuntimeTable`].
#[derive(Default)]
pub struct TableBuilder {
    shared_region_start: u64,
    shared_region_size: u64,
    max_slide: u64,
    hash_entries: HashMap<[u8; 32], HashSlot>,
    zero_entries: BTreeMap<u64, Vec<ZeroWord>>,
    stats: BuildStats,
}

impl TableBuilder {
    pub fn new() -> Self {
        Self::default()
    }

    pub fn set_shared_region(&mut self, start: u64, size: u64, max_slide: u64) {
        self.shared_region_start = start;
        self.shared_region_size = size;
        self.max_slide = max_slide;
    }

    pub fn add_excluded_counts(&mut self, fips_pages: u64, header_pages: u64, filtered_page_safe: u64) {
        self.stats.fips_pages_excluded += fips_pages;
        self.stats.header_pages_excluded += header_pages;
        self.stats.filtered_page_safe_edits += filtered_page_safe;
    }

    /// Add one non-zero modified page keyed by `sha256` of its original 4096 bytes.
    ///
    /// - `unslid_va`: `Some(va)` for a 4 KiB-aligned dyld shared cache page VA, or `None` for standalone Mach-O pages.
    /// - `edits`: non-empty list of edits (will be sorted and validated for unique `word_idx < 1024`).
    /// - If another page with the same `sha256` was already added:
    ///   - identical edits -> merged into one entry with `FLAG_UNIQUE_DSC_VA` cleared and `unslid_va = 0`;
    ///   - differing edits -> both are dropped and counted in `skipped_hash_collisions`.
    pub fn add_hash_page(
        &mut self,
        sha256: [u8; 32],
        unslid_va: Option<u64>,
        mut edits: Vec<WordEdit>,
        has_trampoline: bool,
    ) -> Result<()> {
        if edits.is_empty() || edits.len() > WORDS_PER_PAGE {
            bail!("hash page edit count {} out of range 1..={WORDS_PER_PAGE}", edits.len());
        }
        if let Some(va) = unslid_va {
            if va == 0 || (va & (u64::from(PAGE_SIZE) - 1)) != 0 {
                bail!("hash page unslid_va {va:#x} must be non-zero and 4 KiB-aligned");
            }
        }
        edits.sort_unstable_by_key(|e| e.word_idx);
        validate_word_edits(&edits)?;

        match self.hash_entries.get_mut(&sha256) {
            None => {
                let mut page_flags = 0u16;
                let va = match unslid_va {
                    Some(v) => {
                        page_flags |= FLAG_UNIQUE_DSC_VA;
                        v
                    }
                    None => 0,
                };
                if has_trampoline {
                    page_flags |= FLAG_HAS_TRAMPOLINE;
                }
                self.hash_entries.insert(
                    sha256,
                    HashSlot::Active { page: HashPage { sha256, unslid_va: va, page_flags, edits }, count: 1 },
                );
            }
            Some(slot) => match slot {
                HashSlot::Active { page, count } => {
                    if page.edits == edits {
                        page.page_flags &= !FLAG_UNIQUE_DSC_VA;
                        page.unslid_va = 0;
                        if has_trampoline {
                            page.page_flags |= FLAG_HAS_TRAMPOLINE;
                        }
                        *count += 1;
                        self.stats.dedup_hash_pages += 1;
                    } else {
                        let prev_count = *count;
                        let prev_has_tramp = (page.page_flags & FLAG_HAS_TRAMPOLINE) != 0;
                        self.stats.dedup_hash_pages -= u64::from(prev_count - 1);
                        self.stats.skipped_hash_collisions += u64::from(prev_count + 1);
                        if prev_has_tramp || has_trampoline {
                            self.stats.dropped_trampoline_pages += 1;
                        }
                        *slot = HashSlot::Collision { count: prev_count + 1 };
                    }
                }
                HashSlot::Collision { count } => {
                    *count += 1;
                    self.stats.skipped_hash_collisions += 1;
                    if has_trampoline {
                        self.stats.dropped_trampoline_pages += 1;
                    }
                }
            },
        }
        Ok(())
    }

    /// Record that a modified non-zero page with `sha256` collides with an unmodified executable page elsewhere in the
    /// same input (meaning its edits cannot safely be applied by hash lookup). Any existing entry for `sha256` is
    /// dropped and counted in `skipped_hash_collisions`.
    pub fn record_unmodified_collision(&mut self, sha256: [u8; 32], has_trampoline: bool) {
        match self.hash_entries.get_mut(&sha256) {
            None => {
                self.hash_entries.insert(sha256, HashSlot::Collision { count: 1 });
                self.stats.skipped_hash_collisions += 1;
                if has_trampoline {
                    self.stats.dropped_trampoline_pages += 1;
                }
            }
            Some(slot) => match slot {
                HashSlot::Active { page, count } => {
                    let prev_count = *count;
                    let prev_has_tramp = (page.page_flags & FLAG_HAS_TRAMPOLINE) != 0;
                    self.stats.dedup_hash_pages -= u64::from(prev_count - 1);
                    self.stats.skipped_hash_collisions += u64::from(prev_count + 1);
                    if prev_has_tramp || has_trampoline {
                        self.stats.dropped_trampoline_pages += 1;
                    }
                    *slot = HashSlot::Collision { count: prev_count + 1 };
                }
                HashSlot::Collision { count } => {
                    *count += 1;
                    self.stats.skipped_hash_collisions += 1;
                    if has_trampoline {
                        self.stats.dropped_trampoline_pages += 1;
                    }
                }
            },
        }
    }

    /// Add one all-zero 4 KiB dyld shared cache slack page keyed by its 4 KiB-aligned `unslid_va`.
    pub fn add_zero_page(&mut self, unslid_va: u64, mut words: Vec<ZeroWord>) -> Result<()> {
        if (unslid_va & (u64::from(PAGE_SIZE) - 1)) != 0 {
            bail!("zero page unslid_va {unslid_va:#x} is not 4 KiB-aligned");
        }
        if words.is_empty() || words.len() > WORDS_PER_PAGE {
            bail!("zero page word count {} out of range 1..={WORDS_PER_PAGE}", words.len());
        }
        words.sort_unstable_by_key(|w| w.word_idx);
        validate_zero_words(&words)?;
        if self.zero_entries.contains_key(&unslid_va) {
            bail!("duplicate zero-slack page at unslid_va {unslid_va:#x}");
        }
        self.zero_entries.insert(unslid_va, words);
        Ok(())
    }

    pub fn build(mut self) -> Result<(RuntimeTable, BuildStats)> {
        let mut hash_pages: Vec<HashPage> = Vec::with_capacity(self.hash_entries.len());
        for (_, slot) in self.hash_entries {
            if let HashSlot::Active { page, .. } = slot {
                hash_pages.push(page);
            }
        }
        hash_pages.sort_unstable_by_key(|p| p.sha256);

        let zero_pages: Vec<ZeroPage> =
            self.zero_entries.into_iter().map(|(unslid_va, words)| ZeroPage { unslid_va, words }).collect();

        let table = RuntimeTable {
            shared_region_start: self.shared_region_start,
            shared_region_size: self.shared_region_size,
            max_slide: self.max_slide,
            hash_pages,
            zero_pages,
        };
        table.validate()?;

        self.stats.hash_pages = table.hash_pages.len() as u64;
        self.stats.zero_pages = table.zero_pages.len() as u64;
        self.stats.total_edits = table.total_edits() as u64;
        self.stats.total_zero_words = table.total_zero_words() as u64;
        self.stats.output_bytes = table.encoded_size() as u64;
        Ok((table, self.stats))
    }
}

fn validate_word_edits(edits: &[WordEdit]) -> Result<()> {
    if edits.is_empty() || edits.len() > WORDS_PER_PAGE {
        bail!("edit_count {} out of range 1..={WORDS_PER_PAGE}", edits.len());
    }
    let mut prev: Option<u16> = None;
    for e in edits {
        if usize::from(e.word_idx) >= WORDS_PER_PAGE {
            bail!("word_idx {} out of range 0..{WORDS_PER_PAGE}", e.word_idx);
        }
        if let Some(p) = prev {
            if e.word_idx <= p {
                bail!("word_idx not strictly ascending ({p} then {})", e.word_idx);
            }
        }
        prev = Some(e.word_idx);
    }
    Ok(())
}

fn validate_zero_words(words: &[ZeroWord]) -> Result<()> {
    if words.is_empty() || words.len() > WORDS_PER_PAGE {
        bail!("word_count {} out of range 1..={WORDS_PER_PAGE}", words.len());
    }
    let mut prev: Option<u16> = None;
    for w in words {
        if usize::from(w.word_idx) >= WORDS_PER_PAGE {
            bail!("word_idx {} out of range 0..{WORDS_PER_PAGE}", w.word_idx);
        }
        if let Some(p) = prev {
            if w.word_idx <= p {
                bail!("word_idx not strictly ascending ({p} then {})", w.word_idx);
            }
        }
        prev = Some(w.word_idx);
    }
    Ok(())
}

impl RuntimeTable {
    pub fn total_edits(&self) -> usize {
        self.hash_pages.iter().map(|p| p.edits.len()).sum()
    }

    pub fn total_zero_words(&self) -> usize {
        self.zero_pages.iter().map(|p| p.words.len()).sum()
    }

    pub fn payload_offset(&self) -> u64 {
        HEADER_SIZE as u64
            + (self.hash_pages.len() as u64) * (HASH_PAGE_ENTRY_SIZE as u64)
            + (self.zero_pages.len() as u64) * (ZERO_PAGE_ENTRY_SIZE as u64)
    }

    pub fn encoded_size(&self) -> usize {
        self.payload_offset() as usize + self.total_edits() * WORD_EDIT_SIZE + self.total_zero_words() * ZERO_WORD_SIZE
    }

    /// Validate all `A64T` v1 structural and ordering invariants.
    pub fn validate(&self) -> Result<()> {
        let _ = u32::try_from(self.hash_pages.len()).context("hash_page_count overflows u32")?;
        let _ = u32::try_from(self.zero_pages.len()).context("zero_page_count overflows u32")?;
        let _ = u32::try_from(self.total_edits()).context("total_edits overflows u32")?;
        let _ = u32::try_from(self.total_zero_words()).context("total_zero_words overflows u32")?;

        let mut prev_sha: Option<[u8; 32]> = None;
        for p in &self.hash_pages {
            if let Some(prev) = prev_sha {
                if p.sha256 <= prev {
                    bail!("hash_pages not strictly ascending by sha256");
                }
            }
            prev_sha = Some(p.sha256);
            if (p.page_flags & !KNOWN_PAGE_FLAGS) != 0 {
                bail!("unknown page_flags {:#x}", p.page_flags);
            }
            if (p.unslid_va & (u64::from(PAGE_SIZE) - 1)) != 0 {
                bail!("hash page unslid_va {:#x} not 4 KiB-aligned", p.unslid_va);
            }
            if (p.page_flags & FLAG_UNIQUE_DSC_VA) != 0 && p.unslid_va == 0 {
                bail!("FLAG_UNIQUE_DSC_VA set with unslid_va == 0");
            }
            if (p.page_flags & FLAG_UNIQUE_DSC_VA) == 0 && p.unslid_va != 0 {
                bail!("FLAG_UNIQUE_DSC_VA clear with non-zero unslid_va {:#x}", p.unslid_va);
            }
            validate_word_edits(&p.edits)?;
        }

        let mut prev_va: Option<u64> = None;
        for z in &self.zero_pages {
            if (z.unslid_va & (u64::from(PAGE_SIZE) - 1)) != 0 {
                bail!("zero page unslid_va {:#x} not 4 KiB-aligned", z.unslid_va);
            }
            if let Some(prev) = prev_va {
                if z.unslid_va <= prev {
                    bail!("zero_pages not strictly ascending by unslid_va");
                }
            }
            prev_va = Some(z.unslid_va);
            validate_zero_words(&z.words)?;
        }
        Ok(())
    }

    /// Write the `A64T` v1 binary table to `w`, returning total bytes written.
    pub fn write_to<W: Write>(&self, w: &mut W) -> Result<usize> {
        self.validate()?;
        let hash_page_count = u32::try_from(self.hash_pages.len())?;
        let zero_page_count = u32::try_from(self.zero_pages.len())?;
        let total_edits = u32::try_from(self.total_edits())?;
        let total_zero_words = u32::try_from(self.total_zero_words())?;
        let payload_offset = self.payload_offset();

        // Header (64 bytes)
        let mut hdr = [0u8; HEADER_SIZE];
        hdr[0x00..0x04].copy_from_slice(&MAGIC);
        hdr[0x04..0x08].copy_from_slice(&VERSION.to_le_bytes());
        hdr[0x08..0x0c].copy_from_slice(&0u32.to_le_bytes());
        hdr[0x0c..0x10].copy_from_slice(&PAGE_SIZE.to_le_bytes());
        hdr[0x10..0x18].copy_from_slice(&self.shared_region_start.to_le_bytes());
        hdr[0x18..0x20].copy_from_slice(&self.shared_region_size.to_le_bytes());
        hdr[0x20..0x28].copy_from_slice(&self.max_slide.to_le_bytes());
        hdr[0x28..0x2c].copy_from_slice(&hash_page_count.to_le_bytes());
        hdr[0x2c..0x30].copy_from_slice(&zero_page_count.to_le_bytes());
        hdr[0x30..0x34].copy_from_slice(&total_edits.to_le_bytes());
        hdr[0x34..0x38].copy_from_slice(&total_zero_words.to_le_bytes());
        hdr[0x38..0x40].copy_from_slice(&payload_offset.to_le_bytes());
        w.write_all(&hdr)?;

        // Section 1: HashPageEntry array (48 bytes each)
        let mut edit_cursor = 0u32;
        for p in &self.hash_pages {
            let mut rec = [0u8; HASH_PAGE_ENTRY_SIZE];
            rec[0x00..0x20].copy_from_slice(&p.sha256);
            rec[0x20..0x28].copy_from_slice(&p.unslid_va.to_le_bytes());
            rec[0x28..0x2c].copy_from_slice(&edit_cursor.to_le_bytes());
            rec[0x2c..0x2e].copy_from_slice(&(p.edits.len() as u16).to_le_bytes());
            rec[0x2e..0x30].copy_from_slice(&p.page_flags.to_le_bytes());
            w.write_all(&rec)?;
            edit_cursor += p.edits.len() as u32;
        }
        debug_assert_eq!(edit_cursor, total_edits);

        // Section 2: ZeroPageEntry array (16 bytes each)
        let mut zero_cursor = 0u32;
        for z in &self.zero_pages {
            let mut rec = [0u8; ZERO_PAGE_ENTRY_SIZE];
            rec[0x00..0x08].copy_from_slice(&z.unslid_va.to_le_bytes());
            rec[0x08..0x0c].copy_from_slice(&zero_cursor.to_le_bytes());
            rec[0x0c..0x0e].copy_from_slice(&(z.words.len() as u16).to_le_bytes());
            rec[0x0e..0x10].copy_from_slice(&0u16.to_le_bytes());
            w.write_all(&rec)?;
            zero_cursor += z.words.len() as u32;
        }
        debug_assert_eq!(zero_cursor, total_zero_words);

        // Section 3a: Hash Edit Array (12 bytes each)
        for p in &self.hash_pages {
            for e in &p.edits {
                let mut rec = [0u8; WORD_EDIT_SIZE];
                rec[0x00..0x02].copy_from_slice(&e.word_idx.to_le_bytes());
                rec[0x02..0x04].copy_from_slice(&0u16.to_le_bytes());
                rec[0x04..0x08].copy_from_slice(&e.expected_old.to_le_bytes());
                rec[0x08..0x0c].copy_from_slice(&e.new_word.to_le_bytes());
                w.write_all(&rec)?;
            }
        }

        // Section 3b: Zero Word Array (8 bytes each)
        for z in &self.zero_pages {
            for zw in &z.words {
                let mut rec = [0u8; ZERO_WORD_SIZE];
                rec[0x00..0x02].copy_from_slice(&zw.word_idx.to_le_bytes());
                rec[0x02..0x04].copy_from_slice(&0u16.to_le_bytes());
                rec[0x04..0x08].copy_from_slice(&zw.new_word.to_le_bytes());
                w.write_all(&rec)?;
            }
        }

        Ok(self.encoded_size())
    }

    pub fn to_bytes(&self) -> Result<Vec<u8>> {
        let mut buf = Vec::with_capacity(self.encoded_size());
        let written = self.write_to(&mut buf)?;
        debug_assert_eq!(written, buf.len());
        Ok(buf)
    }

    /// Write the table atomically to `path` (creates parent directories if needed).
    pub fn write_file(&self, path: &Path) -> Result<u64> {
        if let Some(parent) = path.parent() {
            if !parent.as_os_str().is_empty() {
                fs::create_dir_all(parent).with_context(|| format!("create parent dir {}", parent.display()))?;
            }
        }
        let tmp_name = format!(
            ".{}.tmp.{}",
            path.file_name().and_then(|n| n.to_str()).unwrap_or("runtime-table"),
            std::process::id()
        );
        let tmp_path = path.with_file_name(tmp_name);
        let write_res = (|| -> Result<u64> {
            let file = File::create(&tmp_path).with_context(|| format!("create {}", tmp_path.display()))?;
            let mut bw = BufWriter::new(file);
            let n = self.write_to(&mut bw)?;
            bw.flush()?;
            bw.into_inner().map_err(|e| anyhow!("flush {}: {}", tmp_path.display(), e.error()))?.sync_all()?;
            Ok(n as u64)
        })();
        match write_res {
            Ok(n) => {
                fs::rename(&tmp_path, path)
                    .with_context(|| format!("rename {} -> {}", tmp_path.display(), path.display()))?;
                Ok(n)
            }
            Err(e) => {
                let _ = fs::remove_file(&tmp_path);
                Err(e)
            }
        }
    }

    /// Parse and strictly validate an `A64T` v1 binary table.
    pub fn from_bytes(data: &[u8]) -> Result<RuntimeTable> {
        if data.len() < HEADER_SIZE {
            bail!("A64T table too short: {} bytes (need at least {HEADER_SIZE})", data.len());
        }
        if data[0x00..0x04] != MAGIC {
            bail!("bad A64T magic: {:?}", &data[0x00..0x04]);
        }
        let version = read_u32(data, 0x04)?;
        if version != VERSION {
            bail!("unsupported A64T version {version} (expected {VERSION})");
        }
        let flags = read_u32(data, 0x08)?;
        if flags != 0 {
            bail!("unsupported A64T header flags {flags:#x}");
        }
        let page_size = read_u32(data, 0x0c)?;
        if page_size != PAGE_SIZE {
            bail!("unsupported A64T page_size {page_size} (expected {PAGE_SIZE})");
        }
        let shared_region_start = read_u64(data, 0x10)?;
        let shared_region_size = read_u64(data, 0x18)?;
        let max_slide = read_u64(data, 0x20)?;
        let hash_page_count = read_u32(data, 0x28)? as usize;
        let zero_page_count = read_u32(data, 0x2c)? as usize;
        let total_edits = read_u32(data, 0x30)? as usize;
        let total_zero_words = read_u32(data, 0x34)? as usize;
        let payload_offset = read_u64(data, 0x38)?;

        let hash_bytes = (hash_page_count as u64)
            .checked_mul(HASH_PAGE_ENTRY_SIZE as u64)
            .ok_or_else(|| anyhow!("hash section size overflow"))?;
        let zero_bytes = (zero_page_count as u64)
            .checked_mul(ZERO_PAGE_ENTRY_SIZE as u64)
            .ok_or_else(|| anyhow!("zero section size overflow"))?;
        let expected_payload_offset = (HEADER_SIZE as u64)
            .checked_add(hash_bytes)
            .and_then(|v| v.checked_add(zero_bytes))
            .ok_or_else(|| anyhow!("payload_offset overflow"))?;
        if payload_offset != expected_payload_offset {
            bail!("payload_offset {payload_offset:#x} != expected {expected_payload_offset:#x}");
        }

        let edits_bytes = (total_edits as u64)
            .checked_mul(WORD_EDIT_SIZE as u64)
            .ok_or_else(|| anyhow!("edits array size overflow"))?;
        let zero_words_bytes = (total_zero_words as u64)
            .checked_mul(ZERO_WORD_SIZE as u64)
            .ok_or_else(|| anyhow!("zero words array size overflow"))?;
        let expected_len = payload_offset
            .checked_add(edits_bytes)
            .and_then(|v| v.checked_add(zero_words_bytes))
            .ok_or_else(|| anyhow!("total table size overflow"))?;
        if data.len() as u64 != expected_len {
            bail!("A64T length {} != expected {expected_len}", data.len());
        }

        let edits_base = usize::try_from(payload_offset)?;
        let zero_words_base = edits_base + usize::try_from(edits_bytes)?;

        // Parse Section 1: HashPageEntry array
        let mut hash_pages = Vec::with_capacity(hash_page_count);
        for i in 0..hash_page_count {
            let off = HEADER_SIZE + i * HASH_PAGE_ENTRY_SIZE;
            let mut sha256 = [0u8; 32];
            sha256.copy_from_slice(&data[off..off + 0x20]);
            let unslid_va = read_u64(data, off + 0x20)?;
            let edit_offset = read_u32(data, off + 0x28)? as usize;
            let edit_count = read_u16(data, off + 0x2c)? as usize;
            let page_flags = read_u16(data, off + 0x2e)?;
            if edit_count == 0 || edit_count > WORDS_PER_PAGE {
                bail!("hash entry {i}: edit_count {edit_count} out of range 1..={WORDS_PER_PAGE}");
            }
            let edit_end =
                edit_offset.checked_add(edit_count).ok_or_else(|| anyhow!("hash entry {i}: edit_offset overflow"))?;
            if edit_end > total_edits {
                bail!("hash entry {i}: edit range {edit_offset}..{edit_end} exceeds total_edits {total_edits}");
            }
            let mut edits = Vec::with_capacity(edit_count);
            for k in edit_offset..edit_end {
                let eo = edits_base + k * WORD_EDIT_SIZE;
                let word_idx = read_u16(data, eo)?;
                let reserved = read_u16(data, eo + 2)?;
                if reserved != 0 {
                    bail!("WordEdit[{k}]: non-zero reserved {reserved:#x}");
                }
                let expected_old = read_u32(data, eo + 4)?;
                let new_word = read_u32(data, eo + 8)?;
                edits.push(WordEdit { word_idx, expected_old, new_word });
            }
            hash_pages.push(HashPage { sha256, unslid_va, page_flags, edits });
        }

        // Parse Section 2: ZeroPageEntry array
        let zero_sec_base = HEADER_SIZE + usize::try_from(hash_bytes)?;
        let mut zero_pages = Vec::with_capacity(zero_page_count);
        for i in 0..zero_page_count {
            let off = zero_sec_base + i * ZERO_PAGE_ENTRY_SIZE;
            let unslid_va = read_u64(data, off)?;
            let word_offset = read_u32(data, off + 0x08)? as usize;
            let word_count = read_u16(data, off + 0x0c)? as usize;
            let reserved = read_u16(data, off + 0x0e)?;
            if reserved != 0 {
                bail!("ZeroPageEntry[{i}]: non-zero reserved {reserved:#x}");
            }
            if word_count == 0 || word_count > WORDS_PER_PAGE {
                bail!("zero entry {i}: word_count {word_count} out of range 1..={WORDS_PER_PAGE}");
            }
            let word_end =
                word_offset.checked_add(word_count).ok_or_else(|| anyhow!("zero entry {i}: word_offset overflow"))?;
            if word_end > total_zero_words {
                bail!(
                    "zero entry {i}: word range {word_offset}..{word_end} exceeds total_zero_words {total_zero_words}"
                );
            }
            let mut words = Vec::with_capacity(word_count);
            for k in word_offset..word_end {
                let zo = zero_words_base + k * ZERO_WORD_SIZE;
                let word_idx = read_u16(data, zo)?;
                let w_reserved = read_u16(data, zo + 2)?;
                if w_reserved != 0 {
                    bail!("ZeroWord[{k}]: non-zero reserved {w_reserved:#x}");
                }
                let new_word = read_u32(data, zo + 4)?;
                words.push(ZeroWord { word_idx, new_word });
            }
            zero_pages.push(ZeroPage { unslid_va, words });
        }

        let table = RuntimeTable { shared_region_start, shared_region_size, max_slide, hash_pages, zero_pages };
        table.validate()?;
        Ok(table)
    }

    /// Binary search for a non-zero page by its original 4096-byte SHA-256.
    pub fn lookup_hash(&self, sha256: &[u8; 32]) -> Option<&HashPage> {
        self.hash_pages.binary_search_by_key(sha256, |p| p.sha256).ok().map(|i| &self.hash_pages[i])
    }

    /// Binary search for an all-zero dyld shared cache slack page by its 4 KiB-aligned `unslid_va`.
    pub fn lookup_zero(&self, unslid_va: u64) -> Option<&ZeroPage> {
        self.zero_pages.binary_search_by_key(&unslid_va, |p| p.unslid_va).ok().map(|i| &self.zero_pages[i])
    }

    /// Apply this table's patches to one original 4 KiB page (returns the number of words patched).
    ///
    /// Mirrors how `xnuhost` applies the sidecar table on an untouched Apple page before `non_pac_one_word_page_safe`.
    pub fn apply_to_page(&self, page: &mut [u32; WORDS_PER_PAGE], unslid_va: Option<u64>) -> Result<usize> {
        let mut raw = [0u8; PAGE_SIZE as usize];
        for (i, &w) in page.iter().enumerate() {
            raw[i * 4..i * 4 + 4].copy_from_slice(&w.to_le_bytes());
        }
        if is_all_zero(&raw) {
            let Some(va) = unslid_va else {
                return Ok(0);
            };
            let Some(zp) = self.lookup_zero(va) else {
                return Ok(0);
            };
            for zw in &zp.words {
                let idx = usize::from(zw.word_idx);
                if page[idx] != 0 {
                    bail!("zero page {va:#x} word {idx}: expected 0, found {:#x}", page[idx]);
                }
                page[idx] = zw.new_word;
            }
            return Ok(zp.words.len());
        }
        let sha: [u8; 32] = Sha256::digest(raw).into();
        let Some(hp) = self.lookup_hash(&sha) else {
            return Ok(0);
        };
        for e in &hp.edits {
            let idx = usize::from(e.word_idx);
            if page[idx] != e.expected_old {
                bail!("hash page word {idx}: expected {:#x}, found {:#x}", e.expected_old, page[idx]);
            }
            page[idx] = e.new_word;
        }
        Ok(hp.edits.len())
    }
}

fn read_u16(b: &[u8], off: usize) -> Result<u16> {
    let s = b.get(off..off + 2).ok_or_else(|| anyhow!("read u16 at {off:#x} out of range"))?;
    Ok(u16::from_le_bytes(s.try_into().unwrap()))
}

fn read_u32(b: &[u8], off: usize) -> Result<u32> {
    let s = b.get(off..off + 4).ok_or_else(|| anyhow!("read u32 at {off:#x} out of range"))?;
    Ok(u32::from_le_bytes(s.try_into().unwrap()))
}

fn read_u64(b: &[u8], off: usize) -> Result<u64> {
    let s = b.get(off..off + 8).ok_or_else(|| anyhow!("read u64 at {off:#x} out of range"))?;
    Ok(u64::from_le_bytes(s.try_into().unwrap()))
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::a64::{self, enc, Rules};

    fn words_to_bytes(words: &[u32; WORDS_PER_PAGE]) -> [u8; PAGE_SIZE as usize] {
        let mut out = [0u8; PAGE_SIZE as usize];
        for (i, &w) in words.iter().enumerate() {
            out[i * 4..i * 4 + 4].copy_from_slice(&w.to_le_bytes());
        }
        out
    }

    #[test]
    fn binary_layout_and_roundtrip() {
        let mut page_a = [0u32; WORDS_PER_PAGE];
        page_a[0] = 0xf820_2420; // ldraa x0, [x1, #16]
        page_a[5] = 0x88e0_fc41; // casal w0, w1, [x2]
        let sha_a: [u8; 32] = Sha256::digest(words_to_bytes(&page_a)).into();

        // Partially non-zero slack page (code at word 0, trampoline words in slack at words 512..514).
        let mut page_b = [0u32; WORDS_PER_PAGE];
        page_b[0] = 0xd65f_03c0; // ret
        let sha_b: [u8; 32] = Sha256::digest(words_to_bytes(&page_b)).into();

        let mut b = TableBuilder::new();
        b.set_shared_region(0x1_8000_0000, 0x1_8580_4000, 0x2000_0000);
        // Add intentionally out of word_idx order and out of unslid_va order to verify sorting.
        b.add_hash_page(
            sha_a,
            Some(0x1_8000_4000),
            vec![
                WordEdit { word_idx: 5, expected_old: 0x88e0_fc41, new_word: enc::bl_words(1024) },
                WordEdit { word_idx: 0, expected_old: 0xf820_2420, new_word: 0xf940_0820 },
            ],
            false,
        )
        .unwrap();
        b.add_hash_page(
            sha_b,
            Some(0x1_8000_8000),
            vec![
                WordEdit { word_idx: 513, expected_old: 0, new_word: RET },
                WordEdit { word_idx: 512, expected_old: 0, new_word: enc::sub_sp(a64::TRAMP_FRAME) },
            ],
            true,
        )
        .unwrap();
        b.add_zero_page(
            0x1_8001_0000,
            vec![
                ZeroWord { word_idx: 1, new_word: RET },
                ZeroWord { word_idx: 0, new_word: enc::sub_sp(a64::TRAMP_FRAME) },
            ],
        )
        .unwrap();
        b.add_zero_page(0x1_8000_c000, vec![ZeroWord { word_idx: 10, new_word: 0xf817_0ffe }]).unwrap();

        let (table, stats) = b.build().unwrap();
        assert_eq!(stats.hash_pages, 2);
        assert_eq!(stats.zero_pages, 2);
        assert_eq!(stats.total_edits, 4);
        assert_eq!(stats.total_zero_words, 3);

        // Verify strict ascending order of hash_pages by sha256 and zero_pages by unslid_va.
        assert!(table.hash_pages[0].sha256 < table.hash_pages[1].sha256);
        assert_eq!(table.zero_pages[0].unslid_va, 0x1_8000_c000);
        assert_eq!(table.zero_pages[1].unslid_va, 0x1_8001_0000);

        let bytes = table.to_bytes().unwrap();
        let expected_payload = (HEADER_SIZE + 2 * HASH_PAGE_ENTRY_SIZE + 2 * ZERO_PAGE_ENTRY_SIZE) as u64;
        let expected_total = expected_payload as usize + 4 * WORD_EDIT_SIZE + 3 * ZERO_WORD_SIZE;
        assert_eq!(bytes.len(), expected_total);
        assert_eq!(stats.output_bytes as usize, expected_total);

        // Verify exact byte-level header contract.
        assert_eq!(&bytes[0x00..0x04], b"A64T");
        assert_eq!(read_u32(&bytes, 0x04).unwrap(), 1);
        assert_eq!(read_u32(&bytes, 0x08).unwrap(), 0);
        assert_eq!(read_u32(&bytes, 0x0c).unwrap(), 4096);
        assert_eq!(read_u64(&bytes, 0x10).unwrap(), 0x1_8000_0000);
        assert_eq!(read_u64(&bytes, 0x18).unwrap(), 0x1_8580_4000);
        assert_eq!(read_u64(&bytes, 0x20).unwrap(), 0x2000_0000);
        assert_eq!(read_u32(&bytes, 0x28).unwrap(), 2);
        assert_eq!(read_u32(&bytes, 0x2c).unwrap(), 2);
        assert_eq!(read_u32(&bytes, 0x30).unwrap(), 4);
        assert_eq!(read_u32(&bytes, 0x34).unwrap(), 3);
        assert_eq!(read_u64(&bytes, 0x38).unwrap(), expected_payload);

        // Verify section 1 offsets & fields.
        assert_eq!(read_u32(&bytes, 0x40 + 0x28).unwrap(), 0); // first entry edit_offset
        assert_eq!(read_u16(&bytes, 0x40 + 0x2c).unwrap(), 2); // first entry edit_count
        assert_eq!(read_u32(&bytes, 0x40 + 48 + 0x28).unwrap(), 2); // second entry edit_offset
        assert_eq!(read_u16(&bytes, 0x40 + 48 + 0x2c).unwrap(), 2); // second entry edit_count

        // Verify section 2 offsets & fields.
        let z0 = HEADER_SIZE + 2 * HASH_PAGE_ENTRY_SIZE;
        assert_eq!(read_u64(&bytes, z0).unwrap(), 0x1_8000_c000);
        assert_eq!(read_u32(&bytes, z0 + 0x08).unwrap(), 0);
        assert_eq!(read_u16(&bytes, z0 + 0x0c).unwrap(), 1);
        assert_eq!(read_u16(&bytes, z0 + 0x0e).unwrap(), 0);
        assert_eq!(read_u64(&bytes, z0 + 16).unwrap(), 0x1_8001_0000);
        assert_eq!(read_u32(&bytes, z0 + 16 + 0x08).unwrap(), 1);
        assert_eq!(read_u16(&bytes, z0 + 16 + 0x0c).unwrap(), 2);
        assert_eq!(read_u16(&bytes, z0 + 16 + 0x0e).unwrap(), 0);

        // Verify section 3 payload offsets: Hash Edit Array then Zero Word Array.
        let zero_arr_off = expected_payload as usize + 4 * WORD_EDIT_SIZE;
        assert_eq!(read_u16(&bytes, zero_arr_off).unwrap(), 10);
        assert_eq!(read_u16(&bytes, zero_arr_off + 2).unwrap(), 0);
        assert_eq!(read_u32(&bytes, zero_arr_off + 4).unwrap(), 0xf817_0ffe);
        assert_eq!(read_u16(&bytes, zero_arr_off + 8).unwrap(), 0);
        assert_eq!(read_u32(&bytes, zero_arr_off + 12).unwrap(), enc::sub_sp(a64::TRAMP_FRAME));

        // Parse roundtrip.
        let parsed = RuntimeTable::from_bytes(&bytes).unwrap();
        assert_eq!(parsed, table);

        // Check flags preserved.
        let ha = parsed.lookup_hash(&sha_a).unwrap();
        assert_eq!(ha.page_flags, FLAG_UNIQUE_DSC_VA);
        assert_eq!(ha.unslid_va, 0x1_8000_4000);
        let hb = parsed.lookup_hash(&sha_b).unwrap();
        assert_eq!(hb.page_flags, FLAG_UNIQUE_DSC_VA | FLAG_HAS_TRAMPOLINE);
        assert_eq!(hb.unslid_va, 0x1_8000_8000);

        // Apply to pages and verify patched words.
        let mut sim_a = page_a;
        assert_eq!(parsed.apply_to_page(&mut sim_a, Some(0x1_8000_4000)).unwrap(), 2);
        assert_eq!(sim_a[0], 0xf940_0820);
        assert_eq!(sim_a[5], enc::bl_words(1024));

        let mut sim_b = page_b;
        assert_eq!(parsed.apply_to_page(&mut sim_b, Some(0x1_8000_8000)).unwrap(), 2);
        assert_eq!(sim_b[512], enc::sub_sp(a64::TRAMP_FRAME));
        assert_eq!(sim_b[513], RET);

        let mut sim_z = [0u32; WORDS_PER_PAGE];
        assert_eq!(parsed.apply_to_page(&mut sim_z, Some(0x1_8001_0000)).unwrap(), 2);
        assert_eq!(sim_z[0], enc::sub_sp(a64::TRAMP_FRAME));
        assert_eq!(sim_z[1], RET);
    }

    #[test]
    fn dedup_identical_and_skip_conflicting_hash_collisions() {
        let sha_same = [0x11u8; 32];
        let sha_conflict = [0x22u8; 32];
        let sha_unique = [0x33u8; 32];

        let edits_1 = vec![WordEdit { word_idx: 3, expected_old: 0x9ac0_3020, new_word: 0xd280_0000 }];
        let edits_2 = vec![WordEdit { word_idx: 3, expected_old: 0x9ac0_3020, new_word: 0xd280_0001 }];

        let mut b = TableBuilder::new();
        // Identical SHA-256 with identical edits -> merged into 1 entry, FLAG_UNIQUE_DSC_VA cleared, unslid_va = 0.
        b.add_hash_page(sha_same, Some(0x1_8000_1000), edits_1.clone(), false).unwrap();
        b.add_hash_page(sha_same, Some(0x1_8000_2000), edits_1.clone(), false).unwrap();

        // Identical SHA-256 with differing edits -> both dropped and counted in skipped_hash_collisions.
        b.add_hash_page(sha_conflict, Some(0x1_8000_3000), edits_1.clone(), false).unwrap();
        b.add_hash_page(sha_conflict, Some(0x1_8000_4000), edits_2.clone(), false).unwrap();

        // Unique page stays intact with FLAG_UNIQUE_DSC_VA set.
        b.add_hash_page(sha_unique, Some(0x1_8000_5000), edits_1.clone(), false).unwrap();

        let (table, stats) = b.build().unwrap();
        assert_eq!(stats.hash_pages, 2);
        assert_eq!(stats.dedup_hash_pages, 1);
        assert_eq!(stats.skipped_hash_collisions, 2);
        assert_eq!(stats.dropped_trampoline_pages, 0);

        let merged = table.lookup_hash(&sha_same).unwrap();
        assert_eq!(merged.unslid_va, 0);
        assert_eq!(merged.page_flags & FLAG_UNIQUE_DSC_VA, 0);
        assert_eq!(merged.edits, edits_1);

        assert!(table.lookup_hash(&sha_conflict).is_none());

        let uniq = table.lookup_hash(&sha_unique).unwrap();
        assert_eq!(uniq.unslid_va, 0x1_8000_5000);
        assert_ne!(uniq.page_flags & FLAG_UNIQUE_DSC_VA, 0);
    }

    #[test]
    fn page_safe_one_word_filter_matches_xnuhost() {
        let rules = Rules::parse("all").unwrap();

        // Filtered (already handled by xnuhost non_pac_one_word_page_safe):
        let filtered_words = [
            0xdac1_0000u32, // pacia x0, x0 -> NOP
            0xdac1_0c11,    // pacdb x17, x0 -> NOP
            0xdac1_47f1,    // xpacd x17 -> NOP
            0xd65f_0bff,    // retaa -> RET
            0xd65f_0fff,    // retab -> RET
            0xd61f_0a1f,    // braaz x16 -> br x16
            0xd71f_0a11,    // braa x16, x17 -> br x16
            0xd73f_0a11,    // blraa x16, x17 -> blr x16
            0xb8bf_c020,    // ldapr w0, [x1] -> ldar w0, [x1]
            0xf8bf_c020,    // ldapr x0, [x1] -> ldar x0, [x1]
            0x38bf_c020,    // ldaprb w0, [x1] -> ldarb w0, [x1]
            0xd503_415f,    // msr DIT, #1 -> NOP
            0xd503_405f,    // msr DIT, #0 -> NOP
            0xd51b_42a3,    // msr DIT, x3 -> NOP
            0xd53b_42a3,    // mrs x3, DIT -> mov x3, #0
        ];
        for w in filtered_words {
            let (_, new) = a64::one_word(w, &rules).unwrap().unwrap();
            assert!(is_page_safe_one_word(w, new), "expected {w:#010x} -> {new:#010x} to be filtered as page-safe");
        }

        // Kept (NOT handled by non_pac_one_word_page_safe):
        let kept_one_words = [
            0xf820_2420u32, // ldraa x0, [x1, #16]
            0xf820_7d09,    // ldraa x9, [x8, #56]!
            0xf8a0_0401,    // ldrab x1, [x0]
            0x9ac0_3020,    // pacga x0, x1, x0
            0x9ac1_301f,    // pacga xzr, x0, x1
            0xd503_30ff,    // sb -> isb
            0xd940_0020,    // ldapur x0, [x1] -> ldar x0, [x1]
            0xd900_0020,    // stlur x0, [x1] -> stlr x0, [x1]
        ];
        for w in kept_one_words {
            let (_, new) = a64::one_word(w, &rules).unwrap().unwrap();
            assert!(!is_page_safe_one_word(w, new), "expected {w:#010x} -> {new:#010x} to be KEPT in A64T table");
            // Also verify the rewritten word itself is not touched by non_pac_one_word_page_safe.
            assert_eq!(non_pac_one_word_page_safe(new), None);
        }

        // objc_bucket_race edits, LSE/FP16 branches, and trampoline words are all KEPT.
        assert!(!is_page_safe_one_word(a64::OBJC_EOR_SEL, 0xb400_0000 | (0x117 << 5) | 17));
        assert!(!is_page_safe_one_word(a64::OBJC_EOR_CLS, NOP));
        assert!(!is_page_safe_one_word(0x88e0_fc41, enc::bl_words(64)));
        assert!(!is_page_safe_one_word(0xf8e0_0041, enc::b_words(64)));
        assert!(!is_page_safe_one_word(0x1ee0_2040, enc::bl_words(64)));
        assert!(!is_page_safe_one_word(0x1eee_1001, enc::bl_words(64)));
        assert!(!is_page_safe_one_word(0, enc::sub_sp(a64::TRAMP_FRAME)));
    }

    #[test]
    fn macho_header_detection_and_signed_range() {
        let mut page = [0u8; PAGE_SIZE as usize];
        page[0..4].copy_from_slice(&MH_MAGIC_64.to_le_bytes());
        page[4..8].copy_from_slice(&CPU_TYPE_ARM64.to_le_bytes());
        page[20..24].copy_from_slice(&4416u32.to_le_bytes()); // sizeofcmds
        assert!(is_macho_header_page(&page));
        assert_eq!(macho_signed_header_bytes(&page), Some(16 << 10));

        page[20..24].copy_from_slice(&(16u32 << 10).to_le_bytes());
        assert_eq!(macho_signed_header_bytes(&page), Some(32 << 10));

        // Non-arm64 Mach-O is not matched.
        page[4..8].copy_from_slice(&0x0100_0007u32.to_le_bytes());
        assert!(!is_macho_header_page(&page));
        assert_eq!(macho_signed_header_bytes(&page), None);
        assert!(!is_dsc_dylib_header_page(&page));
        assert_eq!(dsc_dylib_header_end_word(&page), None);

        // Dyld shared-cache dylib page 0 (MH_DYLIB + MH_DYLIB_IN_CACHE, sizeofcmds = 0x630 -> end = 0x650 = word 404).
        let mut dsc = [0u8; PAGE_SIZE as usize];
        dsc[0..4].copy_from_slice(&MH_MAGIC_64.to_le_bytes());
        dsc[4..8].copy_from_slice(&CPU_TYPE_ARM64.to_le_bytes());
        dsc[12..16].copy_from_slice(&MH_DYLIB.to_le_bytes());
        dsc[20..24].copy_from_slice(&0x630u32.to_le_bytes());
        dsc[24..28].copy_from_slice(&(MH_DYLIB_IN_CACHE | 0x0210_0085).to_le_bytes());
        assert!(is_macho_header_page(&dsc));
        assert!(is_dsc_dylib_header_page(&dsc));
        assert_eq!(dsc_dylib_header_end_word(&dsc), Some(404));
        // Clear MH_DYLIB_IN_CACHE -> standalone dylib, not DSC dylib.
        dsc[24..28].copy_from_slice(&0x0210_0085u32.to_le_bytes());
        assert!(!is_dsc_dylib_header_page(&dsc));
        assert_eq!(dsc_dylib_header_end_word(&dsc), None);
    }

    #[test]
    fn parser_rejects_malformed_tables() {
        let mut b = TableBuilder::new();
        b.add_hash_page(
            [0xaa; 32],
            Some(0x1_8000_1000),
            vec![WordEdit { word_idx: 0, expected_old: 1, new_word: 2 }],
            false,
        )
        .unwrap();
        let (t, _) = b.build().unwrap();
        let good = t.to_bytes().unwrap();

        // Bad magic
        let mut bad = good.clone();
        bad[0] = b'X';
        assert!(RuntimeTable::from_bytes(&bad).is_err());

        // Bad version
        let mut bad = good.clone();
        bad[4] = 2;
        assert!(RuntimeTable::from_bytes(&bad).is_err());

        // Truncated
        assert!(RuntimeTable::from_bytes(&good[..good.len() - 1]).is_err());

        // Trailing garbage
        let mut bad = good.clone();
        bad.push(0);
        assert!(RuntimeTable::from_bytes(&bad).is_err());

        // Bad payload_offset
        let mut bad = good.clone();
        bad[0x38] ^= 1;
        assert!(RuntimeTable::from_bytes(&bad).is_err());
    }
}
