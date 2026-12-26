// SPDX-License-Identifier: MIT
//! `oneios-tool a64 lower`: write a lowered copy of a dyld shared cache or Mach-O files for an ARMv8.0 CPU with no PAC,
//! LSE, or RCpc (e.g., Xiaomi Mi A3 `laurel_sprout` SM6125 and other non-PAC Project Treble devices). Never in place;
//! deterministic; a word changes only when the code proof covers it and its old value matches.
//! `oneios-tool a64 verify`: independent check of the result.
//! `oneios-tool a64 preflight`: dyld and kernel preflight checks on a cache's files.
//!
//! Rules:
//! - `pac`: non-hint PAC -> plain form, one word (rules of UniXNU-zeta `scripts/zeta_userland_pauth.py`)
//! - `rcpc`: LDAPR -> LDAR; LDAPUR/STLUR with offset 0 -> LDAR/STLR, one word
//! - `sysreg`: msr/mrs DIT -> NOP / movz 0; SB -> ISB, one word
//! - `lse`: LSE word -> `bl` to a shared trampoline where x30 is dead, else `b` to a per-site stub that saves x30.
//!   Trampolines go in r-x bytes that no section owns (zero runs) or in `--dead-image` `__text`. See `a64.rs`.
//! - `fp16`: `fcmp`/`fcmpe`/`fmov-imm` on half registers through trampolines.
//! - `slide`: slide info v5 auth rebases -> plain rebases in the pointer words; the kernel then slides them with no PAC code.
//!
//! Also: corecrypto FIPS HMACs resealed, code signatures rehashed. Hint-space PAC stays (NOP on ARMv8.0).
//! Ported from `akshaynexus/iOSPlus10` (`tools/op10tool/src/lower.rs`, branch `laurel-sprout`, MIT license).

use crate::a64::{self, enc, Rules};
use crate::census::{self, Range, Unit, WordSet};
use crate::dsc::{self, Cache, Macho, Map};
use crate::table::{self, BuildStats, TableBuilder, WordEdit, ZeroWord};
use anyhow::{anyhow, bail, Context, Result};
use rayon::prelude::*;
use sha2::{Digest, Sha256};
use std::collections::{BTreeMap, BTreeSet, HashMap};
use std::fmt::Write as _;
use std::fs::{self, File, OpenOptions};
use std::io::{Seek, SeekFrom, Write as _};
use std::os::fd::AsRawFd;
use std::path::{Path, PathBuf};

const REACH: u64 = 127 << 20; // B and BL reach 128 MiB; keep 1 MiB of margin
const ZONE: u64 = 16 << 20;
const STUB_BYTES: u64 = 16;
const CSMAGIC_EMBEDDED: u32 = 0xfade_0cc0;
const CSMAGIC_CD: u32 = 0xfade_0c02;
const SIGNATURE_ALIGN: usize = 0x4000;
const HEADER_SIGNATURE_SIZE: usize = 0x30;
const FIPS_KEY: [u8; 32] = [0; 32];

#[derive(Clone, Copy)]
struct Edit {
    addr: u64,
    old: u32,
    new: u32,
}

#[derive(Clone, Copy)]
struct LseSite {
    addr: u64,
    word: u32,
    lr_dead: bool,
}

#[derive(Default)]
struct UnitPlan {
    edits: Vec<Edit>,
    sites: Vec<LseSite>,
    counts: BTreeMap<String, u64>,
}

fn plan_unit(u: &Unit, invalid: &WordSet, rules: &Rules) -> UnitPlan {
    let mut p = UnitPlan::default();
    for r in &u.ranges {
        let code = census::prove(r, &u.starts, invalid);
        scan_range(r, &code, rules, &mut p);
    }
    p
}

fn scan_range(r: &Range, code: &[bool], rules: &Rules, p: &mut UnitPlan) {
    for (i, &w) in r.words.iter().enumerate() {
        let addr = r.addr + i as u64 * 4;
        if rules.pac && w == a64::OBJC_EOR_SEL && code[i] && code.get(i + 1) == Some(&true) {
            if let Some(new) = a64::objc_bucket_race(r.words, i) {
                p.edits.push(Edit { addr, old: w, new });
                p.edits.push(Edit { addr: addr + 4, old: a64::OBJC_EOR_CLS, new: a64::NOP });
                *p.counts.entry("objc cache bucket: imp 0 is a miss".into()).or_default() += 1;
            }
        }
        if let Some(o) = a64::one_word(w, rules) {
            match o {
                Ok((name, new)) => {
                    if code[i] {
                        p.edits.push(Edit { addr, old: w, new });
                        *p.counts.entry(format!("one-word {name}")).or_default() += 1;
                    } else {
                        *p.counts.entry(format!("left, not proven code: {name}")).or_default() += 1;
                    }
                }
                Err(why) => {
                    if code[i] {
                        *p.counts.entry(format!("left for the kernel: {why}")).or_default() += 1;
                    }
                }
            }
            continue;
        }
        if rules.lse {
            if let Some(l) = a64::lse_decode(w) {
                if !code[i] {
                    *p.counts.entry("left, not proven code: lse".into()).or_default() += 1;
                    continue;
                }
                if let Some(why) = a64::lse_refuses(&l) {
                    *p.counts.entry(format!("left for the kernel: lse {why}")).or_default() += 1;
                    continue;
                }
                p.sites.push(LseSite { addr, word: w, lr_dead: census::lr_dead_after(r, code, i) });
            }
        }
        if rules.fp16 && a64::fp16_lowerable(w) {
            if !code[i] {
                *p.counts.entry("left, not proven code: fp16 fcmp/fmov".into()).or_default() += 1;
                continue;
            }
            p.sites.push(LseSite { addr, word: w, lr_dead: census::lr_dead_after(r, code, i) });
        }
    }
}

/// Free slots: `(address, length)`. Sorted by address, 16-byte aligned, at least 64 bytes.
fn zero_slots(bytes: &[u8], base: u64, taken: &[(u64, u64)], out: &mut Vec<(u64, u64)>) {
    let end = base + bytes.len() as u64;
    let lo = taken.partition_point(|m| m.1 <= base);
    let mut at = base;
    let gap = |a: u64, b: u64, out: &mut Vec<(u64, u64)>| {
        let mut i = (a + 15) & !15;
        while i + 16 <= b {
            let off = (i - base) as usize;
            if bytes[off..off + 16].iter().all(|&x| x == 0) {
                let mut j = i + 16;
                while j + 16 <= b && bytes[(j - base) as usize..(j - base) as usize + 16].iter().all(|&x| x == 0) {
                    j += 16;
                }
                if j - i >= 64 {
                    out.push((i, j - i));
                }
                i = j;
            } else {
                i += 16;
            }
        }
    };
    for m in &taken[lo..] {
        if m.0 >= end {
            break;
        }
        if m.0 > at {
            gap(at, m.0, out);
        }
        at = at.max(m.1);
    }
    if end > at {
        gap(at, end, out);
    }
}

struct Allocator {
    slots: Vec<(u64, u64)>,
    used: Vec<u64>,
    bytes: u64,
}
impl Allocator {
    fn new(mut slots: Vec<(u64, u64)>) -> Allocator {
        slots.sort();
        let used = vec![0; slots.len()];
        Allocator { slots, used, bytes: 0 }
    }
    /// Lowest free address in `[lo, hi)` with room for `size` bytes.
    fn alloc(&mut self, lo: u64, hi: u64, size: u64) -> Option<u64> {
        let first = self.slots.partition_point(|s| s.0 + s.1 <= lo);
        for i in first..self.slots.len() {
            let (start, len) = self.slots[i];
            if start >= hi {
                return None;
            }
            let at = (start + self.used[i]).max(lo);
            if at >= start + len || at + size > start + len || at + size > hi {
                continue;
            }
            self.used[i] = at + size - start;
            self.bytes += size;
            return Some(at);
        }
        None
    }
}

#[derive(Default)]
struct LsePlan {
    edits: Vec<Edit>,
    /// `(address, word)` of new code in free space.
    code: Vec<(u64, u32)>,
    bl_sites: u64,
    stub_sites: u64,
    trampolines: u64,
    left_no_space: u64,
    left_sites: Vec<u64>,
    words: Vec<u32>,
    tramp_bytes: u64,
    stub_bytes: u64,
    /// FP16 fcmp/fmov sites among the sites (the counts above hold them too).
    fp16_sites: u64,
    fp16_left: u64,
}

/// Place trampolines and stubs. Zones of 16 MiB: every slot in the window reaches every site in the zone.
fn plan_lse(mut sites: Vec<LseSite>, slots: Vec<(u64, u64)>) -> LsePlan {
    sites.sort_by_key(|s| s.addr);
    let mut alloc = Allocator::new(slots);
    let mut lp = LsePlan::default();
    let mut placed: HashMap<u32, Vec<u64>> = HashMap::new();
    let mut seen_words: Vec<u32> = sites.iter().map(|s| s.word).collect();
    seen_words.sort();
    seen_words.dedup();
    lp.words = seen_words;
    lp.fp16_sites = sites.iter().filter(|s| a64::fp16_lowerable(s.word)).count() as u64;
    let mut i = 0;
    while i < sites.len() {
        let zone_start = sites[i].addr & !(ZONE - 1);
        let zone_end = zone_start + ZONE;
        let (lo, hi) = (zone_end.saturating_sub(REACH), zone_start + REACH);
        let mut j = i;
        while j < sites.len() && sites[j].addr < zone_end {
            let s = sites[j];
            j += 1;
            let site_edit = |target: u64, link: bool| -> u32 {
                let d = ((target as i64 - s.addr as i64) / 4) as i32;
                if link {
                    enc::bl_words(d)
                } else {
                    enc::b_words(d)
                }
            };
            // A trampoline already placed for this word that the whole zone reaches, else a new one.
            let tramp = |lp: &mut LsePlan,
                         alloc: &mut Allocator,
                         placed: &mut HashMap<u32, Vec<u64>>,
                         near: Option<u64>|
             -> Option<u64> {
                let list = placed.entry(s.word).or_default();
                if let Some(&t) =
                    list.iter().rev().find(|&&t| t >= lo && t < hi && near.is_none_or(|n| t.abs_diff(n) < REACH))
                {
                    return Some(t);
                }
                let body = a64::trampoline_for(s.word).expect("a site word has a trampoline");
                let size = body.len() as u64 * 4;
                let (a, b) = match near {
                    Some(n) => (lo.max(n.saturating_sub(REACH)), hi.min(n + REACH)),
                    None => (lo, hi),
                };
                let t = alloc.alloc(a, b, size)?;
                for (k, w) in body.iter().enumerate() {
                    lp.code.push((t + k as u64 * 4, *w));
                }
                lp.trampolines += 1;
                lp.tramp_bytes += size;
                list.push(t);
                Some(t)
            };
            if s.lr_dead {
                match tramp(&mut lp, &mut alloc, &mut placed, None) {
                    Some(t) => {
                        lp.edits.push(Edit { addr: s.addr, old: s.word, new: site_edit(t, true) });
                        lp.bl_sites += 1;
                    }
                    None => {
                        lp.left_no_space += 1;
                        lp.left_sites.push(s.addr);
                    }
                }
            } else {
                let Some(stub) = alloc.alloc(lo, hi, STUB_BYTES) else {
                    lp.left_no_space += 1;
                    lp.left_sites.push(s.addr);
                    continue;
                };
                let Some(t) = tramp(&mut lp, &mut alloc, &mut placed, Some(stub)) else {
                    lp.left_no_space += 1;
                    lp.left_sites.push(s.addr);
                    continue;
                };
                let words = a64::lse_stub(
                    ((t as i64 - (stub as i64 + 4)) / 4) as i32,
                    ((s.addr as i64 + 4 - (stub as i64 + 12)) / 4) as i32,
                );
                for (k, w) in words.iter().enumerate() {
                    lp.code.push((stub + k as u64 * 4, *w));
                }
                lp.edits.push(Edit { addr: s.addr, old: s.word, new: site_edit(stub, false) });
                lp.stub_sites += 1;
                lp.stub_bytes += STUB_BYTES;
            }
        }
        i = j;
    }
    lp.fp16_left = lp
        .left_sites
        .iter()
        .filter(|&&a| {
            sites.binary_search_by_key(&a, |s| s.addr).ok().is_some_and(|k| a64::fp16_lowerable(sites[k].word))
        })
        .count() as u64;
    lp
}

/// Read-write file mapping of an output file.
struct RwMap {
    ptr: *mut u8,
    len: usize,
}
unsafe impl Send for RwMap {}
unsafe impl Sync for RwMap {}
impl RwMap {
    fn open(path: &Path) -> Result<RwMap> {
        let f = OpenOptions::new().read(true).write(true).open(path)?;
        let len = f.metadata()?.len() as usize;
        if len == 0 {
            return Ok(RwMap { ptr: std::ptr::NonNull::<u8>::dangling().as_ptr(), len: 0 });
        }
        // SAFETY: shared writable mapping of a file this process just made and only it uses; bounds checked by slices.
        let ptr = unsafe {
            libc::mmap(
                std::ptr::null_mut(),
                len,
                libc::PROT_READ | libc::PROT_WRITE,
                libc::MAP_SHARED,
                f.as_raw_fd(),
                0,
            )
        };
        if ptr == libc::MAP_FAILED {
            bail!("mmap {}", path.display());
        }
        Ok(RwMap { ptr: ptr as *mut u8, len })
    }
    fn bytes(&mut self) -> &mut [u8] {
        // SAFETY: the mapping made in open(), exclusive by &mut self.
        unsafe { std::slice::from_raw_parts_mut(self.ptr, self.len) }
    }
}
impl Drop for RwMap {
    fn drop(&mut self) {
        if self.len != 0 {
            // SAFETY: the mapping of open().
            unsafe {
                libc::msync(self.ptr as *mut libc::c_void, self.len, libc::MS_SYNC);
                libc::munmap(self.ptr as *mut libc::c_void, self.len);
            }
        }
    }
}

fn hex(b: &[u8]) -> String {
    b.iter().fold(String::new(), |mut s, x| {
        let _ = write!(s, "{x:02x}");
        s
    })
}

fn be32(b: &[u8], at: usize) -> Result<u32> {
    let s = b.get(at..at + 4).ok_or_else(|| anyhow!("signature read at {at:#x} out of range"))?;
    Ok(u32::from_be_bytes(s.try_into().unwrap()))
}

/// `(offset, length)` of each CodeDirectory blob of an embedded signature at `sig`.
fn code_directories(d: &[u8], sig: usize) -> Result<Vec<(usize, usize)>> {
    if be32(d, sig)? != CSMAGIC_EMBEDDED {
        bail!("no embedded signature at {sig:#x}");
    }
    let count = be32(d, sig + 8)? as usize;
    let mut out = Vec::new();
    for slot in 0..count {
        let at = be32(d, sig + 12 + 8 * slot + 4)? as usize;
        if be32(d, sig + at)? == CSMAGIC_CD {
            out.push((sig + at, be32(d, sig + at + 4)? as usize));
        }
    }
    if out.is_empty() {
        bail!("no CodeDirectory");
    }
    Ok(out)
}

/// Pure-Rust FIPS 180-4 SHA-1 for legacy CodeDirectory slots (`hash_type == 1`), avoiding extra crate dependencies.
fn sha1_digest(data: &[u8]) -> [u8; 20] {
    let mut h: [u32; 5] = [0x6745_2301, 0xefcd_ab89, 0x98ba_dcfe, 0x1032_5476, 0xc3d2_e1f0];
    let bit_len = (data.len() as u64).wrapping_mul(8);
    let mut padded = Vec::with_capacity((data.len() + 9).div_ceil(64) * 64);
    padded.extend_from_slice(data);
    padded.push(0x80);
    while padded.len() % 64 != 56 {
        padded.push(0);
    }
    padded.extend_from_slice(&bit_len.to_be_bytes());
    let mut w = [0u32; 80];
    for chunk in padded.as_chunks::<64>().0 {
        for (i, word) in chunk.as_chunks::<4>().0.iter().enumerate() {
            w[i] = u32::from_be_bytes(*word);
        }
        for i in 16..80 {
            w[i] = (w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16]).rotate_left(1);
        }
        let (mut a, mut b, mut c, mut d, mut e) = (h[0], h[1], h[2], h[3], h[4]);
        for (i, &wi) in w.iter().enumerate() {
            let (f, k) = match i {
                0..=19 => ((b & c) | ((!b) & d), 0x5a82_7999u32),
                20..=39 => (b ^ c ^ d, 0x6ed9_eba1u32),
                40..=59 => ((b & c) | (b & d) | (c & d), 0x8f1b_bcdcu32),
                _ => (b ^ c ^ d, 0xca62_c1d6u32),
            };
            let temp = a.rotate_left(5).wrapping_add(f).wrapping_add(e).wrapping_add(k).wrapping_add(wi);
            e = d;
            d = c;
            c = b.rotate_left(30);
            b = a;
            a = temp;
        }
        h[0] = h[0].wrapping_add(a);
        h[1] = h[1].wrapping_add(b);
        h[2] = h[2].wrapping_add(c);
        h[3] = h[3].wrapping_add(d);
        h[4] = h[4].wrapping_add(e);
    }
    let mut out = [0u8; 20];
    for (i, word) in h.iter().enumerate() {
        out[i * 4..i * 4 + 4].copy_from_slice(&word.to_be_bytes());
    }
    out
}

fn hash_page(hash_type: u8, page: &[u8]) -> Vec<u8> {
    match hash_type {
        1 => sha1_digest(page).to_vec(),
        _ => Sha256::digest(page).to_vec(),
    }
}

/// Recompute every code slot of every CodeDirectory. `base` = start of the thin slice in `d`. Returns the cdhash (SHA-256 CD).
fn rehash_in_place(d: &mut [u8], base: usize, sig: usize) -> Result<String> {
    let dirs = code_directories(&d[base..], sig)?;
    let mut cdhash = String::new();
    for (cd, length) in dirs {
        let cd = base + cd;
        let hash_offset = be32(d, cd + 16)? as usize;
        let slots = be32(d, cd + 28)? as usize;
        let limit = be32(d, cd + 32)? as usize;
        let (hash_size, hash_type, page_shift) = (d[cd + 36] as usize, d[cd + 37], d[cd + 39]);
        if page_shift == 0 || hash_type == 0 || hash_type > 4 {
            bail!("CodeDirectory with page shift {page_shift}, hash type {hash_type}");
        }
        let page = 1usize << page_shift;
        let code = &d[base..base + limit];
        let hashes: Vec<Vec<u8>> = (0..slots)
            .into_par_iter()
            .map(|i| {
                let a = i * page;
                let b = ((i + 1) * page).min(limit);
                let mut h = hash_page(hash_type, &code[a.min(limit)..b]);
                h.truncate(hash_size);
                h
            })
            .collect();
        for (i, h) in hashes.iter().enumerate() {
            let at = cd + hash_offset + hash_size * i;
            d[at..at + hash_size].copy_from_slice(h);
        }
        let digest = hash_page(hash_type, &d[cd..cd + length]);
        if hash_type == 2 || cdhash.is_empty() {
            cdhash = hex(&digest[..20]);
        }
    }
    Ok(cdhash)
}

/// New embedded signature with `page_shift` pages, CodeDirectory header, identifier and special slots kept.
/// Returns `(blob, cdhash)`.
fn rebuilt_signature(code: &[u8], sig: &[u8], page_shift: u32) -> Result<(Vec<u8>, String)> {
    if be32(sig, 0)? != CSMAGIC_EMBEDDED {
        bail!("no embedded signature");
    }
    let count = be32(sig, 8)? as usize;
    let mut blobs: Vec<(u32, Vec<u8>)> = Vec::new();
    let mut cdhash = None;
    for slot in 0..count {
        let kind = be32(sig, 12 + 8 * slot)?;
        let at = be32(sig, 16 + 8 * slot)? as usize;
        let magic = be32(sig, at)?;
        let len = be32(sig, at + 4)? as usize;
        let blob = sig.get(at..at + len).ok_or_else(|| anyhow!("blob out of range"))?;
        if magic == CSMAGIC_CD {
            if cdhash.is_some() {
                bail!("two CodeDirectories in a cache file");
            }
            let hash_offset = be32(blob, 16)? as usize;
            let limit = be32(blob, 32)? as usize;
            if (blob[36], blob[37]) != (32, 2) || limit != code.len() {
                bail!("CodeDirectory is not SHA-256 over the whole file");
            }
            let page = 1usize << page_shift;
            let slots = limit.div_ceil(page);
            let mut header = blob[..hash_offset].to_vec();
            header[4..8].copy_from_slice(&((hash_offset + 32 * slots) as u32).to_be_bytes());
            header[28..32].copy_from_slice(&(slots as u32).to_be_bytes());
            header[39] = page_shift as u8;
            let hashes: Vec<[u8; 32]> = (0..slots)
                .into_par_iter()
                .map(|i| Sha256::digest(&code[i * page..((i + 1) * page).min(limit)]).into())
                .collect();
            let mut out = header;
            for h in hashes {
                out.extend_from_slice(&h);
            }
            cdhash = Some(hex(&Sha256::digest(&out)[..20]));
            blobs.push((kind, out));
        } else {
            blobs.push((kind, blob.to_vec()));
        }
    }
    let mut offset = 12 + 8 * count;
    let mut index = Vec::new();
    for (kind, blob) in &blobs {
        index.extend_from_slice(&kind.to_be_bytes());
        index.extend_from_slice(&(offset as u32).to_be_bytes());
        offset += blob.len();
    }
    let mut out = Vec::with_capacity(offset);
    out.extend_from_slice(&CSMAGIC_EMBEDDED.to_be_bytes());
    out.extend_from_slice(&(offset as u32).to_be_bytes());
    out.extend_from_slice(&(count as u32).to_be_bytes());
    out.extend_from_slice(&index);
    for (_, blob) in &blobs {
        out.extend_from_slice(blob);
    }
    Ok((out, cdhash.ok_or_else(|| anyhow!("no CodeDirectory"))?))
}

/// Length `rebuilt_signature` will give, before the header it hashes is final.
fn rebuilt_length(sig: &[u8], page_shift: u32, limit: usize) -> Result<usize> {
    let count = be32(sig, 8)? as usize;
    let mut total = 12 + 8 * count;
    for slot in 0..count {
        let at = be32(sig, 16 + 8 * slot)? as usize;
        let mut len = be32(sig, at + 4)? as usize;
        if be32(sig, at)? == CSMAGIC_CD {
            len = be32(sig, at + 16)? as usize + 32 * limit.div_ceil(1usize << page_shift);
        }
        total += len;
    }
    Ok(total)
}

/// RFC 2104 HMAC-SHA256 using `sha2::Sha256` (zero extra external crates).
fn hmac_sha256_with_key(key: &[u8], data: &[u8]) -> [u8; 32] {
    let mut k_block = [0u8; 64];
    if key.len() > 64 {
        let digest = Sha256::digest(key);
        k_block[..32].copy_from_slice(&digest);
    } else {
        k_block[..key.len()].copy_from_slice(key);
    }
    let mut ipad = [0x36u8; 64];
    let mut opad = [0x5cu8; 64];
    for i in 0..64 {
        ipad[i] ^= k_block[i];
        opad[i] ^= k_block[i];
    }
    let mut inner = Sha256::new();
    inner.update(ipad);
    inner.update(data);
    let inner_digest = inner.finalize();

    let mut outer = Sha256::new();
    outer.update(opad);
    outer.update(inner_digest);
    outer.finalize().into()
}

fn hmac_sha256(data: &[u8]) -> [u8; 32] {
    hmac_sha256_with_key(&FIPS_KEY, data)
}

struct FipsSeal {
    image_addr: u64,
    file: usize,
    field: usize,
    text: usize,
    size: usize,
    path: String,
}

/// corecrypto FIPS POST HMAC fields, only where the original field proves the contract on the original code.
fn fips_seals(cache: &Cache) -> Result<Vec<FipsSeal>> {
    let mut out = Vec::new();
    for (address, path) in &cache.images {
        let head = cache.read(*address, 32)?;
        let head = cache.read(*address, 32 + dsc::u32_at(head, 20)? as usize)?;
        let m = Macho::parse(head)?;
        let Some(field) = m.sections.iter().find(|s| s.name == "__fips_hmacs") else {
            continue;
        };
        if field.size != 32 {
            continue;
        }
        let Some(text) =
            m.sections.iter().find(|s| s.name == "__text" && (s.segment == "__TEXT" || s.segment == "__TEXT_EXEC"))
        else {
            continue;
        };
        if text.fileoff as u64 != text.addr - *address {
            continue;
        }
        let (Some((tf, to, room)), Some((ff, fo, _))) = (cache.locate(text.addr), cache.locate(field.addr)) else {
            continue;
        };
        if room < text.size || tf != ff {
            continue;
        }
        let d = cache.files[tf].data();
        let code = &d[to..to + text.size as usize];
        if hmac_sha256(code)[..] != d[fo..fo + 32] {
            continue;
        }
        out.push(FipsSeal {
            image_addr: *address,
            file: tf,
            field: fo,
            text: to,
            size: text.size as usize,
            path: path.clone(),
        });
    }
    Ok(out)
}

#[derive(Default)]
struct Totals {
    counts: BTreeMap<String, u64>,
}
impl Totals {
    fn add(&mut self, m: &BTreeMap<String, u64>) {
        for (k, v) in m {
            *self.counts.entry(k.clone()).or_default() += v;
        }
    }
}

fn lse_summary(s: &mut String, lp: &LsePlan, slot_total: u64) {
    let _ = writeln!(s, "| LSE sites: bl to a shared trampoline | {} |", lp.bl_sites);
    let _ = writeln!(s, "| LSE sites: b to a stub that saves x30 | {} |", lp.stub_sites);
    let _ = writeln!(s, "| LSE sites: no free space in reach (left for the kernel) | {} |", lp.left_no_space);
    let _ = writeln!(s, "| trampolines placed / unique LSE words | {} / {} |", lp.trampolines, lp.words.len());
    let _ = writeln!(s, "| bytes used: trampolines + stubs | {} + {} |", lp.tramp_bytes, lp.stub_bytes);
    let _ = writeln!(
        s,
        "| free r-x bytes offered (zero runs of 64 bytes or more outside sections, plus dead images) | {slot_total} |"
    );
    let _ = writeln!(
        s,
        "| FP16 fcmp/fcmpe/fmov-imm sites through a trampoline (counted in the LSE rows above) / left for the kernel | {} / {} |",
        lp.fp16_sites - lp.fp16_left,
        lp.fp16_left
    );
}

pub fn run(
    cache_path: Option<&Path>,
    machos: &[PathBuf],
    outdir: &Path,
    rules: &str,
    page_shift: u32,
    dead: &[String],
    plan_only: bool,
) -> Result<()> {
    let rules = Rules::parse(rules).map_err(|e| anyhow!(e))?;
    if !plan_only {
        if outdir.exists() && fs::read_dir(outdir)?.next().is_some() {
            bail!("{} exists and is not empty: the tool never writes over old output", outdir.display());
        }
        fs::create_dir_all(outdir)?;
    } else {
        fs::create_dir_all(outdir)?;
    }
    let tmp = outdir.join("tmp");
    let mut report = String::from("# a64-lower report\n\n");
    let _ = writeln!(report, "Rules: {rules:?}. Page shift: {page_shift} (0 = keep). Dead images: {dead:?}.\n");
    if let Some(c) = cache_path {
        lower_cache(c, outdir, &tmp, &rules, page_shift, dead, plan_only, &mut report)?;
    }
    if !machos.is_empty() {
        lower_machos(machos, outdir, &tmp, &rules, plan_only, &mut report)?;
    }
    let _ = fs::remove_dir_all(&tmp);
    fs::write(outdir.join("lower-report.md"), &report)?;
    print!("{report}");
    Ok(())
}

/// A dead image can still be a dependent of a daemon: dyld then maps it and runs its load-time code. Trampolines in its
/// `__text` would turn that code into a stray `add sp, sp, #176`. So a dead image must have no such load-time code.
fn dead_image_runs_code(m: &Macho) -> Option<String> {
    m.sections.iter().find_map(|s| match s.flags & 0xff {
        0x09 | 0x15 | 0x16 if s.size != 0 => Some(format!("section {} has {} bytes of initializers", s.name, s.size)),
        _ if (s.name == "__objc_nlclslist" || s.name == "__objc_nlcatlist") && s.size != 0 => {
            Some(format!("section {} has +load code", s.name))
        }
        _ => None,
    })
}

#[allow(clippy::too_many_arguments)]
fn lower_cache(
    main: &Path,
    outdir: &Path,
    tmp: &Path,
    rules: &Rules,
    page_shift: u32,
    dead: &[String],
    plan_only: bool,
    report: &mut String,
) -> Result<()> {
    let started = std::time::Instant::now();
    let cache = Cache::open(main)?;
    let units = census::cache_units(&cache)?;
    eprintln!("[{:?}] {} units", started.elapsed(), units.len());
    let invalid = census::undecodable_words(&units, tmp)?;
    eprintln!("[{:?}] decoded", started.elapsed());
    let is_dead = |u: &Unit| dead.iter().any(|d| u.name.contains(d.as_str()));
    let plans: Vec<UnitPlan> =
        units.par_iter().filter(|u| !is_dead(u)).map(|u| plan_unit(u, &invalid, rules)).collect();
    let mut totals = Totals::default();
    let mut edits = Vec::new();
    let mut sites = Vec::new();
    for p in plans {
        totals.add(&p.counts);
        edits.extend(p.edits);
        sites.extend(p.sites);
    }
    drop(invalid);
    eprintln!("[{:?}] planned {} one-word edits, {} LSE sites", started.elapsed(), edits.len(), sites.len());

    // Free space
    let mut taken: Vec<(u64, u64)> = Vec::new();
    let mut dead_text: Vec<(u64, u64)> = Vec::new();
    for (address, path) in &cache.images {
        let head = cache.read(*address, 32)?;
        let size = dsc::u32_at(head, 20)? as u64;
        let m = Macho::parse(cache.read(*address, 32 + size as usize)?)?;
        taken.push((*address, *address + 32 + size));
        let d = dead.iter().any(|x| path.contains(x.as_str()));
        if d {
            if let Some(why) = dead_image_runs_code(&m) {
                bail!("--dead-image {path}: {why}: dyld runs it at load, and its __text would hold trampolines");
            }
        }
        for s in &m.sections {
            taken.push((s.addr, s.addr + s.size));
            if d && s.flags & dsc::SECTION_INSTRUCTIONS != 0 && s.size >= 64 && s.name == "__text" {
                dead_text.push((s.addr, s.size));
            }
        }
    }
    // The headers are in the r-x mappings and hold long zero runs. Code written there breaks dyld.
    taken.extend(cache.reserved_ranges()?);
    taken.sort();
    let mut slots = dead_text.clone();
    for (start, size, file, fileoff) in cache.executable_regions() {
        let d = cache.files[file].data();
        if let Some(b) = d.get(fileoff as usize..(fileoff + size) as usize) {
            zero_slots(b, start, &taken, &mut slots);
        }
    }
    let slot_total: u64 = slots.iter().map(|s| s.1).sum();
    let lp = plan_lse(sites, slots);
    if plan_only {
        // Image placement and sites with no space, to choose --dead-image
        let mut t = String::from("address\tfile\ttext_bytes\timage\n");
        for (address, path) in &cache.images {
            let head = cache.read(*address, 32)?;
            let m = Macho::parse(cache.read(*address, 32 + dsc::u32_at(head, 20)? as usize)?)?;
            let text: u64 = m.instruction_sections().filter(|s| s.name == "__text").map(|s| s.size).sum();
            let f = cache.locate(*address).map(|l| cache.files[l.0].suffix.clone()).unwrap_or_default();
            let _ = writeln!(t, "{address:#x}\t{f}\t{text}\t{path}");
        }
        fs::write(outdir.join("images-layout.tsv"), t)?;
        let mut t = String::from("address\n");
        for a in &lp.left_sites {
            let _ = writeln!(t, "{a:#x}");
        }
        fs::write(outdir.join("left-sites.txt"), t)?;
    }
    eprintln!(
        "[{:?}] LSE plan: {} bl, {} stub, {} no space, {} trampolines, {} + {} bytes",
        started.elapsed(),
        lp.bl_sites,
        lp.stub_sites,
        lp.left_no_space,
        lp.trampolines,
        lp.tramp_bytes,
        lp.stub_bytes
    );
    let mut s = String::new();
    let _ = writeln!(s, "## Cache `{}`\n\n| What | Count |\n|---|---:|", main.display());
    for (k, v) in &totals.counts {
        let _ = writeln!(s, "| {k} | {v} |");
    }
    lse_summary(&mut s, &lp, slot_total);
    // Slide counts
    let mut auth_entries = 0u64;
    for f in &cache.files {
        for m in f.slid.iter().filter(|m| m.slide_size != 0) {
            auth_entries += dsc::walk_slide_v5(f, m, |_, _| {})?.auth;
        }
    }
    let _ = writeln!(
        s,
        "| slide info v5 auth rebases {} | {auth_entries} |",
        if rules.slide { "rewritten to plain" } else { "left (rule off)" }
    );
    report.push_str(&s);
    let mut wlist = String::new();
    for w in &lp.words {
        let _ = writeln!(wlist, "{w:#010x}");
    }
    fs::write(outdir.join("lse-words.txt"), wlist)?;
    if plan_only {
        return Ok(());
    }

    // Copy, skipping the unmapped .symbols file
    let mut out_paths = Vec::new();
    for f in &cache.files {
        let name = f.path.file_name().ok_or_else(|| anyhow!("no file name"))?;
        let target = outdir.join(name);
        fs::copy(&f.path, &target).with_context(|| format!("copy to {}", target.display()))?;
        out_paths.push(target);
    }
    eprintln!("[{:?}] copied", started.elapsed());
    let mut maps = out_paths.iter().map(|p| RwMap::open(p)).collect::<Result<Vec<_>>>()?;
    let mut changed = vec![false; cache.files.len()];
    // Apply: old value checked first
    let locate = |addr: u64| -> Result<(usize, usize)> {
        let (f, off, _) = cache.locate(addr).ok_or_else(|| anyhow!("{addr:#x} not mapped"))?;
        Ok((f, off))
    };
    for e in edits.iter().chain(lp.edits.iter()) {
        let (f, off) = locate(e.addr)?;
        let d = maps[f].bytes();
        let old = u32::from_le_bytes(d[off..off + 4].try_into().unwrap());
        if old != e.old {
            bail!("{:#x}: expected {:#x}, found {:#x}", e.addr, e.old, old);
        }
        d[off..off + 4].copy_from_slice(&e.new.to_le_bytes());
        changed[f] = true;
    }
    let in_dead = |addr: u64| dead_text.iter().any(|t| addr >= t.0 && addr < t.0 + t.1);
    for (addr, w) in &lp.code {
        let (f, off) = locate(*addr)?;
        let d = maps[f].bytes();
        let old = u32::from_le_bytes(d[off..off + 4].try_into().unwrap());
        if old != 0 && !in_dead(*addr) {
            bail!("trampoline at {addr:#x} lands on nonzero word {old:#x}");
        }
        d[off..off + 4].copy_from_slice(&w.to_le_bytes());
        changed[f] = true;
    }
    eprintln!("[{:?}] code written", started.elapsed());
    // Slide
    if rules.slide {
        for (i, f) in cache.files.iter().enumerate() {
            let mut writes = Vec::new();
            for m in f.slid.iter().filter(|m| m.slide_size != 0) {
                dsc::walk_slide_v5(f, m, |at, e| {
                    if e.auth() {
                        writes.push((at, e.as_plain()));
                    }
                })?;
            }
            if !writes.is_empty() {
                let d = maps[i].bytes();
                for (at, v) in writes {
                    d[at..at + 8].copy_from_slice(&v.to_le_bytes());
                }
                changed[i] = true;
            }
        }
        eprintln!("[{:?}] slide info rewritten", started.elapsed());
    }
    // FIPS seals
    let seals = fips_seals(&cache)?;
    let mut seal_lines = String::new();
    for seal in &seals {
        let d = maps[seal.file].bytes();
        let mac = hmac_sha256(&d[seal.text..seal.text + seal.size]);
        d[seal.field..seal.field + 32].copy_from_slice(&mac);
        changed[seal.file] = true;
        let _ = writeln!(seal_lines, "| FIPS HMAC resealed | {} |", seal.path);
    }
    report.push_str(&seal_lines);
    drop(maps);
    // Sign
    let mut cd = String::from("file\torig_cdhash\tnew_cdhash\tsha256\tsize\n");
    for (i, f) in cache.files.iter().enumerate() {
        let path = &out_paths[i];
        if f.sig_size == 0 {
            continue;
        }
        let orig = code_directories(f.data(), f.sig_offset as usize)?;
        let (ocd, olen) = orig[0];
        let orig_cdhash = hex(&Sha256::digest(&f.data()[ocd..ocd + olen])[..20]);
        let new_cdhash = if page_shift != 0 {
            let sig = f.data()[f.sig_offset as usize..(f.sig_offset + f.sig_size) as usize].to_vec();
            let limit = f.sig_offset as usize;
            let length = rebuilt_length(&sig, page_shift, limit)?;
            let new_size = length.div_ceil(SIGNATURE_ALIGN) * SIGNATURE_ALIGN;
            let mut file = OpenOptions::new().read(true).write(true).open(path)?;
            {
                let mut m = RwMap::open(path)?;
                let d = m.bytes();
                d[HEADER_SIGNATURE_SIZE..HEADER_SIGNATURE_SIZE + 8].copy_from_slice(&(new_size as u64).to_le_bytes());
                let code = &d[..limit];
                let (blob, hash) = rebuilt_signature(code, &sig, page_shift)?;
                if blob.len() != length {
                    bail!("{}: signature length changed", path.display());
                }
                drop(m);
                file.set_len(limit as u64)?;
                file.seek(SeekFrom::Start(limit as u64))?;
                file.write_all(&blob)?;
                file.set_len((limit + new_size) as u64)?;
                hash
            }
        } else if changed[i] {
            let mut m = RwMap::open(path)?;
            rehash_in_place(m.bytes(), 0, f.sig_offset as usize)?
        } else {
            orig_cdhash.clone()
        };
        let map = Map::open(path)?;
        let sha: [u8; 32] = sha256_par(map.bytes());
        let _ = writeln!(
            cd,
            "{}\t{orig_cdhash}\t{new_cdhash}\t{}\t{}",
            path.file_name().unwrap().to_string_lossy(),
            hex(&sha),
            map.bytes().len()
        );
    }
    fs::write(outdir.join("cdhashes.tsv"), cd)?;
    eprintln!("[{:?}] signed", started.elapsed());
    Ok(())
}

/// Plain SHA-256 of a file's bytes.
fn sha256_par(d: &[u8]) -> [u8; 32] {
    Sha256::digest(d).into()
}

fn lower_machos(
    paths: &[PathBuf],
    outdir: &Path,
    tmp: &Path,
    rules: &Rules,
    plan_only: bool,
    report: &mut String,
) -> Result<()> {
    let mut files: Vec<(PathBuf, PathBuf)> = Vec::new(); // (source, relative)
    for p in paths {
        if p.is_dir() {
            let mut list = Vec::new();
            census::walk(p, &mut list)?;
            list.sort();
            for f in list {
                let rel = f.strip_prefix(p)?.to_path_buf();
                files.push((f, rel));
            }
        } else {
            let name = p.file_name().ok_or_else(|| anyhow!("no file name in {}", p.display()))?;
            files.push((p.clone(), PathBuf::from(name)));
        }
    }
    let maps = files.iter().map(|(f, _)| Map::open(f)).collect::<Result<Vec<_>>>()?;
    struct Slice<'a> {
        file: usize,
        off: usize,
        macho: Macho,
        unit: Unit<'a>,
    }
    let mut slices = Vec::new();
    for (i, m) in maps.iter().enumerate() {
        let d = m.bytes();
        let all = dsc::macho_slices(d);
        let plain_too = all.iter().any(|(o, l)| Macho::parse(&d[*o..*o + *l]).is_ok_and(|x| x.cpusubtype & 0xff != 2));
        if plain_too {
            continue; // a fat file with a plain arm64 slice: the kernel takes that slice; the arm64e one stays unused
        }
        for (off, len) in all {
            let s = &d[off..off + len];
            let Ok(macho) = Macho::parse(s) else { continue };
            if macho.cpusubtype & 0xff != 2 {
                continue;
            }
            let unit = census::macho_unit(files[i].1.display().to_string(), s, &macho);
            slices.push(Slice { file: i, off, macho, unit });
        }
    }
    let units: Vec<&Unit> = slices.iter().map(|s| &s.unit).collect();
    let invalid = {
        let owned: Vec<Unit> = units
            .iter()
            .map(|u| Unit {
                name: u.name.clone(),
                root: true,
                file: None,
                ranges: u.ranges.clone(),
                starts: Vec::new(),
                symbols: Vec::new(),
            })
            .collect();
        census::undecodable_words(&owned, tmp)?
    };
    // Plan per slice
    struct Done {
        file: usize,
        off: usize,
        edits: Vec<(usize, u32, u32)>,
        code: Vec<(usize, u32)>,
        counts: BTreeMap<String, u64>,
        lp_bl: u64,
        lp_stub: u64,
        lp_left: u64,
        lp_bytes: u64,
        slot_total: u64,
        words: Vec<u32>,
    }
    let done: Vec<Done> = slices
        .par_iter()
        .map(|sl| {
            let d = maps[sl.file].bytes();
            let s = &d[sl.off..];
            let plan = plan_unit(&sl.unit, &invalid, rules);
            let text = sl.macho.segment("__TEXT");
            let mut slots = Vec::new();
            if let Some(t) = text {
                let mut taken: Vec<(u64, u64)> = vec![(t.vmaddr, t.vmaddr + 32 + sl.macho.sizeofcmds as u64)];
                for x in &sl.macho.sections {
                    taken.push((x.addr, x.addr + x.size));
                }
                taken.sort();
                if let Some(b) = s.get(t.fileoff as usize..(t.fileoff + t.filesize) as usize) {
                    zero_slots(b, t.vmaddr, &taken, &mut slots);
                }
            }
            let slot_total: u64 = slots.iter().map(|x| x.1).sum();
            let lp = plan_lse(plan.sites, slots);
            let map_off = |addr: u64| -> Option<usize> {
                sl.macho
                    .segments
                    .iter()
                    .find(|g| addr >= g.vmaddr && addr < g.vmaddr + g.vmsize)
                    .map(|g| (addr - g.vmaddr + g.fileoff) as usize)
            };
            let edits = plan
                .edits
                .iter()
                .chain(lp.edits.iter())
                .filter_map(|e| Some((map_off(e.addr)?, e.old, e.new)))
                .collect();
            let code = lp.code.iter().filter_map(|(a, w)| Some((map_off(*a)?, *w))).collect();
            Done {
                file: sl.file,
                off: sl.off,
                edits,
                code,
                counts: plan.counts,
                lp_bl: lp.bl_sites,
                lp_stub: lp.stub_sites,
                lp_left: lp.left_no_space,
                lp_bytes: lp.tramp_bytes + lp.stub_bytes,
                slot_total,
                words: lp.words,
            }
        })
        .collect();
    // Totals
    let mut totals = Totals::default();
    let (mut bl, mut stub, mut left, mut bytes, mut slot_bytes) = (0u64, 0u64, 0u64, 0u64, 0u64);
    let mut left_binaries = 0u64;
    let mut table =
        String::from("file\tone_word_edits\tlse_bl\tlse_stub\tlse_left_no_space\ttramp_bytes\tfree_bytes\n");
    let mut words: Vec<u32> = Vec::new();
    for x in &done {
        totals.add(&x.counts);
        bl += x.lp_bl;
        stub += x.lp_stub;
        left += x.lp_left;
        bytes += x.lp_bytes;
        slot_bytes += x.slot_total;
        if x.lp_left != 0 {
            left_binaries += 1;
        }
        words.extend_from_slice(&x.words);
        let _ = writeln!(
            table,
            "{}\t{}\t{}\t{}\t{}\t{}\t{}",
            files[x.file].1.display(),
            x.edits.len(),
            x.lp_bl,
            x.lp_stub,
            x.lp_left,
            x.lp_bytes,
            x.slot_total
        );
    }
    fs::write(outdir.join("macho-lowered.tsv"), table)?;
    let mut s = String::new();
    let _ = writeln!(
        s,
        "\n## Mach-O files\n\nFiles {}; arm64e slices lowered {}.\n\n| What | Count |\n|---|---:|",
        files.len(),
        done.len()
    );
    for (k, v) in &totals.counts {
        let _ = writeln!(s, "| {k} | {v} |");
    }
    let _ = writeln!(s, "| LSE sites: bl / stub | {bl} / {stub} |");
    let _ = writeln!(
        s,
        "| LSE sites left, no free space in the file's __TEXT (for the kernel) | {left} in {left_binaries} files |"
    );
    let _ = writeln!(s, "| trampoline + stub bytes / free __TEXT bytes | {bytes} / {slot_bytes} |");
    report.push_str(&s);
    if plan_only {
        return Ok(());
    }
    let root = outdir.join("macho");
    // Copy + apply
    let by_file: BTreeMap<usize, Vec<&Done>> = done.iter().fold(BTreeMap::new(), |mut m, d| {
        m.entry(d.file).or_default().push(d);
        m
    });
    files.par_iter().enumerate().try_for_each(|(i, (src, rel))| -> Result<()> {
        let target = root.join(rel);
        if let Some(p) = target.parent() {
            fs::create_dir_all(p)?;
        }
        fs::copy(src, &target)?;
        let Some(list) = by_file.get(&i) else {
            return Ok(());
        };
        let mut m = RwMap::open(&target)?;
        let d = m.bytes();
        for x in list {
            for (off, old, new) in &x.edits {
                let at = x.off + off;
                let cur = u32::from_le_bytes(d[at..at + 4].try_into().unwrap());
                if cur != *old {
                    bail!("{}: {off:#x}: expected {old:#x}, found {cur:#x}", rel.display());
                }
                d[at..at + 4].copy_from_slice(&new.to_le_bytes());
            }
            for (off, w) in &x.code {
                let at = x.off + off;
                let cur = u32::from_le_bytes(d[at..at + 4].try_into().unwrap());
                if cur != 0 {
                    bail!("{}: trampoline at {off:#x} lands on nonzero word {cur:#x}", rel.display());
                }
                d[at..at + 4].copy_from_slice(&w.to_le_bytes());
            }
            // CPU_SUBTYPE_ARM64_ALL: the header, and the fat entry if this is a fat file
            d[x.off + 8..x.off + 12].copy_from_slice(&0u32.to_le_bytes());
            if x.off != 0 {
                let n = u32::from_be_bytes(d[4..8].try_into().unwrap()) as usize;
                for e in 0..n {
                    let a = 8 + e * 20;
                    if u32::from_be_bytes(d[a + 8..a + 12].try_into().unwrap()) as usize == x.off {
                        d[a + 4..a + 8].copy_from_slice(&0u32.to_be_bytes());
                    }
                }
            }
            let s = &d[x.off..];
            let m = Macho::parse(s)?;
            if let Some((sig, _)) = m.code_signature {
                rehash_in_place(d, x.off, sig as usize)?;
            }
        }
        Ok(())
    })?;
    Ok(())
}

struct TempDir(PathBuf);
impl TempDir {
    fn new(prefix: &str) -> Result<Self> {
        static NEXT: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(0);
        let n = NEXT.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
        let p = std::env::temp_dir().join(format!("{prefix}-{}-{n}", std::process::id()));
        let _ = fs::remove_dir_all(&p);
        fs::create_dir_all(&p)?;
        Ok(TempDir(p))
    }
    fn path(&self) -> &Path {
        &self.0
    }
}
impl Drop for TempDir {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

fn merge_ranges(ranges: &mut Vec<(u64, u64)>) {
    ranges.sort_unstable();
    let mut merged: Vec<(u64, u64)> = Vec::with_capacity(ranges.len());
    for (lo, hi) in ranges.drain(..) {
        if lo >= hi {
            continue;
        }
        if let Some(last) = merged.last_mut() {
            if lo <= last.1 {
                last.1 = last.1.max(hi);
                continue;
            }
        }
        merged.push((lo, hi));
    }
    *ranges = merged;
}

fn range_contains(sorted_merged: &[(u64, u64)], addr: u64) -> bool {
    let i = sorted_merged.partition_point(|r| r.1 <= addr);
    sorted_merged.get(i).is_some_and(|r| r.0 <= addr)
}

#[derive(Default)]
struct PendingPage {
    edits: BTreeMap<u16, (u32, u32)>,
    has_trampoline: bool,
}

fn insert_pending_edit(
    pages: &mut BTreeMap<u64, PendingPage>,
    page_key: u64,
    word_idx: u16,
    expected_old: u32,
    new_word: u32,
    is_trampoline: bool,
    loc_desc: &str,
) -> Result<()> {
    let entry = pages.entry(page_key).or_default();
    if let Some(&(prev_old, prev_new)) = entry.edits.get(&word_idx) {
        if prev_old != expected_old || prev_new != new_word {
            bail!(
                "conflicting edits at {loc_desc}: ({prev_old:#x} -> {prev_new:#x}) vs ({expected_old:#x} -> {new_word:#x})"
            );
        }
    } else {
        entry.edits.insert(word_idx, (expected_old, new_word));
    }
    if is_trampoline {
        entry.has_trampoline = true;
    }
    Ok(())
}

/// `a64 lower --runtime-table`: build a compact, deterministic `A64T` v1 runtime page-patch sidecar table
/// using only zero slack (never modifies input files, never copies cache files to disk).
pub fn run_runtime_table(
    cache_path: Option<&Path>,
    machos: &[PathBuf],
    table_path: &Path,
    report_dir: Option<&Path>,
    rules_str: &str,
    dead: &[String],
    plan_only: bool,
) -> Result<BuildStats> {
    let rules = Rules::parse(rules_str).map_err(|e| anyhow!(e))?;
    if !dead.is_empty() {
        bail!("--dead-image is not supported with --runtime-table (runtime tables use only zero slack)");
    }
    let tmp = TempDir::new("oneios-a64-table")?;
    let mut builder = TableBuilder::new();
    let mut report = String::from("# a64-lower runtime table report\n\n");
    let _ = writeln!(
        report,
        "Rules: {rules:?}. Output: `{}`{}.\n",
        table_path.display(),
        if plan_only { " (plan only)" } else { "" }
    );

    let (dsc_exec_shas, dsc_mod_shas) = if let Some(c) = cache_path {
        lower_cache_runtime_table(c, tmp.path(), &rules, &mut builder, &mut report)?
    } else {
        (HashMap::new(), HashMap::new())
    };
    if !machos.is_empty() {
        lower_machos_runtime_table(
            machos,
            tmp.path(),
            &rules,
            &dsc_exec_shas,
            &dsc_mod_shas,
            &mut builder,
            &mut report,
        )?;
    }
    drop(tmp);

    let (rt_table, mut stats) = builder.build()?;
    if stats.dropped_trampoline_pages != 0 {
        bail!(
            "{} trampoline/stub page(s) collided on SHA-256 with differing edits; refusing to emit table with dangling branch targets",
            stats.dropped_trampoline_pages
        );
    }
    stats.output_bytes = rt_table.encoded_size() as u64;
    if !plan_only {
        let written = rt_table.write_file(table_path)?;
        debug_assert_eq!(written, stats.output_bytes);
    }

    let _ = writeln!(report, "\n## Runtime table (`A64T` v1)\n");
    let _ = writeln!(report, "| Metric | Value |");
    let _ = writeln!(report, "|---|---:|");
    let _ = writeln!(report, "| hash pages | {} |", stats.hash_pages);
    let _ = writeln!(report, "| zero-slack pages | {} |", stats.zero_pages);
    let _ = writeln!(report, "| edits | {} |", stats.total_edits);
    let _ = writeln!(report, "| zero-slack trampoline words | {} |", stats.total_zero_words);
    let _ = writeln!(report, "| page-safe one-word edits omitted | {} |", stats.filtered_page_safe_edits);
    let _ = writeln!(report, "| FIPS pages excluded | {} |", stats.fips_pages_excluded);
    let _ = writeln!(report, "| header pages excluded | {} |", stats.header_pages_excluded);
    let _ = writeln!(report, "| duplicate hash pages merged | {} |", stats.dedup_hash_pages);
    let _ = writeln!(report, "| hash collisions skipped | {} |", stats.skipped_hash_collisions);
    let _ = writeln!(report, "| output bytes | {} |", stats.output_bytes);

    if let Some(dir) = report_dir {
        fs::create_dir_all(dir)?;
        fs::write(dir.join("lower-report.md"), &report)?;
    }
    print!("{report}");
    Ok(stats)
}

type ShaCounts = HashMap<[u8; 32], u32>;

fn lower_cache_runtime_table(
    main: &Path,
    tmp: &Path,
    rules: &Rules,
    builder: &mut TableBuilder,
    report: &mut String,
) -> Result<(ShaCounts, ShaCounts)> {
    let started = std::time::Instant::now();
    let cache = Cache::open(main)?;
    builder.set_shared_region(cache.shared_region_start, cache.shared_region_size, cache.max_slide);

    let units = census::cache_units(&cache)?;
    eprintln!("[{:?}] {} units", started.elapsed(), units.len());
    let invalid = census::undecodable_words(&units, tmp)?;
    eprintln!("[{:?}] decoded", started.elapsed());
    let plans: Vec<UnitPlan> = units.par_iter().map(|u| plan_unit(u, &invalid, rules)).collect();
    drop(invalid);

    let mut totals = Totals::default();
    let mut raw_edits = Vec::new();
    let mut raw_sites = Vec::new();
    for p in plans {
        totals.add(&p.counts);
        raw_edits.extend(p.edits);
        raw_sites.extend(p.sites);
    }
    eprintln!(
        "[{:?}] planned {} one-word edits, {} LSE/FP16 sites",
        started.elapsed(),
        raw_edits.len(),
        raw_sites.len()
    );

    // Collect verified FIPS seals and all FIPS __TEXT segment page ranges (4 KiB-aligned),
    // plus section/header occupancy for zero-slack allocation.
    let seals = fips_seals(&cache)?;
    let seal_addrs: BTreeSet<u64> = seals.iter().map(|s| s.image_addr).collect();
    let mut fips_ranges: Vec<(u64, u64)> = Vec::new();
    let mut fips_images: Vec<String> = Vec::new();
    let mut taken: Vec<(u64, u64)> = Vec::new();
    for (address, path) in &cache.images {
        let head = cache.read(*address, 32)?;
        let size = dsc::u32_at(head, 20)? as u64;
        let m = Macho::parse(cache.read(*address, 32 + size as usize)?)?;
        taken.push((*address, *address + 32 + size));
        for s in &m.sections {
            taken.push((s.addr, s.addr + s.size));
        }
        let has_fips_section = m.sections.iter().any(|s| s.name == "__fips_hmacs" && s.size != 0);
        if seal_addrs.contains(address) || has_fips_section {
            let mut added = false;
            for seg in &m.segments {
                if (seg.name == "__TEXT" || seg.name == "__TEXT_EXEC") && seg.vmsize > 0 {
                    let lo = seg.vmaddr & !0xfff;
                    let hi = seg
                        .vmaddr
                        .saturating_add(seg.vmsize)
                        .div_ceil(u64::from(table::PAGE_SIZE))
                        .saturating_mul(u64::from(table::PAGE_SIZE));
                    fips_ranges.push((lo, hi));
                    added = true;
                }
            }
            for s in &m.sections {
                if s.name == "__text" && (s.segment == "__TEXT" || s.segment == "__TEXT_EXEC") && s.size > 0 {
                    let lo = s.addr & !0xfff;
                    let hi = s
                        .addr
                        .saturating_add(s.size)
                        .div_ceil(u64::from(table::PAGE_SIZE))
                        .saturating_mul(u64::from(table::PAGE_SIZE));
                    fips_ranges.push((lo, hi));
                    added = true;
                }
            }
            if added {
                fips_images.push(path.clone());
            }
        }
    }
    merge_ranges(&mut fips_ranges);
    taken.extend(cache.reserved_ranges()?);
    // In runtime-table mode, dyld preflights every subcache by comparing `pread(16 KiB)` of the
    // sealed on-disk file against `mmap` (which runs XNU's `user_text_fixup`). Reserve the full
    // 16 KiB-aligned header prefix of every cache file so no trampoline/stub lands in any preflight
    // header page (otherwise `mmap` sees patched bytes while `pread` sees zeros).
    for f in &cache.files {
        if let Some(m) = f.mappings.first() {
            let hdr_end = f.header_end()?.max(0x4000).div_ceil(0x4000).saturating_mul(0x4000);
            taken.push((m.address, m.address.saturating_add(hdr_end.min(m.size))));
        }
    }
    taken.extend_from_slice(&fips_ranges);

    // Scan executable regions once in parallel to detect all Mach-O header pages and duplicate
    // non-zero 4 KiB pages across the cache.
    let exec_regions = cache.executable_regions();
    // (page VA, is Mach-O header page, first code word past load commands for a DSC dylib header page, SHA-256).
    let page_hashes: Vec<(u64, bool, Option<usize>, [u8; 32])> = exec_regions
        .par_iter()
        .flat_map(|&(start, size, file, fileoff)| {
            let d = cache.files[file].data();
            let end_off = (fileoff + size) as usize;
            let region = d.get(fileoff as usize..end_off).unwrap_or(&[]);
            let page_len = table::PAGE_SIZE as usize;
            let n_pages = region.len() / page_len;
            (0..n_pages).into_par_iter().filter_map(move |p| {
                let off = p * page_len;
                let page = &region[off..off + page_len];
                if table::is_all_zero(page) {
                    return None;
                }
                let page_va = start + off as u64;
                let is_hdr = table::is_macho_header_page(page);
                let dsc_hdr_end = table::dsc_dylib_header_end_word(page);
                let sha: [u8; 32] = Sha256::digest(page).into();
                Some((page_va, is_hdr, dsc_hdr_end, sha))
            })
        })
        .collect();

    let mut exec_sha_counts: HashMap<[u8; 32], u32> = HashMap::with_capacity(page_hashes.len());
    let mut header_ranges: Vec<(u64, u64)> = Vec::new();
    let mut all_header_ranges: Vec<(u64, u64)> = Vec::new();
    // DSC dylib header page VA -> first word past `32 + sizeofcmds` (xnuhost's `min_word_idx`): edits below it
    // would be refused by `user_text_fixup` for the whole page, so they are never emitted.
    let mut dsc_hdr_min_word: HashMap<u64, usize> = HashMap::new();
    for &(page_va, is_hdr, dsc_hdr_end, sha) in &page_hashes {
        *exec_sha_counts.entry(sha).or_default() += 1;
        if is_hdr {
            all_header_ranges.push((page_va, page_va + u64::from(table::PAGE_SIZE)));
            // Dyld shared-cache dylibs (`MH_DYLIB_IN_CACHE`) are never passed to `exec`, and hot code
            // (e.g. `objc_msgSend` at +0x800 in `libobjc.A.dylib`/`libobjcMsgSend*.dylib`) lives on
            // page 0 past `32 + sizeofcmds`. Only exclude non-cache headers from lowering; still keep
            // trampoline allocation (`taken`) off all Mach-O header pages.
            match dsc_hdr_end {
                Some(min_word) => {
                    dsc_hdr_min_word.insert(page_va, min_word);
                }
                None => header_ranges.push((page_va, page_va + u64::from(table::PAGE_SIZE))),
            }
        }
    }
    merge_ranges(&mut header_ranges);
    merge_ranges(&mut all_header_ranges);
    taken.extend_from_slice(&all_header_ranges);
    // Keep zero-slack trampoline placement off any non-unique non-zero page so a trampoline page
    // can never be dropped due to a SHA-256 collision.
    for &(page_va, _, _, sha) in &page_hashes {
        if exec_sha_counts.get(&sha).copied().unwrap_or(0) > 1 {
            taken.push((page_va, page_va + u64::from(table::PAGE_SIZE)));
        }
    }
    drop(page_hashes);
    taken.sort_unstable();

    // Filter out FIPS __TEXT pages, Mach-O header pages, and page-safe 1-word edits BEFORE plan_lse
    // so excluded sites never consume zero-slack trampolines or stubs.
    let mut excluded_fips_pages: BTreeSet<u64> = BTreeSet::new();
    let mut excluded_header_pages: BTreeSet<u64> = BTreeSet::new();
    let mut filtered_page_safe_edits = 0u64;
    // Words inside a DSC dylib's `mach_header_64` + load commands (below its `min_word_idx`) are metadata, never
    // code: xnuhost refuses a whole page whose table edits reach below that word, so drop them here.
    let in_load_commands = |addr: u64| -> bool {
        dsc_hdr_min_word.get(&(addr & !0xfff)).is_some_and(|&min_word| (((addr & 0xfff) / 4) as usize) < min_word)
    };
    let mut skipped_load_command_words = 0u64;
    let mut kept_edits = Vec::new();
    for e in raw_edits {
        if e.old == e.new {
            continue;
        }
        let page_va = e.addr & !0xfff;
        if range_contains(&fips_ranges, page_va) {
            excluded_fips_pages.insert(page_va);
            continue;
        }
        if range_contains(&header_ranges, page_va) {
            excluded_header_pages.insert(page_va);
            continue;
        }
        if in_load_commands(e.addr) {
            skipped_load_command_words += 1;
            continue;
        }
        if table::is_page_safe_one_word(e.old, e.new) {
            filtered_page_safe_edits += 1;
            continue;
        }
        kept_edits.push(e);
    }
    let mut sites = Vec::with_capacity(raw_sites.len());
    for s in raw_sites {
        let page_va = s.addr & !0xfff;
        if range_contains(&fips_ranges, page_va) {
            excluded_fips_pages.insert(page_va);
            continue;
        }
        if range_contains(&header_ranges, page_va) {
            excluded_header_pages.insert(page_va);
            continue;
        }
        if in_load_commands(s.addr) {
            skipped_load_command_words += 1;
            continue;
        }
        sites.push(s);
    }

    // Zero slack only (never overwrites any section or dead image).
    let mut slots = Vec::new();
    for &(start, size, file, fileoff) in &exec_regions {
        let d = cache.files[file].data();
        if let Some(b) = d.get(fileoff as usize..(fileoff + size) as usize) {
            zero_slots(b, start, &taken, &mut slots);
        }
    }
    let slot_total: u64 = slots.iter().map(|s| s.1).sum();
    let lp = plan_lse(sites, slots);
    eprintln!(
        "[{:?}] LSE plan: {} bl, {} stub, {} no space, {} trampolines, {} + {} bytes",
        started.elapsed(),
        lp.bl_sites,
        lp.stub_sites,
        lp.left_no_space,
        lp.trampolines,
        lp.tramp_bytes,
        lp.stub_bytes
    );

    // Group kept edits + LSE/FP16 branch edits + trampoline/stub code words by 4 KiB page.
    let mut dsc_pages: BTreeMap<u64, PendingPage> = BTreeMap::new();
    for e in kept_edits.iter().chain(lp.edits.iter()) {
        if (e.addr & 3) != 0 {
            bail!("unaligned edit address {:#x}", e.addr);
        }
        let orig = dsc::u32_at(cache.read(e.addr, 4)?, 0)?;
        if orig != e.old {
            bail!("{:#x}: expected {:#x}, found {:#x}", e.addr, e.old, orig);
        }
        let page_va = e.addr & !0xfff;
        if range_contains(&fips_ranges, page_va) || range_contains(&header_ranges, page_va) {
            bail!("internal error: edit at {:#x} landed on excluded page", e.addr);
        }
        let word_idx = ((e.addr & 0xfff) / 4) as u16;
        if in_load_commands(e.addr) {
            bail!(
                "internal error: edit at {:#x} (word {word_idx}) landed inside a dyld-cache dylib's Mach-O header/load commands",
                e.addr
            );
        }
        insert_pending_edit(&mut dsc_pages, page_va, word_idx, e.old, e.new, false, &format!("{:#x}", e.addr))?;
    }
    for &(addr, w) in &lp.code {
        if (addr & 3) != 0 {
            bail!("unaligned trampoline address {addr:#x}");
        }
        if w == 0 {
            continue;
        }
        let orig = dsc::u32_at(cache.read(addr, 4)?, 0)?;
        if orig != 0 {
            bail!("trampoline at {addr:#x} lands on nonzero word {orig:#x}");
        }
        let page_va = addr & !0xfff;
        if range_contains(&fips_ranges, page_va) || range_contains(&all_header_ranges, page_va) {
            bail!("internal error: trampoline at {addr:#x} landed on excluded page");
        }
        let word_idx = ((addr & 0xfff) / 4) as u16;
        insert_pending_edit(&mut dsc_pages, page_va, word_idx, 0, w, true, &format!("{addr:#x}"))?;
    }
    let dsc_header_pages_lowered = dsc_pages.keys().filter(|va| dsc_hdr_min_word.contains_key(va)).count();
    eprintln!(
        "[{:?}] dyld-cache dylib header pages: {} lowered past load commands, {} load-command words skipped",
        started.elapsed(),
        dsc_header_pages_lowered,
        skipped_load_command_words
    );

    // Classify every modified 4 KiB page as all-zero slack vs non-zero hashed page.
    let page_vas: Vec<u64> = dsc_pages.keys().copied().collect();
    let classified: Vec<(u64, Option<[u8; 32]>)> = page_vas
        .par_iter()
        .map(|&page_va| -> Result<(u64, Option<[u8; 32]>)> {
            let orig = cache.read(page_va, table::PAGE_SIZE as usize)?;
            if table::is_all_zero(orig) {
                Ok((page_va, None))
            } else {
                Ok((page_va, Some(Sha256::digest(orig).into())))
            }
        })
        .collect::<Result<Vec<_>>>()?;

    let mut mod_dsc_sha_counts: HashMap<[u8; 32], u32> = HashMap::new();
    for &(_, sha_opt) in &classified {
        if let Some(sha) = sha_opt {
            *mod_dsc_sha_counts.entry(sha).or_default() += 1;
        }
    }

    for (page_va, sha_opt) in classified {
        let pending = dsc_pages.remove(&page_va).unwrap();
        match sha_opt {
            None => {
                let mut zero_words = Vec::with_capacity(pending.edits.len());
                for (word_idx, (expected_old, new_word)) in pending.edits {
                    if expected_old != 0 {
                        bail!("all-zero page {page_va:#x} word {word_idx}: non-zero expected_old {expected_old:#x}");
                    }
                    zero_words.push(ZeroWord { word_idx, new_word });
                }
                builder.add_zero_page(page_va, zero_words)?;
            }
            Some(sha) => {
                let total_in_cache = exec_sha_counts.get(&sha).copied().unwrap_or(1);
                let mod_in_cache = mod_dsc_sha_counts.get(&sha).copied().unwrap_or(0);
                if total_in_cache > mod_in_cache {
                    builder.record_unmodified_collision(sha, pending.has_trampoline);
                } else {
                    let word_edits: Vec<WordEdit> = pending
                        .edits
                        .into_iter()
                        .map(|(word_idx, (expected_old, new_word))| WordEdit { word_idx, expected_old, new_word })
                        .collect();
                    builder.add_hash_page(sha, Some(page_va), word_edits, pending.has_trampoline)?;
                }
            }
        }
    }

    builder.add_excluded_counts(
        excluded_fips_pages.len() as u64,
        excluded_header_pages.len() as u64,
        filtered_page_safe_edits,
    );

    let mut s = String::new();
    let _ = writeln!(s, "## Cache `{}`\n\n| What | Count |\n|---|---:|", main.display());
    for (k, v) in &totals.counts {
        let _ = writeln!(s, "| {k} | {v} |");
    }
    lse_summary(&mut s, &lp, slot_total);
    let _ = writeln!(s, "| dyld-cache dylib header pages lowered past load commands | {dsc_header_pages_lowered} |");
    let _ = writeln!(s, "| load-command words skipped on those pages | {skipped_load_command_words} |");
    for img in &fips_images {
        let _ = writeln!(s, "| FIPS __TEXT excluded | {img} |");
    }
    report.push_str(&s);
    eprintln!("[{:?}] runtime table cache pass done ({} hash/zero pages collected)", started.elapsed(), page_vas.len());
    Ok((exec_sha_counts, mod_dsc_sha_counts))
}

#[allow(clippy::too_many_arguments)]
fn lower_machos_runtime_table(
    paths: &[PathBuf],
    tmp: &Path,
    rules: &Rules,
    dsc_exec_shas: &ShaCounts,
    dsc_mod_shas: &ShaCounts,
    builder: &mut TableBuilder,
    report: &mut String,
) -> Result<()> {
    let mut files: Vec<(PathBuf, PathBuf)> = Vec::new();
    for p in paths {
        if p.is_dir() {
            let mut list = Vec::new();
            census::walk(p, &mut list)?;
            list.sort();
            for f in list {
                let rel = f.strip_prefix(p)?.to_path_buf();
                files.push((f, rel));
            }
        } else {
            let name = p.file_name().ok_or_else(|| anyhow!("no file name in {}", p.display()))?;
            files.push((p.clone(), PathBuf::from(name)));
        }
    }
    let maps = files.iter().map(|(f, _)| Map::open(f)).collect::<Result<Vec<_>>>()?;

    struct Slice<'a> {
        file: usize,
        off: usize,
        len: usize,
        macho: Macho,
        unit: Unit<'a>,
    }
    let mut slices = Vec::new();
    for (i, m) in maps.iter().enumerate() {
        let d = m.bytes();
        let all = dsc::macho_slices(d);
        let plain_too = all.iter().any(|(o, l)| Macho::parse(&d[*o..*o + *l]).is_ok_and(|x| x.cpusubtype & 0xff != 2));
        if plain_too {
            continue;
        }
        for (off, len) in all {
            let s = &d[off..off + len];
            let Ok(macho) = Macho::parse(s) else { continue };
            if macho.cpusubtype & 0xff != 2 {
                continue;
            }
            let unit = census::macho_unit(files[i].1.display().to_string(), s, &macho);
            slices.push(Slice { file: i, off, len, macho, unit });
        }
    }
    if slices.is_empty() {
        return Ok(());
    }

    let invalid = {
        let owned: Vec<Unit> = slices
            .iter()
            .map(|sl| Unit {
                name: sl.unit.name.clone(),
                root: true,
                file: None,
                ranges: sl.unit.ranges.clone(),
                starts: Vec::new(),
                symbols: Vec::new(),
            })
            .collect();
        census::undecodable_words(&owned, tmp)?
    };

    // Count SHA-256 frequencies across all non-zero 4 KiB pages of executable segments in standalone Mach-Os.
    let page_len = table::PAGE_SIZE as usize;
    let slice_page_shas: Vec<Vec<[u8; 32]>> = slices
        .par_iter()
        .map(|sl| {
            let s = &maps[sl.file].bytes()[sl.off..sl.off + sl.len];
            let mut shas = Vec::new();
            for seg in &sl.macho.segments {
                if seg.name != "__TEXT" && seg.name != "__TEXT_EXEC" {
                    continue;
                }
                let start_off = (seg.fileoff as usize) & !0xfff;
                let end_off = (seg.fileoff.saturating_add(seg.filesize) as usize).min(s.len());
                let mut off = start_off;
                while off < end_off {
                    let mut buf = [0u8; table::PAGE_SIZE as usize];
                    let avail = (s.len() - off).min(page_len);
                    buf[..avail].copy_from_slice(&s[off..off + avail]);
                    if !table::is_all_zero(&buf) {
                        shas.push(Sha256::digest(buf).into());
                    }
                    off += page_len;
                }
            }
            shas
        })
        .collect();
    let mut macho_sha_counts: HashMap<[u8; 32], u32> = HashMap::new();
    for v in slice_page_shas {
        for sha in v {
            *macho_sha_counts.entry(sha).or_default() += 1;
        }
    }

    struct SliceDone {
        pages: Vec<([u8; 32], PendingPage)>,
        counts: BTreeMap<String, u64>,
        fips_excluded: u64,
        header_excluded: u64,
        filtered_page_safe: u64,
        lp_bl: u64,
        lp_stub: u64,
        lp_left: u64,
        lp_bytes: u64,
        slot_total: u64,
    }

    let done: Vec<SliceDone> = slices
        .par_iter()
        .map(|sl| -> Result<SliceDone> {
            let s = &maps[sl.file].bytes()[sl.off..sl.off + sl.len];
            let plan = plan_unit(&sl.unit, &invalid, rules);
            let signed_header_bytes = table::macho_signed_header_bytes(s).unwrap_or(table::CS_PAGE_BYTES);
            let is_fips = sl.macho.sections.iter().any(|sec| sec.name == "__fips_hmacs" && sec.size != 0);
            let mut fips_file_ranges: Vec<(u64, u64)> = Vec::new();
            if is_fips {
                for seg in &sl.macho.segments {
                    if (seg.name == "__TEXT" || seg.name == "__TEXT_EXEC") && seg.filesize > 0 {
                        let lo = seg.fileoff & !0xfff;
                        let hi = seg
                            .fileoff
                            .saturating_add(seg.filesize)
                            .div_ceil(u64::from(table::PAGE_SIZE))
                            .saturating_mul(u64::from(table::PAGE_SIZE));
                        fips_file_ranges.push((lo, hi));
                    }
                }
                merge_ranges(&mut fips_file_ranges);
            }

            let map_off = |addr: u64| -> Option<usize> {
                sl.macho
                    .segments
                    .iter()
                    .find(|g| addr >= g.vmaddr && addr < g.vmaddr + g.vmsize)
                    .map(|g| (addr - g.vmaddr + g.fileoff) as usize)
            };
            let is_header_off = |page_off: usize| -> bool {
                (page_off as u64) < signed_header_bytes
                    || s.get(page_off..page_off + 8).is_some_and(table::is_macho_header_page)
            };

            let mut excluded_fips: BTreeSet<usize> = BTreeSet::new();
            let mut excluded_hdr: BTreeSet<usize> = BTreeSet::new();
            let mut filtered_safe = 0u64;
            let mut kept_edits: Vec<(usize, u32, u32)> = Vec::new();
            for e in plan.edits {
                if e.old == e.new {
                    continue;
                }
                let Some(off) = map_off(e.addr) else { continue };
                let page_off = off & !0xfff;
                if range_contains(&fips_file_ranges, page_off as u64) {
                    excluded_fips.insert(page_off);
                    continue;
                }
                if is_header_off(page_off) {
                    excluded_hdr.insert(page_off);
                    continue;
                }
                if table::is_page_safe_one_word(e.old, e.new) {
                    filtered_safe += 1;
                    continue;
                }
                kept_edits.push((off, e.old, e.new));
            }
            let mut kept_sites: Vec<LseSite> = Vec::new();
            for site in plan.sites {
                let Some(off) = map_off(site.addr) else {
                    continue;
                };
                let page_off = off & !0xfff;
                if range_contains(&fips_file_ranges, page_off as u64) {
                    excluded_fips.insert(page_off);
                    continue;
                }
                if is_header_off(page_off) {
                    excluded_hdr.insert(page_off);
                    continue;
                }
                kept_sites.push(site);
            }

            // For standalone Mach-Os, trampolines can only go into non-zero, unique 4 KiB pages
            // outside signed_header_bytes and FIPS __TEXT (standalone Mach-Os cannot use ZeroPageEntry).
            let mut slots = Vec::new();
            if let Some(t) = sl.macho.segment("__TEXT") {
                let mut taken: Vec<(u64, u64)> = vec![(t.vmaddr, t.vmaddr + 32 + sl.macho.sizeofcmds as u64)];
                for x in &sl.macho.sections {
                    taken.push((x.addr, x.addr + x.size));
                }
                if signed_header_bytes > t.fileoff {
                    taken.push((t.vmaddr, t.vmaddr + (signed_header_bytes - t.fileoff)));
                }
                for &(flo, fhi) in &fips_file_ranges {
                    if fhi > t.fileoff && flo < t.fileoff + t.filesize {
                        let a = t.vmaddr + flo.saturating_sub(t.fileoff);
                        let b = t.vmaddr + fhi.saturating_sub(t.fileoff).min(t.filesize);
                        taken.push((a, b));
                    }
                }
                let start_off = t.fileoff as usize;
                let end_off = (t.fileoff + t.filesize) as usize;
                let mut off = start_off & !0xfff;
                while off < end_off {
                    let page_va = t.vmaddr.wrapping_add((off as u64).saturating_sub(t.fileoff));
                    let page_end_va = page_va.saturating_add(u64::from(table::PAGE_SIZE));
                    let unusable = if off + page_len > s.len() || is_header_off(off) {
                        true
                    } else {
                        let page = &s[off..off + page_len];
                        if table::is_all_zero(page) {
                            true
                        } else {
                            let sha: [u8; 32] = Sha256::digest(page).into();
                            macho_sha_counts.get(&sha).copied().unwrap_or(0) > 1 || dsc_exec_shas.contains_key(&sha)
                        }
                    };
                    if unusable {
                        taken.push((page_va, page_end_va));
                    }
                    off += page_len;
                }
                taken.sort_unstable();
                if let Some(b) = s.get(start_off..end_off) {
                    zero_slots(b, t.vmaddr, &taken, &mut slots);
                }
            }
            let slot_total: u64 = slots.iter().map(|x| x.1).sum();
            let lp = plan_lse(kept_sites, slots);

            let mut pending_pages: BTreeMap<u64, PendingPage> = BTreeMap::new();
            for (off, old, new) in kept_edits {
                if (off & 3) != 0 {
                    bail!("{}: unaligned edit offset {off:#x}", sl.unit.name);
                }
                let orig = dsc::u32_at(s, off)?;
                if orig != old {
                    bail!("{}+{off:#x}: expected {old:#x}, found {orig:#x}", sl.unit.name);
                }
                let page_off = (off & !0xfff) as u64;
                let word_idx = ((off & 0xfff) / 4) as u16;
                insert_pending_edit(
                    &mut pending_pages,
                    page_off,
                    word_idx,
                    old,
                    new,
                    false,
                    &format!("{}+{off:#x}", sl.unit.name),
                )?;
            }
            for e in &lp.edits {
                let Some(off) = map_off(e.addr) else { continue };
                if (off & 3) != 0 {
                    bail!("{}: unaligned LSE edit offset {off:#x}", sl.unit.name);
                }
                let orig = dsc::u32_at(s, off)?;
                if orig != e.old {
                    bail!("{}+{off:#x}: expected {:#x}, found {orig:#x}", sl.unit.name, e.old);
                }
                let page_off = (off & !0xfff) as u64;
                let word_idx = ((off & 0xfff) / 4) as u16;
                insert_pending_edit(
                    &mut pending_pages,
                    page_off,
                    word_idx,
                    e.old,
                    e.new,
                    false,
                    &format!("{}+{off:#x}", sl.unit.name),
                )?;
            }
            for &(addr, w) in &lp.code {
                if w == 0 {
                    continue;
                }
                let Some(off) = map_off(addr) else { continue };
                if (off & 3) != 0 {
                    bail!("{}: unaligned trampoline offset {off:#x}", sl.unit.name);
                }
                let orig = dsc::u32_at(s, off)?;
                if orig != 0 {
                    bail!("{}+{off:#x}: trampoline lands on nonzero word {orig:#x}", sl.unit.name);
                }
                let page_off = (off & !0xfff) as u64;
                let word_idx = ((off & 0xfff) / 4) as u16;
                insert_pending_edit(
                    &mut pending_pages,
                    page_off,
                    word_idx,
                    0,
                    w,
                    true,
                    &format!("{}+{off:#x}", sl.unit.name),
                )?;
            }

            let mut pages = Vec::with_capacity(pending_pages.len());
            for (page_off, pending) in pending_pages {
                let off = page_off as usize;
                let mut buf = [0u8; table::PAGE_SIZE as usize];
                let avail = s.len().saturating_sub(off).min(page_len);
                buf[..avail].copy_from_slice(&s[off..off + avail]);
                if table::is_all_zero(&buf) {
                    bail!("{}+{off:#x}: internal error: standalone Mach-O edit landed on all-zero page", sl.unit.name);
                }
                let sha: [u8; 32] = Sha256::digest(buf).into();
                pages.push((sha, pending));
            }

            Ok(SliceDone {
                pages,
                counts: plan.counts,
                fips_excluded: excluded_fips.len() as u64,
                header_excluded: excluded_hdr.len() as u64,
                filtered_page_safe: filtered_safe,
                lp_bl: lp.bl_sites,
                lp_stub: lp.stub_sites,
                lp_left: lp.left_no_space,
                lp_bytes: lp.tramp_bytes + lp.stub_bytes,
                slot_total,
            })
        })
        .collect::<Result<Vec<_>>>()?;

    let mut mod_macho_sha_counts: HashMap<[u8; 32], u32> = HashMap::new();
    for x in &done {
        for (sha, _) in &x.pages {
            *mod_macho_sha_counts.entry(*sha).or_default() += 1;
        }
    }

    // If a standalone Mach-O contains an unmodified page that matches a modified DSC page's SHA-256,
    // drop that DSC hash entry as an unmodified collision.
    for sha in dsc_mod_shas.keys() {
        let total_m = macho_sha_counts.get(sha).copied().unwrap_or(0);
        let mod_m = mod_macho_sha_counts.get(sha).copied().unwrap_or(0);
        if total_m > mod_m {
            builder.record_unmodified_collision(*sha, false);
        }
    }

    let mut totals = Totals::default();
    let (mut bl, mut stub, mut left, mut bytes, mut slot_bytes) = (0u64, 0u64, 0u64, 0u64, 0u64);
    let mut fips_excl = 0u64;
    let mut hdr_excl = 0u64;
    let mut filtered_safe = 0u64;
    for x in done {
        totals.add(&x.counts);
        bl += x.lp_bl;
        stub += x.lp_stub;
        left += x.lp_left;
        bytes += x.lp_bytes;
        slot_bytes += x.slot_total;
        fips_excl += x.fips_excluded;
        hdr_excl += x.header_excluded;
        filtered_safe += x.filtered_page_safe;
        for (sha, pending) in x.pages {
            let unmod_in_macho =
                macho_sha_counts.get(&sha).copied().unwrap_or(1) > mod_macho_sha_counts.get(&sha).copied().unwrap_or(0);
            let unmod_in_dsc =
                dsc_exec_shas.get(&sha).copied().unwrap_or(0) > dsc_mod_shas.get(&sha).copied().unwrap_or(0);
            if unmod_in_macho || unmod_in_dsc {
                builder.record_unmodified_collision(sha, pending.has_trampoline);
            } else {
                let word_edits: Vec<WordEdit> = pending
                    .edits
                    .into_iter()
                    .map(|(word_idx, (expected_old, new_word))| WordEdit { word_idx, expected_old, new_word })
                    .collect();
                builder.add_hash_page(sha, None, word_edits, pending.has_trampoline)?;
            }
        }
    }
    builder.add_excluded_counts(fips_excl, hdr_excl, filtered_safe);

    let mut s = String::new();
    let _ = writeln!(
        s,
        "\n## Mach-O files\n\nFiles {}; arm64e slices scanned {}.\n\n| What | Count |\n|---|---:|",
        files.len(),
        slices.len()
    );
    for (k, v) in &totals.counts {
        let _ = writeln!(s, "| {k} | {v} |");
    }
    let _ = writeln!(s, "| LSE sites: bl / stub | {bl} / {stub} |");
    let _ = writeln!(s, "| LSE sites left, no free space (for the kernel) | {left} |");
    let _ = writeln!(s, "| trampoline + stub bytes / usable __TEXT bytes | {bytes} / {slot_bytes} |");
    report.push_str(&s);
    Ok(())
}

/// `a64 verify`: read both copies and check every difference. Independent of the planner: it decodes the old word and
/// the new word again, walks branches to trampolines, decodes the new code with `llvm-mc` for `cortex-a73`, verifies
/// signatures, and compares each slide chain.
pub fn verify(orig: &Path, lowered: &Path, dead: &[String], macho_orig: Option<&Path>) -> Result<()> {
    let name = orig.file_name().ok_or_else(|| anyhow!("no file name"))?;
    let new_main = if lowered.is_dir() { lowered.join(name) } else { lowered.to_path_buf() };
    let a = Cache::open(orig)?;
    let b = Cache::open(&new_main)?;
    if a.files.len() != b.files.len() {
        bail!("file count {} != {}", a.files.len(), b.files.len());
    }
    let mut problems = String::new();
    let mut counts: BTreeMap<String, u64> = BTreeMap::new();
    let mut new_code: Vec<u32> = Vec::new();
    // Instruction sections
    let mut sect: Vec<(u64, u64)> = Vec::new();
    let mut dead_text: Vec<(u64, u64)> = Vec::new();
    for (address, path) in &a.images {
        let head = a.read(*address, 32)?;
        let m = Macho::parse(a.read(*address, 32 + dsc::u32_at(head, 20)? as usize)?)?;
        let d = dead.iter().any(|x| path.contains(x.as_str()));
        if d {
            if let Some(why) = dead_image_runs_code(&m) {
                let _ = writeln!(problems, "dead image {path}: {why}");
            }
        }
        for s in m.instruction_sections() {
            if d && s.name == "__text" {
                dead_text.push((s.addr, s.addr + s.size));
            } else {
                sect.push((s.addr, s.addr + s.size));
            }
        }
    }
    sect.sort();
    dead_text.sort();
    let rules = Rules::parse("all").map_err(|e| anyhow!(e))?;
    let reserved = a.reserved_ranges()?;
    // A resealed FIPS field must hold the HMAC of the new code.
    let seals = fips_seals(&a)?;
    let seal_fields: Vec<(usize, usize)> = seals.iter().map(|s| (s.file, s.field)).collect();
    for seal in &seals {
        let d = b.files[seal.file].data();
        if hmac_sha256(&d[seal.text..seal.text + seal.size])[..] != d[seal.field..seal.field + 32] {
            let _ = writeln!(problems, "{}: FIPS HMAC does not match the new code", seal.path);
        } else {
            *counts.entry("FIPS HMAC matches the new code".into()).or_default() += 1;
        }
    }
    for (start, size, file, fileoff) in a.executable_regions() {
        let ad = a.files[file].data();
        let bd = b.files[file].data();
        let (x, y) = (
            ad.get(fileoff as usize..(fileoff + size) as usize).ok_or_else(|| anyhow!("orig region out of range"))?,
            bd.get(fileoff as usize..(fileoff + size) as usize).ok_or_else(|| anyhow!("new region out of range"))?,
        );
        let xw = census::word_bytes(x).ok_or_else(|| anyhow!("unaligned region"))?;
        let yw = census::word_bytes(y).ok_or_else(|| anyhow!("unaligned region"))?;
        let mut targets: Vec<(u64, u64)> = Vec::new();
        for i in 0..xw.len() {
            if xw[i] == yw[i] {
                continue;
            }
            let addr = start + i as u64 * 4;
            let in_section = {
                let k = sect.partition_point(|s| s.1 <= addr);
                sect.get(k).is_some_and(|s| s.0 <= addr)
            };
            let (old, new) = (xw[i], yw[i]);
            if seal_fields.iter().any(|(f, at)| *f == file && (*at..*at + 32).contains(&(fileoff as usize + i * 4))) {
                *counts.entry("FIPS HMAC field words".into()).or_default() += 1;
                continue;
            }
            // The cache header's codeSignatureSize changes with --page-shift.
            if (i * 4 == HEADER_SIGNATURE_SIZE || i * 4 == HEADER_SIGNATURE_SIZE + 4) && fileoff == 0 {
                *counts.entry("header words: codeSignatureSize".into()).or_default() += 1;
                continue;
            }
            if reserved.iter().any(|r| r.0 <= addr && addr < r.1) {
                let _ = writeln!(problems, "{addr:#x}: cache header or table changed: {old:#x} -> {new:#x}");
                continue;
            }
            if !in_section {
                let k = dead_text.partition_point(|s| s.1 <= addr);
                let in_dead = dead_text.get(k).is_some_and(|s| s.0 <= addr);
                if old != 0 && !in_dead {
                    // Stub islands have no sections: their stubs get the one-word rules.
                    match a64::one_word(old, &rules) {
                        Some(Ok((n, w))) if w == new => {
                            *counts.entry(format!("one-word {n} (stub island)")).or_default() += 1;
                        }
                        _ => {
                            let _ = writeln!(
                                problems,
                                "{addr:#x}: outside sections, old word {old:#x} is not zero and has no rule"
                            );
                        }
                    }
                    continue;
                }
                new_code.push(new);
                *counts.entry("new code words in free space".into()).or_default() += 1;
                continue;
            }
            // objc_bucket_race(): cbz x17 in the same function (at most 2 KiB away), then nop.
            if old == a64::OBJC_EOR_SEL && new & 0xff00_001f == 0xb400_0011 && ((new >> 5) & 0x7_ffff) < 0x200 {
                *counts.entry("objc cache bucket: cbz x17, miss".into()).or_default() += 1;
                continue;
            }
            if old == a64::OBJC_EOR_CLS && new == a64::NOP {
                *counts.entry("objc cache bucket: nop".into()).or_default() += 1;
                continue;
            }
            if let Some(Ok((n, w))) = a64::one_word(old, &rules) {
                if w == new {
                    *counts.entry(format!("one-word {n}")).or_default() += 1;
                } else {
                    let _ = writeln!(problems, "{addr:#x}: {old:#x} -> {new:#x}, expected {w:#x}");
                }
                continue;
            }
            let lse = a64::lse_decode(old);
            if lse.is_some() || a64::fp16_lowerable(old) {
                let kind = if lse.is_some() {
                    "lse"
                } else if a64::fp16cmp_decode(old).is_some() {
                    "fp16 fcmp"
                } else {
                    "fp16 fmov"
                };
                let is_b = new & 0xfc00_0000 == 0x1400_0000;
                let is_bl = new & 0xfc00_0000 == 0x9400_0000;
                let imm = (((new & 0x3ff_ffff) as i64) << 38) >> 38;
                let t = (addr as i64 + imm * 4) as u64;
                if is_b || is_bl {
                    if lse.is_some_and(|l| a64::lse_refuses(&l).is_some()) {
                        let _ = writeln!(problems, "{addr:#x}: refused form was rewritten");
                    }
                    targets.push((addr, t));
                    *counts.entry(format!("{kind} -> {}", if is_bl { "bl" } else { "b" })).or_default() += 1;
                } else {
                    let _ = writeln!(problems, "{addr:#x}: {kind} {old:#x} -> {new:#x} is no branch");
                }
                continue;
            }
            let _ = writeln!(problems, "{addr:#x}: {old:#x} -> {new:#x}: change with no rule");
        }
        // Branch targets: each lands on a stub or a trampoline head in the new copy
        for (site, t) in &targets {
            let Ok(w) = b.read(*t, 4) else {
                let _ = writeln!(problems, "{site:#x}: target {t:#x} not mapped");
                continue;
            };
            let w = u32::from_le_bytes(w.try_into().unwrap());
            if w != 0xf817_0ffe && w != enc::sub_sp(a64::TRAMP_FRAME) {
                let _ = writeln!(problems, "{site:#x}: target {t:#x} word {w:#x} is no stub or trampoline head");
            }
        }
    }
    // New code on the ARMv8.0 CPU
    new_code.sort();
    new_code.dedup();
    let tmp = lowered.join("tmp-verify");
    fs::create_dir_all(&tmp)?;
    let d = census::llvm_all(&new_code, census::BASE, &tmp, false)?;
    let bad = new_code.iter().zip(&d).filter(|(_, v)| v.is_none()).count();
    let _ = fs::remove_dir_all(&tmp);
    let _ = writeln!(problems, "{}", if bad == 0 { "" } else { "new code has words cortex-a73 cannot decode" });
    counts.insert("new code: unique words / invalid on cortex-a73".into(), new_code.len() as u64);
    counts.insert("new code: invalid on cortex-a73".into(), bad as u64);
    // Slide chains
    let (mut same, mut auth_left) = (0u64, 0u64);
    for (fa, fb) in a.files.iter().zip(&b.files) {
        for (m, n) in fa.slid.iter().zip(&fb.slid).filter(|(m, _)| m.slide_size != 0) {
            let mut orig_entries = Vec::new();
            dsc::walk_slide_v5(fa, m, |at, e| orig_entries.push((at, e)))?;
            let mut k = 0usize;
            dsc::walk_slide_v5(fb, n, |at, e| {
                if let Some((oa, oe)) = orig_entries.get(k) {
                    if *oa != at || oe.runtime_offset() != e.runtime_offset() || oe.next() != e.next() {
                        let _ = writeln!(problems, "slide chain differs at {at:#x}");
                    } else {
                        same += 1;
                    }
                }
                if e.auth() {
                    auth_left += 1;
                }
                k += 1;
            })?;
            if k != orig_entries.len() {
                let _ = writeln!(problems, "slide chain length differs: {k} != {}", orig_entries.len());
            }
        }
    }
    counts.insert("slide entries with same target and chain".into(), same);
    counts.insert("slide auth entries left".into(), auth_left);
    // Signatures
    let mut sig_bad = 0u64;
    let mut sig_ok = 0u64;
    for f in &b.files {
        if f.sig_size == 0 {
            continue;
        }
        let d = f.data();
        for (cd, _) in code_directories(d, f.sig_offset as usize)? {
            let hash_offset = be32(d, cd + 16)? as usize;
            let slots = be32(d, cd + 28)? as usize;
            let limit = be32(d, cd + 32)? as usize;
            let (hs, ht, ps) = (d[cd + 36] as usize, d[cd + 37], d[cd + 39]);
            let page = 1usize << ps;
            let bad: u64 = (0..slots)
                .into_par_iter()
                .map(|i| {
                    let mut h = hash_page(ht, &d[(i * page).min(limit)..((i + 1) * page).min(limit)]);
                    h.truncate(hs);
                    (h[..] != d[cd + hash_offset + hs * i..cd + hash_offset + hs * (i + 1)]) as u64
                })
                .sum();
            sig_bad += bad;
            sig_ok += slots as u64 - bad;
        }
    }
    counts.insert("signature pages that match".into(), sig_ok);
    counts.insert("signature pages that do not match".into(), sig_bad);
    if sig_bad != 0 {
        let _ = writeln!(problems, "{sig_bad} signature pages do not match");
    }
    if auth_left != 0 {
        let _ = writeln!(problems, "{auth_left} auth rebases left");
    }
    let failed = preflight_cache(&b, &mut problems);
    counts.insert("dyld preflight: files that pass".into(), (b.files.len() - failed) as u64);
    counts.insert("dyld preflight: files that fail".into(), failed as u64);
    if let Some(mo) = macho_orig {
        verify_machos(mo, &lowered.join("macho"), &mut counts, &mut problems)?;
    }
    let problems: String = problems.lines().filter(|l| !l.is_empty()).take(50).map(|l| format!("{l}\n")).collect();
    let mut out = String::from("# a64-verify\n\n| Check | Count |\n|---|---:|\n");
    for (k, v) in &counts {
        let _ = writeln!(out, "| {k} | {v} |");
    }
    let _ = writeln!(out, "\nProblems: {}\n{problems}", if problems.is_empty() { "none" } else { "see below" });
    fs::write(lowered.join("verify-report.md"), &out)?;
    print!("{out}");
    if !problems.is_empty() {
        bail!("verification failed");
    }
    let _ = File::open(lowered)?;
    Ok(())
}

const DYLD_MAGIC: &[u8; 16] = b"dyld_v1  arm64e\0";
const CS_MAX_BLOB_SIZE: u64 = 40 << 20; // xnu bsd/kern/kern_descrip.c
const VM_PROT_ZF: u32 = 0x10;

/// What dyld (`preflightCacheFile`) and the kernel's `F_ADDFILESIGS_RETURN` and map path check on one cache file.
/// `None` if it passes. dyld keeps the reason for the main file only: a subcache that fails here otherwise gives
/// `dyld cache '(null)' not loaded: (null)`.
fn preflight_file(d: &[u8], f: &dsc::CacheFile, is_main: bool, platform: u32) -> Result<Option<String>> {
    let fail = |m: String| Ok(Some(m));
    let len = d.len() as u64;
    if len < 0x4000 {
        return fail("shared cache file pread() failed: under 16 KiB".into());
    }
    if &d[..16] != DYLD_MAGIC {
        return fail("shared cache file has wrong magic".into());
    }
    let map_off = dsc::u32_at(d, 0x10)?;
    let count = f.mappings.len();
    if map_off >= 0xe0
        && dsc::u32_at(d, 0xd8)? != platform
        && (dsc::u32_at(d, 0x170)? == 0 || dsc::u32_at(d, 0x170)? != platform)
    {
        return fail(format!("shared cache file is for a different platform: {}", dsc::u32_at(d, 0xd8)?));
    }
    if d[0xdd] & 2 != 0 {
        return fail("shared cache file is for a simulator".into());
    }
    if !(1..=8).contains(&count) {
        return fail(format!("shared cache file mappings are invalid: {count}"));
    }
    let first = f.mappings[0];
    let last = f.mappings[count - 1];
    if first.fileoff != 0 {
        return fail("shared cache text file offset is invalid".into());
    }
    if f.sig_offset + f.sig_size != len {
        return fail(format!(
            "shared cache code signature size is invalid: {:#x} + {:#x} != {len:#x}",
            f.sig_offset, f.sig_size
        ));
    }
    if count >= 2 && last.maxprot != 1 {
        return fail(format!("shared cache linkedit permissions are invalid: {}", last.maxprot));
    }
    if (first.maxprot | if count >= 2 { 4 } else { 0 }) != 5 {
        return fail(format!("shared cache text permissions are invalid: {}", first.maxprot));
    }
    let mut file_end = 0;
    for w in f.mappings.windows(2) {
        file_end += w[0].size;
        if w[0].address + w[0].size > w[1].address || file_end != w[1].fileoff {
            return fail("shared cache mappings overlap".into());
        }
    }
    let Some(cd) = code_directories(d, f.sig_offset as usize)?.first().map(|c| c.0) else {
        return fail("code signature registration for shared cache failed: no CodeDirectory".into());
    };
    if f.sig_size > CS_MAX_BLOB_SIZE {
        return fail(format!(
            "code signature registration for shared cache failed: blob of {:#x} bytes (E2BIG)",
            f.sig_size
        ));
    }
    let (code_limit, hash_size, hash_type, shift) = (be32(d, cd + 32)? as u64, d[cd + 36], d[cd + 37], d[cd + 39]);
    if shift != 12 && shift != 14 {
        return fail(format!("code signature registration for shared cache failed: page shift {shift}"));
    }
    if !matches!((hash_type, hash_size), (1, 20) | (2, 32) | (3, 20) | (4, 48)) {
        return fail(format!("code signature registration for shared cache failed: hash {hash_type} size {hash_size}"));
    }
    let page = 1u64 << shift;
    let signed_end = code_limit.div_ceil(page) * page;
    if signed_end < f.sig_offset {
        return fail("code signature does not cover entire shared cache file".into());
    }
    for m in &f.mappings {
        if m.initprot & VM_PROT_ZF == 0 && m.fileoff + m.size > signed_end {
            return fail(format!("mapping at file offset {:#x}, {:#x} bytes, is not code-signed", m.fileoff, m.size));
        }
    }
    let (sub_off, sub_count) = (dsc::u32_at(d, 0x188)? as u64, dsc::u32_at(d, 0x18c)?);
    if sub_count > 0x7f {
        return fail(format!("shared cache file subcache count exceeds limit: {sub_count:#x}"));
    }
    if !is_main && sub_count != 0 {
        return fail(format!("no shared cache subcache indices: count {sub_count}"));
    }
    if map_off >= 0x1c9 && sub_off + 0x1c00 > len {
        return fail(format!("shared cache file pread() failed, could not read subcache entries: offset {sub_off:#x}"));
    }
    if count < 2 && f.slid.iter().any(|m| m.slide_size != 0) {
        return fail("slide info with no linkedit mapping (dyld stops on a bad optional)".into());
    }
    Ok(None)
}

/// Each file of a cache through `preflight_file`. Problem lines go to `problems`. Returns the count of files that fail.
fn preflight_cache(cache: &Cache, problems: &mut String) -> usize {
    let platform = cache.files.first().and_then(|f| dsc::u32_at(f.data(), 0xd8).ok()).unwrap_or(0);
    let mut failed = 0;
    for (i, f) in cache.files.iter().enumerate() {
        let r = preflight_file(f.data(), f, i == 0, platform).unwrap_or_else(|e| Some(e.to_string()));
        if let Some(m) = r {
            failed += 1;
            let _ = writeln!(problems, "{}: {m}", f.path.display());
        }
    }
    failed
}

/// `a64 preflight`: the checks of dyld and the kernel on a cache, before any boot. Every failure is printed.
pub fn preflight(main: &Path) -> Result<()> {
    let cache = Cache::open(main)?;
    let mut problems = String::new();
    let failed = preflight_cache(&cache, &mut problems);
    print!("{problems}");
    println!("dyld preflight: {} of {} files pass", cache.files.len() - failed, cache.files.len());
    if failed != 0 {
        bail!("{failed} cache files fail");
    }
    Ok(())
}

/// Every changed word of every lowered Mach-O has a rule; subtype is `ARM64_ALL`; new words decode on `cortex-a73`; signatures match.
fn verify_machos(
    orig: &Path,
    new_root: &Path,
    counts: &mut BTreeMap<String, u64>,
    problems: &mut String,
) -> Result<()> {
    let mut list = Vec::new();
    census::walk(orig, &mut list)?;
    list.sort();
    let rules = Rules::parse("all").map_err(|e| anyhow!(e))?;
    #[derive(Default)]
    struct R {
        c: BTreeMap<String, u64>,
        new_code: Vec<u32>,
        p: String,
    }
    let parts: Vec<R> = list
        .par_iter()
        .map(|f| -> Result<R> {
            let mut r = R::default();
            let rel = f.strip_prefix(orig)?;
            let (ma, mb) = (Map::open(f)?, Map::open(&new_root.join(rel))?);
            let (x, y) = (ma.bytes(), mb.bytes());
            if x.len() != y.len() {
                let _ = writeln!(r.p, "{}: size differs", rel.display());
                return Ok(r);
            }
            if x == y {
                *r.c.entry("mach-o files unchanged".into()).or_default() += 1;
                return Ok(r);
            }
            *r.c.entry("mach-o files changed".into()).or_default() += 1;
            for (off, len) in dsc::macho_slices(x) {
                let (sx, sy) = (&x[off..off + len], &y[off..off + len]);
                let Ok(m) = Macho::parse(sx) else { continue };
                if m.cpusubtype & 0xff != 2 || sx == sy {
                    continue;
                }
                if dsc::u32_at(sy, 8)? != 0 {
                    let _ = writeln!(r.p, "{}: subtype not ARM64_ALL", rel.display());
                }
                let mut in_sections: Vec<(usize, usize)> = m
                    .instruction_sections()
                    .map(|s| (s.fileoff as usize, s.fileoff as usize + s.size as usize))
                    .collect();
                in_sections.sort();
                let limit = m.code_signature.map(|c| c.0 as usize).unwrap_or(len);
                let text = m.segment("__TEXT").map(|t| (t.fileoff + t.filesize) as usize).unwrap_or(0);
                let mut at = 0usize;
                while at + 4 <= limit {
                    let (a, b) = (dsc::u32_at(sx, at)?, dsc::u32_at(sy, at)?);
                    if a != b && at != 8 {
                        let k = in_sections.partition_point(|s| s.1 <= at);
                        if in_sections.get(k).is_some_and(|s| s.0 <= at) {
                            if let Some(Ok((n, w))) = a64::one_word(a, &rules) {
                                if w == b {
                                    *r.c.entry(format!("mach-o one-word {n}")).or_default() += 1;
                                } else {
                                    let _ =
                                        writeln!(r.p, "{}+{at:#x}: {a:#x} -> {b:#x}, expected {w:#x}", rel.display());
                                }
                            } else if (a64::lse_decode(a).is_some() || a64::fp16_lowerable(a))
                                && (b & 0xfc00_0000 == 0x1400_0000 || b & 0xfc00_0000 == 0x9400_0000)
                            {
                                *r.c.entry(
                                    if a64::lse_decode(a).is_some() {
                                        "mach-o lse -> branch"
                                    } else {
                                        "mach-o fp16 -> branch"
                                    }
                                    .into(),
                                )
                                .or_default() += 1;
                            } else {
                                let _ = writeln!(r.p, "{}+{at:#x}: {a:#x} -> {b:#x}: no rule", rel.display());
                            }
                        } else if a == 0 && at < text {
                            r.new_code.push(b);
                            *r.c.entry("mach-o new code words".into()).or_default() += 1;
                        } else {
                            let _ = writeln!(r.p, "{}+{at:#x}: {a:#x} -> {b:#x} outside code", rel.display());
                        }
                    }
                    at += 4;
                }
                if let Some((sig, _)) = m.code_signature {
                    for (cd, _) in code_directories(sy, sig as usize)? {
                        let hash_offset = be32(sy, cd + 16)? as usize;
                        let slots = be32(sy, cd + 28)? as usize;
                        let lim = be32(sy, cd + 32)? as usize;
                        let (hs, ht, ps) = (sy[cd + 36] as usize, sy[cd + 37], sy[cd + 39]);
                        let page = 1usize << ps;
                        for i in 0..slots {
                            let mut h = hash_page(ht, &sy[(i * page).min(lim)..((i + 1) * page).min(lim)]);
                            h.truncate(hs);
                            let key = if h[..] == sy[cd + hash_offset + hs * i..cd + hash_offset + hs * (i + 1)] {
                                "mach-o signature pages that match"
                            } else {
                                "mach-o signature pages that do not match"
                            };
                            *r.c.entry(key.into()).or_default() += 1;
                        }
                        *r.c.entry(format!("mach-o CodeDirectory page shift {ps}")).or_default() += 1;
                    }
                }
            }
            Ok(r)
        })
        .collect::<Result<Vec<_>>>()?;
    let mut new_code = Vec::new();
    for r in parts {
        for (k, v) in r.c {
            *counts.entry(k).or_default() += v;
        }
        new_code.extend(r.new_code);
        problems.push_str(&r.p);
    }
    new_code.sort();
    new_code.dedup();
    let tmp = new_root.join("../tmp-verify-macho");
    fs::create_dir_all(&tmp)?;
    let d = census::llvm_all(&new_code, census::BASE, &tmp, false)?;
    let bad = new_code.iter().zip(&d).filter(|(_, v)| v.is_none()).count();
    let _ = fs::remove_dir_all(&tmp);
    counts.insert("mach-o new code: invalid on cortex-a73".into(), bad as u64);
    if bad != 0 {
        let _ = writeln!(problems, "mach-o new code has {bad} words cortex-a73 cannot decode");
    }
    if counts.get("mach-o signature pages that do not match").copied().unwrap_or(0) != 0 {
        let _ = writeln!(problems, "mach-o signature pages do not match");
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    fn align(v: usize, a: usize) -> usize {
        v.div_ceil(a) * a
    }

    /// A thin arm64e Mach-O with one `__text` of `code`, free zero bytes after it, function starts and an ad-hoc signature.
    fn synth_macho(code: &[u32], starts: &[u64]) -> Vec<u8> {
        let text_off = 0x400usize;
        let text_size = code.len() * 4;
        let le_off = 0x4000usize;
        let mut linkedit = Vec::new();
        // function starts: uleb deltas from __TEXT base
        let mut last = 0x1_0000_0000u64;
        for s in starts {
            let mut d = s - last;
            last = *s;
            loop {
                let b = (d & 0x7f) as u8;
                d >>= 7;
                linkedit.push(if d == 0 { b } else { b | 0x80 });
                if d == 0 {
                    break;
                }
            }
        }
        linkedit.push(0);
        linkedit.resize(align(linkedit.len(), 16), 0);
        let (fs_off, fs_size) = (le_off, linkedit.len());
        let sig_off = le_off + linkedit.len();
        // CodeDirectory: version 0x20100, one identifier byte, 4 KiB pages
        let pages = sig_off.div_ceil(4096);
        let cd_header = 44usize;
        let ident_off = cd_header;
        let hash_off = ident_off + 2;
        let cd_len = hash_off + pages * 32;
        let sig_len = 20 + cd_len;
        let mut f = vec![0u8; sig_off + sig_len];
        // header
        f[0..4].copy_from_slice(&0xfeed_facfu32.to_le_bytes());
        f[4..8].copy_from_slice(&0x0100_000cu32.to_le_bytes());
        f[8..12].copy_from_slice(&0x8000_0002u32.to_le_bytes());
        f[12..16].copy_from_slice(&2u32.to_le_bytes());
        let mut lc = Vec::new();
        let seg = |lc: &mut Vec<u8>,
                   name: &str,
                   vm: u64,
                   vmsize: u64,
                   off: u64,
                   fsize: u64,
                   sects: &[(&str, u64, u64, u32)]| {
            let start = lc.len();
            lc.extend_from_slice(&dsc::LC_SEGMENT_64.to_le_bytes());
            lc.extend_from_slice(&((72 + 80 * sects.len()) as u32).to_le_bytes());
            let mut n = [0u8; 16];
            n[..name.len()].copy_from_slice(name.as_bytes());
            lc.extend_from_slice(&n);
            for v in [vm, vmsize, off, fsize] {
                lc.extend_from_slice(&v.to_le_bytes());
            }
            for v in [5u32, 5, sects.len() as u32, 0] {
                lc.extend_from_slice(&v.to_le_bytes());
            }
            for (sn, addr, size, fo) in sects {
                let mut a = [0u8; 16];
                a[..sn.len()].copy_from_slice(sn.as_bytes());
                lc.extend_from_slice(&a);
                let mut b = [0u8; 16];
                b[..name.len()].copy_from_slice(name.as_bytes());
                lc.extend_from_slice(&b);
                lc.extend_from_slice(&addr.to_le_bytes());
                lc.extend_from_slice(&size.to_le_bytes());
                for v in [*fo, 2, 0, 0, dsc::SECTION_INSTRUCTIONS, 0, 0, 0] {
                    lc.extend_from_slice(&v.to_le_bytes());
                }
            }
            assert_eq!(lc.len() - start, 72 + 80 * sects.len());
        };
        seg(
            &mut lc,
            "__TEXT",
            0x1_0000_0000,
            0x4000,
            0,
            0x4000,
            &[("__text", 0x1_0000_0000 + text_off as u64, text_size as u64, text_off as u32)],
        );
        seg(&mut lc, "__LINKEDIT", 0x1_0000_4000, 0x4000, le_off as u64, (linkedit.len() + sig_len) as u64, &[]);
        for (cmd, a, b) in [
            (dsc::LC_FUNCTION_STARTS, fs_off as u32, fs_size as u32),
            (dsc::LC_CODE_SIGNATURE, sig_off as u32, sig_len as u32),
        ] {
            lc.extend_from_slice(&cmd.to_le_bytes());
            lc.extend_from_slice(&16u32.to_le_bytes());
            lc.extend_from_slice(&a.to_le_bytes());
            lc.extend_from_slice(&b.to_le_bytes());
        }
        f[16..20].copy_from_slice(&4u32.to_le_bytes());
        f[20..24].copy_from_slice(&(lc.len() as u32).to_le_bytes());
        f[32..32 + lc.len()].copy_from_slice(&lc);
        for (i, w) in code.iter().enumerate() {
            f[text_off + i * 4..text_off + i * 4 + 4].copy_from_slice(&w.to_le_bytes());
        }
        f[le_off..le_off + linkedit.len()].copy_from_slice(&linkedit);
        // signature
        let s = sig_off;
        f[s..s + 4].copy_from_slice(&CSMAGIC_EMBEDDED.to_be_bytes());
        f[s + 4..s + 8].copy_from_slice(&(sig_len as u32).to_be_bytes());
        f[s + 8..s + 12].copy_from_slice(&1u32.to_be_bytes());
        f[s + 16..s + 20].copy_from_slice(&20u32.to_be_bytes());
        let c = s + 20;
        f[c..c + 4].copy_from_slice(&CSMAGIC_CD.to_be_bytes());
        f[c + 4..c + 8].copy_from_slice(&(cd_len as u32).to_be_bytes());
        f[c + 8..c + 12].copy_from_slice(&0x20100u32.to_be_bytes());
        f[c + 16..c + 20].copy_from_slice(&(hash_off as u32).to_be_bytes());
        f[c + 20..c + 24].copy_from_slice(&(ident_off as u32).to_be_bytes());
        f[c + 28..c + 32].copy_from_slice(&(pages as u32).to_be_bytes());
        f[c + 32..c + 36].copy_from_slice(&(sig_off as u32).to_be_bytes());
        f[c + 36] = 32;
        f[c + 37] = 2;
        f[c + 39] = 12;
        f[c + ident_off] = b'x';
        f
    }

    #[test]
    fn crypto_rfc_vectors() {
        // FIPS 180-4 SHA-1 test vectors
        assert_eq!(hex(&sha1_digest(b"")), "da39a3ee5e6b4b0d3255bfef95601890afd80709");
        assert_eq!(hex(&sha1_digest(b"abc")), "a9993e364706816aba3e25717850c26c9cd0d89d");
        assert_eq!(
            hex(&sha1_digest(b"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")),
            "84983e441c3bd26ebaae4aa1f95129e5e54670f1"
        );
        // RFC 4231 HMAC-SHA256 Test Case 2 (key = "Jefe", data = "what do ya want for nothing?")
        assert_eq!(
            hex(&hmac_sha256_with_key(b"Jefe", b"what do ya want for nothing?")),
            "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"
        );
        // RFC 4231 Test Case 6 (key > 64 bytes)
        assert_eq!(
            hex(&hmac_sha256_with_key(&[0xaa; 131], b"Test Using Larger Than Block-Size Key - Hash Key First")),
            "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54"
        );
    }

    #[test]
    fn plain_slide_keeps_offset_and_next() {
        let e = dsc::SlideV5 { raw: (1 << 63) | (0x7ff << 52) | (1 << 51) | (1 << 50) | (0xabcd << 34) | 0x1234_5678 };
        assert!(e.auth());
        let p = dsc::SlideV5 { raw: e.as_plain() };
        assert!(!p.auth());
        assert_eq!((p.runtime_offset(), p.next(), p.high8()), (e.runtime_offset(), e.next(), 0));
    }

    #[test]
    fn slots_skip_sections_and_nonzero() {
        let mut b = vec![0u8; 4096];
        b[100] = 1; // a nonzero byte splits the run
        let mut out = Vec::new();
        zero_slots(&b, 0x1000, &[(0x1000 + 512, 0x1000 + 1024)], &mut out);
        assert!(out.iter().all(|s| s.1 >= 64 && s.0 % 16 == 0));
        assert!(out.iter().all(|s| !(s.0 < 0x1000 + 1024 && s.0 + s.1 > 0x1000 + 512)));
        assert!(out.iter().all(|s| !(s.0 <= 0x1000 + 100 && s.0 + s.1 > 0x1000 + 100)));
    }

    /// One cache file: header, one r-x mapping, an ad-hoc signature at the end. `subs` subcache suffixes in the main file.
    fn synth_cache_file(address: u64, subs: &[&str]) -> Vec<u8> {
        const CODE: usize = 0x8000;
        let put32 = |b: &mut Vec<u8>, at: usize, v: u32| b[at..at + 4].copy_from_slice(&v.to_le_bytes());
        let put64 = |b: &mut Vec<u8>, at: usize, v: u64| b[at..at + 8].copy_from_slice(&v.to_le_bytes());
        let mut sig = Vec::new();
        for v in [CSMAGIC_EMBEDDED, 0x38, 1, 0, 0x14] {
            sig.extend_from_slice(&v.to_be_bytes());
        }
        for v in [CSMAGIC_CD, 0x24, 0x20400, 2, 0, 0, 0, 0, CODE as u32] {
            sig.extend_from_slice(&v.to_be_bytes());
        }
        sig.extend_from_slice(&[32, 2, 0, 12]);
        let sig_off = CODE;
        let mut b = vec![0u8; CODE + 0x4000];
        b[..16].copy_from_slice(DYLD_MAGIC);
        put32(&mut b, 0x10, 0x228);
        put32(&mut b, 0x14, 1);
        put64(&mut b, 0x28, sig_off as u64);
        put64(&mut b, 0x30, 0x4000);
        put32(&mut b, 0xd8, 2);
        put32(&mut b, 0x138, 0x260);
        put32(&mut b, 0x13c, 1);
        put64(&mut b, 0x228, address);
        put64(&mut b, 0x230, CODE as u64);
        put32(&mut b, 0x240, 5);
        put32(&mut b, 0x244, 5);
        put64(&mut b, 0x260, address);
        put64(&mut b, 0x268, CODE as u64);
        put32(&mut b, 0x290, 5);
        put32(&mut b, 0x294, 5);
        put32(&mut b, 0x1c0, 0x400); // no images
        if !subs.is_empty() {
            put32(&mut b, 0x188, 0x1000);
            put32(&mut b, 0x18c, subs.len() as u32);
            for (i, s) in subs.iter().enumerate() {
                let e = 0x1000 + 56 * i;
                put64(&mut b, e + 16, (i as u64 + 1) * 0x8000);
                b[e + 24..e + 24 + s.len()].copy_from_slice(s.as_bytes());
            }
        }
        b[sig_off..sig_off + sig.len()].copy_from_slice(&sig);
        b
    }

    #[test]
    fn lower_keeps_cache_headers_and_preflight_finds_code_there() {
        let dir = std::env::temp_dir().join(format!("oneios-a64-preflight-{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        let (main, sub) = (dir.join("c"), dir.join("c.01"));
        fs::write(&main, synth_cache_file(0x1_8000_0000, &[".01"])).unwrap();
        let mut bad = synth_cache_file(0x1_8000_8000, &[]);
        fs::write(&sub, &bad).unwrap();
        let cache = Cache::open(&main).unwrap();
        let mut problems = String::new();
        assert_eq!(preflight_cache(&cache, &mut problems), 0, "{problems}");
        // No image in the main file: all of its mapping stays. The subcache keeps only its header and tables.
        let r = cache.reserved_ranges().unwrap();
        assert_eq!(r, vec![(0x1_8000_0000, 0x1_8000_8000), (0x1_8000_8000, 0x1_8000_8000 + 0x298)]);
        let mut taken = r.clone();
        taken.sort();
        let mut slots = Vec::new();
        zero_slots(cache.files[1].data().get(..0x8000).unwrap(), 0x1_8000_8000, &taken, &mut slots);
        assert!(!slots.is_empty());
        assert!(slots.iter().all(|s| s.0 >= 0x1_8000_8000 + 0x298), "{slots:x?}");
        drop(cache);
        // A stub landing on header offset 0x188: preflight catches it with the reason dyld drops for subcaches.
        bad[0x188..0x18c].copy_from_slice(&0xf849_07feu32.to_le_bytes());
        bad[0x18c..0x190].copy_from_slice(&0x1400_41d7u32.to_le_bytes());
        fs::write(&sub, &bad).unwrap();
        let cache = Cache::open(&main).unwrap();
        let mut problems = String::new();
        assert_eq!(preflight_cache(&cache, &mut problems), 1);
        assert!(problems.contains("subcache count exceeds limit"), "{problems}");
        fs::remove_dir_all(&dir).unwrap();
    }

    #[test]
    fn dead_image_with_load_time_code_is_refused() {
        let sect = |name: &str, flags: u32, size: u64| dsc::Section {
            segment: "__TEXT".into(),
            name: name.into(),
            addr: 0x1000,
            size,
            fileoff: 0,
            flags,
            reserved2: 0,
        };
        let image = |sections| Macho { sections, ..Macho::default() };
        // ANECompiler: two offsets in __init_offsets, type 0x16. Trampolines over them crash every daemon that loads it.
        let ane = image(vec![sect("__text", dsc::SECTION_INSTRUCTIONS, 0x143b4e4), sect("__init_offsets", 0x16, 8)]);
        assert!(dead_image_runs_code(&ane).unwrap().contains("__init_offsets"));
        assert!(dead_image_runs_code(&image(vec![sect("__mod_init_func", 0x09, 8)])).is_some());
        assert!(dead_image_runs_code(&image(vec![sect("__objc_nlclslist", 0, 8)])).is_some());
        // VisualGeneration: Swift and ObjC metadata, classes are lazy.
        let vg = image(vec![
            sect("__text", dsc::SECTION_INSTRUCTIONS, 0x29b970),
            sect("__objc_classlist", 0x1000_0000, 0x240),
            sect("__init_offsets", 0x16, 0),
        ]);
        assert_eq!(dead_image_runs_code(&vg), None);
    }

    #[test]
    fn plan_respects_reach() {
        // casal w0, w1, [x2], a dead-x30 site; slot too far away, then one in reach
        let site = LseSite { addr: 0x2_0000_0000, word: 0x88e0_fc41, lr_dead: true };
        let far = plan_lse(vec![site], vec![(0x3_0000_0000, 4096)]);
        assert_eq!((far.bl_sites, far.left_no_space), (0, 1));
        let near = plan_lse(vec![site], vec![(0x2_0100_0000, 4096)]);
        assert_eq!((near.bl_sites, near.left_no_space, near.trampolines), (1, 0, 1));
        let e = near.edits[0];
        assert_eq!(e.new & 0xfc00_0000, 0x9400_0000);
        assert_eq!(e.addr as i64 + ((((e.new & 0x3ff_ffff) as i64) << 38) >> 38) * 4, 0x2_0100_0000);
        // a site with live x30 gets a stub and a b
        let live = plan_lse(vec![LseSite { lr_dead: false, ..site }], vec![(0x2_0100_0000, 4096)]);
        assert_eq!((live.stub_sites, live.edits[0].new & 0xfc00_0000), (1, 0x1400_0000));
        assert!(live.code.iter().any(|c| c.1 == 0xf817_0ffe), "the stub is there");
    }

    /// Whole path on a synthetic file: needs `llvm-mc` on PATH.
    #[test]
    fn synthetic_macho_end_to_end() {
        if std::process::Command::new("llvm-mc").arg("--version").output().is_err() {
            eprintln!("skip: no llvm-mc");
            return;
        }
        let tmp = std::env::temp_dir().join(format!("oneios-a64-lower-test-{}", std::process::id()));
        let _ = fs::remove_dir_all(&tmp);
        fs::create_dir_all(tmp.join("in")).unwrap();
        let base = 0x1_0000_0400u64;
        let code = [
            0xd503_237fu32, // 0 pacibsp: stays, NOP here
            0xa9bf_7bfd,    // 1 stp x29, x30, [sp, #-16]!
            0x88e0_fc41,    // 2 casal w0, w1, [x2]: x30 saved, bl
            0xb8bf_c020,    // 3 ldapr w0, [x1] -> ldar
            0xd73f_0a11,    // 4 blraa x16, x17 -> blr x16
            0xa8c1_7bfd,    // 5 ldp x29, x30, [sp], #16
            0xd65f_0fff,    // 6 retab -> ret
            0xf8e0_0041,    // 7 ldaddal x0, x1, [x2]: leaf, x30 live, stub
            0xd65f_03c0,    // 8 ret
            0xd503_415f,    // 9 msr DIT, #1 -> NOP
            0xd65f_03c0,    // 10 ret
            0xffff_ffff,    // 11 data in code (undecodable): function 3 stops
            0x88e0_fc41,    // 12 LSE-shaped word in the same data island: must stay
        ];
        let file = synth_macho(&code, &[base, base + 7 * 4, base + 9 * 4]);
        let input = tmp.join("in/bin");
        fs::write(&input, &file).unwrap();
        let out = tmp.join("out");
        run(None, std::slice::from_ref(&input), &out, "all", 0, &[], false).unwrap();
        let got = fs::read(out.join("macho/bin")).unwrap();
        let w = |i: usize| u32::from_le_bytes(got[0x400 + i * 4..0x400 + i * 4 + 4].try_into().unwrap());
        assert_eq!(w(0), 0xd503_237f);
        assert_eq!(w(2) & 0xfc00_0000, 0x9400_0000, "casal -> bl");
        assert_eq!(w(3), 0x88df_fc20, "ldapr -> ldar");
        assert_eq!(w(4), 0xd63f_0200, "blraa -> blr");
        assert_eq!(w(6), a64::RET, "retab -> ret");
        assert_eq!(w(7) & 0xfc00_0000, 0x1400_0000, "live x30 -> b to the stub");
        assert_eq!(w(9), a64::NOP, "msr DIT -> NOP");
        assert_eq!(w(12), 0x88e0_fc41, "not proven: stays");
        assert_eq!(u32::from_le_bytes(got[8..12].try_into().unwrap()), 0, "subtype ARM64_ALL");
        // Independent check, and the same bytes on a second run
        let mut counts = BTreeMap::new();
        let mut problems = String::new();
        verify_machos(&tmp.join("in"), &out.join("macho"), &mut counts, &mut problems).unwrap();
        assert_eq!(problems, "", "{counts:?}");
        assert_eq!(counts.get("mach-o signature pages that do not match"), None);
        let out2 = tmp.join("out2");
        run(None, &[input], &out2, "all", 0, &[], false).unwrap();
        assert_eq!(got, fs::read(out2.join("macho/bin")).unwrap());
        let _ = fs::remove_dir_all(&tmp);
    }

    struct SynthCacheImage<'a> {
        path: &'a str,
        /// Offset inside the cache's r-x mapping (must be 4 KiB-aligned).
        img_off: usize,
        /// `__TEXT` segment size (must be 4 KiB-aligned).
        text_seg_size: usize,
        /// Offset of `__text` relative to `img_off`.
        text_rel_off: usize,
        code: &'a [u32],
        /// Function starts as word indices into `code`.
        start_words: &'a [usize],
        /// Fill unused bytes of page 0 of the image with non-zero bytes so `zero_slots` won't use page 0.
        fill_header_page: bool,
        /// Add a real verified 32-byte `__TEXT,__fips_hmacs` section.
        with_fips_seal: bool,
    }

    /// Build a self-contained synthetic dyld shared cache file with images, function starts, optional verified FIPS seal,
    /// and a valid CodeDirectory so both `lower::run` and `lower::run_runtime_table` can process it end-to-end.
    fn synth_cache_with_images(
        base_va: u64,
        code_size: usize,
        images: &[SynthCacheImage<'_>],
        slack_pages: &[usize],
    ) -> Vec<u8> {
        let linkedit_size = 0x4000usize;
        let sig_off = code_size + linkedit_size;
        let pages = sig_off.div_ceil(4096);
        let cd_header = 44usize;
        let ident_off = cd_header;
        let hash_off = ident_off + 2;
        let cd_len = hash_off + pages * 32;
        let sig_len = align(20 + cd_len, SIGNATURE_ALIGN);
        let mut buf = vec![0u8; sig_off + sig_len];

        let put32 = |b: &mut [u8], at: usize, v: u32| b[at..at + 4].copy_from_slice(&v.to_le_bytes());
        let put64 = |b: &mut [u8], at: usize, v: u64| b[at..at + 8].copy_from_slice(&v.to_le_bytes());

        // Pre-fill r-x region past header_end (0x2e0) with non-zero filler (0xcc), then zero out explicitly
        // requested slack pages so test placement is completely controlled.
        for b in &mut buf[0x2e0..code_size] {
            *b = 0xcc;
        }
        for &sp in slack_pages {
            buf[sp..sp + 4096].fill(0);
        }

        // Cache header
        buf[..16].copy_from_slice(DYLD_MAGIC);
        put32(&mut buf, 0x10, 0x228); // mappingOffset
        put32(&mut buf, 0x14, 2); // mappingCount
        put64(&mut buf, 0x28, sig_off as u64);
        put64(&mut buf, 0x30, sig_len as u64);
        put32(&mut buf, 0xd8, 2); // platform iOS
        put64(&mut buf, 224, base_va); // sharedRegionStart
        put64(&mut buf, 232, 0x1_0000_0000); // sharedRegionSize
        put64(&mut buf, 240, 0x2000_0000); // maxSlide
        put32(&mut buf, 0x138, 0x270); // mappingWithSlideOffset
        put32(&mut buf, 0x13c, 2); // mappingWithSlideCount
        put32(&mut buf, 0x1c0, 0x400); // imagesOffset
        put32(&mut buf, 0x1c4, images.len() as u32);

        // Mapping 0 (r-x) and Mapping 1 (r-- LINKEDIT)
        put64(&mut buf, 0x228, base_va);
        put64(&mut buf, 0x230, code_size as u64);
        put64(&mut buf, 0x238, 0);
        put32(&mut buf, 0x240, 5);
        put32(&mut buf, 0x244, 5);
        put64(&mut buf, 0x248, base_va + code_size as u64);
        put64(&mut buf, 0x250, linkedit_size as u64);
        put64(&mut buf, 0x258, code_size as u64);
        put32(&mut buf, 0x260, 1);
        put32(&mut buf, 0x264, 1);

        // MappingWithSlide 0 and 1 (no slide info)
        put64(&mut buf, 0x270, base_va);
        put64(&mut buf, 0x278, code_size as u64);
        put64(&mut buf, 0x280, 0);
        put32(&mut buf, 0x2a0, 5);
        put32(&mut buf, 0x2a4, 5);
        put64(&mut buf, 0x2a8, base_va + code_size as u64);
        put64(&mut buf, 0x2b0, linkedit_size as u64);
        put64(&mut buf, 0x2b8, code_size as u64);
        put32(&mut buf, 0x2d8, 1);
        put32(&mut buf, 0x2dc, 1);

        let mut str_cursor = 0x600usize;
        let mut le_cursor = code_size;
        for (idx, img) in images.iter().enumerate() {
            let img_va = base_va + img.img_off as u64;
            let e = 0x400 + 32 * idx;
            put64(&mut buf, e, img_va);
            put32(&mut buf, e + 24, str_cursor as u32);
            buf[str_cursor..str_cursor + img.path.len()].copy_from_slice(img.path.as_bytes());
            buf[str_cursor + img.path.len()] = 0;
            str_cursor += img.path.len() + 1;

            // Clear image's __TEXT pages first, then optionally keep non-zero filler in header page.
            buf[img.img_off..img.img_off + img.text_seg_size].fill(0);
            if img.fill_header_page {
                buf[img.img_off..img.img_off + 4096].fill(0xcc);
            }

            let text_va = img_va + img.text_rel_off as u64;
            let text_size = img.code.len() * 4;
            let text_file_pos = img.img_off + img.text_rel_off;
            for (k, &w) in img.code.iter().enumerate() {
                put32(&mut buf, text_file_pos + k * 4, w);
            }

            // Encode LC_FUNCTION_STARTS in __LINKEDIT
            let fs_off = le_cursor;
            let mut last = img_va;
            for &wi in img.start_words {
                let target = text_va + wi as u64 * 4;
                let mut d = target - last;
                last = target;
                loop {
                    let b = (d & 0x7f) as u8;
                    d >>= 7;
                    buf[le_cursor] = if d == 0 { b } else { b | 0x80 };
                    le_cursor += 1;
                    if d == 0 {
                        break;
                    }
                }
            }
            buf[le_cursor] = 0;
            le_cursor = align(le_cursor + 1, 16);
            let fs_size = le_cursor - fs_off;

            // Optional FIPS HMAC section inside page 0 right after load commands (at +0x380).
            let fips_rel_off = 0x380usize;
            if img.with_fips_seal {
                let mac = hmac_sha256(&buf[text_file_pos..text_file_pos + text_size]);
                buf[img.img_off + fips_rel_off..img.img_off + fips_rel_off + 32].copy_from_slice(&mac);
            }

            // Mach-O 64-bit header & load commands at img.img_off
            let mut sects: Vec<(&str, u64, u64, u32, u32)> =
                vec![("__text", text_va, text_size as u64, img.text_rel_off as u32, dsc::SECTION_INSTRUCTIONS)];
            if img.with_fips_seal {
                sects.push(("__fips_hmacs", img_va + fips_rel_off as u64, 32, fips_rel_off as u32, 0));
            }
            let mut lc = Vec::new();
            // __TEXT segment
            lc.extend_from_slice(&dsc::LC_SEGMENT_64.to_le_bytes());
            lc.extend_from_slice(&((72 + 80 * sects.len()) as u32).to_le_bytes());
            let mut segname = [0u8; 16];
            segname[..6].copy_from_slice(b"__TEXT");
            lc.extend_from_slice(&segname);
            for v in [img_va, img.text_seg_size as u64, img.img_off as u64, img.text_seg_size as u64] {
                lc.extend_from_slice(&v.to_le_bytes());
            }
            for v in [5u32, 5, sects.len() as u32, 0] {
                lc.extend_from_slice(&v.to_le_bytes());
            }
            for (sn, addr, size, fo, flags) in &sects {
                let mut a = [0u8; 16];
                a[..sn.len()].copy_from_slice(sn.as_bytes());
                lc.extend_from_slice(&a);
                lc.extend_from_slice(&segname);
                lc.extend_from_slice(&addr.to_le_bytes());
                lc.extend_from_slice(&size.to_le_bytes());
                for v in [*fo, 2, 0, 0, *flags, 0, 0, 0] {
                    lc.extend_from_slice(&v.to_le_bytes());
                }
            }
            // __LINKEDIT segment
            lc.extend_from_slice(&dsc::LC_SEGMENT_64.to_le_bytes());
            lc.extend_from_slice(&72u32.to_le_bytes());
            let mut le_name = [0u8; 16];
            le_name[..10].copy_from_slice(b"__LINKEDIT");
            lc.extend_from_slice(&le_name);
            for v in [base_va + code_size as u64, linkedit_size as u64, code_size as u64, linkedit_size as u64] {
                lc.extend_from_slice(&v.to_le_bytes());
            }
            for v in [1u32, 1, 0, 0] {
                lc.extend_from_slice(&v.to_le_bytes());
            }
            // LC_FUNCTION_STARTS
            lc.extend_from_slice(&dsc::LC_FUNCTION_STARTS.to_le_bytes());
            lc.extend_from_slice(&16u32.to_le_bytes());
            lc.extend_from_slice(&(fs_off as u32).to_le_bytes());
            lc.extend_from_slice(&(fs_size as u32).to_le_bytes());

            let h = img.img_off;
            put32(&mut buf, h, table::MH_MAGIC_64);
            put32(&mut buf, h + 4, table::CPU_TYPE_ARM64);
            put32(&mut buf, h + 8, 0x8000_0002); // arm64e
            put32(&mut buf, h + 12, 6); // MH_DYLIB
            put32(&mut buf, h + 16, 3); // ncmds
            put32(&mut buf, h + 20, lc.len() as u32);
            put32(&mut buf, h + 24, 0);
            put32(&mut buf, h + 28, 0);
            buf[h + 32..h + 32 + lc.len()].copy_from_slice(&lc);
        }

        // Embedded CodeDirectory at sig_off
        let s = sig_off;
        buf[s..s + 4].copy_from_slice(&CSMAGIC_EMBEDDED.to_be_bytes());
        buf[s + 4..s + 8].copy_from_slice(&((20 + cd_len) as u32).to_be_bytes());
        buf[s + 8..s + 12].copy_from_slice(&1u32.to_be_bytes());
        buf[s + 16..s + 20].copy_from_slice(&20u32.to_be_bytes());
        let c = s + 20;
        buf[c..c + 4].copy_from_slice(&CSMAGIC_CD.to_be_bytes());
        buf[c + 4..c + 8].copy_from_slice(&(cd_len as u32).to_be_bytes());
        buf[c + 8..c + 12].copy_from_slice(&0x20100u32.to_be_bytes());
        buf[c + 16..c + 20].copy_from_slice(&(hash_off as u32).to_be_bytes());
        buf[c + 20..c + 24].copy_from_slice(&(ident_off as u32).to_be_bytes());
        buf[c + 28..c + 32].copy_from_slice(&(pages as u32).to_be_bytes());
        buf[c + 32..c + 36].copy_from_slice(&(sig_off as u32).to_be_bytes());
        buf[c + 36] = 32;
        buf[c + 37] = 2;
        buf[c + 39] = 12;
        buf[c + ident_off] = b'c';
        buf
    }

    fn apply_runtime_table_and_page_safe(
        rt: &table::RuntimeTable,
        orig_page: &[u8],
        unslid_va: Option<u64>,
    ) -> Vec<u8> {
        let mut words = [0u32; table::WORDS_PER_PAGE];
        for (i, chunk) in orig_page.as_chunks::<4>().0.iter().enumerate() {
            words[i] = u32::from_le_bytes(*chunk);
        }
        let is_hdr = table::is_macho_header_page(orig_page);
        rt.apply_to_page(&mut words, unslid_va).unwrap();
        if !is_hdr {
            for w in &mut words {
                if let Some(repl) = table::non_pac_one_word_page_safe(*w) {
                    *w = repl;
                }
            }
        }
        let mut out = vec![0u8; table::PAGE_SIZE as usize];
        for (i, &w) in words.iter().enumerate() {
            out[i * 4..i * 4 + 4].copy_from_slice(&w.to_le_bytes());
        }
        out
    }

    #[test]
    fn runtime_table_synthetic_cache_matches_lower_exact_bytes() {
        if std::process::Command::new("llvm-mc").arg("--version").output().is_err() {
            eprintln!("skip: no llvm-mc");
            return;
        }
        let tmp = TempDir::new("oneios-a64-rt-equiv").unwrap();
        let base_va = 0x1_8000_0000u64;
        // Comprehensive mix of every instruction class on page 1 (0x5000):
        let code = [
            0xd503_237fu32, // 0: pacibsp (hint, stays)
            0xa9bf_7bfd,    // 1: stp x29, x30, [sp, #-16]!
            0xdac1_0c11,    // 2: pacdb x17, x0 -> NOP (filtered page-safe)
            0xf820_2420,    // 3: ldraa x0, [x1, #16] -> ldr (KEPT)
            0x9ac0_3020,    // 4: pacga x0, x1, x0 -> movz x0, #0 (KEPT)
            0xd503_30ff,    // 5: sb -> isb (KEPT)
            0xd940_0020,    // 6: ldapur x0, [x1] -> ldar (KEPT)
            0xb8bf_c020,    // 7: ldapr w0, [x1] -> ldar (filtered page-safe)
            0xd503_415f,    // 8: msr DIT, #1 -> NOP (filtered page-safe)
            0xd53b_42a3,    // 9: mrs x3, DIT -> mov x3, #0 (filtered page-safe)
            0x88e0_fc41,    // 10: casal w0, w1, [x2] (LSE, x30 dead -> bl)
            0x1ee0_2040,    // 11: fcmp h2, h0 (FP16, x30 dead -> bl)
            0x1eee_1001,    // 12: fmov h1, #1.0 (FP16, x30 dead -> bl)
            0xd73f_0a11,    // 13: blraa x16, x17 -> blr x16 (filtered page-safe)
            0xa8c1_7bfd,    // 14: ldp x29, x30, [sp], #16
            0xd65f_0fff,    // 15: retab -> ret (filtered page-safe)
            // Function 2 (leaf, x30 live):
            0xf8e0_0041, // 16: ldaddal x0, x1, [x2] (LSE, x30 live -> b stub)
            0xd65f_03c0, // 17: ret
            // Function 3 (objc_msgSend bucket-race hit path):
            0x5400_0081,       // 18: b.ne +16 (to idx 22)
            a64::OBJC_EOR_SEL, // 19: eor x10, x10, x1 -> cbz x17, miss (KEPT)
            a64::OBJC_EOR_CLS, // 20: eor x10, x10, x16 -> nop (KEPT)
            0xd71f_0e2a,       // 21: brab x17, x10 -> br x17 (filtered page-safe)
            0xb400_0049,       // 22: cbz x9, +8 (miss at idx 24)
            0xd65f_03c0,       // 23: ret
            0xd65f_03c0,       // 24: ret (miss target)
            // Data island after undecodable word:
            0xffff_ffff, // 25: undecodable
            0x88e0_fc41, // 26: unproven LSE (must stay untouched)
        ];
        // Place image at 0x4000, __TEXT size 0x2000 (header on 0x4000, code on 0x5000).
        // Put non-zero filler in header page 0x4000 AND trailing bytes of 0x5000 so zero_slots uses 0x6000..0x8000.
        let mut cache_bytes = synth_cache_with_images(
            base_va,
            0x8000,
            &[SynthCacheImage {
                path: "/usr/lib/libtest.dylib",
                img_off: 0x4000,
                text_seg_size: 0x2000,
                text_rel_off: 0x1000,
                code: &code,
                start_words: &[0, 16, 18],
                fill_header_page: true,
                with_fips_seal: false,
            }],
            &[0x6000, 0x7000],
        );
        // Fill unused tail of page 0x5000 with 0xcc so trampolines go into all-zero pages 0x6000..0x8000.
        cache_bytes[0x5000 + code.len() * 4..0x6000].fill(0xcc);

        let cache_path = tmp.path().join("dyld_shared_cache_arm64e");
        fs::write(&cache_path, &cache_bytes).unwrap();

        let lower_out = tmp.path().join("lowered");
        run(Some(&cache_path), &[], &lower_out, "all", 0, &[], false).unwrap();

        let table_path = tmp.path().join("laurel.a64t");
        let stats = run_runtime_table(Some(&cache_path), &[], &table_path, None, "all", &[], false).unwrap();

        // Input cache file was never modified.
        assert_eq!(fs::read(&cache_path).unwrap(), cache_bytes);

        let raw_table = fs::read(&table_path).unwrap();
        let rt = table::RuntimeTable::from_bytes(&raw_table).unwrap();
        assert_eq!(rt.shared_region_start, base_va);
        assert_eq!(rt.shared_region_size, 0x1_0000_0000);
        assert_eq!(rt.max_slide, 0x2000_0000);
        assert_eq!(stats.hash_pages, 1);
        assert!(stats.zero_pages >= 1);
        assert!(stats.filtered_page_safe_edits >= 7);
        assert_eq!(stats.fips_pages_excluded, 0);
        assert_eq!(stats.header_pages_excluded, 0);
        assert_eq!(stats.skipped_hash_collisions, 0);
        assert_eq!(rt.hash_pages[0].page_flags & table::FLAG_UNIQUE_DSC_VA, table::FLAG_UNIQUE_DSC_VA);
        assert_eq!(rt.hash_pages[0].unslid_va, base_va + 0x5000);

        // Compare EVERY executable 4 KiB page against `a64 lower` byte-for-byte!
        let lowered_cache = fs::read(lower_out.join("dyld_shared_cache_arm64e")).unwrap();
        for page_off in (0..0x8000usize).step_by(4096) {
            let va = base_va + page_off as u64;
            let got = apply_runtime_table_and_page_safe(&rt, &cache_bytes[page_off..page_off + 4096], Some(va));
            let want = &lowered_cache[page_off..page_off + 4096];
            assert_eq!(got.as_slice(), want, "page {va:#x} (fileoff {page_off:#x}) differs from a64 lower");
        }
    }

    #[test]
    fn runtime_table_excludes_fips_text_and_macho_headers() {
        if std::process::Command::new("llvm-mc").arg("--version").output().is_err() {
            eprintln!("skip: no llvm-mc");
            return;
        }
        let tmp = TempDir::new("oneios-a64-rt-excl").unwrap();
        let base_va = 0x1_8000_0000u64;

        // Image 1: __text starts inside its Mach-O header page (0x4000 + 0x400) and continues into page 0x5000.
        let mut img1_code = vec![a64::NOP; 1024];
        // In header page (0x4000): function starting at word 0 (offset 0x400)
        img1_code[0] = 0xa9bf_7bfd; // stp x29, x30, [sp, #-16]!
        img1_code[1] = 0x88e0_fc41; // casal (inside header page -> MUST be excluded)
        img1_code[2] = 0xf820_2420; // ldraa (inside header page -> MUST be excluded)
        img1_code[3] = 0xa8c1_7bfd; // ldp x29, x30, [sp], #16
        img1_code[4] = 0xd65f_03c0; // ret
                                    // In page 1 (0x5000, word index (0x1000 - 0x400)/4 = 768):
        let p1_idx = (0x1000 - 0x400) / 4;
        img1_code[p1_idx] = 0xa9bf_7bfd;
        img1_code[p1_idx + 1] = 0x88e0_fc41; // casal -> bl trampoline
        img1_code[p1_idx + 2] = 0xf820_2420; // ldraa -> ldr
        img1_code[p1_idx + 3] = 0xd503_30ff; // sb -> isb
        img1_code[p1_idx + 4] = 0xa8c1_7bfd;
        img1_code[p1_idx + 5] = 0xd65f_03c0;

        // Image 2: verified FIPS libcorecrypto.dylib at 0x8000 (header 0x8000, __text 0x9000, zero tail in 0x9000..0xa000).
        let fips_code = [
            0xa9bf_7bfd, // stp x29, x30, [sp, #-16]!
            0x88e0_fc41, // casal (in FIPS __TEXT -> MUST be excluded)
            0xf820_2420, // ldraa (in FIPS __TEXT -> MUST be excluded)
            0x9ac0_3020, // pacga (in FIPS __TEXT -> MUST be excluded)
            0xd503_30ff, // sb (in FIPS __TEXT -> MUST be excluded)
            0xa8c1_7bfd,
            0xd65f_03c0,
        ];

        let cache_bytes = synth_cache_with_images(
            base_va,
            0xc000,
            &[
                SynthCacheImage {
                    path: "/usr/lib/libnormal.dylib",
                    img_off: 0x4000,
                    text_seg_size: 0x2000,
                    text_rel_off: 0x400,
                    code: &img1_code,
                    start_words: &[0, p1_idx],
                    fill_header_page: false, // leave zeros in header page to verify no trampoline lands there!
                    with_fips_seal: false,
                },
                SynthCacheImage {
                    path: "/usr/lib/system/libcorecrypto.dylib",
                    img_off: 0x8000,
                    text_seg_size: 0x2000,
                    text_rel_off: 0x1000,
                    code: &fips_code,
                    start_words: &[0],
                    fill_header_page: false,
                    with_fips_seal: true,
                },
            ],
            &[0xa000, 0xb000],
        );
        let cache_path = tmp.path().join("dyld_shared_cache_arm64e");
        fs::write(&cache_path, &cache_bytes).unwrap();

        let table_path = tmp.path().join("excl.a64t");
        let stats = run_runtime_table(Some(&cache_path), &[], &table_path, None, "all", &[], false).unwrap();
        let rt = table::RuntimeTable::from_bytes(&fs::read(&table_path).unwrap()).unwrap();

        assert!(stats.fips_pages_excluded >= 1);
        assert!(stats.header_pages_excluded >= 1);

        // Verify neither header page (0x4000, 0x8000) nor FIPS __TEXT page (0x9000) appears anywhere in the table!
        for forbidden_va in [base_va + 0x4000, base_va + 0x8000, base_va + 0x9000] {
            let off = (forbidden_va - base_va) as usize;
            let sha: [u8; 32] = Sha256::digest(&cache_bytes[off..off + 4096]).into();
            assert!(rt.lookup_hash(&sha).is_none(), "forbidden page {forbidden_va:#x} must not appear in hash_pages");
            assert!(
                rt.lookup_zero(forbidden_va).is_none(),
                "forbidden page {forbidden_va:#x} must not appear in zero_pages"
            );
            assert!(
                rt.hash_pages.iter().all(|p| p.unslid_va != forbidden_va),
                "forbidden page {forbidden_va:#x} must not appear by unslid_va"
            );
        }

        // Verify Image 1 page 1 (0x5000) IS present with FLAG_UNIQUE_DSC_VA | FLAG_HAS_TRAMPOLINE,
        // and its LSE branch lands outside FIPS (0x8000..0xa000) and header (0x4000..0x5000).
        let p1_sha: [u8; 32] = Sha256::digest(&cache_bytes[0x5000..0x6000]).into();
        let hp = rt.lookup_hash(&p1_sha).expect("page 0x5000 must be patched");
        assert_eq!(hp.unslid_va, base_va + 0x5000);
        assert_eq!(hp.page_flags, table::FLAG_UNIQUE_DSC_VA | table::FLAG_HAS_TRAMPOLINE);
        assert!(hp.edits.iter().any(|e| e.expected_old == 0xf820_2420));
        assert!(hp.edits.iter().any(|e| e.expected_old == 0xd503_30ff));
        let bl = hp.edits.iter().find(|e| e.expected_old == 0x88e0_fc41).expect("casal must be lowered to bl");
        assert_eq!(bl.new_word & 0xfc00_0000, 0x9400_0000);
        let imm = (((bl.new_word & 0x3ff_ffff) as i64) << 38) >> 38;
        let site_va = base_va + 0x5000 + u64::from(bl.word_idx) * 4;
        let target_va = (site_va as i64 + imm * 4) as u64;
        assert!(
            !(base_va + 0x4000..base_va + 0x5000).contains(&target_va),
            "trampoline target {target_va:#x} must not land in Mach-O header page"
        );
        assert!(
            !(base_va + 0x8000..base_va + 0xa000).contains(&target_va),
            "trampoline target {target_va:#x} must not land in FIPS __TEXT"
        );
        assert_eq!(target_va, base_va + 0x5400);
    }

    /// A dyld shared-cache dylib's page 0 (`MH_DYLIB` + `MH_DYLIB_IN_CACHE`, where `objc_msgSend` lives) is lowered
    /// past `32 + sizeofcmds`, like xnuhost's `user_text_fixup`: every edit at or above its `min_word_idx`, the header
    /// and load commands untouched, and no trampoline on that page.
    #[test]
    fn runtime_table_lowers_dsc_dylib_header_page_past_load_commands() {
        if std::process::Command::new("llvm-mc").arg("--version").output().is_err() {
            eprintln!("skip: no llvm-mc");
            return;
        }
        let tmp = TempDir::new("oneios-a64-rt-dschdr").unwrap();
        let base_va = 0x1_8000_0000u64;

        // __text at 0x4400 on the image's header page 0x4000 (word 256 of that page).
        let mut code = vec![a64::NOP; 256];
        code[0] = 0xa9bf_7bfd; // stp x29, x30, [sp, #-16]!
        code[1] = 0x88e0_fc41; // casal -> bl trampoline
        code[2] = 0xf820_2420; // ldraa -> ldr
        code[3] = 0xa8c1_7bfd; // ldp x29, x30, [sp], #16
        code[4] = 0xd65f_03c0; // ret
        let mut cache_bytes = synth_cache_with_images(
            base_va,
            0xc000,
            &[SynthCacheImage {
                path: "/usr/lib/libobjc.A.dylib",
                img_off: 0x4000,
                text_seg_size: 0x2000,
                text_rel_off: 0x400,
                code: &code,
                start_words: &[0],
                fill_header_page: false, // zeros on the header page: no trampoline may use them
                with_fips_seal: false,
            }],
            &[0xa000, 0xb000],
        );
        // Mark the image as a shared-cache dylib (`mach_header_64.flags |= MH_DYLIB_IN_CACHE`).
        let flags_at = 0x4000 + 24;
        let flags = u32::from_le_bytes(cache_bytes[flags_at..flags_at + 4].try_into().unwrap());
        cache_bytes[flags_at..flags_at + 4].copy_from_slice(&(flags | table::MH_DYLIB_IN_CACHE).to_le_bytes());
        let hdr_page = cache_bytes[0x4000..0x5000].to_vec();
        let min_word = table::dsc_dylib_header_end_word(&hdr_page).expect("DSC dylib header page");
        assert!(min_word <= 256, "load commands end at word {min_word}, past __text");

        let cache_path = tmp.path().join("dyld_shared_cache_arm64e");
        fs::write(&cache_path, &cache_bytes).unwrap();
        let table_path = tmp.path().join("dschdr.a64t");
        let stats = run_runtime_table(Some(&cache_path), &[], &table_path, None, "all", &[], false).unwrap();
        assert_eq!(stats.header_pages_excluded, 0);
        let rt = table::RuntimeTable::from_bytes(&fs::read(&table_path).unwrap()).unwrap();

        let sha: [u8; 32] = Sha256::digest(&hdr_page).into();
        let hp = rt.lookup_hash(&sha).expect("DSC dylib header page must be in the table");
        assert_eq!(hp.unslid_va, base_va + 0x4000);
        assert!(hp.edits.iter().all(|e| usize::from(e.word_idx) >= min_word));
        assert!(hp.edits.iter().any(|e| e.word_idx == 258 && e.expected_old == 0xf820_2420));
        let bl = hp
            .edits
            .iter()
            .find(|e| e.word_idx == 257 && e.expected_old == 0x88e0_fc41)
            .expect("casal on the header page must be lowered to bl");
        assert_eq!(bl.new_word & 0xfc00_0000, 0x9400_0000);
        let imm = (((bl.new_word & 0x3ff_ffff) as i64) << 38) >> 38;
        let target_va = (base_va as i64 + 0x4000 + 257 * 4 + imm * 4) as u64;
        assert!(
            !(base_va + 0x4000..base_va + 0x5000).contains(&target_va),
            "trampoline target {target_va:#x} must not land on the header page"
        );

        // Applied as xnuhost does: header and load commands byte-identical, code past them lowered.
        let patched = apply_runtime_table_and_page_safe(&rt, &hdr_page, Some(base_va + 0x4000));
        assert_eq!(patched[..min_word * 4], hdr_page[..min_word * 4]);
        assert_ne!(patched[257 * 4..259 * 4], hdr_page[257 * 4..259 * 4]);
    }

    #[test]
    fn runtime_table_dedup_and_collision_in_synthetic_cache() {
        if std::process::Command::new("llvm-mc").arg("--version").output().is_err() {
            eprintln!("skip: no llvm-mc");
            return;
        }
        let tmp = TempDir::new("oneios-a64-rt-dedup").unwrap();
        let base_va = 0x1_8000_0000u64;

        // Identical non-PC-relative code (deduplicates cleanly with FLAG_UNIQUE_DSC_VA cleared).
        let ident_code = [
            0xa9bf_7bfdu32,
            0xf820_2420, // ldraa
            0x9ac0_3020, // pacga
            0xd503_30ff, // sb
            0xa8c1_7bfd,
            0xd65f_03c0,
        ];
        // Identical LSE code placed at two different VAs -> different PC-relative `bl` offsets -> collision skipped!
        let lse_collide_code = [
            0xa9bf_7bfdu32,
            0x88e0_fc41, // casal -> bl (different offset at 0x9000 vs 0xb000)
            0xa8c1_7bfd,
            0xd65f_03c0,
        ];
        // Unique LSE code -> kept with FLAG_UNIQUE_DSC_VA set.
        let uniq_code = [
            0xa9bf_7bfdu32,
            0x88e0_fc41, // casal -> bl
            0xd503_30ff, // sb (makes page SHA-256 distinct from lse_collide_code)
            0xa8c1_7bfd,
            0xd65f_03c0,
        ];

        let cache_bytes = synth_cache_with_images(
            base_va,
            0x1_0000,
            &[
                SynthCacheImage {
                    path: "/usr/lib/libdup1.dylib",
                    img_off: 0x4000,
                    text_seg_size: 0x2000,
                    text_rel_off: 0x1000,
                    code: &ident_code,
                    start_words: &[0],
                    fill_header_page: true,
                    with_fips_seal: false,
                },
                SynthCacheImage {
                    path: "/usr/lib/libdup2.dylib",
                    img_off: 0x6000,
                    text_seg_size: 0x2000,
                    text_rel_off: 0x1000,
                    code: &ident_code,
                    start_words: &[0],
                    fill_header_page: true,
                    with_fips_seal: false,
                },
                SynthCacheImage {
                    path: "/usr/lib/libcol1.dylib",
                    img_off: 0x8000,
                    text_seg_size: 0x2000,
                    text_rel_off: 0x1000,
                    code: &lse_collide_code,
                    start_words: &[0],
                    fill_header_page: true,
                    with_fips_seal: false,
                },
                SynthCacheImage {
                    path: "/usr/lib/libcol2.dylib",
                    img_off: 0xa000,
                    text_seg_size: 0x2000,
                    text_rel_off: 0x1000,
                    code: &lse_collide_code,
                    start_words: &[0],
                    fill_header_page: true,
                    with_fips_seal: false,
                },
                SynthCacheImage {
                    path: "/usr/lib/libuniq.dylib",
                    img_off: 0xc000,
                    text_seg_size: 0x2000,
                    text_rel_off: 0x1000,
                    code: &uniq_code,
                    start_words: &[0],
                    fill_header_page: true,
                    with_fips_seal: false,
                },
            ],
            &[0xe000, 0xf000],
        );
        // Make unique page 0xd000 have non-zero tail so the trampoline lands in all-zero slack page 0xe000
        // (while duplicate pages 0x5000, 0x7000, 0x9000, 0xb000 keep zero tails to also prove dup_nonzero_pages
        // prevented any trampoline from landing on a duplicate non-zero page!).
        let mut cache_bytes = cache_bytes;
        cache_bytes[0xd000 + uniq_code.len() * 4..0xe000].fill(0xcc);

        let cache_path = tmp.path().join("dyld_shared_cache_arm64e");
        fs::write(&cache_path, &cache_bytes).unwrap();

        let table_path = tmp.path().join("dedup.a64t");
        let stats = run_runtime_table(Some(&cache_path), &[], &table_path, None, "all", &[], false).unwrap();
        let rt = table::RuntimeTable::from_bytes(&fs::read(&table_path).unwrap()).unwrap();

        assert_eq!(stats.dedup_hash_pages, 1);
        assert_eq!(stats.skipped_hash_collisions, 2);
        assert_eq!(stats.dropped_trampoline_pages, 0);
        assert_eq!(stats.hash_pages, 2); // 1 merged dup + 1 unique
        assert_eq!(stats.zero_pages, 1); // 0xe000 trampoline page

        // Merged duplicate page: present once, unslid_va == 0, FLAG_UNIQUE_DSC_VA cleared.
        let dup_sha: [u8; 32] = Sha256::digest(&cache_bytes[0x5000..0x6000]).into();
        let dup_hp = rt.lookup_hash(&dup_sha).expect("merged duplicate must exist");
        assert_eq!(dup_hp.unslid_va, 0);
        assert_eq!(dup_hp.page_flags & table::FLAG_UNIQUE_DSC_VA, 0);

        // Colliding LSE pages: both dropped.
        let col_sha: [u8; 32] = Sha256::digest(&cache_bytes[0x9000..0xa000]).into();
        assert!(rt.lookup_hash(&col_sha).is_none());

        // Unique LSE page: present with FLAG_UNIQUE_DSC_VA set.
        let uniq_sha: [u8; 32] = Sha256::digest(&cache_bytes[0xd000..0xe000]).into();
        let uniq_hp = rt.lookup_hash(&uniq_sha).expect("unique page must exist");
        assert_eq!(uniq_hp.unslid_va, base_va + 0xd000);
        assert_ne!(uniq_hp.page_flags & table::FLAG_UNIQUE_DSC_VA, 0);

        // Trampoline landed in all-zero slack page 0xe000, NOT on any duplicate non-zero page!
        assert!(rt.lookup_zero(base_va + 0xe000).is_some());
    }

    #[test]
    fn runtime_table_standalone_macho_header_exclusion_and_nonzero_slack() {
        if std::process::Command::new("llvm-mc").arg("--version").output().is_err() {
            eprintln!("skip: no llvm-mc");
            return;
        }
        let tmp = TempDir::new("oneios-a64-rt-macho").unwrap();

        // Part 1: small Mach-O whose __text is entirely inside macho_signed_header_bytes (16 KiB).
        let base = 0x1_0000_0400u64;
        let small_code = [
            0xa9bf_7bfd,
            0x88e0_fc41, // casal
            0xf820_2420, // ldraa
            0xa8c1_7bfd,
            0xd65f_03c0,
        ];
        let small_bin = tmp.path().join("small_bin");
        fs::write(&small_bin, synth_macho(&small_code, &[base])).unwrap();
        let small_tbl = tmp.path().join("small.a64t");
        let small_stats =
            run_runtime_table(None, std::slice::from_ref(&small_bin), &small_tbl, None, "all", &[], false).unwrap();
        assert_eq!(small_stats.header_pages_excluded, 1);
        assert_eq!(small_stats.hash_pages, 0);
        assert_eq!(small_stats.zero_pages, 0);

        // Part 2: 32 KiB __TEXT Mach-O with __text at fileoff 0x4000 (past 16 KiB signed header),
        // tail zero-slack in page 0x4000, and all-zero pages at 0x5000..0x8000.
        let text_off = 0x4000usize;
        let text_seg_size = 0x8000usize;
        let le_off = text_seg_size;
        let code = [
            0xa9bf_7bfdu32, // 0: stp x29, x30, [sp, #-16]!
            0x88e0_fc41,    // 1: casal -> bl to trampoline in page 0x4000 tail zero slack!
            0xf820_2420,    // 2: ldraa -> ldr
            0xd503_30ff,    // 3: sb -> isb
            0xb8bf_c020,    // 4: ldapr -> filtered page-safe
            0xa8c1_7bfd,    // 5: ldp x29, x30, [sp], #16
            0xd65f_0fff,    // 6: retab -> filtered page-safe
        ];
        let text_size = code.len() * 4;
        let mut linkedit = Vec::new();
        // function start at offset 0x4000 from __TEXT base
        let mut d = text_off as u64;
        loop {
            let b = (d & 0x7f) as u8;
            d >>= 7;
            linkedit.push(if d == 0 { b } else { b | 0x80 });
            if d == 0 {
                break;
            }
        }
        linkedit.push(0);
        linkedit.resize(align(linkedit.len(), 16), 0);
        let mut f = vec![0u8; le_off + linkedit.len()];
        f[0..4].copy_from_slice(&table::MH_MAGIC_64.to_le_bytes());
        f[4..8].copy_from_slice(&table::CPU_TYPE_ARM64.to_le_bytes());
        f[8..12].copy_from_slice(&0x8000_0002u32.to_le_bytes());
        f[12..16].copy_from_slice(&2u32.to_le_bytes());
        let mut lc = Vec::new();
        // __TEXT segment (0x8000 bytes) with __text at 0x4000
        lc.extend_from_slice(&dsc::LC_SEGMENT_64.to_le_bytes());
        lc.extend_from_slice(&(72u32 + 80).to_le_bytes());
        let mut segname = [0u8; 16];
        segname[..6].copy_from_slice(b"__TEXT");
        lc.extend_from_slice(&segname);
        for v in [0x1_0000_0000u64, text_seg_size as u64, 0, text_seg_size as u64] {
            lc.extend_from_slice(&v.to_le_bytes());
        }
        for v in [5u32, 5, 1, 0] {
            lc.extend_from_slice(&v.to_le_bytes());
        }
        let mut sectname = [0u8; 16];
        sectname[..6].copy_from_slice(b"__text");
        lc.extend_from_slice(&sectname);
        lc.extend_from_slice(&segname);
        lc.extend_from_slice(&(0x1_0000_0000u64 + text_off as u64).to_le_bytes());
        lc.extend_from_slice(&(text_size as u64).to_le_bytes());
        for v in [text_off as u32, 2, 0, 0, dsc::SECTION_INSTRUCTIONS, 0, 0, 0] {
            lc.extend_from_slice(&v.to_le_bytes());
        }
        // __LINKEDIT segment
        lc.extend_from_slice(&dsc::LC_SEGMENT_64.to_le_bytes());
        lc.extend_from_slice(&72u32.to_le_bytes());
        let mut lename = [0u8; 16];
        lename[..10].copy_from_slice(b"__LINKEDIT");
        lc.extend_from_slice(&lename);
        for v in [0x1_0000_0000u64 + le_off as u64, 0x4000, le_off as u64, linkedit.len() as u64] {
            lc.extend_from_slice(&v.to_le_bytes());
        }
        for v in [1u32, 1, 0, 0] {
            lc.extend_from_slice(&v.to_le_bytes());
        }
        // LC_FUNCTION_STARTS
        lc.extend_from_slice(&dsc::LC_FUNCTION_STARTS.to_le_bytes());
        lc.extend_from_slice(&16u32.to_le_bytes());
        lc.extend_from_slice(&(le_off as u32).to_le_bytes());
        lc.extend_from_slice(&(linkedit.len() as u32).to_le_bytes());
        f[16..20].copy_from_slice(&3u32.to_le_bytes());
        f[20..24].copy_from_slice(&(lc.len() as u32).to_le_bytes());
        f[32..32 + lc.len()].copy_from_slice(&lc);
        for (i, w) in code.iter().enumerate() {
            f[text_off + i * 4..text_off + i * 4 + 4].copy_from_slice(&w.to_le_bytes());
        }
        f[le_off..le_off + linkedit.len()].copy_from_slice(&linkedit);

        let large_bin = tmp.path().join("large_bin");
        fs::write(&large_bin, &f).unwrap();
        let large_tbl = tmp.path().join("large.a64t");
        let stats =
            run_runtime_table(None, std::slice::from_ref(&large_bin), &large_tbl, None, "all", &[], false).unwrap();
        let rt = table::RuntimeTable::from_bytes(&fs::read(&large_tbl).unwrap()).unwrap();
        assert_eq!(stats.hash_pages, 1);
        assert_eq!(stats.zero_pages, 0);
        assert_eq!(stats.filtered_page_safe_edits, 2);

        let p4_sha: [u8; 32] = Sha256::digest(&f[text_off..text_off + 4096]).into();
        let hp = rt.lookup_hash(&p4_sha).expect("page 0x4000 must be in table");
        assert_eq!(hp.unslid_va, 0);
        assert_eq!(hp.page_flags & table::FLAG_UNIQUE_DSC_VA, 0);
        assert_ne!(hp.page_flags & table::FLAG_HAS_TRAMPOLINE, 0);

        let patched = apply_runtime_table_and_page_safe(&rt, &f[text_off..text_off + 4096], None);
        let word = |idx: usize| -> u32 { u32::from_le_bytes(patched[idx * 4..idx * 4 + 4].try_into().unwrap()) };
        assert_eq!(word(1) & 0xfc00_0000, 0x9400_0000, "casal -> bl");
        assert_eq!(word(2), 0xf940_0820, "ldraa -> ldr");
        assert_eq!(word(3), 0xd503_3fdf, "sb -> isb");
        assert_eq!(word(4), 0x88df_fc20, "ldapr -> ldar (via page-safe)");
        assert_eq!(word(6), a64::RET, "retab -> ret (via page-safe)");
        // Verify trampoline sits inside page 0x4000 (not in all-zero page 0x5000).
        let imm = (((word(1) & 0x3ff_ffff) as i64) << 38) >> 38;
        let tramp_idx = (1i64 + imm) as usize;
        assert!(tramp_idx < table::WORDS_PER_PAGE);
        assert_eq!(word(tramp_idx), enc::sub_sp(a64::TRAMP_FRAME));
    }
}
