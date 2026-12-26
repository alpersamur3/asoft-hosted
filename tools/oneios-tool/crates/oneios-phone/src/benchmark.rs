// SPDX-License-Identifier: MIT
//! Single-device benchmark orchestration and offline summaries. Raw logs are retained locally.
use crate::{
    adb::{Adb, STAGE},
    log, phone, session,
};
use anyhow::{anyhow, bail, Context, Result};
use regex::Regex;
use std::{
    fmt::Write as _,
    fs::{self, DirBuilder, OpenOptions},
    io::{Read as _, Write as _},
    os::unix::fs::{DirBuilderExt, OpenOptionsExt},
    path::{Path, PathBuf},
    time::{Duration, Instant, SystemTime, UNIX_EPOCH},
};

const LIMIT: usize = 16 * 1024 * 1024;

#[derive(clap::Subcommand)]
pub enum Command {
    /// Summarize a saved host log; optionally label non-overlapping monotonic time windows.
    Report {
        log: PathBuf,
        #[arg(value_name = "LABEL START END")]
        windows: Vec<String>,
    },
    /// Run a bounded, prearranged native-120 Hz workload on the S24 Ultra.
    Run {
        out: PathBuf,
        #[arg(value_enum)]
        phase: Phase,
        #[arg(value_name = "PERCENT")]
        coordinates: Vec<f64>,
        /// Boot the already staged guest (idle or lock-wake); restore One UI on exit.
        #[arg(long)]
        boot: bool,
    },
}

#[derive(Clone, Copy, Debug, PartialEq, Eq, clap::ValueEnum)]
pub enum Phase {
    Idle,
    LockWake,
    Safari,
    Apps,
    Audio,
}

impl Phase {
    fn name(self) -> &'static str {
        match self {
            Self::Idle => "idle",
            Self::LockWake => "lock-wake",
            Self::Safari => "safari",
            Self::Apps => "apps",
            Self::Audio => "audio",
        }
    }

    fn check(self, xy: &[f64], boot: bool) -> Result<()> {
        let n = match self {
            Self::Idle | Self::LockWake => 0,
            Self::Safari | Self::Audio => 2,
            Self::Apps => 4,
        };
        if xy.len() != n || !xy.iter().all(|x| (1.0..=99.0).contains(x)) {
            bail!("{} requires {n} coordinates, each in 1..99 percent", self.name());
        }
        if boot && n != 0 {
            bail!("--boot supports idle and lock-wake only; other phases need a prearranged guest screen");
        }
        Ok(())
    }
}

#[derive(Debug)]
struct Window {
    label: String,
    range: Option<(f64, f64)>,
}

fn windows(args: &[String]) -> Result<Vec<Window>> {
    if args.is_empty() {
        return Ok(vec![Window { label: "mixed/unannotated".into(), range: None }]);
    }
    if args.len() % 3 != 0 {
        bail!("expected LABEL START END triplets (monotonic log seconds)");
    }
    let mut result: Vec<Window> = Vec::new();
    for a in args.chunks_exact(3) {
        if a[0].is_empty() || !a[0].bytes().all(|ch| ch.is_ascii_alphanumeric() || matches!(ch, b'-' | b'_')) {
            bail!("window label must use ASCII letters, digits, underscores or hyphens");
        }
        let (start, end): (f64, f64) = (a[1].parse()?, a[2].parse()?);
        if !start.is_finite() || !end.is_finite() || start < 0.0 || start >= end {
            bail!("invalid monotonic window");
        }
        if result.iter().any(|w| w.label == a[0] || w.range.is_some_and(|(s, e)| s < end && e > start)) {
            bail!("window labels must be unique and windows cannot overlap");
        }
        result.push(Window { label: a[0].clone(), range: Some((start, end)) });
    }
    Ok(result)
}

fn stamp(line: &str) -> Option<f64> {
    let raw = line.strip_prefix('[')?.split_once(']')?.0.trim();
    let (s, ms) = raw.split_once('.')?;
    if s.is_empty() || ms.len() != 3 || !s.bytes().chain(ms.bytes()).all(|b| b.is_ascii_digit()) {
        return None;
    }
    raw.parse::<f64>().ok().filter(|s| s.is_finite())
}

#[derive(Default)]
struct Sample {
    completions: u64,
    seconds: f64,
    count: u64,
    p95: f64,
    p99: f64,
    quantiles: u64,
    temps: [(Option<f64>, u64); 3],
}

fn report(raw: &str, ranges: &[Window]) -> Result<String> {
    let kms = Regex::new(
        r"display: [0-9]+ s: KMS [0-9]+ queued, [0-9]+ committed, ([0-9]+) completed, .* over ([0-9]+(?:\.[0-9]+)?) s; by (?:atomic|page flip)(?:;|,|$)",
    )?;
    let legacy = Regex::new(r"display: [0-9]+ s: KMS [0-9]+ frames")?;
    let pacing = Regex::new(r"interval p50/p95/p99 [0-9.]+/([0-9.]+)/([0-9.]+) ms")?;
    let thermal = Regex::new(r"thermal: (?:[0-9]+ s: host CPU|.* \(was .*; by.*\): case )")?;
    let temps = ["case", "battery", "SoC"]
        .map(|sensor| Regex::new(&format!(r"\b{sensor} (-?[0-9]+(?:\.[0-9]+)?) C\b")).expect("constant pattern"));
    let mut output = String::new();
    let mut rows: Vec<Sample> = (0..ranges.len()).map(|_| Sample::default()).collect();
    let (mut last, mut old) = (0.0f64, 0);
    for line in raw.lines() {
        let Some(t) = stamp(line) else { continue };
        if t + 0.5 < last {
            bail!("monotonic times moved backward; provide a single boot log");
        }
        last = last.max(t);
        if let Some(k) = kms.captures(line) {
            let (n, dt): (u64, f64) = (k[1].parse()?, k[2].parse()?);
            if dt == 0.0 || !dt.is_finite() {
                continue;
            }
            for (r, w) in rows.iter_mut().zip(ranges) {
                // Report durations are rounded to tenths; leave 60 ms at this boundary.
                if w.range.is_some_and(|(a, b)| t - dt - 0.06 < a || t > b) {
                    continue;
                }
                r.completions = r.completions.checked_add(n).context("completion count overflow")?;
                r.seconds += dt;
                r.count += 1;
                if let Some(p) = pacing.captures(line) {
                    r.p95 = r.p95.max(p[1].parse()?);
                    r.p99 = r.p99.max(p[2].parse()?);
                    r.quantiles += 1;
                }
            }
        } else if legacy.is_match(line) {
            old += 1;
        }
        if thermal.is_match(line) {
            for (r, w) in rows.iter_mut().zip(ranges) {
                if w.range.is_some_and(|(a, b)| t < a || t >= b) {
                    continue;
                }
                for (sensor, (peak, count)) in temps.iter().zip(&mut r.temps) {
                    if let Some(c) = sensor.captures(line) {
                        let v: f64 = c[1].parse()?;
                        *peak = Some(peak.map_or(v, |p| p.max(v)));
                        *count += 1;
                    }
                }
            }
        }
    }
    for (r, w) in rows.iter().zip(ranges) {
        write!(output, "{}", w.label)?;
        if let Some((a, b)) = w.range {
            write!(output, " ({a:.3} to {b:.3} monotonic s)")?;
        }
        writeln!(output, ":")?;
        if r.count == 0 {
            writeln!(output, "  Confirmed KMS FPS unavailable (no complete atomic/page-flip windows)")?;
        } else {
            writeln!(
                output,
                "  KMS {} confirmed completions / {:.1} reported s ({} windows) = {:.2} FPS",
                r.completions,
                r.seconds,
                r.count,
                r.completions as f64 / r.seconds
            )?;
            if let Some((a, b)) = w.range {
                writeln!(
                    output,
                    "  Report coverage {:.1}%; excludes partial/unreported time",
                    100.0 * r.seconds / (b - a)
                )?;
            }
            if r.quantiles == 0 {
                writeln!(output, "  KMS interval p95/p99 unavailable")?;
            } else {
                writeln!(
                    output,
                    "  Worst window interval p95 {:.1} ms / p99 {:.1} ms ({} windows with percentiles; not pooled)",
                    r.p95, r.p99, r.quantiles
                )?;
            }
        }
        for ((v, count), name) in r.temps.iter().zip(["case", "battery", "SoC"]) {
            if let Some(t) = v {
                writeln!(output, "  {name} peak {t:.1} C ({count} samples)")?;
            } else {
                writeln!(output, "  {name} peak unavailable (no readable samples)")?;
            }
        }
    }
    if old > 0 {
        writeln!(output, "Ignored {old} legacy KMS frame lines without a confirmed completion count.")?;
    }
    if ranges.iter().all(|w| w.range.is_none()) {
        writeln!(output, "No annotated workload windows; this is not sustained-motion FPS.")?;
    }
    Ok(output)
}

fn save(out: &Path, name: &str, data: &str) -> Result<()> {
    OpenOptions::new().mode(0o600).create_new(true).write(true).open(out.join(name))?.write_all(data.as_bytes())?;
    Ok(())
}

fn temperature(raw: &str, limit: u32) -> Result<u32> {
    let sample = raw.trim();
    let t = sample.parse::<u32>().ok().filter(|_| sample.bytes().all(|b| b.is_ascii_digit()));
    t.filter(|t| (150..=limit).contains(t)).ok_or_else(|| {
        anyhow!("invalid or over-{:.0} C case temperature; stop and cool the phone", f64::from(limit) / 10.0)
    })
}

fn read_device(adb: &Adb, cmd: &str, limit: usize) -> Result<String> {
    let mut child = adb.exec_out(&adb.root_cmd(cmd))?;
    let stdout = child.stdout.take().context("reading adb stdout")?;
    let reader = std::thread::spawn(move || -> std::io::Result<Vec<u8>> {
        let mut data = Vec::new();
        stdout.take(limit as u64 + 1).read_to_end(&mut data)?;
        Ok(data)
    });
    let until = Instant::now() + Duration::from_secs(8);
    let status = loop {
        if let Some(status) = child.try_wait()? {
            break status;
        }
        if Instant::now() >= until || log::stopped() {
            let _ = child.kill();
            let _ = child.wait();
            let _ = reader.join();
            bail!("benchmark device read interrupted or timed out after 8 s");
        }
        std::thread::sleep(Duration::from_millis(50));
    };
    let data = reader.join().map_err(|_| anyhow!("benchmark reader failed"))??;
    if !status.success() || data.len() > limit {
        bail!("benchmark device read failed or exceeded its size limit");
    }
    Ok(String::from_utf8_lossy(&data).into_owned())
}

fn guard(adb: &Adb, out: &Path, limit: u32) -> Result<()> {
    if log::stopped() {
        bail!("benchmark interrupted");
    }
    let raw = read_device(adb, "cat /sys/class/power_supply/battery/lrp", 64)?;
    let now = SystemTime::now().duration_since(UNIX_EPOCH)?.as_secs();
    // Write a bounded numeric reading only; never copy arbitrary remote output into this file.
    let reading = raw.trim().parse::<i32>().map_or_else(|_| "unreadable".into(), |v| v.to_string());
    let mut samples = OpenOptions::new().mode(0o600).create(true).append(true).open(out.join("case.tsv"))?;
    writeln!(samples, "{now}\t{reading}")?;
    temperature(&raw, limit)?;
    Ok(())
}

fn snap(adb: &Adb) -> Result<String> {
    let path = log::path_of("xnuhost")?;
    read_device(adb, &format!("head -c {} {path}", LIMIT + 1), LIMIT).context("reading the host log")
}

fn ready(raw: &str) -> bool {
    raw.contains("guest ready: first frame")
        && raw
            .lines()
            .filter_map(|l| l.split_once("KMS atomic modeset ")?.1.split_whitespace().next())
            .filter(|mode| mode.as_bytes().first().is_some_and(u8::is_ascii_digit))
            .next_back()
            == Some("1440x3120@120")
}

fn pace(adb: &Adb, out: &Path, ms: u64) -> Result<()> {
    let mut remain = ms;
    while remain > 0 {
        let next = remain.min(3000);
        if log::sleep_or_stop(Duration::from_millis(next)) {
            bail!("benchmark interrupted");
        }
        remain -= next;
        guard(adb, out, 400)?;
    }
    Ok(())
}

fn take(adb: &Adb, out: &Path, name: &str) -> Result<()> {
    save(out, name, &snap(adb)?)
}

fn window_for_phase(phase: Phase, before: &str, after: &str) -> Result<Window> {
    if !after.starts_with(before) {
        bail!("host log restarted or changed during the workload");
    }
    let a = before.lines().filter_map(stamp).reduce(f64::max).context("start log has no timestamp")? + 12.0;
    let b = after.lines().filter_map(stamp).reduce(f64::max).context("end log has no timestamp")? - 12.0;
    if a >= b {
        bail!("not enough new telemetry for {}", phase.name());
    }
    Ok(Window { label: phase.name().into(), range: Some((a, b)) })
}

fn workload(adb: &Adb, out: &Path, phase: Phase, xy: &[f64], before: &str) -> Result<()> {
    let wait = |ms| pace(adb, out, ms);
    let gesture = |g| {
        guard(adb, out, 400)?;
        session::inject(adb, &g)
    };
    let power = || {
        guard(adb, out, 400)?;
        session::inject_power(adb)
    };
    let tap = |i| gesture(session::Gesture::Tap { x: xy[i], y: xy[i + 1] });
    let swipe = |y1, y2, ms| gesture(session::Gesture::Swipe { x1: 50.0, y1, x2: 50.0, y2, steps: 12, ms });
    let home = || swipe(99.5, 60.0, 200);
    match phase {
        Phase::Idle => wait(60_000)?,
        Phase::LockWake => {
            for _ in 0..8 {
                power()?;
                wait(2000)?;
                power()?;
                wait(1000)?;
                home()?;
                wait(3000)?;
            }
        }
        Phase::Safari => {
            tap(0)?;
            wait(2000)?;
            for _ in 0..15 {
                swipe(76.0, 22.0, 350)?;
                wait(1000)?;
                swipe(22.0, 76.0, 350)?;
                wait(1000)?;
            }
        }
        Phase::Apps => {
            for _ in 0..9 {
                for i in [0, 2] {
                    tap(i)?;
                    wait(1500)?;
                    home()?;
                    wait(1000)?;
                }
            }
        }
        Phase::Audio => {
            tap(0)?;
            wait(6000)?;
            take(adb, out, "audio-foreground.log")?;
            home()?;
            wait(10_000)?;
            take(adb, out, "audio-home.log")?;
            power()?;
            wait(30_000)?;
            take(adb, out, "audio-lock.log")?;
            power()?;
            wait(1000)?;
            home()?;
            wait(2000)?;
            take(adb, out, "audio-wake.log")?;
        }
    }
    guard(adb, out, 400)?;
    let after = snap(adb)?;
    save(out, "xnuhost.log", &after)?;
    let w = window_for_phase(phase, before, &after)?;
    let (a, b) = w.range.unwrap();
    save(out, "workloads.tsv", &format!("{}\t{a:.3}\t{b:.3}\n", phase.name()))?;
    let summary = report(&after, &[w])?;
    save(out, "report.txt", &summary)?;
    print!("{summary}");
    if phase == Phase::LockWake {
        let mut off = false;
        let mut events = String::new();
        let mut count = 0;
        for line in after[before.len()..].lines() {
            if line.contains("brightness: iOS's display off ") {
                off = true;
                if let Some(t) = stamp(line) {
                    writeln!(events, "{t:.3}\toff")?;
                }
            } else if off && line.contains("brightness: iOS's display on ") {
                count += 1;
                if let Some(t) = stamp(line) {
                    writeln!(events, "{t:.3}\ton")?;
                }
                off = false;
            }
        }
        save(out, "panel-events.tsv", &events)?;
        println!("Guest confirmed {count} complete display-off/on cycles.");
    }
    println!("Raw logs stay local. Verify actual workload and audible output before claiming a pass.");
    Ok(())
}

fn return_mark(adb: &Adb) -> Result<u64> {
    adb.root_ok(&format!("stat -c %s {STAGE}/return.log 2>/dev/null || echo 0\n"), "marking the return log")?
        .trim()
        .parse()
        .context("invalid return-log size")
}

fn restore(adb: &Adb, before: u64) -> Result<Option<String>> {
    match phone::return_to_one_ui(adb, "OneiOS automatic benchmark ended", 180)? {
        phone::Returned::Restored(_, line) => return Ok(Some(line)),
        phone::Returned::Nothing => {}
    }
    // A thermal or interrupt abort can arrive after the switch was armed but before xnuhost
    // exists. In that state the same request file is consumed by the already armed watcher.
    let state = adb.root_ok(&format!("cat {STAGE}/control/state 2>/dev/null || true\n"), "reading switch state")?;
    let in_progress = matches!(state.trim(), "starting" | "running" | "returning");
    if matches!(state.trim(), "starting" | "running") {
        adb.root_ok(
            &format!("echo OneiOS-benchmark-ended > {STAGE}/session/return.request\n"),
            "requesting the active switch to return",
        )?;
    }
    let deadline = Instant::now() + Duration::from_secs(if in_progress { 180 } else { 0 });
    loop {
        let tail = adb.root(&format!("tail -c +{} {STAGE}/return.log 2>/dev/null\n", before.saturating_add(1)))?;
        if let Some(line) = tail.out.lines().filter(|l| l.contains("One UI restored")).next_back() {
            return Ok(Some(line.to_owned()));
        }
        if Instant::now() >= deadline {
            return Ok(None);
        }
        std::thread::sleep(Duration::from_secs(2));
    }
}

fn run(serial: Option<&str>, out: &Path, phase: Phase, xy: &[f64], boot: bool) -> Result<()> {
    phase.check(xy, boot)?;
    if boot && serial.is_none() && std::env::var("ANDROID_SERIAL").ok().is_none_or(|s| s.is_empty()) {
        bail!("name the phone explicitly with --serial or ANDROID_SERIAL before --boot");
    }
    let adb = Adb::connect(serial)?;
    adb.need_root()?;
    let model = adb.shell("getprop ro.product.model")?;
    if !model.ok() || !model.out.trim().starts_with("SM-S928") {
        bail!("benchmark runner supports only Samsung Galaxy S24 Ultra");
    }
    if boot == adb.session_open()? {
        bail!(if boot { "another guest is already running" } else { "start the prepared guest first, or use --boot" });
    }
    DirBuilder::new().mode(0o700).create(out).context("create a new private benchmark output directory")?;
    log::catch_stop();
    guard(&adb, out, 380)?;
    let return_from = if boot { Some(return_mark(&adb)?) } else { None };
    let result = (|| -> Result<()> {
        let raw = if boot {
            phone::switch(&adb, None)?;
            let deadline = Instant::now() + Duration::from_secs(130);
            loop {
                pace(&adb, out, 2000)?;
                if adb.session_open()? {
                    if let Ok(s) = snap(&adb) {
                        if ready(&s) {
                            break s;
                        }
                    }
                }
                if Instant::now() >= deadline {
                    bail!("guest did not reach ready native 1440x3120@120");
                }
            }
        } else {
            snap(&adb)?
        };
        if !ready(&raw) {
            bail!("guest is not ready in the expected native 1440x3120@120 mode");
        }
        save(out, "start.log", &raw)?;
        workload(&adb, out, phase, xy, &raw)
    })();
    if result.is_err() && !out.join("xnuhost.log").exists() {
        let _ = take(&adb, out, "xnuhost.log");
    }
    if let Some(before) = return_from {
        let restored = restore(&adb, before);
        match restored {
            Ok(Some(line)) => {
                save(out, "return.txt", &line)?;
                println!("{line}");
            }
            Ok(None) => {
                save(out, "return.txt", "No open guest; this command did not verify a restore event.\n")?;
                if result.is_ok() {
                    bail!("benchmark ended without verification of One UI restore");
                }
            }
            Err(e) => {
                save(out, "return.txt", "One UI restore not verified. Use the hardware return chord if needed.\n")?;
                if let Err(workload) = result {
                    bail!("{workload:#}; One UI restore not verified: {e:#}");
                }
                return Err(e).context("One UI restore not verified");
            }
        }
    } else if result.is_err() {
        eprintln!("Workload stopped. The pre-existing guest was not started by this command; use phone return or the hardware return chord.");
    }
    result
}

pub fn execute(serial: Option<&str>, cmd: Command) -> Result<()> {
    match cmd {
        Command::Report { log, windows: args } => {
            let raw = fs::read(&log).context("reading the saved host log")?;
            print!("{}", report(&String::from_utf8_lossy(&raw), &windows(&args)?)?);
            Ok(())
        }
        Command::Run { out, phase, coordinates, boot } => run(serial, &out, phase, &coordinates, boot),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn row(t: f64, count: u32, seconds: f64, path: &str, pacing: &str) -> String {
        format!("[{t:8.3}] xnuhost I display: 10 s: KMS 2100 queued, 2000 committed, {count} completed, 0 replaced before completion, 0 stale, 0 unexpected events, 0 copies waited for a buffer, 0 late (> 25 ms), 0 flipped later over {seconds:.1} s; by {path}{pacing}\n")
    }

    #[test]
    fn report_filters_partial_and_legacy_intervals() {
        let log = row(
            100.0,
            1400,
            10.2,
            "atomic",
            "; flip p50/p95/max 1.0/2.0/3.0 ms (40 events), interval p50/p95/p99 8.0/12.0/16.0 ms",
        ) + "[ 108.000] xnuhost I display: 10 s: KMS 999 frames (99.9/s)\n"
            + "[ 109.000] xnuhost I thermal: 30 s: host CPU 80%, battery 38.9 C; case 43.0 C, SoC 92.0 C (cpu-0)\n"
            + &row(111.6, 600, 11.6, "page flip", "; interval p50/p95/p99 8.0/22.0/29.0 ms")
            + "[ 117.000] xnuhost I thermal: heavy (was light; by case): case 46.0 C, SoC ?, battery 40.0 C\n"
            + &row(122.0, 1100, 10.4, "atomic", "")
            + &row(135.7, 1234, 13.7, "DIRTYFB", "");
        let windows = windows(&["motion", "89", "103", "static", "103", "128"].map(String::from)).unwrap();
        let annotated = report(&log, &windows).unwrap();
        for expected in [
            "1400 confirmed completions / 10.2 reported s (1 windows) = 137.25 FPS",
            "1100 confirmed completions / 10.4 reported s (1 windows) = 105.77 FPS",
            "p95 12.0 ms / p99 16.0 ms",
            "case peak 46.0 C (2 samples)",
            "battery peak 40.0 C (2 samples)",
            "SoC peak 92.0 C (1 samples)",
            "Ignored 1 legacy",
        ] {
            assert!(annotated.contains(expected), "{expected}\n{annotated}");
        }
        let mixed = report(&log, &[Window { label: "mixed".into(), range: None }]).unwrap();
        assert!(mixed.contains("3100 confirmed completions / 32.2 reported s (3 windows) = 96.27 FPS"));
        assert!(mixed.contains("not sustained-motion FPS"));
    }

    #[test]
    fn workload_is_bounded_and_preserves_the_log_prefix() {
        assert!(Phase::Safari.check(&[99.0, 1.0], false).is_ok());
        assert!(Phase::Safari.check(&[99.0, 1.0], true).is_err());
        assert!(Phase::Safari.check(&[f64::NAN, 1.0], false).is_err());
        assert!(temperature("400\r\n", 400).is_ok());
        assert!(temperature("401", 400).is_err());
        assert!(temperature("400.0", 400).is_err());
        assert!(temperature("381", 380).is_err());
        assert!(windows(&["a", "0", "10", "b", "2", "4"].map(String::from)).is_err());
        let before = "[ 100.000] I ready\n";
        let after = "[ 100.000] I ready\n[ 140.000] I next\n";
        assert_eq!(window_for_phase(Phase::Idle, before, after).unwrap().range, Some((112.0, 128.0)));
        assert!(window_for_phase(Phase::Idle, before, "[ 140.000] I newer\n").is_err());
    }
}
