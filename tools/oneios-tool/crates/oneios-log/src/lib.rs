//! oneios-tool log: read an xnuhost session log (`/data/local/tmp/oneios/session/xnuhost.log`, the formats of
//! `runtime/core/src/log.rs` (xh-core) and of the hosted kernel's report lines).

pub mod app_summary;
pub mod attest;
pub mod bundle;
pub mod diff;
pub mod parse;
pub mod redact;
pub mod reports;
pub mod stacks;
pub mod summary;
pub mod table;
pub mod telemetry;
pub mod timeline;

use anyhow::{anyhow, bail, Result};
use oneios_sym::Locate;
use std::io::Write;
use std::path::{Path, PathBuf};
use table::Format;

const USAGE: &str = "\
usage: oneios-tool log stacks LOG [--proc NAME] [--thread 0xT] [--slide HEX] [--no-sym] [--summary]
                                  [--dsc DIR] [--index DIR] [--kc PATH] [--kernel PATH]
       oneios-tool log panic LOG [--kc PATH] [--kernel PATH]
       oneios-tool log timeline LOG
       oneios-tool log summary LOG [--since T | --since +T] [--last S] [--all]
       oneios-tool log diff LOG_A LOG_B [--words N] [--all]
       oneios-tool log gpu LOG [--json | --csv]
       oneios-tool log cpu LOG [--json | --csv]
       oneios-tool log display LOG [--json | --csv]
       oneios-tool log perf LOG [--json | --csv]
       oneios-tool log thermal LOG [--json | --csv]
       oneios-tool log pen LOG [--json | --csv]
       oneios-tool log redact IN... [--out DIR] [--check]
       oneios-tool log bundle [--stage DIR] [--include ID] [--report FILE] [--no-redact] [--max-bytes B] [--out FILE]

LOG is an xnuhost session log (xnuhost.log). A line cut by another writer is split into its records; a cut
record gives the fields it still has.
  stacks    the user backtraces (oneios-ubt samples, sheng-exc exceptions) per thread over time, named in the dyld
            shared cache through `oneios-tool sym`'s index (the slide is found per boot); the threads that never
            change are listed at the end. --no-sym prints the addresses only. A log with a kernel panic gets
            `panic`'s part at the end.
  panic     the kernel panics (`panic(cpu N caller 0x...)`, the fault's pc and lr, the `frame 0x...` lines), named
            through `oneios-tool sym kernel`: member, segment, function + offset, file:line, inlined frames. The
            collection and the kernel: --kc and --kernel, else ONEIOS_KC and ONEIOS_KERNEL, else the newest under
            out/kernel (`oneios-tool sym kernel --help`). Without a collection the addresses are listed unnamed.
  timeline  the milestones of every boot with time and line: start, kernel, launchd, frames, gestures and whether
            the guest drew after them, crashes, the end
  summary   the health of a boot on one screen: its stages and their times, then each part (memory, disks, virtio,
            tasks, display, gpu, input, the bridges, the return, iOS's own report lines): its count of lines, its last
            line, the first line that names a problem; the crashes and kills, the gestures, the `xnuhost E` lines. The last
            boot (--all: every boot). --since T: rows from log second T (+T: T s after the boot's start); --last S: the
            boot's last S seconds. The stages are always the whole boot's
  diff      the kinds of lines one log has and the other does not, with counts and first lines
  gpu, cpu, display, perf   tables over time from the periodic report lines (--json, --csv for machines)
  thermal   the thermal bridge's tables: the level changes (level, was, by rule, the readings), the host's cap steps
            (step, level, the vCPUs' mask), the load line (host CPU/sys/user/irq, swap, xnuhost, battery and case,
            charging current), the clocks line per policy, and a summary of the levels' spans with the bounce count
            (A -> B -> A under 150 s: a level riding its threshold, a cap toggle each at the case's SLEEPING edge)
  pen       the S Pen's path stage by stage (host device, guest device, transport, HID service, backboardd, events),
            the lines that end it early, each time in range and the guest's pen counts (docs/hardware.md 7f)
  redact    rewrite one or more logs or whole pulled bundles for a public issue: every known identifier (IMEI,
            ICCID, MAC, UDID, ECID, serial, MLB, MEID, IMSI, email, public IPv4, E.164 phone number, and any value
            a known identity key such as SerialNumber introduces) becomes a stable placeholder ([imei:1]; the same
            original always the same token, so a redacted bundle stays cross-referenceable). .log, .txt and
            extensionless files are redacted, anything else is copied verbatim and named in the folder's
            redaction-manifest.txt (counts only, never values). --check rescans the output and exits non-zero with
            file:line for anything that survived. Redaction is pattern- and context-based: it is not a
            cryptographic guarantee
  bundle    collect a stage's logs (default: the session's log, the five newest earlier sessions', the update
            logs, ioslog, switch, return, display, the watchdog feeder, usb), redact them with one engine (the
            same original is the same token across the whole bundle), run the redact --check over every member
            before it is packed, and write one zip: one file per log under its usual name, report.md when
            --report gave a draft (cut at 32 KiB), redaction-manifest.txt and summary.txt (the per-log bytes and
            the session log's log summary). --max-bytes (default 64 MiB) refuses instead of truncating. This is
            also serve's log-bundle request, which the OneOS app calls";

/// `oneios-tool log`'s subcommands (clap). Every subcommand takes the same options, as before clap: one that a
/// subcommand has no use for is read and ignored.
#[derive(clap::Subcommand, Debug)]
pub enum Command {
    /// The user backtraces per thread over time, named through `oneios-tool sym`'s index
    Stacks(Opts),
    /// The kernel panics, named through `oneios-tool sym kernel` (kernel.kc and xnu.macho)
    Panic(Opts),
    /// The milestones of every boot with time and line
    Timeline(Opts),
    /// The health of a boot on one screen: stages, parts, crashes, errors
    Summary(Opts),
    /// The kinds of lines one log has and the other does not (two logs)
    Diff(Opts),
    /// The GPU report lines as tables over time
    Gpu(Opts),
    /// The CPU report lines as tables over time
    Cpu(Opts),
    /// The display report lines as tables over time
    Display(Opts),
    /// The performance report lines as tables over time
    Perf(Opts),
    /// The thermal bridge's level changes, cap steps and load lines as tables over time
    Thermal(Opts),
    /// The S Pen's path stage by stage, its times in range and the guest's counts
    Pen(Opts),
    /// A log bundle rewritten for a public issue: identifiers become stable placeholders (--check rescans)
    Redact(RedactArgs),
    /// A stage's logs collected, redacted and packed into one zip for a report
    Bundle(bundle::Args),
}

#[derive(clap::Args, Debug)]
pub struct Opts {
    /// The xnuhost session log (two for diff)
    #[arg(value_name = "LOG")]
    paths: Vec<PathBuf>,
    /// stacks: only this process
    #[arg(long = "proc", value_name = "NAME")]
    proc_name: Option<String>,
    /// stacks: only this thread (hex)
    #[arg(long, value_name = "0xT")]
    thread: Option<String>,
    /// stacks: the slide (hex) instead of the one found per boot
    #[arg(long, value_name = "HEX")]
    slide: Option<String>,
    /// diff: how many words of a line make its kind
    #[arg(long, value_name = "N", default_value_t = 6)]
    words: usize,
    /// stacks: the folder that holds dyld_shared_cache_arm64e
    #[arg(long, value_name = "DIR")]
    dsc: Option<PathBuf>,
    /// stacks: the folder of `oneios-tool sym`'s index
    #[arg(long, value_name = "DIR")]
    index: Option<PathBuf>,
    /// stacks, panic: the kernel collection that ran (kernel.kc)
    #[arg(long, value_name = "PATH")]
    kc: Option<PathBuf>,
    /// stacks, panic: the unprelinked kernel it was made from (xnu.macho)
    #[arg(long, value_name = "PATH")]
    kernel: Option<PathBuf>,
    /// stacks: print the addresses only
    #[arg(long = "no-sym")]
    no_sym: bool,
    /// stacks: only the summary
    #[arg(long)]
    summary: bool,
    /// diff: every kind, not only the first ones; summary: every boot, not only the last
    #[arg(long)]
    all: bool,
    /// summary: the rows from log second T, or (+T) T seconds after the boot's start
    #[arg(long, value_name = "T", allow_hyphen_values = true)]
    since: Option<String>,
    /// summary: the rows of the boot's last S seconds
    #[arg(long, value_name = "S")]
    last: Option<f64>,
    /// The tables as JSON
    #[arg(long, overrides_with = "csv")]
    json: bool,
    /// The tables as CSV
    #[arg(long, overrides_with = "json")]
    csv: bool,
}

#[derive(clap::Args, Debug)]
pub struct RedactArgs {
    /// The logs or bundle folders to redact (walked recursively)
    #[arg(value_name = "IN")]
    inputs: Vec<PathBuf>,
    /// The folder the redacted tree and its manifest are written to
    #[arg(long, value_name = "DIR", default_value = "redacted")]
    out: PathBuf,
    /// Rescan the output and exit non-zero with file:line when a known identifier survived
    #[arg(long)]
    check: bool,
}

#[derive(clap::Parser)]
#[command(name = "oneios-tool log", args_override_self = true, after_help = USAGE)]
struct Standalone {
    #[command(subcommand)]
    command: Command,
}

/// Run `oneios-tool log ARGS...`; `args` are the arguments after the tool's name. Returns the exit status.
pub fn run(args: &[String]) -> i32 {
    match <Standalone as clap::Parser>::try_parse_from(std::iter::once("log".to_string()).chain(args.iter().cloned())) {
        Ok(parsed) => main(parsed.command),
        Err(e) => {
            let _ = e.print();
            refused(&e)
        }
    }
}

/// The exit status of a command line clap refused: 2 for no subcommand, 1 for anything else wrong, 0 for --help.
pub fn refused(e: &clap::Error) -> i32 {
    use clap::error::ErrorKind::*;
    match e.kind() {
        DisplayHelp | DisplayVersion => 0,
        DisplayHelpOnMissingArgumentOrSubcommand | MissingSubcommand => 2,
        _ => 1,
    }
}

/// Run a parsed command (oneios-tool's main parses it); the exit status.
pub fn main(command: Command) -> i32 {
    match run_command(command, Locate::from_env(), &mut std::io::stderr()) {
        Ok(text) => {
            let stdout = std::io::stdout();
            let mut out = stdout.lock();
            // A closed pipe (`| head`) is not an error.
            let _ = out.write_all(text.as_bytes());
            let _ = out.flush();
            0
        }
        Err(e) => {
            eprintln!("oneios-tool log: {e:#}");
            1
        }
    }
}

struct Args {
    paths: Vec<PathBuf>,
    kernel: oneios_ksym::Locate,
    proc_name: Option<String>,
    thread: Option<u64>,
    slide: Option<u64>,
    no_sym: bool,
    summary: bool,
    words: usize,
    all: bool,
    window: summary::Window,
    format: Format,
}

/// `--since` and `--last` as a window.
fn window(since: Option<&str>, last: Option<f64>) -> Result<summary::Window> {
    let mut w = match since {
        Some(text) => summary::Window::parse_since(text).ok_or_else(|| {
            anyhow!("--since takes seconds (4900) or seconds after the boot's start (+120): {text:?}")
        })?,
        None => summary::Window::default(),
    };
    if let Some(s) = last {
        if !s.is_finite() || s < 0.0 {
            bail!("--last takes a count of seconds: {s}");
        }
        w.last = Some(s);
    }
    Ok(w)
}

fn options(o: Opts, loc: &mut Locate) -> Result<Args> {
    let hex = |text: &str| {
        u64::from_str_radix(text.trim_start_matches("0x").trim_start_matches("0X"), 16)
            .map_err(|_| anyhow!("not a hex number: {text:?}"))
    };
    if o.dsc.is_some() {
        loc.dsc = o.dsc;
    }
    if o.index.is_some() {
        loc.index_parent = o.index;
    }
    let mut kernel = oneios_ksym::Locate::from_env();
    if o.kc.is_some() {
        kernel.kc = o.kc;
    }
    if o.kernel.is_some() {
        kernel.kernel = o.kernel;
    }
    Ok(Args {
        paths: o.paths,
        kernel,
        proc_name: o.proc_name,
        thread: o.thread.as_deref().map(hex).transpose()?,
        slide: o.slide.as_deref().map(hex).transpose()?,
        no_sym: o.no_sym,
        summary: o.summary,
        words: o.words,
        all: o.all,
        window: window(o.since.as_deref(), o.last)?,
        format: if o.csv {
            Format::Csv
        } else if o.json {
            Format::Json
        } else {
            Format::Text
        },
    })
}

/// The command's whole output for a command line (the tests call this).
pub fn run_inner(args: &[String], loc: Locate, err: &mut dyn Write) -> Result<String> {
    let parsed =
        <Standalone as clap::Parser>::try_parse_from(std::iter::once("log".to_string()).chain(args.iter().cloned()))
            .map_err(|e| anyhow!("{}", e.to_string().trim_end()))?;
    run_command(parsed.command, loc, err)
}

/// The kernel panics of a log, named in the kernel collection and its unprelinked kernel (`oneios-ksym`). `None`:
/// the log has none.
fn kernel_panics(path: &Path, loc: &oneios_ksym::Locate, err: &mut dyn Write) -> Result<Option<String>> {
    let bytes = std::fs::read(path).map_err(|e| anyhow!("{}: {e}", path.display()))?;
    Ok(oneios_ksym::panics_report(&String::from_utf8_lossy(&bytes), &path.display().to_string(), loc, None, err))
}

/// The command's whole output.
fn run_command(command: Command, mut loc: Locate, err: &mut dyn Write) -> Result<String> {
    let (command, opts) = match command {
        Command::Redact(a) => return redact::run(&a.inputs, &a.out, a.check, err),
        Command::Bundle(a) => return bundle::cli(&a),
        Command::Stacks(o) => ("stacks", o),
        Command::Panic(o) => ("panic", o),
        Command::Timeline(o) => ("timeline", o),
        Command::Summary(o) => ("summary", o),
        Command::Diff(o) => ("diff", o),
        Command::Gpu(o) => ("gpu", o),
        Command::Cpu(o) => ("cpu", o),
        Command::Display(o) => ("display", o),
        Command::Perf(o) => ("perf", o),
        Command::Thermal(o) => ("thermal", o),
        Command::Pen(o) => ("pen", o),
    };
    let a = options(opts, &mut loc)?;
    let wanted = if command == "diff" { 2 } else { 1 };
    if a.paths.len() != wanted {
        bail!("{command} takes {wanted} log file(s), {} given\n{USAGE}", a.paths.len());
    }
    let load = |path: &Path| parse::load(path);
    match command {
        "stacks" => {
            let log = load(&a.paths[0])?;
            let index = if a.no_sym {
                None
            } else {
                match oneios_sym::open_index(&loc, err) {
                    Ok(index) => Some(index),
                    Err(e) => {
                        let _ = writeln!(err, "oneios-tool log: addresses are not named: {e:#}");
                        None
                    }
                }
            };
            let o =
                stacks::Options { proc_name: a.proc_name, thread: a.thread, slide: a.slide, summary_only: a.summary };
            let mut text = stacks::report(&log, index.as_ref(), &o);
            if !a.no_sym {
                if let Some(panics) = kernel_panics(&a.paths[0], &a.kernel, err)? {
                    text.push_str("\n== kernel panics (oneios-tool sym kernel) ==\n");
                    text.push_str(&panics);
                }
            }
            Ok(text)
        }
        "panic" => match kernel_panics(&a.paths[0], &a.kernel, err)? {
            Some(panics) => Ok(panics),
            None => Ok(format!("{}: no kernel panic (no `panic(cpu N caller 0x...)` line)\n", a.paths[0].display())),
        },
        "timeline" => Ok(timeline::report(&load(&a.paths[0])?)),
        "summary" => match a.format {
            Format::Json => {
                let bytes = std::fs::read(&a.paths[0]).map_err(|e| anyhow!("{}: {e}", a.paths[0].display()))?;
                let text = String::from_utf8_lossy(&bytes);
                let s = app_summary::summarize(text.lines(), true);
                let mut out = serde_json::to_string_pretty(&s.to_json())?;
                out.push('\n');
                Ok(out)
            }
            _ => Ok(summary::report(&load(&a.paths[0])?, a.window, a.all)),
        },
        "diff" => {
            let (first, second) = rayon::join(|| load(&a.paths[0]), || load(&a.paths[1]));
            Ok(diff::report(&first?, &second?, a.words, a.all))
        }
        "gpu" | "cpu" | "display" | "perf" | "thermal" | "pen" => {
            let log = load(&a.paths[0])?;
            let (tables, notes) = match command {
                "gpu" => reports::gpu(&log),
                "cpu" => reports::cpu(&log),
                "display" => reports::display(&log),
                "pen" => reports::pen(&log),
                "thermal" => reports::thermal(&log),
                _ => reports::perf(&log),
            };
            Ok(table::render(&tables, &notes, a.format))
        }
        other => bail!("unknown command {other:?}\n{USAGE}"),
    }
}
