//! Load Apple's x86-64 Mach-O images into the SAP guest: fat slice selection,
//! segments, symbol table, export trie, dyld rebase/bind opcodes, then
//! relocation against a resolver and loading into the emulated memory.
//!
//! Port of ipatool v2.7.0 `internal/sap/machimage` (MIT), which uses
//! `github.com/blacktop/go-macho`. Written by hand for OneiOS so the crate
//! needs no extra Mach-O dependency and cross-compiles cleanly to iOS.


use anyhow::{bail, Context};

pub const PAGE_SIZE: u64 = 0x1000;
const MAX_IMAGE_SPAN: u64 = 1 << 30;
const POINTER_SIZE: u64 = 8;

// Mach-O constants (little-endian 64-bit).
const MH_MAGIC_64: u32 = 0xfeedfacf;
const FAT_MAGIC: u32 = 0xcafebabe;
const CPU_TYPE_X86_64: u32 = 0x0100_0007;
const LC_SEGMENT_64: u32 = 0x19;
const LC_SYMTAB: u32 = 0x2;
const LC_DYLD_INFO: u32 = 0x22;
const LC_DYLD_INFO_ONLY: u32 = 0x8000_0022;
const N_EXT: u8 = 0x01;
#[cfg(test)]
const N_SECT: u8 = 0x0e;

// Rebase opcodes.
const REBASE_OPCODE_MASK: u8 = 0xF0;
const REBASE_OPCODE_DONE: u8 = 0x00;
const REBASE_OPCODE_SET_TYPE_IMM: u8 = 0x10;
const REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB: u8 = 0x20;
const REBASE_OPCODE_ADD_ADDR_ULEB: u8 = 0x30;
const REBASE_OPCODE_ADD_ADDR_IMM_SCALED: u8 = 0x40;
const REBASE_OPCODE_DO_REBASE_IMM_TIMES: u8 = 0x50;
const REBASE_OPCODE_DO_REBASE_ULEB_TIMES: u8 = 0x60;
const REBASE_OPCODE_DO_REBASE_ADD_ADDR_ULEB: u8 = 0x70;
const REBASE_OPCODE_DO_REBASE_ULEB_TIMES_SKIPPING_ULEB: u8 = 0x80;
const REBASE_TYPE_POINTER: u8 = 1;

// Bind opcodes.
const BIND_OPCODE_MASK: u8 = 0xF0;
const BIND_OPCODE_DONE: u8 = 0x00;
const BIND_OPCODE_SET_DYLIB_ORDINAL_IMM: u8 = 0x10;
const BIND_OPCODE_SET_DYLIB_ORDINAL_ULEB: u8 = 0x20;
const BIND_OPCODE_SET_DYLIB_SPECIAL_IMM: u8 = 0x30;
const BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM: u8 = 0x40;
const BIND_OPCODE_SET_TYPE_IMM: u8 = 0x50;
const BIND_OPCODE_SET_ADDEND_SLEB: u8 = 0x60;
const BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB: u8 = 0x70;
const BIND_OPCODE_ADD_ADDR_ULEB: u8 = 0x80;
const BIND_OPCODE_DO_BIND: u8 = 0x90;
const BIND_OPCODE_DO_BIND_ADD_ADDR_ULEB: u8 = 0xA0;
const BIND_OPCODE_DO_BIND_ADD_ADDR_IMM_SCALED: u8 = 0xB0;
const BIND_OPCODE_DO_BIND_ULEB_TIMES_SKIPPING_ULEB: u8 = 0xC0;
const BIND_OPCODE_THREADED: u8 = 0xD0;
const BIND_TYPE_POINTER: u8 = 1;

/// The destination the loader writes into (the Unicorn engine).
pub trait Memory {
    fn mem_map(&mut self, address: u64, size: u64) -> crate::Result<()>;
    fn mem_write(&mut self, address: u64, data: &[u8]) -> crate::Result<()>;
}

#[derive(Clone)]
pub struct Segment {
    pub name: String,
    pub vmaddr: u64,
    pub vmsize: u64,
    pub fileoff: u64,
    pub filesize: u64,
}

pub struct Rebase {
    pub segment_idx: usize,
    pub offset: u64,
}

#[derive(Clone)]
pub struct Bind {
    pub segment_idx: usize,
    pub seg_offset: u64,
    pub name: String,
    pub addend: i64,
    pub bind_type: u8,
}

pub struct Image {
    name: String,
    data: Vec<u8>,
    base: u64,
    segments: Vec<Segment>,
    rebases: Vec<Rebase>,
    binds: Vec<Bind>,
    relocated: bool,
    loaded_base: u64,
}

fn u32(b: &[u8], at: usize) -> u32 {
    u32::from_le_bytes([b[at], b[at + 1], b[at + 2], b[at + 3]])
}
fn u64(b: &[u8], at: usize) -> u64 {
    u64::from_le_bytes([b[at], b[at + 1], b[at + 2], b[at + 3], b[at + 4], b[at + 5], b[at + 6], b[at + 7]])
}

fn checked_add(left: u64, right: u64) -> crate::Result<u64> {
    left.checked_add(right)
        .ok_or_else(|| anyhow::anyhow!("address overflow"))
}

impl Image {
    pub fn open(name: &str, input: &[u8]) -> crate::Result<Image> {
        let data = amd64_slice(input).context("select x86-64 slice")?;
        Self::from_slice(name, data)
    }

    /// Open from an owned buffer without copying when the input is already a thin x86-64 Mach-O.
    pub fn open_owned(name: &str, input: Vec<u8>) -> crate::Result<Image> {
        let data = amd64_slice_owned(input).context("select x86-64 slice")?;
        Self::from_slice(name, data)
    }

    fn from_slice(name: &str, data: Vec<u8>) -> crate::Result<Image> {
        if u32(&data, 0) != MH_MAGIC_64 {
            bail!("{name}: not a 64-bit little-endian Mach-O");
        }
        if u32(&data, 4) != CPU_TYPE_X86_64 {
            bail!("{name}: expected x86-64 Mach-O, found cpu type {:#x}", u32(&data, 4));
        }

        let ncmds = u32(&data, 16) as usize;
        let mut cursor = 32usize;
        let mut segments = Vec::new();
        let mut symtab: Option<(usize, usize, usize, usize)> = None; // symoff, nsyms, stroff, strsize
        let mut dyld_info: Option<(usize, usize, usize, usize, usize, usize, usize, usize, usize, usize)> = None;

        for _ in 0..ncmds {
            if cursor + 8 > data.len() {
                bail!("{name}: load command table overruns the file");
            }
            let cmd = u32(&data, cursor);
            let cmdsize = u32(&data, cursor + 4) as usize;
            if cmdsize < 8 || cursor + cmdsize > data.len() {
                bail!("{name}: bad load command size {cmdsize}");
            }
            match cmd {
                LC_SEGMENT_64 => {
                    if cmdsize < 72 {
                        bail!("{name}: short LC_SEGMENT_64");
                    }
                    let raw = &data[cursor..cursor + cmdsize];
                    let mut segname = [0u8; 16];
                    segname.copy_from_slice(&raw[8..24]);
                    let name = cstr(&segname).to_string();
                    segments.push(Segment {
                        name,
                        vmaddr: u64(raw, 24),
                        vmsize: u64(raw, 32),
                        fileoff: u64(raw, 40),
                        filesize: u64(raw, 48),
                    });
                }
                LC_SYMTAB => {
                    if cmdsize < 24 {
                        bail!("{name}: short LC_SYMTAB");
                    }
                    let raw = &data[cursor..cursor + cmdsize];
                    symtab = Some((u32(raw, 8) as usize, u32(raw, 12) as usize, u32(raw, 16) as usize, u32(raw, 20) as usize));
                }
                LC_DYLD_INFO | LC_DYLD_INFO_ONLY => {
                    if cmdsize < 48 {
                        bail!("{name}: short LC_DYLD_INFO");
                    }
                    let raw = &data[cursor..cursor + cmdsize];
                    dyld_info = Some((
                        u32(raw, 8) as usize, u32(raw, 12) as usize,
                        u32(raw, 16) as usize, u32(raw, 20) as usize,
                        u32(raw, 24) as usize, u32(raw, 28) as usize,
                        u32(raw, 32) as usize, u32(raw, 36) as usize,
                        u32(raw, 40) as usize, u32(raw, 44) as usize,
                    ));
                }
                _ => {}
            }
            cursor += cmdsize;
        }

        if segments.is_empty() {
            bail!("{name}: no segments");
        }
        for s in &segments {
            if s.filesize > s.vmsize {
                bail!("{name}: segment {} file data exceeds its memory size", s.name);
            }
            let end = checked_add(s.fileoff, s.filesize)?;
            if end > data.len() as u64 {
                bail!("{name}: segment {} data exceeds the file", s.name);
            }
        }
        let base = segments
            .iter()
            .find(|s| s.name == "__TEXT")
            .or_else(|| segments.first())
            .map(|s| s.vmaddr)
            .unwrap_or(0);

        let mut image = Image {
            name: name.to_string(),
            data,
            base,
            segments,
            rebases: Vec::new(),
            binds: Vec::new(),
            relocated: false,
            loaded_base: 0,
        };

        if let Some((rebase_off, rebase_size, bind_off, bind_size, weak_off, weak_size, lazy_off, lazy_size, _, _)) = dyld_info {
            image.rebases = decode_rebases(&image.data, rebase_off, rebase_size, &image.segments)
                .with_context(|| format!("rebase stream of {name}"))?;
            image.binds = decode_binds(&image.data, bind_off, bind_size, &image.segments, false)
                .with_context(|| format!("bind stream of {name}"))?;
            image.binds.extend(
                decode_binds(&image.data, weak_off, weak_size, &image.segments, false)
                    .with_context(|| format!("weak-bind stream of {name}"))?,
            );
            image.binds.extend(
                decode_binds(&image.data, lazy_off, lazy_size, &image.segments, true)
                    .with_context(|| format!("lazy-bind stream of {name}"))?,
            );
        }

        let _ = symtab;
        Ok(image)
    }

    /// The address of an exported symbol once loaded at `load_base`.
    pub fn export(&mut self, name: &str, load_base: u64) -> crate::Result<u64> {
        if let Some(value) = self.symtab_export(name)? {
            return self.to_loaded(value, load_base);
        }
        bail!("{}: symbol {name} not found", self.name)
    }

    #[cfg(feature = "debug")]
    pub fn binds_debug(&self) -> Vec<(String, u64, String, i64)> {
        self.binds
            .iter()
            .map(|b| (self.segments[b.segment_idx].name.clone(), b.seg_offset, b.name.clone(), b.addend))
            .collect()
    }

    fn symtab_export(&self, name: &str) -> crate::Result<Option<u64>> {
        // Find the symtab again from the data (kept simple: re-parse the header).
        let ncmds = u32(&self.data, 16) as usize;
        let mut cursor = 32usize;
        for _ in 0..ncmds {
            let cmd = u32(&self.data, cursor);
            let cmdsize = u32(&self.data, cursor + 4) as usize;
            if cmd == LC_SYMTAB && cmdsize >= 24 {
                let raw = &self.data[cursor..cursor + cmdsize];
                let symoff = u32(raw, 8) as usize;
                let nsyms = u32(raw, 12) as usize;
                let stroff = u32(raw, 16) as usize;
                let strsize = u32(raw, 20) as usize;
                for i in 0..nsyms {
                    let at = symoff + i * 16;
                    if at + 16 > self.data.len() {
                        break;
                    }
                    let n_strx = u32(&self.data, at) as usize;
                    let n_type = self.data[at + 4];
                    if n_type & N_EXT == 0 {
                        continue;
                    }
                    let sym_name = self.string_at(stroff, strsize, n_strx);
                    if sym_name == name {
                        return Ok(Some(u64(&self.data, at + 8)));
                    }
                }
                // Fall back to the export trie when the symtab lacks it.
                return self.trie_export(name);
            }
            cursor += cmdsize;
        }
        self.trie_export(name)
    }

    fn string_at(&self, stroff: usize, strsize: usize, n_strx: usize) -> String {
        if n_strx == 0 || n_strx >= strsize || stroff + n_strx >= self.data.len() {
            return String::new();
        }
        let bytes = &self.data[stroff + n_strx..];
        let end = bytes.iter().position(|&b| b == 0).unwrap_or(bytes.len());
        String::from_utf8_lossy(&bytes[..end]).into_owned()
    }

    fn trie_export(&self, name: &str) -> crate::Result<Option<u64>> {
        // Re-parse for the export trie offset/size.
        let ncmds = u32(&self.data, 16) as usize;
        let mut cursor = 32usize;
        for _ in 0..ncmds {
            let cmd = u32(&self.data, cursor);
            let cmdsize = u32(&self.data, cursor + 4) as usize;
            if (cmd == LC_DYLD_INFO || cmd == LC_DYLD_INFO_ONLY) && cmdsize >= 48 {
                let raw = &self.data[cursor..cursor + cmdsize];
                let export_off = u32(raw, 40) as usize;
                let export_size = u32(raw, 44) as usize;
                return Ok(trie_lookup(&self.data, export_off, export_size, name.as_bytes()));
            }
            cursor += cmdsize;
        }
        Ok(None)
    }

    fn to_loaded(&self, address: u64, load_base: u64) -> crate::Result<u64> {
        if address < self.base {
            bail!("symbol {address:#x} precedes image base {:#x} in {}", self.base, self.name);
        }
        checked_add(load_base, address - self.base)
    }

    /// Apply rebases and binds against `resolve`, mutating the in-memory copy.
    pub fn relocate(&mut self, load_base: u64, resolve: &mut dyn FnMut(&str) -> crate::Result<u64>) -> crate::Result<()> {
        if self.relocated {
            bail!("{} is already relocated", self.name);
        }
        // Collect the fixups first (borrowing self immutably), then apply them.
        let mut fixups: Vec<(usize, u64)> = Vec::with_capacity(self.rebases.len() + self.binds.len());
        for rebase in &self.rebases {
            let offset = self.segment_file_offset(rebase.segment_idx, rebase.offset, POINTER_SIZE)?;
            let value = u64(&self.data, offset);
            let address = checked_add(load_base, value.checked_sub(self.base).ok_or_else(|| {
                anyhow::anyhow!("{} rebase value {value:#x} below image base {:#x}", self.name, self.base)
            })?)?;
            fixups.push((offset, address));
        }
        for bind in &self.binds {
            if bind.bind_type != 0 && bind.bind_type != BIND_TYPE_POINTER {
                bail!("{} uses unsupported bind type {} for {}", self.name, bind.bind_type, bind.name);
            }
            let offset = self.segment_file_offset(bind.segment_idx, bind.seg_offset, POINTER_SIZE)?;
            let mut address = resolve(&bind.name)?;
            address = add_signed(address, bind.addend)?;
            fixups.push((offset, address));
        }
        for (offset, address) in fixups {
            self.put_pointer(offset, address)?;
        }
        self.relocated = true;
        self.loaded_base = load_base;
        Ok(())
    }

    /// Map the image's memory span and write its segments.
    pub fn load<M: Memory>(&mut self, memory: &mut M) -> crate::Result<()> {
        if !self.relocated {
            bail!("{} must be relocated before loading", self.name);
        }
        let mut span = 0u64;
        for s in &self.segments {
            if s.name == "__PAGEZERO" || s.vmsize == 0 {
                continue;
            }
            let end = checked_add(s.vmaddr - self.base, s.vmsize)?;
            if end > MAX_IMAGE_SPAN {
                bail!("{} is too large", self.name);
            }
            span = span.max(end);
        }
        span = crate::align(span, PAGE_SIZE);
        if span == 0 {
            bail!("{} has no loadable segments", self.name);
        }
        let end = checked_add(self.loaded_base, span)?;
        let _ = end;
        memory.mem_map(self.loaded_base, span).with_context(|| format!("map {}", self.name))?;
        for s in &self.segments {
            if s.name == "__PAGEZERO" || s.filesize == 0 {
                continue;
            }
            let end = checked_add(s.fileoff, s.filesize)?;
            if end > self.data.len() as u64 {
                bail!("{} segment {} data exceeds the file", self.name, s.name);
            }
            let address = checked_add(self.loaded_base, s.vmaddr - self.base)?;
            let data = &self.data[s.fileoff as usize..end as usize];
            memory.mem_write(address, data).with_context(|| format!("write {} segment {}", self.name, s.name))?;
        }
        Ok(())
    }

    fn segment_file_offset(&self, segment_idx: usize, offset: u64, size: u64) -> crate::Result<usize> {
        let s = self
            .segments
            .get(segment_idx)
            .ok_or_else(|| anyhow::anyhow!("fixup references unknown segment index {segment_idx} in {}", self.name))?;
        let seg_end = checked_add(offset, size)?;
        if seg_end > s.vmsize {
            bail!("fixup at {offset:#x} exceeds segment {} in {}", s.name, self.name);
        }
        if seg_end > s.filesize {
            bail!("fixup at {offset:#x} exceeds file data for segment {} in {}", s.name, self.name);
        }
        let result = checked_add(s.fileoff, offset)?;
        let end = checked_add(result, size)?;
        if end > self.data.len() as u64 {
            bail!("fixup at {result:#x} exceeds {}", self.name);
        }
        Ok(result as usize)
    }

    fn put_pointer(&mut self, offset: usize, value: u64) -> crate::Result<()> {
        let end = offset
            .checked_add(8)
            .ok_or_else(|| anyhow::anyhow!("fixup offset overflows in {}", self.name))?;
        if end > self.data.len() {
            bail!("fixup at {offset:#x} exceeds {}", self.name);
        }
        self.data[offset..end].copy_from_slice(&value.to_le_bytes());
        Ok(())
    }
}

fn amd64_slice_range(input: &[u8]) -> crate::Result<Option<(usize, usize)>> {
    if input.len() < 4 {
        bail!("input too short for a Mach-O");
    }
    let magic = u32::from_be_bytes([input[0], input[1], input[2], input[3]]);
    if magic != FAT_MAGIC {
        return Ok(None);
    }
    let nfat = u32::from_be_bytes([input[4], input[5], input[6], input[7]]) as usize;
    let mut cursor = 8usize;
    for _ in 0..nfat {
        if cursor + 20 > input.len() {
            bail!("fat header truncated");
        }
        // fat_arch: cputype(4) cpusubtype(4) offset(4) size(4) align(4), big-endian
        let cputype = u32::from_be_bytes([input[cursor], input[cursor + 1], input[cursor + 2], input[cursor + 3]]);
        let offset = u32::from_be_bytes([input[cursor + 8], input[cursor + 9], input[cursor + 10], input[cursor + 11]]) as u64;
        let size = u32::from_be_bytes([input[cursor + 12], input[cursor + 13], input[cursor + 14], input[cursor + 15]]) as u64;
        if cputype == CPU_TYPE_X86_64 {
            let end = checked_add(offset, size)?;
            if end > input.len() as u64 {
                bail!("x86-64 slice exceeds input size");
            }
            return Ok(Some((offset as usize, end as usize)));
        }
        cursor += 20;
    }
    bail!("universal binary has no x86-64 slice")
}

/// Pick the x86-64 slice of a (possibly fat) Mach-O (public for the host tests).
pub fn amd64_slice(input: &[u8]) -> crate::Result<Vec<u8>> {
    match amd64_slice_range(input)? {
        None => Ok(input.to_vec()),
        Some((start, end)) => Ok(input[start..end].to_vec()),
    }
}

fn amd64_slice_owned(input: Vec<u8>) -> crate::Result<Vec<u8>> {
    match amd64_slice_range(&input)? {
        None => Ok(input),
        Some((start, end)) => Ok(input[start..end].to_vec()),
    }
}

fn decode_rebases(data: &[u8], off: usize, size: usize, segments: &[Segment]) -> crate::Result<Vec<Rebase>> {
    let mut out = Vec::new();
    if size == 0 {
        return Ok(out);
    }
    let end = off.checked_add(size).ok_or_else(|| anyhow::anyhow!("rebase range overflows"))?;
    if end > data.len() {
        bail!("rebase stream exceeds the file");
    }
    let mut cursor = off;
    let mut segment_index = 0usize;
    let mut offset = 0u64;
    let mut rebase_type = REBASE_TYPE_POINTER;
    loop {
        let op = *data.get(cursor).ok_or_else(|| anyhow::anyhow!("rebase stream truncated"))?;
        cursor += 1;
        let kind = op & REBASE_OPCODE_MASK;
        let imm = (op & 0x0F) as u64;
        match kind {
            REBASE_OPCODE_DONE => break,
            REBASE_OPCODE_SET_TYPE_IMM => rebase_type = imm as u8,
            REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB => {
                segment_index = imm as usize;
                offset = read_uleb(data, &mut cursor)?;
            }
            REBASE_OPCODE_ADD_ADDR_ULEB => offset = offset.wrapping_add(read_uleb(data, &mut cursor)?),
            REBASE_OPCODE_ADD_ADDR_IMM_SCALED => offset = offset.wrapping_add(imm * 8),
            REBASE_OPCODE_DO_REBASE_IMM_TIMES => {
                for _ in 0..imm {
                    push_rebase(&mut out, segments, segment_index, offset, rebase_type)?;
                    offset = offset.wrapping_add(8);
                }
            }
            REBASE_OPCODE_DO_REBASE_ULEB_TIMES => {
                let count = read_uleb(data, &mut cursor)?;
                for _ in 0..count {
                    push_rebase(&mut out, segments, segment_index, offset, rebase_type)?;
                    offset = offset.wrapping_add(8);
                }
            }
            REBASE_OPCODE_DO_REBASE_ADD_ADDR_ULEB => {
                push_rebase(&mut out, segments, segment_index, offset, rebase_type)?;
                offset = offset.wrapping_add(read_uleb(data, &mut cursor)?).wrapping_add(8);
            }
            REBASE_OPCODE_DO_REBASE_ULEB_TIMES_SKIPPING_ULEB => {
                let count = read_uleb(data, &mut cursor)?;
                let skip = read_uleb(data, &mut cursor)?;
                for _ in 0..count {
                    push_rebase(&mut out, segments, segment_index, offset, rebase_type)?;
                    offset = offset.wrapping_add(skip).wrapping_add(8);
                }
            }
            other => bail!("unsupported rebase opcode {other:#x}"),
        }
    }
    Ok(out)
}

fn push_rebase(
    out: &mut Vec<Rebase>,
    segments: &[Segment],
    index: usize,
    offset: u64,
    rebase_type: u8,
) -> crate::Result<()> {
    if rebase_type != REBASE_TYPE_POINTER {
        bail!("unsupported rebase type {rebase_type}");
    }
    if index >= segments.len() {
        bail!("rebase references segment {index}");
    }
    out.push(Rebase { segment_idx: index, offset });
    Ok(())
}

fn decode_binds(data: &[u8], off: usize, size: usize, segments: &[Segment], lazy: bool) -> crate::Result<Vec<Bind>> {
    let mut out = Vec::new();
    if size == 0 {
        return Ok(out);
    }
    let end = off.checked_add(size).ok_or_else(|| anyhow::anyhow!("bind range overflows"))?;
    if end > data.len() {
        bail!("bind stream exceeds the file");
    }
    let mut cursor = off;
    let mut segment_index = 0usize;
    let mut offset = 0u64;
    let mut symbol = String::new();
    let mut addend = 0i64;
    let mut bind_type = 0u8;
    let mut ordinal = 0u64;
    loop {
        if cursor >= end {
            break; // stream exhausted (the lazy stream is bounded by its size, not a DONE)
        }
        let op = *data.get(cursor).ok_or_else(|| anyhow::anyhow!("bind stream truncated"))?;
        cursor += 1;
        let kind = op & BIND_OPCODE_MASK;
        let imm = (op & 0x0F) as u64;
        match kind {
            BIND_OPCODE_DONE => {
                // For the lazy stream a DONE is a per-entry separator (go-macho
                // resets the entry and continues); for the regular and weak
                // streams it ends them.
                if lazy {
                    symbol.clear();
                    addend = 0;
                    bind_type = 0;
                    continue;
                }
                break;
            }
            BIND_OPCODE_SET_DYLIB_ORDINAL_IMM => ordinal = imm,
            BIND_OPCODE_SET_DYLIB_ORDINAL_ULEB => ordinal = read_uleb(data, &mut cursor)?,
            BIND_OPCODE_SET_DYLIB_SPECIAL_IMM => ordinal = imm,
            BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM => {
                let start = cursor;
                while cursor < data.len() && data[cursor] != 0 {
                    cursor += 1;
                }
                if cursor >= data.len() {
                    bail!("bind symbol name unterminated");
                }
                symbol = String::from_utf8_lossy(&data[start..cursor]).into_owned();
                cursor += 1;
            }
            BIND_OPCODE_SET_TYPE_IMM => bind_type = imm as u8,
            BIND_OPCODE_SET_ADDEND_SLEB => addend = read_sleb(data, &mut cursor)?,
            BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB => {
                segment_index = imm as usize;
                offset = read_uleb(data, &mut cursor)?;
            }
            BIND_OPCODE_ADD_ADDR_ULEB => offset = offset.wrapping_add(read_uleb(data, &mut cursor)?),
            BIND_OPCODE_DO_BIND => {
                push_bind(&mut out, segments, segment_index, offset, &symbol, addend, bind_type)?;
                offset = offset.wrapping_add(8);
            }
            BIND_OPCODE_DO_BIND_ADD_ADDR_ULEB => {
                push_bind(&mut out, segments, segment_index, offset, &symbol, addend, bind_type)?;
                let v = read_uleb(data, &mut cursor)?;
                // go-macho/dyld add the bound pointer itself after the delta.
                offset = offset.wrapping_add(v).wrapping_add(8);
            }
            BIND_OPCODE_DO_BIND_ADD_ADDR_IMM_SCALED => {
                push_bind(&mut out, segments, segment_index, offset, &symbol, addend, bind_type)?;
                offset = offset.wrapping_add(imm * 8).wrapping_add(8);
            }
            BIND_OPCODE_DO_BIND_ULEB_TIMES_SKIPPING_ULEB => {
                let count = read_uleb(data, &mut cursor)?;
                let skip = read_uleb(data, &mut cursor)?;
                for _ in 0..count {
                    push_bind(&mut out, segments, segment_index, offset, &symbol, addend, bind_type)?;
                    offset = offset.wrapping_add(skip).wrapping_add(8);
                }
            }
            BIND_OPCODE_THREADED => bail!("threaded bind opcodes are unsupported"),
            other => bail!("unsupported bind opcode {other:#x}"),
        }
        let _ = ordinal;
    }
    Ok(out)
}

fn push_bind(
    out: &mut Vec<Bind>,
    segments: &[Segment],
    index: usize,
    offset: u64,
    symbol: &str,
    addend: i64,
    bind_type: u8,
) -> crate::Result<()> {
    if index >= segments.len() {
        bail!("bind references segment {index}");
    }
    out.push(Bind {
        segment_idx: index,
        seg_offset: offset,
        name: symbol.to_string(),
        addend,
        bind_type,
    });
    Ok(())
}

/// Walk the export trie for `wanted`; returns its address if present.
fn trie_lookup(data: &[u8], off: usize, size: usize, wanted: &[u8]) -> Option<u64> {
    fn walk(data: &[u8], node: usize, trie_start: usize, wanted: &[u8], prefix: usize) -> Option<u64> {
        let mut cursor = node;
        if cursor >= data.len() {
            return None;
        }
        let terminal_size = read_uleb(data, &mut cursor).ok()?;
        let mut terminal_address = None;
        if terminal_size != 0 {
            let flags = read_uleb(data, &mut cursor).ok()?;
            let address = read_uleb(data, &mut cursor).ok()?;
            if flags & 0x08 == 0 {
                // not a re-export: a terminal with an address
                terminal_address = Some(address);
            } else {
                return None;
            }
        }
        if prefix == wanted.len() {
            return terminal_address;
        }
        let child_count = *data.get(cursor)?;
        cursor += 1;
        for _ in 0..child_count {
            let start = cursor;
            while cursor < data.len() && data[cursor] != 0 {
                cursor += 1;
            }
            if cursor >= data.len() {
                return None;
            }
            let edge = &data[start..cursor];
            cursor += 1;
            let child_offset = read_uleb(data, &mut cursor).ok()?;
            let remaining = &wanted[prefix..];
            if remaining.len() >= edge.len() && &remaining[..edge.len()] == edge {
                if let Some(addr) = walk(data, trie_start + child_offset as usize, trie_start, wanted, prefix + edge.len()) {
                    return Some(addr);
                }
            }
        }
        None
    }
    if size == 0 || off >= data.len() {
        return None;
    }
    walk(data, off, off, wanted, 0)
}

fn read_uleb(data: &[u8], cursor: &mut usize) -> crate::Result<u64> {
    let mut result = 0u64;
    let mut shift = 0u32;
    loop {
        let byte = *data.get(*cursor).ok_or_else(|| anyhow::anyhow!("uleb truncated"))?;
        *cursor += 1;
        if shift >= 64 {
            bail!("uleb too long");
        }
        result |= ((byte & 0x7F) as u64) << shift;
        if byte & 0x80 == 0 {
            return Ok(result);
        }
        shift += 7;
    }
}

fn read_sleb(data: &[u8], cursor: &mut usize) -> crate::Result<i64> {
    let mut result = 0i64;
    let mut shift = 0u32;
    let mut byte;
    loop {
        byte = *data.get(*cursor).ok_or_else(|| anyhow::anyhow!("sleb truncated"))?;
        *cursor += 1;
        result |= ((byte & 0x7F) as i64) << shift;
        shift += 7;
        if byte & 0x80 == 0 {
            break;
        }
    }
    if shift < 64 && byte & 0x40 != 0 {
        result |= -(1i64 << shift);
    }
    Ok(result)
}

fn add_signed(value: u64, delta: i64) -> crate::Result<u64> {
    if delta >= 0 {
        checked_add(value, delta as u64)
    } else {
        let magnitude = (-(delta + 1) as u64).wrapping_add(1);
        value
            .checked_sub(magnitude)
            .ok_or_else(|| anyhow::anyhow!("address underflow"))
    }
}

fn cstr(bytes: &[u8]) -> &str {
    let end = bytes.iter().position(|&b| b == 0).unwrap_or(bytes.len());
    std::str::from_utf8(&bytes[..end]).unwrap_or("")
}

/// (rebase_off, rebase_size, bind_off, bind_size, weak_off, weak_size,
/// lazy_off, lazy_size, export_off, export_size) of a Mach-O's dyld_info.
/// Exposed for the host test's offline verification.
pub fn dyld_info_offsets(data: &[u8]) -> crate::Result<(usize, usize, usize, usize, usize, usize, usize, usize, usize, usize)> {
    if data.len() < 32 || u32(&data, 0) != MH_MAGIC_64 {
        bail!("not a 64-bit Mach-O");
    }
    let ncmds = u32(&data, 16) as usize;
    let mut cursor = 32usize;
    for _ in 0..ncmds {
        let cmd = u32(&data, cursor);
        let cmdsize = u32(&data, cursor + 4) as usize;
        if (cmd == LC_DYLD_INFO || cmd == LC_DYLD_INFO_ONLY) && cmdsize >= 48 {
            let raw = &data[cursor..cursor + cmdsize];
            return Ok((
                u32(raw, 8) as usize, u32(raw, 12) as usize,
                u32(raw, 16) as usize, u32(raw, 20) as usize,
                u32(raw, 24) as usize, u32(raw, 28) as usize,
                u32(raw, 32) as usize, u32(raw, 36) as usize,
                u32(raw, 40) as usize, u32(raw, 44) as usize,
            ));
        }
        cursor += cmdsize;
    }
    bail!("no dyld_info")
}

/// A tiny 64-bit Mach-O with one segment and a symtab, for the tests.
#[cfg(test)]
fn synthetic_macho(symbols: &[(&str, u64)]) -> Vec<u8> {
    let segname = b"__TEXT\0";
    let header_size = 32u64;
    let seg_cmd_size = 72u64;
    let symtab_cmd_size = 24u64;
    let body_start = header_size;
    let symbols_at = body_start + seg_cmd_size + symtab_cmd_size; // 128
    let strings_at = symbols_at + (symbols.len() as u64) * 16;

    let mut body = Vec::new();
    // LC_SEGMENT_64
    let mut seg = Vec::new();
    seg.extend_from_slice(&LC_SEGMENT_64.to_le_bytes());
    seg.extend_from_slice(&72u32.to_le_bytes());
    seg.extend_from_slice(&segname[..8.min(segname.len())]);
    while seg.len() < 8 + 16 {
        seg.push(0);
    }
    seg.extend_from_slice(&0x1000u64.to_le_bytes()); // vmaddr (image base)
    seg.extend_from_slice(&0x2000u64.to_le_bytes()); // vmsize
    seg.extend_from_slice(&symbols_at.to_le_bytes()); // fileoff
    seg.extend_from_slice(&0x1000u64.to_le_bytes()); // filesize
    seg.extend_from_slice(&7i32.to_le_bytes());
    seg.extend_from_slice(&5i32.to_le_bytes());
    seg.extend_from_slice(&0u32.to_le_bytes()); // nsects
    seg.extend_from_slice(&0u32.to_le_bytes()); // flags
    body.extend_from_slice(&seg);

    // LC_SYMTAB
    let mut symtab = Vec::new();
    symtab.extend_from_slice(&LC_SYMTAB.to_le_bytes());
    symtab.extend_from_slice(&24u32.to_le_bytes());
    symtab.extend_from_slice(&(symbols_at as u32).to_le_bytes());
    symtab.extend_from_slice(&(symbols.len() as u32).to_le_bytes());
    symtab.extend_from_slice(&(strings_at as u32).to_le_bytes());
    let strings_size = symbols
        .iter()
        .map(|(n, _)| n.len() as u32 + 1)
        .sum::<u32>()
        + 1;
    symtab.extend_from_slice(&strings_size.to_le_bytes());
    body.extend_from_slice(&symtab);

    // header
    let mut out = Vec::new();
    out.extend_from_slice(&MH_MAGIC_64.to_le_bytes());
    out.extend_from_slice(&CPU_TYPE_X86_64.to_le_bytes());
    out.extend_from_slice(&0u32.to_le_bytes()); // cpusubtype
    out.extend_from_slice(&2u32.to_le_bytes()); // filetype: MH_EXECUTE
    out.extend_from_slice(&2u32.to_le_bytes()); // ncmds
    out.extend_from_slice(&((seg_cmd_size + symtab_cmd_size) as u32).to_le_bytes()); // sizeofcmds
    out.extend_from_slice(&0u32.to_le_bytes()); // flags
    out.extend_from_slice(&0u32.to_le_bytes()); // reserved
    out.extend_from_slice(&body);

    // symbol table at symbols_at: nlist_64 = n_strx(4) n_type(1) n_sect(1)
    // n_desc(2) n_value(8)
    let mut str_offset = 0u32;
    for (name, value) in symbols {
        out.extend_from_slice(&str_offset.to_le_bytes());
        out.extend_from_slice(&(N_SECT | N_EXT).to_le_bytes());
        out.extend_from_slice(&1u8.to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        out.extend_from_slice(&value.to_le_bytes());
        str_offset += name.len() as u32 + 1;
    }
    // string table
    for (name, _) in symbols {
        out.extend_from_slice(name.as_bytes());
        out.push(0);
    }
    out.push(0);
    // The segment's filesize must match the real data we produced (patch the
    // filesize field of the __TEXT segment command, which sits at offset 48
    // inside the command at body_start).
    let filesize = (out.len() - symbols_at as usize) as u64;
    out[body_start as usize + 48..body_start as usize + 56].copy_from_slice(&filesize.to_le_bytes());
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn amd64_slice_picks_x86_64() {
        let thin = b"\xcf\xfa\xed\xfe\x07\x00\x00\x01".to_vec();
        let sliced = amd64_slice(&thin).unwrap();
        assert_eq!(sliced, thin);
        // a fat header with two arches, x86_64 second (header 8 B + 2 arch entries
        // of 20 B = 48; the slices follow)
        let mut fat = Vec::new();
        fat.extend_from_slice(&FAT_MAGIC.to_be_bytes());
        fat.extend_from_slice(&2u32.to_be_bytes());
        // arm64 slice
        fat.extend_from_slice(&0x0100_000cu32.to_be_bytes());
        fat.extend_from_slice(&0u32.to_be_bytes());
        fat.extend_from_slice(&48u32.to_be_bytes());
        fat.extend_from_slice(&4u32.to_be_bytes());
        fat.extend_from_slice(&12u32.to_be_bytes());
        // x86_64 slice
        fat.extend_from_slice(&CPU_TYPE_X86_64.to_be_bytes());
        fat.extend_from_slice(&0u32.to_be_bytes());
        fat.extend_from_slice(&52u32.to_be_bytes());
        fat.extend_from_slice(&8u32.to_be_bytes());
        fat.extend_from_slice(&12u32.to_be_bytes());
        // slice data: arm64 at 48 (4 B), x86_64 at 52 (8 B)
        fat.extend_from_slice(b"\x01\x02\x03\x04");
        fat.extend_from_slice(b"\xcf\xfa\xed\xfe\x07\x00\x00\x01");
        let sliced = amd64_slice(&fat).unwrap();
        assert_eq!(sliced, b"\xcf\xfa\xed\xfe\x07\x00\x00\x01");
    }

    #[test]
    fn uleb_and_sleb_roundtrip() {
        let data = [0x9au8, 0x01];
        let mut cursor = 0;
        assert_eq!(read_uleb(&data, &mut cursor).unwrap(), 154);
        let data = [0x80u8, 0x7f];
        let mut cursor = 0;
        assert_eq!(read_sleb(&data, &mut cursor).unwrap(), -128);
        let data = [0x7fu8];
        let mut cursor = 0;
        assert_eq!(read_sleb(&data, &mut cursor).unwrap(), -1);
        let data = [0x01u8];
        let mut cursor = 0;
        assert_eq!(read_sleb(&data, &mut cursor).unwrap(), 1);
    }

    #[test]
    fn export_from_symtab_and_trie_absent() {
        let macho = synthetic_macho(&[("_foo", 0x1000), ("_bar", 0x2000)]);
        let mut image = Image::open("test", &macho).unwrap();
        assert_eq!(image.export("_bar", 0x1000_0000).unwrap(), 0x1000_0000 + 0x2000 - 0x1000);
        assert!(image.export("_nope", 0x1000_0000).is_err());
    }

    #[test]
    fn add_signed_works() {
        assert_eq!(add_signed(0x10, 8).unwrap(), 0x18);
        assert_eq!(add_signed(0x10, -8).unwrap(), 0x8);
        assert!(add_signed(0x10, -0x20).is_err());
    }
}
