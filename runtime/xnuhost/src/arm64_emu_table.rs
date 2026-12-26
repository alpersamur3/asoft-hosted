// SPDX-License-Identifier: MIT
//! Runtime `A64T` v1 patch table loader and pure-Rust SHA-256 for non-PAC ARMv8.0 hosts.
//!
//! Offline lowering (`oneios-tool a64 table`) precomputes ARMv8.0 replacements and zero-slack trampoline pages for the
//! iOS dyld shared cache and executables without mutating Apple's sealed disk images. When `arm64_emu::is_active()` is
//! true, xnuhost mmaps this table read-only and applies matching page edits at page-in (`user_text_fixup`) and maps
//! trampoline pages on `task_map` (`on_user_task_map`). Inactive on hardware-PAC hosts such as Galaxy S24 Ultra.

use std::fs::File;
use std::os::unix::io::AsRawFd;
use std::path::Path;

pub const MAGIC: [u8; 4] = *b"A64T";
pub const VERSION: u32 = 1;
pub const PAGE_SIZE: u32 = 4096;
pub const HEADER_SIZE: usize = 64;
pub const HASH_ENTRY_SIZE: usize = 48;
pub const ZERO_ENTRY_SIZE: usize = 16;
pub const WORD_EDIT_SIZE: usize = 12;
pub const ZERO_WORD_SIZE: usize = 8;

/// `HashPageEntry::page_flags` bit 0: this page's SHA-256 uniquely identifies a single dyld shared cache unslid VA,
/// usable as a fallback for shared-cache slide detection.
pub const FLAG_UNIQUE_DSC_VA: u16 = 1 << 0;
/// `HashPageEntry::page_flags` bit 1: one or more edits in this page branch into a zero-slack trampoline page.
pub const FLAG_HAS_TRAMPOLINE: u16 = 1 << 1;

/// Sanity cap on mmap'd patch table file size (512 MiB).
const MAX_TABLE_BYTES: u64 = 512 * 1024 * 1024;

// The binary format is little-endian and slices of `WordEdit` / `ZeroWord` borrow directly from the 8-byte-aligned
// backing buffer.
const _: () = assert!(cfg!(target_endian = "little"));
const _: () = assert!(std::mem::size_of::<WordEdit>() == WORD_EDIT_SIZE && std::mem::align_of::<WordEdit>() == 4);
const _: () = assert!(std::mem::size_of::<ZeroWord>() == ZERO_WORD_SIZE && std::mem::align_of::<ZeroWord>() == 4);

/// Metadata for a matched 4 KiB code page from Section 1 (`HashPageEntry`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct HashPageMeta {
    pub unslid_va: u64,
    pub edit_offset: u32,
    pub edit_count: u16,
    pub page_flags: u16,
}

/// One 32-bit instruction edit inside a 4 KiB page (Section 3a, 12 bytes, little-endian).
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct WordEdit {
    pub word_idx: u16,
    pub reserved: u16,
    pub expected_old: u32,
    pub new_word: u32,
}

/// One non-zero 32-bit instruction word to write into an all-zero trampoline page (Section 3b, 8 bytes, little-endian).
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ZeroWord {
    pub word_idx: u16,
    pub reserved: u16,
    pub new_word: u32,
}

/// Summary metadata logged after loading an `A64T` table.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct TableSummary {
    pub hash_pages: u32,
    pub zero_pages: u32,
    pub total_edits: u32,
    pub total_zero_words: u32,
    pub shared_region_start: u64,
    pub shared_region_size: u64,
    pub max_slide: u64,
}

enum Backing {
    Mmap {
        ptr: *const u8,
        len: usize,
    },
    /// 8-byte-aligned owned buffer for `from_bytes` (unit tests and in-memory loaders).
    Owned {
        words: Vec<u64>,
        len: usize,
    },
}

impl Backing {
    #[inline]
    fn as_bytes(&self) -> &[u8] {
        match self {
            Backing::Mmap { ptr, len } => {
                // SAFETY: `ptr` is a valid read-only mmap of `len` bytes alive until `Drop`.
                unsafe { std::slice::from_raw_parts(*ptr, *len) }
            }
            Backing::Owned { words, len } => {
                // SAFETY: `words` allocates `len.div_ceil(8) * 8 >= len` initialized bytes aligned to 8.
                unsafe { std::slice::from_raw_parts(words.as_ptr() as *const u8, *len) }
            }
        }
    }
}

impl Drop for Backing {
    fn drop(&mut self) {
        if let Backing::Mmap { ptr, len } = *self {
            if len > 0 && !ptr.is_null() {
                // SAFETY: `ptr` and `len` came directly from `libc::mmap` in `PatchTable::open`.
                unsafe {
                    libc::munmap(ptr as *mut libc::c_void, len);
                }
            }
        }
    }
}

/// Read-only memory-mapped (or owned) `A64T` v1 patch table.
pub struct PatchTable {
    backing: Backing,
    shared_region_start: u64,
    shared_region_size: u64,
    max_slide: u64,
    hash_page_count: u32,
    zero_page_count: u32,
    total_edits: u32,
    total_zero_words: u32,
    zero_entries_offset: usize,
    payload_offset: usize,
    zero_words_offset: usize,
}

// SAFETY: `Backing` holds an immutable read-only `MAP_PRIVATE` mapping or an owned `Vec<u64>`.
unsafe impl Send for PatchTable {}
// SAFETY: All accesses through `&PatchTable` are read-only with no interior mutability.
unsafe impl Sync for PatchTable {}

#[inline]
fn read_u16_le(b: &[u8], off: usize) -> u16 {
    u16::from_le_bytes([b[off], b[off + 1]])
}

#[inline]
fn read_u32_le(b: &[u8], off: usize) -> u32 {
    u32::from_le_bytes([b[off], b[off + 1], b[off + 2], b[off + 3]])
}

#[inline]
fn read_u64_le(b: &[u8], off: usize) -> u64 {
    u64::from_le_bytes([b[off], b[off + 1], b[off + 2], b[off + 3], b[off + 4], b[off + 5], b[off + 6], b[off + 7]])
}

impl PatchTable {
    /// Opens and memory-maps an `A64T` v1 patch table read-only (`PROT_READ | MAP_PRIVATE`), validating header,
    /// section bounds, sorted order, and word indices.
    pub fn open(path: impl AsRef<Path>) -> Result<Self, String> {
        let path = path.as_ref();
        let file = File::open(path).map_err(|e| format!("open {}: {e}", path.display()))?;
        let meta = file.metadata().map_err(|e| format!("stat {}: {e}", path.display()))?;
        if !meta.is_file() {
            return Err(format!("{}: not a regular file", path.display()));
        }
        let len_u64 = meta.len();
        if len_u64 < HEADER_SIZE as u64 {
            return Err(format!("{}: truncated ({len_u64} bytes < {HEADER_SIZE})", path.display()));
        }
        if len_u64 > MAX_TABLE_BYTES {
            return Err(format!("{}: too large ({len_u64} bytes > {MAX_TABLE_BYTES})", path.display()));
        }
        let len = usize::try_from(len_u64).map_err(|_| format!("{}: size overflows usize", path.display()))?;
        // SAFETY: `file` is a valid open regular file of length `len > 0`; private read-only mapping stays valid after
        // `file` closes and is unmapped in `Backing::drop`.
        let ptr =
            unsafe { libc::mmap(std::ptr::null_mut(), len, libc::PROT_READ, libc::MAP_PRIVATE, file.as_raw_fd(), 0) };
        if ptr == libc::MAP_FAILED {
            let err = std::io::Error::last_os_error();
            return Err(format!("mmap {}: {err}", path.display()));
        }
        let backing = Backing::Mmap { ptr: ptr as *const u8, len };
        Self::from_backing(backing)
    }

    /// Parses and validates an `A64T` v1 patch table from an in-memory byte vector (copied into an 8-byte-aligned
    /// buffer so zero-copy slice lookups preserve alignment invariants).
    pub fn from_bytes(bytes: Vec<u8>) -> Result<Self, String> {
        let len = bytes.len();
        let mut words = vec![0u64; len.div_ceil(8)];
        if len > 0 {
            // SAFETY: `words` has at least `len` bytes of non-overlapping writable storage.
            unsafe {
                std::ptr::copy_nonoverlapping(bytes.as_ptr(), words.as_mut_ptr() as *mut u8, len);
            }
        }
        Self::from_backing(Backing::Owned { words, len })
    }

    fn from_backing(backing: Backing) -> Result<Self, String> {
        let b = backing.as_bytes();
        if b.len() < HEADER_SIZE {
            return Err(format!("A64T truncated header: {} bytes", b.len()));
        }
        if b[0..4] != MAGIC {
            return Err(format!("bad A64T magic: {:02x?}", &b[0..4]));
        }
        let version = read_u32_le(b, 0x04);
        if version != VERSION {
            return Err(format!("unsupported A64T version {version} (expected {VERSION})"));
        }
        let flags = read_u32_le(b, 0x08);
        if flags != 0 {
            return Err(format!("unsupported A64T flags {flags:#x} (expected 0)"));
        }
        let page_size = read_u32_le(b, 0x0c);
        if page_size != PAGE_SIZE {
            return Err(format!("unsupported A64T page_size {page_size} (expected {PAGE_SIZE})"));
        }
        let shared_region_start = read_u64_le(b, 0x10);
        let shared_region_size = read_u64_le(b, 0x18);
        let max_slide = read_u64_le(b, 0x20);
        let hash_page_count = read_u32_le(b, 0x28);
        let zero_page_count = read_u32_le(b, 0x2c);
        let total_edits = read_u32_le(b, 0x30);
        let total_zero_words = read_u32_le(b, 0x34);
        let payload_offset_u64 = read_u64_le(b, 0x38);

        let hash_bytes = u64::from(hash_page_count)
            .checked_mul(HASH_ENTRY_SIZE as u64)
            .ok_or_else(|| "A64T hash section size overflow".to_owned())?;
        let zero_bytes = u64::from(zero_page_count)
            .checked_mul(ZERO_ENTRY_SIZE as u64)
            .ok_or_else(|| "A64T zero section size overflow".to_owned())?;
        let zero_entries_u64 = (HEADER_SIZE as u64)
            .checked_add(hash_bytes)
            .ok_or_else(|| "A64T zero_entries offset overflow".to_owned())?;
        let expected_payload_u64 =
            zero_entries_u64.checked_add(zero_bytes).ok_or_else(|| "A64T payload offset overflow".to_owned())?;
        if payload_offset_u64 != expected_payload_u64 {
            return Err(format!(
                "A64T payload_offset mismatch: header {payload_offset_u64:#x}, expected {expected_payload_u64:#x}"
            ));
        }

        let edit_bytes = u64::from(total_edits)
            .checked_mul(WORD_EDIT_SIZE as u64)
            .ok_or_else(|| "A64T WordEdit payload overflow".to_owned())?;
        let zero_word_bytes = u64::from(total_zero_words)
            .checked_mul(ZERO_WORD_SIZE as u64)
            .ok_or_else(|| "A64T ZeroWord payload overflow".to_owned())?;
        let zero_words_u64 =
            expected_payload_u64.checked_add(edit_bytes).ok_or_else(|| "A64T zero_words offset overflow".to_owned())?;
        let min_len_u64 =
            zero_words_u64.checked_add(zero_word_bytes).ok_or_else(|| "A64T total size overflow".to_owned())?;
        if (b.len() as u64) < min_len_u64 {
            return Err(format!("A64T truncated payload: {} bytes < required {min_len_u64} bytes", b.len()));
        }

        let zero_entries_offset = usize::try_from(zero_entries_u64).map_err(|_| "A64T offset overflow")?;
        let payload_offset = usize::try_from(expected_payload_u64).map_err(|_| "A64T offset overflow")?;
        let zero_words_offset = usize::try_from(zero_words_u64).map_err(|_| "A64T offset overflow")?;

        // Validate Section 1 (HashPageEntry): strictly sorted ascending by sha256 and in-bounds edit ranges.
        let mut prev_hash: Option<&[u8]> = None;
        for i in 0..hash_page_count as usize {
            let off = HEADER_SIZE + i * HASH_ENTRY_SIZE;
            let cur_hash = &b[off..off + 32];
            if let Some(prev) = prev_hash {
                if cur_hash <= prev {
                    return Err(format!("A64T hash section not strictly sorted at entry {i}"));
                }
            }
            prev_hash = Some(cur_hash);
            let edit_offset = read_u32_le(b, off + 40);
            let edit_count = read_u16_le(b, off + 44);
            let end = u64::from(edit_offset) + u64::from(edit_count);
            if end > u64::from(total_edits) {
                return Err(format!(
                    "A64T hash entry {i} edit range {edit_offset}+{edit_count} exceeds total_edits {total_edits}"
                ));
            }
        }

        // Validate Section 2 (ZeroPageEntry): strictly sorted ascending by page-aligned unslid_va and in-bounds ranges.
        let mut prev_va: Option<u64> = None;
        for i in 0..zero_page_count as usize {
            let off = zero_entries_offset + i * ZERO_ENTRY_SIZE;
            let unslid_va = read_u64_le(b, off);
            if (unslid_va & 0xfff) != 0 {
                return Err(format!("A64T zero entry {i} unslid_va {unslid_va:#x} is not 4 KiB aligned"));
            }
            if let Some(prev) = prev_va {
                if unslid_va <= prev {
                    return Err(format!("A64T zero section not strictly sorted at entry {i}"));
                }
            }
            prev_va = Some(unslid_va);
            let word_offset = read_u32_le(b, off + 8);
            let word_count = read_u16_le(b, off + 12);
            let end = u64::from(word_offset) + u64::from(word_count);
            if end > u64::from(total_zero_words) {
                return Err(format!(
                    "A64T zero entry {i} word range {word_offset}+{word_count} exceeds total_zero_words {total_zero_words}"
                ));
            }
        }

        // Validate Section 3 word indices (< 1024 words per 4 KiB page).
        for i in 0..total_edits as usize {
            let off = payload_offset + i * WORD_EDIT_SIZE;
            let idx = read_u16_le(b, off);
            if idx >= 1024 {
                return Err(format!("A64T WordEdit {i} word_idx {idx} >= 1024"));
            }
        }
        for i in 0..total_zero_words as usize {
            let off = zero_words_offset + i * ZERO_WORD_SIZE;
            let idx = read_u16_le(b, off);
            if idx >= 1024 {
                return Err(format!("A64T ZeroWord {i} word_idx {idx} >= 1024"));
            }
        }

        Ok(Self {
            backing,
            shared_region_start,
            shared_region_size,
            max_slide,
            hash_page_count,
            zero_page_count,
            total_edits,
            total_zero_words,
            zero_entries_offset,
            payload_offset,
            zero_words_offset,
        })
    }

    #[inline]
    pub fn shared_region_start(&self) -> u64 {
        self.shared_region_start
    }

    #[inline]
    pub fn shared_region_size(&self) -> u64 {
        self.shared_region_size
    }

    #[inline]
    pub fn max_slide(&self) -> u64 {
        self.max_slide
    }

    #[inline]
    pub fn hash_page_count(&self) -> u32 {
        self.hash_page_count
    }

    #[inline]
    pub fn zero_page_count(&self) -> u32 {
        self.zero_page_count
    }

    #[inline]
    pub fn total_edits(&self) -> u32 {
        self.total_edits
    }

    #[inline]
    pub fn total_zero_words(&self) -> u32 {
        self.total_zero_words
    }

    #[inline]
    pub fn summary(&self) -> TableSummary {
        TableSummary {
            hash_pages: self.hash_page_count,
            zero_pages: self.zero_page_count,
            total_edits: self.total_edits,
            total_zero_words: self.total_zero_words,
            shared_region_start: self.shared_region_start,
            shared_region_size: self.shared_region_size,
            max_slide: self.max_slide,
        }
    }

    #[inline]
    fn all_edits(&self) -> &[WordEdit] {
        let count = self.total_edits as usize;
        if count == 0 {
            return &[];
        }
        let b = self.backing.as_bytes();
        // SAFETY: `backing` is at least 8-byte aligned, `payload_offset` is a multiple of 8 (hence 4),
        // `WordEdit` is `#[repr(C)]` with size 12 and align 4 on little-endian, and bounds were validated at load.
        unsafe { std::slice::from_raw_parts(b.as_ptr().add(self.payload_offset) as *const WordEdit, count) }
    }

    #[inline]
    fn all_zero_words(&self) -> &[ZeroWord] {
        let count = self.total_zero_words as usize;
        if count == 0 {
            return &[];
        }
        let b = self.backing.as_bytes();
        // SAFETY: `backing` is at least 8-byte aligned, `zero_words_offset = payload_offset + total_edits * 12` is a
        // multiple of 4, `ZeroWord` is `#[repr(C)]` with size 8 and align 4 on little-endian, and bounds were validated.
        unsafe { std::slice::from_raw_parts(b.as_ptr().add(self.zero_words_offset) as *const ZeroWord, count) }
    }

    /// Zero-allocation binary search over Section 1 (`HashPageEntry`) by 4 KiB page SHA-256.
    pub fn lookup_hash(&self, sha256: &[u8; 32]) -> Option<(HashPageMeta, &[WordEdit])> {
        let b = self.backing.as_bytes();
        let mut lo = 0usize;
        let mut hi = self.hash_page_count as usize;
        while lo < hi {
            let mid = lo + (hi - lo) / 2;
            let off = HEADER_SIZE + mid * HASH_ENTRY_SIZE;
            let cur = &b[off..off + 32];
            match cur.cmp(sha256.as_slice()) {
                std::cmp::Ordering::Less => lo = mid + 1,
                std::cmp::Ordering::Greater => hi = mid,
                std::cmp::Ordering::Equal => {
                    let meta = HashPageMeta {
                        unslid_va: read_u64_le(b, off + 32),
                        edit_offset: read_u32_le(b, off + 40),
                        edit_count: read_u16_le(b, off + 44),
                        page_flags: read_u16_le(b, off + 46),
                    };
                    let start = meta.edit_offset as usize;
                    let end = start + meta.edit_count as usize;
                    return Some((meta, &self.all_edits()[start..end]));
                }
            }
        }
        None
    }

    /// Zero-allocation binary search over Section 2 (`ZeroPageEntry`) by page-aligned unslid VA.
    pub fn lookup_zero(&self, unslid_va: u64) -> Option<&[ZeroWord]> {
        if self.zero_page_count == 0 || (unslid_va & 0xfff) != 0 {
            return None;
        }
        let b = self.backing.as_bytes();
        let mut lo = 0usize;
        let mut hi = self.zero_page_count as usize;
        while lo < hi {
            let mid = lo + (hi - lo) / 2;
            let off = self.zero_entries_offset + mid * ZERO_ENTRY_SIZE;
            let cur = read_u64_le(b, off);
            match cur.cmp(&unslid_va) {
                std::cmp::Ordering::Less => lo = mid + 1,
                std::cmp::Ordering::Greater => hi = mid,
                std::cmp::Ordering::Equal => {
                    let word_offset = read_u32_le(b, off + 8) as usize;
                    let word_count = read_u16_le(b, off + 12) as usize;
                    return Some(&self.all_zero_words()[word_offset..word_offset + word_count]);
                }
            }
        }
        None
    }
}

// ---- Pure-Rust FIPS 180-4 SHA-256 (zero external dependencies) ------------------------------------------------------

const SHA256_K: [u32; 64] = [
    0x428a_2f98,
    0x7137_4491,
    0xb5c0_fbcf,
    0xe9b5_dba5,
    0x3956_c25b,
    0x59f1_11f1,
    0x923f_82a4,
    0xab1c_5ed5,
    0xd807_aa98,
    0x1283_5b01,
    0x2431_85be,
    0x550c_7dc3,
    0x72be_5d74,
    0x80de_b1fe,
    0x9bdc_06a7,
    0xc19b_f174,
    0xe49b_69c1,
    0xefbe_4786,
    0x0fc1_9dc6,
    0x240c_a1cc,
    0x2de9_2c6f,
    0x4a74_84aa,
    0x5cb0_a9dc,
    0x76f9_88da,
    0x983e_5152,
    0xa831_c66d,
    0xb003_27c8,
    0xbf59_7fc7,
    0xc6e0_0bf3,
    0xd5a7_9147,
    0x06ca_6351,
    0x1429_2967,
    0x27b7_0a85,
    0x2e1b_2138,
    0x4d2c_6dfc,
    0x5338_0d13,
    0x650a_7354,
    0x766a_0abb,
    0x81c2_c92e,
    0x9272_2c85,
    0xa2bf_e8a1,
    0xa81a_664b,
    0xc24b_8b70,
    0xc76c_51a3,
    0xd192_e819,
    0xd699_0624,
    0xf40e_3585,
    0x106a_a070,
    0x19a4_c116,
    0x1e37_6c08,
    0x2748_774c,
    0x34b0_bcb5,
    0x391c_0cb3,
    0x4ed8_aa4a,
    0x5b9c_ca4f,
    0x682e_6ff3,
    0x748f_82ee,
    0x78a5_636f,
    0x84c8_7814,
    0x8cc7_0208,
    0x90be_fffa,
    0xa450_6ceb,
    0xbef9_a3f7,
    0xc671_78f2,
];

#[inline]
fn sha256_compress(state: &mut [u32; 8], block: &[u8; 64]) {
    let mut w = [0u32; 64];
    for (slot, chunk) in w[..16].iter_mut().zip(block.as_chunks::<4>().0) {
        *slot = u32::from_be_bytes(*chunk);
    }
    for i in 16..64 {
        let s0 = w[i - 15].rotate_right(7) ^ w[i - 15].rotate_right(18) ^ (w[i - 15] >> 3);
        let s1 = w[i - 2].rotate_right(17) ^ w[i - 2].rotate_right(19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16].wrapping_add(s0).wrapping_add(w[i - 7]).wrapping_add(s1);
    }
    let [mut a, mut b, mut c, mut d, mut e, mut f, mut g, mut h] = *state;
    for i in 0..64 {
        let s1 = e.rotate_right(6) ^ e.rotate_right(11) ^ e.rotate_right(25);
        let ch = (e & f) ^ ((!e) & g);
        let t1 = h.wrapping_add(s1).wrapping_add(ch).wrapping_add(SHA256_K[i]).wrapping_add(w[i]);
        let s0 = a.rotate_right(2) ^ a.rotate_right(13) ^ a.rotate_right(22);
        let maj = (a & b) ^ (a & c) ^ (b & c);
        let t2 = s0.wrapping_add(maj);
        h = g;
        g = f;
        f = e;
        e = d.wrapping_add(t1);
        d = c;
        c = b;
        b = a;
        a = t1.wrapping_add(t2);
    }
    state[0] = state[0].wrapping_add(a);
    state[1] = state[1].wrapping_add(b);
    state[2] = state[2].wrapping_add(c);
    state[3] = state[3].wrapping_add(d);
    state[4] = state[4].wrapping_add(e);
    state[5] = state[5].wrapping_add(f);
    state[6] = state[6].wrapping_add(g);
    state[7] = state[7].wrapping_add(h);
}

/// Computes the FIPS 180-4 SHA-256 digest of `data`.
pub fn sha256(data: &[u8]) -> [u8; 32] {
    let mut state: [u32; 8] =
        [0x6a09_e667, 0xbb67_ae85, 0x3c6e_f372, 0xa54f_f53a, 0x510e_527f, 0x9b05_688c, 0x1f83_d9ab, 0x5be0_cd19];
    let (chunks, rem) = data.as_chunks::<64>();
    for chunk in chunks {
        sha256_compress(&mut state, chunk);
    }
    let mut pad = [0u8; 64];
    pad[..rem.len()].copy_from_slice(rem);
    pad[rem.len()] = 0x80;
    if rem.len() >= 56 {
        sha256_compress(&mut state, &pad);
        pad = [0u8; 64];
    }
    let bit_len = (data.len() as u64).wrapping_mul(8);
    pad[56..64].copy_from_slice(&bit_len.to_be_bytes());
    sha256_compress(&mut state, &pad);

    let mut out = [0u8; 32];
    for (i, word) in state.iter().enumerate() {
        out[i * 4..i * 4 + 4].copy_from_slice(&word.to_be_bytes());
    }
    out
}

/// Encodes a synthetic `A64T` v1 binary table for unit tests (automatically sorting hash and zero entries).
#[cfg(test)]
pub(crate) fn encode_test_table(
    shared_region_start: u64,
    shared_region_size: u64,
    max_slide: u64,
    hash_pages: &[([u8; 32], u64, u16, &[WordEdit])],
    zero_pages: &[(u64, &[ZeroWord])],
) -> Vec<u8> {
    let mut h_idx: Vec<usize> = (0..hash_pages.len()).collect();
    h_idx.sort_by(|&a, &b| hash_pages[a].0.cmp(&hash_pages[b].0));
    let mut z_idx: Vec<usize> = (0..zero_pages.len()).collect();
    z_idx.sort_by_key(|&a| zero_pages[a].0);

    let mut all_edits: Vec<WordEdit> = Vec::new();
    let mut h_entries: Vec<([u8; 32], u64, u32, u16, u16)> = Vec::with_capacity(hash_pages.len());
    for i in h_idx {
        let (hash, unslid_va, flags, edits) = hash_pages[i];
        let off = all_edits.len() as u32;
        all_edits.extend_from_slice(edits);
        h_entries.push((hash, unslid_va, off, edits.len() as u16, flags));
    }

    let mut all_zeros: Vec<ZeroWord> = Vec::new();
    let mut z_entries: Vec<(u64, u32, u16)> = Vec::with_capacity(zero_pages.len());
    for i in z_idx {
        let (va, words) = zero_pages[i];
        let off = all_zeros.len() as u32;
        all_zeros.extend_from_slice(words);
        z_entries.push((va, off, words.len() as u16));
    }

    let payload_offset = HEADER_SIZE as u64
        + h_entries.len() as u64 * HASH_ENTRY_SIZE as u64
        + z_entries.len() as u64 * ZERO_ENTRY_SIZE as u64;
    let total_len = payload_offset as usize + all_edits.len() * WORD_EDIT_SIZE + all_zeros.len() * ZERO_WORD_SIZE;
    let mut out = Vec::with_capacity(total_len);

    // Header (64 bytes)
    out.extend_from_slice(&MAGIC);
    out.extend_from_slice(&VERSION.to_le_bytes());
    out.extend_from_slice(&0u32.to_le_bytes()); // flags
    out.extend_from_slice(&PAGE_SIZE.to_le_bytes());
    out.extend_from_slice(&shared_region_start.to_le_bytes());
    out.extend_from_slice(&shared_region_size.to_le_bytes());
    out.extend_from_slice(&max_slide.to_le_bytes());
    out.extend_from_slice(&(h_entries.len() as u32).to_le_bytes());
    out.extend_from_slice(&(z_entries.len() as u32).to_le_bytes());
    out.extend_from_slice(&(all_edits.len() as u32).to_le_bytes());
    out.extend_from_slice(&(all_zeros.len() as u32).to_le_bytes());
    out.extend_from_slice(&payload_offset.to_le_bytes());
    assert_eq!(out.len(), HEADER_SIZE);

    // Section 1: HashPageEntry (48 bytes)
    for (hash, unslid_va, edit_off, edit_cnt, flags) in h_entries {
        out.extend_from_slice(&hash);
        out.extend_from_slice(&unslid_va.to_le_bytes());
        out.extend_from_slice(&edit_off.to_le_bytes());
        out.extend_from_slice(&edit_cnt.to_le_bytes());
        out.extend_from_slice(&flags.to_le_bytes());
    }
    // Section 2: ZeroPageEntry (16 bytes)
    for (va, word_off, word_cnt) in z_entries {
        out.extend_from_slice(&va.to_le_bytes());
        out.extend_from_slice(&word_off.to_le_bytes());
        out.extend_from_slice(&word_cnt.to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
    }
    assert_eq!(out.len(), payload_offset as usize);
    // Section 3a: WordEdit (12 bytes)
    for e in all_edits {
        out.extend_from_slice(&e.word_idx.to_le_bytes());
        out.extend_from_slice(&e.reserved.to_le_bytes());
        out.extend_from_slice(&e.expected_old.to_le_bytes());
        out.extend_from_slice(&e.new_word.to_le_bytes());
    }
    // Section 3b: ZeroWord (8 bytes)
    for z in all_zeros {
        out.extend_from_slice(&z.word_idx.to_le_bytes());
        out.extend_from_slice(&z.reserved.to_le_bytes());
        out.extend_from_slice(&z.new_word.to_le_bytes());
    }
    assert_eq!(out.len(), total_len);
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    fn hex(bytes: &[u8]) -> String {
        bytes.iter().map(|b| format!("{b:02x}")).collect()
    }

    #[test]
    fn sha256_matches_nist_vectors() {
        assert_eq!(hex(&sha256(b"")), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
        assert_eq!(hex(&sha256(b"abc")), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
        assert_eq!(
            hex(&sha256(b"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")),
            "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"
        );
        // 56-byte boundary (forces a second padding block) and 4 KiB all-zero page.
        assert_eq!(hex(&sha256(&[b'a'; 56])), "b35439a4ac6f0948b6d6f9e3c6af0f5f590ce20f1bde7090ef7970686ec6738a");
        assert_eq!(hex(&sha256(&[0u8; 4096])), "ad7facb2586fc6e966c004d7d1d16b024f5805ff7cb47c7a85dabd8b48892ca7");
    }

    #[test]
    fn a64t_parse_lookup_mmap_and_validation() {
        let h1 = sha256(b"page-alpha");
        let h2 = sha256(b"page-beta");
        let h3 = sha256(b"page-gamma");
        let e1 = [WordEdit { word_idx: 7, reserved: 0, expected_old: 0x1eee_1001, new_word: 0x1400_0005 }];
        let e2 = [
            WordEdit { word_idx: 0, reserved: 0, expected_old: 0xca01_014a, new_word: 0xb400_0091 },
            WordEdit { word_idx: 1, reserved: 0, expected_old: 0xca10_014a, new_word: 0xd503_201f },
        ];
        let z1 = [
            ZeroWord { word_idx: 0, reserved: 0, new_word: 0x5287_8000 },
            ZeroWord { word_idx: 1, reserved: 0, new_word: 0x1400_0001 },
        ];
        let z2 = [ZeroWord { word_idx: 1023, reserved: 0, new_word: 0xd65f_03c0 }];

        let raw = encode_test_table(
            0x1_8000_0000,
            0x1_0000_0000,
            0x2000_0000,
            &[
                (h2, 0x1_8002_0000, FLAG_UNIQUE_DSC_VA, &e2),
                (h1, 0x1_8001_0000, FLAG_UNIQUE_DSC_VA | FLAG_HAS_TRAMPOLINE, &e1),
            ],
            &[(0x1_8010_2000, &z2), (0x1_8010_0000, &z1)],
        );

        // 1. Owned parsing + lookup
        let tbl = PatchTable::from_bytes(raw.clone()).expect("valid table");
        assert_eq!(tbl.shared_region_start(), 0x1_8000_0000);
        assert_eq!(tbl.shared_region_size(), 0x1_0000_0000);
        assert_eq!(tbl.max_slide(), 0x2000_0000);
        assert_eq!(tbl.hash_page_count(), 2);
        assert_eq!(tbl.zero_page_count(), 2);
        assert_eq!(tbl.total_edits(), 3);
        assert_eq!(tbl.total_zero_words(), 3);

        let (m1, edits1) = tbl.lookup_hash(&h1).expect("h1");
        assert_eq!(m1.unslid_va, 0x1_8001_0000);
        assert_eq!(m1.page_flags, FLAG_UNIQUE_DSC_VA | FLAG_HAS_TRAMPOLINE);
        assert_eq!(edits1, &e1);
        let (m2, edits2) = tbl.lookup_hash(&h2).expect("h2");
        assert_eq!(m2.unslid_va, 0x1_8002_0000);
        assert_eq!(edits2, &e2);
        assert!(tbl.lookup_hash(&h3).is_none());

        assert_eq!(tbl.lookup_zero(0x1_8010_0000), Some(&z1[..]));
        assert_eq!(tbl.lookup_zero(0x1_8010_2000), Some(&z2[..]));
        assert_eq!(tbl.lookup_zero(0x1_8010_1000), None);
        assert_eq!(tbl.lookup_zero(0x1_8010_0004), None); // unaligned VA

        // 2. Real file mmap open + drop
        let tmp = std::env::temp_dir().join(format!("xnuhost-a64t-{}.bin", std::process::id()));
        std::fs::write(&tmp, &raw).unwrap();
        {
            let mm = PatchTable::open(&tmp).expect("mmap open");
            assert_eq!(mm.lookup_hash(&h1).unwrap().1, &e1);
            assert_eq!(mm.lookup_zero(0x1_8010_0000), Some(&z1[..]));
        }
        let _ = std::fs::remove_file(&tmp);

        // 3. Corruption rejection: bad magic, bad version, bad page size, bad payload_offset, truncation, unsorted,
        //    out-of-range word_idx.
        let mut bad = raw.clone();
        bad[0] = b'X';
        assert!(PatchTable::from_bytes(bad).is_err());

        let mut bad = raw.clone();
        bad[4..8].copy_from_slice(&2u32.to_le_bytes());
        assert!(PatchTable::from_bytes(bad).is_err());

        let mut bad = raw.clone();
        bad[0x0c..0x10].copy_from_slice(&16384u32.to_le_bytes());
        assert!(PatchTable::from_bytes(bad).is_err());

        let mut bad = raw.clone();
        bad[0x38..0x40].copy_from_slice(&0u64.to_le_bytes());
        assert!(PatchTable::from_bytes(bad).is_err());

        assert!(PatchTable::from_bytes(raw[..raw.len() - 1].to_vec()).is_err());

        // Unsorted hash entries (swap entry 0 and entry 1)
        let mut bad = raw.clone();
        let e0_bytes = bad[HEADER_SIZE..HEADER_SIZE + HASH_ENTRY_SIZE].to_vec();
        let e1_bytes = bad[HEADER_SIZE + HASH_ENTRY_SIZE..HEADER_SIZE + 2 * HASH_ENTRY_SIZE].to_vec();
        bad[HEADER_SIZE..HEADER_SIZE + HASH_ENTRY_SIZE].copy_from_slice(&e1_bytes);
        bad[HEADER_SIZE + HASH_ENTRY_SIZE..HEADER_SIZE + 2 * HASH_ENTRY_SIZE].copy_from_slice(&e0_bytes);
        assert!(PatchTable::from_bytes(bad).is_err());

        // word_idx == 1024 rejected
        let mut bad = raw.clone();
        let pay = HEADER_SIZE + 2 * HASH_ENTRY_SIZE + 2 * ZERO_ENTRY_SIZE;
        bad[pay..pay + 2].copy_from_slice(&1024u16.to_le_bytes());
        assert!(PatchTable::from_bytes(bad).is_err());
    }
}
