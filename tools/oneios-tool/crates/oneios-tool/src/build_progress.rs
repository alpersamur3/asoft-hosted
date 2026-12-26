use std::sync::atomic::{AtomicU8, Ordering};
use std::sync::Arc;
use std::time::Instant;

use clap::ValueEnum;
use oneios_common::job::{self, Reading, Sink, Snapshot};
use serde_json::{json, Value};

/// Wire prefix for structured progress records emitted on stderr.
pub const PREFIX: &str = "@@BUILD_PROGRESS ";

/// Parsed `@@BUILD_PROGRESS` record shared by `build_progress`, `build_bars`, and `build_all`.
#[derive(Clone, Debug, Default, PartialEq)]
pub struct Record {
    pub phase: String,
    pub done: Option<u64>,
    pub total: Option<u64>,
    pub unit: Option<String>,
    pub rate: Option<f64>,
    pub eta_secs: Option<u64>,
    pub elapsed_secs: Option<u64>,
}

impl Record {
    pub fn parse(lane: &str, value: &Value) -> Self {
        let full_phase =
            value.get("phase").and_then(Value::as_str).filter(|phase| !phase.is_empty()).unwrap_or("working");
        let phase =
            full_phase.strip_prefix(lane).and_then(|phase| phase.strip_prefix(": ")).unwrap_or(full_phase).to_owned();
        Self {
            phase,
            done: value.get("done").and_then(Value::as_u64),
            total: value.get("total").and_then(Value::as_u64).filter(|total| *total > 0),
            unit: value.get("unit").and_then(Value::as_str).filter(|unit| !unit.is_empty()).map(str::to_owned),
            rate: value.get("rate").and_then(Value::as_f64).filter(|rate| rate.is_finite() && *rate >= 0.0),
            eta_secs: value.get("eta_secs").and_then(Value::as_u64),
            elapsed_secs: value.get("elapsed_secs").and_then(Value::as_u64),
        }
    }

    pub fn eta(&self) -> Option<u64> {
        self.eta_secs.or_else(|| {
            let done = self.done?;
            let total = self.total?;
            let rate = self.rate.filter(|rate| *rate > 0.0)?;
            if done >= total {
                return Some(0);
            }
            let eta = ((total - done) as f64 / rate).ceil();
            eta.is_finite().then_some(eta as u64)
        })
    }
}

pub fn is_bytes(unit: &str) -> bool {
    matches!(unit, "B" | "byte" | "bytes")
}

pub fn human_bytes(mut amount: f64) -> String {
    const UNITS: [&str; 6] = ["B", "KiB", "MiB", "GiB", "TiB", "PiB"];
    let mut unit = 0;
    while amount >= 1024.0 && unit + 1 < UNITS.len() {
        amount /= 1024.0;
        unit += 1;
    }
    if unit == 0 {
        format!("{amount:.0} B")
    } else {
        format!("{amount:.1} {}", UNITS[unit])
    }
}

pub fn format_duration(seconds: u64) -> String {
    if seconds < 60 {
        format!("{seconds}s")
    } else if seconds < 3600 {
        format!("{}m{:02}s", seconds / 60, seconds % 60)
    } else {
        format!("{}h{:02}m{:02}s", seconds / 3600, seconds % 3600 / 60, seconds % 60)
    }
}

#[derive(Clone, Copy, Debug, Eq, PartialEq, ValueEnum)]
pub enum Mode {
    Text,
    Json,
    Bars,
    Off,
}

static MODE: AtomicU8 = AtomicU8::new(0);

/// The display selected by the top-level build command. Child build lanes use
/// this to decide whether their progress records need to remain JSON.
pub fn mode() -> Mode {
    match MODE.load(Ordering::Relaxed) {
        1 => Mode::Json,
        2 => Mode::Off,
        3 => Mode::Bars,
        _ => Mode::Text,
    }
}

pub fn install(mode: Mode) {
    MODE.store(
        match mode {
            Mode::Text => 0,
            Mode::Json => 1,
            Mode::Off => 2,
            Mode::Bars => 3,
        },
        Ordering::Relaxed,
    );
    if !matches!(mode, Mode::Off) {
        let args: Vec<String> = std::env::args().collect();
        let lane = if args.get(2).map(String::as_str) == Some("--progress") {
            args.get(4).cloned()
        } else {
            args.get(2).cloned()
        }
        .unwrap_or_else(|| "build".to_owned());
        job::set_sink(Some(Arc::new(Reporter { mode, started: Instant::now(), lane })));
    }
}

struct Reporter {
    mode: Mode,
    started: Instant,
    lane: String,
}

impl Reporter {
    fn payload(&self, phase: &str, progress: Option<&Snapshot>) -> Value {
        json!({
            "phase": phase,
            "done": progress.map(|p| p.done),
            "total": progress.map(|p| p.total),
            "unit": progress.map(|p| p.unit),
            "rate": progress.and_then(|p| p.rate),
            "eta_secs": progress.and_then(|p| p.eta),
            "elapsed_secs": self.started.elapsed().as_secs(),
        })
    }

    fn json(&self, phase: &str, progress: Option<&Snapshot>) {
        eprintln!("{PREFIX}{}", self.payload(phase, progress));
    }
}

impl Sink for Reporter {
    fn step(&self, step: &str) {
        match self.mode {
            Mode::Text => eprintln!("[{:>4}s] {step}", self.started.elapsed().as_secs()),
            Mode::Json => self.json(step, None),
            Mode::Bars => crate::build_bars::shared().progress(&self.lane, &self.payload(step, None)),
            Mode::Off => {}
        }
    }

    fn progress(&self, p: &Snapshot) {
        match self.mode {
            Mode::Json => self.json(&p.step, Some(p)),
            Mode::Bars => crate::build_bars::shared().progress(&self.lane, &self.payload(&p.step, Some(p))),
            Mode::Off => {}
            Mode::Text => {
                let amount = |n: u64| {
                    if is_bytes(p.unit) {
                        human_bytes(n as f64)
                    } else {
                        format!("{n} {}", p.unit)
                    }
                };
                let total = if p.total > 0 {
                    format!(" / {} ({:.0}%)", amount(p.total), 100.0 * p.done as f64 / p.total as f64)
                } else {
                    String::new()
                };
                let rate = p
                    .rate
                    .map(|rate| {
                        if is_bytes(p.unit) {
                            format!("  {}/s", human_bytes(rate))
                        } else {
                            format!("  {rate:.1} {}/s", p.unit)
                        }
                    })
                    .unwrap_or_default();
                let eta = p.eta.map(|eta| format!("  ETA {}", format_duration(eta))).unwrap_or_default();
                eprintln!(
                    "[{:>4}s] {}  {}{total}{rate}{eta}",
                    self.started.elapsed().as_secs(),
                    p.step,
                    amount(p.done)
                );
            }
        }
    }

    fn row(&self, _: &str, _: &[(&str, Value)]) {}
    fn heat(&self, _: &str, _: &str, _: &str, _: &Reading) {}
}
