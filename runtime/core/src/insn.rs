// SPDX-License-Identifier: MIT
//! AArch64 instruction decoding (`insn.c`) for the two things xnuhost emulates in kernel context: integer loads and
//! stores that hit a trapped device page, and system-register accesses that are undefined at EL0. Encodings: Arm ARM
//! (DDI 0487), C4.1 "A64 instruction set encoding". Also the TPIDRRO_EL0 text fixup of iOS's code pages.

use std::sync::atomic::{AtomicBool, Ordering};
/// An integer load or store (`xh_mem_insn`).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct MemInsn {
    /// A load (to `rt`) or a store (from `rt`).
    pub load: bool,
    /// Access bytes: 1, 2, 4, 8.
    pub size: u32,
    /// The data register; 31 is the zero register.
    pub rt: u32,
    /// A sign-extending load.
    pub sign_extend: bool,
    /// Sign-extend to 64 bits (else 32).
    pub to64: bool,
    /// Pre/post index: the base is updated by `offset`.
    pub writeback: bool,
    /// The base register (31 = sp).
    pub rn: u32,
    /// The writeback amount.
    pub offset: i64,
    /// ldp/stp: the second register `rt2` at address + size.
    pub pair: bool,
    /// The second register of a pair.
    pub rt2: u32,
}

impl MemInsn {
    /// A loaded value `v` of `size` bytes extended as the instruction says.
    pub fn extend(&self, mut v: u64) -> u64 {
        if self.sign_extend && self.size < 8 {
            let bits = self.size * 8;
            if v & (1u64 << (bits - 1)) != 0 {
                v |= !0u64 << bits;
            }
            if !self.to64 {
                v &= 0xffff_ffff;
            }
        }
        v
    }
}

/// Decodes an AArch64 integer load/store (`xh_decode_mem`); `None` for anything else (SIMD, exclusive, prfm, ...).
pub fn decode_mem(insn: u32) -> Option<MemInsn> {
    let mut m = MemInsn { rt: insn & 31, rn: (insn >> 5) & 31, ..MemInsn::default() };
    if insn & (1 << 26) != 0 {
        return None; // SIMD&FP register
    }
    let size = insn >> 30;
    let opc = (insn >> 22) & 3;

    let imm9 = insn & 0x3b20_0000 == 0x3800_0000; // register, imm9 (unscaled, pre, post)
    if insn & 0x3b00_0000 == 0x3900_0000      // register, unsigned immediate
        || imm9
        || insn & 0x3b20_0c00 == 0x3820_0800
    // register, register offset
    {
        let kind = (insn >> 10) & 3;
        if imm9 && kind == 2 {
            return None; // unprivileged (ldtr/sttr)
        }
        if size == 3 && opc >= 2 {
            return None; // prfm, and opc 3 with size 3
        }
        m.size = 1 << size;
        m.load = opc != 0;
        m.sign_extend = opc >= 2;
        m.to64 = opc == 2 || (opc == 1 && size == 3);
        if opc == 3 && size == 2 {
            return None;
        }
        if imm9 && (kind == 1 || kind == 3) {
            m.writeback = true;
            m.offset = i64::from((insn >> 12) & 0x1ff);
            if m.offset & 0x100 != 0 {
                m.offset -= 0x200;
            }
        }
        return Some(m);
    }
    if insn & 0x3a00_0000 == 0x2800_0000 {
        // pair: stp/ldp/ldpsw
        let popc = insn >> 30;
        let kind = (insn >> 23) & 3;
        let load = insn & (1 << 22) != 0;
        if popc == 3 || (popc == 1 && !load) {
            return None;
        }
        m.pair = true;
        m.rt2 = (insn >> 10) & 31;
        m.size = if popc == 2 { 8 } else { 4 };
        m.load = load;
        m.sign_extend = popc == 1;
        m.to64 = popc != 0;
        if kind == 1 || kind == 3 {
            m.writeback = true;
            let mut imm7 = i64::from((insn >> 15) & 0x7f);
            if imm7 & 0x40 != 0 {
                imm7 -= 0x80;
            }
            m.offset = imm7 * i64::from(m.size);
        }
        return Some(m);
    }
    None
}

/// The key of a system register (`XH_SYSREG`): op0 << 14 | op1 << 11 | CRn << 7 | CRm << 3 | op2.
pub const fn sysreg(op0: u32, op1: u32, crn: u32, crm: u32, op2: u32) -> u32 {
    op0 << 14 | op1 << 11 | crn << 7 | crm << 3 | op2
}

/// An mrs/msr with a register operand (`xh_sys_insn`).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct SysInsn {
    /// mrs (to `rt`) or msr (from `rt`).
    pub read: bool,
    /// op0 (2 or 3).
    pub op0: u32,
    /// op1.
    pub op1: u32,
    /// CRn.
    pub crn: u32,
    /// CRm.
    pub crm: u32,
    /// op2.
    pub op2: u32,
    /// The general register.
    pub rt: u32,
}

impl SysInsn {
    /// The register's [`sysreg`] key (`xh_sys_key`).
    pub const fn key(&self) -> u32 {
        sysreg(self.op0, self.op1, self.crn, self.crm, self.op2)
    }
}

/// Decodes an mrs/msr with op0 = 2 or 3 (`xh_decode_sys`); `None` otherwise.
pub fn decode_sys(insn: u32) -> Option<SysInsn> {
    if insn & 0xffd0_0000 != 0xd510_0000 {
        return None;
    }
    Some(SysInsn {
        read: insn & (1 << 21) != 0,
        op0: 2 + ((insn >> 19) & 1),
        op1: (insn >> 16) & 7,
        crn: (insn >> 12) & 15,
        crm: (insn >> 8) & 15,
        op2: (insn >> 5) & 7,
        rt: insn & 31,
    })
}

/// `udf #0x5c80`: what [`text_fixup`] leaves in place of `svc #0x80` without seccomp (`XH_SVC_MARK`).
pub const SVC_MARK: u32 = 0x0000_5c80;
/// Set (the task factory, on a host without seccomp): [`text_fixup`] also turns `svc #0x80` into [`SVC_MARK`]
/// (`xh_text_fixup_svc`).
pub static TEXT_FIXUP_SVC: AtomicBool = AtomicBool::new(false);
/// Set when `non-pac-emu` is active on an ARMv8.0 host without hardware PAC: [`text_fixup`] also applies exact
/// 1-for-1 ARMv8.0 rewrites (PAC/AUT/XPAC/RETAA/BRAA/BLRAA/LDRAA/LDAPR/LDLAR/STLLR/DC CVAP/DIT) right after XNU's
/// code-signature validation so Apple's disk images and seals stay untouched while eliminating >96% of SIGILL traps.
/// Default `false`: zero overhead on hardware-PAC hosts like Galaxy S24 Ultra.
pub static TEXT_FIXUP_NON_PAC: AtomicBool = AtomicBool::new(false);
/// `svc #0x80`, iOS's system call.
const SVC_80: u32 = 0xd400_1001;
const NOP_INSN: u32 = 0xd503_201f;
const RET_INSN: u32 = 0xd65f_03c0;

/// Exact 1-for-1 ARMv8.0 replacement word for an ARMv8.1–v8.3 instruction (PAC identity semantics, RCpc -> RCsc,
/// LORegion -> acquire/release, DC CVAP -> DC CVAC, DIT -> NOP/0), or `None` if not a 1-word rewrite.
/// Use [`non_pac_one_word`] when `w` is known to be an executed instruction (e.g. a trapped kernel `pc`), and
/// [`non_pac_one_word_page_safe`] when scanning an entire 4 KiB `__TEXT` page that may also contain `__const` tables.
#[inline]
pub fn non_pac_one_word(w: u32) -> Option<u32> {
    if let Some(r) = non_pac_one_word_page_safe(w) {
        return Some(r);
    }
    // PACGA Xd, Xn, Xm (17 fixed bits) -> MOV Xd, XZR (or NOP for XZR).
    if w & 0xffe0_fc00 == 0x9ac0_3000 {
        let rd = w & 31;
        return Some(if rd == 31 { NOP_INSN } else { 0xd280_0000 | rd });
    }
    // LDRAA / LDRAB Xt, [Xn, #simm10*8]{!} (only 10 fixed bits -> 1-in-1024 collision rate on constant tables,
    // so only applied on confirmed executed code, never blind page scans).
    if w & 0xff20_0400 == 0xf820_0400 {
        let s = (w >> 22) & 1;
        let imm9 = (w >> 12) & 0x1ff;
        let wb = (w >> 11) & 1 != 0;
        let mut simm10 = ((s << 9) | imm9) as i32;
        if simm10 & 0x200 != 0 {
            simm10 -= 0x400;
        }
        let byte_off = simm10 * 8;
        let rn_rt = w & 0x3ff;
        if wb {
            if (-256..=255).contains(&byte_off) {
                return Some(0xf840_0c00 | (((byte_off as u32) & 0x1ff) << 12) | rn_rt);
            }
            return None;
        }
        if byte_off >= 0 {
            return Some(0xf940_0000 | (((byte_off as u32) / 8) << 10) | rn_rt);
        }
        if byte_off >= -256 {
            return Some(0xf840_0000 | (((byte_off as u32) & 0x1ff) << 12) | rn_rt);
        }
        return None;
    }
    None
}

/// High-specificity (>=20 fixed bits) subset of [`non_pac_one_word`] safe for blind 4 KiB `__TEXT` page scans
/// (`text_fixup`), avoiding 1-in-1024 `LDRAA`/`LDRAB` false positives on `__TEXT,__const` crypto/math tables.
#[inline]
pub fn non_pac_one_word_page_safe(w: u32) -> Option<u32> {
    // 1. ARMv8.3 PAC 1-source data-processing (pacia..xpacd): identity -> NOP.
    if w & 0xffff_0000 == 0xdac1_0000 {
        let opcode = (w >> 10) & 0x3f;
        let rn = (w >> 5) & 31;
        if opcode < 18 && (opcode < 8 || rn == 31) {
            return Some(NOP_INSN);
        }
        return None;
    }
    // 2. RETAA / RETAB -> RET.
    if w == 0xd65f_0bff || w == 0xd65f_0fff {
        return Some(RET_INSN);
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
    // 4. ARMv8.3 RCpc LDAPR{B,H} -> ARMv8.0 RCsc LDAR{B,H} (stronger ordering, exact result).
    if w & 0x3fff_fc00 == 0x38bf_c000 {
        return Some((w & 0xc000_03ff) | 0x08df_fc00);
    }
    // 5. ARMv8.1 LORegion LDLAR{B,H} / STLLR{B,H} -> LDAR / STLR (set bit 15).
    if (w & 0x3fff_fc00) == 0x08df_7c00 || (w & 0x3fff_fc00) == 0x089f_7c00 {
        return Some(w | (1 << 15));
    }
    // 6. ARMv8.2 DPB DC CVAP -> DC CVAC (sys #3, c7, c12, #1 -> sys #3, c7, c10, #1).
    if w & 0xffff_ffe0 == 0xd50b_7c20 {
        return Some(0xd50b_7a20 | (w & 31));
    }
    // 7. ARMv8.4 DIT: msr DIT, #imm / msr DIT, xN -> NOP; mrs xN, DIT -> mov xN, #0.
    if w == 0xd503_415f || w == 0xd503_405f || (w & 0xffff_ffe0) == 0xd51b_42a0 {
        return Some(NOP_INSN);
    }
    if w & 0xffff_ffe0 == 0xd53b_42a0 {
        let rt = w & 31;
        return Some(if rt == 31 { NOP_INSN } else { 0xd280_0000 | rt });
    }
    None
}

/// Rewrites one page of iOS code (`xh_text_fixup`); returns the count of words changed.
///
/// iOS user code reads its thread-specific data base with `mrs xN, TPIDRRO_EL0` (0xd53bd060 | N). Linux leaves that
/// register 0 and user space cannot write it, so the host keeps the base in TPIDR_EL0 (`mrs xN, TPIDR_EL0` is
/// 0xd53bd040 | N) and rewrites the reads when the kernel maps a page executable. The risk is a data word in text that
/// happens to equal the encoding.
///
/// iOS itself uses TPIDR_EL0 for something else: XNU keeps the CPU number in its low 12 bits and _os_cpu_number()
/// reads it to pick a per-CPU slot (libmalloc's magazines, libdispatch). With the TSD base there the slot index would
/// be garbage, so those reads become `mov xN, #0`: every thread says CPU 0, which is always a valid slot (the number is
/// only a hint). A write of TPIDR_EL0 would destroy the TSD base and becomes a nop.
///
/// Each word is classified by its original value, so one pass is right; a second pass over the same page is not (it
/// would zero the TSD reads): the kernel fixes a page once, when it is first entered executable, and only pages of
/// code. A host with no seccomp (qemu-user) cannot trap a task's `svc`; there ([`TEXT_FIXUP_SVC`] set) `svc #0x80` also becomes
/// [`SVC_MARK`], which the task runner reports as the system call it stands for.
pub fn text_fixup(text: &mut [u32]) -> u32 {
    text_fixup_with(text, TEXT_FIXUP_NON_PAC.load(Ordering::Relaxed))
}

/// `MH_MAGIC_64` and `CPU_TYPE_ARM64`: the first two words of an arm64/arm64e Mach-O header.
const MH_MAGIC_64: u32 = 0xfeed_facf;
const CPU_TYPE_ARM64: u32 = 0x0100_000c;
/// `MH_DYLIB` (`mach_header_64.filetype`, word 3).
pub const MH_DYLIB: u32 = 6;
/// `MH_DYLIB_IN_CACHE` (bit 31 of `mach_header_64.flags`, word 6): set on every dylib inside Apple's dyld shared cache.
pub const MH_DYLIB_IN_CACHE: u32 = 0x8000_0000;

/// Whether `text` (one kernel page of code) begins with an arm64 Mach-O header.
///
/// For standalone executables/dylibs (`!is_dsc_dylib_header_page`), XNU's `exec` (`parse_machfile`, LC_CODE_SIGNATURE:
/// "validating initial pages", `cs_validate_range`) reads the header page with `read()` from RAM and hashes it without
/// `0025`'s `hosted_text_original()`, so a word changed in it fails the hash (`EBADEXEC` / lost `CS_VALID`).
///
/// Dyld shared-cache dylibs (`MH_DYLIB` + `MH_DYLIB_IN_CACHE`) are NEVER passed to `exec` (validated only through
/// `vm_page_validate_cs_mapped_slow` -> `hosted_text_original()`), and hot code such as `objc_msgSend` (`libobjc.A.dylib`
/// and `libobjcMsgSend*.dylib` at `+0x800`) and syscall stubs (`libsystem_kernel.dylib` at `+0x720`) live on page 0 right
/// after `32 + sizeofcmds`. Use [`dsc_dylib_header_end_word`] to preserve the Mach-O header and load commands while
/// lowering executable code after them.
#[inline]
pub fn is_macho_header_page(text: &[u32]) -> bool {
    text.len() >= 2 && text[0] == MH_MAGIC_64 && text[1] == CPU_TYPE_ARM64
}

/// Whether `text` begins with a dyld shared-cache dylib Mach-O header (`MH_MAGIC_64`, `CPU_TYPE_ARM64`, `MH_DYLIB`,
/// `MH_DYLIB_IN_CACHE`).
#[inline]
pub fn is_dsc_dylib_header_page(text: &[u32]) -> bool {
    is_macho_header_page(text) && text.len() >= 7 && text[3] == MH_DYLIB && (text[6] & MH_DYLIB_IN_CACHE) != 0
}

/// For a dyld shared-cache dylib header page ([`is_dsc_dylib_header_page`]), returns the first 32-bit word index past
/// `mach_header_64` and its load commands (`(32 + sizeofcmds).div_ceil(4)`, clamped to `text.len()`). Words below this
/// index are header metadata read by `dyld`/`libobjc`/`dladdr` and must stay intact; words at or above it are executable
/// `__TEXT` safe to lower on non-PAC hosts. Returns `None` for any other page.
#[inline]
pub fn dsc_dylib_header_end_word(text: &[u32]) -> Option<usize> {
    if !is_dsc_dylib_header_page(text) {
        return None;
    }
    let sizeofcmds = u64::from(text[5]);
    let end_bytes = 32u64.saturating_add(sizeofcmds);
    Some(end_bytes.div_ceil(4).min(text.len() as u64) as usize)
}

/// The page `exec` hashes the header range in: the hosted kernels' page (4 KiB). `parse_machfile` reads
/// `round_page(32 + sizeofcmds)` bytes with `vn_rdwr` and `cs_validate_range` checks them one kernel page at a time
/// against the native 4 KiB hash cache (`CONFIG_XNU_NATIVE_CS_HASH_CACHE`, `cs_validate_hash`: `PAGE_SHIFT == 12`
/// with a 16 KiB code directory). A page of the file past that is never hashed by exec, only at its fault, through
/// `0025`'s `hosted_text_original()`.
pub const EXEC_HASH_PAGE_BYTES: u64 = 4 << 10;

/// How far back from a mapped page a header can be whose hashed range still covers it: 64 KiB of load commands.
pub const MAX_SIGNED_HEADER_PAGES: u64 = 16;

/// The bytes from the start of a Mach-O file that exec hashes again at every exec, for a page that begins with an
/// arm64 Mach-O header ([`is_macho_header_page`]): the header and its load commands (`32 + sizeofcmds`), rounded up
/// to a whole kernel page ([`EXEC_HASH_PAGE_BYTES`]); `None` for any other page.
///
/// [`is_macho_header_page`] alone kept only the first 4 KiB page: a daemon whose load commands run past it has its
/// `__text` begin in the second page (24A446's usermanagerd: sizeofcmds 4416, `__text` at file offset 4520; keybagd:
/// 4320, 4520 -> 4416), which the non-PAC rewrites changed after its first run. Every later exec then found the
/// header range's hash wrong: the binary lost `CS_VALID` (AMFI's `vc: 0`, `Launch Constraint Violation ...
/// in-tc-with-constraint-category`) or was refused (`OS_REASON_EXEC` 1), and SpringBoard and backboardd waited forever
/// on RunningBoard, which waited on usermanagerd (the Xiaomi Mi A3, 2026-11-30).
///
/// Until 2026-12-01 this rounded up to 16 KiB (the code directory's page), which also kept the pages after the load
/// commands unrewritten: the first 8-12 KiB of every small executable's `__text` (its `__auth_stubs` `braa`, its
/// `retab`s) trapped on every execution, about 2-3.7 M in-stub traps a minute on the Mi A3 during SpringBoard's start.
pub fn macho_signed_header_bytes(text: &[u32]) -> Option<u64> {
    if !is_macho_header_page(text) || text.len() < 6 {
        return None;
    }
    let sizeofcmds = u64::from(text[5]); // mach_header_64: magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds
    let end = 32 + sizeofcmds;
    Some(end.div_ceil(EXEC_HASH_PAGE_BYTES) * EXEC_HASH_PAGE_BYTES)
}

/// The fixup of one word of user code, or `None` to leave it: the TSD rewrites (and `svc` with `svc`), and with
/// `non_pac` also [`non_pac_one_word_page_safe`]'s 1-for-1 ARMv8.0 rewrites.
#[inline]
pub fn fixup_word(orig: u32, svc: bool, non_pac: bool) -> Option<u32> {
    let (insn, rt) = (orig & 0xffff_ffe0, orig & 31);
    match insn {
        _ if svc && orig == SVC_80 => Some(SVC_MARK),
        0xd53b_d060 => Some(0xd53b_d040 | rt), // mrs xN, TPIDRRO_EL0 -> mrs xN, TPIDR_EL0
        0xd53b_d040 => Some(0xd280_0000 | rt), // mrs xN, TPIDR_EL0   -> mov xN, #0
        0xd51b_d040 => Some(NOP_INSN),         // msr TPIDR_EL0, xN   -> nop
        _ if non_pac => non_pac_one_word_page_safe(orig),
        _ => None,
    }
}

/// [`text_fixup`] with the non-PAC rewrites chosen by the caller. A standalone Mach-O header page never gets them
/// ([`is_macho_header_page`] without [`is_dsc_dylib_header_page`]: exec would refuse the binary with `EBADEXEC`); its
/// PAC/LSE/RCpc words trap and are emulated instead. A dyld shared-cache dylib header page (`MH_DYLIB_IN_CACHE`) keeps
/// its Mach-O header and load commands (`0..dsc_dylib_header_end_word`) untouched and lowers executable code after them.
/// Without `non_pac` (every hardware-PAC host, e.g. the Galaxy S24 Ultra) nothing changes.
pub fn text_fixup_with(text: &mut [u32], non_pac: bool) -> u32 {
    let svc = TEXT_FIXUP_SVC.load(Ordering::Relaxed);
    if !non_pac {
        let mut count = 0;
        for word in text.iter_mut() {
            if let Some(repl) = fixup_word(*word, svc, false) {
                *word = repl;
                count += 1;
            }
        }
        return count;
    }
    if let Some(code_start) = dsc_dylib_header_end_word(text) {
        let mut count = 0;
        for word in text.iter_mut().skip(code_start) {
            if let Some(repl) = fixup_word(*word, svc, true) {
                *word = repl;
                count += 1;
            }
        }
        return count;
    }
    let allow_non_pac = !is_macho_header_page(text);
    let mut count = 0;
    for word in text.iter_mut() {
        if let Some(repl) = fixup_word(*word, svc, allow_non_pac) {
            *word = repl;
            count += 1;
        }
    }
    count
}

#[cfg(test)]
mod tests {
    use super::*;

    // test_xnuhost.c test_insn
    #[test]
    fn mem() {
        let m = decode_mem(0xb940_0001).unwrap(); // ldr w1, [x0]
        assert!(m.load && m.size == 4 && m.rt == 1 && m.rn == 0 && !m.sign_extend && !m.writeback);
        let m = decode_mem(0xf900_0462).unwrap(); // str x2, [x3, #8]
        assert!(!m.load && m.size == 8 && m.rt == 2 && m.rn == 3);
        let m = decode_mem(0x3866_68a4).unwrap(); // ldrb w4, [x5, x6]
        assert!(m.load && m.size == 1 && m.rt == 4);
        let m = decode_mem(0xb880_4507).unwrap(); // ldrsw x7, [x8], #4
        assert!(m.load && m.size == 4 && m.sign_extend && m.to64 && m.writeback && m.offset == 4 && m.rn == 8);
        let m = decode_mem(0x381f_fc20).unwrap(); // strb w0, [x1, #-1]!
        assert!(!m.load && m.size == 1 && m.writeback && m.offset == -1 && m.rn == 1);
        let m = decode_mem(0xa900_0801).unwrap(); // stp x1, x2, [x0]
        assert!(!m.load && m.pair && m.size == 8 && m.rt == 1 && m.rt2 == 2);
        let m = decode_mem(0x29c1_1003).unwrap(); // ldp w3, w4, [x0, #8]!
        assert!(m.load && m.pair && m.size == 4 && m.rt2 == 4 && m.writeback && m.offset == 8);
        let m = decode_mem(0x7940_0020).unwrap(); // ldrh w0, [x1]
        assert!(m.load && m.size == 2);
        assert!(decode_mem(0x3dc0_0000).is_none()); // ldr q0, [x0]
        assert!(decode_mem(0xf980_0000).is_none()); // prfm
        assert!(decode_mem(0x8b01_0000).is_none()); // add
    }

    #[test]
    fn sys() {
        let s = decode_sys(0xd538_d080).unwrap(); // mrs x0, tpidr_el1
        assert!(s.read && s.key() == sysreg(3, 0, 13, 0, 4) && s.rt == 0);
        let s = decode_sys(0xd51b_4223).unwrap(); // msr daif, x3
        assert!(!s.read && s.key() == sysreg(3, 3, 4, 2, 1) && s.rt == 3);
        assert!(decode_sys(0xd503_201f).is_none()); // nop
    }

    #[test]
    fn fixup() {
        // two TPIDRRO reads, a TPIDR read (iOS's CPU number), a TPIDRRO write (left alone), a TPIDR write
        let mut text = [0xd53b_d060, 0xd53b_d07e, 0xd53b_d043, 0xd51b_d060, 0xd51b_d049];
        assert_eq!(text_fixup(&mut text), 4);
        assert_eq!(text, [0xd53b_d040, 0xd53b_d05e, 0xd280_0003, 0xd51b_d060, 0xd503_201f]);
        // (the only test that sets the switch: the one above runs without svc words)
        let mut svc = [SVC_80, 0xd400_0001];
        TEXT_FIXUP_SVC.store(true, Ordering::Relaxed);
        let n = text_fixup(&mut svc);
        TEXT_FIXUP_SVC.store(false, Ordering::Relaxed);
        assert_eq!(n, 1);
        assert_eq!(svc, [SVC_MARK, 0xd400_0001]);
    }

    #[test]
    fn extend() {
        let ldrsw = decode_mem(0xb880_4507).unwrap();
        assert_eq!(ldrsw.extend(0xf00d_feed), 0xffff_ffff_f00d_feed);
        let ldr = decode_mem(0xb940_0001).unwrap();
        assert_eq!(ldr.extend(0xf00d_feed), 0xf00d_feed);
    }

    #[test]
    fn non_pac_one_word_rewrites() {
        // DP1 PAC/AUT/XPAC -> NOP
        assert_eq!(non_pac_one_word(0xdac1_0c11), Some(NOP_INSN)); // pacdb x17, x0
        assert_eq!(non_pac_one_word(0xdac1_47f1), Some(NOP_INSN)); // xpacd x17
                                                                   // PACGA x2, x0, x1 -> mov x2, #0
        assert_eq!(non_pac_one_word(0x9ac1_3002), Some(0xd280_0002));
        // RETAA / RETAB -> RET
        assert_eq!(non_pac_one_word(0xd65f_0bff), Some(RET_INSN));
        assert_eq!(non_pac_one_word(0xd65f_0fff), Some(RET_INSN));
        // BRAAZ x16 -> BR x16; BLRAA x16, x17 -> BLR x16
        assert_eq!(non_pac_one_word(0xd61f_0a1f), Some(0xd61f_0200));
        assert_eq!(non_pac_one_word(0xd73f_0a11), Some(0xd63f_0200));
        // LDRAA x0, [x1, #16] -> LDR x0, [x1, #16]; LDRAA x9, [x8, #56]! -> LDR x9, [x8, #56]!
        assert_eq!(non_pac_one_word(0xf820_2420), Some(0xf940_0820));
        assert_eq!(non_pac_one_word(0xf820_7d09), Some(0xf843_8d09));
        // LDAPR x0, [x1] -> LDAR x0, [x1]
        assert_eq!(non_pac_one_word(0xf8bf_c020), Some(0xc8df_fc20));
        // LDLAR x0, [x1] -> LDAR x0, [x1]; STLLR x0, [x1] -> STLR x0, [x1]
        assert_eq!(non_pac_one_word(0xc8df_7c20), Some(0xc8df_fc20));
        assert_eq!(non_pac_one_word(0xc89f_7c20), Some(0xc89f_fc20));
        // DC CVAP x0 -> DC CVAC x0; msr DIT, #1 -> NOP; mrs x3, DIT -> mov x3, #0
        assert_eq!(non_pac_one_word(0xd50b_7c20), Some(0xd50b_7a20));
        assert_eq!(non_pac_one_word(0xd503_415f), Some(NOP_INSN));
        assert_eq!(non_pac_one_word(0xd53b_42a3), Some(0xd280_0003));
        // Ordinary instructions untouched
        assert_eq!(non_pac_one_word(NOP_INSN), None);
        assert_eq!(non_pac_one_word(0xb940_0001), None);
        // Page-safe subset leaves LDRAA/PACGA untouched to prevent 1-in-1024 collisions on __TEXT,__const tables
        assert_eq!(non_pac_one_word_page_safe(0xf820_2420), None);
        assert_eq!(non_pac_one_word_page_safe(0x9ac1_3002), None);
        // text_fixup applies non_pac_one_word_page_safe only when TEXT_FIXUP_NON_PAC is set
        let mut page = [0xd65f_0bff, 0xf8bf_c020, 0xd53b_d060, 0xf820_2420];
        TEXT_FIXUP_NON_PAC.store(true, Ordering::Relaxed);
        let n = text_fixup(&mut page);
        TEXT_FIXUP_NON_PAC.store(false, Ordering::Relaxed);
        assert_eq!(n, 3);
        assert_eq!(page, [RET_INSN, 0xc8df_fc20, 0xd53b_d040, 0xf820_2420]);
    }

    #[test]
    fn macho_header_page_keeps_its_signed_words() {
        // A small executable's first page: the header, then __text with a RETAA, an LDAPR and a TPIDRRO read. exec
        // hashes this page again from RAM (EBADEXEC if it changed): only the TSD fixup, which every host makes.
        let mut page = [0xfeed_facf, 0x0100_000c, 0x8000_0002, 0xd65f_0bff, 0xf8bf_c020, 0xd53b_d060];
        assert!(is_macho_header_page(&page));
        assert_eq!(text_fixup_with(&mut page, true), 1);
        assert_eq!(page, [0xfeed_facf, 0x0100_000c, 0x8000_0002, 0xd65f_0bff, 0xf8bf_c020, 0xd53b_d040]);
        // Any other page of code gets the 1-for-1 rewrites; without non_pac (hardware PAC) it never does.
        let mut code = [0xd65f_0bff, 0xf8bf_c020, 0xd51b_d040];
        assert!(!is_macho_header_page(&code));
        let mut plain = code;
        assert_eq!(text_fixup_with(&mut plain, false), 1);
        assert_eq!(plain, [0xd65f_0bff, 0xf8bf_c020, NOP_INSN]);
        assert_eq!(text_fixup_with(&mut code, true), 3);
        assert_eq!(code, [RET_INSN, 0xc8df_fc20, NOP_INSN]);
        // An x86-64 or 32-bit header is not ours to skip
        assert!(!is_macho_header_page(&[0xfeed_facf, 0x0100_0007]));
        assert!(!is_macho_header_page(&[0xfeed_facf]));
        assert_eq!(fixup_word(0xd400_1001, true, false), Some(SVC_MARK));
        assert_eq!(fixup_word(0xd400_1001, false, true), None);
    }

    #[test]
    fn signed_header_bytes_cover_load_commands_past_the_first_page() {
        // 24A446's usermanagerd: 31 load commands, sizeofcmds 4416 (header ends at 4448, past 4 KiB): exec reads and
        // hashes round_page(4448) = 8 KiB on the 4 KiB hosted kernel, so page 1 (where `__text` begins) is hashed too.
        let mut page = vec![0u32; 1024];
        page[..6].copy_from_slice(&[0xfeed_facf, 0x0100_000c, 0x8000_0002, 2, 31, 4416]);
        assert_eq!(macho_signed_header_bytes(&page), Some(8 << 10));
        // Load commands that fit in page 0 (the usual case): only page 0, so pages 1..3 of `__text` get lowered
        // (2026-12-01: rounding to 16 KiB kept them, 2-3.7 M in-stub traps a minute on the Mi A3).
        page[5] = 2000;
        assert_eq!(macho_signed_header_bytes(&page), Some(4 << 10));
        page[5] = 4096 - 32;
        assert_eq!(macho_signed_header_bytes(&page), Some(4 << 10));
        page[5] = 4096 - 31;
        assert_eq!(macho_signed_header_bytes(&page), Some(8 << 10));
        // 16 KiB of load commands: 5 pages.
        page[5] = 16 << 10;
        assert_eq!(macho_signed_header_bytes(&page), Some(20 << 10));
        // Not a header (code, x86-64, too short): nothing.
        assert_eq!(macho_signed_header_bytes(&[0xd65f_0bff; 8]), None);
        assert_eq!(macho_signed_header_bytes(&[0xfeed_facf, 0x0100_0007, 0, 0, 0, 8]), None);
        assert_eq!(macho_signed_header_bytes(&[0xfeed_facf, 0x0100_000c]), None);
    }

    #[test]
    fn dsc_dylib_header_page_lowers_code_after_load_commands_and_preserves_header() {
        // Synthetic dyld shared-cache dylib page 0 (like libobjc.A.dylib / libobjcMsgSend*.dylib):
        // 32-byte mach_header_64 + 32 bytes of load commands (end = 64 bytes = word 16), then __text code.
        let mut page = [0u32; 32];
        page[0] = MH_MAGIC_64;
        page[1] = CPU_TYPE_ARM64;
        page[2] = 0x8000_0002; // arm64e
        page[3] = MH_DYLIB;
        page[4] = 1; // ncmds
        page[5] = 32; // sizeofcmds -> end at byte 64 (word 16)
        page[6] = MH_DYLIB_IN_CACHE | 0x0210_0085;
        // Put PAC/TSD-looking words INSIDE the load-command region (words 8..16): must NEVER be touched!
        page[10] = 0xdac1_1950; // autda x16, x10
        page[11] = 0xd53b_d060; // mrs x0, tpidrro_el0

        // Put real __text instructions AFTER load commands (words 16..): must be lowered!
        page[16] = 0xdac1_1950; // autda x16, x10 -> nop
        page[17] = 0xd71f_0e2a; // brab x17, x10 -> br x17
        page[18] = 0xd65f_0fff; // retab -> ret
        page[19] = 0xd53b_d060; // mrs x0, tpidrro_el0 -> mrs x0, tpidr_el0

        assert!(is_dsc_dylib_header_page(&page));
        assert_eq!(dsc_dylib_header_end_word(&page), Some(16));

        // Hardware-PAC mode (non_pac = false): never touches PAC words.
        let mut hw_pac = page;
        assert_eq!(text_fixup_with(&mut hw_pac, false), 2); // only TSD words (11, 19)
        assert_eq!(hw_pac[16], 0xdac1_1950);
        assert_eq!(hw_pac[17], 0xd71f_0e2a);
        assert_eq!(hw_pac[18], 0xd65f_0fff);

        // Non-PAC mode (non_pac = true): header + load commands (0..16) stay bit-exact; code (16..) is lowered.
        let mut non_pac = page;
        assert_eq!(text_fixup_with(&mut non_pac, true), 4);
        assert_eq!(non_pac[10], 0xdac1_1950, "load command bytes must never be altered");
        assert_eq!(non_pac[11], 0xd53b_d060, "load command bytes must never be altered");
        assert_eq!(non_pac[16], NOP_INSN);
        assert_eq!(non_pac[17], 0xd61f_0220); // br x17
        assert_eq!(non_pac[18], RET_INSN);
        assert_eq!(non_pac[19], 0xd53b_d040);

        // Standalone MH_DYLIB (no MH_DYLIB_IN_CACHE) and MH_EXECUTE with bit 31 are NOT DSC dylibs.
        let mut standalone_dylib = page;
        standalone_dylib[6] &= !MH_DYLIB_IN_CACHE;
        assert!(!is_dsc_dylib_header_page(&standalone_dylib));
        assert_eq!(dsc_dylib_header_end_word(&standalone_dylib), None);

        let mut fake_exec = page;
        fake_exec[3] = 2; // MH_EXECUTE
        assert!(!is_dsc_dylib_header_page(&fake_exec));
        assert_eq!(dsc_dylib_header_end_word(&fake_exec), None);
    }
}
