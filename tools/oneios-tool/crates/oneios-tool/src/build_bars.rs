//! Terminal multi-progress display for the independent `build all` lanes.
//!
//! The parent owns this value and shares it (usually in an `Arc`) with the lane
//! output threads. Calls only redraw in response to output; no timer or polling
//! thread is needed. Ordinary output retains its stdout/stderr destination.

use std::io::{self, IsTerminal, Write};
use std::sync::{Arc, Mutex, OnceLock};
use std::time::{Duration, Instant};

use serde_json::Value;

use crate::build_progress::{format_duration, human_bytes, is_bytes, Record as ProgressRecord};

const REDRAW_INTERVAL: Duration = Duration::from_millis(120);
const BAR_WIDTH: usize = 24;

/// A collection of lane progress bars, or line-oriented output when stderr is
/// not a terminal. This type is safe to share between lane output threads.
pub struct Bars {
    active: bool,
    state: Mutex<State>,
}

struct State {
    lanes: Vec<Lane>,
    drawn: usize,
    last_draw: Option<Instant>,
}

struct Lane {
    name: String,
    record: ProgressRecord,
    started: Instant,
    finished: bool,
}

impl State {
    fn update(&mut self, lane: &str, record: ProgressRecord) -> bool {
        match self.lanes.iter().position(|entry| entry.name == lane) {
            Some(index) => {
                self.lanes[index].record = record;
                self.lanes[index].finished = false;
                false
            }
            None => {
                self.lanes.push(Lane { name: lane.to_owned(), record, started: Instant::now(), finished: false });
                true
            }
        }
    }

    fn finish(&mut self, lane: &str) {
        match self.lanes.iter_mut().find(|entry| entry.name == lane) {
            Some(entry) => entry.finished = true,
            None => self.lanes.push(Lane {
                name: lane.to_owned(),
                record: ProgressRecord { phase: "finished".to_owned(), ..ProgressRecord::default() },
                started: Instant::now(),
                finished: true,
            }),
        }
    }
}

impl Bars {
    /// Create a renderer. Bars are active only when stderr is a terminal;
    /// otherwise progress and ordinary messages are emitted as complete lines.
    pub fn new() -> Self {
        Self {
            active: io::stderr().is_terminal(),
            state: Mutex::new(State { lanes: Vec::new(), drawn: 0, last_draw: None }),
        }
    }

    /// Report a transformed `@@BUILD_PROGRESS` JSON value for one lane.
    pub fn progress(&self, lane: &str, value: &Value) {
        let record = ProgressRecord::parse(lane, value);
        let mut state = lock(&self.state);
        let new_lane = state.update(lane, record);
        let entry = state.lanes.iter().find(|entry| entry.name == lane).expect("the updated lane exists");
        if !self.active {
            let elapsed = entry.record.elapsed_secs.unwrap_or_else(|| entry.started.elapsed().as_secs());
            write_plain(lane, true, &format_text(&entry.record, elapsed));
            return;
        }

        let due = state.last_draw.is_none_or(|last| last.elapsed() >= REDRAW_INTERVAL);
        if new_lane || due {
            draw(&mut state);
        }
    }

    /// Report one ordinary stdout or stderr line without losing it behind the
    /// bars. The original destination and the existing lane prefix are kept.
    pub fn line(&self, lane: &str, stderr: bool, line: &str) {
        let mut state = lock(&self.state);
        if self.active {
            clear(&mut state);
        }
        write_plain(lane, stderr, line);
        if self.active {
            draw(&mut state);
        }
    }

    /// Mark a lane finished and immediately redraw it (or emit a fallback line).
    pub fn finish(&self, lane: &str) {
        let mut state = lock(&self.state);
        state.finish(lane);
        if self.active {
            draw(&mut state);
        } else {
            write_plain(lane, true, "finished");
        }
    }
}

impl Default for Bars {
    fn default() -> Self {
        Self::new()
    }
}

/// The process-wide renderer shared by lane readers and in-process build steps.
pub fn shared() -> Arc<Bars> {
    static SHARED: OnceLock<Arc<Bars>> = OnceLock::new();
    SHARED.get_or_init(|| Arc::new(Bars::new())).clone()
}

fn lock<T>(mutex: &Mutex<T>) -> std::sync::MutexGuard<'_, T> {
    mutex.lock().unwrap_or_else(|error| error.into_inner())
}

fn write_plain(lane: &str, stderr: bool, line: &str) {
    if stderr {
        let mut output = io::stderr().lock();
        let _ = writeln!(output, "[{lane}] {line}");
        let _ = output.flush();
    } else {
        let mut output = io::stdout().lock();
        let _ = writeln!(output, "[{lane}] {line}");
        let _ = output.flush();
    }
}

/// Remove the drawn bars and leave the cursor where ordinary output can be
/// written. Lane contents remain in `state` and are redrawn afterwards.
fn clear(state: &mut State) {
    if state.drawn == 0 {
        return;
    }
    let mut output = io::stderr().lock();
    let _ = write!(output, "\x1b[{}F", state.drawn);
    for _ in 0..state.drawn {
        let _ = write!(output, "\x1b[2K\x1b[1E");
    }
    let _ = write!(output, "\x1b[{}F", state.drawn);
    let _ = output.flush();
    state.drawn = 0;
}

fn draw(state: &mut State) {
    let mut output = io::stderr().lock();
    if state.drawn > 0 {
        let _ = write!(output, "\x1b[{}F", state.drawn);
    }
    for lane in &state.lanes {
        let _ = write!(output, "\r\x1b[2K{}\n", format_lane(lane));
    }
    let _ = output.flush();
    state.drawn = state.lanes.len();
    state.last_draw = Some(Instant::now());
}

fn format_lane(lane: &Lane) -> String {
    let elapsed = lane.record.elapsed_secs.unwrap_or_else(|| lane.started.elapsed().as_secs());
    let (bar, percentage) = progress_bar(lane.record.done, lane.record.total, lane.finished);
    let percentage = if lane.finished {
        "  done".to_owned()
    } else {
        percentage.map_or_else(|| "   --%".to_owned(), |percentage| format!("{percentage:>5.1}%"))
    };
    let mut line = format!("{:<10} [{bar}] {percentage}", lane.name);
    if let Some(done) = lane.record.done {
        let unit = lane.record.unit.as_deref().unwrap_or("items");
        line.push_str("  ");
        line.push_str(&format_amount(done, unit));
        if let Some(total) = lane.record.total {
            line.push_str(" / ");
            line.push_str(&format_amount(total, unit));
        }
    }
    if !lane.finished {
        if let Some(rate) = lane.record.rate {
            line.push_str("  ");
            line.push_str(&format_rate(rate, lane.record.unit.as_deref()));
        }
        if let Some(eta) = lane.record.eta() {
            line.push_str("  ETA ");
            line.push_str(&format_duration(eta));
        }
    }
    line.push(' ');
    line.push_str(if lane.finished { "finished" } else { &lane.record.phase });
    line.push(' ');
    line.push_str(&format_duration(elapsed));
    line
}

fn format_text(record: &ProgressRecord, elapsed: u64) -> String {
    let mut line = record.phase.clone();
    if let Some(done) = record.done {
        let unit = record.unit.as_deref().unwrap_or("items");
        line.push_str("  ");
        line.push_str(&format_amount(done, unit));
        if let Some(total) = record.total {
            line.push_str(" / ");
            line.push_str(&format_amount(total, unit));
            line.push_str(&format!(" ({:.1}%)", percentage(done, total).unwrap_or(0.0)));
        }
    }
    if let Some(rate) = record.rate {
        line.push_str("  ");
        line.push_str(&format_rate(rate, record.unit.as_deref()));
    }
    if let Some(eta) = record.eta() {
        line.push_str("  ETA ");
        line.push_str(&format_duration(eta));
    }
    line.push(' ');
    line.push_str(&format_duration(elapsed));
    line
}

fn percentage(done: u64, total: u64) -> Option<f64> {
    (total > 0).then(|| (100.0 * done as f64 / total as f64).clamp(0.0, 100.0))
}

fn progress_bar(done: Option<u64>, total: Option<u64>, finished: bool) -> (String, Option<f64>) {
    if finished {
        return ("=".repeat(BAR_WIDTH), Some(100.0));
    }
    match (done, total) {
        (Some(done), Some(total)) if total > 0 => {
            let filled = (done.min(total) as u128 * BAR_WIDTH as u128 / total as u128) as usize;
            let bar = format!("{}{}", "=".repeat(filled), "-".repeat(BAR_WIDTH - filled));
            (bar, percentage(done, total))
        }
        _ => ("?".repeat(BAR_WIDTH), None),
    }
}

fn format_amount(amount: u64, unit: &str) -> String {
    if is_bytes(unit) {
        human_bytes(amount as f64)
    } else {
        format!("{amount} {unit}")
    }
}

fn format_rate(rate: f64, unit: Option<&str>) -> String {
    let unit = unit.unwrap_or("items");
    if is_bytes(unit) {
        format!("{}/s", human_bytes(rate))
    } else {
        format!("{rate:.1} {unit}/s")
    }
}

#[cfg(test)]
mod tests {
    use serde_json::json;

    use super::*;

    #[test]
    fn parses_transformed_records_and_removes_the_duplicate_lane_prefix() {
        let value = json!({
            "phase": "kernel: hosted kernel compile",
            "done": 2,
            "total": 8,
            "unit": "files",
            "rate": 1.5,
            "eta_secs": 4,
            "elapsed_secs": 9
        });
        assert_eq!(
            ProgressRecord::parse("kernel", &value),
            ProgressRecord {
                phase: "hosted kernel compile".to_owned(),
                done: Some(2),
                total: Some(8),
                unit: Some("files".to_owned()),
                rate: Some(1.5),
                eta_secs: Some(4),
                elapsed_secs: Some(9),
            }
        );
    }

    #[test]
    fn formats_human_units_measured_rate_eta_phase_and_elapsed_time() {
        let lane = Lane {
            name: "kernel".to_owned(),
            record: ProgressRecord::parse(
                "kernel",
                &json!({
                    "phase": "kernel: compile",
                    "done": 2048,
                    "total": 8192,
                    "unit": "bytes",
                    "rate": 1536.0,
                    "eta_secs": 4,
                    "elapsed_secs": 65
                }),
            ),
            started: Instant::now(),
            finished: false,
        };
        let line = format_lane(&lane);
        assert!(line.contains("25.0%"), "{line}");
        assert!(line.contains("2.0 KiB / 8.0 KiB"), "{line}");
        assert!(line.contains("1.5 KiB/s"), "{line}");
        assert!(line.contains("ETA 4s"), "{line}");
        assert!(line.contains("compile 1m05s"), "{line}");
        let (bar, _) = progress_bar(Some(2048), Some(8192), false);
        assert_eq!(bar.len(), BAR_WIDTH);
    }

    #[test]
    fn zero_and_missing_totals_are_indeterminate_without_nan() {
        for value in [
            json!({"phase":"fetch: download", "done":12, "total":0, "unit":"files"}),
            json!({"phase":"fetch: download", "done":12, "unit":"files"}),
        ] {
            let record = ProgressRecord::parse("fetch", &value);
            assert_eq!(record.total, None);
            assert_eq!(record.eta(), None);
            let lane = Lane { name: "fetch".to_owned(), record, started: Instant::now(), finished: false };
            let line = format_lane(&lane);
            assert!(line.contains("--%"), "{line}");
            assert!(line.contains("12 files"), "{line}");
            assert!(line.contains("????"), "{line}");
            assert!(!line.contains("NaN"), "{line}");
            assert!(!line.contains("inf"), "{line}");
        }
    }

    #[test]
    fn phase_only_records_and_finished_unknown_totals_remain_well_formed() {
        let record = ProgressRecord::parse("helpers", &json!({"phase":"helpers: working"}));
        assert!(format_text(&record, 3).contains("working 3s"));
        let (bar, percentage) = progress_bar(record.done, record.total, false);
        assert_eq!(bar, "?".repeat(BAR_WIDTH));
        assert_eq!(percentage, None);

        let (bar, _) = progress_bar(record.done, record.total, true);
        assert_eq!(bar, "=".repeat(BAR_WIDTH));
        let lane = Lane { name: "helpers".to_owned(), record, started: Instant::now(), finished: true };
        let line = format_lane(&lane);
        assert!(line.contains("done"), "{line}");
        assert!(line.contains("finished"), "{line}");
        assert!(!line.contains("NaN"), "{line}");
    }

    #[test]
    fn derives_eta_only_from_a_finite_positive_measured_rate() {
        let record = ProgressRecord::parse("guest", &json!({"done":2, "total":10, "unit":"files", "rate":2.0}));
        assert_eq!(record.eta(), Some(4));
        let unknown = ProgressRecord::parse("guest", &json!({"done":2, "total":0, "unit":"files", "rate":2.0}));
        assert_eq!(unknown.eta(), None);
        assert!(ProgressRecord::parse("guest", &json!({"rate":null})).rate.is_none());
    }
}
