//! `oneios-tool phone log`: the session's logs from the phone, by name (no listing of a folder on the phone), with
//! filters, a live follow that survives adb dropping, and a saved copy. Also the boot's markers, which `cycle`
//! watches. Runs beside a session: it only reads.

use crate::adb::{Adb, STAGE};
use anyhow::{anyhow, bail, Context, Result};
pub use oneios_common::logs::{rel_path_of, treble_alt_rel, EXTRA_TREBLE_LOGS, FILES};
use regex::Regex;
use std::io::{BufRead, BufReader, Write};
use std::sync::atomic::{AtomicBool, AtomicI32, Ordering};
use std::time::{Duration, Instant};

/// The file on the phone for `--file NAME`: one of FILES, a named Treble `logs/*.log`, or `logs/xnuhost-<epoch>.log`.
pub fn path_of(name: &str) -> Result<String> {
    Ok(format!("{STAGE}/{}", rel_path_of(name)?))
}

/// Pick between a primary OneOS path and a Treble fallback path given their `(exists, mtime)` pairs.
/// Primary wins on tie so Samsung/OneOS behavior is unchanged.
fn pick_newer_rel<'a>(primary: &'a str, primary_mtime: Option<u64>, alt: &'a str, alt_mtime: Option<u64>) -> &'a str {
    match (primary_mtime, alt_mtime) {
        (Some(p), Some(a)) if a > p => alt,
        (None, Some(_)) => alt,
        _ => primary,
    }
}

/// Resolve `--file NAME` on the live phone: checks both the OneOS path and the Treble `logs/` fallback
/// for `xnuhost` and `display`, picking whichever exists and is newer.
pub fn resolve_path(adb: &Adb, name: &str) -> Result<String> {
    let primary = rel_path_of(name)?;
    let Some(alt) = treble_alt_rel(name) else {
        return Ok(format!("{STAGE}/{primary}"));
    };
    let script = format!(
        "printf 'P %s\\n' \"$(stat -c '%Y' {STAGE}/{primary} 2>/dev/null || echo missing)\"; \
         printf 'A %s\\n' \"$(stat -c '%Y' {STAGE}/{alt} 2>/dev/null || echo missing)\"\n"
    );
    let out = adb.root_ok(&script, "locating the log file")?;
    let parse_mt = |tag: &str| out.lines().find_map(|l| l.strip_prefix(tag)).and_then(|v| v.trim().parse::<u64>().ok());
    let chosen = pick_newer_rel(&primary, parse_mt("P "), alt, parse_mt("A "));
    Ok(format!("{STAGE}/{chosen}"))
}

// ---------------------------------------------------------------- Ctrl-C

static STOP: AtomicBool = AtomicBool::new(false);
static CHILD: AtomicI32 = AtomicI32::new(0);

extern "C" fn on_signal(_: libc::c_int) {
    STOP.store(true, Ordering::SeqCst);
    let child = CHILD.load(Ordering::SeqCst);
    if child > 0 {
        // Safety: kill is async-signal-safe; the pid is our own child's (0 once it is reaped).
        unsafe { libc::kill(child, libc::SIGTERM) };
    }
}

/// From now on Ctrl-C (and SIGTERM) only sets a flag and ends the adb child that is being read: the loops here
/// and in `cycle` see the flag and finish cleanly (the saved file is whole, the way back is taken).
/// A guest panic line whose `panic(` lost its first letters in the console (`anic(cpu 0 caller 0x...`), as
/// `oneios_common::panic_head` reads it: after xnuhost's `] guest ` frame.
fn guest_panic(line: &str) -> bool {
    line.find("] guest ").is_some_and(|at| oneios_common::panic_head(&line[at + "] guest ".len()..]).is_some())
}

pub fn catch_stop() {
    // Safety: the handler only stores to atomics and calls kill.
    unsafe {
        libc::signal(libc::SIGINT, on_signal as *const () as libc::sighandler_t);
        libc::signal(libc::SIGTERM, on_signal as *const () as libc::sighandler_t);
    }
}

pub fn stopped() -> bool {
    STOP.load(Ordering::SeqCst)
}

/// Sleep, in short steps, until the time is over or Ctrl-C came; true when it came.
pub fn sleep_or_stop(time: Duration) -> bool {
    let end = Instant::now() + time;
    while Instant::now() < end && !stopped() {
        std::thread::sleep(Duration::from_millis(100));
    }
    stopped()
}

// ---------------------------------------------------------------- filters

/// The named filters: the prefixes of docs/booter.md, docs/hardware.md, docs/gpu.md and the hosted patches' README.
pub const NAMED: [(&str, &str); 7] = [
    (
        "panic",
        r"panic\(|\] guest +(anic|nic|ic|c)?\(cpu [0-9]+ caller 0x|guest panic: |xnuhost !!|xnuhost E |kernel fault|sheng-exc|sheng-exit|crashed: |killed\] exiting|stopping: |xnuhost I exit ",
    ),
    ("display", r"oneios-display|sheng-vsync|ONEIOS BACKLIGHT|oneios-swap|ONEIOS ALS|displayctl|brightctl"),
    ("gpu", r"oneios-gpu|sheng-gpu|oneios-adreno|kgsl"),
    ("wifi", r"ONEIOS WIFI|oneios-wifi|sheng-wifi|oneios-net|wifictl"),
    (
        "hid",
        r"oneios-hid|ONEIOS HAPTIC|oneios-haptic|ONEIOS VIBRATOR|oneios-actuator|xnuhost . haptics: |DroidVMAudio: ",
    ),
    (
        "mem",
        r"oneios-swap|oneios-fault-around|oneios-gpu-memory|memorystatus|jetsam|vm_pageout|low swap|Too many corpses",
    ),
    // The S Pen (docs/hardware.md 7f): xnuhost's `pen:` lines, the guest's pen device and HID service, the virtio-input count.
    ("pen", r"xnuhost . pen: |oneios-hid: pen: |droidvm input /arm-io/input-1|oneios-hid: virtio-input: "),
];

/// The stages of a boot in the order oneos/interface.md section 8 gives them, each with what its first line holds.
const STAGES: [(&str, &str); 9] = [
    ("xnuhost", "xnuhost I xnuhost: session ABI"),
    ("kernel", "cpu0: entering the kernel at"),
    ("darwin", "Darwin Kernel Version"),
    ("bsd-root", "BSD root: "),
    ("init", "load_init_program: attempting to load"),
    ("launchd", "com.apple.xpc.launchd|"),
    ("backboardd", "backboardd["),
    ("SpringBoard", "SpringBoard["),
    ("ready", "xnuhost I guest ready: first frame"),
];

/// What a log line means for the boot.
#[derive(Clone, Debug, PartialEq)]
pub enum Mark {
    /// A stage reached for the first time (its name), or reached again after a restart in place.
    Stage(&'static str),
    Panic,
    /// `stopping:`, `exit N`, a restart, a host fault: the session is ending or started over.
    End,
}

/// Finds the markers in a log as it comes: a stage counts once per boot.
#[derive(Default)]
pub struct Markers {
    seen: [bool; 9],
    pub found: Vec<(Mark, String)>,
}

impl Markers {
    pub fn line(&mut self, line: &str) -> Option<Mark> {
        let mark = if line.contains("panic(cpu") || guest_panic(line) {
            Some(Mark::Panic)
        } else if line.contains("xnuhost I stopping: ")
            || line.contains("xnuhost I exit ")
            || line.contains("the guest asked for a restart")
            || line.contains("xnuhost !! ")
            || line.contains("without getting ready")
        {
            Some(Mark::End)
        } else {
            let at = STAGES.iter().position(|(_, text)| {
                line.contains(text) || (*text == "SpringBoard[" && line.contains("crashed: SpringBoard."))
            })?;
            if at == 0 {
                // a new boot (also after a restart in place): every stage counts again
                self.seen = [false; 9];
            }
            if self.seen[at] {
                return None;
            }
            self.seen[at] = true;
            Some(Mark::Stage(STAGES[at].0))
        };
        if let Some(mark) = &mark {
            self.found.push((mark.clone(), line.to_string()));
        }
        mark
    }
    pub fn ready(&self) -> bool {
        self.seen[8]
    }
}

/// The seconds a line's `[seconds.millis]` stamp names.
fn stamp(line: &str) -> Option<f64> {
    line.strip_prefix('[')?.split_once(']')?.0.trim().parse().ok()
}

/// The UTC timestamp prefix (`YYYY-MM-DD HH:MM:SS[.ffffff]`) at the start of an `ioslog` line.
fn utc_stamp(line: &str) -> Option<&str> {
    let b = line.as_bytes();
    if b.len() < 19 {
        return None;
    }
    let ok = b[4] == b'-'
        && b[7] == b'-'
        && b[10] == b' '
        && b[13] == b':'
        && b[16] == b':'
        && [0, 1, 2, 3, 5, 6, 8, 9, 11, 12, 14, 15, 17, 18].iter().all(|&i| b[i].is_ascii_digit());
    if !ok {
        return None;
    }
    let rest = &line[19..];
    let frac_end = rest.find(|c: char| c != '.' && !c.is_ascii_digit()).unwrap_or(rest.len());
    Some(&line[..19 + frac_end])
}

pub struct Filter {
    any: Vec<Regex>,
    markers: Option<Markers>,
    since: Option<f64>,
    since_utc: Option<String>,
    /// whether the last stamped line was at or after `since` (lines without a stamp follow it)
    after: bool,
}

impl Filter {
    pub fn new(grep: &[String], named: &[&str], markers: bool, since: Option<f64>) -> Result<Filter> {
        let mut any = Vec::new();
        for pattern in grep {
            any.push(Regex::new(pattern).map_err(|e| anyhow!("--grep {pattern}: {e}"))?);
        }
        for name in named {
            let (_, pattern) = NAMED.iter().find(|(n, _)| n == name).expect("a named filter");
            any.push(Regex::new(pattern).expect("a fixed pattern"));
        }
        Ok(Filter { any, markers: markers.then(Markers::default), since, since_utc: None, after: since.is_none() })
    }

    /// Filter lines by a UTC timestamp (`"YYYY-MM-DD HH:MM:SS"` or RFC 3339 `2026-12-06T03:15:00Z`) for `ioslog`.
    pub fn with_since_utc(mut self, since: Option<&str>) -> Result<Filter> {
        let Some(raw) = since else { return Ok(self) };
        let norm = raw.trim().replace('T', " ");
        let norm = norm.strip_suffix('Z').or_else(|| norm.strip_suffix('z')).unwrap_or(&norm);
        let b = norm.as_bytes();
        let valid = b.len() >= 16
            && b[4] == b'-'
            && b[7] == b'-'
            && b[10] == b' '
            && b[13] == b':'
            && [0, 1, 2, 3, 5, 6, 8, 9, 11, 12, 14, 15].iter().all(|&i| b[i].is_ascii_digit());
        if !valid {
            bail!("--since {raw}: expected SECONDS or UTC time (\"2026-12-06 03:15:00\" or 2026-12-06T03:15:00Z)");
        }
        self.since_utc = Some(norm.to_string());
        self.after = false;
        Ok(self)
    }

    /// Is this line printed: after `--since`, and matching any filter given (every line when none is).
    pub fn takes(&mut self, line: &str) -> bool {
        if let (Some(since), Some(t)) = (self.since, stamp(line)) {
            self.after = t >= since;
        } else if let (Some(since_utc), Some(ts)) = (&self.since_utc, utc_stamp(line)) {
            self.after = ts >= since_utc.as_str();
        }
        // the markers see every line, so that a stage counts once even when its first line is before --since
        let marked = self.markers.as_mut().is_some_and(|m| m.line(line).is_some());
        if !self.after {
            return false;
        }
        if self.any.is_empty() && self.markers.is_none() {
            return true;
        }
        marked || self.any.iter().any(|r| r.is_match(line))
    }
}

// ---------------------------------------------------------------- reading

pub struct Options {
    pub file: String,
    pub tail: Option<u64>,
    pub follow: bool,
    pub save: Option<String>,
    pub analyze: bool,
}

/// `--list`: each named file with its size and the time of its last change (checking Treble `logs/` fallbacks
/// when the OneOS `session/` or `control/` path is absent or older), plus earlier sessions' logs.
pub fn list(adb: &Adb) -> Result<()> {
    adb.need_root()?;
    let mut script = String::new();
    for (name, primary, _) in FILES {
        if let Some(alt) = treble_alt_rel(name) {
            script += &format!(
                "p=$(stat -c '%s %Y' {STAGE}/{primary} 2>/dev/null || echo missing); \
                 a=$(stat -c '%s %Y' {STAGE}/{alt} 2>/dev/null || echo missing); \
                 if [ \"$p\" != missing ] && [ \"$a\" != missing ]; then \
                   pt=$(echo \"$p\" | cut -d' ' -f2); at=$(echo \"$a\" | cut -d' ' -f2); \
                   if [ \"$at\" -gt \"$pt\" ]; then echo \"{name} {alt} $a\"; else echo \"{name} {primary} $p\"; fi; \
                 elif [ \"$p\" != missing ]; then echo \"{name} {primary} $p\"; \
                 elif [ \"$a\" != missing ]; then echo \"{name} {alt} $a\"; \
                 else echo \"{name} {primary} missing\"; fi\n"
            );
        } else {
            script += &format!(
                "echo \"{name} {primary} $(stat -c '%s %Y' {STAGE}/{primary} 2>/dev/null || echo missing)\"\n"
            );
        }
    }
    for extra in ["logs/xnuhost.prev.log", "logs/xnuhost-prev.log", "logs/ioslog.prev.log", "logs/display-prev.log"] {
        script += &format!(
            "if [ -f {STAGE}/{extra} ]; then echo \"@@EXTRA {extra} $(stat -c '%s %Y' {STAGE}/{extra} 2>/dev/null || echo 0 0)\"; fi\n"
        );
    }
    let out = adb.root_ok(&script, "reading the logs' sizes")?;
    let mut file_lines = out.lines().filter(|l| !l.starts_with("@@EXTRA "));
    for (_, _, what) in FILES {
        let line = file_lines.next().unwrap_or("");
        let mut words = line.split_whitespace();
        let name = words.next().unwrap_or("?");
        let path = words.next().unwrap_or("?");
        match (words.next(), words.next()) {
            (Some(size), Some(time)) if size != "missing" => {
                println!("{name:11} {size:>10} bytes  changed {time}  {path}: {what}");
            }
            _ => println!("{name:11} {:>10}        {path}: {what}", "missing"),
        }
    }
    for line in out.lines().filter_map(|l| l.strip_prefix("@@EXTRA ")) {
        let mut words = line.split_whitespace();
        if let (Some(path), Some(size), Some(time)) = (words.next(), words.next(), words.next()) {
            println!("{path:23} {size:>10} bytes  changed {time}  previous Treble/standalone log");
        }
    }
    let r =
        adb.root(&format!("if [ -f {STAGE}/bin/oneios_root.sh ]; then sh {STAGE}/bin/oneios_root.sh logs; fi\n"))?;
    for line in r.out.lines().filter(|l| l.starts_with("@@RESULT log ")) {
        println!("{line}");
    }
    Ok(())
}

/// Where `--save-auto` writes: out/session-logs/DATE/live-HHMMSS.log under `root`.
pub fn auto_save_path(root: &std::path::Path) -> String {
    let (date, time) = crate::cycle::local_date_time();
    root.join("out/session-logs").join(date).join(format!("live-{time}.log")).display().to_string()
}

struct Sink {
    filter: Filter,
    save: Option<std::fs::File>,
    lines: u64,
}

impl Sink {
    fn line(&mut self, line: &str) -> Result<()> {
        self.lines += 1;
        if let Some(f) = &mut self.save {
            writeln!(f, "{line}").context("writing the saved log")?;
        }
        if self.filter.takes(line) {
            let mut out = std::io::stdout().lock();
            // a closed pipe (| head) ends the follow like Ctrl-C
            if writeln!(out, "{line}").and_then(|_| out.flush()).is_err() {
                STOP.store(true, Ordering::SeqCst);
            }
        }
        Ok(())
    }
}

/// Read what one adb command prints, line by line; returns how it ended.
fn stream(adb: &Adb, cmd: &str, sink: &mut Sink) -> Result<bool> {
    let mut child = adb.exec_out(cmd)?;
    CHILD.store(child.id() as i32, Ordering::SeqCst);
    let mut reader = BufReader::new(child.stdout.take().expect("piped"));
    let mut raw = Vec::new();
    let mut result = Ok(());
    loop {
        raw.clear();
        match reader.read_until(b'\n', &mut raw) {
            Ok(0) => break,
            Ok(_) => {
                // a line without its end is cut off (adb dropped): it comes again whole after the reconnect
                if raw.last() != Some(&b'\n') {
                    break;
                }
                let text = String::from_utf8_lossy(&raw);
                result = sink.line(text.trim_end_matches(['\n', '\r']));
                if result.is_err() || stopped() {
                    break;
                }
            }
            Err(_) => break,
        }
    }
    if stopped() || result.is_err() {
        let _ = child.kill();
    }
    let status = child.wait();
    CHILD.store(0, Ordering::SeqCst);
    result?;
    Ok(status.map(|s| s.success()).unwrap_or(false))
}

/// What a look at the followed file found: its inode, change time (`stat %Z`), lines and first line.
#[derive(Clone, Debug, Default, PartialEq)]
struct Seen {
    inode: u64,
    ctime: u64,
    lines: u64,
    first: String,
}

/// One look at the followed file (one root script, the named files only): the file, or None when it is not there;
/// with `switch`, the phone's second of the last switch (switch.log's last `epoch` line).
fn look_at(adb: &Adb, path: &str, switch: bool) -> Result<(Option<Seen>, Option<u64>)> {
    let mut script = format!("if [ -f {path} ]; then echo \"file $(stat -c '%i %Z' {path}) $(wc -l < {path})\"; echo \"first $(head -n 1 {path})\"; else echo missing; fi\n");
    if switch {
        script += &format!("echo \"switch $(grep epoch {STAGE}/switch.log 2>/dev/null | tail -n 1)\"\n");
    }
    Ok(parse_look(&adb.root_ok(&script, "looking at the log")?))
}

fn parse_look(out: &str) -> (Option<Seen>, Option<u64>) {
    let mut seen = None;
    let mut epoch = None;
    for line in out.lines() {
        if let Some(rest) = line.strip_prefix("file ") {
            let n: Vec<u64> = rest.split_whitespace().filter_map(|w| w.parse().ok()).collect();
            if n.len() == 3 {
                seen = Some(Seen { inode: n[0], ctime: n[1], lines: n[2], first: String::new() });
            }
        } else if let (Some(rest), Some(s)) = (line.strip_prefix("first "), seen.as_mut()) {
            s.first = rest.to_string();
        } else if let Some(rest) = line.strip_prefix("switch ") {
            epoch = rest.split_whitespace().skip_while(|w| *w != "epoch").nth(1).and_then(|e| e.parse().ok());
        }
    }
    (seen, epoch)
}

/// Is `now` the file that was being read (`was`, of which `read` lines came): the same inode, the same first line
/// once both have one, and not fewer lines than were read. A session's log is replaced, not truncated: another
/// inode is another file even when its first line reads the same (a new log's first line often does).
fn same_file(was: &Seen, now: &Seen, read: u64) -> bool {
    was.inode == now.inode
        && (was.first.is_empty() || now.first.is_empty() || was.first == now.first)
        && now.lines >= read
}

/// After a switch only a log changed at or after it counts: the switch replaces session/xnuhost.log only about
/// 40 s in, and until then the file there is the last session's (the cycle's watch keeps the same rule).
fn before_switch(now: &Seen, switch: Option<u64>) -> bool {
    switch.is_some_and(|epoch| now.ctime < epoch)
}

/// `--follow`: `tail -n +K -f` on the file (its descriptor: when the file is replaced the stream would go on with
/// the old one, so a watcher looks at the file every 2 s and ends the stream when it was replaced). When adb drops,
/// or the stream ends, it carries on after the last whole line read when the file is the same one; a new file is
/// read from its start; a session's log older than the last switch is waited out.
fn follow(adb: &Adb, name: &str, path: &str, tail: Option<u64>, sink: &mut Sink) -> Result<()> {
    // Only apply OneOS switch.log epoch gating when following OneOS's `session/xnuhost.log` or `session/ioslog.log`
    // (Treble standalone writes `logs/*.log` without a OneOS `switch.log`).
    let session_log = (name == "xnuhost" && path.ends_with("/session/xnuhost.log"))
        || (name == "ioslog" && path.ends_with("/session/ioslog.log"));
    let mut current: Option<Seen> = None;
    let mut read = 0u64;
    let mut drops = 0u64;
    let mut said_wait = false;
    let mut said_missing = false;
    while !stopped() {
        let (now, switch) = match look_at(adb, path, session_log) {
            Ok(look) => look,
            Err(e) => {
                drops += 1;
                eprintln!("phone log: {e:#}; looking again");
                if sleep_or_stop(Duration::from_secs(drops.min(5))) {
                    break;
                }
                continue;
            }
        };
        let Some(now) = now else {
            if !said_missing {
                eprintln!("phone log: {path} is not there (yet); waiting for it");
                said_missing = true;
            }
            if sleep_or_stop(Duration::from_secs(2)) {
                break;
            }
            continue;
        };
        said_missing = false;
        match current.as_mut() {
            Some(was) if same_file(was, &now, read) => {
                if was.first.is_empty() {
                    was.first = now.first.clone();
                }
            }
            _ => {
                if before_switch(&now, switch) {
                    if !said_wait {
                        eprintln!(
                            "phone log: {path} was last changed before the switch at {} (phone time {}): it is the last session's log; waiting for this session's (the switch replaces it about 40 s in)",
                            switch.unwrap_or(0),
                            now.ctime
                        );
                        said_wait = true;
                    }
                    if sleep_or_stop(Duration::from_secs(2)) {
                        break;
                    }
                    continue;
                }
                read = match current {
                    Some(_) => {
                        eprintln!(
                            "phone log: {path} is a new file (another inode or first line); reading it from its start"
                        );
                        0
                    }
                    None => tail.map(|n| now.lines.saturating_sub(n)).unwrap_or(0),
                };
                current = Some(now);
            }
        }
        let following = current.clone().expect("a file is followed here");
        let before = sink.lines;
        let replaced = AtomicBool::new(false);
        let done = AtomicBool::new(false);
        let clean = std::thread::scope(|scope| {
            scope.spawn(|| watch_replaced(adb, path, &following, &done, &replaced));
            let r = stream(adb, &adb.root_cmd(&format!("tail -n +{} -f {path}", read + 1)), sink);
            done.store(true, Ordering::SeqCst);
            r
        })?;
        read += sink.lines - before;
        if stopped() {
            break;
        }
        if replaced.load(Ordering::SeqCst) {
            eprintln!("phone log: {path} was replaced after {} lines; reading the new one", sink.lines);
            drops = 0;
            continue;
        }
        drops = if sink.lines > before { 1 } else { drops + 1 };
        eprintln!(
            "phone log: adb {} after {} lines; connecting again",
            if clean { "ended" } else { "dropped" },
            sink.lines
        );
        if sleep_or_stop(Duration::from_secs(drops.min(5))) {
            break;
        }
    }
    eprintln!("phone log: stopped after {} lines", sink.lines);
    Ok(())
}

/// While a stream reads `was`: every 2 s a look at the file; when it is another one (or gone), the stream is
/// ended. A look that fails (adb dropping) is not an answer.
fn watch_replaced(adb: &Adb, path: &str, was: &Seen, done: &AtomicBool, replaced: &AtomicBool) {
    loop {
        let end = Instant::now() + Duration::from_secs(2);
        while Instant::now() < end {
            if done.load(Ordering::SeqCst) || stopped() {
                return;
            }
            std::thread::sleep(Duration::from_millis(100));
        }
        if !replaced.load(Ordering::SeqCst) {
            match look_at(adb, path, false) {
                Ok((Some(now), _)) if same_file(was, &now, 0) => continue,
                Ok(_) => replaced.store(true, Ordering::SeqCst),
                Err(_) => continue,
            }
        }
        let child = CHILD.load(Ordering::SeqCst);
        if child > 0 {
            // Safety: the pid is our own adb child's, being read by stream()
            unsafe { libc::kill(child, libc::SIGTERM) };
        }
    }
}

pub fn log(adb: &Adb, o: &Options, filter: Filter) -> Result<()> {
    adb.need_root()?;
    // one of the fixed names (auto-resolving OneOS session/ vs Treble logs/), or logs/xnuhost-<digits>.log:
    // nothing arbitrary reaches the phone's shell
    let path = resolve_path(adb, &o.file)?;
    let save = match &o.save {
        Some(p) => {
            if let Some(dir) = std::path::Path::new(p).parent().filter(|d| !d.as_os_str().is_empty()) {
                std::fs::create_dir_all(dir).with_context(|| dir.display().to_string())?;
            }
            Some(std::fs::File::create(p).with_context(|| p.clone())?)
        }
        None => None,
    };
    let mut sink = Sink { filter, save, lines: 0 };
    catch_stop();
    if !o.follow {
        let cmd = match o.tail {
            Some(n) => adb.root_cmd(&format!("tail -n {n} {path}")),
            None => adb.root_cmd(&format!("cat {path}")),
        };
        if !stream(adb, &cmd, &mut sink)? && !stopped() {
            bail!("reading {path} failed (phone log --list shows which logs are there)");
        }
    } else {
        follow(adb, &o.file, &path, o.tail, &mut sink)?;
    }
    drop(sink.save.take());
    if let Some(p) = &o.save {
        eprintln!("phone log: saved {} lines to {p}", sink.lines);
    }
    if o.analyze {
        analyze(o.save.as_deref().expect("--analyze saves the log"))?;
    }
    Ok(())
}

/// `--analyze`: the saved log through `oneios-tool log`: the timeline, and the threads' stacks named through the
/// `sym` index when one was built (out/dsc-index/latest, or ONEIOS_DSC_INDEX).
pub fn analyze(saved: &str) -> Result<()> {
    println!("--- oneios-tool log timeline {saved}");
    let status = oneios_log::run(&["timeline".to_string(), saved.to_string()]);
    let index =
        std::env::var("ONEIOS_DSC_INDEX").ok().filter(|d| !d.is_empty()).map(std::path::PathBuf::from).or_else(|| {
            let root = crate::cycle::repo_root().ok()?;
            [root.join("out/dsc-index/latest"), crate::cycle::main_checkout(&root).join("out/dsc-index/latest")]
                .into_iter()
                .find(|p| p.exists())
        });
    match index.filter(|p| p.exists()) {
        Some(dir) => {
            println!("--- oneios-tool log stacks {saved} --summary (the sym index: {})", dir.display());
            oneios_log::run(&[
                "stacks".to_string(),
                saved.to_string(),
                "--summary".to_string(),
                "--index".to_string(),
                dir.display().to_string(),
            ]);
        }
        None => println!("--- no sym index (oneios-tool sym index builds one): the stacks are not named"),
    }
    if status != 0 {
        bail!("oneios-tool log timeline ended with status {status}");
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn markers_count_a_stage_once_per_boot() {
        let mut m = Markers::default();
        let lines = [
            "[    0.001] xnuhost I xnuhost: session ABI 1",
            "[    0.500] xnuhost I cpu0: entering the kernel at 0x1",
            "[    9.000] guest     backboardd[66]: a",
            "[    9.100] guest     backboardd[66]: b",
            "[   20.000] xnuhost I guest ready: first frame",
            "[   21.000] guest     panic(cpu 0 caller 0x1): x",
            "[   21.100] xnuhost I the guest asked for a restart: starting again",
            "[   21.200] xnuhost I xnuhost: session ABI 1",
            "[   30.000] guest     backboardd[70]: c",
        ];
        let marks: Vec<Option<Mark>> = lines.iter().map(|l| m.line(l)).collect();
        assert_eq!(marks[0], Some(Mark::Stage("xnuhost")));
        assert_eq!(marks[2], Some(Mark::Stage("backboardd")));
        assert_eq!(marks[3], None);
        assert_eq!(marks[4], Some(Mark::Stage("ready")));
        assert_eq!(marks[5], Some(Mark::Panic));
        assert_eq!(marks[6], Some(Mark::End));
        assert_eq!(marks[8], Some(Mark::Stage("backboardd")));
        assert!(!m.ready());
        // A panic whose `p` the console lost (the phone, 2026-11-23) is a panic too; running text is not.
        assert_eq!(m.line("[ 24469.789] guest     anic(cpu 0 caller 0xfffffff00ade5440): DebuggerXCallEnter>Debugger synch pending on cpu 1"), Some(Mark::Panic));
        assert!(!guest_panic("[ 1.0] guest     the mechanic(cpu 0 caller 0x1)"));
        let filter = Regex::new(NAMED.iter().find(|(n, _)| *n == "panic").map(|(_, r)| *r).unwrap_or("")).unwrap();
        assert!(filter.is_match("[ 24469.789] guest     anic(cpu 0 caller 0xfffffff00ade5440): x"));
    }

    #[test]
    fn filters() {
        let mut f = Filter::new(&["touch (down|up)".to_string()], &["gpu"], false, Some(5.0)).unwrap();
        assert!(!f.takes("[    1.000] guest     oneios-gpu-report: early"));
        assert!(!f.takes("a line with no stamp, before"));
        assert!(f.takes("[    5.000] guest     oneios-gpu-report: 600 frames"));
        assert!(f.takes("[    6.000] guest     oneios-hid: touch down 1 2"));
        assert!(!f.takes("[    7.000] guest     oneios-hid: move"));
        // --pen: the S Pen's lines on both sides (docs/hardware.md 7f), not the touch screen's.
        let mut pen = Filter::new(&[], &["pen"], false, None).unwrap();
        assert!(pen.takes("[    1.000] xnuhost I pen: /dev/input/event14 \"sec_e-pen\": read only, not grabbed"));
        assert!(pen.takes("[    2.000] guest     droidvm input /arm-io/input-1: OneiOS pen, pen"));
        assert!(pen.takes("[    3.000] guest     oneios-hid: pen: HID device started under IOHIDResource"));
        assert!(pen.takes("[    3.100] guest     oneios-hid: virtio-input: 2 device(s) in the device tree, 2 started"));
        assert!(!pen.takes("[    4.000] guest     droidvm input /arm-io/input-0: OneiOS touchscreen, touch"));
        assert!(!pen.takes("[    5.000] guest     oneios-hid: touch screen: 190 virtio-input events"));
        let mut all = Filter::new(&[], &[], false, None).unwrap();
        assert!(all.takes("anything"));
        assert!(path_of("xnuhost").unwrap().ends_with("/session/xnuhost.log"));
        assert!(path_of("ioslog").unwrap().ends_with("/session/ioslog.log"));
        assert_eq!(treble_alt_rel("ioslog"), Some("logs/ioslog.log"));
        assert!(path_of("logs/ioslog.log").unwrap().ends_with("/logs/ioslog.log"));
        assert!(path_of("logs/ioslog.prev.log").unwrap().ends_with("/logs/ioslog.prev.log"));
        assert!(path_of("treble-init").unwrap().ends_with("/logs/treble-init.log"));
        assert!(path_of("logs/xnuhost.log").unwrap().ends_with("/logs/xnuhost.log"));
        assert!(path_of("logs/xnuhost.prev.log").unwrap().ends_with("/logs/xnuhost.prev.log"));
        assert!(path_of("logs/xnuhost-1794000000.log").is_ok());
        assert!(path_of("logs/../../etc/passwd").is_err() && path_of("session").is_err());
        // UTC timestamp --since filter for live ioslog lines
        let mut utc_f = Filter::new(&["SpringBoard".to_string()], &[], false, None)
            .unwrap()
            .with_since_utc(Some("2026-12-06T03:15:00Z"))
            .unwrap();
        assert!(!utc_f.takes("2026-12-06 03:14:59.999999Z SpringBoard[66] Default early"));
        assert!(utc_f.takes("2026-12-06 03:15:00.000001Z SpringBoard[66] Default ready"));
        assert!(!utc_f.takes("2026-12-06 03:15:01.000000Z backboardd[50] Default other"));
        assert!(Filter::new(&[], &[], false, None).unwrap().with_since_utc(Some("not-a-time")).is_err());
        // Treble fallback resolution: missing session/ chooses logs/, newer logs/ chooses logs/, tie keeps session/.
        assert_eq!(pick_newer_rel("session/xnuhost.log", None, "logs/xnuhost.log", Some(100)), "logs/xnuhost.log");
        assert_eq!(pick_newer_rel("session/xnuhost.log", Some(90), "logs/xnuhost.log", Some(100)), "logs/xnuhost.log");
        assert_eq!(
            pick_newer_rel("session/xnuhost.log", Some(100), "logs/xnuhost.log", Some(100)),
            "session/xnuhost.log"
        );
        assert_eq!(pick_newer_rel("session/xnuhost.log", Some(100), "logs/xnuhost.log", None), "session/xnuhost.log");
        assert_eq!(pick_newer_rel("session/xnuhost.log", None, "logs/xnuhost.log", None), "session/xnuhost.log");
    }

    #[test]
    fn follow_knows_the_file() {
        let (seen, epoch) = parse_look("file 4242 1794000050 12\nfirst [    0.003] xnuhost I xnuhost: session ABI 1\nswitch === OneOS app switch 2026-11-13 00:01:02 epoch 1794000040 versionCode 115 ===\n");
        let seen = seen.unwrap();
        assert_eq!((seen.inode, seen.ctime, seen.lines, epoch), (4242, 1794000050, 12, Some(1794000040)));
        assert_eq!(seen.first, "[    0.003] xnuhost I xnuhost: session ABI 1");
        assert_eq!(parse_look("missing\nswitch \n"), (None, None));
        // the switch's rule: changed before the switch is the last session's log; at or after it counts
        assert!(before_switch(&Seen { ctime: 1794000039, ..seen.clone() }, epoch));
        assert!(!before_switch(&Seen { ctime: 1794000040, ..seen.clone() }, epoch));
        assert!(!before_switch(&seen, None));
        // a drop: the same file grown is the same; another inode with the same first line, or fewer lines than
        // were read, or another first line, is a new file
        assert!(same_file(&seen, &Seen { lines: 30, ..seen.clone() }, 12));
        assert!(!same_file(&seen, &Seen { inode: 4243, ..seen.clone() }, 0));
        assert!(!same_file(&seen, &Seen { lines: 3, ..seen.clone() }, 12));
        assert!(!same_file(&seen, &Seen { first: "[    0.004] another".into(), ..seen.clone() }, 0));
        assert!(same_file(&Seen { first: String::new(), ..seen.clone() }, &seen, 0));
    }
}
