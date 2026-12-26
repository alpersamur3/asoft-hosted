//! `oneios-tool log bundle`: one request that collects a stage's logs, redacts them, and packs one zip — what the
//! OneOS app's `log-bundle` request and the CLI's `log bundle` both run, so a bug report for a public issue is one
//! cheap, safe step instead of dozens of root-shell round-trips app-side.
//!
//! The bundle holds one file per log under its usual name (`xnuhost-session.log`, `xnuhost-<epoch>.log`,
//! `switch.log`, `return.outcome`, ...), `report.md` when the user gave a report, `redaction-manifest.txt` (the
//! redaction counts, never values) and `summary.txt` (the per-log byte counts and the session log's `log summary`
//! health, computed from the redacted text). The zip is a minimal one: deflate members (`flate2`), UTF-8 names, no
//! comments — enough for the app and GitHub to open, written without a zip crate.
//!
//! The identifiers become the stable placeholders of [`crate::redact`] (one engine over the whole bundle), and the
//! engine's `--check` rescan runs over every redacted text before it is packed: a survivor fails the bundle. The
//! redaction is pattern- and context-based, not a cryptographic guarantee.

use crate::redact::{fmt_counts, Engine};
use anyhow::{anyhow, bail, Result};
use flate2::write::DeflateEncoder;
use flate2::Compression;
use oneios_common::logs::rel_path_of;
use sha2::{Digest, Sha256};
use std::io::Write;
use std::path::PathBuf;
use std::time::{SystemTime, UNIX_EPOCH};

/// The raw-bytes cap of a bundle without "max_bytes".
pub const DEFAULT_MAX_BYTES: u64 = 64 << 20;
/// The report draft is cut here (`report.md`).
const REPORT_MAX: usize = 32 << 10;
/// The raw bytes of one base64 chunk of the streamed zip (its base64 stays under 64 KiB).
/// One log of the bundle: its name in the zip and its path (absolute, or below the stage).
#[derive(Clone, Debug, PartialEq)]
pub struct Input {
    pub name: String,
    pub path: PathBuf,
}

/// What a bundle holds and what it did.
#[derive(Debug, Default)]
pub struct Bundle {
    /// `(member name, raw bytes)` per log, in the zip's order.
    pub files: Vec<(String, u64)>,
    /// Logs that were asked for and are not there.
    pub missing: Vec<String>,
    /// The logs' bytes together, before redaction and packing.
    pub raw_bytes: u64,
    /// The zip's size.
    pub zip_bytes: u64,
    /// The zip's SHA-256, lower-case hex.
    pub sha256: String,
    /// The redaction counts over the whole bundle (empty when redact is off).
    pub redactions: crate::redact::Counts,
    /// The session log's `log summary` health text, when it could be computed.
    pub summary: Option<String>,
    /// Structured FPS/temperature/battery/faults telemetry extracted from `xnuhost-session.log`.
    pub telemetry: Option<serde_json::Value>,
    /// Whether the engine's check found a survivor (the bundle then fails; this is None on success).
    pub survivors: Vec<String>,
}

// ---------------------------------------------------------------- the zip writer

/// A minimal zip writer: one pass, deflate members, UTF-8 names, no comments or extra fields. Enough for the app
/// and GitHub; the tests round-trip it.
struct Zip<W: Write> {
    out: W,
    /// `(name, crc, packed, plain, dos time, dos date, offset)` per member, for the central directory.
    entries: Vec<(String, u32, u32, u32, u16, u16, u32)>,
    written: u64,
}

impl<W: Write> Zip<W> {
    fn new(out: W) -> Zip<W> {
        Zip { out, entries: Vec::new(), written: 0 }
    }

    fn add(&mut self, name: &str, data: &[u8], mtime: Option<SystemTime>) -> std::io::Result<()> {
        let crc = {
            let mut crc = flate2::Crc::new();
            crc.update(data);
            crc.sum()
        };
        let mut encoder = DeflateEncoder::new(Vec::new(), Compression::new(6));
        encoder.write_all(data)?;
        let packed = encoder.finish()?;
        let (date, time) = dos_time(mtime);
        let offset = self.written as u32;
        let (before, written) = (data.len(), packed.len());
        let head = local_header(name, crc, before, written, date, time);
        self.out.write_all(&head)?;
        self.out.write_all(&packed)?;
        self.written += (head.len() + written) as u64;
        self.entries.push((name.to_owned(), crc, written as u32, before as u32, time, date, offset));
        Ok(())
    }

    /// The central directory and the end record, into the writer this zip was made with.
    fn finish(mut self) -> std::io::Result<W> {
        let dir_at = self.written as u32;
        let mut dir = Vec::new();
        for (name, crc, packed, plain, time, date, offset) in &self.entries {
            dir.extend_from_slice(&0x0201_4b50u32.to_le_bytes());
            dir.extend_from_slice(&((3u16 << 8) | 20).to_le_bytes()); // made by unix, zip 2.0
            dir.extend_from_slice(&20u16.to_le_bytes());
            dir.extend_from_slice(&0x0800u16.to_le_bytes()); // UTF-8 names
            dir.extend_from_slice(&8u16.to_le_bytes()); // deflate
            dir.extend_from_slice(&time.to_le_bytes());
            dir.extend_from_slice(&date.to_le_bytes());
            dir.extend_from_slice(&crc.to_le_bytes());
            dir.extend_from_slice(&packed.to_le_bytes());
            dir.extend_from_slice(&plain.to_le_bytes());
            dir.extend_from_slice(&(name.len() as u16).to_le_bytes());
            dir.extend_from_slice(&[0; 8]); // extra, comment, disk, inner attrs
            dir.extend_from_slice(&(0o100_644u32 << 16).to_le_bytes()); // a unix rw-r--r-- regular file
            dir.extend_from_slice(&offset.to_le_bytes());
            dir.extend_from_slice(name.as_bytes());
        }
        let count = self.entries.len() as u16;
        self.out.write_all(&dir)?;
        let mut end = Vec::new();
        end.extend_from_slice(&0x0605_4b50u32.to_le_bytes());
        end.extend_from_slice(&[0; 4]); // disk numbers
        end.extend_from_slice(&count.to_le_bytes());
        end.extend_from_slice(&count.to_le_bytes());
        end.extend_from_slice(&(dir.len() as u32).to_le_bytes());
        end.extend_from_slice(&dir_at.to_le_bytes());
        end.extend_from_slice(&0u16.to_le_bytes()); // no comment
        self.out.write_all(&end)?;
        self.out.flush()?;
        Ok(self.out)
    }
}

fn local_header(name: &str, crc: u32, plain: usize, packed: usize, date: u16, time: u16) -> Vec<u8> {
    let mut head = Vec::with_capacity(30 + name.len());
    head.extend_from_slice(&0x0403_4b50u32.to_le_bytes());
    head.extend_from_slice(&20u16.to_le_bytes());
    head.extend_from_slice(&0x0800u16.to_le_bytes()); // UTF-8 names
    head.extend_from_slice(&8u16.to_le_bytes()); // deflate
    head.extend_from_slice(&time.to_le_bytes());
    head.extend_from_slice(&date.to_le_bytes());
    head.extend_from_slice(&crc.to_le_bytes());
    head.extend_from_slice(&(packed as u32).to_le_bytes());
    head.extend_from_slice(&(plain as u32).to_le_bytes());
    head.extend_from_slice(&(name.len() as u16).to_le_bytes());
    head.extend_from_slice(&0u16.to_le_bytes()); // no extra field
    head.extend_from_slice(name.as_bytes());
    head
}

/// The member's change time as the zip's DOS date and time (UTC; the zip has no zone).
fn dos_time(mtime: Option<SystemTime>) -> (u16, u16) {
    let secs = mtime.and_then(|t| t.duration_since(UNIX_EPOCH).ok()).map_or(0, |d| d.as_secs()) as i64;
    let (days, rest) = (secs.div_euclid(86_400), secs.rem_euclid(86_400));
    let time = ((rest / 3600) << 11) as u16 | (((rest % 3600) / 60) << 5) as u16 | ((rest % 60) / 2) as u16;
    // The days since 1970-01-01 as a civil date (Howard Hinnant's civil_from_days).
    let z = days + 719_468;
    let era = z.div_euclid(146_097);
    let doe = z.rem_euclid(146_097);
    let yoe = (doe - doe / 1460 + doe / 36_524 - doe / 146_096) / 365;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let day = (doy - (153 * mp + 2) / 5 + 1) as u16;
    let month = if mp < 10 { mp + 3 } else { mp - 9 };
    let year = yoe + era * 400 + i64::from(month <= 2);
    let date = (year.saturating_sub(1980).clamp(0, 127) as u16) << 9 | ((month as u16) << 5) | day;
    (date, time)
}

// ---------------------------------------------------------------- the stage's logs

/// The file name a log id keeps in the bundle: the session log is `xnuhost-session.log`, everything else its
/// own file name below the stage (`switch.log`, `return.outcome`, `xnuhost-<epoch>.log`, `watchdog_feeder.log`,
/// `ioslog.log`, `update-<stamp>.log`).
pub fn file_name_of(id: &str) -> String {
    match id {
        "session" | "xnuhost" => "xnuhost-session.log".to_owned(),
        other => {
            let rel = rel_path_of(other).unwrap_or_else(|_| other.to_owned());
            rel.rsplit('/').next().unwrap_or(&rel).to_owned()
        }
    }
}

/// The ids a bundle without "include" asks for: the session's log, the five newest earlier sessions'
/// `logs/xnuhost-<epoch>.log`, the update logs (`logs/update-*.log`) when there are any, and the small ones —
/// iOS's live log, the switch, the return, the display helper, the watchdog feeder, the USB watcher. Missing
/// ones are named in the bundle, not an error.
fn default_ids(stage: &str) -> Vec<String> {
    let mut ids = vec!["xnuhost".to_owned()];
    let mut earlier: Vec<(u64, String)> = std::fs::read_dir(format!("{stage}/logs"))
        .into_iter()
        .flatten()
        .flatten()
        .filter_map(|e| {
            let name = e.file_name().into_string().ok()?;
            let epoch = name.strip_prefix("xnuhost-")?.strip_suffix(".log")?;
            Some((epoch.parse::<u64>().ok()?, name))
        })
        .collect();
    earlier.sort();
    ids.extend(earlier.iter().rev().take(5).map(|(_, name)| format!("logs/{name}")));
    let mut updates: Vec<String> = std::fs::read_dir(format!("{stage}/logs"))
        .into_iter()
        .flatten()
        .flatten()
        .filter_map(|e| e.file_name().into_string().ok())
        .filter(|n| n.starts_with("update-") && n.ends_with(".log"))
        .map(|n| format!("logs/{n}"))
        .collect();
    updates.sort();
    ids.extend(updates);
    ids.extend(["ioslog", "switch", "return", "display", "watchdog", "usb"].map(str::to_owned));
    ids
}

/// The bundle's inputs: the requested log ids (or the default set) that are there, each with its bundle name.
/// Returns them and the ids that are not there. A log id is one of `rel_path_of`'s (`xnuhost`, `ioslog`,
/// `switch`, `return`, `display`, `watchdog` or `feeder`, `usb`, `logs/xnuhost-<epoch>.log`), `session` for the
/// session's log, or an update log `logs/update-<stamp>.log`.
pub fn stage_inputs(stage: &str, include: &[String]) -> Result<(Vec<Input>, Vec<String>)> {
    let wanted = if include.is_empty() { default_ids(stage) } else { include.to_vec() };
    let mut inputs: Vec<Input> = Vec::new();
    let mut missing = Vec::new();
    for id in &wanted {
        let lookup = if id == "session" { "xnuhost" } else { id.as_str() };
        let rel = if lookup.starts_with("logs/update-")
            && lookup.ends_with(".log")
            && !lookup["logs/update-".len()..lookup.len() - 4].contains(['/', '\0'])
        {
            lookup.to_owned()
        } else {
            rel_path_of(lookup).map_err(|e| anyhow!("log bundle: {e:#}"))?
        };
        let path = PathBuf::from(format!("{stage}/{rel}"));
        if !path.is_file() {
            missing.push(id.clone());
            continue;
        }
        if inputs.iter().any(|i| i.path == path) {
            continue;
        }
        let name = file_name_of(id);
        if inputs.iter().any(|i| i.name == name) {
            bail!("log bundle: two logs are called {name} (\"{id}\"): include them one at a time");
        }
        inputs.push(Input { name, path });
    }
    Ok((inputs, missing))
}

/// The logs' raw bytes together, or the reason a bundle over the cap is refused (never truncated silently).
pub fn checked_total(inputs: &[Input], max_bytes: u64) -> Result<u64, String> {
    let mut total = 0u64;
    for input in inputs {
        let size = std::fs::metadata(&input.path).map_err(|e| format!("{}: {e}", input.path.display()))?.len();
        total += size;
        if total > max_bytes {
            return Err(format!(
                "the logs are over the cap already at {}: {} bytes together, \"max_bytes\" is {max_bytes}",
                input.name, total
            ));
        }
    }
    Ok(total)
}

// ---------------------------------------------------------------- the bundle

/// The bundle's options.
#[derive(Debug, Clone)]
pub struct Options<'a> {
    /// The user's report draft, packed as `report.md` (cut at 32 KiB).
    pub report: Option<&'a str>,
    /// Redact every log (the default); off, the bundle is for the owner's own machine only.
    pub redact: bool,
    /// The raw-bytes cap ([`checked_total`] refuses above it before the work).
    pub max_bytes: u64,
}

/// Collect, redact, check and pack: the zip goes to `out`, what it holds comes back. The engine's `--check` rescan
/// runs over every redacted log before it is packed; a survivor fails the bundle.
pub fn build(inputs: &[Input], o: &Options, out: &mut dyn Write) -> Result<Bundle> {
    let mut engine = Engine::new();
    let mut redacted: Vec<(String, u64, Vec<u8>)> = Vec::new();
    let mut manifest = String::from("# redaction manifest: counts only, never values\n");
    let mut bundle = Bundle { missing: Vec::new(), ..Default::default() };
    let mut summary_source: Option<(String, String)> = None;
    for input in inputs {
        let bytes = std::fs::read(&input.path).map_err(|e| anyhow!("{}: {e}", input.path.display()))?;
        let plain = bytes.len() as u64;
        bundle.raw_bytes += plain;
        let binary = bytes[..bytes.len().min(8192)].contains(&0);
        let keep = binary || !o.redact;
        let data = if keep {
            manifest.push_str(&format!(
                "{}: kept as is ({})\n",
                input.name,
                if binary { "binary (NUL in the first 8 KiB)" } else { "redact off" }
            ));
            bytes
        } else {
            let (text, counts, lines) = engine.redact(&String::from_utf8_lossy(&bytes));
            let line = if counts.is_empty() {
                format!("{}: no identifier found\n", input.name)
            } else {
                format!("{}: {} ({} line(s))\n", input.name, fmt_counts(&counts), lines)
            };
            manifest.push_str(&line);
            if input.name == "xnuhost-session.log" {
                summary_source = Some((input.path.display().to_string(), text.clone()));
            }
            for (line, kind) in engine.scan(&text) {
                bundle.survivors.push(format!("{}:{line}: {kind}", input.name));
            }
            text.into_bytes()
        };
        bundle.files.push((input.name.clone(), plain));
        redacted.push((input.name.clone(), plain, data));
    }
    manifest.push_str(&format!("total: {}\n", fmt_counts(engine.totals())));
    bundle.redactions = engine.totals().clone();
    if !bundle.survivors.is_empty() {
        bail!("{} identifier(s) survived the redaction (file:line on stderr): attach nothing", bundle.survivors.len());
    }
    bundle.summary = summary_text(&summary_source);
    let mut telem_summary = String::new();
    if let Some((path, text)) = &summary_source {
        let mut t = crate::telemetry::extract(text);
        if let Some(stage_dir) = std::path::Path::new(path).parent().and_then(|p| p.parent()) {
            t.config = crate::telemetry::redacted_config_lines(&stage_dir.display().to_string(), &mut engine);
        }
        telem_summary = t.summary_block();
        bundle.telemetry = Some(t.to_json());
    }

    // report.md: the user's draft, cut at 32 KiB on a character boundary.
    let mut report = Vec::new();
    if let Some(text) = o.report {
        let cut = text.char_indices().nth(REPORT_MAX).map_or(text.len(), |(at, _)| at);
        report.extend_from_slice(&text.as_bytes()[..cut]);
        if cut < text.len() {
            report.extend_from_slice(b"\n\n[the report was cut at 32 KiB]\n");
        }
    }

    // The zip: the logs, the report, the manifest and the summary.
    let mtime = Some(SystemTime::now());
    let mut zip = Zip::new(Vec::new());
    for ((name, _, data), input) in redacted.iter().zip(inputs) {
        let mtime = std::fs::metadata(&input.path).and_then(|m| m.modified()).ok().or(mtime);
        zip.add(name, data, mtime).map_err(|e| anyhow!("{}: {e}", name))?;
    }
    if !report.is_empty() {
        zip.add("report.md", &report, mtime).map_err(|e| anyhow!("report.md: {e}"))?;
    }
    zip.add("redaction-manifest.txt", manifest.as_bytes(), mtime).map_err(|e| anyhow!("manifest: {e}"))?;
    let mut sum_text = summary_txt(&bundle);
    if !telem_summary.is_empty() {
        sum_text.push_str("\n== worked / failed / config ==\n");
        sum_text.push_str(&telem_summary);
    }
    zip.add("summary.txt", sum_text.as_bytes(), mtime).map_err(|e| anyhow!("summary: {e}"))?;
    let bytes = zip.finish().map_err(|e| anyhow!("the zip could not be written: {e}"))?;
    let mut hash = Sha256::new();
    hash.update(&bytes);
    bundle.sha256 = hex(&hash.finalize());
    out.write_all(&bytes).map_err(|e| anyhow!("writing the bundle: {e}"))?;
    bundle.zip_bytes = bytes.len() as u64;
    Ok(bundle)
}

/// The `log summary` health of the session's log, computed from its redacted text (written to a temp file for the
/// parser). None, with a note in `summary.txt`, when the log could not be parsed.
fn summary_text(source: &Option<(String, String)>) -> Option<String> {
    let (_path, text) = source.as_ref()?;
    let tmp =
        oneios_common::job::temp(std::env::temp_dir().join(format!("oneios-log-bundle-{}.log", std::process::id())));
    std::fs::write(tmp.path(), text).ok()?;
    crate::parse::load(tmp.path()).ok().map(|log| crate::summary::report(&log, Default::default(), false))
}

/// `summary.txt`: the bundle's own contents and counts (the app shows it before opening the logs).
fn summary_txt(bundle: &Bundle) -> String {
    let mut text = String::new();
    text.push_str("OneiOS log bundle\n");
    for (name, bytes) in &bundle.files {
        text.push_str(&format!("{name}: {bytes} bytes\n"));
    }
    for id in &bundle.missing {
        text.push_str(&format!("{id}: not there\n"));
    }
    text.push_str(&format!("logs: {} bytes raw\n", bundle.raw_bytes));
    text.push_str(&format!(
        "redaction: {}\n",
        if bundle.redactions.is_empty() { "off (the bundle is for the owner's own machine only)" } else { "on" }
    ));
    if !bundle.redactions.is_empty() {
        text.push_str(&format!("redactions: {}\n", fmt_counts(&bundle.redactions)));
    }
    if let Some(summary) = &bundle.summary {
        text.push_str("\n--- the session log's summary (oneios-tool log summary) ---\n");
        text.push_str(summary);
    }
    text
}

fn hex(bytes: &[u8]) -> String {
    bytes.iter().map(|b| format!("{b:02x}")).collect()
}

// ---------------------------------------------------------------- the CLI

/// The command's options as the CLI takes them (`oneios-tool log bundle`).
#[derive(clap::Args, Debug)]
pub struct Args {
    /// The stage whose logs are bundled (on the phone: the usual stage; a pulled copy works too)
    #[arg(long, value_name = "DIR", default_value = "/data/local/tmp/oneios")]
    pub stage: PathBuf,
    /// Only these log ids (`phone log --list`'s names; default: the session's log, the five newest earlier
    /// sessions', the update logs, ioslog, switch, return, display, the feeder, usb)
    #[arg(long, value_name = "ID")]
    pub include: Vec<String>,
    /// A report draft (a file) packed as report.md
    #[arg(long, value_name = "FILE")]
    pub report: Option<PathBuf>,
    /// Keep the identifiers as they are: the bundle is for the owner's own machine only
    #[arg(long = "no-redact")]
    pub no_redact: bool,
    /// Refuse when the logs are more than this many bytes together
    #[arg(long, value_name = "BYTES", default_value_t = DEFAULT_MAX_BYTES)]
    pub max_bytes: u64,
    /// The zip to write (default ./oneios-logs-<stamp>.zip)
    #[arg(long, value_name = "FILE")]
    pub out: Option<PathBuf>,
}

/// `log bundle`: the zip at `--out`, its contents on stdout. The exit status is the caller's to map.
pub fn cli(a: &Args) -> Result<String> {
    let report = match &a.report {
        Some(path) => {
            let bytes = std::fs::read(path).map_err(|e| anyhow!("{}: {e}", path.display()))?;
            Some(String::from_utf8_lossy(&bytes).into_owned())
        }
        None => None,
    };
    let (inputs, _) = stage_inputs(&a.stage.to_string_lossy(), &a.include)?;
    if inputs.is_empty() {
        bail!(
            "log bundle: no log of {} is there (oneios-tool phone log --list names them, log-list over serve)",
            a.stage.display()
        );
    }
    checked_total(&inputs, a.max_bytes).map_err(|why| anyhow!("log bundle: {why}"))?;
    let out = match &a.out {
        Some(out) => out.clone(),
        None => PathBuf::from(format!("oneios-logs-{}.zip", stamp())),
    };
    let options = Options { report: report.as_deref(), redact: !a.no_redact, max_bytes: a.max_bytes };
    let file = std::fs::File::create(&out).map_err(|e| anyhow!("{}: {e}", out.display()))?;
    let bundle = build(&inputs, &options, &mut std::io::BufWriter::new(file))?;
    let mut text = format!(
        "{}: {} log(s), {} raw, {} in the zip, SHA-256 {}{}\n",
        out.display(),
        bundle.files.len(),
        bundle.raw_bytes,
        bundle.zip_bytes,
        bundle.sha256,
        if bundle.missing.is_empty() { String::new() } else { format!(" (not there: {})", bundle.missing.join(", ")) }
    );
    for (name, bytes) in &bundle.files {
        text.push_str(&format!("{name}: {bytes} bytes\n"));
    }
    if !bundle.redactions.is_empty() {
        text.push_str(&format!("redactions: {}\n", fmt_counts(&bundle.redactions)));
    }
    Ok(text)
}

/// A file name's stamp: the UTC time as YYYYMMDD-HHMMSS.
fn stamp() -> String {
    let secs = SystemTime::now().duration_since(UNIX_EPOCH).map(|d| d.as_secs()).unwrap_or(0);
    let (date, time) = dos_time(Some(UNIX_EPOCH + std::time::Duration::from_secs(secs)));
    format!(
        "{:04}{:02}{:02}-{:02}{:02}{:02}",
        date >> 9,
        (date >> 5) & 0xf,
        date & 0x1f,
        time >> 11,
        (time >> 5) & 0x3f,
        (time & 0x1f) * 2
    )
}

// ---------------------------------------------------------------- the tests

#[cfg(test)]
mod tests {
    use super::*;

    /// A stand-in stage with planted identifiers; the tests' bundle around it.
    struct Stage {
        root: PathBuf,
    }

    impl Stage {
        fn new(name: &str) -> Stage {
            let root = std::env::temp_dir().join(format!("oneios-bundle-test-{name}-{}", std::process::id()));
            let _ = std::fs::remove_dir_all(&root);
            std::fs::create_dir_all(root.join("stage/session")).unwrap();
            std::fs::create_dir_all(root.join("stage/logs")).unwrap();
            std::fs::write(
                root.join("stage/session/xnuhost.log"),
                b"[    1.000] versions: runtime v0.1.19\n[    2.000] identity: serial=F2LX9K7QWGTH\n[    3.000] baseband: IMEI 490154203237518\n[    4.000] net: dns 8.8.8.8 lan 192.168.1.10\n",
            )
            .unwrap();
            std::fs::write(root.join("stage/switch.log"), b"=== switch ===\nSerialNumber: F2LX9K7QWGTH\n").unwrap();
            std::fs::write(root.join("stage/logs/xnuhost-1794000000.log"), b"an earlier session\n").unwrap();
            std::fs::write(root.join("stage/logs/xnuhost-1794100000.log"), b"a later earlier session\n").unwrap();
            std::fs::write(root.join("stage/logs/update-2026-12-08.log"), b"the update ran\n").unwrap();
            Stage { root }
        }

        fn stage(&self) -> String {
            self.root.join("stage").to_string_lossy().into_owned()
        }

        fn input(&self, id: &str) -> Input {
            let (inputs, _) = stage_inputs(&self.stage(), &[id.to_owned()]).expect("the log is there");
            inputs.into_iter().next().unwrap()
        }
    }

    impl Drop for Stage {
        fn drop(&mut self) {
            if !std::thread::panicking() {
                let _ = std::fs::remove_dir_all(&self.root);
            }
        }
    }

    /// A zip read back: the members by name, inflated from the local headers and CRC-checked against the
    /// central directory. The tests prove what the writer wrote without trusting it.
    fn unzip(zip: &[u8]) -> Vec<(String, Vec<u8>)> {
        // the central directory: find the end record from the back
        let eocd = zip
            .windows(22)
            .rev()
            .find(|w| u32::from_le_bytes(w[..4].try_into().unwrap()) == 0x0605_4b50)
            .expect("an end record");
        let dir_at = u32::from_le_bytes(eocd[16..20].try_into().unwrap()) as usize;
        let count = u16::from_le_bytes(eocd[10..12].try_into().unwrap()) as usize;
        let mut at = dir_at;
        let mut members = Vec::new();
        for _ in 0..count {
            assert_eq!(u32::from_le_bytes(zip[at..at + 4].try_into().unwrap()), 0x0201_4b50);
            let crc = u32::from_le_bytes(zip[at + 16..at + 20].try_into().unwrap());
            let packed = u32::from_le_bytes(zip[at + 20..at + 24].try_into().unwrap()) as usize;
            let plain = u32::from_le_bytes(zip[at + 24..at + 28].try_into().unwrap()) as usize;
            let name_len = u16::from_le_bytes(zip[at + 28..at + 30].try_into().unwrap()) as usize;
            let extra = u16::from_le_bytes(zip[at + 30..at + 32].try_into().unwrap()) as usize;
            let comment = u16::from_le_bytes(zip[at + 32..at + 34].try_into().unwrap()) as usize;
            let offset = u32::from_le_bytes(zip[at + 42..at + 46].try_into().unwrap()) as usize;
            let name = String::from_utf8(zip[at + 46..at + 46 + name_len].to_vec()).unwrap();
            // the member's data starts after its local header (30 bytes + name + extra)
            let local_name = u16::from_le_bytes(zip[offset + 26..offset + 28].try_into().unwrap()) as usize;
            let local_extra = u16::from_le_bytes(zip[offset + 28..offset + 30].try_into().unwrap()) as usize;
            let data_at = offset + 30 + local_name + local_extra;
            let mut inflater = flate2::read::DeflateDecoder::new(&zip[data_at..data_at + packed]);
            let mut plain_bytes = Vec::with_capacity(plain);
            std::io::Read::read_to_end(&mut inflater, &mut plain_bytes).unwrap();
            assert_eq!(plain_bytes.len(), plain, "{name}");
            let mut crcer = flate2::Crc::new();
            crcer.update(&plain_bytes);
            assert_eq!(crcer.sum(), crc, "{name}");
            members.push((name, plain_bytes));
            at += 46 + name_len + extra + comment;
        }
        members
    }

    fn counts(bundle: &Bundle, label: &str) -> usize {
        bundle.redactions.get(label).copied().unwrap_or(0)
    }

    #[test]
    fn zdbg() {
        let mut z = Zip::new(Vec::new());
        z.add("a.log", b"hello", None).unwrap();
        z.add("b.log", b"bye", None).unwrap();
        let bytes = z.finish().unwrap();
        println!("len={} head={:02x?}", bytes.len(), &bytes[..bytes.len().min(80)]);
        println!("tail={:02x?}", &bytes[bytes.len() - 60..]);
    }
    #[test]
    fn bundle_layout_and_redaction() {
        let stage = Stage::new("layout");
        let (inputs, missing) = stage_inputs(&stage.stage(), &[]).unwrap();
        assert_eq!(missing, ["ioslog", "return", "display", "watchdog", "usb"]);
        let names: Vec<&str> = inputs.iter().map(|i| i.name.as_str()).collect();
        assert_eq!(
            names,
            [
                "xnuhost-session.log",
                "xnuhost-1794100000.log",
                "xnuhost-1794000000.log",
                "update-2026-12-08.log",
                "switch.log"
            ],
            "{names:?}"
        );
        let mut zip = Vec::new();
        let bundle = build(
            &inputs,
            &Options { report: Some("it crashed on the lock screen"), redact: true, max_bytes: DEFAULT_MAX_BYTES },
            &mut zip,
        )
        .unwrap();
        assert!(bundle.survivors.is_empty());
        assert!(bundle.summary.is_some(), "the session log's summary is computed");
        assert!(
            bundle.summary.as_ref().unwrap().contains("stages") || bundle.summary.as_ref().unwrap().contains("boot"),
            "{:?}",
            bundle.summary
        );
        assert_eq!(counts(&bundle, "serial"), 2);
        assert_eq!(counts(&bundle, "imei"), 1);
        assert_eq!(counts(&bundle, "ip"), 1);
        assert!(bundle.sha256.len() == 64 && bundle.zip_bytes > 0 && bundle.zip_bytes < bundle.raw_bytes + 4096);
        let members = unzip(&zip);
        let member =
            |name: &str| members.iter().find(|(n, _)| n == name).unwrap_or_else(|| panic!("no {name}")).1.clone();
        // the identifiers are gone from the redacted members
        let session_bytes = member("xnuhost-session.log");
        let session = std::str::from_utf8(&session_bytes).unwrap();
        assert!(
            session.contains("[serial:1]") && session.contains("[imei:1]") && session.contains("[ip:1]"),
            "{session}"
        );
        assert!(
            !session.contains("F2LX9K7QWGTH") && !session.contains("490154203237518") && !session.contains("8.8.8.8")
        );
        let switch_bytes = member("switch.log");
        let switch = std::str::from_utf8(&switch_bytes).unwrap();
        assert!(switch.contains("[serial:1]") && !switch.contains("F2LX9K7QWGTH"), "{switch}");
        // the same serial is the same token across the bundle's files
        assert_eq!(session.matches("[serial:1]").count() + switch.matches("[serial:1]").count(), 2);
        // report.md, the manifest and the summary
        assert_eq!(member("report.md"), b"it crashed on the lock screen");
        let manifest = String::from_utf8(member("redaction-manifest.txt")).unwrap();
        assert!(manifest.starts_with("# redaction manifest: counts only, never values\n"), "{manifest}");
        assert!(manifest.contains("serial 2") && manifest.contains("imei 1"), "{manifest}");
        let summary = String::from_utf8(member("summary.txt")).unwrap();
        assert!(summary.contains("xnuhost-session.log:") && summary.contains("serial 2"), "{summary}");
        assert_eq!(bundle.files.len() + 3, members.len());
        // the zip's own size is what was reported
        assert_eq!(bundle.zip_bytes, zip.len() as u64);
    }

    #[test]
    fn redact_off_keeps_identifiers_and_the_check_is_clean_when_on() {
        let stage = Stage::new("off");
        let inputs = vec![stage.input("switch"), stage.input("xnuhost")];
        let mut zip = Vec::new();
        let bundle =
            build(&inputs, &Options { report: None, redact: false, max_bytes: DEFAULT_MAX_BYTES }, &mut zip).unwrap();
        assert!(bundle.redactions.is_empty());
        let switch = unzip(&zip).into_iter().find(|(n, _)| n == "switch.log").unwrap().1;
        assert!(String::from_utf8(switch).unwrap().contains("F2LX9K7QWGTH"));
        // with redact on, the check runs over every member before packing: a redacted bundle has no survivors
        let mut zip = Vec::new();
        let bundle =
            build(&inputs, &Options { report: None, redact: true, max_bytes: DEFAULT_MAX_BYTES }, &mut zip).unwrap();
        assert!(bundle.survivors.is_empty());
    }

    #[test]
    fn report_is_cut_not_dropped() {
        let stage = Stage::new("report");
        let inputs = vec![stage.input("switch")];
        let long = "x".repeat(REPORT_MAX + 1000) + "the tail that must not survive";
        let mut zip = Vec::new();
        build(&inputs, &Options { report: Some(&long), redact: true, max_bytes: DEFAULT_MAX_BYTES }, &mut zip).unwrap();
        let report_bytes = unzip(&zip).into_iter().find(|(n, _)| n == "report.md").unwrap().1;
        assert!(report_bytes.len() < REPORT_MAX + 100);
        let report = String::from_utf8(report_bytes).unwrap();
        assert!(!report.contains("the tail that must not survive"));
        assert!(report.ends_with("[the report was cut at 32 KiB]\n"));
    }

    #[test]
    fn over_the_cap_is_refused_not_truncated() {
        let stage = Stage::new("cap");
        let inputs = vec![stage.input("xnuhost")];
        let total = checked_total(&inputs, DEFAULT_MAX_BYTES).unwrap();
        assert!(total > 0);
        let why = checked_total(&inputs, 10).unwrap_err();
        assert!(why.contains("over the cap") && why.contains("max_bytes"), "{why}");
    }

    #[test]
    fn include_and_missing() {
        let stage = Stage::new("include");
        let (inputs, missing) = stage_inputs(&stage.stage(), &["switch".to_owned(), "return".to_owned()]).unwrap();
        assert_eq!(inputs.len(), 1);
        assert_eq!(missing, ["return"]);
        // session is the session's log; feeder is the watchdog feeder's other name
        std::fs::create_dir_all(stage.root.join("stage/control")).unwrap();
        std::fs::write(stage.root.join("stage/control/watchdog_feeder.log"), b"fed\n").unwrap();
        let (inputs, _) = stage_inputs(&stage.stage(), &["session".to_owned(), "feeder".to_owned()]).unwrap();
        assert_eq!(inputs[0].name, "xnuhost-session.log");
        assert_eq!(inputs[1].name, "watchdog_feeder.log");
        // a second id for the same file is folded; two ids whose files share a bundle name are refused
        let (inputs, _) = stage_inputs(&stage.stage(), &["session".to_owned(), "xnuhost".to_owned()]).unwrap();
        assert_eq!(inputs.len(), 1);
        std::fs::write(stage.root.join("stage/logs/ioslog.log"), b"treble ioslog\n").unwrap();
        std::fs::write(stage.root.join("stage/session/ioslog.log"), b"oneios ioslog\n").unwrap();
        let why = stage_inputs(&stage.stage(), &["ioslog".to_owned(), "logs/ioslog.log".to_owned()]).unwrap_err();
        assert!(why.to_string().contains("two logs are called ioslog.log"), "{why}");
        // an unknown id is a usage error, not a silent skip
        assert!(stage_inputs(&stage.stage(), &["everything".to_owned()]).is_err());
    }

    #[test]
    fn zip_names_and_dos_time() {
        // a name survives byte for byte, and a stamp before 1980 clamps instead of wrapping
        let mut zip = Zip::new(Vec::new());
        zip.add("a log.log", b"hello", Some(UNIX_EPOCH)).unwrap();
        zip.add("dir/b.log", b"bye", None).unwrap();
        let bytes = zip.finish().unwrap();
        let members = unzip(&bytes);
        assert_eq!(members.iter().map(|(n, _)| n.as_str()).collect::<Vec<_>>(), ["a log.log", "dir/b.log"]);
        assert_eq!(members[0].1, b"hello");
        let (date, time) = dos_time(Some(UNIX_EPOCH));
        assert_eq!((date >> 9, (date >> 5) & 0xf, date & 0x1f), (0, 1, 1));
        let _ = (time, dos_time(None));
    }
}
