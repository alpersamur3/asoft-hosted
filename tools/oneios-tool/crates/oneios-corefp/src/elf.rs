//! A small ELF64 dynamic reader: the parts of a shared object's `.dynamic`
//! view that the CoreFP bootstrap (`corefp deps`, `corefp run`) needs.  Read
//! only: it never maps or executes anything.  The same parsing sits in the
//! bootstrap stub (stub/loader.c); `tests/corefp/run.sh` runs both against the
//! same objects and checks the counts agree.

use std::path::Path;

use anyhow::{bail, Context, Result};

fn u16at(b: &[u8], o: usize) -> u16 {
    u16::from_le_bytes(b[o..o + 2].try_into().unwrap())
}
fn u32at(b: &[u8], o: usize) -> u32 {
    u32::from_le_bytes(b[o..o + 4].try_into().unwrap())
}
fn u64at(b: &[u8], o: usize) -> u64 {
    u64::from_le_bytes(b[o..o + 8].try_into().unwrap())
}

/* ELF constants the std crate does not carry */
pub const EM_AARCH64: u16 = 183;
pub const ET_DYN: u16 = 3;
pub const PT_LOAD: u32 = 1;
pub const PT_DYNAMIC: u32 = 2; /* not PT_PHDR (6) — the header table's first entry is PHDR */
pub const SHN_UNDEF: u16 = 0;
pub const STT_FUNC: u8 = 2;
pub const STT_OBJECT: u8 = 1;
pub const R_AARCH64_RELATIVE: u32 = 1027;
pub const R_AARCH64_JUMP_SLOT: u32 = 1026;
pub const R_AARCH64_GLOB_DAT: u32 = 1025;
pub const R_AARCH64_ABS64: u32 = 257;
/* dynamic tags */
pub const DT_NEEDED: u64 = 1;
pub const DT_STRTAB: u64 = 5;
pub const DT_SYMTAB: u64 = 6;
pub const DT_RELA: u64 = 7;
pub const DT_RELASZ: u64 = 8;
pub const DT_RELAENT: u64 = 9;
pub const DT_STRSZ: u64 = 10;
pub const DT_SONAME: u64 = 14;
pub const DT_JMPREL: u64 = 23;
pub const DT_PLTRELSZ: u64 = 2;
pub const DT_FLAGS: u64 = 0x6ffffff8;
pub const DT_FLAGS_1: u64 = 0x6ffffffb;
pub const DT_RELACOUNT: u64 = 0x6ffffff9;
pub const DT_VERSYM: u64 = 0x6ffffff0;
pub const DF_SYMBOLIC: u64 = 0x10;
pub const DF_BIND_NOW: u64 = 0x8;

/// One dynamic symbol, its bionic name split off its version suffix
/// ("malloc@LIBC" -> name "malloc", version "LIBC"; "JNI_OnLoad@@VERS_1.73.0"
/// -> "JNI_OnLoad", "VERS_1.73.0").
pub struct Sym {
    pub name: String,
    pub version: Option<String>,
    pub defined: bool,
    pub kind: String, /* "func", "object", "file", ... */
    pub size: u64,
}

/// The relocation counts by type, from `.rela.dyn` and `.rela.plt`.
pub struct Relocs {
    pub rela: u64, /* .rela.dyn entries */
    pub relative: u64,
    pub glob_dat: u64,
    pub abs64: u64,
    pub plt: u64, /* .rela.plt entries */
    pub jump_slot: u64,
}

/// The `.dynamic` view of one shared object.
pub struct ElfDyn {
    pub soname: Option<String>,
    pub needed: Vec<String>,
    pub machine: u16,
    pub flags: Vec<String>,
    pub imports: Vec<Sym>, /* SHN_UNDEF, with a name */
    pub exports: Vec<Sym>, /* defined, named */
    pub relocs: Relocs,
}

/// Read SO (an aarch64 shared object) and return its `.dynamic` view.
pub fn read(path: &Path) -> Result<ElfDyn> {
    let bytes = std::fs::read(path).with_context(|| format!("read {}", path.display()))?;
    let bytes = &bytes;
    if bytes.len() < 64 {
        bail!("not an ELF file");
    }
    if bytes[4] != 2 /* ELFCLASS64 */ || bytes[5] != 1
    /* ELFDATA2LSB */
    {
        bail!("not a 64-bit little-endian ELF");
    }
    let machine = u16::from_le_bytes([bytes[18], bytes[19]]);
    let etype = u16::from_le_bytes([bytes[16], bytes[17]]);
    if machine != EM_AARCH64 {
        bail!("not an aarch64 object (machine {machine}); arm64 only");
    }
    if etype != ET_DYN {
        bail!("not a shared object (type {etype})");
    }
    let phoff: usize = u64at(bytes, 32) as usize;
    let phentsize = u16at(bytes, 54);
    let phnum = u16at(bytes, 56);
    if phentsize != 56 || phoff + phnum as usize * 56 > bytes.len() {
        bail!("bad program headers");
    }
    /* program headers: LOAD (to translate vaddr -> offset) and PT_DYNAMIC */
    struct Ph {
        ptype: u32,
        offset: u64,
        vaddr: u64,
        memsz: u64,
    }
    let phs = (0..phnum)
        .map(|i| {
            let o = phoff + i as usize * 56;
            Ph {
                ptype: u32at(bytes, o),
                offset: u64at(bytes, o + 8),
                vaddr: u64at(bytes, o + 16),
                memsz: u64at(bytes, o + 40),
            }
        })
        .collect::<Vec<_>>();
    let dynp = phs.iter().find(|p| p.ptype == PT_DYNAMIC);
    let dynp = match dynp {
        Some(p) => p,
        None => bail!("no PT_DYNAMIC"),
    };
    let loads = phs.iter().filter(|p| p.ptype == PT_LOAD).collect::<Vec<_>>();
    let v2o = |v: u64| -> u64 {
        for p in &loads {
            if v >= p.vaddr && v < p.vaddr + p.memsz {
                return p.offset + (v - p.vaddr);
            }
        }
        u64::MAX
    };
    /* the dynamic section: tag,value words */
    let dyn_off = dynp.offset as usize;
    let dyn_end = dyn_off + dynp.memsz as usize;
    let mut tags: Vec<(u64, u64)> = Vec::new();
    let mut off = dyn_off;
    while off + 16 <= dyn_end.min(bytes.len()) {
        let tag = u64at(bytes, off);
        let val = u64at(bytes, off + 8);
        tags.push((tag, val));
        off += 16;
        if tag == 0 {
            break;
        }
    }
    let dt = |tag: u64| -> u64 { tags.iter().find(|(t, _)| *t == tag).map(|(_, v)| *v).unwrap_or(0) };
    let symtab_v = dt(DT_SYMTAB);
    let strtab_v = dt(DT_STRTAB);
    let strsz = dt(DT_STRSZ);
    if symtab_v == 0 || strtab_v == 0 {
        bail!("no DT_SYMTAB/DT_STRTAB");
    }
    let strtab_off = v2o(strtab_v) as usize;
    if strtab_off == usize::MAX || strtab_off >= bytes.len() {
        bail!("DT_STRTAB outside the file");
    }
    let dynstr = &bytes[strtab_off..(strtab_off + strsz as usize).min(bytes.len())];
    let str_at = |name_off: u64| -> Result<String> {
        if name_off >= dynstr.len() as u64 {
            return Ok(String::new());
        }
        let start = name_off as usize;
        let end = dynstr[start..].iter().position(|c| *c == 0).map(|i| start + i).unwrap_or(dynstr.len());
        Ok(String::from_utf8_lossy(&dynstr[start..end]).into_owned())
    };
    /* the symbol table ends where the version tables start (DT_VERSYM), else at
     * DT_STRTAB (which also covers the impossible case VERSYM < SYMTAB) */
    let sym_end = if dt(DT_VERSYM) != 0 { dt(DT_VERSYM) } else { strtab_v };
    if sym_end <= symtab_v {
        bail!("bad DT_SYMTAB/DT_VERSYM");
    }
    let nsym = (sym_end - symtab_v) / 24;
    let symtab_off = v2o(symtab_v) as usize;
    if symtab_off == usize::MAX || symtab_off + nsym as usize * 24 > bytes.len() {
        bail!("DT_SYMTAB outside the file");
    }
    let sym_from = |i: u64| -> (u32, u8, u16, u64, u64) {
        /* (st_name, st_info, st_shndx, st_value, st_size) */
        let o = symtab_off + i as usize * 24;
        (u32at(bytes, o), bytes[o + 4], u16at(bytes, o + 6), u64at(bytes, o + 8), u64at(bytes, o + 16))
    };
    let plain = |raw: String| -> (String, Option<String>) {
        if let Some(at) = raw.find('@') {
            (raw[..at].to_string(), Some(raw[at + 1..].to_string()))
        } else {
            (raw, None)
        }
    };
    let mut imports: Vec<Sym> = Vec::new();
    let mut exports: Vec<Sym> = Vec::new();
    for i in 0..nsym {
        let (name_off, info, shndx, _value, size) = sym_from(i);
        if name_off == 0 {
            continue;
        }
        let raw = str_at(name_off as u64)?;
        if raw.is_empty() {
            continue;
        }
        let (name, version) = plain(raw);
        let st_type = info & 0xf;
        let kind = match st_type {
            2 => "func",
            1 => "object",
            4 => "file",
            3 => "section",
            _ => "other",
        };
        if shndx == SHN_UNDEF && name != "_gp" {
            imports.push(Sym { name, version, defined: false, kind: kind.to_string(), size });
        } else if shndx != SHN_UNDEF && (st_type == STT_FUNC || st_type == STT_OBJECT) {
            exports.push(Sym { name, version, defined: true, kind: kind.to_string(), size });
        }
    }
    /* NEEDED and SONAME: DT_NEEDED values are offsets into dynstr */
    let needed = tags
        .iter()
        .filter(|(t, _)| *t == DT_NEEDED)
        .map(|(_, v)| str_at(*v).unwrap_or_default())
        .filter(|s| !s.is_empty())
        .collect::<Vec<_>>();
    let soname = if dt(DT_SONAME) != 0 { Some(str_at(dt(DT_SONAME)).unwrap_or_default()) } else { None };
    /* relocations */
    let rela_v = dt(DT_RELA);
    let relasz = dt(DT_RELASZ);
    let relaent = dt(DT_RELAENT).max(24);
    let jmprel_v = dt(DT_JMPREL);
    let pltrelsz = dt(DT_PLTRELSZ);
    let count_rela = |v: u64, sz: u64| -> Vec<u32> {
        if v == 0 || sz == 0 {
            return Vec::new();
        }
        let o = v2o(v) as usize;
        if o == usize::MAX || o + sz as usize > bytes.len() {
            return Vec::new();
        }
        let n = sz / relaent;
        let types = (0..n)
            .map(|i| {
                let r = o + i as usize * relaent as usize;
                u32at(bytes, r + 8)
            })
            .collect::<Vec<_>>();
        types
    };
    let rela_types = count_rela(rela_v, relasz);
    let plt_types = count_rela(jmprel_v, pltrelsz);
    let relocs = Relocs {
        rela: rela_types.len() as u64,
        relative: (0..rela_types.len()).filter(|i| rela_types[*i] == R_AARCH64_RELATIVE).count() as u64,
        glob_dat: (0..rela_types.len()).filter(|i| rela_types[*i] == R_AARCH64_GLOB_DAT).count() as u64,
        abs64: (0..rela_types.len()).filter(|i| rela_types[*i] == R_AARCH64_ABS64).count() as u64,
        plt: plt_types.len() as u64,
        jump_slot: (0..plt_types.len()).filter(|i| plt_types[*i] == R_AARCH64_JUMP_SLOT).count() as u64,
    };
    /* flags */
    let mut flags: Vec<String> = Vec::new();
    let f = dt(DT_FLAGS);
    if f & DF_SYMBOLIC != 0 {
        flags.push("SYMBOLIC".into());
    }
    if f & DF_BIND_NOW != 0 {
        flags.push("BIND_NOW".into());
    }
    if dt(DT_FLAGS_1) & 1 != 0 {
        flags.push("NOW".into());
    }
    if flags.is_empty() {
        flags.push("none".into());
    }
    Ok(ElfDyn { soname, needed, machine, flags, imports, exports, relocs })
}
