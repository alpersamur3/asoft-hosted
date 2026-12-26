// SPDX-License-Identifier: MIT
//! Port of mem.c. Guest RAM: one memfd, or on a host whose kernel's amdgpu cannot import a udmabuf (the Galaxy A55,
//! docs/a55.md) several dma-bufs from /dev/dma_heap/system (`ram-heap=1`). xnuhost maps all of it once (the kernel's
//! window, at the address the kernel runs at); each iOS task maps the pages XNU's pmap gives it, at the addresses iOS
//! expects, from the same file (or the file's chunk). Shared memory between tasks is therefore two mappings of one
//! offset.
//!
//! The dma-heap RAM is several dma-bufs, not one: the system heap's mmap walks its scatter-gather list page by page
//! from the buffer's start, and on a phone that has run Android the heap's pages are 4 KiB (its high-order attempts
//! fail), so mapping one page at `off` into one big buffer costs O(off / 4 KiB): measured on the A55, 3.9 us at the
//! start of a 1 GiB buffer against 1.1 ms at 1000 MiB in, while a memfd's is 2.4 us anywhere. A task's maps are most
//! of what a boot does, and the heap boot of 2026-12-06 was ten times slower for it. 4 MiB chunks bound every map
//! to one chunk's list (a few microseconds at the far end, not a millisecond).
//!
//! The state (`g_mem`) is set once at the start and read everywhere (signal handlers included): atomics, read with
//! [`state`].

use std::os::fd::IntoRawFd;
use std::ptr::NonNull;
use std::sync::atomic::{AtomicBool, AtomicI32, AtomicU32, AtomicU64, Ordering::Relaxed};
use xh_core::sys::{errno, strerror};
use xh_core::{loge, logi};
use xnuhost_abi::{XH_PROT_EXEC, XH_PROT_READ, XH_PROT_WRITE};

/// The memfd's first byte is physical address fd_phys = phys - head, head = phys mod 2 MiB (fix-ram-hugepages,
/// 2026-11-15): file offsets and addresses are then congruent modulo 2 MiB, which a 2 MiB host page needs to be
/// mapped with one entry. The file is HEAD_ROOM longer than the RAM for it; the head is mapped, never guest RAM.
pub const HEAD_ROOM: u64 = 2 << 20;

/// ram-heap: one dma-buf of the RAM is this big (the last is shorter). See the module's comment: the system heap's
/// mmap cost grows with the offset into a buffer, and this bounds it to one chunk's pages. 4 MiB (2026-12-08, the
/// A55): a late 16 MiB chunk's page map measured 11.4 us against 5.2 us at 4 MiB, and 641 chunks fit the stub's
/// descriptor page (641 imported on the phone, 355 us each).
pub const RAM_CHUNK_SHIFT: u32 = 22;
pub const RAM_CHUNK: u64 = 1 << RAM_CHUNK_SHIFT;

/// The most chunks a RAM file has: 1024 x 4 MiB = 4 GiB, the stub's page of descriptors (stub.rs
/// `XS_RAM_CHUNKS_MAX`).
pub const RAM_CHUNKS_MAX: u32 = xnuhost_abi::XS_RAM_CHUNKS_MAX as u32;

/// ram-heap: the chunks' descriptors, in order (-1: none). Read by [`chunk_fd`] and the renderer.
static CHUNK_FDS: [AtomicI32; RAM_CHUNKS_MAX as usize] = [const { AtomicI32::new(-1) }; RAM_CHUNKS_MAX as usize];

/// A set-up step failed (the RAM, the apertures, the vCPUs, the task factory, the prefault's thread); what went wrong
/// is in the log already.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct SetupFailed;

impl std::fmt::Display for SetupFailed {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str("set-up failed (the log says why)")
    }
}

impl std::error::Error for SetupFailed {}

/// `xh_mem`, as one copy of its fields.
#[derive(Debug, Clone, Copy)]
pub struct Mem {
    /// memfd (or dma-heap dma-buf, heap) of the RAM
    pub fd: i32,
    /// where the window is mapped in xnuhost (= what the kernel sees)
    pub host: *mut u8,
    pub phys: u64,
    pub size: u64,
    /// PROT_NONE reservation for the board's devices
    pub io_host: *mut u8,
    pub io_phys: u64,
    pub io_size: u64,
    /// reservation for the kernel's own mappings
    pub kva: u64,
    pub kva_size: u64,
    pub fd_phys: u64,
    pub head: u64,
    /// the window is mapped with MADV_HUGEPAGE (huge_choose said shmem THP)
    pub huge: bool,
    /// the RAM is a dma-buf from /dev/dma_heap/system (ram-heap=1), not a memfd
    pub heap: bool,
    /// ram-heap: how many dma-bufs the RAM is (0 with a memfd); `fd` is the first
    pub chunks: u32,
}

struct MemCell {
    fd: AtomicI32,
    chunks: AtomicU32,
    host: AtomicU64,
    phys: AtomicU64,
    size: AtomicU64,
    io_host: AtomicU64,
    io_phys: AtomicU64,
    io_size: AtomicU64,
    kva: AtomicU64,
    kva_size: AtomicU64,
    fd_phys: AtomicU64,
    head: AtomicU64,
    huge: AtomicBool,
    heap: AtomicBool,
}

static MEM: MemCell = MemCell {
    fd: AtomicI32::new(-1),
    chunks: AtomicU32::new(0),
    host: AtomicU64::new(0),
    phys: AtomicU64::new(0),
    size: AtomicU64::new(0),
    io_host: AtomicU64::new(0),
    io_phys: AtomicU64::new(0),
    io_size: AtomicU64::new(0),
    kva: AtomicU64::new(0),
    kva_size: AtomicU64::new(0),
    fd_phys: AtomicU64::new(0),
    head: AtomicU64::new(0),
    huge: AtomicBool::new(false),
    heap: AtomicBool::new(false),
};

/// The RAM and the apertures as they are now.
pub fn state() -> Mem {
    let m = &MEM;
    Mem {
        fd: m.fd.load(Relaxed),
        host: m.host.load(Relaxed) as usize as *mut u8,
        phys: m.phys.load(Relaxed),
        size: m.size.load(Relaxed),
        io_host: m.io_host.load(Relaxed) as usize as *mut u8,
        io_phys: m.io_phys.load(Relaxed),
        io_size: m.io_size.load(Relaxed),
        kva: m.kva.load(Relaxed),
        kva_size: m.kva_size.load(Relaxed),
        fd_phys: m.fd_phys.load(Relaxed),
        head: m.head.load(Relaxed),
        huge: m.huge.load(Relaxed),
        heap: m.heap.load(Relaxed),
        chunks: m.chunks.load(Relaxed),
    }
}

/// ram-heap: the dma-buf of chunk `i` (-1 if there is none).
pub fn chunk_fd(i: u32) -> i32 {
    CHUNK_FDS.get(i as usize).map_or(-1, |f| f.load(Relaxed))
}

/// ram-heap: the RAM's chunk descriptors, in order (empty for a memfd). The renderer imports these (gpu3d_amdgpu).
pub fn chunk_fds() -> Vec<i32> {
    (0..state().chunks).map(chunk_fd).collect()
}

/// ram-heap: the chunk descriptors' lowest and highest numbers, (1, 0) for one memfd. They are one run: each dma-buf
/// is made one after the other and the heap's device descriptor is closed every time (dma_heap_buffer), before any
/// task process forks. The seccomp filter admits `mmap` of this run from the stub's text (task.rs `filter`).
pub fn chunk_fd_range() -> (i32, i32) {
    let n = state().chunks;
    if n == 0 {
        return (1, 0);
    }
    (chunk_fd(0), chunk_fd(n - 1))
}

/// The length of chunk `i` of a file of `len` bytes: full chunks, the last what is left.
pub fn chunk_len(len: u64, i: u32) -> u64 {
    let at = u64::from(i) * RAM_CHUNK;
    len.saturating_sub(at).min(RAM_CHUNK)
}

/// Only allocated chunks overlapped by the actual head + RAM mapping, never reserve-only tail chunks.
fn heap_window_chunks(length: u64, allocated: u32) -> Option<std::ops::Range<u32>> {
    let count = u32::try_from(length.div_ceil(RAM_CHUNK)).ok()?;
    (count != 0 && count <= allocated).then_some(0..count)
}

/// Host pointer for guest physical [pa, pa+len), None if not inside RAM (`xh_ram`; the devices' RAM hook).
#[inline]
pub fn ram(pa: u64, len: u64) -> Option<NonNull<u8>> {
    let (host, phys, size) = (MEM.host.load(Relaxed), MEM.phys.load(Relaxed), MEM.size.load(Relaxed));
    if host == 0 || pa < phys || pa - phys > size || len > size - (pa - phys) {
        return None;
    }
    NonNull::new((host + (pa - phys)) as usize as *mut u8)
}

// Where the window goes in xnuhost's address space. Below every address a 39-bit kernel hands out by itself
// (libraries and stacks sit near the top), above the iOS shared region's addresses so a kernel pointer never looks
// like a user one.
const RAM_HINT: u64 = 0x20_0000_0000; // 128 GiB
const IO_HINT: u64 = 0x1f_0000_0000;
/// The RAM window and the kernel's own range share 0x20_0000_0000 .. 0x3c_0000_0000.
const KVA_TOP: u64 = 0x3c_0000_0000;
/// Linux 4.17 (not in every libc crate target, Android's included).
pub(crate) const MAP_FIXED_NOREPLACE: i32 = 0x10_0000;

/// struct dma_heap_allocation_data (uapi/linux/dma-heap.h) and DMA_HEAP_IOCTL_ALLOC.
#[repr(C)]
struct HeapAlloc {
    len: u64,
    fd: u32,
    fd_flags: u32,
    heap_flags: u64,
}

const DMA_HEAP_IOCTL_ALLOC: u32 = xh_core::ioctl::iowr(b'H', 0, std::mem::size_of::<HeapAlloc>());

/// A dma-buf of `len` bytes from /dev/dma_heap/system (the generic system heap, s5e8845-dma-heap.dtsi; the Galaxy
/// A55's only one). Its pages are allocated at once and never reclaimed; no CLOEXEC, so the task factory keeps it.
/// Samsung's amdgpu calls the dma-buf ops' get_flags on an import, which a udmabuf has not (docs/a55.md). The RAM is
/// several of these ([`create`]); the GPU self-test's own buffer is one.
pub fn dma_heap_buffer(len: u64) -> Result<i32, SetupFailed> {
    // SAFETY: a NUL-terminated path; no O_CREAT, so no mode.
    let dev = unsafe { libc::open(c"/dev/dma_heap/system".as_ptr(), libc::O_RDWR | libc::O_CLOEXEC) };
    if dev < 0 {
        loge!("/dev/dma_heap/system: {}", strerror(errno()));
        return Err(SetupFailed);
    }
    // `fd` is what the kernel fills in; dma_heap_ioctl_allocate refuses any call whose fd is not 0 (-EINVAL, which
    // stopped the A55's first ram-heap boot at 2306 MiB).
    let mut a = HeapAlloc { len, fd: 0, fd_flags: libc::O_RDWR as u32, heap_flags: 0 };
    // SAFETY: the structure the request encodes, on the heap's descriptor.
    let r = unsafe { xh_core::ioctl::ioctl(dev, DMA_HEAP_IOCTL_ALLOC, &mut a) };
    // SAFETY: our descriptor of the heap device; the buffer is its own fd.
    unsafe { libc::close(dev) };
    if let Err(e) = r {
        loge!("dma-heap: {} MiB: ioctl: {}", len >> 20, xh_core::sys::error_text(&e));
        return Err(SetupFailed);
    }
    Ok(a.fd as i32)
}

/// Creates the RAM file (before the task factory forks): size + HEAD_ROOM bytes. A memfd unless `heap` (then
/// ceil((size + HEAD_ROOM) / 4 MiB) dma-bufs from the system dma-heap, [`RAM_CHUNK`]).
pub fn create(size: u64, heap: bool) -> Result<(), SetupFailed> {
    let len = match size.checked_add(HEAD_ROOM) {
        Some(v) => v,
        None => {
            loge!("RAM of {} MiB: size overflow", size >> 20);
            return Err(SetupFailed);
        }
    };
    let (fd, chunks) = if heap {
        let n = len.div_ceil(RAM_CHUNK);
        if n == 0 || n > u64::from(RAM_CHUNKS_MAX) {
            loge!(
                "RAM of {} MiB in {} MiB dma-bufs: {} chunks, more than the {} the stub's page of descriptors holds",
                size >> 20,
                RAM_CHUNK >> 20,
                n,
                RAM_CHUNKS_MAX
            );
            return Err(SetupFailed);
        }
        let mut fds = Vec::with_capacity(n as usize);
        for i in 0..n {
            match dma_heap_buffer(chunk_len(len, i as u32)) {
                Ok(f) => {
                    CHUNK_FDS[i as usize].store(f, Relaxed);
                    fds.push(f);
                }
                Err(_) => {
                    for f in fds {
                        // SAFETY: a dma-buf this create made; the process is stopping anyway.
                        unsafe { libc::close(f) };
                    }
                    return Err(SetupFailed);
                }
            }
        }
        logi!(
            "RAM: {} MiB in {} dma-bufs of {} MiB (ram-heap=1; a task's page map walks one chunk's list, not the whole RAM's)",
            size >> 20,
            n,
            RAM_CHUNK >> 20
        );
        (fds[0], n as u32)
    } else {
        // Inherited by the task factory: no CLOEXEC. Sealable, and sealed against shrinking once it has its size:
        // udmabuf, which turns the guest's pages into the dma-bufs the GPU imports (gpu3d), takes no other memfd.
        // HEAD_ROOM more than the RAM: the window starts `head` bytes into the file (map); the rest of that room is
        // never touched.
        let fd = match xh_core::fd::memfd(c"xnuhost-ram", libc::MFD_ALLOW_SEALING) {
            Ok(fd) => fd.into_raw_fd(),
            Err(e) => {
                loge!("memfd_create: {}", xh_core::sys::error_text(&e));
                return Err(SetupFailed);
            }
        };
        // SAFETY: our new descriptor.
        if unsafe { libc::ftruncate(fd, len as libc::off_t) } != 0 {
            loge!("RAM of {} MiB: {}", size >> 20, strerror(errno()));
            // SAFETY: as above.
            unsafe { libc::close(fd) };
            return Err(SetupFailed);
        }
        // SAFETY: our new descriptor, kept raw for the process's life.
        if xh_core::fd::seal_shrink(unsafe { std::os::fd::BorrowedFd::borrow_raw(fd) }).is_err() {
            loge!("RAM: no shrink seal ({}): the GPU cannot import guest pages", strerror(errno()));
        }
        (fd, 0)
    };
    MEM.fd.store(fd, Relaxed);
    MEM.size.store(size, Relaxed);
    MEM.heap.store(heap, Relaxed);
    MEM.chunks.store(chunks, Relaxed);
    Ok(())
}

/// Grows the RAM memfd before [`map`] (e.g. when `ram=auto` refreshes after `display::init` once Android finishes
/// stopping). Never shrinks: `F_SEAL_SHRINK` is set at [`create`], and Linux permits growing a shrink-sealed memfd
/// via `ftruncate`.
pub fn grow(new_size: u64) -> Result<(), SetupFailed> {
    if MEM.heap.load(Relaxed) {
        loge!("RAM: cannot grow a dma-heap buffer (ram-heap=1): its size is fixed at create");
        return Err(SetupFailed);
    }
    if MEM.host.load(Relaxed) != 0 {
        loge!("RAM: cannot grow after mem::map");
        return Err(SetupFailed);
    }
    let fd = MEM.fd.load(Relaxed);
    if fd < 0 {
        loge!("RAM: cannot grow before mem::create");
        return Err(SetupFailed);
    }
    let current = MEM.size.load(Relaxed);
    if new_size <= current {
        return Ok(());
    }
    let Some(total) = new_size.checked_add(HEAD_ROOM).and_then(|v| libc::off_t::try_from(v).ok()) else {
        loge!("RAM grow to {} MiB: size overflow", new_size >> 20);
        return Err(SetupFailed);
    };
    // SAFETY: our RAM memfd descriptor, sealed with F_SEAL_SHRINK only (growing via ftruncate is permitted).
    if unsafe { libc::ftruncate(fd, total) } != 0 {
        loge!("RAM grow to {} MiB: {}", new_size >> 20, strerror(errno()));
        return Err(SetupFailed);
    }
    MEM.size.store(new_size, Relaxed);
    Ok(())
}

/// Maps the window at an address congruent to `low21` modulo 2 MiB; that address is also its physical address
/// (phys == host). The file from offset 0 is mapped at the 2 MiB boundary below it. huge: madvise(MADV_HUGEPAGE) on
/// that mapping (shmem THP, ramfix::huge_choose). Installs the devices' RAM hook.
///
/// The window's physical address IS its address in xnuhost: one number names a byte of RAM for the kernel's pointers,
/// its "physical" addresses (page tables it may still write, DMA addresses in virtqueues, boot_args.physBase) and the
/// offsets tasks map (address - fd_phys). Code that runs before the kernel's MMU switch and computes physical
/// addresses therefore still touches the right bytes. The file is mapped from offset 0 at the 2 MiB boundary below
/// the window (fix-ram-hugepages, 2026-11-15). Before, offset 0 was the window's first byte, at 0x...4000 (the
/// kernel's link base modulo 2 MiB), so no 2 MiB host page could be mapped with one entry anywhere; now address and
/// offset agree modulo 2 MiB and, where shmem THP is on, Linux maps the window in 2 MiB entries.
pub fn map(low21: u64, huge: bool) -> Result<(), SetupFailed> {
    let size = MEM.size.load(Relaxed);
    let chunks = MEM.chunks.load(Relaxed);
    let heap = chunks != 0;
    let huge = huge && !heap; // a dma-buf's pages are already allocated: no THP advice
    let head = low21 & 0x1f_ffff;
    let Some(length) = head.checked_add(size).and_then(|n| usize::try_from(n).ok()) else {
        loge!("RAM: mapping length overflow");
        return Err(SetupFailed);
    };
    let heap_window = if heap {
        let Some(range) = heap_window_chunks(length as u64, chunks) else {
            loge!("RAM: dma-heap chunks do not cover the mapping");
            return Err(SetupFailed);
        };
        range
    } else {
        0..0
    };
    let mut want = RAM_HINT;
    let mut p = libc::MAP_FAILED;
    for _ in 0..16 {
        if heap {
            // ram-heap: one dma-buf per chunk at its place in the window; the reservation is mapped over piece by piece.
            let r = reserve(want, length as u64, true);
            if r != libc::MAP_FAILED && r as u64 == want {
                let mut ok = true;
                for i in heap_window.clone() {
                    let at = want + u64::from(i) * RAM_CHUNK;
                    let clen = chunk_len(length as u64, i) as usize;
                    // SAFETY: a slice of our PROT_NONE reservation (MAP_FIXED replaces it), whole chunks of the file.
                    let c = unsafe {
                        libc::mmap(
                            at as usize as *mut _,
                            clen,
                            libc::PROT_READ | libc::PROT_WRITE | libc::PROT_EXEC,
                            libc::MAP_SHARED | libc::MAP_FIXED,
                            chunk_fd(i),
                            0,
                        )
                    };
                    if c == libc::MAP_FAILED {
                        ok = false;
                        break;
                    }
                }
                if !ok {
                    // SAFETY: our reservation, and whatever chunks were mapped into it.
                    unsafe { libc::munmap(r, length) };
                } else {
                    p = r;
                }
            } else if r != libc::MAP_FAILED {
                // SAFETY: our reservation, at the wrong place (an old kernel that ignores the flag).
                unsafe { libc::munmap(r, length) };
            }
        } else {
            // SAFETY: a new shared mapping of the RAM memfd where nothing is mapped (MAP_FIXED_NOREPLACE).
            p = unsafe {
                libc::mmap(
                    want as usize as *mut _,
                    length,
                    libc::PROT_READ | libc::PROT_WRITE | libc::PROT_EXEC,
                    libc::MAP_SHARED | crate::mem::MAP_FIXED_NOREPLACE,
                    MEM.fd.load(Relaxed),
                    0,
                )
            };
            if p != libc::MAP_FAILED && p as u64 != want {
                // SAFETY: our mapping, at the wrong place (an old kernel that ignores the flag).
                unsafe { libc::munmap(p, length) };
                p = libc::MAP_FAILED;
            }
        }
        if p != libc::MAP_FAILED {
            break;
        }
        want += 0x4_0000_0000;
    }
    if p == libc::MAP_FAILED {
        loge!("cannot map {} MiB of RAM executable: {}", size >> 20, strerror(errno()));
        return Err(SetupFailed);
    }
    let host = p as u64 + head;
    MEM.host.store(host, Relaxed);
    MEM.phys.store(host, Relaxed);
    MEM.head.store(head, Relaxed);
    MEM.fd_phys.store(host - head, Relaxed);
    // SAFETY: advice on our own mapping.
    unsafe { libc::madvise(p, length, libc::MADV_DONTDUMP) };
    // Before the first touch: shmem gives a 2 MiB folio to the first fault in a 2 MiB range through a mapping with
    // VM_HUGEPAGE (shmem_enabled "advise"), and 4 KiB pages to a range first touched through another mapping (a task's).
    // A process with PR_SET_THP_DISABLE (MMF_DISABLE_THP, inherited across fork and exec from whoever started xnuhost)
    // gets no shmem THP at all, though the madvise below still succeeds: the phone's sessions of 2026-11-23 said
    // `2 MiB host pages: yes` and then `xnuhost maps 0 of 5632 MiB ... with 2 MiB entries`, the prefault taking one
    // minor fault per 4 KiB (+1448977 for 5632 MiB). The flag is this process's own (and its children's): cleared
    // here, nothing global is written. huge_report says what /proc/self/status and the THP counters show.
    if huge && crate::ramfix::thp_disabled_self() == Some(true) {
        // SAFETY: a prctl on this process's own flag.
        let r = unsafe { libc::prctl(libc::PR_SET_THP_DISABLE, 0, 0, 0, 0) };
        logi!(
            "memory: this process had transparent huge pages turned off (THP_enabled 0, PR_SET_THP_DISABLE from its parent): {}",
            if r == 0 { "turned on again for xnuhost (prctl)".to_owned() } else { format!("prctl failed: {}", strerror(errno())) }
        );
    }
    // SAFETY: as above.
    let huge_ok = huge && unsafe { libc::madvise(p, length, libc::MADV_HUGEPAGE) } == 0;
    MEM.huge.store(huge_ok, Relaxed);
    if huge && !huge_ok {
        loge!("memory: madvise(MADV_HUGEPAGE) on the RAM: {}: 4 KiB host pages", strerror(errno()));
    }
    xh_core::hooks::install_ram(ram);
    Ok(())
}

fn reserve(at: u64, size: u64, fixed: bool) -> *mut libc::c_void {
    let flags = libc::MAP_PRIVATE
        | libc::MAP_ANONYMOUS
        | libc::MAP_NORESERVE
        | if fixed { crate::mem::MAP_FIXED_NOREPLACE } else { 0 };
    // SAFETY: a new inaccessible reservation; with MAP_FIXED_NOREPLACE never over another mapping.
    unsafe { libc::mmap(at as usize as *mut _, size as usize, libc::PROT_NONE, flags, -1, 0) }
}

/// Reserves the PROT_NONE aperture the board's device windows live in: at their physical addresses when those are
/// free in this process (so a device's physical address is also its pointer), else elsewhere; the io_map host call
/// and xh_info.io_virt say where.
pub fn io(phys: u64, size: u64) -> Result<(), SetupFailed> {
    let mut p = reserve(phys, size, true);
    if p != libc::MAP_FAILED && p as u64 != phys {
        // SAFETY: our reservation, at the wrong place.
        unsafe { libc::munmap(p, size as usize) };
        p = libc::MAP_FAILED;
    }
    if p == libc::MAP_FAILED {
        p = reserve(IO_HINT, size, false);
    }
    if p == libc::MAP_FAILED {
        loge!("cannot reserve the I/O aperture: {}", strerror(errno()));
        return Err(SetupFailed);
    }
    MEM.io_host.store(p as u64, Relaxed);
    MEM.io_phys.store(phys, Relaxed);
    MEM.io_size.store(size, Relaxed);
    Ok(())
}

/// The kernel's own address space outside the window (hostcall.h, kernel_map): reserved, no access.
pub fn kva() -> Result<(), SetupFailed> {
    let base = (MEM.host.load(Relaxed) + MEM.size.load(Relaxed) + 0x3fff_ffff) & !0x3fff_ffff;
    if base >= KVA_TOP {
        loge!("no room for the kernel's address space below 0x{:x}", KVA_TOP);
        return Err(SetupFailed);
    }
    let p = reserve(base, KVA_TOP - base, true);
    if p == libc::MAP_FAILED || p as u64 != base {
        let e = errno();
        if p != libc::MAP_FAILED {
            // SAFETY: our reservation, at the wrong place.
            unsafe { libc::munmap(p, (KVA_TOP - base) as usize) };
        }
        loge!("cannot reserve the kernel's address space at 0x{:x}: {}", base, strerror(e));
        return Err(SetupFailed);
    }
    MEM.kva.store(base, Relaxed);
    MEM.kva_size.store(KVA_TOP - base, Relaxed);
    Ok(())
}

fn page_mask() -> u64 {
    xh_core::sys::page_size() - 1
}

fn in_kva(m: &Mem, va: u64, size: u64) -> bool {
    size != 0 && va >= m.kva && va - m.kva <= m.kva_size && size <= m.kva_size - (va - m.kva)
}

/// kernel_map: RAM pages at kernel virtual addresses inside the reservation. 0 or -errno.
pub fn kernel_map(va: u64, size: u64, prot: u32, phys: u64) -> i64 {
    let m = state();
    if (va | size | phys) & page_mask() != 0 || !in_kva(&m, va, size) || ram(phys, size).is_none() {
        return -(libc::EINVAL as i64);
    }
    let p = [(XH_PROT_READ, libc::PROT_READ), (XH_PROT_WRITE, libc::PROT_WRITE), (XH_PROT_EXEC, libc::PROT_EXEC)]
        .iter()
        .filter(|(x, _)| prot & x != 0)
        .fold(0, |p, (_, l)| p | l);
    // Populated in the same call: the kernel touches what it maps (a stack, a zone page), and each first touch was a
    // Linux fault of its own on the vCPU (host-overhead, 2026-11-15). A dma-heap RAM (ram-heap=1) is several dma-bufs:
    // one mmap each, at its place (mem.rs's comment: a chunk's mmap walks its own list only).
    let mut done = 0u64;
    while done < size {
        let off = phys - m.fd_phys + done;
        let (fd, delta, room) = if m.chunks != 0 {
            let chunk = off >> RAM_CHUNK_SHIFT;
            if chunk >= u64::from(m.chunks) {
                return -(libc::EINVAL as i64);
            }
            let delta = off & (RAM_CHUNK - 1);
            (chunk_fd(chunk as u32), delta, RAM_CHUNK - delta)
        } else {
            (m.fd, off, size - done)
        };
        let take = (size - done).min(room);
        // SAFETY: replaces pages inside the kernel's own reservation (checked above) with the RAM file's or its chunk's.
        let at = unsafe {
            libc::mmap(
                (va + done) as usize as *mut _,
                take as usize,
                p,
                libc::MAP_SHARED | libc::MAP_FIXED | libc::MAP_POPULATE,
                fd,
                delta as libc::off_t,
            )
        };
        if at == libc::MAP_FAILED {
            return -(errno() as i64);
        }
        done += take;
    }
    0
}

/// kernel_unmap: the range faults again. 0 or -errno.
pub fn kernel_unmap(va: u64, size: u64) -> i64 {
    let m = state();
    if (va | size) & page_mask() != 0 || !in_kva(&m, va, size) {
        return -(libc::EINVAL as i64);
    }
    // SAFETY: replaces pages inside the kernel's own reservation (checked above) with an inaccessible reservation.
    let at = unsafe {
        libc::mmap(
            va as usize as *mut _,
            size as usize,
            libc::PROT_NONE,
            libc::MAP_PRIVATE | libc::MAP_ANONYMOUS | libc::MAP_NORESERVE | libc::MAP_FIXED,
            -1,
            0,
        )
    };
    if at == libc::MAP_FAILED {
        -(errno() as i64)
    } else {
        0
    }
}

/// The kernel's heap and every task's map are page-granular mappings of one memfd: far more areas than Linux's
/// default limit of 65530 per process. Root may raise it.
pub fn map_limit() {
    const PATH: &str = "/proc/sys/vm/max_map_count";
    const WANT: i64 = 1_048_576;
    let have = std::fs::read_to_string(PATH).ok().and_then(|s| s.trim().parse::<i64>().ok()).unwrap_or(0);
    if have < WANT && std::fs::write(PATH, format!("{WANT}\n")).is_ok() {
        logi!("memory: vm.max_map_count raised from {} to {}", have, WANT);
        return;
    }
    if have < WANT {
        loge!(
            "memory: vm.max_map_count is {} and could not be raised to {} (not root?): the kernel's mappings may run out",
            have,
            WANT
        );
    } else {
        logi!("memory: vm.max_map_count is {}", have);
    }
}

#[cfg(test)]
pub(crate) mod tests {
    use super::*;

    /// Puts a test buffer in as the RAM window (host, phys, size) until the guard goes.
    pub(crate) struct Window;

    pub(crate) fn window(host: *mut u8, phys: u64, size: u64) -> Window {
        MEM.host.store(host as u64, Relaxed);
        MEM.phys.store(phys, Relaxed);
        MEM.size.store(size, Relaxed);
        Window
    }

    impl Drop for Window {
        fn drop(&mut self) {
            MEM.host.store(0, Relaxed);
            MEM.phys.store(0, Relaxed);
            MEM.size.store(0, Relaxed);
        }
    }

    #[test]
    fn heap_mapping_skips_reserved_tail_at_chunk_boundaries() {
        let size = 2 * RAM_CHUNK;
        let allocated = (size + HEAD_ROOM).div_ceil(RAM_CHUNK) as u32;
        assert_eq!(allocated, 3);
        assert_eq!(heap_window_chunks(size, allocated), Some(0..2));
        let with_head = size + 0x4000;
        let chunks: Vec<_> =
            heap_window_chunks(with_head, allocated).unwrap().map(|index| chunk_len(with_head, index)).collect();
        assert_eq!(chunks, [RAM_CHUNK, RAM_CHUNK, 0x4000]);
        assert_eq!(heap_window_chunks(with_head, 2), None);
        assert_eq!(heap_window_chunks(0, allocated), None);
    }

    #[test]
    fn ram_bounds() {
        let _m = crate::cpu::tests::machine();
        let mut buf = vec![0u8; 0x4000];
        let _w = window(buf.as_mut_ptr(), 0x8000_0000, 0x4000);
        assert_eq!(ram(0x8000_0000, 0x4000).map(|p| p.as_ptr()), Some(buf.as_mut_ptr()));
        assert!(ram(0x8000_3fff, 1).is_some() && ram(0x8000_3fff, 2).is_none());
        assert!(ram(0x7fff_ffff, 1).is_none() && ram(0x8000_4000, 0).is_some() && ram(0x8000_4001, 0).is_none());
    }

    #[test]
    fn grow_sealed_memfd() {
        let _m = crate::cpu::tests::machine();
        let initial = 4 << 20;
        let larger = 8 << 20;
        assert!(create(initial, false).is_ok());
        let fd = state().fd;
        assert!(fd >= 0 && state().size == initial);
        let file_size = |fd: i32| -> u64 {
            let mut st = std::mem::MaybeUninit::<libc::stat>::uninit();
            // SAFETY: valid fd and writable stat buffer.
            assert_eq!(unsafe { libc::fstat(fd, st.as_mut_ptr()) }, 0);
            // SAFETY: fstat succeeded.
            unsafe { st.assume_init() }.st_size as u64
        };
        assert_eq!(file_size(fd), initial + HEAD_ROOM);
        // Growing under F_SEAL_SHRINK succeeds and updates both memfd length and MEM.size.
        assert!(grow(larger).is_ok());
        assert_eq!(state().size, larger);
        assert_eq!(file_size(fd), larger + HEAD_ROOM);
        // Never shrinks: smaller or equal target is a no-op.
        assert!(grow(initial).is_ok());
        assert_eq!(state().size, larger);
        assert_eq!(file_size(fd), larger + HEAD_ROOM);
        // Clean up global MEM state for subsequent tests.
        MEM.fd.store(-1, Relaxed);
        MEM.size.store(0, Relaxed);
        MEM.heap.store(false, Relaxed);
        // SAFETY: closing our test memfd.
        unsafe { libc::close(fd) };
    }
}
