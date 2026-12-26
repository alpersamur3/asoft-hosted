// SPDX-License-Identifier: MIT
//! Complete ARMv8.1–v8.4 (Apple A13) user-mode `SIGILL` software emulation fallback for ARMv8.0 hosts (e.g. Xiaomi
//! Mi A3 / SM6125 Kryo 260).
//!
//! Ported from the MIT-licensed integer/SIMD engine in `external/iOSPlus10` (`tools/laurel-a64emu/laurel_a64emu.c`),
//! which implements the Arm Architecture Reference Manual (DDI 0487) pseudocode purely in integer arithmetic without
//! touching host FP/NEON registers:
//! - AdvSIMD + remaining scalar `FEAT_FP16` (`K_V3`, `K_S3`, `K_V2`, `K_S2M`, `K_SP`, `K_ACROSS`, `K_VE`, `K_SE`,
//!   `K_VSH`, `K_SSH`, `K_VIMM`, plus scalar `FCCMP`/`FCCMPE`, `FRINT*`, `FCVT{N,P,M,A}{S,U}`, fixed-point `SCVTF`/`UCVTF`/`FCVTZS`/`FCVTZU`)
//! - `FEAT_JSCVT`: `FJCVTZS` (JavaScriptCore)
//! - `FEAT_FCMA`: `FCADD`, `FCMLA` (vector and by-element, libBLAS)
//! - `FEAT_FHM`: `FMLAL`/`FMLAL2`/`FMLSL`/`FMLSL2` (vector and by-element)
//! - `FEAT_DotProd`: `SDOT`/`UDOT` (vector and by-element)
//! - `FEAT_RDM`: `SQRDMLAH`/`SQRDMLSH` (vector, scalar, and by-element, with `FPSR.QC` saturation)
//! - `FEAT_SHA3` / `FEAT_SHA512`: `EOR3`, `BCAX`, `XAR`, `RAX1`, `SHA512H`, `SHA512H2`, `SHA512SU0`, `SHA512SU1`
//! - `FEAT_LRCPC2` / `FEAT_LOR` / system words: `LDAPUR*`/`STLUR*`, `LDLAR*`/`STLLR*`, `MRS`/`MSR DIT`, `SB`,
//!   `MRS S3_6_C15_C1_5` (returning 0)

use super::{prepare_addr, AddrMode, EmuClass, EmuResult, MemFault, MemFaultKind, MemoryOps};
use xnuhost_abi::{XhUserState, XhVreg};

#[inline]
const fn bit(x: u32, n: u32) -> u32 {
    (x >> n) & 1
}

#[inline]
const fn bits(x: u32, hi: u32, lo: u32) -> u32 {
    (x >> lo) & ((1u32 << (hi - lo + 1)) - 1)
}

const FPCR_DN: u32 = 1 << 25;
const FPCR_FZ: u32 = 1 << 24;
const FPCR_FZ16: u32 = 1 << 19;
const FPSR_QC: u32 = 1 << 27;
const FPSR_IDC: u32 = 1 << 7;
const FPSR_IXC: u32 = 1 << 4;
const FPSR_UFC: u32 = 1 << 3;
const FPSR_OFC: u32 = 1 << 2;
const FPSR_DZC: u32 = 1 << 1;
const FPSR_IOC: u32 = 1 << 0;

// ---- Integer IEEE-754 floating-point engine (F16, F32, F64) --------------------------------------------------------

const F16: usize = 0;
const F32: usize = 1;
const F64: usize = 2;

struct FpFmt {
    n: u32,
    e: u32,
    f: u32,
    minexp: i32,
}

const FMTS: [FpFmt; 3] = [
    FpFmt { n: 16, e: 5, f: 10, minexp: -14 },
    FpFmt { n: 32, e: 8, f: 23, minexp: -126 },
    FpFmt { n: 64, e: 11, f: 52, minexp: -1022 },
];

#[derive(Clone, Copy, PartialEq, Eq, PartialOrd, Ord)]
enum FpKind {
    Zero,
    Num,
    Inf,
    QNaN,
    SNaN,
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum RMode {
    N = 0,
    P = 1,
    M = 2,
    Z = 3,
    A = 4,
}

struct Fpc {
    fpcr: u32,
    flags: u32,
}

struct Fpv {
    kind: FpKind,
    sign: u32,
    exp: i32,
    mant: u64,
}

#[inline]
const fn fp_signbit(f: usize) -> u64 {
    1u64 << (FMTS[f].n - 1)
}
#[inline]
const fn fp_absmask(f: usize) -> u64 {
    fp_signbit(f) - 1
}
#[inline]
const fn fp_expmask(f: usize) -> u64 {
    ((1u64 << FMTS[f].e) - 1) << FMTS[f].f
}
#[inline]
const fn fp_qbit(f: usize) -> u64 {
    1u64 << (FMTS[f].f - 1)
}
#[inline]
const fn fp_zero(f: usize, s: u32) -> u64 {
    if s != 0 {
        fp_signbit(f)
    } else {
        0
    }
}
#[inline]
const fn fp_inf(f: usize, s: u32) -> u64 {
    fp_zero(f, s) | fp_expmask(f)
}
#[inline]
const fn fp_defnan(f: usize) -> u64 {
    fp_expmask(f) | fp_qbit(f)
}
#[inline]
const fn fp_maxnormal(f: usize, s: u32) -> u64 {
    fp_zero(f, s) | (fp_expmask(f) - (1u64 << FMTS[f].f)) | ((1u64 << FMTS[f].f) - 1)
}
#[inline]
const fn fp_neg(f: usize, x: u64) -> u64 {
    x ^ fp_signbit(f)
}
#[inline]
const fn fp_abs(f: usize, x: u64) -> u64 {
    x & fp_absmask(f)
}
#[inline]
const fn fp_fz(f: usize, c: &Fpc) -> bool {
    (c.fpcr & if f == F16 { FPCR_FZ16 } else { FPCR_FZ }) != 0
}
#[inline]
const fn fp_rmode(c: &Fpc) -> RMode {
    match bits(c.fpcr, 23, 22) {
        1 => RMode::P,
        2 => RMode::M,
        3 => RMode::Z,
        _ => RMode::N,
    }
}

fn fp_unpack(f: usize, x: u64, c: &mut Fpc) -> Fpv {
    let fbits = FMTS[f].f;
    let frac = x & ((1u64 << fbits) - 1);
    let e = (x >> fbits) & ((1u64 << FMTS[f].e) - 1);
    let sign = ((x >> (FMTS[f].n - 1)) & 1) as u32;
    let mut exp = 0i32;
    let mut mant = 0u64;
    let kind = if e == 0 {
        if frac == 0 {
            FpKind::Zero
        } else if fp_fz(f, c) {
            if f != F16 {
                // FZ16 does not raise IDC (ARM ARM FPUnpackBase).
                c.flags |= FPSR_IDC;
            }
            FpKind::Zero
        } else {
            mant = frac;
            exp = FMTS[f].minexp - fbits as i32;
            FpKind::Num
        }
    } else if e == (1u64 << FMTS[f].e) - 1 {
        if frac == 0 {
            FpKind::Inf
        } else if (frac & fp_qbit(f)) != 0 {
            FpKind::QNaN
        } else {
            FpKind::SNaN
        }
    } else {
        mant = frac | (1u64 << fbits);
        exp = e as i32 + FMTS[f].minexp - 1 - fbits as i32;
        FpKind::Num
    };
    Fpv { kind, sign, exp, mant }
}

/// ARM ARM `FPRound`: `(-1)^s * m * 2^e`, `m != 0`. Lowest bit of `m` may carry a sticky bit.
fn fp_round(f: usize, c: &mut Fpc, s: u32, e: i32, m: u128, rm: RMode) -> u64 {
    let fbits = FMTS[f].f as i32;
    let ebits = FMTS[f].e as i32;
    let minexp = FMTS[f].minexp;
    let p = 127 - m.leading_zeros() as i32;
    let exponent = e + p;

    if fp_fz(f, c) && exponent < minexp {
        c.flags |= FPSR_UFC;
        return fp_zero(f, s);
    }
    let mut biased = (exponent - minexp + 1).max(0);
    let mut sh = p - fbits;
    if biased == 0 {
        sh += minexp - exponent;
    }
    let (mut im, half, more) = if sh <= 0 {
        ((m << (-sh) as u32) as u64, false, false)
    } else if sh >= 128 {
        (0u64, false, true)
    } else {
        let rest = m & ((1u128 << sh as u32) - 1);
        let h = 1u128 << (sh - 1) as u32;
        ((m >> sh as u32) as u64, (rest & h) != 0, (rest & (h - 1)) != 0)
    };
    let inexact = half || more;
    if biased == 0 && inexact {
        c.flags |= FPSR_UFC;
    }
    let (up, ovf_inf) = match rm {
        RMode::P => (inexact && s == 0, s == 0),
        RMode::M => (inexact && s != 0, s != 0),
        RMode::Z => (false, false),
        RMode::A => (half, true),
        RMode::N => (half && (more || (im & 1) != 0), true),
    };
    if up {
        im += 1;
        if im == (1u64 << fbits as u32) && biased == 0 {
            biased = 1;
        }
        if im == (1u64 << (fbits + 1) as u32) {
            biased += 1;
            im >>= 1;
        }
    }
    if biased >= (1 << ebits) - 1 {
        c.flags |= FPSR_OFC | FPSR_IXC;
        return if ovf_inf { fp_inf(f, s) } else { fp_maxnormal(f, s) };
    }
    if inexact {
        c.flags |= FPSR_IXC;
    }
    fp_zero(f, s) | ((biased as u64) << fbits as u32) | (im & ((1u64 << fbits as u32) - 1))
}

fn fp_nan(f: usize, kind: FpKind, mut x: u64, c: &mut Fpc) -> u64 {
    if kind == FpKind::SNaN {
        c.flags |= FPSR_IOC;
        x |= fp_qbit(f);
    }
    if (c.fpcr & FPCR_DN) != 0 {
        fp_defnan(f)
    } else {
        x
    }
}

fn fp_nans2(f: usize, a: &Fpv, b: &Fpv, x: u64, y: u64, c: &mut Fpc) -> Option<u64> {
    if a.kind == FpKind::SNaN {
        Some(fp_nan(f, FpKind::SNaN, x, c))
    } else if b.kind == FpKind::SNaN {
        Some(fp_nan(f, FpKind::SNaN, y, c))
    } else if a.kind == FpKind::QNaN {
        Some(fp_nan(f, FpKind::QNaN, x, c))
    } else if b.kind == FpKind::QNaN {
        Some(fp_nan(f, FpKind::QNaN, y, c))
    } else {
        None
    }
}

#[allow(clippy::too_many_arguments)]
fn fp_nans3(f: usize, a: &Fpv, b: &Fpv, d: &Fpv, x: u64, y: u64, z: u64, c: &mut Fpc) -> Option<u64> {
    if a.kind == FpKind::SNaN {
        Some(fp_nan(f, FpKind::SNaN, x, c))
    } else if b.kind == FpKind::SNaN {
        Some(fp_nan(f, FpKind::SNaN, y, c))
    } else if d.kind == FpKind::SNaN {
        Some(fp_nan(f, FpKind::SNaN, z, c))
    } else if a.kind == FpKind::QNaN {
        Some(fp_nan(f, FpKind::QNaN, x, c))
    } else if b.kind == FpKind::QNaN {
        Some(fp_nan(f, FpKind::QNaN, y, c))
    } else if d.kind == FpKind::QNaN {
        Some(fp_nan(f, FpKind::QNaN, z, c))
    } else {
        None
    }
}

#[inline]
fn fp_invalid(f: usize, c: &mut Fpc) -> u64 {
    c.flags |= FPSR_IOC;
    fp_defnan(f)
}

/// Exact sum of two signed values with sticky bit if bits shift past the 127-bit window.
fn add_exact(mut s1: u32, mut e1: i32, mut m1: u128, mut s2: u32, mut e2: i32, mut m2: u128) -> (u32, i32, u128) {
    if m1 == 0 {
        return (s2, e2, m2);
    }
    if m2 == 0 {
        return (s1, e1, m1);
    }
    let l1 = m1.leading_zeros() as i32 - 1;
    let l2 = m2.leading_zeros() as i32 - 1;
    if l1 > 0 {
        m1 <<= l1 as u32;
        e1 -= l1;
    }
    if l2 > 0 {
        m2 <<= l2 as u32;
        e2 -= l2;
    }
    if e1 < e2 || (e1 == e2 && m1 < m2) {
        std::mem::swap(&mut s1, &mut s2);
        std::mem::swap(&mut e1, &mut e2);
        std::mem::swap(&mut m1, &mut m2);
    }
    let d = e1 - e2;
    if d >= 127 {
        m2 = 1;
    } else if d > 0 {
        let lost = m2 & ((1u128 << d as u32) - 1);
        m2 >>= d as u32;
        if lost != 0 {
            m2 |= 1;
        }
    }
    let rm = if s1 == s2 { m1 + m2 } else { m1 - m2 };
    (s1, e1, rm)
}

fn fp_addsub(f: usize, x: u64, y: u64, sub: bool, c: &mut Fpc) -> u64 {
    let a = fp_unpack(f, x, c);
    let mut b = fp_unpack(f, y, c);
    if let Some(r) = fp_nans2(f, &a, &b, x, y, c) {
        return r;
    }
    if sub {
        b.sign ^= 1;
    }
    if a.kind == FpKind::Inf && b.kind == FpKind::Inf && a.sign != b.sign {
        return fp_invalid(f, c);
    }
    if a.kind == FpKind::Inf {
        return fp_inf(f, a.sign);
    }
    if b.kind == FpKind::Inf {
        return fp_inf(f, b.sign);
    }
    if a.kind == FpKind::Zero && b.kind == FpKind::Zero && a.sign == b.sign {
        return fp_zero(f, a.sign);
    }
    let (rs, re, rm) = add_exact(a.sign, a.exp, u128::from(a.mant), b.sign, b.exp, u128::from(b.mant));
    if rm == 0 {
        return fp_zero(f, u32::from(fp_rmode(c) == RMode::M));
    }
    let mode = fp_rmode(c);
    fp_round(f, c, rs, re, rm, mode)
}

fn fp_mul(f: usize, x: u64, y: u64, mulx: bool, c: &mut Fpc) -> u64 {
    let a = fp_unpack(f, x, c);
    let b = fp_unpack(f, y, c);
    if let Some(r) = fp_nans2(f, &a, &b, x, y, c) {
        return r;
    }
    let s = a.sign ^ b.sign;
    if (a.kind == FpKind::Inf && b.kind == FpKind::Zero) || (a.kind == FpKind::Zero && b.kind == FpKind::Inf) {
        if mulx {
            // FPTwo(sign)
            return fp_zero(f, s) | ((1u64 << (FMTS[f].e - 1)) << FMTS[f].f);
        }
        return fp_invalid(f, c);
    }
    if a.kind == FpKind::Inf || b.kind == FpKind::Inf {
        return fp_inf(f, s);
    }
    if a.kind == FpKind::Zero || b.kind == FpKind::Zero {
        return fp_zero(f, s);
    }
    let mode = fp_rmode(c);
    fp_round(f, c, s, a.exp + b.exp, u128::from(a.mant) * u128::from(b.mant), mode)
}

/// Fused `d + n * m`.
fn fp_muladd(f: usize, d: u64, n: u64, m: u64, c: &mut Fpc) -> u64 {
    let a = fp_unpack(f, d, c);
    let x = fp_unpack(f, n, c);
    let y = fp_unpack(f, m, c);
    let infzero =
        (x.kind == FpKind::Inf && y.kind == FpKind::Zero) || (x.kind == FpKind::Zero && y.kind == FpKind::Inf);
    let nan_res = fp_nans3(f, &a, &x, &y, d, n, m, c);
    if a.kind == FpKind::QNaN && infzero {
        return fp_invalid(f, c);
    }
    if let Some(r) = nan_res {
        return r;
    }
    let sp = x.sign ^ y.sign;
    let infp = x.kind == FpKind::Inf || y.kind == FpKind::Inf;
    let zerop = x.kind == FpKind::Zero || y.kind == FpKind::Zero;
    if infzero || (a.kind == FpKind::Inf && infp && a.sign != sp) {
        return fp_invalid(f, c);
    }
    if a.kind == FpKind::Inf {
        return fp_inf(f, a.sign);
    }
    if infp {
        return fp_inf(f, sp);
    }
    if a.kind == FpKind::Zero && zerop && a.sign == sp {
        return fp_zero(f, a.sign);
    }
    let prod = if zerop { 0u128 } else { u128::from(x.mant) * u128::from(y.mant) };
    let (rs, re, rm) = add_exact(a.sign, a.exp, u128::from(a.mant), sp, x.exp + y.exp, prod);
    if rm == 0 {
        return fp_zero(f, u32::from(fp_rmode(c) == RMode::M));
    }
    let mode = fp_rmode(c);
    fp_round(f, c, rs, re, rm, mode)
}

fn fp_div(f: usize, x: u64, y: u64, c: &mut Fpc) -> u64 {
    let a = fp_unpack(f, x, c);
    let b = fp_unpack(f, y, c);
    if let Some(r) = fp_nans2(f, &a, &b, x, y, c) {
        return r;
    }
    let s = a.sign ^ b.sign;
    if (a.kind == FpKind::Inf && b.kind == FpKind::Inf) || (a.kind == FpKind::Zero && b.kind == FpKind::Zero) {
        return fp_invalid(f, c);
    }
    if a.kind == FpKind::Inf || b.kind == FpKind::Zero {
        if a.kind != FpKind::Inf {
            c.flags |= FPSR_DZC;
        }
        return fp_inf(f, s);
    }
    if a.kind == FpKind::Zero || b.kind == FpKind::Inf {
        return fp_zero(f, s);
    }
    let sa = a.mant.leading_zeros() as i32;
    let sb = b.mant.leading_zeros() as i32;
    let mut rem = u128::from(a.mant << sa as u32);
    let den = u128::from(b.mant << sb as u32);
    let mut q = 0u64;
    for _ in 0..64 {
        q <<= 1;
        if rem >= den {
            rem -= den;
            q |= 1;
        }
        rem <<= 1;
    }
    let mode = fp_rmode(c);
    fp_round(f, c, s, a.exp - sa - b.exp + sb - 64, (u128::from(q) << 1) | u128::from(rem != 0), mode)
}

fn fp_sqrt(f: usize, x: u64, c: &mut Fpc) -> u64 {
    let a = fp_unpack(f, x, c);
    if a.kind >= FpKind::QNaN {
        return fp_nan(f, a.kind, x, c);
    }
    if a.kind == FpKind::Zero {
        return fp_zero(f, a.sign);
    }
    if a.sign != 0 {
        return fp_invalid(f, c);
    }
    if a.kind == FpKind::Inf {
        return fp_inf(f, 0);
    }
    let mut big_m = u128::from(a.mant);
    let mut e = a.exp;
    let l = big_m.leading_zeros() as i32 - 2;
    big_m <<= l as u32;
    e -= l;
    if (e & 1) != 0 {
        big_m >>= 1;
        e += 1;
    }
    let mut root = 0u128;
    let mut bit_pos = 1u128 << 124;
    while bit_pos > big_m {
        bit_pos >>= 2;
    }
    while bit_pos != 0 {
        if big_m >= root + bit_pos {
            big_m -= root + bit_pos;
            root = (root >> 1) + bit_pos;
        } else {
            root >>= 1;
        }
        bit_pos >>= 2;
    }
    let mode = fp_rmode(c);
    fp_round(f, c, 0, e / 2 - 1, (root << 1) | u128::from(big_m != 0), mode)
}

fn fp_cmpval(a: &Fpv, b: &Fpv) -> i32 {
    let za = a.kind == FpKind::Zero;
    let zb = b.kind == FpKind::Zero;
    if za && zb {
        return 0;
    }
    if a.kind == FpKind::Inf && b.kind == FpKind::Inf && a.sign == b.sign {
        return 0;
    }
    if za {
        return if b.sign != 0 { 1 } else { -1 };
    }
    if zb {
        return if a.sign != 0 { -1 } else { 1 };
    }
    if a.sign != b.sign {
        return if a.sign != 0 { -1 } else { 1 };
    }
    let r = if a.kind == FpKind::Inf {
        1
    } else if b.kind == FpKind::Inf {
        -1
    } else {
        let la = a.mant.leading_zeros() as i32;
        let lb = b.mant.leading_zeros() as i32;
        let ea = a.exp - la;
        let eb = b.exp - lb;
        let ma = a.mant << la as u32;
        let mb = b.mant << lb as u32;
        if ea != eb {
            if ea > eb {
                1
            } else {
                -1
            }
        } else {
            match ma.cmp(&mb) {
                std::cmp::Ordering::Equal => 0,
                std::cmp::Ordering::Greater => 1,
                std::cmp::Ordering::Less => -1,
            }
        }
    };
    if a.sign != 0 {
        -r
    } else {
        r
    }
}

fn fp_compare(f: usize, x: u64, y: u64, signal: bool, c: &mut Fpc) -> u32 {
    let a = fp_unpack(f, x, c);
    let b = fp_unpack(f, y, c);
    if a.kind >= FpKind::QNaN || b.kind >= FpKind::QNaN {
        if a.kind == FpKind::SNaN || b.kind == FpKind::SNaN || signal {
            c.flags |= FPSR_IOC;
        }
        return 0x3;
    }
    let r = fp_cmpval(&a, &b);
    if r == 0 {
        0x6
    } else if r < 0 {
        0x8
    } else {
        0x2
    }
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum CmpKind {
    Eq,
    Ge,
    Gt,
}

fn fp_cmpq(f: usize, x: u64, y: u64, kind: CmpKind, c: &mut Fpc) -> bool {
    let a = fp_unpack(f, x, c);
    let b = fp_unpack(f, y, c);
    if a.kind >= FpKind::QNaN || b.kind >= FpKind::QNaN {
        if kind != CmpKind::Eq || a.kind == FpKind::SNaN || b.kind == FpKind::SNaN {
            c.flags |= FPSR_IOC;
        }
        return false;
    }
    let r = fp_cmpval(&a, &b);
    match kind {
        CmpKind::Eq => r == 0,
        CmpKind::Ge => r >= 0,
        CmpKind::Gt => r > 0,
    }
}

fn fp_maxmin(f: usize, x: u64, y: u64, ismax: bool, c: &mut Fpc) -> u64 {
    let a = fp_unpack(f, x, c);
    let b = fp_unpack(f, y, c);
    if let Some(r) = fp_nans2(f, &a, &b, x, y, c) {
        return r;
    }
    let cmp = fp_cmpval(&a, &b);
    let first = if ismax { cmp > 0 } else { cmp < 0 };
    let (w, raw) = if first { (&a, x) } else { (&b, y) };
    if w.kind == FpKind::Inf {
        return fp_inf(f, w.sign);
    }
    if w.kind == FpKind::Zero {
        return fp_zero(f, if ismax { a.sign & b.sign } else { a.sign | b.sign });
    }
    raw
}

fn fp_maxminnum(f: usize, mut x: u64, mut y: u64, ismax: bool, c: &mut Fpc) -> u64 {
    let a = fp_unpack(f, x, c);
    let b = fp_unpack(f, y, c);
    if a.kind == FpKind::QNaN && b.kind != FpKind::QNaN {
        x = fp_inf(f, u32::from(ismax));
    } else if a.kind != FpKind::QNaN && b.kind == FpKind::QNaN {
        y = fp_inf(f, u32::from(ismax));
    }
    fp_maxmin(f, x, y, ismax, c)
}

fn round_mag(s: u32, exp: i32, mant: u64, rm: RMode) -> (u128, bool) {
    if exp >= 0 {
        let im = if exp >= 72 { 1u128 << 125 } else { u128::from(mant) << exp as u32 };
        return (im, false);
    }
    let sh = -exp;
    let (im, half, more) = if sh >= 65 {
        (0u128, false, true)
    } else if sh == 64 {
        (0u128, (mant >> 63) != 0, (mant << 1) != 0)
    } else {
        let rest = mant & ((1u64 << sh as u32) - 1);
        let h = 1u64 << (sh - 1) as u32;
        (u128::from(mant >> sh as u32), (rest & h) != 0, (rest & (h - 1)) != 0)
    };
    let inexact = half || more;
    let up = match rm {
        RMode::P => inexact && s == 0,
        RMode::M => inexact && s != 0,
        RMode::Z => false,
        RMode::A => half,
        RMode::N => half && (more || (im & 1) != 0),
    };
    (im + u128::from(up), inexact)
}

fn fp_roundint(f: usize, x: u64, rm: RMode, exact: bool, c: &mut Fpc) -> u64 {
    let a = fp_unpack(f, x, c);
    if a.kind >= FpKind::QNaN {
        return fp_nan(f, a.kind, x, c);
    }
    if a.kind == FpKind::Inf {
        return fp_inf(f, a.sign);
    }
    if a.kind == FpKind::Zero {
        return fp_zero(f, a.sign);
    }
    let (im, inexact) = round_mag(a.sign, a.exp, a.mant, rm);
    let r = if im == 0 { fp_zero(f, a.sign) } else { fp_round(f, c, a.sign, 0, im, RMode::Z) };
    if inexact && exact {
        c.flags |= FPSR_IXC;
    }
    r
}

fn fp_tofixed(f: usize, x: u64, fbits: i32, uns: bool, rm: RMode, m_bits: u32, c: &mut Fpc) -> u64 {
    let a = fp_unpack(f, x, c);
    let maxs = (1u64 << (m_bits - 1)) - 1;
    let mask = if m_bits == 64 { u64::MAX } else { (1u64 << m_bits) - 1 };
    if a.kind >= FpKind::QNaN {
        c.flags |= FPSR_IOC;
        return 0;
    }
    if a.kind == FpKind::Inf {
        c.flags |= FPSR_IOC;
        if a.sign != 0 {
            return if uns { 0 } else { maxs + 1 };
        }
        return if uns { mask } else { maxs };
    }
    if a.kind == FpKind::Zero {
        return 0;
    }
    let (im, inexact) = round_mag(a.sign, a.exp + fbits, a.mant, rm);
    if a.sign != 0 {
        if im != 0 && (uns || im > u128::from(maxs) + 1) {
            c.flags |= FPSR_IOC;
            return if uns { 0 } else { maxs + 1 };
        }
    } else if im > u128::from(if uns { mask } else { maxs }) {
        c.flags |= FPSR_IOC;
        return if uns { mask } else { maxs };
    }
    if inexact {
        c.flags |= FPSR_IXC;
    }
    let res = if a.sign != 0 { 0u64.wrapping_sub(im as u64) } else { im as u64 };
    res & mask
}

fn fp_fromfixed(f: usize, mut v: u64, m_bits: u32, fbits: i32, uns: bool, c: &mut Fpc) -> u64 {
    let mut s = 0u32;
    if m_bits < 64 {
        v &= (1u64 << m_bits) - 1;
    }
    if !uns && ((v >> (m_bits - 1)) & 1) != 0 {
        s = 1;
        v = if m_bits == 64 { 0u64.wrapping_sub(v) } else { (1u64 << m_bits).wrapping_sub(v) };
    }
    if v == 0 {
        return 0;
    }
    let mode = fp_rmode(c);
    fp_round(f, c, s, -fbits, u128::from(v), mode)
}

fn recip_estimate(mut a: u32) -> u32 {
    a = a * 2 + 1;
    let b = (1u32 << 19) / a;
    b.div_ceil(2)
}

fn rsqrt_estimate(mut a: u32) -> u32 {
    if a < 256 {
        a = a * 2 + 1;
    } else {
        a = (a >> 1) << 1;
        a = (a + 1) * 2;
    }
    let mut b = 512u32;
    while u64::from(a) * u64::from(b + 1) * u64::from(b + 1) < (1u64 << 28) {
        b += 1;
    }
    b.div_ceil(2)
}

fn fp_recpe16(x: u64, c: &mut Fpc) -> u64 {
    let a = fp_unpack(F16, x, c);
    if a.kind >= FpKind::QNaN {
        return fp_nan(F16, a.kind, x, c);
    }
    if a.kind == FpKind::Inf {
        return fp_zero(F16, a.sign);
    }
    if a.kind == FpKind::Zero {
        c.flags |= FPSR_DZC;
        return fp_inf(F16, a.sign);
    }
    let mag = fp_abs(F16, x);
    if mag < 0x0100 {
        let rm = fp_rmode(c);
        let inf = rm == RMode::N || (rm == RMode::P && a.sign == 0) || (rm == RMode::M && a.sign != 0);
        c.flags |= FPSR_OFC | FPSR_IXC;
        return if inf { fp_inf(F16, a.sign) } else { fp_maxnormal(F16, a.sign) };
    }
    if fp_fz(F16, c) && mag >= 0x7400 {
        c.flags |= FPSR_UFC;
        return fp_zero(F16, a.sign);
    }
    let mut frac = (x & 0x3ff) << 42;
    let mut e = ((x >> 10) & 0x1f) as i32;
    if e == 0 {
        if ((frac >> 51) & 1) == 0 {
            e = -1;
            frac = (frac & ((1u64 << 50) - 1)) << 2;
        } else {
            frac = (frac & ((1u64 << 51) - 1)) << 1;
        }
    }
    let scaled = 0x100u32 | (((frac >> 44) & 0xff) as u32);
    let mut re = 29 - e;
    let est = recip_estimate(scaled);
    let mut rf = u64::from(est & 0xff) << 44;
    if re == 0 {
        rf = (1u64 << 51) | (rf >> 1);
    } else if re == -1 {
        rf = (1u64 << 50) | (rf >> 2);
        re = 0;
    }
    fp_zero(F16, a.sign) | (((re as u64) & 0x1f) << 10) | ((rf >> 42) & 0x3ff)
}

fn fp_rsqrte16(x: u64, c: &mut Fpc) -> u64 {
    let a = fp_unpack(F16, x, c);
    if a.kind >= FpKind::QNaN {
        return fp_nan(F16, a.kind, x, c);
    }
    if a.kind == FpKind::Zero {
        c.flags |= FPSR_DZC;
        return fp_inf(F16, a.sign);
    }
    if a.sign != 0 {
        return fp_invalid(F16, c);
    }
    if a.kind == FpKind::Inf {
        return 0;
    }
    let mut frac = (x & 0x3ff) << 42;
    let mut e = ((x >> 10) & 0x1f) as i32;
    if e == 0 {
        while ((frac >> 51) & 1) == 0 {
            frac = (frac & ((1u64 << 51) - 1)) << 1;
            e -= 1;
        }
        frac = (frac & ((1u64 << 51) - 1)) << 1;
    }
    let scaled =
        if (e & 1) == 0 { 0x100u32 | (((frac >> 44) & 0xff) as u32) } else { 0x80u32 | (((frac >> 45) & 0x7f) as u32) };
    let d = 44 - e;
    let re = if d >= 0 { d / 2 } else { -((-d + 1) / 2) };
    let est = rsqrt_estimate(scaled);
    (((re as u64) & 0x1f) << 10) | (u64::from(est & 0xff) << 2)
}

fn fp_recpx16(x: u64, c: &mut Fpc) -> u64 {
    let a = fp_unpack(F16, x, c);
    if a.kind >= FpKind::QNaN {
        return fp_nan(F16, a.kind, x, c);
    }
    let e = (x >> 10) & 0x1f;
    if a.kind == FpKind::Zero || e == 0 {
        return fp_zero(F16, a.sign) | (0x1eu64 << 10);
    }
    fp_zero(F16, a.sign) | (((!e) & 0x1f) << 10)
}

fn fp_step(f: usize, mut x: u64, y: u64, is_rsqrt: bool, c: &mut Fpc) -> u64 {
    x = fp_neg(f, x);
    let a = fp_unpack(f, x, c);
    let b = fp_unpack(f, y, c);
    if let Some(r) = fp_nans2(f, &a, &b, x, y, c) {
        return r;
    }
    let bias = (1u64 << (FMTS[f].e - 1)) - 1;
    if (a.kind == FpKind::Inf && b.kind == FpKind::Zero) || (a.kind == FpKind::Zero && b.kind == FpKind::Inf) {
        if is_rsqrt {
            return (bias << FMTS[f].f) | (1u64 << (FMTS[f].f - 1)); // 1.5
        }
        return (bias + 1) << FMTS[f].f; // 2.0
    }
    let sp = a.sign ^ b.sign;
    if a.kind == FpKind::Inf || b.kind == FpKind::Inf {
        return fp_inf(f, sp);
    }
    let zerop = a.kind == FpKind::Zero || b.kind == FpKind::Zero;
    let prod = if zerop { 0u128 } else { u128::from(a.mant) * u128::from(b.mant) };
    let (rs, mut re, rm) = add_exact(0, 0, if is_rsqrt { 3 } else { 2 }, sp, a.exp + b.exp, prod);
    if rm == 0 {
        return fp_zero(f, u32::from(fp_rmode(c) == RMode::M));
    }
    if is_rsqrt {
        re -= 1;
    }
    let mode = fp_rmode(c);
    fp_round(f, c, rs, re, rm, mode)
}

/// ARM ARM `FJCVTZS`: returns `(wd, z_flag)`.
fn fp_fjcvtzs(x: u64, c: &mut Fpc) -> (u32, u32) {
    let a = fp_unpack(F64, x, c);
    if a.kind >= FpKind::QNaN || a.kind == FpKind::Inf {
        c.flags |= FPSR_IOC;
        return (0, 0);
    }
    if a.kind == FpKind::Zero {
        // -0.0 or a denormal flushed to zero is not an exact JS zero.
        let z = u32::from(a.sign == 0 && (x & ((1u64 << 52) - 1)) == 0);
        return (0, z);
    }
    let mut frac_lost = 0u64;
    let low: u64;
    let mut big = false;
    if a.exp >= 0 {
        low = if a.exp >= 64 { 0 } else { a.mant.wrapping_shl(a.exp as u32) };
        big = a.exp >= 11 || (a.mant >> (63 - a.exp) as u32) != 0;
    } else if a.exp <= -64 {
        low = 0;
        frac_lost = 1;
    } else {
        let sh = (-a.exp) as u32;
        low = a.mant >> sh;
        frac_lost = a.mant & ((1u64 << sh) - 1);
    }
    if !big {
        big = if a.sign != 0 { low > (1u64 << 31) } else { low > 0x7fff_ffff };
    }
    let r = (if a.sign != 0 { 0u64.wrapping_sub(low) } else { low }) as u32;
    let mut z = 0u32;
    if big {
        c.flags |= FPSR_IOC;
    } else if frac_lost != 0 {
        c.flags |= FPSR_IXC;
    } else {
        z = 1;
    }
    (r, z)
}

// ---- Register / lane helpers ---------------------------------------------------------------------------------------

#[inline]
fn vlane(v: XhVreg, esz_log2: u32, idx: u32) -> u64 {
    let bits_n = 8u32 << esz_log2;
    let pos = idx * bits_n;
    let word = if pos < 64 { v.lo } else { v.hi };
    let w = word >> (pos & 63);
    if bits_n == 64 {
        w
    } else {
        w & ((1u64 << bits_n) - 1)
    }
}

#[inline]
fn vset(v: &mut XhVreg, esz_log2: u32, idx: u32, val: u64) {
    let bits_n = 8u32 << esz_log2;
    let pos = idx * bits_n;
    let slot = if pos < 64 { &mut v.lo } else { &mut v.hi };
    if bits_n == 64 {
        *slot = val;
    } else {
        let sh = pos & 63;
        let m = ((1u64 << bits_n) - 1) << sh;
        *slot = (*slot & !m) | ((val << sh) & m);
    }
}

#[inline]
fn vput(s: &mut XhUserState, r: usize, lo: u64, hi: u64) {
    s.v[r] = XhVreg { lo, hi };
}

#[inline]
fn xget(s: &XhUserState, r: usize) -> u64 {
    if r == 31 {
        0
    } else {
        s.x[r]
    }
}

#[inline]
fn xset(s: &mut XhUserState, r: usize, val: u64) {
    if r != 31 {
        s.x[r] = val;
    }
}

#[inline]
fn xsp(s: &XhUserState, r: usize) -> u64 {
    if r == 31 {
        s.sp
    } else {
        s.x[r]
    }
}

#[inline]
fn cond_holds(pstate: u64, cond: u32) -> bool {
    let n = (pstate >> 31) & 1 != 0;
    let z = (pstate >> 30) & 1 != 0;
    let cf = (pstate >> 29) & 1 != 0;
    let v = (pstate >> 28) & 1 != 0;
    let base = match cond >> 1 {
        0 => z,
        1 => cf,
        2 => n,
        3 => v,
        4 => cf && !z,
        5 => n == v,
        6 => n == v && !z,
        _ => true,
    };
    if (cond & 1) != 0 && cond != 15 {
        !base
    } else {
        base
    }
}

// ---- FP16 (AdvSIMD + full scalar) ----------------------------------------------------------------------------------

#[derive(Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
enum VBin {
    Fmaxnm,
    Fmla,
    Fadd,
    Fmulx,
    Fcmeq,
    Fmax,
    Frecps,
    Fminnm,
    Fmls,
    Fsub,
    Fmin,
    Frsqrts,
    Fmaxnmp,
    Faddp,
    Fmul,
    Fcmge,
    Facge,
    Fmaxp,
    Fdiv,
    Fminnmp,
    Fabd,
    Fcmgt,
    Facgt,
    Fminp,
    Bad,
}

#[derive(Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
enum VUn {
    Frintn,
    Frintm,
    Frintp,
    Frintz,
    Frinta,
    Frintx,
    Frinti,
    Fcvtns,
    Fcvtms,
    Fcvtas,
    Fcvtps,
    Fcvtzs,
    Fcvtnu,
    Fcvtmu,
    Fcvtau,
    Fcvtpu,
    Fcvtzu,
    Scvtf,
    Ucvtf,
    Fcmgt0,
    Fcmeq0,
    Fcmlt0,
    Fcmge0,
    Fcmle0,
    Fabs,
    Fneg,
    Fsqrt,
    Frecpe,
    Frsqrte,
    Frecpx,
    Bad,
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum Fp16Kind {
    S1(u32),
    Cmp,
    Imm,
    Ccmp,
    S2(u32),
    Csel,
    Fma,
    F2i,
    I2f,
    FmovToGen,
    FmovFromGen,
    F2x,
    X2f,
    V3(VBin),
    S3(VBin),
    V2(VUn),
    S2m(VUn),
    Sp(VBin),
    Across(VBin),
    Ve(VBin),
    Se(VBin),
    Vsh(VUn),
    Ssh(VUn),
    Vimm,
}

fn bin16(op: VBin, d: u64, a: u64, b: u64, c: &mut Fpc) -> u64 {
    match op {
        VBin::Fmaxnm | VBin::Fmaxnmp => fp_maxminnum(F16, a, b, true, c),
        VBin::Fminnm | VBin::Fminnmp => fp_maxminnum(F16, a, b, false, c),
        VBin::Fmax | VBin::Fmaxp => fp_maxmin(F16, a, b, true, c),
        VBin::Fmin | VBin::Fminp => fp_maxmin(F16, a, b, false, c),
        VBin::Fmla => fp_muladd(F16, d, a, b, c),
        VBin::Fmls => fp_muladd(F16, d, fp_neg(F16, a), b, c),
        VBin::Fadd | VBin::Faddp => fp_addsub(F16, a, b, false, c),
        VBin::Fsub => fp_addsub(F16, a, b, true, c),
        VBin::Fabd => fp_abs(F16, fp_addsub(F16, a, b, true, c)),
        VBin::Fmul => fp_mul(F16, a, b, false, c),
        VBin::Fmulx => fp_mul(F16, a, b, true, c),
        VBin::Fdiv => fp_div(F16, a, b, c),
        VBin::Fcmeq => {
            if fp_cmpq(F16, a, b, CmpKind::Eq, c) {
                0xffff
            } else {
                0
            }
        }
        VBin::Fcmge => {
            if fp_cmpq(F16, a, b, CmpKind::Ge, c) {
                0xffff
            } else {
                0
            }
        }
        VBin::Fcmgt => {
            if fp_cmpq(F16, a, b, CmpKind::Gt, c) {
                0xffff
            } else {
                0
            }
        }
        VBin::Facge => {
            if fp_cmpq(F16, fp_abs(F16, a), fp_abs(F16, b), CmpKind::Ge, c) {
                0xffff
            } else {
                0
            }
        }
        VBin::Facgt => {
            if fp_cmpq(F16, fp_abs(F16, a), fp_abs(F16, b), CmpKind::Gt, c) {
                0xffff
            } else {
                0
            }
        }
        VBin::Frecps => fp_step(F16, a, b, false, c),
        VBin::Frsqrts => fp_step(F16, a, b, true, c),
        VBin::Bad => 0,
    }
}

fn un16(op: VUn, a: u64, fbits: i32, m_bits: u32, c: &mut Fpc) -> u64 {
    match op {
        VUn::Frintn => fp_roundint(F16, a, RMode::N, false, c),
        VUn::Frintm => fp_roundint(F16, a, RMode::M, false, c),
        VUn::Frintp => fp_roundint(F16, a, RMode::P, false, c),
        VUn::Frintz => fp_roundint(F16, a, RMode::Z, false, c),
        VUn::Frinta => fp_roundint(F16, a, RMode::A, false, c),
        VUn::Frintx => {
            let rm = fp_rmode(c);
            fp_roundint(F16, a, rm, true, c)
        }
        VUn::Frinti => {
            let rm = fp_rmode(c);
            fp_roundint(F16, a, rm, false, c)
        }
        VUn::Fcvtns => fp_tofixed(F16, a, fbits, false, RMode::N, m_bits, c),
        VUn::Fcvtms => fp_tofixed(F16, a, fbits, false, RMode::M, m_bits, c),
        VUn::Fcvtas => fp_tofixed(F16, a, fbits, false, RMode::A, m_bits, c),
        VUn::Fcvtps => fp_tofixed(F16, a, fbits, false, RMode::P, m_bits, c),
        VUn::Fcvtzs => fp_tofixed(F16, a, fbits, false, RMode::Z, m_bits, c),
        VUn::Fcvtnu => fp_tofixed(F16, a, fbits, true, RMode::N, m_bits, c),
        VUn::Fcvtmu => fp_tofixed(F16, a, fbits, true, RMode::M, m_bits, c),
        VUn::Fcvtau => fp_tofixed(F16, a, fbits, true, RMode::A, m_bits, c),
        VUn::Fcvtpu => fp_tofixed(F16, a, fbits, true, RMode::P, m_bits, c),
        VUn::Fcvtzu => fp_tofixed(F16, a, fbits, true, RMode::Z, m_bits, c),
        VUn::Scvtf => fp_fromfixed(F16, a, m_bits, fbits, false, c),
        VUn::Ucvtf => fp_fromfixed(F16, a, m_bits, fbits, true, c),
        VUn::Fcmgt0 => u64::from(fp_cmpq(F16, a, 0, CmpKind::Gt, c)) * 0xffff,
        VUn::Fcmeq0 => u64::from(fp_cmpq(F16, a, 0, CmpKind::Eq, c)) * 0xffff,
        VUn::Fcmlt0 => u64::from(fp_cmpq(F16, 0, a, CmpKind::Gt, c)) * 0xffff,
        VUn::Fcmge0 => u64::from(fp_cmpq(F16, a, 0, CmpKind::Ge, c)) * 0xffff,
        VUn::Fcmle0 => u64::from(fp_cmpq(F16, 0, a, CmpKind::Ge, c)) * 0xffff,
        VUn::Fabs => fp_abs(F16, a),
        VUn::Fneg => fp_neg(F16, a),
        VUn::Fsqrt => fp_sqrt(F16, a, c),
        VUn::Frecpe => fp_recpe16(a, c),
        VUn::Frsqrte => fp_rsqrte16(a, c),
        VUn::Frecpx => fp_recpx16(a, c),
        VUn::Bad => 0,
    }
}

fn dec3(u: u32, a: u32, o: u32) -> VBin {
    const T: [[VBin; 8]; 4] = [
        [VBin::Fmaxnm, VBin::Fmla, VBin::Fadd, VBin::Fmulx, VBin::Fcmeq, VBin::Bad, VBin::Fmax, VBin::Frecps],
        [VBin::Fminnm, VBin::Fmls, VBin::Fsub, VBin::Bad, VBin::Bad, VBin::Bad, VBin::Fmin, VBin::Frsqrts],
        [VBin::Fmaxnmp, VBin::Bad, VBin::Faddp, VBin::Fmul, VBin::Fcmge, VBin::Facge, VBin::Fmaxp, VBin::Fdiv],
        [VBin::Fminnmp, VBin::Bad, VBin::Fabd, VBin::Bad, VBin::Fcmgt, VBin::Facgt, VBin::Fminp, VBin::Bad],
    ];
    T[(u * 2 + a) as usize][o as usize]
}

fn dec2(u: u32, a: u32, o: u32, scalar: bool) -> VUn {
    let r = match (u != 0, a != 0, o) {
        (false, false, 0x18) => VUn::Frintn,
        (false, false, 0x19) => VUn::Frintm,
        (false, false, 0x1a) => VUn::Fcvtns,
        (false, false, 0x1b) => VUn::Fcvtms,
        (false, false, 0x1c) => VUn::Fcvtas,
        (false, false, 0x1d) => VUn::Scvtf,
        (false, true, 0x0c) => VUn::Fcmgt0,
        (false, true, 0x0d) => VUn::Fcmeq0,
        (false, true, 0x0e) => VUn::Fcmlt0,
        (false, true, 0x0f) => VUn::Fabs,
        (false, true, 0x18) => VUn::Frintp,
        (false, true, 0x19) => VUn::Frintz,
        (false, true, 0x1a) => VUn::Fcvtps,
        (false, true, 0x1b) => VUn::Fcvtzs,
        (false, true, 0x1d) => VUn::Frecpe,
        (false, true, 0x1f) => VUn::Frecpx,
        (true, false, 0x18) => VUn::Frinta,
        (true, false, 0x19) => VUn::Frintx,
        (true, false, 0x1a) => VUn::Fcvtnu,
        (true, false, 0x1b) => VUn::Fcvtmu,
        (true, false, 0x1c) => VUn::Fcvtau,
        (true, false, 0x1d) => VUn::Ucvtf,
        (true, true, 0x0c) => VUn::Fcmge0,
        (true, true, 0x0d) => VUn::Fcmle0,
        (true, true, 0x0f) => VUn::Fneg,
        (true, true, 0x19) => VUn::Frinti,
        (true, true, 0x1a) => VUn::Fcvtpu,
        (true, true, 0x1b) => VUn::Fcvtzu,
        (true, true, 0x1d) => VUn::Frsqrte,
        (true, true, 0x1f) => VUn::Fsqrt,
        _ => VUn::Bad,
    };
    if scalar {
        if matches!(
            r,
            VUn::Frintn
                | VUn::Frintm
                | VUn::Frintp
                | VUn::Frintz
                | VUn::Frinta
                | VUn::Frintx
                | VUn::Frinti
                | VUn::Fabs
                | VUn::Fneg
                | VUn::Fsqrt
        ) {
            return VUn::Bad;
        }
    } else if r == VUn::Frecpx {
        return VUn::Bad;
    }
    r
}

fn fp16_decode(i: u32) -> Option<Fp16Kind> {
    // Scalar FP, ftype == 11 (half)
    if (i & 0xffe0_7c00) == 0x1ee0_4000 {
        let opc = bits(i, 20, 15);
        if opc <= 3 || ((8..=15).contains(&opc) && opc != 13) {
            return Some(Fp16Kind::S1(opc));
        }
        return None;
    }
    if (i & 0xffe0_fc07) == 0x1ee0_2000 {
        if bit(i, 3) != 0 && bits(i, 20, 16) != 0 {
            return None;
        }
        return Some(Fp16Kind::Cmp);
    }
    if (i & 0xffe0_1fe0) == 0x1ee0_1000 {
        return Some(Fp16Kind::Imm);
    }
    if (i & 0xffe0_0c00) == 0x1ee0_0400 {
        return Some(Fp16Kind::Ccmp);
    }
    if (i & 0xffe0_0c00) == 0x1ee0_0800 {
        let op = bits(i, 15, 12);
        return (op <= 8).then_some(Fp16Kind::S2(op));
    }
    if (i & 0xffe0_0c00) == 0x1ee0_0c00 {
        return Some(Fp16Kind::Csel);
    }
    if (i & 0xffc0_0000) == 0x1fc0_0000 {
        return Some(Fp16Kind::Fma);
    }
    if (i & 0x7fe0_fc00) == 0x1ee0_0000 {
        let rmode = bits(i, 20, 19);
        let opc = bits(i, 18, 16);
        if opc <= 1 {
            return Some(Fp16Kind::F2i);
        }
        if rmode == 0 {
            return match opc {
                2 | 3 => Some(Fp16Kind::I2f),
                4 | 5 => Some(Fp16Kind::F2i),
                6 => Some(Fp16Kind::FmovToGen),
                7 => Some(Fp16Kind::FmovFromGen),
                _ => None,
            };
        }
        return None;
    }
    if (i & 0x7fe0_0000) == 0x1ec0_0000 {
        let rmode = bits(i, 20, 19);
        let opc = bits(i, 18, 16);
        let scale = bits(i, 15, 10);
        if bit(i, 31) == 0 && scale < 32 {
            return None;
        }
        if rmode == 0 && (opc == 2 || opc == 3) {
            return Some(Fp16Kind::X2f);
        }
        if rmode == 3 && (opc == 0 || opc == 1) {
            return Some(Fp16Kind::F2x);
        }
        return None;
    }
    // AdvSIMD FP16
    if (i & 0x9f60_c400) == 0x0e40_0400 {
        let op = dec3(bit(i, 29), bit(i, 23), bits(i, 13, 11));
        return (op != VBin::Bad).then_some(Fp16Kind::V3(op));
    }
    if (i & 0xdf60_c400) == 0x5e40_0400 {
        let op = dec3(bit(i, 29), bit(i, 23), bits(i, 13, 11));
        if matches!(
            op,
            VBin::Fmulx
                | VBin::Fcmeq
                | VBin::Frecps
                | VBin::Frsqrts
                | VBin::Fcmge
                | VBin::Facge
                | VBin::Fabd
                | VBin::Fcmgt
                | VBin::Facgt
        ) {
            return Some(Fp16Kind::S3(op));
        }
        return None;
    }
    if (i & 0x9f7e_0c00) == 0x0e78_0800 {
        let op = dec2(bit(i, 29), bit(i, 23), bits(i, 16, 12), false);
        return (op != VUn::Bad).then_some(Fp16Kind::V2(op));
    }
    if (i & 0xdf7e_0c00) == 0x5e78_0800 {
        let op = dec2(bit(i, 29), bit(i, 23), bits(i, 16, 12), true);
        return (op != VUn::Bad).then_some(Fp16Kind::S2m(op));
    }
    if (i & 0xff7e_0c00) == 0x5e30_0800 {
        let a = bit(i, 23) != 0;
        let oo = bits(i, 16, 12);
        let op = match oo {
            0x0c => {
                if a {
                    VBin::Fminnmp
                } else {
                    VBin::Fmaxnmp
                }
            }
            0x0d if !a => VBin::Faddp,
            0x0f => {
                if a {
                    VBin::Fminp
                } else {
                    VBin::Fmaxp
                }
            }
            _ => return None,
        };
        return Some(Fp16Kind::Sp(op));
    }
    if (i & 0xbf7e_0c00) == 0x0e30_0800 {
        let a = bit(i, 23) != 0;
        let oo = bits(i, 16, 12);
        let op = match oo {
            0x0c => {
                if a {
                    VBin::Fminnmp
                } else {
                    VBin::Fmaxnmp
                }
            }
            0x0f => {
                if a {
                    VBin::Fminp
                } else {
                    VBin::Fmaxp
                }
            }
            _ => return None,
        };
        return Some(Fp16Kind::Across(op));
    }
    if (i & 0x9fc0_0400) == 0x0f00_0000 || (i & 0xdfc0_0400) == 0x5f00_0000 {
        let u = bit(i, 29) != 0;
        let oo = bits(i, 15, 12);
        let scalar = (i & 0xdfc0_0400) == 0x5f00_0000;
        let op = match (u, oo) {
            (false, 1) => VBin::Fmla,
            (false, 5) => VBin::Fmls,
            (false, 9) => VBin::Fmul,
            (true, 9) => VBin::Fmulx,
            _ => return None,
        };
        return Some(if scalar { Fp16Kind::Se(op) } else { Fp16Kind::Ve(op) });
    }
    if (i & 0x9ff0_0400) == 0x0f10_0400 || (i & 0xdff0_0400) == 0x5f10_0400 {
        let u = bit(i, 29) != 0;
        let oo = bits(i, 15, 11);
        let scalar = (i & 0xdff0_0400) == 0x5f10_0400;
        let op = match oo {
            0x1c => {
                if u {
                    VUn::Ucvtf
                } else {
                    VUn::Scvtf
                }
            }
            0x1f => {
                if u {
                    VUn::Fcvtzu
                } else {
                    VUn::Fcvtzs
                }
            }
            _ => return None,
        };
        return Some(if scalar { Fp16Kind::Ssh(op) } else { Fp16Kind::Vsh(op) });
    }
    if (i & 0xbff8_fc00) == 0x0f00_fc00 {
        return Some(Fp16Kind::Vimm);
    }
    None
}

#[inline]
const fn vfpimm16(imm8: u32) -> u64 {
    let s = ((imm8 >> 7) & 1) as u64;
    let b = ((imm8 >> 6) & 1) as u64;
    let cd = ((imm8 >> 4) & 3) as u64;
    let efgh = (imm8 & 15) as u64;
    (s << 15) | ((b ^ 1) << 14) | (b << 13) | (b << 12) | (cd << 10) | (efgh << 6)
}

fn fp16_run(s: &mut XhUserState, i: u32, kind: Fp16Kind) {
    let rd = bits(i, 4, 0) as usize;
    let rn = bits(i, 9, 5) as usize;
    let rm = bits(i, 20, 16) as usize;
    let mut fc = Fpc { fpcr: s.fpcr, flags: 0 };
    let q = bit(i, 30) != 0;
    let lanes = if q { 8u32 } else { 4u32 };
    let vn = s.v[rn];
    let vm = s.v[rm];
    let vd = s.v[rd];
    let a0 = vn.lo & 0xffff;
    let b0 = vm.lo & 0xffff;
    let mut r = XhVreg { lo: 0, hi: 0 };

    match kind {
        Fp16Kind::S1(opc) => {
            let res = match opc {
                0 => a0,
                1 => fp_abs(F16, a0),
                2 => fp_neg(F16, a0),
                3 => fp_sqrt(F16, a0, &mut fc),
                8 => fp_roundint(F16, a0, RMode::N, false, &mut fc),
                9 => fp_roundint(F16, a0, RMode::P, false, &mut fc),
                10 => fp_roundint(F16, a0, RMode::M, false, &mut fc),
                11 => fp_roundint(F16, a0, RMode::Z, false, &mut fc),
                12 => fp_roundint(F16, a0, RMode::A, false, &mut fc),
                14 => {
                    let rm = fp_rmode(&fc);
                    fp_roundint(F16, a0, rm, true, &mut fc)
                }
                _ => {
                    let rm = fp_rmode(&fc);
                    fp_roundint(F16, a0, rm, false, &mut fc)
                }
            };
            vput(s, rd, res, 0);
        }
        Fp16Kind::Cmp => {
            let opc = bits(i, 4, 3);
            let flags = fp_compare(F16, a0, if (opc & 1) != 0 { 0 } else { b0 }, (opc & 2) != 0, &mut fc);
            s.pstate = (s.pstate & !(0xfu64 << 28)) | (u64::from(flags) << 28);
        }
        Fp16Kind::Imm => {
            vput(s, rd, vfpimm16(bits(i, 20, 13)), 0);
        }
        Fp16Kind::Ccmp => {
            let flags = if cond_holds(s.pstate, bits(i, 15, 12)) {
                fp_compare(F16, a0, b0, bit(i, 4) != 0, &mut fc)
            } else {
                bits(i, 3, 0)
            };
            s.pstate = (s.pstate & !(0xfu64 << 28)) | (u64::from(flags) << 28);
        }
        Fp16Kind::S2(op) => {
            let x = match op {
                0 => fp_mul(F16, a0, b0, false, &mut fc),
                1 => fp_div(F16, a0, b0, &mut fc),
                2 => fp_addsub(F16, a0, b0, false, &mut fc),
                3 => fp_addsub(F16, a0, b0, true, &mut fc),
                4 => fp_maxmin(F16, a0, b0, true, &mut fc),
                5 => fp_maxmin(F16, a0, b0, false, &mut fc),
                6 => fp_maxminnum(F16, a0, b0, true, &mut fc),
                7 => fp_maxminnum(F16, a0, b0, false, &mut fc),
                _ => fp_neg(F16, fp_mul(F16, a0, b0, false, &mut fc)),
            };
            vput(s, rd, x, 0);
        }
        Fp16Kind::Csel => {
            let val = if cond_holds(s.pstate, bits(i, 15, 12)) { a0 } else { b0 };
            vput(s, rd, val, 0);
        }
        Fp16Kind::Fma => {
            let mut ra = s.v[bits(i, 14, 10) as usize].lo & 0xffff;
            let mut x = a0;
            let o1 = bit(i, 21);
            let o0 = bit(i, 15);
            if o1 != 0 {
                ra = fp_neg(F16, ra);
            }
            if o1 != o0 {
                x = fp_neg(F16, x);
            }
            vput(s, rd, fp_muladd(F16, ra, x, b0, &mut fc), 0);
        }
        Fp16Kind::F2i => {
            let rmode = bits(i, 20, 19);
            let opc = bits(i, 18, 16);
            let m_bits = if bit(i, 31) != 0 { 64 } else { 32 };
            let uns = (opc & 1) != 0;
            let rmd = if opc >= 4 {
                RMode::A
            } else {
                match rmode {
                    0 => RMode::N,
                    1 => RMode::P,
                    2 => RMode::M,
                    _ => RMode::Z,
                }
            };
            xset(s, rd, fp_tofixed(F16, a0, 0, uns, rmd, m_bits, &mut fc));
        }
        Fp16Kind::I2f => {
            let m_bits = if bit(i, 31) != 0 { 64 } else { 32 };
            let v = xget(s, rn);
            vput(s, rd, fp_fromfixed(F16, v, m_bits, 0, bits(i, 18, 16) == 3, &mut fc), 0);
        }
        Fp16Kind::FmovToGen => xset(s, rd, a0),
        Fp16Kind::FmovFromGen => vput(s, rd, xget(s, rn) & 0xffff, 0),
        Fp16Kind::F2x => {
            let m_bits = if bit(i, 31) != 0 { 64 } else { 32 };
            let fbits = 64 - bits(i, 15, 10) as i32;
            xset(s, rd, fp_tofixed(F16, a0, fbits, bits(i, 18, 16) == 1, RMode::Z, m_bits, &mut fc));
        }
        Fp16Kind::X2f => {
            let m_bits = if bit(i, 31) != 0 { 64 } else { 32 };
            let fbits = 64 - bits(i, 15, 10) as i32;
            vput(s, rd, fp_fromfixed(F16, xget(s, rn), m_bits, fbits, bits(i, 18, 16) == 3, &mut fc), 0);
        }
        Fp16Kind::V3(op) => {
            let pairwise = matches!(op, VBin::Fmaxnmp | VBin::Faddp | VBin::Fmaxp | VBin::Fminnmp | VBin::Fminp);
            if pairwise {
                for e in 0..lanes / 2 {
                    vset(&mut r, 1, e, bin16(op, 0, vlane(vn, 1, 2 * e), vlane(vn, 1, 2 * e + 1), &mut fc));
                }
                for e in 0..lanes / 2 {
                    vset(&mut r, 1, e + lanes / 2, bin16(op, 0, vlane(vm, 1, 2 * e), vlane(vm, 1, 2 * e + 1), &mut fc));
                }
            } else {
                for e in 0..lanes {
                    vset(&mut r, 1, e, bin16(op, vlane(vd, 1, e), vlane(vn, 1, e), vlane(vm, 1, e), &mut fc));
                }
            }
            vput(s, rd, r.lo, if q { r.hi } else { 0 });
        }
        Fp16Kind::S3(op) => vput(s, rd, bin16(op, 0, a0, b0, &mut fc), 0),
        Fp16Kind::V2(op) => {
            for e in 0..lanes {
                vset(&mut r, 1, e, un16(op, vlane(vn, 1, e), 0, 16, &mut fc));
            }
            vput(s, rd, r.lo, if q { r.hi } else { 0 });
        }
        Fp16Kind::S2m(op) => vput(s, rd, un16(op, a0, 0, 16, &mut fc), 0),
        Fp16Kind::Sp(op) => vput(s, rd, bin16(op, 0, vlane(vn, 1, 0), vlane(vn, 1, 1), &mut fc), 0),
        Fp16Kind::Across(op) => {
            let mut t = [0u64; 8];
            let mut cnt = lanes as usize;
            for (e, slot) in t.iter_mut().enumerate().take(cnt) {
                *slot = vlane(vn, 1, e as u32);
            }
            while cnt > 1 {
                for e in 0..cnt / 2 {
                    t[e] = bin16(op, 0, t[2 * e], t[2 * e + 1], &mut fc);
                }
                cnt /= 2;
            }
            vput(s, rd, t[0], 0);
        }
        Fp16Kind::Ve(op) | Fp16Kind::Se(op) => {
            let rm4 = bits(i, 19, 16) as usize;
            let idx = (bit(i, 11) << 2) | (bit(i, 21) << 1) | bit(i, 20);
            let el = vlane(s.v[rm4], 1, idx);
            if matches!(kind, Fp16Kind::Se(_)) {
                vput(s, rd, bin16(op, vd.lo & 0xffff, a0, el, &mut fc), 0);
            } else {
                for e in 0..lanes {
                    vset(&mut r, 1, e, bin16(op, vlane(vd, 1, e), vlane(vn, 1, e), el, &mut fc));
                }
                vput(s, rd, r.lo, if q { r.hi } else { 0 });
            }
        }
        Fp16Kind::Vsh(op) | Fp16Kind::Ssh(op) => {
            let fbits = 32 - bits(i, 22, 16) as i32;
            if matches!(kind, Fp16Kind::Ssh(_)) {
                vput(s, rd, un16(op, a0, fbits, 16, &mut fc), 0);
            } else {
                for e in 0..lanes {
                    vset(&mut r, 1, e, un16(op, vlane(vn, 1, e), fbits, 16, &mut fc));
                }
                vput(s, rd, r.lo, if q { r.hi } else { 0 });
            }
        }
        Fp16Kind::Vimm => {
            let imm8 = (bits(i, 18, 16) << 5) | bits(i, 9, 5);
            let h = vfpimm16(imm8);
            let w = h | (h << 16) | (h << 32) | (h << 48);
            vput(s, rd, w, if q { w } else { 0 });
        }
    }
    s.fpsr |= fc.flags;
}

// ---- FEAT_FCMA (FCADD, FCMLA vector and by-element) ----------------------------------------------------------------

#[derive(Clone, Copy)]
enum FcmaKind {
    Fcadd,
    FcmlaVec,
    FcmlaElem,
}

fn fcma_decode(i: u32) -> Option<FcmaKind> {
    let size = bits(i, 23, 22);
    let q = bit(i, 30) != 0;
    if (i & 0xbf20_ec00) == 0x2e00_e400 {
        if size == 0 || (size == 3 && !q) {
            return None;
        }
        return Some(FcmaKind::Fcadd);
    }
    if (i & 0xbf20_e400) == 0x2e00_c400 {
        if size == 0 || (size == 3 && !q) {
            return None;
        }
        return Some(FcmaKind::FcmlaVec);
    }
    if (i & 0xbf00_9400) == 0x2f00_1000 {
        if size == 1 {
            if bit(i, 11) != 0 && !q {
                return None;
            }
        } else if size == 2 {
            if bit(i, 21) != 0 || !q {
                return None;
            }
        } else {
            return None;
        }
        return Some(FcmaKind::FcmlaElem);
    }
    None
}

fn fcma_run(s: &mut XhUserState, i: u32, kind: FcmaKind) {
    let size = bits(i, 23, 22);
    let q = bit(i, 30) != 0;
    let rd = bits(i, 4, 0) as usize;
    let rn = bits(i, 9, 5) as usize;
    let rm = bits(i, 20, 16) as usize;
    let f = (size - 1) as usize;
    let el = size;
    let lanes = (if q { 16u32 } else { 8u32 }) >> el;
    let mut fc = Fpc { fpcr: s.fpcr, flags: 0 };
    let vn = s.v[rn];
    let vm = s.v[rm];
    let vd = s.v[rd];
    let mut r = XhVreg { lo: 0, hi: 0 };

    match kind {
        FcmaKind::Fcadd => {
            let rot270 = bit(i, 12) != 0;
            let mut e = 0;
            while e < lanes {
                let (m1, m3) = if !rot270 {
                    (fp_neg(f, vlane(vm, el, e + 1)), vlane(vm, el, e))
                } else {
                    (vlane(vm, el, e + 1), fp_neg(f, vlane(vm, el, e)))
                };
                vset(&mut r, el, e, fp_addsub(f, vlane(vn, el, e), m1, false, &mut fc));
                vset(&mut r, el, e + 1, fp_addsub(f, vlane(vn, el, e + 1), m3, false, &mut fc));
                e += 2;
            }
        }
        FcmaKind::FcmlaVec | FcmaKind::FcmlaElem => {
            let is_vec = matches!(kind, FcmaKind::FcmlaVec);
            let rot = if is_vec { bits(i, 12, 11) } else { bits(i, 14, 13) };
            let idx = if is_vec {
                0
            } else if size == 1 {
                (bit(i, 11) << 1) | bit(i, 21)
            } else {
                bit(i, 11)
            };
            let mut e = 0;
            while e < lanes {
                let (mre, mim) = if is_vec {
                    (vlane(vm, el, e), vlane(vm, el, e + 1))
                } else {
                    (vlane(vm, el, 2 * idx), vlane(vm, el, 2 * idx + 1))
                };
                let nre = vlane(vn, el, e);
                let nim = vlane(vn, el, e + 1);
                let (a1, a2, b1, b2) = match rot {
                    0 => (nre, mre, nre, mim),
                    1 => (nim, fp_neg(f, mim), nim, mre),
                    2 => (nre, fp_neg(f, mre), nre, fp_neg(f, mim)),
                    _ => (nim, mim, nim, fp_neg(f, mre)),
                };
                vset(&mut r, el, e, fp_muladd(f, vlane(vd, el, e), a1, a2, &mut fc));
                vset(&mut r, el, e + 1, fp_muladd(f, vlane(vd, el, e + 1), b1, b2, &mut fc));
                e += 2;
            }
        }
    }
    vput(s, rd, r.lo, if q { r.hi } else { 0 });
    s.fpsr |= fc.flags;
}

// ---- FEAT_FHM (FMLAL/FMLAL2/FMLSL/FMLSL2 vector and by-element) ----------------------------------------------------

#[derive(Clone, Copy)]
enum FhmKind {
    Vec,
    Elem,
}

fn fhm_decode(i: u32) -> Option<FhmKind> {
    if (i & 0xbf60_fc00) == 0x0e20_ec00 || (i & 0xbf60_fc00) == 0x2e20_cc00 {
        return Some(FhmKind::Vec);
    }
    if (i & 0xbfc0_f400) == 0x0f80_0000
        || (i & 0xbfc0_f400) == 0x0f80_4000
        || (i & 0xbfc0_f400) == 0x2f80_8000
        || (i & 0xbfc0_f400) == 0x2f80_c000
    {
        return Some(FhmKind::Elem);
    }
    None
}

fn h2s_bits(h: u64, c: &Fpc) -> u64 {
    let s = (h >> 15) & 1;
    let e = (h >> 10) & 0x1f;
    let mut fr = h & 0x3ff;
    let r = s << 31;
    if e == 0x1f {
        return r | 0x7f80_0000 | (fr << 13);
    }
    if e == 0 {
        if fr == 0 || (c.fpcr & FPCR_FZ16) != 0 {
            return r;
        }
        let sh = fr.leading_zeros() as i32 - 53;
        fr <<= sh as u32;
        return r | (((127 - 14 - sh) as u64) << 23) | ((fr & 0x3ff) << 13);
    }
    r | ((e - 15 + 127) << 23) | (fr << 13)
}

fn fhm_run(s: &mut XhUserState, i: u32, kind: FhmKind) {
    let q = bit(i, 30) != 0;
    let rd = bits(i, 4, 0) as usize;
    let rn = bits(i, 9, 5) as usize;
    let lanes = if q { 4u32 } else { 2u32 };
    let mut fc = Fpc { fpcr: s.fpcr, flags: 0 };
    let (sub, upper, rm, idx) = match kind {
        FhmKind::Vec => (bit(i, 23) != 0, bit(i, 29) != 0, bits(i, 20, 16) as usize, None),
        FhmKind::Elem => (
            bit(i, 14) != 0,
            bit(i, 29) != 0,
            bits(i, 19, 16) as usize,
            Some((bit(i, 11) << 2) | (bit(i, 21) << 1) | bit(i, 20)),
        ),
    };
    let vn = s.v[rn];
    let vm = s.v[rm];
    let vd = s.v[rd];
    let mut r = XhVreg { lo: 0, hi: 0 };
    let off = if upper { lanes } else { 0 };
    for e in 0..lanes {
        let mut en = h2s_bits(vlane(vn, 1, off + e), &fc);
        let em = h2s_bits(vlane(vm, 1, idx.unwrap_or(off + e)), &fc);
        if sub {
            en = fp_neg(F32, en);
        }
        vset(&mut r, 2, e, fp_muladd(F32, vlane(vd, 2, e), en, em, &mut fc));
    }
    vput(s, rd, r.lo, if q { r.hi } else { 0 });
    s.fpsr |= fc.flags;
}

// ---- FEAT_DotProd (SDOT, UDOT) -------------------------------------------------------------------------------------

fn dot4(a: u32, b: u32, uns: bool) -> u32 {
    let mut sum = 0u32;
    for k in 0..4 {
        let x = (a >> (8 * k)) & 0xff;
        let y = (b >> (8 * k)) & 0xff;
        let prod =
            if uns { x.wrapping_mul(y) } else { ((x as u8 as i8 as i32).wrapping_mul(y as u8 as i8 as i32)) as u32 };
        sum = sum.wrapping_add(prod);
    }
    sum
}

fn dot_run(s: &mut XhUserState, i: u32) {
    let q = bit(i, 30) != 0;
    let uns = bit(i, 29) != 0;
    let rd = bits(i, 4, 0) as usize;
    let rn = bits(i, 9, 5) as usize;
    let rm = bits(i, 20, 16) as usize;
    let byelem = (i & 0x9fc0_f400) == 0x0f80_e000;
    let vn = s.v[rn];
    let vm = s.v[rm];
    let vd = s.v[rd];
    let mut r = XhVreg { lo: vd.lo, hi: if q { vd.hi } else { 0 } };
    let idx = (bit(i, 11) << 1) | bit(i, 21);
    for e in 0..if q { 4 } else { 2 } {
        let acc = vlane(vd, 2, e) as u32;
        let a = vlane(vn, 2, e) as u32;
        let b = vlane(vm, 2, if byelem { idx } else { e }) as u32;
        vset(&mut r, 2, e, u64::from(acc.wrapping_add(dot4(a, b, uns))));
    }
    vput(s, rd, r.lo, r.hi);
}

// ---- FEAT_RDM (SQRDMLAH, SQRDMLSH) ---------------------------------------------------------------------------------

#[derive(Clone, Copy)]
enum RdmKind {
    Vec,
    Scalar,
    VecElem,
    ScalarElem,
}

fn rdm_decode(i: u32) -> Option<RdmKind> {
    let size = bits(i, 23, 22);
    if size != 1 && size != 2 {
        return None;
    }
    if (i & 0xbf20_f400) == 0x2e00_8400 {
        return Some(RdmKind::Vec);
    }
    if (i & 0xff20_f400) == 0x7e00_8400 {
        return Some(RdmKind::Scalar);
    }
    if (i & 0xbf00_d400) == 0x2f00_d000 {
        return Some(RdmKind::VecElem);
    }
    if (i & 0xff00_d400) == 0x7f00_d000 {
        return Some(RdmKind::ScalarElem);
    }
    None
}

fn sqrdml(d: u64, n: u64, m: u64, bits_n: u32, sub: bool, sat: &mut bool) -> u64 {
    let sh = 64 - bits_n;
    let ed = ((d << sh) as i64) >> sh;
    let en = ((n << sh) as i64) >> sh;
    let em = ((m << sh) as i64) >> sh;
    let mut acc = i128::from(ed) << (bits_n - 1);
    let pr = i128::from(en) * i128::from(em);
    acc = if sub { acc - pr } else { acc + pr };
    acc += 1i128 << (bits_n - 2);
    acc >>= bits_n - 1;
    let mx = (1i128 << (bits_n - 1)) - 1;
    let mn = -mx - 1;
    let v = if acc > mx {
        *sat = true;
        mx as i64
    } else if acc < mn {
        *sat = true;
        mn as i64
    } else {
        acc as i64
    };
    let mask = if bits_n == 32 { 0xffff_ffffu64 } else { 0xffffu64 };
    (v as u64) & mask
}

fn rdm_run(s: &mut XhUserState, i: u32, kind: RdmKind) {
    let size = bits(i, 23, 22);
    let q = bit(i, 30) != 0;
    let el = size;
    let bits_n = 8u32 << el;
    let rd = bits(i, 4, 0) as usize;
    let rn = bits(i, 9, 5) as usize;
    let mut rm = bits(i, 20, 16) as usize;
    let mut sat = false;
    let (sub, idx) = match kind {
        RdmKind::Vec | RdmKind::Scalar => (bit(i, 11) != 0, None),
        RdmKind::VecElem | RdmKind::ScalarElem => {
            let sub = bit(i, 13) != 0;
            let idx = if size == 1 {
                rm = bits(i, 19, 16) as usize;
                (bit(i, 11) << 2) | (bit(i, 21) << 1) | bit(i, 20)
            } else {
                (bit(i, 11) << 1) | bit(i, 21)
            };
            (sub, Some(idx))
        }
    };
    let vn = s.v[rn];
    let vm = s.v[rm];
    let vd = s.v[rd];
    let mut r = XhVreg { lo: 0, hi: 0 };
    let scalar = matches!(kind, RdmKind::Scalar | RdmKind::ScalarElem);
    let lanes = if scalar { 1 } else { (if q { 16u32 } else { 8u32 }) >> el };
    for e in 0..lanes {
        let val = sqrdml(vlane(vd, el, e), vlane(vn, el, e), vlane(vm, el, idx.unwrap_or(e)), bits_n, sub, &mut sat);
        vset(&mut r, el, e, val);
    }
    vput(s, rd, r.lo, if !scalar && q { r.hi } else { 0 });
    if sat {
        s.fpsr |= FPSR_QC;
    }
}

// ---- FEAT_SHA3 / FEAT_SHA512 (EOR3, BCAX, XAR, RAX1, SHA512H, SHA512H2, SHA512SU0, SHA512SU1) ----------------------

fn sha3_valid(i: u32) -> bool {
    (i & 0xffe0_8000) == 0xce00_0000 // EOR3
        || (i & 0xffe0_8000) == 0xce20_0000 // BCAX
        || (i & 0xffe0_f000) == 0xce60_8000 // SHA512H, SHA512H2, SHA512SU1, RAX1
        || (i & 0xffe0_0000) == 0xce80_0000 // XAR
        || (i & 0xffff_fc00) == 0xcec0_8000 // SHA512SU0
}

fn sha3_run(s: &mut XhUserState, i: u32) {
    let rd = bits(i, 4, 0) as usize;
    let rn = bits(i, 9, 5) as usize;
    let rm = bits(i, 20, 16) as usize;
    let ra = bits(i, 14, 10) as usize;
    let (n0, n1) = (s.v[rn].lo, s.v[rn].hi);
    let (m0, m1) = (s.v[rm].lo, s.v[rm].hi);
    let (d0, d1) = (s.v[rd].lo, s.v[rd].hi);

    let (r0, r1) = if (i & 0xffe0_8000) == 0xce00_0000 {
        // EOR3
        (n0 ^ m0 ^ s.v[ra].lo, n1 ^ m1 ^ s.v[ra].hi)
    } else if (i & 0xffe0_8000) == 0xce20_0000 {
        // BCAX
        (n0 ^ (m0 & !s.v[ra].lo), n1 ^ (m1 & !s.v[ra].hi))
    } else if (i & 0xffe0_0000) == 0xce80_0000 {
        // XAR
        let sh = bits(i, 15, 10);
        ((n0 ^ m0).rotate_right(sh), (n1 ^ m1).rotate_right(sh))
    } else if (i & 0xffff_fc00) == 0xcec0_8000 {
        // SHA512SU0
        let s0 = |x: u64| x.rotate_right(1) ^ x.rotate_right(8) ^ (x >> 7);
        (d0.wrapping_add(s0(d1)), d1.wrapping_add(s0(n0)))
    } else if (i & 0xffe0_fc00) == 0xce60_8c00 {
        // RAX1
        (n0 ^ m0.rotate_left(1), n1 ^ m1.rotate_left(1))
    } else if (i & 0xffe0_fc00) == 0xce60_8800 {
        // SHA512SU1
        let s1 = |x: u64| x.rotate_right(19) ^ x.rotate_right(61) ^ (x >> 6);
        (d0.wrapping_add(s1(n0)).wrapping_add(m0), d1.wrapping_add(s1(n1)).wrapping_add(m1))
    } else if bit(i, 10) == 0 {
        // SHA512H
        let b1 = |x: u64| x.rotate_right(14) ^ x.rotate_right(18) ^ x.rotate_right(41);
        let t = ((m1 & n0) ^ (!m1 & n1)).wrapping_add(b1(m1)).wrapping_add(d1);
        let u = t.wrapping_add(m0);
        let lo = ((u & m1) ^ (!u & n0)).wrapping_add(b1(u)).wrapping_add(d0);
        (lo, t)
    } else {
        // SHA512H2
        let b0 = |x: u64| x.rotate_right(28) ^ x.rotate_right(34) ^ x.rotate_right(39);
        let t = ((n0 & m1) ^ (n0 & m0) ^ (m1 & m0)).wrapping_add(b0(m0)).wrapping_add(d1);
        let lo = ((t & m0) ^ (t & m1) ^ (m1 & m0)).wrapping_add(b0(t)).wrapping_add(d0);
        (lo, t)
    };
    vput(s, rd, r0, r1);
}

// ---- FEAT_LRCPC2 / FEAT_LOR (LDAPUR*, STLUR*, LDLAR*, STLLR*) ------------------------------------------------------

fn rcpc2_valid(i: u32) -> bool {
    if (i & 0x3f20_0c00) == 0x1900_0000 {
        let size = i >> 30;
        let opc = bits(i, 23, 22);
        return !(opc >= 2 && (size == 3 || (size == 2 && opc == 3)));
    }
    (i & 0x3fff_fc00) == 0x08df_7c00 || (i & 0x3fff_fc00) == 0x089f_7c00
}

fn rcpc2_run(s: &mut XhUserState, mem: &mut impl MemoryOps, mode: AddrMode, i: u32) -> EmuResult {
    let size = i >> 30;
    let bytes = 1u64 << size;
    let rn = bits(i, 9, 5) as usize;
    let rt = bits(i, 4, 0) as usize;
    let mut eff_va = xsp(s, rn);

    let (is_load, sx, to32) = if (i & 0x3fff_fc00) == 0x08df_7c00 {
        (true, false, false) // LDLAR{B,H}
    } else if (i & 0x3fff_fc00) == 0x089f_7c00 {
        (false, false, false) // STLLR{B,H}
    } else {
        // LDAPUR* / STLUR*
        let imm9 = bits(i, 20, 12) as i32;
        let off = ((imm9 << 23) >> 23) as i64;
        eff_va = eff_va.wrapping_add(off as u64);
        let opc = bits(i, 23, 22);
        match opc {
            0 => (false, false, false), // STLUR*
            1 => (true, false, false),  // LDAPUR*
            2 => (true, true, false),   // LDAPURS{B,H,W} -> 64-bit
            _ => (true, true, true),    // LDAPURS{B,H} -> 32-bit
        }
    };

    // Unaligned LSE2-crossing-16B check matching laurel_a64emu.c (aligned or within 16B block succeeds).
    if (eff_va & (bytes - 1)) != 0 && (eff_va & 15) + bytes > 16 {
        return EmuResult::Fault(MemFault { kind: MemFaultKind::Align, va: eff_va, write: !is_load });
    }
    let addr = match prepare_addr(eff_va, bytes, false, !is_load, mode) {
        Ok(a) => a,
        Err(f) => return EmuResult::Fault(f),
    };
    if is_load {
        let loaded = match size {
            0 => mem.read_u8(addr).map(u64::from),
            1 => mem.read_u16(addr).map(u64::from),
            2 => mem.read_u32(addr).map(u64::from),
            _ => mem.read_u64(addr),
        };
        let mut val = match loaded {
            Ok(v) => v,
            Err(mut f) => {
                f.va = eff_va;
                f.write = false;
                return EmuResult::Fault(f);
            }
        };
        if sx {
            let sh = 64 - (8 << size);
            val = (((val << sh) as i64) >> sh) as u64;
            if to32 {
                val &= 0xffff_ffff;
            }
        }
        xset(s, rt, val);
    } else {
        let v = xget(s, rt);
        let res = match size {
            0 => mem.write_u8(addr, v as u8),
            1 => mem.write_u16(addr, v as u16),
            2 => mem.write_u32(addr, v as u32),
            _ => mem.write_u64(addr, v),
        };
        if let Err(mut f) = res {
            f.va = eff_va;
            f.write = true;
            return EmuResult::Fault(f);
        }
    }
    s.pc = s.pc.wrapping_add(4);
    EmuResult::Handled(EmuClass::A13Ext)
}

// ---- System instructions (MRS/MSR DIT, SB, MRS S3_6_C15_C1_5) ------------------------------------------------------

const MRS_DIT: u32 = 0xd53b_42a0;
const MSR_DIT: u32 = 0xd51b_42a0;
const MRS_APPL_C15: u32 = 0xd53e_f1a0; // S3_6_C15_C1_5

fn sys_valid(i: u32) -> bool {
    (i & 0xffff_ffe0) == MRS_DIT
        || (i & 0xffff_ffe0) == MSR_DIT
        || (i & 0xffff_ffe0) == MRS_APPL_C15
        || (i & 0xffff_feff) == 0xd503_405f // MSR DIT, #0/#1
        || i == 0xd503_30ff // SB
}

/// Emulates any scalar or AdvSIMD `FEAT_FP16` instruction on `state` (without advancing `state.pc`).
/// Returns `true` if `insn` is a valid `FEAT_FP16` encoding, `false` otherwise (leaving `state` untouched).
pub fn emulate_fp16(state: &mut XhUserState, insn: u32) -> bool {
    let Some(kind) = fp16_decode(insn) else {
        return false;
    };
    fp16_run(state, insn, kind);
    true
}

/// Emulates A13 (ARMv8.1–v8.4) user instructions not already handled by the PAC/LSE/LDAPR fast paths.
/// Advances `state.pc` by 4 on `EmuResult::Handled(_)`; leaves `state` untouched on `Fault` or `Unhandled`.
pub fn emulate(state: &mut XhUserState, mem: &mut impl MemoryOps, mode: AddrMode, insn: u32) -> EmuResult {
    if let Some(kind) = fp16_decode(insn) {
        fp16_run(state, insn, kind);
        state.pc = state.pc.wrapping_add(4);
        return EmuResult::Handled(EmuClass::Fp16);
    }
    if (insn & 0xffff_fc00) == 0x1e7e_0000 {
        // FJCVTZS Wd, Dn
        let mut fc = Fpc { fpcr: state.fpcr, flags: 0 };
        let rn = bits(insn, 9, 5) as usize;
        let rd = bits(insn, 4, 0) as usize;
        let (w, z) = fp_fjcvtzs(state.v[rn].lo, &mut fc);
        xset(state, rd, u64::from(w));
        state.pstate = (state.pstate & !(0xfu64 << 28)) | (u64::from(z) << 30);
        state.fpsr |= fc.flags;
        state.pc = state.pc.wrapping_add(4);
        return EmuResult::Handled(EmuClass::A13Ext);
    }
    if let Some(kind) = fcma_decode(insn) {
        fcma_run(state, insn, kind);
        state.pc = state.pc.wrapping_add(4);
        return EmuResult::Handled(EmuClass::A13Ext);
    }
    if let Some(kind) = fhm_decode(insn) {
        fhm_run(state, insn, kind);
        state.pc = state.pc.wrapping_add(4);
        return EmuResult::Handled(EmuClass::A13Ext);
    }
    if (insn & 0x9fe0_fc00) == 0x0e80_9400 || (insn & 0x9fc0_f400) == 0x0f80_e000 {
        dot_run(state, insn);
        state.pc = state.pc.wrapping_add(4);
        return EmuResult::Handled(EmuClass::A13Ext);
    }
    if let Some(kind) = rdm_decode(insn) {
        rdm_run(state, insn, kind);
        state.pc = state.pc.wrapping_add(4);
        return EmuResult::Handled(EmuClass::A13Ext);
    }
    if sha3_valid(insn) {
        sha3_run(state, insn);
        state.pc = state.pc.wrapping_add(4);
        return EmuResult::Handled(EmuClass::A13Ext);
    }
    if rcpc2_valid(insn) {
        return rcpc2_run(state, mem, mode, insn);
    }
    if sys_valid(insn) {
        if (insn & 0xffff_ffe0) == MRS_DIT || (insn & 0xffff_ffe0) == MRS_APPL_C15 {
            xset(state, bits(insn, 4, 0) as usize, 0);
        }
        state.pc = state.pc.wrapping_add(4);
        return EmuResult::Handled(EmuClass::A13Ext);
    }
    EmuResult::Unhandled
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::collections::BTreeMap;

    struct SimpleMem {
        bytes: BTreeMap<u64, u8>,
        ro_lo: u64,
        ro_hi: u64,
    }

    impl SimpleMem {
        fn new() -> Self {
            Self { bytes: BTreeMap::new(), ro_lo: 0, ro_hi: 0 }
        }
        fn put(&mut self, addr: u64, data: &[u8]) {
            for (i, &b) in data.iter().enumerate() {
                self.bytes.insert(addr + i as u64, b);
            }
        }
        fn read_n(&self, addr: u64, out: &mut [u8]) -> Result<(), MemFault> {
            for (i, slot) in out.iter_mut().enumerate() {
                let Some(&b) = self.bytes.get(&(addr + i as u64)) else {
                    return Err(MemFault { kind: MemFaultKind::Fault, va: addr, write: false });
                };
                *slot = b;
            }
            Ok(())
        }
        fn write_n(&mut self, addr: u64, data: &[u8]) -> Result<(), MemFault> {
            for i in 0..data.len() as u64 {
                let a = addr + i;
                if a >= self.ro_lo && a < self.ro_hi {
                    return Err(MemFault { kind: MemFaultKind::Fault, va: addr, write: true });
                }
            }
            for (i, &b) in data.iter().enumerate() {
                self.bytes.insert(addr + i as u64, b);
            }
            Ok(())
        }
    }

    impl MemoryOps for SimpleMem {
        fn read_u8(&mut self, addr: u64) -> Result<u8, MemFault> {
            let mut b = [0u8; 1];
            self.read_n(addr, &mut b)?;
            Ok(b[0])
        }
        fn read_u16(&mut self, addr: u64) -> Result<u16, MemFault> {
            let mut b = [0u8; 2];
            self.read_n(addr, &mut b)?;
            Ok(u16::from_le_bytes(b))
        }
        fn read_u32(&mut self, addr: u64) -> Result<u32, MemFault> {
            let mut b = [0u8; 4];
            self.read_n(addr, &mut b)?;
            Ok(u32::from_le_bytes(b))
        }
        fn read_u64(&mut self, addr: u64) -> Result<u64, MemFault> {
            let mut b = [0u8; 8];
            self.read_n(addr, &mut b)?;
            Ok(u64::from_le_bytes(b))
        }
        fn write_u8(&mut self, addr: u64, val: u8) -> Result<(), MemFault> {
            self.write_n(addr, &[val])
        }
        fn write_u16(&mut self, addr: u64, val: u16) -> Result<(), MemFault> {
            self.write_n(addr, &val.to_le_bytes())
        }
        fn write_u32(&mut self, addr: u64, val: u32) -> Result<(), MemFault> {
            self.write_n(addr, &val.to_le_bytes())
        }
        fn write_u64(&mut self, addr: u64, val: u64) -> Result<(), MemFault> {
            self.write_n(addr, &val.to_le_bytes())
        }
    }

    #[test]
    fn fjcvtzs_edge_cases() {
        let mut mem = SimpleMem::new();
        let mode = AddrMode::User { va_limit: 0x7e_0000_0000 };
        let insn = 0x1e7e_0020u32; // fjcvtzs w0, d1

        let mut run_case = |d1: f64| -> (u64, u64, u32) {
            let mut s = XhUserState { pc: 0x1000, pstate: 0xfu64 << 28, ..Default::default() };
            s.x[0] = u64::MAX;
            s.v[1].lo = d1.to_bits();
            assert_eq!(emulate(&mut s, &mut mem, mode, insn), EmuResult::Handled(EmuClass::A13Ext));
            assert_eq!(s.pc, 0x1004);
            (s.x[0], (s.pstate >> 28) & 0xf, s.fpsr)
        };

        // +0.0: exact -> Wd = 0, Z = 1 (NZCV = 0b0100), no flags
        assert_eq!(run_case(0.0), (0, 0b0100, 0));
        // -0.0: NOT exact JS int -> Wd = 0, Z = 0, no flags
        assert_eq!(run_case(-0.0), (0, 0b0000, 0));
        // Exact negative integer -42 -> 0xffff_ffd6, Z = 1, no flags
        assert_eq!(run_case(-42.0), (u64::from((-42i32) as u32), 0b0100, 0));
        // i32::MIN (-2^31): exact -> 0x8000_0000, Z = 1, no flags
        assert_eq!(run_case(-2147483648.0), (0x8000_0000, 0b0100, 0));
        // +2^31: out of signed 32-bit range -> mod 2^32 = 0x8000_0000, Z = 0, IOC
        assert_eq!(run_case(2147483648.0), (0x8000_0000, 0b0000, FPSR_IOC));
        // 2^32 + 5: mod 2^32 = 5, Z = 0, IOC
        assert_eq!(run_case(4294967301.0), (5, 0b0000, FPSR_IOC));
        // Fraction 3.5 -> 3, Z = 0, IXC
        assert_eq!(run_case(3.5), (3, 0b0000, FPSR_IXC));
        // NaN and +/-Inf -> 0, Z = 0, IOC
        assert_eq!(run_case(f64::NAN), (0, 0b0000, FPSR_IOC));
        assert_eq!(run_case(f64::INFINITY), (0, 0b0000, FPSR_IOC));
        assert_eq!(run_case(f64::NEG_INFINITY), (0, 0b0000, FPSR_IOC));
    }

    #[test]
    fn fcma_fcadd_and_fcmla_rotations() {
        let mut mem = SimpleMem::new();
        let mode = AddrMode::User { va_limit: 0x7e_0000_0000 };
        let pack2f = |a: f32, b: f32| u64::from(a.to_bits()) | (u64::from(b.to_bits()) << 32);

        // FCADD V0.2S, V1.2S, V2.2S, #90: (1, 2) + i*(3, 4) = (-3, 5)
        let mut s = XhUserState { pc: 0x2000, ..Default::default() };
        s.v[1].lo = pack2f(1.0, 2.0);
        s.v[2].lo = pack2f(3.0, 4.0);
        assert_eq!(emulate(&mut s, &mut mem, mode, 0x2e82_e420), EmuResult::Handled(EmuClass::A13Ext));
        assert_eq!(s.v[0].lo, pack2f(-3.0, 5.0));
        assert_eq!(s.v[0].hi, 0);

        // FCADD V0.2S, V1.2S, V2.2S, #270: (1, 2) - i*(3, 4) = (5, -1)
        assert_eq!(emulate(&mut s, &mut mem, mode, 0x2e82_f420), EmuResult::Handled(EmuClass::A13Ext));
        assert_eq!(s.v[0].lo, pack2f(5.0, -1.0));

        // FCMLA V0.2S, V1.2S, V2.2S, #rot for rot = 0, 90, 180, 270
        // V1 = (2, 3), V2 = (4, 5), V0 init = (10, 20)
        // rot 0:   (10 + 2*4, 20 + 2*5) = (18, 30)
        // rot 90:  (10 - 3*5, 20 + 3*4) = (-5, 32)
        // rot 180: (10 - 2*4, 20 - 2*5) = (2, 10)
        // rot 270: (10 + 3*5, 20 - 3*4) = (25, 8)
        let expected = [(0u32, 18.0f32, 30.0f32), (1, -5.0, 32.0), (2, 2.0, 10.0), (3, 25.0, 8.0)];
        for (rot, er, ei) in expected {
            s.v[0].lo = pack2f(10.0, 20.0);
            s.v[1].lo = pack2f(2.0, 3.0);
            s.v[2].lo = pack2f(4.0, 5.0);
            let insn = 0x2e82_c420 | (rot << 11);
            assert_eq!(emulate(&mut s, &mut mem, mode, insn), EmuResult::Handled(EmuClass::A13Ext));
            assert_eq!(s.v[0].lo, pack2f(er, ei), "rot={rot}");
        }

        // FCMLA V0.4S, V1.4S, V2.S[1], #90 (by-element, Q=1, size=2, H=1 -> idx=1, rot=1)
        s.v[0] = XhVreg { lo: pack2f(1.0, 1.0), hi: pack2f(2.0, 2.0) };
        s.v[1] = XhVreg { lo: pack2f(2.0, 3.0), hi: pack2f(4.0, 5.0) };
        s.v[2] = XhVreg { lo: pack2f(10.0, 10.0), hi: pack2f(6.0, 7.0) };
        let fcmla_elem = 0x6f82_3820; // Q=1, size=2, L=0, Rm=2, rot=1 (bits 14:13=01), H=1 (bit 11=1), Rn=1, Rd=0
        assert_eq!(emulate(&mut s, &mut mem, mode, fcmla_elem), EmuResult::Handled(EmuClass::A13Ext));
        // pair0: (1 - 3*7, 1 + 3*6) = (-20, 19); pair1: (2 - 5*7, 2 + 5*6) = (-33, 32)
        assert_eq!(s.v[0], XhVreg { lo: pack2f(-20.0, 19.0), hi: pack2f(-33.0, 32.0) });
    }

    #[test]
    fn fhm_dotprod_rdm_and_sha3() {
        let mut mem = SimpleMem::new();
        let mode = AddrMode::User { va_limit: 0x7e_0000_0000 };

        // 1. FHM: FMLAL V0.2S, V1.2H, V2.2H (0 + 1.0 * 2.0 = 2.0f) and FMLSL2 (subtract upper halves)
        let mut s = XhUserState { pc: 0x3000, ..Default::default() };
        s.v[1].lo = 0x3c00_3c00; // [1.0h, 1.0h]
        s.v[2].lo = 0x4000_4000; // [2.0h, 2.0h]
        assert_eq!(emulate(&mut s, &mut mem, mode, 0x0e22_ec20), EmuResult::Handled(EmuClass::A13Ext));
        assert_eq!(s.v[0].lo, 0x4000_0000_4000_0000); // [2.0f, 2.0f]
                                                      // FMLSL V0.2S, V1.2H, V2.H[0] (by-element: 2.0f - 1.0h * 2.0h = 0.0f)
        assert_eq!(emulate(&mut s, &mut mem, mode, 0x0f82_4020), EmuResult::Handled(EmuClass::A13Ext));
        assert_eq!(s.v[0].lo, 0);

        // 2. DOTPROD: SDOT vector (with signed negative bytes) and UDOT by-element
        s = XhUserState { pc: 0x3100, ..Default::default() };
        s.v[0].lo = 100;
        s.v[1].lo = 0xfe_02_ff_03; // [3, -1, 2, -2]
        s.v[2].lo = 0x01_04_02_05; // [5, 2, 4, 1] -> 15 - 2 + 8 - 2 = 19; +100 = 119
        assert_eq!(emulate(&mut s, &mut mem, mode, 0x0e82_9420), EmuResult::Handled(EmuClass::A13Ext));
        assert_eq!(s.v[0].lo & 0xffff_ffff, 119);
        // UDOT V0.2S, V1.8B, V2.4B[1] (U=1, byelem, L=1 -> idx=1: 0x02020202)
        s.v[0].lo = 0;
        s.v[1].lo = 0x0101_0101_0202_0202;
        s.v[2].lo = 0x0303_0303_0000_0000; // idx 1 = [3,3,3,3]
        assert_eq!(emulate(&mut s, &mut mem, mode, 0x2fa2_e020), EmuResult::Handled(EmuClass::A13Ext));
        // lane0: 4*(2*3)=24; lane1: 4*(1*3)=12
        assert_eq!(s.v[0].lo, 24 | (12u64 << 32));

        // 3. RDM: SQRDMLAH V0.8H, V1.8H, V2.8H and saturation setting FPSR.QC
        s = XhUserState { pc: 0x3200, ..Default::default() };
        s.v[1] = XhVreg { lo: 0x4000_4000_4000_4000, hi: 0x4000_4000_4000_4000 };
        s.v[2] = XhVreg { lo: 0x4000_4000_4000_4000, hi: 0x4000_4000_4000_4000 };
        assert_eq!(emulate(&mut s, &mut mem, mode, 0x6e42_8420), EmuResult::Handled(EmuClass::A13Ext));
        assert_eq!(s.v[0], XhVreg { lo: 0x2000_2000_2000_2000, hi: 0x2000_2000_2000_2000 });
        assert_eq!(s.fpsr & FPSR_QC, 0);
        // Scalar SQRDMLAH H0, H1, H2 with (-32768 * -32768) -> saturates to 0x7fff and sets FPSR.QC
        s.v[0].lo = 0;
        s.v[1].lo = 0x8000;
        s.v[2].lo = 0x8000;
        assert_eq!(emulate(&mut s, &mut mem, mode, 0x7e42_8420), EmuResult::Handled(EmuClass::A13Ext));
        assert_eq!(s.v[0].lo, 0x7fff);
        assert_ne!(s.fpsr & FPSR_QC, 0);
        // Scalar SQRDMLSH H0, H1, H2: 0x2000 - (0x4000 * 0x4000 * 2 >> 16) = 0
        s.fpsr = 0;
        s.v[0].lo = 0x2000;
        s.v[1].lo = 0x4000;
        s.v[2].lo = 0x4000;
        assert_eq!(emulate(&mut s, &mut mem, mode, 0x7e42_8c20), EmuResult::Handled(EmuClass::A13Ext));
        assert_eq!(s.v[0].lo, 0);

        // 4. SHA3 & SHA512: EOR3, BCAX, XAR, RAX1, SHA512SU0, SHA512SU1, SHA512H, SHA512H2 (and SM4E rejected!)
        s = XhUserState { pc: 0x3300, ..Default::default() };
        s.v[1] = XhVreg { lo: 0xf0f0_f0f0_f0f0_f0f0, hi: 0x01 };
        s.v[2] = XhVreg { lo: 0x0f0f_0f0f_0f0f_0f0f, hi: 0x02 };
        s.v[3] = XhVreg { lo: 0x0000_0000_0000_0000, hi: 0x04 };
        // EOR3 V0, V1, V2, V3
        assert_eq!(emulate(&mut s, &mut mem, mode, 0xce02_0c20), EmuResult::Handled(EmuClass::A13Ext));
        assert_eq!(s.v[0], XhVreg { lo: u64::MAX, hi: 0x07 });
        // BCAX V0, V1, V2, V3: V1 ^ (V2 & ~V3)
        s.v[3] = XhVreg { lo: 0x0f0f_0f0f_0000_0000, hi: 0x02 };
        assert_eq!(emulate(&mut s, &mut mem, mode, 0xce22_0c20), EmuResult::Handled(EmuClass::A13Ext));
        assert_eq!(s.v[0], XhVreg { lo: 0xf0f0_f0f0_ffff_ffff, hi: 0x01 });
        // XAR V0.2D, V1.2D, V2.2D, #4: ROR(V1 ^ V2, 4)
        s.v[1] = XhVreg { lo: 0x10, hi: 0x20 };
        s.v[2] = XhVreg { lo: 0x00, hi: 0x00 };
        assert_eq!(emulate(&mut s, &mut mem, mode, 0xce82_1020), EmuResult::Handled(EmuClass::A13Ext));
        assert_eq!(s.v[0], XhVreg { lo: 0x1, hi: 0x2 });
        // RAX1 V0.2D, V1.2D, V2.2D: V1 ^ ROL(V2, 1)
        s.v[1] = XhVreg { lo: 0x01, hi: 0x00 };
        s.v[2] = XhVreg { lo: 0x01, hi: 1u64 << 63 };
        assert_eq!(emulate(&mut s, &mut mem, mode, 0xce62_8c20), EmuResult::Handled(EmuClass::A13Ext));
        assert_eq!(s.v[0], XhVreg { lo: 0x03, hi: 0x01 });
        // SHA512SU0, SHA512SU1, SHA512H, SHA512H2 smoke check
        s.v[0] = XhVreg { lo: 1, hi: 2 };
        assert_eq!(emulate(&mut s, &mut mem, mode, 0xcec0_8020), EmuResult::Handled(EmuClass::A13Ext)); // SHA512SU0
        assert_eq!(emulate(&mut s, &mut mem, mode, 0xce62_8820), EmuResult::Handled(EmuClass::A13Ext)); // SHA512SU1
        assert_eq!(emulate(&mut s, &mut mem, mode, 0xce62_8020), EmuResult::Handled(EmuClass::A13Ext)); // SHA512H
        assert_eq!(emulate(&mut s, &mut mem, mode, 0xce62_8420), EmuResult::Handled(EmuClass::A13Ext)); // SHA512H2
                                                                                                        // SM4E (0xcec0_8420) must NOT be misclassified as SHA512!
        assert_eq!(emulate(&mut s, &mut mem, mode, 0xcec0_8420), EmuResult::Unhandled);
    }

    #[test]
    fn advsimd_fp16_rcpc2_and_sysregs() {
        let mut mem = SimpleMem::new();
        let mode = AddrMode::User { va_limit: 0x7e_0000_0000 };
        let mut s = XhUserState { pc: 0x4000, ..Default::default() };

        // 1. AdvSIMD FP16: FMOV V0.4H, #1.0 (imm8 = 0x70 -> abc = 011, defgh = 10000 -> bits 18:16=3, 9:5=16)
        let fmov_v = 0x0f03_fe00u32; // Q=0, a=0,b=1,c=1 (0x3<<16), d=1,e=0,f=0,g=0,h=0 (0x10<<5)
        assert_eq!(emulate(&mut s, &mut mem, mode, fmov_v), EmuResult::Handled(EmuClass::Fp16));
        assert_eq!(s.v[0], XhVreg { lo: 0x3c00_3c00_3c00_3c00, hi: 0 });

        // FADD V1.4H, V0.4H, V0.4H -> 4x 2.0h (0x4000)
        assert_eq!(emulate(&mut s, &mut mem, mode, 0x0e40_1401), EmuResult::Handled(EmuClass::Fp16));
        assert_eq!(s.v[1], XhVreg { lo: 0x4000_4000_4000_4000, hi: 0 });

        // FMLA V0.4H, V1.4H, V1.4H -> 1.0 + 2.0*2.0 = 5.0h (0x4500)
        assert_eq!(emulate(&mut s, &mut mem, mode, 0x0e41_0c20), EmuResult::Handled(EmuClass::Fp16));
        assert_eq!(s.v[0], XhVreg { lo: 0x4500_4500_4500_4500, hi: 0 });

        // FCMEQ V2.4H, V0.4H, V0.4H -> all 0xffff
        assert_eq!(emulate(&mut s, &mut mem, mode, 0x0e40_2402), EmuResult::Handled(EmuClass::Fp16));
        assert_eq!(s.v[2], XhVreg { lo: u64::MAX, hi: 0 });

        // Scalar FRINTN H3, H0 (1.5 -> 2.0)
        s.v[0].lo = 0x3e00; // 1.5
        assert_eq!(emulate(&mut s, &mut mem, mode, 0x1ee4_4003), EmuResult::Handled(EmuClass::Fp16));
        assert_eq!(s.v[3].lo, 0x4000); // 2.0

        // Scalar FCCMP H0, H1, #0b0101, eq (with Z=0 -> takes nzcv immediate 0b0101)
        s.pstate = 0;
        assert_eq!(emulate(&mut s, &mut mem, mode, 0x1ee1_0405), EmuResult::Handled(EmuClass::Fp16));
        assert_eq!((s.pstate >> 28) & 0xf, 0b0101);

        // 2. RCpc2: STLUR + LDAPUR (signed negative offset, TBI0 tag) + LDAPURSB (sign-extend)
        let base = 0x1_0001_0000u64;
        mem.put(base, &[0u8; 32]);
        s.x[1] = 0xaa00_0000_0000_0000 | (base + 16);
        s.x[2] = 0x1122_3344_5566_7788;
        // STLUR X2, [X1, #-8]: size=3, opc=0, imm9=-8 (0x1f8)
        let stlur = (3 << 30) | 0x1900_0000 | (0x1f8 << 12) | (1 << 5) | 2;
        assert_eq!(emulate(&mut s, &mut mem, mode, stlur), EmuResult::Handled(EmuClass::A13Ext));
        // LDAPUR X3, [X1, #-8]
        let ldapur = (3 << 30) | 0x1940_0000 | (0x1f8 << 12) | (1 << 5) | 3;
        assert_eq!(emulate(&mut s, &mut mem, mode, ldapur), EmuResult::Handled(EmuClass::A13Ext));
        assert_eq!(s.x[3], 0x1122_3344_5566_7788);
        // LDAPURSB X4, [X1, #-8]: reads 0x88 -> sign-extended -120 (0xffff_ffff_ffff_ff88)
        let ldapursb = 0x1980_0000 | (0x1f8 << 12) | (1 << 5) | 4;
        assert_eq!(emulate(&mut s, &mut mem, mode, ldapursb), EmuResult::Handled(EmuClass::A13Ext));
        assert_eq!(s.x[4], (-120i64) as u64);

        // Fault on unmapped LDAPUR leaves register and PC untouched
        s.x[1] = 0x2_0000_0000;
        s.x[3] = 0xdead;
        let pc0 = s.pc;
        assert_eq!(
            emulate(&mut s, &mut mem, mode, ldapur),
            EmuResult::Fault(MemFault {
                kind: MemFaultKind::Fault,
                va: 0x2_0000_0000u64.wrapping_sub(8),
                write: false
            })
        );
        assert_eq!((s.x[3], s.pc), (0xdead, pc0));

        // 3. System words: MRS DIT, MSR DIT, MSR DIT #1, SB, MRS S3_6_C15_C1_5
        s.x[5] = 0x9999;
        assert_eq!(emulate(&mut s, &mut mem, mode, 0xd53b_42a5), EmuResult::Handled(EmuClass::A13Ext));
        assert_eq!(s.x[5], 0);
        assert_eq!(emulate(&mut s, &mut mem, mode, 0xd51b_42a5), EmuResult::Handled(EmuClass::A13Ext));
        assert_eq!(emulate(&mut s, &mut mem, mode, 0xd503_415f), EmuResult::Handled(EmuClass::A13Ext));
        assert_eq!(emulate(&mut s, &mut mem, mode, 0xd503_30ff), EmuResult::Handled(EmuClass::A13Ext));
        s.x[6] = 0x7777;
        assert_eq!(emulate(&mut s, &mut mem, mode, 0xd53e_f1a6), EmuResult::Handled(EmuClass::A13Ext));
        assert_eq!(s.x[6], 0);
    }

    #[test]
    fn scalar_fp16_fmov_general_conversions_and_ieee_edge_cases() {
        let mut mem = SimpleMem::new();
        let mode = AddrMode::User { va_limit: 0x7e_0000_0000 };
        let mut s = XhUserState { pc: 0x5000, ..Default::default() };

        // 1. Exact Mi A3 word 0x1ee60128 = `fmov w8, h9` and all general-register <-> H siblings:
        //    - Upper 112 bits of V9 ignored; upper 48 bits of X8 zeroed; FPSR untouched.
        s.v[9] = XhVreg { lo: 0xdead_beef_cafe_3c00, hi: 0x1122_3344_5566_7788 };
        s.x[8] = u64::MAX;
        assert_eq!(emulate(&mut s, &mut mem, mode, 0x1ee6_0128), EmuResult::Handled(EmuClass::Fp16));
        assert_eq!(s.x[8], 0x3c00);
        assert_eq!(s.pc, 0x5004);
        assert_eq!(s.fpsr, 0);

        // `fmov x8, h9` (sf=1 -> 0x9ee6_0128): 16-bit half zero-extended to 64 bits (including SNaN bits unmodified)
        s.v[9].lo = 0xffff_ffff_ffff_7d01;
        s.x[8] = u64::MAX;
        assert_eq!(emulate(&mut s, &mut mem, mode, 0x9ee6_0128), EmuResult::Handled(EmuClass::Fp16));
        assert_eq!(s.x[8], 0x7d01);
        assert_eq!(s.fpsr, 0);

        // `fmov wzr, h9` (rd=31 -> 0x1ee6_013f): succeeds and discards write
        assert_eq!(emulate(&mut s, &mut mem, mode, 0x1ee6_013f), EmuResult::Handled(EmuClass::Fp16));

        // `fmov h4, w3` (0x1ee7_0064) and `fmov h4, x3` (0x9ee7_0064): low 16 bits, upper 112 bits cleared
        s.v[4] = XhVreg { lo: u64::MAX, hi: u64::MAX };
        s.x[3] = 0x1234_5678_9abc_bc00;
        assert_eq!(emulate(&mut s, &mut mem, mode, 0x1ee7_0064), EmuResult::Handled(EmuClass::Fp16));
        assert_eq!(s.v[4], XhVreg { lo: 0xbc00, hi: 0 });
        s.v[4] = XhVreg { lo: u64::MAX, hi: u64::MAX };
        s.x[3] = 0xaaaa_bbbb_cccc_4500;
        assert_eq!(emulate(&mut s, &mut mem, mode, 0x9ee7_0064), EmuResult::Handled(EmuClass::Fp16));
        assert_eq!(s.v[4], XhVreg { lo: 0x4500, hi: 0 });

        // `fmov h4, wzr` (rn=31 -> 0x1ee7_03e4): reads 0, clears V4
        s.v[4] = XhVreg { lo: u64::MAX, hi: u64::MAX };
        assert_eq!(emulate(&mut s, &mut mem, mode, 0x1ee7_03e4), EmuResult::Handled(EmuClass::Fp16));
        assert_eq!(s.v[4], XhVreg { lo: 0, hi: 0 });

        // Unallocated rmode != 0 with opcode 6/7 (e.g. 0x1ef6_0128, 0x1ef7_0064) must stay Unhandled
        let pc0 = s.pc;
        assert_eq!(emulate(&mut s, &mut mem, mode, 0x1ef6_0128), EmuResult::Unhandled);
        assert_eq!(emulate(&mut s, &mut mem, mode, 0x1ef7_0064), EmuResult::Unhandled);
        assert_eq!(s.pc, pc0);

        // Unallocated FCMP/FCMPE Hn, #0.0 with Rm != 0 (0x1ee1_2008) must stay Unhandled
        assert_eq!(emulate(&mut s, &mut mem, mode, 0x1ee1_2008), EmuResult::Unhandled);

        // 2. Integer & fixed-point conversions + FPSR flags:
        //    FCVTNS/FCVTPS/FCVTMS/FCVTZS/FCVTAS on 1.5 (0x3e00) and -1.5 (0xbe00)
        s.v[1].lo = 0x3e00; // +1.5
        s.fpsr = 0;
        assert_eq!(emulate(&mut s, &mut mem, mode, 0x1ee0_0020), EmuResult::Handled(EmuClass::Fp16)); // fcvtns w0, h1 -> 2
        assert_eq!((s.x[0], s.fpsr), (2, FPSR_IXC));
        assert_eq!(emulate(&mut s, &mut mem, mode, 0x1ee8_0020), EmuResult::Handled(EmuClass::Fp16)); // fcvtps w0, h1 -> 2
        assert_eq!(s.x[0], 2);
        assert_eq!(emulate(&mut s, &mut mem, mode, 0x1ef0_0020), EmuResult::Handled(EmuClass::Fp16)); // fcvtms w0, h1 -> 1
        assert_eq!(s.x[0], 1);
        assert_eq!(emulate(&mut s, &mut mem, mode, 0x1ef8_0020), EmuResult::Handled(EmuClass::Fp16)); // fcvtzs w0, h1 -> 1
        assert_eq!(s.x[0], 1);
        assert_eq!(emulate(&mut s, &mut mem, mode, 0x1ee4_0020), EmuResult::Handled(EmuClass::Fp16)); // fcvtas w0, h1 -> 2
        assert_eq!(s.x[0], 2);

        // Fixed-point SCVTF H0, W1, #4 (sf=0, fbits=4 -> scale=60=0x3c: 0x1ec2_f020): 6 / 16 = 0.375 (0x3600)
        s.x[1] = 6;
        assert_eq!(emulate(&mut s, &mut mem, mode, 0x1ec2_f020), EmuResult::Handled(EmuClass::Fp16));
        assert_eq!(s.v[0].lo, 0x3600);
        // Fixed-point FCVTZS W2, H0, #4 (0x1ed8_f002): 0.375 * 16 = 6
        assert_eq!(emulate(&mut s, &mut mem, mode, 0x1ed8_f002), EmuResult::Handled(EmuClass::Fp16));
        assert_eq!(s.x[2], 6);
        // Fixed-point 32-bit with scale < 32 is unallocated
        assert_eq!(emulate(&mut s, &mut mem, mode, 0x1ec2_7c20), EmuResult::Unhandled);

        // 3. FMAXNM with SNaN must quiet and raise FPSR.IOC (unlike QNaN which loses to the number without IOC)
        s.fpsr = 0;
        s.v[1].lo = 0x7d01; // SNaN
        s.v[2].lo = 0x4200; // 3.0
        assert_eq!(emulate(&mut s, &mut mem, mode, 0x1ee2_6820), EmuResult::Handled(EmuClass::Fp16)); // fmaxnm h0, h1, h2
        assert_eq!(s.v[0].lo, 0x7f01); // quieted SNaN
        assert_eq!(s.fpsr & FPSR_IOC, FPSR_IOC);

        s.fpsr = 0;
        s.v[1].lo = 0x7e01; // QNaN
        assert_eq!(emulate(&mut s, &mut mem, mode, 0x1ee2_6820), EmuResult::Handled(EmuClass::Fp16));
        assert_eq!(s.v[0].lo, 0x4200); // number wins over QNaN
        assert_eq!(s.fpsr & FPSR_IOC, 0);

        // 4. Exact fused FMADD: 64.0 + (2^-24 * 2^-24) under RP (+inf) must round up to 64.0 + 2^-4 (0x5401),
        //    and QNaN + Inf * 0.0 must raise IOC and return DefaultNaN (0x7e00).
        s.fpcr = 1 << 22; // RMode::P (+inf)
        s.fpsr = 0;
        s.v[1].lo = 0x0001; // 2^-24
        s.v[2].lo = 0x0001; // 2^-24 -> product = 2^-48
        s.v[3].lo = 0x5400; // 64.0

        // fmadd h0, h1, h2, h3: 0x1fc0_0000 | (2<<16) | (3<<10) | (1<<5) | 0
        assert_eq!(emulate(&mut s, &mut mem, mode, 0x1fc2_0c20), EmuResult::Handled(EmuClass::Fp16));
        assert_eq!(s.v[0].lo, 0x5401);
        assert_eq!(s.fpsr & FPSR_IXC, FPSR_IXC);

        s.fpcr = 0;
        s.fpsr = 0;
        s.v[1].lo = 0x7c00; // +Inf
        s.v[2].lo = 0x0000; // +0.0
        s.v[3].lo = 0x7e55; // QNaN with payload
        assert_eq!(emulate(&mut s, &mut mem, mode, 0x1fc2_0c20), EmuResult::Handled(EmuClass::Fp16));
        assert_eq!(s.v[0].lo, 0x7e00);
        assert_eq!(s.fpsr & FPSR_IOC, FPSR_IOC);

        // 5. FPCR.FZ16 flushes subnormals to zero without setting IDC
        s.fpcr = FPCR_FZ16;
        s.fpsr = 0;
        s.v[1].lo = 0x0001; // smallest subnormal
        assert_eq!(emulate(&mut s, &mut mem, mode, 0x1ee0_2028), EmuResult::Handled(EmuClass::Fp16)); // fcmp h1, #0.0
        assert_eq!((s.pstate >> 28) & 0xf, 0b0110); // equal to 0.0 under FZ16
        assert_eq!(s.fpsr & FPSR_IDC, 0);
    }
}
