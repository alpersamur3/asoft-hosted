//! Structured session-log summary for the OneOS app (`oneios-tool log summary --json` and `oneios-tool serve`
//! `log-summary`). Replaces the duplicated xnuhost/Darwin console parser in the app so the marker list, signal
//! tables, death deduplication and exit-code explanations live in one place alongside xnuhost.

use serde_json::{json, Map, Value};
use std::collections::{BTreeMap, BTreeSet, HashMap};

/// Boot stages in boot order (matching `OneiosBootStage` in the OneOS app).
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub enum BootStage {
    Host,
    KernelEntered,
    Kernel,
    Root,
    Init,
    Launchd,
    Backboardd,
    Springboard,
    Ready,
}

impl BootStage {
    pub const ALL: [BootStage; 9] = [
        BootStage::Host,
        BootStage::KernelEntered,
        BootStage::Kernel,
        BootStage::Root,
        BootStage::Init,
        BootStage::Launchd,
        BootStage::Backboardd,
        BootStage::Springboard,
        BootStage::Ready,
    ];

    pub const fn id(self) -> &'static str {
        match self {
            BootStage::Host => "HOST",
            BootStage::KernelEntered => "KERNEL_ENTERED",
            BootStage::Kernel => "KERNEL",
            BootStage::Root => "ROOT",
            BootStage::Init => "INIT",
            BootStage::Launchd => "LAUNCHD",
            BootStage::Backboardd => "BACKBOARDD",
            BootStage::Springboard => "SPRINGBOARD",
            BootStage::Ready => "READY",
        }
    }

    pub const fn title(self) -> &'static str {
        match self {
            BootStage::Host => "xnuhost started",
            BootStage::KernelEntered => "kernel entered",
            BootStage::Kernel => "kernel start (Darwin banner)",
            BootStage::Root => "root mount (BSD root)",
            BootStage::Init => "launchd loading",
            BootStage::Launchd => "launchd running",
            BootStage::Backboardd => "backboardd",
            BootStage::Springboard => "SpringBoard",
            BootStage::Ready => "ready: first frame (session/ready)",
        }
    }

    pub const fn ordinal(self) -> usize {
        self as usize
    }
}

/// How the session ended (matching `OneiosEndKind` in the OneOS app).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum EndKind {
    GuestOff,
    GuestReturn,
    StopSignal,
    Panic,
    KernelFault,
    HostFault,
    RestartFailed,
    Setup,
    HostStop,
    Unknown,
}

impl EndKind {
    pub const fn id(self) -> &'static str {
        match self {
            EndKind::GuestOff => "GUEST_OFF",
            EndKind::GuestReturn => "GUEST_RETURN",
            EndKind::StopSignal => "STOP_SIGNAL",
            EndKind::Panic => "PANIC",
            EndKind::KernelFault => "KERNEL_FAULT",
            EndKind::HostFault => "HOST_FAULT",
            EndKind::RestartFailed => "RESTART_FAILED",
            EndKind::Setup => "SETUP",
            EndKind::HostStop => "HOST_STOP",
            EndKind::Unknown => "UNKNOWN",
        }
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Death {
    pub name: String,
    pub count: usize,
    pub signals: BTreeMap<i32, usize>,
}

impl Death {
    pub fn text(&self) -> String {
        let mut entries: Vec<(i32, usize)> = self.signals.iter().map(|(&s, &n)| (s, n)).collect();
        entries.sort_by(|a, b| b.1.cmp(&a.1).then_with(|| a.0.cmp(&b.0)));
        let by: Vec<String> = entries
            .into_iter()
            .map(|(s, n)| {
                let name = darwin_signal_name(s);
                if n == self.count {
                    name
                } else {
                    format!("{name} ×{n}")
                }
            })
            .collect();
        if by.is_empty() {
            format!("{} ×{}", self.name, self.count)
        } else {
            format!("{} ×{} ({})", self.name, self.count, by.join(", "))
        }
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct End {
    pub kind: EndKind,
    pub text: String,
    pub short: String,
    pub exit_code: Option<i32>,
    pub signal: Option<i32>,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct AppSummary {
    pub stage: Option<BootStage>,
    pub stages: BTreeSet<BootStage>,
    pub last_boot_stage: Option<BootStage>,
    pub panic: Option<String>,
    pub panics: usize,
    pub deaths: Vec<Death>,
    pub end: End,
    pub restarts: usize,
    pub lines: usize,
    pub errors: usize,
    pub signal_lines: usize,
    pub complete: bool,
}

impl AppSummary {
    /// Formatted summary lines (the card shown above a log and written to shared summaries).
    pub fn summary_lines(&self) -> Vec<String> {
        let mut out = Vec::new();
        let stage_line = match self.stage {
            Some(s) => {
                let mut line = format!("Boot got to: {} ({} of {})", s.title(), s.ordinal() + 1, BootStage::ALL.len());
                if let Some(last) = self.last_boot_stage.filter(|&l| l != s) {
                    line.push_str(&format!("; the last boot got to {}", last.title()));
                }
                line
            }
            None => "Boot got to: nothing of xnuhost's in what was read".to_string(),
        };
        out.push(stage_line);
        if let Some(stage) = self.stage {
            if self.complete {
                let missed: Vec<&str> = BootStage::ALL
                    .iter()
                    .copied()
                    .filter(|s| s.ordinal() < stage.ordinal() && !self.stages.contains(s))
                    .map(BootStage::title)
                    .collect();
                if !missed.is_empty() {
                    out.push(format!("Not seen on the way: {}", missed.join(", ")));
                }
            }
        }
        let mut panic_line =
            format!("Kernel panic: {}", self.panic.as_deref().map(|p| take_chars(p, 400)).unwrap_or("none"));
        if self.panics > 1 {
            panic_line.push_str(&format!(" ({} panic lines)", self.panics));
        }
        out.push(panic_line);
        let deaths_line = if self.deaths.is_empty() {
            "Processes that died: none reported".to_string()
        } else {
            format!("Processes that died: {}", self.deaths.iter().map(Death::text).collect::<Vec<_>>().join(", "))
        };
        out.push(deaths_line);
        out.push(format!("Ended: {}", self.end.text));
        if self.restarts > 0 {
            out.push(format!("Guest restarts in place: {}", self.restarts));
        }
        out.push(format!(
            "{} lines, {} xnuhost errors (E), {} lines from signal context (!!)",
            self.lines, self.errors, self.signal_lines
        ));
        if !self.complete {
            out.push(
                "Only the end of the log has been read: earlier stages, panics and deaths may be missing.".to_string(),
            );
        }
        out
    }

    /// JSON representation consumed by the OneOS app (`oneios-tool serve log-summary` and `log summary --json`).
    pub fn to_json(&self) -> Value {
        let stages: Vec<&str> = self.stages.iter().map(|s| s.id()).collect();
        let deaths: Vec<Value> = self
            .deaths
            .iter()
            .map(|d| {
                let mut sigs = Map::new();
                for (sig, count) in &d.signals {
                    sigs.insert(sig.to_string(), json!(count));
                }
                json!({
                    "name": d.name,
                    "count": d.count,
                    "signals": Value::Object(sigs),
                    "text": d.text(),
                })
            })
            .collect();
        json!({
            "stage": self.stage.map(BootStage::id),
            "stages": stages,
            "last_boot_stage": self.last_boot_stage.map(BootStage::id),
            "panic": self.panic,
            "panics": self.panics,
            "deaths": deaths,
            "end": {
                "kind": self.end.kind.id(),
                "text": self.end.text,
                "short": self.end.short,
                "exit_code": self.end.exit_code,
                "signal": self.end.signal,
            },
            "restarts": self.restarts,
            "lines": self.lines,
            "errors": self.errors,
            "signal_lines": self.signal_lines,
            "complete": self.complete,
            "summary_lines": self.summary_lines(),
        })
    }
}

/// Strip leading `[   12.345] ` timestamp if present.
pub fn body(line: &str) -> &str {
    let b = line.as_bytes();
    if b.first() != Some(&b'[') {
        return line;
    }
    let mut i = 1;
    while i < b.len() && b[i] == b' ' {
        i += 1;
    }
    let digits_start = i;
    while i < b.len() && b[i].is_ascii_digit() {
        i += 1;
    }
    if i == digits_start || b.get(i) != Some(&b'.') {
        return line;
    }
    i += 1;
    if i + 4 >= b.len()
        || !b[i].is_ascii_digit()
        || !b[i + 1].is_ascii_digit()
        || !b[i + 2].is_ascii_digit()
        || b[i + 3] != b']'
        || b[i + 4] != b' '
    {
        return line;
    }
    &line[i + 5..]
}

/// Darwin signal name (numbers 1..=15 reported by dying guest processes).
pub fn darwin_signal_name(signal: i32) -> String {
    match signal {
        1 => "SIGHUP".into(),
        2 => "SIGINT".into(),
        3 => "SIGQUIT".into(),
        4 => "SIGILL".into(),
        5 => "SIGTRAP".into(),
        6 => "SIGABRT".into(),
        7 => "SIGEMT".into(),
        8 => "SIGFPE".into(),
        9 => "SIGKILL".into(),
        10 => "SIGBUS".into(),
        11 => "SIGSEGV".into(),
        12 => "SIGSYS".into(),
        13 => "SIGPIPE".into(),
        14 => "SIGALRM".into(),
        15 => "SIGTERM".into(),
        _ => format!("signal {signal}"),
    }
}

/// Linux signal name for a signal xnuhost itself received.
fn host_signal_name(signal: i32) -> String {
    match signal {
        7 => "SIGBUS".into(),
        10 => "SIGUSR1".into(),
        12 => "SIGUSR2".into(),
        16 => "SIGSTKFLT".into(),
        23 => "SIGURG".into(),
        29 => "SIGIO".into(),
        30 => "SIGPWR".into(),
        31 => "SIGSYS".into(),
        _ => darwin_signal_name(signal),
    }
}

/// OneiOS docs/booter.md exit code table.
pub fn exit_meaning(code: i32) -> &'static str {
    match code {
        0 => "shut down, a stop signal, or a return asked from inside",
        2 => "bad arguments or a failed setup",
        3 => "a restart that could not be done",
        4 => "kernel panic or kernel fault",
        5 => "a fault in xnuhost's own code",
        _ => "not one of xnuhost's codes",
    }
}

fn take_chars(s: &str, max: usize) -> &str {
    match s.char_indices().nth(max) {
        Some((idx, _)) => &s[..idx],
        None => s,
    }
}

fn parse_panic(t: &str) -> Option<&str> {
    let rest = t.strip_prefix("panic(cpu ")?;
    let (cpu, rest) = rest.split_once(" caller 0x")?;
    if cpu.is_empty() || !cpu.bytes().all(|b| b.is_ascii_digit()) {
        return None;
    }
    let (addr, msg) = rest.split_once("): ")?;
    if addr.is_empty() || !addr.bytes().all(|b| matches!(b, b'0'..=b'9' | b'a'..=b'f')) {
        return None;
    }
    Some(msg.trim())
}

fn parse_sheng_exit(t: &str) -> Option<(&str, &str, i32)> {
    let rest = t.strip_prefix("sheng-exit: ")?;
    let (proc_part, after_status) = rest.split_once("] status 0x")?;
    let (name, pid) = proc_part.rsplit_once('[')?;
    if name.is_empty() || pid.is_empty() || !pid.bytes().all(|b| b.is_ascii_digit()) {
        return None;
    }
    let (status_hex, after_reason) = after_status.split_once(" reason ns ")?;
    if status_hex.is_empty() || !status_hex.bytes().all(|b| matches!(b, b'0'..=b'9' | b'a'..=b'f')) {
        return None;
    }
    let (ns, code_rest) = after_reason.split_once(" code 0x")?;
    if ns.is_empty() || !ns.bytes().all(|b| b.is_ascii_digit()) {
        return None;
    }
    let code_hex = code_rest.split(|c: char| !matches!(c, '0'..='9' | 'a'..='f')).next()?;
    if code_hex.is_empty() {
        return None;
    }
    let status = i32::from_str_radix(status_hex, 16).unwrap_or(0);
    Some((name, pid, status))
}

fn parse_crashed(t: &str) -> Option<(&str, &str)> {
    let rest = t.strip_prefix("Process[")?;
    let (pid, rest) = rest.split_once("] crashed: ")?;
    if pid.is_empty() || !pid.bytes().all(|b| b.is_ascii_digit()) {
        return None;
    }
    let (name, _) = rest.split_once(". ")?;
    if name.is_empty() {
        return None;
    }
    Some((pid, name))
}

fn parse_killed(t: &str) -> Option<(&str, i32)> {
    let rest = t.strip_prefix('[')?;
    let (name, rest) = rest.split_once(": killed] exiting with signal ")?;
    if name.is_empty() {
        return None;
    }
    let digits: String = rest.chars().take_while(|c| c.is_ascii_digit()).collect();
    if digits.is_empty() {
        return None;
    }
    Some((name, digits.parse().unwrap_or(0)))
}

fn parse_stopping(t: &str) -> Option<(&str, i32)> {
    let rest = t.strip_prefix("stopping: ")?;
    let rest = rest.strip_suffix(')')?;
    let (why, tail) = rest.rsplit_once(" (reason ")?;
    let (reason_s, code_s) = tail.split_once(", code ")?;
    if reason_s.is_empty()
        || code_s.is_empty()
        || !reason_s.bytes().all(|b| b.is_ascii_digit())
        || !code_s.bytes().all(|b| b.is_ascii_digit())
    {
        return None;
    }
    Some((why, reason_s.parse().unwrap_or(-1)))
}

fn parse_exit(t: &str) -> Option<i32> {
    let digits = t.strip_prefix("exit ")?;
    if digits.is_empty() || !digits.bytes().all(|b| b.is_ascii_digit()) {
        return None;
    }
    digits.parse().ok()
}

fn parse_fault(t: &str) -> Option<(&'static str, Option<i32>)> {
    let (kind, rest) = if let Some(r) = t.strip_prefix("fault inside a host call: signal, address 0x") {
        ("fault inside a host call", r)
    } else if let Some(r) = t.strip_prefix("fault on a host thread: signal, address 0x") {
        ("fault on a host thread", r)
    } else {
        return None;
    };
    if rest.len() < 16 || !rest.as_bytes()[..16].iter().all(|b| matches!(b, b'0'..=b'9' | b'a'..=b'f')) {
        return None;
    }
    let sig = u64::from_str_radix(&rest[..16], 16).ok().map(|v| v as i32);
    Some((kind, sig))
}

fn parse_fatal(t: &str) -> Option<(i32, &str)> {
    let rest = t.strip_prefix("fatal signal ")?;
    let (sig_s, rest) = rest.split_once(" (")?;
    if sig_s.is_empty() || !sig_s.bytes().all(|b| b.is_ascii_digit()) {
        return None;
    }
    let (word, rest) = rest.split_once(") on thread '")?;
    if word.is_empty() || !word.bytes().all(|b| b.is_ascii_alphanumeric() || b == b'_') {
        return None;
    }
    let (thread, _) = rest.split_once('\'')?;
    Some((sig_s.parse().ok()?, thread))
}

fn parse_inner_end(b: &str) -> Option<(Option<i32>, Option<i32>)> {
    let rest = b.strip_prefix("oneios inner: ")?;
    let mut parts = rest.split(' ');
    let w1 = parts.next()?;
    let w2 = parts.next()?;
    let w3 = parts.next()?;
    let w4 = parts.next()?;
    let w5 = parts.next()?;
    if w1.is_empty() || w2.is_empty() || w3 != "xnuhost" || w4.is_empty() || w5 != "ended:" {
        return None;
    }
    let tail: Vec<&str> = parts.collect();
    if tail.len() == 2 && tail[0] == "exit" && !tail[1].is_empty() && tail[1].bytes().all(|c| c.is_ascii_digit()) {
        return Some((tail[1].parse().ok(), None));
    }
    if tail.len() == 4 && tail[0] == "killed" && tail[1] == "by" && tail[2] == "signal" && !tail[3].is_empty() {
        return None;
    }
    if tail.len() == 5
        && tail[0] == "killed"
        && tail[1] == "by"
        && tail[2] == "signal"
        && !tail[3].is_empty()
        && tail[3].bytes().all(|c| c.is_ascii_digit())
        && tail[4].starts_with('(')
        && tail[4].ends_with(')')
    {
        let inner_w = &tail[4][1..tail[4].len() - 1];
        if !inner_w.is_empty() && inner_w.bytes().all(|c| c.is_ascii_alphanumeric() || c == b'_') {
            return Some((None, tail[3].parse().ok()));
        }
    }
    None
}

#[derive(Default)]
struct Boot {
    stages: BTreeSet<BootStage>,
    stopping_why: Option<String>,
    stopping_reason: i32,
    exit: Option<i32>,
    fault: Option<&'static str>,
    fault_signal: Option<i32>,
    last_words: Option<i32>,
    last_words_thread: Option<String>,
    inner_exit: Option<i32>,
    inner_signal: Option<i32>,
    kernel_fault: bool,
    last_error: Option<String>,
    gave_up: bool,
    panic: Option<String>,
}

impl Boot {
    fn new() -> Self {
        Self { stopping_reason: -1, ..Default::default() }
    }
}

/// Summarize an xnuhost session log (whole when `complete` is true, or a tail slice when false).
pub fn summarize<'a, I>(lines: I, complete: bool) -> AppSummary
where
    I: IntoIterator<Item = &'a str>,
{
    let mut count = 0usize;
    let mut all = BTreeSet::new();
    let mut boot = Boot::new();
    let mut boots = 0usize;
    let mut restarts = 0usize;
    let mut panics = 0usize;
    let mut panic: Option<String> = None;
    let mut errors = 0usize;
    let mut signal_lines = 0usize;

    let mut death_order: Vec<String> = Vec::new();
    let mut by_pid: HashMap<String, HashMap<String, Option<i32>>> = HashMap::new();
    let mut killed: HashMap<String, HashMap<i32, usize>> = HashMap::new();

    let mut remember_proc = |name: &str| {
        if !death_order.iter().any(|n| n == name) {
            death_order.push(name.to_string());
        }
    };

    for raw in lines {
        let line = raw.trim_end_matches(['\r', '\n']);
        count += 1;
        let b = body(line);
        if let Some(rest) = b.strip_prefix("guest ") {
            let t = rest.trim_start();
            if t.starts_with("Darwin Kernel Version") {
                boot.stages.insert(BootStage::Kernel);
            } else if t.starts_with("BSD root: ") {
                boot.stages.insert(BootStage::Root);
            } else if t.starts_with("load_init_program: attempting to load") {
                boot.stages.insert(BootStage::Init);
            } else if t.starts_with("com.apple.xpc.launchd|") {
                boot.stages.insert(BootStage::Launchd);
            } else if t.starts_with("panic(") {
                if let Some(msg) = parse_panic(t) {
                    panics += 1;
                    if boot.panic.is_none() {
                        boot.panic = Some(msg.to_string());
                    }
                    panic = boot.panic.clone();
                }
            } else if t.starts_with("sheng-exit: ") {
                if let Some((name, pid, status)) = parse_sheng_exit(t) {
                    remember_proc(name);
                    let sig = status & 0x7f;
                    by_pid
                        .entry(name.to_string())
                        .or_default()
                        .insert(format!("{boots}/{pid}"), (sig != 0).then_some(sig));
                }
            } else if t.starts_with("Process[") {
                if let Some((pid, name)) = parse_crashed(t) {
                    remember_proc(name);
                    by_pid.entry(name.to_string()).or_default().entry(format!("{boots}/{pid}")).or_insert(None);
                }
            } else if t.starts_with('[') {
                if let Some((name, sig)) = parse_killed(t) {
                    remember_proc(name);
                    *killed.entry(name.to_string()).or_default().entry(sig).or_insert(0) += 1;
                }
            }
            if !boot.stages.contains(&BootStage::Backboardd) && t.contains("backboardd[") {
                boot.stages.insert(BootStage::Backboardd);
            }
            if !boot.stages.contains(&BootStage::Springboard)
                && (t.contains("SpringBoard[") || t.contains("crashed: SpringBoard."))
            {
                boot.stages.insert(BootStage::Springboard);
            }
        } else if let Some(t) = b.strip_prefix("xnuhost I ") {
            if t.starts_with("xnuhost: session ABI ") {
                all.extend(boot.stages.iter().copied());
                boot = Boot::new();
                boots += 1;
                boot.stages.insert(BootStage::Host);
            } else if t.starts_with("cpu0: entering the kernel at ") {
                boot.stages.insert(BootStage::KernelEntered);
            } else if t.starts_with("guest ready: first frame") {
                boot.stages.insert(BootStage::Ready);
            } else if t.starts_with("the guest asked for a restart: starting again") {
                restarts += 1;
            } else if t.starts_with("stopping: ") {
                if let Some((why, reason)) = parse_stopping(t) {
                    boot.stopping_why = Some(why.to_string());
                    boot.stopping_reason = reason;
                }
            } else if t.starts_with("exit ") {
                if let Some(code) = parse_exit(t) {
                    boot.exit = Some(code);
                }
            }
        } else if let Some(t) = b.strip_prefix("xnuhost E ") {
            errors += 1;
            if t.starts_with("the guest restarted ") && t.contains("without getting ready") {
                boot.gave_up = true;
            }
            boot.last_error = Some(t.to_string());
        } else if let Some(t) = b.strip_prefix("xnuhost !! ") {
            signal_lines += 1;
            if let Some((fault, sig)) = parse_fault(t) {
                boot.fault = Some(fault);
                boot.fault_signal = sig;
            }
            if t.starts_with("kernel fault with no exception upcall") {
                boot.kernel_fault = true;
            }
            if let Some((sig, thread)) = parse_fatal(t) {
                boot.last_words = Some(sig);
                boot.last_words_thread = Some(thread.to_string());
            }
        } else if b.starts_with("oneios inner: ") {
            if let Some((exit, sig)) = parse_inner_end(b) {
                boot.inner_exit = exit;
                boot.inner_signal = sig;
            }
        }
    }

    all.extend(boot.stages.iter().copied());

    let mut deaths: Vec<Death> = death_order
        .into_iter()
        .map(|name| {
            let pids = by_pid.get(&name);
            let mut signals: BTreeMap<i32, usize> = BTreeMap::new();
            let mut unsignalled = 0usize;
            if let Some(pids) = pids {
                for &sig in pids.values() {
                    match sig {
                        Some(s) => *signals.entry(s).or_insert(0) += 1,
                        None => unsignalled += 1,
                    }
                }
            }
            let mut extra = 0usize;
            if let Some(k) = killed.get(&name) {
                for (&sig, &n) in k {
                    let already = signals.get(&sig).copied().unwrap_or(0);
                    if n > already {
                        let more = n - already;
                        *signals.entry(sig).or_insert(0) += more;
                        extra += more;
                    }
                }
            }
            let pid_count = pids.map_or(0, HashMap::len);
            let total = (pid_count + extra - extra.min(unsignalled)).max(1);
            Death { name, count: total, signals }
        })
        .collect();
    deaths.sort_by(|a, b| b.count.cmp(&a.count).then_with(|| a.name.cmp(&b.name)));

    let stage = all.iter().copied().max();
    let last_boot_stage = if restarts > 0 { boot.stages.iter().copied().max() } else { None };

    AppSummary {
        stage,
        stages: all,
        last_boot_stage,
        panic,
        panics,
        deaths,
        end: compute_end(&boot),
        restarts,
        lines: count,
        errors,
        signal_lines,
        complete,
    }
}

fn compute_end(b: &Boot) -> End {
    let why = b.stopping_why.as_deref();
    let signal = why.and_then(|w| w.strip_prefix("signal ")).and_then(|s| s.parse::<i32>().ok());
    let kind;
    let mut text;
    let mut short;

    if let Some(fault) = b.fault {
        kind = EndKind::HostFault;
        let name = b.fault_signal.map(host_signal_name).unwrap_or_else(|| "a signal".into());
        text = format!("xnuhost crashed: {name}, a {fault} (its own code, not the guest's)");
        short = format!("xnuhost crashed ({name})");
    } else if let Some(last_words) = b.last_words {
        kind = EndKind::HostFault;
        let name = host_signal_name(last_words);
        let thread = b.last_words_thread.as_deref().unwrap_or("");
        text = format!("xnuhost died of {name} on its thread '{thread}' (its last line: fatal signal)");
        short = format!("xnuhost died ({name})");
    } else if let Some(sig) = signal {
        kind = EndKind::StopSignal;
        let name = host_signal_name(sig);
        text = if sig == 15 {
            format!("Stopped by {name} (the return to One UI ends xnuhost with it)")
        } else {
            format!("Stopped by {name}")
        };
        short = format!("stopped by {name}");
    } else if why == Some("kernel fault") {
        kind = EndKind::KernelFault;
        text = "A kernel fault the kernel did not take".into();
        short = "kernel fault".into();
    } else if let Some(w) = why.filter(|w| b.stopping_reason == 2 && w.starts_with("the guest halted")) {
        kind = EndKind::Panic;
        text = match b.panic.as_deref() {
            Some(p) => format!("Kernel panic: {}", take_chars(p, 200)),
            None => format!("Kernel panic ({w})"),
        };
        short = "kernel panic".into();
    } else if why.is_some() && b.stopping_reason == 3 {
        kind = EndKind::GuestReturn;
        text = "The guest asked to return to One UI".into();
        short = "the guest asked to return".into();
    } else if let Some(w) = why.filter(|_| b.stopping_reason == 1) {
        kind = EndKind::RestartFailed;
        text = if b.gave_up {
            "The guest kept restarting without getting ready; xnuhost did not start it again".into()
        } else {
            format!("The guest asked for a restart ({w}) and xnuhost could not start it again")
        };
        short = "restart not possible".into();
    } else if let Some(w) = why.filter(|_| b.stopping_reason == 0) {
        kind = EndKind::GuestOff;
        text = format!("The guest shut down ({w})");
        short = "the guest shut down".into();
    } else if let Some(w) = why {
        kind = EndKind::HostStop;
        text = format!("xnuhost stopped: {w}");
        short = take_chars(w, 60).into();
    } else if b.kernel_fault {
        kind = EndKind::KernelFault;
        text = "A kernel fault the kernel did not take".into();
        short = "kernel fault".into();
    } else if b.stages.contains(&BootStage::Host)
        && !b.stages.contains(&BootStage::KernelEntered)
        && b.last_error.is_some()
    {
        kind = EndKind::Setup;
        let err = b.last_error.as_deref().unwrap_or("");
        text = format!("xnuhost did not get as far as the kernel. Its last error: {}", take_chars(err, 300));
        short = "setup failed".into();
    } else {
        kind = EndKind::Unknown;
        if let Some(inner) = b.inner_signal {
            let name = host_signal_name(inner);
            text = format!("xnuhost was killed by {name} and wrote nothing itself (the switch's inner shell saw it)");
            short = format!("killed by {name}");
        } else {
            text = "The log has no stopping or exit line: xnuhost was killed, the phone restarted, or the session still runs".into();
            short = "no end line".into();
        }
    }

    let exit_code = b.exit.or(b.inner_exit);
    if let Some(code) = exit_code {
        text.push_str(&format!("; xnuhost exit {code} ({})", exit_meaning(code)));
        short = format!("exit {code} · {short}");
    } else if why.is_some() && b.fault.is_none() {
        text.push_str("; no exit line after it (ended before it finished stopping)");
    }

    End { kind, text, short, exit_code, signal: signal.or(b.fault_signal).or(b.last_words).or(b.inner_signal) }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn summarizes_full_boot_deaths_and_panic() {
        let lines = [
            "[    0.001] xnuhost I xnuhost: session ABI 1",
            "[    0.100] xnuhost I cpu0: entering the kernel at 0xfffffe0007004000",
            "[    0.200] guest     Darwin Kernel Version 27.0.1",
            "[    1.000] guest     BSD root: disk0s1",
            "[    1.200] guest     load_init_program: attempting to load /sbin/launchd",
            "[    2.000] guest     com.apple.xpc.launchd| starting",
            "[    5.000] guest     backboardd[42]: ready",
            "[    6.000] guest     SpringBoard[88]: launching",
            "[    7.000] guest     sheng-exit: SpringBoard[88] status 0x000b reason ns 0 code 0x0",
            "[    7.010] guest     Process[88] crashed: SpringBoard. Too many corpses.",
            "[    7.020] guest     [SpringBoard: killed] exiting with signal 11",
            "[    7.030] guest     [SpringBoard: killed] exiting with signal 9",
            "[    8.000] xnuhost I guest ready: first frame",
            "[    9.000] guest     panic(cpu 0 caller 0xfffffe001234abcd): test panic",
            "[    9.100] xnuhost I stopping: the guest halted (reason 2, code 0)",
            "[    9.200] xnuhost I exit 4",
        ];
        let s = summarize(lines, true);
        assert_eq!(s.stage, Some(BootStage::Ready));
        assert_eq!(s.stages.len(), 9);
        assert_eq!(s.panic.as_deref(), Some("test panic"));
        assert_eq!(s.panics, 1);
        assert_eq!(s.end.kind, EndKind::Panic);
        assert_eq!(s.end.exit_code, Some(4));
        assert_eq!(s.end.short, "exit 4 · kernel panic");
        assert_eq!(s.deaths.len(), 1);
        assert_eq!(s.deaths[0].name, "SpringBoard");
        assert_eq!(s.deaths[0].count, 2);
        assert_eq!(s.deaths[0].text(), "SpringBoard ×2 (SIGKILL ×1, SIGSEGV ×1)");
        let j = s.to_json();
        assert_eq!(j["stage"], "READY");
        assert_eq!(j["end"]["kind"], "PANIC");
        assert_eq!(j["end"]["exit_code"], 4);
    }

    #[test]
    fn summarizes_host_fault_and_inner_sigkill() {
        let fault = summarize(
            [
                "[    0.001] xnuhost I xnuhost: session ABI 1",
                "xnuhost !! fault inside a host call: signal, address 0x000000000000000b",
                "[    1.000] xnuhost I exit 5",
            ],
            true,
        );
        assert_eq!(fault.end.kind, EndKind::HostFault);
        assert_eq!(fault.end.signal, Some(11));
        assert_eq!(fault.end.short, "exit 5 · xnuhost crashed (SIGSEGV)");

        let killed = summarize(
            [
                "[    0.001] xnuhost I xnuhost: session ABI 1",
                "oneios inner: 2026-12-07 10:00:00 xnuhost 1234 ended: killed by signal 9 (SIGKILL)",
            ],
            true,
        );
        assert_eq!(killed.end.kind, EndKind::Unknown);
        assert_eq!(killed.end.signal, Some(9));
        assert_eq!(killed.end.short, "killed by SIGKILL");

        let fatal = summarize(
            ["[    0.001] xnuhost I xnuhost: session ABI 1", "xnuhost !! fatal signal 7 (SIGBUS) on thread 'vcpu0'"],
            true,
        );
        assert_eq!(fatal.end.kind, EndKind::HostFault);
        assert_eq!(fatal.end.signal, Some(7));
        assert!(fatal.end.text.contains("SIGBUS"));
        assert!(fatal.end.text.contains("vcpu0"));
    }

    #[test]
    fn summarizes_restarts_and_setup_failure() {
        let restarted = summarize(
            [
                "[    0.001] xnuhost I xnuhost: session ABI 1",
                "[    0.100] xnuhost I cpu0: entering the kernel at 0x1000",
                "[    1.000] xnuhost I the guest asked for a restart: starting again",
                "[    1.001] xnuhost I xnuhost: session ABI 1",
                "[    1.100] xnuhost E the guest restarted 3 times without getting ready",
                "[    1.200] xnuhost I stopping: the guest asked for a restart (reason 1, code 0)",
                "[    1.300] xnuhost I exit 3",
            ],
            true,
        );
        assert_eq!(restarted.restarts, 1);
        assert_eq!(restarted.stage, Some(BootStage::KernelEntered));
        assert_eq!(restarted.last_boot_stage, Some(BootStage::Host));
        assert_eq!(restarted.end.kind, EndKind::RestartFailed);
        assert_eq!(restarted.end.exit_code, Some(3));

        let setup = summarize(
            [
                "[    0.001] xnuhost I xnuhost: session ABI 1",
                "[    0.010] xnuhost E failed to open kernel.kc",
                "[    0.020] xnuhost I exit 2",
            ],
            true,
        );
        assert_eq!(setup.end.kind, EndKind::Setup);
        assert_eq!(setup.end.short, "exit 2 · setup failed");
    }
}
