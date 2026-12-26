// SPDX-License-Identifier: MIT
//! What xnuhost and the stub inside every iOS task process share (the C's `stub_abi.h`): the layout of the stub's
//! region of the task's address space and the pages both sides read and write. Both sides are Rust and use this
//! module, so there is no header to check it against: the asserts below check that the pages fit, its tests the
//! syndromes and the deferred queue's joins.

use crate::hostcall::{XhTrap, XhUserState, XH_PROT_EXEC, XH_PROT_READ, XH_PROT_WRITE};

// The region: 1 GiB at the top of what iOS may not use (xh_info.user_va_limit is its base).
pub const XS_REGION_SIZE: u64 = 0x4000_0000;
/// the stub's code, read + execute
pub const XS_TEXT_MAX: u64 = 0x10000;
/// struct xs_config, private
pub const XS_CONFIG_OFF: u64 = 0x10000;
/// ram-heap: the RAM's dma-buf chunk descriptors, `XS_RAM_CHUNKS_MAX` i32s (one page), private
pub const XS_RAM_FDS_OFF: u64 = 0x11000;
/// The most dma-buf chunks a RAM file has (`ram-heap`): 1024 x 4 MiB = 4 GiB. A page of descriptors in the
/// stub's region (mem.rs, `RAM_CHUNK_SHIFT`).
pub const XS_RAM_CHUNKS_MAX: usize = 1024;
/// the service thread's stack
pub const XS_BOOTSTACK_OFF: u64 = 0x20000;
pub const XS_BOOTSTACK_SIZE: u64 = 0x10000;
/// struct xs_service_page (a slot of the trap memfd)
pub const XS_SERVICE_OFF: u64 = 0x100000;
/// thread areas
pub const XS_THREADS_OFF: u64 = 0x200000;
/// per thread: trap page, guard, signal stack, guard
pub const XS_AREA_SIZE: u64 = 0x40000;
/// a slot of the trap memfd
pub const XS_SLOT_SIZE: u64 = 0x4000;
pub const XS_SIGSTACK_OFF: u64 = 0x8000;
pub const XS_SIGSTACK_SIZE: u64 = 0x34000;
pub const XS_MAX_THREADS: u64 = (XS_REGION_SIZE - XS_THREADS_OFF) / XS_AREA_SIZE;

pub const XS_FILTER_MAX: usize = 64;

/// `struct xs_filter_insn`: a classic BPF instruction (struct sock_filter).
#[repr(C)]
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct XsFilterInsn {
    pub code: u16,
    pub jt: u8,
    pub jf: u8,
    pub k: u32,
}

/// `struct xs_config`.
#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct XsConfig {
    /// of the region
    pub base: u64,
    pub ram_fd: i32,
    pub trap_fd: i32,
    /// this task's service page in the trap memfd
    pub service_slot: u32,
    /// the signal xnuhost sends to force a trap
    pub kick_signal: u32,
    /// setresuid/setresgid target, -1 = keep
    pub uid: i32,
    /// 0 = no seccomp (hosts without it; svc is then not trapped)
    pub filter_length: u32,
    /// Virtual timebase scale (droidvm-timebase-hz / CNTFRQ_EL0, e.g. 5/4 for 24 MHz over 19.2 MHz).
    /// When timebase_num != timebase_den and timebase_den != 0, xs_handler fast-paths MACH_ARM_TRAP_ABSTIME (-3)
    /// and MACH_ARM_TRAP_CONTTIME (-4) directly from CNTVCT_EL0 without a vCPU round-trip.
    pub timebase_num: u32,
    pub timebase_den: u32,
    /// Non-zero when xnuhost runs in ARMv8.0 software PAC/LSE/RCpc emulation mode (`non-pac-emu`); enables the
    /// in-stub `SIGILL` fast path inside `xs_handler` (0 on hardware-PAC hosts such as Galaxy S24 Ultra).
    pub non_pac_emu: u32,
    pub _pad_emu: u32,
    /// ram-heap=1: byte `off` of the RAM file is in dma-buf `off >> ram_chunk_shift`, at descriptor
    /// `((b + XS_RAM_FDS_OFF) as *const i32)[off >> ram_chunk_shift]`, offset `off & ((1 << shift) - 1)`. 0: the one
    /// memfd `ram_fd` (or the one dma-buf a test gives the renderer).
    pub ram_chunk_shift: u32,
    /// ram-heap=1: how many of the descriptors at XS_RAM_FDS_OFF are the RAM's (0 with a memfd).
    pub ram_chunks: u32,
    pub filter: [XsFilterInsn; XS_FILTER_MAX],
}

/// `struct xs_op`.
#[repr(C)]
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct XsOp {
    pub op: u32,
    pub prot: u32,
    pub va: u64,
    pub size: u64,
    pub offset: u64,
    /// 0 or a negative errno
    pub result: i64,
}

/// `struct xs_trap_page`: one per iOS thread, shared (trap memfd slot): the first page of the thread's area in the
/// task. The hand-off each way (docs/booter.md 2.6a): the side that waits spins on its word for a while (xnuhost:
/// spin-host; the stub: spin_ticks, which xnuhost sets), then says it sleeps (host_sleeping, task_sleeping) and waits
/// in a futex; the side that posts stores the word, then issues FUTEX_WAKE only if the other says it sleeps. Both use
/// a full barrier between their store and their load (store word / load flag; store flag / load word), so one of
/// them always sees the other's store.
#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct XsTrapPage {
    /// futex: xnuhost sets 1 to release the thread
    pub to_task: u32,
    /// futex: the stub sets XS_HOST_OPS_ACK when deferred maps finish, or XS_HOST_TRAPPED when the thread has trapped
    pub to_host: u32,
    /// Linux thread id; the kernel zeroes it when the thread exits
    pub tid: u32,
    /// XS_RUN or XS_EXIT, read by the stub when released
    pub command: u32,
    /// apply PR_PAC_SET_ENABLED_KEYS before running
    pub pac_set: u32,
    pub pac_enabled: u32,
    pub booted: u32,
    pub reserved: u32,
    /// xnuhost waits for to_host in a futex (else it spins or is not waiting)
    pub host_sleeping: u32,
    /// the stub waits for to_task in a futex
    pub task_sleeping: u32,
    /// the stub: its last wait for a release ended in a futex sleep
    pub slept: u32,
    /// xnuhost: maps the released thread carries out before it runs (XS_OPS_OFF)
    pub nops: u32,
    /// the stub: set when they are done (results in each op), then to_host is woken
    pub ops_done: u32,
    pub reserved2: u32,
    /// xnuhost: counter ticks the stub spins for its release before it sleeps
    pub spin_ticks: u64,
    /// the stub: CNTVCT_EL0 when its handler began, when it saw its release
    pub t_enter: u64,
    pub t_woken: u64,
    /// the stub: non-zero recovery PC while an in-stub ARMv8.0 memory access is armed for nested SIGSEGV/SIGBUS
    pub emu_fault_pc: u64,
    /// the stub (`non_pac_emu != 0` only): in-stub `SIGILL` fast-path hit counters and last trapped `(pc, insn)` sample,
    /// read by `xnuhost` on the 60 s `non-pac-emu:` line and banked when the thread exits. Untouched when `non_pac_emu == 0`.
    pub emu_stub_pac: u64,
    pub emu_stub_lse: u64,
    pub emu_stub_rcpc: u64,
    pub emu_stub_fp16: u64,
    pub emu_stub_last_pc: u64,
    pub emu_stub_last_insn: u32,
    pub _pad_emu_stub: u32,
    pub trap: XhTrap,
    pub state: XhUserState,
}
pub const XS_RUN: u32 = 0;
pub const XS_EXIT: u32 = 1;
/// `XsTrapPage.to_host` futex values: publishing the deferred-map acknowledgement on `to_host` itself lets
/// `FUTEX_WAIT(to_host, event)` return `EAGAIN` if the stub finishes its maps before the host enters the wait
/// (YMGPwcca/OneiOS 9e5a9933: previously `ops_done = 1` + `FUTEX_WAKE(to_host)` while `to_host == 0` could lose
/// the wakeup and stall the host vCPU up to 200 ms holding the task lock).
pub const XS_HOST_PENDING: u32 = 0;
pub const XS_HOST_TRAPPED: u32 = 1;
pub const XS_HOST_OPS_ACK: u32 = 2;

/// True when `to_host` shows the released thread has finished any deferred ops (either acknowledged or already trapped).
#[inline]
pub const fn xs_host_event_has_ack(event: u32) -> bool {
    event == XS_HOST_OPS_ACK || event == XS_HOST_TRAPPED
}
// Deferred maps and unmaps (XS_OP_MAP, XS_OP_UNMAP) after the trap page, in the same slot.
pub const XS_OPS_OFF: u64 = 0x1000;
pub const XS_THREAD_OPS: u32 = 256;
/// mmap(va, size, prot, MAP_SHARED|MAP_FIXED, ram_fd, offset)
pub const XS_OP_MAP: u32 = 1;
pub const XS_OP_UNMAP: u32 = 2;
pub const XS_OP_PROTECT: u32 = 3;
/// new thread: area index in va, trap memfd offset in offset
pub const XS_OP_CLONE: u32 = 4;
/// exit_group
pub const XS_OP_EXIT: u32 = 5;
/// the task's deferred maps and unmaps (up to 256) and the order itself
pub const XS_OPS_MAX: usize = 320;

/// A map is mmap(MAP_SHARED | MAP_FIXED | XS_MAP_POPULATE): the page tables are filled in the same call, so the
/// toucher's retried instruction does not take a second (Linux) fault on the page it was just given.
pub const XS_MAP_POPULATE: u32 = 0x8000;

impl XsOp {
    /// `xs_queue_join`: the deferred queue (task.rs, map-defer) joins `op` to `self`, the entry before it, where one
    /// host call does what the two did, in the same order (host-overhead, 2026-11-15). Returns true and rewrites
    /// `self` when they join:
    /// - map + map: adjacent VA/file ranges with the same protection in either direction (ascending or descending): one
    ///   longer map; the same range again: the later map (MAP_FIXED replaces); a contained subset in either direction
    ///   with the same protection and backing offset: keep the larger map;
    /// - unmap + unmap: adjacent or overlapping ranges: one unmap of both;
    /// - unmap + map of the same range: the map alone (MAP_FIXED replaces the old mapping in one step);
    /// - map + unmap of the same range: the unmap alone (nothing ran between them that could use the map).
    ///
    /// Anything else (a protect, a clone, ranges that only overlap) stays as two entries.
    pub fn queue_join(&mut self, op: &XsOp) -> bool {
        let end = self.va.wrapping_add(self.size);
        let op_end = op.va.wrapping_add(op.size);
        let same = self.va == op.va && self.size == op.size;
        match (self.op, op.op) {
            (XS_OP_MAP, XS_OP_MAP) => {
                if same {
                    *self = *op;
                    true
                } else if self.prot == op.prot && op.va >= self.va && {
                    let delta = op.va - self.va;
                    delta <= self.size
                        && op.size <= self.size - delta
                        && self.offset.checked_add(delta) == Some(op.offset)
                } {
                    // Redundant subset of the immediately preceding pending map: no new coverage,
                    // no change to backing or protection; partial overlaps stay separate.
                    true
                } else if self.prot == op.prot && self.va >= op.va && {
                    let delta = self.va - op.va;
                    delta <= op.size
                        && self.size <= op.size - delta
                        && op.offset.checked_add(delta) == Some(self.offset)
                } {
                    // Later identical superset subsumes the immediately preceding pending map
                    // (YMGPwcca/OneiOS 5b764230); partial overlaps stay separate.
                    *self = *op;
                    true
                } else if self.prot == op.prot
                    && self.va.checked_add(self.size) == Some(op.va)
                    && self.offset.checked_add(self.size) == Some(op.offset)
                    && self.size.checked_add(op.size).is_some()
                {
                    self.size += op.size;
                    true
                } else if self.prot == op.prot
                    && op.va.checked_add(op.size) == Some(self.va)
                    && op.offset.checked_add(op.size) == Some(self.offset)
                    && self.size.checked_add(op.size).is_some()
                {
                    // Descending adjacent fills are contiguous too; never reorder across another entry.
                    self.va = op.va;
                    self.offset = op.offset;
                    self.size += op.size;
                    true
                } else {
                    false
                }
            }
            (XS_OP_UNMAP, XS_OP_UNMAP) => {
                if op.va > end || op_end < self.va {
                    return false;
                }
                let lo = op.va.min(self.va);
                self.size = op_end.max(end).wrapping_sub(lo);
                self.va = lo;
                true
            }
            (XS_OP_UNMAP, XS_OP_MAP) | (XS_OP_MAP, XS_OP_UNMAP) if same => {
                *self = *op;
                true
            }
            _ => false,
        }
    }
}

/// `struct xs_service_page`: one per task, shared: orders for the task's service thread (its first Linux thread).
#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct XsServicePage {
    /// futex: xnuhost sets 1 when ops are ready
    pub request: u32,
    /// futex: the stub sets 1 when they are done
    pub done: u32,
    /// futex: the stub sets 1 once the task process is set up
    pub ready: u32,
    pub count: u32,
    pub pid: i32,
    pub setup_error: i32,
    pub ops: [XsOp; XS_OPS_MAX],
}

// The access a SIGSEGV or SIGBUS of a task thread was, as XH_PROT_* (0: unknown), from the syndrome in the signal
// frame's esr_context (for a user address Linux passes the hardware's ESR whole: arch/arm64/mm/fault.c set_thread_esr
// sanitizes kernel addresses only) and, without one, from whether the fault is at pc.
// A data abort with ISS.CM = 1 is a cache maintenance instruction by address (dc cvau, dc cvac, dc civac, dc cvap,
// ic ivau: what JSC's sys_icache_invalidate runs on the read-execute alias of its JIT region). The hardware reports it
// with WnR = 1, but it needs read access only (Linux's is_write_abort and XNU's inspect_data_abort take it as a read):
// a write here made the kernel refuse the fill of the read-execute page and fail the fault (docs/booter.md 2.6).
pub const XS_ESR_EC_SHIFT: u32 = 26;
pub const XS_ESR_WNR: u64 = 1 << 6;
pub const XS_ESR_CM: u64 = 1 << 8;

/// `xs_fault_access`: the access a task fault was (XH_PROT_*, 0 = unknown), from its syndrome or, without one, from
/// whether it is at pc.
pub const fn fault_access(esr: u64, far: u64, pc: u64) -> u32 {
    let ec = (esr >> XS_ESR_EC_SHIFT) & 0x3f;
    match ec {
        0x20 | 0x21 => XH_PROT_EXEC, // instruction abort (lower EL, same EL)
        0x24 | 0x25 if esr & XS_ESR_WNR != 0 && esr & XS_ESR_CM == 0 => XH_PROT_WRITE,
        0x24 | 0x25 => XH_PROT_READ,
        _ if far == pc => XH_PROT_EXEC,
        _ => 0,
    }
}

/// Freestanding, exact, non-overlapping signal-state copy (`YMGPwcca/OneiOS` `7a239ff7`): copies `n` bytes from `from`
/// to `to` without emitting a `memcpy` symbol, without touching NEON/SIMD registers (which carry guest state), and
/// without reading or writing outside `[0, n)`.
///
/// When both ends are 8-byte aligned (every register block of a trap: 248-byte `x0..x30`, 512-byte `v0..v31`, and the
/// 8-byte `esr`), 32-byte blocks use four scalar ARM64 registers (`ldp`/`stp`) followed by 8-byte, 4-byte, and byte
/// tails.
///
/// # Safety
/// `from` must be valid for reads of `n` bytes, `to` must be valid for writes of `n` bytes, and the two ranges must
/// not overlap.
#[inline]
pub unsafe fn copy_state(mut to: *mut u8, mut from: *const u8, mut n: usize) {
    if (to as usize | from as usize) & 7 == 0 {
        while n >= 32 {
            #[cfg(target_arch = "aarch64")]
            // SAFETY: `to` and `from` are 8-byte aligned and valid for at least 32 non-overlapping bytes; `out(reg)`
            // early-clobbers all four temporaries so none aliases `s` or `d`, and only scalar `ldp`/`stp` run.
            unsafe {
                core::arch::asm!(
                    "ldp {a}, {b}, [{s}]",
                    "ldp {c}, {e}, [{s}, #16]",
                    "stp {a}, {b}, [{d}]",
                    "stp {c}, {e}, [{d}, #16]",
                    a = out(reg) _,
                    b = out(reg) _,
                    c = out(reg) _,
                    e = out(reg) _,
                    s = in(reg) from,
                    d = in(reg) to,
                    options(nostack, preserves_flags),
                );
            }
            #[cfg(not(target_arch = "aarch64"))]
            for i in 0..4 {
                // SAFETY: `to` and `from` are 8-byte aligned and valid for at least 32 bytes.
                unsafe {
                    core::ptr::write_volatile(
                        (to as *mut u64).add(i),
                        core::ptr::read_volatile((from as *const u64).add(i)),
                    );
                }
            }
            // SAFETY: `n >= 32`, so advancing by 32 stays within or at the end of both allocations.
            unsafe {
                to = to.add(32);
                from = from.add(32);
            }
            n -= 32;
        }
        while n >= 8 {
            // SAFETY: `to` and `from` are 8-byte aligned and valid for at least 8 bytes.
            unsafe {
                core::ptr::write_volatile(to as *mut u64, core::ptr::read_volatile(from as *const u64));
                to = to.add(8);
                from = from.add(8);
            }
            n -= 8;
        }
    }
    if (to as usize | from as usize) & 3 == 0 {
        while n >= 4 {
            // SAFETY: `to` and `from` are 4-byte aligned and valid for at least 4 bytes.
            unsafe {
                core::ptr::write_volatile(to as *mut u32, core::ptr::read_volatile(from as *const u32));
                to = to.add(4);
                from = from.add(4);
            }
            n -= 4;
        }
    }
    while n != 0 {
        // SAFETY: `to` and `from` are valid for at least `n` bytes.
        unsafe {
            core::ptr::write_volatile(to, core::ptr::read_volatile(from));
            to = to.add(1);
            from = from.add(1);
        }
        n -= 1;
    }
}

const _: () = assert!(core::mem::size_of::<XsTrapPage>() as u64 <= XS_OPS_OFF, "the trap page is one 4 KiB page");
const _: () = assert!(
    XS_OPS_OFF + XS_THREAD_OPS as u64 * core::mem::size_of::<XsOp>() as u64 <= XS_SLOT_SIZE,
    "a thread's deferred maps fit its slot"
);
const _: () = assert!(core::mem::size_of::<XsServicePage>() as u64 <= XS_SLOT_SIZE, "the service page fits a slot");
const _: () = assert!(core::mem::size_of::<XsConfig>() <= 0x1000, "the config fits a page");
const _: () = assert!(
    core::mem::size_of::<XsConfig>() as u64 <= XS_RAM_FDS_OFF - XS_CONFIG_OFF
        && XS_RAM_FDS_OFF + XS_RAM_CHUNKS_MAX as u64 * core::mem::size_of::<i32>() as u64 <= XS_BOOTSTACK_OFF,
    "the config and the RAM's chunk descriptors are each one page before the boot stack"
);

#[cfg(test)]
mod tests {
    use super::*;

    // The syndromes are the hardware's, as Linux passes them on in esr_context for a user address: EC 0x24 (data
    // abort from a lower EL) with IL, ISS.CM (bit 8), ISS.WnR (bit 6) and the fault status code.
    #[test]
    fn fault_access_of_syndromes() {
        let (pc, far) = (0x1a0004000, 0xc998c0000);
        assert_eq!(fault_access(0x92000047, far, pc), XH_PROT_WRITE); // str: WnR, translation fault level 3
        assert_eq!(fault_access(0x9200004f, far, pc), XH_PROT_WRITE); // str: WnR, permission fault level 3
        assert_eq!(fault_access(0x92000007, far, pc), XH_PROT_READ); // ldr: translation fault level 3
                                                                     // dc cvau / ic ivau / dc civac on a page the host has not mapped: CM and WnR, translation fault (levels 0-3);
                                                                     // on a mapped page it may not read: CM and WnR, permission fault. A read either way (WebKit's
                                                                     // sys_icache_invalidate on the read-execute alias of a JIT page, phone 2026-11-14: it was taken as a write).
        for fsc in 4..=7 {
            assert_eq!(fault_access(0x92000140 | fsc, far, pc), XH_PROT_READ);
        }
        assert_eq!(fault_access(0x9200014f, far, pc), XH_PROT_READ);
        assert_eq!(fault_access(0x9200010b, far, pc), XH_PROT_READ); // CM without WnR (access flag fault)
        assert_eq!(fault_access(0x96000147, far, pc), XH_PROT_READ); // same EL (EC 0x25), CM and WnR
        assert_eq!(fault_access(0x82000007, far, pc), XH_PROT_EXEC); // instruction abort
        assert_eq!(fault_access(0x82000147, far, pc), XH_PROT_EXEC); // instruction abort: bits 6 and 8 mean nothing
        assert_eq!(fault_access(0, pc, pc), XH_PROT_EXEC); // no syndrome, at pc
        assert_eq!(fault_access(0, far, pc), 0); // no syndrome: unknown
    }

    fn qop(op: u32, va: u64, size: u64, prot: u32, offset: u64) -> XsOp {
        XsOp { op, prot, va, size, offset, result: 0 }
    }

    // The deferred queue's joins (host-overhead 2026-11-15).
    #[test]
    fn queue_joins() {
        const P: u64 = 0x4000;
        let mut last = qop(XS_OP_MAP, 0x100000, P, 3, 0x8000);
        // the next page of the same file range, same protection: one map of two pages
        assert!(last.queue_join(&qop(XS_OP_MAP, 0x100000 + P, P, 3, 0x8000 + P)));
        assert_eq!(last, qop(XS_OP_MAP, 0x100000, 2 * P, 3, 0x8000));
        // the next page with another protection, or another file page, or a gap: two entries
        assert!(!last.queue_join(&qop(XS_OP_MAP, 0x100000 + 2 * P, P, 1, 0x8000 + 2 * P)) && last.size == 2 * P);
        assert!(!last.queue_join(&qop(XS_OP_MAP, 0x100000 + 2 * P, P, 3, 0x40000)));
        assert!(!last.queue_join(&qop(XS_OP_MAP, 0x100000 + 3 * P, P, 3, 0x8000 + 3 * P)));
        // descending adjacent ranges, including a third page; wrong prot/offset, gap, or overlap stays separate
        last = qop(XS_OP_MAP, 0x100000 + 2 * P, P, 3, 0x8000 + 2 * P);
        assert!(last.queue_join(&qop(XS_OP_MAP, 0x100000 + P, P, 3, 0x8000 + P)));
        assert_eq!(last, qop(XS_OP_MAP, 0x100000 + P, 2 * P, 3, 0x8000 + P));
        assert!(!last.queue_join(&qop(XS_OP_MAP, 0x100000, P, 1, 0x8000)) && last.size == 2 * P);
        assert!(!last.queue_join(&qop(XS_OP_MAP, 0x100000, P, 3, 0x40000)));
        assert!(!last.queue_join(&qop(XS_OP_MAP, 0x100000 - P, P, 3, 0x8000 - P)));
        assert!(!last.queue_join(&qop(XS_OP_MAP, 0x100000, 2 * P, 3, 0x8000)));
        assert!(last.queue_join(&qop(XS_OP_MAP, 0x100000, P, 3, 0x8000)));
        assert_eq!(last, qop(XS_OP_MAP, 0x100000, 3 * P, 3, 0x8000));
        // later identical superset subsumes the earlier queued map; prot or offset mismatch stays separate
        let sup = qop(XS_OP_MAP, 0x100000, 3 * P, 3, 0x8000);
        last = qop(XS_OP_MAP, 0x100000 + P, P, 3, 0x8000 + P);
        assert!(last.queue_join(&sup));
        assert_eq!(last, sup);
        last = qop(XS_OP_MAP, 0x100000 + P, P, 1, 0x8000 + P);
        assert!(!last.queue_join(&sup) && last.size == P);
        last = qop(XS_OP_MAP, 0x100000 + P, P, 3, 0x40000);
        assert!(!last.queue_join(&sup) && last.offset == 0x40000);
        // overflow boundaries never coalesce
        last = qop(XS_OP_MAP, u64::MAX - P + 1, P, 3, u64::MAX - P + 1);
        assert!(!last.queue_join(&qop(XS_OP_MAP, 0, P, 3, 0)));
        last = qop(XS_OP_MAP, 0, P, 3, 0);
        assert!(!last.queue_join(&qop(XS_OP_MAP, u64::MAX - P + 1, P, 3, u64::MAX - P + 1)));
        // superset offset overflow never coalesces
        last = qop(XS_OP_MAP, 0x100000 + P, P, 3, 0);
        assert!(!last.queue_join(&qop(XS_OP_MAP, 0x100000, 3 * P, 3, u64::MAX - P + 1)));
        // the same range mapped again: the later map
        last = qop(XS_OP_MAP, 0x200000, P, 1, 0x1000 * 4);
        assert!(last.queue_join(&qop(XS_OP_MAP, 0x200000, P, 3, 0x40000)));
        assert!(last.prot == 3 && last.offset == 0x40000 && last.size == P);
        // unmaps: adjacent below and above, overlapping, apart
        last = qop(XS_OP_UNMAP, 0x300000, P, 0, 0);
        assert!(last.queue_join(&qop(XS_OP_UNMAP, 0x300000 + P, P, 0, 0)) && last.va == 0x300000 && last.size == 2 * P);
        assert!(last.queue_join(&qop(XS_OP_UNMAP, 0x300000 - P, P, 0, 0)));
        assert!(last.va == 0x300000 - P && last.size == 3 * P);
        assert!(last.queue_join(&qop(XS_OP_UNMAP, 0x300000, 4 * P, 0, 0)));
        assert!(last.va == 0x300000 - P && last.size == 5 * P);
        assert!(!last.queue_join(&qop(XS_OP_UNMAP, 0x300000 + 6 * P, P, 0, 0)) && last.size == 5 * P);
        // unmap then map of the same page (a fault that changed the entry): the map alone, which replaces the old page
        last = qop(XS_OP_UNMAP, 0x400000, P, 0, 0);
        assert!(last.queue_join(&qop(XS_OP_MAP, 0x400000, P, 3, 0x10000)));
        assert!(last.op == XS_OP_MAP && last.offset == 0x10000 && last.prot == 3);
        // map then unmap of the same page: the unmap alone; of another size: both
        assert!(last.queue_join(&qop(XS_OP_UNMAP, 0x400000, P, 0, 0)));
        assert!(last.op == XS_OP_UNMAP && last.va == 0x400000 && last.size == P);
        last = qop(XS_OP_MAP, 0x400000, P, 3, 0x10000);
        assert!(!last.queue_join(&qop(XS_OP_UNMAP, 0x400000, 2 * P, 0, 0)) && last.op == XS_OP_MAP);
        // unmap then map of a part of it: both (the rest must still go)
        last = qop(XS_OP_UNMAP, 0x500000, 2 * P, 0, 0);
        assert!(!last.queue_join(&qop(XS_OP_MAP, 0x500000, P, 3, 0)));
        assert!(last.op == XS_OP_UNMAP && last.size == 2 * P);
        // a protect or a clone never joins
        last = qop(XS_OP_PROTECT, 0x600000, P, 1, 0);
        assert!(!last.queue_join(&qop(XS_OP_PROTECT, 0x600000 + P, P, 1, 0)));
        assert!(!last.queue_join(&qop(XS_OP_UNMAP, 0x600000, P, 0, 0)));
    }

    #[test]
    fn queue_join_contained_map_exhaustive() {
        const PAGE: u64 = 4096;
        for start in 0u64..8 {
            for size in 1u64..=8 {
                for offset in 0u64..16 {
                    for prot in 1u32..=3 {
                        let large = qop(XS_OP_MAP, 0x100000, 8 * PAGE, 3, 8 * PAGE);
                        let small = qop(XS_OP_MAP, large.va + start * PAGE, size * PAGE, prot, offset * PAGE);
                        let same = start == 0 && size == 8;
                        let contained = start + size <= 8 && offset == 8 + start && prot == 3;
                        // Earlier superset + later subset (`op ⊆ self`): keep `large` (unless exact same range).
                        let mut a = large;
                        let merged = a.queue_join(&small);
                        assert_eq!(
                            merged,
                            same || contained,
                            "large+small start={start} size={size} offset={offset} prot={prot}"
                        );
                        if same {
                            assert_eq!(a, small);
                        } else {
                            assert_eq!(a, large);
                        }
                        // Symmetric: earlier subset + later superset (`self ⊆ op`): replace with `large`.
                        let mut b = small;
                        let merged_rev = b.queue_join(&large);
                        assert_eq!(
                            merged_rev,
                            same || contained,
                            "small+large start={start} size={size} offset={offset} prot={prot}"
                        );
                        if merged_rev {
                            assert_eq!(b, large);
                        } else {
                            assert_eq!(b, small);
                        }
                    }
                }
            }
        }
    }

    const COPY_SIZES: &[usize] = &[
        0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29,
        30, 31, 32, 33, 47, 48, 49, 63, 64, 65, 95, 96, 97, 127, 128, 129, 239, 240, 241, 247, 248, 249, 255, 256, 257,
        479, 480, 481, 511, 512, 513, 519, 520, 521,
    ];

    /// Boundary sizes and every 16-byte alignment offset pair (`YMGPwcca/OneiOS` `e6457490`).
    #[test]
    fn copy_state_boundaries_and_alignments() {
        #[repr(C, align(16))]
        struct Buf([u8; 640]);
        let mut src = Buf([0u8; 640]);
        for (i, b) in src.0.iter_mut().enumerate() {
            *b = ((i * 29) + (i / 7)) as u8;
        }
        let saved = src.0;
        let mut dst = Buf([0u8; 640]);
        let mut want = Buf([0u8; 640]);
        for a in 0..16usize {
            for b in 0..16usize {
                for &n in COPY_SIZES {
                    dst.0.fill(0xa5);
                    want.0.fill(0xa5);
                    want.0[b..b + n].copy_from_slice(&src.0[a..a + n]);
                    // SAFETY: `a + n <= 640` and `b + n <= 640` in distinct stack buffers.
                    unsafe { copy_state(dst.0.as_mut_ptr().add(b), src.0.as_ptr().add(a), n) };
                    assert_eq!(dst.0, want.0, "a={a} b={b} n={n}");
                    assert_eq!(src.0, saved, "src mutated a={a} b={b} n={n}");
                }
            }
        }
    }

    /// `PROT_NONE` guard pages right after and right before each buffer catch any single-byte over-read or over-write
    /// (`YMGPwcca/OneiOS` `e6457490`).
    #[cfg(unix)]
    #[test]
    fn copy_state_guard_pages() {
        use core::ffi::{c_int, c_void};

        const PROT_NONE: c_int = 0;
        const PROT_READ: c_int = 1;
        const PROT_WRITE: c_int = 2;
        const MAP_PRIVATE: c_int = 0x02;
        #[cfg(target_os = "macos")]
        const MAP_ANONYMOUS: c_int = 0x1000;
        #[cfg(not(target_os = "macos"))]
        const MAP_ANONYMOUS: c_int = 0x20;
        const MAP_FAILED: *mut c_void = usize::MAX as *mut c_void;

        extern "C" {
            fn getpagesize() -> c_int;
            fn mmap(addr: *mut c_void, len: usize, prot: c_int, flags: c_int, fd: c_int, offset: isize) -> *mut c_void;
            fn mprotect(addr: *mut c_void, len: usize, prot: c_int) -> c_int;
            fn munmap(addr: *mut c_void, len: usize) -> c_int;
        }

        // SAFETY: `getpagesize` takes no arguments and returns the host page size.
        let page = unsafe { getpagesize() } as usize;
        assert!(page >= 1024);

        let mut src = [0u8; 640];
        for (i, b) in src.iter_mut().enumerate() {
            *b = ((i * 29) + (i / 7)) as u8;
        }

        // Guard page immediately AFTER the accessible page (exact end).
        // SAFETY: anonymous private 2-page mappings with the second page protected PROT_NONE.
        let (a, b) = unsafe {
            let a = mmap(core::ptr::null_mut(), 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            let b = mmap(core::ptr::null_mut(), 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            assert_ne!(a, MAP_FAILED);
            assert_ne!(b, MAP_FAILED);
            assert_eq!(mprotect((a as *mut u8).add(page) as *mut c_void, page, PROT_NONE), 0);
            assert_eq!(mprotect((b as *mut u8).add(page) as *mut c_void, page, PROT_NONE), 0);
            (a as *mut u8, b as *mut u8)
        };
        for &n in COPY_SIZES {
            // SAFETY: `[0, page)` is read-write in both `a` and `b`; `n <= 521 < page`.
            unsafe {
                let a_slice = core::slice::from_raw_parts_mut(a, page);
                let b_slice = core::slice::from_raw_parts_mut(b, page);
                a_slice[page - n..page].copy_from_slice(&src[..n]);
                b_slice.fill(0xa5);
                copy_state(b.add(page - n), a.add(page - n), n);
                assert_eq!(&b_slice[page - n..page], &src[..n], "end guard n={n}");
                assert_eq!(b_slice[page - n - 1], 0xa5, "sentinel before copy n={n}");
            }
        }
        // Guard page immediately BEFORE the accessible page (exact start).
        // SAFETY: re-protect page 0 as PROT_NONE and page 1 as read-write in both mappings.
        unsafe {
            assert_eq!(mprotect(a.add(page) as *mut c_void, page, PROT_READ | PROT_WRITE), 0);
            assert_eq!(mprotect(b.add(page) as *mut c_void, page, PROT_READ | PROT_WRITE), 0);
            assert_eq!(mprotect(a as *mut c_void, page, PROT_NONE), 0);
            assert_eq!(mprotect(b as *mut c_void, page, PROT_NONE), 0);
        }
        for &n in COPY_SIZES {
            // SAFETY: `[page, 2 * page)` is read-write in both `a` and `b`; `n <= 521 < page`.
            unsafe {
                let a_slice = core::slice::from_raw_parts_mut(a.add(page), page);
                let b_slice = core::slice::from_raw_parts_mut(b.add(page), page);
                a_slice[..n].copy_from_slice(&src[..n]);
                b_slice.fill(0xa5);
                copy_state(b.add(page), a.add(page), n);
                assert_eq!(&b_slice[..n], &src[..n], "start guard n={n}");
                assert_eq!(b_slice[n], 0xa5, "sentinel after copy n={n}");
            }
        }
        // SAFETY: unmap the two 2-page test mappings allocated above.
        unsafe {
            assert_eq!(munmap(a as *mut c_void, 2 * page), 0);
            assert_eq!(munmap(b as *mut c_void, 2 * page), 0);
        }
    }

    #[test]
    fn host_event_states() {
        assert!(!xs_host_event_has_ack(XS_HOST_PENDING));
        assert!(xs_host_event_has_ack(XS_HOST_OPS_ACK));
        assert!(xs_host_event_has_ack(XS_HOST_TRAPPED));
        // Distinct non-zero values so FUTEX_WAIT(to_host, XS_HOST_PENDING) wakes on OPS_ACK,
        // and FUTEX_WAIT(to_host, XS_HOST_OPS_ACK) wakes on TRAPPED.
        assert_ne!(XS_HOST_PENDING, XS_HOST_OPS_ACK);
        assert_ne!(XS_HOST_OPS_ACK, XS_HOST_TRAPPED);
        assert_ne!(XS_HOST_PENDING, XS_HOST_TRAPPED);
    }
}
