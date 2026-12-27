//! The dyld shared cache, read in place: the port of `scripts/debug/dsc.py`'s `Cache` class. Every method keeps the
//! Python's behaviour (which mapping an address falls in, which symbols an image has, how they sort), so the index
//! built from it and the direct path both answer as dsc.py does.

use anyhow::{anyhow, bail, Context, Result};
use oneios_common::Map;
use std::borrow::Cow;
use std::collections::HashMap;
use std::path::{Path, PathBuf};

/// The name of the main cache file in the cache's folder.
pub const MAIN_NAME: &str = "dyld_shared_cache_arm64e";
/// The main file's names: arm64e (iOS 27 of the iPhone18,2) first, then arm64 (iOS 16.5 of the iPhone X: the Galaxy A56's
/// image, docs/a56-gpu.md).
pub const MAIN_NAMES: [&str; 3] = [MAIN_NAME, "dyld_shared_cache_arm64", "dyld_shared_cache_arm64e_x1"];

/// The main file's name in `dir`: the first of MAIN_NAMES that is there (MAIN_NAME when none is).
pub fn main_name(dir: &Path) -> &'static str {
    MAIN_NAMES.iter().copied().find(|n| dir.join(n).is_file()).unwrap_or(MAIN_NAME)
}

/// dsc.py's `is_call`: bl, blr, or an authenticated blr (blraaz, blrabz, blraa, blrab).
#[inline]
pub fn is_call(word: u32) -> bool {
    (word & 0xfc00_0000) == 0x9400_0000 || (word & 0xffff_fc1f) == 0xd63f_0000 || (word & 0xfeff_f800) == 0xd63f_0800
}

#[inline]
pub fn u32_at(data: &[u8], off: usize) -> Option<u32> {
    oneios_common::bytes::u32_le(data, off)
}

#[inline]
pub fn u64_at(data: &[u8], off: usize) -> Option<u64> {
    oneios_common::bytes::u64_le(data, off)
}

/// The bytes from `off` to the next NUL (to the end of the data when there is none).
#[inline]
pub fn cstr_at(data: &[u8], off: usize) -> &[u8] {
    oneios_common::bytes::cstr_at(data, off)
}

/// The UUID of a cache: 16 bytes at 0x58 of the main file's header. Reads only the header.
pub fn read_uuid(dir: &Path) -> Result<[u8; 16]> {
    use std::io::Read;
    let path = dir.join(main_name(dir));
    let mut head = [0u8; 0x68];
    let mut file = std::fs::File::open(&path).with_context(|| format!("{}", path.display()))?;
    file.read_exact(&mut head).with_context(|| format!("{}: the header", path.display()))?;
    if &head[..7] != b"dyld_v1" {
        bail!("{}: not a dyld shared cache", path.display());
    }
    let mut uuid = [0u8; 16];
    uuid.copy_from_slice(&head[0x58..0x68]);
    Ok(uuid)
}

/// One mapping of a cache file, as dsc.py keeps it: (vmaddr, size, file, file offset).
#[derive(Clone, Copy, Debug)]
pub struct Mapping {
    pub addr: u64,
    pub size: u64,
    pub file: usize,
    pub foff: u64,
    /// The mapping's protections (1 read, 2 write, 4 execute): the most it may get, and what it starts with.
    pub max_prot: u32,
    pub init_prot: u32,
}

/// One `__TEXT` segment of an image: `[start, end)` and the image's number. Sorted as dsc.py's tuples.
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord)]
pub struct TextRange {
    pub start: u64,
    pub end: u64,
    pub image: u32,
}

struct LocalSymbolsIndex {
    local_off: usize,
    nlist_off: usize,
    str_off: usize,
    /// `dylibOffset` -> `(start, count)` in the `.symbols` local nlist table.
    entries: HashMap<u64, (usize, usize)>,
}

fn index_local_symbols(sym: &[u8]) -> Option<LocalSymbolsIndex> {
    let local_off = usize::try_from(u64_at(sym, 0x48)?).ok()?;
    let field = |i: usize| u32_at(sym, local_off.checked_add(4 * i)?).map(|v| v as usize);
    let (nlist_off, str_off, ent_off, ent_count) = (field(0)?, field(2)?, field(4)?, field(5)?);
    let table_start = local_off.checked_add(ent_off)?;
    let table_end = table_start.checked_add(ent_count.checked_mul(16)?)?;
    if table_end > sym.len() {
        return None;
    }
    let mut entries = HashMap::with_capacity(ent_count);
    for i in 0..ent_count {
        let at = table_start + 16 * i;
        let dylib_off = u64_at(sym, at)?;
        let start = u32_at(sym, at + 8)? as usize;
        let count = u32_at(sym, at + 12)? as usize;
        entries.entry(dylib_off).or_insert((start, count));
    }
    Some(LocalSymbolsIndex { local_off, nlist_off, str_off, entries })
}

pub struct Cache {
    pub dir: PathBuf,
    /// MAIN_NAMES[0] or [1]: which the folder has.
    pub main_name: &'static str,
    /// File 0 is the main file; the subcaches follow in the header's order.
    pub files: Vec<Map>,
    pub file_names: Vec<String>,
    pub uuid: [u8; 16],
    pub base: u64,
    pub size: u64,
    pub max_slide: u64,
    /// Sorted by address (a stable sort, as dsc.py's).
    pub maps: Vec<Mapping>,
    /// (address, path) of every image.
    pub images: Vec<(u64, String)>,
    symbols_file: Option<Map>,
    local_symbols: Option<LocalSymbolsIndex>,
    /// The subcache files the header names that are not in the folder (a partial copy: `apfs-copy` of only the
    /// files a question needs, tools/oneios-tool/README.md "sym"). Empty for a whole cache.
    pub missing: Vec<String>,
}

/// The subcache file names the main file's header lists, in its order (the main file not included).
fn subcache_names(main: &[u8], main_name: &str, what: &Path) -> Result<Vec<String>> {
    let bad = || anyhow!("{}: the header is cut", what.display());
    let sub_off = u32_at(main, 0x188).ok_or_else(bad)? as usize;
    let sub_count = u32_at(main, 0x18C).ok_or_else(bad)? as usize;
    let mut names = Vec::with_capacity(sub_count);
    for i in 0..sub_count {
        let entry = main.get(sub_off + 56 * i..sub_off + 56 * (i + 1)).ok_or_else(bad)?;
        names.push(format!("{main_name}{}", String::from_utf8_lossy(cstr_at(&entry[24..], 0))));
    }
    Ok(names)
}

/// The index folder's name: the cache's UUID in hex; for a partial copy, `<uuid>.partial-<8 hex digits>` (FNV-1a of
/// the missing files' names), so that an index of a partial copy is never taken for the whole cache's, nor for a
/// copy with other files.
fn index_name_of(uuid: &[u8; 16], missing: &[String]) -> String {
    let name = oneios_common::hex(uuid);
    if missing.is_empty() {
        return name;
    }
    let mut h: u32 = 0x811c_9dc5;
    for b in missing.iter().flat_map(|m| m.bytes().chain([0])) {
        h = (h ^ b as u32).wrapping_mul(0x0100_0193);
    }
    format!("{name}.partial-{h:08x}")
}

/// The index folder's name of the cache in `dir`, read from the main file's header and the folder's files only:
/// the UUID in hex, or `<uuid>.partial-XXXXXXXX` when subcache files are missing ([`Cache::missing`]).
pub fn index_name(dir: &Path) -> Result<String> {
    let uuid = read_uuid(dir)?;
    let main_name = main_name(dir);
    let path = dir.join(main_name);
    let main = Map::open(&path)?;
    let missing: Vec<String> =
        subcache_names(&main, main_name, &path)?.into_iter().filter(|n| !dir.join(n).exists()).collect();
    Ok(index_name_of(&uuid, &missing))
}

impl Cache {
    pub fn open(dir: &Path) -> Result<Cache> {
        let main_name = main_name(dir);
        let main_path = dir.join(main_name);
        let main = Map::open(&main_path)?;
        let bad = || anyhow!("{}: the header is cut", main_path.display());
        if main.get(..7) != Some(b"dyld_v1".as_slice()) {
            bail!("{}: not a dyld shared cache", main_path.display());
        }
        let mut uuid = [0u8; 16];
        uuid.copy_from_slice(main.get(0x58..0x68).ok_or_else(bad)?);
        let base = u64_at(&main, 0xE0).ok_or_else(bad)?;
        let size = u64_at(&main, 0xE8).ok_or_else(bad)?;
        let max_slide = u64_at(&main, 0xF0).ok_or_else(bad)?;
        let img_off = u32_at(&main, 0x1C0).ok_or_else(bad)? as usize;
        let img_count = u32_at(&main, 0x1C4).ok_or_else(bad)? as usize;

        let mut names = vec![main_name.to_string()];
        names.extend(subcache_names(&main, main_name, &main_path)?);
        let mut images = Vec::with_capacity(img_count);
        for i in 0..img_count {
            let at = img_off + 32 * i;
            let addr = u64_at(&main, at).ok_or_else(bad)?;
            let path_off = u32_at(&main, at + 24).ok_or_else(bad)? as usize;
            images.push((addr, String::from_utf8_lossy(cstr_at(&main, path_off)).into_owned()));
        }
        let mut files = vec![main];
        let mut missing = Vec::new();
        for name in &names[1..] {
            let path = dir.join(name);
            if path.exists() {
                files.push(Map::open(path)?);
            } else {
                // A partial copy (only the subcaches a question needs): no mappings, its images are left out.
                missing.push(name.clone());
                files.push(Map::empty());
            }
        }
        let mut maps = Vec::new();
        for (index, file) in files.iter().enumerate() {
            if missing.contains(&names[index]) {
                continue;
            }
            let cut = || anyhow!("{}: the mappings are cut", names[index]);
            let off = u32_at(file, 0x10).ok_or_else(cut)? as usize;
            let count = u32_at(file, 0x14).ok_or_else(cut)? as usize;
            for i in 0..count {
                let at = off + 32 * i;
                maps.push(Mapping {
                    addr: u64_at(file, at).ok_or_else(cut)?,
                    size: u64_at(file, at + 8).ok_or_else(cut)?,
                    file: index,
                    foff: u64_at(file, at + 16).ok_or_else(cut)?,
                    max_prot: u32_at(file, at + 24).ok_or_else(cut)?,
                    init_prot: u32_at(file, at + 28).ok_or_else(cut)?,
                });
            }
        }
        maps.sort_by_key(|m| m.addr);
        let symbols_path = dir.join(format!("{main_name}.symbols"));
        let symbols_file = if symbols_path.exists() { Some(Map::open(&symbols_path)?) } else { None };
        let local_symbols = symbols_file.as_deref().and_then(index_local_symbols);
        Ok(Cache {
            dir: dir.to_path_buf(),
            main_name,
            files,
            file_names: names,
            uuid,
            base,
            size,
            max_slide,
            maps,
            images,
            symbols_file,
            local_symbols,
            missing,
        })
    }

    /// The name of this cache's index folder ([`index_name`]).
    pub fn index_name(&self) -> String {
        index_name_of(&self.uuid, &self.missing)
    }

    /// dsc.py's `where`: the last mapping that starts at or below `va`, when `va` is inside it.
    pub fn where_(&self, va: u64) -> Option<(usize, u64)> {
        let i = self.maps.partition_point(|m| m.addr <= va);
        let m = self.maps.get(i.checked_sub(1)?)?;
        if va - m.addr < m.size {
            Some((m.file, m.foff.checked_add(va - m.addr)?))
        } else {
            None
        }
    }

    /// dsc.py's `read`: up to `n` bytes of the file that maps `va` (shorter at the file's end, like a Python slice).
    pub fn read(&self, va: u64, n: usize) -> Option<&[u8]> {
        let (file, off) = self.where_(va)?;
        let data: &[u8] = &self.files[file];
        let start = usize::try_from(off).ok()?.min(data.len());
        let end = start.saturating_add(n).min(data.len());
        Some(&data[start..end])
    }

    /// The 32-bit word at `va`: None when nothing maps it (or the file ends inside the word).
    pub fn word(&self, va: u64) -> Option<u32> {
        u32_at(self.read(va, 4)?, 0)
    }

    /// The address ranges `where_` answers for, each with its file and file offset: mapping i holds
    /// `[addr, min(addr + size, the next mapping's addr))`.
    pub fn effective_maps(&self) -> Vec<Mapping> {
        let mut out = Vec::new();
        for (i, m) in self.maps.iter().enumerate() {
            let mut end = m.addr.saturating_add(m.size);
            if let Some(next) = self.maps.get(i + 1) {
                end = end.min(next.addr);
            }
            if end > m.addr {
                out.push(Mapping { size: end - m.addr, ..*m });
            }
        }
        out
    }

    /// The load commands of the image at `addr`: (cmd, the command's bytes).
    pub fn commands(&self, addr: u64) -> Result<Vec<(u32, &[u8])>> {
        let cut = || anyhow!("the Mach-O header at {addr:#x} is not in the cache");
        let head = self.read(addr, 32).ok_or_else(cut)?;
        let ncmds = u32_at(head, 16).ok_or_else(cut)?;
        let mut at = addr + 32;
        let mut out = Vec::new();
        for _ in 0..ncmds {
            let cut = || anyhow!("a load command of the image at {addr:#x} is cut");
            let head = self.read(at, 8).ok_or_else(cut)?;
            let cmd = u32_at(head, 0).ok_or_else(cut)?;
            let size = u32_at(head, 4).ok_or_else(cut)?;
            if size < 8 {
                bail!("a load command of the image at {addr:#x} has size {size}");
            }
            out.push((cmd, self.read(at, size as usize).ok_or_else(cut)?));
            at += size as u64;
        }
        Ok(out)
    }

    /// The `__TEXT` segments of every image, sorted as dsc.py's `text_ranges` (it never reads the pickle here).
    pub fn text_ranges(&self) -> Result<Vec<TextRange>> {
        use rayon::prelude::*;
        let per_image: Vec<Result<Vec<TextRange>>> = (0..self.images.len())
            .into_par_iter()
            .map(|index| {
                let mut out = Vec::new();
                if !self.missing.is_empty() && self.read(self.images[index].0, 32).is_none_or(|h| h.len() < 32) {
                    return Ok(out); // a partial copy: this image's header is in a subcache that is not here
                }
                for (cmd, data) in self.commands(self.images[index].0)? {
                    if cmd == 0x19 && data.len() >= 40 && cstr_at(&data[8..24], 0) == b"__TEXT" {
                        let vmaddr = u64_at(data, 24).unwrap_or(0);
                        let vmsize = u64_at(data, 32).unwrap_or(0);
                        out.push(TextRange { start: vmaddr, end: vmaddr.wrapping_add(vmsize), image: index as u32 });
                    }
                }
                Ok(out)
            })
            .collect();
        let mut out = Vec::new();
        for (index, ranges) in per_image.into_iter().enumerate() {
            out.extend(ranges.with_context(|| format!("image {} ({})", index, self.images[index].1))?);
        }
        out.sort();
        Ok(out)
    }

    /// dsc.py's `symbols` before the sort: (value, the name's bytes) from the image's own symbol table (defined
    /// symbols in a section) and from the cache's local symbols (the `.symbols` file).
    pub fn raw_symbols(&self, index: usize) -> Result<Vec<(u64, &[u8])>> {
        let addr = self.images[index].0;
        let mut out = Vec::new();
        let mut linkedit: Option<usize> = None;
        for (cmd, data) in self.commands(addr)? {
            if cmd == 0x19 && data.len() >= 56 && cstr_at(&data[8..24], 0) == b"__LINKEDIT" {
                linkedit = self.where_(u64_at(data, 24).unwrap_or(0)).map(|w| w.0);
            }
            if cmd == 0x2 && data.len() >= 24 {
                let Some(file) = linkedit else { continue };
                let m: &[u8] = &self.files[file];
                let symoff = u32_at(data, 8).unwrap_or(0) as usize;
                let nsyms = u32_at(data, 12).unwrap_or(0) as usize;
                let stroff = u32_at(data, 16).unwrap_or(0) as usize;
                for i in 0..nsyms {
                    let at = symoff + 16 * i;
                    let Some(entry) = m.get(at..at + 16) else {
                        bail!("{}: the symbol table of image {index} runs past the file", self.file_names[file]);
                    };
                    let strx = u32_at(entry, 0).unwrap_or(0) as usize;
                    let kind = entry[4];
                    let value = u64_at(entry, 8).unwrap_or(0);
                    if value != 0 && (kind & 0x0e) == 0x0e {
                        out.push((value, cstr_at(m, stroff + strx)));
                    }
                }
            }
        }
        let sym: &[u8] = self
            .symbols_file
            .as_ref()
            .ok_or_else(|| anyhow!("{}: no {}.symbols file", self.dir.display(), self.main_name))?;
        let cut = || anyhow!("{}.symbols: the local symbols are cut", self.main_name);
        let local = self.local_symbols.as_ref().ok_or_else(cut)?;
        let wanted = addr.wrapping_sub(self.base);
        if let Some(&(start, count)) = local.entries.get(&wanted) {
            out.reserve(count);
            for k in start..start + count {
                let entry = local.local_off + local.nlist_off + 16 * k;
                let strx = u32_at(sym, entry).ok_or_else(cut)? as usize;
                let value = u64_at(sym, entry + 8).ok_or_else(cut)?;
                if value != 0 {
                    out.push((value, cstr_at(sym, local.local_off + local.str_off + strx)));
                }
            }
        }
        Ok(out)
    }

    /// dsc.py's `symbols`: (value, name) sorted by value, then by the name's text.
    pub fn symbols(&self, index: usize) -> Result<Vec<(u64, Cow<'_, str>)>> {
        let mut out: Vec<(u64, Cow<str>)> =
            self.raw_symbols(index)?.into_iter().map(|(v, n)| (v, String::from_utf8_lossy(n))).collect();
        out.sort();
        Ok(out)
    }
}

/// The target of a `b` or `bl` at `va`: (target, true for bl), None for any other instruction.
pub fn branch_target(word: u32, va: u64) -> Option<(u64, bool)> {
    let link = match word & 0xfc00_0000 {
        0x9400_0000 => true,
        0x1400_0000 => false,
        _ => return None,
    };
    let imm = ((word & 0x03ff_ffff) << 6) as i32 >> 6; // sign-extended imm26
    Some((va.wrapping_add_signed(i64::from(imm) * 4), link))
}

impl Cache {
    /// Every `b` and `bl` in an image's `__TEXT` whose target is one of `targets` (unslid): (site, target, bl?),
    /// sorted by site. `sym callers`.
    pub fn callers(&self, targets: &[u64]) -> Result<Vec<(u64, u64, bool)>> {
        use rayon::prelude::*;
        let want: std::collections::HashSet<u64> = targets.iter().copied().collect();
        let ranges = self.text_ranges()?;
        let mut out: Vec<(u64, u64, bool)> = ranges
            .par_iter()
            .flat_map_iter(|r| {
                let mut found = Vec::new();
                let mut va = r.start & !3;
                while va < r.end {
                    // Read the range one mapping piece at a time (a range never needs more than its file holds).
                    let Some(bytes) = self.read(va, (r.end - va).min(1 << 20) as usize) else { break };
                    if bytes.len() < 4 {
                        break;
                    }
                    for (k, w) in bytes.chunks_exact(4).enumerate() {
                        let site = va + 4 * k as u64;
                        let word = u32::from_le_bytes([w[0], w[1], w[2], w[3]]);
                        if let Some((t, link)) = branch_target(word, site) {
                            if want.contains(&t) {
                                found.push((site, t, link));
                            }
                        }
                    }
                    va += (bytes.len() & !3) as u64;
                }
                found
            })
            .collect();
        out.sort();
        out.dedup();
        Ok(out)
    }
}

/// A `movz` or `movn` (`mov wN|xN, #imm` is one of them): (register, 64-bit?, the value the register gets; a 32-bit
/// register's zero-extended). `movk` and `orr #bitmask` are not decoded.
pub fn mov_imm(word: u32) -> Option<(u32, bool, u64)> {
    if word & 0x1f80_0000 != 0x1280_0000 {
        return None; // bits 28..23 are not 100101 (move wide)
    }
    let wide = word >> 31 == 1;
    let hw = (word >> 21) & 3;
    if !wide && hw > 1 {
        return None;
    }
    let imm = u64::from((word >> 5) & 0xffff) << (16 * hw);
    let value = match (word >> 29) & 3 {
        2 => imm,                      // movz
        0 if wide => !imm,             // movn, 64-bit
        0 => u64::from(!(imm as u32)), // movn, 32-bit
        _ => return None,              // movk, or unallocated
    };
    Some((word & 31, wide, value))
}

/// `movk` (keeps the other halves): (register, 64-bit?, shift, 16-bit immediate).
pub fn movk(word: u32) -> Option<(u32, bool, u32, u64)> {
    if word & 0x7f80_0000 != 0x7280_0000 {
        return None; // opc 11, bits 28..23 100101
    }
    let wide = word >> 31 == 1;
    let hw = (word >> 21) & 3;
    if !wide && hw > 1 {
        return None;
    }
    Some((word & 31, wide, 16 * hw, u64::from((word >> 5) & 0xffff)))
}

/// How far after a `movz`/`movn` its `movk`s are followed (compilers put them next to it or a few words on).
const MOVK_WINDOW: usize = 6;

impl Cache {
    /// Every `movz`/`movn` in an image's `__TEXT` that puts one of `values` in a register, alone or with the `movk`s
    /// to the same register in the MOVK_WINDOW words after it (a FourCC, a 32-bit error code), reported at the
    /// `movz`/`movn` (a 32-bit register matches a value's low 32 bits): (site, register, 64-bit?, value), sorted by site. `only` keeps the images whose index
    /// it holds (all when None). `sym imm`: an assert's line number, an error code, a property's tag.
    pub fn imms(
        &self,
        values: &[u64],
        only: Option<&std::collections::HashSet<u32>>,
    ) -> Result<Vec<(u64, u32, bool, u64)>> {
        use rayon::prelude::*;
        let want: std::collections::HashSet<u64> = values.iter().copied().collect();
        let want32: std::collections::HashSet<u64> = values.iter().map(|&v| v & 0xffff_ffff).collect();
        let ranges: Vec<TextRange> =
            self.text_ranges()?.into_iter().filter(|r| only.is_none_or(|o| o.contains(&r.image))).collect();
        let mut out: Vec<(u64, u32, bool, u64)> = ranges
            .par_iter()
            .flat_map_iter(|r| {
                let mut found = Vec::new();
                let mut va = r.start & !3;
                while va < r.end {
                    let Some(bytes) = self.read(va, (r.end - va).min(1 << 20) as usize) else { break };
                    if bytes.len() < 4 {
                        break;
                    }
                    let words: Vec<u32> =
                        bytes.chunks_exact(4).map(|w| u32::from_le_bytes([w[0], w[1], w[2], w[3]])).collect();
                    let last = va + 4 * words.len() as u64 >= r.end;
                    // the next read starts MOVK_WINDOW words back, so a movz at a chunk's end still sees its movks
                    let scan = if last { words.len() } else { words.len().saturating_sub(MOVK_WINDOW) };
                    let hit = |wide: bool, v: u64| if wide { want.contains(&v) } else { want32.contains(&v) };
                    for k in 0..scan {
                        let Some((reg, wide, mut value)) = mov_imm(words[k]) else { continue };
                        if hit(wide, value) {
                            found.push((va + 4 * k as u64, reg, wide, value));
                        }
                        for &w in words.iter().skip(k + 1).take(MOVK_WINDOW) {
                            let Some((r2, w2, shift, imm)) = movk(w) else { continue };
                            if r2 != reg || w2 != wide {
                                continue;
                            }
                            value = (value & !(0xffff << shift)) | imm << shift;
                            if hit(wide, value) {
                                found.push((va + 4 * k as u64, reg, wide, value));
                            }
                        }
                    }
                    if last || scan == 0 {
                        break;
                    }
                    va += 4 * scan as u64;
                }
                found
            })
            .collect();
        out.sort();
        out.dedup();
        Ok(out)
    }
}

/// adrp at `va`: (its register, the page it forms).
pub fn adrp_page(word: u32, va: u64) -> Option<(u32, u64)> {
    if word & 0x9f00_0000 != 0x9000_0000 {
        return None;
    }
    let lo = u64::from((word >> 29) & 3);
    let hi = u64::from((word >> 5) & 0x7_ffff);
    let imm = (((hi << 2 | lo) << 43) as i64) >> 43; // sign-extended 21 bits
    Some((word & 31, (va & !0xfff).wrapping_add_signed(imm << 12)))
}

/// What an instruction after an adrp makes of its page: an `add Xd, Xn, #imm` (64-bit, either shift) or a load or
/// store of a general register with an unsigned immediate (ldr, str, ldrb, ldrh, ...: the offset scaled by the size).
/// (the base register Xn, the address).
pub fn page_use(word: u32, page: u64) -> Option<(u32, u64)> {
    let rn = (word >> 5) & 31;
    let imm12 = u64::from((word >> 10) & 0xfff);
    if word & 0xff80_0000 == 0x9100_0000 {
        let shift = if word & (1 << 22) != 0 { 12 } else { 0 };
        return Some((rn, page.wrapping_add(imm12 << shift)));
    }
    if word & 0x3f00_0000 == 0x3900_0000 {
        return Some((rn, page.wrapping_add(imm12 << (word >> 30))));
    }
    None
}

/// How far after an adrp `refs` and `dis` look for the instruction that uses its page.
pub const PAGE_USE_WINDOW: usize = 8;

impl Cache {
    /// Every adrp + add/ldr/str pair in an image's `__TEXT` that forms one of `targets` (unslid): (the adrp, the
    /// instruction that uses its page, the target), sorted. The use is looked for in the next PAGE_USE_WINDOW
    /// instructions (the compilers keep the pair close). `sym refs`.
    pub fn refs(&self, targets: &[u64]) -> Result<Vec<(u64, u64, u64)>> {
        use rayon::prelude::*;
        let want: std::collections::HashSet<u64> = targets.iter().copied().collect();
        let pages: std::collections::HashSet<u64> = targets.iter().map(|t| t & !0xfff).collect();
        let ranges = self.text_ranges()?;
        let mut out: Vec<(u64, u64, u64)> = ranges
            .par_iter()
            .flat_map_iter(|r| {
                let mut found = Vec::new();
                let start = r.start & !3;
                let Some(bytes) = self.read(start, (r.end - start) as usize) else { return found };
                let words: Vec<u32> =
                    bytes.chunks_exact(4).map(|w| u32::from_le_bytes([w[0], w[1], w[2], w[3]])).collect();
                for (k, &w) in words.iter().enumerate() {
                    let site = start + 4 * k as u64;
                    let Some((rd, page)) = adrp_page(w, site) else { continue };
                    if !pages.contains(&page) {
                        continue;
                    }
                    for (j, &u) in words.iter().enumerate().skip(k + 1).take(PAGE_USE_WINDOW) {
                        if let Some((rn, addr)) = page_use(u, page) {
                            if rn == rd && want.contains(&addr) {
                                found.push((site, start + 4 * j as u64, addr));
                            }
                        }
                    }
                }
                found
            })
            .collect();
        out.sort();
        out.dedup();
        Ok(out)
    }

    /// Every address of the cache where `text` stands as a whole C string (a NUL, or a mapping's start, before it, a
    /// NUL after it). `sym cstr`. Sorted.
    pub fn cstr(&self, text: &[u8]) -> Vec<u64> {
        use rayon::prelude::*;
        let mut needle = text.to_vec();
        needle.push(0);
        let n = needle.len();
        const CHUNK: usize = 64 << 20;
        let mut out: Vec<u64> = self
            .effective_maps()
            .par_iter()
            .flat_map_iter(|m| {
                let data: &[u8] = &self.files[m.file];
                let start = (m.foff as usize).min(data.len());
                let end = start.saturating_add(m.size as usize).min(data.len());
                let piece = &data[start..end];
                let mut found = Vec::new();
                let mut at = 0;
                while at < piece.len() {
                    let stop = (at + CHUNK + n).min(piece.len());
                    for (k, w) in piece[at..stop].windows(n).enumerate() {
                        let i = at + k;
                        if i >= at + CHUNK {
                            break;
                        }
                        if w[0] == needle[0] && w == needle.as_slice() && (i == 0 || piece[i - 1] == 0) {
                            found.push(m.addr + i as u64);
                        }
                    }
                    at += CHUNK;
                }
                found
            })
            .collect();
        out.sort();
        out.dedup();
        out
    }

    /// The C string at `va` when it is one: printable ASCII up to a NUL, 1 to 120 bytes.
    pub fn string_at(&self, va: u64) -> Option<String> {
        let bytes = self.read(va, 121)?;
        let len = bytes.iter().position(|&b| b == 0)?;
        let s = &bytes[..len];
        (len > 0 && s.iter().all(|&b| (0x20..0x7f).contains(&b))).then(|| String::from_utf8_lossy(s).into_owned())
    }

    /// Every `objc_msgSend$SELECTOR` stub of the cache's executable mappings whose selector text is at one of
    /// `selectors` (the stub region past the images too, which `callers` and `refs` do not scan): (stub, selector),
    /// sorted. `sym stub`; give a stub to `sym callers` for every send of that selector.
    pub fn objc_stubs(&self, selectors: &[u64]) -> Vec<(u64, u64)> {
        use rayon::prelude::*;
        let want: std::collections::HashSet<u64> = selectors.iter().copied().collect();
        let chunks: Vec<(u64, u64)> = self
            .effective_maps()
            .into_iter()
            .filter(|m| m.init_prot & 4 != 0 || m.max_prot & 4 != 0)
            .flat_map(|m| {
                let end = m.addr + m.size;
                (0..m.size.div_ceil(1 << 20)).map(move |k| (m.addr + (k << 20), (m.addr + ((k + 1) << 20)).min(end)))
            })
            .collect();
        let mut out: Vec<(u64, u64)> = chunks
            .par_iter()
            .flat_map_iter(|&(start, end)| {
                let mut found = Vec::new();
                // Two words past the chunk so a stub that starts at its end is read whole.
                let bytes =
                    self.read(start, (end - start + 8) as usize).or_else(|| self.read(start, (end - start) as usize));
                if let Some(bytes) = bytes {
                    let n = bytes.len() / 4;
                    let word = |i: usize| {
                        u32::from_le_bytes([bytes[4 * i], bytes[4 * i + 1], bytes[4 * i + 2], bytes[4 * i + 3]])
                    };
                    for i in 0..n.saturating_sub(2) {
                        let va = start + 4 * i as u64;
                        if va >= end {
                            break;
                        }
                        let w0 = word(i);
                        if w0 & 0x9f00_001f != 0x9000_0001 {
                            continue; // not adrp x1
                        }
                        let Some((_, page)) = adrp_page(w0, va) else { continue };
                        let w1 = word(i + 1);
                        if w1 & 0xff80_03ff != 0x9100_0021 {
                            continue; // not add x1, x1, #imm (the ldr form names a selector reference: objc_stub_selector)
                        }
                        let Some((_, sel)) = page_use(w1, page) else { continue };
                        if want.contains(&sel) && branch_target(word(i + 2), va + 8).is_some_and(|(_, link)| !link) {
                            found.push((va, sel));
                        }
                    }
                }
                found
            })
            .collect();
        out.sort();
        out.dedup();
        out
    }

    /// The selector of an `objc_msgSend$SELECTOR` stub at `va` (iOS 27 keeps them outside every image's __TEXT, so
    /// the index has no name there): `adrp x1` + `add x1` (the selector's text) or `ldr x1` (its selector
    /// reference), then a `b` or `br`. None for anything else.
    pub fn objc_stub_selector(&self, va: u64) -> Option<String> {
        let (w0, w1, w2) = (self.word(va)?, self.word(va + 4)?, self.word(va + 8)?);
        let (1, page) = adrp_page(w0, va)? else { return None };
        let at = match page_use(w1, page)? {
            (1, at) if w1 & 0xff00_0000 == 0x9100_0000 && w1 & 31 == 1 => at, // add x1, x1, #off
            (1, at) if w1 & 0xffc0_0000 == 0xf940_0000 && w1 & 31 == 1 => {
                pointer_target(self.read(at, 8).and_then(|b| u64_at(b, 0))?) // ldr x1, [x1, #off]
            }
            _ => return None,
        };
        let jumps = branch_target(w2, va + 8).is_some_and(|(_, link)| !link) || w2 & 0xffff_fc1f == 0xd61f_0000;
        jumps.then_some(())?;
        self.string_at(at).map(|sel| format!("objc_msgSend${sel}"))
    }
}

/// The address a pointer word of the cache holds: its low 36 bits (the rest are a chained fixup's or PAC's bits).
pub fn pointer_target(word: u64) -> u64 {
    word & 0x0000_000f_ffff_ffff
}

/// The address a pointer word holds in an arm64e cache whose pointers are offsets from the cache's base
/// (DYLD_CHAINED_PTR_ARM64E_SHARED_CACHE, iOS 27's: 34 bits of runtime offset; the rest are PAC's and the chain's).
/// None when the offset is past the cache.
pub fn pointer_offset_target(word: u64, base: u64, size: u64) -> Option<u64> {
    let offset = word & 0x0000_0003_ffff_ffff;
    (offset < size).then(|| base + offset)
}

impl Cache {
    /// Every 8-byte aligned word of the cache's mappings that points at one of `targets` (pointer_target, or
    /// pointer_offset_target: a word may hold either form): (where, target), sorted. `sym ptrs`: a
    /// selector's references (__objc_selrefs), a class's, a string's.
    pub fn ptrs(&self, targets: &[u64]) -> Vec<(u64, u64)> {
        use rayon::prelude::*;
        let want: std::collections::HashSet<u64> = targets.iter().copied().collect();
        let mut out: Vec<(u64, u64)> = self
            .effective_maps()
            .par_iter()
            .flat_map_iter(|m| {
                let data: &[u8] = &self.files[m.file];
                let start = (m.foff as usize).min(data.len());
                let end = start.saturating_add(m.size as usize).min(data.len());
                let skip = (8 - (m.addr % 8) as usize) % 8;
                let piece = &data[(start + skip).min(end)..end];
                piece
                    .chunks_exact(8)
                    .enumerate()
                    .filter_map(|(k, w)| {
                        let word = u64::from_le_bytes(w.try_into().unwrap());
                        let t = pointer_target(word);
                        let t = if want.contains(&t) {
                            Some(t)
                        } else {
                            pointer_offset_target(word, self.base, self.size).filter(|o| want.contains(o))
                        };
                        t.map(|t| (m.addr + skip as u64 + 8 * k as u64, t))
                    })
                    .collect::<Vec<_>>()
            })
            .collect();
        out.sort();
        out.dedup();
        out
    }
}
