// SPDX-License-Identifier: MIT
//! Pure-integer, freestanding scalar FEAT_FP16 + ARMv8.3 `FJCVTZS` emulator for the in-stub SIGILL fast path.
//!
//! Ported from `laurel_a64emu.c` (MIT) and the ARMv8 Architecture Reference Manual pseudocode (`FPUnpack`, `FPRound`,
//! `FPProcessNaNs`, `FPMulAdd`, `FPCompare`, `FPRoundInt`, `FPToFixed`, `FixedToFP`, `FPToFixedJS`).
//!
//! Constraints for the flat stub blob (validated by xnuhost's Cargo build script):
//! - Pure integer (`u64`/`u32`/`u16`/`i32`) arithmetic: never touches hardware FP/SIMD registers.
//! - Zero `.got`, `.data`, `.bss`, and zero panic paths (no unchecked indexing, division, or shifts).
//! - Designed to be included directly by host unit tests via `#[path]` for differential testing.

const FPCR_DN: u32 = 1 << 25;
const FPCR_FZ: u32 = 1 << 24;
const FPCR_FZ16: u32 = 1 << 19;

const FPSR_IDC: u32 = 1 << 7;
const FPSR_IXC: u32 = 1 << 4;
const FPSR_UFC: u32 = 1 << 3;
const FPSR_OFC: u32 = 1 << 2;
const FPSR_DZC: u32 = 1 << 1;
const FPSR_IOC: u32 = 1 << 0;

const T_ZERO: u8 = 0;
const T_NUM: u8 = 1;
const T_INF: u8 = 2;
const T_QNAN: u8 = 3;
const T_SNAN: u8 = 4;

const RM_N: u32 = 0;
const RM_P: u32 = 1;
const RM_M: u32 = 2;
const RM_Z: u32 = 3;
const RM_A: u32 = 4;

const F16_SIGNBIT: u16 = 0x8000;
const F16_ABSMASK: u16 = 0x7fff;
const F16_EXPMASK: u16 = 0x7c00;
const F16_QBIT: u16 = 0x0200;
const F16_DEFNAN: u16 = 0x7e00;
const F16_MAXNORMAL: u16 = 0x7bff;

struct Fpc {
    fpcr: u32,
    flags: u32,
}

#[derive(Clone, Copy)]
struct Fpv {
    ty: u8,
    sign: u8,
    exp: i32,
    mant: u64,
}

/// Quick bitmask pre-check for scalar FEAT_FP16 instructions (`0x1ec..`/`0x1ee..`/`0x9ec..`/`0x9ee..`, `0x1fc..`)
/// and ARMv8.3 `FJCVTZS` (`0x1e7e_0000`). Used by `emulate_in_stub` before searching for `FPSIMD_MAGIC`.
#[inline(always)]
pub const fn is_candidate(insn: u32) -> bool {
    (insn & 0x7fc0_0000) == 0x1ec0_0000 || (insn & 0xffc0_0000) == 0x1fc0_0000 || (insn & 0xffff_fc00) == 0x1e7e_0000
}

#[inline(always)]
const fn fp_zero_f16(s: u8) -> u16 {
    if s != 0 {
        F16_SIGNBIT
    } else {
        0
    }
}

#[inline(always)]
const fn fp_inf_f16(s: u8) -> u16 {
    fp_zero_f16(s) | F16_EXPMASK
}

#[inline(always)]
const fn fp_maxnormal_f16(s: u8) -> u16 {
    fp_zero_f16(s) | F16_MAXNORMAL
}

#[inline(always)]
const fn fp_neg_f16(x: u16) -> u16 {
    x ^ F16_SIGNBIT
}

#[inline(always)]
const fn fp_abs_f16(x: u16) -> u16 {
    x & F16_ABSMASK
}

#[inline(always)]
const fn fp_rmode(c: &Fpc) -> u32 {
    (c.fpcr >> 22) & 3
}

#[inline(always)]
const fn fp_fz16(c: &Fpc) -> bool {
    (c.fpcr & FPCR_FZ16) != 0
}

#[inline(always)]
fn fp_invalid_f16(c: &mut Fpc) -> u16 {
    c.flags |= FPSR_IOC;
    F16_DEFNAN
}

fn fp_unpack_f16(x: u16, c: &Fpc) -> Fpv {
    let sign = ((x >> 15) & 1) as u8;
    let e = (x >> 10) & 0x1f;
    let frac = x & 0x3ff;
    if e == 0 {
        if frac == 0 || fp_fz16(c) {
            // Per ARM ARM FPUnpackBase: FZ16 flushes subnormals to zero without setting FPSR.IDC.
            Fpv { ty: T_ZERO, sign, exp: 0, mant: 0 }
        } else {
            Fpv { ty: T_NUM, sign, exp: -24, mant: u64::from(frac) }
        }
    } else if e == 0x1f {
        if frac == 0 {
            Fpv { ty: T_INF, sign, exp: 0, mant: 0 }
        } else {
            let ty = if (frac & F16_QBIT) != 0 { T_QNAN } else { T_SNAN };
            Fpv { ty, sign, exp: 0, mant: 0 }
        }
    } else {
        Fpv { ty: T_NUM, sign, exp: i32::from(e) - 25, mant: u64::from(frac | 0x400) }
    }
}

fn fp_unpack_f64(x: u64, c: &mut Fpc) -> Fpv {
    let sign = ((x >> 63) & 1) as u8;
    let e = (x >> 52) & 0x7ff;
    let frac = x & ((1u64 << 52) - 1);
    if e == 0 {
        if frac == 0 {
            Fpv { ty: T_ZERO, sign, exp: 0, mant: 0 }
        } else if (c.fpcr & FPCR_FZ) != 0 {
            c.flags |= FPSR_IDC;
            Fpv { ty: T_ZERO, sign, exp: 0, mant: 0 }
        } else {
            Fpv { ty: T_NUM, sign, exp: -1074, mant: frac }
        }
    } else if e == 0x7ff {
        if frac == 0 {
            Fpv { ty: T_INF, sign, exp: 0, mant: 0 }
        } else {
            let ty = if (frac & (1u64 << 51)) != 0 { T_QNAN } else { T_SNAN };
            Fpv { ty, sign, exp: 0, mant: 0 }
        }
    } else {
        Fpv { ty: T_NUM, sign, exp: (e as i32) - 1075, mant: frac | (1u64 << 52) }
    }
}

/// `FPRound` for binary16: rounds `(-1)^s * m * 2^e` (`m != 0`, LSB may be sticky).
fn fp_round_f16(c: &mut Fpc, s: u8, e: i32, m: u64, rm: u32) -> u16 {
    if m == 0 {
        return fp_zero_f16(s);
    }
    let p = 63 - (m.leading_zeros() as i32);
    let exponent = e + p;
    if fp_fz16(c) && exponent < -14 {
        c.flags |= FPSR_UFC;
        return fp_zero_f16(s);
    }
    let mut biased = exponent + 15;
    if biased < 0 {
        biased = 0;
    }
    let mut sh = p - 10;
    if biased == 0 {
        sh += -14 - exponent;
    }
    let (mut im, half, more) = if sh <= 0 {
        let lsh = (-sh) as u32;
        if lsh < 64 {
            (m << lsh, false, false)
        } else {
            (0, false, false)
        }
    } else if sh == 64 {
        (0u64, (m >> 63) != 0, (m & ((1u64 << 63) - 1)) != 0)
    } else if sh > 64 {
        (0u64, false, true)
    } else {
        let rsh = sh as u32; // 1..=63
        let h = 1u64 << (rsh - 1);
        (m >> rsh, (m & h) != 0, (m & (h - 1)) != 0)
    };
    let inexact = half || more;
    if biased == 0 && inexact {
        c.flags |= FPSR_UFC;
    }
    let (up, ovf_inf) = match rm {
        RM_P => (inexact && s == 0, s == 0),
        RM_M => (inexact && s != 0, s != 0),
        RM_Z => (false, false),
        RM_A => (half, true),
        _ => (half && (more || (im & 1) != 0), true),
    };
    if up {
        im += 1;
        if im == (1u64 << 10) && biased == 0 {
            biased = 1;
        }
        if im == (1u64 << 11) {
            biased += 1;
            im >>= 1;
        }
    }
    if biased >= 31 {
        c.flags |= FPSR_OFC | FPSR_IXC;
        return if ovf_inf { fp_inf_f16(s) } else { fp_maxnormal_f16(s) };
    }
    if inexact {
        c.flags |= FPSR_IXC;
    }
    fp_zero_f16(s) | (((biased as u16) & 0x1f) << 10) | ((im as u16) & 0x3ff)
}

fn fp_nan_f16(ty: u8, mut x: u16, c: &mut Fpc) -> u16 {
    if ty == T_SNAN {
        c.flags |= FPSR_IOC;
        x |= F16_QBIT;
    }
    if (c.fpcr & FPCR_DN) != 0 {
        F16_DEFNAN
    } else {
        x
    }
}

fn fp_nans2_f16(a: &Fpv, b: &Fpv, x: u16, y: u16, c: &mut Fpc) -> Option<u16> {
    if a.ty == T_SNAN {
        Some(fp_nan_f16(T_SNAN, x, c))
    } else if b.ty == T_SNAN {
        Some(fp_nan_f16(T_SNAN, y, c))
    } else if a.ty == T_QNAN {
        Some(fp_nan_f16(T_QNAN, x, c))
    } else if b.ty == T_QNAN {
        Some(fp_nan_f16(T_QNAN, y, c))
    } else {
        None
    }
}

fn fp_nans3_f16(a: &Fpv, b: &Fpv, d: &Fpv, x: u16, y: u16, z: u16, c: &mut Fpc) -> Option<u16> {
    if a.ty == T_SNAN {
        Some(fp_nan_f16(T_SNAN, x, c))
    } else if b.ty == T_SNAN {
        Some(fp_nan_f16(T_SNAN, y, c))
    } else if d.ty == T_SNAN {
        Some(fp_nan_f16(T_SNAN, z, c))
    } else if a.ty == T_QNAN {
        Some(fp_nan_f16(T_QNAN, x, c))
    } else if b.ty == T_QNAN {
        Some(fp_nan_f16(T_QNAN, y, c))
    } else if d.ty == T_QNAN {
        Some(fp_nan_f16(T_QNAN, z, c))
    } else {
        None
    }
}

/// Exact signed sum of two binary16-scale mantissas (up to 22 bits each) in a 63-bit normalized window with sticky LSB.
/// Sufficient for exact IEEE-754 rounding of binary16 add, sub, and fused multiply-add (max alignment width 3*11+3 = 36 < 63).
fn add_exact(mut s1: u8, mut e1: i32, mut m1: u64, mut s2: u8, mut e2: i32, mut m2: u64) -> (u8, i32, u64) {
    if m1 == 0 {
        return (s2, e2, m2);
    }
    if m2 == 0 {
        return (s1, e1, m1);
    }
    let l1 = m1.leading_zeros().saturating_sub(1);
    let l2 = m2.leading_zeros().saturating_sub(1);
    m1 <<= l1;
    e1 -= l1 as i32;
    m2 <<= l2;
    e2 -= l2 as i32;
    if e1 < e2 || (e1 == e2 && m1 < m2) {
        let (ts, te, tm) = (s1, e1, m1);
        s1 = s2;
        e1 = e2;
        m1 = m2;
        s2 = ts;
        e2 = te;
        m2 = tm;
    }
    let d = e1 - e2;
    if d >= 63 {
        m2 = 1;
    } else if d > 0 {
        let du = d as u32; // 1..=62
        let lost = m2 & ((1u64 << du) - 1);
        m2 >>= du;
        if lost != 0 {
            m2 |= 1;
        }
    }
    let rm = if s1 == s2 { m1 + m2 } else { m1 - m2 };
    (s1, e1, rm)
}

fn fp_addsub_f16(x: u16, y: u16, sub: bool, c: &mut Fpc) -> u16 {
    let a = fp_unpack_f16(x, c);
    let mut b = fp_unpack_f16(y, c);
    if let Some(r) = fp_nans2_f16(&a, &b, x, y, c) {
        return r;
    }
    if sub {
        b.sign ^= 1;
    }
    if a.ty == T_INF && b.ty == T_INF && a.sign != b.sign {
        return fp_invalid_f16(c);
    }
    if a.ty == T_INF {
        return fp_inf_f16(a.sign);
    }
    if b.ty == T_INF {
        return fp_inf_f16(b.sign);
    }
    if a.ty == T_ZERO && b.ty == T_ZERO && a.sign == b.sign {
        return fp_zero_f16(a.sign);
    }
    let (rs, re, rm) = add_exact(a.sign, a.exp, a.mant, b.sign, b.exp, b.mant);
    if rm == 0 {
        return fp_zero_f16(u8::from(fp_rmode(c) == RM_M));
    }
    fp_round_f16(c, rs, re, rm, fp_rmode(c))
}

fn fp_mul_f16(x: u16, y: u16, neg: bool, c: &mut Fpc) -> u16 {
    let a = fp_unpack_f16(x, c);
    let b = fp_unpack_f16(y, c);
    if let Some(r) = fp_nans2_f16(&a, &b, x, y, c) {
        return r;
    }
    let s = a.sign ^ b.sign ^ u8::from(neg);
    if (a.ty == T_INF && b.ty == T_ZERO) || (a.ty == T_ZERO && b.ty == T_INF) {
        return fp_invalid_f16(c);
    }
    if a.ty == T_INF || b.ty == T_INF {
        return fp_inf_f16(s);
    }
    if a.ty == T_ZERO || b.ty == T_ZERO {
        return fp_zero_f16(s);
    }
    fp_round_f16(c, s, a.exp + b.exp, a.mant * b.mant, fp_rmode(c))
}

/// Fused multiply-add: `d + n * m`.
fn fp_muladd_f16(d: u16, n: u16, m: u16, c: &mut Fpc) -> u16 {
    let a = fp_unpack_f16(d, c);
    let x = fp_unpack_f16(n, c);
    let y = fp_unpack_f16(m, c);
    let infzero = (x.ty == T_INF && y.ty == T_ZERO) || (x.ty == T_ZERO && y.ty == T_INF);
    let nan_res = fp_nans3_f16(&a, &x, &y, d, n, m, c);
    if a.ty == T_QNAN && infzero {
        return fp_invalid_f16(c);
    }
    if let Some(r) = nan_res {
        return r;
    }
    let sp = x.sign ^ y.sign;
    let infp = x.ty == T_INF || y.ty == T_INF;
    let zerop = x.ty == T_ZERO || y.ty == T_ZERO;
    if infzero || (a.ty == T_INF && infp && a.sign != sp) {
        return fp_invalid_f16(c);
    }
    if a.ty == T_INF {
        return fp_inf_f16(a.sign);
    }
    if infp {
        return fp_inf_f16(sp);
    }
    if a.ty == T_ZERO && zerop && a.sign == sp {
        return fp_zero_f16(a.sign);
    }
    let prod = if zerop { 0 } else { x.mant * y.mant };
    let (rs, re, rm) = add_exact(a.sign, a.exp, a.mant, sp, x.exp + y.exp, prod);
    if rm == 0 {
        return fp_zero_f16(u8::from(fp_rmode(c) == RM_M));
    }
    fp_round_f16(c, rs, re, rm, fp_rmode(c))
}

fn fp_div_f16(x: u16, y: u16, c: &mut Fpc) -> u16 {
    let a = fp_unpack_f16(x, c);
    let b = fp_unpack_f16(y, c);
    if let Some(r) = fp_nans2_f16(&a, &b, x, y, c) {
        return r;
    }
    let s = a.sign ^ b.sign;
    if (a.ty == T_INF && b.ty == T_INF) || (a.ty == T_ZERO && b.ty == T_ZERO) {
        return fp_invalid_f16(c);
    }
    if a.ty == T_INF || b.ty == T_ZERO {
        if a.ty != T_INF {
            c.flags |= FPSR_DZC;
        }
        return fp_inf_f16(s);
    }
    if a.ty == T_ZERO || b.ty == T_INF {
        return fp_zero_f16(s);
    }
    // `a.mant` and `b.mant` are 1..=2047; `q` has >= 22 bits of precision before sticky `rem != 0`.
    if b.mant == 0 {
        return 0;
    }
    let num = a.mant << 32;
    let q = num / b.mant;
    let rem = num % b.mant;
    let mant = (q << 1) | u64::from(rem != 0);
    fp_round_f16(c, s, a.exp - b.exp - 33, mant, fp_rmode(c))
}

fn fp_sqrt_f16(x: u16, c: &mut Fpc) -> u16 {
    let a = fp_unpack_f16(x, c);
    if a.ty >= T_QNAN {
        return fp_nan_f16(a.ty, x, c);
    }
    if a.ty == T_ZERO {
        return fp_zero_f16(a.sign);
    }
    if a.sign != 0 {
        return fp_invalid_f16(c);
    }
    if a.ty == T_INF {
        return fp_inf_f16(0);
    }
    // Scale 11-bit `a.mant` to 61 or 62 bits with even exponent `e`, giving a 31-bit integer root + sticky bit.
    let mut m = a.mant;
    let mut e = a.exp;
    let l = m.leading_zeros().saturating_sub(3);
    m <<= l;
    e -= l as i32;
    if (e & 1) != 0 {
        m <<= 1;
        e -= 1;
    }
    let mut root = 0u64;
    let mut bit = 1u64 << 60;
    while bit > m {
        bit >>= 2;
    }
    while bit != 0 {
        if m >= root + bit {
            m -= root + bit;
            root = (root >> 1) + bit;
        } else {
            root >>= 1;
        }
        bit >>= 2;
    }
    let mant = (root << 1) | u64::from(m != 0);
    fp_round_f16(c, 0, (e >> 1) - 1, mant, fp_rmode(c))
}

/// Compare two non-NaN unpacked numbers: `-1`, `0`, or `+1`.
fn fp_cmpval(a: &Fpv, b: &Fpv) -> i32 {
    let za = a.ty == T_ZERO;
    let zb = b.ty == T_ZERO;
    if za && zb {
        return 0;
    }
    if a.ty == T_INF && b.ty == T_INF && a.sign == b.sign {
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
    let r = if a.ty == T_INF {
        1
    } else if b.ty == T_INF {
        -1
    } else {
        let la = a.mant.leading_zeros();
        let lb = b.mant.leading_zeros();
        let ea = a.exp - (la as i32);
        let eb = b.exp - (lb as i32);
        let ma = a.mant << la;
        let mb = b.mant << lb;
        if ea != eb {
            if ea > eb {
                1
            } else {
                -1
            }
        } else if ma == mb {
            0
        } else if ma > mb {
            1
        } else {
            -1
        }
    };
    if a.sign != 0 {
        -r
    } else {
        r
    }
}

/// `FPCompare`: returns NZCV in bits `[3:0]`.
fn fp_compare_f16(x: u16, y: u16, signal: bool, c: &mut Fpc) -> u64 {
    let a = fp_unpack_f16(x, c);
    let b = fp_unpack_f16(y, c);
    if a.ty >= T_QNAN || b.ty >= T_QNAN {
        if a.ty == T_SNAN || b.ty == T_SNAN || signal {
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

fn fp_maxmin_f16(x: u16, y: u16, ismax: bool, c: &mut Fpc) -> u16 {
    let a = fp_unpack_f16(x, c);
    let b = fp_unpack_f16(y, c);
    if let Some(r) = fp_nans2_f16(&a, &b, x, y, c) {
        return r;
    }
    if a.ty == T_ZERO && b.ty == T_ZERO {
        return fp_zero_f16(if ismax { a.sign & b.sign } else { a.sign | b.sign });
    }
    let cmp = fp_cmpval(&a, &b);
    let first = if ismax { cmp > 0 } else { cmp < 0 };
    let (w, raw) = if first { (&a, x) } else { (&b, y) };
    if w.ty == T_INF {
        fp_inf_f16(w.sign)
    } else if w.ty == T_ZERO {
        fp_zero_f16(w.sign)
    } else {
        raw
    }
}

fn fp_maxminnum_f16(mut x: u16, mut y: u16, ismax: bool, c: &mut Fpc) -> u16 {
    let a = fp_unpack_f16(x, c);
    let b = fp_unpack_f16(y, c);
    if a.ty == T_QNAN && b.ty != T_QNAN {
        x = fp_inf_f16(u8::from(ismax));
    } else if a.ty != T_QNAN && b.ty == T_QNAN {
        y = fp_inf_f16(u8::from(ismax));
    }
    fp_maxmin_f16(x, y, ismax, c)
}

/// Rounds magnitude `mant * 2^exp` (`mant != 0`, 1..=2047) to an integer.
/// Returns `(rounded_mag, overflowed_u64, inexact)`.
fn round_mag(s: u8, exp: i32, mant: u64, rm: u32) -> (u64, bool, bool) {
    if exp >= 0 {
        let p = 63 - (mant.leading_zeros() as i32);
        if exp + p >= 64 {
            return (0, true, false);
        }
        return (mant << (exp as u32), false, false);
    }
    let sh = -exp;
    let (im, half, more) = if sh >= 65 {
        (0u64, false, true)
    } else if sh == 64 {
        (0u64, (mant >> 63) != 0, (mant << 1) != 0)
    } else {
        let rsh = sh as u32; // 1..=63
        let h = 1u64 << (rsh - 1);
        (mant >> rsh, (mant & h) != 0, (mant & (h - 1)) != 0)
    };
    let inexact = half || more;
    let up = match rm {
        RM_P => inexact && s == 0,
        RM_M => inexact && s != 0,
        RM_Z => false,
        RM_A => half,
        _ => half && (more || (im & 1) != 0),
    };
    (im + u64::from(up), false, inexact)
}

fn fp_roundint_f16(x: u16, rm: u32, exact: bool, c: &mut Fpc) -> u16 {
    let a = fp_unpack_f16(x, c);
    if a.ty >= T_QNAN {
        return fp_nan_f16(a.ty, x, c);
    }
    if a.ty == T_INF {
        return fp_inf_f16(a.sign);
    }
    if a.ty == T_ZERO {
        return fp_zero_f16(a.sign);
    }
    let (im, _ovf, inexact) = round_mag(a.sign, a.exp, a.mant, rm);
    let r = if im == 0 { fp_zero_f16(a.sign) } else { fp_round_f16(c, a.sign, 0, im, RM_Z) };
    if inexact && exact {
        c.flags |= FPSR_IXC;
    }
    r
}

/// `FPToFixed` from binary16 to 32-bit or 64-bit integer (zero-extended from 32 bits when `!is_64`).
fn fp_tofixed_f16(x: u16, fbits: i32, uns: bool, rm: u32, is_64: bool, c: &mut Fpc) -> u64 {
    let a = fp_unpack_f16(x, c);
    let maxs: u64 = if is_64 { (1u64 << 63) - 1 } else { (1u64 << 31) - 1 };
    let mask: u64 = if is_64 { u64::MAX } else { 0xffff_ffff };
    if a.ty >= T_QNAN {
        c.flags |= FPSR_IOC;
        return 0;
    }
    if a.ty == T_INF {
        c.flags |= FPSR_IOC;
        if a.sign != 0 {
            return if uns { 0 } else { maxs + 1 };
        }
        return if uns { mask } else { maxs };
    }
    if a.ty == T_ZERO {
        return 0;
    }
    let (im, ovf64, inexact) = round_mag(a.sign, a.exp + fbits, a.mant, rm);
    if a.sign != 0 {
        if !ovf64 && im == 0 {
            // Rounds to -0 == 0, which is in range for both signed and unsigned.
        } else if ovf64 || uns || im > maxs + 1 {
            c.flags |= FPSR_IOC;
            return if uns { 0 } else { maxs + 1 };
        }
    } else if ovf64 || im > (if uns { mask } else { maxs }) {
        c.flags |= FPSR_IOC;
        return if uns { mask } else { maxs };
    }
    if inexact {
        c.flags |= FPSR_IXC;
    }
    let res = if a.sign != 0 { 0u64.wrapping_sub(im) } else { im };
    res & mask
}

/// `FixedToFP` from 32-bit or 64-bit integer to binary16.
fn fp_fromfixed_f16(raw: u64, is_64: bool, fbits: i32, uns: bool, c: &mut Fpc) -> u16 {
    let mut v = if is_64 { raw } else { raw & 0xffff_ffff };
    let sign_bit = if is_64 { 1u64 << 63 } else { 1u64 << 31 };
    let mut s = 0u8;
    if !uns && (v & sign_bit) != 0 {
        s = 1;
        v = if is_64 { 0u64.wrapping_sub(v) } else { (1u64 << 32).wrapping_sub(v) };
    }
    if v == 0 {
        return 0;
    }
    fp_round_f16(c, s, -fbits, v, fp_rmode(c))
}

/// ARMv8.3 `FJCVTZS`: converts binary64 to JS `ToInt32`, returning `(word, z_flag)`.
fn fp_fjcvtzs(x: u64, c: &mut Fpc) -> (u32, u64) {
    let a = fp_unpack_f64(x, c);
    if a.ty >= T_QNAN || a.ty == T_INF {
        c.flags |= FPSR_IOC;
        return (0, 0);
    }
    if a.ty == T_ZERO {
        // -0.0 or a subnormal flushed to zero is not an exact integer zero.
        let z = u64::from(a.sign == 0 && (x & ((1u64 << 52) - 1)) == 0);
        return (0, z);
    }
    let (low, frac_lost, big) = if a.exp >= 0 {
        // Normal F64 with exp >= 0 has |value| >= 2^52 > 2^31: always out of i32 range, exact integer.
        let low = if a.exp >= 32 { 0 } else { a.mant << (a.exp as u32) };
        (low, 0u64, true)
    } else if a.exp <= -64 {
        (0u64, 1u64, false)
    } else {
        let sh = (-a.exp) as u32; // 1..=63
        let low = a.mant >> sh;
        let frac = a.mant & ((1u64 << sh) - 1);
        let big = if a.sign != 0 { low > (1u64 << 31) } else { low > 0x7fff_ffff };
        (low, frac, big)
    };
    let r = (if a.sign != 0 { 0u64.wrapping_sub(low) } else { low }) as u32;
    let z = if big {
        c.flags |= FPSR_IOC;
        0
    } else if frac_lost != 0 {
        c.flags |= FPSR_IXC;
        0
    } else {
        1
    };
    (r, z)
}

#[inline(always)]
const fn vfpimm16(imm8: u32) -> u16 {
    let s = (imm8 >> 7) & 1;
    let b = (imm8 >> 6) & 1;
    let cd = (imm8 >> 4) & 3;
    let efgh = imm8 & 0xf;
    ((s << 15) | ((b ^ 1) << 14) | (b << 13) | (b << 12) | (cd << 10) | (efgh << 6)) as u16
}

#[inline(always)]
const fn cond_holds(pstate: u64, cond: u32) -> bool {
    let n = ((pstate >> 31) & 1) != 0;
    let z = ((pstate >> 30) & 1) != 0;
    let c = ((pstate >> 29) & 1) != 0;
    let v = ((pstate >> 28) & 1) != 0;
    let r = match (cond >> 1) & 7 {
        0 => z,
        1 => c,
        2 => n,
        3 => v,
        4 => c && !z,
        5 => n == v,
        6 => n == v && !z,
        _ => true,
    };
    if (cond & 1) != 0 && (cond & 15) != 15 {
        !r
    } else {
        r
    }
}

#[inline(always)]
fn gpr_r(regs: &[u64; 31], r: u32) -> u64 {
    let idx = (r & 31) as usize;
    if idx < 31 {
        regs[idx]
    } else {
        0
    }
}

#[inline(always)]
fn gpr_w(regs: &mut [u64; 31], r: u32, val: u64) {
    let idx = (r & 31) as usize;
    if idx < 31 {
        regs[idx] = val;
    }
}

#[inline(always)]
fn v_get_h(v: &[[u64; 2]; 32], r: u32) -> u16 {
    v[(r & 31) as usize][0] as u16
}

#[inline(always)]
fn v_get_d(v: &[[u64; 2]; 32], r: u32) -> u64 {
    v[(r & 31) as usize][0]
}

#[inline(always)]
fn v_put_h(v: &mut [[u64; 2]; 32], r: u32, h: u16) {
    let idx = (r & 31) as usize;
    v[idx][0] = u64::from(h);
    v[idx][1] = 0;
}

/// Emulates a scalar FEAT_FP16 instruction or ARMv8.3 `FJCVTZS`.
///
/// On `true`, updates `regs`/`v`/`pstate`/`fpsr` (caller advances `pc` by 4).
/// On `false`, leaves all state untouched.
pub fn emulate_scalar_fp16_or_fjcvtzs(
    regs: &mut [u64; 31],
    v: &mut [[u64; 2]; 32],
    pstate: &mut u64,
    fpsr: &mut u32,
    fpcr: u32,
    insn: u32,
) -> bool {
    let rd = insn & 31;
    let rn = (insn >> 5) & 31;
    let rm = (insn >> 16) & 31;
    let mut fc = Fpc { fpcr, flags: 0 };

    // 1. FJCVTZS Wd, Dn: 0 0 0 11110 01 1 11 110 000000 Rn Rd
    if (insn & 0xffff_fc00) == 0x1e7e_0000 {
        let (w, z) = fp_fjcvtzs(v_get_d(v, rn), &mut fc);
        gpr_w(regs, rd, u64::from(w));
        *pstate = (*pstate & !(0xfu64 << 28)) | (z << 30);
        *fpsr |= fc.flags;
        return true;
    }

    // 2. FMOV Hd, #imm8: 0 0 0 11110 11 1 imm8(20:13) 100 00000 Rd
    if (insn & 0xffe0_1fe0) == 0x1ee0_1000 {
        v_put_h(v, rd, vfpimm16((insn >> 13) & 0xff));
        return true;
    }

    // 3. FCMP / FCMPE Hn, Hm | #0.0: 0 0 0 11110 11 1 Rm 001000 Rn opc(4:3) 000
    if (insn & 0xffe0_fc07) == 0x1ee0_2000 {
        let opc = (insn >> 3) & 3;
        let a = v_get_h(v, rn);
        let b = if (opc & 1) != 0 { 0 } else { v_get_h(v, rm) };
        let nzcv = fp_compare_f16(a, b, (opc & 2) != 0, &mut fc);
        *pstate = (*pstate & !(0xfu64 << 28)) | (nzcv << 28);
        *fpsr |= fc.flags;
        return true;
    }

    // 4. FCCMP / FCCMPE Hn, Hm, #nzcv, cond: 0 0 0 11110 11 1 Rm cond(15:12) 01 Rn op(4) nzcv(3:0)
    if (insn & 0xffe0_0c00) == 0x1ee0_0400 {
        let nzcv = if cond_holds(*pstate, (insn >> 12) & 0xf) {
            fp_compare_f16(v_get_h(v, rn), v_get_h(v, rm), ((insn >> 4) & 1) != 0, &mut fc)
        } else {
            u64::from(insn & 0xf)
        };
        *pstate = (*pstate & !(0xfu64 << 28)) | (nzcv << 28);
        *fpsr |= fc.flags;
        return true;
    }

    // 5. 1-source: FMOV, FABS, FNEG, FSQRT, FRINT{N,P,M,Z,A,X,I}
    // 0 0 0 11110 11 1 opcode(20:15) 10000 Rn Rd
    if (insn & 0xffe0_7c00) == 0x1ee0_4000 {
        let a = v_get_h(v, rn);
        let res = match (insn >> 15) & 0x3f {
            0 => a,
            1 => fp_abs_f16(a),
            2 => fp_neg_f16(a),
            3 => fp_sqrt_f16(a, &mut fc),
            8 => fp_roundint_f16(a, RM_N, false, &mut fc),
            9 => fp_roundint_f16(a, RM_P, false, &mut fc),
            10 => fp_roundint_f16(a, RM_M, false, &mut fc),
            11 => fp_roundint_f16(a, RM_Z, false, &mut fc),
            12 => fp_roundint_f16(a, RM_A, false, &mut fc),
            14 => fp_roundint_f16(a, fp_rmode(&fc), true, &mut fc),
            15 => fp_roundint_f16(a, fp_rmode(&fc), false, &mut fc),
            _ => return false,
        };
        v_put_h(v, rd, res);
        *fpsr |= fc.flags;
        return true;
    }

    // 6. 2-source: FMUL, FDIV, FADD, FSUB, FMAX, FMIN, FMAXNM, FMINNM, FNMUL
    // 0 0 0 11110 11 1 Rm opcode(15:12) 10 Rn Rd
    if (insn & 0xffe0_0c00) == 0x1ee0_0800 {
        let a = v_get_h(v, rn);
        let b = v_get_h(v, rm);
        let res = match (insn >> 12) & 0xf {
            0 => fp_mul_f16(a, b, false, &mut fc),
            1 => fp_div_f16(a, b, &mut fc),
            2 => fp_addsub_f16(a, b, false, &mut fc),
            3 => fp_addsub_f16(a, b, true, &mut fc),
            4 => fp_maxmin_f16(a, b, true, &mut fc),
            5 => fp_maxmin_f16(a, b, false, &mut fc),
            6 => fp_maxminnum_f16(a, b, true, &mut fc),
            7 => fp_maxminnum_f16(a, b, false, &mut fc),
            8 => fp_mul_f16(a, b, true, &mut fc),
            _ => return false,
        };
        v_put_h(v, rd, res);
        *fpsr |= fc.flags;
        return true;
    }

    // 7. FCSEL Hd, Hn, Hm, cond: 0 0 0 11110 11 1 Rm cond(15:12) 11 Rn Rd
    if (insn & 0xffe0_0c00) == 0x1ee0_0c00 {
        let chosen = if cond_holds(*pstate, (insn >> 12) & 0xf) { v_get_h(v, rn) } else { v_get_h(v, rm) };
        v_put_h(v, rd, chosen);
        return true;
    }

    // 8. 3-source FMA: FMADD / FMSUB / FNMADD / FNMSUB Hd, Hn, Hm, Ha
    // 0 0 0 11111 11 o1(21) Rm(20:16) o0(15) Ra(14:10) Rn(9:5) Rd(4:0)
    if (insn & 0xffc0_0000) == 0x1fc0_0000 {
        let ra_idx = (insn >> 10) & 31;
        let mut ra = v_get_h(v, ra_idx);
        let mut x = v_get_h(v, rn);
        let y = v_get_h(v, rm);
        let o1 = (insn >> 21) & 1;
        let o0 = (insn >> 15) & 1;
        if o1 != 0 {
            ra = fp_neg_f16(ra);
        }
        if o1 != o0 {
            x = fp_neg_f16(x);
        }
        v_put_h(v, rd, fp_muladd_f16(ra, x, y, &mut fc));
        *fpsr |= fc.flags;
        return true;
    }

    // 9. Integer <-> FP16 & FMOV general: sf 0 0 11110 11 1 rmode(20:19) opcode(18:16) 000000 Rn Rd
    if (insn & 0x7fe0_fc00) == 0x1ee0_0000 {
        let is_64 = (insn >> 31) != 0;
        let rmode = (insn >> 19) & 3;
        let opc = (insn >> 16) & 7;
        if opc <= 1 {
            // FCVT{N,P,M,Z}{S,U} Wd/Xd, Hn
            let rm_mode = match rmode {
                0 => RM_N,
                1 => RM_P,
                2 => RM_M,
                _ => RM_Z,
            };
            let res = fp_tofixed_f16(v_get_h(v, rn), 0, (opc & 1) != 0, rm_mode, is_64, &mut fc);
            gpr_w(regs, rd, res);
            *fpsr |= fc.flags;
            return true;
        }
        if rmode == 0 {
            match opc {
                2 | 3 => {
                    // SCVTF / UCVTF Hd, Wn/Xn
                    let res = fp_fromfixed_f16(gpr_r(regs, rn), is_64, 0, opc == 3, &mut fc);
                    v_put_h(v, rd, res);
                    *fpsr |= fc.flags;
                    return true;
                }
                4 | 5 => {
                    // FCVTA{S,U} Wd/Xd, Hn
                    let res = fp_tofixed_f16(v_get_h(v, rn), 0, (opc & 1) != 0, RM_A, is_64, &mut fc);
                    gpr_w(regs, rd, res);
                    *fpsr |= fc.flags;
                    return true;
                }
                6 => {
                    // FMOV Wd/Xd, Hn (16-bit bit transfer, zero-extended)
                    gpr_w(regs, rd, u64::from(v_get_h(v, rn)));
                    return true;
                }
                7 => {
                    // FMOV Hd, Wn/Xn (low 16 bits, upper 112 bits zeroed)
                    v_put_h(v, rd, gpr_r(regs, rn) as u16);
                    return true;
                }
                _ => {}
            }
        }
        return false;
    }

    // 10. Fixed-point <-> FP16: sf 0 0 11110 11 0 rmode(20:19) opcode(18:16) scale(15:10) Rn Rd
    if (insn & 0x7fe0_0000) == 0x1ec0_0000 {
        let is_64 = (insn >> 31) != 0;
        let rmode = (insn >> 19) & 3;
        let opc = (insn >> 16) & 7;
        let scale = (insn >> 10) & 0x3f;
        if !is_64 && scale < 32 {
            return false;
        }
        let fbits = 64 - (scale as i32);
        if rmode == 0 && (opc == 2 || opc == 3) {
            // SCVTF / UCVTF Hd, Wn/Xn, #fbits
            let res = fp_fromfixed_f16(gpr_r(regs, rn), is_64, fbits, opc == 3, &mut fc);
            v_put_h(v, rd, res);
            *fpsr |= fc.flags;
            return true;
        }
        if rmode == 3 && (opc == 0 || opc == 1) {
            // FCVTZ{S,U} Wd/Xd, Hn, #fbits
            let res = fp_tofixed_f16(v_get_h(v, rn), fbits, opc == 1, RM_Z, is_64, &mut fc);
            gpr_w(regs, rd, res);
            *fpsr |= fc.flags;
            return true;
        }
        return false;
    }

    false
}
