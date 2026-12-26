// SPDX-License-Identifier: MIT
//! One frame of the render server end to end, as the host sees it (fix/frame-path, 2026-11-24). A lasting line every
//! 10 s while the guest draws, its stages as p50/p95/max in milliseconds:
//!
//! ```text
//! frame: 10 s: 137 guest frames (13.7/s), 120 of them under 0.5 s apart; ms p50/p95/max: interval 8.4/33.0/120.0;
//!   flush -> the next frame's first GPU submission (the render server's CPU and its waits) 5.0/20.0/60.0; first
//!   submission -> flush 3.0/9.0/20.0, of it GPU (submission -> retired, 119 fences) 2.0/6.0/18.0 and retired -> the
//!   guest's flush 1.0/4.0/10.0; the helper's answer 6.0/12.0/40.0; touch -> next flush 20.0/60.0/90.0 (45 touches);
//!   3 flushes with no GPU work before them
//! ```
//!
//! `frame-gap-probe` (opt-in, `docs/switches.md`) bins vCPU wall between consecutive flushes by iOS turns,
//! guest idle and the remaining time. It also reports vCPU host runqueue wait, which can overlap those
//! bins. A category is counted when it exceeds a third of aggregate vCPU wall. Compare with the `frame:`
//! line's pre-submission interval to assess which render stage incurred the delay.
//!
//! The events, each from where it happens: a fenced submission of the render server's context and its retirement
//! (gpu3d_kgsl.rs), the guest's flush of its scanout (virtio_gpu.rs: what its display driver sends once the frame's
//! GPU work is done, DroidVMVirtioGpuDisplay.cpp), the helper's answer (display.rs) and each touch frame sent to the
//! guest (input.rs). A frame is the span between two flushes: "flush -> first submission" is what the render server
//! did before its GPU work (CoreAnimation's commit, layout, encoding, and its waits: for vsync, a Mach reply, a CPU), and
//! "first submission -> flush" its GPU work and the guest's way back to the swap. The interval is their sum. Only
//! intervals under BURST_US count in it (a frame after a pause is no frame rate). The helper's own line
//! (`oneios-display: 10 s: ...`, control/display.log) has the rest: its read, its buffer wait, its post.
//!
//! The helper's answer is when the guest's flush stopped waiting: with `display-ack=send` (the default is `done`),
//! that is the frame's send to the helper (sub-millisecond), and the helper's copy shows in the 10 s display line
//! instead ("the helper's copies confirmed after").
//!
//! Cost: a lock and a few stores per event (about 2000 a second at most), no allocation, nothing when idle.
use crate::perf::Hist;
use std::sync::atomic::{AtomicBool, Ordering::Relaxed};
use std::sync::{Mutex, MutexGuard};
use xh_core::logi;

/// Whether the frame-gap probe samples and reports (off: the default; session.rs, `frame-gap-probe`).
static PROBE: AtomicBool = AtomicBool::new(false);

/// session.rs: turn the frame-gap probe on.
pub fn set_probe(on: bool) {
    PROBE.store(on, Relaxed);
}

/// Two flushes further apart than this are a pause, not a frame interval.
pub const BURST_US: u64 = 500_000;
/// The report's period.
pub const PERIOD_US: u64 = 10_000_000;

#[derive(Default)]
struct State {
    since: u64,
    last_flush: u64,
    /// the render server's first fenced submission since the last flush (0: none)
    first_submit: u64,
    /// its latest retirement
    last_retire: u64,
    /// the first touch frame sent since the last flush (0: none)
    touch: u64,
    flushes: u64,
    burst: u64,
    no_gpu: u64,
    touches: u64,
    interval: Hist,
    before_gpu: Hist,
    to_flush: Hist,
    gpu: Hist,
    retired_to_flush: Hist,
    answer: Hist,
    touch_to_flush: Hist,
    /// frame-gap-probe: how many gaps, and the gap lengths by their dominant attribution, plus the waited share.
    gaps: u64,
    gap_ms: Hist,
    gap_busy: (u64, Hist),
    gap_trap: (u64, Hist),
    gap_idle: (u64, Hist),
    gap_wait: (u64, Hist),
    waited_pct: Hist,
}

static STATE: Mutex<Option<State>> = Mutex::new(None);

fn state() -> MutexGuard<'static, Option<State>> {
    STATE.lock().unwrap_or_else(|e| e.into_inner())
}

fn with(f: impl FnOnce(&mut State)) {
    let mut g = state();
    f(g.get_or_insert_with(State::default));
}

fn add(h: &mut Hist, us: u64) {
    h.add(us.saturating_mul(1000));
}

impl State {
    fn submit(&mut self, now: u64) {
        if self.first_submit == 0 {
            self.first_submit = now;
        }
    }

    fn retired(&mut self, now: u64, took: u64) {
        self.last_retire = now;
        add(&mut self.gpu, took);
    }

    fn touched(&mut self, scan: u64) {
        if self.touch == 0 {
            self.touch = scan.max(1);
        }
    }

    /// The flush's own counts (tests drive it directly; the session's path is [`Self::flush_and_gap`]).
    #[cfg_attr(not(test), allow(dead_code))]
    fn flush(&mut self, now: u64) {
        self.flush_and_gap(now, None);
    }
    /// The flush's counts, then the frame-gap-probe's attribution of the wall since the last flush (`sample`, None
    /// off, None on the first flush of a session or a vCPU): busy (iOS turns), trap (host kernel), idle and
    /// runnable-on-the-host shares over all started vCPUs; a category owns the gap when it holds over a third.
    fn flush_and_gap(&mut self, now: u64, sample: Option<crate::cpu::GapSample>) {
        let last = self.last_flush;
        self.flush_counts(now);
        let Some(sample) = sample else { return };
        let Some(gap) = now.checked_sub(last) else { return };
        if last == 0 || gap == 0 || gap >= BURST_US {
            return; // a pause is no frame gap
        }
        let (mut wall, mut busy, mut trap, mut idle, mut wait) = (0u64, 0, 0, 0, 0);
        for p in &sample.part {
            wall += p.busy + p.idle + p.kernel;
            busy += p.busy;
            trap += p.kernel;
            idle += p.idle;
            wait += p.wait;
        }
        if wall == 0 {
            return;
        }
        self.gaps += 1;
        add(&mut self.gap_ms, gap);
        // Runqueue wait can overlap the guest-state counters, so report it separately.
        self.waited_pct.add(wait.saturating_mul(100_000_000) / wall);
        // A category owns the gap when it holds over a third of the wall.
        for (share, tally) in [(busy, &mut self.gap_busy), (trap, &mut self.gap_trap)] {
            if share * 3 > wall {
                tally.0 += 1;
                add(&mut tally.1, gap);
            }
        }
        for (share, tally) in [(idle, &mut self.gap_idle), (wait, &mut self.gap_wait)] {
            if share * 3 > wall {
                tally.0 += 1;
                add(&mut tally.1, gap);
            }
        }
    }

    /// The flush's own counts, as before.
    fn flush_counts(&mut self, now: u64) {
        self.flushes += 1;
        if self.since == 0 {
            self.since = now;
        }
        if self.last_flush != 0 && now >= self.last_flush && now - self.last_flush < BURST_US {
            self.burst += 1;
            add(&mut self.interval, now - self.last_flush);
        }
        if self.first_submit != 0 && now >= self.first_submit {
            if self.last_flush != 0
                && self.first_submit >= self.last_flush
                && self.first_submit - self.last_flush < BURST_US
            {
                add(&mut self.before_gpu, self.first_submit - self.last_flush);
            }
            add(&mut self.to_flush, now - self.first_submit);
            if self.last_retire >= self.first_submit && now >= self.last_retire {
                add(&mut self.retired_to_flush, now - self.last_retire);
            }
        } else {
            self.no_gpu += 1;
        }
        if self.touch != 0 && now >= self.touch {
            self.touches += 1;
            add(&mut self.touch_to_flush, now - self.touch);
        }
        self.touch = 0;
        self.first_submit = 0;
        self.last_flush = now;
    }
}

/// A fenced submission of the render server's context (CLOCK_MONOTONIC us).
pub fn render_submit(now: u64) {
    with(|s| s.submit(now));
}

/// A fence of the render server retired, `took` us after its submission.
pub fn render_retired(now: u64, took: u64) {
    with(|s| s.retired(now, took));
}

/// A touch frame went to the guest (its scan time, us).
pub fn touch(scan: u64) {
    with(|s| s.touched(scan));
}

/// The guest flushed its scanout: a frame.
pub fn flush(now: u64) {
    let snap = PROBE.load(Relaxed).then(crate::cpu::gap_sample);
    with(|s| s.flush_and_gap(now, snap));
    report(now);
}

/// The helper answered a frame `took` us after xnuhost handed it over (the guest's flush waited that long).
pub fn answered(took: u64) {
    with(|s| add(&mut s.answer, took));
}

/// p50/p95/max in ms, or "-" with no sample.
fn three(h: &Hist) -> String {
    if h.n == 0 {
        return "-".into();
    }
    let ms = |ns: u64| ns as f64 / 1e6;
    format!("{:.1}/{:.1}/{:.1}", ms(h.quantile(0.5)), ms(h.quantile(0.95)), ms(h.max_ns))
}

/// The 10 s lines, when 10 s have passed since the period's first flush (no timer: called at each flush and by the
/// display's reader). The period's figures are reset. Returns the `frame:` line and, with the probe on and gaps in
/// the period, the `frame-gap:` line.
pub fn report(now: u64) {
    let lines = state().as_mut().map_or((None, None), |s| s.take(now));
    if let Some(line) = lines.0 {
        logi!("{}", line);
    }
    if let Some(line) = lines.1 {
        logi!("{}", line);
    }
}

impl State {
    /// The lines once the period is over (None before, or with no flush in it), and a new period that keeps what
    /// spans two (the last flush, a submission or touch not flushed yet, the last retirement).
    fn take(&mut self, now: u64) -> (Option<String>, Option<String>) {
        if self.since == 0 || now < self.since + PERIOD_US {
            return (None, None);
        }
        let secs = (now - self.since) as f64 / 1e6;
        let line = format_line(self, secs);
        let gap_line = (self.gaps != 0).then(|| format_gap_line(self, secs));
        let (last_flush, first_submit, last_retire, touch) =
            (self.last_flush, self.first_submit, self.last_retire, self.touch);
        *self = State { last_flush, first_submit, last_retire, touch, ..State::default() };
        (line, gap_line)
    }
}

/// p50/p95/max of a probe tally's gap lengths in ms, or "-" with none.
fn tally_three(t: &(u64, Hist)) -> String {
    three(&t.1)
}

/// The `frame-gap:` line: the gaps' length, how many belong to each attribution (a category owns a gap when it
/// holds over a third of all started vCPUs' wall), and the waited share. Only with the probe on and gaps seen.
fn format_gap_line(s: &State, secs: f64) -> String {
    format!(
        "frame-gap: {} s: {} gaps (ms p50/p95/max {}) between flushes: iOS turns {}, other vCPU time {}, guest idle {}, \
         host runqueue wait {}; waited for a host CPU, % of wall p50/p95/max {}",
        secs,
        s.gaps,
        three(&s.gap_ms),
        tally_three(&s.gap_busy),
        tally_three(&s.gap_trap),
        tally_three(&s.gap_idle),
        tally_three(&s.gap_wait),
        three(&s.waited_pct)
    )
}

fn format_line(s: &State, secs: f64) -> Option<String> {
    if s.flushes == 0 {
        return None;
    }
    let touches = if s.touches != 0 {
        format!("; touch -> next flush {} ({} touches)", three(&s.touch_to_flush), s.touches)
    } else {
        String::new()
    };
    Some(format!(
        "frame: {secs:.0} s: {} guest frames ({:.1}/s), {} of them under 0.5 s apart; ms p50/p95/max: interval {}; flush \
         -> the next frame's first GPU submission (the render server's CPU and its waits) {}; first submission -> flush \
         {}, of it GPU (submission -> retired, {} fences) {} and retired -> the guest's flush {}; the helper's answer \
         {}{touches}; {} flushes with no GPU work before them",
        s.flushes,
        s.flushes as f64 / secs.max(0.001),
        s.burst,
        three(&s.interval),
        three(&s.before_gpu),
        three(&s.to_flush),
        s.gpu.n,
        three(&s.gpu),
        three(&s.retired_to_flush),
        three(&s.answer),
        s.no_gpu
    ))
}

#[cfg(test)]
mod tests {
    use super::*;

    /// The stages of a stream of frames: 8 ms apart, the render server's CPU 3 ms, its GPU work 4 ms, the guest's
    /// flush 1 ms after the retirement, a touch 7 ms before a flush; a pause of a second is no interval; a flush with no
    /// GPU work before it counts as such.
    #[test]
    fn stages() {
        let mut s = State::default();
        let mut t = 1_000_000u64;
        s.flush(t);
        for i in 0..20 {
            if i == 5 {
                s.touched(t + 1000);
                s.touched(t + 2000); // the first one counts
            }
            s.submit(t + 3000);
            s.submit(t + 4000); // a second submission of the same frame
            s.retired(t + 7000, 4000);
            t += 8000;
            s.flush(t);
        }
        t += 1_000_000; // a pause
        s.flush(t);
        let line = format_line(&s, 10.0).unwrap();
        assert_eq!(s.burst, 20);
        assert_eq!(s.no_gpu, 2); // the first flush and the one after the pause
        assert!(line.starts_with("frame: 10 s: 22 guest frames (2.2/s), 20 of them under 0.5 s apart"), "{line}");
        assert!(line.contains("interval 8.0/8.0/8.0"), "{line}");
        assert!(line.contains("(the render server's CPU and its waits) 3.0/3.0/3.0"), "{line}");
        assert!(line.contains("first submission -> flush 5.0/5.0/5.0"), "{line}");
        assert!(line.contains("GPU (submission -> retired, 20 fences) 4.0/4.0/4.0"), "{line}");
        assert!(line.contains("retired -> the guest's flush 1.0/1.0/1.0"), "{line}");
        assert!(line.contains("touch -> next flush 7.0/7.0/7.0 (1 touches)"), "{line}");
        assert!(line.contains("the helper's answer -"), "{line}");
    }

    /// A period is reported once 10 s have passed since its first flush, and the next starts empty but for what spans
    /// the two.
    #[test]
    fn period() {
        let mut s = State::default();
        let t0 = 5_000_000u64;
        s.flush(t0);
        s.submit(t0 + 2000);
        s.retired(t0 + 6000, 4000);
        s.flush(t0 + 8000);
        add(&mut s.answer, 5000);
        assert!(s.take(t0 + PERIOD_US - 1).0.is_none());
        s.submit(t0 + 9000);
        let (line, gap) = s.take(t0 + PERIOD_US);
        assert!(line.unwrap().contains("the helper's answer 5.0/5.0/5.0"));
        assert!(gap.is_none(), "{gap:?}"); // the probe was never fed: no gap line
        assert!(
            s.flushes == 0 && s.gpu.n == 0 && s.since == 0 && s.last_flush == t0 + 8000 && s.first_submit == t0 + 9000
        );
        assert!(s.take(t0 + 3 * PERIOD_US).0.is_none()); // nothing since: no line
        s.flush(t0 + 3 * PERIOD_US);
        assert!(s.before_gpu.n == 1 && s.interval.n == 0); // submitted 1 ms after a flush; the flush 30 s later: a pause
    }

    /// The gap probe: a gap attributed to where the vCPUs' wall went. Two vCPUs of 30 ms of wall in one 30 ms
    /// (30000 us) gap: the first all busy (iOS turns), the second 20 ms in the host's kernel (trap service) and 10 ms
    /// idle. Busy holds over a third (10/30) and the kernel too (20/30); idle does not. A second, all-idle 20 ms gap
    /// counts alone; a pause of a second counts no gap. The period's line names the tallies.
    #[test]
    fn gap_probe() {
        let mut s = State::default();
        let part = |busy: u64, idle: u64, kernel: u64, wait: u64| crate::cpu::GapPart { busy, idle, kernel, wait };
        let sample = |a: crate::cpu::GapPart, b: crate::cpu::GapPart| {
            let mut parts = [crate::cpu::GapPart::default(); crate::cpu::MAX_GAP_PARTS];
            parts[0] = a;
            parts[1] = b;
            crate::cpu::GapSample { part: parts }
        };
        let t0 = 1_000_000u64;
        s.flush(t0); // the first flush: no gap (nothing before)
                     // a 30 ms gap: vCPU0 busy 30 ms; vCPU1 trap 25 ms + idle 5 ms (wall 60 ms over two vCPUs)
        s.flush_and_gap(t0 + 30_000, Some(sample(part(30_000, 0, 0, 30_000), part(0, 5_000, 25_000, 0))));
        // a 20 ms gap: one vCPU, all idle
        s.flush_and_gap(t0 + 50_000, Some(sample(part(0, 20_000, 0, 0), part(0, 0, 0, 0))));
        s.flush_and_gap(t0 + 1_050_000, Some(sample(part(50_000, 0, 0, 0), part(0, 0, 0, 0)))); // a pause: no gap
        assert_eq!(s.gaps, 2);
        assert_eq!(s.gap_busy.0, 1);
        assert_eq!(s.gap_trap.0, 1);
        assert_eq!(s.gap_idle.0, 1);
        assert_eq!(s.gap_wait.0, 1);
        assert_eq!(s.gap_ms.n, 2);
        // the reported period carries the gap line; the reset keeps the last flush only
        s.since = t0;
        let (_, gap_line) = s.take(t0 + 30_000 + PERIOD_US);
        let line = gap_line.expect("a gap line with gaps in the period");
        assert!(line.starts_with("frame-gap:"), "{line}");
        assert!(line.contains("2 gaps"), "{line}");
        assert!(line.ends_with("/50.0"), "{line}");
        // the last flush survives into the new period (the pause's flush updates it)
        assert_eq!(s.last_flush, t0 + 1_050_000);
        assert_eq!(s.gaps, 0);
    }
}
