//! oneios-tool ioslog: iOS's own unified log, read from a copy of the phone's Data store (tools/oneios-tool/README.md
//! "ioslog"). The image is read with our APFS reader (no mount, Linux and macOS alike; at its newest checkpoint that
//! passes the reader's checks, which every command names on stderr); the log files are decoded
//! by Mandiant's macos-unifiedlogs. CSV and JSONL are what its `unifiedlog_iterator` writes, so the two can be
//! compared byte for byte (tests/ioslog/compare.sh).
//!
//! Hand-written here: the choice of the files in the image (`source.rs`), the filters, the text output, the
//! checks and the health counts (`health.rs`). Everything that decodes a log file is the library's.

mod checks;
pub mod haptics;
pub mod health;
pub mod keyboard;
#[cfg(test)]
mod lib_tests;
mod source;

use anyhow::{anyhow, bail, Context, Result};
use chrono::{DateTime, NaiveDateTime, SecondsFormat, Utc};
use clap::{Args, Parser, Subcommand, ValueEnum};
use macos_unifiedlogs::log_entry::{EventType, LogEntry, LogType};
use macos_unifiedlogs::logarchive::{load_timesync_data, visit_provider};
use macos_unifiedlogs::timesync::RawTimesyncBoot;
use macos_unifiedlogs::traits::{FileProvider, VisitOutcome};
use oneios_image::apfs::Pick;
use regex::Regex;
use source::Source;
use std::collections::HashMap;
use std::io::Write;
use std::ops::ControlFlow;
use std::path::PathBuf;
use uuid::Uuid;

#[derive(Parser)]
#[command(
    name = "oneios-tool ioslog",
    about = "iOS's unified log from a copy of the phone's Data store (data.img), a .logarchive, or a mounted Data volume",
    after_help = "SOURCE: a raw image of the Data store (read without mounting it), a .logarchive folder, or a folder that \
                  holds db/diagnostics and db/uuidtext (health: also a text file that show wrote; without SOURCE the staged store).\nTimes are the guest's clock, in UTC. Docs: tools/oneios-tool/README.md."
)]
struct Cli {
    #[command(subcommand)]
    command: Command,
}

/// `oneios-tool ioslog`'s subcommands (clap).
#[derive(Subcommand)]
pub enum Command {
    /// Write the log entries (all of them, or the ones the filters keep)
    Show(Box<Show>),
    /// Copy the log files out of the image as a .logarchive folder (what the manual steps made)
    Save {
        #[command(flatten)]
        from: From,
        /// The folder to write (NAME.logarchive)
        archive: PathBuf,
    },
    /// List the boots in the log: UUID, start, first and last entry, number of entries
    Boots {
        #[command(flatten)]
        from: From,
    },
    /// Count the lines of the known problems (touch paths, sensor modes, backlight, crashes, launch constraints, jetsam)
    Checks {
        #[command(flatten)]
        from: From,
        /// The boot to check: last (default), all, or the start of a boot UUID
        #[arg(long, default_value = "last")]
        boot: String,
        /// How many example lines to print per check
        #[arg(long, default_value_t = 3)]
        examples: usize,
    },
    /// Count a boot's hangs, watchdog kills, XPC timeouts, jetsam kills, crashes, stuck idle demotions and encode
    /// failures: one line per kind with its count, its total and longest, and its top processes
    Health(Box<health::Args>),
    /// The keyboard's path in a boot: key taps by app (downs and ups), hangs, MobileAsset lock failures and asset
    /// queries, language models, keyboard screen errors, keyboard layouts sent again, text input requests
    Keyboard(Box<keyboard::Args>),
    /// The path of a haptic in a boot, step by step: feedbacks asked and the engine that played them, the keyboard's
    /// mode, the app's Core Haptics engine, audiomxd's haptic server, the Actuator's DSP chain and level, the guest's
    /// Actuator device, system sounds with vibration. The first step with a 0 is where the haptic stops
    Haptics(Box<haptics::Args>),
}

#[derive(Args)]
pub struct From {
    /// The Data store's image, a .logarchive folder, or a folder with db/diagnostics
    source: String,
    #[command(flatten)]
    how: How,
}

/// How a source is read: the options every subcommand takes.
#[derive(Args)]
pub struct How {
    /// The image's volume: its number or its name (default: the first volume that holds a log)
    #[arg(long)]
    volume: Option<String>,
    /// Read the image as its block 0 describes it, not as its newest checkpoint that passes the checks does
    #[arg(long)]
    block0: bool,
    /// Read the image at the checkpoint of this transaction (`oneios-tool image apfs-checkpoints` lists them)
    #[arg(long, value_name = "XID", conflicts_with = "block0")]
    checkpoint: Option<u64>,
    /// The image's reader: ours, apfs-fuse (Linux), or ours and apfs-fuse when ours cannot read the image
    #[arg(long, value_enum, default_value = "auto")]
    apfs: oneios_image::apfs::fuse::Backend,
    /// Print the decoder's warnings on stderr
    #[arg(short, long)]
    verbose: bool,
}

impl Default for How {
    /// What a command line without these options gives.
    fn default() -> How {
        How {
            volume: None,
            block0: false,
            checkpoint: None,
            apfs: oneios_image::apfs::fuse::Backend::Auto,
            verbose: false,
        }
    }
}

#[derive(Clone, Copy, PartialEq, ValueEnum)]
pub enum Format {
    /// One line per entry: time, process[pid], type, [subsystem:category], message
    Text,
    /// unifiedlog_iterator's CSV, byte for byte
    Csv,
    /// unifiedlog_iterator's JSON lines
    Jsonl,
}

#[derive(Args)]
pub struct Show {
    #[command(flatten)]
    from: From,
    /// The file to write (default: standard output). An existing file is replaced.
    #[arg(short, long)]
    output: Option<PathBuf>,
    #[arg(short, long, value_enum, default_value = "text")]
    format: Format,
    /// Only this boot: last, or the start of a boot UUID (see `ioslog boots`)
    #[arg(long)]
    boot: Option<String>,
    /// Only entries at or after this time (2026-11-12T14:12:00Z, or "2026-11-12 14:12:00", UTC)
    #[arg(long)]
    since: Option<String>,
    /// Only entries before this time
    #[arg(long)]
    until: Option<String>,
    /// Only this process (the last part of its path; may be given several times)
    #[arg(long = "proc")]
    process: Vec<String>,
    /// Only this process id
    #[arg(long)]
    pid: Option<u64>,
    /// Only subsystems that start with this text
    #[arg(long)]
    subsystem: Option<String>,
    /// Only this category
    #[arg(long)]
    category: Option<String>,
    /// Only these log types, separated by commas (default, info, debug, error, fault, ...: the CSV's "Log Type")
    #[arg(long = "type")]
    kind: Option<String>,
    /// Only entries whose message matches this regular expression
    #[arg(long)]
    grep: Option<String>,
    /// Write the entries in time order (keeps the selected entries in memory)
    #[arg(long)]
    sort: bool,
    /// The decoder library's own times, as unifiedlog_iterator writes them (tests/ioslog/compare.sh): for a counter
    /// that is not 24 MHz (the phone's 19.2 MHz) they run 52 times too slow. Default: the guest's clock
    #[arg(long)]
    library_times: bool,
}

/// Run `oneios-tool ioslog ARGS...`; `args` are the arguments after the tool's name. Returns the exit status.
pub fn run(args: &[String]) -> i32 {
    let cli = match Cli::try_parse_from(std::iter::once("oneios-tool ioslog".to_string()).chain(args.iter().cloned())) {
        Ok(cli) => cli,
        Err(e) => {
            let _ = e.print();
            return if e.use_stderr() { 2 } else { 0 };
        }
    };
    main(cli.command)
}

/// Run a parsed command (oneios-tool's main parses it); the exit status.
pub fn main(command: Command) -> i32 {
    let result = match command {
        Command::Show(show) => cmd_show(*show),
        Command::Save { from, archive } => cmd_save(from, archive),
        Command::Boots { from } => cmd_boots(from),
        Command::Checks { from, boot, examples } => checks::run(from, &boot, examples),
        Command::Health(args) => health::run(*args),
        Command::Keyboard(args) => keyboard::run(*args),
        Command::Haptics(args) => haptics::run(*args),
    };
    match result {
        Ok(()) => 0,
        Err(e) => {
            // a reader that closed the pipe (| head) is not a failure
            if e.chain().any(|c| {
                c.downcast_ref::<std::io::Error>().is_some_and(|io| io.kind() == std::io::ErrorKind::BrokenPipe)
            }) {
                return 0;
            }
            eprintln!("ioslog: {e:#}");
            1
        }
    }
}

fn open(from: &From) -> Result<Source> {
    open_source(&from.source, &from.how)
}

pub(crate) fn open_source(what: &str, how: &How) -> Result<Source> {
    if how.verbose {
        let _ = tracing_subscriber::fmt()
            .with_writer(std::io::stderr)
            .with_max_level(tracing::Level::WARN)
            .without_time()
            .try_init();
    }
    let pick = match how.checkpoint {
        Some(xid) => Pick::Xid(xid),
        None if how.block0 => Pick::Block0,
        None => Pick::Newest,
    };
    let source = Source::open(what, how.volume.as_deref(), pick, how.apfs)?;
    if source.tracev3.is_empty() {
        bail!("{}: the log folders hold no tracev3 file", source.what);
    }
    Ok(source)
}

fn cmd_save(from: From, archive: PathBuf) -> Result<()> {
    let source = open(&from)?;
    if archive.exists() && std::fs::read_dir(&archive).map(|mut d| d.next().is_some()).unwrap_or(true) {
        bail!("{}: is there already and is not an empty folder", archive.display());
    }
    let (files, bytes) = source.save(&archive)?;
    println!("{}: {files} files, {bytes} bytes from {}", archive.display(), source.what);
    Ok(())
}

/// The guest's clock for the entries' times. The library turns a boot's counter ticks into nanoseconds only for the
/// timebase 125/3 (Apple's 24 MHz counter) and takes every other timebase as 1/1 (macos-unifiedlogs `timesync.rs`,
/// `TimestampResolver::resolve`). The phone's counter runs at 19.2 MHz (iOS's timebase 625/12: 52.08 ns a tick),
/// so each time came out 52 times too near the time record before it: the boot of 2026-11-22 14:59 had 7 minutes of
/// entries and read as 55 s, and the kernel's 10 s `oneios-cpu` lines were 0.19 s apart. `Clock` undoes it for a
/// boot whose timebase is more than 1 and is not 125/3: it finds the record the library took (the last record
/// whose wall-clock time is not after the library's answer; the first, for an answer before every record) and
/// scales the distance from it. [I] One case is not undone exactly: an entry the library placed from the boot's
/// start (a chunk with no base time, before the first record) is placed from the first record.
#[derive(Default)]
pub(crate) struct Clock {
    /// boot: (nanoseconds a tick, the wall-clock times of its records in their order)
    boots: HashMap<Uuid, (f64, Vec<i64>)>,
}

impl Clock {
    pub(crate) fn new(boots: &HashMap<Uuid, RawTimesyncBoot>) -> Clock {
        let boots = boots
            .iter()
            .filter_map(|(uuid, boot)| {
                let (numerator, denominator) = (boot.timebase_numerator, boot.timebase_denominator);
                if numerator == 0
                    || denominator == 0
                    || (numerator, denominator) == (125, 3)
                    || numerator <= denominator
                {
                    return None;
                }
                let mut walls: Vec<i64> = boot.records.iter().map(|r| r.walltime).collect();
                if walls.is_empty() {
                    walls.push(boot.boot_time);
                } else {
                    walls.sort_unstable();
                }
                Some((*uuid, (f64::from(numerator) / f64::from(denominator), walls)))
            })
            .collect();
        Clock { boots }
    }

    /// The time of an entry of `boot` that the library gave as `time` (nanoseconds since 1970).
    pub(crate) fn time(&self, boot: &Uuid, time: f64) -> f64 {
        let Some((tick, walls)) = self.boots.get(boot) else { return time };
        let idx = walls.partition_point(|&w| (w as f64) <= time);
        let base = walls[idx.saturating_sub(1)] as f64;
        base + (time - base) * tick
    }
}

/// The library's visit of every entry, with the times on the guest's clock (`Clock`); `library_times` keeps the
/// library's own (`show --library-times`: what `unifiedlog_iterator` writes, for tests/ioslog/compare.sh).
pub(crate) fn visit<O: VisitOutcome>(
    source: &impl FileProvider,
    library_times: bool,
    mut callback: impl for<'a, 'b> FnMut(LogEntry<'a, 'b>) -> O,
) -> std::io::Result<()> {
    let clock = if library_times { Clock::default() } else { Clock::new(&load_timesync_data(source)?) };
    visit_provider(source, |mut entry| {
        entry.time = clock.time(&entry.boot_uuid, entry.time);
        callback(entry)
    })
}

/// A UUID as the library's output has it: upper-case hex, no hyphens.
pub(crate) fn uuid_text(uuid: Uuid) -> String {
    let mut buffer = Uuid::encode_buffer();
    uuid.simple().encode_upper(&mut buffer).to_string()
}

/// One boot of the log.
pub(crate) struct Boot {
    pub uuid: Uuid,
    /// The boot's start by logd's time records (nanoseconds since 1970), when the source has one for it.
    pub start: Option<i64>,
    pub first: f64,
    pub last: f64,
    pub entries: u64,
}

/// The boots that have entries, in the order of their start (boots without a time record first, by their
/// first entry).
pub(crate) fn boots(source: &Source) -> Result<Vec<Boot>> {
    let starts: HashMap<Uuid, i64> =
        load_timesync_data(source)?.into_iter().map(|(uuid, boot)| (uuid, boot.boot_time)).collect();
    let mut found: HashMap<Uuid, Boot> = HashMap::new();
    visit(source, false, |entry| {
        let boot = found.entry(entry.boot_uuid).or_insert_with(|| Boot {
            uuid: entry.boot_uuid,
            start: starts.get(&entry.boot_uuid).copied(),
            first: f64::MAX,
            last: f64::MIN,
            entries: 0,
        });
        boot.first = boot.first.min(entry.time);
        boot.last = boot.last.max(entry.time);
        boot.entries += 1;
    })?;
    let mut out: Vec<Boot> = found.into_values().collect();
    out.sort_by(|a, b| {
        let key = |x: &Boot| (x.start.unwrap_or(i64::MIN), x.first);
        key(a).partial_cmp(&key(b)).unwrap_or(std::cmp::Ordering::Equal).then(a.uuid.cmp(&b.uuid))
    });
    Ok(out)
}

/// The boot `--boot WHAT` names: `last` (the newest start among logd's time records, else the last by entries),
/// or the start of a UUID. `None` for `all`.
pub(crate) fn pick_boot(source: &Source, what: &str) -> Result<Option<Uuid>> {
    if what == "all" {
        return Ok(None);
    }
    if what == "last" {
        let starts = load_timesync_data(source)?;
        if let Some((uuid, _)) = starts.iter().max_by_key(|(uuid, boot)| (boot.boot_time, **uuid)) {
            return Ok(Some(*uuid));
        }
        return boots(source)?.last().map(|b| Some(b.uuid)).ok_or_else(|| anyhow!("the log has no entries"));
    }
    let want: String = what.chars().filter(|c| *c != '-').collect::<String>().to_uppercase();
    let all = boots(source)?;
    let hits: Vec<&Boot> = all.iter().filter(|b| uuid_text(b.uuid).starts_with(&want)).collect();
    match hits.as_slice() {
        [one] => Ok(Some(one.uuid)),
        [] => bail!("no boot {what} in the log (see `ioslog boots`)"),
        _ => bail!("{what} is the start of {} boots (see `ioslog boots`)", hits.len()),
    }
}

/// Nanoseconds since 1970 as text, to the microsecond, UTC.
pub(crate) fn time_text(ns: f64) -> String {
    DateTime::from_timestamp_nanos(ns as i64).format("%Y-%m-%d %H:%M:%S%.6fZ").to_string()
}

fn cmd_boots(from: From) -> Result<()> {
    let source = open(&from)?;
    let (uuidtext, dsc) = source.string_files();
    println!(
        "{}: {} tracev3 files, {} timesync files, {uuidtext} uuidtext files, {dsc} shared-cache string files",
        source.what,
        source.tracev3.len(),
        source.timesync.len()
    );
    println!(
        "{:<32}  {:<27}  {:<27}  {:<27}  {:>9}",
        "boot", "start (logd's record)", "first entry", "last entry", "entries"
    );
    for boot in boots(&source)? {
        let start = boot.start.map(|t| time_text(t as f64));
        println!(
            "{:<32}  {:<27}  {:<27}  {:<27}  {:>9}",
            uuid_text(boot.uuid),
            start.as_deref().unwrap_or("-"),
            time_text(boot.first),
            time_text(boot.last),
            boot.entries
        );
        // (`oneios-tool serve`: the same boot as a row; nothing without a listener)
        oneios_common::job::row(
            "boot",
            &[
                ("uuid", uuid_text(boot.uuid).into()),
                ("start", start.into()),
                ("first", time_text(boot.first).into()),
                ("last", time_text(boot.last).into()),
                ("entries", boot.entries.into()),
            ],
        );
    }
    Ok(())
}

/// `--since` / `--until`: RFC 3339, or date and time with a space, taken as UTC. Nanoseconds since 1970.
fn parse_time(text: &str) -> Result<f64> {
    if let Ok(t) = DateTime::parse_from_rfc3339(text) {
        return Ok(t.with_timezone(&Utc).timestamp_nanos_opt().unwrap_or(0) as f64);
    }
    for format in ["%Y-%m-%d %H:%M:%S%.f", "%Y-%m-%dT%H:%M:%S%.f", "%Y-%m-%d %H:%M"] {
        if let Ok(t) = NaiveDateTime::parse_from_str(text, format) {
            return Ok(t.and_utc().timestamp_nanos_opt().unwrap_or(0) as f64);
        }
    }
    bail!("{text}: not a time (2026-11-12T14:12:00Z or \"2026-11-12 14:12:00\")")
}

/// What `show` keeps. The cheap fields are tested first; the message is formatted only for `--grep` and for
/// the entries that are written.
struct Filter {
    boot: Option<Uuid>,
    since: Option<f64>,
    until: Option<f64>,
    process: Vec<String>,
    pid: Option<u64>,
    subsystem: Option<String>,
    category: Option<String>,
    kinds: Option<Vec<String>>,
    grep: Option<Regex>,
}

/// The last part of a path.
pub(crate) fn base_name(path: &str) -> &str {
    path.rsplit('/').next().unwrap_or(path)
}

#[inline]
fn log_type_name(kind: LogType) -> &'static str {
    match kind {
        LogType::Debug => "Debug",
        LogType::Info => "Info",
        LogType::Default => "Default",
        LogType::Error => "Error",
        LogType::Fault => "Fault",
        LogType::Create => "Create",
        LogType::Useraction => "Useraction",
        LogType::ProcessSignpostEvent => "ProcessSignpostEvent",
        LogType::ProcessSignpostStart => "ProcessSignpostStart",
        LogType::ProcessSignpostEnd => "ProcessSignpostEnd",
        LogType::SystemSignpostEvent => "SystemSignpostEvent",
        LogType::SystemSignpostStart => "SystemSignpostStart",
        LogType::SystemSignpostEnd => "SystemSignpostEnd",
        LogType::ThreadSignpostEvent => "ThreadSignpostEvent",
        LogType::ThreadSignpostStart => "ThreadSignpostStart",
        LogType::ThreadSignpostEnd => "ThreadSignpostEnd",
        LogType::Simpledump => "Simpledump",
        LogType::Statedump => "Statedump",
        LogType::Loss => "Loss",
    }
}

#[inline]
fn log_type_lower(kind: LogType) -> &'static str {
    match kind {
        LogType::Debug => "debug",
        LogType::Info => "info",
        LogType::Default => "default",
        LogType::Error => "error",
        LogType::Fault => "fault",
        LogType::Create => "create",
        LogType::Useraction => "useraction",
        LogType::ProcessSignpostEvent => "processsignpostevent",
        LogType::ProcessSignpostStart => "processsignpoststart",
        LogType::ProcessSignpostEnd => "processsignpostend",
        LogType::SystemSignpostEvent => "systemsignpostevent",
        LogType::SystemSignpostStart => "systemsignpoststart",
        LogType::SystemSignpostEnd => "systemsignpostend",
        LogType::ThreadSignpostEvent => "threadsignpostevent",
        LogType::ThreadSignpostStart => "threadsignpoststart",
        LogType::ThreadSignpostEnd => "threadsignpostend",
        LogType::Simpledump => "simpledump",
        LogType::Statedump => "statedump",
        LogType::Loss => "loss",
    }
}

#[inline]
fn event_type_name(kind: EventType) -> &'static str {
    match kind {
        EventType::Unknown => "Unknown",
        EventType::Log => "Log",
        EventType::Activity => "Activity",
        EventType::Trace => "Trace",
        EventType::Signpost => "Signpost",
        EventType::Simpledump => "Simpledump",
        EventType::Statedump => "Statedump",
        EventType::Loss => "Loss",
    }
}

impl Filter {
    fn keeps(&self, entry: &LogEntry<'_, '_>) -> bool {
        if self.boot.is_some_and(|b| b != entry.boot_uuid)
            || self.since.is_some_and(|t| entry.time < t)
            || self.until.is_some_and(|t| entry.time >= t)
            || self.pid.is_some_and(|p| p != entry.pid)
        {
            return false;
        }
        if !self.process.is_empty() {
            let name = base_name(entry.process.unwrap_or_default());
            if !self.process.iter().any(|p| p == name) {
                return false;
            }
        }
        if let Some(want) = &self.subsystem {
            if !entry.subsystem.is_some_and(|s| s.starts_with(want.as_str())) {
                return false;
            }
        }
        if let Some(want) = &self.category {
            if entry.category != Some(want.as_str()) {
                return false;
            }
        }
        if let Some(kinds) = &self.kinds {
            let kind = log_type_lower(entry.log_type);
            if !kinds.iter().any(|k| k == kind) {
                return false;
            }
        }
        if let Some(re) = &self.grep {
            if !re.is_match(&entry.message()) {
                return false;
            }
        }
        true
    }
}

/// unifiedlog_iterator's CSV columns.
const CSV_HEADER: [&str; 19] = [
    "Timestamp",
    "Event Type",
    "Log Type",
    "Subsystem",
    "Thread ID",
    "PID",
    "EUID",
    "Persona ID",
    "Library",
    "Library UUID",
    "Activity ID",
    "Parent Activity ID",
    "Category",
    "Process",
    "Process UUID",
    "Message",
    "Raw Message",
    "Boot UUID",
    "System Timezone Name",
];

#[inline]
fn fmt_u64(buf: &mut [u8; 20], mut v: u64) -> &str {
    let mut i = 20;
    loop {
        i -= 1;
        buf[i] = b'0' + (v % 10) as u8;
        v /= 10;
        if v == 0 {
            break;
        }
    }
    // SAFETY: `buf[i..]` contains only ASCII digits.
    unsafe { std::str::from_utf8_unchecked(&buf[i..]) }
}

fn write_csv_entry<W: Write>(writer: &mut csv::Writer<W>, entry: &LogEntry<'_, '_>) -> Result<()> {
    let ts = entry.timestamp().to_rfc3339_opts(SecondsFormat::Millis, true);
    let mut b_tid = [0u8; 20];
    let mut b_pid = [0u8; 20];
    let mut b_euid = [0u8; 20];
    let mut b_persona = [0u8; 20];
    let mut b_act = [0u8; 20];
    let mut b_pact = [0u8; 20];
    let mut u_lib = Uuid::encode_buffer();
    let mut u_proc = Uuid::encode_buffer();
    let mut u_boot = Uuid::encode_buffer();
    let msg = entry.message();
    // the fields and their order: unifiedlog_iterator's OutputWriter::write_record
    writer.write_record([
        ts.as_str(),
        event_type_name(entry.event_type),
        log_type_name(entry.log_type),
        entry.subsystem.unwrap_or_default(),
        fmt_u64(&mut b_tid, entry.thread_id),
        fmt_u64(&mut b_pid, entry.pid),
        fmt_u64(&mut b_euid, u64::from(entry.euid)),
        entry.persona_id.map_or("", |id| fmt_u64(&mut b_persona, u64::from(id))),
        entry.library.unwrap_or_default(),
        entry.library_uuid.simple().encode_upper(&mut u_lib),
        fmt_u64(&mut b_act, entry.activity_id),
        fmt_u64(&mut b_pact, entry.parent_activity_id.unwrap_or(0)),
        entry.category.unwrap_or_default(),
        entry.process.unwrap_or_default(),
        entry.process_uuid.simple().encode_upper(&mut u_proc),
        msg.as_ref(),
        entry.raw_message(),
        entry.boot_uuid.simple().encode_upper(&mut u_boot),
        entry.timezone_name,
    ])?;
    Ok(())
}

fn write_text_line(out: &mut impl Write, entry: &LogEntry<'_, '_>) -> std::io::Result<()> {
    let time = DateTime::from_timestamp_nanos(entry.time as i64).format("%Y-%m-%d %H:%M:%S%.6fZ");
    let proc_name = base_name(entry.process.unwrap_or("?"));
    let kind = log_type_name(entry.log_type);
    let msg = entry.message();
    match (entry.subsystem, entry.category) {
        (None, None) => writeln!(out, "{time} {proc_name}[{}] {kind} {msg}", entry.pid),
        (s, c) => writeln!(
            out,
            "{time} {proc_name}[{}] {kind} [{}:{}] {msg}",
            entry.pid,
            s.unwrap_or_default(),
            c.unwrap_or_default()
        ),
    }
}

/// `TIME PROCESS[PID] TYPE [SUBSYSTEM:CATEGORY] MESSAGE`.
pub(crate) fn text_line(entry: &LogEntry<'_, '_>) -> String {
    let mut buf = Vec::with_capacity(160);
    let _ = write_text_line(&mut buf, entry);
    // SAFETY: `write_text_line` writes only UTF-8.
    unsafe { String::from_utf8_unchecked(buf) }
}

enum Sink<'a> {
    Text(Box<dyn Write + 'a>),
    Csv(csv::Writer<Box<dyn Write + 'a>>),
    Jsonl(Box<dyn Write + 'a>),
    SortText(Vec<u8>),
    SortCsv(csv::Writer<Vec<u8>>),
    SortJsonl(Vec<u8>),
}

impl<'a> Sink<'a> {
    fn write_entry(&mut self, entry: &LogEntry<'_, '_>, kept: &mut Vec<(f64, usize, usize)>) -> Result<()> {
        match self {
            Sink::Text(w) => write_text_line(w, entry).map_err(Into::into),
            Sink::Csv(w) => write_csv_entry(w, entry),
            Sink::Jsonl(w) => {
                serde_json::to_writer(&mut *w, entry)?;
                w.write_all(b"\n")?;
                Ok(())
            }
            Sink::SortText(buf) => {
                let start = buf.len();
                write_text_line(buf, entry)?;
                kept.push((entry.time, start, buf.len()));
                Ok(())
            }
            Sink::SortCsv(w) => {
                let start = w.get_ref().len();
                write_csv_entry(w, entry)?;
                w.flush()?;
                let end = w.get_ref().len();
                kept.push((entry.time, start, end));
                Ok(())
            }
            Sink::SortJsonl(buf) => {
                let start = buf.len();
                serde_json::to_writer(&mut *buf, entry)?;
                buf.push(b'\n');
                kept.push((entry.time, start, buf.len()));
                Ok(())
            }
        }
    }
}

fn cmd_show(show: Show) -> Result<()> {
    let source = open(&show.from)?;
    let filter = Filter {
        boot: match &show.boot {
            Some(what) => pick_boot(&source, what)?,
            None => None,
        },
        since: show.since.as_deref().map(parse_time).transpose()?,
        until: show.until.as_deref().map(parse_time).transpose()?,
        process: show.process.clone(),
        pid: show.pid,
        subsystem: show.subsystem.clone(),
        category: show.category.clone(),
        kinds: show.kind.as_ref().map(|k| k.split(',').map(|s| s.trim().to_lowercase()).collect()),
        grep: show.grep.as_deref().map(Regex::new).transpose().context("--grep")?,
    };
    let out: Box<dyn Write> = match &show.output {
        Some(path) => Box::new(std::io::BufWriter::with_capacity(
            1 << 20,
            std::fs::File::create(path).with_context(|| path.display().to_string())?,
        )),
        None => Box::new(std::io::BufWriter::with_capacity(1 << 16, std::io::stdout().lock())),
    };
    let (mut sink, mut deferred_out) = if show.sort {
        let s = match show.format {
            Format::Text => Sink::SortText(Vec::new()),
            Format::Csv => Sink::SortCsv(csv::WriterBuilder::new().buffer_capacity(4096).from_writer(Vec::new())),
            Format::Jsonl => Sink::SortJsonl(Vec::new()),
        };
        (s, Some(out))
    } else {
        let s = match show.format {
            Format::Text => Sink::Text(out),
            Format::Csv => {
                let mut w = csv::Writer::from_writer(out);
                w.write_record(CSV_HEADER)?;
                Sink::Csv(w)
            }
            Format::Jsonl => Sink::Jsonl(out),
        };
        (s, None)
    };
    let mut kept: Vec<(f64, usize, usize)> = Vec::new();
    let mut failure: Option<anyhow::Error> = None;
    let (mut seen, mut written) = (0u64, 0u64);
    visit(&source, show.library_times, |entry| {
        seen += 1;
        // every 4,096 entries: the running request's stop (`oneios-tool serve`; nothing is asked of a command that
        // runs alone)
        if seen % 4096 == 0 {
            if let Err(stop) = oneios_common::job::check() {
                failure = Some(stop.into());
                return ControlFlow::Break(());
            }
        }
        if !filter.keeps(&entry) {
            return ControlFlow::Continue(());
        }
        written += 1;
        match sink.write_entry(&entry, &mut kept) {
            Ok(()) => ControlFlow::Continue(()),
            Err(e) => {
                failure = Some(e);
                ControlFlow::Break(())
            }
        }
    })?;
    if let Some(e) = failure {
        return Err(e);
    }
    match sink {
        Sink::Text(mut w) | Sink::Jsonl(mut w) => w.flush()?,
        Sink::Csv(mut w) => w.flush()?,
        Sink::SortText(buf) | Sink::SortJsonl(buf) => {
            let mut out = deferred_out.take().expect("sort output writer");
            // stable: entries of one time stay in the decoder's order
            kept.sort_by(|a, b| a.0.partial_cmp(&b.0).unwrap_or(std::cmp::Ordering::Equal));
            for &(_, start, end) in &kept {
                out.write_all(&buf[start..end])?;
            }
            out.flush()?;
        }
        Sink::SortCsv(w) => {
            let buf = w.into_inner().map_err(|e| anyhow!("csv: {e}"))?;
            let mut out = deferred_out.take().expect("sort output writer");
            {
                let mut hdr = csv::Writer::from_writer(&mut out);
                hdr.write_record(CSV_HEADER)?;
                hdr.flush()?;
            }
            kept.sort_by(|a, b| a.0.partial_cmp(&b.0).unwrap_or(std::cmp::Ordering::Equal));
            for &(_, start, end) in &kept {
                out.write_all(&buf[start..end])?;
            }
            out.flush()?;
        }
    }
    if show.output.is_some() {
        eprintln!("ioslog: {written} of {seen} entries from {}", source.what);
    }
    oneios_common::job::row("shown", &[("entries", written.into()), ("of", seen.into())]);
    Ok(())
}
