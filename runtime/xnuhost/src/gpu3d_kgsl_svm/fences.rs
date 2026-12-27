// SPDX-License-Identifier: MIT
//! Background fence retirement for the KGSL SVM renderer.
//!
//! One dedicated non-realtime worker thread (`kgsl-svm-fence`) drains a FIFO queue of [`WaitJob`]s driven by a
//! [`Mutex`] + [`Condvar`] (no `sleep`, no polling). For each job, the worker blocks in
//! `dev.wait_timestamp(drawctxt_id, kgsl_ts, 5000)` when `drawctxt_id != 0`, runs `job.on_done` (shadow readback and
//! cache sync) strictly BEFORE invoking the virtio `retire` callback, records timing statistics in [`Figures`], and
//! wakes any [`Waiter::flush_context`] or [`Waiter::flush_all`] waiters.
//!
//! A wait that ends in `ETIMEDOUT` is retried ([`wait_retired`]: KGSL's own hang detection resets a stuck GPU well
//! within [`WAIT_ATTEMPTS`] x 5 s). When the timestamp is still not proven retired, `on_done(false)` tells the
//! renderer to keep every buffer of that submit mapped rather than free memory the GPU may still read: on SM6125 a
//! GPU translation fault is an XPU violation and a TrustZone reset (`docs/gpu.md` 2.4e).
use std::collections::VecDeque;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Condvar, Mutex};
use std::thread::JoinHandle;

use xh_core::thread::lock;

use crate::gpu3d::{Errno, Retire};

use super::uapi::KgslDev;

const WAIT_TIMEOUT_MS: u32 = 5000;
/// Waits of 5 s each before a timestamp counts as not retired (60 s in all).
pub const WAIT_ATTEMPTS: u32 = 12;

/// Waits for `kgsl_ts` on `drawctxt_id`, retrying `ETIMEDOUT` up to [`WAIT_ATTEMPTS`] times. `Ok` only when KGSL says
/// the timestamp retired; any other answer (every wait timed out, `EDEADLK` of an invalidated context, `ENOENT`, ...)
/// is returned, so the caller never treats the submit's buffers as idle.
pub fn wait_retired(dev: &dyn KgslDev, drawctxt_id: u32, kgsl_ts: u32) -> Result<(), Errno> {
    let mut last = Errno(libc::ETIMEDOUT);
    for _ in 0..WAIT_ATTEMPTS {
        match dev.wait_timestamp(drawctxt_id, kgsl_ts, WAIT_TIMEOUT_MS) {
            Ok(()) => return Ok(()),
            Err(e) if e.0 == libc::ETIMEDOUT => last = e,
            Err(e) => return Err(e),
        }
    }
    Err(last)
}

/// Per-interval fence retirement statistics: count, cumulative latency, max latency, and GPU wait time (microseconds).
#[derive(Default)]
pub struct Figures {
    pub retired: AtomicU64,
    pub sum_us: AtomicU64,
    pub max_us: AtomicU64,
    pub gpu_us: AtomicU64,
    /// Waits that never proved their timestamp retired, since the start (their buffers stay mapped).
    pub not_retired: AtomicU64,
}

/// One queued fence wait + post-GPU completion hook.
pub struct WaitJob {
    pub ctx_id: u32,
    pub ring_idx: u32,
    pub virtio_fence: u64,
    pub drawctxt_id: u32,
    pub kgsl_ts: u32,
    /// Runs after the wait: `true` when KGSL said the timestamp retired (or there was nothing to wait for).
    pub on_done: Box<dyn FnOnce(bool) + Send>,
}

struct QueuedJob {
    job: WaitJob,
    enqueued_us: u64,
}

#[derive(Default)]
struct State {
    queue: VecDeque<QueuedJob>,
    in_flight_ctx: Option<u32>,
    stop: bool,
}

impl State {
    fn has_context(&self, ctx_id: u32) -> bool {
        self.in_flight_ctx == Some(ctx_id) || self.queue.iter().any(|q| q.job.ctx_id == ctx_id)
    }

    fn has_any(&self) -> bool {
        self.in_flight_ctx.is_some() || !self.queue.is_empty()
    }
}

struct Shared {
    dev: Arc<dyn KgslDev>,
    state: Mutex<State>,
    work_cv: Condvar,
    done_cv: Condvar,
    retire: Mutex<Option<Retire>>,
    figures: Figures,
}

fn now_us() -> u64 {
    xh_core::time::monotonic_ns() / 1000
}

fn wait_cv<'a, T>(cv: &Condvar, guard: std::sync::MutexGuard<'a, T>) -> std::sync::MutexGuard<'a, T> {
    cv.wait(guard).unwrap_or_else(std::sync::PoisonError::into_inner)
}

/// Single-threaded FIFO fence waiter: runs until dropped.
pub struct Waiter {
    shared: Arc<Shared>,
    thread: Option<JoinHandle<()>>,
}

impl Waiter {
    /// Spawns the `kgsl-svm-fence` background worker thread (non-realtime, inherits xnuhost's policy).
    pub fn new(dev: Arc<dyn KgslDev>) -> Result<Self, String> {
        let shared = Arc::new(Shared {
            dev,
            state: Mutex::new(State::default()),
            work_cv: Condvar::new(),
            done_cv: Condvar::new(),
            retire: Mutex::new(None),
            figures: Figures::default(),
        });
        let s = shared.clone();
        let thread = xh_core::thread::spawn("kgsl-svm-fence", move || run(&s))
            .map_err(|e| format!("kgsl-svm-fence thread: {}", xh_core::sys::error_text(&e)))?;
        Ok(Self { shared, thread: Some(thread) })
    }

    /// Installs the virtio-gpu retirement callback.
    pub fn set_retire(&self, retire: Retire) {
        *lock(&self.shared.retire) = Some(retire);
    }

    /// Enqueues `job` in FIFO order and wakes the worker thread.
    pub fn enqueue(&self, job: WaitJob) {
        let mut g = lock(&self.shared.state);
        g.queue.push_back(QueuedJob { job, enqueued_us: now_us() });
        drop(g);
        self.shared.work_cv.notify_one();
    }

    /// Blocks until every queued and in-flight job belonging to `ctx_id` has finished both `on_done` and `retire`.
    pub fn flush_context(&self, ctx_id: u32) {
        let mut g = lock(&self.shared.state);
        while g.has_context(ctx_id) {
            g = wait_cv(&self.shared.done_cv, g);
        }
    }

    /// Blocks until every queued and in-flight job across all contexts has finished both `on_done` and `retire`.
    pub fn flush_all(&self) {
        let mut g = lock(&self.shared.state);
        while g.has_any() {
            g = wait_cv(&self.shared.done_cv, g);
        }
    }

    /// Timing counters for periodic diagnostics.
    pub fn figures(&self) -> &Figures {
        &self.shared.figures
    }

    /// Number of jobs currently queued or executing on the worker thread.
    pub fn pending(&self) -> usize {
        let g = lock(&self.shared.state);
        g.queue.len() + usize::from(g.in_flight_ctx.is_some())
    }
}

impl Drop for Waiter {
    fn drop(&mut self) {
        {
            let mut g = lock(&self.shared.state);
            g.stop = true;
        }
        self.shared.work_cv.notify_all();
        if let Some(t) = self.thread.take() {
            let _ = t.join();
        }
    }
}

fn run(s: &Shared) {
    loop {
        let item = {
            let mut g = lock(&s.state);
            loop {
                if g.stop {
                    return;
                }
                if let Some(item) = g.queue.pop_front() {
                    g.in_flight_ctx = Some(item.job.ctx_id);
                    break item;
                }
                g = wait_cv(&s.work_cv, g);
            }
        };

        let WaitJob { ctx_id, ring_idx, virtio_fence, drawctxt_id, kgsl_ts, on_done } = item.job;
        let mut retired = true;
        if drawctxt_id != 0 {
            let t_gpu = now_us();
            if wait_retired(s.dev.as_ref(), drawctxt_id, kgsl_ts).is_err() {
                retired = false;
                s.figures.not_retired.fetch_add(1, Ordering::Relaxed);
            }
            s.figures.gpu_us.fetch_add(now_us().saturating_sub(t_gpu), Ordering::Relaxed);
        }

        // Shadow readback / cache sync MUST complete before the guest observes the retired fence.
        on_done(retired);

        let took_us = now_us().saturating_sub(item.enqueued_us);
        s.figures.retired.fetch_add(1, Ordering::Relaxed);
        s.figures.sum_us.fetch_add(took_us, Ordering::Relaxed);
        s.figures.max_us.fetch_max(took_us, Ordering::Relaxed);

        let retire = lock(&s.retire).clone();
        if let Some(retire) = retire {
            retire(ctx_id, ring_idx, virtio_fence);
        }

        {
            let mut g = lock(&s.state);
            g.in_flight_ctx = None;
        }
        s.done_cv.notify_all();
    }
}

#[cfg(test)]
mod tests {
    use std::sync::atomic::AtomicBool;

    use super::super::uapi::{AllocResult, CmdIb, ProbeInfo};
    use super::*;
    struct FakeKgsl {
        waits: Mutex<Vec<(u32, u32, u32)>>,
        gate: Option<Arc<(Mutex<bool>, Condvar)>>,
        /// Errnos the next waits return, in order (0 = retired); empty: every wait retires.
        script: Mutex<VecDeque<i32>>,
    }

    impl FakeKgsl {
        fn new() -> Self {
            Self { waits: Mutex::new(Vec::new()), gate: None, script: Mutex::new(VecDeque::new()) }
        }

        fn gated(gate: Arc<(Mutex<bool>, Condvar)>) -> Self {
            Self { waits: Mutex::new(Vec::new()), gate: Some(gate), script: Mutex::new(VecDeque::new()) }
        }

        fn scripted(errnos: &[i32]) -> Self {
            let f = Self::new();
            lock(&f.script).extend(errnos.iter().copied());
            f
        }
    }

    impl KgslDev for FakeKgsl {
        fn probe(&self) -> Result<ProbeInfo, String> {
            Ok(ProbeInfo::default())
        }
        fn alloc_svm(&self, _size: u64, _flags: u32) -> Result<AllocResult, Errno> {
            Err(Errno(libc::ENOTSUP))
        }
        fn mmap_svm(&self, _id: u32, _iova: u64, _mmapsize: u64) -> Result<*mut u8, Errno> {
            Err(Errno(libc::ENOTSUP))
        }
        fn munmap_svm(&self, _ptr: *mut u8, _mmapsize: u64) {}
        fn gpuobj_gpuaddr(&self, _id: u32) -> Result<u64, Errno> {
            Err(Errno(libc::ENOTSUP))
        }
        fn free_id(&self, _id: u32) {}
        fn sync_cache(&self, _id: u32, _offset: u64, _length: u64, _op: u32) -> Result<(), Errno> {
            Ok(())
        }
        fn drawctxt_create(&self, _flags: u32) -> Result<u32, Errno> {
            Err(Errno(libc::ENOTSUP))
        }
        fn drawctxt_destroy(&self, _drawctxt_id: u32) {}
        fn gpu_command(&self, _drawctxt_id: u32, _timestamp: u32, _cmds: &[CmdIb]) -> Result<(), Errno> {
            Ok(())
        }
        fn wait_timestamp(&self, drawctxt_id: u32, timestamp: u32, timeout_ms: u32) -> Result<(), Errno> {
            if let Some(gate) = &self.gate {
                let mut g = lock(&gate.0);
                while !*g {
                    g = wait_cv(&gate.1, g);
                }
            }
            lock(&self.waits).push((drawctxt_id, timestamp, timeout_ms));
            match lock(&self.script).pop_front() {
                Some(e) if e != 0 => Err(Errno(e)),
                _ => Ok(()),
            }
        }
        fn reset_stat(&self, _drawctxt_id: u32) -> Result<u32, Errno> {
            Ok(0)
        }
    }

    #[test]
    fn fifo_order_and_on_done_before_retire() {
        let dev = Arc::new(FakeKgsl::new());
        let waiter = Waiter::new(dev.clone()).expect("spawn waiter");
        let events = Arc::new(Mutex::new(Vec::<String>::new()));

        let ev_retire = events.clone();
        waiter.set_retire(Arc::new(move |ctx, ring, fence| {
            lock(&ev_retire).push(format!("retire:{ctx}:{ring}:{fence}"));
        }));

        for i in 1..=3u64 {
            let ev_done = events.clone();
            waiter.enqueue(WaitJob {
                ctx_id: 1,
                ring_idx: 1,
                virtio_fence: i,
                drawctxt_id: if i == 2 { 0 } else { 7 },
                kgsl_ts: i as u32,
                on_done: Box::new(move |_| {
                    lock(&ev_done).push(format!("done:{i}"));
                }),
            });
        }
        waiter.flush_all();

        assert_eq!(waiter.pending(), 0);
        assert_eq!(waiter.figures().retired.load(Ordering::Relaxed), 3);
        assert_eq!(*lock(&events), vec!["done:1", "retire:1:1:1", "done:2", "retire:1:1:2", "done:3", "retire:1:1:3"]);
        // drawctxt_id == 0 skips wait_timestamp.
        assert_eq!(*lock(&dev.waits), vec![(7, 1, WAIT_TIMEOUT_MS), (7, 3, WAIT_TIMEOUT_MS)]);
    }

    #[test]
    fn flush_context_waits_for_in_flight_and_queued() {
        let gate = Arc::new((Mutex::new(false), Condvar::new()));
        let dev = Arc::new(FakeKgsl::gated(gate.clone()));
        let waiter = Arc::new(Waiter::new(dev).expect("spawn waiter"));

        let ctx1_done = Arc::new(AtomicBool::new(false));
        let ctx2_done = Arc::new(AtomicBool::new(false));
        let retired = Arc::new(Mutex::new(Vec::<(u32, u64)>::new()));

        let ret = retired.clone();
        waiter.set_retire(Arc::new(move |ctx, _ring, fence| {
            lock(&ret).push((ctx, fence));
        }));

        let c1 = ctx1_done.clone();
        waiter.enqueue(WaitJob {
            ctx_id: 10,
            ring_idx: 1,
            virtio_fence: 1,
            drawctxt_id: 1,
            kgsl_ts: 1,
            on_done: Box::new(move |_| c1.store(true, Ordering::SeqCst)),
        });
        let c2 = ctx2_done.clone();
        waiter.enqueue(WaitJob {
            ctx_id: 20,
            ring_idx: 1,
            virtio_fence: 2,
            drawctxt_id: 2,
            kgsl_ts: 2,
            on_done: Box::new(move |_| c2.store(true, Ordering::SeqCst)),
        });

        // Flushing an unrelated context returns immediately even while ctx 10 and 20 are blocked.
        waiter.flush_context(99);
        assert!(!ctx1_done.load(Ordering::SeqCst));
        assert!(waiter.pending() >= 1);

        let w2 = waiter.clone();
        let flusher = std::thread::spawn(move || w2.flush_context(10));

        // Release the gate so ctx 10 and ctx 20 can complete.
        *lock(&gate.0) = true;
        gate.1.notify_all();

        flusher.join().expect("flush_context join");
        assert!(ctx1_done.load(Ordering::SeqCst));
        assert!(lock(&retired).contains(&(10, 1)));

        waiter.flush_all();
        assert!(ctx2_done.load(Ordering::SeqCst));
        assert_eq!(waiter.pending(), 0);
    }

    #[test]
    fn clean_drop_without_hanging() {
        let dev = Arc::new(FakeKgsl::new());
        let waiter = Waiter::new(dev).expect("spawn waiter");
        drop(waiter);
    }

    #[test]
    fn wait_retired_retries_timeouts_and_reports_the_rest() {
        // Two timeouts, then retired: Ok after three waits.
        let dev = FakeKgsl::scripted(&[libc::ETIMEDOUT, libc::ETIMEDOUT, 0]);
        assert!(wait_retired(&dev, 3, 9).is_ok());
        assert_eq!(lock(&dev.waits).len(), 3);

        // Every wait times out: not retired after WAIT_ATTEMPTS waits.
        let dev = FakeKgsl::scripted(&[libc::ETIMEDOUT; WAIT_ATTEMPTS as usize + 1]);
        assert_eq!(wait_retired(&dev, 3, 9), Err(Errno(libc::ETIMEDOUT)));
        assert_eq!(lock(&dev.waits).len(), WAIT_ATTEMPTS as usize);

        // Any other error (an invalidated context) is reported at once.
        let dev = FakeKgsl::scripted(&[libc::EDEADLK]);
        assert_eq!(wait_retired(&dev, 3, 9), Err(Errno(libc::EDEADLK)));
        assert_eq!(lock(&dev.waits).len(), 1);
    }

    #[test]
    fn a_job_that_never_retires_runs_on_done_false() {
        let dev = Arc::new(FakeKgsl::scripted(&[libc::EDEADLK]));
        let waiter = Waiter::new(dev).expect("spawn waiter");
        let seen = Arc::new(Mutex::new(Vec::new()));
        for (fence, ts) in [(1u64, 1u32), (2, 2)] {
            let s = seen.clone();
            waiter.enqueue(WaitJob {
                ctx_id: 1,
                ring_idx: 1,
                virtio_fence: fence,
                drawctxt_id: 4,
                kgsl_ts: ts,
                on_done: Box::new(move |retired| lock(&s).push((fence, retired))),
            });
        }
        waiter.flush_all();
        assert_eq!(*lock(&seen), vec![(1, false), (2, true)]);
        assert_eq!(waiter.figures().not_retired.load(Ordering::Relaxed), 1);
    }
}
