// SPDX-License-Identifier: MIT
//! The board's device windows (`mmio.c`). The kernel reaches them either by loads and stores into the trapped I/O
//! aperture (emulated here from the faulting instruction, [`Bus::emulate`]) or by the mmio_read/mmio_write host calls.
//!
//! The machine has one bus, [`bus()`]; a test may make its own [`Bus`].
use crate::insn::decode_mem;
use crate::regs::Regs;
use std::cell::UnsafeCell;
use std::fmt;
use std::mem::MaybeUninit;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Mutex, OnceLock};

/// A device window's registers. Offsets are from the window's base; values are masked to `size` bytes for both.
pub trait MmioDevice: Send + Sync {
    /// A read of `size` (1, 2, 4, 8) bytes at `offset`. The default reads as zero.
    fn mmio_read(&self, offset: u64, size: u32) -> u64 {
        let _ = (offset, size);
        0
    }
    /// A write of `size` bytes at `offset`. The default drops it.
    fn mmio_write(&self, offset: u64, size: u32, value: u64) {
        let _ = (offset, size, value);
    }
}

/// Why [`Bus::add`] refused a window.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum AddError {
    /// The bus holds [`MAX_REGIONS`] windows already.
    Full,
    /// The window overlaps one already there.
    Overlap,
}

impl fmt::Display for AddError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(match self {
            AddError::Full => "no room for another device window",
            AddError::Overlap => "the window overlaps another",
        })
    }
}

impl std::error::Error for AddError {}

/// The most windows a bus holds.
pub const MAX_REGIONS: usize = 32;

/// One device window.
#[derive(Clone)]
pub struct Region {
    /// Its first physical address.
    pub base: u64,
    /// Its size in bytes.
    pub size: u64,
    /// The device's name (the device tree's).
    pub name: String,
    /// The registers.
    pub device: Arc<dyn MmioDevice>,
}

impl fmt::Debug for Region {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "Region({} {:#x}+{:#x})", self.name, self.base, self.size)
    }
}

/// A set of device windows. Windows are added at the start and never removed.
///
/// Reads (`find`, `read`, `write`, `covers`, `name_at`) are completely lock-free: `add` serializes writers behind
/// `add_lock`, initializes slot `count`, and publishes `count + 1` with `Release`. Readers load `count` with `Acquire`
/// and borrow initialized immutable slots `0..count` directly with zero lock contention and zero `Arc` refcount churn.
pub struct Bus {
    regions: [UnsafeCell<MaybeUninit<Region>>; MAX_REGIONS],
    count: AtomicUsize,
    add_lock: Mutex<()>,
}

// SAFETY: `Region` is `Send + Sync` (all fields including `Arc<dyn MmioDevice>` are `Send + Sync`). Writers serialize
// via `add_lock` and write only to uninitialized slots `>= count` before publishing with `Release`; readers only access
// immutable slots `< count` observed via `Acquire`.
unsafe impl Send for Bus {}
// SAFETY: as for `Send` above: shared readers touch only published, immutable slots; `add` holds `add_lock`.
unsafe impl Sync for Bus {}

impl Default for Bus {
    fn default() -> Self {
        Bus::new()
    }
}

impl fmt::Debug for Bus {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        let n = self.count.load(Ordering::Acquire);
        let mut list = f.debug_list();
        for slot in &self.regions[..n] {
            // SAFETY: slots `0..n` were initialized before the Release store to `count` and are immutable until Drop.
            let r = unsafe { (*slot.get()).assume_init_ref() };
            list.entry(r);
        }
        list.finish()
    }
}

impl Drop for Bus {
    fn drop(&mut self) {
        let n = *self.count.get_mut();
        for slot in &mut self.regions[..n] {
            // SAFETY: `&mut self` guarantees exclusive access; slots `0..n` were initialized in `add`.
            unsafe { slot.get_mut().assume_init_drop() };
        }
    }
}

fn mask(size: u32, value: u64) -> u64 {
    if size >= 8 {
        value
    } else {
        value & ((1u64 << (size * 8)) - 1)
    }
}

impl Bus {
    /// An empty bus.
    pub fn new() -> Bus {
        Bus {
            regions: [const { UnsafeCell::new(MaybeUninit::uninit()) }; MAX_REGIONS],
            count: AtomicUsize::new(0),
            add_lock: Mutex::new(()),
        }
    }

    /// Adds the window `[base, base + size)` of `device`.
    pub fn add(&self, base: u64, size: u64, name: &str, device: Arc<dyn MmioDevice>) -> Result<(), AddError> {
        let _guard = self.add_lock.lock().unwrap_or_else(|e| e.into_inner());
        let n = self.count.load(Ordering::Relaxed);
        if n == MAX_REGIONS {
            return Err(AddError::Full);
        }
        for slot in &self.regions[..n] {
            // SAFETY: `add_lock` is held and slots `0..n` are already initialized and immutable.
            let r = unsafe { (*slot.get()).assume_init_ref() };
            if base < r.base.wrapping_add(r.size) && r.base < base.wrapping_add(size) {
                return Err(AddError::Overlap);
            }
        }
        // SAFETY: `add_lock` is held and slot `n` is uninitialized and invisible to readers until `count` is updated.
        unsafe {
            (*self.regions[n].get()).write(Region { base, size, name: name.to_owned(), device });
        }
        self.count.store(n + 1, Ordering::Release);
        Ok(())
    }

    #[inline]
    fn find(&self, pa: u64) -> Option<&Region> {
        let n = self.count.load(Ordering::Acquire);
        for slot in &self.regions[..n] {
            // SAFETY: slots `0..n` were initialized before the Release store to `count` and are immutable until Drop.
            let r = unsafe { (*slot.get()).assume_init_ref() };
            if pa >= r.base && pa - r.base < r.size {
                return Some(r);
            }
        }
        None
    }

    /// Whether a window holds `pa`.
    pub fn covers(&self, pa: u64) -> bool {
        self.find(pa).is_some()
    }

    /// The name of the window that holds `pa`.
    pub fn name_at(&self, pa: u64) -> Option<String> {
        self.find(pa).map(|r| r.name.clone())
    }

    /// A read of `size` bytes at `pa`: zero where no window is (an unmapped bus address reads as zero).
    pub fn read(&self, pa: u64, size: u32) -> u64 {
        self.find(pa).map_or(0, |r| mask(size, r.device.mmio_read(pa - r.base, size)))
    }

    /// A write of `size` bytes at `pa`, dropped where no window is.
    pub fn write(&self, pa: u64, size: u32, value: u64) {
        if let Some(r) = self.find(pa) {
            r.device.mmio_write(pa - r.base, size, mask(size, value));
        }
    }

    /// Emulates the load/store `insn` at `regs.pc` against physical address `pa`, and advances pc; false when `insn`
    /// is not an integer load or store.
    pub fn emulate(&self, regs: &mut Regs, insn: u32, pa: u64) -> bool {
        let Some(m) = decode_mem(insn) else { return false };
        let second = pa.wrapping_add(u64::from(m.size));
        if m.load {
            regs.set(m.rt, m.extend(self.read(pa, m.size)));
            if m.pair {
                regs.set(m.rt2, m.extend(self.read(second, m.size)));
            }
        } else {
            self.write(pa, m.size, regs.get(m.rt));
            if m.pair {
                self.write(second, m.size, regs.get(m.rt2));
            }
        }
        if m.writeback {
            let base = if m.rn == 31 { &mut regs.sp } else { &mut regs.x[m.rn as usize] };
            *base = base.wrapping_add(m.offset as u64);
        }
        regs.pc = regs.pc.wrapping_add(4);
        true
    }
}

/// The machine's bus.
pub fn bus() -> &'static Bus {
    static BUS: OnceLock<Bus> = OnceLock::new();
    BUS.get_or_init(Bus::new)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::Mutex;

    // test_xnuhost.c test_mmio: four 8-byte registers that remember the last write's size.
    #[derive(Default)]
    struct Fake {
        store: Mutex<([u64; 4], u32)>,
    }
    impl MmioDevice for Fake {
        fn mmio_read(&self, off: u64, _size: u32) -> u64 {
            self.store.lock().unwrap().0[((off / 8) & 3) as usize] >> (off % 8 * 8)
        }
        fn mmio_write(&self, off: u64, size: u32, v: u64) {
            let mut s = self.store.lock().unwrap();
            s.0[((off / 8) & 3) as usize] = v;
            s.1 = size;
        }
    }
    struct Nothing;
    impl MmioDevice for Nothing {}

    #[test]
    fn emulate() {
        let bus = Bus::new();
        let fake = Arc::new(Fake::default());
        assert_eq!(bus.add(0x900_0000, 0x1000, "fake", fake.clone()), Ok(()));
        assert_eq!(bus.add(0x900_0800, 0x1000, "overlap", Arc::new(Nothing)), Err(AddError::Overlap));
        assert!(bus.covers(0x900_0fff) && !bus.covers(0x900_1000));
        assert_eq!(bus.name_at(0x900_0010).as_deref(), Some("fake"));
        let mut r = Regs { pc: 0x1000, ..Regs::default() };
        fake.store.lock().unwrap().0[0] = 0xffff_ffff_f00d_feed;
        assert!(bus.emulate(&mut r, 0xb940_0001, 0x900_0000) && r.x[1] == 0xf00d_feed && r.pc == 0x1004); // ldr w1: zero-extended
        r.x[8] = 0x5000;
        assert!(bus.emulate(&mut r, 0xb880_4507, 0x900_0000)); // ldrsw, post-index
        assert!(r.x[7] == 0xffff_ffff_f00d_feed && r.x[8] == 0x5004);
        r.x[2] = 0x1122_3344_5566_7788;
        assert!(bus.emulate(&mut r, 0xf900_0462, 0x900_0008));
        assert_eq!(*fake.store.lock().unwrap(), ([0xffff_ffff_f00d_feed, 0x1122_3344_5566_7788, 0, 0], 8));
        r.x[0] = 0xabcd;
        assert!(bus.emulate(&mut r, 0x3900_0020, 0x900_0010)); // strb w0, [x1]
        let s = *fake.store.lock().unwrap();
        assert_eq!((s.0[2], s.1), (0xcd, 1));
        assert!(bus.emulate(&mut r, 0xb900_003f, 0x900_0010) && fake.store.lock().unwrap().0[2] == 0); // str wzr
        assert!(!bus.emulate(&mut r, 0x3dc0_0000, 0x900_0000));
        assert_eq!(bus.read(0x1234_5678, 4), 0); // nothing there
    }

    #[test]
    fn pair_and_sp_writeback() {
        let bus = Bus::new();
        let fake = Arc::new(Fake::default());
        bus.add(0x100_0000, 0x100, "fake", fake.clone()).unwrap();
        let mut r = Regs { sp: 0x8000, ..Regs::default() };
        r.x[1] = 1;
        r.x[2] = 2;
        assert!(bus.emulate(&mut r, 0xa900_0801, 0x100_0000)); // stp x1, x2, [x0]
        assert_eq!(fake.store.lock().unwrap().0[..2], [1, 2]);
        assert!(bus.emulate(&mut r, 0xf81f_8fe3, 0x100_0010)); // str x3, [sp, #-8]!
        assert_eq!(r.sp, 0x7ff8);
    }

    #[test]
    fn full() {
        let bus = Bus::new();
        for i in 0..MAX_REGIONS as u64 {
            bus.add(i * 0x1000, 0x1000, "n", Arc::new(Nothing)).unwrap();
        }
        assert_eq!(bus.add(0x10_0000, 0x1000, "n", Arc::new(Nothing)), Err(AddError::Full));
    }

    #[test]
    fn drop_releases_initialized_regions_only() {
        struct DropCount(Arc<AtomicUsize>);
        impl MmioDevice for DropCount {}
        impl Drop for DropCount {
            fn drop(&mut self) {
                self.0.fetch_add(1, Ordering::Relaxed);
            }
        }
        let drops = Arc::new(AtomicUsize::new(0));
        {
            let bus = Bus::new();
            for i in 0..5u64 {
                bus.add(i * 0x1000, 0x1000, "d", Arc::new(DropCount(Arc::clone(&drops)))).unwrap();
            }
            assert_eq!(drops.load(Ordering::Relaxed), 0);
        }
        assert_eq!(drops.load(Ordering::Relaxed), 5);
    }

    #[test]
    fn concurrent_add_and_read() {
        struct ConstDev(u64);
        impl MmioDevice for ConstDev {
            fn mmio_read(&self, offset: u64, _size: u32) -> u64 {
                self.0 + offset
            }
        }
        let bus = Bus::new();
        bus.add(0x1000, 0x1000, "d0", Arc::new(ConstDev(100))).unwrap();
        std::thread::scope(|s| {
            let reader = s.spawn(|| {
                for _ in 0..10_000 {
                    assert_eq!(bus.read(0x1008, 4), 108);
                    let v = bus.read(0x5008, 4);
                    assert!(v == 0 || v == 508);
                }
            });
            for i in 1..MAX_REGIONS as u64 {
                bus.add(i * 0x1000 + 0x1000, 0x1000, "di", Arc::new(ConstDev(100 * (i + 1)))).unwrap();
            }
            reader.join().unwrap();
        });
        assert_eq!(bus.read(0x5008, 4), 508);
    }

    #[test]
    #[ignore]
    fn bench_mmio_bus_read() {
        use std::hint::black_box;
        use std::sync::Barrier;
        use std::time::Instant;

        struct BenchDev(u64);
        impl MmioDevice for BenchDev {
            fn mmio_read(&self, offset: u64, _size: u32) -> u64 {
                self.0.wrapping_add(offset)
            }
        }

        const BASE: u64 = 0x1000_0000;
        const STRIDE: u64 = 0x1_0000;
        const NDEVS: u64 = 16;
        const ST_ITERS: usize = 5_000_000;
        const THREADS: usize = 4;
        const MT_PER_THREAD: usize = 1_250_000;

        let bus = Bus::new();
        for i in 0..NDEVS {
            bus.add(BASE + i * STRIDE, 0x1000, "bench", Arc::new(BenchDev(0x1000 + i))).unwrap();
        }
        let target = BASE + (NDEVS - 1) * STRIDE + 0x10;

        // Warmup
        let mut warm = 0u64;
        for _ in 0..10_000 {
            warm = warm.wrapping_add(bus.read(black_box(target), 4));
        }
        black_box(warm);

        // Single-threaded: 5,000,000 reads to device #15
        let t0 = Instant::now();
        let mut acc = 0u64;
        for _ in 0..ST_ITERS {
            acc = acc.wrapping_add(bus.read(black_box(target), 4));
        }
        let st_elapsed = t0.elapsed();
        black_box(acc);
        assert_eq!(acc, (ST_ITERS as u64).wrapping_mul(0x1000 + (NDEVS - 1) + 0x10));

        // 4-thread concurrent: 1,250,000 reads each (5,000,000 total) to device #15
        let barrier = Barrier::new(THREADS);
        let t1 = Instant::now();
        let mt_acc: u64 = std::thread::scope(|s| {
            let handles: Vec<_> = (0..THREADS)
                .map(|_| {
                    let (bus, barrier) = (&bus, &barrier);
                    s.spawn(move || {
                        barrier.wait();
                        let mut local = 0u64;
                        for _ in 0..MT_PER_THREAD {
                            local = local.wrapping_add(bus.read(black_box(target), 4));
                        }
                        local
                    })
                })
                .collect();
            handles.into_iter().map(|h| h.join().unwrap()).fold(0u64, u64::wrapping_add)
        });
        let mt_elapsed = t1.elapsed();
        black_box(mt_acc);
        assert_eq!(mt_acc, acc);

        let st_ms = st_elapsed.as_secs_f64() * 1e3;
        let st_ns = st_elapsed.as_secs_f64() * 1e9 / ST_ITERS as f64;
        let st_mops = ST_ITERS as f64 / st_elapsed.as_secs_f64() / 1e6;
        let mt_total = THREADS * MT_PER_THREAD;
        let mt_ms = mt_elapsed.as_secs_f64() * 1e3;
        let mt_ns = mt_elapsed.as_secs_f64() * 1e9 / mt_total as f64;
        let mt_mops = mt_total as f64 / mt_elapsed.as_secs_f64() / 1e6;
        println!(
            "BENCH bench_mmio_bus_read: 1t {ST_ITERS} ops in {st_ms:.2} ms ({st_ns:.1} ns/op, {st_mops:.2} Mops/s); \
             4t {mt_total} ops in {mt_ms:.2} ms ({mt_ns:.1} ns/op, {mt_mops:.2} Mops/s)"
        );
    }
}
