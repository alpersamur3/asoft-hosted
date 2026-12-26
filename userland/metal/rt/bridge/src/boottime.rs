//! Where a Metal process's start-up time goes: the device's open, the libraries and functions it reads, the render and compute
//! pipelines it makes, and the first command buffer it commits, as wall-clock figures since the process's first call into the
//! bridge. The render server's boot (S25, 2026-12-13) took 6.5 s from its device to its first display hand-off on a boot with
//! every cache warm, against 2.5 s on the 624bab3 bridge, and nothing in the guest's log said which call the time was in.
//! Three text rows say it (`nmb_boot_row`, shown by userland/metal/BootRow.inc as `oneios-gpu-text` lines and `ASOFT boot:`
//! in iOS's log), once the process has been running a while.
//!
//! The figures cost two clock reads and a few relaxed atomics a call; no call waits for another, and no figure is read on a
//! call's path.

use std::sync::atomic::{AtomicU64, Ordering::Relaxed};
use std::sync::OnceLock;
use std::time::Instant;

/// What is timed.
#[derive(Clone, Copy, Debug)]
pub(crate) enum Phase {
    /// `nmb_device_open`: the driver, rt's device, the persistent cache's open.
    Device,
    /// `nmb_library_new`: a library's parse.
    Library,
    /// `nmb_function_new` and its specialized forms.
    Function,
    /// A render pipeline state's making (`make_render`).
    Render,
    /// A compute pipeline state's making (`make_compute`).
    Compute,
}

const NONE: u64 = u64::MAX;

struct Cell {
    count: AtomicU64,
    total_us: AtomicU64,
    max_us: AtomicU64,
    /// The offset (microseconds since the origin) at which the first call began.
    first_us: AtomicU64,
    /// The offset at which the last call ended.
    last_us: AtomicU64,
}

impl Cell {
    const fn new() -> Cell {
        Cell {
            count: AtomicU64::new(0),
            total_us: AtomicU64::new(0),
            max_us: AtomicU64::new(0),
            first_us: AtomicU64::new(NONE),
            last_us: AtomicU64::new(0),
        }
    }

    fn note(&self, began_us: u64, ended_us: u64) {
        let took = ended_us.saturating_sub(began_us);
        self.count.fetch_add(1, Relaxed);
        self.total_us.fetch_add(took, Relaxed);
        self.max_us.fetch_max(took, Relaxed);
        let _ = self.first_us.fetch_min(began_us, Relaxed);
        self.last_us.fetch_max(ended_us, Relaxed);
    }
}

static CELLS: [Cell; 5] = [Cell::new(), Cell::new(), Cell::new(), Cell::new(), Cell::new()];
static FIRST_COMMIT_US: AtomicU64 = AtomicU64::new(NONE);
static ORIGIN: OnceLock<Instant> = OnceLock::new();

fn origin() -> Instant {
    *ORIGIN.get_or_init(Instant::now)
}

fn offset_us(at: Instant) -> u64 {
    u64::try_from(at.saturating_duration_since(origin()).as_micros()).unwrap_or(NONE - 1)
}

/// Runs `call` and counts its wall time under `phase`. The first call of any phase is the origin of the offsets.
pub(crate) fn timed<T>(phase: Phase, call: impl FnOnce() -> T) -> T {
    let began = Instant::now();
    let began_us = offset_us(began);
    let result = call();
    CELLS[phase as usize].note(began_us, offset_us(Instant::now()));
    result
}

/// The first command buffer a process commits (later calls change nothing).
pub(crate) fn committed() {
    if FIRST_COMMIT_US.load(Relaxed) == NONE {
        let _ = FIRST_COMMIT_US.compare_exchange(NONE, offset_us(Instant::now()), Relaxed, Relaxed);
    }
}

fn ms(us: u64) -> u64 {
    (us + 500) / 1000
}

/// The three rows (63 characters at most each), empty where nothing was timed yet: the open and the libraries and functions;
/// the render and compute pipelines; and when (milliseconds since the process's first call) the first render pipeline began,
/// the last ended, and the first command buffer was committed ("-" for none yet).
pub(crate) fn rows() -> [String; 3] {
    let [device, library, function, render, compute] = [0, 1, 2, 3, 4].map(|i| &CELLS[i]);
    if device.count.load(Relaxed) == 0 {
        return Default::default();
    }
    let part = |c: &Cell| (c.count.load(Relaxed), ms(c.total_us.load(Relaxed)));
    let (_, open) = part(device);
    let (libs, lib_ms) = part(library);
    let (fns, fn_ms) = part(function);
    let (rps, rp_ms) = part(render);
    let (cps, cp_ms) = part(compute);
    let first = render.first_us.load(Relaxed);
    let at = |us: u64| if us == NONE { "-".to_owned() } else { format!("+{}ms", ms(us)) };
    [
        format!("BT dev {open}ms lib {libs}/{lib_ms}ms fn {fns}/{fn_ms}ms"),
        format!("BT rp {rps}/{rp_ms}ms max {}ms cp {cps}/{cp_ms}ms", ms(render.max_us.load(Relaxed))),
        format!(
            "BT rp1 {} rpN {} c1 {} dev {}",
            at(first),
            if rps == 0 { "-".to_owned() } else { at(render.last_us.load(Relaxed)) },
            at(FIRST_COMMIT_US.load(Relaxed)),
            at(device.last_us.load(Relaxed)),
        ),
    ]
}

/// The boot timing row `index` (0..3) as text into `out` (63 characters and a NUL at most). Returns its length, 0 for none.
///
/// # Safety
/// `out` holds `size` bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_boot_row(index: u32, out: *mut std::ffi::c_char, size: usize) -> usize {
    if out.is_null() || size == 0 {
        return 0;
    }
    let rows = rows();
    let row = rows.get(index as usize).map_or("", String::as_str);
    let n = row.len().min(63).min(size - 1);
    // SAFETY: `out` holds `size` bytes, and `n + 1 <= size`.
    unsafe {
        std::ptr::copy_nonoverlapping(row.as_ptr(), out.cast::<u8>(), n);
        *out.add(n) = 0;
    }
    n
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_cell_counts_totals_and_keeps_the_first_start_and_the_last_end() {
        let c = Cell::new();
        c.note(1_000, 3_000);
        c.note(500, 600);
        c.note(4_000, 9_000);
        assert_eq!(c.count.load(Relaxed), 3);
        assert_eq!(c.total_us.load(Relaxed), 2_000 + 100 + 5_000);
        assert_eq!(c.max_us.load(Relaxed), 5_000);
        assert_eq!(c.first_us.load(Relaxed), 500);
        assert_eq!(c.last_us.load(Relaxed), 9_000);
    }

    #[test]
    fn timed_returns_the_call_s_value_and_the_rows_fit_a_text_row() {
        assert_eq!(timed(Phase::Device, || 7), 7);
        timed(Phase::Library, || ());
        timed(Phase::Render, || std::thread::sleep(std::time::Duration::from_millis(3)));
        committed();
        let first = FIRST_COMMIT_US.load(Relaxed);
        committed();
        assert_eq!(FIRST_COMMIT_US.load(Relaxed), first, "only the first commit counts");
        let rows = rows();
        for row in &rows {
            assert!(row.starts_with("BT "), "{row}");
            assert!(row.len() <= 63, "{row} is {} characters", row.len());
        }
        assert!(rows[1].contains("rp 1/"), "{}", rows[1]);
        assert!(rows[2].contains("c1 +"), "{}", rows[2]);
        assert!(rows[2].contains("rp1 +"), "{}", rows[2]);
    }

    #[test]
    fn the_c_function_copies_a_row_with_its_nul() {
        timed(Phase::Device, || ());
        let mut out = [0x7f as std::ffi::c_char; 80];
        // SAFETY: `out` holds 80 bytes.
        let n = unsafe { nmb_boot_row(0, out.as_mut_ptr(), out.len()) };
        assert!(n > 0 && n <= 63);
        assert_eq!(out[n], 0);
        let mut tiny = [0x7f as std::ffi::c_char; 4];
        // SAFETY: `tiny` holds 4 bytes.
        let n = unsafe { nmb_boot_row(0, tiny.as_mut_ptr(), tiny.len()) };
        assert_eq!(n, 3);
        assert_eq!(tiny[3], 0);
        // SAFETY: a null buffer is refused.
        assert_eq!(unsafe { nmb_boot_row(0, std::ptr::null_mut(), 8) }, 0);
    }
}
