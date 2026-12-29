// SPDX-License-Identifier: LGPL-3.0-or-later
//! `--serve <wire-fd> <mem-fd>`: the GPU process's serve loop (G1).
//!
//! What it does: checks the two descriptors; opens reims-vgpu's library (from `--lib`, else the file
//! `libreims_vgpu.so` in the folder of this executable); maps the memory fd as guest RAM at
//! `--ram-base` (`RvgMemoryMap` + `RvgMemoryRangeFile`); hands the library `--region-off` of the same
//! file as its region (BAR 2: `RvgGraphicsDeviceConfig.region_file`), so the guest's tasks can map the
//! region as RAM; makes the device headless, as an arm64 guest's; reads its identification registers;
//! says READY on the wire (device identification, register block size, vector count, region size);
//! then serves the wire:
//! - `MmioRead` / `MmioWrite` of BAR 0 go to `rvg_graphics_device_mmio_read` / `_write_taking`, on the
//!   one thread that reads the wire, in the order sent (so the library's doorbell handling sees the
//!   guest's writes in order);
//! - the library's `raise_interrupt` marks the vector pending and wakes a sender thread, which sends
//!   `Irq` (edge, coalescing: two raises before the sender runs are one `Irq`, as a GIC SPI's single
//!   pending bit would);
//! - `Hello`, `Info`, `Ping` are answered; `Bye`, the peer closing the wire, SIGTERM/SIGINT end the
//!   process, which also ends when its parent does (PR_SET_PDEATHSIG).
//!
//! `raise_interrupt` never waits for a lock this process holds around a library call: it sets an atomic
//! and writes an eventfd (the library's header requires this of the host).
//!
//! What is not done: BAR 4 (doorbell pages: off, `doorbell_pages` = 0), the Shared pool (off: the
//! guest allocates from the region), displays (headless mode), the window, snapshots. A doorbell is
//! just an `MmioWrite` of register 0x20, which the library takes as `mmio_write_taking`.

use crate::cli::ServeOpts;
use crate::rvg::{self, Callbacks, Config, MemoryMap, MemoryRange, MemoryRangeFile, Rvg};
use crate::wire::{self, Answer, DeviceInfo, Mmio};
use std::ffi::c_void;
use std::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, Ordering};

static STOP: AtomicBool = AtomicBool::new(false);

extern "C" fn on_signal(_sig: libc::c_int) {
    STOP.store(true, Ordering::SeqCst);
}

fn say(msg: &str) {
    eprintln!("asoft-gpu-host: serve: {msg}");
}

fn fstat(fd: i32) -> Result<libc::stat, String> {
    let mut st: libc::stat = unsafe { std::mem::zeroed() };
    // SAFETY: a plain fstat into a local.
    if unsafe { libc::fstat(fd, &mut st) } != 0 {
        return Err(format!("fd {fd}: {}", std::io::Error::last_os_error()));
    }
    Ok(st)
}

/// The wire must be a connected SOCK_SEQPACKET socket.
pub fn check_wire(fd: i32) -> Result<(), String> {
    let st = fstat(fd)?;
    if st.st_mode & libc::S_IFMT != libc::S_IFSOCK {
        return Err(format!("wire fd {fd} is not a socket"));
    }
    let mut ty: libc::c_int = 0;
    let mut len = std::mem::size_of::<libc::c_int>() as libc::socklen_t;
    // SAFETY: getsockopt into locals.
    let r = unsafe {
        libc::getsockopt(fd, libc::SOL_SOCKET, libc::SO_TYPE, &mut ty as *mut _ as *mut c_void, &mut len)
    };
    if r != 0 {
        return Err(format!("wire fd {fd}: {}", std::io::Error::last_os_error()));
    }
    if ty != libc::SOCK_SEQPACKET {
        return Err(format!("wire fd {fd} is a socket of type {ty}, not SOCK_SEQPACKET"));
    }
    Ok(())
}

/// Where the mapping that starts at `region` comes from: the inode of its file and its offset in it,
/// from /proc/self/maps. Used to check the library mapped the region from the memory fd at the
/// offset we gave (the proof that the guest's view and the library's are the same bytes).
pub fn region_mapping(region: *const c_void) -> Option<(u64, u64)> {
    let maps = std::fs::read_to_string("/proc/self/maps").ok()?;
    let want = region as usize;
    maps.lines().find_map(|l| {
        let mut it = l.split_whitespace();
        let range = it.next()?;
        let start = usize::from_str_radix(range.split('-').next()?, 16).ok()?;
        if start != want {
            return None;
        }
        let _perms = it.next()?;
        let off = u64::from_str_radix(it.next()?, 16).ok()?;
        let _dev = it.next()?;
        let ino = it.next()?.parse::<u64>().ok()?;
        Some((ino, off))
    })
}

fn exe_dir() -> Option<std::path::PathBuf> {
    std::fs::read_link("/proc/self/exe").ok()?.parent().map(|p| p.to_path_buf())
}

/// Where libreims_vgpu.so is looked for: the `--lib` path alone if given, else the file of that name
/// in the folder of this executable (/proc/self/exe) and nowhere else: not LD_LIBRARY_PATH, not the
/// system's search. (The app ships this executable as `libasoftgpuhost.so` next to
/// `libreims_vgpu.so` in its native library folder.)
pub fn library_candidates(explicit: Option<&str>, exe_dir: Option<&std::path::Path>) -> Vec<String> {
    if let Some(p) = explicit {
        return vec![p.to_string()];
    }
    match exe_dir {
        Some(d) => vec![d.join("libreims_vgpu.so").to_string_lossy().into_owned()],
        None => Vec::new(),
    }
}

fn open_library(explicit: Option<&str>) -> Result<Rvg, String> {
    let c = library_candidates(explicit, exe_dir().as_deref());
    if c.is_empty() {
        return Err("no --lib and /proc/self/exe cannot be read".into());
    }
    let mut errors = Vec::new();
    for c in c {
        match Rvg::open(&c) {
            Ok(r) => return Ok(r),
            Err(e) => errors.push(e),
        }
    }
    Err(errors.join("; "))
}

// ---------------------------------------------------------------------------------------------
// Interrupts

/// The device's interrupt state: pending vectors and the eventfd that wakes the sender thread.
/// Lives for the whole process (the library's threads may raise after the device's release).
pub struct Irq {
    pending: AtomicU32,
    efd: i32,
    raised: AtomicU64,
    sent: AtomicU64,
    vectors: u32,
    clamped: AtomicBool,
    stop: AtomicBool,
}

impl Irq {
    pub fn new(vectors: u32) -> std::io::Result<&'static Irq> {
        // SAFETY: eventfd with no initial count.
        let efd = unsafe { libc::eventfd(0, libc::EFD_CLOEXEC) };
        if efd < 0 {
            return Err(std::io::Error::last_os_error());
        }
        Ok(Box::leak(Box::new(Irq {
            pending: AtomicU32::new(0),
            efd,
            raised: AtomicU64::new(0),
            sent: AtomicU64::new(0),
            vectors,
            clamped: AtomicBool::new(false),
            stop: AtomicBool::new(false),
        })))
    }

    /// Marks `vector` pending and wakes the sender: an atomic and a write, waits for nothing.
    pub fn raise(&self, vector: u32) {
        let v = if vector >= self.vectors.min(32) {
            if !self.clamped.swap(true, Ordering::Relaxed) {
                say(&format!("the library raised vector {vector}, the device has {}: sent as vector 0", self.vectors));
            }
            0
        } else {
            vector
        };
        self.raised.fetch_add(1, Ordering::Relaxed);
        self.pending.fetch_or(1 << v, Ordering::SeqCst);
        self.wake();
    }

    fn wake(&self) {
        let one = 1u64;
        // SAFETY: an 8-byte write to our eventfd.
        unsafe { libc::write(self.efd, &one as *const u64 as *const c_void, 8) };
    }

    pub fn stop(&self) {
        self.stop.store(true, Ordering::SeqCst);
        self.wake();
    }

    /// The pending vectors, cleared: what the sender sends now.
    pub fn take(&self) -> u32 {
        self.pending.swap(0, Ordering::SeqCst)
    }

    /// The sender: waits for a raise, sends one `Irq` per pending vector, until stopped or the wire
    /// breaks. Blocking in `send` stalls interrupts only, never the library or the MMIO reader.
    pub fn run_sender(&self, wire_fd: i32) {
        loop {
            let mut p = libc::pollfd { fd: self.efd, events: libc::POLLIN, revents: 0 };
            // SAFETY: one pollfd.
            let r = unsafe { libc::poll(&mut p, 1, 250) };
            if self.stop.load(Ordering::SeqCst) {
                return;
            }
            if r <= 0 {
                continue;
            }
            let mut n = 0u64;
            // SAFETY: an 8-byte read of our eventfd (resets its count).
            unsafe { libc::read(self.efd, &mut n as *mut u64 as *mut c_void, 8) };
            let mut bits = self.take();
            while bits != 0 {
                let v = bits.trailing_zeros();
                bits &= bits - 1;
                // A pulse: the library's interrupt is an edge (MSI) that nothing lowers.
                for level in [1, 0] {
                    let msg = wire::encode(wire::Op::Irq as u16, 0, &wire::irq_payload(v, level));
                    if let Err(e) = send(wire_fd, &msg) {
                        say(&format!("irq: the wire is gone ({e}): the sender ends"));
                        return;
                    }
                }
                self.sent.fetch_add(1, Ordering::Relaxed);
            }
        }
    }
}

unsafe extern "C" fn raise_interrupt(ctx: *mut c_void, vector: u32) {
    // SAFETY: ctx is the leaked `Irq` handed to the library at create.
    let irq = unsafe { &*(ctx as *const Irq) };
    irq.raise(vector);
}

// ---------------------------------------------------------------------------------------------
// MMIO

/// What the serve loop does for MMIO: the device's registers, or nothing (`--no-device`).
pub trait Bus {
    fn read32(&mut self, offset: u64) -> u32;
    fn write32(&mut self, offset: u64, value: u32);
    /// False: no device (reads answer -ENODEV).
    fn present(&self) -> bool {
        true
    }
}

pub struct NoBus;
impl Bus for NoBus {
    fn read32(&mut self, _offset: u64) -> u32 {
        0
    }
    fn write32(&mut self, _offset: u64, _value: u32) {}
    fn present(&self) -> bool {
        false
    }
}

struct DevBus<'a, 'b>(&'a rvg::Device<'b>);
impl Bus for DevBus<'_, '_> {
    fn read32(&mut self, offset: u64) -> u32 {
        self.0.reg(offset)
    }
    fn write32(&mut self, offset: u64, value: u32) {
        self.0.write(offset, value)
    }
}

/// The register block the engine maps (64 KiB); the library decodes the first 0x800 bytes, the rest reads 0.
const ENGINE_BLOCK: u64 = 0x10000;
const EINVAL: i32 = -22;
const ENODEV: i32 = -19;

/// A read of `m` over 32-bit register reads: the register block is BAR 0 (`bar` 0), 4 KiB, of which
/// the library decodes the first 0x800 bytes; the rest reads 0. Sizes 1, 2, 4, 8 are served from the
/// aligned 32-bit words (a guest's driver reads 32 bits).
pub fn mmio_read(bus: &mut dyn Bus, m: &Mmio) -> Result<u64, i32> {
    if !bus.present() {
        return Err(ENODEV);
    }
    if m.bar != 0 || !matches!(m.size, 1 | 2 | 4 | 8) || m.offset.checked_add(m.size as u64).map_or(true, |e| e > ENGINE_BLOCK) {
        return Err(EINVAL);
    }
    let word = |bus: &mut dyn Bus, off: u64| -> u32 {
        if off < rvg::MSIX_OFFSET {
            bus.read32(off)
        } else {
            0
        }
    };
    Ok(match m.size {
        4 | 8 => {
            if m.offset % 4 != 0 {
                return Err(EINVAL);
            }
            let lo = word(bus, m.offset) as u64;
            if m.size == 8 {
                lo | (word(bus, m.offset + 4) as u64) << 32
            } else {
                lo
            }
        }
        size => {
            let w = word(bus, m.offset & !3) as u64;
            let shift = (m.offset & 3) * 8;
            if (m.offset & 3) + size as u64 > 4 {
                return Err(EINVAL);
            }
            (w >> shift) & ((1u64 << (size * 8)) - 1)
        }
    })
}

/// A write of `m`: 32-bit (and 8-byte as two 32-bit, low first) writes to BAR 0 below the MSI-X
/// offset; anything else is dropped, and reported by the return (`Err`), for a log line. A byte or
/// halfword write cannot be done as a read-modify-write of a register that has side effects.
pub fn mmio_write(bus: &mut dyn Bus, m: &Mmio) -> Result<(), String> {
    if !bus.present() {
        return Ok(());
    }
    if m.bar != 0 {
        return Err(format!("write to bar {} (only 0 is the device's)", m.bar));
    }
    if !matches!(m.size, 4 | 8) || m.offset % 4 != 0 {
        return Err(format!("write of size {} at {:#x} dropped (32-bit aligned only)", m.size, m.offset));
    }
    if m.offset.checked_add(m.size as u64).map_or(true, |e| e > ENGINE_BLOCK) {
        return Err(format!("write at {:#x} past the register block", m.offset));
    }
    if m.offset < rvg::MSIX_OFFSET {
        bus.write32(m.offset, m.value as u32);
    }
    if m.size == 8 && m.offset + 4 < rvg::MSIX_OFFSET {
        bus.write32(m.offset + 4, (m.value >> 32) as u32);
    }
    Ok(())
}

// ---------------------------------------------------------------------------------------------
// The loop

/// How the serve loop ended.
#[derive(Debug, PartialEq, Eq)]
pub enum LoopEnd {
    PeerClosed,
    Bye,
    Signal,
    Error(String),
}

#[derive(Default, Debug, Clone, Copy)]
pub struct LoopCounts {
    pub reads: u64,
    pub writes: u64,
    pub dropped: u64,
}

/// Answers the wire until it ends. Over the fd, the info and a bus: tested over a socketpair.
pub fn run_loop(fd: i32, info: &DeviceInfo, stop: &AtomicBool, bus: &mut dyn Bus, counts: &mut LoopCounts) -> LoopEnd {
    let mut buf = vec![0u8; wire::HEADER_LEN + wire::MAX_PAYLOAD + 1];
    let mut said_drop = false;
    loop {
        if stop.load(Ordering::SeqCst) {
            return LoopEnd::Signal;
        }
        let mut p = libc::pollfd { fd, events: libc::POLLIN, revents: 0 };
        // SAFETY: one pollfd.
        let r = unsafe { libc::poll(&mut p, 1, 250) };
        if r < 0 {
            let e = std::io::Error::last_os_error();
            if e.kind() == std::io::ErrorKind::Interrupted {
                continue;
            }
            return LoopEnd::Error(format!("poll: {e}"));
        }
        if r == 0 {
            continue;
        }
        // SAFETY: recv into our buffer.
        let n = unsafe { libc::recv(fd, buf.as_mut_ptr() as *mut c_void, buf.len(), 0) };
        if n < 0 {
            let e = std::io::Error::last_os_error();
            if e.kind() == std::io::ErrorKind::Interrupted {
                continue;
            }
            return LoopEnd::Error(format!("recv: {e}"));
        }
        if n == 0 {
            return LoopEnd::PeerClosed;
        }
        let packet = &buf[..n as usize];
        let answer = match wire::decode(packet) {
            Ok((h, payload)) if h.op == wire::Op::MmioRead as u16 => {
                counts.reads += 1;
                Answer::Reply(match Mmio::parse(payload, false) {
                    None => wire::encode(wire::Op::MmioValue as u16, -74, &0u64.to_le_bytes()),
                    Some(m) => match mmio_read(bus, &m) {
                        Ok(v) => wire::encode(wire::Op::MmioValue as u16, 0, &v.to_le_bytes()),
                        Err(e) => wire::encode(wire::Op::MmioValue as u16, e, &0u64.to_le_bytes()),
                    },
                })
            }
            Ok((h, payload)) if h.op == wire::Op::MmioWrite as u16 => {
                counts.writes += 1;
                match Mmio::parse(payload, true).map(|m| mmio_write(bus, &m)) {
                    Some(Ok(())) => {}
                    Some(Err(why)) => {
                        counts.dropped += 1;
                        if !said_drop {
                            said_drop = true;
                            say(&why);
                        }
                    }
                    None => {
                        counts.dropped += 1;
                        if !said_drop {
                            said_drop = true;
                            say("a malformed MmioWrite was dropped");
                        }
                    }
                }
                Answer::None
            }
            _ => wire::answer(packet, info),
        };
        match answer {
            Answer::Ended => return LoopEnd::Bye,
            Answer::None => {}
            Answer::Reply(r) => {
                if let Err(e) = send(fd, &r) {
                    // The peer went away between its request and our answer.
                    if e.raw_os_error() == Some(libc::EPIPE) || e.raw_os_error() == Some(libc::ECONNRESET) {
                        return LoopEnd::PeerClosed;
                    }
                    return LoopEnd::Error(format!("send: {e}"));
                }
            }
        }
    }
}

pub fn send(fd: i32, msg: &[u8]) -> std::io::Result<()> {
    // SAFETY: send from our slice; MSG_NOSIGNAL so a closed peer is an error, not SIGPIPE.
    let n = unsafe { libc::send(fd, msg.as_ptr() as *const c_void, msg.len(), libc::MSG_NOSIGNAL) };
    if n < 0 {
        Err(std::io::Error::last_os_error())
    } else {
        Ok(())
    }
}

/// Maps the RAM part of the memory fd and says it to the device as guest RAM at `base`; the region
/// range of the same fd (`region_off` and on) is the device's, not RAM.
struct Ram {
    range: [MemoryRange; 1],
    file: [MemoryRangeFile; 1],
    map: MemoryMap,
}

fn map_ram(fd: i32, base: u64, size: Option<u64>, region_off: Option<u64>) -> Result<Box<Ram>, String> {
    let st = fstat(fd)?;
    let have = st.st_size as u64;
    // Default: the file below the region, else the whole file.
    let size = size.unwrap_or(region_off.map_or(have, |r| r.min(have)));
    if size == 0 {
        return Err(format!("memory fd {fd} has size 0 and no --ram-size was given"));
    }
    if have < size {
        return Err(format!("memory fd {fd} holds {have} bytes, --ram-size asks {size}"));
    }
    if let Some(r) = region_off {
        if size > r {
            return Err(format!("--ram-size {size} reaches into the region at --region-off {r}"));
        }
    }
    // SAFETY: a shared mapping of the descriptor; kept until the process ends (the header asks it).
    let p = unsafe {
        libc::mmap(std::ptr::null_mut(), size as usize, libc::PROT_READ | libc::PROT_WRITE, libc::MAP_SHARED, fd, 0)
    };
    if p == libc::MAP_FAILED {
        return Err(format!("mmap of memory fd {fd}: {}", std::io::Error::last_os_error()));
    }
    let mut ram = Box::new(Ram {
        range: [MemoryRange { physical_address: base, physical_length: size, host_address: p }],
        file: [MemoryRangeFile { fd, flags: 0, offset: 0 }],
        map: MemoryMap { ranges: std::ptr::null(), range_count: 1 },
    });
    ram.map.ranges = ram.range.as_ptr();
    Ok(ram)
}

pub fn run(args: ServeOpts) -> i32 {
    if let Err(e) = check_wire(args.wire_fd) {
        say(&format!("refused: {e}"));
        return 64;
    }
    // The memory fd: any open descriptor; its use is decided below.
    if let Err(e) = fstat(args.mem_fd) {
        say(&format!("refused: memory {e}"));
        return 64;
    }
    // SAFETY: handlers that only set a flag; death signal from the parent.
    unsafe {
        libc::signal(libc::SIGTERM, on_signal as *const () as usize);
        libc::signal(libc::SIGINT, on_signal as *const () as usize);
        libc::prctl(libc::PR_SET_PDEATHSIG, libc::SIGTERM as libc::c_ulong, 0, 0, 0);
        if libc::getppid() == 1 {
            // The parent is already gone.
            say("parent already gone");
            return 0;
        }
    }
    say(&format!("start: pid {}, wire fd {}, memory fd {}", std::process::id(), args.wire_fd, args.mem_fd));

    let mut info = DeviceInfo { pid: std::process::id(), ..Default::default() };
    let mut ready_status = 0i32;
    let mut ready_text = String::new();
    let mut rvg: Option<Rvg> = None;
    let mut ram: Option<Box<Ram>> = None;
    let mut exit_code = 0;

    if args.no_device {
        ready_status = -19; // ENODEV
        ready_text = "device not requested (--no-device)".into();
        say(&ready_text);
    } else {
        match open_library(args.lib.as_deref()) {
            Err(e) => {
                ready_status = -2; // ENOENT
                ready_text = format!("libreims_vgpu.so did not load: {e}");
                exit_code = 3;
            }
            Ok(lib) => {
                say(&format!("library: {}", lib.path));
                rvg = Some(lib);
            }
        }
    }
    // The region, checked before the library is asked.
    if let (Some(_), true) = (rvg.as_ref(), ready_status == 0) {
        if let Some(s) = args.region_size {
            if s != rvg::REGION_SIZE {
                ready_status = -22;
                ready_text = format!("--region-size {s}: the library's region is {} bytes (1 GiB), fixed", rvg::REGION_SIZE);
                exit_code = 3;
            }
        }
        if let (Some(off), true) = (args.region_off, ready_status == 0) {
            let have = fstat(args.mem_fd).map(|s| s.st_size as u64).unwrap_or(0);
            if off % 4096 != 0 || have < off.saturating_add(rvg::REGION_SIZE) {
                ready_status = -22;
                ready_text = format!(
                    "memory fd holds {have} bytes: the region at --region-off {off:#x} needs {:#x} (a multiple of 16 KiB offset; ftruncate the memfd up, it stays sparse)",
                    off.saturating_add(rvg::REGION_SIZE)
                );
                exit_code = 3;
            }
        }
    }
    let irq = match Irq::new(rvg::MSIX_VECTORS) {
        Ok(i) => i,
        Err(e) => {
            say(&format!("refused: eventfd: {e}"));
            return 1;
        }
    };
    let sender = {
        let fd = args.wire_fd;
        std::thread::Builder::new().name("asoft-irq".into()).spawn(move || irq.run_sender(fd)).ok()
    };
    let mut counts = LoopCounts::default();

    if let (Some(lib), true) = (rvg.as_ref(), ready_status == 0) {
        if let Some(base) = args.ram_base {
            match map_ram(args.mem_fd, base, args.ram_size, args.region_off) {
                Ok(r) => {
                    say(&format!("guest RAM: {} bytes of fd {} at guest address {:#x}", r.range[0].physical_length, args.mem_fd, base));
                    info.flags |= wire::INFO_FLAG_RAM_MAPPED;
                    ram = Some(r);
                }
                Err(e) => {
                    ready_status = -22; // EINVAL
                    ready_text = e;
                    exit_code = 3;
                }
            }
        } else {
            say("no --ram-base: the memory fd is not given to the device (surfaces are copies in the region)");
        }
        if ready_status == 0 {
            let region_file = args.region_off.map(|off| MemoryRangeFile { fd: args.mem_fd, flags: 0, offset: off });
            let mut callbacks = Callbacks::zeroed();
            callbacks.ctx = irq as *const Irq as *mut c_void;
            callbacks.raise_interrupt = Some(raise_interrupt);
            let mut config = Config::zeroed();
            config.callbacks = &callbacks;
            config.guest_arch = rvg::RVG_GUEST_ARCH_ARM64;
            if let Some(r) = ram.as_ref() {
                config.memory_map = &r.map;
                config.memory_files = r.file.as_ptr();
            }
            if let Some(f) = region_file.as_ref() {
                config.region_file = f;
            }
            // SAFETY: config and what it points to (callbacks, ram, region_file) live to the end of the call.
            match unsafe { lib.create(&config) } {
                Err((status, text)) => {
                    ready_status = -5; // EIO
                    ready_text = format!("rvg_graphics_device_create refused: status {status} ({text}); the library's reason is on stderr above");
                    exit_code = 3;
                }
                Ok(dev) => {
                    info.reg_magic = dev.reg(rvg::REG_MAGIC);
                    info.reg_version = dev.reg(rvg::REG_VERSION);
                    info.features = dev.reg(rvg::REG_FEATURES_LO) as u64 | (dev.reg(rvg::REG_FEATURES_HI) as u64) << 32;
                    info.reg_block_size = rvg::REGISTERS_SIZE;
                    info.vectors = rvg::MSIX_VECTORS;
                    let (region, size) = dev.region();
                    info.region_size = size;
                    let regs = dev.reg(rvg::REG_REGION_SIZE_LO) as u64 | (dev.reg(rvg::REG_REGION_SIZE_HI) as u64) << 32;
                    if regs != size {
                        say(&format!("note: region size register {regs} differs from the region's {size}"));
                    }
                    match (args.region_off, region_mapping(region)) {
                        (Some(off), Some((ino, moff))) => {
                            let want = fstat(args.mem_fd).map(|s| s.st_ino as u64).unwrap_or(0);
                            if ino == want && moff == off {
                                info.flags |= wire::INFO_FLAG_REGION_IN_MEMFD;
                                say(&format!(
                                    "region: {size} bytes, a mapping of the memory fd at offset {off:#x}{}",
                                    args.region_pa.map_or(String::new(), |pa| format!(" (guest physical {pa:#x})"))
                                ));
                            } else {
                                say(&format!("region: {size} bytes at {region:p}: NOT the memory fd's (inode {ino}, offset {moff:#x}; wanted inode {want}, offset {off:#x})"));
                            }
                        }
                        (Some(_), None) => say("region: its mapping was not found in /proc/self/maps"),
                        (None, _) => say(&format!("region: {size} bytes, the library's own memory (no --region-off): the guest cannot map it")),
                    }
                    say(&format!(
                        "device: reg magic {:#x}, version {}, features {:#x}, status reg {:#x}, register block {} bytes, {} vector(s)",
                        info.reg_magic, info.reg_version, info.features, dev.reg(rvg::REG_STATUS), info.reg_block_size, info.vectors
                    ));
                    let end = ready_and_loop(&args, &info, ready_status, &ready_text, &mut DevBus(&dev), &mut counts);
                    // The device is released before the library's quiesce, as the header asks.
                    drop(dev);
                    return finish(rvg.as_ref(), end, exit_code, irq, sender, &counts);
                }
            }
        }
    }
    if ready_status != 0 && !args.no_device {
        say(&format!("refused: {ready_text}"));
    }
    let end = ready_and_loop(&args, &info, ready_status, &ready_text, &mut NoBus, &mut counts);
    let _ = ram;
    finish(rvg.as_ref(), end, exit_code, irq, sender, &counts)
}

fn ready_and_loop(args: &ServeOpts, info: &DeviceInfo, status: i32, text: &str, bus: &mut dyn Bus, counts: &mut LoopCounts) -> LoopEnd {
    let payload: Vec<u8> = if status == 0 { info.to_bytes().to_vec() } else { text.as_bytes().to_vec() };
    let payload = if payload.len() > wire::MAX_PAYLOAD { payload[..wire::MAX_PAYLOAD].to_vec() } else { payload };
    if let Err(e) = send(args.wire_fd, &wire::encode(wire::Op::Ready as u16, status, &payload)) {
        return LoopEnd::Error(format!("ready: {e}"));
    }
    if status != 0 && !args.no_device {
        // A host with no device has nothing to serve; the peer got the reason and the exit status.
        return LoopEnd::Error(text.to_string());
    }
    run_loop(args.wire_fd, info, &STOP, bus, counts)
}

fn finish(lib: Option<&Rvg>, end: LoopEnd, exit_code: i32, irq: &Irq, sender: Option<std::thread::JoinHandle<()>>, counts: &LoopCounts) -> i32 {
    let code = match &end {
        LoopEnd::PeerClosed => {
            say("the peer closed the wire: ending");
            exit_code
        }
        LoopEnd::Bye => {
            say("bye: ending");
            exit_code
        }
        LoopEnd::Signal => {
            say("signal: ending");
            exit_code
        }
        LoopEnd::Error(e) => {
            say(&format!("ending on error: {e}"));
            if exit_code != 0 { exit_code } else { 1 }
        }
    };
    say(&format!(
        "mmio reads {}, writes {} ({} dropped); interrupts raised {}, Irq messages sent {}",
        counts.reads,
        counts.writes,
        counts.dropped,
        irq.raised.load(Ordering::Relaxed),
        irq.sent.load(Ordering::Relaxed)
    ));
    if let Some(lib) = lib {
        if !lib.quiesce_for_exit(5000) {
            say("the library did not quiesce in time: _exit");
            // SAFETY: the header's rule for a False answer.
            unsafe { libc::_exit(code) };
        }
    }
    irq.stop();
    if let Some(s) = sender {
        let _ = s.join();
    }
    code
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::os::fd::AsRawFd;
    use std::os::unix::net::UnixDatagram;

    fn seqpacket_pair() -> (i32, i32) {
        let mut fds = [0i32; 2];
        // SAFETY: socketpair into a local array.
        let r = unsafe { libc::socketpair(libc::AF_UNIX, libc::SOCK_SEQPACKET | libc::SOCK_CLOEXEC, 0, fds.as_mut_ptr()) };
        assert_eq!(r, 0);
        (fds[0], fds[1])
    }

    fn recv_msg(fd: i32) -> Vec<u8> {
        let mut b = vec![0u8; 70000];
        let n = unsafe { libc::recv(fd, b.as_mut_ptr() as *mut c_void, b.len(), 0) };
        assert!(n >= 0);
        b.truncate(n as usize);
        b
    }

    /// 0x800 bytes of registers: reads give the stored dword, writes store it.
    struct Regs([u32; 512], Vec<(u64, u32)>);
    impl Bus for Regs {
        fn read32(&mut self, offset: u64) -> u32 {
            self.0[(offset / 4) as usize]
        }
        fn write32(&mut self, offset: u64, value: u32) {
            self.1.push((offset, value));
            self.0[(offset / 4) as usize] = value;
        }
    }
    fn regs() -> Regs {
        let mut r = Regs([0; 512], Vec::new());
        r.0[0] = 0x5846_4752;
        r.0[1] = 3;
        r
    }

    #[test]
    fn the_loop_answers_and_ends_when_the_peer_closes() {
        let (host, peer) = seqpacket_pair();
        check_wire(host).unwrap();
        let info = DeviceInfo { reg_magic: 1, reg_version: 2, features: 3, region_size: 4, flags: 0, pid: 5, reg_block_size: 4096, vectors: 1 };
        let stop = std::sync::Arc::new(AtomicBool::new(false));
        let s2 = stop.clone();
        let t = std::thread::spawn(move || run_loop(host, &info, &s2, &mut NoBus, &mut LoopCounts::default()));
        send(peer, &wire::encode(2, 0, &[])).unwrap();
        let r = recv_msg(peer);
        let (h, p) = wire::decode(&r).unwrap();
        assert_eq!(h.status, 0);
        assert_eq!(DeviceInfo::from_bytes(p), Some(info));
        send(peer, &wire::encode(3, 0, b"hi")).unwrap();
        assert_eq!(wire::decode(&recv_msg(peer)).unwrap().1, b"hi");
        unsafe { libc::close(peer) };
        assert_eq!(t.join().unwrap(), LoopEnd::PeerClosed);
        unsafe { libc::close(host) };
    }

    #[test]
    fn mmio_goes_to_the_bus_in_order_and_a_read_is_answered() {
        let (host, peer) = seqpacket_pair();
        let info = DeviceInfo::default();
        let t = std::thread::spawn(move || {
            let mut bus = regs();
            let mut counts = LoopCounts::default();
            let stop = AtomicBool::new(false);
            let end = run_loop(host, &info, &stop, &mut bus, &mut counts);
            (end, bus.1, counts.reads, counts.writes, counts.dropped)
        });
        let rd = |off: u64, size: u32| Mmio { bar: 0, size, offset: off, value: 0 };
        let read = |m: Mmio| -> (i32, u64) {
            send(peer, &wire::encode(wire::Op::MmioRead as u16, 0, &m.encode(false))).unwrap();
            let r = recv_msg(peer);
            let (h, p) = wire::decode(&r).unwrap();
            assert_eq!(h.op, wire::Op::MmioValue as u16);
            (h.status, u64::from_le_bytes(p.try_into().unwrap()))
        };
        assert_eq!(read(rd(0, 4)), (0, 0x5846_4752));
        assert_eq!(read(rd(4, 4)), (0, 3));
        assert_eq!(read(rd(0, 8)), (0, 0x3_5846_4752));
        assert_eq!(read(rd(1, 1)), (0, 0x47));
        assert_eq!(read(rd(0x900, 4)), (0, 0), "past the decoded part reads 0");
        assert_eq!(read(rd(0x1000, 4)), (0, 0));
        assert_eq!(read(rd(0x10000, 4)).0, -22);
        assert_eq!(read(Mmio { bar: 1, size: 4, offset: 0, value: 0 }).0, -22);
        assert_eq!(read(rd(2, 4)).0, -22, "unaligned dword");
        for (off, v) in [(0x24u64, 1u32), (0x10, 7), (0x20, 0)] {
            let m = Mmio { bar: 0, size: 4, offset: off, value: v as u64 };
            send(peer, &wire::encode(wire::Op::MmioWrite as u16, 0, &m.encode(true))).unwrap();
        }
        // A byte write is dropped, a past-the-block write too; the read after them proves order.
        send(peer, &wire::encode(wire::Op::MmioWrite as u16, 0, &Mmio { bar: 0, size: 1, offset: 0x10, value: 9 }.encode(true))).unwrap();
        assert_eq!(read(rd(0x10, 4)), (0, 7));
        unsafe { libc::close(peer) };
        let (end, writes, reads, nwrites, dropped) = t.join().unwrap();
        assert_eq!(end, LoopEnd::PeerClosed);
        assert_eq!(writes, vec![(0x24, 1), (0x10, 7), (0x20, 0)]);
        assert_eq!((reads, nwrites, dropped), (10, 4, 1));
        unsafe { libc::close(host) };
    }

    #[test]
    fn a_read_with_no_device_says_enodev_and_a_bad_request_ebadmsg() {
        let (host, peer) = seqpacket_pair();
        let t = std::thread::spawn(move || {
            run_loop(host, &DeviceInfo::default(), &AtomicBool::new(false), &mut NoBus, &mut LoopCounts::default())
        });
        send(peer, &wire::encode(wire::Op::MmioRead as u16, 0, &Mmio { bar: 0, size: 4, offset: 0, value: 0 }.encode(false))).unwrap();
        assert_eq!(wire::decode(&recv_msg(peer)).unwrap().0.status, -19);
        send(peer, &wire::encode(wire::Op::MmioRead as u16, 0, &[1, 2, 3])).unwrap();
        assert_eq!(wire::decode(&recv_msg(peer)).unwrap().0.status, -74);
        unsafe { libc::close(peer) };
        assert_eq!(t.join().unwrap(), LoopEnd::PeerClosed);
        unsafe { libc::close(host) };
    }

    #[test]
    fn raises_are_sent_as_irq_messages_and_coalesce_per_vector() {
        let (host, peer) = seqpacket_pair();
        let irq = Irq::new(1).unwrap();
        let t = std::thread::spawn(move || irq.run_sender(host));
        irq.raise(0);
        let m = recv_msg(peer);
        let (h, p) = wire::decode(&m).unwrap();
        assert_eq!(h.op, wire::Op::Irq as u16);
        assert_eq!(p, wire::irq_payload(0, 1));
        assert_eq!(wire::decode(&recv_msg(peer)).unwrap().1, wire::irq_payload(0, 0));
        // A vector the device does not have is sent as 0.
        irq.raise(5);
        let m = recv_msg(peer);
        assert_eq!(wire::decode(&m).unwrap().1, wire::irq_payload(0, 1));
        assert_eq!(wire::decode(&recv_msg(peer)).unwrap().1, wire::irq_payload(0, 0));
        // Raises while the sender is busy never exceed the raises, and at least one message follows.
        for _ in 0..100 {
            irq.raise(0);
        }
        let m = recv_msg(peer);
        assert_eq!(wire::decode(&m).unwrap().0.op, wire::Op::Irq as u16);
        assert_eq!(irq.raised.load(Ordering::Relaxed), 102);
        irq.stop();
        t.join().unwrap();
        unsafe {
            libc::close(host);
            libc::close(peer);
        }
    }

    #[test]
    fn bye_and_the_stop_flag_end_the_loop() {
        let (host, peer) = seqpacket_pair();
        let info = DeviceInfo::default();
        let stop = AtomicBool::new(false);
        send(peer, &wire::encode(4, 0, &[])).unwrap();
        assert_eq!(run_loop(host, &info, &stop, &mut NoBus, &mut LoopCounts::default()), LoopEnd::Bye);
        stop.store(true, Ordering::SeqCst);
        assert_eq!(run_loop(host, &info, &stop, &mut NoBus, &mut LoopCounts::default()), LoopEnd::Signal);
        unsafe {
            libc::close(host);
            libc::close(peer);
        }
    }

    #[test]
    fn a_wire_that_is_not_a_seqpacket_socket_is_refused() {
        let (a, _b) = UnixDatagram::pair().unwrap();
        let e = check_wire(a.as_raw_fd()).unwrap_err();
        assert!(e.contains("SOCK_SEQPACKET"), "{e}");
        let f = std::fs::File::open("/dev/null").unwrap();
        assert!(check_wire(f.as_raw_fd()).unwrap_err().contains("not a socket"));
        assert!(check_wire(9999).is_err());
    }

    #[test]
    fn the_library_is_looked_for_beside_the_executable_only() {
        let c = library_candidates(None, Some(std::path::Path::new("/data/app/lib/arm64")));
        assert_eq!(c, vec!["/data/app/lib/arm64/libreims_vgpu.so".to_string()]);
        assert!(library_candidates(None, None).is_empty());
        assert_eq!(library_candidates(Some("/x/y.so"), Some(std::path::Path::new("/a"))), vec!["/x/y.so".to_string()]);
    }

    #[test]
    fn region_mapping_names_the_file_and_offset_of_a_mapping() {
        let name = std::ffi::CString::new("asoft-test-region").unwrap();
        let fd = unsafe { libc::syscall(libc::SYS_memfd_create, name.as_ptr(), 0) } as i32;
        assert!(fd >= 0);
        assert_eq!(unsafe { libc::ftruncate(fd, 1 << 20) }, 0);
        let p = unsafe {
            libc::mmap(std::ptr::null_mut(), 1 << 16, libc::PROT_READ | libc::PROT_WRITE, libc::MAP_SHARED, fd, 1 << 16)
        };
        assert_ne!(p, libc::MAP_FAILED);
        let ino = fstat(fd).unwrap().st_ino as u64;
        assert_eq!(region_mapping(p), Some((ino, 1 << 16)));
        // An anonymous shared mapping is some other file.
        let q = unsafe {
            libc::mmap(std::ptr::null_mut(), 1 << 16, libc::PROT_READ | libc::PROT_WRITE, libc::MAP_SHARED | libc::MAP_ANONYMOUS, -1, 0)
        };
        assert_ne!(region_mapping(q).map(|(i, _)| i), Some(ino));
    }
}
