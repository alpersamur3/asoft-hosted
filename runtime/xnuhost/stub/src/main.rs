// SPDX-License-Identifier: MIT
//! The stub: the only Linux code inside an iOS task process (stub.c in Rust). Freestanding, position independent,
//! linked into a flat blob (stub.ld; build.sh) that xnuhost's task factory copies to the stub region. It does three
//! things:
//! - `xs_entry`: turns a forked child into an empty address space with nothing but this region, installs the signal
//!   handlers and the seccomp filter, and becomes the service thread;
//! - the service thread: carries out xnuhost's orders (map, unmap, protect, new thread);
//! - `xs_handler`: every system call, fault and forced stop of an iOS thread lands here as a signal; it hands the
//!   register state to xnuhost through the thread's trap page and waits to be resumed.
//!
//! The design is gVisor's systrap platform and User-Mode Linux's skas mode; the code is new.
//!
//! The blob has no relocations: code and constants are reached PC-relative (the static relocation model, adrp/adr),
//! nothing is written outside the stack and the shared pages (no .data, no .bss), no pointer is stored in a constant,
//! and no code path can panic (build.sh refuses a blob with a .got, .data or .bss, or with a panic path). Shared words
//! the other side waits on are atomics; the rest of the trap page is plain memory, as in the C.
#![no_std]
#![no_main]

mod fp16;

use core::arch::{asm, global_asm};
use core::ptr::{addr_of, addr_of_mut, read_volatile};
use core::sync::atomic::{fence, AtomicU32, Ordering};
use xnuhost_abi::*;

const NR_FUTEX: usize = 98;
const NR_EXIT: usize = 93;
const NR_EXIT_GROUP: usize = 94;
const NR_SIGALTSTACK: usize = 132;
const NR_RT_SIGACTION: usize = 134;
const NR_SETRESUID: usize = 147;
const NR_SETRESGID: usize = 149;
const NR_PRCTL: usize = 167;
const NR_GETPID: usize = 172;
const NR_GETTID: usize = 178;
const NR_MUNMAP: usize = 215;
const NR_MMAP: usize = 222;
const NR_MPROTECT: usize = 226;
const NR_SECCOMP: usize = 277;

const FUTEX_WAIT: usize = 0;
const FUTEX_WAKE: usize = 1;
const PROT_RW: usize = 3;
const MAP_SHARED: usize = 1;
const MAP_PRIVATE: usize = 2;
const MAP_FIXED: usize = 0x10;
const MAP_ANONYMOUS: usize = 0x20;
const SIGILL: i32 = 4;
const SIGTRAP: i32 = 5;
const SIGBUS: i32 = 7;
const SIGFPE: i32 = 8;
const SIGSEGV: i32 = 11;
const SIGSYS: i32 = 31;
const SA_SIGINFO: u64 = 4;
const SA_RESTORER: u64 = 0x0400_0000;
const SA_ONSTACK: u64 = 0x0800_0000;
/// VM | FS | FILES | SIGHAND | THREAD | SYSVSEM | CHILD_CLEARTID
const CLONE_THREAD_FLAGS: usize = 0x0025_0f00;
const PR_SET_NO_NEW_PRIVS: usize = 38;
const PR_PAC_SET_ENABLED_KEYS: usize = 60;
const SECCOMP_SET_MODE_FILTER: usize = 1;
const FPSIMD_MAGIC: u32 = 0x4650_8001;
const ESR_MAGIC: u32 = 0x4553_5201;
const SVE_MAGIC: u32 = 0x5356_4501;
const ENOSYS: i64 = -38;
const EINVAL: i64 = -22;

extern "C" {
    /// the blob's first byte = the region's base (stub.ld)
    static __xs_start: u8;
}

/// A system call with six arguments.
///
/// # Safety
/// The call's arguments must be valid for it.
#[inline(always)]
unsafe fn sys6(nr: usize, a: usize, b: usize, c: usize, d: usize, e: usize, f: usize) -> i64 {
    let r: i64;
    // SAFETY: the caller passes arguments valid for the call; svc clobbers only x0 (memory and flags are assumed
    // clobbered by asm! without options).
    unsafe {
        asm!("svc #0", in("x8") nr, inlateout("x0") a => r, in("x1") b, in("x2") c, in("x3") d, in("x4") e,
             in("x5") f, options(nostack));
    }
    r
}

/// `sys(nr, args...)`: the missing arguments are 0.
macro_rules! sys {
    ($nr:expr $(, $a:expr)* $(,)?) => {{
        let args = [$($a as usize,)* 0, 0, 0, 0, 0, 0];
        // SAFETY: each call site passes the arguments its system call needs, pointers into the stub's region or the
        // task's shared pages.
        #[allow(unused_unsafe)]
        let r = unsafe { sys6($nr, args[0], args[1], args[2], args[3], args[4], args[5]) };
        r
    }};
}

/// The futex word at `p` as an atomic.
///
/// # Safety
/// `p` is a valid, aligned u32 that lives as long as the stub uses it (a shared page).
unsafe fn word<'a>(p: *mut u32) -> &'a AtomicU32 {
    // SAFETY: the caller's word; the other side uses it atomically too.
    unsafe { AtomicU32::from_ptr(p) }
}

fn futex_wait(w: &AtomicU32) {
    sys!(NR_FUTEX, w.as_ptr(), FUTEX_WAIT, 0, 0);
}

fn futex_wake(w: &AtomicU32) {
    sys!(NR_FUTEX, w.as_ptr(), FUTEX_WAKE, 0x7fff_ffff);
}

fn wait_for(w: &AtomicU32) {
    while w.load(Ordering::Acquire) == 0 {
        futex_wait(w);
    }
}

fn wake(w: &AtomicU32) {
    w.store(1, Ordering::Release);
    futex_wake(w);
}

fn counter() -> u64 {
    let v: u64;
    // SAFETY: reads the virtual counter, which EL0 may read.
    unsafe { asm!("isb", "mrs {}, cntvct_el0", out(reg) v, options(nostack)) };
    v
}

/// xnuhost-abi's stub.rs, the hand-off: store `event` on the futex word, then wake the other side only if it said it sleeps.
fn post(w: &AtomicU32, sleeping: &AtomicU32, event: u32) {
    w.store(event, Ordering::Release);
    fence(Ordering::SeqCst);
    if sleeping.load(Ordering::Relaxed) != 0 {
        futex_wake(w);
    }
}

/// Spins up to `ticks` for the word to become non-zero, then sleeps for it. Returns 1 if it slept.
fn await_word(w: &AtomicU32, sleeping: &AtomicU32, ticks: u64) -> u32 {
    if w.load(Ordering::Acquire) != 0 {
        return 0;
    }
    if ticks != 0 {
        let began = counter();
        while w.load(Ordering::Acquire) == 0 {
            if counter().wrapping_sub(began) > ticks {
                break;
            }
            // SAFETY: a hint instruction.
            unsafe { asm!("yield", options(nomem, nostack, preserves_flags)) };
        }
        if w.load(Ordering::Acquire) != 0 {
            return 0;
        }
    }
    sleeping.store(1, Ordering::Relaxed);
    fence(Ordering::SeqCst);
    while w.load(Ordering::Acquire) == 0 {
        futex_wait(w);
    }
    sleeping.store(0, Ordering::Relaxed);
    1
}

// ---- the signal frame, as the arm64 kernel lays it out ------------------------------------------
#[repr(C)]
#[allow(dead_code)] // the kernel's layout, read in part
struct KSiginfo {
    signo: i32,
    err: i32,
    code: i32,
    pad: i32,
    addr: u64,
    syscall: u32,
    arch: u32,
}

#[repr(C, align(16))]
#[allow(dead_code)]
struct Reserved([u8; 4096]);

#[repr(C)]
#[allow(dead_code)]
struct KSigcontext {
    fault_address: u64,
    regs: [u64; 31],
    sp: u64,
    pc: u64,
    pstate: u64,
    reserved: Reserved,
}

#[repr(C)]
#[allow(dead_code)]
struct KUcontext {
    flags: u64,
    link: u64,
    ss_sp: u64,
    ss_flags: i32,
    pad: i32,
    ss_size: u64,
    sigmask: [u8; 128],
    mc: KSigcontext,
}

/// The record of `magic` in the signal context's reserved area, or null.
///
/// # Safety
/// `mc` is the kernel's signal context.
unsafe fn find_record(mc: *mut KSigcontext, magic: u32) -> *mut u8 {
    // SAFETY: inside the context's reserved area, whose records the kernel wrote (head: u32 magic, u32 size).
    unsafe {
        let base = addr_of_mut!((*mc).reserved) as *mut u8;
        let mut at = 0usize;
        while at + 8 <= 4096 {
            let r = base.add(at) as *const u32;
            let (m, size) = (r.read(), r.add(1).read());
            if m == magic {
                return base.add(at);
            }
            if m == 0 || size < 8 {
                break;
            }
            at += size as usize;
        }
    }
    core::ptr::null_mut()
}

// xs_restorer: the signal return.
global_asm!(
    ".section .text.xs_restorer,\"ax\"",
    ".globl xs_restorer",
    ".type xs_restorer,%function",
    "xs_restorer:",
    "  mov x8, #139",
    "  svc #0",
);

extern "C" {
    fn xs_restorer();
    fn xs_clone(flags: usize, stack: usize, tid: *mut u32, tp: *mut XsTrapPage) -> i64;
}

fn config() -> *mut XsConfig {
    // SAFETY: the region's base plus the config's offset, inside the stub's region.
    unsafe { (addr_of!(__xs_start) as *mut u8).add(XS_CONFIG_OFF as usize) as *mut XsConfig }
}

// ---- in-stub ARMv8.0 PAC / LSE / RCpc fast path (only active when XsConfig.non_pac_emu != 0) ----

#[inline(always)]
const fn strip_pac(va: u64) -> u64 {
    if (va & (1u64 << 55)) != 0 {
        va | 0xffff_0000_0000_0000
    } else {
        va & 0x0000_ffff_ffff_ffff
    }
}

#[inline(always)]
const fn check_user_addr(va: u64, bytes: u64, align: bool, va_limit: u64) -> Option<u64> {
    let addr = va & 0x00ff_ffff_ffff_ffff;
    if align && (addr & (bytes - 1)) != 0 {
        return None;
    }
    if (addr & (1u64 << 55)) != 0 {
        return None;
    }
    let Some(end) = addr.checked_add(bytes) else {
        return None;
    };
    if va_limit != 0 && (addr >= va_limit || end > va_limit) {
        return None;
    }
    Some(addr)
}

#[inline(always)]
unsafe fn reg_r(mc: *const KSigcontext, r: u32) -> u64 {
    let r = r & 31;
    if r == 31 {
        0
    } else {
        // SAFETY: `r < 31`, matching `KSigcontext.regs: [u64; 31]` without bounds-check panic paths.
        unsafe { *addr_of!((*mc).regs).cast::<u64>().add(r as usize) }
    }
}

#[inline(always)]
unsafe fn reg_w(mc: *mut KSigcontext, r: u32, v: u64) {
    let r = r & 31;
    if r != 31 {
        // SAFETY: `r < 31`, matching `KSigcontext.regs: [u64; 31]` without bounds-check panic paths.
        unsafe { *addr_of_mut!((*mc).regs).cast::<u64>().add(r as usize) = v };
    }
}

#[inline(always)]
unsafe fn reg_sp_r(mc: *const KSigcontext, r: u32) -> u64 {
    let r = r & 31;
    if r == 31 {
        // SAFETY: `mc` is the live signal context.
        unsafe { (*mc).sp }
    } else {
        // SAFETY: `r < 31`, matching `KSigcontext.regs: [u64; 31]`.
        unsafe { *addr_of!((*mc).regs).cast::<u64>().add(r as usize) }
    }
}

#[inline(always)]
unsafe fn reg_sp_w(mc: *mut KSigcontext, r: u32, v: u64) {
    let r = r & 31;
    if r == 31 {
        // SAFETY: `mc` is the live signal context.
        unsafe { (*mc).sp = v };
    } else {
        // SAFETY: `r < 31`, matching `KSigcontext.regs: [u64; 31]`.
        unsafe { *addr_of_mut!((*mc).regs).cast::<u64>().add(r as usize) = v };
    }
}

#[inline(always)]
unsafe fn guarded_ldr_u64(fp: *mut u64, addr: u64) -> (u64, u64) {
    let fault: u64;
    let val: u64;
    // SAFETY: arms `fp` (`emu_fault_pc`) before reading `addr`; a nested SIGSEGV/SIGBUS redirects PC to `9:` with x0=1.
    unsafe {
        asm!(
            "adr x9, 9f",
            "str x9, [x1]",
            "ldr x2, [x2]",
            "mov x0, #0",
            "9:",
            "str xzr, [x1]",
            in("x1") fp,
            inout("x2") addr => val,
            out("x0") fault,
            out("x9") _,
            options(nostack, preserves_flags),
        );
    }
    (fault, val)
}

macro_rules! guarded_ldar_op {
    ($fp:expr, $addr:expr, $insn:literal) => {{
        let fault: u64;
        let val: u64;
        // SAFETY: arms `fp` (`emu_fault_pc`) before an ARMv8.0 load-acquire; nested SIGSEGV/SIGBUS jumps to `9:` with x0=1.
        unsafe {
            asm!(
                "adr x9, 9f",
                "str x9, [x1]",
                $insn,
                "mov x0, #0",
                "9:",
                "str xzr, [x1]",
                in("x1") $fp,
                inout("x2") $addr => val,
                out("x0") fault,
                out("x9") _,
                options(nostack, preserves_flags),
            );
        }
        (fault, val)
    }};
}

unsafe fn guarded_ldar(fp: *mut u64, addr: u64, size: u32) -> (u64, u64) {
    match size {
        0 => guarded_ldar_op!(fp, addr, "ldarb w2, [x2]"),
        1 => guarded_ldar_op!(fp, addr, "ldarh w2, [x2]"),
        2 => guarded_ldar_op!(fp, addr, "ldar w2, [x2]"),
        _ => guarded_ldar_op!(fp, addr, "ldar x2, [x2]"),
    }
}

macro_rules! guarded_cas_op {
    ($fp:expr, $addr:expr, $cmp:expr, $new:expr, $ldaxr:literal, $cmp_op:literal, $stlxr:literal) => {{
        let fault: u64;
        let old: u64;
        // SAFETY: arms `fp` before ARMv8.0 LL/SC CAS; nested SIGSEGV/SIGBUS (unmapped or COW page) jumps to `9:` with x0=1.
        unsafe {
            asm!(
                "adr x9, 9f",
                "str x9, [x1]",
                "1:",
                $ldaxr,
                $cmp_op,
                "b.ne 2f",
                $stlxr,
                "cbnz w9, 1b",
                "dmb ish",
                "b 3f",
                "2:",
                "clrex",
                "3:",
                "mov x0, #0",
                "9:",
                "str xzr, [x1]",
                in("x1") $fp,
                in("x2") $addr,
                in("x3") $cmp,
                in("x4") $new,
                out("x5") old,
                out("x0") fault,
                out("x9") _,
                options(nostack),
            );
        }
        (fault, old)
    }};
}

unsafe fn guarded_cas(fp: *mut u64, addr: u64, cmp: u64, new: u64, size: u32) -> (u64, u64) {
    match size {
        0 => guarded_cas_op!(fp, addr, cmp & 0xff, new & 0xff, "ldaxrb w5, [x2]", "cmp w5, w3", "stlxrb w9, w4, [x2]"),
        1 => guarded_cas_op!(
            fp,
            addr,
            cmp & 0xffff,
            new & 0xffff,
            "ldaxrh w5, [x2]",
            "cmp w5, w3",
            "stlxrh w9, w4, [x2]"
        ),
        2 => guarded_cas_op!(fp, addr, cmp, new, "ldaxr w5, [x2]", "cmp w5, w3", "stlxr w9, w4, [x2]"),
        _ => guarded_cas_op!(fp, addr, cmp, new, "ldaxr x5, [x2]", "cmp x5, x3", "stlxr w9, x4, [x2]"),
    }
}

unsafe fn guarded_casp64(fp: *mut u64, addr: u64, cmp0: u64, cmp1: u64, new0: u64, new1: u64) -> (u64, u64, u64) {
    let fault: u64;
    let old0: u64;
    let old1: u64;
    // SAFETY: arms `fp` before 128-bit ARMv8.0 ldaxp/stlxp CASP; nested SIGSEGV/SIGBUS jumps to `9:` with x0=1.
    unsafe {
        asm!(
            "adr x9, 9f",
            "str x9, [x1]",
            "1:",
            "ldaxp x6, x7, [x2]",
            "cmp x6, x3",
            "ccmp x7, x4, #0, eq",
            "b.ne 2f",
            "stlxp w9, x5, x8, [x2]",
            "cbnz w9, 1b",
            "dmb ish",
            "b 3f",
            "2:",
            "clrex",
            "3:",
            "mov x0, #0",
            "9:",
            "str xzr, [x1]",
            in("x1") fp,
            in("x2") addr,
            in("x3") cmp0,
            in("x4") cmp1,
            in("x5") new0,
            in("x8") new1,
            out("x6") old0,
            out("x7") old1,
            out("x0") fault,
            out("x9") _,
            options(nostack),
        );
    }
    (fault, old0, old1)
}

macro_rules! guarded_rmw_op {
    (
        $fp:expr,
        $addr:expr,
        $arg:expr,
        $op:expr,
        $ldaxr:literal,
        $add:literal,
        $orr:literal,
        $bic:literal,
        $eor:literal,
        $mov:literal,
        $scmp:literal,
        $ucmp:literal,
        $csel_gt:literal,
        $csel_lt:literal,
        $csel_hi:literal,
        $csel_lo:literal,
        $stlxr:literal
    ) => {{
        let fault: u64;
        let old: u64;
        // SAFETY: arms `fp` before ARMv8.0 LL/SC RMW; nested SIGSEGV/SIGBUS jumps to `9:` with x0=1.
        unsafe {
            asm!(
                "adr x9, 9f",
                "str x9, [x1]",
                "1:",
                $ldaxr,
                "cbnz w4, 10f",
                $add,
                "b 20f",
                "10:",
                "cmp w4, #3",
                "b.hi 14f",
                "cmp w4, #1",
                "b.eq 11f",
                "cmp w4, #2",
                "b.eq 12f",
                $orr,
                "b 20f",
                "11:",
                $bic,
                "b 20f",
                "12:",
                $eor,
                "b 20f",
                "14:",
                "cmp w4, #8",
                "b.ne 15f",
                $mov,
                "b 20f",
                "15:",
                "cmp w4, #6",
                "b.hs 17f",
                "cmp w4, #4",
                "b.ne 16f",
                $scmp,
                $csel_gt,
                "b 20f",
                "16:",
                $scmp,
                $csel_lt,
                "b 20f",
                "17:",
                "cmp w4, #6",
                "b.ne 18f",
                $ucmp,
                $csel_hi,
                "b 20f",
                "18:",
                $ucmp,
                $csel_lo,
                "20:",
                $stlxr,
                "cbnz w9, 1b",
                "dmb ish",
                "mov x0, #0",
                "9:",
                "str xzr, [x1]",
                in("x1") $fp,
                in("x2") $addr,
                in("x3") $arg,
                in("x4") $op as u64,
                out("x5") old,
                out("x0") fault,
                out("x6") _,
                out("x7") _,
                out("x8") _,
                out("x9") _,
                options(nostack),
            );
        }
        (fault, old)
    }};
}

unsafe fn guarded_rmw(fp: *mut u64, addr: u64, arg: u64, op: u32, size: u32) -> (u64, u64) {
    match size {
        0 => guarded_rmw_op!(
            fp,
            addr,
            arg & 0xff,
            op,
            "ldaxrb w5, [x2]",
            "add w6, w5, w3",
            "orr w6, w5, w3",
            "bic w6, w5, w3",
            "eor w6, w5, w3",
            "mov w6, w3",
            "sxtb w7, w5\nsxtb w8, w3\ncmp w7, w8",
            "cmp w5, w3",
            "csel w6, w5, w3, gt",
            "csel w6, w5, w3, lt",
            "csel w6, w5, w3, hi",
            "csel w6, w5, w3, lo",
            "stlxrb w9, w6, [x2]"
        ),
        1 => guarded_rmw_op!(
            fp,
            addr,
            arg & 0xffff,
            op,
            "ldaxrh w5, [x2]",
            "add w6, w5, w3",
            "orr w6, w5, w3",
            "bic w6, w5, w3",
            "eor w6, w5, w3",
            "mov w6, w3",
            "sxth w7, w5\nsxth w8, w3\ncmp w7, w8",
            "cmp w5, w3",
            "csel w6, w5, w3, gt",
            "csel w6, w5, w3, lt",
            "csel w6, w5, w3, hi",
            "csel w6, w5, w3, lo",
            "stlxrh w9, w6, [x2]"
        ),
        2 => guarded_rmw_op!(
            fp,
            addr,
            arg,
            op,
            "ldaxr w5, [x2]",
            "add w6, w5, w3",
            "orr w6, w5, w3",
            "bic w6, w5, w3",
            "eor w6, w5, w3",
            "mov w6, w3",
            "cmp w5, w3",
            "cmp w5, w3",
            "csel w6, w5, w3, gt",
            "csel w6, w5, w3, lt",
            "csel w6, w5, w3, hi",
            "csel w6, w5, w3, lo",
            "stlxr w9, w6, [x2]"
        ),
        _ => guarded_rmw_op!(
            fp,
            addr,
            arg,
            op,
            "ldaxr x5, [x2]",
            "add x6, x5, x3",
            "orr x6, x5, x3",
            "bic x6, x5, x3",
            "eor x6, x5, x3",
            "mov x6, x3",
            "cmp x5, x3",
            "cmp x5, x3",
            "csel x6, x5, x3, gt",
            "csel x6, x5, x3, lt",
            "csel x6, x5, x3, hi",
            "csel x6, x5, x3, lo",
            "stlxr w9, x6, [x2]"
        ),
    }
}

const STUB_EMU_NONE: u8 = 0;
const STUB_EMU_PAC: u8 = 1;
const STUB_EMU_LSE: u8 = 2;
const STUB_EMU_RCPC: u8 = 3;
const STUB_EMU_FP16: u8 = 4;

/// Fast-path ARMv8.3 PAC, ARMv8.1 LSE, ARMv8.3 RCpc `LDAPR`, scalar FEAT_FP16, and ARMv8.3 `FJCVTZS` emulation
/// directly inside the task's `xs_handler`, eliminating the ~40 us futex + `process_vm_readv/writev` round-trip to
/// `xnuhost` for every mapped userland trap.
/// Returns a non-zero `STUB_EMU_*` class when `(*mc)` was updated; returns `STUB_EMU_NONE` (leaving `(*mc)` untouched)
/// on any fault, alignment error, bounds check failure, or unhandled opcode so the regular `XH_TRAP_ILLEGAL` ->
/// `xnuhost` path runs cleanly.
unsafe fn emulate_in_stub(mc: *mut KSigcontext, fp: *mut u64, va_limit: u64, insn: u32) -> u8 {
    // SAFETY: `mc` is the live signal context, `fp` points to `(*tp).emu_fault_pc`.
    unsafe {
        // 1. ARMv8.1 LSE Compare-and-Swap: CASB / CASH / CAS (hottest in libdispatch / libobjc / libmalloc)
        if insn & 0x3fa0_7c00 == 0x08a0_7c00 {
            let size = (insn >> 30) & 3;
            let rs = (insn >> 16) & 31;
            let rn = (insn >> 5) & 31;
            let rt = insn & 31;
            let Some(addr) = check_user_addr(reg_sp_r(mc, rn), 1u64 << size, true, va_limit) else {
                return STUB_EMU_NONE;
            };
            let (fault, old) = guarded_cas(fp, addr, reg_r(mc, rs), reg_r(mc, rt), size);
            if fault != 0 {
                return STUB_EMU_NONE;
            }
            reg_w(mc, rs, old);
            (*mc).pc = (*mc).pc.wrapping_add(4);
            return STUB_EMU_LSE;
        }

        // 2. ARMv8.1 LSE Atomic Memory Operations: LDADD/LDCLR/LDEOR/LDSET/LDSMAX/LDSMIN/LDUMAX/LDUMIN/SWP
        if insn & 0x3f20_0c00 == 0x3820_0000 {
            let op = (insn >> 12) & 0xf;
            if op <= 8 {
                let size = (insn >> 30) & 3;
                let rs = (insn >> 16) & 31;
                let rn = (insn >> 5) & 31;
                let rt = insn & 31;
                let Some(addr) = check_user_addr(reg_sp_r(mc, rn), 1u64 << size, true, va_limit) else {
                    return STUB_EMU_NONE;
                };
                let (fault, old) = guarded_rmw(fp, addr, reg_r(mc, rs), op, size);
                if fault != 0 {
                    return STUB_EMU_NONE;
                }
                reg_w(mc, rt, old);
                (*mc).pc = (*mc).pc.wrapping_add(4);
                return STUB_EMU_LSE;
            }
        }

        // 3. Authenticated loads: LDRAA / LDRAB Xt, [Xn, #simm]!
        if insn & 0xff20_0400 == 0xf820_0400 {
            let s = (insn >> 22) & 1;
            let imm9 = (insn >> 12) & 0x1ff;
            let raw10 = (s << 9) | imm9;
            let simm10 = ((raw10 as i32) << 22) >> 22;
            let offset = (simm10 as i64) * 8;
            let writeback = (insn & (1 << 11)) != 0;
            let rn = (insn >> 5) & 31;
            let rt = insn & 31;
            let eff_va = strip_pac(reg_sp_r(mc, rn)).wrapping_add(offset as u64);
            let Some(addr) = check_user_addr(eff_va, 8, false, va_limit) else {
                return STUB_EMU_NONE;
            };
            let (fault, val) = guarded_ldr_u64(fp, addr);
            if fault != 0 {
                return STUB_EMU_NONE;
            }
            if writeback {
                reg_sp_w(mc, rn, eff_va);
            }
            reg_w(mc, rt, val);
            (*mc).pc = (*mc).pc.wrapping_add(4);
            return STUB_EMU_PAC;
        }

        // 4. ARMv8.1 LSE Compare-and-Swap Pair: CASP / CASPA / CASPL / CASPAL
        if insn & 0xbfa0_7c00 == 0x0820_7c00 {
            let is_64 = (insn & (1 << 30)) != 0;
            let rs = (insn >> 16) & 31;
            let rn = (insn >> 5) & 31;
            let rt = insn & 31;
            if (rs & 1) != 0 || (rt & 1) != 0 {
                return STUB_EMU_NONE;
            }
            let bytes = if is_64 { 16u64 } else { 8u64 };
            let Some(addr) = check_user_addr(reg_sp_r(mc, rn), bytes, true, va_limit) else {
                return STUB_EMU_NONE;
            };
            if !is_64 {
                let cmp = (reg_r(mc, rs) & 0xffff_ffff) | ((reg_r(mc, rs + 1) & 0xffff_ffff) << 32);
                let new = (reg_r(mc, rt) & 0xffff_ffff) | ((reg_r(mc, rt + 1) & 0xffff_ffff) << 32);
                let (fault, old) = guarded_cas(fp, addr, cmp, new, 3);
                if fault != 0 {
                    return STUB_EMU_NONE;
                }
                reg_w(mc, rs, old & 0xffff_ffff);
                reg_w(mc, rs + 1, old >> 32);
            } else {
                let (fault, old0, old1) =
                    guarded_casp64(fp, addr, reg_r(mc, rs), reg_r(mc, rs + 1), reg_r(mc, rt), reg_r(mc, rt + 1));
                if fault != 0 {
                    return STUB_EMU_NONE;
                }
                reg_w(mc, rs, old0);
                reg_w(mc, rs + 1, old1);
            }
            (*mc).pc = (*mc).pc.wrapping_add(4);
            return STUB_EMU_LSE;
        }

        // 5. ARMv8.3 RCpc Load-Acquire: LDAPR / LDAPRB / LDAPRH
        if insn & 0x3fff_fc00 == 0x38bf_c000 {
            let size = (insn >> 30) & 3;
            let rn = (insn >> 5) & 31;
            let rt = insn & 31;
            let Some(addr) = check_user_addr(reg_sp_r(mc, rn), 1u64 << size, true, va_limit) else {
                return STUB_EMU_NONE;
            };
            let (fault, val) = guarded_ldar(fp, addr, size);
            if fault != 0 {
                return STUB_EMU_NONE;
            }
            reg_w(mc, rt, val);
            (*mc).pc = (*mc).pc.wrapping_add(4);
            return STUB_EMU_RCPC;
        }

        // 6. Hint-space PAC instructions
        if insn & 0xffff_f01f == 0xd503_201f {
            let imm = (insn >> 5) & 0x7f;
            match imm {
                8 | 10 | 24 | 25 | 26 | 27 => {
                    (*mc).pc = (*mc).pc.wrapping_add(4);
                    return STUB_EMU_PAC;
                }
                7 | 28 | 29 | 30 | 31 => {
                    let lr = strip_pac(reg_r(mc, 30));
                    reg_w(mc, 30, lr);
                    (*mc).pc = (*mc).pc.wrapping_add(4);
                    return STUB_EMU_PAC;
                }
                12 | 14 => {
                    let x17 = strip_pac(reg_r(mc, 17));
                    reg_w(mc, 17, x17);
                    (*mc).pc = (*mc).pc.wrapping_add(4);
                    return STUB_EMU_PAC;
                }
                _ => return STUB_EMU_NONE,
            }
        }

        // 7. Data-processing (1 source) PAC instructions: 0xdac1_0000
        if insn & 0xffff_0000 == 0xdac1_0000 {
            let opcode = (insn >> 10) & 0x3f;
            let rn = (insn >> 5) & 31;
            let rd = insn & 31;
            if opcode <= 17 && (opcode < 8 || rn == 31) {
                let stripped = strip_pac(reg_r(mc, rd));
                reg_w(mc, rd, stripped);
                (*mc).pc = (*mc).pc.wrapping_add(4);
                return STUB_EMU_PAC;
            }
            return STUB_EMU_NONE;
        }

        // 8. PACGA Xd, Xn, Xm
        if insn & 0xffe0_fc00 == 0x9ac0_3000 {
            reg_w(mc, insn & 31, 0);
            (*mc).pc = (*mc).pc.wrapping_add(4);
            return STUB_EMU_PAC;
        }

        // 9. Authenticated branches & returns: RETAA/RETAB, BRAA*/BLRAA*
        if insn == 0xd65f_0bff || insn == 0xd65f_0fff {
            (*mc).pc = strip_pac(reg_r(mc, 30));
            return STUB_EMU_PAC;
        }
        if insn & 0xffff_f81f == 0xd61f_081f || insn & 0xffff_f800 == 0xd71f_0800 {
            let rn = (insn >> 5) & 31;
            (*mc).pc = strip_pac(reg_r(mc, rn));
            return STUB_EMU_PAC;
        }
        if insn & 0xffff_f81f == 0xd63f_081f || insn & 0xffff_f800 == 0xd73f_0800 {
            let rn = (insn >> 5) & 31;
            let target = strip_pac(reg_r(mc, rn));
            reg_w(mc, 30, (*mc).pc.wrapping_add(4));
            (*mc).pc = target;
            return STUB_EMU_PAC;
        }

        // 10. Scalar FEAT_FP16 + ARMv8.3 FJCVTZS (pure integer arithmetic; no hardware FP/SIMD registers touched).
        if fp16::is_candidate(insn) {
            if !find_record(mc, SVE_MAGIC).is_null() {
                return STUB_EMU_NONE;
            }
            let fp_rec = find_record(mc, FPSIMD_MAGIC);
            if fp_rec.is_null() {
                return STUB_EMU_NONE;
            }
            let base = addr_of!((*mc).reserved) as usize;
            let fp_addr = fp_rec as usize;
            let off = fp_addr.wrapping_sub(base);
            let rec_size = (fp_rec.add(4) as *const u32).read() as usize;
            if (fp_addr & 7) != 0 || rec_size < 16 + 32 * 16 || off > 4096 - (16 + 32 * 16) {
                return STUB_EMU_NONE;
            }
            let regs = &mut *addr_of_mut!((*mc).regs);
            let pstate = &mut *addr_of_mut!((*mc).pstate);
            let fpsr = &mut *(fp_rec.add(8) as *mut u32);
            let fpcr = (fp_rec.add(12) as *const u32).read();
            let v = &mut *(fp_rec.add(16) as *mut [[u64; 2]; 32]);
            if fp16::emulate_scalar_fp16_or_fjcvtzs(regs, v, pstate, fpsr, fpcr, insn) {
                (*mc).pc = (*mc).pc.wrapping_add(4);
                return STUB_EMU_FP16;
            }
        }
    }
    STUB_EMU_NONE
}

/// Every signal of an iOS thread. It runs on the thread's own signal stack, which is inside its area.
///
/// # Safety
/// Called by the kernel as an SA_SIGINFO handler.
#[no_mangle]
unsafe extern "C" fn xs_handler(signo: i32, info: *mut KSiginfo, uc: *mut KUcontext) {
    let sp: usize;
    // SAFETY: reads the stack pointer.
    unsafe { asm!("mov {}, sp", out(reg) sp, options(nomem, nostack, preserves_flags)) };
    let tp = (sp & !(XS_AREA_SIZE as usize - 1)) as *mut XsTrapPage;
    let config = config();
    // The service thread's stack (XS_BOOTSTACK_OFF) is below the thread areas: rounding it gives the stub's own base,
    // and the trap page's fields would be written over the stub's first code page. It has no trap page (it waits on
    // the service page, never runs iOS code), so a signal on it means a system call the seccomp filter should have
    // allowed: end the task, with a code of its own, instead of running a region this handler has just overwritten.
    // SAFETY: the config page is at a fixed offset of the stub's own region, filled in by xnuhost before the fork.
    let base = unsafe { (*config).base };
    if (tp as u64) < base + XS_THREADS_OFF || (tp as u64) >= base + XS_REGION_SIZE {
        sys!(NR_EXIT_GROUP, 74);
    }
    // SAFETY: tp is the thread's trap page (its area's first page, shared with xnuhost), uc the kernel's frame.
    unsafe {
        let mc = addr_of_mut!((*uc).mc);
        // Nested SIGSEGV/SIGBUS recovery for `emulate_in_stub` guarded memory accesses: jump to the landing pad
        // with x0 = 1 so the outer SIGILL handler falls through to xnuhost (`XH_TRAP_ILLEGAL` -> `XH_TRAP_FAULT`).
        if (signo == SIGSEGV || signo == SIGBUS) && (*tp).emu_fault_pc != 0 {
            (*mc).pc = (*tp).emu_fault_pc;
            (*mc).regs[0] = 1;
            (*tp).emu_fault_pc = 0;
            return;
        }
        // Fast-path MACH_ARM_TRAP_ABSTIME (-3) and MACH_ARM_TRAP_CONTTIME (-4) when XNU runs with a scaled
        // virtual timebase (droidvm-timebase-hz=24000000 over a 19.2 MHz counter): USER_TIMEBASE_NONE sends every
        // userspace mach_absolute_time()/mach_continuous_time() through svc #0x80. Hosted XNU never sleeps
        // (cpu_base_timebase == 0, mach_absolutetime_asleep == 0), so returning timebase_from_counter(CNTVCT_EL0)
        // here matches handle_mach_absolute_time_trap/handle_mach_continuous_time_trap exactly without a vCPU
        // round-trip. Apple's libsystem_kernel loads the trap number with 32-bit `movn w16, #2/#3` (zero-extending
        // to 0xffff_fffd / 0xffff_fffc), so match `(int32_t)x16` exactly as XNU's `handle_svc` does.
        if signo == SIGSYS && (*tp).booted != 0 {
            let num = (*config).timebase_num as u64;
            let den = (*config).timebase_den as u64;
            let x16 = (*mc).regs[16] as i32 as i64;
            if num != den
                && den != 0
                && (x16 == -3 || x16 == -4)
                && read_volatile((*mc).pc.wrapping_sub(4) as *const u32) == 0xd400_1001
            {
                let c = counter();
                (*mc).regs[0] = (c / den).wrapping_mul(num).wrapping_add((c % den).wrapping_mul(num) / den);
                return;
            }
        }
        // Fast-path ARMv8.3 PAC / ARMv8.1 LSE / ARMv8.3 RCpc / scalar FEAT_FP16 / FJCVTZS SIGILL traps directly inside
        // the task process (~2 us vs ~40 us cross-process futex + process_vm round-trip). Zero overhead when
        // `non_pac_emu == 0`.
        if signo == SIGILL && (*tp).booted != 0 && (*config).non_pac_emu != 0 {
            let orig_pc = (*mc).pc;
            let insn = read_volatile(orig_pc as *const u32);
            let kind = emulate_in_stub(mc, addr_of_mut!((*tp).emu_fault_pc), (*config).base, insn);
            if kind != STUB_EMU_NONE {
                match kind {
                    STUB_EMU_PAC => (*tp).emu_stub_pac = (*tp).emu_stub_pac.wrapping_add(1),
                    STUB_EMU_LSE => (*tp).emu_stub_lse = (*tp).emu_stub_lse.wrapping_add(1),
                    STUB_EMU_RCPC => (*tp).emu_stub_rcpc = (*tp).emu_stub_rcpc.wrapping_add(1),
                    STUB_EMU_FP16 => (*tp).emu_stub_fp16 = (*tp).emu_stub_fp16.wrapping_add(1),
                    _ => {}
                }
                (*tp).emu_stub_last_pc = orig_pc;
                (*tp).emu_stub_last_insn = insn;
                return;
            }
        }
        let st = addr_of_mut!((*tp).state);
        let trap = addr_of_mut!((*tp).trap);

        (*tp).t_enter = counter();
        copy_state(addr_of_mut!((*st).x) as *mut u8, addr_of!((*mc).regs) as *const u8, 31 * 8);
        (*st).sp = (*mc).sp;
        (*st).pc = (*mc).pc;
        (*st).pstate = (*mc).pstate;
        asm!("mrs {}, tpidr_el0", out(reg)(*st).tsd, options(nomem, nostack, preserves_flags));
        let fp = find_record(mc, FPSIMD_MAGIC);
        if !fp.is_null() {
            copy_state(addr_of_mut!((*st).fpsr) as *mut u8, fp.add(8), 4);
            copy_state(addr_of_mut!((*st).fpcr) as *mut u8, fp.add(12), 4);
            copy_state(addr_of_mut!((*st).v) as *mut u8, fp.add(16), 32 * 16);
        }
        let esr = find_record(mc, ESR_MAGIC);
        (*trap).signo = signo as u32;
        (*trap).esr = 0;
        if !esr.is_null() {
            copy_state(addr_of_mut!((*trap).esr) as *mut u8, esr.add(8), 8);
        }
        (*trap).far = 0;
        (*trap).svc = 0;
        (*trap).access = 0;
        (*trap).insn = 0;
        (*trap).exit_status = 0;

        let pc = (*st).pc;
        let insn_at = |at: u64| read_volatile(at as *const u32);
        if (*tp).booted == 0 {
            (*tp).booted = 1;
            (*trap).kind = XH_TRAP_BOOT;
        } else if signo == SIGSYS {
            (*trap).kind = XH_TRAP_SYSCALL;
            (*trap).far = pc.wrapping_sub(4);
            (*trap).insn = insn_at(pc.wrapping_sub(4));
            if (*trap).insn & 0xffe0_001f == 0xd400_0001 {
                (*trap).svc = ((*trap).insn >> 5) & 0xffff;
            }
        } else if signo == SIGSEGV || signo == SIGBUS {
            (*trap).kind = XH_TRAP_FAULT;
            (*trap).far = (*info).addr;
            (*trap).access = fault_access((*trap).esr, (*info).addr, pc); // a cache maintenance fault (ISS.CM) is a read
        } else if signo == SIGILL {
            (*trap).kind = XH_TRAP_ILLEGAL;
            (*trap).far = pc;
            (*trap).insn = insn_at(pc);
        } else if signo == SIGTRAP {
            (*trap).kind = XH_TRAP_BRK;
            (*trap).far = pc;
            // Linux's SIGTRAP carries no syndrome of its own: its esr_context is the task's last fault's (cpu.rs says
            // why), which the kernel would report as that fault. The instruction gives the kernel the brk's immediate.
            (*trap).esr = 0;
            (*trap).insn = insn_at(pc);
        } else if signo == SIGFPE {
            (*trap).kind = XH_TRAP_FPE;
            (*trap).far = pc;
        } else if signo == (*config).kick_signal as i32 {
            (*trap).kind = XH_TRAP_INTERRUPT;
        } else {
            (*trap).kind = XH_TRAP_ILLEGAL;
        }

        let to_task = word(addr_of_mut!((*tp).to_task));
        let to_host = word(addr_of_mut!((*tp).to_host));
        let host_sleeping = word(addr_of_mut!((*tp).host_sleeping));
        to_task.store(0, Ordering::Release);
        if (*trap).kind == XH_TRAP_BOOT {
            wake(to_host); // thread_create waits for this one in a timed futex (XS_HOST_TRAPPED == 1)
        } else {
            post(to_host, host_sleeping, XS_HOST_TRAPPED);
        }
        (*tp).slept = await_word(to_task, word(addr_of_mut!((*tp).task_sleeping)), (*tp).spin_ticks);
        (*tp).t_woken = counter();
        if (*tp).command == XS_EXIT {
            sys!(NR_EXIT, 0);
        }

        // Maps, and unmaps given while none of the task's threads ran, that the kernel gave for this task since its
        // last order (task.rs, map-defer): carried out here, in their order, before the thread runs again, while
        // xnuhost holds the task's order lock; then XS_HOST_OPS_ACK is published on to_host so a host FUTEX_WAIT
        // cannot miss the wakeup.
        let nops = (*tp).nops;
        if nops != 0 {
            let ops = (tp as *mut u8).add(XS_OPS_OFF as usize) as *mut XsOp;
            for i in 0..nops.min(XS_THREAD_OPS) as usize {
                let op = ops.add(i);
                let r = match (*op).op {
                    XS_OP_MAP => ram_mmap(config, (*op).va, (*op).size, ((*op).prot & 7) as usize, (*op).offset),
                    XS_OP_UNMAP => sys!(NR_MUNMAP, (*op).va, (*op).size),
                    _ => ENOSYS,
                };
                (*op).result = if r > 0 { 0 } else { r };
            }
            (*tp).nops = 0;
            word(addr_of_mut!((*tp).ops_done)).store(1, Ordering::Release);
            post(to_host, host_sleeping, XS_HOST_OPS_ACK);
        }

        if (*tp).pac_set != 0 {
            (*tp).pac_set = 0;
            sys!(NR_PRCTL, PR_PAC_SET_ENABLED_KEYS, 0xf, (*tp).pac_enabled & 0xf, 0, 0);
        }
        copy_state(addr_of_mut!((*mc).regs) as *mut u8, addr_of!((*st).x) as *const u8, 31 * 8);
        (*mc).sp = (*st).sp;
        (*mc).pc = (*st).pc;
        (*mc).pstate = (*st).pstate & 0xf000_0000; // NZCV; EL0t, interrupts unmasked
        if !fp.is_null() {
            copy_state(fp.add(8), addr_of!((*st).fpsr) as *const u8, 4);
            copy_state(fp.add(12), addr_of!((*st).fpcr) as *const u8, 4);
            copy_state(fp.add(16), addr_of!((*st).v) as *const u8, 32 * 16);
        }
        // A thread with live SVE state (none of iOS's code has any, but the host's may) is restored from the SVE
        // record instead: V[n] is the low 128 bits of Z[n]. Record: head, u16 vl, ..., then Z0..Z31.
        let sve = find_record(mc, SVE_MAGIC);
        if !sve.is_null() {
            let size = (sve.add(4) as *const u32).read() as usize;
            let vl = (sve.add(8) as *const u16).read() as usize;
            if vl >= 16 && size >= 16 + 32 * vl {
                for n in 0..32 {
                    copy_state(sve.add(16 + n * vl), (addr_of!((*st).v) as *const u8).add(n * 16), 16);
                }
            }
        }
        asm!("msr tpidr_el0, {}", in(reg) (*st).tsd, options(nomem, nostack, preserves_flags));
    }
}

// ---- threads ------------------------------------------------------------------------------------
/// A new thread starts here on its own signal stack: it registers that stack and stops with a breakpoint, which the
/// handler reports as XH_TRAP_BOOT. It never comes back from the handler: xnuhost replaces its whole register state.
///
/// # Safety
/// `tp` is the new thread's trap page, mapped by new_thread.
#[no_mangle]
unsafe extern "C" fn xs_thread_start(tp: *mut XsTrapPage) -> ! {
    #[repr(C)]
    struct Stack {
        sp: u64,
        flags: i32,
        pad: i32,
        size: u64,
    }
    let stack = Stack { sp: tp as u64 + XS_SIGSTACK_OFF, flags: 0, pad: 0, size: XS_SIGSTACK_SIZE };
    sys!(NR_SIGALTSTACK, &stack as *const Stack, 0);
    // SAFETY: the trap page's tid word.
    unsafe { word(addr_of_mut!((*tp).tid)) }.store(sys!(NR_GETTID) as u32, Ordering::Release);
    // SAFETY: a breakpoint: the handler reports it as the thread's first stop.
    unsafe { asm!("brk #0xf00", options(nostack)) };
    loop {
        sys!(NR_EXIT, 1);
    }
}

// xs_clone(flags, stack, tid, tp): clone(2); the child runs xs_thread_start(tp).
global_asm!(
    ".section .text.xs_clone,\"ax\"",
    ".globl xs_clone",
    ".type xs_clone,%function",
    "xs_clone:",
    "  mov x9, x3", // the child's argument survives in a register
    "  mov x4, x2", // ctid (arm64 order: flags, stack, ptid, tls, ctid)
    "  mov x3, #0",
    "  mov x8, #220",
    "  svc #0",
    "  cbz x0, 1f",
    "  ret",
    "1:",
    "  mov x29, #0",
    "  mov x30, #0",
    "  mov x0, x9",
    "  b xs_thread_start",
);

fn new_thread(config: *mut XsConfig, index: u64, offset: u64) -> i64 {
    if index >= XS_MAX_THREADS {
        return EINVAL;
    }
    // SAFETY: the config page is the stub's own.
    let (base, trap_fd) = unsafe { ((*config).base, (*config).trap_fd) };
    let area = (base + XS_THREADS_OFF + index * XS_AREA_SIZE) as usize;
    let r = sys!(NR_MMAP, area, XS_SLOT_SIZE, PROT_RW, MAP_SHARED | MAP_FIXED, trap_fd, offset);
    if r < 0 {
        return r;
    }
    let r = sys!(
        NR_MMAP,
        area + XS_SIGSTACK_OFF as usize,
        XS_SIGSTACK_SIZE,
        PROT_RW,
        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED,
        -1i64,
        0
    );
    if r < 0 {
        return r;
    }
    let tp = area as *mut XsTrapPage;
    let stack = area + (XS_SIGSTACK_OFF + XS_SIGSTACK_SIZE) as usize;
    // SAFETY: the area was just mapped: the trap page and the signal stack the child starts on.
    let r = unsafe { xs_clone(CLONE_THREAD_FLAGS, stack, addr_of_mut!((*tp).tid), tp) };
    if r < 0 {
        r
    } else {
        0
    }
}

// ---- the service thread -------------------------------------------------------------------------
/// One map of the RAM, split at the dma-buf chunks' boundaries where the RAM is several (`ram-heap=1`, mem.rs): a
/// system-heap dma-buf's mmap walks its scatter-gather list from the buffer's start, and one 2.3 GiB buffer's pages are
/// 4 KiB on a phone that has run Android, so a page 1 GiB in cost 1.1 ms there against 4 us at the start; 4 MiB chunks
/// bound every map to one chunk's list. One memfd (or one dma-buf) is the single call. 0 or -errno.
fn ram_mmap(config: *mut XsConfig, va: u64, size: u64, prot: usize, offset: u64) -> i64 {
    // SAFETY: the config page is the stub's own, written before its first thread runs.
    let (shift, n, one) = unsafe { ((*config).ram_chunk_shift, (*config).ram_chunks, (*config).ram_fd) };
    if shift == 0 || n == 0 {
        let r = sys!(NR_MMAP, va, size, prot, MAP_SHARED | MAP_FIXED | XS_MAP_POPULATE as usize, one, offset);
        return if r < 0 { r } else { 0 };
    }
    let mask = (1u64 << shift) - 1;
    let (start, mut at, mut left, mut off) = (va, va, size, offset);
    while left != 0 {
        let chunk = (off >> shift) as usize;
        if chunk >= n as usize {
            return EINVAL;
        }
        // SAFETY: the descriptors' page (XS_RAM_FDS_OFF) is the stub's own, written before its first thread runs.
        let fd = unsafe { *(((*config).base + XS_RAM_FDS_OFF) as *const i32).add(chunk) };
        let take = left.min((1u64 << shift) - (off & mask));
        let r = sys!(NR_MMAP, at, take, prot, MAP_SHARED | MAP_FIXED | XS_MAP_POPULATE as usize, fd, off & mask);
        if r < 0 {
            if at != start {
                // The earlier chunks were mapped by this call alone (MAP_FIXED at the operation's address): take them
                // out again, as the one mmap would never have made them.
                let _ = sys!(NR_MUNMAP, start, at - start);
            }
            return r;
        }
        at += take;
        left -= take;
        off += take;
    }
    0
}

fn service(config: *mut XsConfig, sp: *mut XsServicePage) -> ! {
    // SAFETY: sp is the task's service page (mapped by xs_main), config the stub's own page.
    unsafe {
        let request = word(addr_of_mut!((*sp).request));
        loop {
            wait_for(request);
            let ops = addr_of_mut!((*sp).ops) as *mut XsOp;
            for i in 0..((*sp).count as usize).min(XS_OPS_MAX) {
                let op = ops.add(i);
                match (*op).op {
                    XS_OP_MAP => {
                        (*op).result =
                            ram_mmap(config, (*op).va, (*op).size, ((*op).prot & 7) as usize, (*op).offset);
                    }
                    XS_OP_UNMAP => (*op).result = sys!(NR_MUNMAP, (*op).va, (*op).size),
                    XS_OP_PROTECT => (*op).result = sys!(NR_MPROTECT, (*op).va, (*op).size, (*op).prot & 7),
                    XS_OP_CLONE => (*op).result = new_thread(config, (*op).va, (*op).offset),
                    XS_OP_EXIT => {
                        sys!(NR_EXIT_GROUP, 0);
                    }
                    _ => (*op).result = ENOSYS,
                }
            }
            request.store(0, Ordering::Release);
            wake(word(addr_of_mut!((*sp).done)));
        }
    }
}

/// The service thread's start (xs_entry's): the task's address space emptied, the handlers, the identity and the
/// seccomp filter set up, then the orders.
#[no_mangle]
extern "C" fn xs_main() -> ! {
    let config = config();
    // SAFETY: the config page, which xnuhost wrote before the fork.
    let (base, trap_fd, service_slot, kick, uid, filter_length) = unsafe {
        let c = &*config;
        (c.base, c.trap_fd, c.service_slot, c.kick_signal, c.uid, c.filter_length)
    };
    let end = base + XS_REGION_SIZE;

    // Everything the child inherited from the factory goes: the task's address space is XNU's to fill.
    sys!(NR_MUNMAP, 0, base);
    for bits in [52u32, 48, 47, 42, 39, 36] {
        let top = 1u64 << bits;
        if top > end && sys!(NR_MUNMAP, end, top - end) == 0 {
            break;
        }
    }

    let sp = (base + XS_SERVICE_OFF) as *mut XsServicePage;
    let mut r =
        sys!(NR_MMAP, sp, XS_SLOT_SIZE, PROT_RW, MAP_SHARED | MAP_FIXED, trap_fd, service_slot as u64 * XS_SLOT_SIZE);
    if r < 0 {
        sys!(NR_EXIT_GROUP, 70);
    }

    #[repr(C)]
    struct Action {
        handler: usize,
        flags: u64,
        restorer: usize,
        mask: u64,
    }
    let action = Action {
        handler: xs_handler as *const () as usize,
        flags: SA_SIGINFO | SA_ONSTACK | SA_RESTORER,
        restorer: xs_restorer as *const () as usize,
        mask: !0, // no nesting: a second signal waits for sigreturn
    };
    let sigill_action = Action {
        // Allow synchronous SIGSEGV/SIGBUS inside `emulate_in_stub` to nest into `xs_handler`'s `emu_fault_pc`
        // landing pad; all other signals remain masked until sigreturn.
        mask: !(1u64 << ((SIGSEGV - 1) as u32)) & !(1u64 << ((SIGBUS - 1) as u32)),
        ..action
    };
    for signal in [SIGSYS, SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE, kick as i32] {
        if r < 0 {
            break;
        }
        let act = if signal == SIGILL { &sigill_action } else { &action };
        r = sys!(NR_RT_SIGACTION, signal, act as *const Action, 0, 8);
    }
    if r >= 0 && uid >= 0 {
        r = sys!(NR_SETRESGID, uid, uid, uid);
        if r >= 0 {
            r = sys!(NR_SETRESUID, uid, uid, uid);
        }
    }
    if r >= 0 && filter_length != 0 {
        #[repr(C)]
        struct Program {
            length: u16,
            filter: *const XsFilterInsn,
        }
        // SAFETY: the address of the filter, which lives in the config page.
        let filter = unsafe { addr_of!((*config).filter) } as *const XsFilterInsn;
        let program = Program { length: filter_length as u16, filter };
        r = sys!(NR_PRCTL, PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
        if r >= 0 {
            r = sys!(NR_SECCOMP, SECCOMP_SET_MODE_FILTER, 0, &program as *const Program);
        }
    }
    // SAFETY: the service page was just mapped.
    unsafe {
        (*sp).pid = sys!(NR_GETPID) as i32;
        (*sp).setup_error = if r < 0 { r as i32 } else { 0 };
        wake(word(addr_of_mut!((*sp).ready)));
    }
    if r < 0 {
        sys!(NR_EXIT_GROUP, 71);
    }
    service(config, sp)
}

// The blob's first instruction: move to the service thread's stack and go.
global_asm!(
    ".section .text.entry,\"ax\"",
    ".globl xs_entry",
    ".type xs_entry,%function",
    "xs_entry:",
    "  adr x9, xs_entry", // = the region's base
    "  mov x10, #{stack_top}",
    "  add sp, x9, x10",
    "  mov x29, #0",
    "  mov x30, #0",
    "  b xs_main",
    stack_top = const XS_BOOTSTACK_OFF + XS_BOOTSTACK_SIZE,
);

/// No code path of the stub panics (build.sh checks the blob has none); a panic would end the task.
#[panic_handler]
fn panic(_: &core::panic::PanicInfo) -> ! {
    loop {
        sys!(NR_EXIT_GROUP, 72);
    }
}
